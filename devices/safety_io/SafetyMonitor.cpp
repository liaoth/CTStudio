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
    mutable std::mutex mutex;
    std::condition_variable callbackCv;
    InterlockSnapshot snap;
    std::shared_ptr<CallbackSlot> callback;
    std::vector<std::shared_ptr<CallbackSlot>> retiredCallbacks;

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
