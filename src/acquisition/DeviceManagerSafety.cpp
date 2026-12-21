#include "DeviceManagerInternal.h"

namespace ct::acq {

CommandResult DeviceManager::manualXRayOffAll() {
    const auto cmdId = nextCommandId();
    bool ok = true;
    ErrorInfo err;
    for (const auto sid : {SourceId::S600, SourceId::S300}) {
        auto *s = impl_->src(sid);
        if (!s) continue;
        const auto r = s->requestXRayOff(cmdId);
        const auto snap = s->snapshot();
        const bool readOnlyAlreadyOff =
            !r.ok() && r.error.category == ErrorCategory::PermissionDenied &&
            snap.confirmedXRayOff();
        const bool stepOk = r.ok() || readOnlyAlreadyOff;
        const bool safeOff = snap.confirmedXRayOff() || impl_->isSourceCleanlyOffline(sid, snap);
        if (!stepOk || !safeOff) {
            if (ok) {
                ok = false;
                err = !stepOk
                          ? r.error
                          : ErrorInfo::make(ErrorCategory::Unknown,
                                            snap.identity.logicalId.empty() ? "ALL_SOURCES"
                                                                            : snap.identity.logicalId,
                                            "manualXRayOffAll",
                                            "无法核实射线源实际已关束，已进入 FaultLocked（R03）",
                                            903, true);
            }
        }
    }
    std::uint64_t leaseToRelease = 0;
    bool wasCoAttached = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->manualXRayLeaseId != 0) {
            leaseToRelease = impl_->manualXRayLeaseId;
            wasCoAttached = impl_->manualXRayCoAttached;
            impl_->manualXRayLeaseId = 0;
            impl_->manualXRayCoAttached = false;
            if (wasCoAttached && impl_->currentLease.has_value() &&
                impl_->currentLease->leaseId == leaseToRelease) {
                impl_->currentLease->allowXRay = false;
            }
        }
    }
    impl_->alarms.recordAudit(currentRole(), "Safety", "ALL_SOURCES", {}, cmdId,
                              "manualXRayOffAll", ok ? "Confirmed OFF" : err.message,
                              ok);
    if (!ok) {
        (void)emergencyStopAll(err.message);
        if (leaseToRelease != 0) {
            releaseLease(leaseToRelease, SystemState::FaultLocked);
        }
        return CommandResult::failed(err, cmdId);
    }
    if (leaseToRelease != 0 && !wasCoAttached) {
        releaseLease(leaseToRelease, SystemState::Idle);
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::emergencyStopAll(const std::string &reason) {
    return emergencyStopAllDetailed(reason).overall;
}

EmergencyStopSummary DeviceManager::emergencyStopAllDetailed(const std::string &reason) {
    const auto cmdId = nextCommandId();
    // P0-2 & Round 6 P0: Coalesce concurrent E-Stop callers onto ONE shared_future<EmergencyStopSummary>
    // preserving per-subsystem confirmation truth (sources, motion, detectors) so concurrent callers
    // never return premature success and multi-device failures never misreport a disconnected subsystem
    // as confirmed stopped!
    EmergencyStopSummary finalSummary;
    finalSummary.overall = CommandResult::failed(
        ErrorInfo::make(ErrorCategory::Unknown, "SYSTEM", "emergencyStopAll",
                        "急停执行异常中断", 999, true),
        cmdId);
    std::shared_ptr<std::promise<EmergencyStopSummary>> ownPromise;
    std::shared_future<EmergencyStopSummary> waitFuture;
    std::shared_ptr<const std::function<void(const ErrorInfo &)>> hook;
    std::shared_ptr<const std::function<void()>> afterLatchHook;
    const ErrorInfo err = ErrorInfo::make(
        ErrorCategory::Interlock, "SYSTEM", "emergencyStopAll", reason, 999, true);
    {
        // Strict lock order: emergencyStopMutex -> mutex. Atomically publish activeEmergencyStopFuture
        // AND latch FaultLocked + bump faultEpoch together so resetDeviceFaultsAndRecover() can
        // snapshot (inFlight, faultEpoch) without any window between future creation and latch!
        // Prepare all potentially throwing allocations BEFORE mutating shared future state;
        // copying shared_ptr<const std::function<...>> is guaranteed noexcept.
        std::lock_guard<std::mutex> lk(impl_->emergencyStopMutex);
        std::lock_guard<std::mutex> stateLk(impl_->mutex);
        impl_->latchFaultStateAlreadyLocked();
        if (impl_->activeEmergencyStopFuture.valid()) {
            waitFuture = impl_->activeEmergencyStopFuture;
        } else {
            auto candidatePromise = std::make_shared<std::promise<EmergencyStopSummary>>();
            auto candidateFuture = candidatePromise->get_future().share();
            hook = impl_->emergencyHook;
            afterLatchHook = impl_->emergencyStopAfterLatchHookForTest;
            // All throwing operations finished above; publishing below is strictly noexcept.
            ownPromise = std::move(candidatePromise);
            impl_->activeEmergencyStopFuture = std::move(candidateFuture);
            impl_->emergencyStopInFlight.store(true, std::memory_order_release);
        }
    }
    // Arm InFlightPublisher IMMEDIATELY after releasing the latch lock and BEFORE any external
    // alarm/log/hook callback runs: even if an external sink or callback throws, activeEmergencyStopFuture
    // and emergencyStopInFlight are guaranteed to clear and fulfill without broken_promise!
    struct InFlightPublisher {
        Impl *impl;
        std::shared_ptr<std::promise<EmergencyStopSummary>> promise;
        EmergencyStopSummary *summary;
        ~InFlightPublisher() noexcept {
            if (!promise) {
                return;
            }
            {
                std::lock_guard<std::mutex> lk(impl->emergencyStopMutex);
                impl->activeEmergencyStopFuture = {};
                impl->emergencyStopInFlight.store(false, std::memory_order_release);
            }
            try {
                promise->set_value(*summary);
            } catch (...) {
            }
        }
    } publisher{impl_.get(), ownPromise, &finalSummary};

    // Isolate external LogSink / onChange exceptions so a faulty observer can NEVER abort
    // hardware stop dispatch or prevent coalesced callers from receiving the stop result.
    try {
        impl_->alarms.raiseAlarm(AlarmSeverity::Critical,
                                 err.deviceId.empty() ? "SYSTEM" : err.deviceId,
                                 {}, 0, err.nativeCode,
                                 "进入 FaultLocked 安全锁定：" + err.message);
    } catch (...) {
    }
    if (waitFuture.valid()) {
        return waitFuture.get();
    }

    impl_->autoCalCancelRequested.store(true, std::memory_order_release);
    if (afterLatchHook) {
        (*afterLatchHook)();
    }
    // Notify active acquisition thread FIRST so it stops issuing commands before
    // blocking hardware stop RPCs complete (P1-06), then stop all devices in parallel
    // and verify EVERY device stop result (A4 / Round 6 P0).
    if (hook) {
        try {
            (*hook)(err);
        } catch (...) {
        }
    }
    enum class SubsystemKind { Source, Motion, Detector };
    struct StopOutcome {
        SubsystemKind kind;
        std::string device;
        CommandResult result;
    };
    std::vector<std::future<StopOutcome>> stopJobs;
    auto pushSourceStop = [&](SourceId sid, IXRaySource *s) {
        if (!s) return;
        stopJobs.push_back(std::async(std::launch::async, [this, sid, s, cmdId]() -> StopOutcome {
            const auto r = s->requestXRayOff(cmdId);
            const auto snap = s->snapshot();
            const bool readOnlyOff =
                !r.ok() && r.error.category == ErrorCategory::PermissionDenied &&
                snap.confirmedXRayOff();
            const bool safeOff = snap.confirmedXRayOff() || impl_->isSourceCleanlyOffline(sid, snap);
            if ((r.ok() || readOnlyOff) && safeOff) {
                return {SubsystemKind::Source, toString(sid), CommandResult::success(cmdId)};
            }
            const ErrorInfo failErr = !r.ok() && !readOnlyOff
                ? r.error
                : ErrorInfo::make(ErrorCategory::Unknown, toString(sid), "emergencyStopAll",
                                  "急停未能确认射线源已实际关束（A4/R03）", 903, true);
            return {SubsystemKind::Source, toString(sid), CommandResult::failed(failErr, cmdId)};
        }));
    };
    pushSourceStop(SourceId::S600, impl_->suite.s600);
    pushSourceStop(SourceId::S300, impl_->suite.s300);

    if (impl_->suite.motion) {
        stopJobs.push_back(std::async(std::launch::async, [this, m = impl_->suite.motion, cmdId]() -> StopOutcome {
            const auto before = m->snapshot();
            // P0-3: Only unconfigured/never-connected or cleanly-disconnected PLC may skip stopAll.
            // Mid-session PLC communication loss MUST NOT be treated as confirmed stopped!
            if (impl_->isMotionCleanlyOffline(before)) {
                return {SubsystemKind::Motion, "MOTION", CommandResult::success(cmdId)};
            }
            if (before.connection == ConnectionState::Disconnected) {
                return {SubsystemKind::Motion, "MOTION", CommandResult::failed(
                    ErrorInfo::make(ErrorCategory::Transport, "MOTION", "emergencyStopAll",
                                    "PLC 在运行期间失联，缺少新鲜静止反馈，无法确认运动轴已停止（P0-3/R03）", 904, true),
                    cmdId)};
            }
            const auto r = m->stopAll(true);
            const auto after = m->snapshot();
            if (r.ok() && after.connection == ConnectionState::Connected &&
                after.quality == DataQuality::Fresh && after.allAxesStopped()) {
                return {SubsystemKind::Motion, "MOTION", CommandResult::success(cmdId)};
            }
            const ErrorInfo failErr = !r.ok()
                ? r.error
                : ErrorInfo::make(
                      after.connection != ConnectionState::Connected ? ErrorCategory::Transport : ErrorCategory::Unknown,
                      "MOTION", "emergencyStopAll",
                      after.connection != ConnectionState::Connected
                          ? "发出停轴后 PLC 失联，无法确认运动轴已静止（P0-3/R03）"
                          : "急停未能确认运动轴新鲜静止反馈（P0-3/A4/R03）",
                      904, true);
            return {SubsystemKind::Motion, "MOTION", CommandResult::failed(failErr, cmdId)};
        }));
    }
    auto pushDetStop = [&](const char *name, IDetector *d) {
        if (!d) return;
        stopJobs.push_back(std::async(std::launch::async, [name, d, cmdId]() -> StopOutcome {
            const auto before = d->snapshot();
            if (before.connection == ConnectionState::Disconnected && !before.acquiring && !before.calibrating) {
                return {SubsystemKind::Detector, name, CommandResult::success(cmdId)};
            }
            CommandResult calRes = CommandResult::success(cmdId);
            if (before.calibrating) {
                calRes = d->cancelCalibration();
            }
            const auto stopRes = d->stop(cmdId);
            const auto after = d->snapshot();
            if (calRes.ok() && stopRes.ok() && !after.acquiring && !after.calibrating) {
                return {SubsystemKind::Detector, name, CommandResult::success(cmdId)};
            }
            const ErrorInfo failErr = !stopRes.ok()
                ? stopRes.error
                : (!calRes.ok()
                       ? calRes.error
                       : ErrorInfo::make(ErrorCategory::HardwareFault, name, "emergencyStopAll",
                                         "急停未能确认探测器已停止采集/校准（A4/R03）", 905, true));
            return {SubsystemKind::Detector, name, CommandResult::failed(failErr, cmdId)};
        }));
    };
    pushDetStop("D4343", impl_->suite.d4343);
    pushDetStop("DLINE", impl_->suite.dline);

    bool allStopped = true;
    ErrorInfo firstStopErr;
    std::string failedDevices;
    bool allSourcesOk = true;
    bool allMotionOk = true;
    bool allDetectorsOk = true;
    ErrorInfo sourceErr;
    ErrorInfo motionErr;
    ErrorInfo detectorErr;
    std::string sourceFailMsg;
    std::string detectorFailMsg;

    for (auto &job : stopJobs) {
        if (!job.valid()) continue;
        const auto outcome = job.get();
        if (!outcome.result.ok()) {
            allStopped = false;
            if (firstStopErr.ok()) firstStopErr = outcome.result.error;
            if (!failedDevices.empty()) failedDevices += ", ";
            failedDevices += outcome.device + "(" + outcome.result.error.message + ")";
            switch (outcome.kind) {
            case SubsystemKind::Source:
                allSourcesOk = false;
                if (sourceErr.ok()) sourceErr = outcome.result.error;
                if (!sourceFailMsg.empty()) sourceFailMsg += "; ";
                sourceFailMsg += outcome.device + ": " + outcome.result.error.message;
                break;
            case SubsystemKind::Motion:
                allMotionOk = false;
                if (motionErr.ok()) motionErr = outcome.result.error;
                break;
            case SubsystemKind::Detector:
                allDetectorsOk = false;
                if (detectorErr.ok()) detectorErr = outcome.result.error;
                if (!detectorFailMsg.empty()) detectorFailMsg += "; ";
                detectorFailMsg += outcome.device + ": " + outcome.result.error.message;
                break;
            }
        }
    }

    if (allSourcesOk) {
        finalSummary.beamOffResult = CommandResult::success(cmdId);
    } else {
        sourceErr.message = sourceFailMsg;
        finalSummary.beamOffResult = CommandResult::failed(sourceErr, cmdId);
    }
    if (allMotionOk) {
        finalSummary.motionStopResult = CommandResult::success(cmdId);
    } else {
        finalSummary.motionStopResult = CommandResult::failed(motionErr, cmdId);
    }
    if (allDetectorsOk) {
        finalSummary.detectorStopResult = CommandResult::success(cmdId);
    } else {
        detectorErr.message = detectorFailMsg;
        finalSummary.detectorStopResult = CommandResult::failed(detectorErr, cmdId);
    }

    if (!allStopped) {
        finalSummary.overall = CommandResult::failed(firstStopErr, cmdId);
        try {
            impl_->alarms.raiseAlarm(AlarmSeverity::Critical,
                                     firstStopErr.deviceId.empty() ? "SYSTEM" : firstStopErr.deviceId,
                                     {}, cmdId, firstStopErr.nativeCode,
                                     "急停收束部分失败（保持 FaultLocked）：" + failedDevices);
        } catch (...) {
        }
        try {
            impl_->alarms.recordAudit(currentRole(), "Safety", "SYSTEM", {}, cmdId,
                                      "emergencyStopAll", "FAILED: " + failedDevices, false);
        } catch (...) {
        }
        return finalSummary;
    }
    finalSummary.overall = CommandResult::success(cmdId);
    try {
        impl_->alarms.recordAudit(currentRole(), "Safety", "SYSTEM", {}, cmdId,
                                  "emergencyStopAll", "All sources/detectors/axes confirmed stopped: " + reason,
                                  true);
    } catch (...) {
    }
    return finalSummary;
}

CommandResult DeviceManager::requestSwitchPair(
    PairId targetPair,
    bool confirmAbortRunningTask,
    const std::function<void(const std::string &reason)> &abortRunningTaskHook) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess("SwitchingCoordinator", "requestSwitchPair", cmdId);
    if (!authRes.ok()) return authRes;
    PairId previousPair{};
    std::uint64_t mySwitchEpoch = 0;
    std::function<void(const std::string &)> fallbackAbortHook;
    bool wasRunning = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state == SystemState::Switching) {
            // Step 2 / T04: Re-entrant switch requests must return Busy!
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Busy, "SwitchingCoordinator",
                                "requestSwitchPair", "组合切换正在执行中，拒绝重入请求"),
                cmdId);
        }
        if (impl_->state == SystemState::FaultLocked) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Interlock, "SwitchingCoordinator",
                                "requestSwitchPair",
                                "系统处于 FaultLocked 锁定状态，禁止切换组合"),
                cmdId);
        }
        if (impl_->activePair == targetPair && impl_->state == SystemState::Idle) {
            return CommandResult::success(cmdId);
        }
        wasRunning =
            (impl_->state == SystemState::Preparing ||
             impl_->state == SystemState::Acquiring ||
             impl_->state == SystemState::Maintenance);
        if (wasRunning && !confirmAbortRunningTask) {
            // Step 1 / T03: Unconfirmed switch while running produces ZERO hardware actions!
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Busy, "SwitchingCoordinator",
                                "requestSwitchPair",
                                "当前有任务正在运行，请确认中止当前任务后再切换组合"),
                cmdId);
        }

        // Step 2 & 3: Lock target, enter Switching, revoke active lease!
        previousPair = impl_->activePair;
        impl_->pendingPair = targetPair;
        impl_->currentLease.reset();
        impl_->manualXRayLeaseId = 0;
        impl_->manualXRayCoAttached = false;
        impl_->directCoLeaseId = 0;
        impl_->calibrationLeaseId = 0;
        impl_->state = SystemState::Switching;
        mySwitchEpoch = ++impl_->switchEpoch;
        ++impl_->epochCounter; // Invalidate old epoch immediately!
        fallbackAbortHook = impl_->abortActiveRunHook;
    }

    const int testDelay = impl_->switchDelayForTestMs.load();
    if (testDelay > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(testDelay));
    }

    // #8: ALWAYS abort & wait for active scan even if caller omitted abortRunningTaskHook!
    const std::string abortMsg =
        std::string("Aborted due to pair switch to ") + toString(targetPair);
    if (abortRunningTaskHook) {
        abortRunningTaskHook(abortMsg);
    } else if (wasRunning && fallbackAbortHook) {
        fallbackAbortHook(abortMsg);
    }

    // Step 3 & 4: Stop both sources, stop motion, stop old detector, and verify ACTUAL feedback!
    const auto off600 = impl_->suite.s600 ? impl_->suite.s600->requestXRayOff(cmdId)
                                          : CommandResult::success();
    const auto off300 = impl_->suite.s300 ? impl_->suite.s300->requestXRayOff(cmdId)
                                          : CommandResult::success();
    const auto stopMot = impl_->suite.motion ? impl_->suite.motion->stopAll(false)
                                             : CommandResult::success();
    if (auto *oldDet = impl_->det(pairDetector(previousPair))) {
        (void)oldDet->stop(cmdId);
    }

    const bool s600ConfirmedOff =
        impl_->suite.s600 && impl_->suite.s600->snapshot().confirmedXRayOff();
    const bool s300ConfirmedOff =
        impl_->suite.s300 && impl_->suite.s300->snapshot().confirmedXRayOff();
    const bool motionConfirmedStopped =
        impl_->suite.motion && impl_->suite.motion->snapshot().allAxesStopped();
    const bool s600StopOk =
        off600.ok() ||
        (off600.error.category == ErrorCategory::PermissionDenied && s600ConfirmedOff);
    const bool s300StopOk =
        off300.ok() ||
        (off300.error.category == ErrorCategory::PermissionDenied && s300ConfirmedOff);

    if (!s600StopOk || !s300StopOk || !stopMot.ok() ||
        !s600ConfirmedOff || !s300ConfirmedOff || !motionConfirmedStopped) {
        // Step 4 / Section 7.2 / T04: Cannot verify safe hardware stop -> FaultLocked!
        const ErrorInfo lockErr = ErrorInfo::make(
            ErrorCategory::Unknown, "SwitchingCoordinator", "verifySafeStop",
            "组合切换期间无法核实双源关束或运动停止实际反馈，已进入 FaultLocked",
            704, true);
        impl_->enterFaultLocked(lockErr);
        impl_->alarms.recordAudit(currentRole(), "PairSwitch",
                                  toString(targetPair), {}, cmdId,
                                  "requestSwitchPair", lockErr.message, false);
        return CommandResult::failed(lockErr, cmdId);
    }

    // Step 6 & 7: Verify target pair device identities, readiness, geometry & calibration!
    auto *newSrc = impl_->src(pairSource(targetPair));
    auto *newDet = impl_->det(pairDetector(targetPair));
    const auto srcSnap = newSrc ? newSrc->snapshot() : SourceSnapshot{};
    const auto detSnap = newDet ? newDet->snapshot() : DetectorSnapshot{};
    const auto colSnap = impl_->suite.collimator
                             ? impl_->suite.collimator->snapshot()
                             : CollimatorSnapshot{};
    const auto fltSnap = impl_->suite.filter
                             ? impl_->suite.filter->snapshot()
                             : FilterSnapshot{};
    const auto prof = impl_->catalog.pairProfile(targetPair);

    ErrorInfo checkErr;
    if (!newSrc || srcSnap.connection != ConnectionState::Connected ||
        srcSnap.quality != DataQuality::Fresh) {
        checkErr = ErrorInfo::make(
            ErrorCategory::NotReady, toString(pairSource(targetPair)),
            "SwitchCheck", "目标射线源未连接或状态无效");
    } else if (!newDet || detSnap.connection != ConnectionState::Connected ||
               detSnap.quality != DataQuality::Fresh) {
        checkErr = ErrorInfo::make(
            ErrorCategory::NotReady, toString(pairDetector(targetPair)),
            "SwitchCheck", "目标探测器未连接或状态无效");
    } else {
        if (pairSource(targetPair) == SourceId::S600) {
            if (srcSnap.actualFocus != prof.focalSpot) {
                CommandRequest r{cmdId, "S600", "switch", {}};
                const auto fr = newSrc->selectFocus(prof.focalSpot, r);
                if (!fr.ok()) checkErr = fr.error;
            }
            if (checkErr.ok() && impl_->suite.collimator) {
                CommandRequest r{cmdId, "COL600", "switch", {}};
                const auto cr = impl_->suite.collimator->setAperture(
                    prof.collimatorHorizMm, prof.collimatorVertMm, r);
                if (!cr.ok()) checkErr = cr.error;
            }
        } else if (impl_->suite.filter) {
            CommandRequest r{cmdId, "FILTER300", "switch", {}};
            const auto flr = impl_->suite.filter->selectSlot(prof.filterSlot, r);
            if (!flr.ok()) checkErr = flr.error;
        }

        if (checkErr.ok()) {
            const auto refreshedSrc = newSrc->snapshot();
            const auto refreshedCol = impl_->suite.collimator
                                          ? impl_->suite.collimator->snapshot()
                                          : colSnap;
            const auto refreshedFlt = impl_->suite.filter
                                          ? impl_->suite.filter->snapshot()
                                          : fltSnap;
            checkErr = impl_->catalog.verifyCompatibility(
                targetPair, refreshedSrc.identity.serialNumber,
                detSnap.identity.serialNumber, prof.detectorModeId,
                refreshedSrc.actualFocus, refreshedFlt.actualSlot,
                refreshedCol.actualHorizontalMm, refreshedCol.actualVerticalMm,
                prof.defaultKv);
        }
    }

    if (!checkErr.ok()) {
        // Section 7.2 / R02: Only return to Idle if we STILL own this switch transaction
        // and no concurrent FaultLocked/emergencyStop occurred while unlocked!
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->pendingPair.reset();
            if (impl_->state != SystemState::Switching || impl_->switchEpoch != mySwitchEpoch) {
                const ErrorInfo lockErr = ErrorInfo::make(
                    ErrorCategory::Interlock, "SwitchingCoordinator", "requestSwitchPair",
                    "组合切换期间触发安全锁定或状态变更，禁止覆盖 FaultLocked（R02）",
                    705, true);
                return CommandResult::failed(lockErr, cmdId);
            }
            impl_->state = SystemState::Idle;
        }
        impl_->alarms.raiseAlarm(AlarmSeverity::Warning, checkErr.deviceId, {},
                                 cmdId, checkErr.nativeCode,
                                 "切换至组合 " + std::string(toString(targetPair)) +
                                     " 预检未通过：" + checkErr.message);
        impl_->alarms.recordAudit(currentRole(), "PairSwitch",
                                  toString(targetPair), {}, cmdId,
                                  "requestSwitchPair", checkErr.message, false);
        return CommandResult::rejected(checkErr, cmdId);
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pendingPair.reset();
        if (impl_->state != SystemState::Switching || impl_->switchEpoch != mySwitchEpoch) {
            const ErrorInfo lockErr = ErrorInfo::make(
                ErrorCategory::Interlock, "SwitchingCoordinator", "requestSwitchPair",
                "组合切换提交前触发安全锁定或状态变更，已拒绝提交并保持 FaultLocked（R02）",
                705, true);
            return CommandResult::failed(lockErr, cmdId);
        }
        impl_->activePair = targetPair;
        ++impl_->pairGen;
        ++impl_->epochCounter;
        impl_->state = SystemState::Idle;
    }
    impl_->alarms.recordAudit(currentRole(), "PairSwitch", toString(targetPair),
                              {}, cmdId, "requestSwitchPair",
                              "Switched cleanly without auto-emission", true);
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::resetDeviceFaultsAndRecover() {
    const auto cmdId = nextCommandId();
    // Atomically snapshot BOTH in-flight E-Stop future AND faultEpoch BEFORE waiting
    // (strict lock order: emergencyStopMutex -> mutex). Any new E-Stop arriving while
    // waiting will advance faultEpoch and cause this stale reset to be rejected!
    std::shared_future<EmergencyStopSummary> inFlight;
    std::uint64_t resetStartFaultEpoch = 0;
    std::shared_ptr<const std::function<void()>> preWaitHook;
    std::shared_ptr<const std::function<void()>> preCommitHook;
    {
        std::lock_guard<std::mutex> esLk(impl_->emergencyStopMutex);
        std::lock_guard<std::mutex> lock(impl_->mutex);
        inFlight = impl_->activeEmergencyStopFuture;
        resetStartFaultEpoch = impl_->faultEpoch;
        preWaitHook = impl_->resetBeforeWaitHookForTest;
        preCommitHook = impl_->resetBeforeCommitHookForTest;
    }
    if (inFlight.valid()) {
        if (preWaitHook) {
            (*preWaitHook)();
        }
        inFlight.wait();
        std::lock_guard<std::mutex> esLk(impl_->emergencyStopMutex);
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->activeEmergencyStopFuture.valid() ||
            impl_->emergencyStopInFlight.load(std::memory_order_acquire) ||
            impl_->faultEpoch != resetStartFaultEpoch) {
            return CommandResult::failed(
                ErrorInfo::make(ErrorCategory::Interlock, "SYSTEM", "recover",
                                "等待急停完成期间发生新的急停或安全故障，保持 FaultLocked"),
                cmdId);
        }
    }

    // Record the alarm sequence watermark BEFORE hardware/gate verification so only alarms
    // observed prior to verified recovery can be marked inactive (never clearing concurrent new
    // or re-triggered alarms, even with an identical reason string).
    const std::uint64_t verifiedAlarmSeq = impl_->alarms.currentAlarmSeq();
    CommandRequest req{cmdId, "SYSTEM", "reset", {}};

    bool s600Cleared = false;
    bool s300Cleared = false;
    bool motCleared = false;
    bool colCleared = false;
    bool fltCleared = false;
    if (impl_->suite.s600) {
        s600Cleared = impl_->suite.s600->resetFault(req).ok();
    }
    if (impl_->suite.s300) {
        s300Cleared = impl_->suite.s300->resetFault(req).ok();
    }
    if (impl_->suite.motion) {
        motCleared = impl_->suite.motion->resetFault(req).ok();
    }
    if (impl_->suite.collimator) {
        colCleared = impl_->suite.collimator->resetFault(req).ok();
    }
    if (impl_->suite.filter) {
        fltCleared = impl_->suite.filter->resetFault(req).ok();
    }

    const auto gateErr = evaluateRuntimeSafetyGate();
    if (!gateErr.ok()) {
        impl_->alarms.recordAudit(currentRole(), "FaultReset", "SYSTEM", {},
                                  cmdId, "resetDeviceFaultsAndRecover",
                                  gateErr.message, false);
        return CommandResult::failed(gateErr, cmdId);
    }

    const bool s600Off = !impl_->suite.s600 || impl_->suite.s600->snapshot().confirmedXRayOff();
    const bool s300Off = !impl_->suite.s300 || impl_->suite.s300->snapshot().confirmedXRayOff();
    const bool motStop = !impl_->suite.motion || impl_->suite.motion->snapshot().allAxesStopped();
    if (!s600Off || !s300Off || !motStop) {
        return CommandResult::failed(
            ErrorInfo::make(ErrorCategory::NotReady, "SYSTEM", "recover",
                            "仍无法确认双源关束与全轴静止，保持 FaultLocked"),
            cmdId);
    }

    if (preCommitHook) {
        (*preCommitHook)();
    }

    {
        // Strict lock order: emergencyStopMutex -> mutex. Commit FaultLocked -> Idle ONLY
        // if no new emergency stop started and faultEpoch is still unchanged!
        std::lock_guard<std::mutex> esLk(impl_->emergencyStopMutex);
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->activeEmergencyStopFuture.valid() ||
            impl_->emergencyStopInFlight.load(std::memory_order_acquire) ||
            impl_->faultEpoch != resetStartFaultEpoch) {
            return CommandResult::failed(
                ErrorInfo::make(ErrorCategory::Interlock, "SYSTEM", "recover",
                                "复位期间发生新的急停或安全故障，保持 FaultLocked"),
                cmdId);
        }
        if (impl_->state == SystemState::FaultLocked) {
            impl_->state = SystemState::Idle;
        }
    }

    // Clear ONLY alarms up to verifiedAlarmSeq AFTER state commit succeeds, strictly outside device locks!
    if (s600Cleared) impl_->alarms.markDeviceFaultCleared("S600", verifiedAlarmSeq);
    if (s300Cleared) impl_->alarms.markDeviceFaultCleared("S300", verifiedAlarmSeq);
    if (motCleared) {
        impl_->alarms.markDeviceFaultCleared("MOTION", verifiedAlarmSeq);
        for (const auto ax : kAllAxes)
            impl_->alarms.markDeviceFaultCleared(toString(ax), verifiedAlarmSeq);
    }
    if (colCleared) impl_->alarms.markDeviceFaultCleared("COL600", verifiedAlarmSeq);
    if (fltCleared) impl_->alarms.markDeviceFaultCleared("FILTER300", verifiedAlarmSeq);
    impl_->alarms.markDeviceFaultCleared("SAFETY", verifiedAlarmSeq);
    impl_->alarms.markDeviceFaultCleared("SYSTEM", verifiedAlarmSeq);
    impl_->alarms.markDeviceFaultCleared("SwitchingCoordinator", verifiedAlarmSeq);
    impl_->alarms.recordAudit(currentRole(), "FaultReset", "SYSTEM", {}, cmdId,
                              "resetDeviceFaultsAndRecover",
                              "Recovered to Idle after hardware verification", true);
    return CommandResult::success(cmdId);
}

void DeviceManager::setEmergencyStopAfterLatchHookForTest(std::function<void()> hook) {
    auto sharedHook = hook
        ? std::make_shared<const std::function<void()>>(std::move(hook))
        : std::shared_ptr<const std::function<void()>>();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->emergencyStopAfterLatchHookForTest = std::move(sharedHook);
}

void DeviceManager::setResetBeforeWaitHookForTest(std::function<void()> hook) {
    auto sharedHook = hook
        ? std::make_shared<const std::function<void()>>(std::move(hook))
        : std::shared_ptr<const std::function<void()>>();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->resetBeforeWaitHookForTest = std::move(sharedHook);
}

void DeviceManager::setResetBeforeCommitHookForTest(std::function<void()> hook) {
    auto sharedHook = hook
        ? std::make_shared<const std::function<void()>>(std::move(hook))
        : std::shared_ptr<const std::function<void()>>();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->resetBeforeCommitHookForTest = std::move(sharedHook);
}

ErrorInfo DeviceManager::evaluateRuntimeSafetyGate(
    std::chrono::milliseconds maxStaleAge) const {
    const auto lease = activeLease();
    const bool requireSource = !lease.has_value() || lease->allowXRay;
    const bool requireDetector = !lease.has_value() || lease->allowDetector;
    const bool allowXRay = lease.has_value() && lease->allowXRay;
    return evaluateRuntimeSafetyGateScoped(maxStaleAge, requireSource, requireDetector, allowXRay);
}

ErrorInfo DeviceManager::evaluateRuntimeSafetyGateScoped(
    std::chrono::milliseconds maxStaleAge,
    bool requireSource,
    bool requireDetector,
    bool allowXRay) const {
    auto isTimestampStale = [&](SteadyClock::time_point tp) -> bool {
        if (maxStaleAge.count() <= 0) return false;
        if (tp == SteadyClock::time_point{}) return true;
        const auto now = SteadyClock::now();
        return now > tp && (now - tp) > maxStaleAge;
    };

    if (!impl_->suite.safety) {
        return ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "SafetyGate",
                               "安全联锁监测器未接入");
    }
    const auto safeSnap = impl_->suite.safety->snapshot();
    if (!safeSnap.allClear()) {
        if (safeSnap.connection != ConnectionState::Connected && !safeSnap.lastError.ok()) {
            return safeSnap.lastError;
        }
        if (safeSnap.quality != DataQuality::Fresh) {
            return safeSnap.lastError.ok()
                       ? ErrorInfo::make(ErrorCategory::StaleSnapshot, "SAFETY",
                                         "SafetyGate", "安全联锁状态快照已过期或未知")
                       : ErrorInfo::make(ErrorCategory::StaleSnapshot, "SAFETY",
                                         safeSnap.lastError.operation, safeSnap.lastError.message,
                                         safeSnap.lastError.nativeCode, safeSnap.lastError.requiresFieldAttention);
        }
        return safeSnap.lastError.ok()
                   ? ErrorInfo::make(ErrorCategory::Interlock, "SAFETY",
                                     "SafetyGate", "安全联锁未通过或已断开")
                   : safeSnap.lastError;
    }
    if (isTimestampStale(safeSnap.updatedAt)) {
        return ErrorInfo::make(ErrorCategory::StaleSnapshot, "SAFETY",
                               "SafetyGate", "安全联锁状态时间戳超过允许最大新鲜度");
    }

    // T21 / P1-05: Always evaluate INACTIVE source anomalies BEFORE active-source
    // !allowXRay off-transition checks so inactive-source rogue emission or unconfirmed
    // OFF can NEVER be shadowed by an active source's transient off-state during Switching.
    const PairId curPair = activePair();
    const SourceId inactiveId =
        pairSource(curPair) == SourceId::S600 ? SourceId::S300 : SourceId::S600;
    if (auto *inact = impl_->src(inactiveId)) {
        const auto inactSnap = inact->snapshot();
        if (inactSnap.xrayActualOn.value_or(false)) {
            return ErrorInfo::make(
                ErrorCategory::Interlock, toString(inactiveId),
                "RogueEmissionGuard",
                "检测到非活动射线源异常出束！立即执行双源紧急关束并锁定（T21）",
                921, true);
        }
        if (!impl_->isSourceCleanlyOffline(inactiveId, inactSnap) &&
            !inactSnap.confirmedXRayOff()) {
            return ErrorInfo::make(
                ErrorCategory::Interlock, toString(inactiveId),
                "InactiveSourceUnconfirmedOff",
                "非活动射线源意外断开、状态未知或已过期，无法确认安全关束（A2/P1-05）",
                922, true);
        }
    }

    // T06: Verify active source & active detector connection and snapshot freshness!
    if (auto *actSrc = impl_->src(pairSource(curPair))) {
        const auto sSnap = actSrc->snapshot();
        if (!sSnap.identity.simulated && sSnap.xrayActualOn.value_or(false) &&
            !Impl::realSourceInterlockPermitted(sSnap, safeSnap)) {
            return ErrorInfo::make(
                ErrorCategory::Interlock, toString(pairSource(curPair)),
                "MixedModeLiveEmission",
                sSnap.allowTubeInterlockWithoutSafetyIo
                    ? "检测到真实射线源本体联锁/真空/冷却异常下仍在出束！立即执行紧急关束锁定（R01-TubeInterlock）"
                    : "检测到真实射线源在模拟安全联锁下出束！立即执行紧急关束锁定（R01）",
                901, true);
        }
        if (!allowXRay && sSnap.connection == ConnectionState::Faulted) {
            return ErrorInfo::make(
                ErrorCategory::HardwareFault, toString(pairSource(curPair)),
                "ActiveSourceFaulted",
                "当前活动射线源处于故障状态且关束状态未确认",
                922, true);
        }
        const bool srcCleanOffline = impl_->isSourceCleanlyOffline(pairSource(curPair), sSnap);
        if (requireSource || !srcCleanOffline) {
            if (sSnap.connection != ConnectionState::Connected) {
                if (!srcCleanOffline) {
                    return ErrorInfo::make(ErrorCategory::Interlock,
                                           toString(pairSource(curPair)),
                                           "ActiveSourceUnexpectedDisconnect",
                                           "当前活动射线源意外断开，关束状态未确认（A2/R03）",
                                           923, true);
                }
            } else {
                if (sSnap.quality != DataQuality::Fresh || isTimestampStale(sSnap.updatedAt)) {
                    return ErrorInfo::make(ErrorCategory::StaleSnapshot,
                                           toString(pairSource(curPair)),
                                           "ActiveSourceHealth",
                                           "当前活动射线源状态快照已过期（Stale/Unknown）");
                }
                if (sSnap.isLockingXray) {
                    return ErrorInfo::make(ErrorCategory::HardwareFault,
                                           toString(pairSource(curPair)),
                                           "FlashoverLock",
                                           "当前活动射线源处于飞弧/高压锁定状态（IsLockingXray）");
                }
            }
        }
        // Active-source !allowXRay emission / unconfirmed-OFF checks run AFTER non-transient
        // interlock, inactive-source, fault, staleness, and flashover checks, and BEFORE
        // non-critical NotReady checks.
        if (!allowXRay) {
            if (sSnap.xrayActualOn.value_or(false)) {
                return ErrorInfo::make(
                    ErrorCategory::Interlock, toString(pairSource(curPair)),
                    "ActiveRogueEmissionGuard",
                    "检测到活动射线源在无出束授权状态下异常出束！立即执行紧急关束并锁定",
                    921, true);
            }
            if (sSnap.connection == ConnectionState::Connected && !sSnap.confirmedXRayOff()) {
                return ErrorInfo::make(
                    ErrorCategory::Interlock, toString(pairSource(curPair)),
                    "ActiveSourceUnconfirmedOff",
                    "活动射线源在非出束状态下关束反馈未知，无法确认安全关束",
                    922, true);
            }
        }
        if (requireSource && sSnap.connection != ConnectionState::Connected) {
            return ErrorInfo::make(ErrorCategory::NotReady,
                                   toString(pairSource(curPair)),
                                   "ActiveSourceHealth",
                                   "当前活动射线源未连接");
        }
    }
    if (requireDetector) {
        if (auto *actDet = impl_->det(pairDetector(curPair))) {
            const auto dSnap = actDet->snapshot();
            if (dSnap.connection != ConnectionState::Connected) {
                if (!dSnap.lastError.ok()) return dSnap.lastError;
                return ErrorInfo::make(ErrorCategory::NotReady,
                                       toString(pairDetector(curPair)),
                                       "ActiveDetectorHealth",
                                       "当前活动探测器未连接");
            }
            if (dSnap.quality != DataQuality::Fresh || isTimestampStale(dSnap.updatedAt)) {
                return ErrorInfo::make(ErrorCategory::StaleSnapshot,
                                       toString(pairDetector(curPair)),
                                       "ActiveDetectorHealth",
                                       "当前活动探测器状态快照已过期（Stale/Unknown）");
            }
        }
    }
    return ErrorInfo::none();
}

void DeviceManager::pollWatchdogSafetyGate() {
    SystemState beforeState{};
    std::uint64_t beforeSwitchEpoch = 0;
    std::optional<DeviceLease> lease;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        beforeState = impl_->state;
        beforeSwitchEpoch = impl_->switchEpoch;
        lease = impl_->currentLease;
    }
    if (beforeState == SystemState::Unconfigured) {
        return;
    }
    if (beforeState == SystemState::FaultLocked) {
        // Even when already FaultLocked, enforce immediate beam-off if any source is still emitting
        // (skip redundant calls while emergencyStopAll is already turning sources OFF).
        if (!impl_->emergencyStopInFlight.load(std::memory_order_acquire)) {
            for (auto *s : {impl_->suite.s600, impl_->suite.s300}) {
                if (s && s->snapshot().xrayActualOn.value_or(false)) {
                    (void)s->requestXRayOff(nextCommandId());
                }
            }
        }
        return;
    }

    const bool switchingBefore = (beforeState == SystemState::Switching);
    const bool requireSource = switchingBefore ? false : (!lease.has_value() || lease->allowXRay);
    const bool requireDetector = switchingBefore ? false : (!lease.has_value() || lease->allowDetector);
    const bool allowXRay = !switchingBefore && lease.has_value() && lease->allowXRay;
    const auto err = evaluateRuntimeSafetyGateScoped(
        std::chrono::milliseconds(5000), requireSource, requireDetector, allowXRay);
    if (err.ok()) {
        return;
    }

    SystemState afterState{};
    std::uint64_t afterSwitchEpoch = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        afterState = impl_->state;
        afterSwitchEpoch = impl_->switchEpoch;
    }

    // Watchdog-only transient handling: while requestSwitchPair has revoked the lease and is
    // actively turning the active source OFF (verifying confirmedXRayOff itself), ignore ONLY
    // the active source's expected off-transition. Real interlocks, stale feedback, faults,
    // and inactive-source anomalies are evaluated above and ALWAYS trip emergencyStopAll!
    const bool isSwitchingActiveOffTransient =
        (err.operation == "ActiveRogueEmissionGuard" ||
         err.operation == "ActiveSourceUnconfirmedOff") &&
        (beforeState == SystemState::Switching ||
         afterState == SystemState::Switching ||
         afterSwitchEpoch != beforeSwitchEpoch);
    if (isSwitchingActiveOffTransient) {
        return;
    }

    const bool activeState =
        (afterState == SystemState::Preparing || afterState == SystemState::Acquiring ||
         afterState == SystemState::Maintenance || afterState == SystemState::Stopping);
    const bool criticalHazard =
        (err.category == ErrorCategory::Interlock ||
         err.category == ErrorCategory::StaleSnapshot ||
         err.category == ErrorCategory::HardwareFault);
    bool realIdleDoorOnly = false;
    if (afterState == SystemState::Idle && !activeState && impl_->suite.safety) {
        const auto safeSnap = impl_->suite.safety->snapshot();
        realIdleDoorOnly = err.deviceId == "SAFETY" && err.operation == "DoorInterlock" &&
                           impl_->idleDoorOpen(safeSnap, afterState);
    }
    if (afterState != SystemState::FaultLocked && !realIdleDoorOnly &&
        (activeState || criticalHazard)) {
        (void)emergencyStopAll(err.message);
    }
}

ErrorInfo DeviceManager::checkRuntimeSafetyGate(
    std::chrono::milliseconds maxStaleAge) {
    std::optional<DeviceLease> lease;
    SystemState curSt{};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        lease = impl_->currentLease;
        curSt = impl_->state;
    }
    const bool switching = (curSt == SystemState::Switching);
    const bool requireSource = switching ? false : (!lease.has_value() || lease->allowXRay);
    const bool requireDetector = switching ? false : (!lease.has_value() || lease->allowDetector);
    const bool allowXRay = !switching && lease.has_value() && lease->allowXRay;
    return checkRuntimeSafetyGateScoped(maxStaleAge, requireSource, requireDetector, allowXRay);
}

ErrorInfo DeviceManager::checkRuntimeSafetyGateScoped(
    std::chrono::milliseconds maxStaleAge,
    bool requireSource,
    bool requireDetector,
    bool allowXRay) {
    SystemState beforeState{};
    std::uint64_t beforeSwitchEpoch = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        beforeState = impl_->state;
        beforeSwitchEpoch = impl_->switchEpoch;
    }
    const bool switchingBefore = (beforeState == SystemState::Switching);
    const auto err = evaluateRuntimeSafetyGateScoped(
        maxStaleAge,
        switchingBefore ? false : requireSource,
        switchingBefore ? false : requireDetector,
        switchingBefore ? false : allowXRay);
    SystemState afterState{};
    std::uint64_t afterSwitchEpoch = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        afterState = impl_->state;
        afterSwitchEpoch = impl_->switchEpoch;
    }
    const bool inOrCrossedSwitch =
        beforeState == SystemState::Switching ||
        afterState == SystemState::Switching ||
        afterSwitchEpoch != beforeSwitchEpoch;
    if (!err.ok()) {
        // Shared business safety gate NEVER turns Switching into success!
        // While a pair switch is turning the old active source OFF, reject business callers
        // fail-closed with Busy without falsely latching FaultLocked; all real interlock,
        // staleness, fault, and inactive-source hazards still trip emergencyStopAll & return err.
        if (inOrCrossedSwitch &&
            (err.operation == "ActiveRogueEmissionGuard" ||
             err.operation == "ActiveSourceUnconfirmedOff")) {
            return ErrorInfo::make(
                ErrorCategory::Busy, "SwitchingCoordinator",
                "checkRuntimeSafetyGate",
                "系统正在切换组合，禁止执行或恢复采集/出束操作");
        }
        const bool activeState =
            (afterState == SystemState::Preparing || afterState == SystemState::Acquiring ||
             afterState == SystemState::Maintenance || afterState == SystemState::Stopping);
        const bool criticalHazard =
            (err.category == ErrorCategory::Interlock ||
             err.category == ErrorCategory::StaleSnapshot ||
             err.category == ErrorCategory::HardwareFault);
        bool realIdleDoorOnly = false;
        if (afterState == SystemState::Idle && !activeState && impl_->suite.safety) {
            const auto safeSnap = impl_->suite.safety->snapshot();
            realIdleDoorOnly = err.deviceId == "SAFETY" && err.operation == "DoorInterlock" &&
                               impl_->idleDoorOpen(safeSnap, afterState);
        }
        if (afterState != SystemState::FaultLocked && !realIdleDoorOnly &&
            (activeState || criticalHazard)) {
            (void)emergencyStopAll(err.message);
        }
        return err;
    }
    if (inOrCrossedSwitch) {
        return ErrorInfo::make(
            ErrorCategory::Busy, "SwitchingCoordinator",
            "checkRuntimeSafetyGate",
            "系统正在切换组合或组合已变更，禁止执行或恢复采集/出束操作");
    }
    return ErrorInfo::none();
}

} // namespace ct::acq
