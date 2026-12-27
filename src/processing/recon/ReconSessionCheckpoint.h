#pragma once

#include "processing/recon/ReconSessionTypes.h"

#include <QString>
#include <QVector>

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
    float exportFloatMin = 0.0f;
    float exportFloatMax = 1.0f;
    double activeUCorPx = 0.0;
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

// Atomic all-or-nothing checkpoint loader: validates version/param digest, volume & slab layout,
// required slab set for the parked phase/progress, uniqueness/bounds, and every slab's byteLength+SHA-256
// BEFORE publishing staged slab buffers to outStagedSlabs (zero partial mutation on any failure).
CheckpointLoadStatus loadAndVerifySessionCheckpoint(
    const QString &checkpointDir,
    const QString &expectedRunId,
    const QString &expectedGeomVer,
    const QString &expectedSessionSha,
    const QString &expectedParamDigest,
    const CheckpointVolumeLayout &expectedLayout,
    SessionCheckpointData *outMeta,
    std::vector<std::pair<int, std::vector<float>>> *outStagedSlabs,
    QString *outReason = nullptr);

void clearSessionCheckpoint(const QString &checkpointDir);

} // namespace ct::recon
