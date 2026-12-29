#include "processing/recon/ReconProjectionSource.h"

#include "processing/helical/HelicalDatasetIO.h"
#include "processing/recon/ReconDatasetIO.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ct::recon {
namespace {

bool isSafeRelativePath(const QString &relPath) {
    if (relPath.trimmed().isEmpty()) return false;
    if (relPath.startsWith(QLatin1Char('/')) || relPath.startsWith(QLatin1Char('\\'))) return false;
    if (relPath.contains(QLatin1Char(':'))) return false;
    const QString norm = QDir::cleanPath(relPath);
    if (norm.isEmpty() || norm == QStringLiteral(".") || norm == QStringLiteral("..")) return false;
    if (norm.startsWith(QStringLiteral("../")) || norm.startsWith(QStringLiteral("..\\"))) return false;
    if (norm.contains(QStringLiteral("/../")) || norm.contains(QStringLiteral("\\..\\"))) return false;
    return !QDir::isAbsolutePath(norm);
}

bool computeFileSha256AndSize(const QString &path, QString *outSha256, qint64 *outSize, QString *error) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Failed to open file: %1").arg(path);
        return false;
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    qint64 total = 0;
    char buf[65536];
    while (!f.atEnd()) {
        const qint64 n = f.read(buf, sizeof(buf));
        if (n < 0) {
            if (error) *error = QStringLiteral("Failed reading file: %1").arg(path);
            return false;
        }
        if (n > 0) {
            hash.addData(QByteArrayView(buf, n));
            total += n;
        }
    }
    if (outSha256) *outSha256 = QString::fromLatin1(hash.result().toHex());
    if (outSize) *outSize = total;
    return true;
}

bool computeFilePrefixSha256(QFile &f, qint64 prefixLen, QString *outSha256) {
    if (prefixLen < 0 || !f.seek(0)) return false;
    QCryptographicHash h(QCryptographicHash::Sha256);
    qint64 remaining = prefixLen;
    char buf[65536];
    while (remaining > 0) {
        const qint64 want = std::min<qint64>(remaining, static_cast<qint64>(sizeof(buf)));
        const qint64 n = f.read(buf, want);
        if (n <= 0) return false;
        h.addData(QByteArrayView(buf, n));
        remaining -= n;
    }
    if (outSha256) *outSha256 = QString::fromLatin1(h.result().toHex());
    return true;
}

RawProjectionPixelType mapPixelFormatString(const QString &fmt) {
    const QString low = fmt.trimmed().toLower();
    if (low == QStringLiteral("float32") || low == QStringLiteral("f32")) return RawProjectionPixelType::Float32;
    if (low == QStringLiteral("int16") || low == QStringLiteral("i16")) return RawProjectionPixelType::Int16;
    if (low == QStringLiteral("uint32") || low == QStringLiteral("u32")) return RawProjectionPixelType::UInt32;
    return RawProjectionPixelType::UInt16;
}

AppliedCorrectionsFlags parseAppliedCorrections(const QJsonObject &obj) {
    AppliedCorrectionsFlags f;
    f.offsetApplied = obj.value(QStringLiteral("offsetApplied")).toBool(false);
    f.gainApplied = obj.value(QStringLiteral("gainApplied")).toBool(false);
    f.defectMapApplied = obj.value(QStringLiteral("defectMapApplied")).toBool(false);
    return f;
}

SessionRunState parseFinalStateString(const QString &s) {
    const QString low = s.trimmed().toLower();
    if (low == QStringLiteral("completed")) return SessionRunState::Completed;
    if (low == QStringLiteral("aborted")) return SessionRunState::Aborted;
    if (low == QStringLiteral("failed")) return SessionRunState::Failed;
    if (low == QStringLiteral("conflict")) return SessionRunState::Conflict;
    return SessionRunState::Active;
}

bool parseProjectionRecordJson(const QJsonObject &obj,
                               CommittedProjectionRecord *out,
                               QString *error) {
    if (!out) return false;
    CommittedProjectionRecord r;
    r.schemaVersion = obj.value(QStringLiteral("schemaVersion")).toInt(0);
    r.runId = obj.value(QStringLiteral("runId")).toString();
    r.projectionIndex = obj.value(QStringLiteral("projectionIndex")).toInt(0);
    const QJsonArray rangeArr = obj.value(QStringLiteral("sourceFrameRange")).toArray();
    if (rangeArr.size() == 2) {
        r.sourceFrameFirst = rangeArr[0].toInt(0);
        r.sourceFrameLast = rangeArr[1].toInt(0);
    }
    r.averagedFrames = obj.value(QStringLiteral("averagedFrames")).toInt(0);
    r.aggregationVersion = obj.value(QStringLiteral("aggregationVersion")).toString();
    r.relativePath = obj.value(QStringLiteral("relativePath")).toString();
    r.pixelFormat = obj.value(QStringLiteral("pixelFormat")).toString();
    r.storageContainer = obj.value(QStringLiteral("storageContainer")).toString();
    r.width = obj.value(QStringLiteral("width")).toInt(0);
    r.height = obj.value(QStringLiteral("height")).toInt(0);
    r.byteLength = static_cast<qint64>(obj.value(QStringLiteral("byteLength")).toInteger(-1));
    r.sha256 = obj.value(QStringLiteral("sha256")).toString().trimmed().toLower();
    r.appliedCorrections = parseAppliedCorrections(obj.value(QStringLiteral("appliedCorrections")).toObject());

    if (!obj.value(QStringLiteral("cumulativeAngleDeg")).isDouble() ||
        !obj.value(QStringLiteral("szMm")).isDouble() ||
        !obj.value(QStringLiteral("dzMm")).isDouble() ||
        !obj.value(QStringLiteral("txMm")).isDouble()) {
        if (error) *error = QStringLiteral("Projection record missing numeric pose fields (cumulativeAngleDeg/szMm/dzMm/txMm)");
        return false;
    }
    r.cumulativeAngleDeg = obj.value(QStringLiteral("cumulativeAngleDeg")).toDouble();
    r.szMm = obj.value(QStringLiteral("szMm")).toDouble();
    r.dzMm = obj.value(QStringLiteral("dzMm")).toDouble();
    r.txMm = obj.value(QStringLiteral("txMm")).toDouble();
    r.poseSource = poseSourceFromString(obj.value(QStringLiteral("poseSource")).toString());
    r.poseTrusted = obj.value(QStringLiteral("poseTrusted")).toBool(false);
    r.timeSource = obj.value(QStringLiteral("timeSource")).toString().trimmed();

    if (r.schemaVersion != 1 || r.runId.isEmpty() || r.projectionIndex <= 0 ||
        r.averagedFrames <= 0 || r.width <= 0 || r.height <= 0 || r.byteLength <= 0 ||
        r.sha256.size() != 64 || !isSafeRelativePath(r.relativePath)) {
        if (error) {
            *error = QStringLiteral("Invalid projection record fields for index %1").arg(r.projectionIndex);
        }
        return false;
    }
    *out = std::move(r);
    return true;
}

} // namespace

bool CommittedStreamProjectionSource::isSessionV1Directory(const QString &dir) {
    return QFileInfo::exists(QDir(dir).filePath(QStringLiteral("scan_session.json")));
}

bool CommittedStreamProjectionSource::open(const QString &runDir, QString *error) {
    runDir_ = QDir::cleanPath(runDir);
    header_ = {};
    watermark_ = {};
    lastParsedJsonlOffset_ = 0;
    lastParsedPrefixSha256_.clear();
    jsonlObserved_ = false;
    recordsByIndex_.clear();
    untrustedCount_ = 0;
    outOfToleranceCount_ = 0;

    const QString sessionPath = QDir(runDir_).filePath(QStringLiteral("scan_session.json"));
    QFile sf(sessionPath);
    if (!sf.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Cannot open scan_session.json in %1").arg(runDir_);
        return false;
    }
    const QByteArray rawBytes = sf.readAll();
    sf.close();

    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(rawBytes, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error) *error = QStringLiteral("Malformed scan_session.json: %1").arg(pe.errorString());
        return false;
    }
    const QJsonObject root = doc.object();

    ReconSessionHeader h;
    h.runDir = runDir_;
    h.rawSessionSha256 = QString::fromLatin1(QCryptographicHash::hash(rawBytes, QCryptographicHash::Sha256).toHex());
    h.schema = root.value(QStringLiteral("schema")).toString();
    h.schemaVersion = root.value(QStringLiteral("schemaVersion")).toInt(0);
    h.runId = root.value(QStringLiteral("runId")).toString();
    h.scanKind = root.value(QStringLiteral("scanKind")).toString();

    if (h.schema != QStringLiteral("ctstudio-recon-session/v1") || h.schemaVersion != 1 || h.runId.isEmpty()) {
        if (error) *error = QStringLiteral("Unsupported or invalid scan_session.json schema/runId");
        return false;
    }

    if (h.scanKind.compare(QStringLiteral("HelicalCBCT"), Qt::CaseInsensitive) == 0) {
        h.modality = ReconModality::Helical;
    } else if (h.scanKind.compare(QStringLiteral("FanBeam"), Qt::CaseInsensitive) == 0) {
        h.modality = ReconModality::FanBeam;
    } else {
        h.modality = ReconModality::ConeBeam;
    }

    const QJsonObject traj = root.value(QStringLiteral("plannedTrajectory")).toObject();
    h.plannedProjectionCount = traj.value(QStringLiteral("plannedProjectionCount")).toInt(0);
    h.projsPerTurn = traj.value(QStringLiteral("projsPerTurn")).toInt(h.plannedProjectionCount);
    h.plannedStartAngleDeg = traj.value(QStringLiteral("plannedStartAngleDeg")).toDouble(0.0);
    if (traj.contains(QStringLiteral("plannedAngularSpanDeg")) && !traj.value(QStringLiteral("plannedAngularSpanDeg")).isDouble()) {
        if (error) *error = QStringLiteral("scan_session.json plannedAngularSpanDeg must be a finite non-zero number");
        return false;
    }
    h.plannedAngularSpanDeg = traj.value(QStringLiteral("plannedAngularSpanDeg")).toDouble(360.0);
    h.rotationDir = (traj.value(QStringLiteral("rotationDir")).toString().compare(QStringLiteral("CCW"), Qt::CaseInsensitive) == 0)
                        ? RotationDirection::CounterClockwise
                        : RotationDirection::Clockwise;
    h.angleZeroRef = traj.value(QStringLiteral("angleZeroRef")).toString();

    const QJsonObject hel = traj.value(QStringLiteral("helical")).toObject();
    h.helical.enabled = hel.value(QStringLiteral("enabled")).toBool(h.modality == ReconModality::Helical);
    h.helical.plannedPitchMmPerTurn = hel.value(QStringLiteral("plannedPitchMmPerTurn")).toDouble(0.0);
    h.helical.plannedTurns = hel.value(QStringLiteral("plannedTurns")).toDouble(0.0);
    h.helical.helicalDir = (hel.value(QStringLiteral("helicalDir")).toString().compare(QStringLiteral("Downward"), Qt::CaseInsensitive) == 0)
                               ? HelicalDirection::Downward
                               : HelicalDirection::Upward;
    h.helical.zReferenceConvention =
        (hel.value(QStringLiteral("zReferenceConvention")).toString().compare(QStringLiteral("Midpoint"), Qt::CaseInsensitive) == 0)
            ? ZReferenceConvention::Midpoint
            : ZReferenceConvention::FirstFrame;
    h.helical.szOriginMm = hel.value(QStringLiteral("szOriginMm")).toDouble(0.0);
    h.helical.dzOriginMm = hel.value(QStringLiteral("dzOriginMm")).toDouble(0.0);
    h.helical.szToObjectZSign = (hel.value(QStringLiteral("szToObjectZSign")).toInt(1) < 0) ? -1 : 1;

    const QJsonObject geomObj = root.value(QStringLiteral("geometry")).toObject();
    const bool hasRootCal = root.contains(QStringLiteral("stationCalibrated"));
    if (hasRootCal || geomObj.contains(QStringLiteral("stationCalibrated"))) {
        const QJsonValue v = (hasRootCal ? root : geomObj).value(QStringLiteral("stationCalibrated"));
        if (!v.isBool()) {
            if (error) *error = QStringLiteral("scan_session.json stationCalibrated must be a boolean");
            return false;
        }
        h.stationCalibrated = v.toBool();
    } else {
        h.stationCalibrated = true;
    }
    h.geomCalibVersion = geomObj.value(QStringLiteral("geomCalibVersion")).toString();
    h.sodMm = geomObj.value(QStringLiteral("sodMm")).toDouble(0.0);
    h.sddMm = geomObj.value(QStringLiteral("sddMm")).toDouble(0.0);
    h.declaredMagnification = geomObj.value(QStringLiteral("declaredMagnification")).toDouble(0.0);
    if (h.plannedProjectionCount < 2 || h.sodMm <= 0.0 || h.sddMm <= h.sodMm ||
        !std::isfinite(h.plannedAngularSpanDeg) || std::abs(h.plannedAngularSpanDeg) < 1.0) {
        if (error) *error = QStringLiteral("Invalid plannedProjectionCount (< 2) / plannedAngularSpanDeg / SOD / SDD in scan_session.json");
        return false;
    }

    const auto parseStrictInt = [](const QJsonValue &val, int *out) -> bool {
        if (!val.isDouble()) return false;
        const double d = val.toDouble(std::numeric_limits<double>::quiet_NaN());
        if (!std::isfinite(d) || std::floor(d) != d ||
            d < static_cast<double>(std::numeric_limits<int>::min()) ||
            d > static_cast<double>(std::numeric_limits<int>::max())) return false;
        *out = static_cast<int>(std::llround(d));
        return true;
    };
    const QJsonObject detObj = geomObj.value(QStringLiteral("detector")).toObject();
    h.detector.model = detObj.value(QStringLiteral("model")).toString();
    h.detector.modeId = detObj.value(QStringLiteral("modeId")).toString();
    h.detector.binX = std::max(1, detObj.value(QStringLiteral("binX")).toInt(1));
    h.detector.binY = std::max(1, detObj.value(QStringLiteral("binY")).toInt(1));
    if (!parseStrictInt(detObj.value(QStringLiteral("rawWidth")), &h.detector.rawWidth) ||
        !parseStrictInt(detObj.value(QStringLiteral("rawHeight")), &h.detector.rawHeight)) {
        if (error) *error = QStringLiteral("detector.rawWidth and detector.rawHeight must be 32-bit integers");
        return false;
    }
    h.detector.basePixelWidthMm = detObj.value(QStringLiteral("basePixelWidthMm")).toDouble(0.0);
    h.detector.basePixelHeightMm = detObj.value(QStringLiteral("basePixelHeightMm")).toDouble(0.0);
    h.detector.pixelWidthMm = detObj.value(QStringLiteral("pixelWidthMm")).toDouble(0.0);
    h.detector.pixelHeightMm = detObj.value(QStringLiteral("pixelHeightMm")).toDouble(0.0);
    h.detector.configuredFrameRateHz = detObj.value(QStringLiteral("configuredFrameRateHz")).toDouble(0.0);
    if (detObj.contains(QStringLiteral("clockwiseDegrees"))) {
        const QJsonValue cwVal = detObj.value(QStringLiteral("clockwiseDegrees"));
        const double cwD = cwVal.toDouble(std::numeric_limits<double>::quiet_NaN());
        if (!cwVal.isDouble() || !std::isfinite(cwD) || (cwD != 0.0 && cwD != 90.0 && cwD != 180.0 && cwD != 270.0)) {
            if (error) *error = QStringLiteral("detector.clockwiseDegrees must be 0, 90, 180, or 270");
            return false;
        }
        h.detector.clockwiseDegrees = static_cast<int>(cwD);
    } else { h.detector.clockwiseDegrees = 0; }
    h.detector.flipX = detObj.value(QStringLiteral("flipX")).toBool(false);
    h.detector.flipY = detObj.value(QStringLiteral("flipY")).toBool(false);
    const QJsonArray roiArr = detObj.value(QStringLiteral("roi")).toArray();
    if (roiArr.size() != 4 ||
        !parseStrictInt(roiArr[0], &h.detector.roiX) || !parseStrictInt(roiArr[1], &h.detector.roiY) ||
        !parseStrictInt(roiArr[2], &h.detector.roiW) || !parseStrictInt(roiArr[3], &h.detector.roiH)) {
        if (error) *error = QStringLiteral("detector.roi must be a 4-element [x, y, w, h] integer array within 32-bit range");
        return false;
    }
    const QJsonArray ppRaw = detObj.value(QStringLiteral("opticalPrincipalPointRawPx")).toArray();
    if (ppRaw.size() == 2) {
        h.detector.opticalPrincipalPointRawX = ppRaw[0].toDouble(0.0);
        h.detector.opticalPrincipalPointRawY = ppRaw[1].toDouble(0.0);
    }
    const QJsonArray ppOut = detObj.value(QStringLiteral("principalPointOutputPx")).toArray();
    if (ppOut.size() == 2) {
        h.detector.principalPointOutputX = ppOut[0].toDouble(0.0);
        h.detector.principalPointOutputY = ppOut[1].toDouble(0.0);
    }
    h.detector.corInitMode = corInitModeFromString(detObj.value(QStringLiteral("corInitMode")).toString());
    h.detector.corResidualPx = detObj.value(QStringLiteral("corResidualPx")).toDouble(0.0);
    h.detector.detectorTiltDeg = detObj.value(QStringLiteral("detectorTiltDeg")).toDouble(0.0);

    if (h.detector.pixelWidthMm <= 0.0 || h.detector.pixelHeightMm <= 0.0 ||
        !h.detector.validatePrincipalPointMapping(error)) {
        if (error && error->isEmpty()) *error = QStringLiteral("Invalid detector mode/principal point in scan_session.json");
        return false;
    }

    const QJsonObject txObj = geomObj.value(QStringLiteral("tx")).toObject();
    if (!txObj.isEmpty()) {
        h.txOffset.txCenterMm = txObj.value(QStringLiteral("txCenterMm")).toDouble(0.0);
        h.txOffset.txActualMm = txObj.value(QStringLiteral("txActualMm")).toDouble(h.txOffset.txCenterMm);
        const int signVal = txObj.value(QStringLiteral("txSignToDetectorU")).toInt(1);
        if (signVal != 1 && signVal != -1) {
            if (error) *error = QStringLiteral("txSignToDetectorU must be +1 or -1");
            return false;
        }
        h.txOffset.txSignToDetectorU = signVal;
        h.txOffset.txSignAppliedInOutputCoords = txObj.value(QStringLiteral("txSignAppliedInOutputCoords")).toBool(false);
        h.txOffset.detectorFlipX = h.detector.flipX;
        if (txObj.contains(QStringLiteral("txMechanicalOffsetMm"))) {
            const double mechDecl = txObj.value(QStringLiteral("txMechanicalOffsetMm")).toDouble();
            const double mechCalc = h.txOffset.mechanicalOffsetMm();
            if (std::abs(mechDecl - mechCalc) > 1e-4) {
                if (error) {
                    *error = QStringLiteral("txMechanicalOffsetMm (%1) != txActualMm - txCenterMm (%2)")
                                 .arg(mechDecl, 0, 'f', 4)
                                 .arg(mechCalc, 0, 'f', 4);
                }
                return false;
            }
        }
        h.txOffset.enabled = (std::abs(h.txOffset.mechanicalOffsetMm()) > 1e-6) ||
                             (h.scanKind.compare(QStringLiteral("TxOffsetCBCT"), Qt::CaseInsensitive) == 0);
        h.txPoseSource = poseSourceFromString(txObj.value(QStringLiteral("txPoseSource")).toString());
        h.txPoseTrusted = txObj.value(QStringLiteral("txPoseTrusted")).toBool(false);
    }

    const QJsonObject intObj = root.value(QStringLiteral("intensity")).toObject();
    h.intensityDomain = intensityDomainFromString(intObj.value(QStringLiteral("domain")).toString());
    h.pixelType = intObj.value(QStringLiteral("pixelType")).toString(QStringLiteral("UInt16"));
    h.storageContainer = intObj.value(QStringLiteral("storageContainer")).toString(QStringLiteral("raw"));
    h.bigEndian = (intObj.value(QStringLiteral("endianness")).toString().compare(QStringLiteral("Big"), Qt::CaseInsensitive) == 0);
    h.headerBytes = std::max(0, intObj.value(QStringLiteral("headerBytes")).toInt(0));
    h.validBits = std::clamp(intObj.value(QStringLiteral("validBits")).toInt(16), 8, 32);
    h.appliedCorrections = parseAppliedCorrections(intObj.value(QStringLiteral("appliedCorrections")).toObject());

    const QJsonObject csObj = intObj.value(QStringLiteral("calibrationScale")).toObject();
    h.calibrationScale.effectiveAirI0 = csObj.value(QStringLiteral("effectiveAirI0")).toDouble(0.0);
    h.calibrationScale.zeroOffset = csObj.value(QStringLiteral("zeroOffset")).toDouble(0.0);
    h.calibrationScale.scaleSource = csObj.value(QStringLiteral("scaleSource")).toString();
    h.calibrationScale.scaleVersion = csObj.value(QStringLiteral("scaleVersion")).toString();

    const QJsonObject dfObj = intObj.value(QStringLiteral("darkFlat")).toObject();
    h.darkFlat.calibVersion = dfObj.value(QStringLiteral("calibVersion")).toString();
    h.darkFlat.darkRelativePath = dfObj.value(QStringLiteral("darkPath")).toString();
    h.darkFlat.darkSha256 = dfObj.value(QStringLiteral("darkSha256")).toString().trimmed().toLower();
    h.darkFlat.flatRelativePath = dfObj.value(QStringLiteral("flatPath")).toString();
    h.darkFlat.flatSha256 = dfObj.value(QStringLiteral("flatSha256")).toString().trimmed().toLower();
    h.darkFlat.fixedDarkLevel = dfObj.value(QStringLiteral("fixedDarkLevel")).toDouble(0.0);
    h.darkFlat.fixedAirI0 = dfObj.value(QStringLiteral("fixedAirI0")).toDouble(0.0);

    if (!h.darkFlat.darkRelativePath.isEmpty() && !isSafeRelativePath(h.darkFlat.darkRelativePath)) {
        if (error) *error = QStringLiteral("Unsafe darkPath in scan_session.json");
        return false;
    }
    if (!h.darkFlat.flatRelativePath.isEmpty() && !isSafeRelativePath(h.darkFlat.flatRelativePath)) {
        if (error) *error = QStringLiteral("Unsafe flatPath in scan_session.json");
        return false;
    }

    const QJsonObject vpObj = root.value(QStringLiteral("validationPolicy")).toObject();
    h.validationPolicy.txDriftToleranceMm = std::max(0.0, vpObj.value(QStringLiteral("txDriftToleranceMm")).toDouble(0.0));
    h.validationPolicy.szDzSyncToleranceMm = std::max(0.0, vpObj.value(QStringLiteral("szDzSyncToleranceMm")).toDouble(0.0));
    h.validationPolicy.angleDeviationToleranceDeg =
        std::max(0.0, vpObj.value(QStringLiteral("angleDeviationToleranceDeg")).toDouble(0.0));
    h.validationPolicy.maxAllowedAngularGapDeg =
        std::max(0.0, vpObj.value(QStringLiteral("maxAllowedAngularGapDeg")).toDouble(0.0));
    h.validationPolicy.magnificationToleranceRel =
        std::max(0.0, vpObj.value(QStringLiteral("magnificationToleranceRel")).toDouble(0.0));
    h.validationPolicy.minTxOverlapPx = std::max(0.0, vpObj.value(QStringLiteral("minTxOverlapPx")).toDouble(0.0));
    h.validationPolicy.minCorPeakGain = std::max(0.0, vpObj.value(QStringLiteral("minCorPeakGain")).toDouble(0.0));

    // Verify SOD/SDD magnification consistency if declaredMagnification is provided
    if (h.declaredMagnification > 0.0) {
        const double geomMag = h.sddMm / h.sodMm;
        const double relErr = std::abs(geomMag - h.declaredMagnification) / h.declaredMagnification;
        const double tol = (h.validationPolicy.magnificationToleranceRel > 0.0)
                               ? h.validationPolicy.magnificationToleranceRel
                               : 0.01;
        if (relErr > tol) {
            if (error) {
                *error = QStringLiteral("declaredMagnification (%1) disagrees with SDD/SOD (%2, relErr=%3 > %4)")
                             .arg(h.declaredMagnification, 0, 'f', 4)
                             .arg(geomMag, 0, 'f', 4)
                             .arg(relErr, 0, 'f', 4)
                             .arg(tol, 0, 'f', 4);
            }
            return false;
        }
    }

    const QJsonObject rbObj = root.value(QStringLiteral("recipeBinding")).toObject();
    h.recipeBinding.scanRecipeId = rbObj.value(QStringLiteral("scanRecipeId")).toString();
    h.recipeBinding.reconRecipeId = rbObj.value(QStringLiteral("reconRecipeId")).toString();
    h.recipeBinding.baseReconRecipeVersion = rbObj.value(QStringLiteral("reconRecipeVersion")).toInt(0);

    h.valid = true;
    header_ = std::move(h);
    watermark_.plannedCount = header_.plannedProjectionCount;
    return refresh(nullptr, error);
}

bool CommittedStreamProjectionSource::refresh(ProjectionSourceWatermark *outWatermark, QString *error) {
    if (!header_.valid) {
        if (error) *error = QStringLiteral("Projection source is not open");
        return false;
    }

    // Re-check immutable session header hash to detect mid-run geometry/calibration mutation.
    QString currentSessionSha;
    qint64 currentSessionSize = 0;
    const QString sessionPath = QDir(runDir_).filePath(QStringLiteral("scan_session.json"));
    if (!computeFileSha256AndSize(sessionPath, &currentSessionSha, &currentSessionSize, error) ||
        currentSessionSha.compare(header_.rawSessionSha256, Qt::CaseInsensitive) != 0) {
        watermark_.hasConflict = true;
        watermark_.conflictReason = QStringLiteral("scan_session.json mutated after session open");
        if (outWatermark) *outWatermark = watermark_;
        if (error) *error = watermark_.conflictReason;
        return false;
    }

    watermark_.ignoredTrailingPartialLine = false;
    const QString jsonlPath = QDir(runDir_).filePath(QStringLiteral("projections.committed.jsonl"));
    if (QFileInfo::exists(jsonlPath)) {
        jsonlObserved_ = true;
        QFile jf(jsonlPath);
        if (!jf.open(QIODevice::ReadOnly)) {
            if (error) *error = QStringLiteral("Cannot open projections.committed.jsonl");
            return false;
        }
        const qint64 fileSize = jf.size();
        if (fileSize < lastParsedJsonlOffset_) {
            watermark_.hasConflict = true;
            watermark_.conflictReason = QStringLiteral("projections.committed.jsonl truncated unexpectedly");
            if (outWatermark) *outWatermark = watermark_;
            if (error) *error = watermark_.conflictReason;
            return false;
        }
        if (lastParsedJsonlOffset_ > 0) {
            QString curPrefixSha;
            if (!computeFilePrefixSha256(jf, lastParsedJsonlOffset_, &curPrefixSha) ||
                curPrefixSha != lastParsedPrefixSha256_) {
                watermark_.hasConflict = true;
                watermark_.conflictReason =
                    QStringLiteral("projections.committed.jsonl already-committed prefix was modified on disk");
                if (outWatermark) *outWatermark = watermark_;
                if (error) *error = watermark_.conflictReason;
                return false;
            }
        }
        if (fileSize > lastParsedJsonlOffset_) {
            jf.seek(lastParsedJsonlOffset_);
            const QByteArray chunk = jf.read(fileSize - lastParsedJsonlOffset_);
            qint64 pos = 0;
            while (pos < chunk.size()) {
                const int nlIdx = chunk.indexOf('\n', static_cast<int>(pos));
                if (nlIdx < 0) {
                    // Unterminated trailing line (receiver still flushing): safely defer to next refresh()
                    watermark_.ignoredTrailingPartialLine = true;
                    break;
                }
                const QByteArray rawLine = chunk.mid(static_cast<int>(pos), nlIdx - static_cast<int>(pos)).trimmed();
                const qint64 nextPos = static_cast<qint64>(nlIdx) + 1;
                if (rawLine.isEmpty()) {
                    pos = nextPos;
                    continue;
                }

                QJsonParseError pe;
                const QJsonDocument ld = QJsonDocument::fromJson(rawLine, &pe);
                if (pe.error != QJsonParseError::NoError || !ld.isObject()) {
                    const bool isLastLineInFile = (nextPos >= chunk.size());
                    if (isLastLineInFile) {
                        watermark_.ignoredTrailingPartialLine = true;
                        break;
                    }
                    watermark_.hasConflict = true;
                    watermark_.conflictReason = QStringLiteral("Malformed JSONL line in projections.committed.jsonl: %1")
                                                    .arg(pe.errorString());
                    break;
                }

                CommittedProjectionRecord rec;
                QString parseErr;
                if (!parseProjectionRecordJson(ld.object(), &rec, &parseErr)) {
                    watermark_.hasConflict = true;
                    watermark_.conflictReason = parseErr;
                    break;
                }
                if (rec.runId != header_.runId) {
                    watermark_.hasConflict = true;
                    watermark_.conflictReason = QStringLiteral("Projection runId mismatch (%1 vs %2)")
                                                    .arg(rec.runId, header_.runId);
                    break;
                }
                if (rec.projectionIndex > header_.plannedProjectionCount) {
                    watermark_.hasConflict = true;
                    watermark_.conflictReason = QStringLiteral("Projection index %1 exceeds plannedProjectionCount %2")
                                                    .arg(rec.projectionIndex)
                                                    .arg(header_.plannedProjectionCount);
                    break;
                }
                if (rec.width != header_.detector.roiW || rec.height != header_.detector.roiH) {
                    watermark_.hasConflict = true;
                    watermark_.conflictReason = QStringLiteral("Projection #%1 size %2x%3 != session ROI %4x%5")
                                                    .arg(rec.projectionIndex)
                                                    .arg(rec.width)
                                                    .arg(rec.height)
                                                    .arg(header_.detector.roiW)
                                                    .arg(header_.detector.roiH);
                    break;
                }

                auto it = recordsByIndex_.find(rec.projectionIndex);
                if (it != recordsByIndex_.end()) {
                    if (!it->second.matchesIdentically(rec)) {
                        watermark_.hasConflict = true;
                        watermark_.conflictReason = QStringLiteral("Conflict on duplicate projectionIndex #%1: content/pose/metadata mismatch")
                                                        .arg(rec.projectionIndex);
                        break;
                    }
                    // Exact duplicate: idempotent dedup
                } else {
                    if (!rec.isPoseOfficiallyTrusted()) {
                        ++untrustedCount_;
                    }
                    bool outOfTol = false;
                    if (header_.validationPolicy.txDriftToleranceMm > 0.0 &&
                        std::abs(rec.txMm - header_.txOffset.txActualMm) > header_.validationPolicy.txDriftToleranceMm) {
                        outOfTol = true;
                    }
                    if (header_.helical.enabled && header_.validationPolicy.szDzSyncToleranceMm > 0.0) {
                        const double curDelta = rec.dzMm - rec.szMm;
                        const double initDelta = header_.helical.initialDzMinusSzMm();
                        if (std::abs(curDelta - initDelta) > header_.validationPolicy.szDzSyncToleranceMm) {
                            outOfTol = true;
                        }
                    }
                    if (outOfTol) ++outOfToleranceCount_;
                    recordsByIndex_.emplace(rec.projectionIndex, std::move(rec));
                }

                pos = nextPos;
            }
            lastParsedJsonlOffset_ += pos;
            if (lastParsedJsonlOffset_ > 0) {
                computeFilePrefixSha256(jf, lastParsedJsonlOffset_, &lastParsedPrefixSha256_);
            }
        }
    } else if (jsonlObserved_ && lastParsedJsonlOffset_ > 0) {
        watermark_.hasConflict = true;
        watermark_.conflictReason = QStringLiteral("projections.committed.jsonl disappeared after session open");
        if (outWatermark) *outWatermark = watermark_;
        if (error) *error = watermark_.conflictReason;
        return false;
    }

    recomputeWatermark();
    checkFinalManifest();
    if (outWatermark) *outWatermark = watermark_;
    return !watermark_.hasConflict;
}

void CommittedStreamProjectionSource::recomputeWatermark() {
    watermark_.plannedCount = header_.plannedProjectionCount;
    watermark_.committedUniqueCount = static_cast<int>(recordsByIndex_.size());
    watermark_.maxSeenIndex = recordsByIndex_.empty() ? 0 : recordsByIndex_.rbegin()->first;
    watermark_.untrustedPoseCount = untrustedCount_;
    watermark_.outOfTolerancePoseCount = outOfToleranceCount_;

    int contiguous = 0;
    while (contiguous < header_.plannedProjectionCount &&
           recordsByIndex_.find(contiguous + 1) != recordsByIndex_.end()) {
        ++contiguous;
    }
    watermark_.committedContiguousCount = contiguous;

    watermark_.missingIndices.clear();
    for (int i = 1; i <= watermark_.maxSeenIndex; ++i) {
        if (recordsByIndex_.find(i) == recordsByIndex_.end()) {
            watermark_.missingIndices.push_back(i);
        }
    }
}

void CommittedStreamProjectionSource::checkFinalManifest() {
    const QString finalPath = QDir(runDir_).filePath(QStringLiteral("session_final.json"));
    if (!QFileInfo::exists(finalPath)) {
        watermark_.finalManifestPresent = false;
        watermark_.finalManifestState = watermark_.hasConflict ? SessionRunState::Conflict : SessionRunState::Active;
        watermark_.finalManifestAbortReason.clear();
        return;
    }
    watermark_.finalManifestPresent = true;
    QFile ff(finalPath);
    if (!ff.open(QIODevice::ReadOnly)) {
        watermark_.finalManifestState = SessionRunState::Failed;
        return;
    }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(ff.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        watermark_.finalManifestState = SessionRunState::Failed;
        return;
    }
    const QJsonObject obj = doc.object();
    watermark_.finalManifestState = parseFinalStateString(obj.value(QStringLiteral("status")).toString());
    watermark_.finalManifestAbortReason = obj.value(QStringLiteral("abortReason")).toString();
}

bool CommittedStreamProjectionSource::readProjectionRecord(int projectionIndex1Based,
                                                           CommittedProjectionRecord *outRec,
                                                           QString *error) const {
    auto it = recordsByIndex_.find(projectionIndex1Based);
    if (it == recordsByIndex_.end()) {
        if (error) *error = QStringLiteral("Projection #%1 not yet committed").arg(projectionIndex1Based);
        return false;
    }
    if (outRec) *outRec = it->second;
    return true;
}

bool CommittedStreamProjectionSource::loadImageFileBySpec(const QString &relPath,
                                                          const QString &pixelFormat,
                                                          const QString &storageContainer,
                                                          int width,
                                                          int height,
                                                          int headerBytes,
                                                          bool bigEndian,
                                                          std::vector<float> *outPixels,
                                                          QString *error) const {
    if (!isSafeRelativePath(relPath)) {
        if (error) *error = QStringLiteral("Rejected unsafe relative path: %1").arg(relPath);
        return false;
    }
    const QString absPath = QDir(runDir_).filePath(relPath);
    if (!QFileInfo::exists(absPath)) {
        if (error) *error = QStringLiteral("Image file not found: %1").arg(relPath);
        return false;
    }
    helical::DatasetScanInfo singleInfo;
    singleInfo.valid = true;
    singleInfo.directory = runDir_;
    singleInfo.framePaths = {absPath};
    const bool isRaw = (storageContainer.compare(QStringLiteral("raw"), Qt::CaseInsensitive) == 0) ||
                       absPath.endsWith(QStringLiteral(".raw"), Qt::CaseInsensitive);
    singleInfo.format = isRaw ? ProjectionFormat::RawBinary
                              : (mapPixelFormatString(pixelFormat) == RawProjectionPixelType::Float32
                                     ? ProjectionFormat::TiffFloat32
                                     : ProjectionFormat::TiffUInt16);
    helical::HelicalGeometryParams hp;
    hp.detCols = width;
    hp.detRows = height;
    hp.verticalFlip = false;
    hp.forceRawBinary = isRaw;
    hp.rawHeaderBytes = std::max(0, headerBytes);
    hp.rawPixelType = mapPixelFormatString(pixelFormat);
    hp.rawBigEndian = bigEndian;
    return helical::loadProjectionFloat32(singleInfo, hp, 0, outPixels, error);
}

bool CommittedStreamProjectionSource::loadProjectionPixels(int projectionIndex1Based,
                                                           std::vector<float> *outPixels,
                                                           QString *error) const {
    CommittedProjectionRecord rec;
    if (!readProjectionRecord(projectionIndex1Based, &rec, error)) return false;
    if (!isSafeRelativePath(rec.relativePath)) {
        if (error) *error = QStringLiteral("Rejected unsafe relative path: %1").arg(rec.relativePath);
        return false;
    }
    if (rec.sha256.size() == 64) {
        QString actualSha;
        qint64 actualSize = 0;
        const QString absPath = QDir(runDir_).filePath(rec.relativePath);
        if (!computeFileSha256AndSize(absPath, &actualSha, &actualSize, error)) return false;
        if (actualSize != rec.byteLength || actualSha.compare(rec.sha256, Qt::CaseInsensitive) != 0) {
            if (error) {
                *error = QStringLiteral("Projection #%1 image file mismatch vs committed byteLength/sha256")
                             .arg(projectionIndex1Based);
            }
            return false;
        }
    }
    return loadImageFileBySpec(rec.relativePath,
                               rec.pixelFormat,
                               rec.storageContainer,
                               rec.width,
                               rec.height,
                               header_.headerBytes,
                               header_.bigEndian,
                               outPixels,
                               error);
}

bool CommittedStreamProjectionSource::loadFrozenDarkField(std::vector<float> *outDark, QString *error) const {
    if (!outDark) return false;
    outDark->clear();
    // Prevent duplicate dark subtraction when receiver/detector already applied offset correction.
    if (header_.appliedCorrections.offsetApplied || header_.intensityDomain == IntensityDomain::LineIntegral) {
        return true;
    }
    const std::size_t nPix = static_cast<std::size_t>(header_.detector.roiW) *
                             static_cast<std::size_t>(header_.detector.roiH);
    if (!header_.darkFlat.darkRelativePath.isEmpty()) {
        const QString absPath = QDir(runDir_).filePath(header_.darkFlat.darkRelativePath);
        if (!header_.darkFlat.darkSha256.isEmpty()) {
            QString sha;
            qint64 sz = 0;
            if (!computeFileSha256AndSize(absPath, &sha, &sz, error) ||
                sha.compare(header_.darkFlat.darkSha256, Qt::CaseInsensitive) != 0) {
                if (error) *error = QStringLiteral("Frozen dark field SHA-256 mismatch");
                return false;
            }
        }
        return loadImageFileBySpec(header_.darkFlat.darkRelativePath,
                                   header_.pixelType,
                                   header_.storageContainer,
                                   header_.detector.roiW,
                                   header_.detector.roiH,
                                   header_.headerBytes,
                                   header_.bigEndian,
                                   outDark,
                                   error);
    }
    if (header_.darkFlat.fixedDarkLevel != 0.0) {
        outDark->assign(nPix, static_cast<float>(header_.darkFlat.fixedDarkLevel));
    }
    return true;
}

bool CommittedStreamProjectionSource::loadFrozenFlatField(std::vector<float> *outFlat, QString *error) const {
    if (!outFlat) return false;
    outFlat->clear();
    // Prevent duplicate flat-field normalization when gain correction already applied.
    // Intensity scale (effectiveAirI0) for CorrectedCounts is checked separately via hasValidIntensityScale().
    if (header_.appliedCorrections.gainApplied ||
        header_.intensityDomain == IntensityDomain::CorrectedCounts ||
        header_.intensityDomain == IntensityDomain::NormalizedTransmission ||
        header_.intensityDomain == IntensityDomain::LineIntegral) {
        return true;
    }
    const std::size_t nPix = static_cast<std::size_t>(header_.detector.roiW) *
                             static_cast<std::size_t>(header_.detector.roiH);
    if (!header_.darkFlat.flatRelativePath.isEmpty()) {
        const QString absPath = QDir(runDir_).filePath(header_.darkFlat.flatRelativePath);
        if (!header_.darkFlat.flatSha256.isEmpty()) {
            QString sha;
            qint64 sz = 0;
            if (!computeFileSha256AndSize(absPath, &sha, &sz, error) ||
                sha.compare(header_.darkFlat.flatSha256, Qt::CaseInsensitive) != 0) {
                if (error) *error = QStringLiteral("Frozen flat field SHA-256 mismatch");
                return false;
            }
        }
        return loadImageFileBySpec(header_.darkFlat.flatRelativePath,
                                   header_.pixelType,
                                   header_.storageContainer,
                                   header_.detector.roiW,
                                   header_.detector.roiH,
                                   header_.headerBytes,
                                   header_.bigEndian,
                                   outFlat,
                                   error);
    }
    if (header_.calibrationScale.effectiveAirI0 > 0.0) {
        outFlat->assign(nPix, static_cast<float>(header_.calibrationScale.effectiveAirI0));
        return true;
    }
    if (header_.darkFlat.fixedAirI0 > 0.0) {
        outFlat->assign(nPix, static_cast<float>(header_.darkFlat.fixedAirI0));
        return true;
    }
    // Missing flat/I0 is handled as diagnosable WaitingForCalibrationScale by session open/step.
    return true;
}

} // namespace ct::recon
