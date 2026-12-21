#include "S600Source.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

namespace ct::acq {

struct S600Source::Impl {
    S600SourceOptions opts;
    mutable std::mutex stateMutex;
    SourceSnapshot snap;
    bool unknownOffFeedback = false;
    bool failFocusSwitch = false;
    BeamAdmissionExecutor beamAdmissionExecutor;
    std::function<void()> configureHookForTest;
    std::function<void()> xrayOnSettleHookForTest;
    std::atomic<std::uint64_t> xrayOnRequestCount{0};
    std::atomic<std::uint64_t> backendXRayOnExecutions{0};
    std::atomic<std::uint64_t> xrayOnSettlementCount{0};

    struct TaskItem {
        std::function<void()> run;
        std::function<void()> cancel;
        bool isXRayOn = false;
        std::uint64_t offGeneration = 0;
    };

    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::deque<TaskItem> tasks;
    std::uint64_t offGeneration = 0;
    std::uint64_t enqueueSeq = 0;
    bool stopping = false;
    std::thread worker;

    explicit Impl(S600SourceOptions options) : opts(std::move(options)) {
        snap.identity.logicalId = "S600";
        snap.identity.vendor = "HighEnergyCT";
        snap.identity.model = "HE-600kV DualFocus";
        snap.identity.serialNumber = opts.expectedSerial;
        snap.identity.sdkOrFirmwareVersion =
            opts.useRealHardware ? "H01-Unconfirmed" : "SIM-S600-1.0";
        snap.identity.simulated = !opts.useRealHardware;
        snap.identity.hardwareConfirmed = !opts.useRealHardware;

        snap.capabilities.known = !opts.useRealHardware;
        snap.capabilities.supportsFocusSelection = true;
        snap.capabilities.supportsStartup = true;
        snap.capabilities.supportsKeepOnBetweenProjections = true;
        // Small focus: up to 600 kV, max 800 W; Large focus: up to 600 kV, max 2400 W
        snap.capabilities.focusLimits.push_back(
            {FocalSpot::Small, 80.0, 600.0, 20.0, 2000.0, 800.0});
        snap.capabilities.focusLimits.push_back(
            {FocalSpot::Large, 80.0, 600.0, 20.0, 5000.0, 2400.0});

        worker = std::thread([this]() {
            for (;;) {
                TaskItem item;
                {
                    std::unique_lock<std::mutex> lock(queueMutex);
                    queueCv.wait(lock, [this]() { return stopping || !tasks.empty(); });
                    if (stopping && tasks.empty()) break;
                    item = std::move(tasks.front());
                    tasks.pop_front();
                    if (item.isXRayOn && item.offGeneration != offGeneration) {
                        lock.unlock();
                        if (item.cancel) item.cancel();
                        continue;
                    }
                }
                if (item.run) item.run();
            }
        });
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            stopping = true;
        }
        queueCv.notify_all();
        if (worker.joinable()) worker.join();
    }

    const FocalSpotCurveLimit &curveFor(FocalSpot spot) const {
        for (const auto &c : snap.capabilities.focusLimits) {
            if (c.spot == spot) return c;
        }
        return snap.capabilities.focusLimits.front();
    }

    template <typename Fn>
    CommandResult dispatch(Fn &&fn, bool urgentFront = false, bool cancelPendingXRayOn = false) {
        auto pt = std::make_shared<std::packaged_task<CommandResult()>>(std::forward<Fn>(fn));
        auto fut = pt->get_future();
        std::vector<TaskItem> canceledOnItems;
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            if (cancelPendingXRayOn) {
                ++offGeneration;
                for (auto it = tasks.begin(); it != tasks.end();) {
                    if (it->isXRayOn) {
                        canceledOnItems.push_back(std::move(*it));
                        it = tasks.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            TaskItem item{[pt]() { (*pt)(); }, {}, false, offGeneration};
            if (urgentFront) {
                tasks.push_front(std::move(item));
            } else {
                tasks.push_back(std::move(item));
            }
            ++enqueueSeq;
        }
        queueCv.notify_one();
        for (auto &c : canceledOnItems) {
            if (c.cancel) c.cancel();
        }
        return fut.get();
    }
};

S600Source::S600Source(S600SourceOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

S600Source::~S600Source() = default;

SourceSnapshot S600Source::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    SourceSnapshot copy = impl_->snap;
    if (!impl_->opts.useRealHardware && copy.connection == ConnectionState::Connected &&
        copy.quality == DataQuality::Fresh) {
        copy.updatedAt = SteadyClock::now();
    }
    return copy;
}

CommandResult S600Source::connect() {
    return impl_->dispatch([this]() -> CommandResult {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->opts.useRealHardware) {
            impl_->snap.connection = ConnectionState::Disconnected;
            impl_->snap.quality = DataQuality::Unknown;
            impl_->snap.lastError = ErrorInfo::make(
                ErrorCategory::CapabilityUnsupported, "S600", "connect",
                "H01/H02 600kV 射线源厂商通信协议与功率曲线尚未确认，禁止真实启用",
                0, true);
            return CommandResult::rejected(impl_->snap.lastError);
        }
        impl_->snap.connection = ConnectionState::Connected;
        impl_->snap.quality = DataQuality::Fresh;
        impl_->snap.updatedAt = SteadyClock::now();
        impl_->snap.hasReadAccess = true;
        impl_->snap.hasReadWriteAccess = true;
        impl_->snap.startupCompleted = false; // Must run explicit StartUp before X-Ray ON!
        impl_->snap.vacuumOk = true;
        impl_->snap.sourceInterlockOk = true;
        impl_->snap.demandKv = 350.0;
        impl_->snap.demandMicroAmp = 1000.0;
        impl_->snap.demandFocus = FocalSpot::Large;
        impl_->snap.actualFocus = FocalSpot::Large;
        impl_->snap.xrayCommandedOn = false;
        impl_->snap.xrayActualOn = false;
        impl_->snap.xrayReady = false;
        impl_->snap.commandState = SourceCommandState::OK;
        impl_->snap.lastError = ErrorInfo::none();
        return CommandResult::success();
    });
}

CommandResult S600Source::disconnect() {
    return impl_->dispatch([this]() -> CommandResult {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        impl_->snap.connection = ConnectionState::Disconnected;
        impl_->snap.quality = DataQuality::Unknown;
        impl_->snap.xrayCommandedOn = false;
        impl_->snap.xrayActualOn = std::nullopt;
        impl_->snap.xrayReady = false;
        return CommandResult::success();
    }, /*urgentFront=*/false, /*cancelPendingXRayOn=*/true);
}

CommandResult S600Source::configure(double kv, double microAmp,
                                    const CommandRequest &req) {
    return impl_->dispatch([this, kv, microAmp, req]() -> CommandResult {
        std::function<void()> cfgHook;
        {
            std::lock_guard<std::mutex> lock(impl_->stateMutex);
            cfgHook = impl_->configureHookForTest;
        }
        if (cfgHook) {
            cfgHook();
        }
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->snap.connection != ConnectionState::Connected) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, "S600", "configure",
                                "S600 未连接"),
                req.commandId);
        }
        const auto &curve = impl_->curveFor(impl_->snap.actualFocus);
        const double watts = kv * (microAmp / 1000.0);
        if (kv < curve.minKv || kv > curve.maxKv ||
            microAmp < curve.minMicroAmp || microAmp > curve.maxMicroAmp ||
            watts > curve.maxPowerWatts + 1e-6) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::InvalidArgument, "S600", "configure",
                                "设定电压/电流超出当前焦点档位允许功率曲线"),
                req.commandId);
        }
        impl_->snap.demandKv = kv;
        impl_->snap.demandMicroAmp = microAmp;
        if (impl_->snap.xrayActualOn.value_or(false)) {
            impl_->snap.actualKv = kv;
            impl_->snap.actualMicroAmp = microAmp;
        }
        impl_->snap.updatedAt = SteadyClock::now();
        return CommandResult::success(req.commandId);
    });
}

CommandResult S600Source::selectFocus(FocalSpot spot, const CommandRequest &req) {
    return impl_->dispatch([this, spot, req]() -> CommandResult {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->snap.connection != ConnectionState::Connected) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, "S600", "selectFocus",
                                "S600 未连接"),
                req.commandId);
        }
        if (impl_->snap.xrayActualOn.value_or(false)) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Busy, "S600", "selectFocus",
                                "出束期间禁止切换大小焦点，请先关束"),
                req.commandId);
        }
        const auto &curve = impl_->curveFor(spot);
        const double watts = impl_->snap.demandKv * (impl_->snap.demandMicroAmp / 1000.0);
        if (watts > curve.maxPowerWatts + 1e-6) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::InvalidArgument, "S600", "selectFocus",
                                "当前设定功率超出目标焦点上限，请先降低管电流或电压"),
                req.commandId);
        }
        impl_->snap.demandFocus = spot;
        if (impl_->failFocusSwitch) {
            impl_->snap.lastError = ErrorInfo::make(
                ErrorCategory::HardwareFault, "S600", "selectFocus",
                "未收到 S600 焦点切换实际到位反馈（禁止按按钮态推断成功）");
            return CommandResult::failed(impl_->snap.lastError, req.commandId);
        }
        impl_->snap.actualFocus = spot;
        impl_->snap.updatedAt = SteadyClock::now();
        return CommandResult::success(req.commandId);
    });
}

CommandResult S600Source::prepare(const CommandRequest &req) {
    return runMaintenance(SourceMaintenanceKind::StartUp, req);
}

CommandResult S600Source::runMaintenance(SourceMaintenanceKind kind,
                                         const CommandRequest &req) {
    return impl_->dispatch([this, kind, req]() -> CommandResult {
        {
            std::lock_guard<std::mutex> lock(impl_->stateMutex);
            if (!req.lease.valid() || !req.lease.allowXRay ||
                pairSource(req.lease.pair) != SourceId::S600) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::LeaseConflict, "S600", "prepare",
                                    "S600 准备/预热需持有活动源出束授权"),
                    req.commandId);
            }
            if (kind != SourceMaintenanceKind::StartUp) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "S600",
                                    "runMaintenance",
                                    "S600 不支持 X-COM 专用维护指令，仅支持 StartUp 预热"),
                    req.commandId);
            }
            if (impl_->snap.connection != ConnectionState::Connected ||
                !impl_->snap.lastError.ok()) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::NotReady, "S600", "runMaintenance",
                                    "S600 未连接或存在未复位故障"),
                    req.commandId);
            }
            impl_->snap.commandState = SourceCommandState::Acknowledged;
            impl_->snap.progressPercent = 25;
            impl_->snap.commandState = SourceCommandState::Busy;
            impl_->snap.progressPercent = 70;
        }
        if (impl_->opts.commandSettleMs > 0) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(impl_->opts.commandSettleMs));
        }
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        impl_->snap.startupCompleted = true;
        impl_->snap.commandState = SourceCommandState::OK;
        impl_->snap.progressPercent = 100;
        impl_->snap.updatedAt = SteadyClock::now();
        return CommandResult::success(req.commandId);
    });
}

CommandResult S600Source::requestXRayOn(const CommandRequest &req) {
    if (!req.lease.valid() || !req.lease.allowXRay ||
        pairSource(req.lease.pair) != SourceId::S600) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, "S600", "requestXRayOn",
                            "拒绝非授权 S600 出束请求"),
            req.commandId);
    }
    BeamAdmissionExecutor admissionExec;
    {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        admissionExec = impl_->beamAdmissionExecutor;
    }
    auto promise = std::make_shared<std::promise<CommandResult>>();
    auto settled = std::make_shared<std::atomic<bool>>(false);
    auto enqueuedOffGen = std::make_shared<std::uint64_t>(0);
    auto resolveOnce = [this, promise, settled](CommandResult r) {
        if (!settled->exchange(true, std::memory_order_acq_rel)) {
            impl_->xrayOnSettlementCount.fetch_add(1, std::memory_order_relaxed);
            promise->set_value(std::move(r));
        }
    };
    std::future<CommandResult> fut;
    auto submitNonBlocking = [&]() {
        fut = promise->get_future();
        {
            std::lock_guard<std::mutex> lock(impl_->queueMutex);
            *enqueuedOffGen = impl_->offGeneration;
            impl_->tasks.push_back(Impl::TaskItem{
                [this, req, enqueuedOffGen, resolveOnce]() {
                    {
                        std::lock_guard<std::mutex> qlock(impl_->queueMutex);
                        if (impl_->offGeneration != *enqueuedOffGen) {
                            resolveOnce(CommandResult::canceled("S600", "requestXRayOn", req.commandId));
                            return;
                        }
                    }
                    impl_->backendXRayOnExecutions.fetch_add(1, std::memory_order_relaxed);
                    std::function<void()> settleHook;
                    {
                        std::lock_guard<std::mutex> lock(impl_->stateMutex);
                        if (impl_->snap.connection != ConnectionState::Connected ||
                            !impl_->snap.lastError.ok()) {
                            resolveOnce(CommandResult::rejected(
                                ErrorInfo::make(ErrorCategory::NotReady, "S600", "requestXRayOn",
                                                "S600 未就绪或存在未复位故障"),
                                req.commandId));
                            return;
                        }
                        if (!impl_->snap.startupCompleted) {
                            resolveOnce(CommandResult::rejected(
                                ErrorInfo::make(ErrorCategory::NotReady, "S600", "requestXRayOn",
                                                "S600 尚未完成 StartUp 预热，禁止直接出束"),
                                req.commandId));
                            return;
                        }
                        impl_->snap.xrayCommandedOn = true;
                        settleHook = impl_->xrayOnSettleHookForTest;
                    }
                    if (settleHook) {
                        settleHook();
                    }
                    if (impl_->opts.commandSettleMs > 0) {
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(impl_->opts.commandSettleMs));
                    }
                    {
                        std::lock_guard<std::mutex> qlock(impl_->queueMutex);
                        if (impl_->offGeneration != *enqueuedOffGen) {
                            std::lock_guard<std::mutex> slock(impl_->stateMutex);
                            impl_->snap.xrayCommandedOn = false;
                            resolveOnce(CommandResult::canceled("S600", "requestXRayOn", req.commandId));
                            return;
                        }
                    }
                    std::lock_guard<std::mutex> lock(impl_->stateMutex);
                    impl_->snap.xrayActualOn = true;
                    impl_->snap.actualKv = impl_->snap.demandKv;
                    impl_->snap.actualMicroAmp = impl_->snap.demandMicroAmp;
                    impl_->snap.xrayReady = true;
                    impl_->snap.commandState = SourceCommandState::OK;
                    impl_->snap.updatedAt = SteadyClock::now();
                    resolveOnce(CommandResult::success(req.commandId));
                },
                [req, resolveOnce]() {
                    resolveOnce(CommandResult::canceled("S600", "requestXRayOn", req.commandId));
                },
                true,
                impl_->offGeneration});
            ++impl_->enqueueSeq;
            impl_->xrayOnRequestCount.fetch_add(1, std::memory_order_relaxed);
        }
        impl_->queueCv.notify_one();
    };
    if (admissionExec) {
        const auto admErr = admissionExec(req.lease, submitNonBlocking);
        if (!admErr.ok()) {
            return CommandResult::rejected(admErr, req.commandId);
        }
    } else {
        submitNonBlocking();
    }
    // Wait for worker/settle I/O strictly OUTSIDE DeviceManager's admission lock!
    return fut.get();
}

void S600Source::setBeamAdmissionExecutor(BeamAdmissionExecutor executor) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->beamAdmissionExecutor = std::move(executor);
}

std::uint64_t S600Source::xrayOnRequestCountForTest() const noexcept {
    return impl_->xrayOnRequestCount.load(std::memory_order_relaxed);
}

std::uint64_t S600Source::backendXRayOnExecutionCountForTest() const noexcept {
    return impl_->backendXRayOnExecutions.load(std::memory_order_relaxed);
}

std::uint64_t S600Source::xrayOnSettlementCountForTest() const noexcept {
    return impl_->xrayOnSettlementCount.load(std::memory_order_relaxed);
}

std::uint64_t S600Source::offGenerationForTest() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->queueMutex);
    return impl_->offGeneration;
}

std::uint64_t S600Source::queueEnqueueSeqForTest() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->queueMutex);
    return impl_->enqueueSeq;
}

void S600Source::setConfigureHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->configureHookForTest = std::move(hook);
}

void S600Source::setXRayOnSettleHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->xrayOnSettleHookForTest = std::move(hook);
}

CommandResult S600Source::requestXRayOff(std::uint64_t commandId) {
    return impl_->dispatch([this, commandId]() -> CommandResult {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->opts.useRealHardware && impl_->snap.connection != ConnectionState::Connected) {
            impl_->snap.xrayActualOn = std::nullopt;
            impl_->snap.quality = DataQuality::Unknown;
            impl_->snap.lastError = ErrorInfo::make(
                ErrorCategory::CapabilityUnsupported, "S600", "requestXRayOff",
                "H01/H02 600kV 实机源协议未确认且未连接，无法确认关束状态", 0, true);
            return CommandResult::failed(impl_->snap.lastError, commandId);
        }
        impl_->snap.xrayCommandedOn = false;
        impl_->snap.xrayReady = false;
        impl_->snap.actualKv = 0.0;
        impl_->snap.actualMicroAmp = 0.0;
        impl_->snap.updatedAt = SteadyClock::now();
        if (impl_->unknownOffFeedback) {
            impl_->snap.xrayActualOn = std::nullopt;
            impl_->snap.quality = DataQuality::Unknown;
            impl_->snap.lastError = ErrorInfo::make(
                ErrorCategory::Unknown, "S600", "requestXRayOff",
                "S600 关束实际反馈未知", 0, true);
            return CommandResult::failed(impl_->snap.lastError, commandId);
        }
        impl_->snap.xrayActualOn = false;
        return CommandResult::success(commandId);
    }, /*urgentFront=*/true, /*cancelPendingXRayOn=*/true);
}

CommandResult S600Source::resetFault(const CommandRequest &req) {
    return impl_->dispatch([this, req]() -> CommandResult {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->opts.useRealHardware && impl_->snap.connection != ConnectionState::Connected) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "S600", "resetFault",
                                "H01/H02 600kV 实机源协议未确认，禁止模拟复位成功", 0, true),
                req.commandId);
        }
        impl_->unknownOffFeedback = false;
        impl_->failFocusSwitch = false;
        if (impl_->snap.connection == ConnectionState::Faulted) {
            impl_->snap.connection = ConnectionState::Connected;
        }
        if (impl_->snap.connection == ConnectionState::Connected) {
            impl_->snap.quality = DataQuality::Fresh;
            if (!impl_->snap.xrayActualOn.has_value()) {
                impl_->snap.xrayActualOn = false;
            }
        }
        impl_->snap.lastError = ErrorInfo::none();
        impl_->snap.updatedAt = SteadyClock::now();
        return CommandResult::success(req.commandId);
    });
}

void S600Source::injectUnconfirmedXRayOff(bool unknownFeedback) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->unknownOffFeedback = unknownFeedback;
}

void S600Source::injectFocusFeedbackFailure(bool fail) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->failFocusSwitch = fail;
}

void S600Source::injectHardwareFault(const std::string &reason) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->snap.xrayCommandedOn = false;
    impl_->snap.xrayActualOn = false;
    impl_->snap.xrayReady = false;
    impl_->snap.actualKv = 0.0;
    impl_->snap.actualMicroAmp = 0.0;
    impl_->snap.connection = ConnectionState::Faulted;
    impl_->snap.lastError = ErrorInfo::make(
        ErrorCategory::HardwareFault, "S600", "Fault", reason, 601, true);
    impl_->snap.updatedAt = SteadyClock::now();
}

void S600Source::injectUnauthorizedEmissionForTest(bool rogueOn) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->snap.xrayActualOn = rogueOn;
    impl_->snap.updatedAt = SteadyClock::now();
}

} // namespace ct::acq
