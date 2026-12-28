#pragma once

#include "AreaFrameStream.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace ct::acq {

// The scan worker can block inside a PLC move. A single reader keeps draining
// the bounded SDK queue. Only selected frames use the one-slot handoff.
class StepFramePump {
public:
    using Read = std::function<ErrorInfo(std::optional<ImageFrame> &)>;
    StepFramePump(const ScanRecipe &r, std::uint64_t epoch, int timeoutMs,
                  const std::atomic<bool> &abort, Read read)
        : abort_(abort), stream_(r,epoch), timeout_(timeoutMs), mode_(r.detectorModeId),
          reader_([this,read=std::move(read)](std::stop_token token) {
              try {
                  run(token,read);
              } catch (...) {
                  fail(ErrorInfo::make(ErrorCategory::Unknown,"D4343","StepFramePump","Frame reader failed"));
              }
          }) {}
    ~StepFramePump() {
        reader_.request_stop();
        changed_.notify_all();
        reader_.join();
    }
    bool failed() const { return failed_.load(); }
    ErrorInfo error() const {
        std::lock_guard lock(mutex_);
        return error_;
    }
    void arm(std::uint32_t discard, std::uint32_t count) {
        std::lock_guard lock(mutex_);
        window_.emplace(SteadyClock::now(),discard);
        remaining_ = count;
    }
    std::optional<ImageFrame> poll() {
        std::unique_lock lock(mutex_);
        if (!slot_ && !failed() && !abort_.load())
            changed_.wait_for(lock,std::chrono::milliseconds(15));
        if (!slot_ || failed() || abort_.load()) return {};
        auto result = std::move(slot_);
        slot_.reset();
        changed_.notify_one();
        return result;
    }
private:
    void fail(ErrorInfo e) {
        std::lock_guard lock(mutex_);
        error_ = std::move(e);
        failed_ = true;
        changed_.notify_all();
    }
    void run(std::stop_token stop, const Read &read) {
        auto deadline = SteadyClock::now() + timeout_;
        while (!stop.stop_requested() && !abort_.load()) {
            std::optional<ImageFrame> frame;
            if (auto e = read(frame); !e.ok()) return fail(std::move(e));
            if (SteadyClock::now() > deadline)
                return fail(ErrorInfo::make(ErrorCategory::Timeout,"D4343","StepFramePump","步进 CT 图像流超时"));
            if (!frame) continue;
            const auto status = stream_.accept(*frame,mode_);
            if (status != PoseStatus::Accepted)
                return fail(ErrorInfo::make(ErrorCategory::Protocol,"D4343","StepFramePump",poseFailureName(status)));
            deadline = SteadyClock::now() + timeout_;
            std::unique_lock lock(mutex_);
            if (!remaining_ || !window_->select(frame->timing.hostMonotonic)) continue;
            while (slot_ && !stop.stop_requested() && !abort_.load())
                changed_.wait_for(lock,std::chrono::milliseconds(15));
            if (stop.stop_requested() || abort_.load()) break;
            slot_ = std::move(frame);
            --remaining_;
            changed_.notify_one();
        }
    }

    const std::atomic<bool> &abort_;
    AreaFrameStream stream_;
    const std::chrono::milliseconds timeout_;
    const int mode_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<StepFrameWindow> window_;
    std::uint32_t remaining_ = 0;
    std::optional<ImageFrame> slot_;
    ErrorInfo error_;
    std::atomic<bool> failed_{false};
    std::jthread reader_; // Last member so the worker sees fully constructed state.
};
} // namespace ct::acq
