#include "DeviceManagerInternal.h"

namespace ct::acq {

CommandResult DeviceManager::connectSource(SourceId id) {
    const auto cmdId = nextCommandId();
    const auto st = systemState();
    // Communication recovery never clears the safety latch.
    if (st != SystemState::Unconfigured && st != SystemState::Idle && st != SystemState::FaultLocked) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "connectSource",
            "设备任务尚未结束，请停止当前任务后重连射线源"), cmdId);
    }
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "connectSource",
            "射线源实例未注册"), cmdId);
    }
    // Strictly read-only communication connect; NEVER auto-emits or runs warmup.
    const auto res = src->connect();
    impl_->alarms.recordAudit(currentRole(), "Source", toString(id), {}, cmdId,
                              "connect", res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
        return res;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->markSourceConnectedLocked(id);
        if (impl_->state == SystemState::Unconfigured) {
            impl_->state = SystemState::Idle;
        }
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::disconnectSource(SourceId id) {
    const auto cmdId = nextCommandId();
    if (activeLease().has_value()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "disconnectSource",
            "存在活动采集、维护或出束租约，请先安全关束/停止后再断开射线源"), cmdId);
    }
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "disconnectSource",
            "射线源实例未注册"), cmdId);
    }
    const auto snap = src->snapshot();
    if (snap.xrayActualOn.value_or(false)) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Interlock, toString(id), "disconnectSource",
            "射线源当前正在出束，禁止直接断开连接，请先执行关束"), cmdId);
    }
    const bool wasConfirmedOff = snap.confirmedXRayOff() ||
                                 impl_->isSourceCleanlyOffline(id, snap);
    const auto res = src->disconnect();
    if (res.ok() && wasConfirmedOff) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->markSourceCleanlyDisconnectedLocked(id);
    }
    impl_->alarms.recordAudit(currentRole(), "Source", toString(id), {}, cmdId,
                              "disconnect", res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

CommandResult DeviceManager::querySource(SourceId id) {
    const auto cmdId = nextCommandId();
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "querySource",
            "射线源实例未注册"), cmdId);
    }
    const auto res = src->query();
    impl_->alarms.recordAudit(currentRole(), "Source", toString(id), {}, cmdId,
                              "query", res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

CommandResult DeviceManager::connectDetector(DetectorId id) {
    syncDetectorCalibrationLease(id);
    const auto cmdId = nextCommandId();
    const auto st = systemState();
    // Communication recovery never clears the safety latch.
    if (st != SystemState::Unconfigured && st != SystemState::Idle && st != SystemState::FaultLocked) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "connectDetector",
            "设备任务尚未结束，请停止当前任务后重连探测器"), cmdId);
    }
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "connectDetector",
            "探测器实例未注册"), cmdId);
    }
    const auto before = det->snapshot();
    if (before.acquiring || before.calibrating || before.connection == ConnectionState::Connecting)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Busy, toString(id), "connectDetector", "探测器仍在运行或连接中"), cmdId);
    if (before.connection == ConnectionState::Faulted) {
        const auto closed = det->disconnect();
        if (!closed.ok() && det->snapshot().connection != ConnectionState::Disconnected) return closed;
    }
    const auto res = det->connect();
    impl_->alarms.recordAudit(currentRole(), "Detector", toString(id), {}, cmdId,
                              "connect", res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
        return res;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state == SystemState::Unconfigured) {
            impl_->state = SystemState::Idle;
        }
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::disconnectDetector(DetectorId id) {
    const auto cmdId = nextCommandId();
    syncDetectorCalibrationLease(id);
    if (activeLease().has_value()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "disconnectDetector",
            "存在活动采集或维护租约，请先停止后再断开探测器"), cmdId);
    }
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "disconnectDetector",
            "探测器实例未注册"), cmdId);
    }
    const auto res = det->disconnect();
    impl_->alarms.recordAudit(currentRole(), "Detector", toString(id), {}, cmdId,
                              "disconnect", res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

CommandResult DeviceManager::queryDetector(DetectorId id) {
    const auto cmdId = nextCommandId();
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "queryDetector",
            "探测器实例未注册"), cmdId);
    }
    const auto res = det->query();
    impl_->alarms.recordAudit(currentRole(), "Detector", toString(id), {}, cmdId,
                              "query", res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

CommandResult DeviceManager::configureDetector(DetectorId id,
                                               const DetectorConfigureParams &params) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "configureDetector", cmdId);
    if (!authRes.ok()) return authRes;
    syncDetectorCalibrationLease(id);
    if (systemState() != SystemState::Idle) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "configureDetector",
            "仅在系统空闲时允许修改探测器模式、帧率或校正参数"), cmdId);
    }
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "configureDetector",
            "探测器实例未注册"), cmdId);
    }
    CommandRequest req{cmdId, toString(id), "manual", {}};
    const auto res = det->configure(params, req);
    impl_->alarms.recordAudit(currentRole(), "DetectorConfig", toString(id), {}, cmdId,
                              "configure", res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::setDetectorCorrections(DetectorId id,
                                                    bool offset,
                                                    bool gain,
                                                    bool defect) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "setDetectorCorrections", cmdId);
    if (!authRes.ok()) return authRes;
    syncDetectorCalibrationLease(id);
    if (systemState() != SystemState::Idle) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "setDetectorCorrections",
            "仅在系统空闲时允许切换探测器硬件校正开关"), cmdId);
    }
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "setDetectorCorrections",
            "探测器实例未注册"), cmdId);
    }
    CommandRequest req{cmdId, toString(id), "manual", {}};
    const auto res = det->setCorrections(offset, gain, defect, req);
    impl_->alarms.recordAudit(currentRole(), "DetectorConfig", toString(id), {}, cmdId,
                              "setCorrections", res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::startDetectorCalibration(DetectorId id,
                                                      bool gainCalibration,
                                                      int frameCount) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "startDetectorCalibration", cmdId);
    if (!authRes.ok()) return authRes;
    syncDetectorCalibrationLease(id);
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "startDetectorCalibration",
            "探测器实例未注册"), cmdId);
    }
    DeviceLease lease{};
    const auto leaseRes = acquireLease("detector_calibration", SystemState::Maintenance,
                                       false, true, false, &lease);
    if (!leaseRes.ok()) return leaseRes;

    CommandRequest req{cmdId, toString(id), "detector_calibration", lease};
    const auto res = det->runInternalCalibration(gainCalibration, frameCount, req);
    if (!res.ok()) {
        releaseLease(lease.leaseId, SystemState::Idle);
        impl_->alarms.recordAudit(currentRole(), "DetectorCalib", toString(id), {}, cmdId,
                                  gainCalibration ? "startGainCal" : "startOffsetCal",
                                  res.error.message, false);
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
        return res;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->calibrationLeaseId = lease.leaseId;
        impl_->calibrationDetector = id;
        impl_->calibrationIsGain = gainCalibration;
    }
    impl_->alarms.recordAudit(currentRole(), "DetectorCalib", toString(id), {}, cmdId,
                              gainCalibration ? "startGainCal" : "startOffsetCal",
                              "frames=" + std::to_string(frameCount), true);
    return res;
}

CommandResult DeviceManager::confirmDetectorCalibrationXRay(DetectorId id, bool xrayOn) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "confirmCalibrationXRay", cmdId);
    if (!authRes.ok()) return authRes;
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "confirmCalibrationXRay",
            "探测器实例未注册"), cmdId);
    }
    const auto res = det->confirmCalibrationXRay(xrayOn);
    impl_->alarms.recordAudit(currentRole(), "DetectorCalib", toString(id), {}, cmdId,
                              xrayOn ? "confirmXRayOn" : "confirmXRayOff",
                              res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

CommandResult DeviceManager::cancelDetectorCalibration(DetectorId id) {
    // Safety-critical stop/cancel is ALWAYS permitted regardless of role or session lock.
    impl_->autoCalCancelRequested.store(true, std::memory_order_release);
    const auto cmdId = nextCommandId();
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "cancelDetectorCalibration",
            "探测器实例未注册"), cmdId);
    }
    const auto res = det->cancelCalibration();
    const bool stopped = res.ok() || !det->snapshot().calibrating;
    std::uint64_t leaseToRelease = 0;
    if (stopped) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->calibrationLeaseId != 0 && impl_->calibrationDetector == id) {
            leaseToRelease = impl_->calibrationLeaseId;
            impl_->calibrationLeaseId = 0;
        }
    }
    if (leaseToRelease != 0) {
        releaseLease(leaseToRelease, SystemState::Idle);
    }
    impl_->alarms.recordAudit(currentRole(), "DetectorCalib", toString(id), {}, cmdId,
                              "cancelCalibration", res.ok() ? "Canceled" : res.error.message,
                              res.ok());
    return res;
}

CommandResult DeviceManager::runAutoDetectorCalibration(
    DetectorId id,
    bool doOffset,
    bool doGain,
    bool doDefect,
    int frameCount,
    const std::function<bool()> &isCanceled) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "runAutoDetectorCalibration", cmdId);
    if (!authRes.ok()) return authRes;
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "runAutoDetectorCalibration",
            "探测器实例未注册"), cmdId);
    }
    impl_->autoCalCancelRequested.store(false, std::memory_order_release);
    const auto sid = pairSource(activePair());
    auto canceled = [&]() {
        return impl_->autoCalCancelRequested.load(std::memory_order_acquire) ||
               systemState() == SystemState::FaultLocked ||
               (isCanceled && isCanceled());
    };
    const int frames = std::max(1, frameCount);

    if (doOffset) {
        const auto offStart = startDetectorCalibration(id, false, frames);
        if (!offStart.ok()) return offStart;
        CommandResult offRes = CommandResult::canceled(toString(id), "offsetCalibration", cmdId);
        for (;;) {
            if (canceled()) {
                (void)cancelDetectorCalibration(id);
                offRes = CommandResult::canceled(toString(id), "offsetCalibration", cmdId);
                break;
            }
            const auto snap = det->snapshot();
            const auto st = snap.calibrationProgress.stage;
            if (snap.connection != ConnectionState::Connected || snap.quality != DataQuality::Fresh) {
                (void)cancelDetectorCalibration(id);
                offRes = CommandResult::failed(ErrorInfo::make(
                    ErrorCategory::Transport, toString(id), "offsetCalibration",
                    "校正中断，探测器反馈无效"), cmdId);
                break;
            }
            if (st == DetectorCalibrationStage::Completed) {
                offRes = CommandResult::success(cmdId);
                break;
            }
            if (st == DetectorCalibrationStage::Failed) {
                offRes = CommandResult::failed(
                    snap.lastError.ok()
                        ? ErrorInfo::make(ErrorCategory::HardwareFault, toString(id),
                                          "offsetCalibration", "探测器暗场校准失败")
                        : snap.lastError,
                    cmdId);
                break;
            }
            if (st == DetectorCalibrationStage::Canceled || !snap.calibrating) {
                offRes = CommandResult::canceled(toString(id), "offsetCalibration", cmdId);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        syncDetectorCalibrationLease(id);
        if (!offRes.ok()) return offRes;
    }

    if (doGain || doDefect) {
        const auto gainStart = startDetectorCalibration(id, true, frames);
        if (!gainStart.ok()) return gainStart;
        bool turnedBeamOn = false;
        bool confirmedBeamOff = false;
        CommandResult gainRes = CommandResult::canceled(toString(id), "gainCalibration", cmdId);
        for (;;) {
            if (canceled()) {
                (void)cancelDetectorCalibration(id);
                gainRes = CommandResult::canceled(toString(id), "gainCalibration", cmdId);
                break;
            }
            const auto snap = det->snapshot();
            const auto st = snap.calibrationProgress.stage;
            if (snap.connection != ConnectionState::Connected || snap.quality != DataQuality::Fresh) {
                gainRes = CommandResult::failed(ErrorInfo::make(
                    ErrorCategory::Transport, toString(id), "gainCalibration",
                    "校正中断，探测器反馈无效"), cmdId);
                break;
            }
            if (st == DetectorCalibrationStage::AwaitingXRayOn && !turnedBeamOn) {
                const auto onRes = manualSourceXRayOn(sid);
                if (!onRes.ok()) {
                    (void)cancelDetectorCalibration(id);
                    gainRes = onRes;
                    break;
                }
                turnedBeamOn = true;
                const auto cfmOn = confirmDetectorCalibrationXRay(id, true);
                if (!cfmOn.ok()) {
                    (void)cancelDetectorCalibration(id);
                    gainRes = cfmOn;
                    break;
                }
            } else if (st == DetectorCalibrationStage::AwaitingXRayOff && !confirmedBeamOff) {
                if (turnedBeamOn) {
                    const auto off = manualSourceXRayOff(sid);
                    if (!off.ok()) {
                        gainRes = off;
                        break;
                    }
                    turnedBeamOn = false;
                }
                confirmedBeamOff = true;
                const auto cfmOff = confirmDetectorCalibrationXRay(id, false);
                if (!cfmOff.ok()) {
                    (void)cancelDetectorCalibration(id);
                    gainRes = cfmOff;
                    break;
                }
            } else if (st == DetectorCalibrationStage::Completed) {
                gainRes = CommandResult::success(cmdId);
                break;
            } else if (st == DetectorCalibrationStage::Failed) {
                gainRes = CommandResult::failed(
                    snap.lastError.ok()
                        ? ErrorInfo::make(ErrorCategory::HardwareFault, toString(id),
                                          "gainCalibration", "增益/坏点校准失败")
                        : snap.lastError,
                    cmdId);
                break;
            } else if (st == DetectorCalibrationStage::Canceled || !snap.calibrating) {
                gainRes = CommandResult::canceled(toString(id), "gainCalibration", cmdId);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (turnedBeamOn) {
            const auto off = manualSourceXRayOff(sid);
            if (!off.ok()) gainRes = off;
        }
        if (!gainRes.ok() && det->snapshot().calibrating) {
            (void)cancelDetectorCalibration(id);
        }
        syncDetectorCalibrationLease(id);
        if (!gainRes.ok()) return gainRes;
    }

    const auto cur = det->snapshot().activeConfig;
    return setDetectorCorrections(
        id,
        cur.enableOffsetCorr || doOffset,
        cur.enableGainCorr || doGain,
        cur.enableDefectCorr || doDefect);
}

void DeviceManager::syncDetectorCalibrationLease(DetectorId id) {
    std::uint64_t leaseId = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->calibrationLeaseId != 0 && impl_->calibrationDetector == id) {
            leaseId = impl_->calibrationLeaseId;
        }
    }
    if (leaseId == 0) return;
    auto *det = impl_->det(id);
    if (!det) return;
    const auto snap = det->snapshot();
    if (!snap.calibrating) {
        bool wasGainCal = false;
        PairId curPair = PairId::P300_AREA;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->calibrationLeaseId != leaseId) return;
            impl_->calibrationLeaseId = 0;
            wasGainCal = impl_->calibrationIsGain;
            impl_->calibrationIsGain = false;
            curPair = impl_->activePair;
        }
        releaseLease(leaseId, SystemState::Idle);
        const bool ok = snap.connection == ConnectionState::Connected &&
                        snap.quality == DataQuality::Fresh &&
                        snap.calibrationProgress.stage == DetectorCalibrationStage::Completed;
        if (ok && pairDetector(curPair) == id) {
            int liveFilterSlot = 0;
            if (impl_->suite.filter && pairSource(curPair) == SourceId::S300) {
                const auto fs = impl_->suite.filter->snapshot();
                if (fs.connection == ConnectionState::Connected &&
                    fs.quality == DataQuality::Fresh && fs.actualSlot > 0) {
                    liveFilterSlot = fs.actualSlot;
                }
            }
            std::string srcSerial;
            double refKv = 0.0;
            if (auto *s = impl_->src(pairSource(curPair))) {
                const auto ss = s->snapshot();
                srcSerial = ss.identity.serialNumber;
                refKv = ss.demandKv > 0.0 ? ss.demandKv : ss.actualKv;
            }
            impl_->catalog.recordDetectorCalibrationResult(
                curPair, srcSerial, snap.identity.serialNumber,
                snap.selectedModeId, liveFilterSlot, wasGainCal, refKv);
        }
        impl_->alarms.recordAudit(
            currentRole(), "DetectorCalib", toString(id), {}, nextCommandId(),
            "finishCalibration",
            ok ? "Completed"
               : (!snap.lastError.ok() ? snap.lastError.message
                                       : std::string(toString(snap.calibrationProgress.stage))),
            ok);
    }
}

CommandResult DeviceManager::exportDetectorTemplate(DetectorId id,
                                                    DetectorTemplateKind kind,
                                                    const std::filesystem::path &packageDir) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "exportDetectorTemplate", cmdId);
    if (!authRes.ok()) return authRes;
    syncDetectorCalibrationLease(id);
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "exportDetectorTemplate",
            "探测器实例未注册"), cmdId);
    }
    DeviceLease lease{};
    const auto leaseRes = acquireLease("detector_template", SystemState::Maintenance,
                                       false, true, false, &lease);
    if (!leaseRes.ok()) return leaseRes;

    CommandRequest req{cmdId, toString(id), "detector_template", lease};
    const auto res = det->exportCalibrationTemplate(kind, packageDir, req);
    releaseLease(lease.leaseId, SystemState::Idle);
    impl_->alarms.recordAudit(currentRole(), "DetectorTemplate", toString(id), {}, cmdId,
                              std::string("export:") + toString(kind),
                              res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::importDetectorTemplate(DetectorId id,
                                                    DetectorTemplateKind kind,
                                                    const std::filesystem::path &packageDir) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "importDetectorTemplate", cmdId);
    if (!authRes.ok()) return authRes;
    syncDetectorCalibrationLease(id);
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "importDetectorTemplate",
            "探测器实例未注册"), cmdId);
    }
    DeviceLease lease{};
    const auto leaseRes = acquireLease("detector_template", SystemState::Maintenance,
                                       false, true, false, &lease);
    if (!leaseRes.ok()) return leaseRes;

    CommandRequest req{cmdId, toString(id), "detector_template", lease};
    const auto res = det->importCalibrationTemplate(kind, packageDir, req);
    releaseLease(lease.leaseId, SystemState::Idle);
    impl_->alarms.recordAudit(currentRole(), "DetectorTemplate", toString(id), {}, cmdId,
                              std::string("import:") + toString(kind),
                              res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::saveDetectorImageProfile(const std::string &key,
                                                      const DetectorImageProfile &profile) {
    const auto cmdId = nextCommandId();
    // N6: Changing shared detector orientation/ROI modifies all downstream DR/CT geometry;
    // require unlocked Engineer/Admin role and record an audit trail.
    const auto authRes = impl_->requireEngineerAccess("D4343", "saveImageProfile", cmdId);
    if (!authRes.ok()) return authRes;
    const auto st = systemState();
    if (st != SystemState::Idle && st != SystemState::Unconfigured) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, "D4343", "saveImageProfile",
            "请先停止当前采集或校准任务后再修改探测器方向与选区"), cmdId);
    }
    auto *det = impl_->suite.d4343;
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, "D4343", "saveImageProfile",
            "探测器实例未注册"), cmdId);
    }
    if (det->snapshot().calibrating || det->snapshot().acquiring) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, "D4343", "saveImageProfile",
            "探测器正在采集或校准中，禁止修改图像方向与选区"), cmdId);
    }
    if (!det->saveImageProfile(key, profile)) {
        const auto err = ErrorInfo::make(
            ErrorCategory::Storage, "D4343", "saveImageProfile",
            "保存探测器图像方向/选区失败，请核对探测器标识、选区边界与配置目录权限");
        impl_->alarms.recordAudit(currentRole(), "DetectorConfig", "D4343", {}, cmdId,
                                  "saveImageProfile", err.message, false);
        return CommandResult::failed(err, cmdId);
    }
    impl_->alarms.recordAudit(currentRole(), "DetectorConfig", "D4343", {}, cmdId,
                              "saveImageProfile",
                              "key=" + key + " turns=" + std::to_string(profile.turns) +
                                  " flipX=" + std::to_string(profile.flipX ? 1 : 0) +
                                  " flipY=" + std::to_string(profile.flipY ? 1 : 0) +
                                  " regions=" + std::to_string(profile.regions.size()),
                              true);
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::setSourceParameters(SourceId id, double kv,
                                                 double microAmp) {
    return setSourceParametersAdvanced(
        id, kv, microAmp, std::nullopt, SourceOutControlMode::TargetCurrent);
}

CommandResult DeviceManager::setSourceParametersAdvanced(
    SourceId id, double kv, double microAmp,
    std::optional<double> targetPowerWatts,
    SourceOutControlMode controlMode) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "setSourceParameters", cmdId);
    if (!authRes.ok()) return authRes;
    const auto state = systemState();
    if (state != SystemState::Idle) {
        return CommandResult::rejected(
            ErrorInfo::make(
                state == SystemState::FaultLocked ? ErrorCategory::Interlock : ErrorCategory::Busy,
                toString(id), "setSourceParameters",
                "仅系统处于待机（Idle）状态时允许修改射线源电压/电流（P1-08）"),
            cmdId);
    }
    if (pairSource(activePair()) != id) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, toString(id),
                            "setSourceParameters",
                            "拒绝操作非当前活动组合的射线源（T02）"),
            cmdId);
    }
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, toString(id), "configure",
                            "源实例不存在"),
            cmdId);
    }
    CommandRequest req{cmdId, toString(id), "manual", {}, std::chrono::milliseconds(5000)};
    const auto res = (controlMode == SourceOutControlMode::TargetCurrent && !targetPowerWatts.has_value())
                         ? src->configure(kv, microAmp, req)
                         : src->configureAdvanced(kv, microAmp, targetPowerWatts, controlMode, req);
    std::string detail = "kV=" + std::to_string(kv) + ", uA=" + std::to_string(microAmp) +
                         ", mode=" + toString(controlMode);
    if (targetPowerWatts.has_value()) {
        detail += ", W=" + std::to_string(*targetPowerWatts);
    }
    impl_->alarms.recordAudit(
        currentRole(), "SourceConfig", toString(id), {}, cmdId, "configure",
        detail, res.ok());
    return res;
}

CommandResult DeviceManager::selectS600Focus(FocalSpot spot) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess("S600", "selectFocus", cmdId);
    if (!authRes.ok()) return authRes;
    if (systemState() != SystemState::Idle) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, "S600", "selectFocus",
                            "采集或维护运行中锁定大小焦点切换（Section 3.2/T07）"),
            cmdId);
    }
    if (pairSource(activePair()) != SourceId::S600) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, "S600", "selectFocus",
                            "S600 非当前活动源"),
            cmdId);
    }
    if (!impl_->suite.s600) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "S600", "selectFocus",
                            "S600 射线源未注册"),
            cmdId);
    }
    CommandRequest req{cmdId, "S600", "manual", {}};
    const auto res = impl_->suite.s600->selectFocus(spot, req);
    impl_->alarms.recordAudit(currentRole(), "Focus", "S600", {}, cmdId,
                              "selectFocus", toString(spot), res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, "S600", {}, cmdId,
                                 res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::setCollimatorAperture(double horizMm,
                                                   double vertMm) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess("COL600", "setAperture", cmdId);
    if (!authRes.ok()) return authRes;
    if (systemState() != SystemState::Idle) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, "COL600", "setAperture",
                            "采集期间锁定准直钨门开口（Section 3.2/T07）"),
            cmdId);
    }
    if (!impl_->suite.collimator) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "COL600", "setAperture",
                            "COL600 未注册"),
            cmdId);
    }
    CommandRequest req{cmdId, "COL600", "manual", {}};
    const auto res = impl_->suite.collimator->setAperture(horizMm, vertMm, req);
    impl_->alarms.recordAudit(
        currentRole(), "Collimator", "COL600", {}, cmdId, "setAperture",
        "H=" + std::to_string(horizMm) + ", V=" + std::to_string(vertMm), res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, "COL600", {}, cmdId,
                                 res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::selectS300FilterSlot(int slotIndex) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess("FILTER300", "selectSlot", cmdId);
    if (!authRes.ok()) return authRes;
    if (!canManualMotionOperate()) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, "FILTER300", "selectSlot",
                            "自动扫描占用运动轴期间锁定滤波片档位（Section 3.2/T07）"),
            cmdId);
    }
    if (!impl_->suite.filter) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "FILTER300", "selectSlot",
                            "FILTER300 未注册"),
            cmdId);
    }
    CommandRequest req{cmdId, "FILTER300", "manual", {}};
    const auto res = impl_->suite.filter->selectSlot(slotIndex, req);
    impl_->alarms.recordAudit(currentRole(), "Filter", "FILTER300", {}, cmdId,
                              "selectSlot", std::to_string(slotIndex), res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, "FILTER300", {}, cmdId,
                                 res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::runSourceMaintenance(SourceId id,
                                                  SourceMaintenanceKind kind) {
    return runSourceMaintenanceWithOptions(id, kind, std::nullopt);
}

CommandResult DeviceManager::runSourceMaintenanceWithOptions(
    SourceId id, SourceMaintenanceKind kind, std::optional<double> limitedKv) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "runSourceMaintenance", cmdId);
    if (!authRes.ok()) return authRes;
    if (pairSource(activePair()) != id) {
        // Section 2.3 / T02 / T09: Maintenance may emit X-rays and MUST NOT bypass active source authorization!
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, toString(id),
                            "runSourceMaintenance",
                            "禁止对非活动射线源执行预热/刷新/维护操作（T02/T09）"),
            cmdId);
    }
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, toString(id),
                            "runSourceMaintenance", "射线源实例未注册"),
            cmdId);
    }
    DeviceLease lease{};
    const auto leaseRes = acquireLease("maintenance", SystemState::Maintenance,
                                       true, false, false, &lease);
    if (!leaseRes.ok()) {
        return leaseRes;
    }

    CommandRequest req{cmdId, toString(id), "maintenance", lease};
    const auto res = limitedKv.has_value()
                         ? src->runMaintenanceWithOptions(kind, limitedKv, req)
                         : src->runMaintenance(kind, req);
    CommandResult offRes = CommandResult::success();
    if (!src->snapshot().confirmedXRayOff()) {
        offRes = src->requestXRayOff(nextCommandId());
    }
    const bool confirmedOff = src->snapshot().confirmedXRayOff();
    const bool okOff = offRes.ok() ||
                       (offRes.error.category == ErrorCategory::PermissionDenied && confirmedOff);
    if (!okOff || !confirmedOff) {
        const ErrorInfo offErr = !offRes.ok()
            ? offRes.error
            : ErrorInfo::make(ErrorCategory::Unknown, toString(id),
                              "runSourceMaintenance",
                              "维护结束无法核实射线源已安全关束，已进入 FaultLocked（R03）",
                              0, true);
        impl_->enterFaultLocked(offErr);
        releaseLease(lease.leaseId, SystemState::FaultLocked);
        impl_->alarms.recordAudit(currentRole(), "Maintenance", toString(id), {},
                                  cmdId, "runMaintenance", offErr.message, false);
        return CommandResult::failed(offErr, cmdId);
    }
    releaseLease(lease.leaseId, SystemState::Idle);

    impl_->alarms.recordAudit(currentRole(), "Maintenance", toString(id), {},
                              cmdId, std::string("runMaintenance:") + toString(kind),
                              res.ok() ? "Completed" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {}, cmdId,
                                 res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::cancelSourceMaintenance(SourceId id) {
    // Safety-critical cancellation is ALWAYS reachable regardless of role or session lock.
    const auto cmdId = nextCommandId();
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "cancelSourceMaintenance",
            "射线源实例未注册"), cmdId);
    }
    const auto res = src->cancelMaintenance(cmdId);
    impl_->alarms.recordAudit(currentRole(), "Maintenance", toString(id), {}, cmdId,
                              "cancelMaintenance", res.ok() ? "Canceled" : res.error.message,
                              res.ok());
    if (!res.ok() && !src->snapshot().confirmedXRayOff()) {
        impl_->enterFaultLocked(res.error);
        return CommandResult::failed(res.error, cmdId);
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::manualSourceXRayOn(SourceId id) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "manualSourceXRayOn", cmdId);
    if (!authRes.ok()) return authRes;
    if (impl_->shutdownGateActive.load(std::memory_order_acquire)) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, toString(id),
                            "manualSourceXRayOn",
                            "软件正在执行安全退出流程，禁止启动手动出束（P0-4）"),
            cmdId);
    }
    if (pairSource(activePair()) != id) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, toString(id),
                            "manualSourceXRayOn",
                            "拒绝向非当前活动组合的射线源下发手动出束指令（T02）"),
            cmdId);
    }
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "manualSourceXRayOn",
            "射线源实例未注册"), cmdId);
    }
    DeviceLease lease{};
    bool coAttached = false;
    {
        // Check if a detector-only direct preview or interactive Gain calibration
        // lease is already active on the same pair; if so, co-attach X-ray authorization
        // after running the exact same safety & R01 interlock checks!
        std::optional<DeviceLease> existing;
        SystemState curSt{};
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            existing = impl_->currentLease;
            curSt = impl_->state;
        }
        if (existing.has_value() && curSt != SystemState::FaultLocked &&
            !existing->allowXRay && !existing->allowMotion &&
            (existing->ownerId == "detector_direct" ||
             existing->ownerId == "detector_calibration") &&
            pairSource(existing->pair) == id) {
            const auto gateErr = checkRuntimeSafetyGateScoped(
                std::chrono::milliseconds(5000), true, existing->allowDetector, false);
            if (!gateErr.ok()) return CommandResult::rejected(gateErr, cmdId);

            const auto actSnap = src->snapshot();
            if (!actSnap.identity.simulated) {
                const auto safeSnap = impl_->suite.safety ? impl_->suite.safety->snapshot()
                                                          : InterlockSnapshot{};
                if (!Impl::realSourceInterlockPermitted(actSnap, safeSnap)) {
                    const std::string msg =
                        actSnap.allowTubeInterlockWithoutSafetyIo
                            ? "射线源本体硬件联锁/真空/冷却/状态未满足出束条件，拒绝授予出束租约（R01-TubeInterlock）"
                            : "混合实机模式仅允许只读遥测与通信调试：安全联锁未接实机确认，禁止向真实射线源授予出束租约（R01）";
                    return CommandResult::rejected(
                        ErrorInfo::make(ErrorCategory::Interlock, toString(id),
                                        "manualSourceXRayOn", msg, 901, true),
                        cmdId);
                }
            }
            const SourceId otherId = (id == SourceId::S600) ? SourceId::S300 : SourceId::S600;
            if (auto *other = impl_->src(otherId)) {
                if (!other->snapshot().confirmedXRayOff()) {
                    return CommandResult::rejected(
                        ErrorInfo::make(ErrorCategory::Interlock, toString(otherId),
                                        "manualSourceXRayOn",
                                        "非活动射线源未确认处于实际关束状态，拒绝出束（Section 2.3）"),
                        cmdId);
                }
            }
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->shutdownGateActive.load(std::memory_order_acquire) ||
                !impl_->currentLease.has_value() ||
                impl_->currentLease->leaseId != existing->leaseId ||
                impl_->currentLease->allowXRay ||
                impl_->state == SystemState::FaultLocked) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::LeaseConflict, toString(id),
                                    "manualSourceXRayOn", "资源租约状态已变化，请重试"),
                    cmdId);
            }
            impl_->currentLease->allowXRay = true;
            lease = *impl_->currentLease;
            impl_->manualXRayLeaseId = lease.leaseId;
            impl_->manualXRaySource = id;
            impl_->manualXRayCoAttached = true;
            coAttached = true;
        }
    }
    if (!coAttached) {
        const auto leaseRes = acquireLease("manual_xray", SystemState::Maintenance,
                                           true, false, false, &lease);
        if (!leaseRes.ok()) {
            return leaseRes;
        }
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->manualXRayLeaseId = lease.leaseId;
        impl_->manualXRaySource = id;
        impl_->manualXRayCoAttached = false;
    }

    CommandRequest req{cmdId, toString(id), "manual_xray", lease};
    const auto res = src->requestXRayOn(req);
    if (!res.ok()) {
        const auto offRes = src->requestXRayOff(nextCommandId());
        const bool confirmedOff = src->snapshot().confirmedXRayOff();
        if (!offRes.ok() || !confirmedOff) {
            const ErrorInfo offErr = !offRes.ok()
                ? offRes.error
                : ErrorInfo::make(ErrorCategory::Unknown, toString(id),
                                  "manualSourceXRayOn",
                                  "手动出束失败后无法确认安全关束，已进入 FaultLocked（R03）",
                                  0, true);
            (void)emergencyStopAll(offErr.message);
            releaseLease(lease.leaseId, SystemState::FaultLocked);
        } else if (coAttached) {
            std::uint64_t promotedLeaseId = 0;
            {
                std::lock_guard<std::mutex> lock(impl_->mutex);
                if (impl_->manualXRayCoAttached &&
                    impl_->currentLease.has_value() &&
                    impl_->currentLease->leaseId == lease.leaseId) {
                    impl_->currentLease->allowXRay = false;
                    impl_->manualXRayLeaseId = 0;
                    impl_->manualXRayCoAttached = false;
                } else if (!impl_->manualXRayCoAttached && impl_->manualXRayLeaseId != 0) {
                    promotedLeaseId = impl_->manualXRayLeaseId;
                } else {
                    impl_->manualXRayLeaseId = 0;
                    impl_->manualXRayCoAttached = false;
                }
            }
            if (promotedLeaseId != 0) {
                releaseLease(promotedLeaseId, SystemState::Idle);
            }
        } else {
            releaseLease(lease.leaseId, SystemState::Idle);
        }
        impl_->alarms.recordAudit(currentRole(), "Safety", toString(id), {}, cmdId,
                                  "manualXRayOn", res.error.message, false);
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {}, cmdId,
                                 res.error.nativeCode, res.error.message);
        return res;
    }

    impl_->alarms.recordAudit(currentRole(), "Safety", toString(id), {}, cmdId,
                              "manualXRayOn", "Manual X-Ray ON active", true);
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::manualSourceXRayOff(SourceId id) {
    // Safety-critical X-Ray OFF is ALWAYS reachable regardless of role or session lock.
    const auto cmdId = nextCommandId();
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "manualSourceXRayOff",
            "射线源实例未注册"), cmdId);
    }
    auto res = src->requestXRayOff(cmdId);
    const auto snap = src->snapshot();
    const bool readOnlyAlreadyOff =
        !res.ok() && res.error.category == ErrorCategory::PermissionDenied &&
        snap.confirmedXRayOff();
    const bool ok = res.ok() || readOnlyAlreadyOff;
    const bool safeOff = snap.confirmedXRayOff() || impl_->isSourceCleanlyOffline(id, snap);

    std::uint64_t leaseToRelease = 0;
    bool wasCoAttached = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->manualXRayLeaseId != 0 && impl_->manualXRaySource == id) {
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

    if (!ok || !safeOff) {
        const ErrorInfo offErr = !ok
            ? res.error
            : ErrorInfo::make(ErrorCategory::Unknown, toString(id),
                              "manualSourceXRayOff",
                              "无法核实射线源实际已关束，已进入 FaultLocked（R03）",
                              0, true);
        (void)emergencyStopAll(offErr.message);
        if (leaseToRelease != 0) {
            releaseLease(leaseToRelease, SystemState::FaultLocked);
        }
        impl_->alarms.recordAudit(currentRole(), "Safety", toString(id), {}, cmdId,
                                  "manualXRayOff", offErr.message, false);
        return CommandResult::failed(offErr, cmdId);
    }

    if (leaseToRelease != 0 && !wasCoAttached) {
        releaseLease(leaseToRelease, SystemState::Idle);
    }
    impl_->alarms.recordAudit(currentRole(), "Safety", toString(id), {}, cmdId,
                              "manualXRayOff",
                              readOnlyAlreadyOff ? "Confirmed OFF (ReadOnly telemetry)"
                                                 : "Confirmed OFF",
                              true);
    return CommandResult::success(cmdId);
}

} // namespace ct::acq
