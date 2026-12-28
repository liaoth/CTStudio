#include "processing/helical/HelicalRawIO.h"

#include <QCollator>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <QtEndian>

#include <algorithm>
#include <cstring>

namespace ct::helical {

bool isKnownRawProjectionExtension(const QString &fileNameLower) {
    static const QStringList kExts = {
        QStringLiteral(".raw"),  QStringLiteral(".bin"),  QStringLiteral(".img"),
        QStringLiteral(".dat"),  QStringLiteral(".proj"), QStringLiteral(".his"),
    };
    for (const QString &ext : kExts) {
        if (fileNameLower.endsWith(ext)) return true;
    }
    return false;
}

bool isIgnoredProjectionAuxFile(const QString &fileNameLower) {
    if (fileNameLower.startsWith(QStringLiteral("slice_")) || fileNameLower.startsWith(QLatin1Char('.'))) {
        return true;
    }
    static const QRegularExpression kCalibRe(
        QStringLiteral(R"((^|[_\-\s.])(dark|flat|air|gain)([_\-\s.]|$))"),
        QRegularExpression::CaseInsensitiveOption);
    if (kCalibRe.match(fileNameLower).hasMatch()) return true;

    static const QStringList kIgnoredExts = {
        QStringLiteral(".json"),   QStringLiteral(".ini"),   QStringLiteral(".txt"),
        QStringLiteral(".csv"),    QStringLiteral(".log"),   QStringLiteral(".tsk"),
        QStringLiteral(".xml"),    QStringLiteral(".yaml"),  QStringLiteral(".yml"),
        QStringLiteral(".md"),     QStringLiteral(".pdf"),   QStringLiteral(".png"),
        QStringLiteral(".jpg"),    QStringLiteral(".jpeg"),  QStringLiteral(".bmp"),
        QStringLiteral(".db"),     QStringLiteral(".sqlite"),QStringLiteral(".zip"),
        QStringLiteral(".7z"),     QStringLiteral(".rar"),   QStringLiteral(".exe"),
        QStringLiteral(".dll"),    QStringLiteral(".bat"),   QStringLiteral(".ps1"),
        QStringLiteral(".py"),     QStringLiteral(".cfg"),   QStringLiteral(".conf"),
        QStringLiteral(".html"),   QStringLiteral(".htm"),
    };
    for (const QString &ext : kIgnoredExts) {
        if (fileNameLower.endsWith(ext)) return true;
    }
    return false;
}

QStringList discoverRawFrameFiles(const QString &dirPath, bool forceRawBinary) {
    QDir dir(dirPath);
    if (!dir.exists()) return {};

    const QFileInfoList infos = dir.entryInfoList(QDir::Files | QDir::Readable, QDir::NoSort);
    struct Candidate {
        QString path;
        qint64 size = 0;
    };
    std::vector<Candidate> cands;
    cands.reserve(static_cast<std::size_t>(infos.size()));

    for (const QFileInfo &fi : infos) {
        const QString lower = fi.fileName().toLower();
        if (isIgnoredProjectionAuxFile(lower)) continue;
        if (fi.size() <= 0) continue;
        if (!forceRawBinary && !isKnownRawProjectionExtension(lower)) continue;
        cands.push_back({fi.absoluteFilePath(), fi.size()});
    }
    if (cands.empty()) return {};

    // When forceRawBinary is enabled in a folder with mixed auxiliary binary files, select the
    // dominant file-size bucket so all discovered frames have identical byte length.
    if (forceRawBinary && cands.size() >= 2) {
        QHash<qint64, int> sizeCounts;
        qint64 bestSize = cands.front().size;
        int bestCount = 0;
        for (const auto &c : cands) {
            const int cnt = ++sizeCounts[c.size];
            if (cnt > bestCount || (cnt == bestCount && c.size > bestSize)) {
                bestCount = cnt;
                bestSize = c.size;
            }
        }
        if (bestCount >= 2 && bestCount < static_cast<int>(cands.size())) {
            cands.erase(std::remove_if(cands.begin(), cands.end(),
                                       [bestSize](const Candidate &c) { return c.size != bestSize; }),
                        cands.end());
        }
    }

    QStringList paths;
    paths.reserve(static_cast<int>(cands.size()));
    for (const auto &c : cands) paths.push_back(c.path);

    QCollator coll;
    coll.setNumericMode(true);
    std::sort(paths.begin(), paths.end(), [&](const QString &a, const QString &b) {
        return coll.compare(a, b) < 0;
    });
    return paths;
}

bool validateRawFrameFileSize(const QString &path,
                              int detRows,
                              int detCols,
                              int headerBytes,
                              RawProjectionPixelType pixelType,
                              qint64 *actualSizeOut,
                              qint64 *expectedBytesOut,
                              QString *messageOut) {
    const QFileInfo fi(path);
    const qint64 actual = fi.exists() ? fi.size() : -1;
    if (actualSizeOut) *actualSizeOut = actual;
    if (detRows <= 0 || detCols <= 0 || headerBytes < 0) {
        if (expectedBytesOut) *expectedBytesOut = 0;
        if (messageOut) *messageOut = QStringLiteral("Invalid RAW geometry or header offset");
        return false;
    }
    const qint64 bpp = static_cast<qint64>(rawPixelByteSize(pixelType));
    const qint64 expected = static_cast<qint64>(headerBytes) +
                            static_cast<qint64>(detRows) * static_cast<qint64>(detCols) * bpp;
    if (expectedBytesOut) *expectedBytesOut = expected;
    if (actual < 0) {
        if (messageOut) *messageOut = QStringLiteral("RAW file not found: %1").arg(path);
        return false;
    }
    if (actual < expected) {
        if (messageOut) {
            *messageOut = QStringLiteral("RAW size mismatch: file=%1 B < expected=%2 B (hdr %3 B + %4x%5 %6)")
                              .arg(actual).arg(expected).arg(headerBytes)
                              .arg(detCols).arg(detRows).arg(rawPixelTypeName(pixelType));
        }
        return false;
    }
    if (messageOut) {
        if (actual == expected) {
            *messageOut = QStringLiteral("RAW OK: %1 B exact (%2x%3 %4 + %5 B hdr)")
                              .arg(actual).arg(detCols).arg(detRows)
                              .arg(rawPixelTypeName(pixelType)).arg(headerBytes);
        } else {
            *messageOut = QStringLiteral("RAW OK (+%1 trailing B): file=%2 B vs %3 B (%4x%5 %6 + %7 B hdr)")
                              .arg(actual - expected).arg(actual).arg(expected)
                              .arg(detCols).arg(detRows).arg(rawPixelTypeName(pixelType)).arg(headerBytes);
        }
    }
    return true;
}

namespace {

bool decodeRawPayloadFloat32(const std::uint8_t *src,
                             std::size_t count,
                             RawProjectionPixelType pixelType,
                             bool bigEndian,
                             std::vector<float> *outPixels) {
    outPixels->resize(count);
    if (pixelType == RawProjectionPixelType::Float32) {
        std::memcpy(outPixels->data(), src, count * sizeof(float));
        if (bigEndian) {
            for (float &v : *outPixels) {
                std::uint32_t u = 0;
                std::memcpy(&u, &v, 4);
                u = qFromBigEndian<quint32>(u);
                std::memcpy(&v, &u, 4);
            }
        }
        return true;
    }
    float *dst = outPixels->data();
    switch (pixelType) {
        case RawProjectionPixelType::UInt8:
            for (std::size_t i = 0; i < count; ++i) dst[i] = static_cast<float>(src[i]);
            return true;
        case RawProjectionPixelType::UInt16:
            for (std::size_t i = 0; i < count; ++i) {
                const quint16 v = bigEndian ? qFromBigEndian<quint16>(src + i * 2)
                                            : qFromLittleEndian<quint16>(src + i * 2);
                dst[i] = static_cast<float>(v);
            }
            return true;
        case RawProjectionPixelType::Int16:
            for (std::size_t i = 0; i < count; ++i) {
                const qint16 v = bigEndian ? qFromBigEndian<qint16>(src + i * 2)
                                           : qFromLittleEndian<qint16>(src + i * 2);
                dst[i] = static_cast<float>(v);
            }
            return true;
        case RawProjectionPixelType::UInt32:
            for (std::size_t i = 0; i < count; ++i) {
                const quint32 v = bigEndian ? qFromBigEndian<quint32>(src + i * 4)
                                            : qFromLittleEndian<quint32>(src + i * 4);
                dst[i] = static_cast<float>(v);
            }
            return true;
        case RawProjectionPixelType::Int32:
            for (std::size_t i = 0; i < count; ++i) {
                const qint32 v = bigEndian ? qFromBigEndian<qint32>(src + i * 4)
                                           : qFromLittleEndian<qint32>(src + i * 4);
                dst[i] = static_cast<float>(v);
            }
            return true;
        case RawProjectionPixelType::Float32:
            return true;
    }
    return false;
}

} // namespace

bool readRawProjectionFrameFloat32(const QString &path,
                                   int detRows,
                                   int detCols,
                                   int headerBytes,
                                   RawProjectionPixelType pixelType,
                                   bool bigEndian,
                                   std::vector<float> *outPixels,
                                   QString *error,
                                   const CommittedSliceRecord *expectedRecord) {
    if (!outPixels || detRows <= 0 || detCols <= 0 || headerBytes < 0) {
        if (error) *error = QStringLiteral("Invalid RAW read parameters");
        return false;
    }
    const std::size_t count = static_cast<std::size_t>(detRows) * static_cast<std::size_t>(detCols);
    const std::size_t bpp = static_cast<std::size_t>(rawPixelByteSize(pixelType));
    const qint64 needBytes = static_cast<qint64>(count * bpp);

    if (expectedRecord) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) {
            if (error) *error = QStringLiteral("Failed to open RAW file %1").arg(path);
            return false;
        }
        const QByteArray bytes = f.readAll();
        const QString actualSha = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        if (bytes.size() != expectedRecord->byteSize || actualSha != expectedRecord->sha256) {
            if (error) {
                *error = QStringLiteral("Input projection changed during reconstruction: %1 (size %2 vs %3)")
                             .arg(path).arg(bytes.size()).arg(expectedRecord->byteSize);
            }
            return false;
        }
        if (static_cast<qint64>(bytes.size()) < static_cast<qint64>(headerBytes) + needBytes) {
            if (error) *error = QStringLiteral("Truncated RAW payload in %1").arg(path);
            return false;
        }
        const auto *src = reinterpret_cast<const std::uint8_t *>(bytes.constData()) + headerBytes;
        return decodeRawPayloadFloat32(src, count, pixelType, bigEndian, outPixels);
    }

    QString sizeErr;
    if (!validateRawFrameFileSize(path, detRows, detCols, headerBytes, pixelType, nullptr, nullptr, &sizeErr)) {
        if (error) *error = sizeErr;
        return false;
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Failed to open RAW file %1").arg(path);
        return false;
    }
    if (!f.seek(static_cast<qint64>(headerBytes))) {
        if (error) *error = QStringLiteral("Failed to seek to header offset %1 in %2").arg(headerBytes).arg(path);
        return false;
    }
    std::vector<std::uint8_t> rawBuf(count * bpp);
    if (f.read(reinterpret_cast<char *>(rawBuf.data()), needBytes) != needBytes) {
        if (error) *error = QStringLiteral("Truncated RAW payload in %1").arg(path);
        return false;
    }
    return decodeRawPayloadFloat32(rawBuf.data(), count, pixelType, bigEndian, outPixels);
}

} // namespace ct::helical
