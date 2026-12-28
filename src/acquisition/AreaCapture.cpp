#include "AcquisitionServiceInternal.h"

namespace ct::acq {
namespace {
ErrorInfo captureError(const char *reason) {
    return ErrorInfo::make(ErrorCategory::Protocol,"D4343","AreaCapture",reason);
}
}

ErrorInfo AcquisitionService::Impl::readAreaFrame(IDetector *det, int mode, std::uint64_t epoch,
    std::chrono::milliseconds slice, std::optional<ImageFrame> &frame) {
    frame = det->pollFrame(slice);
    if (frame) frame->timing.dequeueMonotonic = SteadyClock::now();
    const auto ds = det->snapshot();
    if (!ds.lastError.ok()) return ds.lastError;
    if (ds.connection != ConnectionState::Connected || ds.quality != DataQuality::Fresh || ds.selectedModeId != mode ||
        ds.acquisitionEpoch != epoch || (frame && frame->identity.acquisitionEpoch != epoch))
        return captureError("Detector disconnected or changed mode or epoch.");
    return {};
}

ErrorInfo AcquisitionService::Impl::prepareAreaDetector(
    const ScanRecipe &r, IDetector *det, const CommandRequest &req, DetectorConfigureParams &cfg) {
    cfg.modeId = r.detectorModeId;
    cfg.rateHz = r.rateHz;
    cfg.areaReceiveQueue = true;
    const bool step = r.kind == ScanKind::AreaStepCT;
    cfg.trigger = step || r.freeRunningTiming ? TriggerMode::FreeRunning : TriggerMode::ExternalHardware;
    cfg.policy = QueuePolicy::Lossless;
    const bool preRoll=r.freeRunningTiming && !det->snapshot().identity.simulated;
    cfg.targetCount = step || preRoll ? 0u : std::max(1u,r.projectionCount);
    applyAreaDetectorModeAndCorrections(det,cfg);
    if (r.freeRunningTiming && cfg.rateHz != r.rateHz)
        return captureError("The active mode cannot supply this frame rate.");
    if (const auto c = det->configure(cfg,req); !c.ok()) return c.error;
    if (const auto c = det->prepare(req); !c.ok()) return c.error;
    return {};
}

// Selection owns pose evidence. Keep the physical sequence and assign a
// separate dense sample sequence only to frames selected for storage.
ErrorInfo AcquisitionService::Impl::persistAreaProjection(
    const ScanRecipe &r, const std::string &runId, ImageFrame &f, const SourceSnapshot &source,
    QueuedStore &store, RunCounts &counts) {
    if (!f.association.actualAngleDeg) return captureError("Projection angle is missing.");
    if (!f.identity.deviceHardwareSequence && f.identity.sequence)
        f.identity.deviceHardwareSequence = f.identity.sequence;
    const bool step = r.kind == ScanKind::AreaStepCT;
    f.identity.sequence = counts.receivedSamples + 1;
    f.context.xrayReadyThroughout = source.xrayReady;
    f.context.actualKv = source.actualKv;
    f.context.actualMicroAmp = source.actualMicroAmp;
    if (const auto e = store.appendFrame(f); !e.ok()) return e;
    ++counts.receivedSamples;
    if (!step && counts.receivedSamples < counts.plannedSamples) {
        if (const auto e = store.continuousGate(); !e.ok()) return e;
        if (counts.receivedSamples % 4) return {};
    }
    pushPreview({runId,r.pair,r.kind,f.identity.acquisitionEpoch,counts.receivedSamples,
                 f.width,f.height,f.validBits,*f.association.actualAngleDeg,true,
                 step ? "面阵步进 CT 投影" : f.association.trusted ? "连续旋转 CT 投影" : "连续 CT 估算位姿",
                 f.pixels,f.imageMap,f.previewSource});
    if (step) return {}; // Publish counts at the complete projection boundary.
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (currentRun) currentRun->counts = counts;
    }
    notifyUi();
    return {};
}

} // namespace ct::acq
