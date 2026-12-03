#include "imaging/ImageProcessingRuntime.h"

#include "Logging.h"
#include "processing/ItkAlgorithms.h"

#include <QMetaObject>

#include <opencv2/core.hpp>

#include <algorithm>
#include <new>

namespace ct::imaging {

namespace {

std::atomic<std::uint64_t> gNextDocInstanceId{1};
std::once_flag gThreadCapOnce;
int gConfiguredThreadCap = 1;

} // namespace

// ============================================================================
// Default Bounded Multi-Lane Thread Executor (NO detach(), explicit join)
// ============================================================================
class ImageProcessingRuntime::DefaultLaneExecutor final : public IJobExecutor {
public:
    DefaultLaneExecutor() {
        startLane(heavy_);
        startLane(analysis_);
        startLane(io_);
    }

    ~DefaultLaneExecutor() override {
        shutdown();
    }

    void enqueue(JobLane lane, std::function<void()> task) override {
        LaneThread &target = laneFor(lane);
        {
            std::lock_guard<std::mutex> lock(target.mutex);
            if (target.stop) return;
            target.tasks.push_back(std::move(task));
        }
        target.cv.notify_one();
    }

    void shutdown() override {
        stopLane(heavy_);
        stopLane(analysis_);
        stopLane(io_);
    }

private:
    struct LaneThread {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::function<void()>> tasks;
        bool stop = false;
        std::thread thread;
    };

    LaneThread &laneFor(JobLane lane) noexcept {
        switch (lane) {
        case JobLane::HeavyOffline: return heavy_;
        case JobLane::InteractiveAnalysis:
        case JobLane::BackgroundBatch: return analysis_;
        case JobLane::FileIo: return io_;
        }
        return heavy_;
    }

    static void startLane(LaneThread &lane) {
        lane.thread = std::thread([&lane]() {
            for (;;) {
                std::function<void()> fn;
                {
                    std::unique_lock<std::mutex> lock(lane.mutex);
                    lane.cv.wait(lock, [&lane]() { return lane.stop || !lane.tasks.empty(); });
                    if (lane.tasks.empty()) {
                        if (lane.stop) break;
                        continue;
                    }
                    fn = std::move(lane.tasks.front());
                    lane.tasks.pop_front();
                }
                if (fn) fn();
            }
        });
    }

    static void stopLane(LaneThread &lane) {
        {
            std::lock_guard<std::mutex> lock(lane.mutex);
            lane.stop = true;
        }
        lane.cv.notify_all();
        if (lane.thread.joinable()) {
            lane.thread.join();
        }
    }

    LaneThread heavy_;
    LaneThread analysis_;
    LaneThread io_;
};

// ============================================================================
// ImageProcessingRuntime
// ============================================================================

int ImageProcessingRuntime::computeOperatorThreadCap(unsigned int hardwareThreads) noexcept {
    if (hardwareThreads <= 4U) return 1;
    return std::max(1, static_cast<int>((hardwareThreads - 2U) / 3U));
}

int ImageProcessingRuntime::configureGlobalOperatorThreadCapOnce() noexcept {
    std::call_once(gThreadCapOnce, []() {
        const unsigned int hw = std::max(1U, std::thread::hardware_concurrency());
        gConfiguredThreadCap = computeOperatorThreadCap(hw);
        cv::setNumThreads(gConfiguredThreadCap);
        ct::proc::setItkGlobalThreadLimit(gConfiguredThreadCap);
        ct::logging::info("pipeline",
                          "Configured one-time compute thread cap: hw={} cap={}",
                          hw, gConfiguredThreadCap);
    });
    return gConfiguredThreadCap;
}

ImageProcessingRuntime &ImageProcessingRuntime::instance() {
    static ImageProcessingRuntime runtime;
    return runtime;
}

std::uint64_t ImageProcessingRuntime::allocateDocumentInstanceId() noexcept {
    return gNextDocInstanceId.fetch_add(1, std::memory_order_relaxed);
}

ImageProcessingRuntime::ImageProcessingRuntime(std::unique_ptr<IJobExecutor> customExecutor)
    : executor_(customExecutor ? std::move(customExecutor)
                               : std::make_unique<DefaultLaneExecutor>()) {
    operatorThreadCap_ = configureGlobalOperatorThreadCapOnce();
}

ImageProcessingRuntime::~ImageProcessingRuntime() {
    alive_->store(false, std::memory_order_release);
    shutdownBlocking();
}

JobHandle ImageProcessingRuntime::submit(JobSubmission submission) {
    JobHandle handle;
    if (!submission.work) return handle;

    auto rec = std::make_shared<JobRecord>();
    rec->jobId = nextJobId_.fetch_add(1, std::memory_order_relaxed);
    rec->lane = submission.lane;
    rec->documentId = std::move(submission.documentId);
    rec->documentInstanceId = submission.documentInstanceId;
    rec->inputContentVersion = submission.inputContentVersion;
    rec->configVersion = submission.configVersion;
    rec->coalesceKey = std::move(submission.coalesceKey);
    rec->inputBuffer = std::move(submission.inputBuffer);
    rec->receiver = submission.receiver;
    rec->hasReceiver = !submission.receiver.isNull();
    rec->work = std::move(submission.work);
    rec->onProgress = std::move(submission.onProgress);
    rec->onCompleted = std::move(submission.onCompleted);

    handle.jobId = rec->jobId;
    handle.documentInstanceId = rec->documentInstanceId;
    handle.cancelToken = rec->cancelToken;

    std::vector<std::shared_ptr<JobRecord>> replacedPending;
    std::vector<std::shared_ptr<JobRecord>> skippedCanceled;
    bool rejectImmediately = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shuttingDown_.load(std::memory_order_acquire)) {
            rejectImmediately = true;
        } else if (rec->lane == JobLane::HeavyOffline) {
            if (rec->documentInstanceId != 0) {
                auto &ds = docs_[rec->documentInstanceId];
                if (ds.unregistered) {
                    rejectImmediately = true;
                } else {
                    ds.latestJobId = rec->jobId;
                    // Cancel currently running HeavyOffline job for this document
                    if (ds.runningHeavy) {
                        ds.runningHeavy->cancelToken.cancel();
                    }
                    // Unify per-document pending ownership: at most 1 running + 1 latest pending,
                    // even when the pending request is waiting in heavyQueue_ behind another document!
                    if (ds.pendingHeavy) {
                        ds.pendingHeavy->cancelToken.cancel();
                        removeRecordFromHeavyQueueLocked(ds.pendingHeavy);
                        releaseUnstartedPayload(ds.pendingHeavy);
                        replacedPending.push_back(std::move(ds.pendingHeavy));
                    }
                    ds.pendingHeavy = rec;
                    if (!ds.runningHeavy) {
                        rec->inHeavyQueue = true;
                        heavyQueue_.push_back(rec);
                        scheduleHeavyDispatchLocked(&skippedCanceled);
                    }
                }
            } else {
                // Document-independent heavy task (e.g. MultiImageStudio)
                if (!rec->coalesceKey.isEmpty()) {
                    for (auto it = heavyQueue_.begin(); it != heavyQueue_.end(); ) {
                        if (*it && (*it)->coalesceKey == rec->coalesceKey) {
                            (*it)->cancelToken.cancel();
                            (*it)->inHeavyQueue = false;
                            releaseUnstartedPayload(*it);
                            replacedPending.push_back(std::move(*it));
                            it = heavyQueue_.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                rec->inHeavyQueue = true;
                heavyQueue_.push_back(rec);
                scheduleHeavyDispatchLocked(&skippedCanceled);
            }
        } else if (rec->lane == JobLane::InteractiveAnalysis ||
                   rec->lane == JobLane::BackgroundBatch) {
            if (rec->documentInstanceId != 0) {
                auto it = docs_.find(rec->documentInstanceId);
                if (it != docs_.end() && it->second.unregistered) {
                    rejectImmediately = true;
                }
            }
            if (!rejectImmediately) {
                auto &q = (rec->lane == JobLane::InteractiveAnalysis)
                              ? interactiveQueue_
                              : batchQueue_;
                if (!rec->coalesceKey.isEmpty()) {
                    for (auto it = q.begin(); it != q.end(); ) {
                        if (*it && (*it)->coalesceKey == rec->coalesceKey) {
                            (*it)->cancelToken.cancel();
                            releaseUnstartedPayload(*it);
                            replacedPending.push_back(std::move(*it));
                            it = q.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                q.push_back(rec);
                scheduleAnalysisDispatchLocked(&skippedCanceled);
            }
        } else { // JobLane::FileIo
            ioQueue_.push_back(rec);
            scheduleIoDispatchLocked();
        }
    }

    auto buildCanceledOutcome = [](const JobRecord &item, const QString &msg) {
        JobOutcome out;
        out.jobId = item.jobId;
        out.documentInstanceId = item.documentInstanceId;
        out.inputContentVersion = item.inputContentVersion;
        out.configVersion = item.configVersion;
        out.documentId = item.documentId;
        out.ok = false;
        out.canceled = true;
        out.errorKind = JobErrorKind::Canceled;
        out.errorMessage = msg;
        return out;
    };

    for (const auto &oldRec : replacedPending) {
        if (oldRec) {
            deliverCompletionOnce(oldRec, buildCanceledOutcome(*oldRec, QStringLiteral("请求已被更新任务替代")));
        }
    }
    for (const auto &skipped : skippedCanceled) {
        if (skipped) {
            deliverCompletionOnce(skipped, buildCanceledOutcome(*skipped, QStringLiteral("操作已取消")));
        }
    }

    if (rejectImmediately) {
        rec->cancelToken.cancel();
        releaseUnstartedPayload(rec);
        JobOutcome rejected;
        rejected.jobId = rec->jobId;
        rejected.documentInstanceId = rec->documentInstanceId;
        rejected.inputContentVersion = rec->inputContentVersion;
        rejected.configVersion = rec->configVersion;
        rejected.documentId = rec->documentId;
        rejected.ok = false;
        rejected.canceled = true;
        rejected.errorKind = JobErrorKind::Canceled;
        rejected.errorMessage = QStringLiteral("任务运行期正在退出或文档已关闭");
        deliverCompletionOnce(rec, std::move(rejected));
        return {};
    }

    return handle;
}

void ImageProcessingRuntime::removeRecordFromHeavyQueueLocked(
    const std::shared_ptr<JobRecord> &rec) {
    if (!rec || !rec->inHeavyQueue) return;
    for (auto it = heavyQueue_.begin(); it != heavyQueue_.end(); ++it) {
        if (*it == rec) {
            heavyQueue_.erase(it);
            break;
        }
    }
    rec->inHeavyQueue = false;
}

void ImageProcessingRuntime::releaseUnstartedPayload(
    const std::shared_ptr<JobRecord> &rec) {
    if (!rec) return;
    rec->inputBuffer = ImageBuffer{};
    rec->work = {};
}

void ImageProcessingRuntime::cancelDocumentJobs(std::uint64_t documentInstanceId) {
    if (documentInstanceId == 0) return;
    std::vector<std::shared_ptr<JobRecord>> canceledPending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = docs_.find(documentInstanceId);
        if (it != docs_.end()) {
            it->second.latestJobId = 0;
            if (it->second.runningHeavy) {
                it->second.runningHeavy->cancelToken.cancel();
            }
            if (it->second.pendingHeavy) {
                it->second.pendingHeavy->cancelToken.cancel();
                removeRecordFromHeavyQueueLocked(it->second.pendingHeavy);
                releaseUnstartedPayload(it->second.pendingHeavy);
                canceledPending.push_back(std::move(it->second.pendingHeavy));
            }
        }
        // Sweep any residual unstarted queued HeavyOffline jobs for this document
        for (auto qit = heavyQueue_.begin(); qit != heavyQueue_.end(); ) {
            if (*qit && (*qit)->documentInstanceId == documentInstanceId) {
                (*qit)->cancelToken.cancel();
                (*qit)->inHeavyQueue = false;
                releaseUnstartedPayload(*qit);
                canceledPending.push_back(std::move(*qit));
                qit = heavyQueue_.erase(qit);
            } else {
                ++qit;
            }
        }
    }

    for (const auto &rec : canceledPending) {
        JobOutcome out;
        out.jobId = rec->jobId;
        out.documentInstanceId = rec->documentInstanceId;
        out.inputContentVersion = rec->inputContentVersion;
        out.configVersion = rec->configVersion;
        out.documentId = rec->documentId;
        out.ok = false;
        out.canceled = true;
        out.errorKind = JobErrorKind::Canceled;
        out.errorMessage = QStringLiteral("操作已取消");
        deliverCompletionOnce(rec, std::move(out));
    }
}

void ImageProcessingRuntime::cancelJob(JobHandle handle) {
    if (!handle.valid()) return;
    std::shared_ptr<JobRecord> canceledPending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Synchronize setting the cancel flag with queue removal so a dispatcher
        // cannot observe the flag before cancelJob() inspects/removes the queued record.
        handle.cancel();
        if (runningAnalysis_ && runningAnalysis_->jobId == handle.jobId) {
            runningAnalysis_->cancelToken.cancel();
        }
        for (auto &kv : docs_) {
            if (kv.second.runningHeavy && kv.second.runningHeavy->jobId == handle.jobId) {
                kv.second.runningHeavy->cancelToken.cancel();
            }
            if (kv.second.pendingHeavy && kv.second.pendingHeavy->jobId == handle.jobId) {
                kv.second.pendingHeavy->cancelToken.cancel();
                removeRecordFromHeavyQueueLocked(kv.second.pendingHeavy);
                releaseUnstartedPayload(kv.second.pendingHeavy);
                canceledPending = std::move(kv.second.pendingHeavy);
            }
        }
        auto sweep = [&](std::deque<std::shared_ptr<JobRecord>> &q) {
            for (auto it = q.begin(); it != q.end(); ) {
                if (*it && (*it)->jobId == handle.jobId) {
                    (*it)->cancelToken.cancel();
                    (*it)->inHeavyQueue = false;
                    releaseUnstartedPayload(*it);
                    if (!canceledPending) canceledPending = std::move(*it);
                    it = q.erase(it);
                } else {
                    ++it;
                }
            }
        };
        sweep(heavyQueue_);
        sweep(interactiveQueue_);
        sweep(batchQueue_);
    }
    if (canceledPending) {
        JobOutcome out;
        out.jobId = canceledPending->jobId;
        out.documentInstanceId = canceledPending->documentInstanceId;
        out.inputContentVersion = canceledPending->inputContentVersion;
        out.configVersion = canceledPending->configVersion;
        out.documentId = canceledPending->documentId;
        out.ok = false;
        out.canceled = true;
        out.errorKind = JobErrorKind::Canceled;
        out.errorMessage = QStringLiteral("操作已取消");
        deliverCompletionOnce(canceledPending, std::move(out));
    }
}

void ImageProcessingRuntime::cancelCoalescedKey(const QString &coalesceKey) {
    if (coalesceKey.isEmpty()) return;
    std::vector<std::shared_ptr<JobRecord>> canceledPending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Also cancel any in-flight job matching coalesceKey and pendingHeavy waiting behind runningHeavy
        if (runningAnalysis_ && runningAnalysis_->coalesceKey == coalesceKey) {
            runningAnalysis_->cancelToken.cancel();
        }
        for (auto &kv : docs_) {
            if (kv.second.runningHeavy && kv.second.runningHeavy->coalesceKey == coalesceKey) {
                kv.second.runningHeavy->cancelToken.cancel();
            }
            if (kv.second.pendingHeavy && kv.second.pendingHeavy->coalesceKey == coalesceKey) {
                kv.second.pendingHeavy->cancelToken.cancel();
                removeRecordFromHeavyQueueLocked(kv.second.pendingHeavy);
                releaseUnstartedPayload(kv.second.pendingHeavy);
                canceledPending.push_back(std::move(kv.second.pendingHeavy));
            }
        }
        auto sweep = [&](std::deque<std::shared_ptr<JobRecord>> &q) {
            for (auto it = q.begin(); it != q.end(); ) {
                if (*it && (*it)->coalesceKey == coalesceKey) {
                    (*it)->cancelToken.cancel();
                    (*it)->inHeavyQueue = false;
                    releaseUnstartedPayload(*it);
                    canceledPending.push_back(std::move(*it));
                    it = q.erase(it);
                } else {
                    ++it;
                }
            }
        };
        sweep(heavyQueue_);
        sweep(interactiveQueue_);
        sweep(batchQueue_);
    }
    for (const auto &rec : canceledPending) {
        JobOutcome out;
        out.jobId = rec->jobId;
        out.documentInstanceId = rec->documentInstanceId;
        out.inputContentVersion = rec->inputContentVersion;
        out.configVersion = rec->configVersion;
        out.documentId = rec->documentId;
        out.ok = false;
        out.canceled = true;
        out.errorKind = JobErrorKind::Canceled;
        out.errorMessage = QStringLiteral("操作已取消");
        deliverCompletionOnce(rec, std::move(out));
    }
}

void ImageProcessingRuntime::unregisterDocument(std::uint64_t documentInstanceId) {
    if (documentInstanceId == 0) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto &ds = docs_[documentInstanceId];
        ds.unregistered = true;
        ds.latestJobId = 0;
        if (ds.runningHeavy) {
            ds.runningHeavy->cancelToken.cancel();
            ds.runningHeavy->completedDelivered.store(true, std::memory_order_release);
        }
        if (ds.pendingHeavy) {
            ds.pendingHeavy->cancelToken.cancel();
            ds.pendingHeavy->completedDelivered.store(true, std::memory_order_release);
            removeRecordFromHeavyQueueLocked(ds.pendingHeavy);
            releaseUnstartedPayload(ds.pendingHeavy);
            ds.pendingHeavy.reset();
        }
        // P1-17: Also cancel any in-flight InteractiveAnalysis / BackgroundBatch job for this document!
        const bool analysisRunningForDoc =
            runningAnalysis_ && runningAnalysis_->documentInstanceId == documentInstanceId;
        if (analysisRunningForDoc) {
            runningAnalysis_->cancelToken.cancel();
            runningAnalysis_->completedDelivered.store(true, std::memory_order_release);
        }
        auto dropFromQueue = [&](std::deque<std::shared_ptr<JobRecord>> &q) {
            for (auto it = q.begin(); it != q.end(); ) {
                if (*it && (*it)->documentInstanceId == documentInstanceId) {
                    (*it)->cancelToken.cancel();
                    (*it)->completedDelivered.store(true, std::memory_order_release);
                    (*it)->inHeavyQueue = false;
                    releaseUnstartedPayload(*it);
                    it = q.erase(it);
                } else {
                    ++it;
                }
            }
        };
        dropFromQueue(heavyQueue_);
        dropFromQueue(interactiveQueue_);
        dropFromQueue(batchQueue_);
        // Reclaim tombstone immediately if zero jobs remain active across all lanes
        if (!ds.runningHeavy && !ds.pendingHeavy && !analysisRunningForDoc) {
            docs_.erase(documentInstanceId);
        }
    }
    // Never joins! Running worker finishes naturally and drops its shared_ptr cleanly.
}

bool ImageProcessingRuntime::isDocumentBusy(std::uint64_t documentInstanceId) const {
    if (documentInstanceId == 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = docs_.find(documentInstanceId);
    if (it == docs_.end() || it->second.unregistered) return false;
    const auto &ds = it->second;
    if (ds.latestJobId == 0) return false;
    if (ds.pendingHeavy && !ds.pendingHeavy->cancelToken.isCanceled()) return true;
    if (ds.runningHeavy && ds.runningHeavy->jobId == ds.latestJobId &&
        !ds.runningHeavy->cancelToken.isCanceled()) {
        return true;
    }
    for (const auto &rec : heavyQueue_) {
        if (rec && rec->documentInstanceId == documentInstanceId &&
            rec->jobId == ds.latestJobId && !rec->cancelToken.isCanceled()) {
            return true;
        }
    }
    return false;
}

std::uint64_t ImageProcessingRuntime::activeDocumentJobId(std::uint64_t documentInstanceId) const {
    if (documentInstanceId == 0) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = docs_.find(documentInstanceId);
    if (it == docs_.end() || it->second.unregistered) return 0;
    return it->second.latestJobId;
}

void ImageProcessingRuntime::scheduleHeavyDispatchLocked(
    std::vector<std::shared_ptr<JobRecord>> *canceledSkipped) {
    if (heavyWorkerActive_ || !executor_) return;
    while (!heavyQueue_.empty()) {
        auto next = std::move(heavyQueue_.front());
        heavyQueue_.pop_front();
        if (!next) continue;
        next->inHeavyQueue = false;
        if (next->cancelToken.isCanceled()) {
            bool docUnregistered = false;
            if (next->documentInstanceId != 0) {
                auto it = docs_.find(next->documentInstanceId);
                if (it != docs_.end()) {
                    docUnregistered = it->second.unregistered;
                    if (it->second.pendingHeavy == next) {
                        it->second.pendingHeavy.reset();
                    }
                }
            }
            releaseUnstartedPayload(next);
            if (!docUnregistered && canceledSkipped) {
                canceledSkipped->push_back(std::move(next));
            }
            continue;
        }

        if (next->documentInstanceId != 0) {
            auto it = docs_.find(next->documentInstanceId);
            if (it == docs_.end() || it->second.unregistered ||
                it->second.latestJobId != next->jobId || it->second.runningHeavy) {
                if (it != docs_.end() && it->second.pendingHeavy == next) {
                    it->second.pendingHeavy.reset();
                }
                continue;
            }
            if (it->second.pendingHeavy == next) {
                it->second.pendingHeavy.reset();
            }
            it->second.runningHeavy = next;
        }

        heavyWorkerActive_ = true;
        ++activeTotalJobs_;
        next->running.store(true, std::memory_order_release);
        executor_->enqueue(JobLane::HeavyOffline, [this, next]() {
            executeJobRecord(next);
        });
        return;
    }
}

void ImageProcessingRuntime::scheduleAnalysisDispatchLocked(
    std::vector<std::shared_ptr<JobRecord>> *canceledSkipped) {
    if (analysisWorkerActive_ || !executor_) return;
    while (!interactiveQueue_.empty() || !batchQueue_.empty()) {
        std::shared_ptr<JobRecord> next;
        // InteractiveAnalysis strictly preempts BackgroundBatch!
        if (!interactiveQueue_.empty()) {
            next = std::move(interactiveQueue_.front());
            interactiveQueue_.pop_front();
        } else {
            next = std::move(batchQueue_.front());
            batchQueue_.pop_front();
        }
        if (!next) continue;
        if (next->documentInstanceId != 0) {
            auto it = docs_.find(next->documentInstanceId);
            if (it != docs_.end() && it->second.unregistered) {
                releaseUnstartedPayload(next);
                continue;
            }
        }
        if (next->cancelToken.isCanceled()) {
            releaseUnstartedPayload(next);
            if (canceledSkipped) {
                canceledSkipped->push_back(std::move(next));
            }
            continue;
        }

        analysisWorkerActive_ = true;
        runningAnalysis_ = next;
        ++activeTotalJobs_;
        next->running.store(true, std::memory_order_release);

        executor_->enqueue(next->lane, [this, next]() {
            executeJobRecord(next);
        });
        return;
    }
}

void ImageProcessingRuntime::scheduleIoDispatchLocked() {
    if (ioWorkerActive_ || ioQueue_.empty() || !executor_) return;
    auto next = std::move(ioQueue_.front());
    ioQueue_.pop_front();
    if (!next) return;

    ioWorkerActive_ = true;
    ++activeTotalJobs_;
    next->running.store(true, std::memory_order_release);

    executor_->enqueue(JobLane::FileIo, [this, next]() {
        executeJobRecord(next);
    });
}

void ImageProcessingRuntime::deliverProgressThrottled(
    const std::shared_ptr<JobRecord> &rec,
    int percent) {
    if (!rec || !rec->onProgress || rec->cancelToken.isCanceled()) return;
    const int clamped = std::clamp(percent, 0, 100);
    const auto now = std::chrono::steady_clock::now();
    const bool isBoundary = (clamped == 0 || clamped == 100);

    // P1-16: Synchronize throttle state per JobRecord so cv::parallel_for_ workers never data-race!
    {
        std::lock_guard<std::mutex> pLock(rec->progressMutex);
        if (!isBoundary && rec->lastProgressPercent >= 0 &&
            (now - rec->lastProgressEmit) < std::chrono::milliseconds(100)) {
            return;
        }
        if (clamped == rec->lastProgressPercent) return;
        rec->lastProgressEmit = now;
        rec->lastProgressPercent = clamped;
    }

    // Suppress stale progress from superseded or unregistered documents
    if (rec->documentInstanceId != 0 && rec->lane == JobLane::HeavyOffline) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = docs_.find(rec->documentInstanceId);
        if (it == docs_.end() || it->second.unregistered ||
            it->second.latestJobId != rec->jobId) {
            return;
        }
    }

    if (rec->hasReceiver) {
        QPointer<QObject> guard = rec->receiver;
        if (!guard) return;
        auto cb = rec->onProgress;
        auto alive = alive_;
        const std::uint64_t docInst = rec->documentInstanceId;
        const std::uint64_t jid = rec->jobId;
        const JobLane lane = rec->lane;
        const JobCancelToken tok = rec->cancelToken;
        QMetaObject::invokeMethod(
            guard,
            [this, alive, guard, cb = std::move(cb), clamped, docInst, jid, lane, tok]() {
                if (!alive->load(std::memory_order_acquire) || !guard || tok.isCanceled()) return;
                if (docInst != 0 && lane == JobLane::HeavyOffline &&
                    activeDocumentJobId(docInst) != jid) {
                    return;
                }
                cb(clamped);
            },
            Qt::QueuedConnection);
    } else {
        rec->onProgress(clamped);
    }
}

void ImageProcessingRuntime::deliverCompletionOnce(const std::shared_ptr<JobRecord> &rec,
                                                   JobOutcome outcome) {
    if (!rec || !rec->onCompleted) return;
    bool expected = false;
    if (!rec->completedDelivered.compare_exchange_strong(expected, true,
                                                         std::memory_order_acq_rel)) {
        return;
    }

    if (rec->hasReceiver) {
        QPointer<QObject> guard = rec->receiver;
        if (!guard) return;
        auto cb = rec->onCompleted;
        auto alive = alive_;
        const std::uint64_t docInst = rec->documentInstanceId;
        QMetaObject::invokeMethod(
            guard,
            [this, alive, guard, cb = std::move(cb), outcome = std::move(outcome), docInst]() mutable {
                if (!alive->load(std::memory_order_acquire) || !guard) return;
                if (docInst != 0) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    auto it = docs_.find(docInst);
                    if (it != docs_.end() && it->second.unregistered) return;
                }
                cb(outcome);
            },
            Qt::QueuedConnection);
    } else {
        rec->onCompleted(outcome);
    }
}

void ImageProcessingRuntime::executeJobRecord(const std::shared_ptr<JobRecord> &rec) {
    JobOutcome outcome;
    outcome.jobId = rec->jobId;
    outcome.documentInstanceId = rec->documentInstanceId;
    outcome.inputContentVersion = rec->inputContentVersion;
    outcome.configVersion = rec->configVersion;
    outcome.documentId = rec->documentId;

    if (rec->cancelToken.isCanceled()) {
        outcome.ok = false;
        outcome.canceled = true;
        outcome.errorKind = JobErrorKind::Canceled;
        outcome.errorMessage = QStringLiteral("操作已取消");
    } else {
        JobExecutionContext ctx;
        ctx.jobId = rec->jobId;
        ctx.documentInstanceId = rec->documentInstanceId;
        ctx.inputContentVersion = rec->inputContentVersion;
        ctx.configVersion = rec->configVersion;
        ctx.documentId = rec->documentId;
        ctx.cancelToken = rec->cancelToken;
        ctx.reportProgress = [this, rec](int pct) {
            deliverProgressThrottled(rec, pct);
        };

        try {
            rec->work(ctx, outcome);
        } catch (const cv::Exception &e) {
            outcome.ok = false;
            outcome.errorKind = JobErrorKind::OpenCv;
            outcome.errorMessage =
                QStringLiteral("OpenCV 计算异常：%1").arg(QString::fromUtf8(e.what()));
        } catch (const std::bad_alloc &) {
            outcome.ok = false;
            outcome.errorKind = JobErrorKind::OutOfMemory;
            outcome.errorMessage = QStringLiteral("内存分配失败（Out of Memory）");
        } catch (const std::exception &e) {
            outcome.ok = false;
            outcome.errorKind = JobErrorKind::ItkOrStd;
            outcome.errorMessage =
                QStringLiteral("算法执行异常：%1").arg(QString::fromUtf8(e.what()));
        } catch (...) {
            outcome.ok = false;
            outcome.errorKind = JobErrorKind::Unknown;
            outcome.errorMessage = QStringLiteral("未知计算异常");
        }

        // Unconditionally enforce cancellation even for uninterruptible algorithms!
        if (rec->cancelToken.isCanceled()) {
            outcome.ok = false;
            outcome.canceled = true;
            outcome.errorKind = JobErrorKind::Canceled;
            outcome.payload.reset();
            if (outcome.errorMessage.isEmpty()) {
                outcome.errorMessage = QStringLiteral("操作已取消");
            }
        }
    }

    std::vector<std::pair<QPointer<QObject>, std::function<void()>>> drainNotify;
    std::vector<std::shared_ptr<JobRecord>> skippedCanceled;
    bool docUnregistered = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        rec->running.store(false, std::memory_order_release);
        if (activeTotalJobs_ > 0) --activeTotalJobs_;

        if (rec->lane == JobLane::HeavyOffline) {
            heavyWorkerActive_ = false;
            if (rec->documentInstanceId != 0) {
                auto it = docs_.find(rec->documentInstanceId);
                if (it != docs_.end()) {
                    docUnregistered = it->second.unregistered;
                    if (it->second.runningHeavy == rec) {
                        it->second.runningHeavy.reset();
                    }
                    // If this job is no longer the latest requested job, mark canceled/stale!
                    if (!docUnregistered && it->second.latestJobId != rec->jobId) {
                        outcome.ok = false;
                        outcome.canceled = true;
                        outcome.errorKind = JobErrorKind::Stale;
                        outcome.payload.reset();
                    }
                    // Promote pending replacement job if document is still registered and not shutting down
                    if (!docUnregistered && !shuttingDown_.load(std::memory_order_acquire) &&
                        it->second.pendingHeavy) {
                        auto &nextPending = it->second.pendingHeavy;
                        if (nextPending->cancelToken.isCanceled()) {
                            removeRecordFromHeavyQueueLocked(nextPending);
                            releaseUnstartedPayload(nextPending);
                            skippedCanceled.push_back(std::move(nextPending));
                        } else if (!nextPending->inHeavyQueue) {
                            nextPending->inHeavyQueue = true;
                            heavyQueue_.push_back(nextPending);
                        }
                    }
                    const bool analysisStillForDoc =
                        runningAnalysis_ && runningAnalysis_->documentInstanceId == rec->documentInstanceId;
                    if (docUnregistered && !it->second.runningHeavy && !it->second.pendingHeavy &&
                        !analysisStillForDoc) {
                        docs_.erase(it);
                    }
                }
            }
            if (!shuttingDown_.load(std::memory_order_acquire)) {
                scheduleHeavyDispatchLocked(&skippedCanceled);
            }
        } else if (rec->lane == JobLane::InteractiveAnalysis ||
                   rec->lane == JobLane::BackgroundBatch) {
            analysisWorkerActive_ = false;
            if (runningAnalysis_ == rec) {
                runningAnalysis_.reset();
            }
            if (rec->documentInstanceId != 0) {
                auto it = docs_.find(rec->documentInstanceId);
                if (it != docs_.end() && it->second.unregistered) {
                    docUnregistered = true;
                    if (!it->second.runningHeavy && !it->second.pendingHeavy) {
                        docs_.erase(it);
                    }
                }
            }
            if (!shuttingDown_.load(std::memory_order_acquire)) {
                scheduleAnalysisDispatchLocked(&skippedCanceled);
            }
        } else {
            ioWorkerActive_ = false;
            if (!shuttingDown_.load(std::memory_order_acquire)) {
                scheduleIoDispatchLocked();
            }
        }

        checkDrainNotificationLocked(drainNotify);
    }

    if (!docUnregistered) {
        deliverCompletionOnce(rec, std::move(outcome));
    }
    for (const auto &skipped : skippedCanceled) {
        if (!skipped) continue;
        JobOutcome skippedOut;
        skippedOut.jobId = skipped->jobId;
        skippedOut.documentInstanceId = skipped->documentInstanceId;
        skippedOut.inputContentVersion = skipped->inputContentVersion;
        skippedOut.configVersion = skipped->configVersion;
        skippedOut.documentId = skipped->documentId;
        skippedOut.ok = false;
        skippedOut.canceled = true;
        skippedOut.errorKind = JobErrorKind::Canceled;
        skippedOut.errorMessage = QStringLiteral("操作已取消");
        deliverCompletionOnce(skipped, std::move(skippedOut));
    }

    for (auto &waiter : drainNotify) {
        if (!waiter.second) continue;
        if (waiter.first) {
            QPointer<QObject> guard = waiter.first;
            auto cb = std::move(waiter.second);
            QMetaObject::invokeMethod(
                guard,
                [guard, cb = std::move(cb)]() {
                    if (guard) cb();
                },
                Qt::QueuedConnection);
        } else {
            waiter.second();
        }
    }
}

void ImageProcessingRuntime::registerManagedStream(std::shared_ptr<IManagedPipelineStream> stream) {
    if (!stream) return;
    std::vector<std::shared_ptr<IManagedPipelineStream>> exitedToReap;
    std::shared_ptr<IManagedPipelineStream> streamToStop;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = managedStreams_.begin(); it != managedStreams_.end(); ) {
            if (!(*it) || (*it)->isWorkerExited()) {
                exitedToReap.push_back(std::move(*it));
                it = managedStreams_.erase(it);
            } else {
                ++it;
            }
        }
        if (shuttingDown_.load(std::memory_order_acquire)) {
            streamToStop = stream;
        }
        managedStreams_.push_back(std::move(stream));
    }
    for (auto &s : exitedToReap) {
        if (s) s->joinBlocking();
    }
    if (streamToStop) {
        streamToStop->requestStopAsync();
    }
}

void ImageProcessingRuntime::notifyManagedStreamExited() {
    std::vector<std::pair<QPointer<QObject>, std::function<void()>>> toNotify;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        checkDrainNotificationLocked(toNotify);
        drainCv_.notify_all();
    }
    for (auto &w : toNotify) {
        if (!w.second) continue;
        if (w.first) {
            QPointer<QObject> guard = w.first;
            auto cb = std::move(w.second);
            QMetaObject::invokeMethod(
                guard,
                [guard, cb = std::move(cb)]() {
                    if (guard) cb();
                },
                Qt::QueuedConnection);
        } else {
            w.second();
        }
    }
}

void ImageProcessingRuntime::checkDrainNotificationLocked(
    std::vector<std::pair<QPointer<QObject>, std::function<void()>>> &toNotify) {
    if (activeTotalJobs_ == 0 && heavyQueue_.empty() &&
        interactiveQueue_.empty() && batchQueue_.empty() && ioQueue_.empty()) {
        for (const auto &s : managedStreams_) {
            if (s && !s->isWorkerExited()) return;
        }
        drainCv_.notify_all();
        if (shuttingDown_.load(std::memory_order_acquire) && !drainWaiters_.empty()) {
            toNotify.swap(drainWaiters_);
        }
    }
}

void ImageProcessingRuntime::beginShutdownAsync(QPointer<QObject> receiver,
                                                std::function<void()> onDrained) {
    std::vector<std::shared_ptr<JobRecord>> dropped;
    bool alreadyDrained = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        shuttingDown_.store(true, std::memory_order_release);

        if (runningAnalysis_) {
            runningAnalysis_->cancelToken.cancel();
        }
        for (auto &kv : docs_) {
            kv.second.latestJobId = 0;
            if (kv.second.runningHeavy) kv.second.runningHeavy->cancelToken.cancel();
            if (kv.second.pendingHeavy) {
                kv.second.pendingHeavy->cancelToken.cancel();
                removeRecordFromHeavyQueueLocked(kv.second.pendingHeavy);
                releaseUnstartedPayload(kv.second.pendingHeavy);
                dropped.push_back(std::move(kv.second.pendingHeavy));
            }
        }
        auto drainQ = [&](std::deque<std::shared_ptr<JobRecord>> &q) {
            while (!q.empty()) {
                if (q.front()) {
                    q.front()->cancelToken.cancel();
                    q.front()->inHeavyQueue = false;
                    releaseUnstartedPayload(q.front());
                    dropped.push_back(std::move(q.front()));
                }
                q.pop_front();
            }
        };
        drainQ(heavyQueue_);
        drainQ(interactiveQueue_);
        drainQ(batchQueue_);
        // Note: FileIo queue tasks are also canceled on shutdown (saves finish BEFORE shutdown starts!)
        drainQ(ioQueue_);

        bool anyStreamAlive = false;
        for (const auto &s : managedStreams_) {
            if (s) {
                s->requestStopAsync();
                if (!s->isWorkerExited()) anyStreamAlive = true;
            }
        }

        if (activeTotalJobs_ == 0 && !anyStreamAlive) {
            alreadyDrained = true;
        } else if (onDrained) {
            drainWaiters_.emplace_back(receiver, std::move(onDrained));
        }
    }

    for (const auto &rec : dropped) {
        JobOutcome out;
        out.jobId = rec->jobId;
        out.documentInstanceId = rec->documentInstanceId;
        out.documentId = rec->documentId;
        out.ok = false;
        out.canceled = true;
        out.errorKind = JobErrorKind::Canceled;
        out.errorMessage = QStringLiteral("应用正在退出，任务已取消");
        deliverCompletionOnce(rec, std::move(out));
    }

    if (alreadyDrained && onDrained) {
        if (receiver) {
            QMetaObject::invokeMethod(
                receiver,
                [receiver, cb = std::move(onDrained)]() {
                    if (receiver) cb();
                },
                Qt::QueuedConnection);
        } else {
            onDrained();
        }
    }
}

void ImageProcessingRuntime::shutdownBlocking() {
    beginShutdownAsync({}, {});
    std::vector<std::shared_ptr<IManagedPipelineStream>> streamsToJoin;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        drainCv_.wait(lock, [this]() { return activeTotalJobs_ == 0; });
        streamsToJoin = std::move(managedStreams_);
        managedStreams_.clear();
        if (threadsStopped_) {
            lock.unlock();
            for (auto &s : streamsToJoin) {
                if (s) {
                    s->requestStopAsync();
                    s->joinBlocking();
                }
            }
            return;
        }
        threadsStopped_ = true;
    }
    for (auto &s : streamsToJoin) {
        if (s) {
            s->requestStopAsync();
            s->joinBlocking();
        }
    }
    if (executor_) {
        executor_->shutdown();
    }
}

bool ImageProcessingRuntime::isShuttingDown() const noexcept {
    return shuttingDown_.load(std::memory_order_acquire);
}

bool ImageProcessingRuntime::hasActiveJobs() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &s : managedStreams_) {
        if (s && !s->isWorkerExited()) return true;
    }
    for (const auto &kv : docs_) {
        if (kv.second.pendingHeavy) return true;
    }
    return activeTotalJobs_ > 0 || !heavyQueue_.empty() ||
           !interactiveQueue_.empty() || !batchQueue_.empty() || !ioQueue_.empty();
}

RuntimeDiagnostics ImageProcessingRuntime::diagnostics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    RuntimeDiagnostics d;
    d.hardwareThreads = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
    d.operatorThreadCap = operatorThreadCap_;
    d.activeHeavyJobs = heavyWorkerActive_ ? 1 : 0;
    d.activeAnalysisJobs = analysisWorkerActive_ ? 1 : 0;
    d.activeIoJobs = ioWorkerActive_ ? 1 : 0;
    for (const auto &s : managedStreams_) {
        if (s && !s->isWorkerExited()) ++d.activeLiveStreams;
    }
    d.pendingHeavyJobs = static_cast<int>(heavyQueue_.size());
    for (const auto &kv : docs_) {
        if (kv.second.pendingHeavy && !kv.second.pendingHeavy->inHeavyQueue) {
            ++d.pendingHeavyJobs;
        }
    }
    d.pendingAnalysisJobs = static_cast<int>(interactiveQueue_.size());
    d.pendingBatchJobs = static_cast<int>(batchQueue_.size());
    d.pendingIoJobs = static_cast<int>(ioQueue_.size());
    d.shuttingDown = shuttingDown_.load(std::memory_order_acquire);
    return d;
}

} // namespace ct::imaging
