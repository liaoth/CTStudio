#include "ui/components/SafetyStatusBanner.h"

#include "acquisition/AcquisitionRuntime.h"
#include "ui/components/UiPrimitives.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSizePolicy>
#include <QVariant>

namespace ct {
namespace {

QString pairDisplayName(acq::PairId pair) {
    switch (pair) {
    case acq::PairId::P300_AREA: return QStringLiteral("300kV 面阵");
    case acq::PairId::P300_LINE: return QStringLiteral("300kV 线阵");
    case acq::PairId::P600_AREA: return QStringLiteral("600kV 面阵");
    case acq::PairId::P600_LINE: return QStringLiteral("600kV 线阵");
    }
    return QStringLiteral("未知组合");
}

QString sysStateDisplayName(acq::SystemState st) {
    switch (st) {
    case acq::SystemState::Idle: return QStringLiteral("待机");
    case acq::SystemState::Preparing: return QStringLiteral("准备中");
    case acq::SystemState::Acquiring: return QStringLiteral("采集中");
    case acq::SystemState::Switching: return QStringLiteral("切换中");
    case acq::SystemState::Stopping: return QStringLiteral("停止中");
    case acq::SystemState::Maintenance: return QStringLiteral("维护中");
    case acq::SystemState::FaultLocked: return QStringLiteral("故障锁定");
    }
    return QStringLiteral("未配置");
}

QString roleDisplayName(acq::UserRole role) {
    return role == acq::UserRole::MaintenanceEngineer
               ? QStringLiteral("维护工程师")
               : QStringLiteral("操作员");
}

} // namespace

SafetyStatusBanner::SafetyStatusBanner(acq::AcquisitionRuntime *runtime,
                                       QWidget *parent)
    : QFrame(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("SafetyStatusBanner"));
    setFrameShape(QFrame::NoFrame);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setProperty("bannerState", QStringLiteral("idle"));

    auto *row = new QHBoxLayout(this);
    row->setContentsMargins(10, 4, 10, 4);
    row->setSpacing(8);

    led_ = new QLabel(this);
    led_->setObjectName(QStringLiteral("StatusLed"));
    led_->setProperty("status", QStringLiteral("ready"));
    row->addWidget(led_);

    emissionBadge_ = new QLabel(this);
    emissionBadge_->setObjectName(QStringLiteral("SafetyEmissionBadge"));
    emissionBadge_->setVisible(false);
    row->addWidget(emissionBadge_);

    modeBadge_ = new QLabel(QStringLiteral("SIM 模拟"), this);
    modeBadge_->setObjectName(QStringLiteral("SafetyModeBadge"));
    modeBadge_->setProperty("modeKind", QStringLiteral("sim"));
    row->addWidget(modeBadge_);

    pairLabel_ = new QLabel(QStringLiteral("300kV 面阵"), this);
    pairLabel_->setObjectName(QStringLiteral("SafetyPairLabel"));
    row->addWidget(pairLabel_);

    interlockBadge_ = new QLabel(QStringLiteral("联锁正常"), this);
    interlockBadge_->setObjectName(QStringLiteral("SafetyInterlockBadge"));
    interlockBadge_->setProperty("interlockState", QStringLiteral("ready"));
    row->addWidget(interlockBadge_);

    stateLabel_ = new QLabel(QStringLiteral("待机"), this);
    stateLabel_->setObjectName(QStringLiteral("SafetyStateLabel"));
    row->addWidget(stateLabel_);

    readoutLabel_ = new QLabel(QStringLiteral("0.0 kV · 0.0 µA"), this);
    readoutLabel_->setObjectName(QStringLiteral("SafetyReadoutLabel"));
    readoutLabel_->setProperty("bannerState", QStringLiteral("idle"));
    row->addWidget(readoutLabel_);

    detailLabel_ = new QLabel(this);
    detailLabel_->setObjectName(QStringLiteral("SafetyDetailLabel"));
    detailLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    row->addWidget(detailLabel_, 1);

    roleBadge_ = new QLabel(QStringLiteral("操作员"), this);
    roleBadge_->setObjectName(QStringLiteral("SafetyRoleBadge"));
    row->addWidget(roleBadge_);

    faultResetBtn_ = new QPushButton(QStringLiteral("故障复位"), this);
    faultResetBtn_->setObjectName(QStringLiteral("SafetyFaultResetBtn"));
    faultResetBtn_->setProperty("variant", QStringLiteral("secondary"));
    faultResetBtn_->setVisible(false);
    faultResetBtn_->setToolTip(QStringLiteral("在确认安全联锁恢复后尝试复位 FaultLocked 锁存"));
    connect(faultResetBtn_, &QPushButton::clicked, this, [this]() {
        if (onRequestFaultReset) onRequestFaultReset();
    });
    row->addWidget(faultResetBtn_);

    beamOffBtn_ = new QPushButton(QStringLiteral("软件关束 (F12)"), this);
    beamOffBtn_->setObjectName(QStringLiteral("SafetyBeamOffBtn"));
    ui::styleStopButton(beamOffBtn_);
    beamOffBtn_->setToolTip(QStringLiteral("软件关束命令（F12），非硬件急停回路"));
    connect(beamOffBtn_, &QPushButton::clicked, this, [this]() {
        if (onRequestBeamOff) onRequestBeamOff();
    });
    row->addWidget(beamOffBtn_);

    refreshFromRuntime();
}

void SafetyStatusBanner::setDynamicPropertyIfChanged(QWidget *w, const char *name,
                                                     const QString &value,
                                                     bool *anyChanged) {
    if (!w) return;
    if (w->property(name).toString() != value) {
        w->setProperty(name, value);
        ui::repolishWidget(w);
        if (anyChanged) *anyChanged = true;
    }
}

void SafetyStatusBanner::setBusyFlags(bool beamOffBusy, bool faultResetBusy) {
    beamOffBusy_ = beamOffBusy;
    faultResetBusy_ = faultResetBusy;
    ui::setEnabledIfChanged(beamOffBtn_, !beamOffBusy_);
    ui::setEnabledIfChanged(faultResetBtn_, !faultResetBusy_);
}

QString SafetyStatusBanner::bannerState() const {
    return currentBannerState_;
}

QPushButton *SafetyStatusBanner::beamOffButton() const {
    return beamOffBtn_;
}

QPushButton *SafetyStatusBanner::faultResetButton() const {
    return faultResetBtn_;
}

void SafetyStatusBanner::refreshFromRuntime() {
    if (!runtime_) return;
    auto &dm = runtime_->devices();
    const auto pair = dm.activePair();
    const auto sysState = dm.systemState();
    const auto gate = dm.evaluateRuntimeSafetyGate();
    const auto srcSnap = dm.activeSource() ? dm.activeSource()->snapshot() : acq::SourceSnapshot{};
    const auto role = dm.currentRole();

    const bool xrayOn = srcSnap.xrayActualOn.value_or(false);
    const bool faulted = (sysState == acq::SystemState::FaultLocked) || !gate.ok();
    const bool sim = srcSnap.identity.simulated;

    QString nextBannerState = QStringLiteral("idle");
    if (faulted) {
        nextBannerState = QStringLiteral("fault");
    } else if (xrayOn) {
        nextBannerState = QStringLiteral("xray");
    }
    const bool bannerChanged = (nextBannerState != currentBannerState_);
    currentBannerState_ = nextBannerState;

    QString ledStatus = QStringLiteral("ready");
    if (faulted) {
        ledStatus = QStringLiteral("fault");
    } else if (xrayOn || sim) {
        ledStatus = QStringLiteral("demo");
    }

    setDynamicPropertyIfChanged(this, "bannerState", nextBannerState);
    setDynamicPropertyIfChanged(led_, "status", ledStatus);
    setDynamicPropertyIfChanged(emissionBadge_, "bannerState", nextBannerState);
    setDynamicPropertyIfChanged(readoutLabel_, "bannerState", nextBannerState);

    if (nextBannerState == QStringLiteral("xray")) {
        ui::setTextIfChanged(emissionBadge_, QStringLiteral("X-RAY ON · 正在出束"));
        if (!emissionBadge_->isVisible()) emissionBadge_->setVisible(true);
    } else if (nextBannerState == QStringLiteral("fault")) {
        const QString badgeTxt =
            xrayOn ? QStringLiteral("X-RAY ON · 联锁故障")
                   : (sysState == acq::SystemState::FaultLocked
                          ? QStringLiteral("故障锁定")
                          : QStringLiteral("联锁阻断"));
        ui::setTextIfChanged(emissionBadge_, badgeTxt);
        if (!emissionBadge_->isVisible()) emissionBadge_->setVisible(true);
    } else {
        if (emissionBadge_->isVisible()) emissionBadge_->setVisible(false);
    }

    ui::setTextIfChanged(modeBadge_, sim ? QStringLiteral("SIM 模拟") : QStringLiteral("REAL 实机"));
    ui::setToolTipIfChanged(modeBadge_,
                            sim ? QStringLiteral("模拟设备模式：不可替代真机与安全联锁验收")
                                : QStringLiteral("实机连接模式：序列号 %1")
                                      .arg(QString::fromStdString(srcSnap.identity.serialNumber)));
    setDynamicPropertyIfChanged(modeBadge_, "modeKind",
                                sim ? QStringLiteral("sim") : QStringLiteral("real"));

    ui::setTextIfChanged(pairLabel_, pairDisplayName(pair));
    ui::setToolTipIfChanged(pairLabel_, QString::fromLatin1(acq::toString(pair)));

    const bool gateOk = gate.ok();
    ui::setTextIfChanged(interlockBadge_,
                         gateOk ? QStringLiteral("联锁正常") : QStringLiteral("联锁阻断"));
    ui::setToolTipIfChanged(interlockBadge_,
                            gateOk ? QStringLiteral("安全联锁正常（门禁 · 急停 · 冷却正常）")
                                   : QString::fromUtf8(gate.message.c_str()));
    setDynamicPropertyIfChanged(interlockBadge_, "interlockState",
                                gateOk ? QStringLiteral("ready") : QStringLiteral("fault"));

    ui::setTextIfChanged(stateLabel_, sysStateDisplayName(sysState));

    const QString readout = QStringLiteral("%1 kV · %2 µA")
                                .arg(srcSnap.actualKv, 0, 'f', 1)
                                .arg(srcSnap.actualMicroAmp, 0, 'f', 1);
    ui::setTextIfChanged(readoutLabel_, readout);

    QString detailText;
    if (!gateOk) {
        detailText = QString::fromUtf8(gate.message.c_str());
    } else if (sysState == acq::SystemState::FaultLocked) {
        detailText = QStringLiteral("系统处于故障锁定，确认安全后可执行复位");
    } else if (xrayOn) {
        detailText = QStringLiteral("高压出束中 · 软件关束请点右侧按钮或按 F12");
    }
    ui::setTextIfChanged(detailLabel_, detailText);
    ui::setToolTipIfChanged(detailLabel_, detailText);

    ui::setTextIfChanged(roleBadge_, roleDisplayName(role));
    ui::setToolTipIfChanged(roleBadge_, QStringLiteral("当前操作角色"));

    const bool showReset = (sysState == acq::SystemState::FaultLocked);
    if (faultResetBtn_->isVisible() != showReset) {
        faultResetBtn_->setVisible(showReset);
    }
    ui::setEnabledIfChanged(faultResetBtn_, !faultResetBusy_);
    ui::setEnabledIfChanged(beamOffBtn_, !beamOffBusy_);

    if (bannerChanged) {
        updateGeometry();
    }
}

} // namespace ct
