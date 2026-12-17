#include "ui/dialogs/XRayWorXDialog.h"
#include "ui/components/StatusPanelsInternal.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDoubleSpinBox>
#include <QFormLayout>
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

namespace ct {
namespace {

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

QString friendlyTubeState(acq::SourceTubeState state) {
    switch (state) {
    case acq::SourceTubeState::NotConnected:
        return QCoreApplication::translate("CtStudio", "Not Connected");
    case acq::SourceTubeState::Init:
        return QCoreApplication::translate("CtStudio", "Initializing");
    case acq::SourceTubeState::WaitingForHardware:
        return QCoreApplication::translate("CtStudio", "Waiting for Hardware");
    case acq::SourceTubeState::PreOperational:
        return QCoreApplication::translate("CtStudio", "Pre-Operational");
    case acq::SourceTubeState::Operational:
        return QCoreApplication::translate("CtStudio", "Operational");
    case acq::SourceTubeState::ProcessingAutoFunc:
        return QCoreApplication::translate("CtStudio", "Running Maintenance");
    case acq::SourceTubeState::LimitedOpNoFilAdj:
        return QCoreApplication::translate("CtStudio", "Limited (No Fil. Adj.)");
    case acq::SourceTubeState::LimitedOpFilAdj:
        return QCoreApplication::translate("CtStudio", "Limited (Fil. Adj. Needed)");
    case acq::SourceTubeState::WaitingForCentering:
        return QCoreApplication::translate("CtStudio", "Waiting for Centering");
    case acq::SourceTubeState::WaitingForStartUp:
        return QCoreApplication::translate("CtStudio", "Waiting for StartUp");
    case acq::SourceTubeState::Error:
        return QCoreApplication::translate("CtStudio", "Error");
    }
    return QCoreApplication::translate("CtStudio", "Unknown");
}

QString friendlyActionInfo(acq::SourceActionInfo info) {
    switch (info) {
    case acq::SourceActionInfo::Ok:
        return QCoreApplication::translate("CtStudio", "No Action Needed");
    case acq::SourceActionInfo::Recommended:
        return QCoreApplication::translate("CtStudio", "Recommended");
    case acq::SourceActionInfo::Required:
        return QCoreApplication::translate("CtStudio", "Required");
    }
    return QCoreApplication::translate("CtStudio", "Unknown");
}

QString shortAccess(acq::SourceAccessState a) {
    switch (a) {
    case acq::SourceAccessState::ReadWrite: return QStringLiteral("RW");
    case acq::SourceAccessState::ReadOnly: return QStringLiteral("RO");
    case acq::SourceAccessState::Denied: return QCoreApplication::translate("CtStudio", "Denied");
    case acq::SourceAccessState::NotSupported: return QStringLiteral("N/A");
    }
    return QStringLiteral("—");
}

QString friendlyMaintKind(acq::SourceMaintenanceKind kind) {
    switch (kind) {
    case acq::SourceMaintenanceKind::StartUp:
        return QCoreApplication::translate("CtStudio", "StartUp (Warmup)");
    case acq::SourceMaintenanceKind::Refresh:
        return QCoreApplication::translate("CtStudio", "Refresh");
    case acq::SourceMaintenanceKind::SmartRefresh:
        return QCoreApplication::translate("CtStudio", "SmartRefresh (+10 kV)");
    case acq::SourceMaintenanceKind::FilamentAdjust:
        return QCoreApplication::translate("CtStudio", "Filament Adjust");
    case acq::SourceMaintenanceKind::CenterActive:
        return QCoreApplication::translate("CtStudio", "Center Active");
    case acq::SourceMaintenanceKind::CenterAll:
        return QCoreApplication::translate("CtStudio", "Center All");
    }
    return QCoreApplication::translate("CtStudio", "StartUp (Warmup)");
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

} // namespace

XRayWorXDialog::XRayWorXDialog(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QDialog(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("XRayWorXDialog"));
    setWindowTitle(QCoreApplication::translate("CtStudio", "X-RAY WorX S300 Source Center"));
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
        QCoreApplication::translate("CtStudio", "X-RAY WorX S300"), heroBar_);
    titleLbl->setObjectName(QStringLiteral("DeviceHeroTitle"));
    modeChip_ = new QLabel(heroBar_);
    modeChip_->setObjectName(QStringLiteral("StatusChip"));
    accessChip_ = new QLabel(heroBar_);
    accessChip_->setObjectName(QStringLiteral("StatusChip"));
    beamHeroChip_ = new QLabel(heroBar_);
    beamHeroChip_->setObjectName(QStringLiteral("StatusChip"));

    refreshBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Refresh"), heroBar_);
    IconManager::instance().bind(refreshBtn_, QStringLiteral("arrow_sync"), 16);
    refreshBtn_->setProperty("variant", QStringLiteral("secondary"));
    connectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Connect"), heroBar_);
    connectBtn_->setProperty("variant", QStringLiteral("primary"));
    headerBeamOffBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "X-Ray Off Now"), heroBar_);
    ui::styleStopButton(headerBeamOffBtn_);

    topRow->addWidget(led_, 0, Qt::AlignVCenter);
    topRow->addWidget(titleLbl, 0, Qt::AlignVCenter);
    topRow->addWidget(modeChip_, 0, Qt::AlignVCenter);
    topRow->addWidget(accessChip_, 0, Qt::AlignVCenter);
    topRow->addWidget(beamHeroChip_, 0, Qt::AlignVCenter);
    topRow->addStretch(1);
    topRow->addWidget(refreshBtn_);
    topRow->addWidget(connectBtn_);
    topRow->addWidget(headerBeamOffBtn_);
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
    cfgOuter->setSpacing(10);

    auto *cfgHead = new QHBoxLayout;
    auto *cfgTitle = new QLabel(QCoreApplication::translate("CtStudio", "Deployment Configuration"), cfgCard);
    cfgTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    realComCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Use real X-RAY WorX S300 hardware (X-COM)"),
        cfgCard);
    cfgHead->addWidget(cfgTitle);
    cfgHead->addStretch(1);
    cfgHead->addWidget(realComCheck_);
    cfgOuter->addLayout(cfgHead);

    auto *cfgGrid = new QGridLayout;
    cfgGrid->setContentsMargins(0, 0, 0, 0);
    cfgGrid->setHorizontalSpacing(12);
    cfgGrid->setVerticalSpacing(8);

    auto *ipLbl = new QLabel(QCoreApplication::translate("CtStudio", "PLC IP Address"), cfgCard);
    ipLbl->setObjectName(QStringLiteral("PanelField"));
    auto *ipWrap = new QWidget(cfgCard);
    auto *ipRow = new QHBoxLayout(ipWrap);
    ipRow->setContentsMargins(0, 0, 0, 0);
    ipRow->setSpacing(6);
    plcIpEdit_ = new QLineEdit(ipWrap);
    plcIpEdit_->setPlaceholderText(QStringLiteral("192.168.26.250"));
    detectIpBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Detect IP"), ipWrap);
    detectIpBtn_->setProperty("variant", QStringLiteral("secondary"));
    ipRow->addWidget(plcIpEdit_, 1);
    ipRow->addWidget(detectIpBtn_);

    auto *progLbl = new QLabel(QCoreApplication::translate("CtStudio", "COM ProgID"), cfgCard);
    progLbl->setObjectName(QStringLiteral("PanelField"));
    progIdEdit_ = new QLineEdit(cfgCard);
    progIdEdit_->setPlaceholderText(QStringLiteral("XRAYWorXBaseCOM.TubeLoaderCOM"));

    cfgGrid->addWidget(ipLbl, 0, 0);
    cfgGrid->addWidget(ipWrap, 0, 1);
    cfgGrid->addWidget(progLbl, 0, 2);
    cfgGrid->addWidget(progIdEdit_, 0, 3);

    auto *toLbl = new QLabel(QCoreApplication::translate("CtStudio", "Timeouts"), cfgCard);
    toLbl->setObjectName(QStringLiteral("PanelField"));
    auto *toWrap = new QWidget(cfgCard);
    auto *toRow = new QHBoxLayout(toWrap);
    toRow->setContentsMargins(0, 0, 0, 0);
    toRow->setSpacing(8);
    connectTimeoutSpin_ = new QSpinBox(toWrap);
    connectTimeoutSpin_->setRange(1000, 300000);
    connectTimeoutSpin_->setSingleStep(1000);
    connectTimeoutSpin_->setSuffix(QStringLiteral(" ms"));
    connectTimeoutSpin_->setMaximumWidth(120);
    commandTimeoutSpin_ = new QSpinBox(toWrap);
    commandTimeoutSpin_->setRange(500, 120000);
    commandTimeoutSpin_->setSingleStep(500);
    commandTimeoutSpin_->setSuffix(QStringLiteral(" ms"));
    commandTimeoutSpin_->setMaximumWidth(120);
    maintTimeoutSpin_ = new QSpinBox(toWrap);
    maintTimeoutSpin_->setRange(1000, 3600000);
    maintTimeoutSpin_->setSingleStep(5000);
    maintTimeoutSpin_->setSuffix(QStringLiteral(" ms"));
    maintTimeoutSpin_->setMaximumWidth(130);
    toRow->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Connect"), toWrap));
    toRow->addWidget(connectTimeoutSpin_);
    toRow->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Command"), toWrap));
    toRow->addWidget(commandTimeoutSpin_);
    toRow->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Maint."), toWrap));
    toRow->addWidget(maintTimeoutSpin_);
    toRow->addStretch(1);

    cfgGrid->addWidget(toLbl, 1, 0);
    cfgGrid->addWidget(toWrap, 1, 1, 1, 3);
    cfgGrid->setColumnStretch(1, 1);
    cfgGrid->setColumnStretch(3, 1);
    cfgOuter->addLayout(cfgGrid);

    tubeInterlockOptInCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Trust tube PLC hardware interlock loop without separate SafetyIO (Engineer/Admin opt-in)"),
        cfgCard);
    cfgOuter->addWidget(tubeInterlockOptInCheck_);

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
    applyConfigBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply && Save"), editLockCallout_);
    applyConfigBtn_->setProperty("variant", QStringLiteral("primary"));
    lockRow->addWidget(editLockHint_, 1);
    lockRow->addWidget(diagnoseBtn_);
    lockRow->addWidget(applyConfigBtn_);
    cfgOuter->addWidget(editLockCallout_);
    connLayout->addWidget(cfgCard);

    auto *diagCard = new QFrame(connTab);
    diagCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *diagCol = new QVBoxLayout(diagCard);
    diagCol->setContentsMargins(14, 12, 14, 12);
    diagCol->setSpacing(8);
    auto *diagTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "Local COM & Configuration Diagnostics (Read-Only)"),
        diagCard);
    diagTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    diagCol->addWidget(diagTitle);

    diagTable_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "Check"),
         QCoreApplication::translate("CtStudio", "Status"),
         QCoreApplication::translate("CtStudio", "Details")},
        diagCard);
    diagTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    diagTable_->horizontalHeader()->setStretchLastSection(true);
    diagTable_->setMinimumHeight(150);
    detail::panels::bindScaledTableColumns(diagTable_, {190, 90}, this);
    diagCol->addWidget(diagTable_, 1);
    connLayout->addWidget(diagCard, 1);

    tabs_->addTab(connTab, QCoreApplication::translate("CtStudio", "Connection && Diagnostics"));

    // =========================================================================
    // Tab 1: Telemetry & Control (KPI Metric Dashboard + Split Controls)
    // =========================================================================
    auto *ctrlTab = new QWidget(tabs_);
    auto *ctrlLayout = new QVBoxLayout(ctrlTab);
    ui::bindStandardLayout(ctrlLayout);
    ctrlLayout->setSpacing(10);

    // 4-Column KPI Telemetry Strip
    auto *kpiRow = new QHBoxLayout;
    kpiRow->setContentsMargins(0, 0, 0, 0);
    kpiRow->setSpacing(10);
    hvTile_ = makeMetricTile(QCoreApplication::translate("CtStudio", "High Voltage"), &hvValue_, &hvSub_, ctrlTab);
    curTile_ = makeMetricTile(QCoreApplication::translate("CtStudio", "Tube Current"), &curValue_, &curSub_, ctrlTab);
    pwrTile_ = makeMetricTile(QCoreApplication::translate("CtStudio", "Target Power"), &pwrValue_, &pwrSub_, ctrlTab);
    stateTile_ = makeMetricTile(QCoreApplication::translate("CtStudio", "Beam & Tube State"), &stateValue_, &stateSub_, ctrlTab);
    kpiRow->addWidget(hvTile_, 1);
    kpiRow->addWidget(curTile_, 1);
    kpiRow->addWidget(pwrTile_, 1);
    kpiRow->addWidget(stateTile_, 1);
    ctrlLayout->addLayout(kpiRow);

    // Compact Subsystem Health Bar (single scannable strip of semantic chips)
    auto *healthCard = new QFrame(ctrlTab);
    healthCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *healthRow = new QHBoxLayout(healthCard);
    healthRow->setContentsMargins(12, 8, 12, 8);
    healthRow->setSpacing(8);
    auto *healthLbl = new QLabel(QCoreApplication::translate("CtStudio", "Subsystems"), healthCard);
    healthLbl->setObjectName(QStringLiteral("SectionHeading"));
    interlockChip_ = new QLabel(healthCard);
    interlockChip_->setObjectName(QStringLiteral("StatusChip"));
    vacuumChip_ = new QLabel(healthCard);
    vacuumChip_->setObjectName(QStringLiteral("StatusChip"));
    coolingChip_ = new QLabel(healthCard);
    coolingChip_->setObjectName(QStringLiteral("StatusChip"));
    flashoverChip_ = new QLabel(healthCard);
    flashoverChip_->setObjectName(QStringLiteral("StatusChip"));
    accessDetailChip_ = new QLabel(healthCard);
    accessDetailChip_->setObjectName(QStringLiteral("StatusChip"));
    healthRow->addWidget(healthLbl);
    healthRow->addWidget(interlockChip_);
    healthRow->addWidget(vacuumChip_);
    healthRow->addWidget(coolingChip_);
    healthRow->addWidget(flashoverChip_);
    healthRow->addStretch(1);
    healthRow->addWidget(accessDetailChip_);
    ctrlLayout->addWidget(healthCard);

    // Split Row: Left = Demand Setpoints (58%), Right = Manual Beam & Safety (42%)
    auto *splitRow = new QHBoxLayout;
    splitRow->setContentsMargins(0, 0, 0, 0);
    splitRow->setSpacing(10);

    auto *paramCard = new QFrame(ctrlTab);
    paramCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *paramCol = new QVBoxLayout(paramCard);
    paramCol->setContentsMargins(14, 12, 14, 12);
    paramCol->setSpacing(10);

    auto *paramHead = new QHBoxLayout;
    auto *paramTitle = new QLabel(QCoreApplication::translate("CtStudio", "Demand Setpoints"), paramCard);
    paramTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    envelopeLabel_ = new QLabel(QStringLiteral("—"), paramCard);
    envelopeLabel_->setObjectName(QStringLiteral("PanelNote"));
    paramHead->addWidget(paramTitle);
    paramHead->addStretch(1);
    paramHead->addWidget(envelopeLabel_);
    paramCol->addLayout(paramHead);

    auto *modeRow = new QHBoxLayout;
    modeRow->setSpacing(10);
    auto *modeLbl = new QLabel(QCoreApplication::translate("CtStudio", "Output Control Mode"), paramCard);
    modeLbl->setObjectName(QStringLiteral("PanelField"));
    controlModeCombo_ = new QComboBox(paramCard);
    detail::panels::configureFlexibleCombo(controlModeCombo_);
    controlModeCombo_->addItem(QCoreApplication::translate("CtStudio", "Target Current (µA)"),
                               static_cast<int>(acq::SourceOutControlMode::TargetCurrent));
    controlModeCombo_->addItem(QCoreApplication::translate("CtStudio", "Target Power (W)"),
                               static_cast<int>(acq::SourceOutControlMode::TargetPower));
    controlModeCombo_->addItem(QCoreApplication::translate("CtStudio", "Emission Current (µA)"),
                               static_cast<int>(acq::SourceOutControlMode::EmissionCurrent));
    modeRow->addWidget(modeLbl);
    modeRow->addWidget(controlModeCombo_, 1);
    paramCol->addLayout(modeRow);

    auto *spinGrid = new QGridLayout;
    spinGrid->setContentsMargins(0, 0, 0, 0);
    spinGrid->setHorizontalSpacing(10);
    spinGrid->setVerticalSpacing(4);
    kvSpin_ = new QDoubleSpinBox(paramCard);
    kvSpin_->setRange(20.0, 300.0);
    kvSpin_->setDecimals(1);
    kvSpin_->setSuffix(QStringLiteral(" kV"));
    kvSpin_->setValue(120.0);
    uaSpin_ = new QDoubleSpinBox(paramCard);
    uaSpin_->setRange(5.0, 1000.0);
    uaSpin_->setDecimals(1);
    uaSpin_->setSuffix(QStringLiteral(" µA"));
    uaSpin_->setValue(150.0);
    powerSpin_ = new QDoubleSpinBox(paramCard);
    powerSpin_->setRange(0.5, 300.0);
    powerSpin_->setDecimals(1);
    powerSpin_->setSuffix(QStringLiteral(" W"));
    powerSpin_->setValue(18.0);
    powerSpin_->setEnabled(false);

    auto *kvLbl = new QLabel(QCoreApplication::translate("CtStudio", "Voltage"), paramCard);
    kvLbl->setObjectName(QStringLiteral("PanelField"));
    auto *uaLbl = new QLabel(QCoreApplication::translate("CtStudio", "Current"), paramCard);
    uaLbl->setObjectName(QStringLiteral("PanelField"));
    auto *pwLbl = new QLabel(QCoreApplication::translate("CtStudio", "Power"), paramCard);
    pwLbl->setObjectName(QStringLiteral("PanelField"));
    spinGrid->addWidget(kvLbl, 0, 0);
    spinGrid->addWidget(uaLbl, 0, 1);
    spinGrid->addWidget(pwLbl, 0, 2);
    spinGrid->addWidget(kvSpin_, 1, 0);
    spinGrid->addWidget(uaSpin_, 1, 1);
    spinGrid->addWidget(powerSpin_, 1, 2);
    spinGrid->setColumnStretch(0, 1);
    spinGrid->setColumnStretch(1, 1);
    spinGrid->setColumnStretch(2, 1);
    paramCol->addLayout(spinGrid);

    paramCol->addStretch(1);
    auto *paramBtns = new QHBoxLayout;
    paramBtns->setSpacing(8);
    applyParamsBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply Parameters"), paramCard);
    applyParamsBtn_->setProperty("variant", QStringLiteral("primary"));
    syncParamsBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Sync from PLC"), paramCard);
    syncParamsBtn_->setProperty("variant", QStringLiteral("secondary"));
    paramBtns->addWidget(applyParamsBtn_);
    paramBtns->addWidget(syncParamsBtn_);
    paramBtns->addStretch(1);
    paramCol->addLayout(paramBtns);

    auto *emitCard = new QFrame(ctrlTab);
    emitCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *emitCol = new QVBoxLayout(emitCard);
    emitCol->setContentsMargins(14, 12, 14, 12);
    emitCol->setSpacing(10);

    auto *emitTitle = new QLabel(QCoreApplication::translate("CtStudio", "Manual Beam & Safety"), emitCard);
    emitTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    emitCol->addWidget(emitTitle);

    emissionCallout_ = new QFrame(emitCard);
    emissionCallout_->setObjectName(QStringLiteral("DeviceCallout"));
    auto *callLay = new QVBoxLayout(emissionCallout_);
    callLay->setContentsMargins(10, 8, 10, 8);
    emissionGateNote_ = new QLabel(emissionCallout_);
    emissionGateNote_->setObjectName(QStringLiteral("PanelNote"));
    emissionGateNote_->setWordWrap(true);
    callLay->addWidget(emissionGateNote_);
    emitCol->addWidget(emissionCallout_);

    emitCol->addStretch(1);
    auto *emitBtns1 = new QHBoxLayout;
    emitBtns1->setSpacing(8);
    manualBeamOnBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Manual X-Ray ON"), emitCard);
    IconManager::instance().bind(manualBeamOnBtn_, QStringLiteral("flash"), 16);
    manualBeamOnBtn_->setProperty("variant", QStringLiteral("secondary"));
    manualBeamOffBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Emergency X-Ray OFF"), emitCard);
    ui::styleStopButton(manualBeamOffBtn_);
    emitBtns1->addWidget(manualBeamOnBtn_, 1);
    emitBtns1->addWidget(manualBeamOffBtn_, 1);
    emitCol->addLayout(emitBtns1);

    faultResetBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Reset Hardware Fault"), emitCard);
    faultResetBtn_->setProperty("variant", QStringLiteral("secondary"));
    emitCol->addWidget(faultResetBtn_);

    splitRow->addWidget(paramCard, 6);
    splitRow->addWidget(emitCard, 4);
    ctrlLayout->addLayout(splitRow, 1);

    tabs_->addTab(ctrlTab, QCoreApplication::translate("CtStudio", "Telemetry && Control"));

    // =========================================================================
    // Tab 2: Maintenance & Safety
    // =========================================================================
    auto *maintTab = new QWidget(tabs_);
    auto *maintLayout = new QVBoxLayout(maintTab);
    ui::bindStandardLayout(maintLayout);
    maintLayout->setSpacing(10);

    auto *recCard = new QFrame(maintTab);
    recCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *recCol = new QVBoxLayout(recCard);
    recCol->setContentsMargins(14, 12, 14, 12);
    recCol->setSpacing(8);
    auto *recTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "PLC Auto-Function Status"), recCard);
    recTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    recCol->addWidget(recTitle);

    actionsTable_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "Routine"),
         QCoreApplication::translate("CtStudio", "PLC Status"),
         QCoreApplication::translate("CtStudio", "Capability")},
        recCard);
    actionsTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    actionsTable_->horizontalHeader()->setStretchLastSection(true);
    actionsTable_->setFixedHeight(192);
    detail::panels::bindScaledTableColumns(actionsTable_, {210, 160}, this);
    recCol->addWidget(actionsTable_);
    maintLayout->addWidget(recCard);

    auto *maintCard = new QFrame(maintTab);
    maintCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *maintCol = new QVBoxLayout(maintCard);
    maintCol->setContentsMargins(14, 12, 14, 12);
    maintCol->setSpacing(8);

    auto *maintTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "Maintenance Execution"), maintCard);
    maintTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    maintCol->addWidget(maintTitle);

    auto *ctrlRow = new QHBoxLayout;
    ctrlRow->setSpacing(8);
    maintKindCombo_ = new QComboBox(maintCard);
    detail::panels::configureFlexibleCombo(maintKindCombo_);
    maintKindCombo_->addItem(friendlyMaintKind(acq::SourceMaintenanceKind::StartUp),
                             static_cast<int>(acq::SourceMaintenanceKind::StartUp));
    maintKindCombo_->addItem(friendlyMaintKind(acq::SourceMaintenanceKind::Refresh),
                             static_cast<int>(acq::SourceMaintenanceKind::Refresh));
    maintKindCombo_->addItem(friendlyMaintKind(acq::SourceMaintenanceKind::SmartRefresh),
                             static_cast<int>(acq::SourceMaintenanceKind::SmartRefresh));
    maintKindCombo_->addItem(friendlyMaintKind(acq::SourceMaintenanceKind::FilamentAdjust),
                             static_cast<int>(acq::SourceMaintenanceKind::FilamentAdjust));
    maintKindCombo_->addItem(friendlyMaintKind(acq::SourceMaintenanceKind::CenterActive),
                             static_cast<int>(acq::SourceMaintenanceKind::CenterActive));
    maintKindCombo_->addItem(friendlyMaintKind(acq::SourceMaintenanceKind::CenterAll),
                             static_cast<int>(acq::SourceMaintenanceKind::CenterAll));
    limitedKvCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Limit kV"), maintCard);
    limitedKvSpin_ = new QDoubleSpinBox(maintCard);
    limitedKvSpin_->setRange(20.0, 300.0);
    limitedKvSpin_->setDecimals(1);
    limitedKvSpin_->setSuffix(QStringLiteral(" kV"));
    limitedKvSpin_->setValue(160.0);
    limitedKvSpin_->setEnabled(false);
    startMaintBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Start Maintenance"), maintCard);
    startMaintBtn_->setProperty("variant", QStringLiteral("primary"));
    cancelMaintBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Cancel / Beam Off"), maintCard);
    ui::styleStopButton(cancelMaintBtn_);
    ctrlRow->addWidget(maintKindCombo_, 1);
    ctrlRow->addWidget(limitedKvCheck_);
    ctrlRow->addWidget(limitedKvSpin_);
    ctrlRow->addWidget(startMaintBtn_);
    ctrlRow->addWidget(cancelMaintBtn_);
    maintCol->addLayout(ctrlRow);

    auto *progRow = new QHBoxLayout;
    progRow->setSpacing(10);
    maintStageLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Idle"), maintCard);
    maintStageLabel_->setObjectName(QStringLiteral("PanelValue"));
    maintProgressBar_ = new QProgressBar(maintCard);
    maintProgressBar_->setRange(0, 100);
    maintProgressBar_->setValue(0);
    progRow->addWidget(maintStageLabel_);
    progRow->addWidget(maintProgressBar_, 1);
    maintCol->addLayout(progRow);
    maintLayout->addWidget(maintCard);

    auto *logCard = new QFrame(maintTab);
    logCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *logCol = new QVBoxLayout(logCard);
    logCol->setContentsMargins(14, 10, 14, 10);
    logCol->setSpacing(6);
    auto *logTitle = new QLabel(QCoreApplication::translate("CtStudio", "Session Log"), logCard);
    logTitle->setObjectName(QStringLiteral("SectionHeading"));
    activityLog_ = new QPlainTextEdit(logCard);
    activityLog_->setObjectName(QStringLiteral("DeviceLogView"));
    activityLog_->setReadOnly(true);
    activityLog_->setMaximumBlockCount(300);
    activityLog_->setMinimumHeight(88);
    logCol->addWidget(logTitle);
    logCol->addWidget(activityLog_, 1);
    maintLayout->addWidget(logCard, 1);

    tabs_->addTab(maintTab, QCoreApplication::translate("CtStudio", "Maintenance && Safety"));

    // =========================================================================
    // Signal Connections
    // =========================================================================
    connect(detectIpBtn_, &QPushButton::clicked, this, [this]() {
        const auto detected = acq::S300XComSource::detectLocalXComDefaultIp();
        if (!detected.empty()) {
            plcIpEdit_->setText(QString::fromStdString(detected));
            appendLogLine(QCoreApplication::translate("CtStudio", "Detected local X-COM PLC IP: %1")
                              .arg(QString::fromStdString(detected)));
        } else {
            appendLogLine(QCoreApplication::translate("CtStudio", "No local XBaseConfig.xml PLC IP detected"));
        }
        runLocalDiagnostics();
    });

    connect(diagnoseBtn_, &QPushButton::clicked, this, [this]() {
        runLocalDiagnostics();
        appendLogLine(QCoreApplication::translate("CtStudio", "Completed local read-only X-COM diagnostics"));
    });

    connect(applyConfigBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto opts = buildOptionsFromUi();
        if (opts.allowTubeInterlockWithoutSafetyIo) {
            const auto ans = QMessageBox::warning(
                this,
                QCoreApplication::translate("CtStudio", "Confirm Hardware Interlock Opt-In"),
                QCoreApplication::translate("CtStudio",
                    "You are enabling tube PLC hardware interlock gating without a separate SafetyIO adapter.\n"
                    "Ensure the radiation enclosure, door interlock loop, and E-Stop are physically wired to the X-RAY WorX PLC.\n"
                    "Continue saving this deployment setting?"),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No);
            if (ans != QMessageBox::Yes) return;
        }
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Applying and saving X-RAY WorX S300 configuration..."),
            [rt = runtime_, opts]() { return rt->reconfigureS300(opts, true); },
            QCoreApplication::translate("CtStudio", "S300 deployment configuration applied and saved"),
            true);
    });

    connect(connectBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto snap = runtime_->s300().snapshot();
        if (snap.connection == acq::ConnectionState::Connected) {
            syncedInitialPlcParams_ = false;
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Disconnecting X-RAY WorX S300..."),
                [rt = runtime_]() { return rt->devices().disconnectSource(acq::SourceId::S300); },
                QCoreApplication::translate("CtStudio", "X-RAY WorX S300 disconnected"),
                true);
        } else {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Connecting to X-RAY WorX S300 (read-only handshake, no X-ray)..."),
                [rt = runtime_]() { return rt->devices().connectSource(acq::SourceId::S300); },
                QCoreApplication::translate("CtStudio", "X-RAY WorX S300 connected"),
                true);
        }
    });

    connect(refreshBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto snap = runtime_->s300().snapshot();
        if (snap.connection == acq::ConnectionState::Connected) {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Refreshing X-RAY WorX S300 telemetry..."),
                [rt = runtime_]() { return rt->devices().querySource(acq::SourceId::S300); },
                QCoreApplication::translate("CtStudio", "X-RAY WorX S300 telemetry refreshed"));
        } else {
            runLocalDiagnostics();
            refreshFromRuntime();
        }
    });

    connect(headerBeamOffBtn_, &QPushButton::clicked, this, [this]() { triggerEmergencyBeamOff(false); });
    connect(manualBeamOffBtn_, &QPushButton::clicked, this, [this]() { triggerEmergencyBeamOff(false); });
    connect(cancelMaintBtn_, &QPushButton::clicked, this, [this]() { triggerEmergencyBeamOff(true); });

    connect(controlModeCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
        const auto mode = static_cast<acq::SourceOutControlMode>(
            controlModeCombo_->currentData().toInt());
        powerSpin_->setEnabled(mode == acq::SourceOutControlMode::TargetPower);
        uaSpin_->setEnabled(mode != acq::SourceOutControlMode::TargetPower);
    });

    connect(syncParamsBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto snap = runtime_->s300().snapshot();
        if (snap.demandKv > 0.0) kvSpin_->setValue(snap.demandKv);
        if (snap.demandMicroAmp > 0.0) uaSpin_->setValue(snap.demandMicroAmp);
        if (snap.demandPowerWatts > 0.0) powerSpin_->setValue(snap.demandPowerWatts);
        const int idx = controlModeCombo_->findData(static_cast<int>(snap.activeControlMode));
        if (idx >= 0) controlModeCombo_->setCurrentIndex(idx);
        appendLogLine(QCoreApplication::translate("CtStudio", "Synced demand setpoints from PLC snapshot"));
    });

    connect(applyParamsBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const double kv = kvSpin_->value();
        const double ua = uaSpin_->value();
        const auto mode = static_cast<acq::SourceOutControlMode>(
            controlModeCombo_->currentData().toInt());
        const std::optional<double> powerOpt =
            mode == acq::SourceOutControlMode::TargetPower
                ? std::optional<double>(powerSpin_->value())
                : std::nullopt;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Applying S300 voltage/current/control mode..."),
            [rt = runtime_, kv, ua, powerOpt, mode]() {
                return rt->devices().setSourceParametersAdvanced(
                    acq::SourceId::S300, kv, ua, powerOpt, mode);
            },
            QCoreApplication::translate("CtStudio", "S300 parameters applied and verified"));
    });

    connect(manualBeamOnBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto snap = runtime_->s300().snapshot();
        const auto ans = QMessageBox::warning(
            this,
            QCoreApplication::translate("CtStudio", "Confirm Manual X-Ray Emission"),
            QCoreApplication::translate("CtStudio",
                "This command will energize high voltage and EMIT X-RAYS at %1 kV / %2 µA.\n"
                "Verify radiation shielding doors are closed and area is clear.\n"
                "Proceed with X-Ray ON?")
                .arg(snap.demandKv, 0, 'f', 1)
                .arg(snap.demandMicroAmp, 0, 'f', 1),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);
        if (ans != QMessageBox::Yes) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Energizing S300 high voltage (press X-Ray Off Now or F12 anytime to stop)..."),
            [rt = runtime_]() { return rt->devices().manualSourceXRayOn(acq::SourceId::S300); },
            QCoreApplication::translate("CtStudio", "S300 X-Ray ON confirmed active"),
            false,
            true);
    });

    connect(faultResetBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Resetting hardware faults and re-checking safety interlocks..."),
            [rt = runtime_]() { return rt->devices().resetDeviceFaultsAndRecover(); },
            QCoreApplication::translate("CtStudio", "Hardware fault reset passed"));
    });

    connect(limitedKvCheck_, &QCheckBox::toggled, limitedKvSpin_, &QDoubleSpinBox::setEnabled);

    connect(startMaintBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto kind = static_cast<acq::SourceMaintenanceKind>(
            maintKindCombo_->currentData().toInt());
        const std::optional<double> limKv =
            limitedKvCheck_->isChecked() ? std::optional<double>(limitedKvSpin_->value())
                                         : std::nullopt;
        const auto ans = QMessageBox::warning(
            this,
            QCoreApplication::translate("CtStudio", "Confirm Tube Maintenance Routine"),
            QCoreApplication::translate("CtStudio",
                "Maintenance routine \"%1\" may energize high voltage and emit X-rays.\n"
                "Verify shielding enclosure and interlocks are closed before proceeding.\n"
                "Start \"%1\" now?")
                .arg(friendlyMaintKind(kind)),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);
        if (ans != QMessageBox::Yes) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Running S300 maintenance \"%1\" (click Cancel / Beam Off anytime)...")
                .arg(friendlyMaintKind(kind)),
            [rt = runtime_, kind, limKv]() {
                return rt->devices().runSourceMaintenanceWithOptions(
                    acq::SourceId::S300, kind, limKv);
            },
            QCoreApplication::translate("CtStudio", "S300 maintenance \"%1\" completed safely")
                .arg(friendlyMaintKind(kind)),
            false,
            true);
    });

    loadOptionsToUi();
    runLocalDiagnostics();
    refreshFromRuntime();
}

XRayWorXDialog::~XRayWorXDialog() {
    alive_->store(false, std::memory_order_release);
    if (maintOrBeamInFlight_.load(std::memory_order_acquire) && runtime_) {
        (void)runtime_->devices().cancelSourceMaintenance(acq::SourceId::S300);
        (void)runtime_->devices().manualSourceXRayOff(acq::SourceId::S300);
    }
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    if (emergencyWorker_.joinable()) {
        emergencyWorker_.join();
    }
}

void XRayWorXDialog::selectTab(int index) {
    if (tabs_ && index >= 0 && index < tabs_->count()) {
        tabs_->setCurrentIndex(index);
    }
}

acq::S300XComOptions XRayWorXDialog::buildOptionsFromUi() const {
    acq::S300XComOptions opts = runtime_ ? runtime_->s300().currentOptions() : acq::S300XComOptions{};
    opts.useRealCom = realComCheck_->isChecked();
    opts.plcIpAddress = plcIpEdit_->text().trimmed().toStdString();
    opts.comProgId = progIdEdit_->text().trimmed().toStdString();
    if (opts.comProgId.empty()) {
        opts.comProgId = "XRAYWorXBaseCOM.TubeLoaderCOM";
    }
    opts.connectTimeoutMs = connectTimeoutSpin_->value();
    opts.commandTimeoutMs = commandTimeoutSpin_->value();
    opts.maintenanceTimeoutMs = maintTimeoutSpin_->value();
    opts.allowTubeInterlockWithoutSafetyIo = tubeInterlockOptInCheck_->isChecked();
    return opts;
}

void XRayWorXDialog::loadOptionsToUi() {
    if (!runtime_) return;
    const auto opts = runtime_->s300().currentOptions();
    QSignalBlocker b1(realComCheck_), b2(plcIpEdit_), b3(progIdEdit_),
        b4(connectTimeoutSpin_), b5(commandTimeoutSpin_), b6(maintTimeoutSpin_),
        b7(tubeInterlockOptInCheck_);

    realComCheck_->setChecked(opts.useRealCom);
    plcIpEdit_->setText(QString::fromStdString(opts.plcIpAddress));
    progIdEdit_->setText(QString::fromStdString(opts.comProgId));
    connectTimeoutSpin_->setValue(std::clamp(opts.connectTimeoutMs, 1000, 300000));
    commandTimeoutSpin_->setValue(std::clamp(opts.commandTimeoutMs, 500, 120000));
    maintTimeoutSpin_->setValue(std::clamp(opts.maintenanceTimeoutMs, 1000, 3600000));
    tubeInterlockOptInCheck_->setChecked(opts.allowTubeInterlockWithoutSafetyIo);
}

void XRayWorXDialog::runLocalDiagnostics() {
    const auto report = acq::S300XComSource::diagnoseOptions(buildOptionsFromUi());
    diagTable_->setRowCount(static_cast<int>(report.items.size()));
    for (int i = 0; i < static_cast<int>(report.items.size()); ++i) {
        const auto &item = report.items[static_cast<std::size_t>(i)];
        ui::setCellTextIfChanged(diagTable_, i, 0, QString::fromUtf8(item.key.c_str()));
        ui::setCellTextIfChanged(
            diagTable_, i, 1,
            item.ok ? QCoreApplication::translate("CtStudio", "OK")
                    : QCoreApplication::translate("CtStudio", "Attention"));
        ui::setCellTextIfChanged(diagTable_, i, 2, QString::fromUtf8(item.detail.c_str()));
    }
}

void XRayWorXDialog::appendLogLine(const QString &line) {
    if (!activityLog_) return;
    const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
    activityLog_->appendPlainText(QStringLiteral("[%1] %2").arg(ts, line));
}

void XRayWorXDialog::runAsyncOp(const QString &busyMessage,
                                std::function<acq::CommandResult()> work,
                                const QString &successMessage,
                                bool refreshDiagnostics,
                                bool isMaintOrBeam) {
    if (!runtime_) return;
    if (opInFlight_.exchange(true, std::memory_order_acq_rel)) {
        if (onStatusFeedback) {
            onStatusFeedback(
                QCoreApplication::translate("CtStudio", "An S300 operation is already in progress, please wait..."),
                true);
        }
        return;
    }
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    if (isMaintOrBeam) maintOrBeamInFlight_.store(true, std::memory_order_release);
    if (!busyMessage.isEmpty()) {
        appendLogLine(busyMessage);
        if (onStatusFeedback) onStatusFeedback(busyMessage, false);
    }
    refreshFromRuntime();

    auto alive = alive_;
    opWorker_ = std::thread([this, alive, work = std::move(work), successMessage,
                             refreshDiagnostics, isMaintOrBeam]() {
        const auto res = work();
        if (isMaintOrBeam) maintOrBeamInFlight_.store(false, std::memory_order_release);
        opInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res, successMessage, refreshDiagnostics]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    const QString msg = res.ok() ? successMessage
                                                 : QString::fromUtf8(res.error.message.c_str());
                    appendLogLine(msg);
                    if (onStatusFeedback) onStatusFeedback(msg, !res.ok());
                    if (refreshDiagnostics) runLocalDiagnostics();
                    refreshFromRuntime();
                },
                Qt::QueuedConnection);
        }
    });
}

void XRayWorXDialog::triggerEmergencyBeamOff(bool cancelMaintenance) {
    if (!runtime_) return;
    (void)runtime_->acquisition().requestStopOrAbort("XRayWorXDialog emergency X-Ray OFF");
    if (emergencyInFlight_.exchange(true, std::memory_order_acq_rel)) return;
    if (emergencyWorker_.joinable()) {
        emergencyWorker_.join();
    }
    appendLogLine(cancelMaintenance
                      ? QCoreApplication::translate("CtStudio", "Canceling maintenance and commanding X-Ray OFF...")
                      : QCoreApplication::translate("CtStudio", "Commanding immediate X-Ray OFF..."));
    auto alive = alive_;
    acq::AcquisitionRuntime *rt = runtime_;
    emergencyWorker_ = std::thread([this, alive, rt, cancelMaintenance]() {
        if (cancelMaintenance) {
            (void)rt->devices().cancelSourceMaintenance(acq::SourceId::S300);
        }
        const auto res = rt->devices().manualSourceXRayOff(acq::SourceId::S300);
        emergencyInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    const QString msg =
                        res.ok() ? QCoreApplication::translate("CtStudio", "S300 confirmed safely beam-off")
                                 : QString::fromUtf8(res.error.message.c_str());
                    appendLogLine(msg);
                    if (onStatusFeedback) onStatusFeedback(msg, !res.ok());
                    refreshFromRuntime();
                },
                Qt::QueuedConnection);
        }
    });
}

void XRayWorXDialog::refreshFromRuntime() {
    if (!runtime_) return;
    const auto snap = runtime_->s300().snapshot();
    const auto sysState = runtime_->devices().systemState();
    const auto activePair = runtime_->devices().activePair();
    const bool isActiveSrc = (acq::pairSource(activePair) == acq::SourceId::S300);
    const bool connected = (snap.connection == acq::ConnectionState::Connected);
    const bool xrayOn = snap.xrayActualOn.value_or(false);
    const bool hasFault = (sysState == acq::SystemState::FaultLocked) || snap.isLockingXray ||
                          (snap.connection == acq::ConnectionState::Faulted) ||
                          (snap.tubeState == acq::SourceTubeState::Error);
    const bool busy = opInFlight_.load(std::memory_order_acquire);
    const bool canControl = (runtime_->devices().currentRole() != acq::UserRole::Operator) &&
                            !runtime_->devices().isSessionLocked();

    // Auto-sync initial PLC control mode & setpoints once when connected (reset on any disconnect)
    if (!connected) {
        syncedInitialPlcParams_ = false;
    } else if (!syncedInitialPlcParams_) {
        syncedInitialPlcParams_ = true;
        QSignalBlocker bk(kvSpin_), bu(uaSpin_), bp(powerSpin_), bm(controlModeCombo_);
        if (snap.demandKv > 0.0) kvSpin_->setValue(snap.demandKv);
        if (snap.demandMicroAmp > 0.0) uaSpin_->setValue(snap.demandMicroAmp);
        if (snap.demandPowerWatts > 0.0) powerSpin_->setValue(snap.demandPowerWatts);
        const int idx = controlModeCombo_->findData(static_cast<int>(snap.activeControlMode));
        if (idx >= 0) controlModeCombo_->setCurrentIndex(idx);
        powerSpin_->setEnabled(snap.activeControlMode == acq::SourceOutControlMode::TargetPower);
        uaSpin_->setEnabled(snap.activeControlMode != acq::SourceOutControlMode::TargetPower);
    }

    // Hero Bar
    ui::setPropertyIfChanged(
        heroBar_, "heroState",
        hasFault ? QStringLiteral("fault")
                 : (xrayOn ? QStringLiteral("xray")
                           : (connected ? QStringLiteral("ready") : QStringLiteral("warn"))));
    ui::setPropertyIfChanged(
        led_, "status",
        hasFault ? QStringLiteral("fault")
                 : ((connected && snap.quality == acq::DataQuality::Fresh && !xrayOn)
                        ? QStringLiteral("ready")
                        : QStringLiteral("demo")));

    ui::setTextIfChanged(
        modeChip_,
        snap.identity.simulated ? QCoreApplication::translate("CtStudio", "Simulated")
                                : QCoreApplication::translate("CtStudio", "Hardware"));
    ui::setPropertyIfChanged(modeChip_, "chipState",
                             snap.identity.simulated ? QStringLiteral("warn") : QStringLiteral("active"));

    if (!connected) {
        ui::setTextIfChanged(accessChip_, QCoreApplication::translate("CtStudio", "Disconnected"));
        ui::setPropertyIfChanged(accessChip_, "chipState", QStringLiteral("neutral"));
    } else if (snap.hasReadWriteAccess) {
        ui::setTextIfChanged(accessChip_, QCoreApplication::translate("CtStudio", "Read/Write"));
        ui::setPropertyIfChanged(accessChip_, "chipState", QStringLiteral("ok"));
    } else if (snap.hasReadAccess) {
        ui::setTextIfChanged(accessChip_, QCoreApplication::translate("CtStudio", "Read-Only"));
        ui::setPropertyIfChanged(accessChip_, "chipState", QStringLiteral("warn"));
    } else {
        ui::setTextIfChanged(accessChip_, QCoreApplication::translate("CtStudio", "Access Denied"));
        ui::setPropertyIfChanged(accessChip_, "chipState", QStringLiteral("fault"));
    }

    if (!snap.xrayActualOn.has_value()) {
        ui::setTextIfChanged(beamHeroChip_, QCoreApplication::translate("CtStudio", "Beam Unknown"));
        ui::setPropertyIfChanged(beamHeroChip_, "chipState", QStringLiteral("fault"));
    } else if (xrayOn) {
        ui::setTextIfChanged(beamHeroChip_, QCoreApplication::translate("CtStudio", "X-Ray ON"));
        ui::setPropertyIfChanged(beamHeroChip_, "chipState", QStringLiteral("warn"));
    } else {
        ui::setTextIfChanged(beamHeroChip_, QCoreApplication::translate("CtStudio", "X-Ray OFF"));
        ui::setPropertyIfChanged(beamHeroChip_, "chipState", connected ? QStringLiteral("ok") : QStringLiteral("neutral"));
    }

    const QString snText = snap.identity.serialNumber.empty()
                               ? QCoreApplication::translate("CtStudio", "Unidentified")
                               : QString::fromStdString(snap.identity.serialNumber);
    const QString ipText = snap.ipAddress.empty() ? QStringLiteral("—")
                                                  : QString::fromStdString(snap.ipAddress);
    const QString fwText = snap.identity.sdkOrFirmwareVersion.empty()
                               ? QStringLiteral("—")
                               : QString::fromStdString(snap.identity.sdkOrFirmwareVersion);
    ui::setTextIfChanged(
        heroMetaLabel_,
        QStringLiteral("%1  ·  SN: %2  ·  IP: %3  ·  FW: %4")
            .arg(friendlyConnectionState(snap.connection), snText, ipText, fwText));

    ui::setTextIfChanged(
        connectBtn_,
        connected ? QCoreApplication::translate("CtStudio", "Disconnect")
                  : QCoreApplication::translate("CtStudio", "Connect"));
    ui::setPropertyIfChanged(connectBtn_, "variant",
                             connected ? QStringLiteral("secondary") : QStringLiteral("primary"));
    ui::setEnabledIfChanged(connectBtn_, !busy);
    ui::setEnabledIfChanged(refreshBtn_, !busy);
    ui::setEnabledIfChanged(headerBeamOffBtn_, true);

    // Tab 0 edit lock
    const bool editableCfg = !connected && canControl && !busy;
    ui::setEnabledIfChanged(realComCheck_, editableCfg);
    ui::setEnabledIfChanged(plcIpEdit_, editableCfg);
    ui::setEnabledIfChanged(detectIpBtn_, editableCfg);
    ui::setEnabledIfChanged(progIdEdit_, editableCfg);
    ui::setEnabledIfChanged(connectTimeoutSpin_, editableCfg);
    ui::setEnabledIfChanged(commandTimeoutSpin_, editableCfg);
    ui::setEnabledIfChanged(maintTimeoutSpin_, editableCfg);
    ui::setEnabledIfChanged(tubeInterlockOptInCheck_, editableCfg);
    ui::setEnabledIfChanged(applyConfigBtn_, editableCfg);
    ui::setEnabledIfChanged(diagnoseBtn_, !busy);
    ui::setPropertyIfChanged(editLockCallout_, "calloutState",
                             editableCfg ? QStringLiteral("ok") : QStringLiteral("warn"));
    ui::setTextIfChanged(
        editLockHint_,
        !canControl ? QCoreApplication::translate("CtStudio", "Engineer or Admin role required to edit S300 settings")
                    : (connected
                           ? QCoreApplication::translate("CtStudio", "Disconnect S300 to edit deployment settings")
                           : QCoreApplication::translate("CtStudio", "Settings editable; apply to persist to hardware.json")));

    // Tab 1 KPI Metric Tiles
    ui::setTextIfChanged(hvValue_, QStringLiteral("%1 kV").arg(snap.actualKv, 0, 'f', 1));
    ui::setTextIfChanged(
        hvSub_,
        QCoreApplication::translate("CtStudio", "Set %1 kV · %2")
            .arg(snap.demandKv, 0, 'f', 1)
            .arg(snap.hvStable ? QCoreApplication::translate("CtStudio", "Stable")
                               : QCoreApplication::translate("CtStudio", "Ramping")));
    ui::setPropertyIfChanged(hvTile_, "tileState",
                             xrayOn ? QStringLiteral("warn")
                                    : (connected ? QStringLiteral("ok") : QString()));

    ui::setTextIfChanged(curValue_, QStringLiteral("%1 µA").arg(snap.actualMicroAmp, 0, 'f', 1));
    ui::setTextIfChanged(
        curSub_,
        QCoreApplication::translate("CtStudio", "Set %1 µA · %2")
            .arg(snap.demandMicroAmp, 0, 'f', 1)
            .arg(snap.currentStable ? QCoreApplication::translate("CtStudio", "Stable")
                                    : QCoreApplication::translate("CtStudio", "Ramping")));
    ui::setPropertyIfChanged(curTile_, "tileState",
                             xrayOn ? QStringLiteral("warn")
                                    : (connected ? QStringLiteral("ok") : QString()));

    ui::setTextIfChanged(pwrValue_, QStringLiteral("%1 W").arg(snap.actualPowerWatts, 0, 'f', 1));
    ui::setTextIfChanged(
        pwrSub_,
        QCoreApplication::translate("CtStudio", "Set %1 W").arg(snap.demandPowerWatts, 0, 'f', 1));
    ui::setPropertyIfChanged(pwrTile_, "tileState", connected ? QStringLiteral("ok") : QString());

    ui::setTextIfChanged(
        stateValue_,
        !snap.xrayActualOn.has_value()
            ? QCoreApplication::translate("CtStudio", "Unknown")
            : (xrayOn ? QCoreApplication::translate("CtStudio", "X-Ray ON")
                      : QCoreApplication::translate("CtStudio", "X-Ray OFF")));
    ui::setTextIfChanged(
        stateSub_,
        QStringLiteral("%1 · %2")
            .arg(friendlyTubeState(snap.tubeState),
                 snap.xrayReady ? QCoreApplication::translate("CtStudio", "Ready")
                                : QCoreApplication::translate("CtStudio", "Not Ready")));
    ui::setPropertyIfChanged(
        stateTile_, "tileState",
        hasFault ? QStringLiteral("fault")
                 : (xrayOn ? QStringLiteral("warn")
                           : (connected && snap.xrayReady ? QStringLiteral("ok") : QString())));

    // Subsystem health chips
    if (!connected) {
        ui::setTextIfChanged(interlockChip_, QCoreApplication::translate("CtStudio", "IL: —"));
        ui::setPropertyIfChanged(interlockChip_, "chipState", QStringLiteral("neutral"));
        ui::setTextIfChanged(vacuumChip_, QCoreApplication::translate("CtStudio", "Vac: —"));
        ui::setPropertyIfChanged(vacuumChip_, "chipState", QStringLiteral("neutral"));
        ui::setTextIfChanged(coolingChip_, QCoreApplication::translate("CtStudio", "Cool: —"));
        ui::setPropertyIfChanged(coolingChip_, "chipState", QStringLiteral("neutral"));
    } else {
        ui::setTextIfChanged(
            interlockChip_,
            snap.sourceInterlockOk ? QCoreApplication::translate("CtStudio", "IL: Closed")
                                   : QCoreApplication::translate("CtStudio", "IL: Open"));
        ui::setPropertyIfChanged(interlockChip_, "chipState",
                                 snap.sourceInterlockOk ? QStringLiteral("ok") : QStringLiteral("fault"));

        ui::setTextIfChanged(
            vacuumChip_,
            snap.capabilities.configuredVacuum
                ? QCoreApplication::translate("CtStudio", "Vac: %1").arg(snap.vacuumValue, 0, 'g', 3)
                : QCoreApplication::translate("CtStudio", "Vac: N/A"));
        ui::setPropertyIfChanged(
            vacuumChip_, "chipState",
            !snap.capabilities.configuredVacuum ? QStringLiteral("neutral")
                                                : (snap.vacuumOk ? QStringLiteral("ok") : QStringLiteral("fault")));

        const bool coolOk = (!snap.capabilities.configuredCooling1 || snap.cooling1Ok) &&
                            (!snap.capabilities.configuredCooling2 || snap.cooling2Ok);
        ui::setTextIfChanged(
            coolingChip_,
            coolOk ? QCoreApplication::translate("CtStudio", "Cool: OK")
                   : QCoreApplication::translate("CtStudio", "Cool: Fault"));
        ui::setPropertyIfChanged(coolingChip_, "chipState",
                                 coolOk ? QStringLiteral("ok") : QStringLiteral("fault"));
    }

    ui::setTextIfChanged(
        flashoverChip_,
        QCoreApplication::translate("CtStudio", "Arc: %1").arg(snap.flashoverCount));
    ui::setPropertyIfChanged(flashoverChip_, "chipState",
                             snap.isLockingXray ? QStringLiteral("fault")
                                                : (snap.flashoverCount > 0 ? QStringLiteral("warn") : QStringLiteral("neutral")));
    ui::setToolTipIfChanged(
        flashoverChip_,
        QStringLiteral("StatusWord: 0x%1")
            .arg(QString::number(snap.statusWord, 16).rightJustified(8, QLatin1Char('0')).toUpper()));

    ui::setTextIfChanged(
        accessDetailChip_,
        QCoreApplication::translate("CtStudio", "HV:%1 Cur:%2 On:%3 Off:%4")
            .arg(shortAccess(snap.hvAccess), shortAccess(snap.currentAccess),
                 shortAccess(snap.xrayOnAccess), shortAccess(snap.xrayOffAccess)));
    ui::setPropertyIfChanged(accessDetailChip_, "chipState", QStringLiteral("neutral"));

    // Parameter envelope & ranges
    if (!snap.capabilities.focusLimits.empty()) {
        const auto &lim = snap.capabilities.focusLimits.front();
        ui::setTextIfChanged(
            envelopeLabel_,
            QStringLiteral("%1–%2 kV · %3–%4 µA · %5–%6 W")
                .arg(lim.minKv, 0, 'f', 0)
                .arg(lim.maxKv, 0, 'f', 0)
                .arg(lim.minMicroAmp, 0, 'f', 0)
                .arg(lim.maxMicroAmp, 0, 'f', 0)
                .arg(snap.capabilities.minPowerWatts, 0, 'f', 1)
                .arg(lim.maxPowerWatts, 0, 'f', 0));
        if (!kvSpin_->hasFocus()) kvSpin_->setRange(lim.minKv, lim.maxKv);
        if (!uaSpin_->hasFocus()) uaSpin_->setRange(lim.minMicroAmp, lim.maxMicroAmp);
        if (!powerSpin_->hasFocus()) {
            powerSpin_->setRange(std::max(0.1, snap.capabilities.minPowerWatts),
                                 std::max(1.0, lim.maxPowerWatts));
        }
    }

    const bool idle = (sysState == acq::SystemState::Idle);
    const bool writableConnected = connected && snap.hasReadWriteAccess;
    const bool canEditParams = canControl && isActiveSrc && idle && writableConnected && !busy;
    const auto selectedMode = static_cast<acq::SourceOutControlMode>(
        controlModeCombo_->currentData().toInt());
    ui::setEnabledIfChanged(controlModeCombo_, canEditParams);
    ui::setEnabledIfChanged(kvSpin_, canEditParams);
    ui::setEnabledIfChanged(uaSpin_, canEditParams && selectedMode != acq::SourceOutControlMode::TargetPower);
    ui::setEnabledIfChanged(powerSpin_, canEditParams && selectedMode == acq::SourceOutControlMode::TargetPower);
    ui::setEnabledIfChanged(applyParamsBtn_, canEditParams);
    ui::setEnabledIfChanged(syncParamsBtn_, connected && !busy);

    // Safety gate callout
    const auto safeSnap = runtime_->devices().safetyMonitor()
                              ? runtime_->devices().safetyMonitor()->snapshot()
                              : acq::InterlockSnapshot{};
    const bool realSafetyConfirmed =
        safeSnap.connection == acq::ConnectionState::Connected &&
        !safeSnap.identity.simulated && safeSnap.identity.hardwareConfirmed;
    const bool r01Permitted =
        snap.identity.simulated || realSafetyConfirmed ||
        (snap.allowTubeInterlockWithoutSafetyIo && snap.tubeHardwareInterlockReady());

    QString gateNote;
    QString callState = QStringLiteral("warn");
    if (!connected) {
        gateNote = QCoreApplication::translate("CtStudio", "S300 is disconnected. Connect to read telemetry first.");
    } else if (!snap.hasReadWriteAccess) {
        gateNote = QCoreApplication::translate("CtStudio", "Read-Only COM access (close X-COM.exe if another client holds write control).");
    } else if (!r01Permitted) {
        callState = QStringLiteral("fault");
        gateNote = snap.allowTubeInterlockWithoutSafetyIo
                       ? QCoreApplication::translate("CtStudio", "Blocked: X-RAY WorX PLC interlock, vacuum, cooling, or flashover lock is not clear.")
                       : QCoreApplication::translate("CtStudio", "R01 Read-Only Mode: Real emission & HV maintenance locked until real SafetyIO is connected (or Engineer opts into PLC interlock).");
    } else if (!snap.xrayReady) {
        gateNote = QCoreApplication::translate("CtStudio", "PLC reports Not Ready (run StartUp or check interlocks before X-Ray ON).");
    } else {
        callState = QStringLiteral("ok");
        gateNote = QCoreApplication::translate("CtStudio", "Safety gate clear. Manual X-Ray ON and maintenance require explicit confirmation.");
    }
    ui::setTextIfChanged(emissionGateNote_, gateNote);
    ui::setPropertyIfChanged(emissionCallout_, "calloutState", callState);

    const auto curLease = runtime_->devices().activeLease();
    const bool coLeaseAllowsManualBeam =
        curLease.has_value() && !curLease->allowMotion &&
        (curLease->ownerId == "detector_direct" ||
         curLease->ownerId == "detector_calibration");
    const bool canEmitManual = canControl && isActiveSrc &&
                               (idle || coLeaseAllowsManualBeam) &&
                               writableConnected && r01Permitted && snap.xrayReady &&
                               !xrayOn && !busy;
    ui::setEnabledIfChanged(manualBeamOnBtn_, canEmitManual);
    ui::setEnabledIfChanged(manualBeamOffBtn_, true);
    ui::setEnabledIfChanged(faultResetBtn_, !busy);

    // Tab 2: Maintenance action recommendations
    struct ActionRow {
        QString name;
        QString status;
        bool supported;
    };
    const QList<ActionRow> rows = {
        {friendlyMaintKind(acq::SourceMaintenanceKind::StartUp),
         friendlyActionInfo(snap.startUpAction), snap.capabilities.supportsStartup},
        {friendlyMaintKind(acq::SourceMaintenanceKind::Refresh),
         friendlyActionInfo(snap.refreshAction), snap.capabilities.supportsRefresh},
        {friendlyMaintKind(acq::SourceMaintenanceKind::SmartRefresh),
         friendlyActionInfo(snap.refreshAction), snap.capabilities.supportsSmartRefresh},
        {friendlyMaintKind(acq::SourceMaintenanceKind::FilamentAdjust),
         friendlyActionInfo(snap.filamentAdjustAction), snap.capabilities.supportsFilamentAdjust},
        {friendlyMaintKind(acq::SourceMaintenanceKind::CenterActive),
         friendlyActionInfo(snap.centerActiveAction), snap.capabilities.supportsCenterActive},
        {friendlyMaintKind(acq::SourceMaintenanceKind::CenterAll),
         friendlyActionInfo(snap.centerActiveAction), snap.capabilities.supportsCenterAll},
    };
    actionsTable_->setRowCount(rows.size());
    for (int i = 0; i < rows.size(); ++i) {
        ui::setCellTextIfChanged(actionsTable_, i, 0, rows[i].name);
        ui::setCellTextIfChanged(actionsTable_, i, 1, connected ? rows[i].status : QStringLiteral("—"));
        ui::setCellTextIfChanged(
            actionsTable_, i, 2,
            rows[i].supported ? QCoreApplication::translate("CtStudio", "Supported")
                              : QCoreApplication::translate("CtStudio", "Unavailable"));
    }

    const bool canStartMaint = canControl && isActiveSrc && idle && writableConnected &&
                               r01Permitted && !snap.maintenanceActive && !busy;
    ui::setEnabledIfChanged(maintKindCombo_, canStartMaint);
    ui::setEnabledIfChanged(limitedKvCheck_, canStartMaint);
    ui::setEnabledIfChanged(limitedKvSpin_, canStartMaint && limitedKvCheck_->isChecked());
    ui::setEnabledIfChanged(startMaintBtn_, canStartMaint);
    ui::setEnabledIfChanged(cancelMaintBtn_, true);
    ui::setTextIfChanged(
        maintStageLabel_,
        snap.maintenanceActive
            ? QCoreApplication::translate("CtStudio", "Running: %1 (%2%)")
                  .arg(friendlyMaintKind(snap.activeMaintenanceKind))
                  .arg(snap.progressPercent)
            : (!snap.maintenanceErrorMessage.empty()
                   ? QString::fromStdString(snap.maintenanceErrorMessage)
                   : QCoreApplication::translate("CtStudio", "Idle")));
    if (maintProgressBar_->value() != snap.progressPercent) {
        maintProgressBar_->setValue(std::clamp(snap.progressPercent, 0, 100));
    }
}

} // namespace ct
