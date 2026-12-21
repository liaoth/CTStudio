#include "S300XComSource.h"

#include <xrayworx/Source.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <mutex>
#include <regex>
#include <sstream>

namespace ct::acq {
namespace {

ErrorInfo mapXRayWorXError(const xrayworx::Result &res) {
    if (res) return ErrorInfo::none();
    ErrorCategory cat = ErrorCategory::Unknown;
    bool field = false;
    switch (res.code) {
    case xrayworx::ErrorCode::InvalidArgument:
        cat = ErrorCategory::InvalidArgument;
        break;
    case xrayworx::ErrorCode::InvalidState:
    case xrayworx::ErrorCode::Disconnected:
        cat = ErrorCategory::NotReady;
        break;
    case xrayworx::ErrorCode::Unsupported:
    case xrayworx::ErrorCode::SdkUnavailable:
        cat = ErrorCategory::CapabilityUnsupported;
        field = true;
        break;
    case xrayworx::ErrorCode::PermissionDenied:
        cat = ErrorCategory::PermissionDenied;
        break;
    case xrayworx::ErrorCode::Busy:
        cat = ErrorCategory::Busy;
        break;
    case xrayworx::ErrorCode::Timeout:
        cat = ErrorCategory::Timeout;
        break;
    case xrayworx::ErrorCode::Canceled:
        cat = ErrorCategory::Canceled;
        break;
    case xrayworx::ErrorCode::Interlock:
        cat = ErrorCategory::Interlock;
        field = true;
        break;
    case xrayworx::ErrorCode::FlashoverLocked:
    case xrayworx::ErrorCode::SdkError:
    case xrayworx::ErrorCode::InternalError:
        cat = ErrorCategory::HardwareFault;
        field = true;
        break;
    case xrayworx::ErrorCode::StaleState:
        cat = ErrorCategory::StaleSnapshot;
        break;
    case xrayworx::ErrorCode::None:
        return ErrorInfo::none();
    }
    return ErrorInfo::make(cat, "S300", res.operation, res.message, res.nativeCode, field);
}

SourceCommandState mapCommandState(xrayworx::CommandState st) {
    switch (st) {
    case xrayworx::CommandState::Ok: return SourceCommandState::OK;
    case xrayworx::CommandState::Acknowledged: return SourceCommandState::Acknowledged;
    case xrayworx::CommandState::Busy: return SourceCommandState::Busy;
    case xrayworx::CommandState::Warning: return SourceCommandState::Warning;
    case xrayworx::CommandState::Error: return SourceCommandState::Error;
    }
    return SourceCommandState::Error;
}

xrayworx::AutoFunction mapMaintenanceKind(SourceMaintenanceKind kind) {
    switch (kind) {
    case SourceMaintenanceKind::StartUp: return xrayworx::AutoFunction::StartUp;
    case SourceMaintenanceKind::Refresh: return xrayworx::AutoFunction::Refresh;
    case SourceMaintenanceKind::SmartRefresh: return xrayworx::AutoFunction::SmartRefresh;
    case SourceMaintenanceKind::FilamentAdjust: return xrayworx::AutoFunction::FilamentAdjust;
    case SourceMaintenanceKind::CenterActive: return xrayworx::AutoFunction::CenterActive;
    case SourceMaintenanceKind::CenterAll: return xrayworx::AutoFunction::CenterAll;
    }
    return xrayworx::AutoFunction::StartUp;
}

SourceMaintenanceKind mapMaintenanceKindBack(xrayworx::AutoFunction kind) {
    switch (kind) {
    case xrayworx::AutoFunction::StartUp: return SourceMaintenanceKind::StartUp;
    case xrayworx::AutoFunction::Refresh: return SourceMaintenanceKind::Refresh;
    case xrayworx::AutoFunction::SmartRefresh: return SourceMaintenanceKind::SmartRefresh;
    case xrayworx::AutoFunction::FilamentAdjust: return SourceMaintenanceKind::FilamentAdjust;
    case xrayworx::AutoFunction::CenterActive: return SourceMaintenanceKind::CenterActive;
    case xrayworx::AutoFunction::CenterAll: return SourceMaintenanceKind::CenterAll;
    }
    return SourceMaintenanceKind::StartUp;
}

xrayworx::OutControlMode mapOutControlMode(SourceOutControlMode mode) {
    switch (mode) {
    case SourceOutControlMode::EmissionCurrent: return xrayworx::OutControlMode::EmissionCurrent;
    case SourceOutControlMode::TargetCurrent: return xrayworx::OutControlMode::TargetCurrent;
    case SourceOutControlMode::TargetPower: return xrayworx::OutControlMode::TargetPower;
    case SourceOutControlMode::None: return xrayworx::OutControlMode::None;
    }
    return xrayworx::OutControlMode::TargetCurrent;
}

SourceOutControlMode mapOutControlModeBack(xrayworx::OutControlMode mode) {
    switch (mode) {
    case xrayworx::OutControlMode::EmissionCurrent: return SourceOutControlMode::EmissionCurrent;
    case xrayworx::OutControlMode::TargetCurrent: return SourceOutControlMode::TargetCurrent;
    case xrayworx::OutControlMode::TargetPower: return SourceOutControlMode::TargetPower;
    case xrayworx::OutControlMode::None: return SourceOutControlMode::None;
    }
    return SourceOutControlMode::TargetCurrent;
}

SourceTubeState mapTubeState(xrayworx::TubeState s) {
    switch (s) {
    case xrayworx::TubeState::NotConnected: return SourceTubeState::NotConnected;
    case xrayworx::TubeState::Init: return SourceTubeState::Init;
    case xrayworx::TubeState::WaitingForHardware: return SourceTubeState::WaitingForHardware;
    case xrayworx::TubeState::PreOperational: return SourceTubeState::PreOperational;
    case xrayworx::TubeState::Operational: return SourceTubeState::Operational;
    case xrayworx::TubeState::ProcessingAutoFunc: return SourceTubeState::ProcessingAutoFunc;
    case xrayworx::TubeState::LimitedOpNoFilAdj: return SourceTubeState::LimitedOpNoFilAdj;
    case xrayworx::TubeState::LimitedOpFilAdj: return SourceTubeState::LimitedOpFilAdj;
    case xrayworx::TubeState::WaitingForCentering: return SourceTubeState::WaitingForCentering;
    case xrayworx::TubeState::WaitingForStartUp: return SourceTubeState::WaitingForStartUp;
    case xrayworx::TubeState::Error: return SourceTubeState::Error;
    }
    return SourceTubeState::Error;
}

SourceAccessState mapAccessState(xrayworx::AccessState s) {
    switch (s) {
    case xrayworx::AccessState::NotSupported: return SourceAccessState::NotSupported;
    case xrayworx::AccessState::Denied: return SourceAccessState::Denied;
    case xrayworx::AccessState::ReadOnly: return SourceAccessState::ReadOnly;
    case xrayworx::AccessState::ReadWrite: return SourceAccessState::ReadWrite;
    }
    return SourceAccessState::Denied;
}

SourceActionInfo mapActionInfo(xrayworx::ActionInfo a) {
    switch (a) {
    case xrayworx::ActionInfo::Ok: return SourceActionInfo::Ok;
    case xrayworx::ActionInfo::Recommended: return SourceActionInfo::Recommended;
    case xrayworx::ActionInfo::Required: return SourceActionInfo::Required;
    }
    return SourceActionInfo::Ok;
}

#ifdef _WIN32
std::wstring utf8ToWide(const std::string &utf8) {
    if (utf8.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                        static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        out.data(), len);
    return out;
}

std::string wideToUtf8(const std::wstring &w) {
    if (w.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(),
                                        static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<std::size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), len, nullptr, nullptr);
    return out;
}

bool readRegistryDefaultString(HKEY root, const std::wstring &subKey, std::string &outValue) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD bytes = 0;
    bool ok = false;
    if (RegQueryValueExW(key, nullptr, nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && bytes >= sizeof(wchar_t)) {
        std::wstring buf(bytes / sizeof(wchar_t), L'\0');
        if (RegQueryValueExW(key, nullptr, nullptr, &type,
                             reinterpret_cast<LPBYTE>(buf.data()), &bytes) == ERROR_SUCCESS) {
            while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
            outValue = wideToUtf8(buf);
            ok = !outValue.empty();
        }
    }
    RegCloseKey(key);
    return ok;
}
#endif

std::shared_ptr<xrayworx::Source> buildSourceInstance(
    const S300XComOptions &opts,
    std::shared_ptr<xrayworx::SimulatedControl> &outSimControl) {
    outSimControl.reset();
    if (opts.useRealCom) {
        return std::make_shared<xrayworx::Source>(xrayworx::makeComBackend());
    }
    xrayworx::SimulatedOptions sim{};
    sim.serialNumber = opts.expectedSerial;
    sim.ipAddress = opts.plcIpAddress.empty() ? "127.0.0.1" : opts.plcIpAddress;
    sim.minKv = 20.0;
    sim.maxKv = opts.maxAllowedKv;
    sim.minCurrentMicroAmp = 5.0;
    sim.maxCurrentMicroAmp = opts.maxAllowedMicroAmp;
    sim.maxPowerWatts = opts.maxPowerWatts;
    sim.commandSettleMs = opts.commandSettleMs;
    return std::make_shared<xrayworx::Source>(
        xrayworx::makeSimulatedBackend(sim, &outSimControl));
}

} // namespace

struct S300XComSource::Impl {
    mutable std::mutex mutex;
    S300XComOptions opts;
    std::shared_ptr<xrayworx::SimulatedControl> simControl;
    std::shared_ptr<xrayworx::Source> source;
    bool connectInFlight = false;
    std::atomic<bool> ackOnlyInjected{false};
    std::function<void()> xrayOffHookForTest;
    BeamAdmissionExecutor beamAdmissionExecutor;
    std::atomic<std::uint64_t> xrayOnRequestCount{0};
    std::function<void(SourceSnapshot &)> snapshotOverrideForTest;

    explicit Impl(S300XComOptions options) : opts(std::move(options)) {
        source = buildSourceInstance(opts, simControl);
    }

    ~Impl() {
        std::shared_ptr<xrayworx::Source> src;
        {
            std::lock_guard<std::mutex> lock(mutex);
            src = std::move(source);
            simControl.reset();
        }
        if (src) {
            (void)src->requestXRayOff().get();
            (void)src->disconnect().get();
        }
    }

    std::pair<std::shared_ptr<xrayworx::Source>, S300XComOptions> acquire() const {
        std::lock_guard<std::mutex> lock(mutex);
        return {source, opts};
    }

    void syncIfConnected() {
        auto [src, _] = acquire();
        if (src && src->snapshot().state != xrayworx::State::Disconnected) {
            (void)src->query().get();
        }
    }
};

S300XComSource::S300XComSource(S300XComOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

S300XComSource::~S300XComSource() = default;

std::filesystem::path S300XComSource::detectLocalXComInstallDir() {
    const std::filesystem::path candidates[] = {
        std::filesystem::path(L"C:\\Program Files\\X-COM"),
        std::filesystem::path(L"C:\\Program Files (x86)\\X-COM"),
    };
    for (const auto &dir : candidates) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(dir / L"ErrorCodes" / L"ErrorCodes.csv", ec)) {
            return dir;
        }
    }
    return {};
}

std::string S300XComSource::detectLocalXComDefaultIp() {
    const std::filesystem::path candidates[] = {
        std::filesystem::path(L"C:\\Program Files\\X-COM\\Config\\XBaseConfig.xml"),
        std::filesystem::path(L"C:\\Program Files (x86)\\X-COM\\Config\\XBaseConfig.xml"),
    };
    static const std::regex kIpTag(R"(<IpAdd?ress>\s*([^<\s]+)\s*</IpAdd?ress>)",
                                   std::regex::icase);
    for (const auto &cfg : candidates) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(cfg, ec)) continue;
        std::ifstream ifs(cfg);
        if (!ifs) continue;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const std::string content = oss.str();
        std::smatch m;
        if (std::regex_search(content, m, kIpTag) && m.size() >= 2) {
            return m[1].str();
        }
    }
    return {};
}

S300DiagnosticReport S300XComSource::diagnoseOptions(const S300XComOptions &options) {
    S300DiagnosticReport report;
    report.comBackendCompiled = xrayworx::isComBackendAvailable();
    report.detectedDefaultIp = detectLocalXComDefaultIp();

    report.items.push_back({
        "COM 后端编译",
        report.comBackendCompiled,
        report.comBackendCompiled
            ? "已使用真实 X-COM TypeLib 编译 XRayWorX::Core（ComBackend.cpp 已启用）"
            : "构建时未配置 XRAYWORX_SDK_ROOT，当前仅包含占位后端（ComUnavailable）"
    });

    if (!options.useRealCom) {
        report.items.push_back({
            "后端模式",
            true,
            "当前为模拟 PLC 后端（未启用真实 X-COM 硬件）"
        });
        report.ready = true;
        return report;
    }

    bool progIdOk = false;
    std::string clsidStr;
    if (!options.inprocServerDll.empty()) {
        std::error_code ec;
        progIdOk = std::filesystem::is_regular_file(options.inprocServerDll, ec);
        report.items.push_back({
            "进程内 COM 服务器 DLL",
            progIdOk,
            progIdOk ? options.inprocServerDll.string()
                     : "未找到指定的进程内 COM DLL：" + options.inprocServerDll.string()
        });
    } else {
#ifdef _WIN32
        const std::wstring progKey = utf8ToWide(options.comProgId) + L"\\CLSID";
        if (readRegistryDefaultString(HKEY_CLASSES_ROOT, progKey, clsidStr)) {
            report.registeredClsid = clsidStr;
            std::string inprocServer;
            const std::wstring inprocKey = L"CLSID\\" + utf8ToWide(clsidStr) + L"\\InprocServer32";
            const bool hasInproc =
                readRegistryDefaultString(HKEY_CLASSES_ROOT, inprocKey, inprocServer);
            progIdOk = hasInproc;
            report.items.push_back({
                "COM ProgID 注册",
                progIdOk,
                progIdOk ? ("已注册 " + options.comProgId + " -> " + clsidStr + " (" + inprocServer + ")")
                         : (options.comProgId + " -> " + clsidStr + "（缺少 InprocServer32 项）")
            });
        } else {
            report.items.push_back({
                "COM ProgID 注册",
                false,
                "HKCR 中未找到 ProgID 注册：" + options.comProgId
            });
        }
#else
        report.items.push_back({
            "COM ProgID 注册",
            false,
            "真实 X-COM 后端需要 Windows COM 环境"
        });
#endif
    }
    report.progIdRegistered = progIdOk;

    std::error_code ec;
    const std::filesystem::path xcomDll(L"C:\\Program Files\\X-COM\\XRAYWorXBaseCOM.dll");
    const bool xcomInstalled = std::filesystem::is_regular_file(xcomDll, ec);
    report.items.push_back({
        "X-COM 厂商运行时",
        xcomInstalled || !options.inprocServerDll.empty(),
        xcomInstalled ? "已检测到 C:\\Program Files\\X-COM\\XRAYWorXBaseCOM.dll"
                      : "默认目录未检测到 C:\\Program Files\\X-COM\\XRAYWorXBaseCOM.dll"
    });

    const std::string effectiveIp =
        !options.plcIpAddress.empty() ? options.plcIpAddress : report.detectedDefaultIp;
    const bool ipOk = !effectiveIp.empty();
    report.items.push_back({
        "PLC IP 地址",
        ipOk,
        !options.plcIpAddress.empty()
            ? ("已配置：" + options.plcIpAddress)
            : (ipOk ? ("将使用本机 X-COM 默认 IP：" + report.detectedDefaultIp)
                    : "未指定（连接时将读取 ITubeLoaderCOM::DefaultIpAddress）")
    });

    bool pathsOk = true;
    auto checkOptionalDir = [&](const char *label, const std::filesystem::path &p) {
        if (p.empty()) return;
        std::error_code pec;
        const bool exists = std::filesystem::exists(p, pec);
        if (!exists) pathsOk = false;
        report.items.push_back({
            label,
            exists,
            exists ? p.string() : ("路径不存在：" + p.string())
        });
    };
    checkOptionalDir("默认数据目录", options.defaultDataPath);
    checkOptionalDir("应用数据目录", options.appDataPath);
    checkOptionalDir("用户数据目录", options.userDataPath);

    report.items.push_back({
        "安全联锁门禁 (R01)",
        true,
        options.allowTubeInterlockWithoutSafetyIo
            ? "已显式启用本体 PLC 硬件联锁放行（仍强制校验本体联锁/真空/冷却及人工二次确认）"
            : "默认严格 R01：未接实机 SafetyIO 前仅允许只读遥测与通信调试"
    });

    report.ready = report.comBackendCompiled && report.progIdRegistered && pathsOk;
    return report;
}

S300XComOptions S300XComSource::currentOptions() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->opts;
}

CommandResult S300XComSource::updateOptions(S300XComOptions options) {
    if (options.comProgId.empty()) {
        options.comProgId = "XRAYWorXBaseCOM.TubeLoaderCOM";
    }
    if (options.maxAllowedKv <= 0.0 || options.maxAllowedMicroAmp <= 0.0 ||
        options.maxPowerWatts <= 0.0) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::InvalidArgument, "S300", "updateOptions",
            "S300 包络上限参数（kV / µA / W）必须为正数"));
    }
    options.connectTimeoutMs = std::clamp(options.connectTimeoutMs, 1000, 300000);
    options.commandTimeoutMs = std::clamp(options.commandTimeoutMs, 500, 120000);
    options.maintenanceTimeoutMs = std::clamp(options.maintenanceTimeoutMs, 1000, 3600000);

    std::shared_ptr<xrayworx::Source> oldSource;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->connectInFlight ||
            (impl_->source &&
             impl_->source->snapshot().state != xrayworx::State::Disconnected)) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::Busy, "S300", "updateOptions",
                "请先断开 S300 射线源连接，再修改部署配置"));
        }
        oldSource = std::move(impl_->source);
        impl_->opts = std::move(options);
        impl_->source = buildSourceInstance(impl_->opts, impl_->simControl);
    }
    oldSource.reset();
    return CommandResult::success();
}

SourceSnapshot S300XComSource::snapshot() const {
    auto [src, opts] = impl_->acquire();
    const auto raw = src ? src->snapshot() : xrayworx::Snapshot{};
    SourceSnapshot snap;
    snap.identity.logicalId = "S300";
    snap.identity.vendor = "X-RAY WorX";
    snap.identity.model = "XWT-300-CT (X-COM)";
    // Never fabricate a serial number from expectedSerial when real COM reports empty.
    snap.identity.serialNumber =
        opts.useRealCom ? raw.device.serialNumber : opts.expectedSerial;
    if (!raw.device.baseVersion.empty() || !raw.device.plcVersion.empty()) {
        snap.identity.sdkOrFirmwareVersion =
            raw.device.baseVersion + " / " + raw.device.plcVersion;
    } else {
        snap.identity.sdkOrFirmwareVersion =
            opts.useRealCom ? "X-COM-Unconnected" : "X-SIM-1.7.4 / PLC-1.17.2";
    }
    snap.identity.simulated = !opts.useRealCom;
    snap.identity.hardwareConfirmed =
        !opts.useRealCom || (raw.telemetry.isInitialized && !raw.device.serialNumber.empty());

    switch (raw.state) {
    case xrayworx::State::Disconnected:
        snap.connection = ConnectionState::Disconnected;
        snap.quality = DataQuality::Unknown;
        break;
    case xrayworx::State::Connecting:
        snap.connection = ConnectionState::Connecting;
        snap.quality = DataQuality::Unknown;
        break;
    case xrayworx::State::Ready:
    case xrayworx::State::Maintenance:
    case xrayworx::State::Emitting:
        snap.connection = ConnectionState::Connected;
        snap.quality = raw.telemetry.fresh ? DataQuality::Fresh
                                           : (raw.telemetry.hasReadAccess ? DataQuality::Stale
                                                                          : DataQuality::Unknown);
        break;
    case xrayworx::State::Faulted:
        snap.connection = raw.telemetry.isInitialized ? ConnectionState::Connected
                                                      : ConnectionState::Faulted;
        snap.quality = raw.telemetry.fresh ? DataQuality::Fresh
                                           : (raw.telemetry.hasReadAccess ? DataQuality::Stale
                                                                          : DataQuality::Unknown);
        break;
    }

    // Preserve real backend telemetry timestamp instead of overwriting with SteadyClock::now().
    snap.updatedAt = raw.telemetry.updatedAtMono;
    snap.capabilities.known =
        !opts.useRealCom || (snap.connection == ConnectionState::Connected);
    snap.capabilities.supportsFocusSelection = false;
    snap.capabilities.supportsStartup =
        !opts.useRealCom ? true : raw.device.supportsStartUp;
    snap.capabilities.supportsSmartRefresh =
        !opts.useRealCom ? true : raw.device.supportsSmartRefresh;
    snap.capabilities.supportsFilamentAdjust =
        !opts.useRealCom ? true : raw.device.supportsFilamentAdjust;
    snap.capabilities.supportsCenterActive =
        !opts.useRealCom ? true : raw.device.supportsCenterActive;
    snap.capabilities.supportsKeepOnBetweenProjections = true;
    snap.capabilities.supportsRefresh =
        !opts.useRealCom ? true : raw.device.supportsRefresh;
    snap.capabilities.supportsCenterAll =
        !opts.useRealCom ? true : raw.device.supportsCenterAll;
    snap.capabilities.configuredVacuum = raw.device.configuredVacuum;
    snap.capabilities.configuredCooling1 = raw.device.configuredCooling1;
    snap.capabilities.configuredCooling2 = raw.device.configuredCooling2;
    snap.capabilities.refreshLimitable = raw.device.limits.refreshLimitable;
    snap.capabilities.minPowerWatts = raw.device.limits.minPowerWatts;
    snap.capabilities.maxPowerWatts =
        raw.device.limits.maxPowerWatts > 0.0 ? raw.device.limits.maxPowerWatts
                                              : opts.maxPowerWatts;
    snap.capabilities.maxValidKv = raw.device.limits.maxValidKv;
    snap.capabilities.startUpLimitedKvMin = raw.device.limits.startUpLimitedKvMin;
    snap.capabilities.startUpLimitedKvMax = raw.device.limits.startUpLimitedKvMax;
    snap.capabilities.refreshLimitedKvMin = raw.device.limits.refreshLimitedKvMin;
    snap.capabilities.refreshLimitedKvMax = raw.device.limits.refreshLimitedKvMax;

    const double minKv = raw.device.limits.minKv > 0.0 ? raw.device.limits.minKv : 20.0;
    const double maxKv =
        raw.device.limits.maxKv > 0.0 ? raw.device.limits.maxKv : opts.maxAllowedKv;
    const double minUa =
        raw.device.limits.minCurrentMicroAmp > 0.0 ? raw.device.limits.minCurrentMicroAmp : 5.0;
    const double maxUa = raw.device.limits.maxCurrentMicroAmp > 0.0
                             ? raw.device.limits.maxCurrentMicroAmp
                             : opts.maxAllowedMicroAmp;
    const double maxW = snap.capabilities.maxPowerWatts;
    snap.capabilities.focusLimits.push_back(
        {FocalSpot::Small, minKv, maxKv, minUa, maxUa, maxW});

    snap.hasReadAccess = raw.telemetry.hasReadAccess;
    snap.hasReadWriteAccess = raw.telemetry.hasReadWriteAccess;
    snap.demandKv = raw.telemetry.demandKv;
    snap.actualKv = raw.telemetry.actualKv;
    snap.demandMicroAmp = raw.telemetry.demandCurrentMicroAmp;
    snap.actualMicroAmp = raw.telemetry.actualCurrentMicroAmp;
    snap.xrayCommandedOn = raw.telemetry.xrayCommandedOn;
    snap.xrayActualOn = raw.telemetry.xrayActualOn;
    snap.xrayReady = raw.telemetry.xrayReady;
    snap.startupCompleted = raw.telemetry.startupCompleted;
    snap.vacuumOk = raw.telemetry.vacuumOk;
    snap.sourceInterlockOk = raw.telemetry.interlockOk;
    snap.isLockingXray = raw.telemetry.isLockingXray;
    snap.flashoverCount = raw.telemetry.flashoverCount;
    snap.commandState = mapCommandState(raw.telemetry.lastCommandState);
    snap.progressPercent = static_cast<int>(std::lround(raw.maintenance.progressPercent));
    snap.lastError = mapXRayWorXError(raw.lastError);

    snap.ipAddress = !raw.device.ipAddress.empty() ? raw.device.ipAddress : opts.plcIpAddress;
    snap.baseVersion = raw.device.baseVersion;
    snap.plcVersion = raw.device.plcVersion;
    snap.dateOfManufacture = raw.device.dateOfManufacture;
    snap.dateOfInstallation = raw.device.dateOfInstallation;

    snap.tubeState = mapTubeState(raw.telemetry.tubeState);
    snap.activeControlMode = mapOutControlModeBack(raw.telemetry.activeControlMode);
    snap.hvAccess = mapAccessState(raw.telemetry.hvAccess);
    snap.currentAccess = mapAccessState(raw.telemetry.currentAccess);
    snap.xrayOnAccess = mapAccessState(raw.telemetry.xrayOnAccess);
    snap.xrayOffAccess = mapAccessState(raw.telemetry.xrayOffAccess);

    snap.plcDemandKv = raw.telemetry.plcDemandKv;
    snap.plcDemandMicroAmp = raw.telemetry.plcDemandCurrentMicroAmp;
    snap.demandPowerWatts = raw.telemetry.demandPowerWatts;
    snap.actualPowerWatts = raw.telemetry.actualPowerWatts;
    snap.hvStable = raw.telemetry.hvStable;
    snap.currentStable = raw.telemetry.currentStable;
    snap.xrayReadyWithoutAutoFunc = raw.telemetry.xrayReadyWithoutAutoFunc;

    snap.vacuumValue = raw.telemetry.vacuumValue;
    snap.cooling1Ok = raw.telemetry.cooling1Ok;
    snap.cooling2Ok = raw.telemetry.cooling2Ok;
    snap.statusWord = raw.telemetry.statusWord;

    snap.startUpAction = mapActionInfo(raw.telemetry.startUpAction);
    snap.refreshAction = mapActionInfo(raw.telemetry.refreshAction);
    snap.filamentAdjustAction = mapActionInfo(raw.telemetry.filamentAdjustAction);
    snap.centerActiveAction = mapActionInfo(raw.telemetry.centerActiveAction);

    snap.maintenanceActive = raw.maintenance.active;
    snap.activeMaintenanceKind = mapMaintenanceKindBack(raw.maintenance.kind);
    snap.maintenanceErrorMessage = raw.maintenance.errorMessage;
    snap.allowTubeInterlockWithoutSafetyIo = opts.allowTubeInterlockWithoutSafetyIo;
    std::function<void(SourceSnapshot &)> overrideHook;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        overrideHook = impl_->snapshotOverrideForTest;
    }
    if (overrideHook) {
        overrideHook(snap);
    }
    return snap;
}

CommandResult S300XComSource::connect() {
    std::shared_ptr<xrayworx::Source> src;
    S300XComOptions opts;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->connectInFlight) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::Busy, "S300", "connect",
                "S300 射线源正在连接中，请稍候"));
        }
        impl_->connectInFlight = true;
        src = impl_->source;
        opts = impl_->opts;
    }
    struct ConnectGuard {
        std::mutex &m;
        bool &flag;
        ~ConnectGuard() {
            std::lock_guard<std::mutex> lk(m);
            flag = false;
        }
    } guard{impl_->mutex, impl_->connectInFlight};
    if (opts.useRealCom && opts.plcIpAddress.empty() &&
        opts.defaultDataPath.empty() && opts.inprocServerDll.empty()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::InvalidArgument, "S300", "connect",
            "真实 X-COM 模式必须显式配置 PLC IP 地址或 X-COM 数据目录，拒绝隐式连接真实射线源"));
    }
    xrayworx::ConnectionOptions conn;
    conn.comProgId = opts.comProgId;
    conn.plcIpAddress = opts.plcIpAddress;
    conn.defaultDataPath = opts.defaultDataPath;
    conn.appDataPath = opts.appDataPath;
    conn.userDataPath = opts.userDataPath;
    if (opts.useRealCom && opts.inprocServerDll.empty()) {
        if (conn.defaultDataPath.empty()) {
            conn.defaultDataPath = detectLocalXComInstallDir();
        }
        if (!conn.defaultDataPath.empty() &&
            (conn.appDataPath.empty() || conn.userDataPath.empty())) {
            std::filesystem::path localBase;
#ifdef _WIN32
            wchar_t ladBuf[MAX_PATH * 2]{};
            const DWORD ladLen = GetEnvironmentVariableW(
                L"LOCALAPPDATA", ladBuf, static_cast<DWORD>(std::size(ladBuf)));
            if (ladLen > 0 && ladLen < std::size(ladBuf)) {
                localBase = std::filesystem::path(ladBuf) / L"CTStudio" / L"CTStudio";
            }
#endif
            if (localBase.empty()) {
                std::error_code tec;
                localBase = std::filesystem::temp_directory_path(tec) / L"CTStudio";
            }
            if (conn.appDataPath.empty()) {
                conn.appDataPath = localBase / L"xrayworx-appdata";
            }
            if (conn.userDataPath.empty()) {
                conn.userDataPath = localBase / L"xrayworx-userdata";
            }
            std::error_code ec;
            std::filesystem::create_directories(conn.appDataPath, ec);
            std::filesystem::create_directories(conn.userDataPath, ec);
        }
    }
    conn.keepDefaultLogging = opts.keepDefaultLogging;
    conn.inprocServerDll = opts.inprocServerDll;
    conn.connectTimeout = std::chrono::milliseconds(std::max(100, opts.connectTimeoutMs));
    conn.commandTimeout = std::chrono::milliseconds(std::max(100, opts.commandTimeoutMs));
    conn.maintenanceTimeout =
        std::chrono::milliseconds(std::max(100, opts.maintenanceTimeoutMs));

    const auto res = src->connect(std::move(conn)).get();
    if (!res) {
        return CommandResult::failed(mapXRayWorXError(res));
    }
    return CommandResult::success();
}

CommandResult S300XComSource::disconnect() {
    auto [src, _] = impl_->acquire();
    const auto res = src->disconnect().get();
    if (!res) {
        return CommandResult::failed(mapXRayWorXError(res));
    }
    return CommandResult::success();
}

CommandResult S300XComSource::query() {
    auto [src, _] = impl_->acquire();
    const auto res = src->query().get();
    if (!res) {
        return CommandResult::failed(mapXRayWorXError(res));
    }
    return CommandResult::success();
}

CommandResult S300XComSource::configure(double kv, double microAmp,
                                       const CommandRequest &req) {
    const auto snap = snapshot();
    // Respect the tube's active XrayOutControl mode first; if TargetPower is active
    // or the preferred current channel lacks write access on this tube model, fall back
    // cleanly to a writable channel (while still failing PermissionDenied when HV is read-only).
    const double computedPowerW = (kv * microAmp) / 1000.0;

    SourceOutControlMode primary = snap.activeControlMode;
    if (primary == SourceOutControlMode::None) {
        primary = SourceOutControlMode::TargetCurrent;
    }
    auto tryMode = [&](SourceOutControlMode mode) -> CommandResult {
        if (mode == SourceOutControlMode::TargetPower) {
            return configureAdvanced(kv, microAmp, computedPowerW, mode, req);
        }
        return configureAdvanced(kv, microAmp, std::nullopt, mode, req);
    };

    auto res = tryMode(primary);
    if (res.ok() || res.error.category != ErrorCategory::PermissionDenied) {
        return res;
    }
    // If HV itself is not writable (true ReadOnly session), do not mask PermissionDenied.
    if (snap.hvAccess != SourceAccessState::ReadWrite) {
        return res;
    }
    for (const auto fallback : {SourceOutControlMode::TargetCurrent,
                                SourceOutControlMode::EmissionCurrent,
                                SourceOutControlMode::TargetPower}) {
        if (fallback == primary) continue;
        auto fb = tryMode(fallback);
        if (fb.ok()) return fb;
        if (fb.error.category != ErrorCategory::PermissionDenied) return fb;
    }
    return res;
}

CommandResult S300XComSource::configureAdvanced(double kv, double microAmp,
                                               std::optional<double> targetPowerWatts,
                                               SourceOutControlMode controlMode,
                                               const CommandRequest &req) {
    auto [src, _] = impl_->acquire();
    xrayworx::DemandParameters params;
    params.kv = kv;
    params.currentMicroAmp = microAmp;
    params.targetPowerWatts = targetPowerWatts;
    params.controlMode = mapOutControlMode(controlMode);
    const auto res = src->setParameters(params).get();
    if (!res) {
        return CommandResult::rejected(mapXRayWorXError(res), req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult S300XComSource::selectFocus(FocalSpot spot, const CommandRequest &req) {
    if (spot != FocalSpot::Small) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "S300", "selectFocus",
                            "S300 微焦点源不支持 S600 大小焦点档位切换"),
            req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult S300XComSource::prepare(const CommandRequest &req) {
    return runMaintenance(SourceMaintenanceKind::StartUp, req);
}

CommandResult S300XComSource::runMaintenance(SourceMaintenanceKind kind,
                                            const CommandRequest &req) {
    return runMaintenanceWithOptions(kind, std::nullopt, req);
}

CommandResult S300XComSource::runMaintenanceWithOptions(SourceMaintenanceKind kind,
                                                       std::optional<double> limitedKv,
                                                       const CommandRequest &req) {
    if (!req.lease.valid() || !req.lease.allowXRay ||
        pairSource(req.lease.pair) != SourceId::S300) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Interlock, "S300", "runMaintenance",
                            "X-COM 准备/维护操作可能产生射线，必须持有活动源授权（REQ-04/T09）"),
            req.commandId);
    }

    auto [src, opts] = impl_->acquire();
    xrayworx::MaintenanceOptions mo;
    mo.kind = mapMaintenanceKind(kind);
    mo.limitedKv = limitedKv;
    if (impl_->ackOnlyInjected.load()) {
        mo.timeout = std::chrono::milliseconds(40);
        mo.noTimeout = false;
    } else {
        // Tube auto-functions (StartUp, Refresh, SmartRefresh, FilamentAdjust, CenterActive,
        // CenterAll) depend on physical tube conditioning / centering duration; never abort on
        // an arbitrary wall-clock timer—complete on PLC OK/Error or explicit operator Cancel/E-Stop.
        mo.noTimeout = true;
    }

    const auto res = src->runMaintenance(mo).get();
    if (!res) {
        const auto err = mapXRayWorXError(res);
        if (err.category == ErrorCategory::Timeout || err.category == ErrorCategory::HardwareFault) {
            return CommandResult::failed(err, req.commandId);
        }
        return CommandResult::rejected(err, req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult S300XComSource::cancelMaintenance(std::uint64_t commandId) {
    auto [src, _] = impl_->acquire();
    const auto res = src->cancelMaintenance().get();
    if (!res) {
        return CommandResult::failed(mapXRayWorXError(res), commandId);
    }
    return CommandResult::success(commandId);
}

CommandResult S300XComSource::requestXRayOn(const CommandRequest &req) {
    if (!req.lease.valid() || !req.lease.allowXRay ||
        pairSource(req.lease.pair) != SourceId::S300) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, "S300", "requestXRayOn",
                            "拒绝非授权 S300 出束请求"),
            req.commandId);
    }
    auto [src, _] = impl_->acquire();
    BeamAdmissionExecutor admissionExec;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        admissionExec = impl_->beamAdmissionExecutor;
    }
    std::future<xrayworx::Result> pending;
    auto submitNonBlocking = [&]() {
        impl_->xrayOnRequestCount.fetch_add(1, std::memory_order_relaxed);
        pending = src->requestXRayOn();
    };
    if (admissionExec) {
        const auto admErr = admissionExec(req.lease, submitNonBlocking);
        if (!admErr.ok()) {
            return CommandResult::rejected(admErr, req.commandId);
        }
    } else {
        submitNonBlocking();
    }
    // Wait for HV ramp-up / COM I/O strictly OUTSIDE DeviceManager's admission lock!
    const auto res = pending.get();
    if (!res) {
        const auto err = mapXRayWorXError(res);
        if (err.category == ErrorCategory::Timeout || err.category == ErrorCategory::HardwareFault) {
            return CommandResult::failed(err, req.commandId);
        }
        return CommandResult::rejected(err, req.commandId);
    }
    return CommandResult::success(req.commandId);
}

void S300XComSource::setBeamAdmissionExecutor(BeamAdmissionExecutor executor) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->beamAdmissionExecutor = std::move(executor);
}

CommandResult S300XComSource::requestXRayOff(std::uint64_t commandId) {
    return beginXRayOff(commandId).get();
}

std::future<CommandResult> S300XComSource::beginXRayOff(std::uint64_t commandId) {
    std::function<void()> offHook;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        offHook = impl_->xrayOffHookForTest;
    }
    if (offHook) {
        offHook();
    }
    auto [src, _] = impl_->acquire();
    // Post to the source STA now. Only the acknowledgement waits in the caller.
    auto pending = src->requestXRayOff();
    return std::async(std::launch::deferred,
        [src, commandId, pending = std::move(pending)]() mutable {
            const auto res = pending.get();
            if (!res) {
                auto err = mapXRayWorXError(res);
                if (res.code != xrayworx::ErrorCode::PermissionDenied)
                    err.category = ErrorCategory::Unknown;
                return CommandResult::failed(err, commandId);
            }
            return CommandResult::success(commandId);
        });
}

CommandResult S300XComSource::resetFault(const CommandRequest &req) {
    auto [src, _] = impl_->acquire();
    const auto res = src->resetFault().get();
    if (!res) {
        return CommandResult::failed(mapXRayWorXError(res), req.commandId);
    }
    return CommandResult::success(req.commandId);
}

void S300XComSource::injectFlashover(bool lockXray) {
    std::shared_ptr<xrayworx::SimulatedControl> sc;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sc = impl_->simControl;
    }
    if (sc) {
        sc->injectFlashover(lockXray);
        impl_->syncIfConnected();
    }
}

void S300XComSource::clearFlashoverLock() {
    std::shared_ptr<xrayworx::SimulatedControl> sc;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sc = impl_->simControl;
    }
    if (sc) {
        sc->clearFlashoverLock();
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectXrayReadyDrop() {
    std::shared_ptr<xrayworx::SimulatedControl> sc;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sc = impl_->simControl;
    }
    if (sc) {
        sc->injectXrayReadyDrop();
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectUnconfirmedXRayOff(bool unknownFeedback) {
    std::shared_ptr<xrayworx::SimulatedControl> sc;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sc = impl_->simControl;
    }
    if (sc) {
        sc->injectUnconfirmedXRayOff(unknownFeedback);
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectAccessRights(bool readAccess, bool writeAccess) {
    std::shared_ptr<xrayworx::SimulatedControl> sc;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sc = impl_->simControl;
    }
    if (sc) {
        sc->injectAccessRights(readAccess, writeAccess);
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectCommandAcknowledgeOnly(bool ackOnly) {
    impl_->ackOnlyInjected.store(ackOnly);
    std::shared_ptr<xrayworx::SimulatedControl> sc;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sc = impl_->simControl;
    }
    if (sc) {
        sc->injectCommandAcknowledgeOnly(ackOnly);
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectStaleState(bool stale) {
    std::shared_ptr<xrayworx::SimulatedControl> sc;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sc = impl_->simControl;
    }
    if (sc) {
        sc->injectStaleState(stale);
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectUnauthorizedEmissionForTest(bool rogueOn) {
    std::shared_ptr<xrayworx::SimulatedControl> sc;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sc = impl_->simControl;
    }
    if (sc) {
        sc->injectUnauthorizedEmission(rogueOn);
        impl_->syncIfConnected();
    }
}

void S300XComSource::setXRayOffHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->xrayOffHookForTest = std::move(hook);
}

void S300XComSource::setSnapshotOverrideForTest(std::function<void(SourceSnapshot &)> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->snapshotOverrideForTest = std::move(hook);
}

void S300XComSource::setSetParametersHookForTest(std::function<void()> hook) {
    std::shared_ptr<xrayworx::SimulatedControl> sc;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sc = impl_->simControl;
    }
    if (sc) {
        sc->setSetParametersHookForTest(std::move(hook));
    }
}

std::uint64_t S300XComSource::xrayOnRequestCountForTest() const noexcept {
    return impl_->xrayOnRequestCount.load(std::memory_order_relaxed);
}

std::uint64_t S300XComSource::backendXRayOnExecutionCountForTest() const noexcept {
    std::shared_ptr<xrayworx::SimulatedControl> sc;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sc = impl_->simControl;
    }
    return sc ? sc->backendXRayOnExecutionCount() : 0u;
}

} // namespace ct::acq
