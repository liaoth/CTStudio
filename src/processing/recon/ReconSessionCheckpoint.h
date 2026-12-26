#pragma once

#include "processing/recon/ReconSessionTypes.h"

#include <QString>
#include <QVector>

#include <functional>
#include <utility>
#include <vector>

namespace ct::recon {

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

CheckpointLoadStatus loadAndVerifySessionCheckpoint(
    const QString &checkpointDir,
    const QString &expectedRunId,
    const QString &expectedGeomVer,
    const QString &expectedSessionSha,
    const QString &expectedParamDigest,
    SessionCheckpointData *outMeta,
    const std::function<bool(int slabIdx, const std::vector<float> &data)> &onSlabLoaded,
    QString *outReason = nullptr);

void clearSessionCheckpoint(const QString &checkpointDir);

} // namespace ct::recon
