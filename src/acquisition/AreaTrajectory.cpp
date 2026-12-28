#include "AreaTrajectory.h"
#include "AreaFrameStream.h"
#include "DeviceInterfaces.h"
#include "ContinuousTrajectory.h"
#include "ContinuousLeadIn.h"

#include <algorithm>
#include <cmath>

namespace ct::acq {
namespace {
bool stationary(const AxisState *a) {
    return a && a->configured && a->enabled && a->homed && !a->faulted &&
           a->quality == DataQuality::Fresh && !a->moving && a->inPosition &&
           std::isfinite(a->position);
}
ErrorInfo invalid(const char *message) {
    return ErrorInfo::make(ErrorCategory::NotReady,"MOTION","AreaTrajectory",message);
}
bool matches(const IMotionController &m, const MotionSnapshot &s, AxisId id, double target) {
    const auto *a = s.axis(id);
    const double tol = m.axisConfig(id).inPositionTolerance;
    return stationary(a) && std::isfinite(tol) && tol >= 0 && std::abs(a->position-target) <= tol;
}
ErrorInfo validateFlight(const ScanRecipe &r, const MotionSnapshot &s, const IMotionController &m) {
    const bool physical=!s.identity.simulated;
    if (!s.supportsFreeRunningMove || (physical && (!s.controlEnabled || !s.identity.hardwareConfirmed ||
        !s.plcSafety.motionAllowed() || !s.szDzCouplingAvailable ||
        !m.axisConfig(AxisId::TR).unlimitedRotarySlipRing)))
        return ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "MOTION", "FreeRunningCT",
                               "Bounded free-running motion is not verified on this controller.");
    const auto &t = *r.freeRunningTiming;
    if (!r.areaRoi.isValid()) return invalid("Review the projection ROI before continuous scanning.");
    if (r.scanPattern==CtScanPattern::Helical && r.trajectory.pitchMm==0)
        return invalid("Helical CT requires a nonzero lift per turn.");
    if (!s.connectionEpoch || !s.allAxesStopped() || s.encoderTriggerArmed || s.reconnectPending ||
        s.szDzConfirmationRequired ||
        s.commandStateUnknown || s.monitoringDegraded || r.prePositioning.enabled ||
        r.keepXRayOnBetweenSteps || t.maxGapNs > 1000000000 ||
        t.latencyNs > 1000000000 || !(r.rateHz >= 0.5 && r.rateHz <= 100) ||
        t.latencyNs * r.rateHz >= 1e9 || !validContinuousPlan(r,t))
        return invalid("Invalid free-running trajectory, timing, motion state or ROI.");
    const bool linked = r.scanPattern == CtScanPattern::Helical || s.szDzCoupled || s.szDzCouplingOwned;
    if (linked && !s.verifiedSzDzLink()) return invalid("Confirm SZ/DZ coupling before the flight.");
    const auto *tr = s.axis(AxisId::TR);
    const double duration = r.projectionCount / r.rateHz;
    const double speed = r.scanSpanDeg / duration;
    const double lift = projectionLiftMm(r,r.projectionCount);
    if (!stationary(tr) || !(std::abs(std::remainder(tr->position-r.startAngleDeg,360.0)) <=
        m.axisConfig(AxisId::TR).inPositionTolerance) ||
        !matches(m,s,AxisId::TX,AreaTrajectory::txCenterMm+r.trajectory.txOffsetMm))
        return invalid("Align TR and TX to the requested start before the flight.");
    if (!(std::abs(speed-r.continuousAngularVelDegPerSec) <= 1e-6) ||
        (lift != 0 && !(std::abs(lift)/duration <= r.trajectory.liftSpeedMmPerSec)))
        return invalid("Frame rate, angular speed and lift limit do not match the trajectory.");
    const auto plan = ContinuousLeadIn::plan(r,s,m);
    if (!(plan.scan.rampSec > 0 && 0.5*speed*plan.scan.rampSec <=
          continuousLeadDeg-ContinuousLeadIn::verificationDeg))
        return invalid("10° 预转距离不足以完成加速和稳速检查，请增加投影数或降低帧率。");
    for (const auto id : {AxisId::TR,AxisId::SZ,AxisId::DZ}) {
        const auto *a = s.axis(id);
        const auto cfg = m.axisConfig(id);
        if (!stationary(a) || !cfg.configured || (physical && (!a->stopConfirmed || !a->ready)))
            return invalid("Continuous axis unavailable.");
        double target = a->position;
        for (const auto &move : {plan.positioning,plan.scan}) {
            const double delta = ContinuousLeadIn::delta(move,id);
            target += delta;
            if (physical && delta && std::abs(delta)/move.equivalentCruiseSec()<0.01)
                return invalid("Continuous motion is below the PLC minimum speed.");
            if (!(std::abs(delta) <= cfg.maxVelocity*move.equivalentCruiseSec()+1e-9) ||
                (!(id==AxisId::TR && cfg.unlimitedRotarySlipRing) &&
                 !(target >= cfg.minSoftLimit && target <= cfg.maxSoftLimit)))
                return invalid("Continuous motion including 10 degree lead-in exceeds travel or speed.");
        }
    }
    return {};
}
}

bool simulatedStepHold(const ScanRecipe &r, const MotionSnapshot &s, const SourceSnapshot &src,
                       const DetectorSnapshot &det) {
    if (r.kind != ScanKind::AreaStepCT || !s.identity.simulated ||
        !src.identity.simulated || !det.identity.simulated || s.szDzConfirmationRequired)
        return false;
    if (isLinkedStep(r)) return s.verifiedSzDzLink();
    return !s.szDzCoupled && !s.szDzCouplingOwned &&
           (r.scanPattern == CtScanPattern::StandardCircular || r.scanPattern == CtScanPattern::TxOffset);
}

bool canRotateLinked(const ScanRecipe &r, const MotionSnapshot &s) {
    return r.kind == ScanKind::AreaStepCT && !r.prePositioning.enabled &&
           (!r.keepXRayOnBetweenSteps || (s.identity.simulated && isLinkedStep(r))) &&
           s.verifiedSzDzLink() &&
           stationary(s.axis(AxisId::SZ)) && stationary(s.axis(AxisId::DZ));
}
bool isLinkedStep(const ScanRecipe &r) {
    return r.kind == ScanKind::AreaStepCT && r.scanPattern == CtScanPattern::Helical;
}
double projectionAngleDeg(const ScanRecipe &r, std::size_t index) {
    const auto span = double(index) * r.scanSpanDeg / std::max(1u, r.projectionCount);
    return r.startAngleDeg + (r.rotationDirection < 0 ? -span : span);
}
double projectionLiftMm(const ScanRecipe &r, std::size_t index) {
    return r.trajectory.pitchMm * (r.scanSpanDeg / 360.0) * (double(index) / std::max(1u, r.projectionCount));
}

ErrorInfo validateAreaTrajectory(const ScanRecipe &r, const MotionSnapshot &s,
                                 const IMotionController &m, const SourceSnapshot *source,
                                 const DetectorSnapshot *detector) {
    if (r.freeRunningTiming) return validateFlight(r,s,m);
    const bool offset = r.scanPattern == CtScanPattern::TxOffset;
    if (r.kind == ScanKind::AreaStepCT && (r.settleTimeMs < 0 ||
        r.discardFrames > UINT32_MAX-r.framesPerProjection || s.szDzConfirmationRequired))
        return invalid("Check step timing and SZ/DZ ownership.");
    if (r.kind == ScanKind::AreaStepCT) {
        for (auto id:{AxisId::TX,AxisId::SZ,AxisId::DZ})
            if (!stationary(s.axis(id))) return invalid("Confirm TX/SZ/DZ positions before step CT.");
    }
    if (r.kind == ScanKind::AreaStepCT && (s.szDzCoupled || s.szDzCouplingOwned) &&
        !canRotateLinked(r,s)) return invalid("Check SZ/DZ linkage and stop both axes.");
    if (!isLinkedStep(r) && !offset) return {};
    if (r.kind != ScanKind::AreaStepCT) return invalid("TX and helical trajectories require step CT.");
    if (!r.areaRoi.isValid()) return invalid("Review the projection ROI before scanning.");
    if (!r.explicitAnglesDeg.empty() || !r.projectionCount || r.framesPerProjection == 0 ||
        !(r.scanSpanDeg >= 360 && std::isfinite(r.scanSpanDeg)) ||
        !std::isfinite(r.startAngleDeg) || r.detectorOffsetXMm != 0 ||
        (r.keepXRayOnBetweenSteps && (!source || !detector || !simulatedStepHold(r,s,*source,*detector))) ||
        r.prePositioning.enabled || r.trigger != TriggerMode::FreeRunning ||
        (r.rotationDirection != 1 && r.rotationDirection != -1) ||
        r.scanSpanDeg / r.projectionCount >= 180)
        return invalid("Invalid step trajectory, ROI, positioning or exposure policy");
    const auto &t = r.trajectory;
    if (offset) {
        if (r.scanSpanDeg != 360 || t.pitchMm != 0 || !std::isfinite(t.txOffsetMm) ||
            !matches(m,s,AxisId::TX,AreaTrajectory::txCenterMm+t.txOffsetMm))
            return invalid("Verify TX position relative to -201.53 mm and full 360 degree coverage");
        return {};
    }
    if (!s.verifiedSzDzLink() || !std::isfinite(t.pitchMm) || t.pitchMm == 0 ||
        !std::isfinite(t.liftSpeedMmPerSec) || t.liftSpeedMmPerSec < 0.01 ||
        t.txOffsetMm != 0)
        return invalid("Helical step requires confirmed SZ/DZ linkage and nonzero signed pitch");
    for (auto id : {AxisId::SZ, AxisId::DZ}) {
        const auto *a = s.axis(id);
        const auto cfg = m.axisConfig(id);
        if (!(t.liftSpeedMmPerSec <= cfg.maxVelocity))
            return invalid("Helical lift is not ready or speed is invalid");
        const double end = a->position + projectionLiftMm(r,r.projectionCount-1);
        if (!std::isfinite(end) || !(end >= cfg.minSoftLimit && end <= cfg.maxSoftLimit))
            return invalid("Helical scan would exceed SZ/DZ travel");
    }
    return {};
}

ErrorInfo verifyStepPosition(const ScanRecipe &r, const MotionSnapshot &start,
                             const MotionSnapshot &s, const IMotionController &m,
                             std::size_t index, double targetAngle) {
    const auto *tr = s.axis(AxisId::TR);
    if (areaMotionStatus(s,start.connectionEpoch,isLinkedStep(r)) != PoseStatus::Accepted ||
        !stationary(tr) || !(std::abs(std::remainder(tr->position-targetAngle,360.0)) <=
                             m.axisConfig(AxisId::TR).inPositionTolerance))
        return invalid("Step angle, motion feedback or connection epoch changed");
    if (s.szDzConfirmationRequired || s.szDzCoupled != start.szDzCoupled ||
        s.szDzCouplingOwned != start.szDzCouplingOwned)
        return invalid("SZ/DZ ownership changed during step CT");
    if (start.verifiedSzDzLink() && !canRotateLinked(r,s)) return invalid("SZ/DZ linkage lost");
    if (isLinkedStep(r) && !s.verifiedSzDzLink()) return invalid("SZ/DZ linkage lost");
    for (auto id : {AxisId::TX,AxisId::SZ,AxisId::DZ}) {
        const auto *origin=start.axis(id);
        const double lift=id!=AxisId::TX && isLinkedStep(r) ? projectionLiftMm(r,index) : 0;
        if (!origin || !matches(m,s,id,origin->position+lift))
            return invalid("TX/SZ/DZ step position mismatch");
    }
    return {};
}
} // namespace ct::acq
