#include "processing/recon/ReconNonV1PublishInternal.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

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

QRegularExpression makeSliceSequenceRegex(const QString &filePrefix) {
    return QRegularExpression(
        QStringLiteral("^%1(\\d+)\\.tiff$").arg(QRegularExpression::escape(filePrefix)),
        QRegularExpression::CaseInsensitiveOption);
}

bool isCanonicalSliceFileName(const QString &entryName, const QString &filePrefix, int idx) {
    const QString canonical = sliceTiffName(filePrefix, idx);
#ifdef Q_OS_WIN
    return entryName.compare(canonical, Qt::CaseInsensitive) == 0;
#else
    return entryName == canonical;
#endif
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

void enumeratePrefixSliceEntries(const QString &dirPath,
                                 const QString &filePrefix,
                                 std::vector<SequenceFileEntry> *outEntries) {
    if (!outEntries) return;
    outEntries->clear();
    const QDir d(dirPath);
    if (!d.exists()) return;

    const QRegularExpression rx = makeSliceSequenceRegex(filePrefix);
    const QStringList entries = d.entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
    for (const QString &entryName : entries) {
        const QRegularExpressionMatch m = rx.match(entryName);
        if (!m.hasMatch()) continue;
        bool okIdx = false;
        const int idx = m.captured(1).toInt(&okIdx);
        const bool valid = okIdx && idx >= 0;
        const bool canonical = valid && isCanonicalSliceFileName(entryName, filePrefix, idx);
        outEntries->push_back(SequenceFileEntry{entryName, d.filePath(entryName), valid ? idx : -1, valid, canonical});
    }
}

bool checkNoUnauthorizedTailSlices(const QString &officialOutDir,
                                   const QString &filePrefix,
                                   int expectedNz,
                                   QString *outError) {
    std::vector<SequenceFileEntry> seqEntries;
    enumeratePrefixSliceEntries(officialOutDir, filePrefix, &seqEntries);
    std::set<int> seenCanonical;
    for (const auto &e : seqEntries) {
        if (!e.indexValid || !e.isCanonicalName) {
            if (outError) {
                *outError = QStringLiteral(
                                "Publish rejected: non-canonical slice filename (%1) conflicts with sequence "
                                "namespace; preserving external file")
                                .arg(e.fullPath);
            }
            return false;
        }
        if (!seenCanonical.insert(e.index).second) {
            if (outError) {
                *outError = QStringLiteral(
                                "Publish rejected: duplicate slice index %1 (%2); preserving external file")
                                .arg(e.index).arg(e.fullPath);
            }
            return false;
        }
        if (e.index >= expectedNz) {
            if (outError) {
                *outError = QStringLiteral(
                                "Publish rejected: unauthorized out-of-range slice (%1, index %2 >= %3) exists in "
                                "output directory; refusing to mix or delete external file")
                                .arg(e.fullPath).arg(e.index).arg(expectedNz);
            }
            return false;
        }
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
    std::vector<SequenceFileEntry> seqEntries;
    enumeratePrefixSliceEntries(officialOutDir, filePrefix, &seqEntries);
    std::set<int> seenCanonical;
    for (const auto &e : seqEntries) {
        if (!e.indexValid || !e.isCanonicalName) {
            if (outError) {
                *outError = QStringLiteral(
                                "Overwrite rejected: non-canonical or duplicate-padded slice filename (%1) is not "
                                "owned by this reconstruction; preserving external file")
                                .arg(e.fullPath);
            }
            return false;
        }
        if (!seenCanonical.insert(e.index).second) {
            if (outError) {
                *outError = QStringLiteral(
                                "Overwrite rejected: duplicate slice index %1 (%2); preserving external file")
                                .arg(e.index).arg(e.fullPath);
            }
            return false;
        }
        if (e.index < expectedNz) continue;

        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(e.fullPath, &existsReg, outError)) {
            return false;
        }
        if (!existsReg) continue;

        const auto it = priorLedger.committedSlices.find(e.index);
        const bool provablyOwned =
            priorLedgerValid && it != priorLedger.committedSlices.end() &&
            helical::verifyFileMatchesRecord(e.fullPath, it->second);
        if (!provablyOwned) {
            if (outError) {
                *outError = QStringLiteral(
                                "Overwrite rejected: extra slice beyond new Z range (%1) is not provably owned by "
                                "previous recon_metadata.json ledger; please move it or export to a new directory")
                                .arg(e.fullPath);
            }
            return false;
        }
        if (outEvictions) {
            outEvictions->push_back(EvictEntry{
                e.fullPath, e.entryName, /*verifyBackupRecord=*/true, /*requireExistsForBackup=*/false, it->second});
        }
    }
    return true;
}

} // namespace ct::recon::detail
