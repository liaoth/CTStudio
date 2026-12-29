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
#else
#include <sys/stat.h>
#endif

namespace ct::recon::detail {
namespace {

QRegularExpression makeSliceIndexRegex(const QString &filePrefix) {
    return QRegularExpression(
        QStringLiteral("^%1(\\d{5,})\\.tiff$").arg(QRegularExpression::escape(filePrefix)),
        QRegularExpression::CaseInsensitiveOption);
}

#ifdef Q_OS_WIN
std::uint64_t fileTimeToU64(const FILETIME &ft) noexcept {
    return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) |
           static_cast<std::uint64_t>(ft.dwLowDateTime);
}
#endif

} // namespace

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

bool captureEmptyFileIdentity(const QString &path, EmptyFileIdentity *outId, QString *outError) {
    if (!outId) return false;
    *outId = {};
    bool existsReg = false;
    if (!checkPathIsRegularOrAbsent(path, &existsReg, outError)) return false;
    if (!existsReg) {
        if (outError) *outError = QStringLiteral("Expected empty target file is missing: %1").arg(path);
        return false;
    }
#ifdef Q_OS_WIN
    const std::wstring wPath = QDir::toNativeSeparators(path).toStdWString();
    HANDLE h = ::CreateFileW(wPath.c_str(), 0,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (outError) {
            *outError = QStringLiteral("Unable to query empty file identity for %1 (Win32 err=%2)")
                            .arg(path)
                            .arg(static_cast<unsigned long>(::GetLastError()));
        }
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = ::GetFileInformationByHandle(h, &info);
    const DWORD err = ok ? 0 : ::GetLastError();
    ::CloseHandle(h);
    if (!ok) {
        if (outError) {
            *outError = QStringLiteral("GetFileInformationByHandle failed for %1 (Win32 err=%2)")
                            .arg(path)
                            .arg(static_cast<unsigned long>(err));
        }
        return false;
    }
    if (info.nFileSizeHigh != 0 || info.nFileSizeLow != 0) {
        if (outError) *outError = QStringLiteral("Target file is no longer zero bytes: %1").arg(path);
        return false;
    }
    outId->valid = true;
    outId->volumeId = static_cast<std::uint64_t>(info.dwVolumeSerialNumber);
    outId->fileIdHigh = static_cast<std::uint64_t>(info.nFileIndexHigh);
    outId->fileIdLow = static_cast<std::uint64_t>(info.nFileIndexLow);
    outId->creationTime = fileTimeToU64(info.ftCreationTime);
    outId->lastWriteTime = fileTimeToU64(info.ftLastWriteTime);
    return true;
#else
    struct stat st{};
    const QByteArray native = QFile::encodeName(path);
    if (::lstat(native.constData(), &st) != 0 || !S_ISREG(st.st_mode)) {
        if (outError) *outError = QStringLiteral("Unable to stat empty file: %1").arg(path);
        return false;
    }
    if (st.st_size != 0) {
        if (outError) *outError = QStringLiteral("Target file is no longer zero bytes: %1").arg(path);
        return false;
    }
    outId->valid = true;
    outId->volumeId = static_cast<std::uint64_t>(st.st_dev);
    outId->fileIdHigh = 0;
    outId->fileIdLow = static_cast<std::uint64_t>(st.st_ino);
    outId->creationTime = 0;
    outId->lastWriteTime = static_cast<std::uint64_t>(st.st_mtime);
    return true;
#endif
}

bool verifyEmptyFileMatchesIdentity(const QString &path, const EmptyFileIdentity &expectedId, QString *outError) {
    if (!expectedId.valid) {
        if (outError) *outError = QStringLiteral("Invalid startup empty-file identity for %1").arg(path);
        return false;
    }
    EmptyFileIdentity curId;
    if (!captureEmptyFileIdentity(path, &curId, outError)) return false;
    if (!(curId == expectedId)) {
        if (outError) {
            *outError = QStringLiteral("Previously empty target file changed identity during reconstruction: %1")
                            .arg(path);
        }
        return false;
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

bool checkNoUnauthorizedTailSlices(const QString &officialOutDir,
                                   const QString &filePrefix,
                                   int expectedNz,
                                   QString *outError) {
    const QDir d(officialOutDir);
    if (!d.exists()) return true;

    const QRegularExpression rx = makeSliceIndexRegex(filePrefix);
    const QStringList entries = d.entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
    for (const QString &entryName : entries) {
        const QRegularExpressionMatch m = rx.match(entryName);
        if (!m.hasMatch()) continue;
        bool okIdx = false;
        const int idx = m.captured(1).toInt(&okIdx);
        if (!okIdx || idx < expectedNz) continue;

        const QString fullPath = d.filePath(entryName);
        if (outError) {
            *outError = QStringLiteral(
                            "Publish rejected: unauthorized out-of-range slice (%1, index %2 >= %3) exists in output "
                            "directory; refusing to mix or delete external file")
                            .arg(fullPath).arg(idx).arg(expectedNz);
        }
        return false;
    }
    return true;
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

    const QRegularExpression rx = makeSliceIndexRegex(filePrefix);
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

    if (skipExistingSlabs && !checkNoUnauthorizedTailSlices(officialOutDir, filePrefix, expectedNz, outError)) {
        return false;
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
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::UncommittedAtStart, false, {}, {}};
            continue;
        }

        if (!existsReg) {
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::MissingAtStart, false, {}, {}};
            continue;
        }

        // Distinguish a registered slice truncated to 0 bytes before startup (repairable if unchanged)
        // without relaxing OfflineSlabLedger::computeSliceFileRecord's rejection of empty files!
        if (QFileInfo(dst).size() == 0) {
            EmptyFileIdentity emptyId;
            if (!captureEmptyFileIdentity(dst, &emptyId, outError)) {
                return false;
            }
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::EmptyCorruptAtStart, false, {}, emptyId};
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
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::IntactAtStart, true, origIt->second, {}};
        } else {
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::CorruptAtStart, true, diskRec, {}};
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

    // Tail verification for ALL modes:
    //   - Overwrite: re-verify full stale-tail set against priorLedger (evict ONLY provably owned tails).
    //   - Fresh & Resume (skipExistingSlabs=true): forbid ANY unauthorized out-of-range tail >= expectedNz.
    if (!skipExistingSlabs) {
        if (!collectStaleTailEvictionsForOverwrite(officialOutDir, filePrefix, expectedNz,
                                                   snapshot.priorLedgerValid, snapshot.priorLedger,
                                                   outStaleEvictions, outError)) {
            return false;
        }
    } else if (!checkNoUnauthorizedTailSlices(officialOutDir, filePrefix, expectedNz, outError)) {
        return false;
    }

    // Resume mode: verify every IntactAtStart / CorruptAtStart / EmptyCorruptAtStart slice still matches
    // its startup snapshot before touching officialOutDir.
    if (snapshot.active && snapshot.priorLedgerValid) {
        for (const auto &[k, snap] : snapshot.slices) {
            const QString dst = sliceTiffPath(officialOutDir, filePrefix, k);
            if (snap.state == ResumeTargetState::IntactAtStart ||
                snap.state == ResumeTargetState::CorruptAtStart) {
                bool existsReg = false;
                if (!checkPathIsRegularOrAbsent(dst, &existsReg, outError)) return false;
                if (!existsReg || !snap.hasExpectedRecord ||
                    !helical::verifyFileMatchesRecord(dst, snap.expectedRecord)) {
                    if (outError) {
                        *outError = QStringLiteral(
                                        "Resume conflict: target slice (%1) changed externally during reconstruction; "
                                        "aborting publish to preserve external file")
                                        .arg(dst);
                    }
                    return false;
                }
            } else if (snap.state == ResumeTargetState::EmptyCorruptAtStart) {
                QString idErr;
                if (!verifyEmptyFileMatchesIdentity(dst, snap.emptyIdentity, &idErr)) {
                    if (outError) {
                        *outError = QStringLiteral(
                                        "Resume conflict: previously empty slice (%1) changed externally during "
                                        "reconstruction; aborting publish to preserve external file (%2)")
                                        .arg(dst, idErr);
                    }
                    return false;
                }
            }
        }
    }

    outCommitList->reserve(requiredIndices.size() + 1u);
    for (const int k : requiredIndices) {
        const auto stagedIt = stagedLedger.committedSlices.find(k);
        if (stagedIt == stagedLedger.committedSlices.end()) {
            if (outError) *outError = QStringLiteral("Missing committed ledger record for slice %1").arg(k);
            return false;
        }
        const QString name = sliceTiffName(filePrefix, k);
        const QString src = QDir(stageDir).filePath(name);
        const QString dst = QDir(officialOutDir).filePath(name);

        CommitEntry entry;
        entry.src = src;
        entry.dst = dst;
        entry.name = name;
        entry.verifyCommittedRecord = true;
        entry.verifySliceTiffSpec = true;
        entry.expectedCommittedRecord = stagedIt->second;

        if (snapshot.active && snapshot.priorLedgerValid) {
            const auto snapIt = snapshot.slices.find(k);
            if (snapIt == snapshot.slices.end() ||
                snapIt->second.state == ResumeTargetState::UncommittedAtStart ||
                snapIt->second.state == ResumeTargetState::MissingAtStart) {
                entry.allowReplace = false;
                outCommitList->push_back(std::move(entry));
                continue;
            }
            const ResumeSliceSnapshot &snap = snapIt->second;
            if (snap.state == ResumeTargetState::IntactAtStart) {
                if (recordsEqual(snap.expectedRecord, stagedIt->second)) {
                    continue; // Already verified intact & unchanged in officialOutDir.
                }
                entry.allowReplace = true;
                entry.verifyBackupRecord = true;
                entry.requireExistsForBackup = true;
                entry.expectedBackupRecord = snap.expectedRecord;
                outCommitList->push_back(std::move(entry));
                continue;
            }
            if (snap.state == ResumeTargetState::EmptyCorruptAtStart) {
                entry.allowReplace = true;
                entry.verifyBackupEmptyIdentity = true;
                entry.requireExistsForBackup = true;
                entry.expectedBackupEmptyIdentity = snap.emptyIdentity;
                outCommitList->push_back(std::move(entry));
                continue;
            }
            // CorruptAtStart -> replace ONLY if evacuated backup matches exact corrupt-at-start SHA-256!
            entry.allowReplace = true;
            entry.verifyBackupRecord = true;
            entry.requireExistsForBackup = true;
            entry.expectedBackupRecord = snap.expectedRecord;
            outCommitList->push_back(std::move(entry));
        } else {
            entry.allowReplace = !skipExistingSlabs;
            outCommitList->push_back(std::move(entry));
        }
    }

    if (publishMetadata) {
        CommitEntry metaEntry;
        metaEntry.src = stageMetaPath;
        metaEntry.dst = officialMetaPath;
        metaEntry.name = QStringLiteral("recon_metadata.json");
        metaEntry.allowReplace = snapshot.active || !skipExistingSlabs;
        metaEntry.verifyBackupRecord = snapshot.active && snapshot.hasPriorMetaRecord;
        metaEntry.requireExistsForBackup = snapshot.active && snapshot.hasPriorMetaRecord;
        metaEntry.expectedBackupRecord = snapshot.priorMetaRecord;
        outCommitList->push_back(std::move(metaEntry));
    } else if (!skipExistingSlabs && snapshot.hadPriorMeta) {
        outStaleEvictions->push_back(EvictEntry{
            officialMetaPath, QStringLiteral("recon_metadata.json"),
            /*verifyBackupRecord=*/snapshot.hasPriorMetaRecord,
            /*requireExistsForBackup=*/false,
            snapshot.priorMetaRecord});
    }
    return true;
}

bool verifyFinalPublishedDirectory(const QString &officialOutDir,
                                   const PublishFinalVerifySpec &spec,
                                   QString *outError) {
    if (!spec.enabled) return true;
    const QDir d(officialOutDir);
    if (!d.exists()) {
        if (outError) *outError = QStringLiteral("Official output directory vanished before final verification");
        return false;
    }

    // 1. Ensure NO unauthorized same-prefix slice index (e.g. out-of-range tail slice_00006.tiff)
    //    exists anywhere in officialOutDir (including concurrent drops during beforePhase1Hook).
    const QRegularExpression rx = makeSliceIndexRegex(spec.filePrefix);
    const QStringList entries = d.entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
    for (const QString &entryName : entries) {
        const QRegularExpressionMatch m = rx.match(entryName);
        if (!m.hasMatch()) continue;
        bool okIdx = false;
        const int idx = m.captured(1).toInt(&okIdx);
        if (!okIdx || spec.allowedIndices.find(idx) == spec.allowedIndices.end()) {
            if (outError) {
                *outError = QStringLiteral(
                                "Final publish verification failed: unauthorized slice (%1, index %2) present "
                                "outside committed set; rolling back to preserve external file")
                                .arg(d.filePath(entryName)).arg(idx);
            }
            return false;
        }
    }

    // 2. Verify EVERY slice in allowedIndices exists as a regular file, matches TIFF dimensions/bitDepth/strips,
    //    and matches the committed ledger SHA-256 on disk BEFORE _prev_backup/ is deleted!
    for (const int k : spec.allowedIndices) {
        const QString dst = sliceTiffPath(officialOutDir, spec.filePrefix, k);
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(dst, &existsReg, outError)) return false;
        if (!existsReg) {
            if (outError) *outError = QStringLiteral("Final publish verification failed: missing slice %1").arg(dst);
            return false;
        }
        if (!helical::validateExistingSliceTiff(dst, spec.expectedNx, spec.expectedNy, spec.expectedBitDepth)) {
            if (outError) {
                *outError = QStringLiteral(
                                "Final publish verification failed: TIFF spec validation failed (%1×%2) for %3")
                                .arg(spec.expectedNx).arg(spec.expectedNy).arg(dst);
            }
            return false;
        }
        const auto it = spec.expectedLedger.committedSlices.find(k);
        if (it == spec.expectedLedger.committedSlices.end() || !helical::verifyFileMatchesRecord(dst, it->second)) {
            if (outError) {
                *outError = QStringLiteral(
                                "Final publish verification failed: published slice content does not match "
                                "committed SHA-256 for %1")
                                .arg(dst);
            }
            return false;
        }
    }
    return true;
}

} // namespace ct::recon::detail
