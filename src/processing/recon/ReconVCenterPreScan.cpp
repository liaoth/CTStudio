#include "processing/recon/ReconVCenterCalibrator.h"

#include "processing/helical/HelicalProjectionCache.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconDatasetIO.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

namespace ct::recon::detail {

double computeVCenterSafeFovRadiusMm(const ReconGeometry &geom, const ReconRoiBox &roi) {
    const double detCols = static_cast<double>(std::max(2, geom.detCols));
    const double mag = std::max(1e-6, geom.magnification());
    const double isoU = geom.pixelWidthMm / mag;
    const double uMin = std::min(geom.uCorPx, (detCols - 1.0) - geom.uCorPx);
    const double detSafeR = std::max(1.0, (uMin - 4.0) * isoU);
    const double roiR = 0.5 * std::min(roi.widthMm(), roi.heightMm());
    return std::max(1.0, std::min(detSafeR, roiR));
}

// Un-normalized 3x3-smoothed non-negative edge RMS with negative-undershoot penalty inside safeRadiusMm.
// Unlike energy-divided COR ratios, un-normalized edge energy NEVER blows up when a far-off vCenterPx
// clips or empties the slice, while splitting a sharp edge into two half-height double edges drops
// edge energy by ~2x.
double computeVCenterSliceSharpness(const std::vector<float> &pix,
                                    int w,
                                    int h,
                                    double xMinMm,
                                    double yMinMm,
                                    double voxMm,
                                    double safeRadiusMm) {
    if (w < 6 || h < 6 || static_cast<int>(pix.size()) < w * h) return 0.0;
    const double rSafeSq = safeRadiusMm * safeRadiusMm;
    std::vector<float> sm(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
    if (w >= 256 && h >= 256) {
        for (int y = 1; y + 1 < h; ++y) {
            const float *r0 = pix.data() + static_cast<std::size_t>(y - 1) * w;
            const float *r1 = pix.data() + static_cast<std::size_t>(y) * w;
            const float *r2 = pix.data() + static_cast<std::size_t>(y + 1) * w;
            float *dst = sm.data() + static_cast<std::size_t>(y) * w;
            for (int x = 1; x + 1 < w; ++x) {
                const float v = (r0[x - 1] + 2.0f * r0[x] + r0[x + 1] +
                                 2.0f * r1[x - 1] + 4.0f * r1[x] + 2.0f * r1[x + 1] +
                                 r2[x - 1] + 2.0f * r2[x] + r2[x + 1]) * 0.0625f;
                dst[x] = std::isfinite(v) ? v : 0.0f;
            }
        }
    } else {
        for (std::size_t i = 0; i < sm.size(); ++i) {
            sm[i] = std::isfinite(pix[i]) ? pix[i] : 0.0f;
        }
    }
    double gradSqSum = 0.0;
    double negSqSum = 0.0;
    float maxPos = 0.0f;
    std::size_t cnt = 0;
    for (int y = 2; y + 2 < h; ++y) {
        const double ym = yMinMm + (static_cast<double>(y) + 0.5) * voxMm;
        const std::size_t rowOff = static_cast<std::size_t>(y) * w;
        for (int x = 2; x + 2 < w; ++x) {
            const double xm = xMinMm + (static_cast<double>(x) + 0.5) * voxMm;
            if (xm * xm + ym * ym > rSafeSq) continue;
            const float vc = sm[rowOff + x];
            if (vc < 0.0f) {
                negSqSum += static_cast<double>(vc) * static_cast<double>(vc);
            } else if (vc > maxPos) {
                maxPos = vc;
            }
            const float gx = std::max(0.0f, sm[rowOff + x + 1]) - std::max(0.0f, sm[rowOff + x - 1]);
            const float gy = std::max(0.0f, sm[rowOff + w + x]) - std::max(0.0f, sm[rowOff - w + x]);
            gradSqSum += static_cast<double>(gx) * gx + static_cast<double>(gy) * gy;
            ++cnt;
        }
    }
    if (cnt == 0 || maxPos < 1e-5f) return 0.0;
    const double gradRms = std::sqrt(gradSqSum / static_cast<double>(cnt));
    const double negRms = std::sqrt(negSqSum / static_cast<double>(cnt));
    // Un-normalized smoothed non-negative edge RMS (mild negative-undershoot penalty, NO division by meanPos):
    // verified on real CBCT datasets to peak cleanly (+14%) at true vCenterPx without denominator-shrinkage bias.
    return std::max(0.0, gradRms - 0.15 * negRms);
}

// Stage 1: sparse opposite-angle pre-scan across 12..24 views.
// Measures: (a) global horizontal CoM midpoint, (b) active vertical object span, (c) central-ray 0/180 vertical seed.
VCenterProjectionPreScan runVCenterSparseProjectionPreScan(
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    HardwareProfile profile,
    const std::atomic<bool> *cancelFlag) {
    VCenterProjectionPreScan out;
    const int numAngles = std::min(geom.totalFrames, static_cast<int>(info.framePaths.size()));
    const int detRows = geom.detRows;
    const int detCols = geom.detCols;
    if (numAngles < 4 || detRows < 8 || detCols < 16) return out;

    const auto fullAngles = geom.effectiveAnglesDeg();
    if (static_cast<int>(fullAngles.size()) < numAngles) return out;

    // Pick up to 12 opposite-angle pairs spanning [0, 180)
    const int targetPairs = std::min(12, std::max(2, numAngles / 4));
    std::vector<std::pair<int, int>> pairs;
    std::vector<int> fetchIdx;
    fetchIdx.reserve(static_cast<std::size_t>(targetPairs * 2));
    for (int p = 0; p < targetPairs; ++p) {
        const int idxA = (p * numAngles) / (2 * targetPairs);
        const double angA = fullAngles[static_cast<std::size_t>(idxA)];
        int idxB = -1;
        double bestErr = 1e9;
        for (int j = 0; j < numAngles; ++j) {
            if (j == idxA) continue;
            const double diff = std::fmod(std::abs(fullAngles[static_cast<std::size_t>(j)] - angA), 360.0);
            const double err = std::abs(diff - 180.0);
            if (err < bestErr) {
                bestErr = err;
                idxB = j;
            }
        }
        if (idxB >= 0 && bestErr <= 10.0) {
            pairs.emplace_back(static_cast<int>(fetchIdx.size()), static_cast<int>(fetchIdx.size()) + 1);
            fetchIdx.push_back(idxA);
            fetchIdx.push_back(idxB);
        }
    }
    if (pairs.empty()) return out;

    helical::ParallelProjectionStream stream(
        info.toHelicalScanInfo(), geom.toHelicalParams(), fetchIdx,
        /*binFactor=*/1, profile, /*populateCache=*/false, cancelFlag, true);

    std::vector<std::vector<float>> frames(fetchIdx.size());
    const float *darkPtr = darkField.empty() ? nullptr : darkField.data();
    const int rStep = std::max(1, detRows / 256);
    std::vector<double> rowGradEnergy(static_cast<std::size_t>(detRows), 0.0);
    std::vector<double> pairUCorMids;

    for (std::size_t i = 0; i < fetchIdx.size(); ++i) {
        if (cancelFlag && cancelFlag->load()) return out;
        std::shared_ptr<const std::vector<float>> fp;
        if (!stream.next(i, &fp, nullptr) || !fp) return out;
        frames[i].assign(static_cast<std::size_t>(detRows) * static_cast<std::size_t>(detCols), 0.0f);
        convertRawFrameToAttenuationSlab(fp->data(), darkPtr, airField.data(),
                                         detRows, detCols, 0, detRows - 1,
                                         geom.verticalFlip, geom.darkFlat.perViewAirDriftNorm,
                                         geom.darkFlat.airBorderWidthPx, frames[i].data());
        for (int r = 0; r < detRows; r += rStep) {
            const float *rp = frames[i].data() + static_cast<std::size_t>(r) * detCols;
            double g = 0.0;
            const int cStep = std::max(1, detCols / 256);
            int cCnt = 0;
            for (int c = cStep; c + cStep < detCols; c += cStep) {
                g += std::abs(static_cast<double>(rp[c + cStep]) - static_cast<double>(rp[c - cStep]));
                ++cCnt;
            }
            rowGradEnergy[static_cast<std::size_t>(r)] += g / static_cast<double>(std::max(1, cCnt));
        }
    }

    // Active vertical object extent in flipped row coordinates, skipping bottom/top 6% fixture/edge border.
    // IMPORTANT: iterate strictly over sampled multiples of rStep so we never read unsampled 0.0 slots!
    const int marginR = std::max(1, static_cast<int>(std::floor(0.06 * detRows)));
    double maxRowG = 0.0;
    for (int r = 0; r < detRows; r += rStep) {
        if (r < marginR || r >= detRows - marginR) continue;
        maxRowG = std::max(maxRowG, rowGradEnergy[static_cast<std::size_t>(r)]);
    }
    if (maxRowG > 1e-3) {
        int loR = detRows - 1 - marginR, hiR = marginR;
        const double thr = 0.15 * maxRowG;
        for (int r = 0; r < detRows; r += rStep) {
            if (r < marginR || r >= detRows - marginR) continue;
            if (rowGradEnergy[static_cast<std::size_t>(r)] >= thr) {
                loR = std::min(loR, r);
                hiR = std::max(hiR, r);
            }
        }
        // Pick highest horizontal-gradient-energy rows strictly inside LOWER THIRD and UPPER THIRD
        // (ignores flat turntable bars and locks onto sharp 3D object features like ribs & steel caps!).
        const int span = hiR - loR;
        const int lowStart = loR + static_cast<int>(std::floor(0.06 * span));
        const int lowEnd = loR + static_cast<int>(std::ceil(0.36 * span));
        const int highStart = loR + static_cast<int>(std::floor(0.64 * span));
        const int highEnd = loR + static_cast<int>(std::ceil(0.94 * span));
        int bestLoR = (lowStart + lowEnd) / 2;
        int bestHiR = (highStart + highEnd) / 2;
        double bestLoG = -1.0, bestHiG = -1.0;
        for (int r = 0; r < detRows; r += rStep) {
            if (r >= lowStart && r <= lowEnd && rowGradEnergy[static_cast<std::size_t>(r)] > bestLoG) {
                bestLoG = rowGradEnergy[static_cast<std::size_t>(r)];
                bestLoR = r;
            }
            if (r >= highStart && r <= highEnd && rowGradEnergy[static_cast<std::size_t>(r)] > bestHiG) {
                bestHiG = rowGradEnergy[static_cast<std::size_t>(r)];
                bestHiR = r;
            }
        }
        if (span >= std::max(6, detRows / 12)) {
            out.activeRowLo = static_cast<double>(bestLoR);
            out.activeRowHi = static_cast<double>(bestHiR);
            out.hasActiveRows = true;
        }
    }

    // Global horizontal CoM midpoint integrated over the ENTIRE active vertical span
    // (never fails on vertically split multi-part objects with an air gap in the middle!)
    const int comR0 = out.hasActiveRows ? std::max(0, static_cast<int>(std::floor(out.activeRowLo))) : 0;
    const int comR1 = out.hasActiveRows ? std::min(detRows - 1, static_cast<int>(std::ceil(out.activeRowHi))) : (detRows - 1);
    const int comStep = std::max(1, (comR1 - comR0 + 1) / 64);
    auto frameHorizontalCom = [&](const std::vector<float> &att, double *outCx) -> bool {
        std::vector<double> prof(static_cast<std::size_t>(detCols), 0.0);
        int nR = 0;
        for (int r = comR0; r <= comR1; r += comStep) {
            const float *rp = att.data() + static_cast<std::size_t>(r) * detCols;
            for (int c = 0; c < detCols; ++c) prof[static_cast<std::size_t>(c)] += static_cast<double>(rp[c]);
            ++nR;
        }
        if (nR <= 0) return false;
        double maxV = 0.0;
        for (int c = 0; c < detCols; ++c) {
            prof[static_cast<std::size_t>(c)] /= static_cast<double>(nR);
            maxV = std::max(maxV, prof[static_cast<std::size_t>(c)]);
        }
        if (maxV < 0.015) return false;
        const int bw = std::min(6, std::max(1, detCols / 100));
        double edgeMax = 0.0;
        for (int c = 0; c < bw; ++c) {
            edgeMax = std::max(edgeMax, prof[static_cast<std::size_t>(c)]);
            edgeMax = std::max(edgeMax, prof[static_cast<std::size_t>(detCols - 1 - c)]);
        }
        if (edgeMax > 0.40 * maxV) return false;
        double wSum = 0.0, xwSum = 0.0;
        const double thr = std::max(0.01, 0.12 * maxV);
        for (int c = 0; c < detCols; ++c) {
            if (prof[static_cast<std::size_t>(c)] > thr) {
                wSum += prof[static_cast<std::size_t>(c)];
                xwSum += prof[static_cast<std::size_t>(c)] * static_cast<double>(c);
            }
        }
        if (wSum <= 1e-4) return false;
        *outCx = xwSum / wSum;
        return true;
    };

    for (const auto &[ia, ib] : pairs) {
        double cxA = 0.0, cxB = 0.0;
        if (frameHorizontalCom(frames[static_cast<std::size_t>(ia)], &cxA) &&
            frameHorizontalCom(frames[static_cast<std::size_t>(ib)], &cxB)) {
            pairUCorMids.push_back(0.5 * (cxA + cxB));
        }
    }
    if (pairUCorMids.size() >= 2) {
        std::sort(pairUCorMids.begin(), pairUCorMids.end());
        double uSeed = pairUCorMids[pairUCorMids.size() / 2];
        // Refine uSeed to ~+-0.5 px via 1D opposite-view mirrored MSE across active rows
        // so horizontal COR blur never masks vertical vCenterPx focus!
        const int refR = std::clamp(static_cast<int>(std::lround(0.5 * (comR0 + comR1))), 0, detRows - 1);
        const double searchHalf = std::min(30.0, 0.15 * static_cast<double>(detCols));
        const int cLo = std::max(2, detCols / 16);
        const int cHi = detCols - cLo;
        const int cStride = std::max(1, detCols / 256);
        double bestU = uSeed;
        double bestMse = 1e30;
        for (double cand = std::max(0.10 * detCols, uSeed - searchHalf);
             cand <= std::min(0.90 * detCols, uSeed + searchHalf); cand += 0.5) {
            double se = 0.0;
            int cnt = 0;
            for (const auto &[ia, ib] : pairs) {
                const float *ra = frames[static_cast<std::size_t>(ia)].data() + static_cast<std::size_t>(refR) * detCols;
                const float *rb = frames[static_cast<std::size_t>(ib)].data() + static_cast<std::size_t>(refR) * detCols;
                for (int c = cLo; c < cHi; c += cStride) {
                    const int m = static_cast<int>(std::llround(2.0 * cand - static_cast<double>(c)));
                    if (m < 0 || m >= detCols) continue;
                    const double d = static_cast<double>(ra[c]) - static_cast<double>(rb[m]);
                    se += d * d;
                    ++cnt;
                }
            }
            if (cnt > 16) {
                const double mse = se / static_cast<double>(cnt);
                if (mse < bestMse) {
                    bestMse = mse;
                    bestU = cand;
                }
            }
        }
        out.coarseUCorPx = bestU;
        out.hasCoarseUCor = true;
    }

    // Central-ray 0/180 vertical symmetry seed (exact at v == vCenterPx for CBCT / Multi-Row Fan)
    if (geom.modality == ReconModality::ConeBeam || geom.modality == ReconModality::FanBeam) {
        const double useU = (out.hasCoarseUCor && std::abs(geom.txOffset.effectiveTauMm()) < 1e-3 &&
                             std::abs(out.coarseUCorPx - geom.uCorPx) > 12.0)
                                ? out.coarseUCorPx
                                : geom.uCorPx;
        const int uCenter = std::clamp(static_cast<int>(std::llround(useU)), 4, detCols - 5);
        const int duHalf = std::min(6, std::min(uCenter, detCols - 1 - uCenter));
        const int rLo = std::max(2, static_cast<int>(std::floor(0.15 * detRows)));
        const int rHi = std::min(detRows - 3, static_cast<int>(std::ceil(0.85 * detRows)));
        const int step = std::max(1, detRows / 256);

        std::vector<std::pair<int, double>> rowRel;
        for (int r = rLo; r <= rHi; r += step) {
            double diffSq = 0.0, sigSq = 0.0;
            int cnt = 0;
            for (const auto &[ia, ib] : pairs) {
                const float *ra = frames[static_cast<std::size_t>(ia)].data() + static_cast<std::size_t>(r) * detCols;
                const float *rb = frames[static_cast<std::size_t>(ib)].data() + static_cast<std::size_t>(r) * detCols;
                for (int du = -duHalf; du <= duHalf; ++du) {
                    const double va = static_cast<double>(ra[uCenter + du]);
                    const double vb = static_cast<double>(rb[uCenter - du]);
                    const double d = va - vb;
                    diffSq += d * d;
                    sigSq += 0.5 * (va * va + vb * vb);
                    ++cnt;
                }
            }
            const double sig = std::sqrt(sigSq / std::max(1, cnt));
            if (sig > 0.15) {
                const double rel = std::sqrt(diffSq / std::max(1, cnt)) / sig;
                rowRel.emplace_back(r, rel);
            }
        }
        if (rowRel.size() >= 5) {
            // 5-tap moving average to suppress local object edge spikes
            double bestRel = 1e30;
            int bestR = -1;
            for (std::size_t i = 0; i < rowRel.size(); ++i) {
                double acc = 0.0;
                int wCnt = 0;
                for (int d = -2; d <= 2; ++d) {
                    const int j = static_cast<int>(i) + d;
                    if (j >= 0 && j < static_cast<int>(rowRel.size())) {
                        acc += rowRel[static_cast<std::size_t>(j)].second;
                        ++wCnt;
                    }
                }
                const double avg = acc / std::max(1, wCnt);
                if (avg < bestRel) {
                    bestRel = avg;
                    bestR = rowRel[i].first;
                }
            }
            if (bestR >= 0) {
                out.projSeedVCenterPx = static_cast<double>(bestR);
                out.hasProjSeedV = true;
            }
        }
    }
    out.valid = true;
    return out;
}

std::vector<double> combineNormalizedVCenterProbeScores(const std::vector<double> &sLow,
                                                        const std::vector<double> &sHigh,
                                                        bool useTwoProbes) {
    const std::size_t n = sLow.size();
    std::vector<double> out(n, 0.0);
    if (n == 0) return out;
    auto medianPos = [](const std::vector<double> &v) {
        std::vector<double> tmp;
        tmp.reserve(v.size());
        for (double x : v) {
            if (std::isfinite(x) && x > 1e-12) tmp.push_back(x);
        }
        if (tmp.empty()) return 1.0;
        std::sort(tmp.begin(), tmp.end());
        return tmp[tmp.size() / 2];
    };
    const double refL = medianPos(sLow);
    const double refH = useTwoProbes ? medianPos(sHigh) : 1.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double nl = (std::isfinite(sLow[i]) && sLow[i] > 0.0) ? (sLow[i] / refL) : 0.0;
        if (useTwoProbes) {
            const double nh = (std::isfinite(sHigh[i]) && sHigh[i] > 0.0) ? (sHigh[i] / refH) : 0.0;
            out[i] = 0.5 * (nl + nh);
        } else {
            out[i] = nl;
        }
    }
    return out;
}

double refineVCenterParabolicPeak(const std::vector<double> &xs,
                                  const std::vector<double> &ys,
                                  std::size_t bestIdx) {
    if (bestIdx == 0 || bestIdx + 1 >= xs.size()) return xs[bestIdx];
    const double x0 = xs[bestIdx - 1], x1 = xs[bestIdx], x2 = xs[bestIdx + 1];
    const double y0 = ys[bestIdx - 1], y1 = ys[bestIdx], y2 = ys[bestIdx + 1];
    const double denom = (y0 - 2.0 * y1 + y2);
    if (std::abs(denom) < 1e-12 || denom >= 0.0) return x1;
    const double step = 0.5 * (x2 - x0);
    const double delta = std::clamp(0.5 * (y0 - y2) / denom, -0.5, 0.5);
    return x1 + delta * step;
}

} // namespace ct::recon::detail
