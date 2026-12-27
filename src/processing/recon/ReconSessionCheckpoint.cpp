#include "processing/recon/ReconSessionCheckpoint.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <cstring>
#include <set>
#include <unordered_map>

namespace ct::recon {
namespace {

QString sanitizeTaskSegment(const QString &raw) {
    QString out;
    out.reserve(raw.size());
    for (QChar ch : raw) {
        if (ch.isLetterOrNumber() || ch == QLatin1Char('_') || ch == QLatin1Char('-')) {
            out.append(ch);
        } else {
            out.append(QLatin1Char('_'));
        }
    }
    return out.isEmpty() ? QStringLiteral("default_task") : out;
}

QString sha256OfBytes(const char *data, qint64 len) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    if (data && len > 0) h.addData(QByteArrayView(data, len));
    return QString::fromLatin1(h.result().toHex());
}

SessionExecutionPhase phaseFromString(const QString &s) {
    if (s == QStringLiteral("AutoCorProbe")) return SessionExecutionPhase::AutoCorProbe;
    if (s == QStringLiteral("IncrementalBatch")) return SessionExecutionPhase::IncrementalBatch;
    if (s == QStringLiteral("HelicalSlab")) return SessionExecutionPhase::HelicalSlab;
    if (s == QStringLiteral("Stage2SlabRar")) return SessionExecutionPhase::Stage2SlabRar;
    if (s == QStringLiteral("Stage2VolumetricMarBhc")) return SessionExecutionPhase::Stage2VolumetricMarBhc;
    if (s == QStringLiteral("FinalExport")) return SessionExecutionPhase::FinalExport;
    if (s == QStringLiteral("Completed")) return SessionExecutionPhase::Completed;
    return SessionExecutionPhase::Idle;
}

ResumeGranularity granularityFromString(const QString &s) {
    if (s == QStringLiteral("InPlaceViewBatch")) return ResumeGranularity::InPlaceViewBatch;
    if (s == QStringLiteral("InPlaceSlabBoundary")) return ResumeGranularity::InPlaceSlabBoundary;
    if (s == QStringLiteral("StageRestart")) return ResumeGranularity::StageRestart;
    return ResumeGranularity::FromStart;
}

CorSolveStatus corStatusFromString(const QString &s) {
    if (s == QStringLiteral("WaitingForCoverage")) return CorSolveStatus::WaitingForCoverage;
    if (s == QStringLiteral("SolvedLocked")) return CorSolveStatus::SolvedLocked;
    if (s == QStringLiteral("FailedLowConfidence")) return CorSolveStatus::FailedLowConfidence;
    return CorSolveStatus::NotRequired;
}

CorCenterSource corSourceFromString(const QString &s) {
    if (s == QStringLiteral("HistoricalVerifiedSeed")) return CorCenterSource::HistoricalVerifiedSeed;
    if (s == QStringLiteral("NominalGeometrySeed")) return CorCenterSource::NominalGeometrySeed;
    if (s == QStringLiteral("CurrentScanAutoConfirmed")) return CorCenterSource::CurrentScanAutoConfirmed;
    return CorCenterSource::LockedManual;
}

bool isSafeSlabFileName(const QString &name, int slabIdx) {
    return name == QStringLiteral("slab_%1.bin").arg(slabIdx);
}

bool computeRequiredSlabIndices(const SessionCheckpointData &meta,
                                const CheckpointVolumeLayout &expectedLayout,
                                const std::vector<CheckpointSlabLayoutEntry> &savedLayout,
                                std::set<int> *outRequired,
                                QString *outError) {
    outRequired->clear();
    const int totalSlabs = static_cast<int>(expectedLayout.slabs.size());
    const bool noWorkStarted = (meta.processedUpToIndex == 0 && meta.completedSlabs == 0 &&
                                meta.stage2CompletedSlabCount == 0 && meta.exportedSliceCount == 0);
    if (noWorkStarted) {
        return true; // Legal empty slab list before any computation has started
    }

    if (expectedLayout.modality == ReconModality::ConeBeam) {
        if (meta.exportedSliceCount > 0 || meta.parkedPhase == SessionExecutionPhase::FinalExport) {
            for (const auto &s : expectedLayout.slabs) outRequired->insert(s.slabIndex);
            return true;
        }
        if (meta.stage2CompletedSlabCount > 0) {
            for (int i = 0; i < meta.stage2CompletedSlabCount && i < totalSlabs; ++i) {
                outRequired->insert(expectedLayout.slabs[static_cast<std::size_t>(i)].slabIndex);
            }
            return true;
        }
        if (meta.completedSlabs >= totalSlabs && totalSlabs > 0) {
            for (const auto &s : expectedLayout.slabs) outRequired->insert(s.slabIndex);
            return true;
        }
        for (const auto &s : expectedLayout.slabs) {
            if (s.resident) outRequired->insert(s.slabIndex);
        }
        if (outRequired->empty() && totalSlabs > 0) {
            if (outError) *outError = QStringLiteral("CBCT checkpoint reports progress with zero resident slabs");
            return false;
        }
        return true;
    }

    if (expectedLayout.modality == ReconModality::Helical) {
        std::set<int> layoutCompleted;
        for (const auto &s : savedLayout) {
            if (s.completed) layoutCompleted.insert(s.slabIndex);
        }
        if (static_cast<int>(layoutCompleted.size()) != meta.completedSlabs) {
            if (outError) {
                *outError = QStringLiteral("Helical checkpoint completedSlabs (%1) disagrees with slabLayout (%2)")
                                .arg(meta.completedSlabs)
                                .arg(layoutCompleted.size());
            }
            return false;
        }
        if (meta.processedUpToIndex > 0 && meta.completedSlabs == 0) {
            if (outError) *outError = QStringLiteral("Helical checkpoint has processedUpToIndex > 0 with completedSlabs == 0");
            return false;
        }
        if (meta.exportedSliceCount > 0 || meta.parkedPhase == SessionExecutionPhase::FinalExport) {
            if (static_cast<int>(layoutCompleted.size()) != totalSlabs) {
                if (outError) *outError = QStringLiteral("Helical checkpoint in FinalExport is missing completed slabs");
                return false;
            }
        }
        *outRequired = std::move(layoutCompleted);
        return true;
    }

    return true;
}

} // namespace

QString makeReconRoiSignature(const ReconRoiBox &roi, const ReconGeometry &g) {
    return QStringLiteral("%1,%2,%3,%4,%5,%6|%7,%8")
        .arg(roi.xMinMm, 0, 'f', 4)
        .arg(roi.xMaxMm, 0, 'f', 4)
        .arg(roi.yMinMm, 0, 'f', 4)
        .arg(roi.yMaxMm, 0, 'f', 4)
        .arg(roi.zMinMm, 0, 'f', 4)
        .arg(roi.zMaxMm, 0, 'f', 4)
        .arg(g.voxelWidthMm, 0, 'f', 6)
        .arg(g.voxelHeightMm, 0, 'f', 6);
}

QString computeReconOptionsDigestSha256(const ReconSessionHeader &header,
                                        const ReconRoiBox &roi,
                                        const IncrementalSessionOptions &opts) {
    const ReconGeometry g = header.toBaseReconGeometry();
    const QString canonical = QStringLiteral(
        "run=%1|sha=%2|calib=%3|mod=%4|roi=%5|kern=%6|bit=%7|pfx=%8|"
        "rar=%9:%10:%11:%12|bhc=%13:%14:%15:%16:%17:%18|mar=%19:%20:%21:%22|tau=%23")
        .arg(header.runId)
        .arg(header.rawSessionSha256)
        .arg(header.geomCalibVersion)
        .arg(static_cast<int>(header.modality))
        .arg(makeReconRoiSignature(roi, g))
        .arg(static_cast<int>(opts.filterKernel))
        .arg(static_cast<int>(opts.exportOpts.bitDepth))
        .arg(opts.exportOpts.filePrefix)
        .arg(opts.artifacts.ring.enabled ? 1 : 0)
        .arg(static_cast<int>(opts.artifacts.ring.method))
        .arg(opts.artifacts.ring.strength, 0, 'f', 4)
        .arg(opts.artifacts.ring.radiusPx)
        .arg(opts.artifacts.bhc.enabled ? 1 : 0)
        .arg(static_cast<int>(opts.artifacts.bhc.method))
        .arg(opts.artifacts.bhc.strengthPct, 0, 'f', 3)
        .arg(opts.artifacts.bhc.polyCoeffs[0], 0, 'f', 6)
        .arg(opts.artifacts.bhc.polyCoeffs[1], 0, 'f', 6)
        .arg(opts.artifacts.bhc.polyCoeffs[2], 0, 'f', 6)
        .arg(opts.artifacts.mar.enabled ? 1 : 0)
        .arg(static_cast<int>(opts.artifacts.mar.method))
        .arg(opts.artifacts.mar.metalThreshold, 0, 'f', 5)
        .arg(opts.artifacts.mar.strengthPct, 0, 'f', 3)
        .arg(header.txOffset.effectiveTauMm(), 0, 'f', 5);
    const QByteArray utf8 = canonical.toUtf8();
    return sha256OfBytes(utf8.constData(), utf8.size());
}

QString resolveTaskCheckpointDir(const IncrementalSessionOptions &opts, const QString &runId) {
    if (opts.exportOpts.outputDir.trimmed().isEmpty()) return {};
    const QString tid = opts.taskId.trimmed().isEmpty() ? runId : opts.taskId.trimmed();
    return QDir(opts.exportOpts.outputDir)
        .filePath(QStringLiteral(".recon_checkpoints/%1").arg(sanitizeTaskSegment(tid)));
}

bool saveSessionCheckpointAtomic(const QString &checkpointDir,
                                 const SessionCheckpointData &meta,
                                 const std::vector<std::pair<int, const std::vector<float> *>> &slabBuffers,
                                 QString *error) {
    if (checkpointDir.trimmed().isEmpty()) return true;
    const QFileInfo dirFi(checkpointDir);
    if (dirFi.exists() && !dirFi.isDir()) {
        if (error) *error = QStringLiteral("Checkpoint path exists as non-directory file: %1").arg(checkpointDir);
        return false;
    }
    if (!QDir().mkpath(checkpointDir) || !QFileInfo(checkpointDir).isDir()) {
        if (error) *error = QStringLiteral("Failed to create checkpoint dir: %1").arg(checkpointDir);
        return false;
    }

    std::unordered_map<int, CheckpointSlabLayoutEntry> layoutByIdx;
    layoutByIdx.reserve(meta.layout.slabs.size());
    for (const auto &le : meta.layout.slabs) {
        layoutByIdx.emplace(le.slabIndex, le);
    }

    QJsonArray slabsArr;
    std::set<int> seenSaved;
    for (const auto &kv : slabBuffers) {
        const int slabIdx = kv.first;
        const std::vector<float> *buf = kv.second;
        if (!buf || buf->empty()) continue;
        if (!seenSaved.insert(slabIdx).second) {
            if (error) *error = QStringLiteral("Duplicate slab #%1 passed to checkpoint writer").arg(slabIdx);
            return false;
        }
        const auto lit = layoutByIdx.find(slabIdx);
        if (lit == layoutByIdx.end()) {
            if (error) *error = QStringLiteral("Out-of-layout slab #%1 passed to checkpoint writer").arg(slabIdx);
            return false;
        }
        const qint64 expBytes = static_cast<qint64>(lit->second.zCount) *
                                static_cast<qint64>(meta.layout.ny) *
                                static_cast<qint64>(meta.layout.nx) *
                                static_cast<qint64>(sizeof(float));
        const qint64 byteLen = static_cast<qint64>(buf->size() * sizeof(float));
        if (expBytes <= 0 || byteLen != expBytes) {
            if (error) *error = QStringLiteral("Slab #%1 buffer length mismatch on checkpoint write").arg(slabIdx);
            return false;
        }
        const QString fileName = QStringLiteral("slab_%1.bin").arg(slabIdx);
        const QString fullPath = QDir(checkpointDir).filePath(fileName);
        QSaveFile sf(fullPath);
        if (!sf.open(QIODevice::WriteOnly)) {
            if (error) *error = QStringLiteral("Failed to open slab checkpoint %1: %2").arg(fullPath, sf.errorString());
            return false;
        }
        const char *rawPtr = reinterpret_cast<const char *>(buf->data());
        if (sf.write(rawPtr, byteLen) != byteLen || !sf.commit()) {
            if (error) *error = QStringLiteral("Failed to write/commit slab checkpoint %1: %2").arg(fullPath, sf.errorString());
            return false;
        }
        QJsonObject sObj;
        sObj.insert(QStringLiteral("slabIndex"), slabIdx);
        sObj.insert(QStringLiteral("zStart"), lit->second.zStart);
        sObj.insert(QStringLiteral("zCount"), lit->second.zCount);
        sObj.insert(QStringLiteral("file"), fileName);
        sObj.insert(QStringLiteral("byteLength"), byteLen);
        sObj.insert(QStringLiteral("sha256"), sha256OfBytes(rawPtr, byteLen));
        slabsArr.append(sObj);
    }

    QJsonArray layoutArr;
    for (const auto &le : meta.layout.slabs) {
        QJsonObject lo;
        lo.insert(QStringLiteral("slabIndex"), le.slabIndex);
        lo.insert(QStringLiteral("zStart"), le.zStart);
        lo.insert(QStringLiteral("zCount"), le.zCount);
        lo.insert(QStringLiteral("resident"), le.resident);
        lo.insert(QStringLiteral("completed"), le.completed);
        layoutArr.append(lo);
    }
    QJsonObject volLayoutObj;
    volLayoutObj.insert(QStringLiteral("modality"), static_cast<int>(meta.layout.modality));
    volLayoutObj.insert(QStringLiteral("nx"), meta.layout.nx);
    volLayoutObj.insert(QStringLiteral("ny"), meta.layout.ny);
    volLayoutObj.insert(QStringLiteral("totalNz"), meta.layout.totalNz);
    volLayoutObj.insert(QStringLiteral("plannedProjectionCount"), meta.layout.plannedProjectionCount);
    volLayoutObj.insert(QStringLiteral("totalSlabs"), static_cast<int>(meta.layout.slabs.size()));
    volLayoutObj.insert(QStringLiteral("slabLayout"), layoutArr);

    QJsonObject root;
    root.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-checkpoint/v1"));
    root.insert(QStringLiteral("schemaVersion"), meta.schemaVersion);
    root.insert(QStringLiteral("taskId"), meta.taskId);
    root.insert(QStringLiteral("runId"), meta.runId);
    root.insert(QStringLiteral("geomCalibVersion"), meta.geomCalibVersion);
    root.insert(QStringLiteral("scanSessionSha256"), meta.scanSessionSha256);
    root.insert(QStringLiteral("roiSignature"), meta.roiSignature);
    root.insert(QStringLiteral("paramDigestSha256"), meta.paramDigestSha256);
    root.insert(QStringLiteral("state"), sessionRunStateToString(meta.state));
    root.insert(QStringLiteral("parkedPhase"), sessionExecutionPhaseToString(meta.parkedPhase));
    root.insert(QStringLiteral("resumeGranularity"), resumeGranularityToString(meta.resumeGranularity));
    root.insert(QStringLiteral("processedUpToIndex"), meta.processedUpToIndex);
    root.insert(QStringLiteral("reusableOfficialViewsCommitted"), meta.reusableOfficialViewsCommitted);
    root.insert(QStringLiteral("completedSlabs"), meta.completedSlabs);
    root.insert(QStringLiteral("reusableOfficialSlabsCompleted"), meta.reusableOfficialSlabsCompleted);
    root.insert(QStringLiteral("stage2CompletedSlabCount"), meta.stage2CompletedSlabCount);
    root.insert(QStringLiteral("exportedSliceCount"), meta.exportedSliceCount);
    root.insert(QStringLiteral("exportFloatMin"), static_cast<double>(meta.exportFloatMin));
    root.insert(QStringLiteral("exportFloatMax"), static_cast<double>(meta.exportFloatMax));
    root.insert(QStringLiteral("activeUCorPx"), meta.activeUCorPx);
    root.insert(QStringLiteral("volumeLayout"), volLayoutObj);

    QJsonObject corObj;
    corObj.insert(QStringLiteral("status"), corSolveStatusToString(meta.corRecord.status));
    corObj.insert(QStringLiteral("centerSource"), corCenterSourceToString(meta.corRecord.centerSource));
    corObj.insert(QStringLiteral("provisionalCorResidualPx"), meta.corRecord.provisionalCorResidualPx);
    corObj.insert(QStringLiteral("solvedCorResidualPx"), meta.corRecord.solvedCorResidualPx);
    corObj.insert(QStringLiteral("confidence"), meta.corRecord.confidence);
    corObj.insert(QStringLiteral("solvedAtContiguousView"), meta.corRecord.solvedAtContiguousView);
    corObj.insert(QStringLiteral("lastAttemptedContiguousView"), meta.corRecord.lastAttemptedContiguousView);
    corObj.insert(QStringLiteral("reusedProvisionalAccumulation"), meta.corRecord.reusedProvisionalAccumulation);
    corObj.insert(QStringLiteral("replayTriggered"), meta.corRecord.replayTriggered);
    corObj.insert(QStringLiteral("matchedHistoryRunId"), meta.corRecord.matchedHistoryRunId);
    corObj.insert(QStringLiteral("note"), meta.corRecord.note);
    root.insert(QStringLiteral("corRecord"), corObj);
    root.insert(QStringLiteral("slabs"), slabsArr);

    const QString jsonPath = QDir(checkpointDir).filePath(QStringLiteral("checkpoint.json"));
    const QByteArray jsonBytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
    QSaveFile mf(jsonPath);
    if (!mf.open(QIODevice::WriteOnly)) {
        if (error) *error = QStringLiteral("Failed to open checkpoint.json for write: %1").arg(mf.errorString());
        return false;
    }
    if (mf.write(jsonBytes) != jsonBytes.size() || !mf.commit()) {
        if (error) *error = QStringLiteral("Failed to write/commit checkpoint.json: %1").arg(mf.errorString());
        return false;
    }
    return true;
}

CheckpointLoadStatus loadAndVerifySessionCheckpoint(
    const QString &checkpointDir,
    const QString &expectedRunId,
    const QString &expectedGeomVer,
    const QString &expectedSessionSha,
    const QString &expectedParamDigest,
    const CheckpointVolumeLayout &expectedLayout,
    SessionCheckpointData *outMeta,
    std::vector<std::pair<int, std::vector<float>>> *outStagedSlabs,
    QString *outReason) {
    if (checkpointDir.trimmed().isEmpty()) return CheckpointLoadStatus::NotFound;
    const QString jsonPath = QDir(checkpointDir).filePath(QStringLiteral("checkpoint.json"));
    if (!QFileInfo::exists(jsonPath)) return CheckpointLoadStatus::NotFound;

    QFile f(jsonPath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (outReason) *outReason = QStringLiteral("Cannot open checkpoint.json");
        return CheckpointLoadStatus::CorruptFallback;
    }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        if (outReason) *outReason = QStringLiteral("Corrupt checkpoint.json (%1)").arg(pe.errorString());
        return CheckpointLoadStatus::CorruptFallback;
    }
    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("schema")).toString() != QStringLiteral("ctstudio-recon-checkpoint/v1")) {
        if (outReason) *outReason = QStringLiteral("Unsupported checkpoint schema");
        return CheckpointLoadStatus::CorruptFallback;
    }

    const QString ckRunId = root.value(QStringLiteral("runId")).toString();
    const QString ckGeomVer = root.value(QStringLiteral("geomCalibVersion")).toString();
    const QString ckSessSha = root.value(QStringLiteral("scanSessionSha256")).toString();
    const QString ckParamSha = root.value(QStringLiteral("paramDigestSha256")).toString();
    if (ckRunId != expectedRunId || ckGeomVer != expectedGeomVer ||
        ckSessSha.compare(expectedSessionSha, Qt::CaseInsensitive) != 0 ||
        ckParamSha.compare(expectedParamDigest, Qt::CaseInsensitive) != 0) {
        if (outReason) {
            *outReason = QStringLiteral("Checkpoint version/parameter mismatch (runId/geomCalib/sessionSha/paramDigest changed)");
        }
        return CheckpointLoadStatus::VersionConflict;
    }

    // Strict volume & slab layout verification (rejects missing/mismatched layout)
    const QJsonValue vlVal = root.value(QStringLiteral("volumeLayout"));
    if (!vlVal.isObject()) {
        if (outReason) *outReason = QStringLiteral("Checkpoint missing volumeLayout descriptor");
        return CheckpointLoadStatus::CorruptFallback;
    }
    const QJsonObject vlObj = vlVal.toObject();
    const int ckMod = vlObj.value(QStringLiteral("modality")).toInt(-1);
    const int ckNx = vlObj.value(QStringLiteral("nx")).toInt(0);
    const int ckNy = vlObj.value(QStringLiteral("ny")).toInt(0);
    const int ckNz = vlObj.value(QStringLiteral("totalNz")).toInt(0);
    const int ckPlanned = vlObj.value(QStringLiteral("plannedProjectionCount")).toInt(0);
    const int ckTotalSlabs = vlObj.value(QStringLiteral("totalSlabs")).toInt(-1);
    const QJsonArray layoutArr = vlObj.value(QStringLiteral("slabLayout")).toArray();
    if (ckMod != static_cast<int>(expectedLayout.modality) ||
        ckNx != expectedLayout.nx || ckNy != expectedLayout.ny || ckNz != expectedLayout.totalNz ||
        ckPlanned != expectedLayout.plannedProjectionCount ||
        ckTotalSlabs != static_cast<int>(expectedLayout.slabs.size()) ||
        layoutArr.size() != static_cast<int>(expectedLayout.slabs.size())) {
        if (outReason) *outReason = QStringLiteral("Checkpoint volumeLayout mismatch with current session geometry/slabs");
        return CheckpointLoadStatus::CorruptFallback;
    }

    std::vector<CheckpointSlabLayoutEntry> savedLayout;
    savedLayout.reserve(expectedLayout.slabs.size());
    std::unordered_map<int, CheckpointSlabLayoutEntry> expectedByIdx;
    for (int i = 0; i < layoutArr.size(); ++i) {
        const QJsonObject lo = layoutArr[i].toObject();
        CheckpointSlabLayoutEntry le;
        le.slabIndex = lo.value(QStringLiteral("slabIndex")).toInt(-1);
        le.zStart = lo.value(QStringLiteral("zStart")).toInt(-1);
        le.zCount = lo.value(QStringLiteral("zCount")).toInt(0);
        le.resident = lo.value(QStringLiteral("resident")).toBool(false);
        le.completed = lo.value(QStringLiteral("completed")).toBool(false);
        const auto &exp = expectedLayout.slabs[static_cast<std::size_t>(i)];
        if (le.slabIndex != exp.slabIndex || le.zStart != exp.zStart || le.zCount != exp.zCount) {
            if (outReason) *outReason = QStringLiteral("Checkpoint slabLayout entry #%1 mismatch").arg(i);
            return CheckpointLoadStatus::CorruptFallback;
        }
        savedLayout.push_back(le);
        expectedByIdx.emplace(exp.slabIndex, exp);
    }

    SessionCheckpointData meta;
    meta.taskId = root.value(QStringLiteral("taskId")).toString();
    meta.runId = ckRunId;
    meta.geomCalibVersion = ckGeomVer;
    meta.scanSessionSha256 = ckSessSha;
    meta.roiSignature = root.value(QStringLiteral("roiSignature")).toString();
    meta.paramDigestSha256 = ckParamSha;
    meta.parkedPhase = phaseFromString(root.value(QStringLiteral("parkedPhase")).toString());
    meta.resumeGranularity = granularityFromString(root.value(QStringLiteral("resumeGranularity")).toString());
    meta.processedUpToIndex = root.value(QStringLiteral("processedUpToIndex")).toInt(-1);
    meta.reusableOfficialViewsCommitted = root.value(QStringLiteral("reusableOfficialViewsCommitted")).toInt(-1);
    meta.completedSlabs = root.value(QStringLiteral("completedSlabs")).toInt(-1);
    meta.reusableOfficialSlabsCompleted = root.value(QStringLiteral("reusableOfficialSlabsCompleted")).toInt(-1);
    meta.stage2CompletedSlabCount = root.value(QStringLiteral("stage2CompletedSlabCount")).toInt(-1);
    meta.exportedSliceCount = root.value(QStringLiteral("exportedSliceCount")).toInt(-1);
    meta.exportFloatMin = static_cast<float>(root.value(QStringLiteral("exportFloatMin")).toDouble(0.0));
    meta.exportFloatMax = static_cast<float>(root.value(QStringLiteral("exportFloatMax")).toDouble(1.0));
    meta.activeUCorPx = root.value(QStringLiteral("activeUCorPx")).toDouble(0.0);
    meta.layout = expectedLayout;
    meta.layout.slabs = savedLayout;

    const int totalSlabs = static_cast<int>(expectedLayout.slabs.size());
    if (meta.processedUpToIndex < 0 || meta.processedUpToIndex > expectedLayout.plannedProjectionCount ||
        meta.reusableOfficialViewsCommitted < 0 || meta.reusableOfficialViewsCommitted > meta.processedUpToIndex ||
        meta.completedSlabs < 0 || meta.completedSlabs > totalSlabs ||
        meta.reusableOfficialSlabsCompleted < 0 || meta.reusableOfficialSlabsCompleted > meta.completedSlabs ||
        meta.stage2CompletedSlabCount < 0 || meta.stage2CompletedSlabCount > totalSlabs ||
        meta.exportedSliceCount < 0 || meta.exportedSliceCount > expectedLayout.totalNz) {
        if (outReason) *outReason = QStringLiteral("Checkpoint progress counters out of valid bounds");
        return CheckpointLoadStatus::CorruptFallback;
    }

    const QJsonObject corObj = root.value(QStringLiteral("corRecord")).toObject();
    meta.corRecord.status = corStatusFromString(corObj.value(QStringLiteral("status")).toString());
    meta.corRecord.centerSource = corSourceFromString(corObj.value(QStringLiteral("centerSource")).toString());
    meta.corRecord.provisionalCorResidualPx = corObj.value(QStringLiteral("provisionalCorResidualPx")).toDouble(0.0);
    meta.corRecord.solvedCorResidualPx = corObj.value(QStringLiteral("solvedCorResidualPx")).toDouble(0.0);
    meta.corRecord.confidence = corObj.value(QStringLiteral("confidence")).toDouble(0.0);
    meta.corRecord.solvedAtContiguousView = corObj.value(QStringLiteral("solvedAtContiguousView")).toInt(0);
    meta.corRecord.lastAttemptedContiguousView = corObj.value(QStringLiteral("lastAttemptedContiguousView")).toInt(0);
    meta.corRecord.reusedProvisionalAccumulation = corObj.value(QStringLiteral("reusedProvisionalAccumulation")).toBool(false);
    meta.corRecord.replayTriggered = corObj.value(QStringLiteral("replayTriggered")).toBool(false);
    meta.corRecord.matchedHistoryRunId = corObj.value(QStringLiteral("matchedHistoryRunId")).toString();
    meta.corRecord.note = corObj.value(QStringLiteral("note")).toString();

    std::set<int> requiredSlabs;
    if (!computeRequiredSlabIndices(meta, expectedLayout, savedLayout, &requiredSlabs, outReason)) {
        return CheckpointLoadStatus::CorruptFallback;
    }

    const QJsonValue slabsVal = root.value(QStringLiteral("slabs"));
    if (!slabsVal.isArray()) {
        if (outReason) *outReason = QStringLiteral("Checkpoint slabs field is missing or not an array");
        return CheckpointLoadStatus::CorruptFallback;
    }
    const QJsonArray slabsArr = slabsVal.toArray();
    std::set<int> seenSlabIndices;
    std::vector<std::pair<int, std::vector<float>>> staged;
    staged.reserve(static_cast<std::size_t>(slabsArr.size()));

    for (const QJsonValue &sv : slabsArr) {
        if (!sv.isObject()) {
            if (outReason) *outReason = QStringLiteral("Malformed slab entry in checkpoint.json");
            return CheckpointLoadStatus::CorruptFallback;
        }
        const QJsonObject sObj = sv.toObject();
        const int slabIdx = sObj.value(QStringLiteral("slabIndex")).toInt(-1);
        const QString file = sObj.value(QStringLiteral("file")).toString();
        const qint64 expLen = static_cast<qint64>(sObj.value(QStringLiteral("byteLength")).toInteger(-1));
        const QString expSha = sObj.value(QStringLiteral("sha256")).toString();
        const auto expIt = expectedByIdx.find(slabIdx);
        if (expIt == expectedByIdx.end()) {
            if (outReason) *outReason = QStringLiteral("Out-of-range slabIndex #%1 in checkpoint.json").arg(slabIdx);
            return CheckpointLoadStatus::CorruptFallback;
        }
        if (!seenSlabIndices.insert(slabIdx).second) {
            if (outReason) *outReason = QStringLiteral("Duplicate slabIndex #%1 in checkpoint.json").arg(slabIdx);
            return CheckpointLoadStatus::CorruptFallback;
        }
        if (!isSafeSlabFileName(file, slabIdx)) {
            if (outReason) *outReason = QStringLiteral("Invalid slab filename %1 for slab #%2").arg(file).arg(slabIdx);
            return CheckpointLoadStatus::CorruptFallback;
        }
        const int ckZStart = sObj.value(QStringLiteral("zStart")).toInt(expIt->second.zStart);
        const int ckZCount = sObj.value(QStringLiteral("zCount")).toInt(expIt->second.zCount);
        const qint64 expectedBytes = static_cast<qint64>(expIt->second.zCount) *
                                     static_cast<qint64>(expectedLayout.ny) *
                                     static_cast<qint64>(expectedLayout.nx) *
                                     static_cast<qint64>(sizeof(float));
        if (ckZStart != expIt->second.zStart || ckZCount != expIt->second.zCount ||
            expLen <= 0 || expLen != expectedBytes || expSha.size() != 64) {
            if (outReason) *outReason = QStringLiteral("Slab #%1 layout/length/hash metadata mismatch").arg(slabIdx);
            return CheckpointLoadStatus::CorruptFallback;
        }
        QFile sf(QDir(checkpointDir).filePath(file));
        if (!sf.open(QIODevice::ReadOnly) || sf.size() != expLen) {
            if (outReason) *outReason = QStringLiteral("Missing or truncated slab checkpoint %1").arg(file);
            return CheckpointLoadStatus::CorruptFallback;
        }
        const QByteArray bytes = sf.readAll();
        if (bytes.size() != expLen ||
            sha256OfBytes(bytes.constData(), bytes.size()).compare(expSha, Qt::CaseInsensitive) != 0) {
            if (outReason) *outReason = QStringLiteral("SHA-256 mismatch in slab checkpoint %1").arg(file);
            return CheckpointLoadStatus::CorruptFallback;
        }
        if (outStagedSlabs) {
            std::vector<float> buf(static_cast<std::size_t>(expLen) / sizeof(float));
            std::memcpy(buf.data(), bytes.constData(), static_cast<std::size_t>(expLen));
            staged.emplace_back(slabIdx, std::move(buf));
        }
        meta.savedSlabIndices.push_back(slabIdx);
    }

    for (const int reqIdx : requiredSlabs) {
        if (seenSlabIndices.find(reqIdx) == seenSlabIndices.end()) {
            if (outReason) {
                *outReason = QStringLiteral("Checkpoint missing required slab #%1 (found %2/%3 required slabs)")
                                 .arg(reqIdx)
                                 .arg(seenSlabIndices.size())
                                 .arg(requiredSlabs.size());
            }
            return CheckpointLoadStatus::CorruptFallback;
        }
    }
    if (expectedLayout.modality == ReconModality::Helical && seenSlabIndices.size() != requiredSlabs.size()) {
        if (outReason) *outReason = QStringLiteral("Helical checkpoint contains unexpected uncompleted slab buffer");
        return CheckpointLoadStatus::CorruptFallback;
    }

    if (outStagedSlabs) *outStagedSlabs = std::move(staged);
    if (outMeta) *outMeta = std::move(meta);
    return CheckpointLoadStatus::LoadedValid;
}

void clearSessionCheckpoint(const QString &checkpointDir) {
    if (checkpointDir.trimmed().isEmpty()) return;
    QDir d(checkpointDir);
    if (d.exists()) {
        d.removeRecursively();
    }
}

} // namespace ct::recon
