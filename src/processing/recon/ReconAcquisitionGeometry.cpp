#include "processing/recon/ReconAcquisitionGeometry.h"

#include "processing/recon/ReconProjectionSource.h"
#include "processing/recon/ReconTypes.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>

#include <cmath>
#include <limits>

namespace ct::recon {
namespace {

bool parseStrictInt32(const QJsonValue &val, int *out) {
    if (!val.isDouble()) return false;
    const double d = val.toDouble(std::numeric_limits<double>::quiet_NaN());
    if (!std::isfinite(d) || std::floor(d) != d ||
        d < static_cast<double>(std::numeric_limits<int>::min()) ||
        d > static_cast<double>(std::numeric_limits<int>::max())) {
        return false;
    }
    *out = static_cast<int>(std::llround(d));
    return true;
}

bool parseStrictPair(const QJsonObject &obj,
                     const QString &key,
                     bool *outPresent,
                     double *outX,
                     double *outY,
                     QString *error) {
    if (outPresent) *outPresent = false;
    if (!obj.contains(key)) return true;
    const QJsonValue v = obj.value(key);
    if (!v.isArray()) {
        if (error) *error = QStringLiteral("detector.%1 must be a 2-element numeric array").arg(key);
        return false;
    }
    const QJsonArray arr = v.toArray();
    if (arr.size() != 2 || !arr[0].isDouble() || !arr[1].isDouble()) {
        if (error) *error = QStringLiteral("detector.%1 must contain exactly 2 finite numbers").arg(key);
        return false;
    }
    const double x = arr[0].toDouble(std::numeric_limits<double>::quiet_NaN());
    const double y = arr[1].toDouble(std::numeric_limits<double>::quiet_NaN());
    if (!std::isfinite(x) || !std::isfinite(y)) {
        if (error) *error = QStringLiteral("detector.%1 contains non-finite values").arg(key);
        return false;
    }
    if (outX) *outX = x;
    if (outY) *outY = y;
    if (outPresent) *outPresent = true;
    return true;
}

} // namespace

bool DetectorModeDescriptor::validateDetectorBoundsAndPitch(QString *error) const {
    if (clockwiseDegrees != 0 && clockwiseDegrees != 90 &&
        clockwiseDegrees != 180 && clockwiseDegrees != 270) {
        if (error) {
            *error = QStringLiteral("Invalid detector clockwiseDegrees (%1); allowed values are 0, 90, 180, 270")
                         .arg(clockwiseDegrees);
        }
        return false;
    }
    if (rawWidth <= 0 || rawHeight <= 0 || roiW <= 0 || roiH <= 0) {
        if (error) *error = QStringLiteral("Invalid detector raw/ROI dimensions (%1x%2, ROI %3x%4)")
                                .arg(rawWidth).arg(rawHeight).arg(roiW).arg(roiH);
        return false;
    }
    if (binX <= 0 || binY <= 0) {
        if (error) *error = QStringLiteral("Invalid detector binning (%1x%2)").arg(binX).arg(binY);
        return false;
    }
    const std::int64_t rotW = (clockwiseDegrees == 90 || clockwiseDegrees == 270)
                                  ? static_cast<std::int64_t>(rawHeight)
                                  : static_cast<std::int64_t>(rawWidth);
    const std::int64_t rotH = (clockwiseDegrees == 90 || clockwiseDegrees == 270)
                                  ? static_cast<std::int64_t>(rawWidth)
                                  : static_cast<std::int64_t>(rawHeight);
    if (roiX < 0 || roiY < 0 ||
        static_cast<std::int64_t>(roiX) + static_cast<std::int64_t>(roiW) > rotW ||
        static_cast<std::int64_t>(roiY) + static_cast<std::int64_t>(roiH) > rotH) {
        if (error) {
            *error = QStringLiteral("Detector ROI [%1, %2, %3x%4] exceeds rotated detector bounds %5x%6")
                         .arg(roiX).arg(roiY).arg(roiW).arg(roiH).arg(rotW).arg(rotH);
        }
        return false;
    }
    if (pixelWidthMm <= 0.0 || pixelHeightMm <= 0.0 || !std::isfinite(pixelWidthMm) || !std::isfinite(pixelHeightMm)) {
        if (error) *error = QStringLiteral("Invalid detector pixel pitch (%1 x %2 mm)").arg(pixelWidthMm).arg(pixelHeightMm);
        return false;
    }
    if (basePixelWidthMm > 0.0 &&
        std::abs(pixelWidthMm - basePixelWidthMm * static_cast<double>(binX)) > 1e-4) {
        if (error) {
            *error = QStringLiteral("pixelWidthMm (%1) != basePixelWidthMm (%2) * binX (%3)")
                         .arg(pixelWidthMm, 0, 'f', 6)
                         .arg(basePixelWidthMm, 0, 'f', 6)
                         .arg(binX);
        }
        return false;
    }
    if (basePixelHeightMm > 0.0 &&
        std::abs(pixelHeightMm - basePixelHeightMm * static_cast<double>(binY)) > 1e-4) {
        if (error) {
            *error = QStringLiteral("pixelHeightMm (%1) != basePixelHeightMm (%2) * binY (%3)")
                         .arg(pixelHeightMm, 0, 'f', 6)
                         .arg(basePixelHeightMm, 0, 'f', 6)
                         .arg(binY);
        }
        return false;
    }
    return true;
}

bool DetectorModeDescriptor::resolveAndValidatePrincipalPoint(PrincipalPointResolutionMode mode,
                                                              QString *error,
                                                              double tolPx) {
    if (!validateDetectorBoundsAndPitch(error)) return false;

    if (hasOpticalPrincipalPointRaw && hasPrincipalPointOutput) {
        double expU = 0.0, expV = 0.0;
        mapRawToOutput(opticalPrincipalPointRawX, opticalPrincipalPointRawY, &expU, &expV);
        if (std::abs(expU - principalPointOutputX) > tolPx ||
            std::abs(expV - principalPointOutputY) > tolPx) {
            if (error) {
                *error = QStringLiteral("principalPointOutputPx (%1, %2) disagrees with DetectorImageMap(opticalPrincipalPointRawPx) = (%3, %4)")
                             .arg(principalPointOutputX, 0, 'f', 4)
                             .arg(principalPointOutputY, 0, 'f', 4)
                             .arg(expU, 0, 'f', 4)
                             .arg(expV, 0, 'f', 4);
            }
            return false;
        }
        // Preserve principalPointDerivedFromRawSize (false when parsed from JSON; true if already
        // derived earlier in AllowRawSizeMidpointFallback and re-validated here).
        hasAcquisitionGeometry = true;
        return true;
    }

    if (mode == PrincipalPointResolutionMode::RequireExplicit) {
        if (error) {
            if (!hasOpticalPrincipalPointRaw && !hasPrincipalPointOutput) {
                *error = QStringLiteral("Missing required detector.opticalPrincipalPointRawPx and detector.principalPointOutputPx");
            } else if (!hasOpticalPrincipalPointRaw) {
                *error = QStringLiteral("Missing required detector.opticalPrincipalPointRawPx");
            } else {
                *error = QStringLiteral("Missing required detector.principalPointOutputPx");
            }
        }
        return false;
    }

    // AllowRawSizeMidpointFallback: prefer calibrated raw principal point when present;
    // otherwise derive from current readout mode's raw dimensions ((W-1)/2, (H-1)/2).
    if (hasOpticalPrincipalPointRaw) {
        double outU = 0.0, outV = 0.0;
        mapRawToOutput(opticalPrincipalPointRawX, opticalPrincipalPointRawY, &outU, &outV);
        principalPointOutputX = outU;
        principalPointOutputY = outV;
        hasPrincipalPointOutput = true;
        principalPointDerivedFromRawSize = false;
        hasAcquisitionGeometry = true;
        return true;
    }

    const double rawMidX = 0.5 * static_cast<double>(rawWidth - 1);
    const double rawMidY = 0.5 * static_cast<double>(rawHeight - 1);
    double derivedU = 0.0, derivedV = 0.0;
    mapRawToOutput(rawMidX, rawMidY, &derivedU, &derivedV);

    if (hasPrincipalPointOutput) {
        if (std::abs(derivedU - principalPointOutputX) > tolPx ||
            std::abs(derivedV - principalPointOutputY) > tolPx) {
            if (error) {
                *error = QStringLiteral("principalPointOutputPx (%1, %2) disagrees with DetectorImageMap(rawMidpoint %3x%4) = (%5, %6)")
                             .arg(principalPointOutputX, 0, 'f', 4)
                             .arg(principalPointOutputY, 0, 'f', 4)
                             .arg(rawWidth)
                             .arg(rawHeight)
                             .arg(derivedU, 0, 'f', 4)
                             .arg(derivedV, 0, 'f', 4);
            }
            return false;
        }
    } else {
        principalPointOutputX = derivedU;
        principalPointOutputY = derivedV;
        hasPrincipalPointOutput = true;
    }
    opticalPrincipalPointRawX = rawMidX;
    opticalPrincipalPointRawY = rawMidY;
    hasOpticalPrincipalPointRaw = true;
    principalPointDerivedFromRawSize = true;
    hasAcquisitionGeometry = true;
    return true;
}

bool DetectorModeDescriptor::validatePrincipalPointMapping(QString *error, double tolPx) const {
    DetectorModeDescriptor copy = *this;
    if (!copy.hasOpticalPrincipalPointRaw && !copy.hasPrincipalPointOutput) {
        // Direct struct callers in C++ (non-JSON) may populate raw/output doubles directly without flags.
        copy.hasOpticalPrincipalPointRaw = true;
        copy.hasPrincipalPointOutput = true;
    }
    return copy.resolveAndValidatePrincipalPoint(PrincipalPointResolutionMode::RequireExplicit, error, tolPx);
}

bool parseDetectorModeFromJson(const QJsonObject &detObj,
                               DetectorModeDescriptor *outDet,
                               PrincipalPointResolutionMode ppMode,
                               QString *error) {
    if (!outDet) return false;
    DetectorModeDescriptor d;
    d.model = detObj.value(QStringLiteral("model")).toString();
    d.modeId = detObj.value(QStringLiteral("modeId")).toString();
    if (detObj.contains(QStringLiteral("binX"))) {
        if (!parseStrictInt32(detObj.value(QStringLiteral("binX")), &d.binX) || d.binX < 1) {
            if (error) *error = QStringLiteral("detector.binX must be a positive integer");
            return false;
        }
    }
    if (detObj.contains(QStringLiteral("binY"))) {
        if (!parseStrictInt32(detObj.value(QStringLiteral("binY")), &d.binY) || d.binY < 1) {
            if (error) *error = QStringLiteral("detector.binY must be a positive integer");
            return false;
        }
    }
    if (!parseStrictInt32(detObj.value(QStringLiteral("rawWidth")), &d.rawWidth) ||
        !parseStrictInt32(detObj.value(QStringLiteral("rawHeight")), &d.rawHeight)) {
        if (error) *error = QStringLiteral("detector.rawWidth and detector.rawHeight must be 32-bit integers");
        return false;
    }
    d.basePixelWidthMm = detObj.value(QStringLiteral("basePixelWidthMm")).toDouble(0.0);
    d.basePixelHeightMm = detObj.value(QStringLiteral("basePixelHeightMm")).toDouble(0.0);
    d.pixelWidthMm = detObj.value(QStringLiteral("pixelWidthMm")).toDouble(0.0);
    d.pixelHeightMm = detObj.value(QStringLiteral("pixelHeightMm")).toDouble(0.0);
    d.configuredFrameRateHz = detObj.value(QStringLiteral("configuredFrameRateHz")).toDouble(0.0);
    if (detObj.contains(QStringLiteral("clockwiseDegrees"))) {
        const QJsonValue cwVal = detObj.value(QStringLiteral("clockwiseDegrees"));
        const double cwD = cwVal.toDouble(std::numeric_limits<double>::quiet_NaN());
        if (!cwVal.isDouble() || !std::isfinite(cwD) ||
            (cwD != 0.0 && cwD != 90.0 && cwD != 180.0 && cwD != 270.0)) {
            if (error) *error = QStringLiteral("detector.clockwiseDegrees must be 0, 90, 180, or 270");
            return false;
        }
        d.clockwiseDegrees = static_cast<int>(cwD);
    }
    d.flipX = detObj.value(QStringLiteral("flipX")).toBool(false);
    d.flipY = detObj.value(QStringLiteral("flipY")).toBool(false);
    const QJsonArray roiArr = detObj.value(QStringLiteral("roi")).toArray();
    if (roiArr.size() != 4 ||
        !parseStrictInt32(roiArr[0], &d.roiX) || !parseStrictInt32(roiArr[1], &d.roiY) ||
        !parseStrictInt32(roiArr[2], &d.roiW) || !parseStrictInt32(roiArr[3], &d.roiH)) {
        if (error) *error = QStringLiteral("detector.roi must be a 4-element [x, y, w, h] integer array within 32-bit range");
        return false;
    }

    if (!parseStrictPair(detObj, QStringLiteral("opticalPrincipalPointRawPx"),
                         &d.hasOpticalPrincipalPointRaw,
                         &d.opticalPrincipalPointRawX, &d.opticalPrincipalPointRawY, error)) {
        return false;
    }
    if (!parseStrictPair(detObj, QStringLiteral("principalPointOutputPx"),
                         &d.hasPrincipalPointOutput,
                         &d.principalPointOutputX, &d.principalPointOutputY, error)) {
        return false;
    }

    const QString initStr = detObj.value(QStringLiteral("corInitMode")).toString();
    d.corInitMode = (initStr.trimmed().compare(QStringLiteral("PendingAuto"), Qt::CaseInsensitive) == 0)
                        ? CorInitMode::PendingAuto
                        : CorInitMode::LockedManual;
    if (detObj.contains(QStringLiteral("corResidualPx"))) {
        const QJsonValue rv = detObj.value(QStringLiteral("corResidualPx"));
        const double r = rv.toDouble(std::numeric_limits<double>::quiet_NaN());
        if (!rv.isDouble() || !std::isfinite(r)) {
            if (error) *error = QStringLiteral("detector.corResidualPx must be a finite number");
            return false;
        }
        d.corResidualPx = r;
        d.hasExplicitCorResidual = true;
    }
    d.detectorTiltDeg = detObj.value(QStringLiteral("detectorTiltDeg")).toDouble(0.0);

    if (!d.resolveAndValidatePrincipalPoint(ppMode, error)) {
        return false;
    }
    *outDet = std::move(d);
    return true;
}

bool readStrictJsonCoordinate(const QJsonObject &obj,
                              const QStringList &keys,
                              double minVal,
                              double maxVal,
                              double *outVal,
                              bool *outKeyPresent,
                              bool *outInvalidFormat) {
    if (outKeyPresent) *outKeyPresent = false;
    if (outInvalidFormat) *outInvalidFormat = false;
    for (const QString &k : keys) {
        if (!obj.contains(k)) continue;
        if (outKeyPresent) *outKeyPresent = true;
        const QJsonValue v = obj.value(k);
        if (!v.isDouble()) {
            if (outInvalidFormat) *outInvalidFormat = true;
            continue;
        }
        const double d = v.toDouble(std::numeric_limits<double>::quiet_NaN());
        if (!std::isfinite(d) || d < minVal || d > maxVal) {
            if (outInvalidFormat) *outInvalidFormat = true;
            continue;
        }
        if (outVal) *outVal = d;
        return true;
    }
    return false;
}

QString formatAcquisitionDirectCenterNote(const DetectorModeDescriptor &det,
                                          double effectiveUCorPx,
                                          double effectiveVCenterPx) {
    const QString src = det.principalPointDerivedFromRawSize
                            ? QStringLiteral("Raw midpoint %1x%2 (bin %3x%4, rot %5, flip %6/%7) + ROI [%8,%9,%10x%11]")
                                  .arg(det.rawWidth).arg(det.rawHeight)
                                  .arg(det.binX).arg(det.binY)
                                  .arg(det.clockwiseDegrees)
                                  .arg(det.flipX ? 1 : 0).arg(det.flipY ? 1 : 0)
                                  .arg(det.roiX).arg(det.roiY).arg(det.roiW).arg(det.roiH)
                            : QStringLiteral("Calibrated raw PP (%1, %2) -> ROI [%3,%4,%5x%6]")
                                  .arg(det.opticalPrincipalPointRawX, 0, 'f', 2)
                                  .arg(det.opticalPrincipalPointRawY, 0, 'f', 2)
                                  .arg(det.roiX).arg(det.roiY).arg(det.roiW).arg(det.roiH);
    const QString resTag = (std::abs(det.corResidualPx) <= 1e-6)
                               ? QStringLiteral("residual=0.00 px (geometric assumption)")
                               : QStringLiteral("residual=%1 px").arg(det.corResidualPx, 0, 'f', 3);
    return QStringLiteral("%1 · %2 -> u=%3 px, v=%4 px (no image search)")
        .arg(src, resTag)
        .arg(effectiveUCorPx, 0, 'f', 3)
        .arg(effectiveVCenterPx, 0, 'f', 3);
}

QString reconCenterPolicyToString(ReconCenterPolicy p) {
    switch (p) {
    case ReconCenterPolicy::AcquisitionGeometryDirect: return QStringLiteral("AcquisitionGeometryDirect");
    case ReconCenterPolicy::ManualFixed: return QStringLiteral("ManualFixed");
    case ReconCenterPolicy::AutoCalibrate:
    default: return QStringLiteral("AutoCalibrate");
    }
}

ReconCenterPolicy reconCenterPolicyFromString(const QString &s) {
    const QString t = s.trimmed();
    if (t.compare(QStringLiteral("AcquisitionGeometryDirect"), Qt::CaseInsensitive) == 0) {
        return ReconCenterPolicy::AcquisitionGeometryDirect;
    }
    if (t.compare(QStringLiteral("ManualFixed"), Qt::CaseInsensitive) == 0) {
        return ReconCenterPolicy::ManualFixed;
    }
    return ReconCenterPolicy::AutoCalibrate;
}

QString corCenterSourceToString(CorCenterSource s) {
    switch (s) {
    case CorCenterSource::HistoricalVerifiedSeed: return QStringLiteral("HistoricalVerifiedSeed");
    case CorCenterSource::NominalGeometrySeed: return QStringLiteral("NominalGeometrySeed");
    case CorCenterSource::CurrentScanAutoConfirmed: return QStringLiteral("CurrentScanAutoConfirmed");
    case CorCenterSource::AcquisitionGeometryCalibrated: return QStringLiteral("AcquisitionGeometryCalibrated");
    case CorCenterSource::AcquisitionGeometryRawMidpoint: return QStringLiteral("AcquisitionGeometryRawMidpoint");
    case CorCenterSource::LockedManual:
    default: return QStringLiteral("LockedManual");
    }
}

CorCenterSource corCenterSourceFromString(const QString &s) {
    const QString t = s.trimmed();
    if (t == QStringLiteral("HistoricalVerifiedSeed")) return CorCenterSource::HistoricalVerifiedSeed;
    if (t == QStringLiteral("NominalGeometrySeed")) return CorCenterSource::NominalGeometrySeed;
    if (t == QStringLiteral("CurrentScanAutoConfirmed")) return CorCenterSource::CurrentScanAutoConfirmed;
    if (t == QStringLiteral("AcquisitionGeometryCalibrated")) return CorCenterSource::AcquisitionGeometryCalibrated;
    if (t == QStringLiteral("AcquisitionGeometryRawMidpoint")) return CorCenterSource::AcquisitionGeometryRawMidpoint;
    return CorCenterSource::LockedManual;
}

bool tryScanSessionV1ToDatasetInfo(const QString &sessionDir, ReconDatasetInfo *outInfo) {
    if (!outInfo || !CommittedStreamProjectionSource::isSessionV1Directory(sessionDir)) return false;

    CommittedStreamProjectionSource src(PrincipalPointResolutionMode::AllowRawSizeMidpointFallback);
    QString err;
    if (!src.open(sessionDir, &err)) {
        outInfo->valid = false;
        outInfo->directory = QDir::cleanPath(sessionDir);
        outInfo->errorText = err.isEmpty() ? QStringLiteral("Failed to open scan_session.json") : err;
        outInfo->acquisitionGeometry.present = true;
        outInfo->acquisitionGeometry.valid = false;
        outInfo->acquisitionGeometry.errorText = outInfo->errorText;
        return true;
    }

    const ReconSessionHeader h = src.header();
    const ProjectionSourceWatermark wm = src.watermark();
    ReconGeometry geom = h.toBaseReconGeometry();
    QStringList frames;
    std::vector<double> angles;
    frames.reserve(wm.committedContiguousCount);
    angles.reserve(static_cast<std::size_t>(std::max(0, wm.committedContiguousCount)));
    for (int i = 1; i <= wm.committedContiguousCount; ++i) {
        CommittedProjectionRecord r;
        if (src.readProjectionRecord(i, &r, nullptr)) {
            frames.push_back(QDir(h.runDir).filePath(r.relativePath));
            angles.push_back(r.cumulativeAngleDeg);
        }
    }
    if (frames.isEmpty()) {
        outInfo->valid = false;
        outInfo->directory = h.runDir;
        outInfo->errorText = QStringLiteral("scan_session.json opened cleanly but no committed projections exist yet");
        outInfo->acquisitionGeometry.present = true;
        outInfo->acquisitionGeometry.valid = true;
        outInfo->acquisitionGeometry.detector = h.detector;
        return true;
    }

    geom.totalFrames = static_cast<int>(frames.size());
    if (static_cast<int>(angles.size()) == geom.totalFrames) {
        geom.anglesDeg = std::move(angles);
        geom.startAngleDeg = geom.anglesDeg.front();
        if (geom.anglesDeg.size() >= 2) {
            const double stepEst = std::abs(geom.anglesDeg.back() - geom.anglesDeg.front()) /
                                   static_cast<double>(geom.anglesDeg.size() - 1);
            geom.angularSpanDeg = std::abs(geom.anglesDeg.back() - geom.anglesDeg.front()) + stepEst;
        }
    }

    outInfo->valid = true;
    outInfo->hasMetadataFile = true;
    outInfo->isSessionV1Archive = true;
    outInfo->sessionV1RootDir = h.runDir;
    outInfo->sessionV1RunId = h.runId;
    outInfo->sessionV1Sha256 = h.rawSessionSha256.trimmed().toLower();
    outInfo->cacheIdentityToken = QStringLiteral("v1|%1|%2").arg(outInfo->sessionV1RunId, outInfo->sessionV1Sha256);
    outInfo->sessionPlannedFrameCount = h.plannedProjectionCount;
    outInfo->sessionPlannedAngularSpanDeg = h.plannedAngularSpanDeg;
    outInfo->directory = h.runDir;
    const QString cont = h.storageContainer.trimmed().toLower();
    outInfo->format = (cont == QStringLiteral("tiff") || cont == QStringLiteral("tif"))
                          ? ProjectionFormat::TiffUInt16
                          : ProjectionFormat::RawBinary;
    outInfo->inferredModality = geom.modality;
    if (h.intensityDomain == IntensityDomain::CorrectedCounts && h.calibrationScale.effectiveAirI0 > 0.0) {
        geom.darkFlat.airMode = AirFieldMode::FixedScalar;
        geom.darkFlat.airFixedValue = h.calibrationScale.effectiveAirI0;
        geom.darkFlat.perViewAirDriftNorm = false;
    }
    outInfo->framePaths = std::move(frames);
    outInfo->detectedGeometry = geom;
    outInfo->metadataSourceSummary = QStringLiteral("scan_session.json (%1 · %2/%3)")
                                         .arg(h.scanKind)
                                         .arg(wm.committedContiguousCount)
                                         .arg(h.plannedProjectionCount);

    AcquisitionGeometrySummary acq;
    acq.present = true;
    acq.valid = true;
    acq.detector = h.detector;
    acq.centerSource = h.detector.principalPointDerivedFromRawSize
                           ? CorCenterSource::AcquisitionGeometryRawMidpoint
                           : CorCenterSource::AcquisitionGeometryCalibrated;
    acq.resolvedUCorPx = h.detector.effectiveCenterColPx();
    acq.resolvedVCenterPx = h.detector.principalPointOutputY;
    acq.sourceSummary = formatAcquisitionDirectCenterNote(h.detector, acq.resolvedUCorPx, acq.resolvedVCenterPx);
    outInfo->acquisitionGeometry = std::move(acq);

    const double mag = std::max(1e-6, geom.magnification());
    const double halfXY = 0.45 * static_cast<double>(geom.detCols) * geom.pixelWidthMm / mag;
    const double isoZ = geom.pixelHeightMm / mag;
    const double zBotIso = (-0.5 - geom.vCenterPx) * isoZ;
    const double zTopIso = (static_cast<double>(std::max(1, geom.detRows)) - 0.5 - geom.vCenterPx) * isoZ;
    const double zInset = 0.05 * (zTopIso - zBotIso);
    outInfo->suggestedRoi = {-halfXY, halfXY, -halfXY, halfXY, zBotIso + zInset, zTopIso - zInset};
    if (geom.modality == ReconModality::Helical && h.helical.enabled) {
        double hzMin = 0.0, hzMax = 0.0;
        h.helical.plannedObjectZBounds(h.plannedProjectionCount, geom.projsPerTurn, &hzMin, &hzMax);
        outInfo->suggestedRoi.zMinMm = hzMin;
        outInfo->suggestedRoi.zMaxMm = hzMax;
    }
    return true;
}

bool resolveAcquisitionDirectCenter(const AcquisitionGeometrySummary &acq,
                                    const ReconGeometry &geom,
                                    double *outUCorPx,
                                    double *outVCenterPx,
                                    CorCenterSource *outSource,
                                    QString *outSummaryNote,
                                    QString *outError) {
    if (!acq.present) {
        if (outError) {
            *outError = QStringLiteral(
                "AcquisitionGeometryDirect mode requires acquisition detector geometry (rawWidth/rawHeight + ROI) "
                "in scan_session.json or geometry.json; refusing to fall back to cropped image midpoint");
        }
        return false;
    }
    if (!acq.valid) {
        if (outError) {
            *outError = acq.errorText.isEmpty()
                            ? QStringLiteral("Invalid acquisition detector geometry (illegal ROI or principal point conflict)")
                            : acq.errorText;
        }
        return false;
    }
    DetectorModeDescriptor det = acq.detector;
    QString valErr;
    if (!det.resolveAndValidatePrincipalPoint(PrincipalPointResolutionMode::AllowRawSizeMidpointFallback, &valErr)) {
        if (outError) *outError = valErr;
        return false;
    }
    if (det.roiW != geom.detCols || det.roiH != geom.detRows) {
        if (outError) {
            *outError = QStringLiteral("Acquisition ROI dimensions (%1x%2) do not match projection dimensions (%3x%4)")
                            .arg(det.roiW).arg(det.roiH).arg(geom.detCols).arg(geom.detRows);
        }
        return false;
    }
    const double uCor = det.effectiveCenterColPx();
    const double vOut = det.principalPointOutputY;
    // DetectorImageMap already applies detector flipY to output image coordinates.
    // Only invert vertically if the downstream offline loader applies verticalFlip=true on stored rows.
    const double vCor = geom.verticalFlip
                            ? (static_cast<double>(std::max(1, det.roiH) - 1) - vOut)
                            : vOut;
    if (outUCorPx) *outUCorPx = uCor;
    if (outVCenterPx) *outVCenterPx = vCor;
    if (outSource) {
        *outSource = det.principalPointDerivedFromRawSize
                         ? CorCenterSource::AcquisitionGeometryRawMidpoint
                         : CorCenterSource::AcquisitionGeometryCalibrated;
    }
    if (outSummaryNote) *outSummaryNote = formatAcquisitionDirectCenterNote(det, uCor, vCor);
    return true;
}

bool configureSessionInitialCorState(const ReconSessionHeader &header,
                                     const IncrementalSessionOptions &options,
                                     CorTaskRecord *corRecord,
                                     double *outUCorPx,
                                     double *outVCenterPx,
                                     QString *outError) {
    if (!corRecord) return false;
    *corRecord = {};

    if (options.centerPolicy == ReconCenterPolicy::AcquisitionGeometryDirect) {
        if (!header.detector.hasAcquisitionGeometry) {
            if (outError) {
                *outError = QStringLiteral(
                    "AcquisitionGeometryDirect mode requires acquisition detector geometry (rawWidth/rawHeight + ROI); "
                    "refusing to fall back to cropped image midpoint");
            }
            return false;
        }
        DetectorModeDescriptor det = header.detector;
        if (!det.resolveAndValidatePrincipalPoint(PrincipalPointResolutionMode::AllowRawSizeMidpointFallback, outError)) {
            return false;
        }
        const double uCor = det.effectiveCenterColPx();
        const double vCor = det.principalPointOutputY;
        if (outUCorPx) *outUCorPx = uCor;
        if (outVCenterPx) *outVCenterPx = vCor;
        corRecord->status = CorSolveStatus::NotRequired;
        corRecord->centerSource = det.principalPointDerivedFromRawSize
                                      ? CorCenterSource::AcquisitionGeometryRawMidpoint
                                      : CorCenterSource::AcquisitionGeometryCalibrated;
        corRecord->solvedCorResidualPx = det.corResidualPx;
        corRecord->autoCorSearchInvocationCount = 0;
        corRecord->vCenterSearchInvocationCount = 0;
        corRecord->note = formatAcquisitionDirectCenterNote(det, uCor, vCor);
        return true;
    }

    if (options.centerPolicy == ReconCenterPolicy::ManualFixed ||
        header.detector.corInitMode == CorInitMode::LockedManual) {
        const bool isManualFixed = (options.centerPolicy == ReconCenterPolicy::ManualFixed);
        const double useU = (isManualFixed && options.hasManualUCorOverride &&
                             std::isfinite(options.manualUCorOverridePx))
                                ? options.manualUCorOverridePx
                                : header.detector.effectiveCenterColPx();
        const double useV = (isManualFixed && options.hasManualVCenterOverride &&
                             std::isfinite(options.manualVCenterOverridePx))
                                ? options.manualVCenterOverridePx
                                : header.detector.principalPointOutputY;
        if (outUCorPx) *outUCorPx = useU;
        if (outVCenterPx) *outVCenterPx = useV;
        corRecord->status = CorSolveStatus::NotRequired;
        corRecord->centerSource = CorCenterSource::LockedManual;
        corRecord->solvedCorResidualPx = useU - header.detector.principalPointOutputX;
        return true;
    }

    double seedResPx = 0.0;
    VerifiedHistoricalCorRecord matchedRec;
    QString seedReason;
    if (matchVerifiedHistoricalCor(header, options.historicalCorRecords, &seedResPx, &matchedRec, &seedReason)) {
        corRecord->centerSource = CorCenterSource::HistoricalVerifiedSeed;
        corRecord->provisionalCorResidualPx = seedResPx;
        corRecord->matchedHistoryRunId = matchedRec.sourceRunId;
        corRecord->note = seedReason;
    } else {
        corRecord->centerSource = CorCenterSource::NominalGeometrySeed;
        corRecord->provisionalCorResidualPx = 0.0;
        corRecord->note = seedReason;
    }
    if (outUCorPx) *outUCorPx = header.detector.principalPointOutputX + corRecord->provisionalCorResidualPx;
    if (outVCenterPx) *outVCenterPx = header.detector.principalPointOutputY;
    corRecord->status = CorSolveStatus::WaitingForCoverage;
    corRecord->solvedCorResidualPx = 0.0;
    return true;
}

} // namespace ct::recon
