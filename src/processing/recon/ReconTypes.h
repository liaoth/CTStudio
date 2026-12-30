#pragma once

// Widget-free unified CT reconstruction domain types & backend contracts.
// Strictly Qt6::Core / Qt6::Gui only (NO QWidget / QtWidgets, NO LEAP headers).

#include "processing/helical/HelicalTypes.h"
#include "processing/recon/ReconAcquisitionGeometry.h"

#include <QString>
#include <QStringList>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace ct::recon {

using ProjectionFormat = helical::ProjectionFormat;
using RawProjectionPixelType = helical::RawProjectionPixelType;
using RotationDirection = helical::RotationDirection;
using HelicalDirection = helical::HelicalDirection;
using AirFieldMode = helical::AirFieldMode;
using HardwareProfile = helical::HardwareProfile;
using OutputBitDepth = helical::OutputBitDepth;
using FrameLinearMapping = helical::FrameLinearMapping;
using GpuDeviceInfo = helical::GpuDeviceInfo;
using HardwareCaps = helical::HardwareCaps;
using HardwareSchedule = helical::HardwareSchedule;
using HardwareOverrides = helical::HardwareOverrides;
using OrthogonalScoutResult = helical::OrthogonalScoutResult;
using ReconSliceResult = helical::ReconSliceResult;
using CorCandidate = helical::CorCandidate;
using CorSearchOptions = helical::CorSearchOptions;
using CorSearchResult = helical::CorSearchResult;
using ReconProgress = helical::ReconProgress;
using ReconBatchResult = helical::ReconBatchResult;
using ProgressCallback = helical::ProgressCallback;

enum class ReconModality {
    ConeBeam = 0,     // Circular / short-scan / offset-detector CBCT (LEAP GPU/CPU)
    Helical = 1,      // Helical cone-beam (Native exact Katsevich default)
    FanBeam = 2,      // 2D / multi-slice Fan-Beam (LEAP GPU/CPU, flat/curved, sequence/sinogram)
    Laminography = 3, // Computed Laminography / Modular-Beam (LEAP GPU/CPU, FBP-CL & OS-SART/TV)
};

enum class FanDetectorType {
    Flat = 0,
    Curved = 1,
};

enum class FanInputLayout {
    MultiFrameSequence = 0, // Standard directory of projection frames (1 or N detector rows)
    SingleSinogram2D = 1,   // Single 2D sinogram image (rows = numAngles, cols = detCols)
};

enum class ClTrajectoryMode {
    RotaryTilted = 0,       // Tilted optical axis (clTiltAngleDeg from Z) + 360 deg sample rotation
    PlanarCircular = 1,     // Synchronized source/detector circular orbits parallel to sample XY plane
    CustomModularPoses = 2, // Explicit per-view ModularViewPose list (poses.csv / geometry.json)
};

enum class ClReconAlgorithm {
    Fbp = 0,      // Fast ramp-filtered modular backprojection (FBP-CL)
    OsSartTv = 1, // Iterative SART + LEAP TV regularization (suppresses out-of-plane blur)
};

enum class ReconBackendKind {
    Auto = 0,
    LeapCuda = 1,
    LeapCpu = 2,
    NativeKatsevichCuda = 3,
    NativeKatsevichCpu = 4,
};

enum class FdkFilterKernel {
    RamLak = 0,
    SheppLogan = 1,
    Cosine = 2,
    Hamming = 3,
    Hann = 4,
};

enum class ProjectorModel {
    SeparableFootprint = 0,
    VoxelDriven = 1,
};

enum class ShortScanMode {
    Auto = 0,     // Automatically apply Parker weighting when angular span < 359 deg and not offsetScan
    ForceOff = 1, // Disable Parker weighting
    ForceOn = 2,  // Explicitly request Parker weighting
};

enum class DarkFieldMode {
    None = 0,
    ExternalFile = 1,
    FixedScalar = 2,
};

struct DarkFlatConfig {
    DarkFieldMode darkMode = DarkFieldMode::None;
    QString darkExternalPath;
    double darkFixedValue = 0.0;

    AirFieldMode airMode = AirFieldMode::AutoPureAirPlane;
    int airFrameStart = 0;
    int airFrameEnd = 0;
    QString airExternalPath;
    double airFixedValue = 16000.0;
    bool perViewAirDriftNorm = true;
    int airBorderWidthPx = 40;
};

enum class RingRemovalMethod {
    None = 0,
    LeapFastRing = 1,
    ProjectionStripeMedian = 2,
    VoMultiScaleReserved = 3, // Phase 2 reserved -> Unavailable
};

struct RingRemovalConfig {
    bool enabled = false;
    RingRemovalMethod method = RingRemovalMethod::ProjectionStripeMedian;
    double strength = 0.5;   // [0.05, 1.0]
    int radiusPx = 11;       // Odd median filter window width across detector columns
    int iterations = 15;     // LEAP Huber-TV ring removal iterations
};

enum class BhcMaterialPreset {
    None = 0,
    PlasticComposite = 1, // Mild cupping suppression
    AluminumAlloy = 2,    // Medium cupping suppression
    SteelCopper = 3,      // Strong cupping suppression
    Custom = 4,
};

enum class BeamHardeningMethod {
    None = 0,
    SingleMaterialPoly = 1,
    LeapBHC = 2,
    DualMaterialIterative = 3, // Phase 2 dual-material iterative BHC (iBHC)
    DualMaterialIterativeReserved = DualMaterialIterative,
};

struct BeamHardeningConfig {
    bool enabled = false;
    BeamHardeningMethod method = BeamHardeningMethod::SingleMaterialPoly;
    BhcMaterialPreset preset = BhcMaterialPreset::None;
    double strengthPct = 0.0; // Intuitive 0..100% cupping correction strength
    // Polynomial attenuation correction: p' = c0 * p + c1 * p^2 + c2 * p^3
    double polyCoeffs[3] = {1.0, 0.0, 0.0};
    // Dual-material iterative iBHC options
    bool dualAutoThreshold = true;
    double dualHighDensityThreshold = 0.06;
    int dualIterations = 2;
};

enum class MetalArtifactMethod {
    None = 0,
    FsMar = 1, // Frequency-Split MAR (recommended: removes streaks + keeps metal edge detail)
    Nmar = 2,  // Standard Normalized MAR
    NmarReserved = Nmar,
};

struct MetalArtifactConfig {
    bool enabled = false;
    MetalArtifactMethod method = MetalArtifactMethod::FsMar;
    bool autoThreshold = true;
    double metalThreshold = 0.08;
    double strengthPct = 80.0; // 0..100% streak suppression / FS-MAR blending strength
    int dilationPx = 2;        // 1..4 px metal boundary protection width
};

struct ArtifactPipelineOptions {
    RingRemovalConfig ring;
    BeamHardeningConfig bhc;
    MetalArtifactConfig mar;
};

// Reserved per-view arbitrary trajectory pose for Modular-Beam / CL (Phase 2).
struct ModularViewPose {
    float srcMm[3] = {0.0f, 0.0f, 0.0f};
    float detCenterMm[3] = {0.0f, 0.0f, 0.0f};
    float uVecMm[3] = {1.0f, 0.0f, 0.0f};
    float vVecMm[3] = {0.0f, 0.0f, 1.0f};
};

// Object-side lateral translation of TR rotation stage + workpiece (TX axis), with DX fixed.
// Distinct from legacy detectorOffsetMm (DX lateral shift): maps directly to LEAP cone-beam `tau`
// with direction/flip applied exactly once.
struct TxOffsetConfig {
    bool enabled = false;
    double txCenterMm = 0.0;                  // Mechanical TX coordinate when TR axis lies on optical axis
    double txActualMm = 0.0;                  // Measured mechanical TX coordinate during scan
    int txSignToDetectorU = 1;                // +1 or -1: sign mapping +DeltaTX -> detector +u (in raw coords unless flag below is true)
    bool txSignAppliedInOutputCoords = false; // If true, txSignToDetectorU already accounts for post-DetectorImageMap flipX
    bool detectorFlipX = false;               // Whether image horizontal flip was applied after raw detector readout

    double mechanicalOffsetMm() const noexcept { return txActualMm - txCenterMm; }
    double effectiveTauMm() const noexcept {
        if (!enabled) return 0.0;
        const int sgn = (txSignToDetectorU < 0) ? -1 : 1;
        const int flipSgn = (!txSignAppliedInOutputCoords && detectorFlipX) ? -1 : 1;
        return static_cast<double>(sgn * flipSgn) * (txActualMm - txCenterMm);
    }
};

struct ReconGeometry {
    ReconModality modality = ReconModality::ConeBeam;
    double sodMm = 500.0;
    double sddMm = 1000.0;
    double pixelWidthMm = 0.139;
    double pixelHeightMm = 0.139;
    double voxelWidthMm = 0.0695;
    double voxelHeightMm = 0.0695;
    int detRows = 1024;
    int detCols = 1024;
    int totalFrames = 360;

    // Principal point / COR & alignment
    ReconCenterPolicy centerPolicy = ReconCenterPolicy::AutoCalibrate;
    double uCorPx = 511.5;        // Horizontal center column = optical principal u + corResidualPx (NEVER includes TX shift)
    double vCenterPx = 511.5;     // Vertical principal row (px)
    double detectorTiltDeg = 0.0; // In-plane detector rotation (deg)
    double detectorOffsetMm = 0.0; // Legacy DX detector shift (do NOT use for TX stage offset)
    bool offsetScan = false;      // Offset-scan (Half-Fan / TX-offset) smooth redundancy weighting
    TxOffsetConfig txOffset;      // Object-side TX rotation-axis shift -> LEAP `tau`

    // CBCT FDK & projection options
    ShortScanMode shortScanMode = ShortScanMode::Auto;
    FdkFilterKernel filterKernel = FdkFilterKernel::RamLak;
    ProjectorModel projectorModel = ProjectorModel::SeparableFootprint;
    RotationDirection rotationDir = RotationDirection::Clockwise;
    bool verticalFlip = true;

    // Angles (explicit table overrides uniform startAngleDeg + angularSpanDeg)
    double startAngleDeg = 0.0;
    double angularSpanDeg = 360.0;
    std::vector<double> anglesDeg;

    // Helical-specific parameters
    double pitchMmPerTurn = 0.0;
    double turns = 1.0;
    int projsPerTurn = 360;
    HelicalDirection helicalDir = HelicalDirection::Upward;
    int rebinRows = 1024;
    double tdSmooth = 0.008;

    // Fan-Beam specific parameters
    FanDetectorType fanDetectorType = FanDetectorType::Flat;
    FanInputLayout fanInputLayout = FanInputLayout::MultiFrameSequence;

    // Laminography (CL / Modular-Beam) parameters
    ClTrajectoryMode clTrajectoryMode = ClTrajectoryMode::RotaryTilted;
    double clTiltAngleDeg = 30.0; // Optical axis tilt from rotation axis Z (deg, 10..80)
    ClReconAlgorithm clAlgorithm = ClReconAlgorithm::Fbp;
    int clIterations = 8;
    int clSubsets = 4;
    double clTvStrength = 0.02;
    QString modularPosesCsvPath;
    std::vector<ModularViewPose> modularPoses;

    // Dark/Flat normalization & artifact pipeline
    DarkFlatConfig darkFlat;
    ArtifactPipelineOptions artifacts;

    // Raw binary override
    int rawHeaderBytes = 256;
    RawProjectionPixelType rawPixelType = RawProjectionPixelType::Float32;
    bool rawBigEndian = false;
    bool forceRawBinary = false;

    double magnification() const noexcept {
        return sodMm > 1e-9 ? (sddMm / sodMm) : 1.0;
    }

    // Returns effective view angles in degrees (length == totalFrames).
    std::vector<double> effectiveAnglesDeg() const {
        if (!anglesDeg.empty() && static_cast<int>(anglesDeg.size()) == totalFrames) {
            return anglesDeg;
        }
        const int n = std::max(0, totalFrames);
        std::vector<double> out(static_cast<std::size_t>(n), 0.0);
        if (n <= 0) return out;
        const double dir = (rotationDir == RotationDirection::CounterClockwise) ? -1.0 : 1.0;
        const double step = (n > 0) ? (angularSpanDeg / static_cast<double>(n)) : 0.0;
        for (int i = 0; i < n; ++i) {
            out[static_cast<std::size_t>(i)] = startAngleDeg + dir * step * static_cast<double>(i);
        }
        return out;
    }

    double effectiveAngularSpanDeg() const {
        const auto a = effectiveAnglesDeg();
        if (a.size() < 2) return std::abs(angularSpanDeg);
        const double stepEst = std::abs(a[1] - a[0]);
        return std::abs(a.back() - a.front()) + stepEst;
    }

    helical::HelicalGeometryParams toHelicalParams() const {
        helical::HelicalGeometryParams h;
        h.sodMm = sodMm;
        h.sddMm = sddMm;
        h.pixelSizeMm = pixelWidthMm;
        h.voxelSizeMm = voxelWidthMm;
        h.pitchMmPerTurn = pitchMmPerTurn;
        h.turns = turns;
        h.projsPerTurn = projsPerTurn;
        h.totalFrames = totalFrames;
        h.detRows = detRows;
        h.detCols = detCols;
        h.uCorPx = uCorPx;
        h.vCenterPx = vCenterPx;
        h.rotationDir = rotationDir;
        h.helicalDir = helicalDir;
        h.verticalFlip = verticalFlip;
        h.rebinRows = rebinRows;
        h.tdSmooth = tdSmooth;
        h.airMode = darkFlat.airMode;
        h.airFrameStart = darkFlat.airFrameStart;
        h.airFrameEnd = darkFlat.airFrameEnd;
        h.airExternalPath = darkFlat.airExternalPath;
        h.airFixedValue = darkFlat.airFixedValue;
        h.perViewAirDriftNorm = darkFlat.perViewAirDriftNorm;
        h.airBorderWidthPx = darkFlat.airBorderWidthPx;
        h.rawHeaderBytes = rawHeaderBytes;
        h.rawPixelType = rawPixelType;
        h.rawBigEndian = rawBigEndian;
        h.forceRawBinary = forceRawBinary;
        h.ringRemovalEnabled = artifacts.ring.enabled &&
                               artifacts.ring.method == RingRemovalMethod::ProjectionStripeMedian;
        h.ringRemovalStrength = artifacts.ring.strength;
        h.ringRemovalRadiusPx = artifacts.ring.radiusPx;
        h.bhcEnabled = artifacts.bhc.enabled &&
                       (artifacts.bhc.method == BeamHardeningMethod::SingleMaterialPoly ||
                        artifacts.bhc.method == BeamHardeningMethod::LeapBHC);
        h.bhcPolyCoeffs[0] = artifacts.bhc.polyCoeffs[0];
        h.bhcPolyCoeffs[1] = artifacts.bhc.polyCoeffs[1];
        h.bhcPolyCoeffs[2] = artifacts.bhc.polyCoeffs[2];
        return h;
    }

    static ReconGeometry fromHelicalParams(const helical::HelicalGeometryParams &h,
                                           ReconModality mod = ReconModality::Helical) {
        ReconGeometry g;
        g.modality = mod;
        g.sodMm = h.sodMm;
        g.sddMm = h.sddMm;
        g.pixelWidthMm = h.pixelSizeMm;
        g.pixelHeightMm = h.pixelSizeMm;
        g.voxelWidthMm = h.voxelSizeMm;
        g.voxelHeightMm = h.voxelSizeMm;
        g.detRows = h.detRows;
        g.detCols = h.detCols;
        g.totalFrames = h.totalFrames;
        g.uCorPx = h.uCorPx;
        g.vCenterPx = h.effectiveVCenterPx();
        g.rotationDir = h.rotationDir;
        g.verticalFlip = h.verticalFlip;
        g.pitchMmPerTurn = h.pitchMmPerTurn;
        g.turns = h.turns;
        g.projsPerTurn = h.projsPerTurn;
        g.helicalDir = h.helicalDir;
        g.rebinRows = h.rebinRows;
        g.tdSmooth = h.tdSmooth;
        g.darkFlat.airMode = h.airMode;
        g.darkFlat.airFrameStart = h.airFrameStart;
        g.darkFlat.airFrameEnd = h.airFrameEnd;
        g.darkFlat.airExternalPath = h.airExternalPath;
        g.darkFlat.airFixedValue = h.airFixedValue;
        g.darkFlat.perViewAirDriftNorm = h.perViewAirDriftNorm;
        g.darkFlat.airBorderWidthPx = h.airBorderWidthPx;
        g.rawHeaderBytes = h.rawHeaderBytes;
        g.rawPixelType = h.rawPixelType;
        g.rawBigEndian = h.rawBigEndian;
        g.forceRawBinary = h.forceRawBinary;
        g.artifacts.ring.enabled = h.ringRemovalEnabled;
        g.artifacts.ring.strength = h.ringRemovalStrength;
        g.artifacts.ring.radiusPx = h.ringRemovalRadiusPx;
        g.artifacts.bhc.enabled = h.bhcEnabled;
        g.artifacts.bhc.polyCoeffs[0] = h.bhcPolyCoeffs[0];
        g.artifacts.bhc.polyCoeffs[1] = h.bhcPolyCoeffs[1];
        g.artifacts.bhc.polyCoeffs[2] = h.bhcPolyCoeffs[2];
        return g;
    }
};

struct ReconRoiBox {
    double xMinMm = -34.0;
    double xMaxMm = 34.0;
    double yMinMm = -34.0;
    double yMaxMm = 34.0;
    double zMinMm = -34.0;
    double zMaxMm = 34.0;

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
    int nz(double voxZMm) const noexcept {
        if (voxZMm <= 1e-9 || depthMm() <= 0.0) return 1;
        int n = static_cast<int>(depthMm() / voxZMm + 0.5);
        return n > 0 ? n : 1;
    }

    helical::HelicalRoiBox toHelicalRoi() const noexcept {
        return {xMinMm, xMaxMm, yMinMm, yMaxMm, zMinMm, zMaxMm};
    }
    static ReconRoiBox fromHelicalRoi(const helical::HelicalRoiBox &r) noexcept {
        return {r.xMinMm, r.xMaxMm, r.yMinMm, r.yMaxMm, r.zMinMm, r.zMaxMm};
    }
};

struct ReconExportOptions {
    QString outputDir;
    OutputBitDepth bitDepth = OutputBitDepth::UInt16;
    bool autoEstimateWindow = true;
    float floatMin = 0.0f;
    float floatMax = 0.045f;
    bool skipExistingSlabs = true;
    bool writeMetadataJson = true;
    bool allowZeroRayUncoveredSlices = false;
    QString filePrefix = QStringLiteral("slice_");
    ReconBackendKind backend = ReconBackendKind::Auto;

    helical::HelicalExportOptions toHelicalExport() const {
        helical::HelicalExportOptions e;
        e.outputDir = outputDir;
        e.bitDepth = bitDepth;
        e.autoEstimateWindow = autoEstimateWindow;
        e.floatMin = floatMin;
        e.floatMax = floatMax;
        e.skipExistingSlabs = skipExistingSlabs;
        e.writeMetadataJson = writeMetadataJson;
        e.filePrefix = filePrefix;
        return e;
    }
};

struct ReconDatasetInfo {
    bool valid = false;
    bool hasMetadataFile = false;
    bool isSessionV1Archive = false;
    QString sessionV1RootDir;
    QString sessionV1RunId;
    QString sessionV1Sha256;
    QString cacheIdentityToken; // Confirmed archive identity + load generation for preview cache isolation
    int sessionPlannedFrameCount = 0;
    double sessionPlannedAngularSpanDeg = 0.0;
    QString directory;
    ProjectionFormat format = ProjectionFormat::Auto;
    ReconModality inferredModality = ReconModality::ConeBeam;
    QStringList framePaths;
    std::vector<FrameLinearMapping> frameMappings;
    ReconGeometry detectedGeometry;
    AcquisitionGeometrySummary acquisitionGeometry;
    ReconRoiBox suggestedRoi;
    QString metadataSourceSummary;
    QString warningText;
    QString errorText;

    helical::DatasetScanInfo toHelicalScanInfo() const {
        helical::DatasetScanInfo s;
        s.valid = valid;
        s.hasMetadataFile = hasMetadataFile;
        s.directory = directory;
        s.cacheIdentityToken = cacheIdentityToken;
        s.format = format;
        s.framePaths = framePaths;
        s.frameMappings = frameMappings;
        s.detectedParams = detectedGeometry.toHelicalParams();
        s.suggestedRoi = suggestedRoi.toHelicalRoi();
        s.metadataSourceSummary = metadataSourceSummary;
        s.warningText = warningText;
        s.errorText = errorText;
        return s;
    }
};

struct BackendCapabilities {
    ReconBackendKind backendKind = ReconBackendKind::Auto;
    QString name;
    bool supportsConeBeam = false;
    bool supportsHelical = false;
    bool supportsFanBeam = false;
    bool supportsLaminography = false;
    bool supportsGpu = false;
    bool supportsCpu = false;
    bool supportsForwardProject = false;
    bool supportsIterative = false;
    QString engineVersion;
};

struct ForwardProjectResult {
    bool ok = false;
    int numAngles = 0;
    int detRows = 0;
    int detCols = 0;
    std::vector<float> projections; // [numAngles * detRows * detCols], row-major
    double elapsedSec = 0.0;
    QString backendUsed;
    QString errorText;
};

class IReconBackend {
public:
    virtual ~IReconBackend() = default;

    virtual BackendCapabilities capabilities() const = 0;

    virtual OrthogonalScoutResult buildOrthogonalScouts(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const std::vector<float> &darkField,
        const std::vector<float> &airField,
        const std::atomic<bool> *cancelFlag = nullptr) const = 0;

    virtual CorSearchResult calibrateCor(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &darkField,
        const std::vector<float> &airField,
        const CorSearchOptions &opts,
        HardwareProfile profile,
        const std::atomic<bool> *cancelFlag = nullptr,
        const ProgressCallback &progressCb = nullptr) const = 0;

    virtual ReconSliceResult reconstructSingleSlice(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &darkField,
        const std::vector<float> &airField,
        double zMm,
        HardwareProfile profile,
        const std::atomic<bool> *cancelFlag = nullptr,
        const ProgressCallback &progressCb = nullptr) const = 0;

    virtual ReconBatchResult reconstructVolumeBatch(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &darkField,
        const std::vector<float> &airField,
        const ReconExportOptions &exportOpts,
        HardwareProfile profile,
        const HardwareOverrides &overrides = {},
        const std::atomic<bool> *cancelFlag = nullptr,
        const ProgressCallback &progressCb = nullptr) const = 0;

    // Forward-projects a ZYX volume (nz * ny * nx) into (numAngles * detRows * detCols) line integrals.
    // Ready for Phase 2 NMAR / iBHC / CL iterative workflows and verified in Phase 1 tests.
    virtual ForwardProjectResult forwardProjectVolume(
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &volumeZyx,
        HardwareProfile profile,
        const std::atomic<bool> *cancelFlag = nullptr) const = 0;
};

} // namespace ct::recon
