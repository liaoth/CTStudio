#include "S300XComSource.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#endif

namespace ct::acq {
namespace {

#ifdef _WIN32
std::wstring toWide(const std::string &utf8) {
    if (utf8.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                        static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        out.data(), len);
    return out;
}
#endif

} // namespace

struct S300XComSource::Impl {
    S300XComOptions opts;

    mutable std::mutex stateMutex;
    SourceSnapshot snap;
    bool staleOverride = false;
    bool unknownOffFeedback = false;
    bool ackOnlyMode = false;

    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::deque<std::function<void()>> tasks;
    bool stoppingWorker = false;
    std::thread comThread;

#ifdef _WIN32
    IDispatch *comLoader = nullptr;
    IDispatch *comTube = nullptr;
#endif

    explicit Impl(S300XComOptions options) : opts(std::move(options)) {
        snap.identity.logicalId = "S300";
        snap.identity.vendor = "X-RAY WorX";
        snap.identity.model = "XWT-300-CT (X-COM)";
        snap.identity.serialNumber = opts.expectedSerial;
        snap.identity.sdkOrFirmwareVersion =
            opts.useRealCom ? "X-COM-Unverified" : "X-SIM-1.7.4 / PLC-1.16";
        snap.identity.simulated = !opts.useRealCom;
        snap.identity.hardwareConfirmed = !opts.useRealCom;

        snap.capabilities.known = !opts.useRealCom;
        snap.capabilities.supportsFocusSelection = false;
        snap.capabilities.supportsStartup = true;
        snap.capabilities.supportsSmartRefresh = true;
        snap.capabilities.supportsFilamentAdjust = true;
        snap.capabilities.supportsCenterActive = true;
        snap.capabilities.supportsKeepOnBetweenProjections = true;
        snap.capabilities.focusLimits.push_back(
            {FocalSpot::Small, 20.0, opts.maxAllowedKv, 5.0,
             opts.maxAllowedMicroAmp, opts.maxPowerWatts});

        comThread = std::thread([this]() { workerLoop(); });
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            stoppingWorker = true;
        }
        queueCv.notify_all();
        if (comThread.joinable()) {
            comThread.join();
        }
    }

    void workerLoop() {
#ifdef _WIN32
        const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool comInit = SUCCEEDED(coHr) || coHr == RPC_E_CHANGED_MODE;
#endif
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(queueMutex);
                queueCv.wait_for(lock, std::chrono::milliseconds(15), [this]() {
                    return stoppingWorker || !tasks.empty();
                });
                if (stoppingWorker && tasks.empty()) {
                    break;
                }
                if (!tasks.empty()) {
                    task = std::move(tasks.front());
                    tasks.pop_front();
                }
            }
#ifdef _WIN32
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
#endif
            if (task) {
                task();
            }
        }
#ifdef _WIN32
        releaseComObjects();
        if (comInit && coHr != RPC_E_CHANGED_MODE) {
            CoUninitialize();
        }
#endif
    }

#ifdef _WIN32
    void releaseComObjects() {
        if (comTube) {
            comTube->Release();
            comTube = nullptr;
        }
        if (comLoader) {
            comLoader->Release();
            comLoader = nullptr;
        }
    }
#endif

    template <typename Fn>
    CommandResult dispatchSync(Fn &&fn) {
        std::packaged_task<CommandResult()> pt(std::forward<Fn>(fn));
        auto fut = pt.get_future();
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            tasks.emplace_back([&pt]() { pt(); });
        }
        queueCv.notify_one();
        return fut.get();
    }
};

S300XComSource::S300XComSource(S300XComOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

S300XComSource::~S300XComSource() = default;

SourceSnapshot S300XComSource::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    SourceSnapshot copy = impl_->snap;
    if (impl_->staleOverride && copy.connection == ConnectionState::Connected) {
        copy.quality = DataQuality::Stale;
    }
    return copy;
}

CommandResult S300XComSource::connect() {
    return impl_->dispatchSync([this]() -> CommandResult {
        if (impl_->opts.useRealCom) {
#ifdef _WIN32
            impl_->releaseComObjects();
            CLSID clsid{};
            const std::wstring progId = toWide(impl_->opts.comProgId);
            const HRESULT hrClsid = CLSIDFromProgID(progId.c_str(), &clsid);
            if (FAILED(hrClsid)) {
                std::lock_guard<std::mutex> lock(impl_->stateMutex);
                impl_->snap.connection = ConnectionState::Faulted;
                impl_->snap.quality = DataQuality::Unknown;
                impl_->snap.lastError = ErrorInfo::make(
                    ErrorCategory::CapabilityUnsupported, "S300", "connect",
                    "未检测到已注册的 XRAYWorXBaseCOM x64 COM 组件（禁止回退为模拟）",
                    static_cast<int>(hrClsid), true,
                    "请由部署安装程序核对 X-COM 版本并完成 COM 注册（H03）");
                return CommandResult::failed(impl_->snap.lastError);
            }
            HRESULT hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER | CLSCTX_LOCAL_SERVER,
                                          IID_IDispatch,
                                          reinterpret_cast<void **>(&impl_->comLoader));
            if (FAILED(hr) || !impl_->comLoader) {
                std::lock_guard<std::mutex> lock(impl_->stateMutex);
                impl_->snap.connection = ConnectionState::Faulted;
                impl_->snap.quality = DataQuality::Unknown;
                impl_->snap.lastError = ErrorInfo::make(
                    ErrorCategory::Transport, "S300", "CoCreateInstance",
                    "X-COM TubeLoaderCOM 实例化失败（可能存在 32/64 位数不匹配或依赖缺失）",
                    static_cast<int>(hr), true);
                return CommandResult::failed(impl_->snap.lastError);
            }
            // Real hardware baseline requires explicit H03 PLC/type-library confirmation
            // before energizing any physical tube.
            impl_->releaseComObjects();
            std::lock_guard<std::mutex> lock(impl_->stateMutex);
            impl_->snap.connection = ConnectionState::Disconnected;
            impl_->snap.quality = DataQuality::Unknown;
            impl_->snap.lastError = ErrorInfo::make(
                ErrorCategory::CapabilityUnsupported, "S300", "connect",
                "H03 实机型号与 DISPID 类型库基线尚未签字确认，已阻止真实源启用",
                0, true);
            return CommandResult::rejected(impl_->snap.lastError);
#else
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::CapabilityUnsupported, "S300", "connect",
                "X-COM 仅支持 Windows 平台"));
#endif
        }

        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        impl_->snap.connection = ConnectionState::Connected;
        impl_->snap.quality = DataQuality::Fresh;
        impl_->snap.updatedAt = SteadyClock::now();
        impl_->snap.hasReadAccess = true;
        impl_->snap.hasReadWriteAccess = true;
        impl_->snap.startupCompleted = false; // Must run explicit StartUp before X-Ray ON!
        impl_->snap.vacuumOk = true;
        impl_->snap.sourceInterlockOk = true;
        impl_->snap.demandKv = 100.0;
        impl_->snap.actualKv = 0.0;
        impl_->snap.demandMicroAmp = 100.0;
        impl_->snap.actualMicroAmp = 0.0;
        impl_->snap.xrayCommandedOn = false;
        impl_->snap.xrayActualOn = false;
        impl_->snap.xrayReady = false;
        impl_->snap.commandState = SourceCommandState::OK;
        impl_->snap.lastError = ErrorInfo::none();
        return CommandResult::success();
    });
}

CommandResult S300XComSource::disconnect() {
    return impl_->dispatchSync([this]() -> CommandResult {
#ifdef _WIN32
        impl_->releaseComObjects();
#endif
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        impl_->snap.connection = ConnectionState::Disconnected;
        impl_->snap.quality = DataQuality::Unknown;
        impl_->snap.xrayCommandedOn = false;
        impl_->snap.xrayActualOn = std::nullopt;
        impl_->snap.xrayReady = false;
        return CommandResult::success();
    });
}

CommandResult S300XComSource::configure(double kv, double microAmp,
                                        const CommandRequest &req) {
    return impl_->dispatchSync([this, kv, microAmp, req]() -> CommandResult {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->snap.connection != ConnectionState::Connected) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, "S300", "configure",
                                "S300 未连接"),
                req.commandId);
        }
        if (impl_->staleOverride) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::StaleSnapshot, "S300", "configure",
                                "S300 状态快照已过期"),
                req.commandId);
        }
        if (!impl_->snap.hasReadWriteAccess) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::PermissionDenied, "S300", "configure",
                                "X-COM HasReadWriteAccess 为 false，拒绝写入设定值"),
                req.commandId);
        }
        const auto &lim = impl_->snap.capabilities.focusLimits.front();
        const double watts = kv * (microAmp / 1000.0);
        if (kv < lim.minKv || kv > lim.maxKv ||
            microAmp < lim.minMicroAmp || microAmp > lim.maxMicroAmp ||
            watts > lim.maxPowerWatts + 1e-6) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::InvalidArgument, "S300", "configure",
                                "S300 电压/电流或靶功率超出允许包络"),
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

CommandResult S300XComSource::selectFocus(FocalSpot spot,
                                          const CommandRequest &req) {
    if (spot != FocalSpot::Small) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "S300",
                            "selectFocus", "S300 微焦点源不支持 S600 大小焦点档位切换"),
            req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult S300XComSource::prepare(const CommandRequest &req) {
    return runMaintenance(SourceMaintenanceKind::StartUp, req);
}

CommandResult S300XComSource::runMaintenance(SourceMaintenanceKind kind,
                                             const CommandRequest &req) {
    return impl_->dispatchSync([this, kind, req]() -> CommandResult {
        {
            std::lock_guard<std::mutex> lock(impl_->stateMutex);
            if (!req.lease.valid() || !req.lease.allowXRay ||
                pairSource(req.lease.pair) != SourceId::S300) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::Interlock, "S300", "runMaintenance",
                                    "X-COM 准备/维护操作可能产生射线，必须持有活动源授权（REQ-04/T09）"),
                    req.commandId);
            }
            if (impl_->snap.connection != ConnectionState::Connected) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::NotReady, "S300", "runMaintenance",
                                    "S300 未连接"),
                    req.commandId);
            }
            if (!impl_->snap.hasReadWriteAccess) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::PermissionDenied, "S300", "runMaintenance",
                                    "缺少 X-COM 读写访问权（HasReadWriteAccess=false）"),
                    req.commandId);
            }
            if (impl_->snap.isLockingXray) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::HardwareFault, "S300", "runMaintenance",
                                    "S300 处于 Flashover IsLockingXray 锁定状态"),
                    req.commandId);
            }
            // Section 9.1: SmartRefresh warms up to +10 kV above demand voltage!
            if (kind == SourceMaintenanceKind::SmartRefresh &&
                impl_->snap.demandKv + 10.0 > impl_->opts.maxAllowedKv + 1e-6) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::InvalidArgument, "S300", "SmartRefresh",
                                    "SmartRefresh 需升压至设定值 +10 kV，超出管允许上限"),
                    req.commandId);
            }
            impl_->snap.commandState = SourceCommandState::Acknowledged;
            impl_->snap.progressPercent = 25;
            if (impl_->ackOnlyMode) {
                // T08: Acknowledged alone is NOT command completion — times out waiting for OK!
                impl_->snap.lastError = ErrorInfo::make(
                    ErrorCategory::Timeout, "S300", "CommandState",
                    "X-COM 命令仅停留在 Acknowledged，等待 OK 终态超时");
                return CommandResult::failed(impl_->snap.lastError, req.commandId);
            }
            impl_->snap.commandState = SourceCommandState::Busy;
            impl_->snap.progressPercent = 70;
        }

        if (impl_->opts.commandSettleMs > 0) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(impl_->opts.commandSettleMs));
        }

        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (kind == SourceMaintenanceKind::StartUp ||
            kind == SourceMaintenanceKind::SmartRefresh) {
            impl_->snap.startupCompleted = true;
        }
        impl_->snap.commandState = SourceCommandState::OK;
        impl_->snap.progressPercent = 100;
        impl_->snap.updatedAt = SteadyClock::now();
        impl_->snap.lastError = ErrorInfo::none();
        return CommandResult::success(req.commandId);
    });
}

CommandResult S300XComSource::requestXRayOn(const CommandRequest &req) {
    return impl_->dispatchSync([this, req]() -> CommandResult {
        {
            std::lock_guard<std::mutex> lock(impl_->stateMutex);
            if (!req.lease.valid() || !req.lease.allowXRay ||
                pairSource(req.lease.pair) != SourceId::S300) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::LeaseConflict, "S300", "requestXRayOn",
                                    "拒绝非授权 S300 出束请求"),
                    req.commandId);
            }
            if (impl_->snap.connection != ConnectionState::Connected) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::NotReady, "S300", "requestXRayOn",
                                    "S300 未连接"),
                    req.commandId);
            }
            if (impl_->staleOverride) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::StaleSnapshot, "S300", "requestXRayOn",
                                    "S300 状态快照已过期，禁止出束"),
                    req.commandId);
            }
            if (!impl_->snap.hasReadWriteAccess) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::PermissionDenied, "S300", "requestXRayOn",
                                    "S300 无 X-COM 读写控制权，禁止出束"),
                    req.commandId);
            }
            if (impl_->snap.isLockingXray || !impl_->snap.vacuumOk ||
                !impl_->snap.sourceInterlockOk) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::HardwareFault, "S300", "requestXRayOn",
                                    "S300 处于闪络锁定、真空异常或内部联锁断开"),
                    req.commandId);
            }
            if (!impl_->snap.startupCompleted) {
                // Section 9.1: StartUp MUST complete explicitly before X-Ray ON!
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::NotReady, "S300", "requestXRayOn",
                                    "S300 尚未完成 StartUp 启动预热，禁止直接出束"),
                    req.commandId);
            }
            impl_->snap.commandState = SourceCommandState::Acknowledged;
            if (impl_->ackOnlyMode) {
                impl_->snap.lastError = ErrorInfo::make(
                    ErrorCategory::Timeout, "S300", "requestXRayOn",
                    "X-COM XRayOn 仅返回 Acknowledged，等待实际出束与 XrayReady 超时");
                return CommandResult::failed(impl_->snap.lastError, req.commandId);
            }
            impl_->snap.xrayCommandedOn = true;
        }

        if (impl_->opts.commandSettleMs > 0) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(impl_->opts.commandSettleMs));
        }

        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->snap.isLockingXray) {
            return CommandResult::failed(
                ErrorInfo::make(ErrorCategory::HardwareFault, "S300", "requestXRayOn",
                                "升压期间发生闪络锁定"),
                req.commandId);
        }
        impl_->snap.xrayActualOn = true;
        impl_->snap.actualKv = impl_->snap.demandKv;
        impl_->snap.actualMicroAmp = impl_->snap.demandMicroAmp;
        impl_->snap.xrayReady = true;
        impl_->snap.commandState = SourceCommandState::OK;
        impl_->snap.updatedAt = SteadyClock::now();
        impl_->snap.lastError = ErrorInfo::none();
        return CommandResult::success(req.commandId);
    });
}

CommandResult S300XComSource::requestXRayOff(std::uint64_t commandId) {
    return impl_->dispatchSync([this, commandId]() -> CommandResult {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        impl_->snap.xrayCommandedOn = false;
        impl_->snap.xrayReady = false;
        impl_->snap.actualKv = 0.0;
        impl_->snap.actualMicroAmp = 0.0;
        impl_->snap.updatedAt = SteadyClock::now();
        if (impl_->unknownOffFeedback || !impl_->snap.hasReadAccess) {
            impl_->snap.xrayActualOn = std::nullopt;
            impl_->snap.quality = DataQuality::Unknown;
            impl_->snap.lastError = ErrorInfo::make(
                ErrorCategory::Unknown, "S300", "requestXRayOff",
                "已发送关束请求，但 X-COM MonitorValue 实际关束反馈不可用",
                0, true);
            return CommandResult::failed(impl_->snap.lastError, commandId);
        }
        impl_->snap.xrayActualOn = false;
        impl_->snap.commandState = SourceCommandState::OK;
        return CommandResult::success(commandId);
    });
}

CommandResult S300XComSource::resetFault(const CommandRequest &req) {
    return impl_->dispatchSync([this, req]() -> CommandResult {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->snap.isLockingXray) {
            return CommandResult::failed(
                ErrorInfo::make(ErrorCategory::HardwareFault, "S300", "resetFault",
                                "PLC 闪络恢复尚未完成（IsLockingXray 仍为 true），不能清除故障"),
                req.commandId);
        }
        if (impl_->unknownOffFeedback) {
            return CommandResult::failed(
                ErrorInfo::make(ErrorCategory::NotReady, "S300", "resetFault",
                                "S300 实际关束反馈仍不可用，无法复位故障（T04）"),
                req.commandId);
        }
        impl_->staleOverride = false;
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

void S300XComSource::injectFlashover(bool lockXray) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    ++impl_->snap.flashoverCount;
    impl_->snap.isLockingXray = lockXray;
    impl_->snap.xrayReady = false;
    impl_->snap.xrayCommandedOn = false;
    impl_->snap.xrayActualOn = false;
    impl_->snap.actualKv = 0.0;
    impl_->snap.actualMicroAmp = 0.0;
    impl_->snap.commandState = SourceCommandState::Error;
    impl_->snap.lastError = ErrorInfo::make(
        ErrorCategory::HardwareFault, "S300", "Flashover",
        "检测到射线管内部闪络（Flashover），XrayReady 已关闭且出束已锁定",
        1001, true);
    impl_->snap.updatedAt = SteadyClock::now();
}

void S300XComSource::clearFlashoverLock() {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->snap.isLockingXray = false;
    impl_->snap.updatedAt = SteadyClock::now();
}

void S300XComSource::injectXrayReadyDrop() {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->snap.xrayReady = false;
    impl_->snap.lastError = ErrorInfo::make(
        ErrorCategory::NotReady, "S300", "XrayReady",
        "扫描期间 XrayReady 变为 false，有效采集门立即关闭");
    impl_->snap.updatedAt = SteadyClock::now();
}

void S300XComSource::injectUnconfirmedXRayOff(bool unknownFeedback) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->unknownOffFeedback = unknownFeedback;
}

void S300XComSource::injectAccessRights(bool readAccess, bool writeAccess) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->snap.hasReadAccess = readAccess;
    impl_->snap.hasReadWriteAccess = writeAccess;
    if (!readAccess) {
        impl_->snap.quality = DataQuality::Unknown;
    }
}

void S300XComSource::injectCommandAcknowledgeOnly(bool ackOnly) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->ackOnlyMode = ackOnly;
}

void S300XComSource::injectStaleState(bool stale) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->staleOverride = stale;
}

void S300XComSource::injectUnauthorizedEmissionForTest(bool rogueOn) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->snap.xrayActualOn = rogueOn;
    impl_->snap.updatedAt = SteadyClock::now();
}

} // namespace ct::acq
