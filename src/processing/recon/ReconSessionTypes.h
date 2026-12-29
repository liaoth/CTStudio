#pragma once

#include "processing/recon/ReconTypes.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

namespace ct::recon {

enum class PoseSource {
    Unknown = 0,
    Measured,
    Interpolated,
    Estimated
};

enum class IntensityDomain {
    RawCounts = 0,
    CorrectedCounts,        // Dark+flat already applied on A/detector; scaled counts requiring effectiveAirI0
    NormalizedTransmission, // Float transmission T in (0, 1]; directly -log(T) without scaling
    LineIntegral            // Already -log(T) line integral; used directly
};

enum class ZReferenceConvention {
    FirstFrame = 0,
    Midpoint
};

enum class CorInitMode {
    LockedManual = 0,
    PendingAuto
};

enum class CorSolveStatus {
    NotRequired = 0,
    WaitingForCoverage,
    SolvedLocked,
    FailedLowConfidence
};

enum class CorCenterSource {
    LockedManual = 0,          // Explicitly locked from scan_session.json
    HistoricalVerifiedSeed,    // Matched verified historical residual (provisional until confirmed)
    NominalGeometrySeed,       // Zero residual with actual TX & current principal point (provisional until confirmed)
    CurrentScanAutoConfirmed   // Independently solved & confirmed on current scan
};

// Verified historical COR record persisted on B-side per calibration/mode/geometry.
// Stores residual in physical detector mm (NEVER local ROI pixel center!) so ROI crop changes
// automatically recompute output coordinates via current principalPointOutputX.
struct VerifiedHistoricalCorRecord {
    bool valid = false;
    QString sourceRunId;
    QString geomCalibVersion;
    ReconModality modality = ReconModality::ConeBeam;
    QString detectorModel;
    QString detectorModeId;
    int binX = 1;
    int binY = 1;
    double pixelWidthMm = 0.0;
    double pixelHeightMm = 0.0;
    int clockwiseDegrees = 0;
    bool flipX = false;
    bool flipY = false;
    double sodMm = 0.0;
    double sddMm = 0.0;
    RotationDirection rotationDir = RotationDirection::Clockwise;
    bool txEnabled = false;
    double txCenterMm = 0.0;
    double txActualMm = 0.0;
    int txSignToDetectorU = 1;
    int sourceRoiX = 0; // Diagnostic only; NEVER reused directly as local pixel center!
    double verifiedCorResidualMm = 0.0; // Physical residual relative to optical principal point (mm)
    double confidence = 0.0;
};

enum class SessionRunState {
    Idle = 0,
    WaitingForCalibrationScale, // Diagnosable wait: CorrectedCounts missing effectiveAirI0
    WaitingForCor,              // Diagnosable wait: PendingAuto COR awaiting earliest view coverage
    MemoryInsufficient,         // Diagnosable halt: auto-COR or Stage-2 exceeds RAM budget; projections preserved, publish blocked
    Active,
    Pausing,                    // Cooperative pause requested; finishing current atomic safe unit without force-killing GPU
    Paused,                     // Parked cleanly at safe boundary; GPU/VRAM yielded, task checkpoint saved, resumable
    Finalizing,
    PendingRecompute,           // Full-scan Stage-2 artifact recompute pending; preview only, NOT publishable
    Completed,
    Aborted,
    Conflict,
    Failed
};

enum class SessionExecutionPhase {
    Idle = 0,
    AutoCorProbe,
    IncrementalBatch,
    HelicalSlab,
    Stage2SlabRar,
    Stage2VolumetricMarBhc,
    FinalExport,
    Completed
};

enum class ResumeGranularity {
    InPlaceViewBatch = 0,  // Circular/TX FDK: resumes strictly at processedUpToIndex + 1 (zero double accumulation)
    InPlaceSlabBoundary,   // Helical slabs, Stage-2 slab RAR, or FinalExport slices: resumes at next uncompleted slab/slice
    StageRestart,          // Non-interruptible stage (Auto-COR or volumetric MAR/iBHC): restarts from stage entry
    FromStart              // Checkpoint missing/invalidated: full restart from view 1
};

struct PauseYieldStatus {
    bool pauseRequested = false;
    bool paused = false;
    bool gpuResourcesReleased = false;
    bool checkpointPersisted = false; // Distinct from gpuResourcesReleased: true ONLY after atomic checkpoint commit!
    bool nonInterruptiblePhaseActive = false;
    SessionExecutionPhase currentPhase = SessionExecutionPhase::Idle;
    SessionExecutionPhase parkedPhase = SessionExecutionPhase::Idle;
    ResumeGranularity resumeGranularity = ResumeGranularity::InPlaceViewBatch;
    int pauseCount = 0;
    double lastYieldLatencyMs = 0.0;
    QString pauseReason;
    QString checkpointError;
    QString nonInterruptibleNote;
    QString taskCheckpointDir;
};

struct AppliedCorrectionsFlags {
    bool offsetApplied = false;
    bool gainApplied = false;
    bool defectMapApplied = false;

    bool operator==(const AppliedCorrectionsFlags &o) const noexcept {
        return offsetApplied == o.offsetApplied &&
               gainApplied == o.gainApplied &&
               defectMapApplied == o.defectMapApplied;
    }
    bool operator!=(const AppliedCorrectionsFlags &o) const noexcept { return !(*this == o); }
};

struct CalibrationScaleSpec {
    double effectiveAirI0 = 0.0; // Required > 0 for CorrectedCounts (never guessed from UInt16)
    double zeroOffset = 0.0;     // Optional baseline offset before dividing by effectiveAirI0
    QString scaleSource;         // e.g. "CalibrationGainTarget", "ExternalFlatReference"
    QString scaleVersion;
};

struct RecipeBindingInfo {
    QString scanRecipeId;
    QString reconRecipeId;
    int baseReconRecipeVersion = 0;
};

struct DetectorModeDescriptor {
    QString model;
    QString modeId;
    int binX = 1;
    int binY = 1;
    int rawWidth = 0;
    int rawHeight = 0;
    double basePixelWidthMm = 0.0;  // Unbinned physical detector pitch (optional; checked vs pixelWidthMm if > 0)
    double basePixelHeightMm = 0.0;
    double pixelWidthMm = 0.139;    // Effective binned pitch = basePixelWidthMm * binX
    double pixelHeightMm = 0.139;
    double configuredFrameRateHz = 0.0;

    // Post-readout DetectorImageMap (applied before writing committed cropped projections)
    int clockwiseDegrees = 0; // 0, 90, 180, 270
    bool flipX = false;
    bool flipY = false;
    int roiX = 0;
    int roiY = 0;
    int roiW = 0;
    int roiH = 0;

    // Optical principal point strictly separated from crop & COR residual
    double opticalPrincipalPointRawX = 0.0;
    double opticalPrincipalPointRawY = 0.0;
    double principalPointOutputX = 0.0;
    double principalPointOutputY = 0.0;
    CorInitMode corInitMode = CorInitMode::LockedManual;
    double corResidualPx = 0.0;
    double detectorTiltDeg = 0.0;

    void mapRawToOutput(double uRaw, double vRaw, double *outU, double *outV) const noexcept {
        const int turns = ((clockwiseDegrees / 90) % 4 + 4) % 4;
        const double rw = static_cast<double>(std::max(1, rawWidth) - 1);
        const double rh = static_cast<double>(std::max(1, rawHeight) - 1);
        double u = uRaw;
        double v = vRaw;
        double rotW = rw;
        double rotH = rh;
        if (turns == 1) {
            u = rh - vRaw;
            v = uRaw;
            rotW = rh;
            rotH = rw;
        } else if (turns == 2) {
            u = rw - uRaw;
            v = rh - vRaw;
        } else if (turns == 3) {
            u = vRaw;
            v = rw - uRaw;
            rotW = rh;
            rotH = rw;
        }
        if (flipX) u = rotW - u;
        if (flipY) v = rotH - v;
        if (outU) *outU = u - static_cast<double>(roiX);
        if (outV) *outV = v - static_cast<double>(roiY);
    }

    bool validatePrincipalPointMapping(QString *error, double tolPx = 1e-3) const {
        if (clockwiseDegrees != 0 && clockwiseDegrees != 90 &&
            clockwiseDegrees != 180 && clockwiseDegrees != 270) {
            if (error) {
                *error = QStringLiteral("Invalid detector clockwiseDegrees (%1); allowed values are 0, 90, 180, 270")
                             .arg(clockwiseDegrees);
            }
            return false;
        }
        if (rawWidth <= 0 || rawHeight <= 0 || roiW <= 0 || roiH <= 0) {
            if (error) *error = QStringLiteral("Invalid detector raw/ROI dimensions in scan_session.json");
            return false;
        }
        const std::int64_t rotW = (clockwiseDegrees == 90 || clockwiseDegrees == 270)
                                      ? static_cast<std::int64_t>(rawHeight)
                                      : static_cast<std::int64_t>(rawWidth);
        const std::int64_t rotH = (clockwiseDegrees == 90 || clockwiseDegrees == 270)
                                      ? static_cast<std::int64_t>(rawWidth)
                                      : static_cast<std::int64_t>(rawHeight);
        if (roiX < 0 || roiY < 0 ||
            static_cast<std::int64_t>(roiX) + static_cast<std::int64_t>(roiW) > rotW ||
            static_cast<std::int64_t>(roiY) + static_cast<std::int64_t>(roiH) > rotH) {
            if (error) {
                *error = QStringLiteral("Detector ROI [%1, %2, %3x%4] exceeds rotated detector bounds %5x%6")
                             .arg(roiX).arg(roiY).arg(roiW).arg(roiH).arg(rotW).arg(rotH);
            }
            return false;
        }
        if (basePixelWidthMm > 0.0 &&
            std::abs(pixelWidthMm - basePixelWidthMm * static_cast<double>(binX)) > 1e-4) {
            if (error) {
                *error = QStringLiteral("pixelWidthMm (%1) != basePixelWidthMm (%2) * binX (%3)")
                             .arg(pixelWidthMm, 0, 'f', 6)
                             .arg(basePixelWidthMm, 0, 'f', 6)
                             .arg(binX);
            }
            return false;
        }
        if (basePixelHeightMm > 0.0 &&
            std::abs(pixelHeightMm - basePixelHeightMm * static_cast<double>(binY)) > 1e-4) {
            if (error) {
                *error = QStringLiteral("pixelHeightMm (%1) != basePixelHeightMm (%2) * binY (%3)")
                             .arg(pixelHeightMm, 0, 'f', 6)
                             .arg(basePixelHeightMm, 0, 'f', 6)
                             .arg(binY);
            }
            return false;
        }
        double expU = 0.0, expV = 0.0;
        mapRawToOutput(opticalPrincipalPointRawX, opticalPrincipalPointRawY, &expU, &expV);
        if (std::abs(expU - principalPointOutputX) > tolPx ||
            std::abs(expV - principalPointOutputY) > tolPx) {
            if (error) {
                *error = QStringLiteral("principalPointOutputPx (%1, %2) disagrees with DetectorImageMap(opticalPrincipalPointRawPx) = (%3, %4)")
                             .arg(principalPointOutputX, 0, 'f', 4)
                             .arg(principalPointOutputY, 0, 'f', 4)
                             .arg(expU, 0, 'f', 4)
                             .arg(expV, 0, 'f', 4);
            }
            return false;
        }
        return true;
    }

    double effectiveCenterColPx() const noexcept { return principalPointOutputX + corResidualPx; }
};

struct HelicalDualAxisPlan {
    bool enabled = false;
    double plannedPitchMmPerTurn = 0.0;
    double plannedTurns = 0.0;
    HelicalDirection helicalDir = HelicalDirection::Upward;
    ZReferenceConvention zReferenceConvention = ZReferenceConvention::FirstFrame;
    double szOriginMm = 0.0;
    double dzOriginMm = 0.0;
    int szToObjectZSign = 1; // +1 or -1

    double initialDzMinusSzMm() const noexcept { return dzOriginMm - szOriginMm; }

    double sourceZFromSzMm(double szMm, int plannedTotalFrames, int projsPerTurn) const noexcept {
        const double dir = (szToObjectZSign < 0) ? -1.0 : 1.0;
        const double zFromFirst = dir * (szMm - szOriginMm);
        if (zReferenceConvention == ZReferenceConvention::FirstFrame) {
            return zFromFirst;
        }
        const double dzPerFrame = plannedPitchMmPerTurn / static_cast<double>(std::max(1, projsPerTurn));
        const double totalTravel = dzPerFrame * static_cast<double>(std::max(0, plannedTotalFrames - 1));
        const double travelDir = (helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
        return zFromFirst - 0.5 * travelDir * totalTravel;
    }

    // Sorted physical object-space [zMin, zMax] spanned from first frame to last frame,
    // honoring both zReferenceConvention (FirstFrame/Midpoint) and helicalDir (Upward/Downward).
    void plannedObjectZBounds(int plannedTotalFrames, int projsPerTurn,
                              double *outZMinMm, double *outZMaxMm) const noexcept {
        const double pitch = std::abs(plannedPitchMmPerTurn);
        const double dzPerFrame = pitch / static_cast<double>(std::max(1, projsPerTurn));
        const double totalTravel = dzPerFrame * static_cast<double>(std::max(0, plannedTotalFrames - 1));
        const double travelDir = (helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
        const double zFirst = (zReferenceConvention == ZReferenceConvention::FirstFrame)
                                  ? 0.0
                                  : (-0.5 * travelDir * totalTravel);
        const double zLast = zFirst + travelDir * totalTravel;
        if (outZMinMm) *outZMinMm = std::min(zFirst, zLast);
        if (outZMaxMm) *outZMaxMm = std::max(zFirst, zLast);
    }
};

// All thresholds default to 0.0 (disabled until configured from field calibration or session JSON).
// Never hardcode example tolerances as device defaults.
struct SessionValidationPolicy {
    double txDriftToleranceMm = 0.0;
    double szDzSyncToleranceMm = 0.0;
    double angleDeviationToleranceDeg = 0.0;
    double maxAllowedAngularGapDeg = 0.0;
    double magnificationToleranceRel = 0.0;
    double minTxOverlapPx = 0.0;
    double minCorPeakGain = 0.0;
};

struct SessionDarkFlatSpec {
    QString calibVersion;
    QString darkRelativePath;
    QString darkSha256;
    QString flatRelativePath;
    QString flatSha256;
    double fixedDarkLevel = 0.0;
    double fixedAirI0 = 0.0;
};

struct ReconSessionHeader {
    bool valid = false;
    QString schema;
    int schemaVersion = 0;
    QString runId;
    QString scanKind; // CircularCBCT, TxOffsetCBCT, HelicalCBCT, FanBeam
    ReconModality modality = ReconModality::ConeBeam;
    QString runDir;
    QString rawSessionSha256;

    // Planned trajectory (locked for the entire scan)
    int plannedProjectionCount = 0;
    int projsPerTurn = 0;
    double plannedStartAngleDeg = 0.0;
    double plannedAngularSpanDeg = 360.0;
    RotationDirection rotationDir = RotationDirection::Clockwise;
    QString angleZeroRef;
    HelicalDualAxisPlan helical;

    // Geometry & calibration
    QString geomCalibVersion;
    bool stationCalibrated = true; // Optional scan_session.json bool; false blocks official publish after integrity checks
    double sodMm = 0.0;
    double sddMm = 0.0;
    double declaredMagnification = 0.0;
    TxOffsetConfig txOffset;
    PoseSource txPoseSource = PoseSource::Unknown;
    bool txPoseTrusted = false;
    DetectorModeDescriptor detector;

    // Intensity, calibration scale & storage
    IntensityDomain intensityDomain = IntensityDomain::RawCounts;
    QString pixelType = QStringLiteral("UInt16");
    QString storageContainer = QStringLiteral("raw");
    bool bigEndian = false;
    int headerBytes = 0;
    int validBits = 16;
    AppliedCorrectionsFlags appliedCorrections;
    CalibrationScaleSpec calibrationScale;
    SessionDarkFlatSpec darkFlat;
    SessionValidationPolicy validationPolicy;
    RecipeBindingInfo recipeBinding;

    ReconGeometry toBaseReconGeometry() const;
    bool hasValidIntensityScale(QString *diagnosticReason = nullptr) const;
};

struct RoiValidReconCoverage {
    bool valid = false;
    bool rotationAxisInsideRoi = false;
    double xyValidRadiusMm = 0.0;
    double xyExtendedRadiusMm = 0.0;
    double txOverlapMm = 0.0;
    double txOverlapPx = 0.0;
    double zValidMinMm = 0.0;
    double zValidMaxMm = 0.0;
    double helicalLeadInMarginMm = 0.0;
    bool hasMeasuredHelicalZ = false;
    double plannedHelicalZMinMm = 0.0;
    double plannedHelicalZMaxMm = 0.0;
    double measuredHelicalZMinMm = 0.0;
    double measuredHelicalZMaxMm = 0.0;
    bool tamDanielssonTruncated = false;
    int tamDanielssonMissingRows = 0;
    QStringList warnings;
};

class IProjectionSource;

RoiValidReconCoverage computeRoiValidReconCoverage(const ReconSessionHeader &header);
bool evaluateOfficialPublishCoverage(const ReconSessionHeader &baseHeader,
                                     double lockedUCorPx,
                                     const ReconRoiBox &currentRoi,
                                     RoiValidReconCoverage *outCoverage,
                                     QString *outBlockReason,
                                     const IProjectionSource *source = nullptr);

struct CommittedProjectionRecord {
    int schemaVersion = 1;
    QString runId;
    int projectionIndex = 0; // 1-based, matches Angles.csv
    int sourceFrameFirst = 0;
    int sourceFrameLast = 0;
    int averagedFrames = 1;
    QString aggregationVersion;
    QString relativePath;
    QString pixelFormat;
    QString storageContainer;
    int width = 0;
    int height = 0;
    qint64 byteLength = 0;
    QString sha256;
    AppliedCorrectionsFlags appliedCorrections;
    double cumulativeAngleDeg = 0.0;
    double szMm = 0.0;
    double dzMm = 0.0;
    double txMm = 0.0;
    PoseSource poseSource = PoseSource::Unknown;
    bool poseTrusted = false;
    QString timeSource; // Optional (e.g. "HardwareExposureSync", "HostReceipt", "Missing", "")

    bool isPoseOfficiallyTrusted() const noexcept {
        if (poseSource != PoseSource::Measured || !poseTrusted) return false;
        const QString ts = timeSource.trimmed().toLower();
        if (ts == QStringLiteral("hostreceipt") || ts == QStringLiteral("missing") ||
            ts == QStringLiteral("none") || ts == QStringLiteral("unknown")) {
            return false;
        }
        return true;
    }

    bool matchesIdentically(const CommittedProjectionRecord &o) const noexcept {
        constexpr double kEps = 1e-6;
        return schemaVersion == o.schemaVersion &&
               runId == o.runId &&
               projectionIndex == o.projectionIndex &&
               sourceFrameFirst == o.sourceFrameFirst &&
               sourceFrameLast == o.sourceFrameLast &&
               averagedFrames == o.averagedFrames &&
               aggregationVersion == o.aggregationVersion &&
               relativePath == o.relativePath &&
               pixelFormat == o.pixelFormat &&
               storageContainer == o.storageContainer &&
               width == o.width &&
               height == o.height &&
               byteLength == o.byteLength &&
               sha256.compare(o.sha256, Qt::CaseInsensitive) == 0 &&
               appliedCorrections == o.appliedCorrections &&
               std::abs(cumulativeAngleDeg - o.cumulativeAngleDeg) <= kEps &&
               std::abs(szMm - o.szMm) <= kEps &&
               std::abs(dzMm - o.dzMm) <= kEps &&
               std::abs(txMm - o.txMm) <= kEps &&
               poseSource == o.poseSource &&
               poseTrusted == o.poseTrusted &&
               timeSource.compare(o.timeSource, Qt::CaseInsensitive) == 0;
    }
};

struct ProjectionSourceWatermark {
    int plannedCount = 0;
    int committedUniqueCount = 0;
    int committedContiguousCount = 0;
    int maxSeenIndex = 0;
    QVector<int> missingIndices;
    int untrustedPoseCount = 0;
    int outOfTolerancePoseCount = 0;
    bool hasConflict = false;
    QString conflictReason;
    bool ignoredTrailingPartialLine = false;
    bool finalManifestPresent = false;
    SessionRunState finalManifestState = SessionRunState::Active;
    QString finalManifestAbortReason;
};

struct CorTaskRecord {
    CorSolveStatus status = CorSolveStatus::NotRequired;
    CorCenterSource centerSource = CorCenterSource::LockedManual;
    double provisionalCorResidualPx = 0.0;
    double solvedCorResidualPx = 0.0;
    double confidence = 0.0;
    int solvedAtContiguousView = 0;
    int lastAttemptedContiguousView = 0;
    double lastAttemptedSpanDeg = 0.0;
    double measuredCoveredSpanDeg = 0.0;
    double maxObservedGapDeg = 0.0;
    bool reusedProvisionalAccumulation = false;
    bool replayTriggered = false;
    bool replayInProgress = false;
    int replayCompletedViews = 0;
    int replayTotalViews = 0;
    QString matchedHistoryRunId;
    QString note;
};

struct AngularCoverageReport {
    bool validSequence = false;
    bool hasDuplicateOrStuckAngle = false;
    bool hasDirectionViolation = false;
    bool hasInteriorGap = false;
    int offendingViewIndex1Based = 0;
    double unwrappedSpanDeg = 0.0;
    double effectiveSpanDeg = 0.0;
    double maxObservedGapDeg = 0.0;
    double allowedGapDeg = 0.0;
    QString diagnosticReason;
};

AngularCoverageReport evaluateMeasuredAngularCoverage(const std::vector<double> &anglesDeg,
                                                      RotationDirection expectedDir,
                                                      double plannedSpanDeg,
                                                      int plannedCount,
                                                      double configuredMaxGapDeg = 0.0);

// Unified minimum measured angular coverage required for Circular short-scan vs TX-offset full-360 CBCT,
// shared identically by early Auto-COR probing and final official publish verification.
inline double computeMinimumRequiredCircularSpanDeg(const ReconSessionHeader &header) noexcept {
    constexpr double kRadToDeg = 180.0 / 3.14159265358979323846;
    const bool isTxOffset =
        (header.scanKind.compare(QStringLiteral("TxOffsetCBCT"), Qt::CaseInsensitive) == 0) ||
        (header.txOffset.enabled && std::abs(header.txOffset.effectiveTauMm()) > 1e-4);
    if (isTxOffset) return 359.5;
    const double halfDetMm =
        0.5 * static_cast<double>(std::max(1, header.detector.roiW)) * header.detector.pixelWidthMm;
    const double fullFanDeg = 2.0 * std::atan(halfDetMm / std::max(1.0, header.sddMm)) * kRadToDeg;
    return std::min(355.0, 180.0 + fullFanDeg);
}

struct SessionProgress {
    int processedUpToIndex = 0;
    int reusableOfficialViewsCommitted = 0;
    int completedSlabs = 0;
    int totalSlabs = 0;
    int reusableOfficialSlabsCompleted = 0;
    CorTaskRecord corRecord;
};

struct PendingWorkReport {
    bool requiresFullRecompute = false;
    bool missingCalibrationScale = false;
    bool waitingForAutoCor = false;
    bool memoryInsufficient = false;
    std::uint64_t requiredMemoryBytes = 0;
    std::uint64_t budgetMemoryBytes = 0;
    QVector<int> pendingSlabIndices;
    QStringList deferredArtifacts;
    QStringList reasons;
};

struct FinalManifestVerification {
    bool ok = false;
    bool publishable = false;
    SessionRunState finalState = SessionRunState::Active;
    QString computedSessionSha256;
    QString computedCanonicalIndexSha256;
    QString errorText;
};

class IProjectionSource {
public:
    virtual ~IProjectionSource() = default;

    virtual bool open(const QString &runDir, QString *error) = 0;
    virtual bool refresh(ProjectionSourceWatermark *outWatermark, QString *error) = 0;

    virtual ReconSessionHeader header() const = 0;
    virtual ProjectionSourceWatermark watermark() const = 0;
    virtual bool isLegacyOfflineOnly() const noexcept = 0;

    virtual bool readProjectionRecord(int projectionIndex1Based,
                                      CommittedProjectionRecord *outRec,
                                      QString *error) const = 0;
    virtual bool loadProjectionPixels(int projectionIndex1Based,
                                      std::vector<float> *outPixels,
                                      QString *error) const = 0;
    virtual bool loadFrozenDarkField(std::vector<float> *outDark, QString *error) const = 0;
    virtual bool loadFrozenFlatField(std::vector<float> *outFlat, QString *error) const = 0;

    virtual FinalManifestVerification verifyFinalManifestIntegrity(bool verifyImageFilesSha256 = true) const = 0;
};

struct IncrementalSessionOptions {
    ReconExportOptions exportOpts; // Default bitDepth = OutputBitDepth::UInt16
    ArtifactPipelineOptions artifacts; // Optional artifacts default ALL OFF
    FdkFilterKernel filterKernel = FdkFilterKernel::RamLak;
    HardwareProfile hardwareProfile = HardwareProfile::Balanced;
    QString taskId; // Optional unique task identifier isolating checkpoints across concurrent tasks
    int maxViewsPerIncrementalUnit = 0; // Safe-unit view batch size for cooperative pause/yield (0 = auto default 32)
    std::uint64_t maxResidentVolumeBytesOverride = 0;
    std::uint64_t maxAutoCorMemoryBytesOverride = 0;
    std::uint64_t maxStage2MemoryBytesOverride = 0;
    bool allowUnverifiedPreview = true;
    bool enableProvisionalPreviewBeforeCor = true; // Immediate provisional preview -> auto-verify -> reuse or replay
    bool executeDeferredStage2InFinalize = true; // False -> returns PendingRecompute, publishable=false
    double autoCorSearchRangePx = 4.0;
    double autoCorFineStepPx = 0.25;
    double corReuseTolerancePx = 0.15; // Max |solved - provisional| to reuse provisional accumulation without replay
    std::vector<VerifiedHistoricalCorRecord> historicalCorRecords;
};

struct IncrementalStepResult {
    bool ok = false;
    SessionRunState state = SessionRunState::Idle;
    int newlyProcessedViews = 0;
    int newlyCompletedSlabs = 0;
    ProjectionSourceWatermark watermark;
    SessionProgress progress;
    PendingWorkReport pendingWork;
    QString errorText;
};

struct IncrementalPreviewSlice {
    bool ok = false;
    bool isProvisional = false;
    bool isFinalOfficial = false;
    CorCenterSource corCenterSource = CorCenterSource::LockedManual;
    double activeUCorPx = 0.0;
    double activeCorResidualPx = 0.0;
    double zMm = 0.0;
    int width = 0;
    int height = 0;
    int accumulatedViews = 0;
    int plannedViews = 0;
    bool recomputeInProgress = false;
    double recomputeProgress01 = 0.0;
    std::vector<float> pixels;
    QString statusNote;
    QString errorText;
};

struct IncrementalFinalizeResult {
    bool ok = false;
    bool publishable = false;
    bool reusedIncrementalWork = false;
    bool triggeredBackfillOrRecompute = false;
    bool stage2Completed = false;
    VerifiedHistoricalCorRecord confirmedHistoricalCor; // Populated ONLY when publishable && auto-COR confirmed!
    RoiValidReconCoverage coverage; // Post-COR coverage & overlap diagnostics evaluated before publish
    SessionRunState state = SessionRunState::Idle;
    SessionProgress progress;
    PendingWorkReport pendingWork;
    QString outputDir;
    QString metadataJsonPath;
    int exportedSlices = 0;
    float quantizationFloatMin = 0.0f;
    float quantizationFloatMax = 1.0f;
    QString errorText;
};

class IIncrementalReconSession {
public:
    virtual ~IIncrementalReconSession() = default;

    virtual bool open(std::shared_ptr<IProjectionSource> source,
                      const ReconRoiBox &roi,
                      const IncrementalSessionOptions &options,
                      QString *error) = 0;
    virtual IncrementalStepResult stepIncremental(const std::atomic<bool> *cancelFlag = nullptr) = 0;
    virtual IncrementalPreviewSlice getPreviewSlice(double zMm) const = 0;
    virtual IncrementalFinalizeResult finalizeAndVerify(const std::atomic<bool> *cancelFlag = nullptr) = 0;
    virtual void requestPause(const QString &reason = QString()) = 0;
    virtual bool resumeFromPause(QString *error = nullptr) = 0;
    virtual PauseYieldStatus pauseStatus() const = 0;
    virtual void abort(const QString &reason) = 0;

    virtual SessionRunState state() const = 0;
    virtual SessionProgress progress() const = 0;
    virtual PendingWorkReport pendingWork() const = 0;
};

// Serializable recon-only parameter writeback payload (B -> A communication layer).
// Strictly excludes acquisition geometry, scan projection ROI, TX stage position, and historical snapshots.
struct ReconRecipePatch {
    QString sourceRunId;
    QString scanRecipeId;
    QString reconRecipeId;
    int baseReconRecipeVersion = 0;
    FdkFilterKernel filterKernel = FdkFilterKernel::RamLak;
    ArtifactPipelineOptions artifacts;
    OutputBitDepth outputBitDepth = OutputBitDepth::UInt16;
    bool autoWindowMapping = true;
    double manualWindowMin = 0.0;
    double manualWindowMax = 0.0;
};

QJsonObject buildReconRecipePatchJson(const ReconRecipePatch &patch);
bool validateReconRecipePatchJson(const QJsonObject &obj, QString *error = nullptr);

QString poseSourceToString(PoseSource s);
PoseSource poseSourceFromString(const QString &s);
QString intensityDomainToString(IntensityDomain d);
IntensityDomain intensityDomainFromString(const QString &s);
QString corInitModeToString(CorInitMode m);
CorInitMode corInitModeFromString(const QString &s);
QString corSolveStatusToString(CorSolveStatus s);
QString corCenterSourceToString(CorCenterSource s);
QString sessionRunStateToString(SessionRunState s);
QString sessionExecutionPhaseToString(SessionExecutionPhase p);
QString resumeGranularityToString(ResumeGranularity g);

// Matches a verified historical COR record against the current scan header and converts its
// physical residual into current cropped detector output pixels (recomputing ROI coordinates).
bool matchVerifiedHistoricalCor(const ReconSessionHeader &header,
                                const std::vector<VerifiedHistoricalCorRecord> &history,
                                double *outProvisionalResidualPx,
                                VerifiedHistoricalCorRecord *outMatched = nullptr,
                                QString *outReason = nullptr);

// Build a verified historical COR record ONLY after current-scan COR is confirmed and publishable.
VerifiedHistoricalCorRecord makeVerifiedHistoricalCorRecord(const ReconSessionHeader &header,
                                                            const CorTaskRecord &corRecord,
                                                            bool sessionPublishable);

QString computeCanonicalCommittedIndexSha256(const std::vector<CommittedProjectionRecord> &records);

// Shared scale-invariant L2/L1 gradient sharpness metric (cnt * sum(|grad|^2) / sum(|grad|)^2)
// used identically by online B-side auto-COR and offline COR calibration so Half-Fan / TX-offset
// overlap amplitude shifts cannot bias COR peak selection.
double computeScaleInvariantCorSharpness(const std::vector<float> &pixels,
                                         int nx,
                                         int ny,
                                         double xMinMm,
                                         double yMinMm,
                                         double voxelWidthMm,
                                         double safeRadiusMm,
                                         double *rawGradSqOut = nullptr,
                                         double *rawTvOut = nullptr);

} // namespace ct::recon
