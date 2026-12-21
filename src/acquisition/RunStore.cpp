#include "RunStore.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <cstdio>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace ct::acq {
namespace {

std::uint32_t computeCrc32(const std::uint8_t *data, std::size_t len,
                           std::uint32_t seed = 0xFFFFFFFFU) {
    std::uint32_t crc = seed;
    for (std::size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            const std::uint32_t mask = (crc & 1U) ? 0xFFFFFFFFU : 0U;
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

std::string toHex32(std::uint32_t v) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(8) << v;
    return oss.str();
}

std::string sha256File(const std::filesystem::path &path) {
    QFile f(QString::fromStdWString(path.wstring()));
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&f)) return {};
    return QString::fromLatin1(hash.result().toHex()).toStdString();
}

std::string sha256Bytes(const QByteArray &bytes) {
    return QString::fromLatin1(
               QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex())
        .toStdString();
}

bool atomicWriteJson(const std::filesystem::path &target, const QJsonObject &obj,
                     std::string *errOut = nullptr) {
    QSaveFile file(QString::fromStdWString(target.wstring()));
    if (!file.open(QIODevice::WriteOnly)) {
        if (errOut) *errOut = file.errorString().toStdString();
        return false;
    }
    const QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Indented);
    if (file.write(payload) != payload.size() || !file.commit()) {
        if (errOut) *errOut = file.errorString().toStdString();
        return false;
    }
    return true;
}

QJsonObject correctionJson(const CorrectionState &c) {
    return QJsonObject{
        {QStringLiteral("rawUncorrected"), c.rawUncorrected},
        {QStringLiteral("hardwareOffset"), c.hardwareOffset},
        {QStringLiteral("hardwareGain"), c.hardwareGain},
        {QStringLiteral("hardwareDefect"), c.hardwareDefect},
        {QStringLiteral("hostDarkSubtracted"), c.hostDarkSubtracted},
        {QStringLiteral("hostGainNormalized"), c.hostGainNormalized}};
}

const char *triggerModeName(TriggerMode mode) noexcept {
    switch (mode) {
    case TriggerMode::FreeRunning: return "FreeRunning";
    case TriggerMode::SoftwareHandshake: return "SoftwareHandshake";
    case TriggerMode::ExternalHardware: return "ExternalHardware";
    }
    return "FreeRunning";
}

bool isSafeRelativeFileName(const QString &name) {
    if (name.isEmpty()) return false;
    if (name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\')) ||
        name.contains(QLatin1Char(':')) || name == QStringLiteral(".") ||
        name == QStringLiteral("..") || name.contains(QStringLiteral(".."))) {
        return false;
    }
    return true;
}

bool parsePairString(const QString &s, PairId *out) {
    if (s == QStringLiteral("P600_AREA")) { *out = PairId::P600_AREA; return true; }
    if (s == QStringLiteral("P600_LINE")) { *out = PairId::P600_LINE; return true; }
    if (s == QStringLiteral("P300_AREA")) { *out = PairId::P300_AREA; return true; }
    if (s == QStringLiteral("P300_LINE")) { *out = PairId::P300_LINE; return true; }
    return false;
}

bool parseScanKindString(const QString &s, ScanKind *out) {
    if (s == QStringLiteral("AreaPreview")) { *out = ScanKind::AreaPreview; return true; }
    if (s == QStringLiteral("AreaDR")) { *out = ScanKind::AreaDR; return true; }
    if (s == QStringLiteral("LineDR")) { *out = ScanKind::LineDR; return true; }
    if (s == QStringLiteral("AreaStepCT")) { *out = ScanKind::AreaStepCT; return true; }
    if (s == QStringLiteral("AreaContinuousCT")) { *out = ScanKind::AreaContinuousCT; return true; }
    if (s == QStringLiteral("LineCT")) { *out = ScanKind::LineCT; return true; }
    return false;
}

bool countJsonlIndexSamples(const std::filesystem::path &indexPath,
                            std::uint64_t *outSamples) {
    QFile f(QString::fromStdWString(indexPath.wstring()));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return false;
    std::uint64_t total = 0;
    while (!f.atEnd()) {
        const QByteArray line = f.readLine().trimmed();
        if (line.isEmpty()) continue;
        QJsonParseError pe{};
        const auto doc = QJsonDocument::fromJson(line, &pe);
        if (pe.error != QJsonParseError::NoError || !doc.isObject()) return false;
        const auto obj = doc.object();
        const QString kind = obj.value(QStringLiteral("kind")).toString();
        if (kind == QStringLiteral("LineBlock")) {
            const int lc = obj.value(QStringLiteral("lineCount")).toInt(0);
            if (lc <= 0) return false;
            total += static_cast<std::uint64_t>(lc);
        } else if (kind == QStringLiteral("ImageFrame")) {
            ++total;
        } else {
            return false;
        }
    }
    if (outSamples) *outSamples = total;
    return true;
}

} // namespace

struct RunStore::Impl {
    struct CommittedChunk {
        int index = 0;
        std::string fileName;
        std::string indexFileName;
        std::uint64_t bytes = 0;
        std::uint64_t sampleCount = 0;
        std::string crc32Hex;
        std::string sha256Hex;
    };

    std::size_t chunkTargetBytes = 8ULL * 1024ULL * 1024ULL;
    mutable std::mutex mutex;

    bool active = false;
    bool injectedWriteFail = false;
    std::string runId;
    ScanRecipe recipe;
    CorrectionState correctionState;
    std::uint64_t plannedSamples = 0;
    std::uint64_t committedSamples = 0;
    SystemClock::time_point startedAt{};

    std::filesystem::path runDir;
    std::string recipeSha256;
    std::string devicesSha256;
    std::string geometrySha256;
    std::string calibrationSha256;
    std::string autoExposureReportSha256;
    std::string autoExposureContextSha256;

    int openChunkIndex = 0;
    std::filesystem::path openChunkPartPath;
    std::filesystem::path openIndexPartPath;
    std::ofstream chunkStream;
    std::ofstream indexStream;
    std::uint64_t openChunkBytes = 0;
    std::uint64_t openChunkSamples = 0;
    std::uint32_t runningCrcSeed = 0xFFFFFFFFU;

    std::vector<CommittedChunk> committedChunks;

    bool openNextPartFilesLocked(std::string *err) {
        ++openChunkIndex;
        std::ostringstream cName;
        cName << "chunk-" << std::setfill('0') << std::setw(6) << openChunkIndex;
        openChunkPartPath = runDir / "data" / (cName.str() + ".bin.part");

        std::ostringstream iName;
        iName << "samples-" << std::setfill('0') << std::setw(6) << openChunkIndex;
        openIndexPartPath = runDir / "index" / (iName.str() + ".jsonl.part");

        chunkStream.open(openChunkPartPath, std::ios::binary | std::ios::trunc);
        indexStream.open(openIndexPartPath, std::ios::binary | std::ios::trunc);
        if (!chunkStream.is_open() || !indexStream.is_open()) {
            if (err) *err = "无法打开分块临时写入文件";
            return false;
        }
        openChunkBytes = 0;
        openChunkSamples = 0;
        runningCrcSeed = 0xFFFFFFFFU;
        return true;
    }

    QJsonObject buildManifestLocked(RunState state, const RunCounts &counts,
                                    const std::string &reason,
                                    const ErrorInfo &termErr) const {
        QJsonObject m;
        m.insert(QStringLiteral("formatVersion"), 1);
        m.insert(QStringLiteral("runId"), QString::fromStdString(runId));
        m.insert(QStringLiteral("recipeName"), QString::fromStdString(recipe.name));
        m.insert(QStringLiteral("pair"), QString::fromLatin1(toString(recipe.pair)));
        m.insert(QStringLiteral("scanKind"), QString::fromLatin1(toString(recipe.kind)));
        m.insert(QStringLiteral("state"), QString::fromLatin1(toString(state)));
        m.insert(QStringLiteral("correctionState"), correctionJson(correctionState));
        m.insert(QStringLiteral("plannedSamples"), static_cast<qint64>(counts.plannedSamples));
        if (counts.hardwareTriggers.has_value()) {
            m.insert(QStringLiteral("hardwareTriggers"),
                     static_cast<qint64>(*counts.hardwareTriggers));
        } else {
            m.insert(QStringLiteral("hardwareTriggers"), QStringLiteral("unavailable"));
        }
        m.insert(QStringLiteral("receivedSamples"), static_cast<qint64>(counts.receivedSamples));
        m.insert(QStringLiteral("persistedSamples"), static_cast<qint64>(counts.persistedSamples));
        m.insert(QStringLiteral("previewDroppedSamples"),
                 static_cast<qint64>(counts.previewDroppedSamples));

        m.insert(QStringLiteral("recipeSha256"), QString::fromStdString(recipeSha256));
        m.insert(QStringLiteral("devicesSha256"), QString::fromStdString(devicesSha256));
        m.insert(QStringLiteral("geometrySha256"), QString::fromStdString(geometrySha256));
        m.insert(QStringLiteral("calibrationSha256"), QString::fromStdString(calibrationSha256));
        if(!autoExposureReportSha256.empty()) {
            m.insert("sessionType","AutoExposure");
            m.insert("autoExposureReportSha256",QString::fromStdString(autoExposureReportSha256));
            m.insert("autoExposureContextSha256",QString::fromStdString(autoExposureContextSha256));
        }

        const auto startMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 startedAt.time_since_epoch())
                                 .count();
        m.insert(QStringLiteral("startedAtEpochMs"), static_cast<qint64>(startMs));
        if (state == RunState::Completed || state == RunState::Aborted ||
            state == RunState::Failed || state == RunState::Interrupted) {
            const auto endMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   SystemClock::now().time_since_epoch())
                                   .count();
            m.insert(QStringLiteral("finishedAtEpochMs"), static_cast<qint64>(endMs));
        }
        m.insert(QStringLiteral("terminationReason"), QString::fromStdString(reason));
        if (!termErr.ok()) {
            m.insert(QStringLiteral("errorCategory"),
                     QString::fromLatin1(toString(termErr.category)));
            m.insert(QStringLiteral("errorMessage"),
                     QString::fromStdString(termErr.message));
        }

        QJsonArray chunksArr;
        for (const auto &c : committedChunks) {
            chunksArr.append(QJsonObject{
                {QStringLiteral("index"), c.index},
                {QStringLiteral("file"), QString::fromStdString(c.fileName)},
                {QStringLiteral("indexFile"), QString::fromStdString(c.indexFileName)},
                {QStringLiteral("bytes"), static_cast<qint64>(c.bytes)},
                {QStringLiteral("samples"), static_cast<qint64>(c.sampleCount)},
                {QStringLiteral("crc32"), QString::fromStdString(c.crc32Hex)},
                {QStringLiteral("sha256"), QString::fromStdString(c.sha256Hex)}});
        }
        m.insert(QStringLiteral("committedChunks"), chunksArr);
        return m;
    }

    ErrorInfo commitOpenChunkLocked() {
        if (!chunkStream.is_open()) return ErrorInfo::none();
        chunkStream.flush();
        indexStream.flush();
        const bool streamBad = chunkStream.fail() || indexStream.fail();
        chunkStream.close();
        indexStream.close();

        if (injectedWriteFail || streamBad) {
            return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                                   "commitChunk", "分块持久化刷新失败或磁盘已满");
        }
        if (openChunkSamples == 0) {
            std::error_code ec;
            std::filesystem::remove(openChunkPartPath, ec);
            std::filesystem::remove(openIndexPartPath, ec);
            --openChunkIndex;
            return ErrorInfo::none();
        }

        std::ostringstream cName;
        cName << "chunk-" << std::setfill('0') << std::setw(6) << openChunkIndex << ".bin";
        std::ostringstream iName;
        iName << "samples-" << std::setfill('0') << std::setw(6) << openChunkIndex << ".jsonl";

        const auto finalChunkPath = runDir / "data" / cName.str();
        const auto finalIndexPath = runDir / "index" / iName.str();

        std::error_code ec;
        std::filesystem::rename(openChunkPartPath, finalChunkPath, ec);
        if (ec) {
            return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                                   "renameChunk", ec.message());
        }
        std::filesystem::rename(openIndexPartPath, finalIndexPath, ec);
        if (ec) {
            return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                                   "renameIndex", ec.message());
        }

        const std::string chunkSha = sha256File(finalChunkPath);
        if (chunkSha.empty()) {
            return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                                   "hashChunk", "计算已提交分块 SHA-256 失败");
        }

        CommittedChunk cc;
        cc.index = openChunkIndex;
        cc.fileName = cName.str();
        cc.indexFileName = iName.str();
        cc.bytes = openChunkBytes;
        cc.sampleCount = openChunkSamples;
        cc.crc32Hex = toHex32(~runningCrcSeed);
        cc.sha256Hex = chunkSha;

        const std::uint64_t addedSamples = openChunkSamples;
        committedChunks.push_back(std::move(cc));
        committedSamples += addedSamples;

        // Atomic manifest update strictly at chunk commit boundary (R09: roll back in-memory
        // counters if manifest commit fails so committedSampleCount never over-reports)!
        RunCounts interim{plannedSamples, std::nullopt, committedSamples,
                          committedSamples, 0};
        std::string errStr;
        if (!atomicWriteJson(runDir / "manifest.json",
                             buildManifestLocked(RunState::Running, interim, {}, {}),
                             &errStr)) {
            committedChunks.pop_back();
            committedSamples -= addedSamples;
            return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                                   "updateManifest", errStr);
        }
        openChunkBytes = 0;
        openChunkSamples = 0;
        return ErrorInfo::none();
    }
};

RunStore::RunStore(std::size_t chunkTargetBytes)
    : impl_(std::make_unique<Impl>()) {
    impl_->chunkTargetBytes = std::max<std::size_t>(64ULL * 1024ULL, chunkTargetBytes);
}

void RunStore::rollbackUncommitted() {
    std::lock_guard lock(impl_->mutex);
    if(impl_->chunkStream.is_open())impl_->chunkStream.close();
    if(impl_->indexStream.is_open())impl_->indexStream.close();
    impl_->chunkStream.clear();
    impl_->indexStream.clear();
    // Only quarantine the uncommitted tail owned by this transaction.
    if(impl_->openChunkIndex>int(impl_->committedChunks.size())){
        for(auto path:{impl_->openChunkPartPath,impl_->openIndexPartPath}){
            path.replace_extension();
            std::error_code ec;
            if(std::filesystem::exists(path,ec)){
                auto orphan=path;
                orphan+=".failed-"+std::to_string(SystemClock::now().time_since_epoch().count());
                std::filesystem::rename(path,orphan,ec);
            }
        }
    }
    impl_->openChunkIndex=int(impl_->committedChunks.size());
    impl_->openChunkSamples=impl_->openChunkBytes=0;
}
void RunStore::relocateToCopy(const std::filesystem::path &directory) {
    std::lock_guard lock(impl_->mutex);
    impl_->runDir=directory;
}

RunStore::~RunStore() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->chunkStream.is_open()) impl_->chunkStream.close();
    if (impl_->indexStream.is_open()) impl_->indexStream.close();
}

ErrorInfo RunStore::createRun(const std::filesystem::path &projectRoot,
                              const std::string &runId,
                              const ScanRecipe &frozenRecipe,
                              const RunSessionSnapshotInfo &snapshots,
                              std::uint64_t plannedSamples) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (runId.empty() || projectRoot.empty()) {
        return ErrorInfo::make(ErrorCategory::InvalidArgument, "RunStore",
                               "createRun", "runId 或项目根目录为空");
    }
    const auto targetRunDir = projectRoot / "runs" / runId;
    std::error_code ec;
    if (std::filesystem::exists(targetRunDir, ec)) {
        // Section 10.2: runId must NEVER be reused or overwrite an existing run!
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore", "createRun",
                               "目标 Run 目录已存在，禁止复用 runId 或覆盖既有数据");
    }

    for (const char *sub : {"data", "index", "references", "derived"}) {
        std::filesystem::create_directories(targetRunDir / sub, ec);
        if (ec) {
            return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                                   "createDirectories", ec.message());
        }
    }

    // Ensure project.json exists with formatVersion=1 (R09: propagate write failure!)
    const auto projJsonPath = projectRoot / "project.json";
    if (!std::filesystem::exists(projJsonPath, ec)) {
        QJsonObject proj{{QStringLiteral("formatVersion"), 1},
                         {QStringLiteral("application"), QStringLiteral("CTStudio")}};
        std::string projErr;
        if (!atomicWriteJson(projJsonPath, proj, &projErr)) {
            return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                                   "writeProjectJson", projErr);
        }
    }

    auto writeSnapshotDoc = [&](const char *fileName, const QJsonObject &obj,
                                std::string &digestOut) -> bool {
        const QByteArray raw = QJsonDocument(obj).toJson(QJsonDocument::Indented);
        digestOut = sha256Bytes(raw);
        QSaveFile f(QString::fromStdWString((targetRunDir / fileName).wstring()));
        return f.open(QIODevice::WriteOnly) &&
               f.write(raw) == raw.size() && f.commit();
    };

    // R12: Complete versioned recipe.json serialization covering all active scan fields
    QJsonArray explicitAnglesArr;
    for (double a : frozenRecipe.explicitAnglesDeg) explicitAnglesArr.append(a);
    QJsonArray slicePosArr;
    for (double z : frozenRecipe.slicePositionsMm) slicePosArr.append(z);
    QJsonObject lineTrajObj{
        {QStringLiteral("trajectoryVersion"),
         QString::fromStdString(frozenRecipe.lineTrajectory.trajectoryVersion)},
        {QStringLiteral("szStartMm"), frozenRecipe.lineTrajectory.szStartMm},
        {QStringLiteral("szEndMm"), frozenRecipe.lineTrajectory.szEndMm},
        {QStringLiteral("dzStartMm"), frozenRecipe.lineTrajectory.dzStartMm},
        {QStringLiteral("dzEndMm"), frozenRecipe.lineTrajectory.dzEndMm},
        {QStringLiteral("validSzStartMm"), frozenRecipe.lineTrajectory.validSzStartMm},
        {QStringLiteral("validSzEndMm"), frozenRecipe.lineTrajectory.validSzEndMm},
        {QStringLiteral("velocityMmPerSec"), frozenRecipe.lineTrajectory.velocityMmPerSec},
        {QStringLiteral("accelerationMmPerSec2"), frozenRecipe.lineTrajectory.accelerationMmPerSec2},
        {QStringLiteral("maxSyncErrorMm"), frozenRecipe.lineTrajectory.maxSyncErrorMm},
        {QStringLiteral("triggerPitchMm"), frozenRecipe.lineTrajectory.triggerPitchMm}};

    QJsonObject recipeObj{
        {QStringLiteral("formatVersion"), 2},
        {QStringLiteral("recipeId"), QString::fromStdString(frozenRecipe.recipeId)},
        {QStringLiteral("recipeVersion"), static_cast<qint64>(frozenRecipe.recipeVersion)},
        {QStringLiteral("approvedBy"), QString::fromStdString(frozenRecipe.approvedBy)},
        {QStringLiteral("name"), QString::fromStdString(frozenRecipe.name)},
        {QStringLiteral("pair"), QString::fromLatin1(toString(frozenRecipe.pair))},
        {QStringLiteral("kind"), QString::fromLatin1(toString(frozenRecipe.kind))},
        {QStringLiteral("tubeKv"), frozenRecipe.tubeKv},
        {QStringLiteral("tubeMicroAmp"), frozenRecipe.tubeMicroAmp},
        {QStringLiteral("focalSpot"), QString::fromLatin1(toString(frozenRecipe.focalSpot))},
        {QStringLiteral("filterSlot"), frozenRecipe.filterSlot},
        {QStringLiteral("collimatorHorizMm"), frozenRecipe.collimatorHorizMm},
        {QStringLiteral("collimatorVertMm"), frozenRecipe.collimatorVertMm},
        {QStringLiteral("detectorModeId"), frozenRecipe.detectorModeId},
        {QStringLiteral("rateHz"), frozenRecipe.rateHz},
        {QStringLiteral("trigger"), QString::fromLatin1(triggerModeName(frozenRecipe.trigger))},
        {QStringLiteral("frameCount"), static_cast<qint64>(frozenRecipe.frameCount)},
        {QStringLiteral("averageFrames"), static_cast<qint64>(frozenRecipe.averageFrames)},
        {QStringLiteral("savePreviewData"), frozenRecipe.savePreviewData},
        {QStringLiteral("lineTrajectory"), lineTrajObj},
        {QStringLiteral("objectSamplePitchMm"), frozenRecipe.objectSamplePitchMm},
        {QStringLiteral("stitchReverseDirection"), frozenRecipe.stitchReverseDirection},
        {QStringLiteral("startAngleDeg"), frozenRecipe.startAngleDeg},
        {QStringLiteral("scanSpanDeg"), frozenRecipe.scanSpanDeg},
        {QStringLiteral("projectionCount"), static_cast<qint64>(frozenRecipe.projectionCount)},
        {QStringLiteral("rotationDirection"), frozenRecipe.rotationDirection},
        {QStringLiteral("framesPerProjection"), static_cast<qint64>(frozenRecipe.framesPerProjection)},
        {QStringLiteral("settleTimeMs"), frozenRecipe.settleTimeMs},
        {QStringLiteral("discardFrames"), static_cast<qint64>(frozenRecipe.discardFrames)},
        {QStringLiteral("detectorOffsetXMm"), frozenRecipe.detectorOffsetXMm},
        {QStringLiteral("keepXRayOnBetweenSteps"), frozenRecipe.keepXRayOnBetweenSteps},
        {QStringLiteral("continuousAngularVelDegPerSec"), frozenRecipe.continuousAngularVelDegPerSec},
        {QStringLiteral("explicitAnglesDeg"), explicitAnglesArr},
        {QStringLiteral("slicePositionsMm"), slicePosArr},
        {QStringLiteral("linesPerAngle"), static_cast<qint64>(frozenRecipe.linesPerAngle)}};

    QJsonObject devicesObj{
        {QStringLiteral("formatVersion"), 1},
        {QStringLiteral("sourceId"), QString::fromStdString(snapshots.source.identity.logicalId)},
        {QStringLiteral("sourceSerial"), QString::fromStdString(snapshots.source.identity.serialNumber)},
        {QStringLiteral("sourceSimulated"), snapshots.source.identity.simulated},
        {QStringLiteral("detectorId"), QString::fromStdString(snapshots.detector.identity.logicalId)},
        {QStringLiteral("detectorSerial"), QString::fromStdString(snapshots.detector.identity.serialNumber)},
        {QStringLiteral("detectorSimulated"), snapshots.detector.identity.simulated},
        {QStringLiteral("motionSerial"), QString::fromStdString(snapshots.motion.identity.serialNumber)}};

    QJsonObject geomObj{
        {QStringLiteral("formatVersion"), 1},
        {QStringLiteral("version"), QString::fromStdString(snapshots.geometry.version)},
        {QStringLiteral("sodMm"), snapshots.geometry.sodMm},
        {QStringLiteral("sddMm"), snapshots.geometry.sddMm},
        {QStringLiteral("pixelPitchHorizMm"), snapshots.geometry.pixelPitchHorizMm},
        {QStringLiteral("pixelPitchVertMm"), snapshots.geometry.pixelPitchVertMm},
        {QStringLiteral("centerOfRotationOffsetPx"), snapshots.geometry.centerOfRotationOffsetPx},
        {QStringLiteral("detectorTiltDeg"), snapshots.geometry.detectorTiltDeg},
        {QStringLiteral("detectorOffsetXMm"), snapshots.geometry.detectorOffsetXMm}};

    QJsonObject calObj{
        {QStringLiteral("formatVersion"), 1},
        {QStringLiteral("version"), QString::fromStdString(snapshots.calibration.version)},
        {QStringLiteral("sourceSerial"), QString::fromStdString(snapshots.calibration.sourceSerial)},
        {QStringLiteral("detectorSerial"), QString::fromStdString(snapshots.calibration.detectorSerial)},
        {QStringLiteral("darkDigestSha256"), QString::fromStdString(snapshots.calibration.darkDigestSha256)},
        {QStringLiteral("flatDigestSha256"), QString::fromStdString(snapshots.calibration.flatDigestSha256)},
        {QStringLiteral("correctionState"), correctionJson(snapshots.detector.correctionState)}};

    if (!writeSnapshotDoc("recipe.json", recipeObj, impl_->recipeSha256) ||
        !writeSnapshotDoc("devices.json", devicesObj, impl_->devicesSha256) ||
        !writeSnapshotDoc("geometry.json", geomObj, impl_->geometrySha256) ||
        !writeSnapshotDoc("calibration.json", calObj, impl_->calibrationSha256)) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeSnapshots", "写入不可变配置快照失败");
    }

    impl_->active = true;
    impl_->runId = runId;
    impl_->recipe = frozenRecipe;
    impl_->correctionState = snapshots.detector.correctionState;
    impl_->plannedSamples = plannedSamples;
    impl_->committedSamples = 0;
    impl_->startedAt = SystemClock::now();
    impl_->runDir = targetRunDir;
    impl_->openChunkIndex = 0;
    impl_->committedChunks.clear();
    impl_->autoExposureReportSha256.clear();impl_->autoExposureContextSha256.clear();

    RunCounts initCounts{plannedSamples, std::nullopt, 0, 0, 0};
    std::string mErr;
    if (!atomicWriteJson(targetRunDir / "manifest.json",
                         impl_->buildManifestLocked(RunState::Running, initCounts, {}, {}),
                         &mErr)) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "initManifest", mErr);
    }

    std::string partErr;
    if (!impl_->openNextPartFilesLocked(&partErr)) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "openPartFiles", partErr);
    }
    return ErrorInfo::none();
}

ErrorInfo RunStore::writeAutoExposureReport(const QJsonObject &report) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if(!impl_->active||impl_->injectedWriteFail)
        return ErrorInfo::make(ErrorCategory::Storage,"RunStore","AEOSReport","寻优报告未激活或写盘失败");
    std::string err;
    if(!atomicWriteJson(impl_->runDir/"auto-exposure.json",report,&err))
        return ErrorInfo::make(ErrorCategory::Storage,"RunStore","AEOSReport",err);
    impl_->autoExposureReportSha256=sha256File(impl_->runDir/"auto-exposure.json");
    impl_->autoExposureContextSha256=sha256File(impl_->runDir/"aeos-context.json");
    if(impl_->autoExposureReportSha256.empty()||impl_->autoExposureContextSha256.empty())
        return ErrorInfo::make(ErrorCategory::Storage,"RunStore","AEOSReport","报告或冻结上下文无法校验");
    return ErrorInfo::none();
}

ErrorInfo RunStore::appendFrame(const ImageFrame &frame) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->active || !frame.pixels) {
        return ErrorInfo::make(ErrorCategory::InvalidArgument, "RunStore",
                               "appendFrame", "RunStore 未激活或帧像素为空");
    }
    if (impl_->injectedWriteFail) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "appendFrame", "磁盘写入失败或空间不足（T18）");
    }
    if (!impl_->chunkStream.is_open()) {
        std::string err;
        if (!impl_->openNextPartFilesLocked(&err)) {
            return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                                   "openNextPart", err);
        }
    }

    const auto *rawBytes = reinterpret_cast<const std::uint8_t *>(frame.pixels->data());
    const std::size_t byteLen = frame.pixels->size() * sizeof(std::uint16_t);
    const std::uint64_t offset = impl_->openChunkBytes;

    impl_->chunkStream.write(reinterpret_cast<const char *>(rawBytes),
                             static_cast<std::streamsize>(byteLen));
    if (impl_->chunkStream.fail()) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeChunk", "写入原始二进制块失败");
    }
    impl_->runningCrcSeed = ~computeCrc32(rawBytes, byteLen, impl_->runningCrcSeed);

    QJsonObject idx{
        {QStringLiteral("kind"), QStringLiteral("ImageFrame")},
        {QStringLiteral("sequence"), static_cast<qint64>(frame.identity.sequence)},
        {QStringLiteral("epoch"), static_cast<qint64>(frame.identity.acquisitionEpoch)},
        {QStringLiteral("chunkIndex"), impl_->openChunkIndex},
        {QStringLiteral("byteOffset"), static_cast<qint64>(offset)},
        {QStringLiteral("byteLength"), static_cast<qint64>(byteLen)},
        {QStringLiteral("width"), frame.width},
        {QStringLiteral("height"), frame.height},
        {QStringLiteral("strideBytes"), static_cast<qint64>(frame.strideBytes)},
        {QStringLiteral("validBits"), frame.validBits},
        {QStringLiteral("pixelFormat"), QStringLiteral("Mono16LittleEndian")},
        {QStringLiteral("actualKv"), frame.context.actualKv},
        {QStringLiteral("actualMicroAmp"), frame.context.actualMicroAmp},
        {QStringLiteral("xrayReady"), frame.context.xrayReadyThroughout},
        {QStringLiteral("valid"), frame.valid},
        {QStringLiteral("trustedAssociation"), frame.association.trusted}};
    if (frame.association.triggerId.has_value()) {
        idx.insert(QStringLiteral("triggerId"),
                   static_cast<qint64>(*frame.association.triggerId));
    }
    if (frame.association.actualAngleDeg.has_value()) {
        idx.insert(QStringLiteral("actualAngleDeg"),
                   *frame.association.actualAngleDeg);
    }

    if (frame.identity.deviceHardwareSequence.has_value()) {
        idx.insert(QStringLiteral("deviceHardwareSequence"),
                   static_cast<qint64>(*frame.identity.deviceHardwareSequence));
    }
    const QByteArray line = QJsonDocument(idx).toJson(QJsonDocument::Compact) + '\n';
    impl_->indexStream.write(line.constData(), line.size());
    if (impl_->indexStream.fail()) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeFrameIndex", "写入帧索引 JSONL 失败");
    }

    impl_->openChunkBytes += byteLen;
    ++impl_->openChunkSamples;

    if (impl_->openChunkBytes >= impl_->chunkTargetBytes) {
        return impl_->commitOpenChunkLocked();
    }
    return ErrorInfo::none();
}

ErrorInfo RunStore::appendLineBlock(const LineBlock &block) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->active || !block.pixels) {
        return ErrorInfo::make(ErrorCategory::InvalidArgument, "RunStore",
                               "appendLineBlock", "RunStore 未激活或线块数据为空");
    }
    if (impl_->injectedWriteFail) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "appendLineBlock", "磁盘写入失败或空间不足（T18）");
    }
    if (!impl_->chunkStream.is_open()) {
        std::string err;
        if (!impl_->openNextPartFilesLocked(&err)) {
            return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                                   "openNextPart", err);
        }
    }

    const auto *rawBytes = reinterpret_cast<const std::uint8_t *>(block.pixels->data());
    const std::size_t byteLen = block.pixels->size() * sizeof(std::uint16_t);
    const std::uint64_t offset = impl_->openChunkBytes;

    impl_->chunkStream.write(reinterpret_cast<const char *>(rawBytes),
                             static_cast<std::streamsize>(byteLen));
    if (impl_->chunkStream.fail()) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeLineChunk", "写入线块二进制数据失败");
    }
    impl_->runningCrcSeed = ~computeCrc32(rawBytes, byteLen, impl_->runningCrcSeed);

    QJsonArray linesMeta;
    for (const auto &lm : block.perLineAssociation) {
        QJsonObject lo{
            {QStringLiteral("lineSeq"), static_cast<qint64>(lm.lineSequence)},
            {QStringLiteral("valid"), lm.valid}};
        if (lm.triggerId) lo.insert(QStringLiteral("triggerId"), static_cast<qint64>(*lm.triggerId));
        if (lm.actualSzMm) lo.insert(QStringLiteral("actualSzMm"), *lm.actualSzMm);
        if (lm.actualDzMm) lo.insert(QStringLiteral("actualDzMm"), *lm.actualDzMm);
        if (lm.actualAngleDeg) lo.insert(QStringLiteral("actualAngleDeg"), *lm.actualAngleDeg);
        linesMeta.append(lo);
    }

    QJsonObject idx{
        {QStringLiteral("kind"), QStringLiteral("LineBlock")},
        {QStringLiteral("blockSequence"), static_cast<qint64>(block.identity.sequence)},
        {QStringLiteral("epoch"), static_cast<qint64>(block.identity.acquisitionEpoch)},
        {QStringLiteral("startLineSequence"), static_cast<qint64>(block.startLineSequence)},
        {QStringLiteral("lineCount"), block.lineCount},
        {QStringLiteral("channels"), block.channels},
        {QStringLiteral("detectorRows"), block.detectorRows},
        {QStringLiteral("chunkIndex"), impl_->openChunkIndex},
        {QStringLiteral("byteOffset"), static_cast<qint64>(offset)},
        {QStringLiteral("byteLength"), static_cast<qint64>(byteLen)},
        {QStringLiteral("validBits"), block.validBits},
        {QStringLiteral("pixelFormat"), QStringLiteral("Mono16LittleEndian")},
        {QStringLiteral("lines"), linesMeta}};

    const QByteArray line = QJsonDocument(idx).toJson(QJsonDocument::Compact) + '\n';
    impl_->indexStream.write(line.constData(), line.size());
    if (impl_->indexStream.fail()) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeLineIndex", "写入线块索引 JSONL 失败");
    }

    impl_->openChunkBytes += byteLen;
    impl_->openChunkSamples += static_cast<std::uint64_t>(block.lineCount);

    if (impl_->openChunkBytes >= impl_->chunkTargetBytes) {
        return impl_->commitOpenChunkLocked();
    }
    return ErrorInfo::none();
}

ErrorInfo RunStore::recordEvent(const std::string &eventType,
                                const std::string &details) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->runDir.empty()) return ErrorInfo::none();
    const auto evPath = impl_->runDir / "events.jsonl";
    std::ofstream ev(evPath, std::ios::binary | std::ios::app);
    if (!ev.is_open()) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "recordEvent", "无法写入 events.jsonl");
    }
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           SystemClock::now().time_since_epoch())
                           .count();
    QJsonObject o{{QStringLiteral("timestampEpochMs"), static_cast<qint64>(nowMs)},
                  {QStringLiteral("type"), QString::fromStdString(eventType)},
                  {QStringLiteral("details"), QString::fromStdString(details)}};
    const QByteArray row = QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
    ev.write(row.constData(), row.size());
    ev.flush();
    if (!ev.good()) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "recordEvent", "写入 events.jsonl 失败或磁盘已满");
    }
    return ErrorInfo::none();
}

ErrorInfo RunStore::writeReferenceFrame(const std::string &refName,
                                        int width, int height,
                                        const std::vector<std::uint16_t> &pixels) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->runDir.empty()) {
        return ErrorInfo::make(ErrorCategory::NotReady, "RunStore",
                               "writeReferenceFrame", "Run 尚未初始化");
    }
    if (impl_->injectedWriteFail) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeReferenceFrame", "注入的磁盘写失败（R09）");
    }
    const auto binPath = impl_->runDir / "references" / (refName + ".bin");
    std::ofstream out(binPath, std::ios::binary | std::ios::trunc);
    const std::size_t bytes = pixels.size() * sizeof(std::uint16_t);
    out.write(reinterpret_cast<const char *>(pixels.data()),
              static_cast<std::streamsize>(bytes));
    out.flush();
    if (!out.good()) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeReferenceFrame", "写入参考帧失败");
    }
    out.close();

    QJsonObject meta{{QStringLiteral("name"), QString::fromStdString(refName)},
                     {QStringLiteral("width"), width},
                     {QStringLiteral("height"), height},
                     {QStringLiteral("pixelFormat"), QStringLiteral("Mono16LittleEndian")},
                     {QStringLiteral("sha256"), QString::fromStdString(sha256File(binPath))}};
    std::string metaErr;
    if (!atomicWriteJson(impl_->runDir / "references" / (refName + ".json"), meta, &metaErr)) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeReferenceFrameMeta", metaErr);
    }
    return ErrorInfo::none();
}

ErrorInfo RunStore::writeDerivedArtifact(const DerivedImageArtifact &artifact) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->runDir.empty()) {
        return ErrorInfo::make(ErrorCategory::NotReady, "RunStore",
                               "writeDerivedArtifact", "Run 尚未初始化");
    }
    if (impl_->injectedWriteFail) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeDerivedArtifact", "注入的磁盘写失败（R09）");
    }
    const auto binPath = impl_->runDir / "derived" / (artifact.artifactName + ".bin");
    std::ofstream out(binPath, std::ios::binary | std::ios::trunc);
    const std::size_t bytes = artifact.pixels.size() * sizeof(std::uint16_t);
    out.write(reinterpret_cast<const char *>(artifact.pixels.data()),
              static_cast<std::streamsize>(bytes));
    out.flush();
    if (!out.good()) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeDerivedArtifact", "写入派生结果失败");
    }
    out.close();

    QJsonObject meta{
        {QStringLiteral("artifactName"), QString::fromStdString(artifact.artifactName)},
        {QStringLiteral("algorithmVersion"), QString::fromStdString(artifact.algorithmVersion)},
        {QStringLiteral("width"), artifact.width},
        {QStringLiteral("height"), artifact.height},
        {QStringLiteral("validBits"), artifact.validBits},
        {QStringLiteral("sourceSampleCount"), static_cast<qint64>(artifact.sourceSampleCount)},
        {QStringLiteral("sha256"), QString::fromStdString(sha256File(binPath))}};
    std::string metaErr;
    if (!atomicWriteJson(impl_->runDir / "derived" / (artifact.artifactName + ".json"),
                         meta, &metaErr)) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "writeDerivedArtifactMeta", metaErr);
    }
    return ErrorInfo::none();
}

ErrorInfo RunStore::flushAndCommitChunk() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->commitOpenChunkLocked();
}

ErrorInfo RunStore::finalizeCompleted(const RunCounts &finalCounts) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->active) {
        return ErrorInfo::make(ErrorCategory::NotReady, "RunStore",
                               "finalizeCompleted", "Run 未处于活动状态");
    }
    const auto commitErr = impl_->commitOpenChunkLocked();
    if (!commitErr.ok()) {
        impl_->active = false;
        return commitErr;
    }
    if (impl_->committedSamples != finalCounts.plannedSamples ||
        finalCounts.persistedSamples != finalCounts.plannedSamples) {
        return ErrorInfo::make(ErrorCategory::Protocol, "RunStore",
                               "finalizeCompleted",
                               "已持久化采样数与计划采样数不一致，拒绝标记 Completed（Section 8.7/10.3）");
    }
    std::string errStr;
    if (!atomicWriteJson(
            impl_->runDir / "manifest.json",
            impl_->buildManifestLocked(RunState::Completed, finalCounts,
                                       "Normal completion", {}),
            &errStr)) {
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "finalizeCompleted", errStr);
    }
    impl_->active = false;
    return ErrorInfo::none();
}

ErrorInfo RunStore::finalizeNonCompleted(RunState terminalState,
                                         const RunCounts &counts,
                                         const std::string &reason,
                                         const ErrorInfo &err) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->runDir.empty()) return ErrorInfo::none();
    ErrorInfo firstErr;
    if (!impl_->injectedWriteFail) {
        firstErr = impl_->commitOpenChunkLocked();
    } else {
        if (impl_->chunkStream.is_open()) impl_->chunkStream.close();
        if (impl_->indexStream.is_open()) impl_->indexStream.close();
    }
    RunCounts adjusted = counts;
    adjusted.persistedSamples = impl_->committedSamples;
    std::string manifestErr;
    if (!atomicWriteJson(impl_->runDir / "manifest.json",
                         impl_->buildManifestLocked(terminalState, adjusted, reason, err),
                         &manifestErr)) {
        impl_->active = false;
        return ErrorInfo::make(ErrorCategory::Storage, "RunStore",
                               "finalizeNonCompleted", manifestErr);
    }
    impl_->active = false;
    return firstErr;
}

std::filesystem::path RunStore::currentRunDirectory() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->runDir;
}

std::uint64_t RunStore::committedSampleCount() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->committedSamples;
}

std::size_t RunStore::committedChunkCount() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->committedChunks.size();
}

void RunStore::injectWriteFailure(bool fail) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->injectedWriteFail = fail;
}

std::vector<RunSummary> RunStore::inspectAndRecoverProject(
    const std::filesystem::path &projectRoot) {
    std::vector<RunSummary> results;
    const auto runsDir = projectRoot / "runs";
    std::error_code ec;
    if (!std::filesystem::exists(runsDir, ec)) return results;

    for (const auto &entry : std::filesystem::directory_iterator(runsDir, ec)) {
        if (!entry.is_directory()) continue;
        const auto manifestPath = entry.path() / "manifest.json";
        QFile mf(QString::fromStdWString(manifestPath.wstring()));
        if (!mf.open(QIODevice::ReadOnly | QIODevice::Text)) continue;

        QJsonParseError perr{};
        const auto doc = QJsonDocument::fromJson(mf.readAll(), &perr);
        mf.close();
        if (perr.error != QJsonParseError::NoError || !doc.isObject()) continue;

        QJsonObject obj = doc.object();
        const QString stateStr = obj.value(QStringLiteral("state")).toString();
        const bool isTerminal =
            (stateStr == QStringLiteral("Completed") ||
             stateStr == QStringLiteral("Aborted") ||
             stateStr == QStringLiteral("Failed") ||
             stateStr == QStringLiteral("Interrupted"));

        // R05: Verify config snapshot SHAs, every committed chunk SHA-256,
        // safe filename containment, and index file existence + sample count!
        std::vector<std::string> integrityErrors;
        auto checkSnapshot = [&](const char *fileName, const QString &shaKey) {
            const std::string expected = obj.value(shaKey).toString().toStdString();
            if (expected.empty()) return;
            const auto p = entry.path() / fileName;
            if (!std::filesystem::exists(p, ec)) {
                integrityErrors.push_back(std::string("缺少配置快照 ") + fileName);
                return;
            }
            const std::string actual = sha256File(p);
            if (actual.empty() || actual != expected) {
                integrityErrors.push_back(std::string("配置快照校验不匹配 ") + fileName);
            }
        };
        checkSnapshot("recipe.json", QStringLiteral("recipeSha256"));
        checkSnapshot("devices.json", QStringLiteral("devicesSha256"));
        checkSnapshot("geometry.json", QStringLiteral("geometrySha256"));
        checkSnapshot("calibration.json", QStringLiteral("calibrationSha256"));
        if(obj.value("sessionType").toString()=="AutoExposure") {
            if(obj.value("autoExposureReportSha256").toString().isEmpty()||obj.value("autoExposureContextSha256").toString().isEmpty())
                integrityErrors.push_back("AEOS 报告或上下文摘要缺失");
            checkSnapshot("auto-exposure.json","autoExposureReportSha256");
            checkSnapshot("aeos-context.json","autoExposureContextSha256");
        }

        std::uint64_t verifiedSamples = 0;
        const auto chunks = obj.value(QStringLiteral("committedChunks")).toArray();
        for (const auto &cv : chunks) {
            if (!cv.isObject()) {
                integrityErrors.push_back("manifest committedChunks 包含非法条目");
                continue;
            }
            const auto co = cv.toObject();
            const QString fileQ = co.value(QStringLiteral("file")).toString();
            const QString idxQ = co.value(QStringLiteral("indexFile")).toString();
            if (!isSafeRelativeFileName(fileQ) || !isSafeRelativeFileName(idxQ)) {
                integrityErrors.push_back("分块或索引文件名包含非法路径字符");
                continue;
            }
            const auto cPath = entry.path() / "data" / fileQ.toStdString();
            const auto iPath = entry.path() / "index" / idxQ.toStdString();
            const auto expectedSha = co.value(QStringLiteral("sha256")).toString().toStdString();
            const std::uint64_t expectedSamples = static_cast<std::uint64_t>(
                std::max<qint64>(0, co.value(QStringLiteral("samples")).toInteger(0)));

            if (!std::filesystem::exists(cPath, ec)) {
                integrityErrors.push_back("分块数据缺失：" + fileQ.toStdString());
                continue;
            }
            const std::string actualSha = sha256File(cPath);
            if (expectedSha.empty() || actualSha != expectedSha) {
                integrityErrors.push_back("分块 SHA-256 校验损坏：" + fileQ.toStdString());
                continue;
            }
            std::uint64_t indexedSamples = 0;
            if (!std::filesystem::exists(iPath, ec) ||
                !countJsonlIndexSamples(iPath, &indexedSamples) ||
                indexedSamples != expectedSamples) {
                integrityErrors.push_back("索引文件缺失或样本数不匹配：" + idxQ.toStdString());
                continue;
            }
            verifiedSamples += expectedSamples;
        }

        RunSummary sum;
        sum.runId = obj.value(QStringLiteral("runId")).toString().toStdString();
        sum.recipeName = obj.value(QStringLiteral("recipeName")).toString().toStdString();
        PairId parsedPair = PairId::P300_AREA;
        if (parsePairString(obj.value(QStringLiteral("pair")).toString(), &parsedPair)) {
            sum.pair = parsedPair;
        }
        ScanKind parsedKind = ScanKind::AreaDR;
        if (parseScanKindString(obj.value(QStringLiteral("scanKind")).toString(), &parsedKind)) {
            sum.kind = parsedKind;
        }
        sum.runDirectory = entry.path();
        sum.counts.plannedSamples = static_cast<std::uint64_t>(
            std::max<qint64>(0, obj.value(QStringLiteral("plannedSamples")).toInteger(0)));
        sum.counts.receivedSamples = static_cast<std::uint64_t>(
            std::max<qint64>(0, obj.value(QStringLiteral("receivedSamples")).toInteger(0)));
        sum.counts.persistedSamples = verifiedSamples;
        sum.counts.previewDroppedSamples = static_cast<std::uint64_t>(
            std::max<qint64>(0, obj.value(QStringLiteral("previewDroppedSamples")).toInteger(0)));
        if (obj.value(QStringLiteral("hardwareTriggers")).isDouble()) {
            sum.counts.hardwareTriggers = static_cast<std::uint64_t>(
                std::max<qint64>(0, obj.value(QStringLiteral("hardwareTriggers")).toInteger(0)));
        }
        const qint64 startMs = obj.value(QStringLiteral("startedAtEpochMs")).toInteger(0);
        if (startMs > 0) sum.startedAt = SystemClock::time_point(std::chrono::milliseconds(startMs));
        const qint64 endMs = obj.value(QStringLiteral("finishedAtEpochMs")).toInteger(0);
        if (endMs > 0) sum.finishedAt = SystemClock::time_point(std::chrono::milliseconds(endMs));
        sum.terminationReason =
            obj.value(QStringLiteral("terminationReason")).toString().toStdString();

        if (stateStr == QStringLiteral("Completed") &&
            verifiedSamples != sum.counts.plannedSamples) {
            integrityErrors.push_back("Completed 清单有效样本数与计划数不一致");
        }

        if (!integrityErrors.empty()) {
            std::ostringstream oss;
            oss << "数据完整性校验失败（R05）：";
            for (std::size_t i = 0; i < integrityErrors.size(); ++i) {
                if (i > 0) oss << "；";
                oss << integrityErrors[i];
            }
            sum.state = RunState::Failed;
            sum.terminationReason = oss.str();
            sum.terminalError = ErrorInfo::make(
                ErrorCategory::Storage, "RunStore", "IntegrityCheck", oss.str(), 0, true);
        } else if (!isTerminal) {
            // Section 10.3 / T19: Non-terminal run found on restart -> mark Interrupted!
            obj.insert(QStringLiteral("state"), QStringLiteral("Interrupted"));
            obj.insert(QStringLiteral("persistedSamples"),
                       static_cast<qint64>(verifiedSamples));
            obj.insert(QStringLiteral("terminationReason"),
                       QStringLiteral("Detected unfinished run on startup recovery"));
            atomicWriteJson(manifestPath, obj);
            sum.state = RunState::Interrupted;
            sum.terminationReason = "Detected unfinished run on startup recovery";
        } else if (stateStr == QStringLiteral("Completed")) {
            sum.state = RunState::Completed;
        } else if (stateStr == QStringLiteral("Aborted")) {
            sum.state = RunState::Aborted;
        } else if (stateStr == QStringLiteral("Failed")) {
            sum.state = RunState::Failed;
        } else {
            sum.state = RunState::Interrupted;
        }
        results.push_back(std::move(sum));
    }
    return results;
}

} // namespace ct::acq
