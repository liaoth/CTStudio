#include "ui/dialogs/Varex4343Dialog.h"
#include "ui/components/StatusPanelsInternal.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileDialog>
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

} // namespace

Varex4343Dialog::Varex4343Dialog(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QDialog(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("Varex4343Dialog"));
    setWindowTitle(QCoreApplication::translate("CtStudio", "Varex 4343HE Detector Center"));
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    resize(960, 660);
    setMinimumSize(780, 540);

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
        QCoreApplication::translate("CtStudio", "Varex PaxScan 4343HE (Virtual CP)"), headerCard);
    titleLbl->setObjectName(QStringLiteral("PanelTitle"));
    modeBadge_ = new QLabel(headerCard);
    modeBadge_->setObjectName(QStringLiteral("PanelBadge"));

    connectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Connect"), headerCard);
    connectBtn_->setProperty("variant", QStringLiteral("primary"));
    refreshBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Refresh Info"), headerCard);
    refreshBtn_->setIcon(IconManager::instance().icon(QStringLiteral("arrow_sync")));
    refreshBtn_->setProperty("variant", QStringLiteral("secondary"));

    topRow->addWidget(led_);
    topRow->addWidget(titleLbl);
    topRow->addWidget(modeBadge_);
    topRow->addStretch(1);
    topRow->addWidget(refreshBtn_);
    topRow->addWidget(connectBtn_);
    headerLayout->addLayout(topRow);

    auto *infoRow = new QHBoxLayout;
    infoRow->setSpacing(16);
    identityLabel_ = new QLabel(headerCard);
    identityLabel_->setObjectName(QStringLiteral("PanelValue"));
    sdkVersionLabel_ = new QLabel(headerCard);
    sdkVersionLabel_->setObjectName(QStringLiteral("PanelNote"));
    sdkVersionLabel_->setWordWrap(false);
    infoRow->addWidget(identityLabel_);
    infoRow->addWidget(sdkVersionLabel_, 1);
    headerLayout->addLayout(infoRow);
    root->addWidget(headerCard);

    tabs_ = new QTabWidget(this);
    root->addWidget(tabs_, 1);

    // =========================================================================
    // Tab 1: Connection, Paths & Diagnostics
    // =========================================================================
    auto *connTab = new QWidget(tabs_);
    auto *connLayout = new QVBoxLayout(connTab);
    ui::bindStandardLayout(connLayout);

    auto *cfgCard = new QFrame(connTab);
    cfgCard->setObjectName(QStringLiteral("PanelCard"));
    auto *cfgForm = new QFormLayout(cfgCard);
    ui::bindStandardLayout(cfgForm, false);

    realHardwareCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Use real Varex 4343HE hardware (VirtCp64.dll over Ethernet)"),
        cfgCard);
    cfgForm->addRow(QCoreApplication::translate("CtStudio", "Backend Mode"), realHardwareCheck_);

    auto makeDirRow = [&](QLineEdit *&edit, QPushButton *&browseBtn,
                          QPushButton *extraBtn = nullptr) {
        auto *w = new QWidget(cfgCard);
        auto *row = new QHBoxLayout(w);
        row->setContentsMargins(0, 0, 0, 0);
        row->setSpacing(6);
        edit = new QLineEdit(w);
        browseBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Browse..."), w);
        browseBtn->setIcon(IconManager::instance().icon(QStringLiteral("folder_open")));
        browseBtn->setProperty("variant", QStringLiteral("secondary"));
        row->addWidget(edit, 1);
        row->addWidget(browseBtn);
        if (extraBtn) {
            extraBtn->setParent(w);
            row->addWidget(extraBtn);
        }
        return w;
    };

    sdkDetectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Detect SDK"));
    sdkDetectBtn_->setProperty("variant", QStringLiteral("secondary"));
    cfgForm->addRow(QCoreApplication::translate("CtStudio", "SDK Directory"),
                    makeDirRow(sdkDirEdit_, sdkBrowseBtn_, sdkDetectBtn_));

    cfgForm->addRow(QCoreApplication::translate("CtStudio", "Config Source (Read-Only)"),
                    makeDirRow(configDirEdit_, configBrowseBtn_));

    workAutoBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Auto Isolate"));
    workAutoBtn_->setProperty("variant", QStringLiteral("secondary"));
    cfgForm->addRow(QCoreApplication::translate("CtStudio", "Working Copy Directory"),
                    makeDirRow(workDirEdit_, workBrowseBtn_, workAutoBtn_));

    auto *timeoutWidget = new QWidget(cfgCard);
    auto *timeoutRow = new QHBoxLayout(timeoutWidget);
    timeoutRow->setContentsMargins(0, 0, 0, 0);
    timeoutRow->setSpacing(10);
    timeoutSpin_ = new QSpinBox(timeoutWidget);
    timeoutSpin_->setRange(1000, 300000);
    timeoutSpin_->setSingleStep(1000);
    timeoutSpin_->setSuffix(QStringLiteral(" ms"));
    timeoutSpin_->setValue(30000);
    timeoutSpin_->setMaximumWidth(160);
    editLockHint_ = new QLabel(
        QCoreApplication::translate("CtStudio", "Disconnect 4343HE to edit deployment settings"),
        timeoutWidget);
    editLockHint_->setObjectName(QStringLiteral("PanelNote"));
    timeoutRow->addWidget(timeoutSpin_);
    timeoutRow->addWidget(editLockHint_, 1);
    cfgForm->addRow(QCoreApplication::translate("CtStudio", "Connect Timeout"), timeoutWidget);

    auto *cfgBtns = new QHBoxLayout;
    cfgBtns->setSpacing(8);
    diagnoseBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Run Path Diagnostics"), cfgCard);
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
        QCoreApplication::translate("CtStudio", "Local Path & Dependency Diagnostics (Read-Only, Never Connects)"),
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
    diagTable_->setMinimumHeight(110);
    detail::panels::bindScaledTableColumns(diagTable_, {150, 82}, this);
    connLayout->addWidget(diagTable_, 1);

    auto *modesTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "SDK-Reported Detector Modes"), connTab);
    modesTitle->setObjectName(QStringLiteral("PanelSubtitle"));
    connLayout->addWidget(modesTitle);

    modesTable_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "Mode"),
         QCoreApplication::translate("CtStudio", "Description"),
         QCoreApplication::translate("CtStudio", "Resolution"),
         QCoreApplication::translate("CtStudio", "Binning"),
         QCoreApplication::translate("CtStudio", "Bits"),
         QCoreApplication::translate("CtStudio", "Gain"),
         QCoreApplication::translate("CtStudio", "Nom / Max FPS"),
         QCoreApplication::translate("CtStudio", "Triggers")},
        connTab);
    modesTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    modesTable_->horizontalHeader()->setStretchLastSection(true);
    modesTable_->setMinimumHeight(110);
    detail::panels::bindScaledTableColumns(modesTable_, {44, 160, 78, 56, 40, 46, 90}, this);
    connLayout->addWidget(modesTable_, 1);

    tabs_->addTab(connTab, QCoreApplication::translate("CtStudio", "Connection & Diagnostics"));

    // =========================================================================
    // Tab 2: Hardware Calibration (Offset & Interactive Gain)
    // =========================================================================
    auto *calTab = new QWidget(tabs_);
    auto *calLayout = new QVBoxLayout(calTab);
    ui::bindStandardLayout(calLayout);

    auto *calInfoCard = new QFrame(calTab);
    calInfoCard->setObjectName(QStringLiteral("PanelCard"));
    auto *calInfoForm = new QFormLayout(calInfoCard);
    ui::bindStandardLayout(calInfoForm, false);

    calModeLabel_ = new QLabel(calInfoCard);
    calModeLabel_->setObjectName(QStringLiteral("PanelValue"));
    calStatusLabel_ = new QLabel(calInfoCard);
    calStatusLabel_->setObjectName(QStringLiteral("PanelValue"));
    calMetricsLabel_ = new QLabel(calInfoCard);
    calMetricsLabel_->setObjectName(QStringLiteral("PanelValue"));
    calMetricsLabel_->setWordWrap(true);

    calInfoForm->addRow(QCoreApplication::translate("CtStudio", "Selected Mode"), calModeLabel_);
    calInfoForm->addRow(QCoreApplication::translate("CtStudio", "SDK Calibration Status"), calStatusLabel_);
    calInfoForm->addRow(QCoreApplication::translate("CtStudio", "Calibration Metrics"), calMetricsLabel_);
    calLayout->addWidget(calInfoCard);

    auto *calCtrlCard = new QFrame(calTab);
    calCtrlCard->setObjectName(QStringLiteral("PanelCard"));
    auto *calCtrlLayout = new QVBoxLayout(calCtrlCard);
    ui::bindStandardLayout(calCtrlLayout, false);

    auto *safetyNote = new QLabel(
        QCoreApplication::translate(
            "CtStudio",
            "Safety Notice: Varex 4343HE library never controls X-ray emission. "
            "Ensure X-ray is OFF before starting Offset (Dark Field) calibration. "
            "During Gain calibration, manually control external X-ray ON/OFF only when prompted."),
        calCtrlCard);
    safetyNote->setObjectName(QStringLiteral("PanelNote"));
    safetyNote->setWordWrap(true);
    calCtrlLayout->addWidget(safetyNote);

    auto *framesRow = new QHBoxLayout;
    framesRow->setSpacing(8);
    framesRow->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Calibration Frames:"), calCtrlCard));
    calFramesSpin_ = new QSpinBox(calCtrlCard);
    calFramesSpin_->setRange(4, 256);
    calFramesSpin_->setValue(16);
    framesRow->addWidget(calFramesSpin_);
    framesRow->addStretch(1);
    calCtrlLayout->addLayout(framesRow);

    auto *startRow = new QHBoxLayout;
    startRow->setSpacing(8);
    startOffsetBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Start Offset Calibration (Dark Field)"), calCtrlCard);
    startOffsetBtn_->setProperty("variant", QStringLiteral("secondary"));
    startGainBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Start Gain Calibration (Interactive)"), calCtrlCard);
    startGainBtn_->setProperty("variant", QStringLiteral("primary"));
    cancelCalBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Cancel Calibration"), calCtrlCard);
    ui::styleStopButton(cancelCalBtn_);
    startRow->addWidget(startOffsetBtn_);
    startRow->addWidget(startGainBtn_);
    startRow->addWidget(cancelCalBtn_);
    calCtrlLayout->addLayout(startRow);
    calLayout->addWidget(calCtrlCard);

    auto *progCard = new QFrame(calTab);
    progCard->setObjectName(QStringLiteral("PanelCard"));
    auto *progLayout = new QVBoxLayout(progCard);
    ui::bindStandardLayout(progLayout, false);

    calStageLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Stage: Idle"), progCard);
    calStageLabel_->setObjectName(QStringLiteral("PanelValue"));
    calProgressBar_ = new QProgressBar(progCard);
    calProgressBar_->setRange(0, 100);
    calProgressBar_->setValue(0);

    auto *confirmRow = new QHBoxLayout;
    confirmRow->setSpacing(8);
    confirmXRayOnBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Confirm X-Ray ON (Start Flat Field)"), progCard);
    confirmXRayOnBtn_->setProperty("variant", QStringLiteral("primary"));
    confirmXRayOffBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Confirm X-Ray OFF (Start Dark Field)"), progCard);
    confirmXRayOffBtn_->setProperty("variant", QStringLiteral("secondary"));
    confirmRow->addWidget(confirmXRayOnBtn_);
    confirmRow->addWidget(confirmXRayOffBtn_);

    progLayout->addWidget(calStageLabel_);
    progLayout->addWidget(calProgressBar_);
    progLayout->addLayout(confirmRow);
    calLayout->addWidget(progCard);
    calLayout->addStretch(1);

    tabs_->addTab(calTab, QCoreApplication::translate("CtStudio", "Hardware Calibration"));

    // =========================================================================
    // Tab 3: Calibration Templates (Offset / Gain / Defect)
    // =========================================================================
    auto *tplTab = new QWidget(tabs_);
    auto *tplLayout = new QVBoxLayout(tplTab);
    ui::bindStandardLayout(tplLayout);

    auto *tplCard = new QFrame(tplTab);
    tplCard->setObjectName(QStringLiteral("PanelCard"));
    auto *tplForm = new QFormLayout(tplCard);
    ui::bindStandardLayout(tplForm, false);

    auto *tplNote = new QLabel(
        QCoreApplication::translate(
            "CtStudio",
            "Template packages store manifest.txt + template.bin bound to detector MAC, mode, and resolution. "
            "Export requires a new non-existing directory. Import verifies identity/mode, backs up current SDK "
            "data, verifies readback, and rolls back automatically on failure."),
        tplCard);
    tplNote->setObjectName(QStringLiteral("PanelNote"));
    tplNote->setWordWrap(true);
    tplForm->addRow(tplNote);

    templateKindCombo_ = new QComboBox(tplCard);
    detail::panels::configureFlexibleCombo(templateKindCombo_);
    templateKindCombo_->addItem(QCoreApplication::translate("CtStudio", "Offset Template"),
                                static_cast<int>(acq::DetectorTemplateKind::Offset));
    templateKindCombo_->addItem(QCoreApplication::translate("CtStudio", "Gain Template"),
                                static_cast<int>(acq::DetectorTemplateKind::Gain));
    templateKindCombo_->addItem(QCoreApplication::translate("CtStudio", "Defect (Bad Pixel) Template"),
                                static_cast<int>(acq::DetectorTemplateKind::Defect));
    tplForm->addRow(QCoreApplication::translate("CtStudio", "Template Kind"), templateKindCombo_);

    auto *tplDirWidget = new QWidget(tplCard);
    auto *tplDirRow = new QHBoxLayout(tplDirWidget);
    tplDirRow->setContentsMargins(0, 0, 0, 0);
    tplDirRow->setSpacing(6);
    templateDirEdit_ = new QLineEdit(tplDirWidget);
    templateDirEdit_->setPlaceholderText(
        QCoreApplication::translate("CtStudio", "Select or enter template package directory path..."));
    templateBrowseBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Browse..."), tplDirWidget);
    templateBrowseBtn_->setIcon(IconManager::instance().icon(QStringLiteral("folder_open")));
    templateBrowseBtn_->setProperty("variant", QStringLiteral("secondary"));
    tplDirRow->addWidget(templateDirEdit_, 1);
    tplDirRow->addWidget(templateBrowseBtn_);
    tplForm->addRow(QCoreApplication::translate("CtStudio", "Package Directory"), tplDirWidget);

    auto *tplBtns = new QHBoxLayout;
    tplBtns->setSpacing(8);
    exportTemplateBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Export Template Package"), tplCard);
    exportTemplateBtn_->setProperty("variant", QStringLiteral("secondary"));
    importTemplateBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Import Template Package"), tplCard);
    importTemplateBtn_->setProperty("variant", QStringLiteral("primary"));
    tplBtns->addWidget(exportTemplateBtn_);
    tplBtns->addWidget(importTemplateBtn_);
    tplBtns->addStretch(1);
    tplForm->addRow(tplBtns);
    tplLayout->addWidget(tplCard);

    auto *logTitle = new QLabel(
        QCoreApplication::translate("CtStudio", "Template & Maintenance Log"), tplTab);
    logTitle->setObjectName(QStringLiteral("PanelSubtitle"));
    tplLayout->addWidget(logTitle);

    templateLog_ = new QPlainTextEdit(tplTab);
    templateLog_->setReadOnly(true);
    tplLayout->addWidget(templateLog_, 1);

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
    });

    connect(diagnoseBtn_, &QPushButton::clicked, this, [this]() {
        runLocalDiagnostics();
    });

    connect(applyConfigBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto opts = buildOptionsFromUi();
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Applying and saving Varex 4343HE deployment configuration..."),
            [rt = runtime_, opts]() { return rt->reconfigureD4343(opts, true); },
            QCoreApplication::translate("CtStudio", "Varex 4343HE configuration saved"));
    });

    connect(connectBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto snap = runtime_->d4343().snapshot();
        if (snap.connection == acq::ConnectionState::Disconnected) {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Connecting Varex 4343HE detector..."),
                [rt = runtime_]() { return rt->devices().connectDetector(acq::DetectorId::D4343); },
                QCoreApplication::translate("CtStudio", "Varex 4343HE connected"));
        } else {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Disconnecting Varex 4343HE detector..."),
                [rt = runtime_]() { return rt->devices().disconnectDetector(acq::DetectorId::D4343); },
                QCoreApplication::translate("CtStudio", "Varex 4343HE disconnected"));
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
                                 bool logToTemplateOutput) {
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
    opWorker_ = std::thread([this, alive, work = std::move(work), successMessage, logToTemplateOutput]() {
        const auto res = work();
        opInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res, successMessage, logToTemplateOutput]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    const QString text = res.ok() ? successMessage
                                                  : QString::fromStdString(res.error.message);
                    if (logToTemplateOutput) {
                        appendLogLine(res.ok() ? text : (QStringLiteral("ERROR: ") + text));
                    }
                    if (onStatusFeedback) {
                        onStatusFeedback(text, !res.ok());
                    }
                    runLocalDiagnostics();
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
    const bool disconnected = (snap.connection == acq::ConnectionState::Disconnected);
    const bool faulted = (snap.connection == acq::ConnectionState::Faulted);
    const bool calibrating = snap.calibrating;
    const bool idle = (runtime_->devices().systemState() == acq::SystemState::Idle ||
                       runtime_->devices().systemState() == acq::SystemState::Unconfigured) &&
                      !busy && !snap.acquiring && !calibrating;
    const bool canEngineer = !runtime_->devices().isSessionLocked() &&
                             runtime_->devices().currentRole() != acq::UserRole::Operator;

    ui::setTextIfChanged(
        modeBadge_,
        snap.identity.simulated
            ? QCoreApplication::translate("CtStudio", "Simulated")
            : QCoreApplication::translate("CtStudio", "Real Hardware"));
    ui::setTextIfChanged(
        identityLabel_,
        QStringLiteral("%1 · %2")
            .arg(snap.identity.serialNumber.empty()
                     ? QCoreApplication::translate("CtStudio", "No Identity")
                     : QString::fromStdString(snap.identity.serialNumber),
                 friendlyConnectionState(snap.connection)));
    const QString fullSdk = QString::fromStdString(snap.identity.sdkOrFirmwareVersion);
    QString shortSdk = fullSdk;
    const int semiIdx = shortSdk.indexOf(QLatin1Char(';'));
    if (semiIdx > 0) {
        shortSdk = shortSdk.left(semiIdx).trimmed() + QStringLiteral(" (+more)");
    }
    if (shortSdk.size() > 72) {
        shortSdk = shortSdk.left(69) + QStringLiteral("...");
    }
    ui::setTextIfChanged(
        sdkVersionLabel_,
        fullSdk.isEmpty()
            ? QCoreApplication::translate("CtStudio", "SDK Version: —")
            : QCoreApplication::translate("CtStudio", "SDK: %1").arg(shortSdk));
    ui::setToolTipIfChanged(sdkVersionLabel_, fullSdk);

    const QString ledStatus = faulted ? QStringLiteral("fault")
                                      : (connected ? QStringLiteral("ready") : QStringLiteral("demo"));
    if (led_->property("status").toString() != ledStatus) {
        led_->setProperty("status", ledStatus);
        ui::repolishWidget(led_);
    }

    ui::setTextIfChanged(
        connectBtn_,
        disconnected ? QCoreApplication::translate("CtStudio", "Connect")
                     : QCoreApplication::translate("CtStudio", "Disconnect"));
    const QString connVariant = disconnected ? QStringLiteral("primary") : QStringLiteral("secondary");
    if (connectBtn_->property("variant").toString() != connVariant) {
        connectBtn_->setProperty("variant", connVariant);
        ui::repolishWidget(connectBtn_);
    }
    connectBtn_->setIcon(disconnected
                             ? QIcon()
                             : IconManager::instance().icon(QStringLiteral("plug_disconnected")));
    ui::setEnabledIfChanged(connectBtn_, !busy && !snap.acquiring && !calibrating);
    ui::setEnabledIfChanged(refreshBtn_, !busy && connected && !snap.acquiring && !calibrating);

    // Tab 1 controls: editable only while disconnected + unlocked Engineer/Admin
    const bool canEditConfig = disconnected && canEngineer && !busy;
    if (editLockHint_) {
        const bool showHint = !disconnected || !canEngineer;
        if (editLockHint_->isVisible() != showHint) {
            editLockHint_->setVisible(showHint);
        }
        if (showHint) {
            ui::setTextIfChanged(
                editLockHint_,
                !canEngineer
                    ? QCoreApplication::translate("CtStudio", "Requires unlocked Engineer or Admin role to edit")
                    : QCoreApplication::translate("CtStudio", "Disconnect 4343HE to edit deployment settings"));
        }
    }
    ui::setEnabledIfChanged(realHardwareCheck_, canEditConfig);
    ui::setEnabledIfChanged(sdkDirEdit_, canEditConfig && realHardwareCheck_->isChecked());
    ui::setEnabledIfChanged(sdkBrowseBtn_, canEditConfig && realHardwareCheck_->isChecked());
    ui::setEnabledIfChanged(sdkDetectBtn_, canEditConfig && realHardwareCheck_->isChecked());
    ui::setEnabledIfChanged(configDirEdit_, canEditConfig && realHardwareCheck_->isChecked());
    ui::setEnabledIfChanged(configBrowseBtn_, canEditConfig && realHardwareCheck_->isChecked());
    ui::setEnabledIfChanged(workDirEdit_, canEditConfig && realHardwareCheck_->isChecked());
    ui::setEnabledIfChanged(workBrowseBtn_, canEditConfig && realHardwareCheck_->isChecked());
    ui::setEnabledIfChanged(workAutoBtn_, canEditConfig && realHardwareCheck_->isChecked());
    ui::setEnabledIfChanged(timeoutSpin_, canEditConfig);
    ui::setEnabledIfChanged(applyConfigBtn_, canEditConfig);
    ui::setToolTipIfChanged(
        applyConfigBtn_,
        !canEngineer
            ? QCoreApplication::translate("CtStudio", "Requires unlocked Engineer or Admin role")
            : (!disconnected
                   ? QCoreApplication::translate("CtStudio", "Disconnect 4343HE before changing deployment config")
                   : QCoreApplication::translate("CtStudio", "Apply backend settings and persist to local hardware.json")));

    // Refresh modes table only when revision or row count changes
    if (lastModesRevision_ != snap.contextRevision ||
        modesTable_->rowCount() != static_cast<int>(snap.capabilities.modes.size())) {
        lastModesRevision_ = snap.contextRevision;
        const int n = static_cast<int>(snap.capabilities.modes.size());
        modesTable_->setRowCount(n);
        for (int i = 0; i < n; ++i) {
            const auto &m = snap.capabilities.modes[static_cast<std::size_t>(i)];
            ui::setCellTextIfChanged(modesTable_, i, 0, QString::number(m.modeId));
            ui::setCellTextIfChanged(modesTable_, i, 1, QString::fromStdString(m.name));
            ui::setCellTextIfChanged(modesTable_, i, 2,
                                     QStringLiteral("%1 × %2").arg(m.width).arg(m.height));
            ui::setCellTextIfChanged(modesTable_, i, 3,
                                     QStringLiteral("%1×%2").arg(m.binX).arg(m.binY));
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

    // Tab 2: Hardware Calibration
    ui::setTextIfChanged(
        calModeLabel_,
        connected ? QCoreApplication::translate("CtStudio", "Mode %1 · %2 Hz")
                        .arg(snap.selectedModeId)
                        .arg(snap.activeConfig.rateHz, 0, 'f', 1)
                  : QCoreApplication::translate("CtStudio", "Disconnected"));
    ui::setTextIfChanged(
        calStatusLabel_,
        snap.calibrationInfo.available
            ? QCoreApplication::translate("CtStudio", "Available (VCP code %1)").arg(snap.calibrationInfo.nativeCode)
            : QCoreApplication::translate("CtStudio", "Unavailable (VCP code %1)").arg(snap.calibrationInfo.nativeCode));
    ui::setTextIfChanged(
        calMetricsLabel_,
        snap.calibrationInfo.available
            ? QCoreApplication::translate("CtStudio", "Offset Median: %1 · Gain Median: %2 · Vendor Timestamp: %3")
                  .arg(snap.calibrationInfo.offsetMedian, 0, 'f', 2)
                  .arg(snap.calibrationInfo.gainMedian, 0, 'f', 2)
                  .arg(snap.calibrationInfo.vendorTimestamp)
            : QStringLiteral("—"));

    const auto &cp = snap.calibrationProgress;
    ui::setTextIfChanged(
        calStageLabel_,
        QCoreApplication::translate("CtStudio", "Stage: %1 (%2 / %3 frames)")
            .arg(friendlyCalibrationStage(cp.stage))
            .arg(cp.completedFrames)
            .arg(cp.totalFrames));
    const int pct = (cp.totalFrames > 0)
                        ? std::clamp((cp.completedFrames * 100) / cp.totalFrames, 0, 100)
                        : (cp.stage == acq::DetectorCalibrationStage::Completed ? 100 : 0);
    if (calProgressBar_->value() != pct) {
        calProgressBar_->setValue(pct);
    }

    const bool canStartCal = connected && idle && canEngineer;
    ui::setEnabledIfChanged(calFramesSpin_, canStartCal);
    ui::setEnabledIfChanged(startOffsetBtn_, canStartCal);
    ui::setEnabledIfChanged(startGainBtn_, canStartCal);
    // Cancel calibration is ALWAYS allowed while calibrating regardless of role/lock
    ui::setEnabledIfChanged(cancelCalBtn_, calibrating && !busy);
    ui::setEnabledIfChanged(confirmXRayOnBtn_,
                            calibrating && canEngineer && !busy &&
                                cp.stage == acq::DetectorCalibrationStage::AwaitingXRayOn);
    ui::setEnabledIfChanged(confirmXRayOffBtn_,
                            calibrating && canEngineer && !busy &&
                                cp.stage == acq::DetectorCalibrationStage::AwaitingXRayOff);

    // Tab 3: Templates
    const bool canTemplate = connected && idle && canEngineer;
    ui::setEnabledIfChanged(templateKindCombo_, canTemplate);
    ui::setEnabledIfChanged(templateDirEdit_, canTemplate);
    ui::setEnabledIfChanged(templateBrowseBtn_, canTemplate);
    ui::setEnabledIfChanged(exportTemplateBtn_, canTemplate);
    ui::setEnabledIfChanged(importTemplateBtn_, canTemplate);
}

} // namespace ct
