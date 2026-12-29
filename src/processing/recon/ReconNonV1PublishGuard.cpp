#include "processing/recon/ReconSessionExportBridge.h"

#include "processing/helical/OfflineSlabLedger.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QUuid>

#include <algorithm>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ct::recon {
namespace {

QString sliceTiffPath(const QString &dir, const QString &prefix, int index) {
    return QDir(dir).filePath(QStringLiteral("%1%2.tiff").arg(prefix).arg(index, 5, 10, QLatin1Char('0')));
}

bool moveFileNoReplace(const QString &srcPath, const QString &dstPath, QString *outError) {
#ifdef Q_OS_WIN
    const std::wstring wSrc = QDir::toNativeSeparators(srcPath).toStdWString();
    const std::wstring wDst = QDir::toNativeSeparators(dstPath).toStdWString();
    if (::MoveFileExW(wSrc.c_str(), wDst.c_str(), 0) != 0) {
        return true;
    }
    if (outError) {
        *outError = QStringLiteral("MoveFileExW failed (%1 -> %2, err=%3)")
                        .arg(srcPath, dstPath)
                        .arg(static_cast<unsigned long>(::GetLastError()));
    }
    return false;
#else
    if (QFileInfo::exists(dstPath)) {
        if (outError) *outError = QStringLiteral("Target already exists: %1").arg(dstPath);
        return false;
    }
    if (!QFile::rename(srcPath, dstPath)) {
        if (outError) *outError = QStringLiteral("Failed to rename %1 -> %2").arg(srcPath, dstPath);
        return false;
    }
    return true;
#endif
}

bool moveReplaceFile(const QString &srcPath, const QString &dstPath, QString *outError) {
#ifdef Q_OS_WIN
    const std::wstring wSrc = QDir::toNativeSeparators(srcPath).toStdWString();
    const std::wstring wDst = QDir::toNativeSeparators(dstPath).toStdWString();
    if (::MoveFileExW(wSrc.c_str(), wDst.c_str(), MOVEFILE_REPLACE_EXISTING) != 0) {
        return true;
    }
    if (outError) {
        *outError = QStringLiteral("MoveFileExW failed (%1 -> %2, err=%3)")
                        .arg(srcPath, dstPath)
                        .arg(static_cast<unsigned long>(::GetLastError()));
    }
    return false;
#else
    if (QFileInfo::exists(dstPath) && !QFile::remove(dstPath)) {
        if (outError) *outError = QStringLiteral("Failed to replace existing file: %1").arg(dstPath);
        return false;
    }
    if (!QFile::rename(srcPath, dstPath)) {
        if (outError) *outError = QStringLiteral("Failed to rename %1 -> %2").arg(srcPath, dstPath);
        return false;
    }
    return true;
#endif
}

bool writeBytesAtomic(const QString &dstPath, const QByteArray &bytes, QString *outError) {
    const QString tmpPath =
        QStringLiteral("%1.tmp.%2").arg(dstPath, QUuid::createUuid().toString(QUuid::Id128).left(12));
    QFile f(tmpPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (outError) *outError = QStringLiteral("Failed to open temp file for atomic write: %1").arg(tmpPath);
        return false;
    }
    if (f.write(bytes) != bytes.size() || !f.flush()) {
        f.close();
        QFile::remove(tmpPath);
        if (outError) *outError = QStringLiteral("Failed to write temp file: %1").arg(tmpPath);
        return false;
    }
    f.close();
    if (!moveReplaceFile(tmpPath, dstPath, outError)) {
        QFile::remove(tmpPath);
        return false;
    }
    return true;
}

bool normalizeStagedMetadataInPlace(const QString &stageMetaPath,
                                    const QString &officialOutDir,
                                    QString *outError) {
    QFile f(stageMetaPath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (outError) *outError = QStringLiteral("Failed to read staged metadata: %1").arg(stageMetaPath);
        return false;
    }
    const QByteArray raw = f.readAll();
    f.close();
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &pe);
    if (pe.error == QJsonParseError::NoError && doc.isObject()) {
        QJsonObject obj = doc.object();
        if (obj.contains(QStringLiteral("outputDir"))) {
            obj.insert(QStringLiteral("outputDir"), officialOutDir);
            return helical::writeMetadataJsonAtomic(stageMetaPath, obj, outError);
        }
    }
    return true;
}

bool hasPriorOwnedArtifacts(const QString &outputDir, const QString &filePrefix) {
    const QDir d(outputDir);
    if (!d.exists()) return false;
    if (QFileInfo::exists(d.filePath(QStringLiteral("recon_metadata.json")))) return true;
    const QString pat = QStringLiteral("%1*.tif*").arg(filePrefix);
    return !d.entryList({pat}, QDir::Files).isEmpty();
}

bool readLedgerFromBytes(const QByteArray &raw, helical::OfflineSlabLedger *outLedger) {
    if (!outLedger) return false;
    *outLedger = {};
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) return false;
    return helical::parseOfflineSlabLedgerFromJson(doc.object(), outLedger);
}

struct CommitEntry {
    QString src;
    QString dst;
    QString name;
};

struct BackupEntry {
    QString dst;
    QString bak;
};

// Atomically commits all staged slice files + recon_metadata.json as a single reversible result set.
//   - Phase 0: when !allowOverwriteExisting, rejects immediately on ANY pre-existing target conflict.
//   - Phase 1: moves any existing targets out to stageDir/_prev_backup (fails fast if locked by a viewer).
//   - Phase 2: moves staged outputs into officialOutDir.
// On ANY failure in Phase 1 or Phase 2, unified rollback restores ALL backed-up prior files and removes
// ONLY the files moved in during Phase 2, preserving the previous complete reconstruction byte-for-byte.
bool publishStagedResultSetTransactionally(const QString &stageDir,
                                           const QString &officialOutDir,
                                           const QString &filePrefix,
                                           int publishNz,
                                           bool allowOverwriteExisting,
                                           QString *outPublishedMetaPath,
                                           QString *outError,
                                           int *outResidualCount) {
    if (outPublishedMetaPath) outPublishedMetaPath->clear();
    if (outResidualCount) *outResidualCount = 0;

    std::vector<CommitEntry> commitList;
    commitList.reserve(static_cast<std::size_t>(std::max(0, publishNz)) + 1u);
    for (int k = 0; k < publishNz; ++k) {
        const QString src = sliceTiffPath(stageDir, filePrefix, k);
        if (!QFileInfo::exists(src)) continue;
        const QString name = QStringLiteral("%1%2.tiff").arg(filePrefix).arg(k, 5, 10, QLatin1Char('0'));
        commitList.push_back({src, QDir(officialOutDir).filePath(name), name});
    }
    const QString stageMeta = QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"));
    const QString officialMeta = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));
    const bool hasMeta = QFileInfo::exists(stageMeta);
    if (hasMeta) {
        QString normErr;
        if (!normalizeStagedMetadataInPlace(stageMeta, officialOutDir, &normErr)) {
            QDir(stageDir).removeRecursively();
            if (outError) *outError = normErr;
            return false;
        }
        commitList.push_back({stageMeta, officialMeta, QStringLiteral("recon_metadata.json")});
    }

    // Phase 0: Reject unauthorized overwrite of concurrently appearing same-name target files.
    if (!allowOverwriteExisting) {
        for (const auto &entry : commitList) {
            if (QFileInfo::exists(entry.dst)) {
                QString cleanNote;
                if (!QDir(stageDir).removeRecursively() && QDir(stageDir).exists()) {
                    cleanNote = QStringLiteral(" | Residual staging dir: %1").arg(stageDir);
                    if (outResidualCount) *outResidualCount = 1;
                }
                if (outError) {
                    *outError = QStringLiteral(
                                    "Publish conflict: target file already exists without overwrite permission (%1); "
                                    "existing file preserved%2")
                                    .arg(entry.dst, cleanNote);
                }
                return false;
            }
        }
    }

    std::vector<BackupEntry> backedUp;
    std::vector<CommitEntry> movedIn;
    auto rollbackAll = [&](const QString &cause) -> bool {
        QStringList failures;
        for (auto it = movedIn.rbegin(); it != movedIn.rend(); ++it) {
            QString mvErr;
            if (!moveFileNoReplace(it->dst, it->src, &mvErr)) {
                if (!QFile::remove(it->dst) && QFileInfo::exists(it->dst)) {
                    failures.push_back(it->dst);
                }
            }
        }
        for (auto it = backedUp.rbegin(); it != backedUp.rend(); ++it) {
            QString restErr;
            if (!moveFileNoReplace(it->bak, it->dst, &restErr)) {
                failures.push_back(QStringLiteral("restore %1 (%2)").arg(it->dst, restErr));
            }
        }
        if (failures.isEmpty()) {
            if (!QDir(stageDir).removeRecursively() && QDir(stageDir).exists()) {
                failures.push_back(stageDir);
            }
        }
        if (outResidualCount) *outResidualCount = static_cast<int>(failures.size());
        if (outError) {
            *outError = cause;
            if (!failures.isEmpty()) {
                *outError += QStringLiteral(" | Rollback incomplete; residual: %1").arg(failures.join(QStringLiteral(", ")));
            }
        }
        return false;
    };

    // Phase 1: Move existing targets out to reversible backup directory inside stageDir.
    const QString backupDir = QDir(stageDir).filePath(QStringLiteral("_prev_backup"));
    bool createdBackupDir = false;
    auto backupTarget = [&](const QString &dstPath, const QString &name) -> bool {
        if (!QFileInfo::exists(dstPath)) return true;
        if (!createdBackupDir) {
            if (!QDir().mkpath(backupDir)) {
                return rollbackAll(QStringLiteral("Failed to create publish backup directory: %1").arg(backupDir));
            }
            createdBackupDir = true;
        }
        const QString bakPath = QDir(backupDir).filePath(name);
        QString mvErr;
        if (!moveFileNoReplace(dstPath, bakPath, &mvErr)) {
            return rollbackAll(QStringLiteral("Failed to replace existing output %1: %2").arg(name, mvErr));
        }
        backedUp.push_back({dstPath, bakPath});
        return true;
    };
    for (const auto &entry : commitList) {
        if (!backupTarget(entry.dst, entry.name)) return false;
    }
    if (allowOverwriteExisting && !hasMeta) {
        // Invalidate stale recon_metadata.json reversibly when overwriting without metadata.
        if (!backupTarget(officialMeta, QStringLiteral("recon_metadata.json"))) return false;
    }

    // Phase 2: Move all staged outputs into officialOutDir.
    for (const auto &entry : commitList) {
        QString mvErr;
        if (!moveFileNoReplace(entry.src, entry.dst, &mvErr)) {
            return rollbackAll(QStringLiteral("Failed to publish staged output %1: %2").arg(entry.name, mvErr));
        }
        movedIn.push_back(entry);
    }

    if (hasMeta && outPublishedMetaPath) {
        *outPublishedMetaPath = officialMeta;
    }
    QDir(stageDir).removeRecursively();
    return true;
}

} // namespace

ReconBatchResult reconstructNonV1VolumeWithIdentityGuard(
    IReconBackend &backend,
    const QString &inputDir,
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    const ReconExportOptions &exportOpts,
    HardwareProfile profile,
    const HardwareOverrides &overrides,
    const SessionV1ExpectedIdentity &expectedIdentity,
    const std::atomic<bool> *cancelFlag,
    const ProgressCallback &progressCb,
    bool *outIdentityMismatch) {
    ReconBatchResult res;
    const QString officialOutDir = exportOpts.outputDir;
    res.outputDir = officialOutDir;
    if (outIdentityMismatch) *outIdentityMismatch = false;

    const SessionV1ExpectedIdentity effId =
        expectedIdentity.hasExpectation()
            ? expectedIdentity
            : SessionV1ExpectedIdentity{QString(), QString(), ExpectedDatasetKind::ConfirmedNonV1};
    QString idErr;
    if (!verifyDatasetIdentityOnDisk(inputDir, info.directory, effId, &idErr)) {
        res.ok = false;
        res.errorText = idErr;
        if (outIdentityMismatch) *outIdentityMismatch = true;
        return res;
    }

    if (!QDir().mkpath(officialOutDir)) {
        res.ok = false;
        res.errorText = QStringLiteral("Failed to create output directory: %1").arg(officialOutDir);
        return res;
    }

    // Same-directory mutual exclusion so concurrent jobs targeting the exact same output directory
    // never collide on slices, metadata, or rollback state.
    QLockFile dirLock(QDir(officialOutDir).filePath(QStringLiteral(".ctstudio_recon.lock")));
    dirLock.setStaleLockTime(0);
    if (!dirLock.tryLock(0)) {
        res.ok = false;
        res.errorText = QStringLiteral("Output directory is locked by another active reconstruction job: %1").arg(officialOutDir);
        return res;
    }

    const double effVoxelH = (geom.modality == ReconModality::Laminography) ? geom.voxelWidthMm : geom.voxelHeightMm;
    const int expectedNz = std::max(0, roi.nz(effVoxelH));
    const QString officialMetaPath = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));

    const bool useIsolatedStaging =
        !exportOpts.skipExistingSlabs || !hasPriorOwnedArtifacts(officialOutDir, exportOpts.filePrefix);

    bool midRunTypeSwap = false;
    QString midRunErr;
    auto guardedProgress = [&](const ReconProgress &p) {
        if (!midRunTypeSwap && !verifyDatasetIdentityOnDisk(inputDir, info.directory, effId, &midRunErr)) {
            midRunTypeSwap = true;
        }
        if (progressCb) progressCb(p);
    };

    if (useIsolatedStaging) {
        const QString stageDir = QDir(officialOutDir).filePath(
            QStringLiteral(".ctstudio_stage_%1").arg(QUuid::createUuid().toString(QUuid::Id128).left(16)));
        if (!QDir().mkpath(stageDir)) {
            res.ok = false;
            res.errorText = QStringLiteral("Failed to create staging directory: %1").arg(stageDir);
            return res;
        }
        ReconExportOptions stageOpts = exportOpts;
        stageOpts.outputDir = stageDir;
        stageOpts.skipExistingSlabs = false;
        // Preserve backend resume-ledger semantics when operator enabled skipExistingSlabs=true
        // even if optional writeMetadataJson was unchecked!
        stageOpts.writeMetadataJson = exportOpts.writeMetadataJson || exportOpts.skipExistingSlabs;

        res = backend.reconstructVolumeBatch(info, geom, roi, darkField, airField, stageOpts,
                                             profile, overrides, cancelFlag, guardedProgress);
        res.outputDir = officialOutDir;

        QString postErr;
        const bool typeSwap = midRunTypeSwap || !verifyDatasetIdentityOnDisk(inputDir, info.directory, effId, &postErr);
        const bool canPublish = !typeSwap && (res.ok || (res.canceled && exportOpts.skipExistingSlabs));
        if (!canPublish) {
            QString cleanupErr;
            if (!QDir(stageDir).removeRecursively() && QDir(stageDir).exists()) {
                cleanupErr = QStringLiteral(" | Staging cleanup incomplete; residual directory: %1").arg(stageDir);
            }
            if (typeSwap) {
                res.ok = false;
                res.canceled = false;
                res.errorText = (midRunTypeSwap ? midRunErr : postErr) + cleanupErr;
                if (outIdentityMismatch) *outIdentityMismatch = true;
            } else if (!cleanupErr.isEmpty()) {
                res.errorText += cleanupErr;
            }
            res.slicesWritten = 0;
            res.slicesSkipped = 0;
            res.totalSlices = 0;
            res.metadataJsonPath.clear();
            return res;
        }

        QString pubMetaPath, pubErr;
        int residual = 0;
        const bool allowOverwriteExisting = !exportOpts.skipExistingSlabs;
        if (!publishStagedResultSetTransactionally(stageDir, officialOutDir, exportOpts.filePrefix,
                                                   std::max(expectedNz, res.totalSlices),
                                                   allowOverwriteExisting, &pubMetaPath, &pubErr, &residual)) {
            res.ok = false;
            res.canceled = false;
            res.slicesWritten = residual;
            res.slicesSkipped = 0;
            res.totalSlices = 0;
            res.metadataJsonPath.clear();
            res.errorText = pubErr;
            return res;
        }
        res.metadataJsonPath = pubMetaPath;
        return res;
    }

    // In-place resume path (skipExistingSlabs=true with existing prior owned output):
    // Snapshot prior metadata & committed slab ledger BEFORE running so mid-run type swap rolls back
    // ONLY slices provably committed by THIS run whose on-disk SHA-256 matches our committed record,
    // leaving prior valid resumable slices AND any concurrent same-name or differently-named files intact!
    const bool hadOrigMeta = QFileInfo::exists(officialMetaPath);
    QByteArray origMetaBytes;
    bool origMetaReadOk = false;
    helical::OfflineSlabLedger origLedger;
    if (hadOrigMeta) {
        QFile mf(officialMetaPath);
        if (mf.open(QIODevice::ReadOnly)) {
            origMetaBytes = mf.readAll();
            origMetaReadOk = true;
            readLedgerFromBytes(origMetaBytes, &origLedger);
        }
    }

    res = backend.reconstructVolumeBatch(info, geom, roi, darkField, airField, exportOpts,
                                         profile, overrides, cancelFlag, guardedProgress);

    QString postErr;
    if (midRunTypeSwap || !verifyDatasetIdentityOnDisk(inputDir, info.directory, effId, &postErr)) {
        helical::OfflineSlabLedger newLedger;
        {
            QFile nf(officialMetaPath);
            if (nf.open(QIODevice::ReadOnly)) {
                readLedgerFromBytes(nf.readAll(), &newLedger);
            }
        }
        QStringList cleanupErrors;
        int residualNewSlices = 0;
        for (const auto &[sliceIdx, newRec] : newLedger.committedSlices) {
            const auto origIt = origLedger.committedSlices.find(sliceIdx);
            if (origIt != origLedger.committedSlices.end() &&
                origIt->second.byteSize == newRec.byteSize &&
                origIt->second.sha256.compare(newRec.sha256, Qt::CaseInsensitive) == 0) {
                continue; // Belonged to prior valid run; preserve intact!
            }
            const QString p = sliceTiffPath(officialOutDir, exportOpts.filePrefix, sliceIdx);
            if (!QFileInfo::exists(p)) continue;
            // Verify exact file identity before deleting so a concurrently written same-name external
            // file can NEVER be accidentally deleted.
            if (!helical::verifyFileMatchesRecord(p, newRec)) {
                ++residualNewSlices;
                cleanupErrors.push_back(QStringLiteral("external file conflict at %1").arg(p));
                continue;
            }
            if (!QFile::remove(p) && QFileInfo::exists(p)) {
                ++residualNewSlices;
                cleanupErrors.push_back(p);
            }
        }
        if (hadOrigMeta) {
            QString restoreErr;
            if (!origMetaReadOk || !writeBytesAtomic(officialMetaPath, origMetaBytes, &restoreErr)) {
                cleanupErrors.push_back(
                    restoreErr.isEmpty() ? QStringLiteral("failed to restore %1").arg(officialMetaPath) : restoreErr);
            }
        } else if (QFileInfo::exists(officialMetaPath)) {
            if (!QFile::remove(officialMetaPath) && QFileInfo::exists(officialMetaPath)) {
                cleanupErrors.push_back(officialMetaPath);
            }
        }
        res.ok = false;
        res.canceled = false;
        res.slicesWritten = residualNewSlices;
        res.slicesSkipped = 0;
        res.totalSlices = 0;
        res.metadataJsonPath.clear();
        res.errorText = midRunTypeSwap ? midRunErr : postErr;
        if (!cleanupErrors.isEmpty()) {
            res.errorText += QStringLiteral(" | Rollback incomplete; residual files: %1")
                                 .arg(cleanupErrors.join(QStringLiteral(", ")));
        }
        if (outIdentityMismatch) *outIdentityMismatch = true;
    }
    return res;
}

} // namespace ct::recon
