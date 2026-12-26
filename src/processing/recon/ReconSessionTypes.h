#pragma once

#include "processing/recon/ReconTypes.h"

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
    DarkFlatCorrected,
    LineIntegral
};

enum class ZReferenceConvention {
    FirstFrame = 0,
    Midpoint
};

enum class SessionRunState {
    Idle = 0,
    Active,
    Finalizing,
    Completed,
    Aborted,
    Conflict,
    Failed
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

struct DetectorModeDescriptor {
    QString model;
    QString modeId;
    int binX = 1;
    int binY = 1;
    int rawWidth = 0;
    int rawHeight = 0;
    double pixelWidthMm = 0.139;
    double pixelHeightMm = 0.139;
    double configuredFrameRateHz = 0.0;

    // Post-readout DetectorImageMap (applied before writing committed projections)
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
    double corResidualPx = 0.0;
    double detectorTiltDeg = 0.0;

    // Maps raw detector pixel-center coordinate (uRaw, vRaw) through clockwise rotation,
    // flipX/flipY, and ROI crop into output projection pixel-center coordinate.
    void mapRawToOutput(double uRaw, double vRaw, double *outU, double *outV) const noexcept {
        const int turns = ((clockwiseDegrees / 90) % 4 + 4) % 4;
        const double rw = static_cast<double>(std::max(1, rawWidth) - 1);
        const double rh = static_cast<double>(std::max(1, rawHeight) - 1);
        double u = uRaw;
        double v = vRaw;
        double rotW = rw;
        double rotH = rh;
        if (turns == 1) {
            const double nu = rh - vRaw;
            const double nv = uRaw;
            u = nu;
            v = nv;
            rotW = rh;
            rotH = rw;
        } else if (turns == 2) {
            u = rw - uRaw;
            v = rh - vRaw;
        } else if (turns == 3) {
            const double nu = vRaw;
            const double nv = rw - uRaw;
            u = nu;
            v = nv;
            rotW = rh;
            rotH = rw;
        }
        if (flipX) u = rotW - u;
        if (flipY) v = rotH - v;
        if (outU) *outU = u - static_cast<double>(roiX);
        if (outV) *outV = v - static_cast<double>(roiY);
    }

    // Verifies principalPointOutputPx matches DetectorImageMap(opticalPrincipalPointRawPx)
    // so optical principal point and crop offset are never double-counted.
    bool validatePrincipalPointMapping(QString *error, double tolPx = 1e-3) const {
        if (rawWidth <= 0 || rawHeight <= 0 || roiW <= 0 || roiH <= 0) {
            if (error) *error = QStringLiteral("Invalid detector raw/ROI dimensions in scan_session.json");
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

    // Maps measured SZ coordinate to fixed object-space source Z (mm), locking origin to planned scan.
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

    // Nominal source Z for 0-based view index k in the fixed global coordinate system.
    double nominalSourceZForView(int viewIdx0Based, int plannedTotalFrames, int projsPerTurn) const noexcept {
        const double dzPerFrame = plannedPitchMmPerTurn / static_cast<double>(std::max(1, projsPerTurn));
        const double dirSign = (helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
        if (zReferenceConvention == ZReferenceConvention::FirstFrame) {
            return dirSign * dzPerFrame * static_cast<double>(viewIdx0Based);
        }
        const double kRef = 0.5 * static_cast<double>(std::max(1, plannedTotalFrames));
        return dirSign * dzPerFrame * (static_cast<double>(viewIdx0Based) - kRef);
    }
};

// All thresholds default to 0.0 (disabled until configured from field calibration or session JSON).
// Never hardcode example tolerances as device defaults.
struct SessionValidationPolicy {
    double txDriftToleranceMm = 0.0;
    double szDzSyncToleranceMm = 0.0;
    double angleDeviationToleranceDeg = 0.0;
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
    double sodMm = 0.0;
    double sddMm = 0.0;
    TxOffsetConfig txOffset;
    PoseSource txPoseSource = PoseSource::Unknown;
    bool txPoseTrusted = false;
    DetectorModeDescriptor detector;

    // Intensity & storage
    IntensityDomain intensityDomain = IntensityDomain::RawCounts;
    QString pixelType = QStringLiteral("UInt16");
    QString storageContainer = QStringLiteral("raw");
    bool bigEndian = false;
    int headerBytes = 0;
    int validBits = 16;
    AppliedCorrectionsFlags appliedCorrections;
    SessionDarkFlatSpec darkFlat;
    SessionValidationPolicy validationPolicy;

    // Builds base ReconGeometry (planned counts, optical principal point + COR residual, TX tau).
    ReconGeometry toBaseReconGeometry() const;
};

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

    bool isPoseOfficiallyTrusted() const noexcept {
        return poseSource == PoseSource::Measured && poseTrusted;
    }

    // Strict duplicate equality check covering pose trust, source frames, aggregation version,
    // and all data interpretation fields.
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
               poseTrusted == o.poseTrusted;
    }
};

// Watermark owned strictly by IProjectionSource (Committed state ONLY; no Processed state).
struct ProjectionSourceWatermark {
    int plannedCount = 0;
    int committedUniqueCount = 0;
    int committedContiguousCount = 0; // Largest k >= 0 where 1..k are all committed
    int maxSeenIndex = 0;
    QVector<int> missingIndices;      // Missing indices in [1..maxSeenIndex]
    int untrustedPoseCount = 0;
    int outOfTolerancePoseCount = 0;
    bool hasConflict = false;
    QString conflictReason;
    bool ignoredTrailingPartialLine = false;
    bool finalManifestPresent = false;
    SessionRunState finalManifestState = SessionRunState::Active;
    QString finalManifestAbortReason;
};

// Progress owned strictly by each independent IIncrementalReconSession (decoupled from source).
struct SessionProgress {
    int processedUpToIndex = 0;            // 1-based highest projection committed to recon state
    int reusableOfficialViewsCommitted = 0; // Views accumulated into official-quality resident volume during Active scan
    int completedSlabs = 0;
    int totalSlabs = 0;
    int reusableOfficialSlabsCompleted = 0; // Helical Z-slabs completed to official quality during Active scan
};

struct PendingWorkReport {
    bool requiresFullRecompute = false;
    QVector<int> pendingSlabIndices; // Slabs not resident in memory during Active scan, to backfill in finalize
    QStringList deferredArtifacts;   // Full-scan-only artifacts deferred to finalize (RAR/iBHC/MAR/auto-COR)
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

    // Independently verifies session_final.json + scan_session.json hash + canonical deduplicated
    // index digest + file byteLength/sha256 + completeness + pose trust (NEVER blindly trusts publishable).
    virtual FinalManifestVerification verifyFinalManifestIntegrity(bool verifyImageFilesSha256 = true) const = 0;
};

struct IncrementalSessionOptions {
    ReconExportOptions exportOpts;
    ArtifactPipelineOptions artifacts;
    HardwareProfile hardwareProfile = HardwareProfile::Balanced;
    std::uint64_t maxResidentVolumeBytesOverride = 0; // 0 = auto from HardwareSchedule; >0 for tests/low-VRAM cap
    bool allowUnverifiedPreview = true;               // Permits preview slices when poses are untrusted (never publishable)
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
    bool isFinalOfficial = false; // False during Active scan or when unverified/deferred artifacts pending
    double zMm = 0.0;
    int width = 0;
    int height = 0;
    int accumulatedViews = 0;
    int plannedViews = 0;
    std::vector<float> pixels;
    QString statusNote;
    QString errorText;
};

struct IncrementalFinalizeResult {
    bool ok = false;
    bool publishable = false;
    bool reusedIncrementalWork = false;
    bool triggeredBackfillOrRecompute = false;
    SessionRunState state = SessionRunState::Idle;
    SessionProgress progress;
    PendingWorkReport pendingWork;
    QString outputDir;
    QString metadataJsonPath;
    int exportedSlices = 0;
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
    virtual void abort(const QString &reason) = 0;

    virtual SessionRunState state() const = 0;
    virtual SessionProgress progress() const = 0;
    virtual PendingWorkReport pendingWork() const = 0;
};

QString poseSourceToString(PoseSource s);
PoseSource poseSourceFromString(const QString &s);
QString intensityDomainToString(IntensityDomain d);
IntensityDomain intensityDomainFromString(const QString &s);
QString sessionRunStateToString(SessionRunState s);

// Computes canonical deduplicated index SHA-256 matching recon_session_v1_protocol.md Section 5.
QString computeCanonicalCommittedIndexSha256(const std::vector<CommittedProjectionRecord> &records);

} // namespace ct::recon
