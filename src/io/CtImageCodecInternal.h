#pragma once

#include "io/CtImageCodec.h"

#include <QByteArray>
#include <QImage>
#include <QString>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace ct::io::detail {

bool publishRawFile(const QString &path, const QByteArray &data, QString &error);

inline constexpr std::uint64_t kMaxSingleFramePixels = 256'000'000ULL;
inline constexpr std::size_t kMaxGzipBytes = 1024ULL * 1024ULL * 1024ULL; // 1 GiB
inline constexpr qint64 kMaxMetaHeaderBytes = 1024LL * 1024LL;            // 1 MiB

inline std::uint16_t readU16(const std::uint8_t *p, bool bigEndian) noexcept {
    if (bigEndian) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
    }
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

inline std::int16_t readI16(const std::uint8_t *p, bool bigEndian) noexcept {
    return static_cast<std::int16_t>(readU16(p, bigEndian));
}

inline std::uint32_t readU32(const std::uint8_t *p, bool bigEndian) noexcept {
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

inline std::int32_t readI32(const std::uint8_t *p, bool bigEndian) noexcept {
    return static_cast<std::int32_t>(readU32(p, bigEndian));
}

inline float readF32(const std::uint8_t *p, bool bigEndian) noexcept {
    const std::uint32_t bits = readU32(p, bigEndian);
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(float));
    return f;
}

inline double readF64(const std::uint8_t *p, bool bigEndian) noexcept {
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

inline void writeU16LE(std::uint8_t *dst, std::uint16_t v) noexcept {
    dst[0] = static_cast<std::uint8_t>(v & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

inline void writeU32LE(std::uint8_t *dst, std::uint32_t v) noexcept {
    dst[0] = static_cast<std::uint8_t>(v & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

inline bool checkedMulU64(std::uint64_t a, std::uint64_t b, std::uint64_t *out) noexcept {
    if (a == 0 || b == 0) {
        *out = 0;
        return true;
    }
    if (a > (std::numeric_limits<std::uint64_t>::max)() / b) return false;
    *out = a * b;
    return true;
}

inline bool checkedAddU64(std::uint64_t a, std::uint64_t b, std::uint64_t *out) noexcept {
    if (a > (std::numeric_limits<std::uint64_t>::max)() - b) return false;
    *out = a + b;
    return true;
}

inline bool sliceFits(std::uint64_t off, std::uint64_t len, std::uint64_t totalSize) noexcept {
    return off <= totalSize && len <= (totalSize - off);
}

enum class TiffLoadStatus {
    Loaded,
    UnsupportedFallback,
    Corrupt,
};

bool isPathWithinDirectory(const QString &candidatePath, const QString &baseDirPath);

QImage mapDoublesToGray16(const std::vector<double> &vals, int w, int h,
                          double *outMin = nullptr, double *outMax = nullptr);

bool gunzipBytes(const QByteArray &compressed, QByteArray *out, QString *error);

bool loadDicomImpl(const QString &path,
                   LoadedCtImage *out,
                   QString *error,
                   int requestedSlice,
                   const ImageDecodeOptions &decodeOpts,
                   bool *outRoiApplied);

bool loadNifti(const QString &path, LoadedCtImage *out, QString *error, int requestedSlice);

bool loadMetaImage(const QString &path, LoadedCtImage *out, QString *error, int requestedSlice);

TiffLoadStatus tryLoadBaselineOrFloatTiff(const QString &path,
                                          LoadedCtImage *out,
                                          QString *error,
                                          bool metadataOnly = false,
                                          const QByteArray *prefetchedBytes = nullptr);

} // namespace ct::io::detail
