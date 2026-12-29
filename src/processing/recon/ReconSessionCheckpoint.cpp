#include "processing/recon/ReconSessionCheckpoint.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>

namespace ct::recon {
namespace {

QString sha256OfBytes(const char *data, qint64 len) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    if (data && len > 0) h.addData(QByteArrayView(data, len));
    return QString::fromLatin1(h.result().toHex());
}

bool parseParkedPhase(const QString &s, SessionExecutionPhase *out) {
    if (s == QStringLiteral("AutoCorProbe")) { *out = SessionExecutionPhase::AutoCorProbe; return true; }
    if (s == QStringLiteral("IncrementalBatch")) { *out = SessionExecutionPhase::IncrementalBatch; return true; }
    if (s == QStringLiteral("HelicalSlab")) { *out = SessionExecutionPhase::HelicalSlab; return true; }
    if (s == QStringLiteral("Stage2SlabRar")) { *out = SessionExecutionPhase::Stage2SlabRar; return true; }
    if (s == QStringLiteral("Stage2VolumetricMarBhc")) { *out = SessionExecutionPhase::Stage2VolumetricMarBhc; return true; }
    if (s == QStringLiteral("FinalExport")) { *out = SessionExecutionPhase::FinalExport; return true; }
    return false;
}

bool isPhaseAllowedForModality(ReconModality mod, SessionExecutionPhase phase) {
    if (mod == ReconModality::ConeBeam) {
        return phase == SessionExecutionPhase::AutoCorProbe ||
               phase == SessionExecutionPhase::IncrementalBatch ||
               phase == SessionExecutionPhase::Stage2SlabRar ||
               phase == SessionExecutionPhase::Stage2VolumetricMarBhc ||
               phase == SessionExecutionPhase::FinalExport;
    }
    if (mod == ReconModality::Helical) {
        return phase == SessionExecutionPhase::HelicalSlab ||
               phase == SessionExecutionPhase::AutoCorProbe ||
               phase == SessionExecutionPhase::Stage2SlabRar ||
               phase == SessionExecutionPhase::FinalExport;
    }
    return false;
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

constexpr int kCheckpointBindingVersion = 2;
constexpr qint64 kSlabHeaderBytes = 64;
constexpr char kSlabHeaderMagic[8] = {'C', 'T', 'C', 'K', 'S', 'L', 'B', '2'};

std::uint32_t f32CanonicalBits(float v) {
    if (v == 0.0f) v = 0.0f;
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

std::uint64_t f64CanonicalBits(double v) {
    if (v == 0.0) v = 0.0;
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

void hashStr(QCryptographicHash &h, const QString &s) {
    const QByteArray u = s.toUtf8();
    const std::uint32_t len = static_cast<std::uint32_t>(u.size());
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&len), sizeof(len)));
    if (!u.isEmpty()) h.addData(u);
}

void hashI64(QCryptographicHash &h, qint64 v) {
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v)));
}

void hashU64(QCryptographicHash &h, std::uint64_t v) {
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v)));
}

// Cryptographic digest binding progress, phase, layout, quantization window, COR state, and run identity.
QByteArray computeCheckpointStateSha256Raw(const SessionCheckpointData &meta) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    hashStr(h, QStringLiteral("ctstudio-recon-checkpoint-state/v2"));
    hashI64(h, meta.schemaVersion);
    hashStr(h, meta.taskId);
    hashStr(h, meta.runId);
    hashStr(h, meta.geomCalibVersion);
    hashStr(h, meta.scanSessionSha256.toLower());
    hashStr(h, meta.roiSignature);
    hashStr(h, meta.paramDigestSha256.toLower());
    hashStr(h, sessionExecutionPhaseToString(meta.parkedPhase));
    hashStr(h, resumeGranularityToString(meta.resumeGranularity));
    hashI64(h, meta.processedUpToIndex);
    hashI64(h, meta.reusableOfficialViewsCommitted);
    hashI64(h, meta.completedSlabs);
    hashI64(h, meta.reusableOfficialSlabsCompleted);
    hashI64(h, meta.stage2CompletedSlabCount);
    hashI64(h, meta.exportedSliceCount);
    hashI64(h, meta.consumedProjectionCount);
    hashStr(h, meta.consumedPrefixSha256.toLower());
    hashU64(h, f32CanonicalBits(meta.exportFloatMin)); hashU64(h, f32CanonicalBits(meta.exportFloatMax));
    hashU64(h, f64CanonicalBits(meta.activeUCorPx)); hashI64(h, meta.view1AccumulatedClosedSeam);

    hashStr(h, corSolveStatusToString(meta.corRecord.status));
    hashStr(h, corCenterSourceToString(meta.corRecord.centerSource));
    hashU64(h, f64CanonicalBits(meta.corRecord.provisionalCorResidualPx));
    hashU64(h, f64CanonicalBits(meta.corRecord.solvedCorResidualPx));
    hashU64(h, f64CanonicalBits(meta.corRecord.confidence));
    hashI64(h, meta.corRecord.solvedAtContiguousView);
    hashI64(h, meta.corRecord.lastAttemptedContiguousView);
    hashI64(h, meta.corRecord.reusedProvisionalAccumulation ? 1 : 0);
    hashI64(h, meta.corRecord.replayTriggered ? 1 : 0);
    hashStr(h, meta.corRecord.matchedHistoryRunId);
    hashStr(h, meta.corRecord.note);

    hashI64(h, static_cast<int>(meta.layout.modality));
    hashI64(h, meta.layout.nx);
    hashI64(h, meta.layout.ny);
    hashI64(h, meta.layout.totalNz);
    hashI64(h, meta.layout.plannedProjectionCount);
    hashI64(h, static_cast<qint64>(meta.layout.slabs.size()));
    for (const auto &le : meta.layout.slabs) {
        hashI64(h, le.slabIndex);
        hashI64(h, le.zStart);
        hashI64(h, le.zCount);
        hashI64(h, le.resident ? 1 : 0);
        hashI64(h, le.completed ? 1 : 0);
    }
    return h.result();
}

struct SlabSealEntry {
    int zStart = 0;
    int zCount = 0;
    qint64 payloadBytes = 0;
    QString fileSha256Lower;
};

QString computeCheckpointSealSha256(const QString &stateDigestHexLower,
                                    const std::map<int, SlabSealEntry> &slabsByIdx) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    hashStr(h, QStringLiteral("ctstudio-recon-checkpoint-seal/v2"));
    hashStr(h, stateDigestHexLower);
    hashI64(h, static_cast<qint64>(slabsByIdx.size()));
    for (const auto &[idx, entry] : slabsByIdx) {
        hashI64(h, idx);
        hashI64(h, entry.zStart);
        hashI64(h, entry.zCount);
        hashI64(h, entry.payloadBytes);
        hashStr(h, entry.fileSha256Lower);
    }
    return QString::fromLatin1(h.result().toHex());
}

std::array<char, static_cast<std::size_t>(kSlabHeaderBytes)> encodeSlabHeader(
    int slabIndex, int zStart, int zCount, std::uint64_t payloadBytes, const QByteArray &stateShaRaw) {
    std::array<char, static_cast<std::size_t>(kSlabHeaderBytes)> hdr{};
    std::memcpy(hdr.data(), kSlabHeaderMagic, 8);
    auto putU32 = [&](std::size_t off, std::uint32_t v) {
        for (int b = 0; b < 4; ++b) hdr[off + static_cast<std::size_t>(b)] = static_cast<char>((v >> (8 * b)) & 0xFFu);
    };
    auto putU64 = [&](std::size_t off, std::uint64_t v) {
        for (int b = 0; b < 8; ++b) hdr[off + static_cast<std::size_t>(b)] = static_cast<char>((v >> (8 * b)) & 0xFFu);
    };
    putU32(8, static_cast<std::uint32_t>(slabIndex));
    putU32(12, static_cast<std::uint32_t>(zStart));
    putU32(16, static_cast<std::uint32_t>(zCount));
    putU32(20, 0u);
    putU64(24, payloadBytes);
    std::memcpy(hdr.data() + 32, stateShaRaw.constData(), 32);
    return hdr;
}

bool verifySlabHeader(const char *data, qint64 totalLen, int expectedSlabIdx, int expectedZStart,
                      int expectedZCount, std::uint64_t expectedPayloadBytes, const QByteArray &expectedStateShaRaw) {
    if (!data || totalLen != kSlabHeaderBytes + static_cast<qint64>(expectedPayloadBytes) ||
        expectedStateShaRaw.size() != 32) {
        return false;
    }
    const auto expected = encodeSlabHeader(expectedSlabIdx, expectedZStart, expectedZCount,
                                           expectedPayloadBytes, expectedStateShaRaw);
    return std::memcmp(data, expected.data(), static_cast<std::size_t>(kSlabHeaderBytes)) == 0;
}

bool computeRequiredSlabIndices(const SessionCheckpointData &meta,
                                const CheckpointVolumeLayout &expectedLayout,
                                const std::vector<CheckpointSlabLayoutEntry> &savedLayout,
                                std::set<int> *outRequired,
                                QString *outError) {
    auto fail = [&](const QString &msg) {
        if (outError) *outError = msg;
        return false;
    };
    outRequired->clear();
    const int totalSlabs = static_cast<int>(expectedLayout.slabs.size());
    if (!isPhaseAllowedForModality(expectedLayout.modality, meta.parkedPhase)) {
        return fail(QStringLiteral("Checkpoint parkedPhase (%1) is invalid for modality")
                        .arg(sessionExecutionPhaseToString(meta.parkedPhase)));
    }

    // Export progress vs parked phase consistency (shared by CBCT and Helical)
    if (meta.exportedSliceCount > 0) {
        if (meta.parkedPhase != SessionExecutionPhase::FinalExport) {
            return fail(QStringLiteral("Checkpoint has exportedSliceCount=%1 outside FinalExport phase (%2)")
                            .arg(meta.exportedSliceCount)
                            .arg(sessionExecutionPhaseToString(meta.parkedPhase)));
        }
        if (expectedLayout.totalNz > 0 && meta.exportedSliceCount >= expectedLayout.totalNz) {
            return fail(QStringLiteral("Paused checkpoint reports exportedSliceCount=%1 >= totalNz=%2")
                            .arg(meta.exportedSliceCount)
                            .arg(expectedLayout.totalNz));
        }
        if (!std::isfinite(meta.exportFloatMin) || !std::isfinite(meta.exportFloatMax) ||
            meta.exportFloatMax <= meta.exportFloatMin) {
            return fail(QStringLiteral("Checkpoint in FinalExport has invalid quantization range"));
        }
    }

    if (meta.parkedPhase == SessionExecutionPhase::FinalExport) {
        if (totalSlabs <= 0 || meta.completedSlabs != totalSlabs) {
            return fail(QStringLiteral("FinalExport checkpoint has incomplete slabs (%1/%2)")
                            .arg(meta.completedSlabs).arg(totalSlabs));
        }
        if (expectedLayout.modality == ReconModality::ConeBeam &&
            meta.processedUpToIndex != expectedLayout.plannedProjectionCount) {
            return fail(QStringLiteral("CBCT FinalExport checkpoint has incomplete views (%1/%2)")
                            .arg(meta.processedUpToIndex).arg(expectedLayout.plannedProjectionCount));
        }
        if (meta.consumedProjectionCount != expectedLayout.plannedProjectionCount || meta.consumedPrefixSha256.size() != 64) {
            return fail(QStringLiteral("FinalExport checkpoint missing full consumed projection prefix digest"));
        }
        if (expectedLayout.modality == ReconModality::Helical) {
            for (const auto &s : savedLayout) {
                if (!s.completed) return fail(QStringLiteral("Helical FinalExport checkpoint has uncompleted slab #%1").arg(s.slabIndex));
            }
        }
        for (const auto &s : expectedLayout.slabs) outRequired->insert(s.slabIndex);
        return true;
    }

    const bool noWorkStarted = (meta.processedUpToIndex == 0 && meta.completedSlabs == 0 &&
                                meta.stage2CompletedSlabCount == 0 && meta.exportedSliceCount == 0);
    if (noWorkStarted) {
        if (meta.consumedProjectionCount != 0 || !meta.consumedPrefixSha256.isEmpty()) {
            return fail(QStringLiteral("Zero-progress checkpoint contradicts non-empty consumed projection prefix"));
        }
        for (const auto &s : savedLayout) {
            if (s.completed) {
                return fail(QStringLiteral("Zero-progress checkpoint contradicts completed slab #%1 in slabLayout").arg(s.slabIndex));
            }
        }
        return true;
    }

    if (expectedLayout.modality == ReconModality::ConeBeam) {
        const int expectedConsumed =
            (meta.stage2CompletedSlabCount > 0 || (meta.completedSlabs >= totalSlabs && totalSlabs > 0) ||
             meta.processedUpToIndex >= expectedLayout.plannedProjectionCount)
                ? expectedLayout.plannedProjectionCount
                : std::min(expectedLayout.plannedProjectionCount, meta.processedUpToIndex + 1);
        if (meta.consumedProjectionCount != expectedConsumed || meta.consumedPrefixSha256.size() != 64) {
            return fail(QStringLiteral("CBCT checkpoint consumedProjectionCount (%1) != expected (%2) or missing prefix hash")
                            .arg(meta.consumedProjectionCount).arg(expectedConsumed));
        }
        if (meta.completedSlabs > 0 && meta.processedUpToIndex == 0 && meta.stage2CompletedSlabCount == 0) {
            return fail(QStringLiteral("CBCT checkpoint reports completedSlabs > 0 with zero work"));
        }
        if (meta.stage2CompletedSlabCount > 0 && meta.parkedPhase != SessionExecutionPhase::Stage2SlabRar) {
            return fail(QStringLiteral("CBCT checkpoint reports stage2CompletedSlabCount=%1 outside Stage2SlabRar")
                            .arg(meta.stage2CompletedSlabCount));
        }
        if (meta.stage2CompletedSlabCount > 0) {
            for (int i = 0; i < meta.stage2CompletedSlabCount && i < totalSlabs; ++i) {
                outRequired->insert(expectedLayout.slabs[static_cast<std::size_t>(i)].slabIndex);
            }
            for (const auto &s : expectedLayout.slabs) {
                if (s.resident) outRequired->insert(s.slabIndex);
            }
            return true;
        }
        if (meta.completedSlabs >= totalSlabs && totalSlabs > 0) {
            if (meta.processedUpToIndex != expectedLayout.plannedProjectionCount) {
                return fail(QStringLiteral("CBCT checkpoint reports all slabs completed with incomplete views"));
            }
            for (const auto &s : expectedLayout.slabs) outRequired->insert(s.slabIndex);
            return true;
        }
        for (int i = 0; i < totalSlabs; ++i) {
            const auto &exp = expectedLayout.slabs[static_cast<std::size_t>(i)];
            const auto &sav = savedLayout[static_cast<std::size_t>(i)];
            if (sav.completed && meta.processedUpToIndex < expectedLayout.plannedProjectionCount) {
                return fail(QStringLiteral("CBCT checkpoint marks slab #%1 completed before planned projections finished")
                                .arg(sav.slabIndex));
            }
            if (exp.resident || sav.completed) outRequired->insert(exp.slabIndex);
        }
        if (outRequired->empty() && totalSlabs > 0) {
            return fail(QStringLiteral("CBCT checkpoint reports progress with zero resident slabs"));
        }
        return true;
    }

    if (expectedLayout.modality == ReconModality::Helical) {
        std::set<int> layoutCompleted;
        for (const auto &s : savedLayout) {
            if (s.completed) layoutCompleted.insert(s.slabIndex);
        }
        if (static_cast<int>(layoutCompleted.size()) != meta.completedSlabs) {
            return fail(QStringLiteral("Helical checkpoint completedSlabs (%1) disagrees with slabLayout (%2)")
                            .arg(meta.completedSlabs).arg(layoutCompleted.size()));
        }
        if (meta.processedUpToIndex > 0 && meta.completedSlabs == 0) {
            return fail(QStringLiteral("Helical checkpoint has processedUpToIndex > 0 with completedSlabs == 0"));
        }
        if (meta.consumedProjectionCount <= 0 || meta.consumedProjectionCount > expectedLayout.plannedProjectionCount ||
            meta.consumedPrefixSha256.size() != 64) {
            return fail(QStringLiteral("Helical checkpoint missing valid consumed projection prefix binding"));
        }
        *outRequired = std::move(layoutCompleted);
        return true;
    }

    return true;
}

} // namespace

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

    const QByteArray stateShaRaw = computeCheckpointStateSha256Raw(meta);
    const QString stateShaHex = QString::fromLatin1(stateShaRaw.toHex());

    QJsonArray slabsArr;
    std::set<int> seenSaved;
    std::map<int, SlabSealEntry> sealedSlabs;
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
        const auto hdr = encodeSlabHeader(slabIdx, lit->second.zStart, lit->second.zCount,
                                          static_cast<std::uint64_t>(byteLen), stateShaRaw);
        const char *rawPtr = reinterpret_cast<const char *>(buf->data());
        QCryptographicHash fileHasher(QCryptographicHash::Sha256);
        fileHasher.addData(QByteArrayView(hdr.data(), kSlabHeaderBytes));
        fileHasher.addData(QByteArrayView(rawPtr, byteLen));
        const QString fileShaHex = QString::fromLatin1(fileHasher.result().toHex());

        const QString fileName = QStringLiteral("slab_%1.bin").arg(slabIdx);
        const QString fullPath = QDir(checkpointDir).filePath(fileName);
        QSaveFile sf(fullPath);
        if (!sf.open(QIODevice::WriteOnly)) {
            if (error) *error = QStringLiteral("Failed to open slab checkpoint %1: %2").arg(fullPath, sf.errorString());
            return false;
        }
        if (sf.write(hdr.data(), kSlabHeaderBytes) != kSlabHeaderBytes ||
            sf.write(rawPtr, byteLen) != byteLen || !sf.commit()) {
            if (error) *error = QStringLiteral("Failed to write/commit slab checkpoint %1: %2").arg(fullPath, sf.errorString());
            return false;
        }
        QJsonObject sObj;
        sObj.insert(QStringLiteral("slabIndex"), slabIdx);
        sObj.insert(QStringLiteral("zStart"), lit->second.zStart);
        sObj.insert(QStringLiteral("zCount"), lit->second.zCount);
        sObj.insert(QStringLiteral("file"), fileName);
        sObj.insert(QStringLiteral("byteLength"), byteLen);
        sObj.insert(QStringLiteral("fileByteLength"), kSlabHeaderBytes + byteLen);
        sObj.insert(QStringLiteral("sha256"), fileShaHex);
        slabsArr.append(sObj);
        sealedSlabs.emplace(slabIdx, SlabSealEntry{lit->second.zStart, lit->second.zCount, byteLen, fileShaHex});
    }
    const QString sealShaHex = computeCheckpointSealSha256(stateShaHex, sealedSlabs);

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
    root.insert(QStringLiteral("bindingVersion"), kCheckpointBindingVersion);
    root.insert(QStringLiteral("stateDigestSha256"), stateShaHex);
    root.insert(QStringLiteral("checkpointSealSha256"), sealShaHex);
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
    root.insert(QStringLiteral("consumedProjectionCount"), meta.consumedProjectionCount);
    root.insert(QStringLiteral("consumedPrefixSha256"), meta.consumedPrefixSha256);
    root.insert(QStringLiteral("exportFloatMin"), static_cast<double>(meta.exportFloatMin));
    root.insert(QStringLiteral("exportFloatMax"), static_cast<double>(meta.exportFloatMax));
    root.insert(QStringLiteral("activeUCorPx"), meta.activeUCorPx);
    root.insert(QStringLiteral("view1AccumulatedClosedSeam"), meta.view1AccumulatedClosedSeam);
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
    IProjectionSource *source,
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
            *outReason = QStringLiteral("Checkpoint version/parameter/algorithm-mapping mismatch (runId/geomCalib/sessionSha/paramDigest changed); use a clean output directory to recompute");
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
    meta.schemaVersion = root.value(QStringLiteral("schemaVersion")).toInt(0);
    meta.taskId = root.value(QStringLiteral("taskId")).toString();
    meta.runId = ckRunId;
    meta.geomCalibVersion = ckGeomVer;
    meta.scanSessionSha256 = ckSessSha;
    meta.roiSignature = root.value(QStringLiteral("roiSignature")).toString();
    meta.paramDigestSha256 = ckParamSha;
    if (!parseParkedPhase(root.value(QStringLiteral("parkedPhase")).toString(), &meta.parkedPhase)) {
        if (outReason) {
            *outReason = QStringLiteral("Checkpoint has invalid or unsupported parkedPhase: %1")
                             .arg(root.value(QStringLiteral("parkedPhase")).toString());
        }
        return CheckpointLoadStatus::CorruptFallback;
    }
    meta.resumeGranularity = granularityFromString(root.value(QStringLiteral("resumeGranularity")).toString());
    meta.processedUpToIndex = root.value(QStringLiteral("processedUpToIndex")).toInt(-1);
    meta.reusableOfficialViewsCommitted = root.value(QStringLiteral("reusableOfficialViewsCommitted")).toInt(-1);
    meta.completedSlabs = root.value(QStringLiteral("completedSlabs")).toInt(-1);
    meta.reusableOfficialSlabsCompleted = root.value(QStringLiteral("reusableOfficialSlabsCompleted")).toInt(-1);
    meta.stage2CompletedSlabCount = root.value(QStringLiteral("stage2CompletedSlabCount")).toInt(-1);
    meta.exportedSliceCount = root.value(QStringLiteral("exportedSliceCount")).toInt(-1);
    meta.consumedProjectionCount = root.value(QStringLiteral("consumedProjectionCount")).toInt(-1);
    meta.consumedPrefixSha256 = root.value(QStringLiteral("consumedPrefixSha256")).toString().trimmed().toLower();
    meta.exportFloatMin = static_cast<float>(root.value(QStringLiteral("exportFloatMin")).toDouble(0.0));
    meta.exportFloatMax = static_cast<float>(root.value(QStringLiteral("exportFloatMax")).toDouble(1.0));
    meta.activeUCorPx = root.value(QStringLiteral("activeUCorPx")).toDouble(0.0);
    meta.view1AccumulatedClosedSeam = root.value(QStringLiteral("view1AccumulatedClosedSeam")).toInt(-1);
    meta.layout = expectedLayout; meta.layout.slabs = savedLayout;

    const int totalSlabs = static_cast<int>(expectedLayout.slabs.size());
    if (meta.processedUpToIndex < 0 || meta.processedUpToIndex > expectedLayout.plannedProjectionCount ||
        meta.reusableOfficialViewsCommitted < 0 || meta.reusableOfficialViewsCommitted > meta.processedUpToIndex ||
        meta.completedSlabs < 0 || meta.completedSlabs > totalSlabs ||
        meta.reusableOfficialSlabsCompleted < 0 || meta.reusableOfficialSlabsCompleted > meta.completedSlabs ||
        meta.stage2CompletedSlabCount < 0 || meta.stage2CompletedSlabCount > totalSlabs ||
        meta.exportedSliceCount < 0 || meta.exportedSliceCount > expectedLayout.totalNz ||
        meta.consumedProjectionCount < 0 || meta.consumedProjectionCount > expectedLayout.plannedProjectionCount) {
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

    const int bindingVer = root.value(QStringLiteral("bindingVersion")).toInt(0);
    const QString storedStateHex = root.value(QStringLiteral("stateDigestSha256")).toString();
    const QString storedSealHex = root.value(QStringLiteral("checkpointSealSha256")).toString();
    if (bindingVer != kCheckpointBindingVersion || storedStateHex.size() != 64 || storedSealHex.size() != 64) {
        if (outReason) {
            *outReason = QStringLiteral("Checkpoint missing v2 atomic state/slab binding evidence (legacy or tampered)");
        }
        return CheckpointLoadStatus::CorruptFallback;
    }

    const QByteArray computedStateRaw = computeCheckpointStateSha256Raw(meta);
    const QString computedStateHex = QString::fromLatin1(computedStateRaw.toHex());
    if (computedStateHex.compare(storedStateHex, Qt::CaseInsensitive) != 0) {
        if (outReason) {
            *outReason = QStringLiteral("Checkpoint stateDigestSha256 mismatch (progress/phase/layout/quantization altered)");
        }
        return CheckpointLoadStatus::CorruptFallback;
    }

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
    std::map<int, SlabSealEntry> verifiedSlabs;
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
        const qint64 expFileLen = static_cast<qint64>(sObj.value(QStringLiteral("fileByteLength")).toInteger(-1));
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
        const qint64 expectedFileBytes = kSlabHeaderBytes + expectedBytes;
        if (ckZStart != expIt->second.zStart || ckZCount != expIt->second.zCount ||
            expLen <= 0 || expLen != expectedBytes || expFileLen != expectedFileBytes || expSha.size() != 64) {
            if (outReason) *outReason = QStringLiteral("Slab #%1 layout/length/hash metadata mismatch").arg(slabIdx);
            return CheckpointLoadStatus::CorruptFallback;
        }
        QFile sf(QDir(checkpointDir).filePath(file));
        if (!sf.open(QIODevice::ReadOnly) || sf.size() != expectedFileBytes) {
            if (outReason) *outReason = QStringLiteral("Missing, legacy, or truncated slab checkpoint %1").arg(file);
            return CheckpointLoadStatus::CorruptFallback;
        }
        const QByteArray bytes = sf.readAll();
        if (bytes.size() != expectedFileBytes ||
            sha256OfBytes(bytes.constData(), bytes.size()).compare(expSha, Qt::CaseInsensitive) != 0) {
            if (outReason) *outReason = QStringLiteral("SHA-256 mismatch in slab checkpoint %1").arg(file);
            return CheckpointLoadStatus::CorruptFallback;
        }
        if (!verifySlabHeader(bytes.constData(), bytes.size(), slabIdx, expIt->second.zStart, expIt->second.zCount,
                              static_cast<std::uint64_t>(expectedBytes), computedStateRaw)) {
            if (outReason) {
                *outReason = QStringLiteral("Slab checkpoint %1 header/state-binding mismatch (stale or mismatched progress)")
                                 .arg(file);
            }
            return CheckpointLoadStatus::CorruptFallback;
        }
        if (outStagedSlabs) {
            std::vector<float> buf(static_cast<std::size_t>(expectedBytes) / sizeof(float));
            std::memcpy(buf.data(), bytes.constData() + kSlabHeaderBytes, static_cast<std::size_t>(expectedBytes));
            staged.emplace_back(slabIdx, std::move(buf));
        }
        meta.savedSlabIndices.push_back(slabIdx);
        verifiedSlabs.emplace(slabIdx, SlabSealEntry{expIt->second.zStart, expIt->second.zCount,
                                                     expectedBytes, expSha.toLower()});
    }

    if (seenSlabIndices != requiredSlabs) {
        if (outReason) {
            *outReason = QStringLiteral("Checkpoint slab set contradicts saved phase/progress (found %1 slabs, expected %2)")
                             .arg(seenSlabIndices.size())
                             .arg(requiredSlabs.size());
        }
        return CheckpointLoadStatus::CorruptFallback;
    }

    const QString computedSealHex = computeCheckpointSealSha256(computedStateHex, verifiedSlabs);
    if (computedSealHex.compare(storedSealHex, Qt::CaseInsensitive) != 0) {
        if (outReason) {
            *outReason = QStringLiteral("Checkpoint checkpointSealSha256 mismatch (state and slab set binding broken)");
        }
        return CheckpointLoadStatus::CorruptFallback;
    }

    // Verify consumed projection prefix against current source (allows normal tail append; rejects mutation/shortening)
    if (!verifyConsumedProjectionPrefix(source, meta.consumedProjectionCount, meta.consumedPrefixSha256, outReason)) {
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
