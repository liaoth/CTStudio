#pragma once

// Widget-free automated multi-scan CT batch reconstruction queue (Helical & CBCT).
// Strictly Qt6::Core / Qt6::Gui only (NO QWidget, NO LEAP headers).

#include "processing/recon/ReconSessionExportBridge.h"
#include "processing/recon/ReconTypes.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <vector>

namespace ct::recon {

enum class BatchQueueOutputMode {
    UnifiedRoot = 0,      // <unifiedOutputRoot>/<scanName>/
    SiblingDirectory = 1  // <parentOfScan>/<scanName>_recon/
};

enum class BatchQueueItemState {
    Pending = 0,
    Scanning = 1,
    CalibratingCor = 2,
    Reconstructing = 3,
    Completed = 4,
    Skipped = 5,
    Failed = 6,
    Canceled = 7
};

struct BatchQueueItem {
    QString inputDir;
    QString displayName;
    bool enabled = true;
    QString outputDir;
    BatchQueueItemState state = BatchQueueItemState::Pending;

    // Independent per-item automatic vs manual controls
    bool hasMetadataFile = false;   // False for headerless TIFF/RAW until user supplies geometry
    bool useCustomGeometry = false; // Use `customGeometry` (including modality & RAW settings) instead of auto-scan
    ReconGeometry customGeometry;
    ReconCenterPolicy centerPolicy = ReconCenterPolicy::AutoCalibrate; // AutoCalibrate / AcquisitionGeometryDirect / ManualFixed
    bool autoCor = true;            // When centerPolicy==AutoCalibrate: false -> use `manualCorPx` directly without auto COR calibration
    double manualCorPx = 0.0;
    bool autoRoi = true;            // False -> use `manualRoi` directly without 4-angle auto ROI
    ReconRoiBox manualRoi;

    // Confirmed dataset kind & immutable ctstudio-recon-session/v1 archive identity.
    ExpectedDatasetKind expectedDatasetKind = ExpectedDatasetKind::Unconfirmed;
    QString expectedSessionV1RunId;
    QString expectedSessionV1Sha256;

    SessionV1ExpectedIdentity expectedIdentity() const {
        return {expectedSessionV1RunId, expectedSessionV1Sha256, expectedDatasetKind};
    }

    ReconModality inferredModality = ReconModality::Helical;
    int frameCount = 0;
    QString volumeDimsText;
    double initialCorPx = 0.0;
    double calibratedCorPx = 0.0;
    double initialVCenterPx = 0.0;
    double calibratedVCenterPx = 0.0;
    double corZMm = 0.0;
    bool usedFallbackCor = false;
    QString centerSourceText;
    int vCenterSearchCalls = 0;
    int corSearchCalls = 0;
    ReconRoiBox usedRoi;
    double axialRayReachMinMm = 0.0;
    double axialRayReachMaxMm = 0.0;
    int uncoveredSliceCount = 0;
    QString coverageSummaryText;

    int slicesWritten = 0;
    int slicesSkipped = 0;
    int totalSlices = 0;
    double elapsedSec = 0.0;
    QString backendUsed;
    QString summaryText;
    QString errorText;

    // Reset per-run execution outputs & diagnostics while preserving confirmed archive identity,
    // operator recipe/overrides, and output policy.
    void clearRunOutputs() {
        errorText.clear();
        summaryText.clear();
        centerSourceText.clear();
        usedFallbackCor = false;
        vCenterSearchCalls = 0;
        corSearchCalls = 0;
        calibratedCorPx = 0.0;
        calibratedVCenterPx = 0.0;
        usedRoi = {};
        slicesWritten = 0;
        slicesSkipped = 0;
        totalSlices = 0;
        elapsedSec = 0.0;
        backendUsed.clear();
        volumeDimsText.clear();
        axialRayReachMinMm = 0.0;
        axialRayReachMaxMm = 0.0;
        uncoveredSliceCount = 0;
        coverageSummaryText.clear();
    }
};

struct BatchQueueOptions {
    BatchQueueOutputMode outputMode = BatchQueueOutputMode::UnifiedRoot;
    QString unifiedOutputRoot;

    // 4-angle overlapped silhouette ROI expansion (+5% X/Y and +10% Z by default,
    // with extra bottom cushion to ensure full workpiece-platform interface coverage).
    double expandXYFrac = 0.05;
    double expandZFrac = 0.10;

    // High-accuracy two-stage COR calibration (1x full-res fine sweep + sub-pixel parabolic fit)
    bool useHighestAccuracyCor = true;
    bool fallbackToHeaderCorOnFailure = false;
    CorSearchOptions corTemplate;

    // Shared export & preprocessing templates inherited from the studio
    ReconExportOptions exportTemplate;
    DarkFlatConfig darkFlatTemplate;
    ArtifactPipelineOptions artifactsTemplate;
    FdkFilterKernel cbctFilterKernel = FdkFilterKernel::RamLak;
    ProjectorModel cbctProjectorModel = ProjectorModel::SeparableFootprint;
    ShortScanMode cbctShortScanMode = ShortScanMode::Auto;
    bool cbctOffsetScan = false;

    HardwareProfile hardwareProfile = HardwareProfile::AutoMaximize;
    HardwareOverrides hardwareOverrides;
    ReconBackendKind preferredBackend = ReconBackendKind::Auto;

    // When true, only items currently in Failed / Canceled / Pending states are executed.
    bool retryFailedOnly = false;
};

struct BatchQueueSummary {
    int totalItems = 0;
    int enabledItems = 0;
    int completedItems = 0;
    int failedItems = 0;
    int skippedItems = 0;
    bool canceled = false;
    double totalElapsedSec = 0.0;
    QString summaryJsonPath;
    std::vector<BatchQueueItem> items;
};

struct BatchQueueProgress {
    int currentIndex = -1;
    int totalEnabled = 0;
    int completedCount = 0;
    BatchQueueItemState itemState = BatchQueueItemState::Pending;
    QString stageText;
    ReconProgress itemProgress;
};

using BatchQueueItemUpdatedCallback = std::function<void(int index, const BatchQueueItem &item)>;
using BatchQueueProgressCallback = std::function<void(const BatchQueueProgress &progress)>;
using BatchQueuePreviewCallback = std::function<void(int index, const ReconSliceResult &previewSlice,
                                                     const OrthogonalScoutResult &scouts,
                                                     const ReconRoiBox &roi,
                                                     double corPx)>;

// Recursively discovers valid CT scan directories under `rootDir` (max depth 3),
// handling parent folders that contain `Projection Data/` or `Projections/` without
// double-adding the inner projection subfolder.
QStringList discoverScanDirectories(const QString &rootDir, int maxDepth = 3);

// Resolves a collision-free output directory for `inputDir`.
// `usedLowerPaths` tracks already-assigned output paths (case-insensitive on Windows).
QString resolveBatchItemOutputDir(const QString &inputDir,
                                  BatchQueueOutputMode mode,
                                  const QString &unifiedOutputRoot,
                                  QStringList *usedLowerPaths);

// Extracts the outer workpiece silhouette ROI from the 4-angle overlapped Max-Envelope
// views (0°+180° Y-Z and 90°+270° X-Z aligned at `corPx`), expands X/Y by `expandXYFrac`
// (+5% default) and Z by `expandZFrac` (+10% default, with extra bottom margin for platform
// interface safety), clamps to radius-adjusted physical scan bounds, and optionally returns
// the optimal high-detail Z height (`bestCorZMmOut`) for COR calibration.
ReconRoiBox computeExpandedFourAngleRoi(const OrthogonalScoutResult &scouts,
                                        const ReconRoiBox &fallbackRoi,
                                        double corPx,
                                        double expandXYFrac = 0.05,
                                        double expandZFrac = 0.10,
                                        double *bestCorZMmOut = nullptr,
                                        const ReconGeometry *geomHint = nullptr);

// Atomically writes `batch_recon_summary.json` using QSaveFile.
bool writeBatchQueueSummaryJson(const QString &jsonPath,
                                const BatchQueueSummary &summary,
                                QString *error = nullptr);

// Executes the unattended sequential batch CT reconstruction pipeline:
//   Scan metadata -> Dark/Air -> 4-angle Scouts -> High-Accuracy COR ->
//   COR-aligned 4-angle +5% Expanded ROI -> Center-Slice Preview -> Full Volume Export ->
//   Cache flush -> Failure isolation & Summary JSON.
BatchQueueSummary runReconBatchQueue(std::vector<BatchQueueItem> items,
                                     const BatchQueueOptions &options,
                                     const std::atomic<bool> *cancelFlag = nullptr,
                                     const BatchQueueItemUpdatedCallback &itemUpdatedCb = nullptr,
                                     const BatchQueueProgressCallback &progressCb = nullptr,
                                     const BatchQueuePreviewCallback &previewCb = nullptr);

// Returns a thread-safe JSON snapshot of the most recent batch queue run for diagnostics.
QJsonObject lastBatchQueueDiagnosticSnapshot();

QString batchQueueItemStateCode(BatchQueueItemState state);

} // namespace ct::recon
