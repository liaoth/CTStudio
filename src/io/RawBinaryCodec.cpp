#include "io/CtImageCodecInternal.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryFile>
#include <QList>
#include <QRect>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace ct::io {

// QTemporaryFile::rename is a native rename without a copy fallback or replacement.
// Keep auto-removal enabled on every failure, including losing a concurrent publish.
bool detail::publishRawFile(const QString &path, const QByteArray &data, QString &error) {
    const QFileInfo target(path);
    QTemporaryFile staged(target.absolutePath() + QStringLiteral("/.ct-raw-XXXXXX"));
    if (!staged.open() || staged.write(data) != data.size() || !staged.flush() ||
        !staged.rename(target.absoluteFilePath())) {
        error = staged.errorString();
        return false;
    }
    staged.setAutoRemove(false);
    error.clear();
    return true;
}

bool loadRawBinaryImage(const QString &path,
                        const RawImportOptions &opts,
                        LoadedCtImage *out,
                        QString *error,
                        const ImageDecodeOptions &decodeOpts,
                        bool *outRoiApplied) {
    if (outRoiApplied) *outRoiApplied = false;
    if (!out || opts.width <= 0 || opts.height <= 0 ||
        opts.headerBytes < 0 || opts.sliceIndex < 0) {
        if (error) *error = QStringLiteral("RAW 图像尺寸或偏移参数无效");
        return false;
    }
    QFile f(path);
    std::uint64_t fileSize64 = 0;
    const QByteArray *prefetchedBytes = decodeOpts.prefetchedBytes;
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
    if (!detail::checkedMulU64(static_cast<std::uint64_t>(opts.width),
                               static_cast<std::uint64_t>(opts.height), &pixelCount64) ||
        pixelCount64 == 0 || pixelCount64 > detail::kMaxSingleFramePixels ||
        !detail::checkedMulU64(pixelCount64, static_cast<std::uint64_t>(elemBytes), &sliceBytes64) ||
        sliceBytes64 > static_cast<std::uint64_t>((std::numeric_limits<qint64>::max)()) ||
        !detail::checkedMulU64(static_cast<std::uint64_t>(opts.sliceIndex), sliceBytes64, &sliceOff64) ||
        !detail::checkedAddU64(static_cast<std::uint64_t>(opts.headerBytes), sliceOff64, &offset64) ||
        offset64 > static_cast<std::uint64_t>((std::numeric_limits<qint64>::max)())) {
        if (error) *error = QStringLiteral("RAW 尺寸或切片偏移超出安全上限（256M 像素）");
        return false;
    }
    if (!detail::sliceFits(offset64, sliceBytes64, fileSize64)) {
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
                          ? unpackRoi(p, opts.width, 0, decodeOpts.roi, opts.pixelType, opts.bigEndian, 0, decodeOpts.needsStats())
                          : unpack(p, opts.width, opts.height, opts.pixelType, opts.bigEndian, 0, decodeOpts.needsStats());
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
                                opts.pixelType, opts.bigEndian, 0, decodeOpts.needsStats());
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
        out->native = unpack(p, opts.width, opts.height, opts.pixelType, opts.bigEndian, 0, decodeOpts.needsStats());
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
    return loadRawBinaryImage(path, opts, out, error, ImageDecodeOptions{}, nullptr);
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
                const std::uint32_t a = detail::readU32(h + off, be);
                const std::uint32_t b = detail::readU32(h + off + 4, be);
                if (a >= 16 && a <= 32768 && b >= 16 && b <= 32768) {
                    const int alignBonus = (off % 4 == 0) ? 14 : 0;
                    consider(static_cast<int>(a), static_cast<int>(b),
                             140 + endianBonus + alignBonus,
                             QStringLiteral("头偏移 +%1 (int32 %2)").arg(off).arg(endTag));
                }
            }
            // Adjacent uint16 pairs
            for (int off = 0; off + 4 <= n; off += 2) {
                const std::uint16_t a = detail::readU16(h + off, be);
                const std::uint16_t b = detail::readU16(h + off + 2, be);
                if (a >= 16 && b >= 16) {
                    consider(static_cast<int>(a), static_cast<int>(b),
                             125 + endianBonus,
                             QStringLiteral("头偏移 +%1 (uint16 %2)").arg(off).arg(endTag));
                }
            }
            // uint32 pair separated by 1 field (e.g. W, depth/stride, H)
            for (int off = 0; off + 12 <= n; off += 4) {
                const std::uint32_t a = detail::readU32(h + off, be);
                const std::uint32_t b = detail::readU32(h + off + 8, be);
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
