#include "SafetyMonitor.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <utility>
#include <vector>

namespace ct::acq {

namespace {

struct ActiveSafetyCallbackFrame {
    const void *owner = nullptr;
    ActiveSafetyCallbackFrame *prev = nullptr;
};

thread_local ActiveSafetyCallbackFrame *tl_activeSafetyCallbacks = nullptr;

bool isInsideCallbackFor(const void *owner) noexcept {
    for (auto *frame = tl_activeSafetyCallbacks; frame != nullptr; frame = frame->prev) {
        if (frame->owner == owner) return true;
    }
    return false;
}

} // namespace

struct SafetyMonitorAdapter::Impl {
    struct CallbackSlot {
        explicit CallbackSlot(InterlockEventCallback fn) : callback(std::move(fn)) {}
        std::recursive_mutex callMutex;
        std::atomic<bool> active{true};
        std::size_t pendingCalls = 0; // guarded by Impl::mutex
        InterlockEventCallback callback;
    };
    bool realHw = false;
    bool staleOverride = false;
    bool plcLastClear = false;
    bool plcLastDoorOpen = false;
    std::function<MotionSnapshot()> plcProvider;
    mutable std::mutex mutex;
    std::condition_variable callbackCv;
    InterlockSnapshot snap;
    std::shared_ptr<CallbackSlot> callback;
    std::vector<std::shared_ptr<CallbackSlot>> retiredCallbacks;

    static InterlockSnapshot buildPlcInterlockSnapshot(const MotionSnapshot &m, bool staleOverrideFlag) {
        InterlockSnapshot out;
        const bool plcConnected = (m.connection == ConnectionState::Connected && m.plcSafety.configured);
        out.identity = {"SAFETY", "Beckhoff-PLC", "OPC-UA-SafetyInterlock",
                        m.identity.serialNumber.empty() ? "PLC-OPCUA-Safety" : m.identity.serialNumber,
                        m.identity.sdkOrFirmwareVersion.empty() ? "1.0" : m.identity.sdkOrFirmwareVersion,
                        /*simulated=*/false,
                        /*hardwareConfirmed=*/plcConnected};
        if (!plcConnected) {
            out.connection = (m.connection == ConnectionState::Faulted) ? ConnectionState::Faulted
                                                                        : ConnectionState::Disconnected;
            out.quality = DataQuality::Unknown;
            out.updatedAt = m.updatedAt;
            out.lastError = ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "PlcDisconnected",
                                            "运动 PLC 安全联锁未连接，禁止出束", 906, true);
            return out;
        }
        const auto &ps = m.plcSafety;
        const bool allFourFresh = !staleOverrideFlag && (m.quality == DataQuality::Fresh) &&
                                  ps.doorClosed.fresh() && ps.doorKeyPermit.fresh() &&
                                  ps.emergencyStopReleased.fresh() && ps.interlockReady.fresh();
        out.connection = ConnectionState::Connected;
        out.quality = allFourFresh ? DataQuality::Fresh : DataQuality::Stale;
        SteadyClock::time_point oldest = m.updatedAt;
        for (const auto *sig : {&ps.doorClosed, &ps.doorKeyPermit, &ps.emergencyStopReleased, &ps.interlockReady}) {
            if (sig->updatedAt == SteadyClock::time_point{}) {
                oldest = SteadyClock::time_point{};
                break;
            }
            if (oldest == SteadyClock::time_point{} || sig->updatedAt < oldest) {
                oldest = sig->updatedAt;
            }
        }
        out.updatedAt = oldest;
        out.doorClosedAndLocked = allFourFresh && ps.doorClosed.normal() && ps.doorKeyPermit.normal();
        out.emergencyStopReleased = allFourFresh && ps.emergencyStopReleased.normal();
        // Consolidated PLC cabinet safety interlock loop (Q_42KA02_1); supplemented by
        // tube-level cooling/interlock/vacuum enforcement in DeviceManager::realSourceInterlockPermitted.
        const bool cabinetInterlockOk = allFourFresh && ps.interlockReady.normal();
        out.dualSourceHardwareInterlockOk = cabinetInterlockOk;
        out.coolingOk = cabinetInterlockOk;
        out.warningLampHealthy = cabinetInterlockOk;

        if (!allFourFresh) {
            std::string detail;
            const auto nowTp = SteadyClock::now();
            auto appendBad = [&](const char *label, const PlcSignalState &sig) {
                if (sig.fresh()) return;
                if (!detail.empty()) detail += "; ";
                detail += label;
                if (sig.updatedAt == SteadyClock::time_point{}) {
                    detail += "=未更新";
                } else {
                    const auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           nowTp - sig.updatedAt)
                                           .count();
                    detail += "(age=" + std::to_string(ageMs) + "ms";
                    if (!sig.error.empty()) detail += "," + sig.error;
                    detail += ")";
                }
            };
            if (staleOverrideFlag) detail = "staleOverride";
            else if (m.quality != DataQuality::Fresh) detail = "motionSnapshotStale";
            appendBad("Door", ps.doorClosed);
            appendBad("DoorKey", ps.doorKeyPermit);
            appendBad("EStop", ps.emergencyStopReleased);
            appendBad("Interlock", ps.interlockReady);
            out.lastError = ErrorInfo::make(
                ErrorCategory::StaleSnapshot, "SAFETY", "PlcSafetyStale",
                "PLC 安全联锁状态已过期（>2500ms）或未知" +
                    (detail.empty() ? std::string{} : " [" + detail + "]"),
                907, true);
        } else if (!ps.emergencyStopReleased.normal()) {
            out.lastError = ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "EmergencyStop",
                                            "PLC 硬件急停回路触发（E-Stop）", 902, true);
        } else if (!ps.doorClosed.normal()) {
            out.lastError = ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "DoorInterlock",
                                            "PLC 防护舱门未关闭", 901, true);
        } else if (!ps.doorKeyPermit.normal()) {
            out.lastError = ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "DoorKeyInterlock",
                                            "PLC 门钥匙联锁许可未满足", 901, true);
        } else if (!ps.interlockReady.normal()) {
            out.lastError = ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "PlcCabinetInterlock",
                                            "PLC 柜体总联锁未就绪（Q_42KA02_1）", 904, true);
        } else {
            out.lastError = ErrorInfo::none();
        }
        return out;
    }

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

    std::pair<std::shared_ptr<CallbackSlot>, InterlockSnapshot> prepareNotificationLocked() {
        InterlockSnapshot copy = snap;
        if (staleOverride && copy.connection == ConnectionState::Connected) {
            copy.quality = DataQuality::Stale;
        }
        if (callback && callback->active.load(std::memory_order_acquire)) {
            ++callback->pendingCalls;
            return {callback, copy};
        }
        return {nullptr, copy};
    }

    void invokeSlot(const std::shared_ptr<CallbackSlot> &slot, const InterlockSnapshot &copy) {
        if (!slot) return;
        struct PendingGuard {
            Impl *impl;
            const std::shared_ptr<CallbackSlot> &slot;
            ~PendingGuard() {
                std::lock_guard<std::mutex> lock(impl->mutex);
                if (slot->pendingCalls > 0) --slot->pendingCalls;
                if (slot->pendingCalls == 0) {
                    if (!slot->active.load(std::memory_order_acquire)) {
                        auto &ret = impl->retiredCallbacks;
                        ret.erase(std::remove(ret.begin(), ret.end(), slot), ret.end());
                    }
                    // Notify while holding impl->mutex so teardown waiters cannot
                    // destroy impl_ before notify_all() finishes touching callbackCv.
                    impl->callbackCv.notify_all();
                }
            }
        } pendingGuard{this, slot};

        std::lock_guard<std::recursive_mutex> callLock(slot->callMutex);
        if (!slot->active.load(std::memory_order_acquire)) return;

        struct ActiveScope {
            ActiveSafetyCallbackFrame frame;
            explicit ActiveScope(const void *owner) : frame{owner, tl_activeSafetyCallbacks} {
                tl_activeSafetyCallbacks = &frame;
            }
            ~ActiveScope() { tl_activeSafetyCallbacks = frame.prev; }
        } activeScope(this);

        slot->callback(copy);
    }
};

SafetyMonitorAdapter::SafetyMonitorAdapter(bool useRealHardware)
    : impl_(std::make_unique<Impl>(useRealHardware)) {}

SafetyMonitorAdapter::~SafetyMonitorAdapter() { setEventCallback({}); }

InterlockSnapshot SafetyMonitorAdapter::snapshot() const {
    std::function<MotionSnapshot()> provider;
    bool staleFlag = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        provider = impl_->plcProvider;
        staleFlag = impl_->staleOverride;
        if (!provider) {
            InterlockSnapshot copy = impl_->snap;
            if (impl_->staleOverride && copy.connection == ConnectionState::Connected) {
                copy.quality = DataQuality::Stale;
            } else if (!impl_->realHw && copy.connection == ConnectionState::Connected &&
                       copy.quality == DataQuality::Fresh) {
                copy.updatedAt = SteadyClock::now();
            }
            return copy;
        }
    }
    return Impl::buildPlcInterlockSnapshot(provider(), staleFlag);
}

CommandResult SafetyMonitorAdapter::connect() {
    std::function<MotionSnapshot()> provider;
    bool staleFlag = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        provider = impl_->plcProvider;
        staleFlag = impl_->staleOverride;
        if (!provider) {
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
    }
    const auto plcSnap = Impl::buildPlcInterlockSnapshot(provider(), staleFlag);
    if (plcSnap.connection == ConnectionState::Connected) {
        return CommandResult::success();
    }
    return CommandResult::rejected(plcSnap.lastError);
}

CommandResult SafetyMonitorAdapter::disconnect() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->plcProvider) {
        impl_->plcLastClear = impl_->plcLastDoorOpen = false;
        return CommandResult::success();
    }
    impl_->snap.connection = ConnectionState::Disconnected;
    impl_->snap.quality = DataQuality::Unknown;
    return CommandResult::success();
}

void SafetyMonitorAdapter::attachMotionPlcMonitor(std::function<MotionSnapshot()> provider) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->plcProvider = std::move(provider);
    impl_->plcLastClear = impl_->plcLastDoorOpen = false;
}

void SafetyMonitorAdapter::onPlcMotionUpdate(const MotionSnapshot &motionSnap) {
    std::shared_ptr<Impl::CallbackSlot> cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->plcProvider) return;
        copy = Impl::buildPlcInterlockSnapshot(motionSnap, impl_->staleOverride);
        const bool nowClear = copy.allClear();
        // A door-open idle inhibit must not mask a later E-stop or lost feedback.
        const bool doorOpen = copy.lastError.operation == "DoorInterlock";
        const bool dropped = !nowClear && (impl_->plcLastClear || (impl_->plcLastDoorOpen && !doorOpen));
        impl_->plcLastDoorOpen = doorOpen;
        impl_->plcLastClear = nowClear;
        if (dropped && impl_->callback && impl_->callback->active.load(std::memory_order_acquire)) {
            ++impl_->callback->pendingCalls;
            cb = impl_->callback;
        }
    }
    impl_->invokeSlot(cb, copy);
}

void SafetyMonitorAdapter::setEventCallback(InterlockEventCallback callback) {
    auto next = callback ? std::make_shared<Impl::CallbackSlot>(std::move(callback)) : nullptr;
    const bool clearing = (next == nullptr);
    std::vector<std::shared_ptr<Impl::CallbackSlot>> keepAlive;
    std::shared_ptr<Impl::CallbackSlot> droppedIdle;
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        auto previous = std::exchange(impl_->callback, std::move(next));
        if (previous) {
            previous->active.store(false, std::memory_order_release);
            if (previous->pendingCalls > 0) {
                impl_->retiredCallbacks.push_back(std::move(previous));
            } else {
                droppedIdle = std::move(previous);
            }
        }
        // Callback threads already hold a slot callMutex and must never cross-wait
        // on other retired slots (avoids AB-BA deadlock when old/new callbacks
        // self-unsubscribe on different threads). Non-callback threads wait via
        // callbackCv without holding any callMutex until all retired slots drain.
        if (!isInsideCallbackFor(impl_.get())) {
            keepAlive = impl_->retiredCallbacks;
            impl_->callbackCv.wait(lock, [&]() {
                for (const auto &slot : keepAlive) {
                    if (slot->pendingCalls > 0) return false;
                }
                if (clearing && !impl_->callback) {
                    for (const auto &slot : impl_->retiredCallbacks) {
                        if (slot->pendingCalls > 0) return false;
                    }
                }
                return true;
            });
        }
    }
    // Destroy callback functors strictly outside impl_->mutex.
    droppedIdle.reset();
    keepAlive.clear();
}

void SafetyMonitorAdapter::setDoorClosedAndLocked(bool closed) {
    std::shared_ptr<Impl::CallbackSlot> cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->snap.doorClosedAndLocked = closed;
        impl_->recomputeErrorLocked();
        impl_->snap.updatedAt = SteadyClock::now();
        std::tie(cb, copy) = impl_->prepareNotificationLocked();
    }
    impl_->invokeSlot(cb, copy);
}

void SafetyMonitorAdapter::setEmergencyStopReleased(bool released) {
    std::shared_ptr<Impl::CallbackSlot> cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->snap.emergencyStopReleased = released;
        impl_->recomputeErrorLocked();
        impl_->snap.updatedAt = SteadyClock::now();
        std::tie(cb, copy) = impl_->prepareNotificationLocked();
    }
    impl_->invokeSlot(cb, copy);
}

void SafetyMonitorAdapter::setCoolingOk(bool ok) {
    std::shared_ptr<Impl::CallbackSlot> cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->snap.coolingOk = ok;
        impl_->recomputeErrorLocked();
        impl_->snap.updatedAt = SteadyClock::now();
        std::tie(cb, copy) = impl_->prepareNotificationLocked();
    }
    impl_->invokeSlot(cb, copy);
}

void SafetyMonitorAdapter::setDualSourceHardwareInterlockOk(bool ok) {
    std::shared_ptr<Impl::CallbackSlot> cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->snap.dualSourceHardwareInterlockOk = ok;
        impl_->recomputeErrorLocked();
        impl_->snap.updatedAt = SteadyClock::now();
        std::tie(cb, copy) = impl_->prepareNotificationLocked();
    }
    impl_->invokeSlot(cb, copy);
}

void SafetyMonitorAdapter::injectStaleState(bool stale) {
    std::shared_ptr<Impl::CallbackSlot> cb;
    InterlockSnapshot copy;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->staleOverride = stale;
        std::tie(cb, copy) = impl_->prepareNotificationLocked();
    }
    impl_->invokeSlot(cb, copy);
}

} // namespace ct::acq
