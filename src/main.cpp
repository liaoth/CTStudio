#include "AppSettings.h"
#include "CtModules.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "ui/dialogs/ImageToolDialogs.h"
#include "ui/dialogs/SettingsDialog.h"
#include "ui/layouts/WorkspaceLayout.h"
#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"
#include "ui/windows/ImageWindow.h"
#include "ui/windows/SplashScreen.h"
#include "acquisition/AcquisitionRuntime.h"
#include "imaging/ImageProcessingRuntime.h"
#include "processing/CvQtBridge.h"
#include "processing/MetrologyFramework.h"

#include <DockManager.h>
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

#include <array>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <memory>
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

int snapshot(workbench::WorkbenchShell &shell, ct::ImageModule &images,
             ct::DeviceModule &devices, ct::acq::AcquisitionRuntime &runtime,
             const QString &directory) {
    if (!QDir().mkpath(directory)) return 2;
    auto *window = shell.window();
    const QStringList pages{QStringLiteral("文件"), QStringLiteral("图像"),
                            QStringLiteral("图像增强与校准"), QStringLiteral("高级复原与融合"),
                            QStringLiteral("测量工具"), QStringLiteral("工作区"),
                            QStringLiteral("设备"), QStringLiteral("设置")};
    QStringList results;
    int failures = 0;
    for (const auto &page : pages) {
        devices.refreshPanelsAndLiveStream();
        const bool saved = shell.setCurrentPage(page) &&
            (QApplication::processEvents(),
            window->grab().save(QDir(directory).filePath(page + QStringLiteral(".png"))));
        results << page + (saved ? QStringLiteral(": pass") : QStringLiteral(": fail"));
        failures += !saved;
    }

    // Verify metrology overlays (auto-edge line + angle + circle + rect) & floating filter dialog
    {
        QString demoId;
        if (images.openSample(0, &demoId) && !demoId.isEmpty()) {
            shell.activateDocument(demoId);
            shell.setCurrentPage(QStringLiteral("测量工具"));
            QApplication::processEvents();
            if (auto *win = images.activeImage()) {
                auto *cv = win->canvas();
                cv->fitToWindow();
                const QSize sz = cv->imageSize();
                const double w = std::max(1, sz.width());
                const double h = std::max(1, sz.height());
                const cv::Mat mat = ct::proc::qImageToCvMatCopy(cv->workingImage());
                auto addDemoItem = [&](ct::proc::MeasurementKind kind, QVector<QPointF> pts) {
                    ct::proc::MeasurementItem item;
                    item.id = cv->allocateMeasurementId();
                    item.kind = kind;
                    item.autoEdgeEnabled = true;
                    item.points = std::move(pts);
                    ct::proc::recomputeMeasurement(item, mat, cv->edgeDetectOptions());
                    cv->addMeasurementDirect(std::move(item));
                };
                addDemoItem(ct::proc::MeasurementKind::Line,
                            {QPointF(w * 0.22, h * 0.45), QPointF(w * 0.78, h * 0.45)});
                addDemoItem(ct::proc::MeasurementKind::Angle,
                            {QPointF(w * 0.20, h * 0.25), QPointF(w * 0.34, h * 0.34),
                             QPointF(w * 0.24, h * 0.16)});
                addDemoItem(ct::proc::MeasurementKind::Circle,
                            {QPointF(w * 0.50, h * 0.50), QPointF(w * 0.62, h * 0.50)});
                addDemoItem(ct::proc::MeasurementKind::Rectangle,
                            {QPointF(w * 0.65, h * 0.64), QPointF(w * 0.84, h * 0.82)});
                cv->setCrosshairEnabled(true);
                cv->setCrosshairPosition(QPointF(w * 0.50, h * 0.50));
                QApplication::processEvents();
                const bool metSaved = window->grab().save(
                    QDir(directory).filePath(QStringLiteral("测量与降噪演示.png")));
                results << QStringLiteral("测量与降噪演示: %1").arg(metSaved ? "pass" : "fail");
                failures += !metSaved;

                // Capture floating dockable parameter panel on top of 图像增强与校准 page
                shell.setCurrentPage(QStringLiteral("图像增强与校准"));
                images.openFilterDialog(QStringLiteral("denoise.bm3d"));
                QApplication::processEvents();
                bool dlgSaved = false;
                if (auto *fd = images.filterDialog()) {
                    dlgSaved = fd->window()->grab().save(
                        QDir(directory).filePath(QStringLiteral("滤波参数悬浮窗.png")));
                    shell.setPanelVisible(QStringLiteral("tool.filter"), false);
                }
                results << QStringLiteral("滤波参数悬浮窗: %1").arg(dlgSaved ? "pass" : "fail");
                failures += !dlgSaved;
            }
            shell.closeDocument(demoId);
            QApplication::processEvents();
        }
    }

    // Verify live Area DR stream into ImageWindow viewport (uses isolated snapshot project dir!)
    {
        ct::acq::ScanRecipe previewRecipe;
        previewRecipe.pair = runtime.devices().activePair();
        previewRecipe.kind = ct::acq::ScanKind::AreaDR;
        previewRecipe.tubeKv = 120.0;
        previewRecipe.tubeMicroAmp = 150.0;
        previewRecipe.frameCount = 2;
        if (runtime.acquisition().startRun(previewRecipe).ok()) {
            runtime.acquisition().waitForCurrentRun(std::chrono::milliseconds(5000));
            devices.refreshPanelsAndLiveStream();
            shell.setCurrentPage(QStringLiteral("设备"));
            {
                QEventLoop liveWait;
                QTimer::singleShot(120, &liveWait, &QEventLoop::quit);
                liveWait.exec();
            }
            QApplication::processEvents();
            const bool liveSaved = window->grab().save(
                QDir(directory).filePath(QStringLiteral("实时采集预览.png")));
            results << QStringLiteral("实时采集预览: %1").arg(liveSaved ? "pass" : "fail");
            failures += !liveSaved;
            shell.closeDocument(QStringLiteral("image.live"));
            QApplication::processEvents();
        }
    }

    shell.setCurrentPage(QStringLiteral("图像"));
    images.openDemoImages();
    QApplication::processEvents();
    const bool four = window->grab().save(QDir(directory).filePath(
        QStringLiteral("四图分屏.png")));
    results << QStringLiteral("四图分屏: %1").arg(four ? "pass" : "fail");
    failures += !four;
    const bool focused = shell.toggleDocumentFocus();
    QApplication::processEvents();
    const bool focus = focused && window->grab().save(QDir(directory).filePath(
        QStringLiteral("专注模式.png")));
    results << QStringLiteral("专注模式: %1").arg(focus ? "pass" : "fail");
    failures += !focus;
    if (focused) shell.toggleDocumentFocus();
    const QString floatingId = QStringLiteral("image.4");
    const bool floated = shell.floatDocument(floatingId);
    QApplication::processEvents();
    auto *floatingContent = shell.documentWidget(floatingId);
    const bool floatSaved = floated && floatingContent &&
        floatingContent->window() != window &&
        floatingContent->window()->grab().save(QDir(directory).filePath(
            QStringLiteral("浮动窗口.png")));
    results << QStringLiteral("浮动窗口: %1").arg(floatSaved ? "pass" : "fail");
    failures += !floatSaved;
    if (floated) shell.dockDocument(floatingId);
    ct::SettingsDialog dialog(window, &runtime, &shell.commands());
    bool settingsSaved = false;
    QTimer::singleShot(0, &dialog, [&]() {
        QApplication::processEvents();
        settingsSaved = dialog.grab().save(QDir(directory).filePath(
            QStringLiteral("设置对话框.png")));
        dialog.close();
    });
    dialog.exec();
    results << QStringLiteral("设置对话框: %1").arg(settingsSaved ? "pass" : "fail");
    failures += !settingsSaved;
    const auto priorTheme = ct::theme::mode();
    for (const auto &entry : {std::pair{1, QStringLiteral("浅色.png")},
                              std::pair{2, QStringLiteral("深色.png")},
                              std::pair{3, QStringLiteral("冷风主题.png")}}) {
        ct::theme::applyAppearance(entry.first);
        QApplication::processEvents();
        const bool saved = window->grab().save(QDir(directory).filePath(entry.second));
        results << entry.second + (saved ? QStringLiteral(": pass") : QStringLiteral(": fail"));
        failures += !saved;
    }
    ct::theme::applyAppearance(priorTheme);
    const QSize priorSize = window->size();
    window->resize(960, 600);
    QApplication::processEvents();
    const bool narrow = window->grab().save(QDir(directory).filePath(
        QStringLiteral("窄窗口.png")));
    results << QStringLiteral("窄窗口: %1").arg(narrow ? "pass" : "fail");
    failures += !narrow;
    window->resize(priorSize);
    ct::SplashScreen splashPreview(QApplication::applicationVersion());
    splashPreview.setProgress(68, QStringLiteral("正在恢复工作区布局与图像…"));
    const bool splashSaved = splashPreview.grab().save(
        QDir(directory).filePath(QStringLiteral("启动界面.png")));
    results << QStringLiteral("启动界面: %1").arg(splashSaved ? "pass" : "fail");
    failures += !splashSaved;
    QFile report(QDir(directory).filePath(QStringLiteral("report.txt")));
    if (report.open(QIODevice::WriteOnly | QIODevice::Text))
        report.write(results.join(QLatin1Char('\n')).toUtf8());
    return failures ? 3 : 0;
}
} // namespace

int main(int argc, char *argv[]) {
    QGuiApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    workbench::WorkbenchShell::prepareHighDpi();
    QApplication application(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("CTStudio"));
    QApplication::setApplicationName(QStringLiteral("CTStudio"));
    QApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("CTStudio 工业射线与CT图像采集工作站"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption snapshotOption(QStringLiteral("ui-snapshot"),
        QStringLiteral("执行界面验收并保存 PNG。"), QStringLiteral("dir"));
    QCommandLineOption noRestoreOption(QStringLiteral("no-restore"),
        QStringLiteral("本次启动不恢复布局。"));
    QCommandLineOption hwConfigOption(QStringLiteral("hardware-config"),
        QStringLiteral("指定硬件部署配置 JSON 文件路径（默认为项目目录下 hardware.json）。"),
        QStringLiteral("file"));
    QCommandLineOption realHwOption(QStringLiteral("real-hardware"),
        QStringLiteral("全局启用真实硬件模式（禁止回退模拟）。"));
    QCommandLineOption s300RealOption(QStringLiteral("s300-real"),
        QStringLiteral("仅 S300 (X-RAY WorX) 使用真实 X-COM 后端。"));
    QCommandLineOption s300IpOption(QStringLiteral("s300-ip"),
        QStringLiteral("覆盖 S300 PLC IP 地址。"), QStringLiteral("ip"));
    QCommandLineOption s300ProgIdOption(QStringLiteral("s300-progid"),
        QStringLiteral("覆盖 S300 COM ProgID。"), QStringLiteral("progid"));
    QCommandLineOption varexRealOption(QStringLiteral("varex-real"),
        QStringLiteral("仅 4343HE 探测器使用真实 VCP 后端。"));
    QCommandLineOption varexSdkDirOption(QStringLiteral("varex-sdk-dir"),
        QStringLiteral("覆盖 4343HE VCP SDK 目录（含 VirtCp64.dll）。"), QStringLiteral("dir"));
    QCommandLineOption varexConfigDirOption(QStringLiteral("varex-config-dir"),
        QStringLiteral("覆盖 4343HE 原始只读配置目录。"), QStringLiteral("dir"));
    QCommandLineOption varexWorkDirOption(QStringLiteral("varex-work-dir"),
        QStringLiteral("覆盖 4343HE 工作副本配置目录。"), QStringLiteral("dir"));
    parser.addOption(snapshotOption);
    parser.addOption(noRestoreOption);
    parser.addOption(hwConfigOption);
    parser.addOption(realHwOption);
    parser.addOption(s300RealOption);
    parser.addOption(s300IpOption);
    parser.addOption(s300ProgIdOption);
    parser.addOption(varexRealOption);
    parser.addOption(varexSdkDirOption);
    parser.addOption(varexConfigDirOption);
    parser.addOption(varexWorkDirOption);
    parser.addPositionalArgument(QStringLiteral("images"),
        QStringLiteral("启动时打开的图像文件。"), QStringLiteral("[images...]"));
    parser.process(application);

    const bool takingSnapshot = parser.isSet(snapshotOption);
    // P1-20: Keep event loop alive when minimizing to tray or closing floating windows;
    // exit is exclusively coordinated by closeHandler + safe shutdown sequence!
    if (!takingSnapshot) {
        application.setQuitOnLastWindowClosed(false);
    }

    // Apply theme BEFORE creating SplashScreen so SplashScreen matches the user's
    // active VS 2026 theme from frame 0 and is never repolished/paused mid-startup.
    ads::CDockManager::setConfigFlag(ads::CDockManager::DisableStylesheet, true);
    ct::theme::apply(application);

    std::unique_ptr<ct::SplashScreen> splash;
    if (!takingSnapshot) {
        splash = std::make_unique<ct::SplashScreen>(
            QApplication::applicationVersion());
        splash->show();
        splash->setProgress(12, QStringLiteral("正在初始化日志与配置系统…"));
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
    qInstallMessageHandler(routeQtMessages);
    auto loggingCleanup = qScopeGuard([]() {
        qInstallMessageHandler(nullptr);
        ct::logging::shutdown();
    });

    advanceSplash(28, QStringLiteral("正在初始化双源双探与安全联锁服务…"));
    ct::acq::RuntimeOptions runtimeOptions;
    if (takingSnapshot) {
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
            const auto cfgRes = ct::acq::loadHardwareConfigFile(hwCfgPath, runtimeOptions);
            if (!cfgRes.ok()) {
                if (splash) splash->close();
                QMessageBox::critical(
                    nullptr, QStringLiteral("硬件部署配置无效"),
                    QStringLiteral("无法加载硬件部署配置 %1：\n%2")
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

    advanceSplash(48, QStringLiteral("正在构建多视图停靠工作台…"));
    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);

    advanceSplash(60, QStringLiteral("正在注册图像、设备与日志模块…"));
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell, &runtime);
    ct::LogModule logs(shell, &runtime);
    ct::SettingsModule settings(shell, &runtime);
    const std::array<workbench::IWorkbenchModule *, 4> modules{
        &images, &devices, &logs, &settings};
    for (auto *module : modules) {
        if (!shell.registerModule(*module)) {
            if (splash) splash->close();
            QMessageBox::critical(nullptr, QStringLiteral("模块注册失败"),
                QStringLiteral("无法注册模块：%1").arg(module->moduleId()));
            return 2;
        }
    }
    if (!images.registered() || !devices.registered() ||
        !logs.registered() || !settings.registered()) {
        if (splash) splash->close();
        QMessageBox::critical(nullptr, QStringLiteral("模块注册失败"),
                              QStringLiteral("CTStudio 模块包含重复命令或面板 ID。"));
        return 2;
    }
    shell.setFrameworkSettingsCommandVisible(false);
    ct::applySavedShortcuts(shell.commands());

    // System tray icon for minimize-to-tray on close (Requirement 6)
    std::unique_ptr<QSystemTrayIcon> trayIcon;
    std::unique_ptr<QMenu> trayMenu;
    std::atomic<bool> explicitQuitRequested{false};
    bool trayNoticeShown = false;
    auto restoreFromTray = [&shell]() {
        if (auto *w = shell.window()) {
            w->show();
            if (w->isMinimized()) w->showNormal();
            w->raise();
            w->activateWindow();
        }
    };
    auto requestFullQuit = [&shell, &explicitQuitRequested, restoreFromTray]() {
        explicitQuitRequested = true;
        restoreFromTray();
        if (auto *w = shell.window()) w->close();
    };
    images.onQuitRequested = requestFullQuit;
    if (!takingSnapshot && QSystemTrayIcon::isSystemTrayAvailable()) {
        trayIcon = std::make_unique<QSystemTrayIcon>(shell.window()->windowIcon());
        trayIcon->setToolTip(QStringLiteral("CTStudio 工业射线与CT工作站"));
        trayMenu = std::make_unique<QMenu>();
        trayMenu->addAction(QStringLiteral("显示主窗口"), restoreFromTray);
        trayMenu->addAction(QStringLiteral("隐藏到托盘"), [&shell]() {
            if (auto *w = shell.window()) w->hide();
        });
        trayMenu->addSeparator();
        trayMenu->addAction(QStringLiteral("退出软件"), requestFullQuit);
        trayIcon->setContextMenu(trayMenu.get());
        QObject::connect(trayIcon.get(), &QSystemTrayIcon::activated, shell.window(),
                         [restoreFromTray](QSystemTrayIcon::ActivationReason reason) {
                             if (reason == QSystemTrayIcon::Trigger ||
                                 reason == QSystemTrayIcon::DoubleClick) {
                                 restoreFromTray();
                             }
                         });
        trayIcon->show();
        // Share the single application tray icon with NotificationService (no duplicate icons!)
        shell.notifications().setExternalTrayIcon(trayIcon.get());
    }

    // #4 & Phase 5: Non-blocking exit flow:
    //   1. Confirm active acquisition stop (if running/paused)
    //   2. Batch unsaved-document precheck (cancel/save-fail aborts exit WITHOUT stopping hardware!)
    //   3. Discard transient unsaved Memory/LiveStream windows before layout save
    //   4. Parallel hardware safe stop + ImageProcessingRuntime::beginShutdownAsync while UI lives
    std::atomic<bool> shutdownVerified{false};
    std::atomic<bool> shutdownInFlight{false};
    std::atomic<bool> exitPrecheckInFlight{false};
    std::atomic<bool> hwShutdownDone{false};
    std::atomic<bool> rtShutdownDone{false};
    std::thread shutdownWorker;

    shell.setCloseHandler([&shell, &images, &runtime, takingSnapshot,
                           &trayIcon, &explicitQuitRequested, &trayNoticeShown,
                           &shutdownVerified, &shutdownInFlight, &exitPrecheckInFlight,
                           &hwShutdownDone, &rtShutdownDone, &shutdownWorker]() {
        const auto &preferences = ct::AppSettings::instance();
        if (takingSnapshot || shutdownVerified.load()) {
            if (!takingSnapshot && preferences.autoSaveLayoutOnClose()) {
                QString error;
                if (!shell.saveLayout(&error))
                    QMessageBox::warning(shell.window(), QStringLiteral("布局保存失败"), error);
            }
            if (!takingSnapshot) {
                QTimer::singleShot(0, qApp, &QCoreApplication::quit);
            }
            return true;
        }
        if (!explicitQuitRequested.load() && preferences.minimizeToTrayOnClose() &&
            trayIcon && trayIcon->isVisible()) {
            if (auto *w = shell.window()) w->hide();
            if (preferences.trayMinimizeNotice() && !trayNoticeShown) {
                trayNoticeShown = true;
                trayIcon->showMessage(
                    QStringLiteral("CTStudio"),
                    QStringLiteral("已最小化到系统托盘，点击托盘图标可重新打开主窗口。"),
                    QSystemTrayIcon::Information, 3000);
            }
            return false;
        }
        if (shutdownInFlight.load() || exitPrecheckInFlight.load()) {
            return false;
        }

        const bool wasRunning = runtime.acquisition().isRunningOrPaused();
        if (wasRunning) {
            const auto ans = QMessageBox::question(
                shell.window(),
                QStringLiteral("采集中退出确认"),
                QStringLiteral("当前采集任务正在执行或处于暂停边界。\n"
                               "退出将安全中止当前任务、关闭双射线源并停止所有运动轴。\n"
                               "确定继续退出吗？"));
            if (ans != QMessageBox::Yes) {
                explicitQuitRequested = false;
                return false;
            }
        } else if (preferences.confirmExit() && !images.hasDirtyDocuments() &&
                   QMessageBox::question(shell.window(), QStringLiteral("退出 CTStudio"),
                       QStringLiteral("确定退出 CTStudio？")) != QMessageBox::Yes) {
            explicitQuitRequested = false;
            return false;
        }

        exitPrecheckInFlight = true;
        QPointer<QWidget> winGuard(shell.window());
        shell.requestClosePrecheck(
            shell.documentIds(),
            workbench::DocumentCloseReason::ApplicationExit,
            [&shell, &images, &runtime, wasRunning, winGuard,
             &explicitQuitRequested, &shutdownVerified, &shutdownInFlight,
             &exitPrecheckInFlight, &hwShutdownDone, &rtShutdownDone,
             &shutdownWorker](bool proceed) {
                exitPrecheckInFlight = false;
                if (!proceed) {
                    // User canceled or save failed: reset explicitQuitRequested and abort exit!
                    explicitQuitRequested = false;
                    return;
                }
                // Discard transient unsaved Memory/LiveStream windows so layout.json does not persist ghost tabs
                images.discardTransientMemoryDocumentsForExit();

                shutdownInFlight = true;
                hwShutdownDone = false;
                rtShutdownDone = false;
                if (winGuard) winGuard->setEnabled(false);
                shell.showStatusMessage(
                    QStringLiteral("正在安全停止采集、确认双源关束并收束后台图像处理任务…"),
                    false, 0);
                if (shutdownWorker.joinable()) shutdownWorker.join();

                auto hwOffRes = std::make_shared<ct::acq::CommandResult>(ct::acq::CommandResult::success());
                auto hwStopRes = std::make_shared<ct::acq::CommandResult>(ct::acq::CommandResult::success());
                auto finalizedOnce = std::make_shared<std::atomic<bool>>(false);

                auto tryFinalizeShutdown = [winGuard, finalizedOnce, &shutdownVerified,
                                            &shutdownInFlight, &hwShutdownDone, &rtShutdownDone,
                                            hwOffRes, hwStopRes]() {
                    if (!hwShutdownDone.load() || !rtShutdownDone.load()) return;
                    bool expected = false;
                    if (!finalizedOnce->compare_exchange_strong(expected, true,
                                                                std::memory_order_acq_rel)) {
                        return;
                    }
                    shutdownVerified = true;
                    shutdownInFlight = false;
                    if (!winGuard) {
                        QCoreApplication::quit();
                        return;
                    }
                    winGuard->setEnabled(true);
                    if (!hwOffRes->ok() || !hwStopRes->ok()) {
                        QMessageBox::critical(
                            winGuard,
                            QStringLiteral("现场硬件安全告警"),
                            QStringLiteral("退出时未能通过硬件反馈确认双源全部关束或运动轴全部静止！\n"
                                           "软件禁止宣称安全退出，请立即检查现场急停按钮、安全联锁与高压控制柜！\n\n"
                                           "关束状态：%1\n运动状态：%2")
                                .arg(hwOffRes->ok() ? QStringLiteral("已确认 OFF")
                                                    : QString::fromUtf8(hwOffRes->error.message.c_str()),
                                     hwStopRes->ok() ? QStringLiteral("已确认静止")
                                                     : QString::fromUtf8(hwStopRes->error.message.c_str())));
                    }
                    winGuard->close();
                };

                // 1. Asynchronously cancel & drain ImageProcessingRuntime (UI stays alive!)
                ct::imaging::ImageProcessingRuntime::instance().beginShutdownAsync(
                    winGuard, [&rtShutdownDone, tryFinalizeShutdown]() {
                        rtShutdownDone = true;
                        tryFinalizeShutdown();
                    });

                // 2. Simultaneously run hardware safe stop on background worker
                shutdownWorker = std::thread([&runtime, &hwShutdownDone, hwOffRes, hwStopRes,
                                              wasRunning, winGuard, tryFinalizeShutdown]() {
                    if (wasRunning) {
                        runtime.acquisition().requestStopOrAbort("Operator closed CTStudio");
                        runtime.acquisition().waitForCurrentRun(std::chrono::milliseconds(5000));
                    }
                    *hwOffRes = runtime.devices().manualXRayOffAll();
                    *hwStopRes = runtime.devices().stopAllMotion();
                    hwShutdownDone = true;
                    if (winGuard) {
                        QMetaObject::invokeMethod(
                            winGuard,
                            [tryFinalizeShutdown]() { tryFinalizeShutdown(); },
                            Qt::QueuedConnection);
                    }
                });
            });
        return false;
    });

    advanceSplash(72, QStringLiteral("正在恢复工作区布局与图像…"));
    shell.captureDefaultLayout();
    bool layoutRestored = false;
    QString restoreError;
    if (!takingSnapshot && !parser.isSet(noRestoreOption) &&
        ct::AppSettings::instance().restoreLayoutOnStartup() &&
        QFile::exists(shell.layoutFilePath())) {
        shell.restoreLayout([&layoutRestored, &restoreError](bool ok, const QString &err) {
            layoutRestored = ok;
            restoreError = err;
        });
    }

    const auto positionalArgs = parser.positionalArguments();
    if (!positionalArgs.isEmpty()) {
        advanceSplash(88, QStringLiteral("正在打开命令行指定图像…"));
        for (const auto &path : positionalArgs) images.openFile(path);
    }

    advanceSplash(96, QStringLiteral("正在准备主界面…"));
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
        QMessageBox::warning(shell.window(), QStringLiteral("布局恢复失败"), restoreError);
    }
    int result = 0;
    if (takingSnapshot) {
        result = snapshot(shell, images, devices, runtime,
                          parser.value(snapshotOption));
    } else {
        result = application.exec();
    }
    if (shutdownWorker.joinable()) {
        shutdownWorker.join();
    }
    shell.notifications().setExternalTrayIcon(nullptr);
    trayIcon.reset();
    trayMenu.reset();
    ct::imaging::ImageProcessingRuntime::instance().shutdownBlocking();
    ct::NotificationManager::instance().shutdown();
    return result;
}
