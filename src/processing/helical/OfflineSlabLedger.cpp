#include "processing/helical/OfflineSlabLedger.h"

#include "processing/helical/HelicalDatasetIO.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>

#include <cmath>
#include <cstdint>
#include <cstring>

namespace ct::helical {
namespace {

bool isValidSha256Hex(const QString &s) {
    if (s.size() != 64) return false;
    for (QChar ch : s) {
        const ushort u = ch.unicode();
        const bool isHex = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f');
        if (!isHex) return false;
    }
    return true;
}

void hashStr(QCryptographicHash &h, const QString &s) {
    const QByteArray utf = s.toUtf8();
    const std::uint32_t len = static_cast<std::uint32_t>(utf.size());
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&len), sizeof(len)));
    if (!utf.isEmpty()) h.addData(utf);
}

void hashI64(QCryptographicHash &h, qint64 v) {
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v)));
}

void hashF32Bits(QCryptographicHash &h, float v) {
    if (v == 0.0f) v = 0.0f;
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&bits), sizeof(bits)));
}

OfflineLedgerBindingContext extractLedgerBindingContextFromJson(const QJsonObject &root) {
    OfflineLedgerBindingContext ctx;
    ctx.jobSignature = root.value(QStringLiteral("jobSignature")).toString().trimmed().toLower();
    ctx.projectionContentDigest = root.value(QStringLiteral("projectionContentDigest")).toString().trimmed().toLower();
    ctx.sliceWidth = root.value(QStringLiteral("sliceWidth")).toInt(-1);
    ctx.sliceHeight = root.value(QStringLiteral("sliceHeight")).toInt(-1);
    ctx.totalSlices = root.value(QStringLiteral("totalSlices")).toInt(-1);
    ctx.bitDepth = root.value(QStringLiteral("bitDepth")).toInt(-1);
    ctx.floatMin = static_cast<float>(root.value(QStringLiteral("floatMin")).toDouble(0.0));
    ctx.floatMax = static_cast<float>(root.value(QStringLiteral("floatMax")).toDouble(0.0));
    return ctx;
}

} // namespace

QString generateOfflineRunGeneration() {
    return QUuid::createUuid().toString(QUuid::Id128);
}

QString computeOfflineLedgerSealSha256(const OfflineLedgerBindingContext &ctx,
                                       const OfflineSlabLedger &ledger) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    if (ledger.autoWindowVerificationVersion >= 1) {
        hashStr(h, QStringLiteral("CTStudioOfflineLedgerSealV2"));
        hashI64(h, ledger.autoWindowVerificationVersion);
    } else {
        hashStr(h, QStringLiteral("CTStudioOfflineLedgerSealV1"));
    }
    hashStr(h, ctx.jobSignature.trimmed().toLower());
    hashStr(h, ctx.projectionContentDigest.trimmed().toLower());
    hashStr(h, ledger.runGeneration.trimmed());
    hashI64(h, ctx.sliceWidth);
    hashI64(h, ctx.sliceHeight);
    hashI64(h, ctx.totalSlices);
    hashI64(h, ctx.bitDepth);
    hashF32Bits(h, ctx.floatMin);
    hashF32Bits(h, ctx.floatMax);
    hashI64(h, static_cast<qint64>(ledger.committedSlices.size()));
    for (const auto &kv : ledger.committedSlices) {
        hashI64(h, kv.first);
        hashI64(h, kv.second.byteSize);
        hashStr(h, kv.second.sha256.trimmed().toLower());
    }
    return QString::fromLatin1(h.result().toHex());
}

bool verifyFileMatchesRecord(const QString &path,
                             const CommittedSliceRecord &expectedRecord,
                             QString *error) {
    if (expectedRecord.byteSize <= 0 || !isValidSha256Hex(expectedRecord.sha256)) {
        if (error) *error = QStringLiteral("Invalid expected input frame digest for %1").arg(path);
        return false;
    }
    CommittedSliceRecord actual;
    if (!computeSliceFileRecord(path, &actual, error)) return false;
    if (actual.byteSize != expectedRecord.byteSize || actual.sha256 != expectedRecord.sha256) {
        if (error) {
            *error = QStringLiteral("Input projection changed during reconstruction: %1 (size %2 vs %3)")
                         .arg(path).arg(actual.byteSize).arg(expectedRecord.byteSize);
        }
        return false;
    }
    return true;
}

bool computeSliceFileRecord(const QString &path,
                            CommittedSliceRecord *outRecord,
                            QString *error) {
    if (!outRecord) return false;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Failed to read slice file for ledger digest: %1").arg(path);
        return false;
    }
    QCryptographicHash h(QCryptographicHash::Sha256);
    qint64 total = 0;
    char buf[65536];
    while (!f.atEnd()) {
        const qint64 n = f.read(buf, sizeof(buf));
        if (n < 0) {
            if (error) *error = QStringLiteral("I/O error hashing slice file: %1").arg(path);
            return false;
        }
        if (n > 0) {
            h.addData(QByteArrayView(buf, n));
            total += n;
        }
    }
    if (total <= 0) {
        if (error) *error = QStringLiteral("Empty slice file cannot be committed: %1").arg(path);
        return false;
    }
    outRecord->byteSize = total;
    outRecord->sha256 = QString::fromLatin1(h.result().toHex());
    return true;
}

bool parseOfflineSlabLedgerFromJson(const QJsonObject &root,
                                    OfflineSlabLedger *outLedger,
                                    QString *error) {
    const QString gen = root.value(QStringLiteral("runGeneration")).toString().trimmed();
    if (gen.isEmpty()) {
        if (error) *error = QStringLiteral("Metadata is missing runGeneration");
        return false;
    }
    const QJsonValue csVal = root.value(QStringLiteral("committedSlices"));
    if (!csVal.isObject()) {
        if (error) *error = QStringLiteral("Metadata is missing committedSlices object");
        return false;
    }
    const QJsonObject csObj = csVal.toObject();
    OfflineSlabLedger parsed;
    parsed.runGeneration = gen;
    parsed.autoWindowVerificationVersion = root.value(QStringLiteral("autoWindowVerificationVersion")).toInt(0);
    if (parsed.autoWindowVerificationVersion < 0) {
        if (error) *error = QStringLiteral("Metadata has invalid negative autoWindowVerificationVersion");
        return false;
    }
    for (auto it = csObj.constBegin(); it != csObj.constEnd(); ++it) {
        bool okIdx = false;
        const int idx = it.key().toInt(&okIdx);
        if (!okIdx || idx < 0 || !it.value().isObject()) {
            if (error) *error = QStringLiteral("Malformed committedSlices entry '%1'").arg(it.key());
            return false;
        }
        const QJsonObject entry = it.value().toObject();
        const qint64 sz = static_cast<qint64>(entry.value(QStringLiteral("byteSize")).toDouble(-1.0));
        const QString sha = entry.value(QStringLiteral("sha256")).toString().trimmed().toLower();
        if (sz <= 0 || !isValidSha256Hex(sha)) {
            if (error) *error = QStringLiteral("Invalid committedSlices record at index %1").arg(idx);
            return false;
        }
        parsed.committedSlices[idx] = CommittedSliceRecord{sz, sha};
    }
    const OfflineLedgerBindingContext ctx = extractLedgerBindingContextFromJson(root);
    if (ctx.bitDepth == 16 && (!std::isfinite(ctx.floatMin) || !std::isfinite(ctx.floatMax) || ctx.floatMax <= ctx.floatMin)) {
        if (error) *error = QStringLiteral("Metadata has invalid 16-bit mapping window [%1, %2]").arg(ctx.floatMin).arg(ctx.floatMax);
        return false;
    }
    const QString savedSeal = root.value(QStringLiteral("ledgerSealSha256")).toString().trimmed().toLower();
    const QString expectedSeal = computeOfflineLedgerSealSha256(ctx, parsed);
    if (!isValidSha256Hex(savedSeal) || savedSeal != expectedSeal) {
        if (error) {
            *error = QStringLiteral("Metadata ledgerSealSha256 mismatch (mapping window, runGeneration, or committedSlices altered)");
        }
        return false;
    }
    if (outLedger) *outLedger = std::move(parsed);
    return true;
}

void writeOfflineSlabLedgerToJson(QJsonObject *root, const OfflineSlabLedger &ledger) {
    if (!root) return;
    root->insert(QStringLiteral("runGeneration"), ledger.runGeneration);
    if (ledger.autoWindowVerificationVersion >= 1) {
        root->insert(QStringLiteral("autoWindowVerificationVersion"), ledger.autoWindowVerificationVersion);
    } else {
        root->remove(QStringLiteral("autoWindowVerificationVersion"));
    }
    QJsonObject csObj;
    for (const auto &kv : ledger.committedSlices) {
        QJsonObject entry;
        entry.insert(QStringLiteral("byteSize"), static_cast<double>(kv.second.byteSize));
        entry.insert(QStringLiteral("sha256"), kv.second.sha256);
        csObj.insert(QString::number(kv.first), entry);
    }
    root->insert(QStringLiteral("committedSlices"), csObj);
    const OfflineLedgerBindingContext ctx = extractLedgerBindingContextFromJson(*root);
    root->insert(QStringLiteral("ledgerSealSha256"), computeOfflineLedgerSealSha256(ctx, ledger));
}

bool writeMetadataJsonAtomic(const QString &metaPath,
                             const QJsonObject &root,
                             QString *error) {
    QSaveFile f(metaPath);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error) *error = QStringLiteral("Failed to open metadata file: %1").arg(metaPath);
        return false;
    }
    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (f.write(bytes) != bytes.size() || !f.commit()) {
        if (error) *error = QStringLiteral("Failed to commit metadata file: %1").arg(metaPath);
        return false;
    }
    return true;
}

bool commitSlabSlicesToMetadataFile(const QString &metaPath,
                                    const QJsonObject &baseMetadataRoot,
                                    OfflineSlabLedger *ioLedger,
                                    const std::vector<std::pair<int, CommittedSliceRecord>> &newSlices,
                                    QString *error) {
    if (!ioLedger || metaPath.trimmed().isEmpty()) return false;
    OfflineSlabLedger nextLedger = *ioLedger;
    for (const auto &kv : newSlices) {
        if (kv.first < 0 || kv.second.byteSize <= 0 || !isValidSha256Hex(kv.second.sha256)) {
            if (error) *error = QStringLiteral("Refusing to commit invalid slice record #%1").arg(kv.first);
            return false;
        }
        nextLedger.committedSlices[kv.first] = kv.second;
    }
    QJsonObject fullRoot = baseMetadataRoot;
    writeOfflineSlabLedgerToJson(&fullRoot, nextLedger);
    if (!writeMetadataJsonAtomic(metaPath, fullRoot, error)) {
        return false;
    }
    *ioLedger = std::move(nextLedger);
    return true;
}

bool computeAndCommitSlabSlices(const QString &metaPath,
                                const QJsonObject &baseMetadataRoot,
                                OfflineSlabLedger *ioLedger,
                                const QString &outputDir,
                                const QString &filePrefix,
                                int zStart,
                                int slabNz,
                                QString *error) {
    if (slabNz <= 0) return true;
    const QDir dir(outputDir);
    std::vector<std::pair<int, CommittedSliceRecord>> records;
    records.reserve(static_cast<std::size_t>(slabNz));
    for (int k = 0; k < slabNz; ++k) {
        const int idx = zStart + k;
        const QString path = dir.filePath(
            QStringLiteral("%1%2.tiff").arg(filePrefix).arg(idx, 5, 10, QLatin1Char('0')));
        CommittedSliceRecord rec;
        if (!computeSliceFileRecord(path, &rec, error)) return false;
        records.emplace_back(idx, std::move(rec));
    }
    return commitSlabSlicesToMetadataFile(metaPath, baseMetadataRoot, ioLedger, records, error);
}

bool verifyCommittedSlabOnDisk(const OfflineSlabLedger &ledger,
                               const QString &outputDir,
                               const QString &filePrefix,
                               int zStart,
                               int slabNz,
                               int expectedWidth,
                               int expectedHeight,
                               OutputBitDepth bitDepth) {
    if (ledger.runGeneration.isEmpty() || slabNz <= 0) return false;
    const QDir dir(outputDir);
    for (int k = 0; k < slabNz; ++k) {
        const int sliceIdx = zStart + k;
        const auto it = ledger.committedSlices.find(sliceIdx);
        if (it == ledger.committedSlices.end()) return false;
        const QString path = dir.filePath(
            QStringLiteral("%1%2.tiff").arg(filePrefix).arg(sliceIdx, 5, 10, QLatin1Char('0')));
        if (!validateExistingSliceTiff(path, expectedWidth, expectedHeight, bitDepth)) {
            return false;
        }
        CommittedSliceRecord diskRec;
        if (!computeSliceFileRecord(path, &diskRec)) return false;
        if (diskRec.byteSize != it->second.byteSize || diskRec.sha256 != it->second.sha256) {
            return false;
        }
    }
    return true;
}

bool invalidateStaleMetadataForOverwrite(const QString &outputDir, QString *error) {
    const QString metaPath = QDir(outputDir).filePath(QStringLiteral("recon_metadata.json"));
    if (!QFileInfo::exists(metaPath)) return true;
    if (!QFile::remove(metaPath)) {
        if (error) {
            *error = QStringLiteral("Failed to remove stale recon_metadata.json before overwrite: %1").arg(metaPath);
        }
        return false;
    }
    return true;
}

bool windowsMatchWithinTolerance(float savedMin, float savedMax, float estMin, float estMax) {
    if (!std::isfinite(savedMin) || !std::isfinite(savedMax) ||
        !std::isfinite(estMin) || !std::isfinite(estMax) || estMax <= estMin) {
        return false;
    }
    // Pure relative tolerance (<= 0.065 LSB out of 65535 at any window span; no wide absolute floor!).
    const float span = estMax - estMin;
    const float tol = span * 1e-6f;
    return std::abs(savedMin - estMin) <= tol && std::abs(savedMax - estMax) <= tol;
}

void populateExecutionProofFromLedger(ReconBatchExecutionProof *outProof,
                                      const QString &sourceDir,
                                      const QString &jobSig,
                                      const QString &contentDigest,
                                      int nx,
                                      int ny,
                                      int totalSlices,
                                      OutputBitDepth bitDepth,
                                      const OfflineSlabLedger &ledger,
                                      const std::vector<int> &skippedIndices,
                                      const std::vector<int> &recomputedIndices) {
    if (!outProof) return;
    *outProof = {};
    outProof->valid = true;
    outProof->sourceDirectory = QDir::cleanPath(sourceDir);
    outProof->jobSignature = jobSig.trimmed().toLower();
    outProof->projectionContentDigest = contentDigest.trimmed().toLower();
    outProof->runGeneration = ledger.runGeneration;
    outProof->autoWindowVerificationVersion = ledger.autoWindowVerificationVersion;
    outProof->sliceWidth = nx;
    outProof->sliceHeight = ny;
    outProof->totalSlices = totalSlices;
    outProof->bitDepth = (bitDepth == OutputBitDepth::UInt16) ? 16 : 32;
    for (const auto &[k, rec] : ledger.committedSlices) {
        outProof->committedSlices[k] = BatchCommittedSliceDigest{rec.byteSize, rec.sha256};
    }
    outProof->skippedSliceIndices = skippedIndices;
    outProof->recomputedSliceIndices = recomputedIndices;
}

QString formatLegacyAutoWindowMismatchError(float savedMin, float savedMax, float estMin, float estMax) {
    return QStringLiteral(
               "Resume rejected: legacy auto-window mapping [%1, %2] does not match verified input [%3, %4] "
               "(existing slices may have been exported with an unverified window). "
               "Select a new empty output directory for full reconstruction.")
        .arg(savedMin, 0, 'g', 7)
        .arg(savedMax, 0, 'g', 7)
        .arg(estMin, 0, 'g', 7)
        .arg(estMax, 0, 'g', 7);
}

} // namespace ct::helical
