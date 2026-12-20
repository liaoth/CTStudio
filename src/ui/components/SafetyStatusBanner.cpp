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
    faultResetBtn_->setVisible(true);
    faultResetBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Attempt to reset FaultLocked latch after confirming interlock recovery"));
    connect(faultResetBtn_, &QPushButton::clicked, this, [this]() {
        if (onRequestFaultReset) onRequestFaultReset();
    });
    row->addWidget(faultResetBtn_);

    beamOffBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "E-Stop (F12)"), this);
    beamOffBtn_->setObjectName(QStringLiteral("SafetyBeamOffBtn"));
    ui::styleStopButton(beamOffBtn_);
    beamOffBtn_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    beamOffBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Software E-Stop (F12): shut down X-ray sources, stop detector capture, and halt all motion axes"));
    connect(beamOffBtn_, &QPushButton::clicked, this, [this]() {
        if (onRequestBeamOff) onRequestBeamOff();
    });
    row->addWidget(beamOffBtn_);

    // Minimal top-right title bar: keep only Account, Lock, Fault Reset, and Software E-Stop.
    for (QWidget *hidden : {static_cast<QWidget *>(led_), static_cast<QWidget *>(emissionBadge_),
                            static_cast<QWidget *>(modeBadge_), static_cast<QWidget *>(pairLabel_),
                            static_cast<QWidget *>(interlockBadge_), static_cast<QWidget *>(plcStatus_),
                            static_cast<QWidget *>(stateLabel_), static_cast<QWidget *>(readoutLabel_),
                            static_cast<QWidget *>(detailLabel_)}) {
        if (hidden) hidden->setVisible(false);
    }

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
    const auto sysState = dm.systemState();
    const auto gate = dm.evaluateRuntimeSafetyGate();
    const auto srcSnap = dm.activeSource() ? dm.activeSource()->snapshot() : acq::SourceSnapshot{};
    const auto role = dm.currentRole();
    const auto motion=dm.motion()?dm.motion()->snapshot():acq::MotionSnapshot{};
    plcStatus_->setSnapshot(motion.plcSafety);

    bool xrayOn = false;
    bool realEmission = false;
    for (auto id : {acq::SourceId::S300, acq::SourceId::S600}) {
        auto *source = dm.source(id);
        if (!source) continue;
        const auto snap = source->snapshot();
        if (!snap.xrayActualOn.value_or(false)) continue;
        xrayOn = true;
        realEmission |= !snap.identity.simulated;
    }
    if (xrayOn) emissionBadge_->setText(QStringLiteral("\u2622 ") +
        (realEmission ? QCoreApplication::translate("CtStudio", "X-RAY ON")
                      : QCoreApplication::translate("CtStudio", "Simulated X-rays")));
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
    setHiddenFlag(led_, false, layoutChanged);
    setHiddenFlag(emissionBadge_, xrayOn, layoutChanged);
    setHiddenFlag(modeBadge_, false, layoutChanged);
    setHiddenFlag(pairLabel_, false, layoutChanged);
    setHiddenFlag(interlockBadge_, false, layoutChanged);
    setHiddenFlag(plcStatus_, false, layoutChanged);
    setHiddenFlag(stateLabel_, false, layoutChanged);
    setHiddenFlag(readoutLabel_, false, layoutChanged);
    setHiddenFlag(detailLabel_, false, layoutChanged);
    setHiddenFlag(roleButton_, true, layoutChanged);
    setHiddenFlag(faultResetBtn_, true, layoutChanged);
    setHiddenFlag(beamOffBtn_, true, layoutChanged);

    const bool compact = property("compactBanner").toBool();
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

    const bool canReset = (sysState == acq::SystemState::FaultLocked) || !gate.ok();
    ui::setTextIfChanged(faultResetBtn_, QCoreApplication::translate("CtStudio", "Reset Fault"));
    ui::setToolTipIfChanged(
        faultResetBtn_,
        canReset ? QCoreApplication::translate("CtStudio", "Attempt to reset FaultLocked latch after confirming interlock recovery: %1")
                       .arg(QString::fromUtf8(gate.message.c_str()))
                 : QCoreApplication::translate("CtStudio", "System healthy — no fault latch to reset"));
    ui::setEnabledIfChanged(faultResetBtn_, canReset && !faultResetBusy_);

    const QString fullBeamOff = QCoreApplication::translate("CtStudio", "E-Stop (F12)");
    ui::setTextIfChanged(beamOffBtn_, fullBeamOff);
    ui::setEnabledIfChanged(beamOffBtn_, !beamOffBusy_);

    // Priority-ordered width shedding: always preserve E-Stop & Fault Reset within titlebar budget.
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

        shedText(lockBtn_);
        shedText(roleButton_);
        shedWidget(lockBtn_);
        if (currentLayoutWidth() > maxBudget) {
            const QString compactBeamOff = fullBeamOff.section(QStringLiteral(" ("), 0, 0);
            if (!compactBeamOff.isEmpty() && beamOffBtn_->text() != compactBeamOff) {
                beamOffBtn_->setText(compactBeamOff);
                layoutChanged = true;
            }
        }
        shedWidget(roleButton_);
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
