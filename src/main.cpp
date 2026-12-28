#include "acquisition/ImageSaveService.h"
#include "acquisition/CaptureOutput.h"
#include "acquisition/ContinuousReplay.h"
#include <QProgressDialog>
#include <QPushButton>
#include "AppSettings.h"
#include "CtModules.h"
#include "modules/AppShutdownCoordinator.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "i18n/TranslatorLoader.h"
#include "modules/ModuleHelpers.h"
#include "ui/layouts/WorkspaceLayout.h"
#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"
#include "modules/StationReceiver.h"
#include "modules/WorkstationModule.h"
#include "ui/viewport/IImageViewportRenderer.h"
#include "ui/windows/ImageWindow.h"
#include "ui/windows/SplashScreen.h"
#include "acquisition/AcquisitionRuntime.h"
#include "diagnostics/CrashHandler.h"
#include "diagnostics/StandardDiagnosticProviders.h"
#include "security/OfflineAuthRecovery.h"
#include "imaging/ImageProcessingRuntime.h"
#include "plugins/PluginManager.h"
#include <DockManager.h>
#include <workbench/CommandRegistry.h>
#include <workbench/Services.h>
#include <workbench/WorkbenchShell.h>
#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QTemporaryDir>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <thread>
namespace {
void routeQtMessages(QtMsgType type, const QMessageLogContext &,
                     const QString &message) {
    using Level = ct::logging::Level;
    const auto text = message.toStdString();
    switch (type) {
    case QtDebugMsg: ct::logging::log(Level::Debug, "qt", text); break;
    case QtInfoMsg: ct::logging::log(Level::Info, "qt", text); break;
    case QtWarningMsg: ct::logging::log(Level::Warn, "qt", text); break;
    case QtCriticalMsg: ct::logging::log(Level::Error, "qt", text); break;
    case QtFatalMsg: ct::logging::log(Level::Critical, "qt", text); std::abort();
    }
}
bool drainSaveQueue(QWidget *window, ct::acq::AcquisitionRuntime &runtime, bool &discard) {
    auto &queue = ct::acq::ImageSaveService::instance();
    while (runtime.acquisition().isRunningOrPaused() || queue.stats().tasks) {
        auto s = queue.stats();
        if (s.tasks) {
            QMessageBox choice(QMessageBox::Warning, "保存队列",
                               QString("仍有 %1 个任务待提交，%2 张图像待保存。缓存占用 %3 GiB。%4")
                                   .arg(s.tasks)
                                   .arg(s.pending)
                                   .arg(s.used / 1073741824., 0, 'f', 2)
                                   .arg(s.failures ? "\n部分任务写入失败，可取消退出后更换保存目录。" : ""),
                               QMessageBox::NoButton, window);
            auto *wait =
                choice.addButton(s.failures ? "重试并等待" : "等待保存并退出", QMessageBox::AcceptRole);
            auto *drop = choice.addButton("放弃未保存数据", QMessageBox::DestructiveRole);
            choice.addButton("取消退出", QMessageBox::RejectRole);
            choice.setDefaultButton(wait);
            choice.exec();
            if (choice.clickedButton() == drop) {
                discard = QMessageBox::warning(
                              window, "确认放弃", "未写入磁盘的图像将永久丢失。仍要放弃并退出吗？",
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
                return discard;
            }
            if (choice.clickedButton() != wait)
                return false;
            if (s.failures)
                queue.retry({});
        }
        QProgressDialog progress("正在停止采集并等待保存…", "取消退出", 0, 0, window);
        progress.setWindowModality(Qt::ApplicationModal);
        QTimer poll;
        QObject::connect(&poll, &QTimer::timeout, &progress, [&] {
            auto state = queue.stats();
            if (state.failures || (!state.tasks && !runtime.acquisition().isRunningOrPaused()))
                progress.accept();
            else
                progress.setLabelText(QString("等待采集结束和写盘    待保存 %1 张").arg(state.pending));
        });
        poll.start(200);
        if (progress.exec() != QDialog::Accepted)
            return false;
    }
    return true;
}
} // namespace

int main(int argc, char *argv[]) {
    QGuiApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    workbench::WorkbenchShell::prepareHighDpi();
    ct::ui::ViewportRenderSettings::configureApplicationOpenGL(argc, argv);
    QApplication application(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("CTStudio"));
    QApplication::setApplicationName(QStringLiteral("CTStudio"));
    QApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("CTStudio 工业射线与CT图像采集工作站"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption langOption(QStringLiteral("lang"),
        QStringLiteral("Interface locale (zh_CN or en_US)."), QStringLiteral("locale"));
    QCommandLineOption snapshotOption(QStringLiteral("ui-snapshot"),
        QStringLiteral("Run UI acceptance snapshots and save PNGs."), QStringLiteral("dir"));
    QCommandLineOption noRestoreOption(QStringLiteral("no-restore"),
        QStringLiteral("Do not restore workspace layout on this startup."));
    QCommandLineOption softwareRenderOption(QStringLiteral("software-render"),
        QStringLiteral("Force CPU software rendering fallback mode."));
    QCommandLineOption hwConfigOption(QStringLiteral("hardware-config"),
        QStringLiteral("Hardware deployment config JSON path."),
        QStringLiteral("file"));
    QCommandLineOption realHwOption(QStringLiteral("real-hardware"),
        QStringLiteral("Enable real hardware mode globally (disable simulation fallback)."));
    QCommandLineOption s300RealOption(QStringLiteral("s300-real"),
        QStringLiteral("Use real X-COM backend for S300 (X-RAY WorX)."));
    QCommandLineOption s300IpOption(QStringLiteral("s300-ip"),
        QStringLiteral("Override S300 PLC IP address."), QStringLiteral("ip"));
    QCommandLineOption s300ProgIdOption(QStringLiteral("s300-progid"),
        QStringLiteral("Override S300 COM ProgID."), QStringLiteral("progid"));
    QCommandLineOption varexRealOption(QStringLiteral("varex-real"),
        QStringLiteral("Use real VCP backend for 4343HE detector."));
    QCommandLineOption varexSdkDirOption(QStringLiteral("varex-sdk-dir"),
        QStringLiteral("Override 4343HE VCP SDK directory."), QStringLiteral("dir"));
    QCommandLineOption varexConfigDirOption(QStringLiteral("varex-config-dir"),
        QStringLiteral("Override 4343HE read-only config directory."), QStringLiteral("dir"));
    QCommandLineOption varexWorkDirOption(QStringLiteral("varex-work-dir"),
        QStringLiteral("Override 4343HE working copy config directory."), QStringLiteral("dir"));
    QCommandLineOption recoverAuthStoreOption(QStringLiteral("recover-auth-store"),
        QStringLiteral("Offline maintenance recovery for a confirmed corrupted users.json file."),
        QStringLiteral("path"));
    QCommandLineOption recoveryReasonOption(QStringLiteral("recovery-reason"),
        QStringLiteral("Audit reason recorded during offline credential store recovery."),
        QStringLiteral("reason"));
    parser.addOption(langOption);
    parser.addOption(snapshotOption);
    parser.addOption(noRestoreOption);
    parser.addOption(softwareRenderOption);
    parser.addOption(hwConfigOption);
    parser.addOption(realHwOption);
    parser.addOption(s300RealOption);
    parser.addOption(s300IpOption);
    parser.addOption(s300ProgIdOption);
    parser.addOption(varexRealOption);
    parser.addOption(varexSdkDirOption);
    parser.addOption(varexConfigDirOption);
    parser.addOption(varexWorkDirOption);
    parser.addOption(recoverAuthStoreOption);
    parser.addOption(recoveryReasonOption);
    parser.addPositionalArgument(QStringLiteral("images"),
        QStringLiteral("Image files to open on startup."), QStringLiteral("[images...]"));
    parser.addOption({QStringLiteral("ct-cache"),QStringLiteral("Retain committed local step CT chunks for transfer.")});
    parser.addOption({QStringLiteral("ct-receive"),QStringLiteral("Receive CT runs without starting device services."),QStringLiteral("config")});
    parser.addOption({"station-view","Start offline reconstruction or simulated acquisition for this session.","mode"});
    parser.addOption({QStringLiteral("station-preview"),QStringLiteral("Capture the isolated workstation with --ui-snapshot.")});
    parser.addOption({QStringLiteral("ct-replay"),QStringLiteral("Check free-running CT feedback and frame timing offline."),QStringLiteral("input")});
    parser.process(application);
    const auto view=parser.value("station-view");
    const bool acquisitionView=view=="acquisition";
    const bool reconstructionView=view=="reconstruction";
    if (parser.isSet("station-view") && ((!acquisitionView && !reconstructionView &&
        !(view=="single" && parser.isSet(snapshotOption))) || parser.isSet("station-preview") ||
        parser.isSet("ct-receive") || parser.isSet("ct-replay") || parser.isSet(recoverAuthStoreOption) ||
        parser.isSet(hwConfigOption) || parser.isSet(realHwOption) || parser.isSet(s300RealOption) ||
        parser.isSet(varexRealOption))) return 2;
    if (parser.isSet("ct-replay")) return ct::acq::runContinuousReplay(parser.value("ct-replay"));
    if (parser.isSet("station-preview") && !parser.isSet(snapshotOption)) return 2;
    if (parser.isSet(QStringLiteral("ct-receive")))
        return ct::station::runStandalone(parser.value(QStringLiteral("ct-receive")));
    if (parser.isSet(recoverAuthStoreOption)) {
        const std::filesystem::path storePath(
            parser.value(recoverAuthStoreOption).toStdWString());
        const std::string reason = parser.value(recoveryReasonOption).toStdString();
        std::string recErr;
        if (!ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
                storePath, reason, &recErr)) {
            std::fprintf(stderr, "Offline auth recovery rejected: %s\n", recErr.c_str());
            std::fflush(stderr);
            return 2;
        }
        std::fprintf(stdout, "Recovered corrupted auth store with backup and audit log.\n");
        std::fflush(stdout);
        return 0;
    }
    const QString requestedLang = parser.isSet(langOption)
                                      ? parser.value(langOption)
                                      : ct::AppSettings::instance().language();
    ct::i18n::installTranslators(application, requestedLang);
    if (parser.isSet(softwareRenderOption)) {
        ct::ui::ViewportRenderSettings::setForceSoftwareRender(true);
    }

    const bool takingSnapshot = parser.isSet(snapshotOption);
    // P1-20: Keep event loop alive when minimizing to tray or closing floating windows;
    // exit is exclusively coordinated by closeHandler + safe shutdown sequence!
    if (!takingSnapshot) {
        application.setQuitOnLastWindowClosed(false);
    }

    // Apply theme BEFORE creating SplashScreen so SplashScreen matches the user's
    // active VS 2026 theme from frame 0 and is never repolished/paused mid-startup.
    ads::CDockManager::setConfigFlag(ads::CDockManager::DisableStylesheet, true);
    application.setWindowIcon(QIcon(QStringLiteral(":/ct/ctstudio.ico")));
    ct::theme::apply(application);

    std::unique_ptr<ct::SplashScreen> splash;
    if (!takingSnapshot) {
        splash = std::make_unique<ct::SplashScreen>(
            QApplication::applicationVersion());
        splash->show();
        splash->setProgress(12, QCoreApplication::translate("CtStudio", "Initializing logging and settings..."));
    }
    const auto advanceSplash = [&splash](int percent, const QString &stage) {
        if (splash) splash->setProgress(percent, stage);
    };

    QString dataDirectory = QStandardPaths::writableLocation(
        QStandardPaths::AppLocalDataLocation);
    if (dataDirectory.isEmpty())
        dataDirectory = QStandardPaths::writableLocation(
            QStandardPaths::HomeLocation) + QStringLiteral("/.ctstudio");
    const auto logDirectory = std::filesystem::path(dataDirectory.toStdWString()) /
                              std::filesystem::path(L"logs");
    ct::logging::pruneOldFiles(logDirectory, "CTStudio",
                               ct::AppSettings::instance().logRetentionDays());
    ct::logging::initialize(logDirectory, "CTStudio", true);
    ct::diag::installCrashHandler({
        std::filesystem::path(dataDirectory.toStdWString()) / std::filesystem::path(L"crashes"),
        QApplication::applicationVersion(),
        10
    });
    qInstallMessageHandler(routeQtMessages);
    auto loggingCleanup = qScopeGuard([]() {
        qInstallMessageHandler(nullptr);
        ct::logging::shutdown();
    });

    if (parser.isSet("station-preview"))
        return ct::station::snapshotWorkstation(application,parser.value(snapshotOption));
    application.setProperty("stationSimulation",acquisitionView);
    application.setProperty("offlineStationView",reconstructionView);
    ct::WorkstationSettings deployment;
    const auto stationFile=dataDirectory+QStringLiteral("/workstation.json");
    if (reconstructionView) deployment.mode=ct::WorkstationMode::Reconstruction;
    else if (acquisitionView) deployment.mode=ct::WorkstationMode::Acquisition;
    else if (!takingSnapshot && !ct::station::loadDeployment(stationFile,deployment)) {
        splash->close();
        QMessageBox::critical(nullptr,ct::i18n::tr("Workstation settings"),
            ct::i18n::tr("Invalid workstation file. Restore the original file before continuing."));
        return 2;
    }
    if (deployment.mode==ct::WorkstationMode::Reconstruction) {
        if (takingSnapshot) return ct::station::snapshotWorkstation(application,parser.value(snapshotOption),false);
        splash->finish(nullptr,false);
        splash.reset();
        return ct::station::reconstructionDesktop(application,dataDirectory,deployment,
            parser.positionalArguments(),reconstructionView || parser.isSet(noRestoreOption));
    }
    application.setProperty("retainStationCache",deployment.retainsCache());
    advanceSplash(28, QCoreApplication::translate("CtStudio", "Initializing dual-source/dual-detector & safety interlock services..."));
    ct::acq::RuntimeOptions runtimeOptions;
    std::optional<QTemporaryDir> simulation;
    if (acquisitionView) {
        simulation.emplace();
        if (!simulation->isValid()) return 2;
        runtimeOptions.projectRoot=simulation->filePath("projects/default").toStdWString();
    } else if (takingSnapshot) {
        const auto snapProj =
            std::filesystem::path(parser.value(snapshotOption).toStdWString()) /
            std::filesystem::path(L"_snapshot_project");
        std::error_code ec;
        std::filesystem::remove_all(snapProj, ec);
        runtimeOptions.projectRoot = snapProj;
    } else {
        runtimeOptions.projectRoot =
            std::filesystem::path(dataDirectory.toStdWString()) /
            std::filesystem::path(L"projects") /
            std::filesystem::path(L"default");
        std::filesystem::path hwCfgPath;
        bool explicitHwCfg = false;
        if (parser.isSet(hwConfigOption)) {
            hwCfgPath = std::filesystem::path(parser.value(hwConfigOption).toStdWString());
            explicitHwCfg = true;
        } else {
            const auto candidate = runtimeOptions.projectRoot / L"hardware.json";
            if (std::filesystem::exists(candidate)) {
                hwCfgPath = candidate;
            }
        }
        if (!hwCfgPath.empty()) {
            runtimeOptions.hardwareConfigPath = hwCfgPath;
            const auto cfgRes = ct::acq::loadHardwareConfigFile(hwCfgPath, runtimeOptions);
            if (!cfgRes.ok()) {
                if (splash) splash->close();
                QMessageBox::critical(
                    nullptr, QCoreApplication::translate("CtStudio", "Invalid Hardware Deployment Config"),
                    QCoreApplication::translate("CtStudio", "Unable to load hardware deployment config %1:\n%2")
                        .arg(QString::fromStdWString(hwCfgPath.wstring()),
                             QString::fromUtf8(cfgRes.error.message.c_str())));
                return explicitHwCfg ? 2 : 2;
            }
        }
        if (parser.isSet(realHwOption)) runtimeOptions.useRealHardware = true;
        if (parser.isSet(s300RealOption)) runtimeOptions.s300UseRealCom = true;
        if (parser.isSet(s300IpOption))
            runtimeOptions.s300Options.plcIpAddress = parser.value(s300IpOption).toStdString();
        if (parser.isSet(s300ProgIdOption))
            runtimeOptions.s300Options.comProgId = parser.value(s300ProgIdOption).toStdString();
        if (parser.isSet(varexRealOption)) runtimeOptions.d4343UseRealHardware = true;
        if (parser.isSet(varexSdkDirOption))
            runtimeOptions.d4343Options.sdkDirectory =
                std::filesystem::path(parser.value(varexSdkDirOption).toStdWString());
        if (parser.isSet(varexConfigDirOption))
            runtimeOptions.d4343Options.configDirectory =
                std::filesystem::path(parser.value(varexConfigDirOption).toStdWString());
        if (parser.isSet(varexWorkDirOption))
            runtimeOptions.d4343Options.workDirectory =
                std::filesystem::path(parser.value(varexWorkDirOption).toStdWString());
    }
    ct::acq::AcquisitionRuntime runtime(runtimeOptions);
    const auto imageBase = simulation ? simulation->path() : takingSnapshot ? parser.value(snapshotOption) :
        qEnvironmentVariable("ProgramData", QStringLiteral("C:/ProgramData"));
    runtime.d4343().setImageFolder(QDir(imageBase).filePath("CTStudio/DetectorImages").toStdWString());
    runtime.alarms().setLogSink([](ct::acq::AlarmSeverity sev,
                                   const std::string &category,
                                   const std::string &message) {
        using L = ct::logging::Level;
        L lvl = L::Info;
        switch (sev) {
        case ct::acq::AlarmSeverity::Info: lvl = L::Info; break;
        case ct::acq::AlarmSeverity::Warning: lvl = L::Warn; break;
        case ct::acq::AlarmSeverity::Error: lvl = L::Error; break;
        case ct::acq::AlarmSeverity::Critical: lvl = L::Critical; break;
        }
        ct::logging::log(lvl, category, message);
    });
    if (!takingSnapshot || !view.isEmpty()) {
        runtime.auth().requireEngineeringAccounts();
        const int startupRoleIdx = ct::AppSettings::instance().defaultStartupRole();
        if (startupRoleIdx > 0) {
            const auto targetRole = (startupRoleIdx == 2)
                                        ? ct::acq::UserRole::Admin
                                        : ct::acq::UserRole::MaintenanceEngineer;
            std::string authErr;
            if (runtime.auth().applyStartupDefaultRole(targetRole, &authErr)) {
                runtime.alarms().recordAudit(
                    targetRole, "RBAC", "SYSTEM", {},
                    runtime.devices().nextCommandId(), "startupAutoLogin",
                    "Applied configured startup default role: " +
                        std::string(ct::acq::toString(targetRole)),
                    true);
            }
        }
    }

    advanceSplash(42, QCoreApplication::translate("CtStudio", "Scanning and verifying pure C ABI extension plugins..."));
    if (!acquisitionView) {
        ct::plugins::PluginHostConfig pluginCfg;
        const QString exePluginsDir =
            QCoreApplication::applicationDirPath() + QStringLiteral("/plugins");
        const QString dataPluginsDir = dataDirectory + QStringLiteral("/plugins");
        pluginCfg.directories.emplace_back(exePluginsDir.toStdWString());
        pluginCfg.directories.emplace_back(dataPluginsDir.toStdWString());
        for (const auto &extraDir : runtimeOptions.plugins.directories) {
            pluginCfg.directories.push_back(extraDir);
        }
        pluginCfg.disabledIds = ct::AppSettings::instance().disabledPluginIds();
        pluginCfg.enforceAllowlist = runtimeOptions.plugins.enforceAllowlist;
        pluginCfg.requireSha256 = runtimeOptions.plugins.requireSha256;
        for (const auto &aid : runtimeOptions.plugins.allowedIds) {
            pluginCfg.allowedIds.append(QString::fromStdString(aid));
        }
        ct::plugins::PluginManager::instance().scanAndLoad(
            pluginCfg, &runtime.devices(), &runtime.alarms());
    }
    auto standardDiagProviders = ct::diag::registerStandardDiagnosticProviders(
        &runtime, &ct::plugins::PluginManager::instance());

    advanceSplash(48, QCoreApplication::translate("CtStudio", "Building multi-view dockable workbench..."));
    auto appInfo=ct::ui::WorkspaceLayout::createApplicationInfo();
    appInfo.applicationId=ct::station::layoutId(deployment.mode);
    workbench::WorkbenchShell shell(appInfo);
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);

    advanceSplash(60, QCoreApplication::translate("CtStudio", "Registering image, device, and log modules..."));
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell, &runtime);
    ct::LogModule logs(shell, &runtime);
    ct::SettingsModule settings(shell, &runtime);
    ct::station::WorkstationModule station(shell,runtime.auth(),deployment,simulation?simulation->filePath("workstation.json"):stationFile,takingSnapshot);
    images.reconstructionEnabled=deployment.mode!=ct::WorkstationMode::Acquisition;
    const std::array<workbench::IWorkbenchModule *, 5> modules{
        &images, &devices, &logs, &settings, &station};
    for (auto *module : modules) {
        if (!shell.registerModule(*module)) {
            if (splash) splash->close();
            QMessageBox::critical(nullptr, QCoreApplication::translate("CtStudio", "Module Registration Failed"),
                QCoreApplication::translate("CtStudio", "Unable to register module: %1").arg(module->moduleId()));
            return 2;
        }
    }
    if (!images.registered() || !devices.registered() ||
        !logs.registered() || !settings.registered() || !station.registered()) {
        if (splash) splash->close();
        QMessageBox::critical(nullptr, QCoreApplication::translate("CtStudio", "Module Registration Failed"),
                              QCoreApplication::translate("CtStudio", "CTStudio modules contain duplicate command or panel IDs."));
        return 2;
    }
    shell.setFrameworkSettingsCommandVisible(false);
    ct::applySavedShortcuts(shell.commands());

    ct::station::DesktopTray tray(shell,images,!takingSnapshot && !acquisitionView);
    auto *trayIcon=tray.icon();
    auto &explicitQuitRequested=tray.explicitQuit;
    bool trayNoticeShown=false;

    // P0-4 & safe-exit flow via AppShutdownCoordinator:
    //   1. Confirm active acquisition stop (if running/paused)
    // Safe exit flow (Round 2 P0-1 / P0-2 / P1-1):
    //   1. Operator confirms exit (if acquisition running or confirmExit enabled)
    //   2. Immediately activate shutdownGate & launch independent parallel hardware safety stop
    //      (X-ray OFF, detector stop, motion stop) BEFORE unsaved-document precheck & save queue
    //   3. Batch unsaved-document precheck & save-queue confirmation (cancel keeps shutdownGate
    //      active until hardware stop finishes, never auto-resumes, never blocks UI join)
    //   4. Commit irreversible discardOnExit/transient cleanup and close() strictly ONCE and
    //      ONLY AFTER hardware stop confirms safe stop; failures keep monitoring, alarms,
    //      FaultLocked, ImageSaveService health, and retry active!
    ct::acq::ImageSaveService::instance().configure(ct::AppSettings::instance().captureOptions().cacheGiB);
    ct::AppShutdownCoordinator shutdownCoordinator(runtime, &devices, &images);

    shell.setCloseHandler([&shell, &images, &runtime, &shutdownCoordinator, takingSnapshot, acquisitionView,
                           trayIcon, &explicitQuitRequested, &trayNoticeShown, &station]() {
        const auto &preferences = ct::AppSettings::instance();
        if (takingSnapshot || shutdownCoordinator.isShutdownVerified()) {
            if (!station.stopWhenIdle([&shell]{shell.window()->close();})) return false;
            if (!takingSnapshot && !acquisitionView && preferences.autoSaveLayoutOnClose()) {
                QString error;
                if (!shell.saveLayout(&error))
                    QMessageBox::warning(shell.window(), QCoreApplication::translate("CtStudio", "Failed to Save Layout"), error);
            }
            if (!takingSnapshot) {
                QTimer::singleShot(0, qApp, &QCoreApplication::quit);
            }
            return true;
        }
        if (shutdownCoordinator.isShutdownInFlight()) return false;
        const auto mode = preferences.closeAction();
        if (!explicitQuitRequested.load() &&
            (mode == ct::AppSettings::CloseAction::Taskbar ||
             (mode == ct::AppSettings::CloseAction::Tray && (!trayIcon || !trayIcon->isVisible())))) {
            if (auto *window = shell.window()) window->showMinimized();
            return false;
        }
        if (!explicitQuitRequested.load() && preferences.minimizeToTrayOnClose() &&
            trayIcon && trayIcon->isVisible()) {
            if (auto *w = shell.window()) w->hide();
            if (preferences.trayMinimizeNotice() && !trayNoticeShown) {
                trayNoticeShown = true;
                trayIcon->showMessage(
                    QStringLiteral("CTStudio"),
                    QCoreApplication::translate("CtStudio", "Minimized to system tray. Click the tray icon to restore the main window."),
                    QSystemTrayIcon::Information, 3000);
            }
            return false;
        }

        QPointer<QWidget> winGuard(shell.window());
        ct::AppShutdownCoordinator::ShellCloseCallbacks callbacks;
        callbacks.confirmExit = [&shell, &images, &preferences](bool wasRunning) -> bool {
            if (wasRunning) {
                const auto ans = QMessageBox::question(
                    shell.window(),
                    QCoreApplication::translate("CtStudio", "Confirm Exit During Acquisition"),
                    QCoreApplication::translate("CtStudio", "An acquisition task is currently running or paused.\n"
                                   "Exiting will safely abort the task, shut down both X-ray sources, and stop all motion axes.\n"
                                   "Continue exiting?"));
                return ans == QMessageBox::Yes;
            }
            if (!ct::acq::ImageSaveService::instance().stats().tasks &&
                preferences.confirmExit() && !images.hasDirtyDocuments()) {
                return QMessageBox::question(
                           shell.window(),
                           QCoreApplication::translate("CtStudio", "Exit CTStudio"),
                           QCoreApplication::translate("CtStudio", "Are you sure you want to exit CTStudio?")) == QMessageBox::Yes;
            }
            return true;
        };
        callbacks.onStoppingMessage = [&shell]() {
            shell.showStatusMessage(
                QCoreApplication::translate("CtStudio", "Safely stopping acquisition, confirming dual-source beam off, and draining image tasks..."),
                false, 0);
        };
        callbacks.drainSaveQueue = [winGuard, &runtime](bool &discard) {
            return drainSaveQueue(winGuard, runtime, discard);
        };
        callbacks.showSafetyAlert = [winGuard, &shell, &explicitQuitRequested](const ct::ExitHardwareStopReport &report) {
            explicitQuitRequested = false;
            const bool hwOk = report.hardwareStoppedOk();
            const bool workersOk = report.workersFinishedOk();
            const QString unfinished = QString::fromUtf8(report.unfinishedTasksDetail.c_str());
            if (hwOk && !workersOk) {
                shell.showStatusMessage(
                    QCoreApplication::translate("CtStudio", "Exit blocked: active capture task (%1) has not finished yet; wait and retry")
                        .arg(unfinished),
                    true, 10000);
                if (!winGuard) return;
                QMessageBox::warning(
                    winGuard,
                    QCoreApplication::translate("CtStudio", "Exit Blocked — Capture Task Still Active"),
                    QCoreApplication::translate(
                        "CtStudio",
                        "Hardware beam-off and motion stop are confirmed, but active capture worker(s) did not finish before timeout:\n"
                        "Unfinished tasks: %1\n\n"
                        "Final cleanup and application exit are blocked to prevent interrupting active capture threads. "
                        "Please wait for the task to finish and retry closing.")
                        .arg(unfinished));
                return;
            }
            shell.showStatusMessage(
                QCoreApplication::translate("CtStudio", "Unsafe exit blocked: hardware stop confirmation failed; inspect alarms and retry"),
                true, 10000);
            if (!winGuard) return;
            const QString workerStatus = workersOk
                ? QCoreApplication::translate("CtStudio", "Stopped")
                : QCoreApplication::translate("CtStudio", "Still active (%1)").arg(unfinished);
            QMessageBox::critical(
                winGuard,
                QCoreApplication::translate("CtStudio", "Field Hardware Safety Alert"),
                QCoreApplication::translate(
                    "CtStudio",
                    "Unable to verify via hardware feedback that all sources are beam-off, detectors stopped, and all motion axes halted!\n"
                    "Unsafe exit is blocked. Inspect hardware E-Stop, safety interlocks, and HV cabinet immediately!\n\n"
                    "Beam-off status: %1\nMotion status: %2\nDetector status: %3\nCapture workers: %4")
                    .arg(report.beamOffResult.ok()
                             ? QCoreApplication::translate("CtStudio", "Confirmed OFF")
                             : QString::fromUtf8(report.beamOffResult.error.message.c_str()),
                         report.motionStopResult.ok()
                             ? QCoreApplication::translate("CtStudio", "Confirmed Stopped")
                             : QString::fromUtf8(report.motionStopResult.error.message.c_str()),
                         report.detectorStopResult.ok()
                             ? QCoreApplication::translate("CtStudio", "Confirmed Stopped")
                             : QString::fromUtf8(report.detectorStopResult.error.message.c_str()),
                         workerStatus));
        };
        callbacks.finishExit = [winGuard]() {
            if (winGuard) {
                winGuard->close();
            } else {
                QCoreApplication::quit();
            }
        };
        callbacks.onCanceled = [&explicitQuitRequested]() {
            explicitQuitRequested = false;
        };
        callbacks.drainImageRuntime = true;
        return shutdownCoordinator.handleShellClose(shell, std::move(callbacks));
    });

    advanceSplash(72, QCoreApplication::translate("CtStudio", "Restoring workspace layout and images..."));
    shell.captureDefaultLayout();
    bool layoutRestored = false;
    QString restoreError;
    if (!acquisitionView && !takingSnapshot && !parser.isSet(noRestoreOption) &&
        ct::AppSettings::instance().restoreLayoutOnStartup() &&
        QFile::exists(shell.layoutFilePath())) {
        shell.restoreLayout([&layoutRestored, &restoreError](bool ok, const QString &err) {
            layoutRestored = ok;
            restoreError = err;
        });
    }

    const auto positionalArgs = parser.positionalArguments();
    if (!positionalArgs.isEmpty()) {
        advanceSplash(88, QCoreApplication::translate("CtStudio", "Opening images specified on command line..."));
        for (const auto &path : positionalArgs) images.openFile(path);
    }

    advanceSplash(96, QCoreApplication::translate("CtStudio", "Preparing main window..."));
    if (splash) {
        splash->finish(nullptr, false);
        splash.reset();
        application.processEvents(QEventLoop::ExcludeUserInputEvents);
    }
    ct::ui::WorkspaceLayout::presentMainWindow(shell, takingSnapshot);
    application.processEvents();
    if (!layoutRestored) {
        shell.applyInitialPanelSizes();
        shell.captureDefaultLayout();
    }
    if (!restoreError.isEmpty()) {
        QMessageBox::warning(shell.window(), QCoreApplication::translate("CtStudio", "Failed to Restore Layout"), restoreError);
    }
    int result = 0;
    if (!layoutRestored && deployment.mode==ct::WorkstationMode::Acquisition) {
        shell.setCurrentPageById(QString::fromLatin1(ct::pages::kDevice));
    }
    if (!layoutRestored) ct::station::applyDefaultStationPanels(shell,deployment);
    if (takingSnapshot && !view.isEmpty()) {
        result=ct::station::captureStationHome(application,shell,deployment,parser.value(snapshotOption));
    } else if (takingSnapshot) {
        result = ct::snapshotWorkspace(shell, images, devices, runtime,
                          parser.value(snapshotOption));
    } else {
        station.start([&runtime]{
            return QString::fromStdWString(runtime.acquisition().defaultProjectRoot().wstring());
        });
        if (!acquisitionView) {
            const auto lock=QDir(dataDirectory).filePath("ctstudio-hw-instance.lock");
            (void)devices.tryAcquireHardwareInstanceLock(lock);
            QTimer::singleShot(150,shell.window(),[&devices,lock]{ (void)devices.triggerStartupAutoConnectAll(lock); });
        }
        result = application.exec();
    }
    shutdownCoordinator.waitForBackgroundWorkers();
    ct::imaging::ImageProcessingRuntime::instance().shutdownBlocking();
    ct::plugins::PluginManager::instance().unloadAll(&runtime.devices());
    ct::NotificationManager::instance().shutdown();
    return result;
}
