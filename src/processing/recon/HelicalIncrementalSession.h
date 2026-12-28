#pragma once

#include "processing/helical/HelicalTypes.h"
#include "processing/recon/ReconSessionTypes.h"

#include <QString>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

namespace ct::recon {

// Online/offline unified incremental Helical Katsevich session (Native C++/CUDA).
// Locks the global Z coordinate system to scan_session.json (never shifts Z origin with arrival count)
// and schedules each Z-slab as soon as its required view window [kLo..kHi] + right-adjacent frame (kHi+1)
// is contiguously committed, producing final reusable official slices mid-scan.
class HelicalIncrementalReconSession final : public IIncrementalReconSession {
public:
    bool open(std::shared_ptr<IProjectionSource> source,
              const ReconRoiBox &roi,
              const IncrementalSessionOptions &options,
              QString *error) override;

    IncrementalStepResult stepIncremental(const std::atomic<bool> *cancelFlag = nullptr) override;
    IncrementalPreviewSlice getPreviewSlice(double zMm) const override;
    IncrementalFinalizeResult finalizeAndVerify(const std::atomic<bool> *cancelFlag = nullptr) override;
    void requestPause(const QString &reason = QString()) override;
    bool resumeFromPause(QString *error = nullptr) override;
    PauseYieldStatus pauseStatus() const override;
    void abort(const QString &reason) override;

    SessionRunState state() const override { return loadState(); }
    SessionProgress progress() const override { return progress_; }
    PendingWorkReport pendingWork() const override { return pendingWork_; }

    bool copySliceFloat32(int iz, std::vector<float> *outSlice) const;
    int volumeNx() const noexcept { return nx_; }
    int volumeNy() const noexcept { return ny_; }
    int volumeNz() const noexcept { return totalNz_; }

private:
    struct HelicalSlabPlan {
        int slabIndex = 0;
        int zStart = 0;
        int zCount = 0;
        int reqViewLo1Based = 1;
        int reqViewHi1Based = 1;       // Last Katsevich view index; needs reqViewHi1Based + 1 for derivative!
        int reqAdjacentFrame1Based = 2; // Minimum contiguous committed count needed to finalize this slab
        bool completed = false;
        std::vector<float> volume;     // zCount * ny * nx
    };

    static bool isTerminalState(SessionRunState s) noexcept {
        return s == SessionRunState::Completed || s == SessionRunState::Aborted ||
               s == SessionRunState::Conflict || s == SessionRunState::Failed;
    }
    SessionRunState loadState() const noexcept { return state_.load(std::memory_order_acquire); }
    void storeState(SessionRunState s) noexcept { state_.store(s, std::memory_order_release); }
    bool tryTransitionState(SessionRunState expected, SessionRunState desired) noexcept {
        return state_.compare_exchange_strong(expected, desired,
                                              std::memory_order_acq_rel, std::memory_order_acquire);
    }
    void finalizeTerminalStateLocked(SessionRunState terminalState);

    bool checkOrPersistRestartState(QString *error);
    bool writeStateFile(const QString &note) const;
    bool tryRestoreCheckpointOnOpen(QString *error);
    void resetLiveStateForFallback();
    bool saveCurrentCheckpoint(SessionExecutionPhase phase, ResumeGranularity gran,
                               SessionRunState persistState, QString *error = nullptr,
                               int *outConsumedCount = nullptr, QString *outConsumedPrefixSha = nullptr) const;
    bool parkAtSafeBoundary(SessionExecutionPhase phase, ResumeGranularity gran,
                            const QString &note, QString *outError = nullptr);
    void setCurrentPhase(SessionExecutionPhase phase, bool nonInterruptible = false, const QString &note = QString());
    bool trySolveAutoCorIfReady(int contiguousCount, const std::atomic<bool> *cancelFlag, QString *error);
    bool computeStage2HelicalStripeCorrection(const std::atomic<bool> *cancelFlag, QString *error);
    bool reconstructSlab(HelicalSlabPlan &slab, const std::atomic<bool> *cancelFlag, QString *error);
    bool normalizeRawProjection(const std::vector<float> &raw,
                                const AppliedCorrectionsFlags &recFlags,
                                std::vector<float> *outAtt) const;

    std::shared_ptr<IProjectionSource> source_;
    ReconSessionHeader header_;
    helical::HelicalGeometryParams hParams_;
    ReconRoiBox roi_;
    IncrementalSessionOptions options_;
    std::atomic<SessionRunState> state_{SessionRunState::Idle};
    SessionProgress progress_;
    PendingWorkReport pendingWork_;

    std::vector<float> darkField_;
    std::vector<float> flatField_;
    std::vector<float> stage2StripeDelta_; // Full-scan Stage-2 projection stripe correction (detRows * detCols)
    std::vector<HelicalSlabPlan> slabs_;

    int nx_ = 0;
    int ny_ = 0;
    int totalNz_ = 0;
    bool useGpu_ = false;
    int gpuId_ = 0;
    int cpuThreads_ = 4;
    bool hasUnverifiedPoses_ = false;

    mutable std::mutex pauseMutex_;
    std::atomic<bool> pauseRequested_{false};
    std::chrono::steady_clock::time_point pauseRequestedAt_;
    PauseYieldStatus pauseStatus_;
    QString paramDigestSha256_;
    int stage2CompletedSlabCount_ = 0;
    int exportedSliceCount_ = 0;
    int consumedProjectionCount_ = 0;
    QString consumedPrefixSha256_;
    float exportFloatMin_ = 0.0f;
    float exportFloatMax_ = 1.0f;
};

} // namespace ct::recon
