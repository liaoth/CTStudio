#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "OpcUaMotionController.h"
#include "OpcUaFlight.h"
#include <open62541/client_config_default.h>
#include <open62541/client_highlevel.h>
#include <open62541/client_highlevel_async.h>
#include <open62541/plugin/log_stdout.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#include <wincred.h>
#endif
namespace ct::acq {
namespace {
constexpr auto pollPeriod = std::chrono::milliseconds(100);
constexpr auto defaultStaleAge = std::chrono::milliseconds(2500);
constexpr int maxTransientReadMisses = 2;
constexpr const char *securityPolicy = "http://opcfoundation.org/UA/SecurityPolicy#Basic256Sha256";
constexpr const char *clientUri = "urn:CTStudio:MotionClient";
const std::array<PlcAxisBinding, 10> bindings{{
    {AxisId::TR,7,"R1",13,"R1","R1","deg",0,360,41.6666666667,14958.1,false},
    {AxisId::TX,1,"X1",1,"X1","X1","mm",-1100,5,80,1500,true},
    {AxisId::TY,3,"Y1",2,"Y1","Y1","mm",-1350,45,33.3333333333,1500,true},
    {AxisId::DX,2,"X2",7,"X2","X2","mm",-1020,-250,40,43.9584,true},
    {AxisId::DY,4,"Y2",5,"Y2","Y2","mm",-1350,5,25,1500,true},
    {AxisId::DZ,6,"Z2",4,"Z2","Z2","mm",-1350,5,41.6666666667,1500,true},
    {AxisId::SZ,5,"Z1",3,"Z1","Z1","mm",-1050,5,41.6666666667,1500,true},
    {AxisId::SCX,8,"U1",9,"U1","U1","mm",-76,0.1,41.6666666667,1500,false},
    {AxisId::SCZ,9,"W1",10,"W1","W1","mm",-76,0.1,41.6666666667,1500,false},
    {AxisId::TG,12,"TG",14,"TG","TG","deg",0,360,21.6666666667,1500,false}
}};
const PlcAxisBinding *binding(AxisId id) {
    for (const auto &b : bindings) if (b.id == id) return &b;
    return nullptr;
}
std::string axisPrefix(const PlcAxisBinding &b) { return "." + std::string(b.plcAxis) + "_Axis."; }
std::string fbPrefix(const PlcAxisBinding &b) { return "MAIN.amc_Pc_AxisControl" + std::string(b.functionBlock) + "."; }
std::string powerPrefix(const PlcAxisBinding &b) { return "PRG_AxisPower." + std::string(b.powerBlock) + "Power."; }
AxisState &mutableAxis(MotionSnapshot &s, AxisId id) {
    for (auto &a : s.axes) if (a.id == id) return a;
    for (auto &a : s.auxiliaryAxes) if (a.id == id) return a;
    throw std::out_of_range("Invalid motion axis");
}
CommandResult fail(ErrorCategory category, const std::string &op, const std::string &message,
                   std::uint64_t commandId = 0, UA_StatusCode code = 0) {
    return CommandResult::failed(ErrorInfo::make(category,"MOTION",op,message,
        static_cast<int>(code),true),commandId);
}
CommandResult unavailable(const std::string &operation) {
    return fail(ErrorCategory::CapabilityUnsupported,operation,"PLC 未提供已确认的控制入口");
}
std::vector<UA_Byte> loadFile(const std::filesystem::path &p) {
    std::ifstream f(p,std::ios::binary);
    if (!f) throw std::runtime_error("无法读取 OPC 证书或私钥文件");
    std::vector<UA_Byte> bytes((std::istreambuf_iterator<char>(f)),{});
    if (bytes.empty() || bytes.size() > 1024*1024) throw std::runtime_error("OPC 证书或私钥文件无效");
    return bytes;
}
UA_ByteString view(std::vector<UA_Byte> &v) { return {v.size(),v.data()}; }
#ifdef _WIN32
std::wstring wide(const std::string &s) {
    const int size=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),static_cast<int>(s.size()),nullptr,0);
    std::wstring out(static_cast<std::size_t>(std::max(0,size)),L'\0');
    if(size) MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),static_cast<int>(s.size()),out.data(),size);
    return out;
}
std::string utf8(const wchar_t *s) {
    if (!s) return {};
    const int size=WideCharToMultiByte(CP_UTF8,0,s,-1,nullptr,0,nullptr,nullptr);
    std::string out(static_cast<std::size_t>(std::max(1,size)),0);
    if(size) WideCharToMultiByte(CP_UTF8,0,s,-1,out.data(),size,nullptr,nullptr);
    if(!out.empty()) out.pop_back();
    return out;
}
#endif
std::pair<std::string,std::string> credentials(const OpcUaMotionOptions &o) {
    if(o.allowInsecureLoopbackForTests && o.testCredentials) return o.testCredentials();
#ifdef _WIN32
    PCREDENTIALW c=nullptr;
    const auto target=wide(o.credentialTarget);
    if(!CredReadW(target.c_str(),CRED_TYPE_GENERIC,0,&c))
        throw std::runtime_error("Windows 凭据管理器中缺少运动控制账户");
    auto user=utf8(c->UserName);
    std::string password(reinterpret_cast<char *>(c->CredentialBlob),c->CredentialBlobSize);
    CredFree(c);
    return {std::move(user),std::move(password)};
#else
    throw std::runtime_error("此平台未配置安全凭据存储");
#endif
}
struct Value {
    UA_StatusCode status=UA_STATUSCODE_BADNODATA;
    std::optional<bool> boolean;
    std::optional<double> number;
    std::vector<UA_UInt16> words;
    bool good() const { return status==UA_STATUSCODE_GOOD && (boolean || number || !words.empty()); }
};
struct PendingService {
    UA_ReadResponse read{};
    UA_WriteResponse write{};
    bool done=false;
    SteadyClock::time_point started=SteadyClock::now();
    ~PendingService() {UA_ReadResponse_clear(&read);UA_WriteResponse_clear(&write);}
};
bool retryableTransport(UA_StatusCode code) {
    switch(code) {
    case UA_STATUSCODE_BADTIMEOUT: case UA_STATUSCODE_BADCONNECTIONCLOSED:
    case UA_STATUSCODE_BADSERVERNOTCONNECTED: case UA_STATUSCODE_BADCOMMUNICATIONERROR:
    case UA_STATUSCODE_BADNOTCONNECTED: case UA_STATUSCODE_BADSECURECHANNELCLOSED:
    case UA_STATUSCODE_BADSESSIONCLOSED: case UA_STATUSCODE_BADSESSIONIDINVALID:
    case UA_STATUSCODE_BADSHUTDOWN: case UA_STATUSCODE_BADTCPINTERNALERROR:
        return true;
    default:return false;
    }
}
} // namespace
const std::array<PlcAxisBinding,10> &plcAxisBindings() { return bindings; }
bool storeMotionCredential(const std::string &target,const std::string &username,
                           const std::string &password,std::string &error) {
#ifdef _WIN32
    if(target.empty() || username.empty() || password.empty() || password.size()>CRED_MAX_CREDENTIAL_BLOB_SIZE) {
        error="凭据字段为空或过长"; return false;
    }
    auto t=wide(target),u=wide(username);
    CREDENTIALW c{}; c.Type=CRED_TYPE_GENERIC; c.TargetName=t.data(); c.UserName=u.data();
    c.CredentialBlobSize=static_cast<DWORD>(password.size());
    c.CredentialBlob=reinterpret_cast<LPBYTE>(const_cast<char *>(password.data()));
    c.Persist=CRED_PERSIST_LOCAL_MACHINE;
    if(CredWriteW(&c,0)) return true;
    error="Windows 凭据写入失败："+std::to_string(GetLastError()); return false;
#else
    error="仅支持 Windows 凭据管理器"; return false;
#endif
}

struct OpcUaMotionController::Impl {
    OpcUaMotionOptions options;
    mutable std::mutex snapshotMutex;
    MotionSnapshot snap;
    std::map<AxisId,AxisConfig> configs;
    std::set<AxisId> rotaryAnchors;
    std::map<std::string,Value> values;
    std::vector<std::string> readNodes;
    std::map<AxisId, std::vector<std::string>> axisMandatoryNodes;
    std::map<std::string,bool> writeNodes; // true => Boolean, false => Double
    std::chrono::milliseconds staleAge = defaultStaleAge;
    int consecutiveReadFailures = 0;
    std::mutex queueMutex;
    std::condition_variable wake;
    std::deque<std::function<void()>> queue;
    std::thread worker;
    std::thread watchdog;
    std::atomic<bool> quitting{false};
    std::atomic<std::uint64_t> cancelGeneration{0};
    std::atomic<bool> activity{false};
    std::atomic<bool> watchdogStop{false};
    std::atomic<bool> desiredConnection{false};
    std::atomic<bool> nativeJogActive{false};
    UA_Client *client=nullptr;
    UA_UInt16 ns=0;
    bool connected=false;
    bool everConnected=false;
    bool couplingOwned=false;
    double coupledOffset=0;
    std::optional<AxisId> jogging;
    bool linkedTrJog = false; // worker thread only
    std::set<int> ownedCommands;
    SteadyClock::time_point nextPoll{};
    SteadyClock::time_point retryAt{};
    unsigned retryStep=0;
    int stopDepth=0;
    std::vector<std::shared_ptr<PendingService>> pendingServices;
    std::mutex safetyCbMutex;
    std::function<void(const MotionSnapshot &)> safetyCallback;

    explicit Impl(OpcUaMotionOptions o):options(std::move(o)) {
        staleAge = std::chrono::milliseconds(std::clamp(options.staleThresholdMs, 500, 10000));
        snap.identity={"MOTION","Beckhoff","OPC UA / TwinCAT","", "open62541 1.5.10",false,false};
        snap.plcSafety.configured=true;
        snap.controlEnabled=options.controlEnabled;
        snap.supportsManualSzDzCoupling=true;
        snap.supportsFreeRunningMove=options.controlEnabled && options.trFullRotationEnabled;
        for(std::size_t i=0;i<7;++i) snap.axes[i].id=kAllAxes[i];
        for(std::size_t i=0;i<3;++i) snap.auxiliaryAxes[i].id=kManualAxes[i+7];
        for(const auto &b:bindings) {
            AxisConfig c; c.id=b.id; c.unit=b.unit; c.configured=true; c.controllerChannel=b.arrayIndex;
            c.minSoftLimit=b.minPosition; c.maxSoftLimit=b.maxPosition;
            c.maxVelocity=std::min(b.maxVelocity,
                b.id==AxisId::TR ? options.trSpeedLimitDegPerSecond :
                (b.id==AxisId::TG ? options.tgSpeedLimitDegPerSecond : options.commissioningSpeedLimit));
            c.unlimitedRotarySlipRing=b.id==AxisId::TR && options.trFullRotationEnabled;
            if (b.id == AxisId::TG) {
                // 14-slot filter wheel calibrated travel (-111.76° .. 300.0°).
                c.minSoftLimit = -115.0;
                c.maxSoftLimit = 305.0;
            }
            c.maxAcceleration=b.acceleration; c.inPositionTolerance=0.02;
            configs.emplace(b.id,c);
            const auto a=axisPrefix(b),f=fbPrefix(b),p=powerPrefix(b),cmd=commandPrefix(b.arrayIndex);
            for(const auto *field: {"CurrentPos","LIMIT_F","LIMIT_R","ERROR","Static","Jog_F","Jog_R","AbsPosStart","IncPosStart","Axis_stop"})
                readNodes.push_back(cmd+field);
            for(const auto *field: {"Moving","NotMoving","StandStill","Homed","Error","ErrorStop","Disabled","Stopping","Operational","ControlLoopClosed","MotionCommandsLocked","IoDataInvalid","InTargetPosition","SoftLimitMinExceeded","SoftLimitMaxExceeded","Coupled"})
                readNodes.push_back(a+"Status."+field);
            for(const auto *field: {"AxisId","ActPos","ActVelo","SetVelo","TargetPos","PosDiff","ErrorCode"})
                readNodes.push_back(a+"NcToPlc."+field);
            for(const auto *field: {"Status","Enable_Positive","Enable_Negative"}) readNodes.push_back(p+field);
            for(const auto *block: {"AX_MoveAbsolute","AX_MoveRelative","AX_Stop"})
                for(const auto *field: {"Busy","Active","Done","Error","ErrorID"}) readNodes.push_back(f+block+"."+field);
            for(const auto *field:{"Busy","Active","Error","ErrorID"}) readNodes.push_back(f+"AX_JOG."+field);
            for(const auto *field: {"Jog_F","Jog_R","AbsPosStart","IncPosStart","Axis_stop"}) writeNodes[cmd+field]=true;
            for(const auto *field: {"JogSpeed","PosSpeed","Abspos","Incpos"}) writeNodes[cmd+field]=false;
            // Pre-index mandatory kinematic & control nodes per axis (excludes optional diagnostic fields).
            auto &mand = axisMandatoryNodes[b.id];
            for(const auto *field: {"Moving","NotMoving","StandStill","Homed","Error","ErrorStop","Disabled","Stopping","Operational","ControlLoopClosed","MotionCommandsLocked","IoDataInvalid","InTargetPosition","SoftLimitMinExceeded","SoftLimitMaxExceeded","Coupled"})
                mand.push_back(a+"Status."+field);
            for(const auto *field: {"AxisId","ActPos","ActVelo","TargetPos"})
                mand.push_back(a+"NcToPlc."+field);
            for(const auto *field: {"Status","Enable_Positive","Enable_Negative"})
                mand.push_back(p+field);
            for(const auto *block: {"AX_MoveAbsolute","AX_MoveRelative","AX_Stop"})
                for(const auto *field: {"Busy","Active","Done","Error"})
                    mand.push_back(f+block+"."+field);
        }
        readNodes.emplace_back(".Axis_Limit");
        for(const auto *n: {"MAIN.DoorClosingSignal","MAIN.DoorLockKey",".Emer_Stop_Ok",".Emer_Stop_Limit",".Q_42KA02_1","MAIN.GearStart","MAIN.GearStart_V","MAIN.BrackControl","MAIN.RestError",".Enable"}) readNodes.emplace_back(n);
        for(const auto *g: {"MAIN.amc_Pc_GearAxisControl.","MAIN.amc_Pc_GearAxisControl_V."})
            for(const auto *n: {"AX_GearIn.InGear","AX_GearIn.Error","AX_GearIn.ErrorID","AX_GearOut.Done","AX_GearOut.Error"}) readNodes.emplace_back(std::string(g)+n);
        for(const auto *block:{"AX_MoveAbsolute","AX_MoveRelative","AX_Stop"})
            for(const auto *field:{"Busy","Active","Done","Error","ErrorID"})
                readNodes.emplace_back(std::string("MAIN.amc_Pc_GearAxisControl.")+block+"."+field);
        for(const auto *axis: {"V1","V2"})
            for(const auto *n: {"Status.Coupled","Status.IoDataInvalid","Status.NotMoving","NcToPlc.ActVelo"}) readNodes.emplace_back("."+std::string(axis)+"_Axis."+n);
        for(int index: {10,11}) for(const auto *f: {"Jog_F","Jog_R","AbsPosStart","IncPosStart","Axis_stop"}) readNodes.push_back(commandPrefix(index)+f);
        for(const auto *f: {"Jog_F","Jog_R","AbsPosStart","IncPosStart","Axis_stop"}) writeNodes[commandPrefix(10)+f]=true;
        for(const auto *f: {"JogSpeed","PosSpeed","Abspos","Incpos"}) writeNodes[commandPrefix(10)+f]=false;
        writeNodes["MAIN.GearStart"]=true; writeNodes["MAIN.RestError"]=true;
        worker=std::thread([this]{run();});
        watchdog=std::thread([this]{
            while(!quitting.load()) {
                const auto s=snapshot();
                if(activity.load() && s.connection==ConnectionState::Connected) {
                    bool bad=!s.plcSafety.motionAllowed();
                    for(const auto id:kManualAxes) {
                        const auto *a=s.axis(id);
                        if(!a || !a->moving) continue;
                        if(a->faulted || (!nativeJogActive.load() && a->quality!=DataQuality::Fresh)) bad=true;
                    }
                    if(bad) { watchdogStop.store(true); wake.notify_all(); }
                }
                std::function<void(const MotionSnapshot &)> cb;
                {
                    std::lock_guard<std::mutex> cbLock(safetyCbMutex);
                    cb = safetyCallback;
                }
                if(cb) cb(s);
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        });
    }
    ~Impl() {
        cancelGeneration.fetch_add(1); quitting.store(true); wake.notify_all();
        if(watchdog.joinable()) watchdog.join();
        if(worker.joinable()) worker.join();
    }
    MotionSnapshot snapshot() const {
        std::lock_guard<std::mutex> l(snapshotMutex);
        auto copy=snap; const auto now=SteadyClock::now();
        for(const auto id:kManualAxes) {
            auto &a=mutableAxis(copy,id);
            if(a.updatedAt==SteadyClock::time_point{} || now-a.updatedAt>staleAge) {
                a.quality=DataQuality::Stale; a.ready=false; a.stopConfirmed=false;
            }
        }
        for(auto *s: {&copy.plcSafety.doorClosed,&copy.plcSafety.doorKeyPermit,&copy.plcSafety.emergencyStopReleased,&copy.plcSafety.emergencyLimitReleased,&copy.plcSafety.interlockReady})
            if(!s->fresh(staleAge)) { s->quality=DataQuality::Unknown; s->value.reset(); }
        if(copy.updatedAt==SteadyClock::time_point{} || now-copy.updatedAt>staleAge) copy.quality=DataQuality::Stale;
        return copy;
    }
    CommandResult invoke(std::function<CommandResult()> fn,bool priority=false) {
        auto task=std::make_shared<std::packaged_task<CommandResult()>>([this,fn=std::move(fn)] {
            if(quitting.load()) return fail(ErrorCategory::Canceled,"shutdown","运动控制器正在退出");
            return fn();
        });
        auto result=task->get_future();
        { std::lock_guard<std::mutex> l(queueMutex);
          if(priority) queue.emplace_front([task]{(*task)();}); else queue.emplace_back([task]{(*task)();}); }
        wake.notify_all(); return result.get();
    }
    void record(const ErrorInfo &e) { std::lock_guard<std::mutex> l(snapshotMutex); snap.lastError=e; }
    struct ClientStateDiag {
        bool available=false;
        int channelState=-1;
        int sessionState=-1;
        UA_StatusCode connectStatus=UA_STATUSCODE_GOOD;
    };
    ClientStateDiag captureClientState() const {
        ClientStateDiag s{};
        if(client) {
            UA_SecureChannelState ch{}; UA_SessionState ss{};
            UA_Client_getState(client,&ch,&ss,&s.connectStatus);
            s.available=true;
            s.channelState=static_cast<int>(ch);
            s.sessionState=static_cast<int>(ss);
        }
        return s;
    }
    void diagnostic(const std::string &event,UA_StatusCode code=UA_STATUSCODE_GOOD,std::int64_t elapsed=0,
                    std::optional<ClientStateDiag> preCaptured=std::nullopt) {
        if(options.diagnosticLogPath.empty()) return;
        const ClientStateDiag st=preCaptured.has_value() ? *preCaptured : captureClientState();
        std::ofstream log(options.diagnosticLogPath,std::ios::app);
        if(!log) return;
        log<<std::chrono::duration_cast<std::chrono::milliseconds>(SystemClock::now().time_since_epoch()).count()
            <<" event="<<event<<" status="<<UA_StatusCode_name(code)<<" elapsedMs="<<elapsed;
        if(st.available) {
            log<<" channelState="<<st.channelState
               <<" sessionState="<<st.sessionState
               <<" connectStatus="<<UA_StatusCode_name(st.connectStatus);
        } else {
            log<<" channelState=unavailable sessionState=unavailable connectStatus=unavailable";
        }
        log<<" nodes="<<readNodes.size()<<"\n";
    }
    bool sessionActive() const {
        if(!client) return false;
        UA_SessionState session;UA_StatusCode status;UA_Client_getState(client,nullptr,&session,&status);
        return session==UA_SESSIONSTATE_ACTIVATED && status==UA_STATUSCODE_GOOD;
    }
    UA_StatusCode await(const std::shared_ptr<PendingService> &pending,bool interruptible) {
        const auto generation=cancelGeneration.load();
        while(!pending->done) {
            if((quitting.load() && stopDepth==0) || (interruptible && stopDepth==0 &&
                (generation!=cancelGeneration.load() || watchdogStop.load()))) return UA_STATUSCODE_BADREQUESTCANCELLEDBYCLIENT;
            if(SteadyClock::now()-pending->started>std::chrono::milliseconds(UA_Client_getConfig(client)->timeout)) return UA_STATUSCODE_BADTIMEOUT;
            const auto rc=UA_Client_run_iterate(client,20);
            if(rc!=UA_STATUSCODE_GOOD && !pending->done) return rc;
            if(!sessionActive() && !pending->done) return UA_STATUSCODE_BADCONNECTIONCLOSED;
        }
        return UA_STATUSCODE_GOOD;
    }
    std::shared_ptr<PendingService> read(const std::vector<std::string> &nodes,bool interruptible=true) {
        auto p=std::make_shared<PendingService>();
        std::erase_if(pendingServices,[](const auto &r){return r->done;});pendingServices.push_back(p);
        UA_ReadRequest req;UA_ReadRequest_init(&req);req.timestampsToReturn=UA_TIMESTAMPSTORETURN_BOTH;
        req.nodesToReadSize=nodes.size();req.nodesToRead=static_cast<UA_ReadValueId *>(UA_Array_new(nodes.size(),&UA_TYPES[UA_TYPES_READVALUEID]));
        for(std::size_t i=0;i<nodes.size();++i) {req.nodesToRead[i].nodeId=UA_NODEID_STRING_ALLOC(ns,nodes[i].c_str());req.nodesToRead[i].attributeId=UA_ATTRIBUTEID_VALUE;}
        auto rc=UA_Client_sendAsyncReadRequest(client,&req,[](UA_Client *,void *ctx,UA_UInt32,UA_ReadResponse *response) {
            auto &r=*static_cast<PendingService *>(ctx);const auto copied=UA_ReadResponse_copy(response,&r.read);
            if(copied!=UA_STATUSCODE_GOOD) r.read.responseHeader.serviceResult=copied;r.done=true;
        },p.get(),nullptr);
        UA_ReadRequest_clear(&req);
        if(rc==UA_STATUSCODE_GOOD) rc=await(p,interruptible);else p->done=true;
        if(rc!=UA_STATUSCODE_GOOD) p->read.responseHeader.serviceResult=rc;
        return p;
    }
    void markUnknown() {
        std::lock_guard<std::mutex> l(snapshotMutex);snap.quality=DataQuality::Unknown;snap.monitoringDegraded=true;
        for(auto id:kManualAxes) {auto &a=mutableAxis(snap,id);a.quality=DataQuality::Unknown;a.ready=false;a.stopConfirmed=false;}
        for(auto *s:{&snap.plcSafety.doorClosed,&snap.plcSafety.doorKeyPermit,&snap.plcSafety.emergencyStopReleased,&snap.plcSafety.emergencyLimitReleased,&snap.plcSafety.interlockReady}) {s->quality=DataQuality::Unknown;s->value.reset();}
    }
    void connectionFailed(const ErrorInfo &error) {
        const auto preCloseState=captureClientState();
        const bool unknown=!ownedCommands.empty() || nativeJogActive.load();
        cancelGeneration.fetch_add(1);close();ownedCommands.clear();couplingOwned=false;
        const bool retry=desiredConnection.load() && retryableTransport(static_cast<UA_StatusCode>(error.nativeCode));
        const int delays[]={500,1000,2000,5000};retryAt=SteadyClock::now()+std::chrono::milliseconds(delays[std::min(retryStep++,3u)]);
        {std::lock_guard<std::mutex> l(snapshotMutex);snap.lastError=error;snap.commandStateUnknown=snap.commandStateUnknown||unknown;
         snap.reconnectPending=retry;snap.connectionDetail=retry?"连接丢失，正在恢复只读监视":"连接失败，需要人工检查";}
        diagnostic("connection-lost",static_cast<UA_StatusCode>(error.nativeCode),0,preCloseState);
    }
    CommandResult attemptConnection() {
        auto r=open();if(!r.ok()) connectionFailed(r.error);return r;
    }
    bool truth(const std::string &n) const {
        const auto i=values.find(n);return i!=values.end() && i->second.status==UA_STATUSCODE_GOOD && i->second.boolean.value_or(false);
    }
    bool valid(const std::string &n) const { const auto i=values.find(n);return i!=values.end() && i->second.good(); }
    double number(const std::string &n) const { const auto i=values.find(n);return i==values.end()?0:i->second.number.value_or(0); }
    void close() {
        if(client) { UA_Client_disconnect(client); UA_Client_delete(client); client=nullptr; }
        pendingServices.clear();connected=false; values.clear(); jogging.reset(); activity.store(false);nativeJogActive.store(false);
        // Closing this client drops only local authority. Leave the PLC gear state alone.
        couplingOwned=false;
        std::lock_guard<std::mutex> l(snapshotMutex); snap.connection=ConnectionState::Disconnected; snap.quality=DataQuality::Unknown;
        snap.szDzCouplingOwned=false;
        snap.szDzConfirmationRequired=false;
        snap.szDzCouplingAvailable=false;
        snap.szDzCoupled=false;
        for(auto id:kManualAxes) {auto &a=mutableAxis(snap,id);a.quality=DataQuality::Unknown;a.ready=false;a.stopConfirmed=false;}
        for(auto *s: {&snap.plcSafety.doorClosed,&snap.plcSafety.doorKeyPermit,&snap.plcSafety.emergencyStopReleased,&snap.plcSafety.emergencyLimitReleased,&snap.plcSafety.interlockReady}) {s->value.reset();s->quality=DataQuality::Unknown;}
    }
    CommandResult open();
    bool poll(bool force=false);
    CommandResult write(const std::vector<std::pair<std::string,double>> &entries);
    CommandResult check(AxisId id,double target,double speed);
    CommandResult move(AxisId id,double value,double speed,bool relative,const CommandRequest &req,bool modulo=false);
    CommandResult moveSimultaneous(const std::vector<std::pair<AxisId,double>> &targets,double speed,const CommandRequest &req);
    CommandResult stop(std::set<int> indices);
    CommandResult coupling(bool enabled,const CommandRequest &req, std::uint64_t confirmExistingEpoch);
    void run();
};

CommandResult OpcUaMotionController::Impl::open() {
    if(connected) return CommandResult::success();
    close();
    try {
        if(!std::isfinite(options.commissioningSpeedLimit) || options.commissioningSpeedLimit<=0 || options.commissioningSpeedLimit>25)
            return fail(ErrorCategory::InvalidArgument,"connect","直线轴软件速度上限必须大于 0 且不超过 25 mm/s");
        if(!std::isfinite(options.trSpeedLimitDegPerSecond) || options.trSpeedLimitDegPerSecond<0.01 || options.trSpeedLimitDegPerSecond>40)
            return fail(ErrorCategory::InvalidArgument,"connect","TR 角速度上限必须在 0.01 到 40 °/s 之间");
        const bool test=options.allowInsecureLoopbackForTests;
        if(test && options.endpointUrl.rfind("opc.tcp://127.0.0.1:",0)!=0)
            return fail(ErrorCategory::InvalidArgument,"connect","非加密测试连接仅允许 IPv4 回环地址");
        client=UA_Client_new(); if(!client) throw std::runtime_error("OPC 客户端分配失败");
        auto *cfg=UA_Client_getConfig(client);
        cfg->timeout=4000; cfg->noReconnect=false; cfg->noNewSession=true;
        // EventLoop retains the logger pointer allocated by UA_Client_new.
        // Keep that object alive; replacing and freeing it causes a dangling pointer.
        if(cfg->logging) cfg->logging->log=[](void *context,UA_LogLevel level,UA_LogCategory category,const char *format,va_list args) {
            if(level>=UA_LOGLEVEL_ERROR || (std::getenv("CTSTUDIO_OPC_DIAGNOSTICS") && level>=UA_LOGLEVEL_INFO)) {
                UA_Log_Stdout->log(context,level,category,format,args);
            }
        };
        UA_String_clear(&cfg->clientDescription.applicationUri);
        cfg->clientDescription.applicationUri=UA_STRING_ALLOC(clientUri);
        if(!test) {
            auto cert=loadFile(options.clientCertificate),key=loadFile(options.clientPrivateKey),trust=loadFile(options.trustedServerCertificate);
            auto trusted=view(trust);
            const auto rc=UA_ClientConfig_setDefaultEncryption(cfg,view(cert),view(key),&trusted,1,nullptr,0);
            std::fill(key.begin(),key.end(),0);
            if(rc!=UA_STATUSCODE_GOOD) {close();return fail(ErrorCategory::Protocol,"connect","OPC 加密配置失败",0,rc);}
            cfg->securityMode=UA_MESSAGESECURITYMODE_SIGNANDENCRYPT;
            UA_String_clear(&cfg->securityPolicyUri);cfg->securityPolicyUri=UA_STRING_ALLOC(securityPolicy);
            if(!options.expectedServerUri.empty()) {UA_String_clear(&cfg->applicationUri);cfg->applicationUri=UA_STRING_ALLOC(options.expectedServerUri.c_str());}
        } else {
            cfg->securityMode=UA_MESSAGESECURITYMODE_NONE;cfg->allowNonePolicyPassword=true;
        }
        UA_String_clear(&cfg->clientDescription.applicationUri);
        cfg->clientDescription.applicationUri=UA_STRING_ALLOC(clientUri);
        UA_StatusCode rc=UA_STATUSCODE_GOOD;
        if(!options.anonymousAuthentication) {
            auto auth=credentials(options);
            if(auth.first.empty() || auth.second.empty()) throw std::runtime_error("OPC 账户凭据为空");
            rc=UA_ClientConfig_setAuthenticationUsername(cfg,auth.first.c_str(),auth.second.c_str());
            std::fill(auth.second.begin(),auth.second.end(),0);
        }
        {std::lock_guard<std::mutex> l(snapshotMutex);snap.connection=ConnectionState::Connecting;snap.connectionDetail="正在建立加密会话";}
        const auto generation=cancelGeneration.load();
        if(rc==UA_STATUSCODE_GOOD) rc=UA_Client_connectAsync(client,options.endpointUrl.c_str());
        const auto until=SteadyClock::now()+std::chrono::seconds(4);
        while(rc==UA_STATUSCODE_GOOD && !sessionActive()) {
            if(quitting.load() || !desiredConnection.load() || generation!=cancelGeneration.load()) {rc=UA_STATUSCODE_BADREQUESTCANCELLEDBYCLIENT;break;}
            rc=UA_Client_run_iterate(client,20);
            UA_StatusCode state;UA_Client_getState(client,nullptr,nullptr,&state);
            if(state!=UA_STATUSCODE_GOOD) rc=state;
            if(SteadyClock::now()>until) {rc=UA_STATUSCODE_BADTIMEOUT;break;}
        }
        cfg->noReconnect=true;
        if(rc!=UA_STATUSCODE_GOOD) {close();return fail(ErrorCategory::Transport,"connect",
            std::string("OPC 加密连接失败（")+UA_StatusCode_name(rc)+"），未自动切换身份或明文连接",0,rc);}
        UA_String uri=UA_STRING(const_cast<char *>(options.namespaceUri.c_str()));
        rc=UA_Client_NamespaceGetIndex(client,&uri,&ns);
        if(rc!=UA_STATUSCODE_GOOD) {close();return fail(ErrorCategory::Protocol,"namespace","PLC 命名空间未找到",0,rc);}
        connected=true;everConnected=true;
        cfg->timeout=2000;nextPoll={};
        if(!poll(true)) {const auto e=snapshot().lastError;close();return e.ok()?fail(ErrorCategory::Transport,"connect","OPC 首次读取失败",0,UA_STATUSCODE_BADCONNECTIONCLOSED):CommandResult::failed(e);}
        retryStep=0;
        {std::lock_guard<std::mutex> l(snapshotMutex);
         snap.identity.hardwareConfirmed=true;for(auto id:kManualAxes) if(!snap.axis(id)->configured) snap.identity.hardwareConfirmed=false;
         snap.lastError={};snap.reconnectPending=false;snap.monitoringDegraded=false;++snap.connectionEpoch;snap.connectionDetail="已连接";}
        diagnostic("connected");
        return CommandResult::success();
    } catch(const std::exception &e) {close();return fail(ErrorCategory::NotReady,"connect",e.what());}
}

bool OpcUaMotionController::Impl::poll(bool force) {
    if(!connected || !client) return false;
    if(!force && SteadyClock::now()<nextPoll) return snapshot().quality==DataQuality::Fresh;
    if(!sessionActive()) {
        connectionFailed(fail(ErrorCategory::Unknown,"read","OPC 会话丢失，正在恢复只读监视",0,UA_STATUSCODE_BADCONNECTIONCLOSED).error);return false;
    }
    auto pending=read(readNodes);UA_ReadResponse response=pending->read;UA_ReadResponse_init(&pending->read);
    const auto now=SteadyClock::now();
    const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(now-pending->started).count();
    {std::lock_guard<std::mutex> l(snapshotMutex);snap.lastReadLatencyMs=elapsed;}
    if(response.responseHeader.serviceResult!=UA_STATUSCODE_GOOD || response.resultsSize!=readNodes.size()) {
        auto rc=response.responseHeader.serviceResult;if(rc==UA_STATUSCODE_GOOD) rc=UA_STATUSCODE_BADUNEXPECTEDERROR;
        UA_ReadResponse_clear(&response);
        if(rc==UA_STATUSCODE_BADREQUESTCANCELLEDBYCLIENT) return false;
        const auto error=fail(ErrorCategory::Transport,"read",std::string("OPC 读取异常（")+UA_StatusCode_name(rc)+"）",0,rc).error;
        ++consecutiveReadFailures;
        record(error);diagnostic("read-failed",rc,elapsed);
        if(!sessionActive()) {
            markUnknown();
            connectionFailed(error);
        } else {
            // Tolerate brief single/double transient read hiccups within staleAge before wiping safety/axis values.
            bool stillFresh = false;
            {
                std::lock_guard<std::mutex> l(snapshotMutex);
                stillFresh = (snap.updatedAt != SteadyClock::time_point{}) && (now - snap.updatedAt <= staleAge);
                snap.connectionDetail = "读取延迟，正在重试";
                if(rc==UA_STATUSCODE_BADTIMEOUT) ++snap.readTimeoutCount;
            }
            if(!stillFresh || consecutiveReadFailures > maxTransientReadMisses) {
                markUnknown();
            }
        }
        nextPoll=now+pollPeriod;return false;
    }
    consecutiveReadFailures = 0;
    if(elapsed>100) diagnostic("read-latency",UA_STATUSCODE_GOOD,elapsed);
    values.clear();
    for(std::size_t i=0;i<readNodes.size();++i) {
        const auto &dv=response.results[i];Value v;v.status=dv.hasStatus?dv.status:UA_STATUSCODE_GOOD;
        const auto &x=dv.value;
        if(v.status==UA_STATUSCODE_GOOD && dv.hasValue && UA_Variant_hasArrayType(&x,&UA_TYPES[UA_TYPES_UINT16]) && x.data)
            v.words.assign(static_cast<UA_UInt16 *>(x.data),static_cast<UA_UInt16 *>(x.data)+x.arrayLength);
        if(v.status==UA_STATUSCODE_GOOD && dv.hasValue && UA_Variant_isScalar(&x) && x.data) {
            if(x.type==&UA_TYPES[UA_TYPES_BOOLEAN]) v.boolean=*static_cast<UA_Boolean *>(x.data)!=0;
            else if(x.type==&UA_TYPES[UA_TYPES_DOUBLE]) v.number=*static_cast<UA_Double *>(x.data);
            else if(x.type==&UA_TYPES[UA_TYPES_UINT32]) v.number=*static_cast<UA_UInt32 *>(x.data);
            else if(x.type==&UA_TYPES[UA_TYPES_UINT16]) v.number=*static_cast<UA_UInt16 *>(x.data);
            else if(x.type==&UA_TYPES[UA_TYPES_INT32]) v.number=*static_cast<UA_Int32 *>(x.data);
            if(v.number && !std::isfinite(*v.number)) {v.number.reset();v.status=UA_STATUSCODE_BADOUTOFRANGE;}
        }
        if(!v.boolean && !v.number && v.words.empty() && v.status==UA_STATUSCODE_GOOD) v.status=UA_STATUSCODE_BADTYPEMISMATCH;
        values.emplace(readNodes[i],v);
    }
    UA_ReadResponse_clear(&response);
    std::lock_guard<std::mutex> l(snapshotMutex);
    snap.connection=ConnectionState::Connected;snap.quality=DataQuality::Fresh;snap.updatedAt=now;
    snap.monitoringDegraded=now-pending->started>staleAge;snap.connectionDetail=snap.monitoringDegraded?"反馈过期，正在刷新":"已连接";
    if(snap.lastError.operation=="read") snap.lastError={};
    auto signal=[&](PlcSignalState &state,const char *node) {
        state.node=node;const auto &v=values.at(node);
        state.value=v.boolean;state.quality=(v.status==UA_STATUSCODE_GOOD && v.boolean)?DataQuality::Fresh:DataQuality::Unknown;
        state.updatedAt=now;state.error=state.quality==DataQuality::Fresh?"":UA_StatusCode_name(v.status);
        if(state.quality!=DataQuality::Fresh) {
            diagnostic(std::string("safety-node-bad:") + node, v.status, elapsed);
        }
    };
    signal(snap.plcSafety.doorClosed,"MAIN.DoorClosingSignal");signal(snap.plcSafety.doorKeyPermit,"MAIN.DoorLockKey");
    signal(snap.plcSafety.emergencyStopReleased,".Emer_Stop_Ok");signal(snap.plcSafety.emergencyLimitReleased,".Emer_Stop_Limit");
    signal(snap.plcSafety.interlockReady,".Q_42KA02_1");
    for(const auto &b:bindings) {
        auto &state=mutableAxis(snap,b.id);const auto a=axisPrefix(b),f=fbPrefix(b),p=powerPrefix(b),cmd=commandPrefix(b.arrayIndex);
        bool good=true;
        std::string badNode;
        for(const auto &n:axisMandatoryNodes.at(b.id)) {
            if(!valid(n)) { good=false; badNode=n; break; }
        }
        state.configured=valid(a+"NcToPlc.AxisId") && static_cast<int>(number(a+"NcToPlc.AxisId"))==b.ncAxisId;
        good=good && state.configured;
        state.quality=good?DataQuality::Fresh:DataQuality::Unknown;state.updatedAt=now;
        state.ready=false;state.stopConfirmed=false;state.supportsNcReset=b.id!=AxisId::TG;
        state.statusDetail=good?"":(badNode.empty()?"轴映射、类型或 PLC 节点质量异常":"PLC 节点质量异常: "+badNode);
        if(!good) continue;
        state.enabled=truth(p+"Status") && !truth(a+"Status.Disabled");state.homed=truth(a+"Status.Homed");
        state.position=number(a+"NcToPlc.ActPos");state.targetPosition=number(a+"NcToPlc.TargetPos");
        // Without full-turn confirmation, limit commissioning to ±10° of the initial encoder reading.
        if(b.id==AxisId::TR && !configs.at(b.id).unlimitedRotarySlipRing && !rotaryAnchors.count(b.id)) {
            configs.at(b.id).minSoftLimit=state.position-10;
            configs.at(b.id).maxSoftLimit=state.position+10;
            rotaryAnchors.insert(b.id);
        }
        if(b.id==AxisId::TR) state.statusDetail=configs.at(b.id).unlimitedRotarySlipRing?
            "TR 已确认允许全圈旋转；手动角度为 0–360°，保留 NC 累计坐标；回零状态独立显示":
            "旋转轴 NC 未启用软限位；本次调试限制为首次读到位置的 ±10°，回零状态独立显示";
        else if(b.id==AxisId::TG) state.statusDetail="TG 滤波片旋转轴（行程 60°…300°，15 槽位绝对定位）";
        state.displayAngleDeg=std::fmod(std::fmod(state.position,360.0)+360.0,360.0);
        state.velocity=number(a+"NcToPlc.ActVelo");state.followingError=number(a+"NcToPlc.PosDiff");
        state.faulted=truth(cmd+"ERROR") || truth(a+"Status.Error") || truth(a+"Status.ErrorStop") || number(a+"NcToPlc.ErrorCode")!=0;
        state.faultCode=state.faulted?"NC="+std::to_string(static_cast<unsigned>(number(a+"NcToPlc.ErrorCode"))):"";
        bool fbActive=false;
        if(truth(f+"AX_JOG.Error")) {state.faulted=true;state.faultCode+=" JOG="+std::to_string(static_cast<unsigned>(number(f+"AX_JOG.ErrorID")));}
        fbActive=truth(f+"AX_JOG.Busy") || truth(f+"AX_JOG.Active");
        for(const auto *block: {"AX_MoveAbsolute","AX_MoveRelative","AX_Stop"}) {
            const std::string prefix=f+block+".";
            if(truth(prefix+"Error")) {state.faulted=true;state.faultCode+=std::string(block)+"="+std::to_string(static_cast<unsigned>(number(prefix+"ErrorID")))+" ";}
            if(std::string(block)!="AX_Stop") fbActive=fbActive||truth(prefix+"Busy")||truth(prefix+"Active");
        }
        state.moving=truth(a+"Status.Moving") || std::abs(state.velocity)>0.01 || std::abs(number(a+"NcToPlc.SetVelo"))>0.01 || fbActive;
        state.inPosition=truth(a+"Status.InTargetPosition") && !state.moving;
        state.negativeSoftLimit=truth(a+"Status.SoftLimitMinExceeded");state.positiveSoftLimit=truth(a+"Status.SoftLimitMaxExceeded");
        state.negativeDirectionAllowed=truth(p+"Enable_Negative");state.positiveDirectionAllowed=truth(p+"Enable_Positive");
        if(b.hardwareLimits) {
            const auto &limits=values.at(".Axis_Limit");
            if(limits.status==UA_STATUSCODE_GOOD && limits.words.size()>=static_cast<std::size_t>(b.arrayIndex)) {
                const auto bits=limits.words[static_cast<std::size_t>(b.arrayIndex-1)];
                state.positiveHardLimit=(bits&1)==0;state.negativeHardLimit=(bits&2)==0;
            } else {state.positiveHardLimit.reset();state.negativeHardLimit.reset();state.quality=DataQuality::Unknown;state.statusDetail="PLC 硬限位数组反馈未知";}
        }
        state.posHardLimit=state.positiveHardLimit.value_or(false);state.negHardLimit=state.negativeHardLimit.value_or(false);
        state.stopConfirmed=state.quality==DataQuality::Fresh && truth(a+"Status.NotMoving") && !state.moving && std::abs(state.velocity)<=0.01 && std::abs(number(a+"NcToPlc.SetVelo"))<=0.01;
        state.ready=state.quality==DataQuality::Fresh && state.enabled && truth(a+"Status.Operational") && truth(a+"Status.ControlLoopClosed") &&
            !state.faulted && !state.moving && !truth(a+"Status.Stopping") && !truth(a+"Status.MotionCommandsLocked") && !truth(a+"Status.IoDataInvalid");
        if(truth(a+"Status.IoDataInvalid")) {state.ready=false;state.quality=DataQuality::Unknown;state.stopConfirmed=false;state.statusDetail="PLC 报告轴 IO 数据无效";}
    }
    const bool feedback = valid("MAIN.GearStart") && valid(".Z2_Axis.Status.Coupled") &&
        valid("MAIN.amc_Pc_GearAxisControl.AX_GearIn.InGear") &&
        valid("MAIN.amc_Pc_GearAxisControl.AX_GearIn.Error") &&
        valid("MAIN.amc_Pc_GearAxisControl.AX_GearOut.Error") &&
        !truth("MAIN.amc_Pc_GearAxisControl.AX_GearIn.Error") &&
        !truth("MAIN.amc_Pc_GearAxisControl.AX_GearOut.Error");
    const bool gear = truth("MAIN.amc_Pc_GearAxisControl.AX_GearIn.InGear");
    const bool follower = truth(".Z2_Axis.Status.Coupled");
    const bool requested=truth("MAIN.GearStart");
    if(feedback && !requested && !gear && !follower) couplingOwned=false;
    snap.szDzCoupled=gear && follower;
    snap.szDzCouplingOwned=couplingOwned;
    snap.szDzConfirmationRequired=feedback && requested && gear && follower && !couplingOwned;
    // V-group status is diagnostic only. Z1/Z2 have their own gear feedback.
    snap.szDzCouplingBlockReason.clear();
    if (!feedback) {
        snap.szDzCouplingBlockReason="SZ/DZ 电子齿轮故障或反馈无效";
        for (auto node : {"MAIN.GearStart",".Z2_Axis.Status.Coupled",
            "MAIN.amc_Pc_GearAxisControl.AX_GearIn.InGear",
            "MAIN.amc_Pc_GearAxisControl.AX_GearIn.Error","MAIN.amc_Pc_GearAxisControl.AX_GearOut.Error"})
            if(!valid(node) || (std::string(node).ends_with(".Error") && truth(node)))
                snap.szDzCouplingBlockReason+=" "+std::string(node);
    }
    else if (snap.szDzConfirmationRequired)
        snap.szDzCouplingBlockReason="PLC 已同步，需确认其他控制端已释放控制";
    else if (gear!=follower || requested!=gear)
        snap.szDzCouplingBlockReason="同步反馈不一致 GearStart="+std::to_string(requested)+
            " InGear="+std::to_string(gear)+" Z2.Coupled="+std::to_string(follower);
    snap.szDzCouplingAvailable=snap.szDzCouplingBlockReason.empty();
    nextPoll=std::max(now,pending->started+pollPeriod);return !snap.monitoringDegraded;
}

CommandResult OpcUaMotionController::Impl::write(const std::vector<std::pair<std::string,double>> &entries) {
    if(!options.controlEnabled) return fail(ErrorCategory::PermissionDenied,"write","当前为 PLC 只读监测模式");
    if(!connected || !client) return fail(ErrorCategory::Transport,"write","OPC 未连接，写入结果未知");
    UA_SessionState session;UA_StatusCode connectionStatus;
    UA_Client_getState(client,nullptr,&session,&connectionStatus);
    if(session!=UA_SESSIONSTATE_ACTIVATED || connectionStatus!=UA_STATUSCODE_GOOD) {
        const auto r=fail(ErrorCategory::Unknown,"write","会话已丢失；命令不会重发",0,connectionStatus);
        connectionFailed(r.error);return r;
    }
    for(const auto &entry:entries) {
        auto it=writeNodes.find(entry.first);
        if(it==writeNodes.end() || !std::isfinite(entry.second) || (it->second && entry.second!=0 && entry.second!=1))
            return fail(ErrorCategory::InvalidArgument,"write","禁止写入非命令节点或无效参数");
    }
    UA_WriteRequest request;UA_WriteRequest_init(&request);
    request.nodesToWriteSize=entries.size();
    request.nodesToWrite=static_cast<UA_WriteValue *>(UA_Array_new(entries.size(),&UA_TYPES[UA_TYPES_WRITEVALUE]));
    for(std::size_t i=0;i<entries.size();++i) {
        auto &w=request.nodesToWrite[i];w.nodeId=UA_NODEID_STRING_ALLOC(ns,entries[i].first.c_str());
        w.attributeId=UA_ATTRIBUTEID_VALUE;w.value.hasValue=true;
        if(writeNodes.at(entries[i].first)) {UA_Boolean v=entries[i].second!=0;UA_Variant_setScalarCopy(&w.value.value,&v,&UA_TYPES[UA_TYPES_BOOLEAN]);}
        else {UA_Double v=entries[i].second;UA_Variant_setScalarCopy(&w.value.value,&v,&UA_TYPES[UA_TYPES_DOUBLE]);}
    }
    auto pending=std::make_shared<PendingService>();
    std::erase_if(pendingServices,[](const auto &r){return r->done;});
    pendingServices.push_back(pending);
    auto sent=UA_Client_sendAsyncWriteRequest(client,&request,[](UA_Client *,void *ctx,UA_UInt32,UA_WriteResponse *response) {
        auto &p=*static_cast<PendingService *>(ctx);const auto copied=UA_WriteResponse_copy(response,&p.write);
        if(copied!=UA_STATUSCODE_GOOD) p.write.responseHeader.serviceResult=copied;p.done=true;
    },pending.get(),nullptr);
    UA_WriteRequest_clear(&request);
    if(sent==UA_STATUSCODE_GOOD) sent=await(pending,true);else pending->done=true;
    if(sent!=UA_STATUSCODE_GOOD) pending->write.responseHeader.serviceResult=sent;
    auto response=pending->write;UA_WriteResponse_init(&pending->write);
    auto code=response.responseHeader.serviceResult;
    if(code==UA_STATUSCODE_GOOD && response.resultsSize!=entries.size()) code=UA_STATUSCODE_BADUNEXPECTEDERROR;
    if(code==UA_STATUSCODE_GOOD) for(std::size_t i=0;i<response.resultsSize;++i) if(response.results[i]!=UA_STATUSCODE_GOOD) {code=response.results[i];break;}
    UA_WriteResponse_clear(&response);
    if(code!=UA_STATUSCODE_GOOD) {
        auto r=fail(ErrorCategory::Protocol,"write","OPC 写入失败或结果未知，禁止继续触发启动",0,code);
        diagnostic("write-failed",code);
        if(code!=UA_STATUSCODE_BADREQUESTCANCELLEDBYCLIENT && !sessionActive()) connectionFailed(r.error);
        return r;
    }
    // Read back parameters and edges. An accepted Write does not imply PLC execution.
    std::vector<std::string> names;for(const auto &entry:entries) names.push_back(entry.first);
    auto feedback=read(names);const auto &readback=feedback->read;
    if(readback.responseHeader.serviceResult!=UA_STATUSCODE_GOOD || readback.resultsSize!=entries.size())
        return fail(ErrorCategory::Unknown,"writeReadback","命令回读失败，结果未知",0,readback.responseHeader.serviceResult);
    for(std::size_t i=0;i<entries.size();++i) {
        const auto &entry=entries[i];
        UA_Client_getState(client,nullptr,&session,&connectionStatus);
        if(session!=UA_SESSIONSTATE_ACTIVATED || connectionStatus!=UA_STATUSCODE_GOOD) {
            const auto r=fail(ErrorCategory::Unknown,"writeReadback","写入后会话丢失，命令结果未知",0,connectionStatus);connectionFailed(r.error);return r;
        }
        const auto &data=readback.results[i];code=data.hasStatus?data.status:UA_STATUSCODE_GOOD;const auto &value=data.value;
        bool equal=false;
        if(code==UA_STATUSCODE_GOOD && UA_Variant_isScalar(&value) && value.data) {
            if(writeNodes.at(entry.first) && value.type==&UA_TYPES[UA_TYPES_BOOLEAN]) equal=(*static_cast<UA_Boolean *>(value.data)!=0)==(entry.second!=0);
            else if(!writeNodes.at(entry.first) && value.type==&UA_TYPES[UA_TYPES_DOUBLE]) equal=*static_cast<UA_Double *>(value.data)==entry.second;
        }
        if(!equal) return fail(ErrorCategory::Protocol,"writeReadback","命令参数回读不一致或被其他控制端覆盖",0,code);
    }
    nextPoll={}; // Never acknowledge a command edge with a feedback frame from before that edge.
    return CommandResult::success();
}

CommandResult OpcUaMotionController::Impl::check(AxisId id,double target,double speed) {
    const auto s=snapshot();const auto *a=s.axis(id);const auto *b=binding(id);
    if(!b || !a || !a->configured) return fail(ErrorCategory::NotReady,"motionGate","轴映射未核实");
    if(!options.controlEnabled) return fail(ErrorCategory::PermissionDenied,"motionGate","仅允许读取 PLC 状态");
    if(!connected || s.connection!=ConnectionState::Connected || a->quality!=DataQuality::Fresh)
        return fail(ErrorCategory::StaleSnapshot,"motionGate","轴反馈未知或过期");
    if(!s.plcSafety.motionAllowed()) return fail(ErrorCategory::Interlock,"motionGate","防护门、急停、紧急限位或联锁未满足／状态未知");
    if(truth(".Enable")) return fail(ErrorCategory::Busy,"motionGate","PLC 手持控制器使能中，禁止软件争用控制");
    if(!a->ready) return fail(ErrorCategory::NotReady,"motionGate",a->faulted?"轴处于故障状态":"轴未就绪或正在执行其他运动");
    if ((couplingOwned || s.szDzCoupled || truth("MAIN.GearStart")) && id != AxisId::SZ &&
        !(id == AxisId::TR && s.verifiedSzDzLink() && truth("MAIN.GearStart")))
        return fail(ErrorCategory::Interlock,"motionGate","同步期间仅允许本会话操作 SZ 和 TR");
    if(!std::isfinite(target) || !std::isfinite(speed) || speed<0.01 || speed>configs.at(id).maxVelocity)
        return fail(ErrorCategory::InvalidArgument,"motionGate","目标或速度无效，速度超过调试配置上限");
    if(!configs.at(id).unlimitedRotarySlipRing &&
       (target<configs.at(id).minSoftLimit-1e-7 || target>configs.at(id).maxSoftLimit+1e-7))
        return fail(ErrorCategory::InvalidArgument,"motionGate","目标位置超出已配置的行程范围");
    const auto ap=axisPrefix(*b);const auto cmd=commandPrefix(b->arrayIndex);
    for(const auto *f: {"Jog_F","Jog_R","AbsPosStart","IncPosStart","Axis_stop"})
        if(truth(cmd+f)) return fail(ErrorCategory::Busy,"motionGate","PLC 命令位已被占用，禁止覆盖其他控制端");
    const bool positive=target>a->position;
    if(std::abs(target-a->position)>1e-6 &&
       (positive ? (!a->positiveDirectionAllowed.value_or(false) || a->positiveSoftLimit.value_or(false) || a->positiveHardLimit.value_or(false)) :
                   (!a->negativeDirectionAllowed.value_or(false) || a->negativeSoftLimit.value_or(false) || a->negativeHardLimit.value_or(false))))
        return fail(ErrorCategory::Interlock,"motionGate","请求方向被限位或 PLC 方向许可阻止");
    if(truth(ap+"Status.Coupled") && !(id==AxisId::DZ && couplingOwned))
        return fail(ErrorCategory::Busy,"motionGate","轴已被其他同步控制占用");
    if(id==AxisId::DZ && (couplingOwned || s.szDzCoupled || truth("MAIN.GearStart")))
        return fail(ErrorCategory::Interlock,"motionGate","SZ/DZ 耦合期间禁止 DZ 独立运动");
    if(id==AxisId::SZ && (couplingOwned || s.szDzCoupled || truth("MAIN.GearStart"))) {
        if(!couplingOwned || !truth("MAIN.GearStart") || !s.szDzCoupled || !s.szDzCouplingAvailable)
            return fail(ErrorCategory::Interlock,"motionGate","SZ/DZ 同步未由本会话建立或耦合反馈无效");
        const auto *dz=s.axis(AxisId::DZ);const double dzTarget=target+coupledOffset;
        if(!dz || dz->quality!=DataQuality::Fresh || !dz->ready || dzTarget<configs.at(AxisId::DZ).minSoftLimit || dzTarget>configs.at(AxisId::DZ).maxSoftLimit ||
           (positive ? (!dz->positiveDirectionAllowed.value_or(false)||dz->positiveSoftLimit.value_or(false)||dz->positiveHardLimit.value_or(false)) :
                       (!dz->negativeDirectionAllowed.value_or(false)||dz->negativeSoftLimit.value_or(false)||dz->negativeHardLimit.value_or(false))))
            return fail(ErrorCategory::Interlock,"motionGate","DZ 从轴状态或预测终点不允许运动");
    }
    // Apply the PLC's interference rules to predicted endpoints as well as live power permissions.
    if(id==AxisId::TY || id==AxisId::DY || id==AxisId::SZ || id==AxisId::DZ)
        for(auto dependency:{AxisId::TY,AxisId::DY,AxisId::SZ,AxisId::DZ})
            if(!s.axis(dependency)->configured || s.axis(dependency)->quality!=DataQuality::Fresh)
                return fail(ErrorCategory::StaleSnapshot,"motionGate","防干涉计算所需的关联轴反馈未知");
    const double ty=id==AxisId::TY?target:s.axis(AxisId::TY)->position;
    const double dy=id==AxisId::DY?target:s.axis(AxisId::DY)->position;
    const double sz=id==AxisId::SZ?target:s.axis(AxisId::SZ)->position;
    const double dz=id==AxisId::DZ?target:(id==AxisId::SZ && couplingOwned?target+coupledOffset:s.axis(AxisId::DZ)->position);
    if((id==AxisId::TY || id==AxisId::DY) && (ty-dy < -100 || (sz < -700 && ty > -28)))
        return fail(ErrorCategory::Interlock,"motionGate","预测终点违反 PLC Y1/Y2/Z1 干涉限制");
    if((id==AxisId::DZ || id==AxisId::SZ) && ((dz < -630 && ty-dy < 0) || (sz < -700 && ty > -28)))
        return fail(ErrorCategory::Interlock,"motionGate","预测终点违反 PLC 升降轴干涉限制");
    return CommandResult::success();
}

CommandResult OpcUaMotionController::Impl::stop(std::set<int> indices) {
    struct StopGuard {int &depth;explicit StopGuard(int &d):depth(d){++depth;}~StopGuard(){--depth;}} guard(stopDepth);
    jogging.reset();
    nativeJogActive.store(false);
    if(!connected) return everConnected?fail(ErrorCategory::Unknown,"stop","OPC 未连接，无法确认停止"):CommandResult::success();
    if(!options.controlEnabled) {
        const auto s=snapshot();
        for(const auto &b:bindings) if(indices.count(b.arrayIndex) && (!s.axis(b.id)->stopConfirmed || s.axis(b.id)->quality!=DataQuality::Fresh))
            return fail(ErrorCategory::Unknown,"stop","只读模式下未确认轴停止");
        return CommandResult::success();
    }
    const auto requested=indices;
    // Native SZ (5) and linkage channel (10) address the same NC master.
    // Never assert two MC_Stop blocks against it, or issue an independent
    // motion command to its coupled slave (AllowMotionCmdToSlave=0).
    if(indices.count(5) || indices.count(6) || indices.count(10)) {
        if(truth("MAIN.GearStart") || truth(".Z2_Axis.Status.Coupled")) {
            indices.erase(5);indices.erase(6);indices.insert(10);
        } else if(indices.erase(10)) {indices.insert(5);indices.insert(6);}
    }
    ErrorInfo firstError;
    auto clearIndices=requested;clearIndices.insert(indices.begin(),indices.end());
    // Batch all start-bit clears into a single OPC-UA Write RPC, and all Axis_stop assertions into a single RPC
    // so stopAll() completes in 2 round-trips instead of 22 serial round-trips that starve safety polling.
    std::vector<std::pair<std::string,double>> clearEntries;
    clearEntries.reserve(clearIndices.size() * 4);
    for(int index:clearIndices) {
        const auto c=commandPrefix(index);
        clearEntries.emplace_back(c+"Jog_F",0);
        clearEntries.emplace_back(c+"Jog_R",0);
        clearEntries.emplace_back(c+"AbsPosStart",0);
        clearEntries.emplace_back(c+"IncPosStart",0);
    }
    if(!clearEntries.empty()) {
        auto clear=write(clearEntries);
        if(!clear.ok() && firstError.ok()) firstError=clear.error;
    }
    std::vector<std::pair<std::string,double>> stopEntries;
    stopEntries.reserve(indices.size());
    for(int index:indices) {
        stopEntries.emplace_back(commandPrefix(index)+"Axis_stop",1);
    }
    if(!stopEntries.empty()) {
        // A failed clear must never suppress the independent stop request.
        auto r=write(stopEntries);
        if(!r.ok() && firstError.ok()) firstError=r.error;
    }
    bool stopped=false;const auto deadline=SteadyClock::now()+std::chrono::seconds(3);
    do {
        if(!poll()) break;
        auto s=snapshot();stopped=true;
        for(const auto &b:bindings) if(indices.count(b.arrayIndex) || (indices.count(10) && (b.id==AxisId::SZ || b.id==AxisId::DZ)))
            if(!s.axis(b.id)->stopConfirmed || s.axis(b.id)->quality!=DataQuality::Fresh) stopped=false;
        for(int index:indices) {
            const PlcAxisBinding *b=nullptr;for(const auto &axis:bindings) if(axis.arrayIndex==index) b=&axis;
            const std::string f=index==10?"MAIN.amc_Pc_GearAxisControl.":fbPrefix(*b);
            if(!truth(f+"AX_Stop.Done")) stopped=false;
        }
        if(stopped) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while(SteadyClock::now()<deadline);
    // MC_Stop keeps the axis locked while Execute remains TRUE.
    if(stopped && !indices.empty()) {
        std::vector<std::pair<std::string,double>> releaseEntries;
        releaseEntries.reserve(indices.size());
        for(int index:indices) {
            releaseEntries.emplace_back(commandPrefix(index)+"Axis_stop",0);
        }
        auto r=write(releaseEntries);
        if(!r.ok() && firstError.ok()) firstError=r.error;
        for(int index:indices) ownedCommands.erase(index);
    }
    if(stopped) for(int index:requested) ownedCommands.erase(index);
    activity.store(!ownedCommands.empty());
    if(!firstError.ok()) return CommandResult::failed(firstError);
    if(!stopped) return fail(ErrorCategory::Unknown,"stop","停止反馈超时，停止结果未知");
    const auto releaseDeadline=SteadyClock::now()+std::chrono::seconds(3);
    do {
        if(!poll()) return fail(ErrorCategory::Unknown,"stopRelease","停止已请求，但锁定解除反馈未知");
        bool released=true;const auto releasedSnapshot=snapshot();
        for(int index:indices) {
            const PlcAxisBinding *b=nullptr;
            for(const auto &candidate:bindings) if(candidate.arrayIndex==index) b=&candidate;
            const std::string f=index==10?"MAIN.amc_Pc_GearAxisControl.":fbPrefix(*b);
            released=released && !truth(f+"AX_Stop.Busy") && !truth(f+"AX_Stop.Active");
            if(b) released=released && releasedSnapshot.axis(b->id)->quality==DataQuality::Fresh && releasedSnapshot.axis(b->id)->stopConfirmed &&
                !truth(axisPrefix(*b)+"Status.Stopping") && !truth(axisPrefix(*b)+"Status.MotionCommandsLocked");
            else for(auto id:{AxisId::SZ,AxisId::DZ}) {
                const auto a=axisPrefix(*binding(id));
                released=released && releasedSnapshot.axis(id)->quality==DataQuality::Fresh && releasedSnapshot.axis(id)->stopConfirmed &&
                    !truth(a+"Status.Stopping") && !truth(a+"Status.MotionCommandsLocked");
            }
        }
        if(released) {std::lock_guard<std::mutex> l(snapshotMutex);snap.commandStateUnknown=false;return CommandResult::success();}
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while(SteadyClock::now()<releaseDeadline);
    return fail(ErrorCategory::Timeout,"stopRelease","轴已静止，但 PLC 尚未确认解除停止锁定");
}

CommandResult OpcUaMotionController::Impl::move(AxisId id,double value,double speed,bool relative,const CommandRequest &req,bool modulo) {
    const auto generation=cancelGeneration.load();
    const auto canceled = [&] { return generation != cancelGeneration.load() || (req.isCanceled && req.isCanceled()); };
    if(!binding(id)) return unavailable("move");
    if(!poll(true)) return fail(ErrorCategory::Transport,"move","读取当前轴状态失败",req.commandId);
    const auto before=snapshot();const auto *a=before.axis(id);
    if(modulo) {
        if(id!=AxisId::TR || !std::isfinite(value) || value<0 || value>360)
            return fail(ErrorCategory::InvalidArgument,"moveTrModulo","TR 单圈目标角度必须在 0–360° 之间",req.commandId);
        // The existing PLC absolute-input formula chooses a turn from the
        // current NC position. Use its verified relative facade for modulo
        // positioning so crossing 0 degrees cannot command the wrong turn.
        value=std::remainder(std::fmod(value,360.0)-a->displayAngleDeg,360.0);
        relative=true;
    }
    double target=relative?a->position+value:value;
    auto gate=check(id,target,speed);if(!gate.ok()) {gate.commandId=req.commandId;return gate;}
    if(!relative && !a->homed && !isAngularAxis(id)) return fail(ErrorCategory::NotReady,"moveAbsolute","直线轴未回零，禁止绝对定位",req.commandId);
    if(std::abs(target-a->position)<1e-7) return CommandResult::success(req.commandId);
    const bool linkedRotation = id == AxisId::TR && couplingOwned;
    const auto &b=*binding(id);const int index=id==AxisId::SZ && couplingOwned?10:b.arrayIndex;
    const auto cmd=commandPrefix(index);
    const std::string exec=cmd+(relative?"IncPosStart":"AbsPosStart");
    const std::string fb=(index==10?"MAIN.amc_Pc_GearAxisControl.":fbPrefix(b))+(relative?"AX_MoveRelative.":"AX_MoveAbsolute.");
    double commandValue=value; // PLC input is modulo, completion uses accumulated NC position.
    if(id==AxisId::TR && !relative) {
        const auto turns=static_cast<long long>(std::nearbyint(a->position/36.0))/10;
        commandValue=std::fmod(std::fmod(value,360.0)+360.0,360.0);
        const double plcTarget=(turns>=0?turns:turns-1)*360.0+commandValue;
        if(std::abs(plcTarget-target)>1e-6)
            return fail(ErrorCategory::CapabilityUnsupported,"moveAbsolute","PLC 模角定位不能表达此跨圈目标，请使用有界相对运动",req.commandId);
    }
    if (canceled()) return CommandResult::canceled("MOTION","move",req.commandId);
    auto r=write({{cmd+"PosSpeed",speed},{cmd+(relative?"Incpos":"Abspos"),commandValue}});
    if(!r.ok()) return r;
    if(canceled() || watchdogStop.load() || !snapshot().plcSafety.motionAllowed())
        return fail(ErrorCategory::Canceled,"move","运动启动已取消",req.commandId);
    ownedCommands.insert(index);activity.store(true);
    r=write({{exec,1}});
    if(!r.ok()) {(void)stop({index});return r;}
    const auto deadline=SteadyClock::now()+req.timeout;
    for(bool acknowledged=false;;) {
        if(quitting.load() || canceled()) {
            if(connected) { auto stopped=stop({index}); if(!stopped.ok()) return stopped; }
            return CommandResult::canceled("MOTION","move",req.commandId);
        }
        if(watchdogStop.exchange(false)) {
            cancelGeneration.fetch_add(1);
            auto stopped=stop({index});
            return stopped.ok()?CommandResult::canceled("MOTION","move",req.commandId):stopped;
        }
        if(!poll()) {
            if(connected) (void)stop({index});
            if(quitting.load() || generation!=cancelGeneration.load()) return CommandResult::canceled("MOTION","move",req.commandId);
            return fail(ErrorCategory::Unknown,"move","运动反馈中断或停止请求到达，结果以实际反馈为准",req.commandId);
        }
        const auto s=snapshot();const auto *state=s.axis(id);
        bool unsafe=!s.plcSafety.motionAllowed() || state->quality!=DataQuality::Fresh || state->faulted || truth(".Enable") ||
            (linkedRotation && !s.verifiedSzDzLink());
        const bool positive=target>a->position;
        unsafe=unsafe || (positive?(!state->positiveDirectionAllowed.value_or(false)||state->positiveSoftLimit.value_or(false)||state->positiveHardLimit.value_or(false)):
                                  (!state->negativeDirectionAllowed.value_or(false)||state->negativeSoftLimit.value_or(false)||state->negativeHardLimit.value_or(false)));
        if(id==AxisId::SZ && couplingOwned) {
            const auto *dz=s.axis(AxisId::DZ);
            unsafe=unsafe || !s.szDzCoupled || !s.szDzCouplingAvailable || dz->quality!=DataQuality::Fresh || dz->faulted ||
                std::abs((dz->position-state->position)-coupledOffset)>0.25 ||
                (positive?(!dz->positiveDirectionAllowed.value_or(false)||dz->positiveSoftLimit.value_or(false)||dz->positiveHardLimit.value_or(false)):
                          (!dz->negativeDirectionAllowed.value_or(false)||dz->negativeSoftLimit.value_or(false)||dz->negativeHardLimit.value_or(false)));
        }
        if(unsafe || truth(fb+"Error")) {
            cancelGeneration.fetch_add(1);
            const auto error=fail(ErrorCategory::Interlock,"move","运动反馈异常、限位、联锁断开或同步偏差超限",req.commandId);
            auto stopped=stop({index});return stopped.ok()?error:stopped;
        }
        acknowledged=acknowledged || truth(fb+"Busy") || truth(fb+"Active") || truth(fb+"Done") || state->moving;
        if(acknowledged && truth(fb+"Done") && state->stopConfirmed && std::abs(state->position-target)<=configs.at(id).inPositionTolerance) {
            if(id==AxisId::SZ && couplingOwned && !s.axis(AxisId::DZ)->stopConfirmed) continue;
            r=write({{exec,0}});if(!r.ok()) {(void)stop({index});return r;}
            ownedCommands.erase(index);activity.store(!ownedCommands.empty());poll();return CommandResult::success(req.commandId);
        }
        if(SteadyClock::now()>deadline) {
            auto stopped=stop({index});return stopped.ok()?fail(ErrorCategory::Timeout,"move","PLC 执行确认或到位反馈超时",req.commandId):stopped;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

CommandResult OpcUaMotionController::Impl::moveSimultaneous(
    const std::vector<std::pair<AxisId,double>> &targets, double speed, const CommandRequest &req) {
    const auto generation=cancelGeneration.load();
    if(targets.empty()) return CommandResult::success(req.commandId);
    if(!poll(true)) return fail(ErrorCategory::Transport,"moveSimultaneous","读取当前轴状态失败",req.commandId);
    const auto before=snapshot();

    struct AxisMove {
        AxisId id;
        int index;
        double startPos;
        double target;
        std::string exec;
        std::string fb;
        bool acknowledged=false;
        bool done=false;
    };
    std::vector<AxisMove> active;
    std::set<AxisId> seen;
    std::set<int> indices;
    std::vector<std::pair<std::string,double>> paramWrites;
    std::vector<std::pair<std::string,double>> startWrites;

    for(const auto &[id,target]:targets) {
        if(!seen.insert(id).second) continue;
        const auto *b=binding(id);
        if(!b) return unavailable("moveSimultaneous");
        const auto *a=before.axis(id);
        if(!a) return fail(ErrorCategory::NotReady,"moveSimultaneous","轴映射未核实",req.commandId);
        auto gate=check(id,target,speed);
        if(!gate.ok()) {gate.commandId=req.commandId;return gate;}
        if(!a->homed && !isAngularAxis(id))
            return fail(ErrorCategory::NotReady,"moveSimultaneous","直线轴未回零，禁止绝对定位",req.commandId);
        if(std::abs(target-a->position)<1e-7) continue;
        const auto cmd=commandPrefix(b->arrayIndex);
        paramWrites.emplace_back(cmd+"PosSpeed",speed);
        paramWrites.emplace_back(cmd+"Abspos",target);
        startWrites.emplace_back(cmd+"AbsPosStart",1.0);
        indices.insert(b->arrayIndex);
        active.push_back({id,b->arrayIndex,a->position,target,cmd+"AbsPosStart",
                          fbPrefix(*b)+"AX_MoveAbsolute.",false,false});
    }
    if(active.empty()) return CommandResult::success(req.commandId);

    double predTy=before.axis(AxisId::TY)->position, predDy=before.axis(AxisId::DY)->position;
    double predSz=before.axis(AxisId::SZ)->position, predDz=before.axis(AxisId::DZ)->position;
    for(const auto &m:active) {
        if(m.id==AxisId::TY) predTy=m.target;
        if(m.id==AxisId::DY) predDy=m.target;
        if(m.id==AxisId::SZ) predSz=m.target;
        if(m.id==AxisId::DZ) predDz=m.target;
    }
    if((predDz<-630 && predTy-predDy<0) || (predSz<-700 && predTy>-28) || (predTy-predDy<-100))
        return fail(ErrorCategory::Interlock,"moveSimultaneous","预测多轴终点违反 PLC 防干涉限制",req.commandId);

    auto r=write(paramWrites);
    if(!r.ok()) return r;
    if(generation!=cancelGeneration.load() || watchdogStop.load() || !snapshot().plcSafety.motionAllowed())
        return fail(ErrorCategory::Canceled,"moveSimultaneous","并发运动启动已取消",req.commandId);
    for(int idx:indices) ownedCommands.insert(idx);
    activity.store(true);
    r=write(startWrites);
    if(!r.ok()) {(void)stop(indices);return r;}

    const auto deadline=SteadyClock::now()+req.timeout;
    for(;;) {
        if(quitting.load() || generation!=cancelGeneration.load()) {
            (void)stop(indices);
            return CommandResult::canceled("MOTION","moveSimultaneous",req.commandId);
        }
        if(watchdogStop.exchange(false)) {
            cancelGeneration.fetch_add(1);
            auto stopped=stop(indices);
            return stopped.ok()?CommandResult::canceled("MOTION","moveSimultaneous",req.commandId):stopped;
        }
        if(!poll()) {
            if(connected) (void)stop(indices);
            if(quitting.load() || generation!=cancelGeneration.load()) return CommandResult::canceled("MOTION","moveSimultaneous",req.commandId);
            return fail(ErrorCategory::Unknown,"moveSimultaneous","多轴运动反馈中断或停止请求到达，结果以实际反馈为准",req.commandId);
        }
        const auto s=snapshot();
        bool allDone=true;
        for(auto &m:active) {
            if(m.done) continue;
            const auto *state=s.axis(m.id);
            const bool positive=m.target>m.startPos;
            bool unsafe=!s.plcSafety.motionAllowed() || !state || state->quality!=DataQuality::Fresh || state->faulted || truth(".Enable") || truth(m.fb+"Error");
            if(!unsafe) {
                unsafe=positive ? (!state->positiveDirectionAllowed.value_or(false)||state->positiveSoftLimit.value_or(false)||state->positiveHardLimit.value_or(false))
                                : (!state->negativeDirectionAllowed.value_or(false)||state->negativeSoftLimit.value_or(false)||state->negativeHardLimit.value_or(false));
            }
            if(unsafe) {
                cancelGeneration.fetch_add(1);
                const auto error=fail(ErrorCategory::Interlock,"moveSimultaneous","多轴并发定位期间检测到反馈异常、限位或联锁断开",req.commandId);
                auto stopped=stop(indices);return stopped.ok()?error:stopped;
            }
            m.acknowledged=m.acknowledged || truth(m.fb+"Busy") || truth(m.fb+"Active") || truth(m.fb+"Done") || state->moving;
            if(m.acknowledged && truth(m.fb+"Done") && state->stopConfirmed &&
               std::abs(state->position-m.target)<=configs.at(m.id).inPositionTolerance) {
                auto clr=write({{m.exec,0.0}});
                if(!clr.ok()) {(void)stop(indices);return clr;}
                ownedCommands.erase(m.index);
                m.done=true;
            } else {
                allDone=false;
            }
        }
        if(allDone) {
            activity.store(!ownedCommands.empty());
            poll();
            return CommandResult::success(req.commandId);
        }
        if(SteadyClock::now()>deadline) {
            auto stopped=stop(indices);
            return stopped.ok()?fail(ErrorCategory::Timeout,"moveSimultaneous","多轴并发定位确认或到位超时",req.commandId):stopped;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

CommandResult OpcUaMotionController::Impl::coupling(bool enabled,const CommandRequest &req, std::uint64_t confirmExistingEpoch) {
    if(!poll(true)) return fail(ErrorCategory::Transport,"coupling","同步状态读取失败",req.commandId);
    const auto s=snapshot();
    if(confirmExistingEpoch) {
        // An explicit operator acknowledgement only claims the already engaged pair.
        // Never fall through to a write if the PLC changed while the dialog was open.
        if(!enabled || s.connectionEpoch!=confirmExistingEpoch || !s.szDzConfirmationRequired ||
           !options.controlEnabled || !s.plcSafety.motionAllowed() || s.quality!=DataQuality::Fresh ||
           s.commandStateUnknown || s.monitoringDegraded || !valid(".Enable") || truth(".Enable"))
            return fail(ErrorCategory::Interlock,"coupling","同步反馈、控制权或 PLC 会话已变化，请重新核对",req.commandId);
        for(auto id:{AxisId::SZ,AxisId::DZ}) {
            const auto *axis=s.axis(id);
            if(!axis || !axis->ready || !axis->stopConfirmed || axis->quality!=DataQuality::Fresh)
                return fail(ErrorCategory::NotReady,"coupling","SZ/DZ 必须同时就绪并静止",req.commandId);
        }
        for(int i:{5,6,10}) for(const auto *f:{"Jog_F","Jog_R","AbsPosStart","IncPosStart","Axis_stop"})
            if(!valid(commandPrefix(i)+f) || truth(commandPrefix(i)+f))
                return fail(ErrorCategory::Busy,"coupling","同步通道已占用或反馈无效",req.commandId);
        coupledOffset=s.axis(AxisId::DZ)->position-s.axis(AxisId::SZ)->position;
        std::lock_guard<std::mutex> lock(snapshotMutex);
        couplingOwned=snap.szDzCouplingOwned=true;
        snap.szDzConfirmationRequired=false;
        snap.szDzCouplingAvailable=true;
        snap.szDzCouplingBlockReason.clear();
        return CommandResult::success(req.commandId);
    }
    if(enabled) {
        if(!options.controlEnabled || !s.plcSafety.motionAllowed() || !s.szDzCouplingAvailable)
            return fail(ErrorCategory::Interlock,"coupling",s.szDzCouplingBlockReason.empty()?"PLC 联锁未满足或只读模式":s.szDzCouplingBlockReason,req.commandId);
        if(truth("MAIN.GearStart") || s.szDzCoupled) return fail(ErrorCategory::Busy,"coupling","已有耦合不属于本会话，禁止接管",req.commandId);
        if(!s.axis(AxisId::SZ)->ready || !s.axis(AxisId::DZ)->ready || !s.axis(AxisId::SZ)->stopConfirmed || !s.axis(AxisId::DZ)->stopConfirmed)
            return fail(ErrorCategory::NotReady,"coupling","SZ/DZ 必须同时就绪并静止",req.commandId);
        for(int i:{5,6,10}) for(const auto *f:{"Jog_F","Jog_R","AbsPosStart","IncPosStart","Axis_stop"})
            if(!valid(commandPrefix(i)+f) || truth(commandPrefix(i)+f)) return fail(ErrorCategory::Busy,"coupling","同步相关命令通道已占用",req.commandId);
        coupledOffset=s.axis(AxisId::DZ)->position-s.axis(AxisId::SZ)->position;
    } else {
        if(!couplingOwned) return fail(ErrorCategory::PermissionDenied,"coupling","不解除其他控制端建立的同步",req.commandId);
        auto stopped=stop({5,6,10});if(!stopped.ok()) return stopped;
    }
    auto r=write({{"MAIN.GearStart",enabled?1:0}});if(!r.ok()) return r;
    // Claim authority only after positive feedback. An interrupted request never flips GearStart back.
    const auto deadline=SteadyClock::now()+std::chrono::seconds(3);
    const auto generation=cancelGeneration.load();
    do {
        if(enabled && (generation!=cancelGeneration.load() || quitting.load())) {
            (void)stop({5,6,10});
            return CommandResult::canceled("MOTION","coupling",req.commandId);
        }
        if(!poll(true)) {
            if(connected) (void)stop({5,6,10});
            return fail(ErrorCategory::Unknown,"coupling","同步切换结果未知",req.commandId);
        }
        auto current=snapshot();
        if(enabled && (!current.plcSafety.motionAllowed() || !valid("MAIN.GearStart") ||
            !valid(".Z2_Axis.Status.Coupled") || !valid("MAIN.amc_Pc_GearAxisControl.AX_GearIn.InGear") ||
            !valid("MAIN.amc_Pc_GearAxisControl.AX_GearIn.Error") || !valid("MAIN.amc_Pc_GearAxisControl.AX_GearOut.Error") ||
            truth("MAIN.amc_Pc_GearAxisControl.AX_GearIn.Error") || truth("MAIN.amc_Pc_GearAxisControl.AX_GearOut.Error"))) {
            (void)stop({5,6,10});
            return fail(ErrorCategory::Interlock,"coupling","同步建立时联锁或 SZ/DZ 电子齿轮反馈异常",req.commandId);
        }
        const bool released = valid("MAIN.GearStart") && !truth("MAIN.GearStart") &&
            valid(".Z2_Axis.Status.Coupled") && !truth(".Z2_Axis.Status.Coupled") &&
            valid("MAIN.amc_Pc_GearAxisControl.AX_GearIn.InGear") &&
            !truth("MAIN.amc_Pc_GearAxisControl.AX_GearIn.InGear") &&
            valid("MAIN.amc_Pc_GearAxisControl.AX_GearOut.Error") &&
            !truth("MAIN.amc_Pc_GearAxisControl.AX_GearOut.Error") &&
            truth("MAIN.amc_Pc_GearAxisControl.AX_GearOut.Done");
        if((enabled && truth("MAIN.GearStart") && current.szDzCoupled) || (!enabled && released)) {
            couplingOwned=enabled;
            std::lock_guard<std::mutex> lock(snapshotMutex);
            snap.szDzCouplingOwned=enabled;
            snap.szDzConfirmationRequired=false;
            snap.szDzCouplingAvailable=true;
            snap.szDzCouplingBlockReason.clear();
            return CommandResult::success(req.commandId);
        }
        if(truth("MAIN.amc_Pc_GearAxisControl.AX_GearIn.Error") || truth("MAIN.amc_Pc_GearAxisControl.AX_GearOut.Error")) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while(SteadyClock::now()<deadline);
    (void)stop({5,6,10});
    // Keep the last requested state. A late engagement needs explicit local confirmation.
    return fail(ErrorCategory::Unknown,"coupling","同步切换未收到有效确认",req.commandId);
}

void OpcUaMotionController::Impl::run() {
    while(!quitting.load()) {
        std::function<void()> task;
        {std::unique_lock<std::mutex> l(queueMutex);
         wake.wait_for(l,std::chrono::milliseconds(20),[this]{return quitting.load()||!queue.empty()||watchdogStop.load();});
         if(!queue.empty()) {task=std::move(queue.front());queue.pop_front();}}
        if(quitting.load()) break;
        if(watchdogStop.exchange(false) && activity.load()) {
            cancelGeneration.fetch_add(1);
            jogging.reset();auto r=stop(ownedCommands);if(!r.ok()) record(r.error);
        }
        if(task) {task();continue;}
        if(!connected && desiredConnection.load() && snapshot().reconnectPending && SteadyClock::now()>=retryAt) {
            {std::lock_guard<std::mutex> l(snapshotMutex);++snap.reconnectAttempts;}
            (void)attemptConnection();continue;
        }
        if(connected && SteadyClock::now()>=nextPoll) poll();
        if (jogging == AxisId::TR && linkedTrJog && !snapshot().verifiedSzDzLink())
            watchdogStop.store(true);
        if(connected && client) (void)UA_Client_run_iterate(client,0);
    }
    if(connected && !ownedCommands.empty()) (void)stop(ownedCommands);
    close();
    std::deque<std::function<void()>> pending;
    {std::lock_guard<std::mutex> l(queueMutex);pending.swap(queue);}
    // Finish queued promises with the now-disconnected state, so callers can join.
    for(auto &task:pending) task();
}

OpcUaMotionController::OpcUaMotionController(OpcUaMotionOptions o):impl_(std::make_unique<Impl>(std::move(o))) {}
OpcUaMotionController::~OpcUaMotionController()=default;
MotionSnapshot OpcUaMotionController::snapshot() const {return impl_->snapshot();}
AxisConfig OpcUaMotionController::axisConfig(AxisId id) const {
    std::lock_guard<std::mutex> l(impl_->snapshotMutex);
    auto i=impl_->configs.find(id);return i==impl_->configs.end()?AxisConfig{}:i->second;
}
CommandResult OpcUaMotionController::connect() {
    impl_->desiredConnection.store(true);
    auto r=impl_->invoke([this]{impl_->retryStep=0;return impl_->attemptConnection();});if(!r.ok()) impl_->record(r.error);return r;
}
CommandResult OpcUaMotionController::disconnect() {
    impl_->desiredConnection.store(false);
    impl_->cancelGeneration.fetch_add(1);
    return impl_->invoke([this]{
        CommandResult r=CommandResult::success();
        if(!impl_->ownedCommands.empty()) r=impl_->stop(impl_->ownedCommands);
        impl_->close();{std::lock_guard<std::mutex> l(impl_->snapshotMutex);impl_->snap.reconnectPending=false;impl_->snap.connectionDetail="已断开";}return r;
    },true);
}
CommandResult OpcUaMotionController::startFreeRunningMove(const FreeRunningMove &move,const CommandRequest &req) {
    return opcflight::Flight<Impl>::start(*impl_,move,req);
}
CommandResult OpcUaMotionController::move(AxisId id,double value,double speed,bool relative,const CommandRequest &req) {
    const auto generation=impl_->cancelGeneration.load();
    auto r=impl_->invoke([this,id,value,speed,relative,req,generation]{
        if(generation!=impl_->cancelGeneration.load()) return CommandResult::canceled("MOTION","move",req.commandId);
        return impl_->move(id,value,speed,relative,req);
    });if(!r.ok()) impl_->record(r.error);return r;
}
CommandResult OpcUaMotionController::moveSimultaneous(
    const std::vector<std::pair<AxisId,double>> &targets,double speed,const CommandRequest &req) {
    const auto generation=impl_->cancelGeneration.load();
    auto r=impl_->invoke([this,targets,speed,req,generation]{
        if(generation!=impl_->cancelGeneration.load()) return CommandResult::canceled("MOTION","moveSimultaneous",req.commandId);
        return impl_->moveSimultaneous(targets,speed,req);
    });if(!r.ok()) impl_->record(r.error);return r;
}
CommandResult OpcUaMotionController::moveTrModulo(double angleDeg,double speed,const CommandRequest &req) {
    const auto generation=impl_->cancelGeneration.load();
    auto r=impl_->invoke([this,angleDeg,speed,req,generation]{
        if(generation!=impl_->cancelGeneration.load()) return CommandResult::canceled("MOTION","moveTrModulo",req.commandId);
        return impl_->move(AxisId::TR,angleDeg,speed,false,req,true);
    });if(!r.ok()) impl_->record(r.error);return r;
}
CommandResult OpcUaMotionController::jogStart(AxisId id,int direction,double speed,const CommandRequest &req) {
    const auto generation=impl_->cancelGeneration.load();
    return impl_->invoke([this,id,direction,speed,req,generation]{
        if(direction!=1 && direction!=-1) return fail(ErrorCategory::InvalidArgument,"jog","点动方向无效",req.commandId);
        if(generation!=impl_->cancelGeneration.load() || (req.isCanceled && req.isCanceled())) return CommandResult::canceled("MOTION","jog",req.commandId);
        if(!impl_->poll(true)) return fail(ErrorCategory::Transport,"jog","PLC 反馈未知",req.commandId);
        auto s=impl_->snapshot();const auto *a=s.axis(id);if(!a) return unavailable("jog");
        auto r=impl_->check(id,a->position+direction*0.01,speed);if(!r.ok()) return r;
        const int index=id==AxisId::SZ && impl_->couplingOwned?10:binding(id)->arrayIndex;
        const auto prefix=commandPrefix(index);
        impl_->nativeJogActive.store(true);impl_->ownedCommands.insert(index);impl_->activity.store(true);
        bool edgeAttempted=false;
        r=impl_->write({{prefix+"JogSpeed",speed}});
        if(r.ok() && generation==impl_->cancelGeneration.load() && !(req.isCanceled && req.isCanceled())) {edgeAttempted=true;r=impl_->write({{prefix+(direction>0?"Jog_F":"Jog_R"),1}});}
        else if(r.ok()) r=CommandResult::canceled("MOTION","jog",req.commandId);
        if(!r.ok()) {
            const bool unknown=edgeAttempted && impl_->connected;
            if(!unknown) impl_->ownedCommands.erase(index);
            impl_->nativeJogActive.store(unknown);impl_->activity.store(!impl_->ownedCommands.empty());
            {std::lock_guard<std::mutex> l(impl_->snapshotMutex);impl_->snap.commandStateUnknown=impl_->snap.commandStateUnknown||edgeAttempted;}
            impl_->record(r.error);return r;
        }
        impl_->linkedTrJog = id == AxisId::TR && s.verifiedSzDzLink();
        impl_->jogging=id;
        return CommandResult::accepted(req.commandId);
    });
}
CommandResult OpcUaMotionController::jogStop(AxisId id) {
    impl_->cancelGeneration.fetch_add(1);
    const auto before=snapshot();if(before.connection!=ConnectionState::Connected) return fail(ErrorCategory::Unknown,"stop","离线，停止结果未知");
    const auto epoch=before.connectionEpoch;
    return impl_->invoke([this,id,epoch]{if(epoch!=impl_->snapshot().connectionEpoch || !impl_->connected) return fail(ErrorCategory::Unknown,"stop","会话已改变，停止命令未重发");
        const auto *b=binding(id);if(!b) return unavailable("stop");
        std::set<int> indices{b->arrayIndex};if((id==AxisId::SZ || id==AxisId::DZ) && impl_->couplingOwned) indices={5,6,10};
        auto r=impl_->stop(indices);if(!r.ok()) impl_->record(r.error);return r;
    },true);
}
void OpcUaMotionController::renewJogIntent(AxisId id) {
    (void)id; // Native PLC jog has no application heartbeat or automatic segment continuation.
}
CommandResult OpcUaMotionController::stopAll() {
    impl_->cancelGeneration.fetch_add(1);
    const auto before=snapshot();if(before.connection!=ConnectionState::Connected)
        return fail(ErrorCategory::Unknown,"stop","离线，停止结果未知");
    const auto epoch=before.connectionEpoch;
    return impl_->invoke([this,epoch]{if(epoch!=impl_->snapshot().connectionEpoch || !impl_->connected) return fail(ErrorCategory::Unknown,"stop","会话已改变，停止命令未重发");
        std::set<int> indices;for(const auto &b:bindings) indices.insert(b.arrayIndex);indices.insert(10);
        auto r=impl_->stop(indices);
        if(!r.ok()) impl_->record(r.error);return r;
    },true);
}
CommandResult OpcUaMotionController::resetFault(const CommandRequest &req) {
    const auto generation=impl_->cancelGeneration.load();
    return impl_->invoke([this,req,generation]{
        if(generation!=impl_->cancelGeneration.load()) return CommandResult::canceled("MOTION","reset",req.commandId);
        if(!impl_->poll()) return fail(ErrorCategory::Transport,"reset","PLC 未连接",req.commandId);
        const auto s=impl_->snapshot();
        if(!s.plcSafety.motionAllowed()) return fail(ErrorCategory::Interlock,"reset","PLC 联锁未恢复",req.commandId);
        if(impl_->truth(".Enable")) return fail(ErrorCategory::Busy,"reset","手持控制器使能中，禁止公共复位",req.commandId);
        for(auto id:kManualAxes) if(!s.axis(id)->stopConfirmed) return fail(ErrorCategory::NotReady,"reset","全局复位要求所有手动轴确认停止",req.commandId);
        for(int index:{1,2,3,4,5,6,7,8,9,10,11,12})
            for(const auto *field:{"Jog_F","Jog_R","AbsPosStart","IncPosStart"})
                if(!impl_->valid(commandPrefix(index)+field) || impl_->truth(commandPrefix(index)+field))
                    return fail(ErrorCategory::Busy,"reset","PLC 仍有运动请求或请求状态未知，禁止复位后意外续动",req.commandId);
        if(impl_->number(".TG_Axis.NcToPlc.ErrorCode")!=0) return unavailable("TG NC fault reset");
        if(impl_->truth("MAIN.RestError")) return fail(ErrorCategory::Busy,"reset","公共复位命令已被占用",req.commandId);
        auto r=impl_->write({{"MAIN.RestError",1}});if(!r.ok()) return r;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        auto clear=impl_->write({{"MAIN.RestError",0}});if(!clear.ok()) return clear;
        const auto until=SteadyClock::now()+std::chrono::seconds(3);
        do {
            if(!impl_->poll()) return fail(ErrorCategory::Unknown,"reset","复位反馈未知",req.commandId);
            const auto current=impl_->snapshot();bool clearFault=true;
            for(auto id:kManualAxes) if(current.axis(id)->quality!=DataQuality::Fresh || current.axis(id)->faulted) clearFault=false;
            if(clearFault) return CommandResult::success(req.commandId);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        } while(SteadyClock::now()<until);
        return fail(ErrorCategory::HardwareFault,"reset","PLC 故障仍未消除",req.commandId);
    });
}
CommandResult OpcUaMotionController::setSzDzCoupling(bool enabled,const CommandRequest &req, std::uint64_t confirmExistingEpoch) {
    if(!enabled) impl_->cancelGeneration.fetch_add(1);
    const auto generation=impl_->cancelGeneration.load();
    return impl_->invoke([this,enabled,req,generation,confirmExistingEpoch]{
        if(generation!=impl_->cancelGeneration.load()) return CommandResult::canceled("MOTION","coupling",req.commandId);
        return impl_->coupling(enabled,req,confirmExistingEpoch);},!enabled);
}
void OpcUaMotionController::setSafetySnapshotCallback(std::function<void(const MotionSnapshot &)> callback) {
    std::lock_guard<std::mutex> cbLock(impl_->safetyCbMutex);
    impl_->safetyCallback = std::move(callback);
}

} // namespace ct::acq
