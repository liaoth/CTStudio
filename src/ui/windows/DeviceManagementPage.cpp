#include "ui/windows/DeviceManagementPage.h"

#include "acquisition/AcquisitionRuntime.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QPushButton>
#include <QScrollArea>
#include <QTabWidget>
#include <QVBoxLayout>

#include <filesystem>

namespace ct {
namespace {

QWidget *makePathRow(QLineEdit *edit, const QString &dialogTitle,
                     bool pickDirectory, QWidget *parent) {
    auto *w = new QWidget(parent);
    auto *row = new QHBoxLayout(w);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(6);
    row->addWidget(edit, 1);
    auto *btn = new QPushButton(QCoreApplication::translate("CtStudio", "Browse..."), w);
    btn->setProperty("variant", QStringLiteral("secondary"));
    QObject::connect(btn, &QPushButton::clicked, w, [edit, dialogTitle, pickDirectory, w]() {
        const QString start = edit->text().trimmed();
        const QString picked = pickDirectory
                                   ? QFileDialog::getExistingDirectory(w, dialogTitle, start)
                                   : QFileDialog::getOpenFileName(w, dialogTitle, start);
        if (!picked.isEmpty()) {
            edit->setText(picked);
        }
    });
    row->addWidget(btn);
    return w;
}

void setChipState(QLabel *chip, const QString &text, const QString &state) {
    if (!chip) return;
    ui::setTextIfChanged(chip, text);
    ui::setPropertyIfChanged(chip, "chipState", state);
}

} // namespace

DeviceManagementPage::DeviceManagementPage(acq::AcquisitionRuntime *runtime,
                                           QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("DeviceManagementPage"));
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(16, 14, 16, 14);
    root->setSpacing(12);

    // Top Hero Bar
    auto *hero = new QFrame(this);
    hero->setObjectName(QStringLiteral("DeviceHeroBar"));
    auto *heroLay = new QHBoxLayout(hero);
    heroLay->setContentsMargins(14, 12, 14, 12);
    heroLay->setSpacing(12);

    auto *titleCol = new QVBoxLayout;
    titleCol->setContentsMargins(0, 0, 0, 0);
    titleCol->setSpacing(4);
    auto *titleLbl = new QLabel(QCoreApplication::translate("CtStudio", "Device Management Center"), hero);
    titleLbl->setObjectName(QStringLiteral("DeviceHeroTitle"));
    auto *subLbl = new QLabel(
        QCoreApplication::translate("CtStudio", "Unified connection and deployment configuration for Motion PLC, X-ray source, and flat-panel detector"),
        hero);
    subLbl->setObjectName(QStringLiteral("DeviceHeroSubtitle"));
    subLbl->setWordWrap(true);
    subLbl->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    auto *chipRow = new QHBoxLayout;
    chipRow->setContentsMargins(0, 2, 0, 0);
    chipRow->setSpacing(6);
    heroPlcChip_ = new QLabel(hero);
    heroPlcChip_->setObjectName(QStringLiteral("StatusChip"));
    heroSrcChip_ = new QLabel(hero);
    heroSrcChip_->setObjectName(QStringLiteral("StatusChip"));
    heroDetChip_ = new QLabel(hero);
    heroDetChip_->setObjectName(QStringLiteral("StatusChip"));
    chipRow->addWidget(heroPlcChip_);
    chipRow->addWidget(heroSrcChip_);
    chipRow->addWidget(heroDetChip_);
    chipRow->addStretch(1);
    titleCol->addWidget(titleLbl);
    titleCol->addWidget(subLbl);
    titleCol->addLayout(chipRow);
    heroLay->addLayout(titleCol, 1);

    connectAllBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Connect All"), hero);
    connectAllBtn_->setProperty("variant", QStringLiteral("primary"));
    IconManager::instance().bind(connectAllBtn_, QStringLiteral("plug_connected"), 16);
    disconnectAllBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Disconnect All"), hero);
    disconnectAllBtn_->setProperty("variant", QStringLiteral("secondary"));
    IconManager::instance().bind(disconnectAllBtn_, QStringLiteral("plug_disconnected"), 16);
    refreshAllBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Refresh"), hero);
    refreshAllBtn_->setProperty("variant", QStringLiteral("secondary"));
    IconManager::instance().bind(refreshAllBtn_, QStringLiteral("arrow_sync"), 16);
    heroLay->addWidget(connectAllBtn_);
    heroLay->addWidget(disconnectAllBtn_);
    heroLay->addWidget(refreshAllBtn_);
    root->addWidget(hero);

    tabs_ = new QTabWidget(this);
    tabs_->setObjectName(QStringLiteral("DeviceManagementTabs"));
    tabs_->addTab(buildMotionTab(), QCoreApplication::translate("CtStudio", "Motion PLC (OPC-UA)"));
    tabs_->addTab(buildSourceTab(), QCoreApplication::translate("CtStudio", "X-Ray Source (S300)"));
    tabs_->addTab(buildDetectorTab(), QCoreApplication::translate("CtStudio", "Detector (4343HE)"));
    root->addWidget(tabs_, 1);

    connect(connectAllBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsync(
            QCoreApplication::translate("CtStudio", "Connecting all configured devices..."),
            [rt = runtime_]() -> acq::CommandResult {
                std::string errs;
                auto appendErr = [&](const char *name, const acq::CommandResult &r) {
                    if (!r.ok()) {
                        if (!errs.empty()) errs += " | ";
                        errs += std::string(name) + ": " + r.error.message;
                    }
                };
                if (rt->devices().motion() &&
                    rt->devices().motion()->snapshot().connection != acq::ConnectionState::Connected) {
                    appendErr("PLC", rt->devices().connectMotionOnly());
                }
                if (rt->s300().snapshot().connection != acq::ConnectionState::Connected) {
                    appendErr("S300", rt->devices().connectSource(acq::SourceId::S300));
                }
                if (rt->d4343().snapshot().connection != acq::ConnectionState::Connected) {
                    appendErr("4343HE", rt->devices().connectDetector(acq::DetectorId::D4343));
                }
                if (!errs.empty()) {
                    return acq::CommandResult::failed(acq::ErrorInfo::make(
                        acq::ErrorCategory::Transport, "SYSTEM", "connectAll", errs));
                }
                return acq::CommandResult::success();
            },
            QCoreApplication::translate("CtStudio", "All configured devices connected"));
    });

    connect(disconnectAllBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsync(
            QCoreApplication::translate("CtStudio", "Disconnecting all devices..."),
            [rt = runtime_]() -> acq::CommandResult {
                std::string errs;
                auto appendErr = [&](const char *name, const acq::CommandResult &r) {
                    if (!r.ok()) {
                        if (!errs.empty()) errs += " | ";
                        errs += std::string(name) + ": " + r.error.message;
                    }
                };
                appendErr("4343HE", rt->devices().disconnectDetector(acq::DetectorId::D4343));
                appendErr("S300", rt->devices().disconnectSource(acq::SourceId::S300));
                appendErr("PLC", rt->devices().disconnectMotionOnly());
                if (!errs.empty()) {
                    return acq::CommandResult::failed(acq::ErrorInfo::make(
                        acq::ErrorCategory::Transport, "SYSTEM", "disconnectAll", errs));
                }
                return acq::CommandResult::success();
            },
            QCoreApplication::translate("CtStudio", "All devices disconnected"));
    });

    connect(refreshAllBtn_, &QPushButton::clicked, this, [this]() {
        configsLoaded_ = false;
        refreshFromRuntime();
    });

    loadAllConfigsFromRuntime();
    refreshFromRuntime();
}

DeviceManagementPage::~DeviceManagementPage() {
    detachRuntime();
}

void DeviceManagementPage::detachRuntime() {
    alive_->store(false, std::memory_order_release);
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    runtime_ = nullptr;
}

void DeviceManagementPage::selectTab(int index) {
    if (tabs_ && index >= 0 && index < tabs_->count()) {
        tabs_->setCurrentIndex(index);
    }
}

QWidget *DeviceManagementPage::buildMotionTab() {
    auto *body = new QWidget(this);
    auto *lay = new QVBoxLayout(body);
    lay->setContentsMargins(14, 14, 14, 14);
    lay->setSpacing(12);

    // Status & connection card
    auto *connCard = new QFrame(body);
    connCard->setObjectName(QStringLiteral("PanelCard"));
    auto *connRow = new QHBoxLayout(connCard);
    connRow->setContentsMargins(12, 10, 12, 10);
    connRow->setSpacing(10);
    auto *connInfo = new QVBoxLayout;
    connInfo->setSpacing(3);
    auto *hdrRow = new QHBoxLayout;
    auto *ttl = new QLabel(QCoreApplication::translate("CtStudio", "Beckhoff TwinCAT OPC-UA Motion PLC"), connCard);
    ttl->setObjectName(QStringLiteral("SectionHeading"));
    plcStateChip_ = new QLabel(connCard);
    plcStateChip_->setObjectName(QStringLiteral("StatusChip"));
    hdrRow->addWidget(ttl);
    hdrRow->addWidget(plcStateChip_);
    hdrRow->addStretch(1);
    plcInfoLabel_ = new QLabel(connCard);
    plcInfoLabel_->setObjectName(QStringLiteral("MetricTileSub"));
    plcInfoLabel_->setWordWrap(true);
    connInfo->addLayout(hdrRow);
    connInfo->addWidget(plcInfoLabel_);
    connRow->addLayout(connInfo, 1);

    plcConnectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Connect"), connCard);
    plcConnectBtn_->setObjectName(QStringLiteral("DeviceMgmtPlcConnectBtn"));
    plcConnectBtn_->setProperty("variant", QStringLiteral("primary"));
    connRow->addWidget(plcConnectBtn_);
    lay->addWidget(connCard);

    // Deployment configuration form
    auto *cfgCard = new QFrame(body);
    cfgCard->setObjectName(QStringLiteral("PanelCard"));
    auto *cfgLay = new QVBoxLayout(cfgCard);
    cfgLay->setContentsMargins(12, 10, 12, 10);
    cfgLay->setSpacing(8);
    auto *cfgTitle = new QLabel(QCoreApplication::translate("CtStudio", "Deployment & Safety Limits Configuration"), cfgCard);
    cfgTitle->setObjectName(QStringLiteral("SectionHeading"));
    cfgLay->addWidget(cfgTitle);

    auto *form = new QFormLayout;
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    form->setHorizontalSpacing(12);
    form->setVerticalSpacing(6);

    plcRealCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable real OPC-UA Motion PLC backend"), cfgCard);
    form->addRow(QString(), plcRealCheck_);

    plcEndpointEdit_ = new QLineEdit(cfgCard);
    plcEndpointEdit_->setPlaceholderText(QStringLiteral("opc.tcp://192.168.x.x:4840"));
    form->addRow(QCoreApplication::translate("CtStudio", "OPC-UA Endpoint URL"), plcEndpointEdit_);

    plcAuthCombo_ = new QComboBox(cfgCard);
    plcAuthCombo_->addItem(QCoreApplication::translate("CtStudio", "Username (Windows Credential Manager)"), QStringLiteral("username"));
    plcAuthCombo_->addItem(QCoreApplication::translate("CtStudio", "Anonymous (Basic256Sha256 Encrypted)"), QStringLiteral("anonymous"));
    form->addRow(QCoreApplication::translate("CtStudio", "Authentication"), plcAuthCombo_);

    plcCredEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "Credential Target"), plcCredEdit_);

    plcNamespaceEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "Namespace URI"), plcNamespaceEdit_);

    plcServerUriEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "Expected Server URI"), plcServerUriEdit_);

    plcClientCertEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "Client Certificate"),
                 makePathRow(plcClientCertEdit_, QCoreApplication::translate("CtStudio", "Select Client Certificate"), false, cfgCard));

    plcClientKeyEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "Client Private Key"),
                 makePathRow(plcClientKeyEdit_, QCoreApplication::translate("CtStudio", "Select Client Private Key"), false, cfgCard));

    plcServerCertEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "Trusted Server Certificate"),
                 makePathRow(plcServerCertEdit_, QCoreApplication::translate("CtStudio", "Select Trusted Server Certificate"), false, cfgCard));

    auto *limitsRow = new QWidget(cfgCard);
    auto *limitsLay = new QHBoxLayout(limitsRow);
    limitsLay->setContentsMargins(0, 0, 0, 0);
    limitsLay->setSpacing(8);
    plcLinearLimitSpin_ = new QDoubleSpinBox(limitsRow);
    plcLinearLimitSpin_->setRange(0.01, 25.0);
    plcLinearLimitSpin_->setDecimals(2);
    plcLinearLimitSpin_->setPrefix(QCoreApplication::translate("CtStudio", "Linear "));
    plcLinearLimitSpin_->setSuffix(QStringLiteral(" mm/s"));
    plcTrLimitSpin_ = new QDoubleSpinBox(limitsRow);
    plcTrLimitSpin_->setRange(0.01, 40.0);
    plcTrLimitSpin_->setDecimals(2);
    plcTrLimitSpin_->setPrefix(QStringLiteral("TR "));
    plcTrLimitSpin_->setSuffix(QStringLiteral(" °/s"));
    plcTgLimitSpin_ = new QDoubleSpinBox(limitsRow);
    plcTgLimitSpin_->setRange(0.01, 20.0);
    plcTgLimitSpin_->setDecimals(2);
    plcTgLimitSpin_->setPrefix(QStringLiteral("TG "));
    plcTgLimitSpin_->setSuffix(QStringLiteral(" °/s"));
    limitsLay->addWidget(plcLinearLimitSpin_, 1);
    limitsLay->addWidget(plcTrLimitSpin_, 1);
    limitsLay->addWidget(plcTgLimitSpin_, 1);
    form->addRow(QCoreApplication::translate("CtStudio", "Axis Speed Caps"), limitsRow);

    plcControlEnabledCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Allow motion control writes (controlEnabled)"), cfgCard);
    plcTrFullRotCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Confirm TR full-rotation travel (trFullRotationEnabled)"), cfgCard);
    form->addRow(QString(), plcControlEnabledCheck_);
    form->addRow(QString(), plcTrFullRotCheck_);
    cfgLay->addLayout(form);

    auto *btnRow = new QHBoxLayout;
    btnRow->addStretch(1);
    plcSaveBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply and Save"), cfgCard);
    plcSaveBtn_->setProperty("variant", QStringLiteral("primary"));
    btnRow->addWidget(plcSaveBtn_);
    cfgLay->addLayout(btnRow);
    lay->addWidget(cfgCard);
    lay->addStretch(1);

    connect(plcConnectBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_ || !runtime_->devices().motion()) return;
        const auto st = runtime_->devices().motion()->snapshot().connection;
        const bool linked = (st == acq::ConnectionState::Connected ||
                             st == acq::ConnectionState::Connecting ||
                             runtime_->devices().motion()->snapshot().reconnectPending);
        if (linked) {
            runAsync(
                QCoreApplication::translate("CtStudio", "Disconnecting motion PLC..."),
                [rt = runtime_]() { return rt->devices().disconnectMotionOnly(); },
                QCoreApplication::translate("CtStudio", "Motion PLC disconnected"));
        } else {
            runAsync(
                QCoreApplication::translate("CtStudio", "Connecting motion PLC (read-only)..."),
                [rt = runtime_]() { return rt->devices().connectMotionOnly(); },
                QCoreApplication::translate("CtStudio", "Motion PLC connected"));
        }
    });

    connect(plcSaveBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        std::optional<acq::OpcUaMotionOptions> next;
        if (plcRealCheck_->isChecked()) {
            acq::OpcUaMotionOptions o;
            o.endpointUrl = plcEndpointEdit_->text().trimmed().toStdString();
            o.anonymousAuthentication = (plcAuthCombo_->currentData().toString() == QStringLiteral("anonymous"));
            o.credentialTarget = plcCredEdit_->text().trimmed().toStdString();
            o.namespaceUri = plcNamespaceEdit_->text().trimmed().toStdString();
            o.expectedServerUri = plcServerUriEdit_->text().trimmed().toStdString();
            o.clientCertificate = std::filesystem::path(plcClientCertEdit_->text().trimmed().toStdWString());
            o.clientPrivateKey = std::filesystem::path(plcClientKeyEdit_->text().trimmed().toStdWString());
            o.trustedServerCertificate = std::filesystem::path(plcServerCertEdit_->text().trimmed().toStdWString());
            o.controlEnabled = plcControlEnabledCheck_->isChecked();
            o.trFullRotationEnabled = plcTrFullRotCheck_->isChecked();
            o.commissioningSpeedLimit = plcLinearLimitSpin_->value();
            o.trSpeedLimitDegPerSecond = plcTrLimitSpin_->value();
            o.tgSpeedLimitDegPerSecond = plcTgLimitSpin_->value();
            next = std::move(o);
        }
        const auto res = runtime_->reconfigureMotionOpcUa(next, true);
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QCoreApplication::translate("CtStudio", "Motion PLC configuration saved to hardware.json")
                         : QString::fromUtf8(res.error.message.c_str()),
                !res.ok());
        }
        refreshFromRuntime();
    });

    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(body);
    return scroll;
}

QWidget *DeviceManagementPage::buildSourceTab() {
    auto *body = new QWidget(this);
    auto *lay = new QVBoxLayout(body);
    lay->setContentsMargins(14, 14, 14, 14);
    lay->setSpacing(12);

    auto *connCard = new QFrame(body);
    connCard->setObjectName(QStringLiteral("PanelCard"));
    auto *connRow = new QHBoxLayout(connCard);
    connRow->setContentsMargins(12, 10, 12, 10);
    connRow->setSpacing(10);
    auto *connInfo = new QVBoxLayout;
    connInfo->setSpacing(3);
    auto *hdrRow = new QHBoxLayout;
    auto *ttl = new QLabel(QCoreApplication::translate("CtStudio", "X-RAY WorX S300 Microfocus Source"), connCard);
    ttl->setObjectName(QStringLiteral("SectionHeading"));
    s300StateChip_ = new QLabel(connCard);
    s300StateChip_->setObjectName(QStringLiteral("StatusChip"));
    hdrRow->addWidget(ttl);
    hdrRow->addWidget(s300StateChip_);
    hdrRow->addStretch(1);
    s300InfoLabel_ = new QLabel(connCard);
    s300InfoLabel_->setObjectName(QStringLiteral("MetricTileSub"));
    s300InfoLabel_->setWordWrap(true);
    connInfo->addLayout(hdrRow);
    connInfo->addWidget(s300InfoLabel_);
    connRow->addLayout(connInfo, 1);

    s300ConnectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Connect"), connCard);
    s300ConnectBtn_->setObjectName(QStringLiteral("DeviceMgmtS300ConnectBtn"));
    s300ConnectBtn_->setProperty("variant", QStringLiteral("primary"));
    s300AdvancedBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Diagnostics and Maintenance..."), connCard);
    s300AdvancedBtn_->setProperty("variant", QStringLiteral("secondary"));
    IconManager::instance().bind(s300AdvancedBtn_, QStringLiteral("wrench"), 16);
    connRow->addWidget(s300ConnectBtn_);
    connRow->addWidget(s300AdvancedBtn_);
    lay->addWidget(connCard);

    auto *cfgCard = new QFrame(body);
    cfgCard->setObjectName(QStringLiteral("PanelCard"));
    auto *cfgLay = new QVBoxLayout(cfgCard);
    cfgLay->setContentsMargins(12, 10, 12, 10);
    cfgLay->setSpacing(8);
    auto *cfgTitle = new QLabel(QCoreApplication::translate("CtStudio", "COM Connection & Deployment Identity"), cfgCard);
    cfgTitle->setObjectName(QStringLiteral("SectionHeading"));
    cfgLay->addWidget(cfgTitle);

    auto *form = new QFormLayout;
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    form->setHorizontalSpacing(12);
    form->setVerticalSpacing(6);

    s300RealCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable real X-RAY WorX COM hardware"), cfgCard);
    form->addRow(QString(), s300RealCheck_);

    s300IpEdit_ = new QLineEdit(cfgCard);
    s300IpEdit_->setPlaceholderText(QStringLiteral("192.168.26.250"));
    form->addRow(QCoreApplication::translate("CtStudio", "Tube PLC IP Address"), s300IpEdit_);

    s300ProgIdEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "COM ProgID"), s300ProgIdEdit_);

    s300SerialEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "Expected Serial Number"), s300SerialEdit_);

    s300TubeInterlockCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Allow tube-internal PLC interlock without external Safety IO (R01 opt-in)"),
        cfgCard);
    form->addRow(QString(), s300TubeInterlockCheck_);
    cfgLay->addLayout(form);

    auto *btnRow = new QHBoxLayout;
    btnRow->addStretch(1);
    s300SaveBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply and Save"), cfgCard);
    s300SaveBtn_->setProperty("variant", QStringLiteral("primary"));
    btnRow->addWidget(s300SaveBtn_);
    cfgLay->addLayout(btnRow);
    lay->addWidget(cfgCard);
    lay->addStretch(1);

    connect(s300ConnectBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const bool connected = (runtime_->s300().snapshot().connection == acq::ConnectionState::Connected);
        if (connected) {
            runAsync(
                QCoreApplication::translate("CtStudio", "Disconnecting X-RAY WorX S300..."),
                [rt = runtime_]() { return rt->devices().disconnectSource(acq::SourceId::S300); },
                QCoreApplication::translate("CtStudio", "X-RAY WorX S300 disconnected"));
        } else {
            runAsync(
                QCoreApplication::translate("CtStudio", "Connecting X-RAY WorX S300..."),
                [rt = runtime_]() { return rt->devices().connectSource(acq::SourceId::S300); },
                QCoreApplication::translate("CtStudio", "X-RAY WorX S300 connected"));
        }
    });

    connect(s300AdvancedBtn_, &QPushButton::clicked, this, [this]() {
        if (onOpenS300Advanced) onOpenS300Advanced(0);
    });

    connect(s300SaveBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        auto opts = runtime_->s300().currentOptions();
        opts.useRealCom = s300RealCheck_->isChecked();
        opts.plcIpAddress = s300IpEdit_->text().trimmed().toStdString();
        opts.comProgId = s300ProgIdEdit_->text().trimmed().toStdString();
        opts.expectedSerial = s300SerialEdit_->text().trimmed().toStdString();
        opts.allowTubeInterlockWithoutSafetyIo = s300TubeInterlockCheck_->isChecked();
        if (opts.allowTubeInterlockWithoutSafetyIo) {
            const auto ans = QMessageBox::warning(
                this,
                QCoreApplication::translate("CtStudio", "Confirm Hardware Interlock Opt-In"),
                QCoreApplication::translate(
                    "CtStudio",
                    "You are enabling tube PLC hardware interlock gating without a separate SafetyIO adapter.\n"
                    "Ensure the radiation enclosure, door interlock loop, and E-Stop are physically wired to the X-RAY WorX PLC.\n"
                    "Continue saving this deployment setting?"),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No);
            if (ans != QMessageBox::Yes) {
                return;
            }
        }
        const auto res = runtime_->reconfigureS300(opts, true);
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QCoreApplication::translate("CtStudio", "S300 configuration saved to hardware.json")
                         : QString::fromUtf8(res.error.message.c_str()),
                !res.ok());
        }
        refreshFromRuntime();
    });

    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(body);
    return scroll;
}

QWidget *DeviceManagementPage::buildDetectorTab() {
    auto *body = new QWidget(this);
    auto *lay = new QVBoxLayout(body);
    lay->setContentsMargins(14, 14, 14, 14);
    lay->setSpacing(12);

    auto *connCard = new QFrame(body);
    connCard->setObjectName(QStringLiteral("PanelCard"));
    auto *connRow = new QHBoxLayout(connCard);
    connRow->setContentsMargins(12, 10, 12, 10);
    connRow->setSpacing(10);
    auto *connInfo = new QVBoxLayout;
    connInfo->setSpacing(3);
    auto *hdrRow = new QHBoxLayout;
    auto *ttl = new QLabel(QCoreApplication::translate("CtStudio", "Varex 4343HE Flat-Panel Detector"), connCard);
    ttl->setObjectName(QStringLiteral("SectionHeading"));
    d4343StateChip_ = new QLabel(connCard);
    d4343StateChip_->setObjectName(QStringLiteral("StatusChip"));
    hdrRow->addWidget(ttl);
    hdrRow->addWidget(d4343StateChip_);
    hdrRow->addStretch(1);
    d4343InfoLabel_ = new QLabel(connCard);
    d4343InfoLabel_->setObjectName(QStringLiteral("MetricTileSub"));
    d4343InfoLabel_->setWordWrap(true);
    connInfo->addLayout(hdrRow);
    connInfo->addWidget(d4343InfoLabel_);
    connRow->addLayout(connInfo, 1);

    d4343ConnectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Connect"), connCard);
    d4343ConnectBtn_->setObjectName(QStringLiteral("DeviceMgmtD4343ConnectBtn"));
    d4343ConnectBtn_->setProperty("variant", QStringLiteral("primary"));
    d4343AdvancedBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Diagnostics and Templates..."), connCard);
    d4343AdvancedBtn_->setProperty("variant", QStringLiteral("secondary"));
    IconManager::instance().bind(d4343AdvancedBtn_, QStringLiteral("wrench"), 16);
    connRow->addWidget(d4343ConnectBtn_);
    connRow->addWidget(d4343AdvancedBtn_);
    lay->addWidget(connCard);

    auto *cfgCard = new QFrame(body);
    cfgCard->setObjectName(QStringLiteral("PanelCard"));
    auto *cfgLay = new QVBoxLayout(cfgCard);
    cfgLay->setContentsMargins(12, 10, 12, 10);
    cfgLay->setSpacing(8);
    auto *cfgTitle = new QLabel(QCoreApplication::translate("CtStudio", "VCP SDK Directories & Deployment Identity"), cfgCard);
    cfgTitle->setObjectName(QStringLiteral("SectionHeading"));
    cfgLay->addWidget(cfgTitle);

    auto *form = new QFormLayout;
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    form->setHorizontalSpacing(12);
    form->setVerticalSpacing(6);

    d4343RealCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable real Varex VCP hardware"), cfgCard);
    form->addRow(QString(), d4343RealCheck_);

    d4343SerialEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "Expected Serial Number"), d4343SerialEdit_);

    d4343SdkDirEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "SDK Directory"),
                 makePathRow(d4343SdkDirEdit_, QCoreApplication::translate("CtStudio", "Select Varex SDK Directory"), true, cfgCard));

    d4343CfgDirEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "Config Directory"),
                 makePathRow(d4343CfgDirEdit_, QCoreApplication::translate("CtStudio", "Select Varex Config Directory"), true, cfgCard));

    d4343WorkDirEdit_ = new QLineEdit(cfgCard);
    form->addRow(QCoreApplication::translate("CtStudio", "Work Directory"),
                 makePathRow(d4343WorkDirEdit_, QCoreApplication::translate("CtStudio", "Select Varex Work Directory"), true, cfgCard));
    cfgLay->addLayout(form);

    auto *btnRow = new QHBoxLayout;
    btnRow->addStretch(1);
    d4343SaveBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply and Save"), cfgCard);
    d4343SaveBtn_->setProperty("variant", QStringLiteral("primary"));
    btnRow->addWidget(d4343SaveBtn_);
    cfgLay->addLayout(btnRow);
    lay->addWidget(cfgCard);
    lay->addStretch(1);

    connect(d4343ConnectBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const bool connected = (runtime_->d4343().snapshot().connection == acq::ConnectionState::Connected);
        if (connected) {
            runAsync(
                QCoreApplication::translate("CtStudio", "Disconnecting Varex 4343HE..."),
                [rt = runtime_]() { return rt->devices().disconnectDetector(acq::DetectorId::D4343); },
                QCoreApplication::translate("CtStudio", "Varex 4343HE disconnected"));
        } else {
            runAsync(
                QCoreApplication::translate("CtStudio", "Connecting Varex 4343HE..."),
                [rt = runtime_]() { return rt->devices().connectDetector(acq::DetectorId::D4343); },
                QCoreApplication::translate("CtStudio", "Varex 4343HE connected"));
        }
    });

    connect(d4343AdvancedBtn_, &QPushButton::clicked, this, [this]() {
        if (onOpenVarexAdvanced) onOpenVarexAdvanced(0);
    });

    connect(d4343SaveBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        auto opts = runtime_->d4343().options();
        opts.useRealHardware = d4343RealCheck_->isChecked();
        opts.expectedSerial = d4343SerialEdit_->text().trimmed().toStdString();
        opts.sdkDirectory = std::filesystem::path(d4343SdkDirEdit_->text().trimmed().toStdWString());
        opts.configDirectory = std::filesystem::path(d4343CfgDirEdit_->text().trimmed().toStdWString());
        opts.workDirectory = std::filesystem::path(d4343WorkDirEdit_->text().trimmed().toStdWString());
        const auto res = runtime_->reconfigureD4343(opts, true);
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QCoreApplication::translate("CtStudio", "4343HE configuration saved to hardware.json")
                         : QString::fromUtf8(res.error.message.c_str()),
                !res.ok());
        }
        refreshFromRuntime();
    });

    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(body);
    return scroll;
}

void DeviceManagementPage::loadAllConfigsFromRuntime() {
    if (!runtime_) return;
    if (const auto mot = runtime_->motionAdapter().currentOpcUaOptions()) {
        plcRealCheck_->setChecked(true);
        plcEndpointEdit_->setText(QString::fromStdString(mot->endpointUrl));
        const int idx = plcAuthCombo_->findData(mot->anonymousAuthentication ? QStringLiteral("anonymous") : QStringLiteral("username"));
        if (idx >= 0) plcAuthCombo_->setCurrentIndex(idx);
        plcCredEdit_->setText(QString::fromStdString(mot->credentialTarget));
        plcNamespaceEdit_->setText(QString::fromStdString(mot->namespaceUri));
        plcServerUriEdit_->setText(QString::fromStdString(mot->expectedServerUri));
        plcClientCertEdit_->setText(QString::fromStdWString(mot->clientCertificate.wstring()));
        plcClientKeyEdit_->setText(QString::fromStdWString(mot->clientPrivateKey.wstring()));
        plcServerCertEdit_->setText(QString::fromStdWString(mot->trustedServerCertificate.wstring()));
        plcControlEnabledCheck_->setChecked(mot->controlEnabled);
        plcTrFullRotCheck_->setChecked(mot->trFullRotationEnabled);
        plcLinearLimitSpin_->setValue(mot->commissioningSpeedLimit);
        plcTrLimitSpin_->setValue(mot->trSpeedLimitDegPerSecond);
        plcTgLimitSpin_->setValue(mot->tgSpeedLimitDegPerSecond);
    } else {
        plcRealCheck_->setChecked(false);
        plcNamespaceEdit_->setText(QStringLiteral("urn:BeckhoffAutomation:Ua:PLC1"));
        plcServerUriEdit_->setText(QStringLiteral("urn:BeckhoffAutomation:TcOpcUaServer"));
        plcCredEdit_->setText(QStringLiteral("CTStudio/OPCUA/Motion"));
        plcLinearLimitSpin_->setValue(0.5);
        plcTrLimitSpin_->setValue(0.5);
        plcTgLimitSpin_->setValue(15.0);
    }

    const auto s300 = runtime_->s300().currentOptions();
    s300RealCheck_->setChecked(s300.useRealCom);
    s300IpEdit_->setText(QString::fromStdString(s300.plcIpAddress));
    s300ProgIdEdit_->setText(QString::fromStdString(s300.comProgId));
    s300SerialEdit_->setText(QString::fromStdString(s300.expectedSerial));
    s300TubeInterlockCheck_->setChecked(s300.allowTubeInterlockWithoutSafetyIo);

    const auto d4343 = runtime_->d4343().options();
    d4343RealCheck_->setChecked(d4343.useRealHardware);
    d4343SerialEdit_->setText(QString::fromStdString(d4343.expectedSerial));
    d4343SdkDirEdit_->setText(QString::fromStdWString(d4343.sdkDirectory.wstring()));
    d4343CfgDirEdit_->setText(QString::fromStdWString(d4343.configDirectory.wstring()));
    d4343WorkDirEdit_->setText(QString::fromStdWString(d4343.workDirectory.wstring()));

    configsLoaded_ = true;
}

void DeviceManagementPage::runAsync(const QString &busyMsg,
                                    std::function<acq::CommandResult()> work,
                                    const QString &okMsg) {
    if (!runtime_ || opInFlight_.exchange(true, std::memory_order_acq_rel)) return;
    if (opWorker_.joinable()) opWorker_.join();
    if (onStatusFeedback && !busyMsg.isEmpty()) onStatusFeedback(busyMsg, false);
    refreshFromRuntime();
    auto alive = alive_;
    opWorker_ = std::thread([this, alive, work = std::move(work), okMsg]() {
        const auto res = work();
        opInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res, okMsg]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (onStatusFeedback) {
                        onStatusFeedback(
                            res.ok() ? okMsg : QString::fromUtf8(res.error.message.c_str()),
                            !res.ok());
                    }
                    refreshFromRuntime();
                },
                Qt::QueuedConnection);
        }
    });
}

void DeviceManagementPage::refreshFromRuntime() {
    if (!runtime_) return;
    if (!configsLoaded_) loadAllConfigsFromRuntime();

    const bool busy = opInFlight_.load(std::memory_order_acquire);
    const bool engineer = runtime_->devices().currentRole() != acq::UserRole::Operator &&
                          !runtime_->devices().isSessionLocked();

    // Motion PLC status
    const auto mot = runtime_->motionAdapter().snapshot();
    const bool plcConn = mot.connection == acq::ConnectionState::Connected;
    const bool plcLinked = plcConn || mot.connection == acq::ConnectionState::Connecting || mot.reconnectPending;
    const QString plcStateText = mot.identity.simulated
                                     ? QCoreApplication::translate("CtStudio", "Simulated")
                                     : (plcConn ? QCoreApplication::translate("CtStudio", "Online")
                                                : (mot.reconnectPending
                                                       ? QCoreApplication::translate("CtStudio", "Reconnecting")
                                                       : QCoreApplication::translate("CtStudio", "Offline")));
    const QString plcChipKind = plcConn ? QStringLiteral("ok")
                                        : (mot.reconnectPending ? QStringLiteral("warn") : QStringLiteral("muted"));
    setChipState(heroPlcChip_, QCoreApplication::translate("CtStudio", "PLC: %1").arg(plcStateText), plcChipKind);
    setChipState(plcStateChip_, plcStateText, plcChipKind);
    ui::setTextIfChanged(
        plcInfoLabel_,
        QCoreApplication::translate("CtStudio", "Mode: %1 · Control writes: %2 · %3")
            .arg(mot.identity.simulated ? QCoreApplication::translate("CtStudio", "Simulated")
                                        : QStringLiteral("OPC-UA"),
                 mot.controlEnabled ? QCoreApplication::translate("CtStudio", "Enabled")
                                    : QCoreApplication::translate("CtStudio", "Read-Only"),
                 QString::fromStdString(mot.connectionDetail.empty() ? mot.identity.model : mot.connectionDetail)));
    ui::setTextIfChanged(plcConnectBtn_, plcLinked ? QCoreApplication::translate("CtStudio", "Disconnect")
                                                   : QCoreApplication::translate("CtStudio", "Connect"));
    IconManager::instance().bindDynamic(
        plcConnectBtn_, plcLinked ? QStringLiteral("plug_disconnected") : QStringLiteral("plug_connected"), 16);
    ui::setEnabledIfChanged(plcConnectBtn_, !busy);
    ui::setEnabledIfChanged(plcSaveBtn_, engineer && !busy && !plcLinked);

    // S300 status
    const auto src = runtime_->s300().snapshot();
    const bool srcConn = src.connection == acq::ConnectionState::Connected;
    const QString srcStateText = srcConn
                                     ? (src.xrayActualOn.value_or(false)
                                            ? QStringLiteral("\u2622 ") + QCoreApplication::translate("CtStudio", "X-RAY ON")
                                            : (src.identity.simulated ? QCoreApplication::translate("CtStudio", "Simulated")
                                                                      : QCoreApplication::translate("CtStudio", "Online")))
                                     : QCoreApplication::translate("CtStudio", "Offline");
    const QString srcChipKind = src.xrayActualOn.value_or(false) ? QStringLiteral("fault")
                                                                 : (srcConn ? QStringLiteral("ok") : QStringLiteral("muted"));
    setChipState(heroSrcChip_, QCoreApplication::translate("CtStudio", "Source: %1").arg(srcStateText), srcChipKind);
    setChipState(s300StateChip_, srcStateText, srcChipKind);
    ui::setTextIfChanged(
        s300InfoLabel_,
        QCoreApplication::translate("CtStudio", "S/N: %1 · Interlock: %2 · Firmware: %3")
            .arg(QString::fromStdString(src.identity.serialNumber.empty() ? "-" : src.identity.serialNumber),
                 src.sourceInterlockOk ? QCoreApplication::translate("CtStudio", "Closed")
                                       : QCoreApplication::translate("CtStudio", "Open"),
                 QString::fromStdString(src.identity.sdkOrFirmwareVersion.empty() ? "-" : src.identity.sdkOrFirmwareVersion)));
    ui::setTextIfChanged(s300ConnectBtn_, srcConn ? QCoreApplication::translate("CtStudio", "Disconnect")
                                                  : QCoreApplication::translate("CtStudio", "Connect"));
    IconManager::instance().bindDynamic(
        s300ConnectBtn_, srcConn ? QStringLiteral("plug_disconnected") : QStringLiteral("plug_connected"), 16);
    ui::setEnabledIfChanged(s300ConnectBtn_, !busy);
    ui::setEnabledIfChanged(s300SaveBtn_, engineer && !busy && !srcConn);

    // D4343 status
    const auto det = runtime_->d4343().snapshot();
    const bool detConn = det.connection == acq::ConnectionState::Connected;
    const QString detStateText = detConn
                                     ? (det.acquiring ? QCoreApplication::translate("CtStudio", "Acquiring")
                                                      : (det.calibrating ? QCoreApplication::translate("CtStudio", "Calibrating")
                                                                         : (det.identity.simulated
                                                                                ? QCoreApplication::translate("CtStudio", "Simulated")
                                                                                : QCoreApplication::translate("CtStudio", "Online"))))
                                     : QCoreApplication::translate("CtStudio", "Offline");
    const QString detChipKind = (det.acquiring || det.calibrating) ? QStringLiteral("warn")
                                                                   : (detConn ? QStringLiteral("ok") : QStringLiteral("muted"));
    setChipState(heroDetChip_, QCoreApplication::translate("CtStudio", "Detector: %1").arg(detStateText), detChipKind);
    setChipState(d4343StateChip_, detStateText, detChipKind);
    ui::setTextIfChanged(
        d4343InfoLabel_,
        QCoreApplication::translate("CtStudio", "S/N: %1 · Model: %2 · SDK: %3")
            .arg(QString::fromStdString(det.identity.serialNumber.empty() ? "-" : det.identity.serialNumber),
                 QString::fromStdString(det.identity.model.empty() ? "Varex 4343HE" : det.identity.model),
                 QString::fromStdString(det.identity.sdkOrFirmwareVersion.empty() ? "-" : det.identity.sdkOrFirmwareVersion)));
    ui::setTextIfChanged(d4343ConnectBtn_, detConn ? QCoreApplication::translate("CtStudio", "Disconnect")
                                                   : QCoreApplication::translate("CtStudio", "Connect"));
    IconManager::instance().bindDynamic(
        d4343ConnectBtn_, detConn ? QStringLiteral("plug_disconnected") : QStringLiteral("plug_connected"), 16);
    ui::setEnabledIfChanged(d4343ConnectBtn_, !busy);
    ui::setEnabledIfChanged(d4343SaveBtn_, engineer && !busy && !detConn);

    ui::setEnabledIfChanged(connectAllBtn_, !busy);
    ui::setEnabledIfChanged(disconnectAllBtn_, !busy);
}

} // namespace ct
