#pragma once

#include "AcquisitionErrors.h"
#include "DeviceTypes.h"
#include "MotionTypes.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ct::acq {

// ---------------------------------------------------------------------------
// Section 8 & 10: Geometry, Calibration, PairProfile, ScanRecipe, RunSummary
// ---------------------------------------------------------------------------

struct GeometryConfig {
    bool operator==(const GeometryConfig &) const = default;
    std::string version = "geom-v1";
    PairId pair = PairId::P300_AREA;
    double sodMm = 200.0; // Source-to-Object Distance
    double sddMm = 800.0; // Source-to-Detector Distance
    double pixelPitchHorizMm = 0.150;
    double pixelPitchVertMm = 0.150;
    double centerOfRotationOffsetPx = 0.0;
    double detectorTiltDeg = 0.0;
    double detectorOffsetXMm = 0.0;
    bool calibratedAndVerified = true;
};

struct CalibrationRecord {
    bool operator==(const CalibrationRecord &) const = default;
    std::string version = "cal-v1";
    PairId pair = PairId::P300_AREA;
    std::string sourceSerial;
    std::string detectorSerial;
    int detectorModeId = 0;
    int binX = 1;
    int binY = 1;
    FocalSpot focalSpot = FocalSpot::Small;
    int filterSlot = 0;
    double collimatorHorizMm = 100.0;
    double collimatorVertMm = 100.0;
    double referenceKv = 120.0;
    double kvTolerance = 30.0;
    bool hasDarkReference = true;
    bool hasFlatReference = true;
    bool valid = true;
    std::string darkDigestSha256 = "sim-dark-sha256-0001";
    std::string flatDigestSha256 = "sim-flat-sha256-0001";
    SystemClock::time_point createdAt{};
};

struct PairProfile {
    bool operator==(const PairProfile &) const = default;
    PairId pair = PairId::P300_AREA;
    std::string profileVersion = "pair-v1";
    std::string expectedSourceSerial;
    std::string expectedDetectorSerial;
    double defaultKv = 120.0;
    double defaultMicroAmp = 150.0;
    FocalSpot focalSpot = FocalSpot::Small;
    int filterSlot = 1;
    double collimatorHorizMm = 100.0;
    double collimatorVertMm = 100.0;
    int detectorModeId = 0;
    double defaultRateHz = 10.0;
    double safeParkDxMm = 0.0;
    double activeBeamDxMm = 0.0;
    std::string geometryVersion = "geom-v1";
    std::string calibrationVersion = "cal-v1";
};

enum class ScanKind {
    AreaPreview,
    AreaDR,
    LineDR,
    AreaStepCT,
    AreaContinuousCT,
    LineCT
};

inline const char *toString(ScanKind k) noexcept {
    switch (k) {
    case ScanKind::AreaPreview: return "AreaPreview";
    case ScanKind::AreaDR: return "AreaDR";
    case ScanKind::LineDR: return "LineDR";
    case ScanKind::AreaStepCT: return "AreaStepCT";
    case ScanKind::AreaContinuousCT: return "AreaContinuousCT";
    case ScanKind::LineCT: return "LineCT";
    }
    return "Unknown";
}

struct ScanRecipe {
    std::string recipeId = "recipe-default";
    std::uint32_t recipeVersion = 0;
    std::string approvedBy;
    std::string name = "默认采集配方";
    PairId pair = PairId::P300_AREA;
    ScanKind kind = ScanKind::AreaDR;

    // Source parameters
    double tubeKv = 120.0;
    double tubeMicroAmp = 150.0;
    FocalSpot focalSpot = FocalSpot::Small;
    int filterSlot = 1;
    double collimatorHorizMm = 100.0;
    double collimatorVertMm = 100.0;

    // Detector parameters
    int detectorModeId = 0;
    double rateHz = 10.0;
    TriggerMode trigger = TriggerMode::FreeRunning;

    // Area DR parameters
    std::uint32_t frameCount = 1;
    std::uint32_t averageFrames = 1; // >1 generates derived averaged image
    bool savePreviewData = false;

    // Line DR parameters (SZ/DZ coordinated)
    SzDzLinkageTrajectory lineTrajectory;
    double objectSamplePitchMm = 0.2;
    bool stitchReverseDirection = false;

    // CT parameters (Step / Continuous / Line CT)
    double startAngleDeg = 0.0;
    double scanSpanDeg = 360.0;
    std::uint32_t projectionCount = 36;
    int rotationDirection = 1; // +1 or -1
    std::uint32_t framesPerProjection = 1;
    int settleTimeMs = 20;
    std::uint32_t discardFrames = 0; // Lag dummy frames discarded per step
    double detectorOffsetXMm = 0.0;
    bool keepXRayOnBetweenSteps = false; // Conservative false by default!
    double continuousAngularVelDegPerSec = 30.0;
    std::vector<double> explicitAnglesDeg; // Empty = uniform start + i * span / N

    // Multi-slice Line CT parameters
    std::vector<double> slicePositionsMm = {50.0};
    std::uint32_t linesPerAngle = 1;

    // Output
    std::filesystem::path projectRoot;
};

struct RunCounts {
    std::uint64_t plannedSamples = 0;
    std::optional<std::uint64_t> hardwareTriggers;
    std::uint64_t receivedSamples = 0;
    std::uint64_t persistedSamples = 0;
    std::uint64_t previewDroppedSamples = 0;
};

struct RunSummary {
    std::string runId;
    std::string recipeName;
    PairId pair = PairId::P300_AREA;
    ScanKind kind = ScanKind::AreaDR;
    RunState state = RunState::Draft;
    RunCounts counts;
    std::filesystem::path runDirectory;
    SystemClock::time_point startedAt{};
    SystemClock::time_point finishedAt{};
    std::string terminationReason;
    ErrorInfo terminalError;
};

} // namespace ct::acq
