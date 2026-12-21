#include "AcquisitionServiceInternal.h"

namespace ct::acq {

ErrorInfo applyAreaRecipeRoi(ImageFrame &frame, const AreaScanRoi &roi) {
    if (!roi.enabled) return ErrorInfo::none();
    if (!roi.fitsIn(frame.width, frame.height)) {
        return ErrorInfo::make(
            ErrorCategory::InvalidArgument, "D4343", "AreaScanRoi",
            "配方 ROI 超出当前面阵帧尺寸范围");
    }
    if (roi.x == 0 && roi.y == 0 && roi.width == frame.width && roi.height == frame.height) {
        return ErrorInfo::none();
    }
    if (!frame.pixels ||
        frame.pixels->size() <
            static_cast<std::size_t>(frame.width) * static_cast<std::size_t>(frame.height)) {
        return ErrorInfo::make(
            ErrorCategory::Protocol, "D4343", "AreaScanRoi",
            "面阵帧像素缓冲区不完整，无法执行配方 ROI 裁剪");
    }
    auto cropped = std::make_shared<std::vector<std::uint16_t>>(
        static_cast<std::size_t>(roi.width) * static_cast<std::size_t>(roi.height));
    const auto *src = frame.pixels->data();
    auto *dst = cropped->data();
    for (int row = 0; row < roi.height; ++row) {
        std::memcpy(
            dst + static_cast<std::size_t>(row) * static_cast<std::size_t>(roi.width),
            src + static_cast<std::size_t>(roi.y + row) * static_cast<std::size_t>(frame.width) +
                static_cast<std::size_t>(roi.x),
            static_cast<std::size_t>(roi.width) * sizeof(std::uint16_t));
    }
    if (frame.imageMap.valid()) {
        frame.imageMap.x += roi.x;
        frame.imageMap.y += roi.y;
        frame.imageMap.w = roi.width;
        frame.imageMap.h = roi.height;
    } else {
        DetectorImageMap map;
        map.rawW = frame.width;
        map.rawH = frame.height;
        map.turns = 0;
        map.flipX = false;
        map.flipY = false;
        map.x = roi.x;
        map.y = roi.y;
        map.w = roi.width;
        map.h = roi.height;
        frame.imageMap = map;
    }
    frame.width = roi.width;
    frame.height = roi.height;
    frame.strideBytes = static_cast<std::size_t>(roi.width) * sizeof(std::uint16_t);
    frame.pixels = std::move(cropped);
    return ErrorInfo::none();
}

ErrorInfo AcquisitionService::Impl::executePreScanPositioning(
    const ScanRecipe &r, const std::string &runId,
    const DeviceLease &lease, IMotionController *mot) {
    if (!r.prePositioning.enabled || r.prePositioning.axisTargets.empty()) {
        return ErrorInfo::none();
    }
    if (!mot) {
        return ErrorInfo::make(ErrorCategory::NotReady, "MOTION",
                               "PreScanPositioning", "运动控制器不可用，无法执行前置定位");
    }
    for (const auto &target : r.prePositioning.axisTargets) {
        if (abortRequested.load()) return ErrorInfo::none();
        if (const auto leaseErr = devices.verifyLeaseActive(lease, /*requireXRay=*/false);
            !leaseErr.ok()) {
            return abortRequested.load() ? ErrorInfo::none() : leaseErr;
        }
        if (const auto gate = devices.checkRuntimeSafetyGate(); !gate.ok()) {
            return abortRequested.load() ? ErrorInfo::none() : gate;
        }
        if (!std::isfinite(target.targetPos) || !std::isfinite(target.speed) ||
            target.speed < 0.01) {
            return ErrorInfo::make(ErrorCategory::InvalidArgument, toString(target.axis),
                                   "PreScanPositioning", "前置定位目标位置或速度无效");
        }
        const auto motSnap = mot->snapshot();
        const auto *ax = motSnap.axis(target.axis);
        if (!ax || ax->quality != DataQuality::Fresh || !std::isfinite(ax->position)) {
            return ErrorInfo::make(ErrorCategory::NotReady, toString(target.axis),
                                   "PreScanPositioning", "前置定位轴当前位置反馈无效");
        }
        const double delta = std::abs(target.targetPos - ax->position);
        const double budgetMs = 10000.0 + (delta / target.speed) * 1500.0;
        const auto maxBudgetMs = static_cast<double>(std::chrono::milliseconds::max().count() / 2);
        if (!std::isfinite(budgetMs) || budgetMs > maxBudgetMs) {
            return ErrorInfo::make(ErrorCategory::InvalidArgument, toString(target.axis),
                                   "PreScanPositioning", "前置定位预计耗时超出可表示范围");
        }
        CommandRequest mreq{devices.nextCommandId(), toString(target.axis), runId, lease};
        mreq.timeout = std::chrono::milliseconds(static_cast<std::int64_t>(std::ceil(budgetMs)));
        mreq.isCanceled = [this] { return abortRequested.load(); };
        const auto mv = mot->moveAbsolute(target.axis, target.targetPos, target.speed, mreq);
        if (!mv.ok()) {
            if (abortRequested.load() && mv.error.category == ErrorCategory::Canceled) {
                return ErrorInfo::none();
            }
            return mv.error;
        }
    }
    return ErrorInfo::none();
}

void AcquisitionService::Impl::applyAreaDetectorModeAndCorrections(IDetector *det,
                                                DetectorConfigureParams &dcfg) {
    if (!det) return;
    const auto ds = det->snapshot();
    dcfg.enableOffsetCorr = ds.activeConfig.enableOffsetCorr;
    dcfg.enableGainCorr = ds.activeConfig.enableGainCorr;
    dcfg.enableDefectCorr = ds.activeConfig.enableDefectCorr;
    for (const auto &m : ds.capabilities.modes) {
        if (m.modeId == dcfg.modeId) {
            if (m.maxRateHz > 0.0 && dcfg.rateHz > m.maxRateHz) {
                dcfg.rateHz = m.maxRateHz;
            }
            if (m.minRateHz > 0.0 && dcfg.rateHz < m.minRateHz) {
                dcfg.rateHz = m.minRateHz;
            }
            break;
        }
    }
}

int AcquisitionService::Impl::computeAreaPollTimeoutMs(double rateHz) {
    return std::max<int>(
        5000, static_cast<int>(std::ceil(3000.0 / std::max(0.1, rateHz))) + 2000);
}

std::optional<ImageFrame> AcquisitionService::Impl::pollFrameInterruptible(IDetector *det, int totalTimeoutMs) const {
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(std::max(50, totalTimeoutMs));
    while (!abortRequested.load()) {
        const auto now = SteadyClock::now();
        if (now >= deadline) break;
        const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const auto sliceMs = std::max<long long>(10, std::min<long long>(remMs, 50));
        auto f = det->pollFrame(std::chrono::milliseconds(sliceMs));
        const auto feedback = det->snapshot();
        if (!feedback.lastError.ok() && !feedback.acquiring) return std::nullopt;
        if (f.has_value()) return f;
    }
    return std::nullopt;
}

// -----------------------------------------------------------------------
// 8.2: Area DR & Preview
// -----------------------------------------------------------------------
ErrorInfo AcquisitionService::Impl::runAreaDr(const ScanRecipe &r, const std::string &runId,
                    const DeviceLease &lease, IXRaySource *src,
                    IDetector *det, QueuedStore &store, bool persistFormal,
                    RunCounts &counts) {
    const std::uint32_t avgN =
        (r.kind == ScanKind::AreaDR) ? std::max<std::uint32_t>(1, r.averageFrames) : 1u;
    const std::uint64_t totalToGrab = counts.plannedSamples;
    const auto modeSnapshot=det->snapshot();
    double pitchX=0.139,pitchY=0.139;
    for (const auto &mode:modeSnapshot.capabilities.modes)
        if (mode.modeId==modeSnapshot.selectedModeId) {
            pitchX*=mode.binX;pitchY*=mode.binY;
        }
    DetectorConfigureParams dcfg;
    dcfg.modeId = r.detectorModeId;
    dcfg.trigger = TriggerMode::FreeRunning;
    dcfg.rateHz = r.rateHz;
    dcfg.areaReceiveQueue = true;
    applyAreaDetectorModeAndCorrections(det, dcfg);
    dcfg.targetCount = totalToGrab;
    dcfg.policy = (r.kind == ScanKind::AreaPreview && !persistFormal)
                      ? QueuePolicy::LatestPreview
                      : QueuePolicy::Lossless;

    CommandRequest req{devices.nextCommandId(), "D4343", runId, lease};
    if (const auto cr = det->configure(dcfg, req); !cr.ok()) return cr.error;
    if (const auto pr = det->prepare(req); !pr.ok()) return pr.error;

    CommandRequest sreq{devices.nextCommandId(),
                        toString(pairSource(r.pair)), runId, lease};
    if (const auto onErr = requestBeamOnGuarded(src, lease, sreq); !onErr.ok()) return onErr;
    if (abortRequested.load()) return ErrorInfo::none();
    if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

    const auto epoch = devices.allocateNextAcquisitionEpoch();
    if (abortRequested.load()) return ErrorInfo::none();
    if (const auto sr = det->start(epoch, req); !sr.ok()) return sr.error;
    if (!totalToGrab && !persistFormal)
        writer.bindRecording([this, det, epoch](bool enable) {
            if (enable && abortRequested.load()) return std::uint64_t{0};
            return det->setLiveRecording(epoch, enable);
        });

    std::vector<std::uint64_t> accum;
    int imgW = 0;
    int imgH = 0;

    // R04: Persist EVERY raw frame in AreaDR (plannedSamples = frameCount * averageFrames),
    // preserving hardware sequence, while also generating the averaged-dr derived artifact.
    for (std::uint64_t i = 0; (!persistFormal && totalToGrab == 0) || i < totalToGrab; ++i) {
        if (abortRequested.load()) break;
        if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

        const int pollMs = computeAreaPollTimeoutMs(dcfg.rateHz);
        auto f = pollFrameInterruptible(det, pollMs);
        if (!f.has_value()) {
            if (abortRequested.load()) break;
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
        if (const auto roiErr = applyAreaRecipeRoi(*f, r.areaRoi); !roiErr.ok()) {
            return roiErr;
        }
        const auto ss = src->snapshot();
        f->context.actualKv = ss.actualKv;
        f->context.actualMicroAmp = ss.actualMicroAmp;
        f->context.xrayReadyThroughout = ss.xrayReady;
        f->context.focalSpot = ss.actualFocus;
        f->association.kind = AssociationKind::StaticPosition;
        f->association.trusted = true;

        if (!store.queued && avgN > 1 && f->pixels) {
            imgW = f->width;
            imgH = f->height;
            if (accum.empty()) accum.assign(f->pixels->size(), 0ULL);
            for (std::size_t p = 0; p < f->pixels->size() && p < accum.size(); ++p) {
                accum[p] += (*f->pixels)[p];
            }
        }

        if (!f->identity.deviceHardwareSequence.has_value() &&
            f->identity.sequence != 0) {
            f->identity.deviceHardwareSequence = f->identity.sequence;
        }
        ++counts.receivedSamples;
        if (persistFormal) {
            f->identity.sequence = counts.receivedSamples;
            if (const auto we = store.appendFrame(*f); !we.ok()) return we;
            if(counts.receivedSamples<counts.plannedSamples){
                if(auto e=store.continuousGate();!e.ok())return e;
            }
            counts.persistedSamples = store.committedSampleCount();
        }

        {
            std::lock_guard<std::mutex> lock(mutex);
            if (currentRun) currentRun->counts = counts;
        }
        if (!totalToGrab && !persistFormal && !abortRequested.load()) {
            const auto previous = writer.status();
            writer.feed({runId,r.pair,r.kind,epoch,f->identity.deviceHardwareSequence.value_or(f->identity.sequence),
                f->width,f->height,f->validBits,0.0,true,"",f->pixels,f->imageMap},
                f->imageMap.turns%2?pitchY:pitchX, f->imageMap.turns%2?pitchX:pitchY,
                f->recordingOverflowAfter);
            const auto recorded = writer.status();
            if (previous.recording && !recorded.recording && !recorded.error.isEmpty())
                alarms.raiseAlarm(AlarmSeverity::Warning, "D4343", runId, 0, 0,
                                  recorded.error.toStdString());
        }
        pushPreview({runId, r.pair, r.kind, epoch, counts.receivedSamples,
                     f->width, f->height, f->validBits,
                     0.0, true, "面阵 DR 实时预览", f->pixels, f->imageMap, f->previewSource});
        notifyUi();
    }

    if (!abortRequested.load() && persistFormal && avgN > 1 && !accum.empty() &&
        counts.receivedSamples > 0) {
        const std::uint64_t denom = counts.receivedSamples;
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
        if (const auto ce = store.flushAndCommitChunk(); !ce.ok()) return ce;
        counts.persistedSamples = store.committedSampleCount();
    }
    return ErrorInfo::none();
}

// -----------------------------------------------------------------------
// 8.3: Line DR (SZ/DZ Coordinated Scan)
// -----------------------------------------------------------------------
ErrorInfo AcquisitionService::Impl::runLineDr(const ScanRecipe &r, const std::string &runId,
                    const DeviceLease &lease, IXRaySource *src,
                    IDetector *det, IMotionController *mot,
                    QueuedStore &store, RunCounts &counts) {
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
    if (const auto onErr = requestBeamOnGuarded(src, lease, sreq); !onErr.ok()) return onErr;
    if (abortRequested.load()) return ErrorInfo::none();
    if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

    const auto epoch = devices.allocateNextAcquisitionEpoch();
    if (abortRequested.load()) return ErrorInfo::none();
    if (const auto sr = det->start(epoch, dreq); !sr.ok()) return sr.error;

    // P1-12: Run motion trajectory concurrently while draining LineBlocks & persisting!
    std::mutex trigErrMutex;
    ErrorInfo trigForwardErr;
    std::atomic<bool> motionDone{false};
    auto motionFut = std::async(std::launch::async, [&]() -> CommandResult {
        const auto res = mot->startSzDzTrajectory(
            [&](std::uint64_t trigId, double angleDeg, double szMm, double dzMm) {
                if (abortRequested.load()) {
                    (void)mot->stopAll(false);
                    return;
                }
                if (const auto g = verifyLiveXRayGate(src, /*triggerEmergencyOnFail=*/false); !g.ok()) {
                    {
                        std::lock_guard<std::mutex> lk(trigErrMutex);
                        if (trigForwardErr.ok()) trigForwardErr = g;
                    }
                    (void)mot->stopAll(false);
                    return;
                }
                const auto tr = det->onHardwareTrigger(trigId, angleDeg, szMm, dzMm);
                if (!tr.ok()) {
                    {
                        std::lock_guard<std::mutex> lk(trigErrMutex);
                        if (trigForwardErr.ok()) trigForwardErr = tr.error;
                    }
                    (void)mot->stopAll(false);
                }
            },
            mreq);
        motionDone.store(true);
        return res;
    });

    // Drain all LineBlocks concurrently, verifying strict per-line continuity!
    std::uint64_t expectedLineSeq = 1;
    int channels = 0;
    int detRows = 1;
    std::vector<std::uint16_t> stitched;
    ErrorInfo drainErr;
    int idlePollsAfterMotion = 0;

    while (counts.receivedSamples < counts.plannedSamples) {
        if (abortRequested.load()) {
            (void)mot->stopAll(false);
            break;
        }
        auto blk = det->pollLineBlock(std::chrono::milliseconds(50));
        if (!blk.has_value()) {
            if (motionDone.load()) {
                if (++idlePollsAfterMotion >= 10) break;
            }
            continue;
        }
        idlePollsAfterMotion = 0;
        if (blk->identity.acquisitionEpoch != epoch) continue;

        if (!blk->pixels || blk->channels <= 0 || blk->detectorRows <= 0 ||
            blk->lineCount <= 0 ||
            blk->perLineAssociation.size() !=
                static_cast<std::size_t>(blk->lineCount) ||
            blk->pixels->size() <
                static_cast<std::size_t>(blk->lineCount) *
                    static_cast<std::size_t>(blk->channels) *
                    static_cast<std::size_t>(blk->detectorRows)) {
            drainErr = ErrorInfo::make(
                ErrorCategory::Protocol, "DLINE", "LineBlockShape",
                "线阵数据块尺寸或元信息不完整，拒绝写入（P1-12）");
            (void)mot->stopAll(false);
            break;
        }

        channels = blk->channels;
        detRows = blk->detectorRows;
        for (int li = 0; li < blk->lineCount; ++li) {
            const auto &meta = blk->perLineAssociation[static_cast<std::size_t>(li)];
            if (meta.lineSequence != expectedLineSeq || !meta.actualSzMm.has_value()) {
                drainErr = ErrorInfo::make(
                    ErrorCategory::HardwareFault, "DLINE", "LineContinuity",
                    "检测到线阵缺线、重复序号或位置关联缺失，禁止静默插值补线（T13/T17）",
                    513, false);
                break;
            }
            ++expectedLineSeq;
            const auto *linePtr =
                blk->pixels->data() +
                static_cast<std::size_t>(li) *
                    static_cast<std::size_t>(channels) *
                    static_cast<std::size_t>(detRows);
            // First row used for primary 2D stitched preview; raw block preserves all rows!
            stitched.insert(stitched.end(), linePtr, linePtr + channels);
        }
        if (!drainErr.ok()) {
            (void)mot->stopAll(false);
            break;
        }

        counts.receivedSamples += static_cast<std::uint64_t>(blk->lineCount);
        auto we=store.appendLineBlock(*blk);
        if(we.ok() && counts.receivedSamples<counts.plannedSamples)we=store.continuousGate();
        if(!we.ok()){
            drainErr = we;
            (void)mot->stopAll(false);
            break;
        }
        counts.persistedSamples = store.committedSampleCount();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (currentRun) currentRun->counts = counts;
        }
    }

    const auto trajRes = motionFut.get();
    counts.hardwareTriggers = mot->snapshot().emittedTriggerCount;
    if (!drainErr.ok()) return drainErr;
    {
        std::lock_guard<std::mutex> lk(trigErrMutex);
        if (!trigForwardErr.ok()) return trigForwardErr;
    }
    if (abortRequested.load()) return ErrorInfo::none();
    if (!trajRes.ok()) return trajRes.error;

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
    if (const auto ce = store.flushAndCommitChunk(); !ce.ok()) return ce;
    counts.persistedSamples = store.committedSampleCount();
    return ErrorInfo::none();
}

// -----------------------------------------------------------------------
CommandResult AcquisitionService::Impl::indexTable(IMotionController *mot,const ScanRecipe &r,double requested,
                         std::optional<double> previous,CommandRequest req) {
    const auto snapshot=mot->snapshot();
    const auto *axis=snapshot.axis(AxisId::TR);
    const double speed=std::min({40.0,r.continuousAngularVelDegPerSec,mot->axisConfig(AxisId::TR).maxVelocity});
    if(!axis || axis->quality!=DataQuality::Fresh || !std::isfinite(requested) ||
       !std::isfinite(speed) || speed<0.01 || snapshot.szDzCoupled || snapshot.szDzCouplingOwned)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::NotReady,"TR","index","转台反馈或速度异常，或同步未解除"));
    // Align to the nearest start. Subsequent steps follow the signed recipe,
    // correcting encoder error without introducing an extra turn near zero.
    double delta=std::remainder(requested-axis->position,360.0);
    if(previous) {
        double travel=requested-*previous;
        if(!r.explicitAnglesDeg.empty()) {
            travel=std::fmod(travel,360.0);
            if(travel*r.rotationDirection<0) travel+=r.rotationDirection<0?-360:360;
        }
        delta=travel+std::remainder(*previous-axis->position,360.0);
    }
    if(!std::isfinite(delta) || std::abs(delta)>720)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument,"TR","index","转台步距无效"));
    if(abortRequested.load()) return CommandResult::canceled("TR","index",req.commandId);
    req.timeout=std::chrono::milliseconds(static_cast<qint64>(10000+std::abs(delta)/speed*1500));
    req.isCanceled=[this]{return abortRequested.load();};
    if(std::abs(delta)<1e-7) return CommandResult::success(req.commandId);
    return mot->moveRelative(AxisId::TR,delta,speed,req);
}

// 8.4: Area Step-and-Shoot CT (with discardFrames & safe boundary Pause/Resume)
// -----------------------------------------------------------------------
ErrorInfo AcquisitionService::Impl::runAreaStepCt(const ScanRecipe &r, const std::string &runId,
                        const DeviceLease &lease, IXRaySource *src,
                        IDetector *det, IMotionController *mot,
                        QueuedStore &store, RunCounts &counts) {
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
    dcfg.areaReceiveQueue = true;
    applyAreaDetectorModeAndCorrections(det, dcfg);
    dcfg.targetCount = perStepGrab;
    dcfg.policy = QueuePolicy::Lossless;

    CommandRequest dreq{devices.nextCommandId(), "D4343", runId, lease};
    CommandRequest mreq{devices.nextCommandId(), "TR", runId, lease};
    CommandRequest sreq{devices.nextCommandId(),
                        toString(pairSource(r.pair)), runId, lease};

    // Configure detector once before the step-CT projection loop to avoid redundant
    // SDK mode switches and template reloads on every projection.
    if (const auto cr = det->configure(dcfg, dreq); !cr.ok()) return cr.error;

    if (r.keepXRayOnBetweenSteps) {
        if (const auto onErr = requestBeamOnGuarded(src, lease, sreq); !onErr.ok()) return onErr;
        if (abortRequested.load()) return ErrorInfo::none();
    }

    for (std::size_t idx = 0; idx < angles.size(); ++idx) {
        if (abortRequested.load()) break;

        // Move TR to target angle & wait exact recipe settleTimeMs (interruptible by abort)
        if (const auto mv = indexTable(mot,r,angles[idx],idx?std::optional<double>(angles[idx-1]):std::nullopt,mreq);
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
            if (const auto onErr = requestBeamOnGuarded(src, lease, sreq); !onErr.ok()) return onErr;
            if (abortRequested.load()) return ErrorInfo::none();
        }
        if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

        if (const auto pr = det->prepare(dreq); !pr.ok()) return pr.error;
        const auto epoch = devices.allocateNextAcquisitionEpoch();
        if (abortRequested.load()) return ErrorInfo::none();
        if (const auto sr = det->start(epoch, dreq); !sr.ok()) return sr.error;

        // Discard lag dummy frames first (Section 8.4)
        const int stepPollMs = computeAreaPollTimeoutMs(dcfg.rateHz);
        for (std::uint32_t d = 0; d < r.discardFrames; ++d) {
            if (abortRequested.load()) break;
            if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;
            auto dummy = pollFrameInterruptible(det, stepPollMs);
            if (!dummy.has_value()) {
                if (abortRequested.load()) break;
                const auto ds = det->snapshot();
                return ds.lastError.ok()
                           ? ErrorInfo::make(ErrorCategory::Transport, "D4343",
                                             "discardFrames", "步进 CT 残影丢弃帧超时")
                           : ds.lastError;
            }
            if (dummy->identity.acquisitionEpoch != epoch) {
                return ErrorInfo::make(ErrorCategory::Protocol, "D4343",
                                       "EpochCheck", "步进 CT 残影丢弃阶段检测到非当前代次帧");
            }
        }
        if (abortRequested.load()) break;

        for (std::uint32_t fIdx = 0; fIdx < framesPerProj; ++fIdx) {
            if (abortRequested.load()) break;
            if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;
            auto frame = pollFrameInterruptible(det, stepPollMs);
            if (!frame.has_value()) {
                if (abortRequested.load()) break;
                const auto ds = det->snapshot();
                return ds.lastError.ok()
                           ? ErrorInfo::make(ErrorCategory::Transport, "D4343",
                                             "pollFrame", "步进 CT 投影帧超时")
                           : ds.lastError;
            }
            if (frame->identity.acquisitionEpoch != epoch) {
                return ErrorInfo::make(ErrorCategory::Protocol, "D4343",
                                       "EpochCheck", "步进 CT 检测到非当前代次帧混入");
            }
            if (const auto roiErr = applyAreaRecipeRoi(*frame, r.areaRoi); !roiErr.ok()) {
                return roiErr;
            }
            const auto ss = src->snapshot();
            if (!frame->identity.deviceHardwareSequence.has_value() &&
                frame->identity.sequence != 0) {
                frame->identity.deviceHardwareSequence = frame->identity.sequence;
            }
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
                         actualAngle, true, "面阵步进 CT 投影", frame->pixels, frame->imageMap, frame->previewSource});
        }
        if (abortRequested.load()) break; // Use the coordinated parallel stop on abort.
        if (const auto stopped = det->stop(devices.nextCommandId()); !stopped.ok())
            return stopped.error;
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
        if (idx + 1 < angles.size() && store.needsPause()) {
            resumeBytes=store.previousBytes;cachePaused=true;pauseRequested=true;
            alarms.raiseAlarm(AlarmSeverity::Warning,"Capture",runId,0,0,"缓存即将耗尽，降至 70% 后可手动继续");
        }
        if (pauseRequested.load() && idx + 1 < angles.size()) {
            if (const auto off = src->requestXRayOff(devices.nextCommandId()); !off.ok())
                return off.error;
            if (const auto st = mot->stopAll(false); !st.ok()) return st.error;
            if(!src->snapshot().confirmedXRayOff() || !mot->snapshot().allAxesStopped())
                return ErrorInfo::make(ErrorCategory::Interlock,"Capture","pause","暂停时未能确认关束及停轴");
            if (const auto evErr = store.recordEvent(
                    "RunPaused",
                    "Paused safely after projection " + std::to_string(idx + 1));
                !evErr.ok()) {
                return evErr;
            }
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
            // Re-verify active lease, switch generation & pre-flight safety before resuming!
            if (const auto leaseErr = devices.verifyLeaseActive(lease, /*requireXRay=*/true); !leaseErr.ok()) {
                return abortRequested.load() ? ErrorInfo::none() : leaseErr;
            }
            if (const auto g = devices.checkRuntimeSafetyGate(); !g.ok()) {
                return abortRequested.load() ? ErrorInfo::none() : g;
            }
            if (const auto evErr = store.recordEvent(
                    "RunResumed", "Re-verified hardware & safety on resume");
                !evErr.ok()) {
                return evErr;
            }
            if (r.keepXRayOnBetweenSteps) {
                if (const auto onErr = requestBeamOnGuarded(src, lease, sreq); !onErr.ok()) return onErr;
                if (abortRequested.load()) return ErrorInfo::none();
            }
        }
    }
    return store.flushAndCommitChunk();
}

// -----------------------------------------------------------------------
// 8.5: Area Continuous Fly-Scan CT (Hardware Encoder Trigger)
// -----------------------------------------------------------------------
ErrorInfo AcquisitionService::Impl::runAreaContinuousCt(const ScanRecipe &r, const std::string &runId,
                              const DeviceLease &lease, IXRaySource *src,
                              IDetector *det, IMotionController *mot,
                              QueuedStore &store, RunCounts &counts) {
    const std::uint32_t nProj = std::max<std::uint32_t>(1, r.projectionCount);
    TrContinuousTriggerPlan plan;
    plan.startAngleDeg = r.startAngleDeg - r.rotationDirection*2.0;
    plan.validStartAngleDeg = r.startAngleDeg;
    plan.validEndAngleDeg = r.startAngleDeg + r.rotationDirection*r.scanSpanDeg;
    plan.stopAngleDeg = plan.validEndAngleDeg + r.rotationDirection*2.0;
    plan.projectionCount = nProj;
    plan.angularVelocityDegPerSec =
        std::min({40.0,r.continuousAngularVelDegPerSec,mot->axisConfig(AxisId::TR).maxVelocity});

    CommandRequest mreq{devices.nextCommandId(), "TR", runId, lease};
    if (const auto pr = mot->prepareTrContinuousScan(plan, mreq); !pr.ok())
        return pr.error;

    DetectorConfigureParams dcfg;
    dcfg.modeId = r.detectorModeId;
    dcfg.trigger = TriggerMode::ExternalHardware;
    dcfg.rateHz = r.rateHz;
    dcfg.areaReceiveQueue = true;
    applyAreaDetectorModeAndCorrections(det, dcfg);
    dcfg.targetCount = nProj;
    dcfg.policy = QueuePolicy::Lossless;

    CommandRequest dreq{devices.nextCommandId(), "D4343", runId, lease};
    if (const auto cr = det->configure(dcfg, dreq); !cr.ok()) return cr.error;
    if (const auto pr = det->prepare(dreq); !pr.ok()) return pr.error;

    CommandRequest sreq{devices.nextCommandId(),
                        toString(pairSource(r.pair)), runId, lease};
    if (const auto onErr = requestBeamOnGuarded(src, lease, sreq); !onErr.ok()) return onErr;
    if (abortRequested.load()) return ErrorInfo::none();
    if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

    const auto epoch = devices.allocateNextAcquisitionEpoch();
    if (abortRequested.load()) return ErrorInfo::none();
    if (const auto sr = det->start(epoch, dreq); !sr.ok()) return sr.error;

    // P1-12: Run continuous rotation concurrently with lossless frame draining & disk writes!
    std::mutex trigErrMutex;
    ErrorInfo trigErr;
    std::atomic<bool> motionDone{false};
    auto motionFut = std::async(std::launch::async, [&]() -> CommandResult {
        const auto res = mot->startTrContinuousScan(
            [&](std::uint64_t trigId, double angleDeg, double szMm, double dzMm) {
                if (abortRequested.load()) {
                    (void)mot->stopAll(false);
                    return;
                }
                if (const auto g = verifyLiveXRayGate(src, /*triggerEmergencyOnFail=*/false); !g.ok()) {
                    {
                        std::lock_guard<std::mutex> lk(trigErrMutex);
                        if (trigErr.ok()) trigErr = g;
                    }
                    (void)mot->stopAll(false);
                    return;
                }
                const auto tr = det->onHardwareTrigger(trigId, angleDeg, szMm, dzMm);
                if (!tr.ok()) {
                    {
                        std::lock_guard<std::mutex> lk(trigErrMutex);
                        if (trigErr.ok()) trigErr = tr.error;
                    }
                    (void)mot->stopAll(false);
                }
            },
            mreq);
        motionDone.store(true);
        return res;
    });

    const double blurDeg = plan.angularVelocityDegPerSec / std::max(0.1, dcfg.rateHz);
    const int maxIdlePollsAfterMotion =
        std::max(10, computeAreaPollTimeoutMs(dcfg.rateHz) / 50);
    ErrorInfo drainErr;
    int idlePollsAfterMotion = 0;
    while (counts.receivedSamples < counts.plannedSamples) {
        if (abortRequested.load()) {
            (void)mot->stopAll(false);
            break;
        }
        auto frame = det->pollFrame(std::chrono::milliseconds(50));
        if (!frame.has_value()) {
            if (motionDone.load()) {
                if (++idlePollsAfterMotion >= maxIdlePollsAfterMotion) break;
            }
            continue;
        }
        idlePollsAfterMotion = 0;
        if (frame->identity.acquisitionEpoch != epoch) continue;
        if (const auto roiErr = applyAreaRecipeRoi(*frame, r.areaRoi); !roiErr.ok()) {
            drainErr = roiErr;
            (void)mot->stopAll(false);
            break;
        }
        if (!frame->association.trusted || !frame->association.actualAngleDeg.has_value()) {
            drainErr = ErrorInfo::make(
                ErrorCategory::Protocol, "D4343", "AngleAssociation",
                "连续 CT 投影缺少可信实测触发角度关联（Section 6.3/8.5）");
            (void)mot->stopAll(false);
            break;
        }
        const auto ss = src->snapshot();
        if (!frame->identity.deviceHardwareSequence.has_value() &&
            frame->identity.sequence != 0) {
            frame->identity.deviceHardwareSequence = frame->identity.sequence;
        }
        frame->identity.sequence = counts.receivedSamples + 1;
        frame->context.actualKv = ss.actualKv;
        frame->context.actualMicroAmp = ss.actualMicroAmp;
        frame->association.exposureAngleSpanDeg = blurDeg;

        ++counts.receivedSamples;
        auto we=store.appendFrame(*frame);
        if(we.ok() && counts.receivedSamples<counts.plannedSamples)we=store.continuousGate();
        if(!we.ok()){
            drainErr = we;
            (void)mot->stopAll(false);
            break;
        }

        if (counts.receivedSamples == counts.plannedSamples ||
            counts.receivedSamples % 4 == 0) {
            pushPreview({runId, r.pair, r.kind, epoch, counts.receivedSamples,
                         frame->width, frame->height, frame->validBits,
                         *frame->association.actualAngleDeg, true,
                         "连续旋转 CT 投影", frame->pixels, frame->imageMap, frame->previewSource});
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (currentRun) currentRun->counts = counts;
            }
            notifyUi();
        }
    }

    const auto scanRes = motionFut.get();
    counts.hardwareTriggers = mot->snapshot().emittedTriggerCount;
    if (!drainErr.ok()) return drainErr;
    {
        std::lock_guard<std::mutex> lk(trigErrMutex);
        if (!trigErr.ok()) return trigErr;
    }
    if (abortRequested.load()) return ErrorInfo::none();
    if (!scanRes.ok()) return scanRes.error;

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
ErrorInfo AcquisitionService::Impl::runLineCt(const ScanRecipe &r, const std::string &runId,
                    const DeviceLease &lease, IXRaySource *src,
                    IDetector *det, IMotionController *mot,
                    QueuedStore &store, RunCounts &counts) {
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
        if (const auto evErr = store.recordEvent(
                "SliceMoveVerifiedXRayOff",
                "slice=" + std::to_string(sIdx) +
                    ", targetZ=" + std::to_string(slices[sIdx]) +
                    ", xrayActualOn=false");
            !evErr.ok()) {
            return evErr;
        }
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
        if (const auto pr = det->prepare(dreq); !pr.ok()) return pr.error;

        if (const auto onErr = requestBeamOnGuarded(src, lease, sreq); !onErr.ok()) return onErr;
        if (abortRequested.load()) return ErrorInfo::none();
        if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;

        const auto epoch = devices.allocateNextAcquisitionEpoch();
        if (abortRequested.load()) return ErrorInfo::none();
        if (const auto sr = det->start(epoch, dreq); !sr.ok()) return sr.error;

        int channels = 0;
        std::vector<std::uint16_t> sinogramPixels;
        std::uint64_t sliceReceived = 0;
        std::uint64_t expectedSeq = 1;
        const std::uint64_t sliceTarget =
            static_cast<std::uint64_t>(nAngles) * static_cast<std::uint64_t>(linesPerAng);

        auto drainBlock = [&](std::chrono::milliseconds waitMs, bool *gotAny) -> ErrorInfo {
            auto blk = det->pollLineBlock(waitMs);
            if (!blk.has_value()) {
                if (gotAny) *gotAny = false;
                return ErrorInfo::none();
            }
            if (gotAny) *gotAny = true;
            if (blk->identity.acquisitionEpoch != epoch) return ErrorInfo::none();
            if (!blk->pixels || blk->channels <= 0 || blk->detectorRows <= 0 ||
                blk->lineCount <= 0 ||
                blk->perLineAssociation.size() !=
                    static_cast<std::size_t>(blk->lineCount) ||
                blk->pixels->size() <
                    static_cast<std::size_t>(blk->lineCount) *
                        static_cast<std::size_t>(blk->channels) *
                        static_cast<std::size_t>(blk->detectorRows)) {
                return ErrorInfo::make(
                    ErrorCategory::Protocol, "DLINE", "LineBlockShape",
                    "线阵 CT 数据块尺寸或元信息不完整，拒绝写入（P1-12）");
            }
            channels = blk->channels;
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
            return store.appendLineBlock(*blk);
        };

        for (std::uint32_t aIdx = 0; aIdx < nAngles; ++aIdx) {
            if (abortRequested.load()) break;
            const double targetAng =
                r.startAngleDeg + r.rotationDirection*(static_cast<double>(aIdx) * r.scanSpanDeg / nAngles);
            if (const auto mvTr = indexTable(mot,r,targetAng,aIdx?std::optional<double>(targetAng-r.rotationDirection*r.scanSpanDeg/nAngles):std::nullopt,mreq);
                !mvTr.ok())
                return mvTr.error;

            const auto ms = mot->snapshot();
            const auto *trAx = ms.axis(AxisId::TR);
            const auto *szAx = ms.axis(AxisId::SZ);
            const auto *dzAx = ms.axis(AxisId::DZ);
            if (ms.quality != DataQuality::Fresh || !trAx || !szAx || !dzAx) {
                return ErrorInfo::make(
                    ErrorCategory::NotReady, "MOTION", "LineCtAxisCheck",
                    "线阵 CT 无法获取新鲜的 TR/SZ/DZ 实测轴坐标，拒绝采集（P1-12）");
            }
            const double actualAng = trAx->position;
            const double actualSz = szAx->position;
            const double actualDz = dzAx->position;

            for (std::uint32_t l = 0; l < linesPerAng; ++l) {
                if (abortRequested.load()) break;
                if (const auto g = verifyLiveXRayGate(src); !g.ok()) return g;
                const auto tr = det->onHardwareTrigger(++globalTrigId, actualAng,
                                                       actualSz, actualDz);
                if (!tr.ok()) return tr.error;
            }

            // Incrementally drain ready line blocks to avoid unbounded queue buildup
            bool got = false;
            do {
                if (const auto de = drainBlock(std::chrono::milliseconds(0), &got);
                    !de.ok()) {
                    return de;
                }
            } while (got && sliceReceived < sliceTarget);
        }
        counts.hardwareTriggers = globalTrigId;

        while (!abortRequested.load() && sliceReceived < sliceTarget) {
            bool got = false;
            if (const auto de = drainBlock(std::chrono::milliseconds(500), &got);
                !de.ok()) {
                return de;
            }
            if (!got) break;
        }
        if (abortRequested.load()) break;
        if (const auto stopped = det->stop(devices.nextCommandId()); !stopped.ok())
            return stopped.error;
        if (const auto off = src->requestXRayOff(devices.nextCommandId()); !off.ok())
            return off.error;

        if (abortRequested.load()) break;

        if (sliceReceived != sliceTarget) {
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
        if (sIdx + 1 < slices.size() && store.needsPause()) {
            resumeBytes=store.previousBytes;cachePaused=true;pauseRequested=true;
            alarms.raiseAlarm(AlarmSeverity::Warning,"Capture",runId,0,0,"缓存即将耗尽，降至 70% 后可手动继续");
        }
        if (pauseRequested.load() && sIdx + 1 < slices.size()) {
            if(!src->snapshot().confirmedXRayOff() || !mot->snapshot().allAxesStopped())
                return ErrorInfo::make(ErrorCategory::Interlock,"Capture","pause","暂停时未能确认关束及停轴");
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
            lock.unlock();
            if (const auto leaseErr = devices.verifyLeaseActive(lease, /*requireXRay=*/true); !leaseErr.ok()) {
                return abortRequested.load() ? ErrorInfo::none() : leaseErr;
            }
            if (const auto gate = devices.checkRuntimeSafetyGate(); !gate.ok()) {
                return abortRequested.load() ? ErrorInfo::none() : gate;
            }
        }
    }
    return ErrorInfo::none();
}

} // namespace ct::acq
