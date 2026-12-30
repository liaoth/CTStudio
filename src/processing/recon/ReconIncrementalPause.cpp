#include "processing/recon/HelicalIncrementalSession.h"
#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/ReconSessionCheckpoint.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <algorithm>
#include <cstring>

namespace ct::recon {
namespace {

CheckpointVolumeLayout buildLeapLayout(const ReconSessionHeader &header,
                                       int nx, int ny, int totalNz,
                                       const auto &slabs,
                                       int processedViews) {
    CheckpointVolumeLayout vl;
    vl.modality = ReconModality::ConeBeam;
    vl.nx = nx;
    vl.ny = ny;
    vl.totalNz = totalNz;
    vl.plannedProjectionCount = header.plannedProjectionCount;
    vl.slabs.reserve(slabs.size());
    for (const auto &sp : slabs) {
        CheckpointSlabLayoutEntry e;
        e.slabIndex = sp.slabIndex;
        e.zStart = sp.zStart;
        e.zCount = sp.zCount;
        e.resident = sp.resident;
        e.completed = !sp.accumVolume.empty() && processedViews >= header.plannedProjectionCount;
        vl.slabs.push_back(e);
    }
    return vl;
}

CheckpointVolumeLayout buildHelicalLayout(const ReconSessionHeader &header,
                                          int nx, int ny, int totalNz,
                                          const auto &slabs) {
    CheckpointVolumeLayout vl;
    vl.modality = ReconModality::Helical;
    vl.nx = nx;
    vl.ny = ny;
    vl.totalNz = totalNz;
    vl.plannedProjectionCount = header.plannedProjectionCount;
    vl.slabs.reserve(slabs.size());
    for (const auto &sp : slabs) {
        CheckpointSlabLayoutEntry e;
        e.slabIndex = sp.slabIndex;
        e.zStart = sp.zStart;
        e.zCount = sp.zCount;
        e.resident = true;
        e.completed = sp.completed;
        vl.slabs.push_back(e);
    }
    return vl;
}

} // namespace

// ============================================================================
// LeapIncrementalReconSession — cooperative pause / yield / resume / checkpoint
// ============================================================================

void LeapIncrementalReconSession::resetLiveStateForFallback() {
    progress_.processedUpToIndex = 0;
    progress_.reusableOfficialViewsCommitted = 0;
    progress_.completedSlabs = 0;
    progress_.reusableOfficialSlabsCompleted = 0;
    stage2CompletedSlabCount_ = 0;
    exportedSliceCount_ = 0;
    consumedProjectionCount_ = 0;
    consumedPrefixSha256_.clear();
    exportFloatMin_ = 0.0f; exportFloatMax_ = 1.0f;
    view1AccumulatedClosedSeam_ = -1;
    for (auto &sp : slabs_) {
        if (sp.resident) {
            sp.accumVolume.assign(static_cast<std::size_t>(sp.zCount) * ny_ * nx_, 0.0f);
        } else {
            sp.accumVolume.clear();
        }
    }
}

bool LeapIncrementalReconSession::tryRestoreCheckpointOnOpen(QString *error) {
    paramDigestSha256_ = computeReconOptionsDigestSha256(header_, roi_, options_);
    pauseStatus_.taskCheckpointDir = resolveTaskCheckpointDir(options_, header_.runId);
    if (pauseStatus_.taskCheckpointDir.isEmpty()) return true;

    const CheckpointVolumeLayout expectedLayout =
        buildLeapLayout(header_, nx_, ny_, totalNz_, slabs_, 0);
    SessionCheckpointData ckMeta;
    std::vector<std::pair<int, std::vector<float>>> stagedSlabs;
    QString ckReason;
    const auto ckSt = loadAndVerifySessionCheckpoint(
        pauseStatus_.taskCheckpointDir, header_.runId, header_.geomCalibVersion,
        header_.rawSessionSha256, paramDigestSha256_, expectedLayout, source_.get(),
        &ckMeta, &stagedSlabs, &ckReason);
    if (ckSt == CheckpointLoadStatus::VersionConflict) {
        resetLiveStateForFallback();
        finalizeTerminalStateLocked(SessionRunState::Conflict);
        if (error) *error = ckReason;
        return false;
    }
    if (ckSt == CheckpointLoadStatus::LoadedValid) {
        resetLiveStateForFallback();
        for (auto &kv : stagedSlabs) {
            for (auto &sp : slabs_) {
                if (sp.slabIndex == kv.first) {
                    sp.accumVolume = std::move(kv.second);
                    sp.resident = true;
                    break;
                }
            }
        }
        evaluatePendingWork();
        progress_.processedUpToIndex = ckMeta.processedUpToIndex;
        progress_.reusableOfficialViewsCommitted = ckMeta.reusableOfficialViewsCommitted;
        progress_.completedSlabs = ckMeta.completedSlabs;
        progress_.corRecord = ckMeta.corRecord;
        if (ckMeta.activeUCorPx > 0.0) geom_.uCorPx = ckMeta.activeUCorPx;
        stage2CompletedSlabCount_ = ckMeta.stage2CompletedSlabCount;
        exportedSliceCount_ = ckMeta.exportedSliceCount;
        consumedProjectionCount_ = ckMeta.consumedProjectionCount;
        consumedPrefixSha256_ = ckMeta.consumedPrefixSha256;
        exportFloatMin_ = ckMeta.exportFloatMin; exportFloatMax_ = ckMeta.exportFloatMax;
        view1AccumulatedClosedSeam_ = ckMeta.view1AccumulatedClosedSeam;
        if (ckMeta.parkedPhase == SessionExecutionPhase::FinalExport) {
            pendingWork_.requiresFullRecompute = false;
            pendingWork_.deferredArtifacts.clear();
            pendingWork_.pendingSlabIndices.clear();
            int firstBad = -1;
            if (exportedSliceCount_ > 0 && !options_.exportOpts.outputDir.trimmed().isEmpty()) {
                std::vector<SessionExportSliceRef> refs;
                refs.reserve(slabs_.size());
                for (const auto &sp : slabs_) refs.push_back({sp.zStart, sp.zCount, &sp.accumVolume});
                if (!verifyExportedSliceFilesMatchVolume(options_.exportOpts.outputDir, options_.exportOpts.filePrefix,
                                                         nx_, ny_, options_.exportOpts.bitDepth, exportFloatMin_,
                                                         exportFloatMax_, refs, exportedSliceCount_, &firstBad)) {
                    exportedSliceCount_ = std::max(0, firstBad);
                }
            }
        }
        pauseStatus_.parkedPhase = ckMeta.parkedPhase;
        pauseStatus_.resumeGranularity = ckMeta.resumeGranularity;
        pauseStatus_.checkpointPersisted = true;
        pauseStatus_.checkpointError.clear();
    } else if (ckSt == CheckpointLoadStatus::CorruptFallback) {
        resetLiveStateForFallback();
        if (QFileInfo(QDir(pauseStatus_.taskCheckpointDir).filePath(QStringLiteral("checkpoint.json"))).isFile()) {
            clearSessionCheckpoint(pauseStatus_.taskCheckpointDir);
        }
        pauseStatus_.resumeGranularity = ResumeGranularity::FromStart;
        pauseStatus_.checkpointPersisted = false;
        pauseStatus_.checkpointError = ckReason;
    }
    return true;
}

void LeapIncrementalReconSession::finalizeTerminalStateLocked(SessionRunState terminalState) {
    std::lock_guard<std::mutex> lk(pauseMutex_);
    state_.store(terminalState, std::memory_order_release);
    pauseRequested_.store(false, std::memory_order_release);
    pauseStatus_.pauseRequested = false;
    pauseStatus_.paused = false;
    pauseStatus_.nonInterruptiblePhaseActive = false;
    pauseStatus_.currentPhase = (terminalState == SessionRunState::Completed)
                                    ? SessionExecutionPhase::Completed
                                    : SessionExecutionPhase::Idle;
}

void LeapIncrementalReconSession::requestPause(const QString &reason) {
    std::lock_guard<std::mutex> lk(pauseMutex_);
    SessionRunState cur = state_.load(std::memory_order_acquire);
    if (isTerminalState(cur)) {
        return;
    }
    if (!pauseRequested_.load(std::memory_order_relaxed)) {
        pauseRequestedAt_ = std::chrono::steady_clock::now();
    }
    pauseRequested_.store(true, std::memory_order_release);
    pauseStatus_.pauseRequested = true;
    pauseStatus_.pauseReason =
        reason.isEmpty() ? QStringLiteral("Yield requested for higher-priority online scan") : reason;
    while (cur == SessionRunState::Active || cur == SessionRunState::Finalizing ||
           cur == SessionRunState::WaitingForCor) {
        if (state_.compare_exchange_weak(cur, SessionRunState::Pausing,
                                         std::memory_order_acq_rel, std::memory_order_acquire)) {
            break;
        }
        if (isTerminalState(cur)) {
            pauseRequested_.store(false, std::memory_order_release);
            pauseStatus_.pauseRequested = false;
            return;
        }
    }
}

bool LeapIncrementalReconSession::resumeFromPause(QString *error) {
    const SessionRunState cur = loadState();
    if (isTerminalState(cur)) {
        if (error) *error = QStringLiteral("Cannot resume session in terminal state: %1").arg(sessionRunStateToString(cur));
        return false;
    }
    if (cur != SessionRunState::Paused && cur != SessionRunState::Pausing &&
        !pauseRequested_.load(std::memory_order_acquire)) {
        return true;
    }
    if (!source_) {
        if (error) *error = QStringLiteral("Cannot resume: null projection source");
        return false;
    }
    const CheckpointVolumeLayout expectedLayout =
        buildLeapLayout(header_, nx_, ny_, totalNz_, slabs_, progress_.processedUpToIndex);
    SessionRunState failState = SessionRunState::Conflict;
    if (!verifyResumeSourceAndPrefix(source_.get(), header_, roi_, options_, paramDigestSha256_,
                                     pauseStatus_.taskCheckpointDir, expectedLayout,
                                     consumedProjectionCount_, consumedPrefixSha256_, &failState, error)) {
        finalizeTerminalStateLocked(failState);
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(pauseMutex_);
        if (isTerminalState(state_.load(std::memory_order_acquire))) {
            if (error) *error = QStringLiteral("Cannot resume: session entered terminal state concurrently");
            return false;
        }
        pauseRequested_.store(false, std::memory_order_release);
        pauseStatus_.pauseRequested = false;
        pauseStatus_.paused = false;
        pauseStatus_.gpuResourcesReleased = false;
        const bool corPending =
            (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
             progress_.corRecord.status == CorSolveStatus::FailedLowConfidence);
        state_.store(corPending ? SessionRunState::WaitingForCor : SessionRunState::Active,
                     std::memory_order_release);
    }
    writeStateFile(QStringLiteral("Resumed from cooperative pause"));
    return true;
}

PauseYieldStatus LeapIncrementalReconSession::pauseStatus() const {
    std::lock_guard<std::mutex> lk(pauseMutex_);
    return pauseStatus_;
}

void LeapIncrementalReconSession::setCurrentPhase(SessionExecutionPhase phase, bool nonInterruptible, const QString &note) {
    std::lock_guard<std::mutex> lk(pauseMutex_);
    pauseStatus_.currentPhase = phase;
    pauseStatus_.nonInterruptiblePhaseActive = nonInterruptible;
    pauseStatus_.nonInterruptibleNote = note;
}

bool LeapIncrementalReconSession::saveCurrentCheckpoint(SessionExecutionPhase phase,
                                                        ResumeGranularity gran,
                                                        SessionRunState persistState,
                                                        QString *error,
                                                        int *outConsumedCount,
                                                        QString *outConsumedPrefixSha) const {
    const bool hasAnyWork = (progress_.processedUpToIndex > 0 || progress_.completedSlabs > 0 ||
                             stage2CompletedSlabCount_ > 0 || exportedSliceCount_ > 0);
    int consumedCount = 0;
    if (hasAnyWork) {
        if (phase == SessionExecutionPhase::FinalExport || stage2CompletedSlabCount_ > 0 ||
            progress_.completedSlabs >= static_cast<int>(slabs_.size()) ||
            progress_.processedUpToIndex >= header_.plannedProjectionCount) {
            consumedCount = header_.plannedProjectionCount;
        } else {
            consumedCount = std::min(header_.plannedProjectionCount, progress_.processedUpToIndex + 1);
        }
    }
    QString prefixSha;
    if (!computeConsumedProjectionPrefixSha256(source_.get(), consumedCount, &prefixSha, error)) {
        return false;
    }
    if (outConsumedCount) *outConsumedCount = consumedCount;
    if (outConsumedPrefixSha) *outConsumedPrefixSha = prefixSha;
    if (pauseStatus_.taskCheckpointDir.trimmed().isEmpty()) return true;

    SessionCheckpointData meta;
    meta.taskId = options_.taskId.trimmed().isEmpty() ? header_.runId : options_.taskId.trimmed();
    meta.runId = header_.runId;
    meta.geomCalibVersion = header_.geomCalibVersion;
    meta.scanSessionSha256 = header_.rawSessionSha256;
    meta.roiSignature = makeReconRoiSignature(roi_, geom_);
    meta.paramDigestSha256 = paramDigestSha256_;
    meta.state = persistState;
    meta.parkedPhase = phase;
    meta.resumeGranularity = gran;
    meta.processedUpToIndex = progress_.processedUpToIndex;
    meta.reusableOfficialViewsCommitted = progress_.reusableOfficialViewsCommitted;
    meta.completedSlabs = progress_.completedSlabs;
    meta.stage2CompletedSlabCount = stage2CompletedSlabCount_;
    meta.exportedSliceCount = exportedSliceCount_;
    meta.consumedProjectionCount = consumedCount;
    meta.consumedPrefixSha256 = prefixSha;
    meta.exportFloatMin = exportFloatMin_; meta.exportFloatMax = exportFloatMax_;
    meta.activeUCorPx = geom_.uCorPx; meta.view1AccumulatedClosedSeam = view1AccumulatedClosedSeam_;
    meta.corRecord = progress_.corRecord;
    meta.layout = buildLeapLayout(header_, nx_, ny_, totalNz_, slabs_, progress_.processedUpToIndex);

    std::vector<std::pair<int, const std::vector<float> *>> bufs;
    if (hasAnyWork) {
        bufs.reserve(slabs_.size());
        for (const auto &sp : slabs_) {
            if (!sp.accumVolume.empty()) {
                bufs.emplace_back(sp.slabIndex, &sp.accumVolume);
            }
        }
    }
    return saveSessionCheckpointAtomic(pauseStatus_.taskCheckpointDir, meta, bufs, error);
}

bool LeapIncrementalReconSession::parkAtSafeBoundary(SessionExecutionPhase phase,
                                                     ResumeGranularity gran,
                                                     const QString &note,
                                                     QString *outError) {
    {
        std::lock_guard<std::mutex> lk(pauseMutex_);
        if (isTerminalState(state_.load(std::memory_order_acquire))) {
            if (outError) *outError = QStringLiteral("Session entered terminal state before pause completed");
            return false;
        }
        // Keep state_ at Pausing until checkpoint commit succeeds! GPU RAII scopes have already exited.
        state_.store(SessionRunState::Pausing, std::memory_order_release);
        pauseStatus_.gpuResourcesReleased = true;
        pauseStatus_.checkpointPersisted = false;
        pauseStatus_.nonInterruptiblePhaseActive = false;
        pauseStatus_.currentPhase = SessionExecutionPhase::Idle;
    }

    QString ckErr;
    int savedConsumedCount = 0;
    QString savedPrefixSha;
    const bool ckOk = saveCurrentCheckpoint(phase, gran, SessionRunState::Paused, &ckErr,
                                            &savedConsumedCount, &savedPrefixSha);
    if (ckOk) {
        consumedProjectionCount_ = savedConsumedCount;
        consumedPrefixSha256_ = savedPrefixSha;
    }
    if (!ckOk) {
        {
            std::lock_guard<std::mutex> lk(pauseMutex_);
            pauseStatus_.gpuResourcesReleased = true;
            pauseStatus_.checkpointPersisted = false;
            pauseStatus_.paused = false;
            pauseStatus_.checkpointError = ckErr;
        }
        finalizeTerminalStateLocked(SessionRunState::Failed);
        if (outError) *outError = ckErr;
        writeStateFile(QStringLiteral("Pause checkpoint persistence failed: %1").arg(ckErr));
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(pauseMutex_);
        if (isTerminalState(state_.load(std::memory_order_acquire))) {
            if (outError) *outError = QStringLiteral("Session entered terminal state concurrently during pause");
            return false;
        }
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - pauseRequestedAt_)
                              .count();
        state_.store(SessionRunState::Paused, std::memory_order_release);
        pauseStatus_.paused = true;
        pauseStatus_.gpuResourcesReleased = true;
        pauseStatus_.checkpointPersisted = true;
        pauseStatus_.checkpointError.clear();
        pauseStatus_.nonInterruptiblePhaseActive = false;
        pauseStatus_.currentPhase = SessionExecutionPhase::Idle;
        pauseStatus_.parkedPhase = phase;
        pauseStatus_.resumeGranularity = gran;
        pauseStatus_.lastYieldLatencyMs = std::max(0.0, ms);
        ++pauseStatus_.pauseCount;
    }
    writeStateFile(note);
    return true;
}

bool LeapIncrementalReconSession::checkOrPersistRestartState(QString *error) {
    if (!checkSessionRestartStateConflict(options_.exportOpts.outputDir, header_, error)) {
        finalizeTerminalStateLocked(SessionRunState::Conflict);
        return false;
    }
    return true;
}

bool LeapIncrementalReconSession::writeStateFile(const QString &note) const {
    if (options_.exportOpts.outputDir.trimmed().isEmpty()) return true;
    QDir().mkpath(options_.exportOpts.outputDir);
    const QString statePath = QDir(options_.exportOpts.outputDir).filePath(QStringLiteral("recon_session_state.json"));
    QJsonObject obj;
    obj.insert(QStringLiteral("schemaVersion"), 1);
    obj.insert(QStringLiteral("runId"), header_.runId);
    obj.insert(QStringLiteral("geomCalibVersion"), header_.geomCalibVersion);
    obj.insert(QStringLiteral("scanSessionSha256"), header_.rawSessionSha256);
    obj.insert(QStringLiteral("roiSignature"), makeReconRoiSignature(roi_, geom_));
    obj.insert(QStringLiteral("state"), sessionRunStateToString(loadState()));
    obj.insert(QStringLiteral("processedUpToIndex"), progress_.processedUpToIndex);
    obj.insert(QStringLiteral("reusableOfficialViewsCommitted"), progress_.reusableOfficialViewsCommitted);
    obj.insert(QStringLiteral("corStatus"), corSolveStatusToString(progress_.corRecord.status));
    obj.insert(QStringLiteral("corCenterSource"), corCenterSourceToString(progress_.corRecord.centerSource));
    obj.insert(QStringLiteral("provisionalCorResidualPx"), progress_.corRecord.provisionalCorResidualPx);
    obj.insert(QStringLiteral("solvedCorResidualPx"), progress_.corRecord.solvedCorResidualPx);
    obj.insert(QStringLiteral("reusedProvisionalAccumulation"), progress_.corRecord.reusedProvisionalAccumulation);
    obj.insert(QStringLiteral("replayTriggered"), progress_.corRecord.replayTriggered);
    obj.insert(QStringLiteral("corConfidence"), progress_.corRecord.confidence);
    obj.insert(QStringLiteral("activeUCorPx"), geom_.uCorPx);
    obj.insert(QStringLiteral("note"), note);
    QSaveFile sf(statePath);
    if (!sf.open(QIODevice::WriteOnly)) return false;
    sf.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
    return sf.commit();
}

void LeapIncrementalReconSession::abort(const QString &reason) {
    finalizeTerminalStateLocked(SessionRunState::Aborted);
    clearSessionCheckpoint(pauseStatus_.taskCheckpointDir);
    writeStateFile(QStringLiteral("Aborted: %1").arg(reason));
}

// ============================================================================
// HelicalIncrementalReconSession — cooperative pause / yield / resume / checkpoint
// ============================================================================

void HelicalIncrementalReconSession::resetLiveStateForFallback() {
    progress_.processedUpToIndex = 0;
    progress_.completedSlabs = 0;
    progress_.reusableOfficialSlabsCompleted = 0;
    stage2CompletedSlabCount_ = 0;
    exportedSliceCount_ = 0;
    consumedProjectionCount_ = 0;
    consumedPrefixSha256_.clear();
    exportFloatMin_ = 0.0f;
    exportFloatMax_ = 1.0f;
    for (auto &sp : slabs_) {
        sp.completed = false;
        sp.volume.clear();
    }
}

bool HelicalIncrementalReconSession::tryRestoreCheckpointOnOpen(QString *error) {
    paramDigestSha256_ = computeReconOptionsDigestSha256(header_, roi_, options_);
    pauseStatus_.taskCheckpointDir = resolveTaskCheckpointDir(options_, header_.runId);
    if (pauseStatus_.taskCheckpointDir.isEmpty()) return true;

    const CheckpointVolumeLayout expectedLayout =
        buildHelicalLayout(header_, nx_, ny_, totalNz_, slabs_);
    SessionCheckpointData ckMeta;
    std::vector<std::pair<int, std::vector<float>>> stagedSlabs;
    QString ckReason;
    const auto ckSt = loadAndVerifySessionCheckpoint(
        pauseStatus_.taskCheckpointDir, header_.runId, header_.geomCalibVersion,
        header_.rawSessionSha256, paramDigestSha256_, expectedLayout, source_.get(),
        &ckMeta, &stagedSlabs, &ckReason);
    if (ckSt == CheckpointLoadStatus::VersionConflict) {
        resetLiveStateForFallback();
        finalizeTerminalStateLocked(SessionRunState::Conflict);
        if (error) *error = ckReason;
        return false;
    }
    if (ckSt == CheckpointLoadStatus::LoadedValid) {
        resetLiveStateForFallback();
        for (auto &kv : stagedSlabs) {
            for (auto &sp : slabs_) {
                if (sp.slabIndex == kv.first) {
                    sp.volume = std::move(kv.second);
                    sp.completed = true;
                    break;
                }
            }
        }
        progress_.processedUpToIndex = ckMeta.processedUpToIndex;
        progress_.completedSlabs = ckMeta.completedSlabs;
        progress_.reusableOfficialSlabsCompleted = ckMeta.reusableOfficialSlabsCompleted;
        progress_.corRecord = ckMeta.corRecord;
        if (ckMeta.activeUCorPx > 0.0) hParams_.uCorPx = ckMeta.activeUCorPx;
        stage2CompletedSlabCount_ = ckMeta.stage2CompletedSlabCount;
        exportedSliceCount_ = ckMeta.exportedSliceCount;
        consumedProjectionCount_ = ckMeta.consumedProjectionCount;
        consumedPrefixSha256_ = ckMeta.consumedPrefixSha256;
        exportFloatMin_ = ckMeta.exportFloatMin;
        exportFloatMax_ = ckMeta.exportFloatMax;
        if (ckMeta.parkedPhase == SessionExecutionPhase::FinalExport) {
            pendingWork_.requiresFullRecompute = false;
            pendingWork_.deferredArtifacts.clear();
            int firstBad = -1;
            if (exportedSliceCount_ > 0 && !options_.exportOpts.outputDir.trimmed().isEmpty()) {
                std::vector<SessionExportSliceRef> refs;
                refs.reserve(slabs_.size());
                for (const auto &sp : slabs_) refs.push_back({sp.zStart, sp.zCount, &sp.volume});
                if (!verifyExportedSliceFilesMatchVolume(options_.exportOpts.outputDir, options_.exportOpts.filePrefix,
                                                         nx_, ny_, options_.exportOpts.bitDepth, exportFloatMin_,
                                                         exportFloatMax_, refs, exportedSliceCount_, &firstBad)) {
                    exportedSliceCount_ = std::max(0, firstBad);
                }
            }
        }
        pauseStatus_.parkedPhase = ckMeta.parkedPhase;
        pauseStatus_.resumeGranularity = ckMeta.resumeGranularity;
        pauseStatus_.checkpointPersisted = true;
        pauseStatus_.checkpointError.clear();
    } else if (ckSt == CheckpointLoadStatus::CorruptFallback) {
        resetLiveStateForFallback();
        if (QFileInfo(QDir(pauseStatus_.taskCheckpointDir).filePath(QStringLiteral("checkpoint.json"))).isFile()) {
            clearSessionCheckpoint(pauseStatus_.taskCheckpointDir);
        }
        pauseStatus_.resumeGranularity = ResumeGranularity::FromStart;
        pauseStatus_.checkpointPersisted = false;
        pauseStatus_.checkpointError = ckReason;
    }
    return true;
}

void HelicalIncrementalReconSession::finalizeTerminalStateLocked(SessionRunState terminalState) {
    std::lock_guard<std::mutex> lk(pauseMutex_);
    state_.store(terminalState, std::memory_order_release);
    pauseRequested_.store(false, std::memory_order_release);
    pauseStatus_.pauseRequested = false;
    pauseStatus_.paused = false;
    pauseStatus_.nonInterruptiblePhaseActive = false;
    pauseStatus_.currentPhase = (terminalState == SessionRunState::Completed)
                                    ? SessionExecutionPhase::Completed
                                    : SessionExecutionPhase::Idle;
}

void HelicalIncrementalReconSession::requestPause(const QString &reason) {
    std::lock_guard<std::mutex> lk(pauseMutex_);
    SessionRunState cur = state_.load(std::memory_order_acquire);
    if (isTerminalState(cur)) {
        return;
    }
    if (!pauseRequested_.load(std::memory_order_relaxed)) {
        pauseRequestedAt_ = std::chrono::steady_clock::now();
    }
    pauseRequested_.store(true, std::memory_order_release);
    pauseStatus_.pauseRequested = true;
    pauseStatus_.pauseReason =
        reason.isEmpty() ? QStringLiteral("Yield requested for higher-priority online scan") : reason;
    while (cur == SessionRunState::Active || cur == SessionRunState::Finalizing ||
           cur == SessionRunState::WaitingForCor) {
        if (state_.compare_exchange_weak(cur, SessionRunState::Pausing,
                                         std::memory_order_acq_rel, std::memory_order_acquire)) {
            break;
        }
        if (isTerminalState(cur)) {
            pauseRequested_.store(false, std::memory_order_release);
            pauseStatus_.pauseRequested = false;
            return;
        }
    }
}

bool HelicalIncrementalReconSession::resumeFromPause(QString *error) {
    const SessionRunState cur = loadState();
    if (isTerminalState(cur)) {
        if (error) *error = QStringLiteral("Cannot resume helical session in terminal state: %1").arg(sessionRunStateToString(cur));
        return false;
    }
    if (cur != SessionRunState::Paused && cur != SessionRunState::Pausing &&
        !pauseRequested_.load(std::memory_order_acquire)) {
        return true;
    }
    if (!source_) {
        if (error) *error = QStringLiteral("Cannot resume helical session: null projection source");
        return false;
    }
    const CheckpointVolumeLayout expectedLayout =
        buildHelicalLayout(header_, nx_, ny_, totalNz_, slabs_);
    SessionRunState failState = SessionRunState::Conflict;
    if (!verifyResumeSourceAndPrefix(source_.get(), header_, roi_, options_, paramDigestSha256_,
                                     pauseStatus_.taskCheckpointDir, expectedLayout,
                                     consumedProjectionCount_, consumedPrefixSha256_, &failState, error)) {
        finalizeTerminalStateLocked(failState);
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(pauseMutex_);
        if (isTerminalState(state_.load(std::memory_order_acquire))) {
            if (error) *error = QStringLiteral("Cannot resume helical session: entered terminal state concurrently");
            return false;
        }
        pauseRequested_.store(false, std::memory_order_release);
        pauseStatus_.pauseRequested = false;
        pauseStatus_.paused = false;
        pauseStatus_.gpuResourcesReleased = false;
        const bool corPending =
            (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
             progress_.corRecord.status == CorSolveStatus::FailedLowConfidence);
        state_.store(corPending ? SessionRunState::WaitingForCor : SessionRunState::Active,
                     std::memory_order_release);
    }
    writeStateFile(QStringLiteral("Helical session resumed from cooperative pause"));
    return true;
}

PauseYieldStatus HelicalIncrementalReconSession::pauseStatus() const {
    std::lock_guard<std::mutex> lk(pauseMutex_);
    return pauseStatus_;
}

void HelicalIncrementalReconSession::setCurrentPhase(SessionExecutionPhase phase, bool nonInterruptible, const QString &note) {
    std::lock_guard<std::mutex> lk(pauseMutex_);
    pauseStatus_.currentPhase = phase;
    pauseStatus_.nonInterruptiblePhaseActive = nonInterruptible;
    pauseStatus_.nonInterruptibleNote = note;
}

bool HelicalIncrementalReconSession::saveCurrentCheckpoint(SessionExecutionPhase phase,
                                                           ResumeGranularity gran,
                                                           SessionRunState persistState,
                                                           QString *error,
                                                           int *outConsumedCount,
                                                           QString *outConsumedPrefixSha) const {
    int consumedCount = 0;
    if (phase == SessionExecutionPhase::FinalExport || stage2CompletedSlabCount_ > 0) {
        consumedCount = header_.plannedProjectionCount;
    } else {
        for (const auto &sp : slabs_) {
            if (sp.completed) {
                consumedCount = std::max(consumedCount, std::min(header_.plannedProjectionCount, sp.reqAdjacentFrame1Based));
            }
        }
        if (progress_.processedUpToIndex > consumedCount) {
            consumedCount = std::min(header_.plannedProjectionCount, progress_.processedUpToIndex);
        }
    }
    QString prefixSha;
    if (!computeConsumedProjectionPrefixSha256(source_.get(), consumedCount, &prefixSha, error)) {
        return false;
    }
    if (outConsumedCount) *outConsumedCount = consumedCount;
    if (outConsumedPrefixSha) *outConsumedPrefixSha = prefixSha;
    if (pauseStatus_.taskCheckpointDir.trimmed().isEmpty()) return true;

    SessionCheckpointData meta;
    meta.taskId = options_.taskId.trimmed().isEmpty() ? header_.runId : options_.taskId.trimmed();
    meta.runId = header_.runId;
    meta.geomCalibVersion = header_.geomCalibVersion;
    meta.scanSessionSha256 = header_.rawSessionSha256;
    meta.roiSignature = makeReconRoiSignature(roi_, header_.toBaseReconGeometry());
    meta.paramDigestSha256 = paramDigestSha256_;
    meta.state = persistState;
    meta.parkedPhase = phase;
    meta.resumeGranularity = gran;
    meta.processedUpToIndex = progress_.processedUpToIndex;
    meta.completedSlabs = progress_.completedSlabs;
    meta.reusableOfficialSlabsCompleted = progress_.reusableOfficialSlabsCompleted;
    meta.stage2CompletedSlabCount = stage2CompletedSlabCount_;
    meta.exportedSliceCount = exportedSliceCount_;
    meta.consumedProjectionCount = consumedCount;
    meta.consumedPrefixSha256 = prefixSha;
    meta.exportFloatMin = exportFloatMin_;
    meta.exportFloatMax = exportFloatMax_;
    meta.activeUCorPx = hParams_.uCorPx;
    meta.corRecord = progress_.corRecord;
    meta.layout = buildHelicalLayout(header_, nx_, ny_, totalNz_, slabs_);

    std::vector<std::pair<int, const std::vector<float> *>> bufs;
    bufs.reserve(slabs_.size());
    for (const auto &sp : slabs_) {
        if (sp.completed && !sp.volume.empty()) {
            bufs.emplace_back(sp.slabIndex, &sp.volume);
        }
    }
    return saveSessionCheckpointAtomic(pauseStatus_.taskCheckpointDir, meta, bufs, error);
}

bool HelicalIncrementalReconSession::parkAtSafeBoundary(SessionExecutionPhase phase,
                                                        ResumeGranularity gran,
                                                        const QString &note,
                                                        QString *outError) {
    {
        std::lock_guard<std::mutex> lk(pauseMutex_);
        if (isTerminalState(state_.load(std::memory_order_acquire))) {
            if (outError) *outError = QStringLiteral("Helical session entered terminal state before pause completed");
            return false;
        }
        state_.store(SessionRunState::Pausing, std::memory_order_release);
        pauseStatus_.gpuResourcesReleased = true;
        pauseStatus_.checkpointPersisted = false;
        pauseStatus_.nonInterruptiblePhaseActive = false;
        pauseStatus_.currentPhase = SessionExecutionPhase::Idle;
    }

    QString ckErr;
    int savedConsumedCount = 0;
    QString savedPrefixSha;
    const bool ckOk = saveCurrentCheckpoint(phase, gran, SessionRunState::Paused, &ckErr,
                                            &savedConsumedCount, &savedPrefixSha);
    if (ckOk) {
        consumedProjectionCount_ = savedConsumedCount;
        consumedPrefixSha256_ = savedPrefixSha;
    }
    if (!ckOk) {
        {
            std::lock_guard<std::mutex> lk(pauseMutex_);
            pauseStatus_.gpuResourcesReleased = true;
            pauseStatus_.checkpointPersisted = false;
            pauseStatus_.paused = false;
            pauseStatus_.checkpointError = ckErr;
        }
        finalizeTerminalStateLocked(SessionRunState::Failed);
        if (outError) *outError = ckErr;
        writeStateFile(QStringLiteral("Helical pause checkpoint persistence failed: %1").arg(ckErr));
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(pauseMutex_);
        if (isTerminalState(state_.load(std::memory_order_acquire))) {
            if (outError) *outError = QStringLiteral("Helical session entered terminal state concurrently during pause");
            return false;
        }
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - pauseRequestedAt_)
                              .count();
        state_.store(SessionRunState::Paused, std::memory_order_release);
        pauseStatus_.paused = true;
        pauseStatus_.gpuResourcesReleased = true;
        pauseStatus_.checkpointPersisted = true;
        pauseStatus_.checkpointError.clear();
        pauseStatus_.nonInterruptiblePhaseActive = false;
        pauseStatus_.currentPhase = SessionExecutionPhase::Idle;
        pauseStatus_.parkedPhase = phase;
        pauseStatus_.resumeGranularity = gran;
        pauseStatus_.lastYieldLatencyMs = std::max(0.0, ms);
        ++pauseStatus_.pauseCount;
    }
    writeStateFile(note);
    return true;
}

bool HelicalIncrementalReconSession::checkOrPersistRestartState(QString *error) {
    if (!checkSessionRestartStateConflict(options_.exportOpts.outputDir, header_, error)) {
        finalizeTerminalStateLocked(SessionRunState::Conflict);
        return false;
    }
    return true;
}

bool HelicalIncrementalReconSession::writeStateFile(const QString &note) const {
    if (options_.exportOpts.outputDir.trimmed().isEmpty()) return true;
    QDir().mkpath(options_.exportOpts.outputDir);
    const QString statePath = QDir(options_.exportOpts.outputDir).filePath(QStringLiteral("recon_session_state.json"));
    QJsonObject obj;
    obj.insert(QStringLiteral("schemaVersion"), 1);
    obj.insert(QStringLiteral("runId"), header_.runId);
    obj.insert(QStringLiteral("geomCalibVersion"), header_.geomCalibVersion);
    obj.insert(QStringLiteral("scanSessionSha256"), header_.rawSessionSha256);
    obj.insert(QStringLiteral("state"), sessionRunStateToString(loadState()));
    obj.insert(QStringLiteral("completedSlabs"), progress_.completedSlabs);
    obj.insert(QStringLiteral("totalSlabs"), progress_.totalSlabs);
    obj.insert(QStringLiteral("corInitMode"), corInitModeToString(header_.detector.corInitMode));
    obj.insert(QStringLiteral("centerPolicy"), reconCenterPolicyToString(options_.centerPolicy));
    obj.insert(QStringLiteral("corStatus"), corSolveStatusToString(progress_.corRecord.status));
    obj.insert(QStringLiteral("corCenterSource"), corCenterSourceToString(progress_.corRecord.centerSource));
    obj.insert(QStringLiteral("vCenterPx"), hParams_.vCenterPx);
    obj.insert(QStringLiteral("solvedCorResidualPx"), progress_.corRecord.solvedCorResidualPx);
    obj.insert(QStringLiteral("corConfidence"), progress_.corRecord.confidence);
    obj.insert(QStringLiteral("uCorPx"), hParams_.uCorPx);
    obj.insert(QStringLiteral("note"), note);
    QSaveFile sf(statePath);
    if (!sf.open(QIODevice::WriteOnly)) return false;
    sf.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
    return sf.commit();
}

void HelicalIncrementalReconSession::abort(const QString &reason) {
    finalizeTerminalStateLocked(SessionRunState::Aborted);
    clearSessionCheckpoint(pauseStatus_.taskCheckpointDir);
    writeStateFile(QStringLiteral("Aborted: %1").arg(reason));
}

bool HelicalIncrementalReconSession::copySliceFloat32(int iz, std::vector<float> *outSlice) const {
    if (!outSlice || iz < 0 || iz >= totalNz_) return false;
    for (const auto &sp : slabs_) {
        if (iz >= sp.zStart && iz < sp.zStart + sp.zCount) {
            if (!sp.completed || sp.volume.empty()) return false;
            const std::size_t sliceN = static_cast<std::size_t>(nx_) * ny_;
            const int localZ = iz - sp.zStart;
            outSlice->resize(sliceN);
            std::memcpy(outSlice->data(),
                        sp.volume.data() + static_cast<std::size_t>(localZ) * sliceN,
                        sliceN * sizeof(float));
            return true;
        }
    }
    return false;
}

} // namespace ct::recon
