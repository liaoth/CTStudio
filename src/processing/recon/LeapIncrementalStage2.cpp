#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/HelicalIncrementalSession.h"
#include "processing/recon/LeapReconBackend.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconScheduler.h"
#include "processing/recon/ReconSessionCheckpoint.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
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

// Compute minimal detector row range [outRowLo, outRowHi] (inclusive) needed for cone-beam
// backprojection of voxels in [zMinMm, zMaxMm], avoiding full-detector 28+ GiB allocations.
void computeMinimalDetectorRowsForZRange(const ReconGeometry &geom,
                                         const ReconRoiBox &roi,
                                         double zMinMm,
                                         double zMaxMm,
                                         int *outRowLo,
                                         int *outRowHi) {
    const int detRows = std::max(1, geom.detRows);
    if (detRows <= 8 || geom.sodMm <= 1e-6 || geom.sddMm <= 1e-6 || geom.pixelHeightMm <= 1e-6) {
        *outRowLo = 0;
        *outRowHi = detRows - 1;
        return;
    }
    const double maxAbsX = std::max(std::abs(roi.xMinMm), std::abs(roi.xMaxMm));
    const double maxAbsY = std::max(std::abs(roi.yMinMm), std::abs(roi.yMaxMm));
    const double rMax = std::min(0.85 * geom.sodMm, std::hypot(maxAbsX, maxAbsY));
    const double lMin = std::max(1e-3, geom.sodMm - rMax);
    const double lMax = geom.sodMm + rMax;

    const double vLoMm = std::min(zMinMm * geom.sddMm / lMin, zMinMm * geom.sddMm / lMax);
    const double vHiMm = std::max(zMaxMm * geom.sddMm / lMin, zMaxMm * geom.sddMm / lMax);
    const double tiltMarginMm =
        (std::abs(geom.detectorTiltDeg) > 1e-4)
            ? (std::abs(std::sin(geom.detectorTiltDeg * kPi / 180.0)) * 0.5 * geom.detCols * geom.pixelWidthMm)
            : 0.0;

    int rLo = static_cast<int>(std::floor(geom.vCenterPx + (vLoMm - tiltMarginMm) / geom.pixelHeightMm)) - 4;
    int rHi = static_cast<int>(std::ceil(geom.vCenterPx + (vHiMm + tiltMarginMm) / geom.pixelHeightMm)) + 4;
    rLo = std::clamp(rLo, 0, detRows - 1);
    rHi = std::clamp(rHi, rLo, detRows - 1);
    while (rHi - rLo + 1 < std::min(detRows, 6)) {
        if (rLo > 0) --rLo;
        if (rHi + 1 < detRows) ++rHi;
    }
    *outRowLo = rLo;
    *outRowHi = rHi;
}

std::uint64_t resolvePhaseMemoryBudgetBytes(std::uint64_t explicitOverrideBytes) {
    if (explicitOverrideBytes > 0) return explicitOverrideBytes;
    const HardwareCaps caps = probeUnifiedHardwareCaps();
    const std::uint64_t avail = (caps.freeRamBytes > 0) ? caps.freeRamBytes : caps.totalRamBytes;
    if (avail == 0) return 4ULL * 1024ULL * 1024ULL * 1024ULL;
    return std::max<std::uint64_t>(128ULL * 1024ULL * 1024ULL, (avail * 65ULL) / 100ULL);
}

} // namespace

bool LeapIncrementalReconSession::trySolveAutoCorIfReady(int contiguousCount,
                                                         const std::atomic<bool> *cancelFlag,
                                                         QString *error) {
    if (progress_.corRecord.status == CorSolveStatus::NotRequired ||
        progress_.corRecord.status == CorSolveStatus::SolvedLocked) {
        return true;
    }
    if (progress_.corRecord.status == CorSolveStatus::FailedLowConfidence &&
        contiguousCount <= progress_.corRecord.lastAttemptedContiguousView) {
        return true;
    }
    if (contiguousCount < 4) {
        progress_.corRecord.status = CorSolveStatus::WaitingForCoverage;
        progress_.corRecord.note = QStringLiteral("Waiting for at least 4 contiguous views for auto-COR");
        return true;
    }

    // Read all contiguous angles 1..contiguousCount and verify REAL unwrapped angular coverage,
    // direction monotonicity, absence of stuck/duplicate angles, and absence of interior gaps.
    // NEVER allow contiguousCount == plannedProjectionCount to bypass actual angular coverage!
    std::vector<double> angles(static_cast<std::size_t>(contiguousCount), 0.0);
    for (int i = 0; i < contiguousCount; ++i) {
        CommittedProjectionRecord r;
        if (!source_->readProjectionRecord(i + 1, &r, error)) return false;
        angles[static_cast<std::size_t>(i)] = r.cumulativeAngleDeg;
    }

    const AngularCoverageReport cov = evaluateMeasuredAngularCoverage(
        angles, header_.rotationDir, header_.plannedAngularSpanDeg,
        header_.plannedProjectionCount, header_.validationPolicy.maxAllowedAngularGapDeg);
    progress_.corRecord.measuredCoveredSpanDeg = cov.effectiveSpanDeg;
    progress_.corRecord.maxObservedGapDeg = cov.maxObservedGapDeg;

    if (!cov.validSequence) {
        progress_.corRecord.status = CorSolveStatus::WaitingForCoverage;
        progress_.corRecord.lastAttemptedContiguousView = contiguousCount;
        progress_.corRecord.lastAttemptedSpanDeg = cov.effectiveSpanDeg;
        progress_.corRecord.note = QStringLiteral("Invalid angular sequence for auto-COR: %1").arg(cov.diagnosticReason);
        writeStateFile(progress_.corRecord.note);
        return true;
    }

    const double tauMm = geom_.txOffset.effectiveTauMm();
    const bool isTxOffset = geom_.offsetScan || (std::abs(tauMm) > 1e-4);

    // Earliest solvable measured angular coverage threshold by scan mode:
    //   - TX-offset CBCT: full 360 deg (compatible with non-repeating open-360 sequence via effectiveSpanDeg)
    //   - Circular CBCT: >= 180 deg + full fan angle
    const double halfDetMm = 0.5 * static_cast<double>(geom_.detCols) * geom_.pixelWidthMm;
    const double fullFanDeg = 2.0 * std::atan(halfDetMm / std::max(1.0, geom_.sddMm)) * 180.0 / kPi;
    const double requiredDeg = isTxOffset ? 359.5 : std::min(355.0, 180.0 + fullFanDeg);

    if (cov.effectiveSpanDeg + 1e-3 < requiredDeg) {
        progress_.corRecord.status = CorSolveStatus::WaitingForCoverage;
        progress_.corRecord.note = QStringLiteral("Waiting for measured COR angular coverage (%1 / %2 deg, views=%3)")
                                       .arg(cov.effectiveSpanDeg, 0, 'f', 1)
                                       .arg(requiredDeg, 0, 'f', 1)
                                       .arg(contiguousCount);
        return true;
    }

    if (pauseRequested_.load(std::memory_order_acquire)) {
        return parkAtSafeBoundary(SessionExecutionPhase::AutoCorProbe, ResumeGranularity::StageRestart,
                                  QStringLiteral("Paused before Auto-COR probe (resumes from stage entry)"), error);
    }
    setCurrentPhase(SessionExecutionPhase::AutoCorProbe, /*nonInterruptible=*/true,
                    QStringLiteral("Probe-row Auto-COR sweep runs per stage; yields cleanly before fine sweep or on completion"));

    // Compute minimal detector rows needed for probeZ to avoid allocating full-detector projStack!
    const int nViews = contiguousCount;
    const int detRows = geom_.detRows;
    const int detCols = geom_.detCols;
    const double probeZ = 0.5 * (roi_.zMinMm + roi_.zMaxMm);
    int rowLo = 0, rowHi = detRows - 1;
    computeMinimalDetectorRowsForZRange(geom_, roi_,
                                        probeZ - 0.5 * geom_.voxelHeightMm,
                                        probeZ + 0.5 * geom_.voxelHeightMm,
                                        &rowLo, &rowHi);
    const int subRows = rowHi - rowLo + 1;

    // Peak memory pre-check BEFORE allocating probe-row projection slab + work buffers.
    const std::uint64_t slabProjBytes =
        static_cast<std::uint64_t>(nViews) * static_cast<std::uint64_t>(subRows) *
        static_cast<std::uint64_t>(detCols) * sizeof(float);
    const std::uint64_t singleFrameBytes =
        static_cast<std::uint64_t>(detRows) * static_cast<std::uint64_t>(detCols) * sizeof(float) * 2ULL;
    const std::uint64_t sliceBytes =
        static_cast<std::uint64_t>(nx_) * static_cast<std::uint64_t>(ny_) * sizeof(float) * 2ULL;
    // Account for offset-scan padded projection buffer when TX offset is active
    const std::uint64_t paddedProjBytes = isTxOffset ? (slabProjBytes * 2ULL) : 0ULL;
    const std::uint64_t requiredBytes = slabProjBytes + paddedProjBytes + singleFrameBytes + sliceBytes;
    const std::uint64_t budgetBytes = resolvePhaseMemoryBudgetBytes(options_.maxAutoCorMemoryBytesOverride);

    if (requiredBytes > budgetBytes) {
        storeState(SessionRunState::MemoryInsufficient);
        pendingWork_.memoryInsufficient = true;
        pendingWork_.requiredMemoryBytes = requiredBytes;
        pendingWork_.budgetMemoryBytes = budgetBytes;
        const QString msg = QStringLiteral("Auto-COR memory pre-check failed: requires %1 MiB > budget %2 MiB (probeRows=%3/%4); archived projections preserved, publish blocked")
                                .arg(static_cast<double>(requiredBytes) / (1024.0 * 1024.0), 0, 'f', 2)
                                .arg(static_cast<double>(budgetBytes) / (1024.0 * 1024.0), 0, 'f', 2)
                                .arg(subRows)
                                .arg(detRows);
        pendingWork_.reasons.push_back(msg);
        progress_.corRecord.note = msg;
        writeStateFile(msg);
        return true;
    }

    const std::size_t subFrameN = static_cast<std::size_t>(subRows) * detCols;
    std::vector<float> projSlab;
    try {
        projSlab.assign(static_cast<std::size_t>(nViews) * subFrameN, 0.0f);
    } catch (const std::bad_alloc &) {
        storeState(SessionRunState::MemoryInsufficient);
        pendingWork_.memoryInsufficient = true;
        pendingWork_.requiredMemoryBytes = requiredBytes;
        pendingWork_.budgetMemoryBytes = budgetBytes;
        progress_.corRecord.note = QStringLiteral("Auto-COR allocation failed (std::bad_alloc); archived projections preserved");
        pendingWork_.reasons.push_back(progress_.corRecord.note);
        writeStateFile(progress_.corRecord.note);
        return true;
    }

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
        std::memcpy(projSlab.data() + static_cast<std::size_t>(i) * subFrameN,
                    attBuf.data() + static_cast<std::size_t>(rowLo) * detCols,
                    subFrameN * sizeof(float));
    }

    // Search strictly around optical principalPointOutputX while keeping TX `tau` FIXED!
    // Never double-count principal point, ROI crop, or TX stage translation into corResidualPx.
    const double basePrincipalU = header_.detector.principalPointOutputX;
    ReconGeometry evalGeom = geom_;
    evalGeom.detRows = subRows;
    evalGeom.vCenterPx = geom_.vCenterPx - static_cast<double>(rowLo);
    evalGeom.totalFrames = nViews;
    evalGeom.anglesDeg = angles;
    evalGeom.angularSpanDeg = cov.unwrappedSpanDeg;
    evalGeom.artifacts = {};

    const double rangePx = std::max(0.5, options_.autoCorSearchRangePx);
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
            evalGeom, roi_, projSlab, probeZ, options_.hardwareProfile, cancelFlag);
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
    if (pauseRequested_.load(std::memory_order_acquire)) {
        return parkAtSafeBoundary(SessionExecutionPhase::AutoCorProbe, ResumeGranularity::StageRestart,
                                  QStringLiteral("Paused between Auto-COR coarse and fine sweep (StageRestart)"), error);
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

    progress_.corRecord.lastAttemptedContiguousView = contiguousCount;
    progress_.corRecord.lastAttemptedSpanDeg = cov.effectiveSpanDeg;

    if (bestFineScore <= 0.0 || !interiorPeak || (minReqGain > 0.0 && peakGain < minReqGain)) {
        progress_.corRecord.status = CorSolveStatus::FailedLowConfidence;
        progress_.corRecord.confidence = peakGain;
        progress_.corRecord.solvedAtContiguousView = contiguousCount;
        progress_.corRecord.note = QStringLiteral("Auto-COR low confidence at %1 views/%2 deg (interior=%3, gain=%4, minReq=%5); will retry when more valid views arrive")
                                       .arg(contiguousCount)
                                       .arg(cov.effectiveSpanDeg, 0, 'f', 1)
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
    // Evaluate reuse criteria: if provisional accumulation already exists and solved COR agrees
    // within corReuseTolerancePx (with identical geometry & weights, no full-scan artifact recompute),
    // promote provisional accumulator directly; otherwise discard & mark for full replay from view 1!
    const double reuseTol = std::max(0.0, options_.corReuseTolerancePx);
    const double deltaFromProvisional = std::abs(refinedResidual - progress_.corRecord.provisionalCorResidualPx);
    const bool canReuseProvisional =
        (progress_.processedUpToIndex > 0) &&
        !pendingWork_.requiresFullRecompute &&
        (deltaFromProvisional <= reuseTol + 1e-9);

    if (canReuseProvisional) {
        // Keep exact verified provisional uCorPx so views 1..N share identical geometry (zero mixing).
        geom_.uCorPx = basePrincipalU + progress_.corRecord.provisionalCorResidualPx;
        progress_.reusableOfficialViewsCommitted = progress_.processedUpToIndex;
        progress_.corRecord.reusedProvisionalAccumulation = true;
        progress_.corRecord.replayTriggered = false;
        progress_.corRecord.replayInProgress = false;
    } else {
        geom_.uCorPx = basePrincipalU + refinedResidual;
        progress_.corRecord.reusedProvisionalAccumulation = false;
        if (progress_.processedUpToIndex > 0) {
            progress_.corRecord.replayTriggered = true;
            progress_.corRecord.replayInProgress = true;
            progress_.corRecord.replayCompletedViews = 0;
            progress_.corRecord.replayTotalViews = progress_.processedUpToIndex;
            progress_.processedUpToIndex = 0;
            progress_.reusableOfficialViewsCommitted = 0;
            for (auto &sp : slabs_) {
                if (!sp.accumVolume.empty()) {
                    std::fill(sp.accumVolume.begin(), sp.accumVolume.end(), 0.0f);
                }
            }
        }
    }
    progress_.corRecord.status = CorSolveStatus::SolvedLocked;
    progress_.corRecord.centerSource = CorCenterSource::CurrentScanAutoConfirmed;
    progress_.corRecord.solvedCorResidualPx = refinedResidual;
    progress_.corRecord.confidence = peakGain;
    progress_.corRecord.solvedAtContiguousView = contiguousCount;
    progress_.corRecord.note =
        QStringLiteral("Auto-COR confirmed: residual=%1 px (uCor=%2 px, tau=%3 mm, reused=%4, replay=%5, probeRows=%6/%7, gain=%8)")
            .arg(refinedResidual, 0, 'f', 3)
            .arg(geom_.uCorPx, 0, 'f', 3)
            .arg(tauMm, 0, 'f', 3)
            .arg(canReuseProvisional ? 1 : 0)
            .arg(progress_.corRecord.replayTriggered ? 1 : 0)
            .arg(subRows)
            .arg(detRows)
            .arg(peakGain, 0, 'f', 4);
    pendingWork_.waitingForAutoCor = false;
    tryTransitionState(SessionRunState::WaitingForCor, SessionRunState::Active);
    setCurrentPhase(SessionExecutionPhase::Idle, false);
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
    const std::size_t sliceN = static_cast<std::size_t>(nx_) * ny_;
    const std::uint64_t budgetBytes = resolvePhaseMemoryBudgetBytes(options_.maxStage2MemoryBytesOverride);
    const std::uint64_t singleFrameBytes =
        static_cast<std::uint64_t>(detRows) * static_cast<std::uint64_t>(detCols) * sizeof(float) * 2ULL;

    const bool needsFullVolumetric3D =
        (options_.artifacts.mar.enabled && options_.artifacts.mar.method != MetalArtifactMethod::None) ||
        (options_.artifacts.bhc.enabled && options_.artifacts.bhc.method == BeamHardeningMethod::DualMaterialIterative);

    // Collect view angles once
    std::vector<double> angles(static_cast<std::size_t>(nViews), 0.0);
    for (int i = 0; i < nViews; ++i) {
        CommittedProjectionRecord r;
        if (!source_->readProjectionRecord(i + 1, &r, error)) return false;
        angles[static_cast<std::size_t>(i)] = r.cumulativeAngleDeg;
    }

    auto markMemoryInsufficient = [&](std::uint64_t reqBytes, const QString &detail) {
        storeState(SessionRunState::MemoryInsufficient);
        pendingWork_.memoryInsufficient = true;
        pendingWork_.requiredMemoryBytes = reqBytes;
        pendingWork_.budgetMemoryBytes = budgetBytes;
        const QString msg = QStringLiteral("Stage-2 recompute memory pre-check failed (%1): requires %2 MiB > budget %3 MiB; archived projections preserved, publish blocked")
                                .arg(detail)
                                .arg(static_cast<double>(reqBytes) / (1024.0 * 1024.0), 0, 'f', 2)
                                .arg(static_cast<double>(budgetBytes) / (1024.0 * 1024.0), 0, 'f', 2);
        pendingWork_.reasons.push_back(msg);
        if (error) *error = msg;
        writeStateFile(msg);
    };

    LeapReconBackend leap;
    std::vector<float> rawBuf, attBuf;

    // Path A: Projection-domain Stage-2 (RAR / SingleMaterial BHC) -> process Z-slab by Z-slab,
    // reading ONLY each slab's required detector rows instead of allocating a 28+ GiB full projStack!
    if (!needsFullVolumetric3D) {
        setCurrentPhase(SessionExecutionPhase::Stage2SlabRar, false);
        for (int sIdx = stage2CompletedSlabCount_; sIdx < static_cast<int>(slabs_.size()); ++sIdx) {
            if (pauseRequested_.load(std::memory_order_acquire)) {
                parkAtSafeBoundary(SessionExecutionPhase::Stage2SlabRar, ResumeGranularity::InPlaceSlabBoundary,
                                   QStringLiteral("Paused Stage-2 slab RAR after %1/%2 slabs")
                                       .arg(stage2CompletedSlabCount_)
                                       .arg(slabs_.size()),
                                   error);
                return false;
            }
            auto &sp = slabs_[static_cast<std::size_t>(sIdx)];
            const double slabZMin = roi_.zMinMm + static_cast<double>(sp.zStart) * geom_.voxelHeightMm;
            const double slabZMax = roi_.zMinMm + static_cast<double>(sp.zStart + sp.zCount) * geom_.voxelHeightMm;
            int rowLo = 0, rowHi = detRows - 1;
            computeMinimalDetectorRowsForZRange(geom_, roi_, slabZMin, slabZMax, &rowLo, &rowHi);
            const int subRows = rowHi - rowLo + 1;

            const std::uint64_t slabProjBytes =
                static_cast<std::uint64_t>(nViews) * static_cast<std::uint64_t>(subRows) *
                static_cast<std::uint64_t>(detCols) * sizeof(float);
            const std::uint64_t slabVolBytes =
                static_cast<std::uint64_t>(sp.zCount) * sliceN * sizeof(float);
            const std::uint64_t reqBytes = slabProjBytes + slabVolBytes + singleFrameBytes;
            if (reqBytes > budgetBytes) {
                markMemoryInsufficient(reqBytes, QStringLiteral("slab #%1, rows=%2/%3").arg(sp.slabIndex).arg(subRows).arg(detRows));
                return false;
            }

            const std::size_t subFrameN = static_cast<std::size_t>(subRows) * detCols;
            std::vector<float> slabProj;
            try {
                slabProj.assign(static_cast<std::size_t>(nViews) * subFrameN, 0.0f);
            } catch (const std::bad_alloc &) {
                markMemoryInsufficient(reqBytes, QStringLiteral("slab #%1 bad_alloc").arg(sp.slabIndex));
                return false;
            }

            for (int i = 0; i < nViews; ++i) {
                if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                    if (error) *error = QStringLiteral("Stage-2 slab recompute cancelled");
                    return false;
                }
                CommittedProjectionRecord r;
                if (!source_->readProjectionRecord(i + 1, &r, error) ||
                    !source_->loadProjectionPixels(i + 1, &rawBuf, error)) {
                    return false;
                }
                const bool savedBhc = options_.artifacts.bhc.enabled;
                options_.artifacts.bhc.enabled = false;
                const bool normOk = normalizeRawProjection(rawBuf, r.appliedCorrections, &attBuf);
                options_.artifacts.bhc.enabled = savedBhc;
                if (!normOk) {
                    if (error) *error = QStringLiteral("Stage-2 normalization failed on view #%1").arg(i + 1);
                    return false;
                }
                std::memcpy(slabProj.data() + static_cast<std::size_t>(i) * subFrameN,
                            attBuf.data() + static_cast<std::size_t>(rowLo) * detCols,
                            subFrameN * sizeof(float));
            }

            if (options_.artifacts.ring.enabled && options_.artifacts.ring.method != RingRemovalMethod::None) {
                if (!applyRingRemovalToSlab(slabProj.data(), nViews, subRows, detCols,
                                            options_.artifacts.ring, error)) {
                    return false;
                }
            }

            ReconGeometry slabGeom = geom_;
            slabGeom.detRows = subRows;
            slabGeom.vCenterPx = geom_.vCenterPx - static_cast<double>(rowLo);
            slabGeom.totalFrames = nViews;
            slabGeom.anglesDeg = angles;
            slabGeom.angularSpanDeg = header_.plannedAngularSpanDeg;
            slabGeom.filterKernel = options_.filterKernel;
            slabGeom.artifacts = options_.artifacts;
            slabGeom.artifacts.ring.enabled = false;

            ReconRoiBox slabRoi = roi_;
            slabRoi.zMinMm = slabZMin;
            slabRoi.zMaxMm = slabZMax;

            std::vector<float> slabVol;
            if (!leap.reconstructVolumeFromProjections(slabGeom, slabRoi, slabProj, options_.hardwareProfile,
                                                       &slabVol, nullptr, error)) {
                return false;
            }
            if (slabVol.size() < static_cast<std::size_t>(sp.zCount) * sliceN) {
                if (error) *error = QStringLiteral("Stage-2 slab volume size mismatch");
                return false;
            }
            sp.accumVolume.assign(slabVol.begin(),
                                  slabVol.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(sp.zCount) * sliceN));
            stage2CompletedSlabCount_ = sIdx + 1;
            saveCurrentCheckpoint(SessionExecutionPhase::Stage2SlabRar, ResumeGranularity::InPlaceSlabBoundary, loadState());
            if (pauseRequested_.load(std::memory_order_acquire) &&
                stage2CompletedSlabCount_ < static_cast<int>(slabs_.size())) {
                parkAtSafeBoundary(SessionExecutionPhase::Stage2SlabRar, ResumeGranularity::InPlaceSlabBoundary,
                                   QStringLiteral("Paused Stage-2 slab RAR at safe boundary %1/%2")
                                       .arg(stage2CompletedSlabCount_)
                                       .arg(slabs_.size()),
                                   error);
                return false;
            }
        }
        setCurrentPhase(SessionExecutionPhase::Idle, false);
        return true;
    }

    // Path B: Volumetric Stage-2 (DualMaterial iBHC / FS-MAR / NMAR) requires full 3D forward projection.
    // Non-interruptible once launched; check pause cleanly BEFORE starting (reports StageRestart).
    if (pauseRequested_.load(std::memory_order_acquire)) {
        parkAtSafeBoundary(SessionExecutionPhase::Stage2VolumetricMarBhc, ResumeGranularity::StageRestart,
                           QStringLiteral("Paused before non-interruptible volumetric MAR/iBHC stage (StageRestart)"),
                           error);
        return false;
    }
    setCurrentPhase(SessionExecutionPhase::Stage2VolumetricMarBhc, /*nonInterruptible=*/true,
                    QStringLiteral("Volumetric 3D MAR/iBHC solver cannot pause mid-iteration; finishes atomically then yields"));
    const std::uint64_t fullProjBytes =
        static_cast<std::uint64_t>(nViews) * static_cast<std::uint64_t>(detRows) *
        static_cast<std::uint64_t>(detCols) * sizeof(float);
    const std::uint64_t fullVolBytes =
        static_cast<std::uint64_t>(totalNz_) * sliceN * sizeof(float) * 2ULL;
    const std::uint64_t reqBytes = fullProjBytes + fullVolBytes + singleFrameBytes;
    if (reqBytes > budgetBytes) {
        markMemoryInsufficient(reqBytes, QStringLiteral("volumetric MAR/iBHC full-stack"));
        return false;
    }

    const std::size_t frameN = static_cast<std::size_t>(detRows) * detCols;
    std::vector<float> projStack;
    try {
        projStack.assign(static_cast<std::size_t>(nViews) * frameN, 0.0f);
    } catch (const std::bad_alloc &) {
        markMemoryInsufficient(reqBytes, QStringLiteral("volumetric MAR/iBHC bad_alloc"));
        return false;
    }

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
        const bool savedBhc = options_.artifacts.bhc.enabled;
        options_.artifacts.bhc.enabled = false;
        const bool normOk = normalizeRawProjection(rawBuf, r.appliedCorrections, &attBuf);
        options_.artifacts.bhc.enabled = savedBhc;
        if (!normOk) {
            if (error) *error = QStringLiteral("Stage-2 normalization failed on view #%1").arg(i + 1);
            return false;
        }
        std::memcpy(projStack.data() + static_cast<std::size_t>(i) * frameN, attBuf.data(), frameN * sizeof(float));
    }

    if (options_.artifacts.ring.enabled && options_.artifacts.ring.method != RingRemovalMethod::None) {
        if (!applyRingRemovalToSlab(projStack.data(), nViews, detRows, detCols,
                                    options_.artifacts.ring, error)) {
            return false;
        }
    }

    ReconGeometry fullGeom = geom_;
    fullGeom.totalFrames = nViews;
    fullGeom.anglesDeg = angles;
    fullGeom.angularSpanDeg = header_.plannedAngularSpanDeg;
    fullGeom.filterKernel = options_.filterKernel;
    fullGeom.artifacts = options_.artifacts;
    fullGeom.artifacts.ring.enabled = false;

    std::vector<float> fullVol;
    if (!leap.reconstructVolumeFromProjections(fullGeom, roi_, projStack, options_.hardwareProfile,
                                               &fullVol, nullptr, error)) {
        return false;
    }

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
    stage2CompletedSlabCount_ = static_cast<int>(slabs_.size());
    setCurrentPhase(SessionExecutionPhase::Idle, false);
    return true;
}

bool LeapIncrementalReconSession::copySliceFloat32(int iz, std::vector<float> *outSlice) const {
    if (!outSlice || iz < 0 || iz >= totalNz_) return false;
    for (const auto &sp : slabs_) {
        if (iz >= sp.zStart && iz < sp.zStart + sp.zCount) {
            if (sp.accumVolume.empty()) return false;
            const std::size_t sliceN = static_cast<std::size_t>(nx_) * ny_;
            const int localZ = iz - sp.zStart;
            outSlice->resize(sliceN);
            std::memcpy(outSlice->data(),
                        sp.accumVolume.data() + static_cast<std::size_t>(localZ) * sliceN,
                        sliceN * sizeof(float));
            return true;
        }
    }
    return false;
}

std::unique_ptr<IIncrementalReconSession> createIncrementalReconSession(ReconModality modality) {
    if (modality == ReconModality::Helical) {
        return std::make_unique<HelicalIncrementalReconSession>();
    }
    if (modality == ReconModality::ConeBeam) {
        return std::make_unique<LeapIncrementalReconSession>();
    }
    return nullptr;
}

} // namespace ct::recon
