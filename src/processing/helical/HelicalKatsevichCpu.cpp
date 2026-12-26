#include "processing/helical/HelicalKatsevichCpu.h"

#include <opencv2/core.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

namespace ct::helical {
namespace {

constexpr double kPi = 3.14159265358979323846;

template <typename Fn>
void parallelForRows(int count, int numThreads, Fn &&fn) {
    const int threads = std::clamp(numThreads, 1, std::max(1, count));
    if (threads <= 1) {
        fn(0, count);
        return;
    }
    std::vector<std::thread> pool;
    pool.reserve(static_cast<std::size_t>(threads));
    const int chunk = (count + threads - 1) / threads;
    for (int t = 0; t < threads; ++t) {
        const int r0 = t * chunk;
        const int r1 = std::min(count, r0 + chunk);
        if (r0 >= r1) break;
        pool.emplace_back([&, r0, r1]() { fn(r0, r1); });
    }
    for (auto &th : pool) th.join();
}

} // namespace

KatsevichTables buildKatsevichTables(const HelicalGeometryParams &params,
                                     const HelicalRoiBox &roi) {
    KatsevichTables t;
    t.detRows = params.detRows;
    t.detCols = params.detCols;
    t.rebinRows = std::max(32, params.rebinRows);
    t.deltaS = (2.0 * kPi) / static_cast<double>(std::max(1, params.projsPerTurn));

    // When CCW, projection is horizontally flipped during preprocess, so uCor mirrors across detCols-1
    const bool ccw = (params.rotationDir == RotationDirection::CounterClockwise);
    t.uCorPx = ccw ? (static_cast<double>(t.detCols - 1) - params.uCorPx) : params.uCorPx;

    const double psize = params.pixelSizeMm;
    const double sod = params.sodMm;
    const double sdd = params.sddMm;
    const double pitch = params.pitchMmPerTurn;

    // Exact sub-pixel geometric detector coordinates centered on uCorPx (zero bilinear pre-shift blur!)
    std::vector<double> colCoords(static_cast<std::size_t>(t.detCols));
    for (int c = 0; c < t.detCols; ++c) {
        colCoords[static_cast<std::size_t>(c)] = psize * (static_cast<double>(c) - t.uCorPx);
    }
    std::vector<double> rowCoords(static_cast<std::size_t>(t.detRows));
    const double halfRows = 0.5 * static_cast<double>(t.detRows - 1);
    for (int r = 0; r < t.detRows; ++r) {
        rowCoords[static_cast<std::size_t>(r)] = psize * (static_cast<double>(r) - halfRows);
    }

    // Maximum radial extent of ROI from rotation axis determines exact half-fan angle
    const double maxAbsX = std::max(std::abs(roi.xMinMm), std::abs(roi.xMaxMm));
    const double maxAbsY = std::max(std::abs(roi.yMinMm), std::abs(roi.yMaxMm));
    const double fovRadius = std::max(1.0, std::hypot(maxAbsX, maxAbsY));
    const double halfFan = std::asin(std::clamp(fovRadius / std::max(1.0, sod), 0.01, 0.92));

    const double dRebinH = (kPi + 2.0 * halfFan) / static_cast<double>(t.rebinRows - 1);
    const double rebinScale = (sdd * pitch) / (2.0 * kPi * sod);

    std::vector<double> psi(static_cast<std::size_t>(t.rebinRows));
    for (int i = 0; i < t.rebinRows; ++i) {
        psi[static_cast<std::size_t>(i)] = -0.5 * kPi - halfFan + dRebinH * static_cast<double>(i);
    }

    // Forward height rebinning curves (rebinRows x detCols)
    std::vector<double> fwdRowMm(static_cast<std::size_t>(t.rebinRows) * t.detCols);
    t.fwdIdx.resize(fwdRowMm.size());
    t.fwdFrac.resize(fwdRowMm.size());
    for (int ir = 0; ir < t.rebinRows; ++ir) {
        const double pVal = psi[static_cast<std::size_t>(ir)];
        const double pOverTan = (std::abs(pVal) < 1e-7) ? 1.0 : (pVal / std::tan(pVal));
        const std::size_t rowOff = static_cast<std::size_t>(ir) * t.detCols;
        for (int c = 0; c < t.detCols; ++c) {
            const double u = colCoords[static_cast<std::size_t>(c)];
            const double wMm = rebinScale * (pVal + pOverTan * (u / sdd));
            fwdRowMm[rowOff + c] = wMm;
            // Constant-direction diff[r, c] is centered at row (r + 0.5) with valid rows [0..detRows-2];
            // subtract 0.5 to align vertically and clamp to detRows-3 so we never blend with zero-padded last row.
            const double maxDiffIdx = std::max(0.0, static_cast<double>(t.detRows) - 3.0001);
            const double scaled = std::clamp(wMm / psize + halfRows - 0.5, 0.0, maxDiffIdx);
            const int idx = static_cast<int>(std::floor(scaled));
            t.fwdIdx[rowOff + c] = idx;
            t.fwdFrac[rowOff + c] = static_cast<float>(scaled - static_cast<double>(idx));
        }
    }

    // Reverse height rebinning lookup with revFrac0 strictly clamped to [0, 1]
    t.revIdx0.resize(static_cast<std::size_t>(t.detRows) * t.detCols);
    t.revFrac0.resize(static_cast<std::size_t>(t.detRows) * t.detCols);
    std::vector<double> colCurve(static_cast<std::size_t>(t.rebinRows));
    for (int c = 0; c < t.detCols; ++c) {
        for (int ir = 0; ir < t.rebinRows; ++ir) {
            colCurve[static_cast<std::size_t>(ir)] = fwdRowMm[static_cast<std::size_t>(ir) * t.detCols + c];
        }
        for (int r = 0; r < t.detRows; ++r) {
            const double rc = rowCoords[static_cast<std::size_t>(r)];
            auto it = std::upper_bound(colCurve.begin(), colCurve.end(), rc);
            int idx = static_cast<int>(it - colCurve.begin()) - 1;
            idx = std::clamp(idx, 0, t.rebinRows - 2);
            const double denom = colCurve[static_cast<std::size_t>(idx + 1)] - colCurve[static_cast<std::size_t>(idx)];
            const double frac = (std::abs(denom) > 1e-12)
                                    ? std::clamp((rc - colCurve[static_cast<std::size_t>(idx)]) / denom, 0.0, 1.0)
                                    : 0.0;
            const std::size_t off = static_cast<std::size_t>(r) * t.detCols + c;
            t.revIdx0[off] = idx;
            t.revFrac0[off] = static_cast<float>(frac);
        }
    }

    // Tam-Danielsson window mask (Noo et al., Eq. 78)
    t.tdMask.assign(static_cast<std::size_t>(t.detRows) * t.detCols, 0.0f);
    const double dw = static_cast<double>(t.detRows) * psize;
    const double a = std::max(1e-4, params.tdSmooth);
    const double halfTaper = a * dw;
    const double tdScale = pitch / (2.0 * kPi * sod * sdd);
    for (int c = 0; c < t.detCols; ++c) {
        const double u = colCoords[static_cast<std::size_t>(c)];
        const double u2d2 = u * u + sdd * sdd;
        const double ang = std::atan(u / sdd);
        const double wBot = -tdScale * u2d2 * (0.5 * kPi + ang);
        const double wTop = tdScale * u2d2 * (0.5 * kPi - ang);
        const double hiTop = wTop + halfTaper, loTop = wTop - halfTaper;
        const double hiBot = wBot + halfTaper, loBot = wBot - halfTaper;
        for (int r = 0; r < t.detRows; ++r) {
            const double w = rowCoords[static_cast<std::size_t>(r)];
            float m = 0.0f;
            if (w >= hiBot && w <= loTop) {
                m = 1.0f;
            } else if (w > loTop && w < hiTop) {
                m = static_cast<float>((hiTop - w) / (2.0 * halfTaper));
            } else if (w > loBot && w < hiBot) {
                m = static_cast<float>((w - loBot) / (2.0 * halfTaper));
            }
            t.tdMask[static_cast<std::size_t>(r) * t.detCols + c] = m;
        }
    }

    // Constant-direction derivative helper arrays ((detRows-1) x (detCols-1))
    const int dRows = t.detRows - 1;
    const int dCols = t.detCols - 1;
    const std::size_t dSize = static_cast<std::size_t>(dRows) * dCols;
    t.coeffCol.resize(dSize);
    t.coeffRow.resize(dSize);
    t.lenCorr.resize(dSize);
    const double d2 = sdd * sdd;
    for (int r = 0; r < dRows; ++r) {
        // Midpoint coordinates between r and r+1 for exact centered finite difference
        const double rw = 0.5 * (rowCoords[static_cast<std::size_t>(r)] + rowCoords[static_cast<std::size_t>(r + 1)]);
        const double rw2 = rw * rw;
        const std::size_t off = static_cast<std::size_t>(r) * dCols;
        for (int c = 0; c < dCols; ++c) {
            const double cu = 0.5 * (colCoords[static_cast<std::size_t>(c)] + colCoords[static_cast<std::size_t>(c + 1)]);
            const double cu2 = cu * cu;
            t.coeffCol[off + c] = static_cast<float>((cu2 + d2) / sdd);
            t.coeffRow[off + c] = static_cast<float>((rw * cu) / sdd);
            t.lenCorr[off + c] = static_cast<float>(sdd / std::sqrt(cu2 + d2 + rw2));
        }
    }

    // Exact discrete Hilbert kernel (length = 2*detCols - 1)
    const int kRad = t.detCols - 1;
    const int kLen = 1 + 2 * kRad;
    t.hilbertKernel.resize(static_cast<std::size_t>(kLen));
    for (int i = 0; i < kLen; ++i) {
        const double x = static_cast<double>(i - kRad) - 0.5;
        t.hilbertKernel[static_cast<std::size_t>(i)] =
            static_cast<float>((1.0 - std::cos(kPi * x)) / (kPi * x));
    }

    // Power-of-two FFT length >= kLen + detCols - 1 for exact linear convolution
    int nFft = 1;
    while (nFft < kLen + t.detCols - 1) nFft <<= 1;
    t.nFft = nFft;
    return t;
}

void computeViewPose(const HelicalGeometryParams &params,
                     int frameIdx,
                     double *outAngleRad,
                     double *outSourceZMm) noexcept {
    const double kRef = 0.5 * static_cast<double>(params.totalFrames);
    const double deltaS = (2.0 * kPi) / static_cast<double>(std::max(1, params.projsPerTurn));
    const double kMid = static_cast<double>(frameIdx) + 0.5 - kRef;
    const double dirSign = (params.helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
    if (outAngleRad) *outAngleRad = kMid * deltaS;
    if (outSourceZMm) *outSourceZMm = dirSign * kMid * params.dzPerFrameMm();
}

void computeRequiredViewRange(const HelicalGeometryParams &params,
                              const HelicalRoiBox &roi,
                              double slabZMinMm,
                              double slabZMaxMm,
                              int *outKLo,
                              int *outKHi) noexcept {
    const double maxAbsX = std::max(std::abs(roi.xMinMm), std::abs(roi.xMaxMm));
    const double maxAbsY = std::max(std::abs(roi.yMinMm), std::abs(roi.yMaxMm));
    const double fovRadius = std::max(1.0, std::hypot(maxAbsX, maxAbsY));
    const double halfFan = std::asin(std::clamp(fovRadius / std::max(1.0, params.sodMm), 0.01, 0.92));
    const int piMargin =
        static_cast<int>(std::ceil((0.5 * kPi + halfFan) / (2.0 * kPi) * static_cast<double>(params.projsPerTurn))) + 20;

    const double kRef = 0.5 * static_cast<double>(params.totalFrames);
    const double dz = std::max(1e-9, params.dzPerFrameMm());
    const double dirSign = (params.helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
    const double kA = dirSign * slabZMinMm / dz + kRef;
    const double kB = dirSign * slabZMaxMm / dz + kRef;
    const int lo = static_cast<int>(std::floor(std::min(kA, kB))) - piMargin;
    const int hi = static_cast<int>(std::ceil(std::max(kA, kB))) + piMargin;
    *outKLo = std::clamp(lo, 0, std::max(0, params.totalFrames - 2));
    *outKHi = std::clamp(hi, *outKLo, std::max(0, params.totalFrames - 2));
}

void preprocessProjectionCpu(const float *raw,
                             const float *airField,
                             const HelicalGeometryParams &params,
                             std::vector<float> *outAtt) {
    const int rows = params.detRows;
    const int cols = params.detCols;
    outAtt->resize(static_cast<std::size_t>(rows) * cols);

    float drift = 1.0f;
    if (params.perViewAirDriftNorm) {
        const int bw = std::clamp(params.airBorderWidthPx, 4, cols / 8);
        double sum = 0.0;
        std::size_t cnt = 0;
        for (int r = 0; r < rows; ++r) {
            const std::size_t off = static_cast<std::size_t>(r) * cols;
            for (int c = 0; c < bw; ++c) {
                sum += static_cast<double>(raw[off + c]) / std::max(1.0, static_cast<double>(airField[off + c]));
                sum += static_cast<double>(raw[off + (cols - 1 - c)]) /
                       std::max(1.0, static_cast<double>(airField[off + (cols - 1 - c)]));
                cnt += 2;
            }
        }
        if (cnt > 0 && sum > 0.0) drift = static_cast<float>(sum / static_cast<double>(cnt));
    }

    const bool ccw = (params.rotationDir == RotationDirection::CounterClockwise);
    for (int r = 0; r < rows; ++r) {
        const int srcR = params.verticalFlip ? (rows - 1 - r) : r;
        const std::size_t dstOff = static_cast<std::size_t>(r) * cols;
        const std::size_t srcOff = static_cast<std::size_t>(srcR) * cols;
        for (int c = 0; c < cols; ++c) {
            const int srcC = ccw ? (cols - 1 - c) : c;
            const float denom = std::max(1.0f, airField[srcOff + srcC]) * drift;
            const float ratio = std::clamp(raw[srcOff + srcC] / denom, 1e-4f, 2.0f);
            float att = -std::log(ratio);
            if (params.bhcEnabled && att > 0.0f) {
                const double p = static_cast<double>(att);
                const double out = params.bhcPolyCoeffs[0] * p +
                                   params.bhcPolyCoeffs[1] * p * p +
                                   params.bhcPolyCoeffs[2] * p * p * p;
                att = (std::isfinite(out) && out > 0.0) ? static_cast<float>(out) : 0.0f;
            }
            (*outAtt)[dstOff + c] = att;
        }
    }
}

void filterPairKatsevichCpu(const float *p0,
                            const float *p1,
                            const HelicalGeometryParams &params,
                            const KatsevichTables &tables,
                            int numThreads,
                            std::vector<float> *outFiltered) {
    const int rows = tables.detRows;
    const int cols = tables.detCols;
    const int rebRows = tables.rebinRows;
    const int dRows = rows - 1;
    const int dCols = cols - 1;

    // 1. Constant-direction derivative + length correction
    std::vector<float> diff(static_cast<std::size_t>(rows) * cols, 0.0f);
    const float inv4ds = static_cast<float>(0.25 / tables.deltaS);
    const float inv4ps = static_cast<float>(0.25 / params.pixelSizeMm);
    parallelForRows(dRows, numThreads, [&](int r0, int r1) {
        for (int r = r0; r < r1; ++r) {
            const float *a0 = p0 + static_cast<std::size_t>(r) * cols;
            const float *a1 = p0 + static_cast<std::size_t>(r + 1) * cols;
            const float *b0 = p1 + static_cast<std::size_t>(r) * cols;
            const float *b1 = p1 + static_cast<std::size_t>(r + 1) * cols;
            float *dst = diff.data() + static_cast<std::size_t>(r) * cols;
            const std::size_t dOff = static_cast<std::size_t>(r) * dCols;
            for (int c = 0; c < dCols; ++c) {
                const float dProj = ((b0[c] - a0[c]) + (b1[c] - a1[c]) + (b0[c + 1] - a0[c + 1]) + (b1[c + 1] - a1[c + 1])) * inv4ds;
                const float dRow = ((a1[c] - a0[c]) + (a1[c + 1] - a0[c + 1]) + (b1[c] - b0[c]) + (b1[c + 1] - b0[c + 1])) * inv4ps;
                const float dCol = ((a0[c + 1] - a0[c]) + (a1[c + 1] - a1[c]) + (b0[c + 1] - b0[c]) + (b1[c + 1] - b1[c])) * inv4ps;
                dst[c] = (dProj + dCol * tables.coeffCol[dOff + c] + dRow * tables.coeffRow[dOff + c]) *
                         tables.lenCorr[dOff + c];
            }
        }
    });

    // 2. Forward height rebinning into padded FFT matrix (rebRows x nFft)
    const int nFft = tables.nFft;
    cv::Mat fftMat(rebRows, nFft, CV_32FC1, cv::Scalar(0.0f));
    parallelForRows(rebRows, numThreads, [&](int r0, int r1) {
        for (int ir = r0; ir < r1; ++ir) {
            float *dst = fftMat.ptr<float>(ir);
            const std::size_t off = static_cast<std::size_t>(ir) * cols;
            for (int c = 0; c < cols; ++c) {
                const int idx = tables.fwdIdx[off + c];
                const float f = tables.fwdFrac[off + c];
                const float v0 = diff[static_cast<std::size_t>(idx) * cols + c];
                const float v1 = diff[static_cast<std::size_t>(idx + 1) * cols + c];
                dst[c] = v0 * (1.0f - f) + v1 * f;
            }
        }
    });

    // 3. Exact linear Hilbert convolution via OpenCV 1D DFT per row
    cv::Mat kernPad(1, nFft, CV_32FC1, cv::Scalar(0.0f));
    std::memcpy(kernPad.ptr<float>(0), tables.hilbertKernel.data(), tables.hilbertKernel.size() * sizeof(float));
    cv::Mat kernSpec;
    cv::dft(kernPad, kernSpec, cv::DFT_ROWS);

    cv::Mat dataSpec;
    cv::dft(fftMat, dataSpec, cv::DFT_ROWS);
    parallelForRows(rebRows, numThreads, [&](int r0, int r1) {
        for (int ir = r0; ir < r1; ++ir) {
            cv::Mat rowSpec = dataSpec.row(ir);
            cv::mulSpectrums(rowSpec, kernSpec, rowSpec, cv::DFT_ROWS, false);
        }
    });
    cv::Mat convMat;
    cv::dft(dataSpec, convMat, cv::DFT_INVERSE | cv::DFT_SCALE | cv::DFT_ROWS);

    // 4. Reverse height rebinning + Tam-Danielsson window weighting
    outFiltered->resize(static_cast<std::size_t>(rows) * cols);
    const int hOff = cols - 1;
    parallelForRows(rows, numThreads, [&](int r0, int r1) {
        for (int r = r0; r < r1; ++r) {
            const std::size_t off = static_cast<std::size_t>(r) * cols;
            float *dst = outFiltered->data() + off;
            for (int c = 0; c < cols; ++c) {
                const float td = tables.tdMask[off + c];
                if (td == 0.0f) {
                    dst[c] = 0.0f;
                    continue;
                }
                const int idx = tables.revIdx0[off + c];
                const float f = tables.revFrac0[off + c];
                const float v0 = convMat.ptr<float>(idx)[hOff + c];
                const float v1 = convMat.ptr<float>(idx + 1)[hOff + c];
                dst[c] = (v0 * (1.0f - f) + v1 * f) * td;
            }
        }
    });
}

void backprojectViewCpu(const float *filteredProj,
                        const HelicalGeometryParams &params,
                        double angleRad,
                        double sourceZMm,
                        double xMinMm,
                        double yMinMm,
                        double zMinMm,
                        double voxMm,
                        int nx,
                        int ny,
                        int nz,
                        double uCorPx,
                        int numThreads,
                        float *recVolume) {
    const float cosT = static_cast<float>(std::cos(angleRad));
    const float sinT = static_cast<float>(std::sin(angleRad));
    const float sod = static_cast<float>(params.sodMm);
    const float sdd = static_cast<float>(params.sddMm);
    const float invPsize = static_cast<float>(1.0 / params.pixelSizeMm);
    const float invProjs = static_cast<float>(1.0 / static_cast<double>(std::max(1, params.projsPerTurn)));
    const float halfRows = 0.5f * static_cast<float>(params.detRows - 1);
    const float uCor = static_cast<float>(uCorPx);
    const float maxCol = static_cast<float>(params.detCols - 1) - 1e-4f;
    const float maxRow = static_cast<float>(params.detRows - 1) - 1e-4f;
    const int detCols = params.detCols;

    parallelForRows(ny, numThreads, [&](int y0, int y1) {
        for (int iy = y0; iy < y1; ++iy) {
            const float Y = static_cast<float>(yMinMm + (static_cast<double>(iy) + 0.5) * voxMm);
            for (int ix = 0; ix < nx; ++ix) {
                const float X = static_cast<float>(xMinMm + (static_cast<double>(ix) + 0.5) * voxMm);
                const float denom = sod - X * cosT - Y * sinT;
                if (denom <= 1e-3f) continue;
                const float invDenom = 1.0f / denom;
                const float uMm = sdd * (-X * sinT + Y * cosT) * invDenom;
                const float colF = uMm * invPsize + uCor;
                if (colF < 0.0f || colF >= maxCol) continue;
                const int c0 = static_cast<int>(colF);
                const float cf = colF - static_cast<float>(c0);
                const float scale = invDenom * invProjs;
                const float sddInvDenomInvPs = sdd * invDenom * invPsize;

                for (int iz = 0; iz < nz; ++iz) {
                    const float Z = static_cast<float>(zMinMm + (static_cast<double>(iz) + 0.5) * voxMm);
                    const float rowF = (Z - static_cast<float>(sourceZMm)) * sddInvDenomInvPs + halfRows;
                    if (rowF < 0.0f || rowF >= maxRow) continue;
                    const int r0 = static_cast<int>(rowF);
                    const float rf = rowF - static_cast<float>(r0);
                    const float *p0 = filteredProj + static_cast<std::size_t>(r0) * detCols;
                    const float *p1 = filteredProj + static_cast<std::size_t>(r0 + 1) * detCols;
                    const float v0 = p0[c0] * (1.0f - cf) + p0[c0 + 1] * cf;
                    const float v1 = p1[c0] * (1.0f - cf) + p1[c0 + 1] * cf;
                    const float val = v0 * (1.0f - rf) + v1 * rf;
                    const std::size_t vIdx =
                        (static_cast<std::size_t>(iz) * ny + static_cast<std::size_t>(iy)) * nx + ix;
                    recVolume[vIdx] += val * scale;
                }
            }
        }
    });
}

} // namespace ct::helical
