#include "processing/recon/LeapLaminographySolver.h"
#include "processing/recon/LeapPhase2Solvers.h"
#include "processing/recon/ReconPhase2Helpers.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstring>
#include <thread>
#include <vector>

// Include LEAP headers AFTER Qt/STL headers.
#include "tomographic_models.h"

namespace ct::recon::detail {
namespace {

constexpr double kPi = 3.14159265358979323846;

struct Radix2Plan {
    std::size_t n = 0;
    std::vector<std::size_t> bitrev;
    std::vector<std::complex<float>> fwdTwiddle;
    std::vector<std::complex<float>> invTwiddle;
};

Radix2Plan buildRadix2Plan(std::size_t n) {
    Radix2Plan p;
    p.n = n;
    p.bitrev.resize(n, 0);
    std::size_t bits = 0;
    while ((std::size_t{1} << bits) < n) ++bits;
    for (std::size_t i = 0; i < n; ++i) {
        std::size_t r = 0;
        for (std::size_t b = 0; b < bits; ++b) {
            if (i & (std::size_t{1} << b)) r |= (std::size_t{1} << (bits - 1 - b));
        }
        p.bitrev[i] = r;
    }
    p.fwdTwiddle.resize(n);
    p.invTwiddle.resize(n);
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const std::size_t half = len >> 1;
        for (std::size_t j = 0; j < half; ++j) {
            const double ang = 2.0 * kPi * static_cast<double>(j) / static_cast<double>(len);
            const float c = static_cast<float>(std::cos(ang));
            const float s = static_cast<float>(std::sin(ang));
            p.fwdTwiddle[half + j] = std::complex<float>(c, -s);
            p.invTwiddle[half + j] = std::complex<float>(c, +s);
        }
    }
    return p;
}

void runFft1d(std::vector<std::complex<float>> &buf, const Radix2Plan &plan, bool inverse) {
    const std::size_t n = plan.n;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = plan.bitrev[i];
        if (i < j) std::swap(buf[i], buf[j]);
    }
    const auto &tw = inverse ? plan.invTwiddle : plan.fwdTwiddle;
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const std::size_t half = len >> 1;
        const std::complex<float> *twBase = tw.data() + half;
        for (std::size_t i = 0; i < n; i += len) {
            std::complex<float> *p0 = buf.data() + i;
            std::complex<float> *p1 = p0 + half;
            for (std::size_t j = 0; j < half; ++j) {
                const auto u = p0[j];
                const auto v = p1[j] * twBase[j];
                p0[j] = u + v;
                p1[j] = u - v;
            }
        }
    }
    if (inverse && n > 0) {
        const float inv = 1.0f / static_cast<float>(n);
        for (auto &c : buf) c *= inv;
    }
}

} // namespace

void applyModularRampFilterColumns(float *proj,
                                   int numAngles,
                                   int numRows,
                                   int numCols,
                                   double pixelWidthMm,
                                   FdkFilterKernel kernel) {
    if (!proj || numAngles <= 0 || numRows <= 0 || numCols < 4) return;
    std::size_t nFft = 1;
    while (nFft < static_cast<std::size_t>(numCols * 2)) nFft <<= 1;

    std::vector<float> H(nFft, 0.0f);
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
        const float ramp = static_cast<float>((fn / (2.0 * dx)) * w);
        H[k] = ramp;
        if (k > 0 && k < half) H[nFft - k] = ramp;
    }

    const Radix2Plan plan = buildRadix2Plan(nFft);
    const std::size_t padN = nFft - static_cast<std::size_t>(numCols);
    const std::size_t rightPad = padN / 2;
    const std::size_t leftPad = padN - rightPad;

    // Precompute smooth raised-cosine edge-extension tapers to suppress lateral truncation ringing.
    std::vector<float> rightTaper(rightPad, 0.0f);
    for (std::size_t k = 0; k < rightPad; ++k) {
        const double t = static_cast<double>(k + 1) / static_cast<double>(rightPad + 1);
        rightTaper[k] = static_cast<float>(0.5 * (1.0 + std::cos(kPi * t)));
    }
    std::vector<float> leftTaper(leftPad, 0.0f);
    for (std::size_t k = 0; k < leftPad; ++k) {
        const double t = static_cast<double>(k + 1) / static_cast<double>(leftPad + 1);
        leftTaper[k] = static_cast<float>(0.5 * (1.0 - std::cos(kPi * t)));
    }

    const std::size_t totalRows = static_cast<std::size_t>(numAngles) * static_cast<std::size_t>(numRows);
    const int edgeW = std::min(4, numCols);
    const unsigned int hw = std::max(1u, std::thread::hardware_concurrency());
    const std::size_t nThreads =
        (totalRows >= 256) ? std::min<std::size_t>(std::min<unsigned int>(hw, 16u), totalRows / 64) : 1;

    auto worker = [&](std::size_t rBegin, std::size_t rEnd) {
        std::vector<std::complex<float>> buf(nFft);
        for (std::size_t r = rBegin; r < rEnd; ++r) {
            float *row = proj + r * static_cast<std::size_t>(numCols);
            float leftVal = 0.0f;
            float rightVal = 0.0f;
            for (int c = 0; c < edgeW; ++c) {
                leftVal += row[c];
                rightVal += row[numCols - 1 - c];
            }
            const float invEdge = 1.0f / static_cast<float>(edgeW);
            leftVal *= invEdge;
            rightVal *= invEdge;

            for (int c = 0; c < numCols; ++c) {
                buf[static_cast<std::size_t>(c)] = std::complex<float>(row[c], 0.0f);
            }
            for (std::size_t k = 0; k < rightPad; ++k) {
                buf[static_cast<std::size_t>(numCols) + k] = std::complex<float>(rightVal * rightTaper[k], 0.0f);
            }
            for (std::size_t k = 0; k < leftPad; ++k) {
                buf[static_cast<std::size_t>(numCols) + rightPad + k] =
                    std::complex<float>(leftVal * leftTaper[k], 0.0f);
            }

            runFft1d(buf, plan, false);
            for (std::size_t k = 0; k < nFft; ++k) buf[k] *= H[k];
            runFft1d(buf, plan, true);
            for (int c = 0; c < numCols; ++c) {
                row[c] = buf[static_cast<std::size_t>(c)].real();
            }
        }
    };

    if (nThreads <= 1) {
        worker(0, totalRows);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(nThreads);
        const std::size_t chunk = (totalRows + nThreads - 1) / nThreads;
        for (std::size_t t = 0; t < nThreads; ++t) {
            const std::size_t r0 = t * chunk;
            if (r0 >= totalRows) break;
            const std::size_t r1 = std::min(totalRows, r0 + chunk);
            pool.emplace_back(worker, r0, r1);
        }
        for (auto &th : pool) th.join();
    }
}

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
                    const std::size_t idx =
                        static_cast<std::size_t>(z) * sliceN + static_cast<std::size_t>(y) * nx + x;
                    const float c = tmp[idx];
                    float div = 0.0f;
                    auto addNb = [&](int zz, int yy, int xx) {
                        const float d =
                            tmp[static_cast<std::size_t>(zz) * sliceN + static_cast<std::size_t>(yy) * nx + xx] - c;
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

bool executeLaminographyReconstruction(tomographicModels &tm,
                                       const ReconGeometry &geom,
                                       int subNumRows,
                                       double subCenterRow,
                                       int rowStartInFullDet,
                                       int nx,
                                       int ny,
                                       int nz,
                                       double voxW,
                                       double /*voxH*/,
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
    // LEAP non-axially-aligned modular beam enforces cubic voxels (voxelHeight == voxelWidth).
    const double effVox = std::max(1e-5, voxW);

    // Single-slice (nz <= 1) iterative 3D OS-SART against oblique 3D projections is severely
    // ill-posed (all out-of-plane ray attenuation collapses into 1 slice); route cleanly to FBP-CL.
    if (geom.clAlgorithm == ClReconAlgorithm::Fbp || nz <= 1) {
        std::vector<float> filtProj(projSrc, projSrc + projN);
        applyModularRampFilterColumns(filtProj.data(), numAngles, numRows, numCols,
                                      geom.pixelWidthMm, geom.filterKernel);
        std::fill(volOut, volOut + volN, 0.0f);
        if (!leapBackproject(tm, filtProj.data(), volOut, useGpu, error)) return false;

        const double sinT = std::max(0.25, std::sin(std::clamp(geom.clTiltAngleDeg, 10.0, 89.0) * kPi / 180.0));
        const double scale = (kPi / static_cast<double>(std::max(1, numAngles))) / (effVox * sinT);
        for (std::size_t i = 0; i < volN; ++i) {
            volOut[i] = static_cast<float>(static_cast<double>(volOut[i]) * scale);
        }
        return true;
    }

    // Full-3D Iterative Ordered-Subsets OS-SART + TV with XY truncation padding margin.
    // On wide planar samples (e.g. PCBs larger than FOV), adding an outer XY guard margin absorbs
    // out-of-FOV attenuation instead of piling it up along the reconstructed ROI boundary.
    const int padXY = (nx >= 48 && ny >= 48) ? std::clamp(std::min(nx, ny) / 8, 8, 32) : 0;
    const int nxPad = nx + 2 * padXY;
    const int nyPad = ny + 2 * padXY;
    const std::size_t volPadN = static_cast<std::size_t>(nz) * nyPad * nxPad;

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
    std::vector<float> onesVol(volPadN, 1.0f);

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
                                          nxPad, nyPad, nz, effVox, effVox, offsetX, offsetY, offsetZ,
                                          useGpu, gpuId, error)) {
            return false;
        }
        ctx.rayLen.assign(ctx.projN, 0.0f);
        if (!leapForwardProject(ctx.tm, ctx.rayLen.data(), onesVol.data(), useGpu, error)) return false;
        std::vector<float> onesProj(ctx.projN, 1.0f);
        ctx.voxSens.assign(volPadN, 0.0f);
        if (!leapBackproject(ctx.tm, onesProj.data(), ctx.voxSens.data(), useGpu, error)) return false;
    }

    // Warm-start OS-SART from non-negative FBP-CL on the padded 3D grid.
    std::vector<float> f(volPadN, 0.0f);
    {
        tomographicModels warmTm;
        tomographicModels *warmPtr = &tm;
        bool warmReady = true;
        if (padXY > 0) {
            warmReady = configureLeapUnifiedGeometry(warmTm, geom, subNumRows, subCenterRow, rowStartInFullDet,
                                                     nxPad, nyPad, nz, effVox, effVox, offsetX, offsetY, offsetZ,
                                                     useGpu, gpuId, nullptr);
            warmPtr = &warmTm;
        }
        if (warmReady) {
            std::vector<float> filtProj(projSrc, projSrc + projN);
            applyModularRampFilterColumns(filtProj.data(), numAngles, numRows, numCols,
                                          geom.pixelWidthMm, geom.filterKernel);
            if (leapBackproject(*warmPtr, filtProj.data(), f.data(), useGpu, nullptr)) {
                const double sinT =
                    std::max(0.25, std::sin(std::clamp(geom.clTiltAngleDeg, 10.0, 89.0) * kPi / 180.0));
                const double scale = (kPi / static_cast<double>(std::max(1, numAngles))) / (effVox * sinT);
                for (float &v : f) v = std::max(0.0f, static_cast<float>(static_cast<double>(v) * scale));
            } else {
                std::fill(f.begin(), f.end(), 0.0f);
            }
        }
    }

    std::vector<float> fp;
    std::vector<float> resProj;
    std::vector<float> upd(volPadN, 0.0f);

    const int nIter = std::clamp(geom.clIterations, 1, 60);
    const float tvBeta = static_cast<float>(std::clamp(geom.clTvStrength, 0.0, 1.0));
    const float rayFloor = static_cast<float>(std::max(1e-3, effVox));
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
            for (std::size_t i = 0; i < volPadN; ++i) {
                const float sens = ctx.voxSens[i];
                if (sens > sensFloor) {
                    f[i] = std::max(0.0f, f[i] + upd[i] / sens);
                }
            }
        }
        if (tvBeta > 1e-5f) {
            if (useGpu) {
                subsets[0].tm.TV_fast(f.data(), nz, nyPad, nxPad, 0.005f, tvBeta * 0.15f, 1.2f, 2,
                                      /*data_on_cpu=*/true);
            } else {
                applySimpleTvDenoiseCpu(f, nz, nyPad, nxPad, tvBeta * 0.25f, 2);
            }
        }
    }

    // Crop clean interior ROI back out of the XY-padded working volume.
    if (padXY == 0) {
        std::memcpy(volOut, f.data(), volN * sizeof(float));
    } else {
        for (int iz = 0; iz < nz; ++iz) {
            for (int iy = 0; iy < ny; ++iy) {
                const float *srcRow = f.data() +
                    (static_cast<std::size_t>(iz) * nyPad + static_cast<std::size_t>(iy + padXY)) * nxPad + padXY;
                float *dstRow = volOut +
                    (static_cast<std::size_t>(iz) * ny + static_cast<std::size_t>(iy)) * nx;
                std::memcpy(dstRow, srcRow, static_cast<std::size_t>(nx) * sizeof(float));
            }
        }
    }
    return true;
}

} // namespace ct::recon::detail
