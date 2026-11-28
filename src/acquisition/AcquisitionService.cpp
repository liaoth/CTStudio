#include "AcquisitionService.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>

namespace ct::acq {
namespace {

std::uint64_t calcPlannedSamples(const ScanRecipe &r) {
    switch (r.kind) {
    case ScanKind::AreaPreview:
        return r.frameCount > 0 ? r.frameCount : 30;
    case ScanKind::AreaDR:
        return std::max<std::uint32_t>(1, r.frameCount);
    case ScanKind::LineDR: {
        const double span =
            std::abs(r.lineTrajectory.validSzEndMm - r.lineTrajectory.validSzStartMm);
        const double pitch = std::max(0.01, r.lineTrajectory.triggerPitchMm);
        return static_cast<std::uint64_t>(std::max(1.0, std::floor(span / pitch)));
    }
    case ScanKind::AreaStepCT: {
        const std::uint64_t angles =
            r.explicitAnglesDeg.empty()
                ? std::max<std::uint32_t>(1, r.projectionCount)
                : static_cast<std::uint64_t>(r.explicitAnglesDeg.size());
        return angles * std::max<std::uint32_t>(1, r.framesPerProjection);
    }
    case ScanKind::AreaContinuousCT:
        return std::max<std::uint32_t>(1, r.projectionCount);
    case ScanKind::LineCT: {
        const std::uint64_t slices =
            std::max<std::size_t>(1, r.slicePositionsMm.size());
        return slices * std::max<std::uint32_t>(1, r.projectionCount) *
               std::max<std::uint32_t>(1, r.linesPerAngle);
    }
    }
    return 1;
}

} // namespace

struct AcquisitionService::Impl {
    DeviceManager &devices;
    CalibrationCatalog &catalog;
    AlarmAuditService &alarms;

    mutable std::mutex mutex;
    std::condition_variable runCv;
    std::condition_variable pauseCv;

    std::filesystem::path defaultRoot;
    std::uint64_t runSeq = 0;
    std::vector<RunSummary> history;
    std::optional<RunSummary> currentRun;
    std::optional<PreviewImagePacket> latestPreview;

    std::atomic<bool> abortRequested{false};
    std::atomic<bool> pauseRequested{false};
    std::string abortReason;
    ErrorInfo injectedAbortError;
    bool injectDiskFail = false;

    std::thread worker;
    std::function<void()> onStateChanged;

    // Cached disk space check for non-blocking UI preflight queries
    mutable std::mutex diskCacheMutex;
    std::filesystem::path cachedDiskRoot;
    SteadyClock::time_point cachedDiskAt{};
    bool cachedDiskWritable = false;
    std::uint64_t cachedDiskAvailable = 0;
    std::string cachedDiskError;

    Impl(DeviceManager &dev, CalibrationCatalog &cat, AlarmAuditService &alm,
         std::filesystem::path root)
        : devices(dev), catalog(cat), alarms(alm), defaultRoot(std::move(root)) {
        if (!defaultRoot.empty()) {
            history = RunStore::inspectAndRecoverProject(defaultRoot);
        }
    }

    ~Impl() {
        abortRequested = true;
        pauseCv.notify_all();
        if (worker.joinable()) worker.join();
    }

    void notifyUi() {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            cb = onStateChanged;
        }
        if (cb) cb();
    }

    void pushPreview(PreviewImagePacket pkt) {
        std::lock_guard<std::mutex> lock(mutex);
        if (latestPreview.has_value() && currentRun.has_value()) {
            // Coalesce unconsumed preview frame; formal storage is unaffected!
            ++currentRun->counts.previewDroppedSamples;
        }
        latestPreview = std::move(pkt);
    }

    std::string allocateRunIdLocked() {
        ++runSeq;
        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               SystemClock::now().time_since_epoch())
                               .count();
        std::ostringstream oss;
        oss << "run-" << nowMs << "-" << std::setw(4) << std::setfill('0') << runSeq;
        return oss.str();
    }

    ErrorInfo verifyLiveXRayGate(IXRaySource *src) {
        const auto gate = devices.checkRuntimeSafetyGate();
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

    void executeRunThread(ScanRecipe frozenRecipe, std::string runId,
                          DeviceLease lease) {
        const bool persistFormal =
            (frozenRecipe.kind != ScanKind::AreaPreview || frozenRecipe.savePreviewData);
        const std::filesystem::path projRoot =
            frozenRecipe.projectRoot.empty() ? defaultRoot : frozenRecipe.projectRoot;
        const std::uint64_t planned = calcPlannedSamples(frozenRecipe);

        auto *src = devices.source(pairSource(frozenRecipe.pair));
        auto *det = devices.detector(pairDetector(frozenRecipe.pair));
        auto *mot = devices.motion();
        const auto prof = catalog.pairProfile(frozenRecipe.pair);
        const auto geom = catalog.geometry(frozenRecipe.pair, prof.geometryVersion)
                              .value_or(GeometryConfig{});
        const auto cal = catalog.calibration(frozenRecipe.pair, prof.calibrationVersion)
                             .value_or(CalibrationRecord{});

        RunStore store(4ULL * 1024ULL * 1024ULL);
        store.injectWriteFailure(injectDiskFail);

        ErrorInfo runErr;
        if (persistFormal) {
            RunSessionSnapshotInfo snaps{
                src ? src->snapshot() : SourceSnapshot{},
                det ? det->snapshot() : DetectorSnapshot{},
                mot ? mot->snapshot() : MotionSnapshot{},
                devices.collimator() ? devices.collimator()->snapshot()
                                     : CollimatorSnapshot{},
                devices.filterChanger() ? devices.filterChanger()->snapshot()
                                        : FilterSnapshot{},
                devices.safetyMonitor() ? devices.safetyMonitor()->snapshot()
                                        : InterlockSnapshot{},
                prof,
                geom,
                cal};
            runErr = store.createRun(projRoot, runId, frozenRecipe, snaps, planned);
            if (!runErr.ok()) {
                finishRun(runId, RunState::Failed, {planned, std::nullopt, 0, 0, 0},
                          runErr.message, runErr, lease.leaseId, store, false);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (currentRun) currentRun->runDirectory = store.currentRunDirectory();
            }
            store.recordEvent("RunCreated", "Immutable recipe & device snapshots committed");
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
                          store, persistFormal);
                return;
            }
            if (!src->snapshot().startupCompleted) {
                CommandRequest prepReq{devices.nextCommandId(),
                                       toString(pairSource(frozenRecipe.pair)),
                                       runId, lease};
                const auto prepRes = src->prepare(prepReq);
                if (!prepRes.ok()) {
                    finishRun(runId, RunState::Failed, {planned, std::nullopt, 0, 0, 0},
                              prepRes.error.message, prepRes.error, lease.leaseId,
                              store, persistFormal);
                    return;
                }
            }
        }

        // Dispatch by workflow
        RunCounts counts{};
        counts.plannedSamples = planned;
        devices.forceSystemStateForCoordinator(SystemState::Acquiring);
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
            runErr = runLineDr(frozenRecipe, runId, lease, src, det, mot, store,
                               counts);
            break;
        case ScanKind::AreaStepCT:
            runErr = runAreaStepCt(frozenRecipe, runId, lease, src, det, mot,
                                   store, counts);
            break;
        case ScanKind::AreaContinuousCT:
            runErr = runAreaContinuousCt(frozenRecipe, runId, lease, src, det,
                                         mot, store, counts);
            break;
        case ScanKind::LineCT:
            runErr = runLineCt(frozenRecipe, runId, lease, src, det, mot, store,
                               counts);
            break;
        }

        // Always stop detector, motion, and X-Ray before finalizing!
        devices.forceSystemStateForCoordinator(SystemState::Stopping);
        if (det) (void)det->stop(devices.nextCommandId());
        if (mot) (void)mot->stopAll(false);
        const auto offRes = src ? src->requestXRayOff(devices.nextCommandId())
                                : CommandResult::success();

        {
            std::lock_guard<std::mutex> lock(mutex);
            if (currentRun) {
                counts.previewDroppedSamples =
                    currentRun->counts.previewDroppedSamples;
            }
        }

        if (!offRes.ok() && runErr.ok()) {
            runErr = offRes.error;
        }

        if (abortRequested.load()) {
            std::string why;
            ErrorInfo abErr;
            {
                std::lock_guard<std::mutex> lock(mutex);
                why = abortReason.empty() ? "Aborted" : abortReason;
                abErr = injectedAbortError;
            }
            const RunState term = abErr.ok() ? RunState::Aborted : RunState::Failed;
            finishRun(runId, term, counts, why, abErr.ok() ? runErr : abErr,
                      lease.leaseId, store, persistFormal);
            return;
        }

        if (!runErr.ok()) {
            finishRun(runId, RunState::Failed, counts, runErr.message, runErr,
                      lease.leaseId, store, persistFormal);
            return;
        }

        if (persistFormal) {
            counts.persistedSamples = store.committedSampleCount();
            const auto finErr = store.finalizeCompleted(counts);
            if (!finErr.ok()) {
                finishRun(runId, RunState::Failed, counts, finErr.message,
                          finErr, lease.leaseId, store, persistFormal);
                return;
            }
            counts.persistedSamples = store.committedSampleCount();
        } else {
            counts.persistedSamples = counts.receivedSamples;
        }

        finishRun(runId, RunState::Completed, counts, "Completed", {},
                  lease.leaseId, store, false);
    }

    // -----------------------------------------------------------------------
    // 8.2: Area DR & Preview
    // -----------------------------------------------------------------------
    ErrorInfo runAreaDr(const ScanRecipe &r, const std::string &runId,
                        const DeviceLease &lease, IXRaySource *src,
                        IDetector *det, RunStore &store, bool persistFormal,
                        RunCounts &counts) {
        const std::uint64_t totalToGrab =
            calcPlannedSamples(r) * std::max<std::uint32_t>(1, r.averageFrames);
        DetectorConfigureParams dcfg;
        dcfg.modeId = r.detectorModeId;
        dcfg.trigger = TriggerMode::FreeRunning;
        dcfg.rateHz = r.rateHz;
        dcfg.targetCount = totalToGrab;
        dcfg.policy = (r.kind == ScanKind::AreaPreview && !persistFormal)
                          ? QueuePolicy::LatestPreview
                          : QueuePolicy::Lossless;

        CommandRequest req{devices.nextCommandId(), "D4343", runId, lease};
        if (const auto cr = det->configure(dcfg, req); !cr.ok()) return cr.error;
        if (const auto pr = det->prepare(req); !pr.ok()) return pr.error;

        CommandRequest sreq{devices.nextCommandId(),
                            toString(pairSource(r.pair)), runId, lease};
        if (const auto on = src->requestXRayOn(sreq); !on.ok()) return on.error;
        if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

        const auto epoch = devices.allocateNextAcquisitionEpoch();
        if (const auto sr = det->start(epoch, req); !sr.ok()) return sr.error;

        const std::uint32_t avgN = std::max<std::uint32_t>(1, r.averageFrames);
        std::vector<std::uint64_t> accum;
        int imgW = 0;
        int imgH = 0;

        for (std::uint64_t i = 0; i < counts.plannedSamples; ++i) {
            if (abortRequested.load()) break;
            if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

            ImageFrame lastFrame;
            for (std::uint32_t k = 0; k < avgN; ++k) {
                auto f = det->pollFrame(std::chrono::milliseconds(3000));
                if (!f.has_value()) {
                    const auto ds = det->snapshot();
                    return ds.lastError.ok()
                               ? ErrorInfo::make(ErrorCategory::Transport, "D4343",
                                                 "pollFrame", "面阵 DR 帧超时或掉帧（T17）")
                               : ds.lastError;
                }
                if (f->identity.acquisitionEpoch != epoch) {
                    return ErrorInfo::make(ErrorCategory::Protocol, "D4343",
                                           "EpochCheck", "检测到非当前代次帧混入");
                }
                const auto ss = src->snapshot();
                f->context.actualKv = ss.actualKv;
                f->context.actualMicroAmp = ss.actualMicroAmp;
                f->context.xrayReadyThroughout = ss.xrayReady;
                f->association.kind = AssociationKind::StaticPosition;
                f->association.trusted = true;

                if (avgN > 1 && f->pixels) {
                    imgW = f->width;
                    imgH = f->height;
                    if (accum.empty()) accum.assign(f->pixels->size(), 0ULL);
                    for (std::size_t p = 0; p < f->pixels->size() && p < accum.size(); ++p) {
                        accum[p] += (*f->pixels)[p];
                    }
                }
                lastFrame = std::move(*f);
            }

            ++counts.receivedSamples;
            if (persistFormal) {
                lastFrame.identity.sequence = counts.receivedSamples;
                if (const auto we = store.appendFrame(lastFrame); !we.ok()) return we;
                counts.persistedSamples = counts.receivedSamples;
            }

            {
                std::lock_guard<std::mutex> lock(mutex);
                if (currentRun) currentRun->counts = counts;
            }
            pushPreview({runId, r.pair, r.kind, epoch, counts.receivedSamples,
                         lastFrame.width, lastFrame.height, lastFrame.validBits,
                         0.0, true, "面阵 DR 实时预览", lastFrame.pixels});
            notifyUi();
        }

        if (!abortRequested.load() && persistFormal && avgN > 1 && !accum.empty()) {
            const std::uint64_t denom = counts.plannedSamples * avgN;
            DerivedImageArtifact art;
            art.artifactName = "averaged-dr";
            art.width = imgW;
            art.height = imgH;
            art.validBits = 16;
            art.sourceSampleCount = static_cast<std::uint32_t>(denom);
            art.pixels.resize(accum.size());
            for (std::size_t p = 0; p < accum.size(); ++p) {
                art.pixels[p] = static_cast<std::uint16_t>(
                    std::min<std::uint64_t>(65535ULL, (accum[p] + denom / 2) / denom));
            }
            if (const auto de = store.writeDerivedArtifact(art); !de.ok()) return de;
            auto sharedAvg = std::make_shared<const std::vector<std::uint16_t>>(
                std::move(art.pixels));
            pushPreview({runId, r.pair, r.kind, epoch, counts.receivedSamples,
                         imgW, imgH, 16, 0.0, true,
                         "面阵 DR 多帧平均结果", std::move(sharedAvg)});
        }
        if (persistFormal) {
            return store.flushAndCommitChunk();
        }
        return ErrorInfo::none();
    }

    // -----------------------------------------------------------------------
    // 8.3: Line DR (SZ/DZ Coordinated Scan)
    // -----------------------------------------------------------------------
    ErrorInfo runLineDr(const ScanRecipe &r, const std::string &runId,
                        const DeviceLease &lease, IXRaySource *src,
                        IDetector *det, IMotionController *mot,
                        RunStore &store, RunCounts &counts) {
        CommandRequest mreq{devices.nextCommandId(), "MOTION", runId, lease};
        if (const auto mv1 = mot->moveAbsolute(AxisId::SZ, r.lineTrajectory.szStartMm,
                                               r.lineTrajectory.velocityMmPerSec, mreq);
            !mv1.ok())
            return mv1.error;
        if (const auto mv2 = mot->moveAbsolute(AxisId::DZ, r.lineTrajectory.dzStartMm,
                                               r.lineTrajectory.velocityMmPerSec, mreq);
            !mv2.ok())
            return mv2.error;
        if (const auto pr = mot->prepareSzDzTrajectory(r.lineTrajectory, mreq); !pr.ok())
            return pr.error;

        DetectorConfigureParams dcfg;
        dcfg.modeId = r.detectorModeId;
        dcfg.trigger = TriggerMode::ExternalHardware;
        dcfg.rateHz = r.rateHz;
        dcfg.targetCount = counts.plannedSamples;
        dcfg.policy = QueuePolicy::Lossless;
        dcfg.maxQueueItems = std::max<std::size_t>(64, counts.plannedSamples + 16);

        CommandRequest dreq{devices.nextCommandId(), "DLINE", runId, lease};
        if (const auto cr = det->configure(dcfg, dreq); !cr.ok()) return cr.error;
        if (const auto pr = det->prepare(dreq); !pr.ok()) return pr.error;

        CommandRequest sreq{devices.nextCommandId(),
                            toString(pairSource(r.pair)), runId, lease};
        if (const auto on = src->requestXRayOn(sreq); !on.ok()) return on.error;
        if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

        const auto epoch = devices.allocateNextAcquisitionEpoch();
        if (const auto sr = det->start(epoch, dreq); !sr.ok()) return sr.error;

        ErrorInfo trigForwardErr;
        const auto trajRes = mot->startSzDzTrajectory(
            [&](std::uint64_t trigId, double angleDeg, double szMm, double dzMm) {
                if (abortRequested.load()) {
                    (void)mot->stopAll(false);
                    return;
                }
                if (const auto g = verifyLiveXRayGate(src); !g.ok()) {
                    trigForwardErr = g;
                    (void)mot->stopAll(false);
                    return;
                }
                const auto tr = det->onHardwareTrigger(trigId, angleDeg, szMm, dzMm);
                if (!tr.ok() && trigForwardErr.ok()) {
                    trigForwardErr = tr.error;
                    (void)mot->stopAll(false);
                }
            },
            mreq);

        counts.hardwareTriggers = mot->snapshot().emittedTriggerCount;
        if (!trigForwardErr.ok()) return trigForwardErr;
        if (!trajRes.ok()) return trajRes.error;

        // Drain all LineBlocks, verify strict per-line sequence without missing/duplicate lines!
        std::uint64_t expectedLineSeq = 1;
        int channels = 0;
        int detRows = 1;
        std::vector<std::uint16_t> stitched;

        while (counts.receivedSamples < counts.plannedSamples) {
            auto blk = det->pollLineBlock(std::chrono::milliseconds(500));
            if (!blk.has_value()) break;
            if (blk->identity.acquisitionEpoch != epoch) continue;

            channels = blk->channels;
            detRows = blk->detectorRows;
            for (int li = 0; li < blk->lineCount; ++li) {
                const auto &meta = blk->perLineAssociation[static_cast<std::size_t>(li)];
                if (meta.lineSequence != expectedLineSeq || !meta.actualSzMm.has_value()) {
                    return ErrorInfo::make(
                        ErrorCategory::HardwareFault, "DLINE", "LineContinuity",
                        "检测到线阵缺线、重复序号或位置关联缺失，禁止静默插值补线（T13/T17）",
                        513, false);
                }
                ++expectedLineSeq;
                const auto *linePtr =
                    blk->pixels->data() + static_cast<std::size_t>(li * channels * detRows);
                // First row used for primary 2D stitched preview; raw block preserves all rows!
                stitched.insert(stitched.end(), linePtr, linePtr + channels);
            }

            counts.receivedSamples += static_cast<std::uint64_t>(blk->lineCount);
            if (const auto we = store.appendLineBlock(*blk); !we.ok()) return we;
            counts.persistedSamples = counts.receivedSamples;
        }

        if (counts.receivedSamples != counts.plannedSamples ||
            counts.hardwareTriggers.value_or(0) != counts.plannedSamples) {
            return ErrorInfo::make(
                ErrorCategory::HardwareFault, "DLINE", "LineCountVerify",
                "线阵 DR 实收线数与计划/触发数不一致，判定采集不完整（Section 8.7/T13）");
        }

        if (channels > 0 && !stitched.empty()) {
            const int totalLines = static_cast<int>(stitched.size()) / channels;
            if (r.stitchReverseDirection) {
                for (int top = 0, bot = totalLines - 1; top < bot; ++top, --bot) {
                    std::swap_ranges(
                        stitched.begin() + static_cast<std::ptrdiff_t>(top * channels),
                        stitched.begin() + static_cast<std::ptrdiff_t>((top + 1) * channels),
                        stitched.begin() + static_cast<std::ptrdiff_t>(bot * channels));
                }
            }
            DerivedImageArtifact art;
            art.artifactName = "line-dr-stitched";
            art.width = channels;
            art.height = totalLines;
            art.validBits = 16;
            art.sourceSampleCount = static_cast<std::uint32_t>(counts.receivedSamples);
            art.pixels = stitched;
            if (const auto de = store.writeDerivedArtifact(art); !de.ok()) return de;

            auto sharedImg =
                std::make_shared<const std::vector<std::uint16_t>>(std::move(stitched));
            pushPreview({runId, r.pair, r.kind, epoch, counts.receivedSamples,
                         channels, totalLines, 16, r.lineTrajectory.validSzEndMm,
                         true, "线阵 DR 逐线展开二维图像", std::move(sharedImg)});
            notifyUi();
        }
        return store.flushAndCommitChunk();
    }

    // -----------------------------------------------------------------------
    // 8.4: Area Step-and-Shoot CT (with discardFrames & safe boundary Pause/Resume)
    // -----------------------------------------------------------------------
    ErrorInfo runAreaStepCt(const ScanRecipe &r, const std::string &runId,
                            const DeviceLease &lease, IXRaySource *src,
                            IDetector *det, IMotionController *mot,
                            RunStore &store, RunCounts &counts) {
        std::vector<double> angles;
        if (!r.explicitAnglesDeg.empty()) {
            angles = r.explicitAnglesDeg;
        } else {
            const std::uint32_t n = std::max<std::uint32_t>(1, r.projectionCount);
            angles.reserve(n);
            const double dir = (r.rotationDirection >= 0) ? 1.0 : -1.0;
            for (std::uint32_t i = 0; i < n; ++i) {
                angles.push_back(r.startAngleDeg +
                                 dir * (static_cast<double>(i) * r.scanSpanDeg / n));
            }
        }

        const std::uint32_t framesPerProj = std::max<std::uint32_t>(1, r.framesPerProjection);
        const std::uint32_t perStepGrab = r.discardFrames + framesPerProj;

        DetectorConfigureParams dcfg;
        dcfg.modeId = r.detectorModeId;
        dcfg.trigger = TriggerMode::FreeRunning;
        dcfg.rateHz = r.rateHz;
        dcfg.targetCount = perStepGrab;
        dcfg.policy = QueuePolicy::Lossless;

        CommandRequest dreq{devices.nextCommandId(), "D4343", runId, lease};
        CommandRequest mreq{devices.nextCommandId(), "TR", runId, lease};
        CommandRequest sreq{devices.nextCommandId(),
                            toString(pairSource(r.pair)), runId, lease};

        if (r.keepXRayOnBetweenSteps) {
            if (const auto on = src->requestXRayOn(sreq); !on.ok()) return on.error;
        }

        for (std::size_t idx = 0; idx < angles.size(); ++idx) {
            if (abortRequested.load()) break;

            // Move TR to target angle & wait exact recipe settleTimeMs (interruptible by abort)
            if (const auto mv = mot->moveAbsolute(AxisId::TR, angles[idx], 45.0, mreq);
                !mv.ok())
                return mv.error;
            if (r.settleTimeMs > 0) {
                const auto settleEnd =
                    SteadyClock::now() + std::chrono::milliseconds(r.settleTimeMs);
                while (!abortRequested.load() && SteadyClock::now() < settleEnd) {
                    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                        settleEnd - SteadyClock::now());
                    if (rem.count() <= 0) break;
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(std::min<long long>(rem.count(), 5)));
                }
                if (abortRequested.load()) break;
            }

            const auto motSnap = mot->snapshot();
            const auto *trState = motSnap.axis(AxisId::TR);
            if (!trState || motSnap.quality != DataQuality::Fresh || !trState->inPosition) {
                return ErrorInfo::make(
                    ErrorCategory::NotReady, "TR", "StepAngleCheck",
                    "无法读取实际 TR 编码器角度，严禁以计划角度冒充实测值（Section 6.3/T14）");
            }
            const double actualAngle = trState->position;

            if (!r.keepXRayOnBetweenSteps) {
                if (const auto on = src->requestXRayOn(sreq); !on.ok()) return on.error;
            }
            if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

            if (const auto cr = det->configure(dcfg, dreq); !cr.ok()) return cr.error;
            const auto epoch = devices.allocateNextAcquisitionEpoch();
            if (const auto sr = det->start(epoch, dreq); !sr.ok()) return sr.error;

            // Discard lag dummy frames first (Section 8.4)
            for (std::uint32_t d = 0; d < r.discardFrames; ++d) {
                if (!det->pollFrame(std::chrono::milliseconds(2000)).has_value()) {
                    return ErrorInfo::make(ErrorCategory::Transport, "D4343",
                                           "discardFrames", "步进 CT 残影丢弃帧超时");
                }
            }

            for (std::uint32_t fIdx = 0; fIdx < framesPerProj; ++fIdx) {
                auto frame = det->pollFrame(std::chrono::milliseconds(2000));
                if (!frame.has_value()) {
                    return ErrorInfo::make(ErrorCategory::Transport, "D4343",
                                           "pollFrame", "步进 CT 投影帧超时");
                }
                const auto ss = src->snapshot();
                frame->identity.sequence = counts.receivedSamples + 1;
                frame->context.actualKv = ss.actualKv;
                frame->context.actualMicroAmp = ss.actualMicroAmp;
                frame->context.xrayReadyThroughout = ss.xrayReady;
                frame->association.actualAngleDeg = actualAngle;
                frame->association.kind = AssociationKind::StepSettledEncoder;
                frame->association.trusted = true;

                ++counts.receivedSamples;
                if (const auto we = store.appendFrame(*frame); !we.ok()) return we;

                pushPreview({runId, r.pair, r.kind, epoch, counts.receivedSamples,
                             frame->width, frame->height, frame->validBits,
                             actualAngle, true, "面阵步进 CT 投影", frame->pixels});
            }
            (void)det->stop(devices.nextCommandId());
            if (!r.keepXRayOnBetweenSteps) {
                if (const auto off = src->requestXRayOff(devices.nextCommandId()); !off.ok())
                    return off.error;
            }
            if (const auto ce = store.flushAndCommitChunk(); !ce.ok()) return ce;
            counts.persistedSamples = store.committedSampleCount();

            {
                std::lock_guard<std::mutex> lock(mutex);
                if (currentRun) currentRun->counts = counts;
            }
            notifyUi();

            // Section 7.1 / T14: Safe boundary Pause check!
            if (pauseRequested.load() && idx + 1 < angles.size()) {
                if (const auto off = src->requestXRayOff(devices.nextCommandId()); !off.ok())
                    return off.error;
                if (const auto st = mot->stopAll(false); !st.ok()) return st.error;
                store.recordEvent("RunPaused",
                                  "Paused safely after projection " + std::to_string(idx + 1));
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    if (currentRun) currentRun->state = RunState::Paused;
                    if (auto cb = onStateChanged) {
                        lock.unlock();
                        cb();
                        lock.lock();
                    }
                    pauseCv.wait(lock, [this]() {
                        return !pauseRequested.load() || abortRequested.load();
                    });
                    if (abortRequested.load()) break;
                    if (currentRun) currentRun->state = RunState::Running;
                }
                // Re-verify pre-flight safety & calibration before resuming!
                if (const auto g = devices.checkRuntimeSafetyGate(); !g.ok()) return g;
                store.recordEvent("RunResumed", "Re-verified hardware & safety on resume");
                if (r.keepXRayOnBetweenSteps) {
                    if (const auto on = src->requestXRayOn(sreq); !on.ok()) return on.error;
                }
            }
        }
        return store.flushAndCommitChunk();
    }

    // -----------------------------------------------------------------------
    // 8.5: Area Continuous Fly-Scan CT (Hardware Encoder Trigger)
    // -----------------------------------------------------------------------
    ErrorInfo runAreaContinuousCt(const ScanRecipe &r, const std::string &runId,
                                  const DeviceLease &lease, IXRaySource *src,
                                  IDetector *det, IMotionController *mot,
                                  RunStore &store, RunCounts &counts) {
        const std::uint32_t nProj = std::max<std::uint32_t>(1, r.projectionCount);
        TrContinuousTriggerPlan plan;
        plan.startAngleDeg = r.startAngleDeg - 2.0;
        plan.validStartAngleDeg = r.startAngleDeg;
        plan.validEndAngleDeg = r.startAngleDeg + r.scanSpanDeg;
        plan.stopAngleDeg = plan.validEndAngleDeg + 2.0;
        plan.projectionCount = nProj;
        plan.angularVelocityDegPerSec =
            std::max(1.0, r.continuousAngularVelDegPerSec);

        CommandRequest mreq{devices.nextCommandId(), "TR", runId, lease};
        if (const auto pr = mot->prepareTrContinuousScan(plan, mreq); !pr.ok())
            return pr.error;

        DetectorConfigureParams dcfg;
        dcfg.modeId = r.detectorModeId;
        dcfg.trigger = TriggerMode::ExternalHardware;
        dcfg.rateHz = r.rateHz;
        dcfg.targetCount = nProj;
        dcfg.policy = QueuePolicy::Lossless;
        dcfg.maxQueueItems = std::max<std::size_t>(64, nProj + 16);

        CommandRequest dreq{devices.nextCommandId(), "D4343", runId, lease};
        if (const auto cr = det->configure(dcfg, dreq); !cr.ok()) return cr.error;
        if (const auto pr = det->prepare(dreq); !pr.ok()) return pr.error;

        CommandRequest sreq{devices.nextCommandId(),
                            toString(pairSource(r.pair)), runId, lease};
        if (const auto on = src->requestXRayOn(sreq); !on.ok()) return on.error;
        if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

        const auto epoch = devices.allocateNextAcquisitionEpoch();
        if (const auto sr = det->start(epoch, dreq); !sr.ok()) return sr.error;

        ErrorInfo trigErr;
        const auto scanRes = mot->startTrContinuousScan(
            [&](std::uint64_t trigId, double angleDeg, double szMm, double dzMm) {
                if (abortRequested.load()) {
                    (void)mot->stopAll(false);
                    return;
                }
                if (const auto g = verifyLiveXRayGate(src); !g.ok()) {
                    trigErr = g;
                    (void)mot->stopAll(false);
                    return;
                }
                const auto tr = det->onHardwareTrigger(trigId, angleDeg, szMm, dzMm);
                if (!tr.ok() && trigErr.ok()) {
                    trigErr = tr.error;
                    (void)mot->stopAll(false);
                }
            },
            mreq);

        counts.hardwareTriggers = mot->snapshot().emittedTriggerCount;
        if (!trigErr.ok()) return trigErr;
        if (!scanRes.ok()) return scanRes.error;

        const double blurDeg = plan.angularVelocityDegPerSec / std::max(1.0, r.rateHz);
        while (counts.receivedSamples < counts.plannedSamples) {
            auto frame = det->pollFrame(std::chrono::milliseconds(500));
            if (!frame.has_value()) break;
            if (frame->identity.acquisitionEpoch != epoch) continue;
            if (!frame->association.trusted || !frame->association.actualAngleDeg.has_value()) {
                return ErrorInfo::make(
                    ErrorCategory::Protocol, "D4343", "AngleAssociation",
                    "连续 CT 投影缺少可信实测触发角度关联（Section 6.3/8.5）");
            }
            const auto ss = src->snapshot();
            frame->context.actualKv = ss.actualKv;
            frame->context.actualMicroAmp = ss.actualMicroAmp;
            frame->association.exposureAngleSpanDeg = blurDeg;

            ++counts.receivedSamples;
            if (const auto we = store.appendFrame(*frame); !we.ok()) return we;

            if (counts.receivedSamples == counts.plannedSamples ||
                counts.receivedSamples % 4 == 0) {
                pushPreview({runId, r.pair, r.kind, epoch, counts.receivedSamples,
                             frame->width, frame->height, frame->validBits,
                             *frame->association.actualAngleDeg, true,
                             "连续旋转 CT 投影", frame->pixels});
            }
        }

        if (const auto ce = store.flushAndCommitChunk(); !ce.ok()) return ce;
        counts.persistedSamples = store.committedSampleCount();

        // Section 8.5 & 8.7 / T15: Reconcile all 4 counters!
        if (counts.hardwareTriggers.value_or(0) != counts.plannedSamples ||
            counts.receivedSamples != counts.plannedSamples ||
            counts.persistedSamples != counts.plannedSamples) {
            return ErrorInfo::make(
                ErrorCategory::HardwareFault, "D4343", "ContinuousCtReconcile",
                "连续 CT 四项计数（计划/触发/接收/落盘）不一致，判定掉帧失败（T15/T17）");
        }
        return ErrorInfo::none();
    }

    // -----------------------------------------------------------------------
    // 8.6: Line CT & Multi-Slice Sinogram Acquisition
    // -----------------------------------------------------------------------
    ErrorInfo runLineCt(const ScanRecipe &r, const std::string &runId,
                        const DeviceLease &lease, IXRaySource *src,
                        IDetector *det, IMotionController *mot,
                        RunStore &store, RunCounts &counts) {
        const auto slices = r.slicePositionsMm.empty()
                                ? std::vector<double>{50.0}
                                : r.slicePositionsMm;
        const std::uint32_t nAngles = std::max<std::uint32_t>(1, r.projectionCount);
        const std::uint32_t linesPerAng = std::max<std::uint32_t>(1, r.linesPerAngle);

        CommandRequest mreq{devices.nextCommandId(), "MOTION", runId, lease};
        CommandRequest dreq{devices.nextCommandId(), "DLINE", runId, lease};
        CommandRequest sreq{devices.nextCommandId(),
                            toString(pairSource(r.pair)), runId, lease};

        std::uint64_t globalTrigId = 0;

        for (std::size_t sIdx = 0; sIdx < slices.size(); ++sIdx) {
            if (abortRequested.load()) break;

            // Section 8.6 / T16: Move SZ/DZ to slice height ONLY while X-Ray is CONFIRMED OFF and TR is stopped!
            if (const auto off = src->requestXRayOff(devices.nextCommandId()); !off.ok())
                return off.error;
            if (!src->snapshot().confirmedXRayOff()) {
                return ErrorInfo::make(
                    ErrorCategory::Interlock, toString(pairSource(r.pair)),
                    "SliceMoveXRayGuard",
                    "层间移动 SZ/DZ 前未能核实射线源已实际关束，禁止移轴（T16）");
            }
            store.recordEvent(
                "SliceMoveVerifiedXRayOff",
                "slice=" + std::to_string(sIdx) +
                    ", targetZ=" + std::to_string(slices[sIdx]) +
                    ", xrayActualOn=false");
            if (const auto mvSz = mot->moveAbsolute(AxisId::SZ, slices[sIdx], 30.0, mreq);
                !mvSz.ok())
                return mvSz.error;
            if (const auto mvDz = mot->moveAbsolute(AxisId::DZ, slices[sIdx], 30.0, mreq);
                !mvDz.ok())
                return mvDz.error;

            DetectorConfigureParams dcfg;
            dcfg.modeId = r.detectorModeId;
            dcfg.trigger = TriggerMode::ExternalHardware;
            dcfg.rateHz = r.rateHz;
            dcfg.targetCount = nAngles * linesPerAng;
            dcfg.policy = QueuePolicy::Lossless;
            dcfg.maxQueueItems = std::max<std::size_t>(64, nAngles * linesPerAng + 16);
            if (const auto cr = det->configure(dcfg, dreq); !cr.ok()) return cr.error;

            if (const auto on = src->requestXRayOn(sreq); !on.ok()) return on.error;
            if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

            const auto epoch = devices.allocateNextAcquisitionEpoch();
            if (const auto sr = det->start(epoch, dreq); !sr.ok()) return sr.error;

            int channels = 0;
            int detRows = 1;
            std::vector<std::uint16_t> sinogramPixels;

            for (std::uint32_t aIdx = 0; aIdx < nAngles; ++aIdx) {
                if (abortRequested.load()) break;
                const double targetAng =
                    r.startAngleDeg + (static_cast<double>(aIdx) * r.scanSpanDeg / nAngles);
                if (const auto mvTr = mot->moveAbsolute(AxisId::TR, targetAng, 60.0, mreq);
                    !mvTr.ok())
                    return mvTr.error;

                const auto ms = mot->snapshot();
                const double actualAng = ms.axis(AxisId::TR)->position;
                const double actualSz = ms.axis(AxisId::SZ)->position;
                const double actualDz = ms.axis(AxisId::DZ)->position;

                for (std::uint32_t l = 0; l < linesPerAng; ++l) {
                    if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;
                    const auto tr = det->onHardwareTrigger(++globalTrigId, actualAng,
                                                           actualSz, actualDz);
                    if (!tr.ok()) return tr.error;
                }
            }
            counts.hardwareTriggers = globalTrigId;

            std::uint64_t sliceReceived = 0;
            std::uint64_t expectedSeq = 1;
            while (sliceReceived < nAngles * linesPerAng) {
                auto blk = det->pollLineBlock(std::chrono::milliseconds(500));
                if (!blk.has_value()) break;
                channels = blk->channels;
                detRows = blk->detectorRows;
                for (int li = 0; li < blk->lineCount; ++li) {
                    if (blk->perLineAssociation[static_cast<std::size_t>(li)].lineSequence !=
                        expectedSeq++) {
                        return ErrorInfo::make(
                            ErrorCategory::HardwareFault, "DLINE", "SinogramContinuity",
                            "线阵 CT 检测到缺线或序号异常（T16/T17）");
                    }
                }
                // Preserve full multi-row structure in derived sinogram!
                sinogramPixels.insert(sinogramPixels.end(),
                                      blk->pixels->begin(), blk->pixels->end());
                sliceReceived += static_cast<std::uint64_t>(blk->lineCount);
                counts.receivedSamples += static_cast<std::uint64_t>(blk->lineCount);
                if (const auto we = store.appendLineBlock(*blk); !we.ok()) return we;
            }
            (void)det->stop(devices.nextCommandId());
            if (const auto off = src->requestXRayOff(devices.nextCommandId()); !off.ok())
                return off.error;

            if (sliceReceived != nAngles * linesPerAng) {
                return ErrorInfo::make(ErrorCategory::HardwareFault, "DLINE",
                                       "LineCtSliceCount", "单层线阵 CT 采线数不完整");
            }

            if (channels > 0 && !sinogramPixels.empty()) {
                const int sinoHeight =
                    static_cast<int>(sinogramPixels.size()) / channels;
                DerivedImageArtifact art;
                art.artifactName = "sinogram-slice-" + std::to_string(sIdx);
                art.width = channels;
                art.height = sinoHeight;
                art.validBits = 16;
                art.sourceSampleCount = static_cast<std::uint32_t>(sliceReceived);
                art.pixels = sinogramPixels;
                if (const auto de = store.writeDerivedArtifact(art); !de.ok())
                    return de;

                auto sharedSino = std::make_shared<const std::vector<std::uint16_t>>(
                    std::move(sinogramPixels));
                pushPreview({runId, r.pair, r.kind, epoch, counts.receivedSamples,
                             channels, sinoHeight, 16, slices[sIdx], true,
                             "线阵 CT 正弦图 (Slice " + std::to_string(sIdx) + ")",
                             std::move(sharedSino)});
            }

            if (const auto ce = store.flushAndCommitChunk(); !ce.ok()) return ce;
            counts.persistedSamples = store.committedSampleCount();
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (currentRun) currentRun->counts = counts;
            }
            notifyUi();

            // Section 7.1 & 8.6: Safe Pause allowed ONLY at completed slice boundary!
            if (pauseRequested.load() && sIdx + 1 < slices.size()) {
                std::unique_lock<std::mutex> lock(mutex);
                if (currentRun) currentRun->state = RunState::Paused;
                if (auto cb = onStateChanged) {
                    lock.unlock();
                    cb();
                    lock.lock();
                }
                pauseCv.wait(lock, [this]() {
                    return !pauseRequested.load() || abortRequested.load();
                });
                if (abortRequested.load()) break;
                if (currentRun) currentRun->state = RunState::Running;
            }
        }
        return ErrorInfo::none();
    }

    void finishRun(const std::string &runId, RunState terminal,
                   const RunCounts &counts, const std::string &reason,
                   const ErrorInfo &err, std::uint64_t leaseId,
                   RunStore &store, bool finalizeStoreNonCompleted) {
        if (finalizeStoreNonCompleted) {
            store.finalizeNonCompleted(terminal, counts, reason, err);
        }
        devices.releaseLease(leaseId, SystemState::Idle);
        if (!err.ok()) {
            alarms.raiseAlarm(AlarmSeverity::Error,
                              err.deviceId.empty() ? "ScanExecutor" : err.deviceId,
                              runId, 0, err.nativeCode, err.message);
        }
        alarms.recordAudit(devices.currentRole(), "ScanRun",
                           toString(devices.activePair()), runId, 0,
                           toString(terminal), reason,
                           terminal == RunState::Completed);

        {
            std::lock_guard<std::mutex> lock(mutex);
            if (currentRun && currentRun->runId == runId) {
                currentRun->state = terminal;
                currentRun->counts = counts;
                currentRun->finishedAt = SystemClock::now();
                currentRun->terminationReason = reason;
                currentRun->terminalError = err;
                if (currentRun->runDirectory.empty()) {
                    currentRun->runDirectory = store.currentRunDirectory();
                }
                history.push_back(*currentRun);
                currentRun.reset();
            }
        }
        runCv.notify_all();
        notifyUi();
    }
};

AcquisitionService::AcquisitionService(DeviceManager &devices,
                                       CalibrationCatalog &catalog,
                                       AlarmAuditService &alarms,
                                       std::filesystem::path defaultProjectRoot)
    : impl_(std::make_unique<Impl>(devices, catalog, alarms,
                                   std::move(defaultProjectRoot))) {
    impl_->devices.setEmergencyAbortHook([this](const ErrorInfo &err) {
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->injectedAbortError = err;
            impl_->abortReason = err.message;
        }
        impl_->abortRequested = true;
        impl_->pauseRequested = false;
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
    }
}

PreFlightReport AcquisitionService::validateRecipe(const ScanRecipe &recipe,
                                                   bool forceDiskCheck) const {
    PreFlightReport rep;
    rep.estimatedSamples = calcPlannedSamples(recipe);

    if (impl_->devices.systemState() != SystemState::Idle) {
        rep.blockingReasons.push_back("系统当前非 Idle 空闲状态（可能正在采集、切换或处于 FaultLocked）");
    }
    if (recipe.pair != impl_->devices.activePair()) {
        rep.blockingReasons.push_back("配方目标组合与当前已生效活动组合不一致，请先执行组合切换");
    }
    const bool linePair = isLinePair(recipe.pair);
    const bool lineScan = (recipe.kind == ScanKind::LineDR || recipe.kind == ScanKind::LineCT);
    if (linePair != lineScan) {
        rep.blockingReasons.push_back("扫描流程类型（面阵/线阵）与所选源探组合不匹配");
    }

    const auto gateErr = impl_->devices.evaluateRuntimeSafetyGate();
    if (!gateErr.ok()) {
        rep.blockingReasons.push_back("安全联锁未通过：" + gateErr.message);
    }

    auto *src = impl_->devices.source(pairSource(recipe.pair));
    auto *det = impl_->devices.detector(pairDetector(recipe.pair));
    std::optional<SourceSnapshot> srcSnap;
    std::optional<DetectorSnapshot> detSnap;

    if (src) srcSnap = src->snapshot();
    if (!srcSnap.has_value() || srcSnap->connection != ConnectionState::Connected ||
        srcSnap->quality != DataQuality::Fresh) {
        rep.blockingReasons.push_back("活动射线源未连接或状态质量非 Fresh");
    } else if (srcSnap->isLockingXray) {
        rep.blockingReasons.push_back("活动射线源处于闪络锁定（IsLockingXray）");
    }

    int pxW = 256;
    int pxH = 256;
    if (det) detSnap = det->snapshot();
    if (!detSnap.has_value() || detSnap->connection != ConnectionState::Connected ||
        detSnap->quality != DataQuality::Fresh) {
        rep.blockingReasons.push_back("活动探测器未连接或状态质量非 Fresh");
    } else {
        for (const auto &m : detSnap->capabilities.modes) {
            if (m.modeId == recipe.detectorModeId) {
                pxW = m.width > 0 ? m.width : m.channels;
                pxH = m.height > 0 ? m.height : 1;
                break;
            }
        }
    }
    rep.estimatedBytes =
        rep.estimatedSamples * static_cast<std::uint64_t>(pxW) *
        static_cast<std::uint64_t>(pxH) * sizeof(std::uint16_t);

    if (srcSnap.has_value() && detSnap.has_value()) {
        const auto cs = impl_->devices.collimator()
                            ? impl_->devices.collimator()->snapshot()
                            : CollimatorSnapshot{};
        const auto fs = impl_->devices.filterChanger()
                            ? impl_->devices.filterChanger()->snapshot()
                            : FilterSnapshot{};
        const auto compat = impl_->catalog.verifyCompatibility(
            recipe.pair, srcSnap->identity.serialNumber, detSnap->identity.serialNumber,
            recipe.detectorModeId, srcSnap->actualFocus, fs.actualSlot,
            cs.actualHorizontalMm, cs.actualVerticalMm, recipe.tubeKv);
        if (!compat.ok()) {
            rep.blockingReasons.push_back("几何与校准兼容性阻断：" + compat.message);
        }
    }

    // Motion checks ONLY for recipes that require motion (Section 8.1)
    if (recipe.kind == ScanKind::LineDR || recipe.kind == ScanKind::AreaStepCT ||
        recipe.kind == ScanKind::AreaContinuousCT || recipe.kind == ScanKind::LineCT) {
        auto *mot = impl_->devices.motion();
        std::optional<MotionSnapshot> motSnap;
        if (mot) motSnap = mot->snapshot();
        if (!motSnap.has_value() || motSnap->connection != ConnectionState::Connected) {
            rep.blockingReasons.push_back("运动控制器未连接");
        } else {
            const auto &ms = *motSnap;
            if (recipe.kind == ScanKind::LineDR || recipe.kind == ScanKind::LineCT) {
                for (const auto ax : {AxisId::SZ, AxisId::DZ}) {
                    const auto *st = ms.axis(ax);
                    if (!st || !st->configured || !st->enabled || !st->homed || st->faulted)
                        rep.blockingReasons.push_back(std::string(toString(ax)) +
                                                      " 轴未使能、未回零或存在故障");
                }
            }
            if (recipe.kind != ScanKind::LineDR) {
                const auto *tr = ms.axis(AxisId::TR);
                if (!tr || !tr->configured || !tr->enabled || !tr->homed || tr->faulted) {
                    rep.blockingReasons.push_back("TR 转台轴未使能、未回零或存在故障");
                }
            }
            if (recipe.kind == ScanKind::AreaContinuousCT &&
                !ms.supportsHardwareEncoderTrigger) {
                rep.blockingReasons.push_back("运动控制器不支持连续 CT 所需的硬件编码器比较触发");
            }
        }
    }

    // Disk space check (strict on startRun / explicit validation; cached for UI polling)
    const auto outRoot =
        recipe.projectRoot.empty() ? impl_->defaultRoot : recipe.projectRoot;
    if (outRoot.empty()) {
        rep.blockingReasons.push_back("输出项目目录为空");
    } else {
        constexpr auto kDiskCacheTtl = std::chrono::seconds(5);
        const auto now = SteadyClock::now();
        bool useCache = false;
        bool diskOk = false;
        std::uint64_t availBytes = 0;
        std::string diskErr;
        if (!forceDiskCheck) {
            std::lock_guard<std::mutex> lk(impl_->diskCacheMutex);
            if (impl_->cachedDiskAt != SteadyClock::time_point{} &&
                impl_->cachedDiskRoot == outRoot &&
                (now - impl_->cachedDiskAt) < kDiskCacheTtl) {
                useCache = true;
                diskOk = impl_->cachedDiskWritable;
                availBytes = impl_->cachedDiskAvailable;
                diskErr = impl_->cachedDiskError;
            }
        }
        if (!useCache) {
            std::error_code ec;
            std::filesystem::create_directories(outRoot, ec);
            if (ec) {
                diskOk = false;
                diskErr = ec.message();
            } else {
                diskOk = true;
                const auto sp = std::filesystem::space(outRoot, ec);
                availBytes = ec ? std::numeric_limits<std::uint64_t>::max() : sp.available;
            }
            std::lock_guard<std::mutex> lk(impl_->diskCacheMutex);
            impl_->cachedDiskRoot = outRoot;
            impl_->cachedDiskAt = now;
            impl_->cachedDiskWritable = diskOk;
            impl_->cachedDiskAvailable = availBytes;
            impl_->cachedDiskError = diskErr;
        }
        if (!diskOk) {
            rep.blockingReasons.push_back("输出目录不可创建/不可写：" + diskErr);
        } else if (availBytes < rep.estimatedBytes + 16ULL * 1024ULL * 1024ULL) {
            rep.blockingReasons.push_back("磁盘可用剩余空间低于预计采集数据量及安全余量");
        }
    }

    rep.passed = rep.blockingReasons.empty();
    return rep;
}

CommandResult AcquisitionService::startRun(const ScanRecipe &recipe,
                                           std::string *outRunId) {
    const auto cmdId = impl_->devices.nextCommandId();
    const auto pre = validateRecipe(recipe);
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

    const bool needMotion =
        (recipe.kind != ScanKind::AreaDR && recipe.kind != ScanKind::AreaPreview);
    DeviceLease lease{};
    const auto leaseRes = impl_->devices.acquireLease(
        runId, SystemState::Preparing, true, true, needMotion, &lease);
    if (!leaseRes.ok()) {
        return leaseRes;
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->abortRequested = false;
        impl_->pauseRequested = false;
        impl_->abortReason.clear();
        impl_->injectedAbortError = ErrorInfo::none();

        RunSummary sum;
        sum.runId = runId;
        sum.recipeName = recipe.name;
        sum.pair = recipe.pair;
        sum.kind = recipe.kind;
        sum.state = RunState::Preparing;
        sum.counts.plannedSamples = pre.estimatedSamples;
        sum.startedAt = SystemClock::now();
        impl_->currentRun = sum;
    }
    if (outRunId) *outRunId = runId;

    // Freeze immutable copy of ScanRecipe!
    impl_->worker = std::thread([this, recipe, runId, lease]() {
        impl_->executeRunThread(recipe, runId, lease);
    });
    return CommandResult::accepted(cmdId);
}

RunSummary AcquisitionService::waitForCurrentRun(std::chrono::milliseconds timeout) {
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        impl_->runCv.wait_for(lock, timeout, [this]() {
            return !impl_->currentRun.has_value();
        });
    }
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->history.empty() ? RunSummary{} : impl_->history.back();
}

CommandResult AcquisitionService::requestPause() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->currentRun.has_value()) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "AcquisitionService",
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
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->currentRun.has_value() ||
            impl_->currentRun->state != RunState::Paused) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, "AcquisitionService",
                                "requestResume", "任务未处于已暂停边界"));
        }
    }
    const auto gate = impl_->devices.checkRuntimeSafetyGate();
    if (!gate.ok()) {
        return CommandResult::rejected(gate);
    }
    impl_->pauseRequested = false;
    impl_->pauseCv.notify_all();
    return CommandResult::success();
}

CommandResult AcquisitionService::requestStopOrAbort(const std::string &reason) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->abortReason = reason;
        impl_->injectedAbortError = ErrorInfo::none();
    }
    impl_->abortRequested = true;
    impl_->pauseRequested = false;
    impl_->pauseCv.notify_all();
    return CommandResult::accepted();
}

bool AcquisitionService::isRunningOrPaused() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->currentRun.has_value();
}

std::optional<RunSummary> AcquisitionService::activeRunSummary() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->currentRun;
}

std::vector<RunSummary> AcquisitionService::runHistory() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->history;
}

std::optional<PreviewImagePacket> AcquisitionService::takeLatestPreview() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto out = std::move(impl_->latestPreview);
    impl_->latestPreview.reset();
    return out;
}

void AcquisitionService::setDefaultProjectRoot(std::filesystem::path root) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->defaultRoot = std::move(root);
}

std::filesystem::path AcquisitionService::defaultProjectRoot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->defaultRoot;
}

void AcquisitionService::setRunStoreWriteFailureForTest(bool fail) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->injectDiskFail = fail;
}

void AcquisitionService::setStateChangedCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onStateChanged = std::move(cb);
}

} // namespace ct::acq
