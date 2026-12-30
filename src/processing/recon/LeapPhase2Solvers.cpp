#include "processing/recon/LeapPhase2Solvers.h"
#include "processing/recon/LeapCpuConeBeam.h"
#include "processing/recon/LeapLaminographySolver.h"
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

    // Laminography (CL / Modular-Beam): delegate to dedicated multi-threaded, truncation-safe solver
    return executeLaminographyReconstruction(tm, geom, subNumRows, subCenterRow, rowStartInFullDet,
                                             nx, ny, nz, voxW, voxH, offsetX, offsetY, offsetZ,
                                             projSrc, volOut, useGpu, gpuId, cancelFlag, error);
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
    // LEAP non-axially-aligned modular beam requires cubic voxels (voxelHeight == voxelWidth).
    const double effVoxH = (geom.modality == ReconModality::Laminography) ? voxW : voxH;
    if (!tm.set_volume(nx, ny, nz, static_cast<float>(voxW), static_cast<float>(effVoxH),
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
