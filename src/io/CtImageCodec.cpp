#include "io/ImageCodecRegistry.h"
#include "io/CtImageCodec.h"
#include "io/ImageCodecRegistry.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTextStream>

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <vector>

namespace ct::io {
namespace {

std::uint16_t readU16(const std::uint8_t *p, bool bigEndian) {
    if (bigEndian) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
    }
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

std::int16_t readI16(const std::uint8_t *p, bool bigEndian) {
    return static_cast<std::int16_t>(readU16(p, bigEndian));
}

std::uint32_t readU32(const std::uint8_t *p, bool bigEndian) {
    if (bigEndian) {
        return (static_cast<std::uint32_t>(p[0]) << 24) |
               (static_cast<std::uint32_t>(p[1]) << 16) |
               (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
    }
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::int32_t readI32(const std::uint8_t *p, bool bigEndian) {
    return static_cast<std::int32_t>(readU32(p, bigEndian));
}

float readF32(const std::uint8_t *p, bool bigEndian) {
    const std::uint32_t bits = readU32(p, bigEndian);
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(float));
    return f;
}

double readF64(const std::uint8_t *p, bool bigEndian) {
    std::uint8_t buf[8];
    if (bigEndian) {
        for (int i = 0; i < 8; ++i) buf[i] = p[7 - i];
    } else {
        std::memcpy(buf, p, 8);
    }
    double d = 0.0;
    std::memcpy(&d, buf, sizeof(double));
    return d;
}

void writeU16LE(std::uint8_t *dst, std::uint16_t v) {
    dst[0] = static_cast<std::uint8_t>(v & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

void writeU32LE(std::uint8_t *dst, std::uint32_t v) {
    dst[0] = static_cast<std::uint8_t>(v & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

constexpr std::uint64_t kMaxSingleFramePixels = 256'000'000ULL;
constexpr std::size_t kMaxGzipBytes = 1024ULL * 1024ULL * 1024ULL; // 1 GiB
constexpr qint64 kMaxMetaHeaderBytes = 1024LL * 1024LL;            // 1 MiB

bool checkedMulU64(std::uint64_t a, std::uint64_t b, std::uint64_t *out) noexcept {
    if (a == 0 || b == 0) {
        *out = 0;
        return true;
    }
    if (a > (std::numeric_limits<std::uint64_t>::max)() / b) return false;
    *out = a * b;
    return true;
}

bool checkedAddU64(std::uint64_t a, std::uint64_t b, std::uint64_t *out) noexcept {
    if (a > (std::numeric_limits<std::uint64_t>::max)() - b) return false;
    *out = a + b;
    return true;
}

bool sliceFits(std::uint64_t off, std::uint64_t len, std::uint64_t totalSize) noexcept {
    return off <= totalSize && len <= (totalSize - off);
}

bool isPathWithinDirectory(const QString &candidatePath, const QString &baseDirPath) {
    QString base = QDir::cleanPath(baseDirPath);
    QString cand = QDir::cleanPath(candidatePath);
    if (base.isEmpty() || cand.isEmpty()) return false;
    if (!base.endsWith(QLatin1Char('/'))) base.append(QLatin1Char('/'));
#ifdef _WIN32
    return cand.startsWith(base, Qt::CaseInsensitive);
#else
    return cand.startsWith(base, Qt::CaseSensitive);
#endif
}

QImage mapDoublesToGray16(const std::vector<double> &vals, int w, int h,
                          double *outMin = nullptr, double *outMax = nullptr) {
    QImage img(w, h, QImage::Format_Grayscale16);
    if (img.isNull() || vals.size() < static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
        return {};
    }
    double mn = std::numeric_limits<double>::infinity();
    double mx = -std::numeric_limits<double>::infinity();
    for (double v : vals) {
        if (!std::isfinite(v)) continue;
        if (v < mn) mn = v;
        if (v > mx) mx = v;
    }
    if (!std::isfinite(mn) || !std::isfinite(mx)) {
        img.fill(0);
        if (outMin) *outMin = 0.0;
        if (outMax) *outMax = 0.0;
        return img;
    }
    if (outMin) *outMin = mn;
    if (outMax) *outMax = mx;
    const double rawSpan = mx - mn;
    const bool useHalfScale = !std::isfinite(rawSpan);
    const double halfMn = mn * 0.5;
    const double halfSpan = useHalfScale ? ((mx * 0.5) - halfMn) : 0.0;
    const double span = useHalfScale
                            ? (halfSpan > 1e-12 ? halfSpan : 1.0)
                            : (rawSpan > 1e-12 ? rawSpan : 1.0);
    const double scale = 65535.0 / span;
    for (int y = 0; y < h; ++y) {
        auto *dst = reinterpret_cast<quint16 *>(img.scanLine(y));
        const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const double v = vals[rowOff + static_cast<std::size_t>(x)];
            double mapped = 0.0;
            if (std::isfinite(v)) {
                mapped = useHalfScale ? ((v * 0.5) - halfMn) * scale : (v - mn) * scale;
            }
            dst[x] = static_cast<quint16>(std::clamp(std::lround(mapped), 0L, 65535L));
        }
    }
    return img;
}

bool gunzipBytes(const QByteArray &compressed, QByteArray *out, QString *error) {
    if (compressed.isEmpty()) {
        if (error) *error = QStringLiteral("GZip 输入数据为空");
        return false;
    }
    z_stream zs{};
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
        if (error) *error = QStringLiteral("zlib 解压初始化失败");
        return false;
    }
    const auto *inPtr = reinterpret_cast<const Bytef *>(compressed.constData());
    std::size_t inRemaining = static_cast<std::size_t>(compressed.size());

    QByteArray result;
    std::array<char, 65536> chunk{};
    int ret = Z_OK;
    while (ret == Z_OK) {
        if (zs.avail_in == 0 && inRemaining > 0) {
            const std::size_t feed = std::min<std::size_t>(
                inRemaining, static_cast<std::size_t>((std::numeric_limits<uInt>::max)()));
            zs.next_in = const_cast<Bytef *>(inPtr);
            zs.avail_in = static_cast<uInt>(feed);
            inPtr += feed;
            inRemaining -= feed;
        }
        zs.next_out = reinterpret_cast<Bytef *>(chunk.data());
        zs.avail_out = static_cast<uInt>(chunk.size());
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            inflateEnd(&zs);
            if (error) *error = QStringLiteral("GZip 数据流损坏或解压失败");
            return false;
        }
        const std::size_t have = chunk.size() - zs.avail_out;
        if (have > 0) {
            if (static_cast<std::size_t>(result.size()) > kMaxGzipBytes ||
                have > kMaxGzipBytes - static_cast<std::size_t>(result.size())) {
                inflateEnd(&zs);
                if (error) *error = QStringLiteral("GZip 解压后体素数据超过 1 GiB 安全上限");
                return false;
            }
            result.append(chunk.data(), static_cast<qsizetype>(have));
        }
        if (ret == Z_OK && zs.avail_in == 0 && inRemaining == 0 && have == 0) {
            inflateEnd(&zs);
            if (error) *error = QStringLiteral("GZip 数据流不完整或已截断");
            return false;
        }
    }
    inflateEnd(&zs);
    if (ret != Z_STREAM_END) {
        if (error) *error = QStringLiteral("GZip 数据流未正常结束");
        return false;
    }
    *out = std::move(result);
    return true;
}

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

// ============================================================================
// 2. DICOM (.dcm / .dicom / .ima) Uncompressed 8/12/16-bit CT Reader
// ============================================================================
bool isLongVr(const char vr[2]) {
    static const char *kLong[] = {"OB", "OD", "OF", "OL", "OV", "OW", "SQ", "SV", "UC", "UN", "UR", "UT", "UV"};
    for (const char *s : kLong) {
        if (vr[0] == s[0] && vr[1] == s[1]) return true;
    }
    return false;
}

bool isValidExplicitVr(const std::uint8_t *p) {
    return (p[0] >= 'A' && p[0] <= 'Z' && p[1] >= 'A' && p[1] <= 'Z');
}

bool loadDicomImpl(const QString &path,
                   LoadedCtImage *out,
                   QString *error,
                   int requestedSlice,
                   const BatchDecodeOptions &decodeOpts,
                   bool *outRoiApplied,
                   const QByteArray *prefetchedBytes) {
    if (outRoiApplied) *outRoiApplied = false;
    QFile f(path);
    QByteArray ownedBytes;
    const QByteArray *bytesPtr = prefetchedBytes;
    bool partialHeaderOnly = false;
    std::uint64_t totalFileSize = 0;
    if (!bytesPtr || bytesPtr->isEmpty()) {
        if (!f.open(QIODevice::ReadOnly)) {
            if (error) *error = QStringLiteral("无法打开 DICOM 文件：%1").arg(f.errorString());
            return false;
        }
        const qint64 fsz = f.size();
        if (fsz < 132) {
            if (error) *error = QStringLiteral("DICOM 文件过小或格式无效");
            return false;
        }
        totalFileSize = static_cast<std::uint64_t>(fsz);
        // When partial ROI is requested on an unprefetched DICOM file, try reading only the header
        // first so we can seek directly to [roi.top()..roi.bottom()] without reading the full frame.
        if (decodeOpts.roi.isValid() && fsz > 131072) {
            ownedBytes = f.read(65536);
            partialHeaderOnly = true;
        } else {
            ownedBytes = f.readAll();
        }
        bytesPtr = &ownedBytes;
    } else {
        totalFileSize = static_cast<std::uint64_t>(bytesPtr->size());
    }
    const auto *data = reinterpret_cast<const std::uint8_t *>(bytesPtr->constData());
    const std::size_t size = static_cast<std::size_t>(bytesPtr->size());
    if (size < 132) {
        if (error) *error = QStringLiteral("DICOM 文件过小或格式无效");
        return false;
    }

    std::size_t pos = 0;
    bool hasPreamble = false;
    if (std::memcmp(data + 128, "DICM", 4) == 0) {
        pos = 132;
        hasPreamble = true;
    }

    bool explicitVr = true;
    bool bigEndian = false;
    QString transferSyntax;

    int rows = 0, cols = 0;
    int bitsAllocated = 16, bitsStored = 16, pixelRep = 0, samplesPerPixel = 1;
    int numFrames = 1;
    double pixelSpacing = 0.0;
    double rescaleSlope = 1.0, rescaleIntercept = 0.0;
    bool hasWin = false;
    double winCenter = 0.0, winWidth = 0.0;
    std::size_t pixelDataOffset = 0;
    std::size_t pixelDataLen = 0;
    QString modality;

    auto parseFirstNumber = [](const QByteArray &ba, double *v) -> bool {
        QString s = QString::fromLatin1(ba).trimmed();
        const int slash = s.indexOf(QLatin1Char('\\'));
        if (slash > 0) s = s.left(slash).trimmed();
        bool ok = false;
        const double d = s.toDouble(&ok);
        if (ok && v) *v = d;
        return ok;
    };

    while (pos + 8 <= size) {
        // Meta information group 0x0002 is ALWAYS Explicit VR Little Endian
        const std::uint16_t grpLE = readU16(data + pos, false);
        const bool isMetaGroup = (hasPreamble && grpLE == 0x0002u);
        const bool curBE = isMetaGroup ? false : bigEndian;
        const bool curExplicit = isMetaGroup ? true : explicitVr;

        const std::uint16_t group = readU16(data + pos, curBE);
        const std::uint16_t elem = readU16(data + pos + 2, curBE);
        pos += 4;

        char vr[2] = {' ', ' '};
        std::uint32_t vl = 0;
        if (curExplicit && pos + 4 <= size && isValidExplicitVr(data + pos)) {
            vr[0] = static_cast<char>(data[pos]);
            vr[1] = static_cast<char>(data[pos + 1]);
            if (isLongVr(vr)) {
                if (pos + 8 > size) break;
                vl = readU32(data + pos + 4, curBE);
                pos += 8;
            } else {
                vl = readU16(data + pos + 2, curBE);
                pos += 4;
            }
        } else {
            if (pos + 4 > size) break;
            vl = readU32(data + pos, curBE);
            pos += 4;
        }

        // Pixel Data (7FE0, 0010)
        if (group == 0x7FE0u && elem == 0x0010u) {
            if (vl == 0xFFFFFFFFu) {
                QString gdcmErr;
                if (ImageCodecRegistry::readDicomCompressed(path, out, requestedSlice, &gdcmErr)) {
                    return true;
                }
                if (error) {
                    *error = !gdcmErr.isEmpty()
                                 ? gdcmErr
                                 : QStringLiteral("检测到压缩封装的 DICOM 像素流（%1），解码失败")
                                       .arg(transferSyntax.isEmpty() ? QStringLiteral("Encapsulated")
                                                                     : transferSyntax);
                }
                return false;
            }
            pixelDataOffset = pos;
            pixelDataLen = std::min<std::size_t>(vl, static_cast<std::size_t>(totalFileSize - pos));
            break;
        }

        // Undefined length sequence (skip safely until sequence delimitation 0xFFFE,0xE0DD,
        // respecting Explicit-VR element headers inside nested items)
        if (vl == 0xFFFFFFFFu) {
            int depth = 1;
            while (pos + 8 <= size && depth > 0) {
                const std::uint16_t g = readU16(data + pos, curBE);
                const std::uint16_t e = readU16(data + pos + 2, curBE);
                pos += 4;
                if (g == 0xFFFEu) {
                    const std::uint32_t l = readU32(data + pos, curBE);
                    pos += 4;
                    if (e == 0xE000u && l == 0xFFFFFFFFu) {
                        ++depth;
                    } else if (e == 0xE00Du || e == 0xE0DDu) {
                        --depth;
                    } else if (l != 0xFFFFFFFFu) {
                        if (!sliceFits(pos, l, size)) {
                            pos = size;
                            break;
                        }
                        pos += l;
                    }
                    continue;
                }
                std::uint32_t l = 0;
                if (curExplicit && pos + 4 <= size && isValidExplicitVr(data + pos)) {
                    char itemVr[2] = {static_cast<char>(data[pos]), static_cast<char>(data[pos + 1])};
                    if (isLongVr(itemVr)) {
                        if (pos + 8 > size) { pos = size; break; }
                        l = readU32(data + pos + 4, curBE);
                        pos += 8;
                    } else {
                        l = readU16(data + pos + 2, curBE);
                        pos += 4;
                    }
                } else {
                    if (pos + 4 > size) { pos = size; break; }
                    l = readU32(data + pos, curBE);
                    pos += 4;
                }
                if (l == 0xFFFFFFFFu) {
                    ++depth;
                } else {
                    if (!sliceFits(pos, l, size)) {
                        pos = size;
                        break;
                    }
                    pos += l;
                }
            }
            continue;
        }

        if (!sliceFits(pos, vl, size)) break;
        const std::uint8_t *valPtr = data + pos;
        const QByteArray valBytes(reinterpret_cast<const char *>(valPtr),
                                  static_cast<qsizetype>(vl));

        if ((group == 0x0020 && (elem == 0xe || elem == 0x32 || elem == 0x37 || elem == 0x13)) ||
            (group == 0x0018 && elem == 0x88) || (group == 0x0028 && elem == 0x30))
            out->metadata.insert(QString("%1|%2").arg(group, 4, 16, QChar('0')).arg(elem, 4, 16, QChar('0')),
                                 QString::fromLatin1(valBytes).remove(QChar(0)).trimmed());
        if (group == 0x0002u && elem == 0x0010u) {
            transferSyntax = QString::fromLatin1(valBytes).trimmed();
            transferSyntax.remove(QChar('\0'));
            if (transferSyntax == QStringLiteral("1.2.840.10008.1.2")) {
                explicitVr = false;
                bigEndian = false;
            } else if (transferSyntax == QStringLiteral("1.2.840.10008.1.2.2")) {
                explicitVr = true;
                bigEndian = true;
            } else if (transferSyntax == QStringLiteral("1.2.840.10008.1.2.1")) {
                explicitVr = true;
                bigEndian = false;
            } else if (transferSyntax == QStringLiteral("1.2.840.10008.1.2.1.99")) {
                // Deflated Explicit VR Little Endian: entire dataset after group 0002 is zlib-compressed
                QString gdcmErr;
                if (ImageCodecRegistry::readDicomCompressed(path, out, requestedSlice, &gdcmErr)) {
                    return true;
                }
                if (error) {
                    *error = !gdcmErr.isEmpty()
                                 ? gdcmErr
                                 : QStringLiteral("检测到 Deflated 压缩 DICOM（1.2.840.10008.1.2.1.99），解码失败");
                }
                return false;
            }
        } else if (group == 0x0008u && elem == 0x0060u) {
            modality = QString::fromLatin1(valBytes).trimmed();
        } else if (group == 0x0028u) {
            if (elem == 0x0002u && vl >= 2) samplesPerPixel = readU16(valPtr, curBE);
            else if (elem == 0x0008u) {
                double nf = 1.0;
                if (parseFirstNumber(valBytes, &nf)) numFrames = std::max(1, static_cast<int>(nf));
            } else if (elem == 0x0010u && vl >= 2) rows = readU16(valPtr, curBE);
            else if (elem == 0x0011u && vl >= 2) cols = readU16(valPtr, curBE);
            else if (elem == 0x0100u && vl >= 2) bitsAllocated = readU16(valPtr, curBE);
            else if (elem == 0x0101u && vl >= 2) bitsStored = readU16(valPtr, curBE);
            else if (elem == 0x0103u && vl >= 2) pixelRep = readU16(valPtr, curBE);
            else if (elem == 0x0030u) {
                double sp = 0.0;
                if (parseFirstNumber(valBytes, &sp) && sp > 0.0) pixelSpacing = sp;
            } else if (elem == 0x1050u) {
                if (parseFirstNumber(valBytes, &winCenter)) hasWin = true;
            } else if (elem == 0x1051u) {
                parseFirstNumber(valBytes, &winWidth);
            } else if (elem == 0x1052u) {
                parseFirstNumber(valBytes, &rescaleIntercept);
            } else if (elem == 0x1053u) {
                parseFirstNumber(valBytes, &rescaleSlope);
            } else if (elem == 0x1054u) {
                out->metadata.insert(QStringLiteral("rescaleType"), QString::fromLatin1(valBytes).remove(QChar(0)).trimmed());
            }
        }
        pos += vl;
    }

    // If we only read the initial 64 KiB header and didn't find PixelData, fall back to full file read.
    if (partialHeaderOnly && pixelDataOffset == 0) {
        QByteArray fullBytes;
        if (f.seek(0)) fullBytes = f.readAll();
        return loadDicomImpl(path, out, error, requestedSlice, decodeOpts, outRoiApplied, &fullBytes);
    }

    if (rows <= 0 || cols <= 0 || pixelDataOffset == 0 || pixelDataLen == 0) {
        if (error) *error = QStringLiteral("DICOM 缺少有效的图像维度或未压缩像素数据");
        return false;
    }
    if (samplesPerPixel != 1) {
        if (error) *error = QStringLiteral("当前 DICOM 解析器针对单通道 CT/X 线灰度图（SamplesPerPixel=%1）")
                                .arg(samplesPerPixel);
        return false;
    }
    if (bitsAllocated != 8 && bitsAllocated != 16 && bitsAllocated != 32) {
        if (error)
            *error =
                QStringLiteral("不支持的 DICOM BitsAllocated=%1（仅支持 8、16 或 32 位）").arg(bitsAllocated);
        return false;
    }
    std::uint64_t pixelCount = 0;
    if (!checkedMulU64(static_cast<std::uint64_t>(rows), static_cast<std::uint64_t>(cols), &pixelCount) ||
        pixelCount == 0 || pixelCount > kMaxSingleFramePixels) {
        if (error) *error = QStringLiteral("DICOM 单帧像素数超出安全上限（256M 像素）");
        return false;
    }
    const int bytesPerSample = bitsAllocated / 8;
    std::uint64_t frameBytes = 0;
    if (!checkedMulU64(pixelCount, static_cast<std::uint64_t>(bytesPerSample), &frameBytes) ||
        frameBytes == 0) {
        if (error) *error = QStringLiteral("DICOM 帧字节数溢出");
        return false;
    }
    const std::uint64_t availFrames64 = static_cast<std::uint64_t>(pixelDataLen) / frameBytes;
    const int availFrames = static_cast<int>(
        std::min<std::uint64_t>(availFrames64, static_cast<std::uint64_t>((std::numeric_limits<int>::max)())));
    const int totalFrames = std::max(1, std::min(numFrames, std::max(1, availFrames)));
    const int frameIdx = (requestedSlice >= 0)
                             ? std::clamp(requestedSlice, 0, totalFrames - 1)
                             : (totalFrames / 2);
    std::uint64_t frameRelOff = 0;
    std::uint64_t frameAbsOff = 0;
    if (!checkedMulU64(static_cast<std::uint64_t>(frameIdx), frameBytes, &frameRelOff) ||
        !checkedAddU64(static_cast<std::uint64_t>(pixelDataOffset), frameRelOff, &frameAbsOff) ||
        !sliceFits(frameAbsOff, frameBytes, totalFileSize)) {
        if (error) *error = QStringLiteral("DICOM 像素数据长度不足");
        return false;
    }

    auto t = bytesPerSample == 4   ? (pixelRep ? RawPixelType::Int32 : RawPixelType::UInt32)
             : bytesPerSample == 1 ? (pixelRep ? RawPixelType::Int8 : RawPixelType::UInt8)
                                   : (pixelRep ? RawPixelType::Int16 : RawPixelType::UInt16);
    const bool applyRoi =
        decodeOpts.roi.isValid() && QRect(0, 0, cols, rows).contains(decodeOpts.roi) &&
        !(decodeOpts.roi.x() == 0 && decodeOpts.roi.y() == 0 &&
          decodeOpts.roi.width() == cols && decodeOpts.roi.height() == rows);

    NativePlane plane;
    if (partialHeaderOnly) {
        const std::uint64_t rowBytes = static_cast<std::uint64_t>(cols) * static_cast<std::uint64_t>(bytesPerSample);
        if (applyRoi) {
            const std::uint64_t roiReadOff = frameAbsOff + static_cast<std::uint64_t>(decodeOpts.roi.y()) * rowBytes;
            const std::uint64_t roiReadBytes = static_cast<std::uint64_t>(decodeOpts.roi.height()) * rowBytes;
            if (!f.seek(static_cast<qint64>(roiReadOff))) return false;
            const QByteArray roiRows = f.read(static_cast<qint64>(roiReadBytes));
            if (static_cast<std::uint64_t>(roiRows.size()) < roiReadBytes) return false;
            plane = unpackRoi(reinterpret_cast<const uchar *>(roiRows.constData()),
                              cols, decodeOpts.roi.y(), decodeOpts.roi, t, bigEndian, bitsStored,
                              decodeOpts.computeStats);
        } else {
            if (!f.seek(static_cast<qint64>(frameAbsOff))) return false;
            const QByteArray fullFrame = f.read(static_cast<qint64>(frameBytes));
            if (static_cast<std::uint64_t>(fullFrame.size()) < frameBytes) return false;
            plane = unpack(reinterpret_cast<const uchar *>(fullFrame.constData()),
                           cols, rows, t, bigEndian, bitsStored, decodeOpts.computeStats);
        }
    } else {
        const std::uint8_t *framePtr = data + static_cast<std::size_t>(frameAbsOff);
        plane = applyRoi
                    ? unpackRoi(framePtr, cols, 0, decodeOpts.roi, t, bigEndian, bitsStored, decodeOpts.computeStats)
                    : unpack(framePtr, cols, rows, t, bigEndian, bitsStored, decodeOpts.computeStats);
    }
    if (!plane)
        return false;
    auto d = std::make_shared<ImageDataDescriptor>(*plane);
    d->slope = rescaleSlope;
    d->intercept = rescaleIntercept;
    const QString rescaleType = out->metadata.value(QStringLiteral("rescaleType")).toString();
    if (!rescaleType.isEmpty()) {
        d->unit = rescaleType;
    } else if (modality == QStringLiteral("CT") && d->hasCalibration()) {
        d->unit = QStringLiteral("HU");
    }
    d->spacing[0] = d->spacing[1] = pixelSpacing;
    d->series = out->metadata.value("0020|000e").toString();
    auto numbers = [&](QString key, int count, double *target) {
        auto parts = out->metadata.value(key).toString().split(QChar(92));
        if (parts.size() != count)
            return false;
        for (int i = 0; i < count; ++i) {
            bool ok;
            target[i] = parts[i].toDouble(&ok);
            if (!ok || !std::isfinite(target[i]))
                return false;
        }
        return true;
    };
    double sp[2];
    if (numbers("0028|0030", 2, sp)) {
        d->spacing[0] = sp[1];
        d->spacing[1] = sp[0];
    }
    d->positioned = numbers("0020|0032", 3, d->origin.data()) && numbers("0020|0037", 6, d->axes.data());
    if (d->positioned)
        for (int i = 0; i < 3; ++i)
            d->axes[i + 6] = d->axes[(i + 1) % 3] * d->axes[3 + (i + 2) % 3] -
                             d->axes[(i + 2) % 3] * d->axes[3 + (i + 1) % 3];
    d->spacing[2] = out->metadata.value("0018|0088").toString().toDouble();
    if (applyRoi) {
        d->shift(decodeOpts.roi.x(), decodeOpts.roi.y(), 0);
        if (outRoiApplied) *outRoiApplied = true;
    }
    out->native = d;
    if (decodeOpts.buildDisplayImage)
        out->image = d->display();
    out->validBits = d->bits;
    out->formatDescription = QStringLiteral("DICOM ") + pixelInfo(t).name;
    if (hasWin && std::isfinite(winCenter) && std::isfinite(winWidth) && winWidth > 0 &&
        std::isfinite(rescaleSlope) && rescaleSlope != 0 && std::isfinite(rescaleIntercept)) {
        out->windowCenter = (winCenter - rescaleIntercept) / rescaleSlope;
        out->windowWidth = winWidth / std::abs(rescaleSlope);
        out->hasWindowPreset = std::isfinite(out->windowCenter) && std::isfinite(out->windowWidth);
    }
    out->pixelSpacingMm = pixelSpacing;
    out->sliceCount = totalFrames;
    out->sliceIndex = frameIdx;
    out->metadata.insert(QStringLiteral("format"), QStringLiteral("DICOM"));
    out->metadata.insert(QStringLiteral("modality"), modality);
    out->metadata.insert(QStringLiteral("rescaleSlope"), rescaleSlope);
    out->metadata.insert(QStringLiteral("rescaleIntercept"), rescaleIntercept);
    return decodeOpts.buildDisplayImage ? !out->image.isNull() : bool(out->native);
}

bool loadDicom(const QString &path, LoadedCtImage *out, QString *error, int requestedSlice) {
    BatchDecodeOptions opts;
    opts.buildDisplayImage = true;
    opts.computeStats = true;
    return loadDicomImpl(path, out, error, requestedSlice, opts, nullptr, nullptr);
}

// ============================================================================
// 3. NIfTI-1 (.nii / .nii.gz)
// ============================================================================
bool loadNifti(const QString &path, LoadedCtImage *out, QString *error, int requestedSlice) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("无法打开 NIfTI 文件：%1").arg(f.errorString());
        return false;
    }
    QByteArray rawBytes = f.readAll();
    if (rawBytes.size() >= 2 &&
        static_cast<std::uint8_t>(rawBytes[0]) == 0x1Fu &&
        static_cast<std::uint8_t>(rawBytes[1]) == 0x8Bu) {
        QByteArray uncompressed;
        if (!gunzipBytes(rawBytes, &uncompressed, error)) return false;
        rawBytes = std::move(uncompressed);
    }
    if (rawBytes.size() < 348) {
        if (error) *error = QStringLiteral("NIfTI-1 文件头长度不足 348 字节");
        return false;
    }
    const auto *h = reinterpret_cast<const std::uint8_t *>(rawBytes.constData());
    const std::int32_t hdrLE = readI32(h, false);
    const std::int32_t hdrBE = readI32(h, true);
    bool bigEndian = false;
    if (hdrLE == 348) bigEndian = false;
    else if (hdrBE == 348) bigEndian = true;
    else {
        if (error) *error = QStringLiteral("不支持的 NIfTI 头大小（仅支持标准 NIfTI-1）");
        return false;
    }

    const int ndim = readI16(h + 40, bigEndian);
    const int dimX = readI16(h + 42, bigEndian);
    const int dimY = readI16(h + 44, bigEndian);
    const int dimZ = (ndim >= 3) ? std::max(1, static_cast<int>(readI16(h + 46, bigEndian))) : 1;
    const int datatype = readI16(h + 70, bigEndian);
    const float pixdim1 = readF32(h + 80, bigEndian);
    const float voxOffset = readF32(h + 108, bigEndian);
    const std::uint8_t xyztUnits = h[123] & 0x07u;

    if (dimX <= 0 || dimY <= 0) {
        if (error) *error = QStringLiteral("NIfTI 图像尺寸无效");
        return false;
    }
    if (!std::isfinite(voxOffset) || voxOffset < 0.0f) {
        if (error) *error = QStringLiteral("NIfTI vox_offset 偏移无效");
        return false;
    }
    const std::uint64_t totalRawBytes = static_cast<std::uint64_t>(rawBytes.size());
    const double clampedOffsetD = std::max<double>(348.0, static_cast<double>(voxOffset));
    if (clampedOffsetD > static_cast<double>(totalRawBytes)) {
        if (error) *error = QStringLiteral("NIfTI vox_offset 超出文件大小");
        return false;
    }
    const std::uint64_t dataOffset = static_cast<std::uint64_t>(clampedOffsetD);
    const int sliceIdx = (requestedSlice >= 0) ? std::clamp(requestedSlice, 0, dimZ - 1)
                                               : (dimZ / 2);

    int elemBytes = 0;
    QString typeLabel;
    switch (datatype) {
    case 2: elemBytes = 1; typeLabel = QStringLiteral("Mono8"); break;
    case 4: elemBytes = 2; typeLabel = QStringLiteral("Int16→16"); break;
    case 8: elemBytes = 4; typeLabel = QStringLiteral("Int32→16"); break;
    case 16: elemBytes = 4; typeLabel = QStringLiteral("Float32→16"); break;
    case 64: elemBytes = 8; typeLabel = QStringLiteral("Float64→16"); break;
    case 256:
        elemBytes = 1;
        typeLabel = "Int8";
        break;
    case 768:
        elemBytes = 4;
        typeLabel = "UInt32";
        break;
    case 512: elemBytes = 2; typeLabel = QStringLiteral("Mono16"); break;
    default:
        if (error) *error = QStringLiteral("不支持的 NIfTI 数据类型代码：%1").arg(datatype);
        return false;
    }

    std::uint64_t slicePixels64 = 0;
    std::uint64_t sliceBytes64 = 0;
    std::uint64_t sliceOffset64 = 0;
    std::uint64_t sliceStart64 = 0;
    if (!checkedMulU64(static_cast<std::uint64_t>(dimX), static_cast<std::uint64_t>(dimY), &slicePixels64) ||
        slicePixels64 == 0 || slicePixels64 > kMaxSingleFramePixels ||
        !checkedMulU64(slicePixels64, static_cast<std::uint64_t>(elemBytes), &sliceBytes64) ||
        !checkedMulU64(static_cast<std::uint64_t>(sliceIdx), sliceBytes64, &sliceOffset64) ||
        !checkedAddU64(dataOffset, sliceOffset64, &sliceStart64) ||
        !sliceFits(sliceStart64, sliceBytes64, totalRawBytes)) {
        if (error) *error = QStringLiteral("NIfTI 体素数据偏移溢出或长度不足");
        return false;
    }
    const std::size_t slicePixels = static_cast<std::size_t>(slicePixels64);
    const std::uint8_t *p = h + static_cast<std::size_t>(sliceStart64);
    if (datatype != 64) {
        const auto type = datatype == 2     ? RawPixelType::UInt8
                          : datatype == 512 ? RawPixelType::UInt16
                          : datatype == 256 ? RawPixelType::Int8
                          : datatype == 768 ? RawPixelType::UInt32
                          : datatype == 4   ? RawPixelType::Int16
                          : datatype == 8   ? RawPixelType::Int32
                                            : RawPixelType::Float32;
        out->native = unpack(p, dimX, dimY, type, bigEndian);
        if (!out->native)
            return false;
        out->image = out->native->display();
        out->validBits = out->native->bits;
        typeLabel = pixelInfo(type).name;
    } else {
        std::vector<double> vals(slicePixels);
        for (std::size_t i = 0; i < slicePixels; ++i) {
            const std::uint8_t *ep = p + i * static_cast<std::size_t>(elemBytes);
            vals[i] = readF64(ep, bigEndian);
        }
        out->image = mapDoublesToGray16(vals, dimX, dimY);
        if (out->image.isNull()) {
            if (error) *error = QStringLiteral("NIfTI 图像内存分配失败");
            return false;
        }
        out->validBits = 16;
    }

    double spacingMm = (std::isfinite(pixdim1) && pixdim1 > 0.0f) ? static_cast<double>(pixdim1) : 0.0;
    if (xyztUnits == 1u) spacingMm *= 1000.0;       // meters -> mm
    else if (xyztUnits == 3u) spacingMm *= 0.001;   // microns -> mm

    if (out->native) {
        auto a = std::make_shared<ImageDataDescriptor>(*out->native);
        const double units = xyztUnits == 1u ? 1000. : xyztUnits == 3u ? .001 : 1.;
        for (int k = 0; k < 3; ++k) {
            const double sp = std::abs(double(readF32(h + 80 + 4 * k, bigEndian))) * units;
            a->spacing[k] = std::isfinite(sp) ? sp : 0.0;
        }
        double slope = readF32(h + 112, bigEndian), intercept = readF32(h + 116, bigEndian);
        if (std::isfinite(slope) && slope != 0 && std::isfinite(intercept)) {
            a->slope = slope;
            a->intercept = intercept;
        }
        if (readI16(h + 254, bigEndian) > 0) {
            a->positioned = true;
            for (int row = 0; row < 3; ++row) {
                const double sign = row < 2 ? -1. : 1.;
                const auto *r = h + 280 + 16 * row;
                const double org = readF32(r + 12, bigEndian) * units * sign;
                if (!std::isfinite(org)) {
                    a->positioned = false;
                } else {
                    a->origin[row] = org;
                }
                for (int col = 0; col < 3; ++col) {
                    if (!(a->spacing[col] > 0)) {
                        a->positioned = false;
                        continue;
                    }
                    const double ax = readF32(r + 4 * col, bigEndian) * units * sign / a->spacing[col];
                    if (!std::isfinite(ax)) {
                        a->positioned = false;
                    } else {
                        a->axes[3 * col + row] = ax;
                    }
                }
            }
            if (a->positioned)
                a->shift(0, 0, sliceIdx);
        } else if (readI16(h + 252, bigEndian) > 0) {
            // Fallback to NIfTI-1 qform quaternion when sform_code == 0
            const double qb = readF32(h + 256, bigEndian);
            const double qc = readF32(h + 260, bigEndian);
            const double qd = readF32(h + 264, bigEndian);
            const double qfacRaw = readF32(h + 76, bigEndian);
            const double qoff[3] = {
                readF32(h + 268, bigEndian) * units,
                readF32(h + 272, bigEndian) * units,
                readF32(h + 276, bigEndian) * units
            };
            const bool finiteQ = std::isfinite(qb) && std::isfinite(qc) && std::isfinite(qd) &&
                                 std::isfinite(qfacRaw) &&
                                 std::isfinite(qoff[0]) && std::isfinite(qoff[1]) && std::isfinite(qoff[2]);
            if (finiteQ && a->spacing[0] > 0.0 && a->spacing[1] > 0.0 && a->spacing[2] > 0.0) {
                const double qa = std::sqrt(std::max(0.0, 1.0 - (qb * qb + qc * qc + qd * qd)));
                const double qfac = (qfacRaw < 0.0) ? -1.0 : 1.0;
                const double R[3][3] = {
                    {qa * qa + qb * qb - qc * qc - qd * qd, 2.0 * (qb * qc - qa * qd), 2.0 * (qb * qd + qa * qc)},
                    {2.0 * (qb * qc + qa * qd), qa * qa + qc * qc - qb * qb - qd * qd, 2.0 * (qc * qd - qa * qb)},
                    {2.0 * (qb * qd - qa * qc), 2.0 * (qc * qd + qa * qb), qa * qa + qd * qd - qb * qb - qc * qc}
                };
                a->positioned = true;
                for (int row = 0; row < 3; ++row) {
                    const double sign = row < 2 ? -1.0 : 1.0;
                    a->origin[row] = qoff[row] * sign;
                    for (int col = 0; col < 3; ++col) {
                        const double colScale = (col == 2) ? qfac : 1.0;
                        a->axes[3 * col + row] = R[row][col] * colScale * sign;
                    }
                }
                a->shift(0, 0, sliceIdx);
            }
        }
        out->native = a;
    }
    out->pixelSpacingMm = spacingMm;
    out->sliceCount = dimZ;
    out->sliceIndex = sliceIdx;
    out->formatDescription = QStringLiteral("NIfTI %1 (Z %2/%3)")
                                 .arg(typeLabel).arg(sliceIdx + 1).arg(dimZ);
    return !out->image.isNull();
}

// ============================================================================
// 4. MetaImage (.mhd / .mha)
// ============================================================================
bool loadMetaImage(const QString &path, LoadedCtImage *out, QString *error, int requestedSlice) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("无法打开 MetaImage 文件：%1").arg(f.errorString());
        return false;
    }
    int dimX = 0, dimY = 0, dimZ = 1;
    QString elemType = QStringLiteral("MET_USHORT");
    QString dataFile;
    bool bigEndian = false;
    bool compressed = false;
    double spacingMm = 0.0;
    ImageDataDescriptor geometry;
    bool hasOffset = false, hasAxes = false;
    qint64 inlineDataPos = -1;

    qint64 headerReadBytes = 0;
    while (!f.atEnd()) {
        const QByteArray lineBytes = f.readLine(65536);
        headerReadBytes += lineBytes.size();
        if (headerReadBytes > kMaxMetaHeaderBytes) {
            if (error) *error = QStringLiteral("MetaImage 头部超出 1 MiB 安全上限");
            return false;
        }
        const QString line = QString::fromUtf8(lineBytes).trimmed();
        const int eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0) continue;
        const QString key = line.left(eq).trimmed();
        const QString val = line.mid(eq + 1).trimmed();
        const auto fields = val.simplified().split(' ');
        if (key == "TransformMatrix" && fields.size() == 9) {
            for (int i = 0; i < 9; ++i)
                geometry.axes[i] = fields[i].toDouble();
            hasAxes = true;
        }
        if ((key == "Offset" || key == "Origin" || key == "Position") && fields.size() >= 2) {
            for (int i = 0; i < 3; ++i)
                geometry.origin[i] = fields.value(i).toDouble();
            hasOffset = true;
        }
        if (key == "ElementSpacing")
            for (int i = 0; i < 3; ++i)
                geometry.spacing[i] = fields.value(i).toDouble();
        if (key.compare(QStringLiteral("DimSize"), Qt::CaseInsensitive) == 0) {
            const auto parts = val.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (parts.size() >= 2) {
                dimX = parts[0].toInt();
                dimY = parts[1].toInt();
                if (parts.size() >= 3) dimZ = std::max(1, parts[2].toInt());
            }
        } else if (key.compare(QStringLiteral("ElementType"), Qt::CaseInsensitive) == 0) {
            elemType = val.toUpper();
        } else if (key.compare(QStringLiteral("ElementByteOrderMSB"), Qt::CaseInsensitive) == 0 ||
                   key.compare(QStringLiteral("BinaryDataByteOrderMSB"), Qt::CaseInsensitive) == 0) {
            bigEndian = (val.compare(QStringLiteral("True"), Qt::CaseInsensitive) == 0);
        } else if (key.compare(QStringLiteral("CompressedData"), Qt::CaseInsensitive) == 0) {
            compressed = (val.compare(QStringLiteral("True"), Qt::CaseInsensitive) == 0);
        } else if (key.compare(QStringLiteral("ElementSpacing"), Qt::CaseInsensitive) == 0) {
            const auto parts = val.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (!parts.isEmpty()) spacingMm = std::max(0.0, parts[0].toDouble());
        } else if (key.compare(QStringLiteral("ElementDataFile"), Qt::CaseInsensitive) == 0) {
            dataFile = val;
            if (dataFile.compare(QStringLiteral("LOCAL"), Qt::CaseInsensitive) == 0) {
                inlineDataPos = f.pos();
                break;
            }
        }
    }

    if (dimX <= 0 || dimY <= 0) {
        if (error) *error = QStringLiteral("MetaImage 缺少有效的 DimSize");
        return false;
    }

    RawImportOptions opts;
    opts.width = dimX;
    opts.height = dimY;
    opts.bigEndian = bigEndian;
    opts.pixelSpacingMm = spacingMm;
    opts.sliceIndex = (requestedSlice >= 0) ? std::clamp(requestedSlice, 0, dimZ - 1) : (dimZ / 2);

    if (elemType == QStringLiteral("MET_UCHAR")) opts.pixelType = RawPixelType::UInt8;
    else if (elemType == QStringLiteral("MET_USHORT")) opts.pixelType = RawPixelType::UInt16;
    else if (elemType == QStringLiteral("MET_SHORT")) opts.pixelType = RawPixelType::Int16;
    else if (elemType == "MET_CHAR")
        opts.pixelType = RawPixelType::Int8;
    else if (elemType == "MET_INT")
        opts.pixelType = RawPixelType::Int32;
    else if (elemType == "MET_UINT")
        opts.pixelType = RawPixelType::UInt32;
    else if (elemType == QStringLiteral("MET_FLOAT")) opts.pixelType = RawPixelType::Float32;
    else {
        if (error) *error = QStringLiteral("不支持的 MetaImage ElementType：%1").arg(elemType);
        return false;
    }

    QString targetPath = path;
    if (inlineDataPos >= 0) {
        opts.headerBytes = static_cast<int>(inlineDataPos);
    } else {
        // Security boundary (P1-14): strictly confine ElementDataFile to the .mhd
        // directory or its subdirectories. Reject absolute paths, drive prefixes,
        // UNC paths (\\server\share), NTFS ADS (:), and any '..' traversal or symlink escape.
        const QString normalizedRel = QString(dataFile).replace(QLatin1Char('\\'), QLatin1Char('/'));
        if (normalizedRel.isEmpty() ||
            normalizedRel.startsWith(QLatin1Char('/')) ||
            normalizedRel.contains(QLatin1Char(':')) ||
            QFileInfo(dataFile).isAbsolute()) {
            if (error) *error = QStringLiteral("MetaImage ElementDataFile 禁止绝对路径、UNC 或驱动器前缀");
            return false;
        }
        const QStringList segments = normalizedRel.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        if (segments.isEmpty()) {
            if (error) *error = QStringLiteral("MetaImage ElementDataFile 路径无效");
            return false;
        }
        for (const QString &seg : segments) {
            if (seg == QStringLiteral("..")) {
                if (error) *error = QStringLiteral("MetaImage ElementDataFile 禁止上级目录遍历（..）");
                return false;
            }
        }
        const QFileInfo headerInfo(path);
        const QString baseCanon = headerInfo.dir().canonicalPath().isEmpty()
                                      ? headerInfo.absolutePath()
                                      : headerInfo.dir().canonicalPath();
        const QString candidate = QDir::cleanPath(QDir(baseCanon).absoluteFilePath(normalizedRel));
        if (!isPathWithinDirectory(candidate, baseCanon)) {
            if (error) *error = QStringLiteral("MetaImage ElementDataFile 路径越界，已拒绝读取");
            return false;
        }
        const QFileInfo targetInfo(candidate);
        if (targetInfo.exists()) {
            const QString targetCanon = targetInfo.canonicalFilePath();
            if (!isPathWithinDirectory(targetCanon, baseCanon)) {
                if (error) *error = QStringLiteral("MetaImage ElementDataFile 符号链接目标越界，已拒绝读取");
                return false;
            }
            targetPath = targetCanon;
        } else {
            targetPath = candidate;
        }
        opts.headerBytes = 0;
    }

    if (compressed) {
        return ImageCodecRegistry::readCompressedMetaImage(path, out, opts.sliceIndex, error);
    }
    if (!loadRawBinaryImage(targetPath, opts, out, error)) return false;
    if (out->native) {
        auto a = std::make_shared<ImageDataDescriptor>(*out->native);
        a->spacing = geometry.spacing;
        a->axes = geometry.axes;
        a->origin = geometry.origin;
        a->positioned = hasOffset && hasAxes;
        a->shift(0, 0, opts.sliceIndex);
        out->native = a;
    }
    out->sliceCount = dimZ;
    out->sliceIndex = opts.sliceIndex;
    out->formatDescription = QStringLiteral("MetaImage %1 (Z %2/%3)")
                                 .arg(elemType).arg(opts.sliceIndex + 1).arg(dimZ);
    return true;
}

// ============================================================================
// 5. Industrial 8/16/32-bit Uncompressed Baseline TIFF Reader & Metadata Parser
// ============================================================================
enum class TiffLoadStatus {
    Loaded,
    UnsupportedFallback,
    Corrupt,
};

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

TiffLoadStatus tryLoadBaselineOrFloatTiff(const QString &path, LoadedCtImage *out,
                                          QString *error, bool metadataOnly = false,
                                          const QByteArray *prefetchedBytes = nullptr) {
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
        } else
            out->image = applyTiffOrientation(mapDoublesToGray16(vals, width, height), orientation);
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

} // namespace

QStringList supportedImageExtensions() {
    return {QStringLiteral("tif"), QStringLiteral("tiff"), QStringLiteral("png"),
            QStringLiteral("bmp"), QStringLiteral("jpg"), QStringLiteral("jpeg"),
            QStringLiteral("webp"), QStringLiteral("pgm"), QStringLiteral("ppm"),
            QStringLiteral("pbm"), QStringLiteral("dcm"), QStringLiteral("dicom"),
            QStringLiteral("ima"), QStringLiteral("nii"), QStringLiteral("gz"),
            QStringLiteral("mhd"), QStringLiteral("mha"),
            QStringLiteral("raw"), QStringLiteral("bin"), QStringLiteral("img"),
            QStringLiteral("vol")};
}

QStringList supportedRawExtensions() {
    return {QStringLiteral("raw"), QStringLiteral("bin"),
            QStringLiteral("img"), QStringLiteral("vol")};
}

bool isRawBinaryPath(const QString &path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    return supportedRawExtensions().contains(suffix);
}

bool isSupportedImagePath(const QString &path) {
    const QString lower = path.toLower();
    if (lower.endsWith(QStringLiteral(".nii.gz"))) return true;
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == QStringLiteral("gz")) return false;
    return supportedImageExtensions().contains(suffix);
}

QString openImageDialogFilter() {
    return QStringLiteral(
        "所有支持的 CT 与图像 (*.tif *.tiff *.png *.dcm *.dicom *.ima *.nii *.nii.gz *.mhd *.mha *.raw *.bin *.img *.vol *.bmp *.jpg *.jpeg *.webp *.pgm);;"
        "无损 TIFF 与工业/医学 CT (*.tif *.tiff *.dcm *.dicom *.ima *.nii *.nii.gz *.mhd *.mha *.raw *.bin *.img *.vol);;"
        "常规图像 (*.png *.bmp *.jpg *.jpeg *.webp *.pgm *.ppm);;"
        "所有文件 / 客户自定义格式 (*.*)");
}

QString saveImageDialogFilter() {
    return QStringLiteral(
        "无损 TIFF (*.tif *.tiff);;PNG (*.png);;"
        "BMP (*.bmp);;JPEG (*.jpg *.jpeg)");
}

bool loadRawBinaryForBatch(const QString &path,
                           const RawImportOptions &opts,
                           LoadedCtImage *out,
                           QString *error,
                           const BatchDecodeOptions &decodeOpts,
                           bool *outRoiApplied,
                           const QByteArray *prefetchedBytes) {
    if (outRoiApplied) *outRoiApplied = false;
    if (!out || opts.width <= 0 || opts.height <= 0 ||
        opts.headerBytes < 0 || opts.sliceIndex < 0) {
        if (error) *error = QStringLiteral("RAW 图像尺寸或偏移参数无效");
        return false;
    }
    QFile f(path);
    std::uint64_t fileSize64 = 0;
    const bool useMem = prefetchedBytes && !prefetchedBytes->isEmpty();
    if (useMem) {
        fileSize64 = static_cast<std::uint64_t>(prefetchedBytes->size());
    } else {
        if (!f.open(QIODevice::ReadOnly)) {
            if (error) *error = QStringLiteral("无法打开 RAW 文件：%1").arg(f.errorString());
            return false;
        }
        const qint64 fileSizeRaw = f.size();
        if (fileSizeRaw < 0) {
            if (error) *error = QStringLiteral("无法读取 RAW 文件大小");
            return false;
        }
        fileSize64 = static_cast<std::uint64_t>(fileSizeRaw);
    }
    if (unsigned(opts.pixelType) > 8)
        return false;
    const int elemBytes = pixelInfo(opts.pixelType).bytes;
    const auto label = QStringLiteral("RAW ") + pixelInfo(opts.pixelType).name;
    std::uint64_t pixelCount64 = 0;
    std::uint64_t sliceBytes64 = 0;
    std::uint64_t sliceOff64 = 0;
    std::uint64_t offset64 = 0;
    if (!checkedMulU64(static_cast<std::uint64_t>(opts.width),
                       static_cast<std::uint64_t>(opts.height), &pixelCount64) ||
        pixelCount64 == 0 || pixelCount64 > kMaxSingleFramePixels ||
        !checkedMulU64(pixelCount64, static_cast<std::uint64_t>(elemBytes), &sliceBytes64) ||
        sliceBytes64 > static_cast<std::uint64_t>((std::numeric_limits<qint64>::max)()) ||
        !checkedMulU64(static_cast<std::uint64_t>(opts.sliceIndex), sliceBytes64, &sliceOff64) ||
        !checkedAddU64(static_cast<std::uint64_t>(opts.headerBytes), sliceOff64, &offset64) ||
        offset64 > static_cast<std::uint64_t>((std::numeric_limits<qint64>::max)())) {
        if (error) *error = QStringLiteral("RAW 尺寸或切片偏移超出安全上限（256M 像素）");
        return false;
    }
    if (!sliceFits(offset64, sliceBytes64, fileSize64)) {
        if (error) {
            *error = QStringLiteral("RAW 文件字节数不足（偏移 %1 + 切片 %2 超出实际 %3 字节）")
                         .arg(offset64)
                         .arg(sliceBytes64)
                         .arg(fileSize64);
        }
        return false;
    }

    const bool applyRoi =
        decodeOpts.roi.isValid() && QRect(0, 0, opts.width, opts.height).contains(decodeOpts.roi) &&
        !(decodeOpts.roi.x() == 0 && decodeOpts.roi.y() == 0 &&
          decodeOpts.roi.width() == opts.width && decodeOpts.roi.height() == opts.height);

    if (useMem) {
        const auto *p = reinterpret_cast<const std::uint8_t *>(prefetchedBytes->constData() + offset64);
        out->native = applyRoi
                          ? unpackRoi(p, opts.width, 0, decodeOpts.roi, opts.pixelType, opts.bigEndian, 0, decodeOpts.computeStats)
                          : unpack(p, opts.width, opts.height, opts.pixelType, opts.bigEndian, 0, decodeOpts.computeStats);
    } else if (applyRoi) {
        const std::uint64_t rowBytes = static_cast<std::uint64_t>(opts.width) * static_cast<std::uint64_t>(elemBytes);
        const std::uint64_t roiOff = offset64 + static_cast<std::uint64_t>(decodeOpts.roi.y()) * rowBytes;
        const std::uint64_t roiSpanBytes = static_cast<std::uint64_t>(decodeOpts.roi.height()) * rowBytes;
        if (!f.seek(static_cast<qint64>(roiOff))) {
            if (error) *error = QStringLiteral("RAW 文件定位失败");
            return false;
        }
        const QByteArray buf = f.read(static_cast<qint64>(roiSpanBytes));
        if (static_cast<std::uint64_t>(buf.size()) < roiSpanBytes) {
            if (error) *error = QStringLiteral("RAW 像素读取不完整");
            return false;
        }
        out->native = unpackRoi(reinterpret_cast<const uchar *>(buf.constData()),
                                opts.width, decodeOpts.roi.y(), decodeOpts.roi,
                                opts.pixelType, opts.bigEndian, 0, decodeOpts.computeStats);
    } else {
        const qint64 sliceBytes = static_cast<qint64>(sliceBytes64);
        const qint64 offset = static_cast<qint64>(offset64);
        if (!f.seek(offset)) {
            if (error) *error = QStringLiteral("RAW 文件定位失败");
            return false;
        }
        const QByteArray buf = f.read(sliceBytes);
        if (buf.size() < sliceBytes) {
            if (error) *error = QStringLiteral("RAW 像素读取不完整");
            return false;
        }
        const auto *p = reinterpret_cast<const std::uint8_t *>(buf.constData());
        out->native = unpack(p, opts.width, opts.height, opts.pixelType, opts.bigEndian, 0, decodeOpts.computeStats);
    }
    if (!out->native)
        return false;
    if (opts.pixelSpacingMm > 0 || applyRoi) {
        auto a = std::make_shared<ImageDataDescriptor>(*out->native);
        if (opts.pixelSpacingMm > 0)
            a->spacing[0] = a->spacing[1] = opts.pixelSpacingMm;
        if (applyRoi) {
            a->shift(decodeOpts.roi.x(), decodeOpts.roi.y(), 0);
            if (outRoiApplied) *outRoiApplied = true;
        }
        out->native = a;
    }
    if (decodeOpts.buildDisplayImage)
        out->image = out->native->display();
    out->validBits = out->native->bits;
    out->formatDescription = label;
    out->pixelSpacingMm = std::max(0.0, opts.pixelSpacingMm);
    const std::uint64_t payload64 =
        fileSize64 >= static_cast<std::uint64_t>(opts.headerBytes)
            ? (fileSize64 - static_cast<std::uint64_t>(opts.headerBytes))
            : 0ULL;
    const std::uint64_t sliceCnt64 = std::max<std::uint64_t>(1ULL, payload64 / sliceBytes64);
    out->sliceCount = static_cast<int>(std::min<std::uint64_t>(
        sliceCnt64, static_cast<std::uint64_t>((std::numeric_limits<int>::max)())));
    out->sliceIndex = opts.sliceIndex;
    return decodeOpts.buildDisplayImage ? !out->image.isNull() : bool(out->native);
}

bool loadRawBinaryImage(const QString &path,
                        const RawImportOptions &opts,
                        LoadedCtImage *out,
                        QString *error) {
    BatchDecodeOptions decodeOpts;
    decodeOpts.buildDisplayImage = true;
    decodeOpts.computeStats = true;
    return loadRawBinaryForBatch(path, opts, out, error, decodeOpts, nullptr, nullptr);
}

std::vector<RawDimensionCandidate> guessRawImageDimensions(
    const QString &path,
    int headerBytes,
    RawPixelType pixelType,
    bool bigEndian) {
    std::vector<RawDimensionCandidate> results;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return results;
    const qint64 fileSize = f.size();
    const int safeHeader = std::max(0, headerBytes);
    const qint64 payload = std::max<qint64>(0, fileSize - safeHeader);
    if (unsigned(pixelType) > 8)
        return {};
    const int elemBytes = pixelInfo(pixelType).bytes;
    if (payload < elemBytes) return results;
    const qint64 totalPixels = payload / elemBytes;

    std::map<std::pair<int, int>, RawDimensionCandidate> bestMap;
    auto consider = [&](int w, int h, int baseScore, const QString &src) {
        if (w < 16 || h < 16 || w > 32768 || h > 32768) return;
        const qint64 framePx = static_cast<qint64>(w) * static_cast<qint64>(h);
        if (framePx <= 0 || framePx > totalPixels) return;
        const qint64 frameBytes = framePx * elemBytes;
        const bool exactOne = (payload == frameBytes);
        const bool exactMulti = (!exactOne && (payload % frameBytes) == 0);
        const qint64 slices = payload / frameBytes;
        if (slices <= 0 || slices > 65535) return;

        int score = baseScore;
        if (exactOne) score += 260;
        else if (exactMulti && slices <= 4096) score += 170;
        else if (exactMulti) score += 110;
        else return; // Header guesses must divide payload cleanly to avoid random false positives

        const double ratio = static_cast<double>(std::max(w, h)) / static_cast<double>(std::min(w, h));
        if (ratio <= 1.01) score += 28;
        else if (ratio <= 2.2) score += 18;
        else if (ratio <= 4.5) score += 8;
        else if (ratio > 12.0) score -= 40;

        if ((w % 16 == 0) && (h % 16 == 0)) score += 18;
        else if ((w % 8 == 0) && (h % 8 == 0)) score += 10;
        if (w >= 256 && h >= 256) score += 12;

        const auto key = std::make_pair(w, h);
        auto it = bestMap.find(key);
        if (it == bestMap.end() || score > it->second.score) {
            bestMap[key] = RawDimensionCandidate{w, h, static_cast<int>(slices), score, src};
        }
    };

    if (safeHeader > 0) {
        const int scanBytes = std::min<int>(safeHeader, 65536);
        const QByteArray header = f.read(scanBytes);
        const auto *h = reinterpret_cast<const std::uint8_t *>(header.constData());
        const int n = header.size();

        // 1) ASCII key-value or WxH patterns inside header
        QString ascii;
        ascii.reserve(n);
        for (int i = 0; i < n; ++i) {
            const char c = header[i];
            ascii.append((c >= 32 && c <= 126) || c == '\n' || c == '\r' || c == '\t'
                             ? QLatin1Char(c) : QLatin1Char(' '));
        }
        static const QRegularExpression wRe(
            QStringLiteral("(?:width|img_?w|cols|nx|sizex|x_?size)\\s*[:=]\\s*(\\d{2,5})"),
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression hRe(
            QStringLiteral("(?:height|img_?h|rows|ny|sizey|y_?size)\\s*[:=]\\s*(\\d{2,5})"),
            QRegularExpression::CaseInsensitiveOption);
        const auto wm = wRe.match(ascii);
        const auto hm = hRe.match(ascii);
        if (wm.hasMatch() && hm.hasMatch()) {
            consider(wm.captured(1).toInt(), hm.captured(1).toInt(), 200,
                     QStringLiteral("文件头文本字段 (WIDTH/HEIGHT)"));
        }
        static const QRegularExpression pairRe(QStringLiteral("\\b(\\d{2,5})\\s*[xX×]\\s*(\\d{2,5})\\b"));
        auto itPair = pairRe.globalMatch(ascii);
        while (itPair.hasNext()) {
            const auto m = itPair.next();
            consider(m.captured(1).toInt(), m.captured(2).toInt(), 180,
                     QStringLiteral("文件头文本尺寸 (%1×%2)").arg(m.captured(1), m.captured(2)));
        }

        // 2) Binary adjacent pairs inside skipped header bytes (prefer selected endianness)
        auto scanBinary = [&](bool be, int endianBonus) {
            const QString endTag = be ? QStringLiteral("BE") : QStringLiteral("LE");
            // Adjacent uint32/int32 pairs
            for (int off = 0; off + 8 <= n; off += 2) {
                const std::uint32_t a = readU32(h + off, be);
                const std::uint32_t b = readU32(h + off + 4, be);
                if (a >= 16 && a <= 32768 && b >= 16 && b <= 32768) {
                    const int alignBonus = (off % 4 == 0) ? 14 : 0;
                    consider(static_cast<int>(a), static_cast<int>(b),
                             140 + endianBonus + alignBonus,
                             QStringLiteral("头偏移 +%1 (int32 %2)").arg(off).arg(endTag));
                }
            }
            // Adjacent uint16 pairs
            for (int off = 0; off + 4 <= n; off += 2) {
                const std::uint16_t a = readU16(h + off, be);
                const std::uint16_t b = readU16(h + off + 2, be);
                if (a >= 16 && b >= 16) {
                    consider(static_cast<int>(a), static_cast<int>(b),
                             125 + endianBonus,
                             QStringLiteral("头偏移 +%1 (uint16 %2)").arg(off).arg(endTag));
                }
            }
            // uint32 pair separated by 1 field (e.g. W, depth/stride, H)
            for (int off = 0; off + 12 <= n; off += 4) {
                const std::uint32_t a = readU32(h + off, be);
                const std::uint32_t b = readU32(h + off + 8, be);
                if (a >= 32 && a <= 32768 && b >= 32 && b <= 32768) {
                    consider(static_cast<int>(a), static_cast<int>(b),
                             100 + endianBonus,
                             QStringLiteral("头偏移 +%1/+%2 (int32 %3)").arg(off).arg(off + 8).arg(endTag));
                }
            }
        };
        scanBinary(bigEndian, 25);
        scanBinary(!bigEndian, 0);
    }

    // 3) Payload-size fallbacks (exact square & common industrial detector resolutions)
    if (payload % elemBytes == 0) {
        const int side = static_cast<int>(std::llround(std::sqrt(static_cast<double>(totalPixels))));
        if (side >= 16 && static_cast<qint64>(side) * side == totalPixels) {
            consider(side, side, 70, QStringLiteral("载荷精确正方形推算"));
        }
        static const std::pair<int, int> kCommonDims[] = {
            {4343, 4343}, {3072, 3072}, {3072, 2400}, {2816, 2816}, {2560, 2560},
            {2048, 2048}, {2048, 1536}, {1536, 1536}, {1536, 1024}, {1024, 1024},
            {1024, 768},  {1000, 1000}, {768, 768},   {512, 512},   {256, 256}
        };
        for (const auto &[cw, ch] : kCommonDims) {
            consider(cw, ch, 50, QStringLiteral("常见探测器尺寸匹配"));
        }
    }

    results.reserve(bestMap.size());
    for (auto &[_, cand] : bestMap) {
        results.push_back(std::move(cand));
    }
    std::sort(results.begin(), results.end(), [](const RawDimensionCandidate &a, const RawDimensionCandidate &b) {
        if (a.score != b.score) return a.score > b.score;
        return static_cast<qint64>(a.width) * a.height > static_cast<qint64>(b.width) * b.height;
    });
    if (results.size() > 12) results.resize(12);
    return results;
}

static bool decodeFile(const QString &path,
                       LoadedCtImage *out,
                       QString *error,
                       int sliceIndex,
                       const BatchDecodeOptions &decodeOpts,
                       bool *outRoiApplied,
                       const QByteArray *prefetchedBytes) {
    if (outRoiApplied) *outRoiApplied = false;
    if (!out) return false;
    *out = LoadedCtImage{};
    const QString lower = path.toLower();
    const QString suffix = QFileInfo(path).suffix().toLower();

    if (suffix == QStringLiteral("dcm") || suffix == QStringLiteral("dicom") ||
        suffix == QStringLiteral("ima")) {
        return loadDicomImpl(path, out, error, sliceIndex, decodeOpts, outRoiApplied, prefetchedBytes);
    }
    if (suffix == QStringLiteral("nii") || lower.endsWith(QStringLiteral(".nii.gz"))) {
        return loadNifti(path, out, error, sliceIndex);
    }
    if (suffix == QStringLiteral("mhd") || suffix == QStringLiteral("mha")) {
        return loadMetaImage(path, out, error, sliceIndex);
    }
    if (suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff")) {
        const QRect *roiPtr = decodeOpts.roi.isValid() ? &decodeOpts.roi : nullptr;
        if (ImageCodecRegistry::readTiffEx(path, out, sliceIndex, roiPtr,
                                           !decodeOpts.buildDisplayImage,
                                           decodeOpts.computeStats,
                                           outRoiApplied,
                                           prefetchedBytes))
            return true;
        QString tiffErr;
        const TiffLoadStatus st = tryLoadBaselineOrFloatTiff(path, out, &tiffErr, false, prefetchedBytes);
        if (st == TiffLoadStatus::Loaded) {
            return true;
        }
        if (st == TiffLoadStatus::Corrupt) {
            if (error) *error = tiffErr.isEmpty() ? QStringLiteral("TIFF 文件损坏或偏移越界") : tiffErr;
            return false;
        }
    }

    QImageReader reader(path);
    reader.setAutoTransform(true);
    const QImage loaded = reader.read();
    if (!loaded.isNull()) {
        QImage normalized = loaded;
        if (loaded.format() == QImage::Format_RGBA64 || loaded.format() == QImage::Format_RGBX64 ||
            loaded.format() == QImage::Format_RGBA64_Premultiplied) {
            normalized = loaded.convertToFormat(QImage::Format_Grayscale16);
        } else if (loaded.format() != QImage::Format_Grayscale16 &&
                   loaded.format() != QImage::Format_Grayscale8) {
            normalized = loaded.convertToFormat(QImage::Format_Grayscale8);
        }
        out->image = normalized;
        out->validBits = (normalized.format() == QImage::Format_Grayscale16) ? 16 : 8;
        out->formatDescription = (normalized.format() == QImage::Format_Grayscale16)
                                     ? QStringLiteral("Mono16")
                                     : QStringLiteral("Mono8");
        if (suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff")) {
            (void)tryLoadBaselineOrFloatTiff(path, out, nullptr, true, prefetchedBytes);
            out->formatDescription = (normalized.format() == QImage::Format_Grayscale16)
                                         ? QStringLiteral("TIFF Mono%1").arg(out->validBits)
                                         : QStringLiteral("TIFF Mono8");
        }
        return true;
    }

    // Fallback: sniff DICOM without .dcm extension (common in PACS/CT exports!)
    if (prefetchedBytes && prefetchedBytes->size() >= 132 &&
        std::memcmp(prefetchedBytes->constData() + 128, "DICM", 4) == 0) {
        return loadDicomImpl(path, out, error, sliceIndex, decodeOpts, outRoiApplied, prefetchedBytes);
    }
    QFile sniff(path);
    if (sniff.open(QIODevice::ReadOnly)) {
        const QByteArray head = sniff.read(132);
        if (head.size() >= 132 && std::memcmp(head.constData() + 128, "DICM", 4) == 0) {
            return loadDicomImpl(path, out, error, sliceIndex, decodeOpts, outRoiApplied, prefetchedBytes);
        }
    }

    if (error) {
        *error = QStringLiteral("无法读取图像：%1").arg(reader.errorString());
    }
    return false;
}

bool loadCtImageForBatch(const QString &path,
                         LoadedCtImage *out,
                         QString *error,
                         int sliceIndex,
                         const BatchDecodeOptions &decodeOpts,
                         bool *outRoiApplied,
                         const QByteArray *prefetchedBytes) {
    if (!decodeFile(path, out, error, sliceIndex, decodeOpts, outRoiApplied, prefetchedBytes))
        return false;
    if (!out->native && !out->image.isNull() &&
        (out->image.format() == QImage::Format_Grayscale8 ||
         out->image.format() == QImage::Format_Grayscale16)) {
        auto d = std::make_shared<ImageDataDescriptor>();
        d->type =
            out->image.format() == QImage::Format_Grayscale8 ? RawPixelType::UInt8 : RawPixelType::UInt16;
        d->width = out->image.width();
        d->height = out->image.height();
        d->bits = out->validBits;
        d->counts = out->image;
        d->spacing[0] = d->spacing[1] = out->pixelSpacingMm;
        if (decodeOpts.computeStats) {
            const qint64 nPix = static_cast<qint64>(d->width) * d->height;
            d->finite = nPix;
            if (nPix > 0) {
                if (d->type == RawPixelType::UInt16) {
                    quint16 mn = 65535, mx = 0;
                    for (int y = 0; y < d->height; ++y) {
                        const auto *row = reinterpret_cast<const quint16 *>(d->counts.constScanLine(y));
                        for (int x = 0; x < d->width; ++x) {
                            const quint16 v = row[x];
                            if (v < mn) mn = v;
                            if (v > mx) mx = v;
                        }
                    }
                    d->low = static_cast<double>(mn);
                    d->high = static_cast<double>(mx);
                } else {
                    quint8 mn = 255, mx = 0;
                    for (int y = 0; y < d->height; ++y) {
                        const auto *row = d->counts.constScanLine(y);
                        for (int x = 0; x < d->width; ++x) {
                            const quint8 v = row[x];
                            if (v < mn) mn = v;
                            if (v > mx) mx = v;
                        }
                    }
                    d->low = static_cast<double>(mn);
                    d->high = static_cast<double>(mx);
                }
            }
        }
        out->native = d;
    }
    if (out->native)
        out->validBits = out->native->bits;
    return decodeOpts.buildDisplayImage ? !out->image.isNull() : bool(out->native);
}

bool loadCtImageFile(const QString &path, LoadedCtImage *out, QString *error, int sliceIndex) {
    BatchDecodeOptions opts;
    opts.buildDisplayImage = true;
    opts.computeStats = true;
    return loadCtImageForBatch(path, out, error, sliceIndex, opts, nullptr, nullptr);
}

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
    writeU16LE(hb + 2, 42);
    writeU32LE(hb + 4, ifdOffset);

    writeU16LE(hb + ifdOffset, numTags);
    std::uint32_t pos = ifdOffset + 2u;
    auto writeTag = [&](std::uint16_t tag, std::uint16_t type, std::uint32_t count, std::uint32_t valOrOff) {
        writeU16LE(hb + pos, tag);
        writeU16LE(hb + pos + 2, type);
        writeU32LE(hb + pos + 4, count);
        writeU32LE(hb + pos + 8, valOrOff);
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
    writeU32LE(hb + pos, 0u);                                      // Next IFD = 0

    writeU32LE(hb + xResOff, resNum);
    writeU32LE(hb + xResOff + 4, resDen);
    writeU32LE(hb + yResOff, resNum);
    writeU32LE(hb + yResOff + 4, resDen);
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

bool isCustomRawCandidatePath(const QString &path) {
    if (isRawBinaryPath(path)) return true;
    if (isSupportedImagePath(path)) return false;
    const QFileInfo fi(path);
    const QString ext = fi.suffix().toLower();
    static const QStringList kNonImageExts = {
        QStringLiteral("txt"), QStringLiteral("json"), QStringLiteral("csv"), QStringLiteral("xml"),
        QStringLiteral("ini"), QStringLiteral("cfg"), QStringLiteral("log"), QStringLiteral("md"),
        QStringLiteral("pdf"), QStringLiteral("db"), QStringLiteral("exe"), QStringLiteral("dll"),
        QStringLiteral("lib"), QStringLiteral("obj"), QStringLiteral("pdb"), QStringLiteral("bat"),
        QStringLiteral("cmd"), QStringLiteral("ps1"), QStringLiteral("py"), QStringLiteral("sh"),
        QStringLiteral("zip"), QStringLiteral("7z"), QStringLiteral("rar"), QStringLiteral("tar"),
        QStringLiteral("gz"), QStringLiteral("doc"), QStringLiteral("docx"), QStringLiteral("xls"),
        QStringLiteral("xlsx"), QStringLiteral("ppt"), QStringLiteral("pptx"), QStringLiteral("html"),
        QStringLiteral("htm"), QStringLiteral("js"), QStringLiteral("css"), QStringLiteral("h"),
        QStringLiteral("hpp"), QStringLiteral("c"), QStringLiteral("cpp"), QStringLiteral("cu"),
        QStringLiteral("cmake"), QStringLiteral("ts"), QStringLiteral("qm"), QStringLiteral("qrc"),
        QStringLiteral("qss"), QStringLiteral("svg"), QStringLiteral("lnk"), QStringLiteral("sys"),
        QStringLiteral("tmp")
    };
    if (!ext.isEmpty() && kNonImageExts.contains(ext)) return false;
    return true;
}

AutoRawDetectionResult detectCustomRawFormat(const QString &path, const RawImportOptions *hint) {
    AutoRawDetectionResult out;
    const QFileInfo fi(path);
    if (!fi.isFile()) return out;
    const qint64 fileBytes = fi.size();
    if (fileBytes < 16) return out;

    // 1. Check sibling or parent config.txt (common industrial CT scan metadata, e.g. 1263*1112, size0.099)
    int cfgW = 0, cfgH = 0;
    double cfgSpacing = 0.0;
    const QStringList cfgCandidates = {
        fi.dir().filePath(QStringLiteral("config.txt")),
        QDir(fi.dir().filePath(QStringLiteral(".."))).filePath(QStringLiteral("config.txt"))
    };
    for (const auto &cfgPath : cfgCandidates) {
        QFile cf(cfgPath);
        if (!cf.open(QIODevice::ReadOnly | QIODevice::Text)) continue;
        const QString text = QString::fromLocal8Bit(cf.read(8192));
        QRegularExpression dimRe(QStringLiteral(R"((\d{2,5})\s*[*xX×]\s*(\d{2,5}))"));
        if (auto m = dimRe.match(text); m.hasMatch()) {
            cfgW = m.captured(1).toInt();
            cfgH = m.captured(2).toInt();
        }
        QRegularExpression spRe(QStringLiteral(R"(size\s*[:=]?\s*([0-9]+(?:\.[0-9]+)?))"),
                                QRegularExpression::CaseInsensitiveOption);
        if (auto m = spRe.match(text); m.hasMatch()) {
            cfgSpacing = m.captured(1).toDouble();
        }
        if (cfgW > 0 && cfgH > 0) break;
    }

    if (cfgW > 0 && cfgH > 0) {
        const qint64 pixels = static_cast<qint64>(cfgW) * cfgH;
        QList<RawPixelType> typeOrder;
        if (hint) typeOrder << hint->pixelType;
        for (RawPixelType t : {RawPixelType::Float32, RawPixelType::UInt16, RawPixelType::UInt8}) {
            if (!typeOrder.contains(t)) typeOrder << t;
        }
        for (RawPixelType candType : typeOrder) {
            const qint64 payload = pixels * pixelInfo(candType).bytes;
            const qint64 hdr = fileBytes - payload;
            if (hdr >= 0 && hdr <= 65536 &&
                (hdr == 0 || hdr == 256 || hdr == 512 || hdr == 1024 || hdr == 2048 || hdr == 4096 || (hdr % 4 == 0))) {
                out.found = true;
                out.highConfidence = true;
                out.options.width = cfgW;
                out.options.height = cfgH;
                out.options.pixelType = candType;
                out.options.bigEndian = hint ? hint->bigEndian : false;
                out.options.headerBytes = static_cast<int>(hdr);
                out.options.pixelSpacingMm = cfgSpacing;
                out.summary = QStringLiteral("config.txt: %1×%2, %3, header=%4 B")
                                  .arg(cfgW).arg(cfgH)
                                  .arg(QString::fromLatin1(pixelInfo(candType).name))
                                  .arg(hdr);
                return out;
            }
        }
    }

    // 2. Probe header offsets + types via guessRawImageDimensions()
    QList<int> headers;
    if (hint && hint->headerBytes >= 0) headers << hint->headerBytes;
    for (int h : {256, 0, 512, 1024, 2048}) {
        if (!headers.contains(h)) headers << h;
    }
    QList<RawPixelType> types;
    if (hint) types << hint->pixelType;
    for (auto tp : {RawPixelType::Float32, RawPixelType::UInt16, RawPixelType::Int16, RawPixelType::UInt8}) {
        if (!types.contains(tp)) types << tp;
    }
    const bool bigEndian = hint ? hint->bigEndian : false;
    int bestScore = -1;
    for (int hdr : headers) {
        if (hdr < 0 || hdr >= fileBytes) continue;
        for (auto tp : types) {
            auto cands = guessRawImageDimensions(path, hdr, tp, bigEndian);
            if (!cands.empty() && cands.front().score > bestScore) {
                bestScore = cands.front().score;
                const QString &src = cands.front().source;
                const bool fromHeader = (hdr > 0) &&
                                        !src.contains(QStringLiteral("载荷")) &&
                                        !src.contains(QStringLiteral("常见探测器"));
                out.found = true;
                out.highConfidence = (fromHeader && bestScore >= 360 && cands.front().slices == 1);
                out.options.width = cands.front().width;
                out.options.height = cands.front().height;
                out.options.pixelType = tp;
                out.options.bigEndian = bigEndian;
                out.options.headerBytes = hdr;
                out.options.pixelSpacingMm = cfgSpacing;
                out.summary = QStringLiteral("%1×%2, %3, header=%4 B (%5)")
                                  .arg(out.options.width).arg(out.options.height)
                                  .arg(QString::fromLatin1(pixelInfo(tp).name))
                                  .arg(hdr)
                                  .arg(src);
            }
        }
    }
    return out;
}

} // namespace ct::io
