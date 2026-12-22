#include "diagnostics/CrashHandler.h"

#include "acquisition/AlarmAuditService.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <QSysInfo>
#include <QThread>

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#endif

namespace ct::diag {
namespace {

std::filesystem::path g_dumpDirectory;
int g_maxRetainedDumps = 10;

#ifdef _WIN32
constexpr std::size_t kMaxDumpPathChars = 1024;
wchar_t g_dumpDirWide[kMaxDumpPathChars] = {};
bool g_handlerInstalled = false;

LONG WINAPI ctUnhandledExceptionFilter(EXCEPTION_POINTERS *exceptionInfo) {
    if (g_dumpDirWide[0] == L'\0') {
        return EXCEPTION_EXECUTE_HANDLER;
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const DWORD pid = GetCurrentProcessId();
    wchar_t filePath[kMaxDumpPathChars] = {};
    _snwprintf_s(
        filePath, kMaxDumpPathChars, _TRUNCATE,
        L"%ls\\CTStudio-crash-%04u%02u%02u-%02u%02u%02u-%lu.dmp",
        g_dumpDirWide,
        static_cast<unsigned>(st.wYear),
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        static_cast<unsigned long>(pid));

    HANDLE hFile = CreateFileW(
        filePath,
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei{};
        mei.ThreadId = GetCurrentThreadId();
        mei.ExceptionPointers = exceptionInfo;
        mei.ClientPointers = FALSE;
        const auto dumpType = static_cast<MINIDUMP_TYPE>(
            MiniDumpWithDataSegs | MiniDumpWithHandleData | MiniDumpWithThreadInfo);
        MiniDumpWriteDump(
            GetCurrentProcess(),
            pid,
            hFile,
            dumpType,
            exceptionInfo ? &mei : nullptr,
            nullptr,
            nullptr);
        CloseHandle(hFile);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

void pruneOldDumps(const std::filesystem::path &dir, int maxRetained) {
    if (dir.empty() || maxRetained < 1) return;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return;

    struct DumpEntry {
        std::filesystem::path path;
        std::filesystem::file_time_type mtime;
    };
    std::vector<DumpEntry> dumps;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const QString ext = QString::fromStdWString(entry.path().extension().wstring()).toLower();
        if (ext != QStringLiteral(".dmp")) continue;
        dumps.push_back({entry.path(), entry.last_write_time(ec)});
    }
    if (static_cast<int>(dumps.size()) <= maxRetained) return;
    std::sort(dumps.begin(), dumps.end(), [](const DumpEntry &a, const DumpEntry &b) {
        return a.mtime > b.mtime;
    });
    for (std::size_t i = static_cast<std::size_t>(maxRetained); i < dumps.size(); ++i) {
        std::filesystem::remove(dumps[i].path, ec);
    }
}

QString redactTextForBundle(const QString &input) {
    return redactSensitiveText(input);
}

bool isExcludedBundleFileName(const QString &lowerName) {
    static const QRegularExpression logName(QStringLiteral(R"(^ctstudio(?:\.\d+)?\.log(?:\.\d+)?$)"));
    return !logName.match(lowerName).hasMatch();
}

void writeU16(QByteArray &buf, quint16 v) {
    buf.append(static_cast<char>(v & 0xFF));
    buf.append(static_cast<char>((v >> 8) & 0xFF));
}

void writeU32(QByteArray &buf, quint32 v) {
    buf.append(static_cast<char>(v & 0xFF));
    buf.append(static_cast<char>((v >> 8) & 0xFF));
    buf.append(static_cast<char>((v >> 16) & 0xFF));
    buf.append(static_cast<char>((v >> 24) & 0xFF));
}

quint16 readU16(const uchar *p) {
    return static_cast<quint16>(p[0]) | (static_cast<quint16>(p[1]) << 8);
}

quint32 readU32(const uchar *p) {
    return static_cast<quint32>(p[0]) |
           (static_cast<quint32>(p[1]) << 8) |
           (static_cast<quint32>(p[2]) << 16) |
           (static_cast<quint32>(p[3]) << 24);
}

void currentDosDateTime(quint16 &dosTime, quint16 &dosDate) {
    const QDateTime now = QDateTime::currentDateTime();
    const QDate d = now.date();
    const QTime t = now.time();
    const int yr = std::clamp(d.year(), 1980, 2107) - 1980;
    dosDate = static_cast<quint16>((yr << 9) | (d.month() << 5) | d.day());
    dosTime = static_cast<quint16>((t.hour() << 11) | (t.minute() << 5) | (t.second() / 2));
}

bool deflateRawBytes(const QByteArray &raw, QByteArray *out, QString *error) {
    if (!out) return false;
    out->clear();
    if (raw.isEmpty()) return true;

    z_stream strm{};
    const int initRc = deflateInit2(
        &strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
    if (initRc != Z_OK) {
        if (error) *error = QStringLiteral("zlib deflateInit2 failed (%1)").arg(initRc);
        return false;
    }

    strm.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(raw.constData()));
    strm.avail_in = static_cast<uInt>(raw.size());

    std::array<char, 16384> chunk{};
    int rc = Z_OK;
    do {
        strm.next_out = reinterpret_cast<Bytef *>(chunk.data());
        strm.avail_out = static_cast<uInt>(chunk.size());
        rc = deflate(&strm, Z_FINISH);
        if (rc != Z_OK && rc != Z_STREAM_END) {
            deflateEnd(&strm);
            if (error) *error = QStringLiteral("zlib deflate failed (%1)").arg(rc);
            return false;
        }
        const int produced = static_cast<int>(chunk.size() - strm.avail_out);
        if (produced > 0) {
            out->append(chunk.data(), produced);
        }
    } while (rc != Z_STREAM_END);

    deflateEnd(&strm);
    return true;
}

bool inflateRawBytes(const char *src, quint32 compSize, quint32 uncompSize,
                     QByteArray *out, QString *error) {
    if (!out) return false;
    out->clear();
    if (uncompSize == 0) return true;

    z_stream strm{};
    const int initRc = inflateInit2(&strm, -MAX_WBITS);
    if (initRc != Z_OK) {
        if (error) *error = QStringLiteral("zlib inflateInit2 failed (%1)").arg(initRc);
        return false;
    }

    strm.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(src));
    strm.avail_in = compSize;
    out->resize(static_cast<int>(uncompSize));
    strm.next_out = reinterpret_cast<Bytef *>(out->data());
    strm.avail_out = uncompSize;

    const int rc = inflate(&strm, Z_FINISH);
    inflateEnd(&strm);
    if (rc != Z_STREAM_END || strm.total_out != uncompSize) {
        if (error) *error = QStringLiteral("zlib inflate failed (%1)").arg(rc);
        return false;
    }
    return true;
}

struct ZipEntry {
    QByteArray utf8Name;
    QByteArray rawData;
    bool compress = true;
};

bool writeZipArchive(const std::filesystem::path &outputPath,
                     const std::vector<ZipEntry> &entries,
                     QString *error) {
    std::error_code ec;
    if (!outputPath.parent_path().empty()) {
        std::filesystem::create_directories(outputPath.parent_path(), ec);
        if (ec) {
            if (error) {
                *error = QString::fromStdString(ec.message());
            }
            return false;
        }
    }

    quint16 dosTime = 0;
    quint16 dosDate = 0;
    currentDosDateTime(dosTime, dosDate);

    struct CentralRecord {
        QByteArray name;
        quint16 method = 8;
        quint32 crc = 0;
        quint32 compSize = 0;
        quint32 uncompSize = 0;
        quint32 localOffset = 0;
    };

    QByteArray archive;
    std::vector<CentralRecord> records;
    records.reserve(entries.size());

    for (const auto &e : entries) {
        QByteArray payload;
        quint16 method = 0;
        if (e.compress && !e.rawData.isEmpty()) {
            if (!deflateRawBytes(e.rawData, &payload, error)) {
                return false;
            }
            method = 8;
        } else {
            payload = e.rawData;
            method = 0;
        }

        const quint32 crc = static_cast<quint32>(crc32(
            0L,
            reinterpret_cast<const Bytef *>(e.rawData.constData()),
            static_cast<uInt>(e.rawData.size())));
        const quint32 uncompSize = static_cast<quint32>(e.rawData.size());
        const quint32 compSize = static_cast<quint32>(payload.size());
        const quint32 offset = static_cast<quint32>(archive.size());

        // Local file header (30 bytes + name)
        writeU32(archive, 0x04034B50u);
        writeU16(archive, 20);      // version needed
        writeU16(archive, 0x0800);  // UTF-8 filename flag
        writeU16(archive, method);
        writeU16(archive, dosTime);
        writeU16(archive, dosDate);
        writeU32(archive, crc);
        writeU32(archive, compSize);
        writeU32(archive, uncompSize);
        writeU16(archive, static_cast<quint16>(e.utf8Name.size()));
        writeU16(archive, 0);       // extra len
        archive.append(e.utf8Name);
        archive.append(payload);

        records.push_back({e.utf8Name, method, crc, compSize, uncompSize, offset});
    }

    const quint32 centralStart = static_cast<quint32>(archive.size());
    for (const auto &r : records) {
        writeU32(archive, 0x02014B50u);
        writeU16(archive, 20);      // version made by
        writeU16(archive, 20);      // version needed
        writeU16(archive, 0x0800);  // UTF-8 filename flag
        writeU16(archive, r.method);
        writeU16(archive, dosTime);
        writeU16(archive, dosDate);
        writeU32(archive, r.crc);
        writeU32(archive, r.compSize);
        writeU32(archive, r.uncompSize);
        writeU16(archive, static_cast<quint16>(r.name.size()));
        writeU16(archive, 0);       // extra len
        writeU16(archive, 0);       // comment len
        writeU16(archive, 0);       // disk number start
        writeU16(archive, 0);       // internal attrs
        writeU32(archive, 0);       // external attrs
        writeU32(archive, r.localOffset);
        archive.append(r.name);
    }
    const quint32 centralSize = static_cast<quint32>(archive.size()) - centralStart;

    // End of central directory (22 bytes)
    writeU32(archive, 0x06054B50u);
    writeU16(archive, 0);
    writeU16(archive, 0);
    writeU16(archive, static_cast<quint16>(records.size()));
    writeU16(archive, static_cast<quint16>(records.size()));
    writeU32(archive, centralSize);
    writeU32(archive, centralStart);
    writeU16(archive, 0);

    QSaveFile out(QString::fromStdWString(outputPath.wstring()));
    if (!out.open(QIODevice::WriteOnly)) {
        if (error) *error = out.errorString();
        return false;
    }
    if (out.write(archive) != archive.size() || !out.commit()) {
        if (error) *error = out.errorString();
        return false;
    }
    return true;
}

} // namespace

void installCrashHandler(const CrashConfig &config) {
    if (config.dumpDirectory.empty()) return;
    g_dumpDirectory = config.dumpDirectory;
    g_maxRetainedDumps = std::max(1, config.maxRetainedDumps);

    std::error_code ec;
    std::filesystem::create_directories(g_dumpDirectory, ec);
    pruneOldDumps(g_dumpDirectory, g_maxRetainedDumps);

#ifdef _WIN32
    const std::wstring wdir = g_dumpDirectory.wstring();
    wcsncpy_s(g_dumpDirWide, kMaxDumpPathChars, wdir.c_str(), _TRUNCATE);
    if (!g_handlerInstalled) {
        SetUnhandledExceptionFilter(ctUnhandledExceptionFilter);
        g_handlerInstalled = true;
    }
#else
    (void)config.appVersion;
#endif
}

std::filesystem::path crashDumpDirectory() {
    return g_dumpDirectory;
}

QStringList recentCrashDumps(const std::filesystem::path &dir, int maxCount) {
    QStringList names;
    if (dir.empty() || maxCount <= 0) return names;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return names;

    struct Item {
        QString fileName;
        std::filesystem::file_time_type mtime;
    };
    std::vector<Item> items;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const QString name = QString::fromStdWString(entry.path().filename().wstring());
        if (!name.toLower().endsWith(QStringLiteral(".dmp"))) continue;
        items.push_back({name, entry.last_write_time(ec)});
    }
    std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) {
        return a.mtime > b.mtime;
    });
    const int limit = std::min(maxCount, static_cast<int>(items.size()));
    for (int i = 0; i < limit; ++i) {
        names.append(items[static_cast<std::size_t>(i)].fileName);
    }
    return names;
}

DiagnosticBundleResult exportDiagnosticBundle(const DiagnosticBundleOptions &opts) {
    DiagnosticBundleResult result;
    if (opts.outputZipPath.empty()) {
        result.error = QStringLiteral("未指定诊断包输出路径");
        return result;
    }

    std::vector<ZipEntry> entries;

    // 1. system-info.json
    QJsonObject sysObj;
    sysObj.insert(QStringLiteral("exportedAtUtc"),
                  QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    sysObj.insert(QStringLiteral("appVersion"), opts.appVersion);
    sysObj.insert(QStringLiteral("qtVersion"), QString::fromLatin1(qVersion()));
    sysObj.insert(QStringLiteral("osPretty"), QSysInfo::prettyProductName());
    sysObj.insert(QStringLiteral("kernelType"), QSysInfo::kernelType());
    sysObj.insert(QStringLiteral("kernelVersion"), QSysInfo::kernelVersion());
    sysObj.insert(QStringLiteral("cpuArch"), QSysInfo::currentCpuArchitecture());
    sysObj.insert(QStringLiteral("buildAbi"), QSysInfo::buildAbi());
    sysObj.insert(QStringLiteral("cpuLogicalThreads"), QThread::idealThreadCount());
    if (!opts.extraSettingsSummary.isEmpty()) {
        sysObj.insert(QStringLiteral("settingsSummary"),
                      redactTextForBundle(opts.extraSettingsSummary));
    }
    if (!opts.systemStateJson.isEmpty()) {
        const QJsonDocument stateDoc = QJsonDocument::fromJson(
            redactTextForBundle(opts.systemStateJson).toUtf8());
        if (stateDoc.isObject()) {
            sysObj.insert(QStringLiteral("systemState"), stateDoc.object());
        } else {
            sysObj.insert(QStringLiteral("systemStateRaw"),
                          redactTextForBundle(opts.systemStateJson));
        }
    }
    const QByteArray sysBytes = redactTextForBundle(QString::fromUtf8(QJsonDocument(sysObj).toJson())).toUtf8();
    entries.push_back({QByteArrayLiteral("system-info.json"), sysBytes, true});
    result.includedEntries.append(QStringLiteral("system-info.json"));

    // 2. alarms-and-audit.json
    QByteArray auditBytes;
    if (opts.alarmAudit) {
        const QString extraJson = opts.systemStateJson.isEmpty()
                                      ? QStringLiteral("{}")
                                      : redactTextForBundle(opts.systemStateJson);
        const std::string rawJson = opts.alarmAudit->exportRedactedDiagnosticsJson(
            extraJson.toStdString());
        auditBytes = redactTextForBundle(
                         QString::fromUtf8(rawJson.data(), static_cast<int>(rawJson.size())))
                         .toUtf8();
    } else {
        auditBytes = QByteArrayLiteral("{\"alarms\":[],\"audit\":[],\"note\":\"runtime unavailable\"}\n");
    }
    entries.push_back({QByteArrayLiteral("alarms-and-audit.json"), auditBytes, true});
    result.includedEntries.append(QStringLiteral("alarms-and-audit.json"));

    // 3. logs/CTStudio.log*.txt (redacted; strictly exclude raw images & users.json)
    if (!opts.logDirectory.empty()) {
        const QDir logDir(QString::fromStdWString(opts.logDirectory.wstring()));
        if (logDir.exists()) {
            const QFileInfoList files = logDir.entryInfoList(
                {QStringLiteral("CTStudio*.log*")}, QDir::Files | QDir::NoSymLinks, QDir::Name);
            for (const QFileInfo &fi : files) {
                const QString lower = fi.fileName().toLower();
                if (isExcludedBundleFileName(lower)) continue;
                QFile f(fi.absoluteFilePath());
                if (!f.open(QIODevice::ReadOnly)) continue;
                const auto bytes = f.readAll();
                if (!bytes.isValidUtf8() || bytes.contains(char(0))) continue;
                const QString text = redactTextForBundle(QString::fromUtf8(bytes));
                const QString entryName = QStringLiteral("logs/") + fi.fileName() + QStringLiteral(".txt");
                entries.push_back({entryName.toUtf8(), text.toUtf8(), true});
                result.includedEntries.append(entryName);
            }
        }
    }

    // 4. crashes/manifest.json + up to 5 most recent .dmp files
    const std::filesystem::path dumpDir = opts.crashDumpDirectory.empty()
                                              ? g_dumpDirectory
                                              : opts.crashDumpDirectory;
    const QStringList recentDumps = recentCrashDumps(dumpDir, 5);
    QJsonArray dumpList;
    for (const QString &dumpName : recentDumps) {
        const std::filesystem::path p = dumpDir / dumpName.toStdWString();
        QFile df(QString::fromStdWString(p.wstring()));
        QJsonObject item;
        item.insert(QStringLiteral("fileName"), dumpName);
        item.insert(QStringLiteral("bytes"), static_cast<qint64>(df.size()));
        dumpList.append(item);
        if (df.open(QIODevice::ReadOnly)) {
            const QString entryName = QStringLiteral("crashes/") + dumpName;
            entries.push_back({entryName.toUtf8(), df.readAll(), true});
            result.includedEntries.append(entryName);
        }
    }
    QJsonObject crashManifest;
    crashManifest.insert(QStringLiteral("retainedDumpCount"), recentDumps.size());
    crashManifest.insert(QStringLiteral("dumps"), dumpList);
    entries.push_back({
        QByteArrayLiteral("crashes/manifest.json"),
        QJsonDocument(crashManifest).toJson(QJsonDocument::Indented),
        true
    });
    result.includedEntries.append(QStringLiteral("crashes/manifest.json"));

    // 5. Registered DiagnosticRegistry providers + caller extraAttachments
    QSet<QString> usedEntries;
    for (const QString &name : result.includedEntries) {
        usedEntries.insert(name.toLower());
    }
    QStringList warnings;
    std::vector<DiagnosticAttachment> attachments;
    if (opts.includeRegisteredProviders) {
        auto fromRegistry = DiagnosticRegistry::instance().collectAll(&warnings);
        for (auto &att : fromRegistry) {
            attachments.push_back(std::move(att));
        }
    }
    for (const auto &att : opts.extraAttachments) {
        attachments.push_back(att);
    }
    for (const auto &att : attachments) {
        const QString safeName = sanitizeDiagnosticEntryName(att.entryName);
        if (safeName.isEmpty() || !att.textRedaction || !att.content.isValidUtf8() ||
            att.content.contains(char(0)) || redactTextForBundle(safeName) != safeName) {
            const auto base = sanitizeDiagnosticEntryName(QFileInfo(att.entryName).fileName());
            warnings.append(QStringLiteral("rejected unsafe or forbidden diagnostic entry: %1")
                                .arg(redactTextForBundle(base)));
            continue;
        }
        const QString lowerKey = safeName.toLower();
        if (usedEntries.contains(lowerKey) || lowerKey == QStringLiteral("diagnostics-warnings.json")) {
            warnings.append(QStringLiteral("skipped duplicate diagnostic entry"));
            continue;
        }
        const auto payload = redactTextForBundle(QString::fromUtf8(att.content)).toUtf8();
        if (lowerKey.endsWith(QStringLiteral(".json")) &&
            (QJsonDocument::fromJson(att.content).isNull() || QJsonDocument::fromJson(payload).isNull())) {
            warnings.append(QStringLiteral("rejected invalid diagnostic JSON"));
            continue;
        }
        usedEntries.insert(lowerKey);
        entries.push_back({safeName.toUtf8(), payload, true});
        result.includedEntries.append(safeName);
    }
    if (!warnings.isEmpty()) {
        QJsonObject warnObj;
        QJsonArray warnArr;
        for (const QString &w : warnings) {
            warnArr.append(redactTextForBundle(w));
        }
        warnObj.insert(QStringLiteral("warnings"), warnArr);
        entries.push_back({
            QByteArrayLiteral("diagnostics-warnings.json"),
            QJsonDocument(warnObj).toJson(QJsonDocument::Indented),
            true
        });
        result.includedEntries.append(QStringLiteral("diagnostics-warnings.json"));
    }

    QString zipErr;
    if (!writeZipArchive(opts.outputZipPath, entries, &zipErr)) {
        result.error = zipErr;
        return result;
    }

    result.ok = true;
    return result;
}

bool inspectZipArchive(const std::filesystem::path &zipPath,
                       QStringList *entryNames,
                       const QString &extractEntry,
                       QByteArray *extractedBytes,
                       QString *error) {
    if (entryNames) entryNames->clear();
    if (extractedBytes) extractedBytes->clear();

    QFile file(QString::fromStdWString(zipPath.wstring()));
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) *error = file.errorString();
        return false;
    }
    const QByteArray data = file.readAll();
    const auto *bytes = reinterpret_cast<const uchar *>(data.constData());
    const int size = data.size();
    if (size < 22) {
        if (error) *error = QStringLiteral("Archive too small");
        return false;
    }

    int eocdPos = -1;
    for (int i = size - 22; i >= std::max(0, size - 65557); --i) {
        if (readU32(bytes + i) == 0x06054B50u) {
            eocdPos = i;
            break;
        }
    }
    if (eocdPos < 0) {
        if (error) *error = QStringLiteral("Missing ZIP End of Central Directory");
        return false;
    }

    const quint16 entryCount = readU16(bytes + eocdPos + 10);
    const quint32 cdOffset = readU32(bytes + eocdPos + 16);
    if (cdOffset >= static_cast<quint32>(size)) {
        if (error) *error = QStringLiteral("Invalid central directory offset");
        return false;
    }

    quint32 pos = cdOffset;
    bool foundTarget = extractEntry.isEmpty();
    for (quint16 idx = 0; idx < entryCount; ++idx) {
        if (pos + 46 > static_cast<quint32>(size) || readU32(bytes + pos) != 0x02014B50u) {
            if (error) *error = QStringLiteral("Corrupt central directory record");
            return false;
        }
        const quint16 method = readU16(bytes + pos + 10);
        const quint32 expectedCrc = readU32(bytes + pos + 16);
        const quint32 compSize = readU32(bytes + pos + 20);
        const quint32 uncompSize = readU32(bytes + pos + 24);
        const quint16 nameLen = readU16(bytes + pos + 28);
        const quint16 extraLen = readU16(bytes + pos + 30);
        const quint16 commentLen = readU16(bytes + pos + 32);
        const quint32 localOffset = readU32(bytes + pos + 42);
        if (pos + 46 + nameLen + extraLen + commentLen > static_cast<quint32>(size)) {
            if (error) *error = QStringLiteral("Truncated central directory entry");
            return false;
        }
        const QString name = QString::fromUtf8(
            data.constData() + pos + 46, static_cast<int>(nameLen));
        if (entryNames) entryNames->append(name);

        if (!extractEntry.isEmpty() && name == extractEntry && extractedBytes) {
            if (localOffset + 30 > static_cast<quint32>(size) ||
                readU32(bytes + localOffset) != 0x04034B50u) {
                if (error) *error = QStringLiteral("Corrupt local file header");
                return false;
            }
            const quint16 lNameLen = readU16(bytes + localOffset + 26);
            const quint16 lExtraLen = readU16(bytes + localOffset + 28);
            const quint32 payloadPos = localOffset + 30 + lNameLen + lExtraLen;
            if (payloadPos + compSize > static_cast<quint32>(size)) {
                if (error) *error = QStringLiteral("Truncated entry payload");
                return false;
            }
            if (method == 0) {
                *extractedBytes = QByteArray(data.constData() + payloadPos, static_cast<int>(compSize));
            } else if (method == 8) {
                if (!inflateRawBytes(data.constData() + payloadPos, compSize, uncompSize,
                                     extractedBytes, error)) {
                    return false;
                }
            } else {
                if (error) *error = QStringLiteral("Unsupported compression method %1").arg(method);
                return false;
            }
            const quint32 actualCrc = static_cast<quint32>(crc32(
                0L,
                reinterpret_cast<const Bytef *>(extractedBytes->constData()),
                static_cast<uInt>(extractedBytes->size())));
            if (actualCrc != expectedCrc) {
                if (error) *error = QStringLiteral("CRC32 mismatch for %1").arg(name);
                return false;
            }
            foundTarget = true;
        }
        pos += 46 + nameLen + extraLen + commentLen;
    }

    if (!foundTarget) {
        if (error) *error = QStringLiteral("Entry not found: %1").arg(extractEntry);
        return false;
    }
    return true;
}

} // namespace ct::diag
