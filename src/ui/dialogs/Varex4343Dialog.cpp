#include "ui/dialogs/Varex4343Dialog.h"
#include "ui/components/StatusPanelsInternal.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <filesystem>

namespace ct {
namespace {

QString friendlyCalibrationStage(acq::DetectorCalibrationStage stage) {
    switch (stage) {
    case acq::DetectorCalibrationStage::Idle:
        return QCoreApplication::translate("CtStudio", "Idle");
    case acq::DetectorCalibrationStage::Preparing:
        return QCoreApplication::translate("CtStudio", "Preparing");
    case acq::DetectorCalibrationStage::AwaitingXRayOn:
        return QCoreApplication::translate("CtStudio", "Awaiting Operator X-Ray ON Confirmation");
    case acq::DetectorCalibrationStage::FlatField:
        return QCoreApplication::translate("CtStudio", "Acquiring Flat Field (X-Ray ON)");
    case acq::DetectorCalibrationStage::AwaitingXRayOff:
        return QCoreApplication::translate("CtStudio", "Awaiting Operator X-Ray OFF Confirmation");
    case acq::DetectorCalibrationStage::DarkField:
        return QCoreApplication::translate("CtStudio", "Acquiring Dark Field (X-Ray OFF)");
    case acq::DetectorCalibrationStage::Completed:
        return QCoreApplication::translate("CtStudio", "Completed");
    case acq::DetectorCalibrationStage::Canceled:
        return QCoreApplication::translate("CtStudio", "Canceled");
    case acq::DetectorCalibrationStage::Failed:
        return QCoreApplication::translate("CtStudio", "Failed");
    }
    return QCoreApplication::translate("CtStudio", "Unknown");
}

QString friendlyTriggerList(const std::vector<acq::TriggerMode> &triggers) {
    QStringList names;
    for (const auto t : triggers) {
        switch (t) {
        case acq::TriggerMode::FreeRunning:
            names << QCoreApplication::translate("CtStudio", "FreeRun");
            break;
        case acq::TriggerMode::SoftwareHandshake:
            names << QCoreApplication::translate("CtStudio", "RAD SW");
            break;
        case acq::TriggerMode::ExternalHardware:
            names << QCoreApplication::translate("CtStudio", "External");
            break;
        }
    }
    return names.isEmpty() ? QStringLiteral("—") : names.join(QStringLiteral(" / "));
}

QString friendlyConnectionState(acq::ConnectionState state) {
    switch (state) {
    case acq::ConnectionState::Disconnected:
        return QCoreApplication::translate("CtStudio", "Disconnected");
    case acq::ConnectionState::Connecting:
        return QCoreApplication::translate("CtStudio", "Connecting...");
    case acq::ConnectionState::Connected:
        return QCoreApplication::translate("CtStudio", "Connected");
    case acq::ConnectionState::Faulted:
        return QCoreApplication::translate("CtStudio", "Faulted");
    }
    return QCoreApplication::translate("CtStudio", "Unknown");
}

QFrame *makeMetricTile(const QString &caption, QLabel **outValue, QLabel **outSub, QWidget *parent) {
    auto *tile = new QFrame(parent);
    tile->setObjectName(QStringLiteral("MetricTile"));
    auto *col = new QVBoxLayout(tile);
    col->setContentsMargins(12, 10, 12, 10);
    col->setSpacing(3);
    auto *lbl = new QLabel(caption, tile);
    lbl->setObjectName(QStringLiteral("MetricTileLabel"));
    auto *val = new QLabel(QStringLiteral("—"), tile);
    val->setObjectName(QStringLiteral("MetricTileValue"));
    auto *sub = new QLabel(QStringLiteral("—"), tile);
    sub->setObjectName(QStringLiteral("MetricTileSub"));
    col->addWidget(lbl);
    col->addWidget(val);
    col->addWidget(sub);
    if (outValue) *outValue = val;
    if (outSub) *outSub = sub;
    return tile;
}

QFrame *makeStepPill(const QString &title, const QString &desc, QWidget *parent) {
    auto *pill = new QFrame(parent);
    pill->setObjectName(QStringLiteral("StepPill"));
    auto *col = new QVBoxLayout(pill);
    col->setContentsMargins(10, 7, 10, 7);
    col->setSpacing(2);
    auto *t = new QLabel(title, pill);
    t->setObjectName(QStringLiteral("StepPillTitle"));
    auto *d = new QLabel(desc, pill);
    d->setObjectName(QStringLiteral("StepPillDesc"));
    col->addWidget(t);
    col->addWidget(d);
    return pill;
}

} // namespace

Varex4343Dialog::Varex4343Dialog(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QDialog(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("Varex4343Dialog"));
    setWindowTitle(QCoreApplication::translate("CtStudio", "Varex 4343HE Detector Center"));
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    resize(1000, 640);
    setMinimumSize(820, 560);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);
    root->setSpacing(10);

    // =========================================================================
    // Hero Header Bar
    // =========================================================================
    heroBar_ = new QFrame(this);
    heroBar_->setObjectName(QStringLiteral("DeviceHeroBar"));
    auto *heroLayout = new QVBoxLayout(heroBar_);
    heroLayout->setContentsMargins(14, 10, 14, 10);
    heroLayout->setSpacing(6);

    auto *topRow = new QHBoxLayout;
    topRow->setContentsMargins(0, 0, 0, 0);
    topRow->setSpacing(8);
    led_ = new QLabel(heroBar_);
    led_->setObjectName(QStringLiteral("StatusLed"));
    auto *titleLbl = new QLabel(
        QCoreApplication::translate("CtStudio", "Varex PaxScan 4343HE"), heroBar_);
    titleLbl->setObjectName(QStringLiteral("DeviceHeroTitle"));
    modeChip_ = new QLabel(heroBar_);
    modeChip_->setObjectName(QStringLiteral("StatusChip"));
    stateChip_ = new QLabel(heroBar_);
    stateChip_->setObjectName(QStringLiteral("StatusChip"));

    refreshBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Refresh"), heroBar_);
    IconManager::instance().bind(refreshBtn_, QStringLiteral("arrow_sync"), 16);
    refreshBtn_->setProperty("variant", QStringLiteral("secondary"));
    connectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Connect"), heroBar_);
    connectBtn_->setProperty("variant", QStringLiteral("primary"));

    topRow->addWidget(led_, 0, Qt::AlignVCenter);
    topRow->addWidget(titleLbl, 0, Qt::AlignVCenter);
    topRow->addWidget(modeChip_, 0, Qt::AlignVCenter);
    topRow->addWidget(stateChip_, 0, Qt::AlignVCenter);
    topRow->addStretch(1);
    topRow->addWidget(refreshBtn_);
    topRow->addWidget(connectBtn_);
    heroLayout->addLayout(topRow);

    heroMetaLabel_ = new QLabel(heroBar_);
    heroMetaLabel_->setObjectName(QStringLiteral("DeviceHeroMeta"));
    heroLayout->addWidget(heroMetaLabel_);
    root->addWidget(heroBar_);

    tabs_ = new QTabWidget(this);
    root->addWidget(tabs_, 1);

    // =========================================================================
    // Tab 0: Connection & Diagnostics
    // =========================================================================
    auto *connTab = new QWidget(tabs_);
    auto *connLayout = new QVBoxLayout(connTab);
    ui::bindStandardLayout(connLayout);
    connLayout->setSpacing(10);

    auto *cfgCard = new QFrame(connTab);
    cfgCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *cfgOuter = new QVBoxLayout(cfgCard);
    cfgOuter->setContentsMargins(14, 12, 14, 12);
    cfgOuter->setSpacing(8);

    auto *cfgHead = new QHBoxLayout;
    auto *cfgTitle = new QLabel(QCoreApplication::translate("CtStudio", "Backend & Directory Deployment"), cfgCard);
    cfgTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    realHardwareCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Use real Varex 4343HE hardware (VirtCp64.dll)"),
        cfgCard);
    auto *toLbl = new QLabel(QCoreApplication::translate("CtStudio", "Timeout"), cfgCard);
    toLbl->setObjectName(QStringLiteral("PanelField"));
    timeoutSpin_ = new QSpinBox(cfgCard);
    timeoutSpin_->setRange(1000, 300000);
    timeoutSpin_->setSingleStep(1000);
    timeoutSpin_->setSuffix(QStringLiteral(" ms"));
    timeoutSpin_->setValue(30000);
    timeoutSpin_->setMaximumWidth(120);
    cfgHead->addWidget(cfgTitle);
    cfgHead->addStretch(1);
    cfgHead->addWidget(realHardwareCheck_);
    cfgHead->addSpacing(8);
    cfgHead->addWidget(toLbl);
    cfgHead->addWidget(timeoutSpin_);
    cfgOuter->addLayout(cfgHead);

    auto *pathGrid = new QGridLayout;
    pathGrid->setContentsMargins(0, 0, 0, 0);
    pathGrid->setHorizontalSpacing(8);
    pathGrid->setVerticalSpacing(6);

    auto addPathRow = [&](int row, const QString &label, QLineEdit *&edit,
                          QPushButton *&browseBtn, QPushButton *extraBtn = nullptr) {
        auto *lbl = new QLabel(label, cfgCard);
        lbl->setObjectName(QStringLiteral("PanelField"));
        edit = new QLineEdit(cfgCard);
        browseBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Browse..."), cfgCard);
        IconManager::instance().bind(browseBtn, QStringLiteral("folder_open"), 16);
        browseBtn->setProperty("variant", QStringLiteral("secondary"));
        pathGrid->addWidget(lbl, row, 0);
        pathGrid->addWidget(edit, row, 1);
        pathGrid->addWidget(browseBtn, row, 2);
        if (extraBtn) {
            extraBtn->setParent(cfgCard);
            pathGrid->addWidget(extraBtn, row, 3);
        }
    };

    sdkDetectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Detect SDK"));
    sdkDetectBtn_->setProperty("variant", QStringLiteral("secondary"));
    addPathRow(0, QCoreApplication::translate("CtStudio", "SDK Directory"), sdkDirEdit_, sdkBrowseBtn_, sdkDetectBtn_);
    addPathRow(1, QCoreApplication::translate("CtStudio", "Config Source"), configDirEdit_, configBrowseBtn_);
    workAutoBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Auto Isolate"));
    workAutoBtn_->setProperty("variant", QStringLiteral("secondary"));
    addPathRow(2, QCoreApplication::translate("CtStudio", "Working Copy"), workDirEdit_, workBrowseBtn_, workAutoBtn_);
    pathGrid->setColumnStretch(1, 1);
    cfgOuter->addLayout(pathGrid);

    editLockCallout_ = new QFrame(cfgCard);
    editLockCallout_->setObjectName(QStringLiteral("DeviceCallout"));
    auto *lockRow = new QHBoxLayout(editLockCallout_);
    lockRow->setContentsMargins(10, 6, 10, 6);
    lockRow->setSpacing(8);
    editLockHint_ = new QLabel(editLockCallout_);
    editLockHint_->setObjectName(QStringLiteral("PanelNote"));
    editLockHint_->setWordWrap(true);
    diagnoseBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Run Diagnostics"), editLockCallout_);
    IconManager::instance().bind(diagnoseBtn_, QStringLiteral("shield"), 16);
    diagnoseBtn_->setProperty("variant", QStringLiteral("secondary"));
    applyConfigBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Open Device Management..."), editLockCallout_);
    applyConfigBtn_->setProperty("variant", QStringLiteral("secondary"));
    realHardwareCheck_->setEnabled(false);
    timeoutSpin_->setReadOnly(true);
    sdkDirEdit_->setReadOnly(true);
    configDirEdit_->setReadOnly(true);
    workDirEdit_->setReadOnly(true);
    sdkBrowseBtn_->setVisible(false);
    sdkDetectBtn_->setVisible(false);
    configBrowseBtn_->setVisible(false);
    workBrowseBtn_->setVisible(false);
    workAutoBtn_->setVisible(false);
    lockRow->addWidget(editLockHint_, 1);
    lockRow->addWidget(diagnoseBtn_);
    lockRow->addWidget(applyConfigBtn_);
    cfgOuter->addWidget(editLockCallout_);
    connLayout->addWidget(cfgCard);

    // Lower section: Diagnostics table + Modes table in clean cards
    auto *diagCard = new QFrame(connTab);
    diagCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *diagCol = new QVBoxLayout(diagCard);
    diagCol->setContentsMargins(14, 10, 14, 10);
    diagCol->setSpacing(6);
    auto *diagTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "Local Path & Dependency Diagnostics"), diagCard);
    diagTitle->setObjectName(QStringLiteral("SectionHeading"));
    diagTable_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "Check"),
         QCoreApplication::translate("CtStudio", "Status"),
         QCoreApplication::translate("CtStudio", "Details")},
        diagCard);
    diagTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    diagTable_->horizontalHeader()->setStretchLastSection(true);
    diagTable_->setFixedHeight(124);
    detail::panels::bindScaledTableColumns(diagTable_, {160, 86}, this);
    diagCol->addWidget(diagTitle);
    diagCol->addWidget(diagTable_);
    connLayout->addWidget(diagCard);

    auto *modesCard = new QFrame(connTab);
    modesCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *modesCol = new QVBoxLayout(modesCard);
    modesCol->setContentsMargins(14, 10, 14, 10);
    modesCol->setSpacing(6);
    auto *modesTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "SDK-Reported Detector Modes"), modesCard);
    modesTitle->setObjectName(QStringLiteral("SectionHeading"));
    modesTable_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "Mode"),
         QCoreApplication::translate("CtStudio", "Description"),
         QCoreApplication::translate("CtStudio", "Resolution"),
         QCoreApplication::translate("CtStudio", "Binning"),
         QCoreApplication::translate("CtStudio", "Bits"),
         QCoreApplication::translate("CtStudio", "Gain"),
         QCoreApplication::translate("CtStudio", "Nom / Max FPS"),
         QCoreApplication::translate("CtStudio", "Triggers")},
        modesCard);
    modesTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    modesTable_->horizontalHeader()->setStretchLastSection(true);
    modesTable_->setMinimumHeight(112);
    detail::panels::bindScaledTableColumns(modesTable_, {54, 195, 102, 66, 48, 58, 104}, this);
    modesCol->addWidget(modesTitle);
    modesCol->addWidget(modesTable_, 1);
    connLayout->addWidget(modesCard, 1);

    tabs_->addTab(connTab, QCoreApplication::translate("CtStudio", "Connection && Diagnostics"));

    // =========================================================================
    // Tab 1: Hardware Calibration (KPI Tiles + 3-Step Workflow + Split Controls)
    // =========================================================================
    auto *calTab = new QWidget(tabs_);
    auto *calLayout = new QVBoxLayout(calTab);
    ui::bindStandardLayout(calLayout);
    calLayout->setSpacing(10);

    auto *calKpiRow = new QHBoxLayout;
    calKpiRow->setContentsMargins(0, 0, 0, 0);
    calKpiRow->setSpacing(10);
    calModeTile_ = makeMetricTile(QCoreApplication::translate("CtStudio", "Active Mode"), &calModeVal_, &calModeSub_, calTab);
    calStatusTile_ = makeMetricTile(QCoreApplication::translate("CtStudio", "Calibration State"), &calStatusVal_, &calStatusSub_, calTab);
    calOffsetTile_ = makeMetricTile(QCoreApplication::translate("CtStudio", "Offset Median"), &calOffsetVal_, &calOffsetSub_, calTab);
    calGainTile_ = makeMetricTile(QCoreApplication::translate("CtStudio", "Gain Median"), &calGainVal_, &calGainSub_, calTab);
    calKpiRow->addWidget(calModeTile_, 1);
    calKpiRow->addWidget(calStatusTile_, 1);
    calKpiRow->addWidget(calOffsetTile_, 1);
    calKpiRow->addWidget(calGainTile_, 1);
    calLayout->addLayout(calKpiRow);

    // 3-Step Visual Calibration Progress Strip
    auto *stepRow = new QHBoxLayout;
    stepRow->setContentsMargins(0, 0, 0, 0);
    stepRow->setSpacing(10);
    stepPill1_ = makeStepPill(
        QCoreApplication::translate("CtStudio", "1. Prepare"),
        QCoreApplication::translate("CtStudio", "Select calibration frame count & start routine"),
        calTab);
    stepPill2_ = makeStepPill(
        QCoreApplication::translate("CtStudio", "2. Acquire Flat / Dark"),
        QCoreApplication::translate("CtStudio", "Operator confirms X-Ray ON / OFF stages"),
        calTab);
    stepPill3_ = makeStepPill(
        QCoreApplication::translate("CtStudio", "3. Commit Template"),
        QCoreApplication::translate("CtStudio", "VCP writes active mode calibration maps"),
        calTab);
    stepRow->addWidget(stepPill1_, 1);
    stepRow->addWidget(stepPill2_, 1);
    stepRow->addWidget(stepPill3_, 1);
    calLayout->addLayout(stepRow);

    // Split Row: Left = Start/Cancel Calibration, Right = Interactive Handshake & Progress
    auto *calSplit = new QHBoxLayout;
    calSplit->setContentsMargins(0, 0, 0, 0);
    calSplit->setSpacing(10);

    auto *calCtrlCard = new QFrame(calTab);
    calCtrlCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *calCtrlCol = new QVBoxLayout(calCtrlCard);
    calCtrlCol->setContentsMargins(14, 12, 14, 12);
    calCtrlCol->setSpacing(10);

    auto *calCtrlTitle = new QLabel(QCoreApplication::translate("CtStudio", "Calibration Routine"), calCtrlCard);
    calCtrlTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    calCtrlCol->addWidget(calCtrlTitle);

    auto *framesRow = new QHBoxLayout;
    framesRow->setSpacing(8);
    auto *framesLbl = new QLabel(QCoreApplication::translate("CtStudio", "Frames per Stage"), calCtrlCard);
    framesLbl->setObjectName(QStringLiteral("PanelField"));
    calFramesSpin_ = new QSpinBox(calCtrlCard);
    calFramesSpin_->setRange(1, 256);
    calFramesSpin_->setValue(16);
    calFramesSpin_->setSuffix(QCoreApplication::translate("CtStudio", " frames"));
    framesRow->addWidget(framesLbl);
    framesRow->addWidget(calFramesSpin_, 1);
    calCtrlCol->addLayout(framesRow);

    auto *calNote = new QLabel(
        QCoreApplication::translate("CtStudio",
            "Offset calibration runs with X-ray OFF. Interactive Gain calibration guides you through Flat Field (X-Ray ON) and Dark Field (X-Ray OFF) without automatic tube control."),
        calCtrlCard);
    calNote->setObjectName(QStringLiteral("PanelNote"));
    calNote->setWordWrap(true);
    calCtrlCol->addWidget(calNote);

    calCtrlCol->addStretch(1);
    auto *startRow = new QHBoxLayout;
    startRow->setSpacing(8);
    startOffsetBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Run Offset (Dark)"), calCtrlCard);
    startOffsetBtn_->setProperty("variant", QStringLiteral("secondary"));
    startGainBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Run Interactive Gain"), calCtrlCard);
    startGainBtn_->setProperty("variant", QStringLiteral("primary"));
    startRow->addWidget(startOffsetBtn_, 1);
    startRow->addWidget(startGainBtn_, 1);
    calCtrlCol->addLayout(startRow);

    cancelCalBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Cancel Calibration"), calCtrlCard);
    ui::styleStopButton(cancelCalBtn_);
    calCtrlCol->addWidget(cancelCalBtn_);

    auto *progCard = new QFrame(calTab);
    progCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *progCol = new QVBoxLayout(progCard);
    progCol->setContentsMargins(14, 12, 14, 12);
    progCol->setSpacing(10);

    auto *progTitle = new QLabel(QCoreApplication::translate("CtStudio", "Interactive X-Ray Handshake"), progCard);
    progTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    progCol->addWidget(progTitle);

    calStageLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Idle"), progCard);
    calStageLabel_->setObjectName(QStringLiteral("PanelMonoValue"));
    calProgressBar_ = new QProgressBar(progCard);
    calProgressBar_->setRange(0, 100);
    calProgressBar_->setValue(0);
    progCol->addWidget(calStageLabel_);
    progCol->addWidget(calProgressBar_);

    calCallout_ = new QFrame(progCard);
    calCallout_->setObjectName(QStringLiteral("DeviceCallout"));
    auto *calCallLay = new QVBoxLayout(calCallout_);
    calCallLay->setContentsMargins(10, 8, 10, 8);
    calGuidanceLabel_ = new QLabel(calCallout_);
    calGuidanceLabel_->setObjectName(QStringLiteral("PanelNote"));
    calGuidanceLabel_->setWordWrap(true);
    calCallLay->addWidget(calGuidanceLabel_);
    progCol->addWidget(calCallout_);

    progCol->addStretch(1);
    auto *confirmRow = new QHBoxLayout;
    confirmRow->setSpacing(8);
    confirmXRayOnBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Confirm X-Ray ON"), progCard);
    confirmXRayOnBtn_->setProperty("variant", QStringLiteral("primary"));
    IconManager::instance().bind(confirmXRayOnBtn_, QStringLiteral("flash"), 16);
    confirmXRayOffBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Confirm X-Ray OFF"), progCard);
    confirmXRayOffBtn_->setProperty("variant", QStringLiteral("secondary"));
    confirmRow->addWidget(confirmXRayOnBtn_, 1);
    confirmRow->addWidget(confirmXRayOffBtn_, 1);
    progCol->addLayout(confirmRow);

    calSplit->addWidget(calCtrlCard, 5);
    calSplit->addWidget(progCard, 5);
    calLayout->addLayout(calSplit, 1);

    tabs_->addTab(calTab, QCoreApplication::translate("CtStudio", "Hardware Calibration"));

    // =========================================================================
    // Tab 2: Calibration Templates
    // =========================================================================
    auto *tplTab = new QWidget(tabs_);
    auto *tplLayout = new QVBoxLayout(tplTab);
    ui::bindStandardLayout(tplLayout);
    tplLayout->setSpacing(10);

    auto *tplCard = new QFrame(tplTab);
    tplCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *tplCol = new QVBoxLayout(tplCard);
    tplCol->setContentsMargins(14, 12, 14, 12);
    tplCol->setSpacing(10);

    auto *tplTitle = new QLabel(QCoreApplication::translate("CtStudio", "Offline Template Package Transfer"), tplCard);
    tplTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    tplCol->addWidget(tplTitle);

    auto *tplGrid = new QGridLayout;
    tplGrid->setContentsMargins(0, 0, 0, 0);
    tplGrid->setHorizontalSpacing(8);
    tplGrid->setVerticalSpacing(8);

    auto *kindLbl = new QLabel(QCoreApplication::translate("CtStudio", "Template Type"), tplCard);
    kindLbl->setObjectName(QStringLiteral("PanelField"));
    templateKindCombo_ = new QComboBox(tplCard);
    detail::panels::configureFlexibleCombo(templateKindCombo_);
    templateKindCombo_->addItem(QCoreApplication::translate("CtStudio", "Offset Calibration Map"),
                                static_cast<int>(acq::DetectorTemplateKind::Offset));
    templateKindCombo_->addItem(QCoreApplication::translate("CtStudio", "Gain Calibration Map"),
                                static_cast<int>(acq::DetectorTemplateKind::Gain));
    templateKindCombo_->addItem(QCoreApplication::translate("CtStudio", "Defect Pixel Map"),
                                static_cast<int>(acq::DetectorTemplateKind::Defect));

    auto *dirLbl = new QLabel(QCoreApplication::translate("CtStudio", "Package Directory"), tplCard);
    dirLbl->setObjectName(QStringLiteral("PanelField"));
    templateDirEdit_ = new QLineEdit(tplCard);
    templateDirEdit_->setPlaceholderText(QCoreApplication::translate("CtStudio", "Select or enter template package directory"));
    templateBrowseBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Browse..."), tplCard);
    IconManager::instance().bind(templateBrowseBtn_, QStringLiteral("folder_open"), 16);
    templateBrowseBtn_->setProperty("variant", QStringLiteral("secondary"));

    tplGrid->addWidget(kindLbl, 0, 0);
    tplGrid->addWidget(templateKindCombo_, 0, 1, 1, 2);
    tplGrid->addWidget(dirLbl, 1, 0);
    tplGrid->addWidget(templateDirEdit_, 1, 1);
    tplGrid->addWidget(templateBrowseBtn_, 1, 2);
    tplGrid->setColumnStretch(1, 1);
    tplCol->addLayout(tplGrid);

    auto *tplBtns = new QHBoxLayout;
    tplBtns->setSpacing(8);
    auto *tplHint = new QLabel(
        QCoreApplication::translate("CtStudio", "SHA-256 digest, detector serial, and mode dimensions are verified automatically on import."),
        tplCard);
    tplHint->setObjectName(QStringLiteral("PanelNote"));
    tplHint->setWordWrap(true);
    exportTemplateBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Export Package"), tplCard);
    exportTemplateBtn_->setProperty("variant", QStringLiteral("secondary"));
    importTemplateBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Import Package"), tplCard);
    importTemplateBtn_->setProperty("variant", QStringLiteral("primary"));
    tplBtns->addWidget(tplHint, 1);
    tplBtns->addWidget(exportTemplateBtn_);
    tplBtns->addWidget(importTemplateBtn_);
    tplCol->addLayout(tplBtns);
    tplLayout->addWidget(tplCard);

    auto *logCard = new QFrame(tplTab);
    logCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *logCol = new QVBoxLayout(logCard);
    logCol->setContentsMargins(14, 10, 14, 10);
    logCol->setSpacing(6);
    auto *logTitle = new QLabel(QCoreApplication::translate("CtStudio", "Template & Maintenance Log"), logCard);
    logTitle->setObjectName(QStringLiteral("SectionHeading"));
    templateLog_ = new QPlainTextEdit(logCard);
    templateLog_->setObjectName(QStringLiteral("DeviceLogView"));
    templateLog_->setReadOnly(true);
    templateLog_->setMaximumBlockCount(300);
    logCol->addWidget(logTitle);
    logCol->addWidget(templateLog_, 1);
    tplLayout->addWidget(logCard, 1);

    tabs_->addTab(tplTab, QCoreApplication::translate("CtStudio", "Calibration Templates"));

    // =========================================================================
    // Signal Wiring
    // =========================================================================
    connect(sdkBrowseBtn_, &QPushButton::clicked, this, [this]() {
        const QString dir = QFileDialog::getExistingDirectory(
            this, QCoreApplication::translate("CtStudio", "Select Varex VCP SDK Directory (VirtCp64.dll)"),
            sdkDirEdit_->text());
        if (!dir.isEmpty()) {
            sdkDirEdit_->setText(QDir::toNativeSeparators(dir));
            runLocalDiagnostics();
        }
    });

    connect(sdkDetectBtn_, &QPushButton::clicked, this, [this]() {
        const QStringList candidates = {
            QStringLiteral("C:/Program Files/Varex/PaxscanL08/developer/VirtCpRel64"),
            QStringLiteral("C:/Program Files/Varex/PaxscanL08/viva")
        };
        for (const auto &c : candidates) {
            if (QFile::exists(c + QStringLiteral("/VirtCp64.dll"))) {
                sdkDirEdit_->setText(QDir::toNativeSeparators(c));
                runLocalDiagnostics();
                return;
            }
        }
        if (onStatusFeedback) {
            onStatusFeedback(
                QCoreApplication::translate("CtStudio", "Default VirtCp64.dll installation not found; please browse manually."),
                true);
        }
    });

    connect(configBrowseBtn_, &QPushButton::clicked, this, [this]() {
        const QString dir = QFileDialog::getExistingDirectory(
            this, QCoreApplication::translate("CtStudio", "Select Read-Only Varex Configuration Directory (HcpConfig.ini)"),
            configDirEdit_->text());
        if (!dir.isEmpty()) {
            configDirEdit_->setText(QDir::toNativeSeparators(dir));
            if (runtime_ && !workDirManuallyEdited_) {
                const auto suggested = acq::VarexD4343Adapter::suggestedWorkingDirectory(
                    runtime_->defaultWorkBaseRoot(),
                    std::filesystem::path(dir.toStdWString()));
                const QSignalBlocker b(workDirEdit_);
                workDirEdit_->setText(QDir::toNativeSeparators(QString::fromStdWString(suggested.wstring())));
            }
            runLocalDiagnostics();
        }
    });

    connect(workBrowseBtn_, &QPushButton::clicked, this, [this]() {
        const QString dir = QFileDialog::getExistingDirectory(
            this, QCoreApplication::translate("CtStudio", "Select Writable Working Copy Directory"),
            workDirEdit_->text());
        if (!dir.isEmpty()) {
            workDirManuallyEdited_ = true;
            workDirEdit_->setText(QDir::toNativeSeparators(dir));
            runLocalDiagnostics();
        }
    });

    connect(workDirEdit_, &QLineEdit::textEdited, this, [this]() {
        workDirManuallyEdited_ = true;
    });

    connect(workAutoBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const QString cfgText = configDirEdit_->text().trimmed();
        if (cfgText.isEmpty()) return;
        const auto suggested = acq::VarexD4343Adapter::suggestedWorkingDirectory(
            runtime_->defaultWorkBaseRoot(),
            std::filesystem::path(cfgText.toStdWString()));
        workDirManuallyEdited_ = false;
        workDirEdit_->setText(QDir::toNativeSeparators(QString::fromStdWString(suggested.wstring())));
        runLocalDiagnostics();
    });

    connect(realHardwareCheck_, &QCheckBox::toggled, this, [this](bool) {
        runLocalDiagnostics();
        refreshFromRuntime();
    });
    connect(diagnoseBtn_, &QPushButton::clicked, this, [this]() { runLocalDiagnostics(); });

    connect(applyConfigBtn_, &QPushButton::clicked, this, [this]() {
        if (onOpenDeviceManagement) {
            onOpenDeviceManagement(2);
        }
    });

    connect(connectBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto snap = runtime_->d4343().snapshot();
        if (snap.connection == acq::ConnectionState::Disconnected || snap.connection == acq::ConnectionState::Faulted) {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Connecting Varex 4343HE detector..."),
                [rt = runtime_]() { return rt->devices().connectDetector(acq::DetectorId::D4343); },
                QCoreApplication::translate("CtStudio", "Varex 4343HE connected"),
                false,
                true);
        } else {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Disconnecting Varex 4343HE detector..."),
                [rt = runtime_]() { return rt->devices().disconnectDetector(acq::DetectorId::D4343); },
                QCoreApplication::translate("CtStudio", "Varex 4343HE disconnected"),
                false,
                true);
        }
    });

    connect(refreshBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Querying Varex 4343HE device info and modes..."),
            [rt = runtime_]() { return rt->devices().queryDetector(acq::DetectorId::D4343); },
            QCoreApplication::translate("CtStudio", "Varex 4343HE device info refreshed"));
    });

    connect(startOffsetBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto ans = QMessageBox::question(
            this,
            QCoreApplication::translate("CtStudio", "Confirm Dark Field Calibration"),
            QCoreApplication::translate(
                "CtStudio",
                "Confirm that X-ray emission is completely OFF before starting Offset (Dark Field) calibration?\n"
                "Frames to acquire: %1").arg(calFramesSpin_->value()));
        if (ans != QMessageBox::Yes) return;
        const int frames = calFramesSpin_->value();
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Starting Offset (Dark Field) calibration..."),
            [rt = runtime_, frames]() {
                return rt->devices().startDetectorCalibration(acq::DetectorId::D4343, false, frames);
            },
            QCoreApplication::translate("CtStudio", "Offset calibration started"));
    });

    connect(startGainBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto ans = QMessageBox::question(
            this,
            QCoreApplication::translate("CtStudio", "Confirm Interactive Gain Calibration"),
            QCoreApplication::translate(
                "CtStudio",
                "Gain calibration requires two operator-confirmed phases:\n"
                "1. Flat field (X-ray ON when prompted)\n"
                "2. Dark field (X-ray OFF when prompted)\n\n"
                "The detector library does NOT control the X-ray source. Continue?"));
        if (ans != QMessageBox::Yes) return;
        const int frames = calFramesSpin_->value();
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Starting interactive Gain calibration..."),
            [rt = runtime_, frames]() {
                return rt->devices().startDetectorCalibration(acq::DetectorId::D4343, true, frames);
            },
            QCoreApplication::translate("CtStudio", "Gain calibration started; follow stage prompts"));
    });

    connect(cancelCalBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Canceling Varex 4343HE calibration..."),
            [rt = runtime_]() { return rt->devices().cancelDetectorCalibration(acq::DetectorId::D4343); },
            QCoreApplication::translate("CtStudio", "Calibration canceled; verify external X-ray source is OFF"));
    });

    connect(confirmXRayOnBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Confirming X-Ray ON for Flat Field stage..."),
            [rt = runtime_]() { return rt->devices().confirmDetectorCalibrationXRay(acq::DetectorId::D4343, true); },
            QCoreApplication::translate("CtStudio", "Flat Field acquisition stage confirmed"));
    });

    connect(confirmXRayOffBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Confirming X-Ray OFF for Dark Field stage..."),
            [rt = runtime_]() { return rt->devices().confirmDetectorCalibrationXRay(acq::DetectorId::D4343, false); },
            QCoreApplication::translate("CtStudio", "Dark Field acquisition stage confirmed"));
    });

    connect(templateBrowseBtn_, &QPushButton::clicked, this, [this]() {
        const QString dir = QFileDialog::getExistingDirectory(
            this, QCoreApplication::translate("CtStudio", "Select Template Package Directory"),
            templateDirEdit_->text());
        if (!dir.isEmpty()) {
            templateDirEdit_->setText(QDir::toNativeSeparators(dir));
        }
    });

    connect(exportTemplateBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const QString dirText = templateDirEdit_->text().trimmed();
        if (dirText.isEmpty()) {
            if (onStatusFeedback) {
                onStatusFeedback(QCoreApplication::translate("CtStudio", "Enter a new target package directory path for export."), true);
            }
            return;
        }
        const auto kind = static_cast<acq::DetectorTemplateKind>(templateKindCombo_->currentData().toInt());
        const std::filesystem::path pkg(dirText.toStdWString());
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Exporting calibration template package..."),
            [rt = runtime_, kind, pkg]() {
                return rt->devices().exportDetectorTemplate(acq::DetectorId::D4343, kind, pkg);
            },
            QCoreApplication::translate("CtStudio", "Calibration template exported to %1").arg(dirText),
            true);
    });

    connect(importTemplateBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const QString dirText = templateDirEdit_->text().trimmed();
        if (dirText.isEmpty()) {
            if (onStatusFeedback) {
                onStatusFeedback(QCoreApplication::translate("CtStudio", "Select an existing template package directory to import."), true);
            }
            return;
        }
        const auto ans = QMessageBox::question(
            this,
            QCoreApplication::translate("CtStudio", "Confirm Template Import"),
            QCoreApplication::translate(
                "CtStudio",
                "Import %1 from:\n%2\n\nExisting SDK template will be backed up and restored if validation fails. Continue?")
                .arg(templateKindCombo_->currentText(), dirText));
        if (ans != QMessageBox::Yes) return;
        const auto kind = static_cast<acq::DetectorTemplateKind>(templateKindCombo_->currentData().toInt());
        const std::filesystem::path pkg(dirText.toStdWString());
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Validating and importing calibration template package..."),
            [rt = runtime_, kind, pkg]() {
                return rt->devices().importDetectorTemplate(acq::DetectorId::D4343, kind, pkg);
            },
            QCoreApplication::translate("CtStudio", "Calibration template imported and verified"),
            true);
    });

    loadOptionsToUi();
    runLocalDiagnostics();
    refreshFromRuntime();
}

Varex4343Dialog::~Varex4343Dialog() {
    alive_->store(false, std::memory_order_release);
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
}

void Varex4343Dialog::closeEvent(QCloseEvent *event) {
    const bool calActive = runtime_ && runtime_->d4343().snapshot().calibrating;
    if (opInFlight_.load(std::memory_order_acquire) || calActive) {
        const auto ans = QMessageBox::question(
            this,
            QCoreApplication::translate("CtStudio", "4343HE Operation Active"),
            QCoreApplication::translate(
                "CtStudio",
                "A detector calibration or background operation is currently running.\n"
                "Hide this window while the operation continues?"),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);
        if (ans != QMessageBox::Yes) {
            event->ignore();
            return;
        }
    }
    QDialog::closeEvent(event);
}

void Varex4343Dialog::selectTab(int index) {
    if (tabs_ && index >= 0 && index < tabs_->count()) {
        tabs_->setCurrentIndex(index);
    }
}

acq::D4343AdapterOptions Varex4343Dialog::buildOptionsFromUi() const {
    acq::D4343AdapterOptions opts = runtime_ ? runtime_->d4343().options() : acq::D4343AdapterOptions{};
    opts.useRealHardware = realHardwareCheck_->isChecked();
    opts.sdkDirectory = std::filesystem::path(sdkDirEdit_->text().trimmed().toStdWString());
    opts.configDirectory = std::filesystem::path(configDirEdit_->text().trimmed().toStdWString());
    opts.workDirectory = std::filesystem::path(workDirEdit_->text().trimmed().toStdWString());
    opts.connectTimeoutMs = timeoutSpin_->value();
    return opts;
}

void Varex4343Dialog::loadOptionsToUi() {
    if (!runtime_) return;
    const auto opts = runtime_->d4343().options();
    const QSignalBlocker b1(realHardwareCheck_), b2(sdkDirEdit_), b3(configDirEdit_),
        b4(workDirEdit_), b5(timeoutSpin_);
    realHardwareCheck_->setChecked(opts.useRealHardware);
    sdkDirEdit_->setText(QDir::toNativeSeparators(QString::fromStdWString(opts.sdkDirectory.wstring())));
    configDirEdit_->setText(QDir::toNativeSeparators(QString::fromStdWString(opts.configDirectory.wstring())));
    workDirEdit_->setText(QDir::toNativeSeparators(QString::fromStdWString(opts.workDirectory.wstring())));
    timeoutSpin_->setValue(std::clamp(opts.connectTimeoutMs, 1000, 300000));
    workDirManuallyEdited_ = !opts.workDirectory.empty();
}

void Varex4343Dialog::runLocalDiagnostics() {
    const auto report = acq::VarexD4343Adapter::diagnoseOptions(buildOptionsFromUi());
    const int n = static_cast<int>(report.items.size());
    diagTable_->setRowCount(n);
    for (int i = 0; i < n; ++i) {
        const auto &item = report.items[static_cast<std::size_t>(i)];
        const QString status = item.ok
                                   ? (item.warning ? QCoreApplication::translate("CtStudio", "Warning")
                                                   : QCoreApplication::translate("CtStudio", "OK"))
                                   : QCoreApplication::translate("CtStudio", "Error");
        ui::setCellTextIfChanged(diagTable_, i, 0, QString::fromStdString(item.check));
        ui::setCellTextIfChanged(diagTable_, i, 1, status);
        ui::setCellTextIfChanged(diagTable_, i, 2, QString::fromStdString(item.detail));
    }
}

void Varex4343Dialog::appendLogLine(const QString &line) {
    if (!templateLog_) return;
    const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
    templateLog_->appendPlainText(QStringLiteral("[%1] %2").arg(ts, line));
}

void Varex4343Dialog::runAsyncOp(const QString &busyMessage,
                                 std::function<acq::CommandResult()> work,
                                 const QString &successMessage,
                                 bool logToTemplateOutput,
                                 bool refreshDiagnostics) {
    if (!runtime_) return;
    if (opInFlight_.exchange(true, std::memory_order_acq_rel)) {
        if (onStatusFeedback) {
            onStatusFeedback(
                QCoreApplication::translate("CtStudio", "Another Varex 4343HE operation is in progress..."),
                true);
        }
        return;
    }
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    if (onStatusFeedback && !busyMessage.isEmpty()) {
        onStatusFeedback(busyMessage, false);
    }
    if (logToTemplateOutput) {
        appendLogLine(busyMessage);
    }
    refreshFromRuntime();

    auto alive = alive_;
    opWorker_ = std::thread([this, alive, work = std::move(work), successMessage,
                             logToTemplateOutput, refreshDiagnostics]() {
        const auto res = work();
        opInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res, successMessage, logToTemplateOutput, refreshDiagnostics]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    const QString text = res.ok() ? successMessage
                                                  : QString::fromStdString(res.error.message);
                    if (logToTemplateOutput) {
                        appendLogLine(res.ok() ? text : (QStringLiteral("ERROR: ") + text));
                    }
                    if (onStatusFeedback) {
                        onStatusFeedback(text, !res.ok());
                    }
                    if (refreshDiagnostics) runLocalDiagnostics();
                    refreshFromRuntime();
                },
                Qt::QueuedConnection);
        }
    });
}

void Varex4343Dialog::refreshFromRuntime() {
    if (!runtime_) return;
    runtime_->devices().syncDetectorCalibrationLease(acq::DetectorId::D4343);
    const auto snap = runtime_->d4343().snapshot();
    const bool busy = opInFlight_.load(std::memory_order_acquire);
    const bool connected = (snap.connection == acq::ConnectionState::Connected);
    const bool disconnected = snap.connection == acq::ConnectionState::Disconnected || snap.connection == acq::ConnectionState::Faulted;
    const bool faulted = (snap.connection == acq::ConnectionState::Faulted);
    const bool calibrating = snap.calibrating;
    const bool idle = (runtime_->devices().systemState() == acq::SystemState::Idle ||
                       runtime_->devices().systemState() == acq::SystemState::Unconfigured) &&
                      !busy && !snap.acquiring && !calibrating;
    const bool canEngineer = !runtime_->devices().isSessionLocked() &&
                             runtime_->devices().currentRole() != acq::UserRole::Operator;

    // Hero Header Bar
    ui::setPropertyIfChanged(
        heroBar_, "heroState",
        faulted ? QStringLiteral("fault")
                : (calibrating ? QStringLiteral("warn")
                               : (connected ? QStringLiteral("ready") : QStringLiteral("warn"))));
    ui::setPropertyIfChanged(
        led_, "status",
        faulted ? QStringLiteral("fault")
                : (connected ? QStringLiteral("ready") : QStringLiteral("demo")));

    ui::setTextIfChanged(
        modeChip_,
        snap.identity.simulated ? QCoreApplication::translate("CtStudio", "Simulated")
                                : QCoreApplication::translate("CtStudio", "Hardware"));
    ui::setPropertyIfChanged(modeChip_, "chipState",
                             snap.identity.simulated ? QStringLiteral("warn") : QStringLiteral("active"));

    if (faulted) {
        ui::setTextIfChanged(stateChip_, QCoreApplication::translate("CtStudio", "Faulted"));
        ui::setPropertyIfChanged(stateChip_, "chipState", QStringLiteral("fault"));
    } else if (calibrating) {
        ui::setTextIfChanged(stateChip_, QCoreApplication::translate("CtStudio", "Calibrating"));
        ui::setPropertyIfChanged(stateChip_, "chipState", QStringLiteral("warn"));
    } else if (snap.acquiring) {
        ui::setTextIfChanged(stateChip_, QCoreApplication::translate("CtStudio", "Acquiring"));
        ui::setPropertyIfChanged(stateChip_, "chipState", QStringLiteral("active"));
    } else if (connected) {
        ui::setTextIfChanged(stateChip_, QCoreApplication::translate("CtStudio", "Connected"));
        ui::setPropertyIfChanged(stateChip_, "chipState", QStringLiteral("ok"));
    } else {
        ui::setTextIfChanged(stateChip_, QCoreApplication::translate("CtStudio", "Disconnected"));
        ui::setPropertyIfChanged(stateChip_, "chipState", QStringLiteral("neutral"));
    }

    const QString snText = snap.identity.serialNumber.empty()
                               ? QCoreApplication::translate("CtStudio", "No Identity")
                               : QString::fromStdString(snap.identity.serialNumber);
    const QString fullSdk = QString::fromStdString(snap.identity.sdkOrFirmwareVersion);
    QString shortSdk = fullSdk;
    const int semiIdx = shortSdk.indexOf(QLatin1Char(';'));
    if (semiIdx > 0) {
        shortSdk = shortSdk.left(semiIdx).trimmed() + QCoreApplication::translate("CtStudio", " (+more)");
    }
    if (shortSdk.size() > 64) {
        shortSdk = shortSdk.left(61) + QStringLiteral("...");
    }
    ui::setTextIfChanged(
        heroMetaLabel_,
        QStringLiteral("SN: %1  ·  SDK: %2")
            .arg(snText, shortSdk.isEmpty() ? QStringLiteral("—") : shortSdk));
    ui::setToolTipIfChanged(heroMetaLabel_, fullSdk);

    ui::setTextIfChanged(
        connectBtn_,
        disconnected ? QCoreApplication::translate("CtStudio", "Connect")
                     : QCoreApplication::translate("CtStudio", "Disconnect"));
    ui::setPropertyIfChanged(connectBtn_, "variant",
                             disconnected ? QStringLiteral("primary") : QStringLiteral("secondary"));
    IconManager::instance().bindDynamic(
        connectBtn_, disconnected ? QString() : QStringLiteral("plug_disconnected"), 16);
    ui::setEnabledIfChanged(connectBtn_, !busy && !snap.acquiring && !calibrating);
    ui::setEnabledIfChanged(refreshBtn_, !busy && connected && !snap.acquiring && !calibrating);

    // Tab 0: Read-only deployment summary (centralized editing lives in Device Management Center)
    loadOptionsToUi();
    ui::setPropertyIfChanged(editLockCallout_, "calloutState", QStringLiteral("ok"));
    ui::setTextIfChanged(
        editLockHint_,
        QCoreApplication::translate(
            "CtStudio",
            "Deployment configuration is managed centrally in Device Management Center (read-only view here)."));

    ui::setEnabledIfChanged(realHardwareCheck_, false);
    ui::setEnabledIfChanged(sdkDirEdit_, false);
    ui::setEnabledIfChanged(sdkBrowseBtn_, false);
    ui::setEnabledIfChanged(sdkDetectBtn_, false);
    ui::setEnabledIfChanged(configDirEdit_, false);
    ui::setEnabledIfChanged(configBrowseBtn_, false);
    ui::setEnabledIfChanged(workDirEdit_, false);
    ui::setEnabledIfChanged(workBrowseBtn_, false);
    ui::setEnabledIfChanged(workAutoBtn_, false);
    ui::setEnabledIfChanged(timeoutSpin_, false);
    ui::setEnabledIfChanged(applyConfigBtn_, static_cast<bool>(onOpenDeviceManagement));

    // Modes table (revision-gated)
    if (lastModesRevision_ != snap.contextRevision ||
        modesTable_->rowCount() != static_cast<int>(snap.capabilities.modes.size())) {
        lastModesRevision_ = snap.contextRevision;
        const int n = static_cast<int>(snap.capabilities.modes.size());
        modesTable_->setRowCount(n);
        for (int i = 0; i < n; ++i) {
            const auto &m = snap.capabilities.modes[static_cast<std::size_t>(i)];
            ui::setCellTextIfChanged(modesTable_, i, 0, QString::number(m.modeId));
            ui::setCellTextIfChanged(modesTable_, i, 1, QString::fromStdString(m.name));
            ui::setCellTextIfChanged(modesTable_, i, 2, QStringLiteral("%1 × %2").arg(m.width).arg(m.height));
            ui::setCellTextIfChanged(modesTable_, i, 3, QStringLiteral("%1×%2").arg(m.binX).arg(m.binY));
            ui::setCellTextIfChanged(modesTable_, i, 4, QString::number(m.validBits));
            ui::setCellTextIfChanged(modesTable_, i, 5,
                                     m.analogGain > 0.0 ? QString::number(m.analogGain, 'f', 2)
                                                        : QStringLiteral("—"));
            ui::setCellTextIfChanged(modesTable_, i, 6,
                                     QStringLiteral("%1 / %2")
                                         .arg(m.nominalRateHz, 0, 'f', 1)
                                         .arg(m.maxRateHz, 0, 'f', 1));
            ui::setCellTextIfChanged(modesTable_, i, 7, friendlyTriggerList(m.supportedTriggers));
        }
    }

    // Tab 1 KPI Tiles
    QString modeRes = QStringLiteral("—");
    for (const auto &m : snap.capabilities.modes) {
        if (m.modeId == snap.selectedModeId) {
            modeRes = QStringLiteral("%1×%2 · %3 Hz").arg(m.width).arg(m.height).arg(snap.activeConfig.rateHz, 0, 'f', 1);
            break;
        }
    }
    ui::setTextIfChanged(calModeVal_, connected ? QCoreApplication::translate("CtStudio", "Mode %1").arg(snap.selectedModeId)
                                                : QCoreApplication::translate("CtStudio", "Offline"));
    ui::setTextIfChanged(calModeSub_, connected ? modeRes : QCoreApplication::translate("CtStudio", "Connect detector"));
    ui::setPropertyIfChanged(calModeTile_, "tileState", connected ? QStringLiteral("ok") : QString());

    ui::setTextIfChanged(calStatusVal_,
                         snap.calibrationInfo.available
                             ? QCoreApplication::translate("CtStudio", "Available")
                             : QCoreApplication::translate("CtStudio", "Unavailable"));
    ui::setTextIfChanged(calStatusSub_, QCoreApplication::translate("CtStudio", "VCP code %1").arg(snap.calibrationInfo.nativeCode));
    ui::setPropertyIfChanged(calStatusTile_, "tileState",
                             snap.calibrationInfo.available ? QStringLiteral("ok") : QStringLiteral("warn"));

    ui::setTextIfChanged(calOffsetVal_,
                         snap.calibrationInfo.available
                             ? QString::number(snap.calibrationInfo.offsetMedian, 'f', 1)
                             : QStringLiteral("—"));
    ui::setTextIfChanged(calOffsetSub_, QCoreApplication::translate("CtStudio", "ADU (Dark Map)"));

    ui::setTextIfChanged(calGainVal_,
                         snap.calibrationInfo.available
                             ? QString::number(snap.calibrationInfo.gainMedian, 'f', 1)
                             : QStringLiteral("—"));
    ui::setTextIfChanged(calGainSub_,
                         snap.calibrationInfo.available
                             ? QCoreApplication::translate("CtStudio", "TS: %1").arg(snap.calibrationInfo.vendorTimestamp)
                             : QCoreApplication::translate("CtStudio", "No gain map"));

    // 3-Step Visual Calibration Strip
    const auto &cp = snap.calibrationProgress;
    QString s1 = QStringLiteral("pending");
    QString s2 = QStringLiteral("pending");
    QString s3 = QStringLiteral("pending");
    if (cp.stage == acq::DetectorCalibrationStage::Preparing) {
        s1 = QStringLiteral("active");
    } else if (cp.stage == acq::DetectorCalibrationStage::AwaitingXRayOn ||
               cp.stage == acq::DetectorCalibrationStage::FlatField ||
               cp.stage == acq::DetectorCalibrationStage::AwaitingXRayOff ||
               cp.stage == acq::DetectorCalibrationStage::DarkField) {
        s1 = QStringLiteral("done");
        s2 = QStringLiteral("active");
    } else if (cp.stage == acq::DetectorCalibrationStage::Completed) {
        s1 = QStringLiteral("done");
        s2 = QStringLiteral("done");
        s3 = QStringLiteral("done");
    }
    ui::setPropertyIfChanged(stepPill1_, "stepState", s1);
    ui::setPropertyIfChanged(stepPill2_, "stepState", s2);
    ui::setPropertyIfChanged(stepPill3_, "stepState", s3);

    ui::setTextIfChanged(
        calStageLabel_,
        QCoreApplication::translate("CtStudio", "%1  (%2 / %3 frames)")
            .arg(friendlyCalibrationStage(cp.stage))
            .arg(cp.completedFrames)
            .arg(cp.totalFrames));
    const int pct = (cp.totalFrames > 0)
                        ? std::clamp((cp.completedFrames * 100) / cp.totalFrames, 0, 100)
                        : (cp.stage == acq::DetectorCalibrationStage::Completed ? 100 : 0);
    if (calProgressBar_->value() != pct) {
        calProgressBar_->setValue(pct);
    }

    QString guideTxt;
    QString guideState = QStringLiteral("ok");
    if (cp.stage == acq::DetectorCalibrationStage::AwaitingXRayOn) {
        guideState = QStringLiteral("warn");
        guideTxt = QCoreApplication::translate("CtStudio", "Turn X-ray ON manually via S300 Center, wait for stable kV/µA, then click \"Confirm X-Ray ON\".");
    } else if (cp.stage == acq::DetectorCalibrationStage::AwaitingXRayOff) {
        guideState = QStringLiteral("warn");
        guideTxt = QCoreApplication::translate("CtStudio", "Turn X-ray OFF immediately, verify 0 kV / beam off, then click \"Confirm X-Ray OFF\".");
    } else if (cp.stage == acq::DetectorCalibrationStage::Failed) {
        guideState = QStringLiteral("fault");
        guideTxt = snap.lastError.ok()
                       ? QCoreApplication::translate("CtStudio", "Calibration failed; verify X-ray source is OFF before retrying.")
                       : QString::fromStdString(snap.lastError.message);
    } else if (calibrating) {
        guideState = QStringLiteral("ok");
        guideTxt = QCoreApplication::translate("CtStudio", "Acquiring calibration frames; keep beam and detector geometry stationary.");
    } else {
        guideState = connected ? QStringLiteral("ok") : QStringLiteral("warn");
        guideTxt = connected
                       ? QCoreApplication::translate("CtStudio", "Ready for calibration. Select frames per stage and start Offset or Interactive Gain.")
                       : QCoreApplication::translate("CtStudio", "Connect Varex 4343HE before starting hardware calibration.");
    }
    ui::setTextIfChanged(calGuidanceLabel_, guideTxt);
    ui::setPropertyIfChanged(calCallout_, "calloutState", guideState);

    const bool canStartCal = connected && idle && canEngineer;
    ui::setEnabledIfChanged(calFramesSpin_, canStartCal);
    ui::setEnabledIfChanged(startOffsetBtn_, canStartCal);
    ui::setEnabledIfChanged(startGainBtn_, canStartCal);
    ui::setEnabledIfChanged(cancelCalBtn_, calibrating && !busy);
    ui::setEnabledIfChanged(confirmXRayOnBtn_,
                            calibrating && canEngineer && !busy &&
                                cp.stage == acq::DetectorCalibrationStage::AwaitingXRayOn);
    ui::setEnabledIfChanged(confirmXRayOffBtn_,
                            calibrating && canEngineer && !busy &&
                                cp.stage == acq::DetectorCalibrationStage::AwaitingXRayOff);

    // Tab 2: Templates
    const bool canTemplate = connected && idle && canEngineer;
    ui::setEnabledIfChanged(templateKindCombo_, canTemplate);
    ui::setEnabledIfChanged(templateDirEdit_, canTemplate);
    ui::setEnabledIfChanged(templateBrowseBtn_, canTemplate);
    ui::setEnabledIfChanged(exportTemplateBtn_, canTemplate);
    ui::setEnabledIfChanged(importTemplateBtn_, canTemplate);
}

} // namespace ct
