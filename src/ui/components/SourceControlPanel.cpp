#include "ui/components/StatusPanels.h"
#include "ui/components/StatusPanelsInternal.h"
#include "ui/theme/IconManager.h"

#include <QAbstractItemView>
#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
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
        QCoreApplication::translate("CtStudio", "X-ray Source"),
        QString(),
        &led_, &identityBadge_, body));

    // Active pair switcher (single crisp row)
    auto *pairRow = new QHBoxLayout;
    pairRow->setContentsMargins(0, 0, 0, 0);
    pairRow->setSpacing(6);
    pairCombo_ = new QComboBox(body);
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
    switchBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Switch"), body);
    switchBtn_->setProperty("variant", QStringLiteral("secondary"));
    pairRow->addWidget(pairCombo_, 1);
    pairRow->addWidget(switchBtn_);
    layout->addLayout(pairRow);

    // Compact live telemetry tile (high-signal readback + semantic chips)
    readoutTile_ = new QFrame(body);
    readoutTile_->setObjectName(QStringLiteral("MetricTile"));
    auto *tileCol = new QVBoxLayout(readoutTile_);
    tileCol->setContentsMargins(10, 8, 10, 8);
    tileCol->setSpacing(6);

    auto *readRow = new QHBoxLayout;
    readRow->setContentsMargins(0, 0, 0, 0);
    readRow->setSpacing(6);
    actualKvUaLabel_ = new QLabel(QStringLiteral("0.0 kV · 0.0 µA"), readoutTile_);
    actualKvUaLabel_->setObjectName(QStringLiteral("MetricTileValueCompact"));
    beamChip_ = new QLabel(QCoreApplication::translate("CtStudio", "X-Ray Off"), readoutTile_);
    beamChip_->setObjectName(QStringLiteral("StatusChip"));
    readRow->addWidget(actualKvUaLabel_, 1);
    readRow->addWidget(beamChip_, 0, Qt::AlignVCenter);
    tileCol->addLayout(readRow);

    auto *chipRow = new QHBoxLayout;
    chipRow->setContentsMargins(0, 0, 0, 0);
    chipRow->setSpacing(6);
    accessChip_ = new QLabel(readoutTile_);
    accessChip_->setObjectName(QStringLiteral("StatusChip"));
    healthChip_ = new QLabel(readoutTile_);
    healthChip_->setObjectName(QStringLiteral("StatusChip"));
    interlockChip_ = new QLabel(readoutTile_);
    interlockChip_->setObjectName(QStringLiteral("StatusChip"));
    chipRow->addWidget(accessChip_);
    chipRow->addWidget(healthChip_);
    chipRow->addWidget(interlockChip_);
    chipRow->addStretch(1);
    tileCol->addLayout(chipRow);

    warningNote_ = new QLabel(readoutTile_);
    warningNote_->setObjectName(QStringLiteral("PanelNote"));
    warningNote_->setProperty("semanticRole", QStringLiteral("error"));
    warningNote_->setWordWrap(true);
    warningNote_->setVisible(false);
    tileCol->addWidget(warningNote_);
    layout->addWidget(readoutTile_);

    // Compact parameter & emission control section (Connect/Config live in Device Management Page)
    auto *ctrlCard = new QFrame(body);
    ctrlCard->setObjectName(QStringLiteral("PanelCard"));
    auto *ctrlCol = new QVBoxLayout(ctrlCard);
    ctrlCol->setContentsMargins(0, 8, 0, 0);
    ctrlCol->setSpacing(8);

    auto *spinGrid = new QGridLayout;
    spinGrid->setContentsMargins(0, 0, 0, 0);
    spinGrid->setHorizontalSpacing(8);
    spinGrid->setVerticalSpacing(4);
    auto *kvLbl = new QLabel(QCoreApplication::translate("CtStudio", "Voltage"), ctrlCard);
    kvLbl->setObjectName(QStringLiteral("PanelField"));
    auto *uaLbl = new QLabel(QCoreApplication::translate("CtStudio", "Current"), ctrlCard);
    uaLbl->setObjectName(QStringLiteral("PanelField"));
    kvSpin_ = new QDoubleSpinBox(ctrlCard);
    kvSpin_->setRange(20.0, 300.0);
    kvSpin_->setDecimals(1);
    kvSpin_->setSuffix(QStringLiteral(" kV"));
    kvSpin_->setValue(120.0);
    uaSpin_ = new QDoubleSpinBox(ctrlCard);
    uaSpin_->setRange(5.0, 1000.0);
    uaSpin_->setDecimals(1);
    uaSpin_->setSuffix(QStringLiteral(" µA"));
    uaSpin_->setValue(150.0);
    spinGrid->addWidget(kvLbl, 0, 0);
    spinGrid->addWidget(uaLbl, 0, 1);
    spinGrid->addWidget(kvSpin_, 1, 0);
    spinGrid->addWidget(uaSpin_, 1, 1);
    spinGrid->setColumnStretch(0, 1);
    spinGrid->setColumnStretch(1, 1);
    ctrlCol->addLayout(spinGrid);

    // S600-only focal spot selector (hidden on S300!)
    focusRowWidget_ = new QWidget(ctrlCard);
    auto *focusRow = new QHBoxLayout(focusRowWidget_);
    focusRow->setContentsMargins(0, 0, 0, 0);
    focusRow->setSpacing(8);
    auto *focusLbl = new QLabel(QCoreApplication::translate("CtStudio", "Focal Spot"), focusRowWidget_);
    focusLbl->setObjectName(QStringLiteral("PanelField"));
    focusCombo_ = new QComboBox(focusRowWidget_);
    detail::panels::configureFlexibleCombo(focusCombo_);
    focusCombo_->addItem(QCoreApplication::translate("CtStudio", "Small Focus"),
                         static_cast<int>(acq::FocalSpot::Small));
    focusCombo_->addItem(QCoreApplication::translate("CtStudio", "Large Focus"),
                         static_cast<int>(acq::FocalSpot::Large));
    focusRow->addWidget(focusLbl);
    focusRow->addWidget(focusCombo_, 1);
    ctrlCol->addWidget(focusRowWidget_);

    auto *btnRow1 = new QHBoxLayout;
    btnRow1->setContentsMargins(0, 0, 0, 0);
    btnRow1->setSpacing(6);
    applyParamBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply Params"), ctrlCard);
    applyParamBtn_->setProperty("variant", QStringLiteral("primary"));
    warmupBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "StartUp Warmup"), ctrlCard);
    warmupBtn_->setProperty("variant", QStringLiteral("secondary"));
    btnRow1->addWidget(applyParamBtn_, 1);
    btnRow1->addWidget(warmupBtn_, 1);
    ctrlCol->addLayout(btnRow1);

    auto *btnRow2 = new QHBoxLayout;
    btnRow2->setContentsMargins(0, 0, 0, 0);
    btnRow2->setSpacing(6);
    xrayOffBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "X-Ray Off Now"), ctrlCard);
    ui::styleStopButton(xrayOffBtn_);
    FaultResetBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Fault Reset"), ctrlCard);
    FaultResetBtn_->setProperty("variant", QStringLiteral("secondary"));
    btnRow2->addWidget(xrayOffBtn_, 1);
    btnRow2->addWidget(FaultResetBtn_);
    ctrlCol->addLayout(btnRow2);

    layout->addWidget(ctrlCard);

    // 14-slot Filter Wheel (FILTER300 / PLC TG axis) placed directly inside Source dock
    filterCard_ = new QFrame(body);
    filterCard_->setObjectName(QStringLiteral("PanelCard"));
    auto *fltCol = new QVBoxLayout(filterCard_);
    fltCol->setContentsMargins(0, 6, 0, 0);
    fltCol->setSpacing(4);

    auto *fltHead = new QHBoxLayout;
    fltHead->setContentsMargins(0, 0, 0, 0);
    auto *fltTitle = new QLabel(QCoreApplication::translate("CtStudio", "Filter (FILTER300)"), filterCard_);
    fltTitle->setObjectName(QStringLiteral("SectionHeading"));
    filterActualChip_ = new QLabel(QCoreApplication::translate("CtStudio", "Slot 1"), filterCard_);
    filterActualChip_->setObjectName(QStringLiteral("StatusChip"));
    fltHead->addWidget(fltTitle);
    fltHead->addStretch(1);
    fltHead->addWidget(filterActualChip_);
    fltCol->addLayout(fltHead);

    auto *fltRow = new QHBoxLayout;
    fltRow->setContentsMargins(0, 0, 0, 0);
    fltRow->setSpacing(6);
    filterCombo_ = new QComboBox(filterCard_);
    filterCombo_->setObjectName(QStringLiteral("SourceFilterCombo"));
    detail::panels::configureFlexibleCombo(filterCombo_);
    if (runtime_ && runtime_->devices().filterChanger()) {
        const auto fs = runtime_->devices().filterChanger()->snapshot();
        for (const auto &s : fs.slotsInfo) {
            filterCombo_->addItem(
                QStringLiteral("%1. %2 (%3°)")
                    .arg(s.slotIndex)
                    .arg(QString::fromStdString(s.label))
                    .arg(s.positionDeg, 0, 'f', 2),
                s.slotIndex);
        }
        const bool fltReadyInit = (fs.connection == acq::ConnectionState::Connected) &&
                                  (fs.quality == acq::DataQuality::Fresh);
        if (fltReadyInit && fs.actualSlot > 0) {
            const int idx = filterCombo_->findData(fs.actualSlot);
            if (idx >= 0) {
                QSignalBlocker bf(filterCombo_);
                filterCombo_->setCurrentIndex(idx);
                lastSyncedFilterSlot_ = fs.actualSlot;
                filterInitialSynced_ = true;
            }
        }
    }
    filterApplyBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Switch"), filterCard_);
    filterApplyBtn_->setObjectName(QStringLiteral("SourceFilterApplyBtn"));
    filterApplyBtn_->setProperty("variant", QStringLiteral("secondary"));
    fltRow->addWidget(filterCombo_, 1);
    fltRow->addWidget(filterApplyBtn_);
    fltCol->addLayout(fltRow);
    layout->addWidget(filterCard_);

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

    connect(filterApplyBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const int slot = filterCombo_->currentData().toInt();
        const QString label = filterCombo_->currentText();
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Positioning filter wheel to %1...").arg(label),
            [rt = runtime_, slot]() { return rt->devices().selectS300FilterSlot(slot); },
            QCoreApplication::translate("CtStudio", "Filter positioned to %1").arg(label));
    });

    connect(focusCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
        if (!runtime_) return;
        const auto sid = acq::pairSource(runtime_->devices().activePair());
        auto *src = runtime_->devices().source(sid);
        if (!src) return;
        const auto snap = src->snapshot();
        const auto chosenFocus = static_cast<acq::FocalSpot>(focusCombo_->currentData().toInt());
        for (const auto &lim : snap.capabilities.focusLimits) {
            if (lim.spot == chosenFocus) {
                kvSpin_->setRange(lim.minKv, lim.maxKv);
                uaSpin_->setRange(lim.minMicroAmp, lim.maxMicroAmp);
                break;
            }
        }
    });

    connect(applyParamBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto sid = acq::pairSource(runtime_->devices().activePair());
        const double kv = kvSpin_->value();
        const double ua = uaSpin_->value();
        const auto spot = static_cast<acq::FocalSpot>(focusCombo_->currentData().toInt());
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Applying and verifying X-ray source parameters..."),
            [rt = runtime_, sid, kv, ua, spot]() {
                if (sid == acq::SourceId::S600) {
                    auto *s600 = rt->devices().source(acq::SourceId::S600);
                    const auto curSpot = s600 ? s600->snapshot().actualFocus : acq::FocalSpot::Small;
                    if (spot == acq::FocalSpot::Large && curSpot != acq::FocalSpot::Large) {
                        auto fRes = rt->devices().selectS600Focus(spot);
                        if (!fRes.ok()) return fRes;
                        return rt->devices().setSourceParameters(sid, kv, ua);
                    }
                    auto pRes = rt->devices().setSourceParameters(sid, kv, ua);
                    if (!pRes.ok()) return pRes;
                    if (spot != curSpot) {
                        return rt->devices().selectS600Focus(spot);
                    }
                    return pRes;
                }
                return rt->devices().setSourceParameters(sid, kv, ua);
            },
            QCoreApplication::translate("CtStudio", "Source parameters applied and verified"));
    });

    connect(warmupBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto sid = acq::pairSource(runtime_->devices().activePair());
        auto *src = runtime_->devices().source(sid);
        if (src && !src->snapshot().identity.simulated) {
            const auto ans = QMessageBox::warning(
                this,
                QCoreApplication::translate("CtStudio", "Confirm Tube Warmup"),
                QCoreApplication::translate("CtStudio",
                    "StartUp warmup may energize high voltage and emit X-rays.\n"
                    "Confirm shielding enclosure and interlocks are closed before proceeding?"),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No);
            if (ans != QMessageBox::Yes) return;
        }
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
    detachRuntime();
}

void SourceControlPanel::detachRuntime() {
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
    runtime_ = nullptr;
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

void SourceControlPanel::requestWarmup() {
    refreshFromRuntime();
    if (warmupBtn_->isEnabled()) warmupBtn_->click();
    else if (onStatusFeedback) onStatusFeedback(
        QCoreApplication::translate("CtStudio", "Warmup unavailable. Check source access and idle state."), true);
}

void SourceControlPanel::refreshFromRuntime() {
    if (!runtime_) return;
    const auto activePair = runtime_->devices().activePair();
    const auto sysState = runtime_->devices().systemState();
    const auto gate = runtime_->devices().evaluateRuntimeSafetyGate();
    const auto sid = acq::pairSource(activePair);
    const bool isS300 = (sid == acq::SourceId::S300);

    if (!pairCombo_->hasFocus()) {
        const int idx = pairCombo_->findData(static_cast<int>(activePair));
        if (idx >= 0 && pairCombo_->currentIndex() != idx) {
            QSignalBlocker blocker(pairCombo_);
            pairCombo_->setCurrentIndex(idx);
        }
    }

    auto *src = runtime_->devices().source(sid);
    if (!src) return;
    const auto snap = src->snapshot();
    const bool connected = (snap.connection == acq::ConnectionState::Connected);
    const bool xrayOn = snap.xrayActualOn.value_or(false);
    const bool hasFault = (sysState == acq::SystemState::FaultLocked) ||
                          snap.isLockingXray ||
                          (snap.connection == acq::ConnectionState::Faulted) ||
                          (snap.tubeState == acq::SourceTubeState::Error);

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
    if (hasFault || !gate.ok()) {
        ledState = QStringLiteral("fault");
    } else if (xrayOn || !connected || snap.identity.simulated) {
        ledState = QStringLiteral("demo");
    }
    ui::setPropertyIfChanged(led_, "status", ledState);

    // Live telemetry readout + tile state
    if (isS300) {
        ui::setTextIfChanged(
            actualKvUaLabel_,
            QStringLiteral("%1 kV · %2 µA · %3 W")
                .arg(snap.actualKv, 0, 'f', 1)
                .arg(snap.actualMicroAmp, 0, 'f', 1)
                .arg(snap.actualPowerWatts, 0, 'f', 1));
    } else {
        ui::setTextIfChanged(
            actualKvUaLabel_,
            QStringLiteral("%1 kV · %2 µA · %3")
                .arg(snap.actualKv, 0, 'f', 1)
                .arg(snap.actualMicroAmp, 0, 'f', 1)
                .arg(detail::panels::friendlyFocus(snap.actualFocus)));
    }
    ui::setPropertyIfChanged(
        readoutTile_, "tileState",
        hasFault ? QStringLiteral("fault")
                 : (xrayOn ? QStringLiteral("fault")
                           : (connected && snap.xrayReady ? QStringLiteral("ok") : QString())));

    // Beam chip
    if (!snap.xrayActualOn.has_value()) {
        ui::setTextIfChanged(beamChip_, QCoreApplication::translate("CtStudio", "Unknown"));
        ui::setPropertyIfChanged(beamChip_, "chipState", QStringLiteral("fault"));
    } else if (xrayOn) {
        ui::setTextIfChanged(beamChip_, QStringLiteral("\u2622 ") + QCoreApplication::translate("CtStudio", "X-Ray On"));
        ui::setPropertyIfChanged(beamChip_, "chipState", QStringLiteral("fault"));
    } else {
        ui::setTextIfChanged(beamChip_, QCoreApplication::translate("CtStudio", "X-Ray Off"));
        ui::setPropertyIfChanged(beamChip_, "chipState", connected ? QStringLiteral("ok") : QStringLiteral("neutral"));
    }

    // Access / link chip
    if (!connected) {
        ui::setTextIfChanged(accessChip_, QCoreApplication::translate("CtStudio", "Offline"));
        ui::setPropertyIfChanged(accessChip_, "chipState", QStringLiteral("neutral"));
    } else if (snap.hasReadWriteAccess) {
        ui::setTextIfChanged(accessChip_, QCoreApplication::translate("CtStudio", "Read/Write"));
        ui::setPropertyIfChanged(accessChip_, "chipState", QStringLiteral("ok"));
    } else if (snap.hasReadAccess) {
        ui::setTextIfChanged(accessChip_, QCoreApplication::translate("CtStudio", "Read-Only"));
        ui::setPropertyIfChanged(accessChip_, "chipState", QStringLiteral("warn"));
    } else {
        ui::setTextIfChanged(accessChip_, QCoreApplication::translate("CtStudio", "No Access"));
        ui::setPropertyIfChanged(accessChip_, "chipState", QStringLiteral("fault"));
    }

    // Tube readiness / health chip
    const bool coolOk = (!snap.capabilities.configuredCooling1 || snap.cooling1Ok) &&
                        (!snap.capabilities.configuredCooling2 || snap.cooling2Ok);
    const bool tubeOk = connected && snap.sourceInterlockOk && snap.vacuumOk && coolOk && !snap.isLockingXray;
    if (!connected) {
        ui::setTextIfChanged(healthChip_, QCoreApplication::translate("CtStudio", "Standby"));
        ui::setPropertyIfChanged(healthChip_, "chipState", QStringLiteral("neutral"));
    } else if (snap.isLockingXray || !tubeOk) {
        ui::setTextIfChanged(healthChip_, QCoreApplication::translate("CtStudio", "Tube Fault"));
        ui::setPropertyIfChanged(healthChip_, "chipState", QStringLiteral("fault"));
    } else if (snap.xrayReady) {
        ui::setTextIfChanged(healthChip_, QCoreApplication::translate("CtStudio", "Ready"));
        ui::setPropertyIfChanged(healthChip_, "chipState", QStringLiteral("ok"));
    } else {
        ui::setTextIfChanged(healthChip_, QCoreApplication::translate("CtStudio", "Not Ready"));
        ui::setPropertyIfChanged(healthChip_, "chipState", QStringLiteral("warn"));
    }
    ui::setToolTipIfChanged(
        healthChip_,
        connected
            ? QCoreApplication::translate("CtStudio", "Interlock: %1 · Vacuum: %2 · Cooling: %3 · Arcs: %4")
                  .arg(snap.sourceInterlockOk ? QCoreApplication::translate("CtStudio", "OK")
                                              : QCoreApplication::translate("CtStudio", "Open"),
                       snap.vacuumOk ? QCoreApplication::translate("CtStudio", "OK")
                                     : QCoreApplication::translate("CtStudio", "Fault"),
                       coolOk ? QCoreApplication::translate("CtStudio", "OK")
                              : QCoreApplication::translate("CtStudio", "Fault"))
                  .arg(snap.flashoverCount)
            : QCoreApplication::translate("CtStudio", "Connect source to inspect tube interlock, vacuum, and cooling"));

    // Interlock chip
    if (gate.ok()) {
        ui::setTextIfChanged(interlockChip_, QCoreApplication::translate("CtStudio", "Safety OK"));
        ui::setPropertyIfChanged(interlockChip_, "chipState", QStringLiteral("ok"));
        ui::setToolTipIfChanged(interlockChip_, QCoreApplication::translate("CtStudio", "Interlock OK (Door / E-Stop / Cooling)"));
    } else {
        ui::setTextIfChanged(interlockChip_, QCoreApplication::translate("CtStudio", "Interlock"));
        ui::setPropertyIfChanged(interlockChip_, "chipState", QStringLiteral("fault"));
        ui::setToolTipIfChanged(interlockChip_, QString::fromStdString(gate.message));
    }

    // Conditional warning note (hidden completely during normal operation!)
    QString warnTxt;
    if (snap.isLockingXray) {
        warnTxt = QCoreApplication::translate("CtStudio", "Beam locked (%1 flashover events)").arg(snap.flashoverCount);
    } else if (!gate.ok()) {
        warnTxt = QString::fromStdString(gate.message);
    }
    if (warningNote_->isVisible() != !warnTxt.isEmpty()) {
        warningNote_->setVisible(!warnTxt.isEmpty());
    }
    if (!warnTxt.isEmpty()) {
        ui::setTextIfChanged(warningNote_, warnTxt);
    }

    // Sync active source focus/setpoints when switching between S300 and S600 (or on initial load)
    const bool sourceSwitched = !lastSourceId_.has_value() || (*lastSourceId_ != sid);
    if (sourceSwitched) {
        lastSourceId_ = sid;
        if (!isS300) {
            const int fIdx = focusCombo_->findData(static_cast<int>(snap.actualFocus));
            if (fIdx >= 0) {
                QSignalBlocker bf(focusCombo_);
                focusCombo_->setCurrentIndex(fIdx);
            }
        }
    }

    // Sync envelope ranges cleanly to active source & selected focal spot capabilities
    if (!snap.capabilities.focusLimits.empty()) {
        const auto desiredFocus = isS300
                                      ? snap.capabilities.focusLimits.front().spot
                                      : static_cast<acq::FocalSpot>(focusCombo_->currentData().toInt());
        const auto *lim = &snap.capabilities.focusLimits.front();
        for (const auto &entry : snap.capabilities.focusLimits) {
            if (entry.spot == desiredFocus) {
                lim = &entry;
                break;
            }
        }
        if (!kvSpin_->hasFocus()) kvSpin_->setRange(lim->minKv, lim->maxKv);
        if (!uaSpin_->hasFocus()) uaSpin_->setRange(lim->minMicroAmp, lim->maxMicroAmp);
    }

    if (sourceSwitched) {
        QSignalBlocker bk(kvSpin_), bu(uaSpin_);
        if (snap.demandKv > 0.0) kvSpin_->setValue(snap.demandKv);
        if (snap.demandMicroAmp > 0.0) uaSpin_->setValue(snap.demandMicroAmp);
    }

    // Context-sensitive visibility: Focal Spot ONLY for S600; 14-slot Filter Wheel for active filter changer.
    if (focusRowWidget_->isVisible() != !isS300) {
        focusRowWidget_->setVisible(!isS300);
    }

    const bool idle = (sysState == acq::SystemState::Idle);
    const bool canControl = !runtime_->devices().isSessionLocked() &&
                            (runtime_->devices().currentRole() != acq::UserRole::Operator);
    const bool opBusy = opInFlight_.load(std::memory_order_acquire);

    ui::setEnabledIfChanged(focusCombo_, canControl && !isS300 && idle && !opBusy);
    ui::setEnabledIfChanged(applyParamBtn_, canControl && idle && connected && snap.hasReadWriteAccess && !opBusy);
    ui::setEnabledIfChanged(warmupBtn_, canControl && idle && connected && snap.hasReadWriteAccess && !opBusy);
    ui::setEnabledIfChanged(FaultResetBtn_, !opBusy);
    ui::setEnabledIfChanged(switchBtn_, canControl && !opBusy && sysState != acq::SystemState::Switching);
    ui::setEnabledIfChanged(xrayOffBtn_, true);

    // Sync 14-slot Filter Wheel (FILTER300 / PLC TG axis)
    auto *flt = runtime_->devices().filterChanger();
    if (filterCard_) {
        filterCard_->setVisible(flt != nullptr);
    }
    if (flt) {
        const auto fs = flt->snapshot();
        if (filterCombo_->count() != static_cast<int>(fs.slotsInfo.size())) {
            const QSignalBlocker bf(filterCombo_);
            filterCombo_->clear();
            for (const auto &s : fs.slotsInfo) {
                filterCombo_->addItem(
                    QStringLiteral("%1. %2 (%3°)")
                        .arg(s.slotIndex)
                        .arg(QString::fromStdString(s.label))
                        .arg(s.positionDeg, 0, 'f', 2),
                    s.slotIndex);
            }
        }
        const bool fltReady = (fs.connection == acq::ConnectionState::Connected) &&
                              (fs.quality == acq::DataQuality::Fresh);
        if (!fltReady) {
            lastSyncedFilterSlot_ = 0;
            filterInitialSynced_ = false;
        } else if (fs.actualSlot > 0) {
            const bool needSync = !filterInitialSynced_ || sourceSwitched ||
                                  (fs.actualSlot != lastSyncedFilterSlot_);
            const bool userPicking = filterCombo_->hasFocus() ||
                                     (filterCombo_->view() && filterCombo_->view()->isVisible());
            if (needSync && !userPicking) {
                const int idx = filterCombo_->findData(fs.actualSlot);
                if (idx >= 0) {
                    QSignalBlocker bf(filterCombo_);
                    filterCombo_->setCurrentIndex(idx);
                    lastSyncedFilterSlot_ = fs.actualSlot;
                    filterInitialSynced_ = true;
                }
            }
        }
        QString slotText = QCoreApplication::translate("CtStudio", "Unknown");
        if (fltReady) {
            if (fs.actualSlot > 0) {
                slotText = QCoreApplication::translate("CtStudio", "Slot %1").arg(fs.actualSlot);
                for (const auto &s : fs.slotsInfo) {
                    if (s.slotIndex == fs.actualSlot) {
                        slotText = QStringLiteral("#%1 %2").arg(s.slotIndex).arg(QString::fromStdString(s.label));
                        break;
                    }
                }
            } else {
                slotText = QCoreApplication::translate("CtStudio", "Between Slots");
            }
        }
        ui::setTextIfChanged(filterActualChip_, slotText);
        ui::setPropertyIfChanged(
            filterActualChip_, "chipState",
            fltReady ? (fs.inPosition ? QStringLiteral("ok") : QStringLiteral("warn"))
                     : QStringLiteral("neutral"));
        const bool canMoveFilter = canControl && runtime_->devices().canManualMotionOperate() && !opBusy && fltReady;
        ui::setEnabledIfChanged(filterCombo_, canMoveFilter);
        ui::setEnabledIfChanged(filterApplyBtn_, canMoveFilter);
    }
}

} // namespace ct
