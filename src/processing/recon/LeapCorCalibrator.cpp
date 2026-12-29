#include "processing/recon/LeapReconBackend.h"
#include "processing/recon/LeapLaminographySolver.h"
#include "processing/recon/LeapPhase2Solvers.h"
#include "processing/recon/LeapReconInternal.h"

#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalProjectionCache.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconPhase2Helpers.h"
#include "processing/recon/ReconScheduler.h"
#include "processing/recon/ReconSessionTypes.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

// Include LEAP headers AFTER Qt/STL headers so LEAP math macros cannot collide with Qt templates.
#include "tomographic_models.h"

namespace ct::recon {
namespace {

void scoreSliceSharpnessAndTv(const std::vector<float> &pix, int w, int h,
                              double xMinMm, double yMinMm, double voxMm, double safeRadiusMm,
                              double *sharpOut, double *tvOut) {
    double rawGradSq = 0.0;
    double rawTv = 0.0;
    *sharpOut = computeScaleInvariantCorSharpness(
        pix, w, h, xMinMm, yMinMm, voxMm, safeRadiusMm, &rawGradSq, &rawTv);
    *tvOut = rawTv;
}

void buildThumbnail(const std::vector<float> &src, int w, int h,
                    int maxDim, std::vector<float> *dst, int *tw, int *th) {
    const int scale = std::max(1, std::max(w, h) / std::max(16, maxDim));
    *tw = std::max(1, w / scale);
    *th = std::max(1, h / scale);
    dst->assign(static_cast<std::size_t>(*tw) * static_cast<std::size_t>(*th), 0.0f);
    for (int y = 0; y < *th; ++y) {
        const int sy = std::min(h - 1, y * scale);
        for (int x = 0; x < *tw; ++x) {
            const int sx = std::min(w - 1, x * scale);
            (*dst)[static_cast<std::size_t>(y) * (*tw) + x] = src[static_cast<std::size_t>(sy) * w + sx];
        }
    }
}

double estimateCoarseCorByConjugatePair(const std::vector<float> &projSlab,
                                        int numAngles,
                                        int subRows,
                                        int detCols,
                                        const std::vector<double> &anglesDeg,
                                        double initialCenterPx) {
    if (numAngles < 2 || subRows <= 0 || detCols < 16) return initialCenterPx;
    const double a0 = anglesDeg.front();
    int oppIdx = -1;
    double bestDiff = 1e9;
    for (int i = 1; i < numAngles; ++i) {
        double d = std::fmod(std::abs(anglesDeg[static_cast<std::size_t>(i)] - a0), 360.0);
        const double err = std::abs(d - 180.0);
        if (err < bestDiff) {
            bestDiff = err;
            oppIdx = i;
        }
    }
    if (oppIdx < 0 || bestDiff > 8.0) return initialCenterPx;

    const std::size_t viewStride = static_cast<std::size_t>(subRows) * static_cast<std::size_t>(detCols);
    const int rMid = subRows / 2;
    const float *row0 = projSlab.data() + static_cast<std::size_t>(rMid) * detCols;
    const float *row1 = projSlab.data() + static_cast<std::size_t>(oppIdx) * viewStride +
                        static_cast<std::size_t>(rMid) * detCols;

    // 1. Global attenuation center-of-mass midpoint across full detector width [0..detCols-1]
    //    so severely cropped headerless TIFF/RAW projections (>60 px horizontal offset) are caught.
    auto rowCom = [&](const float *row, double *outCom) -> bool {
        double maxAtt = 0.0;
        for (int c = 0; c < detCols; ++c) maxAtt = std::max(maxAtt, static_cast<double>(row[c]));
        if (maxAtt < 0.06) return false;
        const int bw = std::min(8, std::max(2, detCols / 100));
        double edgeMax = 0.0;
        for (int c = 0; c < bw; ++c) {
            edgeMax = std::max(edgeMax, static_cast<double>(row[c]));
            edgeMax = std::max(edgeMax, static_cast<double>(row[detCols - 1 - c]));
        }
        if (edgeMax > 0.35 * maxAtt) return false; // Skip laterally truncated view
        const double thresh = std::max(0.05, 0.15 * maxAtt);
        double wSum = 0.0, xwSum = 0.0;
        for (int c = 0; c < detCols; ++c) {
            const double a = static_cast<double>(row[c]);
            if (a > thresh) {
                wSum += a;
                xwSum += a * static_cast<double>(c);
            }
        }
        if (wSum <= 1e-4) return false;
        *outCom = xwSum / wSum;
        return true;
    };

    std::vector<double> anchors;
    anchors.push_back(initialCenterPx);
    double c0 = 0.0, c1 = 0.0;
    if (rowCom(row0, &c0) && rowCom(row1, &c1)) {
        const double comMid = 0.5 * (c0 + c1);
        if (comMid >= 0.10 * detCols && comMid <= 0.90 * detCols) {
            anchors.push_back(comMid);
        }
    }

    const double maxShift = std::min(80.0, 0.25 * static_cast<double>(detCols));
    double bestCor = initialCenterPx;
    double bestErr = 1e30;
    const int cLo = std::max(2, detCols / 16);
    const int cHi = detCols - cLo;
    for (double anchor : anchors) {
        const double lo = std::max(0.10 * detCols, anchor - maxShift);
        const double hi = std::min(0.90 * detCols, anchor + maxShift);
        for (double cand = lo; cand <= hi; cand += 1.0) {
            double errSum = 0.0;
            int cnt = 0;
            for (int c = cLo; c < cHi; c += 2) {
                const int m = static_cast<int>(std::llround(2.0 * cand - static_cast<double>(c)));
                if (m < 0 || m >= detCols) continue;
                const double d = static_cast<double>(row0[c]) - static_cast<double>(row1[m]);
                errSum += d * d;
                ++cnt;
            }
            if (cnt > std::max(16, detCols / 8)) {
                const double mse = errSum / static_cast<double>(cnt);
                if (mse < bestErr) {
                    bestErr = mse;
                    bestCor = cand;
                }
            }
        }
    }
    return bestCor;
}

} // namespace

CorSearchResult LeapReconBackend::calibrateCor(
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    const CorSearchOptions &opts,
    HardwareProfile profile,
    const std::atomic<bool> *cancelFlag,
    const ProgressCallback &progressCb) const {
    CorSearchResult res;
    const auto t0 = std::chrono::steady_clock::now();

    if (geom.modality == ReconModality::Helical) {
        res.errorText = QStringLiteral("Unavailable: LEAP COR calibration supports CBCT, Fan-Beam, and Laminography.");
        return res;
    }
    if (!info.valid || info.framePaths.isEmpty()) {
        res.errorText = QStringLiteral("Invalid CT dataset");
        return res;
    }
    const bool isSinogram2D = (geom.modality == ReconModality::FanBeam &&
                               geom.fanInputLayout == FanInputLayout::SingleSinogram2D);
    if ((!isSinogram2D && !validateDarkFlatFields(geom, darkField, airField, &res.errorText)) ||
        !validateArtifactPipelineOptionsForModality(geom.modality, geom.artifacts, &res.errorText)) {
        return res;
    }

    const int bin = std::clamp(opts.previewBinFactor, 1, 4);
    const double voxW = geom.voxelWidthMm * static_cast<double>(bin);
    // LEAP non-axially-aligned modular beam requires cubic voxels.
    const double voxH = (geom.modality == ReconModality::Laminography) ? voxW : geom.voxelHeightMm;
    const int nx = std::max(16, roi.nx(voxW));
    const int ny = std::max(16, roi.ny(voxW));
    const int numAngles = isSinogram2D
                              ? std::max(2, geom.totalFrames)
                              : std::min(geom.totalFrames, static_cast<int>(info.framePaths.size()));
    ReconGeometry effGeom = geom;
    effGeom.totalFrames = numAngles;
    if (isSinogram2D) {
        effGeom.detRows = 1;
        effGeom.vCenterPx = 0.0;
    }
    if (static_cast<int>(effGeom.anglesDeg.size()) > numAngles) {
        effGeom.anglesDeg.resize(static_cast<std::size_t>(numAngles));
    }

    const HardwareCaps caps = probeUnifiedHardwareCaps();
    const HardwareSchedule sched = computeUnifiedHardwareSchedule(caps, effGeom, roi, profile);
    const bool useGpu = !forceCpu_ && sched.useGpu && !sched.activeGpuIds.empty();
    const int gpuId = useGpu ? sched.activeGpuIds.front() : -1;

    // Load the projection slab needed for opts.zMm ONCE, then sweep COR in-memory!
    const auto anglesD = effGeom.effectiveAnglesDeg();
    int rowsNeeded[2] = {0, std::max(0, effGeom.detRows - 1)};
    if (!isSinogram2D && effGeom.modality != ReconModality::Laminography) {
        tomographicModels probeTm;
        if (detail::configureLeapUnifiedGeometry(probeTm, effGeom, effGeom.detRows, effGeom.vCenterPx, 0,
                                                 nx, ny, 1, voxW, voxH,
                                                 roi.centerXMm(), roi.centerYMm(), opts.zMm,
                                                 useGpu, gpuId, nullptr)) {
            probeTm.params.set_offsetScan(effGeom.offsetScan);
            if (probeTm.params.rowRangeNeededForBackprojection(0, 0, rowsNeeded)) {
                rowsNeeded[0] = std::clamp(rowsNeeded[0] - 4, 0, effGeom.detRows - 1);
                rowsNeeded[1] = std::clamp(rowsNeeded[1] + 4, rowsNeeded[0], effGeom.detRows - 1);
            }
        }
    }
    const int subRows = rowsNeeded[1] - rowsNeeded[0] + 1;
    const double subCenterRow = effGeom.vCenterPx - static_cast<double>(rowsNeeded[0]);

    std::vector<float> baseSlab;
    if (isSinogram2D) {
        if (!loadSingleSinogram2DAttenuation(info, effGeom, darkField, airField, &baseSlab, &res.errorText)) {
            return res;
        }
    } else {
        std::vector<int> allViews(static_cast<std::size_t>(numAngles));
        for (int i = 0; i < numAngles; ++i) allViews[static_cast<std::size_t>(i)] = i;
        const int winSize = std::max(2, sched.prefetchQueueDepth);
        const int readers = std::clamp(sched.ioReaderThreads, 1, winSize);
        helical::ParallelProjectionStream stream(
            info.toHelicalScanInfo(), effGeom.toHelicalParams(), allViews,
            /*binFactor=*/1, profile, /*populateCache=*/false,
            cancelFlag, /*forceExactFloat32Cache=*/true,
            sched.batchProjCacheBudgetBytes, readers, winSize);

        baseSlab.assign(
            static_cast<std::size_t>(numAngles) * static_cast<std::size_t>(subRows) *
                static_cast<std::size_t>(effGeom.detCols),
            0.0f);
        const std::size_t viewStride = static_cast<std::size_t>(subRows) * static_cast<std::size_t>(effGeom.detCols);
        const float *darkPtr = darkField.empty() ? nullptr : darkField.data();
        for (int i = 0; i < numAngles; ++i) {
            if (cancelFlag && cancelFlag->load()) {
                res.errorText = QStringLiteral("Canceled");
                return res;
            }
            std::shared_ptr<const std::vector<float>> fp;
            QString ioErr;
            if (!stream.next(static_cast<std::size_t>(i), &fp, &ioErr) || !fp) {
                res.errorText = ioErr.isEmpty() ? QStringLiteral("Failed to load view %1").arg(i) : ioErr;
                return res;
            }
            convertRawFrameToAttenuationSlab(fp->data(), darkPtr, airField.data(),
                                             effGeom.detRows, effGeom.detCols, rowsNeeded[0], rowsNeeded[1],
                                             effGeom.verticalFlip, effGeom.darkFlat.perViewAirDriftNorm,
                                             effGeom.darkFlat.airBorderWidthPx,
                                             baseSlab.data() + static_cast<std::size_t>(i) * viewStride);
        }
    }

    if (!applyRingRemovalToSlab(baseSlab.data(), numAngles, subRows, effGeom.detCols,
                                effGeom.artifacts.ring, &res.errorText) ||
        !applyBeamHardeningToSlab(baseSlab.data(), numAngles, subRows, effGeom.detCols,
                                  effGeom.artifacts.bhc, &res.errorText)) {
        return res;
    }

    // Stage 1: Coarse conjugate-ray initialization (shift around projected rotation axis when TX tau != 0).
    // Disabled for Laminography: oblique tilt (< 90 deg) means phi and phi+180 deg rays are NOT opposite
    // conjugate rays (they intersect at 2*tilt rather than 180 deg), so conjugate flip pulls COR off-center.
    double centerInit = opts.manualCenterPx;
    if (opts.useProjectionCoarseInit && effGeom.modality != ReconModality::Laminography) {
        const double tauMm = effGeom.txOffset.effectiveTauMm();
        const double tauColShift = (effGeom.sodMm > 1e-6 && effGeom.pixelWidthMm > 1e-6)
                                       ? ((effGeom.sddMm / effGeom.sodMm) * tauMm / effGeom.pixelWidthMm)
                                       : 0.0;
        const double bestAxis = estimateCoarseCorByConjugatePair(
            baseSlab, numAngles, subRows, effGeom.detCols, anglesD, centerInit + tauColShift);
        centerInit = bestAxis - tauColShift;
    }
    res.coarseProjCorPx = centerInit;

    // For Laminography FBP-CL, the 1D horizontal ramp filter does NOT depend on uCorPx:
    // filter baseSlab ONCE here and reuse across all coarse/fine COR candidates (15-50x faster).
    const bool isClPreFiltered = (effGeom.modality == ReconModality::Laminography);
    if (isClPreFiltered) {
        detail::applyModularRampFilterColumns(baseSlab.data(), numAngles, subRows, effGeom.detCols,
                                              effGeom.pixelWidthMm, effGeom.filterKernel);
    }

    std::vector<float> workBuf(isClPreFiltered ? 0 : baseSlab.size(), 0.0f);
    auto evalCor = [&](double corPx, std::vector<float> *sliceOut) -> bool {
        ReconGeometry candGeom = effGeom;
        candGeom.uCorPx = corPx;
        // Disable expensive volumetric MAR / iBHC during fast COR sweep; keep fast FBP-CL for CL COR.
        candGeom.artifacts.mar.enabled = false;
        if (candGeom.artifacts.bhc.method == BeamHardeningMethod::DualMaterialIterative) {
            candGeom.artifacts.bhc.enabled = false;
        }
        candGeom.clAlgorithm = ClReconAlgorithm::Fbp;
        tomographicModels tm;
        QString cfgErr;
        if (!detail::configureLeapUnifiedGeometry(tm, candGeom, subRows, subCenterRow, rowsNeeded[0],
                                                  nx, ny, 1, voxW, voxH,
                                                  roi.centerXMm(), roi.centerYMm(), opts.zMm,
                                                  useGpu, gpuId, &cfgErr)) {
            return false;
        }
        sliceOut->assign(static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny), 0.0f);
        if (isClPreFiltered) {
            return detail::leapBackproject(tm, baseSlab.data(), sliceOut->data(), useGpu, &cfgErr);
        }
        if (!baseSlab.empty()) {
            std::memcpy(workBuf.data(), baseSlab.data(), baseSlab.size() * sizeof(float));
        }
        return detail::executeLeapPhase2Reconstruction(tm, candGeom, subRows, subCenterRow, rowsNeeded[0],
                                                       nx, ny, 1, voxW, voxH,
                                                       roi.centerXMm(), roi.centerYMm(), opts.zMm,
                                                       workBuf.data(), sliceOut->data(), useGpu, gpuId,
                                                       cancelFlag, &cfgErr);
    };

    const double isoMmPerPx = (effGeom.sddMm > 1e-6) ? (effGeom.pixelWidthMm * effGeom.sodMm / effGeom.sddMm) : effGeom.voxelWidthMm;
    auto safeRadiusForCor = [&](double corPx) {
        const double halfCols = effGeom.offsetScan
                                    ? std::max(corPx, static_cast<double>(effGeom.detCols - 1) - corPx)
                                    : std::min(corPx, static_cast<double>(effGeom.detCols - 1) - corPx);
        return std::max(1.0, halfCols * isoMmPerPx - 2.0 * voxW);
    };

    // Stage 2A: Coarse sweep with automatic boundary expansion (up to 2 outward shifts when the peak
    // lands on the window edge), using a SINGLE fixed untruncated disk per pass.
    const double detMinCor = effGeom.offsetScan ? 2.0 : (0.15 * static_cast<double>(effGeom.detCols));
    const double detMaxCor = effGeom.offsetScan ? std::max(3.0, static_cast<double>(effGeom.detCols) - 3.0)
                                                : (0.85 * static_cast<double>(effGeom.detCols - 1));
    centerInit = std::clamp(centerInit, detMinCor, detMaxCor);
    const double cStep = std::max(0.5, opts.coarseStepPx);
    const double cHalf = std::min(std::max(cStep, opts.coarseHalfRangePx), 0.25 * static_cast<double>(effGeom.detCols));
    double bestCoarse = centerInit;
    double bestCoarseScore = -1e30;
    double winCenter = centerInit;
    for (int expandPass = 0; expandPass < 3; ++expandPass) {
        const double cLo = std::max(detMinCor, winCenter - cHalf);
        const double cHi = std::min(detMaxCor, winCenter + cHalf);
        const double coarseFixedRadius = std::min({safeRadiusForCor(cLo), safeRadiusForCor(winCenter), safeRadiusForCor(cHi)});
        double passBestC = winCenter;
        double passBestScore = -1e30;
        for (double c = cLo; c <= cHi + 1e-6; c += cStep) {
            if (cancelFlag && cancelFlag->load()) {
                res.errorText = QStringLiteral("Canceled");
                return res;
            }
            std::vector<float> sl;
            if (!evalCor(c, &sl)) continue;
            double sharp = 0.0, tv = 0.0;
            scoreSliceSharpnessAndTv(sl, nx, ny, roi.xMinMm, roi.yMinMm, voxW, coarseFixedRadius, &sharp, &tv);
            if (sharp > passBestScore) {
                passBestScore = sharp;
                passBestC = c;
            }
        }
        if (passBestScore > bestCoarseScore) {
            bestCoarseScore = passBestScore;
            bestCoarse = passBestC;
        }
        const bool hitLo = (passBestC <= cLo + 0.5 * cStep) && (cLo > detMinCor + cStep);
        const bool hitHi = (passBestC >= cHi - 0.5 * cStep) && (cHi < detMaxCor - cStep);
        if (!hitLo && !hitHi) break;
        winCenter = std::clamp(passBestC + (hitHi ? 0.5 * cHalf : -0.5 * cHalf), detMinCor, detMaxCor);
    }

    // Stage 2B: Fine sweep + candidate tiles + parabolic sub-pixel peak refinement
    const double fStep = std::max(0.1, opts.fineStepPx);
    const double fHalf = std::max(fStep, opts.fineHalfRangePx);
    std::vector<double> fineCors;
    for (double c = std::max(detMinCor, bestCoarse - fHalf);
         c <= std::min(detMaxCor, bestCoarse + fHalf) + 1e-6; c += fStep) {
        fineCors.push_back(c);
    }
    double fineFixedRadius = safeRadiusForCor(bestCoarse);
    for (double c : fineCors) fineFixedRadius = std::min(fineFixedRadius, safeRadiusForCor(c));

    int bestIdx = -1;
    double bestFineScore = -1e30;
    for (std::size_t idx = 0; idx < fineCors.size(); ++idx) {
        if (cancelFlag && cancelFlag->load()) {
            res.errorText = QStringLiteral("Canceled");
            return res;
        }
        const double c = fineCors[idx];
        std::vector<float> sl;
        if (!evalCor(c, &sl)) continue;
        double sharp = 0.0, tv = 0.0;
        scoreSliceSharpnessAndTv(sl, nx, ny, roi.xMinMm, roi.yMinMm, voxW, fineFixedRadius, &sharp, &tv);

        CorCandidate cand;
        cand.uCorPx = c;
        cand.sharpnessScore = sharp;
        cand.tvScore = tv;
        cand.combinedScore = sharp;
        cand.sliceWidth = nx;
        cand.sliceHeight = ny;
        cand.voxelSizeMm = voxW;
        buildThumbnail(sl, nx, ny, 140, &cand.thumbPixels, &cand.thumbWidth, &cand.thumbHeight);
        cand.slicePixels = std::move(sl);
        res.fineCandidates.push_back(std::move(cand));

        if (sharp > bestFineScore) {
            bestFineScore = sharp;
            bestIdx = static_cast<int>(res.fineCandidates.size()) - 1;
        }
        if (progressCb) {
            ReconProgress pr;
            pr.currentView = static_cast<int>(idx + 1);
            pr.slabViews = static_cast<int>(fineCors.size());
            pr.stageText = QStringLiteral("CBCT COR fine sweep (%1/%2)").arg(idx + 1).arg(fineCors.size());
            progressCb(pr);
        }
    }

    if (res.fineCandidates.empty() || bestIdx < 0) {
        res.errorText = QStringLiteral("CBCT COR sweep produced no valid candidates");
        return res;
    }

    double refinedCor = res.fineCandidates[static_cast<std::size_t>(bestIdx)].uCorPx;
    if (bestIdx > 0 && bestIdx + 1 < static_cast<int>(res.fineCandidates.size())) {
        // General 3-point Lagrange quadratic vertex handles both uniform spacing and gaps if a neighbor failed.
        const double x0 = res.fineCandidates[static_cast<std::size_t>(bestIdx - 1)].uCorPx;
        const double x1 = res.fineCandidates[static_cast<std::size_t>(bestIdx)].uCorPx;
        const double x2 = res.fineCandidates[static_cast<std::size_t>(bestIdx + 1)].uCorPx;
        const double y0 = res.fineCandidates[static_cast<std::size_t>(bestIdx - 1)].combinedScore;
        const double y1 = res.fineCandidates[static_cast<std::size_t>(bestIdx)].combinedScore;
        const double y2 = res.fineCandidates[static_cast<std::size_t>(bestIdx + 1)].combinedScore;
        const double d01 = x0 - x1;
        const double d12 = x1 - x2;
        const double d20 = x2 - x0;
        // Standard Lagrange denominator for a = (x2*(y1-y0) + x1*(y0-y2) + x0*(y2-y1)) / denom
        // is (x0-x1)*(x0-x2)*(x1-x2) = -d01 * d12 * d20 (negative for a downward-opening maximum).
        const double denom = -d01 * d12 * d20;
        if (std::abs(denom) > 1e-12) {
            const double a = (x2 * (y1 - y0) + x1 * (y0 - y2) + x0 * (y2 - y1)) / denom;
            const double b = (x2 * x2 * (y0 - y1) + x1 * x1 * (y2 - y0) + x0 * x0 * (y1 - y2)) / denom;
            if (a < -1e-18) {
                const double vx = -b / (2.0 * a);
                const double loBound = std::min(x0, x2);
                const double hiBound = std::max(x0, x2);
                if (std::isfinite(vx) && vx >= loBound && vx <= hiBound) {
                    refinedCor = std::clamp(vx, x1 - 0.5 * std::abs(x1 - x0), x1 + 0.5 * std::abs(x2 - x1));
                }
            }
        }
    }

    // Verify the exact sub-pixel parabolic peak via a real in-memory reconstruction and
    // insert it into the candidate strip so the operator can directly inspect and compare it.
    if (std::abs(refinedCor - res.fineCandidates[static_cast<std::size_t>(bestIdx)].uCorPx) >= 0.015 &&
        !(cancelFlag && cancelFlag->load())) {
        std::vector<float> subSl;
        if (evalCor(refinedCor, &subSl)) {
            double sharp = 0.0, tv = 0.0;
            scoreSliceSharpnessAndTv(subSl, nx, ny, roi.xMinMm, roi.yMinMm, voxW,
                                     fineFixedRadius, &sharp, &tv);
            if (sharp >= bestFineScore) {
                CorCandidate subCand;
                subCand.uCorPx = refinedCor;
                subCand.sharpnessScore = sharp;
                subCand.tvScore = tv;
                subCand.combinedScore = sharp;
                subCand.sliceWidth = nx;
                subCand.sliceHeight = ny;
                subCand.voxelSizeMm = voxW;
                buildThumbnail(subSl, nx, ny, 140, &subCand.thumbPixels, &subCand.thumbWidth, &subCand.thumbHeight);
                subCand.slicePixels = std::move(subSl);
                auto pos = std::lower_bound(
                    res.fineCandidates.begin(), res.fineCandidates.end(), refinedCor,
                    [](const CorCandidate &a, double v) { return a.uCorPx < v; });
                bestIdx = static_cast<int>(std::distance(res.fineCandidates.begin(), pos));
                res.fineCandidates.insert(pos, std::move(subCand));
            } else {
                refinedCor = res.fineCandidates[static_cast<std::size_t>(bestIdx)].uCorPx;
            }
        } else {
            refinedCor = res.fineCandidates[static_cast<std::size_t>(bestIdx)].uCorPx;
        }
    }

    // Keep at most 7 tiles centered around bestIdx (matching Helical strip and capping RAM).
    const int stripHalf = 3;
    int keepLo = std::max(0, bestIdx - stripHalf);
    int keepHi = std::min(static_cast<int>(res.fineCandidates.size()) - 1, keepLo + 2 * stripHalf);
    keepLo = std::max(0, keepHi - 2 * stripHalf);
    std::vector<CorCandidate> trimmed;
    trimmed.reserve(static_cast<std::size_t>(keepHi - keepLo + 1));
    for (int i = keepLo; i <= keepHi; ++i) {
        trimmed.push_back(std::move(res.fineCandidates[static_cast<std::size_t>(i)]));
    }
    res.fineCandidates = std::move(trimmed);

    res.bestCorPx = refinedCor;
    res.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    res.summary = QStringLiteral("CBCT COR = %1 px (coarse %2 px · %3s)")
                      .arg(res.bestCorPx, 0, 'f', 2)
                      .arg(res.coarseProjCorPx, 0, 'f', 1)
                      .arg(res.elapsedSec, 0, 'f', 1);
    res.ok = true;
    return res;
}

} // namespace ct::recon
