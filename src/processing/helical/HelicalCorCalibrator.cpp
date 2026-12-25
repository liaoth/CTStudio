#include "processing/helical/HelicalEngine.h"

#include "Logging.h"
#include "processing/helical/HelicalCudaBridge.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalKatsevichCpu.h"
#include "processing/helical/HelicalProjectionCache.h"
#include "processing/helical/HelicalScheduler.h"

#include <QElapsedTimer>

#include <algorithm>
#include <cmath>
#include <vector>

namespace ct::helical {
namespace {

double estimateCoarseProjectionCor(const DatasetScanInfo &info,
                                   const HelicalGeometryParams &params,
                                   const std::vector<float> &airField,
                                   double zMm,
                                   HardwareProfile profile,
                                   const std::atomic<bool> *cancelFlag) {
    const double kRef = 0.5 * static_cast<double>(params.totalFrames);
    const double dz = std::max(1e-9, params.dzPerFrameMm());
    const double dirSign = (params.helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
    const int kCenter = std::clamp(static_cast<int>(std::llround(dirSign * zMm / dz + kRef)),
                                   0, params.totalFrames - 1);
    const int kStart = std::clamp(kCenter - params.projsPerTurn / 2, 0,
                                  std::max(0, params.totalFrames - params.projsPerTurn));
    const int nSamples = 24;
    const int step = std::max(1, params.projsPerTurn / nSamples);
    const int r0 = std::max(0, params.detRows / 2 - 40);
    const int r1 = std::min(params.detRows, params.detRows / 2 + 40);

    std::vector<int> sampleIndices;
    sampleIndices.reserve(static_cast<std::size_t>(nSamples));
    for (int i = 0; i < nSamples; ++i) {
        sampleIndices.push_back(std::min(params.totalFrames - 1, kStart + i * step));
    }
    ParallelProjectionStream stream(info, params, sampleIndices, 1, profile, false, cancelFlag);

    double cxSum = 0.0;
    int validCnt = 0;
    for (std::size_t i = 0; i < sampleIndices.size(); ++i) {
        std::shared_ptr<const std::vector<float>> rawPtr;
        if (!stream.next(i, &rawPtr, nullptr) || !rawPtr) continue;
        const auto &raw = *rawPtr;
        double wSum = 0.0, xwSum = 0.0;
        for (int c = 0; c < params.detCols; ++c) {
            double attSum = 0.0;
            for (int r = r0; r < r1; r += 4) {
                const std::size_t off = static_cast<std::size_t>(r) * params.detCols + c;
                const float ratio = std::clamp(raw[off] / std::max(1.0f, airField[off]), 1e-4f, 2.0f);
                attSum += -std::log(ratio);
            }
            const double avgAtt = attSum / static_cast<double>(std::max(1, (r1 - r0) / 4));
            if (avgAtt > 0.05) {
                wSum += avgAtt;
                xwSum += avgAtt * static_cast<double>(c);
            }
        }
        if (wSum > 1.0) {
            cxSum += xwSum / wSum;
            ++validCnt;
        }
    }
    if (validCnt >= 6) return cxSum / static_cast<double>(validCnt);
    return 0.5 * static_cast<double>(params.detCols - 1);
}

void scoreCorSlice(const float *pix, int nx, int ny, double *outSharpness, double *outTv) {
    double gxSq = 0.0, gySq = 0.0, tv = 0.0;
    const int margin = std::max(4, std::min(nx, ny) / 20);
    std::size_t cnt = 0;
    for (int y = margin; y < ny - margin; ++y) {
        const float *row = pix + static_cast<std::size_t>(y) * nx;
        const float *rowN = pix + static_cast<std::size_t>(y + 1) * nx;
        for (int x = margin; x < nx - margin; ++x) {
            const float dx = row[x + 1] - row[x];
            const float dy = rowN[x] - row[x];
            gxSq += static_cast<double>(dx) * dx;
            gySq += static_cast<double>(dy) * dy;
            tv += std::abs(dx) + std::abs(dy);
            ++cnt;
        }
    }
    const double inv = cnt > 0 ? (1.0 / static_cast<double>(cnt)) : 1.0;
    *outSharpness = (1.5 * gxSq + 0.5 * gySq) * inv;
    *outTv = tv * inv;
}

void makeCorThumbnail(const float *pix, int nx, int ny, int targetSize,
                      std::vector<float> *outThumb, int *outW, int *outH) {
    const int tw = std::min(targetSize, nx);
    const int th = std::min(targetSize, ny);
    *outW = tw;
    *outH = th;
    outThumb->resize(static_cast<std::size_t>(tw) * th);
    for (int y = 0; y < th; ++y) {
        const int sy = (y * ny) / th;
        const float *srcRow = pix + static_cast<std::size_t>(sy) * nx;
        float *dstRow = outThumb->data() + static_cast<std::size_t>(y) * tw;
        for (int x = 0; x < tw; ++x) {
            dstRow[x] = srcRow[(x * nx) / tw];
        }
    }
}

HelicalGeometryParams makeBinnedParams(const HelicalGeometryParams &p, int bin) {
    if (bin <= 1) return p;
    HelicalGeometryParams b = p;
    b.detRows = p.detRows / bin;
    b.detCols = p.detCols / bin;
    b.pixelSizeMm = p.pixelSizeMm * bin;
    b.voxelSizeMm = p.voxelSizeMm * bin;
    b.uCorPx = (p.uCorPx - 0.5 * (bin - 1)) / static_cast<double>(bin);
    b.rebinRows = std::clamp(p.rebinRows / bin, 128, 1024);
    b.airBorderWidthPx = std::max(8, p.airBorderWidthPx / bin);
    return b;
}

bool runMultiCorSweepPass(const DatasetScanInfo &info,
                          const HelicalGeometryParams &origParams,
                          const HelicalRoiBox &roi,
                          const std::vector<float> &origAir,
                          double zMm,
                          int binFactor,
                          const std::vector<double> &origCorsPx,
                          HardwareProfile profile,
                          const std::atomic<bool> *cancelFlag,
                          std::vector<std::vector<float>> *outSlices,
                          int *outNx,
                          int *outNy,
                          QString *error) {
    const int bin = std::max(1, binFactor);
    const HelicalGeometryParams bp = makeBinnedParams(origParams, bin);
    std::vector<float> bAir;
    if (bin > 1) {
        bin2DProjection(origAir.data(), origParams.detRows, origParams.detCols, bin, &bAir);
    } else {
        bAir = origAir;
    }

    const int nx = roi.nx(bp.voxelSizeMm);
    const int ny = roi.ny(bp.voxelSizeMm);
    const int numCors = static_cast<int>(origCorsPx.size());
    *outNx = nx;
    *outNy = ny;

    const bool ccw = (bp.rotationDir == RotationDirection::CounterClockwise);
    std::vector<double> geomCors(static_cast<std::size_t>(numCors));
    for (int i = 0; i < numCors; ++i) {
        double cBin = (origCorsPx[static_cast<std::size_t>(i)] - 0.5 * (bin - 1)) / static_cast<double>(bin);
        if (ccw) cBin = static_cast<double>(bp.detCols - 1) - cBin;
        geomCors[static_cast<std::size_t>(i)] = cBin;
    }

    HelicalGeometryParams midParams = bp;
    midParams.uCorPx = (origCorsPx[static_cast<std::size_t>(numCors / 2)] - 0.5 * (bin - 1)) / static_cast<double>(bin);
    const KatsevichTables tables = buildKatsevichTables(midParams, roi);

    int kLo = 0, kHi = 0;
    computeRequiredViewRange(bp, roi, zMm, zMm, &kLo, &kHi);
    const int stride = (bin >= 2 && bp.projsPerTurn >= 1200) ? 2 : 1;
    std::vector<int> viewIndices;
    for (int k = kLo; k <= kHi; k += stride) viewIndices.push_back(k);
    if (viewIndices.size() < 2) {
        if (error) *error = QStringLiteral("Insufficient views for COR calibration");
        return false;
    }

    // Build exact fetch list: viewIndices[0..N-1] plus trailing next frame for last view
    std::vector<int> fetchIndices = viewIndices;
    fetchIndices.push_back(std::min(origParams.totalFrames - 1, viewIndices.back() + stride));

    HelicalGeometryParams effParams = bp;
    effParams.projsPerTurn = std::max(1, bp.projsPerTurn / stride);
    KatsevichTables effTables = tables;
    effTables.deltaS = tables.deltaS * static_cast<double>(stride);

    const HardwareCaps caps = probeHardwareCaps();
    const bool useGpu = (profile != HardwareProfile::CpuOnly) && caps.cudaCompiled && !caps.gpus.empty();

    ParallelProjectionStream stream(info, origParams, fetchIndices, bin, profile, /*populateCache=*/true, cancelFlag);

    const std::size_t sliceCount = static_cast<std::size_t>(nx) * ny;
    std::vector<float> stacked(static_cast<std::size_t>(numCors) * sliceCount, 0.0f);

#ifdef CT_HELICAL_CUDA
    if (useGpu) {
        cuda::HelicalCudaSession sess;
        std::string gErr;
        if (sess.initialize(caps.gpus.front().deviceId, detail::toCudaCfg(effParams, effTables),
                            detail::toCudaTables(effTables), bAir.data(), nx, ny, numCors, &gErr)) {
            std::shared_ptr<const std::vector<float>> f0;
            if (!stream.next(0, &f0, error)) return false;
            if (!sess.uploadAndPreprocess(f0->data(), 0, &gErr)) {
                if (error) *error = QString::fromStdString(gErr);
                return false;
            }
            int prevSlot = 0;
            for (std::size_t i = 0; i < viewIndices.size(); ++i) {
                if (cancelFlag && cancelFlag->load()) {
                    if (error) *error = QStringLiteral("Canceled");
                    return false;
                }
                std::shared_ptr<const std::vector<float>> f1;
                if (!stream.next(i + 1, &f1, error)) return false;
                const int nextSlot = 1 - prevSlot;
                if (!sess.uploadAndPreprocess(f1->data(), nextSlot, &gErr)) {
                    if (error) *error = QString::fromStdString(gErr);
                    return false;
                }
                double ang = 0.0, zSrc = 0.0;
                computeViewPose(bp, viewIndices[i], &ang, &zSrc);
                if (!sess.filterAndBackprojectMultiCor(prevSlot, nextSlot, ang, zSrc, roi.xMinMm, roi.yMinMm, zMm,
                                                       bp.voxelSizeMm, geomCors, &gErr)) {
                    if (error) *error = QString::fromStdString(gErr);
                    return false;
                }
                prevSlot = nextSlot;
            }
            if (!sess.downloadVolume(stacked.data(), numCors, &gErr)) {
                if (error) *error = QString::fromStdString(gErr);
                return false;
            }
            outSlices->resize(static_cast<std::size_t>(numCors));
            for (int m = 0; m < numCors; ++m) {
                (*outSlices)[static_cast<std::size_t>(m)].assign(
                    stacked.begin() + static_cast<std::ptrdiff_t>(m * sliceCount),
                    stacked.begin() + static_cast<std::ptrdiff_t>((m + 1) * sliceCount));
            }
            ct::logging::info("helical", "COR GPU sweep ({}x bin, {} cands, {}T I/O): RAM cache hits {}/{}",
                              bin, numCors, stream.readerThreadsUsed(), stream.cacheHits(), stream.totalFrames());
            return true;
        }
    }
#endif

    const int threads = std::max(1, caps.logicalCpuCores - 1);
    std::shared_ptr<const std::vector<float>> f0, f1;
    std::vector<float> p0, p1, filt;
    if (!stream.next(0, &f0, error)) return false;
    preprocessProjectionCpu(f0->data(), bAir.data(), effParams, &p0);
    for (std::size_t i = 0; i < viewIndices.size(); ++i) {
        if (cancelFlag && cancelFlag->load()) {
            if (error) *error = QStringLiteral("Canceled");
            return false;
        }
        if (!stream.next(i + 1, &f1, error)) return false;
        preprocessProjectionCpu(f1->data(), bAir.data(), effParams, &p1);
        filterPairKatsevichCpu(p0.data(), p1.data(), effParams, effTables, threads, &filt);
        double ang = 0.0, zSrc = 0.0;
        computeViewPose(bp, viewIndices[i], &ang, &zSrc);
        for (int m = 0; m < numCors; ++m) {
            backprojectViewCpu(filt.data(), effParams, ang, zSrc, roi.xMinMm, roi.yMinMm, zMm - 0.5 * bp.voxelSizeMm,
                               bp.voxelSizeMm, nx, ny, 1, geomCors[static_cast<std::size_t>(m)], threads,
                               stacked.data() + static_cast<std::size_t>(m) * sliceCount);
        }
        p0.swap(p1);
    }
    outSlices->resize(static_cast<std::size_t>(numCors));
    for (int m = 0; m < numCors; ++m) {
        (*outSlices)[static_cast<std::size_t>(m)].assign(
            stacked.begin() + static_cast<std::ptrdiff_t>(m * sliceCount),
            stacked.begin() + static_cast<std::ptrdiff_t>((m + 1) * sliceCount));
    }
    return true;
}

} // namespace

CorSearchResult calibrateCorTwoStage(const DatasetScanInfo &info,
                                     const HelicalGeometryParams &params,
                                     const HelicalRoiBox &roi,
                                     const std::vector<float> &airField,
                                     const CorSearchOptions &opts,
                                     HardwareProfile profile,
                                     const std::atomic<bool> *cancelFlag,
                                     const ProgressCallback &progressCb) {
    QElapsedTimer timer;
    timer.start();
    CorSearchResult res;
    if (!validateAirFieldSize(params, airField, &res.errorText)) {
        return res;
    }

    double coarseCenter = opts.manualCenterPx;
    if (opts.useProjectionCoarseInit) {
        if (progressCb) {
            ReconProgress p;
            p.stageText = QStringLiteral("COR Stage 1: projection coarse estimate...");
            progressCb(p);
        }
        coarseCenter = estimateCoarseProjectionCor(info, params, airField, opts.zMm, profile, cancelFlag);
    }
    res.coarseProjCorPx = coarseCenter;

    std::vector<double> coarseCors;
    const double cStep = std::max(0.5, opts.coarseStepPx);
    for (double off = -opts.coarseHalfRangePx; off <= opts.coarseHalfRangePx + 1e-6; off += cStep) {
        coarseCors.push_back(coarseCenter + off);
    }
    if (progressCb) {
        ReconProgress p;
        p.stageText = QStringLiteral("COR Stage 2A: coarse GPU sharpness sweep (%1 candidates)...").arg(coarseCors.size());
        progressCb(p);
    }

    std::vector<std::vector<float>> coarseSlices;
    int cNx = 0, cNy = 0;
    if (!runMultiCorSweepPass(info, params, roi, airField, opts.zMm, std::max(2, opts.previewBinFactor),
                              coarseCors, profile, cancelFlag, &coarseSlices, &cNx, &cNy, &res.errorText)) {
        return res;
    }

    double bestCoarseCor = coarseCenter;
    double bestCoarseScore = -1.0;
    for (std::size_t i = 0; i < coarseCors.size(); ++i) {
        double sharp = 0.0, tv = 1.0;
        scoreCorSlice(coarseSlices[i].data(), cNx, cNy, &sharp, &tv);
        const double score = sharp / std::max(1e-12, tv);
        if (score > bestCoarseScore) {
            bestCoarseScore = score;
            bestCoarseCor = coarseCors[i];
        }
    }

    std::vector<double> fineCors;
    const double fStep = std::max(0.1, opts.fineStepPx);
    for (double off = -opts.fineHalfRangePx; off <= opts.fineHalfRangePx + 1e-6; off += fStep) {
        fineCors.push_back(bestCoarseCor + off);
    }
    if (progressCb) {
        ReconProgress p;
        p.stageText = QStringLiteral("COR Stage 2B: fine GPU sweep around %1 px (%2 candidates)...")
                          .arg(bestCoarseCor, 0, 'f', 1)
                          .arg(fineCors.size());
        progressCb(p);
    }

    std::vector<std::vector<float>> fineSlices;
    int fNx = 0, fNy = 0;
    if (!runMultiCorSweepPass(info, params, roi, airField, opts.zMm, std::max(1, opts.previewBinFactor),
                              fineCors, profile, cancelFlag, &fineSlices, &fNx, &fNy, &res.errorText)) {
        return res;
    }

    const int fineBin = std::max(1, opts.previewBinFactor);
    int bestIdx = 0;
    double bestScore = -1.0;
    std::vector<CorCandidate> allFine(fineCors.size());
    for (std::size_t i = 0; i < fineCors.size(); ++i) {
        auto &cand = allFine[i];
        cand.uCorPx = fineCors[i];
        scoreCorSlice(fineSlices[i].data(), fNx, fNy, &cand.sharpnessScore, &cand.tvScore);
        cand.combinedScore = cand.sharpnessScore / std::max(1e-12, cand.tvScore);
        makeCorThumbnail(fineSlices[i].data(), fNx, fNy, 200, &cand.thumbPixels, &cand.thumbWidth, &cand.thumbHeight);
        cand.sliceWidth = fNx;
        cand.sliceHeight = fNy;
        cand.voxelSizeMm = params.voxelSizeMm * static_cast<double>(fineBin);
        cand.slicePixels = std::move(fineSlices[i]);
        if (cand.combinedScore > bestScore) {
            bestScore = cand.combinedScore;
            bestIdx = static_cast<int>(i);
        }
    }

    const int stripHalf = 3;
    int i0 = std::max(0, bestIdx - stripHalf);
    int i1 = std::min(static_cast<int>(allFine.size()) - 1, i0 + 2 * stripHalf);
    i0 = std::max(0, i1 - 2 * stripHalf);
    for (int i = i0; i <= i1; ++i) {
        res.fineCandidates.push_back(std::move(allFine[static_cast<std::size_t>(i)]));
    }

    res.bestCorPx = fineCors[static_cast<std::size_t>(bestIdx)];
    res.elapsedSec = static_cast<double>(timer.elapsed()) * 0.001;
    res.summary = QStringLiteral("Coarse=%1 px -> Best=%2 px (%3s)")
                      .arg(res.coarseProjCorPx, 0, 'f', 1)
                      .arg(res.bestCorPx, 0, 'f', 2)
                      .arg(res.elapsedSec, 0, 'f', 1);
    res.ok = true;
    ct::logging::info("helical", "Two-stage COR calibration: {}", res.summary.toStdString());
    return res;
}

} // namespace ct::helical
