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
    case acq::SourceAccessState::Denied: return QStringLiteral("Denied");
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

} // namespace

XRayWorXDialog::XRayWorXDialog(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QDialog(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("XRayWorXDialog"));
    setWindowTitle(QCoreApplication::translate("CtStudio", "X-RAY WorX S300 Source Center"));
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    resize(980, 680);
    setMinimumSize(800, 560);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    // Top status card
    auto *headerCard = new QFrame(this);
    headerCard->setObjectName(QStringLiteral("PanelCard"));
    auto *headerLayout = new QVBoxLayout(headerCard);
    ui::bindStandardLayout(headerLayout, false);

    auto *topRow = new QHBoxLayout;
    topRow->setSpacing(8);
    led_ = new QLabel(headerCard);
    led_->setObjectName(QStringLiteral("StatusLed"));
    led_->setFixedSize(10, 10);
    auto *titleLbl = new QLabel(
        QCoreApplication::translate("CtStudio", "X-RAY WorX S300 (X-COM)"), headerCard);
    titleLbl->setObjectName(QStringLiteral("PanelTitle"));
    modeBadge_ = new QLabel(headerCard);
    modeBadge_->setObjectName(QStringLiteral("PanelBadge"));
    accessBadge_ = new QLabel(headerCard);
    accessBadge_->setObjectName(QStringLiteral("PanelBadge"));

    refreshBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Refresh Telemetry"), headerCard);
    refreshBtn_->setIcon(IconManager::instance().icon(QStringLiteral("arrow_sync")));
    refreshBtn_->setProperty("variant", QStringLiteral("secondary"));
    connectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Connect"), headerCard);
    connectBtn_->setProperty("variant", QStringLiteral("primary"));
    headerBeamOffBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "X-Ray Off Now"), headerCard);
    ui::styleStopButton(headerBeamOffBtn_);

    topRow->addWidget(led_);
    topRow->addWidget(titleLbl);
    topRow->addWidget(modeBadge_);
    topRow->addWidget(accessBadge_);
    topRow->addStretch(1);
    topRow->addWidget(refreshBtn_);
    topRow->addWidget(connectBtn_);
    topRow->addWidget(headerBeamOffBtn_);
    headerLayout->addLayout(topRow);

    auto *infoRow = new QHBoxLayout;
    infoRow->setSpacing(16);
    identityLabel_ = new QLabel(headerCard);
    identityLabel_->setObjectName(QStringLiteral("PanelValue"));
    versionLabel_ = new QLabel(headerCard);
    versionLabel_->setObjectName(QStringLiteral("PanelNote"));
    versionLabel_->setWordWrap(false);
    infoRow->addWidget(identityLabel_);
    infoRow->addWidget(versionLabel_, 1);
    headerLayout->addLayout(infoRow);
    root->addWidget(headerCard);

    tabs_ = new QTabWidget(this);
    root->addWidget(tabs_, 1);

    // =========================================================================
    // Tab 1: Connection & Diagnostics
    // =========================================================================
    auto *connTab = new QWidget(tabs_);
    auto *connLayout = new QVBoxLayout(connTab);
    ui::bindStandardLayout(connLayout);

    auto *cfgCard = new QFrame(connTab);
    cfgCard->setObjectName(QStringLiteral("PanelCard"));
    auto *cfgForm = new QFormLayout(cfgCard);
    ui::bindStandardLayout(cfgForm, false);

    realComCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Use real X-RAY WorX S300 hardware (X-COM COM interface)"),
        cfgCard);
    cfgForm->addRow(QCoreApplication::translate("CtStudio", "Backend Mode"), realComCheck_);

    auto *ipWidget = new QWidget(cfgCard);
    auto *ipRow = new QHBoxLayout(ipWidget);
    ipRow->setContentsMargins(0, 0, 0, 0);
    ipRow->setSpacing(6);
    plcIpEdit_ = new QLineEdit(ipWidget);
    plcIpEdit_->setPlaceholderText(QStringLiteral("192.168.26.250"));
    detectIpBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Detect X-COM IP"), ipWidget);
    detectIpBtn_->setProperty("variant", QStringLiteral("secondary"));
    ipRow->addWidget(plcIpEdit_, 1);
    ipRow->addWidget(detectIpBtn_);
    cfgForm->addRow(QCoreApplication::translate("CtStudio", "PLC IP Address"), ipWidget);

    progIdEdit_ = new QLineEdit(cfgCard);
    progIdEdit_->setPlaceholderText(QStringLiteral("XRAYWorXBaseCOM.TubeLoaderCOM"));
    cfgForm->addRow(QCoreApplication::translate("CtStudio", "COM ProgID"), progIdEdit_);

    auto *timeoutsWidget = new QWidget(cfgCard);
    auto *timeoutsRow = new QHBoxLayout(timeoutsWidget);
    timeoutsRow->setContentsMargins(0, 0, 0, 0);
    timeoutsRow->setSpacing(8);
    connectTimeoutSpin_ = new QSpinBox(timeoutsWidget);
    connectTimeoutSpin_->setRange(1000, 300000);
    connectTimeoutSpin_->setSingleStep(1000);
    connectTimeoutSpin_->setSuffix(QStringLiteral(" ms"));
    connectTimeoutSpin_->setMaximumWidth(120);
    commandTimeoutSpin_ = new QSpinBox(timeoutsWidget);
    commandTimeoutSpin_->setRange(500, 120000);
    commandTimeoutSpin_->setSingleStep(500);
    commandTimeoutSpin_->setSuffix(QStringLiteral(" ms"));
    commandTimeoutSpin_->setMaximumWidth(120);
    maintTimeoutSpin_ = new QSpinBox(timeoutsWidget);
    maintTimeoutSpin_->setRange(1000, 3600000);
    maintTimeoutSpin_->setSingleStep(5000);
    maintTimeoutSpin_->setSuffix(QStringLiteral(" ms"));
    maintTimeoutSpin_->setMaximumWidth(135);
    timeoutsRow->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Connect"), timeoutsWidget));
    timeoutsRow->addWidget(connectTimeoutSpin_);
    timeoutsRow->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Command"), timeoutsWidget));
    timeoutsRow->addWidget(commandTimeoutSpin_);
    timeoutsRow->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Maint."), timeoutsWidget));
    timeoutsRow->addWidget(maintTimeoutSpin_);
    timeoutsRow->addStretch(1);
    cfgForm->addRow(QCoreApplication::translate("CtStudio", "Timeouts"), timeoutsWidget);

    auto *safetyBox = new QWidget(cfgCard);
    auto *safetyCol = new QVBoxLayout(safetyBox);
    safetyCol->setContentsMargins(0, 0, 0, 0);
    safetyCol->setSpacing(4);
    tubeInterlockOptInCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Trust tube PLC hardware interlock loop without separate SafetyIO (Engineer/Admin opt-in)"),
        safetyBox);
    editLockHint_ = new QLabel(
        QCoreApplication::translate("CtStudio", "Disconnect S300 to edit deployment settings"),
        safetyBox);
    editLockHint_->setObjectName(QStringLiteral("PanelNote"));
    safetyCol->addWidget(tubeInterlockOptInCheck_);
    safetyCol->addWidget(editLockHint_);
    cfgForm->addRow(QCoreApplication::translate("CtStudio", "Safety Gate (R01)"), safetyBox);

    auto *cfgBtns = new QHBoxLayout;
    cfgBtns->setSpacing(8);
    diagnoseBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Run Local Diagnostics"), cfgCard);
    diagnoseBtn_->setIcon(IconManager::instance().icon(QStringLiteral("shield")));
    diagnoseBtn_->setProperty("variant", QStringLiteral("secondary"));
    applyConfigBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Apply & Save Deployment Config"), cfgCard);
    applyConfigBtn_->setProperty("variant", QStringLiteral("primary"));
    cfgBtns->addWidget(diagnoseBtn_);
    cfgBtns->addStretch(1);
    cfgBtns->addWidget(applyConfigBtn_);
    cfgForm->addRow(cfgBtns);
    connLayout->addWidget(cfgCard);

    auto *diagTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "Local COM & Configuration Diagnostics (Read-Only, Never Connects)"),
        connTab);
    diagTitle->setObjectName(QStringLiteral("PanelSubtitle"));
    connLayout->addWidget(diagTitle);

    diagTable_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "Check"),
         QCoreApplication::translate("CtStudio", "Status"),
         QCoreApplication::translate("CtStudio", "Details")},
        connTab);
    diagTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    diagTable_->horizontalHeader()->setStretchLastSection(true);
    diagTable_->setMinimumHeight(140);
    detail::panels::bindScaledTableColumns(diagTable_, {190, 86}, this);
    connLayout->addWidget(diagTable_, 1);

    tabs_->addTab(connTab, QCoreApplication::translate("CtStudio", "Connection & Diagnostics"));

    // =========================================================================
    // Tab 2: Telemetry & Parameter Control
    // =========================================================================
    auto *ctrlTab = new QWidget(tabs_);
    auto *ctrlLayout = new QVBoxLayout(ctrlTab);
    ui::bindStandardLayout(ctrlLayout);

    auto *teleCard = new QFrame(ctrlTab);
    teleCard->setObjectName(QStringLiteral("PanelCard"));
    auto *teleOuter = new QVBoxLayout(teleCard);
    ui::bindStandardLayout(teleOuter, false);
    auto *teleTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "Live PLC Telemetry"), teleCard);
    teleTitle->setObjectName(QStringLiteral("PanelSubtitle"));
    teleOuter->addWidget(teleTitle);

    auto *teleCols = new QHBoxLayout;
    teleCols->setSpacing(24);
    auto *leftForm = new QFormLayout;
    ui::bindStandardLayout(leftForm, false);
    auto *rightForm = new QFormLayout;
    ui::bindStandardLayout(rightForm, false);

    auto makeVal = [&](QWidget *parentWidget) {
        auto *lbl = new QLabel(QStringLiteral("—"), parentWidget);
        lbl->setObjectName(QStringLiteral("PanelValue"));
        return lbl;
    };

    tubeStateVal_ = makeVal(teleCard);
    hvVal_ = makeVal(teleCard);
    currentVal_ = makeVal(teleCard);
    powerVal_ = makeVal(teleCard);
    beamStateVal_ = makeVal(teleCard);
    leftForm->addRow(QCoreApplication::translate("CtStudio", "Tube State"), tubeStateVal_);
    leftForm->addRow(QCoreApplication::translate("CtStudio", "High Voltage"), hvVal_);
    leftForm->addRow(QCoreApplication::translate("CtStudio", "Tube Current"), currentVal_);
    leftForm->addRow(QCoreApplication::translate("CtStudio", "Target Power"), powerVal_);
    leftForm->addRow(QCoreApplication::translate("CtStudio", "X-Ray Status"), beamStateVal_);

    interlockVal_ = makeVal(teleCard);
    vacuumVal_ = makeVal(teleCard);
    coolingVal_ = makeVal(teleCard);
    flashoverVal_ = makeVal(teleCard);
    accessDetailVal_ = makeVal(teleCard);
    rightForm->addRow(QCoreApplication::translate("CtStudio", "PLC Interlock"), interlockVal_);
    rightForm->addRow(QCoreApplication::translate("CtStudio", "Vacuum"), vacuumVal_);
    rightForm->addRow(QCoreApplication::translate("CtStudio", "Cooling 1 / 2"), coolingVal_);
    rightForm->addRow(QCoreApplication::translate("CtStudio", "Flashover / Status"), flashoverVal_);
    rightForm->addRow(QCoreApplication::translate("CtStudio", "COM Access"), accessDetailVal_);

    teleCols->addLayout(leftForm, 1);
    teleCols->addLayout(rightForm, 1);
    teleOuter->addLayout(teleCols);
    ctrlLayout->addWidget(teleCard);

    auto *paramCard = new QFrame(ctrlTab);
    paramCard->setObjectName(QStringLiteral("PanelCard"));
    auto *paramForm = new QFormLayout(paramCard);
    ui::bindStandardLayout(paramForm, false);

    envelopeLabel_ = new QLabel(QStringLiteral("—"), paramCard);
    envelopeLabel_->setObjectName(QStringLiteral("PanelNote"));
    paramForm->addRow(QCoreApplication::translate("CtStudio", "PLC Envelope Limits"), envelopeLabel_);

    controlModeCombo_ = new QComboBox(paramCard);
    detail::panels::configureFlexibleCombo(controlModeCombo_);
    controlModeCombo_->addItem(QCoreApplication::translate("CtStudio", "Target Current (µA)"),
                               static_cast<int>(acq::SourceOutControlMode::TargetCurrent));
    controlModeCombo_->addItem(QCoreApplication::translate("CtStudio", "Target Power (W)"),
                               static_cast<int>(acq::SourceOutControlMode::TargetPower));
    controlModeCombo_->addItem(QCoreApplication::translate("CtStudio", "Emission Current (µA)"),
                               static_cast<int>(acq::SourceOutControlMode::EmissionCurrent));
    paramForm->addRow(QCoreApplication::translate("CtStudio", "Output Control Mode"), controlModeCombo_);

    auto *spinWidget = new QWidget(paramCard);
    auto *spinRow = new QHBoxLayout(spinWidget);
    spinRow->setContentsMargins(0, 0, 0, 0);
    spinRow->setSpacing(10);
    kvSpin_ = new QDoubleSpinBox(spinWidget);
    kvSpin_->setRange(20.0, 300.0);
    kvSpin_->setDecimals(1);
    kvSpin_->setSuffix(QStringLiteral(" kV"));
    kvSpin_->setValue(120.0);
    uaSpin_ = new QDoubleSpinBox(spinWidget);
    uaSpin_->setRange(5.0, 1000.0);
    uaSpin_->setDecimals(1);
    uaSpin_->setSuffix(QStringLiteral(" µA"));
    uaSpin_->setValue(150.0);
    powerSpin_ = new QDoubleSpinBox(spinWidget);
    powerSpin_->setRange(0.5, 300.0);
    powerSpin_->setDecimals(1);
    powerSpin_->setSuffix(QStringLiteral(" W"));
    powerSpin_->setValue(18.0);
    spinRow->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Voltage"), spinWidget));
    spinRow->addWidget(kvSpin_);
    spinRow->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Current"), spinWidget));
    spinRow->addWidget(uaSpin_);
    spinRow->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Power"), spinWidget));
    spinRow->addWidget(powerSpin_);
    spinRow->addStretch(1);
    paramForm->addRow(QCoreApplication::translate("CtStudio", "Demand Setpoints"), spinWidget);

    auto *paramBtns = new QHBoxLayout;
    paramBtns->setSpacing(8);
    applyParamsBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply Parameters"), paramCard);
    applyParamsBtn_->setProperty("variant", QStringLiteral("primary"));
    syncParamsBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Sync from PLC"), paramCard);
    syncParamsBtn_->setProperty("variant", QStringLiteral("secondary"));
    paramBtns->addWidget(applyParamsBtn_);
    paramBtns->addWidget(syncParamsBtn_);
    paramBtns->addStretch(1);
    paramForm->addRow(paramBtns);
    ctrlLayout->addWidget(paramCard);

    auto *emitCard = new QFrame(ctrlTab);
    emitCard->setObjectName(QStringLiteral("PanelCard"));
    auto *emitLayout = new QVBoxLayout(emitCard);
    ui::bindStandardLayout(emitLayout, false);

    emissionGateNote_ = new QLabel(emitCard);
    emissionGateNote_->setObjectName(QStringLiteral("PanelNote"));
    emissionGateNote_->setWordWrap(true);
    emitLayout->addWidget(emissionGateNote_);

    auto *emitBtns = new QHBoxLayout;
    emitBtns->setSpacing(8);
    manualBeamOnBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Manual X-Ray ON (Confirm)"), emitCard);
    manualBeamOnBtn_->setIcon(IconManager::instance().icon(QStringLiteral("flash")));
    manualBeamOnBtn_->setProperty("variant", QStringLiteral("secondary"));
    manualBeamOffBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Emergency X-Ray OFF"), emitCard);
    ui::styleStopButton(manualBeamOffBtn_);
    faultResetBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Reset Hardware Fault"), emitCard);
    faultResetBtn_->setProperty("variant", QStringLiteral("secondary"));
    emitBtns->addWidget(manualBeamOnBtn_);
    emitBtns->addWidget(manualBeamOffBtn_);
    emitBtns->addStretch(1);
    emitBtns->addWidget(faultResetBtn_);
    emitLayout->addLayout(emitBtns);
    ctrlLayout->addWidget(emitCard);
    ctrlLayout->addStretch(1);

    tabs_->addTab(ctrlTab, QCoreApplication::translate("CtStudio", "Telemetry & Control"));

    // =========================================================================
    // Tab 3: Maintenance & Safety
    // =========================================================================
    auto *maintTab = new QWidget(tabs_);
    auto *maintLayout = new QVBoxLayout(maintTab);
    ui::bindStandardLayout(maintLayout);

    auto *recTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "PLC Auto-Function Status & Recommendations"), maintTab);
    recTitle->setObjectName(QStringLiteral("PanelSubtitle"));
    maintLayout->addWidget(recTitle);

    actionsTable_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "Routine"),
         QCoreApplication::translate("CtStudio", "PLC Status"),
         QCoreApplication::translate("CtStudio", "Capability")},
        maintTab);
    actionsTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    actionsTable_->horizontalHeader()->setStretchLastSection(true);
    actionsTable_->setMinimumHeight(138);
    detail::panels::bindScaledTableColumns(actionsTable_, {190, 140}, this);
    maintLayout->addWidget(actionsTable_);

    auto *maintCard = new QFrame(maintTab);
    maintCard->setObjectName(QStringLiteral("PanelCard"));
    auto *maintForm = new QFormLayout(maintCard);
    ui::bindStandardLayout(maintForm, false);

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
    maintForm->addRow(QCoreApplication::translate("CtStudio", "Maintenance Routine"), maintKindCombo_);

    auto *limWidget = new QWidget(maintCard);
    auto *limRow = new QHBoxLayout(limWidget);
    limRow->setContentsMargins(0, 0, 0, 0);
    limRow->setSpacing(8);
    limitedKvCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Use Limited kV Ceiling"), limWidget);
    limitedKvSpin_ = new QDoubleSpinBox(limWidget);
    limitedKvSpin_->setRange(20.0, 300.0);
    limitedKvSpin_->setDecimals(1);
    limitedKvSpin_->setSuffix(QStringLiteral(" kV"));
    limitedKvSpin_->setValue(160.0);
    limitedKvSpin_->setEnabled(false);
    limRow->addWidget(limitedKvCheck_);
    limRow->addWidget(limitedKvSpin_);
    limRow->addStretch(1);
    maintForm->addRow(QCoreApplication::translate("CtStudio", "Optional Limit"), limWidget);

    auto *maintBtns = new QHBoxLayout;
    maintBtns->setSpacing(8);
    startMaintBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Start Maintenance (Confirm)"), maintCard);
    startMaintBtn_->setProperty("variant", QStringLiteral("primary"));
    cancelMaintBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Cancel Maintenance / Beam Off"), maintCard);
    ui::styleStopButton(cancelMaintBtn_);
    maintBtns->addWidget(startMaintBtn_);
    maintBtns->addWidget(cancelMaintBtn_);
    maintBtns->addStretch(1);
    maintForm->addRow(maintBtns);

    maintStageLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Idle"), maintCard);
    maintStageLabel_->setObjectName(QStringLiteral("PanelValue"));
    maintProgressBar_ = new QProgressBar(maintCard);
    maintProgressBar_->setRange(0, 100);
    maintProgressBar_->setValue(0);
    maintForm->addRow(QCoreApplication::translate("CtStudio", "Progress"), maintStageLabel_);
    maintForm->addRow(maintProgressBar_);
    maintLayout->addWidget(maintCard);

    activityLog_ = new QPlainTextEdit(maintTab);
    activityLog_->setReadOnly(true);
    activityLog_->setMaximumBlockCount(300);
    activityLog_->setMinimumHeight(96);
    maintLayout->addWidget(activityLog_, 1);

    tabs_->addTab(maintTab, QCoreApplication::translate("CtStudio", "Maintenance & Safety"));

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
            [rt = runtime_, opts]() {
                return rt->reconfigureS300(opts, true);
            },
            QCoreApplication::translate("CtStudio", "S300 deployment configuration applied and saved"));
    });

    connect(connectBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto snap = runtime_->s300().snapshot();
        if (snap.connection == acq::ConnectionState::Connected) {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Disconnecting X-RAY WorX S300..."),
                [rt = runtime_]() { return rt->devices().disconnectSource(acq::SourceId::S300); },
                QCoreApplication::translate("CtStudio", "X-RAY WorX S300 disconnected"));
        } else {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Connecting to X-RAY WorX S300 (read-only handshake, no X-ray)..."),
                [rt = runtime_]() { return rt->devices().connectSource(acq::SourceId::S300); },
                QCoreApplication::translate("CtStudio", "X-RAY WorX S300 connected"));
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

    connect(headerBeamOffBtn_, &QPushButton::clicked, this, [this]() {
        triggerEmergencyBeamOff(false);
    });
    connect(manualBeamOffBtn_, &QPushButton::clicked, this, [this]() {
        triggerEmergencyBeamOff(false);
    });
    connect(cancelMaintBtn_, &QPushButton::clicked, this, [this]() {
        triggerEmergencyBeamOff(true);
    });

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
            QCoreApplication::translate("CtStudio", "S300 X-Ray ON confirmed active"));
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
                .arg(friendlyMaintKind(kind)));
    });

    loadOptionsToUi();
    runLocalDiagnostics();
    refreshFromRuntime();
}

XRayWorXDialog::~XRayWorXDialog() {
    alive_->store(false, std::memory_order_release);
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
    QSignalBlocker b1(realComCheck_);
    QSignalBlocker b2(plcIpEdit_);
    QSignalBlocker b3(progIdEdit_);
    QSignalBlocker b4(connectTimeoutSpin_);
    QSignalBlocker b5(commandTimeoutSpin_);
    QSignalBlocker b6(maintTimeoutSpin_);
    QSignalBlocker b7(tubeInterlockOptInCheck_);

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
        diagTable_->setItem(i, 0, detail::panels::roItem(QString::fromUtf8(item.key.c_str())));
        diagTable_->setItem(
            i, 1,
            detail::panels::roItem(item.ok ? QCoreApplication::translate("CtStudio", "OK")
                                           : QCoreApplication::translate("CtStudio", "Attention")));
        diagTable_->setItem(i, 2, detail::panels::roItem(QString::fromUtf8(item.detail.c_str())));
    }
}

void XRayWorXDialog::appendLogLine(const QString &line) {
    if (!activityLog_) return;
    const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
    activityLog_->appendPlainText(QStringLiteral("[%1] %2").arg(ts, line));
}

void XRayWorXDialog::runAsyncOp(const QString &busyMessage,
                                std::function<acq::CommandResult()> work,
                                const QString &successMessage) {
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
    if (!busyMessage.isEmpty()) {
        appendLogLine(busyMessage);
        if (onStatusFeedback) onStatusFeedback(busyMessage, false);
    }
    refreshFromRuntime();

    auto alive = alive_;
    opWorker_ = std::thread([this, alive, work = std::move(work), successMessage]() {
        const auto res = work();
        opInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res, successMessage]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    const QString msg = res.ok() ? successMessage
                                                 : QString::fromUtf8(res.error.message.c_str());
                    appendLogLine(msg);
                    if (onStatusFeedback) onStatusFeedback(msg, !res.ok());
                    runLocalDiagnostics();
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
    const bool busy = opInFlight_.load(std::memory_order_acquire);
    const bool canControl = (runtime_->devices().currentRole() != acq::UserRole::Operator) &&
                            !runtime_->devices().isSessionLocked();

    // Header
    ui::setTextIfChanged(
        modeBadge_,
        snap.identity.simulated ? QCoreApplication::translate("CtStudio", "Simulated")
                                : QCoreApplication::translate("CtStudio", "Hardware"));
    QString accessText = QCoreApplication::translate("CtStudio", "Disconnected");
    if (connected) {
        if (snap.hasReadWriteAccess) {
            accessText = QCoreApplication::translate("CtStudio", "Read/Write");
        } else if (snap.hasReadAccess) {
            accessText = QCoreApplication::translate("CtStudio", "Read-Only");
        } else {
            accessText = QCoreApplication::translate("CtStudio", "Access Denied");
        }
    }
    ui::setTextIfChanged(accessBadge_, accessText);

    QString ledState = QStringLiteral("demo");
    if (sysState == acq::SystemState::FaultLocked || snap.isLockingXray ||
        snap.connection == acq::ConnectionState::Faulted ||
        snap.tubeState == acq::SourceTubeState::Error) {
        ledState = QStringLiteral("fault");
    } else if (connected && snap.quality == acq::DataQuality::Fresh && !snap.xrayActualOn.value_or(false)) {
        ledState = QStringLiteral("ready");
    }
    if (led_->property("status").toString() != ledState) {
        led_->setProperty("status", ledState);
        ui::repolishWidget(led_);
    }

    const QString snText = snap.identity.serialNumber.empty()
                               ? QCoreApplication::translate("CtStudio", "Unidentified")
                               : QString::fromStdString(snap.identity.serialNumber);
    const QString ipText = snap.ipAddress.empty() ? QStringLiteral("—")
                                                  : QString::fromStdString(snap.ipAddress);
    ui::setTextIfChanged(
        identityLabel_,
        QCoreApplication::translate("CtStudio", "State: %1 · SN: %2 · IP: %3")
            .arg(friendlyConnectionState(snap.connection), snText, ipText));
    ui::setTextIfChanged(
        versionLabel_,
        QCoreApplication::translate("CtStudio", "Base / PLC: %1")
            .arg(QString::fromStdString(snap.identity.sdkOrFirmwareVersion)));

    ui::setTextIfChanged(
        connectBtn_,
        connected ? QCoreApplication::translate("CtStudio", "Disconnect")
                  : QCoreApplication::translate("CtStudio", "Connect"));
    const QString desiredVariant = connected ? QStringLiteral("secondary") : QStringLiteral("primary");
    if (connectBtn_->property("variant").toString() != desiredVariant) {
        connectBtn_->setProperty("variant", desiredVariant);
        ui::repolishWidget(connectBtn_);
    }
    ui::setEnabledIfChanged(connectBtn_, !busy);
    ui::setEnabledIfChanged(refreshBtn_, !busy);
    ui::setEnabledIfChanged(headerBeamOffBtn_, true);

    // Tab 1 edit lock (editable only when disconnected & engineer/admin)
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
    ui::setTextIfChanged(
        editLockHint_,
        !canControl ? QCoreApplication::translate("CtStudio", "Engineer or Admin role required to edit S300 settings")
                    : (connected
                           ? QCoreApplication::translate("CtStudio", "Disconnect S300 to edit deployment settings")
                           : QCoreApplication::translate("CtStudio", "Settings editable; apply to persist to hardware.json")));

    // Tab 2 Telemetry
    ui::setTextIfChanged(tubeStateVal_, friendlyTubeState(snap.tubeState));
    ui::setTextIfChanged(
        hvVal_,
        QStringLiteral("%1 kV (PLC %2 / Set %3) · %4")
            .arg(snap.actualKv, 0, 'f', 1)
            .arg(snap.plcDemandKv, 0, 'f', 1)
            .arg(snap.demandKv, 0, 'f', 1)
            .arg(snap.hvStable ? QCoreApplication::translate("CtStudio", "Stable")
                               : QCoreApplication::translate("CtStudio", "Unstable")));
    ui::setTextIfChanged(
        currentVal_,
        QStringLiteral("%1 µA (PLC %2 / Set %3) · %4")
            .arg(snap.actualMicroAmp, 0, 'f', 1)
            .arg(snap.plcDemandMicroAmp, 0, 'f', 1)
            .arg(snap.demandMicroAmp, 0, 'f', 1)
            .arg(snap.currentStable ? QCoreApplication::translate("CtStudio", "Stable")
                                    : QCoreApplication::translate("CtStudio", "Unstable")));
    ui::setTextIfChanged(
        powerVal_,
        QStringLiteral("%1 W (Set %2 W)")
            .arg(snap.actualPowerWatts, 0, 'f', 1)
            .arg(snap.demandPowerWatts, 0, 'f', 1));
    const QString beamOnTxt = !snap.xrayActualOn.has_value()
                                  ? QCoreApplication::translate("CtStudio", "Unknown")
                                  : (*snap.xrayActualOn ? QCoreApplication::translate("CtStudio", "X-Ray ON")
                                                        : QCoreApplication::translate("CtStudio", "X-Ray OFF"));
    ui::setTextIfChanged(
        beamStateVal_,
        QStringLiteral("%1 · %2 · %3")
            .arg(beamOnTxt,
                 snap.xrayReady ? QCoreApplication::translate("CtStudio", "Ready")
                                : QCoreApplication::translate("CtStudio", "Not Ready"),
                 snap.startupCompleted ? QCoreApplication::translate("CtStudio", "StartUp OK")
                                       : QCoreApplication::translate("CtStudio", "StartUp Needed")));

    ui::setTextIfChanged(
        interlockVal_,
        connected ? (snap.sourceInterlockOk ? QCoreApplication::translate("CtStudio", "Closed (OK)")
                                            : QCoreApplication::translate("CtStudio", "Open (Blocked)"))
                  : QStringLiteral("—"));
    if (!connected) {
        ui::setTextIfChanged(vacuumVal_, QStringLiteral("—"));
        ui::setTextIfChanged(coolingVal_, QStringLiteral("—"));
    } else {
        ui::setTextIfChanged(
            vacuumVal_,
            snap.capabilities.configuredVacuum
                ? QStringLiteral("%1 (%2)")
                      .arg(snap.vacuumOk ? QCoreApplication::translate("CtStudio", "OK")
                                         : QCoreApplication::translate("CtStudio", "Fault"))
                      .arg(snap.vacuumValue, 0, 'g', 3)
                : QCoreApplication::translate("CtStudio", "Not Configured"));
        const QString c1 = snap.capabilities.configuredCooling1
                               ? (snap.cooling1Ok ? QCoreApplication::translate("CtStudio", "OK")
                                                  : QCoreApplication::translate("CtStudio", "Fault"))
                               : QStringLiteral("N/A");
        const QString c2 = snap.capabilities.configuredCooling2
                               ? (snap.cooling2Ok ? QCoreApplication::translate("CtStudio", "OK")
                                                  : QCoreApplication::translate("CtStudio", "Fault"))
                               : QStringLiteral("N/A");
        ui::setTextIfChanged(coolingVal_, QStringLiteral("C1: %1 · C2: %2").arg(c1, c2));
    }

    ui::setTextIfChanged(
        flashoverVal_,
        QStringLiteral("%1 · %2 · 0x%3")
            .arg(snap.flashoverCount)
            .arg(snap.isLockingXray ? QCoreApplication::translate("CtStudio", "Locked")
                                    : QCoreApplication::translate("CtStudio", "Normal"))
            .arg(QString::number(snap.statusWord, 16).rightJustified(8, QLatin1Char('0')).toUpper()));
    ui::setTextIfChanged(
        accessDetailVal_,
        QStringLiteral("HV:%1 · Cur:%2 · On:%3 · Off:%4")
            .arg(shortAccess(snap.hvAccess), shortAccess(snap.currentAccess),
                 shortAccess(snap.xrayOnAccess), shortAccess(snap.xrayOffAccess)));

    // Parameter envelope & ranges
    if (!snap.capabilities.focusLimits.empty()) {
        const auto &lim = snap.capabilities.focusLimits.front();
        ui::setTextIfChanged(
            envelopeLabel_,
            QCoreApplication::translate("CtStudio", "kV: %1..%2 · Current: %3..%4 µA · Power: %5..%6 W")
                .arg(lim.minKv, 0, 'f', 1)
                .arg(lim.maxKv, 0, 'f', 1)
                .arg(lim.minMicroAmp, 0, 'f', 1)
                .arg(lim.maxMicroAmp, 0, 'f', 1)
                .arg(snap.capabilities.minPowerWatts, 0, 'f', 1)
                .arg(lim.maxPowerWatts, 0, 'f', 1));
        if (!kvSpin_->hasFocus()) kvSpin_->setRange(lim.minKv, lim.maxKv);
        if (!uaSpin_->hasFocus()) uaSpin_->setRange(lim.minMicroAmp, lim.maxMicroAmp);
        if (!powerSpin_->hasFocus()) {
            powerSpin_->setRange(std::max(0.1, snap.capabilities.minPowerWatts),
                                 std::max(1.0, lim.maxPowerWatts));
        }
    }

    const bool idle = (sysState == acq::SystemState::Idle);
    const bool writableConnected = connected && snap.hasReadWriteAccess;
    ui::setEnabledIfChanged(applyParamsBtn_, canControl && isActiveSrc && idle && writableConnected && !busy);
    ui::setEnabledIfChanged(syncParamsBtn_, connected && !busy);

    // Safety gate note for manual emission & maintenance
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
    if (!connected) {
        gateNote = QCoreApplication::translate("CtStudio", "S300 is disconnected. Connect to read telemetry first.");
    } else if (!snap.hasReadWriteAccess) {
        gateNote = QCoreApplication::translate("CtStudio", "Read-Only COM access (close X-COM.exe if another client holds write control).");
    } else if (!r01Permitted) {
        gateNote = snap.allowTubeInterlockWithoutSafetyIo
                       ? QCoreApplication::translate("CtStudio", "Blocked: X-RAY WorX PLC interlock, vacuum, cooling, or flashover lock is not clear.")
                       : QCoreApplication::translate("CtStudio", "R01 Read-Only Mode: Real emission & HV maintenance locked until real SafetyIO is connected (or Engineer opts into PLC interlock).");
    } else if (!snap.xrayReady) {
        gateNote = QCoreApplication::translate("CtStudio", "PLC reports Not Ready (run StartUp or check interlocks before X-Ray ON).");
    } else {
        gateNote = QCoreApplication::translate("CtStudio", "Safety gate clear. Manual X-Ray ON and maintenance require explicit confirmation.");
    }
    ui::setTextIfChanged(emissionGateNote_, gateNote);

    const auto curLease = runtime_->devices().activeLease();
    const bool coLeaseAllowsManualBeam =
        curLease.has_value() && !curLease->allowMotion &&
        (curLease->ownerId == "detector_direct" ||
         curLease->ownerId == "detector_calibration");
    const bool canEmitManual = canControl && isActiveSrc &&
                               (idle || coLeaseAllowsManualBeam) &&
                               writableConnected && r01Permitted && snap.xrayReady &&
                               !snap.xrayActualOn.value_or(false) && !busy;
    ui::setEnabledIfChanged(manualBeamOnBtn_, canEmitManual);
    ui::setEnabledIfChanged(manualBeamOffBtn_, true);
    ui::setEnabledIfChanged(faultResetBtn_, !busy);

    // Tab 3: Maintenance action recommendations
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
        actionsTable_->setItem(i, 0, detail::panels::roItem(rows[i].name));
        actionsTable_->setItem(i, 1, detail::panels::roItem(connected ? rows[i].status : QStringLiteral("—")));
        actionsTable_->setItem(
            i, 2,
            detail::panels::roItem(rows[i].supported
                                       ? QCoreApplication::translate("CtStudio", "Supported")
                                       : QCoreApplication::translate("CtStudio", "Unavailable")));
    }

    const bool canStartMaint = canControl && isActiveSrc && idle && writableConnected &&
                               r01Permitted && !snap.maintenanceActive && !busy;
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
