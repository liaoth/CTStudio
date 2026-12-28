#include "ContinuousTrajectory.h"
#include "AreaTrajectory.h"
#include "Logging.h"

#include <algorithm>
#include <chrono>

namespace ct::acq {
namespace {
std::int64_t ns(SteadyClock::time_point t) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}
double interval(const ScanRecipe &r) {
    return r.scanSpanDeg / std::max(1u, r.projectionCount);
}
}

const char *poseFailureName(PoseStatus status) {
    switch (status) {
    case PoseStatus::InvalidTime: return "InvalidTime";
    case PoseStatus::SequenceGap: return "SequenceGap";
    case PoseStatus::MissingBracket: return "MissingBracket";
    case PoseStatus::StaleFeedback: return "StaleFeedback";
    case PoseStatus::RotationMismatch: return "RotationMismatch";
    case PoseStatus::CouplingDrift: return "CouplingDrift";
    case PoseStatus::TranslationDrift: return "TranslationDrift";
    case PoseStatus::InvalidPolicy: return "InvalidPolicy";
    case PoseStatus::InvalidPlan: return "InvalidPlan";
    case PoseStatus::InvalidEpoch: return "InvalidEpoch";
    case PoseStatus::FrameIdentityChanged: return "FrameIdentityChanged";
    case PoseStatus::AngleDeviation: return "AngleDeviation";
    case PoseStatus::LiftDeviation: return "LiftDeviation";
    case PoseStatus::FrameOverflow: return "FrameOverflow";
    case PoseStatus::InvalidFrame: return "InvalidFrame";
    case PoseStatus::IncompleteScan: return "IncompleteScan";
    case PoseStatus::WaitingForFeedback: return "MissingBracket";
    default: return "InvalidFeedback";
    }
}

void configureFlight(ScanRecipe &r, const DetectorSnapshot &det, const std::vector<FlightCalibration> &profiles) {
    r.kind = ScanKind::AreaContinuousCT;
    r.trigger = TriggerMode::FreeRunning;
    r.framesPerProjection = r.averageFrames = 1;
    r.discardFrames = 0;
    r.continuousAngularVelDegPerSec = interval(r) * r.rateHz;
    // The simulator uses host receipt time. No hardware latency is inferred.
    ContinuousTiming t{0,250000000,std::min(6.0,interval(r)/4),0.1};
    if (!det.identity.simulated) {
        t.latencyNs=-1;
        for (const auto &p:profiles) {
            if (p.detectorSerial==det.identity.serialNumber && p.modeId==r.detectorModeId && p.rateHz==r.rateHz) {
                t.latencyNs=p.latencyNs;
                t.maxGapNs=p.maxGapNs;
                break;
            }
        }
    }
    r.freeRunningTiming=t;
}

ErrorInfo validateFlightDevices(const ScanRecipe &r, const MotionSnapshot &m, const SourceSnapshot &src,
                                const DetectorSnapshot &det, const std::vector<FlightCalibration> &profiles) {
    const auto reject=[](const char *why) {
        return ErrorInfo::make(ErrorCategory::CapabilityUnsupported,"D4343","FreeRunningCT",why);
    };
    if (!r.freeRunningTiming || det.selectedModeId!=r.detectorModeId ||
        src.identity.simulated!=m.identity.simulated || det.identity.simulated!=m.identity.simulated)
        return reject("Continuous CT requires the active detector mode and matching hardware backends.");
    if (m.identity.simulated) return {};
    if (r.pair!=PairId::P300_AREA || !m.identity.hardwareConfirmed || !m.controlEnabled ||
        !m.plcSafety.motionAllowed() || !det.identity.hardwareConfirmed || !src.identity.hardwareConfirmed)
        return reject("Verify the P300 source, detector, PLC control and safety interlocks.");
    const auto &modes=det.capabilities.modes;
    const auto mode=std::find_if(modes.begin(),modes.end(),[&](const auto &v){return v.modeId==r.detectorModeId;});
    if (!det.capabilities.known || mode==modes.end() || !mode->continuousSupported ||
        std::find(mode->supportedTriggers.begin(),mode->supportedTriggers.end(),TriggerMode::FreeRunning)
            ==mode->supportedTriggers.end() || !(r.rateHz>=mode->minRateHz && r.rateHz<=mode->maxRateHz) ||
        det.identity.serialNumber.empty() || det.activeConfig.rateHz!=r.rateHz)
        return reject("Check the active detector mode, free-running support and frame rate.");
    auto expected=r;
    configureFlight(expected,det,profiles);
    if (expected.freeRunningTiming->latencyNs<0 || expected.freeRunningTiming->maxGapNs>250000000 ||
        expected.freeRunningTiming!=r.freeRunningTiming)
        return reject("Missing or mismatched detector timing calibration in hardware.json.");
    return {};
}

bool validContinuousPlan(const ScanRecipe &r, const ContinuousTiming &t) {
    const bool helix = r.scanPattern == CtScanPattern::Helical;
    const bool offset = r.scanPattern == CtScanPattern::TxOffset;
    return r.kind == ScanKind::AreaContinuousCT && r.trigger == TriggerMode::FreeRunning &&
        !isLinePair(r.pair) && r.detectorModeId >= 0 &&
        (helix || offset || r.scanPattern == CtScanPattern::StandardCircular) &&
        r.explicitAnglesDeg.empty() && r.framesPerProjection == 1 && !r.discardFrames &&
        r.projectionCount >= 3 && r.projectionCount <= 36000 &&
        std::abs(r.startAngleDeg) <= 1e7 && (r.rotationDirection == 1 || r.rotationDirection == -1) &&
        r.scanSpanDeg >= 360 && interval(r) < 180 && (helix || r.scanSpanDeg == 360) &&
        std::isfinite(r.trajectory.pitchMm) && helix == (r.trajectory.pitchMm != 0) &&
        std::isfinite(projectionLiftMm(r, r.projectionCount)) &&
        std::isfinite(r.trajectory.txOffsetMm) && (offset || r.trajectory.txOffsetMm == 0) &&
        r.detectorOffsetXMm == 0 && t.latencyNs >= 0 && t.maxGapNs > 0 &&
        t.angleToleranceDeg > 0 && t.angleToleranceDeg < interval(r) / 2 &&
        t.liftToleranceMm > 0 && t.liftToleranceMm <= 1;
}

ContinuousTrajectory::ContinuousTrajectory(const ScanRecipe &r, ContinuousTiming t, std::uint64_t epoch, bool preRoll)
    : recipe_(r), timing_(t), epoch_(epoch),
      history_({t.latencyNs, t.maxGapNs, r.rotationDirection,
                std::min(179.999, interval(r) + 2 * t.angleToleranceDeg), t.liftToleranceMm, 0.05}), preRoll_(preRoll) {
    if (!validContinuousPlan(r,t)) status_ = PoseStatus::InvalidPlan;
    else if (!epoch) status_ = PoseStatus::InvalidEpoch;
}

PoseStatus ContinuousTrajectory::push(PoseSample s) {
    if (status_ != PoseStatus::Accepted) return status_;
    if (!firstFeedback_) firstFeedback_=s.timeNs;
    return status_ = history_.pushWrapped(s, recipe_.startAngleDeg,
                                         AreaTrajectory::txCenterMm + recipe_.trajectory.txOffsetMm);
}

PoseEstimate ContinuousTrajectory::match(ReceiptStamp stamp) {
    if (status_ != PoseStatus::Accepted) return {status_, {}};
    if (count_ >= recipe_.projectionCount) return {status_ = PoseStatus::FrameOverflow, {}};
    if (!stamp.sequence || stamp.epoch != epoch_ || stamp.modeId != recipe_.detectorModeId)
        return {status_ = PoseStatus::FrameIdentityChanged, {}};

    // The physical panel is already streaming on the lead-in. Check every frame
    // identity in AreaFrameStream, including the first partial exposure.
    if (preRoll_ && !origin_ && firstFeedback_ && stamp.timeNs-timing_.latencyNs<firstFeedback_)
        return {PoseStatus::Accepted,{}};
    const auto result = history_.associate(stamp.sequence, stamp.timeNs, true);
    if (!result.sample) {
        if (result.status != PoseStatus::WaitingForFeedback) status_ = result.status;
        return result;
    }
    const auto &p = *result.sample;
    if (preRoll_) {
        const double travel=(p.trDeg-recipe_.startAngleDeg)*recipe_.rotationDirection;
        if (travel<0 && !origin_) return {PoseStatus::Accepted,{}};
        if (travel>=recipe_.scanSpanDeg || (!origin_ && travel>=interval(recipe_)))
            return {status_=PoseStatus::AngleDeviation,{}};
        // No external trigger. Freeze measured phase once in the first angular
        // interval. Never relabel a projection with its theoretical angle.
        if (!origin_) phase_=p.trDeg-recipe_.startAngleDeg;
    }
    if (!origin_) origin_ = p;
    const double angle = std::abs(p.trDeg - projectionAngleDeg(recipe_, count_) - phase_);
    const double lift = projectionLiftMm(recipe_, count_);
    const double z = std::max(std::abs(p.szMm - origin_->szMm - lift),
                              std::abs(p.dzMm - origin_->dzMm - lift));
    if (!(angle <= timing_.angleToleranceDeg)) {
        logging::warn("acq.continuous","Projection {} angle={} expected={} tolerance={}",
                      count_,p.trDeg,projectionAngleDeg(recipe_, count_)+phase_,timing_.angleToleranceDeg);
        return {status_ = PoseStatus::AngleDeviation, {}};
    }
    if (!(z <= timing_.liftToleranceMm)) return {status_ = PoseStatus::LiftDeviation, {}};
    angleError_ = std::max(angleError_, angle);
    liftError_ = std::max(liftError_, z);
    ++count_;
    return result;
}

PoseStatus ContinuousTrajectory::finish() {
    if (status_ == PoseStatus::Accepted)
        status_ = count_ == recipe_.projectionCount ? PoseStatus::Complete : PoseStatus::IncompleteScan;
    return status_;
}

ContinuousFrameStream::ContinuousFrameStream(const ScanRecipe &r, ContinuousTiming t,
                                             std::uint64_t detectorEpoch, std::uint64_t motionEpoch, bool preRoll)
    : trajectory_(r,t,detectorEpoch,preRoll), motionEpoch_(motionEpoch), input_(r,detectorEpoch), roi_(r.areaRoi),
      helical_(r.scanPattern == CtScanPattern::Helical), state_(trajectory_.status()) {
    if (!motionEpoch_) state_ = PoseStatus::InvalidEpoch;
    if (!roi_.isValid()) state_ = PoseStatus::InvalidPlan;
}

PoseStatus ContinuousFrameStream::fail(PoseStatus reason) {
    logging::warn("acq.continuous", "Rejected frame stream (mode={}, seq={}, status={})",
                  receipt_.modeId, receipt_.sequence, poseFailureName(reason));
    pending_.reset();
    ready_ = false;
    return state_ = reason;
}

PoseStatus ContinuousFrameStream::feedback(const MotionSnapshot &s) {
    if (state_ != PoseStatus::Accepted) return state_;
    const auto quality = areaMotionStatus(s,motionEpoch_,helical_);
    if (quality != PoseStatus::Accepted) return fail(quality);
    for (auto id : {AxisId::TR, AxisId::SZ, AxisId::DZ, AxisId::TX}) {
        const auto *a = s.axis(id);
        if (!a || !a->configured || !a->enabled || !a->homed || a->faulted ||
            a->quality != DataQuality::Fresh || a->updatedAt != s.updatedAt)
            return fail(PoseStatus::InvalidFeedback);
    }
    const auto status = trajectory_.push({ns(s.updatedAt), s.axis(AxisId::TR)->position,
        s.axis(AxisId::SZ)->position, s.axis(AxisId::DZ)->position, s.axis(AxisId::TX)->position});
    if (status != PoseStatus::Accepted) return fail(status);
    return advance();
}

PoseStatus ContinuousFrameStream::submit(ImageFrame frame, int modeId) {
    if (state_ != PoseStatus::Accepted) return state_;
    if (pending_) return fail(PoseStatus::FrameOverflow);
    const auto quality = input_.accept(frame,modeId);
    if (quality != PoseStatus::Accepted) return fail(quality);
    const auto &id = frame.identity;
    receipt_ = {modeId, id.acquisitionEpoch, id.sequence, ns(frame.timing.hostMonotonic)};
    frame.previewSource.reset();
    if (!applyAreaRecipeRoi(frame, roi_).ok()) return fail(PoseStatus::InvalidFrame);
    pending_ = std::move(frame);
    return advance();
}

PoseStatus ContinuousFrameStream::advance() {
    if (!pending_) return state_;
    if (ready_) return PoseStatus::Estimated;
    const auto result = trajectory_.match(receipt_);
    if (result.status == PoseStatus::WaitingForFeedback) return result.status;
    if (result.status == PoseStatus::Accepted) {
        pending_.reset();
        return PoseStatus::Accepted;
    }
    if (!result.sample) return fail(result.status);
    const auto &p = *result.sample;
    auto &a = pending_->association;
    a = {};
    a.kind = AssociationKind::BestEffortOrder;
    a.actualAngleDeg = p.trDeg;
    a.actualSzMm = p.szMm;
    a.actualDzMm = p.dzMm;
    a.actualTxMm = p.txMm;
    pending_->timing.feedbackMonotonic = SteadyClock::time_point(
        std::chrono::duration_cast<SteadyClock::duration>(std::chrono::nanoseconds(result.bracketEndNs)));
    ready_ = true;
    return PoseStatus::Estimated;
}

std::optional<ImageFrame> ContinuousFrameStream::take() {
    if (!ready_) return {};
    auto result = std::move(pending_);
    pending_.reset();
    ready_ = false;
    return result;
}

PoseStatus ContinuousFrameStream::finish() {
    if (state_ != PoseStatus::Accepted) return state_;
    if (pending_) return fail(ready_ ? PoseStatus::IncompleteScan : PoseStatus::MissingBracket);
    return state_ = trajectory_.finish();
}
} // namespace ct::acq
