#include "io/CtImageCodecInternal.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QtEndian>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <vector>

namespace ct::io {
namespace {

void applyCtStudioTiffDescription(const QByteArray &descBytes, LoadedCtImage *out) {
    if (!out || descBytes.isEmpty()) return;
    const int nul = descBytes.indexOf('\0');
    const QByteArray clean = (nul >= 0) ? descBytes.left(nul) : descBytes;
    QJsonParseError jerr{};
    const QJsonDocument doc = QJsonDocument::fromJson(clean, &jerr);
    if (jerr.error != QJsonParseError::NoError || !doc.isObject()) return;
    const QJsonObject meta = doc.object();
    if (!meta.contains(QStringLiteral("ctstudio"))) return;
    if (meta.contains(QStringLiteral("validBits"))) {
        out->validBits = std::clamp(meta.value(QStringLiteral("validBits")).toInt(out->validBits), 8, 16);
    }
    if (meta.contains(QStringLiteral("pixelSpacingMm"))) {
        const double sp = meta.value(QStringLiteral("pixelSpacingMm")).toDouble(0.0);
        if (sp > 0.0) out->pixelSpacingMm = sp;
    }
    if (meta.contains(QStringLiteral("windowWidth")) &&
        meta.value(QStringLiteral("windowWidth")).toDouble() > 0.0) {
        out->hasWindowPreset = true;
        out->windowCenter = meta.value(QStringLiteral("windowCenter")).toDouble();
        out->windowWidth = meta.value(QStringLiteral("windowWidth")).toDouble();
    }
    if (meta.contains(QStringLiteral("gamma")) || meta.contains(QStringLiteral("invert"))) {
        out->hasGammaInvert = true;
        out->gamma = std::clamp(meta.value(QStringLiteral("gamma")).toDouble(1.0), 0.05, 10.0);
        out->invert = meta.value(QStringLiteral("invert")).toBool(false);
    }
    out->metadata = meta;
}

QImage applyTiffOrientation(const QImage &src, int orientation) {
    if (src.isNull() || orientation <= 1 || orientation > 8) return src;
    const int w = src.width();
    const int h = src.height();
    const bool swapDims = (orientation >= 5 && orientation <= 8);
    const int dstW = swapDims ? h : w;
    const int dstH = swapDims ? w : h;
    QImage dst(dstW, dstH, src.format());
    if (dst.isNull()) return src;

    auto mapCoord = [w, h, orientation](int sx, int sy, int &dx, int &dy) {
        switch (orientation) {
        case 2: dx = w - 1 - sx; dy = sy; break;           // Mirror horizontal
        case 3: dx = w - 1 - sx; dy = h - 1 - sy; break;   // Rotate 180
        case 4: dx = sx; dy = h - 1 - sy; break;           // Mirror vertical
        case 5: dx = sy; dy = sx; break;                   // Transpose
        case 6: dx = h - 1 - sy; dy = sx; break;           // Rotate 90 CW
        case 7: dx = h - 1 - sy; dy = w - 1 - sx; break;   // Transverse
        case 8: dx = sy; dy = w - 1 - sx; break;           // Rotate 270 CW
        default: dx = sx; dy = sy; break;
        }
    };

    if (src.format() == QImage::Format_Grayscale16) {
        for (int sy = 0; sy < h; ++sy) {
            const auto *srow = reinterpret_cast<const quint16 *>(src.constScanLine(sy));
            for (int sx = 0; sx < w; ++sx) {
                int dx = 0, dy = 0;
                mapCoord(sx, sy, dx, dy);
                reinterpret_cast<quint16 *>(dst.scanLine(dy))[dx] = srow[sx];
            }
        }
        return dst;
    }
    if (src.format() == QImage::Format_Grayscale8) {
        for (int sy = 0; sy < h; ++sy) {
            const auto *srow = src.constScanLine(sy);
            for (int sx = 0; sx < w; ++sx) {
                int dx = 0, dy = 0;
                mapCoord(sx, sy, dx, dy);
                dst.scanLine(dy)[dx] = srow[sx];
            }
        }
        return dst;
    }
    return src;
}

} // namespace

namespace detail {

TiffLoadStatus tryLoadBaselineOrFloatTiff(const QString &path, LoadedCtImage *out,
                                          QString *error, bool metadataOnly,
                                          const QByteArray *prefetchedBytes) {
    QByteArray ownedBytes;
    const QByteArray *bytesPtr = prefetchedBytes;
    if (!bytesPtr || bytesPtr->isEmpty()) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return TiffLoadStatus::UnsupportedFallback;
        ownedBytes = f.readAll();
        bytesPtr = &ownedBytes;
    }
    const QByteArray &bytes = *bytesPtr;
    if (bytes.size() < 8) {
        if (error) *error = QStringLiteral("TIFF 文件过小或已截断");
        return TiffLoadStatus::Corrupt;
    }
    const auto *d = reinterpret_cast<const std::uint8_t *>(bytes.constData());
    const std::size_t sz = static_cast<std::size_t>(bytes.size());

    bool bigEndian = false;
    if (d[0] == 'I' && d[1] == 'I') bigEndian = false;
    else if (d[0] == 'M' && d[1] == 'M') bigEndian = true;
    else return TiffLoadStatus::UnsupportedFallback;

    const std::uint16_t magic = readU16(d + 2, bigEndian);
    if (magic == 43u) {
        // BigTIFF — delegate to Qt/external reader
        return TiffLoadStatus::UnsupportedFallback;
    }
    if (magic != 42u) {
        if (error) *error = QStringLiteral("无效的 TIFF 魔数");
        return TiffLoadStatus::Corrupt;
    }

    const std::uint64_t ifdOffset = readU32(d + 4, bigEndian);
    if (!sliceFits(ifdOffset, 2u, sz)) {
        if (error) *error = QStringLiteral("TIFF IFD 偏移越界或文件截断");
        return TiffLoadStatus::Corrupt;
    }
    const std::uint16_t numEntries = readU16(d + ifdOffset, bigEndian);
    const std::uint64_t entriesStart = ifdOffset + 2u;
    const std::uint64_t entriesBytes = static_cast<std::uint64_t>(numEntries) * 12u;
    if (!sliceFits(entriesStart, entriesBytes, sz)) {
        if (error) *error = QStringLiteral("TIFF IFD 目录项超出文件范围");
        return TiffLoadStatus::Corrupt;
    }

    int width = 0, height = 0, bps = 0, compression = 1, sampleFormat = 1, samplesPerPixel = 1;
    int photometric = -1; // 0 = WhiteIsZero, 1 = BlackIsZero
    int orientation = 1;  // 1..8 per TIFF/EXIF spec
    bool hasTiles = false;
    std::vector<std::uint32_t> stripOffsets, stripCounts;
    double xRes = 0.0;
    int resUnit = 0;
    QByteArray imageDescription;
    bool corruptTag = false;
    QString corruptReason;

    auto markCorrupt = [&](const QString &msg) {
        if (!corruptTag) {
            corruptTag = true;
            corruptReason = msg;
        }
    };

    auto readValueArray = [&](std::uint16_t type, std::uint32_t count,
                              const std::uint8_t *valField) -> std::vector<std::uint32_t> {
        std::vector<std::uint32_t> res;
        if (count == 0) return res;
        std::uint64_t unitSz = 0;
        if (type == 1 || type == 2 || type == 6 || type == 7) unitSz = 1;
        else if (type == 3 || type == 8) unitSz = 2;
        else if (type == 4 || type == 9) unitSz = 4;
        else return res;

        const std::uint64_t totalBytes = static_cast<std::uint64_t>(count) * unitSz;
        if (totalBytes > sz && totalBytes > 4u) {
            markCorrupt(QStringLiteral("TIFF 标签数组长度超出文件范围"));
            return res;
        }
        const std::uint8_t *src = valField;
        if (totalBytes > 4u) {
            const std::uint64_t off = readU32(valField, bigEndian);
            if (!sliceFits(off, totalBytes, sz)) {
                markCorrupt(QStringLiteral("TIFF 标签数据偏移越界"));
                return res;
            }
            src = d + off;
        }
        res.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            if (unitSz == 2) res.push_back(readU16(src + static_cast<std::size_t>(i) * 2u, bigEndian));
            else if (unitSz == 4) res.push_back(readU32(src + static_cast<std::size_t>(i) * 4u, bigEndian));
            else res.push_back(src[i]);
        }
        return res;
    };

    std::uint64_t entryPos = entriesStart;
    for (std::uint16_t i = 0; i < numEntries; ++i, entryPos += 12u) {
        const std::uint16_t tag = readU16(d + entryPos, bigEndian);
        const std::uint16_t type = readU16(d + entryPos + 2u, bigEndian);
        const std::uint32_t count = readU32(d + entryPos + 4u, bigEndian);
        const std::uint8_t *vf = d + entryPos + 8u;

        if (tag == 256) { auto v = readValueArray(type, count, vf); if (!v.empty()) width = static_cast<int>(v[0]); }
        else if (tag == 257) { auto v = readValueArray(type, count, vf); if (!v.empty()) height = static_cast<int>(v[0]); }
        else if (tag == 258) { auto v = readValueArray(type, count, vf); if (!v.empty()) bps = static_cast<int>(v[0]); }
        else if (tag == 259) { auto v = readValueArray(type, count, vf); if (!v.empty()) compression = static_cast<int>(v[0]); }
        else if (tag == 262) { auto v = readValueArray(type, count, vf); if (!v.empty()) photometric = static_cast<int>(v[0]); }
        else if (tag == 270 && type == 2 && count > 0) {
            if (count <= 4u) {
                imageDescription = QByteArray(reinterpret_cast<const char *>(vf), static_cast<qsizetype>(count));
            } else {
                const std::uint64_t off = readU32(vf, bigEndian);
                if (!sliceFits(off, static_cast<std::uint64_t>(count), sz)) {
                    markCorrupt(QStringLiteral("TIFF ImageDescription 偏移越界"));
                } else {
                    imageDescription = QByteArray(reinterpret_cast<const char *>(d + off), static_cast<qsizetype>(count));
                }
            }
        }
        else if (tag == 273) { stripOffsets = readValueArray(type, count, vf); }
        else if (tag == 274) { auto v = readValueArray(type, count, vf); if (!v.empty()) orientation = static_cast<int>(v[0]); }
        else if (tag == 277) { auto v = readValueArray(type, count, vf); if (!v.empty()) samplesPerPixel = static_cast<int>(v[0]); }
        else if (tag == 279) { stripCounts = readValueArray(type, count, vf); }
        else if (tag == 282 && type == 5 && count >= 1u) {
            const std::uint64_t off = readU32(vf, bigEndian);
            if (!sliceFits(off, 8u, sz)) {
                markCorrupt(QStringLiteral("TIFF XResolution 偏移越界"));
            } else {
                const std::uint32_t num = readU32(d + off, bigEndian);
                const std::uint32_t den = readU32(d + off + 4u, bigEndian);
                if (den > 0) xRes = static_cast<double>(num) / static_cast<double>(den);
            }
        } else if (tag == 283 && type == 5 && count >= 1u) {
            const std::uint64_t off = readU32(vf, bigEndian);
            if (!sliceFits(off, 8u, sz)) {
                markCorrupt(QStringLiteral("TIFF YResolution 偏移越界"));
            }
        } else if (tag == 296) { auto v = readValueArray(type, count, vf); if (!v.empty()) resUnit = static_cast<int>(v[0]); }
        else if (tag == 322 || tag == 323 || tag == 324 || tag == 325) { hasTiles = true; }
        else if (tag == 339) { auto v = readValueArray(type, count, vf); if (!v.empty()) sampleFormat = static_cast<int>(v[0]); }
    }

    if (corruptTag) {
        if (error) *error = corruptReason;
        return TiffLoadStatus::Corrupt;
    }

    auto applyMeta = [&]() {
        if (xRes > 1e-6) {
            if (resUnit == 3) out->pixelSpacingMm = 10.0 / xRes;      // px/cm -> mm/px
            else if (resUnit == 2) out->pixelSpacingMm = 25.4 / xRes; // px/inch -> mm/px
        }
        applyCtStudioTiffDescription(imageDescription, out);
    };

    if (metadataOnly) {
        applyMeta();
        return TiffLoadStatus::Loaded;
    }

    // Unsupported-for-fast-path (compressed, multi-channel RGB, tiled, palette, etc.) -> delegate to Qt
    if (hasTiles || samplesPerPixel != 1 || compression != 1) {
        return TiffLoadStatus::UnsupportedFallback;
    }
    if (photometric != -1 && photometric != 0 && photometric != 1) {
        return TiffLoadStatus::UnsupportedFallback;
    }
    if (orientation < 1 || orientation > 8) {
        return TiffLoadStatus::UnsupportedFallback;
    }
    if (width <= 0 || height <= 0 || width > 65536 || height > 65536 || stripOffsets.empty()) {
        if (error) *error = QStringLiteral("TIFF 图像尺寸或条带偏移无效");
        return TiffLoadStatus::Corrupt;
    }
    if (!stripCounts.empty() && stripCounts.size() != stripOffsets.size()) {
        if (error) *error = QStringLiteral("TIFF 条带偏移与长度数量不匹配");
        return TiffLoadStatus::Corrupt;
    }

    const bool whiteIsZero = (photometric == 0);
    std::uint64_t pixelCount = 0;
    if (!checkedMulU64(static_cast<std::uint64_t>(width), static_cast<std::uint64_t>(height),
                       &pixelCount) ||
        pixelCount == 0 || pixelCount > kMaxSingleFramePixels) {
        if (error) *error = QStringLiteral("TIFF 单帧像素数超出安全上限（256M 像素）");
        return TiffLoadStatus::Corrupt;
    }

    const bool supportedFastPath =
        (sampleFormat == 3 && bps == 32) ||
        (sampleFormat == 1 && (bps == 16 || bps == 8));
    if (!supportedFastPath) {
        return TiffLoadStatus::UnsupportedFallback;
    }

    // Validate strip offsets, bounds, and total pixel byte coverage BEFORE allocating
    // QImage or std::vector<double> to defeat tiny-file multi-GiB preallocation bombs (P1-14).
    const std::uint64_t bytesPerSample = static_cast<std::uint64_t>(bps / 8);
    std::uint64_t requiredBytes = 0;
    if (!checkedMulU64(pixelCount, bytesPerSample, &requiredBytes)) {
        if (error) *error = QStringLiteral("TIFF 像素字节数溢出");
        return TiffLoadStatus::Corrupt;
    }
    std::uint64_t availableBytes = 0;
    for (std::size_t s = 0; s < stripOffsets.size(); ++s) {
        const std::uint64_t off = stripOffsets[s];
        if (off > static_cast<std::uint64_t>(sz)) {
            if (error) *error = QStringLiteral("TIFF 条带偏移越界");
            return TiffLoadStatus::Corrupt;
        }
        const std::uint64_t len = (s < stripCounts.size())
                                      ? static_cast<std::uint64_t>(stripCounts[s])
                                      : (static_cast<std::uint64_t>(sz) - off);
        if (!sliceFits(off, len, static_cast<std::uint64_t>(sz))) {
            if (error) *error = QStringLiteral("TIFF 数据条带截断");
            return TiffLoadStatus::Corrupt;
        }
        const std::uint64_t usable = (len / bytesPerSample) * bytesPerSample;
        if (!checkedAddU64(availableBytes, usable, &availableBytes)) {
            availableBytes = requiredBytes;
            break;
        }
    }
    if (availableBytes < requiredBytes) {
        if (error) *error = QStringLiteral("TIFF 像素数据不完整（条带总有效字节数不足）");
        return TiffLoadStatus::Corrupt;
    }

    if (sampleFormat == 3 && bps == 32) {
        std::vector<double> vals;
        vals.reserve(static_cast<std::size_t>(pixelCount));
        for (std::size_t s = 0; s < stripOffsets.size(); ++s) {
            const std::uint64_t off = stripOffsets[s];
            if (off > sz) {
                if (error) *error = QStringLiteral("32-bit Float TIFF 条带偏移越界");
                return TiffLoadStatus::Corrupt;
            }
            const std::uint64_t len = (s < stripCounts.size())
                                          ? static_cast<std::uint64_t>(stripCounts[s])
                                          : (static_cast<std::uint64_t>(sz) - off);
            if (!sliceFits(off, len, sz)) {
                if (error) *error = QStringLiteral("32-bit Float TIFF 数据条带截断");
                return TiffLoadStatus::Corrupt;
            }
            for (std::uint64_t p = 0; p + 4u <= len && vals.size() < pixelCount; p += 4u) {
                const double v = static_cast<double>(readF32(d + off + p, bigEndian));
                vals.push_back(whiteIsZero ? -v : v);
            }
        }
        if (vals.size() < pixelCount) {
            if (error) *error = QStringLiteral("32-bit Float TIFF 像素数据不完整");
            return TiffLoadStatus::Corrupt;
        }
        if (orientation == 1) {
            QByteArray planeBytes(qsizetype(pixelCount) * 4, Qt::Uninitialized);
            for (qsizetype i = 0; i < qsizetype(pixelCount); ++i)
                qToLittleEndian(std::bit_cast<quint32>(float(vals[i])), planeBytes.data() + 4 * i);
            out->native = unpack(reinterpret_cast<const uchar *>(planeBytes.constData()), width, height,
                                 RawPixelType::Float32, false);
            out->image = out->native->display();
        } else {
            out->image = applyTiffOrientation(mapDoublesToGray16(vals, width, height), orientation);
        }
        out->validBits = 32;
        out->formatDescription = QStringLiteral("TIFF Float32");
        applyMeta();
        return out->image.isNull() ? TiffLoadStatus::Corrupt : TiffLoadStatus::Loaded;
    }

    if (sampleFormat == 1 && bps == 16) {
        QImage img(width, height, QImage::Format_Grayscale16);
        if (img.isNull()) return TiffLoadStatus::Corrupt;
        std::uint64_t written = 0;
        if (!bigEndian && !whiteIsZero) {
            for (std::size_t s = 0; s < stripOffsets.size() && written < pixelCount; ++s) {
                const std::uint64_t off = stripOffsets[s];
                const std::uint64_t len = (s < stripCounts.size())
                                              ? static_cast<std::uint64_t>(stripCounts[s])
                                              : (static_cast<std::uint64_t>(sz) - off);
                const std::uint64_t availBytes = std::min<std::uint64_t>((len / 2u) * 2u, (pixelCount - written) * 2u);
                std::uint64_t pos = 0;
                while (pos < availBytes) {
                    const int y = static_cast<int>(written / static_cast<std::uint64_t>(width));
                    const int x = static_cast<int>(written % static_cast<std::uint64_t>(width));
                    const std::uint64_t rowRemBytes = static_cast<std::uint64_t>(width - x) * 2u;
                    const std::uint64_t chunk = std::min(availBytes - pos, rowRemBytes);
                    std::memcpy(img.scanLine(y) + static_cast<qsizetype>(x) * 2, d + off + pos,
                                static_cast<std::size_t>(chunk));
                    pos += chunk;
                    written += chunk / 2u;
                }
            }
        } else {
            for (std::size_t s = 0; s < stripOffsets.size() && written < pixelCount; ++s) {
                const std::uint64_t off = stripOffsets[s];
                if (off > sz) {
                    if (error) *error = QStringLiteral("16-bit TIFF 条带偏移越界");
                    return TiffLoadStatus::Corrupt;
                }
                const std::uint64_t len = (s < stripCounts.size())
                                              ? static_cast<std::uint64_t>(stripCounts[s])
                                              : (static_cast<std::uint64_t>(sz) - off);
                if (!sliceFits(off, len, sz)) {
                    if (error) *error = QStringLiteral("16-bit TIFF 数据条带截断");
                    return TiffLoadStatus::Corrupt;
                }
                for (std::uint64_t p = 0; p + 2u <= len && written < pixelCount; p += 2u, ++written) {
                    const int y = static_cast<int>(written / static_cast<std::uint64_t>(width));
                    const int x = static_cast<int>(written % static_cast<std::uint64_t>(width));
                    const quint16 v = readU16(d + off + p, bigEndian);
                    reinterpret_cast<quint16 *>(img.scanLine(y))[x] =
                        whiteIsZero ? static_cast<quint16>(65535u - v) : v;
                }
            }
        }
        if (written < pixelCount) {
            if (error) *error = QStringLiteral("16-bit TIFF 像素数据不完整");
            return TiffLoadStatus::Corrupt;
        }
        out->image = applyTiffOrientation(img, orientation);
        out->validBits = 16;
        applyMeta();
        out->formatDescription = QStringLiteral("TIFF Mono%1").arg(out->validBits);
        return TiffLoadStatus::Loaded;
    }

    if (sampleFormat == 1 && bps == 8) {
        QImage img(width, height, QImage::Format_Grayscale8);
        if (img.isNull()) return TiffLoadStatus::Corrupt;
        std::uint64_t written = 0;
        if (!whiteIsZero) {
            for (std::size_t s = 0; s < stripOffsets.size() && written < pixelCount; ++s) {
                const std::uint64_t off = stripOffsets[s];
                const std::uint64_t len = (s < stripCounts.size())
                                              ? static_cast<std::uint64_t>(stripCounts[s])
                                              : (static_cast<std::uint64_t>(sz) - off);
                const std::uint64_t availBytes = std::min<std::uint64_t>(len, pixelCount - written);
                std::uint64_t pos = 0;
                while (pos < availBytes) {
                    const int y = static_cast<int>(written / static_cast<std::uint64_t>(width));
                    const int x = static_cast<int>(written % static_cast<std::uint64_t>(width));
                    const std::uint64_t rowRemBytes = static_cast<std::uint64_t>(width - x);
                    const std::uint64_t chunk = std::min(availBytes - pos, rowRemBytes);
                    std::memcpy(img.scanLine(y) + static_cast<qsizetype>(x), d + off + pos,
                                static_cast<std::size_t>(chunk));
                    pos += chunk;
                    written += chunk;
                }
            }
        } else {
            for (std::size_t s = 0; s < stripOffsets.size() && written < pixelCount; ++s) {
                const std::uint64_t off = stripOffsets[s];
                if (off > sz) {
                    if (error) *error = QStringLiteral("8-bit TIFF 条带偏移越界");
                    return TiffLoadStatus::Corrupt;
                }
                const std::uint64_t len = (s < stripCounts.size())
                                              ? static_cast<std::uint64_t>(stripCounts[s])
                                              : (static_cast<std::uint64_t>(sz) - off);
                if (!sliceFits(off, len, sz)) {
                    if (error) *error = QStringLiteral("8-bit TIFF 数据条带截断");
                    return TiffLoadStatus::Corrupt;
                }
                for (std::uint64_t p = 0; p < len && written < pixelCount; ++p, ++written) {
                    const int y = static_cast<int>(written / static_cast<std::uint64_t>(width));
                    const int x = static_cast<int>(written % static_cast<std::uint64_t>(width));
                    const quint8 v = d[off + p];
                    img.scanLine(y)[x] = whiteIsZero ? static_cast<quint8>(255u - v) : v;
                }
            }
        }
        if (written < pixelCount) {
            if (error) *error = QStringLiteral("8-bit TIFF 像素数据不完整");
            return TiffLoadStatus::Corrupt;
        }
        out->image = applyTiffOrientation(img, orientation);
        out->validBits = 8;
        applyMeta();
        out->formatDescription = QStringLiteral("TIFF Mono8");
        return TiffLoadStatus::Loaded;
    }

    return TiffLoadStatus::UnsupportedFallback;
}

} // namespace detail

bool saveLosslessTiffFile(const QString &path,
                          const QImage &image,
                          const SaveLosslessTiffOptions &opts,
                          QString *error) {
    if (image.isNull()) {
        if (error) *error = QStringLiteral("图像数据为空");
        return false;
    }
    const bool is16 = (image.format() == QImage::Format_Grayscale16);
    const QImage mono = is16 ? image : image.convertToFormat(QImage::Format_Grayscale8);
    if (mono.isNull()) {
        if (error) *error = QStringLiteral("图像灰度格式转换失败");
        return false;
    }

    const std::uint32_t w = static_cast<std::uint32_t>(mono.width());
    const std::uint32_t h = static_cast<std::uint32_t>(mono.height());
    const std::uint32_t rowBytes = w * (is16 ? 2u : 1u);
    const std::uint64_t stripBytes64 = static_cast<std::uint64_t>(rowBytes) * h;
    if (stripBytes64 > 0xEFFFFFFFu) {
        if (error) *error = QStringLiteral("图像超过标准 32-bit TIFF 容量上限");
        return false;
    }
    const std::uint32_t stripBytes = static_cast<std::uint32_t>(stripBytes64);

    QJsonObject meta;
    meta.insert(QStringLiteral("ctstudio"), 1);
    meta.insert(QStringLiteral("validBits"), is16 ? std::clamp(opts.validBits, 8, 16) : 8);
    if (opts.pixelSpacingMm > 0.0) {
        meta.insert(QStringLiteral("pixelSpacingMm"), opts.pixelSpacingMm);
    }
    if (opts.windowWidth > 0.0) {
        meta.insert(QStringLiteral("windowCenter"), opts.windowCenter);
        meta.insert(QStringLiteral("windowWidth"), opts.windowWidth);
    }
    meta.insert(QStringLiteral("gamma"), opts.gamma);
    meta.insert(QStringLiteral("invert"), opts.invert);
    if (!opts.sourceMeta.isEmpty()) {
        meta.insert(QStringLiteral("sourceMeta"), opts.sourceMeta);
    }
    QByteArray desc = QJsonDocument(meta).toJson(QJsonDocument::Compact);
    desc.append('\0');
    const QByteArray software("CTStudio\0", 9);

    // Baseline TIFF layout:
    // [0..7]   Header ("II", 42, ifdOffset=8)
    // [8..]    IFD: 2 (count) + 14*12 (entries) + 4 (nextIFD=0) = 174 bytes -> ends at 182 (pad to 184)
    // [184..]  Extra values: XRes (8B), YRes (8B), ImageDescription (desc.size(), padded), Software (10B)
    // [pixOff] Uncompressed pixel strip (row-major, little-endian uint16/uint8)
    const std::uint16_t numTags = 14;
    const std::uint32_t ifdOffset = 8;
    const std::uint32_t ifdSize = 2u + static_cast<std::uint32_t>(numTags) * 12u + 4u;
    const std::uint32_t extraStart = (ifdOffset + ifdSize + 3u) & ~3u;
    const std::uint32_t xResOff = extraStart;
    const std::uint32_t yResOff = xResOff + 8u;
    const std::uint32_t descOff = yResOff + 8u;
    const std::uint32_t descPadded = (static_cast<std::uint32_t>(desc.size()) + 3u) & ~3u;
    const std::uint32_t swOff = descOff + descPadded;
    const std::uint32_t swPadded = (static_cast<std::uint32_t>(software.size()) + 3u) & ~3u;
    const std::uint32_t pixelOffset = swOff + swPadded;

    QByteArray headerBuf(static_cast<qsizetype>(pixelOffset), '\0');
    auto *hb = reinterpret_cast<std::uint8_t *>(headerBuf.data());
    hb[0] = 'I'; hb[1] = 'I';
    detail::writeU16LE(hb + 2, 42);
    detail::writeU32LE(hb + 4, ifdOffset);

    detail::writeU16LE(hb + ifdOffset, numTags);
    std::uint32_t pos = ifdOffset + 2u;
    auto writeTag = [&](std::uint16_t tag, std::uint16_t type, std::uint32_t count, std::uint32_t valOrOff) {
        detail::writeU16LE(hb + pos, tag);
        detail::writeU16LE(hb + pos + 2, type);
        detail::writeU32LE(hb + pos + 4, count);
        detail::writeU32LE(hb + pos + 8, valOrOff);
        pos += 12u;
    };

    const bool hasSpacing = (opts.pixelSpacingMm > 1e-6);
    const std::uint32_t resDen = 1000u;
    const std::uint32_t resNum = hasSpacing
                                     ? static_cast<std::uint32_t>(std::clamp(std::llround((10.0 / opts.pixelSpacingMm) * resDen), 1LL, 0x7FFFFFFFLL))
                                     : 72000u;

    // Tags MUST be sorted in strictly ascending order per TIFF 6.0 spec
    writeTag(256, 4, 1, w);                                        // ImageWidth
    writeTag(257, 4, 1, h);                                        // ImageLength
    writeTag(258, 3, 1, is16 ? 16u : 8u);                          // BitsPerSample
    writeTag(259, 3, 1, 1u);                                       // Compression = None
    writeTag(262, 3, 1, 1u);                                       // Photometric = BlackIsZero
    writeTag(270, 2, static_cast<std::uint32_t>(desc.size()), descOff); // ImageDescription
    writeTag(273, 4, 1, pixelOffset);                              // StripOffsets
    writeTag(277, 3, 1, 1u);                                       // SamplesPerPixel
    writeTag(278, 4, 1, h);                                        // RowsPerStrip
    writeTag(279, 4, 1, stripBytes);                               // StripByteCounts
    writeTag(282, 5, 1, xResOff);                                  // XResolution
    writeTag(283, 5, 1, yResOff);                                  // YResolution
    writeTag(296, 3, 1, hasSpacing ? 3u : 1u);                     // ResolutionUnit (3=cm, 1=none)
    writeTag(305, 2, static_cast<std::uint32_t>(software.size()), swOff); // Software
    detail::writeU32LE(hb + pos, 0u);                              // Next IFD = 0

    detail::writeU32LE(hb + xResOff, resNum);
    detail::writeU32LE(hb + xResOff + 4, resDen);
    detail::writeU32LE(hb + yResOff, resNum);
    detail::writeU32LE(hb + yResOff + 4, resDen);
    std::memcpy(hb + descOff, desc.constData(), static_cast<std::size_t>(desc.size()));
    std::memcpy(hb + swOff, software.constData(), static_cast<std::size_t>(software.size()));

    const QFileInfo fi(path);
    if (!QDir().mkpath(fi.absolutePath())) {
        if (error) *error = QStringLiteral("无法创建输出目录：%1").arg(fi.absolutePath());
        return false;
    }
    QSaveFile outFile(path);
    if (!outFile.open(QIODevice::WriteOnly)) {
        if (error) *error = QStringLiteral("无法打开 TIFF 文件：%1").arg(outFile.errorString());
        return false;
    }
    if (outFile.write(headerBuf) != headerBuf.size()) {
        outFile.cancelWriting();
        if (error) *error = QStringLiteral("写入 TIFF 文件头失败：%1").arg(outFile.errorString());
        return false;
    }
    for (int y = 0; y < mono.height(); ++y) {
        if (outFile.write(reinterpret_cast<const char *>(mono.constScanLine(y)), rowBytes) !=
            static_cast<qint64>(rowBytes)) {
            outFile.cancelWriting();
            if (error) *error = QStringLiteral("写入 TIFF 像素失败：%1").arg(outFile.errorString());
            return false;
        }
    }
    if (!outFile.commit()) {
        if (error) *error = QStringLiteral("原子提交 TIFF 文件失败：%1").arg(outFile.errorString());
        return false;
    }
    return true;
}

} // namespace ct::io
