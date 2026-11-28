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

    void notifyChangedLocked() {
        if (callback) {
            InterlockSnapshot copy = snap;
            if (staleOverride) copy.quality = DataQuality::Stale;
            const auto cb = callback;
            cb(copy);
        }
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
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->snap.doorClosedAndLocked = closed;
    impl_->snap.lastError = closed
        ? ErrorInfo::none()
        : ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "DoorInterlock",
                          "防护舱门门禁联锁断开", 901, true);
    impl_->snap.updatedAt = SteadyClock::now();
    impl_->notifyChangedLocked();
}

void SafetyMonitorAdapter::setEmergencyStopReleased(bool released) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->snap.emergencyStopReleased = released;
    impl_->snap.lastError = released
        ? ErrorInfo::none()
        : ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "EmergencyStop",
                          "硬件急停回路触发（E-Stop）", 902, true);
    impl_->snap.updatedAt = SteadyClock::now();
    impl_->notifyChangedLocked();
}

void SafetyMonitorAdapter::setCoolingOk(bool ok) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->snap.coolingOk = ok;
    impl_->snap.lastError = ok
        ? ErrorInfo::none()
        : ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "Cooling",
                          "冷却循环联锁异常", 903, true);
    impl_->snap.updatedAt = SteadyClock::now();
    impl_->notifyChangedLocked();
}

void SafetyMonitorAdapter::setDualSourceHardwareInterlockOk(bool ok) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->snap.dualSourceHardwareInterlockOk = ok;
    impl_->snap.lastError = ok
        ? ErrorInfo::none()
        : ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "DualSourceInterlock",
                          "双射线源硬件互锁故障", 904, true);
    impl_->snap.updatedAt = SteadyClock::now();
    impl_->notifyChangedLocked();
}

void SafetyMonitorAdapter::injectStaleState(bool stale) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->staleOverride = stale;
    impl_->notifyChangedLocked();
}

} // namespace ct::acq
