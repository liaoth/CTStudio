#include "AcquisitionServiceInternal.h"

namespace ct::acq {

AcquisitionService::Impl::Impl(DeviceManager &dev, CalibrationCatalog &cat, AlarmAuditService &alm,
     std::filesystem::path root)
    : devices(dev), catalog(cat), alarms(alm), defaultRoot(std::move(root)) {
    if (!defaultRoot.empty()) {
        std::string dbErr;
        if (!recipeRepo.open(defaultRoot, &dbErr)) {
            recipeRepoOpenError = dbErr;
            alarms.recordAudit(UserRole::Admin, "RecipeRepository", "AcquisitionService", {}, 0,
                               "openRecipeRepo", "打开配方数据库失败：" + dbErr, false);
        } else {
            recipeRepoOpenError.clear();
        }
        dbErr.clear();
        if (!runIndex.open(defaultRoot, &dbErr)) {
            alarms.recordAudit(UserRole::Admin, "RunIndex", "AcquisitionService", {}, 0,
                               "openRunIndex", "打开扫描索引数据库失败：" + dbErr, false);
        }
        history = RunStore::inspectAndRecoverProject(defaultRoot);
        if (runIndex.isOpen() && !history.empty()) {
            dbErr.clear();
            if (!runIndex.upsertRuns(history, &dbErr)) {
                alarms.recordAudit(UserRole::Admin, "RunIndex", "AcquisitionService", {}, 0,
                                   "backfillRunIndex", "回填历史扫描索引失败：" + dbErr, false);
            }
        }
    }
    loadOrInitializeApprovedRecipesLocked();
}

AcquisitionService::Impl::~Impl() {
    if(aeos) {aeos->setOnChanged({});aeos->cancel(QStringLiteral("采集服务关闭"));aeos.reset();}
    abortRequested = true;
    pauseRequested = false;
    pauseCv.notify_all();
    std::lock_guard<std::mutex> wlock(workerMutex);
    if (worker.joinable()) worker.join();
}

ErrorInfo AcquisitionService::Impl::checkRecipeHardwareMatch(const ScanRecipe &recipe,
                                   const SourceSnapshot &srcSnap,
                                   const CollimatorSnapshot &colSnap,
                                   const FilterSnapshot &fltSnap) const {
    if (pairSource(recipe.pair) == SourceId::S600) {
        if (recipe.focalSpot != srcSnap.actualFocus) {
            return ErrorInfo::make(
                ErrorCategory::NotReady, "S600", "RecipeFocusMismatch",
                "配方焦点（" + std::string(toString(recipe.focalSpot)) +
                    "）与 S600 当前实际焦点（" +
                    std::string(toString(srcSnap.actualFocus)) +
                    "）不一致，请先切换焦点并复核校准（R11）");
        }
        if (devices.collimator() != nullptr &&
            (std::abs(recipe.collimatorHorizMm - colSnap.actualHorizontalMm) > 1e-3 ||
             std::abs(recipe.collimatorVertMm - colSnap.actualVerticalMm) > 1e-3)) {
            return ErrorInfo::make(
                ErrorCategory::NotReady, "COL600", "RecipeCollimatorMismatch",
                "配方准直开口与 COL600 当前实际开口不一致，请先调整光阑并复核校准（R11）");
        }
    } else {
        if (devices.filterChanger() != nullptr && fltSnap.faulted) {
            return ErrorInfo::make(
                ErrorCategory::HardwareFault, "FILTER300", "FilterFault",
                fltSnap.lastError.message.empty()
                    ? "FILTER300 滤波片机构存在未复位故障，请先复位（R11）"
                    : fltSnap.lastError.message);
        }
    }
    return ErrorInfo::none();
}

void AcquisitionService::Impl::notifyUi() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(mutex);
        cb = onStateChanged;
    }
    if (cb) cb();
}

void AcquisitionService::Impl::pushPreview(PreviewImagePacket pkt) {
    std::lock_guard<std::mutex> lock(mutex);
    if (latestPreview.has_value() && currentRun.has_value()) {
        // Coalesce unconsumed preview frame; formal storage is unaffected!
        ++currentRun->counts.previewDroppedSamples;
    }
    latestPreview = std::move(pkt);
}

std::string AcquisitionService::Impl::allocateRunIdLocked() {
    ++runSeq;
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           SystemClock::now().time_since_epoch())
                           .count();
    std::ostringstream oss;
    oss << "run-" << nowMs << "-" << std::setw(4) << std::setfill('0') << runSeq;
    return oss.str();
}

ErrorInfo AcquisitionService::Impl::requestBeamOnGuarded(IXRaySource *src,
                               const DeviceLease &lease,
                               const CommandRequest &sreq) {
    if (abortRequested.load()) return ErrorInfo::none();
    if (const auto leaseErr = devices.verifyLeaseActive(lease, /*requireXRay=*/true); !leaseErr.ok()) {
        return abortRequested.load() ? ErrorInfo::none() : leaseErr;
    }
    std::function<void()> preSubmitHook;
    {
        std::lock_guard<std::mutex> lock(mutex);
        preSubmitHook = beforeBeamOnSubmitHookForTest;
    }
    if (preSubmitHook) {
        preSubmitHook();
    }
    if (!src) {
        return ErrorInfo::make(ErrorCategory::NotReady, "SOURCE", "requestXRayOn", "活动源为空");
    }
    if (const auto on = src->requestXRayOn(sreq); !on.ok()) {
        return on.error;
    }
    return ErrorInfo::none();
}

ErrorInfo AcquisitionService::Impl::verifyLiveXRayGate(IXRaySource *src, bool triggerEmergencyOnFail) {
    const auto gate = triggerEmergencyOnFail
                          ? devices.checkRuntimeSafetyGate()
                          : devices.evaluateRuntimeSafetyGate();
    if (!gate.ok()) return gate;
    if (!src) {
        return ErrorInfo::make(ErrorCategory::NotReady, "SOURCE",
                               "XRayGate", "活动源为空");
    }
    const auto s = src->snapshot();
    if (s.connection != ConnectionState::Connected ||
        s.quality != DataQuality::Fresh || s.isLockingXray ||
        !s.xrayActualOn.value_or(false) || !s.xrayReady) {
        return s.lastError.ok()
                   ? ErrorInfo::make(ErrorCategory::NotReady,
                                     s.identity.logicalId, "XRayReadyGate",
                                     "扫描期间源失去 XrayReady 或出束中断（T09）",
                                     0, true)
                   : s.lastError;
    }
    return ErrorInfo::none();
}

void AcquisitionService::Impl::executeRunThread(ScanRecipe frozenRecipe, std::string runId,
                      DeviceLease lease, bool live, CaptureOptions output,
                      std::filesystem::path startedDefaultRoot) {
    const bool persistFormal =
        (frozenRecipe.kind != ScanKind::AreaPreview || frozenRecipe.savePreviewData);
    std::filesystem::path projRoot =
        frozenRecipe.projectRoot.empty() ? startedDefaultRoot : frozenRecipe.projectRoot;
    const std::filesystem::path indexRoot =
        !startedDefaultRoot.empty() ? startedDefaultRoot : projRoot;
    const std::uint64_t planned = live ? 0 : calcPlannedSamples(frozenRecipe);

    auto *src = devices.source(pairSource(frozenRecipe.pair));
    auto *det = devices.detector(pairDetector(frozenRecipe.pair));
    auto *mot = devices.motion();
    const auto prof = catalog.pairProfile(frozenRecipe.pair);
    const auto geom = catalog.geometry(frozenRecipe.pair, prof.geometryVersion)
                          .value_or(GeometryConfig{});
    const auto cal = catalog.calibration(frozenRecipe.pair, prof.calibrationVersion)
                         .value_or(CalibrationRecord{});

    QString destination;
    std::unique_ptr<QTemporaryDir> staging;
    ScanGeometry geometry;
    QueuedStore store(runId,output,frozenRecipe);
    store.state->raw.injectWriteFailure(injectDiskFail.load());

    const bool hasPrePositioning =
        frozenRecipe.prePositioning.enabled && !frozenRecipe.prePositioning.axisTargets.empty();
    const bool needMotion = requiresMotion(frozenRecipe);

    ErrorInfo runErr;
    // Execute optional automated pre-scan stage positioning BEFORE freezing ScanGeometry
    // and RunStore device snapshots so TY/DY station changes are reflected accurately.
    if (hasPrePositioning) {
        runErr = executePreScanPositioning(frozenRecipe, runId, lease, mot);
        if (!runErr.ok() || abortRequested.load()) {
            devices.forceSystemStateForCoordinator(SystemState::Stopping, lease.leaseId);
            CommandResult motStopRes = CommandResult::success();
            if (mot) {
                const auto stopId = devices.nextCommandId();
                motStopRes = mot->stopAll(false);
                const bool ok = (motStopRes.ok() ||
                                 motStopRes.error.category == ErrorCategory::PermissionDenied) &&
                                mot->snapshot().allAxesStopped();
                alarms.recordAudit(devices.currentRole(), "StopVerify", "MOTION", runId, stopId,
                                   "PreScanMotionStoppedConfirmed",
                                   ok ? "OK" : motStopRes.error.message, ok);
            }
            const bool motStopConfirmed =
                !mot ||
                ((motStopRes.ok() || motStopRes.error.category == ErrorCategory::PermissionDenied) &&
                 mot->snapshot().allAxesStopped());
            if (!motStopConfirmed) {
                const ErrorInfo stopVerifyErr =
                    !motStopRes.ok()
                        ? motStopRes.error
                        : ErrorInfo::make(
                              ErrorCategory::Interlock, "MOTION", "PreScanStopVerifyMotion",
                              "前置定位收尾未能确认运动轴全部静止，系统锁存 FaultLocked（R03）",
                              904, true);
                alarms.raiseAlarm(AlarmSeverity::Critical, "MOTION", runId, 0,
                                  stopVerifyErr.nativeCode, stopVerifyErr.message);
                const ErrorInfo finalErr = runErr.ok() ? stopVerifyErr : runErr;
                finishRun(runId, RunState::Failed, {planned, std::nullopt, 0, 0, 0},
                          stopVerifyErr.message, finalErr, lease.leaseId, store, false, true);
                return;
            }
            bool snappedAbort = false;
            std::string snappedAbortReason;
            ErrorInfo snappedAbortErr;
            {
                std::lock_guard<std::mutex> lock(mutex);
                snappedAbort = abortRequested.load();
                snappedAbortReason = abortReason;
                snappedAbortErr = injectedAbortError;
            }
            if (snappedAbort || !snappedAbortErr.ok()) {
                const std::string why = snappedAbortReason.empty()
                                            ? (snappedAbortErr.ok()
                                                   ? std::string("操作员在前置定位阶段中止扫描")
                                                   : snappedAbortErr.message)
                                            : snappedAbortReason;
                const RunState term = snappedAbortErr.ok() ? RunState::Aborted : RunState::Failed;
                finishRun(runId, term, {planned, std::nullopt, 0, 0, 0}, why,
                          snappedAbortErr.ok() ? runErr : snappedAbortErr, lease.leaseId,
                          store, false, false);
                return;
            }
            finishRun(runId, RunState::Failed, {planned, std::nullopt, 0, 0, 0},
                      runErr.message, runErr, lease.leaseId, store, false, false);
            return;
        }
    }
    if (persistFormal) {
        const auto srcSnap = src ? src->snapshot() : SourceSnapshot{};
        const auto detSnap = det ? det->snapshot() : DetectorSnapshot{};
        const auto motSnap = mot ? mot->snapshot() : MotionSnapshot{};
        const bool ct = frozenRecipe.kind == ScanKind::AreaStepCT ||
                        frozenRecipe.kind == ScanKind::AreaContinuousCT;
        // N1 / N2: Compute ONE frozen ScanGeometry for both RunStore geometry.json and export!
        if (mot && det) {
            if (frozenRecipe.pair == PairId::P300_AREA ||
                (frozenRecipe.pair == PairId::P600_AREA && motSnap.identity.simulated)) {
                geometry = ScanGeometry::from(motSnap, detSnap);
            } else if (frozenRecipe.pair == PairId::P600_AREA && ct) {
                runErr = ErrorInfo::make(
                    ErrorCategory::CapabilityUnsupported, "P600_AREA", "geometry",
                    "实机 P600 面阵 CT 尚未标定专属 TY/DY 零点偏移，禁止沿用 S300 偏移（N1）");
            }
        }
        GeometryConfig frozenGeom = geom;
        if (geometry.valid()) {
            frozenGeom.sodMm = geometry.sod;
            frozenGeom.sddMm = geometry.sdd;
            frozenGeom.pixelPitchHorizMm = geometry.pitchX;
            frozenGeom.pixelPitchVertMm = geometry.pitchY;
            frozenGeom.calibratedAndVerified = true;
        }
        RunSessionSnapshotInfo snaps{
            srcSnap,
            detSnap,
            motSnap,
            devices.collimator() ? devices.collimator()->snapshot()
                                 : CollimatorSnapshot{},
            devices.filterChanger() ? devices.filterChanger()->snapshot()
                                    : FilterSnapshot{},
            devices.safetyMonitor() ? devices.safetyMonitor()->snapshot()
                                    : InterlockSnapshot{},
            prof,
            frozenGeom,
            cal,(output.retainStepCache && frozenRecipe.kind==ScanKind::AreaStepCT)?indexRoot:std::filesystem::path{}};
        if (runErr.ok() && !output.root.isEmpty()) {
            destination = output.create(ct || frozenRecipe.kind == ScanKind::LineCT,
                                        output.part.isEmpty()?QString::fromStdString(frozenRecipe.name):output.part);
            if (!destination.isEmpty()) {
                staging = std::make_unique<QTemporaryDir>(destination + "/.capture-XXXXXX");
                staging->setAutoRemove(false);
            }
            if (!staging || !staging->isValid())
                runErr = ErrorInfo::make(ErrorCategory::Storage,"Capture","create","无法创建采集目录");
            else projRoot = staging->path().toStdWString();
            if (runErr.ok() && ct && !geometry.valid())
                runErr = ErrorInfo::make(ErrorCategory::NotReady,"Capture","geometry","未确认有效的 TY/DY 标定和探测器模式");
        }
        if (runErr.ok()) runErr = store.state->raw.createRun(projRoot, runId, frozenRecipe, snaps, planned);
        store.directory=store.state->raw.currentRunDirectory();
        store.initialDestination=store.state->destination=destination;
        if (!runErr.ok()) {
            finishRun(runId, RunState::Failed, {planned, std::nullopt, 0, 0, 0},
                      runErr.message, runErr, lease.leaseId, store, false, false);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (currentRun) currentRun->runDirectory = store.currentRunDirectory();
        }
        if (const auto evErr = store.recordEvent(
                "RunCreated", "Immutable recipe & device snapshots committed");
            !evErr.ok()) {
            finishRun(runId, RunState::Failed, {planned, std::nullopt, 0, 0, 0},
                      evErr.message, evErr, lease.leaseId, store, true, false);
            return;
        }
    }

    // Re-verify recipe vs live hardware focalSpot/filterSlot/collimator before emission (R11)
    if (src) {
        const auto preSrcSnap = src->snapshot();
        const auto preColSnap = devices.collimator()
                                    ? devices.collimator()->snapshot()
                                    : CollimatorSnapshot{};
        const auto preFltSnap = devices.filterChanger()
                                    ? devices.filterChanger()->snapshot()
                                    : FilterSnapshot{};
        if (const auto hwMatch = checkRecipeHardwareMatch(
                frozenRecipe, preSrcSnap, preColSnap, preFltSnap);
            !hwMatch.ok()) {
            finishRun(runId, RunState::Failed, {planned, std::nullopt, 0, 0, 0},
                      hwMatch.message, hwMatch, lease.leaseId, store, persistFormal,
                      false);
            return;
        }
    }

    // Configure source & explicitly execute StartUp prepare when required (Section 9.1)
    CommandRequest cmdReq{devices.nextCommandId(),
                          toString(pairSource(frozenRecipe.pair)), runId,
                          lease};
    if (src) {
        const auto cfgRes =
            src->configure(frozenRecipe.tubeKv, frozenRecipe.tubeMicroAmp, cmdReq);
        if (!cfgRes.ok()) {
            finishRun(runId, RunState::Failed, {planned, std::nullopt, 0, 0, 0},
                      cfgRes.error.message, cfgRes.error, lease.leaseId,
                      store, persistFormal, false);
            return;
        }
        if (!abortRequested.load() && !src->snapshot().startupCompleted) {
            CommandRequest prepReq{devices.nextCommandId(),
                                   toString(pairSource(frozenRecipe.pair)),
                                   runId, lease};
            const auto prepRes = src->prepare(prepReq);
            if (!prepRes.ok()) {
                devices.forceSystemStateForCoordinator(SystemState::Stopping, lease.leaseId);
                const auto offRes = src->requestXRayOff(devices.nextCommandId());
                const bool offConfirmed = offRes.ok() && src->snapshot().confirmedXRayOff();
                if (!offConfirmed) {
                    (void)devices.manualXRayOffAll();
                }
                const bool lockFault = !offConfirmed;
                if (lockFault) {
                    const ErrorInfo stopErr = ErrorInfo::make(
                        ErrorCategory::Interlock,
                        toString(pairSource(frozenRecipe.pair)),
                        "PrepareStopVerifyXRayOff",
                        "源预热/准备失败后未能确认安全关束，系统已锁存 FaultLocked（R03）",
                        903, true);
                    alarms.raiseAlarm(AlarmSeverity::Critical,
                                      stopErr.deviceId, runId, 0,
                                      stopErr.nativeCode, stopErr.message);
                    finishRun(runId, RunState::Failed, {planned, std::nullopt, 0, 0, 0},
                              stopErr.message, stopErr, lease.leaseId,
                              store, persistFormal, true);
                    return;
                }
                if (abortRequested.load()) {
                    std::string why;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        why = abortReason.empty() ? "操作员在预热阶段中止扫描" : abortReason;
                    }
                    finishRun(runId, RunState::Aborted, {planned, std::nullopt, 0, 0, 0},
                              why, ErrorInfo::none(), lease.leaseId,
                              store, persistFormal, false);
                    return;
                }
                finishRun(runId, RunState::Failed, {planned, std::nullopt, 0, 0, 0},
                          prepRes.error.message, prepRes.error, lease.leaseId,
                          store, persistFormal, false);
                return;
            }
        }
    }

    // Dispatch by workflow
    RunCounts counts{};
    counts.plannedSamples = planned;
    devices.forceSystemStateForCoordinator(SystemState::Acquiring, lease.leaseId);
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (currentRun) currentRun->state = RunState::Running;
    }
    notifyUi();

    switch (frozenRecipe.kind) {
    case ScanKind::AreaPreview:
    case ScanKind::AreaDR:
        runErr = runAreaDr(frozenRecipe, runId, lease, src, det, store,
                           persistFormal, counts);
        break;
    case ScanKind::LineDR:
        runErr = runLineDr(frozenRecipe,runId,lease,src,det,mot,store,counts);
        break;
    case ScanKind::AreaStepCT:
        runErr = runAreaStepCt(frozenRecipe,runId,lease,src,det,mot,store,counts);
        break;
    case ScanKind::AreaContinuousCT:
        runErr = runAreaContinuousCt(frozenRecipe,runId,lease,src,det,mot,store,counts);
        break;
    case ScanKind::LineCT:
        runErr = runLineCt(frozenRecipe,runId,lease,src,det,mot,store,counts);
        break;
    }

    // R03 requires confirmed stop feedback for all three devices before the final flush.
    devices.forceSystemStateForCoordinator(SystemState::Stopping, lease.leaseId);
    const auto stopStart = SteadyClock::now();
    const auto role = devices.currentRole();
    const auto sourceName = toString(pairSource(frozenRecipe.pair));
    const auto detectorName = toString(pairDetector(frozenRecipe.pair));
    const auto offId = devices.nextCommandId();
    const auto detId = devices.nextCommandId();
    auto auditStop = [&](const std::string &name, std::uint64_t id, const std::string &action,
                         std::string detail, bool ok = true) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            SteadyClock::now() - stopStart).count();
        alarms.recordAudit(role, "RunStop", name, runId, id, action,
                           "elapsedMs=" + std::to_string(ms) + " " + detail, ok);
    };
    auto unknown = [](const std::string &device) {
        return CommandResult::failed(ErrorInfo::make(ErrorCategory::Unknown, device,
            "stop", "停止状态未知，设备停止调用异常", 0, true));
    };
    std::future<CommandResult> beam;
    CommandResult offRes;
    if (src) {
        try {
            beam = src->beginXRayOff(offId);
            const auto delay = std::chrono::milliseconds(simulatedOffAckDelayMs.load());
            if (delay.count() && src->snapshot().identity.simulated) {
                beam = std::async(std::launch::async,
                    [pending = std::move(beam), deadline = stopStart + delay]() mutable {
                        auto result = pending.get();
                        std::this_thread::sleep_until(deadline);
                        return result;
                    });
            }
        }
        catch (...) { offRes = unknown(sourceName); }
    }
    writer.reset();
    const auto beforeStop = det ? det->snapshot() : DetectorSnapshot{};
    const bool checkMotionStop = mot &&
        (needMotion || mot->snapshot().connection == ConnectionState::Connected);
    auto stopDetector = [&] {
        if (!det) return CommandResult::success();
        try { return det->stop(detId); }
        catch (...) { return unknown(detectorName); }
    };
    auto stopMotion = [&] {
        if (!checkMotionStop) return CommandResult::success();
        try { return mot->stopAll(false); }
        catch (...) { return unknown("MOTION"); }
    };
    // Dispatch both stops before waiting for any device. Never detach a worker
    // holding a lease; if thread allocation fails, still issue the stop inline.
    std::future<CommandResult> detectorStop, motionStop;
    try { detectorStop = std::async(std::launch::async, stopDetector); } catch (...) {}
    try { motionStop = std::async(std::launch::async, stopMotion); } catch (...) {}
    std::string reason;
    {
        std::lock_guard lock(mutex);
        reason = abortReason.empty() ? "run end" : abortReason;
    }
    auditStop(sourceName, offId, "XrayOffRequested", reason);
    auditStop(detectorName, detId, "DetectorStopRequested", reason);
    const auto detStopRes = detectorStop.valid() ? detectorStop.get() : stopDetector();
    const auto afterStop = det ? det->snapshot() : DetectorSnapshot{};
    const bool detStopConfirmed = !det || (detStopRes.ok() && !afterStop.acquiring &&
        !afterStop.calibrating && afterStop.connection == ConnectionState::Connected &&
        afterStop.quality == DataQuality::Fresh);
    const auto &original = !beforeStop.lastError.ok() ? beforeStop.lastError : afterStop.lastError;
    if (det && (!original.ok() || !detStopConfirmed)) {
        const auto &err = !original.ok() ? original : detStopRes.error;
        if (!err.ok()) {
            auditStop(detectorName, detId, "DetectorFirstError",
                      err.operation + " native=" + std::to_string(err.nativeCode) + " " + err.message, false);
            if (runErr.ok() && (!detStopConfirmed || err.category == ErrorCategory::Storage))
                runErr = err;
        }
    }
    auditStop(detectorName, detId, "DetectorStopConfirmed",
              "sequence=" + std::to_string(afterStop.lastFrameSequence) +
              " queued=" + std::to_string(beforeStop.queuedItems) + "/" +
              std::to_string(beforeStop.activeConfig.maxQueueItems) +
              " bytes=" + std::to_string(beforeStop.queuedBytes) +
              " peak=" + std::to_string(afterStop.peakQueuedItems) +
              " dropped=" + std::to_string(afterStop.droppedCount) +
              " " + detStopRes.error.message, detStopConfirmed);
    const auto motStopRes = motionStop.valid() ? motionStop.get() : stopMotion();
    const bool motStopConfirmed =
        !checkMotionStop || (motStopRes.ok() && mot->snapshot().allAxesStopped());
    if (beam.valid()) {
        try { offRes = beam.get(); }
        catch (...) { offRes = unknown(sourceName); }
    }
    const bool srcOffConfirmed =
        !src || ((offRes.ok() || offRes.error.category == ErrorCategory::PermissionDenied) &&
                 src->snapshot().confirmedXRayOff());
    auditStop(sourceName, offId, "XrayOffConfirmed", offRes.error.message, srcOffConfirmed);

    ErrorInfo stopVerifyErr;
    if (!srcOffConfirmed) {
        (void)devices.manualXRayOffAll();
        stopVerifyErr = !offRes.ok()
                            ? offRes.error
                            : ErrorInfo::make(
                                  ErrorCategory::Interlock,
                                  toString(pairSource(frozenRecipe.pair)),
                                  "StopVerifyXRayOff",
                                  "采集收尾未能确认射线源已实际关束，系统锁存 FaultLocked（R03）",
                                  903, true);
    } else if (!motStopConfirmed) {
        stopVerifyErr = !motStopRes.ok()
                            ? motStopRes.error
                            : ErrorInfo::make(
                                  ErrorCategory::Interlock, "MOTION",
                                  "StopVerifyMotion",
                                  "采集收尾未能确认运动轴全部静止，系统锁存 FaultLocked（R03）",
                                  904, true);
    } else if (!detStopConfirmed) {
        stopVerifyErr = !detStopRes.ok()
                            ? detStopRes.error
                            : ErrorInfo::make(
                                  ErrorCategory::HardwareFault,
                                  toString(pairDetector(frozenRecipe.pair)),
                                  "StopVerifyDetector",
                                  "采集收尾未能确认探测器已停止采集，系统锁存 FaultLocked（R03）",
                                  905, true);
    }
    const bool lockFault = !stopVerifyErr.ok();

    {
        std::lock_guard<std::mutex> lock(mutex);
        if (currentRun) {
            counts.previewDroppedSamples =
                currentRun->counts.previewDroppedSamples;
        }
    }

    if (lockFault) {
        alarms.raiseAlarm(AlarmSeverity::Critical,
                          stopVerifyErr.deviceId.empty() ? "ScanExecutor"
                                                         : stopVerifyErr.deviceId,
                          runId, 0, stopVerifyErr.nativeCode,
                          stopVerifyErr.message);
        const ErrorInfo finalErr = runErr.ok() ? stopVerifyErr : runErr;
        finishRun(runId, RunState::Failed, counts, stopVerifyErr.message,
                  finalErr, lease.leaseId, store, persistFormal, true);
        return;
    }

    std::function<void()> preFinalizeHook;
    {
        std::lock_guard<std::mutex> lock(mutex);
        preFinalizeHook = beforeRunFinalizeHookForTest;
    }
    if (preFinalizeHook) {
        preFinalizeHook();
    }

    // Snapshot abort flag, reason, and injected emergency error atomically under mutex
    // so concurrent emergencyStopAll() callbacks never race with finalization (PR #10 R10 P1).
    bool snappedAbort = false;
    std::string snappedAbortReason;
    ErrorInfo snappedAbortErr;
    {
        std::lock_guard<std::mutex> lock(mutex);
        snappedAbort = abortRequested.load();
        snappedAbortReason = abortReason;
        snappedAbortErr = injectedAbortError;
    }

    if (snappedAbort || !snappedAbortErr.ok()) {
        std::string why = snappedAbortReason.empty()
                              ? (snappedAbortErr.ok() ? std::string("Aborted")
                                                      : snappedAbortErr.message)
                              : snappedAbortReason;
        ErrorInfo abErr = snappedAbortErr;
        if (abErr.ok() && runErr.category == ErrorCategory::Storage) abErr = runErr;
        const RunState term = abErr.ok() ? RunState::Aborted : RunState::Failed;
        finishRun(runId, term, counts, why, abErr.ok() ? runErr : abErr,
                  lease.leaseId, store, persistFormal, false);
        return;
    }

    if (!runErr.ok()) {
        const bool switchAbort =
            runErr.deviceId == "SwitchingCoordinator" &&
            (runErr.category == ErrorCategory::Busy ||
             runErr.category == ErrorCategory::LeaseConflict) &&
            snappedAbortErr.ok() &&
            devices.systemState() != SystemState::FaultLocked;
        finishRun(runId, switchAbort ? RunState::Aborted : RunState::Failed,
                  counts, runErr.message, runErr, lease.leaseId, store, persistFormal, false);
        return;
    }

    if (persistFormal) {
        if (frozenRecipe.kind == ScanKind::AreaStepCT) {
            if (auto e = store.flushAndCommitChunk(); !e.ok())
                return finishRun(runId,RunState::Failed,counts,e.message,e,lease.leaseId,store,true,false);
        }
        counts.persistedSamples = store.committedSampleCount();
        if(staging){
            if(geometry.valid() && needMotion){
                const auto last=ScanGeometry::from(mot->snapshot(),det->snapshot());
                if (!last.valid() || std::abs(last.sod - geometry.sod) > 0.01 ||
                    std::abs(last.sdd - geometry.sdd) > 0.01 || last.pitchX != geometry.pitchX ||
                    last.pitchY != geometry.pitchY) {
                    auto err = ErrorInfo::make(ErrorCategory::Storage, "Capture", "geometry",
                                               "扫描期间几何位置或探测器模式改变");
                    finishRun(runId, RunState::Failed, counts, err.message, err, lease.leaseId, store,
                              true, false);
                    return;
                }
            }
            writer.reset();
            auto result = std::make_shared<ArchiveResult>();
            RunSummary summary;
            {
                std::lock_guard lock(mutex);
                summary = *currentRun;
                summary.state = RunState::Finalizing;
                summary.counts = counts;
                summary.runDirectory = destination.toStdWString();
                archives[runId] = result;
            }
            if(store.imageMap && store.imageMap->valid()) {
                geometry.image=*store.imageMap;
                if(geometry.image.turns%2)std::swap(geometry.pitchX,geometry.pitchY);
            }
            const auto archiveIndexRoot = indexRoot;
            auto archive = [result, summary, st = store.state, key = store.key, frozenRecipe, geometry,
                            stage = std::shared_ptr<QTemporaryDir>(std::move(staging)), archiveIndexRoot,
                            sealed = false, attempted = false](QString root) mutable -> QString {
                auto &q = ImageSaveService::instance();
                auto &raw = st->raw;
                auto fail = [&](QString msg) {
                    auto failed = summary;
                    failed.state = RunState::Failed;
                    failed.terminationReason = msg.toStdString();
                    failed.terminalError = ErrorInfo::make(ErrorCategory::Storage, "Capture", "export",
                                                           failed.terminationReason);
                    if (!archiveIndexRoot.empty()) {
                        RunIndexStore idx(archiveIndexRoot);
                        (void)idx.upsertRun(failed);
                    }
                    result->publish(failed);
                    return msg;
                };
                summary.counts.persistedSamples = raw.committedSampleCount();
                if (!sealed) {
                    if (auto e = st->relocate(root); !e.isEmpty())
                        return fail(e);
                    const auto err = raw.finalizeCompleted(summary.counts);
                    if (!err.ok())
                        return fail(QString::fromStdString(err.message));
                    sealed = true;
                }
                auto options = st->options;
                if (!root.isEmpty())
                    options.root = root;
                if (attempted || (!root.isEmpty() && root != st->redirect)) {
                    auto dir = options.create(st->ct, "Recovered");
                    if (dir.isEmpty())
                        return fail("无法创建恢复目录");
                    st->destination = dir;
                }
                attempted = true;
                const auto path = QString::fromStdWString(raw.currentRunDirectory().wstring());
                auto error = exportCapture(path, st->destination, frozenRecipe, options, geometry,
                                           summary.counts.receivedSamples, key);
                if (!error.isEmpty())
                    return fail(error);
                if (st->redirect.isEmpty() && !(options.retainStepCache && frozenRecipe.kind == ScanKind::AreaStepCT))
                    stage->setAutoRemove(true);
                stage.reset();
                summary.runDirectory = st->destination.toStdWString();
                summary.state = RunState::Completed;
                summary.finishedAt = SystemClock::now();
                summary.terminationReason = "Completed";
                q.releaseDisk(key);
                if (!archiveIndexRoot.empty()) {
                    RunIndexStore idx(archiveIndexRoot);
                    (void)idx.upsertRun(summary);
                }
                result->publish(summary);
                return {};
            };
            ImageSaveService::instance().submit(store.key, 0, std::move(archive), {}, false, true);
            devices.releaseLease(lease.leaseId, SystemState::Idle);
            alarms.recordAudit(devices.currentRole(), "ScanRun", toString(devices.activePair()), runId, 0,
                               "Finalizing", "Capture stopped, saving images", true);
            {
                std::lock_guard lock(mutex);
                lastFinishedRun = summary;
                finishedRunsById[summary.runId] = summary;
                finishedRunRootsById[summary.runId] = startedDefaultRoot;
                if (defaultRoot == startedDefaultRoot) {
                    history.push_back(summary);
                }
                currentRun.reset();
                currentRunLease.reset();
                currentRunDefaultRoot.clear();
                currentRunIndexRoot.clear();
            }
            runCv.notify_all();
            notifyUi();
            return;
        }
        const auto finErr = store.state->raw.finalizeCompleted(counts);
        if (!finErr.ok()) {
            finishRun(runId, RunState::Failed, counts, finErr.message, finErr, lease.leaseId, store, true,
                      false);
            return;
        }
        counts.persistedSamples = store.committedSampleCount();
    } else {
        counts.persistedSamples = counts.receivedSamples;
    }

    finishRun(runId, RunState::Completed, counts, "Completed", {},
              lease.leaseId, store, false, false);
}

void AcquisitionService::Impl::finishRun(const std::string &runId, RunState terminal, const RunCounts &counts,
               const std::string &reason, const ErrorInfo &err, std::uint64_t leaseId, QueuedStore &store,
               bool finalizeStoreNonCompleted, bool lockFault) {
    writer.reset();
    ErrorInfo effectiveErr = err;
    if (store.queued) {
        ImageSaveService::instance().submit(
            store.key, 0,
            [st = store.state, key = store.key, terminal, counts, reason, err,
             finalizeStoreNonCompleted](QString root) -> QString {
                if (finalizeStoreNonCompleted) {
                    if (auto e = st->relocate(root); !e.isEmpty())
                        return e;
                    auto e = st->raw.finalizeNonCompleted(terminal, counts, reason, err);
                    if (!e.ok())
                        return QString::fromStdString(e.message);
                }
                ImageSaveService::instance().incomplete(key, QString::fromStdString(reason));
                ImageSaveService::instance().releaseDisk(key);
                return {};
            },
            {}, false, true);
    } else if (finalizeStoreNonCompleted) {
        const auto finErr = store.state->raw.finalizeNonCompleted(terminal, counts, reason, err);
        if (!finErr.ok() && effectiveErr.ok()) {
            effectiveErr = finErr;
        }
    }
    devices.releaseLease(
        leaseId, lockFault ? SystemState::FaultLocked : SystemState::Idle);
    if (!effectiveErr.ok()) {
        alarms.raiseAlarm(AlarmSeverity::Error,
                          effectiveErr.deviceId.empty() ? "ScanExecutor"
                                                        : effectiveErr.deviceId,
                          runId, 0, effectiveErr.nativeCode,
                          effectiveErr.message);
    }
    alarms.recordAudit(devices.currentRole(), "ScanRun",
                       toString(devices.activePair()), runId, 0,
                       toString(terminal), reason,
                       terminal == RunState::Completed);

    std::optional<RunSummary> committedForIndex;
    std::filesystem::path runStartedDefaultRoot;
    std::filesystem::path indexRootForRun;
    std::function<void()> preIndexHook;
    {
        std::lock_guard<std::mutex> lock(mutex);
        runStartedDefaultRoot = currentRunDefaultRoot;
        indexRootForRun = currentRunIndexRoot;
        preIndexHook = beforeRunIndexWriteHookForTest;
        if (currentRun && currentRun->runId == runId) {
            // Belt-and-suspenders: if an emergency fault arrived between snapshot and
            // history commit, never downgrade a real emergency fault to ordinary Aborted.
            RunState commitState = terminal;
            std::string commitReason = reason;
            ErrorInfo commitErr = effectiveErr;
            if (commitState == RunState::Aborted && !injectedAbortError.ok()) {
                commitState = RunState::Failed;
                commitErr = injectedAbortError;
                commitReason = abortReason.empty() ? injectedAbortError.message : abortReason;
            }
            RunSummary finalized = *currentRun;
            finalized.state = commitState;
            finalized.counts = counts;
            finalized.finishedAt = SystemClock::now();
            finalized.terminationReason = commitReason;
            finalized.terminalError = commitErr;
            if (finalized.runDirectory.empty()) {
                finalized.runDirectory = store.currentRunDirectory();
            }
            committedForIndex = std::move(finalized);
        }
    }
    // Persist the SQLite run_index row BEFORE clearing currentRun and signaling runCv
    // so waitForRun()/waitForCurrentRun() always observes the committed index entry.
    if (committedForIndex.has_value() && !indexRootForRun.empty()) {
        if (preIndexHook) {
            preIndexHook();
        }
        // Always write via a dedicated RunIndexStore bound immutably to indexRootForRun
        // so concurrent setDefaultProjectRoot() on the shared runIndex can never cause TOCTOU cross-writes.
        std::string idxErr;
        RunIndexStore frozenIndex;
        const bool indexedOk = frozenIndex.open(indexRootForRun, &idxErr) &&
                               frozenIndex.upsertRun(*committedForIndex, &idxErr);
        if (!indexedOk) {
            alarms.recordAudit(UserRole::Admin, "RunIndex", "AcquisitionService", runId, 0,
                               "upsertRun", "写入扫描历史索引失败：" + idxErr, false);
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        currentRunDefaultRoot.clear();
        currentRunIndexRoot.clear();
        if (committedForIndex.has_value() && currentRun && currentRun->runId == runId) {
            lastFinishedRun = *committedForIndex;
            finishedRunsById[committedForIndex->runId] = *committedForIndex;
            finishedRunRootsById[committedForIndex->runId] = runStartedDefaultRoot;
            // Only append to in-memory history if defaultRoot has not switched to another project.
            if (defaultRoot == runStartedDefaultRoot) {
                history.push_back(*committedForIndex);
            }
            currentRun.reset();
            currentRunLease.reset();
        }
    }
    runCv.notify_all();
    notifyUi();
}

AcquisitionService::AcquisitionService(DeviceManager &devices,
                                       CalibrationCatalog &catalog,
                                       AlarmAuditService &alarms,
                                       std::filesystem::path defaultProjectRoot, std::vector<FlightCalibration> profiles)
    : impl_(std::make_unique<Impl>(devices, catalog, alarms,std::move(defaultProjectRoot))) {
    impl_->flightCalibrations=std::move(profiles);
    impl_->aeos=std::make_unique<AutoExposureSession>(devices,catalog,alarms,impl_->defaultRoot);
    impl_->aeos->setOnChanged([this]{impl_->notifyUi();});
    impl_->devices.setEmergencyAbortHook([this](const ErrorInfo &err) {
        impl_->aeos->cancel(QString::fromStdString(err.message));
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->injectedAbortError = err;
            impl_->abortReason = err.message;
            impl_->abortRequested = true;
            impl_->pauseRequested = false;
        }
        impl_->pauseCv.notify_all();
    });
    impl_->devices.setAbortActiveRunHook([this](const std::string &why) {
        if (isRunningOrPaused()) {
            (void)requestStopOrAbort(why);
            (void)waitForCurrentRun(std::chrono::milliseconds(5000));
        }
    });
}

AcquisitionService::~AcquisitionService() {
    if (impl_) {
        impl_->devices.setEmergencyAbortHook({});
        impl_->devices.setAbortActiveRunHook({});
        std::lock_guard<std::mutex> lock(impl_->cancelMutex);
        if (impl_->cancelWorker.joinable()) {
            impl_->cancelWorker.join();
        }
    }
}

CommandResult AcquisitionService::startRun(const ScanRecipe &recipe,
                                           std::string *outRunId) {
    return startRunImpl(recipe, outRunId, false);
}

CommandResult AcquisitionService::startLivePreview(const ScanRecipe &recipe, std::string *outRunId) {
    return startRunImpl(recipe, outRunId, true);
}

PreviewWriter &AcquisitionService::previewWriter() { return impl_->writer; }

CommandResult AcquisitionService::startSavedRun(const ScanRecipe &recipe,const CaptureOptions &out,std::string *id) {
    if (recipe.freeRunningTiming) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::CapabilityUnsupported,"Capture","prepare","Estimated poses cannot be exported as formal CT."));
    if (!out.prepare()) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Storage,"Capture","prepare","请设置可写的采集目录"));
    return startRunImpl(recipe,id,false,out);
}

CommandResult AcquisitionService::startRunImpl(const ScanRecipe &recipe, std::string *outRunId, bool live, CaptureOptions output) {
    const auto cmdId = impl_->devices.nextCommandId();
    if (impl_->devices.isSessionLocked()) {
        impl_->alarms.recordAudit(
            impl_->devices.currentRole(), "RBAC", "AcquisitionService", recipe.recipeId, cmdId,
            "startRun", "权限拒绝：高权限会话已锁定，禁止启动采集任务", false);
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::PermissionDenied, "AcquisitionService",
                            "startRun", "会话已锁定：请先解锁后再启动采集"),
            cmdId);
    }

    // Atomically bind project root, root epoch, catalog availability, and Operator approval
    // under ONE mutex lock so a concurrent setDefaultProjectRoot() cannot reuse A's approval for B.
    std::filesystem::path startedDefaultRoot;
    std::uint64_t startedRootEpoch = 0;
    ScanRecipe effectiveRecipe = recipe;
    const UserRole actorRole = impl_->devices.currentRole();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->approvedCatalogUnavailable) {
            impl_->alarms.recordAudit(
                actorRole, "RecipeCatalog", "AcquisitionService",
                recipe.recipeId, cmdId, "startRun",
                "拒绝启动采集：已批准配方目录损坏或不可用（" + impl_->approvedCatalogError + "）",
                false);
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Storage, "AcquisitionService",
                                "startRun",
                                "已批准配方目录不可用：" + impl_->approvedCatalogError),
                cmdId);
        }
        startedDefaultRoot = impl_->defaultRoot;
        startedRootEpoch = impl_->projectRootEpoch;
        if (actorRole == UserRole::Operator) {
            const auto it = impl_->approvedById.find(recipe.recipeId);
            if (it == impl_->approvedById.end() ||
                !recipeParametersMatch(recipe, it->second)) {
                impl_->alarms.recordAudit(
                    actorRole, "RBAC", "AcquisitionService", recipe.recipeId, cmdId,
                    "startRun", "权限拒绝：操作员禁止提交未批准或已篡改的采集配方", false);
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::PermissionDenied, "AcquisitionService",
                                    "startRun", "权限不足：操作员仅可执行未篡改的已批准配方"),
                    cmdId);
            }
            effectiveRecipe = it->second;
            if (effectiveRecipe.projectRoot.empty() && !recipe.projectRoot.empty()) {
                effectiveRecipe.projectRoot = recipe.projectRoot;
            }
        }
    }
    if (live) {
        auto *src = impl_->devices.source(pairSource(effectiveRecipe.pair));
        auto *det = impl_->devices.detector(pairDetector(effectiveRecipe.pair));
        if (!src || !det || effectiveRecipe.kind != ScanKind::AreaPreview ||
            pairDetector(effectiveRecipe.pair) != DetectorId::D4343 || effectiveRecipe.savePreviewData) {
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::NotReady,
                "AcquisitionService", "livePreview", "实时预览仅适用于面阵探测器，不保存数据"), cmdId);
        }
        // A finite approval does not authorize continuous irradiation.
        if (!src->snapshot().identity.simulated && impl_->devices.currentRole() == UserRole::Operator) {
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::PermissionDenied,
                "AcquisitionService", "livePreview", "实时预览连续出束需要工程师权限"), cmdId);
        }
        const auto ds = det->snapshot();
        const auto &modes = ds.capabilities.modes;
        const auto selected = std::find_if(modes.begin(), modes.end(),
            [&](const auto &mode) { return mode.modeId == ds.selectedModeId; });
        if (selected == modes.end() ? !ds.identity.simulated : !selected->continuousSupported)
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::NotReady,
                "D4343", "livePreview", "当前探测器模式未确认支持连续采集"), cmdId);
        effectiveRecipe.frameCount = 0;
    }
    if (!output.root.isEmpty()) effectiveRecipe.projectRoot=output.root.toStdWString();
    if (const auto patErr = validateScanPatternSupport(effectiveRecipe); !patErr.ok()) {
        return CommandResult::rejected(patErr, cmdId);
    }
    const auto pre = validateRecipe(effectiveRecipe);
    if (!output.root.isEmpty()) {
        auto &queue=ImageSaveService::instance();
        auto next=pre.estimatedBytes/std::max<quint64>(1,pre.estimatedSamples);
        if(effectiveRecipe.kind==ScanKind::AreaStepCT)next*=std::max(1,int(effectiveRecipe.framesPerProjection));
        if(!queue.canFit(next))
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Storage,"Capture","cache","可用图像缓存不足"),cmdId);
        const auto available=QStorageInfo(output.root).bytesAvailable();
        if (available<0 || quint64(available)<ImageSaveService::instance().reserved(output.root)+3*pre.estimatedBytes+64ULL*1024*1024)
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Storage,"Capture","space","采集目录空间不足"),cmdId);
    }
    if (!pre.passed) {
        std::ostringstream oss;
        for (std::size_t i = 0; i < pre.blockingReasons.size(); ++i) {
            if (i > 0) oss << "；";
            oss << pre.blockingReasons[i];
        }
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "AcquisitionService",
                            "validateRecipe", oss.str()),
            cmdId);
    }

    std::lock_guard<std::mutex> workerLock(impl_->workerMutex);
    if (impl_->worker.joinable()) {
        if (isRunningOrPaused()) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Busy, "AcquisitionService",
                                "startRun", "已有采集任务正在执行"),
                cmdId);
        }
        impl_->worker.join();
    }

    std::string runId;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        runId = impl_->allocateRunIdLocked();
    }

    const bool needMotion = requiresMotion(effectiveRecipe);
    {
        std::function<void()> preLeaseHook;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            preLeaseHook = impl_->beforeLeaseAcquireHookForTest;
        }
        if (preLeaseHook) {
            preLeaseHook();
        }
    }
    // Re-check project root epoch BEFORE acquiring hardware lease so a mid-admission
    // project switch cancels cleanly without authorizing the new project or taking a lease.
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->projectRootEpoch != startedRootEpoch || impl_->approvedCatalogUnavailable) {
            impl_->alarms.recordAudit(
                actorRole, "RecipeCatalog", "AcquisitionService", effectiveRecipe.recipeId, cmdId,
                "startRun", "启动采集期间项目根目录或审批目录已变更，已取消启动", false);
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Busy, "AcquisitionService", "startRun",
                                "启动采集期间项目根目录已切换，请重新核验审批后启动"),
                cmdId);
        }
        impl_->cachePaused=false;
        impl_->abortRequested = false;
        impl_->pauseRequested = false;
        impl_->abortReason.clear();
        impl_->injectedAbortError = ErrorInfo::none();
    }
    DeviceLease lease{};
    const auto leaseRes = impl_->devices.acquireLease(
        runId, SystemState::Preparing, true, true, needMotion, &lease);
    if (!leaseRes.ok()) return leaseRes;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->projectRootEpoch != startedRootEpoch || impl_->approvedCatalogUnavailable) {
            impl_->devices.releaseLease(lease.leaseId, SystemState::Idle);
            impl_->alarms.recordAudit(
                actorRole, "RecipeCatalog", "AcquisitionService", effectiveRecipe.recipeId, cmdId,
                "startRun", "租约申请期间项目根目录已切换，已释放租约并取消启动", false);
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Busy, "AcquisitionService", "startRun",
                                "启动采集期间项目根目录已切换，请重新核验审批后启动"),
                cmdId);
        }
        RunSummary sum;
        sum.runId = runId;
        sum.recipeId = effectiveRecipe.recipeId;
        sum.recipeVersion = effectiveRecipe.recipeVersion;
        sum.recipeName = effectiveRecipe.name;
        sum.pair = effectiveRecipe.pair;
        sum.kind = effectiveRecipe.kind;
        sum.state = RunState::Preparing;
        sum.counts.plannedSamples = live ? 0 : pre.estimatedSamples;
        sum.startedAt = SystemClock::now();
        impl_->currentRun = sum;
        impl_->currentRunLease = lease;
        impl_->currentRunDefaultRoot = startedDefaultRoot;
        impl_->currentRunIndexRoot =
            !startedDefaultRoot.empty() ? startedDefaultRoot : effectiveRecipe.projectRoot;
    }
    if(!output.root.isEmpty())ImageSaveService::instance().reserveDisk(QString::fromStdString(runId),output.root,3*pre.estimatedBytes);
    if (outRunId) *outRunId = runId;

    // Freeze immutable copy of ScanRecipe and project root!
    impl_->worker = std::thread([this, effectiveRecipe, runId, lease, live, output, startedDefaultRoot]() {
        impl_->executeRunThread(effectiveRecipe, runId, lease, live, output, startedDefaultRoot);
    });
    return CommandResult::accepted(cmdId);
}

RunSummary AcquisitionService::waitForCurrentRun(std::chrono::milliseconds timeout) {
    if(impl_->aeos->active()) {
        if(!impl_->aeos->waitUntilStopped(timeout)) {
            RunSummary summary;summary.runId=impl_->aeos->snapshot().sessionId.toStdString();summary.state=RunState::Running;
            summary.terminationReason="AEOS stop still pending";return summary;
        }
    }
    std::string target;
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        if (impl_->currentRun) {
            target = impl_->currentRun->runId;
        } else if (impl_->lastFinishedRun) {
            target = impl_->lastFinishedRun->runId;
        } else if (!impl_->history.empty()) {
            target = impl_->history.back().runId;
        }
    }
    return waitForRun(target, timeout);
}

RunSummary AcquisitionService::waitForRun(const std::string &runId,
                                          std::chrono::milliseconds timeout) {
    if (runId.empty()) return {};
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        const bool finished = impl_->runCv.wait_until(lock, deadline, [this, &runId]() {
            return !impl_->currentRun || impl_->currentRun->runId != runId;
        });
        if (!finished) {
            return impl_->currentRun.value_or(RunSummary{});
        }
    }
    std::unique_lock lock(impl_->mutex);
    std::optional<RunSummary> found;
    if (const auto fit = impl_->finishedRunsById.find(runId); fit != impl_->finishedRunsById.end()) {
        found = fit->second;
    } else {
        for (auto it = impl_->history.rbegin(); it != impl_->history.rend(); ++it) {
            if (it->runId == runId) {
                found = *it;
                break;
            }
        }
        if (!found.has_value() && impl_->lastFinishedRun && impl_->lastFinishedRun->runId == runId) {
            found = *impl_->lastFinishedRun;
        }
    }
    if (found.has_value()) {
        auto summary = *found;
        auto record = impl_->archives.find(runId);
        if (record == impl_->archives.end())
            return summary;
        auto result = record->second;
        lock.unlock();
        std::unique_lock guard(result->mutex);
        if (result->cv.wait_until(guard, deadline, [&] { return result->ready; }))
            return result->summary;
        return summary;
    }
    return {};
}

CommandResult AcquisitionService::requestPause() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->currentRun.has_value()) {
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::NotReady, "AcquisitionService",
                                                       "requestPause", "当前没有正在运行的任务"));
    }
    const auto kind = impl_->currentRun->kind;
    if (kind != ScanKind::AreaStepCT && kind != ScanKind::LineCT) {
        // Section 7.1: Continuous CT and Line DR do NOT support arbitrary pause!
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported,
                            "AcquisitionService", "requestPause",
                            "连续旋转 CT 与线阵 DR 首版不支持中途暂停，如需终止请点击停止/中止"));
    }
    impl_->pauseRequested = true;
    impl_->currentRun->state = RunState::Pausing;
    return CommandResult::accepted();
}

CommandResult AcquisitionService::requestResume() {
    std::optional<DeviceLease> runLease;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->currentRun.has_value() ||
            impl_->currentRun->state != RunState::Paused) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, "AcquisitionService",
                                "requestResume", "任务未处于已暂停边界"));
        }
        if (impl_->abortRequested.load()) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Canceled, "AcquisitionService",
                                "requestResume", "当前采集任务已请求中止，禁止恢复"));
        }
        if (!impl_->currentRunLease.has_value()) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::LeaseConflict, "AcquisitionService",
                                "requestResume", "当前任务租约已失效，禁止恢复"));
        }
        runLease = impl_->currentRunLease;
        if (ImageSaveService::instance().failed(QString::fromStdString(impl_->currentRun->runId)))
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Storage, "Capture", "resume",
                                                           "请先重试失败的保存任务"));
    }
    if(impl_->cachePaused && (!ImageSaveService::instance().canResume() || !ImageSaveService::instance().canFit(impl_->resumeBytes)))
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Storage,"Capture","resume","请等待缓存降至 70%"));
    if (const auto leaseErr = impl_->devices.verifyLeaseActive(*runLease, /*requireXRay=*/true); !leaseErr.ok()) {
        return CommandResult::rejected(leaseErr);
    }
    const auto gate = impl_->devices.checkRuntimeSafetyGate();
    if (!gate.ok()) {
        return CommandResult::rejected(gate);
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->currentRun.has_value() ||
            impl_->currentRun->state != RunState::Paused ||
            impl_->abortRequested.load() ||
            !impl_->currentRunLease.has_value() ||
            impl_->currentRunLease->leaseId != runLease->leaseId) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Canceled, "AcquisitionService",
                                "requestResume", "任务状态或租约已变化，拒绝恢复"));
        }
        if (const auto leaseErr = impl_->devices.verifyLeaseActive(*runLease, /*requireXRay=*/true); !leaseErr.ok()) {
            return CommandResult::rejected(leaseErr);
        }
        impl_->cachePaused = false;
        impl_->pauseRequested = false;
    }
    impl_->pauseCv.notify_all();
    return CommandResult::success();
}

CommandResult AcquisitionService::requestStopOrAbort(const std::string &reason) {
    impl_->aeos->cancel(QString::fromStdString(reason));
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->abortRequested.exchange(true)) return CommandResult::accepted();
        if (impl_->injectedAbortError.ok()) impl_->abortReason = reason;
    }
    impl_->pauseRequested = false;
    impl_->pauseCv.notify_all();
    // Never block the caller (e.g. Qt UI thread): cancel any in-flight source StartUp/prepare asynchronously.
    const auto activeSrcId = pairSource(impl_->devices.activePair());
    if (auto *src = impl_->devices.source(activeSrcId)) {
        if (src->snapshot().maintenanceActive &&
            !impl_->cancelInFlight.exchange(true, std::memory_order_acq_rel)) {
            std::lock_guard<std::mutex> lock(impl_->cancelMutex);
            if (impl_->cancelWorker.joinable()) {
                impl_->cancelWorker.join();
            }
            impl_->cancelWorker = std::thread([imp = impl_.get(), activeSrcId]() {
                (void)imp->devices.cancelSourceMaintenance(activeSrcId);
                imp->cancelInFlight.store(false, std::memory_order_release);
            });
        }
    }
    return CommandResult::accepted();
}

bool AcquisitionService::isRunningOrPaused() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->currentRun.has_value() || impl_->aeos->active();
}

std::optional<RunSummary> AcquisitionService::activeRunSummary() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->currentRun;
}

std::vector<RunSummary> AcquisitionService::runHistory() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto list=impl_->history;
    for(auto &entry:list){
        auto it=impl_->archives.find(entry.runId);
        if(it==impl_->archives.end())continue;
        std::lock_guard guard(it->second->mutex);
        if(it->second->ready)entry=it->second->summary;
    }
    return list;
}

std::optional<PreviewImagePacket> AcquisitionService::takeLatestPreview() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto out = std::move(impl_->latestPreview);
    impl_->latestPreview.reset();
    return out;
}

void AcquisitionService::submitExternalPreview(PreviewImagePacket packet) {
    impl_->pushPreview(std::move(packet));
}

void AcquisitionService::setDefaultProjectRoot(std::filesystem::path root) {
    std::string activeRunId;
    std::function<void()> preCommitHook;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (root == impl_->defaultRoot) {
            // Even on same-directory re-set, keep AEOS root synchronized under lock.
            impl_->aeos->setProjectRoot(impl_->defaultRoot);
            return;
        }
        if (impl_->currentRun.has_value()) {
            activeRunId = impl_->currentRun->runId;
        }
        preCommitHook = impl_->beforeRootSwitchCommitHookForTest;
    }
    std::vector<RunSummary> diskRecovered;
    if (!root.empty()) {
        diskRecovered = RunStore::inspectAndRecoverProject(root, activeRunId);
    }
    if (preCommitHook) {
        preCommitHook();
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (root == impl_->defaultRoot) {
        impl_->aeos->setProjectRoot(impl_->defaultRoot);
        return;
    }
    // Exclude any run that is still actively writing to this project directory.
    std::string liveId;
    if (impl_->currentRun.has_value()) {
        liveId = impl_->currentRun->runId;
        diskRecovered.erase(
            std::remove_if(diskRecovered.begin(), diskRecovered.end(),
                           [&](const RunSummary &s) { return s.runId == liveId; }),
            diskRecovered.end());
    }
    // Separate on-disk manifest backfill (diskRecovered -> SQLite) from in-memory history merge
    // so non-terminal archived snapshots (e.g. Finalizing from startSavedRun) never overwrite
    // committed terminal rows in SQLite run_index.
    std::vector<RunSummary> mergedHistory = diskRecovered;
    if (!root.empty()) {
        for (const auto &[fid, fRoot] : impl_->finishedRunRootsById) {
            if (fRoot != root || fid == liveId) continue;
            const auto fit = impl_->finishedRunsById.find(fid);
            if (fit == impl_->finishedRunsById.end()) continue;
            const bool alreadyPresent = std::any_of(
                mergedHistory.begin(), mergedHistory.end(),
                [&](const RunSummary &s) { return s.runId == fid; });
            if (!alreadyPresent) {
                RunSummary entry = fit->second;
                if (const auto ait = impl_->archives.find(fid); ait != impl_->archives.end()) {
                    std::lock_guard<std::mutex> aGuard(ait->second->mutex);
                    if (ait->second->ready) {
                        entry = ait->second->summary;
                    }
                }
                mergedHistory.push_back(std::move(entry));
            }
        }
    }
    impl_->defaultRoot = std::move(root);
    ++impl_->projectRootEpoch;
    // Publish AEOS root strictly in commit order under impl_->mutex so overlapping
    // setDefaultProjectRoot calls can never leave AEOS on an older project.
    impl_->aeos->setProjectRoot(impl_->defaultRoot);
    if (!impl_->defaultRoot.empty()) {
        std::string dbErr;
        if (!impl_->recipeRepo.open(impl_->defaultRoot, &dbErr)) {
            impl_->recipeRepoOpenError = dbErr;
            impl_->alarms.recordAudit(UserRole::Admin, "RecipeRepository", "AcquisitionService", {}, 0,
                                      "openRecipeRepo", "切换目录打开配方数据库失败：" + dbErr, false);
        } else {
            impl_->recipeRepoOpenError.clear();
        }
        dbErr.clear();
        if (!impl_->runIndex.open(impl_->defaultRoot, &dbErr)) {
            impl_->alarms.recordAudit(UserRole::Admin, "RunIndex", "AcquisitionService", {}, 0,
                                      "openRunIndex", "切换目录打开扫描索引数据库失败：" + dbErr, false);
        }
        impl_->history = std::move(mergedHistory);
        if (impl_->runIndex.isOpen() && !diskRecovered.empty()) {
            dbErr.clear();
            if (!impl_->runIndex.upsertRuns(diskRecovered, &dbErr)) {
                impl_->alarms.recordAudit(UserRole::Admin, "RunIndex", "AcquisitionService", {}, 0,
                                          "backfillRunIndex", "切换目录回填历史扫描索引失败：" + dbErr, false);
            }
        }
    } else {
        impl_->recipeRepo.close();
        impl_->runIndex.close();
        impl_->recipeRepoOpenError.clear();
        impl_->history.clear();
    }
    impl_->loadOrInitializeApprovedRecipesLocked();
}

std::filesystem::path AcquisitionService::defaultProjectRoot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->defaultRoot;
}

void AcquisitionService::setSimulatedOffAckDelayForTest(std::chrono::milliseconds delay) {
    impl_->simulatedOffAckDelayMs = int(std::clamp<std::int64_t>(delay.count(), 0, 30000));
}

void AcquisitionService::setBeforeBeamOnSubmitHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->beforeBeamOnSubmitHookForTest = std::move(hook);
}

void AcquisitionService::setBeforeRunFinalizeHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->beforeRunFinalizeHookForTest = std::move(hook);
}

void AcquisitionService::setBeforeLeaseAcquireHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->beforeLeaseAcquireHookForTest = std::move(hook);
}

void AcquisitionService::setBeforeRunIndexWriteHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->beforeRunIndexWriteHookForTest = std::move(hook);
}

void AcquisitionService::setBeforeRootSwitchCommitHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->beforeRootSwitchCommitHookForTest = std::move(hook);
}

void AcquisitionService::setRunStoreWriteFailureForTest(bool fail) {
    impl_->aeos->setWriteFailureForTest(fail);
    impl_->injectDiskFail.store(fail);
}

void AcquisitionService::setStateChangedCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onStateChanged = std::move(cb);
}

AutoExposureSession &AcquisitionService::autoExposure() {return *impl_->aeos;}

} // namespace ct::acq
