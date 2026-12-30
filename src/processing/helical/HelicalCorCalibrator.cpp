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
    const int halfSamples = nSamples / 2;
    const double rawMidRow = params.verticalFlip
                                 ? (static_cast<double>(params.detRows - 1) - params.effectiveVCenterPx())
                                 : params.effectiveVCenterPx();
    const int vCenterRow = std::clamp(static_cast<int>(std::llround(rawMidRow)), 0, std::max(0, params.detRows - 1));
    const int r0 = std::max(0, vCenterRow - 40);
    const int r1 = std::min(params.detRows, vCenterRow + 40);

    std::vector<int> sampleIndices;
    sampleIndices.reserve(static_cast<std::size_t>(nSamples));
    for (int i = 0; i < nSamples; ++i) {
        const int off = static_cast<int>(
            std::llround(static_cast<double>(i) * static_cast<double>(params.projsPerTurn) / static_cast<double>(nSamples)));
        sampleIndices.push_back(std::clamp(kStart + off, 0, params.totalFrames - 1));
    }
    ParallelProjectionStream stream(info, params, sampleIndices, 1, profile, false, cancelFlag);

    std::vector<double> viewCx(static_cast<std::size_t>(nSamples), -1.0);
    std::vector<double> colProfile(static_cast<std::size_t>(std::max(1, params.detCols)), 0.0);
    double cxSum = 0.0;
    int validCnt = 0;
    const int rowSamples = std::max(1, (r1 - r0 + 3) / 4);
    const int borderCols = std::min(8, std::max(2, params.detCols / 100));
    for (std::size_t i = 0; i < sampleIndices.size(); ++i) {
        std::shared_ptr<const std::vector<float>> rawPtr;
        if (!stream.next(i, &rawPtr, nullptr) || !rawPtr) continue;
        const auto &raw = *rawPtr;
        double maxAtt = 0.0;
        for (int c = 0; c < params.detCols; ++c) {
            double attSum = 0.0;
            for (int r = r0; r < r1; r += 4) {
                const std::size_t off = static_cast<std::size_t>(r) * params.detCols + c;
                const float ratio = std::clamp(raw[off] / std::max(1.0f, airField[off]), 1e-4f, 2.0f);
                attSum += -std::log(ratio);
            }
            const double avgAtt = attSum / static_cast<double>(rowSamples);
            colProfile[static_cast<std::size_t>(c)] = avgAtt;
            if (avgAtt > maxAtt) maxAtt = avgAtt;
        }
        if (maxAtt < 0.06) continue;
        // Skip laterally truncated views where the object touches the detector edge
        double edgeMax = 0.0;
        for (int c = 0; c < borderCols; ++c) {
            edgeMax = std::max(edgeMax, colProfile[static_cast<std::size_t>(c)]);
            edgeMax = std::max(edgeMax, colProfile[static_cast<std::size_t>(params.detCols - 1 - c)]);
        }
        const double thresh = std::max(0.05, 0.15 * maxAtt);
        double wSum = 0.0, xwSum = 0.0;
        for (int c = 0; c < params.detCols; ++c) {
            const double a = colProfile[static_cast<std::size_t>(c)];
            if (a > thresh) {
                wSum += a;
                xwSum += a * static_cast<double>(c);
            }
        }
        if (wSum > 1.0) {
            const double cx = xwSum / wSum;
            if (edgeMax <= 0.30 * maxAtt) {
                viewCx[i] = cx;
            }
            cxSum += cx;
            ++validCnt;
        }
    }
    // Pairwise opposite-angle (phi, phi+180) midpoints cancel arbitrary off-center swings;
    // taking their median resists truncated or partially occluded views.
    std::vector<double> pairMids;
    pairMids.reserve(static_cast<std::size_t>(halfSamples));
    for (int i = 0; i < halfSamples; ++i) {
        const double a = viewCx[static_cast<std::size_t>(i)];
        const double b = viewCx[static_cast<std::size_t>(i + halfSamples)];
        if (a >= 0.0 && b >= 0.0) pairMids.push_back(0.5 * (a + b));
    }
    if (pairMids.size() >= 4) {
        std::sort(pairMids.begin(), pairMids.end());
        return pairMids[pairMids.size() / 2];
    }
    if (validCnt >= 6) return cxSum / static_cast<double>(validCnt);
    return 0.5 * static_cast<double>(params.detCols - 1);
}

void scoreCorSlice(const float *pix,
                   int nx,
                   int ny,
                   double xMinMm,
                   double yMinMm,
                   double voxMm,
                   double safeRadiusMm,
                   double *outSharpness,
                   double *outTv) {
    // Score 3x3 binomial-smoothed non-negative gradient energy penalized by coherent negative
    // undershoot energy strictly inside the untruncated circular FOV (safeRadiusMm):
    //   1) 3x3 smoothing suppresses uncorrelated 1-px quantum shot noise by ~16x (critical at bin=1),
    //   2) clamping max(0, f_smooth) prevents fake negative-trench gradient spikes,
    //   3) penalizing mean(min(0, f_smooth)^2) crushes COR-error double-arc / crescent caustics,
    //   4) 2-px stencil border (instead of 5% box crop) avoids clipping off-center parts inside rSafe.
    if (!pix || nx < 6 || ny < 6) {
        *outSharpness = 0.0;
        *outTv = 1.0;
        return;
    }
    const int margin = 2;
    const double rSafeSq = safeRadiusMm * safeRadiusMm;
    const double fixedArea = static_cast<double>(std::max(1, (nx - 2 * margin) * (ny - 2 * margin)));

    auto smoothAt = [&](int x, int y) noexcept -> float {
        const float *rM = pix + static_cast<std::size_t>(y - 1) * nx;
        const float *r0 = pix + static_cast<std::size_t>(y) * nx;
        const float *rP = pix + static_cast<std::size_t>(y + 1) * nx;
        const float v = (rM[x - 1] + 2.0f * rM[x] + rM[x + 1] +
                         2.0f * r0[x - 1] + 4.0f * r0[x] + 2.0f * r0[x + 1] +
                         rP[x - 1] + 2.0f * rP[x] + rP[x + 1]) * 0.0625f;
        return std::isfinite(v) ? v : 0.0f;
    };

    double gxSq = 0.0, gySq = 0.0, tv = 0.0, negSq = 0.0;
    std::size_t cnt = 0;
    for (int y = margin; y < ny - margin; ++y) {
        const double yMm = yMinMm + (static_cast<double>(y) + 0.5) * voxMm;
        for (int x = margin; x < nx - margin; ++x) {
            const double xMm = xMinMm + (static_cast<double>(x) + 0.5) * voxMm;
            if (xMm * xMm + yMm * yMm > rSafeSq) continue;
            const float sC = smoothAt(x, y);
            const float sX = smoothAt(x + 1, y);
            const float sY = smoothAt(x, y + 1);
            if (sC < 0.0f) negSq += static_cast<double>(sC) * static_cast<double>(sC);
            const float pC = std::max(0.0f, sC);
            const float dx = std::max(0.0f, sX) - pC;
            const float dy = std::max(0.0f, sY) - pC;
            gxSq += static_cast<double>(dx) * dx;
            gySq += static_cast<double>(dy) * dy;
            tv += std::abs(dx) + std::abs(dy);
            ++cnt;
        }
    }
    if (cnt <= 8) {
        *outSharpness = 0.0;
        *outTv = 1.0;
        return;
    }
    const double gradE = (gxSq + gySq) / fixedArea;
    const double negE = negSq / fixedArea;
    const double negPenalty = 1.0 + 4.0 * negE / std::max(1e-18, gradE);
    *outSharpness = gradE / negPenalty;
    *outTv = tv / fixedArea;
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
    b.vCenterPx = (p.effectiveVCenterPx() - 0.5 * (bin - 1)) / static_cast<double>(bin);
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

    const std::size_t sliceCount = static_cast<std::size_t>(nx) * ny;
    const std::uint64_t sliceBytes = static_cast<std::uint64_t>(sliceCount) * sizeof(float);
    // Bound per-pass candidate count to safe GPU VRAM & host RAM budgets (prevents OOM at 1x on 3000^2 detectors)
    int maxChunkCors = numCors;
    if (sliceBytes > 0) {
        if (useGpu && caps.gpus.front().freeVramBytes > (512ULL << 20)) {
            const std::uint64_t vramBudget = (caps.gpus.front().freeVramBytes - (512ULL << 20)) / 2ULL;
            maxChunkCors = std::min(maxChunkCors, std::max(1, static_cast<int>(vramBudget / sliceBytes)));
        }
        if (caps.freeRamBytes > (512ULL << 20)) {
            const std::uint64_t ramBudget = (caps.freeRamBytes - (512ULL << 20)) / 4ULL;
            maxChunkCors = std::min(maxChunkCors, std::max(1, static_cast<int>(ramBudget / sliceBytes)));
        }
    }
    if (maxChunkCors < numCors) {
        outSlices->clear();
        outSlices->reserve(static_cast<std::size_t>(numCors));
        for (int start = 0; start < numCors; start += maxChunkCors) {
            const int end = std::min(numCors, start + maxChunkCors);
            std::vector<double> subCors(origCorsPx.begin() + start, origCorsPx.begin() + end);
            std::vector<std::vector<float>> subSlices;
            if (!runMultiCorSweepPass(info, origParams, roi, origAir, zMm, binFactor, subCors,
                                      profile, cancelFlag, &subSlices, outNx, outNy, error)) {
                return false;
            }
            for (auto &sl : subSlices) outSlices->push_back(std::move(sl));
        }
        return true;
    }

    ParallelProjectionStream stream(info, origParams, fetchIndices, bin, profile, /*populateCache=*/true, cancelFlag);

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

    const double isoMmPerPx = (params.sddMm > 1e-6) ? (params.pixelSizeMm * params.sodMm / params.sddMm) : params.voxelSizeMm;
    const double detMinCor = 0.15 * static_cast<double>(params.detCols);
    const double detMaxCor = 0.85 * static_cast<double>(params.detCols - 1);
    coarseCenter = std::clamp(coarseCenter, detMinCor, detMaxCor);
    auto safeRadiusForCor = [&](double corPx, double voxMm) {
        const double minHalfCols = std::min(corPx, static_cast<double>(params.detCols - 1) - corPx);
        return std::max(1.0, minHalfCols * isoMmPerPx - 2.0 * voxMm);
    };

    const double cStep = std::max(0.5, opts.coarseStepPx);
    const double cHalf = std::min(std::max(cStep, opts.coarseHalfRangePx), 0.20 * static_cast<double>(params.detCols));
    const int coarseBin = std::max(2, opts.previewBinFactor);
    const double coarseVox = params.voxelSizeMm * static_cast<double>(coarseBin);
    double bestCoarseCor = coarseCenter;
    double bestCoarseScore = -1.0;

    // Stage 2A with automatic boundary expansion (up to 2 shifts if peak lands on search edge,
    // preventing false boundary lock when initial COR is > coarseHalfRange away from truth).
    double winCenter = coarseCenter;
    for (int expandPass = 0; expandPass < 3; ++expandPass) {
        std::vector<double> coarseCors;
        for (double off = -cHalf; off <= cHalf + 1e-6; off += cStep) {
            const double c = winCenter + off;
            if (c >= detMinCor && c <= detMaxCor) coarseCors.push_back(c);
        }
        if (coarseCors.empty()) coarseCors.push_back(winCenter);
        if (progressCb) {
            ReconProgress p;
            p.stageText = QStringLiteral("COR Stage 2A: coarse GPU sharpness sweep (%1 candidates)...")
                              .arg(coarseCors.size());
            progressCb(p);
        }

        std::vector<std::vector<float>> coarseSlices;
        int cNx = 0, cNy = 0;
        if (!runMultiCorSweepPass(info, params, roi, airField, opts.zMm, coarseBin,
                                  coarseCors, profile, cancelFlag, &coarseSlices, &cNx, &cNy, &res.errorText)) {
            return res;
        }

        double coarseFixedRadius = safeRadiusForCor(winCenter, coarseVox);
        for (double c : coarseCors) coarseFixedRadius = std::min(coarseFixedRadius, safeRadiusForCor(c, coarseVox));
        int passBestIdx = 0;
        double passBestScore = -1.0;
        for (std::size_t i = 0; i < coarseCors.size(); ++i) {
            double sharp = 0.0, tv = 1.0;
            scoreCorSlice(coarseSlices[i].data(), cNx, cNy, roi.xMinMm, roi.yMinMm, coarseVox,
                          coarseFixedRadius, &sharp, &tv);
            const double score = std::sqrt(std::max(0.0, sharp));
            if (score > passBestScore) {
                passBestScore = score;
                passBestIdx = static_cast<int>(i);
            }
        }
        if (passBestScore > bestCoarseScore) {
            bestCoarseScore = passBestScore;
            bestCoarseCor = coarseCors[static_cast<std::size_t>(passBestIdx)];
        }
        const bool hitLo = (passBestIdx == 0) && (coarseCors.front() > detMinCor + cStep);
        const bool hitHi = (passBestIdx + 1 == static_cast<int>(coarseCors.size())) &&
                           (coarseCors.back() < detMaxCor - cStep);
        if (!hitLo && !hitHi) break;
        winCenter = std::clamp(bestCoarseCor + (hitHi ? 0.5 * cHalf : -0.5 * cHalf), detMinCor, detMaxCor);
    }

    std::vector<double> fineCors;
    const double fStep = std::max(0.1, opts.fineStepPx);
    for (double off = -opts.fineHalfRangePx; off <= opts.fineHalfRangePx + 1e-6; off += fStep) {
        const double c = bestCoarseCor + off;
        if (c >= detMinCor && c <= detMaxCor) fineCors.push_back(c);
    }
    if (fineCors.empty()) fineCors.push_back(bestCoarseCor);
    if (progressCb) {
        ReconProgress p;
        p.stageText = QStringLiteral("COR Stage 2B: fine GPU sweep around %1 px (%2 candidates)...")
                          .arg(bestCoarseCor, 0, 'f', 1)
                          .arg(fineCors.size());
        progressCb(p);
    }

    const int fineBin = std::max(1, opts.previewBinFactor);
    const double fineVox = params.voxelSizeMm * static_cast<double>(fineBin);
    double fineFixedRadius = safeRadiusForCor(bestCoarseCor, fineVox);
    for (double c : fineCors) fineFixedRadius = std::min(fineFixedRadius, safeRadiusForCor(c, fineVox));
    std::vector<std::vector<float>> fineSlices;
    int fNx = 0, fNy = 0;
    if (!runMultiCorSweepPass(info, params, roi, airField, opts.zMm, fineBin,
                              fineCors, profile, cancelFlag, &fineSlices, &fNx, &fNy, &res.errorText)) {
        return res;
    }

    int bestIdx = 0;
    double bestScore = -1.0;
    std::vector<CorCandidate> allFine(fineCors.size());
    for (std::size_t i = 0; i < fineCors.size(); ++i) {
        auto &cand = allFine[i];
        cand.uCorPx = fineCors[i];
        scoreCorSlice(fineSlices[i].data(), fNx, fNy, roi.xMinMm, roi.yMinMm, fineVox,
                      fineFixedRadius, &cand.sharpnessScore, &cand.tvScore);
        cand.combinedScore = std::sqrt(std::max(0.0, cand.sharpnessScore));
        makeCorThumbnail(fineSlices[i].data(), fNx, fNy, 200, &cand.thumbPixels, &cand.thumbWidth, &cand.thumbHeight);
        cand.sliceWidth = fNx;
        cand.sliceHeight = fNy;
        cand.voxelSizeMm = fineVox;
        cand.slicePixels = std::move(fineSlices[i]);
        if (cand.combinedScore > bestScore) {
            bestScore = cand.combinedScore;
            bestIdx = static_cast<int>(i);
        }
    }

    double refinedCor = fineCors[static_cast<std::size_t>(bestIdx)];
    if (bestIdx > 0 && bestIdx + 1 < static_cast<int>(allFine.size())) {
        const double sL = allFine[static_cast<std::size_t>(bestIdx - 1)].combinedScore;
        const double sC = allFine[static_cast<std::size_t>(bestIdx)].combinedScore;
        const double sR = allFine[static_cast<std::size_t>(bestIdx + 1)].combinedScore;
        const double denom = (sL - 2.0 * sC + sR);
        if (denom < -1e-18) {
            const double delta = std::clamp(0.5 * (sL - sR) / denom, -0.5, 0.5);
            refinedCor = fineCors[static_cast<std::size_t>(bestIdx)] + delta * fStep;
        }
    }

    // Reconstruct and verify the exact sub-pixel parabolic peak so it is genuinely sharper
    // AND appears directly inside the comparison strip for visual inspection.
    if (std::abs(refinedCor - allFine[static_cast<std::size_t>(bestIdx)].uCorPx) >= 0.015 &&
        !(cancelFlag && cancelFlag->load())) {
        std::vector<std::vector<float>> subSlices;
        int sNx = 0, sNy = 0;
        QString subErr;
        if (runMultiCorSweepPass(info, params, roi, airField, opts.zMm, fineBin,
                                 {refinedCor}, profile, cancelFlag, &subSlices, &sNx, &sNy, &subErr) &&
            !subSlices.empty()) {
            CorCandidate subCand;
            subCand.uCorPx = refinedCor;
            scoreCorSlice(subSlices[0].data(), sNx, sNy, roi.xMinMm, roi.yMinMm, fineVox,
                          fineFixedRadius, &subCand.sharpnessScore, &subCand.tvScore);
            subCand.combinedScore = std::sqrt(std::max(0.0, subCand.sharpnessScore));
            if (subCand.combinedScore >= bestScore) {
                makeCorThumbnail(subSlices[0].data(), sNx, sNy, 200,
                                 &subCand.thumbPixels, &subCand.thumbWidth, &subCand.thumbHeight);
                subCand.sliceWidth = sNx;
                subCand.sliceHeight = sNy;
                subCand.voxelSizeMm = params.voxelSizeMm * static_cast<double>(fineBin);
                subCand.slicePixels = std::move(subSlices[0]);
                auto pos = std::lower_bound(
                    allFine.begin(), allFine.end(), refinedCor,
                    [](const CorCandidate &a, double v) { return a.uCorPx < v; });
                bestIdx = static_cast<int>(std::distance(allFine.begin(), pos));
                allFine.insert(pos, std::move(subCand));
            } else {
                // Keep verified discrete peak when non-quadratic profile makes interpolated point softer
                refinedCor = allFine[static_cast<std::size_t>(bestIdx)].uCorPx;
            }
        } else {
            refinedCor = allFine[static_cast<std::size_t>(bestIdx)].uCorPx;
        }
    }

    const int stripHalf = 3;
    int i0 = std::max(0, bestIdx - stripHalf);
    int i1 = std::min(static_cast<int>(allFine.size()) - 1, i0 + 2 * stripHalf);
    i0 = std::max(0, i1 - 2 * stripHalf);
    for (int i = i0; i <= i1; ++i) {
        res.fineCandidates.push_back(std::move(allFine[static_cast<std::size_t>(i)]));
    }

    res.bestCorPx = refinedCor;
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
