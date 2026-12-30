#pragma once

// Widget-free domain types for native C++/CUDA helical Katsevich CT reconstruction.
// Strictly Qt6::Core only (NO QWidget / QtWidgets includes).

#include <QString>
#include <QStringList>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

namespace ct::helical {

enum class ProjectionFormat {
    Auto = 0,
    RvctFloat32,
    TiffUInt16,
    TiffFloat32,
    RawBinary,
};

enum class RawProjectionPixelType {
    UInt8 = 0,
    UInt16 = 1,
    Int16 = 2,
    UInt32 = 3,
    Int32 = 4,
    Float32 = 5,
};

inline int rawPixelByteSize(RawProjectionPixelType t) noexcept {
    switch (t) {
        case RawProjectionPixelType::UInt8: return 1;
        case RawProjectionPixelType::UInt16:
        case RawProjectionPixelType::Int16: return 2;
        case RawProjectionPixelType::UInt32:
        case RawProjectionPixelType::Int32:
        case RawProjectionPixelType::Float32: return 4;
    }
    return 4;
}

inline QString rawPixelTypeName(RawProjectionPixelType t) {
    switch (t) {
        case RawProjectionPixelType::UInt8: return QStringLiteral("UInt8");
        case RawProjectionPixelType::UInt16: return QStringLiteral("UInt16");
        case RawProjectionPixelType::Int16: return QStringLiteral("Int16");
        case RawProjectionPixelType::UInt32: return QStringLiteral("UInt32");
        case RawProjectionPixelType::Int32: return QStringLiteral("Int32");
        case RawProjectionPixelType::Float32: return QStringLiteral("Float32");
    }
    return QStringLiteral("Float32");
}

enum class RotationDirection {
    Clockwise = 0,        // Object CW / Source CCW (standard)
    CounterClockwise = 1, // Object CCW / Source CW
};

enum class HelicalDirection {
    Upward = 0,   // Stage moves up / source z increases with frame index
    Downward = 1, // Stage moves down / source z decreases with frame index
};

enum class AirFieldMode {
    AutoPureAirPlane = 0, // Auto-detect pure-air frames and fit smooth 2D plane
    CustomFrameRange = 1, // Fit/average specified frame range [airFrameStart, airFrameEnd]
    ExternalFile = 2,     // Load flat-field image from external file
    FixedScalar = 3,      // Constant I0 value
};

enum class HardwareProfile {
    AutoMaximize = 0, // Maximize GPU VRAM + multi-thread I/O safely
    Balanced = 1,     // Moderate VRAM/CPU usage leaving desktop headroom
    SafeLowVram = 2,  // Conservative small slabs for tight VRAM GPUs
    CpuOnly = 3,      // Force multi-threaded CPU reference engine
};

enum class OutputBitDepth {
    UInt16 = 0,
    Float32 = 1,
};

struct FrameLinearMapping {
    bool mapped = false;
    double slope = 1.0;
    double intercept = 0.0;
};

struct HelicalGeometryParams {
    double sodMm = 237.9147;
    double sddMm = 907.2879;
    double pixelSizeMm = 0.139;
    double voxelSizeMm = 0.03644945;
    double pitchMmPerTurn = 85.0;
    double turns = 5.0;
    int projsPerTurn = 1440;
    int totalFrames = 7200;
    int detRows = 3031;
    int detCols = 2023;
    double uCorPx = 1011.0; // Rotation axis column in detector pixel coordinates
    double vCenterPx = -1.0; // Vertical optical center row (<0 defaults to 0.5*(detRows-1))
    RotationDirection rotationDir = RotationDirection::Clockwise;
    HelicalDirection helicalDir = HelicalDirection::Upward;
    bool verticalFlip = true; // True when image row 0 is +Z (top)

    // Katsevich filtering options (full pykatsevich parity + fixes)
    int rebinRows = 1024;
    double tdSmooth = 0.008;

    // Air / flat-field normalization
    AirFieldMode airMode = AirFieldMode::AutoPureAirPlane;
    int airFrameStart = 7195;
    int airFrameEnd = 7199;
    QString airExternalPath;
    double airFixedValue = 16000.0;
    bool perViewAirDriftNorm = true;
    int airBorderWidthPx = 40;

    // Raw binary override (when ProjectionFormat::RawBinary or forceRawBinary)
    int rawHeaderBytes = 256;
    RawProjectionPixelType rawPixelType = RawProjectionPixelType::Float32;
    bool rawBigEndian = false;
    bool forceRawBinary = false;

    // Optional projection-domain artifact preprocessing (shared with unified Studio)
    bool ringRemovalEnabled = false;
    double ringRemovalStrength = 0.65;
    int ringRemovalRadiusPx = 11;
    bool bhcEnabled = false;
    double bhcPolyCoeffs[3] = {1.0, 0.0, 0.0};
    // Optional pre-2622e4f3 disabled-BHC coefficient tuple used ONLY by verifyResumeCompatibility
    // when bhcEnabled == false to recognize mathematically equivalent legacy V4 metadata.
    bool hasLegacyDisabledBhcPolyCoeffs = false;
    double legacyDisabledBhcPolyCoeffs[3] = {1.0, 0.0, 0.0};

    double magnification() const noexcept {
        return sodMm > 1e-9 ? (sddMm / sodMm) : 1.0;
    }
    double dzPerFrameMm() const noexcept {
        return projsPerTurn > 0 ? (pitchMmPerTurn / static_cast<double>(projsPerTurn)) : 0.0;
    }
    double effectiveVCenterPx() const noexcept {
        if (vCenterPx >= 0.0 && vCenterPx < static_cast<double>(std::max(1, detRows))) return vCenterPx;
        return 0.5 * static_cast<double>(std::max(1, detRows) - 1);
    }
};

// Shared asymmetric vertical crop -> vCenterPx resolver for .rvct / metadata headers.
inline bool resolveVerticalCenterFromCrop(int detRows,
                                          bool verticalFlip,
                                          double cropTopPx,
                                          double cropBottomPx,
                                          int fullRows,
                                          double fullCenterY,
                                          double topHalfMm,
                                          double botHalfMm,
                                          double voxelMm,
                                          double *outVCenterPx) {
    if (!outVCenterPx || detRows <= 0) return false;
    double rawCy = -1.0;
    if (fullRows >= detRows && fullRows <= 65536 &&
        std::isfinite(cropTopPx) && std::isfinite(cropBottomPx) &&
        cropTopPx >= 0.0 && cropBottomPx >= 0.0 &&
        std::abs(cropTopPx + cropBottomPx + static_cast<double>(detRows) - static_cast<double>(fullRows)) <= 1.5 &&
        std::isfinite(fullCenterY) && fullCenterY > 0.5 && fullCenterY < static_cast<double>(fullRows)) {
        const double cand = (fullCenterY - 0.5) - cropTopPx;
        if (cand >= 0.0 && cand <= static_cast<double>(detRows - 1)) rawCy = cand;
    }
    if (rawCy < 0.0 && voxelMm > 1e-5 &&
        std::isfinite(topHalfMm) && std::isfinite(botHalfMm) && topHalfMm > 0.0 && botHalfMm > 0.0) {
        const double topPx = topHalfMm / voxelMm;
        const double botPx = botHalfMm / voxelMm;
        if (std::abs((topPx + botPx) - static_cast<double>(detRows)) <= 1.5) {
            const double cand = topPx - 0.5;
            if (cand >= 0.0 && cand <= static_cast<double>(detRows - 1)) rawCy = cand;
        }
    }
    if (rawCy < 0.0) return false;
    *outVCenterPx = verticalFlip ? (static_cast<double>(detRows - 1) - rawCy) : rawCy;
    return true;
}

struct HelicalRoiBox {
    double xMinMm = -34.0;
    double xMaxMm = 34.0;
    double yMinMm = -34.0;
    double yMaxMm = 34.0;
    double zMinMm = -188.3;
    double zMaxMm = 189.6;

    double widthMm() const noexcept { return xMaxMm - xMinMm; }
    double heightMm() const noexcept { return yMaxMm - yMinMm; }
    double depthMm() const noexcept { return zMaxMm - zMinMm; }
    double centerXMm() const noexcept { return 0.5 * (xMinMm + xMaxMm); }
    double centerYMm() const noexcept { return 0.5 * (yMinMm + yMaxMm); }
    double centerZMm() const noexcept { return 0.5 * (zMinMm + zMaxMm); }

    int nx(double voxMm) const noexcept {
        if (voxMm <= 1e-9 || widthMm() <= 0.0) return 0;
        int n = static_cast<int>(widthMm() / voxMm + 0.5);
        if (n % 2 == 1) ++n;
        return n > 0 ? n : 2;
    }
    int ny(double voxMm) const noexcept {
        if (voxMm <= 1e-9 || heightMm() <= 0.0) return 0;
        int n = static_cast<int>(heightMm() / voxMm + 0.5);
        if (n % 2 == 1) ++n;
        return n > 0 ? n : 2;
    }
    int nz(double voxMm) const noexcept {
        if (voxMm <= 1e-9 || depthMm() <= 0.0) return 1;
        int n = static_cast<int>(depthMm() / voxMm + 0.5);
        return n > 0 ? n : 1;
    }
};

struct HelicalExportOptions {
    QString outputDir;
    OutputBitDepth bitDepth = OutputBitDepth::UInt16;
    bool autoEstimateWindow = true;
    float floatMin = 0.0f;
    float floatMax = 0.045f;
    bool skipExistingSlabs = true;
    bool writeMetadataJson = true;
    QString filePrefix = QStringLiteral("slice_");
};

struct GpuDeviceInfo {
    int deviceId = 0;
    QString name;
    int ccMajor = 0;
    int ccMinor = 0;
    std::uint64_t totalVramBytes = 0;
    std::uint64_t freeVramBytes = 0;
};

struct HardwareCaps {
    bool cudaCompiled = false;
    std::vector<GpuDeviceInfo> gpus;
    std::uint64_t totalRamBytes = 0;
    std::uint64_t freeRamBytes = 0;
    int logicalCpuCores = 4;
};

struct HardwareSchedule {
    HardwareProfile profile = HardwareProfile::AutoMaximize;
    bool useGpu = false;
    std::vector<int> activeGpuIds;
    int slabNz = 64;
    int ioReaderThreads = 2;
    int tiffWriterThreads = 4;
    int cpuWorkerThreads = 4;
    int prefetchQueueDepth = 3;
    bool asyncDoubleBufferWrite = false;
    std::uint64_t batchProjCacheBudgetBytes = 0;
    std::uint64_t estimatedVramPerGpuBytes = 0;
    std::uint64_t estimatedHostRamBytes = 0;
    bool memoryInsufficient = false;
    QString memoryWarning;
    QString summaryText;
};

struct HardwareOverrides {
    bool overrideSlabNz = false;
    int slabNz = 128;
    bool overrideReaderThreads = false;
    int readerThreads = 2;
    bool overrideWriterThreads = false;
    int writerThreads = 4;
    bool overrideCpuThreads = false;
    int cpuThreads = 8;
};

struct DatasetScanInfo {
    bool valid = false;
    bool hasMetadataFile = false;
    QString directory;
    QString cacheIdentityToken; // Optional archive identity + load-generation token isolating preview cache
    ProjectionFormat format = ProjectionFormat::Auto;
    QStringList framePaths;
    std::vector<FrameLinearMapping> frameMappings; // Empty if identity
    HelicalGeometryParams detectedParams;
    HelicalRoiBox suggestedRoi;
    QString metadataSourceSummary;
    QString warningText;
    QString errorText;
};

// Orthogonal 4-angle scout contract (shared by Helical, CBCT, Fan, and CL):
//   - front0Deg / back180Deg ALWAYS project onto horizontal = +Y (mm), vertical = +Z (mm) (left Y-Z canvas).
//   - side90Deg / side270Deg ALWAYS project onto horizontal = +X (mm), vertical = +Z (mm) (right X-Z canvas).
// WARNING (LEAP coordinate convention): LEAP parameters::set_angles() subtracts 90 deg from input degrees
// (phi_internal = phi_deg - 90 deg) for CONE and FAN geometries, so phi_deg=0/180 maps to +/-X and
// phi_deg=90/270 maps to +/-Y (opposite of Katsevich and LEAP MODULAR/CL). Always use the explicit
// effectiveShiftSign*() helpers rather than deriving signs solely from rotationCcw!
struct OrthogonalScoutResult {
    bool ok = false;
    int width = 0;
    int height = 0;
    std::vector<float> front0Deg;   // (height x width) primary Y-Z view (+Y vs +Z)
    std::vector<float> back180Deg;  // (height x width) opposite mirrored Y-Z view (+Y vs +Z; empty if unavailable)
    std::vector<float> side90Deg;   // (height x width) primary X-Z view (+X vs +Z)
    std::vector<float> side270Deg;  // (height x width) opposite mirrored X-Z view (+X vs +Z; empty if unavailable)
    double uMinMm = 0.0;
    double uMaxMm = 0.0;
    double zMinMm = 0.0;
    double zMaxMm = 0.0;
    double validZMinMm = 0.0; // Helical PI-complete valid Z lower bound
    double validZMaxMm = 0.0; // Helical PI-complete valid Z upper bound
    double mmPerPxU = 0.0;
    double mmPerPxZ = 0.0;
    double baseCorPx = 0.0;
    double isoMmPerDetPx = 0.0;
    bool rotationCcw = false;
    // Explicit live-COR horizontal shift signs (+1 = unmirrored raw col, -1 = mirrored raw col; 0 = legacy rotationCcw fallback)
    double shiftSignFront = 0.0;
    double shiftSignBack = 0.0;
    double shiftSignSidePrimary = 0.0;
    double shiftSignSideOpposite = 0.0;
    // Actual world angles (deg) displayed in the Y-Z (front) and X-Z (side) canvases
    int frontPrimaryAngleDeg = 0;
    int frontOppositeAngleDeg = 180;
    int sidePrimaryAngleDeg = 90;
    int sideOppositeAngleDeg = 270;
    QString errorText;

    double effectiveShiftSignFront() const noexcept {
        return (shiftSignFront != 0.0) ? shiftSignFront : (rotationCcw ? -1.0 : +1.0);
    }
    double effectiveShiftSignBack() const noexcept {
        return (shiftSignBack != 0.0) ? shiftSignBack : -effectiveShiftSignFront();
    }
    double effectiveShiftSignSidePrimary() const noexcept {
        return (shiftSignSidePrimary != 0.0) ? shiftSignSidePrimary : (rotationCcw ? +1.0 : -1.0);
    }
    double effectiveShiftSignSideOpposite() const noexcept {
        return (shiftSignSideOpposite != 0.0) ? shiftSignSideOpposite : -effectiveShiftSignSidePrimary();
    }
};

struct ReconSliceResult {
    bool ok = false;
    int width = 0;
    int height = 0;
    double zMm = 0.0;
    double uCorPx = 0.0;
    std::vector<float> pixels; // row-major (height x width)
    float minVal = 0.0f;
    float maxVal = 0.0f;
    float p01Val = 0.0f;
    float p995Val = 0.0f;
    double elapsedSec = 0.0;
    QString backendUsed;
    QString errorText;
};

struct CorCandidate {
    double uCorPx = 0.0;
    double sharpnessScore = 0.0;
    double tvScore = 0.0;
    double combinedScore = 0.0;
    int thumbWidth = 0;
    int thumbHeight = 0;
    std::vector<float> thumbPixels; // Cropped/downsampled preview tile
    int sliceWidth = 0;
    int sliceHeight = 0;
    double voxelSizeMm = 0.0;
    std::vector<float> slicePixels; // Full sweep-resolution slice for instant zoomable inspection
};

struct CorSearchOptions {
    double zMm = 0.0;
    bool useProjectionCoarseInit = true;
    double manualCenterPx = 1011.0;
    double coarseHalfRangePx = 28.0;
    double coarseStepPx = 4.0;
    double fineHalfRangePx = 3.0;
    double fineStepPx = 0.5;
    int previewBinFactor = 2; // 2x binned fast sweep, 1 = full res
};

struct CorSearchResult {
    bool ok = false;
    double coarseProjCorPx = 0.0;
    double bestCorPx = 0.0;
    std::vector<CorCandidate> fineCandidates;
    double elapsedSec = 0.0;
    QString summary;
    QString errorText;
};

struct ReconProgress {
    int completedSlabs = 0;
    int totalSlabs = 0;
    int completedSlices = 0;
    int totalSlices = 0;
    int currentView = 0;
    int slabViews = 0;
    double msPerView = 0.0;
    double elapsedSec = 0.0;
    double etaSec = 0.0;
    std::uint64_t liveFreeVramBytes = 0;
    std::uint64_t liveFreeRamBytes = 0;
    QString stageText;
};

struct BatchCommittedSliceDigest {
    qint64 byteSize = -1;
    QString sha256;
};

// Authoritative in-memory proof populated by the reconstruction backend (LeapReconBatch /
// HelicalEngine) during execution. Prevents replacing staged files during progress callbacks
// from hijacking the validation baseline.
struct ReconBatchExecutionProof {
    bool valid = false;
    QString sourceDirectory;
    QString jobSignature;
    QString projectionContentDigest;
    QString runGeneration;
    int autoWindowVerificationVersion = 0;
    int sliceWidth = 0;
    int sliceHeight = 0;
    int totalSlices = 0;
    int bitDepth = 16;
    std::map<int, BatchCommittedSliceDigest> committedSlices;
    std::vector<int> skippedSliceIndices;
    std::vector<int> recomputedSliceIndices;
};

struct ReconBatchResult {
    bool ok = false;
    bool canceled = false;
    int slicesWritten = 0;
    int slicesSkipped = 0;
    int totalSlices = 0;
    float usedFloatMin = 0.0f;
    float usedFloatMax = 0.045f;
    double elapsedSec = 0.0;
    QString outputDir;
    QString metadataJsonPath;
    QString backendUsed;
    QString errorText;
    ReconBatchExecutionProof executionProof;
};

using ProgressCallback = std::function<void(const ReconProgress &)>;

} // namespace ct::helical
