#include "MotionAndAuxAdapters.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <thread>

namespace ct::acq {
namespace {

std::size_t axisIndex(AxisId id) noexcept {
    switch (id) {
    case AxisId::TR: return 0;
    case AxisId::TX: return 1;
    case AxisId::TY: return 2;
    case AxisId::DX: return 3;
    case AxisId::DY: return 4;
    case AxisId::DZ: return 5;
    case AxisId::SZ: return 6;
    }
    return 0;
}

double normalizeAngle360(double deg) noexcept {
    double rem = std::fmod(deg, 360.0);
    if (rem < 0.0) rem += 360.0;
    return rem;
}

} // namespace

// ===========================================================================
// MotionControllerAdapter
// ===========================================================================

struct MotionControllerAdapter::Impl {
    MotionAdapterOptions opts;
    mutable std::mutex mutex;
    MotionSnapshot snap;
    std::array<AxisConfig, 7> configs{};
    std::optional<SzDzLinkageTrajectory> preparedSzDz;
    std::optional<TrContinuousTriggerPlan> preparedTr;
    double injectedSyncErrorMm = 0.0;
    bool unconfirmedStop = false;
    bool cancelRequested = false;
    std::function<void()> stopAllHookForTest;
    std::optional<AxisId> simulatedJog;
    double simulatedJogVelocity=0;
    SteadyClock::time_point jogUpdatedAt{};
    std::function<void(const MotionSnapshot &)> plcSafetyCallback;
    double linkedOffset = 0;
    bool linkedTargetAllowed(AxisId axis, double target, double speed) const {
        if (!snap.szDzCoupled) return true;
        if (axis != AxisId::SZ) return false;
        const auto i = axisIndex(AxisId::DZ);
        const auto &dz = snap.axes[i];
        return dz.enabled && dz.homed && !dz.faulted && speed <= configs[i].maxVelocity &&
               target + linkedOffset >= configs[i].minSoftLimit &&
               target + linkedOffset <= configs[i].maxSoftLimit;
    }
    void followSzLocked() {
        if (!snap.szDzCoupled) return;
        const auto &sz = snap.axes[axisIndex(AxisId::SZ)];
        auto &dz = snap.axes[axisIndex(AxisId::DZ)];
        dz.position = sz.position + linkedOffset;
        dz.targetPosition = sz.targetPosition + linkedOffset;
        dz.velocity = sz.velocity;
        dz.moving = sz.moving;
        dz.inPosition = sz.inPosition;
    }

    void tickJogLocked() {
        if(!simulatedJog) return;
        auto &axis=snap.axes[axisIndex(*simulatedJog)];const auto &cfg=configs[axisIndex(*simulatedJog)];const auto now=SteadyClock::now();
        const double candidate=axis.position+simulatedJogVelocity*std::chrono::duration<double>(now-jogUpdatedAt).count();jogUpdatedAt=now;
        if(snap.connection!=ConnectionState::Connected || axis.faulted ||
           (!cfg.unlimitedRotarySlipRing && (candidate<cfg.minSoftLimit || candidate>cfg.maxSoftLimit)) ||
           !linkedTargetAllowed(*simulatedJog,candidate,std::abs(simulatedJogVelocity)) ||
           !checkSharedEnvelopeLocked(*simulatedJog,candidate).ok()) {
            axis.moving=false;axis.velocity=0;simulatedJog.reset();followSzLocked();return;
        }
        axis.position=candidate;axis.targetPosition=candidate;axis.velocity=simulatedJogVelocity;axis.moving=true;
        followSzLocked();
        if(axis.id==AxisId::TR) axis.displayAngleDeg=normalizeAngle360(candidate);snap.updatedAt=now;
    }

    explicit Impl(MotionAdapterOptions options) : opts(std::move(options)) {
        snap.identity.logicalId = "MOTION";
        snap.identity.vendor = "IndustrialMotion";
        snap.identity.model = "MC-7Axis-PSO";
        snap.identity.serialNumber =
            opts.useRealHardware ? "H06-Unconfirmed" : "SIM-MC7-001";
        snap.identity.sdkOrFirmwareVersion =
            opts.useRealHardware ? "Unconfirmed" : "SIM-PSO-1.0";
        snap.identity.simulated = !opts.useRealHardware;
        snap.identity.hardwareConfirmed = !opts.useRealHardware;
        snap.supportsManualSzDzCoupling = !opts.useRealHardware;
        snap.supportsSynchronizedSzDz = !opts.useRealHardware;
        snap.supportsHardwareEncoderTrigger = !opts.useRealHardware;

        const bool cfgValid = !opts.useRealHardware;
        auto initAxis = [&](AxisId id, const char *unit, int ch, double minL,
                            double maxL, double maxV, double initPos,
                            bool slipRing = false) {
            const auto idx = axisIndex(id);
            configs[idx] = {id, unit, cfgValid, ch, 1, 1000.0, minL, maxL,
                            maxV, maxV * 4.0, 0.01, 10, slipRing};
            snap.axes[idx].id = id;
            snap.axes[idx].configured = cfgValid;
            snap.axes[idx].position = initPos;
            snap.axes[idx].targetPosition = initPos;
            snap.axes[idx].displayAngleDeg =
                (id == AxisId::TR) ? normalizeAngle360(initPos) : 0.0;
            snap.axes[idx].inPosition = cfgValid;
        };

        // Section 3.1 / H07 / A6: Align simulated soft-limit envelopes with real CT initialization
        // coordinates (TX=-201.53, DX=-341.04, DZ=-863.31, SZ=-862.01) while keeping collision checks strict!
        initAxis(AxisId::TR, "deg", 0, -7200.0, 7200.0, 90.0, 0.0, false);
        initAxis(AxisId::TX, "mm", 1, -300.0, 300.0, 50.0, 0.0);
        initAxis(AxisId::TY, "mm", 2, 50.0, 750.0, 50.0, 220.0);
        initAxis(AxisId::DX, "mm", 3, -400.0, 400.0, 60.0, 0.0);
        // Mechanical travel down to 100 mm; shared-carriage collision envelope enforces >= 300 mm for S600+S300!
        initAxis(AxisId::DY, "mm", 4, 100.0, 1400.0, 60.0, 800.0);
        initAxis(AxisId::DZ, "mm", 5, -1000.0, 600.0, 80.0, 50.0);
        initAxis(AxisId::SZ, "mm", 6, -1000.0, 600.0, 80.0, 50.0);
    }

    ErrorInfo checkSharedEnvelopeLocked(AxisId targetAxis, double candidatePos) const {
        double dy = snap.axes[axisIndex(AxisId::DY)].position;
        double dz = snap.axes[axisIndex(AxisId::DZ)].position;
        double sz = snap.axes[axisIndex(AxisId::SZ)].position;
        if (targetAxis == AxisId::DY) dy = candidatePos;
        if (targetAxis == AxisId::DZ) dz = candidatePos;
        if (targetAxis == AxisId::SZ) {
            sz = candidatePos;
            if (snap.szDzCoupled) dz = sz + linkedOffset;
        }

        // Section 3.1: Both sources share SZ and both detectors share DX/DY/DZ!
        // Collision check must consider BOTH S600 & S300 and BOTH detectors!
        const double requiredMinDy =
            std::max(opts.envelope.minSafeDetectorY_S600,
                     opts.envelope.minSafeDetectorY_S300);
        if (dy < requiredMinDy - 1e-6) {
            return ErrorInfo::make(
                ErrorCategory::Interlock, "MOTION", "CollisionEnvelope",
                "DY 目标位置侵入双源/双探共用机构安全防碰撞包络（已同时考虑非活动设备外形）");
        }
        if (std::abs(sz - dz) > opts.envelope.maxSzDzDifferentialMm + 1e-6) {
            return ErrorInfo::make(
                ErrorCategory::Interlock, "MOTION", "CollisionEnvelope",
                "SZ 与 DZ 高度差超出双源/双探共用升降机构防干涉限值");
        }
        return ErrorInfo::none();
    }
};

MotionControllerAdapter::MotionControllerAdapter(MotionAdapterOptions options)
    : impl_(std::make_unique<Impl>(options)) {
    if (options.useRealHardware && options.opcUa)
        opcUa_ = std::make_unique<OpcUaMotionController>(*options.opcUa);
}

MotionControllerAdapter::~MotionControllerAdapter() = default;

MotionSnapshot MotionControllerAdapter::snapshot() const {
    if (opcUa_) return opcUa_->snapshot();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->tickJogLocked();
    MotionSnapshot copy = impl_->snap;
    copy.szDzCouplingAvailable = copy.supportsManualSzDzCoupling &&
        copy.connection == ConnectionState::Connected && !copy.trajectoryActive;
    copy.controlEnabled = !impl_->opts.useRealHardware;
    if (!impl_->opts.useRealHardware && copy.connection == ConnectionState::Connected &&
        copy.quality == DataQuality::Fresh) {
        copy.updatedAt = SteadyClock::now();
        for (auto &a : copy.axes) {
            a.quality = copy.quality; a.updatedAt = copy.updatedAt;
            a.ready = a.configured && a.enabled && !a.faulted && !a.moving;
            a.supportsHome = true; a.supportsNcReset = true;
            a.stopConfirmed = !a.moving && !impl_->unconfirmedStop;
        }
    }
    return copy;
}

AxisConfig MotionControllerAdapter::axisConfig(AxisId id) const {
    if (opcUa_) return opcUa_->axisConfig(id);
    if (isAuxiliaryAxis(id)) { AxisConfig c; c.id=id; return c; }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->configs[axisIndex(id)];
}

CommandResult MotionControllerAdapter::setAxisConfig(const AxisConfig &cfg) {
    if (opcUa_ || isAuxiliaryAxis(cfg.id)) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION", "setAxisConfig", "Real axis parameters are managed by the deployment profile and PLC"));
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto idx = axisIndex(cfg.id);
    impl_->configs[idx] = cfg;
    impl_->snap.axes[idx].configured = cfg.configured;
    if (!cfg.configured) {
        impl_->snap.axes[idx].enabled = false;
        impl_->snap.axes[idx].homed = false;
    }
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success();
}

CommandResult MotionControllerAdapter::connect() {
    if (opcUa_) return opcUa_->connect();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->opts.useRealHardware) {
        impl_->snap.connection = ConnectionState::Disconnected;
        impl_->snap.quality = DataQuality::Unknown;
        impl_->snap.lastError = ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, "MOTION", "connect",
            "H06/H07 运动控制器协议与七轴物理映射尚未确认，禁止使能真实运动",
            0, true);
        return CommandResult::rejected(impl_->snap.lastError);
    }
    impl_->snap.connection = ConnectionState::Connected;
    impl_->snap.quality = DataQuality::Fresh;
    for (std::size_t i = 0; i < impl_->snap.axes.size(); ++i) {
        if (impl_->configs[i].configured) {
            impl_->snap.axes[i].enabled = true;
            impl_->snap.axes[i].homed = true;
            impl_->snap.axes[i].inPosition = true;
        }
    }
    impl_->snap.updatedAt = SteadyClock::now();
    impl_->snap.lastError = ErrorInfo::none();
    return CommandResult::success();
}

CommandResult MotionControllerAdapter::disconnect() {
    if (opcUa_) return opcUa_->disconnect();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->simulatedJog.reset();
    impl_->snap.szDzCoupled = impl_->snap.szDzCouplingOwned = false;
    for (auto &axis : impl_->snap.axes) { axis.moving = false; axis.velocity = 0; }
    impl_->snap.connection = ConnectionState::Disconnected;
    impl_->snap.quality = DataQuality::Unknown;
    impl_->snap.trajectoryActive = false;
    impl_->snap.encoderTriggerArmed = false;
    return CommandResult::success();
}

CommandResult MotionControllerAdapter::setAxisEnabled(AxisId axis, bool enabled,
                                                      const CommandRequest &req) {
    if (opcUa_ || isAuxiliaryAxis(axis)) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported, toString(axis), "setAxisEnabled", "Axis power is managed by the PLC"), req.commandId);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->opts.useRealHardware && impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, toString(axis),
                            "setAxisEnabled", "H06/H07 实机运动控制器未确认且未连接"),
            req.commandId);
    }
    const auto idx = axisIndex(axis);
    if (!impl_->configs[idx].configured) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, toString(axis),
                            "setAxisEnabled", "轴映射尚未完成配置，禁止使能真实运动（T10）"),
            req.commandId);
    }
    impl_->snap.axes[idx].enabled = enabled;
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult MotionControllerAdapter::homeAxis(AxisId axis,
                                                const CommandRequest &req) {
    if (opcUa_ || isAuxiliaryAxis(axis)) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported, toString(axis), "homeAxis", "No confirmed PLC homing command"), req.commandId);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->snap.szDzCoupled)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Busy,"MOTION","homeAxis","回零前请解除同步"),req.commandId);
    if (impl_->opts.useRealHardware && impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, toString(axis),
                            "homeAxis", "H06/H07 实机运动控制器未确认且未连接"),
            req.commandId);
    }
    const auto idx = axisIndex(axis);
    if (!impl_->configs[idx].configured || !impl_->snap.axes[idx].enabled) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, toString(axis), "homeAxis",
                            "轴未配置或未使能"),
            req.commandId);
    }
    if (impl_->snap.axes[idx].faulted) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::HardwareFault, toString(axis),
                            "homeAxis", "轴存在未复位故障"),
            req.commandId);
    }
    impl_->snap.axes[idx].homed = true;
    if (axis == AxisId::TR) {
        impl_->snap.axes[idx].position = 0.0;
        impl_->snap.axes[idx].targetPosition = 0.0;
        impl_->snap.axes[idx].displayAngleDeg = 0.0;
    }
    impl_->snap.axes[idx].inPosition = true;
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult MotionControllerAdapter::moveTrModulo(double angleDeg,double speed,const CommandRequest &req) {
    if(opcUa_) return opcUa_->moveTrModulo(angleDeg,speed,req);
    if(!std::isfinite(angleDeg) || angleDeg<0 || angleDeg>360)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument,
            "TR","moveTrModulo","TR 单圈目标角度必须在 0–360° 之间"),req.commandId);
    const auto current=snapshot().axis(AxisId::TR)->displayAngleDeg;
    return moveRelative(AxisId::TR,std::remainder(std::fmod(angleDeg,360.0)-current,360.0),speed,req);
}

CommandResult MotionControllerAdapter::moveAxesSimultaneous(
    const std::vector<std::pair<AxisId, double>> &targets, double speed,
    const CommandRequest &req) {
    if (opcUa_) return opcUa_->moveSimultaneous(targets, speed, req);
    if (targets.empty()) return CommandResult::success(req.commandId);
    if (!std::isfinite(speed) || speed < 0.01) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "MOTION", "moveAxesSimultaneous",
                            "多轴并发定位速度无效"),
            req.commandId);
    }
    int stepDelayMs = 4;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->snap.connection != ConnectionState::Connected) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, "MOTION", "moveAxesSimultaneous",
                                "运动控制器未连接"),
                req.commandId);
        }
        double predDy = impl_->snap.axes[axisIndex(AxisId::DY)].position;
        double predSz = impl_->snap.axes[axisIndex(AxisId::SZ)].position;
        double predDz = impl_->snap.axes[axisIndex(AxisId::DZ)].position;
        for (const auto &[id, target] : targets) {
            if (isAuxiliaryAxis(id)) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::CapabilityUnsupported, toString(id),
                                    "moveAxesSimultaneous", "模拟并发定位不支持未配置的辅助轴"),
                    req.commandId);
            }
            if (!std::isfinite(target)) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::InvalidArgument, toString(id), "moveAxesSimultaneous",
                                    "目标位置无效"),
                    req.commandId);
            }
            const auto idx = axisIndex(id);
            const auto &cfg = impl_->configs[idx];
            const auto &st = impl_->snap.axes[idx];
            if (!cfg.configured || !st.enabled) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::NotReady, toString(id), "moveAxesSimultaneous",
                                    "轴未配置或未使能（A6）"),
                    req.commandId);
            }
            if (st.faulted) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::HardwareFault, toString(id), "moveAxesSimultaneous",
                                    "轴存在未复位故障（A6）"),
                    req.commandId);
            }
            if (speed > cfg.maxVelocity + 1e-6) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::InvalidArgument, toString(id), "moveAxesSimultaneous",
                                    "多轴并发定位速度超出轴上限（A6）"),
                    req.commandId);
            }
            if (!cfg.unlimitedRotarySlipRing &&
                (target < cfg.minSoftLimit - 1e-6 || target > cfg.maxSoftLimit + 1e-6)) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::InvalidArgument, toString(id), "moveAxesSimultaneous",
                                    "目标位置超出模拟轴软限位（A6）"),
                    req.commandId);
            }
            if (id == AxisId::DY) predDy = target;
            if (id == AxisId::SZ) predSz = target;
            if (id == AxisId::DZ) predDz = target;
        }
        const double requiredMinDy =
            std::max(impl_->opts.envelope.minSafeDetectorY_S600,
                     impl_->opts.envelope.minSafeDetectorY_S300);
        if (predDy < requiredMinDy - 1e-6) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Interlock, "MOTION", "CollisionEnvelope",
                                "DY 目标位置侵入双源/双探共用机构安全防碰撞包络（A6）"),
                req.commandId);
        }
        if (std::abs(predSz - predDz) > impl_->opts.envelope.maxSzDzDifferentialMm + 1e-6) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Interlock, "MOTION", "CollisionEnvelope",
                                "SZ 与 DZ 高度差超出共用升降机构防干涉限值"),
                req.commandId);
        }
        for (const auto &[id, target] : targets) {
            for (auto &a : impl_->snap.axes) {
                if (a.id == id) {
                    a.targetPosition = target;
                    a.moving = true;
                    a.stopConfirmed = false;
                }
            }
        }
        stepDelayMs = impl_->opts.simulatedStepDelayMs;
    }
    if (stepDelayMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(stepDelayMs));
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto now = SteadyClock::now();
        for (const auto &[id, target] : targets) {
            for (auto &a : impl_->snap.axes) {
                if (a.id == id) {
                    a.position = target;
                    a.targetPosition = target;
                    a.moving = false;
                    a.stopConfirmed = true;
                    a.inPosition = true;
                    a.ready = true;
                    a.updatedAt = now;
                }
            }
        }
        impl_->snap.updatedAt = now;
    }
    return CommandResult::success(req.commandId);
}

CommandResult MotionControllerAdapter::jogStart(AxisId axis, int direction,
                                                double speed,
                                                const CommandRequest &req) {
    if (opcUa_) return opcUa_->jogStart(axis, direction, speed, req);
    if (isAuxiliaryAxis(axis)) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION", "manual", "Auxiliary axis is not configured in the scan simulator"), req.commandId);
    std::lock_guard<std::mutex> lock(impl_->mutex);const auto index=axisIndex(axis);auto &state=impl_->snap.axes[index];
    if(impl_->opts.useRealHardware || impl_->snap.connection!=ConnectionState::Connected || !state.configured || !state.enabled || state.faulted || state.moving)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::NotReady,toString(axis),"jogStart","模拟轴未就绪"),req.commandId);
    if(!std::isfinite(speed) || speed<0.01 || speed>impl_->configs[index].maxVelocity || (direction!=1 && direction!=-1))
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument,toString(axis),"jogStart","速度或方向无效"),req.commandId);
    if(req.isCanceled && req.isCanceled()) return CommandResult::canceled("MOTION","jog",req.commandId);
    if (impl_->simulatedJog || !impl_->linkedTargetAllowed(axis,state.position,speed))
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Busy,"MOTION","jogStart","同步轴不可用或已有点动"),req.commandId);
    impl_->simulatedJog=axis;impl_->simulatedJogVelocity=speed*direction;impl_->jogUpdatedAt=SteadyClock::now();state.moving=true;state.velocity=speed*direction;state.inPosition=false;
    return CommandResult::accepted(req.commandId);
}

CommandResult MotionControllerAdapter::jogStop(AxisId axis) {
    if (opcUa_) return opcUa_->jogStop(axis);
    if (isAuxiliaryAxis(axis)) return CommandResult::success();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->tickJogLocked();
    if (impl_->simulatedJog) axis = *impl_->simulatedJog;
    impl_->simulatedJog.reset();
    if (impl_->opts.useRealHardware && impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::failed(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, toString(axis),
                            "jogStop", "H06/H07 实机运动控制器未确认且未连接", 0, true));
    }
    const auto idx = axisIndex(axis);
    impl_->snap.axes[idx].moving = false;
    impl_->snap.axes[idx].velocity = 0.0;
    impl_->followSzLocked();
    impl_->snap.axes[idx].inPosition = true;
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success();
}

void MotionControllerAdapter::renewJogIntent(AxisId axis) {
    if(opcUa_) opcUa_->renewJogIntent(axis);
}

CommandResult MotionControllerAdapter::moveAbsolute(AxisId axis, double targetPos,
                                                    double speed,
                                                    const CommandRequest &req) {
    if (opcUa_) return opcUa_->move(axis, targetPos, speed, false, req);
    if (isAuxiliaryAxis(axis)) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION", "manual", "Auxiliary axis is not configured in the scan simulator"), req.commandId);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->snap.connection != ConnectionState::Connected) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, "MOTION", "moveAbsolute",
                                "运动控制器未连接"),
                req.commandId);
        }
        const auto idx = axisIndex(axis);
        const auto &cfg = impl_->configs[idx];
        auto &st = impl_->snap.axes[idx];
        if (!cfg.configured || !st.enabled || !st.homed || st.faulted) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, toString(axis),
                                "moveAbsolute", "轴未配置、未使能、未回零或处于故障态"),
                req.commandId);
        }
        const bool checkSoftLimits = !(axis == AxisId::TR && cfg.unlimitedRotarySlipRing);
        if (checkSoftLimits &&
            (targetPos < cfg.minSoftLimit - 1e-6 || targetPos > cfg.maxSoftLimit + 1e-6)) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::InvalidArgument, toString(axis),
                                "moveAbsolute", "目标位置超出轴软限位范围"),
                req.commandId);
        }
        if (speed <= 0.0 || speed > cfg.maxVelocity + 1e-6) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::InvalidArgument, toString(axis),
                                "moveAbsolute", "请求速度无效或超出轴最大允许速度"),
                req.commandId);
        }
        if (st.moving || !impl_->linkedTargetAllowed(axis,targetPos,speed))
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Interlock,"MOTION","moveAbsolute","同步轴状态或目标不允许"),req.commandId);
        const auto envErr = impl_->checkSharedEnvelopeLocked(axis, targetPos);
        if (!envErr.ok()) {
            return CommandResult::rejected(envErr, req.commandId);
        }
        st.targetPosition = targetPos;
        st.moving = true;
        st.inPosition = false;
        st.velocity = speed;
        impl_->followSzLocked();
    }

    if (impl_->opts.simulatedStepDelayMs > 0) {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(impl_->opts.simulatedStepDelayMs));
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto idx = axisIndex(axis);
    auto &st = impl_->snap.axes[idx];
    if (!st.moving || st.targetPosition != targetPos)
        return CommandResult::canceled("MOTION","moveAbsolute",req.commandId);
    if (st.faulted || !impl_->linkedTargetAllowed(axis,targetPos,speed)) {
        st.moving = false;
        st.velocity = 0;
        impl_->followSzLocked();
        st.velocity = 0.0;
        return CommandResult::failed(
            ErrorInfo::make(ErrorCategory::HardwareFault, toString(axis),
                            "moveAbsolute", "运动期间触发轴故障：" + st.faultCode),
            req.commandId);
    }
    // Preserve accumulated position on TR without modulo wrapping (Section 3.1 / T14)!
    st.position = targetPos;
    if (axis == AxisId::TR) {
        st.displayAngleDeg = normalizeAngle360(targetPos);
    }
    st.moving = false;
    st.velocity = 0.0;
    st.inPosition = true;
    impl_->followSzLocked();
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult MotionControllerAdapter::moveRelative(AxisId axis, double delta,
                                                    double speed,
                                                    const CommandRequest &req) {
    if (opcUa_) return opcUa_->move(axis, delta, speed, true, req);
    if (isAuxiliaryAxis(axis)) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION", "manual", "Auxiliary axis is not configured in the scan simulator"), req.commandId);
    double current = 0.0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        current = impl_->snap.axes[axisIndex(axis)].position;
    }
    return moveAbsolute(axis, current + delta, speed, req);
}

CommandResult MotionControllerAdapter::prepareSzDzTrajectory(
    const SzDzLinkageTrajectory &traj, const CommandRequest &req) {
    if (opcUa_) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION", "prepareSzDzTrajectory", "Hardware encoder trigger has not been verified; scan trajectory is unavailable"), req.commandId);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->snap.szDzCoupled || !impl_->snap.supportsSynchronizedSzDz) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION",
                            "prepareSzDzTrajectory", "控制器不支持 SZ/DZ 联动轨迹"),
            req.commandId);
    }
    const auto &szSt = impl_->snap.axes[axisIndex(AxisId::SZ)];
    const auto &dzSt = impl_->snap.axes[axisIndex(AxisId::DZ)];
    const auto &szCfg = impl_->configs[axisIndex(AxisId::SZ)];
    const auto &dzCfg = impl_->configs[axisIndex(AxisId::DZ)];
    if (!szCfg.configured || !dzCfg.configured || !szSt.homed || !dzSt.homed ||
        !szSt.enabled || !dzSt.enabled || szSt.faulted || dzSt.faulted) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "MOTION",
                            "prepareSzDzTrajectory", "SZ/DZ 未全部使能回零或存在故障"),
            req.commandId);
    }
    const double szMin = std::min(traj.szStartMm, traj.szEndMm);
    const double szMax = std::max(traj.szStartMm, traj.szEndMm);
    const double dzMin = std::min(traj.dzStartMm, traj.dzEndMm);
    const double dzMax = std::max(traj.dzStartMm, traj.dzEndMm);
    const double validMin = std::min(traj.validSzStartMm, traj.validSzEndMm);
    const double validMax = std::max(traj.validSzStartMm, traj.validSzEndMm);
    if (!std::isfinite(traj.szStartMm) || !std::isfinite(traj.szEndMm) ||
        !std::isfinite(traj.dzStartMm) || !std::isfinite(traj.dzEndMm) ||
        !std::isfinite(traj.validSzStartMm) || !std::isfinite(traj.validSzEndMm) ||
        !std::isfinite(traj.triggerPitchMm) || traj.triggerPitchMm <= 0.0 ||
        szMin < szCfg.minSoftLimit - 1e-6 || szMax > szCfg.maxSoftLimit + 1e-6 ||
        dzMin < dzCfg.minSoftLimit - 1e-6 || dzMax > dzCfg.maxSoftLimit + 1e-6 ||
        validMin < szMin - 1e-6 || validMax > szMax + 1e-6) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "MOTION",
                            "prepareSzDzTrajectory", "SZ/DZ 联动轨迹越过软限位或采样步距无效"),
            req.commandId);
    }
    if (std::abs(traj.szStartMm - traj.dzStartMm) >
            impl_->opts.envelope.maxSzDzDifferentialMm ||
        std::abs(traj.szEndMm - traj.dzEndMm) >
            impl_->opts.envelope.maxSzDzDifferentialMm) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Interlock, "MOTION",
                            "prepareSzDzTrajectory", "SZ/DZ 轨迹超出共同机构防碰撞差值约束"),
            req.commandId);
    }
    impl_->preparedSzDz = traj;
    return CommandResult::success(req.commandId);
}

CommandResult MotionControllerAdapter::startSzDzTrajectory(
    HardwareTriggerCallback onLineTrigger, const CommandRequest &req) {
    if (opcUa_) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION", "startSzDzTrajectory", "Hardware encoder trigger has not been verified; scan trajectory is unavailable"), req.commandId);
    SzDzLinkageTrajectory traj;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->preparedSzDz.has_value()) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, "MOTION",
                                "startSzDzTrajectory", "尚未准备 SZ/DZ 联动轨迹"),
                req.commandId);
        }
        traj = *impl_->preparedSzDz;
        impl_->cancelRequested = false;
        impl_->snap.trajectoryActive = true;
        impl_->snap.encoderTriggerArmed = true;
        impl_->snap.emittedTriggerCount = 0;
        impl_->snap.axes[axisIndex(AxisId::SZ)].position = traj.szStartMm;
        impl_->snap.axes[axisIndex(AxisId::DZ)].position = traj.dzStartMm;
    }

    const double totalSz = traj.szEndMm - traj.szStartMm;
    const double totalDz = traj.dzEndMm - traj.dzStartMm;
    const double validSpan = std::abs(traj.validSzEndMm - traj.validSzStartMm);
    const int validSteps = std::max(1, static_cast<int>(std::floor(validSpan / traj.triggerPitchMm)));
    const int dir = (traj.validSzEndMm >= traj.validSzStartMm) ? 1 : -1;

    std::uint64_t trigSeq = 0;
    for (int i = 0; i < validSteps; ++i) {
        const double sz = traj.validSzStartMm + dir * i * traj.triggerPitchMm;
        const double ratio = std::abs(totalSz) > 1e-9
                                 ? (sz - traj.szStartMm) / totalSz
                                 : 0.0;
        double dz = traj.dzStartMm + ratio * totalDz;
        double trAngle = 0.0;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->cancelRequested) {
                impl_->snap.trajectoryActive = false;
                impl_->snap.encoderTriggerArmed = false;
                return CommandResult::canceled("MOTION", "startSzDzTrajectory",
                                               req.commandId);
            }
            auto &szAxis = impl_->snap.axes[axisIndex(AxisId::SZ)];
            auto &dzAxis = impl_->snap.axes[axisIndex(AxisId::DZ)];
            if (szAxis.faulted || dzAxis.faulted) {
                impl_->snap.trajectoryActive = false;
                impl_->snap.encoderTriggerArmed = false;
                impl_->snap.lastError = ErrorInfo::make(
                    ErrorCategory::HardwareFault, "MOTION", "SzDzSync",
                    "SZ/DZ 联动期间检测到单轴故障，立即停触发并收束", 501, true);
                return CommandResult::failed(impl_->snap.lastError, req.commandId);
            }
            dz += impl_->injectedSyncErrorMm;
            const double syncErr = std::abs(impl_->injectedSyncErrorMm);
            dzAxis.followingError = syncErr;
            if (syncErr > traj.maxSyncErrorMm + 1e-9) {
                impl_->snap.trajectoryActive = false;
                impl_->snap.encoderTriggerArmed = false;
                impl_->snap.lastError = ErrorInfo::make(
                    ErrorCategory::HardwareFault, "MOTION", "SzDzSync",
                    "SZ/DZ 联动同步误差超限，已停止硬件触发（T11）", 502, true);
                return CommandResult::failed(impl_->snap.lastError, req.commandId);
            }
            szAxis.position = sz;
            dzAxis.position = dz;
            trAngle = impl_->snap.axes[axisIndex(AxisId::TR)].position;
            ++impl_->snap.emittedTriggerCount;
            trigSeq = impl_->snap.emittedTriggerCount;
            impl_->snap.updatedAt = SteadyClock::now();
        }
        if (onLineTrigger) {
            onLineTrigger(trigSeq, trAngle, sz, dz);
        }
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->snap.axes[axisIndex(AxisId::SZ)].position = traj.szEndMm;
    impl_->snap.axes[axisIndex(AxisId::DZ)].position = traj.dzEndMm;
    impl_->snap.trajectoryActive = false;
    impl_->snap.encoderTriggerArmed = false;
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult MotionControllerAdapter::prepareTrContinuousScan(
    const TrContinuousTriggerPlan &plan, const CommandRequest &req) {
    if (opcUa_) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION", "prepareTrContinuousScan", "Hardware encoder trigger has not been verified; scan trajectory is unavailable"), req.commandId);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->snap.supportsHardwareEncoderTrigger) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION",
                            "prepareTrContinuousScan",
                            "控制器不支持硬件编码器比较触发，禁止以软件定时器冒充连续 CT"),
            req.commandId);
    }
    const auto &tr = impl_->snap.axes[axisIndex(AxisId::TR)];
    const auto &cfg = impl_->configs[axisIndex(AxisId::TR)];
    if (!cfg.configured || !tr.enabled || !tr.homed || tr.faulted) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "TR",
                            "prepareTrContinuousScan", "TR 转台未就绪"),
            req.commandId);
    }
    const double trMin = std::min(plan.startAngleDeg, plan.stopAngleDeg);
    const double trMax = std::max(plan.startAngleDeg, plan.stopAngleDeg);
    if (!std::isfinite(plan.startAngleDeg) || !std::isfinite(plan.stopAngleDeg) ||
        (!cfg.unlimitedRotarySlipRing &&
         (trMax > cfg.maxSoftLimit + 1e-6 || trMin < cfg.minSoftLimit - 1e-6))) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "TR",
                            "prepareTrContinuousScan", "连续旋转行程超出非滑环转台限位（H07）"),
            req.commandId);
    }
    if (plan.projectionCount == 0 || plan.angularVelocityDegPerSec <= 0.0 ||
        plan.angularVelocityDegPerSec > cfg.maxVelocity) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "TR",
                            "prepareTrContinuousScan", "连续扫描投影数或角速度超出限值"),
            req.commandId);
    }
    impl_->preparedTr = plan;
    return CommandResult::success(req.commandId);
}

CommandResult MotionControllerAdapter::startTrContinuousScan(
    HardwareTriggerCallback onAngleTrigger, const CommandRequest &req) {
    if (opcUa_) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION", "startTrContinuousScan", "Hardware encoder trigger has not been verified; scan trajectory is unavailable"), req.commandId);
    TrContinuousTriggerPlan plan;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->preparedTr.has_value()) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, "TR",
                                "startTrContinuousScan", "未装载 TR 连续触发计划"),
                req.commandId);
        }
        plan = *impl_->preparedTr;
        impl_->cancelRequested = false;
        impl_->snap.trajectoryActive = true;
        impl_->snap.encoderTriggerArmed = true;
        impl_->snap.emittedTriggerCount = 0;
        impl_->snap.axes[axisIndex(AxisId::TR)].position = plan.startAngleDeg;
        impl_->snap.axes[axisIndex(AxisId::TR)].displayAngleDeg =
            normalizeAngle360(plan.startAngleDeg);
    }

    const double span = plan.validEndAngleDeg - plan.validStartAngleDeg;
    const double step = span / static_cast<double>(plan.projectionCount);

    for (std::uint32_t i = 0; i < plan.projectionCount; ++i) {
        const double angle = plan.validStartAngleDeg + i * step;
        double sz = 0.0;
        double dz = 0.0;
        std::uint64_t trigId = 0;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->cancelRequested) {
                impl_->snap.trajectoryActive = false;
                impl_->snap.encoderTriggerArmed = false;
                return CommandResult::canceled("TR", "startTrContinuousScan",
                                               req.commandId);
            }
            auto &tr = impl_->snap.axes[axisIndex(AxisId::TR)];
            if (tr.faulted) {
                impl_->snap.trajectoryActive = false;
                impl_->snap.encoderTriggerArmed = false;
                return CommandResult::failed(
                    ErrorInfo::make(ErrorCategory::HardwareFault, "TR",
                                    "startTrContinuousScan", "连续旋转期间 TR 轴故障"),
                    req.commandId);
            }
            tr.position = angle;
            tr.displayAngleDeg = normalizeAngle360(angle);
            sz = impl_->snap.axes[axisIndex(AxisId::SZ)].position;
            dz = impl_->snap.axes[axisIndex(AxisId::DZ)].position;
            ++impl_->snap.emittedTriggerCount;
            trigId = impl_->snap.emittedTriggerCount;
            impl_->snap.updatedAt = SteadyClock::now();
        }
        if (onAngleTrigger) {
            onAngleTrigger(trigId, angle, sz, dz);
        }
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto &tr = impl_->snap.axes[axisIndex(AxisId::TR)];
    tr.position = plan.stopAngleDeg;
    tr.displayAngleDeg = normalizeAngle360(plan.stopAngleDeg);
    tr.inPosition = true;
    impl_->snap.trajectoryActive = false;
    impl_->snap.encoderTriggerArmed = false;
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult MotionControllerAdapter::stopAll(bool) {
    std::function<void()> hook;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        hook = impl_->stopAllHookForTest;
    }
    if (opcUa_) {
        const auto res = opcUa_->stopAll();
        if (hook) hook();
        return res;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->tickJogLocked();impl_->simulatedJog.reset();
        if (impl_->opts.useRealHardware && impl_->snap.connection != ConnectionState::Connected) {
            impl_->snap.quality = DataQuality::Unknown;
            impl_->snap.lastError = ErrorInfo::make(
                ErrorCategory::CapabilityUnsupported, "MOTION", "stopAll",
                "H06/H07 实机运动控制器未确认且未连接，无法确认轴停止", 0, true);
            return CommandResult::failed(impl_->snap.lastError);
        }
        impl_->cancelRequested = true;
        impl_->snap.encoderTriggerArmed = false;
        if (impl_->unconfirmedStop) {
            impl_->snap.quality = DataQuality::Unknown;
            impl_->snap.lastError = ErrorInfo::make(
                ErrorCategory::Unknown, "MOTION", "stopAll",
                "运动轴停止反馈超时未知", 0, true);
            return CommandResult::failed(impl_->snap.lastError);
        }
        impl_->snap.trajectoryActive = false;
        for (auto &a : impl_->snap.axes) {
            a.moving = false;
            a.velocity = 0.0;
            a.inPosition = a.configured;
        }
        if (impl_->snap.connection == ConnectionState::Connected) {
            impl_->snap.quality = DataQuality::Fresh;
        }
        impl_->snap.updatedAt = SteadyClock::now();
    }
    if (hook) hook();
    return CommandResult::success();
}

CommandResult MotionControllerAdapter::resetFault(const CommandRequest &req) {
    if (opcUa_) return opcUa_->resetFault(req);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->opts.useRealHardware && impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION", "resetFault",
                            "H06/H07 实机运动控制器未确认，禁止模拟复位成功", 0, true),
            req.commandId);
    }
    impl_->injectedSyncErrorMm = 0.0;
    impl_->unconfirmedStop = false;
    for (auto &a : impl_->snap.axes) {
        a.faulted = false;
        a.faultCode.clear();
        a.followingError = 0.0;
    }
    if (impl_->snap.connection == ConnectionState::Connected) {
        impl_->snap.quality = DataQuality::Fresh;
    }
    impl_->snap.lastError = ErrorInfo::none();
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult MotionControllerAdapter::setManualSzDzCoupling(bool enabled, const CommandRequest &req, std::uint64_t confirmExistingEpoch) {
    if (opcUa_) return opcUa_->setSzDzCoupling(enabled, req, confirmExistingEpoch);
    if (confirmExistingEpoch) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::NotReady,"MOTION","coupling","当前未连接到待确认的 PLC 会话"),req.commandId);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto &s = impl_->snap;
    const auto &sz = s.axes[axisIndex(AxisId::SZ)];
    const auto &dz = s.axes[axisIndex(AxisId::DZ)];
    if (!s.supportsManualSzDzCoupling || s.connection != ConnectionState::Connected ||
        s.trajectoryActive || sz.moving || dz.moving ||
        (enabled && (!sz.enabled || !dz.enabled || !sz.homed || !dz.homed || sz.faulted || dz.faulted)))
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::NotReady,"MOTION","coupling","SZ/DZ 需就绪、回零并静止"),req.commandId);
    impl_->linkedOffset = dz.position - sz.position;
    s.szDzCoupled = s.szDzCouplingOwned = enabled;
    return CommandResult::success(req.commandId);
}

void MotionControllerAdapter::setPlcSafetyCallback(std::function<void(const MotionSnapshot &)> callback) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->plcSafetyCallback = callback;
    }
    if (opcUa_) opcUa_->setSafetySnapshotCallback(std::move(callback));
}

std::optional<OpcUaMotionOptions> MotionControllerAdapter::currentOpcUaOptions() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->opts.opcUa;
}

CommandResult MotionControllerAdapter::reconfigureOpcUa(std::optional<OpcUaMotionOptions> opcUa) {
    if (opcUa_ && opcUa_->snapshot().connection == ConnectionState::Connected) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, "MOTION", "reconfigureOpcUa",
            "请先断开运动 PLC 连接后再修改配置"));
    }
    std::function<void(const MotionSnapshot &)> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->opts.opcUa = opcUa;
        impl_->opts.useRealHardware = opcUa.has_value();
        cb = impl_->plcSafetyCallback;
    }
    if (opcUa_) {
        opcUa_->setSafetySnapshotCallback({});
        opcUa_.reset();
    }
    if (opcUa.has_value()) {
        opcUa_ = std::make_unique<OpcUaMotionController>(*opcUa);
        if (cb) opcUa_->setSafetySnapshotCallback(cb);
    }
    return CommandResult::success();
}

void MotionControllerAdapter::injectSzDzSyncDeviation(double extraErrorMm) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->injectedSyncErrorMm = extraErrorMm;
}

void MotionControllerAdapter::injectAxisFault(AxisId axis,
                                              const std::string &faultCode) {
    if (opcUa_ || isAuxiliaryAxis(axis)) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto &a = impl_->snap.axes[axisIndex(axis)];
    a.faulted = true;
    a.moving = false;
    a.faultCode = faultCode;
    impl_->snap.lastError = ErrorInfo::make(
        ErrorCategory::HardwareFault, toString(axis), "AxisFault", faultCode,
        510, true);
    impl_->snap.updatedAt = SteadyClock::now();
}

void MotionControllerAdapter::injectUnconfirmedStop(bool unconfirmed) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->unconfirmedStop = unconfirmed;
}

void MotionControllerAdapter::setStopAllHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stopAllHookForTest = std::move(hook);
}

// ===========================================================================
// CollimatorAdapter (COL600)
// ===========================================================================

struct CollimatorAdapter::Impl {
    bool realHw = false;
    bool failFeedback = false;
    mutable std::mutex mutex;
    CollimatorSnapshot snap;

    explicit Impl(bool real) : realHw(real) {
        snap.identity = {"COL600", "TungstenJaws", "COL-600-HV",
                         real ? "H10-Unconfirmed" : "SIM-COL600-01", "1.0",
                         !real, !real};
        snap.supported = !real;
    }
};

CollimatorAdapter::CollimatorAdapter(bool useRealHardware)
    : impl_(std::make_unique<Impl>(useRealHardware)) {}

CollimatorAdapter::~CollimatorAdapter() = default;

CollimatorSnapshot CollimatorAdapter::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->snap;
}

CommandResult CollimatorAdapter::connect() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->realHw) {
        impl_->snap.lastError = ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, "COL600", "connect",
            "H10 准直钨门电机/叶片映射尚未确认", 0, true);
        return CommandResult::rejected(impl_->snap.lastError);
    }
    impl_->snap.connection = ConnectionState::Connected;
    impl_->snap.quality = DataQuality::Fresh;
    impl_->snap.inPosition = true;
    impl_->snap.targetHorizontalMm = 100.0;
    impl_->snap.actualHorizontalMm = 100.0;
    impl_->snap.targetVerticalMm = 100.0;
    impl_->snap.actualVerticalMm = 100.0;
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success();
}

CommandResult CollimatorAdapter::disconnect() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->snap.connection = ConnectionState::Disconnected;
    impl_->snap.quality = DataQuality::Unknown;
    return CommandResult::success();
}

CommandResult CollimatorAdapter::setAperture(double horizontalMm,
                                             double verticalMm,
                                             const CommandRequest &req) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "COL600", "setAperture",
                            "COL600 未连接"),
            req.commandId);
    }
    if (horizontalMm < 0.0 || horizontalMm > 430.0 || verticalMm < 0.0 ||
        verticalMm > 430.0) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "COL600",
                            "setAperture", "准直钨门开口超出有效范围"),
            req.commandId);
    }
    impl_->snap.targetHorizontalMm = horizontalMm;
    impl_->snap.targetVerticalMm = verticalMm;
    if (impl_->failFeedback) {
        impl_->snap.inPosition = false;
        impl_->snap.faulted = true;
        impl_->snap.lastError = ErrorInfo::make(
            ErrorCategory::HardwareFault, "COL600", "setAperture",
            "COL600 未收到叶片实际到位反馈（T07）");
        return CommandResult::failed(impl_->snap.lastError, req.commandId);
    }
    impl_->snap.actualHorizontalMm = horizontalMm;
    impl_->snap.actualVerticalMm = verticalMm;
    impl_->snap.inPosition = true;
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult CollimatorAdapter::stop() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->realHw && impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::failed(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, "COL600", "stop",
            "H10 准直钨门实机未确认且未连接", 0, true));
    }
    impl_->snap.moving = false;
    return CommandResult::success();
}

CommandResult CollimatorAdapter::resetFault(const CommandRequest &req) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->realHw && impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "COL600", "resetFault",
                            "H10 准直钨门实机未确认，禁止模拟复位成功", 0, true),
            req.commandId);
    }
    impl_->failFeedback = false;
    impl_->snap.faulted = false;
    impl_->snap.inPosition = true;
    impl_->snap.lastError = ErrorInfo::none();
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

void CollimatorAdapter::injectFeedbackFailure(bool fail) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->failFeedback = fail;
}

// ===========================================================================
// FilterChangerAdapter (FILTER300)
// ===========================================================================

struct FilterChangerAdapter::Impl {
    bool realHw = false;
    bool jammed = false;
    IMotionController *motion = nullptr;
    double tgSpeedDegPerSec = 15.0;
    mutable std::mutex mutex;
    FilterSnapshot snap;

    explicit Impl(bool real) : realHw(real) {
        snap.identity = {"FILTER300", "FilterWheel", "FW-300-15Slot",
                         real ? "PLC-TG-15Slot" : "SIM-FW300-15", "1.0",
                         !real, !real};
        snap.supported = true;
        snap.slotsInfo = {
            {1,  "2.0mmSn", "Sn",  2.0, 300.00},
            {2,  "1.0mmSn", "Sn",  1.0, 285.00},
            {3,  "0.5mmSn", "Sn",  0.5, 270.00},
            {4,  "3.0mmAl", "Al",  3.0, 255.00},
            {5,  "2.0mmAl", "Al",  2.0, 240.00},
            {6,  "1.0mmAl", "Al",  1.0, 225.00},
            {7,  "2.0mmCu", "Cu",  2.0, 210.00},
            {8,  "1.0mmCu", "Cu",  1.0, 195.00},
            {9,  "0.5mmCu", "Cu",  0.5, 180.00},
            {10, "0.2mmCu", "Cu",  0.2, 165.00},
            {11, "2.0mmFe", "Fe",  2.0, 150.00},
            {12, "1.0mmFe", "Fe",  1.0, 135.00},
            {13, "0.5mmFe", "Fe",  0.5, 120.00},
            {14, "W",       "W",   0.0,  90.00},
            {15, "Air",     "Air", 0.0,  60.00}
        };
    }

    int matchSlotForAngleLocked(double angleDeg) const noexcept {
        for (const auto &s : snap.slotsInfo) {
            if (std::abs(angleDeg - s.positionDeg) <= 0.6) {
                return s.slotIndex;
            }
        }
        return 0;
    }
};

FilterChangerAdapter::FilterChangerAdapter(bool useRealHardware)
    : impl_(std::make_unique<Impl>(useRealHardware)) {}

FilterChangerAdapter::~FilterChangerAdapter() = default;

void FilterChangerAdapter::attachMotionController(IMotionController *motion,
                                                  double tgSpeedDegPerSec) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->motion = motion;
    impl_->tgSpeedDegPerSec = std::clamp(tgSpeedDegPerSec, 0.01, 20.0);
    if (motion) {
        impl_->snap.supported = true;
        impl_->snap.identity.vendor = "Beckhoff-PLC";
        impl_->snap.identity.model = "TG-FilterWheel-15Slot";
    }
}

FilterSnapshot FilterChangerAdapter::snapshot() const {
    IMotionController *mot = nullptr;
    FilterSnapshot out;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        mot = impl_->motion;
        out = impl_->snap;
    }
    if (!mot) return out;
    const auto ms = mot->snapshot();
    const auto *tg = ms.axis(AxisId::TG);
    out.identity.simulated = ms.identity.simulated;
    out.identity.hardwareConfirmed = ms.identity.hardwareConfirmed;
    out.connection = ms.connection;
    out.supported = true;
    out.updatedAt = tg ? tg->updatedAt : ms.updatedAt;
    if (ms.connection == ConnectionState::Connected && tg && tg->configured) {
        out.quality = tg->quality;
        out.busy = tg->moving;
        out.faulted = tg->faulted;
        if (tg->quality == DataQuality::Fresh) {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            out.actualSlot = impl_->matchSlotForAngleLocked(tg->position);
            out.inPosition = !tg->moving && out.actualSlot > 0;
        } else {
            out.actualSlot = 0;
            out.inPosition = false;
        }
        out.lastError = tg->faulted
                            ? ErrorInfo::make(ErrorCategory::HardwareFault, "FILTER300", "TG",
                                              tg->faultCode.empty() ? "TG 滤波片轴故障" : tg->faultCode)
                            : ErrorInfo::none();
    } else {
        out.quality = DataQuality::Unknown;
        out.busy = false;
        out.inPosition = false;
        out.actualSlot = 0;
    }
    return out;
}

CommandResult FilterChangerAdapter::connect() {
    IMotionController *mot = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        mot = impl_->motion;
        if (!mot) {
            if (impl_->realHw) {
                impl_->snap.lastError = ErrorInfo::make(
                    ErrorCategory::CapabilityUnsupported, "FILTER300", "connect",
                    "FILTER300 未绑定 PLC TG 轴且无独立驱动协议", 0, true);
                return CommandResult::rejected(impl_->snap.lastError);
            }
            impl_->snap.connection = ConnectionState::Connected;
            impl_->snap.quality = DataQuality::Fresh;
            impl_->snap.inPosition = true;
            impl_->snap.targetSlot = 1;
            impl_->snap.actualSlot = 1;
            impl_->snap.updatedAt = SteadyClock::now();
            return CommandResult::success();
        }
    }
    return mot->snapshot().connection == ConnectionState::Connected
               ? CommandResult::success()
               : CommandResult::rejected(ErrorInfo::make(
                     ErrorCategory::NotReady, "FILTER300", "connect",
                     "请先连接运动控制 PLC（TG 轴驱动滤波片）"));
}

CommandResult FilterChangerAdapter::disconnect() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->motion) return CommandResult::success();
    impl_->snap.connection = ConnectionState::Disconnected;
    impl_->snap.quality = DataQuality::Unknown;
    return CommandResult::success();
}

CommandResult FilterChangerAdapter::selectSlot(int slotIndex,
                                               const CommandRequest &req) {
    IMotionController *mot = nullptr;
    double targetDeg = 0.0;
    double speedDeg = 15.0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        bool validSlot = false;
        for (const auto &s : impl_->snap.slotsInfo) {
            if (s.slotIndex == slotIndex) {
                validSlot = true;
                targetDeg = s.positionDeg;
                break;
            }
        }
        if (!validSlot) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::InvalidArgument, "FILTER300",
                                "selectSlot", "请求的离散滤波档位不存在（需为 1–15）"),
                req.commandId);
        }
        impl_->snap.targetSlot = slotIndex;
        mot = impl_->motion;
        speedDeg = impl_->tgSpeedDegPerSec;
        if (!mot) {
            if (impl_->snap.connection != ConnectionState::Connected) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::NotReady, "FILTER300", "selectSlot",
                                    "FILTER300 未连接"),
                    req.commandId);
            }
            if (impl_->jammed) {
                impl_->snap.inPosition = false;
                impl_->snap.faulted = true;
                impl_->snap.lastError = ErrorInfo::make(
                    ErrorCategory::HardwareFault, "FILTER300", "selectSlot",
                    "滤波片切换卡滞，未收到实际档位到位信号（T07）", 701, true);
                return CommandResult::failed(impl_->snap.lastError, req.commandId);
            }
            impl_->snap.actualSlot = slotIndex;
            impl_->snap.inPosition = true;
            impl_->snap.busy = false;
            impl_->snap.updatedAt = SteadyClock::now();
            return CommandResult::success(req.commandId);
        }
    }
    const auto cfg = mot->axisConfig(AxisId::TG);
    const double effSpeed = std::clamp(speedDeg, 0.01, std::max(0.01, cfg.maxVelocity));
    CommandRequest moveReq = req;
    moveReq.deviceId = "TG";
    const auto tgSnap = mot->snapshot();
    const auto *tg = tgSnap.axis(AxisId::TG);
    const double dist = tg ? std::abs(targetDeg - tg->position) : 420.0;
    const auto budgetMs = static_cast<std::int64_t>(std::ceil((dist / effSpeed + 10.0) * 1000.0));
    moveReq.timeout = std::chrono::milliseconds(std::max<std::int64_t>(10000, budgetMs));
    return mot->moveAbsolute(AxisId::TG, targetDeg, effSpeed, moveReq);
}

CommandResult FilterChangerAdapter::resetFault(const CommandRequest &req) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->realHw && impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "FILTER300", "resetFault",
                            "H11 滤波片换档机构实机未确认，禁止模拟复位成功", 0, true),
            req.commandId);
    }
    impl_->jammed = false;
    impl_->snap.faulted = false;
    impl_->snap.inPosition = true;
    impl_->snap.lastError = ErrorInfo::none();
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

void FilterChangerAdapter::injectSlotJam(bool jammed) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->jammed = jammed;
}

} // namespace ct::acq
