#include "io/CtImageCodecInternal.h"
#include "io/ImageCodecRegistry.h"

#include <QFile>
#include <QRect>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>

namespace ct::io::detail {
namespace {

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

} // namespace

bool loadDicomImpl(const QString &path,
                   LoadedCtImage *out,
                   QString *error,
                   int requestedSlice,
                   const ImageDecodeOptions &decodeOpts,
                   bool *outRoiApplied) {
    if (outRoiApplied) *outRoiApplied = false;
    QFile f(path);
    QByteArray ownedBytes;
    const QByteArray *bytesPtr = decodeOpts.prefetchedBytes;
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
        if (!f.seek(0)) {
            if (error) *error = QStringLiteral("无法重新定位 DICOM 文件开头进行完整读取");
            return false;
        }
        const QByteArray fullBytes = f.readAll();
        if (fullBytes.isEmpty()) {
            if (error) *error = QStringLiteral("DICOM 文件完整读取为空");
            return false;
        }
        out->metadata = QJsonObject{};
        ImageDecodeOptions fullOpts = decodeOpts;
        fullOpts.prefetchedBytes = &fullBytes;
        return loadDicomImpl(path, out, error, requestedSlice, fullOpts, outRoiApplied);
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
                              decodeOpts.needsStats());
        } else {
            if (!f.seek(static_cast<qint64>(frameAbsOff))) return false;
            const QByteArray fullFrame = f.read(static_cast<qint64>(frameBytes));
            if (static_cast<std::uint64_t>(fullFrame.size()) < frameBytes) return false;
            plane = unpack(reinterpret_cast<const uchar *>(fullFrame.constData()),
                           cols, rows, t, bigEndian, bitsStored, decodeOpts.needsStats());
        }
    } else {
        const std::uint8_t *framePtr = data + static_cast<std::size_t>(frameAbsOff);
        plane = applyRoi
                    ? unpackRoi(framePtr, cols, 0, decodeOpts.roi, t, bigEndian, bitsStored, decodeOpts.needsStats())
                    : unpack(framePtr, cols, rows, t, bigEndian, bitsStored, decodeOpts.needsStats());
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

} // namespace ct::io::detail
