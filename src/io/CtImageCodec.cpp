#include "io/CtImageCodec.h"
#include "io/CtImageCodecInternal.h"
#include "io/ImageCodecRegistry.h"

#include <QFile>
#include <QFileInfo>
#include <QImageReader>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>

namespace ct::io {

namespace detail {

QImage mapDoublesToGray16(const std::vector<double> &vals, int w, int h,
                          double *outMin, double *outMax) {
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

} // namespace detail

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

namespace {

bool decodeFile(const QString &path,
                LoadedCtImage *out,
                QString *error,
                int sliceIndex,
                const ImageDecodeOptions &decodeOpts,
                bool *outRoiApplied) {
    if (outRoiApplied) *outRoiApplied = false;
    if (!out) return false;
    *out = LoadedCtImage{};
    const QString lower = path.toLower();
    const QString suffix = QFileInfo(path).suffix().toLower();
    const QByteArray *prefetchedBytes = decodeOpts.prefetchedBytes;

    if (suffix == QStringLiteral("dcm") || suffix == QStringLiteral("dicom") ||
        suffix == QStringLiteral("ima")) {
        return detail::loadDicomImpl(path, out, error, sliceIndex, decodeOpts, outRoiApplied);
    }
    if (suffix == QStringLiteral("nii") || lower.endsWith(QStringLiteral(".nii.gz"))) {
        return detail::loadNifti(path, out, error, sliceIndex);
    }
    if (suffix == QStringLiteral("mhd") || suffix == QStringLiteral("mha")) {
        return detail::loadMetaImage(path, out, error, sliceIndex);
    }
    if (suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff")) {
        if (ImageCodecRegistry::readTiff(path, out, sliceIndex, decodeOpts, outRoiApplied))
            return true;
        QString tiffErr;
        const detail::TiffLoadStatus st =
            detail::tryLoadBaselineOrFloatTiff(path, out, &tiffErr, false, prefetchedBytes);
        if (st == detail::TiffLoadStatus::Loaded) {
            return true;
        }
        if (st == detail::TiffLoadStatus::Corrupt) {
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
            (void)detail::tryLoadBaselineOrFloatTiff(path, out, nullptr, true, prefetchedBytes);
            out->formatDescription = (normalized.format() == QImage::Format_Grayscale16)
                                         ? QStringLiteral("TIFF Mono%1").arg(out->validBits)
                                         : QStringLiteral("TIFF Mono8");
        }
        return true;
    }

    // Fallback: sniff DICOM without .dcm extension (common in PACS/CT exports!)
    if (prefetchedBytes && prefetchedBytes->size() >= 132 &&
        std::memcmp(prefetchedBytes->constData() + 128, "DICM", 4) == 0) {
        return detail::loadDicomImpl(path, out, error, sliceIndex, decodeOpts, outRoiApplied);
    }
    QFile sniff(path);
    if (sniff.open(QIODevice::ReadOnly)) {
        const QByteArray head = sniff.read(132);
        if (head.size() >= 132 && std::memcmp(head.constData() + 128, "DICM", 4) == 0) {
            return detail::loadDicomImpl(path, out, error, sliceIndex, decodeOpts, outRoiApplied);
        }
    }

    if (error) {
        *error = QStringLiteral("无法读取图像：%1").arg(reader.errorString());
    }
    return false;
}

} // namespace

bool loadCtImageFile(const QString &path,
                     LoadedCtImage *out,
                     QString *error,
                     int sliceIndex,
                     const ImageDecodeOptions &decodeOpts,
                     bool *outRoiApplied) {
    if (!decodeFile(path, out, error, sliceIndex, decodeOpts, outRoiApplied))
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
        if (decodeOpts.needsStats())
            computeNativeRange(d->counts, d->type, *d);
        out->native = d;
    }
    if (out->native)
        out->validBits = out->native->bits;
    return decodeOpts.buildDisplayImage ? !out->image.isNull() : bool(out->native);
}

bool loadCtImageFile(const QString &path, LoadedCtImage *out, QString *error, int sliceIndex) {
    return loadCtImageFile(path, out, error, sliceIndex, ImageDecodeOptions{}, nullptr);
}

} // namespace ct::io
