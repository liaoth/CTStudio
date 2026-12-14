#include "ui/components/StatusPanels.h"
#include "ui/components/StatusPanelsInternal.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMetaObject>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QVBoxLayout>

namespace ct {

SourceControlPanel::SourceControlPanel(acq::AcquisitionRuntime *runtime,
                                       QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);

    auto *body = new QWidget;
    body->setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(body);
    ui::bindStandardLayout(layout);

    layout->addWidget(ui::buildPanelHeader(
        QCoreApplication::translate("CtStudio", "X-ray Source Control"),
        QString(),
        &led_, &identityBadge_, body));

    auto *pairCard = new QFrame(body);
    pairCard->setObjectName(QStringLiteral("PanelCard"));
    auto *pairLayout = new QVBoxLayout(pairCard);
    ui::bindStandardLayout(pairLayout, false);

    activePairLabel_ = new QLabel(pairCard);
    activePairLabel_->setObjectName(QStringLiteral("PanelValue"));
    interlockLabel_ = new QLabel(pairCard);
    interlockLabel_->setObjectName(QStringLiteral("PanelSubtitle"));

    auto *switchRow = new QHBoxLayout;
    pairCombo_ = new QComboBox(pairCard);
    pairCombo_->setObjectName(QStringLiteral("PairSelectCombo"));
    detail::panels::configureFlexibleCombo(pairCombo_);
    pairCombo_->addItem(QCoreApplication::translate("CtStudio", "300kV Area (4343HE)"),
                        static_cast<int>(acq::PairId::P300_AREA));
    pairCombo_->addItem(QCoreApplication::translate("CtStudio", "300kV Linear"),
                        static_cast<int>(acq::PairId::P300_LINE));
    pairCombo_->addItem(QCoreApplication::translate("CtStudio", "600kV Area (4343HE)"),
                        static_cast<int>(acq::PairId::P600_AREA));
    pairCombo_->addItem(QCoreApplication::translate("CtStudio", "600kV Linear"),
                        static_cast<int>(acq::PairId::P600_LINE));
    switchBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Switch Pair"), pairCard);
    switchBtn_->setProperty("variant", QStringLiteral("secondary"));
    switchRow->addWidget(pairCombo_, 1);
    switchRow->addWidget(switchBtn_);

    pairLayout->addWidget(activePairLabel_);
    pairLayout->addWidget(interlockLabel_);
    pairLayout->addLayout(switchRow);
    layout->addWidget(pairCard);

    auto *srcCard = new QFrame(body);
    srcCard->setObjectName(QStringLiteral("PanelCard"));
    auto *form = new QFormLayout(srcCard);
    ui::bindStandardLayout(form, false);

    viewSourceCombo_ = new QComboBox(srcCard);
    detail::panels::configureFlexibleCombo(viewSourceCombo_);
    viewSourceCombo_->addItem(QCoreApplication::translate("CtStudio", "S300 · 300kV Micro-focus (X-COM)"),
                              static_cast<int>(acq::SourceId::S300));
    viewSourceCombo_->addItem(QCoreApplication::translate("CtStudio", "S600 · 600kV High-Energy Dual-focus"),
                              static_cast<int>(acq::SourceId::S600));
    form->addRow(QCoreApplication::translate("CtStudio", "View Source"), viewSourceCombo_);

    kvSpin_ = new QDoubleSpinBox(srcCard);
    kvSpin_->setRange(20.0, 600.0);
    kvSpin_->setSuffix(QStringLiteral(" kV"));
    kvSpin_->setValue(120.0);
    form->addRow(QCoreApplication::translate("CtStudio", "Set Voltage"), kvSpin_);

    uaSpin_ = new QDoubleSpinBox(srcCard);
    uaSpin_->setRange(5.0, 5000.0);
    uaSpin_->setSuffix(QStringLiteral(" µA"));
    uaSpin_->setValue(150.0);
    form->addRow(QCoreApplication::translate("CtStudio", "Set Current"), uaSpin_);

    focusCombo_ = new QComboBox(srcCard);
    detail::panels::configureFlexibleCombo(focusCombo_);
    focusCombo_->addItem(QCoreApplication::translate("CtStudio", "Small Focus (Small)"),
                         static_cast<int>(acq::FocalSpot::Small));
    focusCombo_->addItem(QCoreApplication::translate("CtStudio", "Large Focus (Large)"),
                         static_cast<int>(acq::FocalSpot::Large));
    form->addRow(QCoreApplication::translate("CtStudio", "Focal Spot"), focusCombo_);

    actualKvUaLabel_ = new QLabel(QStringLiteral("0.0 kV / 0.0 µA"), srcCard);
    actualKvUaLabel_->setObjectName(QStringLiteral("PanelValue"));
    form->addRow(QCoreApplication::translate("CtStudio", "Measured Readback"), actualKvUaLabel_);

    xrayStateLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "X-Ray Off"), srcCard);
    xrayStateLabel_->setObjectName(QStringLiteral("PanelValue"));
    form->addRow(QCoreApplication::translate("CtStudio", "Beam / Ready"), xrayStateLabel_);

    qualityLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Online"), srcCard);
    qualityLabel_->setObjectName(QStringLiteral("PanelValue"));
    form->addRow(QCoreApplication::translate("CtStudio", "Comm Status"), qualityLabel_);

    flashoverLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "0 events · Unlocked"), srcCard);
    flashoverLabel_->setObjectName(QStringLiteral("PanelValue"));
    form->addRow(QCoreApplication::translate("CtStudio", "Arcing Monitor"), flashoverLabel_);

    auto *btnRow1 = new QHBoxLayout;
    applyParamBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply Params"), srcCard);
    warmupBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Warmup / Prepare"), srcCard);
    warmupBtn_->setProperty("variant", QStringLiteral("secondary"));
    btnRow1->addWidget(applyParamBtn_);
    btnRow1->addWidget(warmupBtn_);
    form->addRow(btnRow1);

    auto *btnRow2 = new QHBoxLayout;
    xrayOffBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "X-Ray Off Now"), srcCard);
    ui::styleStopButton(xrayOffBtn_);
    FaultResetBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Fault Reset"), srcCard);
    FaultResetBtn_->setProperty("variant", QStringLiteral("secondary"));
    btnRow2->addWidget(xrayOffBtn_);
    btnRow2->addWidget(FaultResetBtn_);
    form->addRow(btnRow2);

    layout->addWidget(srcCard);
    layout->addStretch(1);
    auto *srcScroll = ui::wrapScrollableBody(body, this);
    srcScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    outer->addWidget(srcScroll);

    connect(switchBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto target = static_cast<acq::PairId>(pairCombo_->currentData().toInt());
        if (onRequestPairSwitch) {
            onRequestPairSwitch(target);
            refreshFromRuntime();
        } else {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Safely stopping devices and switching pair to %1...")
                    .arg(QString::fromLatin1(acq::toString(target))),
                [rt = runtime_, target]() {
                    return rt->devices().requestSwitchPair(target, false);
                },
                QCoreApplication::translate("CtStudio", "Switched active pair to %1")
                    .arg(QString::fromLatin1(acq::toString(target))));
        }
    });

    connect(viewSourceCombo_, &QComboBox::currentIndexChanged, this,
            [this](int) { refreshFromRuntime(); });

    connect(applyParamBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto sid = static_cast<acq::SourceId>(viewSourceCombo_->currentData().toInt());
        const double kv = kvSpin_->value();
        const double ua = uaSpin_->value();
        const auto spot = static_cast<acq::FocalSpot>(focusCombo_->currentData().toInt());
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Applying and verifying X-ray source parameters..."),
            [rt = runtime_, sid, kv, ua, spot]() {
                auto res = rt->devices().setSourceParameters(sid, kv, ua);
                if (res.ok() && sid == acq::SourceId::S600) {
                    res = rt->devices().selectS600Focus(spot);
                }
                return res;
            },
            QCoreApplication::translate("CtStudio", "Source parameters applied and verified"));
    });

    connect(warmupBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto sid = static_cast<acq::SourceId>(viewSourceCombo_->currentData().toInt());
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Running source StartUp warmup (click \"X-Ray Off Now\" or press F12 anytime to abort)..."),
            [rt = runtime_, sid]() {
                return rt->devices().runSourceMaintenance(
                    sid, acq::SourceMaintenanceKind::StartUp);
            },
            QCoreApplication::translate("CtStudio", "Source StartUp warmup completed"),
            true);
    });

    connect(xrayOffBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        (void)runtime_->acquisition().requestStopOrAbort("SourceControlPanel manual X-Ray OFF");
        if (emergencyInFlight_.exchange(true)) return;
        if (emergencyWorker_.joinable()) {
            emergencyWorker_.join();
        }
        auto alive = alive_;
        acq::AcquisitionRuntime *rt = runtime_;
        emergencyWorker_ = std::thread([this, alive, rt]() {
            const auto res = rt->devices().manualXRayOffAll();
            emergencyInFlight_.store(false, std::memory_order_release);
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [this, alive, res]() {
                        if (!alive->load(std::memory_order_acquire)) return;
                        if (onStatusFeedback) {
                            onStatusFeedback(
                                res.ok() ? QCoreApplication::translate("CtStudio", "Both X-ray sources confirmed safely turned off")
                                         : QString::fromStdString(res.error.message),
                                !res.ok());
                        }
                        refreshFromRuntime();
                    },
                    Qt::QueuedConnection);
            }
        });
    });

    connect(FaultResetBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Executing hardware fault reset and safety re-check..."),
            [rt = runtime_]() { return rt->devices().resetDeviceFaultsAndRecover(); },
            QCoreApplication::translate("CtStudio", "Hardware fault reset and safety re-check passed"));
    });

    refreshFromRuntime();
}

SourceControlPanel::~SourceControlPanel() {
    alive_->store(false, std::memory_order_release);
    if (maintInFlight_.load(std::memory_order_acquire) && runtime_) {
        (void)runtime_->devices().manualXRayOffAll();
    }
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    if (emergencyWorker_.joinable()) {
        emergencyWorker_.join();
    }
}

void SourceControlPanel::runAsyncOp(const QString &busyMessage,
                                    std::function<acq::CommandResult()> work,
                                    const QString &successMessage,
                                    bool isMaintenance) {
    if (!runtime_) return;
    if (opInFlight_.exchange(true, std::memory_order_acq_rel)) {
        if (onStatusFeedback) {
            onStatusFeedback(QCoreApplication::translate("CtStudio", "An X-ray source operation is already in progress, please wait..."), true);
        }
        return;
    }
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    if (isMaintenance) maintInFlight_.store(true, std::memory_order_release);
    if (onStatusFeedback && !busyMessage.isEmpty()) {
        onStatusFeedback(busyMessage, false);
    }
    refreshFromRuntime();

    auto alive = alive_;
    opWorker_ = std::thread([this, alive, work = std::move(work), successMessage, isMaintenance]() {
        const auto res = work();
        if (isMaintenance) maintInFlight_.store(false, std::memory_order_release);
        opInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res, successMessage]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (onStatusFeedback) {
                        onStatusFeedback(
                            res.ok() ? successMessage : QString::fromStdString(res.error.message),
                            !res.ok());
                    }
                    refreshFromRuntime();
                },
                Qt::QueuedConnection);
        }
    });
}

void SourceControlPanel::refreshFromRuntime() {
    if (!runtime_) return;
    const auto activePair = runtime_->devices().activePair();
    const auto sysState = runtime_->devices().systemState();
    const auto gate = runtime_->devices().evaluateRuntimeSafetyGate();

    ui::setTextIfChanged(
        activePairLabel_,
        QCoreApplication::translate("CtStudio", "Active Pair: %1 · %2")
            .arg(detail::panels::friendlyPairName(activePair),
                 detail::panels::friendlySystemState(sysState)));
    ui::setTextIfChanged(
        interlockLabel_,
        gate.ok() ? QCoreApplication::translate("CtStudio", "Interlock OK (Door / E-Stop / Cooling)")
                  : QCoreApplication::translate("CtStudio", "Interlock Blocked: %1").arg(QString::fromStdString(gate.message)));
    if (!pairCombo_->hasFocus()) {
        const int idx = pairCombo_->findData(static_cast<int>(activePair));
        if (idx >= 0 && pairCombo_->currentIndex() != idx) {
            QSignalBlocker blocker(pairCombo_);
            pairCombo_->setCurrentIndex(idx);
        }
    }

    const auto sid = static_cast<acq::SourceId>(viewSourceCombo_->currentData().toInt());
    auto *src = runtime_->devices().source(sid);
    if (!src) return;
    const auto snap = src->snapshot();

    ui::setTextIfChanged(
        identityBadge_,
        snap.identity.simulated ? QCoreApplication::translate("CtStudio", "Simulated")
                                : QCoreApplication::translate("CtStudio", "Hardware"));
    ui::setToolTipIfChanged(
        identityBadge_,
        QCoreApplication::translate("CtStudio", "X-ray Source %1 · Serial %2")
            .arg(QString::fromStdString(snap.identity.logicalId),
                 QString::fromStdString(snap.identity.serialNumber)));

    QString ledState = QStringLiteral("ready");
    if (sysState == acq::SystemState::FaultLocked || !gate.ok() || snap.isLockingXray) {
        ledState = QStringLiteral("fault");
    } else if (snap.xrayActualOn.value_or(false) || snap.identity.simulated) {
        ledState = QStringLiteral("demo");
    }
    if (led_->property("status").toString() != ledState) {
        led_->setProperty("status", ledState);
        ui::repolishWidget(led_);
    }

    ui::setTextIfChanged(
        actualKvUaLabel_,
        QStringLiteral("%1 kV / %2 µA · %3")
            .arg(snap.actualKv, 0, 'f', 1)
            .arg(snap.actualMicroAmp, 0, 'f', 1)
            .arg(detail::panels::friendlyFocus(snap.actualFocus)));

    const QString onStr = !snap.xrayActualOn.has_value()
                              ? QCoreApplication::translate("CtStudio", "Unknown State")
                              : (*snap.xrayActualOn ? QCoreApplication::translate("CtStudio", "X-Ray On")
                                                     : QCoreApplication::translate("CtStudio", "X-Ray Off"));
    ui::setTextIfChanged(
        xrayStateLabel_,
        QStringLiteral("%1 · %2")
            .arg(onStr, snap.xrayReady ? QCoreApplication::translate("CtStudio", "Ready for Beam")
                                       : QCoreApplication::translate("CtStudio", "Not Ready")));
    ui::setTextIfChanged(qualityLabel_, detail::panels::friendlyQuality(snap.quality));
    ui::setTextIfChanged(
        flashoverLabel_,
        QCoreApplication::translate("CtStudio", "%1 events · %2")
            .arg(snap.flashoverCount)
            .arg(snap.isLockingXray ? QCoreApplication::translate("CtStudio", "Beam Locked")
                                    : QCoreApplication::translate("CtStudio", "Normal")));

    const bool isActiveSrc = (acq::pairSource(activePair) == sid);
    const bool idle = (sysState == acq::SystemState::Idle);
    const bool canControl = (runtime_->devices().currentRole() != acq::UserRole::Operator);
    const bool opBusy = opInFlight_.load(std::memory_order_acquire);
    ui::setEnabledIfChanged(focusCombo_, canControl && sid == acq::SourceId::S600 && isActiveSrc && idle && !opBusy);
    ui::setToolTipIfChanged(
        focusCombo_,
        !canControl ? QCoreApplication::translate("CtStudio", "Current role is Operator; modifying X-ray source parameters is forbidden")
                    : (sid == acq::SourceId::S600
                           ? QCoreApplication::translate("CtStudio", "Select S600 Small/Large focal spot (editable only when Idle and X-Ray Off)")
                           : QCoreApplication::translate("CtStudio", "S300 micro-focus source has no focal spot switching")));
    ui::setEnabledIfChanged(applyParamBtn_, canControl && isActiveSrc && idle && !opBusy);
    ui::setEnabledIfChanged(warmupBtn_, canControl && isActiveSrc && idle && !opBusy);
    ui::setEnabledIfChanged(FaultResetBtn_, !opBusy);
    ui::setEnabledIfChanged(switchBtn_, canControl && !opBusy && sysState != acq::SystemState::Switching);
    ui::setEnabledIfChanged(xrayOffBtn_, true);
}

} // namespace ct
