#include "processing/recon/ReconDatasetIO.h"

#include "io/CtImageCodec.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalRawIO.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconPhase2Helpers.h"

#include <QCollator>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTextStream>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ct::recon {
namespace {

bool readU32LE(const QByteArray &hdr, int idx, std::uint32_t *out) {
    const int off = idx * 4;
    if (off + 4 > hdr.size()) return false;
    *out = qFromLittleEndian<quint32>(reinterpret_cast<const uchar *>(hdr.constData() + off));
    return true;
}

bool readF32LE(const QByteArray &hdr, int idx, float *out) {
    std::uint32_t u = 0;
    if (!readU32LE(hdr, idx, &u)) return false;
    std::memcpy(out, &u, sizeof(float));
    return std::isfinite(*out);
}

bool parseRvctHeaderModality(const QString &rvctPath, ReconGeometry *g, bool *hasHelicalPitch) {
    QFile f(rvctPath);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray hdr = f.read(256);
    if (hdr.size() < 256) return false;

    std::uint32_t cols = 0, rows = 0, totalFrames = 0, projsPerTurn = 0;
    float sod = 0.0f, sdd = 0.0f, vox = 0.0f, psize = 0.0f, pitch = 0.0f, turns = 0.0f;
    float corOffset = 0.0f;
    readF32LE(hdr, 17, &sod);
    readF32LE(hdr, 18, &sdd);
    readF32LE(hdr, 20, &vox);
    readF32LE(hdr, 21, &psize);
    readU32LE(hdr, 22, &cols);
    readU32LE(hdr, 23, &rows);
    readF32LE(hdr, 34, &corOffset);
    readU32LE(hdr, 37, &totalFrames);
    readF32LE(hdr, 48, &pitch);
    readF32LE(hdr, 49, &turns);
    readU32LE(hdr, 51, &projsPerTurn);

    if (cols == 0 || rows == 0 || static_cast<qint64>(cols) * rows * 4 != f.size() - 256) {
        return false;
    }

    g->detCols = static_cast<int>(cols);
    g->detRows = static_cast<int>(rows);
    if (sod > 1.0f && sod < 10000.0f) g->sodMm = sod;
    if (sdd > sod && sdd < 20000.0f) g->sddMm = sdd;
    if (psize > 0.001f && psize < 10.0f) {
        g->pixelWidthMm = psize;
        g->pixelHeightMm = psize;
    }
    if (vox > 0.0001f && vox < 10.0f) {
        g->voxelWidthMm = vox;
        g->voxelHeightMm = vox;
    } else if (g->sodMm > 1.0 && g->sddMm > g->sodMm) {
        g->voxelWidthMm = g->pixelWidthMm / (g->sddMm / g->sodMm);
        g->voxelHeightMm = g->voxelWidthMm;
    }
    g->uCorPx = 0.5 * static_cast<double>(g->detCols - 1);
    g->vCenterPx = 0.5 * static_cast<double>(g->detRows - 1);
    if (std::isfinite(corOffset) && std::abs(corOffset) > 1e-4f &&
        std::abs(corOffset) < 0.25f * static_cast<float>(g->detCols)) {
        g->uCorPx += static_cast<double>(corOffset);
    }

    const bool helical = (pitch > 1e-3f && pitch < 2000.0f) && (turns > 0.0f && turns < 200.0f);
    if (hasHelicalPitch) *hasHelicalPitch = helical;
    if (helical) {
        g->pitchMmPerTurn = pitch;
        g->turns = turns;
    } else {
        g->pitchMmPerTurn = 0.0;
        g->turns = 1.0;
    }
    if (projsPerTurn >= 16 && projsPerTurn <= 20000) g->projsPerTurn = static_cast<int>(projsPerTurn);
    if (totalFrames > 0) g->totalFrames = static_cast<int>(totalFrames);
    return true;
}

bool parseConfigTsk(const QString &tskPath, ReconGeometry *g, QString *summary) {
    QFile f(tskPath);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QString content = QString::fromUtf8(f.readAll());
    content.replace(QStringLiteral("/n"), QStringLiteral("\n"));
    bool gotAny = false;
    const QStringList lines = content.split(QRegularExpression(QStringLiteral("[\r\n]+")), Qt::SkipEmptyParts);
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        const int eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0) continue;
        const QString key = line.left(eq).trimmed().toLower();
        bool ok = false;
        const double val = line.mid(eq + 1).trimmed().toDouble(&ok);
        if (!ok || !std::isfinite(val)) continue;

        if (key == QStringLiteral("rotation center")) {
            if (std::abs(val) < 0.25 * static_cast<double>(std::max(1, g->detCols))) {
                g->uCorPx = 0.5 * static_cast<double>(std::max(1, g->detCols) - 1) + val;
            } else if (val >= 0.0 && val < static_cast<double>(g->detCols)) {
                g->uCorPx = val;
            }
            gotAny = true;
        } else if (key == QStringLiteral("rotation direction")) {
            g->rotationDir = (static_cast<int>(std::llround(val)) == 0)
                                 ? RotationDirection::Clockwise
                                 : RotationDirection::CounterClockwise;
            gotAny = true;
        } else if (key == QStringLiteral("beam hardening coefficient")) {
            if (std::abs(val) <= 10.0) {
                g->artifacts.bhc.polyCoeffs[0] = 1.0;
                g->artifacts.bhc.polyCoeffs[1] = val;
                g->artifacts.bhc.polyCoeffs[2] = 0.0;
                gotAny = true;
            }
        }
    }
    if (gotAny && summary) {
        if (!summary->isEmpty()) *summary += QStringLiteral(" + ");
        *summary += QStringLiteral("config.tsk");
    }
    return gotAny;
}

bool parseCtStudioGeometryJson(const QString &jsonPath, ReconGeometry *g, bool *hasHelicalPitch, QString *summary) {
    QFile f(jsonPath);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (!doc.isObject()) return false;
    const QJsonObject o = doc.object();
    bool gotAny = false;

    auto readPos = [&](const QStringList &keys, double *dst, double lo, double hi) -> bool {
        for (const auto &k : keys) {
            if (o.contains(k)) {
                const double v = o.value(k).toDouble(0.0);
                if (v > lo && v < hi) {
                    *dst = v;
                    gotAny = true;
                    return true;
                }
            }
        }
        return false;
    };

    readPos({QStringLiteral("sodMm"), QStringLiteral("sod"), QStringLiteral("SOD"),
             QStringLiteral("distanceSourceObject"), QStringLiteral("fFOD")},
            &g->sodMm, 1.0, 10000.0);
    readPos({QStringLiteral("sddMm"), QStringLiteral("sdd"), QStringLiteral("SDD"), QStringLiteral("fFDD")},
            &g->sddMm, 1.0, 20000.0);
    if (o.contains(QStringLiteral("distanceObjectDetector")) && g->sodMm > 1.0) {
        const double odd = o.value(QStringLiteral("distanceObjectDetector")).toDouble(0.0);
        if (odd > 0.0) {
            g->sddMm = g->sodMm + odd;
            gotAny = true;
        }
    }
    const bool gotPw = readPos({QStringLiteral("pixelWidthMm"), QStringLiteral("pixelSizeMm"),
                                QStringLiteral("pixel_size_mm"), QStringLiteral("x")},
                               &g->pixelWidthMm, 0.001, 10.0);
    const bool gotPh = readPos({QStringLiteral("pixelHeightMm"), QStringLiteral("pixelSizeMm"),
                                QStringLiteral("pixel_size_mm"), QStringLiteral("y")},
                               &g->pixelHeightMm, 0.001, 10.0);
    if ((!gotPw || !gotPh) &&
        o.contains(QStringLiteral("detectorSize")) && o.value(QStringLiteral("detectorSize")).isArray() &&
        o.contains(QStringLiteral("detectorPixel")) && o.value(QStringLiteral("detectorPixel")).isArray()) {
        const QJsonArray ds = o.value(QStringLiteral("detectorSize")).toArray();
        const QJsonArray dp = o.value(QStringLiteral("detectorPixel")).toArray();
        if (ds.size() >= 2 && dp.size() >= 2) {
            const double pxW = (dp[0].toDouble(0.0) > 1.0) ? (ds[0].toDouble(0.0) / dp[0].toDouble(1.0)) : 0.0;
            const double pxH = (dp[1].toDouble(0.0) > 1.0) ? (ds[1].toDouble(0.0) / dp[1].toDouble(1.0)) : 0.0;
            if (!gotPw && pxW >= 0.001 && pxW <= 10.0) { g->pixelWidthMm = pxW; gotAny = true; }
            if (!gotPh && pxH >= 0.001 && pxH <= 10.0) { g->pixelHeightMm = pxH; gotAny = true; }
        }
    }
    readPos({QStringLiteral("voxelSizeMm"), QStringLiteral("voxelWidthMm"), QStringLiteral("voxel_size_mm")},
            &g->voxelWidthMm, 0.0001, 10.0);
    g->voxelHeightMm = g->voxelWidthMm;

    if (o.contains(QStringLiteral("totalAngle"))) {
        const double span = o.value(QStringLiteral("totalAngle")).toDouble(0.0);
        if (span > 1.0 && span <= 7200.0) {
            g->angularSpanDeg = span;
            gotAny = true;
        }
    }
    if (o.contains(QStringLiteral("skipAngle"))) {
        g->startAngleDeg = o.value(QStringLiteral("skipAngle")).toDouble(0.0);
        gotAny = true;
    }
    if (o.contains(QStringLiteral("projectionAngles")) && o.value(QStringLiteral("projectionAngles")).isArray()) {
        const QJsonArray arr = o.value(QStringLiteral("projectionAngles")).toArray();
        std::vector<double> parsed;
        parsed.reserve(static_cast<std::size_t>(arr.size()));
        for (const QJsonValue &v : arr) {
            if (v.isDouble()) parsed.push_back(v.toDouble());
        }
        if (parsed.size() >= 2) {
            const double stepEst = std::abs(parsed.back() - parsed.front()) /
                                   static_cast<double>(parsed.size() - 1);
            g->anglesDeg = std::move(parsed);
            g->startAngleDeg = g->anglesDeg.front();
            g->angularSpanDeg = std::abs(g->anglesDeg.back() - g->anglesDeg.front()) + stepEst;
            gotAny = true;
        }
    }
    if (o.contains(QStringLiteral("detectorOffset")) && o.value(QStringLiteral("detectorOffset")).isArray()) {
        const QJsonArray off = o.value(QStringLiteral("detectorOffset")).toArray();
        if (off.size() >= 2) {
            g->detectorOffsetMm = off[0].toDouble(0.0);
            if (g->pixelWidthMm > 1e-6) {
                g->uCorPx = 0.5 * static_cast<double>(std::max(1, g->detCols) - 1) -
                            g->detectorOffsetMm / g->pixelWidthMm;
            }
            if (g->pixelHeightMm > 1e-6) {
                const double rawCy = 0.5 * static_cast<double>(std::max(1, g->detRows) - 1) -
                                     off[1].toDouble(0.0) / g->pixelHeightMm;
                g->vCenterPx = g->verticalFlip ? (static_cast<double>(std::max(1, g->detRows) - 1) - rawCy) : rawCy;
            }
            gotAny = true;
        }
    }
    if (o.contains(QStringLiteral("detectorImage")) && o.value(QStringLiteral("detectorImage")).isObject()) {
        const QJsonObject dm = o.value(QStringLiteral("detectorImage")).toObject();
        const QJsonArray pp = dm.value(QStringLiteral("principalPointPx")).toArray();
        if (pp.size() >= 2) {
            g->uCorPx = pp[0].toDouble(g->uCorPx);
            const double rawCy = pp[1].toDouble(-1.0);
            if (rawCy >= 0.0) {
                g->vCenterPx = g->verticalFlip ? (static_cast<double>(std::max(1, g->detRows) - 1) - rawCy) : rawCy;
            }
            gotAny = true;
        }
    }

    double pitch = 0.0;
    readPos({QStringLiteral("pitchMmPerTurn"), QStringLiteral("pitch_mm_per_turn")}, &pitch, 0.001, 2000.0);
    if (pitch > 0.0) {
        g->pitchMmPerTurn = pitch;
        if (hasHelicalPitch) *hasHelicalPitch = true;
    }

    if (gotAny && summary) {
        if (!summary->isEmpty()) *summary += QStringLiteral(" + ");
        *summary += QFileInfo(jsonPath).fileName();
    }
    return gotAny;
}

QString resolveProjectionDir(const QString &inputDir, bool forceRawBinary, QString *parentMetaDir) {
    const QDir root(inputDir);
    auto hasProjFiles = [forceRawBinary](const QDir &d) {
        if (!d.exists()) return false;
        if (forceRawBinary) {
            return !helical::discoverRawFrameFiles(d.absolutePath(), true).isEmpty();
        }
        const QStringList files = d.entryList(QDir::Files | QDir::Readable, QDir::NoSort);
        for (const QString &fn : files) {
            const QString lo = fn.toLower();
            if (lo.endsWith(QStringLiteral(".rvct")) || lo.endsWith(QStringLiteral(".tif")) ||
                lo.endsWith(QStringLiteral(".tiff")) || helical::isKnownRawProjectionExtension(lo)) {
                return true;
            }
        }
        return false;
    };
    if (hasProjFiles(root)) {
        if (parentMetaDir) {
            QDir up = root;
            up.cdUp();
            *parentMetaDir = up.absolutePath();
        }
        return root.absolutePath();
    }
    for (const QString &sub : {QStringLiteral("Projections"), QStringLiteral("Projection Data"),
                               QStringLiteral("projections"), QStringLiteral("projection_data"),
                               QStringLiteral("Raw"), QStringLiteral("raw")}) {
        const QDir cand(root.filePath(sub));
        if (hasProjFiles(cand)) {
            if (parentMetaDir) *parentMetaDir = root.absolutePath();
            return cand.absolutePath();
        }
    }
    if (parentMetaDir) *parentMetaDir = root.absolutePath();
    return root.absolutePath();
}

int findNearestAngleFrame(const std::vector<double> &anglesDeg, double targetMod360) {
    if (anglesDeg.empty()) return 0;
    int bestIdx = 0;
    double bestErr = 1e9;
    for (std::size_t i = 0; i < anglesDeg.size(); ++i) {
        double a = std::fmod(anglesDeg[i], 360.0);
        if (a < 0.0) a += 360.0;
        double d = std::abs(a - targetMod360);
        if (d > 180.0) d = 360.0 - d;
        if (d < bestErr) {
            bestErr = d;
            bestIdx = static_cast<int>(i);
        }
    }
    return bestIdx;
}

} // namespace

bool loadAnglesCsv(const QString &csvPath, std::vector<double> *outAnglesDeg, QString *error) {
    if (!outAnglesDeg) return false;
    outAnglesDeg->clear();
    QFile f(csvPath);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (error) *error = QStringLiteral("Failed to open angles CSV: %1").arg(csvPath);
        return false;
    }
    QTextStream ts(&f);
    while (!ts.atEnd()) {
        const QString line = ts.readLine().trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) continue;
        const QStringList cols = line.split(QRegularExpression(QStringLiteral("[,;\t ]+")), Qt::SkipEmptyParts);
        if (cols.isEmpty()) continue;
        bool ok = false;
        double ang = 0.0;
        if (cols.size() >= 2) {
            ang = cols[1].toDouble(&ok);
        } else {
            ang = cols[0].toDouble(&ok);
        }
        if (ok && std::isfinite(ang)) {
            outAnglesDeg->push_back(ang);
        }
    }
    if (outAnglesDeg->size() < 2) {
        if (error) *error = QStringLiteral("Angles CSV contains fewer than 2 numeric entries: %1").arg(csvPath);
        outAnglesDeg->clear();
        return false;
    }
    return true;
}

ReconDatasetInfo scanReconDataset(const QString &directory, bool forceRawBinary) {
    ReconDatasetInfo out;
    out.directory = directory;
    const QFileInfo inputFi(directory.trimmed());
    if (directory.trimmed().isEmpty() || !inputFi.exists()) {
        out.errorText = QStringLiteral("Directory or file does not exist: %1").arg(directory);
        return out;
    }

    if (inputFi.isFile()) {
        return scanSingleSinogram2DFile(inputFi.absoluteFilePath(), forceRawBinary);
    }

    QString metaDir;
    const QString projDir = resolveProjectionDir(directory, forceRawBinary, &metaDir);

    // Delegate base file discovery (.rvct / .tif / .tiff / raw binary / header.ini / report.json)
    helical::DatasetScanInfo base = helical::scanProjectionDataset(projDir, forceRawBinary);
    if (!base.valid) {
        out.errorText = base.errorText;
        return out;
    }

    out.valid = true;
    out.hasMetadataFile = base.hasMetadataFile;
    out.directory = base.directory;
    out.format = base.format;
    out.framePaths = base.framePaths;
    out.frameMappings = base.frameMappings;
    out.metadataSourceSummary = base.metadataSourceSummary;
    out.warningText = base.warningText;

    ReconGeometry geom = ReconGeometry::fromHelicalParams(base.detectedParams, ReconModality::ConeBeam);
    geom.forceRawBinary = forceRawBinary;
    geom.totalFrames = out.framePaths.size();
    geom.projsPerTurn = out.framePaths.size();
    geom.vCenterPx = 0.5 * static_cast<double>(std::max(1, geom.detRows) - 1);

    bool hasHelicalPitch = false;
    bool hasPcaLaminography = false;
    bool hasPcaRoi = false;
    ReconRoiBox pcaRoi;
    if (out.format == ProjectionFormat::RvctFloat32 && !out.framePaths.isEmpty()) {
        out.hasMetadataFile |= parseRvctHeaderModality(out.framePaths.first(), &geom, &hasHelicalPitch);
    }

    // Parse companion metadata files in both projection directory and parent dataset root.
    const QStringList searchDirs = (QDir::cleanPath(projDir) == QDir::cleanPath(metaDir))
                                       ? QStringList{projDir}
                                       : QStringList{projDir, metaDir};
    for (const QString &sd : searchDirs) {
        const QDir d(sd);
        for (const QString &jf : {QStringLiteral("output-geometry.json"), QStringLiteral("geometry.json")}) {
            if (QFileInfo::exists(d.filePath(jf))) {
                out.hasMetadataFile |=
                    parseCtStudioGeometryJson(d.filePath(jf), &geom, &hasHelicalPitch, &out.metadataSourceSummary);
            }
        }
        if (QFileInfo::exists(d.filePath(QStringLiteral("config.tsk")))) {
            out.hasMetadataFile |= parseConfigTsk(d.filePath(QStringLiteral("config.tsk")), &geom, &out.metadataSourceSummary);
        }
        if (!hasPcaLaminography) {
            const QStringList pcas = d.entryList({QStringLiteral("*.pca")}, QDir::Files, QDir::Name);
            if (!pcas.isEmpty() && parsePhoenixPcaGeometry(d.filePath(pcas.first()), &geom, &pcaRoi,
                                                           &hasPcaLaminography, &out.metadataSourceSummary)) {
                out.hasMetadataFile = true;
                hasPcaRoi = hasPcaLaminography;
            }
        }
        const QString csvPath = d.filePath(QStringLiteral("angles.csv"));
        if (geom.anglesDeg.empty() && QFileInfo::exists(csvPath)) {
            std::vector<double> parsed;
            if (loadAnglesCsv(csvPath, &parsed) && static_cast<int>(parsed.size()) == geom.totalFrames) {
                geom.anglesDeg = std::move(parsed);
                geom.startAngleDeg = geom.anglesDeg.front();
                const double stepEst = std::abs(geom.anglesDeg[1] - geom.anglesDeg[0]);
                geom.angularSpanDeg = std::abs(geom.anglesDeg.back() - geom.anglesDeg.front()) + stepEst;
                if (!out.metadataSourceSummary.isEmpty()) out.metadataSourceSummary += QStringLiteral(" + ");
                out.metadataSourceSummary += QStringLiteral("angles.csv");
            }
        }
        const QString posesCsv = d.filePath(QStringLiteral("poses.csv"));
        if (geom.modularPoses.empty() && QFileInfo::exists(posesCsv)) {
            std::vector<ModularViewPose> parsedPoses;
            if (loadModularPosesCsv(posesCsv, &parsedPoses) &&
                static_cast<int>(parsedPoses.size()) == geom.totalFrames) {
                geom.modularPoses = std::move(parsedPoses);
                geom.clTrajectoryMode = ClTrajectoryMode::CustomModularPoses;
                geom.modularPosesCsvPath = posesCsv;
                out.hasMetadataFile = true;
                if (!out.metadataSourceSummary.isEmpty()) out.metadataSourceSummary += QStringLiteral(" + ");
                out.metadataSourceSummary += QStringLiteral("poses.csv");
            }
        }
    }

    if (geom.sodMm > 1.0 && geom.sddMm > geom.sodMm && geom.voxelWidthMm <= 1e-6) {
        geom.voxelWidthMm = geom.pixelWidthMm / (geom.sddMm / geom.sodMm);
        geom.voxelHeightMm = geom.voxelWidthMm;
    }

    if (!geom.modularPoses.empty() || hasPcaLaminography) {
        out.inferredModality = ReconModality::Laminography;
    } else if (hasHelicalPitch) {
        out.inferredModality = ReconModality::Helical;
    } else if (geom.detRows == 1) {
        out.inferredModality = ReconModality::FanBeam;
    } else {
        out.inferredModality = ReconModality::ConeBeam;
    }
    geom.modality = out.inferredModality;
    if (out.inferredModality == ReconModality::ConeBeam) {
        geom.darkFlat.airFrameStart = 0;
        geom.darkFlat.airFrameEnd = std::min(4, std::max(0, geom.totalFrames - 1));
    }
    out.detectedGeometry = geom;

    if (out.inferredModality == ReconModality::Helical) {
        out.suggestedRoi = ReconRoiBox::fromHelicalRoi(base.suggestedRoi);
    } else if (hasPcaRoi) {
        out.suggestedRoi = pcaRoi;
    } else {
        const double mag = std::max(1e-6, geom.magnification());
        const double halfXY = 0.45 * static_cast<double>(geom.detCols) * geom.pixelWidthMm / mag;
        const double halfZ = 0.45 * static_cast<double>(geom.detRows) * geom.pixelHeightMm / mag;
        out.suggestedRoi.xMinMm = -halfXY;
        out.suggestedRoi.xMaxMm = +halfXY;
        out.suggestedRoi.yMinMm = -halfXY;
        out.suggestedRoi.yMaxMm = +halfXY;
        out.suggestedRoi.zMinMm = -halfZ;
        out.suggestedRoi.zMaxMm = +halfZ;
    }
    return out;
}

bool loadDetectorFieldFile(const QString &path,
                           int expectedRows,
                           int expectedCols,
                           int rawHeaderBytes,
                           bool rawBigEndian,
                           std::vector<float> *outPixels,
                           QString *error,
                           RawProjectionPixelType rawPixelType,
                           bool forceRawBinary) {
    if (!outPixels || expectedRows <= 0 || expectedCols <= 0) {
        if (error) *error = QStringLiteral("Invalid detector dimensions for field file");
        return false;
    }
    helical::DatasetScanInfo tmpInfo;
    tmpInfo.valid = true;
    tmpInfo.directory = QFileInfo(path).absolutePath();
    const QString lo = path.toLower();
    if (forceRawBinary || helical::isKnownRawProjectionExtension(lo)) {
        tmpInfo.format = ProjectionFormat::RawBinary;
    } else if (lo.endsWith(QStringLiteral(".rvct"))) {
        tmpInfo.format = ProjectionFormat::RvctFloat32;
    } else if (lo.endsWith(QStringLiteral(".tif")) || lo.endsWith(QStringLiteral(".tiff"))) {
        tmpInfo.format = ProjectionFormat::TiffUInt16;
    } else {
        tmpInfo.format = ProjectionFormat::RawBinary;
    }
    tmpInfo.framePaths = {path};
    helical::HelicalGeometryParams hp;
    hp.detRows = expectedRows;
    hp.detCols = expectedCols;
    hp.rawHeaderBytes = rawHeaderBytes;
    hp.rawPixelType = rawPixelType;
    hp.rawBigEndian = rawBigEndian;
    hp.forceRawBinary = forceRawBinary;
    return helical::loadProjectionFloat32(tmpInfo, hp, 0, outPixels, error);
}

bool validateDarkFlatFields(const ReconGeometry &geom,
                            const std::vector<float> &darkField,
                            const std::vector<float> &airField,
                            QString *error) {
    if (geom.detRows <= 0 || geom.detCols <= 0) {
        if (error) {
            *error = QStringLiteral("Invalid detector dimensions (%1x%2)").arg(geom.detRows).arg(geom.detCols);
        }
        return false;
    }
    const std::uint64_t expected =
        static_cast<std::uint64_t>(geom.detRows) * static_cast<std::uint64_t>(geom.detCols);
    if (airField.size() != expected) {
        if (error) {
            *error = QStringLiteral("Air/flat field size mismatch: expected %1 (%2x%3), got %4")
                         .arg(expected).arg(geom.detRows).arg(geom.detCols).arg(airField.size());
        }
        return false;
    }
    if (!darkField.empty() && darkField.size() != expected) {
        if (error) {
            *error = QStringLiteral("Dark field size mismatch: expected %1 (%2x%3), got %4")
                         .arg(expected).arg(geom.detRows).arg(geom.detCols).arg(darkField.size());
        }
        return false;
    }
    return true;
}

bool DarkFlatCacheKey::operator==(const DarkFlatCacheKey &o) const noexcept {
    if (valid != o.valid || !valid) return false;
    return directory == o.directory &&
           format == o.format &&
           frameCount == o.frameCount &&
           detRows == o.detRows &&
           detCols == o.detCols &&
           rawHeaderBytes == o.rawHeaderBytes &&
           rawPixelType == o.rawPixelType &&
           rawBigEndian == o.rawBigEndian &&
           forceRawBinary == o.forceRawBinary &&
           darkMode == o.darkMode &&
           darkExternalPath == o.darkExternalPath &&
           darkExternalSize == o.darkExternalSize &&
           darkExternalMtimeMs == o.darkExternalMtimeMs &&
           std::abs(darkFixedValue - o.darkFixedValue) <= 1e-6 &&
           airMode == o.airMode &&
           airFrameStart == o.airFrameStart &&
           airFrameEnd == o.airFrameEnd &&
           airExternalPath == o.airExternalPath &&
           airExternalSize == o.airExternalSize &&
           airExternalMtimeMs == o.airExternalMtimeMs &&
           std::abs(airFixedValue - o.airFixedValue) <= 1e-6;
}

DarkFlatCacheKey makeDarkFlatCacheKey(const ReconDatasetInfo &info, const ReconGeometry &geom) {
    DarkFlatCacheKey k;
    k.valid = info.valid && geom.detRows > 0 && geom.detCols > 0;
    k.directory = QDir::cleanPath(info.directory);
    k.format = info.format;
    k.frameCount = static_cast<int>(info.framePaths.size());
    k.detRows = geom.detRows;
    k.detCols = geom.detCols;
    k.rawHeaderBytes = geom.rawHeaderBytes;
    k.rawPixelType = geom.rawPixelType;
    k.rawBigEndian = geom.rawBigEndian;
    k.forceRawBinary = geom.forceRawBinary;

    k.darkMode = geom.darkFlat.darkMode;
    k.darkExternalPath = geom.darkFlat.darkExternalPath.trimmed();
    if (k.darkMode == DarkFieldMode::ExternalFile && !k.darkExternalPath.isEmpty()) {
        const QFileInfo fi(k.darkExternalPath);
        if (fi.exists()) {
            k.darkExternalSize = fi.size();
            k.darkExternalMtimeMs = fi.lastModified().toMSecsSinceEpoch();
        }
    }
    k.darkFixedValue = geom.darkFlat.darkFixedValue;

    k.airMode = geom.darkFlat.airMode;
    k.airFrameStart = geom.darkFlat.airFrameStart;
    k.airFrameEnd = geom.darkFlat.airFrameEnd;
    k.airExternalPath = geom.darkFlat.airExternalPath.trimmed();
    if (k.airMode == AirFieldMode::ExternalFile && !k.airExternalPath.isEmpty()) {
        const QFileInfo fi(k.airExternalPath);
        if (fi.exists()) {
            k.airExternalSize = fi.size();
            k.airExternalMtimeMs = fi.lastModified().toMSecsSinceEpoch();
        }
    }
    k.airFixedValue = geom.darkFlat.airFixedValue;
    return k;
}

bool ensureDarkFlatFields(const ReconDatasetInfo &info,
                          const ReconGeometry &geom,
                          DarkFlatCache *cache,
                          QString *error,
                          bool *wasRecomputed) {
    if (!cache) {
        if (error) *error = QStringLiteral("Null dark/flat cache");
        return false;
    }
    if (geom.modality == ReconModality::FanBeam &&
        geom.fanInputLayout == FanInputLayout::SingleSinogram2D) {
        const std::size_t colCount = static_cast<std::size_t>(std::max(1, geom.detCols));
        cache->key = makeDarkFlatCacheKey(info, geom);
        cache->darkPixels.clear();
        if (geom.darkFlat.darkMode == DarkFieldMode::FixedScalar) {
            cache->darkPixels.assign(colCount, static_cast<float>(geom.darkFlat.darkFixedValue));
        }
        const float i0 = (geom.darkFlat.airMode == AirFieldMode::FixedScalar && geom.darkFlat.airFixedValue > 1.0)
                             ? static_cast<float>(geom.darkFlat.airFixedValue)
                             : 1.0f;
        cache->airPixels.assign(colCount, i0);
        cache->summary = QStringLiteral("2D Sinogram (%1 cols)").arg(colCount);
        if (wasRecomputed) *wasRecomputed = true;
        return true;
    }
    const DarkFlatCacheKey targetKey = makeDarkFlatCacheKey(info, geom);
    const std::uint64_t expected = (geom.detRows > 0 && geom.detCols > 0)
        ? (static_cast<std::uint64_t>(geom.detRows) * static_cast<std::uint64_t>(geom.detCols))
        : 0ULL;
    const bool darkMatches = (geom.darkFlat.darkMode == DarkFieldMode::None)
                                 ? cache->darkPixels.empty()
                                 : (cache->darkPixels.size() == expected);
    if (targetKey.valid && cache->key == targetKey && cache->airPixels.size() == expected && darkMatches) {
        if (wasRecomputed) *wasRecomputed = false;
        return true;
    }

    std::vector<float> freshDark;
    QString darkSummary;
    if (geom.darkFlat.darkMode == DarkFieldMode::FixedScalar) {
        freshDark.assign(expected, static_cast<float>(geom.darkFlat.darkFixedValue));
        darkSummary = QStringLiteral("Dark=%1").arg(geom.darkFlat.darkFixedValue, 0, 'f', 1);
    } else if (geom.darkFlat.darkMode == DarkFieldMode::ExternalFile) {
        const QString dp = geom.darkFlat.darkExternalPath.trimmed();
        if (dp.isEmpty() || !QFileInfo::exists(dp)) {
            if (error) *error = QStringLiteral("External dark-field file not found: %1").arg(dp);
            return false;
        }
        if (!loadDetectorFieldFile(dp, geom.detRows, geom.detCols, geom.rawHeaderBytes, geom.rawBigEndian,
                                   &freshDark, error, geom.rawPixelType, geom.forceRawBinary)) {
            return false;
        }
        darkSummary = QStringLiteral("Dark=%1").arg(QFileInfo(dp).fileName());
    }

    std::vector<float> freshAir;
    QString airSummary;
    if (!helical::estimateAirField(info.toHelicalScanInfo(), geom.toHelicalParams(),
                                   &freshAir, &airSummary, error)) {
        return false;
    }
    if (!validateDarkFlatFields(geom, freshDark, freshAir, error)) {
        return false;
    }

    cache->key = targetKey;
    cache->darkPixels = std::move(freshDark);
    cache->airPixels = std::move(freshAir);
    cache->summary = darkSummary.isEmpty() ? airSummary : (darkSummary + QStringLiteral(" · ") + airSummary);
    if (wasRecomputed) *wasRecomputed = true;
    return true;
}

OrthogonalScoutResult buildCbctOrthogonalScouts(const ReconDatasetInfo &info,
                                                const ReconGeometry &geom,
                                                const std::vector<float> &darkField,
                                                const std::vector<float> &airField,
                                                const std::atomic<bool> *cancelFlag) {
    OrthogonalScoutResult res;
    if (!info.valid || geom.detRows <= 0 || geom.detCols <= 0 || info.framePaths.isEmpty()) {
        res.errorText = QStringLiteral("Invalid CBCT dataset or geometry parameters");
        return res;
    }
    if (!validateDarkFlatFields(geom, darkField, airField, &res.errorText)) {
        return res;
    }

    const auto angles = geom.effectiveAnglesDeg();
    const int idx0 = findNearestAngleFrame(angles, 0.0);
    const int idx90 = findNearestAngleFrame(angles, 90.0);
    const int idx180 = findNearestAngleFrame(angles, 180.0);
    const int idx270 = findNearestAngleFrame(angles, 270.0);

    const int targetW = std::min(512, geom.detCols);
    const int targetH = std::max(64, static_cast<int>(std::llround(
        static_cast<double>(targetW) * static_cast<double>(geom.detRows) / std::max(1, geom.detCols))));
    res.width = targetW;
    res.height = targetH;

    const double mag = std::max(1e-6, geom.magnification());
    const double detWidthIso = static_cast<double>(geom.detCols) * geom.pixelWidthMm / mag;
    const double detHeightIso = static_cast<double>(geom.detRows) * geom.pixelHeightMm / mag;
    res.uMinMm = -0.5 * detWidthIso;
    res.uMaxMm = +0.5 * detWidthIso;
    res.zMinMm = -0.5 * detHeightIso;
    res.zMaxMm = +0.5 * detHeightIso;
    res.validZMinMm = -0.50 * detHeightIso;
    res.validZMaxMm = +0.50 * detHeightIso;
    res.mmPerPxU = detWidthIso / static_cast<double>(targetW);
    res.mmPerPxZ = detHeightIso / static_cast<double>(targetH);
    res.baseCorPx = geom.uCorPx;
    res.isoMmPerDetPx = geom.pixelWidthMm / mag;
    // CBCT indexes frames directly by world angle phi mod 360 (LEAP CONE: u = -x*sin(phi) + y*cos(phi)),
    // so mirrorHoriz = {0:+y(false), 180:-y(true), 90:-x(true), 270:+x(false)} holds for both CW & CCW
    // and shift signs match rotationCcw=false (s0=+1, s180=-1, s90=-1, s270=+1).
    res.rotationCcw = false;

    const auto hInfo = info.toHelicalScanInfo();
    const auto hParams = geom.toHelicalParams();
    const float *darkPtr = darkField.empty() ? nullptr : darkField.data();

    auto sampleView = [&](int frameIdx, bool mirrorHoriz, std::vector<float> *dst) -> bool {
        if (cancelFlag && cancelFlag->load()) return false;
        std::vector<float> raw;
        QString err;
        if (!helical::loadProjectionFloat32(hInfo, hParams, frameIdx, &raw, &err)) {
            res.errorText = err;
            return false;
        }
        std::vector<float> att(static_cast<std::size_t>(geom.detRows) * geom.detCols, 0.0f);
        convertRawFrameToAttenuationSlab(raw.data(), darkPtr, airField.data(),
                                         geom.detRows, geom.detCols, 0, geom.detRows - 1,
                                         geom.verticalFlip, geom.darkFlat.perViewAirDriftNorm,
                                         geom.darkFlat.airBorderWidthPx, att.data());

        dst->assign(static_cast<std::size_t>(targetW) * targetH, 0.0f);
        const double corCol = mirrorHoriz ? (static_cast<double>(geom.detCols - 1) - geom.uCorPx) : geom.uCorPx;
        const double scaleR = static_cast<double>(geom.detRows) / static_cast<double>(targetH);
        const double maxCol = static_cast<double>(std::max(0, geom.detCols - 1));
        for (int r = 0; r < targetH; ++r) {
            const int srcR = std::clamp(geom.detRows - 1 - static_cast<int>(r * scaleR), 0, geom.detRows - 1);
            const float *srcRow = att.data() + static_cast<std::size_t>(srcR) * geom.detCols;
            float *dstRow = dst->data() + static_cast<std::size_t>(r) * targetW;
            for (int c = 0; c < targetW; ++c) {
                const double colF = (res.uMinMm + (static_cast<double>(c) + 0.5) * res.mmPerPxU) *
                                        mag / std::max(1e-6, geom.pixelWidthMm) + corCol;
                if (colF < 0.0 || colF > maxCol) continue;
                const double rawColF = mirrorHoriz ? (maxCol - colF) : colF;
                if (geom.detCols < 2) { dstRow[c] = srcRow[0]; continue; }
                const int c0 = std::clamp(static_cast<int>(std::floor(rawColF)), 0, geom.detCols - 2);
                const float cf = static_cast<float>(std::clamp(rawColF - c0, 0.0, 1.0));
                dstRow[c] = srcRow[c0] * (1.0f - cf) + srcRow[c0 + 1] * cf;
            }
        }
        return true;
    };

    if (!sampleView(idx0, false, &res.front0Deg) || !sampleView(idx180, true, &res.back180Deg) ||
        !sampleView(idx90, true, &res.side90Deg) || !sampleView(idx270, false, &res.side270Deg)) {
        if (res.errorText.isEmpty()) res.errorText = QStringLiteral("Canceled");
        return res;
    }
    res.ok = true;
    return res;
}

} // namespace ct::recon
