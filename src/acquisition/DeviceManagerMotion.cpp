#include "DeviceManagerInternal.h"

namespace ct::acq {

bool DeviceManager::canManualMotionOperate() const {
    if (impl_->shutdownGateActive.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->state == SystemState::FaultLocked ||
        impl_->state == SystemState::Switching ||
        impl_->state == SystemState::Stopping ||
        impl_->state == SystemState::Unconfigured) {
        return false;
    }
    if (impl_->currentLease.has_value() && impl_->currentLease->allowMotion) {
        return false;
    }
    return true;
}

CommandResult DeviceManager::moveAxisAbsolute(AxisId axis, double targetPos,
                                              double speed) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(axis), "moveAxisAbsolute", cmdId);
    if (!authRes.ok()) return authRes;
    if (!canManualMotionOperate()) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, toString(axis),
                            "moveAxisAbsolute", "当前自动扫描占用运动轴或系统锁定，禁止手动移动机构"),
            cmdId);
    }
    if (!impl_->suite.motion) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "MOTION", "move", "运动控制未连接"),
            cmdId);
    }
    CommandRequest req{cmdId, toString(axis), "manual", {}};
    const auto state=impl_->suite.motion->snapshot();const auto *a=state.axis(axis);
    if(!a) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument,"MOTION","move","未知轴"),cmdId);
    const auto budget=manualBudget(req,targetPos-a->position,speed);if(!budget.ok()) return budget;
    const auto res = impl_->suite.motion->moveAbsolute(axis, targetPos, speed, req);
    impl_->alarms.recordAudit(
        currentRole(), "Motion", toString(axis), {}, cmdId, "moveAbsolute",
        "pos=" + std::to_string(targetPos), res.ok());
    return res;
}

CommandResult DeviceManager::jogAxisStart(AxisId axis, int dir, double speed,std::function<bool()> isCanceled) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(axis), "jogAxisStart", cmdId);
    if (!authRes.ok()) return authRes;
    if (!canManualMotionOperate() || !impl_->suite.motion) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, toString(axis), "jogStart",
                            "当前状态禁止手动点动"),
            cmdId);
    }
    CommandRequest req{cmdId, toString(axis), "manual", {}};
    req.isCanceled=std::move(isCanceled);
    return impl_->suite.motion->jogStart(axis, dir, speed, req);
}

CommandResult DeviceManager::jogAxisStop(AxisId axis) {
    if (!impl_->suite.motion) return CommandResult::success();
    return impl_->suite.motion->jogStop(axis);
}

void DeviceManager::renewJogIntent(AxisId axis) {
    if(impl_->suite.motion && currentRole()!=UserRole::Operator && !isSessionLocked() && canManualMotionOperate())
        impl_->suite.motion->renewJogIntent(axis);
}

CommandResult DeviceManager::initializeCtPosition() {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess("MOTION", "initializeCtPosition", cmdId);
    if (!authRes.ok()) return authRes;
    if (!canManualMotionOperate() || !impl_->suite.motion) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, "MOTION", "initializeCtPosition",
                            "当前状态禁止执行 CT 轴初始化定位"),
            cmdId);
    }
    auto *motion = impl_->suite.motion;
    const auto before = motion->snapshot();
    if (before.szDzCoupled || before.szDzCouplingOwned) {
        if (!before.szDzCouplingOwned)
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Busy,"MOTION",
                "initializeCtPosition","外部同步未解除，禁止初始化"),cmdId);
        const auto released = setManualSzDzCoupling(false);
        if (!released.ok()) return released;
        const auto after = motion->snapshot();
        if (after.quality != DataQuality::Fresh || after.szDzCoupled || after.szDzCouplingOwned ||
            !canManualMotionOperate())
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::NotReady,"MOTION",
                "initializeCtPosition","未确认 SZ/DZ 脱开，已取消初始化"),cmdId);
    }
    // [FX300PositionInit]: Simultaneous 4-axis move at uniform 10 mm/s (clamped by axis config max)
    const std::vector<std::pair<AxisId, double>> targets = {
        {AxisId::DZ, -863.31},
        {AxisId::SZ, -862.01},
        {AxisId::TX, -201.53},
        {AxisId::DX, -341.04}
    };
    const auto state = impl_->suite.motion->snapshot();
    double effSpeed = 10.0;
    double maxDist = 0.0;
    for (const auto &[ax, pos] : targets) {
        const auto cfg = impl_->suite.motion->axisConfig(ax);
        if (cfg.maxVelocity >= 0.01) {
            effSpeed = std::min(effSpeed, cfg.maxVelocity);
        }
        if (const auto *a = state.axis(ax)) {
            maxDist = std::max(maxDist, std::abs(pos - a->position));
        }
    }
    CommandRequest req{cmdId, "MOTION", "ct_init", {}};
    const auto budget = manualBudget(req, std::max(maxDist, 10.0), effSpeed);
    if (!budget.ok()) return budget;
    const auto res = impl_->suite.motion->moveAxesSimultaneous(targets, effSpeed, req);
    impl_->alarms.recordAudit(
        currentRole(), "Motion", "MOTION", {}, cmdId, "initializeCtPosition",
        res.ok() ? "FX300PositionInit (DZ=-863.31, SZ=-862.01, TX=-201.53, DX=-341.04 @ 10 mm/s)"
                 : res.error.message,
        res.ok());
    return res;
}

CommandResult DeviceManager::connectMotionOnly() {
    if(!impl_->suite.motion) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::NotReady,"MOTION","connectMotionOnly","运动后端未配置"));
    const auto id=nextCommandId();
    auto r=impl_->suite.motion->connect();
    impl_->alarms.recordAudit(currentRole(),"Connect","MOTION",{},id,"connectMotionOnly",r.ok()?"Read-only initial connection":r.error.message,r.ok());
    if(r.ok()) {
        {
            std::lock_guard<std::mutex> l(impl_->mutex);
            impl_->markMotionConnectedLocked();
            if(impl_->state==SystemState::Unconfigured) impl_->state=SystemState::Idle;
        }
        if (impl_->suite.safety && impl_->suite.safety->snapshot().connection == ConnectionState::Connected) {
            std::lock_guard<std::mutex> lk(impl_->watchdogMutex);
            impl_->watchdogArmed = true;
        }
    }
    return r;
}

CommandResult DeviceManager::moveAxisRelative(AxisId axis,double delta,double speed) {
    const auto id=nextCommandId();auto auth=impl_->requireEngineerAccess(toString(axis),"moveAxisRelative",id);
    if(!auth.ok()) return auth;
    if(!canManualMotionOperate() || !impl_->suite.motion) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Busy,"MOTION","moveAxisRelative","当前状态禁止手动移动"),id);
    CommandRequest req{id,toString(axis),"manual",{}};
    const auto budget=manualBudget(req,delta,speed);if(!budget.ok()) return budget;
    auto r=impl_->suite.motion->moveRelative(axis,delta,speed,req);
    impl_->alarms.recordAudit(currentRole(),"Motion",toString(axis),{},id,"moveRelative","delta="+std::to_string(delta),r.ok());return r;
}

CommandResult DeviceManager::disconnectMotionOnly() {
    const auto id=nextCommandId();const auto state=systemState();
    if(state!=SystemState::Idle && state!=SystemState::Unconfigured && state!=SystemState::FaultLocked)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Busy,"MOTION","disconnectMotionOnly","运行期间不能断开运动连接"),id);
    if(!impl_->suite.motion) return CommandResult::success(id);
    const auto before = impl_->suite.motion->snapshot();
    const bool confirmedStationary =
        before.connection == ConnectionState::Connected &&
        before.quality == DataQuality::Fresh &&
        before.allAxesStopped();
    auto r=impl_->suite.motion->disconnect();
    if (r.ok() && (confirmedStationary || before.connection == ConnectionState::Disconnected)) {
        std::lock_guard<std::mutex> lk(impl_->mutex);
        if (confirmedStationary || !impl_->motionEverConnected || impl_->motionCleanDisconnect) {
            impl_->markMotionCleanlyDisconnectedLocked();
        }
    }
    impl_->alarms.recordAudit(currentRole(),"Disconnect","MOTION",{},id,"disconnectMotionOnly",r.ok()?"Disconnected":r.error.message,r.ok());return r;
}

CommandResult DeviceManager::moveTrModulo(double angleDeg,double speed) {
    const auto id=nextCommandId();auto auth=impl_->requireEngineerAccess("TR","moveTrModulo",id);
    if(!auth.ok()) return auth;
    if(!canManualMotionOperate() || !impl_->suite.motion) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Busy,"TR","moveTrModulo","当前状态禁止手动旋转"),id);
    CommandRequest req{id,"TR","manual",{}};
    // A shortest-path turn can span 180 degrees; the generic 10-second
    // command default is too short at the separately limited angular speed.
    const auto budget=manualBudget(req,180,speed);if(!budget.ok()) return budget;
    auto r=impl_->suite.motion->moveTrModulo(angleDeg,speed,req);
    impl_->alarms.recordAudit(currentRole(),"Motion","TR",{},id,"moveTrModulo","angleDeg="+std::to_string(angleDeg),r.ok());return r;
}

CommandResult DeviceManager::resetMotionFaults() {
    const auto id=nextCommandId();auto auth=impl_->requireEngineerAccess("MOTION","resetMotionFaults",id);
    if(!auth.ok()) return auth;
    if(!impl_->suite.motion || !canManualMotionOperate()) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Busy,"MOTION","resetMotionFaults","当前自动扫描占用运动轴或系统锁定，禁止公共复位"),id);
    CommandRequest req{id,"MOTION","manual",{}};auto r=impl_->suite.motion->resetFault(req);
    impl_->alarms.recordAudit(currentRole(),"Motion","MOTION",{},id,"resetMotionFaults",r.ok()?"PLC global reset":r.error.message,r.ok());return r;
}

CommandResult DeviceManager::setManualSzDzCoupling(bool enabled, std::uint64_t confirmExistingEpoch) {
    const auto id=nextCommandId();auto auth=impl_->requireEngineerAccess("MOTION","setManualSzDzCoupling",id);
    if(!auth.ok()) return auth;
    if(!impl_->suite.motion || !canManualMotionOperate()) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Busy,"MOTION","setManualSzDzCoupling","当前自动扫描占用运动轴或系统锁定，禁止同步切换"),id);
    CommandRequest req{id,"MOTION","manual",{}};
    const auto r=impl_->suite.motion->setManualSzDzCoupling(enabled,req,confirmExistingEpoch);
    const auto feedback=impl_->suite.motion->snapshot();
    std::string detail=confirmExistingEpoch?"confirm existing":(enabled?"enable":"disable");
    detail+=" epoch="+std::to_string(feedback.connectionEpoch)+" coupled="+std::to_string(feedback.szDzCoupled)
        +" owned="+std::to_string(feedback.szDzCouplingOwned)+" "+r.error.message;
    impl_->alarms.recordAudit(currentRole(),"Motion","MOTION",{},id,"setManualSzDzCoupling",detail,r.ok());
    return r;
}

CommandResult DeviceManager::homeAxis(AxisId axis) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(axis), "homeAxis", cmdId);
    if (!authRes.ok()) return authRes;
    if (systemState() != SystemState::Idle || !impl_->suite.motion) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, toString(axis), "homeAxis",
                            "当前状态禁止回零操作"),
            cmdId);
    }
    CommandRequest req{cmdId, toString(axis), "manual", {}};
    const auto res = impl_->suite.motion->homeAxis(axis, req);
    impl_->alarms.recordAudit(currentRole(), "Motion", toString(axis), {}, cmdId,
                              "homeAxis", res.ok() ? "OK" : res.error.message,
                              res.ok());
    return res;
}

CommandResult DeviceManager::stopAllMotion() {
    const auto cmdId = nextCommandId();
    if (!impl_->suite.motion) return CommandResult::success(cmdId);
    const auto before = impl_->suite.motion->snapshot();
    if (impl_->isMotionCleanlyOffline(before)) {
        return CommandResult::success(cmdId);
    }
    if (before.connection == ConnectionState::Disconnected) {
        const auto err = ErrorInfo::make(
            ErrorCategory::Transport, "MOTION", "stopAllMotion",
            "PLC 在运行期间失联，缺少新鲜静止反馈，无法确认运动轴已停止（P0-3/R03）", 904, true);
        impl_->enterFaultLocked(err);
        return CommandResult::failed(err, cmdId);
    }
    const auto r = impl_->suite.motion->stopAll(false);
    const auto after = impl_->suite.motion->snapshot();
    if (r.ok() && after.connection == ConnectionState::Connected &&
        after.quality == DataQuality::Fresh && after.allAxesStopped()) {
        return CommandResult::success(cmdId);
    }
    const ErrorInfo failErr = !r.ok()
        ? r.error
        : ErrorInfo::make(
              after.connection != ConnectionState::Connected ? ErrorCategory::Transport : ErrorCategory::Unknown,
              "MOTION", "stopAllMotion",
              after.connection != ConnectionState::Connected
                  ? "发出停轴后 PLC 失联，无法确认运动轴已静止（P0-3/R03）"
                  : "未能确认运动轴新鲜静止反馈（P0-3/R03）",
              904, true);
    impl_->enterFaultLocked(failErr);
    return CommandResult::failed(failErr, cmdId);
}

} // namespace ct::acq
