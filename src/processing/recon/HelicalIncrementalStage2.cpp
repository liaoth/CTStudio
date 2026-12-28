#include "processing/recon/HelicalIncrementalSession.h"

#include "processing/helical/HelicalKatsevichCpu.h"
#include "processing/recon/HelicalTrajectoryValidation.h"
#include "processing/recon/ReconSessionCheckpoint.h"

#include <algorithm>
#include <cmath>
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

bool HelicalIncrementalReconSession::trySolveAutoCorIfReady(int contiguousCount,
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
    if (slabs_.empty()) return true;

    // Earliest solvable condition for Helical: first probe Z slab's Katsevich window [kLo..kHi+1] arrived.
    const HelicalSlabPlan &probeSlab = slabs_.front();
    if (contiguousCount < probeSlab.reqAdjacentFrame1Based) {
        progress_.corRecord.status = CorSolveStatus::WaitingForCoverage;
        progress_.corRecord.note = QStringLiteral("Waiting for Helical probe Z window (%1 / %2 views)")
                                       .arg(contiguousCount)
                                       .arg(probeSlab.reqAdjacentFrame1Based);
        return true;
    }

    const int lo1 = probeSlab.reqViewLo1Based;
    const int hi1 = probeSlab.reqViewHi1Based;
    const int end1 = std::min(header_.plannedProjectionCount, hi1 + 1);
    const int count = end1 - lo1 + 1;
    if (count < 2) return true;

    const std::uint64_t reqBytes =
        static_cast<std::uint64_t>(count) * static_cast<std::uint64_t>(hParams_.detRows) *
        static_cast<std::uint64_t>(hParams_.detCols) * sizeof(float);
    if (options_.maxAutoCorMemoryBytesOverride > 0 && reqBytes > options_.maxAutoCorMemoryBytesOverride) {
        storeState(SessionRunState::MemoryInsufficient);
        pendingWork_.memoryInsufficient = true;
        pendingWork_.requiredMemoryBytes = reqBytes;
        pendingWork_.budgetMemoryBytes = options_.maxAutoCorMemoryBytesOverride;
        progress_.corRecord.note = QStringLiteral("Helical auto-COR memory pre-check failed (%1 > %2 bytes)")
                                       .arg(reqBytes)
                                       .arg(options_.maxAutoCorMemoryBytesOverride);
        pendingWork_.reasons.push_back(progress_.corRecord.note);
        writeStateFile(progress_.corRecord.note);
        return true;
    }

    std::vector<std::vector<float>> attViews(static_cast<std::size_t>(count));
    std::vector<double> viewAnglesRad(static_cast<std::size_t>(count), 0.0);
    std::vector<double> viewSrcZMm(static_cast<std::size_t>(count), 0.0);
    std::vector<float> rawBuf;
    for (int k = 0; k < count; ++k) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            if (error) *error = QStringLiteral("Helical auto-COR cancelled");
            return false;
        }
        CommittedProjectionRecord r;
        if (!source_->readProjectionRecord(lo1 + k, &r, error) ||
            !source_->loadProjectionPixels(lo1 + k, &rawBuf, error) ||
            !normalizeRawProjection(rawBuf, r.appliedCorrections, &attViews[static_cast<std::size_t>(k)])) {
            return false;
        }
        const bool ccw = (hParams_.rotationDir == RotationDirection::CounterClockwise);
        viewAnglesRad[static_cast<std::size_t>(k)] = (ccw ? -r.cumulativeAngleDeg : r.cumulativeAngleDeg) * kPi / 180.0;
        viewSrcZMm[static_cast<std::size_t>(k)] = header_.helical.sourceZFromSzMm(
            r.szMm, header_.plannedProjectionCount, hParams_.projsPerTurn);
    }

    const double probeZMm =
        roi_.zMinMm + (static_cast<double>(probeSlab.zStart) + 0.5 * static_cast<double>(probeSlab.zCount)) * hParams_.voxelSizeMm;
    const double basePrincipalU = header_.detector.principalPointOutputX;
    const double rangePx = std::max(0.5, options_.autoCorSearchRangePx);
    const double isoMmPerPx = (hParams_.sddMm > 1e-6) ? (hParams_.pixelSizeMm * hParams_.sodMm / hParams_.sddMm)
                                                      : hParams_.voxelSizeMm;
    auto safeRadiusForCor = [&](double uCor) {
        const double halfCols = std::min(uCor, static_cast<double>(hParams_.detCols - 1) - uCor);
        const double rDet = std::max(1.0, halfCols * isoMmPerPx);
        const double rRoi = 0.5 * std::min(roi_.xMaxMm - roi_.xMinMm, roi_.yMaxMm - roi_.yMinMm);
        return 0.94 * std::min(rDet, rRoi);
    };
    const double fixedSafeRadiusMm =
        std::min(safeRadiusForCor(basePrincipalU - rangePx), safeRadiusForCor(basePrincipalU + rangePx));

    const bool ccw = (hParams_.rotationDir == RotationDirection::CounterClockwise);
    const double bpYMin = ccw ? -roi_.yMaxMm : roi_.yMinMm;
    const helical::HelicalRoiBox sliceRoi{roi_.xMinMm, roi_.xMaxMm, bpYMin, ccw ? -roi_.yMinMm : roi_.yMaxMm,
                                          probeZMm, probeZMm + hParams_.voxelSizeMm};
    std::vector<float> filtered;
    std::vector<float> sliceBuf;

    auto evalScore = [&](double residualPx) -> double {
        helical::HelicalGeometryParams cand = hParams_;
        cand.uCorPx = basePrincipalU + residualPx;
        const helical::KatsevichTables tables = helical::buildKatsevichTables(cand, sliceRoi);
        sliceBuf.assign(static_cast<std::size_t>(nx_) * ny_, 0.0f);
        for (int k = 0; k < count - 1; ++k) {
            helical::filterPairKatsevichCpu(attViews[static_cast<std::size_t>(k)].data(),
                                            attViews[static_cast<std::size_t>(k + 1)].data(),
                                            cand, tables, cpuThreads_, &filtered);
            helical::backprojectViewCpu(filtered.data(),
                                        cand,
                                        viewAnglesRad[static_cast<std::size_t>(k)],
                                        viewSrcZMm[static_cast<std::size_t>(k)],
                                        roi_.xMinMm,
                                        bpYMin,
                                        probeZMm,
                                        cand.voxelSizeMm,
                                        nx_,
                                        ny_,
                                        1,
                                        tables.uCorPx,
                                        cpuThreads_,
                                        sliceBuf.data());
        }
        if (ccw) flipVolumeRowsY(sliceBuf.data(), nx_, ny_, 1);
        return computeScaleInvariantCorSharpness(
            sliceBuf, nx_, ny_, roi_.xMinMm, roi_.yMinMm, hParams_.voxelSizeMm, fixedSafeRadiusMm);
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
    progress_.corRecord.lastAttemptedContiguousView = contiguousCount;
    if (bestFineScore <= 0.0 || !interiorPeak || (minReqGain > 0.0 && peakGain < minReqGain)) {
        progress_.corRecord.status = CorSolveStatus::FailedLowConfidence;
        progress_.corRecord.confidence = peakGain;
        progress_.corRecord.solvedAtContiguousView = contiguousCount;
        progress_.corRecord.note = QStringLiteral("Helical auto-COR low confidence (interior=%1, gain=%2)")
                                       .arg(interiorPeak ? 1 : 0)
                                       .arg(peakGain, 0, 'f', 4);
        writeStateFile(progress_.corRecord.note);
        return true;
    }

    const double refinedResidual = parabolicSubpixelPeak(
        fineYs[static_cast<std::size_t>(bestIdx - 1)],
        fineXs[static_cast<std::size_t>(bestIdx)], fineYs[static_cast<std::size_t>(bestIdx)],
        fineXs[static_cast<std::size_t>(bestIdx + 1)], fineYs[static_cast<std::size_t>(bestIdx + 1)]);

    const double reuseTol = std::max(0.0, options_.corReuseTolerancePx);
    const double deltaFromProvisional = std::abs(refinedResidual - progress_.corRecord.provisionalCorResidualPx);
    const bool canReuseProvisional =
        (progress_.completedSlabs > 0) &&
        !pendingWork_.requiresFullRecompute &&
        (deltaFromProvisional <= reuseTol + 1e-9);

    if (canReuseProvisional) {
        hParams_.uCorPx = basePrincipalU + progress_.corRecord.provisionalCorResidualPx;
        progress_.reusableOfficialSlabsCompleted = progress_.completedSlabs;
        progress_.corRecord.reusedProvisionalAccumulation = true;
        progress_.corRecord.replayTriggered = false;
        progress_.corRecord.replayInProgress = false;
    } else {
        hParams_.uCorPx = basePrincipalU + refinedResidual;
        progress_.corRecord.reusedProvisionalAccumulation = false;
        if (progress_.completedSlabs > 0) {
            progress_.corRecord.replayTriggered = true;
            progress_.corRecord.replayInProgress = true;
            progress_.corRecord.replayCompletedViews = 0;
            progress_.corRecord.replayTotalViews = progress_.processedUpToIndex;
            progress_.completedSlabs = 0;
            progress_.reusableOfficialSlabsCompleted = 0;
            for (auto &sp : slabs_) {
                sp.completed = false;
                sp.volume.clear();
            }
        }
    }
    progress_.corRecord.status = CorSolveStatus::SolvedLocked;
    progress_.corRecord.centerSource = CorCenterSource::CurrentScanAutoConfirmed;
    progress_.corRecord.solvedCorResidualPx = refinedResidual;
    progress_.corRecord.confidence = peakGain;
    progress_.corRecord.solvedAtContiguousView = contiguousCount;
    progress_.corRecord.note = QStringLiteral("Helical auto-COR confirmed: residual=%1 px (uCor=%2 px, reused=%3, replay=%4, gain=%5)")
                                   .arg(refinedResidual, 0, 'f', 3)
                                   .arg(hParams_.uCorPx, 0, 'f', 3)
                                   .arg(canReuseProvisional ? 1 : 0)
                                   .arg(progress_.corRecord.replayTriggered ? 1 : 0)
                                   .arg(peakGain, 0, 'f', 4);
    pendingWork_.waitingForAutoCor = false;
    tryTransitionState(SessionRunState::WaitingForCor, SessionRunState::Active);
    writeStateFile(progress_.corRecord.note);
    return true;
}

bool HelicalIncrementalReconSession::computeStage2HelicalStripeCorrection(
    const std::atomic<bool> *cancelFlag, QString *error) {
    const int nViews = header_.plannedProjectionCount;
    const int rows = hParams_.detRows;
    const int cols = hParams_.detCols;
    const std::size_t frameN = static_cast<std::size_t>(rows) * cols;
    std::vector<double> meanImg(frameN, 0.0);
    std::vector<float> rawBuf, attBuf;
    stage2StripeDelta_.clear();
    const bool savedBhc = hParams_.bhcEnabled;
    const auto savedDir = hParams_.rotationDir;
    hParams_.bhcEnabled = false;
    hParams_.rotationDir = RotationDirection::Clockwise;

    for (int i = 0; i < nViews; ++i) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            hParams_.bhcEnabled = savedBhc;
            hParams_.rotationDir = savedDir;
            if (error) *error = QStringLiteral("Stage-2 Helical RAR cancelled");
            return false;
        }
        CommittedProjectionRecord r;
        if (!source_->readProjectionRecord(i + 1, &r, error) ||
            !source_->loadProjectionPixels(i + 1, &rawBuf, error) ||
            !normalizeRawProjection(rawBuf, r.appliedCorrections, &attBuf)) {
            hParams_.bhcEnabled = savedBhc;
            hParams_.rotationDir = savedDir;
            return false;
        }
        for (std::size_t p = 0; p < frameN; ++p) meanImg[p] += static_cast<double>(attBuf[p]);
    }
    hParams_.bhcEnabled = savedBhc;
    hParams_.rotationDir = savedDir;

    const double invN = 1.0 / static_cast<double>(std::max(1, nViews));
    const int rad = std::clamp(options_.artifacts.ring.radiusPx, 1, 32);
    const float strength = static_cast<float>(std::clamp(options_.artifacts.ring.strength, 0.0, 1.0));
    stage2StripeDelta_.assign(frameN, 0.0f);
    std::vector<float> win;
    win.reserve(static_cast<std::size_t>(2 * rad + 1));
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            win.clear();
            const int c0 = std::max(0, c - rad);
            const int c1 = std::min(cols - 1, c + rad);
            for (int k = c0; k <= c1; ++k) {
                win.push_back(static_cast<float>(meanImg[static_cast<std::size_t>(r) * cols + k] * invN));
            }
            const std::size_t mid = win.size() / 2;
            std::nth_element(win.begin(), win.begin() + static_cast<std::ptrdiff_t>(mid), win.end());
            const float curMean = static_cast<float>(meanImg[static_cast<std::size_t>(r) * cols + c] * invN);
            stage2StripeDelta_[static_cast<std::size_t>(r) * cols + c] = strength * (curMean - win[mid]);
        }
    }
    return true;
}

} // namespace ct::recon
