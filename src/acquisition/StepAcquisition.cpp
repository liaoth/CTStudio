#include "AcquisitionServiceInternal.h"
#include "StepFramePump.h"
#include "Logging.h"

namespace ct::acq {
CommandResult AcquisitionService::Impl::indexTable(IMotionController *mot,const ScanRecipe &r,double requested,
                         std::optional<double> previous,CommandRequest req) {
    const auto snapshot=mot->snapshot();
    const auto *axis=snapshot.axis(AxisId::TR);
    const double speed=std::min({40.0,r.continuousAngularVelDegPerSec,mot->axisConfig(AxisId::TR).maxVelocity});
    if(!axis || axis->quality!=DataQuality::Fresh || !std::isfinite(requested) ||
       !std::isfinite(speed) || speed<0.01 ||
       ((snapshot.szDzCoupled || snapshot.szDzCouplingOwned) &&
        !canRotateLinked(r,snapshot)))
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::NotReady,"TR","index","转台反馈、速度或同步状态异常"));
    // Align to the nearest start. Subsequent steps follow the signed recipe,
    // correcting encoder error without introducing an extra turn near zero.
    double delta=std::remainder(requested-axis->position,360.0);
    if(previous) {
        double travel=requested-*previous;
        if(!r.explicitAnglesDeg.empty()) {
            travel=std::fmod(travel,360.0);
            if(travel*r.rotationDirection<0) travel+=r.rotationDirection<0?-360:360;
        }
        delta=travel+std::remainder(*previous-axis->position,360.0);
    }
    if(!std::isfinite(delta) || std::abs(delta)>720)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument,"TR","index","转台步距无效"));
    if(abortRequested.load()) return CommandResult::canceled("TR","index",req.commandId);
    req.timeout=std::chrono::milliseconds(static_cast<qint64>(10000+std::abs(delta)/speed*1500));
    if (!req.isCanceled) req.isCanceled=[this]{return abortRequested.load();};
    if(std::abs(delta)<1e-7) return CommandResult::success(req.commandId);
    return mot->moveRelative(AxisId::TR,delta,speed,req);
}

// 8.4: Area Step-and-Shoot CT (with discardFrames & safe boundary Pause/Resume)
// -----------------------------------------------------------------------
ErrorInfo AcquisitionService::Impl::runAreaStepCt(const ScanRecipe &r, const std::string &runId,
                        const DeviceLease &lease, IXRaySource *src,
                        IDetector *det, IMotionController *mot,
                        QueuedStore &store, RunCounts &counts) {
    const auto start = mot->snapshot();
    const auto initialSource = src->snapshot();
    const auto initialDetector = det->snapshot();
    if (auto e = validateAreaTrajectory(r,start,*mot,&initialSource,&initialDetector); !e.ok()) return e;
    std::vector<double> angles;
    if (!r.explicitAnglesDeg.empty()) {
        angles = r.explicitAnglesDeg;
    } else {
        const std::uint32_t n = std::max<std::uint32_t>(1, r.projectionCount);
        angles.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) angles.push_back(projectionAngleDeg(r,i));
    }

    const std::uint32_t framesPerProj = std::max<std::uint32_t>(1, r.framesPerProjection);
    DetectorConfigureParams cfg;
    CommandRequest dreq{devices.nextCommandId(), "D4343", runId, lease};
    if (auto e = prepareAreaDetector(r,det,dreq,cfg); !e.ok()) return e;
    std::optional<StepFramePump> pump;
    const auto interrupted = [&] { return abortRequested.load() || (pump && pump->failed()); };
    const auto checkFlow = [&]() -> ErrorInfo {
        if (pump && pump->failed()) return pump->error();
        if (auto e = devices.verifyLeaseActive(lease,true); !e.ok()) return e;
        return pump && r.keepXRayOnBetweenSteps ? verifyLiveXRayGate(src) : devices.checkRuntimeSafetyGate();
    };
    logging::info("acq.step","Free-running mode={} rate={} views={} discard={} samples={} holdBeam={}",
                  cfg.modeId,cfg.rateHz,angles.size(),r.discardFrames,framesPerProj,r.keepXRayOnBetweenSteps);
    for (std::size_t idx = 0; idx < angles.size(); ++idx) {
        if (abortRequested.load()) break;
        if (auto e = checkFlow(); !e.ok()) return e;
        if (idx) {
            // Check the previous position before issuing any new movement, including after pause.
            if (auto e = verifyStepPosition(r,start,mot->snapshot(),*mot,idx-1,angles[idx-1]); !e.ok()) return e;
        }
        CommandRequest mreq{devices.nextCommandId(),"TR",runId,lease};
        mreq.isCanceled = interrupted;
        // TX and linked motion still require confirmed beam-off on physical or mixed rigs.
        const auto motionPermitted = [&] {
            const auto state = src->snapshot();
            if (!pump || !r.keepXRayOnBetweenSteps) return state.confirmedXRayOff();
            return simulatedStepHold(r,mot->snapshot(),state,det->snapshot());
        };
        if ((!pump || !r.keepXRayOnBetweenSteps || start.verifiedSzDzLink() ||
             r.scanPattern == CtScanPattern::TxOffset) && !motionPermitted())
            return ErrorInfo::make(ErrorCategory::Interlock,"SOURCE","index","X-ray off not confirmed");
        if (isLinkedStep(r) && idx > 0) {
            const auto speed = r.trajectory.liftSpeedMmPerSec;
            CommandRequest lift{devices.nextCommandId(),"SZ",runId,lease};
            lift.isCanceled = interrupted;
            lift.timeout = std::chrono::milliseconds(static_cast<qint64>(
                10000+1500*std::abs(projectionLiftMm(r,1))/speed));
            const auto target = start.axis(AxisId::SZ)->position+projectionLiftMm(r,idx);
            if (auto mv = mot->moveAbsolute(AxisId::SZ,target,speed,lift); !mv.ok())
                return pump && pump->failed() ? pump->error() : mv.error;
            if (auto e = checkFlow(); !e.ok()) return e;
            if (!motionPermitted()) return ErrorInfo::make(ErrorCategory::Interlock,"SOURCE","lift","Source policy changed");
        }
        // Move TR to target angle & wait exact recipe settleTimeMs (interruptible by abort)
        if (const auto mv = indexTable(mot,r,angles[idx],idx?std::optional<double>(angles[idx-1]):std::nullopt,mreq);
            !mv.ok())
            return pump && pump->failed() ? pump->error() : mv.error;
        const auto verify = [&](const MotionSnapshot &sample) {
            return verifyStepPosition(r,start,sample,*mot,idx,angles[idx]);
        };
        const auto settled = SteadyClock::now() + std::chrono::milliseconds(r.settleTimeMs);
        for (;;) {
            if (abortRequested.load()) return {};
            if (auto e = checkFlow(); !e.ok()) return e;
            if (auto e = verify(mot->snapshot()); !e.ok()) return e;
            if (SteadyClock::now() >= settled) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        // Align the first view with the beam off. A pause ends the segment.
        if (!pump || !r.keepXRayOnBetweenSteps) {
            CommandRequest sreq{devices.nextCommandId(),toString(pairSource(r.pair)),runId,lease};
            if (auto e = requestBeamOnGuarded(src,lease,sreq); !e.ok()) return e;
        }
        if (abortRequested.load()) break;
        if (auto e = verifyLiveXRayGate(src); !e.ok()) return e;
        if (!pump) {
            const auto epoch = devices.allocateNextAcquisitionEpoch();
            if (abortRequested.load()) break;
            if (auto sr = det->start(epoch,dreq); !sr.ok()) return sr.error;
            pump.emplace(r,epoch,computeAreaPollTimeoutMs(cfg.rateHz),abortRequested,[&,epoch](std::optional<ImageFrame> &frame) {
                if (r.keepXRayOnBetweenSteps) {
                    if (auto e = verifyLiveXRayGate(src,false); !e.ok()) return e;
                }
                return readAreaFrame(det,cfg.modeId,epoch,std::chrono::milliseconds(15),frame);
            });
        }
        if (auto e = verify(mot->snapshot()); !e.ok()) return e;
        pump->arm(r.discardFrames,framesPerProj);
        for (std::uint32_t selected = 0; selected < framesPerProj;) {
            auto frame = pump->poll();
            if (abortRequested.load()) return {};
            if (pump->failed()) return pump->error();
            if (auto e = verifyLiveXRayGate(src); !e.ok()) return e;
            const auto sample = mot->snapshot();
            if (auto e = verify(sample); !e.ok()) return e;
            if (!frame) continue; // Recheck pose and beam even during the discard interval.
            ++selected;
            frame->timing.feedbackMonotonic = sample.updatedAt;
            const auto read = [&](AxisId id) -> std::optional<double> {
                const auto *a = sample.axis(id);
                if (a && a->quality==DataQuality::Fresh && std::isfinite(a->position)) return a->position;
                return std::nullopt;
            };
            frame->association.actualTxMm = read(AxisId::TX);
            frame->association.actualSzMm = read(AxisId::SZ);
            frame->association.actualDzMm = read(AxisId::DZ);
            frame->association.actualAngleDeg = sample.axis(AxisId::TR)->position;
            frame->association.kind = AssociationKind::StepSettledEncoder;
            frame->association.trusted = true;
            if (auto e = applyAreaRecipeRoi(*frame,r.areaRoi); !e.ok()) return e;
            if (auto e = persistAreaProjection(r,runId,*frame,src->snapshot(),store,counts); !e.ok()) return e;
        }
        if (abortRequested.load()) break;
        if (pump->failed()) return pump->error();
        if (idx + 1 == angles.size()) break;
        if (!r.keepXRayOnBetweenSteps) {
            if (auto off = src->requestXRayOff(devices.nextCommandId()); !off.ok()) return off.error;
        }
        if (const auto ce = store.flushAndCommitChunk(); !ce.ok()) return ce;
        counts.persistedSamples = store.committedSampleCount();

        {
            std::lock_guard<std::mutex> lock(mutex);
            if (currentRun) currentRun->counts = counts;
        }
        notifyUi();

        // Section 7.1 / T14: Safe boundary Pause check!
        if (store.needsPause()) {
            resumeBytes=store.previousBytes;cachePaused=true;pauseRequested=true;
            alarms.raiseAlarm(AlarmSeverity::Warning,"Capture",runId,0,0,"缓存即将耗尽，降至 70% 后可手动继续");
        }
        if (pauseRequested.load()) {
            pump.reset();
            if (r.keepXRayOnBetweenSteps) {
                if (auto off = src->requestXRayOff(devices.nextCommandId()); !off.ok()) return off.error;
            }
            if (auto st = det->stop(devices.nextCommandId()); !st.ok()) return st.error;
            if (det->snapshot().acquiring)
                return ErrorInfo::make(ErrorCategory::Interlock,"D4343","pause","探测器未停止");
            if (const auto st = mot->stopAll(false); !st.ok()) return st.error;
            if(!src->snapshot().confirmedXRayOff() || !mot->snapshot().allAxesStopped())
                return ErrorInfo::make(ErrorCategory::Interlock,"Capture","pause","暂停时未能确认关束及停轴");
            if (const auto evErr = store.recordEvent(
                    "RunPaused",
                    "Paused safely after projection " + std::to_string(idx + 1));
                !evErr.ok()) {
                return evErr;
            }
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (currentRun) currentRun->state = RunState::Paused;
                if (auto cb = onStateChanged) {
                    lock.unlock();
                    cb();
                    lock.lock();
                }
                pauseCv.wait(lock, [this]() {
                    return !pauseRequested.load() || abortRequested.load();
                });
                if (abortRequested.load()) break;
                if (currentRun) currentRun->state = RunState::Running;
            }
            // Re-verify active lease, switch generation & pre-flight safety before resuming!
            if (const auto leaseErr = devices.verifyLeaseActive(lease, /*requireXRay=*/true); !leaseErr.ok()) {
                return abortRequested.load() ? ErrorInfo::none() : leaseErr;
            }
            if (const auto g = devices.checkRuntimeSafetyGate(); !g.ok()) {
                return abortRequested.load() ? ErrorInfo::none() : g;
            }
            if (auto e = verify(mot->snapshot()); !e.ok()) return e;
            const auto pausedDetector = det->snapshot();
            if (pausedDetector.selectedModeId != cfg.modeId || pausedDetector.acquiring ||
                pausedDetector.activeConfig.enableOffsetCorr != cfg.enableOffsetCorr ||
                pausedDetector.activeConfig.enableGainCorr != cfg.enableGainCorr ||
                pausedDetector.activeConfig.enableDefectCorr != cfg.enableDefectCorr)
                return ErrorInfo::make(ErrorCategory::NotReady,"D4343","resume","探测器模式或校正状态在暂停期间发生变化");
            dreq.commandId = devices.nextCommandId();
            if (auto e = prepareAreaDetector(r,det,dreq,cfg); !e.ok()) return e;
            if (auto e = store.recordEvent("RunResumed","Re-verified pose, detector and safety"); !e.ok()) return e;
        }
    }
    // The final flush runs after the coordinated stop so a slow disk cannot extend exposure.
    return pump ? pump->error() : ErrorInfo::none();
}

// -----------------------------------------------------------------------
} // namespace ct::acq
