#include "processing/helical/HelicalDatasetIO.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconSessionCheckpoint.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ct::recon {
namespace {

void hashStr(QCryptographicHash &h, const QString &s) {
    const QByteArray utf = s.toUtf8();
    const std::uint32_t len = static_cast<std::uint32_t>(utf.size());
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&len), sizeof(len)));
    if (!utf.isEmpty()) h.addData(utf);
}

void hashI64(QCryptographicHash &h, qint64 v) {
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v)));
}

void hashF64Bits(QCryptographicHash &h, double v) {
    if (v == 0.0) v = 0.0;
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&bits), sizeof(bits)));
}

QString computeFieldDigest(const std::vector<float> &field) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    const std::uint64_t count = static_cast<std::uint64_t>(field.size());
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&count), sizeof(count)));
    for (float raw : field) {
        float v = std::isfinite(raw) ? raw : 0.0f;
        if (v == 0.0f) v = 0.0f;
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v)));
    }
    return QString::fromLatin1(h.result().toHex());
}

QString computeAnglesDigest(const std::vector<double> &angles) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    const std::uint64_t count = static_cast<std::uint64_t>(angles.size());
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&count), sizeof(count)));
    for (double a : angles) {
        const qint64 scaled = static_cast<qint64>(std::llround(a * 1e6));
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&scaled), sizeof(scaled)));
    }
    return QString::fromLatin1(h.result().toHex());
}

QString modalityName(ReconModality m) {
    switch (m) {
        case ReconModality::ConeBeam: return QStringLiteral("ConeBeam");
        case ReconModality::Helical: return QStringLiteral("Helical");
        case ReconModality::FanBeam: return QStringLiteral("FanBeam");
        case ReconModality::Laminography: return QStringLiteral("Laminography");
    }
    return QStringLiteral("Unknown");
}

} // namespace

QString computeOrderedProjectionContentDigest(const ReconDatasetInfo &info, const ReconGeometry &geom,
                                              bool *outAllReadable,
                                              std::vector<helical::CommittedSliceRecord> *outFrameRecords) {
    const bool isSinogram2D = (geom.modality == ReconModality::FanBeam &&
                               geom.fanInputLayout == FanInputLayout::SingleSinogram2D);
    const int nFiles = isSinogram2D
                           ? static_cast<int>(info.framePaths.size())
                           : std::min<int>(std::max(0, geom.totalFrames > 0 ? geom.totalFrames : static_cast<int>(info.framePaths.size())),
                                           static_cast<int>(info.framePaths.size()));
    bool allOk = (nFiles > 0);
    if (outFrameRecords) outFrameRecords->assign(static_cast<std::size_t>(nFiles), helical::CommittedSliceRecord{});
    QCryptographicHash h(QCryptographicHash::Sha256);
    hashStr(h, QStringLiteral("CTStudioOrderedProjectionContentV1"));
    hashI64(h, nFiles);
    for (int i = 0; i < nFiles; ++i) {
        const QString &path = info.framePaths[i];
        hashI64(h, i);
        hashStr(h, QFileInfo(path).fileName());
        helical::CommittedSliceRecord rec;
        if (helical::computeSliceFileRecord(path, &rec)) {
            hashI64(h, 1);
            hashI64(h, rec.byteSize);
            hashStr(h, rec.sha256);
            if (outFrameRecords) (*outFrameRecords)[static_cast<std::size_t>(i)] = std::move(rec);
        } else {
            allOk = false;
            hashI64(h, 0);
            hashStr(h, path);
        }
        const bool hasMap = (static_cast<std::size_t>(i) < info.frameMappings.size());
        hashI64(h, (hasMap && info.frameMappings[static_cast<std::size_t>(i)].mapped) ? 1 : 0);
        if (hasMap && info.frameMappings[static_cast<std::size_t>(i)].mapped) {
            hashF64Bits(h, info.frameMappings[static_cast<std::size_t>(i)].slope);
            hashF64Bits(h, info.frameMappings[static_cast<std::size_t>(i)].intercept);
        }
    }
    if (outAllReadable) *outAllReadable = allOk;
    return allOk ? QString::fromLatin1(h.result().toHex()) : QString();
}

QString computeUnifiedReconJobSignatureFromDigest(const ReconDatasetInfo &info, const ReconGeometry &geom,
                                                  const ReconRoiBox &roi, const std::vector<float> &darkField,
                                                  const std::vector<float> &airField, const ReconExportOptions &exportOpts,
                                                  const QString &resolvedBackendName, bool allFramesReadable,
                                                  const QString &contentDigest) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    auto addStr = [&](const QString &s) {
        const QByteArray utf = s.toUtf8();
        const std::uint32_t len = static_cast<std::uint32_t>(utf.size());
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&len), sizeof(len)));
        h.addData(utf);
    };
    auto addDbl = [&](double v) {
        const qint64 scaled = static_cast<qint64>(std::llround(v * 1e6));
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&scaled), sizeof(scaled)));
    };
    auto addInt = [&](int v) {
        const qint32 iv = static_cast<qint32>(v);
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&iv), sizeof(iv)));
    };

    addStr(QStringLiteral("CTStudioUnifiedReconJobV5"));
    addInt(static_cast<int>(geom.modality));
    addStr(resolvedBackendName);
    addStr(QDir::cleanPath(info.directory));
    addInt(static_cast<int>(info.format));
    addInt(static_cast<int>(info.framePaths.size()));
    addInt(allFramesReadable ? 1 : 0);
    addStr(contentDigest);
    addInt(static_cast<int>(info.frameMappings.size()));
    for (const auto &fm : info.frameMappings) {
        addInt(fm.mapped ? 1 : 0);
        addDbl(fm.slope);
        addDbl(fm.intercept);
    }

    // Full geometry + angle table
    addInt(geom.detRows);
    addInt(geom.detCols);
    addDbl(geom.pixelWidthMm);
    addDbl(geom.pixelHeightMm);
    addDbl(geom.voxelWidthMm);
    addDbl(geom.voxelHeightMm);
    addDbl(geom.sodMm);
    addDbl(geom.sddMm);
    addInt(static_cast<int>(geom.centerPolicy));
    addDbl(geom.uCorPx);
    addDbl(geom.vCenterPx);
    addDbl(geom.detectorTiltDeg);
    addDbl(geom.detectorOffsetMm);
    addInt(geom.offsetScan ? 1 : 0);
    addInt(geom.txOffset.enabled ? 1 : 0);
    addDbl(geom.txOffset.txCenterMm);
    addDbl(geom.txOffset.txActualMm);
    addInt(geom.txOffset.txSignToDetectorU);
    addInt(geom.txOffset.txSignAppliedInOutputCoords ? 1 : 0);
    addInt(geom.txOffset.detectorFlipX ? 1 : 0);
    addInt(static_cast<int>(geom.shortScanMode));
    addInt(static_cast<int>(geom.filterKernel));
    addInt(static_cast<int>(geom.projectorModel));
    addInt(static_cast<int>(geom.rotationDir));
    addInt(geom.verticalFlip ? 1 : 0);
    addDbl(geom.startAngleDeg);
    addDbl(geom.angularSpanDeg);
    addStr(computeAnglesDigest(geom.effectiveAnglesDeg()));
    addDbl(geom.pitchMmPerTurn);
    addDbl(geom.turns);
    addInt(geom.projsPerTurn);
    addInt(geom.totalFrames);
    addInt(static_cast<int>(geom.helicalDir));
    addInt(geom.rebinRows);
    addDbl(geom.tdSmooth);
    addInt(geom.rawHeaderBytes);
    addInt(static_cast<int>(geom.rawPixelType));
    addInt(geom.rawBigEndian ? 1 : 0);
    addInt(geom.forceRawBinary ? 1 : 0);
    // Fan-Beam & CL parameters
    addInt(static_cast<int>(geom.fanDetectorType));
    addInt(static_cast<int>(geom.fanInputLayout));
    addInt(static_cast<int>(geom.clTrajectoryMode));
    addDbl(geom.clTiltAngleDeg);
    addInt(static_cast<int>(geom.clAlgorithm));
    addInt(geom.clIterations);
    addInt(geom.clSubsets);
    addDbl(geom.clTvStrength);
    addInt(static_cast<int>(geom.modularPoses.size()));
    for (const auto &mp : geom.modularPoses) {
        for (int k = 0; k < 3; ++k) {
            addDbl(mp.srcMm[k]);
            addDbl(mp.detCenterMm[k]);
            addDbl(mp.uVecMm[k]);
            addDbl(mp.vVecMm[k]);
        }
    }

    // Dark + Flat fields
    addInt(static_cast<int>(geom.darkFlat.darkMode));
    addStr(geom.darkFlat.darkExternalPath.trimmed());
    addDbl(geom.darkFlat.darkFixedValue);
    addStr(computeFieldDigest(darkField));
    addInt(static_cast<int>(geom.darkFlat.airMode));
    addInt(geom.darkFlat.airFrameStart);
    addInt(geom.darkFlat.airFrameEnd);
    addStr(geom.darkFlat.airExternalPath.trimmed());
    addDbl(geom.darkFlat.airFixedValue);
    addInt(geom.darkFlat.perViewAirDriftNorm ? 1 : 0);
    addInt(geom.darkFlat.airBorderWidthPx);
    addStr(computeFieldDigest(airField));

    // Artifact pipeline parameters
    addInt(geom.artifacts.ring.enabled ? 1 : 0);
    addInt(static_cast<int>(geom.artifacts.ring.method));
    addDbl(geom.artifacts.ring.strength);
    addInt(geom.artifacts.ring.radiusPx);
    addInt(geom.artifacts.ring.iterations);
    addInt(geom.artifacts.bhc.enabled ? 1 : 0);
    addInt(static_cast<int>(geom.artifacts.bhc.method));
    addInt(static_cast<int>(geom.artifacts.bhc.preset));
    addDbl(geom.artifacts.bhc.strengthPct);
    addDbl(geom.artifacts.bhc.polyCoeffs[0]);
    addDbl(geom.artifacts.bhc.polyCoeffs[1]);
    addDbl(geom.artifacts.bhc.polyCoeffs[2]);
    addInt(geom.artifacts.bhc.dualAutoThreshold ? 1 : 0);
    addDbl(geom.artifacts.bhc.dualHighDensityThreshold);
    addInt(geom.artifacts.bhc.dualIterations);
    addInt(geom.artifacts.mar.enabled ? 1 : 0);
    addInt(static_cast<int>(geom.artifacts.mar.method));
    addInt(geom.artifacts.mar.autoThreshold ? 1 : 0);
    addDbl(geom.artifacts.mar.metalThreshold);
    addDbl(geom.artifacts.mar.strengthPct);
    addInt(geom.artifacts.mar.dilationPx);

    // ROI & export options
    addDbl(roi.xMinMm);
    addDbl(roi.xMaxMm);
    addDbl(roi.yMinMm);
    addDbl(roi.yMaxMm);
    addDbl(roi.zMinMm);
    addDbl(roi.zMaxMm);
    addInt(roi.nx(geom.voxelWidthMm));
    addInt(roi.ny(geom.voxelWidthMm));
    addInt(roi.nz(geom.voxelHeightMm));
    addStr(exportOpts.filePrefix);
    addInt(static_cast<int>(exportOpts.bitDepth));
    addInt(exportOpts.autoEstimateWindow ? 1 : 0);
    if (exportOpts.bitDepth == OutputBitDepth::UInt16 && !exportOpts.autoEstimateWindow) {
        addDbl(static_cast<double>(exportOpts.floatMin));
        addDbl(static_cast<double>(exportOpts.floatMax));
    }
    return QString::fromLatin1(h.result().toHex());
}

QString computeUnifiedReconJobSignature(const ReconDatasetInfo &info, const ReconGeometry &geom, const ReconRoiBox &roi,
                                        const std::vector<float> &darkField, const std::vector<float> &airField,
                                        const ReconExportOptions &exportOpts, const QString &resolvedBackendName) {
    bool allFramesReadable = false;
    const QString contentDigest = computeOrderedProjectionContentDigest(info, geom, &allFramesReadable);
    return computeUnifiedReconJobSignatureFromDigest(info, geom, roi, darkField, airField, exportOpts,
                                                     resolvedBackendName, allFramesReadable, contentDigest);
}

bool verifyUnifiedResumeCompatibility(const QString &outputDir, const ReconDatasetInfo &info, const ReconGeometry &geom,
                                      const ReconRoiBox &roi, const std::vector<float> &darkField,
                                      const std::vector<float> &airField, const ReconExportOptions &exportOpts,
                                      const QString &resolvedBackendName, bool *hasMatchingMetadata,
                                      float *savedFloatMin, float *savedFloatMax, QString *error,
                                      helical::OfflineSlabLedger *outLedger, QString *outContentDigest,
                                      QString *outJobSignature,
                                      std::vector<helical::CommittedSliceRecord> *outFrameRecords) {
    if (hasMatchingMetadata) *hasMatchingMetadata = false;
    const QDir dir(outputDir);
    if (!dir.exists()) return true;

    const QString metaPath = dir.filePath(QStringLiteral("recon_metadata.json"));
    const QStringList existingSlices =
        dir.entryList(QStringList{exportOpts.filePrefix + QStringLiteral("*.tiff"),
                                  exportOpts.filePrefix + QStringLiteral("*.tif")},
                      QDir::Files | QDir::Readable);
    const bool hasMeta = QFileInfo::exists(metaPath);
    if (!hasMeta && existingSlices.isEmpty()) return true;

    if (!hasMeta) {
        if (error) {
            *error = QStringLiteral(
                "Resume rejected: output directory already contains %1 slice file(s) without recon_metadata.json. "
                "Select a new output directory or disable 'Skip existing slabs'.")
                         .arg(existingSlices.size());
        }
        return false;
    }

    QFile mf(metaPath);
    if (!mf.open(QIODevice::ReadOnly)) {
        if (error) {
            *error = QStringLiteral("Resume rejected: unable to read existing recon_metadata.json in %1").arg(outputDir);
        }
        return false;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(mf.readAll());
    if (!doc.isObject()) {
        if (error) *error = QStringLiteral("Resume rejected: existing recon_metadata.json is invalid JSON.");
        return false;
    }

    const QJsonObject obj = doc.object();
    bool allFramesReadable = false;
    std::vector<helical::CommittedSliceRecord> frameRecs;
    const QString expectedContentDigest = computeOrderedProjectionContentDigest(info, geom, &allFramesReadable, &frameRecs);
    const QString savedContentDigest = obj.value(QStringLiteral("projectionContentDigest")).toString().trimmed().toLower();
    const QString expectedSig = computeUnifiedReconJobSignatureFromDigest(
        info, geom, roi, darkField, airField, exportOpts, resolvedBackendName, allFramesReadable, expectedContentDigest);
    const QString savedSig = obj.value(QStringLiteral("jobSignature")).toString();
    const int expectedBitDepth = (exportOpts.bitDepth == OutputBitDepth::UInt16) ? 16 : 32;
    const int expectedNx = roi.nx(geom.voxelWidthMm);
    const int expectedNy = roi.ny(geom.voxelWidthMm);
    const int expectedNz = roi.nz(geom.voxelHeightMm);

    helical::OfflineSlabLedger parsedLedger;
    const bool hasValidLedger = helical::parseOfflineSlabLedgerFromJson(obj, &parsedLedger);
    const bool contentMatches = allFramesReadable && expectedContentDigest.size() == 64 &&
                                savedContentDigest.size() == 64 && (savedContentDigest == expectedContentDigest);
    const bool sigMatches = !savedSig.isEmpty() && (savedSig == expectedSig);
    const bool dimsMatch = obj.value(QStringLiteral("sliceWidth")).toInt(-1) == expectedNx &&
                           obj.value(QStringLiteral("sliceHeight")).toInt(-1) == expectedNy &&
                           obj.value(QStringLiteral("totalSlices")).toInt(-1) == expectedNz &&
                           obj.value(QStringLiteral("bitDepth")).toInt(-1) == expectedBitDepth;
    if (!hasValidLedger || !contentMatches || !sigMatches || !dimsMatch) {
        if (error) {
            *error = QStringLiteral(
                "Resume rejected: existing recon_metadata.json in %1 lacks valid slab ownership ledger or does not match current projection content/mapping/modality/backend/geometry/COR/ROI/dark-flat/artifact/bit-depth settings.")
                         .arg(outputDir);
        }
        return false;
    }

    if (exportOpts.bitDepth == OutputBitDepth::UInt16) {
        const float fMin = static_cast<float>(obj.value(QStringLiteral("floatMin")).toDouble(0.0));
        const float fMax = static_cast<float>(obj.value(QStringLiteral("floatMax")).toDouble(0.0));
        if (!exportOpts.autoEstimateWindow) {
            if (std::abs(fMin - exportOpts.floatMin) > 1e-5f || std::abs(fMax - exportOpts.floatMax) > 1e-5f) {
                if (error) *error = QStringLiteral("Resume rejected: 16-bit mapping window changed.");
                return false;
            }
        }
        if (savedFloatMin) *savedFloatMin = fMin;
        if (savedFloatMax) *savedFloatMax = fMax;
    }
    if (outLedger) *outLedger = std::move(parsedLedger);
    if (outContentDigest) *outContentDigest = expectedContentDigest;
    if (outJobSignature) *outJobSignature = expectedSig;
    if (outFrameRecords) *outFrameRecords = std::move(frameRecs);
    if (hasMatchingMetadata) *hasMatchingMetadata = true;
    return true;
}

QJsonObject buildUnifiedReconMetadataObject(const ReconDatasetInfo &info, const ReconGeometry &geom, const ReconRoiBox &roi,
                                            const std::vector<float> &darkField, const std::vector<float> &airField,
                                            const ReconExportOptions &exportOpts, const HardwareSchedule &schedule,
                                            const QString &resolvedBackendName, float usedFloatMin, float usedFloatMax,
                                            int totalSlices, const QString &precomputedContentDigest,
                                            const QString &precomputedJobSignature) {
    bool allReadable = !precomputedContentDigest.isEmpty();
    const QString contentDigest = precomputedContentDigest.isEmpty()
                                      ? computeOrderedProjectionContentDigest(info, geom, &allReadable)
                                      : precomputedContentDigest;
    const QString jobSig = precomputedJobSignature.isEmpty()
                               ? computeUnifiedReconJobSignatureFromDigest(info, geom, roi, darkField, airField, exportOpts,
                                                                           resolvedBackendName, allReadable, contentDigest)
                               : precomputedJobSignature;
    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 5);
    root.insert(QStringLiteral("generatedAtUtc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    root.insert(QStringLiteral("modality"), modalityName(geom.modality));
    root.insert(QStringLiteral("backend"), resolvedBackendName);
    root.insert(QStringLiteral("projectionContentDigest"), contentDigest);
    root.insert(QStringLiteral("jobSignature"), jobSig);
    root.insert(QStringLiteral("sourceDirectory"), QDir::cleanPath(info.directory));
    root.insert(QStringLiteral("sliceWidth"), roi.nx(geom.voxelWidthMm));
    root.insert(QStringLiteral("sliceHeight"), roi.ny(geom.voxelWidthMm));
    root.insert(QStringLiteral("totalSlices"), totalSlices);
    root.insert(QStringLiteral("voxelWidthMm"), geom.voxelWidthMm);
    root.insert(QStringLiteral("voxelHeightMm"), geom.voxelHeightMm);
    root.insert(QStringLiteral("sodMm"), geom.sodMm);
    root.insert(QStringLiteral("sddMm"), geom.sddMm);
    root.insert(QStringLiteral("centerPolicy"), reconCenterPolicyToString(geom.centerPolicy));
    root.insert(QStringLiteral("uCorPx"), geom.uCorPx);
    root.insert(QStringLiteral("vCenterPx"), geom.vCenterPx);
    root.insert(QStringLiteral("detectorTiltDeg"), geom.detectorTiltDeg);
    root.insert(QStringLiteral("offsetScan"), geom.offsetScan);
    root.insert(QStringLiteral("txOffsetEnabled"), geom.txOffset.enabled);
    root.insert(QStringLiteral("txEffectiveTauMm"), geom.txOffset.effectiveTauMm());
    root.insert(QStringLiteral("bitDepth"), exportOpts.bitDepth == OutputBitDepth::UInt16 ? 16 : 32);
    root.insert(QStringLiteral("floatMin"), static_cast<double>(usedFloatMin));
    root.insert(QStringLiteral("floatMax"), static_cast<double>(usedFloatMax));
    root.insert(QStringLiteral("ringRemovalEnabled"), geom.artifacts.ring.enabled);
    root.insert(QStringLiteral("bhcEnabled"), geom.artifacts.bhc.enabled);
    root.insert(QStringLiteral("scheduleSummary"), schedule.summaryText);
    return root;
}

bool writeUnifiedReconMetadataJson(const QString &path, const ReconDatasetInfo &info, const ReconGeometry &geom,
                                   const ReconRoiBox &roi, const std::vector<float> &darkField,
                                   const std::vector<float> &airField, const ReconExportOptions &exportOpts,
                                   const HardwareSchedule &schedule, const QString &resolvedBackendName,
                                   float usedFloatMin, float usedFloatMax, int totalSlices, QString *error,
                                   const helical::OfflineSlabLedger *ledger, const QString &precomputedContentDigest,
                                   const QString &precomputedJobSignature) {
    QJsonObject root = buildUnifiedReconMetadataObject(info, geom, roi, darkField, airField, exportOpts, schedule,
                                                       resolvedBackendName, usedFloatMin, usedFloatMax, totalSlices,
                                                       precomputedContentDigest, precomputedJobSignature);
    helical::OfflineSlabLedger eff = ledger ? *ledger : helical::OfflineSlabLedger{helical::generateOfflineRunGeneration(), {}};
    if (eff.runGeneration.isEmpty()) eff.runGeneration = helical::generateOfflineRunGeneration();
    helical::writeOfflineSlabLedgerToJson(&root, eff);
    return helical::writeMetadataJsonAtomic(path, root, error);
}

bool computeConsumedProjectionPrefixSha256(IProjectionSource *source,
                                           int consumedCount,
                                           QString *outSha256Hex,
                                           QString *outError) {
    if (outSha256Hex) outSha256Hex->clear();
    if (consumedCount == 0) return true;
    if (!source || consumedCount < 0) {
        if (outError) *outError = QStringLiteral("Cannot verify consumed projection prefix without a valid projection source");
        return false;
    }
    ProjectionSourceWatermark wm = source->watermark();
    if (wm.committedContiguousCount < consumedCount) {
        QString refErr;
        if (!source->refresh(&wm, &refErr)) {
            if (outError) *outError = refErr.isEmpty() ? QStringLiteral("Projection source refresh conflict while checking consumed prefix") : refErr;
            return false;
        }
    }
    if (wm.hasConflict) {
        if (outError) *outError = wm.conflictReason.isEmpty() ? QStringLiteral("Projection source reported conflict") : wm.conflictReason;
        return false;
    }
    if (wm.committedContiguousCount < consumedCount) {
        if (outError) {
            *outError = QStringLiteral("Consumed projection prefix shortened on current source (%1 < %2)")
                            .arg(wm.committedContiguousCount)
                            .arg(consumedCount);
        }
        return false;
    }

    auto hashStr = [](QCryptographicHash &h, const QString &s) {
        const QByteArray u = s.toUtf8();
        const std::uint32_t len = static_cast<std::uint32_t>(u.size());
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&len), sizeof(len)));
        if (!u.isEmpty()) h.addData(u);
    };
    auto hashI64 = [](QCryptographicHash &h, qint64 v) {
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v)));
    };
    auto hashF64 = [](QCryptographicHash &h, double v) {
        if (v == 0.0) v = 0.0;
        std::uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&bits), sizeof(bits)));
    };

    QCryptographicHash h(QCryptographicHash::Sha256);
    hashStr(h, QStringLiteral("ctstudio-consumed-projection-prefix/v1"));
    hashI64(h, consumedCount);

    std::vector<float> fallbackPixels;
    for (int idx = 1; idx <= consumedCount; ++idx) {
        CommittedProjectionRecord rec;
        QString recErr;
        if (!source->readProjectionRecord(idx, &rec, &recErr)) {
            if (outError) *outError = recErr.isEmpty() ? QStringLiteral("Missing consumed projection record #%1").arg(idx) : recErr;
            return false;
        }
        QString contentId = rec.sha256.trimmed().toLower();
        if (contentId.size() != 64) {
            if (!source->loadProjectionPixels(idx, &fallbackPixels, &recErr) || fallbackPixels.empty()) {
                if (outError) *outError = recErr.isEmpty() ? QStringLiteral("Cannot verify image content for projection #%1").arg(idx) : recErr;
                return false;
            }
            contentId = QString::fromLatin1(
                QCryptographicHash::hash(
                    QByteArrayView(reinterpret_cast<const char *>(fallbackPixels.data()),
                                   static_cast<qsizetype>(fallbackPixels.size() * sizeof(float))),
                    QCryptographicHash::Sha256)
                    .toHex());
        }
        hashI64(h, rec.schemaVersion);
        hashStr(h, rec.runId);
        hashI64(h, rec.projectionIndex);
        hashI64(h, rec.sourceFrameFirst);
        hashI64(h, rec.sourceFrameLast);
        hashI64(h, rec.averagedFrames);
        hashStr(h, rec.aggregationVersion);
        hashStr(h, rec.relativePath);
        hashStr(h, rec.pixelFormat);
        hashStr(h, rec.storageContainer);
        hashI64(h, rec.width);
        hashI64(h, rec.height);
        hashI64(h, rec.byteLength);
        hashStr(h, contentId);
        hashI64(h, rec.appliedCorrections.offsetApplied ? 1 : 0);
        hashI64(h, rec.appliedCorrections.gainApplied ? 1 : 0);
        hashI64(h, rec.appliedCorrections.defectMapApplied ? 1 : 0);
        hashF64(h, rec.cumulativeAngleDeg);
        hashF64(h, rec.szMm);
        hashF64(h, rec.dzMm);
        hashF64(h, rec.txMm);
        hashI64(h, static_cast<int>(rec.poseSource));
        hashI64(h, rec.poseTrusted ? 1 : 0);
        hashStr(h, rec.timeSource.trimmed().toLower());
    }
    if (outSha256Hex) *outSha256Hex = QString::fromLatin1(h.result().toHex());
    return true;
}

bool verifyConsumedProjectionPrefix(IProjectionSource *source,
                                    int consumedCount,
                                    const QString &expectedSha256Hex,
                                    QString *outError) {
    if (consumedCount == 0) {
        if (!expectedSha256Hex.isEmpty()) {
            if (outError) *outError = QStringLiteral("Zero consumed projections contradicts non-empty consumedPrefixSha256");
            return false;
        }
        return true;
    }
    if (expectedSha256Hex.size() != 64) {
        if (outError) *outError = QStringLiteral("Checkpoint missing consumedPrefixSha256 for %1 consumed projections").arg(consumedCount);
        return false;
    }
    QString actualSha;
    QString err;
    if (!computeConsumedProjectionPrefixSha256(source, consumedCount, &actualSha, &err)) {
        if (outError) *outError = err;
        return false;
    }
    if (actualSha.compare(expectedSha256Hex, Qt::CaseInsensitive) != 0) {
        if (outError) {
            *outError = QStringLiteral("Consumed projection prefix [1..%1] changed since checkpoint (image/pose/aggregation/corrections mismatch)")
                            .arg(consumedCount);
        }
        return false;
    }
    return true;
}

bool verifyResumeSourceAndPrefix(IProjectionSource *source,
                                 const ReconSessionHeader &header,
                                 const ReconRoiBox &roi,
                                 const IncrementalSessionOptions &options,
                                 const QString &paramDigestSha256,
                                 const QString &taskCheckpointDir,
                                 const CheckpointVolumeLayout &expectedLayout,
                                 int consumedCount,
                                 const QString &consumedPrefixSha,
                                 SessionRunState *outFailState,
                                 QString *error) {
    ProjectionSourceWatermark wm;
    QString refErr;
    if (!source->refresh(&wm, &refErr)) {
        if (outFailState) *outFailState = wm.hasConflict ? SessionRunState::Conflict : SessionRunState::Failed;
        if (error) *error = refErr;
        return false;
    }
    const ReconSessionHeader curH = source->header();
    const QString curDigest = computeReconOptionsDigestSha256(curH, roi, options);
    if (curH.runId != header.runId || curH.geomCalibVersion != header.geomCalibVersion ||
        curH.rawSessionSha256.compare(header.rawSessionSha256, Qt::CaseInsensitive) != 0 ||
        curDigest != paramDigestSha256) {
        if (outFailState) *outFailState = SessionRunState::Conflict;
        if (error) *error = QStringLiteral("Resume rejected: input session or calibration/parameter version changed while paused");
        return false;
    }
    QString prefixErr;
    if (!verifyConsumedProjectionPrefix(source, consumedCount, consumedPrefixSha, &prefixErr)) {
        if (outFailState) *outFailState = SessionRunState::Conflict;
        if (error) *error = QStringLiteral("Resume rejected: %1").arg(prefixErr);
        return false;
    }
    if (!taskCheckpointDir.isEmpty()) {
        SessionCheckpointData ckMeta;
        QString ckReason;
        const auto ckSt = loadAndVerifySessionCheckpoint(
            taskCheckpointDir, header.runId, header.geomCalibVersion,
            header.rawSessionSha256, paramDigestSha256, expectedLayout, source, &ckMeta, nullptr, &ckReason);
        if (ckSt == CheckpointLoadStatus::VersionConflict) {
            if (outFailState) *outFailState = SessionRunState::Conflict;
            if (error) *error = ckReason;
            return false;
        }
    }
    return true;
}

bool checkSessionRestartStateConflict(const QString &outputDir,
                                      const ReconSessionHeader &header,
                                      QString *error) {
    if (outputDir.trimmed().isEmpty()) return true;
    const QString statePath = QDir(outputDir).filePath(QStringLiteral("recon_session_state.json"));
    if (QFileInfo::exists(statePath)) {
        QFile f(statePath);
        if (f.open(QIODevice::ReadOnly)) {
            const QJsonObject prev = QJsonDocument::fromJson(f.readAll()).object();
            const QString prevRunId = prev.value(QStringLiteral("runId")).toString();
            const QString prevGeomVer = prev.value(QStringLiteral("geomCalibVersion")).toString();
            const QString prevSessSha = prev.value(QStringLiteral("scanSessionSha256")).toString();
            if (prevRunId == header.runId &&
                (prevGeomVer != header.geomCalibVersion ||
                 prevSessSha.compare(header.rawSessionSha256, Qt::CaseInsensitive) != 0)) {
                if (error) {
                    *error = QStringLiteral("Geometry/calibration version changed since previous session state (refusing to reuse)");
                }
                return false;
            }
        }
    }
    return true;
}

QString makeReconRoiSignature(const ReconRoiBox &roi, const ReconGeometry &g) {
    return QStringLiteral("%1,%2,%3,%4,%5,%6|%7,%8")
        .arg(roi.xMinMm, 0, 'f', 4)
        .arg(roi.xMaxMm, 0, 'f', 4)
        .arg(roi.yMinMm, 0, 'f', 4)
        .arg(roi.yMaxMm, 0, 'f', 4)
        .arg(roi.zMinMm, 0, 'f', 4)
        .arg(roi.zMaxMm, 0, 'f', 4)
        .arg(g.voxelWidthMm, 0, 'f', 6)
        .arg(g.voxelHeightMm, 0, 'f', 6);
}

QString computeReconOptionsDigestSha256(const ReconSessionHeader &header,
                                        const ReconRoiBox &roi,
                                        const IncrementalSessionOptions &opts) {
    ReconGeometry g = header.toBaseReconGeometry();
    if (std::isfinite(opts.voxelWidthOverrideMm) && opts.voxelWidthOverrideMm > 1e-6) {
        g.voxelWidthMm = opts.voxelWidthOverrideMm;
        g.voxelHeightMm = (std::isfinite(opts.voxelHeightOverrideMm) && opts.voxelHeightOverrideMm > 1e-6)
                              ? opts.voxelHeightOverrideMm : opts.voxelWidthOverrideMm;
    } else if (std::isfinite(opts.voxelHeightOverrideMm) && opts.voxelHeightOverrideMm > 1e-6) {
        g.voxelHeightMm = opts.voxelHeightOverrideMm;
    }
    QCryptographicHash h(QCryptographicHash::Sha256);
    hashStr(h, QStringLiteral("ctstudio-incremental-options-digest/v8"));
    hashStr(h, QStringLiteral("recon-coord-mapping/v2-helical-ccw-grid-anchored"));
    hashStr(h, QStringLiteral("cbct-weighting/v3-view1-seam-provenance"));
    hashStr(h, QStringLiteral("helical-vcenter/v1-principal-point-y"));
    hashStr(h, QStringLiteral("center-policy/v1-acq-geometry-direct"));
    hashStr(h, header.runId);
    hashStr(h, header.rawSessionSha256.trimmed().toLower());
    hashStr(h, header.geomCalibVersion);
    hashI64(h, static_cast<int>(header.modality));
    hashI64(h, static_cast<int>(header.rotationDir));
    hashF64Bits(h, header.plannedAngularSpanDeg);
    hashI64(h, static_cast<int>(opts.centerPolicy));
    hashI64(h, opts.hasManualUCorOverride ? 1 : 0);
    if (opts.hasManualUCorOverride) hashF64Bits(h, opts.manualUCorOverridePx);
    hashI64(h, opts.hasManualVCenterOverride ? 1 : 0);
    if (opts.hasManualVCenterOverride) hashF64Bits(h, opts.manualVCenterOverridePx);
    hashI64(h, opts.allowZeroRayUncoveredSlices ? 1 : 0);
    hashF64Bits(h, header.detector.principalPointOutputX);
    hashF64Bits(h, header.detector.principalPointOutputY);
    hashF64Bits(h, header.detector.corResidualPx);
    hashI64(h, header.detector.principalPointDerivedFromRawSize ? 1 : 0);
    hashI64(h, header.helical.enabled ? 1 : 0);
    if (header.helical.enabled) {
        hashI64(h, static_cast<int>(header.helical.helicalDir));
        hashI64(h, static_cast<int>(header.helical.zReferenceConvention));
        hashI64(h, header.helical.szToObjectZSign);
    }
    hashStr(h, makeReconRoiSignature(roi, g));
    hashF64Bits(h, header.txOffset.effectiveTauMm());

    // Reconstruction filter, projector, short-scan & export options
    hashI64(h, static_cast<int>(opts.filterKernel));
    hashI64(h, static_cast<int>(opts.projectorModel));
    hashI64(h, static_cast<int>(opts.shortScanMode));
    hashI64(h, static_cast<int>(opts.exportOpts.bitDepth));
    hashStr(h, opts.exportOpts.filePrefix);
    hashI64(h, opts.exportOpts.autoEstimateWindow ? 1 : 0);
    if (!opts.exportOpts.autoEstimateWindow) {
        hashF64Bits(h, static_cast<double>(opts.exportOpts.floatMin));
        hashF64Bits(h, static_cast<double>(opts.exportOpts.floatMax));
    }
    hashI64(h, static_cast<int>(opts.exportOpts.backend));

    // Complete Ring Removal parameters (including LeapFastRing iterations!)
    hashI64(h, opts.artifacts.ring.enabled ? 1 : 0);
    hashI64(h, static_cast<int>(opts.artifacts.ring.method));
    hashF64Bits(h, opts.artifacts.ring.strength);
    hashI64(h, opts.artifacts.ring.radiusPx);
    hashI64(h, opts.artifacts.ring.iterations);

    // Complete Beam Hardening parameters (including preset, dual-material iBHC threshold & iterations!)
    hashI64(h, opts.artifacts.bhc.enabled ? 1 : 0);
    hashI64(h, static_cast<int>(opts.artifacts.bhc.method));
    hashI64(h, static_cast<int>(opts.artifacts.bhc.preset));
    hashF64Bits(h, opts.artifacts.bhc.strengthPct);
    hashF64Bits(h, opts.artifacts.bhc.polyCoeffs[0]);
    hashF64Bits(h, opts.artifacts.bhc.polyCoeffs[1]);
    hashF64Bits(h, opts.artifacts.bhc.polyCoeffs[2]);
    hashI64(h, opts.artifacts.bhc.dualAutoThreshold ? 1 : 0);
    hashF64Bits(h, opts.artifacts.bhc.dualHighDensityThreshold);
    hashI64(h, opts.artifacts.bhc.dualIterations);

    // Complete Metal Artifact Reduction parameters (including autoThreshold & dilationPx!)
    hashI64(h, opts.artifacts.mar.enabled ? 1 : 0);
    hashI64(h, static_cast<int>(opts.artifacts.mar.method));
    hashI64(h, opts.artifacts.mar.autoThreshold ? 1 : 0);
    hashF64Bits(h, opts.artifacts.mar.metalThreshold);
    hashF64Bits(h, opts.artifacts.mar.strengthPct);
    hashI64(h, opts.artifacts.mar.dilationPx);

    // Auto-COR search, provisional preview, reuse tolerance, Stage-2 gate & historical COR seed records
    hashI64(h, opts.enableProvisionalPreviewBeforeCor ? 1 : 0);
    hashI64(h, opts.executeDeferredStage2InFinalize ? 1 : 0);
    hashF64Bits(h, opts.autoCorSearchRangePx);
    hashF64Bits(h, opts.autoCorFineStepPx);
    hashF64Bits(h, opts.corReuseTolerancePx);
    hashI64(h, static_cast<qint64>(opts.historicalCorRecords.size()));
    for (const auto &hr : opts.historicalCorRecords) {
        hashI64(h, hr.valid ? 1 : 0);
        hashStr(h, hr.sourceRunId);
        hashStr(h, hr.geomCalibVersion);
        hashI64(h, static_cast<int>(hr.modality));
        hashStr(h, hr.detectorModel);
        hashStr(h, hr.detectorModeId);
        hashI64(h, hr.binX);
        hashI64(h, hr.binY);
        hashF64Bits(h, hr.verifiedCorResidualMm);
        hashF64Bits(h, hr.confidence);
    }

    return QString::fromLatin1(h.result().toHex());
}

QString resolveTaskCheckpointDir(const IncrementalSessionOptions &opts, const QString &runId) {
    if (opts.exportOpts.outputDir.trimmed().isEmpty()) return {};
    const QString tid = opts.taskId.trimmed().isEmpty() ? runId : opts.taskId.trimmed();
    QString seg;
    seg.reserve(tid.size());
    for (QChar ch : tid) {
        seg.append((ch.isLetterOrNumber() || ch == QLatin1Char('_') || ch == QLatin1Char('-')) ? ch : QLatin1Char('_'));
    }
    return QDir(opts.exportOpts.outputDir)
        .filePath(QStringLiteral(".recon_checkpoints/%1").arg(seg.isEmpty() ? QStringLiteral("default_task") : seg));
}

QString sessionSliceTiffPath(const QString &outputDir, const QString &filePrefix, int sliceIndex) {
    return QDir(outputDir).filePath(
        QStringLiteral("%1_%2.tif").arg(filePrefix).arg(sliceIndex, 4, 10, QLatin1Char('0')));
}

bool verifyExportedSliceFiles(const QString &outputDir,
                              const QString &filePrefix,
                              int expectedWidth,
                              int expectedHeight,
                              OutputBitDepth bitDepth,
                              int sliceCount,
                              int *outFirstInvalidSlice,
                              QString *outError) {
    if (outFirstInvalidSlice) *outFirstInvalidSlice = -1;
    if (sliceCount < 0) {
        if (outError) *outError = QStringLiteral("Invalid negative exported slice count");
        return false;
    }
    const auto hDepth = (bitDepth == OutputBitDepth::Float32)
                            ? helical::OutputBitDepth::Float32
                            : helical::OutputBitDepth::UInt16;
    for (int iz = 0; iz < sliceCount; ++iz) {
        const QString path = sessionSliceTiffPath(outputDir, filePrefix, iz);
        if (!helical::validateExistingSliceTiff(path, expectedWidth, expectedHeight, hDepth)) {
            if (outFirstInvalidSlice) *outFirstInvalidSlice = iz;
            if (outError) {
                *outError = QStringLiteral("Exported slice TIFF #%1 is missing or corrupt: %2").arg(iz).arg(path);
            }
            return false;
        }
    }
    return true;
}

} // namespace ct::recon
