#pragma once

#include "AcquisitionDatabase.h"
#include "AreaTrajectory.h"
#include "AcquisitionService.h"
#include "AutoExposureSession.h"
#include "ImageSaveService.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStorageInfo>
#include <QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <future>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>

namespace ct::acq {

inline bool requiresMotion(const ScanRecipe &r) {
    return (r.kind != ScanKind::AreaDR && r.kind != ScanKind::AreaPreview) ||
           (r.prePositioning.enabled && !r.prePositioning.axisTargets.empty());
}

inline std::uint64_t calcPlannedSamples(const ScanRecipe &r) {
    switch (r.kind) {
    case ScanKind::AreaPreview:
        return r.frameCount > 0 ? r.frameCount : 30;
    case ScanKind::AreaDR:
        return static_cast<std::uint64_t>(std::max<std::uint32_t>(1, r.frameCount)) *
               static_cast<std::uint64_t>(std::max<std::uint32_t>(1, r.averageFrames));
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

struct ArchiveResult {
    std::mutex mutex;
    std::condition_variable cv;
    RunSummary summary;
    bool ready = false;
    void publish(RunSummary result) {
        {
            std::lock_guard lock(mutex);
            summary = std::move(result);
            ready = true;
        }
        cv.notify_all();
    }
};

// Only the lane worker touches the archive after the first image is queued.
struct QueuedStore {
    struct State {
        RunStore raw{4ULL * 1024 * 1024};
        std::atomic<quint64> committed{0};
        QString redirect, destination;
        CaptureOptions options;
        bool ct = false;
        QString relocate(const QString &root) {
            if (root.isEmpty() || root == redirect)
                return {};
            auto opt = options;
            opt.root = root;
            auto dir = opt.create(ct, "Recovered");
            if (dir.isEmpty())
                return "新目录不可写";
            QTemporaryDir stage(dir + "/.capture-XXXXXX");
            if (!stage.isValid())
                return "无法新建暂存目录";
            const auto source = raw.currentRunDirectory();
            auto target = std::filesystem::path(stage.path().toStdWString()) / "runs" / source.filename();
            std::error_code ec;
            std::filesystem::create_directories(target.parent_path(), ec);
            if (!ec)
                std::filesystem::copy(source, target,
                                      std::filesystem::copy_options::recursive |
                                          std::filesystem::copy_options::skip_symlinks,
                                      ec);
            if (ec)
                return "无法复制已提交分块，请检查原目录及剩余空间";
            stage.setAutoRemove(false);
            raw.relocateToCopy(target);
            redirect = root;
            destination = dir;
            return {};
        }
    };
    std::shared_ptr<State> state = std::make_shared<State>();
    QString key, initialDestination;
    int group = 1;
    quint64 lines = 0;
    std::filesystem::path directory;
    bool queued = false;
    bool pressure = false;
    quint64 boundaryBytes = 0, previousBytes = 0;
    bool needsPause() {
        if (!queued)
            return false;
        // Evaluate the next complete projection/slice against current capacity.
        // Pause/resume journal events carry no pixels and cannot re-arm a pause.
        bool pause = !ImageSaveService::instance().canFit(boundaryBytes);
        previousBytes = boundaryBytes;
        boundaryBytes = 0;
        pressure = false;
        return pause;
    }
    ErrorInfo continuousGate() const {
        if (queued && pressure)
            return ErrorInfo::make(ErrorCategory::Storage, "Capture", "cache",
                                   "保存缓存接近上限，已停止连续采集");
        return check();
    }
    QueuedStore(const std::string &id, const CaptureOptions &opt, const ScanRecipe &r)
        : key(QString::fromStdString(id)) {
        state->options = opt;
        state->ct = r.kind == ScanKind::AreaStepCT || r.kind == ScanKind::AreaContinuousCT ||
                    r.kind == ScanKind::LineCT;
        group = std::max(1, int(r.kind == ScanKind::AreaDR       ? r.averageFrames
                                : r.kind == ScanKind::AreaStepCT ? r.framesPerProjection
                                                                 : 1));
        queued = !opt.root.isEmpty();
    }
    std::filesystem::path currentRunDirectory() const { return directory; }
    quint64 committedSampleCount() const {
        return queued ? state->committed.load() : state->raw.committedSampleCount();
    }
    ErrorInfo check() const {
        if (queued && ImageSaveService::instance().failed(key))
            return ErrorInfo::make(ErrorCategory::Storage, "Capture", "write", "保存失败，请在保存队列重试");
        return {};
    }
    ErrorInfo flushAndCommitChunk() { return queued ? check() : state->raw.flushAndCommitChunk(); }
    template <typename F> ErrorInfo push(quint64 bytes, F fn, SaveRow row = {}) {
        if (!queued)
            return fn(state->raw);
        auto &q = ImageSaveService::instance();
        auto work = [st = state, bytes, fn = std::move(fn)](QString root) {
            if (auto e = st->relocate(root); !e.isEmpty())
                return e;
            auto result = fn(st->raw);
            if (result.ok())
                result = st->raw.flushAndCommitChunk();
            if (!result.ok()) {
                st->raw.rollbackUncommitted();
                return QString::fromStdString(result.message);
            }
            st->committed = st->raw.committedSampleCount();
            ImageSaveService::instance().accountWrite(bytes);
            return QString();
        };
        if (!q.submit(key, bytes, std::move(work), row))
            return ErrorInfo::make(ErrorCategory::Storage, "Capture", "cache",
                                   "图像缓存不足或写盘失败，采集未完成");
        if (bytes) {
            boundaryBytes += bytes;
            pressure = !q.canFit(bytes * quint64(group));
        }
        return {};
    }
    std::optional<DetectorImageMap> imageMap;
    ErrorInfo appendFrame(const ImageFrame &f) {
        if(imageMap && *imageMap!=f.imageMap)
            return ErrorInfo::make(ErrorCategory::Storage,"D4343","imageMap","投影方向或选区发生变化");
        imageMap=f.imageMap;
        SaveRow row;
        const auto bytes = f.pixels ? f.pixels->size() * 2 : 0;
        if (f.identity.sequence % group == 0) {
            row.sequence = f.identity.sequence / group;
            row.bytes = bytes;
            row.type = state->ct ? "CT" : "DR";
            row.path = initialDestination + (state->ct ? "/Projections/Proj_" : "/DR_") +
                       QString::number(row.sequence).rightJustified(6, '0') + "." +
                       (state->ct ? state->options.ct : state->options.dr);
            if (f.association.actualAngleDeg)
                row.angle = QString::number(*f.association.actualAngleDeg, 'f', 4) + "°";
        }
        auto saved=f;
        saved.previewSource.reset();
        return push(bytes, [saved=std::move(saved)](RunStore &r) { return r.appendFrame(saved); }, row);
    }
    ErrorInfo appendLineBlock(const LineBlock &b) {
        return push((b.pixels ? b.pixels->size() * 2 : 0) +
                        b.perLineAssociation.size() * sizeof(LineSampleMeta),
                    [b](RunStore &r) { return r.appendLineBlock(b); });
    }
    ErrorInfo writeDerivedArtifact(const DerivedImageArtifact &art) {
        SaveRow row;
        if (art.artifactName != "averaged-dr") {
            row.sequence = ++lines;
            row.type = state->ct ? "CT" : "DR";
            row.bytes = art.pixels.size() * 2;
            row.path = initialDestination + "/" + QString::fromStdString(art.artifactName) + "." +
                       (state->ct ? state->options.ct : state->options.dr);
        }
        return push(art.pixels.size() * 2, [art](RunStore &r) { return r.writeDerivedArtifact(art); }, row);
    }
    ErrorInfo recordEvent(std::string name, std::string message) {
        if (name == "RunCreated")
            return state->raw.recordEvent(name, message);
        return push(0, [name, message](RunStore &r) { return r.recordEvent(name, message); });
    }
};


inline ErrorInfo validateScanPatternSupport(const ScanRecipe &r) {
    if (r.freeRunningTiming && (r.kind != ScanKind::AreaContinuousCT ||
        r.trigger != TriggerMode::FreeRunning || r.prePositioning.enabled))
        return ErrorInfo::make(ErrorCategory::InvalidArgument,"D4343","freeRunningTiming",
                               "Free-running timing requires continuous area CT without pre-positioning");
    switch (r.scanPattern) {
    case CtScanPattern::StandardCircular:
        return ErrorInfo::none();
    case CtScanPattern::CustomAngles:
        if (r.kind != ScanKind::AreaStepCT) {
            return ErrorInfo::make(
                ErrorCategory::CapabilityUnsupported, "AcquisitionService", "validateRecipe",
                "自定义角度表模式（CustomAngles）当前仅支持面阵步进 CT（AreaStepCT）");
        }
        if (r.explicitAnglesDeg.empty()) {
            return ErrorInfo::make(
                ErrorCategory::InvalidArgument, "AcquisitionService", "validateRecipe",
                "自定义角度表模式（CustomAngles）要求 explicitAnglesDeg 不能为空");
        }
        return ErrorInfo::none();
    case CtScanPattern::TxOffset:
    case CtScanPattern::Helical:
        if ((r.kind == ScanKind::AreaStepCT || r.freeRunningTiming) && !r.prePositioning.enabled)
            return ErrorInfo::none();
        return ErrorInfo::make(ErrorCategory::CapabilityUnsupported,"MOTION","AreaTrajectory",
            "TX and helical trajectories require step CT or free-running CT without pre-positioning.");
    case CtScanPattern::OffsetDetector:
    case CtScanPattern::MultiSegment:
    case CtScanPattern::MultiExposure:
        return ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, "AcquisitionService", "validateRecipe",
            std::string("扫描工艺模式（") + toString(r.scanPattern) +
                "）当前尚未实现采集执行器，不支持启动采集（可作为配方模板保存）");
    }
    return ErrorInfo::make(
        ErrorCategory::CapabilityUnsupported, "AcquisitionService", "validateRecipe",
        "未知的扫描工艺模式");
}

struct AcquisitionService::Impl {
    DeviceManager &devices;
    CalibrationCatalog &catalog;
    AlarmAuditService &alarms;

    mutable std::mutex mutex;
    std::condition_variable runCv;
    std::condition_variable pauseCv;

    PreviewWriter writer;
    std::vector<FlightCalibration> flightCalibrations;
    std::filesystem::path defaultRoot;
    std::uint64_t projectRootEpoch = 0;
    std::uint64_t runSeq = 0;
    std::map<std::string, ScanRecipe> approvedById;
    bool approvedCatalogUnavailable = false;
    std::string approvedCatalogError;
    std::atomic<bool> injectCatalogWriteFail{false};
    std::vector<RunSummary> history;
    std::map<std::string,std::shared_ptr<ArchiveResult>> archives;
    std::atomic<bool> cachePaused{false};
    std::atomic<quint64> resumeBytes{0};
    std::optional<RunSummary> currentRun;
    std::optional<DeviceLease> currentRunLease;
    std::filesystem::path currentRunDefaultRoot;
    std::filesystem::path currentRunIndexRoot;
    std::optional<RunSummary> lastFinishedRun;
    std::map<std::string, RunSummary> finishedRunsById;
    std::map<std::string, std::filesystem::path> finishedRunRootsById;
    std::optional<PreviewImagePacket> latestPreview;

    std::atomic<bool> abortRequested{false};
    std::atomic<bool> pauseRequested{false};
    std::string abortReason;
    ErrorInfo injectedAbortError;
    std::atomic<bool> injectDiskFail{false};
    std::atomic<int> simulatedOffAckDelayMs{0};

    std::mutex workerMutex;
    std::thread worker;
    std::mutex cancelMutex;
    std::atomic<bool> cancelInFlight{false};
    std::thread cancelWorker;
    std::function<void()> onStateChanged;
    std::function<void()> beforeBeamOnSubmitHookForTest;
    std::function<void()> beforeRunFinalizeHookForTest;
    std::function<void()> beforeLeaseAcquireHookForTest;
    std::function<void()> beforeRunIndexWriteHookForTest;
    std::function<void()> beforeRootSwitchCommitHookForTest;
    std::unique_ptr<AutoExposureSession> aeos;

    // Cached disk space check for non-blocking UI preflight queries
    mutable std::mutex diskCacheMutex;
    std::filesystem::path cachedDiskRoot;
    SteadyClock::time_point cachedDiskAt{};
    bool cachedDiskWritable = false;
    std::uint64_t cachedDiskAvailable = 0;
    std::string cachedDiskError;


    RecipeRepository recipeRepo;
    std::string recipeRepoOpenError;
    RunIndexStore runIndex;

    Impl(DeviceManager &dev, CalibrationCatalog &cat, AlarmAuditService &alm,
         std::filesystem::path root);
    ~Impl();

    // Recipe catalog & SQLite repository (AcquisitionRecipeCatalog.cpp)
    std::filesystem::path approvedCatalogPathLocked() const;
    bool writeApprovedCatalogToDiskLocked(const std::map<std::string, ScanRecipe> &recipesMap,
                                          std::string *errOut = nullptr) const;
    void buildDefaultApprovedMapLocked(std::map<std::string, ScanRecipe> *outMap) const;
    void loadOrInitializeApprovedRecipesLocked();

    // Core execution & safety helpers (AcquisitionService.cpp)
    ErrorInfo checkRecipeHardwareMatch(const ScanRecipe &recipe,
                                       const SourceSnapshot &srcSnap,
                                       const CollimatorSnapshot &colSnap,
                                       const FilterSnapshot &fltSnap) const;
    void notifyUi();
    void pushPreview(PreviewImagePacket pkt);
    std::string allocateRunIdLocked();
    ErrorInfo requestBeamOnGuarded(IXRaySource *src,
                                   const DeviceLease &lease,
                                   const CommandRequest &sreq);
    ErrorInfo verifyLiveXRayGate(IXRaySource *src, bool triggerEmergencyOnFail = true);
    void executeRunThread(ScanRecipe frozenRecipe, std::string runId,
                          DeviceLease lease, bool live, CaptureOptions output,
                          std::filesystem::path startedDefaultRoot);
    void finishRun(const std::string &runId, RunState terminal, const RunCounts &counts,
                   const std::string &reason, const ErrorInfo &err, std::uint64_t leaseId,
                   QueuedStore &store, bool finalizeStoreNonCompleted, bool lockFault);

    // Scan workflows & pre-positioning (AcquisitionWorkflows.cpp)
    ErrorInfo executePreScanPositioning(const ScanRecipe &r, const std::string &runId,
                                        const DeviceLease &lease, IMotionController *mot);
    static void applyAreaDetectorModeAndCorrections(IDetector *det, DetectorConfigureParams &dcfg);
    static int computeAreaPollTimeoutMs(double rateHz);
    std::optional<ImageFrame> pollFrameInterruptible(IDetector *det, int totalTimeoutMs) const;
    ErrorInfo runAreaDr(const ScanRecipe &r, const std::string &runId,
                        const DeviceLease &lease, IXRaySource *src,
                        IDetector *det, QueuedStore &store, bool persistFormal,
                        RunCounts &counts);
    ErrorInfo runLineDr(const ScanRecipe &r, const std::string &runId,
                        const DeviceLease &lease, IXRaySource *src,
                        IDetector *det, IMotionController *mot,
                        QueuedStore &store, RunCounts &counts);
    CommandResult indexTable(IMotionController *mot, const ScanRecipe &r, double requested,
                             std::optional<double> previous, CommandRequest req);
    ErrorInfo runAreaStepCt(const ScanRecipe &r, const std::string &runId,
                            const DeviceLease &lease, IXRaySource *src,
                            IDetector *det, IMotionController *mot,
                            QueuedStore &store, RunCounts &counts);
    ErrorInfo runAreaContinuousCt(const ScanRecipe &r, const std::string &runId,
                                  const DeviceLease &lease, IXRaySource *src,
                                  IDetector *det, IMotionController *mot,
                                  QueuedStore &store, RunCounts &counts);
    ErrorInfo runFreeRunningCt(const ScanRecipe &, const std::string &, const DeviceLease &,
                               IXRaySource *, IDetector *, IMotionController *, QueuedStore &, RunCounts &);
    static ErrorInfo readAreaFrame(IDetector *, int, std::uint64_t, std::chrono::milliseconds,
                                   std::optional<ImageFrame> &);
    static ErrorInfo prepareAreaDetector(const ScanRecipe &, IDetector *, const CommandRequest &,
                                               DetectorConfigureParams &);
    ErrorInfo persistAreaProjection(const ScanRecipe &, const std::string &, ImageFrame &,
                                          const SourceSnapshot &, QueuedStore &, RunCounts &);
    ErrorInfo runLineCt(const ScanRecipe &r, const std::string &runId,
                        const DeviceLease &lease, IXRaySource *src,
                        IDetector *det, IMotionController *mot,
                        QueuedStore &store, RunCounts &counts);
};

} // namespace ct::acq
