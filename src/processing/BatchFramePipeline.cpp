#include "BatchExecutionInternal.h"
#include "CalibrationAlgorithms.h"
#include "FrequencyAndMultiImage.h"
#include "ItkAlgorithms.h"
#ifdef CT_CUDA_BATCH
#include "BatchCuda.h"
#endif

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <opencv2/imgproc.hpp>

namespace ct::proc::detail {
using namespace io;

bool isUnsignedOnlyAlgorithm(const QString &id) {
    return id == QStringLiteral("enhance.hist_eq") ||
           id == QStringLiteral("enhance.clahe") ||
           id == QStringLiteral("denoise.bm3d");
}

bool isRgbSupportedExtension(const QString &ext) {
    const QString e = ext.toLower();
    return e == QStringLiteral("png") || e == QStringLiteral("tif") || e == QStringLiteral("tiff") ||
           e == QStringLiteral("bmp") || e == QStringLiteral("jpg") || e == QStringLiteral("jpeg") ||
           e == QStringLiteral("webp");
}

int opencvColormapFromName(const QString &name) {
    const QString n = name.trimmed().toLower();
    if (n == QStringLiteral("hot")) return cv::COLORMAP_HOT;
    if (n == QStringLiteral("jet")) return cv::COLORMAP_JET;
    if (n == QStringLiteral("bone")) return cv::COLORMAP_BONE;
    if (n == QStringLiteral("viridis")) return cv::COLORMAP_VIRIDIS;
    if (n == QStringLiteral("inferno")) return cv::COLORMAP_INFERNO;
    if (n == QStringLiteral("turbo")) return cv::COLORMAP_TURBO;
    if (n == QStringLiteral("plasma")) return cv::COLORMAP_PLASMA;
    if (n == QStringLiteral("magma")) return cv::COLORMAP_MAGMA;
    if (n == QStringLiteral("cool")) return cv::COLORMAP_COOL;
    return -1;
}

cv::Mat doubles(const cv::Mat &m) {
    if (m.type() == CV_64FC1)
        return m;
    cv::Mat out;
    m.convertTo(out, CV_64F);
    return out;
}

QJsonArray triple(const std::array<double, 3> &v) {
    return {v[0], v[1], v[2]};
}


QRect safePartialDecodeRoi(const Frame &f, const BatchProcessingPlan &p) {
    if (p.cropLast || !p.proportionalBase.isEmpty())
        return {};
    const bool hasCalib = std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(), [](const auto &s) {
        return s.enabled && s.algorithmId.startsWith(QStringLiteral("calib."));
    });
    if (hasCalib)
        return {};
    const QRect roi = p.groupRegions.value(f.group, p.roi);
    return roi.isValid() && !roi.isEmpty() ? roi : QRect{};
}

LoadedCtImage decodeImageForBatch(const QString &path,
                                  const BatchProcessingPlan &p,
                                  int z,
                                  const QRect &partialRoi,
                                  const QByteArray *prefetchedBytes,
                                  bool *outRoiApplied) {
    if (outRoiApplied) *outRoiApplied = false;
    LoadedCtImage img;
    QString error;
    auto raw = p.raw;
    raw.sliceIndex = z;
    const auto opts = ImageDecodeOptions::forBatch(partialRoi, prefetchedBytes);
    const bool asRaw = BatchProcessingEngine::isCustomRawPath(path, p);
    const bool ok = asRaw ? loadRawBinaryImage(path, raw, &img, &error, opts, outRoiApplied)
                          : loadCtImageFile(path, &img, &error, z, opts, outRoiApplied);
    require(ok, error);
    if (!img.native && img.image.isGrayscale()) {
        auto d = std::make_shared<ImageDataDescriptor>();
        d->counts = img.image.convertToFormat(QImage::Format_Grayscale8);
        d->width = d->counts.width();
        d->height = d->counts.height();
        d->type = Type::UInt8;
        d->bits = 8;
        img.native = d;
    }
    require(bool(img.native), QStringLiteral("Expected a supported monochrome image"));
    require(z >= 0 && z < img.sliceCount, QStringLiteral("Slice out of bounds"));
    return img;
}

LoadedCtImage decodeImage(const QString &path, const BatchProcessingPlan &p, int z) {
    LoadedCtImage img;
    QString error;
    auto raw = p.raw;
    raw.sliceIndex = z;
    const ImageDecodeOptions fullOpts; // buildDisplayImage=true, computeStats=true for preview/UI
    const bool asRaw = BatchProcessingEngine::isCustomRawPath(path, p);
    const bool ok = asRaw ? loadRawBinaryImage(path, raw, &img, &error, fullOpts, nullptr)
                          : loadCtImageFile(path, &img, &error, z, fullOpts, nullptr);
    require(ok, error);
    if (!img.native && img.image.isGrayscale()) {
        auto d = std::make_shared<ImageDataDescriptor>();
        d->counts = img.image.convertToFormat(QImage::Format_Grayscale8);
        d->width = d->counts.width();
        d->height = d->counts.height();
        d->type = Type::UInt8;
        d->bits = 8;
        computeNativeRange(d->counts, d->type, *d);
        img.native = d;
    }
    require(bool(img.native), QStringLiteral("Expected a supported monochrome image"));
    require(z >= 0 && z < img.sliceCount, QStringLiteral("Slice out of bounds"));
    return img;
}

bool computeEffectiveRoi(const Frame &f,
                         const BatchProcessingPlan &p,
                         int width,
                         int height,
                         QRect *outRoi,
                         bool *outSkipped,
                         QString *outError) {
    const QRect bounds(0, 0, width, height);
    QRect roi = p.groupRegions.value(f.group, p.roi);
    if (roi.isNull()) {
        *outRoi = bounds;
        *outSkipped = false;
        return true;
    }
    if (!p.proportionalBase.isEmpty() && p.proportionalBase.width() > 0 && p.proportionalBase.height() > 0) {
        const double sx = double(width) / p.proportionalBase.width();
        const double sy = double(height) / p.proportionalBase.height();
        roi = QRect(qRound(roi.x() * sx), qRound(roi.y() * sy),
                    qRound(roi.width() * sx), qRound(roi.height() * sy));
    }
    if (roi.isValid() && bounds.contains(roi)) {
        *outRoi = roi;
        *outSkipped = false;
        return true;
    }
    const auto mode = p.effectiveOutOfBoundsMode();
    if (mode == OutOfBoundsMode::Clip) {
        const QRect clipped = roi.intersected(bounds);
        if (clipped.isValid() && !clipped.isEmpty()) {
            *outRoi = clipped;
            *outSkipped = false;
            return true;
        }
    }
    if (mode == OutOfBoundsMode::Skip) {
        *outRoi = roi;
        *outSkipped = true;
        return true;
    }
    if (outError)
        *outError = QStringLiteral("ROI outside source");
    return false;
}

cv::Mat descriptorToMat(const ImageDataDescriptor &d) {
    if (!d.counts.isNull()) {
        return cv::Mat(d.height, d.width, d.type == Type::UInt8 ? CV_8U : CV_16U,
                       const_cast<uchar *>(d.counts.constBits()), d.counts.bytesPerLine());
    }
    if (d.type == Type::Float32 && !d.storage.isEmpty()) {
        return cv::Mat(d.height, d.width, CV_32F,
                       const_cast<char *>(d.storage.constData())).clone();
    }
    cv::Mat m(d.height, d.width, CV_64F);
    for (int y = 0; y < d.height; ++y) {
        auto *row = m.ptr<double>(y);
        for (int x = 0; x < d.width; ++x)
            row[x] = d.value(x, y);
    }
    return m;
}

void computeRangeCpu(Frame &f, const cv::Mat &m) {
    auto &g = f.g;
    g.low = g.high = 0;
    g.invalid = g.finite = 0;
    if (m.channels() == 3) {
        g.low = 0.0;
        g.high = 255.0;
        g.finite = static_cast<qint64>(m.total());
        g.invalid = 0;
        f.invalid = 0;
        return;
    }
    if (m.type() == CV_8U) {
        const qint64 n = static_cast<qint64>(m.rows) * m.cols;
        g.finite = n;
        if (n > 0) {
            uchar mn = 255, mx = 0;
            for (int y = 0; y < m.rows; ++y) {
                const auto *p = m.ptr<uchar>(y);
                for (int x = 0; x < m.cols; ++x) {
                    const uchar v = p[x];
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
            }
            g.low = static_cast<double>(mn);
            g.high = static_cast<double>(mx);
        }
    } else if (m.type() == CV_16U) {
        const qint64 n = static_cast<qint64>(m.rows) * m.cols;
        g.finite = n;
        if (n > 0) {
            quint16 mn = 65535, mx = 0;
            for (int y = 0; y < m.rows; ++y) {
                const auto *p = m.ptr<quint16>(y);
                for (int x = 0; x < m.cols; ++x) {
                    const quint16 v = p[x];
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
            }
            g.low = static_cast<double>(mn);
            g.high = static_cast<double>(mx);
        }
    } else if (m.type() == CV_32F) {
        for (int y = 0; y < m.rows; ++y) {
            const auto *p = m.ptr<float>(y);
            for (int x = 0; x < m.cols; ++x)
                g.observe(static_cast<double>(p[x]));
        }
    } else {
        const auto data = doubles(m);
        for (int y = 0; y < data.rows; ++y) {
            const auto *p = data.ptr<double>(y);
            for (int x = 0; x < data.cols; ++x)
                g.observe(p[x]);
        }
    }
    f.invalid = g.invalid;
}

cv::Mat applyDisplayMappingStep(const cv::Mat &src,
                                const FilterParameterMap &params,
                                bool *outIsRgb24) {
    const bool autoRange = params.value(QStringLiteral("autoRange"), true).toBool();
    double wc = params.value(QStringLiteral("windowCenter"), 32768.0).toDouble();
    double ww = params.value(QStringLiteral("windowWidth"), 65535.0).toDouble();
    const double gamma = std::clamp(params.value(QStringLiteral("gamma"), 1.0).toDouble(), 0.1, 5.0);
    const bool invert = params.value(QStringLiteral("invert"), false).toBool();
    const QString pseudo = params.value(QStringLiteral("pseudocolor"), QStringLiteral("none")).toString();

    const cv::Mat data = doubles(src);
    double low = wc - ww * 0.5;
    double high = wc + ww * 0.5;
    if (autoRange || !(high > low) || !std::isfinite(low) || !std::isfinite(high)) {
        double mn = std::numeric_limits<double>::infinity();
        double mx = -std::numeric_limits<double>::infinity();
        for (int y = 0; y < data.rows; ++y) {
            const auto *row = data.ptr<double>(y);
            for (int x = 0; x < data.cols; ++x) {
                if (std::isfinite(row[x])) {
                    mn = std::min(mn, row[x]);
                    mx = std::max(mx, row[x]);
                }
            }
        }
        if (std::isfinite(mn) && std::isfinite(mx)) {
            low = mn;
            high = mx;
        } else {
            low = 0.0;
            high = 1.0;
        }
    }

    cv::Mat gray8(data.rows, data.cols, CV_8UC1);
    const double span = high - low;
    const double invGamma = (std::abs(gamma - 1.0) > 1e-6) ? (1.0 / gamma) : 1.0;
    for (int y = 0; y < data.rows; ++y) {
        const auto *s = data.ptr<double>(y);
        auto *d = gray8.ptr<uchar>(y);
        for (int x = 0; x < data.cols; ++x) {
            double norm = 0.0;
            if (std::isfinite(s[x]) && span > 0.0)
                norm = std::clamp((s[x] - low) / span, 0.0, 1.0);
            if (invGamma != 1.0)
                norm = std::pow(norm, invGamma);
            if (invert)
                norm = 1.0 - norm;
            d[x] = static_cast<uchar>(std::clamp(std::round(norm * 255.0), 0.0, 255.0));
        }
    }

    const int cmap = opencvColormapFromName(pseudo);
    if (cmap >= 0) {
        cv::Mat bgr, rgb;
        cv::applyColorMap(gray8, bgr, cmap);
        cv::cvtColor(bgr, rgb, cv::COLOR_BGR2RGB);
        if (outIsRgb24)
            *outIsRgb24 = true;
        return rgb;
    }
    if (outIsRgb24)
        *outIsRgb24 = false;
    return gray8;
}

Type targetTypeForFrame(const BatchProcessingPlan &p, const Frame &f) {
    if (f.isRgb24) {
        require(isRgbSupportedExtension(p.extension),
                QStringLiteral("Pseudocolor RGB export requires PNG, TIFF, BMP, JPEG or WebP"));
        return Type::UInt8;
    }
    auto type = p.target == -1 ? f.g.type : Type(p.target);
    if (p.target == -1 && pixelInfo(type).bytes == 3 && !isRawBinaryPath(QStringLiteral("out.") + p.extension))
        type = type == Type::Int24 ? Type::Int32 : Type::UInt32;
    require(ImageCodecRegistry::supports(p.extension, type),
            QStringLiteral("Incompatible pixel type: ") + QString::fromLatin1(pixelInfo(type).name));
    return type;
}

bool willApplyBitDepthMapping(const BatchProcessingPlan &p, Type srcType, Type dstType) {
    const auto info = pixelInfo(dstType);
    return p.mapping != Mapping::Preserve && dstType != Type::Float32 &&
           (p.mapping == Mapping::Custom ||
            (srcType != dstType &&
             !(pixelInfo(srcType).bytes == 3 && info.bytes == 4 &&
               pixelInfo(srcType).negative == info.negative)));
}

bool prepareFrameGeometryAndRoi(Frame &f,
                                const BatchProcessingPlan &p,
                                const io::ImageDataDescriptor &d,
                                bool roiAlreadyApplied,
                                const QRect &appliedRoi,
                                io::ImageDataDescriptor *outGeom,
                                QRect *outRoi,
                                bool *outSkipped) {
    io::ImageDataDescriptor g = d;
    g.storage.clear();
    g.counts = {};
    if (p.manualGeometry) {
        g.spacing = p.spacing;
        g.positioned = true;
        g.origin = {0, 0, 0};
        g.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        if (roiAlreadyApplied && appliedRoi.isValid())
            g.shift(appliedRoi.x(), appliedRoi.y(), 0);
    }
    if (f.z && (p.manualGeometry || BatchProcessingEngine::isCustomRawPath(f.path, p)))
        g.shift(0, 0, f.z);

    QRect roi;
    bool skipped = false;
    QString roiErr;
    if (roiAlreadyApplied) {
        roi = QRect(0, 0, d.width, d.height);
    } else {
        require(computeEffectiveRoi(f, p, d.width, d.height, &roi, &skipped, &roiErr), roiErr);
    }
    if (outGeom) *outGeom = std::move(g);
    if (outRoi) *outRoi = roi;
    if (outSkipped) *outSkipped = skipped;
    return !skipped;
}

cv::Mat prepareCpu(Frame &f,
                   const BatchProcessingPlan &p,
                   const LoadedCtImage &image,
                   BatchControl &control,
                   bool roiAlreadyApplied,
                   const QRect &appliedRoi) {
    const auto &d = *image.native;
    auto &g = f.g;
    f.source = d.type;
    f.isRgb24 = false;
    f.skipped = false;

    QRect roi;
    bool skipped = false;
    if (!prepareFrameGeometryAndRoi(f, p, d, roiAlreadyApplied, appliedRoi, &g, &roi, &skipped)) {
        f.skipped = true;
        return {};
    }

    cv::Mat m = descriptorToMat(d);
    const cv::Rect r(roi.x(), roi.y(), roi.width(), roi.height());
    auto crop = [&] {
        require(r.x + r.width <= m.cols && r.y + r.height <= m.rows, QStringLiteral("ROI outside result"));
        m = m(r).clone();
        g.shift(r.x, r.y, 0);
    };

    bool deferCrop =
        !roiAlreadyApplied && !p.cropLast &&
        std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(), [](const auto &step) {
            return step.enabled && step.algorithmId.startsWith(QStringLiteral("calib."));
        });
    if (!roiAlreadyApplied && !p.cropLast && !deferCrop &&
        (r.x != 0 || r.y != 0 || r.width != m.cols || r.height != m.rows))
        crop();

    FilterExecutionContext ctx;
    ctx.cancel = &control.cancel;
    ctx.skipQImageCopy = true;

    for (const auto &step : p.recipe.steps) {
        if (!step.enabled)
            continue;
        check(control);
        if (deferCrop && !step.algorithmId.startsWith(QStringLiteral("calib."))) {
            crop();
            deferCrop = false;
        }
        if (step.algorithmId == QStringLiteral("rotate90")) {
            m = m.clone();
            cv::rotate(m, m, cv::ROTATE_90_CLOCKWISE);
            g.shift(0, m.cols - 1, 0);
            for (int j = 0; j < 3; ++j) {
                std::swap(g.axes[j], g.axes[3 + j]);
                g.axes[j] *= -1;
            }
            std::swap(g.spacing[0], g.spacing[1]);
            continue;
        }
        if (step.algorithmId == QStringLiteral("display.map")) {
            bool rgb = false;
            m = applyDisplayMappingStep(m, step.params, &rgb);
            f.isRgb24 = rgb;
            g.type = Type::UInt8;
            g.bits = 8;
            g.slope = 1.0;
            g.intercept = 0.0;
            continue;
        }
        require(!f.isRgb24, QStringLiteral("Monochrome filter cannot follow pseudocolor display mapping"));
        auto alg = ImageFilterRegistry::instance().find(step.algorithmId);
        require(bool(alg), QStringLiteral("Unknown filter: ") + step.algorithmId);

        // Signed & wide integer policy (Q6 Option 1)
        if (isUnsignedOnlyAlgorithm(step.algorithmId)) {
            require(g.type == Type::UInt8 || g.type == Type::UInt16,
                    QStringLiteral("Algorithm %1 requires unsigned 8/16-bit input (got %2). Convert bit depth explicitly first.")
                        .arg(step.algorithmId, QString::fromLatin1(pixelInfo(g.type).name)));
        }
        if (m.depth() == CV_64F) {
            if (g.type == Type::Int32 || g.type == Type::UInt32) {
                f.notes = QStringLiteral("32-bit integer promoted to Float32 for filtering");
            }
            m.convertTo(m, CV_32F);
        }

        auto result = alg->execute(alg->isInputReadOnly() ? m : m.clone(), step.params, ctx);
        require(result.ok && !result.outputMat.empty(), result.errorMessage);
        m = result.outputMat;
        require(m.type() == CV_16U || m.type() == CV_8U || m.type() == CV_32F,
                QStringLiteral("Unsupported filter result"));
        g.type = m.type() == CV_16U ? Type::UInt16 : m.type() == CV_8U ? Type::UInt8 : Type::Float32;
        g.bits = pixelInfo(g.type).bytes * 8;
        g.slope = 1.0;
        g.intercept = 0.0;
    }

    if (p.cropLast || deferCrop) {
        if (r.x != 0 || r.y != 0 || r.width != m.cols || r.height != m.rows)
            crop();
    }
    g.width = m.cols;
    g.height = m.rows;
    return m.u && m.isContinuous() ? m : m.clone();
}

QByteArray convertCpu(Frame &f,
                      const BatchProcessingPlan &p,
                      const cv::Mat &source,
                      double low,
                      double high) {
    if (f.isRgb24) {
        f.mapped = true;
        f.low = 0.0;
        f.high = 255.0;
        cv::Mat cont = source.isContinuous() ? source : source.clone();
        return QByteArray(reinterpret_cast<const char *>(cont.data),
                          static_cast<qsizetype>(cont.total() * cont.elemSize()));
    }
    const auto t = targetTypeForFrame(p, f);
    const auto info = pixelInfo(t);
    const bool mapped = willApplyBitDepthMapping(p, f.g.type, t);
    if (p.mapping == Mapping::PerSlice) {
        low = f.g.low;
        high = f.g.high;
    } else if (p.mapping == Mapping::Custom) {
        low = p.low;
        high = p.high;
    }
    if (!mapped) {
        low = f.g.low;
        high = f.g.high;
    }
    f.low = low;
    f.high = high;
    auto &g = f.g;
    if (g.type != t || mapped) {
        g.bits = info.bytes * 8;
        g.type = t;
    }
    f.mapped = mapped;
    const double mn = g.minimum(), mx = g.maximum();
    if (mapped && high > low) {
        const double scale = (high - low) / (mx - mn);
        g.intercept += g.slope * (low - scale * mn);
        g.slope *= scale;
    }

    // Fast path for unmapped native copy (UInt8 -> UInt8, UInt16 -> UInt16, Float32 -> Float32)
    if (!mapped && ((t == Type::UInt8 && source.type() == CV_8U) ||
                    (t == Type::UInt16 && source.type() == CV_16U) ||
                    (t == Type::Float32 && source.type() == CV_32F))) {
        cv::Mat cont = source.isContinuous() ? source : source.clone();
        return QByteArray(reinterpret_cast<const char *>(cont.data),
                          static_cast<qsizetype>(cont.total() * info.bytes));
    }

    // Vectorizable direct fast path for Float32 -> UInt16 / UInt8 linear mapping (avoids CV_64F temp & byte shifts)
    if (mapped && source.type() == CV_32F && high > low &&
        (t == Type::UInt16 || t == Type::UInt8)) {
        const qsizetype nPix = static_cast<qsizetype>(source.rows) * source.cols;
        QByteArray out(nPix * info.bytes, Qt::Uninitialized);
        const double span = high - low;
        qint64 clipped = 0;
        if (t == Type::UInt16) {
            auto *dst16 = reinterpret_cast<quint16 *>(out.data());
            for (int y = 0; y < source.rows; ++y) {
                const float *row = source.ptr<float>(y);
                quint16 *drow = dst16 + static_cast<qsizetype>(y) * source.cols;
                for (int x = 0; x < source.cols; ++x) {
                    const double v = static_cast<double>(row[x]);
                    if (!std::isfinite(v)) {
                        drow[x] = 0;
                    } else {
                        if (v < low || v > high) ++clipped;
                        const double norm = std::clamp((v - low) / span, 0.0, 1.0);
                        drow[x] = static_cast<quint16>(std::round(norm * 65535.0));
                    }
                }
            }
        } else {
            auto *dst8 = reinterpret_cast<uchar *>(out.data());
            for (int y = 0; y < source.rows; ++y) {
                const float *row = source.ptr<float>(y);
                uchar *drow = dst8 + static_cast<qsizetype>(y) * source.cols;
                for (int x = 0; x < source.cols; ++x) {
                    const double v = static_cast<double>(row[x]);
                    if (!std::isfinite(v)) {
                        drow[x] = 0;
                    } else {
                        if (v < low || v > high) ++clipped;
                        const double norm = std::clamp((v - low) / span, 0.0, 1.0);
                        drow[x] = static_cast<uchar>(std::round(norm * 255.0));
                    }
                }
            }
        }
        f.clipped = clipped;
        return out;
    }

    const auto data = doubles(source);
    QByteArray out(static_cast<qsizetype>(data.total()) * info.bytes, Qt::Uninitialized);
    auto *dst = out.data();
    qint64 clipped = 0;
    for (int y = 0; y < data.rows; ++y) {
        const auto *row = data.ptr<double>(y);
        for (int x = 0; x < data.cols; ++x) {
            double v = row[x];
            quint32 u = 0;
            if (t == Type::Float32) {
                u = std::bit_cast<quint32>(float(v));
            } else {
                if (!std::isfinite(v)) {
                    v = 0.0;
                } else if (mapped) {
                    if (v < low || v > high)
                        ++clipped;
                    v = high > low ? mn + std::clamp((v - low) / (high - low), 0.0, 1.0) * (mx - mn) : 0.0;
                } else {
                    if (v < mn || v > mx)
                        ++clipped;
                }
                u = static_cast<quint32>(static_cast<qint64>(std::round(std::clamp(v, mn, mx))));
            }
            for (int k = 0; k < info.bytes; ++k)
                *dst++ = static_cast<char>(u >> (k * 8));
        }
    }
    f.clipped = clipped;
    return out;
}

// Zero-copy direct pass-through for pure format conversion & ROI cropping (no recipe steps,
// no bit-depth mapping, same pixel type, non-24-bit). Bypasses cv::Mat & CV_64F completely.
bool tryDirectNativeConvert(Frame &f,
                            const BatchProcessingPlan &p,
                            const LoadedCtImage &image,
                            bool roiAlreadyApplied,
                            const QRect &appliedRoi,
                            QByteArray *outBytes) {
    if (!outBytes || !image.native)
        return false;
    const auto &d = *image.native;
    const auto dstType = p.target == -1
                             ? (pixelInfo(d.type).bytes == 3 && !isRawBinaryPath(QStringLiteral("out.") + p.extension)
                                    ? (d.type == Type::Int24 ? Type::Int32 : Type::UInt32)
                                    : d.type)
                             : Type(p.target);
    if (dstType != d.type || willApplyBitDepthMapping(p, d.type, dstType))
        return false;
    const auto info = pixelInfo(d.type);
    if (info.bytes == 3)
        return false;
    require(ImageCodecRegistry::supports(p.extension, dstType),
            QStringLiteral("Incompatible pixel type: ") + QString::fromLatin1(info.name));

    auto &g = f.g;
    g = d;
    g.storage.clear();
    g.counts = {};
    f.source = d.type;
    f.isRgb24 = false;
    f.skipped = false;
    if (p.manualGeometry) {
        g.spacing = p.spacing;
        g.positioned = true;
        g.origin = {0, 0, 0};
        g.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        if (roiAlreadyApplied && appliedRoi.isValid())
            g.shift(appliedRoi.x(), appliedRoi.y(), 0);
    }
    if (f.z && (p.manualGeometry || BatchProcessingEngine::isCustomRawPath(f.path, p)))
        g.shift(0, 0, f.z);

    QRect roi;
    bool skipped = false;
    QString roiErr;
    if (roiAlreadyApplied) {
        roi = QRect(0, 0, d.width, d.height);
    } else {
        require(computeEffectiveRoi(f, p, d.width, d.height, &roi, &skipped, &roiErr), roiErr);
        if (skipped) {
            f.skipped = true;
            return true;
        }
        if (roi.x() != 0 || roi.y() != 0)
            g.shift(roi.x(), roi.y(), 0);
    }

    const int outW = roi.width();
    const int outH = roi.height();
    const qsizetype dstRowBytes = qsizetype(outW) * info.bytes;
    QByteArray out(dstRowBytes * outH, Qt::Uninitialized);
    if (!d.counts.isNull()) {
        const qsizetype xOff = qsizetype(roi.x()) * info.bytes;
        for (int y = 0; y < outH; ++y) {
            const uchar *srcRow = d.counts.constScanLine(roi.y() + y) + xOff;
            std::memcpy(out.data() + qsizetype(y) * dstRowBytes, srcRow, static_cast<std::size_t>(dstRowBytes));
        }
    } else {
        const qsizetype srcRowBytes = qsizetype(d.width) * d.stride();
        const qsizetype xOff = qsizetype(roi.x()) * d.stride();
        if (roi.x() == 0 && outW == d.width && d.stride() == info.bytes) {
            std::memcpy(out.data(),
                        d.storage.constData() + qsizetype(roi.y()) * srcRowBytes,
                        static_cast<std::size_t>(dstRowBytes * outH));
        } else {
            for (int y = 0; y < outH; ++y) {
                const char *srcRow = d.storage.constData() + qsizetype(roi.y() + y) * srcRowBytes + xOff;
                std::memcpy(out.data() + qsizetype(y) * dstRowBytes, srcRow, static_cast<std::size_t>(dstRowBytes));
            }
        }
    }

    g.width = outW;
    g.height = outH;
    computeNativeRange(out.constData(), qint64(outW) * outH, d.type, g);
    f.low = g.low;
    f.high = g.high;
    f.invalid = g.invalid;
    f.clipped = 0;
    f.mapped = false;
    f.backend = QStringLiteral("CPU (zero-copy)");
    *outBytes = std::move(out);
    return true;
}

double slicePosition(const Frame &f) {
    double s = 0.0;
    for (int i = 0; i < 3; ++i)
        s += f.g.axes[6 + i] * f.g.origin[i];
    return s;
}

QJsonObject buildFrameDetailJson(const Frame &f, const QString &recoveredFrom, qint64 totalMs) {
    QJsonObject obj{
        {QStringLiteral("input"), f.path},
        {QStringLiteral("slice"), f.z},
        {QStringLiteral("output"), f.skipped ? QString() : f.relOutput},
        {QStringLiteral("recoveredFrom"), recoveredFrom},
        {QStringLiteral("source"), QString::fromLatin1(pixelInfo(f.source).name)},
        {QStringLiteral("target"), f.isRgb24 ? QStringLiteral("RGB24") : QString::fromLatin1(pixelInfo(f.g.type).name)},
        {QStringLiteral("validBits"), f.g.bits},
        {QStringLiteral("measuredMin"), f.g.low},
        {QStringLiteral("measuredMax"), f.g.high},
        {QStringLiteral("mapped"), f.mapped},
        {QStringLiteral("skipped"), f.skipped},
        {QStringLiteral("constant"), f.g.finite && f.g.low == f.g.high},
        {QStringLiteral("low"), f.low},
        {QStringLiteral("high"), f.high},
        {QStringLiteral("invalid"), f.invalid},
        {QStringLiteral("clipped"), f.clipped},
        {QStringLiteral("origin"), triple(f.g.origin)},
        {QStringLiteral("spacing"), triple(f.g.spacing)},
        {QStringLiteral("slope"), f.g.slope},
        {QStringLiteral("intercept"), f.g.intercept},
        {QStringLiteral("backend"), f.backend},
        {QStringLiteral("ms"), totalMs}
    };
    if (!f.notes.isEmpty())
        obj.insert(QStringLiteral("notes"), f.notes);
    if (f.skipped)
        obj.insert(QStringLiteral("error"), QStringLiteral("ROI outside source (skipped)"));
    return obj;
}

void processUnitTwoStage(Unit &unit,
                         const BatchProcessingPlan &p,
                         BatchControl &control,
                         QSemaphore &reads,
                         QSemaphore &writes,
                         qint64 limit,
                         bool writeCacheToDisk,
                         bool keepInMemory,
                         const QByteArray *prefetchedSingle,
                         InMemorySpillTracker *spillTracker) {
    auto &frames = unit.frames;
    FilterExecutionContext ctx;
    ctx.cancel = &control.cancel;
    ctx.skipQImageCopy = true;
    LiveSlidingAverageFilter sliding;
    sliding.setWindowSize(p.window);
    TemporalRecursiveFilter recursive;
    std::vector<cv::Mat> stack;
    std::vector<size_t> stackOrigIndices;
    bool stackNeedsGroupNorm = false;
    cv::Mat fixed, sum;
    int avgCount = 0;
    int lastValidType = CV_16U;
    const bool reduce =
        p.combine == Combine::Average || p.combine == Combine::Hdr || p.combine == Combine::Stitch;
    qint64 retained = 0;
    const Frame *firstValid = nullptr;
    Frame *lastValid = nullptr;
    double multiNormMin = 0.0, multiNormMax = 0.0;
    bool multiNormInit = false;

#ifdef CT_CUDA_BATCH
    std::unique_ptr<cuda::FrameAccumulator> gpuAccum;
    bool useGpuAccum = false;
    bool gpuAccumActive = false;
    if ((p.combine == Combine::Average || p.combine == Combine::Recursive) &&
        p.backend != ProcessingBackend::Cpu && frames.size() >= 4) {
        cuda::DeviceInfo info;
        if (cuda::queryDeviceInfo(&info) && info.available) {
            gpuAccum = std::make_unique<cuda::FrameAccumulator>();
            useGpuAccum = true;
        }
    }
    auto replayGroupOnCpuUpTo = [&](size_t upToIdx) {
        sum.release();
        avgCount = 0;
        recursive.reset();
        for (size_t ri = 0; ri < upToIdx; ++ri) {
            if (frames[ri].skipped) continue;
            Frame rfCopy = frames[ri];
            LoadedCtImage rimg;
            {
                reads.acquire();
                QSemaphoreReleaser release(&reads);
                rimg = decodeImage(rfCopy.path, p, rfCopy.z);
            }
            cv::Mat rm = prepareCpu(rfCopy, p, rimg, control);
            if (rfCopy.skipped) continue;
            if (p.combine == Combine::Average) {
                if (sum.empty()) sum = cv::Mat::zeros(rm.size(), CV_64F);
                cv::accumulate(rm, sum);
                ++avgCount;
                lastValidType = rm.type();
            } else if (p.combine == Combine::Recursive) {
                if (rm.type() != CV_8U && rm.type() != CV_16U && multiNormInit) {
                    const cv::Mat d64 = doubles(rm);
                    cv::Mat norm16(d64.rows, d64.cols, CV_16UC1);
                    const double span = (multiNormMax > multiNormMin) ? (multiNormMax - multiNormMin) : 1.0;
                    for (int yy = 0; yy < d64.rows; ++yy) {
                        const auto *src = d64.ptr<double>(yy);
                        auto *dst = norm16.ptr<quint16>(yy);
                        for (int xx = 0; xx < d64.cols; ++xx) {
                            const double v = std::isfinite(src[xx]) ? std::clamp((src[xx] - multiNormMin) / span, 0.0, 1.0) : 0.0;
                            dst[xx] = static_cast<quint16>(std::round(v * 65535.0));
                        }
                    }
                    rm = std::move(norm16);
                }
                (void)recursive.pushFrame(rm);
            }
        }
    };
#endif

    auto finiteMinMax = [](const cv::Mat &mat, double &mnOut, double &mxOut) {
        const cv::Mat d64 = doubles(mat);
        double mn = std::numeric_limits<double>::infinity();
        double mx = -std::numeric_limits<double>::infinity();
        for (int yy = 0; yy < d64.rows; ++yy) {
            const auto *row = d64.ptr<double>(yy);
            for (int xx = 0; xx < d64.cols; ++xx) {
                if (std::isfinite(row[xx])) {
                    mn = std::min(mn, row[xx]);
                    mx = std::max(mx, row[xx]);
                }
            }
        }
        mnOut = std::isfinite(mn) ? mn : 0.0;
        mxOut = std::isfinite(mx) ? mx : 0.0;
    };

    auto normalizeWithRange16 = [](const cv::Mat &mat, double mn, double mx) -> cv::Mat {
        const cv::Mat d64 = doubles(mat);
        cv::Mat norm16(d64.rows, d64.cols, CV_16UC1);
        const double span = (std::isfinite(mn) && std::isfinite(mx) && mx > mn) ? (mx - mn) : 1.0;
        for (int yy = 0; yy < d64.rows; ++yy) {
            const auto *src = d64.ptr<double>(yy);
            auto *dst = norm16.ptr<quint16>(yy);
            for (int xx = 0; xx < d64.cols; ++xx) {
                const double v = std::isfinite(src[xx]) ? std::clamp((src[xx] - mn) / span, 0.0, 1.0) : 0.0;
                dst[xx] = static_cast<quint16>(std::round(v * 65535.0));
            }
        }
        return norm16;
    };

    const bool hasEnabledStepsTwoStage = std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(),
                                                     [](const auto &s) { return s.enabled; });
    for (size_t fi = 0; fi < frames.size(); ++fi) {
        auto &f = frames[fi];
        check(control);
        QElapsedTimer timer;
        timer.start();
        const QRect partialRoi = safePartialDecodeRoi(f, p);
        bool roiAlreadyApplied = false;
        LoadedCtImage img;
        const QByteArray *memBytes = (fi == 0 && prefetchedSingle && !prefetchedSingle->isEmpty())
                                         ? prefetchedSingle
                                         : nullptr;
        if (memBytes) {
            img = decodeImageForBatch(f.path, p, f.z, partialRoi, memBytes, &roiAlreadyApplied);
        } else {
            reads.acquire();
            QSemaphoreReleaser release(&reads);
            img = decodeImageForBatch(f.path, p, f.z, partialRoi, nullptr, &roiAlreadyApplied);
        }
        require(img.sliceCount <= 1 || p.split || p.combine == Combine::Volume || p.lastZ >= 0 || p.firstZ > 0,
                QStringLiteral("Multi-slice source: select Read all slices, a Z range or Merge volume"));
        require(static_cast<qint64>(img.native->width) * img.native->height * 40 < limit,
                QStringLiteral("Frame exceeds worker memory budget"));

        cv::Mat m;
        bool handledByCuda = false;
#ifdef CT_CUDA_BATCH
        // When keeping pure-conversion frames in RAM without filters, skip redundant Stage-2 GPU
        // round-trip; Stage 3 will run CUDA directly on residentMat with 1 upload + 1 download.
        if (p.backend != ProcessingBackend::Cpu && p.combine == Combine::Separate &&
            !(keepInMemory && !hasEnabledStepsTwoStage)) {
            handledByCuda = tryProcessFrameCuda(f, p, img, false, 0.0, 0.0, nullptr, &m, control,
                                                roiAlreadyApplied, partialRoi);
        }
#endif
        if (!handledByCuda) {
            m = prepareCpu(f, p, img, control, roiAlreadyApplied, partialRoi);
        }
        if (f.skipped) {
            ++control.skipped;
            f.elapsed = timer.elapsed();
            continue;
        }

        if (p.manualGeometry && p.combine == Combine::Separate && f.z == 0 && p.inputs.size() > 1)
            f.g.shift(0, 0, f.ordinal);
        if (p.combine != Combine::Separate && p.combine != Combine::Volume) {
            const bool isStackCombine = (p.combine == Combine::Stitch || p.combine == Combine::Hdr);
            if (m.type() != CV_8U && m.type() != CV_16U &&
                !(p.combine == Combine::Average && (m.type() == CV_32F || m.type() == CV_64F))) {
                if (isStackCombine) {
                    // Defer normalization until full group stack is gathered so inter-frame radiometry is preserved
                    stackNeedsGroupNorm = true;
                } else {
                    // Anchor group normalization to the first frame's range (keeps consistent scale across frames)
                    if (!multiNormInit) {
                        finiteMinMax(m, multiNormMin, multiNormMax);
                        multiNormInit = true;
                    }
                    m = normalizeWithRange16(m, multiNormMin, multiNormMax);
                    f.g.type = Type::UInt16;
                    f.g.bits = 16;
                    f.notes = QStringLiteral("Normalized with consistent group range to UInt16");
                }
            }
        }
        if (firstValid) {
            const auto &a = firstValid->g;
            require(f.g.width == a.width && f.g.height == a.height && f.g.type == a.type && f.g.bits == a.bits,
                    QStringLiteral("Mismatched frames"));
            if (p.combine == Combine::Volume) {
                require(f.g.axes == a.axes && f.g.spacing[0] == a.spacing[0] &&
                            f.g.spacing[1] == a.spacing[1] && f.g.slope == a.slope &&
                            f.g.intercept == a.intercept,
                        QStringLiteral("Inconsistent volume geometry or calibration"));
            }
        } else {
            firstValid = &f;
        }
        lastValid = &f;

        switch (p.combine) {
        case Combine::Average: {
            lastValidType = m.type();
#ifdef CT_CUDA_BATCH
            if (useGpuAccum && gpuAccum) {
                bool gpuOk = false;
                {
                    sharedCudaSlots().acquire();
                    QSemaphoreReleaser slotRel(&sharedCudaSlots());
                    if (!gpuAccumActive) {
                        if (gpuAccum->reset(m.cols, m.rows) == 0)
                            gpuAccumActive = true;
                        else
                            useGpuAccum = false;
                    }
                    if (useGpuAccum) {
                        cv::Mat d64 = doubles(m);
                        if (!d64.isContinuous()) d64 = d64.clone();
                        if (gpuAccum->addFrameF64(d64.ptr<double>()) == 0) {
                            gpuOk = true;
                        } else {
                            useGpuAccum = false;
                            gpuAccumActive = false;
                            gpuAccum.reset();
                        }
                    }
                }
                if (gpuOk) {
                    ++avgCount;
                    f.elapsed = timer.elapsed();
                    continue;
                }
                // Mid-group GPU failure: release VRAM & slot first, then replay frames 0..fi-1 on CPU
                replayGroupOnCpuUpTo(fi);
            }
#endif
            if (sum.empty())
                sum = cv::Mat::zeros(m.size(), CV_64F);
            cv::accumulate(m, sum);
            ++avgCount;
            f.elapsed = timer.elapsed();
            continue;
        }
        case Combine::Sliding:
            m = sliding.pushFrame(m);
            break;
        case Combine::Recursive: {
#ifdef CT_CUDA_BATCH
            if (useGpuAccum && gpuAccum && p.backend == ProcessingBackend::PreferCuda) {
                bool gpuOk = false;
                {
                    sharedCudaSlots().acquire();
                    QSemaphoreReleaser slotRel(&sharedCudaSlots());
                    if (!gpuAccumActive) {
                        if (gpuAccum->reset(m.cols, m.rows) == 0)
                            gpuAccumActive = true;
                        else
                            useGpuAccum = false;
                    }
                    if (useGpuAccum) {
                        cv::Mat d64 = doubles(m);
                        if (!d64.isContinuous()) d64 = d64.clone();
                        cv::Mat out64(m.rows, m.cols, CV_64F);
                        const double dynRange = (m.type() == CV_8U) ? 255.0 : (m.type() == CV_16U ? 65535.0 : 1.0);
                        if (gpuAccum->pushRecursiveF64(d64.ptr<double>(), 0.25, true,
                                                       0.05 * dynRange, 3.0, out64.ptr<double>()) == 0) {
                            out64.convertTo(m, m.type());
                            f.backend = QStringLiteral("CUDA (TemporalRecursive)");
                            gpuOk = true;
                        } else {
                            useGpuAccum = false;
                            gpuAccumActive = false;
                            gpuAccum.reset();
                        }
                    }
                }
                if (gpuOk) break;
                replayGroupOnCpuUpTo(fi);
            }
#endif
            m = recursive.pushFrame(m);
            break;
        }
        case Combine::Register: {
            if (fixed.empty() && !p.fixedReferencePath.isEmpty()) {
                LoadedCtImage refImg;
                {
                    reads.acquire();
                    QSemaphoreReleaser release(&reads);
                    refImg = decodeImage(p.fixedReferencePath, p, 0);
                }
                Frame refFrame;
                refFrame.path = p.fixedReferencePath;
                refFrame.group = f.group;
                fixed = prepareCpu(refFrame, p, refImg, control);
                require(!refFrame.skipped && !fixed.empty(),
                        QStringLiteral("Fixed registration reference is out of ROI bounds or invalid"));
                if (fixed.type() != CV_8U && fixed.type() != CV_16U) {
                    double mn = 0.0, mx = 0.0;
                    finiteMinMax(fixed, mn, mx);
                    fixed = normalizeWithRange16(fixed, mn, mx);
                }
            }
            if (fixed.empty()) {
                fixed = m.clone();
                f.notes = QStringLiteral("Group fixed reference");
            } else {
                RegistrationOptions ropts;
                ropts.transform = RegistrationTransformKind(std::clamp(p.regTransform, 0, 3));
                ropts.metric = RegistrationMetricKind(std::clamp(p.regMetric, 0, 1));
                ropts.maxIterations = std::clamp(p.regMaxIterations, 10, 1000);
                ropts.pyramidLevels = std::clamp(p.regPyramidLevels, 1, 5);
                auto result = registerImagesItk(fixed, m, ropts, ctx);
                require(result.ok, result.errorMessage);
                f.notes = result.transformSummary.isEmpty() ? result.summary : result.transformSummary;
                if (p.regOutputMode == 0) {
                    m = result.alignedMat;
                } else {
                    const QImage cmpImg = buildRegistrationComparison(
                        fixed, result.alignedMat,
                        RegistrationComparisonKind(std::clamp(p.regOutputMode, 0, 3)));
                    require(!cmpImg.isNull(), QStringLiteral("Failed to build registration comparison image"));
                    if (p.regOutputMode == int(RegistrationComparisonKind::RedCyanOverlay)) {
                        QImage rgb = cmpImg.convertToFormat(QImage::Format_RGB888);
                        m = cv::Mat(rgb.height(), rgb.width(), CV_8UC3);
                        for (int yy = 0; yy < rgb.height(); ++yy)
                            std::memcpy(m.ptr<uchar>(yy), rgb.constScanLine(yy), static_cast<std::size_t>(rgb.width()) * 3);
                        f.isRgb24 = true;
                        f.g.type = Type::UInt8;
                        f.g.bits = 8;
                    } else {
                        QImage g8 = cmpImg.convertToFormat(QImage::Format_Grayscale8);
                        m = cv::Mat(g8.height(), g8.width(), CV_8UC1);
                        for (int yy = 0; yy < g8.height(); ++yy)
                            std::memcpy(m.ptr<uchar>(yy), g8.constScanLine(yy), static_cast<std::size_t>(g8.width()));
                        f.g.type = Type::UInt8;
                        f.g.bits = 8;
                    }
                }
                f.g.width = m.cols;
                f.g.height = m.rows;
                if (p.fixedReferencePath.isEmpty() && firstValid)
                    f.g.origin = firstValid->g.origin;
            }
            break;
        }
        case Combine::Stitch:
        case Combine::Hdr: {
            retained += static_cast<qint64>(m.total() * m.elemSize());
            require(retained < limit / 5, QStringLiteral("Stack exceeds memory budget"));
            stack.push_back(m);
            stackOrigIndices.push_back(fi);
            f.elapsed = timer.elapsed();
            continue;
        }
        default:
            break;
        }

        targetTypeForFrame(p, f);
        if (!handledByCuda)
            computeRangeCpu(f, m);

        auto writeFrameToDiskCache = [&](Frame &targetFrame, const cv::Mat &srcMat) {
            if (targetFrame.cache.isEmpty() && spillTracker)
                targetFrame.cache = spillTracker->ensureSpillPath(targetFrame.ordinal);
            require(!targetFrame.cache.isEmpty(), QStringLiteral("Missing intermediate cache path"));
            if (targetFrame.isRgb24 && srcMat.type() == CV_8UC3) {
                cv::Mat cont = srcMat.isContinuous() ? srcMat : srcMat.clone();
                targetFrame.cacheIsF32 = false;
                writes.acquire();
                QSemaphoreReleaser release(&writes);
                saveBytesAtomic(targetFrame.cache, QByteArray::fromRawData(reinterpret_cast<const char *>(cont.data),
                                                                           static_cast<qsizetype>(cont.total() * 3)));
            } else {
                const bool canUseF32 = (srcMat.type() == CV_32F || srcMat.type() == CV_16U || srcMat.type() == CV_8U);
                cv::Mat cacheMat;
                if (canUseF32) {
                    if (srcMat.type() == CV_32F)
                        cacheMat = srcMat.isContinuous() ? srcMat : srcMat.clone();
                    else
                        srcMat.convertTo(cacheMat, CV_32F);
                    targetFrame.cacheIsF32 = true;
                } else {
                    cacheMat = doubles(srcMat);
                    if (!cacheMat.isContinuous())
                        cacheMat = cacheMat.clone();
                    targetFrame.cacheIsF32 = false;
                }
                const qsizetype elemBytes = targetFrame.cacheIsF32 ? 4 : 8;
                writes.acquire();
                QSemaphoreReleaser release(&writes);
                saveBytesAtomic(targetFrame.cache, QByteArray::fromRawData(reinterpret_cast<const char *>(cacheMat.data),
                                                                           static_cast<qsizetype>(cacheMat.total()) * elemBytes));
            }
        };

        if (keepInMemory) {
            const qint64 matBytes = static_cast<qint64>(m.total() * m.elemSize());
            if (!spillTracker || spillTracker->tryReserve(matBytes)) {
                f.residentMat = m.isContinuous() ? m : m.clone();
            } else {
                writeFrameToDiskCache(f, m);
            }
        } else if (writeCacheToDisk) {
            writeFrameToDiskCache(f, m);
        }
        f.elapsed = timer.elapsed();
    }

    // Finalize multi-frame reductions (Average / Stitch / Hdr) cleanly after skipping any OOB frames
    if (reduce) {
        if (!lastValid) {
            // Every frame in this group was skipped
            return;
        }
        cv::Mat reducedMat;
        if (p.combine == Combine::Average) {
            require(avgCount > 0, QStringLiteral("No valid frames to average"));
            bool doneOnGpu = false;
#ifdef CT_CUDA_BATCH
            if (useGpuAccum && gpuAccum && gpuAccumActive) {
                {
                    sharedCudaSlots().acquire();
                    QSemaphoreReleaser slotRel(&sharedCudaSlots());
                    cv::Mat avg64(lastValid->g.height, lastValid->g.width, CV_64F);
                    if (gpuAccum->finalizeAverageF64(avg64.ptr<double>()) == 0) {
                        avg64.convertTo(reducedMat, lastValidType);
                        lastValid->backend = QStringLiteral("CUDA (FrameAccumulator)");
                        doneOnGpu = true;
                    } else {
                        useGpuAccum = false;
                        gpuAccumActive = false;
                        gpuAccum.reset();
                    }
                }
                if (!doneOnGpu) {
                    replayGroupOnCpuUpTo(frames.size());
                }
            }
#endif
            if (!doneOnGpu) {
                require(!sum.empty() && avgCount > 0, QStringLiteral("No valid frames accumulated"));
                sum.convertTo(reducedMat, lastValidType, 1.0 / double(avgCount));
            }
        } else {
            require(stack.size() >= 2, QStringLiteral("At least 2 valid frames are required for Stitch/HDR"));
            if (stackNeedsGroupNorm) {
                double gMin = std::numeric_limits<double>::infinity();
                double gMax = -std::numeric_limits<double>::infinity();
                for (const auto &sm : stack) {
                    double mn = 0.0, mx = 0.0;
                    finiteMinMax(sm, mn, mx);
                    gMin = std::min(gMin, mn);
                    gMax = std::max(gMax, mx);
                }
                for (auto &sm : stack) {
                    if (sm.type() != CV_8U && sm.type() != CV_16U)
                        sm = normalizeWithRange16(sm, gMin, gMax);
                }
            }
            FilterExecutionResult result;
            if (p.combine == Combine::Stitch) {
                StitchOptions opts;
                opts.mode = StitchMode(std::clamp(p.stitchMode, 0, 4));
                opts.blendMode = StitchBlendMode(std::clamp(p.stitchBlendMode, 0, 1));
                opts.gridCols = std::max(1, p.columns);
                opts.overlapHintRatio = std::clamp(p.stitchOverlapRatio, 0.05, 0.80);
                opts.gainCompensation = p.stitchGainComp;
                opts.useManualStep = p.stitchUseManualStep;
                opts.manualStepX = p.stitchManualStepX;
                opts.manualStepY = p.stitchManualStepY;
                result = stitchImages(stack, opts, ctx);
            } else {
                HdrFusionOptions opts;
                opts.mode = HdrFusionMode(std::clamp(p.hdrMode, 0, 1));
                opts.toneCurve = HdrToneCurve(std::clamp(p.hdrToneCurve, 0, 3));
                opts.darkFloorNorm = std::clamp(p.hdrDarkFloor, 0.0, 0.5);
                opts.saturationCeilNorm = std::clamp(p.hdrSatCeil, 0.5, 1.0);
                opts.toneGamma = std::clamp(p.hdrToneGamma, 0.2, 4.0);
                if (!p.exposures.empty()) {
                    require(p.exposures.size() == frames.size() &&
                                std::all_of(p.exposures.begin(), p.exposures.end(),
                                            [](double v) { return std::isfinite(v) && v > 0.0; }),
                            QStringLiteral("Enter one positive exposure per frame"));
                    opts.exposureWeights.reserve(stackOrigIndices.size());
                    for (size_t origIdx : stackOrigIndices)
                        opts.exposureWeights.push_back(p.exposures[origIdx]);
                } else if (opts.mode == HdrFusionMode::IndustrialLinear16Bit) {
                    opts.exposureWeights.resize(stack.size());
                    for (size_t ei = 0; ei < stack.size(); ++ei)
                        opts.exposureWeights[ei] = std::pow(2.0, double(ei));
                    lastValid->notes = QStringLiteral("Auto geometric exposure weights (1, 2, 4...)");
                }
                result = fuseHdrImages(stack, opts, ctx);
            }
            require(result.ok, result.errorMessage);
            reducedMat = result.outputMat;
            lastValid->g.width = reducedMat.cols;
            lastValid->g.height = reducedMat.rows;
            lastValid->g.positioned = false;
            lastValid->g.type = reducedMat.type() == CV_8U ? Type::UInt8 : Type::UInt16;
            lastValid->g.bits = pixelInfo(lastValid->g.type).bytes * 8;
        }

        targetTypeForFrame(p, *lastValid);
        computeRangeCpu(*lastValid, reducedMat);
        if (keepInMemory) {
            const qint64 matBytes = static_cast<qint64>(reducedMat.total() * reducedMat.elemSize());
            if (!spillTracker || spillTracker->tryReserve(matBytes)) {
                lastValid->residentMat = reducedMat.isContinuous() ? reducedMat : reducedMat.clone();
            } else {
                if (lastValid->cache.isEmpty())
                    lastValid->cache = spillTracker->ensureSpillPath(lastValid->ordinal);
                const bool canUseF32 = (reducedMat.type() == CV_32F || reducedMat.type() == CV_16U || reducedMat.type() == CV_8U);
                cv::Mat cacheMat;
                if (canUseF32) {
                    if (reducedMat.type() == CV_32F)
                        cacheMat = reducedMat.isContinuous() ? reducedMat : reducedMat.clone();
                    else
                        reducedMat.convertTo(cacheMat, CV_32F);
                    lastValid->cacheIsF32 = true;
                } else {
                    cacheMat = doubles(reducedMat);
                    if (!cacheMat.isContinuous())
                        cacheMat = cacheMat.clone();
                    lastValid->cacheIsF32 = false;
                }
                const qsizetype elemBytes = lastValid->cacheIsF32 ? 4 : 8;
                writes.acquire();
                QSemaphoreReleaser release(&writes);
                saveBytesAtomic(lastValid->cache, QByteArray::fromRawData(reinterpret_cast<const char *>(cacheMat.data),
                                                                          static_cast<qsizetype>(cacheMat.total()) * elemBytes));
            }
        } else if (writeCacheToDisk) {
            const bool canUseF32 = (reducedMat.type() == CV_32F || reducedMat.type() == CV_16U || reducedMat.type() == CV_8U);
            cv::Mat cacheMat;
            if (canUseF32) {
                if (reducedMat.type() == CV_32F)
                    cacheMat = reducedMat.isContinuous() ? reducedMat : reducedMat.clone();
                else
                    reducedMat.convertTo(cacheMat, CV_32F);
                lastValid->cacheIsF32 = true;
            } else {
                cacheMat = doubles(reducedMat);
                if (!cacheMat.isContinuous())
                    cacheMat = cacheMat.clone();
                lastValid->cacheIsF32 = false;
            }
            const qsizetype elemBytes = lastValid->cacheIsF32 ? 4 : 8;
            writes.acquire();
            QSemaphoreReleaser release(&writes);
            saveBytesAtomic(lastValid->cache, QByteArray::fromRawData(reinterpret_cast<const char *>(cacheMat.data),
                                                                      static_cast<qsizetype>(cacheMat.total()) * elemBytes));
        }

        Frame kept = std::move(*lastValid);
        frames.clear();
        frames.push_back(std::move(kept));
    }
    if (p.combine == Combine::Volume) {
        frames.erase(std::remove_if(frames.begin(), frames.end(), [](const Frame &fr) { return fr.skipped; }),
                     frames.end());
        require(!frames.empty(), QStringLiteral("All volume slices were skipped"));
    }
    if (p.combine == Combine::Volume && !p.manualGeometry) {
        for (auto &f : frames)
            require(f.g.positioned, QStringLiteral("Provide explicit geometry for unpositioned slices"));
    }
    if (p.combine == Combine::Volume && frames.size() > 1 && !p.manualGeometry) {
        std::stable_sort(frames.begin(), frames.end(),
                         [](const auto &a, const auto &b) { return slicePosition(a) < slicePosition(b); });
        const double dz = slicePosition(frames[1]) - slicePosition(frames[0]);
        require(dz > 1.e-8, QStringLiteral("Duplicate slice positions"));
        for (size_t k = 1; k < frames.size(); ++k) {
            const double delta = slicePosition(frames[k]) - slicePosition(frames[k - 1]);
            require(std::abs(delta - dz) <= qMax(1.e-5, dz * 1.e-4), QStringLiteral("Missing or irregular slices"));
        }
        frames.front().g.spacing[2] = dz;
    }
}

} // namespace ct::proc::detail
