#include "acquisition/ImageSaveService.h"
#include "acquisition/CaptureOutput.h"
#include <QProgressDialog>
#include <QPushButton>
#include "AppSettings.h"
#include "CtModules.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "i18n/TranslatorLoader.h"
#include "modules/ModuleHelpers.h"
#include "ui/dialogs/ImageToolDialogs.h"
#include "ui/dialogs/SettingsDialog.h"
#include "ui/dialogs/UserManualDialog.h"
#include "ui/layouts/WorkspaceLayout.h"
#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"
#include "ui/viewport/IImageViewportRenderer.h"
#include "ui/windows/ImageWindow.h"
#include "ui/windows/SplashScreen.h"
#include "acquisition/AcquisitionRuntime.h"
#include "diagnostics/CrashHandler.h"
#include "security/OfflineAuthRecovery.h"
#include "imaging/ImageProcessingRuntime.h"
#include "plugins/PluginManager.h"
#include "processing/CvQtBridge.h"
#include "processing/MetrologyFramework.h"

#include <DockManager.h>
#include <workbench/CommandRegistry.h>
#include <workbench/Services.h>
#include <workbench/WorkbenchShell.h>

#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QKeyEvent>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QScopeGuard>
#include <QScrollBar>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QTextBrowser>
#include <QTimer>

#include <array>
#include <atomic>
#include <cstdio>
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

int snapshot(workbench::WorkbenchShell &shell, ct::ImageModule &images,
             ct::DeviceModule &devices, ct::acq::AcquisitionRuntime &runtime,
             const QString &directory) {
    if (!QDir().mkpath(directory)) return 2;
    auto *window = shell.window();
    const QStringList pageIds = shell.pageIds();
    QStringList results;
    int failures = 0;
    for (const auto &pageId : pageIds) {
        devices.refreshPanelsAndLiveStream();
        const bool saved = shell.setCurrentPageById(pageId) &&
            (QApplication::processEvents(),
            window->grab().save(QDir(directory).filePath(pageId + QStringLiteral(".png"))));
        results << pageId + (saved ? QStringLiteral(": pass") : QStringLiteral(": fail"));
        failures += !saved;
    }

    shell.showPanel(QStringLiteral("panel.saves"));
    QApplication::processEvents();
    auto *queuePanel=window->findChild<QWidget*>("SaveQueuePanel");
    const bool queueSaved=queuePanel && queuePanel->isVisible() &&
        queuePanel->grab().save(QDir(directory).filePath("save-queue.png"));
    results << QString("save-queue: %1").arg(queueSaved?"pass":"fail");
    failures+=!queueSaved;
    // Verify metrology overlays (auto-edge line + angle + circle + rect) & floating filter dialog
    {
        QString demoId;
        if (images.openSample(0, &demoId) && !demoId.isEmpty()) {
            shell.activateDocument(demoId);
            shell.setCurrentPageById(QString::fromLatin1(ct::pages::kMeasure));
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
                    QDir(directory).filePath(QStringLiteral("metrology-demo.png")));
                results << QStringLiteral("metrology-demo: %1").arg(metSaved ? "pass" : "fail");
                failures += !metSaved;

                // Capture floating dockable parameter panel on enhance page
                shell.setCurrentPageById(QString::fromLatin1(ct::pages::kEnhance));
                images.openFilterDialog(QStringLiteral("denoise.bm3d"));
                QApplication::processEvents();
                bool dlgSaved = false;
                if (auto *fd = images.filterDialog()) {
                    dlgSaved = fd->window()->grab().save(
                        QDir(directory).filePath(QStringLiteral("filter-floating.png")));
                    shell.setPanelVisible(QStringLiteral("tool.filter"), false);
                }
                results << QStringLiteral("filter-floating: %1").arg(dlgSaved ? "pass" : "fail");
                failures += !dlgSaved;
            }
            shell.closeDocument(demoId);
            QApplication::processEvents();
        }
    }

    // Verify live Area DR stream into ImageWindow viewport (uses isolated snapshot project dir!)
    {
        ct::acq::ScanRecipe previewRecipe;
        if (const auto approved = runtime.acquisition().defaultApprovedRecipe(
                runtime.devices().activePair(), ct::acq::ScanKind::AreaDR)) {
            previewRecipe = *approved;
        } else {
            previewRecipe.pair = runtime.devices().activePair();
            previewRecipe.kind = ct::acq::ScanKind::AreaDR;
            previewRecipe.tubeKv = 120.0;
            previewRecipe.tubeMicroAmp = 150.0;
            previewRecipe.frameCount = 2;
        }
        if (runtime.acquisition().startRun(previewRecipe).ok()) {
            runtime.acquisition().waitForCurrentRun(std::chrono::milliseconds(5000));
            devices.refreshPanelsAndLiveStream();
            shell.setCurrentPageById(QString::fromLatin1(ct::pages::kDevice));
            {
                QEventLoop liveWait;
                QTimer::singleShot(120, &liveWait, &QEventLoop::quit);
                liveWait.exec();
            }
            QApplication::processEvents();
            const bool liveSaved = window->grab().save(
                QDir(directory).filePath(QStringLiteral("live-preview.png")));
            results << QStringLiteral("live-preview: %1").arg(liveSaved ? "pass" : "fail");
            failures += !liveSaved;
            shell.closeDocument(QStringLiteral("image.live"));
            QApplication::processEvents();
        }
    }

    shell.setCurrentPageById(QString::fromLatin1(ct::pages::kImage));
    images.openDemoImages();
    QApplication::processEvents();
    const bool four = window->grab().save(QDir(directory).filePath(
        QStringLiteral("four-pane-split.png")));
    results << QStringLiteral("four-pane-split: %1").arg(four ? "pass" : "fail");
    failures += !four;
    const bool focused = shell.toggleDocumentFocus();
    QApplication::processEvents();
    const bool focus = focused && window->grab().save(QDir(directory).filePath(
        QStringLiteral("focus-mode.png")));
    results << QStringLiteral("focus-mode: %1").arg(focus ? "pass" : "fail");
    failures += !focus;
    if (focused) shell.toggleDocumentFocus();
    const QString floatingId = QStringLiteral("image.4");
    const bool floated = shell.floatDocument(floatingId);
    QApplication::processEvents();
    auto *floatingContent = shell.documentWidget(floatingId);
    const bool floatSaved = floated && floatingContent &&
        floatingContent->window() != window &&
        floatingContent->window()->grab().save(QDir(directory).filePath(
            QStringLiteral("floating-window.png")));
    results << QStringLiteral("floating-window: %1").arg(floatSaved ? "pass" : "fail");
    failures += !floatSaved;
    if (floated) shell.dockDocument(floatingId);
    ct::SettingsDialog dialog(window, &runtime, &shell.commands());
    bool settingsSaved = false;
    bool settingsManualEntrySaved = false;
    bool settingsManualButtonOpened = false;
    QTimer::singleShot(0, &dialog, [&]() {
        QApplication::processEvents();
        settingsSaved = dialog.grab().save(QDir(directory).filePath(
            QStringLiteral("settings-dialog.png")));
        if(auto *nav=dialog.findChild<QListWidget *>("SettingsNav")) {
            nav->setCurrentRow(nav->count()-2);
            QApplication::processEvents();
            const bool ok=dialog.grab().save(QDir(directory).filePath("detector-image.png"));
            results<<QStringLiteral("detector-image: %1").arg(ok?"pass":"fail");
            failures+=!ok;
        }
        dialog.openForCommand(QStringLiteral("ct.help.manual"));
        QApplication::processEvents();
        settingsManualEntrySaved = dialog.grab().save(QDir(directory).filePath(
            QStringLiteral("settings-user-manual-entry.png")));
        auto *manualButton = dialog.findChild<QPushButton *>(QStringLiteral("SettingsManualButton"));
        if (manualButton && manualButton->isVisible()) {
            QTimer::singleShot(120, &dialog, [&settingsManualButtonOpened]() {
                const auto tops = QApplication::topLevelWidgets();
                for (auto *top : tops) {
                    if (auto *manual = qobject_cast<ct::UserManualDialog *>(top)) {
                        settingsManualButtonOpened = true;
                        manual->close();
                    }
                }
            });
            manualButton->click();
        }
        dialog.close();
    });
    dialog.exec();
    results << QStringLiteral("settings-dialog: %1").arg(settingsSaved ? "pass" : "fail");
    failures += !settingsSaved;
    results << QStringLiteral("settings-user-manual-entry: %1")
                   .arg(settingsManualEntrySaved ? "pass" : "fail");
    failures += !settingsManualEntrySaved;
    results << QStringLiteral("settings-manual-button: %1")
                   .arg(settingsManualButtonOpened ? "pass" : "fail");
    failures += !settingsManualButtonOpened;

    // Verify the Ribbon Settings-page command opens the manual, chapters are
    // parsed, anchor navigation and in-document search work, and theme changes
    // re-render the embedded HTML without destroying the dialog.
    {
        bool manualOk = false;
        bool manualSaved = false;
        bool manualNavigationOk = false;
        bool manualSearchOk = false;
        bool manualDarkSaved = false;
        bool manualCompactSaved = false;
        shell.commands().execute(QStringLiteral("ct.help.manual"));
        QApplication::processEvents();
        if (auto *manual = window->findChild<ct::UserManualDialog *>()) {
            auto *nav = manual->findChild<QListWidget *>(QStringLiteral("SettingsNav"));
            auto *browser = manual->findChild<QTextBrowser *>(QStringLiteral("UserManualBrowser"));
            auto *search = manual->findChild<QLineEdit *>(QStringLiteral("SettingsSearch"));
            manualOk = manual->isVisible() && nav && browser && search &&
                       !browser->toPlainText().trimmed().isEmpty() && nav->count() >= 20;
            if (manualOk) {
                manualSaved = manual->grab().save(QDir(directory).filePath(
                    QStringLiteral("user-manual.png")));
                const QSize manualOriginalSize = manual->size();
                manual->resize(900, 600);
                QApplication::processEvents();
                manualCompactSaved = manual->grab().save(QDir(directory).filePath(
                    QStringLiteral("user-manual-compact.png")));
                manual->resize(manualOriginalSize);
                QApplication::processEvents();
                const int beforeNav = browser->verticalScrollBar()->value();
                nav->setCurrentRow(qMin(11, nav->count() - 1));
                QApplication::processEvents();
                manualNavigationOk = browser->verticalScrollBar()->value() != beforeNav;
                search->setFocus();
                search->setText(QStringLiteral("校准"));
                QKeyEvent returnKey(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                QApplication::sendEvent(search, &returnKey);
                QApplication::processEvents();
                manualSearchOk = browser->textCursor().selectedText().contains(
                    QStringLiteral("校准"));
                const int priorManualTheme = ct::theme::mode();
                ct::theme::applyAppearance(2);
                QApplication::processEvents();
                manualDarkSaved = manual->grab().save(QDir(directory).filePath(
                    QStringLiteral("user-manual-dark.png")));
                ct::theme::applyAppearance(priorManualTheme);
                QApplication::processEvents();
            }
            manual->close();
            QApplication::processEvents();
        }
        results << QStringLiteral("user-manual: %1").arg(manualOk ? "pass" : "fail");
        failures += !manualOk;
        results << QStringLiteral("user-manual-navigation: %1").arg(manualNavigationOk ? "pass" : "fail");
        failures += !manualNavigationOk;
        results << QStringLiteral("user-manual-search: %1").arg(manualSearchOk ? "pass" : "fail");
        failures += !manualSearchOk;
        results << QStringLiteral("user-manual-dark-theme: %1")
                       .arg(manualSaved && manualDarkSaved ? "pass" : "fail");
        failures += !(manualSaved && manualDarkSaved);
        results << QStringLiteral("user-manual-compact: %1")
                       .arg(manualCompactSaved ? "pass" : "fail");
        failures += !manualCompactSaved;
    }
    const auto priorTheme = ct::theme::mode();
    for (const auto &entry : {std::pair{1, QStringLiteral("theme-light.png")},
                              std::pair{2, QStringLiteral("theme-dark.png")},
                              std::pair{3, QStringLiteral("theme-cool-breeze.png")}}) {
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
        QStringLiteral("narrow-window.png")));
    results << QStringLiteral("narrow-window: %1").arg(narrow ? "pass" : "fail");
    failures += !narrow;
    window->resize(priorSize);
    ct::SplashScreen splashPreview(QApplication::applicationVersion());
    splashPreview.setProgress(68, QCoreApplication::translate("CtStudio", "Restoring workspace layout and images..."));
    const bool splashSaved = splashPreview.grab().save(
        QDir(directory).filePath(QStringLiteral("splash.png")));
    results << QStringLiteral("splash: %1").arg(splashSaved ? "pass" : "fail");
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
    parser.process(application);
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

    advanceSplash(28, QCoreApplication::translate("CtStudio", "Initializing dual-source/dual-detector & safety interlock services..."));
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
    const auto imageBase = takingSnapshot ? parser.value(snapshotOption) :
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
    if (!takingSnapshot) {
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
    {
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

    advanceSplash(48, QCoreApplication::translate("CtStudio", "Building multi-view dockable workbench..."));
    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);

    advanceSplash(60, QCoreApplication::translate("CtStudio", "Registering image, device, and log modules..."));
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell, &runtime);
    ct::LogModule logs(shell, &runtime);
    ct::SettingsModule settings(shell, &runtime);
    const std::array<workbench::IWorkbenchModule *, 4> modules{
        &images, &devices, &logs, &settings};
    for (auto *module : modules) {
        if (!shell.registerModule(*module)) {
            if (splash) splash->close();
            QMessageBox::critical(nullptr, QCoreApplication::translate("CtStudio", "Module Registration Failed"),
                QCoreApplication::translate("CtStudio", "Unable to register module: %1").arg(module->moduleId()));
            return 2;
        }
    }
    if (!images.registered() || !devices.registered() ||
        !logs.registered() || !settings.registered()) {
        if (splash) splash->close();
        QMessageBox::critical(nullptr, QCoreApplication::translate("CtStudio", "Module Registration Failed"),
                              QCoreApplication::translate("CtStudio", "CTStudio modules contain duplicate command or panel IDs."));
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
        trayIcon->setToolTip(QCoreApplication::translate("CtStudio", "CTStudio Industrial X-Ray & CT Workstation"));
        trayMenu = std::make_unique<QMenu>();
        trayMenu->addAction(QCoreApplication::translate("CtStudio", "Show Main Window"), restoreFromTray);
        trayMenu->addAction(QCoreApplication::translate("CtStudio", "Hide to Tray"), [&shell]() {
            if (auto *w = shell.window()) w->hide();
        });
        trayMenu->addSeparator();
        trayMenu->addAction(QCoreApplication::translate("CtStudio", "Exit Application"), requestFullQuit);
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
    ct::acq::ImageSaveService::instance().configure(ct::AppSettings::instance().captureOptions().cacheGiB);
    std::atomic<bool> shutdownVerified{false};
    std::atomic<bool> shutdownInFlight{false};
    std::atomic<bool> exitPrecheckInFlight{false};
    std::atomic<bool> hwShutdownDone{false};
    std::atomic<bool> rtShutdownDone{false};
    std::thread shutdownWorker;

    shell.setCloseHandler([&shell, &images, &runtime, &devices, takingSnapshot,
                           &trayIcon, &explicitQuitRequested, &trayNoticeShown,
                           &shutdownVerified, &shutdownInFlight, &exitPrecheckInFlight,
                           &hwShutdownDone, &rtShutdownDone, &shutdownWorker]() {
        const auto &preferences = ct::AppSettings::instance();
        if (takingSnapshot || shutdownVerified.load()) {
            if (!takingSnapshot && preferences.autoSaveLayoutOnClose()) {
                QString error;
                if (!shell.saveLayout(&error))
                    QMessageBox::warning(shell.window(), QCoreApplication::translate("CtStudio", "Failed to Save Layout"), error);
            }
            if (!takingSnapshot) {
                QTimer::singleShot(0, qApp, &QCoreApplication::quit);
            }
            return true;
        }
        if (shutdownInFlight.load() || exitPrecheckInFlight.load()) return false;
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
        if (shutdownInFlight.load() || exitPrecheckInFlight.load()) {
            return false;
        }

        const bool wasRunning = runtime.acquisition().isRunningOrPaused();
        if (wasRunning) {
            const auto ans = QMessageBox::question(
                shell.window(),
                QCoreApplication::translate("CtStudio", "Confirm Exit During Acquisition"),
                QCoreApplication::translate("CtStudio", "An acquisition task is currently running or paused.\n"
                               "Exiting will safely abort the task, shut down both X-ray sources, and stop all motion axes.\n"
                               "Continue exiting?"));
            if (ans != QMessageBox::Yes) {
                explicitQuitRequested = false;
                return false;
            }
        } else if (!ct::acq::ImageSaveService::instance().stats().tasks && preferences.confirmExit() && !images.hasDirtyDocuments() &&
                   QMessageBox::question(shell.window(), QCoreApplication::translate("CtStudio", "Exit CTStudio"),
                       QCoreApplication::translate("CtStudio", "Are you sure you want to exit CTStudio?")) != QMessageBox::Yes) {
            explicitQuitRequested = false;
            return false;
        }

        exitPrecheckInFlight = true;
        QPointer<QWidget> winGuard(shell.window());
        shell.requestClosePrecheck(
            shell.documentIds(),
            workbench::DocumentCloseReason::ApplicationExit,
            [&shell, &images, &runtime, &devices, wasRunning, winGuard,
             &explicitQuitRequested, &shutdownVerified, &shutdownInFlight,
             &exitPrecheckInFlight, &hwShutdownDone, &rtShutdownDone,
             &shutdownWorker](bool proceed) {
                exitPrecheckInFlight = false;
                if (!proceed) {
                    // User canceled or save failed: reset explicitQuitRequested and abort exit!
                    explicitQuitRequested = false;
                    return;
                }
                if(wasRunning)runtime.acquisition().requestStopOrAbort("Operator closed CTStudio");
                bool discard=false;
                exitPrecheckInFlight=true;
                const bool drained=drainSaveQueue(winGuard,runtime,discard);
                exitPrecheckInFlight=false;
                if(!drained){explicitQuitRequested=false;return;}
                if(discard)ct::acq::ImageSaveService::instance().discardOnExit();
                // Discard transient unsaved Memory/LiveStream windows so layout.json does not persist ghost tabs
                images.discardTransientMemoryDocumentsForExit();

                shutdownInFlight = true;
                hwShutdownDone = false;
                rtShutdownDone = false;
                if (winGuard) winGuard->setEnabled(false);
                shell.showStatusMessage(
                    QCoreApplication::translate("CtStudio", "Safely stopping acquisition, confirming dual-source beam off, and draining image tasks..."),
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
                            QCoreApplication::translate("CtStudio", "Field Hardware Safety Alert"),
                            QCoreApplication::translate("CtStudio", "Unable to verify via hardware feedback that both sources are beam-off and all motion axes are stopped!\n"
                                           "Unsafe exit is blocked. Inspect hardware E-Stop, safety interlocks, and HV cabinet immediately!\n\n"
                                           "Beam-off status: %1\nMotion status: %2")
                                .arg(hwOffRes->ok() ? QCoreApplication::translate("CtStudio", "Confirmed OFF")
                                                    : QString::fromUtf8(hwOffRes->error.message.c_str()),
                                     hwStopRes->ok() ? QCoreApplication::translate("CtStudio", "Confirmed Stopped")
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
                shutdownWorker = std::thread([&runtime, &devices, &hwShutdownDone, hwOffRes, hwStopRes,
                                              wasRunning, winGuard, tryFinalizeShutdown]() {
                    if (runtime.detectorDirect().isActive()) {
                        (void)runtime.detectorDirect().stopCapture("Operator closed CTStudio");
                        (void)runtime.detectorDirect().waitUntilIdle(std::chrono::milliseconds(3000));
                    }
                    if (runtime.d4343().snapshot().calibrating) {
                        (void)runtime.devices().cancelDetectorCalibration(ct::acq::DetectorId::D4343);
                    }
                    if (runtime.s300().snapshot().maintenanceActive) {
                        (void)runtime.devices().cancelSourceMaintenance(ct::acq::SourceId::S300);
                    }
                    if (wasRunning) {
                        runtime.acquisition().requestStopOrAbort("Operator closed CTStudio");
                        runtime.acquisition().waitForCurrentRun(std::chrono::milliseconds(5000));
                    }
                    *hwOffRes = runtime.devices().manualXRayOffAll();
                    *hwStopRes = runtime.devices().stopAllMotion();
                    devices.prepareForShutdown();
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

    advanceSplash(72, QCoreApplication::translate("CtStudio", "Restoring workspace layout and images..."));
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
    if (takingSnapshot) {
        result = snapshot(shell, images, devices, runtime,
                          parser.value(snapshotOption));
    } else {
        const QString instanceLockPath =
            QDir(dataDirectory).filePath(QStringLiteral("ctstudio-hw-instance.lock"));
        (void)devices.tryAcquireHardwareInstanceLock(instanceLockPath);
        QTimer::singleShot(150, shell.window(), [&devices, instanceLockPath]() {
            (void)devices.triggerStartupAutoConnectAll(instanceLockPath);
        });
        result = application.exec();
    }
    if (shutdownWorker.joinable()) {
        shutdownWorker.join();
    }
    shell.notifications().setExternalTrayIcon(nullptr);
    trayIcon.reset();
    trayMenu.reset();
    ct::imaging::ImageProcessingRuntime::instance().shutdownBlocking();
    ct::plugins::PluginManager::instance().unloadAll(&runtime.devices());
    ct::NotificationManager::instance().shutdown();
    return result;
}
