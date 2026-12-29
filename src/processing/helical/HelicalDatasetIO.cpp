#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalRawIO.h"

#include "io/CtImageCodec.h"

#include <QCollator>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>

namespace ct::helical {
namespace {

bool readU32LE(const QByteArray &hdr, int index32, std::uint32_t *out) {
    const int off = index32 * 4;
    if (off + 4 > hdr.size()) return false;
    *out = qFromLittleEndian<quint32>(reinterpret_cast<const uchar *>(hdr.constData() + off));
    return true;
}

bool readF32LE(const QByteArray &hdr, int index32, float *out) {
    std::uint32_t u = 0;
    if (!readU32LE(hdr, index32, &u)) return false;
    std::memcpy(out, &u, sizeof(float));
    return std::isfinite(*out);
}

bool parseRvctHeaderFile(const QString &path, HelicalGeometryParams *p, QString *summary) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray hdr = f.read(256);
    if (hdr.size() < 256) return false;

    std::uint32_t cols = 0, rows = 0, fullRows = 0, totalFrames = 0, projsPerTurn = 0;
    float sod = 0.0f, sdd = 0.0f, vox = 0.0f, psize = 0.0f, pitch = 0.0f, turns = 0.0f;
    float cropT = 0.0f, cropB = 0.0f, fullCy = 0.0f, topMm = 0.0f, botMm = 0.0f;
    readF32LE(hdr, 17, &sod); readF32LE(hdr, 18, &sdd);
    readF32LE(hdr, 20, &vox); readF32LE(hdr, 21, &psize);
    readU32LE(hdr, 22, &cols); readU32LE(hdr, 23, &rows);
    readF32LE(hdr, 26, &cropT); readF32LE(hdr, 27, &cropB);
    readU32LE(hdr, 29, &fullRows); readF32LE(hdr, 33, &fullCy);
    readU32LE(hdr, 37, &totalFrames);
    readF32LE(hdr, 41, &topMm); readF32LE(hdr, 42, &botMm);
    readF32LE(hdr, 48, &pitch); readF32LE(hdr, 49, &turns); readU32LE(hdr, 51, &projsPerTurn);

    const qint64 payloadBytes = f.size() - 256;
    const bool dimsMatch = cols > 0 && rows > 0 &&
                           static_cast<qint64>(cols) * static_cast<qint64>(rows) * 4 == payloadBytes;
    if (!dimsMatch) return false;

    p->detCols = static_cast<int>(cols);
    p->detRows = static_cast<int>(rows);
    if (sod > 1.0f && sod < 10000.0f) p->sodMm = sod;
    if (sdd > sod && sdd < 20000.0f) p->sddMm = sdd;
    if (psize > 0.001f && psize < 10.0f) p->pixelSizeMm = psize;
    if (vox > 0.0001f && vox < 10.0f) {
        p->voxelSizeMm = vox;
    } else if (p->sodMm > 1.0 && p->sddMm > p->sodMm) {
        p->voxelSizeMm = p->pixelSizeMm / (p->sddMm / p->sodMm);
    }
    if (pitch > 0.0f && pitch < 2000.0f) p->pitchMmPerTurn = pitch;
    if (turns > 0.0f && turns < 200.0f) p->turns = turns;
    if (projsPerTurn >= 16 && projsPerTurn <= 20000) p->projsPerTurn = static_cast<int>(projsPerTurn);
    if (totalFrames > 0) p->totalFrames = static_cast<int>(totalFrames);
    p->uCorPx = 0.5 * static_cast<double>(p->detCols - 1);
    double parsedVc = -1.0;
    p->vCenterPx = resolveVerticalCenterFromCrop(p->detRows, p->verticalFlip, cropT, cropB, static_cast<int>(fullRows),
                                                 fullCy, topMm, botMm, p->voxelSizeMm, &parsedVc)
                       ? parsedVc
                       : 0.5 * static_cast<double>(p->detRows - 1);
    if (summary) *summary = QStringLiteral(".rvct 256B header");
    return true;
}

bool parseHeaderIni(const QString &iniPath, HelicalGeometryParams *p, QString *summary) {
    if (!QFileInfo::exists(iniPath)) return false;
    QSettings ini(iniPath, QSettings::IniFormat);
    bool gotAny = false;
    auto readDouble = [&](const QString &key, double *dst, double lo, double hi) {
        if (!ini.contains(key)) return;
        bool ok = false;
        const double v = ini.value(key).toDouble(&ok);
        if (ok && v > lo && v < hi) {
            *dst = v;
            gotAny = true;
        }
    };
    readDouble(QStringLiteral("Reconstruction/fFOD"), &p->sodMm, 1.0, 10000.0);
    readDouble(QStringLiteral("Reconstruction/fFDD"), &p->sddMm, 1.0, 20000.0);
    readDouble(QStringLiteral("Reconstruction/fVoxelSize"), &p->voxelSizeMm, 0.0001, 10.0);
    readDouble(QStringLiteral("Reconstruction/fPlxelSize"), &p->pixelSizeMm, 0.001, 10.0);
    readDouble(QStringLiteral("Reconstruction/fPixelSize"), &p->pixelSizeMm, 0.001, 10.0);
    double iniCy = -1.0;
    const double maxV = static_cast<double>(std::max(1, p->detRows) - 1);
    for (const auto &k : {QStringLiteral("Reconstruction/fCenterY"), QStringLiteral("Reconstruction/fVCenter")}) {
        if (!ini.contains(k)) continue;
        bool ok = false;
        const double v = ini.value(k).toString().trimmed().toDouble(&ok);
        if (ok && std::isfinite(v) && v >= 0.0 && v <= maxV) { iniCy = v; gotAny = true; }
    }
    if (iniCy >= 0.0) p->vCenterPx = p->verticalFlip ? (maxV - iniCy) : iniCy;
    if (ini.contains(QStringLiteral("CTScan/nTotalFrames"))) {
        const int n = ini.value(QStringLiteral("CTScan/nTotalFrames")).toInt();
        if (n > 0) { p->totalFrames = n; gotAny = true; }
    }
    if (gotAny && summary) {
        if (!summary->isEmpty()) *summary += QStringLiteral(" + ");
        *summary += QStringLiteral("header.ini");
    }
    return gotAny;
}

bool parseGeometryJson(const QString &jsonPath, HelicalGeometryParams *p, QString *summary) {
    QFile f(jsonPath);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (!doc.isObject()) return false;
    const QJsonObject o = doc.object();
    bool gotAny = false;
    auto pick = [&](const QStringList &keys, double *dst, double lo, double hi) {
        for (const auto &k : keys) {
            if (!o.contains(k)) continue;
            const double v = o.value(k).toDouble(0.0);
            if (v > lo && v < hi) { *dst = v; gotAny = true; return; }
        }
    };
    pick({QStringLiteral("sodMm"), QStringLiteral("SOD"), QStringLiteral("fFOD")}, &p->sodMm, 1.0, 10000.0);
    pick({QStringLiteral("sddMm"), QStringLiteral("SDD"), QStringLiteral("fFDD")}, &p->sddMm, 1.0, 20000.0);
    pick({QStringLiteral("pixelSizeMm"), QStringLiteral("pixel_size_mm")}, &p->pixelSizeMm, 0.001, 10.0);
    pick({QStringLiteral("voxelSizeMm"), QStringLiteral("voxel_size_mm")}, &p->voxelSizeMm, 0.0001, 10.0);
    pick({QStringLiteral("pitchMmPerTurn"), QStringLiteral("pitch_mm_per_turn")}, &p->pitchMmPerTurn, 0.01, 2000.0);
    pick({QStringLiteral("turns")}, &p->turns, 0.1, 200.0);
    const double maxV = static_cast<double>(std::max(1, p->detRows) - 1);
    for (const auto &k : {QStringLiteral("vCenterPx"), QStringLiteral("centerRow"), QStringLiteral("detectorCenterV")}) {
        const QJsonValue val = o.value(k);
        if (!val.isDouble()) continue;
        const double v = val.toDouble(-1.0);
        if (std::isfinite(v) && v >= 0.0 && v <= maxV) { p->vCenterPx = v; gotAny = true; break; }
    }
    if (o.contains(QStringLiteral("projsPerTurn"))) {
        const int n = o.value(QStringLiteral("projsPerTurn")).toInt();
        if (n >= 16) { p->projsPerTurn = n; gotAny = true; }
    }
    if (gotAny && summary) {
        if (!summary->isEmpty()) *summary += QStringLiteral(" + ");
        *summary += QStringLiteral("geometry.json");
    }
    return gotAny;
}

void parseReportJson(const QString &reportPath,
                     const QStringList &framePaths,
                     std::vector<FrameLinearMapping> *mappings,
                     QString *summary) {
    QFile f(reportPath);
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (!doc.isObject()) return;
    const QJsonArray entries = doc.object().value(QStringLiteral("entries")).toArray();
    if (entries.isEmpty()) return;

    QHash<QString, FrameLinearMapping> byName;
    byName.reserve(entries.size());
    bool anyMapped = false;
    for (const QJsonValue &v : entries) {
        const QJsonObject e = v.toObject();
        const bool mapped = e.value(QStringLiteral("mapped")).toBool(false);
        const double slope = e.value(QStringLiteral("slope")).toDouble(1.0);
        const double intercept = e.value(QStringLiteral("intercept")).toDouble(0.0);
        const QString outName = QFileInfo(e.value(QStringLiteral("output")).toString()).fileName();
        if (!outName.isEmpty() && mapped && std::isfinite(slope) && std::isfinite(intercept)) {
            byName.insert(outName, FrameLinearMapping{true, slope, intercept});
            anyMapped = true;
        }
    }
    if (!anyMapped) return;

    mappings->assign(static_cast<std::size_t>(framePaths.size()), FrameLinearMapping{});
    for (int i = 0; i < framePaths.size(); ++i) {
        const QString fn = QFileInfo(framePaths[i]).fileName();
        const auto it = byName.constFind(fn);
        if (it != byName.constEnd()) {
            (*mappings)[static_cast<std::size_t>(i)] = it.value();
        }
    }
    if (summary) {
        if (!summary->isEmpty()) *summary += QStringLiteral(" + ");
        *summary += QStringLiteral("report.json");
    }
}

bool solve3x3(double a[3][3], double b[3], double x[3]) {
    for (int i = 0; i < 3; ++i) {
        int piv = i;
        for (int r = i + 1; r < 3; ++r) {
            if (std::abs(a[r][i]) > std::abs(a[piv][i])) piv = r;
        }
        if (std::abs(a[piv][i]) < 1e-14) return false;
        if (piv != i) {
            for (int c = i; c < 3; ++c) std::swap(a[i][c], a[piv][c]);
            std::swap(b[i], b[piv]);
        }
        for (int r = i + 1; r < 3; ++r) {
            const double factor = a[r][i] / a[i][i];
            for (int c = i; c < 3; ++c) a[r][c] -= factor * a[i][c];
            b[r] -= factor * b[i];
        }
    }
    for (int i = 2; i >= 0; --i) {
        double s = b[i];
        for (int c = i + 1; c < 3; ++c) s -= a[i][c] * x[c];
        x[i] = s / a[i][i];
    }
    return true;
}

bool fit2DPlaneToPureAirRows(const std::vector<float> &avgFrame,
                             int rows,
                             int cols,
                             std::vector<float> *outPlane,
                             double *outRms) {
    // Detect pure-air rows: rows whose mean intensity is within 98.5% of the top-5% row mean
    std::vector<double> rowMeans(rows, 0.0);
    for (int r = 0; r < rows; ++r) {
        double s = 0.0;
        const float *rowPtr = avgFrame.data() + static_cast<std::size_t>(r) * cols;
        for (int c = 0; c < cols; ++c) s += rowPtr[c];
        rowMeans[r] = s / static_cast<double>(cols);
    }
    std::vector<double> sortedMeans = rowMeans;
    std::sort(sortedMeans.begin(), sortedMeans.end());
    const double highRef = sortedMeans[static_cast<std::size_t>(rows * 95 / 100)];
    const double threshold = highRef * 0.975;

    std::vector<int> airRows;
    airRows.reserve(rows);
    for (int r = 0; r < rows; ++r) {
        if (rowMeans[r] >= threshold) airRows.push_back(r);
    }
    if (static_cast<int>(airRows.size()) < std::max(16, rows / 20)) {
        // Fallback: use all rows
        airRows.resize(rows);
        std::iota(airRows.begin(), airRows.end(), 0);
    }

    double ata[3][3] = {};
    double atb[3] = {};
    const int rStep = std::max(1, static_cast<int>(airRows.size()) / 120);
    const int cStep = std::max(1, cols / 100);
    const int cMargin = std::min(20, cols / 10);

    for (std::size_t ir = 0; ir < airRows.size(); ir += static_cast<std::size_t>(rStep)) {
        const int r = airRows[ir];
        const float *rowPtr = avgFrame.data() + static_cast<std::size_t>(r) * cols;
        for (int c = cMargin; c < cols - cMargin; c += cStep) {
            const double v = rowPtr[c];
            if (!std::isfinite(v) || v <= 0.0) continue;
            const double f[3] = {1.0, static_cast<double>(r), static_cast<double>(c)};
            for (int i = 0; i < 3; ++i) {
                atb[i] += f[i] * v;
                for (int j = 0; j < 3; ++j) ata[i][j] += f[i] * f[j];
            }
        }
    }

    double coef[3] = {highRef, 0.0, 0.0};
    if (!solve3x3(ata, atb, coef) || coef[0] <= 1.0) {
        coef[0] = std::max(1.0, highRef);
        coef[1] = 0.0;
        coef[2] = 0.0;
    }

    outPlane->resize(static_cast<std::size_t>(rows) * static_cast<std::size_t>(cols));
    for (int r = 0; r < rows; ++r) {
        float *dst = outPlane->data() + static_cast<std::size_t>(r) * cols;
        const double base = coef[0] + coef[1] * static_cast<double>(r);
        for (int c = 0; c < cols; ++c) {
            const double val = base + coef[2] * static_cast<double>(c);
            dst[c] = static_cast<float>(std::max(1.0, val));
        }
    }

    if (outRms) {
        double sq = 0.0;
        std::size_t cnt = 0;
        for (std::size_t ir = 0; ir < airRows.size(); ir += static_cast<std::size_t>(rStep)) {
            const int r = airRows[ir];
            const float *src = avgFrame.data() + static_cast<std::size_t>(r) * cols;
            const float *fit = outPlane->data() + static_cast<std::size_t>(r) * cols;
            for (int c = cMargin; c < cols - cMargin; c += cStep) {
                const double d = static_cast<double>(src[c]) - static_cast<double>(fit[c]);
                sq += d * d;
                ++cnt;
            }
        }
        *outRms = cnt > 0 ? std::sqrt(sq / static_cast<double>(cnt)) : 0.0;
    }
    return true;
}

} // namespace

DatasetScanInfo scanProjectionDataset(const QString &directory, bool forceRawBinary) {
    DatasetScanInfo info;
    info.directory = directory;
    QDir dir(directory);
    if (!dir.exists()) {
        info.errorText = QStringLiteral("Directory does not exist: %1").arg(directory);
        return info;
    }

    QCollator collator;
    collator.setNumericMode(true);
    auto natSort = [&](QStringList &list) {
        std::sort(list.begin(), list.end(), [&](const QString &a, const QString &b) {
            return collator.compare(a, b) < 0;
        });
    };

    if (forceRawBinary) {
        QStringList raws = discoverRawFrameFiles(directory, true);
        if (raws.isEmpty()) {
            info.errorText = QStringLiteral("No binary projection files found in %1").arg(directory);
            return info;
        }
        info.format = ProjectionFormat::RawBinary;
        info.framePaths = std::move(raws);
        info.detectedParams.forceRawBinary = true;
        info.metadataSourceSummary = QStringLiteral("RAW binary sequence (%1 files)").arg(info.framePaths.size());
    } else {
        const QStringList allFiles = dir.entryList(QDir::Files | QDir::Readable, QDir::NoSort);
        QStringList rvcts, tiffs;
        for (const QString &fn : allFiles) {
            const QString lower = fn.toLower();
            if (lower.endsWith(QStringLiteral(".rvct"))) {
                rvcts.append(dir.filePath(fn));
            } else if (lower.endsWith(QStringLiteral(".tif")) || lower.endsWith(QStringLiteral(".tiff"))) {
                tiffs.append(dir.filePath(fn));
            }
        }
        if (!rvcts.isEmpty()) {
            natSort(rvcts);
            info.format = ProjectionFormat::RvctFloat32;
            info.framePaths = std::move(rvcts);
        } else if (!tiffs.isEmpty()) {
            natSort(tiffs);
            info.format = ProjectionFormat::TiffUInt16;
            info.framePaths = std::move(tiffs);
        } else {
            QStringList raws = discoverRawFrameFiles(directory, false);
            if (!raws.isEmpty()) {
                info.format = ProjectionFormat::RawBinary;
                info.framePaths = std::move(raws);
                info.metadataSourceSummary = QStringLiteral("RAW binary sequence (%1 files)").arg(info.framePaths.size());
            } else {
                info.errorText = QStringLiteral("No .rvct, .tif/.tiff, or raw binary projection files found in %1").arg(directory);
                return info;
            }
        }
    }

    auto &p = info.detectedParams;
    p.totalFrames = info.framePaths.size();

    // 1. Try .rvct binary header first
    if (info.format == ProjectionFormat::RvctFloat32) {
        if (parseRvctHeaderFile(info.framePaths.first(), &p, &info.metadataSourceSummary)) {
            info.hasMetadataFile = true;
        }
    } else if (info.format == ProjectionFormat::TiffUInt16 || info.format == ProjectionFormat::TiffFloat32) {
        // Probe first TIFF for dimensions & pixel type
        io::LoadedCtImage probe;
        QString loadErr;
        if (io::loadCtImageFile(info.framePaths.first(), &probe, &loadErr, -1,
                                io::ImageDecodeOptions::forBatch()) &&
            probe.native && probe.native->hasPixelData()) {
            p.detCols = probe.native->width;
            p.detRows = probe.native->height;
            if (probe.native->type == io::RawPixelType::Float32) {
                info.format = ProjectionFormat::TiffFloat32;
            }
            p.uCorPx = 0.5 * static_cast<double>(p.detCols - 1);
            info.metadataSourceSummary = QStringLiteral("TIFF (%1x%2)").arg(p.detCols).arg(p.detRows);
        } else {
            info.errorText = QStringLiteral("Failed to probe first TIFF: %1").arg(loadErr);
            return info;
        }
    }

    // 2. Check header.ini in projection dir and parent dir
    const QString iniLocal = dir.filePath(QStringLiteral("header.ini"));
    const QString iniParent = QDir(dir.filePath(QStringLiteral(".."))).filePath(QStringLiteral("header.ini"));
    const QString iniGrand = QDir(dir.filePath(QStringLiteral("../.."))).filePath(QStringLiteral("header.ini"));
    if (QFileInfo::exists(iniLocal)) {
        info.hasMetadataFile |= parseHeaderIni(iniLocal, &p, &info.metadataSourceSummary);
    } else if (QFileInfo::exists(iniParent)) {
        info.hasMetadataFile |= parseHeaderIni(iniParent, &p, &info.metadataSourceSummary);
    } else if (QFileInfo::exists(iniGrand)) {
        info.hasMetadataFile |= parseHeaderIni(iniGrand, &p, &info.metadataSourceSummary);
    }

    // 3. Check geometry.json in dir or parent
    const QString geomLocal = dir.filePath(QStringLiteral("geometry.json"));
    const QString geomParent = QDir(dir.filePath(QStringLiteral(".."))).filePath(QStringLiteral("geometry.json"));
    if (QFileInfo::exists(geomLocal)) {
        info.hasMetadataFile |= parseGeometryJson(geomLocal, &p, &info.metadataSourceSummary);
    } else if (QFileInfo::exists(geomParent)) {
        info.hasMetadataFile |= parseGeometryJson(geomParent, &p, &info.metadataSourceSummary);
    }

    // 4. Check report.json (linear uint16 mapping)
    const QString reportLocal = dir.filePath(QStringLiteral("report.json"));
    if (QFileInfo::exists(reportLocal)) {
        parseReportJson(reportLocal, info.framePaths, &info.frameMappings, &info.metadataSourceSummary);
    }

    // Keep totalFrames aligned with actual discovered files
    p.totalFrames = info.framePaths.size();
    if (p.projsPerTurn <= 0 || p.projsPerTurn > p.totalFrames) {
        p.projsPerTurn = std::min(1440, p.totalFrames);
    }
    p.turns = static_cast<double>(p.totalFrames) / static_cast<double>(std::max(1, p.projsPerTurn));
    if (p.sodMm > 1.0 && p.sddMm > p.sodMm) {
        p.voxelSizeMm = p.pixelSizeMm / (p.sddMm / p.sodMm);
    }
    p.airFrameEnd = std::max(0, p.totalFrames - 1);
    p.airFrameStart = std::max(0, p.airFrameEnd - 4);

    // Suggest safe default ROI covering full PI-interval & ~96% detector width at isocenter
    // (no hardcoded mm cap so large detectors like 2173+ cols never clip off-center parts).
    const double detWidthIsoMm = static_cast<double>(p.detCols) * p.voxelSizeMm;
    const double halfFov = 0.48 * detWidthIsoMm;
    const double halfFanRad = std::asin(std::clamp(halfFov / std::max(1.0, p.sodMm), 0.0, 0.95));
    const double piMarginFrames = (0.5 * 3.14159265358979323846 + halfFanRad) /
                                  (2.0 * 3.14159265358979323846) * static_cast<double>(p.projsPerTurn) + 20.0;
    const double halfTotalZ = 0.5 * static_cast<double>(p.totalFrames) * p.dzPerFrameMm();
    const double marginZ = std::min(halfTotalZ * 0.8, piMarginFrames * p.dzPerFrameMm());
    info.suggestedRoi.xMinMm = -halfFov;
    info.suggestedRoi.xMaxMm = halfFov;
    info.suggestedRoi.yMinMm = -halfFov;
    info.suggestedRoi.yMaxMm = halfFov;
    info.suggestedRoi.zMinMm = -halfTotalZ + marginZ;
    info.suggestedRoi.zMaxMm = halfTotalZ - marginZ;

    info.valid = (p.detCols > 0 && p.detRows > 0 && p.totalFrames > 0);
    return info;
}

bool loadProjectionFloat32(const DatasetScanInfo &info,
                           const HelicalGeometryParams &params,
                           int frameIndex,
                           std::vector<float> *outPixels,
                           QString *error,
                           const CommittedSliceRecord *expectedFileRecord) {
    if (!outPixels || frameIndex < 0 || frameIndex >= info.framePaths.size()) {
        if (error) *error = QStringLiteral("Invalid projection frame index %1").arg(frameIndex);
        return false;
    }
    const QString &path = info.framePaths[frameIndex];
    const std::size_t expectedCount =
        static_cast<std::size_t>(params.detRows) * static_cast<std::size_t>(params.detCols);

    if (params.forceRawBinary || info.format == ProjectionFormat::RawBinary) {
        return readRawProjectionFrameFloat32(path, params.detRows, params.detCols,
                                             params.rawHeaderBytes, params.rawPixelType,
                                             params.rawBigEndian, outPixels, error, expectedFileRecord);
    }
    if (info.format == ProjectionFormat::RvctFloat32) {
        return readRawProjectionFrameFloat32(path, params.detRows, params.detCols,
                                             256, RawProjectionPixelType::Float32,
                                             false, outPixels, error, expectedFileRecord);
    }

    // TIFF path via CTStudio's fast native codec (verify before & after decode when pinned)
    if (expectedFileRecord && !verifyFileMatchesRecord(path, *expectedFileRecord, error)) return false;
    io::LoadedCtImage loaded;
    QString err;
    if (!io::loadCtImageFile(path, &loaded, &err, -1, io::ImageDecodeOptions::forBatch())) {
        if (error) *error = err;
        return false;
    }
    if (expectedFileRecord && !verifyFileMatchesRecord(path, *expectedFileRecord, error)) return false;
    if (!loaded.native || !loaded.native->hasPixelData() ||
        loaded.native->width != params.detCols || loaded.native->height != params.detRows) {
        if (error) {
            *error = QStringLiteral("Frame %1 dimension mismatch (%2x%3 != %4x%5)")
                         .arg(frameIndex)
                         .arg(loaded.native ? loaded.native->width : 0)
                         .arg(loaded.native ? loaded.native->height : 0)
                         .arg(params.detCols)
                         .arg(params.detRows);
        }
        return false;
    }

    outPixels->resize(expectedCount);
    const auto &plane = *loaded.native;
    const auto *baseBytes = static_cast<const std::uint8_t *>(plane.nativeDataPtr());
    const std::size_t rowStride = plane.nativeRowStrideBytes();
    if (plane.type == io::RawPixelType::Float32 && baseBytes) {
        for (int r = 0; r < params.detRows; ++r) {
            std::memcpy(outPixels->data() + static_cast<std::size_t>(r) * params.detCols,
                        baseBytes + static_cast<std::size_t>(r) * rowStride,
                        static_cast<std::size_t>(params.detCols) * sizeof(float));
        }
    } else if (plane.type == io::RawPixelType::UInt16 && baseBytes) {
        const bool hasMap = static_cast<std::size_t>(frameIndex) < info.frameMappings.size() &&
                            info.frameMappings[static_cast<std::size_t>(frameIndex)].mapped;
        const float sl = hasMap ? static_cast<float>(info.frameMappings[static_cast<std::size_t>(frameIndex)].slope) : 1.0f;
        const float ic = hasMap ? static_cast<float>(info.frameMappings[static_cast<std::size_t>(frameIndex)].intercept) : 0.0f;
        for (int r = 0; r < params.detRows; ++r) {
            const auto *srcRow = reinterpret_cast<const std::uint16_t *>(baseBytes + static_cast<std::size_t>(r) * rowStride);
            float *dstRow = outPixels->data() + static_cast<std::size_t>(r) * params.detCols;
            if (hasMap) {
                for (int c = 0; c < params.detCols; ++c) dstRow[c] = static_cast<float>(srcRow[c]) * sl + ic;
            } else {
                for (int c = 0; c < params.detCols; ++c) dstRow[c] = static_cast<float>(srcRow[c]);
            }
        }
    } else if (plane.type == io::RawPixelType::UInt8 && baseBytes) {
        for (int r = 0; r < params.detRows; ++r) {
            const auto *srcRow = baseBytes + static_cast<std::size_t>(r) * rowStride;
            float *dstRow = outPixels->data() + static_cast<std::size_t>(r) * params.detCols;
            for (int c = 0; c < params.detCols; ++c) dstRow[c] = static_cast<float>(srcRow[c]);
        }
    } else {
        for (int r = 0; r < params.detRows; ++r) {
            float *dst = outPixels->data() + static_cast<std::size_t>(r) * params.detCols;
            for (int c = 0; c < params.detCols; ++c) {
                dst[c] = static_cast<float>(plane.value(c, r));
            }
        }
    }
    return true;
}

bool estimateAirField(const DatasetScanInfo &info,
                      const HelicalGeometryParams &params,
                      std::vector<float> *outAirPlane,
                      QString *summaryOut,
                      QString *error) {
    const std::size_t count =
        static_cast<std::size_t>(params.detRows) * static_cast<std::size_t>(params.detCols);

    if (params.airMode == AirFieldMode::FixedScalar) {
        const float val = static_cast<float>(std::max(1.0, params.airFixedValue));
        outAirPlane->assign(count, val);
        if (summaryOut) *summaryOut = QStringLiteral("Fixed I0 = %1").arg(val, 0, 'f', 1);
        return true;
    }

    if (params.airMode == AirFieldMode::ExternalFile) {
        const QString lo = params.airExternalPath.toLower();
        DatasetScanInfo tmpInfo;
        tmpInfo.valid = true;
        tmpInfo.framePaths = {params.airExternalPath};
        if (params.forceRawBinary || isKnownRawProjectionExtension(lo)) {
            tmpInfo.format = ProjectionFormat::RawBinary;
        } else if (lo.endsWith(QStringLiteral(".rvct"))) {
            tmpInfo.format = ProjectionFormat::RvctFloat32;
        } else {
            tmpInfo.format = ProjectionFormat::TiffUInt16;
        }
        if (!loadProjectionFloat32(tmpInfo, params, 0, outAirPlane, error)) {
            if (error && !error->startsWith(QStringLiteral("External flat-field"))) {
                *error = QStringLiteral("External flat-field load failed: %1").arg(*error);
            }
            return false;
        }
        for (float &v : *outAirPlane) v = std::max(1.0f, v);
        if (summaryOut) *summaryOut = QStringLiteral("External file: %1").arg(QFileInfo(params.airExternalPath).fileName());
        return true;
    }

    const int frameCount = static_cast<int>(info.framePaths.size());
    int kStart = std::clamp(params.airFrameStart, 0, frameCount - 1);
    int kEnd = std::clamp(params.airFrameEnd, kStart, frameCount - 1);

    if (params.airMode == AirFieldMode::AutoPureAirPlane) {
        // Pick end frames vs start frames whichever has brighter average (pure air end of helical scan)
        std::vector<float> firstF, lastF;
        double meanFirst = 0.0, meanLast = 0.0;
        if (loadProjectionFloat32(info, params, 0, &firstF, nullptr)) {
            for (std::size_t i = 0; i < firstF.size(); i += 16) meanFirst += firstF[i];
        }
        if (loadProjectionFloat32(info, params, frameCount - 1, &lastF, nullptr)) {
            for (std::size_t i = 0; i < lastF.size(); i += 16) meanLast += lastF[i];
        }
        if (meanFirst > meanLast * 1.03) {
            kStart = 0;
            kEnd = std::min(4, frameCount - 1);
        } else {
            kEnd = frameCount - 1;
            kStart = std::max(0, kEnd - 4);
        }
    }

    std::vector<float> avg(count, 0.0f);
    std::vector<float> tmp;
    int used = 0;
    for (int k = kStart; k <= kEnd; ++k) {
        if (!loadProjectionFloat32(info, params, k, &tmp, error)) return false;
        for (std::size_t i = 0; i < count; ++i) avg[i] += tmp[i];
        ++used;
    }
    if (used <= 0) {
        if (error) *error = QStringLiteral("No air frames available");
        return false;
    }
    const float inv = 1.0f / static_cast<float>(used);
    for (float &v : avg) v *= inv;

    double rms = 0.0;
    fit2DPlaneToPureAirRows(avg, params.detRows, params.detCols, outAirPlane, &rms);
    if (summaryOut) {
        *summaryOut = QStringLiteral("2D air plane (frames %1..%2, rms=%3)")
                          .arg(kStart)
                          .arg(kEnd)
                          .arg(rms, 0, 'f', 2);
    }
    return true;
}

namespace {

std::uint16_t readU16TiffLeBe(const unsigned char *p, bool bigEndian) {
    return bigEndian ? qFromBigEndian<quint16>(p) : qFromLittleEndian<quint16>(p);
}

std::uint32_t readU32TiffLeBe(const unsigned char *p, bool bigEndian) {
    return bigEndian ? qFromBigEndian<quint32>(p) : qFromLittleEndian<quint32>(p);
}

bool readTiffUintArray(QFile &f,
                       std::uint64_t fSizeU64,
                       bool bigEndian,
                       std::uint16_t type,
                       std::uint32_t count,
                       const unsigned char *valBytes,
                       std::vector<std::uint64_t> *out) {
    if (!out || count == 0 || count > 65536u) return false;
    std::uint64_t elemBytes = 0;
    if (type == 3u) elemBytes = 2ULL;      // SHORT
    else if (type == 4u) elemBytes = 4ULL; // LONG
    else return false;

    const std::uint64_t totalBytes = static_cast<std::uint64_t>(count) * elemBytes;
    out->clear();
    out->reserve(count);

    if (totalBytes <= 4ULL) {
        for (std::uint32_t i = 0; i < count; ++i) {
            const unsigned char *p = valBytes + static_cast<std::size_t>(i) * elemBytes;
            out->push_back(type == 3u ? static_cast<std::uint64_t>(readU16TiffLeBe(p, bigEndian))
                                      : static_cast<std::uint64_t>(readU32TiffLeBe(p, bigEndian)));
        }
        return true;
    }

    const std::uint64_t arrOff = static_cast<std::uint64_t>(readU32TiffLeBe(valBytes, bigEndian));
    if (arrOff < 8ULL || arrOff > fSizeU64 || totalBytes > fSizeU64 - arrOff) return false;
    if (!f.seek(static_cast<qint64>(arrOff))) return false;
    const QByteArray buf = f.read(static_cast<qint64>(totalBytes));
    if (static_cast<std::uint64_t>(buf.size()) != totalBytes) return false;

    const auto *base = reinterpret_cast<const unsigned char *>(buf.constData());
    for (std::uint32_t i = 0; i < count; ++i) {
        const unsigned char *p = base + static_cast<std::size_t>(i) * elemBytes;
        out->push_back(type == 3u ? static_cast<std::uint64_t>(readU16TiffLeBe(p, bigEndian))
                                  : static_cast<std::uint64_t>(readU32TiffLeBe(p, bigEndian)));
    }
    return true;
}

} // namespace

bool validateExistingSliceTiff(const QString &path, int expectedWidth, int expectedHeight, OutputBitDepth bitDepth) {
    if (expectedWidth <= 0 || expectedHeight <= 0) return false;
    QFile f(path);
    if (!f.exists()) return false;
    const std::uint64_t bps = (bitDepth == OutputBitDepth::UInt16) ? 2ULL : 4ULL;
    const std::uint64_t expectedPixelBytes =
        static_cast<std::uint64_t>(expectedWidth) * static_cast<std::uint64_t>(expectedHeight) * bps;
    const qint64 fSize = f.size();
    if (fSize <= 16) return false;
    const std::uint64_t fSizeU64 = static_cast<std::uint64_t>(fSize);
    if (fSizeU64 < expectedPixelBytes + 8ULL) return false;
    if (!f.open(QIODevice::ReadOnly)) return false;

    unsigned char hdr[8]{};
    if (f.read(reinterpret_cast<char *>(hdr), 8) != 8) return false;
    bool bigEndian = false;
    if (hdr[0] == 'I' && hdr[1] == 'I') bigEndian = false;
    else if (hdr[0] == 'M' && hdr[1] == 'M') bigEndian = true;
    else return false;

    if (readU16TiffLeBe(hdr + 2, bigEndian) != 42u) return false;
    const std::uint64_t ifdOffset = static_cast<std::uint64_t>(readU32TiffLeBe(hdr + 4, bigEndian));
    if (ifdOffset < 8ULL || ifdOffset + 2ULL > fSizeU64) return false;
    if (!f.seek(static_cast<qint64>(ifdOffset))) return false;

    unsigned char cntBuf[2]{};
    if (f.read(reinterpret_cast<char *>(cntBuf), 2) != 2) return false;
    const std::uint16_t numEntries = readU16TiffLeBe(cntBuf, bigEndian);
    if (numEntries == 0u || numEntries > 256u) return false;
    const std::uint64_t ifdBytes = 2ULL + static_cast<std::uint64_t>(numEntries) * 12ULL + 4ULL;
    if (ifdBytes > fSizeU64 - ifdOffset) return false;
    const std::uint64_t ifdEnd = ifdOffset + ifdBytes;

    const QByteArray entries = f.read(static_cast<qint64>(numEntries) * 12);
    if (entries.size() != static_cast<qint64>(numEntries) * 12) return false;

    int imgW = -1;
    int imgH = -1;
    int bitsPerSample = -1;
    int compression = 1;
    int samplesPerPixel = 1;
    int sampleFormat = 1;
    std::uint64_t rowsPerStrip = static_cast<std::uint64_t>(expectedHeight);
    std::vector<std::uint64_t> stripOffsets;
    std::vector<std::uint64_t> stripByteCounts;
    bool hasStripOffsets = false;
    bool hasStripByteCounts = false;

    const auto *base = reinterpret_cast<const unsigned char *>(entries.constData());
    for (std::uint16_t i = 0; i < numEntries; ++i) {
        const unsigned char *e = base + static_cast<std::size_t>(i) * 12;
        const std::uint16_t tag = readU16TiffLeBe(e, bigEndian);
        const std::uint16_t type = readU16TiffLeBe(e + 2, bigEndian);
        const std::uint32_t count = readU32TiffLeBe(e + 4, bigEndian);
        if (tag == 273u) {
            if (!readTiffUintArray(f, fSizeU64, bigEndian, type, count, e + 8, &stripOffsets)) return false;
            hasStripOffsets = true;
            continue;
        }
        if (tag == 279u) {
            if (!readTiffUintArray(f, fSizeU64, bigEndian, type, count, e + 8, &stripByteCounts)) return false;
            hasStripByteCounts = true;
            continue;
        }
        if (count != 1u) continue;
        std::uint32_t val = 0;
        if (type == 3u) val = readU16TiffLeBe(e + 8, bigEndian);
        else if (type == 4u) val = readU32TiffLeBe(e + 8, bigEndian);
        else continue;

        if (tag == 256u) imgW = static_cast<int>(val);
        else if (tag == 257u) imgH = static_cast<int>(val);
        else if (tag == 258u) bitsPerSample = static_cast<int>(val);
        else if (tag == 259u) compression = static_cast<int>(val);
        else if (tag == 277u) samplesPerPixel = static_cast<int>(val);
        else if (tag == 278u) rowsPerStrip = static_cast<std::uint64_t>(val);
        else if (tag == 339u) sampleFormat = static_cast<int>(val);
    }

    if (imgW != expectedWidth || imgH != expectedHeight) return false;
    if (compression != 1 || samplesPerPixel != 1 || rowsPerStrip == 0ULL) return false;
    if (bitDepth == OutputBitDepth::UInt16) {
        if (bitsPerSample != 16 || (sampleFormat != 1 && sampleFormat != 0)) return false;
    } else {
        if (bitsPerSample != 32 || sampleFormat != 3) return false;
    }
    if (!hasStripOffsets || !hasStripByteCounts) return false;

    const std::uint64_t heightU64 = static_cast<std::uint64_t>(expectedHeight);
    const std::uint64_t rps = std::min<std::uint64_t>(rowsPerStrip, heightU64);
    const std::uint64_t expectedStrips = (heightU64 + rps - 1ULL) / rps;
    if (stripOffsets.size() != expectedStrips || stripByteCounts.size() != expectedStrips) return false;

    std::uint64_t coveredRows = 0ULL;
    for (std::uint64_t s = 0; s < expectedStrips; ++s) {
        const std::uint64_t stripRows = std::min<std::uint64_t>(rps, heightU64 - coveredRows);
        const std::uint64_t exactStripBytes = stripRows * static_cast<std::uint64_t>(expectedWidth) * bps;
        const std::uint64_t off = stripOffsets[static_cast<std::size_t>(s)];
        const std::uint64_t cnt = stripByteCounts[static_cast<std::size_t>(s)];
        // Strip must be exact uncompressed size, lie completely inside [8, fSize], and not overlap IFD
        if (off < 8ULL || cnt != exactStripBytes) return false;
        if (off > fSizeU64 || cnt > fSizeU64 - off) return false;
        if (off < ifdEnd && (off + cnt) > ifdOffset) return false;
        coveredRows += stripRows;
    }
    return coveredRows == heightU64;
}

} // namespace ct::helical
