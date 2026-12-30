#include <gtest/gtest.h>

#include "AppSettings.h"
#include "CtModules.h"
#include "i18n/TranslatorLoader.h"
#include "modules/ModuleHelpers.h"
#include "acquisition/AcquisitionRuntime.h"
#include "processing/CvQtBridge.h"
#include "processing/MetrologyFramework.h"
#include "ui/components/ImageCanvas.h"
#include "ui/components/SafetyStatusBanner.h"
#include "ui/dialogs/BatchStudio.h"
#include "ui/dialogs/HelicalReconPreviewWidgets.h"
#include "ui/dialogs/HelicalReconStudio.h"
#include "ui/dialogs/HelicalReconStudioInternal.h"
#include "processing/recon/ReconSessionTypes.h"
#include "processing/recon/ReconSessionCheckpoint.h"
#include "processing/recon/ReconSessionExportBridge.h"
#include "processing/recon/ReconSessionPreview.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalProjectionCache.h"
#include "processing/recon/LeapReconBackend.h"
#include "io/CtImageCodec.h"
#include <QCryptographicHash>
#include <QThread>
#include "ui/dialogs/ImageToolDialogs.h"
#include "ui/dialogs/LoginDialog.h"
#include "ui/dialogs/SettingsDialog.h"
#include "ui/dialogs/Varex4343Dialog.h"
#include "ui/dialogs/XRayWorXDialog.h"
#include "security/UserAuthService.h"
#include "ui/layouts/WorkspaceLayout.h"
#include "plugins/PluginManager.h"
#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"
#include "ui/windows/ImageWindow.h"
#include "ui/windows/SplashScreen.h"

#include <DockManager.h>
#include <workbench/CommandRegistry.h>
#include <workbench/DocumentHost.h>
#include <workbench/Services.h>
#include <workbench/WorkbenchShell.h>

#include <QApplication>
#include <QColor>
#include <QDir>
#include <QElapsedTimer>
#include <QImage>
#include <QPixmap>
#include <QScopeGuard>
#include <QTimer>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QPushButton>
#include <QLineEdit>
#include <QVBoxLayout>
#include <QRegularExpression>
#include <QTableWidget>
#include <QHeaderView>
#include <QToolBar>
#include <QListWidget>
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QLabel>
#include <QRadioButton>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include "ui/dialogs/RawImportDialog.h"
#include "ui/dialogs/AdvancedImageDialogs.h"
#include "ui/dialogs/DisplayAnalysisDialogs.h"
#include "ui/dialogs/ImageSaveDialog.h"
#include "ui/dialogs/UnsavedDocumentsDialog.h"
#include <QToolButton>
#include <QFile>
#include <QJsonDocument>
#include <QMouseEvent>
#include <QOpenGLWidget>
#include <QJsonObject>
#include <DockWidget.h>
#include <DockAreaWidget.h>
#include <DockSplitter.h>
#include <DockAreaTitleBar.h>
#include <workbench/DockFocusFrame.h>
#include <DockWidgetTab.h>
#include <AutoHideTab.h>
#include <AutoHideDockContainer.h>
#include <QKeyEvent>
#include <QMenu>
#include <QCompleter>
#include <workbench/CommandSearch.h>
#include "ui/components/UiPrimitives.h"
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QRadioButton>
#include <QSpinBox>
#include <QTabWidget>

#include <cmath>
#include <filesystem>

namespace {

double meanLuminance(const QImage &img) {
    if (img.isNull() || img.width() == 0 || img.height() == 0) return -1.0;
    const QImage rgb = img.convertToFormat(QImage::Format_RGB32);
    double sum = 0.0;
    const int stepX = std::max(1, rgb.width() / 160);
    const int stepY = std::max(1, rgb.height() / 120);
    std::size_t count = 0;
    for (int y = 0; y < rgb.height(); y += stepY) {
        const auto *line = reinterpret_cast<const QRgb *>(rgb.constScanLine(y));
        for (int x = 0; x < rgb.width(); x += stepX) {
            const QRgb c = line[x];
            sum += 0.2126 * qRed(c) + 0.7152 * qGreen(c) + 0.0722 * qBlue(c);
            ++count;
        }
    }
    return count > 0 ? sum / static_cast<double>(count) : -1.0;
}

double imageDiffRatio(const QImage &a, const QImage &b) {
    if (a.size() != b.size() || a.isNull()) return 1.0;
    const QImage ra = a.convertToFormat(QImage::Format_RGB32);
    const QImage rb = b.convertToFormat(QImage::Format_RGB32);
    std::size_t diff = 0;
    std::size_t total = 0;
    for (int y = 0; y < ra.height(); y += 4) {
        const auto *la = reinterpret_cast<const QRgb *>(ra.constScanLine(y));
        const auto *lb = reinterpret_cast<const QRgb *>(rb.constScanLine(y));
        for (int x = 0; x < ra.width(); x += 4) {
            if (std::abs(qRed(la[x]) - qRed(lb[x])) +
                std::abs(qGreen(la[x]) - qGreen(lb[x])) +
                std::abs(qBlue(la[x]) - qBlue(lb[x])) > 18) {
                ++diff;
            }
            ++total;
        }
    }
    return total > 0 ? static_cast<double>(diff) / static_cast<double>(total) : 0.0;
}

QString visualOutputDir() {
    const QByteArray env = qgetenv("CTSTUDIO_VISUAL_OUT");
    if (!env.isEmpty()) {
        const QString p = QString::fromUtf8(env);
        QDir().mkpath(p);
        return p;
    }
    const QString fallback = QDir::temp().filePath(QStringLiteral("ctstudio_visual_test"));
    QDir().mkpath(fallback);
    return fallback;
}

void pumpEvents(int ms = 40) {
    QApplication::processEvents();
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
    QApplication::processEvents();
}

} // namespace

TEST(CtVisual, DesignTokensAndExternalQssLoadedCleanly) {
    auto &tm = ct::ui::ThemeManager::instance();
    EXPECT_TRUE(tm.tokensLoadedFromJson());
    QFile tokenFile(QStringLiteral(":/ct/design/design-tokens.json"));
    ASSERT_TRUE(tokenFile.open(QIODevice::ReadOnly));
    const auto root = QJsonDocument::fromJson(tokenFile.readAll()).object();
    const auto palettes = root.value(QStringLiteral("themes")).toObject();
    for (const QString &name : {QStringLiteral("dark"), QStringLiteral("light"),
                               QStringLiteral("cool_breeze"), QStringLiteral("high_contrast")}) {
        const auto p = palettes.value(name).toObject();
        for (const auto *role : {"shellBg", "panelBg", "canvasBg", "commandBg", "floatingBg",
             "controlBg", "textPrimary", "actionBg", "actionHover", "actionPressed", "actionText",
             "selectionBg", "focus", "stopBg", "bannerWarnBg", "danger", "warn", "ok"})
            EXPECT_TRUE(QColor(p.value(QLatin1String(role)).toString()).isValid()) << role;
    }

    for (const int mode : {1, 2, 3}) {
        tm.applyAppearance(mode);
        const QString mainQss = tm.styleSheet();
        const QString dockQss = tm.dockStyleSheet();
        const QString ribbonQss = tm.ribbonStyleSheet();

        EXPECT_GT(mainQss.size(), 2000);
        EXPECT_GT(dockQss.size(), 500);
        EXPECT_GT(ribbonQss.size(), 500);

        // Verify zero unsubstituted @TOKEN placeholders remain in compiled QSS
        EXPECT_FALSE(mainQss.contains(QStringLiteral("@SHELL_BG")));
        EXPECT_FALSE(mainQss.contains(QStringLiteral("@ACCENT")));
        EXPECT_FALSE(mainQss.contains(QStringLiteral("@CTRL_H")));
        EXPECT_FALSE(dockQss.contains(QStringLiteral("@PANEL_BG")));
        EXPECT_FALSE(ribbonQss.contains(QStringLiteral("@TEXT_PRI")));
    }

    tm.applyAppearance(2);
    EXPECT_EQ(tm.activeThemeKey(), QStringLiteral("dark"));
    EXPECT_TRUE(tm.isDark());

    tm.applyAppearance(1);
    EXPECT_EQ(tm.activeThemeKey(), QStringLiteral("light"));
    EXPECT_FALSE(tm.isDark());

    tm.applyAppearance(3);
    EXPECT_EQ(tm.activeThemeKey(), QStringLiteral("cool_breeze"));
    EXPECT_TRUE(tm.isDark());
}

TEST(CtVisual, CaptureAndValidateAllThemesAndWindows) {
    auto &tm = ct::ui::ThemeManager::instance();
    tm.applyAppearance(2);

    const QString outDir = visualOutputDir();
    const auto projDir = std::filesystem::path(outDir.toStdWString()) / L"_visual_proj";
    std::error_code ec;
    std::filesystem::remove_all(projDir, ec);

    ct::acq::RuntimeOptions opts;
    opts.projectRoot = projDir;
    ct::acq::AcquisitionRuntime runtime(opts);

    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);

    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell, &runtime);
    ct::LogModule logs(shell, &runtime);
    ct::SettingsModule settings(shell, &runtime);
    ASSERT_TRUE(shell.registerModule(images));
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(logs));
    ASSERT_TRUE(shell.registerModule(settings));
    shell.setFrameworkSettingsCommandVisible(false);

    shell.window()->showMaximized();
    pumpEvents(120);
    shell.applyInitialPanelSizes();
    pumpEvents(80);

    // Open a sample image and attach sample metrology overlays
    QString docId;
    ASSERT_TRUE(images.openSample(0, &docId));
    shell.activateDocument(docId);
    shell.setCurrentPage(QStringLiteral("测量"));
    pumpEvents(60);

    if (auto *win = images.activeImage()) {
        auto *cv = win->canvas();
        cv->fitToWindow();
        const QSize sz = cv->imageSize();
        const double w = std::max(1, sz.width());
        const double h = std::max(1, sz.height());
        const cv::Mat mat = ct::proc::qImageToCvMatCopy(cv->workingImage());
        ct::proc::MeasurementItem line;
        line.id = cv->allocateMeasurementId();
        line.kind = ct::proc::MeasurementKind::Line;
        line.autoEdgeEnabled = true;
        line.points = {QPointF(w * 0.25, h * 0.48), QPointF(w * 0.75, h * 0.48)};
        ct::proc::recomputeMeasurement(line, mat, cv->edgeDetectOptions());
        cv->addMeasurementDirect(std::move(line));
    }
    pumpEvents(60);

    auto *toolbar = shell.window()->findChild<QToolBar *>(QStringLiteral("ImageToolbar"));
    ASSERT_NE(toolbar, nullptr);
    for (auto *button : toolbar->findChildren<QToolButton *>(QString(), Qt::FindDirectChildrenOnly)) {
        if (!button->isVisible() || button->objectName() == QStringLiteral("qt_toolbar_ext_button")) continue;
        const int top = button->y(), bottom = toolbar->height() - 1 - button->geometry().bottom();
        EXPECT_LE(std::abs(top - bottom), 1) << "top=" << top << " bottom=" << bottom << " toolbar=" << toolbar->height() << " button=" << button->height();
        EXPECT_GE(button->height(), tm.metrics().imageButtonSize);
    }

    // 1. Capture & validate VS 2026 Dark theme
    tm.applyAppearance(2);
    pumpEvents(80);
    const QImage darkImg = shell.window()->grab().toImage();
    ASSERT_TRUE(darkImg.save(QDir(outDir).filePath(QStringLiteral("01-dark-workspace.png"))));
    const double darkLum = meanLuminance(darkImg);
    EXPECT_GT(darkLum, 8.0);
    EXPECT_LT(darkLum, 110.0);

    // 2. Capture & validate VS 2026 Light theme
    tm.applyAppearance(1);
    pumpEvents(80);
    const QImage lightImg = shell.window()->grab().toImage();
    ASSERT_TRUE(lightImg.save(QDir(outDir).filePath(QStringLiteral("02-light-workspace.png"))));
    const double lightLum = meanLuminance(lightImg);
    EXPECT_GT(lightLum, 115.0);
    EXPECT_GT(imageDiffRatio(darkImg, lightImg), 0.25);

    // 3. Capture & validate Cool Breeze theme
    tm.applyAppearance(3);
    pumpEvents(80);
    const QImage coolImg = shell.window()->grab().toImage();
    ASSERT_TRUE(coolImg.save(QDir(outDir).filePath(QStringLiteral("03-coolbreeze-workspace.png"))));
    const double coolLum = meanLuminance(coolImg);
    EXPECT_GT(coolLum, 10.0);
    EXPECT_LT(coolLum, 120.0);
    EXPECT_GT(imageDiffRatio(darkImg, coolImg), 0.10);

    // Return to Dark for dialog & splash captures
    tm.applyAppearance(2);
    pumpEvents(60);

    // 4. Floating Filter Parameter Dialog + New Studio Dialogs
    shell.setCurrentPage(QStringLiteral("增强与校准"));
    images.openFilterDialog(QStringLiteral("denoise.bm3d"));
    pumpEvents(60);
    ASSERT_NE(images.filterDialog(), nullptr);
    const QImage filterImg = images.filterDialog()->grab().toImage();
    ASSERT_TRUE(filterImg.save(QDir(outDir).filePath(QStringLiteral("04-filter-dialog.png"))));
    EXPECT_GT(filterImg.width(), 240);
    EXPECT_GT(filterImg.height(), 160);
    EXPECT_GT(meanLuminance(filterImg), 10.0);
    shell.setPanelVisible(QStringLiteral("tool.filter"), false);

    // Capture new interactive dockable studio panels for visual inspection
    images.openWindowLevelHistogramDialog();
    pumpEvents(50);
    ASSERT_NE(images.windowLevelDialog(), nullptr);
    ASSERT_TRUE(images.windowLevelDialog()->grab().save(
        QDir(outDir).filePath(QStringLiteral("dialog-wl-histogram.png"))));
    shell.setPanelVisible(QStringLiteral("tool.wl_hist"), false);

    images.openLineProfileDialog();
    pumpEvents(50);
    ASSERT_NE(images.lineProfileDialog(), nullptr);
    ASSERT_TRUE(images.lineProfileDialog()->grab().save(
        QDir(outDir).filePath(QStringLiteral("dialog-line-profile.png"))));
    shell.setPanelVisible(QStringLiteral("tool.line_profile"), false);

    images.openCalibrationDialog(0);
    pumpEvents(50);
    ASSERT_NE(images.calibrationDialog(), nullptr);
    ASSERT_TRUE(images.calibrationDialog()->grab().save(
        QDir(outDir).filePath(QStringLiteral("dialog-calibration.png"))));
    shell.setPanelVisible(QStringLiteral("tool.calibration"), false);

    images.openFftFilterDialog();
    pumpEvents(50);
    ASSERT_NE(images.fftDialog(), nullptr);
    ASSERT_TRUE(images.fftDialog()->grab().save(
        QDir(outDir).filePath(QStringLiteral("dialog-fft-spectrum.png"))));
    shell.setPanelVisible(QStringLiteral("tool.fft"), false);

    images.openPresetRecipeDialog();
    pumpEvents(50);
    ASSERT_NE(images.presetRecipeDialog(), nullptr);
    ASSERT_TRUE(images.presetRecipeDialog()->grab().save(
        QDir(outDir).filePath(QStringLiteral("dialog-preset-recipes.png"))));
    shell.setPanelVisible(QStringLiteral("tool.presets"), false);

    images.openMultiImageStudioDialog(0);
    pumpEvents(50);
    ASSERT_NE(images.multiImageDialog(), nullptr);
    ASSERT_TRUE(images.multiImageDialog()->grab().save(
        QDir(outDir).filePath(QStringLiteral("dialog-multi-image.png"))));
    shell.setPanelVisible(QStringLiteral("tool.multi_image"), false);

    // Verify Light theme rendering of custom painted plot panels as well
    tm.applyAppearance(1);
    pumpEvents(60);
    images.openWindowLevelHistogramDialog();
    pumpEvents(50);
    ASSERT_TRUE(images.windowLevelDialog()->grab().save(
        QDir(outDir).filePath(QStringLiteral("dialog-wl-histogram-light.png"))));
    shell.setPanelVisible(QStringLiteral("tool.wl_hist"), false);

    images.openFftFilterDialog();
    pumpEvents(50);
    ASSERT_TRUE(images.fftDialog()->grab().save(
        QDir(outDir).filePath(QStringLiteral("dialog-fft-spectrum-light.png"))));
    shell.setPanelVisible(QStringLiteral("tool.fft"), false);
    tm.applyAppearance(2);
    pumpEvents(60);

    // 5. Settings Dialog
    ct::SettingsDialog dlg(shell.window(), &runtime, &shell.commands());
    dlg.show();
    pumpEvents(60);
    const QImage settingsImg = dlg.grab().toImage();
    ASSERT_TRUE(settingsImg.save(QDir(outDir).filePath(QStringLiteral("05-settings-dialog.png"))));
    EXPECT_GT(settingsImg.width(), 500);
    EXPECT_GT(settingsImg.height(), 350);
    EXPECT_GT(meanLuminance(settingsImg), 10.0);
    if (auto *nav = dlg.findChild<QListWidget *>()) {
        for (int i = 0; i < nav->count(); ++i) {
            nav->setCurrentRow(i); pumpEvents(30);
            ASSERT_TRUE(dlg.grab().save(QDir(outDir).filePath(QStringLiteral("settings-%1.png").arg(i))));
        }
    }
    dlg.close();
    ct::RawImportDialog raw(QDir(outDir).filePath(QStringLiteral("preview.raw")), shell.window());
    raw.show(); pumpEvents(30);
    ASSERT_TRUE(raw.grab().save(QDir(outDir).filePath(QStringLiteral("raw-import.png"))));
    raw.close();
    ct::ImageSaveDialog save(QDir(outDir).filePath(QStringLiteral("preview.png")), {}, shell.window());
    save.show(); pumpEvents(30);
    ASSERT_TRUE(save.grab().save(QDir(outDir).filePath(QStringLiteral("image-save.png"))));
    save.close();

    // 5b. Phase 5 UnsavedDocumentsDialog (Dark & Light) and dirty '*' + frozen snapshot tab bar
    {
        std::vector<ct::UnsavedDocumentEntry> entries;
        entries.push_back({
            QStringLiteral("doc-1"),
            QStringLiteral("示例: 工业件截面 16-bit"),
            QStringLiteral("导入/示例图像"),
            QStringLiteral("已执行 2 次像素处理（高斯滤波、USM 锐化），尚未无损保存"),
            true
        });
        entries.push_back({
            QStringLiteral("doc-2"),
            QStringLiteral("实时采集 · 快照 #1"),
            QStringLiteral("冻结快照/内存图"),
            QStringLiteral("源自实时流 1536×1536 16-bit 冻结快照，尚未保存"),
            true
        });

        tm.applyAppearance(2);
        pumpEvents(40);
        ct::UnsavedDocumentsDialog unsavedDark(
            entries,
            QStringLiteral("关闭前保存未保存修改"),
            QStringLiteral("以下 2 个文档包含未保存的像素处理结果或冻结快照，勾选需要保存的项："),
            shell.window());
        unsavedDark.show();
        pumpEvents(60);
        const QImage unsavedDarkImg = unsavedDark.grab().toImage();
        ASSERT_TRUE(unsavedDarkImg.save(QDir(outDir).filePath(QStringLiteral("unsaved-dialog-dark.png"))));
        EXPECT_GT(unsavedDarkImg.width(), 440);
        EXPECT_GT(unsavedDarkImg.height(), 220);
        EXPECT_LT(meanLuminance(unsavedDarkImg), 110.0);
        unsavedDark.close();

        tm.applyAppearance(1);
        pumpEvents(40);
        ct::UnsavedDocumentsDialog unsavedLight(
            entries,
            QStringLiteral("关闭前保存未保存修改"),
            QStringLiteral("以下 2 个文档包含未保存的像素处理结果或冻结快照，勾选需要保存的项："),
            shell.window());
        unsavedLight.show();
        pumpEvents(60);
        const QImage unsavedLightImg = unsavedLight.grab().toImage();
        ASSERT_TRUE(unsavedLightImg.save(QDir(outDir).filePath(QStringLiteral("unsaved-dialog-light.png"))));
        EXPECT_GT(meanLuminance(unsavedLightImg), 140.0);
        unsavedLight.close();

        // Capture workspace with a dirty '*' frozen-snapshot tab in Dark & Light
        QImage snapImg(256, 256, QImage::Format_Grayscale16);
        snapImg.fill(30000);
        const QString snapId = images.openInMemoryResultImage(
            snapImg, QStringLiteral("实时采集 · 快照 #1"),
            QStringLiteral("冻结快照 · 256×256 16-bit"));
        ASSERT_FALSE(snapId.isEmpty());
        shell.activateDocument(snapId);
        tm.applyAppearance(2);
        pumpEvents(60);
        ASSERT_TRUE(shell.window()->grab().save(
            QDir(outDir).filePath(QStringLiteral("workspace-dirty-snapshot-dark.png"))));
        tm.applyAppearance(1);
        pumpEvents(60);
        ASSERT_TRUE(shell.window()->grab().save(
            QDir(outDir).filePath(QStringLiteral("workspace-dirty-snapshot-light.png"))));
        tm.applyAppearance(2);
        pumpEvents(40);

        images.onUnsavedPromptOverride = [](const std::vector<ct::UnsavedDocumentEntry> &,
                                            workbench::DocumentCloseReason) {
            ct::UnsavedPromptResult r;
            r.action = ct::UnsavedPromptAction::DiscardAll;
            return r;
        };
        QEventLoop closeSnapLoop;
        bool snapClosed = false;
        shell.closeDocument(snapId, [&](bool) {
            snapClosed = true;
            closeSnapLoop.quit();
        });
        if (!snapClosed) {
            closeSnapLoop.exec();
        }
        images.onUnsavedPromptOverride = nullptr;
        shell.activateDocument(docId);
        pumpEvents(40);
    }

    // 6. SplashScreen (must have solid painted background, never hollow/blank)
    ct::SplashScreen splash(QStringLiteral("1.0.0"));
    splash.show();
    splash.setProgress(65, QStringLiteral("正在初始化工业成像工作台…"));
    pumpEvents(60);
    const QImage splashImg = splash.grab().toImage();
    ASSERT_TRUE(splashImg.save(QDir(outDir).filePath(QStringLiteral("06-splash-screen.png"))));
    EXPECT_GT(splashImg.width(), 300);
    EXPECT_GT(splashImg.height(), 180);
    const QColor centerPx = splashImg.pixelColor(splashImg.width() / 2, splashImg.height() / 2);
    EXPECT_GT(centerPx.alpha(), 240);
    EXPECT_GT(meanLuminance(splashImg), 12.0);
    splash.close();

    // 7. Capture maximized enhance, restore & device Ribbon pages using stable pageIds
    tm.applyAppearance(2);
    shell.setCurrentPageById(QString::fromLatin1(ct::pages::kEnhance));
    pumpEvents(80);
    ASSERT_TRUE(shell.window()->grab().toImage().save(
        QDir(outDir).filePath(QStringLiteral("07-dark-imgproc-maximized.png"))));

    shell.setCurrentPageById(QString::fromLatin1(ct::pages::kRestore));
    pumpEvents(80);
    ASSERT_TRUE(shell.window()->grab().toImage().save(
        QDir(outDir).filePath(QStringLiteral("07b-dark-advanced-maximized.png"))));

    shell.setCurrentPageById(QString::fromLatin1(ct::pages::kDevice));
    pumpEvents(80);
    ASSERT_TRUE(shell.window()->grab().toImage().save(
        QDir(outDir).filePath(QStringLiteral("08-dark-device-maximized.png"))));

    for (const QString &pageId : shell.pageIds()) {
        ASSERT_TRUE(shell.setCurrentPageById(pageId)); pumpEvents(40);
        ASSERT_TRUE(shell.window()->grab().save(QDir(outDir).filePath(QStringLiteral("page-") + pageId + QStringLiteral(".png"))));
    }
    shell.setCurrentPageById(QString::fromLatin1(ct::pages::kDevice));

    for (const auto *id : {"panel.source", "panel.detector", "panel.motion", "panel.scan"}) {
        ASSERT_TRUE(shell.setPanelVisible(QString::fromLatin1(id), true)); pumpEvents(30);
        auto *dock = shell.window()->findChild<ads::CDockWidget *>(QString::fromLatin1(id));
        ASSERT_NE(dock, nullptr); dock->setAsCurrentTab(); pumpEvents(40);
        ASSERT_TRUE(dock->grab().save(QDir(outDir).filePath(QString::fromLatin1(id) + QStringLiteral(".png"))));
    }
    // 8. Responsive narrow window layout (960x600)
    shell.window()->showNormal();
    shell.window()->resize(960, 600);
    pumpEvents(80);
    const QImage narrowImg = shell.window()->grab().toImage();
    ASSERT_TRUE(narrowImg.save(QDir(outDir).filePath(QStringLiteral("09-narrow-960x600.png"))));
    EXPECT_EQ(shell.window()->width(), 960);
    EXPECT_EQ(shell.window()->height(), 600);

    for (const QSize size : {QSize(1280,720), QSize(1600,1000)}) {
        shell.window()->resize(size); pumpEvents(80);
        if (auto *image = images.activeImage()) EXPECT_GE(image->width(), 240);
        ASSERT_TRUE(shell.window()->grab().save(QDir(outDir).filePath(
            QStringLiteral("workspace-%1x%2.png").arg(size.width()).arg(size.height()))));
    }
    auto &prefs = ct::AppSettings::instance();
    prefs.setHighContrast(true); tm.refreshAppearance(); pumpEvents(80);
    ASSERT_TRUE(shell.window()->grab().save(QDir(outDir).filePath(QStringLiteral("high-contrast.png"))));
    prefs.setHighContrast(false); prefs.setFontScale(150); tm.refreshAppearance(); pumpEvents(80);
    ASSERT_TRUE(shell.window()->grab().save(QDir(outDir).filePath(QStringLiteral("font-150.png"))));
    ct::SettingsDialog largeSettings(shell.window(), &runtime);
    largeSettings.show(); pumpEvents(80);
    ASSERT_TRUE(largeSettings.grab().save(QDir(outDir).filePath(QStringLiteral("settings-font-150.png"))));
    largeSettings.close();
    prefs.setFontScale(100); tm.refreshAppearance();
    shell.floatDocument(docId); pumpEvents(80);
    if (auto *image = images.activeImage()) {
        ASSERT_TRUE(image->window()->grab().save(QDir(outDir).filePath(QStringLiteral("floating.png"))));
    }
    shell.dockDocument(docId); pumpEvents(40);
    shell.window()->showMaximized();
    QString second, third, fourth;
    ASSERT_TRUE(images.openSample(1, &second));
    ASSERT_TRUE(shell.splitDocumentRelative(second, docId, Qt::Horizontal));
    ASSERT_TRUE(images.openSample(2, &third));
    ASSERT_TRUE(shell.splitDocumentRelative(third, docId, Qt::Vertical));
    ASSERT_TRUE(images.openSample(3, &fourth));
    ASSERT_TRUE(shell.splitDocumentRelative(fourth, second, Qt::Vertical));
    pumpEvents(80);
    ASSERT_TRUE(shell.window()->grab().save(QDir(outDir).filePath(QStringLiteral("four-images.png"))));
    shell.window()->close();
    std::filesystem::remove_all(projDir, ec);
}


TEST(CtVisual, SemanticColorsStatesAndGeometry) {
    auto &settings = ct::AppSettings::instance();
    auto &tm = ct::ui::ThemeManager::instance();
    auto luminance = [](QColor c) {
        auto channel = [](double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
        return .2126 * channel(c.redF()) + .7152 * channel(c.greenF()) + .0722 * channel(c.blueF());
    };
    for (int theme : {1, 2, 3, 4}) {
        settings.setHighContrast(theme == 4);
        tm.applyAppearance(theme == 4 ? 2 : theme);
        const auto t = tm.tokens();
        for (QColor fill : {t.action, t.actionHover, t.actionPressed}) {
            const double a = luminance(fill), b = luminance(t.actionText);
            EXPECT_GE((std::max(a, b) + .05) / (std::min(a, b) + .05), 4.5);
        }
        EXPECT_FALSE(tm.styleSheet().contains(QRegularExpression(QStringLiteral("@[A-Z_]+"))));
        QWidget controls;
        auto *layout = new QVBoxLayout(&controls);
        ct::ui::bindStandardLayout(layout);
        for (const auto *role : {"primary", "secondary", "stop"}) {
            auto *button = new QPushButton(QStringLiteral("中文操作按钮"), &controls);
            button->setProperty("variant", QString::fromLatin1(role));
            layout->addWidget(button);
            auto *disabled = new QPushButton(QStringLiteral("禁用操作按钮"), &controls);
            disabled->setProperty("variant", QString::fromLatin1(role));
            disabled->setEnabled(false);
            layout->addWidget(disabled);
        }
        auto *field = new QLineEdit(QStringLiteral("输入内容"), &controls);
        layout->addWidget(field);
        auto *error = new QLineEdit(QStringLiteral("无效值：请检查输入"), &controls);
        error->setProperty("validationState", QStringLiteral("error"));
        layout->addWidget(error);
        controls.show(); pumpEvents();
        const auto buttons = controls.findChildren<QPushButton *>();
        for (auto *button : buttons) {
            EXPECT_GE(button->height(), tm.metrics().controlHeight);
            EXPECT_GE(button->height(), button->fontMetrics().height() + 4);
            if (!button->isEnabled()) {
                // Pixel away from text and border must be the disabled surface, even for variants.
                const QColor pixel = button->grab().toImage().pixelColor(8, button->height()/2);
                EXPECT_NE(pixel, t.action);
                EXPECT_EQ(button->palette().color(QPalette::Disabled, QPalette::ButtonText), t.disabledText);
            }
        }
        buttons[0]->setAttribute(Qt::WA_UnderMouse, true);
        buttons[2]->setDown(true);
        buttons[4]->setCheckable(true); buttons[4]->setChecked(true);
        field->setFocus(Qt::TabFocusReason); pumpEvents();
        EXPECT_TRUE(controls.grab().save(QDir(visualOutputDir()).filePath(QStringLiteral("states-%1.png").arg(theme))));
    }
    settings.setHighContrast(false); tm.applyAppearance(2);
    for (int density : {0,1,2}) for (int scale : {100,150}) {
        settings.setInterfaceDensity(density); settings.setFontScale(scale); tm.refreshAppearance();
        QWidget host; auto *layout = new QVBoxLayout(&host); ct::ui::bindStandardLayout(layout);
        auto *button = new QPushButton(QStringLiteral("完整中文操作名称"), &host); layout->addWidget(button);
        auto *table = ct::ui::createStandardTable({QStringLiteral("参数"), QStringLiteral("数值")}, &host); layout->addWidget(table);
        host.show(); pumpEvents();
        EXPECT_GE(button->height(), button->fontMetrics().height() + 4);
        EXPECT_EQ(table->verticalHeader()->defaultSectionSize(), tm.metrics().tableRowHeight);
        EXPECT_EQ(layout->contentsMargins().left(), tm.metrics().panelPadding);
    }
    settings.setFontScale(100); settings.setInterfaceDensity(1); tm.refreshAppearance();
}

TEST(CtVisual, IconsRefreshWithinDarkPaletteFamily) {
    auto &tm = ct::ui::ThemeManager::instance();
    tm.applyAppearance(2);
    const auto before = ct::IconManager::instance().icon(QStringLiteral("pin"), 20).pixmap(20,20,QIcon::Selected).toImage();
    tm.applyAppearance(3);
    const auto after = ct::IconManager::instance().icon(QStringLiteral("pin"), 20).pixmap(20,20,QIcon::Selected).toImage();
    ASSERT_FALSE(before.isNull()); ASSERT_FALSE(after.isNull()); EXPECT_NE(before, after);
    tm.applyAppearance(2);
}

TEST(CtVisual, ReopenedPanelRespectsContentMinimumAfterRestore) {
    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    auto *content = new QWidget;
    ASSERT_TRUE(shell.addPanel(QStringLiteral("test.panel"), QStringLiteral("采集参数"), content,
        {workbench::DockLocation::Left, {}, 388, 200}));
    ct::ImageModule images(shell); ASSERT_TRUE(shell.registerModule(images));
    shell.window()->resize(1280,720); shell.window()->show();
    images.openSample(0); pumpEvents();
    auto *dock = shell.window()->findChild<ads::CDockWidget *>(QStringLiteral("test.panel"));
    ASSERT_NE(dock,nullptr);
    EXPECT_GE(dock->minimumSizeHint().width(),388);
    QString error;
    ASSERT_TRUE(shell.saveLayout(&error));
    bool restoredPanel = false;
    shell.restoreLayout([&restoredPanel, &error](bool ok, const QString &err) {
        restoredPanel = ok;
        error = err;
    });
    ASSERT_TRUE(restoredPanel) << error.toStdString();
    ASSERT_TRUE(shell.setPanelVisible(QStringLiteral("test.panel"),false)); pumpEvents();
    ASSERT_TRUE(shell.setPanelVisible(QStringLiteral("test.panel"),true)); pumpEvents();
    EXPECT_GE(dock->dockAreaWidget()->width(),388);
}


TEST(CtVisual, KeyboardMenusAndAutoHide) {
    auto &tm = ct::ui::ThemeManager::instance();
    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    ct::ImageModule images(shell); ASSERT_TRUE(shell.registerModule(images));
    auto *content = new QWidget; auto *layout = new QVBoxLayout(content);
    auto *field = new QLineEdit(QStringLiteral("可编辑参数")); layout->addWidget(field);
    auto *button = new QPushButton(QStringLiteral("应用参数")); layout->addWidget(button);
    ASSERT_TRUE(shell.addPanel(QStringLiteral("keyboard.panel"), QStringLiteral("键盘验收面板"),content,
        {workbench::DockLocation::Right, {}, 320, 240}));
    shell.window()->resize(1280,720); shell.window()->show(); pumpEvents(80);
    QString a,b; ASSERT_TRUE(images.openSample(0,&a)); ASSERT_TRUE(images.openSample(1,&b)); pumpEvents();
    auto *dock = shell.window()->findChild<ads::CDockWidget *>(QStringLiteral("keyboard.panel")); ASSERT_NE(dock,nullptr);
    auto documentDock = [&](const QString &id) {
        for (auto *parent=shell.documentWidget(id); parent; parent=parent->parentWidget())
            if (auto *result=qobject_cast<ads::CDockWidget *>(parent)) return result;
        return static_cast<ads::CDockWidget *>(nullptr);
    };
    auto *aDock = documentDock(a); ASSERT_NE(aDock,nullptr);
    auto *bDock = documentDock(b); ASSERT_NE(bDock,nullptr);
    auto sendKey = [](QWidget *target, int key, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
        QKeyEvent press(QEvent::KeyPress,key,modifiers); QApplication::sendEvent(target,&press);
        QKeyEvent release(QEvent::KeyRelease,key,modifiers); QApplication::sendEvent(target,&release);
    };
    shell.window()->activateWindow(); aDock->setAsCurrentTab(); aDock->tabWidget()->setFocus(Qt::TabFocusReason); pumpEvents();
    EXPECT_EQ(aDock->tabWidget()->focusPolicy(),Qt::StrongFocus);
    sendKey(aDock->tabWidget(),Qt::Key_Right); pumpEvents(); EXPECT_EQ(shell.activeDocumentId(),b);
    EXPECT_TRUE(bDock->tabWidget()->property("uiKeyboardFocus").toBool());
    sendKey(bDock->tabWidget(),Qt::Key_Home); pumpEvents(); EXPECT_EQ(shell.activeDocumentId(),a);
    sendKey(aDock->tabWidget(),Qt::Key_F6); pumpEvents();
    auto *nextPane=qobject_cast<ads::CDockWidgetTab *>(QApplication::focusWidget());
    ASSERT_NE(nextPane,nullptr); EXPECT_NE(nextPane,aDock->tabWidget());
    sendKey(nextPane,Qt::Key_F6,Qt::ShiftModifier); pumpEvents(); EXPECT_EQ(QApplication::focusWidget(),aDock->tabWidget());
    auto *pin = aDock->tabWidget()->findChild<QToolButton *>(QStringLiteral("workbenchPinButton")); ASSERT_NE(pin,nullptr);
    EXPECT_EQ(pin->focusPolicy(),Qt::StrongFocus); pin->setFocus(Qt::TabFocusReason);
    sendKey(pin,Qt::Key_Space); pumpEvents(); EXPECT_TRUE(shell.isDocumentPinned(a));
    sendKey(pin,Qt::Key_Space); pumpEvents(); EXPECT_FALSE(shell.isDocumentPinned(a));

    for (int theme : {1,2,3,4}) {
        ct::AppSettings::instance().setHighContrast(theme == 4);
        tm.applyAppearance(theme == 4 ? 2 : theme); pumpEvents();
        aDock->tabWidget()->setFocus(Qt::TabFocusReason); pumpEvents();
        auto *stateTab=aDock->tabWidget(); const QSize tabSize=stateTab->size();
        ASSERT_TRUE(bDock->tabWidget()->grab().save(QDir(visualOutputDir()).filePath(QStringLiteral("tab-normal-%1.png").arg(theme))));
        stateTab->setAttribute(Qt::WA_UnderMouse,true); stateTab->update(); pumpEvents();
        ASSERT_TRUE(stateTab->grab().save(QDir(visualOutputDir()).filePath(QStringLiteral("tab-hover-%1.png").arg(theme))));
        stateTab->setAttribute(Qt::WA_UnderMouse,false);
        QMouseEvent press(QEvent::MouseButtonPress,QPointF(8,8),QPointF(stateTab->mapToGlobal(QPoint(8,8))),Qt::LeftButton,Qt::LeftButton,Qt::NoModifier);
        QApplication::sendEvent(stateTab,&press); EXPECT_TRUE(stateTab->property("uiPressed").toBool());
        ASSERT_TRUE(stateTab->grab().save(QDir(visualOutputDir()).filePath(QStringLiteral("tab-pressed-%1.png").arg(theme))));
        QMouseEvent release(QEvent::MouseButtonRelease,QPointF(8,8),QPointF(stateTab->mapToGlobal(QPoint(8,8))),Qt::LeftButton,Qt::NoButton,Qt::NoModifier);
        QApplication::sendEvent(stateTab,&release); EXPECT_FALSE(stateTab->property("uiPressed").toBool());
        stateTab->setFocus(Qt::TabFocusReason); pumpEvents(); EXPECT_EQ(stateTab->size(),tabSize);

        ASSERT_TRUE(shell.window()->grab().save(QDir(visualOutputDir()).filePath(QStringLiteral("keyboard-tabs-%1.png").arg(theme))));
        QTimer::singleShot(30, shell.window(), [&]() {
            auto *menu=qobject_cast<QMenu *>(QApplication::activePopupWidget());
            EXPECT_NE(menu,nullptr); if (!menu) return;
            ASSERT_TRUE(menu->grab().save(QDir(visualOutputDir()).filePath(QStringLiteral("keyboard-menu-%1.png").arg(theme))));
            sendKey(menu,Qt::Key_Down); EXPECT_NE(menu->activeAction(),nullptr);
            sendKey(menu,Qt::Key_Escape);
        });
        sendKey(aDock->tabWidget(),Qt::Key_F10,Qt::ShiftModifier); pumpEvents();
        EXPECT_EQ(QApplication::activePopupWidget(),nullptr);
        dock->setAutoHide(true,ads::SideBarRight); pumpEvents();
        auto *flyout=dock->autoHideDockContainer(); ASSERT_NE(flyout,nullptr);
        auto *tab=flyout->autoHideTab(); ASSERT_NE(tab,nullptr);
        EXPECT_EQ(tab->focusPolicy(),Qt::StrongFocus);
        EXPECT_TRUE(tab->focusPolicy() & Qt::TabFocus);
        aDock->tabWidget()->setFocus(Qt::TabFocusReason);
        bool reached=false;
        for (int step=0; step<200; ++step) {
            auto *focused=QApplication::focusWidget(); if (focused==tab) { reached=true; break; }
            if (!focused) break;
            sendKey(focused,Qt::Key_Tab);
        }
        EXPECT_TRUE(reached);
        tab->setFocus(Qt::TabFocusReason);
        QTimer::singleShot(30,shell.window(),[&]() {
            auto *nativeMenu=qobject_cast<QMenu *>(QApplication::activePopupWidget());
            EXPECT_NE(nativeMenu,nullptr); if (!nativeMenu) return;
            EXPECT_EQ(nativeMenu->actions().first()->text(),QStringLiteral("浮动窗口"));
            ASSERT_TRUE(nativeMenu->grab().save(QDir(visualOutputDir()).filePath(QStringLiteral("autohide-menu-%1.png").arg(theme))));
            sendKey(nativeMenu,Qt::Key_Escape);
        });
        sendKey(tab,Qt::Key_F10,Qt::ShiftModifier);
        tab->setFocus(Qt::TabFocusReason); sendKey(tab,Qt::Key_Return); pumpEvents();
        EXPECT_TRUE(flyout->isVisible()); EXPECT_EQ(QApplication::focusWidget(),field);
        QDialog child(content); child.setWindowTitle(QStringLiteral("子对话框键盘验收"));
        child.show(); pumpEvents(); sendKey(&child,Qt::Key_Escape); pumpEvents();
        EXPECT_FALSE(child.isVisible()); EXPECT_TRUE(flyout->isVisible());
        field->setFocus(Qt::TabFocusReason);
        sendKey(field,Qt::Key_Tab); pumpEvents(); EXPECT_EQ(QApplication::focusWidget(),button);
        ASSERT_TRUE(shell.window()->grab().save(QDir(visualOutputDir()).filePath(QStringLiteral("autohide-open-%1.png").arg(theme))));
        sendKey(button,Qt::Key_Escape); pumpEvents(); EXPECT_FALSE(flyout->isVisible());
        EXPECT_EQ(QApplication::focusWidget(),tab);
        dock->setAutoHide(false); pumpEvents(); EXPECT_TRUE(dock->isVisible());
    }
    ASSERT_TRUE(shell.floatDocument(b)); pumpEvents();
    bDock->tabWidget()->setFocus(Qt::TabFocusReason); sendKey(bDock->tabWidget(),Qt::Key_F6); pumpEvents();
    EXPECT_NE(QApplication::focusWidget(),bDock->tabWidget());
    ASSERT_TRUE(shell.dockDocument(b)); pumpEvents();
    ct::AppSettings::instance().setHighContrast(false); tm.refreshAppearance();
    QMenu menu(shell.window()); int menuExecutions=0;
    auto *disabled=menu.addAction(QStringLiteral("不可执行")); disabled->setEnabled(false);
    auto *submenu=menu.addMenu(QStringLiteral("更多操作"));
    auto *run=submenu->addAction(QStringLiteral("执行一次"));
    QObject::connect(run,&QAction::triggered,&menu,[&](){++menuExecutions;});
    menu.popup(shell.window()->mapToGlobal(QPoint(120,120))); pumpEvents();
    sendKey(&menu,Qt::Key_Down); EXPECT_NE(menu.activeAction(),disabled);
    menu.setActiveAction(submenu->menuAction()); sendKey(&menu,Qt::Key_Right); pumpEvents();
    EXPECT_TRUE(submenu->isVisible()); sendKey(submenu,Qt::Key_Down); sendKey(submenu,Qt::Key_Return);
    EXPECT_EQ(menuExecutions,1); EXPECT_FALSE(menu.isVisible());
    tm.applyAppearance(2);
    workbench::CommandSearch search(shell.window()); QAction command(QStringLiteral("验收命令"), &search);
    int executed=0; QObject::connect(&command,&QAction::triggered,&search,[&](){++executed;});
    search.addCommand(&command,QStringLiteral("测试")); search.openSearch(); search.setQuery(QStringLiteral("验收")); pumpEvents();
    ASSERT_TRUE(search.completer()->popup()->isVisible());
    ASSERT_TRUE(search.executeResult(0)); EXPECT_EQ(executed,1); EXPECT_FALSE(search.completer()->popup()->isVisible());
    if (qEnvironmentVariableIsSet("CTSTUDIO_INTERACTION_HOLD")) {
        shell.window()->showMaximized(); aDock->tabWidget()->setFocus(Qt::TabFocusReason);
        QEventLoop hold; QTimer::singleShot(90000,&hold,&QEventLoop::quit); hold.exec();
    }
}


TEST(CtVisual, UnifiedJointOutlineAcrossWorkspaceTransitions) {
    auto &tm=ct::ui::ThemeManager::instance();
    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    ct::ImageModule images(shell); ASSERT_TRUE(shell.registerModule(images));
    shell.window()->resize(1280,720); shell.window()->show(); shell.window()->activateWindow();
    QString a,b; ASSERT_TRUE(images.openSample(0,&a)); ASSERT_TRUE(images.openSample(1,&b)); pumpEvents();
    auto *focus=shell.findChild<workbench::DockFocusFrame *>(); ASSERT_NE(focus,nullptr);
    auto dockFor=[&](const QString &id) {
        for (auto *w=shell.documentWidget(id); w; w=w->parentWidget())
            if (auto *dock=qobject_cast<ads::CDockWidget *>(w)) return dock;
        return static_cast<ads::CDockWidget *>(nullptr);
    };
    auto verify=[&](const QString &id,const QString &step) {
        SCOPED_TRACE(step.toStdString());
        pumpEvents(60);
        auto *dock=dockFor(id); ASSERT_NE(dock,nullptr);
        auto *area=dock->dockAreaWidget(); ASSERT_EQ(focus->activeArea(),area) << "actual=" << (focus->activeArea() && focus->activeArea()->currentDockWidget()? focus->activeArea()->currentDockWidget()->objectName().toStdString():"none") << " active=" << shell.activeDocumentId().toStdString();
        auto *outline=area->findChild<QWidget *>(QStringLiteral("DockFocusOutline"),Qt::FindDirectChildrenOnly);
        ASSERT_NE(outline,nullptr); EXPECT_TRUE(outline->isVisible()); EXPECT_EQ(outline->geometry(),area->rect());
        QWidget *lastWidget=nullptr;
        for (auto *child:area->children()) if (auto *w=qobject_cast<QWidget *>(child)) lastWidget=w;
        EXPECT_EQ(lastWidget,outline) << "outline must stay above newly shown content";
        EXPECT_TRUE(outline->testAttribute(Qt::WA_TransparentForMouseEvents));
        EXPECT_TRUE(outline->mask().contains(QPoint(0,area->height()/2)));
        EXPECT_TRUE(outline->mask().contains(QPoint(area->width()-1,area->height()/2)));
        const QPoint join(dock->tabWidget()->mapTo(area,dock->tabWidget()->rect().center()).x(),area->titleBar()->geometry().bottom()+1);
        EXPECT_FALSE(outline->mask().contains(join)) << "tab/content join must have no purple stroke";
        QSet<QWidget *> visible;
        for (auto *top:QApplication::topLevelWidgets())
            for (auto *frame:top->findChildren<QWidget *>(QStringLiteral("DockFocusOutline")))
                if (frame->isVisible()) visible.insert(frame);
        EXPECT_EQ(visible.size(),1);
        ASSERT_TRUE(area->grab().save(QDir(visualOutputDir()).filePath(step+QStringLiteral(".png"))));
    };
    auto click=[](QWidget *target) {
        const auto local=QPointF(target->rect().center()); const auto global=QPointF(target->mapToGlobal(local.toPoint()));
        QMouseEvent press(QEvent::MouseButtonPress,local,global,Qt::LeftButton,Qt::LeftButton,Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease,local,global,Qt::LeftButton,Qt::NoButton,Qt::NoModifier);
        QApplication::sendEvent(target,&press); QApplication::sendEvent(target,&release);
    };
    for (int mode:{1,2}) {
        tm.applyAppearance(mode); const auto prefix=QStringLiteral("joint-%1-").arg(mode);
        ASSERT_TRUE(shell.activateDocument(a)); verify(a,prefix+QStringLiteral("activate"));
        for (int i=0;i<3;++i) {
            click(dockFor(b)->tabWidget()); verify(b,prefix+QStringLiteral("tab-b"));
            click(dockFor(a)->tabWidget()); verify(a,prefix+QStringLiteral("tab-a"));
        }
        auto *area=dockFor(a)->dockAreaWidget();
        auto *outline=area->findChild<QWidget *>(QStringLiteral("DockFocusOutline"));
        outline->lower(); outline->hide(); // reproduce stale visibility/stacking after ADS changes.
        auto *image=dynamic_cast<ct::ImageWindow *>(shell.documentWidget(a)); ASSERT_NE(image,nullptr);
        click(image->canvas()); verify(a,prefix+QStringLiteral("canvas"));
        auto *invert=image->findChild<QToolButton *>(QStringLiteral("ImageInvertButton")); ASSERT_NE(invert,nullptr);
        click(invert); verify(a,prefix+QStringLiteral("toolbar"));
        ASSERT_TRUE(shell.floatDocument(a)); verify(a,prefix+QStringLiteral("floating"));
        ASSERT_TRUE(shell.dockDocument(a)); verify(a,prefix+QStringLiteral("redocked"));
        // Exercise the ADS relocation path used by drag/drop, bypassing Shell commands.
        auto *manager=dockFor(a)->dockManager();
        ASSERT_TRUE(shell.floatDocument(a)); pumpEvents();
        ASSERT_NE(manager->addDockWidget(ads::CenterDockWidgetArea,dockFor(a),dockFor(b)->dockAreaWidget()),nullptr);
        verify(a,prefix+QStringLiteral("ads-drop"));
        auto *explorer=shell.window()->findChild<ads::CDockWidget *>(QStringLiteral("panel.files"));
        ASSERT_NE(explorer,nullptr); QEvent childActivation(QEvent::WindowActivate);
        QApplication::sendEvent(explorer,&childActivation);
        verify(a,prefix+QStringLiteral("child-window-activation"));
        ASSERT_TRUE(shell.splitDocumentRelative(b,a,Qt::Horizontal)); verify(b,prefix+QStringLiteral("split"));
        click(dynamic_cast<ct::ImageWindow *>(shell.documentWidget(a))->canvas()); verify(a,prefix+QStringLiteral("split-canvas"));
        QString error; ASSERT_TRUE(shell.saveLayout(&error));
        bool restoredLoop = false;
        shell.restoreLayout([&restoredLoop, &error](bool ok, const QString &err) {
            restoredLoop = ok;
            error = err;
        });
        ASSERT_TRUE(restoredLoop) << error.toStdString();
        verify(a,prefix+QStringLiteral("restored"));
        ASSERT_TRUE(shell.activateDocument(b)); verify(b,prefix+QStringLiteral("restored-tab"));
        ASSERT_TRUE(shell.dockDocument(b));
    }
    tm.applyAppearance(2);
}

TEST(CtVisual, P1_25_LightDockArrowHighContrastCheckmarkAndRawPreviewContrast) {
    auto &tm = ct::ui::ThemeManager::instance();
    auto &settings = ct::AppSettings::instance();
    const int prevMode = tm.mode();
    const bool prevContrast = settings.highContrast();
    const auto restore = qScopeGuard([&]() {
        settings.setHighContrast(prevContrast);
        tm.applyAppearance(prevMode);
    });

    // 1. Light mode ADS dock overlay cross must use dark arrow (not invisible white!)
    settings.setHighContrast(false);
    tm.applyAppearance(1); // Light
    const QString lightDockQss = tm.dockStyleSheet();
    EXPECT_TRUE(lightDockQss.contains(QStringLiteral("Arrow=#FF1F1F1F")));
    EXPECT_FALSE(lightDockQss.contains(QStringLiteral("Arrow=#FFFFFFFF")));
    EXPECT_TRUE(tm.styleSheet().contains(QStringLiteral("url(:/ct/icons/check.svg)")));

    // 2. High-contrast mode (even when mode==1 Light!) uses dark checkmark SVG & syncs dark shell!
    settings.setHighContrast(true);
    tm.applyAppearance(1);
    EXPECT_TRUE(tm.isDark());
    EXPECT_TRUE(tm.styleSheet().contains(QStringLiteral("url(:/ct/icons/check_dark.svg)")));
    auto appInfo = ct::ui::WorkspaceLayout::createApplicationInfo();
    appInfo.applicationId = QStringLiteral("p1-25-hc-sync");
    workbench::WorkbenchShell shell(appInfo);
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    EXPECT_TRUE(shell.appearance().isDark());
}

TEST(CtVisual, SafetyStatusBannerStatesAndThemes) {
    auto &tm = ct::ui::ThemeManager::instance();
    auto &settings = ct::AppSettings::instance();
    const int prevMode = tm.mode();
    const bool prevContrast = settings.highContrast();
    const auto restore = qScopeGuard([&]() {
        settings.setHighContrast(prevContrast);
        tm.applyAppearance(prevMode);
    });

    auto luminance = [](QColor c) {
        auto channel = [](double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
        return .2126 * channel(c.redF()) + .7152 * channel(c.greenF()) + .0722 * channel(c.blueF());
    };
    auto contrastRatio = [&](QColor fg, QColor bg) {
        const double a = luminance(fg), b = luminance(bg);
        return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
    };

    // Verify WCAG AA contrast (>= 4.5:1) of textPrimary on bannerWarnBg & stopBg across all 4 themes
    QFile tokenFile(QStringLiteral(":/ct/design/design-tokens.json"));
    ASSERT_TRUE(tokenFile.open(QIODevice::ReadOnly));
    const auto palettes = QJsonDocument::fromJson(tokenFile.readAll())
                              .object()
                              .value(QStringLiteral("themes"))
                              .toObject();
    for (const QString &name : {QStringLiteral("dark"), QStringLiteral("light"),
                               QStringLiteral("cool_breeze"), QStringLiteral("high_contrast")}) {
        const auto p = palettes.value(name).toObject();
        const QColor fg(p.value(QStringLiteral("textPrimary")).toString());
        const QColor warnBg(p.value(QStringLiteral("bannerWarnBg")).toString());
        const QColor stopBg(p.value(QStringLiteral("stopBg")).toString());
        EXPECT_GE(contrastRatio(fg, warnBg), 4.5) << name.toStdString();
        EXPECT_GE(contrastRatio(fg, stopBg), 4.5) << name.toStdString();
    }

    const QString outDir = visualOutputDir();
    const auto projDir = std::filesystem::path(outDir.toStdWString()) / L"_safety_banner_proj";
    std::error_code ec;
    std::filesystem::remove_all(projDir, ec);
    ct::acq::RuntimeOptions opts;
    opts.projectRoot = projDir;
    ct::acq::AcquisitionRuntime runtime(opts);

    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    ct::DeviceModule devices(shell, &runtime);
    ASSERT_TRUE(shell.registerModule(devices));
    auto *banner = devices.safetyBanner();
    ASSERT_NE(banner, nullptr);
    shell.window()->resize(1280, 720);
    shell.window()->show();
    pumpEvents(60);

    // 1. Dark Idle/SIM
    settings.setHighContrast(false);
    tm.applyAppearance(2);
    banner->refreshFromRuntime();
    pumpEvents(40);
    EXPECT_EQ(banner->bannerState(), QStringLiteral("idle"));
    EXPECT_GE(banner->height(), 30);
    EXPECT_TRUE(banner->beamOffButton()->isVisible());
    EXPECT_FALSE(banner->beamOffButton()->rect().isEmpty());
    EXPECT_TRUE(banner->grab().save(QDir(outDir).filePath(QStringLiteral("safety-banner-dark-idle.png"))));

    // 2. Dark X-RAY ON
    ct::acq::DeviceLease lease;
    ASSERT_TRUE(runtime.devices()
                    .acquireLease("visual-banner", ct::acq::SystemState::Acquiring, true, false, false, &lease)
                    .ok());
    const ct::acq::CommandRequest req{runtime.devices().nextCommandId(), "S300", "visual", lease};
    ASSERT_TRUE(runtime.s300().configure(130.0, 220.0, req).ok());
    ASSERT_TRUE(runtime.s300().prepare(req).ok());
    ASSERT_TRUE(runtime.s300().requestXRayOn(req).ok());
    banner->refreshFromRuntime();
    pumpEvents(40);
    EXPECT_EQ(banner->bannerState(), QStringLiteral("xray"));
    EXPECT_GE(banner->height(), 36);
    EXPECT_TRUE(banner->grab().save(QDir(outDir).filePath(QStringLiteral("safety-banner-dark-xray.png"))));

    // 3. Light X-RAY ON
    tm.applyAppearance(1);
    banner->refreshFromRuntime();
    pumpEvents(40);
    EXPECT_TRUE(banner->grab().save(QDir(outDir).filePath(QStringLiteral("safety-banner-light-xray.png"))));

    // Stop beam cleanly before fault check
    ASSERT_TRUE(runtime.s300().requestXRayOff(req.commandId).ok());
    (void)runtime.devices().releaseLease(lease.leaseId, ct::acq::SystemState::Idle);

    // 4. Dark FaultLocked
    tm.applyAppearance(2);
    runtime.safetyAdapter().setDoorClosedAndLocked(false);
    for (int i = 0; i < 40 && runtime.devices().systemState() != ct::acq::SystemState::FaultLocked; ++i) {
        pumpEvents(15);
    }
    banner->refreshFromRuntime();
    pumpEvents(40);
    EXPECT_EQ(banner->bannerState(), QStringLiteral("fault"));
    EXPECT_TRUE(banner->faultResetButton()->isVisible());
    EXPECT_TRUE(banner->grab().save(QDir(outDir).filePath(QStringLiteral("safety-banner-dark-fault.png"))));

    // 5. High Contrast FaultLocked
    settings.setHighContrast(true);
    tm.applyAppearance(2);
    banner->refreshFromRuntime();
    pumpEvents(40);
    EXPECT_TRUE(banner->grab().save(QDir(outDir).filePath(QStringLiteral("safety-banner-high_contrast-fault.png"))));

    runtime.safetyAdapter().setDoorClosedAndLocked(true);
    (void)runtime.devices().resetDeviceFaultsAndRecover();
}

TEST(CtVisual, CuratedFluentIconsAndRbacDialogsRenderCleanly) {
    auto &tm = ct::ui::ThemeManager::instance();
    auto &settings = ct::AppSettings::instance();
    const int prevMode = tm.mode();
    const bool prevContrast = settings.highContrast();
    const auto restore = qScopeGuard([&]() {
        settings.setHighContrast(prevContrast);
        tm.applyAppearance(prevMode);
    });
    settings.setHighContrast(false);
    tm.applyAppearance(2);

    const QString outDir = visualOutputDir();
    QTemporaryDir tempRbacDir;
    ASSERT_TRUE(tempRbacDir.isValid());
    const auto tempRoot = std::filesystem::path(tempRbacDir.path().toStdWString());

    ct::acq::RuntimeOptions opts;
    opts.projectRoot = tempRoot / L"project";
    opts.authStorePath = tempRoot / L"security" / L"users.json";
    ct::acq::AcquisitionRuntime runtime(opts);

    // Register full app module suite and verify EVERY registered command icon resolves cleanly from :/icons/fluent.
    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell, &runtime);
    ct::LogModule logs(shell, &runtime);
    ct::SettingsModule appSettings(shell, &runtime);
    ASSERT_TRUE(shell.registerModule(images));
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(logs));
    ASSERT_TRUE(shell.registerModule(appSettings));

    auto &icons = ct::IconManager::instance();
    EXPECT_EQ(icons.iconDirectory(), QStringLiteral(":/icons/fluent"));
    EXPECT_FALSE(icons.icon(QStringLiteral("archive"), 24).isNull());

    int checkedCommands = 0;
    for (const auto &cmd : shell.commands().commands()) {
        if (!cmd.id.startsWith(QStringLiteral("ct.")) || !cmd.action) continue;
        EXPECT_FALSE(cmd.action->icon().isNull())
            << "Command icon missing for " << cmd.id.toStdString();
        ++checkedCommands;
    }
    EXPECT_GE(checkedCommands, 40);

    // Authenticate as Admin so SettingsDialog displays the full RBAC management tab.
    ASSERT_TRUE(runtime.auth().authenticate("admin", "admin").ok);
    ASSERT_TRUE(runtime.auth().changePassword("admin", "admin", "Stage2Admin#2026").ok);
    runtime.devices().setActiveUser("admin", ct::acq::UserRole::Admin);
    runtime.alarms().setActiveActor("admin", ct::acq::UserRole::Admin);

    // 1. Render & capture LoginDialog in Dark theme
    {
        ct::ui::LoginDialog login(&runtime.auth(), false);
        login.resize(420, 320);
        login.show();
        pumpEvents(60);
        EXPECT_TRUE(login.grab().save(QDir(outDir).filePath(QStringLiteral("login-dialog-dark.png"))));
    }

    // 2. Render & capture SettingsDialog on "用户与权限" tab in Dark theme
    {
        ct::SettingsDialog dlg(nullptr, &runtime, &shell.commands());
        dlg.resize(960, 660);
        for (auto *nav : dlg.findChildren<QListWidget *>()) {
            for (int r = 0; r < nav->count(); ++r) {
                if (nav->item(r) && nav->item(r)->text().contains(QStringLiteral("用户"))) {
                    nav->setCurrentRow(r);
                    break;
                }
            }
        }
        dlg.show();
        pumpEvents(60);
        EXPECT_TRUE(dlg.grab().save(QDir(outDir).filePath(QStringLiteral("settings-rbac-dark.png"))));
    }

    // 3. Stage 4 Plugin Manager UI gallery (Admin vs Operator read-only view)
#ifdef CT_EXAMPLE_PLUGINS_DIR
    {
        auto &pluginMgr = ct::plugins::PluginManager::instance();
        ct::plugins::PluginHostConfig pcfg;
        pcfg.directories.emplace_back(
            QString::fromUtf8(CT_EXAMPLE_PLUGINS_DIR).toStdWString());
        pluginMgr.scanAndLoad(pcfg, &runtime.devices(), &runtime.alarms());
        EXPECT_GE(pluginMgr.records().size(), 2u);

        const auto capturePluginsTab = [&](const QString &fileName) {
            ct::SettingsDialog dlg(nullptr, &runtime, &shell.commands());
            dlg.resize(960, 660);
            for (auto *nav : dlg.findChildren<QListWidget *>()) {
                for (int r = 0; r < nav->count(); ++r) {
                    if (nav->item(r) && nav->item(r)->text().contains(QStringLiteral("插件"))) {
                        nav->setCurrentRow(r);
                        break;
                    }
                }
            }
            dlg.show();
            pumpEvents(60);
            EXPECT_TRUE(dlg.grab().save(QDir(outDir).filePath(fileName)));
        };

        // Admin view: Enable/Disable/Rescan buttons active
        capturePluginsTab(QStringLiteral("settings-plugins-admin-dark.png"));

        // Operator view: controls disabled & read-only notice visible
        ASSERT_TRUE(runtime.auth().authenticate("operator", "operator").ok);
        capturePluginsTab(QStringLiteral("settings-plugins-operator-dark.png"));

        pluginMgr.unloadAll(&runtime.devices());
    }
#endif
}

TEST(CtVisual, TokensV2SchemaAndZeroUnsubstitutedPlaceholders) {
    QFile f(QStringLiteral(":/ct/design/design-tokens.json"));
    ASSERT_TRUE(f.open(QIODevice::ReadOnly));
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    ASSERT_EQ(err.error, QJsonParseError::NoError);
    const QJsonObject root = doc.object();
    EXPECT_EQ(root.value(QStringLiteral("$schema")).toString(),
              QStringLiteral("ctstudio-design-tokens/v2"));
    EXPECT_EQ(root.value(QStringLiteral("meta")).toObject().value(QStringLiteral("version")).toString(),
              QStringLiteral("2.0.0"));

    const QJsonObject motion = root.value(QStringLiteral("motion")).toObject();
    EXPECT_EQ(motion.value(QStringLiteral("fastMs")).toInt(), 80);
    EXPECT_EQ(motion.value(QStringLiteral("normalMs")).toInt(), 120);
    EXPECT_EQ(motion.value(QStringLiteral("reducedMs")).toInt(), 0);

    const QStringList requiredV2Keys{
        QStringLiteral("controlReadOnlyBg"), QStringLiteral("controlReadOnlyFg"), QStringLiteral("controlReadOnlyBorder"),
        QStringLiteral("controlErrorBg"), QStringLiteral("controlErrorBorder"), QStringLiteral("controlErrorFg"),
        QStringLiteral("borderHover"), QStringLiteral("borderPressed"), QStringLiteral("borderFocus"),
        QStringLiteral("borderChecked"), QStringLiteral("borderDisabled"),
        QStringLiteral("rowHoverBg"), QStringLiteral("rowSelectedBg"), QStringLiteral("rowSelectedHoverBg"),
        QStringLiteral("tabHoverBg"), QStringLiteral("tabActiveBg"), QStringLiteral("tabPressedBg"),
        QStringLiteral("splitterIdle"), QStringLiteral("splitterHover"), QStringLiteral("splitterPressed"),
        QStringLiteral("stopHoverBg"), QStringLiteral("stopPressedBg"),
        QStringLiteral("iconPrimary"), QStringLiteral("iconMuted"), QStringLiteral("iconDisabled"), QStringLiteral("iconAccent")
    };
    const QJsonObject themes = root.value(QStringLiteral("themes")).toObject();
    for (const QString &tKey : {QStringLiteral("dark"), QStringLiteral("light"),
                                QStringLiteral("cool_breeze"), QStringLiteral("high_contrast")}) {
        const QJsonObject pal = themes.value(tKey).toObject();
        ASSERT_FALSE(pal.isEmpty()) << tKey.toStdString();
        for (const QString &k : requiredV2Keys) {
            EXPECT_FALSE(pal.value(k).toString().isEmpty())
                << "Missing token " << k.toStdString() << " in theme " << tKey.toStdString();
        }
    }

    auto &tm = ct::ui::ThemeManager::instance();
    auto &settings = ct::AppSettings::instance();
    const int prevMode = tm.mode();
    const bool prevContrast = settings.highContrast();
    const auto restore = qScopeGuard([&]() {
        settings.setHighContrast(prevContrast);
        tm.applyAppearance(prevMode);
    });
    const QRegularExpression tokenPattern(QStringLiteral("@[A-Z0-9_]+"));
    for (int theme : {1, 2, 3, 4}) {
        settings.setHighContrast(theme == 4);
        tm.applyAppearance(theme == 4 ? 2 : theme);
        EXPECT_FALSE(tm.styleSheet().contains(tokenPattern)) << "main stylesheet theme " << theme;
        EXPECT_FALSE(tm.dockStyleSheet().contains(tokenPattern)) << "dock stylesheet theme " << theme;
        EXPECT_FALSE(tm.ribbonStyleSheet().contains(tokenPattern)) << "ribbon stylesheet theme " << theme;
    }
}

TEST(CtVisual, EightStateWidgetGalleryZeroJitterAllFourThemes) {
    auto &tm = ct::ui::ThemeManager::instance();
    auto &settings = ct::AppSettings::instance();
    const int prevMode = tm.mode();
    const bool prevContrast = settings.highContrast();
    const auto restore = qScopeGuard([&]() {
        settings.setHighContrast(prevContrast);
        tm.applyAppearance(prevMode);
    });

    const QString outDir = visualOutputDir();
    struct ThemeCase { int id; const char *name; };
    for (const ThemeCase tc : {ThemeCase{1, "light"}, ThemeCase{2, "dark"},
                               ThemeCase{3, "cool_breeze"}, ThemeCase{4, "high_contrast"}}) {
        settings.setHighContrast(tc.id == 4);
        tm.applyAppearance(tc.id == 4 ? 2 : tc.id);

        QWidget gallery;
        gallery.setObjectName(QStringLiteral("EightStateGallery"));
        auto *root = new QVBoxLayout(&gallery);
        ct::ui::bindStandardLayout(root);

        auto *form = new QFormLayout();
        ct::ui::bindStandardLayout(form, false);

        auto *btnRow = new QHBoxLayout();
        auto *primaryBtn = new QPushButton(QStringLiteral("Primary"), &gallery);
        primaryBtn->setProperty("variant", QStringLiteral("primary"));
        auto *secondaryBtn = new QPushButton(QStringLiteral("Secondary"), &gallery);
        secondaryBtn->setProperty("variant", QStringLiteral("secondary"));
        auto *compactBtn = new QPushButton(QStringLiteral("Compact"), &gallery);
        compactBtn->setProperty("variant", QStringLiteral("secondary"));
        compactBtn->setProperty("sizeVariant", QStringLiteral("compact"));
        auto *stopBtn = new QPushButton(QStringLiteral("Stop"), &gallery);
        ct::ui::styleStopButton(stopBtn);
        auto *disabledBtn = new QPushButton(QStringLiteral("Disabled"), &gallery);
        disabledBtn->setEnabled(false);
        auto *swatchBtn = new ct::ui::ColorSwatchButton(&gallery);
        swatchBtn->setColorHex(QStringLiteral("#9184EE"));
        btnRow->addWidget(primaryBtn);
        btnRow->addWidget(secondaryBtn);
        btnRow->addWidget(compactBtn);
        btnRow->addWidget(stopBtn);
        btnRow->addWidget(disabledBtn);
        btnRow->addWidget(swatchBtn);
        form->addRow(QStringLiteral("Buttons"), btnRow);

        auto *leNorm = new QLineEdit(QStringLiteral("Normal editable"), &gallery);
        auto *leRo = new QLineEdit(QStringLiteral("Read-only text"), &gallery);
        leRo->setReadOnly(true);
        auto *leErr = new QLineEdit(QStringLiteral("Invalid entry"), &gallery);
        leErr->setProperty("validationState", QStringLiteral("error"));
        auto *leDis = new QLineEdit(QStringLiteral("Disabled field"), &gallery);
        leDis->setEnabled(false);
        form->addRow(QStringLiteral("Normal Input"), leNorm);
        form->addRow(QStringLiteral("ReadOnly Input"), leRo);
        form->addRow(QStringLiteral("Error Input"), leErr);
        form->addRow(QStringLiteral("Disabled Input"), leDis);

        auto *spin = new QSpinBox(&gallery);
        spin->setRange(0, 1000);
        spin->setValue(120);
        auto *combo = new QComboBox(&gallery);
        combo->addItems({QStringLiteral("300kV Area"), QStringLiteral("600kV Line")});
        auto *check = new QCheckBox(QStringLiteral("Checked Option"), &gallery);
        check->setChecked(true);
        auto *radio = new QRadioButton(QStringLiteral("Radio Selected"), &gallery);
        radio->setChecked(true);
        form->addRow(QStringLiteral("Spin / Combo"), spin);
        form->addRow(QStringLiteral("Selector"), combo);
        form->addRow(QStringLiteral("Check / Radio"), check);
        form->addRow(QStringLiteral("Radio"), radio);
        root->addLayout(form);

        auto *tabs = new QTabWidget(&gallery);
        tabs->addTab(new QLabel(QStringLiteral("Active Tab Body"), tabs), QStringLiteral("Tab One"));
        tabs->addTab(new QLabel(QStringLiteral("Second Tab"), tabs), QStringLiteral("Tab Two"));
        root->addWidget(tabs);

        gallery.resize(620, 480);
        gallery.show();
        pumpEvents(60);

        // Assert exact zero-jitter geometry across Normal -> Checked/Focus/ReadOnly/Error/Disabled!
        const QSize baseBtnSize = secondaryBtn->size();
        const QSize baseEditSize = leNorm->size();
        const QSize baseTabSize = tabs->tabBar()->size();
        EXPECT_GE(baseBtnSize.height(), 20);

        secondaryBtn->setCheckable(true);
        secondaryBtn->setChecked(true);
        secondaryBtn->setFocus(Qt::TabFocusReason);
        ct::ui::repolishWidget(secondaryBtn);
        pumpEvents(25);
        EXPECT_EQ(secondaryBtn->size(), baseBtnSize) << tc.name;

        secondaryBtn->setChecked(false);
        secondaryBtn->setEnabled(false);
        ct::ui::repolishWidget(secondaryBtn);
        pumpEvents(25);
        EXPECT_EQ(secondaryBtn->size(), baseBtnSize) << tc.name;

        leNorm->setFocus(Qt::TabFocusReason);
        ct::ui::repolishWidget(leNorm);
        pumpEvents(25);
        EXPECT_EQ(leNorm->size(), baseEditSize) << tc.name;

        leNorm->setProperty("validationState", QStringLiteral("error"));
        ct::ui::repolishWidget(leNorm);
        pumpEvents(25);
        EXPECT_EQ(leNorm->size(), baseEditSize) << tc.name;
        leNorm->setProperty("validationState", QVariant());
        ct::ui::repolishWidget(leNorm);

        tabs->setCurrentIndex(1);
        pumpEvents(25);
        EXPECT_EQ(tabs->tabBar()->size(), baseTabSize) << tc.name;
        tabs->setCurrentIndex(0);
        pumpEvents(25);
        EXPECT_EQ(tabs->tabBar()->size(), baseTabSize) << tc.name;

        EXPECT_TRUE(gallery.grab().save(
            QDir(outDir).filePath(QStringLiteral("gallery-8state-%1.png").arg(QString::fromLatin1(tc.name)))));
    }
}

TEST(CtVisual, BilingualRibbonAndStablePageIds) {
    const QString outDir = visualOutputDir();
    auto restoreLang = qScopeGuard([]() {
        ct::i18n::installTranslators(*qApp, QStringLiteral("zh_CN"));
    });

    const QStringList expectedIds{
        QString::fromLatin1(ct::pages::kFile),
        QString::fromLatin1(ct::pages::kDevice),
        QString::fromLatin1(ct::pages::kImage),
        QString::fromLatin1(ct::pages::kEnhance),
        QString::fromLatin1(ct::pages::kRestore),
        QString::fromLatin1(ct::pages::kMeasure),
        QString::fromLatin1(ct::pages::kWorkspace),
        QString::fromLatin1(ct::pages::kSettings)
    };

    auto runForLocale = [&](const QString &locale, QStringList *outTitles, QStringList *outIds) {
        ASSERT_TRUE(ct::i18n::installTranslators(*qApp, locale));
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ct::acq::RuntimeOptions opts;
        opts.projectRoot = std::filesystem::path(dir.path().toStdWString());
        ct::acq::AcquisitionRuntime runtime(opts);

        workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
        ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
        ct::ImageModule images(shell);
        ct::DeviceModule devices(shell, &runtime);
        ct::LogModule logs(shell, &runtime);
        ct::SettingsModule settings(shell, &runtime);
        ASSERT_TRUE(shell.registerModule(images));
        ASSERT_TRUE(shell.registerModule(devices));
        ASSERT_TRUE(shell.registerModule(logs));
        ASSERT_TRUE(shell.registerModule(settings));
        shell.setFrameworkSettingsCommandVisible(false);

        *outTitles = shell.pageTitles();
        *outIds = shell.pageIds();
        ASSERT_TRUE(shell.setCurrentPageById(QString::fromLatin1(ct::pages::kDevice)));
        shell.window()->resize(1280, 760);
        shell.window()->show();
        pumpEvents(60);
        EXPECT_TRUE(shell.window()->grab().save(
            QDir(outDir).filePath(QStringLiteral("ribbon-%1-device.png").arg(locale))));

        if (locale == QStringLiteral("en_US")) {
            ct::ui::LoginDialog login(&runtime.auth(), false);
            login.resize(420, 320);
            login.show();
            pumpEvents(40);
            EXPECT_TRUE(login.grab().save(QDir(outDir).filePath(QStringLiteral("login-en.png"))));

            ct::SettingsDialog dlg(shell.window(), &runtime, &shell.commands());
            dlg.resize(960, 660);
            dlg.show();
            pumpEvents(40);
            EXPECT_TRUE(dlg.grab().save(QDir(outDir).filePath(QStringLiteral("settings-en-appearance.png"))));
        }
        shell.window()->close();
        pumpEvents(30);
    };

    QStringList zhTitles, zhIds, enTitles, enIds;
    runForLocale(QStringLiteral("zh_CN"), &zhTitles, &zhIds);
    runForLocale(QStringLiteral("en_US"), &enTitles, &enIds);

    EXPECT_EQ(zhIds, expectedIds);
    EXPECT_EQ(enIds, expectedIds);
    EXPECT_EQ(zhTitles, (QStringList{
        QStringLiteral("文件"), QStringLiteral("采集"), QStringLiteral("图像"),
        QStringLiteral("增强与校准"), QStringLiteral("复原与融合"),
        QStringLiteral("测量"), QStringLiteral("工作区"),
        QStringLiteral("设置")
    }));
    EXPECT_EQ(enTitles, (QStringList{
        QStringLiteral("File"), QStringLiteral("Acquisition"), QStringLiteral("Image"),
        QStringLiteral("Enhance / Calibrate"), QStringLiteral("Restore / Fuse"),
        QStringLiteral("Measure"), QStringLiteral("Workspace"),
        QStringLiteral("Settings")
    }));
}

TEST(CtVisual, ReducedMotionSnapsImmediately) {
    auto &settings = ct::AppSettings::instance();
    const bool prevReduced = settings.reducedMotion();
    const auto restore = qScopeGuard([&]() {
        settings.setReducedMotion(prevReduced);
    });

    auto &tm = ct::ui::ThemeManager::instance();
    settings.setReducedMotion(false);
    EXPECT_EQ(tm.motionDurationMs(false), 80);
    EXPECT_EQ(tm.motionDurationMs(true), 120);

    settings.setReducedMotion(true);
    EXPECT_EQ(tm.motionDurationMs(false), 0);
    EXPECT_EQ(tm.motionDurationMs(true), 0);

    QObject host;
    ct::ui::SmoothTransitionHelper anim(&host);
    double observed = -1.0;
    anim.animateTo(1.0, true, [&](double v) { observed = v; });
    EXPECT_FALSE(anim.isRunning());
    EXPECT_DOUBLE_EQ(observed, 1.0);
    EXPECT_DOUBLE_EQ(anim.value(), 1.0);
}

TEST(CtVisual, OpenGLPrewarmPreventsFirstImageWindowRecreation) {
    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    // Confirm ImageModule::registerWith() installs the 1x1 OpenGL prewarm widget itself.
    auto *glPrewarm = shell.window()->findChild<QOpenGLWidget *>(QStringLiteral("OpenGLSurfacePrewarm"));
    ASSERT_NE(glPrewarm, nullptr);

    shell.window()->resize(1280, 720);
    shell.window()->show();
    pumpEvents(60);
    const WId beforeId = shell.window()->winId();
    EXPECT_NE(beforeId, WId(0));

    QString docId;
    ASSERT_TRUE(images.openSample(0, &docId));
    pumpEvents(80);
    EXPECT_EQ(shell.window()->winId(), beforeId)
        << "Opening first QOpenGLWidget image must not destroy/recreate top-level HWND";
    shell.closeDocument(docId);
    pumpEvents(40);
}

TEST(CtVisual, MouseClickDoesNotLeavePurpleFocusBorder) {
    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->resize(1280, 720);
    shell.window()->show();
    pumpEvents(50);

    QTabBar *tabBar = nullptr;
    for (QTabBar *candidate : shell.window()->findChildren<QTabBar *>()) {
        if (candidate && candidate->inherits("SARibbonTabBar")) {
            tabBar = candidate;
            break;
        }
    }
    ASSERT_NE(tabBar, nullptr);
    const QPoint tabPos = tabBar->rect().center();
    QMouseEvent pressTab(QEvent::MouseButtonPress, tabPos, tabBar->mapToGlobal(tabPos),
                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent relTab(QEvent::MouseButtonRelease, tabPos, tabBar->mapToGlobal(tabPos),
                       Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(tabBar, &pressTab);
    QApplication::sendEvent(tabBar, &relTab);
    pumpEvents(20);
    EXPECT_FALSE(tabBar->property("uiKeyboardFocus").toBool());

    auto *btn = new QPushButton(QStringLiteral("AuditBtn"), shell.window());
    btn->setProperty("variant", QStringLiteral("secondary"));
    btn->show();
    QMouseEvent pressBtn(QEvent::MouseButtonPress, btn->rect().center(),
                         btn->mapToGlobal(btn->rect().center()),
                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(btn, &pressBtn);
    btn->setFocus(Qt::MouseFocusReason);
    pumpEvents(20);
    EXPECT_FALSE(btn->property("uiKeyboardFocus").toBool());

    btn->clearFocus();
    pumpEvents(10);
    btn->setFocus(Qt::TabFocusReason);
    pumpEvents(20);
    EXPECT_TRUE(btn->property("uiKeyboardFocus").toBool());

    btn->clearFocus();
    pumpEvents(20);
    EXPECT_FALSE(btn->property("uiKeyboardFocus").toBool());
}

TEST(CtVisual, SafetyTitlebarFitsAt960Px150PercentAcrossLanguagesAndStates) {
    auto &tm = ct::ui::ThemeManager::instance();
    auto &settings = ct::AppSettings::instance();
    const int prevFontScale = settings.fontScale();
    const int prevDensity = settings.interfaceDensity();
    const int prevMode = tm.mode();
    const auto restore = qScopeGuard([&]() {
        settings.setFontScale(prevFontScale);
        settings.setInterfaceDensity(prevDensity);
        tm.applyAppearance(prevMode);
        ct::i18n::installTranslators(*qApp, QStringLiteral("zh_CN"));
    });

    const QString outDir = visualOutputDir();
    for (const QString &locale : {QStringLiteral("en_US"), QStringLiteral("zh_CN")}) {
        ct::i18n::installTranslators(*qApp, locale);
        settings.setFontScale(150);
        settings.setInterfaceDensity(1);
        tm.applyAppearance(2);

        const auto projDir = std::filesystem::path(outDir.toStdWString()) /
            (QStringLiteral("_pr5_960_%1").arg(locale)).toStdWString();
        std::error_code ec;
        std::filesystem::remove_all(projDir, ec);
        ct::acq::RuntimeOptions opts;
        opts.projectRoot = projDir;
        ct::acq::AcquisitionRuntime runtime(opts);
        runtime.devices().setActiveUser("engineer", ct::acq::UserRole::MaintenanceEngineer, false);

        workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
        ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
        ct::ImageModule images(shell);
        ct::DeviceModule devices(shell, &runtime);
        ASSERT_TRUE(shell.registerModule(images));
        ASSERT_TRUE(shell.registerModule(devices));

        auto *banner = devices.safetyBanner();
        ASSERT_NE(banner, nullptr);
        auto *beamOffBtn = banner->beamOffButton();
        auto *faultResetBtn = banner->faultResetButton();
        ASSERT_NE(beamOffBtn, nullptr);
        ASSERT_NE(faultResetBtn, nullptr);

        shell.window()->resize(960, 650);
        shell.window()->show();
        pumpEvents(80);

        auto *winBtnBar = shell.window()->findChild<QWidget *>(QStringLiteral("objSARibbonSystemButtonBar"));
        ASSERT_NE(winBtnBar, nullptr);
        auto *searchEdit = shell.window()->findChild<QLineEdit *>(QStringLiteral("CommandSearch"));
        auto *searchBtn = shell.window()->findChild<QToolButton *>(QStringLiteral("TitleSearchButton"));

        auto assertSafetyControlsReachable = [&](const QString &tag, bool expectReset) {
            const QRect winRect = shell.window()->rect();
            auto mapRectToWindow = [&](const QWidget *w) {
                return QRect(w->mapTo(shell.window(), QPoint(0, 0)), w->size());
            };
            const QRect bannerRect = mapRectToWindow(banner);
            EXPECT_TRUE(banner->isVisible()) << tag.toStdString();
            EXPECT_TRUE(winRect.contains(bannerRect))
                << tag.toStdString() << " banner=" << bannerRect.x() << "," << bannerRect.width()
                << " win=" << winRect.width();

            if (winBtnBar && winBtnBar->isVisible()) {
                const QRect winBtnsRect = mapRectToWindow(winBtnBar);
                EXPECT_FALSE(bannerRect.intersects(winBtnsRect)) << tag.toStdString();
            }
            if (searchBtn && searchBtn->isVisible()) {
                EXPECT_FALSE(bannerRect.intersects(mapRectToWindow(searchBtn))) << tag.toStdString();
            }
            if (searchEdit && searchEdit->isVisible()) {
                EXPECT_FALSE(bannerRect.intersects(mapRectToWindow(searchEdit))) << tag.toStdString();
            }

            EXPECT_TRUE(beamOffBtn->isVisible()) << tag.toStdString();
            const QRect beamRect = mapRectToWindow(beamOffBtn);
            EXPECT_GE(beamRect.width(), 40) << tag.toStdString();
            EXPECT_GE(beamRect.height(), 20) << tag.toStdString();
            EXPECT_TRUE(winRect.contains(beamRect)) << tag.toStdString();
            QWidget *hitBeam = shell.window()->childAt(beamRect.center());
            EXPECT_TRUE(hitBeam == beamOffBtn || (hitBeam && beamOffBtn->isAncestorOf(hitBeam)))
                << tag.toStdString();

            if (expectReset) {
                EXPECT_TRUE(faultResetBtn->isVisible()) << tag.toStdString();
                const QRect resetRect = mapRectToWindow(faultResetBtn);
                EXPECT_GE(resetRect.width(), 40) << tag.toStdString();
                EXPECT_TRUE(winRect.contains(resetRect)) << tag.toStdString();
                QWidget *hitReset = shell.window()->childAt(resetRect.center());
                EXPECT_TRUE(hitReset == faultResetBtn || (hitReset && faultResetBtn->isAncestorOf(hitReset)))
                    << tag.toStdString();
                EXPECT_FALSE(beamRect.intersects(resetRect)) << tag.toStdString();
            }
        };

        // 1. Idle state (Engineer + Lock button)
        banner->refreshFromRuntime();
        pumpEvents(60);
        assertSafetyControlsReachable(locale + QStringLiteral("-idle"), false);

        // 2. X-RAY ON emission state
        ct::acq::DeviceLease lease;
        ASSERT_TRUE(runtime.devices()
                        .acquireLease("pr5-960-xray", ct::acq::SystemState::Acquiring, true, false, false, &lease)
                        .ok());
        const ct::acq::CommandRequest req{runtime.devices().nextCommandId(), "S300", "pr5Test", lease};
        ASSERT_TRUE(runtime.s300().configure(120.0, 180.0, req).ok());
        ASSERT_TRUE(runtime.s300().prepare(req).ok());
        ASSERT_TRUE(runtime.s300().requestXRayOn(req).ok());
        banner->refreshFromRuntime();
        pumpEvents(60);
        EXPECT_EQ(banner->bannerState(), QStringLiteral("xray"));
        assertSafetyControlsReachable(locale + QStringLiteral("-xray"), false);
        beamOffBtn->click();
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 3000) {
            pumpEvents(10);
            if (!runtime.s300().snapshot().xrayActualOn.value_or(false)) break;
        }
        (void)runtime.devices().releaseLease(lease.leaseId, ct::acq::SystemState::Idle);

        // 3. FaultLocked state (worst-case badge + detail + Reset Fault + Beam Off)
        runtime.safetyAdapter().setDoorClosedAndLocked(false);
        timer.restart();
        while (timer.elapsed() < 3000 &&
               runtime.devices().systemState() != ct::acq::SystemState::FaultLocked) {
            pumpEvents(10);
        }
        ASSERT_EQ(runtime.devices().systemState(), ct::acq::SystemState::FaultLocked);
        banner->refreshFromRuntime();
        pumpEvents(80);
        EXPECT_EQ(banner->bannerState(), QStringLiteral("fault"));
        assertSafetyControlsReachable(locale + QStringLiteral("-fault"), true);
        EXPECT_TRUE(shell.window()->grab().save(
            QDir(outDir).filePath(QStringLiteral("fault-960-150-%1.png").arg(locale))));

        runtime.safetyAdapter().setDoorClosedAndLocked(true);
        faultResetBtn->click();
        timer.restart();
        while (timer.elapsed() < 3000 &&
               runtime.devices().systemState() != ct::acq::SystemState::Idle) {
            pumpEvents(10);
        }
    }
}

TEST(CtVisual, EmptyWorkspaceGuideActionsReachableAt960Px150Percent) {
    auto &tm = ct::ui::ThemeManager::instance();
    auto &settings = ct::AppSettings::instance();
    const int prevFontScale = settings.fontScale();
    const int prevDensity = settings.interfaceDensity();
    const int prevMode = tm.mode();
    const auto restore = qScopeGuard([&]() {
        settings.setFontScale(prevFontScale);
        settings.setInterfaceDensity(prevDensity);
        tm.applyAppearance(prevMode);
        ct::i18n::installTranslators(*qApp, QStringLiteral("zh_CN"));
    });

    const QString outDir = visualOutputDir();
    for (const QString &locale : {QStringLiteral("en_US"), QStringLiteral("zh_CN")}) {
        ct::i18n::installTranslators(*qApp, locale);
        settings.setFontScale(150);
        settings.setInterfaceDensity(1);
        tm.applyAppearance(2);

        const auto projDir = std::filesystem::path(outDir.toStdWString()) /
            (QStringLiteral("_pr5_guide_%1").arg(locale)).toStdWString();
        std::error_code ec;
        std::filesystem::remove_all(projDir, ec);
        ct::acq::RuntimeOptions opts;
        opts.projectRoot = projDir;
        ct::acq::AcquisitionRuntime runtime(opts);

        workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
        ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
        ct::ImageModule images(shell);
        ct::DeviceModule devices(shell, &runtime);
        ASSERT_TRUE(shell.registerModule(images));
        ASSERT_TRUE(shell.registerModule(devices));

        // Leave both default left (FileExplorer) and right (Device) docks open with 0 documents
        shell.window()->resize(960, 650);
        shell.window()->show();
        pumpEvents(80);

        auto *guide = shell.emptyWorkspaceWidget();
        ASSERT_NE(guide, nullptr);
        EXPECT_TRUE(guide->isVisible());
        auto *host = shell.window()->findChild<workbench::DocumentHost *>();
        ASSERT_NE(host, nullptr);
        auto *openBtn = guide->findChild<QPushButton *>(QStringLiteral("EmptyGuideOpenBtn"));
        auto *rawBtn = guide->findChild<QPushButton *>(QStringLiteral("EmptyGuideRawBtn"));
        auto *demoBtn = guide->findChild<QPushButton *>(QStringLiteral("EmptyGuideDemoBtn"));
        ASSERT_TRUE(openBtn && rawBtn && demoBtn);

        auto mapRectToWindow = [&](const QWidget *w) {
            return QRect(w->mapTo(shell.window(), QPoint(0, 0)), w->size());
        };
        auto visibleClippedRect = [&](const QWidget *w) {
            QRect r = mapRectToWindow(w);
            for (const QWidget *anc = w->parentWidget(); anc; anc = anc->parentWidget()) {
                r = r.intersected(mapRectToWindow(anc));
                if (anc == shell.window()) break;
            }
            return r;
        };

        const auto checkReachable = [&] {
            const QRect hostRect = mapRectToWindow(host);
            EXPECT_GT(hostRect.width(), 100);
            std::vector<QRect> buttonRects;
            for (QPushButton *btn : {openBtn, rawBtn, demoBtn}) {
                const QString tag = locale + QLatin1Char('/') + btn->objectName();
                EXPECT_TRUE(btn->isVisible()) << tag.toStdString();
                const QRect r = mapRectToWindow(btn);
                const QRect clipped = visibleClippedRect(btn);
                EXPECT_GE(r.width(), 40) << tag.toStdString();
                EXPECT_GE(r.height(), 24) << tag.toStdString();
                EXPECT_EQ(clipped, r)
                    << tag.toStdString() << " clipped=" << clipped.width() << "x" << clipped.height()
                    << " r=" << r.width() << "x" << r.height();
                EXPECT_TRUE(hostRect.contains(r))
                    << tag.toStdString() << " host=" << hostRect.x() << "," << hostRect.width()
                    << " r=" << r.x() << "," << r.width();
                QWidget *hit = shell.window()->childAt(r.center());
                EXPECT_TRUE(hit == btn || (hit && btn->isAncestorOf(hit))) << tag.toStdString();
                buttonRects.push_back(r);
            }
            EXPECT_FALSE(buttonRects[0].intersects(buttonRects[1]));
            EXPECT_FALSE(buttonRects[1].intersects(buttonRects[2]));
            EXPECT_FALSE(buttonRects[0].intersects(buttonRects[2]));
        };
        checkReachable();

        EXPECT_TRUE(shell.window()->grab().save(
            QDir(outDir).filePath(QStringLiteral("guide-960-150-%1.png").arg(locale))));

        // A wider window need not have a wide document host with both docks open.
        settings.setFontScale(100);
        tm.applyAppearance(2);
        shell.window()->resize(1280, 720);
        pumpEvents(80);
        shell.applyInitialPanelSizes();
        pumpEvents(80);
        checkReachable();

        // Test the transition to a wide document area separately. A runner
        // can leave only 368px for the document with both dock areas open.
        // Collapse the side panels through the shell, as a user would, rather
        // than forcing a child wider than its parent on a small desktop.
        for (const auto *panel : {"panel.files", "panel.source", "panel.detector",
                                  "panel.motion", "panel.scan"}) {
            ASSERT_TRUE(shell.setPanelVisible(QString::fromLatin1(panel), false));
        }
        pumpEvents(80);
        SCOPED_TRACE(locale.toStdString() + " host width=" + std::to_string(host->width()));
        ASSERT_GE(host->width(), 800);
        checkReachable();
        const QRect wideOpen = mapRectToWindow(openBtn);
        const QRect wideRaw = mapRectToWindow(rawBtn);
        const QRect wideDemo = mapRectToWindow(demoBtn);
        EXPECT_EQ(wideOpen.y(), wideRaw.y());
        EXPECT_EQ(wideRaw.y(), wideDemo.y());
        for (auto *btn : {openBtn, rawBtn, demoBtn}) {
            EXPECT_FALSE(btn->text().isEmpty());
            EXPECT_EQ(btn->text(), btn->accessibleName());
        }
    }
}

TEST(CtVisual, Varex4343DetectorPanelAndCenterDialogRenderCleanly) {
    const QString outDir = visualOutputDir();
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());

    ct::acq::RuntimeOptions rtOpts;
    rtOpts.useRealHardware = false;
    rtOpts.projectRoot = std::filesystem::path(tempDir.path().toStdWString()) / L"varex_ui_proj";
    ct::acq::AcquisitionRuntime runtime(rtOpts);
    runtime.devices().setActiveUser("engineer", ct::acq::UserRole::MaintenanceEngineer, false);

    auto &tm = ct::ui::ThemeManager::instance();
    const int prevMode = tm.mode();
    const auto restoreTheme = qScopeGuard([&]() { tm.applyAppearance(prevMode); });

    // Capture Varex 4343HE Management Center (all 3 tabs in Dark + Tab 0 in Light)
    tm.applyAppearance(2);
    {
        ct::Varex4343Dialog dlg(&runtime);
        dlg.show();
        for (int tab = 0; tab < 3; ++tab) {
            dlg.selectTab(tab);
            dlg.refreshFromRuntime();
            pumpEvents(60);
            EXPECT_TRUE(dlg.grab().save(
                QDir(outDir).filePath(QStringLiteral("varex4343-center-tab%1-dark.png").arg(tab))));
        }

        tm.applyAppearance(1);
        for (int tab = 0; tab < 2; ++tab) {
            dlg.selectTab(tab);
            dlg.refreshFromRuntime();
            pumpEvents(60);
            EXPECT_TRUE(dlg.grab().save(
                QDir(outDir).filePath(QStringLiteral("varex4343-center-tab%1-light.png").arg(tab))));
        }
    }

    // Capture upgraded DetectorAuxPanel in Device Ribbon workspace (Dark + Light)
    tm.applyAppearance(2);
    {
        workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
        ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
        ct::ImageModule images(shell);
        ct::DeviceModule devices(shell, &runtime);
        ct::LogModule logs(shell, &runtime);
        ct::SettingsModule settingsMod(shell, &runtime);
        ASSERT_TRUE(shell.registerModule(images));
        ASSERT_TRUE(shell.registerModule(devices));
        ASSERT_TRUE(shell.registerModule(logs));
        ASSERT_TRUE(shell.registerModule(settingsMod));
        shell.window()->resize(1440, 860);
        shell.window()->show();
        shell.applyInitialPanelSizes();
        shell.setCurrentPageById(QString::fromLatin1(ct::pages::kDevice));
        shell.setPanelVisible(QStringLiteral("panel.detector"), true);
        devices.refreshPanelsAndLiveStream();
        pumpEvents(80);
        EXPECT_TRUE(shell.window()->grab().save(
            QDir(outDir).filePath(QStringLiteral("varex4343-device-page-dark.png"))));

        tm.applyAppearance(1);
        devices.refreshPanelsAndLiveStream();
        pumpEvents(80);
        EXPECT_TRUE(shell.window()->grab().save(
            QDir(outDir).filePath(QStringLiteral("varex4343-device-page-light.png"))));
    }
}

TEST(CtVisual, S300SourcePanelAndCenterDialogRenderCleanly) {
    const QString outDir = visualOutputDir();
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());

    ct::acq::RuntimeOptions rtOpts;
    rtOpts.useRealHardware = false;
    rtOpts.projectRoot = std::filesystem::path(tempDir.path().toStdWString()) / L"s300_ui_proj";
    ct::acq::AcquisitionRuntime runtime(rtOpts);
    runtime.devices().setActiveUser("engineer", ct::acq::UserRole::MaintenanceEngineer, false);

    auto &tm = ct::ui::ThemeManager::instance();
    const int prevMode = tm.mode();
    const auto restoreTheme = qScopeGuard([&]() { tm.applyAppearance(prevMode); });

    // Capture X-RAY WorX S300 Management Center (all 3 tabs in Dark + Tabs 0 & 1 in Light)
    tm.applyAppearance(2);
    {
        ct::XRayWorXDialog dlg(&runtime);
        dlg.show();
        for (int tab = 0; tab < 3; ++tab) {
            dlg.selectTab(tab);
            dlg.refreshFromRuntime();
            pumpEvents(60);
            EXPECT_TRUE(dlg.grab().save(
                QDir(outDir).filePath(QStringLiteral("s300-center-tab%1-dark.png").arg(tab))));
        }

        tm.applyAppearance(1);
        for (int tab = 0; tab < 2; ++tab) {
            dlg.selectTab(tab);
            dlg.refreshFromRuntime();
            pumpEvents(60);
            EXPECT_TRUE(dlg.grab().save(
                QDir(outDir).filePath(QStringLiteral("s300-center-tab%1-light.png").arg(tab))));
        }
    }

    // Capture upgraded SourceControlPanel + X-RAY WorX S300 Ribbon button in Device page
    tm.applyAppearance(2);
    {
        workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
        ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
        ct::ImageModule images(shell);
        ct::DeviceModule devices(shell, &runtime);
        ct::LogModule logs(shell, &runtime);
        ct::SettingsModule settingsMod(shell, &runtime);
        ASSERT_TRUE(shell.registerModule(images));
        ASSERT_TRUE(shell.registerModule(devices));
        ASSERT_TRUE(shell.registerModule(logs));
        ASSERT_TRUE(shell.registerModule(settingsMod));
        shell.window()->resize(1440, 860);
        shell.window()->show();
        shell.applyInitialPanelSizes();
        shell.setCurrentPageById(QString::fromLatin1(ct::pages::kDevice));
        shell.setPanelVisible(QStringLiteral("panel.source"), true);
        devices.refreshPanelsAndLiveStream();
        pumpEvents(80);
        EXPECT_TRUE(shell.window()->grab().save(
            QDir(outDir).filePath(QStringLiteral("s300-device-page-dark.png"))));

        tm.applyAppearance(1);
        devices.refreshPanelsAndLiveStream();
        pumpEvents(80);
        EXPECT_TRUE(shell.window()->grab().save(
            QDir(outDir).filePath(QStringLiteral("s300-device-page-light.png"))));
    }
}

TEST(CtVisual, UnifiedDeviceManagementAndStatusPillsRenderCleanly) {
    const QString outDir = visualOutputDir();
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());

    ct::acq::RuntimeOptions rtOpts;
    rtOpts.useRealHardware = false;
    rtOpts.projectRoot = std::filesystem::path(tempDir.path().toStdWString()) / L"unified_dev_mgmt_proj";
    ct::acq::AcquisitionRuntime runtime(rtOpts);
    runtime.devices().setActiveUser("engineer", ct::acq::UserRole::MaintenanceEngineer, false);

    auto &tm = ct::ui::ThemeManager::instance();
    const int prevMode = tm.mode();
    const auto restoreTheme = qScopeGuard([&]() { tm.applyAppearance(prevMode); });

    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell, &runtime);
    ct::LogModule logs(shell, &runtime);
    ct::SettingsModule settingsMod(shell, &runtime);
    ASSERT_TRUE(shell.registerModule(images));
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(logs));
    ASSERT_TRUE(shell.registerModule(settingsMod));
    shell.window()->resize(1440, 860);
    shell.window()->show();
    shell.applyInitialPanelSizes();
    shell.setCurrentPageById(QString::fromLatin1(ct::pages::kDevice));

    // Verify 3 bottom-left status pills exist and open unified DeviceManagementPage
    EXPECT_NE(shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.plc")), nullptr);
    EXPECT_NE(shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.source")), nullptr);
    EXPECT_NE(shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.detector")), nullptr);

    for (const auto &[mode, suffix] : std::vector<std::pair<int, QString>>{
             {2, QStringLiteral("dark")}, {1, QStringLiteral("light")}}) {
        tm.applyAppearance(mode);
        for (int tab = 0; tab < 3; ++tab) {
            devices.openDeviceManagementPage(tab);
            devices.refreshPanelsAndLiveStream();
            pumpEvents(80);
            EXPECT_TRUE(shell.window()->grab().save(
                QDir(outDir).filePath(QStringLiteral("device-mgmt-tab%1-%2.png").arg(tab).arg(suffix))));
        }
    }
}

TEST(CtVisual, HelicalReconStudioRendersCleanlyInDarkAndLight) {
    const QString outDir = visualOutputDir();
    auto &tm = ct::ui::ThemeManager::instance();
    const int prevMode = tm.mode();
    const auto restoreTheme = qScopeGuard([&]() { tm.applyAppearance(prevMode); });

    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->resize(1440, 860);
    shell.window()->show();
    shell.setCurrentPageById(QString::fromLatin1(ct::pages::kFile));
    pumpEvents(80);

    ASSERT_TRUE(shell.commands().execute(QStringLiteral("ct.recon.helical")));
    pumpEvents(120);

    QWidget *studio = ct::findHelicalReconStudio(shell.window());
    ASSERT_NE(studio, nullptr);
    EXPECT_EQ(studio, shell.documentWidget(QStringLiteral("recon.studio")));
    EXPECT_TRUE(studio->isVisible());

    const QString realDir = qEnvironmentVariable("CT_HELICAL_REAL_VISUAL_DIR");
    if (!realDir.isEmpty() && QDir(realDir).exists()) {
        if (auto *edit = studio->findChild<QLineEdit *>(QStringLiteral("HelicalInputDirEdit"))) {
            edit->setText(realDir);
        }
        if (auto *btn = studio->findChild<QPushButton *>(QStringLiteral("HelicalLoadBtn"))) {
            btn->click();
        }
        QElapsedTimer wait;
        wait.start();
        while (wait.elapsed() < 25000) {
            pumpEvents(120);
            auto *badge = studio->findChild<QLabel *>(QStringLiteral("PanelBadge"));
            if (badge && (badge->text().contains(QStringLiteral("总览就绪")) ||
                          badge->text().contains(QStringLiteral("Scouts Ready")) ||
                          badge->text().contains(QStringLiteral("失败")) ||
                          badge->text().contains(QStringLiteral("Failed")))) {
                break;
            }
        }
        pumpEvents(150);
    }

    tm.applyAppearance(2); // Dark
    pumpEvents(120);
    auto *modalityCombo = studio->findChild<QComboBox *>(QStringLiteral("HelicalReconModalityCombo"));
    ASSERT_NE(modalityCombo, nullptr);

    // 1) Cone-Beam (CBCT · LEAP) mode in Dark theme
    modalityCombo->setCurrentIndex(0);
    pumpEvents(120);
    const QImage darkCbctImg = studio->grab().toImage();
    EXPECT_TRUE(darkCbctImg.save(QDir(outDir).filePath(QStringLiteral("recon-studio-cbct-dark.png"))));
    EXPECT_TRUE(shell.window()->grab().save(QDir(outDir).filePath(QStringLiteral("helical-recon-ribbon-dark.png"))));

    if (auto *ptabs = studio->findChild<QTabWidget *>(QStringLiteral("HelicalParamTabs"))) {
        for (int ti = 1; ti < ptabs->count(); ++ti) {
            ptabs->setCurrentIndex(ti);
            pumpEvents(80);
            EXPECT_TRUE(studio->grab().save(QDir(outDir).filePath(QStringLiteral("recon-studio-cbct-tab%1-dark.png").arg(ti))));
        }
        // Standalone 1300x800 Direct-mode check for review 6541726490 UI item:
        // verify BOTH centerSourceLabel_ and corResultLabel_ have real non-zero painted width & height!
        if (auto *studioDlg = dynamic_cast<ct::detail::HelicalReconStudioDialog *>(studio)) {
            shell.window()->resize(1300, 800);
            ptabs->setCurrentIndex(1);
            studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
            pumpEvents(100);
            EXPECT_TRUE(studioDlg->isCenterSourceVisibleInUi());
            EXPECT_GE(studioDlg->centerSourceLabelSizeInUi().width(), 160);
            EXPECT_GE(studioDlg->centerSourceLabelSizeInUi().height(), 16);
            EXPECT_FALSE(studioDlg->centerSourceTextInUi().trimmed().isEmpty());
            EXPECT_TRUE(studioDlg->isCorResultVisibleInUi());
            EXPECT_GE(studioDlg->corResultLabelSizeInUi().width(), 160);
            EXPECT_GE(studioDlg->corResultLabelSizeInUi().height(), 16);
            EXPECT_FALSE(studioDlg->corResultTextInUi().trimmed().isEmpty());
            EXPECT_TRUE(studio->grab().save(QDir(outDir).filePath(QStringLiteral("recon-studio-direct-standalone-1300x800-dark.png"))));
            studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AutoCalibrate);
            shell.window()->resize(1440, 860);
            pumpEvents(60);
        }
        ptabs->setCurrentIndex(0);
        pumpEvents(60);
    }

    // 2) Helical (Native Katsevich) mode in Dark theme
    modalityCombo->setCurrentIndex(1);
    pumpEvents(120);
    const QImage darkImg = studio->grab().toImage();
    EXPECT_TRUE(darkImg.save(QDir(outDir).filePath(QStringLiteral("helical-recon-studio-dark.png"))));

    // 2a) Fan-Beam & Laminography CL panels in Dark theme
    modalityCombo->setCurrentIndex(2);
    pumpEvents(100);
    EXPECT_TRUE(studio->grab().save(QDir(outDir).filePath(QStringLiteral("recon-studio-fan-dark.png"))));
    modalityCombo->setCurrentIndex(3);
    pumpEvents(100);
    EXPECT_TRUE(studio->grab().save(QDir(outDir).filePath(QStringLiteral("recon-studio-cl-dark.png"))));
    modalityCombo->setCurrentIndex(1);
    pumpEvents(80);

    // 2b) Batch Queue tab in Dark theme
    if (auto *vtabs = studio->findChild<QTabWidget *>(QStringLiteral("HelicalViewTabs"))) {
        if (vtabs->count() >= 3) {
            vtabs->setCurrentIndex(2);
            pumpEvents(100);
            EXPECT_TRUE(studio->grab().save(QDir(outDir).filePath(QStringLiteral("recon-studio-batch-queue-dark.png"))));
            vtabs->setCurrentIndex(0);
            pumpEvents(60);
        }
    }

    if (auto *overlayCombo = studio->findChild<QComboBox *>(QStringLiteral("HelicalScoutOverlayCombo"))) {
        overlayCombo->setCurrentIndex(1); // DualColor (Cyan 0/90 + Amber 180/270)
        pumpEvents(120);
        EXPECT_TRUE(studio->grab().save(QDir(outDir).filePath(QStringLiteral("helical-recon-dualcolor-dark.png"))));
        overlayCombo->setCurrentIndex(0); // Restore MaxEnvelope
        pumpEvents(80);
    }

    // 3) Light theme: CBCT (Geometry + Artifacts tab), Helical, and Batch Queue
    tm.applyAppearance(1); // Light
    modalityCombo->setCurrentIndex(0);
    pumpEvents(120);
    const QImage lightCbctImg = studio->grab().toImage();
    EXPECT_TRUE(lightCbctImg.save(QDir(outDir).filePath(QStringLiteral("recon-studio-cbct-light.png"))));
    if (auto *ptabs = studio->findChild<QTabWidget *>(QStringLiteral("HelicalParamTabs"))) {
        ptabs->setCurrentIndex(2); // Artifacts tab (BHC presets/slider/Auto-BHC + MAR)
        pumpEvents(100);
        EXPECT_TRUE(studio->grab().save(QDir(outDir).filePath(QStringLiteral("recon-studio-artifacts-light.png"))));
        ptabs->setCurrentIndex(0);
        pumpEvents(60);
    }

    modalityCombo->setCurrentIndex(1);
    pumpEvents(120);
    const QImage lightImg = studio->grab().toImage();
    EXPECT_TRUE(lightImg.save(QDir(outDir).filePath(QStringLiteral("helical-recon-studio-light.png"))));

    if (auto *vtabs = studio->findChild<QTabWidget *>(QStringLiteral("HelicalViewTabs"))) {
        if (vtabs->count() >= 3) {
            vtabs->setCurrentIndex(2);
            pumpEvents(100);
            EXPECT_TRUE(studio->grab().save(QDir(outDir).filePath(QStringLiteral("recon-studio-batch-queue-light.png"))));
            vtabs->setCurrentIndex(0);
            pumpEvents(60);
        }
    }

    EXPECT_LT(meanLuminance(darkCbctImg), 110.0);
    EXPECT_LT(meanLuminance(darkImg), 110.0);
    EXPECT_GT(meanLuminance(lightCbctImg), 170.0);
    EXPECT_GT(meanLuminance(lightImg), 170.0);
    shell.closeDocument(QStringLiteral("recon.studio"));
    pumpEvents(60);
}

TEST(CtVisual, DockedReconStudioAndRibbonCollapse) {
    const QString outDir = visualOutputDir();
    auto &tm = ct::ui::ThemeManager::instance();
    const int prevMode = tm.mode();
    const auto restoreTheme = qScopeGuard([&]() { tm.applyAppearance(prevMode); });

    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.setRibbonCollapsed(false);
    shell.window()->resize(1440, 860);
    shell.window()->show();
    tm.applyAppearance(2); // Dark
    pumpEvents(100);

    // 1) Open CT Reconstruction as a single-instance docked document tab
    ASSERT_TRUE(shell.commands().execute(QStringLiteral("ct.recon.helical")));
    pumpEvents(120);
    QWidget *studio = shell.documentWidget(QStringLiteral("recon.studio"));
    ASSERT_NE(studio, nullptr);
    EXPECT_EQ(studio, ct::findHelicalReconStudio(shell.window()));
    EXPECT_EQ(shell.activeDocumentId(), QStringLiteral("recon.studio"));
    // Re-executing activates existing tab without creating a duplicate
    ASSERT_TRUE(shell.commands().execute(QStringLiteral("ct.recon.helical")));
    pumpEvents(60);
    EXPECT_EQ(shell.documentIds().count(QStringLiteral("recon.studio")), 1);

    auto *ribbon = shell.window()->findChild<QWidget *>(QStringLiteral("SARibbonBar"));
    if (!ribbon) ribbon = shell.window()->findChild<QWidget *>(QStringLiteral("RibbonCollapseButton"));
    auto *collapseBtn = shell.window()->findChild<QToolButton *>(QStringLiteral("RibbonCollapseButton"));
    ASSERT_NE(collapseBtn, nullptr);
    EXPECT_TRUE(collapseBtn->isVisible());
    EXPECT_FALSE(shell.isRibbonCollapsed());

    const int expandedStudioH = studio->height();
    EXPECT_TRUE(shell.window()->grab().save(
        QDir(outDir).filePath(QStringLiteral("docked-recon-ribbon-expanded-dark.png"))));

    // 2) Collapse Ribbon via the right-edge button and verify workspace expands + workspace action stays synced
    collapseBtn->click();
    pumpEvents(140);
    EXPECT_TRUE(shell.isRibbonCollapsed());
    if (QAction *wsAct = shell.commands().action(QStringLiteral("ct.workspace.ribbon_collapse"))) {
        EXPECT_TRUE(wsAct->isChecked());
    }
    EXPECT_GT(studio->height(), expandedStudioH + 40);
    EXPECT_TRUE(shell.window()->grab().save(
        QDir(outDir).filePath(QStringLiteral("docked-recon-ribbon-collapsed-dark.png"))));

    // 2b) With NO image window open, triggering Esc/Pan must NOT raise an error status,
    //     and floating the sole recon.studio document must succeed cleanly.
    shell.showStatusMessage(QString(), false, 0);
    EXPECT_TRUE(shell.commands().execute(QStringLiteral("ct.measure.pan")));
    pumpEvents(60);
    if (auto *msgLabel = shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_message"))) {
        EXPECT_FALSE(msgLabel->property("error").toBool());
    }
    ASSERT_TRUE(shell.floatDocument(QStringLiteral("recon.studio")));
    pumpEvents(100);
    EXPECT_NE(qobject_cast<ads::CFloatingDockContainer *>(studio->window()), nullptr);
    ASSERT_TRUE(shell.dockDocument(QStringLiteral("recon.studio")));
    pumpEvents(100);

    // 3) Split docked CT Reconstruction Studio side-by-side with an image document
    QString imgId;
    ASSERT_TRUE(images.openSample(0, &imgId));
    pumpEvents(100);
    ASSERT_TRUE(shell.splitDocument(QStringLiteral("recon.studio"), Qt::Horizontal));
    pumpEvents(140);
    EXPECT_GE(shell.documentAreaCount(), 2);
    // Verify narrow-split scout canvases are not clipped by splitter and empty-state text fits vertically
    {
        const auto canvases = studio->findChildren<ct::detail::OrthogonalRoiCanvas *>();
        ASSERT_EQ(canvases.size(), 2);
        for (auto *cv : canvases) {
            ASSERT_NE(cv, nullptr);
            EXPECT_TRUE(cv->isVisible());
            const QRect visRect = cv->visibleRegion().boundingRect();
            EXPECT_GE(visRect.height(), cv->height() - 2) << "Scout canvas clipped by parent splitter";
            const QRectF textBox = QRectF(cv->rect()).adjusted(12.0, 26.0, -12.0, -8.0);
            const QRectF textBounds = QFontMetricsF(cv->font()).boundingRect(
                textBox, Qt::AlignCenter | Qt::TextWordWrap, cv->currentPlaceholderText());
            EXPECT_LE(textBounds.height(), textBox.height() + 1.0)
                << "Empty-state text overflows canvas height in narrow split pane";
        }
    }
    EXPECT_TRUE(shell.window()->grab().save(
        QDir(outDir).filePath(QStringLiteral("docked-recon-split-image-dark.png"))));

    // 3b) Real Qt studio batch queue TX-offset preservation (+6 / -6 / 0 mm) on ROI-only edit + cross-row isolation
    {
        auto *studioDlg = dynamic_cast<ct::detail::HelicalReconStudioDialog *>(studio);
        ASSERT_NE(studioDlg, nullptr);
        QTemporaryDir txTmp;
        ASSERT_TRUE(txTmp.isValid());

        auto makeTxGeom = [](double txActualMm) {
            ct::recon::ReconGeometry g;
            g.modality = ct::recon::ReconModality::ConeBeam;
            g.sodMm = 160.0;
            g.sddMm = 320.0;
            g.detCols = 64;
            g.detRows = 64;
            g.pixelWidthMm = 1.6;
            g.pixelHeightMm = 1.6;
            g.voxelWidthMm = 0.8;
            g.voxelHeightMm = 0.8;
            g.uCorPx = 33.5;
            g.vCenterPx = 28.5;
            g.totalFrames = 36;
            g.projsPerTurn = 36;
            g.angularSpanDeg = 360.0;
            g.verticalFlip = false;
            g.forceRawBinary = true;
            g.rawPixelType = ct::recon::RawProjectionPixelType::Float32;
            g.rawHeaderBytes = 0;
            g.darkFlat.airMode = ct::recon::AirFieldMode::FixedScalar;
            g.darkFlat.airFixedValue = 20000.0;
            g.darkFlat.perViewAirDriftNorm = false;
            g.txOffset.txCenterMm = -201.53;
            g.txOffset.txActualMm = txActualMm;
            g.txOffset.txSignToDetectorU = +1;
            g.txOffset.enabled = (std::abs(txActualMm - g.txOffset.txCenterMm) > 1e-6);
            g.offsetScan = g.txOffset.enabled;
            return g;
        };

        const ct::recon::ReconRoiBox fullRoi{-25.6, 25.6, -25.6, 25.6, -25.6, 25.6};
        const ct::recon::ReconRoiBox manualRoi{4.0, 16.0, -15.0, -3.0, -1.0, 11.0};
        const int nx = fullRoi.nx(0.8), ny = fullRoi.ny(0.8), nz = fullRoi.nz(0.8);
        std::vector<float> vol(static_cast<std::size_t>(nx) * ny * nz, 0.0f);
        for (int iz = 0; iz < nz; ++iz) {
            const double z = fullRoi.zMinMm + (iz + 0.5) * 0.8;
            if (z < 1.0 || z > 9.0) continue;
            for (int iy = 0; iy < ny; ++iy) {
                const double y = fullRoi.yMinMm + (iy + 0.5) * 0.8;
                if (y < -13.0 || y > -5.0) continue;
                for (int ix = 0; ix < nx; ++ix) {
                    const double x = fullRoi.xMinMm + (ix + 0.5) * 0.8;
                    if (x >= 6.0 && x <= 14.0) {
                        vol[(static_cast<std::size_t>(iz) * ny + static_cast<std::size_t>(iy)) * nx + ix] = 0.08f;
                    }
                }
            }
        }

        ct::recon::LeapReconBackend leapCpu(/*forceCpu=*/true);
        const std::vector<double> txActuals = {-195.53, -207.53, -201.53}; // +6, -6, 0 mm
        std::vector<ct::recon::BatchQueueItem> queueItems;
        for (std::size_t k = 0; k < txActuals.size(); ++k) {
            ct::recon::BatchQueueItem item;
            item.displayName = QStringLiteral("tx_item_%1").arg(k);
            item.inputDir = txTmp.filePath(item.displayName);
            item.useCustomGeometry = true;
            item.customGeometry = makeTxGeom(txActuals[k]);
            item.autoCor = false;
            item.manualCorPx = 33.5;
            item.autoRoi = false;
            item.manualRoi = fullRoi;
            queueItems.push_back(item);
        }
        studioDlg->setBatchQueueItems(queueItems, 0);

        for (int row = 0; row < 3; ++row) {
            const auto origGeom = studioDlg->batchQueueItems()[static_cast<std::size_t>(row)].customGeometry;
            studioDlg->setBatchQueueItems(studioDlg->batchQueueItems(), row);
            studioDlg->applyGeometryToUi(origGeom);
            studioDlg->applyRoiToUi(manualRoi);
            studioDlg->saveConfigToBatchRow();
            const auto &saved = studioDlg->batchQueueItems()[static_cast<std::size_t>(row)];
            EXPECT_EQ(saved.customGeometry.txOffset.enabled, origGeom.txOffset.enabled);
            EXPECT_NEAR(saved.customGeometry.txOffset.effectiveTauMm(), origGeom.txOffset.effectiveTauMm(), 1e-6);
            EXPECT_NEAR(saved.manualRoi.xMinMm, manualRoi.xMinMm, 1e-3);
            EXPECT_NEAR(saved.manualRoi.yMinMm, manualRoi.yMinMm, 1e-3);
        }

        // Verify +6 mm saved geometry matches original projections in both scouts and CPU volume reconstruction
        {
            const auto &savedPos = studioDlg->batchQueueItems()[0].customGeometry;
            const auto fp = leapCpu.forwardProjectVolume(savedPos, fullRoi, vol, ct::recon::HardwareProfile::CpuOnly);
            ASSERT_TRUE(fp.ok);
            QDir().mkpath(txTmp.filePath(QStringLiteral("tx_proj_pos6")));
            ct::recon::ReconDatasetInfo ds;
            ds.valid = true;
            ds.directory = txTmp.filePath(QStringLiteral("tx_proj_pos6"));
            ds.format = ct::recon::ProjectionFormat::RawBinary;
            ds.inferredModality = ct::recon::ReconModality::ConeBeam;
            const std::size_t fn = 64 * 64;
            for (int f = 0; f < savedPos.totalFrames; ++f) {
                std::vector<float> raw(fn);
                for (std::size_t i = 0; i < fn; ++i) raw[i] = 20000.0f * std::exp(-fp.projections[static_cast<std::size_t>(f) * fn + i]);
                const QString p = QDir(ds.directory).filePath(QStringLiteral("p_%1.raw").arg(f, 3, 10, QLatin1Char('0')));
                QFile outF(p);
                ASSERT_TRUE(outF.open(QIODevice::WriteOnly));
                outF.write(reinterpret_cast<const char *>(raw.data()), static_cast<qint64>(raw.size() * sizeof(float)));
                ds.framePaths.push_back(p);
            }
            ds.detectedGeometry = savedPos;
            const std::vector<float> air(fn, 20000.0f);
            const auto sc = leapCpu.buildOrthogonalScouts(ds, savedPos, {}, air);
            ASSERT_TRUE(sc.ok);
            const auto sl = leapCpu.reconstructSingleSlice(ds, savedPos, manualRoi, {}, air, 5.0, ct::recon::HardwareProfile::CpuOnly);
            ASSERT_TRUE(sl.ok);
            double sum = 0.0;
            int cnt = 0;
            for (int iy = 0; iy < sl.height; ++iy) {
                const double y = manualRoi.yMinMm + (iy + 0.5) * savedPos.voxelWidthMm;
                if (y < -12.0 || y > -6.0) continue;
                for (int ix = 0; ix < sl.width; ++ix) {
                    const double x = manualRoi.xMinMm + (ix + 0.5) * savedPos.voxelWidthMm;
                    if (x >= 7.0 && x <= 13.0) {
                        sum += sl.pixels[static_cast<std::size_t>(iy) * sl.width + ix];
                        ++cnt;
                    }
                }
            }
            ASSERT_GT(cnt, 20);
            EXPECT_GT(sum / static_cast<double>(cnt), 0.055) << "Saved +6 mm TX geometry must reconstruct block without tau loss";
        }

        // Cross-row isolation: applying geometry from row 0 (+6 mm) to all must NOT copy +6 mm TX onto rows 1 (-6 mm) or 2 (0 mm)
        studioDlg->applyGeometryToUi(studioDlg->batchQueueItems()[0].customGeometry);
        studioDlg->applyGeometryToAllBatchRows();
        EXPECT_NEAR(studioDlg->batchQueueItems()[0].customGeometry.txOffset.effectiveTauMm(), +6.0, 1e-6);
        EXPECT_NEAR(studioDlg->batchQueueItems()[1].customGeometry.txOffset.effectiveTauMm(), -6.0, 1e-6);
        EXPECT_NEAR(studioDlg->batchQueueItems()[2].customGeometry.txOffset.effectiveTauMm(), 0.0, 1e-6);
        EXPECT_FALSE(studioDlg->batchQueueItems()[2].customGeometry.txOffset.enabled);

        // 3c) Real Qt Studio UI: Direct-before-load persistence, locked edits, mixed TX+Circular Apply-to-All,
        //     Direct<->Auto<->Manual single-row round-trip, and Aborted TX v1 official export rejection!
        {
            auto makeV1Dir = [&](const QString &path, bool tx, bool aborted, const QString &runId = QString()) {
                QDir().mkpath(QDir(path).filePath(QStringLiteral("Projections")));
                std::vector<float> pix(80 * 48, 36000.0f);
                // Put an axially asymmetric feature on upper rows (y in [4..15]) so shifting vCenterPx
                // produces a real, measurable difference in reconstructed slices.
                for (int y = 4; y < 16; ++y) {
                    for (int x = 30; x < 50; ++x) pix[static_cast<std::size_t>(y) * 80 + x] = 18000.0f;
                }
                const QString effectiveRunId = runId.isEmpty() ? (tx ? QStringLiteral("ui_tx") : QStringLiteral("ui_circ")) : runId;
                QJsonObject det{
                    {QStringLiteral("model"), QStringLiteral("Varex")},
                    {QStringLiteral("modeId"), QStringLiteral("M0")},
                    {QStringLiteral("binX"), 1}, {QStringLiteral("binY"), 1},
                    {QStringLiteral("rawWidth"), 80}, {QStringLiteral("rawHeight"), 64},
                    {QStringLiteral("pixelWidthMm"), 1.0}, {QStringLiteral("pixelHeightMm"), 1.0},
                    {QStringLiteral("clockwiseDegrees"), 0},
                    {QStringLiteral("flipX"), false}, {QStringLiteral("flipY"), false},
                    {QStringLiteral("roi"), QJsonArray{0, 16, 80, 48}},
                    {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{39.5, 31.5}},
                    {QStringLiteral("principalPointOutputPx"), QJsonArray{39.5, 15.5}},
                    {QStringLiteral("corInitMode"), QStringLiteral("PendingAuto")},
                    {QStringLiteral("corResidualPx"), 0.0}};
                QJsonObject geomObj{{QStringLiteral("geomCalibVersion"), QStringLiteral("cal-ui")},
                                    {QStringLiteral("sodMm"), 200.0}, {QStringLiteral("sddMm"), 400.0},
                                    {QStringLiteral("detector"), det}};
                if (tx) {
                    geomObj.insert(QStringLiteral("tx"),
                                   QJsonObject{{QStringLiteral("txCenterMm"), 120.0},
                                               {QStringLiteral("txActualMm"), 130.0},
                                               {QStringLiteral("txSignToDetectorU"), 1},
                                               {QStringLiteral("txPoseSource"), QStringLiteral("Measured")},
                                               {QStringLiteral("txPoseTrusted"), true}});
                }
                QJsonObject root{
                    {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1")},
                    {QStringLiteral("schemaVersion"), 1},
                    {QStringLiteral("runId"), effectiveRunId},
                    {QStringLiteral("scanKind"), tx ? QStringLiteral("TxOffsetCBCT") : QStringLiteral("CircularCBCT")},
                    {QStringLiteral("plannedTrajectory"),
                     QJsonObject{{QStringLiteral("plannedProjectionCount"), 36},
                                 {QStringLiteral("projsPerTurn"), 36},
                                 {QStringLiteral("plannedStartAngleDeg"), 0.0},
                                 {QStringLiteral("plannedAngularSpanDeg"), 360.0},
                                 {QStringLiteral("rotationDir"), QStringLiteral("CW")}}},
                    {QStringLiteral("geometry"), geomObj},
                    {QStringLiteral("intensity"),
                     QJsonObject{{QStringLiteral("domain"), QStringLiteral("CorrectedCounts")},
                                 {QStringLiteral("pixelType"), QStringLiteral("UInt16")},
                                 {QStringLiteral("storageContainer"), QStringLiteral("tiff")},
                                 {QStringLiteral("calibrationScale"), QJsonObject{{QStringLiteral("effectiveAirI0"), 40000.0}}},
                                 {QStringLiteral("appliedCorrections"),
                                  QJsonObject{{QStringLiteral("offsetApplied"), true},
                                              {QStringLiteral("gainApplied"), true},
                                              {QStringLiteral("defectMapApplied"), true}}}}}};
                const QByteArray sessBytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
                QFile sf(QDir(path).filePath(QStringLiteral("scan_session.json")));
                ASSERT_TRUE(sf.open(QIODevice::WriteOnly));
                sf.write(sessBytes);
                sf.close();

                QFile::remove(QDir(path).filePath(QStringLiteral("projections.committed.jsonl")));
                std::vector<ct::recon::CommittedProjectionRecord> committed;
                for (int i = 0; i < 36; ++i) {
                    const QString rel = QStringLiteral("Projections/P_%1.tif").arg(i + 1, 4, 10, QLatin1Char('0'));
                    const QString abs = QDir(path).filePath(rel);
                    ASSERT_TRUE(ct::helical::saveSliceTiffUInt16(abs, pix.data(), 80, 48, 1.0, 0.0f, 65535.0f));
                    QFile tf(abs);
                    ASSERT_TRUE(tf.open(QIODevice::ReadOnly));
                    const QByteArray tb = tf.readAll();
                    const QString sha = QString::fromLatin1(QCryptographicHash::hash(tb, QCryptographicHash::Sha256).toHex());
                    ct::recon::CommittedProjectionRecord rec;
                    rec.schemaVersion = 1;
                    rec.runId = effectiveRunId;
                    rec.projectionIndex = i + 1;
                    rec.sourceFrameFirst = i + 1;
                    rec.sourceFrameLast = i + 1;
                    rec.averagedFrames = 1;
                    rec.aggregationVersion = QStringLiteral("v1");
                    rec.relativePath = rel;
                    rec.pixelFormat = QStringLiteral("UInt16");
                    rec.storageContainer = QStringLiteral("tiff");
                    rec.width = 80; rec.height = 48;
                    rec.byteLength = tb.size();
                    rec.sha256 = sha;
                    rec.appliedCorrections = {true, true, true};
                    rec.cumulativeAngleDeg = static_cast<double>(i) * 10.0;
                    rec.txMm = tx ? 130.0 : 0.0;
                    rec.poseSource = ct::recon::PoseSource::Measured;
                    rec.poseTrusted = true;
                    rec.timeSource = QStringLiteral("HardwareExposureSync");
                    committed.push_back(rec);
                    QJsonObject line{
                        {QStringLiteral("schemaVersion"), 1},
                        {QStringLiteral("runId"), effectiveRunId},
                        {QStringLiteral("projectionIndex"), i + 1},
                        {QStringLiteral("sourceFrameRange"), QJsonArray{i + 1, i + 1}},
                        {QStringLiteral("averagedFrames"), 1},
                        {QStringLiteral("aggregationVersion"), QStringLiteral("v1")},
                        {QStringLiteral("relativePath"), rel},
                        {QStringLiteral("pixelFormat"), QStringLiteral("UInt16")},
                        {QStringLiteral("storageContainer"), QStringLiteral("tiff")},
                        {QStringLiteral("width"), 80}, {QStringLiteral("height"), 48},
                        {QStringLiteral("byteLength"), tb.size()},
                        {QStringLiteral("sha256"), sha},
                        {QStringLiteral("appliedCorrections"), QJsonObject{{QStringLiteral("offsetApplied"), true},
                                                                           {QStringLiteral("gainApplied"), true},
                                                                           {QStringLiteral("defectMapApplied"), true}}},
                        {QStringLiteral("cumulativeAngleDeg"), rec.cumulativeAngleDeg},
                        {QStringLiteral("szMm"), 0.0}, {QStringLiteral("dzMm"), 0.0},
                        {QStringLiteral("txMm"), rec.txMm},
                        {QStringLiteral("poseSource"), QStringLiteral("Measured")},
                        {QStringLiteral("poseTrusted"), true},
                        {QStringLiteral("timeSource"), rec.timeSource}};
                    QFile jf(QDir(path).filePath(QStringLiteral("projections.committed.jsonl")));
                    ASSERT_TRUE(jf.open(QIODevice::WriteOnly | QIODevice::Append));
                    jf.write(QJsonDocument(line).toJson(QJsonDocument::Compact) + "\n");
                }
                QJsonObject fin{
                    {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session-final/v1")},
                    {QStringLiteral("schemaVersion"), 1},
                    {QStringLiteral("runId"), effectiveRunId},
                    {QStringLiteral("status"), aborted ? QStringLiteral("Aborted") : QStringLiteral("Completed")},
                    {QStringLiteral("scanSessionSha256"), QString::fromLatin1(QCryptographicHash::hash(sessBytes, QCryptographicHash::Sha256).toHex())},
                    {QStringLiteral("committedLogSha256"), ct::recon::computeCanonicalCommittedIndexSha256(committed)},
                    {QStringLiteral("plannedProjectionCount"), 36},
                    {QStringLiteral("committedUniqueCount"), 36},
                    {QStringLiteral("missingIndices"), QJsonArray{}},
                    {QStringLiteral("untrustedPoseCount"), 0},
                    {QStringLiteral("publishable"), !aborted}};
                QFile ff(QDir(path).filePath(QStringLiteral("session_final.json")));
                ASSERT_TRUE(ff.open(QIODevice::WriteOnly));
                ff.write(QJsonDocument(fin).toJson(QJsonDocument::Indented));
            };

            auto waitStudio = [&]() {
                for (int w = 0; w < 400 && studioDlg->isStudioBusy(); ++w) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                    QThread::msleep(10);
                }
                pumpEvents(40);
            };

            const QString txDir = txTmp.filePath(QStringLiteral("v1_ui_tx_aborted"));
            const QString txGoodDir = txTmp.filePath(QStringLiteral("v1_ui_tx_good"));
            const QString badDir = txTmp.filePath(QStringLiteral("v1_ui_malformed_B"));
            const QString circDir = txTmp.filePath(QStringLiteral("v1_ui_circ"));
            const QString abOutDir = txTmp.filePath(QStringLiteral("v1_ui_aborted_out"));
            makeV1Dir(txDir, true, true, QStringLiteral("ui_tx_aborted"));
            makeV1Dir(txGoodDir, true, false, QStringLiteral("ui_tx_good_A"));
            makeV1Dir(circDir, false, false, QStringLiteral("ui_circ"));

            // Pre-select Direct BEFORE loading directory -> must stay Direct & immediately show (39.5, 15.5) with locked edits!
            shell.window()->resize(1300, 800);
            pumpEvents(60);
            studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
            studioDlg->loadDirectory(txDir);
            waitStudio();
            EXPECT_EQ(studioDlg->centerPolicyInUi(), ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
            EXPECT_FALSE(studioDlg->isAutoCorButtonEnabled());
            EXPECT_TRUE(studioDlg->isCenterEditLocked());
            EXPECT_TRUE(studioDlg->isHardwareGeomLockedInUi());
            EXPECT_NEAR(studioDlg->readGeometryFromUi().uCorPx, 39.5, 1e-6);
            EXPECT_NEAR(studioDlg->readGeometryFromUi().vCenterPx, 15.5, 1e-6);
            EXPECT_TRUE(studioDlg->centerSourceTextInUi().contains(QStringLiteral("39.500")));
            EXPECT_TRUE(studioDlg->centerSourceTextInUi().contains(QStringLiteral("15.500")));

            // Verify real rendered geometry (width >= 120, height >= 16, visible) of centerSourceLabel_ & corResultLabel_ at 1300x800!
            studioDlg->selectParamTabInUi(1); // Dark / Air / COR tab
            pumpEvents(80);
            EXPECT_TRUE(studioDlg->isCenterSourceVisibleInUi());
            EXPECT_GE(studioDlg->centerSourceLabelSizeInUi().width(), 120);
            EXPECT_GE(studioDlg->centerSourceLabelSizeInUi().height(), 16);
            EXPECT_TRUE(studioDlg->isCorResultVisibleInUi());
            EXPECT_GE(studioDlg->corResultLabelSizeInUi().width(), 120);
            EXPECT_GE(studioDlg->corResultLabelSizeInUi().height(), 16);
            EXPECT_TRUE(shell.window()->grab().save(
                QDir(outDir).filePath(QStringLiteral("recon-studio-direct-labels-1300x800-dark.png"))));

            // Studio official export on Aborted TX v1 archive MUST fail cleanly with 0 TIFFs & 0 recon_metadata.json!
            QDir().mkpath(abOutDir);
            studioDlg->startStudioExportToDir(abOutDir);
            waitStudio();
            EXPECT_TRUE(QDir(abOutDir).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
            EXPECT_FALSE(QFileInfo::exists(QDir(abOutDir).filePath(QStringLiteral("recon_metadata.json"))));

            // Blocker #1 regression (review 6541726490) + Medium #3 (review 6544040379):
            // A succeeds -> preview slice -> B fails (malformed '{') -> export/preview disabled, BOTH scout canvases
            // AND slice canvas cleared (verified visually in 1300x800 screenshot!), clicking export yields 0 TIFFs / 0 metadata ->
            // repair B & reload -> exports strictly B (NEVER A)!
            studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
            studioDlg->loadDirectory(txGoodDir);
            waitStudio();
            EXPECT_TRUE(studioDlg->isExportButtonEnabled());
            EXPECT_TRUE(studioDlg->isPreviewButtonEnabled());
            EXPECT_TRUE(studioDlg->hasScoutCanvasImageInUi());
            studioDlg->triggerPreviewSliceInUi();
            waitStudio();
            EXPECT_TRUE(studioDlg->hasSliceCanvasImageInUi());

            QDir().mkpath(badDir);
            {
                QFile bf(QDir(badDir).filePath(QStringLiteral("scan_session.json")));
                ASSERT_TRUE(bf.open(QIODevice::WriteOnly));
                bf.write("{");
            }
            studioDlg->loadDirectory(badDir);
            waitStudio();
            EXPECT_FALSE(studioDlg->isExportButtonEnabled()) << "Failed directory load MUST disable export";
            EXPECT_FALSE(studioDlg->isPreviewButtonEnabled()) << "Failed directory load MUST disable preview";
            EXPECT_FALSE(studioDlg->hasScoutCanvasImageInUi()) << "Failed directory load MUST clear orthogonal scout canvases";
            EXPECT_FALSE(studioDlg->hasSliceCanvasImageInUi()) << "Failed directory load MUST clear single-slice preview canvas";
            studioDlg->selectViewTabInUi(0); // Orthogonal scout canvases tab
            pumpEvents(60);
            EXPECT_TRUE(shell.window()->grab().save(
                QDir(outDir).filePath(QStringLiteral("recon-studio-load-failed-cleared-1300x800-dark.png"))));
            const QString failedOutDir = txTmp.filePath(QStringLiteral("v1_ui_failed_B_out"));
            QDir().mkpath(failedOutDir);
            studioDlg->startStudioExportToDir(failedOutDir);
            waitStudio();
            EXPECT_TRUE(QDir(failedOutDir).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
            EXPECT_FALSE(QFileInfo::exists(QDir(failedOutDir).filePath(QStringLiteral("recon_metadata.json"))));

            // Same-path archive replacement regression (review 6544040379 Blocker #1):
            // 1) Load standalone circular B baseline to capture reference scout canvases;
            // 2) Load TX archive A (runId=archive-A, tau=10) at samePathDir;
            // 3) Replace samePathDir with circular B (runId=archive-B, tau=0) WITHOUT reloading -> export MUST fail (0 files);
            // 4) Reload samePathDir -> UI tau MUST become 0, offsetScan=false, scout canvases MUST match B baseline;
            // 5) Replace samePathDir with SAME runId=archive-B but modified header (TX tau=10) WITHOUT reloading -> export MUST fail (0 files);
            // 6) Reload -> UI tau MUST become 10 and SHA-256 must update!
            {
                const QString baseBDir = txTmp.filePath(QStringLiteral("v1_ui_baseline_B"));
                const QString sameSlotDir = txTmp.filePath(QStringLiteral("v1_ui_same_slot"));
                makeV1Dir(baseBDir, false, false, QStringLiteral("archive-B"));
                studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
                studioDlg->loadDirectory(baseBDir);
                waitStudio();
                const QImage refFrontB = studioDlg->frontScoutRenderedImageInUi();
                const QImage refSideB = studioDlg->sideScoutRenderedImageInUi();
                ASSERT_FALSE(refFrontB.isNull());
                ASSERT_FALSE(refSideB.isNull());

                makeV1Dir(sameSlotDir, true, false, QStringLiteral("archive-A"));
                studioDlg->loadDirectory(sameSlotDir);
                waitStudio();
                EXPECT_EQ(studioDlg->loadedV1RunIdInUi(), QStringLiteral("archive-A"));
                EXPECT_NEAR(studioDlg->readGeometryFromUi().txOffset.effectiveTauMm(), 10.0, 1e-6);

                // Preview A BEFORE replacing with B (review 6544493142 High-Priority #2) AND save queue row (Blocker #1)
                const ct::recon::ReconRoiBox swapRoi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0};
                studioDlg->applyRoiToUi(swapRoi);
                studioDlg->setVoxelSizeInUi(1.0);
                studioDlg->triggerPreviewSliceInUi();
                waitStudio();
                ASSERT_TRUE(studioDlg->hasSliceCanvasImageInUi());
                const auto previewPixelsA = studioDlg->lastPreviewSlicePixelsInUi();
                ASSERT_FALSE(previewPixelsA.empty());

                ct::recon::BatchQueueItem savedRowA;
                savedRowA.inputDir = sameSlotDir;
                savedRowA.displayName = QStringLiteral("archive-A");
                savedRowA.autoRoi = false;
                savedRowA.manualRoi = swapRoi;
                studioDlg->setBatchQueueItems({savedRowA}, 0);
                studioDlg->applyGeometryToAllBatchRows();
                studioDlg->saveConfigToBatchRow();
                ASSERT_EQ(studioDlg->batchQueueItems().size(), 1u);
                const ct::recon::BatchQueueItem frozenSavedRowA = studioDlg->batchQueueItems()[0];
                EXPECT_EQ(frozenSavedRowA.expectedSessionV1RunId, QStringLiteral("archive-A"));
                EXPECT_FALSE(frozenSavedRowA.expectedSessionV1Sha256.isEmpty());

                // Replace in-place with archive-B (different runId, tau=0) WITHOUT reloading ->
                // BOTH Studio direct export AND saved batch-queue row MUST fail with 0 TIFFs / 0 metadata!
                QDir(sameSlotDir).removeRecursively();
                makeV1Dir(sameSlotDir, false, false, QStringLiteral("archive-B"));
                {
                    QTemporaryDir qSwapOut;
                    ASSERT_TRUE(qSwapOut.isValid());
                    ct::recon::BatchQueueItem runRow = frozenSavedRowA;
                    runRow.outputDir = qSwapOut.path();
                    ct::recon::BatchQueueOptions qOpts;
                    qOpts.exportTemplate.backend = ct::recon::ReconBackendKind::LeapCpu;
                    qOpts.hardwareProfile = ct::recon::HardwareProfile::CpuOnly;
                    qOpts.preferredBackend = ct::recon::ReconBackendKind::LeapCpu;
                    const auto qSum = ct::recon::runReconBatchQueue({runRow}, qOpts);
                    EXPECT_EQ(qSum.failedItems, 1);
                    EXPECT_EQ(qSum.completedItems, 0);
                    EXPECT_TRUE(QDir(qSwapOut.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                    EXPECT_FALSE(QFileInfo::exists(QDir(qSwapOut.path()).filePath(QStringLiteral("recon_metadata.json"))));
                }
                const QString swapOut1 = txTmp.filePath(QStringLiteral("v1_ui_swap_out1"));
                QDir().mkpath(swapOut1);
                studioDlg->startStudioExportToDir(swapOut1);
                waitStudio();
                EXPECT_TRUE(QDir(swapOut1).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                EXPECT_FALSE(QFileInfo::exists(QDir(swapOut1).filePath(QStringLiteral("recon_metadata.json"))));
                EXPECT_FALSE(studioDlg->isExportButtonEnabled());

                // Explicitly reload sameSlotDir -> must adopt B's tau=0, offsetScan=false, identical scout canvases,
                // AND MUST clear old A single-slice preview & disable Open-in-Main-Window BEFORE new preview!
                studioDlg->loadDirectory(sameSlotDir);
                waitStudio();
                EXPECT_EQ(studioDlg->loadedV1RunIdInUi(), QStringLiteral("archive-B"));
                EXPECT_NEAR(studioDlg->readGeometryFromUi().txOffset.effectiveTauMm(), 0.0, 1e-6);
                EXPECT_FALSE(studioDlg->readGeometryFromUi().offsetScan);
                EXPECT_EQ(studioDlg->frontScoutRenderedImageInUi(), refFrontB);
                EXPECT_EQ(studioDlg->sideScoutRenderedImageInUi(), refSideB);
                EXPECT_FALSE(studioDlg->hasSliceCanvasImageInUi()) << "Reloading new archive at same path MUST clear stale single-slice preview";
                EXPECT_TRUE(studioDlg->lastPreviewSliceSizeInUi().isEmpty());
                EXPECT_FALSE(studioDlg->isOpenInMainWindowEnabled());
                // Re-preview B with same ROI & Z -> pixels MUST differ from A's preview!
                studioDlg->applyRoiToUi(swapRoi);
                studioDlg->setVoxelSizeInUi(1.0);
                studioDlg->triggerPreviewSliceInUi();
                waitStudio();
                ASSERT_TRUE(studioDlg->hasSliceCanvasImageInUi());
                const auto previewPixelsB = studioDlg->lastPreviewSlicePixelsInUi();
                ASSERT_EQ(previewPixelsB.size(), previewPixelsA.size());
                float maxPreviewDiff = 0.0f;
                for (std::size_t k = 0; k < previewPixelsB.size(); ++k) {
                    maxPreviewDiff = std::max(maxPreviewDiff, std::abs(previewPixelsB[k] - previewPixelsA[k]));
                }
                EXPECT_GT(maxPreviewDiff, 1e-4f) << "New B preview must reflect B rather than A";
                const QString shaB1 = studioDlg->loadedV1Sha256InUi();

                // Replace in-place with SAME runId="archive-B" but modified header (TX tau=10) WITHOUT reloading -> export refused!
                QDir(sameSlotDir).removeRecursively();
                makeV1Dir(sameSlotDir, true, false, QStringLiteral("archive-B"));
                const QString swapOut2 = txTmp.filePath(QStringLiteral("v1_ui_swap_out2"));
                QDir().mkpath(swapOut2);
                studioDlg->startStudioExportToDir(swapOut2);
                waitStudio();
                EXPECT_TRUE(QDir(swapOut2).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                EXPECT_FALSE(QFileInfo::exists(QDir(swapOut2).filePath(QStringLiteral("recon_metadata.json"))));

                // Reload -> must adopt modified header (tau=10) & updated SHA-256!
                studioDlg->loadDirectory(sameSlotDir);
                waitStudio();
                EXPECT_EQ(studioDlg->loadedV1RunIdInUi(), QStringLiteral("archive-B"));
                EXPECT_NE(studioDlg->loadedV1Sha256InUi(), shaB1);
                EXPECT_NEAR(studioDlg->readGeometryFromUi().txOffset.effectiveTauMm(), 10.0, 1e-6);
            }

            // Repair B into a valid circular v1 archive -> reload -> export -> MUST export B's runId & tau=0!
            makeV1Dir(badDir, false, false, QStringLiteral("ui_B_repaired"));
            studioDlg->loadDirectory(badDir);
            waitStudio();
            EXPECT_TRUE(studioDlg->isExportButtonEnabled());
            const ct::recon::ReconRoiBox testRoi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0};
            studioDlg->applyRoiToUi(testRoi);
            studioDlg->setVoxelSizeInUi(1.0); // 40x40x6
            studioDlg->triggerPreviewSliceInUi();
            waitStudio();
            EXPECT_EQ(studioDlg->lastPreviewSliceSizeInUi(), QSize(40, 40));

            const QString repairedOutDir = txTmp.filePath(QStringLiteral("v1_ui_repaired_B_out"));
            QDir().mkpath(repairedOutDir);
            studioDlg->startStudioExportToDir(repairedOutDir);
            waitStudio();
            {
                QFile mf(QDir(repairedOutDir).filePath(QStringLiteral("recon_metadata.json")));
                ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
                const QJsonObject meta = QJsonDocument::fromJson(mf.readAll()).object();
                EXPECT_EQ(meta.value(QStringLiteral("runId")).toString(), QStringLiteral("ui_B_repaired"));
                EXPECT_NEAR(meta.value(QStringLiteral("txEffectiveTauMm")).toDouble(), 0.0, 1e-6);
                EXPECT_EQ(meta.value(QStringLiteral("sliceWidth")).toInt(), 40);
                EXPECT_EQ(meta.value(QStringLiteral("sliceHeight")).toInt(), 40);
                EXPECT_EQ(meta.value(QStringLiteral("exportedSlices")).toInt(), 6);
                EXPECT_NEAR(meta.value(QStringLiteral("voxelWidthMm")).toDouble(), 1.0, 1e-6);
            }

            // Reload txGoodDir for mixed-queue & ManualFixed V test
            studioDlg->loadDirectory(txGoodDir);
            waitStudio();
            studioDlg->applyRoiToUi(testRoi);
            studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::ManualFixed);
            studioDlg->setVoxelSizeInUi(1.0);
            studioDlg->setUCorInUi(40.25);
            studioDlg->setVCenterInUi(20.25);
            // Review 6544897851 Low #3: centerSourceLabel_ MUST update live when manual u or v changes!
            EXPECT_TRUE(studioDlg->centerSourceTextInUi().contains(QStringLiteral("40.25")))
                << studioDlg->centerSourceTextInUi().toStdString();
            EXPECT_TRUE(studioDlg->centerSourceTextInUi().contains(QStringLiteral("20.25")))
                << studioDlg->centerSourceTextInUi().toStdString();
            studioDlg->setUCorInUi(41.50);
            studioDlg->setVCenterInUi(19.75);
            EXPECT_TRUE(studioDlg->centerSourceTextInUi().contains(QStringLiteral("41.50")))
                << studioDlg->centerSourceTextInUi().toStdString();
            EXPECT_TRUE(studioDlg->centerSourceTextInUi().contains(QStringLiteral("19.75")))
                << studioDlg->centerSourceTextInUi().toStdString();
            studioDlg->setUCorInUi(40.25);
            studioDlg->setVCenterInUi(20.25);
            const QString manVOutDir = txTmp.filePath(QStringLiteral("v1_ui_man_v20_out"));
            QDir().mkpath(manVOutDir);
            studioDlg->startStudioExportToDir(manVOutDir);
            waitStudio();
            {
                QFile mf(QDir(manVOutDir).filePath(QStringLiteral("recon_metadata.json")));
                ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
                const QJsonObject meta = QJsonDocument::fromJson(mf.readAll()).object();
                EXPECT_EQ(meta.value(QStringLiteral("runId")).toString(), QStringLiteral("ui_tx_good_A"));
                EXPECT_NEAR(meta.value(QStringLiteral("effectiveUCorPx")).toDouble(), 40.25, 1e-6);
                EXPECT_NEAR(meta.value(QStringLiteral("effectiveVCenterPx")).toDouble(), 20.25, 1e-6);
                EXPECT_EQ(meta.value(QStringLiteral("sliceWidth")).toInt(), 40);
                EXPECT_EQ(meta.value(QStringLiteral("exportedSlices")).toInt(), 6);
            }

            // Review 6544897851 High #1 & Medium #2:
            //   (a) Batch row switching A -> B -> A -> Save without editing MUST preserve A's custom
            //       ManualFixed (u=40.25, v=20.25, voxel=1.0, 40x40x6) AND Direct (voxel=1.0, 40x40x6) recipes!
            //   (b) Re-running a completed batch row via real Qt startBatchQueueToRootInUi after on-disk swap
            //       A -> B MUST fail with 0 slicesWritten / 0 totalSlices in 2nd batch_recon_summary.json,
            //       and loading that swapped row for editing MUST NOT carry old A manual U/V/voxel/ROI onto B!
            {
                ct::recon::BatchQueueItem rowA, rowB;
                rowA.inputDir = txGoodDir; rowA.displayName = QStringLiteral("ui_tx_good_A");
                rowA.autoRoi = false; rowA.manualRoi = testRoi;
                rowB.inputDir = circDir; rowB.displayName = QStringLiteral("ui_circ");
                rowB.autoRoi = false; rowB.manualRoi = testRoi;
                studioDlg->setBatchQueueItems({rowA, rowB}, 0);
                studioDlg->saveConfigToBatchRow(); // Saves A with ManualFixed u=40.25, v=20.25, voxel=1.0

                const QString run1Root = txTmp.filePath(QStringLiteral("v1_ui_switch_man_run1"));
                QDir().mkpath(run1Root);
                studioDlg->startBatchQueueToRootInUi(run1Root, false);
                waitStudio();
                QByteArray run1Slice0Bytes;
                {
                    const QString aOut = studioDlg->batchQueueItems()[0].outputDir;
                    ASSERT_FALSE(aOut.isEmpty());
                    QFile mf(QDir(aOut).filePath(QStringLiteral("recon_metadata.json")));
                    ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
                    const QJsonObject meta = QJsonDocument::fromJson(mf.readAll()).object();
                    EXPECT_NEAR(meta.value(QStringLiteral("effectiveUCorPx")).toDouble(), 40.25, 1e-6);
                    EXPECT_NEAR(meta.value(QStringLiteral("effectiveVCenterPx")).toDouble(), 20.25, 1e-6);
                    EXPECT_NEAR(meta.value(QStringLiteral("voxelWidthMm")).toDouble(), 1.0, 1e-6);
                    EXPECT_EQ(meta.value(QStringLiteral("sliceWidth")).toInt(), 40);
                    EXPECT_EQ(meta.value(QStringLiteral("exportedSlices")).toInt(), 6);
                    const QStringList tifs = QDir(aOut).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files, QDir::Name);
                    ASSERT_EQ(tifs.size(), 6);
                    QFile tf(QDir(aOut).filePath(tifs.first()));
                    ASSERT_TRUE(tf.open(QIODevice::ReadOnly));
                    run1Slice0Bytes = tf.readAll();
                }

                // Switch A -> B -> A -> Save WITHOUT editing anything!
                studioDlg->loadBatchRowForEditingInUi(1);
                waitStudio();
                EXPECT_EQ(studioDlg->loadedV1RunIdInUi(), QStringLiteral("ui_circ"));
                studioDlg->loadBatchRowForEditingInUi(0);
                waitStudio();
                EXPECT_EQ(studioDlg->loadedV1RunIdInUi(), QStringLiteral("ui_tx_good_A"));
                EXPECT_EQ(studioDlg->centerPolicyInUi(), ct::recon::ReconCenterPolicy::ManualFixed);
                EXPECT_NEAR(studioDlg->readGeometryFromUi().uCorPx, 40.25, 1e-6);
                EXPECT_NEAR(studioDlg->readGeometryFromUi().vCenterPx, 20.25, 1e-6);
                EXPECT_NEAR(studioDlg->readGeometryFromUi().voxelWidthMm, 1.0, 1e-6);
                EXPECT_TRUE(studioDlg->centerSourceTextInUi().contains(QStringLiteral("40.25")));
                EXPECT_TRUE(studioDlg->centerSourceTextInUi().contains(QStringLiteral("20.25")));
                studioDlg->saveConfigToBatchRow();
                EXPECT_NEAR(studioDlg->batchQueueItems()[0].customGeometry.uCorPx, 40.25, 1e-6);
                EXPECT_NEAR(studioDlg->batchQueueItems()[0].customGeometry.vCenterPx, 20.25, 1e-6);
                EXPECT_NEAR(studioDlg->batchQueueItems()[0].customGeometry.voxelWidthMm, 1.0, 1e-6);

                const QString run2Root = txTmp.filePath(QStringLiteral("v1_ui_switch_man_run2"));
                QDir().mkpath(run2Root);
                studioDlg->startBatchQueueToRootInUi(run2Root, false);
                waitStudio();
                {
                    const QString aOut2 = studioDlg->batchQueueItems()[0].outputDir;
                    ASSERT_FALSE(aOut2.isEmpty());
                    QFile mf(QDir(aOut2).filePath(QStringLiteral("recon_metadata.json")));
                    ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
                    const QJsonObject meta = QJsonDocument::fromJson(mf.readAll()).object();
                    EXPECT_NEAR(meta.value(QStringLiteral("effectiveUCorPx")).toDouble(), 40.25, 1e-6);
                    EXPECT_NEAR(meta.value(QStringLiteral("effectiveVCenterPx")).toDouble(), 20.25, 1e-6);
                    EXPECT_NEAR(meta.value(QStringLiteral("voxelWidthMm")).toDouble(), 1.0, 1e-6);
                    EXPECT_EQ(meta.value(QStringLiteral("sliceWidth")).toInt(), 40);
                    EXPECT_EQ(meta.value(QStringLiteral("exportedSlices")).toInt(), 6);
                    const QStringList tifs = QDir(aOut2).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files, QDir::Name);
                    ASSERT_EQ(tifs.size(), 6);
                    QFile tf(QDir(aOut2).filePath(tifs.first()));
                    ASSERT_TRUE(tf.open(QIODevice::ReadOnly));
                    EXPECT_EQ(tf.readAll(), run1Slice0Bytes) << "A->B->A->Save without editing must produce bit-identical formal output";
                }

                // Direct mode: A (Direct, voxel=1.0) -> B -> A -> Save without editing -> preserves voxel=1.0 & 40x40x6!
                studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
                studioDlg->setVoxelSizeInUi(1.0);
                studioDlg->applyRoiToUi(testRoi);
                studioDlg->saveConfigToBatchRow();
                studioDlg->loadBatchRowForEditingInUi(1);
                waitStudio();
                studioDlg->loadBatchRowForEditingInUi(0);
                waitStudio();
                EXPECT_EQ(studioDlg->centerPolicyInUi(), ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
                EXPECT_NEAR(studioDlg->readGeometryFromUi().uCorPx, 39.5, 1e-6);
                EXPECT_NEAR(studioDlg->readGeometryFromUi().vCenterPx, 15.5, 1e-6);
                EXPECT_NEAR(studioDlg->readGeometryFromUi().voxelWidthMm, 1.0, 1e-6);
                studioDlg->saveConfigToBatchRow();
                const QString runDirRoot = txTmp.filePath(QStringLiteral("v1_ui_switch_direct_run"));
                QDir().mkpath(runDirRoot);
                studioDlg->startBatchQueueToRootInUi(runDirRoot, false);
                waitStudio();
                {
                    const QString aOutD = studioDlg->batchQueueItems()[0].outputDir;
                    ASSERT_FALSE(aOutD.isEmpty());
                    QFile mf(QDir(aOutD).filePath(QStringLiteral("recon_metadata.json")));
                    ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
                    const QJsonObject meta = QJsonDocument::fromJson(mf.readAll()).object();
                    EXPECT_NEAR(meta.value(QStringLiteral("effectiveUCorPx")).toDouble(), 39.5, 1e-6);
                    EXPECT_NEAR(meta.value(QStringLiteral("effectiveVCenterPx")).toDouble(), 15.5, 1e-6);
                    EXPECT_NEAR(meta.value(QStringLiteral("voxelWidthMm")).toDouble(), 1.0, 1e-6);
                    EXPECT_EQ(meta.value(QStringLiteral("sliceWidth")).toInt(), 40);
                    EXPECT_EQ(meta.value(QStringLiteral("exportedSlices")).toInt(), 6);
                }

                // Real Qt batch rerun after archive swap (Completed -> Swap A->B -> Rerun into empty root -> Failed with 0 slicesWritten/0 totalSlices)
                const QString swapSlot = txTmp.filePath(QStringLiteral("v1_ui_batch_rerun_slot"));
                makeV1Dir(swapSlot, true, false, QStringLiteral("batch_rerun_A"));
                studioDlg->loadDirectory(swapSlot);
                waitStudio();
                studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::ManualFixed);
                studioDlg->setVoxelSizeInUi(1.0);
                studioDlg->setUCorInUi(40.25);
                studioDlg->setVCenterInUi(20.25);
                studioDlg->applyRoiToUi(testRoi);
                ct::recon::BatchQueueItem rSlot;
                rSlot.inputDir = swapSlot; rSlot.displayName = QStringLiteral("batch_rerun_slot");
                rSlot.autoRoi = false; rSlot.manualRoi = testRoi;
                studioDlg->setBatchQueueItems({rSlot}, 0);
                studioDlg->saveConfigToBatchRow();

                const QString bOut1 = txTmp.filePath(QStringLiteral("v1_ui_batch_rerun_out1"));
                QDir().mkpath(bOut1);
                studioDlg->startBatchQueueToRootInUi(bOut1, false);
                waitStudio();
                {
                    QFile sf(QDir(bOut1).filePath(QStringLiteral("batch_recon_summary.json")));
                    ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
                    const QJsonObject itObj = QJsonDocument::fromJson(sf.readAll()).object().value(QStringLiteral("items")).toArray().at(0).toObject();
                    EXPECT_EQ(itObj.value(QStringLiteral("state")).toString(), QStringLiteral("Completed"));
                    EXPECT_EQ(itObj.value(QStringLiteral("slicesWritten")).toInt(), 6);
                    EXPECT_EQ(itObj.value(QStringLiteral("totalSlices")).toInt(), 6);
                }

                // Swap archive on disk A -> B, then rerun full queue into a fresh empty output root!
                QDir(swapSlot).removeRecursively();
                makeV1Dir(swapSlot, false, false, QStringLiteral("batch_rerun_B"));
                const QString bOut2 = txTmp.filePath(QStringLiteral("v1_ui_batch_rerun_out2"));
                QDir().mkpath(bOut2);
                studioDlg->startBatchQueueToRootInUi(bOut2, false);
                waitStudio();
                {
                    QFile sf(QDir(bOut2).filePath(QStringLiteral("batch_recon_summary.json")));
                    ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
                    const QJsonObject root = QJsonDocument::fromJson(sf.readAll()).object();
                    EXPECT_EQ(root.value(QStringLiteral("failedItems")).toInt(), 1);
                    EXPECT_EQ(root.value(QStringLiteral("completedItems")).toInt(), 0);
                    const QJsonObject itObj = root.value(QStringLiteral("items")).toArray().at(0).toObject();
                    EXPECT_EQ(itObj.value(QStringLiteral("state")).toString(), QStringLiteral("Failed"));
                    EXPECT_EQ(itObj.value(QStringLiteral("slicesWritten")).toInt(), 0);
                    EXPECT_EQ(itObj.value(QStringLiteral("slicesSkipped")).toInt(), 0);
                    EXPECT_EQ(itObj.value(QStringLiteral("totalSlices")).toInt(), 0);
                    const QString subOut = studioDlg->batchQueueItems()[0].outputDir;
                    if (!subOut.isEmpty()) {
                        EXPECT_TRUE(QDir(subOut).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                        EXPECT_FALSE(QFileInfo::exists(QDir(subOut).filePath(QStringLiteral("recon_metadata.json"))));
                    }
                    EXPECT_TRUE(QDir(bOut2).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                }

                // Load swapped row 0 for editing -> MUST NOT carry old A manual U/V/voxel onto B!
                studioDlg->loadBatchRowForEditingInUi(0);
                waitStudio();
                EXPECT_EQ(studioDlg->loadedV1RunIdInUi(), QStringLiteral("batch_rerun_B"));
                EXPECT_NEAR(studioDlg->readGeometryFromUi().uCorPx, 39.5, 1e-6);
                EXPECT_NEAR(studioDlg->readGeometryFromUi().vCenterPx, 15.5, 1e-6);
                EXPECT_NEAR(studioDlg->readGeometryFromUi().voxelWidthMm, 0.5, 1e-6);
                EXPECT_NEAR(studioDlg->readGeometryFromUi().txOffset.effectiveTauMm(), 0.0, 1e-6);
                // Re-confirm ROI/voxel for B, save row, and verify 3rd batch run succeeds cleanly on B!
                studioDlg->applyRoiToUi(testRoi);
                studioDlg->setVoxelSizeInUi(1.0);
                studioDlg->saveConfigToBatchRow();
                const QString bOut3 = txTmp.filePath(QStringLiteral("v1_ui_batch_rerun_out3"));
                QDir().mkpath(bOut3);
                studioDlg->startBatchQueueToRootInUi(bOut3, false);
                waitStudio();
                {
                    QFile sf(QDir(bOut3).filePath(QStringLiteral("batch_recon_summary.json")));
                    ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
                    const QJsonObject itObj = QJsonDocument::fromJson(sf.readAll()).object().value(QStringLiteral("items")).toArray().at(0).toObject();
                    EXPECT_EQ(itObj.value(QStringLiteral("state")).toString(), QStringLiteral("Completed"));
                    EXPECT_EQ(itObj.value(QStringLiteral("slicesWritten")).toInt(), 6);
                }

                // Review 6545697511 High-Priority: v1 TX archive (tau=10) replaced on disk by plain circular
                // TIFF + geometry.json B (NO scan_session.json):
                //   1) Build standalone baseline B directly in Studio (tau=0, offsetScan=false, ManualFixed 40.25/20.25, voxel=1.0, 40x40x6);
                //   2) Queue & save TX v1 A, swap slot on disk to plain TIFF B:
                //      - Pre-reload: Batch Queue, Studio Preview, and Studio Export ALL fail (0 TIFFs, 0 metadata);
                //      - Load swapped row for editing: MUST reject stale v1 binding BEFORE format branching,
                //        reset tau=0 / offsetScan=false / B's fresh defaults, match baseline B scouts (no TX ghosting),
                //        and keep Batch Queue blocked until operator explicitly re-confirms & saves;
                //      - After re-confirming B & saving row: BOTH Studio Direct Export AND Batch Queue produce
                //        tau=0 / offsetScan=false / 40x40x6 TIFFs bit-identical to standalone baseline B!
                {
                    auto makePlainCircularTiffDir = [&](const QString &path) {
                        QDir(path).removeRecursively();
                        QDir().mkpath(QDir(path).filePath(QStringLiteral("Projections")));
                        ct::recon::ReconGeometry gRef;
                        gRef.modality = ct::recon::ReconModality::ConeBeam;
                        gRef.sodMm = 200.0; gRef.sddMm = 400.0;
                        gRef.pixelWidthMm = 1.0; gRef.pixelHeightMm = 1.0;
                        gRef.voxelWidthMm = 1.0; gRef.voxelHeightMm = 1.0;
                        gRef.detCols = 80; gRef.detRows = 48;
                        gRef.totalFrames = 36; gRef.startAngleDeg = 0.0; gRef.angularSpanDeg = 360.0;
                        gRef.rotationDir = ct::recon::RotationDirection::Clockwise;
                        gRef.verticalFlip = false;
                        gRef.uCorPx = 39.5; gRef.vCenterPx = 23.5;
                        gRef.anglesDeg.resize(36);
                        for (int i = 0; i < 36; ++i) gRef.anglesDeg[static_cast<std::size_t>(i)] = static_cast<double>(i) * 10.0;

                        const ct::recon::ReconRoiBox pRoi{-18.0, 18.0, -18.0, 18.0, -4.0, 4.0};
                        const int pNx = pRoi.nx(1.0), pNy = pRoi.ny(1.0), pNz = pRoi.nz(1.0);
                        std::vector<float> pVol(static_cast<std::size_t>(pNx) * pNy * pNz, 0.0f);
                        for (int iz = 0; iz < pNz; ++iz) {
                            for (int iy = 0; iy < pNy; ++iy) {
                                const double y = pRoi.yMinMm + (iy + 0.5) * 1.0;
                                for (int ix = 0; ix < pNx; ++ix) {
                                    const double x = pRoi.xMinMm + (ix + 0.5) * 1.0;
                                    const double r2 = x * x + y * y;
                                    const double pin2 = (x - 6.0) * (x - 6.0) + (y + 4.0) * (y + 4.0);
                                    float mu = 0.0f;
                                    if (r2 <= 13.0 * 13.0) mu = 0.025f;
                                    if (pin2 <= 2.5 * 2.5) mu = 0.075f;
                                    pVol[(static_cast<std::size_t>(iz) * pNy + iy) * pNx + ix] = mu;
                                }
                            }
                        }
                        const auto fpB = leapCpu.forwardProjectVolume(gRef, pRoi, pVol, ct::recon::HardwareProfile::CpuOnly);
                        ASSERT_TRUE(fpB.ok);
                        const QJsonObject gJson{
                            {QStringLiteral("modality"), QStringLiteral("ConeBeam")},
                            {QStringLiteral("sodMm"), 200.0}, {QStringLiteral("sddMm"), 400.0},
                            {QStringLiteral("pixelWidthMm"), 1.0}, {QStringLiteral("pixelHeightMm"), 1.0},
                            {QStringLiteral("voxelWidthMm"), 0.5}, {QStringLiteral("voxelHeightMm"), 0.5},
                            {QStringLiteral("detCols"), 80}, {QStringLiteral("detRows"), 48},
                            {QStringLiteral("totalFrames"), 36}, {QStringLiteral("startAngleDeg"), 0.0},
                            {QStringLiteral("angularSpanDeg"), 360.0}, {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                            {QStringLiteral("verticalFlip"), false}, {QStringLiteral("uCorPx"), 39.5}, {QStringLiteral("vCenterPx"), 23.5}};
                        QFile gf(QDir(path).filePath(QStringLiteral("geometry.json")));
                        ASSERT_TRUE(gf.open(QIODevice::WriteOnly));
                        gf.write(QJsonDocument(gJson).toJson(QJsonDocument::Indented));
                        const std::size_t fnB = 80u * 48u;
                        for (int i = 0; i < 36; ++i) {
                            std::vector<float> pixB(fnB, 0.0f);
                            for (std::size_t k = 0; k < fnB; ++k) {
                                pixB[k] = static_cast<float>(std::clamp(
                                    40000.0 * std::exp(-static_cast<double>(fpB.projections[static_cast<std::size_t>(i) * fnB + k])),
                                    1.0, 65535.0));
                            }
                            ASSERT_TRUE(ct::helical::saveSliceTiffUInt16(
                                QDir(path).filePath(QStringLiteral("Projections/P_%1.tif").arg(i + 1, 4, 10, QLatin1Char('0'))),
                                pixB.data(), 80, 48, 1.0, 0.0f, 65535.0f));
                        }
                    };

                    auto readAllTiffBytes = [](const QString &dir) {
                        std::vector<QByteArray> out;
                        const QStringList tifs = QDir(dir).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files, QDir::Name);
                        for (const QString &t : tifs) {
                            QFile f(QDir(dir).filePath(t));
                            if (f.open(QIODevice::ReadOnly)) out.push_back(f.readAll());
                        }
                        return out;
                    };

                    // 1) Standalone baseline B opened directly in Studio
                    const QString plainBaseDir = txTmp.filePath(QStringLiteral("v1_mix_plain_B_baseline"));
                    makePlainCircularTiffDir(plainBaseDir);
                    studioDlg->loadDirectory(plainBaseDir);
                    waitStudio();
                    EXPECT_TRUE(studioDlg->loadedV1RunIdInUi().isEmpty());
                    EXPECT_NEAR(studioDlg->readGeometryFromUi().txOffset.effectiveTauMm(), 0.0, 1e-6);
                    EXPECT_FALSE(studioDlg->readGeometryFromUi().offsetScan);
                    const QImage refPlainFrontB = studioDlg->frontScoutRenderedImageInUi();
                    const QImage refPlainSideB = studioDlg->sideScoutRenderedImageInUi();
                    ASSERT_FALSE(refPlainFrontB.isNull());
                    ASSERT_FALSE(refPlainSideB.isNull());

                    studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::ManualFixed);
                    studioDlg->setVoxelSizeInUi(1.0);
                    studioDlg->setUCorInUi(40.25);
                    studioDlg->setVCenterInUi(20.25);
                    studioDlg->applyRoiToUi(testRoi);
                    const QString baseOutDir = txTmp.filePath(QStringLiteral("v1_mix_plain_B_base_out"));
                    QDir().mkpath(baseOutDir);
                    studioDlg->startStudioExportToDir(baseOutDir);
                    waitStudio();
                    const auto baseTiffs = readAllTiffBytes(baseOutDir);
                    ASSERT_EQ(baseTiffs.size(), 6u);
                    {
                        QFile mf(QDir(baseOutDir).filePath(QStringLiteral("recon_metadata.json")));
                        ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
                        const QJsonObject meta = QJsonDocument::fromJson(mf.readAll()).object();
                        EXPECT_NEAR(meta.value(QStringLiteral("txEffectiveTauMm")).toDouble(), 0.0, 1e-6);
                        EXPECT_FALSE(meta.value(QStringLiteral("txOffsetEnabled")).toBool());
                        EXPECT_FALSE(meta.value(QStringLiteral("offsetScan")).toBool());
                        EXPECT_EQ(meta.value(QStringLiteral("sliceWidth")).toInt(), 40);
                        EXPECT_EQ(meta.value(QStringLiteral("totalSlices")).toInt(), 6);
                        EXPECT_NEAR(meta.value(QStringLiteral("uCorPx")).toDouble(), 40.25, 1e-6);
                        EXPECT_NEAR(meta.value(QStringLiteral("vCenterPx")).toDouble(), 20.25, 1e-6);
                    }

                    // 2) Queue & save TX v1 archive-A (tau=10, ManualFixed u=40.25, v=20.25, voxel=1.0, testRoi)
                    const QString mixSlotDir = txTmp.filePath(QStringLiteral("v1_mix_slot"));
                    makeV1Dir(mixSlotDir, true, false, QStringLiteral("mix_v1_A"));
                    studioDlg->loadDirectory(mixSlotDir);
                    waitStudio();
                    EXPECT_EQ(studioDlg->loadedV1RunIdInUi(), QStringLiteral("mix_v1_A"));
                    EXPECT_NEAR(studioDlg->readGeometryFromUi().txOffset.effectiveTauMm(), 10.0, 1e-6);
                    studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::ManualFixed);
                    studioDlg->setVoxelSizeInUi(1.0);
                    studioDlg->setUCorInUi(40.25);
                    studioDlg->setVCenterInUi(20.25);
                    studioDlg->applyRoiToUi(testRoi);
                    ct::recon::BatchQueueItem mixRow;
                    mixRow.inputDir = mixSlotDir; mixRow.displayName = QStringLiteral("mix_slot");
                    mixRow.autoRoi = false; mixRow.manualRoi = testRoi;
                    studioDlg->setBatchQueueItems({mixRow}, 0);
                    studioDlg->saveConfigToBatchRow();
                    ASSERT_EQ(studioDlg->batchQueueItems()[0].expectedSessionV1RunId, QStringLiteral("mix_v1_A"));

                    // 3) Replace mixSlotDir on disk with plain circular TIFF + geometry.json B (NO v1 manifest!)
                    makePlainCircularTiffDir(mixSlotDir);

                    // 3a) Pre-reload: Batch Queue, Studio Preview, and Studio Direct Export MUST ALL refuse with 0 output!
                    const QString mixPreQOut = txTmp.filePath(QStringLiteral("v1_mix_pre_queue_out"));
                    QDir().mkpath(mixPreQOut);
                    studioDlg->startBatchQueueToRootInUi(mixPreQOut, false);
                    waitStudio();
                    {
                        QFile sf(QDir(mixPreQOut).filePath(QStringLiteral("batch_recon_summary.json")));
                        ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
                        const QJsonObject root = QJsonDocument::fromJson(sf.readAll()).object();
                        EXPECT_EQ(root.value(QStringLiteral("failedItems")).toInt(), 1);
                        const QJsonObject itObj = root.value(QStringLiteral("items")).toArray().at(0).toObject();
                        EXPECT_EQ(itObj.value(QStringLiteral("slicesWritten")).toInt(), 0);
                        EXPECT_EQ(itObj.value(QStringLiteral("totalSlices")).toInt(), 0);
                    }
                    studioDlg->triggerPreviewSliceInUi();
                    waitStudio();
                    EXPECT_FALSE(studioDlg->hasSliceCanvasImageInUi());
                    EXPECT_FALSE(studioDlg->isExportButtonEnabled());
                    const QString mixPreStudioOut = txTmp.filePath(QStringLiteral("v1_mix_pre_studio_out"));
                    QDir().mkpath(mixPreStudioOut);
                    studioDlg->startStudioExportToDir(mixPreStudioOut);
                    waitStudio();
                    EXPECT_TRUE(QDir(mixPreStudioOut).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                    EXPECT_FALSE(QFileInfo::exists(QDir(mixPreStudioOut).filePath(QStringLiteral("recon_metadata.json"))));

                    // 3b) Load swapped row 0 for editing -> MUST reject v1 binding BEFORE format branching,
                    //     clear stale TX tau=10 & offsetScan=true, NOT carry old manual u/v/voxel/ROI,
                    //     render ghost-free baseline B scouts, and keep Queue blocked until explicitly saved!
                    studioDlg->loadBatchRowForEditingInUi(0);
                    waitStudio();
                    EXPECT_TRUE(studioDlg->loadedV1RunIdInUi().isEmpty());
                    EXPECT_NEAR(studioDlg->readGeometryFromUi().txOffset.effectiveTauMm(), 0.0, 1e-6);
                    EXPECT_FALSE(studioDlg->readGeometryFromUi().offsetScan);
                    EXPECT_NEAR(studioDlg->readGeometryFromUi().uCorPx, 39.5, 1e-6);
                    EXPECT_NEAR(studioDlg->readGeometryFromUi().vCenterPx, 23.5, 1e-6);
                    EXPECT_NEAR(studioDlg->readGeometryFromUi().voxelWidthMm, 0.5, 1e-6);
                    EXPECT_EQ(studioDlg->frontScoutRenderedImageInUi(), refPlainFrontB);
                    EXPECT_EQ(studioDlg->sideScoutRenderedImageInUi(), refPlainSideB);
                    EXPECT_EQ(studioDlg->batchQueueItems()[0].expectedSessionV1RunId, QStringLiteral("mix_v1_A"));

                    // 3c) Re-confirm B (same ManualFixed 40.25/20.25, voxel=1.0, testRoi) & Save row ->
                    //     BOTH Studio Export AND Batch Queue MUST match standalone baseline B bit-for-bit (0 pixel diff)!
                    studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::ManualFixed);
                    studioDlg->setVoxelSizeInUi(1.0);
                    studioDlg->setUCorInUi(40.25);
                    studioDlg->setVCenterInUi(20.25);
                    studioDlg->applyRoiToUi(testRoi);
                    studioDlg->saveConfigToBatchRow();
                    EXPECT_TRUE(studioDlg->batchQueueItems()[0].expectedSessionV1RunId.isEmpty());
                    EXPECT_TRUE(studioDlg->batchQueueItems()[0].expectedSessionV1Sha256.isEmpty());
                    EXPECT_NEAR(studioDlg->batchQueueItems()[0].customGeometry.txOffset.effectiveTauMm(), 0.0, 1e-6);
                    EXPECT_FALSE(studioDlg->batchQueueItems()[0].customGeometry.offsetScan);

                    const QString mixPostStudioOut = txTmp.filePath(QStringLiteral("v1_mix_post_studio_out"));
                    QDir().mkpath(mixPostStudioOut);
                    studioDlg->startStudioExportToDir(mixPostStudioOut);
                    waitStudio();
                    {
                        QFile mf(QDir(mixPostStudioOut).filePath(QStringLiteral("recon_metadata.json")));
                        ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
                        const QJsonObject meta = QJsonDocument::fromJson(mf.readAll()).object();
                        EXPECT_NEAR(meta.value(QStringLiteral("txEffectiveTauMm")).toDouble(), 0.0, 1e-6);
                        EXPECT_FALSE(meta.value(QStringLiteral("txOffsetEnabled")).toBool());
                        EXPECT_FALSE(meta.value(QStringLiteral("offsetScan")).toBool());
                        EXPECT_EQ(meta.value(QStringLiteral("sliceWidth")).toInt(), 40);
                        EXPECT_EQ(meta.value(QStringLiteral("totalSlices")).toInt(), 6);
                        EXPECT_NEAR(meta.value(QStringLiteral("uCorPx")).toDouble(), 40.25, 1e-6);
                        EXPECT_NEAR(meta.value(QStringLiteral("vCenterPx")).toDouble(), 20.25, 1e-6);
                        EXPECT_EQ(readAllTiffBytes(mixPostStudioOut), baseTiffs)
                            << "Studio export after v1->TIFF re-confirm must match standalone plain TIFF B bit-for-bit";
                    }

                    const QString mixPostQOut = txTmp.filePath(QStringLiteral("v1_mix_post_queue_out"));
                    QDir().mkpath(mixPostQOut);
                    studioDlg->startBatchQueueToRootInUi(mixPostQOut, false);
                    waitStudio();
                    {
                        QFile sf(QDir(mixPostQOut).filePath(QStringLiteral("batch_recon_summary.json")));
                        ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
                        const QJsonObject itObj = QJsonDocument::fromJson(sf.readAll()).object().value(QStringLiteral("items")).toArray().at(0).toObject();
                        EXPECT_EQ(itObj.value(QStringLiteral("state")).toString(), QStringLiteral("Completed"));
                        EXPECT_EQ(itObj.value(QStringLiteral("slicesWritten")).toInt(), 6);
                        const QString qSubOut = studioDlg->batchQueueItems()[0].outputDir;
                        QFile mf(QDir(qSubOut).filePath(QStringLiteral("recon_metadata.json")));
                        ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
                        const QJsonObject meta = QJsonDocument::fromJson(mf.readAll()).object();
                        EXPECT_NEAR(meta.value(QStringLiteral("txEffectiveTauMm")).toDouble(), 0.0, 1e-6);
                        EXPECT_FALSE(meta.value(QStringLiteral("offsetScan")).toBool());
                        EXPECT_EQ(readAllTiffBytes(qSubOut), baseTiffs)
                            << "Batch queue output after v1->TIFF re-confirm must match standalone plain TIFF B bit-for-bit";
                    }

                    // Review 6546607978 Medium #2: First-click order matrix when v1 scan_session.json disappears
                    // (replaced by plain TIFF): Export-first, Preview-first, and AutoCOR-first MUST ALL
                    // clear scanInfo_.valid, scouts, slice canvas, Open-in-Main-Window, Export/Preview buttons, and TX!
                    for (int firstOp = 0; firstOp < 3; ++firstOp) {
                        const QString orderSlot = txTmp.filePath(QStringLiteral("v1_order_slot_%1").arg(firstOp));
                        makeV1Dir(orderSlot, true, false, QStringLiteral("order_v1_A_%1").arg(firstOp));
                        studioDlg->loadDirectory(orderSlot);
                        waitStudio();
                        studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::ManualFixed);
                        studioDlg->setVoxelSizeInUi(1.0);
                        studioDlg->applyRoiToUi(testRoi);
                        studioDlg->triggerPreviewSliceInUi();
                        waitStudio();
                        ASSERT_TRUE(studioDlg->isDatasetLoadedInUi());
                        ASSERT_TRUE(studioDlg->hasScoutCanvasImageInUi());
                        ASSERT_TRUE(studioDlg->hasSliceCanvasImageInUi());
                        ASSERT_TRUE(studioDlg->isOpenInMainWindowEnabled());
                        ASSERT_TRUE(studioDlg->isExportButtonEnabled());

                        // Replace with plain circular TIFF so scan_session.json disappears!
                        makePlainCircularTiffDir(orderSlot);
                        if (firstOp == 0) {
                            const QString ordExpOut = txTmp.filePath(QStringLiteral("v1_order_exp_out"));
                            QDir().mkpath(ordExpOut);
                            studioDlg->startStudioExportToDir(ordExpOut);
                            waitStudio();
                            EXPECT_TRUE(QDir(ordExpOut).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                            EXPECT_FALSE(QFileInfo::exists(QDir(ordExpOut).filePath(QStringLiteral("recon_metadata.json"))));
                        } else if (firstOp == 1) {
                            studioDlg->triggerPreviewSliceInUi();
                            waitStudio();
                        } else {
                            studioDlg->triggerAutoCorInUi();
                            waitStudio();
                        }
                        EXPECT_FALSE(studioDlg->isDatasetLoadedInUi()) << "firstOp=" << firstOp;
                        EXPECT_FALSE(studioDlg->hasScoutCanvasImageInUi()) << "firstOp=" << firstOp;
                        EXPECT_FALSE(studioDlg->hasSliceCanvasImageInUi()) << "firstOp=" << firstOp;
                        EXPECT_FALSE(studioDlg->isOpenInMainWindowEnabled()) << "firstOp=" << firstOp;
                        EXPECT_FALSE(studioDlg->isExportButtonEnabled()) << "firstOp=" << firstOp;
                        EXPECT_FALSE(studioDlg->isPreviewButtonEnabled()) << "firstOp=" << firstOp;
                        EXPECT_NEAR(studioDlg->readGeometryFromUi().txOffset.effectiveTauMm(), 0.0, 1e-6) << "firstOp=" << firstOp;
                    }

                    // Review 6546607978 Blocker: Reverse mixed-format replacement — Confirmed plain circular TIFF ->
                    //   (1) Aborted TX v1, (2) Malformed scan_session.json, (3) Complete TX v1 archive-A.
                    // Pre-confirmation BOTH Studio & Batch Queue MUST produce 0 official files; after explicit reload
                    // & re-confirm, Complete TX v1 matches standalone A baseline bit-for-bit, while Aborted stays blocked!
                    const QString baseV1ADir = txTmp.filePath(QStringLiteral("v1_rev_base_A"));
                    makeV1Dir(baseV1ADir, true, false, QStringLiteral("rev_v1_A"));
                    studioDlg->loadDirectory(baseV1ADir);
                    waitStudio();
                    studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::ManualFixed);
                    studioDlg->setVoxelSizeInUi(1.0);
                    studioDlg->setUCorInUi(40.25);
                    studioDlg->setVCenterInUi(20.25);
                    studioDlg->applyRoiToUi(testRoi);
                    const QString baseV1AOut = txTmp.filePath(QStringLiteral("v1_rev_base_A_out"));
                    QDir().mkpath(baseV1AOut);
                    studioDlg->startStudioExportToDir(baseV1AOut);
                    waitStudio();
                    const auto baseV1ATiffs = readAllTiffBytes(baseV1AOut);
                    ASSERT_EQ(baseV1ATiffs.size(), 6u);

                    const QString revSlotDir = txTmp.filePath(QStringLiteral("v1_rev_slot"));
                    auto loadAndConfirmPlainBInSlot = [&]() {
                        makePlainCircularTiffDir(revSlotDir);
                        studioDlg->loadDirectory(revSlotDir);
                        waitStudio();
                        ASSERT_TRUE(studioDlg->isDatasetLoadedInUi());
                        ASSERT_TRUE(studioDlg->loadedV1RunIdInUi().isEmpty());
                        studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::ManualFixed);
                        studioDlg->setVoxelSizeInUi(1.0);
                        studioDlg->setUCorInUi(40.25);
                        studioDlg->setVCenterInUi(20.25);
                        studioDlg->applyRoiToUi(testRoi);
                        ct::recon::BatchQueueItem revRow;
                        revRow.inputDir = revSlotDir; revRow.displayName = QStringLiteral("rev_slot");
                        revRow.autoRoi = false; revRow.manualRoi = testRoi;
                        studioDlg->setBatchQueueItems({revRow}, 0);
                        studioDlg->saveConfigToBatchRow();
                        ASSERT_EQ(studioDlg->batchQueueItems()[0].expectedDatasetKind, ct::recon::ExpectedDatasetKind::ConfirmedNonV1);
                    };

                    // (1) Plain TIFF -> Aborted TX v1
                    loadAndConfirmPlainBInSlot();
                    makeV1Dir(revSlotDir, true, true, QStringLiteral("rev_v1_aborted"));
                    {
                        const QString rAbQ1 = txTmp.filePath(QStringLiteral("v1_rev_ab_q1"));
                        const QString rAbS1 = txTmp.filePath(QStringLiteral("v1_rev_ab_s1"));
                        QDir().mkpath(rAbQ1); QDir().mkpath(rAbS1);
                        studioDlg->startBatchQueueToRootInUi(rAbQ1, false);
                        waitStudio();
                        QFile sf(QDir(rAbQ1).filePath(QStringLiteral("batch_recon_summary.json")));
                        ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
                        EXPECT_EQ(QJsonDocument::fromJson(sf.readAll()).object().value(QStringLiteral("failedItems")).toInt(), 1);
                        studioDlg->startStudioExportToDir(rAbS1);
                        waitStudio();
                        EXPECT_TRUE(QDir(rAbS1).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                        EXPECT_FALSE(QFileInfo::exists(QDir(rAbS1).filePath(QStringLiteral("recon_metadata.json"))));
                        EXPECT_FALSE(studioDlg->isDatasetLoadedInUi());
                        EXPECT_FALSE(studioDlg->isExportButtonEnabled());
                        // Reload & re-confirm Aborted v1 -> STILL unpublishable in BOTH Studio & Queue!
                        studioDlg->loadBatchRowForEditingInUi(0);
                        waitStudio();
                        EXPECT_EQ(studioDlg->loadedV1RunIdInUi(), QStringLiteral("rev_v1_aborted"));
                        studioDlg->saveConfigToBatchRow();
                        const QString rAbQ2 = txTmp.filePath(QStringLiteral("v1_rev_ab_q2"));
                        const QString rAbS2 = txTmp.filePath(QStringLiteral("v1_rev_ab_s2"));
                        QDir().mkpath(rAbQ2); QDir().mkpath(rAbS2);
                        studioDlg->startStudioExportToDir(rAbS2);
                        waitStudio();
                        EXPECT_TRUE(QDir(rAbS2).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                        EXPECT_FALSE(QFileInfo::exists(QDir(rAbS2).filePath(QStringLiteral("recon_metadata.json"))));
                        studioDlg->startBatchQueueToRootInUi(rAbQ2, false);
                        waitStudio();
                        QFile sf2(QDir(rAbQ2).filePath(QStringLiteral("batch_recon_summary.json")));
                        ASSERT_TRUE(sf2.open(QIODevice::ReadOnly));
                        EXPECT_EQ(QJsonDocument::fromJson(sf2.readAll()).object().value(QStringLiteral("failedItems")).toInt(), 1);
                    }

                    // (2) Plain TIFF -> Malformed scan_session.json
                    loadAndConfirmPlainBInSlot();
                    {
                        QFile mf(QDir(revSlotDir).filePath(QStringLiteral("scan_session.json")));
                        ASSERT_TRUE(mf.open(QIODevice::WriteOnly));
                        mf.write("{");
                    }
                    {
                        const QString rMalQ = txTmp.filePath(QStringLiteral("v1_rev_mal_q"));
                        const QString rMalS = txTmp.filePath(QStringLiteral("v1_rev_mal_s"));
                        QDir().mkpath(rMalQ); QDir().mkpath(rMalS);
                        studioDlg->startBatchQueueToRootInUi(rMalQ, false);
                        waitStudio();
                        QFile sf(QDir(rMalQ).filePath(QStringLiteral("batch_recon_summary.json")));
                        ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
                        EXPECT_EQ(QJsonDocument::fromJson(sf.readAll()).object().value(QStringLiteral("failedItems")).toInt(), 1);
                        studioDlg->startStudioExportToDir(rMalS);
                        waitStudio();
                        EXPECT_TRUE(QDir(rMalS).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                        EXPECT_FALSE(QFileInfo::exists(QDir(rMalS).filePath(QStringLiteral("recon_metadata.json"))));
                        EXPECT_FALSE(studioDlg->isDatasetLoadedInUi());
                    }

                    // (3) Plain TIFF -> Complete TX v1 archive-A
                    loadAndConfirmPlainBInSlot();
                    makeV1Dir(revSlotDir, true, false, QStringLiteral("rev_v1_A"));
                    {
                        // Pre-reload: BOTH Batch Queue AND Studio Export MUST refuse with 0 official files!
                        const QString rCompQ1 = txTmp.filePath(QStringLiteral("v1_rev_comp_q1"));
                        const QString rCompS1 = txTmp.filePath(QStringLiteral("v1_rev_comp_s1"));
                        QDir().mkpath(rCompQ1); QDir().mkpath(rCompS1);
                        studioDlg->startBatchQueueToRootInUi(rCompQ1, false);
                        waitStudio();
                        {
                            QFile sf(QDir(rCompQ1).filePath(QStringLiteral("batch_recon_summary.json")));
                            ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
                            const QJsonObject root = QJsonDocument::fromJson(sf.readAll()).object();
                            EXPECT_EQ(root.value(QStringLiteral("failedItems")).toInt(), 1);
                            const QJsonObject itObj = root.value(QStringLiteral("items")).toArray().at(0).toObject();
                            EXPECT_EQ(itObj.value(QStringLiteral("slicesWritten")).toInt(), 0);
                            EXPECT_EQ(itObj.value(QStringLiteral("totalSlices")).toInt(), 0);
                        }
                        studioDlg->startStudioExportToDir(rCompS1);
                        waitStudio();
                        EXPECT_TRUE(QDir(rCompS1).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
                        EXPECT_FALSE(QFileInfo::exists(QDir(rCompS1).filePath(QStringLiteral("recon_metadata.json"))));
                        EXPECT_FALSE(studioDlg->isDatasetLoadedInUi());
                        EXPECT_FALSE(studioDlg->isExportButtonEnabled());

                        // Reload swapped row -> adopts A's fresh TX tau=10 / offsetScan=true / default voxel=0.5 (NOT old plain TIFF recipe)
                        studioDlg->loadBatchRowForEditingInUi(0);
                        waitStudio();
                        EXPECT_EQ(studioDlg->loadedV1RunIdInUi(), QStringLiteral("rev_v1_A"));
                        EXPECT_NEAR(studioDlg->readGeometryFromUi().txOffset.effectiveTauMm(), 10.0, 1e-6);
                        EXPECT_TRUE(studioDlg->readGeometryFromUi().offsetScan);
                        EXPECT_NEAR(studioDlg->readGeometryFromUi().voxelWidthMm, 0.5, 1e-6);
                        EXPECT_EQ(studioDlg->batchQueueItems()[0].expectedDatasetKind, ct::recon::ExpectedDatasetKind::ConfirmedNonV1);

                        // Re-confirm & save with ManualFixed 40.25/20.25, voxel=1.0, testRoi ->
                        // BOTH Studio Export AND Batch Queue match standalone TX v1 A baseline bit-for-bit!
                        studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::ManualFixed);
                        studioDlg->setVoxelSizeInUi(1.0);
                        studioDlg->setUCorInUi(40.25);
                        studioDlg->setVCenterInUi(20.25);
                        studioDlg->applyRoiToUi(testRoi);
                        studioDlg->saveConfigToBatchRow();
                        EXPECT_EQ(studioDlg->batchQueueItems()[0].expectedDatasetKind, ct::recon::ExpectedDatasetKind::ConfirmedSessionV1);
                        EXPECT_EQ(studioDlg->batchQueueItems()[0].expectedSessionV1RunId, QStringLiteral("rev_v1_A"));

                        const QString rCompS2 = txTmp.filePath(QStringLiteral("v1_rev_comp_s2"));
                        const QString rCompQ2 = txTmp.filePath(QStringLiteral("v1_rev_comp_q2"));
                        QDir().mkpath(rCompS2); QDir().mkpath(rCompQ2);
                        studioDlg->startStudioExportToDir(rCompS2);
                        waitStudio();
                        EXPECT_EQ(readAllTiffBytes(rCompS2), baseV1ATiffs)
                            << "Studio export after plain TIFF -> TX v1 re-confirm must match standalone A bit-for-bit";
                        studioDlg->startBatchQueueToRootInUi(rCompQ2, false);
                        waitStudio();
                        const QString qSubA = studioDlg->batchQueueItems()[0].outputDir;
                        EXPECT_EQ(readAllTiffBytes(qSubA), baseV1ATiffs)
                            << "Batch queue export after plain TIFF -> TX v1 re-confirm must match standalone A bit-for-bit";
                    }
                }
            }
            studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);

            // Mixed non-custom queue [TX, Circular] -> Apply to All from TX+Direct -> TX keeps (10,true), Circular keeps (0,false),
            // both have centerPolicy=Direct & autoCor=false; then single-row round-trip Direct->Auto->Manual->Direct!
            ct::recon::BatchQueueItem qTx, qCirc;
            qTx.inputDir = txDir; qTx.displayName = QStringLiteral("ui_tx"); qTx.useCustomGeometry = false;
            qCirc.inputDir = circDir; qCirc.displayName = QStringLiteral("ui_circ"); qCirc.useCustomGeometry = false;
            studioDlg->setBatchQueueItems({qTx, qCirc}, 0);
            studioDlg->applyGeometryToAllBatchRows();
            ASSERT_EQ(studioDlg->batchQueueItems().size(), 2u);
            EXPECT_NEAR(studioDlg->batchQueueItems()[0].customGeometry.txOffset.effectiveTauMm(), 10.0, 1e-6);
            EXPECT_TRUE(studioDlg->batchQueueItems()[0].customGeometry.offsetScan);
            EXPECT_EQ(studioDlg->batchQueueItems()[0].centerPolicy, ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
            EXPECT_FALSE(studioDlg->batchQueueItems()[0].autoCor);
            EXPECT_NEAR(studioDlg->batchQueueItems()[1].customGeometry.txOffset.effectiveTauMm(), 0.0, 1e-6);
            EXPECT_FALSE(studioDlg->batchQueueItems()[1].customGeometry.offsetScan);
            EXPECT_EQ(studioDlg->batchQueueItems()[1].centerPolicy, ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
            EXPECT_FALSE(studioDlg->batchQueueItems()[1].autoCor);

            // Round-trip Direct -> Auto -> Manual -> Direct on row 0
            studioDlg->selectBatchRow(0);
            studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AutoCalibrate);
            studioDlg->saveConfigToBatchRow();
            EXPECT_EQ(studioDlg->batchQueueItems()[0].centerPolicy, ct::recon::ReconCenterPolicy::AutoCalibrate);
            EXPECT_TRUE(studioDlg->batchQueueItems()[0].autoCor);
            EXPECT_NEAR(studioDlg->batchQueueItems()[0].customGeometry.txOffset.effectiveTauMm(), 10.0, 1e-6);

            studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::ManualFixed);
            studioDlg->saveConfigToBatchRow();
            EXPECT_EQ(studioDlg->batchQueueItems()[0].centerPolicy, ct::recon::ReconCenterPolicy::ManualFixed);
            EXPECT_FALSE(studioDlg->batchQueueItems()[0].autoCor);
            EXPECT_NEAR(studioDlg->batchQueueItems()[0].customGeometry.txOffset.effectiveTauMm(), 10.0, 1e-6);

            studioDlg->setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
            studioDlg->saveConfigToBatchRow();
            EXPECT_EQ(studioDlg->batchQueueItems()[0].centerPolicy, ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
            EXPECT_FALSE(studioDlg->batchQueueItems()[0].autoCor);
            EXPECT_NEAR(studioDlg->batchQueueItems()[0].customGeometry.txOffset.effectiveTauMm(), 10.0, 1e-6);
        }

        // Delete-edited-row regression (PR #21 review 6534262146 #1):
        // Apply custom +6 mm row A -> delete row A -> select normal zero-offset row B (useCustomGeometry=false)
        // WITHOUT loading B -> Save config to row -> B MUST stay tau=0 (never inherit A's +6 mm TX!),
        // and custom -6 mm row C saved without loading MUST keep -6 mm TX.
        {
            ct::recon::BatchQueueItem itemA;
            itemA.displayName = QStringLiteral("tx_del_A_pos6");
            itemA.inputDir = txTmp.filePath(itemA.displayName);
            itemA.useCustomGeometry = true;
            itemA.customGeometry = makeTxGeom(-195.53); // +6 mm

            ct::recon::BatchQueueItem itemB;
            itemB.displayName = QStringLiteral("tx_del_B_normal");
            itemB.inputDir = txTmp.filePath(itemB.displayName);
            itemB.useCustomGeometry = false; // Normal non-custom zero-offset row

            ct::recon::BatchQueueItem itemC;
            itemC.displayName = QStringLiteral("tx_del_C_neg6");
            itemC.inputDir = txTmp.filePath(itemC.displayName);
            itemC.useCustomGeometry = true;
            itemC.customGeometry = makeTxGeom(-207.53); // -6 mm

            studioDlg->setBatchQueueItems({itemA, itemB, itemC}, 0);
            studioDlg->applyGeometryToUi(itemA.customGeometry);
            const auto geomBeforeRemove = studioDlg->readGeometryFromUi();
            EXPECT_TRUE(geomBeforeRemove.txOffset.enabled);
            EXPECT_NEAR(geomBeforeRemove.txOffset.effectiveTauMm(), +6.0, 1e-6);

            studioDlg->selectBatchRow(0);
            studioDlg->removeSelectedBatchRow(); // Deletes A -> editingBatchRow_ becomes -1!
            ASSERT_EQ(studioDlg->batchQueueItems().size(), 2u);

            // Studio's currently loaded projection A MUST retain its +6 mm TX after removing queue row A
            const auto geomAfterRemove = studioDlg->readGeometryFromUi();
            EXPECT_TRUE(geomAfterRemove.txOffset.enabled);
            EXPECT_NEAR(geomAfterRemove.txOffset.effectiveTauMm(), +6.0, 1e-6);

            // Select normal row B (now index 0) WITHOUT loading for edit, then save config to row
            studioDlg->selectBatchRow(0);
            studioDlg->applyRoiToUi(manualRoi);
            studioDlg->saveConfigToBatchRow();
            const auto &savedB = studioDlg->batchQueueItems()[0];
            EXPECT_FALSE(savedB.customGeometry.txOffset.enabled);
            EXPECT_NEAR(savedB.customGeometry.txOffset.effectiveTauMm(), 0.0, 1e-6);

            // Reconstruct zero-offset block using savedB to verify zero-offset volume is uncorrupted
            auto zeroRefGeom = makeTxGeom(-201.53); // tau = 0
            zeroRefGeom.offsetScan = savedB.customGeometry.offsetScan;
            const auto fpZero = leapCpu.forwardProjectVolume(zeroRefGeom, fullRoi, vol, ct::recon::HardwareProfile::CpuOnly);
            ASSERT_TRUE(fpZero.ok);
            const QString zeroDir = txTmp.filePath(QStringLiteral("tx_zero_after_delete"));
            QDir().mkpath(zeroDir);
            ct::recon::ReconDatasetInfo dsZ;
            dsZ.valid = true;
            dsZ.directory = zeroDir;
            dsZ.format = ct::recon::ProjectionFormat::RawBinary;
            dsZ.inferredModality = ct::recon::ReconModality::ConeBeam;
            const std::size_t fn = 64 * 64;
            for (int f = 0; f < zeroRefGeom.totalFrames; ++f) {
                std::vector<float> raw(fn);
                for (std::size_t i = 0; i < fn; ++i) raw[i] = 20000.0f * std::exp(-fpZero.projections[static_cast<std::size_t>(f) * fn + i]);
                const QString p = QDir(zeroDir).filePath(QStringLiteral("z_%1.raw").arg(f, 3, 10, QLatin1Char('0')));
                QFile outF(p);
                ASSERT_TRUE(outF.open(QIODevice::WriteOnly));
                outF.write(reinterpret_cast<const char *>(raw.data()), static_cast<qint64>(raw.size() * sizeof(float)));
                dsZ.framePaths.push_back(p);
            }
            dsZ.detectedGeometry = savedB.customGeometry;
            const std::vector<float> air(fn, 20000.0f);
            const auto slZ = leapCpu.reconstructSingleSlice(dsZ, savedB.customGeometry, manualRoi, {}, air, 5.0, ct::recon::HardwareProfile::CpuOnly);
            ASSERT_TRUE(slZ.ok);
            double zSum = 0.0;
            int zCnt = 0;
            for (int iy = 0; iy < slZ.height; ++iy) {
                const double y = manualRoi.yMinMm + (iy + 0.5) * savedB.customGeometry.voxelWidthMm;
                if (y < -12.0 || y > -6.0) continue;
                for (int ix = 0; ix < slZ.width; ++ix) {
                    const double x = manualRoi.xMinMm + (ix + 0.5) * savedB.customGeometry.voxelWidthMm;
                    if (x >= 7.0 && x <= 13.0) {
                        zSum += slZ.pixels[static_cast<std::size_t>(iy) * slZ.width + ix];
                        ++zCnt;
                    }
                }
            }
            ASSERT_GT(zCnt, 20);
            EXPECT_GT(zSum / static_cast<double>(zCnt), 0.055) << "Row B saved after deleting +6 mm row A must reconstruct zero-offset block cleanly";

            // Select custom -6 mm row C (now index 1) WITHOUT loading -> save -> must keep -6 mm TX
            studioDlg->selectBatchRow(1);
            studioDlg->saveConfigToBatchRow();
            EXPECT_TRUE(studioDlg->batchQueueItems()[1].customGeometry.txOffset.enabled);
            EXPECT_NEAR(studioDlg->batchQueueItems()[1].customGeometry.txOffset.effectiveTauMm(), -6.0, 1e-6);

            // Clear all after loading +6 mm -> studio's currently loaded A keeps +6 mm TX,
            // while saving onto a newly added normal row D still produces tau = 0!
            studioDlg->applyGeometryToUi(itemA.customGeometry);
            studioDlg->clearBatchQueue();
            EXPECT_TRUE(studioDlg->readGeometryFromUi().txOffset.enabled);
            EXPECT_NEAR(studioDlg->readGeometryFromUi().txOffset.effectiveTauMm(), +6.0, 1e-6);

            // Verify single-slice reconstruction of still-open A after remove/clear produces identical block mean
            {
                const auto activeA = studioDlg->readGeometryFromUi();
                const auto fpA = leapCpu.forwardProjectVolume(itemA.customGeometry, fullRoi, vol, ct::recon::HardwareProfile::CpuOnly);
                ASSERT_TRUE(fpA.ok);
                const QString dirA = txTmp.filePath(QStringLiteral("tx_still_open_A"));
                QDir().mkpath(dirA);
                ct::recon::ReconDatasetInfo dsA;
                dsA.valid = true;
                dsA.directory = dirA;
                dsA.format = ct::recon::ProjectionFormat::RawBinary;
                dsA.inferredModality = ct::recon::ReconModality::ConeBeam;
                const std::size_t fnA = 64 * 64;
                for (int f = 0; f < itemA.customGeometry.totalFrames; ++f) {
                    std::vector<float> raw(fnA);
                    for (std::size_t i = 0; i < fnA; ++i) raw[i] = 20000.0f * std::exp(-fpA.projections[static_cast<std::size_t>(f) * fnA + i]);
                    const QString p = QDir(dirA).filePath(QStringLiteral("a_%1.raw").arg(f, 3, 10, QLatin1Char('0')));
                    QFile outF(p);
                    ASSERT_TRUE(outF.open(QIODevice::WriteOnly));
                    outF.write(reinterpret_cast<const char *>(raw.data()), static_cast<qint64>(raw.size() * sizeof(float)));
                    dsA.framePaths.push_back(p);
                }
                dsA.detectedGeometry = itemA.customGeometry;
                const std::vector<float> airA(fnA, 20000.0f);
                const auto slBefore = leapCpu.reconstructSingleSlice(dsA, geomBeforeRemove, manualRoi, {}, airA, 5.0, ct::recon::HardwareProfile::CpuOnly);
                const auto slAfter = leapCpu.reconstructSingleSlice(dsA, activeA, manualRoi, {}, airA, 5.0, ct::recon::HardwareProfile::CpuOnly);
                ASSERT_TRUE(slBefore.ok && slAfter.ok);
                ASSERT_EQ(slBefore.pixels.size(), slAfter.pixels.size());
                double maxDiff = 0.0;
                for (std::size_t i = 0; i < slBefore.pixels.size(); ++i) {
                    maxDiff = std::max(maxDiff, std::abs(static_cast<double>(slBefore.pixels[i]) - static_cast<double>(slAfter.pixels[i])));
                }
                EXPECT_LT(maxDiff, 1e-6) << "Removing/clearing batch queue rows must not alter active studio projection geometry";
            }

            studioDlg->setBatchQueueItems({itemB}, -1);
            studioDlg->selectBatchRow(0);
            studioDlg->saveConfigToBatchRow();
            EXPECT_FALSE(studioDlg->batchQueueItems()[0].customGeometry.txOffset.enabled);
            EXPECT_NEAR(studioDlg->batchQueueItems()[0].customGeometry.txOffset.effectiveTauMm(), 0.0, 1e-6);
        }
    }

    // 4) Float and re-dock CT Reconstruction Studio cleanly
    ASSERT_TRUE(shell.floatDocument(QStringLiteral("recon.studio")));
    pumpEvents(100);
    EXPECT_NE(ct::findHelicalReconStudio(shell.window()), nullptr);
    ASSERT_TRUE(shell.dockDocument(QStringLiteral("recon.studio")));
    pumpEvents(100);

    // 5) Light theme verification with collapsed Ribbon, then restore expanded Ribbon
    tm.applyAppearance(1); // Light
    pumpEvents(120);
    EXPECT_TRUE(shell.window()->grab().save(
        QDir(outDir).filePath(QStringLiteral("docked-recon-ribbon-collapsed-light.png"))));

    shell.setRibbonCollapsed(false);
    pumpEvents(120);
    EXPECT_FALSE(shell.isRibbonCollapsed());
    if (QAction *wsAct = shell.commands().action(QStringLiteral("ct.workspace.ribbon_collapse"))) {
        EXPECT_FALSE(wsAct->isChecked());
    }
    shell.closeDocument(QStringLiteral("recon.studio"));
    shell.closeDocument(imgId);
    pumpEvents(60);

    // Missing opposite / missing primary orthogonal scout canvas contract (PR #20 review #2)
    {
        ct::detail::OrthogonalRoiCanvas canvas(ct::detail::OrthogonalRoiCanvas::AxisKind::Front0DegYZ);
        canvas.resize(484, 458);
        canvas.show();
        std::vector<float> pri(64 * 64, 0.1f);
        for (int y = 20; y < 44; ++y) {
            for (int x = 20; x < 44; ++x) pri[static_cast<std::size_t>(y) * 64 + x] = 1.0f;
        }
        // CW short-scan: 90 deg primary present, 270 deg opposite missing
        canvas.setDualScoutData(pri, {}, 64, 64, -25.0, 25.0, -25.0, 25.0, -25.0, 25.0,
                                31.5, 0.8, +1.0, -1.0, 90, 270);
        canvas.setOverlayMode(ct::detail::OrthogonalRoiCanvas::OverlayMode::MaxEnvelope);
        pumpEvents(40);
        EXPECT_TRUE(canvas.hasScout());
        EXPECT_TRUE(canvas.currentDisplayTitle().contains(QStringLiteral("90°")));
        EXPECT_TRUE(canvas.currentDisplayTitle().contains(QStringLiteral("270°")));
        EXPECT_TRUE(canvas.currentDisplayTitle().contains(QStringLiteral("缺失")) ||
                    canvas.currentDisplayTitle().contains(QStringLiteral("Missing")));

        canvas.setOverlayMode(ct::detail::OrthogonalRoiCanvas::OverlayMode::OppositeOnly);
        pumpEvents(40);
        EXPECT_FALSE(canvas.hasScout()) << "OppositeOnly must NOT fall back to rendering primary pixels";
        EXPECT_TRUE(canvas.renderedCompositeImage().isNull());
        EXPECT_TRUE(canvas.currentDisplayTitle().contains(QStringLiteral("270°")));
        EXPECT_TRUE(canvas.currentDisplayTitle().contains(QStringLiteral("缺失")) ||
                    canvas.currentDisplayTitle().contains(QStringLiteral("Missing")));

        // CCW short-scan: 90 deg primary missing, 270 deg opposite present
        canvas.setDualScoutData({}, pri, 64, 64, -25.0, 25.0, -25.0, 25.0, -25.0, 25.0,
                                31.5, 0.8, +1.0, -1.0, 90, 270);
        canvas.setOverlayMode(ct::detail::OrthogonalRoiCanvas::OverlayMode::PrimaryOnly);
        pumpEvents(40);
        EXPECT_FALSE(canvas.hasScout()) << "PrimaryOnly must NOT fall back to rendering opposite pixels";
        canvas.setOverlayMode(ct::detail::OrthogonalRoiCanvas::OverlayMode::OppositeOnly);
        pumpEvents(40);
        EXPECT_TRUE(canvas.hasScout());
        canvas.setOverlayMode(ct::detail::OrthogonalRoiCanvas::OverlayMode::MaxEnvelope);
        pumpEvents(40);
        EXPECT_TRUE(canvas.hasScout());
        EXPECT_TRUE(canvas.currentDisplayTitle().contains(QStringLiteral("270°")));
        EXPECT_TRUE(canvas.currentDisplayTitle().contains(QStringLiteral("90°")));
        canvas.close();
        pumpEvents(30);
    }
}

TEST(CtVisual, SessionV1HelicalStudioPreviewHotSwapAndFirstFrameParity) {
    // Review 6554571668 P1 real Qt Studio verification:
    //   1) Hot-switching Session V1 HelicalCBCT archive A -> B at the SAME path in ONE Studio window
    //      produces raw Float32 preview pixels identical to a fresh Studio window on B (not stale A),
    //      with peak X moving from left to right, while consecutive previews of B still reuse RAM cache.
    //   2) FirstFrame Z=[8,14] mm Studio preview at Z=10.75 & Z=11.25 mm matches official
    //      exportSessionV1OfficialVolume Float32 slices 5 & 6 (never all-zero, exact orientation & intensity).
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());

    constexpr int rawW = 56, rawH = 48;
    constexpr int roiX = 4, roiY = 10, detCols = 48, detRows = 32;
    constexpr int totalFrames = 72, projsPerTurn = 36;
    constexpr double sod = 200.0, sdd = 400.0, psize = 1.0, vox = 0.5, pitch = 12.0;
    constexpr double dzStep = pitch / static_cast<double>(projsPerTurn);
    constexpr double szOrigin = 100.0, dzOrigin = 102.0;
    constexpr double ppRawX = 28.5, ppRawY = 22.0, corRes = 0.75;
    constexpr double uDirect = (ppRawX - roiX) + corRes;
    constexpr double vDirect = (ppRawY - roiY);
    constexpr double kPi = 3.14159265358979323846;

    struct Sphere { double cx, cy, cz, r, mu; };
    auto raySphereChord = [](double ox, double oy, double oz, double dx, double dy, double dz, const Sphere &s) -> double {
        const double ex = ox - s.cx, ey = oy - s.cy, ez = oz - s.cz;
        const double b = ex * dx + ey * dy + ez * dz;
        const double c = ex * ex + ey * ey + ez * ez - s.r * s.r;
        const double disc = b * b - c;
        return (disc > 0.0) ? (2.0 * std::sqrt(disc)) : 0.0;
    };

    auto buildV1HelicalDir = [&](const QString &dirPath, const QString &runId, const QString &refStr,
                                 const std::vector<Sphere> &spheres) {
        QDir(dirPath).removeRecursively();
        ASSERT_TRUE(QDir().mkpath(QDir(dirPath).filePath(QStringLiteral("Projections"))));

        const double totalTravel = dzStep * static_cast<double>(totalFrames - 1);
        QJsonObject detObj{
            {QStringLiteral("model"), QStringLiteral("Varex4343HE")},
            {QStringLiteral("modeId"), QStringLiteral("Mode2_Sim")},
            {QStringLiteral("binX"), 1}, {QStringLiteral("binY"), 1},
            {QStringLiteral("rawWidth"), rawW}, {QStringLiteral("rawHeight"), rawH},
            {QStringLiteral("pixelWidthMm"), psize}, {QStringLiteral("pixelHeightMm"), psize},
            {QStringLiteral("configuredFrameRateHz"), 15.0},
            {QStringLiteral("clockwiseDegrees"), 0},
            {QStringLiteral("flipX"), false}, {QStringLiteral("flipY"), false},
            {QStringLiteral("roi"), QJsonArray{roiX, roiY, detCols, detRows}},
            {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{ppRawX, ppRawY}},
            {QStringLiteral("principalPointOutputPx"), QJsonArray{ppRawX - roiX, ppRawY - roiY}},
            {QStringLiteral("corResidualPx"), corRes},
            {QStringLiteral("detectorTiltDeg"), 0.0},
        };
        QJsonObject txObj{
            {QStringLiteral("txCenterMm"), 0.0}, {QStringLiteral("txActualMm"), 0.0},
            {QStringLiteral("txMechanicalOffsetMm"), 0.0},
            {QStringLiteral("txSignToDetectorU"), 1},
            {QStringLiteral("txSignAppliedInOutputCoords"), true},
            {QStringLiteral("txPoseSource"), QStringLiteral("Measured")},
            {QStringLiteral("txPoseTrusted"), true},
        };
        QJsonObject sess{
            {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1")},
            {QStringLiteral("schemaVersion"), 1},
            {QStringLiteral("runId"), runId},
            {QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT")},
            {QStringLiteral("stationCalibrated"), true},
            {QStringLiteral("geometry"), QJsonObject{
                {QStringLiteral("geomCalibVersion"), QStringLiteral("test-geom-v1")},
                {QStringLiteral("sodMm"), sod}, {QStringLiteral("sddMm"), sdd},
                {QStringLiteral("tx"), txObj},
                {QStringLiteral("detector"), detObj}}},
            {QStringLiteral("intensity"), QJsonObject{
                {QStringLiteral("domain"), QStringLiteral("LineIntegral")},
                {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                {QStringLiteral("endianness"), QStringLiteral("Little")},
                {QStringLiteral("headerBytes"), 0},
                {QStringLiteral("validBits"), 32},
                {QStringLiteral("appliedCorrections"), QJsonObject{
                    {QStringLiteral("offsetApplied"), true},
                    {QStringLiteral("gainApplied"), true},
                    {QStringLiteral("defectMapApplied"), true}}}}},
            {QStringLiteral("plannedTrajectory"), QJsonObject{
                {QStringLiteral("plannedProjectionCount"), totalFrames},
                {QStringLiteral("projsPerTurn"), projsPerTurn},
                {QStringLiteral("plannedStartAngleDeg"), 0.0},
                {QStringLiteral("plannedAngularSpanDeg"), 720.0},
                {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                {QStringLiteral("angleZeroRef"), QStringLiteral("TR_Home_0deg")},
                {QStringLiteral("helical"), QJsonObject{
                    {QStringLiteral("enabled"), true},
                    {QStringLiteral("plannedPitchMmPerTurn"), pitch},
                    {QStringLiteral("plannedTurns"), 2.0},
                    {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                    {QStringLiteral("zReferenceConvention"), refStr},
                    {QStringLiteral("szOriginMm"), szOrigin},
                    {QStringLiteral("dzOriginMm"), dzOrigin},
                    {QStringLiteral("szToObjectZSign"), 1}}}}},
            {QStringLiteral("validationPolicy"), QJsonObject{
                {QStringLiteral("txDriftToleranceMm"), 0.0},
                {QStringLiteral("szDzSyncToleranceMm"), 0.05},
                {QStringLiteral("angleDeviationToleranceDeg"), 0.0}}},
        };
        const QByteArray sessBytes = QJsonDocument(sess).toJson(QJsonDocument::Indented);
        const QString sessSha = QString::fromLatin1(QCryptographicHash::hash(sessBytes, QCryptographicHash::Sha256).toHex());
        {
            QFile sf(QDir(dirPath).filePath(QStringLiteral("scan_session.json")));
            ASSERT_TRUE(sf.open(QIODevice::WriteOnly));
            ASSERT_EQ(sf.write(sessBytes), sessBytes.size());
        }
        QFile jf(QDir(dirPath).filePath(QStringLiteral("projections.committed.jsonl")));
        ASSERT_TRUE(jf.open(QIODevice::WriteOnly));

        std::vector<ct::recon::CommittedProjectionRecord> committed;
        committed.reserve(static_cast<std::size_t>(totalFrames));
        std::vector<float> frame(static_cast<std::size_t>(detRows) * detCols, 0.0f);
        for (int k = 0; k < totalFrames; ++k) {
            const double angDeg = 360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn);
            const double angRad = angDeg * kPi / 180.0;
            const double sz = szOrigin + dzStep * static_cast<double>(k);
            const double dz = dzOrigin + dzStep * static_cast<double>(k);
            const double zSrc = (refStr == QStringLiteral("FirstFrame"))
                                    ? (sz - szOrigin)
                                    : ((sz - szOrigin) - 0.5 * totalTravel);
            const double ca = std::cos(angRad), sa = std::sin(angRad);
            const double sx = sod * ca, sy = sod * sa;
            std::fill(frame.begin(), frame.end(), 0.0f);
            for (int r = 0; r < detRows; ++r) {
                const double dv = (static_cast<double>(r) - vDirect) * psize;
                for (int c = 0; c < detCols; ++c) {
                    const double du = (static_cast<double>(c) - uDirect) * psize;
                    const double px = (sod - sdd) * ca - du * sa;
                    const double py = (sod - sdd) * sa + du * ca;
                    const double pz = zSrc + dv;
                    double rx = px - sx, ry = py - sy, rz = pz - zSrc;
                    const double rn = std::sqrt(rx * rx + ry * ry + rz * rz);
                    rx /= rn; ry /= rn; rz /= rn;
                    double li = 0.0;
                    for (const auto &sp : spheres) li += sp.mu * raySphereChord(sx, sy, zSrc, rx, ry, rz, sp);
                    frame[static_cast<std::size_t>(r) * detCols + static_cast<std::size_t>(c)] = static_cast<float>(li);
                }
            }
            const QString rel = QStringLiteral("Projections/Proj_%1.raw").arg(k + 1, 6, 10, QLatin1Char('0'));
            const QByteArray rawBytes(reinterpret_cast<const char *>(frame.data()),
                                      static_cast<int>(frame.size() * sizeof(float)));
            QFile pf(QDir(dirPath).filePath(rel));
            ASSERT_TRUE(pf.open(QIODevice::WriteOnly));
            ASSERT_EQ(pf.write(rawBytes), rawBytes.size());
            const QString sha = QString::fromLatin1(QCryptographicHash::hash(rawBytes, QCryptographicHash::Sha256).toHex());

            ct::recon::CommittedProjectionRecord r;
            r.schemaVersion = 1; r.runId = runId; r.projectionIndex = k + 1;
            r.sourceFrameFirst = k + 1; r.sourceFrameLast = k + 1; r.averagedFrames = 1;
            r.aggregationVersion = QStringLiteral("single-f32-v1");
            r.relativePath = rel; r.pixelFormat = QStringLiteral("Float32");
            r.storageContainer = QStringLiteral("raw");
            r.width = detCols; r.height = detRows; r.byteLength = rawBytes.size(); r.sha256 = sha;
            r.appliedCorrections = {true, true, true};
            r.cumulativeAngleDeg = angDeg; r.szMm = sz; r.dzMm = dz; r.txMm = 0.0;
            r.poseSource = ct::recon::PoseSource::Measured; r.poseTrusted = true;
            committed.push_back(r);

            QJsonObject rec{
                {QStringLiteral("schemaVersion"), 1},
                {QStringLiteral("runId"), runId},
                {QStringLiteral("projectionIndex"), k + 1},
                {QStringLiteral("sourceFrameRange"), QJsonArray{k + 1, k + 1}},
                {QStringLiteral("averagedFrames"), 1},
                {QStringLiteral("aggregationVersion"), QStringLiteral("single-f32-v1")},
                {QStringLiteral("relativePath"), rel},
                {QStringLiteral("pixelFormat"), QStringLiteral("Float32")},
                {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                {QStringLiteral("width"), detCols},
                {QStringLiteral("height"), detRows},
                {QStringLiteral("byteLength"), rawBytes.size()},
                {QStringLiteral("sha256"), sha},
                {QStringLiteral("appliedCorrections"), QJsonObject{
                    {QStringLiteral("offsetApplied"), true},
                    {QStringLiteral("gainApplied"), true},
                    {QStringLiteral("defectMapApplied"), true}}},
                {QStringLiteral("cumulativeAngleDeg"), angDeg},
                {QStringLiteral("szMm"), sz},
                {QStringLiteral("dzMm"), dz},
                {QStringLiteral("txMm"), 0.0},
                {QStringLiteral("poseSource"), QStringLiteral("Measured")},
                {QStringLiteral("poseTrusted"), true},
            };
            jf.write(QJsonDocument(rec).toJson(QJsonDocument::Compact) + "\n");
        }
        {
            QJsonObject fin{
                {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session-final/v1")},
                {QStringLiteral("schemaVersion"), 1},
                {QStringLiteral("runId"), runId},
                {QStringLiteral("status"), QStringLiteral("Completed")},
                {QStringLiteral("scanSessionSha256"), sessSha},
                {QStringLiteral("committedLogSha256"), ct::recon::computeCanonicalCommittedIndexSha256(committed)},
                {QStringLiteral("plannedProjectionCount"), totalFrames},
                {QStringLiteral("committedUniqueCount"), totalFrames},
                {QStringLiteral("missingIndices"), QJsonArray{}},
                {QStringLiteral("untrustedPoseCount"), 0},
                {QStringLiteral("publishable"), true},
                {QStringLiteral("abortReason"), QString()},
            };
            QFile ff(QDir(dirPath).filePath(QStringLiteral("session_final.json")));
            ASSERT_TRUE(ff.open(QIODevice::WriteOnly));
            ff.write(QJsonDocument(fin).toJson(QJsonDocument::Indented));
        }
    };

    auto waitStudio = [](ct::detail::HelicalReconStudioDialog *dlg) {
        QElapsedTimer et;
        et.start();
        while (dlg->isStudioBusy() && et.elapsed() < 30000) {
            QApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(10);
        }
        QApplication::processEvents(QEventLoop::AllEvents, 20);
        ASSERT_FALSE(dlg->isStudioBusy());
    };

    // Part 1: Hot-swap A -> B at SAME path in ONE Studio window vs fresh Studio window B
    const QString samePath = tmp.filePath(QStringLiteral("studio_same_path"));
    const QString freshBPath = tmp.filePath(QStringLiteral("studio_fresh_b"));
    const std::vector<Sphere> sphA = {{-3.5, 1.0, -1.0, 2.8, 0.25}, {2.5, -2.5, -1.0, 1.4, 0.14}};
    const std::vector<Sphere> sphB = {{+3.5, 1.0, -1.0, 2.8, 0.25}, {-2.5, -2.5, -1.0, 1.4, 0.14}};
    buildV1HelicalDir(samePath, QStringLiteral("hel-studio-a"), QStringLiteral("Midpoint"), sphA);
    buildV1HelicalDir(freshBPath, QStringLiteral("hel-studio-b"), QStringLiteral("Midpoint"), sphB);

    ct::helical::clearProjectionMemoryCache();
    ct::recon::clearSessionV1PreviewCache();
    const ct::recon::ReconRoiBox midRoi{-8.0, 8.0, -8.0, 8.0, -3.0, 3.0};

    std::vector<std::vector<float>> prevA(3), hotB(3), freshB(3);
    const std::array<double, 3> zs = {-1.25, -0.75, 0.0};
    {
        ct::detail::HelicalReconStudioDialog dlg(nullptr);
        dlg.resize(1300, 820);
        dlg.show();
        pumpEvents(40);

        dlg.loadDirectory(samePath);
        waitStudio(&dlg);
        ASSERT_TRUE(dlg.isDatasetLoadedInUi());
        ASSERT_EQ(dlg.loadedV1RunIdInUi(), QStringLiteral("hel-studio-a"));
        dlg.setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
        dlg.setRoiBoxInUi(midRoi);
        for (int i = 0; i < 3; ++i) {
            dlg.setPreviewZInUi(zs[static_cast<std::size_t>(i)]);
            dlg.triggerPreviewSliceInUi();
            waitStudio(&dlg);
            ASSERT_TRUE(dlg.hasSliceCanvasImageInUi());
            prevA[static_cast<std::size_t>(i)] = dlg.lastPreviewSlicePixelsInUi();
            ASSERT_EQ(prevA[static_cast<std::size_t>(i)].size(), 1024u);
        }

        // Replace samePath in-place with B and reload in the SAME Studio window (NO manual cache clear!)
        buildV1HelicalDir(samePath, QStringLiteral("hel-studio-b"), QStringLiteral("Midpoint"), sphB);
        dlg.loadDirectory(samePath);
        waitStudio(&dlg);
        ASSERT_TRUE(dlg.isDatasetLoadedInUi());
        ASSERT_EQ(dlg.loadedV1RunIdInUi(), QStringLiteral("hel-studio-b"));
        dlg.setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
        dlg.setRoiBoxInUi(midRoi);
        for (int i = 0; i < 3; ++i) {
            dlg.setPreviewZInUi(zs[static_cast<std::size_t>(i)]);
            dlg.triggerPreviewSliceInUi();
            waitStudio(&dlg);
            ASSERT_TRUE(dlg.hasSliceCanvasImageInUi());
            hotB[static_cast<std::size_t>(i)] = dlg.lastPreviewSlicePixelsInUi();
            ASSERT_EQ(hotB[static_cast<std::size_t>(i)].size(), 1024u);
            if (i >= 1) {
                const QString beTxt = dlg.lastPreviewBackendUsedInUi();
                EXPECT_TRUE(beTxt.contains(QStringLiteral("RAM ")) && !beTxt.contains(QStringLiteral("RAM 0%")))
                    << "Consecutive B preview must reuse RAM cache; backend=" << beTxt.toStdString();
            }
        }
        dlg.close();
        pumpEvents(30);
    }

    // Fresh Studio window on B with all caches cleared
    ct::helical::clearProjectionMemoryCache();
    ct::recon::clearSessionV1PreviewCache();
    {
        ct::detail::HelicalReconStudioDialog dlgFresh(nullptr);
        dlgFresh.resize(1300, 820);
        dlgFresh.show();
        pumpEvents(40);
        dlgFresh.loadDirectory(freshBPath);
        waitStudio(&dlgFresh);
        ASSERT_TRUE(dlgFresh.isDatasetLoadedInUi());
        dlgFresh.setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
        dlgFresh.setRoiBoxInUi(midRoi);
        for (int i = 0; i < 3; ++i) {
            dlgFresh.setPreviewZInUi(zs[static_cast<std::size_t>(i)]);
            dlgFresh.triggerPreviewSliceInUi();
            waitStudio(&dlgFresh);
            freshB[static_cast<std::size_t>(i)] = dlgFresh.lastPreviewSlicePixelsInUi();
            ASSERT_EQ(freshB[static_cast<std::size_t>(i)].size(), 1024u);
        }
        dlgFresh.close();
        pumpEvents(30);
    }

    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(hotB[static_cast<std::size_t>(i)], freshB[static_cast<std::size_t>(i)]) << "zIdx=" << i;
        float maxDiffAB = 0.0f;
        for (std::size_t p = 0; p < 1024u; ++p) {
            maxDiffAB = std::max(maxDiffAB, std::abs(hotB[static_cast<std::size_t>(i)][p] - prevA[static_cast<std::size_t>(i)][p]));
        }
        EXPECT_GT(maxDiffAB, 0.2f) << "Hot-swapped B must differ strongly from A at zIdx=" << i;
    }

    // Part 2: FirstFrame Z=[8,14] mm real Studio preview at Z=10.75 & Z=11.25 vs official Float32 export
    const QString ffPath = tmp.filePath(QStringLiteral("studio_first_frame"));
    const QString ffOffOut = tmp.filePath(QStringLiteral("studio_ff_official"));
    ASSERT_TRUE(QDir().mkpath(ffOffOut));
    const std::vector<Sphere> sphFF = {{-3.2, 1.5, 11.0, 2.8, 0.24}, {3.2, -2.0, 11.0, 1.5, 0.15}};
    buildV1HelicalDir(ffPath, QStringLiteral("hel-studio-ff"), QStringLiteral("FirstFrame"), sphFF);
    const ct::recon::ReconRoiBox ffRoi{-8.0, 8.0, -8.0, 8.0, 8.0, 14.0};

    ct::recon::ReconGeometry ffReq;
    ffReq.modality = ct::recon::ReconModality::Helical;
    ffReq.centerPolicy = ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect;
    ffReq.voxelWidthMm = vox; ffReq.voxelHeightMm = vox;
    ct::recon::ReconExportOptions ffExp;
    ffExp.outputDir = ffOffOut;
    ffExp.bitDepth = ct::recon::OutputBitDepth::Float32;
    ffExp.autoEstimateWindow = false;
    ffExp.skipExistingSlabs = false;
    const auto offFF = ct::recon::exportSessionV1OfficialVolume(
        ffPath, ffReq, ffRoi, ffExp, ct::recon::HardwareProfile::CpuOnly);
    ASSERT_TRUE(offFF.batchResult.ok) << offFF.batchResult.errorText.toStdString();

    ct::helical::clearProjectionMemoryCache();
    ct::recon::clearSessionV1PreviewCache();
    {
        ct::detail::HelicalReconStudioDialog dlgFF(nullptr);
        dlgFF.resize(1300, 820);
        dlgFF.show();
        pumpEvents(40);
        dlgFF.loadDirectory(ffPath);
        waitStudio(&dlgFF);
        ASSERT_TRUE(dlgFF.isDatasetLoadedInUi());
        dlgFF.setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
        dlgFF.setRoiBoxInUi(ffRoi);

        for (const auto [sliceIdx, zPhys] : std::array<std::pair<int, double>, 2>{{{5, 10.75}, {6, 11.25}}}) {
            dlgFF.setPreviewZInUi(zPhys);
            dlgFF.triggerPreviewSliceInUi();
            waitStudio(&dlgFF);
            ASSERT_TRUE(dlgFF.hasSliceCanvasImageInUi());
            const auto pix = dlgFF.lastPreviewSlicePixelsInUi();
            ASSERT_EQ(pix.size(), 1024u);

            ct::io::LoadedCtImage offImg;
            QString err;
            ASSERT_TRUE(ct::io::loadCtImageFile(
                ct::recon::sessionSliceTiffPath(ffOffOut, ffExp.filePrefix, sliceIdx),
                &offImg, &err, -1, ct::io::ImageDecodeOptions::forBatch()));
            ASSERT_TRUE(offImg.native && offImg.native->type == ct::io::RawPixelType::Float32);
            const auto *base = static_cast<const std::uint8_t *>(offImg.native->nativeDataPtr());
            const std::size_t stride = offImg.native->nativeRowStrideBytes();
            float maxVal = -1e30f, maxDiff = 0.0f;
            for (int r = 0; r < 32; ++r) {
                const auto *row = reinterpret_cast<const float *>(base + static_cast<std::size_t>(r) * stride);
                for (int c = 0; c < 32; ++c) {
                    const float pv = pix[static_cast<std::size_t>(r) * 32 + c];
                    maxVal = std::max(maxVal, pv);
                    maxDiff = std::max(maxDiff, std::abs(pv - row[c]));
                }
            }
            EXPECT_GT(maxVal, 0.05f) << "FirstFrame Studio preview must NOT be all-zero at z=" << zPhys;
            EXPECT_LT(maxDiff, 1e-4f) << "FirstFrame Studio preview must match official slice " << sliceIdx;
        }
        dlgFF.close();
        pumpEvents(30);
    }
}

TEST(CtVisual, SessionV1HelicalStudioBhcZeroReloadAndRarPreviewParity) {
    // Review 6555099279 P1 & P2 real Qt Studio controls verification:
    //   1) Real Qt BHC controls: Off -> SteelCopper 80% -> retain preset & manually set strength to 0% ->
    //      reload same directory -> save/reload batch row -> Custom poly. Verify 0% matches Off and official
    //      export identically, 80% & Custom apply identically across preview and export.
    //   2) Real Qt RAR controls: Projection Stripe Median Off vs On on complete 72/72 archive matches
    //      official Stage-2 RAR slice bit-for-bit; partial 52/72 archive explicitly shows deferred-artifact
    //      status badge and sliceInfo/telemetry notice naming the deferred RAR item.
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    constexpr int rawW = 56, rawH = 48, roiX = 4, roiY = 10, detCols = 48, detRows = 32;
    constexpr int totalFrames = 72, projsPerTurn = 36;
    constexpr double sod = 200.0, sdd = 400.0, psize = 1.0, vox = 0.5, pitch = 12.0;
    constexpr double dzStep = pitch / static_cast<double>(projsPerTurn);
    constexpr double szOrigin = 100.0, dzOrigin = 102.0;
    constexpr double ppRawX = 28.5, ppRawY = 22.0, corRes = 0.75;
    constexpr double uDirect = (ppRawX - roiX) + corRes, vDirect = (ppRawY - roiY);
    constexpr double kPi = 3.14159265358979323846;

    struct Sphere { double cx, cy, cz, r, mu; };
    const std::vector<Sphere> spheres = {{-3.0, 1.5, 11.0, 2.8, 0.24}, {3.2, -2.0, 11.0, 1.5, 0.16}};
    auto raySphereChord = [](double ox, double oy, double oz, double dx, double dy, double dz, const Sphere &s) -> double {
        const double ex = ox - s.cx, ey = oy - s.cy, ez = oz - s.cz;
        const double b = ex * dx + ey * dy + ez * dz;
        const double c = ex * ex + ey * ey + ez * ez - s.r * s.r;
        const double disc = b * b - c;
        return (disc > 0.0) ? (2.0 * std::sqrt(disc)) : 0.0;
    };

    auto buildV1Dir = [&](const QString &dirPath, const QString &runId, int committedCount) {
        QDir(dirPath).removeRecursively();
        ASSERT_TRUE(QDir().mkpath(QDir(dirPath).filePath(QStringLiteral("Projections"))));
        QJsonObject detObj{
            {QStringLiteral("model"), QStringLiteral("Varex4343HE")}, {QStringLiteral("modeId"), QStringLiteral("Mode2_Sim")},
            {QStringLiteral("binX"), 1}, {QStringLiteral("binY"), 1},
            {QStringLiteral("rawWidth"), rawW}, {QStringLiteral("rawHeight"), rawH},
            {QStringLiteral("pixelWidthMm"), psize}, {QStringLiteral("pixelHeightMm"), psize},
            {QStringLiteral("configuredFrameRateHz"), 15.0}, {QStringLiteral("clockwiseDegrees"), 0},
            {QStringLiteral("flipX"), false}, {QStringLiteral("flipY"), false},
            {QStringLiteral("roi"), QJsonArray{roiX, roiY, detCols, detRows}},
            {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{ppRawX, ppRawY}},
            {QStringLiteral("principalPointOutputPx"), QJsonArray{ppRawX - roiX, ppRawY - roiY}},
            {QStringLiteral("corResidualPx"), corRes}, {QStringLiteral("detectorTiltDeg"), 0.0}};
        QJsonObject txObj{
            {QStringLiteral("txCenterMm"), 0.0}, {QStringLiteral("txActualMm"), 0.0},
            {QStringLiteral("txMechanicalOffsetMm"), 0.0}, {QStringLiteral("txSignToDetectorU"), 1},
            {QStringLiteral("txSignAppliedInOutputCoords"), true},
            {QStringLiteral("txPoseSource"), QStringLiteral("Measured")}, {QStringLiteral("txPoseTrusted"), true}};
        QJsonObject sess{
            {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1")}, {QStringLiteral("schemaVersion"), 1},
            {QStringLiteral("runId"), runId}, {QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT")},
            {QStringLiteral("stationCalibrated"), true},
            {QStringLiteral("geometry"), QJsonObject{
                {QStringLiteral("geomCalibVersion"), QStringLiteral("test-geom-v1")},
                {QStringLiteral("sodMm"), sod}, {QStringLiteral("sddMm"), sdd},
                {QStringLiteral("tx"), txObj}, {QStringLiteral("detector"), detObj}}},
            {QStringLiteral("intensity"), QJsonObject{
                {QStringLiteral("domain"), QStringLiteral("LineIntegral")}, {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                {QStringLiteral("storageContainer"), QStringLiteral("raw")}, {QStringLiteral("endianness"), QStringLiteral("Little")},
                {QStringLiteral("headerBytes"), 0}, {QStringLiteral("validBits"), 32},
                {QStringLiteral("appliedCorrections"), QJsonObject{
                    {QStringLiteral("offsetApplied"), true}, {QStringLiteral("gainApplied"), true},
                    {QStringLiteral("defectMapApplied"), true}}}}},
            {QStringLiteral("plannedTrajectory"), QJsonObject{
                {QStringLiteral("plannedProjectionCount"), totalFrames}, {QStringLiteral("projsPerTurn"), projsPerTurn},
                {QStringLiteral("plannedStartAngleDeg"), 0.0}, {QStringLiteral("plannedAngularSpanDeg"), 720.0},
                {QStringLiteral("rotationDir"), QStringLiteral("CW")}, {QStringLiteral("angleZeroRef"), QStringLiteral("TR_Home_0deg")},
                {QStringLiteral("helical"), QJsonObject{
                    {QStringLiteral("enabled"), true}, {QStringLiteral("plannedPitchMmPerTurn"), pitch},
                    {QStringLiteral("plannedTurns"), 2.0}, {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                    {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
                    {QStringLiteral("szOriginMm"), szOrigin}, {QStringLiteral("dzOriginMm"), dzOrigin},
                    {QStringLiteral("szToObjectZSign"), 1}}}}},
            {QStringLiteral("validationPolicy"), QJsonObject{
                {QStringLiteral("txDriftToleranceMm"), 0.0}, {QStringLiteral("szDzSyncToleranceMm"), 0.05},
                {QStringLiteral("angleDeviationToleranceDeg"), 0.0}}}};
        const QByteArray sessBytes = QJsonDocument(sess).toJson(QJsonDocument::Indented);
        const QString sessSha = QString::fromLatin1(QCryptographicHash::hash(sessBytes, QCryptographicHash::Sha256).toHex());
        {
            QFile sf(QDir(dirPath).filePath(QStringLiteral("scan_session.json")));
            ASSERT_TRUE(sf.open(QIODevice::WriteOnly));
            ASSERT_EQ(sf.write(sessBytes), sessBytes.size());
        }
        QFile jf(QDir(dirPath).filePath(QStringLiteral("projections.committed.jsonl")));
        ASSERT_TRUE(jf.open(QIODevice::WriteOnly));
        std::vector<ct::recon::CommittedProjectionRecord> committed;
        std::vector<float> frame(static_cast<std::size_t>(detRows) * detCols, 0.0f);
        for (int k = 0; k < committedCount; ++k) {
            const double angDeg = 360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn);
            const double angRad = angDeg * kPi / 180.0;
            const double sz = szOrigin + dzStep * static_cast<double>(k);
            const double dz = dzOrigin + dzStep * static_cast<double>(k);
            const double zSrc = sz - szOrigin;
            const double ca = std::cos(angRad), sa = std::sin(angRad);
            const double sx = sod * ca, sy = sod * sa;
            for (int r = 0; r < detRows; ++r) {
                const double dv = (static_cast<double>(r) - vDirect) * psize;
                for (int c = 0; c < detCols; ++c) {
                    const double du = (static_cast<double>(c) - uDirect) * psize;
                    const double px = (sod - sdd) * ca - du * sa, py = (sod - sdd) * sa + du * ca, pz = zSrc + dv;
                    double rx = px - sx, ry = py - sy, rz = pz - zSrc;
                    const double rn = std::sqrt(rx * rx + ry * ry + rz * rz);
                    rx /= rn; ry /= rn; rz /= rn;
                    double li = 0.0;
                    for (const auto &sp : spheres) li += sp.mu * raySphereChord(sx, sy, zSrc, rx, ry, rz, sp);
                    if (c == 22) li += 0.08;
                    if (c == 29) li -= 0.06;
                    frame[static_cast<std::size_t>(r) * detCols + static_cast<std::size_t>(c)] = static_cast<float>(li);
                }
            }
            const QString rel = QStringLiteral("Projections/Proj_%1.raw").arg(k + 1, 6, 10, QLatin1Char('0'));
            const QByteArray rawBytes(reinterpret_cast<const char *>(frame.data()),
                                      static_cast<int>(frame.size() * sizeof(float)));
            QFile pf(QDir(dirPath).filePath(rel));
            ASSERT_TRUE(pf.open(QIODevice::WriteOnly));
            ASSERT_EQ(pf.write(rawBytes), rawBytes.size());
            const QString sha = QString::fromLatin1(QCryptographicHash::hash(rawBytes, QCryptographicHash::Sha256).toHex());
            ct::recon::CommittedProjectionRecord r;
            r.schemaVersion = 1; r.runId = runId; r.projectionIndex = k + 1;
            r.sourceFrameFirst = k + 1; r.sourceFrameLast = k + 1; r.averagedFrames = 1;
            r.aggregationVersion = QStringLiteral("single-f32-v1");
            r.relativePath = rel; r.pixelFormat = QStringLiteral("Float32"); r.storageContainer = QStringLiteral("raw");
            r.width = detCols; r.height = detRows; r.byteLength = rawBytes.size(); r.sha256 = sha;
            r.appliedCorrections = {true, true, true};
            r.cumulativeAngleDeg = angDeg; r.szMm = sz; r.dzMm = dz; r.txMm = 0.0;
            r.poseSource = ct::recon::PoseSource::Measured; r.poseTrusted = true;
            committed.push_back(r);
            QJsonObject rec{
                {QStringLiteral("schemaVersion"), 1}, {QStringLiteral("runId"), runId},
                {QStringLiteral("projectionIndex"), k + 1}, {QStringLiteral("sourceFrameRange"), QJsonArray{k + 1, k + 1}},
                {QStringLiteral("averagedFrames"), 1}, {QStringLiteral("aggregationVersion"), QStringLiteral("single-f32-v1")},
                {QStringLiteral("relativePath"), rel}, {QStringLiteral("pixelFormat"), QStringLiteral("Float32")},
                {QStringLiteral("storageContainer"), QStringLiteral("raw")}, {QStringLiteral("width"), detCols},
                {QStringLiteral("height"), detRows}, {QStringLiteral("byteLength"), rawBytes.size()},
                {QStringLiteral("sha256"), sha}, {QStringLiteral("appliedCorrections"), QJsonObject{
                    {QStringLiteral("offsetApplied"), true}, {QStringLiteral("gainApplied"), true},
                    {QStringLiteral("defectMapApplied"), true}}},
                {QStringLiteral("cumulativeAngleDeg"), angDeg}, {QStringLiteral("szMm"), sz},
                {QStringLiteral("dzMm"), dz}, {QStringLiteral("txMm"), 0.0},
                {QStringLiteral("poseSource"), QStringLiteral("Measured")}, {QStringLiteral("poseTrusted"), true}};
            jf.write(QJsonDocument(rec).toJson(QJsonDocument::Compact) + "\n");
        }
        if (committedCount >= totalFrames) {
            QJsonObject fin{
                {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session-final/v1")},
                {QStringLiteral("schemaVersion"), 1}, {QStringLiteral("runId"), runId},
                {QStringLiteral("status"), QStringLiteral("Completed")}, {QStringLiteral("scanSessionSha256"), sessSha},
                {QStringLiteral("committedLogSha256"), ct::recon::computeCanonicalCommittedIndexSha256(committed)},
                {QStringLiteral("plannedProjectionCount"), totalFrames}, {QStringLiteral("committedUniqueCount"), totalFrames},
                {QStringLiteral("missingIndices"), QJsonArray{}}, {QStringLiteral("untrustedPoseCount"), 0},
                {QStringLiteral("publishable"), true}, {QStringLiteral("abortReason"), QString()}};
            QFile ff(QDir(dirPath).filePath(QStringLiteral("session_final.json")));
            ASSERT_TRUE(ff.open(QIODevice::WriteOnly));
            ff.write(QJsonDocument(fin).toJson(QJsonDocument::Indented));
        }
    };

    const QString fullDir = tmp.filePath(QStringLiteral("studio_art_full"));
    const QString partialDir = tmp.filePath(QStringLiteral("studio_art_partial"));
    buildV1Dir(fullDir, QStringLiteral("studio-art-72"), totalFrames);
    buildV1Dir(partialDir, QStringLiteral("studio-art-52"), 52);

    auto waitStudio = [](ct::detail::HelicalReconStudioDialog *dlg) {
        QElapsedTimer et; et.start();
        while (dlg->isStudioBusy() && et.elapsed() < 30000) {
            QApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(10);
        }
        QApplication::processEvents(QEventLoop::AllEvents, 20);
        ASSERT_FALSE(dlg->isStudioBusy());
    };
    auto readExportedF32 = [](const QString &outDir, int sliceIdx, std::vector<float> *out) {
        ct::io::LoadedCtImage img; QString err;
        ASSERT_TRUE(ct::io::loadCtImageFile(
            ct::recon::sessionSliceTiffPath(outDir, QStringLiteral("slice_"), sliceIdx),
            &img, &err, -1, ct::io::ImageDecodeOptions::forBatch())) << err.toStdString();
        ASSERT_TRUE(img.native && img.native->type == ct::io::RawPixelType::Float32);
        const int w = img.native->width, h = img.native->height;
        out->resize(static_cast<std::size_t>(w) * h);
        const auto *base = static_cast<const std::uint8_t *>(img.native->nativeDataPtr());
        const std::size_t stride = img.native->nativeRowStrideBytes();
        for (int r = 0; r < h; ++r) {
            std::memcpy(out->data() + static_cast<std::size_t>(r) * w, base + static_cast<std::size_t>(r) * stride,
                        static_cast<std::size_t>(w) * sizeof(float));
        }
    };
    auto maxAbsDiffVec = [](const std::vector<float> &a, const std::vector<float> &b) -> float {
        float m = 0.0f;
        for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) m = std::max(m, std::abs(a[i] - b[i]));
        return m;
    };

    const ct::recon::ReconRoiBox ffRoi{-8.0, 8.0, -8.0, 8.0, 8.0, 14.0};
    ct::helical::clearProjectionMemoryCache();
    ct::recon::clearSessionV1PreviewCache();

    ct::detail::HelicalReconStudioDialog dlg(nullptr);
    dlg.resize(1300, 820);
    dlg.show();
    pumpEvents(40);

    dlg.loadDirectory(fullDir);
    waitStudio(&dlg);
    ASSERT_TRUE(dlg.isDatasetLoadedInUi());
    dlg.setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
    dlg.setRoiBoxInUi(ffRoi);
    dlg.setPreviewZInUi(10.75);
    dlg.setExportBitDepthInUi(ct::recon::OutputBitDepth::Float32);
    dlg.setAutoWindowInUi(false);

    auto runStudioPreviewAndExport = [&](const QString &tag, std::vector<float> *prevOut, std::vector<float> *expOut) {
        dlg.triggerPreviewSliceInUi();
        waitStudio(&dlg);
        ASSERT_TRUE(dlg.hasSliceCanvasImageInUi());
        *prevOut = dlg.lastPreviewSlicePixelsInUi();
        ASSERT_EQ(prevOut->size(), 1024u);
        const QString outDir = tmp.filePath(QStringLiteral("stu_out_%1").arg(tag));
        ASSERT_TRUE(QDir().mkpath(outDir));
        dlg.startStudioExportToDir(outDir);
        waitStudio(&dlg);
        readExportedF32(outDir, 5, expOut);
        EXPECT_LT(maxAbsDiffVec(*prevOut, *expOut), 1e-4f) << "Studio preview vs export mismatch for " << tag.toStdString();
    };

    // 1. BHC Off + RAR Off
    dlg.setRingControlsInUi(false, ct::recon::RingRemovalMethod::ProjectionStripeMedian, 0.8, 5);
    dlg.setBhcEnabledInUi(false);
    std::vector<float> prevOff, expOff;
    runStudioPreviewAndExport(QStringLiteral("off"), &prevOff, &expOff);

    // 2. BHC On + SingleMaterialPoly + SteelCopper (80%)
    dlg.setBhcEnabledInUi(true);
    dlg.setBhcMethodInUi(ct::recon::BeamHardeningMethod::SingleMaterialPoly);
    dlg.setBhcPresetInUi(ct::recon::BhcMaterialPreset::SteelCopper);
    {
        const auto g80 = dlg.readGeometryFromUi();
        EXPECT_DOUBLE_EQ(g80.artifacts.bhc.strengthPct, 80.0);
        EXPECT_EQ(g80.artifacts.bhc.preset, ct::recon::BhcMaterialPreset::SteelCopper);
    }
    std::vector<float> prev80, exp80;
    runStudioPreviewAndExport(QStringLiteral("bhc80"), &prev80, &exp80);
    EXPECT_GT(maxAbsDiffVec(prev80, prevOff), 5e-4f);

    // 3. Retain SteelCopper preset and manually set strength to 0% -> preview & export MUST equal BHC Off!
    dlg.setBhcStrengthInUi(0.0);
    {
        const auto g0 = dlg.readGeometryFromUi();
        EXPECT_DOUBLE_EQ(g0.artifacts.bhc.strengthPct, 0.0);
        EXPECT_DOUBLE_EQ(g0.artifacts.bhc.polyCoeffs[0], 1.0);
        EXPECT_DOUBLE_EQ(g0.artifacts.bhc.polyCoeffs[1], 0.0);
        EXPECT_DOUBLE_EQ(g0.artifacts.bhc.polyCoeffs[2], 0.0);
    }
    std::vector<float> prev0, exp0;
    runStudioPreviewAndExport(QStringLiteral("bhc0"), &prev0, &exp0);
    EXPECT_EQ(prev0, prevOff) << "0% BHC preview must equal BHC Off pixel-for-pixel";
    EXPECT_EQ(exp0, expOff) << "0% BHC export must equal BHC Off pixel-for-pixel";

    // 4. Reload same directory & save/reload batch row -> 0% BHC stays 0% (never reverts to 80%)!
    dlg.loadDirectory(fullDir);
    waitStudio(&dlg);
    dlg.setRoiBoxInUi(ffRoi);
    dlg.setPreviewZInUi(10.75);
    {
        const auto gReload = dlg.readGeometryFromUi();
        EXPECT_TRUE(gReload.artifacts.bhc.enabled);
        EXPECT_DOUBLE_EQ(gReload.artifacts.bhc.strengthPct, 0.0);
    }
    std::vector<float> prev0Reload, exp0Reload;
    runStudioPreviewAndExport(QStringLiteral("bhc0_reload"), &prev0Reload, &exp0Reload);
    EXPECT_EQ(prev0Reload, prevOff);

    ct::recon::BatchQueueItem row;
    row.inputDir = fullDir; row.displayName = QStringLiteral("bhc0_row");
    row.autoRoi = false; row.manualRoi = ffRoi;
    dlg.setBatchQueueItems({row}, 0);
    dlg.saveConfigToBatchRow();
    dlg.setBhcStrengthInUi(80.0); // mutate UI before reloading saved 0% row
    dlg.loadBatchRowForEditingInUi(0);
    waitStudio(&dlg);
    dlg.setPreviewZInUi(10.75);
    EXPECT_DOUBLE_EQ(dlg.readGeometryFromUi().artifacts.bhc.strengthPct, 0.0);
    dlg.triggerPreviewSliceInUi();
    waitStudio(&dlg);
    EXPECT_EQ(dlg.lastPreviewSlicePixelsInUi(), prevOff);

    // 5. Custom polynomial coefficients preserved across preview & export
    dlg.setBhcPolyCoeffsInUi(1.0, 0.14, 0.015);
    EXPECT_EQ(dlg.readGeometryFromUi().artifacts.bhc.preset, ct::recon::BhcMaterialPreset::Custom);
    std::vector<float> prevCust, expCust;
    runStudioPreviewAndExport(QStringLiteral("bhc_custom"), &prevCust, &expCust);
    EXPECT_GT(maxAbsDiffVec(prevCust, prevOff), 5e-4f);
    EXPECT_GT(maxAbsDiffVec(prevCust, prev80), 5e-4f);

    // 6. P2: RAR Projection Stripe Median ON on complete 72/72 archive (BHC Off)
    dlg.setBhcEnabledInUi(false);
    dlg.setRingControlsInUi(true, ct::recon::RingRemovalMethod::ProjectionStripeMedian, 0.8, 5);
    std::vector<float> prevRar, expRar;
    runStudioPreviewAndExport(QStringLiteral("rar_on"), &prevRar, &expRar);
    EXPECT_GT(maxAbsDiffVec(prevRar, prevOff), 5e-4f) << "Studio RAR ON preview must match official RAR ON and differ from OFF";
    EXPECT_FALSE(dlg.sliceInfoTextInUi().contains(QStringLiteral("52/72")));

    // 7. P2: Partial 52/72 archive with RAR ON -> explicit deferred-artifact status badge & notice!
    dlg.loadDirectory(partialDir);
    waitStudio(&dlg);
    ASSERT_TRUE(dlg.isDatasetLoadedInUi());
    dlg.setCenterPolicyInUi(ct::recon::ReconCenterPolicy::AcquisitionGeometryDirect);
    dlg.setRoiBoxInUi(ffRoi);
    dlg.setPreviewZInUi(10.75);
    dlg.setBhcEnabledInUi(false);
    dlg.setRingControlsInUi(true, ct::recon::RingRemovalMethod::ProjectionStripeMedian, 0.8, 5);
    dlg.triggerPreviewSliceInUi();
    waitStudio(&dlg);
    ASSERT_TRUE(dlg.hasSliceCanvasImageInUi());
    const QString badge = dlg.statusBadgeTextInUi();
    const QString infoTxt = dlg.sliceInfoTextInUi();
    EXPECT_TRUE(badge.contains(QStringLiteral("Deferred")) || badge.contains(QStringLiteral("延后")))
        << "Partial-scan deferred RAR must update status badge, got: " << badge.toStdString();
    EXPECT_TRUE(infoTxt.contains(QStringLiteral("Projection Stripe Median RAR (52/72 frames)")))
        << "Partial-scan deferred RAR must list deferred item, got: " << infoTxt.toStdString();

    dlg.close();
    pumpEvents(30);
}

int main(int argc, char **argv) {
    QGuiApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    workbench::WorkbenchShell::prepareHighDpi();
    ct::ui::ViewportRenderSettings::configureApplicationOpenGL(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("CTStudioVisualTest"));
    QApplication::setApplicationName(QStringLiteral("CTStudioVisualTest"));
    ct::i18n::installTranslators(app, QStringLiteral("zh_CN"));
    ads::CDockManager::setConfigFlag(ads::CDockManager::DisableStylesheet, true);
    ct::AppSettings::instance().setFontScale(100);
    ct::AppSettings::instance().setInterfaceDensity(1);
    ct::AppSettings::instance().setHighContrast(false);
    ct::ui::ThemeManager::instance().apply(app);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
