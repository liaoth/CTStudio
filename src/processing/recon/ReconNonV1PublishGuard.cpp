#include "processing/recon/ReconSessionExportBridge.h"

#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/OfflineSlabLedger.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QRegularExpression>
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

QString sliceTiffName(const QString &prefix, int index) {
    return QStringLiteral("%1%2.tiff").arg(prefix).arg(index, 5, 10, QLatin1Char('0'));
}

QString sliceTiffPath(const QString &dir, const QString &prefix, int index) {
    return QDir(dir).filePath(sliceTiffName(prefix, index));
}

// Verifies that `path` is either absent or strictly a regular file (NEVER a directory, symlink,
// NTFS junction, reparse point, or special device). Prevents moving/deleting directory trees.
bool checkPathIsRegularOrAbsent(const QString &path, bool *outExistsAsRegular, QString *outError) {
    if (outExistsAsRegular) *outExistsAsRegular = false;
#ifdef Q_OS_WIN
    const std::wstring wPath = QDir::toNativeSeparators(path).toStdWString();
    const DWORD attrs = ::GetFileAttributesW(wPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return true;
        }
        if (outError) {
            *outError = QStringLiteral("Unable to inspect target path %1 (Win32 err=%2)")
                            .arg(path)
                            .arg(static_cast<unsigned long>(err));
        }
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        if (outError) *outError = QStringLiteral("Refusing to overwrite symlink or reparse point: %1").arg(path);
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        if (outError) *outError = QStringLiteral("Refusing to overwrite directory at target path: %1").arg(path);
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_DEVICE) != 0) {
        if (outError) *outError = QStringLiteral("Refusing to overwrite non-regular device path: %1").arg(path);
        return false;
    }
    if (outExistsAsRegular) *outExistsAsRegular = true;
    return true;
#else
    const QFileInfo fi(path);
    if (fi.isSymLink()) {
        if (outError) *outError = QStringLiteral("Refusing to overwrite symlink at target path: %1").arg(path);
        return false;
    }
    if (!fi.exists()) return true;
    if (fi.isDir() || !fi.isFile()) {
        if (outError) *outError = QStringLiteral("Refusing to overwrite non-regular file or directory: %1").arg(path);
        return false;
    }
    if (outExistsAsRegular) *outExistsAsRegular = true;
    return true;
#endif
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

bool hasPriorOwnedArtifacts(const QString &outputDir, const QString &filePrefix) {
    const QDir d(outputDir);
    if (!d.exists()) return false;
    if (QFileInfo::exists(d.filePath(QStringLiteral("recon_metadata.json")))) return true;
    const QString pat = QStringLiteral("%1*.tif*").arg(filePrefix);
    return !d.entryList({pat}, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot).isEmpty();
}

bool readLedgerFromFile(const QString &metaPath, helical::OfflineSlabLedger *outLedger) {
    if (!outLedger) return false;
    *outLedger = {};
    QFile f(metaPath);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) return false;
    return helical::parseOfflineSlabLedgerFromJson(doc.object(), outLedger);
}

bool recordsEqual(const helical::CommittedSliceRecord &a, const helical::CommittedSliceRecord &b) {
    return a.byteSize == b.byteSize && a.sha256.compare(b.sha256, Qt::CaseInsensitive) == 0;
}

struct CommitEntry {
    QString src;
    QString dst;
    QString name;
    bool allowReplace = false;
};

struct EvictEntry {
    QString dst;
    QString name;
};

struct BackupEntry {
    QString dst;
    QString bak;
};

// Collects ledger-owned stale tail slices (index >= expectedNz) when shrinking Z range on overwrite.
// Any extra slice matching `<prefix>NNNNN.tiff` beyond `expectedNz` that is NOT provably owned by
// `priorLedger` (or is a non-regular file/directory) aborts overwrite before modifying officialOutDir.
bool collectStaleTailEvictionsForOverwrite(const QString &officialOutDir,
                                           const QString &filePrefix,
                                           int expectedNz,
                                           bool priorLedgerValid,
                                           const helical::OfflineSlabLedger &priorLedger,
                                           std::vector<EvictEntry> *outEvictions,
                                           QString *outError) {
    if (outEvictions) outEvictions->clear();
    const QDir d(officialOutDir);
    if (!d.exists()) return true;

    const QRegularExpression rx(
        QStringLiteral("^%1(\\d{5})\\.tiff$").arg(QRegularExpression::escape(filePrefix)),
        QRegularExpression::CaseInsensitiveOption);
    const QStringList entries = d.entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
    for (const QString &entryName : entries) {
        const QRegularExpressionMatch m = rx.match(entryName);
        if (!m.hasMatch()) continue;
        bool okIdx = false;
        const int idx = m.captured(1).toInt(&okIdx);
        if (!okIdx || idx < expectedNz) continue;

        const QString fullPath = d.filePath(entryName);
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(fullPath, &existsReg, outError)) {
            return false;
        }
        if (!existsReg) continue;

        const auto it = priorLedger.committedSlices.find(idx);
        const bool provablyOwned =
            priorLedgerValid && it != priorLedger.committedSlices.end() &&
            helical::verifyFileMatchesRecord(fullPath, it->second);
        if (!provablyOwned) {
            if (outError) {
                *outError = QStringLiteral(
                                "Overwrite rejected: extra slice beyond new Z range (%1) is not provably owned by "
                                "previous recon_metadata.json ledger; please move it or export to a new directory")
                                .arg(fullPath);
            }
            return false;
        }
        if (outEvictions) outEvictions->push_back({fullPath, entryName});
    }
    return true;
}

// Verifies staged slices before evicting or touching any file in officialOutDir:
//   - Completed run (resOk): EVERY index 0..expectedNz-1 MUST exist, match expected (nx, ny, bitDepth),
//     and match stagedLedger SHA-256 when metadata is present.
//   - Canceled resumable run (!resOk): ONLY slices committed in stagedLedger (all in [0, expectedNz))
//     are allowed, and EVERY one must exist, match dimensions/bitDepth, and match stagedLedger SHA-256.
bool validateStagedOutputsBeforePublish(const QString &stageDir,
                                        const QString &filePrefix,
                                        bool resOk,
                                        int expectedNx,
                                        int expectedNy,
                                        int expectedNz,
                                        OutputBitDepth expectedBitDepth,
                                        bool expectLedger,
                                        bool *outHasStageMeta,
                                        helical::OfflineSlabLedger *outStagedLedger,
                                        std::vector<int> *outRequiredIndices,
                                        QString *outError) {
    if (outHasStageMeta) *outHasStageMeta = false;
    if (outStagedLedger) *outStagedLedger = {};
    if (outRequiredIndices) outRequiredIndices->clear();

    const QString stageMeta = QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"));
    bool metaExists = false;
    if (!checkPathIsRegularOrAbsent(stageMeta, &metaExists, outError)) return false;
    if (outHasStageMeta) *outHasStageMeta = metaExists;

    bool ledgerOk = false;
    if (metaExists) {
        ledgerOk = readLedgerFromFile(stageMeta, outStagedLedger);
        if (!ledgerOk) {
            if (outError) *outError = QStringLiteral("Staged recon_metadata.json is missing or malformed before publish");
            return false;
        }
    } else if (expectLedger || !resOk) {
        if (outError) *outError = QStringLiteral("Expected staged recon_metadata.json ledger is missing before publish");
        return false;
    }

    std::vector<int> required;
    if (resOk) {
        required.reserve(static_cast<std::size_t>(std::max(0, expectedNz)));
        for (int k = 0; k < expectedNz; ++k) required.push_back(k);
        if (ledgerOk) {
            for (int k = 0; k < expectedNz; ++k) {
                if (outStagedLedger->committedSlices.find(k) == outStagedLedger->committedSlices.end()) {
                    if (outError) {
                        *outError = QStringLiteral("Staged ledger is incomplete: missing committed slice %1/%2")
                                        .arg(k).arg(expectedNz);
                    }
                    return false;
                }
            }
        }
    } else {
        // Canceled resumable run: publish ONLY slices committed in stagedLedger.
        for (const auto &[k, rec] : outStagedLedger->committedSlices) {
            if (k < 0 || k >= expectedNz) {
                if (outError) *outError = QStringLiteral("Staged ledger contains out-of-range slice index %1").arg(k);
                return false;
            }
            required.push_back(k);
        }
    }

    for (const int k : required) {
        const QString src = sliceTiffPath(stageDir, filePrefix, k);
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(src, &existsReg, outError)) return false;
        if (!existsReg) {
            if (outError) *outError = QStringLiteral("Staged slice missing before publish: %1").arg(src);
            return false;
        }
        if (!helical::validateExistingSliceTiff(src, expectedNx, expectedNy, expectedBitDepth)) {
            if (outError) {
                *outError = QStringLiteral("Staged slice failed dimension/bit-depth/strip validation (%1×%2): %3")
                                .arg(expectedNx).arg(expectedNy).arg(src);
            }
            return false;
        }
        if (ledgerOk) {
            const auto it = outStagedLedger->committedSlices.find(k);
            if (it == outStagedLedger->committedSlices.end() || !helical::verifyFileMatchesRecord(src, it->second)) {
                if (outError) {
                    *outError = QStringLiteral("Staged slice content does not match committed ledger SHA-256: %1").arg(src);
                }
                return false;
            }
        }
    }

    if (outRequiredIndices) *outRequiredIndices = std::move(required);
    return true;
}

// Atomically commits commitList + staleEvictions as a single reversible result set.
//   - Phase 0: rejects non-regular files (directories/symlinks) and any existing target with !allowReplace.
//   - Phase 1: reversibly moves ONLY allowReplace targets & staleEvictions to stageDir/_prev_backup.
//   - Phase 2: moves staged outputs into officialOutDir via no-replace move.
// On ANY failure in Phase 1 or Phase 2, unified rollback restores ALL backed-up files and removes
// ONLY the newly moved-in files, preserving the previous complete reconstruction byte-for-byte.
bool publishStagedResultSetTransactionally(const QString &stageDir,
                                           const QString &officialOutDir,
                                           const std::vector<CommitEntry> &commitList,
                                           const std::vector<EvictEntry> &staleEvictions,
                                           bool hasStageMeta,
                                           QString *outPublishedMetaPath,
                                           QString *outError,
                                           int *outResidualCount) {
    if (outPublishedMetaPath) outPublishedMetaPath->clear();
    if (outResidualCount) *outResidualCount = 0;

    const QString stageMeta = QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"));
    const QString officialMeta = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));
    if (hasStageMeta) {
        QString normErr;
        if (!normalizeStagedMetadataInPlace(stageMeta, officialOutDir, &normErr)) {
            QDir(stageDir).removeRecursively();
            if (outError) *outError = normErr;
            return false;
        }
    }

    // Phase 0: Strict pre-flight type check + conflict check BEFORE touching officialOutDir.
    for (const auto &entry : commitList) {
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(entry.dst, &existsReg, outError)) {
            QDir(stageDir).removeRecursively();
            return false;
        }
        if (!entry.allowReplace && existsReg) {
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
    for (const auto &ev : staleEvictions) {
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(ev.dst, &existsReg, outError)) {
            QDir(stageDir).removeRecursively();
            return false;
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

    // Phase 1: Reversibly evacuate ONLY explicitly authorized overwrite targets & verified stale evictions.
    const QString backupDir = QDir(stageDir).filePath(QStringLiteral("_prev_backup"));
    bool createdBackupDir = false;
    auto backupTarget = [&](const QString &dstPath, const QString &name) -> bool {
        bool existsReg = false;
        QString typeErr;
        if (!checkPathIsRegularOrAbsent(dstPath, &existsReg, &typeErr)) {
            return rollbackAll(typeErr);
        }
        if (!existsReg) return true;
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
        if (!entry.allowReplace) continue; // NEVER evict targets without explicit overwrite authorization!
        if (!backupTarget(entry.dst, entry.name)) return false;
    }
    for (const auto &ev : staleEvictions) {
        if (!backupTarget(ev.dst, ev.name)) return false;
    }

    // Phase 2: Move all staged outputs into officialOutDir via no-replace move.
    for (const auto &entry : commitList) {
        QString mvErr;
        if (!moveFileNoReplace(entry.src, entry.dst, &mvErr)) {
            return rollbackAll(QStringLiteral("Failed to publish staged output %1: %2").arg(entry.name, mvErr));
        }
        movedIn.push_back(entry);
    }

    if (hasStageMeta && outPublishedMetaPath) {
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
    // never collide on slices, metadata, or transactional publish/rollback.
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
    const QString officialMetaPath = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));

    // Pre-flight target path type check (reject directories, symlinks, reparse points immediately).
    bool hadPriorMeta = false;
    if (!checkPathIsRegularOrAbsent(officialMetaPath, &hadPriorMeta, &res.errorText)) {
        res.ok = false;
        return res;
    }
    for (int k = 0; k < expectedNz; ++k) {
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(sliceTiffPath(officialOutDir, exportOpts.filePrefix, k), &existsReg, &res.errorText)) {
            res.ok = false;
            return res;
        }
    }

    helical::OfflineSlabLedger priorLedger;
    const bool priorLedgerValid = hadPriorMeta && readLedgerFromFile(officialMetaPath, &priorLedger);
    const bool hasPriorOwned = hasPriorOwnedArtifacts(officialOutDir, exportOpts.filePrefix);
    const bool isResumingPrior = exportOpts.skipExistingSlabs && hasPriorOwned;

    if (isResumingPrior) {
        if (!hadPriorMeta) {
            res.ok = false;
            res.errorText = QStringLiteral("Resume rejected: existing slices found without recon_metadata.json in %1")
                                .arg(officialOutDir);
            return res;
        }
        if (priorLedgerValid) {
            // Reject pre-existing uncommitted same-name files before running resume so external DRs
            // placed at uncomputed slice indices (e.g. slice_00005.tiff) are NEVER overwritten.
            for (int k = 0; k < expectedNz; ++k) {
                if (priorLedger.committedSlices.find(k) != priorLedger.committedSlices.end()) continue;
                const QString dst = sliceTiffPath(officialOutDir, exportOpts.filePrefix, k);
                bool existsReg = false;
                if (!checkPathIsRegularOrAbsent(dst, &existsReg, &res.errorText)) {
                    res.ok = false;
                    return res;
                }
                if (existsReg) {
                    res.ok = false;
                    res.errorText = QStringLiteral(
                                        "Resume conflict: uncommitted file already exists at target slice (%1); "
                                        "refusing to overwrite")
                                        .arg(dst);
                    return res;
                }
            }
        }
    }

    std::vector<EvictEntry> staleEvictions;
    if (!exportOpts.skipExistingSlabs) {
        if (!collectStaleTailEvictionsForOverwrite(officialOutDir, exportOpts.filePrefix, expectedNz,
                                                   priorLedgerValid, priorLedger, &staleEvictions, &res.errorText)) {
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

    // For resume runs, copy prior recon_metadata.json and prior ledger-committed slices into stageDir
    // so officialOutDir remains 100% isolated during backend computation (even if slabNz changes).
    if (isResumingPrior) {
        if (!QFile::copy(officialMetaPath, QDir(stageDir).filePath(QStringLiteral("recon_metadata.json")))) {
            QDir(stageDir).removeRecursively();
            res.ok = false;
            res.errorText = QStringLiteral("Failed to stage prior recon_metadata.json for resume");
            return res;
        }
        if (priorLedgerValid) {
            for (const auto &[k, rec] : priorLedger.committedSlices) {
                const QString srcSlice = sliceTiffPath(officialOutDir, exportOpts.filePrefix, k);
                bool existsReg = false;
                if (checkPathIsRegularOrAbsent(srcSlice, &existsReg, nullptr) && existsReg) {
                    if (!QFile::copy(srcSlice, sliceTiffPath(stageDir, exportOpts.filePrefix, k))) {
                        QDir(stageDir).removeRecursively();
                        res.ok = false;
                        res.errorText = QStringLiteral("Failed to stage committed slice %1 for resume").arg(srcSlice);
                        return res;
                    }
                }
            }
        }
    }

    bool midRunTypeSwap = false;
    QString midRunErr;
    auto guardedProgress = [&](const ReconProgress &p) {
        if (!midRunTypeSwap && !verifyDatasetIdentityOnDisk(inputDir, info.directory, effId, &midRunErr)) {
            midRunTypeSwap = true;
        }
        if (progressCb) progressCb(p);
    };

    ReconExportOptions stageOpts = exportOpts;
    stageOpts.outputDir = stageDir;
    stageOpts.skipExistingSlabs = isResumingPrior;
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

    bool hasStageMeta = false;
    helical::OfflineSlabLedger stagedLedger;
    std::vector<int> requiredIndices;
    QString valErr;
    if (!validateStagedOutputsBeforePublish(stageDir, exportOpts.filePrefix, res.ok,
                                            expectedNx, expectedNy, expectedNz, exportOpts.bitDepth,
                                            stageOpts.writeMetadataJson,
                                            &hasStageMeta, &stagedLedger, &requiredIndices, &valErr)) {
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

    std::vector<CommitEntry> commitList;
    commitList.reserve(requiredIndices.size() + 1u);
    for (const int k : requiredIndices) {
        const QString name = sliceTiffName(exportOpts.filePrefix, k);
        const QString src = QDir(stageDir).filePath(name);
        const QString dst = QDir(officialOutDir).filePath(name);
        if (isResumingPrior && priorLedgerValid) {
            const auto origIt = priorLedger.committedSlices.find(k);
            if (origIt != priorLedger.committedSlices.end()) {
                const auto newIt = stagedLedger.committedSlices.find(k);
                if (newIt != stagedLedger.committedSlices.end() &&
                    recordsEqual(origIt->second, newIt->second) &&
                    helical::verifyFileMatchesRecord(dst, origIt->second)) {
                    continue; // Prior committed slice already intact in officialOutDir.
                }
                // Prior committed slice was corrupt and repaired by resume -> reversibly replace.
                commitList.push_back({src, dst, name, /*allowReplace=*/true});
                continue;
            }
            // Newly computed slice in resume mode -> NEVER overwrite an existing uncommitted target!
            commitList.push_back({src, dst, name, /*allowReplace=*/false});
        } else {
            commitList.push_back({src, dst, name, /*allowReplace=*/!exportOpts.skipExistingSlabs});
        }
    }
    if (hasStageMeta) {
        commitList.push_back({
            QDir(stageDir).filePath(QStringLiteral("recon_metadata.json")),
            officialMetaPath,
            QStringLiteral("recon_metadata.json"),
            /*allowReplace=*/isResumingPrior || !exportOpts.skipExistingSlabs});
    } else if (!exportOpts.skipExistingSlabs && hadPriorMeta) {
        // Overwrite without metadata: reversibly invalidate stale recon_metadata.json.
        staleEvictions.push_back({officialMetaPath, QStringLiteral("recon_metadata.json")});
    }

    QString pubMetaPath, pubErr;
    int residual = 0;
    if (!publishStagedResultSetTransactionally(stageDir, officialOutDir, commitList, staleEvictions,
                                               hasStageMeta, &pubMetaPath, &pubErr, &residual)) {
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
