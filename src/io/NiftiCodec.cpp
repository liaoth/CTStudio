#include "io/CtImageCodecInternal.h"

#include <QFile>

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <vector>

namespace ct::io::detail {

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

} // namespace ct::io::detail
