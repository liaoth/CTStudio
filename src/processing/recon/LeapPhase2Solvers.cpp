#include "processing/recon/LeapPhase2Solvers.h"
#include "processing/recon/LeapCpuConeBeam.h"
#include "processing/recon/LeapReconInternal.h"

#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconPhase2Helpers.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstring>
#include <vector>

// Include LEAP headers AFTER Qt/STL headers.
#include "tomographic_models.h"

namespace ct::recon::detail {
namespace {

constexpr double kPi = 3.14159265358979323846;

void fft1dRadix2(std::vector<std::complex<double>> &buf, bool inverse) {
    const std::size_t n = buf.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(buf[i], buf[j]);
    }
    const double sign = inverse ? 1.0 : -1.0;
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double ang = sign * 2.0 * kPi / static_cast<double>(len);
        const std::complex<double> wlen(std::cos(ang), std::sin(ang));
        for (std::size_t i = 0; i < n; i += len) {
            std::complex<double> w(1.0, 0.0);
            const std::size_t half = len >> 1;
            for (std::size_t j = 0; j < half; ++j) {
                const auto u = buf[i + j];
                const auto v = buf[i + j + half] * w;
                buf[i + j] = u + v;
                buf[i + j + half] = u - v;
                w *= wlen;
            }
        }
    }
    if (inverse && n > 0) {
        const double inv = 1.0 / static_cast<double>(n);
        for (auto &c : buf) c *= inv;
    }
}

// 1D horizontal ramp filter (with optional apodization window) for arbitrary Modular-Beam FBP-CL.
void applyModularRampFilterColumns(float *proj,
                                   int numAngles,
                                   int numRows,
                                   int numCols,
                                   double pixelWidthMm,
                                   FdkFilterKernel kernel) {
    if (!proj || numAngles <= 0 || numRows <= 0 || numCols < 4) return;
    std::size_t nFft = 1;
    while (nFft < static_cast<std::size_t>(numCols * 2)) nFft <<= 1;

    std::vector<double> H(nFft, 0.0);
    const std::size_t half = nFft / 2;
    const double dx = std::max(1e-6, pixelWidthMm);
    for (std::size_t k = 0; k <= half; ++k) {
        const double fn = static_cast<double>(k) / static_cast<double>(half); // [0, 1]
        double w = 1.0;
        if (kernel == FdkFilterKernel::SheppLogan && fn > 1e-9) {
            const double x = 0.5 * kPi * fn;
            w = std::sin(x) / x;
        } else if (kernel == FdkFilterKernel::Cosine) {
            w = std::cos(0.5 * kPi * fn);
        } else if (kernel == FdkFilterKernel::Hamming) {
            w = 0.54 + 0.46 * std::cos(kPi * fn);
        } else if (kernel == FdkFilterKernel::Hann) {
            w = 0.50 + 0.50 * std::cos(kPi * fn);
        }
        const double ramp = (fn / (2.0 * dx)) * w;
        H[k] = ramp;
        if (k > 0 && k < half) H[nFft - k] = ramp;
    }

    const std::size_t totalRows = static_cast<std::size_t>(numAngles) * static_cast<std::size_t>(numRows);
    std::vector<std::complex<double>> buf(nFft);
    for (std::size_t r = 0; r < totalRows; ++r) {
        float *row = proj + r * static_cast<std::size_t>(numCols);
        for (int c = 0; c < numCols; ++c) {
            buf[static_cast<std::size_t>(c)] = std::complex<double>(static_cast<double>(row[c]), 0.0);
        }
        for (std::size_t c = static_cast<std::size_t>(numCols); c < nFft; ++c) {
            buf[c] = std::complex<double>(0.0, 0.0);
        }
        fft1dRadix2(buf, false);
        for (std::size_t k = 0; k < nFft; ++k) buf[k] *= H[k];
        fft1dRadix2(buf, true);
        for (int c = 0; c < numCols; ++c) {
            row[c] = static_cast<float>(buf[static_cast<std::size_t>(c)].real());
        }
    }
}

// Fast separable 2D Gaussian low-pass filter per Z slice (for FS-MAR low/high frequency split).
void gaussianBlur2DSlices(const float *src, float *dst, int nz, int ny, int nx, float sigma) {
    const int rad = std::clamp(static_cast<int>(std::ceil(2.5f * sigma)), 1, 8);
    std::vector<float> ker(static_cast<std::size_t>(2 * rad + 1));
    float kSum = 0.0f;
    const float inv2s2 = 1.0f / std::max(1e-4f, 2.0f * sigma * sigma);
    for (int i = -rad; i <= rad; ++i) {
        const float w = std::exp(-static_cast<float>(i * i) * inv2s2);
        ker[static_cast<std::size_t>(i + rad)] = w;
        kSum += w;
    }
    for (float &w : ker) w /= kSum;

    const std::size_t sliceN = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
    std::vector<float> tmp(sliceN);
    for (int z = 0; z < nz; ++z) {
        const float *s = src + static_cast<std::size_t>(z) * sliceN;
        float *d = dst + static_cast<std::size_t>(z) * sliceN;
        for (int y = 0; y < ny; ++y) {
            const float *sr = s + static_cast<std::size_t>(y) * nx;
            float *tr = tmp.data() + static_cast<std::size_t>(y) * nx;
            for (int x = 0; x < nx; ++x) {
                float acc = 0.0f;
                for (int k = -rad; k <= rad; ++k) {
                    const int xx = std::clamp(x + k, 0, nx - 1);
                    acc += sr[xx] * ker[static_cast<std::size_t>(k + rad)];
                }
                tr[x] = acc;
            }
        }
        for (int y = 0; y < ny; ++y) {
            float *dr = d + static_cast<std::size_t>(y) * nx;
            for (int x = 0; x < nx; ++x) {
                float acc = 0.0f;
                for (int k = -rad; k <= rad; ++k) {
                    const int yy = std::clamp(y + k, 0, ny - 1);
                    acc += tmp[static_cast<std::size_t>(yy) * nx + x] * ker[static_cast<std::size_t>(k + rad)];
                }
                dr[x] = acc;
            }
        }
    }
}

void dilateBinaryMaskXY(const std::vector<std::uint8_t> &src,
                        std::vector<std::uint8_t> *dst,
                        int nz,
                        int ny,
                        int nx,
                        int radius) {
    *dst = src;
    if (radius <= 0) return;
    const std::size_t sliceN = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
    for (int z = 0; z < nz; ++z) {
        const std::size_t base = static_cast<std::size_t>(z) * sliceN;
        for (int y = 0; y < ny; ++y) {
            for (int x = 0; x < nx; ++x) {
                if (!src[base + static_cast<std::size_t>(y) * nx + x]) continue;
                const int y0 = std::max(0, y - radius);
                const int y1 = std::min(ny - 1, y + radius);
                const int x0 = std::max(0, x - radius);
                const int x1 = std::min(nx - 1, x + radius);
                for (int yy = y0; yy <= y1; ++yy) {
                    for (int xx = x0; xx <= x1; ++xx) {
                        if ((xx - x) * (xx - x) + (yy - y) * (yy - y) <= radius * radius) {
                            (*dst)[base + static_cast<std::size_t>(yy) * nx + xx] = 1;
                        }
                    }
                }
            }
        }
    }
}

// Scale-aware 3D Huber-TV denoising step on CPU (preserves signal amplitude across any mu scale).
void applySimpleTvDenoiseCpu(std::vector<float> &vol, int nz, int ny, int nx, float beta, int iters) {
    if (beta <= 1e-6f || iters <= 0 || vol.empty()) return;
    float maxV = 0.0f;
    for (float v : vol) {
        if (std::isfinite(v) && v > maxV) maxV = v;
    }
    if (maxV <= 1e-6f) return;
    const std::size_t sliceN = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
    const float eps = std::max(1e-5f, 0.05f * maxV);
    const float step = std::min(0.12f, beta * 0.25f) * eps;
    std::vector<float> tmp(vol.size());
    for (int it = 0; it < iters; ++it) {
        tmp = vol;
        for (int z = 0; z < nz; ++z) {
            for (int y = 0; y < ny; ++y) {
                for (int x = 0; x < nx; ++x) {
                    const std::size_t idx = static_cast<std::size_t>(z) * sliceN + static_cast<std::size_t>(y) * nx + x;
                    const float c = tmp[idx];
                    float div = 0.0f;
                    auto addNb = [&](int zz, int yy, int xx) {
                        const float d = tmp[static_cast<std::size_t>(zz) * sliceN + static_cast<std::size_t>(yy) * nx + xx] - c;
                        div += d / std::sqrt(d * d + eps * eps);
                    };
                    if (x > 0) addNb(z, y, x - 1);
                    if (x + 1 < nx) addNb(z, y, x + 1);
                    if (y > 0) addNb(z, y - 1, x);
                    if (y + 1 < ny) addNb(z, y + 1, x);
                    if (z > 0) addNb(z - 1, y, x);
                    if (z + 1 < nz) addNb(z + 1, y, x);
                    vol[idx] = std::max(0.0f, c + step * div);
                }
            }
        }
    }
}

bool executeBaseReconstruction(tomographicModels &tm,
                               const ReconGeometry &geom,
                               int subNumRows,
                               double subCenterRow,
                               int rowStartInFullDet,
                               int nx,
                               int ny,
                               int nz,
                               double voxW,
                               double voxH,
                               double offsetX,
                               double offsetY,
                               double offsetZ,
                               const float *projSrc,
                               float *volOut,
                               bool useGpu,
                               int gpuId,
                               const std::atomic<bool> *cancelFlag,
                               QString *error) {
    const int numAngles = tm.get_numAngles();
    const int numRows = tm.get_numRows();
    const int numCols = tm.get_numCols();
    const std::size_t projN = static_cast<std::size_t>(numAngles) * numRows * numCols;
    const std::size_t volN = static_cast<std::size_t>(nz) * ny * nx;

    if (geom.modality == ReconModality::ConeBeam || geom.modality == ReconModality::FanBeam) {
        std::vector<float> projWork(projSrc, projSrc + projN);
        tomographicModels fbpTm;
        if (!configureLeapUnifiedGeometry(fbpTm, geom, subNumRows, subCenterRow, rowStartInFullDet,
                                          nx, ny, nz, voxW, voxH, offsetX, offsetY, offsetZ,
                                          useGpu, gpuId, error)) {
            return false;
        }
        std::fill(volOut, volOut + volN, 0.0f);
        return executeLeapFbpConfigured(fbpTm, geom, projWork.data(), volOut, useGpu, error);
    }

    // Laminography (CL / Modular-Beam): either FBP-CL or Iterative Ordered-Subsets OS-SART + TV
    if (geom.clAlgorithm == ClReconAlgorithm::Fbp) {
        std::vector<float> filtProj(projSrc, projSrc + projN);
        applyModularRampFilterColumns(filtProj.data(), numAngles, numRows, numCols,
                                      geom.pixelWidthMm, geom.filterKernel);
        std::fill(volOut, volOut + volN, 0.0f);
        if (!leapBackproject(tm, filtProj.data(), volOut, useGpu, error)) return false;

        // Normalize by angular sampling, magnification, and CL tilt Jacobian (1 / sin(theta))
        const double sinT = std::max(0.25, std::sin(std::clamp(geom.clTiltAngleDeg, 10.0, 89.0) * kPi / 180.0));
        const double scale = (kPi / static_cast<double>(std::max(1, numAngles))) /
                             (std::max(1e-3, voxW) * sinT);
        for (std::size_t i = 0; i < volN; ++i) {
            volOut[i] = static_cast<float>(static_cast<double>(volOut[i]) * scale);
        }
        return true;
    }

    // Iterative Ordered-Subsets OS-SART + TV (interleaved angular subsets accelerate convergence 4-6x)
    const std::vector<ModularViewPose> allPoses = generateLaminographyPoses(geom);
    const int nSubsets = std::clamp(geom.clSubsets, 1, std::max(1, std::min(8, numAngles / 4)));
    const std::size_t viewStride = static_cast<std::size_t>(numRows) * numCols;

    struct SubsetCtx {
        tomographicModels tm;
        std::vector<float> projData;
        std::vector<float> rayLen;
        std::vector<float> voxSens;
        std::size_t projN = 0;
    };
    std::vector<SubsetCtx> subsets(static_cast<std::size_t>(nSubsets));
    std::vector<float> onesVol(volN, 1.0f);

    for (int s = 0; s < nSubsets; ++s) {
        std::vector<int> idxs;
        for (int v = s; v < numAngles; v += nSubsets) idxs.push_back(v);
        ReconGeometry subGeom = geom;
        subGeom.clTrajectoryMode = ClTrajectoryMode::CustomModularPoses;
        subGeom.modularPoses.clear();
        subGeom.modularPoses.reserve(idxs.size());
        auto &ctx = subsets[static_cast<std::size_t>(s)];
        ctx.projN = idxs.size() * viewStride;
        ctx.projData.resize(ctx.projN);
        for (std::size_t k = 0; k < idxs.size(); ++k) {
            const int v = idxs[k];
            subGeom.modularPoses.push_back(allPoses[static_cast<std::size_t>(v)]);
            std::memcpy(ctx.projData.data() + k * viewStride,
                        projSrc + static_cast<std::size_t>(v) * viewStride,
                        viewStride * sizeof(float));
        }
        if (!configureLeapUnifiedGeometry(ctx.tm, subGeom, subNumRows, subCenterRow, rowStartInFullDet,
                                          nx, ny, nz, voxW, voxH, offsetX, offsetY, offsetZ,
                                          useGpu, gpuId, error)) {
            return false;
        }
        ctx.rayLen.assign(ctx.projN, 0.0f);
        if (!leapForwardProject(ctx.tm, ctx.rayLen.data(), onesVol.data(), useGpu, error)) return false;
        std::vector<float> onesProj(ctx.projN, 1.0f);
        ctx.voxSens.assign(volN, 0.0f);
        if (!leapBackproject(ctx.tm, onesProj.data(), ctx.voxSens.data(), useGpu, error)) return false;
    }

    // Warm-start OS-SART from non-negative FBP-CL so high-frequency focal-plane features
    // converge sharply in 4-10 iterations without spreading energy across the CL missing cone.
    std::vector<float> f(volN, 0.0f);
    {
        std::vector<float> filtProj(projSrc, projSrc + projN);
        applyModularRampFilterColumns(filtProj.data(), numAngles, numRows, numCols,
                                      geom.pixelWidthMm, geom.filterKernel);
        if (leapBackproject(tm, filtProj.data(), f.data(), useGpu, nullptr)) {
            const double sinT = std::max(0.25, std::sin(std::clamp(geom.clTiltAngleDeg, 10.0, 89.0) * kPi / 180.0));
            const double scale = (kPi / static_cast<double>(std::max(1, numAngles))) /
                                 (std::max(1e-3, voxW) * sinT);
            for (float &v : f) v = std::max(0.0f, static_cast<float>(static_cast<double>(v) * scale));
        } else {
            std::fill(f.begin(), f.end(), 0.0f);
        }
    }
    std::vector<float> fp;
    std::vector<float> resProj;
    std::vector<float> upd(volN, 0.0f);

    const int nIter = std::clamp(geom.clIterations, 1, 60);
    const float tvBeta = static_cast<float>(std::clamp(geom.clTvStrength, 0.0, 1.0));
    const float rayFloor = static_cast<float>(std::max(1e-3, voxW));
    const float sensFloor = 1e-3f;

    for (int it = 0; it < nIter; ++it) {
        for (int s = 0; s < nSubsets; ++s) {
            if (cancelFlag && cancelFlag->load()) {
                if (error) *error = QStringLiteral("Canceled");
                return false;
            }
            auto &ctx = subsets[static_cast<std::size_t>(s)];
            fp.assign(ctx.projN, 0.0f);
            resProj.resize(ctx.projN);
            if (!leapForwardProject(ctx.tm, fp.data(), f.data(), useGpu, error)) return false;
            for (std::size_t i = 0; i < ctx.projN; ++i) {
                const float rl = ctx.rayLen[i];
                resProj[i] = (rl > rayFloor) ? ((ctx.projData[i] - fp[i]) / rl) : 0.0f;
            }
            std::fill(upd.begin(), upd.end(), 0.0f);
            if (!leapBackproject(ctx.tm, resProj.data(), upd.data(), useGpu, error)) return false;
            for (std::size_t i = 0; i < volN; ++i) {
                const float sens = ctx.voxSens[i];
                if (sens > sensFloor) {
                    f[i] = std::max(0.0f, f[i] + upd[i] / sens);
                }
            }
        }
        if (tvBeta > 1e-5f) {
            if (useGpu) {
                tm.TV_fast(f.data(), nz, ny, nx, 0.005f, tvBeta * 0.15f, 1.2f, 2, /*data_on_cpu=*/true);
            } else {
                applySimpleTvDenoiseCpu(f, nz, ny, nx, tvBeta * 0.25f, 2);
            }
        }
    }
    std::memcpy(volOut, f.data(), volN * sizeof(float));
    return true;
}

} // namespace

bool configureLeapUnifiedGeometry(tomographicModels &tm,
                                  const ReconGeometry &geom,
                                  int subNumRows,
                                  double subCenterRow,
                                  int rowStartInFullDet,
                                  int nx,
                                  int ny,
                                  int nz,
                                  double voxW,
                                  double voxH,
                                  double offsetX,
                                  double offsetY,
                                  double offsetZ,
                                  bool useGpu,
                                  int gpuId,
                                  QString *error) {
    if (geom.modality == ReconModality::ConeBeam) {
        return configureLeapConeBeam(tm, geom, subNumRows, subCenterRow,
                                     nx, ny, nz, voxW, voxH, offsetX, offsetY, offsetZ,
                                     useGpu, gpuId, error);
    }

    tm.reset();
    tm.set_log_error();

    if (geom.modality == ReconModality::FanBeam) {
        const std::vector<double> anglesD = geom.effectiveAnglesDeg();
        if (anglesD.size() < 2) {
            if (error) *error = QStringLiteral("Fan-Beam geometry requires at least 2 projection angles");
            return false;
        }
        std::vector<float> phis(anglesD.size());
        for (std::size_t i = 0; i < anglesD.size(); ++i) phis[i] = static_cast<float>(anglesD[i]);
        const int numAngles = static_cast<int>(phis.size());

        if (geom.fanDetectorType == FanDetectorType::Curved) {
            // LEAP set_curvedDetector() requires CONE geometry; at matching slice thickness
            // CONE + CURVED is mathematically exact 2D/multi-slice curved-detector Fan-Beam.
            if (!tm.set_conebeam(numAngles, subNumRows, geom.detCols,
                                 static_cast<float>(geom.pixelHeightMm), static_cast<float>(geom.pixelWidthMm),
                                 static_cast<float>(subCenterRow), static_cast<float>(geom.uCorPx),
                                 phis.data(), static_cast<float>(geom.sodMm), static_cast<float>(geom.sddMm),
                                 0.0f, 0.0f, 0.0f, 0.0f)) {
                if (error) *error = QStringLiteral("LEAP curved Fan-Beam configuration failed");
                return false;
            }
            tm.set_curvedDetector();
        } else {
            if (!tm.set_fanbeam(numAngles, subNumRows, geom.detCols,
                                static_cast<float>(voxH), static_cast<float>(geom.pixelWidthMm),
                                static_cast<float>(subCenterRow), static_cast<float>(geom.uCorPx),
                                phis.data(), static_cast<float>(geom.sodMm), static_cast<float>(geom.sddMm),
                                0.0f)) {
                if (error) *error = QStringLiteral("LEAP set_fanbeam failed for current parameters");
                return false;
            }
            tm.set_flatDetector();
        }
    } else if (geom.modality == ReconModality::Laminography) {
        const std::vector<ModularViewPose> poses = generateLaminographyPoses(geom);
        if (poses.size() < 2) {
            if (error) *error = QStringLiteral("Laminography (CL) requires at least 2 modular view poses");
            return false;
        }
        const int numAngles = static_cast<int>(poses.size());
        std::vector<float> srcPos(static_cast<std::size_t>(numAngles) * 3);
        std::vector<float> detCen(static_cast<std::size_t>(numAngles) * 3);
        std::vector<float> rowVec(static_cast<std::size_t>(numAngles) * 3);
        std::vector<float> colVec(static_cast<std::size_t>(numAngles) * 3);

        const double fullMidRow = 0.5 * static_cast<double>(std::max(1, geom.detRows) - 1);
        const double subMidRowInFull = static_cast<double>(rowStartInFullDet) + 0.5 * static_cast<double>(subNumRows - 1);
        const double rowShiftMm = (subMidRowInFull - fullMidRow) * geom.pixelHeightMm;

        for (int i = 0; i < numAngles; ++i) {
            const auto &p = poses[static_cast<std::size_t>(i)];
            for (int k = 0; k < 3; ++k) {
                srcPos[static_cast<std::size_t>(i) * 3 + k] = p.srcMm[k];
                rowVec[static_cast<std::size_t>(i) * 3 + k] = p.vVecMm[k];
                colVec[static_cast<std::size_t>(i) * 3 + k] = p.uVecMm[k];
                detCen[static_cast<std::size_t>(i) * 3 + k] =
                    static_cast<float>(static_cast<double>(p.detCenterMm[k]) + rowShiftMm * static_cast<double>(p.vVecMm[k]));
            }
        }
        if (!tm.set_modularbeam(numAngles, subNumRows, geom.detCols,
                                static_cast<float>(geom.pixelHeightMm), static_cast<float>(geom.pixelWidthMm),
                                srcPos.data(), detCen.data(), rowVec.data(), colVec.data())) {
            if (error) *error = QStringLiteral("LEAP set_modularbeam failed for current CL poses");
            return false;
        }
    } else {
        if (error) *error = QStringLiteral("Unsupported modality for LEAP backend");
        return false;
    }

    tm.set_volumeDimensionOrder(parameters::ZYX);
    if (!tm.set_volume(nx, ny, nz, static_cast<float>(voxW), static_cast<float>(voxH),
                       static_cast<float>(offsetX), static_cast<float>(offsetY), static_cast<float>(offsetZ))) {
        if (error) *error = QStringLiteral("LEAP set_volume failed (%1x%2x%3)").arg(nx).arg(ny).arg(nz);
        return false;
    }
    tm.set_projector(geom.projectorModel == ProjectorModel::VoxelDriven
                         ? parameters::VOXEL_DRIVEN
                         : parameters::SEPARABLE_FOOTPRINT);
    int rampId = -1;
    if (geom.filterKernel == FdkFilterKernel::SheppLogan) rampId = 2;
    else if (geom.filterKernel == FdkFilterKernel::Cosine) rampId = 1;
    tm.set_rampID(rampId);
    tm.params.set_offsetScan(false);
    tm.set_GPU(useGpu ? gpuId : -1);
    return true;
}

bool leapForwardProject(tomographicModels &tm, float *projOut, float *volIn, bool useGpu, QString *error) {
    bool ok = false;
    if (useGpu) {
        ok = tm.project(projOut, volIn, /*data_on_cpu=*/true);
    } else if (tm.params.geometry == parameters::CONE && tm.params.detectorType == parameters::FLAT) {
        ok = cpuForwardProjectConeBeam(tm.params, projOut, volIn);
    } else {
        projectors cpuProj;
        ok = cpuProj.project(projOut, volIn, &tm.params, /*data_on_cpu=*/true);
    }
    if (!ok && error) *error = QStringLiteral("LEAP forward projection failed");
    return ok;
}

bool leapBackproject(tomographicModels &tm, float *projIn, float *volOut, bool useGpu, QString *error) {
    bool ok = false;
    if (useGpu) {
        ok = tm.backproject(projIn, volOut, /*data_on_cpu=*/true);
    } else {
        projectors cpuProj;
        ok = cpuProj.backproject(projIn, volOut, &tm.params, /*data_on_cpu=*/true);
    }
    if (!ok && error) *error = QStringLiteral("LEAP backprojection failed");
    return ok;
}

bool executeLeapPhase2Reconstruction(tomographicModels &tm,
                                     const ReconGeometry &geom,
                                     int subNumRows,
                                     double subCenterRow,
                                     int rowStartInFullDet,
                                     int nx,
                                     int ny,
                                     int nz,
                                     double voxW,
                                     double voxH,
                                     double offsetX,
                                     double offsetY,
                                     double offsetZ,
                                     float *projBuf,
                                     float *volBuf,
                                     bool useGpu,
                                     int gpuId,
                                     const std::atomic<bool> *cancelFlag,
                                     QString *error) {
    const int numAngles = tm.get_numAngles();
    const int numRows = tm.get_numRows();
    const int numCols = tm.get_numCols();
    const std::size_t projN = static_cast<std::size_t>(numAngles) * numRows * numCols;
    const std::size_t volN = static_cast<std::size_t>(nz) * ny * nx;

    // 1) Initial reconstruction
    if (!executeBaseReconstruction(tm, geom, subNumRows, subCenterRow, rowStartInFullDet,
                                   nx, ny, nz, voxW, voxH, offsetX, offsetY, offsetZ,
                                   projBuf, volBuf, useGpu, gpuId, cancelFlag, error)) {
        return false;
    }

    // 2) Optional Dual-Material Iterative Beam Hardening Correction (iBHC)
    if (geom.artifacts.bhc.enabled && geom.artifacts.bhc.method == BeamHardeningMethod::DualMaterialIterative) {
        const double strength = std::clamp(geom.artifacts.bhc.strengthPct, 0.0, 100.0) * 0.01;
        if (strength > 1e-4) {
            const int iters = std::clamp(geom.artifacts.bhc.dualIterations, 1, 4);
            std::vector<float> curVol(volBuf, volBuf + volN);
            std::vector<float> hiVol(volN, 0.0f);
            std::vector<float> pHi(projN, 0.0f);
            std::vector<float> corrProj(projN, 0.0f);
            for (int it = 0; it < iters; ++it) {
                if (cancelFlag && cancelFlag->load()) {
                    if (error) *error = QStringLiteral("Canceled");
                    return false;
                }
                float thresh = static_cast<float>(geom.artifacts.bhc.dualHighDensityThreshold);
                if (geom.artifacts.bhc.dualAutoThreshold) {
                    (void)estimateAutoMetalThreshold(curVol, &thresh);
                }
                std::size_t hiCount = 0;
                for (std::size_t i = 0; i < volN; ++i) {
                    if (curVol[i] > thresh) {
                        hiVol[i] = curVol[i] - thresh * 0.5f;
                        ++hiCount;
                    } else {
                        hiVol[i] = 0.0f;
                    }
                }
                if (hiCount == 0) break;
                std::fill(pHi.begin(), pHi.end(), 0.0f);
                if (!leapForwardProject(tm, pHi.data(), hiVol.data(), useGpu, error)) return false;

                // Joseph-Spital two-material polyenergetic hardening compensation
                const float gammaCross = static_cast<float>(0.08 * strength);
                const float gammaQuad = static_cast<float>(0.12 * strength);
                for (std::size_t i = 0; i < projN; ++i) {
                    const float p = std::max(0.0f, projBuf[i]);
                    const float ph = std::max(0.0f, pHi[i]);
                    corrProj[i] = p + gammaCross * p * ph + gammaQuad * ph * ph;
                }
                if (!executeBaseReconstruction(tm, geom, subNumRows, subCenterRow, rowStartInFullDet,
                                               nx, ny, nz, voxW, voxH, offsetX, offsetY, offsetZ,
                                               corrProj.data(), curVol.data(), useGpu, gpuId, cancelFlag, error)) {
                    return false;
                }
            }
            std::memcpy(volBuf, curVol.data(), volN * sizeof(float));
        }
    }

    // 3) Optional Metal Artifact Reduction (FS-MAR / NMAR via LEAP forward projection + normalized inpainting)
    if (geom.artifacts.mar.enabled && geom.artifacts.mar.method != MetalArtifactMethod::None) {
        if (cancelFlag && cancelFlag->load()) {
            if (error) *error = QStringLiteral("Canceled");
            return false;
        }
        std::vector<float> fBase(volBuf, volBuf + volN);
        float metalThresh = static_cast<float>(geom.artifacts.mar.metalThreshold);
        bool hasDistinctMetal = true;
        if (geom.artifacts.mar.autoThreshold) {
            hasDistinctMetal = estimateAutoMetalThreshold(fBase, &metalThresh);
        }

        std::vector<std::uint8_t> rawMask(volN, 0);
        std::size_t metalVox = 0;
        std::vector<float> bgVals;
        bgVals.reserve(std::min<std::size_t>(volN, 65536));
        const std::size_t bgStep = std::max<std::size_t>(1, volN / 65536);
        for (std::size_t i = 0; i < volN; ++i) {
            const float v = fBase[i];
            if (v >= metalThresh) {
                rawMask[i] = 1;
                ++metalVox;
            } else if ((i % bgStep == 0) && v > 1e-4f) {
                bgVals.push_back(v);
            }
        }

        if (metalVox > 0 && (!geom.artifacts.mar.autoThreshold || hasDistinctMetal)) {
            std::vector<std::uint8_t> mask;
            dilateBinaryMaskXY(rawMask, &mask, nz, ny, nx, std::clamp(geom.artifacts.mar.dilationPx, 0, 4));

            float matrixFill = metalThresh * 0.25f;
            float airCut = metalThresh * 0.05f;
            if (!bgVals.empty()) {
                std::sort(bgVals.begin(), bgVals.end());
                matrixFill = bgVals[bgVals.size() * 65 / 100];
                airCut = bgVals[bgVals.size() * 15 / 100];
            }

            // Build artifact-free piecewise-smooth prior volume (metal replaced by matrixFill, air zeroed)
            std::vector<float> fPrior(volN, 0.0f);
            std::vector<float> fMetalMask(volN, 0.0f);
            for (std::size_t i = 0; i < volN; ++i) {
                if (mask[i]) {
                    fPrior[i] = matrixFill;
                    fMetalMask[i] = 1.0f;
                } else if (fBase[i] <= airCut) {
                    fPrior[i] = 0.0f;
                } else {
                    fPrior[i] = std::min(fBase[i], metalThresh * 0.9f);
                }
            }
            std::vector<float> fPriorSmooth(volN, 0.0f);
            gaussianBlur2DSlices(fPrior.data(), fPriorSmooth.data(), nz, ny, nx, 1.5f);

            std::vector<float> pMetal(projN, 0.0f);
            std::vector<float> pPrior(projN, 0.0f);
            if (!leapForwardProject(tm, pMetal.data(), fMetalMask.data(), useGpu, error) ||
                !leapForwardProject(tm, pPrior.data(), fPriorSmooth.data(), useGpu, error)) {
                return false;
            }

            // Normalized sinogram interpolation across every contiguous metal trace span
            std::vector<float> pNmar(projBuf, projBuf + projN);
            const float eps = 0.05f;
            const std::size_t totalRows = static_cast<std::size_t>(numAngles) * static_cast<std::size_t>(numRows);
            for (std::size_t r = 0; r < totalRows; ++r) {
                const std::size_t off = r * static_cast<std::size_t>(numCols);
                int c = 0;
                while (c < numCols) {
                    if (pMetal[off + c] <= 1e-4f) {
                        ++c;
                        continue;
                    }
                    const int cStart = c;
                    while (c < numCols && pMetal[off + c] > 1e-4f) ++c;
                    const int cEnd = c - 1;
                    const int cL = std::max(0, cStart - 1);
                    const int cR = std::min(numCols - 1, cEnd + 1);
                    const float nL = (pMetal[off + cL] <= 1e-4f)
                                         ? ((projBuf[off + cL] + eps) / (std::max(0.0f, pPrior[off + cL]) + eps))
                                         : 1.0f;
                    const float nR = (pMetal[off + cR] <= 1e-4f)
                                         ? ((projBuf[off + cR] + eps) / (std::max(0.0f, pPrior[off + cR]) + eps))
                                         : nL;
                    const int span = std::max(1, cR - cL);
                    for (int k = cStart; k <= cEnd; ++k) {
                        const float t = static_cast<float>(k - cL) / static_cast<float>(span);
                        const float nInterp = nL * (1.0f - t) + nR * t;
                        const float val = nInterp * (std::max(0.0f, pPrior[off + k]) + eps) - eps;
                        pNmar[off + k] = std::max(0.0f, val);
                    }
                }
            }

            std::vector<float> fNmar(volN, 0.0f);
            if (!executeBaseReconstruction(tm, geom, subNumRows, subCenterRow, rowStartInFullDet,
                                           nx, ny, nz, voxW, voxH, offsetX, offsetY, offsetZ,
                                           pNmar.data(), fNmar.data(), useGpu, gpuId, cancelFlag, error)) {
                return false;
            }

            const float alpha = static_cast<float>(std::clamp(geom.artifacts.mar.strengthPct, 0.0, 100.0) * 0.01);
            if (geom.artifacts.mar.method == MetalArtifactMethod::FsMar) {
                std::vector<float> lowNmar(volN, 0.0f);
                std::vector<float> lowBase(volN, 0.0f);
                gaussianBlur2DSlices(fNmar.data(), lowNmar.data(), nz, ny, nx, 2.0f);
                gaussianBlur2DSlices(fBase.data(), lowBase.data(), nz, ny, nx, 2.0f);
                // Blend NMAR low-frequency streak-free field with edge-preserving high-frequency detail
                const float wHfBase = std::clamp(0.45f * (1.0f - 0.65f * alpha), 0.10f, 0.45f);
                for (std::size_t i = 0; i < volN; ++i) {
                    if (rawMask[i]) {
                        volBuf[i] = fBase[i];
                    } else {
                        const float hiBase = fBase[i] - lowBase[i];
                        const float hiNmar = fNmar[i] - lowNmar[i];
                        const float fs = lowNmar[i] + wHfBase * hiBase + (1.0f - wHfBase) * hiNmar;
                        volBuf[i] = fBase[i] * (1.0f - alpha) + fs * alpha;
                    }
                }
            } else {
                for (std::size_t i = 0; i < volN; ++i) {
                    volBuf[i] = rawMask[i] ? fBase[i] : (fBase[i] * (1.0f - alpha) + fNmar[i] * alpha);
                }
            }
        }
    }
    return true;
}

} // namespace ct::recon::detail
