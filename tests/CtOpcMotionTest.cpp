#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CtModules.h"
#include "acquisition/AcquisitionRuntime.h"
#include "acquisition/ContinuousLeadIn.h"
#include "ui/components/PlcStatusStrip.h"
#include "ui/components/SafetyStatusBanner.h"
#include "ui/components/StatusPanels.h"
#include "ui/layouts/WorkspaceLayout.h"
#include "ui/theme/ThemeManager.h"
#include <workbench/WorkbenchShell.h>
#include <gtest/gtest.h>
#include <open62541/server.h>
#include <open62541/server_config_default.h>
#include <open62541/plugin/accesscontrol_default.h>
#include <open62541/plugin/log_stdout.h>
#include <QApplication>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLockFile>
#include <QDir>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QLineEdit>
#include <QToolButton>
#include <QTest>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <future>
#include <map>
#include <limits>
#include <mutex>
#include <thread>
#include <variant>

using namespace ct::acq;
namespace {
using Scalar=std::variant<bool,double,UA_UInt32,UA_UInt16,std::vector<UA_UInt16>>;
std::string prefix(int i) {return "MAIN.AxisControl["+std::to_string(i)+"].";}
UA_Variant variant(const Scalar &v) {
    UA_Variant out;UA_Variant_init(&out);
    std::visit([&](auto value){using T=decltype(value);
        if constexpr(std::is_same_v<T,bool>) {UA_Boolean b=value;UA_Variant_setScalarCopy(&out,&b,&UA_TYPES[UA_TYPES_BOOLEAN]);}
        else if constexpr(std::is_same_v<T,double>) UA_Variant_setScalarCopy(&out,&value,&UA_TYPES[UA_TYPES_DOUBLE]);
        else if constexpr(std::is_same_v<T,UA_UInt32>) UA_Variant_setScalarCopy(&out,&value,&UA_TYPES[UA_TYPES_UINT32]);
        else if constexpr(std::is_same_v<T,UA_UInt16>) UA_Variant_setScalarCopy(&out,&value,&UA_TYPES[UA_TYPES_UINT16]);
        else UA_Variant_setArrayCopy(&out,value.data(),value.size(),&UA_TYPES[UA_TYPES_UINT16]);
    },v);return out;
}

// Flat symbols reproduce the external PLC contract, including independent NC
// feedback and latched Execute inputs. No real endpoint is used by this test.
class PlcServer {
public:
    UA_Server *server=nullptr;UA_UInt16 ns=0;UA_UInt16 port=0;
    struct NodeContext {PlcServer *self;std::string node;};
    struct Move {
        double current=0,target=0,speed=0;bool moving=false,absHigh=false,relHigh=false;
        bool stopHigh=false;SteadyClock::time_point stopReleasedAt{};
        bool jogHigh=false;
    };
    std::map<std::string,Scalar> data;
    std::map<int,Move> axes;
    std::map<std::string,std::unique_ptr<NodeContext>> contexts;
    std::vector<std::string> writes;
    std::vector<std::string> highWrites;
    std::mutex mutex;std::thread thread;std::atomic<bool> running{false};
    std::atomic<bool> loseFollower{false};
    std::atomic<double> followerBias{0};
    bool freeze=false;bool coupled=false;double offset=-20;
    std::atomic<int> pauseMs{0};
    SteadyClock::time_point previousTick=SteadyClock::now();
    std::string endpoint;

    PlcServer() {
        static std::atomic<unsigned> nextPort{48910};port=static_cast<UA_UInt16>(nextPort.fetch_add(1));
        server=UA_Server_new();auto *config=UA_Server_getConfig(server);
        if(UA_ServerConfig_setMinimal(config,port,nullptr)!=UA_STATUSCODE_GOOD) throw std::runtime_error("Test server configuration failed");
        if(config->logging) config->logging->log=[](void *,UA_LogLevel,UA_LogCategory,const char *,va_list){};
        endpoint="opc.tcp://127.0.0.1:"+std::to_string(port);
        UA_Array_delete(config->serverUrls,config->serverUrlsSize,&UA_TYPES[UA_TYPES_STRING]);
        config->serverUrls=static_cast<UA_String *>(UA_Array_new(1,&UA_TYPES[UA_TYPES_STRING]));config->serverUrlsSize=1;
        config->serverUrls[0]=UA_STRING_ALLOC(endpoint.c_str());
        config->allowNonePolicyPassword=true; // Restricted to loopback by serverUrls.
        UA_UsernamePasswordLogin login{UA_STRING_STATIC("tester"),UA_STRING_STATIC("local-test-only")};
        if(config->accessControl.clear) config->accessControl.clear(&config->accessControl);
        if(UA_AccessControl_default(config,false,nullptr,1,&login)!=UA_STATUSCODE_GOOD) throw std::runtime_error("Test user setup failed");
        UA_Server_addNamespace(server,"urn:test:extra-namespace");
        ns=UA_Server_addNamespace(server,"urn:BeckhoffAutomation:Ua:PLC1");
        for(const auto &b:plcAxisBindings()) {
            const auto c=prefix(b.arrayIndex),a="."+std::string(b.plcAxis)+"_Axis.",f="MAIN.amc_Pc_AxisControl"+std::string(b.functionBlock)+".",p="PRG_AxisPower."+std::string(b.powerBlock)+"Power.";
            double initial=isAngularAxis(b.id)?90.0:-700.0;
            if(b.id==AxisId::SCX || b.id==AxisId::SCZ) initial=-10;
            if(b.id==AxisId::SZ) initial=-800;
            if(b.id==AxisId::DZ) initial=-820;
            if(b.id==AxisId::TY) initial=-650;
            axes[b.arrayIndex]={initial,initial,0,false,false,false};
            for(const auto *n:{"Jog_F","Jog_R","AbsPosStart","IncPosStart","Axis_stop"}) add(c+n,false,true);
            for(const auto *n:{"JogSpeed","PosSpeed","Abspos","Incpos"}) add(c+n,0.0,true);
            add(c+"CurrentPos",initial);for(const auto *n:{"LIMIT_F","LIMIT_R","ERROR"}) add(c+n,false);add(c+"Static",true);
            for(const auto *n:{"Moving","NotMoving","StandStill","Homed","Error","ErrorStop","Disabled","Stopping","Operational","ControlLoopClosed","MotionCommandsLocked","IoDataInvalid","InTargetPosition","SoftLimitMinExceeded","SoftLimitMaxExceeded","Coupled"}) add(a+"Status."+n,false);
            for(const auto *n:{"NotMoving","StandStill","Homed","Operational","ControlLoopClosed","InTargetPosition"}) set(a+"Status."+n,true);
            add(a+"NcToPlc.AxisId",static_cast<UA_UInt32>(b.ncAxisId));
            add(a+"NcToPlc.ErrorCode",UA_UInt32(0));
            for(const auto *n:{"ActPos","ActVelo","SetVelo","TargetPos","PosDiff"}) add(a+"NcToPlc."+n,0.0);
            set(a+"NcToPlc.ActPos",initial);set(a+"NcToPlc.TargetPos",initial);
            for(const auto *n:{"Status","Enable_Positive","Enable_Negative"}) add(p+n,true);
            for(const auto *block:{"AX_MoveAbsolute","AX_MoveRelative","AX_Stop"})
                for(const auto *n:{"Busy","Active","Done","Error","ErrorID"}) {
                    if(std::string(n)=="ErrorID") add(f+block+"."+n,UA_UInt32(0));else add(f+block+"."+n,false);
                }
            for(const auto *field:{"Busy","Active","Error"}) add(f+"AX_JOG."+field,false);
            add(f+"AX_JOG.ErrorID",UA_UInt32(0));
        }
        add(".Axis_Limit",std::vector<UA_UInt16>(6,3));
        for(const auto *n:{"MAIN.DoorClosingSignal","MAIN.DoorLockKey",".Emer_Stop_Ok",".Emer_Stop_Limit",".Q_42KA02_1"}) add(n,true);
        for(const auto *n:{"MAIN.GearStart","MAIN.GearStart_V","MAIN.BrackControl","MAIN.RestError",".Enable"}) add(n,false,std::string(n)=="MAIN.GearStart"||std::string(n)=="MAIN.RestError");
        for(const auto *g:{"MAIN.amc_Pc_GearAxisControl.","MAIN.amc_Pc_GearAxisControl_V."})
            for(const auto *n:{"AX_GearIn.InGear","AX_GearIn.Error","AX_GearIn.ErrorID","AX_GearOut.Done","AX_GearOut.Error"}) {
                if(std::string(n)=="AX_GearIn.ErrorID") add(std::string(g)+n,UA_UInt32(0));else add(std::string(g)+n,false);
            }
        for(const auto *ax:{"V1","V2"}) {
            const auto p="."+std::string(ax)+"_Axis.";
            add(p+"Status.Coupled",false);add(p+"Status.IoDataInvalid",false);add(p+"Status.NotMoving",true);add(p+"NcToPlc.ActVelo",0.0);
        }
        for(const auto *block:{"AX_MoveAbsolute","AX_MoveRelative","AX_Stop"})
            for(const auto *n:{"Busy","Active","Done","Error","ErrorID"}) {
                const auto name=std::string("MAIN.amc_Pc_GearAxisControl.")+block+"."+n;
                if(std::string(n)=="ErrorID") add(name,UA_UInt32(0));else add(name,false);
            }
        for(int i:{10,11}) {
            for(const auto *n:{"Jog_F","Jog_R","AbsPosStart","IncPosStart","Axis_stop"}) add(prefix(i)+n,false,true);
            for(const auto *n:{"JogSpeed","PosSpeed","Abspos","Incpos"}) add(prefix(i)+n,0.0,true);
        }
        if(UA_Server_run_startup(server)!=UA_STATUSCODE_GOOD) throw std::runtime_error("Test server startup failed");
        running=true;thread=std::thread([this]{
            while(running.load()) {const auto pause=pauseMs.exchange(0);if(pause>0) std::this_thread::sleep_for(std::chrono::milliseconds(pause));
                {std::lock_guard<std::mutex> l(mutex);tick();UA_Server_run_iterate(server,false);}std::this_thread::sleep_for(std::chrono::milliseconds(2));}
        });
    }
    ~PlcServer() {shutdown();UA_Server_delete(server);}
    void shutdown() {if(!running.exchange(false)) return;if(thread.joinable()) thread.join();UA_Server_run_shutdown(server);}
    void restart() {ASSERT_FALSE(running.load());ASSERT_EQ(UA_Server_run_startup(server),UA_STATUSCODE_GOOD);
        running=true;previousTick=SteadyClock::now();thread=std::thread([this]{while(running.load()) {
            {std::lock_guard<std::mutex> l(mutex);tick();UA_Server_run_iterate(server,false);}std::this_thread::sleep_for(std::chrono::milliseconds(2));}});}
    void add(const std::string &name,Scalar value,bool observe=false) {
        data[name]=value;auto attr=UA_VariableAttributes_default;attr.value=variant(value);
        attr.dataType=attr.value.type->typeId;attr.accessLevel=UA_ACCESSLEVELMASK_READ|UA_ACCESSLEVELMASK_WRITE;
        auto id=UA_NODEID_STRING(ns,const_cast<char *>(name.c_str()));
        const auto rc=UA_Server_addVariableNode(server,id,UA_NODEID_NUMERIC(0,UA_NS0ID_OBJECTSFOLDER),
            UA_NODEID_NUMERIC(0,UA_NS0ID_HASCOMPONENT),UA_QUALIFIEDNAME(ns,const_cast<char *>(name.c_str())),
            UA_NODEID_NUMERIC(0,UA_NS0ID_BASEDATAVARIABLETYPE),attr,nullptr,nullptr);
        UA_Variant_clear(&attr.value);EXPECT_EQ(rc,UA_STATUSCODE_GOOD)<<name;
        if(observe) {
            auto context=std::make_unique<NodeContext>(NodeContext{this,name});
            UA_Server_setNodeContext(server,id,context.get());
            UA_ValueCallback callback{};
            callback.onWrite=[](UA_Server *,const UA_NodeId *,void *,const UA_NodeId *,void *ctx,const UA_NumericRange *,const UA_DataValue *v){
                auto &c=*static_cast<NodeContext *>(ctx);c.self->writes.push_back(c.node);
                if(v->hasValue && UA_Variant_isScalar(&v->value)) {
                    if(v->value.type==&UA_TYPES[UA_TYPES_BOOLEAN]) {
                        const bool b=*static_cast<UA_Boolean *>(v->value.data)!=0;c.self->data[c.node]=b;
                        if(b) c.self->highWrites.push_back(c.node);
                    }
                    if(v->value.type==&UA_TYPES[UA_TYPES_DOUBLE]) c.self->data[c.node]=*static_cast<UA_Double *>(v->value.data);
                }
            };
            UA_Server_setVariableNode_valueCallback(server,id,callback);contexts[name]=std::move(context);
        }
    }
    void set(const std::string &name,Scalar value) {
        data[name]=value;auto v=variant(value);
        UA_Server_writeValue(server,UA_NODEID_STRING(ns,const_cast<char *>(name.c_str())),v);UA_Variant_clear(&v);
    }
    void change(const std::string &name,Scalar value) {std::lock_guard<std::mutex> l(mutex);set(name,value);}
    void setPosition(AxisId id,double position) {
        std::lock_guard<std::mutex> l(mutex);
        const auto &b=*std::find_if(plcAxisBindings().begin(),plcAxisBindings().end(),[&](const auto &axis){return axis.id==id;});
        auto &m=axes.at(b.arrayIndex);m.current=position;m.target=position;m.moving=false;
        set("."+std::string(b.plcAxis)+"_Axis.NcToPlc.ActPos",position);
        set("."+std::string(b.plcAxis)+"_Axis.NcToPlc.TargetPos",position);
    }
    bool boolean(const std::string &n) {return std::get<bool>(data.at(n));}
    double number(const std::string &n) {return std::get<double>(data.at(n));}
    void rejectWrites(const std::string &n) {std::lock_guard<std::mutex> l(mutex);UA_Server_writeAccessLevel(server,UA_NODEID_STRING(ns,const_cast<char *>(n.c_str())),UA_ACCESSLEVELMASK_READ);}
    bool wrote(const std::string &n) {std::lock_guard<std::mutex> l(mutex);return std::find(writes.begin(),writes.end(),n)!=writes.end();}
    bool wroteHigh(const std::string &n) {std::lock_guard<std::mutex> l(mutex);return std::find(highWrites.begin(),highWrites.end(),n)!=highWrites.end();}
    bool readBoolean(const std::string &n) {std::lock_guard<std::mutex> l(mutex);return boolean(n);}
    std::vector<std::string> writeLog() {std::lock_guard<std::mutex> l(mutex);return writes;}
    std::size_t gearWrites() {
        std::lock_guard<std::mutex> l(mutex);
        return std::count(writes.begin(),writes.end(),"MAIN.GearStart");
    }
    std::size_t writeCount() {std::lock_guard<std::mutex> l(mutex);return writes.size();}
    void setFieldVFeedback() {
        change("MAIN.GearStart_V",false);
        change("MAIN.amc_Pc_GearAxisControl_V.AX_GearOut.Done",false);
        change(".V1_Axis.Status.IoDataInvalid",true);
        change(".V2_Axis.Status.IoDataInvalid",true);
        change(".V2_Axis.Status.Coupled",true);
    }
    void tick() {
        const auto now=SteadyClock::now();
        const double seconds=std::min(0.05,std::chrono::duration<double>(now-previousTick).count());previousTick=now;
        const bool gear=boolean("MAIN.GearStart");
        if(gear && !coupled) offset=axes.at(6).current-axes.at(5).current;
        coupled=gear;
        set("MAIN.amc_Pc_GearAxisControl.AX_GearIn.InGear",gear);set(".Z2_Axis.Status.Coupled",gear && !loseFollower.load());
        set("MAIN.amc_Pc_GearAxisControl.AX_GearOut.Done",!gear);
        if(boolean("MAIN.RestError")) for(const auto &b:plcAxisBindings()) {set(prefix(b.arrayIndex)+"ERROR",false);set("."+std::string(b.plcAxis)+"_Axis.Status.Error",false);if(b.id!=AxisId::TG) set("."+std::string(b.plcAxis)+"_Axis.NcToPlc.ErrorCode",UA_UInt32(0));}
        for(const auto &b:plcAxisBindings()) {
            auto &m=axes.at(b.arrayIndex);const auto a="."+std::string(b.plcAxis)+"_Axis.";
            const int channel=b.id==AxisId::SZ && gear?10:b.arrayIndex;
            const auto c=prefix(channel),f=channel==10?std::string("MAIN.amc_Pc_GearAxisControl."):"MAIN.amc_Pc_AxisControl"+std::string(b.functionBlock)+".";
            // Gear group feedback is created lazily below for completeness.
            if(channel==10 && !data.count(f+"AX_MoveRelative.Done"))
                for(const auto *block:{"AX_MoveAbsolute","AX_MoveRelative","AX_Stop"}) for(const auto *n:{"Done","Busy","Active","Error"}) add(f+block+"."+n,false);
            const bool abs=boolean(c+"AbsPosStart"),rel=boolean(c+"IncPosStart"),stop=boolean(c+"Axis_stop");
            if(m.stopHigh && !stop) m.stopReleasedAt=now+std::chrono::milliseconds(80);
            m.stopHigh=stop;
            const bool locked=stop || now<m.stopReleasedAt;
            set(a+"Status.Stopping",locked);set(a+"Status.MotionCommandsLocked",locked);
            if((abs&&!m.absHigh)||(rel&&!m.relHigh)) {
                m.target=abs?number(c+"Abspos"):m.current+number(c+"Incpos");
                if(abs && b.id==AxisId::TR) {
                    const auto turns=static_cast<long long>(std::nearbyint(m.current/36.0))/10;
                    m.target+=(turns>=0?turns:turns-1)*360.0;
                }
                m.speed=number(c+"PosSpeed");m.moving=true;
            }
            m.absHigh=abs;m.relHigh=rel;
            const bool jog=(boolean(c+"Jog_F") || boolean(c+"Jog_R")) && !stop;
            if(jog) {m.speed=number(c+"JogSpeed");m.moving=true;
                if(!freeze) m.current+=(boolean(c+"Jog_F")?1.0:-1.0)*m.speed*seconds;m.target=m.current;}
            else if(m.jogHigh) m.moving=false;
            m.jogHigh=jog;
            if(stop) {m.moving=false;m.target=m.current;}
            if(m.moving && !freeze && !jog) {
                const double step=m.speed*seconds;const double delta=m.target-m.current;
                if(std::abs(delta)<=step) {m.current=m.target;m.moving=false;} else m.current+=std::copysign(step,delta);
            }
            if(b.id==AxisId::DZ && gear) {m.current=axes.at(5).current+offset+followerBias.load();m.moving=axes.at(5).moving;}
            set(prefix(b.arrayIndex)+"CurrentPos",m.current);set(prefix(b.arrayIndex)+"Static",!m.moving);
            set(a+"NcToPlc.ActPos",m.current);set(a+"NcToPlc.ActVelo",m.moving?m.speed:0.0);set(a+"NcToPlc.SetVelo",m.moving?m.speed:0.0);set(a+"NcToPlc.TargetPos",m.target);
            set(a+"Status.Moving",m.moving);set(a+"Status.NotMoving",!m.moving);set(a+"Status.StandStill",!m.moving);set(a+"Status.InTargetPosition",!m.moving);
            for(const auto *block:{"AX_MoveAbsolute","AX_MoveRelative"}) {const bool high=std::string(block)=="AX_MoveAbsolute"?abs:rel;
                set(f+block+".Busy",high&&m.moving);set(f+block+".Active",high&&m.moving);set(f+block+".Done",high&&!m.moving);}
            set(f+"AX_Stop.Done",stop&&!m.moving);set(f+"AX_Stop.Active",stop);
            if(data.count(f+"AX_JOG.Busy")) {set(f+"AX_JOG.Busy",jog);set(f+"AX_JOG.Active",jog);}
        }
    }
    OpcUaMotionOptions options(bool control=true) const {
        OpcUaMotionOptions o;o.endpointUrl=endpoint;o.controlEnabled=control;o.allowInsecureLoopbackForTests=true;
        o.testCredentials=[]{return std::make_pair(std::string("tester"),std::string("local-test-only"));};return o;
    }
};

bool eventually(const std::function<bool()> &predicate,int timeout=1800) {
    const auto end=SteadyClock::now()+std::chrono::milliseconds(timeout);
    do {if(predicate()) return true;std::this_thread::sleep_for(std::chrono::milliseconds(15));} while(SteadyClock::now()<end);
    return false;
}
CommandRequest request() {CommandRequest r;r.commandId=42;r.timeout=std::chrono::milliseconds(3000);return r;}

CommandRequest flightRequest() {
    auto req=request();
    req.runId="loopback-flight";
    req.lease={11,3,PairId::P300_AREA,req.runId,false,true,true};
    return req;
}

TEST(OpcMotion,FlightThreePlansPreflightAndReversePositionWithoutExposure) {
    PlcServer plc;
    auto opt=plc.options();
    opt.trFullRotationEnabled=true;
    opt.trSpeedLimitDegPerSecond=25;
    plc.setPosition(AxisId::TR,0);
    plc.setPosition(AxisId::TX,AreaTrajectory::txCenterMm);
    MotionControllerAdapter motion({true,{},4,opt});
    ASSERT_TRUE(motion.connect().ok());
    auto req=flightRequest();
    ScanRecipe r;
    r.kind=ScanKind::AreaContinuousCT;
    r.trigger=TriggerMode::FreeRunning;
    r.areaRoi={true,0,0,20,20};
    r.detectorModeId=0;
    r.rateHz=10;
    r.framesPerProjection=1;
    r.discardFrames=0;
    r.projectionCount=180;
    r.continuousAngularVelDegPerSec=20;
    r.freeRunningTiming=ContinuousTiming{5000000,200000000,0.5,0.1};
    for (auto pattern:{CtScanPattern::StandardCircular,CtScanPattern::TxOffset,CtScanPattern::Helical}) {
        r.scanPattern=pattern;
        r.trajectory.txOffsetMm=pattern==CtScanPattern::TxOffset ? 8 : 0;
        r.trajectory.pitchMm=pattern==CtScanPattern::Helical ? -3.6 : 0;
        r.rotationDirection=pattern==CtScanPattern::TxOffset ? -1 : 1;
        plc.setPosition(AxisId::TR,0);
        const auto tx=AreaTrajectory::txCenterMm+r.trajectory.txOffsetMm;
        plc.setPosition(AxisId::TX,tx);
        ASSERT_TRUE(eventually([&]{auto s=motion.snapshot();
            return s.axis(AxisId::TX)->position==tx && s.axis(AxisId::TR)->position==0;}));
        if (pattern==CtScanPattern::Helical) ASSERT_TRUE(motion.setManualSzDzCoupling(true,req).ok());
        const auto s=motion.snapshot();
        const auto valid=validateAreaTrajectory(r,s,motion);
        ASSERT_TRUE(valid.ok())<<valid.message;
        const auto plan=ContinuousLeadIn::plan(r,s,motion);
        EXPECT_DOUBLE_EQ(plan.scan.rotationDeg,370*r.rotationDirection);
        const auto back=motion.startFreeRunningMove(plan.positioning,req);
        ASSERT_TRUE(back.ok())<<back.error.message;
        ASSERT_TRUE(eventually([&]{return !motion.snapshot().trajectoryActive;}));
        const auto end=motion.snapshot();
        ASSERT_TRUE(end.lastError.ok())<<end.lastError.message;
        EXPECT_NEAR(end.axis(AxisId::TR)->position,-10*r.rotationDirection,0.02);
        EXPECT_DOUBLE_EQ(end.axis(AxisId::TX)->position,tx);
        for (auto id:{AxisId::SZ,AxisId::DZ})
            EXPECT_NEAR(end.axis(id)->position,s.axis(id)->position-r.trajectory.pitchMm/36.,0.02);
    }
}

TEST(OpcMotion,FlightRelativeTurnAndLinkedHelixUseIndependentSpeeds) {
    PlcServer plc;
    auto opt=plc.options();
    opt.trFullRotationEnabled=true;
    opt.trSpeedLimitDegPerSecond=25;
    MotionControllerAdapter motion({true,{},4,opt});
    ASSERT_TRUE(motion.connect().ok());
    const auto s=motion.snapshot();
    ASSERT_TRUE(s.supportsFreeRunningMove);
    const auto epoch=s.connectionEpoch;
    auto req=flightRequest();
    EXPECT_FALSE(motion.startFreeRunningMove({epoch+1,10,0,0.51,0.02,FlightOrigin::capture(motion.snapshot())},req).ok());
    EXPECT_FALSE(motion.startFreeRunningMove({epoch,10,0,0.51,0.02,FlightOrigin::capture(motion.snapshot())},request()).ok());
    EXPECT_FALSE(motion.startFreeRunningMove({epoch,10,0.1,0.51,0.02,FlightOrigin::capture(motion.snapshot())},req).ok());
    EXPECT_FALSE(motion.startFreeRunningMove({epoch,20,0,0.51,0.02,FlightOrigin::capture(motion.snapshot())},req).ok());
    EXPECT_EQ(plc.writeCount(),0u);
    const auto back=motion.startFreeRunningMove({epoch,-10,0,0.51,0.02,FlightOrigin::capture(motion.snapshot())},req);
    ASSERT_TRUE(back.ok())<<back.error.message;
    ASSERT_TRUE(motion.snapshot().trajectoryActive);
    ASSERT_TRUE(eventually([&]{return !motion.snapshot().trajectoryActive;}));
    EXPECT_TRUE(motion.snapshot().lastError.ok())<<motion.snapshot().lastError.message;
    EXPECT_NEAR(motion.snapshot().axis(AxisId::TR)->position,80,0.02);
    ASSERT_TRUE(motion.setManualSzDzCoupling(true,req).ok());
    const auto gearWrites=plc.gearWrites();
    const auto helix=motion.startFreeRunningMove({epoch,10,0.1,0.51,0.02,FlightOrigin::capture(motion.snapshot())},req);
    ASSERT_TRUE(helix.ok())<<helix.error.message;
    ASSERT_TRUE(eventually([&]{return !motion.snapshot().trajectoryActive;}));
    const auto end=motion.snapshot();
    EXPECT_TRUE(end.lastError.ok())<<end.lastError.message;
    EXPECT_TRUE(end.verifiedSzDzLink());
    EXPECT_NEAR(end.axis(AxisId::TR)->position,90,0.02);
    EXPECT_NEAR(end.axis(AxisId::SZ)->position,-799.9,0.02);
    EXPECT_NEAR(end.axis(AxisId::DZ)->position,-819.9,0.02);
    EXPECT_EQ(plc.gearWrites(),gearWrites);
    std::lock_guard lock(plc.mutex);
    EXPECT_DOUBLE_EQ(plc.number(prefix(7)+"PosSpeed"),20);
    EXPECT_DOUBLE_EQ(plc.number(prefix(10)+"PosSpeed"),0.2);
    for (int i:{5,6,7,10}) EXPECT_FALSE(plc.boolean(prefix(i)+"IncPosStart"));
    for (int i:{5,6}) EXPECT_EQ(std::count(plc.highWrites.begin(),plc.highWrites.end(),prefix(i)+"IncPosStart"),0);
}

TEST(OpcMotion,FlightRejectsRepositionedOriginBeforeAnyWrite) {
    PlcServer plc;
    auto opt=plc.options();
    opt.trFullRotationEnabled=true;
    opt.trSpeedLimitDegPerSecond=25;
    OpcUaMotionController motion(opt);
    ASSERT_TRUE(motion.connect().ok());
    const auto s=motion.snapshot();
    const auto req=flightRequest();
    FreeRunningMove move{s.connectionEpoch,10,0,0.51,0.02};
    EXPECT_FALSE(motion.startFreeRunningMove(move,req).ok());
    move.origin=FlightOrigin::capture(s);
    ASSERT_TRUE(move.origin);
    for (auto id:{AxisId::TR,AxisId::TX,AxisId::SZ,AxisId::DZ}) {
        plc.setPosition(id,s.axis(id)->position+0.1);
        EXPECT_FALSE(motion.startFreeRunningMove(move,req).ok());
        plc.setPosition(id,s.axis(id)->position);
    }
    EXPECT_EQ(plc.writeCount(),0u);
}

TEST(OpcMotion,FlightFailsWhenFollowerStopsShortWithinCouplingBand) {
    PlcServer plc;
    auto opt=plc.options();
    opt.trFullRotationEnabled=true;
    opt.trSpeedLimitDegPerSecond=25;
    OpcUaMotionController motion(opt);
    ASSERT_TRUE(motion.connect().ok());
    auto req=flightRequest();
    ASSERT_TRUE(motion.setSzDzCoupling(true,req).ok());
    const auto s=motion.snapshot();
    FreeRunningMove move{s.connectionEpoch,10,0.1,0.51,0.02,FlightOrigin::capture(s)};
    ASSERT_TRUE(motion.startFreeRunningMove(move,req).ok());
    plc.followerBias.store(-0.08);
    ASSERT_TRUE(eventually([&]{return !motion.snapshot().trajectoryActive;},5000));
    EXPECT_FALSE(motion.snapshot().lastError.ok());
    EXPECT_TRUE(motion.snapshot().allAxesStopped());
}

TEST(OpcMotion,FlightStopAndCouplingLossCancelBothCommands) {
    PlcServer plc;
    auto opt=plc.options();
    opt.trFullRotationEnabled=true;
    opt.trSpeedLimitDegPerSecond=25;
    OpcUaMotionController motion(opt);
    ASSERT_TRUE(motion.connect().ok());
    auto req=flightRequest();
    const auto epoch=motion.snapshot().connectionEpoch;
    ASSERT_TRUE(motion.setSzDzCoupling(true,req).ok());
    const auto n=plc.gearWrites();
    FreeRunningMove move{epoch,370,3.7,18.51,0.02,FlightOrigin::capture(motion.snapshot())};
    const auto first=motion.startFreeRunningMove(move,req);
    ASSERT_TRUE(first.ok())<<first.error.message;
    EXPECT_TRUE(motion.stopAll().ok());
    EXPECT_TRUE(motion.snapshot().allAxesStopped());
    move.origin=FlightOrigin::capture(motion.snapshot());
    ASSERT_TRUE(motion.startFreeRunningMove(move,req).ok());
    plc.loseFollower.store(true);
    ASSERT_TRUE(eventually([&]{return !motion.snapshot().trajectoryActive;},5000));
    EXPECT_FALSE(motion.snapshot().lastError.ok());
    EXPECT_TRUE(motion.snapshot().allAxesStopped());
    EXPECT_EQ(plc.gearWrites(),n);
}

TEST(OpcMotion,FlightDeniedBeforeControlAndFullTravelAndBeforeEdge) {
    for (int mode:{0,1,2}) {
        PlcServer plc;
        auto opt=plc.options(mode!=0);
        opt.trFullRotationEnabled=mode!=1;
        OpcUaMotionController motion(opt);
        ASSERT_TRUE(motion.connect().ok());
        const auto s=motion.snapshot();
        auto req=flightRequest();
        if (mode==2) req.isCanceled=[&]{return plc.writeCount()>0;};
        EXPECT_FALSE(motion.startFreeRunningMove({s.connectionEpoch,10,0,20.01,0.02,FlightOrigin::capture(s)},req).ok());
        EXPECT_EQ(plc.writeCount(),mode==2 ? 2u : 0u);
        EXPECT_TRUE(motion.snapshot().allAxesStopped());
    }
}

TEST(OpcMotion,ExactMappingAndDynamicNamespaceReadOnlyConnect) {
    const int expected[]={7,1,3,2,4,6,5,8,9,12};std::size_t i=0;
    for(const auto &b:plcAxisBindings()) EXPECT_EQ(b.arrayIndex,expected[i++]);
    PlcServer plc;OpcUaMotionController motion(plc.options(false));ASSERT_TRUE(motion.connect().ok());
    EXPECT_NE(plc.ns,4);const auto s=motion.snapshot();EXPECT_TRUE(s.plcSafety.motionAllowed());
    for(auto id:kManualAxes) {ASSERT_NE(s.axis(id),nullptr);EXPECT_EQ(s.axis(id)->quality,DataQuality::Fresh)<<toString(id);EXPECT_TRUE(s.axis(id)->ready)<<toString(id);}
    EXPECT_EQ(plc.writeCount(),0u);EXPECT_TRUE(motion.disconnect().ok());EXPECT_EQ(plc.writeCount(),0u);
}
TEST(OpcMotion,LinearSpeedCeiling25PreservesRotarySpeedAndRejectsExcess) {
    PlcServer plc;auto options=plc.options();options.commissioningSpeedLimit=25;
    OpcUaMotionController motion(options);ASSERT_TRUE(motion.connect().ok());
    for(auto id:kManualAxes) EXPECT_DOUBLE_EQ(motion.axisConfig(id).maxVelocity,id==AxisId::TR?0.5:(id==AxisId::TG?15.0:25))<<toString(id);
    ASSERT_TRUE(motion.move(AxisId::TX,1,25,true,request()).ok());
    const auto writes=plc.writeCount();
    EXPECT_FALSE(motion.move(AxisId::TX,1,25.01,true,request()).ok());
    EXPECT_FALSE(motion.move(AxisId::TR,0.1,25,true,request()).ok());EXPECT_EQ(plc.writeCount(),writes);
    options.commissioningSpeedLimit=25.01;OpcUaMotionController invalid(options);EXPECT_FALSE(invalid.connect().ok());
}
TEST(OpcMotion,TrModuloPreservesAccumulatedTurnsAndTakesShortestPathAcrossZero) {
    PlcServer plc;plc.setPosition(AxisId::TR,13679.9);auto options=plc.options();options.trFullRotationEnabled=true;
    OpcUaMotionController motion(options);ASSERT_TRUE(motion.connect().ok());
    EXPECT_TRUE(motion.axisConfig(AxisId::TR).unlimitedRotarySlipRing);
    ASSERT_TRUE(motion.moveTrModulo(0.1,0.5,request()).ok());EXPECT_NEAR(motion.snapshot().axis(AxisId::TR)->position,13680.1,0.02);
    ASSERT_TRUE(motion.moveTrModulo(359.9,0.5,request()).ok());EXPECT_NEAR(motion.snapshot().axis(AxisId::TR)->position,13679.9,0.02);
    ASSERT_TRUE(motion.moveTrModulo(360,0.5,request()).ok());EXPECT_NEAR(motion.snapshot().axis(AxisId::TR)->position,13680,0.02);
    plc.setPosition(AxisId::TR,-360.1);
    ASSERT_TRUE(motion.moveTrModulo(0.1,0.5,request()).ok());EXPECT_NEAR(motion.snapshot().axis(AxisId::TR)->position,-359.9,0.02);
    plc.setPosition(AxisId::TR,90); // Full-turn mode must not retain the original +/-10 degree envelope.
    ASSERT_TRUE(motion.moveTrModulo(90.1,0.5,request()).ok());EXPECT_NEAR(motion.snapshot().axis(AxisId::TR)->position,90.1,0.02);
    EXPECT_TRUE(plc.wroteHigh("MAIN.AxisControl[7].IncPosStart"));EXPECT_FALSE(plc.wroteHigh("MAIN.AxisControl[7].AbsPosStart"));
}
TEST(OpcMotion,TrFullRotationIsExplicitAndInvalidModuloTargetsNeverWrite) {
    PlcServer plc;OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    EXPECT_FALSE(motion.axisConfig(AxisId::TR).unlimitedRotarySlipRing);
    EXPECT_FALSE(motion.moveTrModulo(110,0.5,request()).ok());
    for(double angle:{-0.1,360.1,std::numeric_limits<double>::infinity(),std::numeric_limits<double>::quiet_NaN()})
        EXPECT_FALSE(motion.moveTrModulo(angle,0.5,request()).ok());
    EXPECT_EQ(plc.writeCount(),0u);
}
TEST(OpcMotion,ManualTrModuloBudgetAllowsMovesLongerThanTenSeconds) {
    PlcServer plc;QTemporaryDir dir;RuntimeOptions options;
    options.projectRoot=dir.filePath("project").toStdWString();options.motionOpcUa=plc.options();options.motionOpcUa->trFullRotationEnabled=true;
    AcquisitionRuntime runtime(options);ASSERT_TRUE(runtime.devices().connectMotionOnly().ok());
    ASSERT_TRUE(runtime.auth().authenticate("engineer","engineer").ok);
    const auto start=SteadyClock::now();
    const auto result=runtime.devices().moveTrModulo(96,0.5);
    ASSERT_TRUE(result.ok())<<result.error.message<<" native="<<result.error.nativeCode;
    EXPECT_GT(SteadyClock::now()-start,std::chrono::seconds(10));
    EXPECT_NEAR(runtime.motionAdapter().snapshot().axis(AxisId::TR)->position,96,0.02);
}
TEST(OpcMotion,RelativeAndAbsoluteNeedRealCompletionAndParametersPrecedeEdge) {
    PlcServer plc;OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    const double initial=motion.snapshot().axis(AxisId::TX)->position;
    ASSERT_TRUE(motion.move(AxisId::TX,0.2,0.5,true,request()).ok());
    EXPECT_NEAR(motion.snapshot().axis(AxisId::TX)->position,initial+0.2,0.02);
    ASSERT_TRUE(motion.move(AxisId::TX,initial,0.5,false,request()).ok());
    EXPECT_NEAR(motion.snapshot().axis(AxisId::TX)->position,initial,0.02);
    EXPECT_TRUE(plc.wrote("MAIN.AxisControl[1].IncPosStart"));EXPECT_TRUE(plc.wrote("MAIN.AxisControl[1].AbsPosStart"));
    for(const auto &n:plc.writeLog()) EXPECT_EQ(n.find("CurrentPos"),std::string::npos);
}
TEST(OpcMotion,RelativeDistanceHasNoArtificialTenUnitCapButKeepsNcLimits) {
    PlcServer plc;auto options=plc.options();options.commissioningSpeedLimit=25;
    OpcUaMotionController motion(options);ASSERT_TRUE(motion.connect().ok());
    const auto initial=motion.snapshot().axis(AxisId::TX)->position;
    ASSERT_TRUE(motion.move(AxisId::TX,12,25,true,request()).ok());
    EXPECT_NEAR(motion.snapshot().axis(AxisId::TX)->position,initial+12,0.02);
    const auto writes=plc.writeCount();
    for(double distance:{1e20,std::numeric_limits<double>::infinity(),std::numeric_limits<double>::quiet_NaN()})
        EXPECT_FALSE(motion.move(AxisId::TX,distance,25,true,request()).ok());
    EXPECT_EQ(plc.writeCount(),writes);
}
TEST(OpcMotion,HomedIsIndependentOfReadyAndFault) {
    PlcServer plc;plc.change(".X1_Axis.Status.Homed",false);OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    auto a=*motion.snapshot().axis(AxisId::TX);EXPECT_TRUE(a.ready);EXPECT_FALSE(a.homed);EXPECT_FALSE(a.faulted);
    EXPECT_FALSE(motion.move(AxisId::TX,-699,0.5,false,request()).ok());
    plc.change(".X1_Axis.Status.Homed",true);plc.change("PRG_AxisPower.X1Power.Status",false);
    ASSERT_TRUE(eventually([&]{return !motion.snapshot().axis(AxisId::TX)->ready;}));EXPECT_TRUE(motion.snapshot().axis(AxisId::TX)->homed);
}
TEST(OpcMotion,EveryManualAxisUsesItsOwnRelativeCommandChannel) {
    PlcServer plc;OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    for(const auto &b:plcAxisBindings()) {
        const auto start=motion.snapshot().axis(b.id)->position;
        auto result=motion.move(b.id,0.02,0.5,true,request());
        ASSERT_TRUE(result.ok())<<toString(b.id)<<": "<<result.error.message;
        EXPECT_TRUE(plc.wroteHigh(prefix(b.arrayIndex)+"IncPosStart"))<<toString(b.id);
        EXPECT_NEAR(motion.snapshot().axis(b.id)->position,start+0.02,0.002)<<toString(b.id);
    }
}
TEST(OpcMotion,OneBadAxisDoesNotTurnOthersUnknownOrReady) {
    PlcServer plc;plc.change(".X1_Axis.NcToPlc.AxisId",UA_UInt32(999));OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    auto s=motion.snapshot();EXPECT_FALSE(s.axis(AxisId::TX)->ready);EXPECT_EQ(s.axis(AxisId::TX)->quality,DataQuality::Unknown);
    EXPECT_TRUE(s.axis(AxisId::DX)->ready);EXPECT_EQ(s.axis(AxisId::DX)->quality,DataQuality::Fresh);
    EXPECT_FALSE(motion.move(AxisId::TX,0.1,0.5,true,request()).ok());EXPECT_EQ(plc.writeCount(),0u);
}
TEST(OpcMotion,SafetyFieldsAreIndependentAndFailClosed) {
    for(const char *node:{"MAIN.DoorClosingSignal","MAIN.DoorLockKey",".Emer_Stop_Ok",".Emer_Stop_Limit",".Q_42KA02_1"}) {
        PlcServer plc;plc.change(node,false);OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
        EXPECT_FALSE(motion.snapshot().plcSafety.motionAllowed());EXPECT_FALSE(motion.move(AxisId::TX,0.1,0.5,true,request()).ok());EXPECT_EQ(plc.writeCount(),0u);
    }
}
TEST(OpcMotion,ReadOnlyModeCannotWriteEvenWhenMoveResetOrCouplingCalled) {
    PlcServer plc;OpcUaMotionController motion(plc.options(false));ASSERT_TRUE(motion.connect().ok());
    EXPECT_FALSE(motion.move(AxisId::TX,0.1,0.5,true,request()).ok());
    EXPECT_FALSE(motion.resetFault(request()).ok());EXPECT_FALSE(motion.setSzDzCoupling(true,request()).ok());
    EXPECT_TRUE(motion.stopAll().ok());EXPECT_EQ(plc.writeCount(),0u);
}
TEST(OpcMotion,DirectionalLimitAllowsEscapeAndReportsHardSoftSeparately) {
    PlcServer plc;plc.change(".Axis_Limit",std::vector<UA_UInt16>{2,3,3,3,3,3});plc.change(".X1_Axis.Status.SoftLimitMaxExceeded",true);
    OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    auto a=*motion.snapshot().axis(AxisId::TX);EXPECT_TRUE(a.positiveHardLimit.value_or(false));EXPECT_TRUE(a.positiveSoftLimit.value_or(false));
    EXPECT_FALSE(motion.move(AxisId::TX,0.1,0.5,true,request()).ok());EXPECT_TRUE(motion.move(AxisId::TX,-0.1,0.5,true,request()).ok());
    EXPECT_FALSE(motion.snapshot().axis(AxisId::SCX)->positiveHardLimit.has_value());
}
TEST(OpcMotion,PartialWriteFailureNeverTriggersStart) {
    PlcServer plc;plc.rejectWrites("MAIN.AxisControl[1].Abspos");OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    EXPECT_FALSE(motion.move(AxisId::TX,-699,0.5,false,request()).ok());EXPECT_FALSE(plc.wrote("MAIN.AxisControl[1].AbsPosStart"));
}
TEST(OpcMotion,StepCancelBeforeWriteAndBeforeTriggerNeverStartsTr) {
    PlcServer plc;
    auto options = plc.options();
    options.trFullRotationEnabled = true;
    OpcUaMotionController motion(options);
    ASSERT_TRUE(motion.connect().ok());
    auto req = request();
    req.isCanceled = [] { return true; };
    EXPECT_EQ(motion.move(AxisId::TR,1,0.5,true,req).error.category,ErrorCategory::Canceled);
    EXPECT_EQ(plc.writeCount(),0u);
    req.isCanceled = [&] { return plc.wrote("MAIN.AxisControl[7].Incpos"); };
    EXPECT_EQ(motion.move(AxisId::TR,1,0.5,true,req).error.category,ErrorCategory::Canceled);
    EXPECT_TRUE(plc.wrote("MAIN.AxisControl[7].Incpos"));
    EXPECT_FALSE(plc.wroteHigh("MAIN.AxisControl[7].IncPosStart"));
}

TEST(OpcMotion,StopPreemptsLongRunningMoveAndClearsExecute) {
    PlcServer plc;{std::lock_guard<std::mutex> l(plc.mutex);plc.freeze=true;}
    OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    auto moving=std::async(std::launch::async,[&]{return motion.move(AxisId::TX,1,0.5,true,request());});
    ASSERT_TRUE(eventually([&]{return motion.snapshot().axis(AxisId::TX)->moving;}));
    const auto startStop=SteadyClock::now();
    EXPECT_TRUE(motion.jogStop(AxisId::TX).ok());EXPECT_FALSE(moving.get().ok());
    EXPECT_GE(SteadyClock::now()-startStop,std::chrono::milliseconds(70));
    EXPECT_FALSE(plc.readBoolean(".X1_Axis.Status.MotionCommandsLocked"));
    EXPECT_TRUE(motion.snapshot().axis(AxisId::TX)->stopConfirmed);
    EXPECT_FALSE(plc.readBoolean("MAIN.AxisControl[1].IncPosStart"));EXPECT_FALSE(plc.readBoolean("MAIN.AxisControl[1].Axis_stop"));
}
TEST(OpcMotion,DoorOpenDuringMoveStopsAndDoesNotResumeOnRecovery) {
    PlcServer plc;{std::lock_guard<std::mutex> l(plc.mutex);plc.freeze=true;}
    OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    auto moving=std::async(std::launch::async,[&]{return motion.move(AxisId::TX,1,0.5,true,request());});
    ASSERT_TRUE(eventually([&]{return motion.snapshot().axis(AxisId::TX)->moving;}));plc.change("MAIN.DoorClosingSignal",false);
    EXPECT_FALSE(moving.get().ok());EXPECT_TRUE(motion.snapshot().axis(AxisId::TX)->stopConfirmed);
    plc.change("MAIN.DoorClosingSignal",true);std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(motion.snapshot().axis(AxisId::TX)->moving);
}
TEST(OpcMotion,NativeJogUsesConfiguredSpeedAndReleaseStops) {
    PlcServer plc;OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    const double initial=motion.snapshot().axis(AxisId::TX)->position;
    ASSERT_TRUE(motion.jogStart(AxisId::TX,1,0.5,request()).ok());
    ASSERT_TRUE(eventually([&]{return motion.snapshot().axis(AxisId::TX)->position>initial+0.02;}));
    EXPECT_TRUE(motion.jogStop(AxisId::TX).ok());
    EXPECT_TRUE(plc.wroteHigh("MAIN.AxisControl[1].Jog_F"));EXPECT_FALSE(plc.readBoolean("MAIN.AxisControl[1].Jog_F"));
    EXPECT_FALSE(plc.wroteHigh("MAIN.AxisControl[1].IncPosStart"));
    {std::lock_guard<std::mutex> l(plc.mutex);EXPECT_DOUBLE_EQ(plc.number("MAIN.AxisControl[1].JogSpeed"),0.5);}
}
TEST(OpcMotion,DisconnectNeverClaimsStoppedOrReplaysCommand) {
    PlcServer plc;OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());plc.shutdown();
    ASSERT_TRUE(eventually([&]{return motion.snapshot().connection!=ConnectionState::Connected;},2500));
    auto s=motion.snapshot();EXPECT_FALSE(s.plcSafety.motionAllowed());EXPECT_FALSE(s.axis(AxisId::TX)->stopConfirmed);
    EXPECT_FALSE(motion.jogStop(AxisId::TX).ok());
}
TEST(OpcMotion,SyncRequiresHealthyZGearAndRejectsExternalOwnership) {
    PlcServer plc;
    plc.change("MAIN.amc_Pc_GearAxisControl.AX_GearIn.Error",true);
    OpcUaMotionController motion(plc.options());
    ASSERT_TRUE(motion.connect().ok());
    EXPECT_FALSE(motion.setSzDzCoupling(true,request()).ok());
    EXPECT_EQ(plc.writeCount(),0u);
    plc.change("MAIN.amc_Pc_GearAxisControl.AX_GearIn.Error",false);
    plc.change("MAIN.GearStart",true);
    // The fixture writes the external command through the same tracked server node.
    const auto externalWrites=plc.writeCount();
    ASSERT_TRUE(eventually([&]{return motion.snapshot().szDzCoupled;}));
    EXPECT_FALSE(motion.setSzDzCoupling(true,request()).ok());
    EXPECT_FALSE(motion.setSzDzCoupling(false,request()).ok());
    EXPECT_EQ(plc.writeCount(),externalWrites);
    EXPECT_TRUE(plc.readBoolean("MAIN.GearStart"));
}
TEST(OpcMotion, PreservesGearOnStopDisconnectAndExitAndConfirmsWithoutWriting) {
    PlcServer plc;
    plc.setFieldVFeedback();
    {
        OpcUaMotionController motion(plc.options());
        ASSERT_TRUE(motion.connect().ok());
        ASSERT_TRUE(motion.setSzDzCoupling(true,request()).ok());
        const auto first=motion.snapshot().connectionEpoch;
        ASSERT_EQ(plc.gearWrites(),1u);
        ASSERT_TRUE(motion.stopAll().ok());
        EXPECT_TRUE(motion.snapshot().szDzCouplingOwned);
        EXPECT_TRUE(plc.readBoolean("MAIN.GearStart"));
        ASSERT_TRUE(motion.disconnect().ok());
        EXPECT_FALSE(motion.snapshot().szDzCouplingOwned);
        ASSERT_TRUE(motion.connect().ok());
        ASSERT_TRUE(eventually([&]{return motion.snapshot().szDzConfirmationRequired;}));
        const auto epoch=motion.snapshot().connectionEpoch;
        ASSERT_NE(epoch,first);
        const auto count=plc.writeCount();
        EXPECT_FALSE(motion.setSzDzCoupling(true,request(),first).ok());
        EXPECT_FALSE(motion.setSzDzCoupling(false,request()).ok());
        EXPECT_FALSE(motion.move(AxisId::SZ,0.1,0.5,true,request()).ok());
        EXPECT_FALSE(motion.move(AxisId::TR,0.1,0.5,true,request()).ok());
        plc.change(".Enable",true);
        EXPECT_FALSE(motion.setSzDzCoupling(true,request(),epoch).ok());
        plc.change(".Enable",false);
        auto confirmed=motion.setSzDzCoupling(true,request(),epoch);
        ASSERT_TRUE(confirmed.ok())<<confirmed.error.message;
        EXPECT_EQ(count,plc.writeCount());
        EXPECT_TRUE(motion.snapshot().szDzCouplingOwned);
        EXPECT_FALSE(motion.snapshot().szDzConfirmationRequired);
        EXPECT_FALSE(motion.move(AxisId::DZ,0.1,0.5,true,request()).ok());
        EXPECT_TRUE(motion.move(AxisId::SZ,0.1,0.5,true,request()).ok());
    }
    EXPECT_TRUE(plc.readBoolean("MAIN.GearStart"));
    EXPECT_EQ(plc.gearWrites(),1u);
    EXPECT_FALSE(plc.wrote("MAIN.GearStart_V"));
    EXPECT_FALSE(plc.wrote("MAIN.BrackControl"));
}
TEST(OpcMotion, ExistingGearButtonAndFeedbackDiagnostics) {
    PlcServer plc;
    plc.change("MAIN.GearStart",true);
    QTemporaryDir dir;RuntimeOptions options;
    options.projectRoot=dir.filePath("project").toStdWString();
    options.motionOpcUa=plc.options();
    AcquisitionRuntime runtime(options);
    ASSERT_TRUE(runtime.devices().connectMotionOnly().ok());
    ASSERT_TRUE(eventually([&]{return runtime.motionAdapter().snapshot().szDzConfirmationRequired;}));
    ct::MotionControlPanel panel(&runtime);
    auto *button=panel.findChild<QPushButton *>("MotionSzDzSyncButton");
    ASSERT_TRUE(button);
    panel.refreshFromRuntime();
    EXPECT_FALSE(button->isEnabled());
    EXPECT_FALSE(button->toolTip().isEmpty());
    ASSERT_TRUE(runtime.auth().authenticate("engineer","engineer").ok);
    panel.refreshFromRuntime();
    EXPECT_TRUE(button->isEnabled())<<button->toolTip().toStdString();
    EXPECT_TRUE(button->property("confirmExisting").toBool());
    plc.change("MAIN.amc_Pc_GearAxisControl.AX_GearIn.Error",true);
    ASSERT_TRUE(eventually([&]{return !runtime.motionAdapter().snapshot().szDzConfirmationRequired;}));
    panel.refreshFromRuntime();
    EXPECT_FALSE(button->isEnabled());
    EXPECT_TRUE(button->toolTip().contains("AX_GearIn.Error"));
    EXPECT_EQ(plc.gearWrites(),1u);
}
TEST(OpcMotion,SynchronizationUsesGearStartWithoutVIsolation) {
    PlcServer plc;
    plc.setFieldVFeedback();
    OpcUaMotionController motion(plc.options());
    ASSERT_TRUE(motion.connect().ok());
    ASSERT_TRUE(eventually([&]{return motion.snapshot().szDzCouplingAvailable;}));
    EXPECT_EQ(plc.writeCount(),0u);
    ASSERT_TRUE(motion.setSzDzCoupling(true,request()).ok());EXPECT_TRUE(motion.snapshot().szDzCoupled);
    EXPECT_FALSE(motion.move(AxisId::TX,0.1,0.5,true,request()).ok());
    auto rotation=motion.move(AxisId::TR,0.1,0.5,true,request());
    ASSERT_TRUE(rotation.ok())<<rotation.error.message;
    EXPECT_FALSE(motion.move(AxisId::DZ,0.1,0.5,true,request()).ok());
    const auto before=motion.snapshot();
    auto linked=motion.move(AxisId::SZ,0.1,0.5,true,request());
    ASSERT_TRUE(linked.ok())<<linked.error.message;
    EXPECT_NEAR(motion.snapshot().axis(AxisId::DZ)->position,before.axis(AxisId::DZ)->position+0.1,0.02);
    EXPECT_TRUE(plc.wroteHigh(prefix(10)+"IncPosStart"));
    EXPECT_TRUE(motion.setSzDzCoupling(false,request()).ok());
    EXPECT_FALSE(motion.snapshot().szDzCouplingOwned);
    EXPECT_FALSE(motion.snapshot().szDzCoupled);
    EXPECT_TRUE(plc.wroteHigh("MAIN.GearStart"));
    EXPECT_FALSE(plc.readBoolean("MAIN.GearStart"));
    EXPECT_FALSE(plc.wrote("MAIN.GearStart_V"));
    EXPECT_FALSE(plc.wrote("MAIN.BrackControl"));
}
TEST(OpcMotion,LinkedTrJogStopsOnLostFollowerFeedback) {
    PlcServer plc;
    OpcUaMotionController motion(plc.options());
    ASSERT_TRUE(motion.connect().ok());
    ASSERT_TRUE(eventually([&]{return motion.snapshot().szDzCouplingAvailable;}));
    ASSERT_TRUE(motion.setSzDzCoupling(true,request()).ok());
    ASSERT_TRUE(motion.jogStart(AxisId::TR,1,0.5,request()).ok());
    ASSERT_TRUE(plc.readBoolean(prefix(7)+"Jog_F"));
    const auto writes=plc.gearWrites();
    plc.loseFollower.store(true);
    EXPECT_TRUE(eventually([&]{return !plc.readBoolean(prefix(7)+"Jog_F");},2000));
    EXPECT_EQ(plc.gearWrites(),writes);
    EXPECT_FALSE(motion.snapshot().verifiedSzDzLink());
}
TEST(OpcMotion,GlobalResetDoesNotInventTgNcReset) {
    PlcServer plc;plc.change(".TG_Axis.NcToPlc.ErrorCode",UA_UInt32(17));OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    EXPECT_FALSE(motion.resetFault(request()).ok());EXPECT_FALSE(plc.wrote("MAIN.RestError"));
}
TEST(OpcMotion,InsecureTestEscapeCannotAddressRealNetwork) {
    OpcUaMotionOptions o;o.endpointUrl="opc.tcp://192.0.2.1:4840";o.allowInsecureLoopbackForTests=true;
    OpcUaMotionController motion(o);EXPECT_FALSE(motion.connect().ok());
}
TEST(OpcMotion,StatusStripShowsUnknownInsteadOfCachedGreen) {
    ct::PlcStatusStrip strip;PlcMotionSafetySnapshot s;s.configured=true;
    s.doorClosed.value=true;s.doorClosed.quality=DataQuality::Fresh;s.doorClosed.updatedAt=SteadyClock::now();strip.setSnapshot(s);
    auto *label=strip.findChild<QLabel *>(QStringLiteral("PlcDoorStatus"));ASSERT_NE(label,nullptr);EXPECT_EQ(label->property("plcState").toString(),QStringLiteral("normal"));
    s.doorClosed.updatedAt=SteadyClock::now()-std::chrono::milliseconds(2000);
    strip.setSnapshot(s);
    EXPECT_EQ(label->property("plcState").toString(),QStringLiteral("normal"));
    s.doorClosed.updatedAt=SteadyClock::now()-std::chrono::milliseconds(2600);
    strip.setSnapshot(s);
    EXPECT_EQ(label->property("plcState").toString(),QStringLiteral("unknown"));
}
TEST(OpcMotion,ReleasedJogIntentCannotStartLateOrAfterParameterWrite) {
    PlcServer plc;OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    auto req=request();req.isCanceled=[]{return true;};
    EXPECT_FALSE(motion.jogStart(AxisId::TX,1,0.5,req).ok());EXPECT_EQ(plc.writeCount(),0u);
    req.isCanceled=[&]{return plc.wrote("MAIN.AxisControl[1].JogSpeed");};
    EXPECT_FALSE(motion.jogStart(AxisId::TX,1,0.5,req).ok());
    EXPECT_TRUE(plc.wrote("MAIN.AxisControl[1].JogSpeed"));EXPECT_FALSE(plc.wroteHigh("MAIN.AxisControl[1].Jog_F"));
}
TEST(OpcMotion,NativeJogDoesNotRequireApplicationHeartbeat) {
    PlcServer plc;OpcUaMotionController motion(plc.options());ASSERT_TRUE(motion.connect().ok());
    const auto initial=motion.snapshot().axis(AxisId::TX)->position;
    ASSERT_TRUE(motion.jogStart(AxisId::TX,1,0.5,request()).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(650));
    EXPECT_TRUE(motion.snapshot().axis(AxisId::TX)->moving);EXPECT_GT(motion.snapshot().axis(AxisId::TX)->position-initial,0.2);
    EXPECT_TRUE(plc.readBoolean("MAIN.AxisControl[1].Jog_F"));ASSERT_TRUE(motion.jogStop(AxisId::TX).ok());
}
TEST(OpcMotion,TenAxisPanelRendersIndependentStatusesAndSafetyStrip) {
    PlcServer plc;plc.setPosition(AxisId::TR,13616.39);QTemporaryDir dir;RuntimeOptions options;
    options.projectRoot=dir.filePath("project").toStdWString();options.motionOpcUa=plc.options();
    options.motionOpcUa->commissioningSpeedLimit=25;options.motionOpcUa->trSpeedLimitDegPerSecond=25;options.motionOpcUa->trFullRotationEnabled=true;
    AcquisitionRuntime runtime(options);ASSERT_TRUE(runtime.devices().connectMotionOnly().ok());
    EXPECT_FALSE(runtime.devices().moveTrModulo(296.49,0.5).ok());EXPECT_EQ(plc.writeCount(),0u);
    ASSERT_TRUE(runtime.auth().authenticate("engineer","engineer").ok);
    ct::MotionControlPanel panel(&runtime);panel.resize(520,820);panel.show();panel.activateWindow();QApplication::processEvents();panel.refreshFromRuntime();
    auto *table=panel.findChild<QTableWidget *>(QStringLiteral("MotionAxesTable"));ASSERT_NE(table,nullptr);EXPECT_EQ(table->rowCount(),10);EXPECT_EQ(table->columnCount(),4);
    EXPECT_EQ(table->item(0,1)->text(),QStringLiteral("296.39°"));
    EXPECT_EQ(table->item(0,3)->text(),QStringLiteral("正常"));
    EXPECT_TRUE(table->item(0,3)->toolTip().contains(QStringLiteral("未提供")));
    EXPECT_EQ(panel.findChild<QComboBox *>(QStringLiteral("MotionAxisCombo")),nullptr);
    auto *target=panel.findChild<QLineEdit *>(QStringLiteral("MotionTargetInput"));ASSERT_NE(target,nullptr);EXPECT_NEAR(target->text().toDouble(),296.39,0.001);
    auto *speed=panel.findChild<QDoubleSpinBox *>(QStringLiteral("MotionSpeedSpin"));ASSERT_NE(speed,nullptr);EXPECT_DOUBLE_EQ(speed->maximum(),25);EXPECT_DOUBLE_EQ(speed->minimum(),0.01);
    speed->setValue(12);table->selectRow(1);panel.refreshFromRuntime();speed->setValue(25);
    table->selectRow(0);panel.refreshFromRuntime();EXPECT_DOUBLE_EQ(speed->value(),12);
    table->selectRow(1);panel.refreshFromRuntime();EXPECT_DOUBLE_EQ(speed->value(),25);
    auto *relative=panel.findChild<QToolButton *>(QStringLiteral("MotionModeRelative"));ASSERT_NE(relative,nullptr);relative->click();
    target->setText(QStringLiteral("125.5"));EXPECT_DOUBLE_EQ(target->text().toDouble(),125.5);panel.refreshFromRuntime();
    table->selectRow(0);panel.refreshFromRuntime();
    auto *door=panel.findChild<QLabel *>(QStringLiteral("PlcDoorStatus"));ASSERT_NE(door,nullptr);EXPECT_EQ(door->property("plcState").toString(),QStringLiteral("normal"));
    ASSERT_TRUE(runtime.devices().moveTrModulo(296.49,0.5).ok());
    plc.change(".X1_Axis.Status.Homed",false);plc.change(".X1_Axis.Status.Error",true);plc.change("MAIN.DoorClosingSignal",false);
    ASSERT_TRUE(eventually([&]{return !runtime.motionAdapter().snapshot().plcSafety.doorClosed.normal();}));panel.refreshFromRuntime();
    EXPECT_EQ(door->property("plcState").toString(),QStringLiteral("abnormal"));EXPECT_TRUE(table->item(1,2)->text().contains(QStringLiteral("故障")));
    EXPECT_TRUE(table->item(1,2)->toolTip().contains(QStringLiteral("未回零")));
    const QString out=qEnvironmentVariable("CTSTUDIO_VISUAL_OUT",QDir::tempPath()+QStringLiteral("/ctstudio-opc-rework-ui"));QDir().mkpath(out);
    const int oldMode=ct::ui::ThemeManager::instance().mode();
    for(int mode:{1,2,3,4}) {
        ct::ui::ThemeManager::instance().setMode(mode);QApplication::processEvents();panel.refreshFromRuntime();
        ASSERT_TRUE(panel.grab().save(out+QStringLiteral("/motion-%1.png").arg(mode)));
    }
    panel.resize(320,300);QApplication::processEvents();panel.refreshFromRuntime();
    auto *stop=panel.findChild<QPushButton *>(QStringLiteral("MotionStopAll"));ASSERT_NE(stop,nullptr);
    EXPECT_TRUE(stop->isVisible());EXPECT_TRUE(panel.rect().contains(stop->mapTo(&panel,QPoint(0,0))));
    EXPECT_LE(stop->mapTo(&panel,QPoint(0,stop->height())).y(),panel.height());
    ASSERT_TRUE(panel.grab().save(out+QStringLiteral("/motion-narrow.png")));
    ct::ui::ThemeManager::instance().setMode(oldMode);
}
TEST(OpcMotion,DelayedReadDoesNotDisconnectSessionAndStaleFeedbackIsUnknown) {
    PlcServer plc;OpcUaMotionController motion(plc.options(false));ASSERT_TRUE(motion.connect().ok());
    const auto epoch=motion.snapshot().connectionEpoch;
    plc.pauseMs=3150;
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    EXPECT_EQ(motion.snapshot().quality,DataQuality::Fresh);
    ASSERT_TRUE(eventually([&]{return motion.snapshot().quality!=DataQuality::Fresh;},2400));
    EXPECT_EQ(motion.snapshot().connection,ConnectionState::Connected);EXPECT_FALSE(motion.snapshot().plcSafety.motionAllowed());
    ASSERT_TRUE(eventually([&]{return motion.snapshot().quality==DataQuality::Fresh;},2400));
    EXPECT_EQ(motion.snapshot().connectionEpoch,epoch);EXPECT_EQ(plc.writeCount(),0u);
}
TEST(OpcMotion,ReconnectOnlyReadsAndNeverReplaysJogOrOfflineStop) {
    PlcServer plc;auto options=plc.options();options.commissioningSpeedLimit=25;options.trSpeedLimitDegPerSecond=25;
    OpcUaMotionController motion(options);ASSERT_TRUE(motion.connect().ok());
    ASSERT_TRUE(motion.jogStart(AxisId::TX,1,25,request()).ok());
    ASSERT_TRUE(eventually([&]{return motion.snapshot().axis(AxisId::TX)->moving;}));
    const auto epoch=motion.snapshot().connectionEpoch;plc.shutdown();
    ASSERT_TRUE(eventually([&]{return motion.snapshot().connection!=ConnectionState::Connected;},3000));
    const auto writes=plc.writeCount();EXPECT_FALSE(motion.jogStop(AxisId::TX).ok());plc.restart();
    ASSERT_TRUE(eventually([&]{return motion.snapshot().connection==ConnectionState::Connected && motion.snapshot().connectionEpoch>epoch;},7000));
    EXPECT_EQ(plc.writeCount(),writes);EXPECT_TRUE(plc.readBoolean("MAIN.AxisControl[1].Jog_F"));
    EXPECT_TRUE(motion.snapshot().commandStateUnknown);EXPECT_TRUE(motion.jogStop(AxisId::TX).ok());
    EXPECT_FALSE(plc.readBoolean("MAIN.AxisControl[1].Jog_F"));
}
TEST(OpcMotion,ManualDisconnectDisablesAutomaticReconnect) {
    PlcServer plc;OpcUaMotionController motion(plc.options(false));ASSERT_TRUE(motion.connect().ok());
    ASSERT_TRUE(motion.disconnect().ok());std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    EXPECT_EQ(motion.snapshot().connection,ConnectionState::Disconnected);EXPECT_FALSE(motion.snapshot().reconnectPending);EXPECT_EQ(plc.writeCount(),0u);
}
TEST(OpcMotion,ReadTimeoutRetriesTheSameSessionWithoutAutomaticWrites) {
    PlcServer plc;OpcUaMotionController motion(plc.options(false));ASSERT_TRUE(motion.connect().ok());
    const auto epoch=motion.snapshot().connectionEpoch;plc.pauseMs=2300;
    ASSERT_TRUE(eventually([&]{return motion.snapshot().readTimeoutCount>0;},3400));
    EXPECT_EQ(motion.snapshot().connection,ConnectionState::Connected);
    ASSERT_TRUE(eventually([&]{return motion.snapshot().quality==DataQuality::Fresh;},2800));
    EXPECT_EQ(motion.snapshot().connectionEpoch,epoch);EXPECT_EQ(plc.writeCount(),0u);
}
TEST(OpcMotion,TrAndLinearSpeedLimitsHaveIndependentUnitsAndMinimum) {
    PlcServer plc;auto options=plc.options();options.commissioningSpeedLimit=25;options.trSpeedLimitDegPerSecond=40;options.trFullRotationEnabled=true;
    OpcUaMotionController motion(options);ASSERT_TRUE(motion.connect().ok());EXPECT_DOUBLE_EQ(motion.axisConfig(AxisId::TR).maxVelocity,40);
    EXPECT_DOUBLE_EQ(motion.axisConfig(AxisId::TG).maxVelocity,15.0);ASSERT_TRUE(motion.move(AxisId::TR,0.02,40,true,request()).ok());
    EXPECT_FALSE(motion.move(AxisId::TR,0.02,40.01,true,request()).ok());
    EXPECT_FALSE(motion.jogStart(AxisId::TR,1,0.009,request()).ok());ASSERT_TRUE(motion.jogStart(AxisId::TR,1,0.01,request()).ok());
    EXPECT_TRUE(motion.jogStop(AxisId::TR).ok());
}
TEST(OpcMotion,DisconnectedPanelReleasesPressedButtonsWithoutControlWrites) {
    PlcServer plc;QTemporaryDir dir;RuntimeOptions options;options.projectRoot=dir.filePath("project").toStdWString();options.motionOpcUa=plc.options();
    AcquisitionRuntime runtime(options);ASSERT_TRUE(runtime.devices().connectMotionOnly().ok());ASSERT_TRUE(runtime.auth().authenticate("engineer","engineer").ok);
    ct::MotionControlPanel panel(&runtime);panel.resize(520,820);panel.show();panel.activateWindow();QApplication::processEvents();
    auto *table=panel.findChild<QTableWidget *>(QStringLiteral("MotionAxesTable"));ASSERT_NE(table,nullptr);table->selectRow(1);
    auto *mode=panel.findChild<QToolButton *>(QStringLiteral("MotionModeJog"));ASSERT_NE(mode,nullptr);mode->click();panel.refreshFromRuntime();QApplication::processEvents();
    auto *button=panel.findChild<QPushButton *>(QStringLiteral("MotionJogPositive"));ASSERT_NE(button,nullptr);ASSERT_TRUE(button->isEnabled());
    QTest::mousePress(button,Qt::LeftButton);ASSERT_TRUE(eventually([&]{return plc.wroteHigh("MAIN.AxisControl[1].Jog_F");}));
    QApplication::processEvents();plc.shutdown();ASSERT_TRUE(eventually([&]{return runtime.motionAdapter().snapshot().connection!=ConnectionState::Connected;},3000));
    const auto writes=plc.writeCount();panel.refreshFromRuntime();EXPECT_FALSE(button->isDown());
    QTest::mouseRelease(button,Qt::LeftButton);QApplication::processEvents();panel.refreshFromRuntime();
    auto *stopButton=panel.findChild<QPushButton *>(QStringLiteral("MotionStopAll"));ASSERT_NE(stopButton,nullptr);
    ASSERT_TRUE(stopButton->isEnabled());
    plc.restart();
    ASSERT_TRUE(eventually([&]{return runtime.motionAdapter().snapshot().connection==ConnectionState::Connected;},7000));
    QApplication::processEvents();panel.refreshFromRuntime();EXPECT_FALSE(button->isDown());EXPECT_EQ(plc.writeCount(),writes);
    ASSERT_TRUE(runtime.devices().stopAllMotion().ok());
}
TEST(OpcMotion,DeploymentConfigRejectsPlaintextCredentialsAndSecurityBypassesAtomically) {
    QTemporaryDir dir;const auto path=dir.filePath("hardware.json");
    QJsonObject motion{{"backend","opcua"},{"endpointUrl","opc.tcp://127.0.0.1:4840"},{"clientCertificate","client.der"},{"clientPrivateKey","key.der"},{"trustedServerCertificate","server.der"}};
    auto load=[&]{QFile file(path);ASSERT_TRUE(file.open(QIODevice::WriteOnly));file.write(QJsonDocument(QJsonObject{{"formatVersion",1},{"motion",motion}}).toJson());file.close();};
    RuntimeOptions options;load();ASSERT_TRUE(loadHardwareConfigFile(path.toStdWString(),options).ok());ASSERT_TRUE(options.motionOpcUa);
    motion["commissioningSpeedLimit"]=25;motion["trSpeedLimitDegPerSecond"]=25;motion["trFullRotationEnabled"]=true;load();
    ASSERT_TRUE(loadHardwareConfigFile(path.toStdWString(),options).ok());EXPECT_DOUBLE_EQ(options.motionOpcUa->commissioningSpeedLimit,25);EXPECT_TRUE(options.motionOpcUa->trFullRotationEnabled);
    EXPECT_DOUBLE_EQ(options.motionOpcUa->trSpeedLimitDegPerSecond,25);
    for(double value:{0.0,40.01}) {motion["trSpeedLimitDegPerSecond"]=value;load();EXPECT_FALSE(loadHardwareConfigFile(path.toStdWString(),options).ok());EXPECT_DOUBLE_EQ(options.motionOpcUa->trSpeedLimitDegPerSecond,25);}
    motion["trSpeedLimitDegPerSecond"]=25;
    motion["commissioningSpeedLimit"]=25.01;load();EXPECT_FALSE(loadHardwareConfigFile(path.toStdWString(),options).ok());EXPECT_DOUBLE_EQ(options.motionOpcUa->commissioningSpeedLimit,25);
    motion["commissioningSpeedLimit"]=25;motion["trFullRotationEnabled"]="true";load();EXPECT_FALSE(loadHardwareConfigFile(path.toStdWString(),options).ok());EXPECT_TRUE(options.motionOpcUa->trFullRotationEnabled);
    motion["trFullRotationEnabled"]=true;
    motion["password"]="forbidden";load();EXPECT_FALSE(loadHardwareConfigFile(path.toStdWString(),options).ok());EXPECT_TRUE(options.motionOpcUa);
}
TEST(OpcMotion,PlcSafetyBridgesIntoISafetyMonitorAndTripsXRayGate) {
    PlcServer plc;QTemporaryDir dir;RuntimeOptions options;
    options.projectRoot=dir.filePath("project").toStdWString();
    options.hardwareConfigPath=dir.filePath("hardware.json").toStdWString();
    options.motionOpcUa=plc.options();
    AcquisitionRuntime runtime(options);

    // Before PLC connects, ISafetyMonitor reports real/disconnected and blocks safety gate
    const auto preSnap=runtime.safetyAdapter().snapshot();
    EXPECT_FALSE(preSnap.identity.simulated);
    EXPECT_EQ(preSnap.connection,ConnectionState::Disconnected);
    EXPECT_FALSE(preSnap.allClear());
    EXPECT_FALSE(runtime.devices().evaluateRuntimeSafetyGate().ok());

    // Connecting motion PLC makes ISafetyMonitor real, confirmed, fresh, and allClear
    ASSERT_TRUE(runtime.devices().connectMotionOnly().ok());
    const auto okSnap=runtime.safetyAdapter().snapshot();
    EXPECT_FALSE(okSnap.identity.simulated);
    EXPECT_TRUE(okSnap.identity.hardwareConfirmed);
    EXPECT_EQ(okSnap.connection,ConnectionState::Connected);
    EXPECT_EQ(okSnap.quality,DataQuality::Fresh);
    EXPECT_TRUE(okSnap.allClear());
    EXPECT_TRUE(runtime.devices().evaluateRuntimeSafetyGate().ok());
    EXPECT_EQ(runtime.devices().systemState(),SystemState::Idle);

    // Idle loading inhibits new commands without requiring a reset after the door closes.
    ASSERT_TRUE(runtime.auth().authenticate("engineer","engineer").ok);
    plc.change("MAIN.DoorClosingSignal",false);
    ASSERT_TRUE(eventually([&]{return !runtime.safetyAdapter().snapshot().allClear();},1500));
    EXPECT_FALSE(runtime.devices().checkRuntimeSafetyGate().ok());
    EXPECT_EQ(runtime.devices().systemState(),SystemState::Idle);
    EXPECT_FALSE(runtime.devices().setManualSzDzCoupling(true).ok());
    EXPECT_FALSE(plc.wroteHigh("MAIN.GearStart"));
    plc.change("MAIN.DoorClosingSignal",true);
    ASSERT_TRUE(eventually([&]{return runtime.safetyAdapter().snapshot().allClear();},1500));
    EXPECT_EQ(runtime.devices().systemState(),SystemState::Idle);
    EXPECT_TRUE(runtime.devices().checkRuntimeSafetyGate().ok());

    // Emergency stop must still latch when the door is already open.
    plc.change("MAIN.DoorClosingSignal",false);
    ASSERT_TRUE(eventually([&]{return !runtime.safetyAdapter().snapshot().allClear();},1500));
    plc.change(".Emer_Stop_Ok",false);
    ASSERT_TRUE(eventually([&]{return runtime.devices().systemState()==SystemState::FaultLocked;},1500));
    plc.change(".Emer_Stop_Ok",true);
    plc.change("MAIN.DoorClosingSignal",true);
    ASSERT_TRUE(eventually([&]{return runtime.safetyAdapter().snapshot().allClear();},1500));
    EXPECT_EQ(runtime.devices().systemState(),SystemState::FaultLocked);
    ASSERT_TRUE(runtime.devices().resetDeviceFaultsAndRecover().ok());

    // Losing the cabinet interlock with the door closed is not a loading operation.
    plc.change(".Q_42KA02_1",false);
    ASSERT_TRUE(eventually([&]{return runtime.devices().systemState()==SystemState::FaultLocked;},1500));
    plc.change(".Q_42KA02_1",true);
    ASSERT_TRUE(eventually([&]{return runtime.safetyAdapter().snapshot().allClear();},1500));
    ASSERT_TRUE(runtime.devices().resetDeviceFaultsAndRecover().ok());

    // Saving D4343 and S300 hardware config preserves existing "motion" block intact
    const QString cfgPath=dir.filePath("unified_hardware.json");
    {
        QFile f(cfgPath);ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        QJsonObject motion{{"backend","opcua"},{"endpointUrl","opc.tcp://127.0.0.1:4840"},
            {"clientCertificate","client.der"},{"clientPrivateKey","key.der"},{"trustedServerCertificate","server.der"}};
        f.write(QJsonDocument(QJsonObject{{"formatVersion",1},{"useRealHardware",false},{"motion",motion}}).toJson());
    }
    D4343AdapterOptions dOpt;dOpt.expectedSerial="D4343-KEEP-MOTION";
    S300XComOptions sOpt;sOpt.expectedSerial="S300-KEEP-MOTION";
    ASSERT_TRUE(saveD4343HardwareConfigFile(cfgPath.toStdWString(),dOpt).ok());
    ASSERT_TRUE(saveS300HardwareConfigFile(cfgPath.toStdWString(),sOpt).ok());
    RuntimeOptions loaded;
    ASSERT_TRUE(loadHardwareConfigFile(cfgPath.toStdWString(),loaded).ok());
    ASSERT_TRUE(loaded.motionOpcUa.has_value());
    EXPECT_EQ(loaded.motionOpcUa->endpointUrl,"opc.tcp://127.0.0.1:4840");
    EXPECT_EQ(loaded.d4343Options.expectedSerial,"D4343-KEEP-MOTION");
    EXPECT_EQ(loaded.s300Options.expectedSerial,"S300-KEEP-MOTION");
}
TEST(OpcMotion,SingleInstanceLockSkipsStartupAutoConnectWhenAnotherInstanceHoldsLock) {
    PlcServer plc;QTemporaryDir dir;RuntimeOptions options;
    options.projectRoot=dir.filePath("project").toStdWString();
    options.motionOpcUa=plc.options();
    AcquisitionRuntime runtime(options);
    ASSERT_TRUE(runtime.motionStartupAutoConnect());

    workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
    ct::DeviceModule devices(shell,&runtime);
    ASSERT_TRUE(shell.registerModule(devices));

    const QString lockPath=dir.filePath("ctstudio-hw-instance.lock");
    QLockFile externalLock(lockPath);
    externalLock.setStaleLockTime(0);
    ASSERT_TRUE(externalLock.tryLock(0));

    // Secondary instance must NOT auto-connect hardware while another instance holds the lock
    EXPECT_FALSE(devices.triggerStartupAutoConnectAll(lockPath));
    QTest::qWait(150);
    QApplication::processEvents();
    EXPECT_EQ(runtime.motionAdapter().snapshot().connection,ConnectionState::Disconnected);
    EXPECT_EQ(plc.writeCount(),0u);

    // Once the primary lock is released, auto-connect succeeds read-only with 0 PLC writes
    externalLock.unlock();
    EXPECT_TRUE(devices.triggerStartupAutoConnectAll(lockPath));
    ASSERT_TRUE(eventually([&]{return runtime.motionAdapter().snapshot().connection==ConnectionState::Connected;},5000));
    QApplication::processEvents();
    EXPECT_EQ(plc.writeCount(),0u);
    devices.prepareForShutdown();
}
TEST(OpcMotion,FilterWheel14SlotsCtInitAndLiveAcquisitionManualMotion) {
    PlcServer plc;
    plc.setPosition(AxisId::TG, 0.0);
    plc.setPosition(AxisId::DZ, -820.0);
    plc.setPosition(AxisId::SZ, -800.0);
    plc.setPosition(AxisId::TX, -250.0);
    plc.setPosition(AxisId::DX, -360.0);
    QTemporaryDir dir;RuntimeOptions options;
    options.projectRoot=dir.filePath("project").toStdWString();
    options.motionOpcUa=plc.options();
    options.motionOpcUa->commissioningSpeedLimit=25.0;
    options.motionOpcUa->tgSpeedLimitDegPerSecond=20.0;
    AcquisitionRuntime runtime(options);
    ASSERT_TRUE(runtime.devices().connectMotionOnly().ok());
    ASSERT_TRUE(runtime.auth().authenticate("engineer","engineer").ok);

    // 1. 15-slot [FilterTypes] driven by PLC TG axis (300° down by 15°; W=90°, Air=60°)
    plc.setPosition(AxisId::TG, 60.0); // Start on Air (60°) to verify startup combo auto-sync
    ASSERT_TRUE(eventually([&]{return std::abs(runtime.motionAdapter().snapshot().axis(AxisId::TG)->position - 60.0) < 0.2;}));
    const auto fltSnap0=runtime.devices().filterChanger()->snapshot();
    ASSERT_EQ(fltSnap0.slotsInfo.size(),15u);
    EXPECT_DOUBLE_EQ(fltSnap0.slotsInfo[0].positionDeg,300.0);
    EXPECT_EQ(fltSnap0.slotsInfo[0].label,"2.0mmSn");
    EXPECT_DOUBLE_EQ(fltSnap0.slotsInfo[1].positionDeg,285.0);
    EXPECT_DOUBLE_EQ(fltSnap0.slotsInfo[12].positionDeg,120.0);
    EXPECT_EQ(fltSnap0.slotsInfo[12].label,"0.5mmFe");
    EXPECT_DOUBLE_EQ(fltSnap0.slotsInfo[13].positionDeg,90.0);
    EXPECT_EQ(fltSnap0.slotsInfo[13].label,"W");
    EXPECT_DOUBLE_EQ(fltSnap0.slotsInfo[14].positionDeg,60.0);
    EXPECT_EQ(fltSnap0.slotsInfo[14].label,"Air");
    EXPECT_EQ(fltSnap0.actualSlot,15);

    // Verify SourceControlPanel combo automatically displays Air (slot 15) on startup from TG position
    {
        ct::SourceControlPanel srcPanel(&runtime);
        srcPanel.refreshFromRuntime();
        auto *fltCombo = srcPanel.findChild<QComboBox *>(QStringLiteral("SourceFilterCombo"));
        ASSERT_NE(fltCombo, nullptr);
        EXPECT_EQ(fltCombo->count(), 15);
        EXPECT_EQ(fltCombo->currentData().toInt(), 15);
        // Move to W (slot 14 @ 90°) and verify combo syncs to slot 14
        ASSERT_TRUE(runtime.devices().selectS300FilterSlot(14).ok());
        EXPECT_NEAR(runtime.motionAdapter().snapshot().axis(AxisId::TG)->position,90.0,0.1);
        EXPECT_EQ(runtime.devices().filterChanger()->snapshot().actualSlot,14);
        srcPanel.refreshFromRuntime();
        EXPECT_EQ(fltCombo->currentData().toInt(), 14);
    }
    ASSERT_TRUE(runtime.devices().selectS300FilterSlot(7).ok()); // 2.0mmCu @ 210.0°
    EXPECT_NEAR(runtime.motionAdapter().snapshot().axis(AxisId::TG)->position,210.0,0.1);
    EXPECT_EQ(runtime.devices().filterChanger()->snapshot().actualSlot,7);

    // 2. Simultaneous 4-axis CT Init [FX300PositionInit] @ 10 mm/s
    plc.setFieldVFeedback();
    ASSERT_TRUE(eventually([&]{return runtime.motionAdapter().snapshot().szDzCouplingAvailable;}));
    ASSERT_TRUE(runtime.devices().setManualSzDzCoupling(true).ok());
    EXPECT_FALSE(runtime.devices().moveAxisRelative(AxisId::TX,0.1,0.5).ok());
    ASSERT_TRUE(runtime.devices().initializeCtPosition().ok());
    EXPECT_FALSE(plc.readBoolean("MAIN.GearStart"));
    EXPECT_FALSE(runtime.motionAdapter().snapshot().szDzCoupled);
    const auto postInit=runtime.motionAdapter().snapshot();
    EXPECT_NEAR(postInit.axis(AxisId::DZ)->position,-863.31,0.1);
    EXPECT_NEAR(postInit.axis(AxisId::SZ)->position,-862.01,0.1);
    EXPECT_NEAR(postInit.axis(AxisId::TX)->position,-201.53,0.1);
    EXPECT_NEAR(postInit.axis(AxisId::DX)->position,-341.04,0.1);

    // 3. Manual motion allowed during non-motion acquisition (allowMotion=false), blocked when allowMotion=true
    DeviceLease liveLease{};
    ASSERT_TRUE(runtime.devices().acquireLease("detector_direct",SystemState::Acquiring,false,true,false,&liveLease).ok());
    EXPECT_TRUE(runtime.devices().canManualMotionOperate());
    ASSERT_TRUE(runtime.devices().moveAxisRelative(AxisId::TX,1.0,5.0).ok());
    runtime.devices().releaseLease(liveLease.leaseId,SystemState::Idle);

    DeviceLease ctLease{};
    ASSERT_TRUE(runtime.devices().acquireLease("ct_scan",SystemState::Acquiring,true,true,true,&ctLease).ok());
    EXPECT_FALSE(runtime.devices().canManualMotionOperate());
    EXPECT_FALSE(runtime.devices().moveAxisRelative(AxisId::TX,1.0,5.0).ok());
    runtime.devices().releaseLease(ctLease.leaseId,SystemState::Idle);

    // 4. Redesigned MotionControlPanel: single-word state/limit, exposed CT Init / SZ-DZ Sync / Fault Reset, no connect btn
    ct::MotionControlPanel panel(&runtime);panel.resize(420,760);panel.show();QApplication::processEvents();panel.refreshFromRuntime();
    EXPECT_EQ(panel.findChild<QPushButton *>(QStringLiteral("MotionConnectButton")),nullptr);
    EXPECT_NE(panel.findChild<QPushButton *>(QStringLiteral("MotionCtInitButton")),nullptr);
    EXPECT_NE(panel.findChild<QPushButton *>(QStringLiteral("MotionSzDzSyncButton")),nullptr);
    EXPECT_NE(panel.findChild<QPushButton *>(QStringLiteral("MotionResetFaultButton")),nullptr);
    auto *table=panel.findChild<QTableWidget *>(QStringLiteral("MotionAxesTable"));ASSERT_NE(table,nullptr);
    EXPECT_EQ(table->item(1,2)->text(),QStringLiteral("就绪"));
    EXPECT_EQ(table->item(1,3)->text(),QStringLiteral("正常"));
}
TEST(OpcMotion,IdleRealPlcDoorOpenDoesNotFaultLockButEStopAndActiveTaskDo) {
    PlcServer plc;QTemporaryDir dir;RuntimeOptions options;
    options.projectRoot=dir.filePath("project").toStdWString();
    options.hardwareConfigPath=dir.filePath("hardware.json").toStdWString();
    options.simulatedSourceSettleMs=10;
    options.motionOpcUa=plc.options();
    AcquisitionRuntime runtime(options);
    ASSERT_TRUE(runtime.devices().connectMotionOnly().ok());
    ASSERT_TRUE(runtime.auth().authenticate("engineer","engineer").ok);
    ASSERT_TRUE(eventually([&]{
        const auto s=runtime.devices().safetyMonitor()->snapshot();
        return !s.identity.simulated && s.doorClosedAndLocked && s.emergencyStopReleased;
    },2000));
    EXPECT_EQ(runtime.devices().systemState(),SystemState::Idle);

    // 1. Opening shielding door while Idle (beam OFF, axes stopped, E-Stop released) blocks new starts WITHOUT latching FaultLocked.
    plc.change("MAIN.DoorClosingSignal",false);
    ASSERT_TRUE(eventually([&]{return !runtime.devices().safetyMonitor()->snapshot().doorClosedAndLocked;},2000));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    EXPECT_EQ(runtime.devices().systemState(),SystemState::Idle);
    EXPECT_FALSE(runtime.devices().evaluateRuntimeSafetyGate().ok());

    // Closing the door restores ready state automatically without requiring Fault Reset.
    plc.change("MAIN.DoorClosingSignal",true);
    ASSERT_TRUE(eventually([&]{return runtime.devices().safetyMonitor()->snapshot().doorClosedAndLocked;},2000));
    EXPECT_EQ(runtime.devices().systemState(),SystemState::Idle);
    EXPECT_TRUE(runtime.devices().evaluateRuntimeSafetyGate().ok());

    // 2. Pressing E-Stop ALWAYS latches FaultLocked immediately even when Idle.
    plc.change(".Emer_Stop_Ok",false);
    ASSERT_TRUE(eventually([&]{return runtime.devices().systemState()==SystemState::FaultLocked;},2000));
    plc.change(".Emer_Stop_Ok",true);
    ASSERT_TRUE(eventually([&]{return runtime.devices().safetyMonitor()->snapshot().emergencyStopReleased;},2000));
    ASSERT_TRUE(runtime.devices().resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(runtime.devices().systemState(),SystemState::Idle);

    // 3. Opening shielding door while X-ray is active MUST immediately latch FaultLocked and shut beam off.
    ASSERT_TRUE(runtime.devices().runSourceMaintenance(SourceId::S300,SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(runtime.devices().manualSourceXRayOn(SourceId::S300).ok());
    plc.change("MAIN.DoorClosingSignal",false);
    // FaultLocked is latched before the asynchronous stop jobs are dispatched.
    // Keep the door open and require both observations within the same deadline.
    ASSERT_TRUE(eventually([&] {
        return runtime.devices().systemState() == SystemState::FaultLocked &&
               runtime.s300().snapshot().confirmedXRayOff();
    }, 2000));
    plc.change("MAIN.DoorClosingSignal",true);
    ASSERT_TRUE(eventually([&]{return runtime.devices().safetyMonitor()->snapshot().doorClosedAndLocked;},2000));
    ASSERT_TRUE(runtime.devices().resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(runtime.devices().systemState(),SystemState::Idle);
}

TEST(OpcMotion,AuditRegressionJogInterlockDropAndCancelledMoveStop) {
    PlcServer plc;QTemporaryDir dir;RuntimeOptions options;
    options.projectRoot=dir.filePath("project").toStdWString();
    options.hardwareConfigPath=dir.filePath("hardware.json").toStdWString();
    options.motionOpcUa=plc.options();
    AcquisitionRuntime runtime(options);
    ASSERT_TRUE(runtime.devices().connectMotionOnly().ok());
    ASSERT_TRUE(runtime.auth().authenticate("engineer","engineer").ok);
    ASSERT_TRUE(eventually([&]{
        const auto s=runtime.motionAdapter().snapshot();
        return s.connection==ConnectionState::Connected&&s.plcSafety.motionAllowed();
    },2000));

    // A3-1: Dropping safety interlock during active connected native jog triggers watchdog stop
    ASSERT_TRUE(runtime.devices().jogAxisStart(AxisId::TX,+1,0.5).ok());
    ASSERT_TRUE(eventually([&]{return plc.readBoolean(prefix(1)+"Jog_F");},1000));
    plc.change(".Q_42KA02_1",false);
    ASSERT_TRUE(eventually([&]{return !plc.readBoolean(prefix(1)+"Jog_F")&&!runtime.motionAdapter().snapshot().axis(AxisId::TX)->moving;},2000));
    plc.change(".Q_42KA02_1",true);
    ASSERT_TRUE(eventually([&]{return runtime.motionAdapter().snapshot().plcSafety.motionAllowed();},2000));
    ASSERT_TRUE(runtime.devices().resetDeviceFaultsAndRecover().ok());

    // A3-2: Cancelled absolute move always issues stop() and leaves start bits cleared
    std::atomic<bool> cancelFlag{false};
    DeviceLease lease{};
    ASSERT_TRUE(runtime.devices().acquireLease("opc-cancel-test",SystemState::Idle,true,false,false,&lease).ok());
    CommandRequest req{1,"MOTION","cancel-move",lease};
    req.isCanceled=[&]{return cancelFlag.load(std::memory_order_acquire);};
    auto moveFut=std::async(std::launch::async,[&]{
        return runtime.motionAdapter().moveAbsolute(AxisId::TX,-50.0,0.5,req);
    });
    ASSERT_TRUE(eventually([&]{return runtime.motionAdapter().snapshot().axis(AxisId::TX)->moving;},1500));
    cancelFlag.store(true,std::memory_order_release);
    EXPECT_EQ(moveFut.wait_for(std::chrono::seconds(2)),std::future_status::ready);
    const auto moveRes=moveFut.get();
    EXPECT_EQ(moveRes.error.category,ErrorCategory::Canceled);
    EXPECT_FALSE(plc.readBoolean(prefix(1)+"AbsPosStart"));
    EXPECT_FALSE(plc.readBoolean(prefix(1)+"Axis_stop"));
    EXPECT_TRUE(eventually([&]{return !runtime.motionAdapter().snapshot().axis(AxisId::TX)->moving;},1500));
    runtime.devices().releaseLease(lease.leaseId,SystemState::Idle);
}

TEST(OpcMotion,DisconnectDiagnosticsCapturePreCloseStateAndMarkUnavailableWithoutClient) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto activeLogPath=dir.filePath("disconnect-active.log");
    {
        PlcServer plc;
        auto options=plc.options();
        options.diagnosticLogPath=activeLogPath.toStdWString();
        OpcUaMotionController motion(options);
        ASSERT_TRUE(motion.connect().ok());
        const auto epoch=motion.snapshot().connectionEpoch;
        plc.shutdown();
        MotionSnapshot lost;
        ASSERT_TRUE(eventually([&]{
            lost=motion.snapshot();
            return lost.connection==ConnectionState::Disconnected && lost.reconnectPending;
        },3000));
        EXPECT_FALSE(lost.plcSafety.motionAllowed());
        EXPECT_EQ(lost.quality,DataQuality::Unknown);
        EXPECT_FALSE(lost.axis(AxisId::TX)->stopConfirmed);
        EXPECT_TRUE(lost.reconnectPending);
        plc.restart();
        ASSERT_TRUE(eventually([&]{
            const auto s=motion.snapshot();
            return s.connection==ConnectionState::Connected && s.connectionEpoch>epoch;
        },7000));
    }
    QFile activeLog(activeLogPath);
    ASSERT_TRUE(activeLog.open(QIODevice::ReadOnly|QIODevice::Text));
    const QString activeContent=QString::fromUtf8(activeLog.readAll());
    EXPECT_FALSE(activeContent.contains(QStringLiteral("channelState=-1")))<<activeContent.toStdString();
    EXPECT_FALSE(activeContent.contains(QStringLiteral("sessionState=-1")))<<activeContent.toStdString();
    QString firstConnLostLine;
    for(const QString &line:activeContent.split(QLatin1Char('\n'))) {
        if(line.contains(QStringLiteral("event=connection-lost"))) {
            firstConnLostLine=line;
            break;
        }
    }
    ASSERT_FALSE(firstConnLostLine.isEmpty())<<activeContent.toStdString();
    // Active disconnect captures live UA_Client_getState before close() destroys the client.
    EXPECT_FALSE(firstConnLostLine.contains(QStringLiteral("channelState=unavailable")))<<firstConnLostLine.toStdString();
    EXPECT_FALSE(firstConnLostLine.contains(QStringLiteral("sessionState=unavailable")))<<firstConnLostLine.toStdString();
    EXPECT_FALSE(firstConnLostLine.contains(QStringLiteral("connectStatus=unavailable")))<<firstConnLostLine.toStdString();
    EXPECT_TRUE(firstConnLostLine.contains(QStringLiteral("channelState=")))<<firstConnLostLine.toStdString();
    EXPECT_TRUE(firstConnLostLine.contains(QStringLiteral("sessionState=")))<<firstConnLostLine.toStdString();
    EXPECT_TRUE(firstConnLostLine.contains(QStringLiteral("connectStatus=")))<<firstConnLostLine.toStdString();

    const auto noClientLogPath=dir.filePath("disconnect-noclient.log");
    {
        PlcServer plc;
        auto options=plc.options();
        options.commissioningSpeedLimit=999.0; // Fails open() before allocating UA_Client.
        options.diagnosticLogPath=noClientLogPath.toStdWString();
        OpcUaMotionController motion(options);
        EXPECT_FALSE(motion.connect().ok());
        EXPECT_EQ(motion.snapshot().connection,ConnectionState::Disconnected);
    }
    QFile noClientLog(noClientLogPath);
    ASSERT_TRUE(noClientLog.open(QIODevice::ReadOnly|QIODevice::Text));
    const QString noClientContent=QString::fromUtf8(noClientLog.readAll());
    EXPECT_TRUE(noClientContent.contains(QStringLiteral("event=connection-lost")))<<noClientContent.toStdString();
    EXPECT_TRUE(noClientContent.contains(QStringLiteral("channelState=unavailable sessionState=unavailable connectStatus=unavailable")))<<noClientContent.toStdString();
    EXPECT_FALSE(noClientContent.contains(QStringLiteral("connectStatus=Good")))<<noClientContent.toStdString();
    EXPECT_FALSE(noClientContent.contains(QStringLiteral("channelState=-1")))<<noClientContent.toStdString();
}
} // namespace

int main(int argc,char **argv) {
    QApplication app(argc,argv);::testing::InitGoogleTest(&argc,argv);return RUN_ALL_TESTS();
}
