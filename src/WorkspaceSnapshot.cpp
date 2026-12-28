#include "CtModules.h"
#include "modules/ModuleHelpers.h"
#include "processing/CvQtBridge.h"
#include "processing/MetrologyFramework.h"
#include "ui/dialogs/ImageToolDialogs.h"
#include "ui/dialogs/SettingsDialog.h"
#include "ui/dialogs/UserManualDialog.h"
#include "ui/theme/ThemeManager.h"
#include "ui/windows/ImageWindow.h"
#include "ui/windows/SplashScreen.h"
#include <workbench/CommandRegistry.h>
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QKeyEvent>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QScrollBar>
#include <QTextBrowser>
#include <QTimer>

int ct::snapshotWorkspace(workbench::WorkbenchShell &shell, ct::ImageModule &images,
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
