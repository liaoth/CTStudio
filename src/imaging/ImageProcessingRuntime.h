#pragma once

// Application-level task owner, bounded multi-lane scheduler, cancellation
// coordinator, exception barrier, and async shutdown manager for CTStudio's
// widget-free CPU imaging pipeline (ct_image_pipeline).
// Strictly Qt6::Core / Qt6::Gui / OpenCV only — NO QWidget, ADS, or SDK headers!

#include "imaging/ImageBuffer.h"
#include "processing/ImageFilterFramework.h"

#include <QObject>
#include <QPointer>
#include <QString>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ct::imaging {

enum class JobLane : int {
    HeavyOffline = 0,        // Concurrency = 1; per-document 1 running + 1 latest pending replacement
    InteractiveAnalysis = 1, // Concurrency = 1 (shared display/analysis worker, higher priority than batch)
    BackgroundBatch = 2,     // Concurrency = 1 (yields to InteractiveAnalysis)
    FileIo = 3               // Concurrency = 1 (dedicated serial lossless file save + verify queue)
};

enum class JobErrorKind : int {
    None = 0,
    Canceled = 1,
    Stale = 2,
    OpenCv = 3,
    OutOfMemory = 4,
    ItkOrStd = 5,
    Unknown = 6
};

// Independent per-job cancellation token (never points to QWidget or window members!)
class JobCancelToken final {
public:
    JobCancelToken() : flag_(std::make_shared<std::atomic<bool>>(false)) {}

    void cancel() noexcept { flag_->store(true, std::memory_order_release); }
    bool isCanceled() const noexcept { return flag_->load(std::memory_order_acquire); }
    std::atomic<bool> *rawFlag() const noexcept { return flag_.get(); }

private:
    std::shared_ptr<std::atomic<bool>> flag_;
};

// Structured task execution context passed to worker lambdas.
struct JobExecutionContext {
    std::uint64_t jobId = 0;
    std::uint64_t documentInstanceId = 0;
    std::uint64_t inputContentVersion = 0;
    std::uint64_t configVersion = 0;
    QString documentId;
    JobCancelToken cancelToken;
    std::function<void(int)> reportProgress; // Already throttled <= 10 Hz by runtime

    bool isCanceled() const noexcept { return cancelToken.isCanceled(); }

    // Adapter for legacy ct::proc::FilterExecutionContext algorithms
    proc::FilterExecutionContext toFilterContext(bool skipQImageCopy = false) const {
        proc::FilterExecutionContext ctx;
        ctx.cancel = cancelToken.rawFlag();
        ctx.onProgress = reportProgress;
        ctx.skipQImageCopy = skipQImageCopy;
        return ctx;
    }
};

struct JobOutcome {
    std::uint64_t jobId = 0;
    std::uint64_t documentInstanceId = 0;
    std::uint64_t inputContentVersion = 0;
    std::uint64_t configVersion = 0;
    QString documentId;

    bool ok = false;
    bool canceled = false;
    JobErrorKind errorKind = JobErrorKind::None;
    QString errorMessage;

    // Flexible payload holder (e.g., std::shared_ptr<proc::FilterExecutionResult>,
    // std::shared_ptr<proc::RecipeExecutionResult>, custom structs, etc.)
    std::shared_ptr<void> payload;
};

struct JobSubmission {
    JobLane lane = JobLane::HeavyOffline;
    QString documentId;
    std::uint64_t documentInstanceId = 0; // 0 for document-independent tasks (e.g. MultiImageStudio)
    std::uint64_t inputContentVersion = 0;
    std::uint64_t configVersion = 0;

    // Optional coalescing key for InteractiveAnalysis / BackgroundBatch
    // (e.g., "display:<docInstanceId>" or "hist:<docInstanceId>").
    // If non-empty, newer unstarted job with same key replaces older pending one.
    QString coalesceKey;

    // Optional immutable pixel buffer owner kept alive for the job's duration
    ImageBuffer inputBuffer;

    // Receiver QObject for UI-thread queued delivery of progress/completion.
    // Must outlive or be safely tracked by QPointer; nullptr delivers directly on worker/executor.
    QPointer<QObject> receiver;

    // Worker body: executed off UI thread inside structured exception barrier.
    // Returns true on success (sets payload / errorMessage on outOutcome).
    std::function<void(const JobExecutionContext &, JobOutcome &outOutcome)> work;

    // Delivered on receiver thread (throttled <= 10 Hz, suppressed when canceled/stale).
    std::function<void(int)> onProgress;

    // Delivered AT MOST ONCE on receiver thread (never throttled).
    std::function<void(const JobOutcome &)> onCompleted;
};

struct JobHandle {
    std::uint64_t jobId = 0;
    std::uint64_t documentInstanceId = 0;
    JobCancelToken cancelToken;

    bool valid() const noexcept { return jobId != 0; }
    void cancel() noexcept { cancelToken.cancel(); }
};

// Optional injectable executor for deterministic unit tests (no fixed sleeps required).
class IJobExecutor {
public:
    virtual ~IJobExecutor() = default;
    virtual void enqueue(JobLane lane, std::function<void()> task) = 0;
    virtual void shutdown() = 0;
};

struct RuntimeDiagnostics {
    int hardwareThreads = 1;
    int operatorThreadCap = 1;
    int activeHeavyJobs = 0;
    int activeAnalysisJobs = 0;
    int activeIoJobs = 0;
    int activeLiveStreams = 0;
    int pendingHeavyJobs = 0;
    int pendingAnalysisJobs = 0;
    int pendingBatchJobs = 0;
    int pendingIoJobs = 0;
    bool shuttingDown = false;
};

// Managed long-lived serial pipeline stream (e.g., LivePreviewPipeline) whose
// worker thread lifecycle is owned/drained asynchronously by ImageProcessingRuntime
// so closing a window never calls join() on the UI thread and never detaches threads.
class IManagedPipelineStream {
public:
    virtual ~IManagedPipelineStream() = default;
    virtual void requestStopAsync() = 0;
    virtual bool isWorkerExited() const noexcept = 0;
    virtual void joinBlocking() = 0;
};

class ImageProcessingRuntime final {
public:
    static ImageProcessingRuntime &instance();

    // Formula from specification: max(1, floor((H - 2) / 3))
    static int computeOperatorThreadCap(unsigned int hardwareThreads) noexcept;

    // Applies OpenCV + ITK global thread limit ONCE per process (never mid-flight).
    static int configureGlobalOperatorThreadCapOnce() noexcept;

    explicit ImageProcessingRuntime(std::unique_ptr<IJobExecutor> customExecutor = nullptr);
    ~ImageProcessingRuntime();

    ImageProcessingRuntime(const ImageProcessingRuntime &) = delete;
    ImageProcessingRuntime &operator=(const ImageProcessingRuntime &) = delete;

    // Allocate unique monotonic document instance ID (immune to QString documentId reuse!)
    static std::uint64_t allocateDocumentInstanceId() noexcept;

    // Submit a job under unified contract. Never blocks / joins on caller thread.
    JobHandle submit(JobSubmission submission);

    // Cancel currently running & pending HeavyOffline jobs for a document instance.
    // Marks tokens canceled and advances active job generation so stale results are rejected.
    void cancelDocumentJobs(std::uint64_t documentInstanceId);

    // Cancel a single submitted job by handle without affecting other jobs sharing a coalesceKey.
    void cancelJob(JobHandle handle);

    // Cancel all jobs across ALL lanes matching a coalesceKey (e.g. display/analysis).
    void cancelCoalescedKey(const QString &coalesceKey);

    // Cancel and unsubscribe a closing/destroying document instance.
    // Guarantees zero future UI callbacks for this instance WITHOUT joining worker threads!
    void unregisterDocument(std::uint64_t documentInstanceId);

    // Query whether the document currently has an active (running or pending) non-canceled
    // HeavyOffline job whose jobId is still the document's latest valid request.
    bool isDocumentBusy(std::uint64_t documentInstanceId) const;
    std::uint64_t activeDocumentJobId(std::uint64_t documentInstanceId) const;

    // Register / retire a managed serial stream (e.g. LivePreviewPipeline).
    void registerManagedStream(std::shared_ptr<IManagedPipelineStream> stream);
    void notifyManagedStreamExited();

    // Non-blocking asynchronous shutdown: cancels all jobs, stops all managed
    // streams, rejects new submissions, and invokes onDrained on receiver
    // (Qt::QueuedConnection) once all in-flight tasks & streams have finished.
    void beginShutdownAsync(QPointer<QObject> receiver, std::function<void()> onDrained);

    // Blocking join of all worker threads (called AFTER app.exec() exits or in destructor).
    void shutdownBlocking();

    bool isShuttingDown() const noexcept;
    bool hasActiveJobs() const noexcept;
    RuntimeDiagnostics diagnostics() const;

private:
    struct JobRecord {
        std::uint64_t jobId = 0;
        JobLane lane = JobLane::HeavyOffline;
        QString documentId;
        std::uint64_t documentInstanceId = 0;
        std::uint64_t inputContentVersion = 0;
        std::uint64_t configVersion = 0;
        QString coalesceKey;
        ImageBuffer inputBuffer;
        JobCancelToken cancelToken;
        QPointer<QObject> receiver;
        bool hasReceiver = false;
        std::function<void(const JobExecutionContext &, JobOutcome &)> work;
        std::function<void(int)> onProgress;
        std::function<void(const JobOutcome &)> onCompleted;
        std::atomic<bool> completedDelivered{false};
        std::atomic<bool> running{false};
        bool inHeavyQueue = false;
        std::mutex progressMutex;
        std::chrono::steady_clock::time_point lastProgressEmit =
            std::chrono::steady_clock::now() - std::chrono::seconds(1);
        int lastProgressPercent = -1;
    };

    struct DocState {
        std::uint64_t latestJobId = 0;
        bool unregistered = false;
        std::shared_ptr<JobRecord> runningHeavy;
        std::shared_ptr<JobRecord> pendingHeavy;
    };

    void deliverCompletionOnce(const std::shared_ptr<JobRecord> &rec, JobOutcome outcome);
    void deliverProgressThrottled(const std::shared_ptr<JobRecord> &rec, int percent);
    void executeJobRecord(const std::shared_ptr<JobRecord> &rec);
    void removeRecordFromHeavyQueueLocked(const std::shared_ptr<JobRecord> &rec);
    static void releaseUnstartedPayload(const std::shared_ptr<JobRecord> &rec);
    void scheduleHeavyDispatchLocked(std::vector<std::shared_ptr<JobRecord>> *canceledSkipped = nullptr);
    void scheduleAnalysisDispatchLocked(std::vector<std::shared_ptr<JobRecord>> *canceledSkipped = nullptr);
    void scheduleIoDispatchLocked();
    void checkDrainNotificationLocked(std::vector<std::pair<QPointer<QObject>, std::function<void()>>> &toNotify);

    class DefaultLaneExecutor;

    mutable std::mutex mutex_;
    std::unique_ptr<IJobExecutor> executor_;
    std::atomic<std::uint64_t> nextJobId_{1};
    std::atomic<bool> shuttingDown_{false};
    bool threadsStopped_ = false;
    int operatorThreadCap_ = 1;

    std::unordered_map<std::uint64_t, DocState> docs_;

    // HeavyOffline queue (concurrency 1)
    bool heavyWorkerActive_ = false;
    std::deque<std::shared_ptr<JobRecord>> heavyQueue_;

    // Display / InteractiveAnalysis + BackgroundBatch queue (concurrency 1, interactive first)
    bool analysisWorkerActive_ = false;
    std::shared_ptr<JobRecord> runningAnalysis_;
    std::deque<std::shared_ptr<JobRecord>> interactiveQueue_;
    std::deque<std::shared_ptr<JobRecord>> batchQueue_;

    // FileIo queue (concurrency 1 serial)
    bool ioWorkerActive_ = false;
    std::deque<std::shared_ptr<JobRecord>> ioQueue_;

    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    int activeTotalJobs_ = 0;
    std::vector<std::shared_ptr<IManagedPipelineStream>> managedStreams_;
    std::vector<std::pair<QPointer<QObject>, std::function<void()>>> drainWaiters_;
    std::condition_variable drainCv_;
};

} // namespace ct::imaging
