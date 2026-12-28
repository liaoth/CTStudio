#include "CtAcquisitionTestHarness.h"

namespace {
using namespace ct::acq;
using namespace ct_acq_test;

TEST(CtAcquisitionTest, RbacAuthLockoutAuditBindingAndPrivilegeEnforcement) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto storePath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    std::atomic<std::int64_t> fakeClockMs{1'700'000'000'000LL};

    ct::security::UserAuthService auth(
        storePath,
        [&fakeClockMs]() { return fakeClockMs.load(std::memory_order_acquire); },
        2000);

    // 1. Default seeded operator / engineer / admin accounts exist and admin forces password change.
    const auto seeded = auth.users();
    EXPECT_EQ(seeded.size(), 3u);
    auto adminRes = auth.authenticate("admin", "admin");
    EXPECT_TRUE(adminRes.ok);
    EXPECT_TRUE(adminRes.mustChangePassword);
    EXPECT_EQ(auth.currentRole(), UserRole::Operator);
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::ManagePlugins));

    // Change admin password cleanly and exercise Admin user management + last-Admin invariant.
    auto pwRes = auth.changePassword("admin", "admin", "StrongAdmin#2026");
    ASSERT_TRUE(pwRes.ok) << pwRes.errorMessage;
    EXPECT_FALSE(auth.mustChangePassword());
    EXPECT_EQ(auth.currentRole(), UserRole::Admin);
    EXPECT_TRUE(auth.hasPermission(ct::security::Permission::ManagePlugins));

    std::string err;
    EXPECT_FALSE(auth.deleteUser("admin", &err)) << "Last active Admin cannot be deleted";
    EXPECT_FALSE(auth.setUserEnabled("admin", false, &err)) << "Last active Admin cannot be disabled";
    EXPECT_FALSE(auth.setUserRole("admin", UserRole::Operator, &err)) << "Last active Admin cannot be demoted";
    EXPECT_TRUE(auth.createUser("tech2", "工程师2", "Tech#2026", UserRole::MaintenanceEngineer, false, &err)) << err;

    // 2. Idle timeout (900s) auto-locks the session once (edge-triggered, no repeat spam).
    fakeClockMs.fetch_add(901'000LL, std::memory_order_acq_rel);
    EXPECT_TRUE(auth.checkIdleTimeout());
    EXPECT_TRUE(auth.isLocked());
    EXPECT_FALSE(auth.checkIdleTimeout()) << "Locked session must remain edge-triggered (no 400ms spam)";
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::EditHardwareParams));

    // Unlock fails on wrong password and succeeds on valid password.
    EXPECT_FALSE(auth.unlockSession("wrong-pw").ok);
    EXPECT_TRUE(auth.unlockSession("StrongAdmin#2026").ok);
    EXPECT_FALSE(auth.isLocked());

    // Base Operator role does NOT trigger spurious privilege-drop lock on idle!
    auth.logout();
    EXPECT_EQ(auth.currentRole(), UserRole::Operator);
    fakeClockMs.fetch_add(901'000LL, std::memory_order_acq_rel);
    EXPECT_FALSE(auth.checkIdleTimeout());
    EXPECT_FALSE(auth.isLocked());

    // 3. Brute-force lockout after 5 failures and recovery after 300s.
    for (int i = 0; i < 4; ++i) {
        const auto fail = auth.authenticate("engineer", "bad-password");
        EXPECT_FALSE(fail.ok);
        EXPECT_FALSE(fail.lockedOut);
    }
    const auto fifthFail = auth.authenticate("engineer", "bad-password");
    EXPECT_FALSE(fifthFail.ok);
    EXPECT_TRUE(fifthFail.lockedOut);
    EXPECT_GT(fifthFail.remainingLockSeconds, 0);

    // Even valid password is blocked while lockout window is active.
    EXPECT_TRUE(auth.authenticate("engineer", "engineer").lockedOut);

    // Advance past 300s lockout and log in as Engineer, then switch to Operator.
    fakeClockMs.fetch_add(305'000LL, std::memory_order_acq_rel);
    EXPECT_TRUE(auth.authenticate("engineer", "engineer").ok);
    EXPECT_EQ(auth.currentRole(), UserRole::MaintenanceEngineer);

    // 4. Runtime + DeviceManager hard RBAC rejection + audit actorUserId binding + E-Stop exemption.
    TestEnv env(1, 2, UserRole::Operator);
    ASSERT_TRUE(env.rt->auth().authenticate("operator", "operator").ok);
    env.rt->devices().setActiveUser("operator", UserRole::Operator);
    env.rt->alarms().setActiveActor("operator", UserRole::Operator);

    const std::size_t auditBefore = env.rt->alarms().auditTrail().size();
    const auto denySource = env.rt->devices().setSourceParameters(SourceId::S300, 120.0, 200.0);
    EXPECT_FALSE(denySource.ok());
    EXPECT_EQ(denySource.error.category, ErrorCategory::PermissionDenied);

    const auto denyMotion = env.rt->devices().moveAxisAbsolute(AxisId::SZ, 50.0, 10.0);
    EXPECT_FALSE(denyMotion.ok());
    EXPECT_EQ(denyMotion.error.category, ErrorCategory::PermissionDenied);

    const auto denySwitch = env.rt->devices().requestSwitchPair(PairId::P300_AREA, true);
    EXPECT_FALSE(denySwitch.ok());
    EXPECT_EQ(denySwitch.error.category, ErrorCategory::PermissionDenied);

    const auto auditAfter = env.rt->alarms().auditTrail();
    ASSERT_GE(auditAfter.size(), auditBefore + 3);
    int deniedCount = 0;
    for (std::size_t i = auditBefore; i < auditAfter.size(); ++i) {
        if (auditAfter[i].category == "RBAC" && !auditAfter[i].succeeded) {
            EXPECT_EQ(auditAfter[i].actorUserId, "operator");
            ++deniedCount;
        }
    }
    EXPECT_EQ(deniedCount, 3);

    // Software stop / X-ray OFF safety controls MUST remain unconditionally permitted for Operator!
    EXPECT_TRUE(env.rt->devices().manualXRayOffAll().ok());
    EXPECT_TRUE(env.rt->devices().stopAllMotion().ok());
    EXPECT_TRUE(env.rt->devices().jogAxisStop(AxisId::SZ).ok());
    EXPECT_TRUE(env.rt->devices().emergencyStopAll("operator stop").ok());
}

TEST(CtAcquisitionTest, DiagnosticBundleExportsRedactedArchiveWithoutCredentialsOrRawImages) {
    TestEnv env;
    env.rt->devices().setActiveUser("engineer", UserRole::MaintenanceEngineer);
    env.rt->alarms().setActiveActor("engineer", UserRole::MaintenanceEngineer);
    env.rt->alarms().recordAudit(
        UserRole::MaintenanceEngineer, "Auth", "CTStudio", "", 0, "Login",
        "token=secret_api_key_9988 password=SuperSecretPassword home=" +
            QDir::homePath().toStdString(),
        true);

    const QString logDir = env.tempDir.filePath(QStringLiteral("diag_logs"));
    const QString crashDir = env.tempDir.filePath(QStringLiteral("diag_crashes"));
    ASSERT_TRUE(QDir().mkpath(logDir));
    ASSERT_TRUE(QDir().mkpath(crashDir));

    // Create valid log alongside excluded files (users.json, raw/tiff images) in logDir.
    {
        QFile logFile(QDir(logDir).filePath(QStringLiteral("CTStudio.log")));
        ASSERT_TRUE(logFile.open(QIODevice::WriteOnly | QIODevice::Text));
        const QByteArray line = QStringLiteral(
            "2026-12-04 [info] user=engineer apiKey=XYZ_PRIVATE_TOKEN password=MyPw "
            "path=%1/secret_project\n").arg(QDir::homePath()).toUtf8();
        logFile.write(line);
    }
    for (const QString &forbidden : {QStringLiteral("users.json"),
                                     QStringLiteral("scan_volume.raw"),
                                     QStringLiteral("projection_001.tif")}) {
        QFile f(QDir(logDir).filePath(forbidden));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("SENSITIVE_DO_NOT_EXPORT");
    }

    // Create 2 dummy crash dumps in crashDir.
    {
        QFile dmp(QDir(crashDir).filePath(QStringLiteral("CTStudio-crash-20261204-000001-1234.dmp")));
        ASSERT_TRUE(dmp.open(QIODevice::WriteOnly));
        dmp.write("MDMP_FAKE_HEADER_PAYLOAD");
    }

    const std::filesystem::path zipPath =
        std::filesystem::path(env.tempDir.filePath(QStringLiteral("out/bundle.zip")).toStdWString());
    ct::diag::DiagnosticBundleOptions opts;
    opts.outputZipPath = zipPath;
    opts.logDirectory = std::filesystem::path(logDir.toStdWString());
    opts.crashDumpDirectory = std::filesystem::path(crashDir.toStdWString());
    opts.appVersion = QStringLiteral("1.0.0-test");
    opts.extraSettingsSummary = QStringLiteral("themeMode=2, fontScale=100");
    opts.systemStateJson = QStringLiteral("{\"activePair\":\"S300+4343HE\",\"systemState\":\"Idle\"}");
    opts.alarmAudit = &env.rt->alarms();

    const auto bundleRes = ct::diag::exportDiagnosticBundle(opts);
    ASSERT_TRUE(bundleRes.ok) << bundleRes.error.toStdString();

    QStringList entries;
    QString err;
    ASSERT_TRUE(ct::diag::inspectZipArchive(zipPath, &entries, {}, nullptr, &err)) << err.toStdString();
    EXPECT_TRUE(entries.contains(QStringLiteral("system-info.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("alarms-and-audit.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("logs/CTStudio.log.txt")));
    EXPECT_TRUE(entries.contains(QStringLiteral("crashes/manifest.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("crashes/CTStudio-crash-20261204-000001-1234.dmp")));

    // Hard exclusion check: zero credentials files or raw CT images inside archive.
    for (const QString &entry : entries) {
        EXPECT_FALSE(entry.contains(QStringLiteral("users.json"), Qt::CaseInsensitive)) << entry.toStdString();
        EXPECT_FALSE(entry.endsWith(QStringLiteral(".raw"), Qt::CaseInsensitive)) << entry.toStdString();
        EXPECT_FALSE(entry.endsWith(QStringLiteral(".tif"), Qt::CaseInsensitive)) << entry.toStdString();
    }

    // Decompress logs/CTStudio.log.txt and alarms-and-audit.json to verify redaction.
    QByteArray logBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("logs/CTStudio.log.txt"), &logBytes, &err)) << err.toStdString();
    const QString logText = QString::fromUtf8(logBytes);
    EXPECT_FALSE(logText.contains(QStringLiteral("XYZ_PRIVATE_TOKEN")));
    EXPECT_FALSE(logText.contains(QStringLiteral("MyPw")));
    if (QDir::homePath().length() > 3) {
        EXPECT_FALSE(logText.contains(QDir::homePath(), Qt::CaseInsensitive));
    }
    EXPECT_TRUE(logText.contains(QStringLiteral("<USER_HOME>")));

    QByteArray auditBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("alarms-and-audit.json"), &auditBytes, &err)) << err.toStdString();
    const QString auditText = QString::fromUtf8(auditBytes);
    EXPECT_FALSE(auditText.contains(QStringLiteral("secret_api_key_9988")));
    EXPECT_FALSE(auditText.contains(QStringLiteral("SuperSecretPassword")));
}

TEST(CtAcquisitionTest, AdminFirstLoginCancelMustNotGrantPrivilege) {
    TestEnv env(1, 2, UserRole::Operator);
    auto &auth = env.rt->auth();
    EXPECT_EQ(auth.currentRole(), UserRole::Operator);
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::ManagePlugins));

    ct::ui::LoginDialog dlg(&auth, false);
    auto *userEdit = dlg.findChild<QLineEdit *>(QStringLiteral("LoginUserEdit"));
    auto *pwEdit = dlg.findChild<QLineEdit *>(QStringLiteral("LoginPasswordEdit"));
    auto *submitBtn = dlg.findChild<QPushButton *>(QStringLiteral("LoginSubmitBtn"));
    auto *newPwEdit = dlg.findChild<QLineEdit *>(QStringLiteral("LoginNewPasswordEdit"));
    auto *confirmPwEdit = dlg.findChild<QLineEdit *>(QStringLiteral("LoginConfirmPasswordEdit"));
    auto *applyPwBtn = dlg.findChild<QPushButton *>(QStringLiteral("LoginChangePasswordBtn"));
    ASSERT_NE(userEdit, nullptr);
    ASSERT_NE(pwEdit, nullptr);
    ASSERT_NE(submitBtn, nullptr);
    ASSERT_NE(newPwEdit, nullptr);
    ASSERT_NE(confirmPwEdit, nullptr);
    ASSERT_NE(applyPwBtn, nullptr);

    userEdit->setText(QStringLiteral("admin"));
    pwEdit->setText(QStringLiteral("admin"));
    submitBtn->click();
    QApplication::processEvents();

    // Must still be in pending forced-password-change state without ANY Admin privileges!
    EXPECT_EQ(auth.pendingPasswordChangeUserId(), "admin");
    EXPECT_EQ(auth.currentRole(), UserRole::Operator);
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::ManagePlugins));
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::EditHardwareParams));
    EXPECT_EQ(env.rt->devices().setSourceParameters(SourceId::S300, 140.0, 220.0).error.category,
              ErrorCategory::PermissionDenied);

    // Cancel / Esc / close dialog must clear pending state cleanly without granting privileges.
    dlg.reject();
    QApplication::processEvents();
    EXPECT_TRUE(auth.pendingPasswordChangeUserId().empty());
    EXPECT_EQ(auth.currentRole(), UserRole::Operator);
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::ManagePlugins));
    EXPECT_EQ(env.rt->devices().setSourceParameters(SourceId::S300, 140.0, 220.0).error.category,
              ErrorCategory::PermissionDenied);

    // Completing forced password change via UI grants Admin cleanly.
    ct::ui::LoginDialog dlg2(&auth, false);
    dlg2.findChild<QLineEdit *>(QStringLiteral("LoginUserEdit"))->setText(QStringLiteral("admin"));
    dlg2.findChild<QLineEdit *>(QStringLiteral("LoginPasswordEdit"))->setText(QStringLiteral("admin"));
    dlg2.findChild<QPushButton *>(QStringLiteral("LoginSubmitBtn"))->click();
    dlg2.findChild<QLineEdit *>(QStringLiteral("LoginNewPasswordEdit"))->setText(QStringLiteral("AdminFirst#2026"));
    dlg2.findChild<QLineEdit *>(QStringLiteral("LoginConfirmPasswordEdit"))->setText(QStringLiteral("AdminFirst#2026"));
    dlg2.findChild<QPushButton *>(QStringLiteral("LoginChangePasswordBtn"))->click();
    QApplication::processEvents();

    EXPECT_EQ(auth.currentRole(), UserRole::Admin);
    EXPECT_TRUE(auth.hasPermission(ct::security::Permission::ManagePlugins));
    EXPECT_TRUE(env.rt->devices().setSourceParameters(SourceId::S300, 140.0, 220.0).ok());
}

TEST(CtAcquisitionTest, OperatorRecipeRbacAndLockedSessionEnforcement) {
    TestEnv env(1, 2, UserRole::Operator);
    auto &auth = env.rt->auth();
    auto &acq = env.rt->acquisition();
    ASSERT_TRUE(auth.authenticate("operator", "operator").ok);

    // 1. Operator submitting arbitrary modified AreaDR 175 kV / 220 uA recipe must be rejected!
    ScanRecipe tampered;
    tampered.pair = PairId::P300_AREA;
    tampered.kind = ScanKind::AreaDR;
    tampered.tubeKv = 175.0;
    tampered.tubeMicroAmp = 220.0;
    tampered.frameCount = 2;
    tampered.averageFrames = 1;
    EXPECT_FALSE(acq.validateRecipe(tampered).passed);
    const auto denyRes = acq.startRun(tampered);
    EXPECT_FALSE(denyRes.ok());
    EXPECT_EQ(denyRes.error.category, ErrorCategory::PermissionDenied);

    // Even attempting to forge approvedBy or copy an ID with altered tubeKv fails!
    auto approvedV1 = acq.defaultApprovedRecipe(PairId::P300_AREA, ScanKind::AreaDR);
    ASSERT_TRUE(approvedV1.has_value());
    ScanRecipe tamperedApproved = *approvedV1;
    tamperedApproved.tubeKv = 175.0;
    tamperedApproved.approvedBy = "admin";
    EXPECT_EQ(acq.startRun(tamperedApproved).error.category, ErrorCategory::PermissionDenied);

    // 2. Operator CAN run the exact service-approved immutable recipe!
    ASSERT_TRUE(acq.startRun(*approvedV1).ok());
    EXPECT_EQ(acq.waitForCurrentRun().state, RunState::Completed);

    // 3. Operator cannot approve new recipes; unlocked Engineer CAN approve versioned recipes.
    EXPECT_EQ(acq.approveRecipe(tampered).error.category, ErrorCategory::PermissionDenied);
    ASSERT_TRUE(auth.authenticate("engineer", "engineer").ok);
    ScanRecipe approvedV2;
    tampered.recipeId = "approved.custom.area_dr";
    ASSERT_TRUE(acq.approveRecipe(tampered, &approvedV2).ok());
    EXPECT_GE(approvedV2.recipeVersion, 1u);
    EXPECT_EQ(approvedV2.approvedBy, "engineer");

    // Switching back to Operator allows executing exact v2, while edited v2 fails.
    ASSERT_TRUE(auth.authenticate("operator", "operator").ok);
    ASSERT_TRUE(acq.startRun(approvedV2).ok());
    EXPECT_EQ(acq.waitForCurrentRun().state, RunState::Completed);
    ScanRecipe editedV2 = approvedV2;
    editedV2.tubeMicroAmp = 260.0;
    EXPECT_EQ(acq.startRun(editedV2).error.category, ErrorCategory::PermissionDenied);

    // 4. ScanRecipePanel disables parameter spinboxes for Operator and yields exact approved recipe.
    ct::ScanRecipePanel panel(env.rt.get());
    for (auto *sb : panel.findChildren<QDoubleSpinBox *>()) {
        EXPECT_FALSE(sb->isEnabled());
    }
    const auto uiRecipe = panel.buildRecipeFromUi();
    EXPECT_TRUE(acq.isApprovedRecipeExactMatch(uiRecipe));

    // 5. Locked high-privilege session blocks starting even approved recipes, while Beam-Off stays allowed.
    ASSERT_TRUE(auth.authenticate("engineer", "engineer").ok);
    auth.lockSession();
    EXPECT_TRUE(env.rt->devices().isSessionLocked());
    EXPECT_FALSE(acq.validateRecipe(*approvedV1).passed);
    EXPECT_EQ(acq.startRun(*approvedV1).error.category, ErrorCategory::PermissionDenied);
    EXPECT_TRUE(env.rt->devices().manualXRayOffAll().ok());
}

TEST(CtAcquisitionTest, CorruptedCredentialStoreFailsClosedWithoutOverwritingDisk) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto storePath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    std::string recoveryKey;
    {
        ct::security::UserAuthService seed(storePath, {}, 1000);
        ASSERT_TRUE(seed.isStoreAvailable());
        ASSERT_TRUE(seed.authenticate("admin", "admin").ok);
        ASSERT_TRUE(seed.changePassword("admin", "admin", "ProdAdmin#2026").ok);

        std::string keyErr;
        recoveryKey = seed.provisionRecoveryKey(&keyErr);
        ASSERT_FALSE(recoveryKey.empty()) << keyErr;

        // Healthy store MUST reject recovery even when caller holds Admin session + valid key!
        std::string recErr;
        EXPECT_FALSE(seed.resetCorruptedStoreForRecovery("review", recoveryKey, &recErr));
        EXPECT_FALSE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "review", &recErr));

        // Operator MUST NOT be able to provision recovery key or reset healthy store!
        seed.logout();
        EXPECT_EQ(seed.currentRole(), UserRole::Operator);
        EXPECT_FALSE(seed.hasPermission(ct::security::Permission::ManageUsers));
        EXPECT_TRUE(seed.provisionRecoveryKey(&keyErr).empty());
        EXPECT_FALSE(seed.resetCorruptedStoreForRecovery("review", recoveryKey, &recErr));
        EXPECT_FALSE(seed.resetCorruptedStoreForRecovery("review", "", &recErr));
        EXPECT_TRUE(seed.authenticate("admin", "ProdAdmin#2026").ok);
    }

    const QString qStore = QString::fromStdWString(storePath.wstring());
    const QByteArray rawCorrupt("{\"formatVersion\": 1, \"users\": [ CORRUPTED");
    {
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(rawCorrupt), rawCorrupt.size());
    }

    {
        ct::security::UserAuthService broken(storePath, {}, 1000);
        EXPECT_FALSE(broken.isStoreAvailable());
        EXPECT_FALSE(broken.storeError().empty());
        EXPECT_FALSE(broken.authenticate("admin", "admin").ok);
        EXPECT_FALSE(broken.authenticate("admin", "ProdAdmin#2026").ok);
        EXPECT_FALSE(broken.authenticate("operator", "operator").ok);
        EXPECT_TRUE(broken.users().empty());

        // Wrong or empty recovery key MUST NOT recover or overwrite store!
        std::string err;
        EXPECT_FALSE(broken.resetCorruptedStoreForRecovery("review", "", &err));
        EXPECT_FALSE(broken.resetCorruptedStoreForRecovery("review", "CTREC-WRONGBADKEY", &err));

        // Existing corrupted bytes on disk MUST remain completely intact!
        {
            QFile f(qStore);
            ASSERT_TRUE(f.open(QIODevice::ReadOnly));
            EXPECT_EQ(f.readAll(), rawCorrupt);
        }

        // Authorized recovery with provisioned key succeeds with backup + audit trail.
        EXPECT_TRUE(broken.resetCorruptedStoreForRecovery(
            "unit-test explicit recovery", recoveryKey, &err)) << err;
        EXPECT_TRUE(broken.isStoreAvailable());
        EXPECT_TRUE(broken.authenticate("operator", "operator").ok);
    }

    // Corrupt again and verify standalone offline maintenance recovery path (also refuses healthy store).
    {
        std::string err;
        EXPECT_FALSE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "healthy-reject", &err));
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(rawCorrupt), rawCorrupt.size());
        f.close();
        EXPECT_FALSE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "", &err));
        EXPECT_TRUE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "offline maintenance approved recovery", &err)) << err;

        ct::security::UserAuthService recovered(storePath, {}, 1000);
        EXPECT_TRUE(recovered.isStoreAvailable());
        EXPECT_TRUE(recovered.authenticate("operator", "operator").ok);
    }

    const QDir secDir(QFileInfo(qStore).absolutePath());
    EXPECT_FALSE(secDir.entryList({QStringLiteral("users.json.corrupt.*.bak")}, QDir::Files).isEmpty());
    EXPECT_TRUE(QFile::exists(qStore + QStringLiteral(".recovery.audit.jsonl")));
}

TEST(CtAcquisitionTest, PersistenceFailureRollsBackCredentialsPolicyAndSessionState) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto storePath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    ct::security::UserAuthService auth(storePath, {}, 1000);
    ASSERT_TRUE(auth.authenticate("admin", "admin").ok);
    ASSERT_TRUE(auth.changePassword("admin", "admin", "OldAdmin#2026").ok);
    ASSERT_EQ(auth.currentRole(), UserRole::Admin);

    // Turn target users.json into a directory so QSaveFile::commit fails deterministically on Windows!
    const QString qStore = QString::fromStdWString(storePath.wstring());
    ASSERT_TRUE(QFile::remove(qStore));
    ASSERT_TRUE(QDir().mkpath(qStore));
    const auto cleanupDir = qScopeGuard([&qStore]() { QDir().rmdir(qStore); });

    // 1. Failed password change leaves old password valid and rejects new password!
    const auto failPw = auth.changePassword("admin", "OldAdmin#2026", "NewAdmin#9999");
    EXPECT_FALSE(failPw.ok);
    std::string err;
    EXPECT_FALSE(auth.setSecurityPolicy({2, 60, 120}, &err));
    EXPECT_FALSE(auth.setUserRole("operator", UserRole::MaintenanceEngineer, &err));
    EXPECT_FALSE(auth.createUser("tempuser", "Temp", "Temp#2026", UserRole::Operator, false, &err));

    // Old password still authenticates; new password fails; policy & role unchanged!
    EXPECT_TRUE(auth.authenticate("admin", "OldAdmin#2026").ok);
    EXPECT_FALSE(auth.authenticate("admin", "NewAdmin#9999").ok);
    EXPECT_EQ(auth.securityPolicy().maxFailedAttempts, 5);
    EXPECT_EQ(auth.securityPolicy().idleTimeoutSeconds, 900);
    bool opUnchanged = false;
    for (const auto &u : auth.users()) {
        if (u.userId == "operator") opUnchanged = (u.role == UserRole::Operator);
    }
    EXPECT_TRUE(opUnchanged);
}

TEST(CtAcquisitionTest, UserInputEventsRenewIdleTimeoutWhileBackgroundPollingDoesNot) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    std::atomic<std::int64_t> fakeClockMs{1'700'000'000'000LL};

    ct::acq::RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.projectRoot = std::filesystem::path(dir.path().toStdWString()) / L"project";
    opts.authStorePath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    opts.authClockMsFn = [&fakeClockMs]() { return fakeClockMs.load(std::memory_order_acquire); };
    opts.simulatedMotionStepMs = 1;
    opts.simulatedSourceSettleMs = 2;
    ct::acq::AcquisitionRuntime rt(opts);

    workbench::ApplicationInfo appInfo;
    appInfo.organizationId = QStringLiteral("ctstudio-idle-test");
    appInfo.applicationId = QStringLiteral("idle-activity-test");
    appInfo.displayName = QStringLiteral("IdleActivityTest");
    workbench::WorkbenchShell shell(appInfo);
    ct::DeviceModule devMod(shell, &rt);
    ASSERT_TRUE(shell.registerModule(devMod));

    ASSERT_TRUE(rt.auth().authenticate("engineer", "engineer").ok);
    EXPECT_EQ(rt.devices().currentRole(), UserRole::MaintenanceEngineer);
    EXPECT_FALSE(rt.auth().isLocked());

    // Advance 899s with only background polling (no user input) -> still unlocked, but idle clock is near 900s.
    fakeClockMs.fetch_add(899'000LL, std::memory_order_acq_rel);
    devMod.refreshPanelsAndLiveStream();
    EXPECT_FALSE(rt.auth().isLocked());

    // Genuine keyboard input on a widget renews idle activity via DeviceModule's application event filter!
    ct::ui::LoginDialog targetWidget(&rt.auth(), false, shell.window());
    QKeyEvent keyEv(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier, QStringLiteral("a"));
    QCoreApplication::sendEvent(&targetWidget, &keyEv);

    // Advance past 900s from login (t = 901s, only 2s after real key event) -> MUST stay unlocked!
    fakeClockMs.fetch_add(2'000LL, std::memory_order_acq_rel);
    devMod.refreshPanelsAndLiveStream();
    EXPECT_FALSE(rt.auth().isLocked());
    EXPECT_EQ(rt.devices().currentRole(), UserRole::MaintenanceEngineer);

    // Background polling only, no user input for 901s -> locks to Operator cleanly!
    fakeClockMs.fetch_add(901'000LL, std::memory_order_acq_rel);
    devMod.refreshPanelsAndLiveStream();
    EXPECT_TRUE(rt.auth().isLocked());
    EXPECT_TRUE(rt.devices().isSessionLocked());
    EXPECT_EQ(rt.devices().currentRole(), UserRole::Operator);
}

TEST(CtAcquisitionTest, OperatorMustNotChangeApprovedLineMotion) {
    TestEnv env(1, 2, UserRole::MaintenanceEngineer);
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->auth().authenticate("engineer", "engineer").ok);
    ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P300_LINE, false).ok());

    auto &acq = env.rt->acquisition();
    const auto approvedOpt = acq.defaultApprovedRecipe(PairId::P300_LINE, ScanKind::LineDR);
    ASSERT_TRUE(approvedOpt.has_value());

    ASSERT_TRUE(env.rt->auth().authenticate("operator", "operator").ok);
    EXPECT_TRUE(acq.isApprovedRecipeExactMatch(*approvedOpt));
    ASSERT_TRUE(acq.startRun(*approvedOpt).ok());
    EXPECT_EQ(acq.waitForCurrentRun().state, RunState::Completed);

    auto assertLineFieldRejected = [&](const char *fieldName,
                                       const std::function<void(ScanRecipe &)> &mutate) {
        ScanRecipe tampered = *approvedOpt;
        mutate(tampered);
        EXPECT_FALSE(acq.isApprovedRecipeExactMatch(tampered)) << fieldName;
        EXPECT_FALSE(acq.validateRecipe(tampered).passed) << fieldName;
        const auto res = acq.startRun(tampered);
        EXPECT_FALSE(res.ok()) << fieldName;
        EXPECT_EQ(res.error.category, ErrorCategory::PermissionDenied) << fieldName;
    };

    assertLineFieldRejected("velocityMmPerSec", [](ScanRecipe &r) {
        r.lineTrajectory.velocityMmPerSec += 15.0;
    });
    assertLineFieldRejected("accelerationMmPerSec2", [](ScanRecipe &r) {
        r.lineTrajectory.accelerationMmPerSec2 += 80.0;
    });
    assertLineFieldRejected("maxSyncErrorMm", [](ScanRecipe &r) {
        r.lineTrajectory.maxSyncErrorMm *= 4.0;
    });
    assertLineFieldRejected("trajectoryVersion", [](ScanRecipe &r) {
        r.lineTrajectory.trajectoryVersion = "v2-unapproved";
    });
}

TEST(CtAcquisitionTest, CredentialWriteFailureMustNotDisableLockout) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    std::atomic<std::int64_t> fakeClockMs{1'700'000'000'000LL};
    const auto storePath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    ct::security::UserAuthService auth(
        storePath, [&fakeClockMs]() { return fakeClockMs.load(std::memory_order_acquire); }, 1000);
    ASSERT_TRUE(auth.authenticate("admin", "admin").ok);
    ASSERT_TRUE(auth.changePassword("admin", "admin", "AdminLock#2026").ok);
    std::string err;
    ASSERT_TRUE(auth.setSecurityPolicy({2, 300, 900}, &err)) << err;
    auth.logout();

    // Replace users.json with a directory so disk writes fail deterministically on Windows!
    const QString qStore = QString::fromStdWString(storePath.wstring());
    ASSERT_TRUE(QFile::remove(qStore));
    ASSERT_TRUE(QDir().mkpath(qStore));
    const auto cleanupDir = qScopeGuard([&qStore]() { QDir().rmdir(qStore); });

    // Attempt 1 (wrong password) increments runtime failedAttempts even though write fails.
    const auto a1 = auth.authenticate("admin", "wrong-1");
    EXPECT_FALSE(a1.ok);
    EXPECT_FALSE(a1.lockedOut);

    // Attempt 2 reaches maxFailedAttempts=2 and locks out monotonically in memory!
    const auto a2 = auth.authenticate("admin", "wrong-2");
    EXPECT_FALSE(a2.ok);
    EXPECT_TRUE(a2.lockedOut);

    // Attempts 3..6 remain locked out.
    for (int i = 3; i <= 6; ++i) {
        const auto res = auth.authenticate("admin", "wrong-repeat");
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.lockedOut);
    }

    int failedCount = 0;
    std::int64_t lockedUntil = 0;
    for (const auto &u : auth.users()) {
        if (u.userId == "admin") {
            failedCount = u.failedAttempts;
            lockedUntil = u.lockedUntilEpochMs;
        }
    }
    EXPECT_GE(failedCount, 2);
    EXPECT_GT(lockedUntil, fakeClockMs.load());

    // Account/policy transaction rollbacks MUST NOT undo runtime lockout counters!
    EXPECT_FALSE(auth.setSecurityPolicy({5, 300, 900}, &err));
    const auto lockedCorrect = auth.authenticate("admin", "AdminLock#2026");
    EXPECT_FALSE(lockedCorrect.ok);
    EXPECT_TRUE(lockedCorrect.lockedOut);
}

TEST(CtAcquisitionTest, RecipeApprovalRevisionMustSurviveRestart) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto projRoot = std::filesystem::path(dir.path().toStdWString()) / L"project";
    const auto authPath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";

    ScanRecipe v1Area;
    ScanRecipe v2Area;
    ScanRecipe customApproved;
    {
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projRoot;
        opts.authStorePath = authPath;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);

        ASSERT_TRUE(rt.auth().authenticate("engineer", "engineer").ok);
        const auto v1Opt = rt.acquisition().defaultApprovedRecipe(PairId::P300_AREA, ScanKind::AreaDR);
        ASSERT_TRUE(v1Opt.has_value());
        v1Area = *v1Opt;

        ScanRecipe updated = v1Area;
        updated.tubeKv = 125.0;
        updated.tubeMicroAmp = 180.0;
        ASSERT_TRUE(rt.acquisition().approveRecipe(updated, &v2Area).ok());
        EXPECT_EQ(v2Area.recipeVersion, 2u);
        EXPECT_EQ(v2Area.approvedBy, "engineer");

        ScanRecipe customReq = v1Area;
        customReq.recipeId = "approved.custom.area_persist";
        customReq.recipeVersion = 0;
        customReq.name = "Custom Persisted Area DR";
        customReq.tubeKv = 135.0;
        ASSERT_TRUE(rt.acquisition().approveRecipe(customReq, &customApproved).ok());
        EXPECT_EQ(customApproved.recipeVersion, 1u);

        // Catalog write failure MUST roll back in-memory catalog atomically!
        rt.acquisition().setApprovedCatalogWriteFailureForTest(true);
        ScanRecipe failedEdit = v2Area;
        failedEdit.tubeKv = 145.0;
        const auto failRes = rt.acquisition().approveRecipe(failedEdit);
        EXPECT_FALSE(failRes.ok());
        EXPECT_EQ(failRes.error.category, ErrorCategory::Storage);
        rt.acquisition().setApprovedCatalogWriteFailureForTest(false);

        const auto activeNow = rt.acquisition().defaultApprovedRecipe(PairId::P300_AREA, ScanKind::AreaDR);
        ASSERT_TRUE(activeNow.has_value());
        EXPECT_DOUBLE_EQ(activeNow->tubeKv, 125.0);
        EXPECT_EQ(activeNow->recipeVersion, 2u);
    }

    // Reconstruct AcquisitionRuntime on same projectRoot -> v2 & custom recipes MUST survive!
    {
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projRoot;
        opts.authStorePath = authPath;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt2(opts);

        ASSERT_TRUE(rt2.acquisition().isApprovedCatalogAvailable());
        ASSERT_TRUE(rt2.auth().authenticate("operator", "operator").ok);

        const auto reloadedDefault =
            rt2.acquisition().defaultApprovedRecipe(PairId::P300_AREA, ScanKind::AreaDR);
        ASSERT_TRUE(reloadedDefault.has_value());
        EXPECT_EQ(reloadedDefault->recipeVersion, 2u);
        EXPECT_DOUBLE_EQ(reloadedDefault->tubeKv, 125.0);
        EXPECT_DOUBLE_EQ(reloadedDefault->tubeMicroAmp, 180.0);
        EXPECT_EQ(reloadedDefault->approvedBy, "engineer");

        // Replaced v1 (120 kV) MUST stay rejected after restart!
        EXPECT_FALSE(rt2.acquisition().isApprovedRecipeExactMatch(v1Area));
        EXPECT_EQ(rt2.acquisition().startRun(v1Area).error.category, ErrorCategory::PermissionDenied);

        // Persisted v2 & custom recipe MUST succeed for Operator after restart!
        EXPECT_TRUE(rt2.acquisition().isApprovedRecipeExactMatch(v2Area));
        ASSERT_TRUE(rt2.acquisition().startRun(v2Area).ok());
        EXPECT_EQ(rt2.acquisition().waitForCurrentRun().state, RunState::Completed);

        const auto reloadedCustom = rt2.acquisition().approvedRecipe("approved.custom.area_persist");
        ASSERT_TRUE(reloadedCustom.has_value());
        EXPECT_DOUBLE_EQ(reloadedCustom->tubeKv, 135.0);
        ASSERT_TRUE(rt2.acquisition().startRun(*reloadedCustom).ok());
        EXPECT_EQ(rt2.acquisition().waitForCurrentRun().state, RunState::Completed);
    }

    // Corrupt approved_recipes.json -> fail closed WITHOUT overwriting damaged bytes!
    const auto catalogPath = projRoot / L"approved_recipes.json";
    const QString qCat = QString::fromStdWString(catalogPath.wstring());
    const QByteArray rawCorrupt("{\"formatVersion\": 1, \"recipes\": [ CORRUPTED");
    {
        QFile f(qCat);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(rawCorrupt), rawCorrupt.size());
    }
    {
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projRoot;
        opts.authStorePath = authPath;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rtBroken(opts);

        EXPECT_FALSE(rtBroken.acquisition().isApprovedCatalogAvailable());
        EXPECT_FALSE(rtBroken.acquisition().approvedCatalogError().empty());
        EXPECT_TRUE(rtBroken.acquisition().approvedRecipes().empty());
        EXPECT_FALSE(rtBroken.acquisition().validateRecipe(v2Area).passed);
        EXPECT_EQ(rtBroken.acquisition().startRun(v2Area).error.category, ErrorCategory::Storage);
        ASSERT_TRUE(rtBroken.auth().authenticate("engineer", "engineer").ok);
        EXPECT_EQ(rtBroken.acquisition().approveRecipe(v2Area).error.category, ErrorCategory::Storage);

        QFile f(qCat);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        EXPECT_EQ(f.readAll(), rawCorrupt);
    }
}

TEST(CtAcquisitionTest, RecoveryAuditFailureMustNotSilentlyResetCredentials) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto storePath =
        std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    std::string recoveryKey;
    {
        ct::security::UserAuthService seed(storePath, {}, 1000);
        ASSERT_TRUE(seed.isStoreAvailable());
        ASSERT_TRUE(seed.authenticate("admin", "admin").ok);
        ASSERT_TRUE(seed.changePassword("admin", "admin", "ProdAdmin#2026").ok);
        std::string keyErr;
        recoveryKey = seed.provisionRecoveryKey(&keyErr);
        ASSERT_FALSE(recoveryKey.empty()) << keyErr;
    }

    const QString qStore = QString::fromStdWString(storePath.wstring());
    const QString qAudit = qStore + QStringLiteral(".recovery.audit.jsonl");
    const QByteArray rawCorrupt("{\"formatVersion\": 1, \"users\": [ CORRUPTED_FOR_AUDIT");
    {
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(rawCorrupt), rawCorrupt.size());
    }

    // 1. Pre-commit audit block: turn users.json.recovery.audit.jsonl into a directory!
    ASSERT_TRUE(QDir().mkpath(qAudit));
    {
        ct::security::UserAuthService broken(storePath, {}, 1000);
        ASSERT_FALSE(broken.isStoreAvailable());

        std::string err;
        EXPECT_FALSE(broken.resetCorruptedStoreForRecovery(
            "audit-dir-block-key", recoveryKey, &err));
        EXPECT_FALSE(err.empty());
        EXPECT_FALSE(broken.isStoreAvailable());

        std::string offErr;
        EXPECT_FALSE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "audit-dir-block-offline", &offErr));
        EXPECT_FALSE(offErr.empty());

        // Corrupted users.json on disk MUST remain completely untouched (no reset!).
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        EXPECT_EQ(f.readAll(), rawCorrupt);
    }

#ifdef CT_STUDIO_EXECUTABLE
    const QString cliExe = QString::fromUtf8(CT_STUDIO_EXECUTABLE);
    ASSERT_TRUE(QFile::exists(cliExe)) << cliExe.toStdString();
    {
        QProcess proc;
        proc.start(cliExe, {QStringLiteral("--recover-auth-store"), qStore,
                            QStringLiteral("--recovery-reason"),
                            QStringLiteral("cli-audit-dir-blocked")});
        ASSERT_TRUE(proc.waitForFinished(15000));
        EXPECT_NE(proc.exitCode(), 0);
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        EXPECT_EQ(f.readAll(), rawCorrupt);
    }
#endif

    // Remove directory block before testing post-commit partial-recovery failure.
    ASSERT_TRUE(QDir().rmdir(qAudit));

    // 2. Post-commit audit write failure MUST NOT claim success; must report backup + stay unavailable!
    {
        ct::security::UserAuthService broken(storePath, {}, 1000);
        ASSERT_FALSE(broken.isStoreAvailable());
        broken.setRecoveryAuditWriteFailureForTest(true);
        std::string err;
        EXPECT_FALSE(broken.resetCorruptedStoreForRecovery(
            "post-commit-audit-fault", recoveryKey, &err));
        EXPECT_NE(err.find(".corrupt."), std::string::npos) << err;
        EXPECT_FALSE(broken.isStoreAvailable());
        broken.setRecoveryAuditWriteFailureForTest(false);
    }

    // Re-corrupt and verify clean CLI offline recovery + durable audit line when audit log is writable.
    {
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(rawCorrupt), rawCorrupt.size());
    }
#ifdef CT_STUDIO_EXECUTABLE
    {
        QProcess proc;
        proc.start(cliExe, {QStringLiteral("--recover-auth-store"), qStore,
                            QStringLiteral("--recovery-reason"),
                            QStringLiteral("cli-recovery-verified")});
        ASSERT_TRUE(proc.waitForFinished(15000));
        EXPECT_EQ(proc.exitCode(), 0) << proc.readAllStandardError().toStdString();
    }
#else
    {
        std::string err;
        ASSERT_TRUE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "cli-recovery-verified", &err)) << err;
    }
#endif

    ct::security::UserAuthService healthy(storePath, {}, 1000);
    EXPECT_TRUE(healthy.isStoreAvailable());
    EXPECT_TRUE(healthy.authenticate("operator", "operator").ok);

    QFile af(qAudit);
    ASSERT_TRUE(af.open(QIODevice::ReadOnly));
    const QString auditText = QString::fromUtf8(af.readAll());
    EXPECT_TRUE(auditText.contains(QStringLiteral("cli-recovery-verified")));
    EXPECT_TRUE(auditText.contains(QStringLiteral("backupPath")));
}

TEST(CtAcquisition, Varex4343FullIntegrationAndDiagnostics) {
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());
    const std::filesystem::path root(tempDir.path().toStdWString());

    // 1. Local path & PE x64 diagnostics (read-only, never connects hardware)
    {
        D4343AdapterOptions simOpts;
        simOpts.useRealHardware = false;
        const auto simDiag = VarexD4343Adapter::diagnoseOptions(simOpts);
        EXPECT_TRUE(simDiag.ready);

        D4343AdapterOptions badReal;
        badReal.useRealHardware = true;
        const auto missingDiag = VarexD4343Adapter::diagnoseOptions(badReal);
        EXPECT_FALSE(missingDiag.ready);

        const auto sdkDir = root / L"fake_sdk";
        const auto cfgDir = root / L"orig_cfg_a";
        const auto cfgDirB = root / L"orig_cfg_b";
        std::filesystem::create_directories(sdkDir);
        std::filesystem::create_directories(cfgDir);
        std::filesystem::create_directories(cfgDirB);

        // Minimal synthetic PE x64 header for VirtCp64.dll validation
        {
            std::vector<std::uint8_t> pe(256, 0);
            pe[0] = 'M'; pe[1] = 'Z';
            pe[60] = 0x80; // e_lfanew = 128
            pe[128] = 'P'; pe[129] = 'E'; pe[130] = 0; pe[131] = 0;
            pe[132] = 0x64; pe[133] = 0x86; // IMAGE_FILE_MACHINE_AMD64 (0x8664)
            std::ofstream dllOut(sdkDir / L"VirtCp64.dll", std::ios::binary | std::ios::trunc);
            dllOut.write(reinterpret_cast<const char *>(pe.data()), static_cast<std::streamsize>(pe.size()));
        }
        {
            std::ofstream ini(cfgDir / L"HcpConfig.ini");
            ini << "[Mode0]\n";
        }
        {
            std::ofstream ini(cfgDirB / L"HcpConfig.ini");
            ini << "[Mode0]\n";
        }

        const auto workA = VarexD4343Adapter::suggestedWorkingDirectory(root, cfgDir);
        const auto workB = VarexD4343Adapter::suggestedWorkingDirectory(root, cfgDirB);
        EXPECT_NE(workA, workB);

        D4343AdapterOptions validReal;
        validReal.useRealHardware = true;
        validReal.sdkDirectory = sdkDir;
        validReal.configDirectory = cfgDir;
        validReal.workDirectory = workA;
        const auto okDiag = VarexD4343Adapter::diagnoseOptions(validReal);
        EXPECT_EQ(okDiag.ready, okDiag.vcpBackendCompiled);

        // Overlapping working directory must be rejected
        D4343AdapterOptions overlapReal = validReal;
        overlapReal.workDirectory = cfgDir / L"nested";
        EXPECT_FALSE(VarexD4343Adapter::diagnoseOptions(overlapReal).ready);

        // Mismatched .varex-config-source marker must be rejected
        std::filesystem::create_directories(workA);
        {
            std::ofstream marker(workA / L".varex-config-source");
            marker << "C:/some/other/config\n";
        }
        EXPECT_FALSE(VarexD4343Adapter::diagnoseOptions(validReal).ready);
    }

    // 2. Save & reload hardware.json preserving sibling sections
    {
        const auto hwPath = root / L"hardware.json";
        {
            std::ofstream f(hwPath);
            f << R"({
                "formatVersion": 1,
                "useRealHardware": false,
                "s300": { "useRealCom": false, "plcIpAddress": "192.168.1.50" }
            })";
        }
        D4343AdapterOptions saveOpts;
        saveOpts.useRealHardware = true;
        saveOpts.expectedSerial = "00:11:22:33:44:55";
        saveOpts.sdkDirectory = root / L"fake_sdk";
        saveOpts.configDirectory = root / L"orig_cfg_a";
        saveOpts.workDirectory = root / L"work_saved";
        saveOpts.connectTimeoutMs = 15000;
        ASSERT_TRUE(saveD4343HardwareConfigFile(hwPath, saveOpts).ok());

        RuntimeOptions loaded;
        ASSERT_TRUE(loadHardwareConfigFile(hwPath, loaded).ok());
        EXPECT_EQ(loaded.s300Options.plcIpAddress, "192.168.1.50");
        ASSERT_TRUE(loaded.d4343UseRealHardware.has_value());
        EXPECT_TRUE(*loaded.d4343UseRealHardware);
        EXPECT_EQ(loaded.d4343Options.expectedSerial, "00:11:22:33:44:55");
        EXPECT_EQ(loaded.d4343Options.connectTimeoutMs, 15000);
        EXPECT_EQ(loaded.d4343Options.sdkDirectory, saveOpts.sdkDirectory);
    }

    // 3. Full simulated end-to-end DeviceManager + DetectorDirectSession + Calibration + Templates
    RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.projectRoot = root / L"proj_full";
    opts.hardwareConfigPath = root / L"proj_full" / L"hardware.json";
    AcquisitionRuntime rt(opts);

    // Operator denied from modifying mode/corrections/calibration/templates
    rt.devices().setActiveUser("operator", UserRole::Operator, false);
    DetectorConfigureParams cfg;
    cfg.modeId = 1;
    cfg.rateHz = 20.0;
    cfg.enableOffsetCorr = true;
    cfg.enableGainCorr = false;
    cfg.enableDefectCorr = true;
    EXPECT_EQ(rt.devices().configureDetector(DetectorId::D4343, cfg).error.category,
              ErrorCategory::PermissionDenied);
    EXPECT_EQ(rt.devices().setDetectorCorrections(DetectorId::D4343, true, false, true).error.category,
              ErrorCategory::PermissionDenied);
    EXPECT_EQ(rt.devices().startDetectorCalibration(DetectorId::D4343, false, 4).error.category,
              ErrorCategory::PermissionDenied);

    // Switch to Engineer
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
    ASSERT_TRUE(rt.devices().configureDetector(DetectorId::D4343, cfg).ok());
    ASSERT_TRUE(rt.devices().queryDetector(DetectorId::D4343).ok());
    auto snap = rt.d4343().snapshot();
    EXPECT_EQ(snap.selectedModeId, 1);
    EXPECT_TRUE(snap.correctionState.hardwareOffset);
    EXPECT_FALSE(snap.correctionState.hardwareGain);
    EXPECT_TRUE(snap.correctionState.hardwareDefect);
    EXPECT_TRUE(snap.supportsTemplateManagement);
    EXPECT_GE(snap.capabilities.modes.size(), 2u);

    // Finite direct capture streams preview packets and releases lease on completion
    DetectorConfigureParams directCfg = cfg;
    directCfg.modeId = 0;
    directCfg.rateHz = 50.0;
    directCfg.targetCount = 3;
    directCfg.trigger = TriggerMode::FreeRunning;
    directCfg.policy = QueuePolicy::Lossless;
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, directCfg, "TestGrab").ok());
    ASSERT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(5000)));
    const auto dSnap = rt.detectorDirect().snapshot();
    EXPECT_FALSE(dSnap.active);
    EXPECT_EQ(dSnap.receivedFrames, 3u);
    ASSERT_TRUE(dSnap.latestFrame.has_value());
    EXPECT_TRUE(rt.acquisition().takeLatestPreview().has_value());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // Continuous direct preview + lease exclusivity + unconditional stop even when session locked
    DetectorConfigureParams liveCfg = directCfg;
    liveCfg.targetCount = 0;
    liveCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, liveCfg, "TestLive").ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT_TRUE(rt.detectorDirect().isActive());
    EXPECT_EQ(rt.d4343().snapshot().activeConfig.maxQueueBytes, areaReceiveBytes);
    EXPECT_LE(rt.d4343().snapshot().queuedItems, 1u);
    // Formal ScanRecipe must be blocked while direct capture holds exclusive detector lease
    ScanRecipe blockedRecipe;
    blockedRecipe.pair = PairId::P300_AREA;
    blockedRecipe.kind = ScanKind::AreaPreview;
    EXPECT_FALSE(rt.acquisition().validateRecipe(blockedRecipe, false).passed);
    // Lock session: Stop MUST still succeed unconditionally
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, true);
    ASSERT_TRUE(rt.detectorDirect().stopCapture("Locked safety stop").ok());
    EXPECT_FALSE(rt.detectorDirect().isActive());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // RAD software-triggered capture
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
    DetectorConfigureParams radCfg = directCfg;
    radCfg.trigger = TriggerMode::SoftwareHandshake;
    radCfg.targetCount = 2;
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, radCfg, "TestRad").ok());
    ASSERT_TRUE(rt.detectorDirect().triggerSoftwareExposure().ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    ASSERT_TRUE(rt.detectorDirect().triggerSoftwareExposure().ok());
    ASSERT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(5000)));
    EXPECT_EQ(rt.detectorDirect().snapshot().receivedFrames, 2u);

    // Offset calibration (Dark Field) auto-completes and releases Maintenance lease
    ASSERT_TRUE(rt.devices().startDetectorCalibration(DetectorId::D4343, false, 4).ok());
    bool offsetDone = false;
    for (int i = 0; i < 80; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!rt.d4343().snapshot().calibrating) {
            // Completion can arrive between two snapshots. Sync after observing it.
            rt.devices().syncDetectorCalibrationLease(DetectorId::D4343);
            offsetDone = true;
            break;
        }
    }
    EXPECT_TRUE(offsetDone);
    EXPECT_EQ(rt.d4343().snapshot().calibrationProgress.stage, DetectorCalibrationStage::Completed);
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // Interactive Gain calibration: AwaitingXRayOn -> FlatField -> AwaitingXRayOff -> DarkField -> Completed
    ASSERT_TRUE(rt.devices().startDetectorCalibration(DetectorId::D4343, true, 4).ok());
    bool sawAwaitOn = false;
    for (int i = 0; i < 60; ++i) {
        if (rt.d4343().snapshot().calibrationProgress.stage == DetectorCalibrationStage::AwaitingXRayOn) {
            sawAwaitOn = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    ASSERT_TRUE(sawAwaitOn);
    ASSERT_TRUE(rt.devices().confirmDetectorCalibrationXRay(DetectorId::D4343, true).ok());

    bool sawAwaitOff = false;
    for (int i = 0; i < 60; ++i) {
        if (rt.d4343().snapshot().calibrationProgress.stage == DetectorCalibrationStage::AwaitingXRayOff) {
            sawAwaitOff = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    ASSERT_TRUE(sawAwaitOff);
    ASSERT_TRUE(rt.devices().confirmDetectorCalibrationXRay(DetectorId::D4343, false).ok());

    bool gainDone = false;
    for (int i = 0; i < 80; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!rt.d4343().snapshot().calibrating) {
            // Completion can arrive between two snapshots. Sync after observing it.
            rt.devices().syncDetectorCalibrationLease(DetectorId::D4343);
            gainDone = true;
            break;
        }
    }
    EXPECT_TRUE(gainDone);
    EXPECT_EQ(rt.d4343().snapshot().calibrationProgress.stage, DetectorCalibrationStage::Completed);
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // Locked-session unconditional cancel of Gain calibration
    ASSERT_TRUE(rt.devices().startDetectorCalibration(DetectorId::D4343, true, 4).ok());
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, true);
    ASSERT_TRUE(rt.devices().cancelDetectorCalibration(DetectorId::D4343).ok());
    EXPECT_FALSE(rt.d4343().snapshot().calibrating);
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

    // Template export & import round-trip (Offset / Gain / Defect)
    for (const auto kind : {DetectorTemplateKind::Offset,
                            DetectorTemplateKind::Gain,
                            DetectorTemplateKind::Defect}) {
        const auto pkg = root / (std::string("tpl_") + toString(kind));
        const auto expRes = rt.devices().exportDetectorTemplate(DetectorId::D4343, kind, pkg);
        ASSERT_TRUE(expRes.ok()) << "kind=" << toString(kind)
                                 << " cat=" << static_cast<int>(expRes.error.category)
                                 << " code=" << expRes.error.nativeCode
                                 << " msg=" << expRes.error.message;
        EXPECT_TRUE(std::filesystem::is_regular_file(pkg / L"manifest.txt"));
        EXPECT_TRUE(std::filesystem::is_regular_file(pkg / L"template.bin"));
        const auto impRes = rt.devices().importDetectorTemplate(DetectorId::D4343, kind, pkg);
        ASSERT_TRUE(impRes.ok()) << "kind=" << toString(kind)
                                 << " msg=" << impRes.error.message;
    }
    // Importing Offset package as Gain must fail with TemplateMismatch
    EXPECT_FALSE(rt.devices().importDetectorTemplate(
        DetectorId::D4343, DetectorTemplateKind::Gain, root / L"tpl_Offset").ok());

    // Reconfigure requires disconnect first, then persists to hardware.json
    D4343AdapterOptions newOpts = rt.d4343().options();
    newOpts.connectTimeoutMs = 12345;
    EXPECT_FALSE(rt.reconfigureD4343(newOpts, true).ok());
    ASSERT_TRUE(rt.devices().disconnectDetector(DetectorId::D4343).ok());
    ASSERT_TRUE(rt.reconfigureD4343(newOpts, true).ok());
    EXPECT_TRUE(std::filesystem::is_regular_file(rt.hardwareConfigPath()));
    ASSERT_TRUE(rt.devices().connectDetector(DetectorId::D4343).ok());

    // 4. Mixed-mode startup: real 4343HE stays disconnected until explicit connect, simulated devices connect cleanly
    RuntimeOptions mixedOpts;
    mixedOpts.useRealHardware = false;
    mixedOpts.d4343UseRealHardware = true;
    mixedOpts.projectRoot = root / L"proj_mixed";
    AcquisitionRuntime mixedRt(mixedOpts);
    EXPECT_TRUE(mixedRt.d4343StartupAutoConnect());
    EXPECT_EQ(mixedRt.d4343().snapshot().connection, ConnectionState::Disconnected);
    EXPECT_EQ(mixedRt.s300().snapshot().connection, ConnectionState::Connected);
    EXPECT_EQ(mixedRt.devices().systemState(), SystemState::Idle);
}

// Opt-in real-hardware no-X-ray commissioning test.
// Skipped unconditionally in offline CI/CTest unless CT_RUN_REAL_VAREX_NO_XRAY=1
// plus explicit SDK/config/work paths are supplied by an authorized operator.
TEST(CtAcquisition, Varex4343RealHardwareNoXRayCommissioning) {
    const QByteArray enabled = qgetenv("CT_RUN_REAL_VAREX_NO_XRAY");
    if (enabled != "1") {
        GTEST_SKIP() << "Offline default: set CT_RUN_REAL_VAREX_NO_XRAY=1 for authorized no-X-ray real hardware commissioning";
    }
    const QString sdkDir = QString::fromLocal8Bit(qgetenv("CT_VAREX_SDK_DIR"));
    const QString cfgDir = QString::fromLocal8Bit(qgetenv("CT_VAREX_CONFIG_DIR"));
    const QString workDir = QString::fromLocal8Bit(qgetenv("CT_VAREX_WORK_DIR"));
    ASSERT_FALSE(sdkDir.isEmpty());
    ASSERT_FALSE(cfgDir.isEmpty());
    ASSERT_FALSE(workDir.isEmpty());

    QTemporaryDir projTmp;
    ASSERT_TRUE(projTmp.isValid());
    const std::filesystem::path root(projTmp.path().toStdWString());

    RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.d4343UseRealHardware = true;
    opts.d4343Options.sdkDirectory = std::filesystem::path(sdkDir.toStdWString());
    opts.d4343Options.configDirectory = std::filesystem::path(cfgDir.toStdWString());
    opts.d4343Options.workDirectory = std::filesystem::path(workDir.toStdWString());
    opts.d4343Options.connectTimeoutMs = 20000;
    opts.projectRoot = root / L"real_hw_proj";

    const auto diag = VarexD4343Adapter::diagnoseOptions(opts.d4343Options);
    ASSERT_TRUE(diag.ready) << "Local path diagnostics failed";

    AcquisitionRuntime rt(opts);
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
    ASSERT_EQ(rt.d4343().snapshot().connection, ConnectionState::Disconnected);

    // 1. Connect over Ethernet and verify real identity & modes
    const auto connRes = rt.devices().connectDetector(DetectorId::D4343);
    ASSERT_TRUE(connRes.ok()) << connRes.error.message;
    const auto snap = rt.d4343().snapshot();
    EXPECT_FALSE(snap.identity.simulated);
    EXPECT_TRUE(snap.identity.hardwareConfirmed);
    EXPECT_FALSE(snap.identity.serialNumber.empty());
    ASSERT_FALSE(snap.capabilities.modes.empty());

    // 2. Refresh query
    ASSERT_TRUE(rt.devices().queryDetector(DetectorId::D4343).ok());

    // Choose fastest continuous mode (e.g. smallest resolution) for quick no-X-ray dark check
    DetectorModeCap chosen = snap.capabilities.modes.front();
    for (const auto &m : snap.capabilities.modes) {
        if (m.continuousSupported && m.width > 0 &&
            static_cast<std::uint64_t>(m.width) * m.height <
                static_cast<std::uint64_t>(chosen.width) * chosen.height) {
            chosen = m;
        }
    }

    // 3. Configure mode + corrections toggle
    DetectorConfigureParams cfg;
    cfg.modeId = chosen.modeId;
    cfg.rateHz = std::min(10.0, chosen.maxRateHz > 0.0 ? chosen.maxRateHz : chosen.nominalRateHz);
    cfg.trigger = TriggerMode::FreeRunning;
    cfg.targetCount = 3;
    cfg.policy = QueuePolicy::LatestPreview;
    cfg.enableOffsetCorr = false;
    cfg.enableGainCorr = false;
    cfg.enableDefectCorr = false;
    const auto cfgRes = rt.devices().configureDetector(DetectorId::D4343, cfg);
    ASSERT_TRUE(cfgRes.ok()) << cfgRes.error.message;

    // 4. Direct no-X-ray dark-field 3-frame grab via DetectorDirectSession -> Preview mailbox
    const auto capRes = rt.detectorDirect().startCapture(DetectorId::D4343, cfg, "RealDarkGrab");
    ASSERT_TRUE(capRes.ok()) << capRes.error.message;
    ASSERT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(15000)));
    const auto dSnap = rt.detectorDirect().snapshot();
    EXPECT_FALSE(dSnap.active);
    EXPECT_TRUE(dSnap.lastError.ok()) << dSnap.lastError.message;
    EXPECT_EQ(dSnap.receivedFrames, 3u);
    ASSERT_TRUE(dSnap.latestFrame.has_value());
    EXPECT_EQ(dSnap.latestFrame->width, chosen.width);
    EXPECT_EQ(dSnap.latestFrame->height, chosen.height);
    EXPECT_TRUE(rt.acquisition().takeLatestPreview().has_value());

    // 5. No-X-ray dark-field Offset calibration (8 frames, isolated working copy)
    const auto calStart = rt.devices().startDetectorCalibration(DetectorId::D4343, false, 8);
    ASSERT_TRUE(calStart.ok()) << calStart.error.message;
    bool calDone = false;
    for (int i = 0; i < 300; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        rt.devices().syncDetectorCalibrationLease(DetectorId::D4343);
        const auto cs = rt.d4343().snapshot();
        if (!cs.calibrating) {
            calDone = true;
            EXPECT_EQ(cs.calibrationProgress.stage, DetectorCalibrationStage::Completed)
                << cs.lastError.message;
            break;
        }
    }
    EXPECT_TRUE(calDone);
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // 6. Enable Offset correction after dark-field calibration & export Offset template
    ASSERT_TRUE(rt.devices().setDetectorCorrections(DetectorId::D4343, true, false, false).ok());
    const auto expDir = root / L"exported_offset_pkg";
    const auto expRes = rt.devices().exportDetectorTemplate(
        DetectorId::D4343, DetectorTemplateKind::Offset, expDir);
    ASSERT_TRUE(expRes.ok()) << expRes.error.message;
    EXPECT_TRUE(std::filesystem::is_regular_file(expDir / L"manifest.txt"));
    EXPECT_TRUE(std::filesystem::is_regular_file(expDir / L"template.bin"));

    // 7. Clean disconnect
    ASSERT_TRUE(rt.devices().disconnectDetector(DetectorId::D4343).ok());
    EXPECT_EQ(rt.d4343().snapshot().connection, ConnectionState::Disconnected);
}

TEST(CtAcquisition, S300XComFullIntegrationDiagnosticsAndR01OptIn) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const std::filesystem::path root(tmp.path().toStdWString());

    // 1. Read-only diagnostics for simulated and real X-COM options (never connects)
    S300XComOptions simOpts;
    simOpts.useRealCom = false;
    const auto simDiag = S300XComSource::diagnoseOptions(simOpts);
    EXPECT_TRUE(simDiag.ready);
    EXPECT_FALSE(simDiag.items.empty());

    S300XComOptions realOpts;
    realOpts.useRealCom = true;
    realOpts.plcIpAddress = "192.168.26.250";
    realOpts.comProgId = "XRAYWorXBaseCOM.TubeLoaderCOM";
    realOpts.connectTimeoutMs = 20000;
    realOpts.commandTimeoutMs = 9000;
    realOpts.maintenanceTimeoutMs = 180000;
    realOpts.allowTubeInterlockWithoutSafetyIo = false;
    const auto realDiag = S300XComSource::diagnoseOptions(realOpts);
    EXPECT_GE(realDiag.items.size(), 4u);

    // 2. Atomic hardware.json save preserves existing d4343 section and round-trips all s300 fields
    const auto cfgPath = root / L"hardware.json";
    D4343AdapterOptions dOpts;
    dOpts.useRealHardware = true;
    dOpts.connectTimeoutMs = 25000;
    ASSERT_TRUE(saveD4343HardwareConfigFile(cfgPath, dOpts).ok());
    realOpts.allowTubeInterlockWithoutSafetyIo = true;
    ASSERT_TRUE(saveS300HardwareConfigFile(cfgPath, realOpts).ok());

    RuntimeOptions loaded;
    ASSERT_TRUE(loadHardwareConfigFile(cfgPath, loaded).ok());
    ASSERT_TRUE(loaded.d4343UseRealHardware.has_value());
    EXPECT_TRUE(*loaded.d4343UseRealHardware);
    EXPECT_EQ(loaded.d4343Options.connectTimeoutMs, 25000);
    ASSERT_TRUE(loaded.s300UseRealCom.has_value());
    EXPECT_TRUE(*loaded.s300UseRealCom);
    EXPECT_EQ(loaded.s300Options.plcIpAddress, "192.168.26.250");
    EXPECT_EQ(loaded.s300Options.connectTimeoutMs, 20000);
    EXPECT_EQ(loaded.s300Options.commandTimeoutMs, 9000);
    EXPECT_EQ(loaded.s300Options.maintenanceTimeoutMs, 180000);
    EXPECT_TRUE(loaded.s300Options.allowTubeInterlockWithoutSafetyIo);

    // 3. Full simulated runtime lifecycle: connect, query, advanced control modes, maintenance, manual beam on/off
    RuntimeOptions rtOpts;
    rtOpts.useRealHardware = false;
    rtOpts.projectRoot = root / L"proj_s300";
    rtOpts.hardwareConfigPath = root / L"proj_s300" / L"hardware.json";
    AcquisitionRuntime rt(rtOpts);

    // Operator cannot reconfigure, set parameters, or manually emit
    rt.devices().setActiveUser("operator", UserRole::Operator, false);
    EXPECT_EQ(rt.devices().setSourceParametersAdvanced(
                  SourceId::S300, 120.0, 150.0, std::nullopt, SourceOutControlMode::TargetCurrent).error.category,
              ErrorCategory::PermissionDenied);
    EXPECT_EQ(rt.devices().manualSourceXRayOn(SourceId::S300).error.category,
              ErrorCategory::PermissionDenied);
    EXPECT_EQ(rt.reconfigureS300(simOpts, false).error.category, ErrorCategory::PermissionDenied);

    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
    ASSERT_TRUE(rt.devices().querySource(SourceId::S300).ok());
    const auto snap0 = rt.s300().snapshot();
    EXPECT_EQ(snap0.connection, ConnectionState::Connected);
    EXPECT_TRUE(snap0.hasReadWriteAccess);
    EXPECT_FALSE(snap0.ipAddress.empty());
    EXPECT_TRUE(snap0.capabilities.supportsRefresh);
    EXPECT_TRUE(snap0.capabilities.supportsCenterAll);

    // Advanced control modes (TargetCurrent, TargetPower, EmissionCurrent)
    ASSERT_TRUE(rt.devices().setSourceParametersAdvanced(
        SourceId::S300, 140.0, 200.0, std::nullopt, SourceOutControlMode::TargetCurrent).ok());
    EXPECT_DOUBLE_EQ(rt.s300().snapshot().demandKv, 140.0);
    EXPECT_DOUBLE_EQ(rt.s300().snapshot().demandMicroAmp, 200.0);

    ASSERT_TRUE(rt.devices().setSourceParametersAdvanced(
        SourceId::S300, 150.0, 200.0, 45.0, SourceOutControlMode::TargetPower).ok());
    EXPECT_EQ(rt.s300().snapshot().activeControlMode, SourceOutControlMode::TargetPower);

    ASSERT_TRUE(rt.devices().setSourceParametersAdvanced(
        SourceId::S300, 130.0, 180.0, std::nullopt, SourceOutControlMode::EmissionCurrent).ok());
    EXPECT_EQ(rt.s300().snapshot().activeControlMode, SourceOutControlMode::EmissionCurrent);

    // Maintenance routines (StartUp + Refresh + CenterAll)
    ASSERT_TRUE(rt.devices().runSourceMaintenanceWithOptions(
        SourceId::S300, SourceMaintenanceKind::StartUp, std::nullopt).ok());
    EXPECT_TRUE(rt.s300().snapshot().startupCompleted);
    ASSERT_TRUE(rt.devices().runSourceMaintenanceWithOptions(
        SourceId::S300, SourceMaintenanceKind::Refresh, 180.0).ok());
    ASSERT_TRUE(rt.devices().runSourceMaintenanceWithOptions(
        SourceId::S300, SourceMaintenanceKind::CenterAll, std::nullopt).ok());

    // Manual X-Ray ON acquires exclusive lease; OFF works unconditionally even when session is locked!
    ASSERT_TRUE(rt.devices().manualSourceXRayOn(SourceId::S300).ok());
    EXPECT_TRUE(rt.s300().snapshot().xrayActualOn.value_or(false));
    EXPECT_EQ(rt.devices().systemState(), SystemState::Maintenance);
    // Disconnect must be blocked while emitting / lease held
    EXPECT_FALSE(rt.devices().disconnectSource(SourceId::S300).ok());

    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, true);
    ASSERT_TRUE(rt.devices().manualSourceXRayOff(SourceId::S300).ok());
    EXPECT_TRUE(rt.s300().snapshot().confirmedXRayOff());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    ASSERT_TRUE(rt.devices().cancelSourceMaintenance(SourceId::S300).ok());
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

    // Co-operative lease: manual X-Ray ON + 4343HE DetectorDirectSession work together in BOTH orders!
    DetectorConfigureParams directCfg;
    directCfg.modeId = 0;
    directCfg.rateHz = 10.0;
    directCfg.trigger = TriggerMode::FreeRunning;
    directCfg.targetCount = 0;
    directCfg.policy = QueuePolicy::LatestPreview;
    // Order A: Direct preview active -> Manual X-Ray ON -> Manual X-Ray OFF -> Stop preview
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, directCfg, "CoLeaseA").ok());
    ASSERT_TRUE(rt.devices().manualSourceXRayOn(SourceId::S300).ok());
    EXPECT_TRUE(rt.s300().snapshot().xrayActualOn.value_or(false));
    ASSERT_TRUE(rt.devices().manualSourceXRayOff(SourceId::S300).ok());
    EXPECT_TRUE(rt.s300().snapshot().confirmedXRayOff());
    EXPECT_TRUE(rt.detectorDirect().isActive());
    EXPECT_EQ(rt.d4343().snapshot().activeConfig.maxQueueBytes, areaReceiveBytes);
    EXPECT_LE(rt.d4343().snapshot().queuedItems, 1u);
    ASSERT_TRUE(rt.detectorDirect().stopCapture("CoLeaseA done").ok());
    ASSERT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(3000)));
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    // Order B: Manual X-Ray ON -> Direct preview -> Stop preview -> Manual X-Ray OFF
    ASSERT_TRUE(rt.devices().manualSourceXRayOn(SourceId::S300).ok());
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, directCfg, "CoLeaseB").ok());
    ASSERT_TRUE(rt.detectorDirect().stopCapture("CoLeaseB done").ok());
    ASSERT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(3000)));
    EXPECT_EQ(rt.devices().systemState(), SystemState::Maintenance);
    ASSERT_TRUE(rt.devices().manualSourceXRayOff(SourceId::S300).ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // Reconfigure requires disconnect first, then persists to hardware.json
    S300XComOptions updatedOpts = rt.s300().currentOptions();
    updatedOpts.connectTimeoutMs = 16500;
    EXPECT_FALSE(rt.reconfigureS300(updatedOpts, true).ok());
    ASSERT_TRUE(rt.devices().disconnectSource(SourceId::S300).ok());
    EXPECT_EQ(rt.s300().snapshot().connection, ConnectionState::Disconnected);
    ASSERT_TRUE(rt.reconfigureS300(updatedOpts, true).ok());
    EXPECT_TRUE(std::filesystem::is_regular_file(rt.hardwareConfigPath()));
    ASSERT_TRUE(rt.devices().connectSource(SourceId::S300).ok());

    // 4. R01 strict default vs explicit tube-PLC-interlock opt-in gate
    struct MockRealSource final : IXRaySource {
        bool allowOptIn = false;
        bool interlockOk = true;
        bool vacuumOk = true;
        bool locking = false;
        SourceId sourceId() const noexcept override { return SourceId::S300; }
        SourceSnapshot snapshot() const override {
            SourceSnapshot s;
            s.identity.logicalId = "S300";
            s.identity.serialNumber = "REAL-SN-300";
            s.identity.simulated = false;
            s.identity.hardwareConfirmed = true;
            s.connection = ConnectionState::Connected;
            s.quality = DataQuality::Fresh;
            s.updatedAt = SteadyClock::now();
            s.hasReadAccess = true;
            s.hasReadWriteAccess = true;
            s.xrayActualOn = false;
            s.xrayReady = true;
            s.sourceInterlockOk = interlockOk;
            s.vacuumOk = vacuumOk;
            s.isLockingXray = locking;
            s.capabilities.configuredVacuum = true;
            s.allowTubeInterlockWithoutSafetyIo = allowOptIn;
            return s;
        }
        CommandResult connect() override { return CommandResult::success(); }
        CommandResult disconnect() override { return CommandResult::success(); }
        CommandResult configure(double, double, const CommandRequest &) override { return CommandResult::success(); }
        CommandResult selectFocus(FocalSpot, const CommandRequest &) override { return CommandResult::success(); }
        CommandResult prepare(const CommandRequest &) override { return CommandResult::success(); }
        CommandResult runMaintenance(SourceMaintenanceKind, const CommandRequest &) override { return CommandResult::success(); }
        CommandResult requestXRayOn(const CommandRequest &) override { return CommandResult::success(); }
        CommandResult requestXRayOff(std::uint64_t = 0) override { return CommandResult::success(); }
        CommandResult resetFault(const CommandRequest &) override { return CommandResult::success(); }
    };

    CalibrationCatalog cat;
    AlarmAuditService alarms;
    SafetyMonitorAdapter simSafety(false);
    S600Source simS600;
    MockRealSource mockRealS300;
    VarexD4343Adapter simDet;
    DLineDetector simLine;
    MotionControllerAdapter simMot;
    CollimatorAdapter simCol(false);
    FilterChangerAdapter simFlt(false);
    DeviceManager dm(HardwareSuite{&simS600, &mockRealS300, &simDet, &simLine,
                                   &simMot, &simCol, &simFlt, &simSafety},
                     cat, alarms);
    ASSERT_TRUE(dm.connectAll().ok());

    // Default (allowOptIn == false): R01 rejects allowXRay=true with simulated SafetyMonitor
    DeviceLease lease{};
    const auto strictReject = dm.acquireLease("test", SystemState::Maintenance, true, false, false, &lease);
    EXPECT_FALSE(strictReject.ok());
    EXPECT_EQ(strictReject.error.category, ErrorCategory::Interlock);

    // Opt-in enabled, but tube interlock open -> STILL REJECTED!
    mockRealS300.allowOptIn = true;
    mockRealS300.interlockOk = false;
    EXPECT_FALSE(dm.acquireLease("test", SystemState::Maintenance, true, false, false, &lease).ok());

    // Opt-in enabled, interlock closed, but vacuum fault -> STILL REJECTED!
    mockRealS300.interlockOk = true;
    mockRealS300.vacuumOk = false;
    EXPECT_FALSE(dm.acquireLease("test", SystemState::Maintenance, true, false, false, &lease).ok());

    // Opt-in enabled AND tube hardware interlock/vacuum/flashover all clear -> PERMITTED!
    mockRealS300.vacuumOk = true;
    ASSERT_TRUE(dm.acquireLease("test", SystemState::Maintenance, true, false, false, &lease).ok());
    dm.releaseLease(lease.leaseId, SystemState::Idle);
    dm.disconnectAll();

    // 5. Mixed-mode startup: real S300 stays disconnected until explicit connect, simulated devices connect
    RuntimeOptions mixedOpts;
    mixedOpts.useRealHardware = false;
    mixedOpts.s300UseRealCom = true;
    mixedOpts.s300Options.plcIpAddress = "192.168.26.250";
    mixedOpts.projectRoot = root / L"proj_mixed_s300";
    AcquisitionRuntime mixedRt(mixedOpts);
    EXPECT_TRUE(mixedRt.s300StartupAutoConnect());
    EXPECT_EQ(mixedRt.s300().snapshot().connection, ConnectionState::Disconnected);
    EXPECT_EQ(mixedRt.d4343().snapshot().connection, ConnectionState::Connected);
    EXPECT_EQ(mixedRt.devices().systemState(), SystemState::Idle);
}

// Opt-in strictly NO-X-RAY real-hardware X-RAY WorX S300 commissioning test.
// Skipped unconditionally in offline CI/CTest unless CT_RUN_REAL_S300_NO_XRAY=1.
// NEVER commands XRayOn, NEVER runs StartUp/Refresh/maintenance, NEVER modifies COM registration!
TEST(CtAcquisition, S300RealHardwareNoXRayCommissioning) {
    if (qgetenv("CT_RUN_REAL_S300_NO_XRAY") != "1") {
        GTEST_SKIP() << "Offline default: set CT_RUN_REAL_S300_NO_XRAY=1 for authorized read-only no-X-ray S300 commissioning";
    }
    const QString ipEnv = QString::fromLocal8Bit(qgetenv("CT_S300_IP")).trimmed();
    const std::string plcIp = ipEnv.isEmpty() ? std::string("192.168.26.250") : ipEnv.toStdString();

    QTemporaryDir projTmp;
    ASSERT_TRUE(projTmp.isValid());
    const std::filesystem::path root(projTmp.path().toStdWString());

    RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.s300UseRealCom = true;
    opts.s300Options.useRealCom = true;
    opts.s300Options.plcIpAddress = plcIp;
    opts.s300Options.connectTimeoutMs = 20000;
    opts.s300Options.allowTubeInterlockWithoutSafetyIo = false; // Strict R01!
    opts.projectRoot = root / L"real_s300_proj";

    const auto diag = S300XComSource::diagnoseOptions(opts.s300Options);
    ASSERT_TRUE(diag.comBackendCompiled) << "XRayWorX::Core built without XRAYWORX_SDK_ROOT";
    ASSERT_TRUE(diag.progIdRegistered) << "XRAYWorXBaseCOM.TubeLoaderCOM not registered";
    ASSERT_TRUE(diag.ready) << "Local S300 diagnostics failed";

    AcquisitionRuntime rt(opts);
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
    ASSERT_EQ(rt.s300().snapshot().connection, ConnectionState::Disconnected);

    // 1. Read-only connect over X-COM
    const auto connRes = rt.devices().connectSource(SourceId::S300);
    ASSERT_TRUE(connRes.ok()) << connRes.error.message;

    // 2. Verify real telemetry, limits, and confirmed X-Ray OFF
    ASSERT_TRUE(rt.devices().querySource(SourceId::S300).ok());
    const auto snap = rt.s300().snapshot();
    EXPECT_FALSE(snap.identity.simulated);
    EXPECT_TRUE(snap.identity.hardwareConfirmed);
    EXPECT_EQ(snap.connection, ConnectionState::Connected);
    EXPECT_FALSE(snap.identity.serialNumber.empty());
    EXPECT_TRUE(snap.hasReadAccess);
    EXPECT_TRUE(snap.confirmedXRayOff()) << "Expected tube X-Ray to be confirmed OFF during no-X-ray commissioning";

    std::fprintf(stdout,
                 "[S300 Live No-XRay] SN=%s IP=%s Base=%s PLC=%s TubeState=%s "
                 "Access(R=%d,RW=%d) IL=%d Vac=%d(%.3g) C1=%d C2=%d XRayOn=%d Ready=%d\n",
                 snap.identity.serialNumber.c_str(),
                 snap.ipAddress.c_str(),
                 snap.baseVersion.c_str(),
                 snap.plcVersion.c_str(),
                 toString(snap.tubeState),
                 snap.hasReadAccess ? 1 : 0,
                 snap.hasReadWriteAccess ? 1 : 0,
                 snap.sourceInterlockOk ? 1 : 0,
                 snap.vacuumOk ? 1 : 0,
                 snap.vacuumValue,
                 snap.cooling1Ok ? 1 : 0,
                 snap.cooling2Ok ? 1 : 0,
                 snap.xrayActualOn.value_or(true) ? 1 : 0,
                 snap.xrayReady ? 1 : 0);
    std::fflush(stdout);

    // 3. Verify strict R01 blocks real emission lease while SafetyMonitor is simulated
    DeviceLease lease{};
    const auto blocked = rt.devices().acquireLease(
        "r01_probe", SystemState::Maintenance, true, false, false, &lease);
    EXPECT_FALSE(blocked.ok());
    EXPECT_EQ(blocked.error.category, ErrorCategory::Interlock);

    // 4. Clean disconnect
    ASSERT_TRUE(rt.devices().disconnectSource(SourceId::S300).ok());
    EXPECT_EQ(rt.s300().snapshot().connection, ConnectionState::Disconnected);
}

TEST(CtAcquisition, AuditRegressionFixesVerified) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const std::filesystem::path root(tmp.path().toStdWString());

    RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.projectRoot = root / L"audit_proj";
    opts.hardwareConfigPath = root / L"audit_proj" / L"hardware.json";
    opts.simulatedMotionStepMs = 1;
    opts.simulatedSourceSettleMs = 2;
    AcquisitionRuntime rt(opts);
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

    // 1. VarexD4343Adapter::query() preserves user-configured rate, trigger & corrections
    DetectorConfigureParams cfg;
    cfg.modeId = 0;
    cfg.rateHz = 4.5;
    cfg.trigger = TriggerMode::SoftwareHandshake;
    cfg.enableOffsetCorr = true;
    cfg.enableGainCorr = false;
    cfg.enableDefectCorr = true;
    ASSERT_TRUE(rt.devices().configureDetector(DetectorId::D4343, cfg).ok());
    ASSERT_TRUE(rt.devices().queryDetector(DetectorId::D4343).ok());
    const auto dSnap = rt.d4343().snapshot();
    EXPECT_NEAR(dSnap.activeConfig.rateHz, 4.5, 1e-6);
    EXPECT_EQ(dSnap.activeConfig.trigger, TriggerMode::SoftwareHandshake);
    EXPECT_TRUE(dSnap.activeConfig.enableOffsetCorr);
    EXPECT_FALSE(dSnap.activeConfig.enableGainCorr);
    EXPECT_TRUE(dSnap.activeConfig.enableDefectCorr);
    EXPECT_TRUE(dSnap.correctionState.hardwareOffset);
    EXPECT_FALSE(dSnap.correctionState.hardwareGain);
    EXPECT_TRUE(dSnap.correctionState.hardwareDefect);

    // 2. reconfigureS300 / reconfigureD4343 sync CalibrationCatalog serials without restart
    ASSERT_TRUE(rt.devices().disconnectSource(SourceId::S300).ok());
    S300XComOptions s300Opts = rt.s300().currentOptions();
    s300Opts.expectedSerial = "SIM-XRW300-UPDATED";
    ASSERT_TRUE(rt.reconfigureS300(s300Opts, false).ok());
    ASSERT_TRUE(rt.devices().connectSource(SourceId::S300).ok());
    EXPECT_EQ(rt.catalog().pairProfile(PairId::P300_AREA).expectedSourceSerial, "SIM-XRW300-UPDATED");

    ASSERT_TRUE(rt.devices().disconnectDetector(DetectorId::D4343).ok());
    D4343AdapterOptions d4343Opts = rt.d4343().options();
    d4343Opts.expectedSerial = "SIM-4343HE-UPDATED";
    ASSERT_TRUE(rt.reconfigureD4343(d4343Opts, false).ok());
    ASSERT_TRUE(rt.devices().connectDetector(DetectorId::D4343).ok());
    EXPECT_EQ(rt.catalog().pairProfile(PairId::P300_AREA).expectedDetectorSerial, "SIM-4343HE-UPDATED");

    // 3. Standalone detector_direct does NOT FaultLock when S300 is disconnected (watchdog active!)
    ASSERT_TRUE(rt.devices().disconnectSource(SourceId::S300).ok());
    DetectorConfigureParams directCfg;
    directCfg.modeId = 0;
    directCfg.rateHz = 20.0;
    directCfg.targetCount = 0;
    directCfg.trigger = TriggerMode::FreeRunning;
    directCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, directCfg, "StandaloneLive").ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(100)); // >4 watchdog ticks (25 ms each)
    EXPECT_NE(rt.devices().systemState(), SystemState::FaultLocked);
    EXPECT_TRUE(rt.detectorDirect().isActive());
    EXPECT_EQ(rt.d4343().snapshot().activeConfig.maxQueueBytes, areaReceiveBytes);
    EXPECT_LE(rt.d4343().snapshot().queuedItems, 1u);
    ASSERT_TRUE(rt.detectorDirect().stopCapture("Done").ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    ASSERT_TRUE(rt.devices().connectSource(SourceId::S300).ok());

    // 4. Standalone S300 maintenance & manual beam work while D4343 is disconnected
    ASSERT_TRUE(rt.devices().disconnectDetector(DetectorId::D4343).ok());
    ASSERT_TRUE(rt.devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(rt.devices().manualSourceXRayOn(SourceId::S300).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT_NE(rt.devices().systemState(), SystemState::FaultLocked);
    ASSERT_TRUE(rt.devices().manualSourceXRayOff(SourceId::S300).ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    ASSERT_TRUE(rt.devices().connectDetector(DetectorId::D4343).ok());

    // 5. emergencyStopAll cancels active 4343HE calibration cleanly
    ASSERT_TRUE(rt.devices().startDetectorCalibration(DetectorId::D4343, true, 4).ok());
    EXPECT_TRUE(rt.d4343().snapshot().calibrating);
    ASSERT_TRUE(rt.devices().emergencyStopAll("Audit E-Stop test").ok());
    EXPECT_FALSE(rt.d4343().snapshot().calibrating);
    EXPECT_EQ(rt.devices().systemState(), SystemState::FaultLocked);
    ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // 6. AreaStepCT preserves active corrections & clamps out-of-range rateHz cleanly
    ASSERT_TRUE(rt.devices().setDetectorCorrections(DetectorId::D4343, false, false, false).ok());
    ScanRecipe stepRecipe;
    stepRecipe.pair = PairId::P300_AREA;
    stepRecipe.kind = ScanKind::AreaStepCT;
    stepRecipe.tubeKv = 120.0;
    stepRecipe.tubeMicroAmp = 150.0;
    stepRecipe.detectorModeId = 0;
    stepRecipe.rateHz = 999.0; // Exceeds mode maxRateHz; must clamp safely!
    stepRecipe.projectionCount = 2;
    stepRecipe.framesPerProjection = 1;
    stepRecipe.discardFrames = 0;
    stepRecipe.scanSpanDeg = 20.0;
    stepRecipe.settleTimeMs = 1;
    ASSERT_TRUE(rt.acquisition().startRun(stepRecipe).ok());
    const auto stepSummary = rt.acquisition().waitForCurrentRun();
    EXPECT_EQ(stepSummary.state, RunState::Completed) << stepSummary.terminationReason;
    EXPECT_FALSE(rt.d4343().snapshot().activeConfig.enableGainCorr);
}

TEST(CtAcquisition, FrameworkAuditRound2RegressionFixes) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const std::filesystem::path root(tmp.path().toStdWString());

    RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.projectRoot = root / L"audit2_proj";
    opts.hardwareConfigPath = root / L"audit2_proj" / L"hardware.json";
    opts.simulatedMotionStepMs = 1;
    opts.simulatedSourceSettleMs = 2;
    AcquisitionRuntime rt(opts);
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

    // 1. Active-source rogue emission guard when Idle / allowXRay==false triggers FaultLocked via watchdog
    rt.s300().injectUnauthorizedEmissionForTest(true);
    const auto rogueErr = rt.devices().evaluateRuntimeSafetyGate();
    EXPECT_FALSE(rogueErr.ok());
    EXPECT_EQ(rogueErr.category, ErrorCategory::Interlock);
    bool lockedByWatchdog = false;
    for (int i = 0; i < 20; ++i) {
        if (rt.devices().systemState() == SystemState::FaultLocked) {
            lockedByWatchdog = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    EXPECT_TRUE(lockedByWatchdog);
    rt.s300().injectUnauthorizedEmissionForTest(false);
    ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // 2. manualXRayOffAll() enforces R03 confirmedXRayOff() even if command does not error
    rt.s300().injectUnconfirmedXRayOff(true);
    const auto offAllRes = rt.devices().manualXRayOffAll();
    EXPECT_FALSE(offAllRes.ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::FaultLocked);
    rt.s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());

    // 3. CalibrationCatalog: synthetic AEOS profile syncs on reconfigure, while real user calibration keeps T01/T20 serial lock
    ASSERT_TRUE(rt.devices().disconnectSource(SourceId::S300).ok());
    S300XComOptions s300Opts = rt.s300().currentOptions();
    s300Opts.expectedSerial = "SIM-XRW300-AEOS-SYNC";
    ASSERT_TRUE(rt.reconfigureS300(s300Opts, false).ok());
    ASSERT_TRUE(rt.devices().connectSource(SourceId::S300).ok());
    const auto aeosProfiles = rt.catalog().autoExposureProfiles(PairId::P300_AREA);
    ASSERT_FALSE(aeosProfiles.empty());
    EXPECT_EQ(aeosProfiles.front().sourceSerial, QStringLiteral("SIM-XRW300-AEOS-SYNC"));
    EXPECT_EQ(aeosProfiles.front().digest, aeos::profileDigest(aeosProfiles.front()));

    // Upsert a REAL (non-synthetic) calibration record -> subsequent expectedSerial change MUST NOT rewrite it (T01/T20)
    auto prof = rt.catalog().pairProfile(PairId::P300_AREA);
    CalibrationRecord realCal;
    realCal.pair = PairId::P300_AREA;
    realCal.version = prof.calibrationVersion;
    realCal.sourceSerial = "REAL-OLD-TUBE-001";
    realCal.detectorSerial = prof.expectedDetectorSerial;
    realCal.detectorModeId = 0;
    realCal.focalSpot = FocalSpot::Small;
    realCal.filterSlot = 1;
    realCal.collimatorHorizMm = 100.0;
    realCal.collimatorVertMm = 100.0;
    realCal.referenceKv = 120.0;
    realCal.kvTolerance = 500.0;
    realCal.hasDarkReference = true;
    realCal.hasFlatReference = true;
    realCal.valid = true;
    rt.catalog().upsertCalibration(realCal);
    rt.catalog().updateExpectedSourceSerial(SourceId::S300, "REAL-NEW-TUBE-002");
    const auto calAfter = rt.catalog().calibration(PairId::P300_AREA, prof.calibrationVersion);
    ASSERT_TRUE(calAfter.has_value());
    EXPECT_EQ(calAfter->sourceSerial, "REAL-OLD-TUBE-001");

    // Restore synthetic defaults for remaining checks
    rt.catalog().initializeSimulationDefaults(
        "SIM-S600-001", s300Opts.expectedSerial,
        rt.d4343().options().expectedSerial, "SIM-DLINE-001");

    // 4. VarexD4343Adapter::setCorrections bumps contextRevision
    const auto revBefore = rt.d4343().snapshot().contextRevision;
    ASSERT_TRUE(rt.devices().setDetectorCorrections(DetectorId::D4343, true, false, false).ok());
    EXPECT_GT(rt.d4343().snapshot().contextRevision, revBefore);

    // 5. S300 TargetPower configure rejects out-of-envelope power instead of silently clamping
    ASSERT_TRUE(rt.devices().setSourceParametersAdvanced(
        SourceId::S300, 120.0, 150.0, 18.0, SourceOutControlMode::TargetPower).ok());
    const auto overPowerRes = rt.devices().setSourceParameters(SourceId::S300, 300.0, 1000.0);
    // 300 kV * 1000 uA = 300 W fits default 300 W, test above maxPowerWatts (e.g. 300 kV * 1200 uA = 360 W)
    EXPECT_TRUE(overPowerRes.ok());
    const auto tooHighPower = rt.devices().setSourceParameters(SourceId::S300, 300.0, 1500.0);
    EXPECT_FALSE(tooHighPower.ok());
    EXPECT_EQ(tooHighPower.error.category, ErrorCategory::InvalidArgument);

    // 6. DetectorDirectSession halts promptly when system enters FaultLocked
    DetectorConfigureParams liveCfg;
    liveCfg.modeId = 0;
    liveCfg.rateHz = 20.0;
    liveCfg.targetCount = 0;
    liveCfg.trigger = TriggerMode::FreeRunning;
    liveCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, liveCfg, "FaultStopTest").ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    ASSERT_TRUE(rt.devices().emergencyStopAll("Audit FaultLocked stop").ok());
    EXPECT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(3000)));
    EXPECT_FALSE(rt.detectorDirect().isActive());
    ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());

    // 7. S600 Large Focus supports >2000 uA / >800 W when switching focus before setSourceParameters
    ASSERT_TRUE(rt.devices().requestSwitchPair(PairId::P600_AREA, false).ok());
    ASSERT_TRUE(rt.devices().selectS600Focus(FocalSpot::Large).ok());
    ASSERT_TRUE(rt.devices().setSourceParameters(SourceId::S600, 450.0, 3000.0).ok());
    EXPECT_DOUBLE_EQ(rt.s600().snapshot().demandMicroAmp, 3000.0);
}

TEST(CtAcquisition, UnifiedDeviceManagementStartupRoleAnd14SlotFilter) {
    TestEnv env;
    ASSERT_TRUE(env.rt->auth().applyStartupDefaultRole(UserRole::MaintenanceEngineer));
    EXPECT_EQ(env.rt->auth().currentRole(), UserRole::MaintenanceEngineer);
    EXPECT_FALSE(env.rt->auth().isLocked());
    env.rt->auth().lockSession();
    EXPECT_TRUE(env.rt->auth().isLocked());
    ASSERT_TRUE(env.rt->auth().applyStartupDefaultRole(UserRole::Admin));
    EXPECT_EQ(env.rt->auth().currentRole(), UserRole::Admin);
    EXPECT_FALSE(env.rt->auth().isLocked());

    workbench::ApplicationInfo info{
        QStringLiteral("ctstudio-test"), QStringLiteral("unified-mgmt-test"),
        QStringLiteral("CTStudio Test"), QStringLiteral("1.0"), QStringLiteral("ct.image")};
    workbench::WorkbenchShell shell(info);
    ct::DeviceModule devMod(shell, env.rt.get());
    ASSERT_TRUE(shell.registerModule(devMod));

    shell.window()->resize(1280, 720);
    shell.window()->show();
    QApplication::processEvents();
    devMod.openDeviceManagementPage(1);
    ASSERT_NE(devMod.deviceManagementPage(), nullptr);
    EXPECT_NE(shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.plc")), nullptr);
    EXPECT_NE(shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.source")), nullptr);
    EXPECT_NE(shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.detector")), nullptr);

    ASSERT_TRUE(shell.showPanel(QStringLiteral("panel.source"), false));
    QApplication::processEvents();
    auto *srcCombo = shell.window()->findChild<QComboBox *>(QStringLiteral("SourceFilterCombo"));
    ASSERT_NE(srcCombo, nullptr);
    EXPECT_EQ(srcCombo->count(), 15);

    // Verify S300 StartUp warmup has NO timeout limit even if maintenanceTimeoutMs is small
    {
        ct::acq::S300XComOptions fastTimeoutOpts;
        fastTimeoutOpts.useRealCom = false;
        fastTimeoutOpts.commandSettleMs = 1200;
        fastTimeoutOpts.maintenanceTimeoutMs = 1000; // Smaller than settleMs; StartUp must still succeed!
        ct::acq::S300XComSource src(fastTimeoutOpts);
        ASSERT_TRUE(src.connect().ok());
        DeviceLease l{};
        l.leaseId = 99;
        l.pairGeneration = 1;
        l.pair = PairId::P300_AREA;
        l.allowXRay = true;
        const CommandRequest req{1, "S300", "warmup-notimeout", l};
        const auto res = src.runMaintenance(SourceMaintenanceKind::StartUp, req);
        EXPECT_TRUE(res.ok()) << res.error.message;
        EXPECT_TRUE(src.snapshot().startupCompleted);
    }

    ASSERT_TRUE(shell.showPanel(QStringLiteral("panel.detector"), false));
    QApplication::processEvents();
    EXPECT_NE(shell.window()->findChild<QPushButton *>(QStringLiteral("DetectorCalAllBtn")), nullptr);
    EXPECT_NE(shell.window()->findChild<QPushButton *>(QStringLiteral("DetectorCalOffsetBtn")), nullptr);
    EXPECT_NE(shell.window()->findChild<QPushButton *>(QStringLiteral("DetectorCalGainBtn")), nullptr);
    EXPECT_NE(shell.window()->findChild<QPushButton *>(QStringLiteral("DetectorCalDefectBtn")), nullptr);

    ASSERT_TRUE(env.rt->devices().initializeCtPosition().ok());
    const auto ms = env.rt->motionAdapter().snapshot();
    EXPECT_NEAR(ms.axis(AxisId::DZ)->position, -863.31, 0.05);
    EXPECT_NEAR(ms.axis(AxisId::SZ)->position, -862.01, 0.05);
    EXPECT_NEAR(ms.axis(AxisId::TX)->position, -201.53, 0.05);
    EXPECT_NEAR(ms.axis(AxisId::DX)->position, -341.04, 0.05);
}

TEST(CtAcquisition, ReliabilityHardeningAlarmSinkPreviewPolicyAndStepCtSingleConfigure) {
    TestEnv env;

    // 1. AlarmAuditService::setLogSink mirrors alarms and critical/failed audits into log sink
    std::vector<std::string> sinkEntries;
    env.rt->alarms().setLogSink([&](AlarmSeverity sev, const std::string &cat, const std::string &msg) {
        sinkEntries.push_back(std::to_string(static_cast<int>(sev)) + ":" + cat + ":" + msg);
    });
    env.rt->alarms().raiseAlarm(AlarmSeverity::Critical, "SYSTEM", "run-sink", 0, 501,
                                "PLC freshness diagnostic test");
    env.rt->alarms().recordAudit(UserRole::MaintenanceEngineer, "Source", "S300", "run-sink", 1,
                                 "StartUp", "Warmup started", true);
    env.rt->alarms().recordAudit(UserRole::Operator, "Motion", "TX", "run-sink", 2,
                                 "Move", "Failed move", false);
    ASSERT_GE(sinkEntries.size(), 3u);
    EXPECT_NE(sinkEntries[0].find("PLC freshness diagnostic test"), std::string::npos);
    EXPECT_NE(sinkEntries[1].find("StartUp"), std::string::npos);
    EXPECT_NE(sinkEntries[2].find("Failed move"), std::string::npos);
    env.rt->alarms().setLogSink({});

    // 2. Infinite AreaPreview uses QueuePolicy::LatestPreview (never Lossless) and stops cleanly
    ScanRecipe previewRecipe;
    previewRecipe.pair = PairId::P300_AREA;
    previewRecipe.kind = ScanKind::AreaPreview;
    previewRecipe.savePreviewData = false;
    previewRecipe.tubeKv = 120.0;
    previewRecipe.tubeMicroAmp = 150.0;
    previewRecipe.detectorModeId = 0;
    previewRecipe.rateHz = 20.0;
    ASSERT_TRUE(env.rt->acquisition().startLivePreview(previewRecipe).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT_EQ(env.rt->d4343().snapshot().activeConfig.policy, QueuePolicy::LatestPreview);
    EXPECT_TRUE(env.rt->acquisition().requestStopOrAbort("PreviewDone").ok());
    const auto prevSummary = env.rt->acquisition().waitForCurrentRun();
    EXPECT_EQ(prevSummary.state, RunState::Aborted);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);

    // 3. AreaStepCT completes multiple projections cleanly with single pre-loop detector configure
    ScanRecipe stepRecipe;
    stepRecipe.pair = PairId::P300_AREA;
    stepRecipe.kind = ScanKind::AreaStepCT;
    stepRecipe.tubeKv = 120.0;
    stepRecipe.tubeMicroAmp = 150.0;
    stepRecipe.detectorModeId = 0;
    stepRecipe.rateHz = 20.0;
    stepRecipe.projectionCount = 3;
    stepRecipe.framesPerProjection = 1;
    stepRecipe.discardFrames = 0;
    stepRecipe.scanSpanDeg = 30.0;
    stepRecipe.settleTimeMs = 1;
    ASSERT_TRUE(env.rt->acquisition().startRun(stepRecipe).ok());
    const auto stepSummary = env.rt->acquisition().waitForCurrentRun();
    EXPECT_EQ(stepSummary.state, RunState::Completed) << stepSummary.terminationReason;
    EXPECT_EQ(stepSummary.counts.persistedSamples, 3u);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);
}

TEST(CtAcquisition, AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion) {
    TestEnv env;
    const auto projectRoot = std::filesystem::path(env.tempDir.path().toStdWString()) / L"project";

    // A1 + N3: Real calibration gate blocks synthetic records; Offset updates dark-only for active pair;
    // Gain persists catalog.json and clears synthetic flag only for active pair.
    const auto srcSnap = env.rt->s300().snapshot();
    const auto detSnap = env.rt->d4343().snapshot();
    const auto fltSnap = env.rt->devices().filterChanger()->snapshot();
    const auto colSnap = env.rt->devices().collimator()->snapshot();
    const auto p300Prof0 = env.rt->catalog().pairProfile(PairId::P300_AREA);
    const auto p600Prof0 = env.rt->catalog().pairProfile(PairId::P600_AREA);
    EXPECT_TRUE(env.rt->catalog().isCalibrationSynthetic(PairId::P300_AREA, p300Prof0.calibrationVersion));
    const auto synthBlocked = env.rt->catalog().verifyCompatibility(
        PairId::P300_AREA, srcSnap.identity.serialNumber, detSnap.identity.serialNumber,
        detSnap.selectedModeId, srcSnap.actualFocus, fltSnap.actualSlot,
        colSnap.actualHorizontalMm, colSnap.actualVerticalMm, 120.0, /*requireRealCalibration=*/true);
    EXPECT_FALSE(synthBlocked.ok());

    env.rt->catalog().recordDetectorCalibrationResult(
        PairId::P300_AREA, srcSnap.identity.serialNumber, detSnap.identity.serialNumber,
        detSnap.selectedModeId, fltSnap.actualSlot, /*gainCalibration=*/false, 120.0);
    const auto p300AfterOffset = env.rt->catalog().pairProfile(PairId::P300_AREA);
    const auto calAfterOffset = env.rt->catalog().calibration(PairId::P300_AREA, p300AfterOffset.calibrationVersion);
    ASSERT_TRUE(calAfterOffset.has_value());
    EXPECT_TRUE(calAfterOffset->hasDarkReference);
    EXPECT_FALSE(calAfterOffset->hasFlatReference);
    EXPECT_FALSE(calAfterOffset->valid);
    EXPECT_TRUE(env.rt->catalog().isCalibrationSynthetic(PairId::P600_AREA, p600Prof0.calibrationVersion));

    const auto stillBlocked = env.rt->catalog().verifyCompatibility(
        PairId::P300_AREA, srcSnap.identity.serialNumber, detSnap.identity.serialNumber,
        detSnap.selectedModeId, srcSnap.actualFocus, fltSnap.actualSlot,
        colSnap.actualHorizontalMm, colSnap.actualVerticalMm, 120.0, /*requireRealCalibration=*/true);
    EXPECT_FALSE(stillBlocked.ok());

    env.rt->catalog().recordDetectorCalibrationResult(
        PairId::P300_AREA, srcSnap.identity.serialNumber, detSnap.identity.serialNumber,
        detSnap.selectedModeId, fltSnap.actualSlot, /*gainCalibration=*/true, 120.0);
    const auto p300AfterGain = env.rt->catalog().pairProfile(PairId::P300_AREA);
    EXPECT_FALSE(env.rt->catalog().isCalibrationSynthetic(PairId::P300_AREA, p300AfterGain.calibrationVersion));
    EXPECT_TRUE(env.rt->catalog().isCalibrationSynthetic(PairId::P600_AREA, p600Prof0.calibrationVersion));
    EXPECT_TRUE(std::filesystem::exists(projectRoot / "catalog.json"));
    const auto realAllowed = env.rt->catalog().verifyCompatibility(
        PairId::P300_AREA, srcSnap.identity.serialNumber, detSnap.identity.serialNumber,
        detSnap.selectedModeId, srcSnap.actualFocus, fltSnap.actualSlot,
        colSnap.actualHorizontalMm, colSnap.actualVerticalMm, 120.0, /*requireRealCalibration=*/true);
    EXPECT_TRUE(realAllowed.ok()) << realAllowed.message;

    // A2: Clean disconnect vs unexpected mid-session drop
    ASSERT_TRUE(env.rt->devices().disconnectSource(SourceId::S300).ok());
    EXPECT_TRUE(env.rt->devices().manualXRayOffAll().ok());
    ASSERT_TRUE(env.rt->devices().connectSource(SourceId::S300).ok());
    ASSERT_TRUE(env.rt->s300().disconnect().ok()); // unexpected mid-session drop bypassing DeviceManager
    EXPECT_FALSE(env.rt->devices().manualSourceXRayOff(SourceId::S300).ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
    ASSERT_TRUE(env.rt->devices().connectSource(SourceId::S300).ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);

    // A4: Unified emergencyStopAll surfaces unconfirmed X-ray OFF and latches FaultLocked
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);
    const auto estopFail = env.rt->devices().emergencyStopAll("AuditEStopUnconfirmed");
    EXPECT_FALSE(estopFail.ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
    env.rt->s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(env.rt->devices().emergencyStopAll("AuditEStopConfirm").ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);

    // A6: Simulated moveAxesSimultaneous enforces soft limits & speed bounds
    {
        DeviceLease lease{};
        ASSERT_TRUE(env.rt->devices().acquireLease("sim-motion-check", SystemState::Idle, true, false, false, &lease).ok());
        CommandRequest req{1, "MOTION", "sim-bounds", lease};
        EXPECT_FALSE(env.rt->motionAdapter().moveAxesSimultaneous({{AxisId::TX, 9999.0}}, 10.0, req).ok());
        EXPECT_FALSE(env.rt->motionAdapter().moveAxesSimultaneous({{AxisId::TX, -200.0}}, 999.0, req).ok());
        EXPECT_TRUE(env.rt->motionAdapter().moveAxesSimultaneous({{AxisId::TX, -201.53}, {AxisId::DX, -341.04}}, 10.0, req).ok());
        env.rt->devices().releaseLease(lease.leaseId, SystemState::Idle);
    }

    // N1 + N2: Simulated P600_AREA AreaStepCT succeeds and freezes consistent ScanGeometry
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P600_AREA, false).ok());
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S600, SourceMaintenanceKind::StartUp).ok());
    ScanRecipe p600Ct;
    p600Ct.pair = PairId::P600_AREA;
    p600Ct.kind = ScanKind::AreaStepCT;
    p600Ct.focalSpot = FocalSpot::Large;
    p600Ct.tubeKv = 300.0;
    p600Ct.tubeMicroAmp = 100.0;
    p600Ct.detectorModeId = 0;
    p600Ct.rateHz = 20.0;
    p600Ct.projectionCount = 2;
    p600Ct.framesPerProjection = 1;
    p600Ct.discardFrames = 0;
    p600Ct.scanSpanDeg = 20.0;
    p600Ct.settleTimeMs = 1;
    CaptureOptions capOpts;
    capOpts.root = QString::fromStdWString((projectRoot / L"p600_saved").wstring());
    ASSERT_TRUE(capOpts.prepare());
    const auto p600Start = env.rt->acquisition().startSavedRun(p600Ct, capOpts);
    ASSERT_TRUE(p600Start.ok()) << p600Start.error.message;
    const auto p600Summary = env.rt->acquisition().waitForCurrentRun();
    EXPECT_EQ(p600Summary.state, RunState::Completed) << p600Summary.terminationReason;
    ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P300_AREA, false).ok());

    // N6: saveDetectorImageProfile enforces unlocked Engineer/Admin + audit trail
    env.rt->d4343().setImageFolder(projectRoot.wstring());
    const std::string detImgKey = env.rt->d4343().imageSource().key;
    DetectorImageProfile imgProf;
    imgProf.turns = 1;
    env.rt->devices().setActiveUser("op1", UserRole::Operator, false);
    const auto opSave = env.rt->devices().saveDetectorImageProfile(detImgKey, imgProf);
    EXPECT_FALSE(opSave.ok());
    EXPECT_EQ(opSave.error.category, ErrorCategory::PermissionDenied);
    env.rt->devices().setActiveUser("eng1", UserRole::MaintenanceEngineer, false);
    const auto engSave = env.rt->devices().saveDetectorImageProfile(detImgKey, imgProf);
    EXPECT_TRUE(engSave.ok()) << engSave.error.message;
    imgProf.turns = 0;
    ASSERT_TRUE(env.rt->devices().saveDetectorImageProfile(detImgKey, imgProf).ok());

    // B2: Concurrent hardware.json writers preserve all three device sections
    const auto hwPath = projectRoot / "concurrent_hardware.json";
    auto dOpts = env.rt->d4343().options();
    auto sOpts = env.rt->s300().currentOptions();
    OpcUaMotionOptions mOpts;
    mOpts.endpointUrl = "opc.tcp://127.0.0.1:4840";
    mOpts.anonymousAuthentication = true;
    // Incomplete PLC references must not create an unreadable deployment file.
    ASSERT_FALSE(saveMotionHardwareConfigFile(hwPath,mOpts).ok());
    ASSERT_FALSE(std::filesystem::exists(hwPath));
    mOpts.clientCertificate="client.der";
    mOpts.clientPrivateKey="client-key.der";
    mOpts.trustedServerCertificate="server.der";
    auto dSave=std::async(std::launch::async,[&]{return saveD4343HardwareConfigFile(hwPath,dOpts);});
    auto sSave=std::async(std::launch::async,[&]{return saveS300HardwareConfigFile(hwPath,sOpts);});
    auto mSave=std::async(std::launch::async,[&]{return saveMotionHardwareConfigFile(hwPath,mOpts);});
    EXPECT_TRUE(dSave.get().ok());
    EXPECT_TRUE(sSave.get().ok());
    EXPECT_TRUE(mSave.get().ok());
    RuntimeOptions reloaded;
    ASSERT_TRUE(loadHardwareConfigFile(hwPath,reloaded).ok());
    ASSERT_TRUE(reloaded.motionOpcUa);
    EXPECT_EQ(reloaded.motionOpcUa->endpointUrl,mOpts.endpointUrl);
    QFile hwFile(QString::fromStdWString(hwPath.wstring()));
    ASSERT_TRUE(hwFile.open(QIODevice::ReadOnly));
    const auto hwObj = QJsonDocument::fromJson(hwFile.readAll()).object();
    EXPECT_TRUE(hwObj.contains(QStringLiteral("d4343")));
    EXPECT_TRUE(hwObj.contains(QStringLiteral("s300")));
    EXPECT_TRUE(hwObj.contains(QStringLiteral("motion")));

    // B3: Unified DeviceManager::runAutoDetectorCalibration runs Offset+Gain and confirms X-ray OFF
    const auto autoCalRes = env.rt->devices().runAutoDetectorCalibration(DetectorId::D4343, true, true, false, 2);
    EXPECT_TRUE(autoCalRes.ok()) << autoCalRes.error.message;
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
}

} // namespace
