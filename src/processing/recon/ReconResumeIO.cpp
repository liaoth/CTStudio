#include "processing/recon/ReconDatasetIO.h"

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

bool computeFileContentSha256(const QString &path, QString *outShaHex, qint64 *outSize) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QCryptographicHash h(QCryptographicHash::Sha256);
    qint64 total = 0;
    char buf[65536];
    while (!f.atEnd()) {
        const qint64 n = f.read(buf, sizeof(buf));
        if (n < 0) return false;
        if (n > 0) {
            h.addData(QByteArrayView(buf, n));
            total += n;
        }
    }
    if (outShaHex) *outShaHex = QString::fromLatin1(h.result().toHex());
    if (outSize) *outSize = total;
    return true;
}

QString computeOrderedProjectionContentDigest(const ReconDatasetInfo &info,
                                              const ReconGeometry &geom,
                                              bool *outAllReadable = nullptr) {
    const bool isSinogram2D = (geom.modality == ReconModality::FanBeam &&
                               geom.fanInputLayout == FanInputLayout::SingleSinogram2D);
    const int nFiles = isSinogram2D
                           ? static_cast<int>(info.framePaths.size())
                           : std::min<int>(std::max(0, geom.totalFrames > 0 ? geom.totalFrames : static_cast<int>(info.framePaths.size())),
                                           static_cast<int>(info.framePaths.size()));
    bool allOk = (nFiles > 0);
    QCryptographicHash h(QCryptographicHash::Sha256);
    hashStr(h, QStringLiteral("CTStudioOrderedProjectionContentV1"));
    hashI64(h, nFiles);
    for (int i = 0; i < nFiles; ++i) {
        const QString &path = info.framePaths[i];
        hashI64(h, i);
        hashStr(h, QFileInfo(path).fileName());
        QString fSha;
        qint64 fSize = -1;
        if (computeFileContentSha256(path, &fSha, &fSize)) {
            hashI64(h, 1);
            hashI64(h, fSize);
            hashStr(h, fSha);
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
    addDbl(geom.uCorPx);
    addDbl(geom.vCenterPx);
    addDbl(geom.detectorTiltDeg);
    addDbl(geom.detectorOffsetMm);
    addInt(geom.offsetScan ? 1 : 0);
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
                                      QString *outJobSignature) {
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
    const QString expectedContentDigest = computeOrderedProjectionContentDigest(info, geom, &allFramesReadable);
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
    root.insert(QStringLiteral("uCorPx"), geom.uCorPx);
    root.insert(QStringLiteral("vCenterPx"), geom.vCenterPx);
    root.insert(QStringLiteral("detectorTiltDeg"), geom.detectorTiltDeg);
    root.insert(QStringLiteral("offsetScan"), geom.offsetScan);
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

} // namespace ct::recon
