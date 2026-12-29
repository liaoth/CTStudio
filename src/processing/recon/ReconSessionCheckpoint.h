#pragma once

#include "processing/recon/ReconSessionTypes.h"

#include <QString>
#include <QVector>

#include <atomic>
#include <functional>
#include <utility>
#include <vector>

namespace ct::recon {

struct CheckpointSlabLayoutEntry {
    int slabIndex = 0;
    int zStart = 0;
    int zCount = 0;
    bool resident = false;
    bool completed = false;
};

struct CheckpointVolumeLayout {
    ReconModality modality = ReconModality::ConeBeam;
    int nx = 0;
    int ny = 0;
    int totalNz = 0;
    int plannedProjectionCount = 0;
    std::vector<CheckpointSlabLayoutEntry> slabs;
};

struct SessionCheckpointData {
    int schemaVersion = 1;
    QString taskId;
    QString runId;
    QString geomCalibVersion;
    QString scanSessionSha256;
    QString roiSignature;
    QString paramDigestSha256;
    SessionRunState state = SessionRunState::Idle;
    SessionExecutionPhase parkedPhase = SessionExecutionPhase::Idle;
    ResumeGranularity resumeGranularity = ResumeGranularity::FromStart;
    int processedUpToIndex = 0;
    int reusableOfficialViewsCommitted = 0;
    int completedSlabs = 0;
    int reusableOfficialSlabsCompleted = 0;
    int stage2CompletedSlabCount = 0;
    int exportedSliceCount = 0;
    int consumedProjectionCount = 0;
    QString consumedPrefixSha256;
    float exportFloatMin = 0.0f;
    float exportFloatMax = 1.0f;
    double activeUCorPx = 0.0;
    int view1AccumulatedClosedSeam = -1; // -1=unaccumulated/unknown, 0=open360, 1=closed360
    CorTaskRecord corRecord;
    CheckpointVolumeLayout layout;
    QVector<int> savedSlabIndices;
};

enum class CheckpointLoadStatus {
    NotFound = 0,
    LoadedValid,
    VersionConflict,
    CorruptFallback
};

QString makeReconRoiSignature(const ReconRoiBox &roi, const ReconGeometry &g);

// SHA-256 binding geometry, ROI, filter kernel, artifact options, TX offset, and export bit depth
// so resume strictly rejects any parameter or calibration version drift.
QString computeReconOptionsDigestSha256(const ReconSessionHeader &header,
                                        const ReconRoiBox &roi,
                                        const IncrementalSessionOptions &opts);

// Task-isolated checkpoint directory under <outputDir>/.recon_checkpoints/<sanitizedTaskId>.
QString resolveTaskCheckpointDir(const IncrementalSessionOptions &opts, const QString &runId);

bool saveSessionCheckpointAtomic(const QString &checkpointDir,
                                 const SessionCheckpointData &meta,
                                 const std::vector<std::pair<int, const std::vector<float> *>> &slabBuffers,
                                 QString *error = nullptr);

// Computes canonical SHA-256 over consumed projection records [1, consumedCount] including
// image content identity, pose, aggregation, and applied correction flags.
// Fails if source has fewer than consumedCount contiguous committed records (prefix shortened).
bool computeConsumedProjectionPrefixSha256(IProjectionSource *source,
                                           int consumedCount,
                                           QString *outSha256Hex,
                                           QString *outError = nullptr);

// Verifies that source's consumed projection prefix [1, consumedCount] matches expectedSha256Hex.
bool verifyConsumedProjectionPrefix(IProjectionSource *source,
                                    int consumedCount,
                                    const QString &expectedSha256Hex,
                                    QString *outError = nullptr);

// Shared same-process resume check across CBCT and Helical: refreshes source (catching scan_session.json
// or committed JSONL prefix mutation/truncation), validates parameter/version identity, re-verifies
// consumed projection prefix, and checks checkpoint version conflict.
bool verifyResumeSourceAndPrefix(IProjectionSource *source,
                                 const ReconSessionHeader &header,
                                 const ReconRoiBox &roi,
                                 const IncrementalSessionOptions &options,
                                 const QString &paramDigestSha256,
                                 const QString &taskCheckpointDir,
                                 const CheckpointVolumeLayout &expectedLayout,
                                 int consumedCount,
                                 const QString &consumedPrefixSha,
                                 SessionRunState *outFailState,
                                 QString *error = nullptr);

// Checks recon_session_state.json for runId/geomCalib/scanSessionSha256 drift on open.
bool checkSessionRestartStateConflict(const QString &outputDir,
                                      const ReconSessionHeader &header,
                                      QString *error = nullptr);

// Atomic all-or-nothing checkpoint loader: validates version/param digest, volume & slab layout,
// required slab set for the parked phase/progress, v2 cryptographic state-slab binding, consumed
// projection prefix consistency against current source, and every slab's byteLength+SHA-256
// BEFORE publishing staged slab buffers to outStagedSlabs (zero partial mutation on any failure).
CheckpointLoadStatus loadAndVerifySessionCheckpoint(
    const QString &checkpointDir,
    const QString &expectedRunId,
    const QString &expectedGeomVer,
    const QString &expectedSessionSha,
    const QString &expectedParamDigest,
    const CheckpointVolumeLayout &expectedLayout,
    IProjectionSource *source,
    SessionCheckpointData *outMeta,
    std::vector<std::pair<int, std::vector<float>>> *outStagedSlabs,
    QString *outReason = nullptr);

void clearSessionCheckpoint(const QString &checkpointDir);

QString sessionSliceTiffPath(const QString &outputDir, const QString &filePrefix, int sliceIndex);

// Verifies every exported slice TIFF in [0, sliceCount) exists on disk and passes strict TIFF
// header/dimension/bit-depth/strip integrity validation.
bool verifyExportedSliceFiles(const QString &outputDir,
                              const QString &filePrefix,
                              int expectedWidth,
                              int expectedHeight,
                              OutputBitDepth bitDepth,
                              int sliceCount,
                              int *outFirstInvalidSlice = nullptr,
                              QString *outError = nullptr);

struct SessionExportSliceRef {
    int zStart = 0;
    int zCount = 0;
    const std::vector<float> *volume = nullptr;
};

// Verifies both TIFF structural integrity AND exact per-pixel content parity against the expected
// float32 slice buffer + quantization window [floatMin, floatMax] + output bit depth.
bool verifyExportedSliceMatchesVolume(const QString &path,
                                      const float *expectedSlicePixels,
                                      int nx,
                                      int ny,
                                      float floatMin,
                                      float floatMax,
                                      OutputBitDepth bitDepth,
                                      QString *outError = nullptr);

// Verifies every exported slice TIFF in [0, sliceCount) matches structure AND exact pixel content
// of the verified volume slabs under [floatMin, floatMax] + bitDepth.
bool verifyExportedSliceFilesMatchVolume(const QString &outputDir,
                                         const QString &filePrefix,
                                         int expectedWidth,
                                         int expectedHeight,
                                         OutputBitDepth bitDepth,
                                         float floatMin,
                                         float floatMax,
                                         const std::vector<SessionExportSliceRef> &slabs,
                                         int sliceCount,
                                         int *outFirstInvalidSlice = nullptr,
                                         QString *outError = nullptr);

enum class SessionExportOutcome {
    Completed = 0,
    Paused,
    Failed
};

// Shared FinalExport writer + pre-resume/pre-publish TIFF verifier for both CBCT and Helical sessions.
// Verifies any previously exported slices [0, *ioExportedSliceCount) on disk before skipping (rewinding
// to the first missing/corrupt slice so it is cleanly re-exported from verified volume buffers), supports
// cooperative pause between slices, and verifies all [0, totalNz) TIFFs on disk before reporting Completed.
SessionExportOutcome exportAndVerifySessionSlices(
    const QString &outputDir,
    const ReconExportOptions &exportOpts,
    int nx,
    int ny,
    int totalNz,
    double voxelSizeMm,
    const std::vector<SessionExportSliceRef> &slabs,
    int *ioExportedSliceCount,
    float *ioExportFloatMin,
    float *ioExportFloatMax,
    const std::atomic<bool> *pauseRequested,
    const std::function<bool(int exportedSoFar, QString *outErr)> &onPauseAtSlice,
    QString *outError = nullptr);

} // namespace ct::recon
