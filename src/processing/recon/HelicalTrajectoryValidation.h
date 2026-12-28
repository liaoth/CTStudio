#pragma once

#include "processing/recon/ReconSessionTypes.h"

#include <QString>
#include <QStringList>

#include <vector>

namespace ct::recon {

struct HelicalMeasuredSample {
    int projectionIndex1Based = 0;
    double objectZMm = 0.0;
    double cumulativeAngleDeg = 0.0;
};

struct HelicalTrajectoryCheckInput {
    HelicalDualAxisPlan plan;
    RotationDirection rotationDir = RotationDirection::Clockwise;
    int plannedProjectionCount = 0;
    int projsPerTurn = 0;
    double plannedAngularSpanDeg = 0.0;
    double szDzSyncToleranceMm = 0.0;
    double maxAllowedAngularGapDeg = 0.0;
    double angleDeviationToleranceDeg = 0.0;
    double helicalLeadInMarginMm = 0.0;
    double zConeMinMm = 0.0;
    double zConeMaxMm = 0.0;
    double roiZMinMm = 0.0;
    double roiZMaxMm = 0.0;
};

struct HelicalTrajectoryCheckResult {
    bool ok = false;
    double plannedZMinMm = 0.0;
    double plannedZMaxMm = 0.0;
    double measuredZMinMm = 0.0;
    double measuredZMaxMm = 0.0;
    double validPiZMinMm = 0.0;
    double validPiZMaxMm = 0.0;
    double measuredEffectiveAngularSpanDeg = 0.0;
    bool hasPositivePiInterval = false;
    int roiIntersectingFrames = 0;
    QString blockReason;
    QStringList issues;
};

// Pure chronological validation of measured helical object-Z samples against planned pitch/direction,
// unfolded angular progression, PI-complete axial window, and per-frame ray-cone ROI intersection.
// Never inspects image pixels (legitimate air scans and partial-overlap ROIs pass cleanly).
HelicalTrajectoryCheckResult validateMeasuredHelicalTrajectory(
    const HelicalTrajectoryCheckInput &input,
    const std::vector<HelicalMeasuredSample> &samples);

// Reverses the Y rows (iy <-> ny - 1 - iy) of an (nz x ny x nx) float volume in place,
// restoring object-space +Y orientation after Katsevich CCW detector-mirror backprojection.
void flipVolumeRowsY(float *volume, int nx, int ny, int nz) noexcept;

} // namespace ct::recon
