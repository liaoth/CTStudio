#include "ui/components/StatusPanels.h"
#include "ui/components/StatusPanelsInternal.h"
#include "ui/theme/IconManager.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMetaObject>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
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
    layout->setSpacing(4);

    layout->addWidget(ui::buildPanelHeader(
        QCoreApplication::translate("CtStudio", "Detector & Auxiliaries"),
        QString(),
        &led_, &identityBadge_, body));

    // Compact live detector telemetry tile
    detSummaryTile_ = new QFrame(body);
    detSummaryTile_->setObjectName(QStringLiteral("MetricTile"));
    auto *sumCol = new QVBoxLayout(detSummaryTile_);
    sumCol->setContentsMargins(8, 4, 8, 4);
    sumCol->setSpacing(2);

    auto *sumTop = new QHBoxLayout;
    sumTop->setContentsMargins(0, 0, 0, 0);
    sumTop->setSpacing(6);
    detSummaryLabel_ = new QLabel(QStringLiteral("D4343 · M0 · 2.0 Hz"), detSummaryTile_);
    detSummaryLabel_->setObjectName(QStringLiteral("PanelMonoValue"));
    detSummaryLabel_->setMinimumWidth(0);
    detStateChip_ = new QLabel(QCoreApplication::translate("CtStudio", "Disconnected"), detSummaryTile_);
    detStateChip_->setObjectName(QStringLiteral("StatusChip"));
    sumTop->addWidget(detSummaryLabel_, 1);
    sumTop->addWidget(detStateChip_, 0, Qt::AlignVCenter);
    sumCol->addLayout(sumTop);

    detCountsLabel_ = new QLabel(detSummaryTile_);
    detCountsLabel_->setObjectName(QStringLiteral("MetricTileSub"));
    detCountsLabel_->setMinimumWidth(0);
    sumCol->addWidget(detCountsLabel_);
    layout->addWidget(detSummaryTile_);

    // Detector quick action bar
    auto *connRow = new QHBoxLayout;
    connRow->setContentsMargins(0, 0, 0, 0);
    connRow->setSpacing(4);
    detConnectBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Connect"), body);
    detConnectBtn_->setProperty("variant", QStringLiteral("secondary"));
    detRefreshBtn_ = new QPushButton(body);
    IconManager::instance().bind(detRefreshBtn_, QStringLiteral("arrow_sync"), 16);
    detRefreshBtn_->setProperty("variant", QStringLiteral("secondary"));
    detRefreshBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Refresh"));
    detRefreshBtn_->setFixedWidth(30);
    varexCenterBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "4343HE Center"), body);
    IconManager::instance().bind(varexCenterBtn_, QStringLiteral("wrench"), 16);
    varexCenterBtn_->setProperty("variant", QStringLiteral("secondary"));
    varexCenterBtn_->setMinimumWidth(0);
    connRow->addWidget(detConnectBtn_);
    connRow->addWidget(detRefreshBtn_);
    connRow->addWidget(varexCenterBtn_, 1);
    layout->addLayout(connRow);

    // Varex 4343HE quick acquisition & mode control card (hidden on DLINE pairs)
    varexCard_ = new QFrame(body);
    varexCard_->setObjectName(QStringLiteral("PanelCard"));
    auto *varexCol = new QVBoxLayout(varexCard_);
    varexCol->setContentsMargins(0, 4, 0, 0);
    varexCol->setSpacing(4);

    auto *modeRow = new QHBoxLayout;
    modeRow->setContentsMargins(0, 0, 0, 0);
    modeRow->setSpacing(8);
    auto *modeLbl = new QLabel(QCoreApplication::translate("CtStudio", "Mode"), varexCard_);
    modeLbl->setObjectName(QStringLiteral("PanelField"));
    detModeCombo_ = new QComboBox(varexCard_);
    detail::panels::configureFlexibleCombo(detModeCombo_);
    modeRow->addWidget(modeLbl);
    modeRow->addWidget(detModeCombo_, 1);
    varexCol->addLayout(modeRow);

    // Frame rate + trigger side-by-side
    auto *rtGrid = new QGridLayout;
    rtGrid->setContentsMargins(0, 0, 0, 0);
    rtGrid->setHorizontalSpacing(8);
    rtGrid->setVerticalSpacing(3);
    auto *rateLbl = new QLabel(QCoreApplication::translate("CtStudio", "Frame Rate"), varexCard_);
    rateLbl->setObjectName(QStringLiteral("PanelField"));
    auto *trigLbl = new QLabel(QCoreApplication::translate("CtStudio", "Trigger"), varexCard_);
    trigLbl->setObjectName(QStringLiteral("PanelField"));
    detRateSpin_ = new QDoubleSpinBox(varexCard_);
    detRateSpin_->setRange(0.1, 30.0);
    detRateSpin_->setDecimals(2);
    detRateSpin_->setSingleStep(0.5);
    detRateSpin_->setSuffix(QStringLiteral(" Hz"));
    detRateSpin_->setValue(2.0);
    detTriggerCombo_ = new QComboBox(varexCard_);
    detail::panels::configureFlexibleCombo(detTriggerCombo_);
    detTriggerCombo_->addItem(friendlyTriggerName(acq::TriggerMode::FreeRunning),
                              static_cast<int>(acq::TriggerMode::FreeRunning));
    rtGrid->addWidget(rateLbl, 0, 0);
    rtGrid->addWidget(trigLbl, 0, 1);
    rtGrid->addWidget(detRateSpin_, 1, 0);
    rtGrid->addWidget(detTriggerCombo_, 1, 1);
    rtGrid->setColumnStretch(0, 1);
    rtGrid->setColumnStretch(1, 1);
    varexCol->addLayout(rtGrid);

    // Hardware corrections + Apply button on a single tight row
    auto *corrRow = new QHBoxLayout;
    corrRow->setContentsMargins(0, 0, 0, 0);
    corrRow->setSpacing(6);
    corrOffsetCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Offset"), varexCard_);
    corrGainCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Gain"), varexCard_);
    corrDefectCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Defect"), varexCard_);
    detApplyCfgBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply"), varexCard_);
    detApplyCfgBtn_->setProperty("variant", QStringLiteral("primary"));
    corrRow->addWidget(corrOffsetCheck_);
    corrRow->addWidget(corrGainCheck_);
    corrRow->addWidget(corrDefectCheck_);
    corrRow->addStretch(1);
    corrRow->addWidget(detApplyCfgBtn_);
    varexCol->addLayout(corrRow);

    // Direct capture grid: Row 0 [Frames | Grab], Row 1 [Live | Stop]
    // Fits cleanly even inside narrow (~260px) docks without horizontal clipping.
    auto *capGrid = new QGridLayout;
    capGrid->setContentsMargins(0, 0, 0, 0);
    capGrid->setHorizontalSpacing(6);
    capGrid->setVerticalSpacing(4);
    captureFramesSpin_ = new QSpinBox(varexCard_);
    captureFramesSpin_->setRange(1, 500);
    captureFramesSpin_->setValue(1);
    captureFramesSpin_->setSuffix(QStringLiteral(" f"));
    captureFramesSpin_->setMinimumWidth(64);
    captureFramesSpin_->setToolTip(QCoreApplication::translate("CtStudio", "Frame count for lossless direct grab"));
    grabFramesBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Grab"), varexCard_);
    grabFramesBtn_->setProperty("variant", QStringLiteral("secondary"));
    livePreviewBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Live"), varexCard_);
    livePreviewBtn_->setProperty("variant", QStringLiteral("primary"));
    IconManager::instance().bind(livePreviewBtn_, QStringLiteral("play"), 16);
    stopCaptureBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Stop"), varexCard_);
    ui::styleStopButton(stopCaptureBtn_);
    capGrid->addWidget(captureFramesSpin_, 0, 0);
    capGrid->addWidget(grabFramesBtn_, 0, 1);
    capGrid->addWidget(livePreviewBtn_, 1, 0);
    capGrid->addWidget(stopCaptureBtn_, 1, 1);
    capGrid->setColumnStretch(0, 1);
    capGrid->setColumnStretch(1, 1);
    varexCol->addLayout(capGrid);

    radTriggerBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Send RAD Software Trigger"), varexCard_);
    IconManager::instance().bind(radTriggerBtn_, QStringLiteral("flash"), 16);
    radTriggerBtn_->setProperty("variant", QStringLiteral("secondary"));
    radTriggerBtn_->setVisible(false);
    varexCol->addWidget(radTriggerBtn_);

    detStatusNote_ = new QLabel(varexCard_);
    detStatusNote_->setObjectName(QStringLiteral("PanelNote"));
    detStatusNote_->setProperty("semanticRole", QStringLiteral("error"));
    detStatusNote_->setWordWrap(true);
    detStatusNote_->setVisible(false);
    varexCol->addWidget(detStatusNote_);

    layout->addWidget(varexCard_);

    // Context-sensitive Auxiliary Card A: S600 Collimator (HIDDEN when S300 is active!)
    colCard_ = new QFrame(body);
    colCard_->setObjectName(QStringLiteral("PanelCard"));
    auto *colCol = new QVBoxLayout(colCard_);
    colCol->setContentsMargins(0, 4, 0, 0);
    colCol->setSpacing(3);

    auto *colHead = new QHBoxLayout;
    colHead->setContentsMargins(0, 0, 0, 0);
    auto *colTitle = new QLabel(QCoreApplication::translate("CtStudio", "Collimator (COL600)"), colCard_);
    colTitle->setObjectName(QStringLiteral("SectionHeading"));
    colActualChip_ = new QLabel(QStringLiteral("100 × 100 mm"), colCard_);
    colActualChip_->setObjectName(QStringLiteral("StatusChip"));
    colHead->addWidget(colTitle);
    colHead->addStretch(1);
    colHead->addWidget(colActualChip_);
    colCol->addLayout(colHead);

    auto *colRow = new QHBoxLayout;
    colRow->setContentsMargins(0, 0, 0, 0);
    colRow->setSpacing(4);
    colHorizSpin_ = new QDoubleSpinBox(colCard_);
    colHorizSpin_->setRange(1.0, 400.0);
    colHorizSpin_->setDecimals(1);
    colHorizSpin_->setPrefix(QStringLiteral("H "));
    colHorizSpin_->setSuffix(QStringLiteral(" mm"));
    colHorizSpin_->setValue(100.0);
    colHorizSpin_->setMinimumWidth(0);
    colHorizSpin_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    colVertSpin_ = new QDoubleSpinBox(colCard_);
    colVertSpin_->setRange(1.0, 400.0);
    colVertSpin_->setDecimals(1);
    colVertSpin_->setPrefix(QStringLiteral("V "));
    colVertSpin_->setSuffix(QStringLiteral(" mm"));
    colVertSpin_->setValue(100.0);
    colVertSpin_->setMinimumWidth(0);
    colVertSpin_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    colApplyBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply"), colCard_);
    colApplyBtn_->setProperty("variant", QStringLiteral("secondary"));
    colRow->addWidget(colHorizSpin_, 1);
    colRow->addWidget(colVertSpin_, 1);
    colRow->addWidget(colApplyBtn_);
    colCol->addLayout(colRow);
    layout->addWidget(colCard_);

    // Context-sensitive Auxiliary Card B: S300 Filter (HIDDEN when S600 is active!)
    filterCard_ = new QFrame(body);
    filterCard_->setObjectName(QStringLiteral("PanelCard"));
    auto *fltCol = new QVBoxLayout(filterCard_);
    fltCol->setContentsMargins(0, 4, 0, 0);
    fltCol->setSpacing(3);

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
    detail::panels::configureFlexibleCombo(filterCombo_);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 0 · None (Air)"), 0);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 1 · 0.5 mm Al"), 1);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 2 · 0.5 mm Cu"), 2);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 3 · 1.0 mm Cu"), 3);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 4 · 1.0 mm Sn"), 4);
    filterCombo_->setCurrentIndex(1);
    filterApplyBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Apply"), filterCard_);
    filterApplyBtn_->setProperty("variant", QStringLiteral("secondary"));
    fltRow->addWidget(filterCombo_, 1);
    fltRow->addWidget(filterApplyBtn_);
    fltCol->addLayout(fltRow);
    layout->addWidget(filterCard_);

    layout->addStretch(1);
    auto *detScroll = ui::wrapScrollableBody(body, this);
    detScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    outer->addWidget(detScroll);

    // Signal connections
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
        const auto params = buildDirectConfigureParams(0, acq::QueuePolicy::Lossless);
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
        const auto params = buildDirectConfigureParams(count, acq::QueuePolicy::Lossless);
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
        const auto params = buildDirectConfigureParams(0, acq::QueuePolicy::LatestPreview);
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
    detachRuntime();
}

void DetectorAuxPanel::detachRuntime() {
    alive_->store(false, std::memory_order_release);
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    runtime_ = nullptr;
}

acq::DetectorConfigureParams DetectorAuxPanel::buildDirectConfigureParams(
    std::uint64_t targetCount, acq::QueuePolicy policy) const {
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
    p.policy = policy;
    p.enableOffsetCorr = corrOffsetCheck_->isChecked();
    p.enableGainCorr = corrGainCheck_->isChecked();
    p.enableDefectCorr = corrDefectCheck_->isChecked();
    return p;
}

void DetectorAuxPanel::syncSelectedModeConstraints(const acq::DetectorSnapshot &ds,
                                                   bool useSnapshotTrigger) {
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
    const double maxR = std::max(minR, std::floor(rawMaxR * 100.0) / 100.0);
    const QSignalBlocker bRate(detRateSpin_), bTrig(detTriggerCombo_);
    detRateSpin_->setRange(minR, maxR);
    if (detRateSpin_->value() < minR || detRateSpin_->value() > maxR) {
        detRateSpin_->setValue(std::clamp(cap->nominalRateHz, minR, maxR));
    }

    const int prevTrig = (!useSnapshotTrigger && detTriggerCombo_->count() > 0)
                             ? detTriggerCombo_->currentData().toInt()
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
    const bool isS600 = (acq::pairSource(activePair) == acq::SourceId::S600);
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
    ui::setToolTipIfChanged(
        identityBadge_,
        QStringLiteral("%1 · %2")
            .arg(QString::fromStdString(ds.identity.logicalId),
                 ds.identity.serialNumber.empty() ? QCoreApplication::translate("CtStudio", "Offline")
                                                  : QString::fromStdString(ds.identity.serialNumber)));

    const QString ledStatus = faulted ? QStringLiteral("fault")
                                      : (connected ? QStringLiteral("ready") : QStringLiteral("demo"));
    ui::setPropertyIfChanged(led_, "status", ledStatus);

    // Compact summary tile
    QString resText;
    for (const auto &m : ds.capabilities.modes) {
        if (m.modeId == ds.selectedModeId) {
            resText = QStringLiteral("%1×%2").arg(m.width).arg(m.height);
            break;
        }
    }
    const QString detIdTxt = QString::fromStdString(ds.identity.logicalId);
    ui::setTextIfChanged(
        detSummaryLabel_,
        connected
            ? QStringLiteral("%1 · M%2%3 · %4 Hz")
                  .arg(detIdTxt)
                  .arg(ds.selectedModeId)
                  .arg(resText.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(resText))
                  .arg(ds.activeConfig.rateHz, 0, 'f', 1)
            : QStringLiteral("%1 · %2").arg(detIdTxt, friendlyConnLabel(ds.connection)));

    if (faulted) {
        ui::setTextIfChanged(detStateChip_, QCoreApplication::translate("CtStudio", "Faulted"));
        ui::setPropertyIfChanged(detStateChip_, "chipState", QStringLiteral("fault"));
        ui::setPropertyIfChanged(detSummaryTile_, "tileState", QStringLiteral("fault"));
    } else if (ds.calibrating) {
        ui::setTextIfChanged(detStateChip_, QCoreApplication::translate("CtStudio", "Calibrating"));
        ui::setPropertyIfChanged(detStateChip_, "chipState", QStringLiteral("warn"));
        ui::setPropertyIfChanged(detSummaryTile_, "tileState", QStringLiteral("warn"));
    } else if (directActive || ds.acquiring) {
        ui::setTextIfChanged(detStateChip_, QCoreApplication::translate("CtStudio", "Live"));
        ui::setPropertyIfChanged(detStateChip_, "chipState", QStringLiteral("active"));
        ui::setPropertyIfChanged(detSummaryTile_, "tileState", QStringLiteral("active"));
    } else if (connected) {
        ui::setTextIfChanged(detStateChip_, QCoreApplication::translate("CtStudio", "Ready"));
        ui::setPropertyIfChanged(detStateChip_, "chipState", QStringLiteral("ok"));
        ui::setPropertyIfChanged(detSummaryTile_, "tileState", QStringLiteral("ok"));
    } else {
        ui::setTextIfChanged(detStateChip_, QCoreApplication::translate("CtStudio", "Offline"));
        ui::setPropertyIfChanged(detStateChip_, "chipState", QStringLiteral("neutral"));
        ui::setPropertyIfChanged(detSummaryTile_, "tileState", QString());
    }

    QString subLine;
    if (ds.calibrating) {
        subLine = QCoreApplication::translate("CtStudio", "Calibration: %1 (%2 / %3 frames)")
                      .arg(QString::fromLatin1(acq::toString(ds.calibrationProgress.stage)))
                      .arg(ds.calibrationProgress.completedFrames)
                      .arg(ds.calibrationProgress.totalFrames);
    } else {
        subLine = QCoreApplication::translate("CtStudio", "Frames R %1 · Drop %2 · Queue %3")
                      .arg(ds.receivedCount)
                      .arg(ds.droppedCount)
                      .arg(ds.queuedItems);
        if (directActive && directSnap.measuredFps > 0.05) {
            subLine += QStringLiteral(" · %1 fps").arg(directSnap.measuredFps, 0, 'f', 1);
        }
    }
    ui::setTextIfChanged(detCountsLabel_, subLine);

    ui::setTextIfChanged(
        detConnectBtn_,
        disconnected ? QCoreApplication::translate("CtStudio", "Connect")
                     : QCoreApplication::translate("CtStudio", "Disconnect"));
    IconManager::instance().bindDynamic(
        detConnectBtn_,
        disconnected ? QStringLiteral("plug_connected") : QStringLiteral("plug_disconnected"), 16);
    ui::setEnabledIfChanged(detConnectBtn_, !busy && !ds.acquiring && !ds.calibrating && !directActive);
    ui::setEnabledIfChanged(detRefreshBtn_, !busy && connected && !ds.acquiring && !ds.calibrating);
    if (varexCenterBtn_->isVisible() != isD4343) {
        varexCenterBtn_->setVisible(isD4343);
    }

    // Sync Varex 4343HE quick-control card (shown ONLY when D4343 is active)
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
            syncSelectedModeConstraints(ds, true);
            detRateSpin_->setValue(ds.activeConfig.rateHz);
            corrOffsetCheck_->setChecked(ds.activeConfig.enableOffsetCorr);
            corrGainCheck_->setChecked(ds.activeConfig.enableGainCorr);
            corrDefectCheck_->setChecked(ds.activeConfig.enableDefectCorr);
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
        ui::setEnabledIfChanged(grabFramesBtn_, canDirectCapture);
        ui::setEnabledIfChanged(livePreviewBtn_, canDirectCapture);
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

    // Context-sensitive Auxiliary Card visibility:
    // Show ONLY COL600 on S600 pairs, and ONLY FILTER300 on S300 pairs!
    if (colCard_->isVisible() != isS600) {
        colCard_->setVisible(isS600);
    }
    if (filterCard_->isVisible() != !isS600) {
        filterCard_->setVisible(!isS600);
    }

    const bool canControl = !runtime_->devices().isSessionLocked() &&
                            (runtime_->devices().currentRole() != acq::UserRole::Operator);
    const bool strictIdle = (sysState == acq::SystemState::Idle) && !busy;
    const bool pairChanged = !lastAuxPair_.has_value() || (*lastAuxPair_ != activePair);
    lastAuxPair_ = activePair;
    if (isS600) {
        auto *col = runtime_->devices().collimator();
        const auto cs = col ? col->snapshot() : acq::CollimatorSnapshot{};
        const bool colReady = (cs.connection == acq::ConnectionState::Connected) &&
                              (cs.quality == acq::DataQuality::Fresh);
        if (pairChanged && colReady) {
            if (!colHorizSpin_->hasFocus()) {
                QSignalBlocker bh(colHorizSpin_);
                colHorizSpin_->setValue(cs.actualHorizontalMm);
            }
            if (!colVertSpin_->hasFocus()) {
                QSignalBlocker bv(colVertSpin_);
                colVertSpin_->setValue(cs.actualVerticalMm);
            }
        }
        ui::setTextIfChanged(
            colActualChip_,
            cs.quality == acq::DataQuality::Fresh
                ? QStringLiteral("%1 × %2 mm").arg(cs.actualHorizontalMm, 0, 'f', 0).arg(cs.actualVerticalMm, 0, 'f', 0)
                : QCoreApplication::translate("CtStudio", "Unknown"));
        ui::setPropertyIfChanged(
            colActualChip_, "chipState",
            cs.quality == acq::DataQuality::Fresh ? (cs.inPosition ? QStringLiteral("ok") : QStringLiteral("warn"))
                                                  : QStringLiteral("neutral"));
        ui::setEnabledIfChanged(colHorizSpin_, canControl && strictIdle && colReady);
        ui::setEnabledIfChanged(colVertSpin_, canControl && strictIdle && colReady);
        ui::setEnabledIfChanged(colApplyBtn_, canControl && strictIdle && colReady);
    } else {
        auto *flt = runtime_->devices().filterChanger();
        const auto fs = flt ? flt->snapshot() : acq::FilterSnapshot{};
        const bool fltReady = (fs.connection == acq::ConnectionState::Connected) &&
                              (fs.quality == acq::DataQuality::Fresh);
        if (pairChanged && fltReady && !filterCombo_->hasFocus()) {
            const int idx = filterCombo_->findData(fs.actualSlot);
            if (idx >= 0) {
                QSignalBlocker bf(filterCombo_);
                filterCombo_->setCurrentIndex(idx);
            }
        }
        ui::setTextIfChanged(
            filterActualChip_,
            fs.quality == acq::DataQuality::Fresh
                ? QCoreApplication::translate("CtStudio", "Slot %1").arg(fs.actualSlot)
                : QCoreApplication::translate("CtStudio", "Unknown"));
        ui::setPropertyIfChanged(
            filterActualChip_, "chipState",
            fs.quality == acq::DataQuality::Fresh ? (fs.inPosition ? QStringLiteral("ok") : QStringLiteral("warn"))
                                                  : QStringLiteral("neutral"));
        ui::setEnabledIfChanged(filterCombo_, canControl && strictIdle && fltReady);
        ui::setEnabledIfChanged(filterApplyBtn_, canControl && strictIdle && fltReady);
    }
}

} // namespace ct
