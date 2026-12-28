#include "processing/recon/HelicalTrajectoryValidation.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ct::recon {

HelicalTrajectoryCheckResult validateMeasuredHelicalTrajectory(
    const HelicalTrajectoryCheckInput &input,
    const std::vector<HelicalMeasuredSample> &samples) {
    HelicalTrajectoryCheckResult res;
    input.plan.plannedObjectZBounds(input.plannedProjectionCount, input.projsPerTurn,
                                    &res.plannedZMinMm, &res.plannedZMaxMm);
    if (samples.empty()) {
        res.blockReason = QStringLiteral("No measured helical projection samples available for trajectory validation");
        res.issues.push_back(res.blockReason);
        return res;
    }

    const double plannedSpan = res.plannedZMaxMm - res.plannedZMinMm;
    const double pitchAbs = std::abs(input.plan.plannedPitchMmPerTurn);
    const double plannedDirSign = (input.plan.helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
    const double dzPerFrame = pitchAbs / static_cast<double>(std::max(1, input.projsPerTurn));
    const double syncTol = std::max(0.0, input.szDzSyncToleranceMm);
    const double baseJitterFloor = (pitchAbs > 1e-6) ? std::min(0.5, 0.25 * pitchAbs) : 0.05;
    const double stallBandMm = (pitchAbs > 1e-6)
                                   ? std::min(0.20 * pitchAbs, std::max({0.05, 2.5 * syncTol, 0.5 * dzPerFrame}))
                                   : std::max(0.05, 2.5 * syncTol);

    double measZMin = std::numeric_limits<double>::infinity();
    double measZMax = -std::numeric_limits<double>::infinity();
    const double measZFirst = samples.front().objectZMm;
    const double measZLast = samples.back().objectZMm;
    const double angleFirst = samples.front().cumulativeAngleDeg;

    std::vector<double> anglesDeg;
    anglesDeg.reserve(samples.size());
    for (const auto &s : samples) anglesDeg.push_back(s.cumulativeAngleDeg);

    const double plannedAngSpanAbsDeg = (std::abs(input.plannedAngularSpanDeg) > 1e-3)
                                            ? std::abs(input.plannedAngularSpanDeg)
                                            : (360.0 * std::abs(input.plan.plannedTurns));
    const double evalPlannedSpanDeg = (std::abs(input.plannedAngularSpanDeg) > 1e-3)
                                          ? input.plannedAngularSpanDeg
                                          : plannedAngSpanAbsDeg;
    const double expectedAngSign = (evalPlannedSpanDeg < -1e-6) ? -1.0 : 1.0;

    const AngularCoverageReport angCov = evaluateMeasuredAngularCoverage(
        anglesDeg, input.rotationDir, evalPlannedSpanDeg,
        input.plannedProjectionCount, input.maxAllowedAngularGapDeg);
    res.measuredEffectiveAngularSpanDeg = angCov.effectiveSpanDeg;

    // Never fall back to planned frame index when measured angular sequence is invalid!
    const double expectedTotalTravelFromAngleMm =
        (angCov.validSequence && pitchAbs > 1e-6)
            ? (pitchAbs * angCov.unwrappedSpanDeg / 360.0)
            : 0.0;

    double peakProgress = 0.0;
    int peakProgressIdx = samples.front().projectionIndex1Based;
    double worstRollbackMm = 0.0;
    int worstRollbackPeakIdx = -1;
    int worstRollbackIdx = -1;

    double worstTrackingErrMm = 0.0;
    int worstTrackingIdx = -1;
    double worstTrackingActualMm = 0.0;
    double worstTrackingExpectedMm = 0.0;

    const double nominalAngStepDeg =
        (input.projsPerTurn > 0) ? (360.0 / static_cast<double>(input.projsPerTurn)) : 0.0;
    double worstCumAngErrDeg = 0.0;
    int worstCumAngErrIdx = -1;
    double worstCumAngActualDeg = 0.0;
    double worstCumAngExpectedDeg = 0.0;

    double worstCumZErrMm = 0.0;
    int worstCumZErrIdx = -1;
    double worstCumZActualMm = 0.0;
    double worstCumZExpectedMm = 0.0;

    double worstStepAngErrDeg = 0.0;
    int worstStepAngErrIdx = -1;
    double worstStepAngActualDeg = 0.0;

    int worstJumpIdx = -1;
    double worstJumpMm = 0.0;
    double worstJumpExpectedMm = 0.0;

    int stallAnchorIdx = samples.front().projectionIndex1Based;
    double stallAnchorAngle = angleFirst;
    double stallMinZ = measZFirst;
    double stallMaxZ = measZFirst;
    int worstStallStartIdx = -1;
    int worstStallEndIdx = -1;
    double worstStallExpectedMm = 0.0;
    double worstStallActualSpanMm = 0.0;

    std::vector<double> sortedZs;
    sortedZs.reserve(samples.size());

    for (std::size_t k = 0; k < samples.size(); ++k) {
        const auto &cur = samples[k];
        const double zObj = cur.objectZMm;
        measZMin = std::min(measZMin, zObj);
        measZMax = std::max(measZMax, zObj);
        sortedZs.push_back(zObj);

        if (zObj + input.zConeMaxMm > input.roiZMinMm && zObj + input.zConeMinMm < input.roiZMaxMm) {
            ++res.roiIntersectingFrames;
        }

        const double signedProgress = (zObj - measZFirst) * plannedDirSign;
        if (signedProgress > peakProgress) {
            peakProgress = signedProgress;
            peakProgressIdx = cur.projectionIndex1Based;
        } else {
            const double rollback = peakProgress - signedProgress;
            if (rollback > worstRollbackMm) {
                worstRollbackMm = rollback;
                worstRollbackPeakIdx = peakProgressIdx;
                worstRollbackIdx = cur.projectionIndex1Based;
            }
        }

        if (angCov.validSequence && plannedSpan > 1e-3 && pitchAbs > 1e-6) {
            const double angProgressDeg = expectedAngSign * (cur.cumulativeAngleDeg - angleFirst);
            const double expProgress = pitchAbs * angProgressDeg / 360.0;
            const double trackErr = std::abs(signedProgress - expProgress);
            if (trackErr > worstTrackingErrMm) {
                worstTrackingErrMm = trackErr;
                worstTrackingIdx = cur.projectionIndex1Based;
                worstTrackingActualMm = signedProgress;
                worstTrackingExpectedMm = expProgress;
            }
            if (nominalAngStepDeg > 1e-6) {
                const double expUnifAng = static_cast<double>(k) * nominalAngStepDeg;
                const double cumAngErr = std::abs(angProgressDeg - expUnifAng);
                if (cumAngErr > worstCumAngErrDeg) {
                    worstCumAngErrDeg = cumAngErr;
                    worstCumAngErrIdx = cur.projectionIndex1Based;
                    worstCumAngActualDeg = angProgressDeg;
                    worstCumAngExpectedDeg = expUnifAng;
                }
            }
            const double expUnifZ = static_cast<double>(k) * dzPerFrame;
            const double cumZErr = std::abs(signedProgress - expUnifZ);
            if (cumZErr > worstCumZErrMm) {
                worstCumZErrMm = cumZErr;
                worstCumZErrIdx = cur.projectionIndex1Based;
                worstCumZActualMm = signedProgress;
                worstCumZExpectedMm = expUnifZ;
            }
        }

        if (k > 0 && plannedSpan > 1e-3) {
            const auto &prev = samples[k - 1];
            const double stepAbs = std::abs(zObj - prev.objectZMm);
            const double dAngle = angCov.validSequence ? (expectedAngSign * (cur.cumulativeAngleDeg - prev.cumulativeAngleDeg)) : 0.0;
            if (angCov.validSequence && nominalAngStepDeg > 1e-6) {
                const double stepAngErr = std::abs(dAngle - nominalAngStepDeg);
                if (stepAngErr > worstStepAngErrDeg) {
                    worstStepAngErrDeg = stepAngErr;
                    worstStepAngErrIdx = cur.projectionIndex1Based;
                    worstStepAngActualDeg = dAngle;
                }
            }
            const double expectedStep = (angCov.validSequence && dAngle > 1e-6 && pitchAbs > 1e-6)
                                            ? (pitchAbs * dAngle / 360.0)
                                            : dzPerFrame;
            const double maxAllowedStep = std::max({baseJitterFloor, 4.0 * syncTol, 4.0 * expectedStep, 0.05 * pitchAbs});
            if (stepAbs > maxAllowedStep && stepAbs > worstJumpMm) {
                worstJumpIdx = cur.projectionIndex1Based;
                worstJumpMm = stepAbs;
                worstJumpExpectedMm = expectedStep;
            }

            const double nextMinZ = std::min(stallMinZ, zObj);
            const double nextMaxZ = std::max(stallMaxZ, zObj);
            if (nextMaxZ - nextMinZ <= stallBandMm) {
                stallMinZ = nextMinZ;
                stallMaxZ = nextMaxZ;
                const double expAngleTravel =
                    (angCov.validSequence && pitchAbs > 1e-6)
                        ? (pitchAbs * std::max(0.0, expectedAngSign * (cur.cumulativeAngleDeg - stallAnchorAngle)) / 360.0)
                        : 0.0;
                const double expFrameTravel =
                    dzPerFrame * static_cast<double>(cur.projectionIndex1Based - stallAnchorIdx);
                const double expTravel = std::max(expAngleTravel, expFrameTravel);
                if (expTravel > worstStallExpectedMm) {
                    worstStallStartIdx = stallAnchorIdx;
                    worstStallEndIdx = cur.projectionIndex1Based;
                    worstStallExpectedMm = expTravel;
                    worstStallActualSpanMm = stallMaxZ - stallMinZ;
                }
            } else {
                stallAnchorIdx = cur.projectionIndex1Based;
                stallAnchorAngle = cur.cumulativeAngleDeg;
                stallMinZ = zObj;
                stallMaxZ = zObj;
            }
        }
    }

    res.measuredZMinMm = measZMin;
    res.measuredZMaxMm = measZMax;
    res.validPiZMinMm = measZMin + input.helicalLeadInMarginMm;
    res.validPiZMaxMm = measZMax - input.helicalLeadInMarginMm;
    res.hasPositivePiInterval = (res.validPiZMaxMm > res.validPiZMinMm + 1e-6);
    if (!res.hasPositivePiInterval) {
        const double mid = 0.5 * (measZMin + measZMax);
        res.validPiZMinMm = mid;
        res.validPiZMaxMm = mid;
    }

    const double measNetDelta = measZLast - measZFirst;
    const double measDirectedTravel = measNetDelta * plannedDirSign;
    const double measSpan = measZMax - measZMin;

    if (samples.size() >= 2 && plannedSpan > 1e-3) {
        const double jitterTolMm = std::min(
            0.25 * plannedSpan,
            std::max({0.05, 2.0 * syncTol, 0.5 * dzPerFrame}));
        const double minTravelMm = std::max(jitterTolMm, 0.15 * plannedSpan);

        if (measDirectedTravel < -jitterTolMm) {
            res.blockReason = QStringLiteral(
                "Measured helical Z trajectory is reversed relative to planned direction "
                "(planned Z [%1, %2] mm, measured Z [%3, %4] mm, net delta %5 mm)")
                                  .arg(res.plannedZMinMm, 0, 'f', 2).arg(res.plannedZMaxMm, 0, 'f', 2)
                                  .arg(measZMin, 0, 'f', 2).arg(measZMax, 0, 'f', 2)
                                  .arg(measNetDelta, 0, 'f', 2);
            res.issues.push_back(res.blockReason);
            return res;
        }
        if (measSpan < minTravelMm || measDirectedTravel < minTravelMm) {
            res.blockReason = QStringLiteral(
                "Measured helical Z travel stalled or severely insufficient "
                "(planned Z [%1, %2] mm [span %3 mm], measured Z [%4, %5] mm [span %6 mm, directed %7 mm])")
                                  .arg(res.plannedZMinMm, 0, 'f', 2).arg(res.plannedZMaxMm, 0, 'f', 2)
                                  .arg(plannedSpan, 0, 'f', 2)
                                  .arg(measZMin, 0, 'f', 2).arg(measZMax, 0, 'f', 2)
                                  .arg(measSpan, 0, 'f', 2).arg(measDirectedTravel, 0, 'f', 2);
            res.issues.push_back(res.blockReason);
            return res;
        }

        // 0) Measured angular sequence integrity & effective angular span vs planned span / turns
        if (!angCov.validSequence) {
            res.issues.push_back(QStringLiteral("invalid measured angular sequence: %1").arg(angCov.diagnosticReason));
        } else if (plannedAngSpanAbsDeg > 1e-3) {
            const double nominalStepDeg = plannedAngSpanAbsDeg / static_cast<double>(std::max(1, input.plannedProjectionCount));
            const double spanTolDeg = std::min(
                0.10 * plannedAngSpanAbsDeg,
                std::max({2.5 * nominalStepDeg, 5.0, 2.0 * std::max(0.0, input.angleDeviationToleranceDeg)}));
            const double effErr = std::abs(angCov.effectiveSpanDeg - plannedAngSpanAbsDeg);
            const double unwrapErr = std::abs(angCov.unwrappedSpanDeg - plannedAngSpanAbsDeg);
            if (std::min(effErr, unwrapErr) > spanTolDeg) {
                res.issues.push_back(QStringLiteral(
                    "measured angular span (%1 deg effective, %2 deg unwrapped) mismatches planned span (%3 deg, %4 turns)")
                                         .arg(angCov.effectiveSpanDeg, 0, 'f', 2)
                                         .arg(angCov.unwrappedSpanDeg, 0, 'f', 2)
                                         .arg(plannedAngSpanAbsDeg, 0, 'f', 2)
                                         .arg(input.plan.plannedTurns, 0, 'f', 2));
            }
            if (input.plan.plannedTurns > 1e-6) {
                const double plannedTurnsDeg = 360.0 * input.plan.plannedTurns;
                const double turnSpanTol = std::min(
                    0.10 * plannedTurnsDeg,
                    std::max({2.5 * nominalStepDeg, 5.0, 2.0 * std::max(0.0, input.angleDeviationToleranceDeg)}));
                if (std::min(std::abs(angCov.effectiveSpanDeg - plannedTurnsDeg),
                             std::abs(angCov.unwrappedSpanDeg - plannedTurnsDeg)) > turnSpanTol &&
                    std::abs(plannedTurnsDeg - plannedAngSpanAbsDeg) > 1e-3) {
                    res.issues.push_back(QStringLiteral(
                        "measured angular span (%1 deg effective) mismatches planned turns (%2 turns = %3 deg)")
                                             .arg(angCov.effectiveSpanDeg, 0, 'f', 2)
                                             .arg(input.plan.plannedTurns, 0, 'f', 2)
                                             .arg(plannedTurnsDeg, 0, 'f', 2));
                }
            }
        }

        // 1) First-frame measured Z vs planned baseline (slab windows are anchored to planned szOriginMm)
        const double plannedZFirst = (input.plan.zReferenceConvention == ZReferenceConvention::FirstFrame)
                                         ? 0.0
                                         : (-0.5 * plannedDirSign * plannedSpan);
        const double originOffsetMm = measZFirst - plannedZFirst;
        const double maxAllowedOriginOffsetMm = std::max({jitterTolMm, 4.0 * syncTol, 2.0 * dzPerFrame});
        if (std::abs(originOffsetMm) > maxAllowedOriginOffsetMm) {
            res.issues.push_back(QStringLiteral(
                "first-frame measured Z (%1 mm, planned szOrigin=%2 mm) deviates from planned Z baseline (%3 mm) by %4 mm (tolerance %5 mm)")
                                     .arg(measZFirst, 0, 'f', 2)
                                     .arg(input.plan.szOriginMm, 0, 'f', 2)
                                     .arg(plannedZFirst, 0, 'f', 2)
                                     .arg(originOffsetMm, 0, 'f', 2)
                                     .arg(maxAllowedOriginOffsetMm, 0, 'f', 2));
        }

        // 1b) Uniform sampling check (Katsevich fixed-step derivative & 1/projsPerTurn weighting require uniform grid)
        if (angCov.validSequence && nominalAngStepDeg > 1e-6) {
            const double angDevTol = std::max(0.0, input.angleDeviationToleranceDeg);
            const double maxAllowedCumAngDevDeg = std::max({1.5 * nominalAngStepDeg, 2.0, angDevTol});
            const double maxAllowedStepAngErrDeg = std::max({0.15 * nominalAngStepDeg, 0.5, angDevTol});
            const double maxAllowedCumZDevMm = std::max({1.5 * dzPerFrame, 4.0 * syncTol, 0.25});
            if (worstCumAngErrIdx > 0 && worstCumAngErrDeg > maxAllowedCumAngDevDeg) {
                res.issues.push_back(QStringLiteral(
                    "unsupported non-uniform helical angular sampling at frame #%1 (measured %2 deg vs uniform %3 deg, drift %4 deg > %5 deg)")
                                         .arg(worstCumAngErrIdx)
                                         .arg(worstCumAngActualDeg, 0, 'f', 2)
                                         .arg(worstCumAngExpectedDeg, 0, 'f', 2)
                                         .arg(worstCumAngErrDeg, 0, 'f', 2)
                                         .arg(maxAllowedCumAngDevDeg, 0, 'f', 2));
            } else if (worstStepAngErrIdx > 0 && worstStepAngErrDeg > maxAllowedStepAngErrDeg) {
                res.issues.push_back(QStringLiteral(
                    "unsupported non-uniform helical angular step at frame #%1 (step %2 deg vs nominal %3 deg, error %4 deg > %5 deg)")
                                         .arg(worstStepAngErrIdx)
                                         .arg(worstStepAngActualDeg, 0, 'f', 2)
                                         .arg(nominalAngStepDeg, 0, 'f', 2)
                                         .arg(worstStepAngErrDeg, 0, 'f', 2)
                                         .arg(maxAllowedStepAngErrDeg, 0, 'f', 2));
            }
            if (worstCumZErrIdx > 0 && worstCumZErrMm > maxAllowedCumZDevMm) {
                res.issues.push_back(QStringLiteral(
                    "unsupported non-uniform helical Z sampling at frame #%1 (measured %2 mm vs uniform %3 mm, drift %4 mm > %5 mm)")
                                         .arg(worstCumZErrIdx)
                                         .arg(worstCumZActualMm, 0, 'f', 2)
                                         .arg(worstCumZExpectedMm, 0, 'f', 2)
                                         .arg(worstCumZErrMm, 0, 'f', 2)
                                         .arg(maxAllowedCumZDevMm, 0, 'f', 2));
            }
        }

        // 1c) Chronological signed backtracking / mid-scan sustained reversal
        const double maxAllowedRollbackMm =
            (pitchAbs > 1e-6)
                ? std::min(0.25 * pitchAbs, std::max({0.25, 4.0 * syncTol, 2.0 * dzPerFrame}))
                : std::max(0.25, 4.0 * syncTol);
        if (worstRollbackMm > maxAllowedRollbackMm) {
            res.issues.push_back(QStringLiteral(
                "mid-scan chronological reversal/backtracking of %1 mm across frames #%2..#%3 (tolerance %4 mm)")
                                     .arg(worstRollbackMm, 0, 'f', 2)
                                     .arg(worstRollbackPeakIdx).arg(worstRollbackIdx)
                                     .arg(maxAllowedRollbackMm, 0, 'f', 2));
        }

        // 2) Cumulative displacement vs unfolded-angle * planned-pitch AND vs planned total span
        const double plannedSpanMismatchTolMm = std::max(jitterTolMm, 0.15 * plannedSpan);
        if (std::abs(measDirectedTravel - plannedSpan) > plannedSpanMismatchTolMm) {
            res.issues.push_back(QStringLiteral(
                "measured cumulative Z travel (%1 mm) mismatches planned helical span (%2 mm)")
                                     .arg(measDirectedTravel, 0, 'f', 2)
                                     .arg(plannedSpan, 0, 'f', 2));
        }
        if (angCov.validSequence && expectedTotalTravelFromAngleMm > 1e-3) {
            const double travelMismatchTolMm = std::max(jitterTolMm, 0.20 * expectedTotalTravelFromAngleMm);
            const double totalMismatchMm = std::abs(measDirectedTravel - expectedTotalTravelFromAngleMm);
            if (totalMismatchMm > travelMismatchTolMm) {
                const double effectivePitch =
                    (angCov.unwrappedSpanDeg > 1e-3)
                        ? (measDirectedTravel * 360.0 / angCov.unwrappedSpanDeg)
                        : 0.0;
                res.issues.push_back(QStringLiteral(
                    "cumulative Z displacement (%1 mm, effective pitch %2 mm/rev) mismatches unfolded-angle planned travel (%3 mm, planned pitch %4 mm/rev)")
                                         .arg(measDirectedTravel, 0, 'f', 2)
                                         .arg(effectivePitch, 0, 'f', 2)
                                         .arg(expectedTotalTravelFromAngleMm, 0, 'f', 2)
                                         .arg(pitchAbs, 0, 'f', 2));
            } else {
                const double trackTolMm = std::max({jitterTolMm, 4.0 * syncTol, 0.20 * pitchAbs, 0.15 * expectedTotalTravelFromAngleMm});
                if (worstTrackingIdx > 0 && worstTrackingErrMm > trackTolMm) {
                    res.issues.push_back(QStringLiteral(
                        "chronological Z tracking deviation of %1 mm at frame #%2 (measured progress %3 mm vs angle-expected %4 mm)")
                                             .arg(worstTrackingErrMm, 0, 'f', 2)
                                             .arg(worstTrackingIdx)
                                             .arg(worstTrackingActualMm, 0, 'f', 2)
                                             .arg(worstTrackingExpectedMm, 0, 'f', 2));
                }
            }
        }

        // 3) Positive-length PI-complete helical window AND positive-length intersection with requested ROI Z
        const bool plannedHadPositivePi = (plannedSpan > 2.0 * input.helicalLeadInMarginMm + 1e-6);
        if (plannedHadPositivePi && !res.hasPositivePiInterval) {
            res.issues.push_back(QStringLiteral(
                "no positive-length PI-complete axial interval remains after lead-in margins "
                "(measured span %1 mm <= 2 * lead-in %2 mm)")
                                     .arg(measSpan, 0, 'f', 2)
                                     .arg(2.0 * input.helicalLeadInMarginMm, 0, 'f', 2));
        } else if (res.hasPositivePiInterval) {
            const double piOverlapMin = std::max(input.roiZMinMm, res.validPiZMinMm);
            const double piOverlapMax = std::min(input.roiZMaxMm, res.validPiZMaxMm);
            if (piOverlapMax <= piOverlapMin + 1e-6) {
                res.issues.push_back(QStringLiteral(
                    "requested ROI Z [%1, %2] mm has no positive-length intersection with measured PI-complete axial interval [%3, %4] mm")
                                         .arg(input.roiZMinMm, 0, 'f', 2).arg(input.roiZMaxMm, 0, 'f', 2)
                                         .arg(res.validPiZMinMm, 0, 'f', 2).arg(res.validPiZMaxMm, 0, 'f', 2));
            }
        }

        // 4) Per-frame ray-cone vs requested ROI Z intersection
        if (res.roiIntersectingFrames == 0) {
            res.issues.push_back(QStringLiteral(
                "requested ROI Z [%1, %2] mm does not intersect any measured projection ray cone (0/%3 frames)")
                                     .arg(input.roiZMinMm, 0, 'f', 2).arg(input.roiZMaxMm, 0, 'f', 2)
                                     .arg(static_cast<int>(samples.size())));
        }

        // 5) Abnormal single-step jump
        if (worstJumpIdx > 0) {
            res.issues.push_back(QStringLiteral(
                "abnormal Z jump of %1 mm at frame #%2->#%3 (expected %4 mm)")
                                     .arg(worstJumpMm, 0, 'f', 2)
                                     .arg(worstJumpIdx - 1).arg(worstJumpIdx)
                                     .arg(worstJumpExpectedMm, 0, 'f', 2));
        }

        // 6) Prolonged consecutive stall
        const double maxAllowedStallExpectedMm = std::max({3.0 * stallBandMm, 0.10 * pitchAbs, 3.0 * dzPerFrame});
        if (worstStallStartIdx > 0 && worstStallExpectedMm > maxAllowedStallExpectedMm) {
            res.issues.push_back(QStringLiteral(
                "prolonged Z stall across frames #%1..#%2 (span %3 mm vs expected %4 mm)")
                                     .arg(worstStallStartIdx).arg(worstStallEndIdx)
                                     .arg(worstStallActualSpanMm, 0, 'f', 2)
                                     .arg(worstStallExpectedMm, 0, 'f', 2));
        }

        // 7) Large unmeasured axial Z gap
        std::sort(sortedZs.begin(), sortedZs.end());
        double maxGap = 0.0, gapLo = 0.0, gapHi = 0.0;
        for (std::size_t i = 1; i < sortedZs.size(); ++i) {
            const double g = sortedZs[i] - sortedZs[i - 1];
            if (g > maxGap) {
                maxGap = g;
                gapLo = sortedZs[i - 1];
                gapHi = sortedZs[i];
            }
        }
        const double maxAllowedGapMm = std::max({baseJitterFloor, 4.0 * syncTol, 4.0 * dzPerFrame, 0.10 * pitchAbs});
        if (maxGap > maxAllowedGapMm) {
            res.issues.push_back(QStringLiteral(
                "large unmeasured Z gap of %1 mm between [%2, %3] mm")
                                     .arg(maxGap, 0, 'f', 2).arg(gapLo, 0, 'f', 2).arg(gapHi, 0, 'f', 2));
        }

        if (!res.issues.isEmpty()) {
            res.blockReason = QStringLiteral(
                "Measured helical Z trajectory invalid: %1 (planned Z [%2, %3] mm, measured Z [%4, %5] mm)")
                                  .arg(res.issues.join(QStringLiteral("; ")))
                                  .arg(res.plannedZMinMm, 0, 'f', 2).arg(res.plannedZMaxMm, 0, 'f', 2)
                                  .arg(measZMin, 0, 'f', 2).arg(measZMax, 0, 'f', 2);
            return res;
        }
    } else if (res.roiIntersectingFrames == 0) {
        res.blockReason = QStringLiteral(
            "Requested ROI Z [%1, %2] mm does not intersect any measured projection ray cone "
            "(planned Z [%3, %4] mm, measured Z [%5, %6] mm)")
                              .arg(input.roiZMinMm, 0, 'f', 2).arg(input.roiZMaxMm, 0, 'f', 2)
                              .arg(res.plannedZMinMm, 0, 'f', 2).arg(res.plannedZMaxMm, 0, 'f', 2)
                              .arg(measZMin, 0, 'f', 2).arg(measZMax, 0, 'f', 2);
        res.issues.push_back(res.blockReason);
        return res;
    }

    res.ok = true;
    return res;
}

void flipVolumeRowsY(float *volume, int nx, int ny, int nz) noexcept {
    if (!volume || nx <= 0 || ny <= 1 || nz <= 0) return;
    const std::size_t rowElems = static_cast<std::size_t>(nx);
    const std::size_t sliceElems = rowElems * static_cast<std::size_t>(ny);
    for (int iz = 0; iz < nz; ++iz) {
        float *slice = volume + static_cast<std::size_t>(iz) * sliceElems;
        for (int iy = 0; iy < ny / 2; ++iy) {
            float *rTop = slice + static_cast<std::size_t>(iy) * rowElems;
            float *rBot = slice + static_cast<std::size_t>(ny - 1 - iy) * rowElems;
            std::swap_ranges(rTop, rTop + rowElems, rBot);
        }
    }
}

} // namespace ct::recon
