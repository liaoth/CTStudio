#include "processing/helical/HelicalDatasetIO.h"

#include "io/CtImageCodec.h"

#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

namespace ct::helical {

OrthogonalScoutResult buildOrthogonalHelicalScouts(const DatasetScanInfo &info,
                                                   const HelicalGeometryParams &params,
                                                   const std::vector<float> &airField,
                                                   const std::atomic<bool> *cancelFlag) {
    OrthogonalScoutResult res;
    if (!info.valid || params.detRows <= 0 || params.detCols <= 0 || params.projsPerTurn <= 0) {
        res.errorText = QStringLiteral("Invalid dataset or geometry parameters");
        return res;
    }

    const int nTurns = std::max(1, static_cast<int>(std::ceil(params.turns)));
    const double kRef = 0.5 * static_cast<double>(params.totalFrames);
    const double dzFrame = params.dzPerFrameMm();
    const double dirSign = (params.helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
    const double zSpanLo = -0.5 * static_cast<double>(params.totalFrames) * dzFrame;
    const double zSpanHi = +0.5 * static_cast<double>(params.totalFrames) * dzFrame;
    const double mag = params.magnification();
    const double detWidthIso = static_cast<double>(params.detCols) * params.pixelSizeMm / mag;

    res.uMinMm = -0.5 * detWidthIso;
    res.uMaxMm = +0.5 * detWidthIso;
    res.zMinMm = zSpanLo;
    res.zMaxMm = zSpanHi;
    res.baseCorPx = params.uCorPx;
    res.isoMmPerDetPx = params.pixelSizeMm / std::max(1e-9, mag);
    res.rotationCcw = (params.rotationDir == RotationDirection::CounterClockwise);

    // Helical PI-complete valid Z range (matching DatasetScanInfo suggested safe Z bounds)
    const double halfFovEst = std::min(34.0, 0.46 * detWidthIso);
    const double halfFanRad = std::asin(std::clamp(halfFovEst / std::max(1.0, params.sodMm), 0.0, 0.95));
    const double piMarginFrames = (0.5 * 3.14159265358979323846 + halfFanRad) /
                                  (2.0 * 3.14159265358979323846) * static_cast<double>(params.projsPerTurn) + 20.0;
    const double halfTotalZ = 0.5 * (zSpanHi - zSpanLo);
    const double marginZ = std::min(halfTotalZ * 0.85, piMarginFrames * dzFrame);
    res.validZMinMm = zSpanLo + marginZ;
    res.validZMaxMm = zSpanHi - marginZ;

    res.width = 512;
    res.height = std::clamp(static_cast<int>(std::round((zSpanHi - zSpanLo) / detWidthIso * 512.0)), 384, 1400);
    res.mmPerPxU = (res.uMaxMm - res.uMinMm) / static_cast<double>(res.width);
    res.mmPerPxZ = (res.zMaxMm - res.zMinMm) / static_cast<double>(res.height);

    struct TurnFrame {
        int angleGroup = 0; // 0=0deg, 1=180deg, 2=90deg, 3=270deg
        int k = 0;
        bool flipHoriz = false;
        double zSrcMm = 0.0;
        std::vector<float> att;
    };

    const bool ccw = res.rotationCcw;
    const double angleFracs[4] = {0.0, 0.5, 0.25, 0.75};
    const bool flipFlags[4] = {ccw, !ccw, !ccw, ccw};

    std::vector<TurnFrame> jobs;
    for (int g = 0; g < 4; ++g) {
        for (int t = 0; t <= nTurns; ++t) {
            const int k = static_cast<int>(std::llround((static_cast<double>(t) + angleFracs[g]) * params.projsPerTurn));
            if (k < 0 || k >= params.totalFrames) continue;
            TurnFrame tf;
            tf.angleGroup = g;
            tf.k = k;
            tf.flipHoriz = flipFlags[g];
            tf.zSrcMm = dirSign * (static_cast<double>(k) + 0.5 - kRef) * dzFrame;
            jobs.push_back(std::move(tf));
        }
    }
    if (jobs.empty()) {
        res.errorText = QStringLiteral("No cardinal projection frames found");
        return res;
    }

    // Parallel load + log-attenuation transform across all 4 cardinal angles (~20 frames in <0.4s)
    const int bw = std::clamp(params.airBorderWidthPx, 4, params.detCols / 8);
    std::atomic<std::size_t> nextJob{0};
    std::atomic<bool> failed{false};
    std::mutex errMu;
    const int nThreads = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 2, 6);
    std::vector<std::thread> pool;
    pool.reserve(static_cast<std::size_t>(nThreads));
    for (int th = 0; th < nThreads; ++th) {
        pool.emplace_back([&]() {
            std::vector<float> raw;
            while (!failed.load()) {
                if (cancelFlag && cancelFlag->load()) {
                    failed.store(true);
                    return;
                }
                const std::size_t idx = nextJob.fetch_add(1);
                if (idx >= jobs.size()) break;
                auto &tf = jobs[idx];
                QString err;
                if (!loadProjectionFloat32(info, params, tf.k, &raw, &err)) {
                    std::lock_guard<std::mutex> lk(errMu);
                    if (res.errorText.isEmpty()) res.errorText = err;
                    failed.store(true);
                    return;
                }
                double driftSum = 0.0;
                std::size_t driftCnt = 0;
                if (params.perViewAirDriftNorm) {
                    for (int r = 0; r < params.detRows; r += 4) {
                        const std::size_t rowOff = static_cast<std::size_t>(r) * params.detCols;
                        for (int c = 0; c < bw; ++c) {
                            driftSum += raw[rowOff + c] / std::max(1.0f, airField[rowOff + c]);
                            driftSum += raw[rowOff + (params.detCols - 1 - c)] /
                                        std::max(1.0f, airField[rowOff + (params.detCols - 1 - c)]);
                            driftCnt += 2;
                        }
                    }
                }
                const float drift = driftCnt > 0 ? static_cast<float>(driftSum / static_cast<double>(driftCnt)) : 1.0f;

                tf.att.resize(raw.size());
                for (int r = 0; r < params.detRows; ++r) {
                    const int srcR = params.verticalFlip ? (params.detRows - 1 - r) : r;
                    const std::size_t dstOff = static_cast<std::size_t>(r) * params.detCols;
                    const std::size_t srcOff = static_cast<std::size_t>(srcR) * params.detCols;
                    for (int c = 0; c < params.detCols; ++c) {
                        const int srcC = tf.flipHoriz ? (params.detCols - 1 - c) : c;
                        const float ratio = std::clamp(raw[srcOff + srcC] / (std::max(1.0f, airField[srcOff + srcC]) * drift),
                                                       1e-4f, 2.0f);
                        tf.att[dstOff + c] = -std::log(ratio);
                    }
                }
            }
        });
    }
    for (auto &t : pool) t.join();
    if (failed.load()) {
        if (res.errorText.isEmpty()) res.errorText = QStringLiteral("Canceled");
        return res;
    }

    std::vector<const TurnFrame *> groups[4];
    for (const auto &tf : jobs) groups[tf.angleGroup].push_back(&tf);
    if (groups[0].empty() || groups[2].empty()) {
        res.errorText = QStringLiteral("Insufficient cardinal angles for orthogonal scouts");
        return res;
    }

    auto stitchRadiogram = [&](const std::vector<const TurnFrame *> &frames, bool flipCor, std::vector<float> &outImg) {
        outImg.assign(static_cast<std::size_t>(res.width) * res.height, 0.0f);
        if (frames.empty()) return;
        const double corCol = flipCor ? (static_cast<double>(params.detCols - 1) - params.uCorPx) : params.uCorPx;
        const double midRow = 0.5 * static_cast<double>(params.detRows - 1);

        for (int iy = 0; iy < res.height; ++iy) {
            const double zMm = res.zMaxMm - (static_cast<double>(iy) + 0.5) * res.mmPerPxZ;
            const TurnFrame *best = frames.front();
            double bestDist = std::abs(zMm - best->zSrcMm);
            for (const TurnFrame *tf : frames) {
                const double d = std::abs(zMm - tf->zSrcMm);
                if (d < bestDist) {
                    bestDist = d;
                    best = tf;
                }
            }
            const double rowF = (zMm - best->zSrcMm) * mag / params.pixelSizeMm + midRow;
            if (rowF < 0.0 || rowF > static_cast<double>(params.detRows - 1)) continue;
            const int r0 = std::clamp(static_cast<int>(std::floor(rowF)), 0, params.detRows - 2);
            const float rf = static_cast<float>(std::clamp(rowF - r0, 0.0, 1.0));
            const float *p0 = best->att.data() + static_cast<std::size_t>(r0) * params.detCols;
            const float *p1 = best->att.data() + static_cast<std::size_t>(r0 + 1) * params.detCols;
            float *dstRow = outImg.data() + static_cast<std::size_t>(iy) * res.width;

            for (int ix = 0; ix < res.width; ++ix) {
                const double uIsoMm = res.uMinMm + (static_cast<double>(ix) + 0.5) * res.mmPerPxU;
                const double colF = uIsoMm * mag / params.pixelSizeMm + corCol;
                if (colF < 0.0 || colF > static_cast<double>(params.detCols - 1)) continue;
                const int c0 = std::clamp(static_cast<int>(std::floor(colF)), 0, params.detCols - 2);
                const float cf = static_cast<float>(std::clamp(colF - c0, 0.0, 1.0));
                const float v0 = p0[c0] * (1.0f - cf) + p0[c0 + 1] * cf;
                const float v1 = p1[c0] * (1.0f - cf) + p1[c0 + 1] * cf;
                dstRow[ix] = v0 * (1.0f - rf) + v1 * rf;
            }
        }
    };

    stitchRadiogram(groups[0], flipFlags[0], res.front0Deg);
    stitchRadiogram(groups[1], flipFlags[1], res.back180Deg);
    stitchRadiogram(groups[2], flipFlags[2], res.side90Deg);
    stitchRadiogram(groups[3], flipFlags[3], res.side270Deg);
    res.ok = true;
    return res;
}

bool saveSliceTiffUInt16(const QString &path,
                         const float *pixels,
                         int width,
                         int height,
                         float floatMin,
                         float floatMax,
                         double voxelSizeMm,
                         QString *error) {
    if (!pixels || width <= 0 || height <= 0) return false;
    QImage img(width, height, QImage::Format_Grayscale16);
    if (img.isNull()) {
        if (error) *error = QStringLiteral("Failed to allocate 16-bit QImage");
        return false;
    }
    const float invSpan = (floatMax > floatMin) ? (65535.0f / (floatMax - floatMin)) : 1.0f;
    for (int y = 0; y < height; ++y) {
        const float *src = pixels + static_cast<std::size_t>(y) * width;
        auto *dst = reinterpret_cast<quint16 *>(img.scanLine(y));
        for (int x = 0; x < width; ++x) {
            const float scaled = (src[x] - floatMin) * invSpan;
            const float clamped = std::clamp(scaled, 0.0f, 65535.0f);
            dst[x] = static_cast<quint16>(clamped + 0.5f);
        }
    }
    io::SaveLosslessTiffOptions opts;
    opts.validBits = 16;
    opts.pixelSpacingMm = voxelSizeMm;
    return io::saveLosslessTiffFile(path, img, opts, error);
}

bool saveSliceTiffUInt16Raw(const QString &path,
                            const std::uint16_t *pixels,
                            int width,
                            int height,
                            double voxelSizeMm,
                            QString *error) {
    if (!pixels || width <= 0 || height <= 0) return false;
    QImage img(width, height, QImage::Format_Grayscale16);
    if (img.isNull()) {
        if (error) *error = QStringLiteral("Failed to allocate 16-bit QImage");
        return false;
    }
    const std::size_t rowBytes = static_cast<std::size_t>(width) * sizeof(std::uint16_t);
    for (int y = 0; y < height; ++y) {
        std::memcpy(img.scanLine(y), pixels + static_cast<std::size_t>(y) * width, rowBytes);
    }
    io::SaveLosslessTiffOptions opts;
    opts.validBits = 16;
    opts.pixelSpacingMm = voxelSizeMm;
    return io::saveLosslessTiffFile(path, img, opts, error);
}

bool saveSliceTiffFloat32(const QString &path,
                          const float *pixels,
                          int width,
                          int height,
                          double voxelSizeMm,
                          QString *error) {
    if (!pixels || width <= 0 || height <= 0) return false;
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error) *error = QStringLiteral("Failed to open %1 for writing").arg(path);
        return false;
    }

    constexpr std::uint16_t kNumTags = 10;
    const std::uint32_t ifdOffset = 8;
    const std::uint32_t dataOffset = ifdOffset + 2 + kNumTags * 12 + 4;
    const std::uint32_t stripBytes =
        static_cast<std::uint32_t>(static_cast<std::size_t>(width) * height * sizeof(float));

    QByteArray hdr;
    hdr.reserve(static_cast<int>(dataOffset));
    auto putU16 = [&](std::uint16_t v) {
        std::uint16_t le = qToLittleEndian<quint16>(v);
        hdr.append(reinterpret_cast<const char *>(&le), 2);
    };
    auto putU32 = [&](std::uint32_t v) {
        std::uint32_t le = qToLittleEndian<quint32>(v);
        hdr.append(reinterpret_cast<const char *>(&le), 4);
    };
    auto putTag = [&](std::uint16_t tag, std::uint16_t type, std::uint32_t cnt, std::uint32_t val) {
        putU16(tag);
        putU16(type);
        putU32(cnt);
        putU32(val);
    };

    hdr.append("II", 2);
    putU16(42);
    putU32(ifdOffset);
    putU16(kNumTags);
    putTag(256, 4, 1, static_cast<std::uint32_t>(width));
    putTag(257, 4, 1, static_cast<std::uint32_t>(height));
    putTag(258, 3, 1, 32);
    putTag(259, 3, 1, 1);
    putTag(262, 3, 1, 1);
    putTag(273, 4, 1, dataOffset);
    putTag(277, 3, 1, 1);
    putTag(278, 4, 1, static_cast<std::uint32_t>(height));
    putTag(279, 4, 1, stripBytes);
    putTag(339, 3, 1, 3);
    putU32(0);
    (void)voxelSizeMm;

    if (f.write(hdr) != hdr.size() ||
        f.write(reinterpret_cast<const char *>(pixels), stripBytes) != static_cast<qint64>(stripBytes) ||
        !f.commit()) {
        if (error) *error = QStringLiteral("Failed writing float32 TIFF %1").arg(path);
        return false;
    }
    return true;
}

bool writeReconMetadataJson(const QString &path,
                            const DatasetScanInfo &info,
                            const HelicalGeometryParams &params,
                            const HelicalRoiBox &roi,
                            const HelicalExportOptions &exportOpts,
                            const HardwareSchedule &schedule,
                            float usedFloatMin,
                            float usedFloatMax,
                            int totalSlices,
                            QString *error) {
    QJsonObject obj;
    obj.insert(QStringLiteral("schemaVersion"), 1);
    obj.insert(QStringLiteral("algorithm"), QStringLiteral("Native Katsevich Exact Helical CT (CTStudio)"));
    obj.insert(QStringLiteral("inputDir"), info.directory);
    obj.insert(QStringLiteral("outputDir"), exportOpts.outputDir);
    obj.insert(QStringLiteral("detRows"), params.detRows);
    obj.insert(QStringLiteral("detCols"), params.detCols);
    obj.insert(QStringLiteral("pixelSizeMm"), params.pixelSizeMm);
    obj.insert(QStringLiteral("voxelSizeMm"), params.voxelSizeMm);
    obj.insert(QStringLiteral("sodMm"), params.sodMm);
    obj.insert(QStringLiteral("sddMm"), params.sddMm);
    obj.insert(QStringLiteral("pitchMmPerTurn"), params.pitchMmPerTurn);
    obj.insert(QStringLiteral("projsPerTurn"), params.projsPerTurn);
    obj.insert(QStringLiteral("totalFrames"), params.totalFrames);
    obj.insert(QStringLiteral("uCorPx"), params.uCorPx);
    obj.insert(QStringLiteral("rotationClockwise"), params.rotationDir == RotationDirection::Clockwise);
    obj.insert(QStringLiteral("helicalUpward"), params.helicalDir == HelicalDirection::Upward);
    obj.insert(QStringLiteral("verticalFlip"), params.verticalFlip);
    obj.insert(QStringLiteral("rebinRows"), params.rebinRows);
    obj.insert(QStringLiteral("tdSmooth"), params.tdSmooth);
    obj.insert(QStringLiteral("roiXMm"), QJsonArray{roi.xMinMm, roi.xMaxMm});
    obj.insert(QStringLiteral("roiYMm"), QJsonArray{roi.yMinMm, roi.yMaxMm});
    obj.insert(QStringLiteral("roiZMm"), QJsonArray{roi.zMinMm, roi.zMaxMm});
    obj.insert(QStringLiteral("sliceWidth"), roi.nx(params.voxelSizeMm));
    obj.insert(QStringLiteral("sliceHeight"), roi.ny(params.voxelSizeMm));
    obj.insert(QStringLiteral("totalSlices"), totalSlices);
    obj.insert(QStringLiteral("bitDepth"), exportOpts.bitDepth == OutputBitDepth::UInt16 ? 16 : 32);
    obj.insert(QStringLiteral("floatMin"), static_cast<double>(usedFloatMin));
    obj.insert(QStringLiteral("floatMax"), static_cast<double>(usedFloatMax));
    obj.insert(QStringLiteral("hardwareSchedule"), schedule.summaryText);

    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error) *error = QStringLiteral("Failed to write metadata %1").arg(path);
        return false;
    }
    f.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
    if (!f.commit()) {
        if (error) *error = QStringLiteral("Failed to commit metadata %1").arg(path);
        return false;
    }
    return true;
}

} // namespace ct::helical
