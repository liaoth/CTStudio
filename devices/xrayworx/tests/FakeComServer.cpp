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

#include <atomic>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct FakeConfig {
    bool delayInit = false;
    bool failInitWithError = false;
    unsigned long initErrorCode = 4201;
    bool ackOnlyMode = false;
    bool readAccess = true;
    bool writeAccess = true;
    bool unreadableXrayOff = false;
    bool interlockOk = true;
    bool vacuumOk = true;
};

struct FakeState {
    std::mutex mutex;
    FakeConfig cfg;
    std::string serial = "XRW-FAKE-300-99";
    std::string ip = "192.168.10.50";
    bool initialized = false;
    int initPollCountdown = 0;
    XRAYWorXBase::TubeStates tubeState = XRAYWorXBase::TubeStates_WaitingForStartUp;
    bool startupDone = false;
    float hvDemand = 100.0f;
    float hvActual = 0.0f;
    float curDemand = 100.0f;
    float curActual = 0.0f;
    XRAYWorXBase::XrayOutControls xoc = XRAYWorXBase::XrayOutControls_TargetCurrentControl;
    bool xrayOnMon = false;
    bool xrayOffMon = true;
    bool xrayReady = false;
    unsigned long flashoverCount = 0;
    bool lockingXray = false;
    XRAYWorXBase::CommandStates autoCmdState = XRAYWorXBase::CommandStates_OK;
    float autoCmdProgress = 0.0f;
    int autoCmdPollSteps = 0;
    float limitedKv = 0.0f;
    std::string customDefaultPath;
    std::string customAppPath;
    std::string customUserPath;
};

FakeState gState;
std::atomic<int> gActiveSinks{0};
ITypeLib *gTypeLib = nullptr;
std::mutex gTlbMutex;

ITypeInfo *loadTypeInfo(REFIID iid) {
    std::lock_guard lock(gTlbMutex);
    if (!gTypeLib) {
        std::filesystem::path p(XRAYWORX_TLB_DIR);
        p /= L"XRAYWorXBaseCOM.tlb";
        if (FAILED(LoadTypeLibEx(p.c_str(), REGKIND_NONE, &gTypeLib))) {
            return nullptr;
        }
    }
    ITypeInfo *ti = nullptr;
    if (FAILED(gTypeLib->GetTypeInfoOfGuid(iid, &ti))) {
        return nullptr;
    }
    return ti;
}

std::string bstrToUtf8(BSTR b) {
    if (!b) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, b, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string s(static_cast<std::size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, b, -1, s.data(), len - 1, nullptr, nullptr);
    return s;
}

BSTR utf8ToBstr(const std::string &s) {
    if (s.empty()) return SysAllocString(L"");
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
    return SysAllocStringLen(w.data(), static_cast<UINT>(w.size()));
}

class FakeConnectionPoint final : public IConnectionPoint {
public:
    FakeConnectionPoint(IConnectionPointContainer *parent, REFIID eventIid)
        : parent_(parent), eventIid_(eventIid) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IConnectionPoint)) {
            *ppv = static_cast<IConnectionPoint *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_.fetch_add(1) + 1);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const long next = ref_.fetch_sub(1) - 1;
        if (next == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(next);
    }

    HRESULT STDMETHODCALLTYPE GetConnectionInterface(IID *pIID) override {
        if (!pIID) return E_POINTER;
        *pIID = eventIid_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetConnectionPointContainer(IConnectionPointContainer **ppCPC) override {
        if (!ppCPC) return E_POINTER;
        *ppCPC = parent_;
        if (parent_) parent_->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Advise(IUnknown *pUnkSink, DWORD *pdwCookie) override {
        if (!pUnkSink || !pdwCookie) return E_POINTER;
        IDispatch *disp = nullptr;
        HRESULT hr = pUnkSink->QueryInterface(eventIid_, reinterpret_cast<void **>(&disp));
        if (FAILED(hr)) {
            hr = pUnkSink->QueryInterface(IID_IDispatch, reinterpret_cast<void **>(&disp));
        }
        if (FAILED(hr) || !disp) return CONNECT_E_CANNOTCONNECT;
        std::lock_guard lock(mu_);
        const DWORD cookie = ++nextCookie_;
        sinks_[cookie] = disp;
        gActiveSinks.fetch_add(1);
        *pdwCookie = cookie;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Unadvise(DWORD dwCookie) override {
        IDispatch *disp = nullptr;
        {
            std::lock_guard lock(mu_);
            auto it = sinks_.find(dwCookie);
            if (it == sinks_.end()) return CONNECT_E_NOCONNECTION;
            disp = it->second;
            sinks_.erase(it);
            gActiveSinks.fetch_sub(1);
        }
        if (disp) disp->Release();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumConnections(IEnumConnections **) override {
        return E_NOTIMPL;
    }

    void fire(DISPID dispId, unsigned long arg0 = 0, bool hasArg = false) {
        std::vector<IDispatch *> copy;
        {
            std::lock_guard lock(mu_);
            for (auto &[k, v] : sinks_) {
                if (v) {
                    v->AddRef();
                    copy.push_back(v);
                }
            }
        }
        VARIANT arg{};
        VariantInit(&arg);
        DISPPARAMS dp{};
        if (hasArg) {
            arg.vt = VT_UI4;
            arg.ulVal = arg0;
            dp.rgvarg = &arg;
            dp.cArgs = 1;
        }
        for (auto *d : copy) {
            d->Invoke(dispId, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &dp, nullptr,
                      nullptr, nullptr);
            d->Release();
        }
    }

private:
    ~FakeConnectionPoint() {
        for (auto &[k, v] : sinks_) {
            if (v) {
                v->Release();
                gActiveSinks.fetch_sub(1);
            }
        }
    }

    std::atomic<long> ref_{1};
    IConnectionPointContainer *parent_ = nullptr;
    IID eventIid_;
    std::mutex mu_;
    DWORD nextCookie_ = 0;
    std::map<DWORD, IDispatch *> sinks_;
};

class FakeDispBase : public IDispatch, public IConnectionPointContainer {
public:
    FakeDispBase(REFIID primaryIid, const IID *eventIid = nullptr)
        : primaryIid_(primaryIid), ti_(loadTypeInfo(primaryIid)) {
        if (eventIid) {
            eventIid_ = *eventIid;
            hasEvents_ = true;
            cp_ = new FakeConnectionPoint(this, eventIid_);
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDispatch) ||
            IsEqualIID(riid, primaryIid_)) {
            *ppv = static_cast<IDispatch *>(this);
            AddRef();
            return S_OK;
        }
        if (hasEvents_ && IsEqualIID(riid, IID_IConnectionPointContainer)) {
            *ppv = static_cast<IConnectionPointContainer *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_.fetch_add(1) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const long next = ref_.fetch_sub(1) - 1;
        if (next == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(next);
    }

    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT *pctinfo) override {
        if (pctinfo) *pctinfo = ti_ ? 1 : 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo **ppTInfo) override {
        if (!ppTInfo || !ti_) return E_NOTIMPL;
        ti_->AddRef();
        *ppTInfo = ti_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR *rgszNames, UINT cNames,
                                            LCID, DISPID *rgDispId) override {
        if (!ti_) return E_NOTIMPL;
        return ti_->GetIDsOfNames(rgszNames, cNames, rgDispId);
    }

    HRESULT STDMETHODCALLTYPE Invoke(DISPID dispIdMember, REFIID, LCID, WORD wFlags,
                                     DISPPARAMS *pDispParams, VARIANT *pVarResult,
                                     EXCEPINFO *, UINT *) override {
        std::string name = resolveName(dispIdMember);
        if (pVarResult) VariantInit(pVarResult);
        return handleInvoke(name, wFlags, pDispParams, pVarResult);
    }

    HRESULT STDMETHODCALLTYPE EnumConnectionPoints(IEnumConnectionPoints **) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE FindConnectionPoint(REFIID riid,
                                                  IConnectionPoint **ppCP) override {
        if (!ppCP) return E_POINTER;
        if (hasEvents_ && cp_ && IsEqualIID(riid, eventIid_)) {
            cp_->AddRef();
            *ppCP = cp_;
            return S_OK;
        }
        *ppCP = nullptr;
        return CONNECT_E_NOCONNECTION;
    }

    void fireEvent(DISPID dispId, unsigned long arg0 = 0, bool hasArg = false) {
        if (cp_) cp_->fire(dispId, arg0, hasArg);
    }

protected:
    virtual ~FakeDispBase() {
        if (cp_) cp_->Release();
        if (ti_) ti_->Release();
    }

    virtual HRESULT handleInvoke(const std::string &name, WORD wFlags,
                                 DISPPARAMS *params, VARIANT *res) = 0;

    static void setBool(VARIANT *res, bool v) {
        if (!res) return;
        res->vt = VT_BOOL;
        res->boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
    }
    static void setI4(VARIANT *res, long v) {
        if (!res) return;
        res->vt = VT_I4;
        res->lVal = v;
    }
    static void setR4(VARIANT *res, float v) {
        if (!res) return;
        res->vt = VT_R4;
        res->fltVal = v;
    }
    static void setBstr(VARIANT *res, const std::string &s) {
        if (!res) return;
        res->vt = VT_BSTR;
        res->bstrVal = utf8ToBstr(s);
    }
    static void setDispatch(VARIANT *res, IDispatch *d) {
        if (!res) return;
        res->vt = VT_DISPATCH;
        res->pdispVal = d;
        if (d) d->AddRef();
    }

    static float extractFloat(const VARIANT &v) {
        if (v.vt == VT_R4) return v.fltVal;
        if (v.vt == VT_R8) return static_cast<float>(v.dblVal);
        if (v.vt == VT_I4) return static_cast<float>(v.lVal);
        if (v.vt == (VT_R4 | VT_BYREF) && v.pfltVal) return *v.pfltVal;
        if (v.vt == (VT_R8 | VT_BYREF) && v.pdblVal) return static_cast<float>(*v.pdblVal);
        return 0.0f;
    }

    static bool handleCommonAccess(const std::string &name, VARIANT *res, bool readOk,
                                   bool writeOk) {
        if (name == "HasReadAccess") {
            setBool(res, readOk);
            return true;
        }
        if (name == "HasReadWriteAccess") {
            setBool(res, readOk && writeOk);
            return true;
        }
        if (name == "IsAccessDenied") {
            setBool(res, !readOk);
            return true;
        }
        if (name == "IsNotSupported") {
            setBool(res, false);
            return true;
        }
        if (name == "IsAccessible") {
            const long acc = !readOk ? XRAYWorXBase::AccessStates_Denied
                                     : (writeOk ? XRAYWorXBase::AccessStates_ReadWrite
                                                : XRAYWorXBase::AccessStates_ReadOnly);
            setI4(res, acc);
            return true;
        }
        return false;
    }

private:
    std::string resolveName(DISPID dispId) {
        auto it = nameCache_.find(dispId);
        if (it != nameCache_.end()) return it->second;
        if (!ti_) return {};
        BSTR b = nullptr;
        UINT cnt = 0;
        if (SUCCEEDED(ti_->GetNames(dispId, &b, 1, &cnt)) && cnt > 0 && b) {
            std::string s = bstrToUtf8(b);
            SysFreeString(b);
            nameCache_[dispId] = s;
            return s;
        }
        return {};
    }

    std::atomic<long> ref_{1};
    IID primaryIid_;
    ITypeInfo *ti_ = nullptr;
    IID eventIid_{};
    bool hasEvents_ = false;
    FakeConnectionPoint *cp_ = nullptr;
    std::unordered_map<DISPID, std::string> nameCache_;
};

class FakeIpEntry final : public FakeDispBase {
public:
    FakeIpEntry() : FakeDispBase(__uuidof(XRAYWorXBaseCOM::IIpEntryCOM)) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD, DISPPARAMS *, VARIANT *res) override {
        std::lock_guard lock(gState.mutex);
        if (name == "Ip") { setBstr(res, gState.ip); return S_OK; }
        if (name == "name") { setBstr(res, "FakeTube"); return S_OK; }
        return DISP_E_MEMBERNOTFOUND;
    }
};

class FakeErrorInfo final : public FakeDispBase {
public:
    explicit FakeErrorInfo(unsigned long code)
        : FakeDispBase(__uuidof(XRAYWorXBaseCOM::IErrorInfoCOM)), code_(code) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD, DISPPARAMS *, VARIANT *res) override {
        if (name == "ErrorMessage") {
            setBstr(res, "Fake PLC error #" + std::to_string(code_));
            return S_OK;
        }
        if (name == "ErrorHelp") {
            setBstr(res, "Check interlock and PLC state");
            return S_OK;
        }
        return DISP_E_MEMBERNOTFOUND;
    }
    unsigned long code_;
};

class FakeMonitorBool final : public FakeDispBase {
public:
    enum class Kind { XrayReady, XrayReadyNoAuto, Interlock, VacuumOk, Cooling1, Cooling2 };
    explicit FakeMonitorBool(Kind k)
        : FakeDispBase(__uuidof(XRAYWorXBaseCOM::ITubeMonitorBool),
                       &__uuidof(XRAYWorXBaseCOM::ITubeMonitorBoolEvents)),
          kind_(k) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD, DISPPARAMS *, VARIANT *res) override {
        std::lock_guard lock(gState.mutex);
        if (handleCommonAccess(name, res, gState.cfg.readAccess, false)) return S_OK;
        if (name == "MonitorValue") {
            bool val = true;
            switch (kind_) {
            case Kind::XrayReady:
            case Kind::XrayReadyNoAuto: val = gState.xrayReady; break;
            case Kind::Interlock: val = gState.cfg.interlockOk; break;
            case Kind::VacuumOk: val = gState.cfg.vacuumOk; break;
            case Kind::Cooling1:
            case Kind::Cooling2: val = true; break;
            }
            setBool(res, val);
            return S_OK;
        }
        return DISP_E_MEMBERNOTFOUND;
    }
    Kind kind_;
};

class FakeMonitorSingle final : public FakeDispBase {
public:
    explicit FakeMonitorSingle(float val)
        : FakeDispBase(__uuidof(XRAYWorXBaseCOM::ITubeMonitorSingle),
                       &__uuidof(XRAYWorXBaseCOM::ITubeMonitorSingleEvents)),
          val_(val) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD, DISPPARAMS *, VARIANT *res) override {
        std::lock_guard lock(gState.mutex);
        if (handleCommonAccess(name, res, gState.cfg.readAccess, false)) return S_OK;
        if (name == "MonitorValue") { setR4(res, val_); return S_OK; }
        if (name == "Stable") { setBool(res, true); return S_OK; }
        return DISP_E_MEMBERNOTFOUND;
    }
    float val_;
};

class FakeCmdSingle final : public FakeDispBase {
public:
    enum class Channel { HighVoltage, TargetCurrent, EmissionCurrent, TargetPower };
    explicit FakeCmdSingle(Channel ch)
        : FakeDispBase(__uuidof(XRAYWorXBaseCOM::ITubeCommandSingle),
                       &__uuidof(XRAYWorXBaseCOM::ITubeCommandSingleEvents)),
          ch_(ch) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD wFlags, DISPPARAMS *params,
                         VARIANT *res) override {
        std::lock_guard lock(gState.mutex);
        if (handleCommonAccess(name, res, gState.cfg.readAccess, gState.cfg.writeAccess))
            return S_OK;
        if (name == "DemandLowerLimit") {
            setR4(res, ch_ == Channel::HighVoltage ? 20.0f : (ch_ == Channel::TargetPower ? 0.5f : 5.0f));
            return S_OK;
        }
        if (name == "DemandUpperLimit") {
            setR4(res, ch_ == Channel::HighVoltage ? 300.0f : (ch_ == Channel::TargetPower ? 300.0f : 1000.0f));
            return S_OK;
        }
        if (name == "PcDemandValue") {
            if (wFlags & DISPATCH_PROPERTYPUT) {
                if (params && params->cArgs > 0) {
                    const float v = extractFloat(params->rgvarg[0]);
                    if (ch_ == Channel::HighVoltage) gState.hvDemand = v;
                    else if (ch_ != Channel::TargetPower) gState.curDemand = v;
                    if (gState.xrayOnMon) {
                        gState.hvActual = gState.hvDemand;
                        gState.curActual = gState.curDemand;
                    }
                }
                return S_OK;
            }
            const float v = ch_ == Channel::HighVoltage ? gState.hvDemand
                          : (ch_ == Channel::TargetPower ? gState.hvDemand * gState.curDemand / 1000.0f
                                                         : gState.curDemand);
            setR4(res, v);
            return S_OK;
        }
        if (name == "PlcDemandValue") {
            const float v = ch_ == Channel::HighVoltage ? gState.hvDemand
                          : (ch_ == Channel::TargetPower ? gState.hvDemand * gState.curDemand / 1000.0f
                                                         : gState.curDemand);
            setR4(res, v);
            return S_OK;
        }
        if (name == "MonitorValue") {
            const float v = ch_ == Channel::HighVoltage ? gState.hvActual
                          : (ch_ == Channel::TargetPower ? gState.hvActual * gState.curActual / 1000.0f
                                                         : gState.curActual);
            setR4(res, v);
            return S_OK;
        }
        if (name == "Stable") { setBool(res, true); return S_OK; }
        if (name == "IsLimited") { setBool(res, false); return S_OK; }
        if (name == "State") { setI4(res, XRAYWorXBase::CommandStates_OK); return S_OK; }
        if (name == "ErrorCode") { setI4(res, 0); return S_OK; }
        return DISP_E_MEMBERNOTFOUND;
    }
    Channel ch_;
};

class FakeCmdXoc final : public FakeDispBase {
public:
    FakeCmdXoc()
        : FakeDispBase(__uuidof(XRAYWorXBaseCOM::ITubeCommandXoc),
                       &__uuidof(XRAYWorXBaseCOM::ITubeCommandXocEvents)) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD wFlags, DISPPARAMS *params,
                         VARIANT *res) override {
        std::lock_guard lock(gState.mutex);
        if (handleCommonAccess(name, res, gState.cfg.readAccess, gState.cfg.writeAccess))
            return S_OK;
        if (name == "PcDemandValue") {
            if (wFlags & DISPATCH_PROPERTYPUT) {
                if (params && params->cArgs > 0) {
                    gState.xoc = static_cast<XRAYWorXBase::XrayOutControls>(params->rgvarg[0].lVal);
                }
                return S_OK;
            }
            setI4(res, gState.xoc);
            return S_OK;
        }
        if (name == "PlcDemandValue" || name == "MonitorValue") {
            setI4(res, gState.xoc);
            return S_OK;
        }
        if (name == "State") { setI4(res, XRAYWorXBase::CommandStates_OK); return S_OK; }
        if (name == "ErrorCode") { setI4(res, 0); return S_OK; }
        return DISP_E_MEMBERNOTFOUND;
    }
};

class FakeCmdBool final : public FakeDispBase {
public:
    explicit FakeCmdBool(bool isOnCmd)
        : FakeDispBase(__uuidof(XRAYWorXBaseCOM::ITubeCommandBool),
                       &__uuidof(XRAYWorXBaseCOM::ITubeCommandBoolEvents)),
          isOnCmd_(isOnCmd) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD wFlags, DISPPARAMS *params,
                         VARIANT *res) override {
        std::lock_guard lock(gState.mutex);
        const bool readOk = gState.cfg.readAccess && (!gState.cfg.unreadableXrayOff);
        if (handleCommonAccess(name, res, readOk, gState.cfg.writeAccess)) return S_OK;
        if (name == "PcDemandValue") {
            if (wFlags & DISPATCH_PROPERTYPUT) {
                const bool trig = params && params->cArgs > 0 &&
                                  params->rgvarg[0].boolVal == VARIANT_TRUE;
                if (trig) {
                    if (isOnCmd_) {
                        if (!gState.cfg.ackOnlyMode) {
                            gState.xrayOnMon = true;
                            gState.xrayOffMon = false;
                            gState.xrayReady = true;
                            gState.hvActual = gState.hvDemand;
                            gState.curActual = gState.curDemand;
                        }
                    } else {
                        gState.xrayOnMon = false;
                        gState.xrayOffMon = true;
                        gState.xrayReady = false;
                        gState.hvActual = 0.0f;
                        gState.curActual = 0.0f;
                    }
                }
                return S_OK;
            }
            setBool(res, isOnCmd_ ? gState.xrayOnMon : gState.xrayOffMon);
            return S_OK;
        }
        if (name == "MonitorValue") {
            setBool(res, isOnCmd_ ? gState.xrayOnMon : gState.xrayOffMon);
            return S_OK;
        }
        if (name == "State") {
            const auto st = (isOnCmd_ && gState.cfg.ackOnlyMode)
                                ? XRAYWorXBase::CommandStates_Acknowledged
                                : XRAYWorXBase::CommandStates_OK;
            setI4(res, st);
            return S_OK;
        }
        if (name == "ErrorCode") { setI4(res, 0); return S_OK; }
        return DISP_E_MEMBERNOTFOUND;
    }
    bool isOnCmd_;
};

class FakeFlashover final : public FakeDispBase {
public:
    FakeFlashover()
        : FakeDispBase(__uuidof(XRAYWorXBaseCOM::IFlashoverCOM),
                       &__uuidof(XRAYWorXBaseCOM::IFlashoverCOMEvents)) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD, DISPPARAMS *, VARIANT *res) override {
        std::lock_guard lock(gState.mutex);
        if (handleCommonAccess(name, res, gState.cfg.readAccess, false)) return S_OK;
        if (name == "Count") { setI4(res, static_cast<long>(gState.flashoverCount)); return S_OK; }
        if (name == "IsLockingXray") { setBool(res, gState.lockingXray); return S_OK; }
        return DISP_E_MEMBERNOTFOUND;
    }
};

class FakeStatusWord final : public FakeDispBase {
public:
    FakeStatusWord()
        : FakeDispBase(__uuidof(XRAYWorXBaseCOM::IStatusWordCOM),
                       &__uuidof(XRAYWorXBaseCOM::IStatusWordCOMEvents)) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD, DISPPARAMS *, VARIANT *res) override {
        std::lock_guard lock(gState.mutex);
        if (handleCommonAccess(name, res, gState.cfg.readAccess, false)) return S_OK;
        if (name == "StartupOk") { setBool(res, gState.startupDone); return S_OK; }
        if (name == "StatusWord") {
            long bits = 0;
            if (gState.cfg.interlockOk) bits |= XRAYWorXBase::StatusWordFlags_Interlock;
            if (gState.cfg.vacuumOk) bits |= XRAYWorXBase::StatusWordFlags_Vacuum;
            if (gState.startupDone) bits |= XRAYWorXBase::StatusWordFlags_Startup;
            if (gState.xrayOnMon) bits |= XRAYWorXBase::StatusWordFlags_Xray;
            if (gState.xrayReady) bits |= XRAYWorXBase::StatusWordFlags_XrayReady;
            setI4(res, bits);
            return S_OK;
        }
        return DISP_E_MEMBERNOTFOUND;
    }
};

class FakeAutoCmd final : public FakeDispBase {
public:
    FakeAutoCmd(REFIID iid, REFIID eventIid, bool marksStartup)
        : FakeDispBase(iid, &eventIid), marksStartup_(marksStartup) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD wFlags, DISPPARAMS *params,
                         VARIANT *res) override {
        bool fireComplete = false;
        {
            std::lock_guard lock(gState.mutex);
            if (handleCommonAccess(name, res, gState.cfg.readAccess, gState.cfg.writeAccess))
                return S_OK;
            if (name == "LimitedKV") {
                if (wFlags & DISPATCH_PROPERTYPUT) {
                    if (params && params->cArgs > 0) gState.limitedKv = extractFloat(params->rgvarg[0]);
                    return S_OK;
                }
                setR4(res, gState.limitedKv);
                return S_OK;
            }
            if (name == "LimitedKVMin") { setR4(res, 20.0f); return S_OK; }
            if (name == "LimitedKVMax") { setR4(res, 300.0f); return S_OK; }
            if (name == "PcDemandValue") {
                if (wFlags & DISPATCH_PROPERTYPUT) {
                    const bool trig = params && params->cArgs > 0 &&
                                      params->rgvarg[0].boolVal == VARIANT_TRUE;
                    if (trig) {
                        gState.autoCmdState = XRAYWorXBase::CommandStates_Acknowledged;
                        gState.autoCmdProgress = 25.0f;
                        gState.autoCmdPollSteps = gState.cfg.ackOnlyMode ? 999999 : 2;
                    }
                    return S_OK;
                }
                setBool(res, gState.autoCmdPollSteps > 0);
                return S_OK;
            }
            if (name == "State") {
                if (gState.autoCmdPollSteps > 0 && !gState.cfg.ackOnlyMode) {
                    --gState.autoCmdPollSteps;
                    if (gState.autoCmdPollSteps == 1) {
                        gState.autoCmdState = XRAYWorXBase::CommandStates_Busy;
                        gState.autoCmdProgress = 65.0f;
                    } else if (gState.autoCmdPollSteps == 0) {
                        gState.autoCmdState = XRAYWorXBase::CommandStates_OK;
                        gState.autoCmdProgress = 100.0f;
                        if (marksStartup_) {
                            gState.startupDone = true;
                            gState.tubeState = XRAYWorXBase::TubeStates_Operational;
                        }
                        fireComplete = true;
                    }
                }
                setI4(res, gState.autoCmdState);
                return S_OK;
            }
            if (name == "IsActive") {
                setBool(res, gState.autoCmdState == XRAYWorXBase::CommandStates_Acknowledged ||
                                 gState.autoCmdState == XRAYWorXBase::CommandStates_Busy);
                return S_OK;
            }
            if (name == "MonitorValue") { setR4(res, gState.autoCmdProgress); return S_OK; }
            if (name == "ErrorCode") { setI4(res, 0); return S_OK; }
        }
        if (fireComplete) {
            fireEvent(XRAYWorXBaseCOM::DispIds_StateChanged);
        }
        return DISP_E_MEMBERNOTFOUND;
    }
    bool marksStartup_;
};

class FakeTube;
FakeTube *gActiveTube = nullptr;

class FakeTube final : public FakeDispBase {
public:
    FakeTube()
        : FakeDispBase(__uuidof(XRAYWorXBaseCOM::ITubeInterface),
                       &__uuidof(XRAYWorXBaseCOM::ITubeInterfaceEvents)) {
        hv_ = new FakeCmdSingle(FakeCmdSingle::Channel::HighVoltage);
        tc_ = new FakeCmdSingle(FakeCmdSingle::Channel::TargetCurrent);
        ec_ = new FakeCmdSingle(FakeCmdSingle::Channel::EmissionCurrent);
        tp_ = new FakeCmdSingle(FakeCmdSingle::Channel::TargetPower);
        xoc_ = new FakeCmdXoc();
        xrayOn_ = new FakeCmdBool(true);
        xrayOff_ = new FakeCmdBool(false);
        xrayReady_ = new FakeMonitorBool(FakeMonitorBool::Kind::XrayReady);
        xrayReadyNoAuto_ = new FakeMonitorBool(FakeMonitorBool::Kind::XrayReadyNoAuto);
        interlock_ = new FakeMonitorBool(FakeMonitorBool::Kind::Interlock);
        vacuumOk_ = new FakeMonitorBool(FakeMonitorBool::Kind::VacuumOk);
        vacuumVal_ = new FakeMonitorSingle(1.5e-5f);
        cooling1_ = new FakeMonitorBool(FakeMonitorBool::Kind::Cooling1);
        cooling2_ = new FakeMonitorBool(FakeMonitorBool::Kind::Cooling2);
        maxValidHv_ = new FakeMonitorSingle(300.0f);
        flashover_ = new FakeFlashover();
        statusWord_ = new FakeStatusWord();
        startUp_ = new FakeAutoCmd(__uuidof(XRAYWorXBaseCOM::ILimitableAutoCommandCOM),
                                   __uuidof(XRAYWorXBaseCOM::ILimitableAutoCommandCOMEvents), true);
        refresh_ = new FakeAutoCmd(__uuidof(XRAYWorXBaseCOM::ILimitableAutoCommandCOM),
                                   __uuidof(XRAYWorXBaseCOM::ILimitableAutoCommandCOMEvents), true);
        filAdj_ = new FakeAutoCmd(__uuidof(XRAYWorXBaseCOM::IFilamentAdjustCOM),
                                  __uuidof(XRAYWorXBaseCOM::IFilamentAdjustCOMEvents), false);
        centerAct_ = new FakeAutoCmd(__uuidof(XRAYWorXBaseCOM::ITubeAutoCommandCOM),
                                     __uuidof(XRAYWorXBaseCOM::ITubeAutoCommandCOMEvents), false);
        centerAll_ = new FakeAutoCmd(__uuidof(XRAYWorXBaseCOM::ITubeAutoCommandCOM),
                                     __uuidof(XRAYWorXBaseCOM::ITubeAutoCommandCOMEvents), false);
        gActiveTube = this;
    }

    FakeFlashover *flashoverObj() { return flashover_; }
    FakeMonitorBool *xrayReadyObj() { return xrayReady_; }

protected:
    ~FakeTube() override {
        if (gActiveTube == this) gActiveTube = nullptr;
        hv_->Release(); tc_->Release(); ec_->Release(); tp_->Release();
        xoc_->Release(); xrayOn_->Release(); xrayOff_->Release();
        xrayReady_->Release(); xrayReadyNoAuto_->Release();
        interlock_->Release(); vacuumOk_->Release(); vacuumVal_->Release();
        cooling1_->Release(); cooling2_->Release(); maxValidHv_->Release();
        flashover_->Release(); statusWord_->Release();
        startUp_->Release(); refresh_->Release(); filAdj_->Release();
        centerAct_->Release(); centerAll_->Release();
    }

    HRESULT handleInvoke(const std::string &name, WORD, DISPPARAMS *, VARIANT *res) override {
        bool fireInit = false;
        unsigned long fireErr = 0;
        {
            std::lock_guard lock(gState.mutex);
            if (name == "IsInitialized") {
                if (gState.cfg.failInitWithError) {
                    fireErr = gState.cfg.initErrorCode;
                    setBool(res, false);
                } else {
                    if (!gState.initialized) {
                        if (gState.initPollCountdown > 0) {
                            --gState.initPollCountdown;
                        } else {
                            gState.initialized = true;
                            fireInit = true;
                        }
                    }
                    setBool(res, gState.initialized);
                }
                goto done;
            }
            if (name == "TubeState") { setI4(res, gState.tubeState); return S_OK; }
            if (name == "Serial") { setBstr(res, gState.serial); return S_OK; }
            if (name == "IpAddress") { setBstr(res, gState.ip); return S_OK; }
            if (name == "BaseVersion") { setBstr(res, "1.7.4.0-FAKE"); return S_OK; }
            if (name == "PlcVersion") { setBstr(res, "1.17.2.1-FAKE"); return S_OK; }
            if (name == "DateOfManufacture") { setBstr(res, "2024-03-01"); return S_OK; }
            if (name == "DateOfInstallation") { setBstr(res, "2024-04-01"); return S_OK; }
            if (name == "IsConfiguredVacuum" || name == "IsConfiguredCooling" ||
                name == "IsConfiguredCoolingTwo" || name == "IsRefreshLimitable") {
                setBool(res, true);
                return S_OK;
            }
            if (name == "HighVoltage") { setDispatch(res, hv_); return S_OK; }
            if (name == "TargetCurrent") { setDispatch(res, tc_); return S_OK; }
            if (name == "EmissionCurrent") { setDispatch(res, ec_); return S_OK; }
            if (name == "TargetPower") { setDispatch(res, tp_); return S_OK; }
            if (name == "XrayOutControl") { setDispatch(res, xoc_); return S_OK; }
            if (name == "XRayOn") { setDispatch(res, xrayOn_); return S_OK; }
            if (name == "XRayOff") { setDispatch(res, xrayOff_); return S_OK; }
            if (name == "XrayReady") { setDispatch(res, xrayReady_); return S_OK; }
            if (name == "XrayReadyWithoutAutoFunc") { setDispatch(res, xrayReadyNoAuto_); return S_OK; }
            if (name == "Interlock") { setDispatch(res, interlock_); return S_OK; }
            if (name == "VacuumOk") { setDispatch(res, vacuumOk_); return S_OK; }
            if (name == "VacuumValue") { setDispatch(res, vacuumVal_); return S_OK; }
            if (name == "CoolingOk") { setDispatch(res, cooling1_); return S_OK; }
            if (name == "CoolingTwoOk") { setDispatch(res, cooling2_); return S_OK; }
            if (name == "MaxValidHighVoltage") { setDispatch(res, maxValidHv_); return S_OK; }
            if (name == "Flashover") { setDispatch(res, flashover_); return S_OK; }
            if (name == "StatusWord") { setDispatch(res, statusWord_); return S_OK; }
            if (name == "StartUp") { setDispatch(res, startUp_); return S_OK; }
            if (name == "Refresh") { setDispatch(res, refresh_); return S_OK; }
            if (name == "FilamentAdjust") { setDispatch(res, filAdj_); return S_OK; }
            if (name == "CenterActive") { setDispatch(res, centerAct_); return S_OK; }
            if (name == "CenterAll") { setDispatch(res, centerAll_); return S_OK; }
            if (name == "AutoCommandInfo") { setDispatch(res, nullptr); return S_OK; }
            return DISP_E_MEMBERNOTFOUND;
        }
    done:
        if (fireErr != 0) {
            fireEvent(XRAYWorXBaseCOM::DispIds_TubeInterfaceError, fireErr, true);
        } else if (fireInit) {
            fireEvent(XRAYWorXBaseCOM::DispIds_Initialized);
        }
        return S_OK;
    }

    FakeCmdSingle *hv_, *tc_, *ec_, *tp_;
    FakeCmdXoc *xoc_;
    FakeCmdBool *xrayOn_, *xrayOff_;
    FakeMonitorBool *xrayReady_, *xrayReadyNoAuto_, *interlock_, *vacuumOk_, *cooling1_, *cooling2_;
    FakeMonitorSingle *vacuumVal_, *maxValidHv_;
    FakeFlashover *flashover_;
    FakeStatusWord *statusWord_;
    FakeAutoCmd *startUp_, *refresh_, *filAdj_, *centerAct_, *centerAll_;
};

class FakeLoader final : public FakeDispBase {
public:
    FakeLoader() : FakeDispBase(__uuidof(XRAYWorXBaseCOM::ITubeLoaderCOM)) {}
protected:
    HRESULT handleInvoke(const std::string &name, WORD, DISPPARAMS *params,
                         VARIANT *res) override {
        if (name == "DefaultIpAddress") {
            auto *entry = new FakeIpEntry();
            setDispatch(res, entry);
            entry->Release();
            return S_OK;
        }
        if (name == "GetTubeInterface") {
            {
                std::lock_guard lock(gState.mutex);
                if (params && params->cArgs > 0 && params->rgvarg[0].vt == VT_BSTR) {
                    gState.ip = bstrToUtf8(params->rgvarg[0].bstrVal);
                }
                gState.initialized = !gState.cfg.delayInit && !gState.cfg.failInitWithError;
                gState.initPollCountdown = gState.cfg.delayInit ? 2 : 0;
            }
            auto *tube = new FakeTube();
            setDispatch(res, tube);
            tube->Release();
            return S_OK;
        }
        if (name == "GetErrorInfo") {
            unsigned long code = 0;
            if (params && params->cArgs > 0) {
                if (params->rgvarg[0].vt == VT_UI4) code = params->rgvarg[0].ulVal;
                else if (params->rgvarg[0].vt == VT_I4) code = static_cast<unsigned long>(params->rgvarg[0].lVal);
            }
            auto *ei = new FakeErrorInfo(code);
            setDispatch(res, ei);
            ei->Release();
            return S_OK;
        }
        if (name == "SetCustomPaths" || name == "SetCustomPathsWithAdditionalDefaultLogging") {
            std::lock_guard lock(gState.mutex);
            if (params && params->cArgs >= 3) {
                gState.customUserPath = bstrToUtf8(params->rgvarg[0].bstrVal);
                gState.customAppPath = bstrToUtf8(params->rgvarg[1].bstrVal);
                gState.customDefaultPath = bstrToUtf8(params->rgvarg[2].bstrVal);
            }
            return S_OK;
        }
        return DISP_E_MEMBERNOTFOUND;
    }
};

class FakeClassFactory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(ref_.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        const long next = ref_.fetch_sub(1) - 1;
        if (next == 0) { delete this; return 0; }
        return static_cast<ULONG>(next);
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *outer, REFIID riid, void **ppv) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        auto *loader = new FakeLoader();
        HRESULT hr = loader->QueryInterface(riid, ppv);
        loader->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }

private:
    ~FakeClassFactory() = default;
    std::atomic<long> ref_{1};
};

} // namespace

extern "C" {

HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID *ppv) {
    if (!ppv) return E_POINTER;
    if (!IsEqualCLSID(rclsid, XRAYWorXBaseCOM::CLSID_TubeLoaderCOM)) {
        *ppv = nullptr;
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    auto *factory = new FakeClassFactory();
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

void FakeComReset() {
    std::lock_guard lock(gState.mutex);
    gState.cfg = {};
    gState.serial = "XRW-FAKE-300-99";
    gState.ip = "192.168.10.50";
    gState.initialized = false;
    gState.initPollCountdown = 0;
    gState.tubeState = XRAYWorXBase::TubeStates_WaitingForStartUp;
    gState.startupDone = false;
    gState.hvDemand = 100.0f;
    gState.hvActual = 0.0f;
    gState.curDemand = 100.0f;
    gState.curActual = 0.0f;
    gState.xoc = XRAYWorXBase::XrayOutControls_TargetCurrentControl;
    gState.xrayOnMon = false;
    gState.xrayOffMon = true;
    gState.xrayReady = false;
    gState.flashoverCount = 0;
    gState.lockingXray = false;
    gState.autoCmdState = XRAYWorXBase::CommandStates_OK;
    gState.autoCmdProgress = 0.0f;
    gState.autoCmdPollSteps = 0;
}

void FakeComConfigure(int delayInit, int failInitWithError, int ackOnly, int unreadableOff) {
    std::lock_guard lock(gState.mutex);
    gState.cfg.delayInit = delayInit != 0;
    gState.cfg.failInitWithError = failInitWithError != 0;
    gState.cfg.ackOnlyMode = ackOnly != 0;
    gState.cfg.unreadableXrayOff = unreadableOff != 0;
}

void FakeComTriggerFlashover(int lockXray) {
    {
        std::lock_guard lock(gState.mutex);
        ++gState.flashoverCount;
        gState.lockingXray = (lockXray != 0);
        gState.xrayOnMon = false;
        gState.xrayOffMon = true;
        gState.xrayReady = false;
        gState.hvActual = 0.0f;
        gState.curActual = 0.0f;
    }
    if (gActiveTube && gActiveTube->flashoverObj()) {
        gActiveTube->flashoverObj()->fireEvent(XRAYWorXBaseCOM::DispIds_CountChanged);
        gActiveTube->flashoverObj()->fireEvent(XRAYWorXBaseCOM::DispIds_LockingXrayChanged);
    }
}

void FakeComClearFlashoverLock() {
    {
        std::lock_guard lock(gState.mutex);
        gState.lockingXray = false;
    }
    if (gActiveTube && gActiveTube->flashoverObj()) {
        gActiveTube->flashoverObj()->fireEvent(XRAYWorXBaseCOM::DispIds_LockingXrayChanged);
    }
}

void FakeComDropXrayReady() {
    {
        std::lock_guard lock(gState.mutex);
        gState.xrayReady = false;
    }
    if (gActiveTube && gActiveTube->xrayReadyObj()) {
        gActiveTube->xrayReadyObj()->fireEvent(XRAYWorXBaseCOM::DispIds_MonitorValueChanged);
    }
}

void FakeComSetAccessRights(int readAccess, int writeAccess) {
    std::lock_guard lock(gState.mutex);
    gState.cfg.readAccess = readAccess != 0;
    gState.cfg.writeAccess = writeAccess != 0;
}

void FakeComSetInterfaceError(unsigned long code) {
    if (gActiveTube) {
        gActiveTube->fireEvent(XRAYWorXBaseCOM::DispIds_TubeInterfaceError, code, true);
    }
}

int FakeComGetActiveSinkCount() {
    return gActiveSinks.load();
}

} // extern "C"
