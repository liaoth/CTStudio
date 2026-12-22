#include "DeviceManagerInternal.h"

namespace ct::acq {

DeviceManager::DeviceManager(HardwareSuite suite,
                             CalibrationCatalog &catalog,
                             AlarmAuditService &alarms)
    : impl_(std::make_unique<Impl>(suite, catalog, alarms)) {
    if (impl_->suite.safety) {
        impl_->suite.safety->setEventCallback([this](const InterlockSnapshot &snap) {
            if (!snap.allClear()) {
                const auto st = systemState();
                // On real PLC hardware while Idle with confirmed beam-off and all axes stopped,
                // opening the shielding door to load/unload a sample blocks new starts without
                // latching FaultLocked. Real E-Stop or any active emission/motion ALWAYS trips immediately.
                if (impl_->idleDoorOpen(snap, st)) {
                    return;
                }
                const ErrorInfo err = snap.lastError.ok()
                    ? ErrorInfo::make(ErrorCategory::Interlock, "SAFETY",
                                      "InterlockTrip", "安全联锁状态失效或过期",
                                      900, true)
                    : snap.lastError;
                (void)emergencyStopAll(err.message);
            }
        });
    }

    auto beamAdmissionExec = [this](const DeviceLease &lease,
                                    const std::function<void()> &submitNonBlocking) -> ErrorInfo {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const ErrorInfo err = verifyLeaseActiveLocked(lease, /*requireXRay=*/true);
        if (!err.ok()) {
            return err;
        }
        if (submitNonBlocking) {
            submitNonBlocking();
        }
        return ErrorInfo::none();
    };
    if (impl_->suite.s300) {
        impl_->suite.s300->setBeamAdmissionExecutor(beamAdmissionExec);
    }
    if (impl_->suite.s600) {
        impl_->suite.s600->setBeamAdmissionExecutor(beamAdmissionExec);
    }

    // Start independent background safety watchdog (25 ms period)
    impl_->watchdogThread = std::thread([this]() {
        for (;;) {
            bool armed = false;
            {
                std::unique_lock<std::mutex> lk(impl_->watchdogMutex);
                impl_->watchdogCv.wait_for(lk, std::chrono::milliseconds(25), [this]() {
                    return impl_->watchdogStop;
                });
                if (impl_->watchdogStop) break;
                armed = impl_->watchdogArmed;
            }
            if (armed) {
                pollWatchdogSafetyGate();
            }
        }
    });
}

DeviceManager::~DeviceManager() {
    if (impl_) {
        // Clear external source admission executors and safety callback FIRST so no new
        // events or beam-ON admissions enter DeviceManager during teardown (P1-04 / R10).
        if (impl_->suite.s300) {
            impl_->suite.s300->setBeamAdmissionExecutor({});
        }
        if (impl_->suite.s600) {
            impl_->suite.s600->setBeamAdmissionExecutor({});
        }
        if (impl_->suite.safety) {
            impl_->suite.safety->setEventCallback({});
        }
        {
            std::lock_guard<std::mutex> lk(impl_->watchdogMutex);
            impl_->watchdogArmed = false;
            impl_->watchdogStop = true;
        }
        impl_->watchdogCv.notify_all();
        if (impl_->watchdogThread.joinable()) {
            impl_->watchdogThread.join();
        }
    }
}

CommandResult DeviceManager::connectAll() {
    const auto cmdId = nextCommandId();
    bool anyFailed = false;
    ErrorInfo firstErr;

    auto tryConn = [&](const char *name, CommandResult r) {
        impl_->alarms.recordAudit(currentRole(), "Connect", name, {}, cmdId,
                                  "connect", r.ok() ? "OK" : r.error.message,
                                  r.ok());
        if (!r.ok() && !anyFailed) {
            anyFailed = true;
            firstErr = r.error;
        }
    };

    if (impl_->suite.safety) tryConn("SAFETY", impl_->suite.safety->connect());
    if (impl_->suite.s300) {
        const auto r = impl_->suite.s300->connect();
        if (r.ok()) {
            std::lock_guard<std::mutex> lk(impl_->mutex);
            impl_->markSourceConnectedLocked(SourceId::S300);
        }
        tryConn("S300", r);
    }
    if (impl_->suite.s600) {
        const auto r = impl_->suite.s600->connect();
        if (r.ok()) {
            std::lock_guard<std::mutex> lk(impl_->mutex);
            impl_->markSourceConnectedLocked(SourceId::S600);
        }
        tryConn("S600", r);
    }
    if (impl_->suite.d4343) tryConn("D4343", impl_->suite.d4343->connect());
    if (impl_->suite.dline) tryConn("DLINE", impl_->suite.dline->connect());
    if (impl_->suite.motion) {
        const auto r = impl_->suite.motion->connect();
        if (r.ok()) {
            std::lock_guard<std::mutex> lk(impl_->mutex);
            impl_->markMotionConnectedLocked();
        }
        tryConn("MOTION", r);
    }
    if (impl_->suite.collimator) tryConn("COL600", impl_->suite.collimator->connect());
    if (impl_->suite.filter) tryConn("FILTER300", impl_->suite.filter->connect());

    // Never auto-enable X-ray or motion on connect (Section 2.3), and never clear FaultLocked!
    if (anyFailed) {
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->state != SystemState::FaultLocked) {
                impl_->state = SystemState::Unconfigured;
            }
        }
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, firstErr.deviceId, {},
                                 cmdId, firstErr.nativeCode, firstErr.message);
        return CommandResult::failed(firstErr, cmdId);
    }

    // Align initial active pair's passive auxiliary settings (filter slot / aperture) cleanly
    PairProfile prof{};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        prof = impl_->catalog.pairProfile(impl_->activePair);
    }
    CommandRequest initReq{cmdId, "SYSTEM", "connectAll", {}};
    if (impl_->suite.collimator) {
        (void)impl_->suite.collimator->setAperture(prof.collimatorHorizMm,
                                                   prof.collimatorVertMm, initReq);
    }
    if (impl_->suite.filter) {
        (void)impl_->suite.filter->selectSlot(prof.filterSlot, initReq);
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state != SystemState::FaultLocked) {
            impl_->state = SystemState::Idle;
        }
    }
    {
        std::lock_guard<std::mutex> lk(impl_->watchdogMutex);
        impl_->watchdogArmed = true;
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::connectSimulatedDevices() {
    const auto cmdId = nextCommandId();
    bool anyFailed = false;
    ErrorInfo firstErr;
    bool safetyConnected = false;

    auto trySimConn = [&](const char *name, bool simulated, std::function<CommandResult()> fn) {
        if (!simulated) return;
        const auto r = fn();
        impl_->alarms.recordAudit(currentRole(), "Connect", name, {}, cmdId,
                                  "connectSimulated", r.ok() ? "OK" : r.error.message, r.ok());
        if (!r.ok() && !anyFailed) {
            anyFailed = true;
            firstErr = r.error;
        }
    };

    if (impl_->suite.safety) {
        const bool sim = impl_->suite.safety->snapshot().identity.simulated;
        trySimConn("SAFETY", sim, [&]() { return impl_->suite.safety->connect(); });
        safetyConnected = (impl_->suite.safety->snapshot().connection == ConnectionState::Connected);
    }
    if (impl_->suite.s300) {
        trySimConn("S300", impl_->suite.s300->snapshot().identity.simulated,
                   [&]() {
                       const auto r = impl_->suite.s300->connect();
                       if (r.ok()) {
                           std::lock_guard<std::mutex> lk(impl_->mutex);
                           impl_->markSourceConnectedLocked(SourceId::S300);
                       }
                       return r;
                   });
    }
    if (impl_->suite.s600) {
        trySimConn("S600", impl_->suite.s600->snapshot().identity.simulated,
                   [&]() {
                       const auto r = impl_->suite.s600->connect();
                       if (r.ok()) {
                           std::lock_guard<std::mutex> lk(impl_->mutex);
                           impl_->markSourceConnectedLocked(SourceId::S600);
                       }
                       return r;
                   });
    }
    if (impl_->suite.d4343) {
        trySimConn("D4343", impl_->suite.d4343->snapshot().identity.simulated,
                   [&]() { return impl_->suite.d4343->connect(); });
    }
    if (impl_->suite.dline) {
        trySimConn("DLINE", impl_->suite.dline->snapshot().identity.simulated,
                   [&]() { return impl_->suite.dline->connect(); });
    }
    if (impl_->suite.motion) {
        trySimConn("MOTION", impl_->suite.motion->snapshot().identity.simulated,
                   [&]() {
                       const auto r = impl_->suite.motion->connect();
                       if (r.ok()) {
                           std::lock_guard<std::mutex> lk(impl_->mutex);
                           impl_->markMotionConnectedLocked();
                       }
                       return r;
                   });
    }
    if (impl_->suite.collimator) {
        trySimConn("COL600", impl_->suite.collimator->snapshot().identity.simulated,
                   [&]() { return impl_->suite.collimator->connect(); });
    }
    if (impl_->suite.filter) {
        trySimConn("FILTER300", impl_->suite.filter->snapshot().identity.simulated,
                   [&]() { return impl_->suite.filter->connect(); });
    }

    if (anyFailed) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, firstErr.deviceId, {},
                                 cmdId, firstErr.nativeCode, firstErr.message);
        return CommandResult::failed(firstErr, cmdId);
    }

    PairProfile prof{};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        prof = impl_->catalog.pairProfile(impl_->activePair);
    }
    CommandRequest initReq{cmdId, "SYSTEM", "connectSimulated", {}};
    if (impl_->suite.collimator && impl_->suite.collimator->snapshot().connection == ConnectionState::Connected) {
        (void)impl_->suite.collimator->setAperture(prof.collimatorHorizMm, prof.collimatorVertMm, initReq);
    }
    if (impl_->suite.filter && impl_->suite.filter->snapshot().connection == ConnectionState::Connected) {
        (void)impl_->suite.filter->selectSlot(prof.filterSlot, initReq);
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state == SystemState::Unconfigured) {
            impl_->state = SystemState::Idle;
        }
    }
    if (safetyConnected) {
        std::lock_guard<std::mutex> lk(impl_->watchdogMutex);
        impl_->watchdogArmed = true;
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::checkEngineerAccess(const char *device, const char *operation) {
    return impl_->requireEngineerAccess(device, operation, nextCommandId());
}

void DeviceManager::disconnectAll() {
    {
        std::lock_guard<std::mutex> lk(impl_->watchdogMutex);
        impl_->watchdogArmed = false;
    }
    (void)manualXRayOffAll();
    (void)stopAllMotion();
    if (impl_->suite.d4343) (void)impl_->suite.d4343->disconnect();
    if (impl_->suite.dline) (void)impl_->suite.dline->disconnect();
    if (impl_->suite.s300) (void)impl_->suite.s300->disconnect();
    if (impl_->suite.s600) (void)impl_->suite.s600->disconnect();
    if (impl_->suite.collimator) (void)impl_->suite.collimator->disconnect();
    if (impl_->suite.filter) (void)impl_->suite.filter->disconnect();
    if (impl_->suite.motion) (void)impl_->suite.motion->disconnect();
    if (impl_->suite.safety) (void)impl_->suite.safety->disconnect();

    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->currentLease.reset();
    impl_->manualXRayLeaseId = 0;
    impl_->manualXRayCoAttached = false;
    impl_->directCoLeaseId = 0;
    impl_->calibrationLeaseId = 0;
    impl_->state = SystemState::Unconfigured;
}

SystemState DeviceManager::systemState() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state;
}

PairId DeviceManager::activePair() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->activePair;
}

std::optional<PairId> DeviceManager::pendingSwitchTarget() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->pendingPair;
}

std::uint64_t DeviceManager::pairGeneration() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->pairGen;
}

std::uint64_t DeviceManager::switchGeneration() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->switchEpoch;
}

std::uint64_t DeviceManager::currentAcquisitionEpoch() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->epochCounter;
}

std::uint64_t DeviceManager::allocateNextAcquisitionEpoch() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return ++impl_->epochCounter;
}

std::uint64_t DeviceManager::nextCommandId() {
    return ++impl_->cmdCounter;
}

UserRole DeviceManager::currentRole() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->role;
}

std::string DeviceManager::currentUserId() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->userId;
}

bool DeviceManager::isSessionLocked() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->sessionLocked;
}

void DeviceManager::setCurrentRole(UserRole role) {
    std::string activeId;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->role = role;
        activeId = impl_->userId;
    }
    impl_->alarms.setActiveActor(activeId, role);
}

void DeviceManager::setActiveUser(const std::string &userId, UserRole role, bool sessionLocked) {
    const std::string normalized = userId.empty() ? "operator" : userId;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->userId = normalized;
        impl_->role = role;
        impl_->sessionLocked = sessionLocked;
    }
    impl_->alarms.setActiveActor(normalized, role);
}

IXRaySource *DeviceManager::source(SourceId id) const { return impl_->src(id); }
IDetector *DeviceManager::detector(DetectorId id) const { return impl_->det(id); }
IXRaySource *DeviceManager::activeSource() const {
    return impl_->src(pairSource(activePair()));
}
IXRaySource *DeviceManager::inactiveSource() const {
    const auto active = pairSource(activePair());
    return impl_->src(active == SourceId::S600 ? SourceId::S300 : SourceId::S600);
}
IDetector *DeviceManager::activeDetector() const {
    return impl_->det(pairDetector(activePair()));
}
IMotionController *DeviceManager::motion() const { return impl_->suite.motion; }
ICollimator *DeviceManager::collimator() const { return impl_->suite.collimator; }
IFilterChanger *DeviceManager::filterChanger() const { return impl_->suite.filter; }
ISafetyMonitor *DeviceManager::safetyMonitor() const { return impl_->suite.safety; }

CommandResult DeviceManager::registerPluginDetector(
    std::string pluginId,
    std::shared_ptr<IDetector> detector) {
    const auto cmdId = nextCommandId();
    if (pluginId.empty() || !detector) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "PluginDetector",
                            "registerPluginDetector", "插件探测器 ID 与实例不能为空"),
            cmdId);
    }
    UserRole actorRole{};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        actorRole = impl_->role;
        impl_->pluginDetectors[pluginId] = std::move(detector);
    }
    impl_->alarms.recordAudit(actorRole, "Plugin", pluginId, {}, cmdId,
                              "registerPluginDetector",
                              "已注册外部探测器插件", true);
    return CommandResult::success(cmdId);
}

void DeviceManager::unregisterPluginDetector(const std::string &pluginId) {
    std::shared_ptr<IDetector> removed;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto it = impl_->pluginDetectors.find(pluginId);
        if (it != impl_->pluginDetectors.end()) {
            removed = std::move(it->second);
            impl_->pluginDetectors.erase(it);
        }
    }
    if (removed) {
        (void)removed->disconnect();
    }
}

std::shared_ptr<IDetector> DeviceManager::pluginDetector(
    const std::string &pluginId) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->pluginDetectors.find(pluginId);
    return it != impl_->pluginDetectors.end() ? it->second : nullptr;
}

std::vector<std::string> DeviceManager::pluginDetectorIds() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<std::string> ids;
    ids.reserve(impl_->pluginDetectors.size());
    for (const auto &[id, _] : impl_->pluginDetectors) {
        ids.push_back(id);
    }
    return ids;
}

CommandResult DeviceManager::acquirePluginDetectorFrame(
    const std::string &pluginId,
    std::chrono::milliseconds timeout,
    ImageFrame *outFrame) {
    const auto cmdId = nextCommandId();
    if (pluginId.empty() || !outFrame) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "PluginDetector",
                            "acquirePluginDetectorFrame", "探测器 ID 或输出帧指针无效"),
            cmdId);
    }

    std::shared_ptr<IDetector> det;
    SystemState st{};
    UserRole actorRole{};
    std::string userId;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        st = impl_->state;
        actorRole = impl_->role;
        userId = impl_->userId;
        const auto it = impl_->pluginDetectors.find(pluginId);
        if (it != impl_->pluginDetectors.end()) det = it->second;
    }
    if (!det) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, pluginId,
                            "acquirePluginDetectorFrame", "探测器插件未加载或未就绪"),
            cmdId);
    }
    if (st == SystemState::FaultLocked) {
        impl_->alarms.recordAudit(actorRole, "Plugin", pluginId, {}, cmdId,
                                  "acquirePluginDetectorFrame",
                                  "系统处于 FaultLocked 安全锁定，禁止插件采帧", false);
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Interlock, pluginId,
                            "acquirePluginDetectorFrame",
                            "系统处于 FaultLocked 安全锁定，禁止探测器采帧"),
            cmdId);
    }

    const ErrorInfo gateErr = evaluateRuntimeSafetyGate();
    if (!gateErr.ok()) {
        impl_->alarms.recordAudit(actorRole, "Plugin", pluginId, {}, cmdId,
                                  "acquirePluginDetectorFrame",
                                  "安全联锁门禁拦截：" + gateErr.message, false);
        return CommandResult::rejected(gateErr, cmdId);
    }

    CommandRequest req;
    req.commandId = cmdId;
    req.deviceId = pluginId;

    const auto snap = det->snapshot();
    if (snap.connection != ConnectionState::Connected) {
        const auto connRes = det->connect();
        if (!connRes.ok()) {
            return connRes;
        }
    }
    const auto epoch = allocateNextAcquisitionEpoch();
    const auto startRes = det->start(epoch, req);
    if (!startRes.ok()) {
        return startRes;
    }
    const auto trigRes = det->softwareTrigger(req);
    if (!trigRes.ok()) {
        (void)det->stop(cmdId);
        return trigRes;
    }
    auto frame = det->pollFrame(timeout);
    (void)det->stop(cmdId);
    if (!frame.has_value()) {
        return CommandResult::failed(
            ErrorInfo::make(ErrorCategory::Timeout, pluginId,
                            "pollFrame", "插件探测器超时未返回帧数据"),
            cmdId);
    }
    *outFrame = std::move(*frame);
    impl_->alarms.recordAudit(actorRole, "Plugin", pluginId, {}, cmdId,
                              "acquirePluginDetectorFrame", "外部探测器插件采帧完成", true);
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::acquireLease(const std::string &ownerId,
                                          SystemState targetState,
                                          bool allowXRay,
                                          bool allowDetector,
                                          bool allowMotion,
                                          DeviceLease *outLease) {
    const auto cmdId = nextCommandId();
    if (impl_->shutdownGateActive.load(std::memory_order_acquire)) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, "SYSTEM", "acquireLease",
                            "软件正在执行安全退出，禁止启动新采集、出束或运动任务"),
            cmdId);
    }
    if (allowXRay) {
        const auto gateErr = checkRuntimeSafetyGateScoped(
            std::chrono::milliseconds(5000), true, allowDetector, false);
        if (!gateErr.ok()) {
            return CommandResult::rejected(gateErr, cmdId);
        }
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->state == SystemState::FaultLocked) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Interlock, "SYSTEM", "acquireLease",
                            "系统处于 FaultLocked 安全锁定，禁止新采集或出束"),
            cmdId);
    }
    // Allow detector-only direct preview/capture ("detector_direct") to co-operate
    // with an active manual X-ray emission ("manual_xray") on the same active pair.
    if (ownerId == "detector_direct" && !allowXRay && allowDetector && !allowMotion &&
        impl_->currentLease.has_value() &&
        impl_->currentLease->ownerId == "manual_xray" &&
        impl_->manualXRayLeaseId == impl_->currentLease->leaseId &&
        impl_->directCoLeaseId == 0 &&
        impl_->currentLease->pair == impl_->activePair) {
        DeviceLease coLease;
        coLease.leaseId = ++impl_->nextLeaseId;
        coLease.pairGeneration = impl_->pairGen;
        coLease.switchGeneration = impl_->switchEpoch;
        coLease.pair = impl_->activePair;
        coLease.ownerId = ownerId;
        coLease.allowXRay = false;
        coLease.allowDetector = true;
        coLease.allowMotion = false;
        impl_->directCoLeaseId = coLease.leaseId;
        impl_->currentLease->allowDetector = true;
        if (outLease) *outLease = coLease;
        return CommandResult::success(cmdId);
    }
    if (impl_->state != SystemState::Idle || impl_->currentLease.has_value()) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, "SYSTEM", "acquireLease",
                            "系统当前非空闲或资源租约已被占用"),
            cmdId);
    }

    // Verify real-source safety interlock contract (R01) and inactive source OFF before granting X-Ray lease!
    if (allowXRay) {
        const SourceId activeId = pairSource(impl_->activePair);
        auto *actSrc = impl_->src(activeId);
        if (!actSrc) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, toString(activeId),
                                "acquireLease", "当前活动射线源未注册"),
                cmdId);
        }
        const auto actSnap = actSrc->snapshot();
        if (!actSnap.identity.simulated) {
            const auto safeSnap = impl_->suite.safety ? impl_->suite.safety->snapshot()
                                                      : InterlockSnapshot{};
            if (!Impl::realSourceInterlockPermitted(actSnap, safeSnap)) {
                const std::string msg =
                    actSnap.allowTubeInterlockWithoutSafetyIo
                        ? "射线源本体硬件联锁/真空/冷却/状态未满足出束条件，拒绝授予出束或维护租约（R01-TubeInterlock）"
                        : "混合实机模式仅允许只读遥测与通信调试：安全联锁未接实机确认，禁止向真实射线源授予出束或维护租约（R01）";
                return CommandResult::rejected(
                    ErrorInfo::make(
                        ErrorCategory::Interlock, toString(activeId),
                        "acquireLease", msg, 901, true),
                    cmdId);
            }
        }
        const SourceId otherId =
            activeId == SourceId::S600 ? SourceId::S300 : SourceId::S600;
        if (auto *other = impl_->src(otherId)) {
            const auto otherSnap = other->snapshot();
            if (!otherSnap.confirmedXRayOff()) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::Interlock, toString(otherId),
                                    "acquireLease",
                                    "非活动射线源未确认处于实际关束状态，拒绝授予新出束租约（Section 2.3）"),
                    cmdId);
            }
        }
    }

    DeviceLease lease;
    lease.leaseId = ++impl_->nextLeaseId;
    lease.pairGeneration = impl_->pairGen;
    lease.switchGeneration = impl_->switchEpoch;
    lease.pair = impl_->activePair;
    lease.ownerId = ownerId;
    lease.allowXRay = allowXRay;
    lease.allowDetector = allowDetector;
    lease.allowMotion = allowMotion;

    impl_->currentLease = lease;
    impl_->state = targetState;
    if (outLease) *outLease = lease;
    return CommandResult::success(cmdId);
}

void DeviceManager::releaseLease(std::uint64_t leaseId, SystemState nextState) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->directCoLeaseId != 0 && impl_->directCoLeaseId == leaseId) {
        impl_->directCoLeaseId = 0;
        if (impl_->currentLease.has_value()) {
            impl_->currentLease->allowDetector = false;
        }
        return;
    }
    // T05: Stale commands with old leaseId cannot release a newer lease!
    if (!impl_->currentLease.has_value() ||
        impl_->currentLease->leaseId != leaseId) {
        return;
    }
    if (impl_->directCoLeaseId != 0 && nextState != SystemState::FaultLocked) {
        DeviceLease promoted;
        promoted.leaseId = impl_->directCoLeaseId;
        promoted.pairGeneration = impl_->pairGen;
        promoted.switchGeneration = impl_->switchEpoch;
        promoted.pair = impl_->activePair;
        promoted.ownerId = "detector_direct";
        promoted.allowXRay = false;
        promoted.allowDetector = true;
        promoted.allowMotion = false;
        impl_->directCoLeaseId = 0;
        impl_->manualXRayLeaseId = 0;
        impl_->manualXRayCoAttached = false;
        impl_->currentLease = promoted;
        if (impl_->state != SystemState::FaultLocked) {
            impl_->state = SystemState::Acquiring;
        }
        return;
    }
    if (impl_->manualXRayCoAttached && impl_->manualXRayLeaseId == leaseId &&
        nextState != SystemState::FaultLocked) {
        DeviceLease promoted;
        promoted.leaseId = ++impl_->nextLeaseId;
        promoted.pairGeneration = impl_->pairGen;
        promoted.switchGeneration = impl_->switchEpoch;
        promoted.pair = impl_->activePair;
        promoted.ownerId = "manual_xray";
        promoted.allowXRay = true;
        promoted.allowDetector = false;
        promoted.allowMotion = false;
        impl_->manualXRayLeaseId = promoted.leaseId;
        impl_->manualXRayCoAttached = false;
        impl_->currentLease = promoted;
        if (impl_->state != SystemState::FaultLocked) {
            impl_->state = SystemState::Maintenance;
        }
        return;
    }
    impl_->currentLease.reset();
    if (impl_->manualXRayLeaseId == leaseId) {
        impl_->manualXRayLeaseId = 0;
        impl_->manualXRayCoAttached = false;
    }
    if (impl_->state != SystemState::FaultLocked) {
        impl_->state = nextState;
    }
}

std::optional<DeviceLease> DeviceManager::activeLease() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->currentLease;
}

ErrorInfo DeviceManager::verifyLeaseActive(const DeviceLease &lease, bool requireXRay) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return verifyLeaseActiveLocked(lease, requireXRay);
}

ErrorInfo DeviceManager::verifyLeaseActiveLocked(const DeviceLease &lease, bool requireXRay) const {
    if (!lease.valid()) {
        return ErrorInfo::make(ErrorCategory::LeaseConflict, "SYSTEM", "verifyLeaseActive",
                               "无效的设备租约");
    }
    if (impl_->shutdownGateActive.load(std::memory_order_acquire)) {
        return ErrorInfo::make(ErrorCategory::Busy, "SYSTEM", "verifyLeaseActive",
                               "软件正在执行安全退出，当前租约已失效");
    }
    if (impl_->state == SystemState::FaultLocked) {
        return ErrorInfo::make(ErrorCategory::Interlock, "SYSTEM", "verifyLeaseActive",
                               "系统处于 FaultLocked 安全锁定状态");
    }
    if (impl_->state == SystemState::Switching) {
        return ErrorInfo::make(ErrorCategory::Busy, "SwitchingCoordinator", "verifyLeaseActive",
                               "系统正在切换组合，当前任务租约已失效");
    }
    if (impl_->state == SystemState::Unconfigured || impl_->state == SystemState::Stopping) {
        return ErrorInfo::make(ErrorCategory::NotReady, "SYSTEM", "verifyLeaseActive",
                               "系统当前未处于可运行状态");
    }
    if (impl_->switchEpoch != lease.switchGeneration ||
        impl_->pairGen != lease.pairGeneration ||
        impl_->activePair != lease.pair) {
        return ErrorInfo::make(ErrorCategory::LeaseConflict, "SwitchingCoordinator", "verifyLeaseActive",
                               "设备组合或切换代次已变更，旧任务租约已失效");
    }
    if (!impl_->currentLease.has_value() ||
        impl_->currentLease->leaseId != lease.leaseId ||
        impl_->currentLease->pairGeneration != lease.pairGeneration ||
        impl_->currentLease->switchGeneration != lease.switchGeneration ||
        impl_->currentLease->pair != lease.pair) {
        return ErrorInfo::make(ErrorCategory::LeaseConflict, "SYSTEM", "verifyLeaseActive",
                               "当前任务租约已被撤销或替换");
    }
    if (requireXRay && !impl_->currentLease->allowXRay) {
        return ErrorInfo::make(ErrorCategory::LeaseConflict, "SYSTEM", "verifyLeaseActive",
                               "当前任务租约不具备出束授权");
    }
    return ErrorInfo::none();
}

void DeviceManager::setShutdownGate(bool active) noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->shutdownGateActive.store(active, std::memory_order_release);
}

bool DeviceManager::isShutdownGateActive() const noexcept {
    return impl_->shutdownGateActive.load(std::memory_order_acquire);
}

void DeviceManager::setEmergencyAbortHook(
    std::function<void(const ErrorInfo &)> hook) {
    auto sharedHook = hook
        ? std::make_shared<const std::function<void(const ErrorInfo &)>>(std::move(hook))
        : std::shared_ptr<const std::function<void(const ErrorInfo &)>>();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->emergencyHook = std::move(sharedHook);
}

void DeviceManager::setAbortActiveRunHook(
    std::function<void(const std::string &)> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->abortActiveRunHook = std::move(hook);
}

void DeviceManager::setSwitchDelayForTestMs(int delayMs) {
    impl_->switchDelayForTestMs = delayMs;
}

void DeviceManager::forceSystemStateForCoordinator(SystemState state, std::uint64_t leaseId) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->state == SystemState::FaultLocked ||
        impl_->state == SystemState::Switching) {
        return;
    }
    if (leaseId != 0 &&
        (!impl_->currentLease.has_value() || impl_->currentLease->leaseId != leaseId)) {
        return;
    }
    impl_->state = state;
}

} // namespace ct::acq
