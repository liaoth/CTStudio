#include <xrayworx/Backend.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <olectl.h>
#include <comdef.h>

#pragma warning(push)
#pragma warning(disable : 4192 4278 4336 4772)
#import "XRAYWorXBase.tlb" named_guids
#import "XRAYWorXBaseCOM.tlb" named_guids
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <functional>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrayworx {
namespace {

using Clock = std::chrono::steady_clock;

Result fail(ErrorCode code, const char *op, std::string msg, int native = 0) {
    return Result::failure(code, op, std::move(msg), native);
}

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

std::string fromWide(const wchar_t *wide) {
    if (!wide || !*wide) return {};
    const std::size_t wlen = std::wcslen(wide);
    if (wlen == 0 || wlen > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    const int srcLen = static_cast<int>(wlen);
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide, srcLen, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<std::size_t>(len), '\0');
    const int written =
        WideCharToMultiByte(CP_UTF8, 0, wide, srcLen, out.data(), len, nullptr, nullptr);
    if (written <= 0) return {};
    out.resize(static_cast<std::size_t>(written));
    return out;
}

std::string fromBstr(const _bstr_t &b) {
    const wchar_t *w = b;
    return fromWide(w);
}

std::string formatHresult(HRESULT hr) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
        << static_cast<unsigned long>(hr);
    return oss.str();
}

void pumpStaMessages() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

TubeState mapTubeState(XRAYWorXBase::TubeStates s) {
    switch (s) {
    case XRAYWorXBase::TubeStates_NotConnected: return TubeState::NotConnected;
    case XRAYWorXBase::TubeStates_Init: return TubeState::Init;
    case XRAYWorXBase::TubeStates_WaitingForHardware: return TubeState::WaitingForHardware;
    case XRAYWorXBase::TubeStates_PreOperational: return TubeState::PreOperational;
    case XRAYWorXBase::TubeStates_Operational: return TubeState::Operational;
    case XRAYWorXBase::TubeStates_ProcessingAutoFunc: return TubeState::ProcessingAutoFunc;
    case XRAYWorXBase::TubeStates_LimitedOpNoFilAdj: return TubeState::LimitedOpNoFilAdj;
    case XRAYWorXBase::TubeStates_LimitedOpFilAdj: return TubeState::LimitedOpFilAdj;
    case XRAYWorXBase::TubeStates_WaitingForCentering: return TubeState::WaitingForCentering;
    case XRAYWorXBase::TubeStates_WaitingForStartUp: return TubeState::WaitingForStartUp;
    case XRAYWorXBase::TubeStates_Error: return TubeState::Error;
    }
    return TubeState::Error;
}

AccessState mapAccessState(XRAYWorXBase::AccessStates s) {
    switch (s) {
    case XRAYWorXBase::AccessStates_NotSupported: return AccessState::NotSupported;
    case XRAYWorXBase::AccessStates_Denied: return AccessState::Denied;
    case XRAYWorXBase::AccessStates_ReadOnly: return AccessState::ReadOnly;
    case XRAYWorXBase::AccessStates_ReadWrite: return AccessState::ReadWrite;
    }
    return AccessState::Denied;
}

CommandState mapCommandState(XRAYWorXBase::CommandStates s) {
    switch (s) {
    case XRAYWorXBase::CommandStates_OK: return CommandState::Ok;
    case XRAYWorXBase::CommandStates_Acknowledged: return CommandState::Acknowledged;
    case XRAYWorXBase::CommandStates_Busy: return CommandState::Busy;
    case XRAYWorXBase::CommandStates_Warning: return CommandState::Warning;
    case XRAYWorXBase::CommandStates_Error: return CommandState::Error;
    }
    return CommandState::Error;
}

OutControlMode mapOutControl(XRAYWorXBase::XrayOutControls c) {
    switch (c) {
    case XRAYWorXBase::XrayOutControls_EmissionCurrentControl:
        return OutControlMode::EmissionCurrent;
    case XRAYWorXBase::XrayOutControls_TargetCurrentControl:
        return OutControlMode::TargetCurrent;
    case XRAYWorXBase::XrayOutControls_TargetPowerControl:
        return OutControlMode::TargetPower;
    case XRAYWorXBase::XrayOutControls_None:
        return OutControlMode::None;
    }
    return OutControlMode::None;
}

XRAYWorXBase::XrayOutControls toComOutControl(OutControlMode c) {
    switch (c) {
    case OutControlMode::EmissionCurrent:
        return XRAYWorXBase::XrayOutControls_EmissionCurrentControl;
    case OutControlMode::TargetCurrent:
        return XRAYWorXBase::XrayOutControls_TargetCurrentControl;
    case OutControlMode::TargetPower:
        return XRAYWorXBase::XrayOutControls_TargetPowerControl;
    case OutControlMode::None:
        return XRAYWorXBase::XrayOutControls_None;
    }
    return XRAYWorXBase::XrayOutControls_TargetCurrentControl;
}

ActionInfo mapActionInfo(XRAYWorXBase::CommandActionInfo a) {
    switch (a) {
    case XRAYWorXBase::CommandActionInfo_Ok: return ActionInfo::Ok;
    case XRAYWorXBase::CommandActionInfo_Recommended: return ActionInfo::Recommended;
    case XRAYWorXBase::CommandActionInfo_Required: return ActionInfo::Required;
    }
    return ActionInfo::Ok;
}

// Read/write enum properties whose types live in cross-referenced XRAYWorXBase.tlb
// via IDispatch::GetIDsOfNames so builds never depend on HKLM TypeLib registration.
long getDispLong(IDispatch *obj, LPCOLESTR propName, long fallback = 0) {
    if (!obj) return fallback;
    DISPID dispId = DISPID_UNKNOWN;
    LPOLESTR name = const_cast<LPOLESTR>(propName);
    HRESULT hr = obj->GetIDsOfNames(IID_NULL, &name, 1, LOCALE_USER_DEFAULT, &dispId);
    if (FAILED(hr)) _com_issue_error(hr);
    DISPPARAMS dp{};
    VARIANT res{};
    VariantInit(&res);
    hr = obj->Invoke(dispId, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET, &dp,
                     &res, nullptr, nullptr);
    if (FAILED(hr)) {
        VariantClear(&res);
        _com_issue_error(hr);
    }
    long out = fallback;
    if (res.vt == VT_I4) out = res.lVal;
    else if (res.vt == VT_UI4) out = static_cast<long>(res.ulVal);
    else if (res.vt == VT_I2) out = res.iVal;
    else if (res.vt == VT_UI2) out = static_cast<long>(res.uiVal);
    VariantClear(&res);
    return out;
}

void putDispLong(IDispatch *obj, LPCOLESTR propName, long value) {
    if (!obj) return;
    DISPID dispId = DISPID_UNKNOWN;
    LPOLESTR name = const_cast<LPOLESTR>(propName);
    HRESULT hr = obj->GetIDsOfNames(IID_NULL, &name, 1, LOCALE_USER_DEFAULT, &dispId);
    if (FAILED(hr)) _com_issue_error(hr);
    DISPID putId = DISPID_PROPERTYPUT;
    VARIANT arg{};
    VariantInit(&arg);
    arg.vt = VT_I4;
    arg.lVal = value;
    DISPPARAMS dp{};
    dp.rgvarg = &arg;
    dp.rgdispidNamedArgs = &putId;
    dp.cArgs = 1;
    dp.cNamedArgs = 1;
    hr = obj->Invoke(dispId, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYPUT, &dp,
                     nullptr, nullptr, nullptr);
    if (FAILED(hr)) _com_issue_error(hr);
}

// Reference-counted, leak-free IDispatch event sink for X-COM outgoing dispinterfaces.
class ComEventSink final : public IDispatch {
public:
    using Callback = std::function<void(DISPID, unsigned long)>;

    ComEventSink(const IID &eventIid, Callback cb)
        : eventIid_(eventIid), callback_(std::move(cb)) {}

    void detach() { callback_ = {}; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override {
        if (!ppvObject) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDispatch) ||
            IsEqualIID(riid, eventIid_)) {
            *ppvObject = static_cast<IDispatch *>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const long next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(next);
    }

    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT *pctinfo) override {
        if (pctinfo) *pctinfo = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo **) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR *, UINT, LCID,
                                            DISPID *) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE Invoke(DISPID dispIdMember, REFIID, LCID, WORD,
                                     DISPPARAMS *pDispParams, VARIANT *, EXCEPINFO *,
                                     UINT *) override {
        if (!callback_) return S_OK;
        unsigned long arg0 = 0;
        if (pDispParams && pDispParams->cArgs > 0 && pDispParams->rgvarg) {
            const VARIANT &v = pDispParams->rgvarg[0];
            if (v.vt == VT_UI4) arg0 = v.ulVal;
            else if (v.vt == VT_I4 && v.lVal >= 0) arg0 = static_cast<unsigned long>(v.lVal);
            else if (v.vt == VT_UI2) arg0 = v.uiVal;
            else if (v.vt == VT_I2 && v.iVal >= 0) arg0 = static_cast<unsigned long>(v.iVal);
        }
        callback_(dispIdMember, arg0);
        return S_OK;
    }

private:
    ~ComEventSink() = default;

    std::atomic<long> refCount_{1};
    IID eventIid_;
    Callback callback_;
};

std::atomic_flag gActiveSession = ATOMIC_FLAG_INIT;

class ComBackend final : public Backend {
public:
    ~ComBackend() override { (void)disconnect(); }

    void requestInterrupt() noexcept override {
        interruptRequested_.store(true, std::memory_order_release);
    }

    void clearInterrupt() noexcept override {
        interruptRequested_.store(false, std::memory_order_release);
    }

    void setTelemetryPublishCallback(TelemetryPublishCallback cb) override {
        telemetryPublishCb_ = std::move(cb);
    }

    Result connect(const ConnectionOptions &options,
                   DeviceInfo &info,
                   Telemetry &telemetry) override {
        if (ownsSession_) {
            return fail(ErrorCode::InvalidState, "connect", "X-COM session already connected");
        }
        if (gActiveSession.test_and_set()) {
            return fail(ErrorCode::Busy, "connect",
                        "Only one active real X-COM session per process is supported");
        }
        ownsSession_ = true;
        opts_ = options;
        initializedEvent_ = false;
        dirtyEvent_ = false;
        interfaceErrorCode_ = 0;
        interfaceErrorText_.clear();
        activeMaint_.reset();

        try {
            if (auto r = createLoader(options); !r) {
                (void)disconnect();
                return r;
            }

            if (!options.defaultDataPath.empty() || !options.appDataPath.empty() ||
                !options.userDataPath.empty()) {
                if (options.defaultDataPath.empty() || options.appDataPath.empty() ||
                    options.userDataPath.empty()) {
                    (void)disconnect();
                    return fail(ErrorCode::InvalidArgument, "SetCustomPaths",
                                "All three custom paths (defaultData, appData, userData) "
                                "must be provided together");
                }
                const _bstr_t d(options.defaultDataPath.wstring().c_str());
                const _bstr_t a(options.appDataPath.wstring().c_str());
                const _bstr_t u(options.userDataPath.wstring().c_str());
                if (options.keepDefaultLogging) {
                    loader_->SetCustomPathsWithAdditionalDefaultLogging(d, a, u);
                } else {
                    loader_->SetCustomPaths(d, a, u);
                }
            }

            std::string ip = options.plcIpAddress;
            if (ip.empty()) {
                XRAYWorXBaseCOM::IIpEntryCOMPtr defIp = loader_->DefaultIpAddress;
                if (!defIp) {
                    (void)disconnect();
                    return fail(ErrorCode::SdkError, "DefaultIpAddress",
                                "X-COM loader returned null DefaultIpAddress");
                }
                ip = fromBstr(defIp->Ip);
            }
            if (ip.empty()) {
                (void)disconnect();
                return fail(ErrorCode::InvalidArgument, "connect",
                            "PLC IP address is empty and DefaultIpAddress returned empty IP");
            }

            tube_ = loader_->GetTubeInterface(_bstr_t(toWide(ip).c_str()));
            if (!tube_) {
                (void)disconnect();
                return fail(ErrorCode::SdkError, "GetTubeInterface",
                            "X-COM GetTubeInterface returned null for IP " + ip);
            }

            if (auto r = advise(tube_, __uuidof(XRAYWorXBaseCOM::ITubeInterfaceEvents),
                                [this](DISPID id, unsigned long arg0) {
                                    onTubeInterfaceEvent(id, arg0);
                                });
                !r) {
                (void)disconnect();
                return r;
            }

            const auto deadline = Clock::now() + options.connectTimeout;
            while (!initializedEvent_ && tube_->IsInitialized != VARIANT_TRUE) {
                pumpStaMessages();
                if (interruptRequested_.load(std::memory_order_acquire)) {
                    (void)disconnect();
                    return fail(ErrorCode::Canceled, "connect",
                                "X-COM connect interrupted by urgent stop/cancel");
                }
                if (interfaceErrorCode_ != 0) {
                    const auto code = interfaceErrorCode_;
                    const auto msg = lookupErrorInfo(code);
                    (void)disconnect();
                    return fail(ErrorCode::SdkError, "TubeInterfaceError", msg,
                                static_cast<int>(code));
                }
                if (Clock::now() >= deadline) {
                    (void)disconnect();
                    return fail(ErrorCode::Timeout, "connect",
                                "Timed out waiting for X-COM TubeInterface IsInitialized for IP " +
                                    ip);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }

            subscribeSubObjectEvents();
            connected_ = true;
            lastFreshAt_ = Clock::now();

            readDeviceInfo(info);
            readTelemetry(info, telemetry);
            return Result::success();
        } catch (const _com_error &ex) {
            const HRESULT hr = ex.Error();
            std::string msg = "X-COM COM exception during connect (" + formatHresult(hr) + ")";
            const _bstr_t descBstr = ex.Description();
            const auto d = fromBstr(descBstr);
            if (!d.empty()) msg += ": " + d;
            (void)disconnect();
            return fail(ErrorCode::SdkError, "connect", std::move(msg), static_cast<int>(hr));
        }
    }

    Result disconnect() override {
        connected_ = false;
        activeMaint_.reset();
        unadviseAll();
        tube_ = nullptr;
        loader_ = nullptr;
        if (module_) {
            FreeLibrary(std::exchange(module_, nullptr));
        }
        if (ownsSession_) {
            ownsSession_ = false;
            gActiveSession.clear();
        }
        return Result::success();
    }

    Result poll(DeviceInfo &info, Telemetry &telemetry,
                MaintenanceProgress &maintenance) override {
        if (!connected_ || !tube_) {
            return fail(ErrorCode::Disconnected, "poll", "X-COM is not connected");
        }
        pumpStaMessages();
        try {
            if (interfaceErrorCode_ != 0) {
                const auto code = interfaceErrorCode_;
                const auto msg = interfaceErrorText_.empty() ? lookupErrorInfo(code)
                                                             : interfaceErrorText_;
                interfaceErrorCode_ = 0;
                interfaceErrorText_.clear();
                readTelemetry(info, telemetry);
                return fail(ErrorCode::SdkError, "TubeInterfaceError", msg,
                            static_cast<int>(code));
            }

            if (dirtyEvent_) {
                dirtyEvent_ = false;
                readDeviceInfo(info);
            }
            readTelemetry(info, telemetry, /*allowGraceCarryover=*/true);

            if (activeMaint_.has_value()) {
                pollActiveMaintenance(maintenance, telemetry);
                if (!maintenance.active) {
                    readDeviceInfo(info);
                    readTelemetry(info, telemetry, /*allowGraceCarryover=*/false);
                }
            }
            return Result::success();
        } catch (const _com_error &ex) {
            return fail(ErrorCode::SdkError, "poll",
                        "X-COM COM exception during poll (" + formatHresult(ex.Error()) + ")",
                        static_cast<int>(ex.Error()));
        }
    }

    Result setParameters(const DemandParameters &params, Telemetry &telemetry) override {
        if (!connected_ || !tube_) {
            return fail(ErrorCode::Disconnected, "setParameters", "X-COM is not connected");
        }
        try {
            auto hv = tube_->HighVoltage;
            if (!hv || hv->HasReadWriteAccess() != VARIANT_TRUE) {
                return fail(ErrorCode::PermissionDenied, "setParameters",
                            "HighVoltage HasReadWriteAccess is false");
            }
            const double hvMin = static_cast<double>(hv->DemandLowerLimit);
            const double hvMax = static_cast<double>(hv->DemandUpperLimit);
            if ((hvMax > 0.0) && (params.kv < hvMin - 1e-4 || params.kv > hvMax + 1e-4)) {
                return fail(ErrorCode::InvalidArgument, "setParameters",
                            "Requested kV outside PLC DemandLowerLimit..DemandUpperLimit");
            }

            auto xoc = tube_->XrayOutControl;
            OutControlMode curMode = params.controlMode;
            if (xoc && xoc->HasReadAccess() == VARIANT_TRUE) {
                curMode = mapOutControl(
                    static_cast<XRAYWorXBase::XrayOutControls>(getDispLong(xoc, L"MonitorValue")));
            }
            bool switchedMode = false;
            if (xoc && xoc->HasReadWriteAccess() == VARIANT_TRUE && curMode != params.controlMode) {
                putDispLong(xoc, L"PcDemandValue",
                            static_cast<long>(toComOutControl(params.controlMode)));
                if (auto r = waitCommandOk(xoc, "XrayOutControl", &telemetry); !r) return r;
                switchedMode = true;
            }

            auto curObj = selectCurrentCommand(params.controlMode);
            if (switchedMode && curObj && curObj->HasReadWriteAccess() != VARIANT_TRUE) {
                const auto accessDeadline = Clock::now() + std::chrono::milliseconds(1500);
                while (curObj->HasReadWriteAccess() != VARIANT_TRUE &&
                       Clock::now() < accessDeadline) {
                    pumpStaMessages();
                    if (interruptRequested_.load(std::memory_order_acquire)) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                }
            }
            if (!curObj || curObj->HasReadWriteAccess() != VARIANT_TRUE) {
                const bool tcRw = tube_->TargetCurrent &&
                                  tube_->TargetCurrent->HasReadWriteAccess() == VARIANT_TRUE;
                const bool ecRw = tube_->EmissionCurrent &&
                                  tube_->EmissionCurrent->HasReadWriteAccess() == VARIANT_TRUE;
                const bool tpRw = tube_->TargetPower &&
                                  tube_->TargetPower->HasReadWriteAccess() == VARIANT_TRUE;
                std::ostringstream detail;
                detail << "Selected current/power channel HasReadWriteAccess is false"
                       << " (requestedMode=" << static_cast<int>(params.controlMode)
                       << ", activeMode=" << static_cast<int>(curMode)
                       << ", RW[TC=" << (tcRw ? 1 : 0)
                       << ",EC=" << (ecRw ? 1 : 0)
                       << ",TP=" << (tpRw ? 1 : 0) << "])";
                return fail(ErrorCode::PermissionDenied, "setParameters", detail.str());
            }
            double curDemandDouble = params.currentMicroAmp;
            if (params.controlMode == OutControlMode::TargetPower) {
                curDemandDouble = params.targetPowerWatts.has_value()
                                      ? *params.targetPowerWatts
                                      : (params.kv * params.currentMicroAmp / 1000.0);
                if (curDemandDouble <= 0.0) {
                    return fail(ErrorCode::InvalidArgument, "setParameters",
                                "TargetPower demand must be positive");
                }
            }
            const float curDemand = static_cast<float>(curDemandDouble);
            const double curMin = static_cast<double>(curObj->DemandLowerLimit);
            const double curMax = static_cast<double>(curObj->DemandUpperLimit);
            if ((curMax > 0.0) &&
                (static_cast<double>(curDemand) < curMin - 1e-4 ||
                 static_cast<double>(curDemand) > curMax + 1e-4)) {
                return fail(ErrorCode::InvalidArgument, "setParameters",
                            "Requested current/power outside PLC DemandLowerLimit..DemandUpperLimit");
            }

            hv->PcDemandValue = static_cast<float>(params.kv);
            if (auto r = waitCommandOk(hv, "HighVoltage", &telemetry); !r) return r;

            curObj->PcDemandValue = curDemand;
            if (auto r = waitCommandOk(curObj, "Current/Power", &telemetry); !r) return r;

            DeviceInfo ignored;
            readDeviceInfo(ignored);
            readTelemetry(ignored, telemetry);
            return Result::success();
        } catch (const _com_error &ex) {
            return fail(ErrorCode::SdkError, "setParameters",
                        "X-COM COM exception during setParameters (" +
                            formatHresult(ex.Error()) + ")",
                        static_cast<int>(ex.Error()));
        }
    }

    Result startMaintenance(const MaintenanceOptions &options,
                            MaintenanceProgress &maintenance,
                            Telemetry &telemetry) override {
        if (!connected_ || !tube_) {
            return fail(ErrorCode::Disconnected, "startMaintenance", "X-COM is not connected");
        }
        try {
            DeviceInfo info;
            readDeviceInfo(info);
            readTelemetry(info, telemetry);

            if (telemetry.isLockingXray) {
                return fail(ErrorCode::FlashoverLocked, "startMaintenance",
                            "Flashover IsLockingXray is active");
            }
            if (!telemetry.interlockOk) {
                return fail(ErrorCode::Interlock, "startMaintenance",
                            "Tube interlock is open");
            }
            if (info.configuredVacuum && !telemetry.vacuumOk) {
                return fail(ErrorCode::Interlock, "startMaintenance",
                            "Tube vacuum is insufficient");
            }

            double initialProgress = 0.0;
            if (options.kind == AutoFunction::StartUp) {
                auto cmd = tube_->StartUp;
                if (!cmd || cmd->HasReadWriteAccess() != VARIANT_TRUE) {
                    return fail(ErrorCode::PermissionDenied, "StartUp",
                                "StartUp HasReadWriteAccess is false");
                }
                if (options.limitedKv.has_value()) {
                    const double lim = *options.limitedKv;
                    const double lo = static_cast<double>(cmd->LimitedKVMin);
                    const double hi = static_cast<double>(cmd->LimitedKVMax);
                    if (!std::isfinite(lim) || lim <= 0.0 ||
                        (hi > 0.0 && (lim < lo - 1e-4 || lim > hi + 1e-4))) {
                        return fail(ErrorCode::InvalidArgument, "StartUp",
                                    "StartUp LimitedKV invalid or outside PLC LimitedKVMin..LimitedKVMax");
                    }
                    cmd->LimitedKV = static_cast<float>(lim);
                }
                if (cmd->HasReadAccess() == VARIANT_TRUE) {
                    initialProgress = static_cast<double>(cmd->MonitorValue);
                }
                activeMaint_ = ActiveMaintenance{options.kind, false, false, false, initialProgress};
                cmd->PcDemandValue = VARIANT_TRUE;
            } else if (options.kind == AutoFunction::Refresh ||
                       options.kind == AutoFunction::SmartRefresh) {
                auto cmd = tube_->Refresh;
                if (!cmd || cmd->HasReadWriteAccess() != VARIANT_TRUE) {
                    return fail(ErrorCode::PermissionDenied, "Refresh",
                                "Refresh HasReadWriteAccess is false");
                }
                if (options.limitedKv.has_value()) {
                    const double lim = *options.limitedKv;
                    const double lo = static_cast<double>(cmd->LimitedKVMin);
                    const double hi = static_cast<double>(cmd->LimitedKVMax);
                    if (!std::isfinite(lim) || lim <= 0.0 ||
                        (hi > 0.0 && (lim < lo - 1e-4 || lim > hi + 1e-4))) {
                        return fail(ErrorCode::InvalidArgument, "Refresh",
                                    "Refresh LimitedKV invalid or outside PLC LimitedKVMin..LimitedKVMax");
                    }
                }
                if (options.kind == AutoFunction::SmartRefresh) {
                    const double targetKv = options.limitedKv.value_or(telemetry.demandKv + 10.0);
                    if (!std::isfinite(targetKv) || targetKv <= 0.0 ||
                        (info.limits.maxKv > 0.0 && targetKv > info.limits.maxKv + 1e-4)) {
                        return fail(ErrorCode::InvalidArgument, "SmartRefresh",
                                    "SmartRefresh (+10 kV) exceeds tube HighVoltage upper limit");
                    }
                    if (tube_->IsRefreshLimitable == VARIANT_TRUE) {
                        const double lo = static_cast<double>(cmd->LimitedKVMin);
                        const double hi = static_cast<double>(cmd->LimitedKVMax);
                        const double clamped =
                            hi > 0.0 ? std::clamp(targetKv, lo, hi) : targetKv;
                        cmd->LimitedKV = static_cast<float>(clamped);
                    }
                } else if (options.limitedKv.has_value() &&
                           tube_->IsRefreshLimitable == VARIANT_TRUE) {
                    cmd->LimitedKV = static_cast<float>(*options.limitedKv);
                }
                if (cmd->HasReadAccess() == VARIANT_TRUE) {
                    initialProgress = static_cast<double>(cmd->MonitorValue);
                }
                activeMaint_ = ActiveMaintenance{options.kind, false, false, false, initialProgress};
                cmd->PcDemandValue = VARIANT_TRUE;
            } else if (options.kind == AutoFunction::FilamentAdjust) {
                auto cmd = tube_->FilamentAdjust;
                if (!cmd || cmd->HasReadWriteAccess() != VARIANT_TRUE) {
                    return fail(ErrorCode::PermissionDenied, "FilamentAdjust",
                                "FilamentAdjust HasReadWriteAccess is false");
                }
                if (cmd->HasReadAccess() == VARIANT_TRUE) {
                    initialProgress = static_cast<double>(cmd->MonitorValue);
                }
                activeMaint_ = ActiveMaintenance{options.kind, false, false, false, initialProgress};
                cmd->PcDemandValue = VARIANT_TRUE;
            } else if (options.kind == AutoFunction::CenterActive) {
                auto cmd = tube_->CenterActive;
                if (!cmd || cmd->HasReadWriteAccess() != VARIANT_TRUE) {
                    return fail(ErrorCode::PermissionDenied, "CenterActive",
                                "CenterActive HasReadWriteAccess is false");
                }
                if (cmd->HasReadAccess() == VARIANT_TRUE) {
                    initialProgress = static_cast<double>(cmd->MonitorValue);
                }
                activeMaint_ = ActiveMaintenance{options.kind, false, false, false, initialProgress};
                cmd->PcDemandValue = VARIANT_TRUE;
            } else if (options.kind == AutoFunction::CenterAll) {
                auto cmd = tube_->CenterAll;
                if (!cmd || cmd->HasReadWriteAccess() != VARIANT_TRUE) {
                    return fail(ErrorCode::PermissionDenied, "CenterAll",
                                "CenterAll HasReadWriteAccess is false");
                }
                if (cmd->HasReadAccess() == VARIANT_TRUE) {
                    initialProgress = static_cast<double>(cmd->MonitorValue);
                }
                activeMaint_ = ActiveMaintenance{options.kind, false, false, false, initialProgress};
                cmd->PcDemandValue = VARIANT_TRUE;
            } else {
                return fail(ErrorCode::Unsupported, "startMaintenance",
                            "Unsupported auto-function");
            }

            maintenance.kind = options.kind;
            maintenance.active = true;
            maintenance.commandState = CommandState::Acknowledged;
            maintenance.progressPercent = 0.0;
            maintenance.errorCode = 0;
            maintenance.errorMessage.clear();
            pollActiveMaintenance(maintenance, telemetry);
            return Result::success();
        } catch (const _com_error &ex) {
            return fail(ErrorCode::SdkError, "startMaintenance",
                        "X-COM COM exception starting maintenance (" +
                            formatHresult(ex.Error()) + ")",
                        static_cast<int>(ex.Error()));
        }
    }

    Result cancelMaintenance(MaintenanceProgress &maintenance,
                             Telemetry &telemetry) override {
        activeMaint_.reset();
        maintenance.active = false;
        if (!connected_ || !tube_) return Result::success();
        const auto offRes = sendXRayOff(telemetry, /*forceSend=*/true);
        if (!offRes) {
            maintenance.commandState = CommandState::Error;
            maintenance.errorMessage = offRes.message;
            return fail(offRes.code, "cancelMaintenance", offRes.message, offRes.nativeCode);
        }
        maintenance.commandState = CommandState::Warning;
        return Result::success();
    }

    Result requestXRayOn(Telemetry &telemetry) override {
        if (!connected_ || !tube_) {
            return fail(ErrorCode::Disconnected, "requestXRayOn", "X-COM is not connected");
        }
        try {
            DeviceInfo info;
            readDeviceInfo(info);
            readTelemetry(info, telemetry);

            if (telemetry.isLockingXray) {
                return fail(ErrorCode::FlashoverLocked, "requestXRayOn",
                            "Flashover IsLockingXray is active");
            }
            if (!telemetry.interlockOk) {
                return fail(ErrorCode::Interlock, "requestXRayOn", "Tube interlock is open");
            }
            if (info.configuredVacuum && !telemetry.vacuumOk) {
                return fail(ErrorCode::Interlock, "requestXRayOn", "Tube vacuum is not OK");
            }
            if (telemetry.tubeState == TubeState::WaitingForStartUp) {
                return fail(ErrorCode::InvalidState, "requestXRayOn",
                            "Tube is WaitingForStartUp; run StartUp before X-Ray ON");
            }

            auto onCmd = tube_->XRayOn;
            if (!onCmd || onCmd->HasReadWriteAccess() != VARIANT_TRUE) {
                return fail(ErrorCode::PermissionDenied, "requestXRayOn",
                            "XRayOn HasReadWriteAccess is false");
            }

            onCmd->PcDemandValue = VARIANT_TRUE;
            telemetry.xrayCommandedOn = true;

            const auto onTimeout =
                (opts_.commandTimeout >= std::chrono::milliseconds(5000))
                    ? std::max(opts_.commandTimeout, std::chrono::milliseconds(30000))
                    : opts_.commandTimeout;
            const auto deadline = Clock::now() + onTimeout;
            for (;;) {
                pumpStaMessages();
                if (interruptRequested_.load(std::memory_order_acquire)) {
                    try {
                        auto offCmd = tube_->XRayOff;
                        if (offCmd && offCmd->HasReadWriteAccess() == VARIANT_TRUE) {
                            offCmd->PcDemandValue = VARIANT_TRUE;
                        }
                    } catch (const _com_error &) {
                    }
                    telemetry.xrayCommandedOn = false;
                    return fail(ErrorCode::Canceled, "requestXRayOn",
                                "XRayOn interrupted by urgent XRayOff/cancel");
                }
                readTelemetry(info, telemetry);
                const auto st = mapCommandState(
                    static_cast<XRAYWorXBase::CommandStates>(getDispLong(onCmd, L"State")));
                telemetry.lastCommandState = st;

                if (telemetry.isLockingXray) {
                    return fail(ErrorCode::FlashoverLocked, "requestXRayOn",
                                "Flashover locked X-ray during ramp-up");
                }
                if (st == CommandState::Error || st == CommandState::Warning) {
                    const auto code = onCmd->ErrorCode;
                    return fail(ErrorCode::SdkError, "requestXRayOn",
                                lookupErrorInfo(code), static_cast<int>(code));
                }
                if (st == CommandState::Ok && telemetry.xrayActualOn.value_or(false) &&
                    telemetry.xrayReady) {
                    return Result::success();
                }
                if (Clock::now() >= deadline) {
                    return fail(ErrorCode::Timeout, "requestXRayOn",
                                st == CommandState::Acknowledged
                                    ? "XRayOn stayed in Acknowledged state; XrayReady timeout"
                                    : "Timed out waiting for XrayReady after XRayOn");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        } catch (const _com_error &ex) {
            return fail(ErrorCode::SdkError, "requestXRayOn",
                        "X-COM COM exception during XRayOn (" + formatHresult(ex.Error()) + ")",
                        static_cast<int>(ex.Error()));
        }
    }

    Result requestXRayOff(Telemetry &telemetry) override {
        return sendXRayOff(telemetry, /*forceSend=*/false);
    }

    Result sendXRayOff(Telemetry &telemetry, bool forceSend) {
        telemetry.xrayCommandedOn = false;
        if (!connected_ || !tube_) {
            return Result::success();
        }
        try {
            DeviceInfo info;
            readDeviceInfo(info);
            readTelemetry(info, telemetry, /*allowGraceCarryover=*/false);
            if (!forceSend && !activeMaint_.has_value() && telemetry.confirmedXRayOff()) {
                return Result::success();
            }

            auto offCmd = tube_->XRayOff;
            if (!offCmd || offCmd->HasReadWriteAccess() != VARIANT_TRUE) {
                return fail(ErrorCode::PermissionDenied, "requestXRayOff",
                            "XRayOff HasReadWriteAccess is false");
            }
            offCmd->PcDemandValue = VARIANT_TRUE;

            const auto deadline = Clock::now() + opts_.commandTimeout;
            for (;;) {
                pumpStaMessages();
                readTelemetry(info, telemetry, /*allowGraceCarryover=*/false);
                const auto st = mapCommandState(
                    static_cast<XRAYWorXBase::CommandStates>(getDispLong(offCmd, L"State")));
                telemetry.lastCommandState = st;

                if (!telemetry.xrayActualOn.has_value()) {
                    return fail(ErrorCode::SdkError, "requestXRayOff",
                                "XRayOff sent, but XRayOn/XRayOff MonitorValue is unreadable");
                }
                if (st == CommandState::Error) {
                    const auto code = offCmd->ErrorCode;
                    return fail(ErrorCode::SdkError, "requestXRayOff",
                                lookupErrorInfo(code), static_cast<int>(code));
                }
                if (st == CommandState::Ok && telemetry.confirmedXRayOff()) {
                    return Result::success();
                }
                if (Clock::now() >= deadline) {
                    return fail(ErrorCode::Timeout, "requestXRayOff",
                                "Timed out waiting for confirmed X-ray OFF feedback");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        } catch (const _com_error &ex) {
            telemetry.xrayActualOn = std::nullopt;
            telemetry.fresh = false;
            return fail(ErrorCode::SdkError, "requestXRayOff",
                        "X-COM COM exception during XRayOff (" + formatHresult(ex.Error()) + ")",
                        static_cast<int>(ex.Error()));
        }
    }

    Result resetFault(Telemetry &telemetry) override {
        if (!connected_ || !tube_) {
            return fail(ErrorCode::Disconnected, "resetFault", "X-COM is not connected");
        }
        try {
            DeviceInfo info;
            readDeviceInfo(info);
            readTelemetry(info, telemetry);
            if (telemetry.isLockingXray) {
                return fail(ErrorCode::FlashoverLocked, "resetFault",
                            "PLC flashover recovery is still locking X-ray");
            }
            if (!telemetry.confirmedXRayOff()) {
                return fail(ErrorCode::InvalidState, "resetFault",
                            "Actual X-ray OFF state cannot be confirmed");
            }
            if (!telemetry.interlockOk || (info.configuredVacuum && !telemetry.vacuumOk)) {
                return fail(ErrorCode::Interlock, "resetFault",
                            "Interlock or vacuum fault is still active");
            }
            interfaceErrorCode_ = 0;
            interfaceErrorText_.clear();
            activeMaint_.reset();
            return Result::success();
        } catch (const _com_error &ex) {
            return fail(ErrorCode::SdkError, "resetFault",
                        "X-COM COM exception during resetFault (" + formatHresult(ex.Error()) +
                            ")",
                        static_cast<int>(ex.Error()));
        }
    }

private:
    struct SinkBinding {
        IConnectionPoint *cp = nullptr;
        DWORD cookie = 0;
        ComEventSink *sink = nullptr;
    };

    enum class MaintEventTarget {
        StartUp,
        Refresh,
        FilamentAdjust,
        CenterActive,
        CenterAll
    };

    static MaintEventTarget targetFor(AutoFunction kind) noexcept {
        switch (kind) {
        case AutoFunction::StartUp: return MaintEventTarget::StartUp;
        case AutoFunction::Refresh:
        case AutoFunction::SmartRefresh: return MaintEventTarget::Refresh;
        case AutoFunction::FilamentAdjust: return MaintEventTarget::FilamentAdjust;
        case AutoFunction::CenterActive: return MaintEventTarget::CenterActive;
        case AutoFunction::CenterAll: return MaintEventTarget::CenterAll;
        }
        return MaintEventTarget::StartUp;
    }

    struct ActiveMaintenance {
        AutoFunction kind = AutoFunction::StartUp;
        bool sawNonOk = false;
        bool sawTargetEvent = false;
        bool sawProgressReset = false;
        double initialProgress = 0.0;
    };

    Result createLoader(const ConnectionOptions &options) {
        if (!options.inprocServerDll.empty()) {
            const auto dllPath = std::filesystem::absolute(options.inprocServerDll);
            module_ = LoadLibraryExW(
                dllPath.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!module_) {
                const int err = static_cast<int>(GetLastError());
                return fail(ErrorCode::SdkUnavailable, "LoadLibraryExW",
                            "Cannot load in-proc COM server DLL; Win32 error " +
                                std::to_string(err),
                            err);
            }
            using DllGetClassObjectFn = HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, LPVOID *);
            auto getClassObj = reinterpret_cast<DllGetClassObjectFn>(
                GetProcAddress(module_, "DllGetClassObject"));
            if (!getClassObj) {
                return fail(ErrorCode::SdkUnavailable, "GetProcAddress",
                            "In-proc COM DLL is missing DllGetClassObject");
            }
            IClassFactory *factory = nullptr;
            HRESULT hr = getClassObj(XRAYWorXBaseCOM::CLSID_TubeLoaderCOM, IID_IClassFactory,
                                     reinterpret_cast<void **>(&factory));
            if (FAILED(hr) || !factory) {
                return fail(ErrorCode::SdkUnavailable, "DllGetClassObject",
                            "Failed to acquire TubeLoaderCOM IClassFactory (" +
                                formatHresult(hr) + ")",
                            static_cast<int>(hr));
            }
            XRAYWorXBaseCOM::ITubeLoaderCOM *rawLoader = nullptr;
            hr = factory->CreateInstance(nullptr, __uuidof(XRAYWorXBaseCOM::ITubeLoaderCOM),
                                         reinterpret_cast<void **>(&rawLoader));
            factory->Release();
            if (FAILED(hr) || !rawLoader) {
                return fail(ErrorCode::SdkUnavailable, "CreateInstance",
                            "Failed to instantiate ITubeLoaderCOM from DLL (" +
                                formatHresult(hr) + ")",
                            static_cast<int>(hr));
            }
            loader_.Attach(rawLoader);
            return Result::success();
        }

        CLSID clsid{};
        const std::wstring progId = toWide(options.comProgId);
        const HRESULT hrClsid = CLSIDFromProgID(progId.c_str(), &clsid);
        if (FAILED(hrClsid)) {
            return fail(ErrorCode::SdkUnavailable, "CLSIDFromProgID",
                        "X-COM ProgID '" + options.comProgId +
                            "' is not registered (" + formatHresult(hrClsid) +
                            "); complete deployment COM registration without auto-elevation",
                        static_cast<int>(hrClsid));
        }

        XRAYWorXBaseCOM::ITubeLoaderCOM *rawLoader = nullptr;
        const HRESULT hr = CoCreateInstance(
            clsid, nullptr, CLSCTX_INPROC_SERVER | CLSCTX_LOCAL_SERVER,
            __uuidof(XRAYWorXBaseCOM::ITubeLoaderCOM), reinterpret_cast<void **>(&rawLoader));
        if (FAILED(hr) || !rawLoader) {
            return fail(ErrorCode::SdkUnavailable, "CoCreateInstance",
                        "Failed to instantiate X-COM TubeLoaderCOM (" + formatHresult(hr) +
                            "); verify x64 registration, .NET 4.x runtime and CodeBase path",
                        static_cast<int>(hr));
        }
        loader_.Attach(rawLoader);
        return Result::success();
    }

    Result advise(IUnknown *source, const IID &eventIid, ComEventSink::Callback cb) {
        if (!source) return Result::success();
        IConnectionPointContainer *cpc = nullptr;
        HRESULT hr = source->QueryInterface(IID_IConnectionPointContainer,
                                            reinterpret_cast<void **>(&cpc));
        if (FAILED(hr) || !cpc) {
            return fail(ErrorCode::SdkError, "QueryInterface(IConnectionPointContainer)",
                        "COM object does not support connection points (" + formatHresult(hr) +
                            ")",
                        static_cast<int>(hr));
        }
        IConnectionPoint *cp = nullptr;
        hr = cpc->FindConnectionPoint(eventIid, &cp);
        cpc->Release();
        if (FAILED(hr) || !cp) {
            return fail(ErrorCode::SdkError, "FindConnectionPoint",
                        "COM object does not expose expected event interface (" +
                            formatHresult(hr) + ")",
                        static_cast<int>(hr));
        }
        auto *sink = new ComEventSink(eventIid, std::move(cb));
        DWORD cookie = 0;
        hr = cp->Advise(sink, &cookie);
        if (FAILED(hr)) {
            sink->detach();
            sink->Release();
            cp->Release();
            return fail(ErrorCode::SdkError, "IConnectionPoint::Advise",
                        "Failed to subscribe COM event sink (" + formatHresult(hr) + ")",
                        static_cast<int>(hr));
        }
        sinks_.push_back({cp, cookie, sink});
        return Result::success();
    }

    void adviseOptional(IUnknown *source, const IID &eventIid, ComEventSink::Callback cb) {
        if (!source) return;
        (void)advise(source, eventIid, std::move(cb));
    }

    void unadviseAll() {
        for (auto it = sinks_.rbegin(); it != sinks_.rend(); ++it) {
            if (it->sink) it->sink->detach();
            if (it->cp) {
                (void)it->cp->Unadvise(it->cookie);
                it->cp->Release();
            }
            if (it->sink) it->sink->Release();
        }
        sinks_.clear();
    }

    void onTubeInterfaceEvent(DISPID dispId, unsigned long arg0) {
        switch (dispId) {
        case XRAYWorXBaseCOM::DispIds_Initialized:
            initializedEvent_ = true;
            dirtyEvent_ = true;
            break;
        case XRAYWorXBaseCOM::DispIds_TubeStateChanged:
        case XRAYWorXBaseCOM::DispIds_ConfigurationChanged:
        case XRAYWorXBaseCOM::DispIds_RefreshLimitableChanged:
            dirtyEvent_ = true;
            break;
        case XRAYWorXBaseCOM::DispIds_TubeInterfaceError:
            interfaceErrorCode_ = arg0;
            interfaceErrorText_ = lookupErrorInfo(arg0);
            break;
        default:
            break;
        }
    }

    void subscribeSubObjectEvents() {
        auto markDirty = [this](DISPID, unsigned long) {
            dirtyEvent_ = true;
        };
        auto makeMaintSink = [this](MaintEventTarget target) {
            return [this, target](DISPID id, unsigned long) {
                dirtyEvent_ = true;
                if (activeMaint_.has_value() && targetFor(activeMaint_->kind) == target &&
                    (id == XRAYWorXBaseCOM::DispIds_StateChanged ||
                     id == XRAYWorXBaseCOM::DispIds_IsActiveChanged)) {
                    activeMaint_->sawTargetEvent = true;
                }
            };
        };

        adviseOptional(tube_->HighVoltage, __uuidof(XRAYWorXBaseCOM::ITubeCommandSingleEvents),
                       markDirty);
        adviseOptional(tube_->TargetCurrent, __uuidof(XRAYWorXBaseCOM::ITubeCommandSingleEvents),
                       markDirty);
        adviseOptional(tube_->EmissionCurrent, __uuidof(XRAYWorXBaseCOM::ITubeCommandSingleEvents),
                       markDirty);
        adviseOptional(tube_->TargetPower, __uuidof(XRAYWorXBaseCOM::ITubeCommandSingleEvents),
                       markDirty);
        adviseOptional(tube_->XrayOutControl, __uuidof(XRAYWorXBaseCOM::ITubeCommandXocEvents),
                       markDirty);
        adviseOptional(tube_->XRayOn, __uuidof(XRAYWorXBaseCOM::ITubeCommandBoolEvents), markDirty);
        adviseOptional(tube_->XRayOff, __uuidof(XRAYWorXBaseCOM::ITubeCommandBoolEvents), markDirty);
        adviseOptional(tube_->XrayReady, __uuidof(XRAYWorXBaseCOM::ITubeMonitorBoolEvents),
                       markDirty);
        adviseOptional(tube_->Interlock, __uuidof(XRAYWorXBaseCOM::ITubeMonitorBoolEvents),
                       markDirty);
        adviseOptional(tube_->VacuumOk, __uuidof(XRAYWorXBaseCOM::ITubeMonitorBoolEvents),
                       markDirty);
        adviseOptional(tube_->CoolingOk, __uuidof(XRAYWorXBaseCOM::ITubeMonitorBoolEvents),
                       markDirty);
        adviseOptional(tube_->CoolingTwoOk, __uuidof(XRAYWorXBaseCOM::ITubeMonitorBoolEvents),
                       markDirty);
        adviseOptional(tube_->Flashover, __uuidof(XRAYWorXBaseCOM::IFlashoverCOMEvents), markDirty);
        adviseOptional(tube_->StatusWord, __uuidof(XRAYWorXBaseCOM::IStatusWordCOMEvents),
                       markDirty);
        adviseOptional(tube_->StartUp, __uuidof(XRAYWorXBaseCOM::ILimitableAutoCommandCOMEvents),
                       makeMaintSink(MaintEventTarget::StartUp));
        adviseOptional(tube_->Refresh, __uuidof(XRAYWorXBaseCOM::ILimitableAutoCommandCOMEvents),
                       makeMaintSink(MaintEventTarget::Refresh));
        adviseOptional(tube_->FilamentAdjust, __uuidof(XRAYWorXBaseCOM::IFilamentAdjustCOMEvents),
                       makeMaintSink(MaintEventTarget::FilamentAdjust));
        adviseOptional(tube_->CenterActive, __uuidof(XRAYWorXBaseCOM::ITubeAutoCommandCOMEvents),
                       makeMaintSink(MaintEventTarget::CenterActive));
        adviseOptional(tube_->CenterAll, __uuidof(XRAYWorXBaseCOM::ITubeAutoCommandCOMEvents),
                       makeMaintSink(MaintEventTarget::CenterAll));
    }

    std::string lookupErrorInfo(unsigned long code) {
        std::string out = "X-COM error code " + std::to_string(code);
        if (!loader_ || code == 0) return out;
        try {
            XRAYWorXBaseCOM::IErrorInfoCOMPtr ei = loader_->GetErrorInfo(code);
            if (ei) {
                const auto msg = fromBstr(ei->ErrorMessage);
                const auto help = fromBstr(ei->ErrorHelp);
                if (!msg.empty()) out += ": " + msg;
                if (!help.empty()) out += " (" + help + ")";
            }
        } catch (const _com_error &) {
        }
        return out;
    }

    template <typename CmdPtr>
    Result waitCommandOk(const CmdPtr &cmd, const char *op, Telemetry *liveTelemetry = nullptr) {
        const auto deadline = Clock::now() + opts_.commandTimeout;
        auto lastPub = Clock::now();
        for (;;) {
            pumpStaMessages();
            if (interruptRequested_.load(std::memory_order_acquire)) {
                return fail(ErrorCode::Canceled, op,
                            std::string(op) + " interrupted by urgent stop/cancel");
            }
            if (liveTelemetry && (Clock::now() - lastPub) >= std::chrono::milliseconds(100)) {
                DeviceInfo ignored;
                readDeviceInfo(ignored);
                readTelemetry(ignored, *liveTelemetry);
                lastPub = Clock::now();
            }
            const auto st = mapCommandState(
                static_cast<XRAYWorXBase::CommandStates>(getDispLong(cmd, L"State")));
            if (st == CommandState::Ok) return Result::success();
            if (st == CommandState::Error || st == CommandState::Warning) {
                const auto code = cmd->ErrorCode;
                return fail(ErrorCode::SdkError, op, lookupErrorInfo(code),
                            static_cast<int>(code));
            }
            if (Clock::now() >= deadline) {
                return fail(ErrorCode::Timeout, op,
                            std::string(op) + " timed out waiting for CommandStates_OK");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    XRAYWorXBaseCOM::ITubeCommandSinglePtr selectCurrentCommand(OutControlMode mode) {
        if (mode == OutControlMode::EmissionCurrent) return tube_->EmissionCurrent;
        if (mode == OutControlMode::TargetPower) return tube_->TargetPower;
        return tube_->TargetCurrent;
    }

    void readDeviceInfo(DeviceInfo &info) {
        info = {};
        info.simulated = false;
        info.serialNumber = fromBstr(tube_->Serial);
        info.ipAddress = fromBstr(tube_->IpAddress);
        info.baseVersion = fromBstr(tube_->BaseVersion);
        info.plcVersion = fromBstr(tube_->PlcVersion);
        info.dateOfManufacture = fromBstr(tube_->DateOfManufacture);
        info.dateOfInstallation = fromBstr(tube_->DateOfInstallation);
        info.configuredVacuum = (tube_->IsConfiguredVacuum() == VARIANT_TRUE);
        info.configuredCooling1 = (tube_->IsConfiguredCooling() == VARIANT_TRUE);
        info.configuredCooling2 = (tube_->IsConfiguredCoolingTwo() == VARIANT_TRUE);
        info.limits.refreshLimitable = (tube_->IsRefreshLimitable == VARIANT_TRUE);

        if (auto hv = tube_->HighVoltage; hv && hv->HasReadAccess() == VARIANT_TRUE) {
            info.limits.minKv = static_cast<double>(hv->DemandLowerLimit);
            info.limits.maxKv = static_cast<double>(hv->DemandUpperLimit);
        }
        if (auto maxHv = tube_->MaxValidHighVoltage;
            maxHv && maxHv->HasReadAccess() == VARIANT_TRUE) {
            info.limits.maxValidKv = static_cast<double>(maxHv->MonitorValue);
        }
        if (auto tc = tube_->TargetCurrent; tc && tc->HasReadAccess() == VARIANT_TRUE) {
            info.limits.minCurrentMicroAmp = static_cast<double>(tc->DemandLowerLimit);
            info.limits.maxCurrentMicroAmp = static_cast<double>(tc->DemandUpperLimit);
        } else if (auto ec = tube_->EmissionCurrent; ec && ec->HasReadAccess() == VARIANT_TRUE) {
            info.limits.minCurrentMicroAmp = static_cast<double>(ec->DemandLowerLimit);
            info.limits.maxCurrentMicroAmp = static_cast<double>(ec->DemandUpperLimit);
        }
        if (auto tp = tube_->TargetPower; tp && tp->HasReadAccess() == VARIANT_TRUE) {
            info.limits.minPowerWatts = static_cast<double>(tp->DemandLowerLimit);
            info.limits.maxPowerWatts = static_cast<double>(tp->DemandUpperLimit);
        }

        if (auto su = tube_->StartUp) {
            info.supportsStartUp = (su->IsNotSupported() != VARIANT_TRUE);
            if (su->HasReadAccess() == VARIANT_TRUE) {
                info.limits.startUpLimitedKvMin = static_cast<double>(su->LimitedKVMin);
                info.limits.startUpLimitedKvMax = static_cast<double>(su->LimitedKVMax);
            }
        }
        if (auto rf = tube_->Refresh) {
            info.supportsRefresh = (rf->IsNotSupported() != VARIANT_TRUE);
            info.supportsSmartRefresh = info.supportsRefresh;
            if (rf->HasReadAccess() == VARIANT_TRUE) {
                info.limits.refreshLimitedKvMin = static_cast<double>(rf->LimitedKVMin);
                info.limits.refreshLimitedKvMax = static_cast<double>(rf->LimitedKVMax);
            }
        }
        if (auto fa = tube_->FilamentAdjust) {
            info.supportsFilamentAdjust = (fa->IsNotSupported() != VARIANT_TRUE);
        }
        if (auto ca = tube_->CenterActive) {
            info.supportsCenterActive = (ca->IsNotSupported() != VARIANT_TRUE);
        }
        if (auto call = tube_->CenterAll) {
            info.supportsCenterAll = (call->IsNotSupported() != VARIANT_TRUE);
        }
    }

    void readTelemetry(const DeviceInfo &info, Telemetry &t,
                       bool allowGraceCarryover = false) {
        if (!tube_) {
            t.fresh = false;
            t.xrayActualOn = std::nullopt;
            return;
        }
        const Telemetry prev = t;
        t.isInitialized = (tube_->IsInitialized == VARIANT_TRUE);
        t.tubeState = mapTubeState(
            static_cast<XRAYWorXBase::TubeStates>(getDispLong(tube_, L"TubeState", -1)));

        auto hv = tube_->HighVoltage;
        auto tc = tube_->TargetCurrent;
        auto ec = tube_->EmissionCurrent;
        auto tp = tube_->TargetPower;
        auto xoc = tube_->XrayOutControl;
        auto onCmd = tube_->XRayOn;
        auto offCmd = tube_->XRayOff;

        if (xoc && xoc->HasReadAccess() == VARIANT_TRUE) {
            t.activeControlMode = mapOutControl(
                static_cast<XRAYWorXBase::XrayOutControls>(getDispLong(xoc, L"MonitorValue")));
        }
        auto activeCur = (t.activeControlMode == OutControlMode::EmissionCurrent && ec)
                             ? ec
                             : ((t.activeControlMode == OutControlMode::TargetPower && tp)
                                    ? tp
                                    : ((tc && tc->HasReadAccess() == VARIANT_TRUE)
                                           ? tc
                                           : ((ec && ec->HasReadAccess() == VARIANT_TRUE) ? ec : tc)));

        t.hvAccess = hv ? mapAccessState(static_cast<XRAYWorXBase::AccessStates>(
                              getDispLong(hv, L"IsAccessible")))
                        : AccessState::NotSupported;
        t.currentAccess =
            activeCur ? mapAccessState(static_cast<XRAYWorXBase::AccessStates>(
                            getDispLong(activeCur, L"IsAccessible")))
                      : AccessState::NotSupported;
        t.xrayOnAccess = onCmd ? mapAccessState(static_cast<XRAYWorXBase::AccessStates>(
                                     getDispLong(onCmd, L"IsAccessible")))
                               : AccessState::NotSupported;
        t.xrayOffAccess = offCmd ? mapAccessState(static_cast<XRAYWorXBase::AccessStates>(
                                       getDispLong(offCmd, L"IsAccessible")))
                                 : AccessState::NotSupported;

        const bool hvRead = hv && hv->HasReadAccess() == VARIANT_TRUE;
        const bool hvWrite = hv && hv->HasReadWriteAccess() == VARIANT_TRUE;
        const bool curRead = activeCur && activeCur->HasReadAccess() == VARIANT_TRUE;
        const bool curWrite = activeCur && activeCur->HasReadWriteAccess() == VARIANT_TRUE;
        const bool onRead = onCmd && onCmd->HasReadAccess() == VARIANT_TRUE;
        const bool offRead = offCmd && offCmd->HasReadAccess() == VARIANT_TRUE;
        const bool onWrite = onCmd && onCmd->HasReadWriteAccess() == VARIANT_TRUE;
        const bool offWrite = offCmd && offCmd->HasReadWriteAccess() == VARIANT_TRUE;

        t.hasReadAccess = hvRead && onRead && offRead;
        t.hasReadWriteAccess = hvWrite && curWrite && onWrite && offWrite;

        if (hvRead) {
            t.demandKv = static_cast<double>(hv->PcDemandValue);
            t.plcDemandKv = static_cast<double>(hv->PlcDemandValue);
            t.actualKv = static_cast<double>(hv->MonitorValue);
            t.hvStable = (hv->Stable == VARIANT_TRUE);
        }
        const bool tpRead = tp && tp->HasReadAccess() == VARIANT_TRUE;
        if (tpRead) {
            t.demandPowerWatts = static_cast<double>(tp->PcDemandValue);
            t.actualPowerWatts = static_cast<double>(tp->MonitorValue);
        }
        if (curRead) {
            t.currentStable = (activeCur->Stable == VARIANT_TRUE);
        }
        // Always populate *CurrentMicroAmp from a current channel (never from TargetPower in Watts!).
        auto currentChannel = (t.activeControlMode == OutControlMode::EmissionCurrent && ec &&
                               ec->HasReadAccess() == VARIANT_TRUE)
                                  ? ec
                                  : ((tc && tc->HasReadAccess() == VARIANT_TRUE)
                                         ? tc
                                         : ((ec && ec->HasReadAccess() == VARIANT_TRUE) ? ec : nullptr));
        if (currentChannel) {
            t.demandCurrentMicroAmp = static_cast<double>(currentChannel->PcDemandValue);
            t.plcDemandCurrentMicroAmp = static_cast<double>(currentChannel->PlcDemandValue);
            t.actualCurrentMicroAmp = static_cast<double>(currentChannel->MonitorValue);
        }
        if (t.activeControlMode == OutControlMode::TargetPower && tpRead) {
            if (t.demandKv > 0.0) {
                t.demandCurrentMicroAmp = t.demandPowerWatts * 1000.0 / t.demandKv;
            }
            if (t.plcDemandKv > 0.0) {
                t.plcDemandCurrentMicroAmp =
                    static_cast<double>(tp->PlcDemandValue) * 1000.0 / t.plcDemandKv;
            }
            if (!currentChannel && t.actualKv > 0.0) {
                t.actualCurrentMicroAmp = t.actualPowerWatts * 1000.0 / t.actualKv;
            }
        } else {
            t.demandPowerWatts = t.demandKv * (t.demandCurrentMicroAmp / 1000.0);
            if (!tpRead) {
                t.actualPowerWatts = t.actualKv * (t.actualCurrentMicroAmp / 1000.0);
            }
        }

        // Strict X-COM contract: actual emission state is known ONLY when both XRayOn
        // and XRayOff MonitorValues have read access.
        if (onRead && offRead) {
            const bool monOn = (onCmd->MonitorValue == VARIANT_TRUE);
            const bool monOff = (offCmd->MonitorValue == VARIANT_TRUE);
            if (!monOn && monOff) {
                t.xrayActualOn = false;
            } else {
                t.xrayActualOn = true;
            }
        } else {
            t.xrayActualOn = std::nullopt;
        }

        if (auto xr = tube_->XrayReady; xr && xr->HasReadAccess() == VARIANT_TRUE) {
            t.xrayReady = (xr->MonitorValue == VARIANT_TRUE);
        } else {
            t.xrayReady = false;
        }
        if (auto xrw = tube_->XrayReadyWithoutAutoFunc;
            xrw && xrw->HasReadAccess() == VARIANT_TRUE) {
            t.xrayReadyWithoutAutoFunc = (xrw->MonitorValue == VARIANT_TRUE);
        } else {
            t.xrayReadyWithoutAutoFunc = false;
        }

        const bool ilRead = [&]() {
            if (auto il = tube_->Interlock; il && il->HasReadAccess() == VARIANT_TRUE) {
                t.interlockOk = (il->MonitorValue == VARIANT_TRUE);
                return true;
            }
            t.interlockOk = false;
            return false;
        }();

        bool vacRead = true;
        if (info.configuredVacuum) {
            if (auto vac = tube_->VacuumOk; vac && vac->HasReadAccess() == VARIANT_TRUE) {
                t.vacuumOk = (vac->MonitorValue == VARIANT_TRUE);
            } else {
                t.vacuumOk = false;
                vacRead = false;
            }
            if (auto vv = tube_->VacuumValue; vv && vv->HasReadAccess() == VARIANT_TRUE) {
                t.vacuumValue = static_cast<double>(vv->MonitorValue);
            }
        } else {
            t.vacuumOk = true;
        }

        if (info.configuredCooling1) {
            auto c1 = tube_->CoolingOk;
            t.cooling1Ok = c1 && c1->HasReadAccess() == VARIANT_TRUE &&
                           c1->MonitorValue == VARIANT_TRUE;
        } else {
            t.cooling1Ok = true;
        }
        if (info.configuredCooling2) {
            auto c2 = tube_->CoolingTwoOk;
            t.cooling2Ok = c2 && c2->HasReadAccess() == VARIANT_TRUE &&
                           c2->MonitorValue == VARIANT_TRUE;
        } else {
            t.cooling2Ok = true;
        }

        if (auto fo = tube_->Flashover; fo && fo->HasReadAccess() == VARIANT_TRUE) {
            t.flashoverCount = static_cast<std::uint32_t>(fo->Count);
            t.isLockingXray = (fo->IsLockingXray == VARIANT_TRUE);
        }

        if (auto sw = tube_->StatusWord; sw && sw->HasReadAccess() == VARIANT_TRUE) {
            t.statusWord = static_cast<std::uint32_t>(getDispLong(sw, L"StatusWord"));
            t.startupCompleted = (sw->StartupOk == VARIANT_TRUE);
        } else {
            t.startupCompleted =
                (t.tubeState == TubeState::Operational ||
                 t.tubeState == TubeState::LimitedOpNoFilAdj ||
                 t.tubeState == TubeState::LimitedOpFilAdj);
        }

        if (auto aci = tube_->AutoCommandInfo; aci && aci->HasReadAccess() == VARIANT_TRUE) {
            if (auto su = aci->StartUp)
                t.startUpAction = mapActionInfo(static_cast<XRAYWorXBase::CommandActionInfo>(
                    getDispLong(su, L"ActionInfo")));
            if (auto rf = aci->Refresh)
                t.refreshAction = mapActionInfo(static_cast<XRAYWorXBase::CommandActionInfo>(
                    getDispLong(rf, L"ActionInfo")));
            if (auto fa = aci->FilamentAdjust)
                t.filamentAdjustAction = mapActionInfo(
                    static_cast<XRAYWorXBase::CommandActionInfo>(
                        getDispLong(fa, L"ActionInfo")));
            if (auto ca = aci->CenterActive)
                t.centerActiveAction = mapActionInfo(
                    static_cast<XRAYWorXBase::CommandActionInfo>(
                        getDispLong(ca, L"ActionInfo")));
        }

        const bool baseFresh = t.isInitialized && t.hasReadAccess &&
                               t.tubeState != TubeState::NotConnected;
        const auto nowMono = Clock::now();
        if (baseFresh) {
            lastFreshAt_ = nowMono;
            t.fresh = true;
            t.updatedAtMono = nowMono;
            t.updatedAt = std::chrono::system_clock::now();
        } else {
            const bool expired =
                opts_.staleThreshold.count() <= 0 || lastFreshAt_ == Clock::time_point{} ||
                (nowMono - lastFreshAt_) > opts_.staleThreshold;
            if (allowGraceCarryover && !expired) {
                // N5: Transient COM/PLC refresh blip within staleThreshold: retain last known
                // safety/emission booleans ONLY for channels whose HasReadAccess dipped, and
                // NEVER advance updatedAtMono (keep prev.updatedAtMono = lastFreshAt_) so
                // Source::tick() cannot extend lastFreshMono during sustained read failure.
                t.fresh = prev.fresh;
                t.updatedAtMono = lastFreshAt_;
                if (!(onRead && offRead)) {
                    t.xrayActualOn = prev.xrayActualOn;
                }
                if (!ilRead) {
                    t.interlockOk = prev.interlockOk;
                }
                if (info.configuredVacuum && !vacRead) {
                    t.vacuumOk = prev.vacuumOk;
                }
            } else {
                t.fresh = false;
                if (expired) {
                    t.xrayActualOn = std::nullopt;
                }
            }
        }
        if (telemetryPublishCb_) {
            telemetryPublishCb_(t);
        }
    }

    template <typename AutoCmdPtr>
    void inspectAutoCommand(const AutoCmdPtr &cmd,
                            MaintenanceProgress &maintenance,
                            Telemetry &telemetry) {
        if (!cmd) {
            maintenance.active = false;
            maintenance.commandState = CommandState::Error;
            maintenance.errorMessage = "Auto-command COM object became null";
            activeMaint_.reset();
            return;
        }
        const auto st = mapCommandState(
            static_cast<XRAYWorXBase::CommandStates>(getDispLong(cmd, L"State")));
        const bool isActive = (cmd->IsActive == VARIANT_TRUE);
        const double prog =
            cmd->HasReadAccess() == VARIANT_TRUE ? static_cast<double>(cmd->MonitorValue) : 0.0;
        const unsigned long errCode = cmd->ErrorCode;

        maintenance.commandState = st;
        maintenance.progressPercent = std::clamp(prog, 0.0, 100.0);
        maintenance.errorCode = static_cast<std::uint32_t>(errCode);
        telemetry.lastCommandState = st;

        if (st == CommandState::Acknowledged || st == CommandState::Busy || isActive) {
            activeMaint_->sawNonOk = true;
            maintenance.active = true;
            return;
        }
        if (prog < 99.5 &&
            (activeMaint_->initialProgress >= 99.5 || prog < activeMaint_->initialProgress - 0.5)) {
            activeMaint_->sawProgressReset = true;
        }
        if (st == CommandState::Error || st == CommandState::Warning) {
            maintenance.active = false;
            maintenance.errorMessage = lookupErrorInfo(errCode);
            activeMaint_.reset();
            return;
        }
        // CommandState::Ok: complete ONLY after observing a real transition away from
        // the prior Ok state, a progress reset, or a targeted event from THIS auto-command
        // (never from stale MonitorValue >= 99.5 or unrelated sub-object events).
        if (st == CommandState::Ok && !isActive &&
            (activeMaint_->sawNonOk || activeMaint_->sawTargetEvent ||
             activeMaint_->sawProgressReset)) {
            maintenance.active = false;
            maintenance.progressPercent = 100.0;
            activeMaint_.reset();
        }
    }

    void pollActiveMaintenance(MaintenanceProgress &maintenance, Telemetry &telemetry) {
        if (!activeMaint_.has_value()) return;
        switch (activeMaint_->kind) {
        case AutoFunction::StartUp:
            inspectAutoCommand(tube_->StartUp, maintenance, telemetry);
            break;
        case AutoFunction::Refresh:
        case AutoFunction::SmartRefresh:
            inspectAutoCommand(tube_->Refresh, maintenance, telemetry);
            break;
        case AutoFunction::FilamentAdjust:
            inspectAutoCommand(tube_->FilamentAdjust, maintenance, telemetry);
            break;
        case AutoFunction::CenterActive:
            inspectAutoCommand(tube_->CenterActive, maintenance, telemetry);
            break;
        case AutoFunction::CenterAll:
            inspectAutoCommand(tube_->CenterAll, maintenance, telemetry);
            break;
        }
    }

    ConnectionOptions opts_;
    HMODULE module_ = nullptr;
    XRAYWorXBaseCOM::ITubeLoaderCOMPtr loader_;
    XRAYWorXBaseCOM::ITubeInterfacePtr tube_;
    std::vector<SinkBinding> sinks_;
    bool ownsSession_ = false;
    bool connected_ = false;
    bool initializedEvent_ = false;
    bool dirtyEvent_ = false;
    unsigned long interfaceErrorCode_ = 0;
    std::string interfaceErrorText_;
    Clock::time_point lastFreshAt_{};
    std::optional<ActiveMaintenance> activeMaint_;
    std::atomic<bool> interruptRequested_{false};
    TelemetryPublishCallback telemetryPublishCb_;
};

} // namespace

std::unique_ptr<Backend> makeComBackend() {
    return std::make_unique<ComBackend>();
}

bool isComBackendAvailable() noexcept {
    return true;
}

} // namespace xrayworx
