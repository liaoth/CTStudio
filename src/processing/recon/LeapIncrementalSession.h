#pragma once

#include "processing/recon/ReconSessionTypes.h"

#include <QString>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

namespace ct::recon {

// Online/offline unified incremental FDK session for Circular CBCT and TX-Offset CBCT (LLNL/LEAP).
// Guarantees batch-to-offline mathematical equivalence via:
//   - Locked global planned trajectory & FBP normalization (never redistributes angles by arrival count)
//   - 1-view lookahead for exact non-uniform measured angular step weights
//   - Exact 360-deg open vs closed seam weighting & multi-turn redundancy weighting
//   - Exact TX object-side `tau` modeling (LEAP set_conebeam tau + (1+(tau/sod)*u) Jacobian + s(u,tau) taper)
//   - Resident Z-slab accumulation with explicit memory-cap deferral to finalize backfill
class LeapIncrementalReconSession final : public IIncrementalReconSession {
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

    // Exact float32 slice accessor (0-based iz) for quantitative online-vs-offline verification.
    bool copySliceFloat32(int iz, std::vector<float> *outSlice) const;
    int volumeNx() const noexcept { return nx_; }
    int volumeNy() const noexcept { return ny_; }
    int volumeNz() const noexcept { return totalNz_; }

private:
    struct SlabPlan {
        int slabIndex = 0;
        int zStart = 0;
        int zCount = 0;
        bool resident = false;
        std::vector<float> accumVolume; // zCount * ny * nx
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
    void evaluatePendingWork();
    bool trySolveAutoCorIfReady(int contiguousCount, const std::atomic<bool> *cancelFlag, QString *error);
    bool executeDeferredStage2Recompute(const std::atomic<bool> *cancelFlag, QString *error);
    bool accumulateViewBatchIntoSlabs(int firstIdx1Based,
                                      int lastIdx1Based,
                                      bool flushFinalEndpoint,
                                      const std::vector<int> &targetSlabIndices,
                                      const std::atomic<bool> *cancelFlag,
                                      QString *error);
    bool normalizeRawProjection(const std::vector<float> &raw,
                                const AppliedCorrectionsFlags &recFlags,
                                std::vector<float> *outAtt) const;
    double computeViewAngularWeightRad(int idx1Based, bool hasRightNeighbor, double leftDeg, double curDeg, double rightDeg) const;

    std::shared_ptr<IProjectionSource> source_;
    ReconSessionHeader header_;
    ReconGeometry geom_;
    ReconRoiBox roi_;
    IncrementalSessionOptions options_;
    std::atomic<SessionRunState> state_{SessionRunState::Idle};
    SessionProgress progress_;
    PendingWorkReport pendingWork_;

    std::vector<float> darkField_;
    std::vector<float> flatField_;
    std::vector<SlabPlan> slabs_;

    int nx_ = 0;
    int ny_ = 0;
    int totalNz_ = 0;
    bool useGpu_ = false;
    int gpuId_ = 0;
    bool closed360Seam_ = false;
    int view1AccumulatedClosedSeam_ = -1; // -1=not accumulated, 0=open360 baked into view#1, 1=closed360 baked into view#1
    double plannedStepDeg_ = 1.0;
    double alignedStartAngleDeg_ = 0.0;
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

// Factory for unified incremental reconstruction sessions (ConeBeam/TxOffset -> LEAP, Helical -> Native Katsevich).
std::unique_ptr<IIncrementalReconSession> createIncrementalReconSession(ReconModality modality);

} // namespace ct::recon
