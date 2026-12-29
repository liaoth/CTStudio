#pragma once

#include "processing/recon/ReconTypes.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace ct::recon {

// Shortest signed circular angular difference (measuredDeg - plannedDeg) wrapped to (-180, +180] deg.
inline double shortestCircularAngleDiffDeg(double measuredDeg, double plannedDeg) noexcept {
    double diff = std::fmod(measuredDeg - plannedDeg, 360.0);
    if (diff > 180.0) diff -= 360.0;
    if (diff <= -180.0) diff += 360.0;
    return diff;
}

// Aligns plannedStartDeg by an integer multiple of 360 deg to the nearest full-turn equivalent
// of firstMeasuredDeg, keeping all subsequent unfolded angles relative to that aligned turn.
inline double alignStartAngleToFirstMeasuredTurnDeg(double plannedStartDeg, double firstMeasuredDeg) noexcept {
    const double turns = std::round((firstMeasuredDeg - plannedStartDeg) / 360.0);
    return plannedStartDeg + turns * 360.0;
}

// Robustly determines closed-360 endpoint sampling (theta[N-1] == theta[0] +- 360 deg) vs
// open-360 sampling (theta[N-1] == theta[0] +- (360 - step)) using full-scan unwrapped span
// and robust mean step rather than a single adjacent step (immune to tiny single-frame jitter).
inline bool isClosed360SeamFromAngles(int nPlanned,
                                      double plannedSpanDeg,
                                      double firstAngleDeg,
                                      double lastAvailableAngleDeg,
                                      int lastAvailableIndex1Based) noexcept {
    if (nPlanned < 3 || std::abs(std::abs(plannedSpanDeg) - 360.0) > 0.5 || lastAvailableIndex1Based < 2) {
        return false;
    }
    const double spanSoFar = std::abs(lastAvailableAngleDeg - firstAngleDeg);
    if (!std::isfinite(spanSoFar) || spanSoFar <= 1e-6) return false;
    const double meanStep = spanSoFar / static_cast<double>(lastAvailableIndex1Based - 1);
    if (lastAvailableIndex1Based >= nPlanned) {
        const double errClosed = std::abs(spanSoFar - 360.0);
        const double errOpen = std::abs(spanSoFar - (360.0 - meanStep));
        return errClosed < errOpen;
    }
    const double errClosed = std::abs(meanStep * static_cast<double>(nPlanned - 1) - 360.0);
    const double errOpen = std::abs(meanStep * static_cast<double>(nPlanned) - 360.0);
    return errClosed < errOpen;
}

struct HelicalBackprojectGridMapping {
    bool ccw = false;
    double bpYMinMm = 0.0;
    double bpYMaxMm = 0.0;

    double mapAngleRad(double cumulativeAngleDeg) const noexcept {
        constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
        return (ccw ? -cumulativeAngleDeg : cumulativeAngleDeg) * kDegToRad;
    }
};

// Computes grid-anchored backprojection Y bounds for helical Katsevich reconstruction.
// ReconRoiBox::ny() rounds height/voxel to an even integer anchored at yMinMm, so the actual
// sampled Y grid spans [yMinMm, yMinMm + ny * voxelSizeMm] (not [yMinMm, yMaxMm]). Under CCW
// detector mirroring, mirroring Y around 0 maps [yMinMm, yMinMm + ny * voxelSizeMm] to
// [-(yMinMm + ny * voxelSizeMm), -yMinMm], ensuring flipVolumeRowsY lands every row iy at
// exact physical coordinate yMinMm + (iy + 0.5) * voxelSizeMm with zero 1-row rounding shift.
inline HelicalBackprojectGridMapping makeHelicalBackprojectGridMapping(
    RotationDirection rotationDir,
    const ReconRoiBox &roi,
    int ny,
    double voxelSizeMm) noexcept {
    HelicalBackprojectGridMapping m;
    m.ccw = (rotationDir == RotationDirection::CounterClockwise);
    const double actualYMaxMm = roi.yMinMm + static_cast<double>(std::max(1, ny)) * voxelSizeMm;
    m.bpYMinMm = m.ccw ? -actualYMaxMm : roi.yMinMm;
    m.bpYMaxMm = m.ccw ? -roi.yMinMm : actualYMaxMm;
    return m;
}

// Reverses Y rows (iy <-> ny - 1 - iy) of an (nz x ny x nx) float volume in place,
// restoring object-space +Y orientation after Katsevich CCW detector-mirror backprojection.
inline void flipVolumeRowsY(float *volume, int nx, int ny, int nz) noexcept {
    if (!volume || nx <= 0 || ny <= 1 || nz <= 0) return;
    const std::size_t rowElems = static_cast<std::size_t>(nx);
    const std::size_t sliceElems = rowElems * static_cast<std::size_t>(ny);
    for (int iz = 0; iz < nz; ++iz) {
        float *slice = volume + static_cast<std::size_t>(iz) * sliceElems;
        for (int iy = 0; iy < ny / 2; ++iy) {
            float *rTop = slice + static_cast<std::size_t>(iy) * rowElems;
            float *rBot = slice + static_cast<std::size_t>(ny - 1 - iy) * rowElems;
            std::swap_ranges(rTop, rTop + rowElems, rBot);
        }
    }
}

} // namespace ct::recon
