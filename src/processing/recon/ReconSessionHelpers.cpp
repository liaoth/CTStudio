#include "processing/recon/ReconSessionTypes.h"
#include "processing/recon/ReconSessionCheckpoint.h"
#include "processing/helical/HelicalDatasetIO.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ct::recon {
namespace {

constexpr double kPi = 3.14159265358979323846;

QString filterKernelToString(FdkFilterKernel k) {
    switch (k) {
    case FdkFilterKernel::SheppLogan: return QStringLiteral("SheppLogan");
    case FdkFilterKernel::Cosine: return QStringLiteral("Cosine");
    case FdkFilterKernel::Hamming: return QStringLiteral("Hamming");
    case FdkFilterKernel::Hann: return QStringLiteral("Hann");
    case FdkFilterKernel::RamLak:
    default: return QStringLiteral("RamLak");
    }
}

QString ringMethodToString(RingRemovalMethod m) {
    switch (m) {
    case RingRemovalMethod::ProjectionStripeMedian: return QStringLiteral("ProjectionStripeMedian");
    case RingRemovalMethod::LeapFastRing: return QStringLiteral("LeapFastRing");
    case RingRemovalMethod::VoMultiScaleReserved: return QStringLiteral("VoMultiScaleReserved");
    case RingRemovalMethod::None:
    default: return QStringLiteral("None");
    }
}

QString bhcMethodToString(BeamHardeningMethod m) {
    switch (m) {
    case BeamHardeningMethod::SingleMaterialPoly: return QStringLiteral("SingleMaterialPoly");
    case BeamHardeningMethod::LeapBHC: return QStringLiteral("LeapBHC");
    case BeamHardeningMethod::DualMaterialIterative: return QStringLiteral("DualMaterialIterative");
    case BeamHardeningMethod::None:
    default: return QStringLiteral("None");
    }
}

QString marMethodToString(MetalArtifactMethod m) {
    switch (m) {
    case MetalArtifactMethod::FsMar: return QStringLiteral("FsMar");
    case MetalArtifactMethod::Nmar: return QStringLiteral("Nmar");
    case MetalArtifactMethod::None:
    default: return QStringLiteral("None");
    }
}

bool isIntegerPixelType(const QString &pixelType) {
    const QString low = pixelType.trimmed().toLower();
    return low == QStringLiteral("uint16") || low == QStringLiteral("u16") ||
           low == QStringLiteral("int16") || low == QStringLiteral("i16") ||
           low == QStringLiteral("uint32") || low == QStringLiteral("u32");
}

} // namespace

QString corInitModeToString(CorInitMode m) {
    return (m == CorInitMode::PendingAuto) ? QStringLiteral("PendingAuto") : QStringLiteral("LockedManual");
}

CorInitMode corInitModeFromString(const QString &s) {
    return (s.trimmed().compare(QStringLiteral("PendingAuto"), Qt::CaseInsensitive) == 0)
               ? CorInitMode::PendingAuto
               : CorInitMode::LockedManual;
}

QString corSolveStatusToString(CorSolveStatus s) {
    switch (s) {
    case CorSolveStatus::WaitingForCoverage: return QStringLiteral("WaitingForCoverage");
    case CorSolveStatus::SolvedLocked: return QStringLiteral("SolvedLocked");
    case CorSolveStatus::FailedLowConfidence: return QStringLiteral("FailedLowConfidence");
    case CorSolveStatus::NotRequired:
    default: return QStringLiteral("NotRequired");
    }
}

QString corCenterSourceToString(CorCenterSource s) {
    switch (s) {
    case CorCenterSource::HistoricalVerifiedSeed: return QStringLiteral("HistoricalVerifiedSeed");
    case CorCenterSource::NominalGeometrySeed: return QStringLiteral("NominalGeometrySeed");
    case CorCenterSource::CurrentScanAutoConfirmed: return QStringLiteral("CurrentScanAutoConfirmed");
    case CorCenterSource::LockedManual:
    default: return QStringLiteral("LockedManual");
    }
}

QString sessionExecutionPhaseToString(SessionExecutionPhase p) {
    switch (p) {
    case SessionExecutionPhase::AutoCorProbe: return QStringLiteral("AutoCorProbe");
    case SessionExecutionPhase::IncrementalBatch: return QStringLiteral("IncrementalBatch");
    case SessionExecutionPhase::HelicalSlab: return QStringLiteral("HelicalSlab");
    case SessionExecutionPhase::Stage2SlabRar: return QStringLiteral("Stage2SlabRar");
    case SessionExecutionPhase::Stage2VolumetricMarBhc: return QStringLiteral("Stage2VolumetricMarBhc");
    case SessionExecutionPhase::FinalExport: return QStringLiteral("FinalExport");
    case SessionExecutionPhase::Completed: return QStringLiteral("Completed");
    case SessionExecutionPhase::Idle:
    default: return QStringLiteral("Idle");
    }
}

QString resumeGranularityToString(ResumeGranularity g) {
    switch (g) {
    case ResumeGranularity::InPlaceViewBatch: return QStringLiteral("InPlaceViewBatch");
    case ResumeGranularity::InPlaceSlabBoundary: return QStringLiteral("InPlaceSlabBoundary");
    case ResumeGranularity::StageRestart: return QStringLiteral("StageRestart");
    case ResumeGranularity::FromStart:
    default: return QStringLiteral("FromStart");
    }
}

bool matchVerifiedHistoricalCor(const ReconSessionHeader &header,
                                const std::vector<VerifiedHistoricalCorRecord> &history,
                                double *outProvisionalResidualPx,
                                VerifiedHistoricalCorRecord *outMatched,
                                QString *outReason) {
    if (outProvisionalResidualPx) *outProvisionalResidualPx = 0.0;
    if (!header.valid || header.detector.pixelWidthMm <= 1e-9 || history.empty()) {
        if (outReason) *outReason = QStringLiteral("No verified historical COR records available; using nominal geometry");
        return false;
    }

    auto nearRel = [](double a, double b, double relTol) {
        return std::abs(a - b) <= std::max(1e-4, relTol * std::max(std::abs(a), std::abs(b)));
    };

    // Search newest-first (back to front) for exact calibration, detector mode, orientation & geometry match.
    // Intentionally ignores roiX/roiY/roiW/roiH because residual is stored in physical mm relative to
    // optical principal point and recomputed against current header.detector.principalPointOutputX!
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
        const VerifiedHistoricalCorRecord &rec = *it;
        if (!rec.valid || !std::isfinite(rec.verifiedCorResidualMm)) continue;
        if (rec.geomCalibVersion.isEmpty() || rec.geomCalibVersion != header.geomCalibVersion) continue;
        if (rec.modality != header.modality) continue;
        if (!rec.detectorModel.isEmpty() && !header.detector.model.isEmpty() &&
            rec.detectorModel != header.detector.model) continue;
        if (rec.detectorModeId != header.detector.modeId) continue;
        if (rec.binX != header.detector.binX || rec.binY != header.detector.binY) continue;
        if (!nearRel(rec.pixelWidthMm, header.detector.pixelWidthMm, 1e-3) ||
            !nearRel(rec.pixelHeightMm, header.detector.pixelHeightMm, 1e-3)) continue;
        if (rec.clockwiseDegrees != header.detector.clockwiseDegrees ||
            rec.flipX != header.detector.flipX || rec.flipY != header.detector.flipY) continue;
        if (!nearRel(rec.sodMm, header.sodMm, 5e-3) || !nearRel(rec.sddMm, header.sddMm, 5e-3)) continue;
        if (rec.rotationDir != header.rotationDir) continue;
        if (rec.txEnabled != header.txOffset.enabled) continue;
        if (rec.txEnabled) {
            if (rec.txSignToDetectorU != header.txOffset.txSignToDetectorU) continue;
            if (std::abs(rec.txCenterMm - header.txOffset.txCenterMm) > 0.05 ||
                std::abs(rec.txActualMm - header.txOffset.txActualMm) > 0.25) continue;
        }

        const double residualPx = rec.verifiedCorResidualMm / header.detector.pixelWidthMm;
        if (outProvisionalResidualPx) *outProvisionalResidualPx = residualPx;
        if (outMatched) *outMatched = rec;
        if (outReason) {
            *outReason = QStringLiteral("Matched verified historical COR from run '%1' (residual=%2 mm -> %3 px; ROI crop recomputed from %4 -> %5)")
                             .arg(rec.sourceRunId)
                             .arg(rec.verifiedCorResidualMm, 0, 'f', 4)
                             .arg(residualPx, 0, 'f', 3)
                             .arg(rec.sourceRoiX)
                             .arg(header.detector.roiX);
        }
        return true;
    }

    if (outReason) *outReason = QStringLiteral("No historical COR matched calibration/mode/geometry; using nominal geometry");
    return false;
}

VerifiedHistoricalCorRecord makeVerifiedHistoricalCorRecord(const ReconSessionHeader &header,
                                                            const CorTaskRecord &corRecord,
                                                            bool sessionPublishable) {
    VerifiedHistoricalCorRecord rec;
    if (!header.valid || !sessionPublishable || corRecord.status != CorSolveStatus::SolvedLocked ||
        corRecord.centerSource != CorCenterSource::CurrentScanAutoConfirmed) {
        return rec;
    }
    rec.valid = true;
    rec.sourceRunId = header.runId;
    rec.geomCalibVersion = header.geomCalibVersion;
    rec.modality = header.modality;
    rec.detectorModel = header.detector.model;
    rec.detectorModeId = header.detector.modeId;
    rec.binX = header.detector.binX;
    rec.binY = header.detector.binY;
    rec.pixelWidthMm = header.detector.pixelWidthMm;
    rec.pixelHeightMm = header.detector.pixelHeightMm;
    rec.clockwiseDegrees = header.detector.clockwiseDegrees;
    rec.flipX = header.detector.flipX;
    rec.flipY = header.detector.flipY;
    rec.sodMm = header.sodMm;
    rec.sddMm = header.sddMm;
    rec.rotationDir = header.rotationDir;
    rec.txEnabled = header.txOffset.enabled;
    rec.txCenterMm = header.txOffset.txCenterMm;
    rec.txActualMm = header.txOffset.txActualMm;
    rec.txSignToDetectorU = header.txOffset.txSignToDetectorU;
    rec.sourceRoiX = header.detector.roiX;
    rec.verifiedCorResidualMm = corRecord.solvedCorResidualPx * header.detector.pixelWidthMm;
    rec.confidence = corRecord.confidence;
    return rec;
}

bool ReconSessionHeader::hasValidIntensityScale(QString *diagnosticReason) const {
    if (intensityDomain == IntensityDomain::LineIntegral) {
        return true;
    }
    if (intensityDomain == IntensityDomain::NormalizedTransmission) {
        if (isIntegerPixelType(pixelType)) {
            if (diagnosticReason) {
                *diagnosticReason = QStringLiteral("NormalizedTransmission requires floating-point pixelType, not integer %1")
                                        .arg(pixelType);
            }
            return false;
        }
        return true;
    }
    if (intensityDomain == IntensityDomain::CorrectedCounts ||
        (appliedCorrections.gainApplied && isIntegerPixelType(pixelType))) {
        const double scale = (calibrationScale.effectiveAirI0 > 0.0)
                                 ? calibrationScale.effectiveAirI0
                                 : darkFlat.fixedAirI0;
        if (scale <= 0.0 || !std::isfinite(scale)) {
            if (diagnosticReason) {
                *diagnosticReason = QStringLiteral(
                    "Waiting for calibrationScale.effectiveAirI0 (> 0): CorrectedCounts (%1) cannot guess I0 from pixel type or ROI")
                    .arg(pixelType);
            }
            return false;
        }
        return true;
    }
    // RawCounts: requires frozen flatPath or positive effectiveAirI0 / fixedAirI0
    if (!darkFlat.flatRelativePath.isEmpty() || calibrationScale.effectiveAirI0 > 0.0 || darkFlat.fixedAirI0 > 0.0) {
        return true;
    }
    if (diagnosticReason) {
        *diagnosticReason = QStringLiteral("Waiting for frozen flat field or effectiveAirI0 for RawCounts");
    }
    return false;
}

RoiValidReconCoverage computeRoiValidReconCoverage(const ReconSessionHeader &header) {
    RoiValidReconCoverage out;
    if (!header.valid || header.sodMm <= 0.0 || header.sddMm <= header.sodMm ||
        header.detector.roiW < 2 || header.detector.roiH < 2 ||
        header.detector.pixelWidthMm <= 0.0 || header.detector.pixelHeightMm <= 0.0) {
        out.warnings.push_back(QStringLiteral("Invalid session geometry or ROI dimensions"));
        return out;
    }

    const double sod = header.sodMm;
    const double sdd = header.sddMm;
    const double pw = header.detector.pixelWidthMm;
    const double ph = header.detector.pixelHeightMm;
    const double u0 = header.detector.effectiveCenterColPx();
    const double v0 = header.detector.principalPointOutputY;
    const double tau = header.txOffset.effectiveTauMm();

    auto colToSignedRayMm = [&](double c) {
        const double u = (c - u0) * pw / sdd;
        return (sod * u - tau) / std::sqrt(1.0 + u * u);
    };

    const double sMin = colToSignedRayMm(0.0);
    const double sMax = colToSignedRayMm(static_cast<double>(header.detector.roiW - 1));
    out.rotationAxisInsideRoi = (sMin < 0.0 && sMax > 0.0);

    const double absMin = std::abs(sMin);
    const double absMax = std::abs(sMax);
    const double mag = sod / sdd;
    if (out.rotationAxisInsideRoi) {
        out.xyValidRadiusMm = std::min(absMin, absMax);
        out.xyExtendedRadiusMm = std::max(absMin, absMax);
        out.txOverlapMm = 2.0 * out.xyValidRadiusMm;
        out.txOverlapPx = out.txOverlapMm / std::max(1e-9, pw * mag);
    } else {
        out.warnings.push_back(QStringLiteral("Rotation axis projects outside current projection ROI; central FOV is uncovered"));
    }

    if (header.txOffset.enabled && std::abs(tau) > 1e-4) {
        if (!out.rotationAxisInsideRoi) {
            out.warnings.push_back(QStringLiteral("TX-offset scan requires rotation axis projection inside ROI with positive overlap"));
        } else if (header.validationPolicy.minTxOverlapPx > 0.0 &&
                   out.txOverlapPx < header.validationPolicy.minTxOverlapPx) {
            out.warnings.push_back(QStringLiteral("TX overlap width (%1 px) is below configured minTxOverlapPx (%2 px)")
                                       .arg(out.txOverlapPx, 0, 'f', 1)
                                       .arg(header.validationPolicy.minTxOverlapPx, 0, 'f', 1));
        }
    }

    const double vMinMm = (0.0 - v0) * ph;
    const double vMaxMm = (static_cast<double>(header.detector.roiH - 1) - v0) * ph;
    if (header.modality == ReconModality::Helical && header.helical.enabled) {
        const double rFov = std::max(1e-3, out.xyValidRadiusMm);
        const double halfFan = std::asin(std::clamp(rFov / sod, 0.01, 0.92));
        const double pitch = std::abs(header.helical.plannedPitchMmPerTurn);
        const double dzPerFrame = pitch / static_cast<double>(std::max(1, header.projsPerTurn));
        const double totalTravel = dzPerFrame * static_cast<double>(std::max(0, header.plannedProjectionCount - 1));
        out.helicalLeadInMarginMm = (pitch / (2.0 * kPi)) * (0.5 * kPi + halfFan) + dzPerFrame;

        const double z0 = (header.helical.zReferenceConvention == ZReferenceConvention::FirstFrame)
                              ? 0.0
                              : (-0.5 * totalTravel);
        const double z1 = z0 + totalTravel;
        out.zValidMinMm = z0 + out.helicalLeadInMarginMm;
        out.zValidMaxMm = z1 - out.helicalLeadInMarginMm;
        if (out.zValidMaxMm <= out.zValidMinMm) {
            out.warnings.push_back(QStringLiteral("Helical scan travel is shorter than top/bottom Katsevich lead-in margins"));
        }

        // Tam-Danielsson detector height requirement at max horizontal ray uMax
        const double uMaxMm = std::max(std::abs((0.0 - u0) * pw),
                                       std::abs((static_cast<double>(header.detector.roiW - 1) - u0) * pw));
        const double tdHalfHeightMm =
            (pitch / (2.0 * kPi * sod * sdd)) * (sdd * sdd + uMaxMm * uMaxMm) * (0.5 * kPi + halfFan);
        const double availTopMm = std::max(0.0, vMaxMm);
        const double availBotMm = std::max(0.0, -vMinMm);
        const double shortMm = std::max(0.0, tdHalfHeightMm - availTopMm) + std::max(0.0, tdHalfHeightMm - availBotMm);
        if (shortMm > 1e-3) {
            out.tamDanielssonTruncated = true;
            out.tamDanielssonMissingRows = static_cast<int>(std::ceil(shortMm / ph));
            out.warnings.push_back(QStringLiteral("Projection ROI height truncates Tam-Danielsson window by ~%1 rows")
                                       .arg(out.tamDanielssonMissingRows));
        }
    } else {
        // Circular / TX-offset CBCT axial coverage (inner cone-valid bounds at edge of valid radius)
        const double rUse = (header.txOffset.enabled && std::abs(tau) > 1e-4)
                                ? out.xyExtendedRadiusMm
                                : out.xyValidRadiusMm;
        const double innerScale = std::max(0.0, (sod - rUse) / sdd);
        out.zValidMinMm = vMinMm * innerScale;
        out.zValidMaxMm = vMaxMm * innerScale;
    }

    out.valid = out.rotationAxisInsideRoi && (out.zValidMaxMm > out.zValidMinMm);
    return out;
}

bool evaluateOfficialPublishCoverage(const ReconSessionHeader &baseHeader, double lockedUCorPx,
                                     const ReconRoiBox &currentRoi, RoiValidReconCoverage *outCoverage,
                                     QString *outBlockReason) {
    ReconSessionHeader evalHeader = baseHeader;
    if (std::isfinite(lockedUCorPx)) evalHeader.detector.corResidualPx = lockedUCorPx - evalHeader.detector.principalPointOutputX;
    const RoiValidReconCoverage cov = computeRoiValidReconCoverage(evalHeader);
    if (outCoverage) *outCoverage = cov;
    if (currentRoi.widthMm() <= 0.0 || currentRoi.heightMm() <= 0.0 || currentRoi.depthMm() <= 0.0) {
        if (outBlockReason) *outBlockReason = QStringLiteral("Invalid non-positive reconstruction ROI dimensions");
        return false;
    }
    if (!cov.rotationAxisInsideRoi || !cov.valid || cov.txOverlapPx <= 0.0 || cov.xyValidRadiusMm <= 0.0) {
        if (outBlockReason) *outBlockReason = cov.warnings.isEmpty() ? QStringLiteral("Rotation axis outside projection ROI or zero valid overlap") : cov.warnings.join(QStringLiteral("; "));
        return false;
    }
    const double tau = evalHeader.txOffset.effectiveTauMm();
    if (evalHeader.txOffset.enabled && std::abs(tau) > 1e-4 && evalHeader.validationPolicy.minTxOverlapPx > 0.0 &&
        cov.txOverlapPx < evalHeader.validationPolicy.minTxOverlapPx) {
        if (outBlockReason) {
            *outBlockReason = QStringLiteral("TX overlap width (%1 px) is below configured minTxOverlapPx (%2 px)")
                                  .arg(cov.txOverlapPx, 0, 'f', 3).arg(evalHeader.validationPolicy.minTxOverlapPx, 0, 'f', 3);
        }
        return false;
    }
    return true;
}

QJsonObject buildReconRecipePatchJson(const ReconRecipePatch &patch) {
    QJsonObject changed;
    changed.insert(QStringLiteral("filterKernel"), filterKernelToString(patch.filterKernel));

    QJsonObject rar;
    rar.insert(QStringLiteral("enabled"), patch.artifacts.ring.enabled);
    rar.insert(QStringLiteral("method"), ringMethodToString(patch.artifacts.ring.method));
    rar.insert(QStringLiteral("strength"), patch.artifacts.ring.strength);
    rar.insert(QStringLiteral("radiusPx"), patch.artifacts.ring.radiusPx);
    changed.insert(QStringLiteral("ringRemoval"), rar);

    QJsonObject bhc;
    bhc.insert(QStringLiteral("enabled"), patch.artifacts.bhc.enabled);
    bhc.insert(QStringLiteral("method"), bhcMethodToString(patch.artifacts.bhc.method));
    bhc.insert(QStringLiteral("strengthPct"), patch.artifacts.bhc.strengthPct);
    bhc.insert(QStringLiteral("polyCoeffs"),
               QJsonArray{patch.artifacts.bhc.polyCoeffs[0],
                          patch.artifacts.bhc.polyCoeffs[1],
                          patch.artifacts.bhc.polyCoeffs[2]});
    bhc.insert(QStringLiteral("dualAutoThreshold"), patch.artifacts.bhc.dualAutoThreshold);
    bhc.insert(QStringLiteral("dualHighDensityThreshold"), patch.artifacts.bhc.dualHighDensityThreshold);
    bhc.insert(QStringLiteral("dualIterations"), patch.artifacts.bhc.dualIterations);
    changed.insert(QStringLiteral("beamHardening"), bhc);

    QJsonObject mar;
    mar.insert(QStringLiteral("enabled"), patch.artifacts.mar.enabled);
    mar.insert(QStringLiteral("method"), marMethodToString(patch.artifacts.mar.method));
    mar.insert(QStringLiteral("autoThreshold"), patch.artifacts.mar.autoThreshold);
    mar.insert(QStringLiteral("metalThreshold"), patch.artifacts.mar.metalThreshold);
    mar.insert(QStringLiteral("strengthPct"), patch.artifacts.mar.strengthPct);
    mar.insert(QStringLiteral("dilationPx"), patch.artifacts.mar.dilationPx);
    changed.insert(QStringLiteral("metalArtifact"), mar);

    changed.insert(QStringLiteral("outputBitDepth"),
                   patch.outputBitDepth == OutputBitDepth::Float32 ? QStringLiteral("Float32") : QStringLiteral("UInt16"));
    changed.insert(QStringLiteral("autoWindowMapping"), patch.autoWindowMapping);
    if (!patch.autoWindowMapping) {
        changed.insert(QStringLiteral("manualWindowMin"), patch.manualWindowMin);
        changed.insert(QStringLiteral("manualWindowMax"), patch.manualWindowMax);
    }

    QJsonObject root;
    root.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-recipe-patch/v1"));
    root.insert(QStringLiteral("schemaVersion"), 1);
    root.insert(QStringLiteral("sourceRunId"), patch.sourceRunId);
    root.insert(QStringLiteral("scanRecipeId"), patch.scanRecipeId);
    root.insert(QStringLiteral("reconRecipeId"), patch.reconRecipeId);
    root.insert(QStringLiteral("baseReconRecipeVersion"), patch.baseReconRecipeVersion);
    root.insert(QStringLiteral("createdAtUtc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    root.insert(QStringLiteral("changedParams"), changed);
    root.insert(QStringLiteral("excludedImmutableScopes"),
                QJsonArray{QStringLiteral("acquisitionGeometry"),
                           QStringLiteral("scanProjectionRoi"),
                           QStringLiteral("txStagePosition"),
                           QStringLiteral("historicalRunSnapshots")});
    return root;
}

bool validateReconRecipePatchJson(const QJsonObject &obj, QString *error) {
    if (obj.value(QStringLiteral("schema")).toString() != QStringLiteral("ctstudio-recon-recipe-patch/v1") ||
        obj.value(QStringLiteral("schemaVersion")).toInt(0) != 1) {
        if (error) *error = QStringLiteral("Invalid recon recipe patch schema/version");
        return false;
    }
    if (obj.value(QStringLiteral("sourceRunId")).toString().trimmed().isEmpty() ||
        obj.value(QStringLiteral("reconRecipeId")).toString().trimmed().isEmpty()) {
        if (error) *error = QStringLiteral("Recon recipe patch missing sourceRunId or reconRecipeId");
        return false;
    }
    const QJsonObject changed = obj.value(QStringLiteral("changedParams")).toObject();
    static const QStringList forbiddenKeys = {
        QStringLiteral("sodMm"), QStringLiteral("sddMm"), QStringLiteral("roi"),
        QStringLiteral("txActualMm"), QStringLiteral("txCenterMm"),
        QStringLiteral("acquisitionGeometry"), QStringLiteral("scanProjectionRoi")};
    for (const QString &k : forbiddenKeys) {
        if (changed.contains(k)) {
            if (error) *error = QStringLiteral("Recon recipe patch must not overwrite immutable field '%1'").arg(k);
            return false;
        }
    }
    return true;
}

double computeScaleInvariantCorSharpness(const std::vector<float> &pixels,
                                         int nx,
                                         int ny,
                                         double xMinMm,
                                         double yMinMm,
                                         double voxelWidthMm,
                                         double safeRadiusMm,
                                         double *rawGradSqOut,
                                         double *rawTvOut) {
    if (rawGradSqOut) *rawGradSqOut = 0.0;
    if (rawTvOut) *rawTvOut = 0.0;
    if (nx < 6 || ny < 6 || static_cast<int>(pixels.size()) < nx * ny) return 0.0;

    const int marginX = std::max(2, nx / 10);
    const int marginY = std::max(2, ny / 10);
    const double safeR2 = (safeRadiusMm > 1.0) ? (safeRadiusMm * safeRadiusMm) : 1e18;
    double sumGradSq = 0.0;
    double sumTv = 0.0;
    std::size_t cnt = 0;
    for (int y = marginY; y < ny - marginY; ++y) {
        const double yMm = yMinMm + (static_cast<double>(y) + 0.5) * voxelWidthMm;
        const float *r0 = pixels.data() + static_cast<std::size_t>(y) * nx;
        const float *r1 = pixels.data() + static_cast<std::size_t>(y + 1) * nx;
        for (int x = marginX; x < nx - marginX; ++x) {
            const double xMm = xMinMm + (static_cast<double>(x) + 0.5) * voxelWidthMm;
            if (xMm * xMm + yMm * yMm > safeR2) continue;
            const double dx = static_cast<double>(r0[x + 1]) - static_cast<double>(r0[x]);
            const double dy = static_cast<double>(r1[x]) - static_cast<double>(r0[x]);
            const double g2 = dx * dx + dy * dy;
            sumGradSq += g2;
            sumTv += std::sqrt(g2 + 1e-12);
            ++cnt;
        }
    }
    const double denom = static_cast<double>(std::max(1, (nx - 2 * marginX) * (ny - 2 * marginY)));
    if (rawGradSqOut) *rawGradSqOut = (cnt > 8) ? (sumGradSq / denom) : 0.0;
    if (rawTvOut) *rawTvOut = (cnt > 8) ? (sumTv / denom) : 0.0;
    if (cnt <= 8 || sumTv <= 1e-12) return 0.0;
    return static_cast<double>(cnt) * sumGradSq / (sumTv * sumTv);
}

AngularCoverageReport evaluateMeasuredAngularCoverage(const std::vector<double> &anglesDeg,
                                                      RotationDirection expectedDir,
                                                      double plannedSpanDeg,
                                                      int plannedCount,
                                                      double configuredMaxGapDeg) {
    Q_UNUSED(expectedDir);
    AngularCoverageReport rep;
    const int n = static_cast<int>(anglesDeg.size());
    if (n < 2) {
        rep.diagnosticReason = QStringLiteral("Need at least 2 committed views to evaluate angular coverage");
        return rep;
    }

    const double expectedSign = (plannedSpanDeg < -1e-6) ? -1.0 : 1.0;
    const double nominalStep = std::abs(plannedSpanDeg) / static_cast<double>(std::max(1, plannedCount));
    rep.allowedGapDeg = (configuredMaxGapDeg > 0.0)
                            ? configuredMaxGapDeg
                            : std::max(3.5 * std::max(0.05, nominalStep), 12.0);

    for (int i = 1; i < n; ++i) {
        const double step = anglesDeg[static_cast<std::size_t>(i)] - anglesDeg[static_cast<std::size_t>(i - 1)];
        if (!std::isfinite(step)) {
            rep.hasDirectionViolation = true;
            rep.offendingViewIndex1Based = i + 1;
            rep.diagnosticReason = QStringLiteral("Non-finite angle at view #%1").arg(i + 1);
            return rep;
        }
        const double signedStep = expectedSign * step;
        if (std::abs(step) <= 1e-4) {
            rep.hasDuplicateOrStuckAngle = true;
            rep.offendingViewIndex1Based = i + 1;
            rep.diagnosticReason = QStringLiteral("Abnormal repeated/stuck angle at view #%1 (%2 deg)")
                                       .arg(i + 1)
                                       .arg(anglesDeg[static_cast<std::size_t>(i)], 0, 'f', 4);
            return rep;
        }
        if (signedStep < -1e-4) {
            rep.hasDirectionViolation = true;
            rep.offendingViewIndex1Based = i + 1;
            rep.diagnosticReason = QStringLiteral("Angle direction reversal at view #%1 (step=%2 deg)")
                                       .arg(i + 1)
                                       .arg(step, 0, 'f', 3);
            return rep;
        }
        rep.maxObservedGapDeg = std::max(rep.maxObservedGapDeg, signedStep);
        if (signedStep > rep.allowedGapDeg + 1e-6) {
            rep.hasInteriorGap = true;
            rep.offendingViewIndex1Based = i + 1;
            rep.diagnosticReason = QStringLiteral("Interior angular gap of %1 deg at view #%2 exceeds allowed %3 deg")
                                       .arg(signedStep, 0, 'f', 2)
                                       .arg(i + 1)
                                       .arg(rep.allowedGapDeg, 0, 'f', 2);
            return rep;
        }
    }

    rep.unwrappedSpanDeg = expectedSign * (anglesDeg.back() - anglesDeg.front());
    const double tailStep = expectedSign * (anglesDeg.back() - anglesDeg[static_cast<std::size_t>(n - 2)]);
    const double closingStep = std::min(tailStep, rep.allowedGapDeg);
    rep.effectiveSpanDeg = rep.unwrappedSpanDeg + closingStep;
    rep.validSequence = true;
    return rep;
}

bool verifyExportedSliceMatchesVolume(const QString &path,
                                      const float *expectedSlicePixels,
                                      int nx,
                                      int ny,
                                      float floatMin,
                                      float floatMax,
                                      OutputBitDepth bitDepth,
                                      QString *outError) {
    if (!expectedSlicePixels || nx <= 0 || ny <= 0) {
        if (outError) *outError = QStringLiteral("Invalid expected slice buffer");
        return false;
    }
    const auto hDepth = (bitDepth == OutputBitDepth::Float32)
                            ? helical::OutputBitDepth::Float32
                            : helical::OutputBitDepth::UInt16;
    if (!helical::validateExistingSliceTiff(path, nx, ny, hDepth)) {
        if (outError) *outError = QStringLiteral("Exported slice TIFF failed structural check: %1").arg(path);
        return false;
    }
    helical::DatasetScanInfo singleInfo;
    singleInfo.valid = true;
    singleInfo.framePaths = {path};
    singleInfo.format = (bitDepth == OutputBitDepth::Float32)
                            ? helical::ProjectionFormat::TiffFloat32
                            : helical::ProjectionFormat::TiffUInt16;
    helical::HelicalGeometryParams hp;
    hp.detCols = nx;
    hp.detRows = ny;
    hp.verticalFlip = false;
    std::vector<float> diskPixels;
    QString loadErr;
    if (!helical::loadProjectionFloat32(singleInfo, hp, 0, &diskPixels, &loadErr)) {
        if (outError) *outError = QStringLiteral("Failed reading exported slice TIFF %1: %2").arg(path, loadErr);
        return false;
    }
    const std::size_t n = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
    if (diskPixels.size() != n) {
        if (outError) *outError = QStringLiteral("Exported slice pixel count mismatch in %1").arg(path);
        return false;
    }
    if (bitDepth == OutputBitDepth::Float32) {
        for (std::size_t i = 0; i < n; ++i) {
            std::uint32_t a = 0, b = 0;
            std::memcpy(&a, &diskPixels[i], sizeof(a));
            std::memcpy(&b, &expectedSlicePixels[i], sizeof(b));
            if (a != b && !(std::isnan(diskPixels[i]) && std::isnan(expectedSlicePixels[i]))) {
                if (outError) {
                    *outError = QStringLiteral("Exported Float32 slice content mismatch at pixel %1 in %2")
                                    .arg(static_cast<qulonglong>(i))
                                    .arg(path);
                }
                return false;
            }
        }
        return true;
    }
    const float invSpan = (floatMax > floatMin) ? (65535.0f / (floatMax - floatMin)) : 1.0f;
    for (std::size_t i = 0; i < n; ++i) {
        const float scaled = (expectedSlicePixels[i] - floatMin) * invSpan;
        const float clamped = std::clamp(scaled, 0.0f, 65535.0f);
        const std::uint16_t expU16 = static_cast<std::uint16_t>(clamped + 0.5f);
        const std::uint16_t diskU16 = static_cast<std::uint16_t>(std::lround(diskPixels[i]));
        if (diskU16 != expU16) {
            if (outError) {
                *outError = QStringLiteral("Exported UInt16 slice content mismatch at pixel %1 (%2 != %3) in %4")
                                .arg(static_cast<qulonglong>(i))
                                .arg(diskU16)
                                .arg(expU16)
                                .arg(path);
            }
            return false;
        }
    }
    return true;
}

bool verifyExportedSliceFilesMatchVolume(const QString &outputDir,
                                         const QString &filePrefix,
                                         int expectedWidth,
                                         int expectedHeight,
                                         OutputBitDepth bitDepth,
                                         float floatMin,
                                         float floatMax,
                                         const std::vector<SessionExportSliceRef> &slabs,
                                         int sliceCount,
                                         int *outFirstInvalidSlice,
                                         QString *outError) {
    if (outFirstInvalidSlice) *outFirstInvalidSlice = -1;
    if (sliceCount < 0) {
        if (outError) *outError = QStringLiteral("Invalid negative exported slice count");
        return false;
    }
    if (sliceCount == 0) return true;
    const std::size_t sliceN = static_cast<std::size_t>(expectedWidth) * static_cast<std::size_t>(expectedHeight);
    for (const auto &sp : slabs) {
        if (!sp.volume || sp.zCount <= 0 || sp.volume->size() < static_cast<std::size_t>(sp.zCount) * sliceN) {
            if (outFirstInvalidSlice) *outFirstInvalidSlice = sp.zStart;
            if (outError) *outError = QStringLiteral("Missing verified slab buffer while checking exported slices");
            return false;
        }
        for (int lz = 0; lz < sp.zCount; ++lz) {
            const int iz = sp.zStart + lz;
            if (iz >= sliceCount) return true;
            const float *slicePtr = sp.volume->data() + static_cast<std::size_t>(lz) * sliceN;
            const QString path = sessionSliceTiffPath(outputDir, filePrefix, iz);
            QString sErr;
            if (!verifyExportedSliceMatchesVolume(path, slicePtr, expectedWidth, expectedHeight,
                                                  floatMin, floatMax, bitDepth, &sErr)) {
                if (outFirstInvalidSlice) *outFirstInvalidSlice = iz;
                if (outError) *outError = QStringLiteral("Slice #%1 verification failed: %2").arg(iz).arg(sErr);
                return false;
            }
        }
    }
    return true;
}

SessionExportOutcome exportAndVerifySessionSlices(
    const QString &outputDir,
    const ReconExportOptions &exportOpts,
    int nx,
    int ny,
    int totalNz,
    double voxelSizeMm,
    const std::vector<SessionExportSliceRef> &slabs,
    int *ioExportedSliceCount,
    float *ioExportFloatMin,
    float *ioExportFloatMax,
    const std::atomic<bool> *pauseRequested,
    const std::function<bool(int exportedSoFar, QString *outErr)> &onPauseAtSlice,
    QString *outError) {
    if (!ioExportedSliceCount || !ioExportFloatMin || !ioExportFloatMax || nx <= 0 || ny <= 0 || totalNz <= 0) {
        if (outError) *outError = QStringLiteral("Invalid export slice parameters");
        return SessionExportOutcome::Failed;
    }
    const std::size_t sliceN = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
    int coveredZ = 0;
    for (const auto &sp : slabs) {
        if (!sp.volume || sp.zCount <= 0 || sp.zStart != coveredZ ||
            sp.volume->size() < static_cast<std::size_t>(sp.zCount) * sliceN) {
            if (outError) *outError = QStringLiteral("Export slab buffer layout is incomplete or uninitialized");
            return SessionExportOutcome::Failed;
        }
        coveredZ += sp.zCount;
    }
    if (coveredZ != totalNz) {
        if (outError) *outError = QStringLiteral("Export slab coverage (%1) does not match totalNz (%2)").arg(coveredZ).arg(totalNz);
        return SessionExportOutcome::Failed;
    }

    QDir().mkpath(outputDir);

    int exportedCount = std::clamp(*ioExportedSliceCount, 0, totalNz);
    if (exportedCount == 0 || !std::isfinite(*ioExportFloatMin) || !std::isfinite(*ioExportFloatMax) ||
        *ioExportFloatMax <= *ioExportFloatMin + 1e-9f) {
        float fMin = 0.0f, fMax = 1.0f;
        bool hasVal = false;
        for (const auto &sp : slabs) {
            for (float v : *sp.volume) {
                if (!std::isfinite(v)) continue;
                if (!hasVal) { fMin = fMax = v; hasVal = true; }
                else { fMin = std::min(fMin, v); fMax = std::max(fMax, v); }
            }
        }
        if (!hasVal || fMax <= fMin + 1e-9f) { fMin = 0.0f; fMax = 1.0f; }
        *ioExportFloatMin = fMin;
        *ioExportFloatMax = fMax;
        exportedCount = 0;
        *ioExportedSliceCount = 0;
    }
    const float fMin = *ioExportFloatMin;
    const float fMax = *ioExportFloatMax;

    // Never trust persisted exportedSliceCount or TIFF structure alone: verify exact per-slice pixel content
    // against this task's verified volume slabs + [fMin, fMax] + bitDepth before skipping!
    if (exportedCount > 0) {
        int firstBad = -1;
        if (!verifyExportedSliceFilesMatchVolume(outputDir, exportOpts.filePrefix, nx, ny, exportOpts.bitDepth,
                                                 fMin, fMax, slabs, exportedCount, &firstBad, nullptr)) {
            exportedCount = std::max(0, firstBad);
            *ioExportedSliceCount = exportedCount;
        }
    }

    for (const auto &sp : slabs) {
        for (int lz = 0; lz < sp.zCount; ++lz) {
            const int iz = sp.zStart + lz;
            if (iz < exportedCount) continue;
            if (pauseRequested && pauseRequested->load(std::memory_order_acquire)) {
                *ioExportedSliceCount = exportedCount;
                if (onPauseAtSlice && !onPauseAtSlice(exportedCount, outError)) {
                    return SessionExportOutcome::Failed;
                }
                return SessionExportOutcome::Paused;
            }
            const float *slicePtr = sp.volume->data() + static_cast<std::size_t>(lz) * sliceN;
            const QString path = sessionSliceTiffPath(outputDir, exportOpts.filePrefix, iz);
            QString wErr;
            const bool ok = (exportOpts.bitDepth == OutputBitDepth::Float32)
                                ? helical::saveSliceTiffFloat32(path, slicePtr, nx, ny, voxelSizeMm, &wErr)
                                : helical::saveSliceTiffUInt16(path, slicePtr, nx, ny, fMin, fMax, voxelSizeMm, &wErr);
            if (!ok) {
                if (outError) *outError = wErr;
                return SessionExportOutcome::Failed;
            }
            exportedCount = iz + 1;
            *ioExportedSliceCount = exportedCount;
        }
    }

    // Mandatory pre-publish per-slice content verification across ALL [0, totalNz) slices!
    int firstBad = -1;
    QString verifyErr;
    if (!verifyExportedSliceFilesMatchVolume(outputDir, exportOpts.filePrefix, nx, ny, exportOpts.bitDepth,
                                             fMin, fMax, slabs, totalNz, &firstBad, &verifyErr)) {
        if (outError) {
            *outError = QStringLiteral("Pre-publish exported slice content verification failed: %1").arg(verifyErr);
        }
        return SessionExportOutcome::Failed;
    }
    if (*ioExportedSliceCount != totalNz) {
        if (outError) {
            *outError = QStringLiteral("Exported slice count mismatch (%1 != %2)")
                            .arg(*ioExportedSliceCount)
                            .arg(totalNz);
        }
        return SessionExportOutcome::Failed;
    }
    return SessionExportOutcome::Completed;
}

} // namespace ct::recon
