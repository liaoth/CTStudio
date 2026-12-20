#include "DetectorDirectSession.h"
#include "AcquisitionService.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <sstream>
#include <thread>

namespace ct::acq {

struct DetectorDirectSession::Impl {
    DeviceManager &devices;
    AlarmAuditService &alarms;

    mutable std::mutex mutex;
    std::condition_variable idleCv;
    PreviewCallback onPreview;
    StateCallback onStateChanged;

    DirectCaptureSnapshot state;
    DeviceLease activeLease{};
    std::uint64_t activeEpoch = 0;
    std::string captionPrefix;
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> externalStopManaged{false};
    std::thread worker;

    Impl(DeviceManager &d, AlarmAuditService &a,
         PreviewCallback previewCb, StateCallback stateCb)
        : devices(d), alarms(a),
          onPreview(std::move(previewCb)),
          onStateChanged(std::move(stateCb)) {}

    void notifyState() {
        StateCallback cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            cb = onStateChanged;
        }
        if (cb) cb();
    }

    void joinFinishedWorker() {
        if (worker.joinable() && worker.get_id() != std::this_thread::get_id()) {
            worker.join();
        }
    }
};

DetectorDirectSession::DetectorDirectSession(DeviceManager &devices,
                                             AlarmAuditService &alarms,
                                             PreviewCallback onPreview,
                                             StateCallback onStateChanged)
    : impl_(std::make_unique<Impl>(devices, alarms,
                                   std::move(onPreview),
                                   std::move(onStateChanged))) {}

DetectorDirectSession::~DetectorDirectSession() {
    (void)stopCapture("DetectorDirectSession shutdown");
    impl_->joinFinishedWorker();
}

CommandResult DetectorDirectSession::startCapture(DetectorId id,
                                                  const DetectorConfigureParams &params,
                                                  const std::string &captionPrefix) {
    const auto cmdId = impl_->devices.nextCommandId();
    if (impl_->devices.isSessionLocked()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::PermissionDenied, toString(id), "startDirectCapture",
            "高权限会话已锁定，禁止启动探测器采集"), cmdId);
    }
    if (isActive()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "startDirectCapture",
            "独立探测器采集正在运行中"), cmdId);
    }
    impl_->joinFinishedWorker();

    auto *det = impl_->devices.detector(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "startDirectCapture",
            "探测器实例未注册"), cmdId);
    }
    const auto detSnap = det->snapshot();
    if (detSnap.connection != ConnectionState::Connected ||
        detSnap.quality != DataQuality::Fresh) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "startDirectCapture",
            "探测器未连接或状态非在线，无法启动采集"), cmdId);
    }

    DeviceLease lease{};
    const auto leaseRes = impl_->devices.acquireLease(
        "detector_direct", SystemState::Acquiring,
        false, true, false, &lease);
    if (!leaseRes.ok()) {
        return leaseRes;
    }

    const auto epoch = impl_->devices.allocateNextAcquisitionEpoch();
    const std::string runId = "DIRECT-" + std::to_string(epoch);
    CommandRequest req{cmdId, toString(id), runId, lease};

    auto captureConfig = params;
    if (id == DetectorId::D4343) captureConfig.areaReceiveQueue = true;
    if (const auto cfgRes = det->configure(captureConfig, req); !cfgRes.ok()) {
        impl_->devices.releaseLease(lease.leaseId, SystemState::Idle);
        impl_->alarms.recordAudit(impl_->devices.currentRole(), "DetectorDirect",
                                  toString(id), runId, cmdId, "configure",
                                  cfgRes.error.message, false);
        return cfgRes;
    }
    if (const auto prepRes = det->prepare(req); !prepRes.ok()) {
        impl_->devices.releaseLease(lease.leaseId, SystemState::Idle);
        impl_->alarms.recordAudit(impl_->devices.currentRole(), "DetectorDirect",
                                  toString(id), runId, cmdId, "prepare",
                                  prepRes.error.message, false);
        return prepRes;
    }
    if (const auto startRes = det->start(epoch, req); !startRes.ok()) {
        impl_->devices.releaseLease(lease.leaseId, SystemState::Idle);
        impl_->alarms.recordAudit(impl_->devices.currentRole(), "DetectorDirect",
                                  toString(id), runId, cmdId, "start",
                                  startRes.error.message, false);
        return startRes;
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopRequested.store(false, std::memory_order_release);
        impl_->externalStopManaged.store(false, std::memory_order_release);
        impl_->activeLease = lease;
        impl_->activeEpoch = epoch;
        impl_->captionPrefix = captionPrefix.empty() ? "Detector Direct" : captionPrefix;
        impl_->state = DirectCaptureSnapshot{};
        impl_->state.active = true;
        impl_->state.stopping = false;
        impl_->state.detectorId = id;
        impl_->state.modeId = params.modeId;
        impl_->state.trigger = params.trigger;
        impl_->state.targetFrames = params.targetCount;
        impl_->state.softwareTriggerSupported =
            (params.trigger == TriggerMode::SoftwareHandshake);
    }

    impl_->alarms.recordAudit(
        impl_->devices.currentRole(), "DetectorDirect", toString(id), runId, cmdId,
        "startCapture",
        "mode=" + std::to_string(params.modeId) +
            ", fps=" + std::to_string(params.rateHz) +
            ", count=" + std::to_string(params.targetCount),
        true);
    impl_->notifyState();

    impl_->worker = std::thread([this, id, det, params, lease, epoch, runId]() {
        const auto startTime = SteadyClock::now();
        std::uint64_t received = 0;
        ErrorInfo runErr;

        while (!impl_->stopRequested.load(std::memory_order_acquire)) {
            if (impl_->devices.systemState() == SystemState::FaultLocked) {
                runErr = ErrorInfo::make(ErrorCategory::Interlock, toString(id),
                                         "FaultLocked",
                                         "系统已进入 FaultLocked 安全锁定，立即停止探测器直采", 0, true);
                break;
            }
            auto frame = det->pollFrame(std::chrono::milliseconds(40));
            if (frame.has_value()) {
                if (frame->identity.acquisitionEpoch != epoch) {
                    continue;
                }
                ++received;
                const double elapsedSec = std::chrono::duration<double>(
                    SteadyClock::now() - startTime).count();
                const double fps = elapsedSec > 0.05
                                       ? static_cast<double>(received) / elapsedSec
                                       : 0.0;

                PreviewCallback previewCb;
                std::string prefix;
                {
                    std::lock_guard<std::mutex> lock(impl_->mutex);
                    impl_->state.receivedFrames = received;
                    impl_->state.measuredFps = fps;
                    impl_->state.latestFrame = *frame;
                    previewCb = impl_->onPreview;
                    prefix = impl_->captionPrefix;
                }

                if (previewCb && frame->pixels && !frame->pixels->empty()) {
                    PreviewImagePacket pkt;
                    pkt.runId = runId;
                    pkt.pair = lease.pair;
                    pkt.kind = ScanKind::AreaPreview;
                    pkt.epoch = epoch;
                    pkt.sampleSequence = received;
                    pkt.width = frame->width;
                    pkt.height = frame->height;
                    pkt.validBits = frame->validBits;
                    pkt.positionOrAngle = 0.0;
                    pkt.valid = true;
                    std::ostringstream cap;
                    cap << prefix << " · Mode " << params.modeId << " · #" << received;
                    if (params.targetCount > 0) {
                        cap << "/" << params.targetCount;
                    }
                    pkt.caption = cap.str();
                    pkt.pixels = frame->pixels;
                    pkt.imageMap = frame->imageMap;
                    pkt.previewSource = frame->previewSource;
                    previewCb(std::move(pkt));
                }

                if (params.targetCount > 0 && received >= params.targetCount) {
                    break;
                }
                continue;
            }

            const auto snap = det->snapshot();
            if (snap.connection == ConnectionState::Faulted ||
                snap.connection == ConnectionState::Disconnected) {
                runErr = snap.lastError.ok()
                             ? ErrorInfo::make(ErrorCategory::Transport, toString(id),
                                               "pollFrame", "探测器在采集中断线或进入故障状态", 0, true)
                             : snap.lastError;
                break;
            }
            if (!snap.acquiring && params.targetCount > 0 && received >= params.targetCount) {
                break;
            }
            if (!snap.acquiring && snap.queuedItems == 0) {
                if (params.targetCount > 0 && received < params.targetCount) {
                    runErr = snap.lastError.ok()
                                 ? ErrorInfo::make(ErrorCategory::HardwareFault, toString(id),
                                                   "pollFrame", "探测器提前结束采集，未收齐目标帧数")
                                 : snap.lastError;
                }
                break;
            }
        }

        bool confirmed = true;
        if (impl_->externalStopManaged.load(std::memory_order_acquire)) {
            // P0-1: External E-Stop/shutdown owns the single authoritative det->stop() call;
            // avoid issuing a duplicate stop RPC from the worker thread.
            const auto snap = det->snapshot();
            confirmed = !snap.acquiring && !snap.calibrating &&
                        snap.connection == ConnectionState::Connected &&
                        snap.quality == DataQuality::Fresh;
            if (runErr.ok() && !snap.lastError.ok()) runErr = snap.lastError;
        } else {
            const auto stopRes = det->stop(impl_->devices.nextCommandId());
            const auto stopped = det->snapshot();
            confirmed = stopRes.ok() && !stopped.acquiring && !stopped.calibrating &&
                        stopped.connection == ConnectionState::Connected &&
                        stopped.quality == DataQuality::Fresh;
            if (runErr.ok() && !stopped.lastError.ok()) runErr = stopped.lastError;
            if (!confirmed) {
                if (runErr.ok()) runErr = !stopRes.ok() ? stopRes.error :
                    ErrorInfo::make(ErrorCategory::HardwareFault, toString(id), "stopCapture",
                                    "探测器停止状态未知", 0, true);
                if (impl_->devices.systemState() != SystemState::FaultLocked)
                    (void)impl_->devices.emergencyStopAll(runErr.message);
            }
        }

        const bool faulted = !runErr.ok();
        if (faulted) {
            impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), runId,
                                     impl_->devices.nextCommandId(),
                                     runErr.nativeCode, runErr.message);
        }
        const SystemState nextState =
            (confirmed && !impl_->externalStopManaged.load(std::memory_order_acquire))
                ? SystemState::Idle
                : SystemState::FaultLocked;
        impl_->devices.releaseLease(lease.leaseId, nextState);

        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->state.active = false;
            impl_->state.stopping = false;
            impl_->state.lastError = runErr;
            impl_->activeLease = {};
            impl_->activeEpoch = 0;
        }
        impl_->idleCv.notify_all();
        impl_->alarms.recordAudit(impl_->devices.currentRole(), "DetectorDirect",
                                  toString(id), runId, impl_->devices.nextCommandId(),
                                  "finishCapture",
                                  faulted ? runErr.message
                                          : ("frames=" + std::to_string(received)),
                                  !faulted);
        impl_->notifyState();
    });

    return CommandResult::accepted(cmdId);
}

CommandResult DetectorDirectSession::triggerSoftwareExposure() {
    const auto cmdId = impl_->devices.nextCommandId();
    DetectorId id = DetectorId::D4343;
    DeviceLease lease{};
    bool canTrigger = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        id = impl_->state.detectorId;
        lease = impl_->activeLease;
        canTrigger = impl_->state.active && impl_->state.softwareTriggerSupported;
    }
    if (!canTrigger) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "softwareTrigger",
            "当前未处于 RAD 软件握手采集状态"), cmdId);
    }
    auto *det = impl_->devices.detector(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "softwareTrigger",
            "探测器实例不存在"), cmdId);
    }
    CommandRequest req{cmdId, toString(id), "direct_trigger", lease};
    const auto res = det->softwareTrigger(req);
    impl_->alarms.recordAudit(impl_->devices.currentRole(), "DetectorDirect",
                              toString(id), {}, cmdId, "softwareTrigger",
                              res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

void DetectorDirectSession::requestStopAsync(const std::string &reason,
                                             bool externalDetectorStop) {
    const auto cmdId = impl_->devices.nextCommandId();
    DetectorId id = DetectorId::D4343;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->state.active) return;
        id = impl_->state.detectorId;
        impl_->state.stopping = true;
        if (externalDetectorStop) {
            impl_->externalStopManaged.store(true, std::memory_order_release);
        }
        impl_->stopRequested.store(true, std::memory_order_release);
    }
    impl_->alarms.recordAudit(impl_->devices.currentRole(), "DetectorDirect",
                              toString(id), {}, cmdId, "requestStopAsync", reason, true);
    impl_->notifyState();
}

CommandResult DetectorDirectSession::stopCapture(const std::string &reason) {
    const auto cmdId = impl_->devices.nextCommandId();
    DetectorId id = DetectorId::D4343;
    bool wasActive = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        wasActive = impl_->state.active;
        id = impl_->state.detectorId;
        if (!wasActive) return CommandResult::success(cmdId);
        if (impl_->state.stopping) return CommandResult::accepted(cmdId);
        impl_->state.stopping = true;
        impl_->stopRequested.store(true, std::memory_order_release);
    }
    // The capture worker owns the single stop command after its bounded frame poll.
    impl_->alarms.recordAudit(impl_->devices.currentRole(), "DetectorDirect",
                              toString(id), {}, cmdId, "stopCapture", reason, true);
    impl_->joinFinishedWorker();
    const auto result = snapshot();
    impl_->notifyState();
    if (!result.lastError.ok()) return CommandResult::failed(result.lastError, cmdId);
    return CommandResult::success(cmdId);
}

bool DetectorDirectSession::isActive() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state.active;
}

DirectCaptureSnapshot DetectorDirectSession::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state;
}

bool DetectorDirectSession::waitUntilIdle(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    const bool done = impl_->idleCv.wait_for(lock, timeout, [this]() {
        return !impl_->state.active;
    });
    lock.unlock();
    if (done) {
        impl_->joinFinishedWorker();
    }
    return done;
}

void DetectorDirectSession::setPreviewCallback(PreviewCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onPreview = std::move(cb);
}

void DetectorDirectSession::setStateChangedCallback(StateCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onStateChanged = std::move(cb);
}

} // namespace ct::acq
