#include "processing/recon/ReconNonV1PublishInternal.h"

#include "processing/helical/HelicalDatasetIO.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStorageInfo>

#include <algorithm>
#include <set>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ct::recon::detail {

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
        QStringLiteral("^%1(\\d{5,})\\.tiff$").arg(QRegularExpression::escape(filePrefix)),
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
        if (outEvictions) {
            outEvictions->push_back(EvictEntry{
                fullPath, entryName, /*verifyBackupRecord=*/true, /*requireExistsForBackup=*/false, it->second});
        }
    }
    return true;
}

bool captureStartupTargetSnapshot(const QString &officialOutDir,
                                  const QString &filePrefix,
                                  int expectedNx,
                                  int expectedNy,
                                  int expectedNz,
                                  OutputBitDepth expectedBitDepth,
                                  bool skipExistingSlabs,
                                  const std::atomic<bool> *cancelFlag,
                                  ResumeTargetSnapshot *outSnapshot,
                                  bool *outCanceled,
                                  QString *outError) {
    if (outCanceled) *outCanceled = false;
    if (!outSnapshot) return false;
    *outSnapshot = {};

    const QString officialMetaPath = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));
    if (!checkPathIsRegularOrAbsent(officialMetaPath, &outSnapshot->hadPriorMeta, outError)) {
        return false;
    }
    for (int k = 0; k < expectedNz; ++k) {
        if (cancelFlag && cancelFlag->load()) {
            if (outCanceled) *outCanceled = true;
            if (outError) *outError = QStringLiteral("Canceled");
            return false;
        }
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(sliceTiffPath(officialOutDir, filePrefix, k), &existsReg, outError)) {
            return false;
        }
    }

    if (outSnapshot->hadPriorMeta) {
        outSnapshot->hasPriorMetaRecord =
            helical::computeSliceFileRecord(officialMetaPath, &outSnapshot->priorMetaRecord, nullptr);
        outSnapshot->priorLedgerValid = readLedgerFromFile(officialMetaPath, &outSnapshot->priorLedger);
    }

    const bool hasPriorOwned = hasPriorOwnedArtifacts(officialOutDir, filePrefix);
    outSnapshot->active = skipExistingSlabs && hasPriorOwned;
    if (!outSnapshot->active) {
        return true;
    }

    if (!outSnapshot->hadPriorMeta || !outSnapshot->hasPriorMetaRecord) {
        if (outError) {
            *outError = QStringLiteral("Resume rejected: existing slices found without readable recon_metadata.json in %1")
                            .arg(officialOutDir);
        }
        return false;
    }

    if (!outSnapshot->priorLedgerValid) {
        return true;
    }

    for (int k = 0; k < expectedNz; ++k) {
        if (cancelFlag && cancelFlag->load()) {
            if (outCanceled) *outCanceled = true;
            if (outError) *outError = QStringLiteral("Canceled");
            return false;
        }
        const QString dst = sliceTiffPath(officialOutDir, filePrefix, k);
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(dst, &existsReg, outError)) {
            return false;
        }
        const auto origIt = outSnapshot->priorLedger.committedSlices.find(k);
        if (origIt == outSnapshot->priorLedger.committedSlices.end()) {
            if (existsReg) {
                if (outError) {
                    *outError = QStringLiteral(
                                    "Resume conflict: uncommitted file already exists at target slice (%1); "
                                    "refusing to overwrite")
                                    .arg(dst);
                }
                return false;
            }
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::UncommittedAtStart, false, {}};
            continue;
        }

        if (!existsReg) {
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::MissingAtStart, false, {}};
            continue;
        }

        helical::CommittedSliceRecord diskRec;
        if (!helical::computeSliceFileRecord(dst, &diskRec, outError)) {
            return false;
        }
        const bool intact =
            recordsEqual(diskRec, origIt->second) &&
            helical::validateExistingSliceTiff(dst, expectedNx, expectedNy, expectedBitDepth);
        if (intact) {
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::IntactAtStart, true, origIt->second};
        } else {
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::CorruptAtStart, true, diskRec};
        }
    }
    return true;
}

bool stagePriorResumeFiles(const QString &officialOutDir,
                           const QString &stageDir,
                           const QString &filePrefix,
                           int expectedNz,
                           const ResumeTargetSnapshot &snapshot,
                           const std::atomic<bool> *cancelFlag,
                           bool *outCanceled,
                           QString *outError) {
    if (outCanceled) *outCanceled = false;
    if (!snapshot.active) return true;

    if (cancelFlag && cancelFlag->load()) {
        if (outCanceled) *outCanceled = true;
        if (outError) *outError = QStringLiteral("Canceled");
        return false;
    }

    qint64 requiredBytes = std::max<qint64>(0, snapshot.priorMetaRecord.byteSize);
    std::vector<int> intactToStage;
    if (snapshot.priorLedgerValid) {
        intactToStage.reserve(snapshot.slices.size());
        for (const auto &[k, snap] : snapshot.slices) {
            if (k < 0 || k >= expectedNz) continue;
            if (snap.state == ResumeTargetState::IntactAtStart && snap.hasExpectedRecord) {
                intactToStage.push_back(k);
                requiredBytes += std::max<qint64>(0, snap.expectedRecord.byteSize);
            }
        }
    }

    const QStorageInfo storage(officialOutDir);
    if (storage.isValid() && storage.bytesAvailable() >= 0 && storage.bytesAvailable() < requiredBytes) {
        if (outError) {
            *outError = QStringLiteral(
                            "Insufficient free disk space to stage %1 bytes of prior committed slices for resume "
                            "(available: %2 bytes in %3)")
                            .arg(requiredBytes)
                            .arg(storage.bytesAvailable())
                            .arg(officialOutDir);
        }
        return false;
    }

    const QString officialMetaPath = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));
    if (!QFile::copy(officialMetaPath, QDir(stageDir).filePath(QStringLiteral("recon_metadata.json")))) {
        if (outError) *outError = QStringLiteral("Failed to stage prior recon_metadata.json for resume");
        return false;
    }

    for (const int k : intactToStage) {
        if (cancelFlag && cancelFlag->load()) {
            if (outCanceled) *outCanceled = true;
            if (outError) *outError = QStringLiteral("Canceled");
            return false;
        }
        const QString srcSlice = sliceTiffPath(officialOutDir, filePrefix, k);
        if (!QFile::copy(srcSlice, sliceTiffPath(stageDir, filePrefix, k))) {
            if (outError) *outError = QStringLiteral("Failed to stage committed slice %1 for resume").arg(srcSlice);
            return false;
        }
    }
    return true;
}

bool validateStagedOutputsBeforePublish(const QString &stageDir,
                                        const QString &filePrefix,
                                        bool resOk,
                                        int expectedNx,
                                        int expectedNy,
                                        int expectedNz,
                                        OutputBitDepth expectedBitDepth,
                                        const std::atomic<bool> *cancelFlag,
                                        helical::OfflineSlabLedger *outStagedLedger,
                                        std::vector<int> *outRequiredIndices,
                                        bool *outCanceled,
                                        QString *outError) {
    if (outCanceled) *outCanceled = false;
    if (outStagedLedger) *outStagedLedger = {};
    if (outRequiredIndices) outRequiredIndices->clear();

    const QString stageMeta = QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"));
    bool metaExists = false;
    if (!checkPathIsRegularOrAbsent(stageMeta, &metaExists, outError)) return false;
    if (!metaExists) {
        if (outError) *outError = QStringLiteral("Expected staged recon_metadata.json ledger is missing before publish");
        return false;
    }
    if (!readLedgerFromFile(stageMeta, outStagedLedger)) {
        if (outError) *outError = QStringLiteral("Staged recon_metadata.json is missing or malformed before publish");
        return false;
    }

    std::vector<int> required;
    if (resOk) {
        required.reserve(static_cast<std::size_t>(std::max(0, expectedNz)));
        for (int k = 0; k < expectedNz; ++k) {
            if (outStagedLedger->committedSlices.find(k) == outStagedLedger->committedSlices.end()) {
                if (outError) {
                    *outError = QStringLiteral("Staged ledger is incomplete: missing committed slice %1/%2")
                                    .arg(k).arg(expectedNz);
                }
                return false;
            }
            required.push_back(k);
        }
    } else {
        for (const auto &[k, rec] : outStagedLedger->committedSlices) {
            if (k < 0 || k >= expectedNz) {
                if (outError) *outError = QStringLiteral("Staged ledger contains out-of-range slice index %1").arg(k);
                return false;
            }
            required.push_back(k);
        }
    }

    for (const int k : required) {
        if (resOk && cancelFlag && cancelFlag->load()) {
            if (outCanceled) *outCanceled = true;
            if (outError) *outError = QStringLiteral("Canceled");
            return false;
        }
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
        const auto it = outStagedLedger->committedSlices.find(k);
        if (it == outStagedLedger->committedSlices.end() || !helical::verifyFileMatchesRecord(src, it->second)) {
            if (outError) {
                *outError = QStringLiteral("Staged slice content does not match committed ledger SHA-256: %1").arg(src);
            }
            return false;
        }
    }

    if (outRequiredIndices) *outRequiredIndices = std::move(required);
    return true;
}

bool buildPublishPlanBeforeCommit(const QString &officialOutDir,
                                  const QString &stageDir,
                                  const QString &filePrefix,
                                  int expectedNz,
                                  bool skipExistingSlabs,
                                  bool publishMetadata,
                                  const ResumeTargetSnapshot &snapshot,
                                  const helical::OfflineSlabLedger &stagedLedger,
                                  const std::vector<int> &requiredIndices,
                                  std::vector<CommitEntry> *outCommitList,
                                  std::vector<EvictEntry> *outStaleEvictions,
                                  QString *outError) {
    if (!outCommitList || !outStaleEvictions) return false;
    outCommitList->clear();
    outStaleEvictions->clear();

    const QString officialMetaPath = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));
    const QString stageMetaPath = QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"));

    // Overwrite mode: ALWAYS re-verify the full stale tail set right before commit so mid-run
    // tail swaps (e.g. slice_00005.tiff replaced with external DR) and newly dropped extra tails
    // (e.g. slice_00006.tiff) are caught before touching officialOutDir.
    if (!skipExistingSlabs) {
        if (!collectStaleTailEvictionsForOverwrite(officialOutDir, filePrefix, expectedNz,
                                                   snapshot.priorLedgerValid, snapshot.priorLedger,
                                                   outStaleEvictions, outError)) {
            return false;
        }
    }

    // Resume mode: verify every IntactAtStart / CorruptAtStart slice still matches its startup snapshot
    // (catches mid-run external swaps even on slices that were previously intact or corrupt at startup!).
    const std::set<int> reqSet(requiredIndices.begin(), requiredIndices.end());
    if (snapshot.active && snapshot.priorLedgerValid) {
        for (const auto &[k, snap] : snapshot.slices) {
            if (snap.state != ResumeTargetState::IntactAtStart &&
                snap.state != ResumeTargetState::CorruptAtStart) {
                continue;
            }
            const QString dst = sliceTiffPath(officialOutDir, filePrefix, k);
            bool existsReg = false;
            if (!checkPathIsRegularOrAbsent(dst, &existsReg, outError)) return false;
            if (!existsReg || !snap.hasExpectedRecord || !helical::verifyFileMatchesRecord(dst, snap.expectedRecord)) {
                if (outError) {
                    *outError = QStringLiteral(
                                    "Resume conflict: target slice (%1) changed externally during reconstruction; "
                                    "aborting publish to preserve external file")
                                    .arg(dst);
                }
                return false;
            }
        }
    }

    outCommitList->reserve(requiredIndices.size() + 1u);
    for (const int k : requiredIndices) {
        const QString name = sliceTiffName(filePrefix, k);
        const QString src = QDir(stageDir).filePath(name);
        const QString dst = QDir(officialOutDir).filePath(name);

        if (snapshot.active && snapshot.priorLedgerValid) {
            const auto snapIt = snapshot.slices.find(k);
            if (snapIt == snapshot.slices.end() ||
                snapIt->second.state == ResumeTargetState::UncommittedAtStart ||
                snapIt->second.state == ResumeTargetState::MissingAtStart) {
                // Absent at startup (uncommitted OR missing-to-repair) -> NEVER overwrite a file created mid-run!
                outCommitList->push_back(CommitEntry{src, dst, name, /*allowReplace=*/false, false, false, {}});
                continue;
            }
            const ResumeSliceSnapshot &snap = snapIt->second;
            if (snap.state == ResumeTargetState::IntactAtStart) {
                const auto newIt = stagedLedger.committedSlices.find(k);
                if (newIt != stagedLedger.committedSlices.end() && recordsEqual(snap.expectedRecord, newIt->second)) {
                    continue; // Already verified intact & unchanged in officialOutDir.
                }
                // Same-slab recompute of an intact slice -> replace ONLY if backup verifies against orig record!
                outCommitList->push_back(CommitEntry{
                    src, dst, name, /*allowReplace=*/true, /*verifyBackupRecord=*/true,
                    /*requireExistsForBackup=*/true, snap.expectedRecord});
                continue;
            }
            // CorruptAtStart -> replace ONLY if evacuated backup still matches exact corrupt-at-start record!
            outCommitList->push_back(CommitEntry{
                src, dst, name, /*allowReplace=*/true, /*verifyBackupRecord=*/true,
                /*requireExistsForBackup=*/true, snap.expectedRecord});
        } else {
            outCommitList->push_back(CommitEntry{
                src, dst, name, /*allowReplace=*/!skipExistingSlabs, false, false, {}});
        }
    }
    (void)reqSet;

    if (publishMetadata) {
        outCommitList->push_back(CommitEntry{
            stageMetaPath, officialMetaPath, QStringLiteral("recon_metadata.json"),
            /*allowReplace=*/snapshot.active || !skipExistingSlabs,
            /*verifyBackupRecord=*/snapshot.active && snapshot.hasPriorMetaRecord,
            /*requireExistsForBackup=*/snapshot.active && snapshot.hasPriorMetaRecord,
            snapshot.priorMetaRecord});
    } else if (!skipExistingSlabs && snapshot.hadPriorMeta) {
        // Overwrite without retaining JSON: reversibly evict stale recon_metadata.json only if unchanged.
        outStaleEvictions->push_back(EvictEntry{
            officialMetaPath, QStringLiteral("recon_metadata.json"),
            /*verifyBackupRecord=*/snapshot.hasPriorMetaRecord,
            /*requireExistsForBackup=*/false,
            snapshot.priorMetaRecord});
    }
    return true;
}

} // namespace ct::recon::detail
