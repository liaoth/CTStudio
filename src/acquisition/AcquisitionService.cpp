#include "ImageSaveService.h"
#include "AcquisitionService.h"
#include "AutoExposureSession.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QStorageInfo>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <future>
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

std::string canonicalApprovedId(PairId pair, ScanKind kind) {
    return std::string("approved.") + toString(pair) + "." + toString(kind);
}

bool nearEq(double a, double b) noexcept {
    return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= 1e-6;
}

bool vecNearEq(const std::vector<double> &a, const std::vector<double> &b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!nearEq(a[i], b[i])) return false;
    }
    return true;
}

bool recipeParametersMatch(const ScanRecipe &cand, const ScanRecipe &ref) {
    return cand.recipeId == ref.recipeId &&
           cand.recipeVersion > 0 &&
           cand.recipeVersion == ref.recipeVersion &&
           cand.name == ref.name &&
           cand.pair == ref.pair &&
           cand.kind == ref.kind &&
           nearEq(cand.tubeKv, ref.tubeKv) &&
           nearEq(cand.tubeMicroAmp, ref.tubeMicroAmp) &&
           cand.focalSpot == ref.focalSpot &&
           cand.filterSlot == ref.filterSlot &&
           nearEq(cand.collimatorHorizMm, ref.collimatorHorizMm) &&
           nearEq(cand.collimatorVertMm, ref.collimatorVertMm) &&
           cand.detectorModeId == ref.detectorModeId &&
           nearEq(cand.rateHz, ref.rateHz) &&
           cand.trigger == ref.trigger &&
           cand.frameCount == ref.frameCount &&
           cand.averageFrames == ref.averageFrames &&
           cand.savePreviewData == ref.savePreviewData &&
           cand.lineTrajectory.trajectoryVersion == ref.lineTrajectory.trajectoryVersion &&
           nearEq(cand.lineTrajectory.szStartMm, ref.lineTrajectory.szStartMm) &&
           nearEq(cand.lineTrajectory.szEndMm, ref.lineTrajectory.szEndMm) &&
           nearEq(cand.lineTrajectory.dzStartMm, ref.lineTrajectory.dzStartMm) &&
           nearEq(cand.lineTrajectory.dzEndMm, ref.lineTrajectory.dzEndMm) &&
           nearEq(cand.lineTrajectory.validSzStartMm, ref.lineTrajectory.validSzStartMm) &&
           nearEq(cand.lineTrajectory.validSzEndMm, ref.lineTrajectory.validSzEndMm) &&
           nearEq(cand.lineTrajectory.velocityMmPerSec, ref.lineTrajectory.velocityMmPerSec) &&
           nearEq(cand.lineTrajectory.accelerationMmPerSec2, ref.lineTrajectory.accelerationMmPerSec2) &&
           nearEq(cand.lineTrajectory.maxSyncErrorMm, ref.lineTrajectory.maxSyncErrorMm) &&
           nearEq(cand.lineTrajectory.triggerPitchMm, ref.lineTrajectory.triggerPitchMm) &&
           nearEq(cand.objectSamplePitchMm, ref.objectSamplePitchMm) &&
           cand.stitchReverseDirection == ref.stitchReverseDirection &&
           nearEq(cand.startAngleDeg, ref.startAngleDeg) &&
           nearEq(cand.scanSpanDeg, ref.scanSpanDeg) &&
           cand.projectionCount == ref.projectionCount &&
           cand.rotationDirection == ref.rotationDirection &&
           cand.framesPerProjection == ref.framesPerProjection &&
           cand.settleTimeMs == ref.settleTimeMs &&
           cand.discardFrames == ref.discardFrames &&
           nearEq(cand.detectorOffsetXMm, ref.detectorOffsetXMm) &&
           cand.keepXRayOnBetweenSteps == ref.keepXRayOnBetweenSteps &&
           nearEq(cand.continuousAngularVelDegPerSec, ref.continuousAngularVelDegPerSec) &&
           vecNearEq(cand.explicitAnglesDeg, ref.explicitAnglesDeg) &&
           vecNearEq(cand.slicePositionsMm, ref.slicePositionsMm) &&
           cand.linesPerAngle == ref.linesPerAngle &&
           (cand.projectRoot.empty() || cand.projectRoot == ref.projectRoot);
}

bool parsePairJson(const QString &s, PairId *out) {
    if (s == QStringLiteral("P600_AREA")) { *out = PairId::P600_AREA; return true; }
    if (s == QStringLiteral("P600_LINE")) { *out = PairId::P600_LINE; return true; }
    if (s == QStringLiteral("P300_AREA")) { *out = PairId::P300_AREA; return true; }
    if (s == QStringLiteral("P300_LINE")) { *out = PairId::P300_LINE; return true; }
    return false;
}

bool parseScanKindJson(const QString &s, ScanKind *out) {
    if (s == QStringLiteral("AreaPreview")) { *out = ScanKind::AreaPreview; return true; }
    if (s == QStringLiteral("AreaDR")) { *out = ScanKind::AreaDR; return true; }
    if (s == QStringLiteral("LineDR")) { *out = ScanKind::LineDR; return true; }
    if (s == QStringLiteral("AreaStepCT")) { *out = ScanKind::AreaStepCT; return true; }
    if (s == QStringLiteral("AreaContinuousCT")) { *out = ScanKind::AreaContinuousCT; return true; }
    if (s == QStringLiteral("LineCT")) { *out = ScanKind::LineCT; return true; }
    return false;
}

bool parseFocalSpotJson(const QString &s, FocalSpot *out) {
    if (s == QStringLiteral("Small")) { *out = FocalSpot::Small; return true; }
    if (s == QStringLiteral("Large")) { *out = FocalSpot::Large; return true; }
    return false;
}

const char *triggerModeToJson(TriggerMode mode) noexcept {
    switch (mode) {
    case TriggerMode::FreeRunning: return "FreeRunning";
    case TriggerMode::SoftwareHandshake: return "SoftwareHandshake";
    case TriggerMode::ExternalHardware: return "ExternalHardware";
    }
    return "FreeRunning";
}

bool parseTriggerModeJson(const QString &s, TriggerMode *out) {
    if (s == QStringLiteral("FreeRunning")) { *out = TriggerMode::FreeRunning; return true; }
    if (s == QStringLiteral("SoftwareHandshake")) { *out = TriggerMode::SoftwareHandshake; return true; }
    if (s == QStringLiteral("ExternalHardware")) { *out = TriggerMode::ExternalHardware; return true; }
    return false;
}

QJsonObject recipeToJson(const ScanRecipe &r) {
    QJsonArray explicitAnglesArr;
    for (double a : r.explicitAnglesDeg) explicitAnglesArr.append(a);
    QJsonArray slicePosArr;
    for (double z : r.slicePositionsMm) slicePosArr.append(z);
    QJsonObject lineTrajObj{
        {QStringLiteral("trajectoryVersion"), QString::fromStdString(r.lineTrajectory.trajectoryVersion)},
        {QStringLiteral("szStartMm"), r.lineTrajectory.szStartMm},
        {QStringLiteral("szEndMm"), r.lineTrajectory.szEndMm},
        {QStringLiteral("dzStartMm"), r.lineTrajectory.dzStartMm},
        {QStringLiteral("dzEndMm"), r.lineTrajectory.dzEndMm},
        {QStringLiteral("validSzStartMm"), r.lineTrajectory.validSzStartMm},
        {QStringLiteral("validSzEndMm"), r.lineTrajectory.validSzEndMm},
        {QStringLiteral("velocityMmPerSec"), r.lineTrajectory.velocityMmPerSec},
        {QStringLiteral("accelerationMmPerSec2"), r.lineTrajectory.accelerationMmPerSec2},
        {QStringLiteral("maxSyncErrorMm"), r.lineTrajectory.maxSyncErrorMm},
        {QStringLiteral("triggerPitchMm"), r.lineTrajectory.triggerPitchMm}};
    return QJsonObject{
        {QStringLiteral("recipeId"), QString::fromStdString(r.recipeId)},
        {QStringLiteral("recipeVersion"), static_cast<qint64>(r.recipeVersion)},
        {QStringLiteral("approvedBy"), QString::fromStdString(r.approvedBy)},
        {QStringLiteral("name"), QString::fromStdString(r.name)},
        {QStringLiteral("pair"), QString::fromLatin1(toString(r.pair))},
        {QStringLiteral("kind"), QString::fromLatin1(toString(r.kind))},
        {QStringLiteral("tubeKv"), r.tubeKv},
        {QStringLiteral("tubeMicroAmp"), r.tubeMicroAmp},
        {QStringLiteral("focalSpot"), QString::fromLatin1(toString(r.focalSpot))},
        {QStringLiteral("filterSlot"), r.filterSlot},
        {QStringLiteral("collimatorHorizMm"), r.collimatorHorizMm},
        {QStringLiteral("collimatorVertMm"), r.collimatorVertMm},
        {QStringLiteral("detectorModeId"), r.detectorModeId},
        {QStringLiteral("rateHz"), r.rateHz},
        {QStringLiteral("trigger"), QString::fromLatin1(triggerModeToJson(r.trigger))},
        {QStringLiteral("frameCount"), static_cast<qint64>(r.frameCount)},
        {QStringLiteral("averageFrames"), static_cast<qint64>(r.averageFrames)},
        {QStringLiteral("savePreviewData"), r.savePreviewData},
        {QStringLiteral("lineTrajectory"), lineTrajObj},
        {QStringLiteral("objectSamplePitchMm"), r.objectSamplePitchMm},
        {QStringLiteral("stitchReverseDirection"), r.stitchReverseDirection},
        {QStringLiteral("startAngleDeg"), r.startAngleDeg},
        {QStringLiteral("scanSpanDeg"), r.scanSpanDeg},
        {QStringLiteral("projectionCount"), static_cast<qint64>(r.projectionCount)},
        {QStringLiteral("rotationDirection"), r.rotationDirection},
        {QStringLiteral("framesPerProjection"), static_cast<qint64>(r.framesPerProjection)},
        {QStringLiteral("settleTimeMs"), r.settleTimeMs},
        {QStringLiteral("discardFrames"), static_cast<qint64>(r.discardFrames)},
        {QStringLiteral("detectorOffsetXMm"), r.detectorOffsetXMm},
        {QStringLiteral("keepXRayOnBetweenSteps"), r.keepXRayOnBetweenSteps},
        {QStringLiteral("continuousAngularVelDegPerSec"), r.continuousAngularVelDegPerSec},
        {QStringLiteral("explicitAnglesDeg"), explicitAnglesArr},
        {QStringLiteral("slicePositionsMm"), slicePosArr},
        {QStringLiteral("linesPerAngle"), static_cast<qint64>(r.linesPerAngle)},
        {QStringLiteral("projectRoot"), QString::fromStdWString(r.projectRoot.wstring())}};
}

bool recipeFromJson(const QJsonObject &obj, ScanRecipe *out, std::string *errOut) {
    auto fail = [&](const char *msg) {
        if (errOut) *errOut = msg;
        return false;
    };
    auto reqString = [&](const QJsonObject &o, const char *key, QString *dst, bool allowEmpty = false) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isString()) return false;
        *dst = v.toString();
        return allowEmpty || !dst->trimmed().isEmpty();
    };
    auto reqDouble = [&](const QJsonObject &o, const char *key, double *dst) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isDouble()) return false;
        const double d = v.toDouble();
        if (!std::isfinite(d)) return false;
        *dst = d;
        return true;
    };
    auto reqInt = [&](const QJsonObject &o, const char *key, int *dst) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isDouble()) return false;
        const double d = v.toDouble();
        if (!std::isfinite(d) || std::floor(d) != d ||
            d < static_cast<double>(std::numeric_limits<int>::min()) ||
            d > static_cast<double>(std::numeric_limits<int>::max())) {
            return false;
        }
        *dst = static_cast<int>(d);
        return true;
    };
    auto reqU32 = [&](const QJsonObject &o, const char *key, std::uint32_t *dst) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isDouble()) return false;
        const double d = v.toDouble();
        if (!std::isfinite(d) || std::floor(d) != d || d < 0.0 ||
            d > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
            return false;
        }
        *dst = static_cast<std::uint32_t>(d);
        return true;
    };
    auto reqBool = [&](const QJsonObject &o, const char *key, bool *dst) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isBool()) return false;
        *dst = v.toBool();
        return true;
    };
    auto reqDoubleArray = [&](const QJsonObject &o, const char *key, std::vector<double> *dst) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isArray()) return false;
        dst->clear();
        for (const auto &elem : v.toArray()) {
            if (!elem.isDouble() || !std::isfinite(elem.toDouble())) return false;
            dst->push_back(elem.toDouble());
        }
        return true;
    };

    ScanRecipe r;
    QString recipeIdQ;
    QString approvedByQ;
    QString nameQ;
    QString pairQ;
    QString kindQ;
    QString focalQ;
    QString trigQ;
    QString projRootQ;
    if (!reqString(obj, "recipeId", &recipeIdQ) ||
        !reqU32(obj, "recipeVersion", &r.recipeVersion) || r.recipeVersion == 0 ||
        !reqString(obj, "approvedBy", &approvedByQ) ||
        !reqString(obj, "name", &nameQ) ||
        !reqString(obj, "pair", &pairQ) || !parsePairJson(pairQ, &r.pair) ||
        !reqString(obj, "kind", &kindQ) || !parseScanKindJson(kindQ, &r.kind) ||
        !reqDouble(obj, "tubeKv", &r.tubeKv) || r.tubeKv <= 0.0 ||
        !reqDouble(obj, "tubeMicroAmp", &r.tubeMicroAmp) || r.tubeMicroAmp <= 0.0 ||
        !reqString(obj, "focalSpot", &focalQ) || !parseFocalSpotJson(focalQ, &r.focalSpot) ||
        !reqInt(obj, "filterSlot", &r.filterSlot) ||
        !reqDouble(obj, "collimatorHorizMm", &r.collimatorHorizMm) ||
        !reqDouble(obj, "collimatorVertMm", &r.collimatorVertMm) ||
        !reqInt(obj, "detectorModeId", &r.detectorModeId) ||
        !reqDouble(obj, "rateHz", &r.rateHz) || r.rateHz <= 0.0 ||
        !reqString(obj, "trigger", &trigQ) || !parseTriggerModeJson(trigQ, &r.trigger) ||
        !reqU32(obj, "frameCount", &r.frameCount) ||
        !reqU32(obj, "averageFrames", &r.averageFrames) ||
        !reqBool(obj, "savePreviewData", &r.savePreviewData) ||
        !reqDouble(obj, "objectSamplePitchMm", &r.objectSamplePitchMm) ||
        !reqBool(obj, "stitchReverseDirection", &r.stitchReverseDirection) ||
        !reqDouble(obj, "startAngleDeg", &r.startAngleDeg) ||
        !reqDouble(obj, "scanSpanDeg", &r.scanSpanDeg) ||
        !reqU32(obj, "projectionCount", &r.projectionCount) ||
        !reqInt(obj, "rotationDirection", &r.rotationDirection) ||
        !reqU32(obj, "framesPerProjection", &r.framesPerProjection) ||
        !reqInt(obj, "settleTimeMs", &r.settleTimeMs) ||
        !reqU32(obj, "discardFrames", &r.discardFrames) ||
        !reqDouble(obj, "detectorOffsetXMm", &r.detectorOffsetXMm) ||
        !reqBool(obj, "keepXRayOnBetweenSteps", &r.keepXRayOnBetweenSteps) ||
        !reqDouble(obj, "continuousAngularVelDegPerSec", &r.continuousAngularVelDegPerSec) ||
        !reqDoubleArray(obj, "explicitAnglesDeg", &r.explicitAnglesDeg) ||
        !reqDoubleArray(obj, "slicePositionsMm", &r.slicePositionsMm) ||
        !reqU32(obj, "linesPerAngle", &r.linesPerAngle) ||
        !reqString(obj, "projectRoot", &projRootQ, true)) {
        return fail("已批准配方目录条目字段缺失、类型错误或参数越界");
    }

    const bool linePair = isLinePair(r.pair);
    const bool lineScan = (r.kind == ScanKind::LineDR || r.kind == ScanKind::LineCT);
    if (linePair != lineScan) {
        return fail("已批准配方条目扫描类型与源探组合不匹配");
    }

    const auto trajVal = obj.value(QStringLiteral("lineTrajectory"));
    if (!trajVal.isObject()) {
        return fail("已批准配方条目缺少 lineTrajectory 对象");
    }
    const QJsonObject trajObj = trajVal.toObject();
    QString trajVerQ;
    if (!reqString(trajObj, "trajectoryVersion", &trajVerQ) ||
        !reqDouble(trajObj, "szStartMm", &r.lineTrajectory.szStartMm) ||
        !reqDouble(trajObj, "szEndMm", &r.lineTrajectory.szEndMm) ||
        !reqDouble(trajObj, "dzStartMm", &r.lineTrajectory.dzStartMm) ||
        !reqDouble(trajObj, "dzEndMm", &r.lineTrajectory.dzEndMm) ||
        !reqDouble(trajObj, "validSzStartMm", &r.lineTrajectory.validSzStartMm) ||
        !reqDouble(trajObj, "validSzEndMm", &r.lineTrajectory.validSzEndMm) ||
        !reqDouble(trajObj, "velocityMmPerSec", &r.lineTrajectory.velocityMmPerSec) ||
        r.lineTrajectory.velocityMmPerSec <= 0.0 ||
        !reqDouble(trajObj, "accelerationMmPerSec2", &r.lineTrajectory.accelerationMmPerSec2) ||
        r.lineTrajectory.accelerationMmPerSec2 <= 0.0 ||
        !reqDouble(trajObj, "maxSyncErrorMm", &r.lineTrajectory.maxSyncErrorMm) ||
        r.lineTrajectory.maxSyncErrorMm <= 0.0 ||
        !reqDouble(trajObj, "triggerPitchMm", &r.lineTrajectory.triggerPitchMm) ||
        r.lineTrajectory.triggerPitchMm <= 0.0) {
        return fail("已批准配方条目 lineTrajectory 轨迹参数无效");
    }

    r.recipeId = recipeIdQ.toStdString();
    r.approvedBy = approvedByQ.toStdString();
    r.name = nameQ.toStdString();
    r.lineTrajectory.trajectoryVersion = trajVerQ.toStdString();
    if (!projRootQ.trimmed().isEmpty()) {
        r.projectRoot = std::filesystem::path(projRootQ.toStdWString());
    }
    *out = std::move(r);
    return true;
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
} // namespace

struct AcquisitionService::Impl {
    DeviceManager &devices;
    CalibrationCatalog &catalog;
    AlarmAuditService &alarms;

    mutable std::mutex mutex;
    std::condition_variable runCv;
    std::condition_variable pauseCv;

    PreviewWriter writer;
    std::filesystem::path defaultRoot;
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
    std::unique_ptr<AutoExposureSession> aeos;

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
        loadOrInitializeApprovedRecipesLocked();
    }

    std::filesystem::path approvedCatalogPathLocked() const {
        if (defaultRoot.empty()) return {};
        return defaultRoot / L"approved_recipes.json";
    }

    bool writeApprovedCatalogToDiskLocked(const std::map<std::string, ScanRecipe> &recipesMap,
                                          std::string *errOut = nullptr) const {
        const auto catPath = approvedCatalogPathLocked();
        if (catPath.empty()) return true;
        if (injectCatalogWriteFail.load(std::memory_order_acquire)) {
            if (errOut) *errOut = "已注入配方目录写入失败故障";
            return false;
        }
        const QString qPath = QString::fromStdWString(catPath.wstring());
        const QFileInfo fi(qPath);
        if (!QDir().mkpath(fi.absolutePath())) {
            if (errOut) *errOut = "无法创建已批准配方目录路径";
            return false;
        }
        QJsonArray arr;
        for (const auto &kv : recipesMap) {
            arr.append(recipeToJson(kv.second));
        }
        QJsonObject root{
            {QStringLiteral("formatVersion"), 1},
            {QStringLiteral("recipes"), arr}};
        const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
        QSaveFile out(qPath);
        if (!out.open(QIODevice::WriteOnly | QIODevice::Text) ||
            out.write(payload) != payload.size() || !out.commit()) {
            if (errOut) *errOut = out.errorString().toStdString();
            return false;
        }
        return true;
    }

    void buildDefaultApprovedMapLocked(std::map<std::string, ScanRecipe> *outMap) const {
        outMap->clear();
        auto addDefault = [this, outMap](PairId pair, ScanKind kind, const char *displayName) {
            const auto prof = catalog.pairProfile(pair);
            ScanRecipe r;
            r.recipeId = canonicalApprovedId(pair, kind);
            r.recipeVersion = 1;
            r.approvedBy = "system";
            r.name = displayName;
            r.pair = pair;
            r.kind = kind;
            r.focalSpot = prof.focalSpot;
            r.filterSlot = prof.filterSlot;
            r.collimatorHorizMm = prof.collimatorHorizMm;
            r.collimatorVertMm = prof.collimatorVertMm;
            r.rateHz = prof.defaultRateHz;
            r.tubeKv = 120.0;
            r.tubeMicroAmp = 150.0;
            r.frameCount = 8;
            r.projectionCount = 8;
            r.averageFrames = 2;
            r.scanSpanDeg = 360.0;
            r.discardFrames = 0;
            r.lineTrajectory.validSzStartMm = 10.0;
            r.lineTrajectory.validSzEndMm = 14.0;
            r.lineTrajectory.szStartMm = 8.0;
            r.lineTrajectory.szEndMm = 16.0;
            r.lineTrajectory.dzStartMm = 8.0;
            r.lineTrajectory.dzEndMm = 16.0;
            r.lineTrajectory.triggerPitchMm = 0.5;
            outMap->insert_or_assign(r.recipeId, std::move(r));
        };
        for (const auto pair : {PairId::P300_AREA, PairId::P600_AREA}) {
            addDefault(pair, ScanKind::AreaPreview, "Standard Area Preview");
            addDefault(pair, ScanKind::AreaDR, "Standard Area DR");
            addDefault(pair, ScanKind::AreaStepCT, "Standard Area Step CT");
            addDefault(pair, ScanKind::AreaContinuousCT, "Standard Area Cont. CT");
        }
        for (const auto pair : {PairId::P300_LINE, PairId::P600_LINE}) {
            addDefault(pair, ScanKind::LineDR, "Standard Line DR");
            addDefault(pair, ScanKind::LineCT, "Standard Line CT");
        }
    }

    void loadOrInitializeApprovedRecipesLocked() {
        const auto catPath = approvedCatalogPathLocked();
        if (catPath.empty()) {
            buildDefaultApprovedMapLocked(&approvedById);
            approvedCatalogUnavailable = false;
            approvedCatalogError.clear();
            return;
        }

        std::error_code ec;
        const bool exists = std::filesystem::exists(catPath, ec);
        if (ec) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError = "无法访问已批准配方目录：" + ec.message();
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "loadApprovedCatalog", approvedCatalogError, false);
            return;
        }

        if (!exists) {
            std::map<std::string, ScanRecipe> defaults;
            buildDefaultApprovedMapLocked(&defaults);
            std::string saveErr;
            if (!writeApprovedCatalogToDiskLocked(defaults, &saveErr)) {
                approvedById.clear();
                approvedCatalogUnavailable = true;
                approvedCatalogError = "初始化已批准配方目录失败：" + saveErr;
                alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                                   "initApprovedCatalog", approvedCatalogError, false);
                return;
            }
            approvedById = std::move(defaults);
            approvedCatalogUnavailable = false;
            approvedCatalogError.clear();
            return;
        }

        QFile f(QString::fromStdWString(catPath.wstring()));
        if (!f.open(QIODevice::ReadOnly)) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError = "已批准配方目录不可读：" + f.errorString().toStdString();
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "loadApprovedCatalog", approvedCatalogError, false);
            return;
        }

        QJsonParseError parseErr{};
        const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &parseErr);
        if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError = "已批准配方目录 JSON 解析损坏：" + parseErr.errorString().toStdString();
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "loadApprovedCatalog", approvedCatalogError, false);
            return;
        }

        const QJsonObject root = doc.object();
        const auto fmtVal = root.value(QStringLiteral("formatVersion"));
        if (!fmtVal.isDouble() || fmtVal.toDouble() != 1.0 ||
            !root.value(QStringLiteral("recipes")).isArray()) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError = "已批准配方目录版本或结构无效";
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "loadApprovedCatalog", approvedCatalogError, false);
            return;
        }

        std::map<std::string, ScanRecipe> parsed;
        const QJsonArray arr = root.value(QStringLiteral("recipes")).toArray();
        for (const auto &elem : arr) {
            if (!elem.isObject()) {
                approvedById.clear();
                approvedCatalogUnavailable = true;
                approvedCatalogError = "已批准配方目录包含损坏条目";
                alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                                   "loadApprovedCatalog", approvedCatalogError, false);
                return;
            }
            ScanRecipe r;
            std::string entryErr;
            if (!recipeFromJson(elem.toObject(), &r, &entryErr)) {
                approvedById.clear();
                approvedCatalogUnavailable = true;
                approvedCatalogError = entryErr;
                alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                                   "loadApprovedCatalog", approvedCatalogError, false);
                return;
            }
            if (parsed.find(r.recipeId) != parsed.end()) {
                approvedById.clear();
                approvedCatalogUnavailable = true;
                approvedCatalogError = "已批准配方目录包含重复 recipeId：" + r.recipeId;
                alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                                   "loadApprovedCatalog", approvedCatalogError, false);
                return;
            }
            parsed.insert_or_assign(r.recipeId, std::move(r));
        }

        approvedById = std::move(parsed);
        approvedCatalogUnavailable = false;
        approvedCatalogError.clear();
        alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                           "loadApprovedCatalog",
                           "Loaded " + std::to_string(approvedById.size()) + " approved recipes",
                           true);
    }

    ~Impl() {
        if(aeos) {aeos->setOnChanged({});aeos->cancel(QStringLiteral("采集服务关闭"));aeos.reset();}
        abortRequested = true;
        pauseRequested = false;
        pauseCv.notify_all();
        std::lock_guard<std::mutex> wlock(workerMutex);
        if (worker.joinable()) worker.join();
    }

    ErrorInfo checkRecipeHardwareMatch(const ScanRecipe &recipe,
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

    ErrorInfo requestBeamOnGuarded(IXRaySource *src,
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

    ErrorInfo verifyLiveXRayGate(IXRaySource *src, bool triggerEmergencyOnFail = true) {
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

    void executeRunThread(ScanRecipe frozenRecipe, std::string runId,
                          DeviceLease lease, bool live, CaptureOptions output) {
        const bool persistFormal =
            (frozenRecipe.kind != ScanKind::AreaPreview || frozenRecipe.savePreviewData);
        std::filesystem::path projRoot =
            frozenRecipe.projectRoot.empty() ? defaultRoot : frozenRecipe.projectRoot;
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

        const bool needMotion =
            (frozenRecipe.kind != ScanKind::AreaDR &&
             frozenRecipe.kind != ScanKind::AreaPreview);

        ErrorInfo runErr;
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
                cal};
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

        // Always stop detector, motion, and X-Ray AND verify all 3 stop feedbacks (R03)!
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
                auto archive = [result, summary, st = store.state, key = store.key, frozenRecipe, geometry,
                                stage = std::shared_ptr<QTemporaryDir>(std::move(staging)), sealed = false,
                                attempted = false](QString root) mutable -> QString {
                    auto &q = ImageSaveService::instance();
                    auto &raw = st->raw;
                    auto fail = [&](QString msg) {
                        auto failed = summary;
                        failed.state = RunState::Failed;
                        failed.terminationReason = msg.toStdString();
                        failed.terminalError = ErrorInfo::make(ErrorCategory::Storage, "Capture", "export",
                                                               failed.terminationReason);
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
                    if (st->redirect.isEmpty())
                        stage->setAutoRemove(true);
                    stage.reset();
                    summary.runDirectory = st->destination.toStdWString();
                    summary.state = RunState::Completed;
                    summary.finishedAt = SystemClock::now();
                    summary.terminationReason = "Completed";
                    q.releaseDisk(key);
                    result->publish(summary);
                    return {};
                };
                ImageSaveService::instance().submit(store.key, 0, std::move(archive), {}, false, true);
                devices.releaseLease(lease.leaseId, SystemState::Idle);
                alarms.recordAudit(devices.currentRole(), "ScanRun", toString(devices.activePair()), runId, 0,
                                   "Finalizing", "Capture stopped, saving images", true);
                {
                    std::lock_guard lock(mutex);
                    history.push_back(summary);
                    currentRun.reset();
                    currentRunLease.reset();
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

    static void applyAreaDetectorModeAndCorrections(IDetector *det,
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

    static int computeAreaPollTimeoutMs(double rateHz) {
        return std::max<int>(
            5000, static_cast<int>(std::ceil(3000.0 / std::max(0.1, rateHz))) + 2000);
    }

    std::optional<ImageFrame> pollFrameInterruptible(IDetector *det, int totalTimeoutMs) const {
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
    ErrorInfo runAreaDr(const ScanRecipe &r, const std::string &runId,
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
    ErrorInfo runLineDr(const ScanRecipe &r, const std::string &runId,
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
    CommandResult indexTable(IMotionController *mot,const ScanRecipe &r,double requested,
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
    ErrorInfo runAreaStepCt(const ScanRecipe &r, const std::string &runId,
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
    ErrorInfo runAreaContinuousCt(const ScanRecipe &r, const std::string &runId,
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
    ErrorInfo runLineCt(const ScanRecipe &r, const std::string &runId,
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

    void finishRun(const std::string &runId, RunState terminal, const RunCounts &counts,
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

        {
            std::lock_guard<std::mutex> lock(mutex);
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
                currentRun->state = commitState;
                currentRun->counts = counts;
                currentRun->finishedAt = SystemClock::now();
                currentRun->terminationReason = commitReason;
                currentRun->terminalError = commitErr;
                if (currentRun->runDirectory.empty()) {
                    currentRun->runDirectory = store.currentRunDirectory();
                }
                history.push_back(*currentRun);
                currentRun.reset();
                currentRunLease.reset();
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

PreFlightReport AcquisitionService::validateRecipe(const ScanRecipe &recipe,
                                                   bool forceDiskCheck) const {
    PreFlightReport rep;
    rep.estimatedSamples = calcPlannedSamples(recipe);

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->approvedCatalogUnavailable) {
            rep.blockingReasons.push_back(
                "已批准配方目录损坏或不可用：" + impl_->approvedCatalogError);
        }
    }
    if (impl_->devices.isSessionLocked()) {
        rep.blockingReasons.push_back(
            "当前高权限会话已锁定，禁止启动采集或修改配方，请先解锁或切换账号");
    }
    if (impl_->devices.currentRole() == UserRole::Operator &&
        !isApprovedRecipeExactMatch(recipe)) {
        rep.blockingReasons.push_back(
            "权限不足：操作员仅可执行未篡改且版本受控的已批准采集配方");
    }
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

    if (srcSnap.has_value() && !srcSnap->identity.simulated) {
        const auto safeSnap = impl_->devices.safetyMonitor()
                                  ? impl_->devices.safetyMonitor()->snapshot()
                                  : InterlockSnapshot{};
        const bool realSafetyOk = safeSnap.connection == ConnectionState::Connected &&
                                  !safeSnap.identity.simulated &&
                                  safeSnap.identity.hardwareConfirmed;
        const bool tubeInterlockOptInOk =
            srcSnap->allowTubeInterlockWithoutSafetyIo &&
            srcSnap->tubeHardwareInterlockReady();
        if (!srcSnap->identity.hardwareConfirmed || (!realSafetyOk && !tubeInterlockOptInOk)) {
            rep.blockingReasons.push_back(
                srcSnap->allowTubeInterlockWithoutSafetyIo
                    ? "射线源本体硬件联锁/真空/冷却/状态未满足出束条件，禁止启动出束采集（R01-TubeInterlock）"
                    : "混合实机模式仅允许只读遥测与通信调试：安全联锁未接实机确认，禁止向真实射线源启动出束采集（R01）");
        }
    }

    if (srcSnap.has_value() && detSnap.has_value()) {
        const auto cs = impl_->devices.collimator()
                            ? impl_->devices.collimator()->snapshot()
                            : CollimatorSnapshot{};
        const auto fs = impl_->devices.filterChanger()
                            ? impl_->devices.filterChanger()->snapshot()
                            : FilterSnapshot{};
        const auto hwMatch =
            impl_->checkRecipeHardwareMatch(recipe, *srcSnap, cs, fs);
        if (!hwMatch.ok()) {
            rep.blockingReasons.push_back(hwMatch.message);
        }
        const bool isRealPair = !srcSnap->identity.simulated || !detSnap->identity.simulated;
        const bool isPreviewOnly = (recipe.kind == ScanKind::AreaPreview && !recipe.savePreviewData);
        const bool isFormalCt =
            (recipe.kind == ScanKind::AreaStepCT || recipe.kind == ScanKind::AreaContinuousCT ||
             recipe.kind == ScanKind::LineCT);
        const auto compat = impl_->catalog.verifyCompatibility(
            recipe.pair, srcSnap->identity.serialNumber, detSnap->identity.serialNumber,
            recipe.detectorModeId, srcSnap->actualFocus, fs.actualSlot,
            cs.actualHorizontalMm, cs.actualVerticalMm, recipe.tubeKv,
            isRealPair);
        if (!compat.ok()) {
            const bool warnOnlyForPreviewOrDr =
                (isPreviewOnly && compat.operation == "SyntheticCalibrationBlocked") ||
                ((isPreviewOnly || recipe.kind == ScanKind::AreaDR) &&
                 isRealPair && compat.operation == "CalibrationMode");
            if (warnOnlyForPreviewOrDr) {
                rep.warnings.push_back("校准提示：" + compat.message);
            } else {
                rep.blockingReasons.push_back("几何与校准兼容性阻断：" + compat.message);
            }
        }
        if (pairSource(recipe.pair) == SourceId::S300 &&
            impl_->devices.filterChanger() != nullptr &&
            fs.connection == ConnectionState::Connected &&
            fs.quality == DataQuality::Fresh) {
            if (fs.actualSlot <= 0) {
                rep.warnings.push_back(
                    "滤波片当前位于两档之间（非 1–15 标定档位），请确认滤片位置");
            } else {
                const auto prof = impl_->catalog.pairProfile(recipe.pair);
                const auto cal = impl_->catalog.calibration(recipe.pair, prof.calibrationVersion);
                if (cal.has_value() && cal->filterSlot > 0 && cal->filterSlot != fs.actualSlot) {
                    if (isRealPair && isFormalCt) {
                        rep.blockingReasons.push_back(
                            "正式 CT 校准阻断：当前滤波片档位（#" + std::to_string(fs.actualSlot) +
                            "）与已标定档位（#" + std::to_string(cal->filterSlot) +
                            "）不一致，请先切换滤波片或重新完成增益校正（N3）");
                    } else {
                        rep.warnings.push_back(
                            "当前滤波片档位（#" + std::to_string(fs.actualSlot) +
                            "）与上次参考校准档位（#" + std::to_string(cal->filterSlot) +
                            "）不同，建议必要时在探测器面板复校");
                    }
                }
                if (recipe.filterSlot > 0 && recipe.filterSlot != fs.actualSlot) {
                    rep.warnings.push_back(
                        "配方预设滤波片（#" + std::to_string(recipe.filterSlot) +
                        "）与当前实际档位（#" + std::to_string(fs.actualSlot) +
                        "）不同，将按当前实际档位采集");
                }
            }
        }
        if (recipe.pair == PairId::P600_AREA &&
            (recipe.kind == ScanKind::AreaStepCT || recipe.kind == ScanKind::AreaContinuousCT) &&
            impl_->devices.motion() && !impl_->devices.motion()->snapshot().identity.simulated) {
            rep.blockingReasons.push_back(
                "实机 P600 面阵 CT 尚未完成专属 TY/DY 零点几何标定，当前不可用（N1）");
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
            if (ms.szDzCoupled || ms.szDzCouplingOwned)
                rep.blockingReasons.push_back("自动扫描前请解除 SZ/DZ 手动同步");
            if (recipe.kind!=ScanKind::LineDR &&
                (!std::isfinite(recipe.continuousAngularVelDegPerSec) ||
                 recipe.continuousAngularVelDegPerSec<0.01 ||
                 (recipe.rotationDirection!=1 && recipe.rotationDirection!=-1)))
                rep.blockingReasons.push_back("转台速度或方向无效");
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
                const auto sp = std::filesystem::space(outRoot, ec);
                if (ec) {
                    diskOk = false;
                    diskErr = "无法查询剩余磁盘空间：" + ec.message();
                } else {
                    diskOk = true;
                    availBytes = sp.available;
                }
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

std::vector<ScanRecipe> AcquisitionService::approvedRecipes(
    std::optional<PairId> pairFilter) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->approvedCatalogUnavailable) return {};
    std::vector<ScanRecipe> out;
    for (const auto &kv : impl_->approvedById) {
        if (!pairFilter.has_value() || kv.second.pair == *pairFilter) {
            out.push_back(kv.second);
        }
    }
    return out;
}

std::optional<ScanRecipe> AcquisitionService::approvedRecipe(
    const std::string &recipeId) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->approvedCatalogUnavailable) return std::nullopt;
    const auto it = impl_->approvedById.find(recipeId);
    if (it == impl_->approvedById.end()) return std::nullopt;
    return it->second;
}

std::optional<ScanRecipe> AcquisitionService::defaultApprovedRecipe(
    PairId pair, ScanKind kind) const {
    return approvedRecipe(canonicalApprovedId(pair, kind));
}

bool AcquisitionService::isApprovedCatalogAvailable() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return !impl_->approvedCatalogUnavailable;
}

std::string AcquisitionService::approvedCatalogError() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->approvedCatalogError;
}

void AcquisitionService::setApprovedCatalogWriteFailureForTest(bool fail) {
    impl_->injectCatalogWriteFail.store(fail, std::memory_order_release);
}

CommandResult AcquisitionService::approveRecipe(const ScanRecipe &recipe,
                                              ScanRecipe *outApproved) {
    const auto cmdId = impl_->devices.nextCommandId();
    const bool locked = impl_->devices.isSessionLocked();
    const UserRole role = impl_->devices.currentRole();
    if (locked || role == UserRole::Operator) {
        impl_->alarms.recordAudit(
            role, "RBAC", "AcquisitionService", {}, cmdId, "approveRecipe",
            locked ? "权限拒绝：高权限会话已锁定，无法批准配方"
                   : "权限拒绝：操作员无权审批或修订采集配方",
            false);
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::PermissionDenied, "AcquisitionService",
                            "approveRecipe",
                            locked ? "会话已锁定：请先解锁后再审批配方"
                                   : "权限不足：仅工程师或管理员可审批采集配方"),
            cmdId);
    }
    if (recipe.recipeId.empty() || recipe.tubeKv <= 0.0 || recipe.tubeMicroAmp <= 0.0 ||
        recipe.rateHz <= 0.0) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "AcquisitionService",
                            "approveRecipe", "配方 ID、管压/管流或采集帧率参数无效"),
            cmdId);
    }
    const bool linePair = isLinePair(recipe.pair);
    const bool lineScan = (recipe.kind == ScanKind::LineDR || recipe.kind == ScanKind::LineCT);
    if (linePair != lineScan) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "AcquisitionService",
                            "approveRecipe", "配方扫描类型与源探组合不匹配"),
            cmdId);
    }

    ScanRecipe stored = recipe;
    stored.approvedBy = impl_->devices.currentUserId();
    if (stored.approvedBy.empty()) stored.approvedBy = "engineer";
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->approvedCatalogUnavailable) {
            impl_->alarms.recordAudit(
                role, "RecipeApprove", "AcquisitionService", recipe.recipeId, cmdId,
                "approveRecipe",
                "拒绝审批：已批准配方目录损坏或不可用（" + impl_->approvedCatalogError + "）",
                false);
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Storage, "AcquisitionService",
                                "approveRecipe",
                                "已批准配方目录不可用：" + impl_->approvedCatalogError),
                cmdId);
        }
        auto stagedMap = impl_->approvedById;
        const auto it = stagedMap.find(stored.recipeId);
        const std::uint32_t prevVer = (it != stagedMap.end()) ? it->second.recipeVersion : 0;
        stored.recipeVersion = std::max<std::uint32_t>(prevVer + 1, std::max<std::uint32_t>(1, recipe.recipeVersion));
        if (stored.name.empty()) stored.name = stored.recipeId;
        ScanRecipe roundTrip;
        std::string valErr;
        if (!recipeFromJson(recipeToJson(stored), &roundTrip, &valErr)) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::InvalidArgument, "AcquisitionService",
                                "approveRecipe", valErr),
                cmdId);
        }
        stagedMap.insert_or_assign(stored.recipeId, stored);

        std::string saveErr;
        if (!impl_->writeApprovedCatalogToDiskLocked(stagedMap, &saveErr)) {
            impl_->alarms.recordAudit(
                role, "RecipeApprove", "AcquisitionService", stored.recipeId, cmdId,
                "approveRecipe", "审批持久化失败并已回滚：" + saveErr, false);
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Storage, "AcquisitionService",
                                "approveRecipe", "保存已批准配方目录失败：" + saveErr),
                cmdId);
        }
        impl_->approvedById = std::move(stagedMap);
    }
    if (outApproved) *outApproved = stored;
    impl_->alarms.recordAudit(
        role, "RecipeApprove", "AcquisitionService", stored.recipeId, cmdId,
        "approveRecipe",
        stored.recipeId + " v" + std::to_string(stored.recipeVersion) +
            " by " + stored.approvedBy +
            " (" + std::to_string(static_cast<int>(stored.tubeKv)) + "kV/" +
            std::to_string(static_cast<int>(stored.tubeMicroAmp)) + "uA)",
        true);
    return CommandResult::success(cmdId);
}

bool AcquisitionService::isApprovedRecipeExactMatch(const ScanRecipe &candidate) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->approvedCatalogUnavailable) return false;
    const auto it = impl_->approvedById.find(candidate.recipeId);
    if (it == impl_->approvedById.end()) return false;
    return recipeParametersMatch(candidate, it->second);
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
    if (!out.prepare()) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Storage,"Capture","prepare","请设置可写的采集目录"));
    return startRunImpl(recipe,id,false,out);
}

CommandResult AcquisitionService::startRunImpl(const ScanRecipe &recipe, std::string *outRunId, bool live, CaptureOptions output) {
    const auto cmdId = impl_->devices.nextCommandId();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->approvedCatalogUnavailable) {
            impl_->alarms.recordAudit(
                impl_->devices.currentRole(), "RecipeCatalog", "AcquisitionService",
                recipe.recipeId, cmdId, "startRun",
                "拒绝启动采集：已批准配方目录损坏或不可用（" + impl_->approvedCatalogError + "）",
                false);
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Storage, "AcquisitionService",
                                "startRun",
                                "已批准配方目录不可用：" + impl_->approvedCatalogError),
                cmdId);
        }
    }
    if (impl_->devices.isSessionLocked()) {
        impl_->alarms.recordAudit(
            impl_->devices.currentRole(), "RBAC", "AcquisitionService", recipe.recipeId, cmdId,
            "startRun", "权限拒绝：高权限会话已锁定，禁止启动采集任务", false);
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::PermissionDenied, "AcquisitionService",
                            "startRun", "会话已锁定：请先解锁后再启动采集"),
            cmdId);
    }
    ScanRecipe effectiveRecipe = recipe;
    if (impl_->devices.currentRole() == UserRole::Operator) {
        std::optional<ScanRecipe> matchedApproved;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            const auto it = impl_->approvedById.find(recipe.recipeId);
            if (it != impl_->approvedById.end() &&
                recipeParametersMatch(recipe, it->second)) {
                matchedApproved = it->second;
            }
        }
        if (!matchedApproved.has_value()) {
            impl_->alarms.recordAudit(
                impl_->devices.currentRole(), "RBAC", "AcquisitionService", recipe.recipeId, cmdId,
                "startRun", "权限拒绝：操作员禁止提交未批准或已篡改的采集配方", false);
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::PermissionDenied, "AcquisitionService",
                                "startRun", "权限不足：操作员仅可执行未篡改的已批准配方"),
                cmdId);
        }
        effectiveRecipe = *matchedApproved;
        if (effectiveRecipe.projectRoot.empty() && !recipe.projectRoot.empty()) {
            effectiveRecipe.projectRoot = recipe.projectRoot;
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

    const bool needMotion =
        (effectiveRecipe.kind != ScanKind::AreaDR && effectiveRecipe.kind != ScanKind::AreaPreview);
    DeviceLease lease{};
    // Clear the previous run's cancellation before acquiring hardware ownership.
    // A stop raised during lease acquisition must survive worker startup.
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->cachePaused=false;
        impl_->abortRequested = false;
        impl_->pauseRequested = false;
        impl_->abortReason.clear();
        impl_->injectedAbortError = ErrorInfo::none();
    }
    const auto leaseRes = impl_->devices.acquireLease(
        runId, SystemState::Preparing, true, true, needMotion, &lease);
    if (!leaseRes.ok()) return leaseRes;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        RunSummary sum;
        sum.runId = runId;
        sum.recipeName = effectiveRecipe.name;
        sum.pair = effectiveRecipe.pair;
        sum.kind = effectiveRecipe.kind;
        sum.state = RunState::Preparing;
        sum.counts.plannedSamples = live ? 0 : pre.estimatedSamples;
        sum.startedAt = SystemClock::now();
        impl_->currentRun = sum;
        impl_->currentRunLease = lease;
    }
    if(!output.root.isEmpty())ImageSaveService::instance().reserveDisk(QString::fromStdString(runId),output.root,3*pre.estimatedBytes);
    if (outRunId) *outRunId = runId;

    // Freeze immutable copy of ScanRecipe!
    impl_->worker = std::thread([this, effectiveRecipe, runId, lease, live, output]() {
        impl_->executeRunThread(effectiveRecipe, runId, lease, live, output);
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
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::string target;
    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        target = impl_->currentRun        ? impl_->currentRun->runId
                 : impl_->history.empty() ? std::string()
                                          : impl_->history.back().runId;
        finished = impl_->runCv.wait_for(lock, timeout, [this, &target]() {
            return !impl_->currentRun || impl_->currentRun->runId != target;
        });
        if (!finished) {
            return impl_->currentRun.value_or(RunSummary{});
        }
    }
    std::unique_lock lock(impl_->mutex);
    for (auto it = impl_->history.rbegin(); it != impl_->history.rend(); ++it) {
        if (it->runId != target)
            continue;
        auto summary = *it;
        auto record = impl_->archives.find(target);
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
    impl_->aeos->setProjectRoot(root);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->defaultRoot = std::move(root);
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
