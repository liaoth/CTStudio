#include "SafetyMonitor.h"

#include <mutex>

namespace ct::acq {

struct SafetyMonitorAdapter::Impl {
    bool realHw = false;
    bool staleOverride = false;
    mutable std::mutex mutex;
    InterlockSnapshot snap;
    InterlockEventCallback callback;

    explicit Impl(bool real) : realHw(real) {
        snap.identity = {"SAFETY", "SafetyPLC", "SIO-Interlock-Guard",
                         real ? "H12-Unconfirmed" : "SIM-SIO-001", "1.0",
                         !real, !real};
    }

    void recomputeErrorLocked() {
        if (!snap.emergencyStopReleased) {
            snap.lastError = ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "EmergencyStop",
                                             "硬件急停回路触发（E-Stop）", 902, true);
        } else if (!snap.doorClosedAndLocked) {
            snap.lastError = ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "DoorInterlock",
                                             "防护舱门门禁联锁断开", 901, true);
        } else if (!snap.dualSourceHardwareInterlockOk) {
            snap.lastError = ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "DualSourceInterlock",
                                             "双射线源硬件互锁故障", 904, true);
        } else if (!snap.coolingOk) {
            snap.lastError = ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "Cooling",
                                             "冷却循环联锁异常", 903, true);
        } else if (!snap.warningLampHealthy) {
            snap.lastError = ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "WarningLamp",
                                             "辐射警示灯状态异常", 905, true);
        } else {
            snap.lastError = ErrorInfo::none();
        }
    }

    std::pair<InterlockEventCallback, InterlockSnapshot> prepareNotificationLocked() const {
        InterlockSnapshot copy = snap;
        if (staleOverride && copy.connection == ConnectionState::Connected) {
            copy.quality = DataQuality::Stale;
        }
        return {callback, copy};
    }
};

SafetyMonitorAdapter::SafetyMonitorAdapter(bool useRealHardware)
    : impl_(std::make_unique<Impl>(useRealHardware)) {}

SafetyMonitorAdapter::~SafetyMonitorAdapter() = default;

InterlockSnapshot SafetyMonitorAdapter::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    InterlockSnapshot copy = impl_->snap;
    if (impl_->staleOverride && copy.connection == ConnectionState::Connected) {
        copy.quality = DataQuality::Stale;
    } else if (!impl_->realHw && copy.connection == ConnectionState::Connected &&
               copy.quality == DataQuality::Fresh) {
        copy.updatedAt = SteadyClock::now();
    }
    return copy;
}

CommandResult SafetyMonitorAdapter::connect() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->realHw) {
        impl_->snap.connection = ConnectionState::Disconnected;
        impl_->snap.quality = DataQuality::Unknown;
        impl_->snap.lastError = ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, "SAFETY", "connect",
            "H12 安全联锁 IO 点位与失电有效电平尚未确认，禁止正式出束", 0, true);
        return CommandResult::rejected(impl_->snap.lastError);
    }
    impl_->snap.connection = ConnectionState::Connected;
    impl_->snap.quality = DataQuality::Fresh;
    impl_->snap.doorClosedAndLocked = true;
    impl_->snap.emergencyStopReleased = true;
    impl_->snap.coolingOk = true;
    impl_->snap.warningLampHealthy = true;
    impl_->snap.dualSourceHardwareInterlockOk = true;
    impl_->snap.lastError = ErrorInfo::none();
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success();
}

CommandResult SafetyMonitorAdapter::disconnect() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->snap.connection = ConnectionState::Disconnected;
    impl_->snap.quality = DataQuality::Unknown;
    return CommandResult::success();
}

void SafetyMonitorAdapter::setEventCallback(InterlockEventCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->callback = std::move(callback);
}

void SafetyMonitorAdapter::setDoorClosedAndLocked(bool closed) {
    InterlockEventCallback cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->snap.doorClosedAndLocked = closed;
        impl_->recomputeErrorLocked();
        impl_->snap.updatedAt = SteadyClock::now();
        std::tie(cb, copy) = impl_->prepareNotificationLocked();
    }
    if (cb) cb(copy);
}

void SafetyMonitorAdapter::setEmergencyStopReleased(bool released) {
    InterlockEventCallback cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->snap.emergencyStopReleased = released;
        impl_->recomputeErrorLocked();
        impl_->snap.updatedAt = SteadyClock::now();
        std::tie(cb, copy) = impl_->prepareNotificationLocked();
    }
    if (cb) cb(copy);
}

void SafetyMonitorAdapter::setCoolingOk(bool ok) {
    InterlockEventCallback cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->snap.coolingOk = ok;
        impl_->recomputeErrorLocked();
        impl_->snap.updatedAt = SteadyClock::now();
        std::tie(cb, copy) = impl_->prepareNotificationLocked();
    }
    if (cb) cb(copy);
}

void SafetyMonitorAdapter::setDualSourceHardwareInterlockOk(bool ok) {
    InterlockEventCallback cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->snap.dualSourceHardwareInterlockOk = ok;
        impl_->recomputeErrorLocked();
        impl_->snap.updatedAt = SteadyClock::now();
        std::tie(cb, copy) = impl_->prepareNotificationLocked();
    }
    if (cb) cb(copy);
}

void SafetyMonitorAdapter::injectStaleState(bool stale) {
    InterlockEventCallback cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->staleOverride = stale;
        std::tie(cb, copy) = impl_->prepareNotificationLocked();
    }
    if (cb) cb(copy);
}

} // namespace ct::acq
