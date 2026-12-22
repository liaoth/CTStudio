#include "ui/dialogs/SettingsDialogInternal.h"
#include "DetectorImagePage.h"

#include "AppSettings.h"
#include "Logging.h"
#include "acquisition/AcquisitionRuntime.h"
#include "acquisition/CaptureOutput.h"
#include "acquisition/ImageSaveService.h"
#include "diagnostics/CrashHandler.h"
#include "diagnostics/StandardDiagnosticProviders.h"
#include "plugins/PluginManager.h"
#include "i18n/TranslatorLoader.h"
#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"

#include <workbench/CommandRegistry.h>

#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QCoreApplication>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMap>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace ct {

using settings_detail::normalizeDirectoryPath;
using settings_detail::updateDirectoryFieldValidity;

SettingsDialog::SettingsDialog(QWidget *parent, acq::AcquisitionRuntime *runtime,
                               workbench::CommandRegistry *commands)
    : QDialog(parent), runtime_(runtime), commands_(commands) {
    auto &settings = AppSettings::instance();
    originalThemeMode_ = static_cast<int>(settings.themeMode());
    originalFontScale_ = settings.fontScale();
    originalDensity_ = settings.interfaceDensity();
    originalContrast_ = settings.highContrast();
    setWindowTitle(QCoreApplication::translate("CtStudio", "CTStudio Settings"));
    setMinimumSize(760, 500);
    buildUi();
    loadFromSettings();
    loadAcquisitionDefaults();
    const QRect available = screen() ? screen()->availableGeometry()
                                     : QGuiApplication::primaryScreen()->availableGeometry();
    resize(qMin(1000, available.width() - 40), qMin(720, available.height() - 40));
}

QVBoxLayout *SettingsDialog::addSettingsPage(const QString &name, const QString &subtitle,
                                             const QString &iconName) {
    auto *item = new QListWidgetItem(IconManager::instance().icon(iconName, 18), name);
    nav_->addItem(item);

    auto *scroll = new QScrollArea(stack_);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *page = new QWidget(scroll);
    auto *layout = new QVBoxLayout(page);
    ui::bindStandardLayout(layout);

    auto *header = new QWidget(page);
    auto *hLayout = new QVBoxLayout(header);
    hLayout->setContentsMargins(0, 0, 0, 4);
    hLayout->setSpacing(3);
    auto *titleLabel = new QLabel(name, header);
    titleLabel->setObjectName(QStringLiteral("SettingsPageTitle"));
    auto *subLabel = new QLabel(subtitle, header);
    subLabel->setObjectName(QStringLiteral("SettingsPageSubtitle"));
    hLayout->addWidget(titleLabel);
    subLabel->setWordWrap(true);
    hLayout->addWidget(subLabel);
    layout->addWidget(header);

    scroll->setWidget(page);
    stack_->addWidget(scroll);
    return layout;
}

void SettingsDialog::buildUi() {
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *body = new QWidget(this);
    auto *bodyLayout = new QHBoxLayout(body);
    bodyLayout->setContentsMargins(0, 0, 0, 0);
    bodyLayout->setSpacing(0);

    auto *sidebar = new QWidget(body);
    sidebar->setObjectName(QStringLiteral("SettingsSidebar"));
    auto *sideLayout = new QVBoxLayout(sidebar);
    sideLayout->setContentsMargins(0, 18, 0, 12);
    sideLayout->setSpacing(10);

    auto *brandBox = new QWidget(sidebar);
    auto *brandLayout = new QVBoxLayout(brandBox);
    brandLayout->setContentsMargins(18, 0, 14, 6);
    brandLayout->setSpacing(2);
    auto *brandTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "Application Settings"), brandBox);
    brandTitle->setObjectName(QStringLiteral("SettingsBrandTitle"));
    auto *brandSub = new QLabel(
        QCoreApplication::translate("CtStudio", "CTStudio Workstation Configuration"), brandBox);
    brandSub->setWordWrap(true);
    brandSub->setObjectName(QStringLiteral("SettingsBrandSubtitle"));
    brandLayout->addWidget(brandTitle);
    brandLayout->addWidget(brandSub);
    sideLayout->addWidget(brandBox);

    auto *search = new QLineEdit(sidebar);
    search->setObjectName(QStringLiteral("SettingsSearch"));
    search->setPlaceholderText(QCoreApplication::translate("CtStudio", "Search settings"));
    search->setClearButtonEnabled(true);
    brandLayout->addWidget(search);
    nav_ = new QListWidget(sidebar);
    nav_->setObjectName(QStringLiteral("SettingsNav"));
    nav_->setIconSize(QSize(18, 18));
    nav_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sideLayout->addWidget(nav_, 1);
    bodyLayout->addWidget(sidebar);

    stack_ = new QStackedWidget(body);
    stack_->setObjectName(QStringLiteral("SettingsStack"));
    bodyLayout->addWidget(stack_, 1);
    root->addWidget(body, 1);

    connect(nav_, &QListWidget::currentRowChanged, stack_, &QStackedWidget::setCurrentIndex);
    connect(nav_, &QListWidget::currentRowChanged, this, [this](int row) {
        sectionAnchor_ = nullptr;
        if (row != shortcutsPageIndex_ && !shortcutCategory_.isEmpty()) {
            shortcutCategory_.clear();
            populateShortcutsTable(shortcutSearchEdit_->text());
        }
    });

    // Build all 15 pages in stable sidebar order
    buildAppearancePage();           // 0
    buildWorkspacePage();            // 1
    buildFilesAndImagesPage();       // 2
    buildImageProcessingPage();      // 3
    buildMetrologyAndCrosshairPage();// 4
    buildShortcutsPage();            // 5
    buildNotificationsPage();        // 6
    buildDiagnosticsAndAboutPage();  // 7
    buildRbacPage();                 // 8
    buildPluginsPage();              // 9
    buildAcquisitionPages();         // 10..13
    buildAlgorithmDefaultsPage();    // 14

    // Prevent page-level buttons from stealing QDialog's default accent button state.
    for (auto *btn : stack_->findChildren<QPushButton *>()) {
        btn->setAutoDefault(false);
    }

    const auto updateSidebar = [sidebar, nav = nav_]() {
        int maxTextWidth = 0;
        const QFontMetrics fm = nav ? nav->fontMetrics() : sidebar->fontMetrics();
        if (nav) {
            for (int i = 0; i < nav->count(); ++i) {
                if (const auto *item = nav->item(i)) {
                    maxTextWidth = qMax(maxTextWidth, fm.horizontalAdvance(item->text()));
                }
            }
        }
        sidebar->setFixedWidth(qMax(208, maxTextWidth + 84));
    };
    updateSidebar();
    connect(&theme::Events::instance(), &theme::Events::changed, sidebar, updateSidebar);

    QMap<QString, QPointer<QWidget>> entries;
    for (int i = 0; i < stack_->count(); ++i) {
        const auto name = nav_->item(i)->text();
        entries.insert(name, stack_->widget(i));
        for (auto *label : stack_->widget(i)->findChildren<QLabel *>()) {
            const auto title = label->text().trimmed();
            if (!title.isEmpty() && title.size() <= 50 && !title.contains(QLatin1Char('<')))
                entries.insert(name + QStringLiteral(" / ") + title, label);
        }
    }
    QMap<QString, int> filterNames;
    for (int i = 0; i < algorithms_->count(); ++i)
        filterNames.insert(
            nav_->item(nav_->count() - 1)->text() + QStringLiteral(" / ") +
                algorithms_->itemText(i),
            i);
    auto *matches = new QCompleter(entries.keys() + filterNames.keys(), search);
    matches->setFilterMode(Qt::MatchContains);
    matches->setCaseSensitivity(Qt::CaseInsensitive);
    search->setCompleter(matches);
    connect(matches, qOverload<const QString &>(&QCompleter::activated), this,
            [this, entries, filterNames](const QString &text) {
                if (filterNames.contains(text)) {
                    algorithms_->setCurrentIndex(filterNames.value(text));
                    reveal(algorithms_);
                } else {
                    reveal(entries.value(text));
                }
            });
    nav_->setCurrentRow(0);

    // Footer action bar
    auto *footer = new QWidget(this);
    footer->setObjectName(QStringLiteral("SettingsFooter"));
    auto *footerLayout = new QHBoxLayout(footer);
    footerLayout->setContentsMargins(20, 12, 20, 12);
    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel |
            QDialogButtonBox::RestoreDefaults | QDialogButtonBox::Apply,
        footer);
    auto *apply = buttons->button(QDialogButtonBox::Apply);
    apply->setText(QCoreApplication::translate("CtStudio", "Apply"));
    connect(apply, &QPushButton::clicked, this, [this] { saveToSettings(); });
    if (auto *ok = buttons->button(QDialogButtonBox::Ok)) {
        ok->setText(QCoreApplication::translate("CtStudio", "Save Settings"));
        ok->setProperty("variant", QStringLiteral("primary"));
        ok->setDefault(true);
    }
    if (auto *cancel = buttons->button(QDialogButtonBox::Cancel)) {
        cancel->setText(QCoreApplication::translate("CtStudio", "Cancel"));
        cancel->setProperty("variant", QStringLiteral("secondary"));
    }
    if (auto *restore = buttons->button(QDialogButtonBox::RestoreDefaults)) {
        restore->setText(QCoreApplication::translate("CtStudio", "Reset this section"));
        restore->setProperty("variant", QStringLiteral("secondary"));
    }
    connect(nav_, &QListWidget::currentRowChanged, buttons, [this, buttons](int row) {
        buttons->button(QDialogButtonBox::RestoreDefaults)
            ->setEnabled(row < rbacPageIndex_ || row > pluginsPageIndex_);
    });
    footerLayout->addWidget(buttons);
    root->addWidget(footer);

    connect(buttons, &QDialogButtonBox::accepted, this, [this] {
        if (saveToSettings()) accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked,
            this, &SettingsDialog::resetToDialogDefaults);
}

void SettingsDialog::applyPreview() {
    appearanceDirty_ = true;
    auto &settings = AppSettings::instance();
    settings.setFontScale(fontScaleCombo_->currentData().toInt());
    settings.setInterfaceDensity(densityCombo_->currentData().toInt());
    settings.setHighContrast(contrastCheck_->isChecked());
    const int mode = themeCombo_->currentIndex() >= 0
                         ? themeCombo_->currentData().toInt()
                         : static_cast<int>(settings.themeMode());
    theme::applyAppearance(mode);
}

void SettingsDialog::loadFromSettings() {
    auto &s = AppSettings::instance();
    const auto appearance = s.appearanceSettings();
    const auto workspace = s.workspaceSettings();
    const auto files = s.fileAndImageSettings();
    const auto proc = s.processingSettings();
    const auto metrology = s.metrologySettings();

    const QSignalBlocker blockTheme(themeCombo_);
    const QSignalBlocker blockFont(fontScaleCombo_);
    const QSignalBlocker blockDensity(densityCombo_);
    const QSignalBlocker blockContrast(contrastCheck_);

    restoreLayoutCheck_->setChecked(workspace.restoreLayoutOnStartup);
    autoSaveLayoutCheck_->setChecked(workspace.autoSaveLayoutOnClose);
    maximizeCheck_->setChecked(workspace.maximizeOnStartup);
    closeActionCombo_->setCurrentIndex(
        closeActionCombo_->findData(static_cast<int>(workspace.closeAction)));
    trayNoticeCheck_->setChecked(workspace.trayMinimizeNotice);
    trayNoticeCheck_->setEnabled(workspace.closeAction == AppSettings::CloseAction::Tray);
    confirmMultipleCheck_->setChecked(workspace.confirmCloseMultipleImages);
    confirmExitCheck_->setChecked(workspace.confirmExit);

    calibrationDirectory_->setText(files.calibrationDirectory);
    averageMode_->setCurrentIndex(files.frameAverageMode);
    rawWidth_->setValue(files.lastRawWidth);
    rawHeight_->setValue(files.lastRawHeight);
    rawHeader_->setValue(files.lastRawHeaderBytes);
    rawType_->setCurrentIndex(files.lastRawPixelType);
    rawEndian_->setChecked(files.lastRawBigEndian);
    fitNewImageCheck_->setChecked(files.fitNewImageWindow);

    themeCombo_->setCurrentIndex(themeCombo_->findData(static_cast<int>(appearance.themeMode)));
    fontScaleCombo_->setCurrentIndex(fontScaleCombo_->findData(appearance.fontScale));
    densityCombo_->setCurrentIndex(densityCombo_->findData(appearance.interfaceDensity));
    if (languageCombo_) {
        const QSignalBlocker blockLang(languageCombo_);
        languageCombo_->setCurrentIndex(qMax(0, languageCombo_->findData(appearance.language)));
        if (languageRestartHint_) {
            languageRestartHint_->setVisible(appearance.language != i18n::activeLocale());
        }
    }
    contrastCheck_->setChecked(appearance.highContrast);
    if (reducedMotionCheck_) reducedMotionCheck_->setChecked(appearance.reducedMotion);

    imageDirectoryEdit_->setText(files.lastImageDirectory);
    exportDirectoryEdit_->setText(files.exportDirectory);
    initialImageDir_ = normalizeDirectoryPath(files.lastImageDirectory);
    initialExportDir_ = normalizeDirectoryPath(files.exportDirectory);
    initialCalibrationDir_ = normalizeDirectoryPath(files.calibrationDirectory);
    updateDirectoryFieldValidity(imageDirectoryEdit_);
    updateDirectoryFieldValidity(exportDirectoryEdit_);
    updateDirectoryFieldValidity(calibrationDirectory_);

    const auto capture = s.captureOptions();
    captureCache_->setValue(capture.cacheGiB);
    captureDirectory_->setText(capture.root);
    captureDr_->setCurrentIndex(captureDr_->findData(capture.dr));
    captureCt_->setCurrentIndex(captureCt_->findData(capture.ct));
    exportFormatCombo_->setCurrentIndex(qMax(0, exportFormatCombo_->findData(files.exportFormat)));
    exportContentCombo_->setCurrentIndex(exportContentCombo_->findData(files.exportContent));
    pixelProbeCheck_->setChecked(files.showPixelProbe);

    // Processing page
    procApplyRawCheck_->setChecked(proc.defaultApplyOnRaw);
    procAutoWlLowSpin_->setValue(proc.autoWlLowPercent);
    procAutoWlHighSpin_->setValue(proc.autoWlHighPercent);
    procDefaultGammaSpin_->setValue(proc.defaultGamma);
    procHistBinsCombo_->setCurrentIndex(qMax(0, procHistBinsCombo_->findData(proc.histogramBins)));
    procLivePreviewCheck_->setChecked(proc.filterLivePreview);
    setColorButtonHex(procDefectColorBtn_, proc.defectOverlayColor);
    procDefectOpacitySpin_->setValue(proc.defectOverlayOpacity);
    procFftLogCheck_->setChecked(proc.fftLogScaleDefault);
    procAlignModeCombo_->setCurrentIndex(
        qMax(0, procAlignModeCombo_->findData(proc.multiImageAlignMode)));

    // Metrology & Crosshair page
    setColorButtonHex(metColorBtn_, metrology.measurementColor);
    setColorButtonHex(metSelColorBtn_, metrology.measurementSelectedColor);
    setColorButtonHex(metTextColorBtn_, metrology.measurementTextColor);
    setColorButtonHex(metBgColorBtn_, metrology.measurementLabelBgColor);
    metLineWidthSpin_->setValue(metrology.measurementLineWidth);
    metFontSizeSpin_->setValue(metrology.measurementFontSize);
    metOpacitySpin_->setValue(metrology.measurementOpacity);
    metBgOpacitySpin_->setValue(metrology.measurementLabelBgOpacity);
    metHandleSizeSpin_->setValue(metrology.measurementHandleSize);
    metUnitCombo_->setCurrentIndex(qMax(0, metUnitCombo_->findData(metrology.measurementUnit)));
    metDecimalsSpin_->setValue(metrology.measurementDecimals);
    metShowStatsCheck_->setChecked(metrology.measurementShowStats);
    metSpacingSpin_->setValue(metrology.defaultPixelSpacingMm);
    metEdgeEnabledCheck_->setChecked(metrology.edgeDetectEnabled);
    metEdgeModeCombo_->setCurrentIndex(
        qMax(0, metEdgeModeCombo_->findData(metrology.edgeDetectMode)));
    metEdgeBandSpin_->setValue(metrology.edgeDetectBandWidth);
    metEdgeSigmaSpin_->setValue(metrology.edgeDetectSmoothSigma);
    metEdgeThreshSpin_->setValue(metrology.edgeDetectThresholdRatio);
    metEdgePolarityCombo_->setCurrentIndex(
        qMax(0, metEdgePolarityCombo_->findData(metrology.edgeDetectPolarity)));

    chDefaultOnCheck_->setChecked(metrology.crosshairEnabledByDefault);
    setColorButtonHex(chColorBtn_, metrology.crosshairColor);
    chLineWidthSpin_->setValue(metrology.crosshairLineWidth);
    chLineStyleCombo_->setCurrentIndex(
        qMax(0, chLineStyleCombo_->findData(metrology.crosshairLineStyle)));
    chOpacitySpin_->setValue(metrology.crosshairOpacity);
    chCenterGapSpin_->setValue(metrology.crosshairCenterGap);
    chShowCoordsCheck_->setChecked(metrology.crosshairShowCoords);

    // Shortcuts page
    pendingShortcuts_.clear();
    if (commands_) {
        for (const auto &cmd : commands_->commands()) {
            if (cmd.action) pendingShortcuts_.insert(cmd.id, cmd.action->shortcut());
        }
    }
    populateShortcutsTable();

    notificationsCheck_->setChecked(workspace.notificationsEnabled);
    soundCheck_->setChecked(workspace.notificationSound);
    logLevelCombo_->setCurrentIndex(logLevelCombo_->findData(workspace.minimumLogLevel));
    retentionCombo_->setCurrentIndex(retentionCombo_->findData(workspace.logRetentionDays));
    const auto path = logging::logFilePath();
    logFileLabel_->setText(
        path.empty() ? ct::i18n::tr("Not initialized")
                     : QString::fromStdWString(path.filename().wstring()));
    if (!path.empty()) logFileLabel_->setToolTip(QString::fromStdWString(path.wstring()));
    aboutLabel_->setText(
        ct::i18n::tr("CTStudio %1 · Qt %2\nFluent Icons / SARibbon: MIT · QWindowKit: Apache-2.0 · Qt ADS: LGPL-2.1\nSettings file: %3")
            .arg(QCoreApplication::applicationVersion(), QString::fromLatin1(qVersion()),
                 s.filePath()));
    refreshRbacPage();
}

void SettingsDialog::reveal(QWidget *control) {
    if (!control || !stack_) return;
    for (int i = 0; i < stack_->count(); ++i) {
        auto *scroll = qobject_cast<QScrollArea *>(stack_->widget(i));
        if (!scroll || (scroll != control && !scroll->isAncestorOf(control))) continue;
        nav_->setCurrentRow(i);
        sectionAnchor_ = control;
        setProperty("settingsAnchor", QVariant::fromValue(control));
        QTimer::singleShot(0, control, [scroll, control] {
            if (control == scroll) scroll->verticalScrollBar()->setValue(0);
            else scroll->ensureWidgetVisible(control);
            if (control->focusPolicy() != Qt::NoFocus) control->setFocus();
        });
        return;
    }
}

void SettingsDialog::loadAcquisitionDefaults() {
    const auto defaults = AppSettings::instance().acquisitionDefaults();
    deviceRefresh_->setChecked(defaults.autoRefreshDevicePanels);
    scanFlow_->setCurrentIndex(defaults.scanFlow);
    scanSamples_->setValue(defaults.samples);
    scanAverage_->setValue(defaults.averageFrames);
    scanDiscard_->setValue(defaults.discardFrames);
    aeosMode_->setCurrentIndex(defaults.aeosMode);
    aeosSearch_->setCurrentIndex(defaults.aeosSearch);
    aeosBudget_->setValue(defaults.aeosBudgetSeconds);
    aeosProfile_->setCurrentIndex(
        qMax(0, aeosProfile_->findData(defaults.aeosProfiles.value(aeosPairKey_).toString())));
}

void SettingsDialog::saveAcquisitionDefaults() {
    auto &settings = AppSettings::instance();
    auto defaults = settings.acquisitionDefaults();
    defaults.autoRefreshDevicePanels = deviceRefresh_->isChecked();
    defaults.scanFlow = scanFlow_->currentIndex();
    defaults.samples = scanSamples_->value();
    defaults.averageFrames = scanAverage_->value();
    defaults.discardFrames = scanDiscard_->value();
    defaults.aeosMode = aeosMode_->currentIndex();
    defaults.aeosSearch = aeosSearch_->currentIndex();
    defaults.aeosBudgetSeconds = aeosBudget_->value();
    if (!aeosPairKey_.isEmpty())
        defaults.aeosProfiles.insert(aeosPairKey_, aeosProfile_->currentData().toString());
    settings.setAcquisitionDefaults(defaults);
}

void SettingsDialog::openForGroup(const QString &page, const QString &group) {
    setWindowTitle(i18n::tr("%1 settings").arg(group));
    setProperty("settingsGroup", group);
    for (auto *jump : findChildren<QPushButton *>())
        if (jump->objectName().startsWith(QStringLiteral("settingsJump."))) delete jump;
    // Keep both parameter anchors directly reachable after merging two groups.
    const auto addLink = [this](const QString &label, const QString &id) {
        auto *footer = findChild<QWidget *>(QStringLiteral("SettingsFooter"));
        auto *box = footer->findChild<QDialogButtonBox *>();
        auto *jump = box->addButton(label, QDialogButtonBox::ActionRole);
        jump->setObjectName(QStringLiteral("settingsJump.") + id);
        connect(jump, &QPushButton::clicked, this, [this, id] { openForCommand(id); });
    };
    if (group == i18n::tr("Display Adjustments"))
        addLink(i18n::tr("Histogram"), QStringLiteral("ct.display.wl_hist"));
    if (group == i18n::tr("Appearance & Interaction"))
        addLink(i18n::tr("Interaction"), QStringLiteral("ct.settings.interaction"));
    if (group == i18n::tr("Diagnostics & About"))
        addLink(i18n::tr("About"), QStringLiteral("ct.settings.about"));
    const std::pair<const char *, const char *> targets[] = {
        {"Display Adjustments", "ct.display.auto_wl"},
        {"Appearance & Interaction", "ct.settings.open"},
        {"Diagnostics & About", "ct.diag.bundle"},
        {"Open & Import", "ct.image.open_raw"},
        {"Batch Processing", "ct.batch.convert"},
        {"Save & Export", "ct.image.save"},
        {"Sample Images", "ct.image.demo"},
        {"Application", "ct.app.quit"},
        {"Image Window", "ct.image.close"},
        {"Zoom & Rotate", "ct.image.fit"},
        {"Crosshair", "ct.image.crosshair"},
        {"Histogram", "ct.display.wl_hist"},
        {"Window / Level", "ct.display.auto_wl"},
        {"Calibration & Averaging", "ct.calib.dark"},
        {"Denoise", "ct.proc.denoise.mean"},
        {"Contrast", "ct.proc.enhance.clahe"},
        {"Sharpen", "ct.proc.enhance.usm"},
        {"Frequency", "ct.proc.freq.fft"},
        {"Morphology", "ct.proc.morph.ops"},
        {"Restoration", "ct.proc.restore.deconv"},
        {"Registration & Fusion", "ct.multi.register"},
        {"Geometric Measurement", "ct.measure.pan"},
        {"Edge Detection", "ct.measure.settings"},
        {"Scale", "ct.measure.spacing"},
        {"Split", "ct.workspace.split.right"},
        {"Arrange Windows", "ct.workspace.save"},
        {"Dock Panels", "ct.workspace.save"},
        {"Results", "ct.measure.list"},
        {"Layouts", "ct.workspace.save"},
        {"Appearance", "ct.settings.open"},
        {"Interaction", "ct.settings.interaction"},
        {"Notifications", "ct.settings.notifications"},
        {"Diagnostics", "ct.diag.bundle"},
        {"About", "ct.settings.about"},
        {"Shortcuts", "ct.settings.shortcuts"},
        {"Safety & Status", "ct.acq.beamoff"}};
    if (group == i18n::tr("Devices")) reveal(deviceRefresh_);
    else if (group == i18n::tr("Scan Control")) reveal(scanFlow_);
    else if (group == i18n::tr("AEOS")) reveal(aeosMode_);
    else {
        for (const auto &[label, id] : targets) {
            if (group != i18n::tr(label)) continue;
            openForCommand(QString::fromLatin1(id));
            return;
        }
        // Groups of commands with no independent parameters share scoped shortcuts.
        shortcutCategory_ = page + QStringLiteral(" / ") + group;
        populateShortcutsTable(shortcutSearchEdit_->text());
        reveal(shortcutSearchEdit_);
    }
}

void SettingsDialog::openForCommand(const QString &id) {
    if (id == QStringLiteral("ct.settings.about")) reveal(aboutLabel_);
    else if (id == QStringLiteral("ct.help.manual")) reveal(manualBtn_);
    else if (id == QStringLiteral("ct.settings.shortcuts")) reveal(shortcutSearchEdit_);
    else if (id == QStringLiteral("ct.settings.notifications")) reveal(notificationsCheck_);
    else if (id == QStringLiteral("ct.settings.interaction") ||
             id == QStringLiteral("ct.app.quit")) reveal(closeActionCombo_);
    else if (id.startsWith(QStringLiteral("ct.log.")) ||
             id.startsWith(QStringLiteral("ct.diag."))) reveal(logLevelCombo_);
    else if (id.startsWith(QStringLiteral("ct.workspace.")) ||
             id.startsWith(QStringLiteral("ct.device.panel."))) reveal(restoreLayoutCheck_);
    else if (id.startsWith(QStringLiteral("ct.auth.")) ||
             id == QStringLiteral("ct.acq.beamoff")) reveal(rbacSwitchBtn_);
    else if (id.startsWith(QStringLiteral("ct.batch."))) reveal(exportDirectoryEdit_);
    else if (id.startsWith(QStringLiteral("ct.image.save"))) reveal(exportFormatCombo_);
    else if (id == QStringLiteral("ct.image.crosshair")) reveal(chDefaultOnCheck_);
    else if (id.startsWith(QStringLiteral("ct.image.sample")) ||
             id == QStringLiteral("ct.image.demo")) reveal(fitNewImageCheck_);
    else if (id == QStringLiteral("ct.image.new") ||
             id.startsWith(QStringLiteral("ct.image.open")) ||
             id == QStringLiteral("ct.image.files")) reveal(rawWidth_);
    else if (id.startsWith(QStringLiteral("ct.image.close"))) reveal(confirmMultipleCheck_);
    else if (id.startsWith(QStringLiteral("ct.image."))) reveal(fitNewImageCheck_);
    else if (id == QStringLiteral("ct.display.wl_hist")) reveal(procHistBinsCombo_);
    else if (id.startsWith(QStringLiteral("ct.display."))) reveal(procAutoWlLowSpin_);
    else if (id.startsWith(QStringLiteral("ct.multi."))) reveal(procAlignModeCombo_);
    else if (id == QStringLiteral("ct.proc.freq.fft")) reveal(procFftLogCheck_);
    else if (id == QStringLiteral("ct.measure.spacing")) reveal(metSpacingSpin_);
    else if (id == QStringLiteral("ct.measure.settings")) reveal(metEdgeEnabledCheck_);
    else if (id.startsWith(QStringLiteral("ct.measure.undo")) ||
             id == QStringLiteral("ct.measure.redo")) reveal(shortcutSearchEdit_);
    else if (id == QStringLiteral("ct.measure.list") ||
             id == QStringLiteral("ct.measure.clear") ||
             id == QStringLiteral("ct.measure.profile_chart")) reveal(metUnitCombo_);
    else if (id.startsWith(QStringLiteral("ct.measure."))) reveal(metColorBtn_);
    else if (id.startsWith(QStringLiteral("ct.calib."))) reveal(calibrationDirectory_);
    else if (id.startsWith(QStringLiteral("ct.proc."))) {
        QString key = id.mid(8);
        if (key == QStringLiteral("enhance.invert")) key = QStringLiteral("enhance.clahe");
        const int index = algorithms_->findData(key);
        if (index >= 0) {
            algorithms_->setCurrentIndex(index);
            reveal(algorithms_);
        } else if (key.startsWith(QStringLiteral("calib."))) {
            reveal(procDefectColorBtn_);
        } else {
            reveal(procLivePreviewCheck_);
        }
    } else {
        reveal(themeCombo_);
    }
}

void SettingsDialog::resetToDialogDefaults() {
    // A launcher narrows reset to its target. Direct sidebar navigation
    // clears the anchor, so a page opened manually resets the entire page.
    if (detectorImagePageIndex_ >= 0 && nav_->currentRow() == detectorImagePageIndex_ &&
        imagePage_) {
        imagePage_->reset();
        return;
    }
    switch (nav_->currentRow()) {
    case 0: {
        const QSignalBlocker blockTheme(themeCombo_);
        const QSignalBlocker blockFont(fontScaleCombo_);
        const QSignalBlocker blockDensity(densityCombo_);
        const QSignalBlocker blockContrast(contrastCheck_);
        themeCombo_->setCurrentIndex(0);
        fontScaleCombo_->setCurrentIndex(fontScaleCombo_->findData(100));
        densityCombo_->setCurrentIndex(densityCombo_->findData(1));
        if (languageCombo_) {
            languageCombo_->setCurrentIndex(
                qMax(0, languageCombo_->findData(QStringLiteral("zh_CN"))));
            if (languageRestartHint_) {
                languageRestartHint_->setVisible(QStringLiteral("zh_CN") != i18n::activeLocale());
            }
        }
        contrastCheck_->setChecked(false);
        if (reducedMotionCheck_) reducedMotionCheck_->setChecked(false);
        applyPreview();
        break;
    }
    case 1: {
        const bool scoped = sectionAnchor_ == restoreLayoutCheck_ ||
                            sectionAnchor_ == closeActionCombo_ ||
                            sectionAnchor_ == confirmMultipleCheck_;
        if (!scoped || sectionAnchor_ == restoreLayoutCheck_) {
            restoreLayoutCheck_->setChecked(true);
            autoSaveLayoutCheck_->setChecked(true);
            maximizeCheck_->setChecked(true);
        }
        if (!scoped || sectionAnchor_ == closeActionCombo_ ||
            sectionAnchor_ == confirmMultipleCheck_) {
            closeActionCombo_->setCurrentIndex(
                closeActionCombo_->findData(static_cast<int>(AppSettings::CloseAction::Tray)));
            trayNoticeCheck_->setChecked(true);
            confirmMultipleCheck_->setChecked(true);
            confirmExitCheck_->setChecked(false);
        }
        break;
    }
    case 2: {
        const bool scoped = sectionAnchor_ == fitNewImageCheck_ || sectionAnchor_ == rawWidth_ ||
                            sectionAnchor_ == exportFormatCombo_;
        if (!scoped || sectionAnchor_ == fitNewImageCheck_) {
            fitNewImageCheck_->setChecked(true);
            pixelProbeCheck_->setChecked(true);
        }
        if (!scoped || sectionAnchor_ == rawWidth_) {
            imageDirectoryEdit_->clear();
            if (!scoped) {
                const ct::acq::CaptureOptions capDefaults;
                captureDirectory_->clear();
                captureDr_->setCurrentIndex(qMax(0, captureDr_->findData(capDefaults.dr)));
                captureCt_->setCurrentIndex(qMax(0, captureCt_->findData(capDefaults.ct)));
                captureCache_->setValue(capDefaults.cacheGiB);
            }
            rawWidth_->setValue(1024);
            rawHeight_->setValue(1024);
            rawType_->setCurrentIndex(1);
            rawHeader_->setValue(0);
            rawEndian_->setChecked(false);
        }
        if (!scoped || sectionAnchor_ == exportFormatCombo_) {
            exportDirectoryEdit_->clear();
            exportFormatCombo_->setCurrentIndex(0);
            exportContentCombo_->setCurrentIndex(0);
        }
        break;
    }
    case 3: {
        const bool scoped = sectionAnchor_ == calibrationDirectory_ ||
                            sectionAnchor_ == procLivePreviewCheck_ ||
                            sectionAnchor_ == procAutoWlLowSpin_ ||
                            sectionAnchor_ == procHistBinsCombo_ ||
                            sectionAnchor_ == procFftLogCheck_ ||
                            sectionAnchor_ == procAlignModeCombo_;
        if (!scoped || sectionAnchor_ == calibrationDirectory_) {
            averageMode_->setCurrentIndex(0);
            calibrationDirectory_->clear();
            setColorButtonHex(procDefectColorBtn_, QStringLiteral("#FF3C3C"));
            procDefectOpacitySpin_->setValue(75);
        }
        if (!scoped || sectionAnchor_ == procLivePreviewCheck_) {
            procApplyRawCheck_->setChecked(true);
            procLivePreviewCheck_->setChecked(true);
        }
        if (!scoped || sectionAnchor_ == procAutoWlLowSpin_) {
            procAutoWlLowSpin_->setValue(0.5);
            procAutoWlHighSpin_->setValue(99.5);
            procDefaultGammaSpin_->setValue(1.0);
        }
        if (!scoped || sectionAnchor_ == procHistBinsCombo_) {
            procHistBinsCombo_->setCurrentIndex(1);
        }
        if (!scoped || sectionAnchor_ == procFftLogCheck_) {
            procFftLogCheck_->setChecked(true);
        }
        if (!scoped || sectionAnchor_ == procAlignModeCombo_) {
            procAlignModeCombo_->setCurrentIndex(0);
        }
        break;
    }
    case 4: {
        const bool scoped = sectionAnchor_ == metColorBtn_ || sectionAnchor_ == metUnitCombo_ ||
                            sectionAnchor_ == metSpacingSpin_ ||
                            sectionAnchor_ == metEdgeEnabledCheck_ ||
                            sectionAnchor_ == chDefaultOnCheck_;
        if (!scoped || sectionAnchor_ == metColorBtn_) {
            setColorButtonHex(metColorBtn_, QStringLiteral("#3CE1FF"));
            setColorButtonHex(metSelColorBtn_, QStringLiteral("#FFBE32"));
            setColorButtonHex(metTextColorBtn_, QStringLiteral("#F5F7FA"));
            setColorButtonHex(metBgColorBtn_, QStringLiteral("#12161E"));
            metLineWidthSpin_->setValue(2);
            metFontSizeSpin_->setValue(10);
            metOpacitySpin_->setValue(95);
            metBgOpacitySpin_->setValue(82);
            metHandleSizeSpin_->setValue(5);
        }
        if (!scoped || sectionAnchor_ == metUnitCombo_) {
            metUnitCombo_->setCurrentIndex(0);
            metDecimalsSpin_->setValue(2);
            metShowStatsCheck_->setChecked(true);
        }
        if (!scoped || sectionAnchor_ == metSpacingSpin_) {
            metSpacingSpin_->setValue(0.0);
        }
        if (!scoped || sectionAnchor_ == metEdgeEnabledCheck_) {
            metEdgeEnabledCheck_->setChecked(true);
            metEdgeModeCombo_->setCurrentIndex(0);
            metEdgeBandSpin_->setValue(5);
            metEdgeSigmaSpin_->setValue(1.5);
            metEdgeThreshSpin_->setValue(0.25);
            metEdgePolarityCombo_->setCurrentIndex(0);
        }
        if (!scoped || sectionAnchor_ == chDefaultOnCheck_) {
            chDefaultOnCheck_->setChecked(false);
            setColorButtonHex(chColorBtn_, QStringLiteral("#00E5A0"));
            chLineWidthSpin_->setValue(1);
            chLineStyleCombo_->setCurrentIndex(1);
            chOpacitySpin_->setValue(85);
            chCenterGapSpin_->setValue(8);
            chShowCoordsCheck_->setChecked(true);
        }
        break;
    }
    case 5:
        if (commands_) {
            for (const auto &cmd : commands_->commands()) {
                if (shortcutCategory_.isEmpty() ||
                    shortcutCategory_ == cmd.page + QStringLiteral(" / ") + cmd.group)
                    pendingShortcuts_.insert(cmd.id, cmd.defaultShortcut);
            }
            populateShortcutsTable(shortcutSearchEdit_->text());
        }
        break;
    case 6:
        notificationsCheck_->setChecked(true);
        soundCheck_->setChecked(false);
        break;
    case 7:
        logLevelCombo_->setCurrentIndex(
            logLevelCombo_->findData(static_cast<int>(logging::Level::Info)));
        retentionCombo_->setCurrentIndex(retentionCombo_->findData(30));
        break;
    default: {
        const AppSettings::AcquisitionDefaults defaults;
        const int row = nav_->currentRow();
        if (row == pluginsPageIndex_ + 1)
            deviceRefresh_->setChecked(defaults.autoRefreshDevicePanels);
        if (row == pluginsPageIndex_ + 2) {
            scanFlow_->setCurrentIndex(defaults.scanFlow);
            scanSamples_->setValue(defaults.samples);
            scanAverage_->setValue(defaults.averageFrames);
            scanDiscard_->setValue(defaults.discardFrames);
        }
        if (row == pluginsPageIndex_ + 3) {
            aeosMode_->setCurrentIndex(defaults.aeosMode);
            aeosSearch_->setCurrentIndex(defaults.aeosSearch);
            aeosBudget_->setValue(defaults.aeosBudgetSeconds);
            aeosProfile_->setCurrentIndex(0);
        }
        if (algorithmsPageIndex_ >= 0 && row == algorithmsPageIndex_ &&
            algorithms_->currentIndex() >= 0)
            algorithmBindings_.at(algorithms_->currentIndex())(true);
        break;
    }
    }
}

bool SettingsDialog::validateOrConfirmDirectoryField(QLineEdit *edit,
                                                     const QString &initialPath) {
    if (!edit) return true;
    const QString path = edit->text().trimmed();
    updateDirectoryFieldValidity(edit);
    if (path.isEmpty() || QDir(path).exists()) {
        return true;
    }
    // Tier 1 (Option 1): Never block saving unrelated settings because of an untouched
    // historical directory that was removed or unmounted outside CTStudio.
    if (normalizeDirectoryPath(path) == initialPath) {
        return true;
    }

    // Tier 2: User explicitly edited this field to a non-existent path -> offer
    // Create & Save, Save Path Anyway, or Cancel instead of a dead-end error popup.
    QMessageBox box(this);
    box.setObjectName(QStringLiteral("SettingsMissingDirectoryPrompt"));
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle(QCoreApplication::translate("CtStudio", "Directory Unavailable"));
    box.setText(
        QCoreApplication::translate(
            "CtStudio",
            "Directory does not exist: %1\n\nChoose whether to create it now, save the path anyway, or cancel.")
            .arg(path));
    auto *createBtn = box.addButton(
        QCoreApplication::translate("CtStudio", "Create & Save"), QMessageBox::AcceptRole);
    createBtn->setObjectName(QStringLiteral("SettingsDirCreateBtn"));
    auto *saveAnywayBtn = box.addButton(
        QCoreApplication::translate("CtStudio", "Save Path Anyway"), QMessageBox::ActionRole);
    saveAnywayBtn->setObjectName(QStringLiteral("SettingsDirKeepBtn"));
    auto *cancelBtn = box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(cancelBtn);
    box.exec();

    if (box.clickedButton() == createBtn) {
        if (QDir().mkpath(path) && QDir(path).exists()) {
            updateDirectoryFieldValidity(edit);
            return true;
        }
        QMessageBox errBox(this);
        errBox.setObjectName(QStringLiteral("SettingsCreateDirectoryFailedPrompt"));
        errBox.setIcon(QMessageBox::Warning);
        errBox.setWindowTitle(
            QCoreApplication::translate("CtStudio", "Cannot Create Directory"));
        errBox.setText(
            QCoreApplication::translate(
                "CtStudio",
                "Could not create directory: %1\n\nSave the path anyway or cancel?")
                .arg(path));
        auto *keepBtn = errBox.addButton(
            QCoreApplication::translate("CtStudio", "Save Path Anyway"), QMessageBox::ActionRole);
        keepBtn->setObjectName(QStringLiteral("SettingsDirKeepAfterFailBtn"));
        auto *errCancelBtn = errBox.addButton(QMessageBox::Cancel);
        errBox.setDefaultButton(errCancelBtn);
        errBox.exec();
        if (errBox.clickedButton() == keepBtn) {
            return true;
        }
        reveal(edit);
        edit->setFocus();
        return false;
    }
    if (box.clickedButton() == saveAnywayBtn) {
        return true;
    }
    reveal(edit);
    edit->setFocus();
    return false;
}

bool SettingsDialog::saveToSettings() {
    auto &s = AppSettings::instance();
    if (!validateOrConfirmDirectoryField(imageDirectoryEdit_, initialImageDir_) ||
        !validateOrConfirmDirectoryField(exportDirectoryEdit_, initialExportDir_) ||
        !validateOrConfirmDirectoryField(calibrationDirectory_, initialCalibrationDir_)) {
        return false;
    }
    if (commands_) {
        const QStringList conflicts = detectShortcutConflicts();
        if (!conflicts.isEmpty()) {
            if (shortcutConflictLabel_) {
                shortcutConflictLabel_->setVisible(true);
                shortcutConflictLabel_->setText(
                    QCoreApplication::translate("CtStudio", "Shortcut conflict, cannot save: %1")
                        .arg(conflicts.join(QStringLiteral("; "))));
            }
            if (nav_ && shortcutsPageIndex_ >= 0) {
                nav_->setCurrentRow(shortcutsPageIndex_);
            }
            if (isVisible()) {
                QMessageBox::warning(
                    this,
                    QCoreApplication::translate("CtStudio", "Shortcut Conflict"),
                    QCoreApplication::translate(
                        "CtStudio",
                        "Shortcut conflicts or overlaps with reserved shortcuts. Please adjust before saving:\n\n%1")
                        .arg(conflicts.join(QStringLiteral("\n"))));
            }
            return false;
        }
    }
    // N9 transactional guard: verify capture folders BEFORE committing detector image profile or settings.
    ct::acq::CaptureOptions capture{captureDirectory_->text().trimmed(),
                                    captureDr_->currentData().toString(),
                                    captureCt_->currentData().toString()};
    capture.cacheGiB = captureCache_->value();
    if (capture.root != s.captureOptions().root && !capture.prepare()) {
        QMessageBox::warning(
            this, windowTitle(),
            QCoreApplication::translate("CtStudio", "Cannot create acquisition folders"));
        return false;
    }
    if (imagePage_ && !imagePage_->apply()) return false;

    AppearanceSettings appearance = s.appearanceSettings();
    appearance.themeMode = static_cast<ThemeMode>(themeCombo_->currentData().toInt());
    appearance.fontScale = fontScaleCombo_->currentData().toInt();
    appearance.interfaceDensity = densityCombo_->currentData().toInt();
    if (languageCombo_) appearance.language = languageCombo_->currentData().toString();
    appearance.highContrast = contrastCheck_->isChecked();
    if (reducedMotionCheck_) appearance.reducedMotion = reducedMotionCheck_->isChecked();
    s.setAppearanceSettings(appearance);

    WorkspaceSettings workspace = s.workspaceSettings();
    workspace.restoreLayoutOnStartup = restoreLayoutCheck_->isChecked();
    workspace.autoSaveLayoutOnClose = autoSaveLayoutCheck_->isChecked();
    workspace.maximizeOnStartup = maximizeCheck_->isChecked();
    workspace.closeAction = static_cast<CloseAction>(closeActionCombo_->currentData().toInt());
    workspace.trayMinimizeNotice = trayNoticeCheck_->isChecked();
    workspace.confirmCloseMultipleImages = confirmMultipleCheck_->isChecked();
    workspace.confirmExit = confirmExitCheck_->isChecked();
    workspace.notificationsEnabled = notificationsCheck_->isChecked();
    workspace.notificationSound = soundCheck_->isChecked();
    workspace.minimumLogLevel = logLevelCombo_->currentData().toInt();
    workspace.logRetentionDays = retentionCombo_->currentData().toInt();
    s.setWorkspaceSettings(workspace);

    FileAndImageSettings files = s.fileAndImageSettings();
    files.lastImageDirectory = imageDirectoryEdit_->text().trimmed();
    files.exportDirectory = exportDirectoryEdit_->text().trimmed();
    files.exportFormat = exportFormatCombo_->currentData().toString();
    files.exportContent = exportContentCombo_->currentData().toInt();
    files.fitNewImageWindow = fitNewImageCheck_->isChecked();
    files.showPixelProbe = pixelProbeCheck_->isChecked();
    files.calibrationDirectory = calibrationDirectory_->text().trimmed();
    files.frameAverageMode = averageMode_->currentIndex();
    files.lastRawWidth = rawWidth_->value();
    files.lastRawHeight = rawHeight_->value();
    files.lastRawHeaderBytes = rawHeader_->value();
    files.lastRawPixelType = rawType_->currentIndex();
    files.lastRawBigEndian = rawEndian_->isChecked();
    s.setFileAndImageSettings(files);

    ProcessingSettings proc = s.processingSettings();
    proc.defaultApplyOnRaw = procApplyRawCheck_->isChecked();
    proc.autoWlLowPercent = procAutoWlLowSpin_->value();
    proc.autoWlHighPercent = procAutoWlHighSpin_->value();
    proc.defaultGamma = procDefaultGammaSpin_->value();
    proc.histogramBins = procHistBinsCombo_->currentData().toInt();
    proc.filterLivePreview = procLivePreviewCheck_->isChecked();
    proc.defectOverlayColor = procDefectColorBtn_->property("colorHex").toString();
    proc.defectOverlayOpacity = procDefectOpacitySpin_->value();
    proc.fftLogScaleDefault = procFftLogCheck_->isChecked();
    proc.multiImageAlignMode = procAlignModeCombo_->currentData().toInt();
    s.setProcessingSettings(proc);

    MetrologySettings metrology = s.metrologySettings();
    metrology.measurementColor = metColorBtn_->property("colorHex").toString();
    metrology.measurementSelectedColor = metSelColorBtn_->property("colorHex").toString();
    metrology.measurementTextColor = metTextColorBtn_->property("colorHex").toString();
    metrology.measurementLabelBgColor = metBgColorBtn_->property("colorHex").toString();
    metrology.measurementLineWidth = metLineWidthSpin_->value();
    metrology.measurementFontSize = metFontSizeSpin_->value();
    metrology.measurementOpacity = metOpacitySpin_->value();
    metrology.measurementLabelBgOpacity = metBgOpacitySpin_->value();
    metrology.measurementHandleSize = metHandleSizeSpin_->value();
    metrology.measurementUnit = metUnitCombo_->currentData().toInt();
    metrology.measurementDecimals = metDecimalsSpin_->value();
    metrology.measurementShowStats = metShowStatsCheck_->isChecked();
    metrology.defaultPixelSpacingMm = metSpacingSpin_->value();
    metrology.edgeDetectEnabled = metEdgeEnabledCheck_->isChecked();
    metrology.edgeDetectMode = metEdgeModeCombo_->currentData().toInt();
    metrology.edgeDetectBandWidth = metEdgeBandSpin_->value();
    metrology.edgeDetectSmoothSigma = metEdgeSigmaSpin_->value();
    metrology.edgeDetectThresholdRatio = metEdgeThreshSpin_->value();
    metrology.edgeDetectPolarity = metEdgePolarityCombo_->currentData().toInt();
    metrology.crosshairEnabledByDefault = chDefaultOnCheck_->isChecked();
    metrology.crosshairColor = chColorBtn_->property("colorHex").toString();
    metrology.crosshairLineWidth = chLineWidthSpin_->value();
    metrology.crosshairLineStyle = chLineStyleCombo_->currentData().toInt();
    metrology.crosshairOpacity = chOpacitySpin_->value();
    metrology.crosshairCenterGap = chCenterGapSpin_->value();
    metrology.crosshairShowCoords = chShowCoordsCheck_->isChecked();
    s.setMetrologySettings(metrology);

    saveAcquisitionDefaults();
    for (const auto &binding : algorithmBindings_) binding(false);
    ct::acq::ImageSaveService::instance().configure(capture.cacheGiB);
    s.setCaptureOptions(capture);

    if (commands_) {
        QJsonObject scObj;
        for (const auto &cmd : commands_->commands()) {
            if (commands_->isShortcutLocked(cmd.id)) {
                commands_->setShortcut(cmd.id, cmd.defaultShortcut);
                continue;
            }
            const QKeySequence seq =
                pendingShortcuts_.value(cmd.id, cmd.action ? cmd.action->shortcut() : QKeySequence());
            if (!commands_->setShortcut(cmd.id, seq)) {
                return false;
            }
            if (seq != cmd.defaultShortcut) {
                scObj.insert(cmd.id, seq.toString(QKeySequence::PortableText));
            }
        }
        s.setCustomShortcutsJson(
            QString::fromUtf8(QJsonDocument(scObj).toJson(QJsonDocument::Compact)));
    }

    if (runtime_ && runtime_->auth().hasPermission(security::Permission::ManageSecurityPolicy) &&
        rbacMaxFailSpin_ && rbacLockoutSecSpin_ && rbacIdleTimeoutSpin_) {
        security::SecurityPolicy pol;
        pol.maxFailedAttempts = rbacMaxFailSpin_->value();
        pol.lockoutSeconds = rbacLockoutSecSpin_->value();
        pol.idleTimeoutSeconds = rbacIdleTimeoutSpin_->value();
        (void)runtime_->auth().setSecurityPolicy(pol);
    }
    if (runtime_ && rbacStartupRoleCombo_ && !runtime_->auth().isLocked() &&
        runtime_->auth().currentRole() == acq::UserRole::Admin) {
        s.setDefaultStartupRole(rbacStartupRoleCombo_->currentData().toInt());
    }
    s.save();
    logging::info("settings.dialog", "Settings saved (theme={}, density={}, lang={}, minLogLevel={})",
                  static_cast<int>(appearance.themeMode), appearance.interfaceDensity,
                  appearance.language.toStdString(), workspace.minimumLogLevel);
    initialImageDir_ = normalizeDirectoryPath(files.lastImageDirectory);
    initialExportDir_ = normalizeDirectoryPath(files.exportDirectory);
    initialCalibrationDir_ = normalizeDirectoryPath(files.calibrationDirectory);
    appearanceDirty_ = false;
    originalThemeMode_ = static_cast<int>(s.themeMode());
    originalFontScale_ = s.fontScale();
    originalDensity_ = s.interfaceDensity();
    originalContrast_ = s.highContrast();
    if (onApplied) onApplied();
    theme::applyAppearance(static_cast<int>(s.themeMode()));
    return true;
}
void SettingsDialog::setColorButtonHex(QPushButton *btn, const QString &hex) {
    if (!btn) return;
    if (auto *swatch = qobject_cast<ui::ColorSwatchButton *>(btn)) { swatch->setColorHex(hex); return; }
    const QColor c(hex);
    const QString safe = c.isValid() ? c.name().toUpper() : QStringLiteral("#3CE1FF");
    btn->setProperty("colorHex", safe);
    btn->setText(safe);
}

void SettingsDialog::reject() {
    if (appearanceDirty_) {
        auto &s = AppSettings::instance();
        s.setFontScale(originalFontScale_);
        s.setInterfaceDensity(originalDensity_);
        s.setHighContrast(originalContrast_);
        theme::applyAppearance(originalThemeMode_);
    }
    QDialog::reject();
}

bool SettingsDialog::exportDiagnosticBundleInteractive(
    QWidget *parent, acq::AcquisitionRuntime *runtime, QString *savedZipPath) {
    const QString defaultName = QDir::home().filePath(
        QStringLiteral("CTStudio-Diagnostics-%1.zip")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"))));
    const QString zipPath = QFileDialog::getSaveFileName(
        parent,
        ct::i18n::tr("Export Offline Diagnostic Bundle"),
        defaultName,
        ct::i18n::tr("ZIP Diagnostic Bundle (*.zip)"));
    if (zipPath.isEmpty()) return false;

    const auto &s = AppSettings::instance();
    const QString settingsSummary = QStringLiteral(
        "themeMode=%1, fontScale=%2, density=%3, logRetentionDays=%4")
        .arg(static_cast<int>(s.themeMode()))
        .arg(s.fontScale())
        .arg(s.interfaceDensity())
        .arg(s.logRetentionDays());

    QString stateJson;
    if (runtime) {
        stateJson = QStringLiteral("{\"activePair\":\"%1\",\"systemState\":\"%2\"}")
                        .arg(QString::fromStdString(acq::toString(runtime->devices().activePair())),
                             QString::fromStdString(acq::toString(runtime->devices().systemState())));
    }

    diag::DiagnosticBundleOptions opts;
    opts.outputZipPath = std::filesystem::path(zipPath.toStdWString());
    const auto logPath = logging::logFilePath();
    if (!logPath.empty()) {
        opts.logDirectory = logPath.parent_path();
    }
    opts.crashDumpDirectory = diag::crashDumpDirectory();
    opts.appVersion = QCoreApplication::applicationVersion();
    opts.extraSettingsSummary = settingsSummary;
    opts.systemStateJson = stateJson;
    opts.alarmAudit = runtime ? &runtime->alarms() : nullptr;

    diag::StandardDiagnosticProvidersGuard fallbackGuard;
    if (!diag::DiagnosticRegistry::instance().registeredProviderIds().contains(QStringLiteral("settings"))) {
        fallbackGuard = diag::registerStandardDiagnosticProviders(
            runtime, &plugins::PluginManager::instance());
    }

    logging::info("diagnostics.bundle", "Exporting offline diagnostic bundle (providers={})",
                  diag::DiagnosticRegistry::instance().registeredProviderIds().size());
    const auto res = diag::exportDiagnosticBundle(opts);
    if (!res.ok) {
        logging::error("diagnostics.bundle", "Diagnostic bundle export failed: {}",
                       res.error.toStdString());
        QMessageBox::warning(
            parent,
            ct::i18n::tr("Failed to Export Diagnostic Bundle"),
            res.error.isEmpty() ? ct::i18n::tr("Unable to write the diagnostic archive.") : res.error);
        return false;
    }
    logging::info("diagnostics.bundle", "Exported offline diagnostic bundle ({} entries)",
                  res.includedEntries.size());
    if (savedZipPath) *savedZipPath = zipPath;
    QMessageBox::information(
        parent,
        ct::i18n::tr("Diagnostic Bundle Exported"),
        ct::i18n::tr("Generated redacted offline diagnostic bundle (%1 entries):\n%2")
            .arg(res.includedEntries.size())
            .arg(zipPath));
    return true;
}

void SettingsDialog::exportDiagnostics() {
    (void)exportDiagnosticBundleInteractive(this, runtime_);
}

} // namespace ct
