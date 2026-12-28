#include "processing/helical/OfflineSlabLedger.h"

#include "processing/helical/HelicalDatasetIO.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>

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

} // namespace

QString generateOfflineRunGeneration() {
    return QUuid::createUuid().toString(QUuid::Id128);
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
    if (outLedger) *outLedger = std::move(parsed);
    return true;
}

void writeOfflineSlabLedgerToJson(QJsonObject *root, const OfflineSlabLedger &ledger) {
    if (!root) return;
    root->insert(QStringLiteral("runGeneration"), ledger.runGeneration);
    QJsonObject csObj;
    for (const auto &kv : ledger.committedSlices) {
        QJsonObject entry;
        entry.insert(QStringLiteral("byteSize"), static_cast<double>(kv.second.byteSize));
        entry.insert(QStringLiteral("sha256"), kv.second.sha256);
        csObj.insert(QString::number(kv.first), entry);
    }
    root->insert(QStringLiteral("committedSlices"), csObj);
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

} // namespace ct::helical
