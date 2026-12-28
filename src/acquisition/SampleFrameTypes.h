#pragma once

#include "AcquisitionErrors.h"
#include "DetectorImage.h"
#include "DeviceTypes.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ct::acq {

// ---------------------------------------------------------------------------
// Section 6.3: ImageFrame, LineBlock, Timing, and Sample Association
// ---------------------------------------------------------------------------

enum class PixelFormat { Mono16LittleEndian };

enum class TimestampOrigin {
    HostReceiptOnly,
    ControllerSynchronized,
    DeviceHardwareClock
};

struct DataIdentity {
    std::string runId;
    PairId pairId = PairId::P300_AREA;
    DetectorId detectorId = DetectorId::D4343;
    std::uint64_t acquisitionEpoch = 0;
    std::uint64_t sequence = 0; // 1-based within epoch
    std::optional<std::uint64_t> deviceHardwareSequence;
};

struct SampleTiming {
    std::optional<std::uint64_t> deviceClockTicks;
    SteadyClock::time_point hostMonotonic{};
    SystemClock::time_point hostUtc{};
    TimestampOrigin origin = TimestampOrigin::HostReceiptOnly;
    bool timeSynchronized = false;
    SteadyClock::time_point feedbackMonotonic{};
    SteadyClock::time_point dequeueMonotonic{};
};

enum class AssociationKind {
    StaticPosition,
    StepSettledEncoder,
    HardwareTriggerId,
    VerifiedEncoderSequence,
    BestEffortOrder
};

struct SampleAssociation {
    std::optional<std::uint64_t> triggerId;
    std::optional<double> actualAngleDeg;
    std::optional<double> actualSzMm;
    std::optional<double> actualDzMm;
    std::optional<double> actualTxMm;
    double exposureAngleSpanDeg = 0.0;
    AssociationKind kind = AssociationKind::StaticPosition;
    bool trusted = false;
};

struct AcquisitionContext {
    double actualKv = 0.0;
    double actualMicroAmp = 0.0;
    bool xrayReadyThroughout = true;
    FocalSpot focalSpot = FocalSpot::Small;
    int filterSlot = 0;
    double collimatorHorizMm = 0.0;
    double collimatorVertMm = 0.0;
    std::string geometryVersion;
    std::string calibrationVersion;
    std::string pairProfileVersion;
};

struct ImageFrame {
    DataIdentity identity;
    int width = 0;
    int height = 0;
    std::size_t strideBytes = 0;
    int validBits = 16;
    PixelFormat format = PixelFormat::Mono16LittleEndian;
    SampleTiming timing;
    SampleAssociation association;
    AcquisitionContext context;
    CorrectionState corrections;
    bool valid = true;
    std::shared_ptr<const std::vector<std::uint16_t>> pixels;
    bool recordingOverflowAfter = false;
    DetectorImageMap imageMap;
    // Transient full detector frame for the preview calibration worker only.
    std::shared_ptr<const std::vector<std::uint16_t>> previewSource;
};

struct AreaScanRoi;
ErrorInfo applyAreaRecipeRoi(ImageFrame &frame, const AreaScanRoi &roi);

struct LineSampleMeta {
    std::uint64_t lineSequence = 0;
    std::optional<std::uint64_t> triggerId;
    std::optional<double> actualSzMm;
    std::optional<double> actualDzMm;
    std::optional<double> actualAngleDeg;
    bool valid = true;
};

struct LineBlock {
    DataIdentity identity;
    std::uint64_t startLineSequence = 0; // 1-based line sequence
    int lineCount = 0;
    int channels = 0;
    int detectorRows = 1; // Preserve multi-row structure if > 1
    std::size_t strideBytes = 0;
    int validBits = 16;
    PixelFormat format = PixelFormat::Mono16LittleEndian;
    SampleTiming timing;
    AcquisitionContext context;
    CorrectionState corrections;
    bool valid = true;
    std::vector<LineSampleMeta> perLineAssociation;
    std::shared_ptr<const std::vector<std::uint16_t>> pixels;
};

} // namespace ct::acq
