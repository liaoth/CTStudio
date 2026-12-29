#pragma once

// High-accuracy multi-Z vertical optical center (vCenterPx) calibrator working across ALL projection
// formats (.rvct / TIFF / RAW / JSON / PCA) and ALL 3D CT modalities (Cone-Beam CBCT, Helical Katsevich,
// Multi-Row Fan-Beam, Laminography CL). ZERO QWidget and ZERO LEAP header dependencies.

#include "processing/recon/ReconTypes.h"

#include <QString>

#include <atomic>
#include <vector>

namespace ct::recon {

struct VCenterSearchOptions {
    bool allowProjectionSeed = true;
    bool fullResolutionFinePass = true; // Full 1x resolution multi-Z fine pass (~+-2 px accuracy)
    double maxHalfRangePx = 320.0;      // Clamped to 0.35 * detRows for arbitrary asymmetric crops
    int coarseStepPx = 24;
    int midStepPx = 8;
    double fineStepPx = 2.0;            // Auto-scaled down on small detectors (<256 rows)
};

struct VCenterSearchResult {
    bool ok = false;
    bool applied = false;          // True when calibration passed identifiability guard and updated/confirmed vCenterPx
    double priorVCenterPx = 0.0;
    double projSeedVCenterPx = 0.0;
    double bestVCenterPx = 0.0;
    double coarseUCorUsedPx = 0.0; // Horizontal COR used internally during vertical calibration
    double zLowMm = 0.0;
    double zHighMm = 0.0;
    double bestScore = 0.0;
    double priorScore = 0.0;
    double relativeGain = 0.0;
    double elapsedSec = 0.0;
    QString summary;
    QString errorText;
};

// Runs high-accuracy 2-opposing-Z vertical optical center calibration:
//   1) Samples sparse opposite-angle views to check global horizontal CoM (immune to large horizontal
//      crops), locate the object's real vertical extent [zLow, zHigh], and compute a fast central-ray
//      0/180 symmetry seed (CBCT / multi-row Fan).
//   2) Evaluates combined normalized scale-invariant sharpness across TWO opposing off-midplane Z planes
//      (keeping physical object planes locked via zAdj = zBase + (vBase - vCand) * isoZ) through
//      Coarse -> Mid -> Full-1x-Resolution Fine sweeps + parabolic sub-pixel refinement.
//   3) Applies a flatness/identifiability guard so featureless vertically uniform cylinders cleanly
//      retain their header/midpoint prior rather than drifting on noise.
VCenterSearchResult calibrateVerticalCenter(
    const IReconBackend &backend,
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    const VCenterSearchOptions &opts,
    HardwareProfile profile,
    const std::atomic<bool> *cancelFlag = nullptr,
    const ProgressCallback &progressCb = nullptr);

// Translates a ROI Z box & preview Z height when vCenterPx changes so the user's selected physical
// object region remains locked to the exact same detector rows.
inline double vCenterDeltaZMm(const ReconGeometry &geom, double oldVCenterPx, double newVCenterPx) noexcept {
    const double mag = std::max(1e-6, geom.magnification());
    const double isoZ = geom.pixelHeightMm / mag;
    return (oldVCenterPx - newVCenterPx) * isoZ;
}

namespace detail {

struct VCenterProjectionPreScan {
    bool valid = false;
    double coarseUCorPx = 0.0;
    bool hasCoarseUCor = false;
    double projSeedVCenterPx = 0.0;
    bool hasProjSeedV = false;
    double activeRowLo = 0.0;
    double activeRowHi = 0.0;
    bool hasActiveRows = false;
};

double computeVCenterSafeFovRadiusMm(const ReconGeometry &geom, const ReconRoiBox &roi);

double computeVCenterSliceSharpness(const std::vector<float> &pix,
                                    int w,
                                    int h,
                                    double xMinMm,
                                    double yMinMm,
                                    double voxMm,
                                    double safeRadiusMm);

VCenterProjectionPreScan runVCenterSparseProjectionPreScan(
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    HardwareProfile profile,
    const std::atomic<bool> *cancelFlag);

std::vector<double> combineNormalizedVCenterProbeScores(const std::vector<double> &sLow,
                                                        const std::vector<double> &sHigh,
                                                        bool useTwoProbes);

double refineVCenterParabolicPeak(const std::vector<double> &xs,
                                  const std::vector<double> &ys,
                                  std::size_t bestIdx);

} // namespace detail

} // namespace ct::recon
