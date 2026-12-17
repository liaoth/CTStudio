#include "ui/components/SafetyStatusBanner.h"
#include "ui/components/PlcStatusStrip.h"

#include "acquisition/AcquisitionRuntime.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"

#include <QCoreApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QPaintEvent>
#include <QPainter>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QSizePolicy>
#include <QVariant>

#include <algorithm>

namespace ct {
namespace {

QString pairDisplayName(acq::PairId pair) {
    switch (pair) {
    case acq::PairId::P300_AREA: return QCoreApplication::translate("CtStudio", "300kV Area");
    case acq::PairId::P300_LINE: return QCoreApplication::translate("CtStudio", "300kV Line");
    case acq::PairId::P600_AREA: return QCoreApplication::translate("CtStudio", "600kV Area");
    case acq::PairId::P600_LINE: return QCoreApplication::translate("CtStudio", "600kV Line");
    }
    return QCoreApplication::translate("CtStudio", "Unknown Pair");
}

QString sysStateDisplayName(acq::SystemState st) {
    switch (st) {
    case acq::SystemState::Idle: return QCoreApplication::translate("CtStudio", "Idle");
    case acq::SystemState::Preparing: return QCoreApplication::translate("CtStudio", "Preparing");
    case acq::SystemState::Acquiring: return QCoreApplication::translate("CtStudio", "Acquiring");
    case acq::SystemState::Switching: return QCoreApplication::translate("CtStudio", "Switching");
    case acq::SystemState::Stopping: return QCoreApplication::translate("CtStudio", "Stopping");
    case acq::SystemState::Maintenance: return QCoreApplication::translate("CtStudio", "Maintenance");
    case acq::SystemState::FaultLocked: return QCoreApplication::translate("CtStudio", "Fault Locked");
    }
    return QCoreApplication::translate("CtStudio", "Unconfigured");
}

QString roleDisplayName(acq::UserRole role) {
    switch (role) {
    case acq::UserRole::Operator: return QCoreApplication::translate("CtStudio", "Operator");
    case acq::UserRole::MaintenanceEngineer: return QCoreApplication::translate("CtStudio", "Engineer");
    case acq::UserRole::Admin: return QCoreApplication::translate("CtStudio", "Admin");
    }
    return QCoreApplication::translate("CtStudio", "Operator");
}

QString roleKindKey(acq::UserRole role, bool locked) {
    if (locked) return QStringLiteral("locked");
    switch (role) {
    case acq::UserRole::Admin: return QStringLiteral("admin");
    case acq::UserRole::MaintenanceEngineer: return QStringLiteral("engineer");
    case acq::UserRole::Operator: return QStringLiteral("operator");
    }
    return QStringLiteral("operator");
}

} // namespace

SafetyStatusBanner::SafetyStatusBanner(acq::AcquisitionRuntime *runtime,
                                       QWidget *parent)
    : QFrame(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("SafetyStatusBanner"));
    setFrameShape(QFrame::NoFrame);
    setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Expanding);
    setProperty("bannerState", QStringLiteral("idle"));
    statePulse_ = new ui::SmoothTransitionHelper(this);

    auto *row = new QHBoxLayout(this);
    row->setContentsMargins(6, 2, 6, 2);
    row->setSpacing(6);

    led_ = new QLabel(this);
    led_->setObjectName(QStringLiteral("StatusLed"));
    led_->setProperty("status", QStringLiteral("ready"));
    row->addWidget(led_);

    emissionBadge_ = new QLabel(this);
    emissionBadge_->setObjectName(QStringLiteral("SafetyEmissionBadge"));
    emissionBadge_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    emissionBadge_->setVisible(false);
    row->addWidget(emissionBadge_);

    modeBadge_ = new QLabel(QCoreApplication::translate("CtStudio", "SIM"), this);
    modeBadge_->setObjectName(QStringLiteral("SafetyModeBadge"));
    modeBadge_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    modeBadge_->setProperty("modeKind", QStringLiteral("sim"));
    row->addWidget(modeBadge_);

    pairLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "300kV Area"), this);
    pairLabel_->setObjectName(QStringLiteral("SafetyPairLabel"));
    pairLabel_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    row->addWidget(pairLabel_);

    interlockBadge_ = new QLabel(QCoreApplication::translate("CtStudio", "Interlock OK"), this);
    interlockBadge_->setObjectName(QStringLiteral("SafetyInterlockBadge"));
    interlockBadge_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    interlockBadge_->setProperty("interlockState", QStringLiteral("ready"));
    row->addWidget(interlockBadge_);
    plcStatus_=new PlcStatusStrip(true,this);
    row->addWidget(plcStatus_);

    stateLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Idle"), this);
    stateLabel_->setObjectName(QStringLiteral("SafetyStateLabel"));
    stateLabel_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    row->addWidget(stateLabel_);

    readoutLabel_ = new QLabel(QStringLiteral("0.0 kV · 0.0 µA"), this);
    readoutLabel_->setObjectName(QStringLiteral("SafetyReadoutLabel"));
    readoutLabel_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    readoutLabel_->setProperty("bannerState", QStringLiteral("idle"));
    row->addWidget(readoutLabel_);

    detailLabel_ = new QLabel(this);
    detailLabel_->setObjectName(QStringLiteral("SafetyDetailLabel"));
    detailLabel_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    detailLabel_->setVisible(false);
    row->addWidget(detailLabel_);

    roleButton_ = new QPushButton(QCoreApplication::translate("CtStudio", "Operator (operator)"), this);
    roleButton_->setObjectName(QStringLiteral("SafetyRoleButton"));
    roleButton_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    roleButton_->setProperty("roleKind", QStringLiteral("operator"));
    IconManager::instance().bind(roleButton_, QStringLiteral("person"), 16);
    connect(roleButton_, &QPushButton::clicked, this, [this]() {
        if (onRequestSwitchAccount) onRequestSwitchAccount();
    });
    row->addWidget(roleButton_);

    lockBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Lock"), this);
    lockBtn_->setObjectName(QStringLiteral("SafetyLockBtn"));
    lockBtn_->setProperty("variant", QStringLiteral("secondary"));
    lockBtn_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    lockBtn_->setVisible(false);
    lockBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Lock privileged session immediately and drop to Operator role"));
    IconManager::instance().bind(lockBtn_, QStringLiteral("lock_closed"), 16);
    connect(lockBtn_, &QPushButton::clicked, this, [this]() {
        if (onRequestLockSession) onRequestLockSession();
    });
    row->addWidget(lockBtn_);

    faultResetBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Reset Fault"), this);
    faultResetBtn_->setObjectName(QStringLiteral("SafetyFaultResetBtn"));
    faultResetBtn_->setProperty("variant", QStringLiteral("secondary"));
    faultResetBtn_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    faultResetBtn_->setVisible(false);
    faultResetBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Attempt to reset FaultLocked latch after confirming interlock recovery"));
    connect(faultResetBtn_, &QPushButton::clicked, this, [this]() {
        if (onRequestFaultReset) onRequestFaultReset();
    });
    row->addWidget(faultResetBtn_);

    beamOffBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Beam Off (F12)"), this);
    beamOffBtn_->setObjectName(QStringLiteral("SafetyBeamOffBtn"));
    ui::styleStopButton(beamOffBtn_);
    beamOffBtn_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    beamOffBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Software beam-off command (F12), not a hardware E-Stop circuit"));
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

void SafetyStatusBanner::detachRuntime() {
    runtime_ = nullptr;
    onRequestBeamOff = {};
    onRequestFaultReset = {};
    onRequestSwitchAccount = {};
    onRequestLockSession = {};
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

QPushButton *SafetyStatusBanner::roleButton() const {
    return roleButton_;
}

QPushButton *SafetyStatusBanner::lockButton() const {
    return lockBtn_;
}

void SafetyStatusBanner::refreshFromRuntime() {
    if (!runtime_ || refreshing_) return;
    QScopedValueRollback<bool> refreshGuard(refreshing_, true);
    auto &dm = runtime_->devices();
    const auto pair = dm.activePair();
    const auto sysState = dm.systemState();
    const auto gate = dm.evaluateRuntimeSafetyGate();
    const auto srcSnap = dm.activeSource() ? dm.activeSource()->snapshot() : acq::SourceSnapshot{};
    const auto role = dm.currentRole();
    const auto motion=dm.motion()?dm.motion()->snapshot():acq::MotionSnapshot{};
    plcStatus_->setSnapshot(motion.plcSafety);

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

    auto setHiddenFlag = [](QWidget *w, bool visible, bool &changed) {
        if (!w) return;
        const bool wasVisible = !w->isHidden();
        if (wasVisible != visible) {
            w->setVisible(visible);
            changed = true;
        }
    };

    bool layoutChanged = false;
    setHiddenFlag(led_, true, layoutChanged);
    setHiddenFlag(modeBadge_, true, layoutChanged);
    setHiddenFlag(interlockBadge_, true, layoutChanged);
    setHiddenFlag(readoutLabel_, true, layoutChanged);
    setHiddenFlag(roleButton_, true, layoutChanged);
    setHiddenFlag(beamOffBtn_, true, layoutChanged);

    if (nextBannerState == QStringLiteral("xray")) {
        ui::setTextIfChanged(emissionBadge_, QCoreApplication::translate("CtStudio", "X-RAY ON · EMISSION ACTIVE"));
        setHiddenFlag(emissionBadge_, true, layoutChanged);
    } else if (nextBannerState == QStringLiteral("fault")) {
        const QString badgeTxt =
            xrayOn ? QCoreApplication::translate("CtStudio", "X-RAY ON · INTERLOCK FAULT")
                   : (sysState == acq::SystemState::FaultLocked
                          ? QCoreApplication::translate("CtStudio", "Fault Locked")
                          : QCoreApplication::translate("CtStudio", "Interlock Blocked"));
        ui::setTextIfChanged(emissionBadge_, badgeTxt);
        setHiddenFlag(emissionBadge_, true, layoutChanged);
    } else {
        setHiddenFlag(emissionBadge_, false, layoutChanged);
    }

    ui::setTextIfChanged(modeBadge_, sim ? QCoreApplication::translate("CtStudio", "SIM")
                                         : QCoreApplication::translate("CtStudio", "REAL"));
    ui::setToolTipIfChanged(modeBadge_,
                            sim ? QCoreApplication::translate("CtStudio", "Simulated device mode: cannot substitute for real hardware or safety interlock acceptance")
                                : QCoreApplication::translate("CtStudio", "Real hardware mode: S/N %1")
                                      .arg(QString::fromStdString(srcSnap.identity.serialNumber)));
    setDynamicPropertyIfChanged(modeBadge_, "modeKind",
                                sim ? QStringLiteral("sim") : QStringLiteral("real"));

    ui::setTextIfChanged(pairLabel_, pairDisplayName(pair));
    ui::setToolTipIfChanged(pairLabel_, QString::fromLatin1(acq::toString(pair)));

    const bool gateOk = gate.ok();
    ui::setTextIfChanged(interlockBadge_,
                         gateOk ? QCoreApplication::translate("CtStudio", "Interlock OK")
                                : QCoreApplication::translate("CtStudio", "Interlock Blocked"));
    ui::setToolTipIfChanged(interlockBadge_,
                            gateOk ? QCoreApplication::translate("CtStudio", "Safety interlocks OK (Door · E-Stop · Cooling normal)")
                                   : QString::fromUtf8(gate.message.c_str()));
    setDynamicPropertyIfChanged(interlockBadge_, "interlockState",
                                gateOk ? QStringLiteral("ready") : QStringLiteral("fault"));
    if (motion.plcSafety.configured) {
        ui::setTextIfChanged(
            modeBadge_,
            sim ? QCoreApplication::translate("CtStudio", "PLC 实机 / 射线源模拟")
                : QCoreApplication::translate("CtStudio", "PLC 实机 / 射线源实机"));
        ui::setToolTipIfChanged(
            modeBadge_,
            QCoreApplication::translate(
                "CtStudio",
                "运动与门／门钥匙／急停／总联锁来自真实 PLC；射线源与探测器按各自配置运行。"));
        if (gateOk) {
            ui::setTextIfChanged(
                interlockBadge_,
                QCoreApplication::translate("CtStudio", "PLC 总联锁生效"));
            ui::setToolTipIfChanged(
                interlockBadge_,
                QCoreApplication::translate(
                    "CtStudio",
                    "PLC 门／门钥匙／急停／总联锁（Q_42KA02_1）已接入 ISafetyMonitor 参与出束门控（叠加射线源本体冷却与联锁检查）。"));
        }
    }

    const QString stateTxt = sysStateDisplayName(sysState);
    ui::setTextIfChanged(stateLabel_, stateTxt);
    const bool showStateLabel = !( !emissionBadge_->isHidden() && emissionBadge_->text() == stateTxt );
    setHiddenFlag(stateLabel_, showStateLabel, layoutChanged);

    const QString readout = QStringLiteral("%1 kV · %2 µA")
                                .arg(srcSnap.actualKv, 0, 'f', 1)
                                .arg(srcSnap.actualMicroAmp, 0, 'f', 1);
    ui::setTextIfChanged(readoutLabel_, readout);

    const bool compact = property("compactBanner").toBool();
    setHiddenFlag(pairLabel_, !compact, layoutChanged);

    QString detailText;
    if (!gateOk) {
        detailText = QString::fromUtf8(gate.message.c_str());
    } else if (sysState == acq::SystemState::FaultLocked) {
        detailText = QCoreApplication::translate("CtStudio", "System is fault-locked; reset after confirming safety recovery");
    } else if (xrayOn) {
        detailText = QCoreApplication::translate("CtStudio", "HV emission active · Click button on right or press F12 for Beam Off");
    }
    if (faulted) {
        const QString elidedDetail = detailLabel_->fontMetrics().elidedText(
            detailText, Qt::ElideRight, compact ? 110 : 160);
        ui::setTextIfChanged(detailLabel_, elidedDetail);
        setHiddenFlag(detailLabel_, !elidedDetail.isEmpty(), layoutChanged);
    } else {
        if (!detailLabel_->text().isEmpty()) detailLabel_->clear();
        setHiddenFlag(detailLabel_, false, layoutChanged);
    }
    ui::setToolTipIfChanged(led_, detailText.isEmpty() ? stateTxt : detailText);
    ui::setToolTipIfChanged(emissionBadge_, detailText);
    ui::setToolTipIfChanged(detailLabel_, detailText);
    ui::setToolTipIfChanged(stateLabel_, detailText);

    const bool locked = runtime_->auth().isLocked();
    const auto userId = QString::fromStdString(dm.currentUserId());
    const QString fullRoleText = locked
        ? QCoreApplication::translate("CtStudio", "Locked · %1").arg(userId)
        : QStringLiteral("%1 (%2)").arg(roleDisplayName(role), userId);
    const QString roleText = compact
        ? (locked ? QCoreApplication::translate("CtStudio", "Locked") : roleDisplayName(role))
        : fullRoleText;
    ui::setTextIfChanged(roleButton_, roleText);
    ui::setToolTipIfChanged(
        roleButton_,
        QStringLiteral("%1 — %2").arg(
            fullRoleText,
            locked ? QCoreApplication::translate("CtStudio", "Session locked: privileged controls disabled. Click to enter password or switch account")
                   : QCoreApplication::translate("CtStudio", "Active account & role. Click to switch account or sign in to a privileged role")));
    setDynamicPropertyIfChanged(roleButton_, "roleKind", roleKindKey(role, locked));

    const bool showLock = !locked && (role != acq::UserRole::Operator);
    ui::setTextIfChanged(lockBtn_, QCoreApplication::translate("CtStudio", "Lock"));
    setHiddenFlag(lockBtn_, showLock, layoutChanged);

    const bool showReset = (sysState == acq::SystemState::FaultLocked);
    ui::setTextIfChanged(faultResetBtn_, QCoreApplication::translate("CtStudio", "Reset Fault"));
    setHiddenFlag(faultResetBtn_, showReset, layoutChanged);

    const QString fullBeamOff = QCoreApplication::translate("CtStudio", "Beam Off (F12)");
    ui::setTextIfChanged(beamOffBtn_, fullBeamOff);
    ui::setEnabledIfChanged(faultResetBtn_, !faultResetBusy_);
    ui::setEnabledIfChanged(beamOffBtn_, !beamOffBusy_);

    // Priority-ordered width shedding: always preserve Beam Off & Fault Reset within titlebar budget.
    const int maxBudget = property("titleBarMaxWidth").toInt();
    if (maxBudget > 0) {
        auto currentLayoutWidth = [this]() {
            if (layout()) {
                layout()->invalidate();
                layout()->activate();
            }
            return std::max(minimumSizeHint().width(), sizeHint().width());
        };
        auto shedWidget = [&](QWidget *w) {
            if (w && !w->isHidden() && currentLayoutWidth() > maxBudget) {
                w->setVisible(false);
                layoutChanged = true;
            }
        };
        auto shedText = [&](QAbstractButton *btn) {
            if (btn && !btn->isHidden() && !btn->text().isEmpty() && currentLayoutWidth() > maxBudget) {
                btn->setText(QString());
                layoutChanged = true;
            }
        };

        shedWidget(detailLabel_);
        shedWidget(pairLabel_);
        shedWidget(modeBadge_);
        shedWidget(stateLabel_);
        shedWidget(interlockBadge_);
        shedWidget(plcStatus_);
        if (!xrayOn) {
            shedWidget(readoutLabel_);
        }
        shedText(lockBtn_);
        shedText(roleButton_);
        if (xrayOn) {
            shedWidget(readoutLabel_);
        }
        shedWidget(lockBtn_);
        shedWidget(roleButton_);
        shedWidget(emissionBadge_);
        shedWidget(led_);

        if (currentLayoutWidth() > maxBudget) {
            const QString compactBeamOff = fullBeamOff.section(QStringLiteral(" ("), 0, 0);
            if (!compactBeamOff.isEmpty() && beamOffBtn_->text() != compactBeamOff) {
                beamOffBtn_->setText(compactBeamOff);
                layoutChanged = true;
            }
        }
    }

    if (bannerChanged || layoutChanged) {
        if (bannerChanged && statePulse_) {
            statePulse_->setValue(1.0);
            pulseAlpha_ = 1.0;
            statePulse_->animateTo(0.0, true, [this](double v) {
                pulseAlpha_ = v;
                update();
            });
        }
        if (layout()) {
            layout()->invalidate();
            layout()->activate();
        }
        updateGeometry();
    }
}

bool SafetyStatusBanner::event(QEvent *ev) {
    const bool handled = QFrame::event(ev);
    if (!ev || refreshing_ || !runtime_ || !parentWidget()) return handled;
    const auto type = ev->type();
    if (type == QEvent::DynamicPropertyChange) {
        auto *dpe = static_cast<QDynamicPropertyChangeEvent *>(ev);
        if (dpe->propertyName() == "compactBanner" ||
            dpe->propertyName() == "titleBarMaxWidth") {
            refreshFromRuntime();
        }
    } else if (type == QEvent::FontChange || type == QEvent::StyleChange ||
               type == QEvent::LanguageChange) {
        refreshFromRuntime();
    }
    return handled;
}

void SafetyStatusBanner::paintEvent(QPaintEvent *event) {
    QFrame::paintEvent(event);
    if (pulseAlpha_ > 0.01) {
        QPainter p(this);
        const auto &tok = theme::tokens();
        QColor tint = (currentBannerState_ == QStringLiteral("fault")) ? tok.danger
                      : (currentBannerState_ == QStringLiteral("xray")) ? tok.warning
                                                                        : tok.accent;
        tint.setAlphaF(0.14 * pulseAlpha_);
        p.fillRect(rect(), tint);
    }
}

} // namespace ct
