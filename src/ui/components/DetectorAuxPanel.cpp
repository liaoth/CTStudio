#include "ui/components/StatusPanels.h"
#include "ui/components/StatusPanelsInternal.h"
#include "ui/theme/IconManager.h"

#include <QCheckBox>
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
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>
#include <vector>

namespace ct {
namespace {

QString friendlyTriggerName(acq::TriggerMode t) {
    switch (t) {
    case acq::TriggerMode::FreeRunning:
        return QCoreApplication::translate("CtStudio", "Free Running");
    case acq::TriggerMode::SoftwareHandshake:
        return QCoreApplication::translate("CtStudio", "RAD Software");
    case acq::TriggerMode::ExternalHardware:
        return QCoreApplication::translate("CtStudio", "External UserSync");
    }
    return QCoreApplication::translate("CtStudio", "Unknown");
}

QString friendlyConnLabel(acq::ConnectionState st) {
    switch (st) {
    case acq::ConnectionState::Disconnected:
        return QCoreApplication::translate("CtStudio", "Disconnected");
    case acq::ConnectionState::Connecting:
        return QCoreApplication::translate("CtStudio", "Connecting");
    case acq::ConnectionState::Connected:
        return QCoreApplication::translate("CtStudio", "Connected");
    case acq::ConnectionState::Faulted:
        return QCoreApplication::translate("CtStudio", "Faulted");
    }
    return QCoreApplication::translate("CtStudio", "Unknown");
}

} // namespace

DetectorAuxPanel::DetectorAuxPanel(acq::AcquisitionRuntime *runtime,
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
        QCoreApplication::translate("CtStudio", "Detector & Auxiliaries"),
        QString(),
        &led_, &identityBadge_, body));

    // Card 1: Active detector status + connection actions
    auto *detCard = new QFrame(body);
    detCard->setObjectName(QStringLiteral("PanelCard"));
    auto *detCardLayout = new QVBoxLayout(detCard);
    ui::bindStandardLayout(detCardLayout, false);

    auto *detForm = new QFormLayout;
    ui::bindStandardLayout(detForm, false);

    detNameLabel_ = new QLabel(detCard);
    detNameLabel_->setObjectName(QStringLiteral("PanelValue"));
    detNameLabel_->setWordWrap(true);
    detModeLabel_ = new QLabel(detCard);
    detModeLabel_->setObjectName(QStringLiteral("PanelValue"));
    detModeLabel_->setWordWrap(true);
    detCountsLabel_ = new QLabel(detCard);
    detCountsLabel_->setObjectName(QStringLiteral("PanelValue"));
    detCalLabel_ = new QLabel(detCard);
    detCalLabel_->setObjectName(QStringLiteral("PanelValue"));
    detCalLabel_->setWordWrap(true);

    detForm->addRow(QCoreApplication::translate("CtStudio", "Active Detector"), detNameLabel_);
    detForm->addRow(QCoreApplication::translate("CtStudio", "Mode / Rate"), detModeLabel_);
    detForm->addRow(QCoreApplication::translate("CtStudio", "Recv / Drop"), detCountsLabel_);
    detForm->addRow(QCoreApplication::translate("CtStudio", "Internal Calib"), detCalLabel_);
    detCardLayout->addLayout(detForm);

    auto *connRow = new QHBoxLayout;
    connRow->setSpacing(6);
    detConnectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Connect"), detCard);
    detConnectBtn_->setIcon(IconManager::instance().icon(QStringLiteral("plug_connected")));
    detConnectBtn_->setProperty("variant", QStringLiteral("secondary"));
    detRefreshBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Refresh"), detCard);
    detRefreshBtn_->setIcon(IconManager::instance().icon(QStringLiteral("arrow_sync")));
    detRefreshBtn_->setProperty("variant", QStringLiteral("secondary"));
    varexCenterBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "4343HE Center"), detCard);
    varexCenterBtn_->setIcon(IconManager::instance().icon(QStringLiteral("wrench")));
    varexCenterBtn_->setProperty("variant", QStringLiteral("secondary"));
    connRow->addWidget(detConnectBtn_);
    connRow->addWidget(detRefreshBtn_);
    connRow->addWidget(varexCenterBtn_);
    detCardLayout->addLayout(connRow);
    layout->addWidget(detCard);

    // Card 2: Varex 4343HE quick parameters & direct dark/preview capture
    varexCard_ = new QFrame(body);
    varexCard_->setObjectName(QStringLiteral("PanelCard"));
    auto *vLayout = new QVBoxLayout(varexCard_);
    ui::bindStandardLayout(vLayout, false);

    auto *vTitle = new QLabel(QCoreApplication::translate("CtStudio", "Varex 4343HE Control"), varexCard_);
    vTitle->setObjectName(QStringLiteral("PanelSubtitle"));
    vLayout->addWidget(vTitle);

    auto *vForm = new QFormLayout;
    ui::bindStandardLayout(vForm, false);

    detModeCombo_ = new QComboBox(varexCard_);
    detail::panels::configureFlexibleCombo(detModeCombo_);

    detRateSpin_ = new QDoubleSpinBox(varexCard_);
    detRateSpin_->setRange(0.5, 100.0);
    detRateSpin_->setDecimals(1);
    detRateSpin_->setSingleStep(1.0);
    detRateSpin_->setSuffix(QStringLiteral(" Hz"));
    detRateSpin_->setValue(10.0);

    detTriggerCombo_ = new QComboBox(varexCard_);
    detail::panels::configureFlexibleCombo(detTriggerCombo_);

    auto *corrWidget = new QWidget(varexCard_);
    auto *corrRow = new QHBoxLayout(corrWidget);
    corrRow->setContentsMargins(0, 0, 0, 0);
    corrRow->setSpacing(8);
    corrOffsetCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Offset"), corrWidget);
    corrGainCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Gain"), corrWidget);
    corrDefectCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Defect"), corrWidget);
    corrOffsetCheck_->setChecked(true);
    corrGainCheck_->setChecked(true);
    corrDefectCheck_->setChecked(true);
    corrRow->addWidget(corrOffsetCheck_);
    corrRow->addWidget(corrGainCheck_);
    corrRow->addWidget(corrDefectCheck_);
    corrRow->addStretch(1);

    detApplyCfgBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Apply Mode & Corrections"), varexCard_);
    detApplyCfgBtn_->setProperty("variant", QStringLiteral("secondary"));

    vForm->addRow(QCoreApplication::translate("CtStudio", "Detector Mode"), detModeCombo_);
    vForm->addRow(QCoreApplication::translate("CtStudio", "Frame Rate"), detRateSpin_);
    vForm->addRow(QCoreApplication::translate("CtStudio", "Trigger"), detTriggerCombo_);
    vForm->addRow(QCoreApplication::translate("CtStudio", "Corrections"), corrWidget);
    vForm->addRow(detApplyCfgBtn_);
    vLayout->addLayout(vForm);

    vLayout->addWidget(ui::createDividerLine(varexCard_));

    auto *capForm = new QFormLayout;
    ui::bindStandardLayout(capForm, false);
    captureFramesSpin_ = new QSpinBox(varexCard_);
    captureFramesSpin_->setRange(1, 1000);
    captureFramesSpin_->setValue(1);
    queuePolicyCombo_ = new QComboBox(varexCard_);
    detail::panels::configureFlexibleCombo(queuePolicyCombo_);
    queuePolicyCombo_->addItem(QCoreApplication::translate("CtStudio", "Latest Preview"),
                               static_cast<int>(acq::QueuePolicy::LatestPreview));
    queuePolicyCombo_->addItem(QCoreApplication::translate("CtStudio", "Lossless"),
                               static_cast<int>(acq::QueuePolicy::Lossless));
    capForm->addRow(QCoreApplication::translate("CtStudio", "Grab Frames"), captureFramesSpin_);
    capForm->addRow(QCoreApplication::translate("CtStudio", "Queue Policy"), queuePolicyCombo_);
    vLayout->addLayout(capForm);

    auto *capRow1 = new QHBoxLayout;
    capRow1->setSpacing(6);
    grabFramesBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Grab"), varexCard_);
    grabFramesBtn_->setProperty("variant", QStringLiteral("secondary"));
    livePreviewBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Live Preview"), varexCard_);
    livePreviewBtn_->setIcon(IconManager::instance().icon(QStringLiteral("play")));
    livePreviewBtn_->setProperty("variant", QStringLiteral("primary"));
    stopCaptureBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Stop"), varexCard_);
    ui::styleStopButton(stopCaptureBtn_);
    capRow1->addWidget(grabFramesBtn_);
    capRow1->addWidget(livePreviewBtn_);
    capRow1->addWidget(stopCaptureBtn_);
    vLayout->addLayout(capRow1);

    radTriggerBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "RAD Software Trigger"), varexCard_);
    radTriggerBtn_->setProperty("variant", QStringLiteral("primary"));
    radTriggerBtn_->setVisible(false);
    vLayout->addWidget(radTriggerBtn_);

    detStatusNote_ = new QLabel(varexCard_);
    detStatusNote_->setObjectName(QStringLiteral("PanelNote"));
    detStatusNote_->setWordWrap(true);
    detStatusNote_->setVisible(false);
    vLayout->addWidget(detStatusNote_);

    layout->addWidget(varexCard_);

    // Card 3: Auxiliaries (COL600 & FILTER300)
    auto *auxCard = new QFrame(body);
    auxCard->setObjectName(QStringLiteral("PanelCard"));
    auto *auxForm = new QFormLayout(auxCard);
    ui::bindStandardLayout(auxForm, false);

    colHorizSpin_ = new QDoubleSpinBox(auxCard);
    colHorizSpin_->setRange(0.0, 430.0);
    colHorizSpin_->setSuffix(QStringLiteral(" mm"));
    colHorizSpin_->setValue(100.0);
    colVertSpin_ = new QDoubleSpinBox(auxCard);
    colVertSpin_->setRange(0.0, 430.0);
    colVertSpin_->setSuffix(QStringLiteral(" mm"));
    colVertSpin_->setValue(100.0);
    colActualLabel_ = new QLabel(auxCard);
    colActualLabel_->setObjectName(QStringLiteral("PanelValue"));
    colApplyBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Set COL600 Aperture"), auxCard);
    colApplyBtn_->setProperty("variant", QStringLiteral("secondary"));

    auxForm->addRow(QCoreApplication::translate("CtStudio", "Collimator H"), colHorizSpin_);
    auxForm->addRow(QCoreApplication::translate("CtStudio", "Collimator V"), colVertSpin_);
    auxForm->addRow(QCoreApplication::translate("CtStudio", "Collimator Readback"), colActualLabel_);
    auxForm->addRow(colApplyBtn_);

    filterCombo_ = new QComboBox(auxCard);
    detail::panels::configureFlexibleCombo(filterCombo_);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 0 · Empty"), 0);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 1 · Al 1.0mm"), 1);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 2 · Cu 0.5mm"), 2);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 3 · Cu 1.5mm"), 3);
    filterCombo_->setCurrentIndex(1);
    filterActualLabel_ = new QLabel(auxCard);
    filterActualLabel_->setObjectName(QStringLiteral("PanelValue"));
    filterApplyBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Switch FILTER300 Slot"), auxCard);
    filterApplyBtn_->setProperty("variant", QStringLiteral("secondary"));

    auxForm->addRow(QCoreApplication::translate("CtStudio", "Filter Slot"), filterCombo_);
    auxForm->addRow(QCoreApplication::translate("CtStudio", "Filter Readback"), filterActualLabel_);
    auxForm->addRow(filterApplyBtn_);

    layout->addWidget(auxCard);
    layout->addStretch(1);
    auto *detScroll = ui::wrapScrollableBody(body, this);
    detScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    outer->addWidget(detScroll);

    // Wiring: Connection & Center
    connect(detConnectBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto detId = acq::pairDetector(runtime_->devices().activePair());
        auto *det = runtime_->devices().detector(detId);
        if (!det) return;
        const bool isDisconnected = (det->snapshot().connection == acq::ConnectionState::Disconnected);
        if (isDisconnected) {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Connecting detector..."),
                [rt = runtime_, detId]() { return rt->devices().connectDetector(detId); },
                QCoreApplication::translate("CtStudio", "Detector connected"));
        } else {
            runAsyncOp(
                QCoreApplication::translate("CtStudio", "Disconnecting detector..."),
                [rt = runtime_, detId]() { return rt->devices().disconnectDetector(detId); },
                QCoreApplication::translate("CtStudio", "Detector disconnected"));
        }
    });

    connect(detRefreshBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto detId = acq::pairDetector(runtime_->devices().activePair());
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Querying detector capabilities..."),
            [rt = runtime_, detId]() { return rt->devices().queryDetector(detId); },
            QCoreApplication::translate("CtStudio", "Detector status refreshed"));
    });

    connect(varexCenterBtn_, &QPushButton::clicked, this, [this]() {
        if (onOpenVarexCenter) {
            onOpenVarexCenter();
        }
    });

    connect(detModeCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
        if (!runtime_) return;
        syncSelectedModeConstraints(runtime_->d4343().snapshot());
    });

    connect(detApplyCfgBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto params = buildDirectConfigureParams(0);
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Applying 4343HE mode and corrections..."),
            [rt = runtime_, params]() {
                return rt->devices().configureDetector(acq::DetectorId::D4343, params);
            },
            QCoreApplication::translate("CtStudio", "4343HE mode and corrections applied"));
    });

    connect(grabFramesBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto count = static_cast<std::uint64_t>(std::max(1, captureFramesSpin_->value()));
        auto params = buildDirectConfigureParams(count);
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Starting 4343HE %1-frame dark/direct grab...").arg(count),
            [rt = runtime_, params]() {
                return rt->detectorDirect().startCapture(
                    acq::DetectorId::D4343, params, "4343HE Grab");
            },
            QCoreApplication::translate("CtStudio", "4343HE direct frame grab started"));
    });

    connect(livePreviewBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        auto params = buildDirectConfigureParams(0);
        params.policy = acq::QueuePolicy::LatestPreview;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Starting 4343HE continuous live preview..."),
            [rt = runtime_, params]() {
                return rt->detectorDirect().startCapture(
                    acq::DetectorId::D4343, params, "4343HE Live");
            },
            QCoreApplication::translate("CtStudio", "4343HE live preview started"));
    });

    connect(stopCaptureBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Stopping 4343HE acquisition/calibration..."),
            [rt = runtime_]() {
                if (rt->detectorDirect().isActive()) {
                    return rt->detectorDirect().stopCapture("Operator stopped from Detector panel");
                }
                return rt->devices().cancelDetectorCalibration(acq::DetectorId::D4343);
            },
            QCoreApplication::translate("CtStudio", "4343HE operation stopped"));
    });

    connect(radTriggerBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Sending RAD software exposure trigger..."),
            [rt = runtime_]() { return rt->detectorDirect().triggerSoftwareExposure(); },
            QCoreApplication::translate("CtStudio", "RAD software trigger sent"));
    });

    connect(colApplyBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const double h = colHorizSpin_->value();
        const double v = colVertSpin_->value();
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Adjusting COL600 collimator aperture..."),
            [rt = runtime_, h, v]() { return rt->devices().setCollimatorAperture(h, v); },
            QCoreApplication::translate("CtStudio", "COL600 collimator aperture in position"));
    });

    connect(filterApplyBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const int slot = filterCombo_->currentData().toInt();
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Switching FILTER300 filter slot..."),
            [rt = runtime_, slot]() { return rt->devices().selectS300FilterSlot(slot); },
            QCoreApplication::translate("CtStudio", "FILTER300 filter slot switched"));
    });

    refreshFromRuntime();
}

DetectorAuxPanel::~DetectorAuxPanel() {
    alive_->store(false, std::memory_order_release);
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
}

acq::DetectorConfigureParams DetectorAuxPanel::buildDirectConfigureParams(std::uint64_t targetCount) const {
    acq::DetectorConfigureParams p;
    if (runtime_) {
        p = runtime_->d4343().snapshot().activeConfig;
    }
    if (detModeCombo_->count() > 0) {
        p.modeId = detModeCombo_->currentData().toInt();
    }
    p.rateHz = detRateSpin_->value();
    if (detTriggerCombo_->count() > 0) {
        p.trigger = static_cast<acq::TriggerMode>(detTriggerCombo_->currentData().toInt());
    }
    p.targetCount = targetCount;
    p.policy = static_cast<acq::QueuePolicy>(queuePolicyCombo_->currentData().toInt());
    p.enableOffsetCorr = corrOffsetCheck_->isChecked();
    p.enableGainCorr = corrGainCheck_->isChecked();
    p.enableDefectCorr = corrDefectCheck_->isChecked();
    return p;
}

void DetectorAuxPanel::syncSelectedModeConstraints(const acq::DetectorSnapshot &ds) {
    const int selectedMode = detModeCombo_->count() > 0
                                 ? detModeCombo_->currentData().toInt()
                                 : ds.selectedModeId;
    const acq::DetectorModeCap *cap = nullptr;
    for (const auto &m : ds.capabilities.modes) {
        if (m.modeId == selectedMode) {
            cap = &m;
            break;
        }
    }
    if (!cap) return;

    const double minR = std::max(0.1, cap->minRateHz);
    const double rawMaxR = std::max(minR, cap->maxRateHz > 0.0 ? cap->maxRateHz : cap->nominalRateHz);
    // Floor to 2 decimals so QDoubleSpinBox (decimals=2) never rounds up above hardware maxFrameRate.
    const double maxR = std::max(minR, std::floor(rawMaxR * 100.0) / 100.0);
    const QSignalBlocker bRate(detRateSpin_), bTrig(detTriggerCombo_);
    detRateSpin_->setRange(minR, maxR);
    if (detRateSpin_->value() < minR || detRateSpin_->value() > maxR) {
        detRateSpin_->setValue(std::clamp(cap->nominalRateHz, minR, maxR));
    }

    const int prevTrig = detTriggerCombo_->count() > 0 ? detTriggerCombo_->currentData().toInt()
                                                       : static_cast<int>(ds.activeConfig.trigger);
    detTriggerCombo_->clear();
    int restoreIdx = 0;
    for (std::size_t i = 0; i < cap->supportedTriggers.size(); ++i) {
        const auto t = cap->supportedTriggers[i];
        detTriggerCombo_->addItem(friendlyTriggerName(t), static_cast<int>(t));
        if (static_cast<int>(t) == prevTrig) {
            restoreIdx = static_cast<int>(i);
        }
    }
    if (detTriggerCombo_->count() > 0) {
        detTriggerCombo_->setCurrentIndex(restoreIdx);
    }
}

void DetectorAuxPanel::runAsyncOp(const QString &busyMessage,
                                  std::function<acq::CommandResult()> work,
                                  const QString &successMessage) {
    if (!runtime_) return;
    if (opInFlight_.exchange(true, std::memory_order_acq_rel)) {
        if (onStatusFeedback) {
            onStatusFeedback(QCoreApplication::translate("CtStudio", "A detector or auxiliary command is already executing, please wait..."), true);
        }
        return;
    }
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    if (onStatusFeedback && !busyMessage.isEmpty()) {
        onStatusFeedback(busyMessage, false);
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

void DetectorAuxPanel::refreshFromRuntime() {
    if (!runtime_) return;
    runtime_->devices().syncDetectorCalibrationLease(acq::DetectorId::D4343);

    const auto activePair = runtime_->devices().activePair();
    const bool isD4343 = (acq::pairDetector(activePair) == acq::DetectorId::D4343);
    const bool busy = opInFlight_.load(std::memory_order_acquire);
    const auto sysState = runtime_->devices().systemState();
    const bool idle = (sysState == acq::SystemState::Idle || sysState == acq::SystemState::Unconfigured) && !busy;
    auto *det = runtime_->devices().activeDetector();
    if (!det) return;
    const auto ds = det->snapshot();
    const auto directSnap = runtime_->detectorDirect().snapshot();
    const bool connected = (ds.connection == acq::ConnectionState::Connected);
    const bool disconnected = (ds.connection == acq::ConnectionState::Disconnected);
    const bool faulted = (ds.connection == acq::ConnectionState::Faulted);
    const bool directActive = directSnap.active;

    ui::setTextIfChanged(
        identityBadge_,
        ds.identity.simulated ? QCoreApplication::translate("CtStudio", "Simulated")
                              : QCoreApplication::translate("CtStudio", "Hardware"));

    const QString ledStatus = faulted ? QStringLiteral("fault")
                                      : (connected ? QStringLiteral("ready") : QStringLiteral("demo"));
    if (led_ && led_->property("status").toString() != ledStatus) {
        led_->setProperty("status", ledStatus);
        ui::repolishWidget(led_);
    }

    const QString serialText = ds.identity.serialNumber.empty()
                                   ? QCoreApplication::translate("CtStudio", "Offline")
                                   : QString::fromStdString(ds.identity.serialNumber);
    ui::setTextIfChanged(
        detNameLabel_,
        QStringLiteral("%1 (%2) · %3")
            .arg(QString::fromStdString(ds.identity.logicalId),
                 serialText,
                 friendlyConnLabel(ds.connection)));

    QString resText;
    for (const auto &m : ds.capabilities.modes) {
        if (m.modeId == ds.selectedModeId) {
            resText = QStringLiteral(" · %1×%2").arg(m.width).arg(m.height);
            break;
        }
    }
    ui::setTextIfChanged(
        detModeLabel_,
        QCoreApplication::translate("CtStudio", "Mode %1%2 · %3 Hz · %4")
            .arg(ds.selectedModeId)
            .arg(resText)
            .arg(ds.activeConfig.rateHz, 0, 'f', 1)
            .arg(detail::panels::friendlyQuality(ds.quality)));

    QString countsText = QCoreApplication::translate("CtStudio", "R %1 / D %2 / Q %3")
                             .arg(ds.receivedCount)
                             .arg(ds.droppedCount)
                             .arg(ds.queuedItems);
    if (directActive && directSnap.measuredFps > 0.05) {
        countsText += QStringLiteral(" · %1 fps").arg(directSnap.measuredFps, 0, 'f', 1);
    }
    ui::setTextIfChanged(detCountsLabel_, countsText);

    if (ds.calibrating) {
        ui::setTextIfChanged(
            detCalLabel_,
            QCoreApplication::translate("CtStudio", "Calibrating · %1 (%2/%3)")
                .arg(QString::fromLatin1(acq::toString(ds.calibrationProgress.stage)))
                .arg(ds.calibrationProgress.completedFrames)
                .arg(ds.calibrationProgress.totalFrames));
    } else {
        ui::setTextIfChanged(
            detCalLabel_,
            ds.internalCalibrationAvailable
                ? QCoreApplication::translate("CtStudio", "Available · Offset/Gain")
                : QCoreApplication::translate("CtStudio", "Unavailable"));
    }

    ui::setTextIfChanged(
        detConnectBtn_,
        disconnected ? QCoreApplication::translate("CtStudio", "Connect")
                     : QCoreApplication::translate("CtStudio", "Disconnect"));
    detConnectBtn_->setIcon(IconManager::instance().icon(
        disconnected ? QStringLiteral("plug_connected") : QStringLiteral("plug_disconnected")));
    ui::setEnabledIfChanged(detConnectBtn_, !busy && !ds.acquiring && !ds.calibrating && !directActive);
    ui::setEnabledIfChanged(detRefreshBtn_, !busy && connected && !ds.acquiring && !ds.calibrating);
    ui::setEnabledIfChanged(varexCenterBtn_, isD4343);

    // Sync Varex 4343HE quick-control card
    if (varexCard_->isVisible() != isD4343) {
        varexCard_->setVisible(isD4343);
    }
    if (isD4343) {
        if (lastD4343Revision_ != ds.contextRevision ||
            detModeCombo_->count() != static_cast<int>(ds.capabilities.modes.size())) {
            lastD4343Revision_ = ds.contextRevision;
            const QSignalBlocker bMode(detModeCombo_), bRate(detRateSpin_),
                bOff(corrOffsetCheck_), bGain(corrGainCheck_), bDef(corrDefectCheck_);
            detModeCombo_->clear();
            int selectedIdx = 0;
            for (std::size_t i = 0; i < ds.capabilities.modes.size(); ++i) {
                const auto &m = ds.capabilities.modes[i];
                const QString label = QStringLiteral("M%1 · %2×%3 · %4×%5")
                                          .arg(m.modeId)
                                          .arg(m.width)
                                          .arg(m.height)
                                          .arg(m.binX)
                                          .arg(m.binY);
                detModeCombo_->addItem(label, m.modeId);
                if (m.modeId == ds.selectedModeId) {
                    selectedIdx = static_cast<int>(i);
                }
            }
            if (detModeCombo_->count() > 0) {
                detModeCombo_->setCurrentIndex(selectedIdx);
            }
            detRateSpin_->setValue(ds.activeConfig.rateHz);
            corrOffsetCheck_->setChecked(ds.activeConfig.enableOffsetCorr);
            corrGainCheck_->setChecked(ds.activeConfig.enableGainCorr);
            corrDefectCheck_->setChecked(ds.activeConfig.enableDefectCorr);
            syncSelectedModeConstraints(ds);
        }

        const bool unlocked = !runtime_->devices().isSessionLocked();
        const bool canEngineer = unlocked && (runtime_->devices().currentRole() != acq::UserRole::Operator);
        const auto curLease = runtime_->devices().activeLease();
        const bool manualBeamOnly = curLease.has_value() &&
                                    curLease->ownerId == "manual_xray" &&
                                    !curLease->allowDetector;
        const bool canEditParams = connected && idle && !directActive && canEngineer;
        const bool canDirectCapture = connected && (idle || manualBeamOnly) && !directActive && unlocked;

        ui::setEnabledIfChanged(detModeCombo_, canEditParams && detModeCombo_->count() > 0);
        ui::setEnabledIfChanged(detRateSpin_, canEditParams && detModeCombo_->count() > 0);
        ui::setEnabledIfChanged(detTriggerCombo_, canEditParams && detTriggerCombo_->count() > 0);
        ui::setEnabledIfChanged(corrOffsetCheck_, canEditParams);
        ui::setEnabledIfChanged(corrGainCheck_, canEditParams);
        ui::setEnabledIfChanged(corrDefectCheck_, canEditParams);
        ui::setEnabledIfChanged(detApplyCfgBtn_, canEditParams && detModeCombo_->count() > 0);
        ui::setToolTipIfChanged(
            detApplyCfgBtn_,
            !canEngineer
                ? QCoreApplication::translate("CtStudio", "Requires unlocked Engineer or Admin role to change detector mode or corrections")
                : QCoreApplication::translate("CtStudio", "Apply selected Varex 4343HE mode, frame rate, trigger, and hardware corrections"));

        ui::setEnabledIfChanged(captureFramesSpin_, canDirectCapture);
        ui::setEnabledIfChanged(queuePolicyCombo_, canDirectCapture);
        ui::setEnabledIfChanged(grabFramesBtn_, canDirectCapture);
        ui::setEnabledIfChanged(livePreviewBtn_, canDirectCapture);
        // Stop/Cancel is ALWAYS allowed while direct capture or calibration is active
        ui::setEnabledIfChanged(stopCaptureBtn_, (directActive || ds.calibrating) && !busy);

        const bool showRad = directActive && directSnap.softwareTriggerSupported;
        if (radTriggerBtn_->isVisible() != showRad) {
            radTriggerBtn_->setVisible(showRad);
        }
        ui::setEnabledIfChanged(radTriggerBtn_, showRad && !busy);

        QString note;
        if (!ds.lastError.ok()) {
            note = QString::fromStdString(ds.lastError.message);
        } else if (!directSnap.lastError.ok()) {
            note = QString::fromStdString(directSnap.lastError.message);
        }
        if (detStatusNote_->isVisible() != !note.isEmpty()) {
            detStatusNote_->setVisible(!note.isEmpty());
        }
        if (!note.isEmpty()) {
            ui::setTextIfChanged(detStatusNote_, note);
        }
    }

    auto *col = runtime_->devices().collimator();
    const auto cs = col ? col->snapshot() : acq::CollimatorSnapshot{};
    ui::setTextIfChanged(
        colActualLabel_,
        cs.quality == acq::DataQuality::Fresh
            ? QStringLiteral("H %1 × V %2 mm (%3)")
                  .arg(cs.actualHorizontalMm, 0, 'f', 1)
                  .arg(cs.actualVerticalMm, 0, 'f', 1)
                  .arg(cs.inPosition ? QCoreApplication::translate("CtStudio", "In Pos")
                                     : QCoreApplication::translate("CtStudio", "Moving"))
            : QCoreApplication::translate("CtStudio", "Unknown"));

    auto *flt = runtime_->devices().filterChanger();
    const auto fs = flt ? flt->snapshot() : acq::FilterSnapshot{};
    ui::setTextIfChanged(
        filterActualLabel_,
        fs.quality == acq::DataQuality::Fresh
            ? QCoreApplication::translate("CtStudio", "Slot %1 (%2)")
                  .arg(fs.actualSlot)
                  .arg(fs.inPosition ? QCoreApplication::translate("CtStudio", "In Pos")
                                     : QCoreApplication::translate("CtStudio", "Busy/Fault"))
            : QCoreApplication::translate("CtStudio", "Unknown"));

    const bool isS600 = (acq::pairSource(activePair) == acq::SourceId::S600);
    const bool canControl = !runtime_->devices().isSessionLocked() &&
                            (runtime_->devices().currentRole() != acq::UserRole::Operator);
    ui::setEnabledIfChanged(colHorizSpin_, canControl && isS600 && idle);
    ui::setEnabledIfChanged(colVertSpin_, canControl && isS600 && idle);
    ui::setEnabledIfChanged(colApplyBtn_, canControl && isS600 && idle);
    ui::setToolTipIfChanged(
        colApplyBtn_,
        !canControl ? QCoreApplication::translate("CtStudio", "Operators cannot adjust collimator (requires Engineer or Admin)")
                    : (isS600 ? QCoreApplication::translate("CtStudio", "Adjust 600kV X-ray beam collimator tungsten blade aperture")
                              : QCoreApplication::translate("CtStudio", "Current pair is S300; COL600 applies only to S600")));

    ui::setEnabledIfChanged(filterCombo_, canControl && !isS600 && idle);
    ui::setEnabledIfChanged(filterApplyBtn_, canControl && !isS600 && idle);
    ui::setToolTipIfChanged(
        filterApplyBtn_,
        !canControl ? QCoreApplication::translate("CtStudio", "Operators cannot switch filters (requires Engineer or Admin)")
                    : (!isS600 ? QCoreApplication::translate("CtStudio", "Switch 300kV discrete filter slot")
                               : QCoreApplication::translate("CtStudio", "Current pair is S600; FILTER300 applies only to S300")));
}

} // namespace ct
