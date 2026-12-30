#include "processing/recon/LeapCpuConeBeam.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <thread>
#include <vector>

// Include LEAP parameters header after STL headers.
#include "parameters.h"

namespace ct::recon::detail {
namespace {

constexpr double kPi = 3.14159265358979323846;

inline float sampleVolumeTrilinear(const float *vol, int nx, int ny, int nz,
                                   double fx, double fy, double fz) {
    if (fx < -0.5 || fy < -0.5 || fz < -0.5 ||
        fx > static_cast<double>(nx) - 0.5 ||
        fy > static_cast<double>(ny) - 0.5 ||
        fz > static_cast<double>(nz) - 0.5) {
        return 0.0f;
    }
    const double cx = std::clamp(fx, 0.0, static_cast<double>(nx - 1));
    const double cy = std::clamp(fy, 0.0, static_cast<double>(ny - 1));
    const double cz = std::clamp(fz, 0.0, static_cast<double>(nz - 1));
    const int x0 = static_cast<int>(std::floor(cx));
    const int y0 = static_cast<int>(std::floor(cy));
    const int z0 = static_cast<int>(std::floor(cz));
    const int x1 = std::min(nx - 1, x0 + 1);
    const int y1 = std::min(ny - 1, y0 + 1);
    const int z1 = std::min(nz - 1, z0 + 1);
    const float dx = static_cast<float>(cx - x0);
    const float dy = static_cast<float>(cy - y0);
    const float dz = static_cast<float>(cz - z0);
    const float wx0 = 1.0f - dx, wy0 = 1.0f - dy, wz0 = 1.0f - dz;
    const std::size_t sliceN = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
    const float *s0 = vol + static_cast<std::size_t>(z0) * sliceN;
    const float *s1 = vol + static_cast<std::size_t>(z1) * sliceN;
    const float v00 = wx0 * s0[static_cast<std::size_t>(y0) * nx + x0] + dx * s0[static_cast<std::size_t>(y0) * nx + x1];
    const float v10 = wx0 * s0[static_cast<std::size_t>(y1) * nx + x0] + dx * s0[static_cast<std::size_t>(y1) * nx + x1];
    const float v01 = wx0 * s1[static_cast<std::size_t>(y0) * nx + x0] + dx * s1[static_cast<std::size_t>(y0) * nx + x1];
    const float v11 = wx0 * s1[static_cast<std::size_t>(y1) * nx + x0] + dx * s1[static_cast<std::size_t>(y1) * nx + x1];
    return wz0 * (wy0 * v00 + dy * v10) + dz * (wy0 * v01 + dy * v11);
}

inline bool intersectRayAabb(double ox, double oy, double oz,
                             double dx, double dy, double dz,
                             double minX, double maxX,
                             double minY, double maxY,
                             double minZ, double maxZ,
                             double *tNearOut, double *tFarOut) {
    double tMin = 0.0;
    double tMax = 1e30;
    auto slab = [&](double o, double d, double lo, double hi) -> bool {
        if (std::abs(d) < 1e-12) {
            return (o >= lo && o <= hi);
        }
        double t0 = (lo - o) / d;
        double t1 = (hi - o) / d;
        if (t0 > t1) std::swap(t0, t1);
        tMin = std::max(tMin, t0);
        tMax = std::min(tMax, t1);
        return tMin <= tMax;
    };
    if (!slab(ox, dx, minX, maxX) || !slab(oy, dy, minY, maxY) || !slab(oz, dz, minZ, maxZ)) {
        return false;
    }
    if (tMax <= tMin) return false;
    *tNearOut = tMin;
    *tFarOut = tMax;
    return true;
}

inline float sampleProjBilinearZeroBorder(const float *aProj, int numRows, int numCols,
                                          double uInd, double vInd) {
    if (uInd < -0.5 || uInd > static_cast<double>(numCols) - 0.5 ||
        vInd < -0.5 || vInd > static_cast<double>(numRows) - 0.5) {
        return 0.0f;
    }
    const int u0 = static_cast<int>(std::floor(uInd));
    const int v0 = static_cast<int>(std::floor(vInd));
    const int u1 = u0 + 1;
    const int v1 = v0 + 1;
    const float du = static_cast<float>(uInd - static_cast<double>(u0));
    const float dv = static_cast<float>(vInd - static_cast<double>(v0));
    auto at = [&](int r, int c) -> float {
        if (r < 0 || r >= numRows || c < 0 || c >= numCols) return 0.0f;
        return aProj[static_cast<std::size_t>(r) * static_cast<std::size_t>(numCols) + static_cast<std::size_t>(c)];
    };
    const float top = (1.0f - du) * at(v0, u0) + du * at(v0, u1);
    const float bot = (1.0f - du) * at(v1, u0) + du * at(v1, u1);
    return (1.0f - dv) * top + dv * bot;
}

} // namespace

bool cpuForwardProjectConeBeam(const parameters &params, float *projOut, const float *volInZyx) {
    if (!projOut || !volInZyx) return false;
    const int numAngles = params.numAngles;
    const int numRows = params.numRows;
    const int numCols = params.numCols;
    const int nx = params.numX;
    const int ny = params.numY;
    const int nz = params.numZ;
    if (numAngles <= 0 || numRows <= 0 || numCols <= 0 || nx <= 0 || ny <= 0 || nz <= 0) return false;
    if (!params.phis || params.sod <= 1e-6f || params.sdd <= 1e-6f ||
        params.voxelWidth <= 1e-6f || params.voxelHeight <= 1e-6f) {
        return false;
    }

    const double sod = params.sod;
    const double sdd = params.sdd;
    const double tau = params.tau;
    const double pw = params.pixelWidth;
    const double ph = params.pixelHeight;
    const double cCol = params.centerCol;
    const double cRow = params.centerRow;
    const double voxW = params.voxelWidth;
    const double voxH = params.voxelHeight;
    const double invVoxW = 1.0 / voxW;
    const double invVoxH = 1.0 / voxH;

    // LEAP non-const getters computed from parameters layout: x_0 = offsetX - 0.5*(nx-1)*voxW
    const double x0 = static_cast<double>(params.offsetX) - 0.5 * static_cast<double>(nx - 1) * voxW;
    const double y0 = static_cast<double>(params.offsetY) - 0.5 * static_cast<double>(ny - 1) * voxW;
    const double z0 = static_cast<double>(params.offsetZ) - 0.5 * static_cast<double>(nz - 1) * voxH;
    const double minX = x0 - 0.5 * voxW;
    const double maxX = x0 + (static_cast<double>(nx) - 0.5) * voxW;
    const double minY = y0 - 0.5 * voxW;
    const double maxY = y0 + (static_cast<double>(ny) - 0.5) * voxW;
    const double minZ = z0 - 0.5 * voxH;
    const double maxZ = z0 + (static_cast<double>(nz) - 0.5) * voxH;

    const double tiltRad = static_cast<double>(params.tiltAngle) * kPi / 180.0;
    const double cosTilt = std::cos(tiltRad);
    const double sinTilt = std::sin(tiltRad);

    const double stepMm = 0.25 * std::min(voxW, voxH);
    const std::size_t viewStride = static_cast<std::size_t>(numRows) * static_cast<std::size_t>(numCols);

    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const int nThreads = std::min(static_cast<int>(hw), numAngles);

    auto worker = [&](int tId) {
        for (int iphi = tId; iphi < numAngles; iphi += nThreads) {
            const double phi = static_cast<double>(params.phis[iphi]);
            const double cosP = std::cos(phi);
            const double sinP = std::sin(phi);
            const double sx = sod * cosP + tau * sinP;
            const double sy = sod * sinP - tau * cosP;
            const double sz = 0.0;

            // Detector basis matching LEAP parameters.cpp / projectors_SF_cpu.cpp:1466
            const double ux = -sinP * cosTilt;
            const double uy = cosP * cosTilt;
            const double uz = sinTilt;
            const double vx = sinP * sinTilt;
            const double vy = -cosP * sinTilt;
            const double vz = cosTilt;

            float *aProj = projOut + static_cast<std::size_t>(iphi) * viewStride;
            for (int iv = 0; iv < numRows; ++iv) {
                const double vNorm = (static_cast<double>(iv) - cRow) * ph / sdd;
                float *rowPtr = aProj + static_cast<std::size_t>(iv) * static_cast<std::size_t>(numCols);
                for (int iu = 0; iu < numCols; ++iu) {
                    const double uNorm = (static_cast<double>(iu) - cCol) * pw / sdd;
                    const double rx = -cosP + uNorm * ux + vNorm * vx;
                    const double ry = -sinP + uNorm * uy + vNorm * vy;
                    const double rz = uNorm * uz + vNorm * vz;
                    const double rLen = std::sqrt(rx * rx + ry * ry + rz * rz);
                    const double invLen = 1.0 / std::max(1e-12, rLen);
                    const double dx = rx * invLen;
                    const double dy = ry * invLen;
                    const double dz = rz * invLen;

                    double tNear = 0.0, tFar = 0.0;
                    if (!intersectRayAabb(sx, sy, sz, dx, dy, dz,
                                          minX, maxX, minY, maxY, minZ, maxZ,
                                          &tNear, &tFar)) {
                        rowPtr[iu] = 0.0f;
                        continue;
                    }

                    const int nSteps = std::max(1, static_cast<int>(std::ceil((tFar - tNear) / stepMm)));
                    const double ds = (tFar - tNear) / static_cast<double>(nSteps);
                    double acc = 0.0;
                    for (int s = 0; s < nSteps; ++s) {
                        const double t = tNear + (static_cast<double>(s) + 0.5) * ds;
                        const double px = sx + t * dx;
                        const double py = sy + t * dy;
                        const double pz = sz + t * dz;
                        const double fx = (px - x0) * invVoxW;
                        const double fy = (py - y0) * invVoxW;
                        const double fz = (pz - z0) * invVoxH;
                        acc += static_cast<double>(sampleVolumeTrilinear(volInZyx, nx, ny, nz, fx, fy, fz));
                    }
                    rowPtr[iu] = static_cast<float>(acc * ds);
                }
            }
        }
    };

    if (nThreads <= 1) {
        worker(0);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<std::size_t>(nThreads));
        for (int t = 0; t < nThreads; ++t) pool.emplace_back(worker, t);
        for (auto &th : pool) th.join();
    }
    return true;
}

bool cpuBackprojectFilteredConeBeam(const parameters &params, const float *filteredProj, float *volOutZyx) {
    if (!filteredProj || !volOutZyx) return false;
    const int numAngles = params.numAngles;
    const int numRows = params.numRows;
    const int numCols = params.numCols;
    const int nx = params.numX;
    const int ny = params.numY;
    const int nz = params.numZ;
    if (numAngles <= 0 || numRows <= 0 || numCols <= 0 || nx <= 0 || ny <= 0 || nz <= 0) return false;
    if (!params.phis || params.sod <= 1e-6f || params.sdd <= 1e-6f ||
        params.pixelWidth <= 1e-6f || params.pixelHeight <= 1e-6f) {
        return false;
    }

    const double sod = params.sod;
    const double sdd = params.sdd;
    const double tau = params.tau;
    const double pw = params.pixelWidth;
    const double ph = params.pixelHeight;
    const double cCol = params.centerCol;
    const double cRow = params.centerRow;
    const double voxW = params.voxelWidth;
    const double voxH = params.voxelHeight;

    const double x0 = static_cast<double>(params.offsetX) - 0.5 * static_cast<double>(nx - 1) * voxW;
    const double y0 = static_cast<double>(params.offsetY) - 0.5 * static_cast<double>(ny - 1) * voxW;
    const double z0 = static_cast<double>(params.offsetZ) - 0.5 * static_cast<double>(nz - 1) * voxH;

    // Extended rFOV matching LEAP parameters.cpp:489-492 (uses max radius when offsetScan or |tau| > 0)
    const double uLeft = (0.0 - cCol) * pw / sdd;
    const double uRight = (static_cast<double>(numCols - 1) - cCol) * pw / sdd;
    const double sLeft = std::abs((sod * uLeft - tau) / std::sqrt(1.0 + uLeft * uLeft));
    const double sRight = std::abs((sod * uRight - tau) / std::sqrt(1.0 + uRight * uRight));
    const double rFov = (params.offsetScan || std::abs(tau) > 1e-4)
                            ? std::max(sLeft, sRight)
                            : std::min(sLeft, sRight);
    const double rFovSq = rFov * rFov + 1e-4;

    const double tiltRad = static_cast<double>(params.tiltAngle) * kPi / 180.0;
    const double cosTilt = std::cos(tiltRad);
    const double sinTilt = std::sin(tiltRad);
    const double T_u = pw / sdd;
    const double T_v = ph / sdd;
    const double invTu = 1.0 / T_u;
    const double invTv = 1.0 / T_v;
    const double u0 = -cCol * T_u;
    const double v0 = -cRow * T_v;
    // Matches LEAP projectors_SF_cpu.cpp:1479 & FBPscalar cancellation -> exact (1/(2*pi))*dPhi*(sod/L)^2
    const double scalars = (voxW * voxW * voxH) / (T_u * T_v);

    std::vector<double> cosPhis(static_cast<std::size_t>(numAngles));
    std::vector<double> sinPhis(static_cast<std::size_t>(numAngles));
    for (int iphi = 0; iphi < numAngles; ++iphi) {
        const double phi = static_cast<double>(params.phis[iphi]);
        cosPhis[static_cast<std::size_t>(iphi)] = std::cos(phi);
        sinPhis[static_cast<std::size_t>(iphi)] = std::sin(phi);
    }

    const std::size_t viewStride = static_cast<std::size_t>(numRows) * static_cast<std::size_t>(numCols);
    const std::size_t sliceN = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
    std::memset(volOutZyx, 0, static_cast<std::size_t>(nz) * sliceN * sizeof(float));

    const int totalRowsY = nz * ny;
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const int nThreads = std::min(static_cast<int>(hw), std::max(1, totalRowsY));

    auto worker = [&](int tId) {
        for (int zy = tId; zy < totalRowsY; zy += nThreads) {
            const int iz = zy / ny;
            const int iy = zy % ny;
            const double z = z0 + static_cast<double>(iz) * voxH;
            const double y = y0 + static_cast<double>(iy) * voxW;
            float *rowOut = volOutZyx + static_cast<std::size_t>(iz) * sliceN + static_cast<std::size_t>(iy) * nx;

            for (int ix = 0; ix < nx; ++ix) {
                const double x = x0 + static_cast<double>(ix) * voxW;
                if (x * x + y * y > rFovSq) {
                    rowOut[ix] = 0.0f;
                    continue;
                }

                double acc = 0.0;
                for (int iphi = 0; iphi < numAngles; ++iphi) {
                    const double cosP = cosPhis[static_cast<std::size_t>(iphi)];
                    const double sinP = sinPhis[static_cast<std::size_t>(iphi)];

                    // Source-minus-voxel vector matching LEAP projectors_SF_cpu.cpp:1487
                    const double ymx0 = sod * cosP + tau * sinP - x;
                    const double ymx1 = sod * sinP - tau * cosP - y;
                    const double ymx2 = -z;

                    const double L = ymx0 * cosP + ymx1 * sinP;
                    if (L <= 1e-4) continue;
                    const double LInv = 1.0 / L;

                    const double uNoTilt = -(-ymx0 * sinP + ymx1 * cosP) * LInv;
                    const double vNoTilt = -ymx2 * LInv;
                    const double uPhi = cosTilt * uNoTilt + sinTilt * vNoTilt;
                    const double vPhi = -sinTilt * uNoTilt + cosTilt * vNoTilt;

                    const double uInd = (uPhi - u0) * invTu;
                    const double vInd = (vPhi - v0) * invTv;
                    if (uInd < -0.5 || uInd > static_cast<double>(numCols) - 0.5 ||
                        vInd < -0.5 || vInd > static_cast<double>(numRows) - 0.5) {
                        continue; // NEVER `break;`!
                    }

                    const float *aProj = filteredProj + static_cast<std::size_t>(iphi) * viewStride;
                    const float samp = sampleProjBilinearZeroBorder(aProj, numRows, numCols, uInd, vInd);
                    const double w = scalars * std::sqrt(1.0 + uPhi * uPhi + vPhi * vPhi) * LInv * LInv;
                    acc += static_cast<double>(samp) * w;
                }
                rowOut[ix] = static_cast<float>(acc);
            }
        }
    };

    if (nThreads <= 1) {
        worker(0);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<std::size_t>(nThreads));
        for (int t = 0; t < nThreads; ++t) pool.emplace_back(worker, t);
        for (auto &th : pool) th.join();
    }
    return true;
}

} // namespace ct::recon::detail
