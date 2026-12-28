#include "AcquisitionServiceInternal.h"
#include "ContinuousTrajectory.h"
#include "ContinuousLeadIn.h"
#include "Logging.h"

namespace ct::acq {
namespace {
ErrorInfo flightError(const char *detail, ErrorCategory category = ErrorCategory::Protocol) {
    return ErrorInfo::make(category,"D4343","FreeRunningCT",detail);
}

// Encoder runs additionally require exactly one hardware trigger per projection.
ErrorInfo reconcile(QueuedStore &store, RunCounts &counts) {
    if (const auto e = store.flushAndCommitChunk(); !e.ok()) return e;
    counts.persistedSamples = store.committedSampleCount();
    if ((counts.hardwareTriggers && *counts.hardwareTriggers != counts.plannedSamples) ||
        counts.receivedSamples != counts.plannedSamples || counts.persistedSamples != counts.plannedSamples)
        return ErrorInfo::make(ErrorCategory::HardwareFault,"D4343","ContinuousCtReconcile",
                               "Continuous CT trigger, receive or storage count mismatch.");
    return {};
}
}

void AcquisitionService::configureFreeRunning(ScanRecipe &r) const {
    const auto *det=impl_->devices.detector(DetectorId::D4343);
    configureFlight(r,det ? det->snapshot() : DetectorSnapshot{},impl_->flightCalibrations);
}

ErrorInfo AcquisitionService::Impl::runAreaContinuousCt(const ScanRecipe &r, const std::string &runId,
                              const DeviceLease &lease, IXRaySource *src,
                              IDetector *det, IMotionController *mot,
                              QueuedStore &store, RunCounts &counts) {
    if (r.freeRunningTiming)
        return runFreeRunningCt(r,runId,lease,src,det,mot,store,counts);
    const std::uint32_t nProj = std::max<std::uint32_t>(1, r.projectionCount);
    TrContinuousTriggerPlan plan;
    plan.startAngleDeg = r.startAngleDeg - r.rotationDirection*continuousLeadDeg;
    plan.validStartAngleDeg = r.startAngleDeg;
    plan.validEndAngleDeg = r.startAngleDeg + r.rotationDirection*r.scanSpanDeg;
    plan.stopAngleDeg = plan.validEndAngleDeg + r.rotationDirection*2.0;
    plan.projectionCount = nProj;
    plan.angularVelocityDegPerSec =
        std::min({40.0,r.continuousAngularVelDegPerSec,mot->axisConfig(AxisId::TR).maxVelocity});

    CommandRequest mreq{devices.nextCommandId(), "TR", runId, lease};
    if (const auto pr = mot->prepareTrContinuousScan(plan, mreq); !pr.ok())
        return pr.error;

    CommandRequest dreq{devices.nextCommandId(), "D4343", runId, lease};
    DetectorConfigureParams dcfg;
    if (const auto e = prepareAreaDetector(r,det,dreq,dcfg); !e.ok()) return e;

    CommandRequest sreq{devices.nextCommandId(),
                        toString(pairSource(r.pair)), runId, lease};
    if (const auto onErr = requestBeamOnGuarded(src, lease, sreq); !onErr.ok()) return onErr;
    if (abortRequested.load()) return ErrorInfo::none();
    if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

    const auto epoch = devices.allocateNextAcquisitionEpoch();
    if (abortRequested.load()) return ErrorInfo::none();
    if (const auto sr = det->start(epoch, dreq); !sr.ok()) return sr.error;

    // P1-12: Run continuous rotation concurrently with lossless frame draining & disk writes!
    std::mutex trigErrMutex;
    ErrorInfo trigErr;
    std::atomic<bool> motionDone{false};
    auto motionFut = std::async(std::launch::async, [&]() -> CommandResult {
        const auto res = mot->startTrContinuousScan(
            [&](std::uint64_t trigId, double angleDeg, double szMm, double dzMm) {
                if (abortRequested.load()) {
                    (void)mot->stopAll(false);
                    return;
                }
                if (const auto g = verifyLiveXRayGate(src, /*triggerEmergencyOnFail=*/false); !g.ok()) {
                    {
                        std::lock_guard<std::mutex> lk(trigErrMutex);
                        if (trigErr.ok()) trigErr = g;
                    }
                    (void)mot->stopAll(false);
                    return;
                }
                const auto tr = det->onHardwareTrigger(trigId, angleDeg, szMm, dzMm);
                if (!tr.ok()) {
                    {
                        std::lock_guard<std::mutex> lk(trigErrMutex);
                        if (trigErr.ok()) trigErr = tr.error;
                    }
                    (void)mot->stopAll(false);
                }
            },
            mreq);
        motionDone.store(true);
        return res;
    });

    const double blurDeg = plan.angularVelocityDegPerSec / std::max(0.1, dcfg.rateHz);
    const int maxIdlePollsAfterMotion =
        std::max(10, computeAreaPollTimeoutMs(dcfg.rateHz) / 50);
    ErrorInfo drainErr;
    int idlePollsAfterMotion = 0;
    while (counts.receivedSamples < counts.plannedSamples) {
        if (abortRequested.load()) {
            (void)mot->stopAll(false);
            break;
        }
        std::optional<ImageFrame> frame;
        drainErr = readAreaFrame(det,dcfg.modeId,epoch,std::chrono::milliseconds(50),frame);
        if (!drainErr.ok()) {
            (void)mot->stopAll(false);
            break;
        }
        if (!frame.has_value()) {
            if (motionDone.load()) {
                if (++idlePollsAfterMotion >= maxIdlePollsAfterMotion) break;
            }
            continue;
        }
        idlePollsAfterMotion = 0;
        if (const auto roiErr = applyAreaRecipeRoi(*frame, r.areaRoi); !roiErr.ok()) {
            drainErr = roiErr;
            (void)mot->stopAll(false);
            break;
        }
        if (!frame->association.trusted || !frame->association.actualAngleDeg.has_value()) {
            drainErr = ErrorInfo::make(
                ErrorCategory::Protocol, "D4343", "AngleAssociation",
                "连续 CT 投影缺少可信实测触发角度关联（Section 6.3/8.5）");
            (void)mot->stopAll(false);
            break;
        }
        frame->association.exposureAngleSpanDeg = blurDeg;
        drainErr = persistAreaProjection(r,runId,*frame,src->snapshot(),store,counts);
        if (!drainErr.ok()) {
            (void)mot->stopAll(false);
            break;
        }
    }

    const auto scanRes = motionFut.get();
    counts.hardwareTriggers = mot->snapshot().emittedTriggerCount;
    if (!drainErr.ok()) return drainErr;
    {
        std::lock_guard<std::mutex> lk(trigErrMutex);
        if (!trigErr.ok()) return trigErr;
    }
    if (abortRequested.load()) return ErrorInfo::none();
    if (!scanRes.ok()) return scanRes.error;

    return reconcile(store,counts);
}

ErrorInfo AcquisitionService::Impl::runFreeRunningCt(
    const ScanRecipe &r, const std::string &runId, const DeviceLease &lease,
    IXRaySource *src, IDetector *det, IMotionController *mot, QueuedStore &store, RunCounts &counts) {
    using namespace std::chrono;
    const auto initial = mot->snapshot();
    if (const auto e = validateFlightDevices(r,initial,src->snapshot(),det->snapshot(),flightCalibrations);
        !e.ok()) return e;
    if (const auto e = validateAreaTrajectory(r,initial,*mot); !e.ok()) return e;

    CommandRequest dreq{devices.nextCommandId(),"D4343",runId,lease};
    DetectorConfigureParams cfg;
    if (const auto e = prepareAreaDetector(r,det,dreq,cfg); !e.ok()) return e;

    const auto epoch = devices.allocateNextAcquisitionEpoch();
    const auto timing = *r.freeRunningTiming;
    const bool physical=!initial.identity.simulated;
    ContinuousFrameStream stream(r,timing,epoch,initial.connectionEpoch,physical);
    const auto plan = ContinuousLeadIn::plan(r,initial,*mot);
    const auto &flight = plan.scan;
    const auto timeout = milliseconds(computeAreaPollTimeoutMs(cfg.rateHz));
    const auto maxGap = nanoseconds(timing.maxGapNs);
    const bool linked = r.scanPattern == CtScanPattern::Helical || initial.verifiedSzDzLink();
    const auto atTarget = [&](const MotionSnapshot &s, bool finished) {
        if ((physical && !s.lastError.ok()) || !s.allAxesStopped() || areaMotionStatus(s,initial.connectionEpoch,linked) != PoseStatus::Accepted ||
            SteadyClock::now()-s.updatedAt > maxGap || s.encoderTriggerArmed ||
            s.szDzConfirmationRequired || s.szDzCoupled != initial.szDzCoupled ||
            s.szDzCouplingOwned != initial.szDzCouplingOwned) return false;
        for (auto id : {AxisId::TR,AxisId::SZ,AxisId::DZ,AxisId::TX}) {
            const auto *a = s.axis(id);
            const double target = initial.axis(id)->position + ContinuousLeadIn::delta(plan.positioning,id)
                                  + (finished ? ContinuousLeadIn::delta(flight,id) : 0.0);
            if (!a || !a->configured || !a->enabled || !a->homed || !a->inPosition ||
                a->faulted || a->quality != DataQuality::Fresh || a->updatedAt != s.updatedAt ||
                !(std::abs(a->position-target) <= mot->axisConfig(id).inPositionTolerance)) return false;
        }
        return true;
    };
    const auto waitOffTravel = [&](bool finished, auto deadline) -> ErrorInfo {
        while (!abortRequested.load()) {
            if (const auto e = devices.evaluateRuntimeSafetyGate(); !e.ok()) return e;
            if (!src->snapshot().confirmedXRayOff())
                return flightError("Source stop not confirmed during positioning.",ErrorCategory::Interlock);
            const auto s = mot->snapshot();
            if (areaMotionStatus(s,initial.connectionEpoch,linked) != PoseStatus::Accepted ||
                SteadyClock::now()-s.updatedAt > maxGap) return flightError("Motion feedback lost during travel.");
            if (physical && !s.lastError.ok()) return s.lastError;
            if (!s.trajectoryActive) return atTarget(s,finished) ? ErrorInfo{} : flightError("Position mismatch.");
            if (SteadyClock::now() > deadline) return flightError("Motion timeout.",ErrorCategory::Timeout);
            std::this_thread::sleep_for(milliseconds(5));
        }
        return {};
    };
    CommandRequest mreq{devices.nextCommandId(),"MOTION",runId,lease};
    mreq.isCanceled = [this,lease] {
        return abortRequested.load() || !devices.verifyLeaseActive(lease,true).ok();
    };
    if (abortRequested.load()) return {};
    if (!src->snapshot().confirmedXRayOff()) return flightError("Lead-in requires beam off.",ErrorCategory::Interlock);
    if (const auto e = devices.evaluateRuntimeSafetyGate(); !e.ok()) return e;
    const auto beforeMove=mot->snapshot();
    if (const auto e=validateAreaTrajectory(r,beforeMove,*mot); !e.ok()) return e;
    if (beforeMove.connectionEpoch!=initial.connectionEpoch ||
        beforeMove.szDzCouplingOwned!=initial.szDzCouplingOwned)
        return flightError("Motion session changed during preparation.");
    for (auto id:{AxisId::TR,AxisId::TX,AxisId::SZ,AxisId::DZ})
        if (std::abs(beforeMove.axis(id)->position-initial.axis(id)->position)>mot->axisConfig(id).inPositionTolerance)
            return flightError("Position changed during detector preparation.");
    const auto backDeadline = SteadyClock::now()+duration<double>(plan.positioning.durationSec)+timeout;
    if (const auto c = mot->startFreeRunningMove(plan.positioning,mreq); !c.ok()) return c.error;
    if (const auto e = waitOffTravel(false,backDeadline); !e.ok() || abortRequested.load()) return e;

    if (const auto e=validateFlightDevices(r,mot->snapshot(),src->snapshot(),det->snapshot(),flightCalibrations);
        !e.ok()) return e;
    if (physical) {
        const auto ds=det->snapshot();
        if (ds.activeConfig.trigger!=TriggerMode::FreeRunning || ds.activeConfig.rateHz!=r.rateHz ||
            ds.activeConfig.targetCount!=0 || ds.activeConfig.policy!=QueuePolicy::Lossless)
            return flightError("Detector configuration changed before scanning.");
    }
    CommandRequest sreq{devices.nextCommandId(),toString(pairSource(r.pair)),runId,lease};
    if (const auto e = requestBeamOnGuarded(src,lease,sreq); !e.ok()) return e;
    if (const auto e = verifyLiveXRayGate(src); !e.ok()) return e;
    if (!atTarget(mot->snapshot(),false)) return flightError("Lead-in position changed.");
    if (abortRequested.load()) return {};
    mreq.commandId = devices.nextCommandId();
    mreq.isCanceled=[this,lease,src] {
        return abortRequested.load() || !devices.verifyLeaseActive(lease,true).ok() ||
               !verifyLiveXRayGate(src,false).ok();
    };
    if (const auto c = mot->startFreeRunningMove(flight,mreq); !c.ok()) return c.error;

    // All exits converge on executeRunThread's verified detector/motion/source stop.
    // The detector owns the lossless queue. Only one cropped frame can be waiting
    // for its right-hand motion sample, so no additional acquisition thread is needed.
    const double entry = initial.axis(AxisId::TR)->position + plan.positioning.rotationDeg
                         + r.rotationDirection*continuousLeadDeg;
    ContinuousSpeedGate gate(entry,r.rotationDirection*r.continuousAngularVelDegPerSec);
    const auto begin = SteadyClock::now();
    SteadyClock::time_point sampled{};
    const auto deadline = begin + duration<double>(flight.durationSec) + timeout;
    const auto expectedEntry = begin + duration<double>(flight.durationSec-r.projectionCount/r.rateHz);
    const auto entryDeadline = expectedEntry + timeout;
    std::optional<SteadyClock::time_point> detectorStart;
    auto nextFrameDeadline = entryDeadline;
    bool started = false, waiting = false;
    counts.hardwareTriggers.reset();
    logging::info("acq.continuous","Continuous CT physical={} mode={} views={} direction={} pitch={} durationSec={}",
                  physical,cfg.modeId,r.projectionCount,r.rotationDirection,r.trajectory.pitchMm,flight.durationSec);
    while (counts.receivedSamples < counts.plannedSamples) {
        if (abortRequested.load()) return {};
        if (const auto e = verifyLiveXRayGate(src); !e.ok()) return e;
        const auto now = SteadyClock::now();
        if (now > deadline || now > nextFrameDeadline)
            return flightError("Timed out waiting for frame or motion feedback.",ErrorCategory::Timeout);
        if (!started && detectorStart && now >= *detectorStart) {
            if (const auto c = det->start(epoch,dreq); !c.ok()) return c.error;
            started = true;
            nextFrameDeadline = now + timeout;
        }
        PoseStatus status = PoseStatus::Accepted;
        if (started && !waiting) {
            std::optional<ImageFrame> frame;
            if (auto e = readAreaFrame(det,cfg.modeId,epoch,milliseconds(3),frame); !e.ok()) return e;
            if (frame) {
                status = stream.submit(std::move(*frame),cfg.modeId);
                waiting = status == PoseStatus::WaitingForFeedback;
                if (!waiting && status != PoseStatus::Estimated && !(physical && status==PoseStatus::Accepted))
                    return flightError(poseFailureName(status));
                nextFrameDeadline=SteadyClock::now()+timeout;
            }
        } else {
            // Avoid adding a whole scheduler tick to the first frame's phase.
            // The clock only changes polling cadence. Actual feedback opens the gate.
            const auto boundary = detectorStart.value_or(time_point_cast<SteadyClock::duration>(expectedEntry));
            if (!physical && !started && now + milliseconds(20) >= boundary && now < boundary + milliseconds(5)) {
                while (SteadyClock::now()-now < microseconds(250)) std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(milliseconds(2));
            }
        }
        const auto sample = mot->snapshot();
        // A disconnected or frozen snapshot can keep its old timestamp.
        // Do not wait for the much longer detector timeout in that case.
        if (sample.updatedAt == SteadyClock::time_point{} || SteadyClock::now()-sample.updatedAt > maxGap)
            return flightError(poseFailureName(PoseStatus::StaleFeedback));
        if (physical && (!sample.trajectoryActive || !sample.lastError.ok() || !sample.plcSafety.motionAllowed() ||
            milliseconds(sample.lastReadLatencyMs)>maxGap))
            return sample.lastError.ok() ? flightError("PLC motion stopped before scan completion.") : sample.lastError;
        if (sample.updatedAt == sampled) {
            const auto quality = areaMotionStatus(sample,flight.connectionEpoch,linked);
            if (quality != PoseStatus::Accepted) return flightError(poseFailureName(quality));
        } else {
            sampled = sample.updatedAt;
            status = stream.feedback(sample);
            if (physical && status==PoseStatus::Accepted) waiting=false;
            if (status != PoseStatus::Accepted && status != PoseStatus::WaitingForFeedback &&
                status != PoseStatus::Estimated) return flightError(poseFailureName(status));
            const auto &tr = *sample.axis(AxisId::TR);
            const bool entered=gate.entered();
            if (!sample.trajectoryActive || !(physical ? gate.updatePlc(tr) : gate.update(tr)))
                return flightError("TR speed not stable after 10 degree lead-in or during scan.");
            const double lift = (tr.position-entry)*r.rotationDirection*r.trajectory.pitchMm/360.0;
            for (auto id : {AxisId::SZ,AxisId::DZ}) {
                if (!(std::abs(sample.axis(id)->position-initial.axis(id)->position-lift) <= timing.liftToleranceMm))
                    return flightError(poseFailureName(PoseStatus::LiftDeviation));
            }
            if (physical && !detectorStart) detectorStart=sampled;
            if (!entered && gate.entered()) {
                if (!physical) detectorStart = sampled + nanoseconds(timing.latencyNs);
                logging::info("acq.continuous","Lead-in verified deg={} entry={} actual={} velocity={}",
                              continuousLeadDeg,entry,tr.position,tr.velocity);
            }
        }
        if (status == PoseStatus::Estimated) {
            auto output = stream.take();
            if (!gate.entered() || !output || output->association.trusted) return flightError("Invalid estimated pose.");
            if (abortRequested.load()) return {};
            if (physical && !counts.receivedSamples) {
                logging::info("acq.continuous","First estimated angle={} nominal={} mode={} latencyNs={}",
                              *output->association.actualAngleDeg,r.startAngleDeg,cfg.modeId,timing.latencyNs);
            }
            if (const auto e = persistAreaProjection(r,runId,*output,src->snapshot(),store,counts);
                !e.ok()) return e;
            waiting = false;
            nextFrameDeadline = SteadyClock::now() + timeout;
        }
    }
    if (stream.finish() != PoseStatus::Complete) return flightError("Incomplete free-running scan.");
    if (const auto off = src->requestXRayOff(devices.nextCommandId()); !off.ok()) return off.error;
    if (!src->snapshot().confirmedXRayOff()) return flightError("Source stop not confirmed.",ErrorCategory::Interlock);

    if (physical) {
        if (auto stopped=det->stop(devices.nextCommandId()); !stopped.ok()) return stopped.error;
    }
    // The endpoint is not an extra projection. Verify the remaining travel with the source off.
    if (const auto e = waitOffTravel(true,deadline); !e.ok() || abortRequested.load()) return e;
    if (const auto e = reconcile(store,counts); !e.ok()) return e;
    return store.recordEvent("FreeRunningDiagnostic",physical ?
        "OPC UA; HostReceiptOnly; poseTrusted=false; publishable=false" :
        "HostReceiptOnly; poseTrusted=false; publishable=false");
}
} // namespace ct::acq
