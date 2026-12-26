#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/LeapReconBackend.h"
#include "processing/recon/ReconArtifactStages.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace ct::recon {
namespace {

constexpr double kPi = 3.14159265358979323846;

double parabolicSubpixelPeak(double y0, double x1, double y1, double x2, double y2) {
    const double denom = (y0 - 2.0 * y1 + y2);
    if (std::abs(denom) <= 1e-12) return x1;
    const double shift = 0.5 * (y0 - y2) / denom;
    if (std::abs(shift) > 0.75) return x1;
    return x1 + shift * (x2 - x1);
}

} // namespace

bool LeapIncrementalReconSession::trySolveAutoCorIfReady(int contiguousCount,
                                                         const std::atomic<bool> *cancelFlag,
                                                         QString *error) {
    if (progress_.corRecord.status == CorSolveStatus::NotRequired ||
        progress_.corRecord.status == CorSolveStatus::SolvedLocked) {
        return true;
    }
    if (contiguousCount < 4) return true;

    CommittedProjectionRecord firstRec, lastRec;
    if (!source_->readProjectionRecord(1, &firstRec, error) ||
        !source_->readProjectionRecord(contiguousCount, &lastRec, error)) {
        return false;
    }

    const double coveredDeg = std::abs(lastRec.cumulativeAngleDeg - firstRec.cumulativeAngleDeg);
    const double effCoveredDeg = coveredDeg + coveredDeg / static_cast<double>(std::max(1, contiguousCount - 1));
    const double tauMm = geom_.txOffset.effectiveTauMm();
    const bool isTxOffset = geom_.offsetScan || (std::abs(tauMm) > 1e-4);

    // Earliest solvable angular coverage threshold by scan mode:
    //   - TX-offset CBCT: full 360 deg (overlap zone requires conjugate views)
    //   - Circular CBCT: >= 180 deg + full fan angle (or full planned count)
    const double halfDetMm = 0.5 * static_cast<double>(geom_.detCols) * geom_.pixelWidthMm;
    const double fullFanDeg = 2.0 * std::atan(halfDetMm / std::max(1.0, geom_.sddMm)) * 180.0 / kPi;
    const double requiredDeg = isTxOffset ? 359.0 : std::min(355.0, 180.0 + fullFanDeg);

    const bool coverageReady =
        (contiguousCount >= header_.plannedProjectionCount) || (effCoveredDeg + 1e-3 >= requiredDeg);
    if (!coverageReady) {
        progress_.corRecord.status = CorSolveStatus::WaitingForCoverage;
        progress_.corRecord.note = QStringLiteral("Waiting for COR coverage (%1 / %2 deg)")
                                       .arg(coveredDeg, 0, 'f', 1)
                                       .arg(requiredDeg, 0, 'f', 1);
        return true;
    }

    // Load contiguous views 1..contiguousCount once into memory for fast two-stage sharpness/TV COR search.
    const int nViews = contiguousCount;
    const int detRows = geom_.detRows;
    const int detCols = geom_.detCols;
    const std::size_t frameN = static_cast<std::size_t>(detRows) * detCols;
    std::vector<float> projStack(static_cast<std::size_t>(nViews) * frameN, 0.0f);
    std::vector<double> angles(static_cast<std::size_t>(nViews), 0.0);
    std::vector<float> rawBuf, attBuf;
    for (int i = 0; i < nViews; ++i) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            if (error) *error = QStringLiteral("Auto-COR cancelled");
            return false;
        }
        CommittedProjectionRecord r;
        if (!source_->readProjectionRecord(i + 1, &r, error) ||
            !source_->loadProjectionPixels(i + 1, &rawBuf, error) ||
            !normalizeRawProjection(rawBuf, r.appliedCorrections, &attBuf)) {
            return false;
        }
        angles[static_cast<std::size_t>(i)] = r.cumulativeAngleDeg;
        std::memcpy(projStack.data() + static_cast<std::size_t>(i) * frameN, attBuf.data(), frameN * sizeof(float));
    }

    // Search strictly around optical principalPointOutputX while keeping TX `tau` FIXED!
    // Never double-count principal point, ROI crop, or TX stage translation into corResidualPx.
    const double basePrincipalU = header_.detector.principalPointOutputX;
    const double probeZ = 0.5 * (roi_.zMinMm + roi_.zMaxMm);
    ReconGeometry evalGeom = geom_;
    evalGeom.totalFrames = nViews;
    evalGeom.anglesDeg = angles;
    evalGeom.angularSpanDeg = coveredDeg;
    evalGeom.artifacts = {}; // Optional artifacts off during COR solve

    const double rangePx = std::max(0.5, options_.autoCorSearchRangePx);
    // Compute one fixed safe circular radius across the entire COR search range (excluding FOV/square boundaries)
    auto safeRadiusForCor = [&](double uCor) {
        auto sOf = [&](double col) {
            const double u = (col - uCor) * geom_.pixelWidthMm / std::max(1.0, geom_.sddMm);
            return std::abs((geom_.sodMm * u - tauMm) / std::sqrt(1.0 + u * u));
        };
        const double rDet = isTxOffset ? std::max(sOf(0.0), sOf(static_cast<double>(detCols - 1)))
                                       : std::min(sOf(0.0), sOf(static_cast<double>(detCols - 1)));
        const double rRoi = 0.5 * std::min(roi_.xMaxMm - roi_.xMinMm, roi_.yMaxMm - roi_.yMinMm);
        return 0.94 * std::min(rDet, rRoi);
    };
    const double fixedSafeRadiusMm = std::min(safeRadiusForCor(basePrincipalU - rangePx),
                                              safeRadiusForCor(basePrincipalU + rangePx));

    LeapReconBackend leap;
    auto evalScore = [&](double residualPx) -> double {
        evalGeom.uCorPx = basePrincipalU + residualPx;
        const ReconSliceResult sr = leap.reconstructSliceFromProjections(
            evalGeom, roi_, projStack, probeZ, options_.hardwareProfile, cancelFlag);
        if (!sr.ok) return -1.0;
        return computeScaleInvariantCorSharpness(
            sr.pixels, sr.width, sr.height, roi_.xMinMm, roi_.yMinMm, geom_.voxelWidthMm, fixedSafeRadiusMm);
    };

    const double coarseStep = std::max(0.5, rangePx / 4.0);
    double bestCoarse = 0.0;
    double bestCoarseScore = -1.0;
    for (double d = -rangePx; d <= rangePx + 1e-6; d += coarseStep) {
        const double sc = evalScore(d);
        if (sc > bestCoarseScore) {
            bestCoarseScore = sc;
            bestCoarse = d;
        }
    }

    const double fineStep = std::clamp(options_.autoCorFineStepPx, 0.1, 0.5);
    std::vector<double> fineXs, fineYs;
    for (int k = -4; k <= 4; ++k) {
        const double x = bestCoarse + static_cast<double>(k) * fineStep;
        fineXs.push_back(x);
        fineYs.push_back(evalScore(x));
    }
    int bestIdx = 0;
    double minScore = fineYs.empty() ? 0.0 : fineYs[0];
    for (int i = 0; i < static_cast<int>(fineYs.size()); ++i) {
        if (fineYs[static_cast<std::size_t>(i)] > fineYs[static_cast<std::size_t>(bestIdx)]) bestIdx = i;
        minScore = std::min(minScore, fineYs[static_cast<std::size_t>(i)]);
    }

    const double bestFineScore = fineYs[static_cast<std::size_t>(bestIdx)];
    const bool interiorPeak = (bestIdx > 0 && bestIdx + 1 < static_cast<int>(fineYs.size()));
    const double peakGain = (bestFineScore > 1e-12) ? ((bestFineScore - minScore) / bestFineScore) : 0.0;
    const double minReqGain = header_.validationPolicy.minCorPeakGain;

    if (bestFineScore <= 0.0 || !interiorPeak || (minReqGain > 0.0 && peakGain < minReqGain)) {
        progress_.corRecord.status = CorSolveStatus::FailedLowConfidence;
        progress_.corRecord.confidence = peakGain;
        progress_.corRecord.solvedAtContiguousView = contiguousCount;
        progress_.corRecord.note = QStringLiteral("Auto-COR low confidence (interior=%1, gain=%2, minReq=%3)")
                                       .arg(interiorPeak ? 1 : 0)
                                       .arg(peakGain, 0, 'f', 4)
                                       .arg(minReqGain, 0, 'f', 4);
        writeStateFile(progress_.corRecord.note);
        return true;
    }

    const double refinedResidual = parabolicSubpixelPeak(
        fineYs[static_cast<std::size_t>(bestIdx - 1)],
        fineXs[static_cast<std::size_t>(bestIdx)], fineYs[static_cast<std::size_t>(bestIdx)],
        fineXs[static_cast<std::size_t>(bestIdx + 1)], fineYs[static_cast<std::size_t>(bestIdx + 1)]);

    // Lock solved COR exclusively in recon task state (NEVER mutate scan_session.json!).
    // If COR changed from previous value, invalidate any prior accumulated volume so all views replay cleanly.
    const double newUCor = basePrincipalU + refinedResidual;
    if (std::abs(newUCor - geom_.uCorPx) > 1e-6 && progress_.processedUpToIndex > 0) {
        progress_.processedUpToIndex = 0;
        progress_.reusableOfficialViewsCommitted = 0;
        for (auto &sp : slabs_) {
            if (!sp.accumVolume.empty()) {
                std::fill(sp.accumVolume.begin(), sp.accumVolume.end(), 0.0f);
            }
        }
    }
    geom_.uCorPx = newUCor;
    progress_.corRecord.status = CorSolveStatus::SolvedLocked;
    progress_.corRecord.solvedCorResidualPx = refinedResidual;
    progress_.corRecord.confidence = peakGain;
    progress_.corRecord.solvedAtContiguousView = contiguousCount;
    progress_.corRecord.note = QStringLiteral("Auto-COR solved & locked: residual=%1 px (uCor=%2 px, tau=%3 mm, gain=%4)")
                                   .arg(refinedResidual, 0, 'f', 3)
                                   .arg(geom_.uCorPx, 0, 'f', 3)
                                   .arg(tauMm, 0, 'f', 3)
                                   .arg(peakGain, 0, 'f', 4);
    pendingWork_.waitingForAutoCor = false;
    state_ = SessionRunState::Active;
    writeStateFile(progress_.corRecord.note);
    return true;
}

bool LeapIncrementalReconSession::executeDeferredStage2Recompute(const std::atomic<bool> *cancelFlag,
                                                                 QString *error) {
    QString valErr;
    if (!validateArtifactPipelineOptionsForModality(geom_.modality, options_.artifacts, &valErr)) {
        if (error) *error = valErr;
        return false;
    }

    const int nViews = header_.plannedProjectionCount;
    const int detRows = geom_.detRows;
    const int detCols = geom_.detCols;
    const std::size_t frameN = static_cast<std::size_t>(detRows) * detCols;
    std::vector<float> projStack(static_cast<std::size_t>(nViews) * frameN, 0.0f);
    std::vector<double> angles(static_cast<std::size_t>(nViews), 0.0);
    std::vector<float> rawBuf, attBuf;

    for (int i = 0; i < nViews; ++i) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            if (error) *error = QStringLiteral("Stage-2 full-scan recompute cancelled");
            return false;
        }
        CommittedProjectionRecord r;
        if (!source_->readProjectionRecord(i + 1, &r, error) ||
            !source_->loadProjectionPixels(i + 1, &rawBuf, error)) {
            return false;
        }
        // Normalize raw/corrected counts -> line integral WITHOUT applying SingleMaterialPoly twice
        const bool savedBhc = options_.artifacts.bhc.enabled;
        const auto savedMethod = options_.artifacts.bhc.method;
        // normalizeRawProjection applies SingleMaterialPoly if enabled; let LeapReconBackend handle BHC/iBHC/MAR cleanly.
        options_.artifacts.bhc.enabled = false;
        const bool normOk = normalizeRawProjection(rawBuf, r.appliedCorrections, &attBuf);
        options_.artifacts.bhc.enabled = savedBhc;
        options_.artifacts.bhc.method = savedMethod;
        if (!normOk) {
            if (error) *error = QStringLiteral("Stage-2 normalization failed on view #%1").arg(i + 1);
            return false;
        }
        angles[static_cast<std::size_t>(i)] = r.cumulativeAngleDeg;
        std::memcpy(projStack.data() + static_cast<std::size_t>(i) * frameN, attBuf.data(), frameN * sizeof(float));
    }

    // Apply full-scan RAR in projection domain if enabled
    if (options_.artifacts.ring.enabled && options_.artifacts.ring.method != RingRemovalMethod::None) {
        if (!applyRingRemovalToSlab(projStack.data(), nViews, detRows, detCols,
                                    options_.artifacts.ring, error)) {
            return false;
        }
    }

    // Reconstruct full volume via LeapReconBackend (runs SingleMaterial BHC / DualMaterial iBHC / FS-MAR / NMAR)
    ReconGeometry fullGeom = geom_;
    fullGeom.totalFrames = nViews;
    fullGeom.anglesDeg = angles;
    fullGeom.angularSpanDeg = header_.plannedAngularSpanDeg;
    fullGeom.filterKernel = options_.filterKernel;
    fullGeom.artifacts = options_.artifacts;
    fullGeom.artifacts.ring.enabled = false; // Already applied cleanly above

    LeapReconBackend leap;
    std::vector<float> fullVol;
    if (!leap.reconstructVolumeFromProjections(fullGeom, roi_, projStack, options_.hardwareProfile,
                                               &fullVol, nullptr, error)) {
        return false;
    }

    const std::size_t sliceN = static_cast<std::size_t>(nx_) * ny_;
    if (fullVol.size() != static_cast<std::size_t>(totalNz_) * sliceN) {
        if (error) *error = QStringLiteral("Stage-2 volume size mismatch");
        return false;
    }
    for (auto &sp : slabs_) {
        sp.accumVolume.resize(static_cast<std::size_t>(sp.zCount) * sliceN);
        std::memcpy(sp.accumVolume.data(),
                    fullVol.data() + static_cast<std::size_t>(sp.zStart) * sliceN,
                    static_cast<std::size_t>(sp.zCount) * sliceN * sizeof(float));
    }
    return true;
}

} // namespace ct::recon
