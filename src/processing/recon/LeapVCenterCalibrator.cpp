#include "processing/recon/ReconVCenterCalibrator.h"

#include "Logging.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalProjectionCache.h"
#include "processing/recon/LeapPhase2Solvers.h"
#include "processing/recon/LeapReconInternal.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconScheduler.h"
#include "processing/recon/ReconSessionTypes.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

// Include LEAP header AFTER Qt/STL headers.
#include "tomographic_models.h"

namespace ct::recon {
namespace {

struct RowBandSlab {
    int rowLo = 0;
    int rowHi = 0;
    int subRows = 0;
    int numViews = 0;
    int detCols = 0;
    std::vector<double> anglesDeg;
    std::vector<float> data; // [numViews * subRows * detCols]
};

bool loadLeapRowBandsSinglePass(const ReconDatasetInfo &info,
                                const ReconGeometry &geom,
                                const std::vector<float> &darkField,
                                const std::vector<float> &airField,
                                const std::vector<int> &viewIndices,
                                const std::vector<std::pair<int, int>> &bandRowRanges,
                                HardwareProfile profile,
                                const std::atomic<bool> *cancelFlag,
                                std::vector<RowBandSlab> *outSlabs,
                                QString *error) {
    outSlabs->clear();
    if (viewIndices.empty() || bandRowRanges.empty()) return false;
    const auto fullAngles = geom.effectiveAnglesDeg();
    const int numSel = static_cast<int>(viewIndices.size());
    const int detCols = geom.detCols;
    const int detRows = geom.detRows;

    outSlabs->resize(bandRowRanges.size());
    for (std::size_t b = 0; b < bandRowRanges.size(); ++b) {
        auto &sl = (*outSlabs)[b];
        sl.rowLo = std::clamp(bandRowRanges[b].first, 0, detRows - 1);
        sl.rowHi = std::clamp(bandRowRanges[b].second, sl.rowLo, detRows - 1);
        sl.subRows = sl.rowHi - sl.rowLo + 1;
        sl.numViews = numSel;
        sl.detCols = detCols;
        sl.anglesDeg.resize(static_cast<std::size_t>(numSel));
        for (int i = 0; i < numSel; ++i) {
            sl.anglesDeg[static_cast<std::size_t>(i)] =
                fullAngles[static_cast<std::size_t>(viewIndices[static_cast<std::size_t>(i)])];
        }
        sl.data.assign(static_cast<std::size_t>(numSel) * static_cast<std::size_t>(sl.subRows) *
                           static_cast<std::size_t>(detCols),
                       0.0f);
    }

    const HardwareCaps caps = probeUnifiedHardwareCaps();
    const ReconRoiBox dummyRoi{-10.0, 10.0, -10.0, 10.0, -1.0, 1.0};
    const auto sched = computeUnifiedHardwareSchedule(caps, geom, dummyRoi, profile);
    const int winSize = std::max(2, sched.prefetchQueueDepth);
    const int readers = std::clamp(sched.ioReaderThreads, 1, winSize);
    helical::ParallelProjectionStream stream(
        info.toHelicalScanInfo(), geom.toHelicalParams(), viewIndices,
        /*binFactor=*/1, profile, /*populateCache=*/false, cancelFlag,
        /*forceExactFloat32Cache=*/true, sched.batchProjCacheBudgetBytes, readers, winSize);

    const float *darkPtr = darkField.empty() ? nullptr : darkField.data();
    for (int i = 0; i < numSel; ++i) {
        if (cancelFlag && cancelFlag->load()) {
            if (error) *error = QStringLiteral("Canceled");
            return false;
        }
        std::shared_ptr<const std::vector<float>> fp;
        QString ioErr;
        if (!stream.next(static_cast<std::size_t>(i), &fp, &ioErr) || !fp) {
            if (error) *error = ioErr.isEmpty() ? QStringLiteral("Failed to read projection %1").arg(i) : ioErr;
            return false;
        }
        for (std::size_t b = 0; b < outSlabs->size(); ++b) {
            auto &sl = (*outSlabs)[b];
            const std::size_t stride = static_cast<std::size_t>(sl.subRows) * static_cast<std::size_t>(detCols);
            convertRawFrameToAttenuationSlab(fp->data(), darkPtr, airField.data(),
                                             detRows, detCols, sl.rowLo, sl.rowHi,
                                             geom.verticalFlip, geom.darkFlat.perViewAirDriftNorm,
                                             geom.darkFlat.airBorderWidthPx,
                                             sl.data.data() + static_cast<std::size_t>(i) * stride);
        }
    }
    return true;
}

bool reconstructLeapBandSlice(const RowBandSlab &slab,
                              const ReconGeometry &baseGeom,
                              const ReconRoiBox &roi,
                              double vCenterCand,
                              double zMm,
                              double voxW,
                              double voxH,
                              bool useGpu,
                              int gpuId,
                              std::vector<float> *workProj,
                              std::vector<float> *sliceOut,
                              int *nxOut,
                              int *nyOut) {
    const int nx = std::max(16, roi.nx(voxW));
    const int ny = std::max(16, roi.ny(voxW));
    ReconGeometry g = baseGeom;
    g.totalFrames = slab.numViews;
    g.anglesDeg = slab.anglesDeg;
    g.vCenterPx = vCenterCand;
    g.artifacts.ring.enabled = false;
    g.artifacts.bhc.enabled = false;
    g.artifacts.mar.enabled = false;

    const double subCenterRow = vCenterCand - static_cast<double>(slab.rowLo);
    tomographicModels tm;
    QString err;
    if (!detail::configureLeapUnifiedGeometry(tm, g, slab.subRows, subCenterRow, slab.rowLo,
                                              nx, ny, 1, voxW, voxH,
                                              roi.centerXMm(), roi.centerYMm(), zMm,
                                              useGpu, gpuId, &err)) {
        return false;
    }
    *workProj = slab.data;
    sliceOut->assign(static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny), 0.0f);
    if (!detail::executeLeapPhase2Reconstruction(tm, g, slab.subRows, subCenterRow, slab.rowLo,
                                                 nx, ny, 1, voxW, voxH,
                                                 roi.centerXMm(), roi.centerYMm(), zMm,
                                                 workProj->data(), sliceOut->data(), useGpu, gpuId,
                                                 nullptr, &err)) {
        return false;
    }
    *nxOut = nx;
    *nyOut = ny;
    return true;
}

} // namespace

VCenterSearchResult calibrateVerticalCenter(
    const IReconBackend &backend,
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    const VCenterSearchOptions &opts,
    HardwareProfile profile,
    const std::atomic<bool> *cancelFlag,
    const ProgressCallback &progressCb) {
    VCenterSearchResult res;
    const auto t0 = std::chrono::steady_clock::now();
    const double priorV = (geom.vCenterPx >= 0.0 && geom.vCenterPx < static_cast<double>(std::max(1, geom.detRows)))
                              ? geom.vCenterPx
                              : (0.5 * static_cast<double>(std::max(1, geom.detRows) - 1));
    res.priorVCenterPx = priorV;
    res.projSeedVCenterPx = priorV;
    res.bestVCenterPx = priorV;
    res.coarseUCorUsedPx = geom.uCorPx;

    if (!info.valid || info.framePaths.isEmpty()) {
        res.errorText = QStringLiteral("Invalid CT dataset for vertical center calibration");
        return res;
    }
    if (geom.detRows <= 1 ||
        (geom.modality == ReconModality::FanBeam && geom.fanInputLayout == FanInputLayout::SingleSinogram2D)) {
        res.ok = true;
        res.applied = false;
        res.summary = QStringLiteral("2D single-row scan (vCenterPx = 0.0)");
        return res;
    }
    if (!validateDarkFlatFields(geom, darkField, airField, &res.errorText)) {
        return res;
    }

    auto emitProgress = [&](int cur, int total, const QString &stage) {
        if (!progressCb) return;
        ReconProgress p;
        p.currentView = cur;
        p.slabViews = std::max(1, total);
        p.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        p.stageText = stage;
        progressCb(p);
    };

    const int detRows = geom.detRows;
    const double mag = std::max(1e-6, geom.magnification());
    const double isoZ = geom.pixelHeightMm / mag;

    // 1. Sparse opposite-angle pre-scan (fast global uCor + real object vertical bounds + CBCT/Fan vSeed)
    emitProgress(1, 100, QStringLiteral("Vertical center pre-scan (0/180 symmetry & object Z extent)..."));
    detail::VCenterProjectionPreScan pre;
    if (opts.allowProjectionSeed && geom.modality != ReconModality::Laminography) {
        pre = detail::runVCenterSparseProjectionPreScan(info, geom, darkField, airField, profile, cancelFlag);
    }
    if (cancelFlag && cancelFlag->load()) {
        res.errorText = QStringLiteral("Canceled");
        return res;
    }

    ReconGeometry workGeom = geom;
    workGeom.vCenterPx = priorV;
    // Always refine horizontal uCorPx via projection CoM before vertical calibration whenever no TX tau
    // is active: even a 5 px horizontal COR error creates 10 px horizontal blur that hides vCenter focus!
    if (pre.hasCoarseUCor && std::abs(geom.txOffset.effectiveTauMm()) < 1e-3 &&
        geom.modality != ReconModality::Laminography &&
        std::abs(pre.coarseUCorPx - geom.uCorPx) > 1.0) {
        workGeom.uCorPx = pre.coarseUCorPx;
    }
    res.coarseUCorUsedPx = workGeom.uCorPx;
    if (pre.hasProjSeedV) res.projSeedVCenterPx = pre.projSeedVCenterPx;

    // 2. Select TWO opposing physical Z planes inside actual object extent (prevents single-slice z=0 drift!)
    double zLowBase = roi.zMinMm + 0.25 * roi.depthMm();
    double zHighBase = roi.zMinMm + 0.75 * roi.depthMm();
    if (geom.modality != ReconModality::Helical && pre.hasActiveRows) {
        zLowBase = (pre.activeRowLo - priorV) * isoZ;
        zHighBase = (pre.activeRowHi - priorV) * isoZ;
    }
    const bool useTwoProbes = (std::abs(zHighBase - zLowBase) >= 4.0 * std::max(1e-4, geom.voxelHeightMm));
    res.zLowMm = zLowBase;
    res.zHighMm = useTwoProbes ? zHighBase : zLowBase;

    const double vMinClamp = std::max(2.0, 0.12 * static_cast<double>(detRows));
    const double vMaxClamp = std::min(static_cast<double>(detRows - 3), 0.88 * static_cast<double>(detRows));
    const double halfRange = std::min(opts.maxHalfRangePx, 0.35 * static_cast<double>(detRows));

    // Scale step sizes automatically for compact synthetic detectors vs large industrial flat panels
    const double scaleRatio = std::clamp(static_cast<double>(detRows) / 1024.0, 0.05, 1.0);
    const double coarseStep = std::max(1.0, std::round(static_cast<double>(opts.coarseStepPx) * 1.25 * scaleRatio));
    const double midStep = std::max(0.5, std::round(static_cast<double>(opts.midStepPx) * 1.25 * scaleRatio * 2.0) * 0.5);
    const double fineStep = std::max(0.25, opts.fineStepPx * std::clamp(static_cast<double>(detRows) / 512.0, 0.25, 1.0));

    auto buildGrid = [&](const std::vector<double> &anchors, double spanHalf, double step) {
        std::vector<double> cands;
        for (double a : anchors) {
            const double lo = std::clamp(a - spanHalf, vMinClamp, vMaxClamp);
            const double hi = std::clamp(a + spanHalf, vMinClamp, vMaxClamp);
            for (double v = lo; v <= hi + 1e-6; v += step) cands.push_back(v);
        }
        cands.push_back(std::clamp(priorV, vMinClamp, vMaxClamp));
        std::sort(cands.begin(), cands.end());
        std::vector<double> uniq;
        for (double v : cands) {
            if (uniq.empty() || std::abs(v - uniq.back()) >= step * 0.45) uniq.push_back(v);
        }
        return uniq;
    };

    const double safeRadiusMm = detail::computeVCenterSafeFovRadiusMm(workGeom, roi);
    const bool useFastLeapBands = (geom.modality == ReconModality::ConeBeam || geom.modality == ReconModality::FanBeam);
    const HardwareCaps caps = probeUnifiedHardwareCaps();
    int gpuId = -1;
    const bool forceCpu = !backend.capabilities().supportsGpu;
    const bool useGpu = detail::resolveLeapUseGpu(forceCpu, profile, caps, &gpuId);

    auto evalCandidates = [&](const std::vector<double> &cands,
                              int binFactor,
                              int maxViewsCap,
                              int progStart,
                              int progEnd,
                              const QString &stageLabel,
                              std::vector<double> *outCombined) -> bool {
        outCombined->assign(cands.size(), 0.0);
        if (cands.empty()) return false;
        const int bin = std::max(1, binFactor);
        const double voxW = workGeom.voxelWidthMm * static_cast<double>(bin);
        const double voxH = (geom.modality == ReconModality::Laminography) ? voxW : workGeom.voxelHeightMm;
        std::vector<double> sLow(cands.size(), 0.0), sHigh(cands.size(), 0.0);

        if (useFastLeapBands) {
            const int totalViews = std::min(workGeom.totalFrames, static_cast<int>(info.framePaths.size()));
            const int stride = (maxViewsCap > 0 && totalViews > maxViewsCap) ? std::max(1, totalViews / maxViewsCap) : 1;
            std::vector<int> viewIdx;
            viewIdx.reserve(static_cast<std::size_t>((totalViews + stride - 1) / stride));
            for (int i = 0; i < totalViews; i += stride) viewIdx.push_back(i);

            const double vCandMin = *std::min_element(cands.begin(), cands.end());
            const double vCandMax = *std::max_element(cands.begin(), cands.end());
            const double rFovMm = 0.5 * std::hypot(roi.widthMm(), roi.heightMm());
            const double nearDenom = std::max(1.0, workGeom.sodMm - rFovMm);
            auto bandForZ = [&](double zBase) -> std::pair<int, int> {
                const double rCenter = priorV + zBase / isoZ;
                const double maxAbsZ = std::max(std::abs(zBase + (priorV - vCandMin) * isoZ),
                                                std::abs(zBase + (priorV - vCandMax) * isoZ));
                const double coneSpreadPx = (maxAbsZ * rFovMm / nearDenom) / std::max(1e-6, isoZ);
                const int pad = static_cast<int>(std::ceil(coneSpreadPx)) + 16;
                const int lo = std::clamp(static_cast<int>(std::floor(rCenter)) - pad, 0, detRows - 1);
                const int hi = std::clamp(static_cast<int>(std::ceil(rCenter)) + pad, lo, detRows - 1);
                return {lo, hi};
            };
            std::vector<std::pair<int, int>> ranges;
            ranges.push_back(bandForZ(zLowBase));
            if (useTwoProbes) ranges.push_back(bandForZ(zHighBase));

            emitProgress(progStart, 100, stageLabel + QStringLiteral(" (loading row bands...)"));
            std::vector<RowBandSlab> slabs;
            if (!loadLeapRowBandsSinglePass(info, workGeom, darkField, airField, viewIdx, ranges,
                                            profile, cancelFlag, &slabs, &res.errorText)) {
                return false;
            }
            std::vector<float> workProj, slicePix;
            int nx = 0, ny = 0;
            for (std::size_t i = 0; i < cands.size(); ++i) {
                if (cancelFlag && cancelFlag->load()) {
                    res.errorText = QStringLiteral("Canceled");
                    return false;
                }
                const double vc = cands[i];
                const double dz = (priorV - vc) * isoZ;
                if (reconstructLeapBandSlice(slabs[0], workGeom, roi, vc, zLowBase + dz, voxW, voxH,
                                             useGpu, gpuId, &workProj, &slicePix, &nx, &ny)) {
                    sLow[i] = detail::computeVCenterSliceSharpness(slicePix, nx, ny, roi.xMinMm, roi.yMinMm, voxW, safeRadiusMm);
                }
                if (useTwoProbes && slabs.size() > 1 &&
                    reconstructLeapBandSlice(slabs[1], workGeom, roi, vc, zHighBase + dz, voxW, voxH,
                                             useGpu, gpuId, &workProj, &slicePix, &nx, &ny)) {
                    sHigh[i] = detail::computeVCenterSliceSharpness(slicePix, nx, ny, roi.xMinMm, roi.yMinMm, voxW, safeRadiusMm);
                }
                const int pct = progStart + static_cast<int>(((i + 1) * static_cast<std::size_t>(progEnd - progStart)) / cands.size());
                emitProgress(pct, 100, QStringLiteral("%1 (%2/%3)").arg(stageLabel).arg(i + 1).arg(cands.size()));
            }
        } else {
            // Helical Katsevich & Laminography CL: reconstruct directly via unified backend (reuses RAM cache!)
            for (std::size_t i = 0; i < cands.size(); ++i) {
                if (cancelFlag && cancelFlag->load()) {
                    res.errorText = QStringLiteral("Canceled");
                    return false;
                }
                const double vc = cands[i];
                const double dz = (priorV - vc) * isoZ;
                ReconGeometry cg = workGeom;
                cg.vCenterPx = vc;
                cg.voxelWidthMm = voxW;
                cg.voxelHeightMm = voxH;
                cg.artifacts.mar.enabled = false;
                if (cg.artifacts.bhc.method == BeamHardeningMethod::DualMaterialIterative) cg.artifacts.bhc.enabled = false;
                cg.clAlgorithm = ClReconAlgorithm::Fbp;
                const auto sl1 = backend.reconstructSingleSlice(info, cg, roi, darkField, airField,
                                                                zLowBase + dz, profile, cancelFlag, nullptr);
                if (sl1.ok) {
                    sLow[i] = detail::computeVCenterSliceSharpness(sl1.pixels, sl1.width, sl1.height,
                                                                   roi.xMinMm, roi.yMinMm, voxW, safeRadiusMm);
                }
                if (useTwoProbes) {
                    const auto sl2 = backend.reconstructSingleSlice(info, cg, roi, darkField, airField,
                                                                    zHighBase + dz, profile, cancelFlag, nullptr);
                    if (sl2.ok) {
                        sHigh[i] = detail::computeVCenterSliceSharpness(sl2.pixels, sl2.width, sl2.height,
                                                                        roi.xMinMm, roi.yMinMm, voxW, safeRadiusMm);
                    }
                }
                const int pct = progStart + static_cast<int>(((i + 1) * static_cast<std::size_t>(progEnd - progStart)) / cands.size());
                emitProgress(pct, 100, QStringLiteral("%1 (%2/%3)").arg(stageLabel).arg(i + 1).arg(cands.size()));
            }
        }
        *outCombined = detail::combineNormalizedVCenterProbeScores(sLow, sHigh, useTwoProbes);
        return true;
    };

    // Pass 1: Wide coarse search (2x..4x binned, <=120 views for CBCT/Fan)
    std::vector<double> p1Anchors;
    if (pre.hasProjSeedV) {
        p1Anchors.push_back(pre.projSeedVCenterPx);
    } else {
        p1Anchors.push_back(priorV);
        p1Anchors.push_back(0.5 * static_cast<double>(detRows - 1));
    }
    const double p1Half = pre.hasProjSeedV ? std::min(halfRange, 220.0) : halfRange;
    const auto p1Cands = buildGrid(p1Anchors, p1Half, coarseStep);
    std::vector<double> p1Scores;
    const int coarseBin = std::clamp(workGeom.detCols / 512, 1, 4);
    if (!evalCandidates(p1Cands, coarseBin, 120, 10, 42, QStringLiteral("vCenter coarse sweep"), &p1Scores)) {
        return res;
    }
    std::size_t best1 = 0;
    for (std::size_t i = 1; i < p1Scores.size(); ++i) {
        if (p1Scores[i] > p1Scores[best1]) best1 = i;
    }

    // Pass 2: Mid search (1x..2x binned, <=240 views for CBCT/Fan)
    const double midHalf = std::max(midStep * 3.0, coarseStep * 1.25);
    const auto p2Cands = buildGrid({p1Cands[best1]}, midHalf, midStep);
    std::vector<double> p2Scores;
    const int midBin = std::clamp(workGeom.detCols / 768, 1, 2);
    if (!evalCandidates(p2Cands, midBin, 240, 42, 68, QStringLiteral("vCenter mid sweep"), &p2Scores)) {
        return res;
    }
    std::size_t best2 = 0;
    for (std::size_t i = 1; i < p2Scores.size(); ++i) {
        if (p2Scores[i] > p2Scores[best2]) best2 = i;
    }

    // Pass 3: High-accuracy FULL 1x resolution fine sweep (+ explicit priorV evaluation for identifiability guard!)
    const int fineBin = opts.fullResolutionFinePass ? 1 : midBin;
    const double fineHalf = std::max(fineStep * 3.5, midStep * 1.1);
    auto p3Cands = buildGrid({p2Cands[best2]}, fineHalf, fineStep);
    int priorIdx = -1;
    for (std::size_t i = 0; i < p3Cands.size(); ++i) {
        if (std::abs(p3Cands[i] - priorV) < 1e-4) {
            priorIdx = static_cast<int>(i);
            break;
        }
    }
    if (priorIdx < 0) {
        p3Cands.push_back(priorV);
        std::sort(p3Cands.begin(), p3Cands.end());
        for (std::size_t i = 0; i < p3Cands.size(); ++i) {
            if (std::abs(p3Cands[i] - priorV) < 1e-4) {
                priorIdx = static_cast<int>(i);
                break;
            }
        }
    }

    std::vector<double> p3Scores;
    if (!evalCandidates(p3Cands, fineBin, 360, 68, 99, QStringLiteral("vCenter fine 1x sweep"), &p3Scores)) {
        return res;
    }

    std::size_t best3 = 0;
    for (std::size_t i = 1; i < p3Scores.size(); ++i) {
        if (p3Scores[i] > p3Scores[best3]) best3 = i;
    }
    double refinedV = p3Cands[best3];
    if (best3 > 0 && best3 + 1 < p3Cands.size() &&
        std::abs((p3Cands[best3] - p3Cands[best3 - 1]) - (p3Cands[best3 + 1] - p3Cands[best3])) < fineStep * 0.25) {
        refinedV = detail::refineVCenterParabolicPeak(p3Cands, p3Scores, best3);
    }
    refinedV = std::clamp(refinedV, vMinClamp, vMaxClamp);

    const double bestScore = p3Scores[best3];
    const double priorScore = (priorIdx >= 0) ? p3Scores[static_cast<std::size_t>(priorIdx)] : bestScore;
    std::vector<double> sortedP3 = p3Scores;
    std::sort(sortedP3.begin(), sortedP3.end());
    const double medScore = sortedP3[sortedP3.size() / 2];
    const double relGain = (bestScore - priorScore) / std::max(1e-9, std::abs(priorScore));
    const double prominence = (bestScore - medScore) / std::max(1e-9, std::abs(medScore));

    res.bestScore = bestScore;
    res.priorScore = priorScore;
    res.relativeGain = relGain;
    res.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    res.ok = true;

    const bool significantGain = (relGain > 0.0025) || (prominence > 0.006 && relGain >= -0.0005);
    if (significantGain) {
        res.bestVCenterPx = refinedV;
        res.applied = true;
        res.summary = QStringLiteral("vCenter = %1 px (prior %2 px · gain +%3% · %4s)")
                          .arg(refinedV, 0, 'f', 2)
                          .arg(priorV, 0, 'f', 2)
                          .arg(std::max(0.0, relGain * 100.0), 0, 'f', 1)
                          .arg(res.elapsedSec, 0, 'f', 1);
    } else {
        res.bestVCenterPx = priorV;
        res.applied = false;
        res.summary = QStringLiteral("vCenter = %1 px (flat vertical contrast · kept prior · %2s)")
                          .arg(priorV, 0, 'f', 2)
                          .arg(res.elapsedSec, 0, 'f', 1);
    }

    ct::logging::info("recon.vcenter", "Vertical center calibration finished: {}", res.summary.toStdString());
    return res;
}

} // namespace ct::recon
