#include "CtAcquisitionTestHarness.h"
#include "ui/viewport/IImageViewportRenderer.h"

namespace {
using namespace ct::acq;
using namespace ct_acq_test;

TEST(CtAcquisition, Pr10Review_P0_1_F12EmergencyStopDoesNotBlockOnDetectorStopAndAvoidsDuplicateStop) {
    TestEnv env;
    env.homeRequiredAxes();
    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::DeviceModule devices(shell, env.rt.get());
    ASSERT_TRUE(shell.registerModule(devices));

    // Start manual X-ray ON + co-attached DetectorDirectSession + active motion jog
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    DetectorConfigureParams detCfg;
    detCfg.modeId = 0;
    detCfg.rateHz = 10.0;
    detCfg.targetCount = 0;
    detCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(env.rt->detectorDirect().startCapture(DetectorId::D4343, detCfg, "P0-1").ok());
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());

    std::atomic<int> detStopCalls{0};
    std::atomic<int> xrayOffCalls{0};
    std::atomic<int> motionStopCalls{0};
    std::promise<void> detStopEntered;
    auto detEnteredFut = detStopEntered.get_future();
    std::promise<void> releaseDetStop;
    auto releaseDetFut = releaseDetStop.get_future().share();
    std::atomic<bool> enteredSignaled{false};

    env.rt->d4343().setStopHookForTest([&]() {
        detStopCalls.fetch_add(1, std::memory_order_acq_rel);
        if (!enteredSignaled.exchange(true, std::memory_order_acq_rel)) {
            detStopEntered.set_value();
        }
        releaseDetFut.wait();
    });
    env.rt->s300().setXRayOffHookForTest([&]() {
        xrayOffCalls.fetch_add(1, std::memory_order_acq_rel);
        // beginXRayOff calls this hook before posting the command to the STA.
        // Exercise the interval between request entry and feedback explicitly.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    });
    env.rt->motionAdapter().setStopAllHookForTest([&]() {
        motionStopCalls.fetch_add(1, std::memory_order_acq_rel);
    });
    auto clearHooks = qScopeGuard([&]() {
        env.rt->d4343().setStopHookForTest({});
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->motionAdapter().setStopAllHookForTest({});
    });

    // Trigger F12 software E-Stop action
    QAction *beamOffAct = shell.commands().action(QStringLiteral("ct.acq.beamoff"));
    ASSERT_NE(beamOffAct, nullptr);
    beamOffAct->trigger();

    // Detector stop is blocked on barrier; assert X-ray OFF and motion STOP are ALREADY issued before release!
    ASSERT_EQ(detEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    const auto deadline = SteadyClock::now() + std::chrono::seconds(3);
    while ((xrayOffCalls.load(std::memory_order_acquire) == 0 ||
            motionStopCalls.load(std::memory_order_acquire) == 0 ||
            !env.rt->s300().snapshot().confirmedXRayOff() ||
            !env.rt->motionAdapter().snapshot().allAxesStopped()) &&
           SteadyClock::now() < deadline) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_GE(xrayOffCalls.load(std::memory_order_acquire), 1);
    EXPECT_GE(motionStopCalls.load(std::memory_order_acquire), 1);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_TRUE(env.rt->motionAdapter().snapshot().allAxesStopped());

    // Must NOT have falsely reported completion while detector stop is still stalled!
    QApplication::processEvents();
    if (auto *msgLbl = shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_message"))) {
        EXPECT_FALSE(msgLbl->text().contains(QStringLiteral("completed"), Qt::CaseInsensitive));
        EXPECT_FALSE(msgLbl->text().contains(QStringLiteral("已完成")));
    }

    // Release detector stop barrier and confirm single stop call (no duplicate detector stop!)
    releaseDetStop.set_value();
    ASSERT_TRUE(env.rt->detectorDirect().waitUntilIdle(std::chrono::seconds(3)));
    for (int i = 0; i < 40; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(detStopCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
}

TEST(CtAcquisition, Pr10Review_P0_2_ConcurrentEmergencyStopCoalescesResultForFailureAndSuccess) {
    TestEnv env;
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    // Part A: Failure path — concurrent second E-Stop must NOT return early success and must receive failure
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);
    {
        std::atomic<int> xrayOffCalls{0};
        std::promise<void> firstEntered;
        auto firstEnteredFut = firstEntered.get_future();
        std::promise<void> releaseFirst;
        auto releaseFirstFut = releaseFirst.get_future().share();
        std::atomic<bool> signaled{false};

        env.rt->s300().setXRayOffHookForTest([&]() {
            xrayOffCalls.fetch_add(1, std::memory_order_acq_rel);
            if (!signaled.exchange(true, std::memory_order_acq_rel)) {
                firstEntered.set_value();
            }
            releaseFirstFut.wait();
        });
        auto clearHook = qScopeGuard([&]() { env.rt->s300().setXRayOffHookForTest({}); });

        auto f1 = std::async(std::launch::async, [&]() {
            return env.rt->devices().emergencyStopAll("WatchdogTrip");
        });
        ASSERT_EQ(firstEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

        auto f2 = std::async(std::launch::async, [&]() {
            return env.rt->devices().emergencyStopAll("OperatorF12");
        });
        // Concurrent caller must wait for real confirmation — never return premature success!
        EXPECT_EQ(f2.wait_for(std::chrono::milliseconds(60)), std::future_status::timeout);

        releaseFirst.set_value();
        const auto r1 = f1.get();
        const auto r2 = f2.get();
        EXPECT_FALSE(r1.ok());
        EXPECT_FALSE(r2.ok());
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
        EXPECT_EQ(xrayOffCalls.load(std::memory_order_acquire), 1);
    }

    // Recover and test Part B: Success path — concurrent callers share confirmed success with single stop RPC
    env.rt->s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(env.rt->devices().emergencyStopAll("ClearUnconfirmed").ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    {
        std::atomic<int> xrayOffCalls{0};
        std::promise<void> firstEntered;
        auto firstEnteredFut = firstEntered.get_future();
        std::promise<void> releaseFirst;
        auto releaseFirstFut = releaseFirst.get_future().share();
        std::atomic<bool> signaled{false};

        env.rt->s300().setXRayOffHookForTest([&]() {
            xrayOffCalls.fetch_add(1, std::memory_order_acq_rel);
            if (!signaled.exchange(true, std::memory_order_acq_rel)) {
                firstEntered.set_value();
            }
            releaseFirstFut.wait();
        });
        auto clearHook = qScopeGuard([&]() { env.rt->s300().setXRayOffHookForTest({}); });

        auto f1 = std::async(std::launch::async, [&]() {
            return env.rt->devices().emergencyStopAll("WatchdogTripOk");
        });
        ASSERT_EQ(firstEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

        auto f2 = std::async(std::launch::async, [&]() {
            return env.rt->devices().emergencyStopAll("OperatorF12Ok");
        });
        EXPECT_EQ(f2.wait_for(std::chrono::milliseconds(60)), std::future_status::timeout);

        releaseFirst.set_value();
        const auto r1 = f1.get();
        const auto r2 = f2.get();
        EXPECT_TRUE(r1.ok()) << r1.error.message;
        EXPECT_TRUE(r2.ok()) << r2.error.message;
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
        EXPECT_EQ(xrayOffCalls.load(std::memory_order_acquire), 1);
    }
}

TEST(CtAcquisition, Pr10Review_P0_3_MotionPlcDisconnectNeverConfirmsAxesStopped) {
    TestEnv env;
    env.homeRequiredAxes();

    // Case 1: Motion active -> PLC disconnects BEFORE E-Stop -> MUST fail and keep FaultLocked
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());
    ASSERT_TRUE(env.rt->motionAdapter().disconnect().ok()); // unexpected mid-session drop
    const auto resBefore = env.rt->devices().emergencyStopAll("PlcDroppedBeforeEStop");
    EXPECT_FALSE(resBefore.ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
    EXPECT_FALSE(env.rt->devices().stopAllMotion().ok());

    // Recover motion connection
    ASSERT_TRUE(env.rt->devices().connectMotionOnly().ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    env.homeRequiredAxes();

    // Case 2: Motion active -> stopAll issued -> PLC disconnects BEFORE stationary feedback -> MUST fail!
    // Also verify F12 UI status bar NEVER falsely reports "all axes halted" / "全部轴已停止" on PLC disconnect!
    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::DeviceModule devices(shell, env.rt.get());
    ASSERT_TRUE(shell.registerModule(devices));

    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());
    env.rt->motionAdapter().setStopAllHookForTest([&]() {
        (void)env.rt->motionAdapter().disconnect();
    });
    const auto resAfter = env.rt->devices().emergencyStopAll("PlcDroppedAfterStop");
    env.rt->motionAdapter().setStopAllHookForTest({});
    EXPECT_FALSE(resAfter.ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);

    // Trigger F12 while PLC remains disconnected mid-session -> status bar MUST NOT report all axes halted!
    QAction *beamOffAct = shell.commands().action(QStringLiteral("ct.acq.beamoff"));
    ASSERT_NE(beamOffAct, nullptr);
    beamOffAct->trigger();
    for (int i = 0; i < 40; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (auto *msgLbl = shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_message"))) {
        EXPECT_FALSE(msgLbl->text().contains(QStringLiteral("all axes halted"), Qt::CaseInsensitive))
            << msgLbl->text().toStdString();
        EXPECT_FALSE(msgLbl->text().contains(QStringLiteral("全部轴已停止")))
            << msgLbl->text().toStdString();
    }

    // Case 3: Fresh stationary feedback succeeds cleanly
    ASSERT_TRUE(env.rt->devices().connectMotionOnly().ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());
    const auto resFresh = env.rt->devices().emergencyStopAll("NormalFreshStationary");
    EXPECT_TRUE(resFresh.ok()) << resFresh.error.message;
    EXPECT_EQ(env.rt->motionAdapter().snapshot().connection, ConnectionState::Connected);
    EXPECT_EQ(env.rt->motionAdapter().snapshot().quality, DataQuality::Fresh);
    EXPECT_TRUE(env.rt->motionAdapter().snapshot().allAxesStopped());
}

TEST(CtAcquisition, Pr10Review_P0_4_AndLegacyMainExit_HardwareStopsBeforeSaveQueueAndBlocksUnsafeExit) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr);

    // Part A (P0-4): Manual X-ray ON + direct detector capture + active motion jog + blocked save queue.
    // Hardware stop MUST fire immediately BEFORE user resolves the save dialog, and canceling exit
    // MUST NOT auto-resume any dangerous hardware action!
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    DetectorConfigureParams detCfg;
    detCfg.modeId = 0;
    detCfg.rateHz = 10.0;
    detCfg.targetCount = 0;
    detCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(env.rt->detectorDirect().startCapture(DetectorId::D4343, detCfg, "P0-4").ok());
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());

    bool hardwareStoppedDuringSavePrompt = false;
    bool newStartBlockedDuringExit = false;
    bool canceledCalled = false;
    bool finishCalled = false;

    coordinator.beginExit(
        &dummyWin,
        true,
        [&](bool &) -> bool {
            // Simulate modal save dialog waiting while a save task is blocked/failing:
            // Wait up to 3s WITHOUT clicking anything and verify hardware stops independently!
            DeviceLease probeLease{};
            newStartBlockedDuringExit =
                !env.rt->devices().acquireLease("late_start_probe", SystemState::Acquiring, true, true, true, &probeLease).ok() &&
                !env.rt->devices().manualSourceXRayOn(SourceId::S300).ok();
            const auto dl = SteadyClock::now() + std::chrono::seconds(3);
            while (SteadyClock::now() < dl) {
                if (env.rt->s300().snapshot().confirmedXRayOff() &&
                    !env.rt->d4343().snapshot().acquiring &&
                    env.rt->motionAdapter().snapshot().allAxesStopped()) {
                    hardwareStoppedDuringSavePrompt = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return false; // User clicks "Cancel Exit"
        },
        [&](const ct::ExitHardwareStopReport &) { FAIL() << "Unexpected alert on canceled exit"; },
        [&]() { finishCalled = true; },
        [&]() { canceledCalled = true; },
        /*drainImageRuntime=*/false);

    coordinator.waitForBackgroundWorkers();
    QApplication::processEvents();
    EXPECT_TRUE(newStartBlockedDuringExit);
    EXPECT_TRUE(hardwareStoppedDuringSavePrompt);
    EXPECT_TRUE(canceledCalled);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(env.rt->devices().isShutdownGateActive());
    // Canceling exit MUST NOT auto-resume beam, detector capture, or motion!
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_FALSE(env.rt->detectorDirect().isActive());
    EXPECT_TRUE(env.rt->motionAdapter().snapshot().allAxesStopped());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);

    // Part B (main.cpp L831-850): Beam-off failure blocks exit even after alert is dismissed
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);

    bool alertShown = false;
    ct::ExitHardwareStopReport lastReport;
    finishCalled = false;
    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &) { return true; },
        [&](const ct::ExitHardwareStopReport &rep) {
            alertShown = true;
            lastReport = rep;
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!alertShown && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_TRUE(alertShown);
    EXPECT_FALSE(lastReport.beamOffResult.ok());
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(coordinator.isShutdownInFlight());
    EXPECT_FALSE(finishCalled);

    // Part C: Motion-stop failure ALSO blocks exit even after alert is dismissed
    env.rt->s300().injectUnconfirmedXRayOff(false);
    env.rt->motionAdapter().injectUnconfirmedStop(true);
    alertShown = false;
    finishCalled = false;
    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &) { return true; },
        [&](const ct::ExitHardwareStopReport &rep) {
            alertShown = true;
            lastReport = rep;
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!alertShown && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_TRUE(alertShown);
    EXPECT_TRUE(lastReport.beamOffResult.ok());
    EXPECT_FALSE(lastReport.motionStopResult.ok());
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(finishCalled);

    // Part D: Retry after clearing hardware faults succeeds and permits verified exit!
    env.rt->motionAdapter().injectUnconfirmedStop(false);
    alertShown = false;
    finishCalled = false;
    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &) { return true; },
        [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!finishCalled && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_FALSE(alertShown);
    EXPECT_TRUE(finishCalled);
    EXPECT_TRUE(coordinator.isShutdownVerified());
}

TEST(CtAcquisition, Pr10Review_P1_1_ImageSaveServiceDynamicMemoryReserve) {
    constexpr quint64 GiB = 1ULL << 30;
    constexpr quint64 MiB = 1ULL << 20;

    ImageSaveService svc(64);
    SystemMemoryInfo mockMem{16 * GiB, 10 * GiB};
    svc.setMemoryReader([&]() { return mockMem; });

    // 1. 16 GiB host with 10 GiB available (previously 0 usable under fixed 16 GiB reserve!)
    EXPECT_EQ(ImageSaveService::computeSystemReserveBytes(16 * GiB, 64 * GiB), (16 * GiB) / 5);
    EXPECT_FALSE(svc.stats().pressure);
    EXPECT_TRUE(svc.canFit(18 * MiB));
    EXPECT_TRUE(svc.submit(QStringLiteral("host16"), 18 * MiB, [](QString) { return QString(); }));

    // 2. 32 GiB host with 12 GiB available (also previously blocked under fixed 16 GiB reserve!)
    mockMem = {32 * GiB, 12 * GiB};
    EXPECT_EQ(ImageSaveService::computeSystemReserveBytes(32 * GiB, 64 * GiB), (32 * GiB) / 5);
    EXPECT_FALSE(svc.stats().pressure);
    EXPECT_TRUE(svc.canFit(18 * MiB));
    EXPECT_TRUE(svc.submit(QStringLiteral("host32"), 18 * MiB, [](QString) { return QString(); }));

    // 3. Truly low memory (available below dynamic reserve) triggers pressure and rejects admission
    mockMem = {16 * GiB, 3 * GiB}; // < 3.2 GiB reserve -> 0 headroom
    EXPECT_TRUE(svc.stats().pressure);
    EXPECT_FALSE(svc.canFit(1 * MiB));
    EXPECT_FALSE(svc.canResume());
    EXPECT_FALSE(svc.submit(QStringLiteral("lowmem"), 1 * MiB, [](QString) { return QString(); }));

    // 4. Recovery once available RAM rises back above reserve + threshold
    mockMem = {16 * GiB, 6 * GiB};
    EXPECT_FALSE(svc.stats().pressure);
    EXPECT_TRUE(svc.canFit(18 * MiB));
    EXPECT_TRUE(svc.canResume());
    EXPECT_TRUE(svc.submit(QStringLiteral("recovered"), 18 * MiB, [](QString) { return QString(); }));
}

TEST(CtAcquisition, Pr10Review_P1_2_SourceStatusPillRejectsUnknownAndStaleTelemetry) {
    TestEnv env;
    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::DeviceModule devices(shell, env.rt.get());
    ASSERT_TRUE(shell.registerModule(devices));

    auto *srcLbl = shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.source"));
    ASSERT_NE(srcLbl, nullptr);
    auto *srcPill = srcLbl->parentWidget();
    ASSERT_NE(srcPill, nullptr);
    auto clearOverride = qScopeGuard([&]() { env.rt->s300().setSnapshotOverrideForTest({}); });

    // 1. Connected + Fresh + healthy interlock + xrayActualOn == std::nullopt -> Unknown (NEVER Ready!)
    env.rt->s300().setSnapshotOverrideForTest([](SourceSnapshot &s) {
        s.connection = ConnectionState::Connected;
        s.quality = DataQuality::Fresh;
        s.sourceInterlockOk = true;
        s.isLockingXray = false;
        s.xrayActualOn = std::nullopt;
    });
    devices.refreshPanelsAndLiveStream(nullptr, true);
    EXPECT_NE(srcPill->property("statusState").toString(), QStringLiteral("ready"));
    EXPECT_EQ(srcPill->property("statusState").toString(), QStringLiteral("fault"));
    EXPECT_TRUE(srcLbl->text().contains(QStringLiteral("Unknown")) || srcLbl->text().contains(QStringLiteral("未知")))
        << srcLbl->text().toStdString();

    // 2. Connected + Stale + healthy interlock + cached xrayActualOn == false -> Stale (NEVER Ready!)
    env.rt->s300().setSnapshotOverrideForTest([](SourceSnapshot &s) {
        s.connection = ConnectionState::Connected;
        s.quality = DataQuality::Stale;
        s.sourceInterlockOk = true;
        s.isLockingXray = false;
        s.xrayActualOn = false;
    });
    devices.refreshPanelsAndLiveStream(nullptr, true);
    EXPECT_NE(srcPill->property("statusState").toString(), QStringLiteral("ready"));
    EXPECT_EQ(srcPill->property("statusState").toString(), QStringLiteral("warn"));
    EXPECT_TRUE(srcLbl->text().contains(QStringLiteral("Stale")) || srcLbl->text().contains(QStringLiteral("过期")))
        << srcLbl->text().toStdString();

    // 3. Connected + Fresh + healthy interlock + xrayActualOn == true -> X-RAY ON
    env.rt->s300().setSnapshotOverrideForTest([](SourceSnapshot &s) {
        s.connection = ConnectionState::Connected;
        s.quality = DataQuality::Fresh;
        s.sourceInterlockOk = true;
        s.isLockingXray = false;
        s.xrayActualOn = true;
        s.actualKv = 120.0;
    });
    devices.refreshPanelsAndLiveStream(nullptr, true);
    EXPECT_EQ(srcPill->property("statusState").toString(), QStringLiteral("fault"));
    EXPECT_TRUE(srcLbl->text().contains(QStringLiteral("X-RAY ON")) || srcLbl->text().contains(QStringLiteral("出束")))
        << srcLbl->text().toStdString();

    // 4. Connected + Fresh + healthy interlock + xrayActualOn == false -> Ready
    env.rt->s300().setSnapshotOverrideForTest([](SourceSnapshot &s) {
        s.connection = ConnectionState::Connected;
        s.quality = DataQuality::Fresh;
        s.sourceInterlockOk = true;
        s.isLockingXray = false;
        s.xrayActualOn = false;
        s.identity.simulated = false;
    });
    devices.refreshPanelsAndLiveStream(nullptr, true);
    EXPECT_EQ(srcPill->property("statusState").toString(), QStringLiteral("ready"));
    EXPECT_TRUE(srcLbl->text().contains(QStringLiteral("Ready")) || srcLbl->text().contains(QStringLiteral("就绪")))
        << srcLbl->text().toStdString();
}

TEST(CtAcquisition, Pr10ReviewR2_P0_1_UnsavedDocumentDialogHungDoesNotDelaySafetyStop) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::DeviceModule devices(shell, env.rt.get());
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(images));

    // Create an unsaved dirty document so shell.requestClosePrecheck invokes UnsavedDocumentsDialog!
    QImage sample(64, 64, QImage::Format_Grayscale16);
    sample.fill(1024);
    const QString docId = images.openInMemoryResultImage(sample, QStringLiteral("UnsavedScanResult"));
    ASSERT_FALSE(docId.isEmpty());
    ASSERT_TRUE(images.hasDirtyDocuments());

    // Start manual X-ray ON + direct detector capture + active motion jog
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    DetectorConfigureParams detCfg;
    detCfg.modeId = 0;
    detCfg.rateHz = 10.0;
    detCfg.targetCount = 0;
    detCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(env.rt->detectorDirect().startCapture(DetectorId::D4343, detCfg, "R2-P0-1").ok());
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());

    std::atomic<int> xrayOffCalls{0};
    std::atomic<int> motionStopCalls{0};
    env.rt->s300().setXRayOffHookForTest([&]() {
        xrayOffCalls.fetch_add(1, std::memory_order_acq_rel);
    });
    env.rt->motionAdapter().setStopAllHookForTest([&]() {
        motionStopCalls.fetch_add(1, std::memory_order_acq_rel);
    });
    auto clearHooks = qScopeGuard([&]() {
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->motionAdapter().setStopAllHookForTest({});
    });

    ct::AppShutdownCoordinator coordinator(*env.rt, &devices, &images);
    bool precheckInvoked = false;
    bool safetyStoppedWhileDialogHung = false;
    bool newStartsRejectedWhileDialogHung = false;
    bool finishCalled = false;
    bool canceledCalled = false;

    images.onUnsavedPromptOverride = [&](const std::vector<ct::UnsavedDocumentEntry> &entries,
                                         workbench::DocumentCloseReason reason) -> ct::UnsavedPromptResult {
        precheckInvoked = true;
        EXPECT_EQ(reason, workbench::DocumentCloseReason::ApplicationExit);
        EXPECT_FALSE(entries.empty());

        // Simulate a hung modal UnsavedDocumentsDialog: do NOT return yet; assert hardware
        // safety stop AND new-start blocking happen independently BEFORE any dialog response!
        DeviceLease probeLease{};
        newStartsRejectedWhileDialogHung =
            env.rt->devices().isShutdownGateActive() &&
            !env.rt->devices().acquireLease("hung_doc_probe", SystemState::Acquiring, true, true, true, &probeLease).ok() &&
            !env.rt->devices().manualSourceXRayOn(SourceId::S300).ok() &&
            !env.rt->devices().moveAxisAbsolute(AxisId::TX, 10.0, 5.0).ok();

        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (SteadyClock::now() < dl) {
            if (xrayOffCalls.load(std::memory_order_acquire) >= 1 &&
                motionStopCalls.load(std::memory_order_acquire) >= 1 &&
                env.rt->s300().snapshot().confirmedXRayOff() &&
                env.rt->motionAdapter().snapshot().allAxesStopped() &&
                !env.rt->d4343().snapshot().acquiring) {
                safetyStoppedWhileDialogHung = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        ct::UnsavedPromptResult res;
        res.action = ct::UnsavedPromptAction::Cancel;
        return res;
    };

    // Wire the ACTUAL window close entry point via shell.setCloseHandler(...)!
    shell.setCloseHandler([&]() {
        ct::AppShutdownCoordinator::ShellCloseCallbacks cbs;
        cbs.confirmExit = [](bool) { return true; }; // operator confirmed exiting during acquisition
        cbs.drainSaveQueue = [](bool &) { return true; };
        cbs.showSafetyAlert = [](const ct::ExitHardwareStopReport &) {
            FAIL() << "Unexpected safety alert on healthy canceled stop";
        };
        cbs.finishExit = [&]() { finishCalled = true; };
        cbs.onCanceled = [&]() { canceledCalled = true; };
        cbs.drainImageRuntime = false;
        return coordinator.handleShellClose(shell, std::move(cbs));
    });

    shell.window()->show();
    QApplication::processEvents();
    const bool closedImmediately = shell.window()->close();
    coordinator.waitForBackgroundWorkers();
    QApplication::processEvents();

    EXPECT_FALSE(closedImmediately);
    EXPECT_TRUE(precheckInvoked);
    EXPECT_TRUE(newStartsRejectedWhileDialogHung);
    EXPECT_TRUE(safetyStoppedWhileDialogHung);
    EXPECT_TRUE(canceledCalled);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    // Canceled precheck MUST NOT auto-resume beam, detector capture, or motion!
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_FALSE(env.rt->detectorDirect().isActive());
    EXPECT_TRUE(env.rt->motionAdapter().snapshot().allAxesStopped());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
}

TEST(CtAcquisition, Pr10ReviewR2_P0_2_ImmediateCancelKeepsGateAndResponsiveRetryHandlesSuccessAndFailure) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr);

    // Part A: Barrier blocks stop feedback -> immediate Cancel -> immediate Retry (responsive, gate active)
    // -> barrier releases with SUCCESS -> MUST NOT auto-close, gate releases, single stop RPC!
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());
    {
        std::atomic<int> xrayOffCalls{0};
        std::promise<void> stopEntered;
        auto stopEnteredFut = stopEntered.get_future();
        std::promise<void> releaseStop;
        auto releaseStopFut = releaseStop.get_future().share();
        std::atomic<bool> entered{false};

        env.rt->s300().setXRayOffHookForTest([&]() {
            xrayOffCalls.fetch_add(1, std::memory_order_acq_rel);
            if (!entered.exchange(true, std::memory_order_acq_rel)) {
                stopEntered.set_value();
            }
            releaseStopFut.wait();
        });
        auto clearHook = qScopeGuard([&]() { env.rt->s300().setXRayOffHookForTest({}); });

        bool finishCalled = false;
        bool alertShown = false;
        int cancelCount = 0;

        // Attempt 1: immediately cancel while hardware stop is blocked on barrier!
        coordinator.beginExit(
            &dummyWin,
            true,
            [](bool &) { return false; }, // immediate cancel!
            [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
            [&]() { finishCalled = true; },
            [&]() { ++cancelCount; },
            /*drainImageRuntime=*/false);

        ASSERT_EQ(stopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_EQ(cancelCount, 1);
        EXPECT_TRUE(coordinator.isHardwareStopInFlight());
        EXPECT_FALSE(coordinator.isShutdownInFlight());
        EXPECT_TRUE(env.rt->devices().isShutdownGateActive());
        DeviceLease probeLease{};
        EXPECT_FALSE(env.rt->devices().acquireLease("r2_p02_a1", SystemState::Acquiring, true, true, true, &probeLease).ok());
        EXPECT_FALSE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

        // Immediate retry while barrier is STILL held -> MUST NOT block UI on join()!
        QElapsedTimer retryTimer;
        retryTimer.start();
        coordinator.beginExit(
            &dummyWin,
            true,
            [](bool &) { return false; }, // cancel retry too
            [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
            [&]() { finishCalled = true; },
            [&]() { ++cancelCount; },
            /*drainImageRuntime=*/false);
        QApplication::processEvents();
        EXPECT_LT(retryTimer.elapsed(), 500);
        EXPECT_EQ(cancelCount, 2);
        EXPECT_TRUE(coordinator.isHardwareStopInFlight());
        EXPECT_TRUE(env.rt->devices().isShutdownGateActive());
        EXPECT_FALSE(env.rt->devices().acquireLease("r2_p02_a2", SystemState::Acquiring, true, true, true, &probeLease).ok());
        EXPECT_EQ(xrayOffCalls.load(std::memory_order_acquire), 1);

        // Release barrier with SUCCESS -> must NOT auto-close, gate releases, FaultLocked kept!
        releaseStop.set_value();
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (coordinator.isHardwareStopInFlight() && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_FALSE(coordinator.isHardwareStopInFlight());
        EXPECT_FALSE(env.rt->devices().isShutdownGateActive());
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(alertShown);
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
        EXPECT_EQ(xrayOffCalls.load(std::memory_order_acquire), 1);
    }

    // Part B: Same barrier sequence -> barrier releases with FAILURE -> MUST deliver failure alert & keep FaultLocked!
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);
    {
        std::promise<void> stopEntered;
        auto stopEnteredFut = stopEntered.get_future();
        std::promise<void> releaseStop;
        auto releaseStopFut = releaseStop.get_future().share();
        std::atomic<bool> entered{false};

        env.rt->s300().setXRayOffHookForTest([&]() {
            if (!entered.exchange(true, std::memory_order_acq_rel)) {
                stopEntered.set_value();
            }
            releaseStopFut.wait();
        });
        auto clearHook = qScopeGuard([&]() {
            env.rt->s300().setXRayOffHookForTest({});
            env.rt->s300().injectUnconfirmedXRayOff(false);
        });

        bool finishCalled = false;
        bool alertShown = false;
        ct::ExitHardwareStopReport lastReport;

        // Attempt 1: immediate cancel
        coordinator.beginExit(
            &dummyWin,
            false,
            [](bool &) { return false; },
            [&](const ct::ExitHardwareStopReport &r) {
                alertShown = true;
                lastReport = r;
            },
            [&]() { finishCalled = true; },
            {},
            /*drainImageRuntime=*/false);
        ASSERT_EQ(stopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_TRUE(env.rt->devices().isShutdownGateActive());

        // Immediate retry while barrier still held -> UI responsive, new starts still blocked!
        QElapsedTimer retryTimer;
        retryTimer.start();
        coordinator.beginExit(
            &dummyWin,
            false,
            [](bool &) { return false; },
            [&](const ct::ExitHardwareStopReport &r) {
                alertShown = true;
                lastReport = r;
            },
            [&]() { finishCalled = true; },
            {},
            /*drainImageRuntime=*/false);
        QApplication::processEvents();
        EXPECT_LT(retryTimer.elapsed(), 500);
        EXPECT_TRUE(env.rt->devices().isShutdownGateActive());
        EXPECT_FALSE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

        // Release barrier with FAILURE -> early alert MUST fire immediately, and once the follow-up
        // diagnostic worker finishes winding down, shutdownGate releases cleanly with NO auto-close!
        releaseStop.set_value();
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while ((!alertShown || coordinator.isHardwareStopInFlight()) && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(alertShown);
        EXPECT_FALSE(lastReport.ok());
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(coordinator.isHardwareStopInFlight());
        EXPECT_FALSE(env.rt->devices().isShutdownGateActive());
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
    }
}

TEST(CtAcquisition, Pr10ReviewR2_P1_1_DiscardOnExitCommittedOnceOnlyAfterConfirmedStop) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    QImage sample(32, 32, QImage::Format_Grayscale16);
    sample.fill(512);
    ASSERT_FALSE(images.openInMemoryResultImage(sample, QStringLiteral("TransientDoc")).isEmpty());
    ASSERT_TRUE(images.hasDirtyDocuments());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, &images, &svc);

    // 1. Choose discard=true, inject hardware stop failure -> app MUST stay open and MUST NOT call discardOnExit()!
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);

    bool alertShown = false;
    bool finishCalled = false;
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!alertShown && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_TRUE(alertShown);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_TRUE(images.hasDirtyDocuments());

    // 2. Recover and submit a real disk save job -> MUST be accepted and persisted to disk!
    env.rt->s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(env.rt->devices().emergencyStopAll("RecoverForSave").ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());

    const QString outPath = env.tempDir.filePath(QStringLiteral("post_failed_exit_save.bin"));
    std::promise<bool> savedPromise;
    auto savedFuture = savedPromise.get_future();
    const bool admitted = svc.submit(
        QStringLiteral("post_fail_lane"), 4096,
        [outPath, &savedPromise](QString) -> QString {
            QFile f(outPath);
            if (!f.open(QIODevice::WriteOnly)) {
                savedPromise.set_value(false);
                return QStringLiteral("open failed");
            }
            const QByteArray payload("CTSTUDIO_SAVE_OK_AFTER_BLOCKED_EXIT");
            const bool ok = (f.write(payload) == payload.size()) && f.flush();
            f.close();
            savedPromise.set_value(ok);
            return ok ? QString() : QStringLiteral("write failed");
        });
    EXPECT_TRUE(admitted);
    ASSERT_EQ(savedFuture.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    EXPECT_TRUE(savedFuture.get());
    {
        QFile verifyFile(outPath);
        ASSERT_TRUE(verifyFile.open(QIODevice::ReadOnly));
        EXPECT_EQ(verifyFile.readAll(), QByteArray("CTSTUDIO_SAVE_OK_AFTER_BLOCKED_EXIT"));
    }

    // 3. Retry exit with discard=true and healthy stop -> succeeds and commits discard strictly ONCE!
    alertShown = false;
    finishCalled = false;
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!finishCalled && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_FALSE(alertShown);
    EXPECT_TRUE(finishCalled);
    EXPECT_TRUE(coordinator.isShutdownVerified());
    EXPECT_TRUE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 1);
    EXPECT_FALSE(images.hasDirtyDocuments());

    // Calling beginExit again after verified exit MUST NOT commit discard a second time!
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        {},
        {},
        {},
        /*drainImageRuntime=*/false);
    EXPECT_EQ(coordinator.discardCommitCount(), 1);
}

TEST(CtAcquisition, Pr10ReviewR3_P0_FailureAlertFiresImmediatelyDuringOpenPromptAndInvalidatesStaleCallback) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);

    // Case A: Beam-off failure arrives while document-precheck prompt is STILL open -> alert MUST fire
    // immediately BEFORE prompt completes, and subsequent stale Cancel callback MUST NOT re-alert/close/discard!
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);
    {
        std::function<void(bool)> pendingPrecheckDone;
        int alertCount = 0;
        int drainCalls = 0;
        bool finishCalled = false;
        ct::ExitHardwareStopReport lastReport;

        coordinator.beginExit(
            &dummyWin,
            false,
            [&](std::function<void(bool)> done) {
                // Keep modal precheck open without calling done yet!
                pendingPrecheckDone = std::move(done);
            },
            [&](bool &discard) {
                ++drainCalls;
                discard = true;
                return true;
            },
            [&](const ct::ExitHardwareStopReport &rep) {
                ++alertCount;
                lastReport = rep;
            },
            [&]() { finishCalled = true; },
            {},
            /*drainImageRuntime=*/false);

        ASSERT_TRUE(static_cast<bool>(pendingPrecheckDone));
        // Pump Qt event loop while prompt has NOT returned -> alert MUST fire immediately!
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(alertCount, 1);
        EXPECT_FALSE(lastReport.beamOffResult.ok());
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(svc.discarding());
        EXPECT_EQ(coordinator.discardCommitCount(), 0);
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);

        // Stale Cancel after prompt eventually closes -> MUST NOT duplicate alert, close, or discard!
        pendingPrecheckDone(false);
        QApplication::processEvents();
        EXPECT_EQ(alertCount, 1);
        EXPECT_EQ(drainCalls, 0);
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(svc.discarding());
        EXPECT_EQ(coordinator.discardCommitCount(), 0);
    }

    // Case B: Motion-stop failure arrives while prompt is STILL open -> stale Continue(true) MUST NOT
    // run drainSaveQueue, discard, close, or duplicate the alert!
    env.rt->s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(env.rt->devices().emergencyStopAll("ClearS300BeforeCaseB").ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    env.homeRequiredAxes();
    env.rt->motionAdapter().injectUnconfirmedStop(true);
    auto clearMotionFault = qScopeGuard([&]() { env.rt->motionAdapter().injectUnconfirmedStop(false); });
    {
        std::function<void(bool)> pendingPrecheckDone;
        int alertCount = 0;
        int drainCalls = 0;
        bool finishCalled = false;
        ct::ExitHardwareStopReport lastReport;

        coordinator.beginExit(
            &dummyWin,
            false,
            [&](std::function<void(bool)> done) {
                pendingPrecheckDone = std::move(done);
            },
            [&](bool &discard) {
                ++drainCalls;
                discard = true;
                return true;
            },
            [&](const ct::ExitHardwareStopReport &rep) {
                ++alertCount;
                lastReport = rep;
            },
            [&]() { finishCalled = true; },
            {},
            /*drainImageRuntime=*/false);

        ASSERT_TRUE(static_cast<bool>(pendingPrecheckDone));
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(alertCount, 1);
        EXPECT_FALSE(lastReport.motionStopResult.ok());
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());

        // Stale Continue(true) MUST be ignored completely!
        pendingPrecheckDone(true);
        QApplication::processEvents();
        EXPECT_EQ(alertCount, 1);
        EXPECT_EQ(drainCalls, 0);
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(svc.discarding());
        EXPECT_EQ(coordinator.discardCommitCount(), 0);
    }
}

TEST(CtAcquisition, Pr10ReviewR3_P1_ActiveCaptureWorkerTimeoutBlocksExitUntilReleasedAndCleansOnce) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    QImage sample(32, 32, QImage::Format_Grayscale16);
    sample.fill(777);
    ASSERT_FALSE(images.openInMemoryResultImage(sample, QStringLiteral("ActiveWorkerDoc")).isEmpty());
    ASSERT_TRUE(images.hasDirtyDocuments());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    // Start DetectorDirectSession and block its worker thread inside previewCallback on a barrier!
    std::promise<void> workerBlocked;
    auto workerBlockedFut = workerBlocked.get_future();
    std::promise<void> releaseWorker;
    auto releaseWorkerFut = releaseWorker.get_future().share();
    std::atomic<bool> blockedSignaled{false};
    env.rt->detectorDirect().setPreviewCallback([&](PreviewImagePacket) {
        if (!blockedSignaled.exchange(true, std::memory_order_acq_rel)) {
            workerBlocked.set_value();
        }
        releaseWorkerFut.wait();
    });
    auto clearPreviewCb = qScopeGuard([&]() {
        if (!blockedSignaled.exchange(true, std::memory_order_acq_rel)) {
            workerBlocked.set_value();
        }
        try { releaseWorker.set_value(); } catch (...) {}
        env.rt->detectorDirect().setPreviewCallback({});
        (void)env.rt->detectorDirect().waitUntilIdle(std::chrono::seconds(3));
    });

    DetectorConfigureParams detCfg;
    detCfg.modeId = 0;
    detCfg.rateHz = 10.0;
    detCfg.targetCount = 0;
    detCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(env.rt->detectorDirect().startCapture(DetectorId::D4343, detCfg, "R3-P1").ok());
    ASSERT_EQ(workerBlockedFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, &images, &svc);
    coordinator.setWorkerWaitTimeoutsForTest(std::chrono::milliseconds(200),
                                             std::chrono::milliseconds(150));

    // Attempt 1: Hardware stops cleanly, BUT DetectorDirectSession worker stays blocked past timeout!
    // Must block exit, NOT discard, NOT set shutdownVerified, and report unfinished task name!
    bool alertShown = false;
    bool finishCalled = false;
    ct::ExitHardwareStopReport lastReport;
    coordinator.beginExit(
        shell.window(),
        true,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &rep) {
            alertShown = true;
            lastReport = rep;
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!alertShown && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_TRUE(alertShown);
    EXPECT_TRUE(lastReport.hardwareStoppedOk());
    EXPECT_FALSE(lastReport.workersFinishedOk());
    EXPECT_FALSE(lastReport.detectorDirectWorkerFinished);
    EXPECT_NE(lastReport.unfinishedTasksDetail.find("DetectorDirectSession"), std::string::npos);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_TRUE(images.hasDirtyDocuments());

    // Release blocked capture worker, wait for idle, and retry exit -> succeeds & cleans up strictly ONCE!
    releaseWorker.set_value();
    ASSERT_TRUE(env.rt->detectorDirect().waitUntilIdle(std::chrono::seconds(3)));
    alertShown = false;
    finishCalled = false;
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!finishCalled && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_FALSE(alertShown);
    EXPECT_TRUE(finishCalled);
    EXPECT_TRUE(coordinator.isShutdownVerified());
    EXPECT_TRUE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 1);
    EXPECT_FALSE(images.hasDirtyDocuments());
}

TEST(CtAcquisition, Pr10ReviewR3_P1_UnsavedExitPromptTextMatchesSafeStopPolicyInZhAndEn) {
    // Verify real ImageModule prompt summary for ApplicationExit in BOTH en_US and zh_CN compiled catalogs!
    {
        QTranslator enTr;
        ASSERT_TRUE(enTr.load(QStringLiteral(":/ct/i18n/ctstudio_en_US.qm")));
        QCoreApplication::installTranslator(&enTr);
        auto removeEn = qScopeGuard([&]() { QCoreApplication::removeTranslator(&enTr); });

        const QString enText = ct::ImageModule::unsavedPromptSummaryForReason(
            workbench::DocumentCloseReason::ApplicationExit);
        EXPECT_FALSE(enText.contains(QStringLiteral("stopping equipment"), Qt::CaseInsensitive))
            << enText.toStdString();
        EXPECT_TRUE(enText.contains(QStringLiteral("aborts closing"), Qt::CaseInsensitive))
            << enText.toStdString();
        EXPECT_TRUE(enText.contains(QStringLiteral("safety stop"), Qt::CaseInsensitive))
            << enText.toStdString();
        EXPECT_TRUE(enText.contains(QStringLiteral("will not auto-resume"), Qt::CaseInsensitive))
            << enText.toStdString();
    }
    {
        QTranslator zhTr;
        ASSERT_TRUE(zhTr.load(QStringLiteral(":/ct/i18n/ctstudio_zh_CN.qm")));
        QCoreApplication::installTranslator(&zhTr);
        auto removeZh = qScopeGuard([&]() { QCoreApplication::removeTranslator(&zhTr); });

        const QString zhText = ct::ImageModule::unsavedPromptSummaryForReason(
            workbench::DocumentCloseReason::ApplicationExit);
        EXPECT_FALSE(zhText.contains(QStringLiteral("不会关闭软件或停机")))
            << zhText.toStdString();
        EXPECT_TRUE(zhText.contains(QStringLiteral("仅中止退出")))
            << zhText.toStdString();
        EXPECT_TRUE(zhText.contains(QStringLiteral("继续")))
            << zhText.toStdString();
        EXPECT_TRUE(zhText.contains(QStringLiteral("不会自动恢复")))
            << zhText.toStdString();
    }
}

TEST(CtAcquisition, Pr10ReviewR4_BeamOffFailureWithStuckAcquisitionWorkerAlertsImmediatelyWithoutDuplicate) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    // Start a real AcquisitionService AreaDR run with simulatedOffAckDelay > waitForCurrentRun timeout
    // so AcquisitionService worker stays active past timeout WHILE beam-off confirmation fails immediately!
    env.rt->acquisition().setSimulatedOffAckDelayForTest(std::chrono::milliseconds(1200));
    auto resetDelay = qScopeGuard([&]() {
        env.rt->acquisition().setSimulatedOffAckDelayForTest(std::chrono::milliseconds(0));
        env.rt->s300().injectUnconfirmedXRayOff(false);
        (void)env.rt->acquisition().requestStopOrAbort("cleanup");
        (void)env.rt->acquisition().waitForCurrentRun(std::chrono::seconds(3));
    });

    ScanRecipe recipe;
    recipe.pair = PairId::P300_AREA;
    recipe.kind = ScanKind::AreaDR;
    recipe.tubeKv = 120.0;
    recipe.tubeMicroAmp = 150.0;
    recipe.frameCount = 200;
    recipe.averageFrames = 1;
    recipe.rateHz = 5.0;
    ASSERT_TRUE(env.rt->acquisition().startRun(recipe).ok());
    ASSERT_TRUE(waitUntilRunState(env.rt->acquisition(), RunState::Running, std::chrono::seconds(3)));

    // Inject beam-off confirmation failure simultaneously with long AcquisitionService teardown!
    env.rt->s300().injectUnconfirmedXRayOff(true);

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);
    coordinator.setWorkerWaitTimeoutsForTest(std::chrono::milliseconds(800),
                                             std::chrono::milliseconds(200));

    int alertCount = 0;
    bool finishCalled = false;
    ct::ExitHardwareStopReport firstAlertReport;
    QElapsedTimer timer;
    timer.start();
    qint64 firstAlertMs = -1;

    coordinator.beginExit(
        &dummyWin,
        true,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &rep) {
            ++alertCount;
            if (firstAlertMs < 0) {
                firstAlertMs = timer.elapsed();
                firstAlertReport = rep;
            }
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);

    // Alert MUST arrive immediately upon hardware beam-off failure — STRICTLY BEFORE the 800ms
    // AcquisitionService worker wait timeout!
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_GE(firstAlertMs, 0);
    EXPECT_LT(firstAlertMs, 500) << "Hardware failure alert must not wait for 800ms worker timeout!";
    EXPECT_FALSE(firstAlertReport.beamOffResult.ok());
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);

    // Wait for the background worker wait timeout to finish too -> MUST NOT fire duplicate alert,
    // MUST NOT close, MUST NOT discard!
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (coordinator.isHardwareStopInFlight() && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    QApplication::processEvents();
    EXPECT_FALSE(coordinator.isHardwareStopInFlight());
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
}

TEST(CtAcquisition, Pr10ReviewR5_P1_FirstStopFailureAlertsBeforeHungSecondXRayOffRetry) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    // Inject unconfirmed beam-off on the 1st emergencyStopAll(), AND block the 2nd requestXRayOff()
    // (from follow-up manualXRayOffAll()) on a barrier!
    env.rt->s300().injectUnconfirmedXRayOff(true);
    std::atomic<int> xrayOffCallCount{0};
    std::promise<void> secondCallEntered;
    auto secondCallEnteredFut = secondCallEntered.get_future();
    std::promise<void> releaseSecondCall;
    auto releaseSecondCallFut = releaseSecondCall.get_future().share();
    std::atomic<bool> secondSignaled{false};

    env.rt->s300().setXRayOffHookForTest([&]() {
        const int n = xrayOffCallCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 2) {
            if (!secondSignaled.exchange(true, std::memory_order_acq_rel)) {
                secondCallEntered.set_value();
            }
            releaseSecondCallFut.wait();
        }
    });

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);
    // Construct barrier-releasing guard AFTER coordinator so early ASSERT returns release barriers
    // BEFORE ~AppShutdownCoordinator() joins background threads!
    auto cleanup = qScopeGuard([&]() {
        try { releaseSecondCall.set_value(); } catch (...) {}
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->s300().injectUnconfirmedXRayOff(false);
    });

    int alertCount = 0;
    bool finishCalled = false;
    ct::ExitHardwareStopReport alertReport;

    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &rep) {
            ++alertCount;
            alertReport = rep;
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);

    // Wait until the 2nd requestXRayOff() is actively stalled on our barrier, AND verify the
    // failure alert has ALREADY been delivered BEFORE releasing the barrier!
    ASSERT_EQ(secondCallEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(alertReport.emergencyStopResult.ok());
    EXPECT_FALSE(alertReport.beamOffResult.ok());
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);

    // Release 2nd call barrier and wait for background stop worker to wind down -> NO duplicate alert,
    // NO discard, NO close!
    releaseSecondCall.set_value();
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (coordinator.isHardwareStopInFlight() && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    QApplication::processEvents();
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
}

TEST(CtAcquisition, Pr10ReviewR5_P1_ImmediateRetryAfterEarlyAlertIsolatesGenerationAndIgnoresStaleFailure) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    env.rt->s300().injectUnconfirmedXRayOff(true);

    std::atomic<int> xrayOffCallCount{0};
    std::promise<void> gen1RetryEntered;
    auto gen1RetryEnteredFut = gen1RetryEntered.get_future();
    std::promise<void> releaseGen1Retry;
    auto releaseGen1RetryFut = releaseGen1Retry.get_future().share();

    std::promise<void> gen2StopEntered;
    auto gen2StopEnteredFut = gen2StopEntered.get_future();
    std::promise<void> releaseGen2Stop;
    auto releaseGen2StopFut = releaseGen2Stop.get_future().share();

    std::atomic<bool> gen1Signaled{false};
    std::atomic<bool> gen2Signaled{false};

    env.rt->s300().setXRayOffHookForTest([&]() {
        const int n = xrayOffCallCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 2) {
            // Gen 1 follow-up manualXRayOffAll() winding down
            if (!gen1Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen1RetryEntered.set_value();
            }
            releaseGen1RetryFut.wait();
        } else if (n == 3) {
            // Gen 2 independent retry emergencyStopAll()
            if (!gen2Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen2StopEntered.set_value();
            }
            releaseGen2StopFut.wait();
        }
    });

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);
    // Construct barrier-releasing guard AFTER coordinator so any ASSERT failure releases all
    // barriers BEFORE ~AppShutdownCoordinator() joins background threads!
    auto cleanup = qScopeGuard([&]() {
        try { releaseGen1Retry.set_value(); } catch (...) {}
        try { releaseGen2Stop.set_value(); } catch (...) {}
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->s300().injectUnconfirmedXRayOff(false);
    });

    int alertCount = 0;
    bool finishCalled = false;

    // Gen 1: beam-off fails -> early alert fires while Gen 1's background thread stays blocked on barrier!
    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);

    ASSERT_EQ(gen1RetryEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(coordinator.isShutdownInFlight());
    EXPECT_TRUE(coordinator.isHardwareStopInFlight());

    // Clear the hardware fault so Gen 2 will succeed, then IMMEDIATELY retry Exit (Gen 2)
    // while Gen 1 is STILL blocked winding down!
    env.rt->s300().injectUnconfirmedXRayOff(false);
    QElapsedTimer retryTimer;
    retryTimer.start();
    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    EXPECT_LT(retryTimer.elapsed(), 500);
    ASSERT_EQ(gen2StopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    EXPECT_TRUE(coordinator.isShutdownInFlight());

    // Release Gen 1 FIRST while Gen 2 is STILL waiting -> pump Qt events so Gen 1's stale failure
    // completion runs while Gen 2 is active! Gen 1 MUST NOT re-alert and MUST NOT abort Gen 2!
    releaseGen1Retry.set_value();
    for (int i = 0; i < 30; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_TRUE(coordinator.isShutdownInFlight());
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());

    // Now release Gen 2 -> Gen 2 succeeds cleanly and commits discard strictly once!
    releaseGen2Stop.set_value();
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!finishCalled && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_TRUE(finishCalled);
    EXPECT_TRUE(coordinator.isShutdownVerified());
    EXPECT_TRUE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 1);
}

TEST(CtAcquisition, Pr10ReviewR6_P0_MultiDeviceFailureReportsBothBeamOffAndPlcDisconnectWithoutFalseConfirmed) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    // Simultaneously inject S300 beam-off failure AND mid-session PLC disconnect!
    env.rt->s300().injectUnconfirmedXRayOff(true);
    ASSERT_TRUE(env.rt->motionAdapter().disconnect().ok());

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);
    auto cleanup = qScopeGuard([&]() {
        env.rt->s300().injectUnconfirmedXRayOff(false);
    });

    int alertCount = 0;
    bool finishCalled = false;
    ct::ExitHardwareStopReport alertReport;

    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &rep) {
            ++alertCount;
            alertReport = rep;
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);

    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(alertReport.emergencyStopResult.ok());
    // BOTH subsystems MUST report failure with their distinct reasons — NEVER Confirmed OFF / Confirmed Stopped!
    EXPECT_FALSE(alertReport.beamOffResult.ok());
    EXPECT_FALSE(alertReport.beamOffResult.error.message.empty());
    EXPECT_FALSE(alertReport.motionStopResult.ok());
    EXPECT_FALSE(alertReport.motionStopResult.error.message.empty());
    EXPECT_NE(alertReport.beamOffResult.error.message, alertReport.motionStopResult.error.message);

    const QString beamStatusText = alertReport.beamOffResult.ok()
        ? QStringLiteral("Confirmed OFF")
        : QString::fromUtf8(alertReport.beamOffResult.error.message.c_str());
    const QString motionStatusText = alertReport.motionStopResult.ok()
        ? QStringLiteral("Confirmed Stopped")
        : QString::fromUtf8(alertReport.motionStopResult.error.message.c_str());
    EXPECT_NE(beamStatusText, QStringLiteral("Confirmed OFF"));
    EXPECT_NE(motionStatusText, QStringLiteral("Confirmed Stopped"));

    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
}

TEST(CtAcquisition, Pr10ReviewR6_P1_NewGenerationFinishingBeforeOldWorkerDefersExitUntilDrain) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    QImage sample(32, 32, QImage::Format_Grayscale16);
    sample.fill(2048);
    ASSERT_FALSE(images.openInMemoryResultImage(sample, QStringLiteral("ReverseBarrierDoc")).isEmpty());
    ASSERT_TRUE(images.hasDirtyDocuments());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    env.rt->s300().injectUnconfirmedXRayOff(true);

    std::atomic<int> xrayOffCallCount{0};
    std::promise<void> gen1RetryEntered;
    auto gen1RetryEnteredFut = gen1RetryEntered.get_future();
    std::promise<void> releaseGen1Retry;
    auto releaseGen1RetryFut = releaseGen1Retry.get_future().share();

    std::promise<void> gen2StopEntered;
    auto gen2StopEnteredFut = gen2StopEntered.get_future();
    std::promise<void> releaseGen2Stop;
    auto releaseGen2StopFut = releaseGen2Stop.get_future().share();

    std::atomic<bool> gen1Signaled{false};
    std::atomic<bool> gen2Signaled{false};

    env.rt->s300().setXRayOffHookForTest([&]() {
        const int n = xrayOffCallCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 2) {
            if (!gen1Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen1RetryEntered.set_value();
            }
            releaseGen1RetryFut.wait();
        } else if (n == 3) {
            if (!gen2Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen2StopEntered.set_value();
            }
            releaseGen2StopFut.wait();
        }
    });

    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, &images, &svc);
    // Construct barrier-releasing guard AFTER coordinator so early ASSERT returns release barriers
    // BEFORE ~AppShutdownCoordinator() joins background threads!
    auto cleanup = qScopeGuard([&]() {
        try { releaseGen1Retry.set_value(); } catch (...) {}
        try { releaseGen2Stop.set_value(); } catch (...) {}
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->s300().injectUnconfirmedXRayOff(false);
    });

    int alertCount = 0;
    bool finishCalled = false;

    // Gen 1 fails beam-off -> early alert fires while Gen 1 stays blocked on gen1Retry barrier
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);

    ASSERT_EQ(gen1RetryEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);

    // Clear fault and immediately retry (Gen 2) while Gen 1 is STILL blocked
    env.rt->s300().injectUnconfirmedXRayOff(false);
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    ASSERT_EQ(gen2StopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // REVERSE ORDER: Release Gen 2 FIRST while Gen 1 is STILL blocked on its barrier!
    releaseGen2Stop.set_value();
    for (int i = 0; i < 30; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // While Gen 1 is still alive: UI MUST stay responsive, NO irreversible discard/cleanup/close yet!
    EXPECT_TRUE(shell.window()->isEnabled());
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_TRUE(images.hasDirtyDocuments());

    // Now release Gen 1 -> Gen 1 drains without duplicate alert, and deferred verified exit commits ONCE!
    releaseGen1Retry.set_value();
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!finishCalled && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_TRUE(finishCalled);
    EXPECT_TRUE(coordinator.isShutdownVerified());
    EXPECT_TRUE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 1);
    EXPECT_FALSE(images.hasDirtyDocuments());

    QElapsedTimer joinTimer;
    joinTimer.start();
    coordinator.waitForBackgroundWorkers();
    EXPECT_LT(joinTimer.elapsed(), 200);
}

TEST(CtAcquisition, Pr10ReviewR7_P1_DeferredExitRePrechecksNewUnsavedDocumentAndAllowsCancel) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    QImage initialSample(32, 32, QImage::Format_Grayscale16);
    initialSample.fill(1024);
    ASSERT_FALSE(images.openInMemoryResultImage(initialSample, QStringLiteral("InitialDoc")).isEmpty());
    ASSERT_TRUE(images.hasDirtyDocuments());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    env.rt->s300().injectUnconfirmedXRayOff(true);

    std::atomic<int> xrayOffCallCount{0};
    std::promise<void> gen1RetryEntered;
    auto gen1RetryEnteredFut = gen1RetryEntered.get_future();
    std::promise<void> releaseGen1Retry;
    auto releaseGen1RetryFut = releaseGen1Retry.get_future().share();

    std::promise<void> gen2StopEntered;
    auto gen2StopEnteredFut = gen2StopEntered.get_future();
    std::promise<void> releaseGen2Stop;
    auto releaseGen2StopFut = releaseGen2Stop.get_future().share();

    std::atomic<bool> gen1Signaled{false};
    std::atomic<bool> gen2Signaled{false};

    env.rt->s300().setXRayOffHookForTest([&]() {
        const int n = xrayOffCallCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 2) {
            if (!gen1Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen1RetryEntered.set_value();
            }
            releaseGen1RetryFut.wait();
        } else if (n == 3) {
            if (!gen2Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen2StopEntered.set_value();
            }
            releaseGen2StopFut.wait();
        }
    });

    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, &images, &svc);
    // Construct barrier-releasing guard AFTER coordinator so early ASSERT returns release barriers
    // BEFORE ~AppShutdownCoordinator() joins background threads!
    auto cleanup = qScopeGuard([&]() {
        try { releaseGen1Retry.set_value(); } catch (...) {}
        try { releaseGen2Stop.set_value(); } catch (...) {}
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->s300().injectUnconfirmedXRayOff(false);
    });

    int alertCount = 0;
    bool finishCalled = false;
    int cancelCount = 0;

    // Gen 1 fails beam-off -> early alert fires while Gen 1 stays blocked on gen1Retry barrier
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        [&]() { ++cancelCount; },
        /*drainImageRuntime=*/false);

    ASSERT_EQ(gen1RetryEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);

    // Clear fault and immediately retry (Gen 2) while Gen 1 is STILL blocked
    env.rt->s300().injectUnconfirmedXRayOff(false);
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        [&]() { ++cancelCount; },
        /*drainImageRuntime=*/false);
    ASSERT_EQ(gen2StopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Reverse order: Release Gen 2 FIRST so exit enters deferred wait with UI enabled & responsive!
    releaseGen2Stop.set_value();
    for (int i = 0; i < 20; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(shell.window()->isEnabled());
    EXPECT_FALSE(finishCalled);
    EXPECT_EQ(coordinator.discardCommitCount(), 0);

    // While waiting for Gen 1 to drain, an async task / user creates a NEW unsaved result image!
    QImage lateSample(32, 32, QImage::Format_Grayscale16);
    lateSample.fill(4096);
    const QString lateDocId = images.openInMemoryResultImage(lateSample, QStringLiteral("LateAsyncResult"));
    ASSERT_FALSE(lateDocId.isEmpty());

    bool rePrecheckInvoked = false;
    bool sawLateDocInPrecheck = false;
    images.onUnsavedPromptOverride = [&](const std::vector<ct::UnsavedDocumentEntry> &entries,
                                         workbench::DocumentCloseReason reason) -> ct::UnsavedPromptResult {
        rePrecheckInvoked = true;
        EXPECT_EQ(reason, workbench::DocumentCloseReason::ApplicationExit);
        for (const auto &e : entries) {
            if (e.documentId == lateDocId) sawLateDocInPrecheck = true;
        }
        ct::UnsavedPromptResult res;
        res.action = ct::UnsavedPromptAction::Cancel;
        return res;
    };

    // Release Gen 1 -> coordinator MUST detect the newly added unsaved document, re-run precheck,
    // and upon Cancel MUST NOT close, MUST NOT discard, and MUST keep LateAsyncResult intact!
    releaseGen1Retry.set_value();
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!rePrecheckInvoked && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    QApplication::processEvents();
    EXPECT_TRUE(rePrecheckInvoked);
    EXPECT_TRUE(sawLateDocInPrecheck);
    EXPECT_GE(cancelCount, 1);
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_TRUE(images.hasDirtyDocuments());
    EXPECT_NE(shell.documentWidget(lateDocId), nullptr);
}

TEST(CtAcquisition, Pr10ReviewR8_P1_AsyncImageDuringSaveDrainAndNewSaveSubmissionTriggerRePrecheck) {
    // Part A (Round 8 P1): ZERO legacy background workers! While drainSaveQueue_() runs a nested
    // event loop after document precheck already succeeded, an async task creates a new unsaved
    // memory image via openInMemoryResultImage(). Coordinator MUST re-run document precheck before
    // discarding/closing; canceling preserves the new image and commits 0 discards.
    {
        TestEnv env;
        env.homeRequiredAxes();
        workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                           QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
        workbench::WorkbenchShell shell(appInfo);
        ct::ImageModule images(shell);
        ASSERT_TRUE(shell.registerModule(images));

        constexpr quint64 GiB = 1ULL << 30;
        ImageSaveService svc(64);
        svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

        ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, &images, &svc);

        QString asyncDocId;
        int docPrecheckCalls = 0;
        int drainCalls = 0;
        bool sawAsyncDocInSecondPrecheck = false;
        bool finishCalled = false;
        int cancelCount = 0;

        images.onUnsavedPromptOverride = [&](const std::vector<ct::UnsavedDocumentEntry> &entries,
                                             workbench::DocumentCloseReason reason) -> ct::UnsavedPromptResult {
            EXPECT_EQ(reason, workbench::DocumentCloseReason::ApplicationExit);
            for (const auto &e : entries) {
                if (!asyncDocId.isEmpty() && e.documentId == asyncDocId) {
                    sawAsyncDocInSecondPrecheck = true;
                }
            }
            ct::UnsavedPromptResult res;
            res.action = ct::UnsavedPromptAction::Cancel;
            return res;
        };

        coordinator.beginExit(
            shell.window(),
            false,
            [&](std::function<void(bool)> done) {
                ++docPrecheckCalls;
                images.requestApplicationExitPrecheck(std::move(done));
            },
            [&](bool &discard) {
                ++drainCalls;
                if (drainCalls == 1) {
                    // Simulate async processing completing while save-queue modal dialog is open!
                    QImage asyncImg(32, 32, QImage::Format_Grayscale16);
                    asyncImg.fill(3333);
                    asyncDocId = images.openInMemoryResultImage(asyncImg, QStringLiteral("AsyncDuringSaveDrain"));
                }
                discard = true;
                return true;
            },
            [](const ct::ExitHardwareStopReport &) {
                FAIL() << "Unexpected safety alert on healthy stop";
            },
            [&]() { finishCalled = true; },
            [&]() { ++cancelCount; },
            /*drainImageRuntime=*/false);

        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while ((docPrecheckCalls < 2 || coordinator.isHardwareStopInFlight()) && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        QApplication::processEvents();

        ASSERT_FALSE(asyncDocId.isEmpty());
        EXPECT_EQ(docPrecheckCalls, 2);
        EXPECT_TRUE(sawAsyncDocInSecondPrecheck);
        EXPECT_GE(cancelCount, 1);
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(svc.discarding());
        EXPECT_EQ(coordinator.discardCommitCount(), 0);
        EXPECT_TRUE(images.hasDirtyDocuments());
        EXPECT_NE(shell.documentWidget(asyncDocId), nullptr);
    }

    // Part B (Round 8 monotonic submittedSeq): Even if an old 4 KiB save finishes and a new 4 KiB
    // save is enqueued while stop is finishing (identical counts & bytes!), submittedSeq strictly
    // increments, triggering save-queue re-confirmation and preserving the new save on cancel!
    {
        TestEnv env;
        env.homeRequiredAxes();
        ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
        ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

        constexpr quint64 GiB = 1ULL << 30;
        ImageSaveService svc(64);
        svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

        auto waitUntilSaveQueueDrained = [&](std::chrono::milliseconds timeout) -> std::optional<SaveStats> {
            const auto deadline = SteadyClock::now() + timeout;
            while (SteadyClock::now() < deadline) {
                const auto st = svc.stats();
                if (st.tasks == 0 && st.used == 0) {
                    return st;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            const auto st = svc.stats();
            if (st.tasks == 0 && st.used == 0) {
                return st;
            }
            return std::nullopt;
        };

        // Submit & complete an initial 4096-byte job first, then wait on ONE consistent stats
        // snapshot where tasks == 0 && used == 0 before inspecting submittedSeq!
        std::promise<void> firstJobDone;
        auto firstJobDoneFut = firstJobDone.get_future();
        ASSERT_TRUE(svc.submit(QStringLiteral("lane_seq"), 4096, [&](QString) {
            firstJobDone.set_value();
            return QString();
        }));
        ASSERT_EQ(firstJobDoneFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        const auto stAfterFirst = waitUntilSaveQueueDrained(std::chrono::seconds(3));
        ASSERT_TRUE(stAfterFirst.has_value());
        EXPECT_EQ(stAfterFirst->tasks, 0u);
        EXPECT_EQ(stAfterFirst->used, 0u);
        EXPECT_EQ(stAfterFirst->submittedSeq, 1u);

        std::promise<void> stopEntered;
        auto stopEnteredFut = stopEntered.get_future();
        std::promise<void> releaseStop;
        auto releaseStopFut = releaseStop.get_future().share();
        std::atomic<bool> signaled{false};
        env.rt->s300().setXRayOffHookForTest([&]() {
            if (!signaled.exchange(true, std::memory_order_acq_rel)) {
                stopEntered.set_value();
            }
            releaseStopFut.wait();
        });

        // Delay returning from the 2nd save callback behind a barrier AFTER notifying secondJobDone
        // to prove waitUntilSaveQueueDrained() never prematurely reports queue drained while
        // ImageSaveService has not yet reclaimed used bytes and removed the lane!
        std::promise<void> secondJobDone;
        auto secondJobDoneFut = secondJobDone.get_future();
        std::promise<void> releaseSecondCallbackReturn;
        auto releaseSecondCallbackReturnFut = releaseSecondCallbackReturn.get_future().share();

        QWidget dummyWin;
        ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);
        auto cleanup = qScopeGuard([&]() {
            try { releaseSecondCallbackReturn.set_value(); } catch (...) {}
            try { releaseStop.set_value(); } catch (...) {}
            env.rt->s300().setXRayOffHookForTest({});
        });

        int drainCalls = 0;
        bool finishCalled = false;
        int cancelCount = 0;

        coordinator.beginExit(
            &dummyWin,
            false,
            [&](bool &discard) {
                ++drainCalls;
                if (drainCalls == 1) {
                    discard = true;
                    return true;
                }
                // Second confirmation triggered by new submittedSeq -> operator cancels!
                return false;
            },
            [](const ct::ExitHardwareStopReport &) {
                FAIL() << "Unexpected safety alert";
            },
            [&]() { finishCalled = true; },
            [&]() { ++cancelCount; },
            /*drainImageRuntime=*/false);

        ASSERT_EQ(stopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_EQ(drainCalls, 1);

        // Submit a NEW 4096-byte save job while stop is still in flight; delay callback return!
        const QString secondOutPath = env.tempDir.filePath(QStringLiteral("second_seq_save.bin"));
        ASSERT_TRUE(svc.submit(QStringLiteral("lane_seq"), 4096, [&, secondOutPath](QString) {
            QFile f(secondOutPath);
            if (f.open(QIODevice::WriteOnly)) {
                f.write("SEQ_JOB_2_PERSISTED");
                f.close();
            }
            secondJobDone.set_value();
            releaseSecondCallbackReturnFut.wait();
            return QString();
        }));
        ASSERT_EQ(secondJobDoneFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        // While callback return is still held by barrier, queue MUST NOT report drained yet!
        EXPECT_FALSE(waitUntilSaveQueueDrained(std::chrono::milliseconds(40)).has_value());
        EXPECT_EQ(svc.stats().used, 4096u);

        // Release callback return and verify one consistent drained snapshot where tasks==0, used==0,
        // and submittedSeq strictly incremented from 1 -> 2!
        releaseSecondCallbackReturn.set_value();
        const auto stAfterSecond = waitUntilSaveQueueDrained(std::chrono::seconds(3));
        ASSERT_TRUE(stAfterSecond.has_value());
        EXPECT_EQ(stAfterSecond->tasks, 0u);
        EXPECT_EQ(stAfterSecond->used, 0u);
        EXPECT_EQ(stAfterSecond->submittedSeq, 2u);

        releaseStop.set_value();
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while ((drainCalls < 2 || coordinator.isHardwareStopInFlight()) && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        QApplication::processEvents();

        EXPECT_EQ(drainCalls, 2);
        EXPECT_GE(cancelCount, 1);
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(svc.discarding());
        EXPECT_EQ(coordinator.discardCommitCount(), 0);
        {
            QFile verifyFile(secondOutPath);
            ASSERT_TRUE(verifyFile.open(QIODevice::ReadOnly));
            EXPECT_EQ(verifyFile.readAll(), QByteArray("SEQ_JOB_2_PERSISTED"));
        }
    }
}

// ============================================================================
// PR #10 Round 9 P0 Regression 1:
// During requestSwitchPair() window after lease revocation + Switching entry
// and BEFORE abort hook sets abortRequested, shared checkRuntimeSafetyGate()
// and AcquisitionService::requestResume() must fail closed (Busy/LeaseConflict),
// never allowing resume or any new X-ray ON request from the old paused task.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR9_P0_SwitchBarrierRejectsResumeAndBlocksOldTaskBeamOn) {
    TestEnv env(5, 5);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.projectionCount = 8;
    r.settleTimeMs = 15;
    r.keepXRayOnBetweenSteps = true;
    ASSERT_TRUE(acq.startRun(r).ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

    ASSERT_TRUE(acq.requestPause().ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Paused, std::chrono::milliseconds(4000)));
    ASSERT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    const auto xrayOnCountAtPause = env.rt->s300().xrayOnRequestCountForTest();
    const auto switchGenBefore = dm.switchGeneration();
    const auto oldLease = dm.activeLease();
    ASSERT_TRUE(oldLease.has_value());
    ASSERT_EQ(oldLease->switchGeneration, switchGenBefore);

    std::promise<void> hookEntered;
    auto hookEnteredFut = hookEntered.get_future();
    std::promise<void> releaseHook;
    auto releaseHookFut = releaseHook.get_future().share();
    bool hookReleased = false;

    auto switchFut = std::async(std::launch::async, [&]() {
        return dm.requestSwitchPair(PairId::P600_AREA, true, [&](const std::string &why) {
            hookEntered.set_value();
            releaseHookFut.wait();
            (void)acq.requestStopOrAbort(why);
            (void)acq.waitForCurrentRun(std::chrono::milliseconds(5000));
        });
    });

    auto cleanup = qScopeGuard([&]() {
        if (!hookReleased) {
            hookReleased = true;
            try { releaseHook.set_value(); } catch (...) {}
        }
        if (switchFut.valid()) {
            (void)switchFut.get();
        }
    });

    ASSERT_EQ(hookEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Deterministically inside the window: lease revoked, state=Switching, switchGeneration
    // incremented, abortRequested NOT yet set by abortRunningTaskHook!
    EXPECT_EQ(dm.systemState(), SystemState::Switching);
    EXPECT_FALSE(dm.activeLease().has_value());
    EXPECT_GT(dm.switchGeneration(), switchGenBefore);

    const auto leaseCheck = dm.verifyLeaseActive(*oldLease, /*requireXRay=*/true);
    EXPECT_FALSE(leaseCheck.ok());
    EXPECT_EQ(leaseCheck.category, ErrorCategory::Busy);

    const auto sharedGate = dm.checkRuntimeSafetyGate();
    EXPECT_FALSE(sharedGate.ok());
    EXPECT_EQ(sharedGate.category, ErrorCategory::Busy);

    const auto resumeRes = acq.requestResume();
    EXPECT_FALSE(resumeRes.ok());
    EXPECT_EQ(resumeRes.error.category, ErrorCategory::Busy);

    // Let the 25 ms watchdog run several ticks during Switching: must NOT falsely trip FaultLocked,
    // and the paused old task must NOT issue any new X-ray ON request.
    std::this_thread::sleep_for(std::chrono::milliseconds(90));
    EXPECT_EQ(dm.systemState(), SystemState::Switching);
    EXPECT_EQ(env.rt->s300().xrayOnRequestCountForTest(), xrayOnCountAtPause);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    hookReleased = true;
    releaseHook.set_value();
    const auto swRes = switchFut.get();
    ASSERT_TRUE(swRes.ok()) << swRes.error.message;
    EXPECT_EQ(dm.activePair(), PairId::P600_AREA);
    EXPECT_EQ(dm.systemState(), SystemState::Idle);
    EXPECT_EQ(env.rt->s300().xrayOnRequestCountForTest(), xrayOnCountAtPause);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    ASSERT_FALSE(acq.runHistory().empty());
    EXPECT_EQ(acq.runHistory().back().state, RunState::Aborted);
}

// ============================================================================
// PR #10 Round 9 P0 Regression 2:
// (A) Normal pair switch while active source is emitting does NOT falsely
//     trip FaultLocked under background watchdog polling.
// (B) Real safety interlock during Switching IS detected and latches FaultLocked.
// (C) Inactive source rogue emission during Switching IS detected even while
//     the active source is still emitting (not shadowed by ActiveRogueEmissionGuard).
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR9_P0_NormalSwitchNoFalseFaultLockAndRealHazardsDetectedDuringSwitch) {
    TestEnv env(5, 5);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    // --- Part A: Normal switch while emitting + watchdog ticking during Switching ---
    {
        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaStepCT;
        r.projectionCount = 20;
        r.settleTimeMs = 15;
        r.keepXRayOnBetweenSteps = true;
        ASSERT_TRUE(acq.startRun(r).ok());
        ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

        const auto beamDl = SteadyClock::now() + std::chrono::seconds(3);
        while (!env.rt->s300().snapshot().xrayActualOn.value_or(false) && SteadyClock::now() < beamDl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(env.rt->s300().snapshot().xrayActualOn.value_or(false));

        dm.setSwitchDelayForTestMs(120);
        auto resetDelay = qScopeGuard([&]() { dm.setSwitchDelayForTestMs(0); });
        const auto swRes = dm.requestSwitchPair(PairId::P600_LINE, true);
        ASSERT_TRUE(swRes.ok()) << swRes.error.message;
        EXPECT_EQ(dm.activePair(), PairId::P600_LINE);
        EXPECT_EQ(dm.systemState(), SystemState::Idle);
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        EXPECT_TRUE(env.rt->s600().snapshot().confirmedXRayOff());
    }

    // --- Part B: Real safety interlock during Switching MUST still trip FaultLocked ---
    {
        std::promise<void> hookEntered;
        auto hookEnteredFut = hookEntered.get_future();
        std::promise<void> releaseHook;
        auto releaseHookFut = releaseHook.get_future().share();
        bool hookReleased = false;

        auto switchFut = std::async(std::launch::async, [&]() {
            return dm.requestSwitchPair(PairId::P300_AREA, true, [&](const std::string &) {
                hookEntered.set_value();
                releaseHookFut.wait();
            });
        });

        auto cleanup = qScopeGuard([&]() {
            env.rt->safetyAdapter().setDoorClosedAndLocked(true);
            if (!hookReleased) {
                hookReleased = true;
                try { releaseHook.set_value(); } catch (...) {}
            }
            if (switchFut.valid()) {
                (void)switchFut.get();
            }
        });

        ASSERT_EQ(hookEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        ASSERT_EQ(dm.systemState(), SystemState::Switching);

        env.rt->safetyAdapter().setDoorClosedAndLocked(false);
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::milliseconds(1500)));

        const auto gate = dm.checkRuntimeSafetyGate();
        EXPECT_FALSE(gate.ok());
        EXPECT_EQ(gate.category, ErrorCategory::Interlock);

        hookReleased = true;
        releaseHook.set_value();
        const auto swRes = switchFut.get();
        EXPECT_FALSE(swRes.ok());
        EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);

        env.rt->safetyAdapter().setDoorClosedAndLocked(true);
        ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
        ASSERT_EQ(dm.systemState(), SystemState::Idle);
    }

    // --- Part C: Inactive source rogue emission during Switching while active source is STILL emitting ---
    {
        ASSERT_TRUE(dm.requestSwitchPair(PairId::P300_AREA, true).ok());
        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaStepCT;
        r.projectionCount = 20;
        r.settleTimeMs = 15;
        r.keepXRayOnBetweenSteps = true;
        ASSERT_TRUE(acq.startRun(r).ok());
        ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

        const auto beamDl = SteadyClock::now() + std::chrono::seconds(3);
        while (!env.rt->s300().snapshot().xrayActualOn.value_or(false) && SteadyClock::now() < beamDl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(env.rt->s300().snapshot().xrayActualOn.value_or(false));

        std::promise<void> hookEntered;
        auto hookEnteredFut = hookEntered.get_future();
        std::promise<void> releaseHook;
        auto releaseHookFut = releaseHook.get_future().share();
        bool hookReleased = false;

        auto switchFut = std::async(std::launch::async, [&]() {
            return dm.requestSwitchPair(PairId::P600_AREA, true, [&](const std::string &why) {
                hookEntered.set_value();
                releaseHookFut.wait();
                (void)acq.requestStopOrAbort(why);
                (void)acq.waitForCurrentRun(std::chrono::milliseconds(5000));
            });
        });

        auto cleanup = qScopeGuard([&]() {
            env.rt->s600().injectUnauthorizedEmissionForTest(false);
            if (!hookReleased) {
                hookReleased = true;
                try { releaseHook.set_value(); } catch (...) {}
            }
            if (switchFut.valid()) {
                (void)switchFut.get();
            }
        });

        ASSERT_EQ(hookEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        ASSERT_EQ(dm.systemState(), SystemState::Switching);
        ASSERT_TRUE(env.rt->s300().snapshot().xrayActualOn.value_or(false));

        // Inject rogue emission on the INACTIVE source (S600) while active S300 is still ON!
        // Watchdog must detect RogueEmissionGuard on S600 immediately (never shadowed by S300).
        env.rt->s600().injectUnauthorizedEmissionForTest(true);
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::milliseconds(1500)));

        const auto offDl = SteadyClock::now() + std::chrono::seconds(2);
        while (!(env.rt->s600().snapshot().confirmedXRayOff() &&
                 env.rt->s300().snapshot().confirmedXRayOff()) &&
               SteadyClock::now() < offDl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        EXPECT_TRUE(env.rt->s600().snapshot().confirmedXRayOff());
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

        hookReleased = true;
        releaseHook.set_value();
        const auto swRes = switchFut.get();
        EXPECT_FALSE(swRes.ok());
        EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    }
}

// ============================================================================
// PR #10 Round 10 P0 Regression:
// Pause the resuming worker AFTER verifyLeaseActive() pre-check succeeds and
// BEFORE S300XComSource::requestXRayOn() submits, complete lease revocation
// and pair switch independently while paused, then release the barrier.
// Atomic beam admission must reject the stale request with ZERO increment to
// xrayOnRequestCountForTest(), and stop/switch must never block on the caller.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR10_P0_RevocationAfterPrecheckBlocksBeamOnAndAllowsIndependentStop) {
    TestEnv env(5, 5);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.projectionCount = 6;
    r.settleTimeMs = 15;
    r.keepXRayOnBetweenSteps = true;
    ASSERT_TRUE(acq.startRun(r).ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

    ASSERT_TRUE(acq.requestPause().ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Paused, std::chrono::milliseconds(4000)));
    ASSERT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    const auto oldLeaseOpt = dm.activeLease();
    ASSERT_TRUE(oldLeaseOpt.has_value());
    const DeviceLease oldLease = *oldLeaseOpt;
    const auto xrayOnCountAtPause = env.rt->s300().xrayOnRequestCountForTest();

    std::promise<void> precheckPassed;
    auto precheckPassedFut = precheckPassed.get_future();
    std::promise<void> releaseBeamSubmit;
    auto releaseBeamSubmitFut = releaseBeamSubmit.get_future().share();
    std::atomic<bool> hookFired{false};
    bool released = false;

    auto cleanup = qScopeGuard([&]() {
        acq.setBeforeBeamOnSubmitHookForTest({});
        if (!released) {
            released = true;
            try { releaseBeamSubmit.set_value(); } catch (...) {}
        }
        (void)acq.waitForCurrentRun(std::chrono::milliseconds(5000));
    });

    acq.setBeforeBeamOnSubmitHookForTest([&]() {
        if (!hookFired.exchange(true)) {
            precheckPassed.set_value();
            releaseBeamSubmitFut.wait();
        }
    });

    // Resume succeeds BEFORE any switch begins; worker passes pre-check and pauses
    // deterministically right before S300XComSource::requestXRayOn(sreq).
    ASSERT_TRUE(acq.requestResume().ok());
    ASSERT_EQ(precheckPassedFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Revoke lease & complete pair switch INDEPENDENTLY while old worker is paused
    // right before requestXRayOn() (empty abort hook keeps abortRequested == false!).
    const auto swRes = dm.requestSwitchPair(PairId::P600_AREA, true, [](const std::string &) {});
    ASSERT_TRUE(swRes.ok()) << swRes.error.message;
    EXPECT_EQ(dm.activePair(), PairId::P600_AREA);
    EXPECT_EQ(dm.systemState(), SystemState::Idle);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    // Release old worker: abortRequested is still false, so it enters S300XComSource::requestXRayOn()
    // where DeviceManager's atomic admission boundary must reject it with ZERO submission.
    released = true;
    releaseBeamSubmit.set_value();

    const auto sum = acq.waitForCurrentRun(std::chrono::milliseconds(5000));
    EXPECT_EQ(sum.state, RunState::Aborted);
    EXPECT_EQ(env.rt->s300().xrayOnRequestCountForTest(), xrayOnCountAtPause);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_EQ(dm.activePair(), PairId::P600_AREA);
    EXPECT_EQ(dm.systemState(), SystemState::Idle);

    // Direct adapter call with the revoked S300 lease must also be rejected with zero count increment.
    CommandRequest staleS300Req{dm.nextCommandId(), "S300", "stale-direct", oldLease};
    const auto directS300Res = env.rt->s300().requestXRayOn(staleS300Req);
    EXPECT_FALSE(directS300Res.ok());
    EXPECT_EQ(directS300Res.error.category, ErrorCategory::LeaseConflict);
    EXPECT_EQ(env.rt->s300().xrayOnRequestCountForTest(), xrayOnCountAtPause);

    // Also verify S600 atomic admission rejects revoked lease after emergency stop without increment.
    DeviceLease s600Lease{};
    ASSERT_TRUE(dm.acquireLease("r10-s600-test", SystemState::Acquiring, true, false, false, &s600Lease).ok());
    const auto s600CountBefore = env.rt->s600().xrayOnRequestCountForTest();
    ASSERT_TRUE(dm.emergencyStopAll("r10-independent-estop").ok());
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);

    CommandRequest staleS600Req{dm.nextCommandId(), "S600", "stale-s600", s600Lease};
    const auto directS600Res = env.rt->s600().requestXRayOn(staleS600Req);
    EXPECT_FALSE(directS600Res.ok());
    EXPECT_EQ(directS600Res.error.category, ErrorCategory::Interlock);
    EXPECT_EQ(env.rt->s600().xrayOnRequestCountForTest(), s600CountBefore);
}

// ============================================================================
// PR #10 Round 10 P1 Regression:
// Concurrent pair-switch cancellation and emergencyStopAll() during run
// finalization must read abort flag/reason/error atomically under mutex,
// preserve FaultLocked, and record RunState::Failed with the real E-Stop reason
// instead of misclassifying as an ordinary switch abort.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR10_P1_ConcurrentSwitchAbortAndEmergencyStopPreservesFaultReasonAndLock) {
    TestEnv env(5, 5);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.projectionCount = 6;
    r.settleTimeMs = 15;
    r.keepXRayOnBetweenSteps = true;
    ASSERT_TRUE(acq.startRun(r).ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

    ASSERT_TRUE(acq.requestPause().ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Paused, std::chrono::milliseconds(4000)));

    std::promise<void> precheckPassed;
    auto precheckPassedFut = precheckPassed.get_future();
    std::promise<void> releaseBeamSubmit;
    auto releaseBeamSubmitFut = releaseBeamSubmit.get_future().share();
    std::promise<void> finalizeEntered;
    auto finalizeEnteredFut = finalizeEntered.get_future();
    std::promise<void> releaseFinalize;
    auto releaseFinalizeFut = releaseFinalize.get_future().share();
    std::atomic<bool> beamHookFired{false};
    std::atomic<bool> finHookFired{false};
    bool beamReleased = false;
    bool finReleased = false;

    auto cleanup = qScopeGuard([&]() {
        acq.setBeforeBeamOnSubmitHookForTest({});
        acq.setBeforeRunFinalizeHookForTest({});
        if (!beamReleased) {
            beamReleased = true;
            try { releaseBeamSubmit.set_value(); } catch (...) {}
        }
        if (!finReleased) {
            finReleased = true;
            try { releaseFinalize.set_value(); } catch (...) {}
        }
        (void)acq.waitForCurrentRun(std::chrono::milliseconds(5000));
    });

    acq.setBeforeBeamOnSubmitHookForTest([&]() {
        if (!beamHookFired.exchange(true)) {
            precheckPassed.set_value();
            releaseBeamSubmitFut.wait();
        }
    });
    acq.setBeforeRunFinalizeHookForTest([&]() {
        if (!finHookFired.exchange(true)) {
            finalizeEntered.set_value();
            releaseFinalizeFut.wait();
        }
    });

    ASSERT_TRUE(acq.requestResume().ok());
    ASSERT_EQ(precheckPassedFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Revoke lease via pair switch without setting abortRequested, so worker exits with
    // runErr = SwitchingCoordinator / LeaseConflict and pauses right before finalization.
    ASSERT_TRUE(dm.requestSwitchPair(PairId::P600_AREA, true, [](const std::string &) {}).ok());
    beamReleased = true;
    releaseBeamSubmit.set_value();

    ASSERT_EQ(finalizeEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Trigger real emergency stop concurrently while worker is finalizing switch cancellation!
    const std::string estopReason = "R10_CONCURRENT_ESTOP_FAULT_REASON";
    const auto estopRes = dm.emergencyStopAll(estopReason);
    ASSERT_TRUE(estopRes.ok()) << estopRes.error.message;
    ASSERT_EQ(dm.systemState(), SystemState::FaultLocked);

    finReleased = true;
    releaseFinalize.set_value();

    const auto sum = acq.waitForCurrentRun(std::chrono::milliseconds(5000));
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    EXPECT_EQ(sum.state, RunState::Failed);
    EXPECT_EQ(sum.terminationReason, estopReason);
    EXPECT_FALSE(sum.terminalError.ok());
    EXPECT_EQ(sum.terminalError.category, ErrorCategory::Interlock);
    EXPECT_EQ(sum.terminalError.message, estopReason);

    ASSERT_FALSE(acq.runHistory().empty());
    const auto hist = acq.runHistory().back();
    EXPECT_EQ(hist.state, RunState::Failed);
    EXPECT_EQ(hist.terminationReason, estopReason);
    EXPECT_EQ(hist.terminalError.category, ErrorCategory::Interlock);
    EXPECT_EQ(hist.terminalError.message, estopReason);
}

// ============================================================================
// PR #10 Round 11 P0 Regression:
// Ensure an already-admitted & queued S300 requestXRayOn() (sitting behind a
// busy STA command on the simulated backend barrier) is invalidated inside the
// queue synchronization boundary when emergencyStopAll() issues urgent OFF,
// so its future completes as Canceled, backend->requestXRayOn() is NEVER called,
// and after draining the queue S300 remains confirmed X-ray OFF.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR11_P0_EmergencyOffCancelsQueuedS300XRayOnBeforeBackendExecution) {
    TestEnv env(5, 5);
    auto &dm = env.rt->devices();
    auto &s300 = env.rt->s300();

    DeviceLease lease{};
    ASSERT_TRUE(dm.acquireLease("r11-queued-on", SystemState::Acquiring, true, false, false, &lease).ok());

    const auto enqueueCountBefore = s300.xrayOnRequestCountForTest();
    const auto backendExecBefore = s300.backendXRayOnExecutionCountForTest();

    std::promise<void> paramsEntered;
    auto paramsEnteredFut = paramsEntered.get_future();
    std::promise<void> releaseParams;
    auto releaseParamsFut = releaseParams.get_future().share();
    std::atomic<bool> hookFired{false};
    bool paramsReleased = false;

    s300.setSetParametersHookForTest([&]() {
        if (!hookFired.exchange(true)) {
            paramsEntered.set_value();
            releaseParamsFut.wait();
        }
    });

    CommandRequest cfgReq{dm.nextCommandId(), "S300", "r11-cfg", lease};
    auto cfgFut = std::async(std::launch::async, [&s300, cfgReq]() {
        return s300.configure(120.0, 100.0, cfgReq);
    });
    std::future<CommandResult> queuedOnFut;
    std::future<CommandResult> estopFut;

    auto cleanup = qScopeGuard([&]() {
        s300.setSetParametersHookForTest({});
        if (!paramsReleased) {
            paramsReleased = true;
            try { releaseParams.set_value(); } catch (...) {}
        }
        if (estopFut.valid()) (void)estopFut.get();
        if (queuedOnFut.valid()) (void)queuedOnFut.get();
        if (cfgFut.valid()) (void)cfgFut.get();
    });

    // STA worker is now deterministically occupied inside SimulatedBackend::setParameters().
    ASSERT_EQ(paramsEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Enqueue a leased requestXRayOn() while STA is busy -> passes admission and queues in
    // xrayworx::Source::commands, but has NOT executed on the backend yet.
    CommandRequest onReq{dm.nextCommandId(), "S300", "r11-on", lease};
    queuedOnFut = std::async(std::launch::async, [&s300, onReq]() {
        return s300.requestXRayOn(onReq);
    });
    const auto enqueueDl = SteadyClock::now() + std::chrono::seconds(3);
    while (s300.xrayOnRequestCountForTest() < enqueueCountBefore + 1 && SteadyClock::now() < enqueueDl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(s300.xrayOnRequestCountForTest(), enqueueCountBefore + 1);
    EXPECT_EQ(s300.backendXRayOnExecutionCountForTest(), backendExecBefore);

    // Trigger emergency stop (revokes lease, enters FaultLocked, submits urgent XRayOff).
    // Even BEFORE releasing setParameters(), urgent OFF cancels the queued ON future!
    estopFut = std::async(std::launch::async, [&]() {
        return dm.emergencyStopAll("R11_QUEUED_ON_ESTOP");
    });
    ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::seconds(2)));
    ASSERT_EQ(queuedOnFut.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    const auto queuedOnRes = queuedOnFut.get();
    EXPECT_FALSE(queuedOnRes.ok());
    EXPECT_EQ(queuedOnRes.error.category, ErrorCategory::Canceled);

    // Release setParameters() so urgent OFF runs and queue drains completely.
    s300.setSetParametersHookForTest({});
    paramsReleased = true;
    releaseParams.set_value();

    const auto cfgRes = cfgFut.get();
    EXPECT_TRUE(cfgRes.ok()) << cfgRes.error.message;
    const auto estopRes = estopFut.get();
    ASSERT_TRUE(estopRes.ok()) << estopRes.error.message;

    // Drain STA queue via query() and confirm stale ON NEVER ran on the backend!
    ASSERT_TRUE(s300.query().ok());
    EXPECT_EQ(s300.backendXRayOnExecutionCountForTest(), backendExecBefore);
    EXPECT_TRUE(s300.snapshot().confirmedXRayOff());
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
}

// ============================================================================
// PR #10 Round 12 Non-Blocking Test Improvement:
// Simulated S600Source regression covering BOTH:
//   (A) Urgent OFF arriving while requestXRayOn() is queued behind a busy worker task
//   (B) Urgent OFF arriving while requestXRayOn() is mid-settle on the worker thread
// Verifying each old ON settles exactly once as Canceled and S600 stays confirmed OFF.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR12_S600_UrgentOffCancelsQueuedAndInFlightXRayOnSingleSettlement) {
    TestEnv env(5, 5);
    auto &dm = env.rt->devices();
    auto &s600 = env.rt->s600();

    ASSERT_TRUE(dm.requestSwitchPair(PairId::P600_AREA, true).ok());
    ASSERT_TRUE(dm.runSourceMaintenance(SourceId::S600, SourceMaintenanceKind::StartUp).ok());

    // --- Part A: Queued ON behind busy configure() canceled by urgent OFF ---
    {
        DeviceLease lease{};
        ASSERT_TRUE(dm.acquireLease("r12-s600-queued", SystemState::Acquiring, true, false, false, &lease).ok());

        const auto enqueueBefore = s600.xrayOnRequestCountForTest();
        const auto execBefore = s600.backendXRayOnExecutionCountForTest();
        const auto settleBefore = s600.xrayOnSettlementCountForTest();

        std::promise<void> cfgEntered;
        auto cfgEnteredFut = cfgEntered.get_future();
        std::promise<void> releaseCfg;
        auto releaseCfgFut = releaseCfg.get_future().share();
        std::atomic<bool> cfgFired{false};
        bool cfgReleased = false;

        s600.setConfigureHookForTest([&]() {
            if (!cfgFired.exchange(true)) {
                cfgEntered.set_value();
                releaseCfgFut.wait();
            }
        });

        CommandRequest cfgReq{dm.nextCommandId(), "S600", "r12-cfg", lease};
        auto cfgFut = std::async(std::launch::async, [&s600, cfgReq]() {
            return s600.configure(320.0, 800.0, cfgReq);
        });
        std::future<CommandResult> queuedOnFut;
        std::future<CommandResult> estopFut;

        auto cleanup = qScopeGuard([&]() {
            s600.setConfigureHookForTest({});
            if (!cfgReleased) {
                cfgReleased = true;
                try { releaseCfg.set_value(); } catch (...) {}
            }
            if (estopFut.valid()) (void)estopFut.get();
            if (queuedOnFut.valid()) (void)queuedOnFut.get();
            if (cfgFut.valid()) (void)cfgFut.get();
        });

        ASSERT_EQ(cfgEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

        CommandRequest onReq{dm.nextCommandId(), "S600", "r12-on-queued", lease};
        queuedOnFut = std::async(std::launch::async, [&s600, onReq]() {
            return s600.requestXRayOn(onReq);
        });
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (s600.xrayOnRequestCountForTest() < enqueueBefore + 1 && SteadyClock::now() < dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_EQ(s600.xrayOnRequestCountForTest(), enqueueBefore + 1);
        EXPECT_EQ(s600.backendXRayOnExecutionCountForTest(), execBefore);

        estopFut = std::async(std::launch::async, [&]() {
            return dm.emergencyStopAll("R12_S600_QUEUED_ESTOP");
        });
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::seconds(2)));

        const auto onWaitBeforeRelease = queuedOnFut.wait_for(std::chrono::seconds(2));
        EXPECT_EQ(onWaitBeforeRelease, std::future_status::ready);

        // Unconditionally release barrier before joining all futures.
        s600.setConfigureHookForTest({});
        cfgReleased = true;
        releaseCfg.set_value();

        ASSERT_EQ(cfgFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_TRUE(cfgFut.get().ok());
        ASSERT_EQ(estopFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        ASSERT_TRUE(estopFut.get().ok());
        ASSERT_EQ(onWaitBeforeRelease, std::future_status::ready);
        const auto queuedOnRes = queuedOnFut.get();
        EXPECT_FALSE(queuedOnRes.ok());
        EXPECT_EQ(queuedOnRes.error.category, ErrorCategory::Canceled);

        // Drain S600 worker queue via a benign configure call and verify single settlement + OFF.
        CommandRequest drainReq{dm.nextCommandId(), "S600", "r12-drain", lease};
        EXPECT_TRUE(s600.configure(320.0, 800.0, drainReq).ok());
        EXPECT_EQ(s600.backendXRayOnExecutionCountForTest(), execBefore);
        EXPECT_EQ(s600.xrayOnSettlementCountForTest(), settleBefore + 1);
        EXPECT_TRUE(s600.snapshot().confirmedXRayOff());
    }

    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
    ASSERT_EQ(dm.systemState(), SystemState::Idle);

    // --- Part B: In-flight ON during simulated settle wait canceled by urgent OFF ---
    {
        DeviceLease lease{};
        ASSERT_TRUE(dm.acquireLease("r12-s600-inflight", SystemState::Acquiring, true, false, false, &lease).ok());

        const auto execBefore = s600.backendXRayOnExecutionCountForTest();
        const auto settleBefore = s600.xrayOnSettlementCountForTest();

        std::promise<void> settleEntered;
        auto settleEnteredFut = settleEntered.get_future();
        std::promise<void> releaseSettle;
        auto releaseSettleFut = releaseSettle.get_future().share();
        std::atomic<bool> settleFired{false};
        bool settleReleased = false;

        s600.setXRayOnSettleHookForTest([&]() {
            if (!settleFired.exchange(true)) {
                settleEntered.set_value();
                releaseSettleFut.wait();
            }
        });

        CommandRequest onReq{dm.nextCommandId(), "S600", "r12-on-inflight", lease};
        auto inFlightOnFut = std::async(std::launch::async, [&s600, onReq]() {
            return s600.requestXRayOn(onReq);
        });
        std::future<CommandResult> estopFut;

        auto cleanup = qScopeGuard([&]() {
            s600.setXRayOnSettleHookForTest({});
            if (!settleReleased) {
                settleReleased = true;
                try { releaseSettle.set_value(); } catch (...) {}
            }
            if (estopFut.valid()) (void)estopFut.get();
            if (inFlightOnFut.valid()) (void)inFlightOnFut.get();
        });

        ASSERT_EQ(settleEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_EQ(s600.backendXRayOnExecutionCountForTest(), execBefore + 1);
        const auto offGenBefore = s600.offGenerationForTest();

        estopFut = std::async(std::launch::async, [&]() {
            return dm.emergencyStopAll("R12_S600_INFLIGHT_ESTOP");
        });
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::seconds(2)));
        const auto offGenDl = SteadyClock::now() + std::chrono::seconds(2);
        while (s600.offGenerationForTest() <= offGenBefore && SteadyClock::now() < offGenDl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_GT(s600.offGenerationForTest(), offGenBefore);

        // Release settle barrier: in-flight ON must see incremented offGeneration, cancel cleanly
        // without reporting xrayActualOn=true, settle once, and urgent OFF confirms OFF.
        s600.setXRayOnSettleHookForTest({});
        settleReleased = true;
        releaseSettle.set_value();

        ASSERT_EQ(inFlightOnFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        const auto inFlightRes = inFlightOnFut.get();
        EXPECT_FALSE(inFlightRes.ok());
        EXPECT_EQ(inFlightRes.error.category, ErrorCategory::Canceled);

        ASSERT_EQ(estopFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        ASSERT_TRUE(estopFut.get().ok());

        EXPECT_EQ(s600.xrayOnSettlementCountForTest(), settleBefore + 1);
        EXPECT_TRUE(s600.snapshot().confirmedXRayOff());
        EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    }
}

// ============================================================================
// PR #10 Round 13 P2 Regression:
// (A) S600 disconnect() cancels queued ON commands while preserving FIFO order
//     after an earlier queued connect(), so connect()->disconnect() behind a
//     busy configure() barrier ALWAYS ends Disconnected (and urgent OFF still
//     preempts queued work at the front of the queue).
// (B) Delayed async task capturing CommandRequest by value survives early scope
//     exit cleanly when waited on by qScopeGuard.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR13_P2_S600DisconnectOrderAndDelayedAsyncScopeSafety) {
    TestEnv env(5, 5);
    auto &dm = env.rt->devices();
    auto &s600 = env.rt->s600();

    ASSERT_TRUE(dm.requestSwitchPair(PairId::P600_AREA, true).ok());
    ASSERT_TRUE(dm.runSourceMaintenance(SourceId::S600, SourceMaintenanceKind::StartUp).ok());

    auto waitUntilEnqueued = [&](std::uint64_t targetSeq) -> bool {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (s600.queueEnqueueSeqForTest() < targetSeq && SteadyClock::now() < dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return s600.queueEnqueueSeqForTest() >= targetSeq;
    };

    // --- Part A: connect() -> requestXRayOn() -> disconnect() behind busy configure() ---
    {
        DeviceLease lease{};
        ASSERT_TRUE(dm.acquireLease("r13-s600-disc", SystemState::Acquiring, true, false, false, &lease).ok());

        const auto execBefore = s600.backendXRayOnExecutionCountForTest();

        std::promise<void> cfgEntered;
        auto cfgEnteredFut = cfgEntered.get_future();
        std::promise<void> releaseCfg;
        auto releaseCfgFut = releaseCfg.get_future().share();
        std::atomic<bool> cfgFired{false};
        bool cfgReleased = false;

        s600.setConfigureHookForTest([&]() {
            if (!cfgFired.exchange(true)) {
                cfgEntered.set_value();
                releaseCfgFut.wait();
            }
        });

        CommandRequest cfgReq{dm.nextCommandId(), "S600", "r13-cfg", lease};
        auto cfgFut = std::async(std::launch::async, [&s600, cfgReq]() {
            return s600.configure(320.0, 800.0, cfgReq);
        });
        std::future<CommandResult> connFut;
        std::future<CommandResult> queuedOnFut;
        std::future<CommandResult> discFut;

        auto cleanup = qScopeGuard([&]() {
            s600.setConfigureHookForTest({});
            if (!cfgReleased) {
                cfgReleased = true;
                try { releaseCfg.set_value(); } catch (...) {}
            }
            if (discFut.valid()) (void)discFut.get();
            if (queuedOnFut.valid()) (void)queuedOnFut.get();
            if (connFut.valid()) (void)connFut.get();
            if (cfgFut.valid()) (void)cfgFut.get();
        });

        ASSERT_EQ(cfgEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

        // Enqueue connect() first (with artificial thread-start delay) and confirm via
        // queue-locked enqueueSeq that connect() is in the queue before submitting ON.
        const auto seqBeforeConn = s600.queueEnqueueSeqForTest();
        connFut = std::async(std::launch::async, [&s600]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            return s600.connect();
        });
        ASSERT_TRUE(waitUntilEnqueued(seqBeforeConn + 1));

        // Enqueue requestXRayOn() (also with artificial start delay) and confirm via
        // queue-locked enqueueSeq before issuing disconnect().
        const auto seqBeforeOn = s600.queueEnqueueSeqForTest();
        CommandRequest onReq{dm.nextCommandId(), "S600", "r13-on", lease};
        queuedOnFut = std::async(std::launch::async, [&s600, onReq]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            return s600.requestXRayOn(onReq);
        });
        ASSERT_TRUE(waitUntilEnqueued(seqBeforeOn + 1));

        const auto seqBeforeDisc = s600.queueEnqueueSeqForTest();
        discFut = std::async(std::launch::async, [&s600]() {
            return s600.disconnect();
        });
        ASSERT_TRUE(waitUntilEnqueued(seqBeforeDisc + 1));

        // disconnect() must cancel the queued requestXRayOn() immediately before barrier release!
        const auto onWait = queuedOnFut.wait_for(std::chrono::seconds(2));
        EXPECT_EQ(onWait, std::future_status::ready);

        s600.setConfigureHookForTest({});
        cfgReleased = true;
        releaseCfg.set_value();

        ASSERT_EQ(cfgFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_TRUE(cfgFut.get().ok());
        ASSERT_EQ(connFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_TRUE(connFut.get().ok());
        ASSERT_EQ(discFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_TRUE(discFut.get().ok());
        ASSERT_EQ(onWait, std::future_status::ready);
        const auto onRes = queuedOnFut.get();
        EXPECT_FALSE(onRes.ok());
        EXPECT_EQ(onRes.error.category, ErrorCategory::Canceled);

        // Final state after draining queue MUST be Disconnected (not stale Connected)!
        EXPECT_EQ(s600.snapshot().connection, ConnectionState::Disconnected);
        EXPECT_EQ(s600.backendXRayOnExecutionCountForTest(), execBefore);
        // A disconnected active source must trip the watchdog. Do not race its
        // 25 ms poll by reconnecting and attempting maintenance immediately.
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked));
        dm.releaseLease(lease.leaseId, SystemState::Idle);
        EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    }

    // Reconnecting alone cannot clear the interlock. Recover through the normal gate.
    ASSERT_TRUE(s600.connect().ok());
    ASSERT_EQ(dm.systemState(), SystemState::FaultLocked);
    const auto recovered = dm.resetDeviceFaultsAndRecover();
    ASSERT_TRUE(recovered.ok()) << recovered.error.message;
    ASSERT_EQ(dm.systemState(), SystemState::Idle);
    ASSERT_TRUE(dm.runSourceMaintenance(SourceId::S600, SourceMaintenanceKind::StartUp).ok());
    {
        DeviceLease lease{};
        ASSERT_TRUE(dm.acquireLease("r13-s600-urgent-off", SystemState::Acquiring, true, false, false, &lease).ok());

        std::promise<void> firstCfgEntered;
        auto firstCfgEnteredFut = firstCfgEntered.get_future();
        std::promise<void> releaseFirstCfg;
        auto releaseFirstCfgFut = releaseFirstCfg.get_future().share();
        std::promise<void> secondCfgEntered;
        auto secondCfgEnteredFut = secondCfgEntered.get_future();
        std::promise<void> releaseSecondCfg;
        auto releaseSecondCfgFut = releaseSecondCfg.get_future().share();
        std::atomic<int> cfgCallIdx{0};
        bool firstReleased = false;
        bool secondReleased = false;

        s600.setConfigureHookForTest([&]() {
            const int idx = cfgCallIdx.fetch_add(1);
            if (idx == 0) {
                firstCfgEntered.set_value();
                releaseFirstCfgFut.wait();
            } else if (idx == 1) {
                secondCfgEntered.set_value();
                releaseSecondCfgFut.wait();
            }
        });

        CommandRequest cfgReq1{dm.nextCommandId(), "S600", "r13-c1", lease};
        auto cfgFut1 = std::async(std::launch::async, [&s600, cfgReq1]() {
            return s600.configure(320.0, 800.0, cfgReq1);
        });
        std::future<CommandResult> cfgFut2;
        std::future<CommandResult> offFut;

        auto cleanup = qScopeGuard([&]() {
            s600.setConfigureHookForTest({});
            if (!firstReleased) {
                firstReleased = true;
                try { releaseFirstCfg.set_value(); } catch (...) {}
            }
            if (!secondReleased) {
                secondReleased = true;
                try { releaseSecondCfg.set_value(); } catch (...) {}
            }
            if (offFut.valid()) (void)offFut.get();
            if (cfgFut2.valid()) (void)cfgFut2.get();
            if (cfgFut1.valid()) (void)cfgFut1.get();
        });

        ASSERT_EQ(firstCfgEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

        // Enqueue second configure (with artificial start delay) and confirm via queue-locked
        // enqueueSeq that it is already queued BEFORE submitting urgent requestXRayOff().
        const auto seqBeforeCfg2 = s600.queueEnqueueSeqForTest();
        CommandRequest cfgReq2{dm.nextCommandId(), "S600", "r13-c2", lease};
        cfgFut2 = std::async(std::launch::async, [&s600, cfgReq2]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            return s600.configure(310.0, 750.0, cfgReq2);
        });
        ASSERT_TRUE(waitUntilEnqueued(seqBeforeCfg2 + 1));

        const auto seqBeforeOff = s600.queueEnqueueSeqForTest();
        const auto offGenBefore = s600.offGenerationForTest();
        offFut = std::async(std::launch::async, [&s600, id = dm.nextCommandId()]() {
            return s600.requestXRayOff(id);
        });
        ASSERT_TRUE(waitUntilEnqueued(seqBeforeOff + 1));
        ASSERT_GT(s600.offGenerationForTest(), offGenBefore);

        // Release first configure: urgent OFF MUST complete BEFORE second configure even finishes!
        firstReleased = true;
        releaseFirstCfg.set_value();
        ASSERT_EQ(offFut.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        EXPECT_TRUE(offFut.get().ok());
        EXPECT_EQ(secondCfgEnteredFut.wait_for(std::chrono::seconds(2)), std::future_status::ready);

        s600.setConfigureHookForTest({});
        secondReleased = true;
        releaseSecondCfg.set_value();
        ASSERT_EQ(cfgFut1.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        EXPECT_TRUE(cfgFut1.get().ok());
        ASSERT_EQ(cfgFut2.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        EXPECT_TRUE(cfgFut2.get().ok());
        dm.releaseLease(lease.leaseId, SystemState::Idle);
    }

    // --- Part B: Delayed async task capturing CommandRequest by value survives early scope exit ---
    {
        std::atomic<bool> delayedTaskCompleted{false};
        {
            std::future<CommandResult> delayedFut;
            auto cleanup = qScopeGuard([&]() {
                if (delayedFut.valid()) {
                    const auto r = delayedFut.get();
                    EXPECT_FALSE(r.ok());
                }
            });
            // Declare onReq AFTER cleanup, just like the early-exit timeout scenario:
            // capturing onReq by value guarantees safe lifetime even when scope exits before start.
            CommandRequest onReq{dm.nextCommandId(), "S600", "r13-delayed-on", DeviceLease{}};
            delayedFut = std::async(std::launch::async, [&s600, onReq, &delayedTaskCompleted]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                auto r = s600.requestXRayOn(onReq);
                delayedTaskCompleted.store(true, std::memory_order_release);
                return r;
            });
            // Early exit from inner scope BEFORE delayed task finishes; onReq is destroyed before
            // cleanup runs delayedFut.get(), proving value-capture avoids dangling references.
        }
        EXPECT_TRUE(delayedTaskCompleted.load(std::memory_order_acquire));
    }
}

} // namespace

int main(int argc, char **argv) {
    // Shutdown tests create real document viewports. Use the same pre-Qt
    // configuration as CTStudio, including explicit software rendering.
    QGuiApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    ct::ui::ViewportRenderSettings::configureApplicationOpenGL(argc, argv);
    QApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    const QString logDir = QDir::tempPath() +
        QStringLiteral("/ctstudio-acq-tests/%1/logs")
            .arg(QCoreApplication::applicationPid());
    QDir().mkpath(logDir);
    ct::logging::initialize(std::filesystem::path(logDir.toStdWString()),
                            "ctstudio-acq-test", false);
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    ct::logging::shutdown();
    return result;
}
