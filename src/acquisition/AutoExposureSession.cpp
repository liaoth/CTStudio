#include "AutoExposureSession.h"
#include "CalibrationCatalog.h"
#include "DeviceManager.h"
#include "RunStore.h"
#include "VarexD4343Adapter.h"
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

namespace ct::acq {
namespace {
struct SessionError : std::runtime_error {
    aeos::State state;
    SessionError(aeos::State s,const QString &m):std::runtime_error(m.toUtf8().constData()),state(s){}
};
CommandResult rejected(const QString &s) {
    return CommandResult::rejected(ErrorInfo::make(ErrorCategory::NotReady,"AEOS","session",s.toStdString()));
}
void require(const CommandResult &r) {
    if(!r.ok()) throw SessionError(aeos::State::Fault,QString::fromStdString(r.error.message));
}
bool terminal(aeos::State s) {
    return s==aeos::State::Completed||s==aeos::State::Indeterminate||s==aeos::State::NoSolution||s==aeos::State::Cancelled||
           s==aeos::State::Fault||s==aeos::State::Unavailable||s==aeos::State::NeedsReview;
}
}
struct AutoExposureSession::Impl {
    DeviceManager &devices;CalibrationCatalog &catalog;AlarmAuditService &alarms;
    mutable std::mutex mutex;
    std::mutex launchMutex;
    std::atomic<std::uint64_t> cancelGeneration{0};
    std::condition_variable cv;
    std::thread worker;
    std::thread::id executingThread;
    std::atomic<bool> cancelFlag{false},injectWriteFailure{false};
    std::atomic<std::uint64_t> leaseId{0};
    aeos::Snapshot view;
    aeos::Request request;
    aeos::Profile profile;
    PairProfile frozenPair;
    GeometryConfig frozenGeometry;
    CalibrationRecord frozenCalibration;
    std::filesystem::path root;
    std::optional<std::filesystem::path> pendingRoot;
    std::function<void()> changed;
    DeviceLease lease;
    std::uint64_t pairGeneration=0,generation=0,sequence=0,regionVersion=0,lastDetectorRevision=0;
    std::string rawRunId;
    int pass=0;
    bool motionUsed=false,storeOpen=false;
    std::unique_ptr<RunStore> store;
    RunCounts counts;
    QString currentPositionId,cancelReason;
    QString measurementPurpose=QStringLiteral("search");
    std::vector<aeos::Measurement> trace;
    std::map<double,std::shared_ptr<const aeos::Reference>> references;
    std::map<QString,MotionSnapshot> positionMotion;

    Impl(DeviceManager &d,CalibrationCatalog &c,AlarmAuditService &a,std::filesystem::path r)
        :devices(d),catalog(c),alarms(a),root(std::move(r)){}
    ~Impl() {
        cancelFlag=true;
        {std::lock_guard<std::mutex> lock(mutex);changed={};}
        if(worker.joinable()) worker.join();
        if(leaseId.load()) {
            try {safeStop();}catch(...){}
            devices.releaseLease(leaseId.exchange(0),devices.systemState()==SystemState::FaultLocked?SystemState::FaultLocked:SystemState::Idle);
        }
        if(storeOpen) {try {finishStore(aeos::State::Cancelled,QStringLiteral("会话关闭"));}catch(...) {}}
    }
    void applyPendingRootLocked() {
        if (pendingRoot.has_value() && !view.working && !leaseId.load()) {
            root = std::move(*pendingRoot);
            pendingRoot.reset();
        }
    }
    void notify() {
        std::function<void()> fn;{std::lock_guard<std::mutex> lock(mutex);++view.revision;fn=changed;}
        if(fn) fn();
    }
    void state(aeos::State s,const QString &message,int progress=-1) {
        {std::lock_guard<std::mutex> lock(mutex);view.state=s;view.message=message;if(progress>=0)view.progress=progress;}
        notify();
    }
    aeos::Snapshot snapshot() const {std::lock_guard<std::mutex> lock(mutex);return view;}
    bool active() const {if(leaseId.load())return true;std::lock_guard<std::mutex> lock(mutex);return view.working;}
    void invalidateCandidates() {
        std::lock_guard<std::mutex> lock(mutex);
        invalidateCandidatesLocked();
    }
    void invalidateCandidatesLocked() {
        for(auto &p:view.positions)p.verified=false;
        view.result.positions=view.positions;view.result.recommended.reset();view.result.minimumVoltage.reset();
        view.result.powerProof=view.result.voltageProof=aeos::Proof::NotEstablished;
        view.result.gridCovered=false;
    }
    bool evidencePass(const aeos::Position &p,const aeos::Candidate &c) const {
        for(auto m=trace.rbegin();m!=trace.rend();++m)if(m->positionId==p.id&&m->metrics.measured&&
            m->regions.version==p.regions.version&&m->regions.frameEpoch==p.regions.frameEpoch&&
            m->regions.air==p.regions.air&&m->regions.object==p.regions.object&&
            std::abs(m->metrics.voltageKv-c.voltageKv)<=profile.voltageToleranceKv&&
            std::abs(m->metrics.currentMicroAmp-c.currentMicroAmp)<=profile.currentToleranceMicroAmp)
            return m->metrics.measurable&&m->metrics.qualityPassed; // latest failure supersedes an old pass
        return false;
    }
    void requireEvidenceContext() const {
        const auto p=catalog.autoExposureProfile(profile.id);auto *det=devices.activeDetector();
        if(!p||p->digest!=profile.digest||!aeos::validateProfile(*p).isEmpty()||
            devices.pairGeneration()!=pairGeneration||!configurationMatches()||!det)
            throw SessionError(aeos::State::NeedsRegions,QStringLiteral("设备代次、档案或几何/标定已变化，旧证据失效"));
        const auto d=det->snapshot();
        if(!d.contextRevision||d.contextRevision!=lastDetectorRevision||d.activeConfig.modeId!=profile.detectorModeId||
            !std::isfinite(d.activeConfig.rateHz)||std::abs(d.activeConfig.rateHz-profile.rateHz)>1e-6)
            throw SessionError(aeos::State::NeedsRegions,QStringLiteral("探测器模式或采集代次已变化，须重新准备"));
    }
    bool configurationMatches() const {
        const auto pp=catalog.pairProfile(profile.pair);
        return pp==frozenPair&&catalog.geometry(profile.pair,pp.geometryVersion)==frozenGeometry&&
            catalog.calibration(profile.pair,pp.calibrationVersion)==frozenCalibration;
    }
    bool hasEngineerAccess() const {
        return !devices.isSessionLocked() && devices.currentRole() != UserRole::Operator;
    }
    CommandResult requireEngineerAccess(const char *operation) const {
        if (hasEngineerAccess()) return CommandResult::success();
        const auto commandId = devices.nextCommandId();
        const std::string reason = "Exposure optimization requires an unlocked Engineer or Admin session";
        alarms.recordAudit(devices.currentRole(), "RBAC", "AEOS", {}, commandId,
                           operation, reason, false);
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::PermissionDenied, "AEOS", operation, reason), commandId);
    }
    bool sceneMatches(const QString &id) const {
        const auto found=positionMotion.find(id);auto *m=devices.motion();
        if(found==positionMotion.end()||!m)return profile.certifiedStationaryWithoutEncoder;
        const auto now=m->snapshot();if(now.connection!=found->second.connection)return false;
        if(now.connection!=ConnectionState::Connected)return profile.certifiedStationaryWithoutEncoder;
        if(now.quality!=DataQuality::Fresh)return false;
        for(auto axis:kAllAxes)if(axis!=AxisId::TR){
            const auto *before=found->second.axis(axis);const auto *after=now.axis(axis);
            if(!before||!after||!std::isfinite(before->position)||!std::isfinite(after->position)||
                after->moving||before->configured!=after->configured||before->homed!=after->homed||
                std::abs(before->position-after->position)>std::max(1e-6,m->axisConfig(axis).inPositionTolerance))return false;
        }
        return true;
    }
    void check() {
        if (!hasEngineerAccess()) {
            throw SessionError(aeos::State::Cancelled,
                QStringLiteral("会话已锁定或权限已变更，曝光寻优已安全取消"));
        }
        if(cancelFlag.load()) {
            std::lock_guard<std::mutex> lock(mutex);
            throw SessionError(aeos::State::Cancelled,cancelReason.isEmpty()?QStringLiteral("任务已取消"):cancelReason);
        }
        const auto current=devices.activeLease();
        if(!current||current->leaseId!=lease.leaseId||current->pairGeneration!=pairGeneration||
           current->switchGeneration!=lease.switchGeneration||devices.switchGeneration()!=lease.switchGeneration||
           devices.activePair()!=profile.pair)
            throw SessionError(aeos::State::Fault,QStringLiteral("设备租约或组合已变化"));
        const auto valid=catalog.autoExposureProfile(profile.id);
        if(!valid||valid->digest!=profile.digest||!aeos::validateProfile(*valid).isEmpty())
            throw SessionError(aeos::State::NeedsRegions,QStringLiteral("工艺档案已更新或失效，请重新准备"));
        const auto pp=catalog.pairProfile(profile.pair);
        if(QString::fromStdString(pp.geometryVersion)!=profile.geometryVersion||!configurationMatches())
            throw SessionError(aeos::State::NeedsRegions,QStringLiteral("几何版本已变化"));
        const auto err=devices.checkRuntimeSafetyGate();
        if(!err.ok()) throw SessionError(aeos::State::Fault,QString::fromStdString(err.message));
        auto *src=devices.activeSource();auto *det=devices.activeDetector();
        if(!src||!det||QString::fromStdString(src->snapshot().identity.serialNumber)!=profile.sourceSerial||
           QString::fromStdString(det->snapshot().identity.serialNumber)!=profile.detectorSerial)
            throw SessionError(aeos::State::Fault,QStringLiteral("设备身份已变化"));
        if(lastDetectorRevision&&det->snapshot().contextRevision!=lastDetectorRevision)
            throw SessionError(aeos::State::NeedsRegions,QStringLiteral("探测器上下文已改变，旧 ROI 证据失效"));
        if(src->snapshot().actualFocus!=profile.focalSpot)
            throw SessionError(aeos::State::NeedsRegions,QStringLiteral("焦点档位已变化"));
        if(!currentPositionId.isEmpty()&&!sceneMatches(currentPositionId))
            throw SessionError(aeos::State::NeedsRegions,QStringLiteral("非旋转轴位置或几何关系发生变化，请重新准备"));
        if(auto *filter=devices.filterChanger();filter&&pairSource(profile.pair)==SourceId::S300&&filter->snapshot().actualSlot!=profile.filterSlot)
            throw SessionError(aeos::State::NeedsRegions,QStringLiteral("滤片已变化"));
        if(auto *col=devices.collimator();col&&pairSource(profile.pair)==SourceId::S600) {
            const auto c=col->snapshot();
            if(std::abs(c.actualHorizontalMm-profile.collimatorHorizMm)>1e-3||std::abs(c.actualVerticalMm-profile.collimatorVertMm)>1e-3)
                throw SessionError(aeos::State::NeedsRegions,QStringLiteral("光阑已变化"));
        }
    }
    void wait(std::chrono::milliseconds time) {
        const auto until=SteadyClock::now()+time;
        while(SteadyClock::now()<until) {check();std::this_thread::sleep_for(std::chrono::milliseconds(5));}
    }
    CommandRequest command(const std::string &device) {
        check();return {devices.nextCommandId(),device,view.sessionId.toStdString(),lease,std::chrono::milliseconds(profile.commandTimeoutMs)};
    }
    void preflight(const aeos::Request &r) {
        auto p=catalog.autoExposureProfile(r.profileId);
        if(!p) throw SessionError(aeos::State::Unavailable,QStringLiteral("未找到工艺档案"));
        const auto err=aeos::validateProfile(*p);
        if(!err.isEmpty()) throw SessionError(aeos::State::Unavailable,err);
        if(!std::isfinite(r.initialVoltageKv)||r.initialVoltageKv<=0||r.budget.count()<1||r.budget>std::chrono::hours(24)||
           (r.minVoltageKv&&(!std::isfinite(*r.minVoltageKv)||*r.minVoltageKv<=0))||
           (r.maxVoltageKv&&(!std::isfinite(*r.maxVoltageKv)||*r.maxVoltageKv<=0))||
           (r.minVoltageKv&&r.maxVoltageKv&&*r.minVoltageKv>*r.maxVoltageKv))
            throw SessionError(aeos::State::Unavailable,QStringLiteral("初始电压、范围或预算无效"));
        if(isLinePair(p->pair)||p->pair!=devices.activePair()||pairSource(p->pair)!=SourceId::S300)
            throw SessionError(aeos::State::Unavailable,QStringLiteral("首版仅支持已验证的 S300＋面阵组合"));
        auto *src=devices.activeSource();auto *det=devices.activeDetector();
        if(!src||!det) throw SessionError(aeos::State::Unavailable,QStringLiteral("设备不可用"));
        const auto s=src->snapshot();const auto d=det->snapshot();
        if(s.identity.simulated!=p->simulationOnly||d.identity.simulated!=p->simulationOnly||
           QString::fromStdString(s.identity.serialNumber)!=p->sourceSerial||QString::fromStdString(d.identity.serialNumber)!=p->detectorSerial)
            throw SessionError(aeos::State::Unavailable,QStringLiteral("模拟/实机或设备序列号与档案不符"));
        if(s.connection!=ConnectionState::Connected||d.connection!=ConnectionState::Connected||!s.capabilities.known||!d.capabilities.known)
            throw SessionError(aeos::State::Unavailable,QStringLiteral("设备未连接或能力未知"));
        bool detectorSupported=false;
        for(const auto &mode:d.capabilities.modes) if(mode.modeId==p->detectorModeId&&p->rateHz>=mode.minRateHz&&p->rateHz<=mode.maxRateHz) detectorSupported=true;
        if(!detectorSupported) throw SessionError(aeos::State::Unavailable,QStringLiteral("档案探测器模式或帧率不受支持"));
        if(!d.contextRevision)throw SessionError(aeos::State::Unavailable,QStringLiteral("探测器未提供持续上下文版本，不能追踪证据失效"));
        for(double u:aeos::voltageOrder(*p,r)) for(double i:aeos::legalCurrents(*p,u)) {
            bool allowed=false;for(const auto &limit:s.capabilities.focusLimits)
                if(limit.spot==p->focalSpot&&u>=limit.minKv&&u<=limit.maxKv&&i>=limit.minMicroAmp&&i<=limit.maxMicroAmp&&u*i/1000<=limit.maxPowerWatts) allowed=true;
            if(!allowed) throw SessionError(aeos::State::Unavailable,QStringLiteral("档案网格包含超出已知源能力的参数"));
        }
        if(aeos::voltageOrder(*p,r).empty()) throw SessionError(aeos::State::Unavailable,QStringLiteral("搜索范围没有已标定合法电压"));
        if(r.mode==aeos::Mode::SemiAutomatic&&!actualAngle()&&!p->certifiedStationaryWithoutEncoder)
            throw SessionError(aeos::State::Unavailable,QStringLiteral("无可信角度反馈且档案未批准静态工况"));
        if(devices.motion()&&devices.motion()->snapshot().connection==ConnectionState::Connected&&!devices.motion()->snapshot().allAxesStopped())
            throw SessionError(aeos::State::Unavailable,QStringLiteral("所有运动轴必须先停止，才能准备曝光寻优"));
        if(r.mode==aeos::Mode::Automatic) {
            auto *m=devices.motion();const auto ms=m?m->snapshot():MotionSnapshot{};
            const auto *tr=ms.axis(AxisId::TR);const auto cfg=m?m->axisConfig(AxisId::TR):AxisConfig{};
            if(ms.connection!=ConnectionState::Connected||ms.quality!=DataQuality::Fresh||!tr||!tr->homed||!tr->enabled||!cfg.configured)
                throw SessionError(aeos::State::Unavailable,QStringLiteral("自动模式需要已配置、使能并回零的旋转轴"));
            if(!p->simulationOnly&&(!ms.identity.hardwareConfirmed||ms.identity.simulated))
                throw SessionError(aeos::State::Unavailable,QStringLiteral("真实自动模式缺少已确认的运动接口"));
            const double end=std::ceil(360/p->angleStepDeg)*p->angleStepDeg-p->angleStepDeg;
            if(cfg.minSoftLimit>0||cfg.maxSoftLimit<end||p->motionSpeedDegPerSec>cfg.maxVelocity)
                throw SessionError(aeos::State::Unavailable,QStringLiteral("预扫描角度或速度超出运动软限位"));
        }
        const auto pp=catalog.pairProfile(p->pair);
        const auto g=catalog.geometry(p->pair,pp.geometryVersion);const auto cal=catalog.calibration(p->pair,pp.calibrationVersion);
        if(!g||!g->calibratedAndVerified||!cal||!cal->valid||QString::fromStdString(g->version)!=p->geometryVersion)
            throw SessionError(aeos::State::Unavailable,QStringLiteral("几何或标定记录缺失、无效或版本不匹配"));
        frozenPair=pp;frozenGeometry=*g;frozenCalibration=*cal;profile=*p;request=r;
    }
    void acquire() {
        if(leaseId.load()) {check();return;}
        require(devices.acquireLease(view.sessionId.toStdString(),SystemState::Preparing,true,true,true,&lease));
        pairGeneration=lease.pairGeneration;leaseId=lease.leaseId;
        check();
    }
    void safeStop() {
        auto *det=devices.detector(pairDetector(profile.pair));auto *src=devices.source(pairSource(profile.pair));
        // Source OFF has priority over a potentially slow detector stop RPC.
        const auto sr=src?src->requestXRayOff(devices.nextCommandId()):CommandResult::success();
        const auto dr=det?det->stop(devices.nextCommandId()):CommandResult::success();
        auto mr=CommandResult::success();
        const bool stopMotion=motionUsed||(devices.motion()&&devices.motion()->snapshot().connection==ConnectionState::Connected);
        if(stopMotion&&devices.motion()) mr=devices.motion()->stopAll(false);
        auto confirmed=[&]{return det&&det->snapshot().quality==DataQuality::Fresh&&!det->snapshot().acquiring&&
            src&&src->snapshot().confirmedXRayOff()&&(!stopMotion||(devices.motion()&&devices.motion()->snapshot().quality==DataQuality::Fresh&&devices.motion()->snapshot().allAxesStopped()));};
        const auto deadline=SteadyClock::now()+std::chrono::milliseconds(profile.commandTimeoutMs);
        if(dr.ok()&&sr.ok()&&mr.ok())while(!confirmed()&&SteadyClock::now()<deadline)std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const bool stopped=dr.ok()&&sr.ok()&&mr.ok()&&confirmed();
        if(auto *v=dynamic_cast<VarexD4343Adapter *>(det)) v->setSimulatedPhantomContext(120,150,0,false);
        if(!stopped) {
            devices.emergencyStopAll("AEOS stop confirmation failed");
            throw SessionError(aeos::State::Fault,QStringLiteral("关束、停采或停轴反馈未确认，保持 FaultLocked"));
        }
    }
    void release() {
        const auto id=leaseId.exchange(0);if(id) devices.releaseLease(id,devices.systemState()==SystemState::FaultLocked?SystemState::FaultLocked:SystemState::Idle);
        lease={};
    }
    void openStore() {
        if(storeOpen) return;
        store=std::make_unique<RunStore>();store->injectWriteFailure(injectWriteFailure.load());
        rawRunId=view.sessionId.toStdString()+"-pass-"+std::to_string(++pass);sequence=0;counts={};
        const auto pp=catalog.pairProfile(profile.pair);
        ScanRecipe recipe;recipe.recipeId="aeos-v1";recipe.name="AEOS variable-exposure session";
        recipe.pair=profile.pair;recipe.kind=ScanKind::AreaDR;recipe.tubeKv=request.initialVoltageKv;
        recipe.detectorModeId=profile.detectorModeId;recipe.rateHz=profile.rateHz;recipe.filterSlot=profile.filterSlot;
        recipe.focalSpot=profile.focalSpot;recipe.averageFrames=static_cast<std::uint32_t>(profile.averageFrames);
        auto *source=devices.activeSource();
        auto *detector=devices.activeDetector();
        if(!source || !detector) throw SessionError(aeos::State::Unavailable,QStringLiteral("设备不可用"));
        RunSessionSnapshotInfo info{source->snapshot(),detector->snapshot(),
            devices.motion()?devices.motion()->snapshot():MotionSnapshot{},
            devices.collimator()?devices.collimator()->snapshot():CollimatorSnapshot{},
            devices.filterChanger()?devices.filterChanger()->snapshot():FilterSnapshot{},
            devices.safetyMonitor()?devices.safetyMonitor()->snapshot():InterlockSnapshot{},pp,
            catalog.geometry(profile.pair,pp.geometryVersion).value_or(GeometryConfig{}),
            catalog.calibration(profile.pair,pp.calibrationVersion).value_or(CalibrationRecord{})};
        std::filesystem::path storeRoot;
        {std::lock_guard<std::mutex> lock(mutex);storeRoot=root;}
        const auto e=store->createRun(storeRoot,rawRunId,recipe,info,0);
        if(!e.ok()) throw SessionError(aeos::State::Fault,QString::fromStdString(e.message));
        storeOpen=true;
        const auto dir=QString::fromStdWString(store->currentRunDirectory().wstring());
        {std::lock_guard<std::mutex> lock(mutex);view.result.reportDirectory=dir;view.result.evidenceRuns.push_back(dir);}
        auto context=QJsonObject{{"schemaVersion",1},{"sessionType","AutoExposure"},
            {"mode",request.mode==aeos::Mode::Automatic?"Automatic":"SemiAutomatic"},
            {"searchStrategy",request.search==aeos::Search::Quick?"Quick":"Complete"},{"searchBudgetMs",request.budget.count()},
            {"profileId",profile.id},{"profileDigest",profile.digest},{"simulationOnly",profile.simulationOnly},
            {"initialVoltageKv",request.initialVoltageKv},{"fixedRateHz",profile.rateHz},
            {"fixedAverageFrames",profile.averageFrames},{"reconstructionProtocol",profile.reconstructionProtocol}};
        context.insert("profile",aeos::profileDocument(profile));
        QSaveFile file(dir+"/aeos-context.json");const auto bytes=QJsonDocument(context).toJson();
        if(!file.open(QIODevice::WriteOnly)||file.write(bytes)!=bytes.size()||!file.commit())
            throw SessionError(aeos::State::Fault,QStringLiteral("AEOS 不可变上下文写盘失败"));
        requireStorage(store->writeAutoExposureReport(aeos::resultJson(snapshot().result)));
    }
    void finishStore(aeos::State status,const QString &reason) {
        if(!storeOpen) return;
        store->injectWriteFailure(injectWriteFailure.load());
        auto result=snapshot().result;result.measurements=trace;result.state=status;result.reason=reason;
        const auto reportError=store->writeAutoExposureReport(aeos::resultJson(result));
        counts.persistedSamples=store->committedSampleCount();
        counts.plannedSamples=counts.persistedSamples;
        const auto err=!reportError.ok()||status==aeos::State::Fault||status==aeos::State::Cancelled
            ? store->finalizeNonCompleted(!reportError.ok()||status==aeos::State::Fault?RunState::Failed:RunState::Aborted,counts,reason.toStdString(),reportError)
            : store->finalizeCompleted(counts);
        storeOpen=false;requireStorage(reportError);requireStorage(err);
    }
    static void requireStorage(const ErrorInfo &e) {
        if(!e.ok()) throw SessionError(aeos::State::Fault,QString::fromStdString(e.message));
    }
    void settleCancellation(const QString &reason) {
        safeStop();release();invalidateCandidates();finishStore(aeos::State::Cancelled,reason);
        {std::lock_guard<std::mutex> lock(mutex);view.result.state=aeos::State::Cancelled;view.result.reason=reason;}
        state(aeos::State::Cancelled,reason);
    }
    void fail(aeos::State status,QString message) {
        try{if(leaseId.load())safeStop();}
        catch(const std::exception &e){status=aeos::State::Fault;message+=QStringLiteral("；")+QString::fromUtf8(e.what());}
        catch(...){status=aeos::State::Fault;message+=QStringLiteral("；停止确认发生未知异常");}
        release();invalidateCandidates();
        {std::lock_guard<std::mutex> lock(mutex);view.result.state=status;view.result.reason=message;view.result.measurements=trace;}
        try{finishStore(status,message);}
        catch(const std::exception &e){status=aeos::State::Fault;message+=QStringLiteral("；")+QString::fromUtf8(e.what());}
        catch(...){status=aeos::State::Fault;message+=QStringLiteral("；故障记录写盘失败");}
        {std::lock_guard<std::mutex> lock(mutex);view.result.state=status;view.result.reason=message;}
        state(status,message);
        alarms.recordAudit(devices.currentRole(),"AEOS","SYSTEM",view.sessionId.toStdString(),0,
            status==aeos::State::Cancelled?"cancel":"failure",message.toStdString(),false);
    }
    std::optional<double> actualAngle() const {
        auto *motion=devices.motion();if(!motion) return {};
        const auto m=motion->snapshot();const auto *a=m.axis(AxisId::TR);
        if(m.connection==ConnectionState::Connected&&m.quality==DataQuality::Fresh&&a&&a->homed&&a->inPosition&&!a->moving&&std::isfinite(a->position))
            return a->position;
        return {};
    }
    void moveTo(double angle) {
        safeStop();check();auto *motion=devices.motion();
        if(!motion||!std::isfinite(angle)) throw SessionError(aeos::State::Unavailable,QStringLiteral("旋转轴不可用"));
        const auto cfg=motion->axisConfig(AxisId::TR);
        if(!cfg.configured||angle<cfg.minSoftLimit||angle>cfg.maxSoftLimit) throw SessionError(aeos::State::Unavailable,QStringLiteral("角度超出已确认的软限位"));
        motionUsed=true;require(motion->moveAbsolute(AxisId::TR,angle,profile.motionSpeedDegPerSec,command("TR")));
        const auto movingSnapshot=motion->snapshot();const auto *axis=movingSnapshot.axis(AxisId::TR);
        const double travel=axis?std::abs(axis->position-angle):360;
        const auto until=SteadyClock::now()+std::chrono::milliseconds(profile.commandTimeoutMs+static_cast<long long>(travel*1000/profile.motionSpeedDegPerSec));
        while(SteadyClock::now()<until) {
            check();const auto a=actualAngle();if(a&&std::abs(*a-angle)<=cfg.inPositionTolerance) {wait(std::chrono::milliseconds(cfg.settleTimeMs));return;}
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        throw SessionError(aeos::State::Fault,QStringLiteral("旋转定位反馈超时"));
    }
    std::vector<ImageFrame> capture(double kv,double current) {
        acquire();openStore();safeStop();check();
        if(devices.motion()&&devices.motion()->snapshot().connection==ConnectionState::Connected&&!devices.motion()->snapshot().allAxesStopped())
            throw SessionError(aeos::State::NeedsRegions,QStringLiteral("采样前位置尚未稳定"));
        auto *src=devices.activeSource();auto *det=devices.activeDetector();
        if(!src || !det) throw SessionError(aeos::State::Unavailable,QStringLiteral("设备不可用"));
        require(src->configure(kv,current,command(toString(pairSource(profile.pair)))));
        if(!src->snapshot().startupCompleted) require(src->prepare(command(toString(pairSource(profile.pair)))));
        DetectorConfigureParams config;config.modeId=profile.detectorModeId;config.rateHz=profile.rateHz;
        config.trigger=TriggerMode::FreeRunning;config.policy=QueuePolicy::Lossless;
        config.targetCount=static_cast<std::uint64_t>(profile.sampleFrames+profile.discardFrames);
        config.enableOffsetCorr=config.enableGainCorr=config.enableDefectCorr=false;
        require(det->configure(config,command(toString(pairDetector(profile.pair)))));
        lastDetectorRevision=det->snapshot().contextRevision;
        require(det->prepare(command(toString(pairDetector(profile.pair)))));
        require(src->requestXRayOn(command(toString(pairSource(profile.pair)))));
        const auto until=SteadyClock::now()+std::chrono::milliseconds(profile.commandTimeoutMs);
        auto stableSince=SteadyClock::now();bool stable=false;
        while(SteadyClock::now()<until) {
            check();const auto s=src->snapshot();
            const bool valid=s.quality==DataQuality::Fresh&&s.xrayActualOn.value_or(false)&&s.xrayReady&&
                std::abs(s.actualKv-kv)<=profile.voltageToleranceKv&&std::abs(s.actualMicroAmp-current)<=profile.currentToleranceMicroAmp;
            if(!valid) stableSince=SteadyClock::now();
            if(valid&&SteadyClock::now()-stableSince>=std::chrono::milliseconds(profile.stableTimeMs)) {stable=true;break;}
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if(!stable) throw SessionError(aeos::State::Fault,QStringLiteral("源反馈未达到请求参数或未稳定"));
        const auto pose=actualAngle();
        if(!pose&&!profile.certifiedStationaryWithoutEncoder) throw SessionError(aeos::State::Unavailable,QStringLiteral("无可信位置反馈，档案未批准无编码器静态工况"));
        if(auto *adapter=dynamic_cast<VarexD4343Adapter *>(det);adapter&&profile.simulationOnly)
            adapter->setSimulatedPhantomContext(kv,current,pose.value_or(0),true);
        const auto epoch=devices.allocateNextAcquisitionEpoch();++generation;
        require(det->start(epoch,command(toString(pairDetector(profile.pair)))));
        lastDetectorRevision=det->snapshot().contextRevision;
        std::vector<ImageFrame> frames;
        std::uint64_t lastSequence=0;std::size_t bytes=0;
        for(int i=0;i<profile.sampleFrames+profile.discardFrames;++i) {
            std::optional<ImageFrame> frame;const auto frameDeadline=SteadyClock::now()+std::chrono::milliseconds(profile.frameTimeoutMs);
            while(!frame&&SteadyClock::now()<frameDeadline) {check();frame=det->pollFrame(std::chrono::milliseconds(25));}
            if(!frame||!frame->pixels||!frame->valid||frame->identity.acquisitionEpoch!=epoch||frame->identity.sequence<=lastSequence)
                throw SessionError(aeos::State::Fault,QStringLiteral("帧超时、丢帧或旧参数代次帧混入"));
            frame->previewSource.reset();
            lastSequence=frame->identity.sequence;
            const auto s=src->snapshot();const auto angleNow=actualAngle();
            const auto d=det->snapshot();const auto motion=devices.motion()?devices.motion()->snapshot():MotionSnapshot{};
            if(s.quality!=DataQuality::Fresh||!std::isfinite(s.actualKv)||!std::isfinite(s.actualMicroAmp)||
               d.quality!=DataQuality::Fresh||d.contextRevision!=lastDetectorRevision||d.activeConfig.modeId!=config.modeId||d.acquisitionEpoch!=epoch||
               !std::isfinite(d.activeConfig.rateHz)||std::abs(d.activeConfig.rateHz-config.rateHz)>1e-6||
               (motion.connection==ConnectionState::Connected&&!motion.allAxesStopped())||
               !s.xrayReady||!s.xrayActualOn.value_or(false)||std::abs(s.actualKv-kv)>profile.voltageToleranceKv||
               std::abs(s.actualMicroAmp-current)>profile.currentToleranceMicroAmp||
               (pose&&(!angleNow||std::abs(*pose-*angleNow)>devices.motion()->axisConfig(AxisId::TR).inPositionTolerance)))
                throw SessionError(aeos::State::NeedsRegions,QStringLiteral("测量期间曝光或位置变化，请重新准备"));
            frame->identity.runId=rawRunId;frame->identity.pairId=profile.pair;
            frame->identity.deviceHardwareSequence=frame->identity.sequence;frame->identity.sequence=++sequence;
            frame->context.actualKv=s.actualKv;frame->context.actualMicroAmp=s.actualMicroAmp;frame->context.xrayReadyThroughout=s.xrayReady;
            frame->context.geometryVersion=profile.geometryVersion.toStdString();frame->context.calibrationVersion=profile.digest.toStdString();
            frame->context.pairProfileVersion=catalog.pairProfile(profile.pair).profileVersion;
            frame->context.focalSpot=profile.focalSpot;frame->context.filterSlot=profile.filterSlot;
            frame->association.actualAngleDeg=angleNow;frame->association.kind=pose?AssociationKind::StepSettledEncoder:AssociationKind::StaticPosition;
            frame->association.trusted=pose.has_value();
            store->injectWriteFailure(injectWriteFailure.load());
            requireStorage(store->appendFrame(*frame));++counts.receivedSamples;
            if(i>=profile.discardFrames) {
                bytes+=frame->pixels->size()*2;
                if(bytes>256ULL*1024*1024) throw SessionError(aeos::State::Unavailable,QStringLiteral("本次采样超过256MiB内存预算，请调整工艺采样数"));
                frames.push_back(std::move(*frame));
            }
        }
        safeStop();requireStorage(store->flushAndCommitChunk());return frames;
    }
    const aeos::Reference &reference(double kv,const ImageFrame &frame) {
        const int w=frame.width,h=frame.height;
        const auto &map=frame.imageMap;
        if(const auto it=references.find(kv);it!=references.end()) {
            if(it->second->width!=w||it->second->height!=h) throw SessionError(aeos::State::NeedsRegions,QStringLiteral("探测器尺寸已变化"));return *it->second;
        }
        const auto it=std::find_if(profile.nodes.begin(),profile.nodes.end(),[kv](const auto &n){return n.kv==kv;});
        if(it==profile.nodes.end()) throw SessionError(aeos::State::Unavailable,QStringLiteral("无匹配电压参考"));
        auto r=std::make_shared<aeos::Reference>();QString err;
        if(profile.simulationOnly) *r=aeos::simulationReference(map.valid()?map.rawW:w,map.valid()?map.rawH:h,kv,it->referenceCurrentMicroAmp);
        else if(!aeos::loadReference(it->referenceFile,it->referenceCurrentMicroAmp,it->referenceSha256,r.get(),&err))
            throw SessionError(aeos::State::Unavailable,err);
        if(map.valid()&&!map.identity()) {
            if(r->width!=map.rawW||r->height!=map.rawH)
                throw SessionError(aeos::State::NeedsRegions,QStringLiteral("探测器原始尺寸与暗平场不匹配"));
            r->dark=map.extract(r->dark);r->flat=map.extract(r->flat);r->bad=map.extract(r->bad);
            if(r->dark.empty()||r->flat.empty()||r->bad.empty())
                throw SessionError(aeos::State::Unavailable,QStringLiteral("暗平场或坏点图不完整"));
            r->width=map.w;r->height=map.h;
        }
        if(r->width!=w||r->height!=h)throw SessionError(aeos::State::NeedsRegions,QStringLiteral("探测器与档案暗平场尺寸不匹配"));
        if(references.size()>=2) references.erase(references.begin()); // bounded reference cache
        references[kv]=r;return *r;
    }
    aeos::Metrics measure(double kv,double current,aeos::Position &position,bool autoRegions) {
        if(request.mode==aeos::Mode::Automatic&&position.actualAngleDeg) moveTo(*position.actualAngleDeg);
        else if(position.actualAngleDeg) {
            const auto angle=actualAngle();
            if(!angle||std::abs(*angle-*position.actualAngleDeg)>devices.motion()->axisConfig(AxisId::TR).inPositionTolerance)
                throw SessionError(aeos::State::NeedsRegions,QStringLiteral("请先人工定位到当前验证位置"));
        }
        auto frames=capture(kv,current);auto &f=frames.front();const auto &ref=reference(kv,f);
        if(autoRegions) {
            QString e;const auto detected=aeos::detectRegions(f,ref,profile,&e);
            if(!detected) throw SessionError(aeos::State::NeedsRegions,e);
            position.regions=*detected;position.regions.version=++regionVersion;
        }
        auto metrics=aeos::analyze(frames,ref,position.regions,profile);
        aeos::Measurement record;record.positionId=position.id;record.parameterGeneration=generation;
        record.purpose=measurementPurpose;
        record.detectorContextRevision=lastDetectorRevision;
        record.rawRunId=QString::fromStdString(rawRunId);record.firstSampleSequence=f.identity.sequence;
        record.frameCount=static_cast<int>(frames.size());record.actualAngleDeg=f.association.actualAngleDeg;
        record.regions=position.regions;record.metrics=metrics;trace.push_back(record);
        if(!metrics.validStatistics)
            throw SessionError(aeos::State::NeedsRegions,metrics.reason);
        return metrics;
    }
    void prepareFrame(bool append) {
        invalidateCandidates();
        acquire();
        const auto volts=aeos::voltageOrder(profile,request);const double u=volts.front();
        auto currents=aeos::legalCurrents(profile,u);if(currents.empty()) throw SessionError(aeos::State::Unavailable,QStringLiteral("无合法试曝光电流"));
        std::vector<ImageFrame> frames;std::optional<aeos::Regions> detected;QString error;
        for(double probe:currents) {
            frames=capture(u,probe);const auto &f=frames.front();const auto &ref=reference(u,f);
            std::uint16_t peak=0;for(std::size_t j=0;j<f.pixels->size();++j)if(!ref.bad[j])peak=std::max(peak,(*f.pixels)[j]);
            if(peak>std::min(profile.linearLimit,profile.saturationLevel*.9))
                throw SessionError(aeos::State::NeedsRegions,QStringLiteral("最低电流或试曝光已超出探测器线性范围，固定曝光条件下无法继续"));
            detected=aeos::detectRegions(f,ref,profile,&error);
            if(!detected||aeos::analyze(frames,ref,*detected,profile).measurable)break;
        }
        const auto existing=snapshot().positions;
        const auto id=!append&&!existing.empty()?existing.back().id:QStringLiteral("position-%1").arg(existing.size()+1);
        aeos::Position pos;pos.id=id;pos.actualAngleDeg=actualAngle();pos.userDeclared=request.mode==aeos::Mode::SemiAutomatic;
        if(detected) {detected->version=++regionVersion;pos.regions=*detected;
            if(request.mode==aeos::Mode::SemiAutomatic)pos.regions.userConfirmedStationary=false;}
        {std::lock_guard<std::mutex> lock(mutex);
            if(!append&&!view.positions.empty()) view.positions.pop_back();
            view.positions.push_back(pos);currentPositionId=id;
            if(devices.motion())positionMotion[id]=devices.motion()->snapshot();
            view.referenceFrame=frames.front();view.suggestedRegions=detected;
            view.result.positions=view.positions;
        }
        state(aeos::State::Ready,request.mode==aeos::Mode::SemiAutomatic?
            QStringLiteral("参考帧已冻结；请框选空气和工件区域，并确认位置稳定"):
            (detected?QStringLiteral("自动区域已识别，可开始寻优"):error));
    }
    void optimize() {
        auto positions=snapshot().positions;
        if(positions.empty()) throw SessionError(aeos::State::NeedsRegions,QStringLiteral("请先准备位置"));
        const auto started=SteadyClock::now();const auto deadline=started+request.budget;
        double preferredVoltage=request.initialVoltageKv;
        state(aeos::State::Searching,QStringLiteral("正在建立多位置质量约束"),0);
        if(request.mode==aeos::Mode::Automatic) {
            auto pilotPosition=positions.back();pilotPosition.id="pilot:"+pilotPosition.id;
            auto pilotRequest=request;pilotRequest.budget=std::min(std::chrono::milliseconds(10000),request.budget/10);
            measurementPurpose=QStringLiteral("pilot");
            state(aeos::State::Searching,QStringLiteral("当前角度初步联合寻优"),0);
            const auto pilot=aeos::search(profile,pilotRequest,{pilotPosition},[&](double u,double i,const QString &)->std::optional<aeos::Metrics>{check();return measure(u,i,pilotPosition,true);},[&]{return cancelFlag.load();});
            if(pilot.state==aeos::State::Cancelled)throw SessionError(aeos::State::Cancelled,QStringLiteral("用户取消"));
            positions.clear();const double u=pilot.recommended?pilot.recommended->voltageKv:aeos::voltageOrder(profile,request).front();
            const auto currents=aeos::legalCurrents(profile,u);
            const double probe=pilot.recommended?pilot.recommended->currentMicroAmp:currents[std::min<std::size_t>(currents.size()-1,4)];
            preferredVoltage=u;measurementPurpose=QStringLiteral("scout");
            for(double angle=0;angle<360-1e-6;angle+=profile.angleStepDeg) {
                check();if(SteadyClock::now()>=deadline) throw SessionError(aeos::State::Indeterminate,QStringLiteral("预扫描预算耗尽"));
                aeos::Position pos;pos.id=QStringLiteral("angle-%1").arg(angle,0,'f',3);pos.actualAngleDeg=angle;
                measure(u,probe,pos,true);positions.push_back(pos);
                state(aeos::State::Searching,QStringLiteral("预扫描 %1°").arg(angle),static_cast<int>(angle/360*20));
            }
            {std::lock_guard<std::mutex> lock(mutex);view.positions=positions;}
        }
        // Reserve two final coverage sweeps (power optimum + minimum voltage).
        const auto sampleMs=static_cast<long long>((profile.sampleFrames+profile.discardFrames)*1000/profile.rateHz+profile.stableTimeMs+150);
        const auto motionReserve=request.mode==aeos::Mode::Automatic?static_cast<long long>(2*360000/profile.motionSpeedDegPerSec):0LL;
        const auto reserve=std::chrono::milliseconds(2*sampleMs*static_cast<long long>(positions.size())+motionReserve);
        const auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-SteadyClock::now());
        if(remaining<=reserve) throw SessionError(aeos::State::Indeterminate,QStringLiteral("剩余预算不足最终覆盖验证；请增加预算或选择完整搜索"));
        auto requestSearch=request;requestSearch.budget=remaining-reserve;requestSearch.initialVoltageKv=preferredVoltage;
        measurementPurpose=QStringLiteral("search");
        auto searchPositions=positions;
        if(request.search==aeos::Search::Quick&&request.mode==aeos::Mode::Automatic&&positions.size()>5) {
            std::map<QString,aeos::Metrics> baseline;
            for(const auto &m:trace) baseline[m.positionId]=m.metrics;
            std::set<QString> selected;
            auto sorted=positions;
            std::stable_sort(sorted.begin(),sorted.end(),[&](const auto &a,const auto &b){return baseline[a.id].minTransmission<baseline[b.id].minTransmission;});
            for(std::size_t i=0;i<3&&i<sorted.size();++i) selected.insert(sorted[i].id);
            const auto high=std::max_element(sorted.begin(),sorted.end(),[&](const auto &a,const auto &b){return baseline[a.id].maxRaw<baseline[b.id].maxRaw;});
            selected.insert(high->id);
            auto margin=[&](const aeos::Position &p){const auto &m=baseline[p.id];return std::min({m.predictedCtSnrLower/profile.minSnr,m.predictedCtCnrLower/profile.minCnr,
                m.predictedContrastLower/profile.minContrast,m.resolutionUmUpper>0?profile.maxResolutionUm/m.resolutionUmUpper:0.});};
            std::stable_sort(sorted.begin(),sorted.end(),[&](const auto &a,const auto &b){return margin(a)<margin(b);});
            for(const auto &p:sorted)if(!selected.contains(p.id)){selected.insert(p.id);break;}
            searchPositions.clear();
            for(const auto &p:positions) if(selected.contains(p.id)) searchPositions.push_back(p);
        }
        auto callback=[&](double u,double i,const QString &id)->std::optional<aeos::Metrics> {
            check();
            auto it=std::find_if(positions.begin(),positions.end(),[&](const auto &p){return p.id==id;});
            if(it==positions.end()) return {};
            if(request.mode==aeos::Mode::Automatic)for(auto m=trace.rbegin();m!=trace.rend();++m)
                if(m->positionId==id&&m->regions.version==it->regions.version&&m->regions.frameEpoch==it->regions.frameEpoch&&
                    std::abs(m->metrics.voltageKv-u)<=profile.voltageToleranceKv&&std::abs(m->metrics.currentMicroAmp-i)<=profile.currentToleranceMicroAmp)return m->metrics;
            if(request.mode==aeos::Mode::SemiAutomatic&&id!=currentPositionId) {
                for(auto m=trace.rbegin();m!=trace.rend();++m)
                    if(m->positionId==id&&std::abs(m->metrics.voltageKv-u)<=profile.voltageToleranceKv&&m->regions.version==it->regions.version) {
                        if(std::abs(m->metrics.currentMicroAmp-i)<=profile.currentToleranceMicroAmp) return m->metrics;
                        return aeos::predictAtCurrent(m->metrics,i,profile);
                    }
                return {}; // no invented cross-voltage measurement for an unvisited manual position
            }
            return measure(u,i,*it,request.mode==aeos::Mode::Automatic);
        };
        auto result=aeos::search(profile,requestSearch,searchPositions,callback,[&]{return cancelFlag.load();},
            [&](int p,const QString &m){state(aeos::State::Searching,m,20+p*6/10);},trace);
        if(result.state==aeos::State::Cancelled) throw SessionError(aeos::State::Cancelled,QStringLiteral("用户取消"));
        auto verify=[&](aeos::Candidate &c)->bool {
            measurementPurpose=QStringLiteral("verification");
            c.verifiedPositions.clear();bool all=true;
            for(auto &p:positions)p.verified=false; // no old candidate's flags survive a deadline break
            if(request.mode==aeos::Mode::Automatic){const double now=actualAngle().value_or(0);
                std::stable_sort(positions.begin(),positions.end(),[&](const auto &a,const auto &b){return now>180?a.actualAngleDeg.value_or(0)>b.actualAngleDeg.value_or(0):a.actualAngleDeg.value_or(0)<b.actualAngleDeg.value_or(0);});}
            for(auto &p:positions) {
                check();
                if(SteadyClock::now()>=deadline) {all=false;break;}
                if(request.mode==aeos::Mode::SemiAutomatic&&p.id!=currentPositionId) {
                    p.verified=evidencePass(p,c);
                } else {
                    const auto m=measure(c.voltageKv,c.currentMicroAmp,p,request.mode==aeos::Mode::Automatic);
                    p.verified=m.measurable&&m.qualityPassed;
                }
                if(p.verified) c.verifiedPositions.push_back(p.id);else all=false;
            }
            c.verified=all;return all;
        };
        if(result.recommended) {
            bool passResult=verify(*result.recommended);
            // A newly limiting scout position participates in a second joint search.
            // This is bounded by the original deadline and keeps final coverage reserved.
            if(!passResult&&request.mode==aeos::Mode::Automatic&&SteadyClock::now()+reserve<deadline) {
                state(aeos::State::Searching,QStringLiteral("复核发现新限制，扩大约束位置重新搜索"),80);
                auto retry=request;retry.budget=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-SteadyClock::now()-reserve);
                measurementPurpose=QStringLiteral("search");
                result=aeos::search(profile,retry,positions,callback,[&]{return cancelFlag.load();},
                    [&](int p,const QString &m){state(aeos::State::Searching,m,80+p/10);},trace);
                if(result.state==aeos::State::Cancelled || cancelFlag.load())
                    throw SessionError(aeos::State::Cancelled,QStringLiteral("用户取消"));
                if(result.recommended)passResult=verify(*result.recommended);
            }
            if(!result.recommended)throw SessionError(aeos::State::Indeterminate,QStringLiteral("扩大位置约束后未得到合格候选"));
            result.state=passResult?aeos::State::Completed:aeos::State::NeedsReview;
            if(request.mode==aeos::Mode::Automatic&&!passResult) {
                result.state=aeos::State::Indeterminate;
                result.reason=QStringLiteral("完整预扫描发现新限制或复核预算不足；候选未通过，不允许应用，请增加预算重新搜索");
            }
            const auto recommendedPositions=positions;
            if(result.minimumVoltage) {
                if(result.minimumVoltage->voltageKv==result.recommended->voltageKv&&
                   result.minimumVoltage->currentMicroAmp==result.recommended->currentMicroAmp) result.minimumVoltage=result.recommended;
                else if(!verify(*result.minimumVoltage)) {result.minimumVoltage.reset();result.voltageProof=aeos::Proof::NotEstablished;}
            }
            positions=recommendedPositions;
            if(!passResult) {result.powerProof=aeos::Proof::NotEstablished;result.voltageProof=aeos::Proof::NotEstablished;}
            if(request.search==aeos::Search::Quick) {
                if(passResult) result.powerProof=aeos::Proof::LowestVerified;
                if(result.minimumVoltage) result.voltageProof=aeos::Proof::LowestVerified;
            }
        }
        const auto old=snapshot().result;
        result.sessionId=view.sessionId;result.reportDirectory=old.reportDirectory;result.evidenceRuns=old.evidenceRuns;
        result.positions=positions;result.measurements=trace;
        result.mode=request.mode;result.search=request.search;result.budgetMs=request.budget.count();
        result.elapsedMs=std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now()-started).count();
        result.scope=request.mode==aeos::Mode::Automatic?QStringLiteral("自动预扫描的已验证角度与区域；不代表所有正式投影"):
            QStringLiteral("用户指定最不利位置和 ROI；不代表系统识别了全周最不利角度");
        {std::lock_guard<std::mutex> lock(mutex);view.result=result;view.positions=positions;}
        safeStop();release();finishStore(result.state,result.reason);
        state(result.state,result.reason,100);
    }
    template<class F> CommandResult launch(F fn,bool cleanupOnly=false,
        std::function<CommandResult(const aeos::Snapshot &)> validate={}) {
        const auto launchGeneration=cancelGeneration.load();
        if (!cleanupOnly) {
            const auto access = requireEngineerAccess("launch");
            if (!access.ok()) return access;
        }
        // Never block a worker callback behind a launcher joining that worker.
        std::unique_lock<std::mutex> launchLock(launchMutex,std::defer_lock);
        if(cleanupOnly) launchLock.lock();
        else if(!launchLock.try_lock()) return rejected(QStringLiteral("AEOS 操作正在启动"));
        {
            std::lock_guard<std::mutex> lock(mutex);
            if(view.working || executingThread==std::this_thread::get_id())
                return rejected(QStringLiteral("AEOS 操作正在执行"));
        }
        if(worker.joinable()) worker.join();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if(cleanupOnly) {
                if(!leaseId.load() || !cancelFlag.load()) return CommandResult::success();
            } else {
                if(launchGeneration!=cancelGeneration.load() || (cancelFlag.load() && leaseId.load()))
                    return rejected(QStringLiteral("AEOS 已取消或正在安全停止"));
                if(validate) {
                    const auto result=validate(view);
                    if(!result.ok()) return result;
                }
                cancelFlag=false;
                cancelReason.clear();
                view.parametersApplied=false;
            }
            view.working=true;
        }
        worker=std::thread([this,cleanupOnly,fn=std::move(fn)]() mutable {
            {std::lock_guard<std::mutex> lock(mutex);executingThread=std::this_thread::get_id();}
            try {
                if (!cleanupOnly && cancelFlag.load()) throw SessionError(aeos::State::Cancelled,QStringLiteral("用户取消"));
                if (!cleanupOnly && !hasEngineerAccess()) {
                    throw SessionError(aeos::State::Cancelled,
                        QStringLiteral("会话已锁定或权限已变更，曝光寻优已安全取消"));
                }
                fn();
                // Publish idle atomically with the cancellation decision. A cancel
                // at Ready must either be drained here or start a new cleanup job.
                for(;;){QString reason;{
                    std::lock_guard<std::mutex> lock(mutex);
                    if(!cancelFlag.load()||!leaseId.load()){view.working=false;break;}
                    reason=cancelReason.isEmpty()?QStringLiteral("用户取消"):cancelReason;
                }settleCancellation(reason);}
            }
            catch(const std::exception &e) {
                auto status=aeos::State::Fault;
                if(const auto *s=dynamic_cast<const SessionError *>(&e)) status=s->state;
                fail(status,QString::fromUtf8(e.what()));
            }
            catch(...) {fail(aeos::State::Fault,QStringLiteral("AEOS 未知异常，已执行安全停止"));}
            {std::lock_guard<std::mutex> lock(mutex);view.working=false;applyPendingRootLocked();}
            cv.notify_all();notify();
            {std::lock_guard<std::mutex> lock(mutex);executingThread={};}
        });launchLock.unlock();notify();return CommandResult::accepted();
    }
};

AutoExposureSession::AutoExposureSession(DeviceManager &d,CalibrationCatalog &c,AlarmAuditService &a,std::filesystem::path r)
    :impl_(std::make_unique<Impl>(d,c,a,std::move(r))){}
AutoExposureSession::~AutoExposureSession()=default;
aeos::Snapshot AutoExposureSession::snapshot() const{return impl_->snapshot();}
bool AutoExposureSession::active() const{return impl_->active();}
CommandResult AutoExposureSession::prepare(const aeos::Request &r,bool append) {
    return impl_->launch([this,r,append] {
        auto &s=*impl_;const auto previous=s.snapshot();
        if(append) {
            if(!terminal(previous.state)||previous.positions.empty()||r.mode!=aeos::Mode::SemiAutomatic||
                r.profileId!=s.request.profileId) throw SessionError(aeos::State::NeedsRegions,QStringLiteral("只能向同一半自动工艺会话追加位置"));
            const auto p=s.catalog.autoExposureProfile(r.profileId);
            if(!p||p->digest!=s.profile.digest||!s.configurationMatches())
                throw SessionError(aeos::State::NeedsRegions,QStringLiteral("档案或几何已变化，旧位置证据不能追加使用"));
            s.requireEvidenceContext();
        } else {
            if(s.leaseId.load()) {s.safeStop();s.release();}
            if(s.storeOpen) s.finishStore(aeos::State::Cancelled,QStringLiteral("已重新准备"));
            s.trace.clear();s.references.clear();s.positionMotion.clear();s.currentPositionId.clear();s.pass=0;s.motionUsed=false;s.lastDetectorRevision=0;
            std::lock_guard<std::mutex> lock(s.mutex);
            if(s.pendingRoot.has_value()) {s.root=std::move(*s.pendingRoot);s.pendingRoot.reset();}
            const bool working=s.view.working;s.view={};s.view.working=working;
            s.view.sessionId="aeos-"+QUuid::createUuid().toString(QUuid::WithoutBraces);
        }
        s.state(aeos::State::Preparing,QStringLiteral("检查档案、设备与受控试曝光"));
        if(append)s.currentPositionId.clear(); // a new manually positioned scene gets its own frozen context
        s.preflight(r);
        {std::lock_guard<std::mutex> lock(s.mutex);s.view.result.sessionId=s.view.sessionId;s.view.result.profileId=s.profile.id;
            s.view.request=r;
            s.view.result.mode=r.mode;s.view.result.search=r.search;s.view.result.budgetMs=r.budget.count();
            s.view.result.profileDigest=s.profile.digest;s.view.result.simulationOnly=s.profile.simulationOnly;}
        s.prepareFrame(append);
    });
}
CommandResult AutoExposureSession::setRegions(aeos::Regions r) {
    if (const auto access = impl_->requireEngineerAccess("setRegions"); !access.ok()) return access;
    auto &s=*impl_;
    std::unique_lock<std::mutex> launchLock(s.launchMutex,std::try_to_lock);
    if(!launchLock) return rejected(QStringLiteral("AEOS 操作正在启动"));
    std::unique_lock<std::mutex> lock(s.mutex);
    const auto &v=s.view;
    if(v.working||s.cancelFlag.load()||v.positions.empty()||v.state!=aeos::State::Ready||!v.referenceFrame) return rejected(QStringLiteral("请先冻结准备参考帧"));
    if(r.frameEpoch!=v.referenceFrame->identity.acquisitionEpoch) return rejected(QStringLiteral("ROI 来自过期参考帧"));
    const auto err=aeos::validateRegions(r,v.referenceFrame->width,v.referenceFrame->height,s.profile);
    if(!err.isEmpty()) return rejected(err);
    s.invalidateCandidatesLocked();
    {auto &p=s.view.positions.back();r.version=++s.regionVersion;
        p.regions=r;p.verified=false;s.view.suggestedRegions=r;s.view.result.recommended.reset();s.view.result.minimumVoltage.reset();
        s.view.result.powerProof=s.view.result.voltageProof=aeos::Proof::NotEstablished;s.view.result.positions=s.view.positions;}
    lock.unlock();launchLock.unlock();
    s.notify();return CommandResult::success();
}
CommandResult AutoExposureSession::movePreparation(double angle) {
    return impl_->launch([this,angle] {auto &s=*impl_;s.state(aeos::State::Preparing,QStringLiteral("用户请求调角，关束后定位"));s.moveTo(angle);s.prepareFrame(false);},false,[this](const aeos::Snapshot &v) {
        if(v.state!=aeos::State::Ready) return rejected(QStringLiteral("仅准备态允许用户请求定位"));
        return CommandResult::success();
    });
}
CommandResult AutoExposureSession::start() {
    return impl_->launch([this]{impl_->requireEvidenceContext();impl_->optimize();},false,[this](const aeos::Snapshot &v) {
        if(v.state!=aeos::State::Ready||v.positions.empty()) return rejected(QStringLiteral("请先准备位置与 ROI"));
        if(impl_->request.mode==aeos::Mode::SemiAutomatic) {
            if(!v.referenceFrame) return rejected(QStringLiteral("缺少准备参考帧"));
            const auto e=aeos::validateRegions(v.positions.back().regions,v.referenceFrame->width,v.referenceFrame->height,impl_->profile);
            if(!e.isEmpty()) return rejected(e);
        }
        return CommandResult::success();
    });
}
CommandResult AutoExposureSession::refreshPreparation() {
    return impl_->launch([this]{impl_->state(aeos::State::Preparing,QStringLiteral("重新冻结参考帧"));impl_->prepareFrame(false);},false,[this](const aeos::Snapshot &v) {
        if(v.state!=aeos::State::Ready) return rejected(QStringLiteral("仅准备态可重新取帧"));
        return CommandResult::success();
    });
}
CommandResult AutoExposureSession::verifyPosition(const QString &id,bool confirmed) {
    return impl_->launch([this,id] {
        auto &s=*impl_;auto v=s.snapshot();auto it=std::find_if(v.positions.begin(),v.positions.end(),[&](const auto &p){return p.id==id;});
        if(it==v.positions.end()) throw SessionError(aeos::State::NeedsReview,QStringLiteral("验证位置不存在"));
        s.requireEvidenceContext();s.currentPositionId=id;s.acquire();s.state(aeos::State::Searching,QStringLiteral("人工指定位置复核"));
        s.measurementPurpose=QStringLiteral("manual-review");
        const auto c=*v.result.recommended;const auto m=s.measure(c.voltageKv,c.currentMicroAmp,*it,false);
        (void)m;
        for(auto &p:v.positions)p.verified=s.evidencePass(p,c);
        bool all=std::all_of(v.positions.begin(),v.positions.end(),[](const auto &p){return p.verified;});
        v.result.recommended->verified=all;v.result.recommended->verifiedPositions.clear();
        v.result.powerProof=all?aeos::Proof::LowestVerified:aeos::Proof::NotEstablished;
        for(const auto &p:v.positions) if(p.verified) v.result.recommended->verifiedPositions.push_back(p.id);
        v.result.state=all?aeos::State::Completed:aeos::State::NeedsReview;v.result.positions=v.positions;v.result.measurements=s.trace;
        v.result.reason=all?QStringLiteral("全部用户指定位置已按推荐参数复核"):QStringLiteral("仍有位置未通过或待复核，禁止应用");
        {std::lock_guard<std::mutex> lock(s.mutex);
            v.result.reportDirectory=s.view.result.reportDirectory;v.result.evidenceRuns=s.view.result.evidenceRuns;
            s.view.positions=v.positions;s.view.result=v.result;}
        s.safeStop();s.release();s.finishStore(v.result.state,v.result.reason);s.state(v.result.state,v.result.reason);
    },false,[this,confirmed](const aeos::Snapshot &v) {
        if(!confirmed||!v.result.recommended||
            (v.state!=aeos::State::NeedsReview&&v.state!=aeos::State::Completed)||impl_->request.mode!=aeos::Mode::SemiAutomatic)
            return rejected(QStringLiteral("请人工确认已回到目标位置，并已有候选参数"));
        return CommandResult::success();
    });
}
CommandResult AutoExposureSession::applyRecommendation(bool confirmed) {
    return impl_->launch([this] {
        auto &s=*impl_;const auto result=s.snapshot().result;const auto generation=s.pairGeneration;
        const auto p=s.catalog.autoExposureProfile(s.profile.id);
        auto *active=s.devices.activeDetector();
        if(!active || !result.recommended) throw SessionError(aeos::State::Unavailable,QStringLiteral("探测器或候选参数不可用"));
        const auto detector=active->snapshot();
        if(!p||p->digest!=s.profile.digest||generation!=s.devices.pairGeneration()||!s.configurationMatches()||!s.sceneMatches(s.currentPositionId)||
            !detector.contextRevision||detector.contextRevision!=s.lastDetectorRevision||detector.activeConfig.modeId!=s.profile.detectorModeId||
            std::abs(detector.activeConfig.rateHz-s.profile.rateHz)>1e-6)
            throw SessionError(aeos::State::NeedsRegions,QStringLiteral("设备或档案已变化，请重新寻优"));
        s.preflight(s.request);s.acquire();s.safeStop();s.check();
        auto *source=s.devices.activeSource();
        if(!source) throw SessionError(aeos::State::Unavailable,QStringLiteral("射线源不可用"));
        const auto c=*result.recommended;require(source->configure(c.voltageKv,c.currentMicroAmp,s.command("S300")));
        s.safeStop();s.check();s.release();
        s.alarms.recordAudit(s.devices.currentRole(),"AEOS","S300",s.view.sessionId.toStdString(),0,"applyRecommendation",
            "kV="+std::to_string(c.voltageKv)+",uA="+std::to_string(c.currentMicroAmp),true);
        {std::lock_guard<std::mutex> lock(s.mutex);s.view.parametersApplied=true;}
        s.state(aeos::State::Completed,QStringLiteral("推荐源参数已安全应用，未启动正式扫描"));
    },false,[this,confirmed](const aeos::Snapshot &v) {
        if(!confirmed||v.state!=aeos::State::Completed||!v.result.recommended||!v.result.recommended->verified)
            return rejected(QStringLiteral("仅可应用已完成全部范围复核且用户确认工件未改变的结果"));
        return CommandResult::success();
    });
}
void AutoExposureSession::cancel(const QString &reason) {
    auto &s=*impl_;bool cleanup=false,onWorker=false;
    {std::lock_guard<std::mutex> lock(s.mutex);++s.cancelGeneration;s.cancelReason=reason;s.cancelFlag=true;
        cleanup=!s.view.working&&s.leaseId.load();onWorker=s.executingThread==std::this_thread::get_id();
        if(cleanup&&onWorker)s.view.working=true;}
    if(cleanup&&onWorker) {
        // State callbacks may cancel on the worker. Never join the calling thread.
        try{s.settleCancellation(reason);}catch(const std::exception &e){s.fail(aeos::State::Fault,QString::fromUtf8(e.what()));}
        catch(...){s.fail(aeos::State::Fault,QStringLiteral("取消收束发生未知异常"));}
        {std::lock_guard<std::mutex> lock(s.mutex);s.view.working=false;s.applyPendingRootLocked();}
        s.cv.notify_all();s.notify();
    }else if(cleanup) {
        s.launch([this,reason]{impl_->settleCancellation(reason);},true);
    }
}
bool AutoExposureSession::waitUntilStopped(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(impl_->mutex);return impl_->cv.wait_for(lock,timeout,[&]{return !impl_->view.working&&impl_->leaseId.load()==0;});
}
void AutoExposureSession::setOnChanged(std::function<void()> cb){std::lock_guard<std::mutex> lock(impl_->mutex);impl_->changed=std::move(cb);}
void AutoExposureSession::setProjectRoot(std::filesystem::path p){std::lock_guard<std::mutex> lock(impl_->mutex);if(!impl_->view.working&&!impl_->leaseId.load()){impl_->root=std::move(p);impl_->pendingRoot.reset();}else{impl_->pendingRoot=std::move(p);}}
void AutoExposureSession::setWriteFailureForTest(bool f){impl_->injectWriteFailure=f;}
} // namespace ct::acq
