#pragma once

#include "AcquisitionErrors.h"
#include "DeviceTypes.h"
#include "MotionTypes.h"

#include <cstdint>
#include <filesystem>
#include <optional>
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

enum class CtScanPattern {
    StandardCircular,
    OffsetDetector,
    MultiSegment,
    Helical,
    MultiExposure,
    CustomAngles,
    TxOffset
};

inline const char *toString(CtScanPattern p) noexcept {
    switch (p) {
    case CtScanPattern::StandardCircular: return "StandardCircular";
    case CtScanPattern::OffsetDetector: return "OffsetDetector";
    case CtScanPattern::MultiSegment: return "MultiSegment";
    case CtScanPattern::Helical: return "Helical";
    case CtScanPattern::MultiExposure: return "MultiExposure";
    case CtScanPattern::TxOffset: return "TxOffset";
    case CtScanPattern::CustomAngles: return "CustomAngles";
    }
    return "StandardCircular";
}

// Per-recipe ROI cropping applied uniformly to ALL area scans (AreaPreview,
// AreaDR, AreaStepCT, AreaContinuousCT) to discard air margins before saving
// while updating DetectorImageMap / ScanGeometry principal-point offsets.
struct AreaScanRoi {
    bool enabled = false;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    bool operator==(const AreaScanRoi &) const = default;

    bool isValid() const noexcept {
        return enabled && x >= 0 && y >= 0 && width > 0 && height > 0;
    }

    bool fitsIn(int fullW, int fullH) const noexcept {
        return isValid() && fullW > 0 && fullH > 0 &&
               x <= fullW - width && y <= fullH - height;
    }
};

struct PreScanAxisTarget {
    AxisId axis = AxisId::TX;
    double targetPos = 0.0;
    double speed = 5.0;

    bool operator==(const PreScanAxisTarget &) const = default;
};

// Optional pre-scan axis positioning:
// - enabled == false (default): scan directly at current stage position.
// - enabled == true: safely move configured axes to targetPos before emission.
struct PreScanPositioning {
    bool enabled = false;
    std::vector<PreScanAxisTarget> axisTargets;

    bool operator==(const PreScanPositioning &) const = default;
};

struct AreaTrajectory {
    // Signed lift per completed revolution; independent of TR sense.
    double pitchMm = 0.0;
    double liftSpeedMmPerSec = 0.5;
    double txOffsetMm = 0.0;
    static constexpr double txCenterMm = -201.53;
    bool operator==(const AreaTrajectory &) const = default;
};
// Optional, mode-specific diagnostic timing. Absence preserves legacy encoder CT.
// Deployment evidence, never inferred from a scan recipe or a simulator.
struct FlightCalibration {
    std::string detectorSerial;
    int modeId = -1;
    double rateHz = 0;
    std::int64_t latencyNs = -1, maxGapNs = 0;
};

struct ContinuousTiming {
    std::int64_t latencyNs, maxGapNs;
    double angleToleranceDeg, liftToleranceMm;
    bool operator==(const ContinuousTiming &) const = default;
};

struct ScanRecipe {
    AreaTrajectory trajectory;
    std::string recipeId = "recipe-default";
    std::uint32_t recipeVersion = 0;
    std::string approvedBy;
    std::string name = "默认采集配方";
    PairId pair = PairId::P300_AREA;
    ScanKind kind = ScanKind::AreaDR;
    CtScanPattern scanPattern = CtScanPattern::StandardCircular;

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

    // Universal area-scan ROI (applies to AreaPreview/AreaDR/AreaStepCT/AreaContinuousCT)
    AreaScanRoi areaRoi;

    // Optional automated pre-scan stage positioning (for multi-station / batch queues)
    PreScanPositioning prePositioning;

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
    std::optional<ContinuousTiming> freeRunningTiming;
    std::vector<double> explicitAnglesDeg; // Empty = uniform start + i * span / N

    // Multi-slice Line CT parameters
    std::vector<double> slicePositionsMm = {50.0};
    std::uint32_t linesPerAngle = 1;

    // Template library metadata (non-behavioral)
    std::string templateCategory;
    std::string notes;

    // Output
    std::filesystem::path projectRoot;
};

struct RecipeTemplateRecord {
    std::string templateId;
    std::string name;
    std::string category;
    std::string notes;
    ScanRecipe recipe;
    std::int64_t updatedAtMs = 0;
};

enum class ScanQueueItemStatus {
    Pending,
    Running,
    Completed,
    Failed,
    Skipped,
    Canceled
};

inline const char *toString(ScanQueueItemStatus s) noexcept {
    switch (s) {
    case ScanQueueItemStatus::Pending: return "Pending";
    case ScanQueueItemStatus::Running: return "Running";
    case ScanQueueItemStatus::Completed: return "Completed";
    case ScanQueueItemStatus::Failed: return "Failed";
    case ScanQueueItemStatus::Skipped: return "Skipped";
    case ScanQueueItemStatus::Canceled: return "Canceled";
    }
    return "Pending";
}

struct ScanQueueItem {
    std::string queueId;
    int position = 0;
    std::string stationLabel;
    ScanRecipe recipe;
    ScanQueueItemStatus status = ScanQueueItemStatus::Pending;
    std::string runId;
    std::int64_t createdAtMs = 0;
    std::int64_t updatedAtMs = 0;
};

struct RunIndexFilter {
    std::optional<PairId> pair;
    std::optional<ScanKind> kind;
    std::optional<RunState> state;
    std::string searchText;
    int limit = 200;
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
    std::string recipeId;
    std::uint32_t recipeVersion = 0;
};

} // namespace ct::acq
