#include "processing/recon/ReconSessionExportBridge.h"

#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/OfflineSlabLedger.h"
#include "processing/recon/ReconNonV1PublishInternal.h"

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
    const QFileInfo dstFi(dstPath);
    if (dstFi.exists() || dstFi.isSymLink()) {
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

struct BackupEntry {
    QString dst;
    QString bak;
};

} // namespace

namespace detail {

bool publishStagedResultSetTransactionally(const QString &stageDir,
                                           const QString &officialOutDir,
                                           const std::vector<CommitEntry> &commitList,
                                           const std::vector<EvictEntry> &staleEvictions,
                                           bool publishMetadata,
                                           QString *outPublishedMetaPath,
                                           QString *outError,
                                           int *outResidualCount,
                                           const PublishFinalVerifySpec &finalVerify,
                                           const std::function<void()> &beforePhase1Hook) {
    if (outPublishedMetaPath) outPublishedMetaPath->clear();
    if (outResidualCount) *outResidualCount = 0;

    auto cleanupStageOnly = [&](const QString &cause) -> bool {
        QString cleanNote;
        if (!QDir(stageDir).removeRecursively() && QDir(stageDir).exists()) {
            cleanNote = QStringLiteral(" | Residual staging dir: %1").arg(stageDir);
            if (outResidualCount) *outResidualCount = 1;
        }
        if (outError) *outError = cause + cleanNote;
        return false;
    };

    const QString stageMeta = QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"));
    const QString officialMeta = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));
    helical::CommittedSliceRecord expectedPublishedMetaRec;
    bool hasExpectedPublishedMetaRec = false;
    if (publishMetadata) {
        QString normErr;
        if (!normalizeStagedMetadataInPlace(stageMeta, officialOutDir, &normErr)) {
            return cleanupStageOnly(normErr);
        }
        helical::OfflineSlabLedger normLedger;
        if (!readLedgerFromFile(stageMeta, &normLedger) ||
            !helical::computeSliceFileRecord(stageMeta, &expectedPublishedMetaRec, &normErr)) {
            return cleanupStageOnly(normErr.isEmpty()
                                        ? QStringLiteral("Normalized staged recon_metadata.json failed ledger verification")
                                        : normErr);
        }
        hasExpectedPublishedMetaRec = true;
    }

    // Phase 0: Strict pre-flight type, permission, and content check BEFORE touching officialOutDir.
    for (const auto &entry : commitList) {
        bool existsReg = false;
        QString typeErr;
        if (!checkPathIsRegularOrAbsent(entry.dst, &existsReg, &typeErr)) {
            return cleanupStageOnly(typeErr);
        }
        if (!entry.allowReplace && existsReg) {
            return cleanupStageOnly(
                QStringLiteral("Publish conflict: target file already exists without overwrite permission (%1); "
                               "existing file preserved")
                    .arg(entry.dst));
        }
        if (entry.allowReplace && entry.verifyBackupEmptyIdentity) {
            QString idErr;
            if (!existsReg || !verifyEmptyFileMatchesIdentity(entry.dst, entry.expectedBackupEmptyIdentity, &idErr)) {
                return cleanupStageOnly(
                    QStringLiteral("Publish conflict: previously empty target (%1) changed externally during "
                                   "reconstruction; existing file preserved (%2)")
                        .arg(entry.dst, idErr));
            }
        } else if (entry.allowReplace && entry.verifyBackupRecord) {
            if (!existsReg) {
                if (entry.requireExistsForBackup) {
                    return cleanupStageOnly(
                        QStringLiteral("Publish conflict: expected target (%1) vanished during reconstruction; "
                                       "aborting publish")
                            .arg(entry.dst));
                }
            } else if (!helical::verifyFileMatchesRecord(entry.dst, entry.expectedBackupRecord)) {
                return cleanupStageOnly(
                    QStringLiteral("Publish conflict: target file (%1) changed externally during reconstruction; "
                                   "existing file preserved")
                        .arg(entry.dst));
            }
        }
    }
    for (const auto &ev : staleEvictions) {
        bool existsReg = false;
        QString typeErr;
        if (!checkPathIsRegularOrAbsent(ev.dst, &existsReg, &typeErr)) {
            return cleanupStageOnly(typeErr);
        }
        if (ev.verifyBackupRecord && existsReg && !helical::verifyFileMatchesRecord(ev.dst, ev.expectedBackupRecord)) {
            return cleanupStageOnly(
                QStringLiteral("Publish conflict: stale file (%1) changed externally before eviction; "
                               "external file preserved")
                    .arg(ev.dst));
        }
    }

    if (beforePhase1Hook) beforePhase1Hook();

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
                failures.push_back(QStringLiteral("restore %1 from %2 (%3)").arg(it->dst, it->bak, restErr));
            }
        }
        // NEVER recursively remove stageDir/_prev_backup if ANY backup restoration failed!
        if (failures.isEmpty()) {
            if (!QDir(stageDir).removeRecursively() && QDir(stageDir).exists()) {
                failures.push_back(stageDir);
            }
        }
        if (outResidualCount) *outResidualCount = static_cast<int>(failures.size());
        if (outError) {
            *outError = cause;
            if (!failures.isEmpty()) {
                *outError += QStringLiteral(" | Rollback incomplete; preserved backup/residual: %1")
                                 .arg(failures.join(QStringLiteral(", ")));
            }
        }
        return false;
    };

    // Phase 1: Reversibly evacuate ONLY explicitly authorized overwrite targets & verified stale evictions,
    // and re-verify evacuated backup SHA-256 / empty-file identity inside _prev_backup/ (TOCTOU-proof!).
    const QString backupDir = QDir(stageDir).filePath(QStringLiteral("_prev_backup"));
    bool createdBackupDir = false;
    auto backupTarget = [&](const QString &dstPath,
                            const QString &name,
                            bool verifyRecord,
                            bool verifyEmptyId,
                            bool requireExists,
                            const helical::CommittedSliceRecord &expectedRec,
                            const EmptyFileIdentity &expectedEmptyId) -> bool {
        bool existsReg = false;
        QString typeErr;
        if (!checkPathIsRegularOrAbsent(dstPath, &existsReg, &typeErr)) {
            return rollbackAll(typeErr);
        }
        if (!existsReg) {
            if ((verifyRecord || verifyEmptyId) && requireExists) {
                return rollbackAll(
                    QStringLiteral("Publish conflict: target %1 vanished concurrently before replacement").arg(name));
            }
            return true;
        }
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
        // Push BEFORE post-move verification so rollbackAll ALWAYS restores this evacuated file!
        backedUp.push_back({dstPath, bakPath});
        if (verifyEmptyId) {
            QString idErr;
            if (!verifyEmptyFileMatchesIdentity(bakPath, expectedEmptyId, &idErr)) {
                return rollbackAll(
                    QStringLiteral("Publish conflict: evacuated empty target %1 changed concurrently right before "
                                   "replacement; rolling back to preserve external file (%2)")
                        .arg(name, idErr));
            }
        } else if (verifyRecord) {
            QString recErr;
            if (!helical::verifyFileMatchesRecord(bakPath, expectedRec, &recErr)) {
                return rollbackAll(
                    QStringLiteral("Publish conflict: evacuated target %1 changed concurrently right before "
                                   "replacement; rolling back to preserve external file (%2)")
                        .arg(name, recErr));
            }
        }
        return true;
    };

    for (const auto &entry : commitList) {
        if (!entry.allowReplace) continue;
        if (!backupTarget(entry.dst, entry.name, entry.verifyBackupRecord, entry.verifyBackupEmptyIdentity,
                          entry.requireExistsForBackup, entry.expectedBackupRecord, entry.expectedBackupEmptyIdentity)) {
            return false;
        }
    }
    for (const auto &ev : staleEvictions) {
        if (!backupTarget(ev.dst, ev.name, ev.verifyBackupRecord, false,
                          ev.requireExistsForBackup, ev.expectedBackupRecord, {})) {
            return false;
        }
    }

    // Phase 2: Move all staged outputs into officialOutDir via atomic no-replace move.
    for (const auto &entry : commitList) {
        QString mvErr;
        if (!moveFileNoReplace(entry.src, entry.dst, &mvErr)) {
            return rollbackAll(QStringLiteral("Failed to publish staged output %1: %2").arg(entry.name, mvErr));
        }
        movedIn.push_back(entry);
    }

    // Phase 3: Verify moved-in content (SHA-256 + TIFF spec + normalized metadata) AND final
    // officialOutDir index set BEFORE deleting stageDir/_prev_backup/ (TOCTOU-proof!).
    for (const auto &entry : movedIn) {
        bool existsReg = false;
        QString err;
        if (!checkPathIsRegularOrAbsent(entry.dst, &existsReg, &err) || !existsReg) {
            return rollbackAll(err.isEmpty()
                                   ? QStringLiteral("Published output missing before finalization: %1").arg(entry.dst)
                                   : err);
        }
        if (entry.verifyCommittedRecord) {
            if (!helical::verifyFileMatchesRecord(entry.dst, entry.expectedCommittedRecord, &err)) {
                return rollbackAll(
                    QStringLiteral("Final publish verification failed: moved-in output %1 does not match "
                                   "committed SHA-256 (%2)")
                        .arg(entry.name, err));
            }
        }
        if (entry.verifySliceTiffSpec && finalVerify.enabled) {
            if (!helical::validateExistingSliceTiff(entry.dst, finalVerify.expectedNx,
                                                    finalVerify.expectedNy, finalVerify.expectedBitDepth)) {
                return rollbackAll(
                    QStringLiteral("Final publish verification failed: moved-in slice %1 failed TIFF spec check (%2×%3)")
                        .arg(entry.name).arg(finalVerify.expectedNx).arg(finalVerify.expectedNy));
            }
        }
        if (publishMetadata && hasExpectedPublishedMetaRec &&
            entry.name == QStringLiteral("recon_metadata.json")) {
            helical::OfflineSlabLedger finalMetaLedger;
            if (!helical::verifyFileMatchesRecord(entry.dst, expectedPublishedMetaRec, &err) ||
                !readLedgerFromFile(entry.dst, &finalMetaLedger)) {
                return rollbackAll(
                    QStringLiteral("Final publish verification failed: moved-in recon_metadata.json tampered (%1)")
                        .arg(err));
            }
        }
    }

    if (finalVerify.enabled) {
        QString dirErr;
        if (!verifyFinalPublishedDirectory(officialOutDir, finalVerify, &dirErr)) {
            return rollbackAll(dirErr);
        }
    }

    if (publishMetadata && outPublishedMetaPath) {
        *outPublishedMetaPath = officialMeta;
    }
    QDir(stageDir).removeRecursively();
    return true;
}

} // namespace detail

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

    QLockFile dirLock(QDir(officialOutDir).filePath(QStringLiteral(".ctstudio_recon.lock")));
    dirLock.setStaleLockTime(0);
    if (!dirLock.tryLock(0)) {
        res.ok = false;
        res.errorText = QStringLiteral("Output directory is locked by another active reconstruction job: %1").arg(officialOutDir);
        return res;
    }

    const double effVoxelW = geom.voxelWidthMm;
    const double effVoxelH = (geom.modality == ReconModality::Laminography) ? geom.voxelWidthMm : geom.voxelHeightMm;
    const int expectedNx = std::max(0, roi.nx(effVoxelW));
    const int expectedNy = std::max(0, roi.ny(effVoxelW));
    const int expectedNz = std::max(0, roi.nz(effVoxelH));

    detail::ResumeTargetSnapshot snapshot;
    bool snapCanceled = false;
    if (!detail::captureStartupTargetSnapshot(officialOutDir, exportOpts.filePrefix,
                                              expectedNx, expectedNy, expectedNz, exportOpts.bitDepth,
                                              exportOpts.skipExistingSlabs, cancelFlag,
                                              &snapshot, &snapCanceled, &res.errorText)) {
        res.ok = false;
        res.canceled = snapCanceled;
        return res;
    }

    // Fast-fail startup check for unowned stale tail slices before investing compute time.
    if (!exportOpts.skipExistingSlabs) {
        std::vector<detail::EvictEntry> preflightEvictions;
        if (!detail::collectStaleTailEvictionsForOverwrite(officialOutDir, exportOpts.filePrefix, expectedNz,
                                                           snapshot.priorLedgerValid, snapshot.priorLedger,
                                                           &preflightEvictions, &res.errorText)) {
            res.ok = false;
            return res;
        }
    }

    const QString stageDir = QDir(officialOutDir).filePath(
        QStringLiteral(".ctstudio_stage_%1").arg(QUuid::createUuid().toString(QUuid::Id128).left(16)));
    if (!QDir().mkpath(stageDir)) {
        res.ok = false;
        res.errorText = QStringLiteral("Failed to create staging directory: %1").arg(stageDir);
        return res;
    }

    bool stageCanceled = false;
    if (!detail::stagePriorResumeFiles(officialOutDir, stageDir, exportOpts.filePrefix, expectedNz,
                                       snapshot, cancelFlag, &stageCanceled, &res.errorText)) {
        QDir(stageDir).removeRecursively();
        res.ok = false;
        res.canceled = stageCanceled;
        return res;
    }

    bool midRunTypeSwap = false;
    QString midRunErr;
    auto guardedProgress = [&](const ReconProgress &p) {
        if (!midRunTypeSwap && !verifyDatasetIdentityOnDisk(inputDir, info.directory, effId, &midRunErr)) {
            midRunTypeSwap = true;
        }
        if (progressCb) progressCb(p);
    };

    // ALWAYS enable staged OfflineSlabLedger (per-slab SHA-256 + ledgerSealSha256) during staging
    // so same-spec pixel-level corruption is ALWAYS caught before publish. User flags ONLY control
    // whether recon_metadata.json is published into officialOutDir!
    ReconExportOptions stageOpts = exportOpts;
    stageOpts.outputDir = stageDir;
    stageOpts.skipExistingSlabs = snapshot.active;
    stageOpts.writeMetadataJson = true;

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

    helical::OfflineSlabLedger stagedLedger;
    std::vector<int> requiredIndices;
    bool valCanceled = false;
    QString valErr;
    if (!detail::validateStagedOutputsBeforePublish(stageDir, exportOpts.filePrefix, res.ok,
                                                    expectedNx, expectedNy, expectedNz, exportOpts.bitDepth,
                                                    cancelFlag, &stagedLedger, &requiredIndices,
                                                    &valCanceled, &valErr)) {
        QString cleanupErr;
        if (!QDir(stageDir).removeRecursively() && QDir(stageDir).exists()) {
            cleanupErr = QStringLiteral(" | Residual staging directory: %1").arg(stageDir);
        }
        res.ok = false;
        res.canceled = valCanceled;
        res.slicesWritten = 0;
        res.slicesSkipped = 0;
        res.totalSlices = 0;
        res.metadataJsonPath.clear();
        res.errorText = valErr + cleanupErr;
        return res;
    }

    if (res.canceled && requiredIndices.empty()) {
        QDir(stageDir).removeRecursively();
        res.slicesWritten = 0;
        res.slicesSkipped = 0;
        res.metadataJsonPath.clear();
        return res;
    }

    const bool publishMetadata = exportOpts.writeMetadataJson || exportOpts.skipExistingSlabs;
    std::vector<detail::CommitEntry> commitList;
    std::vector<detail::EvictEntry> staleEvictions;
    QString planErr;
    if (!detail::buildPublishPlanBeforeCommit(officialOutDir, stageDir, exportOpts.filePrefix, expectedNz,
                                              exportOpts.skipExistingSlabs, publishMetadata, snapshot,
                                              stagedLedger, requiredIndices,
                                              &commitList, &staleEvictions, &planErr)) {
        QString cleanupErr;
        if (!QDir(stageDir).removeRecursively() && QDir(stageDir).exists()) {
            cleanupErr = QStringLiteral(" | Residual staging directory: %1").arg(stageDir);
        }
        res.ok = false;
        res.canceled = false;
        res.slicesWritten = 0;
        res.slicesSkipped = 0;
        res.totalSlices = 0;
        res.metadataJsonPath.clear();
        res.errorText = planErr + cleanupErr;
        return res;
    }

    detail::PublishFinalVerifySpec finalVerify;
    finalVerify.enabled = true;
    finalVerify.filePrefix = exportOpts.filePrefix;
    finalVerify.expectedNx = expectedNx;
    finalVerify.expectedNy = expectedNy;
    finalVerify.expectedNz = expectedNz;
    finalVerify.expectedBitDepth = exportOpts.bitDepth;
    finalVerify.allowedIndices.insert(requiredIndices.begin(), requiredIndices.end());
    finalVerify.expectedLedger = stagedLedger;

    QString pubMetaPath, pubErr;
    int residual = 0;
    if (!detail::publishStagedResultSetTransactionally(stageDir, officialOutDir, commitList, staleEvictions,
                                                       publishMetadata, &pubMetaPath, &pubErr, &residual,
                                                       finalVerify)) {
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

} // namespace ct::recon
