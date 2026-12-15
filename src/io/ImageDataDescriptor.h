#pragma once
#include <QImage>
#include <QJsonObject>
#include <QRect>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>

namespace ct::io {
enum class RawPixelType : int { UInt8, UInt16, Int16, Float32, Int8, UInt24, Int24, UInt32, Int32 };
struct PixelInfo {
    const char *name;
    int bytes;
    bool negative;
};
inline PixelInfo pixelInfo(RawPixelType t) {
    constexpr PixelInfo types[] = {{"UInt8", 1, false},  {"UInt16", 2, false}, {"Int16", 2, true},
                                   {"Float32", 4, true}, {"Int8", 1, true},    {"UInt24", 3, false},
                                   {"Int24", 3, true},   {"UInt32", 4, false}, {"Int32", 4, true}};
    return types[int(t)];
}
struct ImageDataDescriptor {
    RawPixelType type = RawPixelType::UInt16;
    int width = 0, height = 0, bits = 16;
    double low = 0, high = 0, slope = 1, intercept = 0;
    qsizetype finite = 0, invalid = 0;
    QString unit, series;
    std::array<double, 3> spacing{}, origin{};
    std::array<double, 9> axes{1, 0, 0, 0, 1, 0, 0, 0, 1};
    bool positioned = false;
    // Signed and wide pixels use native little-endian storage. 24-bit samples
    // are sign/zero extended to 32 bits. Unsigned 8/16 share the QImage.
    QByteArray storage;
    QImage counts;
    int stride() const {
        int b = pixelInfo(type).bytes;
        return b == 3 ? 4 : b;
    }
    bool isSigned() const noexcept { return pixelInfo(type).negative; }
    bool isFloat() const noexcept { return type == RawPixelType::Float32; }
    bool hasCalibration() const noexcept {
        return std::isfinite(slope) && slope != 0.0 &&
               (std::abs(slope - 1.0) > 1e-12 || std::abs(intercept) > 1e-12 || !unit.isEmpty());
    }
    double calibrated(double raw) const noexcept { return raw * slope + intercept; }
    double rawFromCalibrated(double cal) const noexcept {
        return (std::isfinite(slope) && slope != 0.0) ? ((cal - intercept) / slope) : cal;
    }
    bool hasPixelData() const noexcept {
        if (width <= 0 || height <= 0) return false;
        if (!counts.isNull())
            return counts.width() >= width && counts.height() >= height;
        const qsizetype needed = qsizetype(width) * qsizetype(height) * qsizetype(stride());
        return needed > 0 && storage.size() >= needed;
    }
    const void *nativeDataPtr() const noexcept {
        if (!hasPixelData()) return nullptr;
        if (!counts.isNull()) return counts.constBits();
        return storage.isEmpty() ? nullptr : static_cast<const void *>(storage.constData());
    }
    std::size_t nativeRowStrideBytes() const noexcept {
        if (!counts.isNull()) return static_cast<std::size_t>(counts.bytesPerLine());
        return static_cast<std::size_t>(width) * static_cast<std::size_t>(stride());
    }
    double typeMinimum() const { return minimum(); }
    double typeMaximum() const { return maximum(); }
    double minimum() const {
        return type == RawPixelType::Float32 ? -double(std::numeric_limits<float>::max())
               : pixelInfo(type).negative    ? -std::ldexp(1., bits - 1)
                                             : 0.;
    }
    double maximum() const {
        return type == RawPixelType::Float32 ? -minimum()
                                             : std::ldexp(1., bits - int(pixelInfo(type).negative)) - 1.;
    }
    double value(int x, int y) const {
        if (x < 0 || y < 0 || x >= width || y >= height)
            return 0.0;
        if (!counts.isNull()) {
            if (x >= counts.width() || y >= counts.height())
                return 0.0;
            auto *p = counts.constScanLine(y);
            return type == RawPixelType::UInt8 ? p[x] : reinterpret_cast<const quint16 *>(p)[x];
        }
        const int st = stride();
        const qsizetype off = (qsizetype(y) * width + x) * st;
        if (off < 0 || off + st > storage.size())
            return 0.0;
        const auto *p = storage.constData() + off;
        switch (type) {
        case RawPixelType::Int8:
            return qint8(*p);
        case RawPixelType::Int16:
            return qFromLittleEndian<qint16>(p);
        case RawPixelType::Float32:
            return std::bit_cast<float>(qFromLittleEndian<quint32>(p));
        case RawPixelType::Int24:
        case RawPixelType::Int32:
            return qFromLittleEndian<qint32>(p);
        default:
            return qFromLittleEndian<quint32>(p);
        }
    }
    void observe(double v) {
        if (!std::isfinite(v)) {
            ++invalid;
            return;
        }
        if (!finite++)
            low = high = v;
        else {
            low = qMin(low, v);
            high = qMax(high, v);
        }
    }
    double scale() const { return counts.isNull() && high > low ? (high - low) / 65535. : 1.; }
    double offset() const { return counts.isNull() ? low : 0.; }
    double original(double v) const { return v * scale() + offset(); }
    QImage display() const {
        if (!hasPixelData())
            return {};
        if (!counts.isNull())
            return counts;
        if (finite <= 0 && invalid <= 0)
            return {};
        QImage result(width, height, QImage::Format_Grayscale16);
        if (result.isNull())
            return {};
        const double s = scale();
        for (int y = 0; y < height; ++y) {
            auto *row = reinterpret_cast<quint16 *>(result.scanLine(y));
            for (int x = 0; x < width; ++x) {
                double v = value(x, y);
                row[x] = std::isfinite(v) ? quint16(qBound(0., (v - low) / s, 65535.) + 0.5) : 0;
            }
        }
        return result;
    }
    void shift(double x, double y, double z) {
        for (int j = 0; j < 3; ++j)
            origin[j] +=
                x * spacing[0] * axes[j] + y * spacing[1] * axes[3 + j] + z * spacing[2] * axes[6 + j];
    }
};
using NativePlane = std::shared_ptr<const ImageDataDescriptor>;
inline NativePlane unpack(const uchar *p, int w, int h, RawPixelType type, bool big, int valid = 0, bool computeStats = true) {
    if (!p || w <= 0 || h <= 0)
        return {};
    auto a = std::make_shared<ImageDataDescriptor>();
    a->type = type;
    a->width = w;
    a->height = h;
    auto info = pixelInfo(type);
    const bool isFloat = (type == RawPixelType::Float32);
    a->bits = isFloat ? 32 : (valid > 0 && valid <= 8 * info.bytes ? valid : 8 * info.bytes);
    const bool plain = type == RawPixelType::UInt8 || type == RawPixelType::UInt16;
    if (plain) {
        a->counts = QImage(w, h, info.bytes == 1 ? QImage::Format_Grayscale8 : QImage::Format_Grayscale16);
        if (a->counts.isNull())
            return {};
    } else {
        a->storage.resize(qsizetype(w) * h * a->stride());
    }

    // Fast memcpy paths for little-endian full-width native types (covers >99% of industrial CT frames)
    const bool fullWidthLE = !big && info.bytes != 3 && (isFloat || a->bits == 8 * info.bytes);
    if (fullWidthLE) {
        const qsizetype rowBytes = qsizetype(w) * info.bytes;
        const qint64 nPix = qint64(w) * h;
        if (type == RawPixelType::UInt8) {
            for (int y = 0; y < h; ++y)
                std::memcpy(a->counts.scanLine(y), p + qsizetype(y) * rowBytes, static_cast<std::size_t>(rowBytes));
            if (computeStats && nPix > 0) {
                uchar mn = 255, mx = 0;
                for (qint64 i = 0; i < nPix; ++i) {
                    const uchar v = p[i];
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
                a->finite = nPix;
                a->low = double(mn);
                a->high = double(mx);
            }
            return a;
        }
        if (type == RawPixelType::UInt16) {
            for (int y = 0; y < h; ++y)
                std::memcpy(a->counts.scanLine(y), p + qsizetype(y) * rowBytes, static_cast<std::size_t>(rowBytes));
            if (computeStats && nPix > 0) {
                const auto *src16 = reinterpret_cast<const quint16 *>(p);
                quint16 mn = 65535, mx = 0;
                for (qint64 i = 0; i < nPix; ++i) {
                    const quint16 v = src16[i];
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
                a->finite = nPix;
                a->low = double(mn);
                a->high = double(mx);
            }
            return a;
        }
        std::memcpy(a->storage.data(), p, static_cast<std::size_t>(qsizetype(nPix) * info.bytes));
        if (computeStats && nPix > 0) {
            if (type == RawPixelType::Float32) {
                const auto *srcF = reinterpret_cast<const float *>(a->storage.constData());
                double mn = 0.0, mx = 0.0;
                qint64 fin = 0, inv = 0;
                for (qint64 i = 0; i < nPix; ++i) {
                    const float fv = srcF[i];
                    if (std::isfinite(fv)) {
                        const double dv = double(fv);
                        if (fin++ == 0) { mn = mx = dv; }
                        else {
                            if (dv < mn) mn = dv;
                            if (dv > mx) mx = dv;
                        }
                    } else {
                        ++inv;
                    }
                }
                a->finite = fin;
                a->invalid = inv;
                a->low = mn;
                a->high = mx;
            } else if (type == RawPixelType::Int8) {
                const auto *s = reinterpret_cast<const qint8 *>(a->storage.constData());
                qint8 mn = s[0], mx = s[0];
                for (qint64 i = 1; i < nPix; ++i) { if (s[i] < mn) mn = s[i]; if (s[i] > mx) mx = s[i]; }
                a->finite = nPix; a->low = double(mn); a->high = double(mx);
            } else if (type == RawPixelType::Int16) {
                const auto *s = reinterpret_cast<const qint16 *>(a->storage.constData());
                qint16 mn = s[0], mx = s[0];
                for (qint64 i = 1; i < nPix; ++i) { if (s[i] < mn) mn = s[i]; if (s[i] > mx) mx = s[i]; }
                a->finite = nPix; a->low = double(mn); a->high = double(mx);
            } else if (type == RawPixelType::Int32) {
                const auto *s = reinterpret_cast<const qint32 *>(a->storage.constData());
                qint32 mn = s[0], mx = s[0];
                for (qint64 i = 1; i < nPix; ++i) { if (s[i] < mn) mn = s[i]; if (s[i] > mx) mx = s[i]; }
                a->finite = nPix; a->low = double(mn); a->high = double(mx);
            } else if (type == RawPixelType::UInt32) {
                const auto *s = reinterpret_cast<const quint32 *>(a->storage.constData());
                quint32 mn = s[0], mx = s[0];
                for (qint64 i = 1; i < nPix; ++i) { if (s[i] < mn) mn = s[i]; if (s[i] > mx) mx = s[i]; }
                a->finite = nPix; a->low = double(mn); a->high = double(mx);
            }
        }
        return a;
    }

    const auto mask = quint32(0xffffffffu >> (32 - a->bits));
    const auto sign = quint32(1) << (a->bits - 1);
    auto *dst = a->storage.data();
    for (int y = 0; y < h; ++y) {
        auto *row = plain ? a->counts.scanLine(y) : nullptr;
        for (int x = 0; x < w; ++x, p += info.bytes) {
            quint32 u = 0;
            for (int k = 0; k < info.bytes; ++k)
                u = (u << 8) | p[big ? k : info.bytes - k - 1];
            if (!isFloat) {
                u &= mask;
                if (info.negative && (u & sign))
                    u |= ~mask;
            }
            if (plain) {
                if (info.bytes == 1)
                    row[x] = uchar(u);
                else
                    reinterpret_cast<quint16 *>(row)[x] = quint16(u);
            } else {
                if (info.bytes == 1)
                    *dst = char(u);
                else if (info.bytes == 2)
                    qToLittleEndian<quint16>(quint16(u), dst);
                else
                    qToLittleEndian<quint32>(u, dst);
                dst += a->stride();
            }
            if (computeStats) {
                a->observe(type == RawPixelType::Float32 ? double(std::bit_cast<float>(u))
                           : info.negative               ? double(qint32(u))
                                                         : double(u));
            }
        }
    }
    return a;
}

// Unpack a rectangular ROI directly from a row-major raw frame buffer without allocating the full frame.
// `rowsBase` points to row `baseRow` of the source image.
inline NativePlane unpackRoi(const uchar *rowsBase,
                             int fullW,
                             int baseRow,
                             const QRect &roi,
                             RawPixelType type,
                             bool big,
                             int valid = 0,
                             bool computeStats = true) {
    if (!rowsBase || fullW <= 0 || !roi.isValid() || roi.x() < 0 || roi.y() < baseRow ||
        roi.x() + roi.width() > fullW)
        return {};
    const auto info = pixelInfo(type);
    const qsizetype srcRowBytes = qsizetype(fullW) * info.bytes;
    const qsizetype roiRowBytes = qsizetype(roi.width()) * info.bytes;
    const qsizetype xOffBytes = qsizetype(roi.x()) * info.bytes;
    QByteArray tight(roiRowBytes * roi.height(), Qt::Uninitialized);
    for (int y = 0; y < roi.height(); ++y) {
        const uchar *srcRow = rowsBase + qsizetype(roi.y() - baseRow + y) * srcRowBytes + xOffBytes;
        std::memcpy(tight.data() + qsizetype(y) * roiRowBytes, srcRow, static_cast<std::size_t>(roiRowBytes));
    }
    return unpack(reinterpret_cast<const uchar *>(tight.constData()), roi.width(), roi.height(),
                  type, big, valid, computeStats);
}
} // namespace ct::io
