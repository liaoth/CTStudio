#include "processing/recon/ReconBatchQueue.h"

#include "Logging.h"
#include "processing/helical/HelicalEngine.h"
#include "processing/helical/HelicalRawIO.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconRouter.h"
#include "processing/recon/ReconScheduler.h"
#include "processing/recon/ReconSessionExportBridge.h"
#include "processing/recon/ReconVCenterCalibrator.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <vector>

namespace ct::recon {
namespace {

std::mutex g_lastBatchDiagMtx;
QJsonObject g_lastBatchDiagSnapshot;

void storeBatchQueueDiagnosticSnapshot(const BatchQueueSummary &s) {
    QJsonObject obj;
    obj.insert(QStringLiteral("timestampUtc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    obj.insert(QStringLiteral("totalItems"), s.totalItems);
    obj.insert(QStringLiteral("enabledItems"), s.enabledItems);
    obj.insert(QStringLiteral("completedItems"), s.completedItems);
    obj.insert(QStringLiteral("failedItems"), s.failedItems);
    obj.insert(QStringLiteral("skippedItems"), s.skippedItems);
    obj.insert(QStringLiteral("canceled"), s.canceled);
    obj.insert(QStringLiteral("totalElapsedSec"), s.totalElapsedSec);
    std::lock_guard<std::mutex> lk(g_lastBatchDiagMtx);
    g_lastBatchDiagSnapshot = obj;
}

// Adapts a single-modality backend selection cleanly when running a mixed-modality queue
// (preserving CPU-only preference when the caller explicitly chose a CPU backend).
ReconBackendKind resolveItemBackendKind(ReconModality modality,
                                        ReconBackendKind requested,
                                        HardwareProfile *effectiveProfile) {
    if (requested == ReconBackendKind::Auto) return ReconBackendKind::Auto;
    const bool reqIsLeap = (requested == ReconBackendKind::LeapCuda || requested == ReconBackendKind::LeapCpu);
    const bool reqIsNative =
        (requested == ReconBackendKind::NativeKatsevichCuda || requested == ReconBackendKind::NativeKatsevichCpu);
    const bool reqIsCpu = (requested == ReconBackendKind::LeapCpu || requested == ReconBackendKind::NativeKatsevichCpu);

    if ((modality == ReconModality::ConeBeam || modality == ReconModality::FanBeam ||
         modality == ReconModality::Laminography) &&
        reqIsNative) {
        if (reqIsCpu && effectiveProfile) *effectiveProfile = HardwareProfile::CpuOnly;
        return reqIsCpu ? ReconBackendKind::LeapCpu : ReconBackendKind::Auto;
    }
    if (modality == ReconModality::Helical && reqIsLeap) {
        if (reqIsCpu && effectiveProfile) *effectiveProfile = HardwareProfile::CpuOnly;
        return reqIsCpu ? ReconBackendKind::NativeKatsevichCpu : ReconBackendKind::Auto;
    }
    return requested;
}

ReconRoiBox computeGeometryFullFovRoi(const ReconGeometry &geom) {
    ReconRoiBox r;
    const double mag = std::max(1e-6, geom.magnification());
    const double detWidthIso = static_cast<double>(std::max(2, geom.detCols)) * geom.pixelWidthMm / mag;
    const double detHeightIso = static_cast<double>(std::max(2, geom.detRows)) * geom.pixelHeightMm / mag;
    if (geom.modality == ReconModality::Helical && geom.pitchMmPerTurn > 1e-6 && geom.projsPerTurn > 0) {
        const double halfFov = 0.48 * detWidthIso;
        const double halfFanRad = std::asin(std::clamp(halfFov / std::max(1.0, geom.sodMm), 0.0, 0.95));
        constexpr double kPi = 3.14159265358979323846;
        const double dzPerFrame = geom.pitchMmPerTurn / static_cast<double>(geom.projsPerTurn);
        const double halfTotalZ = 0.5 * static_cast<double>(std::max(1, geom.totalFrames)) * dzPerFrame;
        const double piMarginMm =
            std::min(halfTotalZ * 0.80, ((0.5 * kPi + halfFanRad) / (2.0 * kPi)) * geom.pitchMmPerTurn);
        r.xMinMm = -halfFov;
        r.xMaxMm = +halfFov;
        r.yMinMm = -halfFov;
        r.yMaxMm = +halfFov;
        r.zMinMm = -halfTotalZ + piMarginMm;
        r.zMaxMm = +halfTotalZ - piMarginMm;
    } else {
        const double halfXY = 0.45 * detWidthIso;
        const double isoZ = geom.pixelHeightMm / mag;
        const double zBotIso = (-0.5 - geom.vCenterPx) * isoZ;
        const double zTopIso = (static_cast<double>(std::max(1, geom.detRows)) - 0.5 - geom.vCenterPx) * isoZ;
        const double zInset = 0.02 * (zTopIso - zBotIso);
        r.xMinMm = -halfXY;
        r.xMaxMm = +halfXY;
        r.yMinMm = -halfXY;
        r.yMaxMm = +halfXY;
        r.zMinMm = zBotIso + zInset;
        r.zMaxMm = zTopIso - zInset;
    }
    return r;
}

} // namespace

bool writeBatchQueueSummaryJson(const QString &jsonPath,
                                const BatchQueueSummary &summary,
                                QString *error) {
    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 1);
    root.insert(QStringLiteral("generatedUtc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    root.insert(QStringLiteral("totalItems"), summary.totalItems);
    root.insert(QStringLiteral("enabledItems"), summary.enabledItems);
    root.insert(QStringLiteral("completedItems"), summary.completedItems);
    root.insert(QStringLiteral("failedItems"), summary.failedItems);
    root.insert(QStringLiteral("skippedItems"), summary.skippedItems);
    root.insert(QStringLiteral("canceled"), summary.canceled);
    root.insert(QStringLiteral("totalElapsedSec"), summary.totalElapsedSec);

    QJsonArray arr;
    for (const auto &it : summary.items) {
        QJsonObject o;
        o.insert(QStringLiteral("displayName"), it.displayName); o.insert(QStringLiteral("inputDir"), it.inputDir);
        o.insert(QStringLiteral("outputDir"), it.outputDir); o.insert(QStringLiteral("enabled"), it.enabled);
        o.insert(QStringLiteral("hasMetadataFile"), it.hasMetadataFile); o.insert(QStringLiteral("useCustomGeometry"), it.useCustomGeometry);
        o.insert(QStringLiteral("centerPolicy"), reconCenterPolicyToString(it.centerPolicy));
        o.insert(QStringLiteral("autoCor"), it.autoCor); o.insert(QStringLiteral("autoRoi"), it.autoRoi);
        o.insert(QStringLiteral("state"), batchQueueItemStateCode(it.state)); o.insert(QStringLiteral("modality"), modalityDisplayCode(it.inferredModality));
        o.insert(QStringLiteral("frameCount"), it.frameCount); o.insert(QStringLiteral("volumeDims"), it.volumeDimsText);
        o.insert(QStringLiteral("initialCorPx"), it.initialCorPx); o.insert(QStringLiteral("calibratedCorPx"), it.calibratedCorPx);
        o.insert(QStringLiteral("initialVCenterPx"), it.initialVCenterPx); o.insert(QStringLiteral("calibratedVCenterPx"), it.calibratedVCenterPx);
        o.insert(QStringLiteral("corZMm"), it.corZMm); o.insert(QStringLiteral("usedFallbackCor"), it.usedFallbackCor);
        o.insert(QStringLiteral("centerSourceText"), it.centerSourceText);
        o.insert(QStringLiteral("vCenterSearchCalls"), it.vCenterSearchCalls); o.insert(QStringLiteral("corSearchCalls"), it.corSearchCalls);
        o.insert(QStringLiteral("axialRayReachMinMm"), it.axialRayReachMinMm); o.insert(QStringLiteral("axialRayReachMaxMm"), it.axialRayReachMaxMm);
        o.insert(QStringLiteral("uncoveredSliceCount"), it.uncoveredSliceCount);
        if (!it.expectedSessionV1RunId.isEmpty()) o.insert(QStringLiteral("expectedSessionV1RunId"), it.expectedSessionV1RunId);
        if (!it.expectedSessionV1Sha256.isEmpty()) o.insert(QStringLiteral("expectedSessionV1Sha256"), it.expectedSessionV1Sha256);
        if (!it.coverageSummaryText.isEmpty()) o.insert(QStringLiteral("coverageSummary"), it.coverageSummaryText);
        o.insert(QStringLiteral("slicesWritten"), it.slicesWritten);
        o.insert(QStringLiteral("slicesSkipped"), it.slicesSkipped);
        o.insert(QStringLiteral("totalSlices"), it.totalSlices);
        o.insert(QStringLiteral("elapsedSec"), it.elapsedSec);
        o.insert(QStringLiteral("backendUsed"), it.backendUsed);
        o.insert(QStringLiteral("summaryText"), it.summaryText);
        o.insert(QStringLiteral("errorText"), it.errorText);
        arr.append(o);
    }
    root.insert(QStringLiteral("items"), arr);

    const QFileInfo fi(jsonPath);
    if (!fi.dir().exists() && !QDir().mkpath(fi.dir().absolutePath())) {
        if (error) *error = QStringLiteral("Failed to create summary directory: %1").arg(fi.dir().absolutePath());
        return false;
    }
    QSaveFile f(jsonPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (error) *error = QStringLiteral("Failed to open summary JSON: %1").arg(f.errorString());
        return false;
    }
    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (f.write(bytes) != bytes.size() || !f.commit()) {
        if (error) *error = QStringLiteral("Failed to commit summary JSON: %1").arg(f.errorString());
        return false;
    }
    return true;
}

BatchQueueSummary runReconBatchQueue(std::vector<BatchQueueItem> items,
                                     const BatchQueueOptions &options,
                                     const std::atomic<bool> *cancelFlag,
                                     const BatchQueueItemUpdatedCallback &itemUpdatedCb,
                                     const BatchQueueProgressCallback &progressCb,
                                     const BatchQueuePreviewCallback &previewCb) {
    const auto tQueue0 = std::chrono::steady_clock::now();
    BatchQueueSummary summary;
    summary.totalItems = static_cast<int>(items.size());

    // Two-pass output directory reservation: first register every pre-assigned outputDir
    // so newly added pending items (e.g. during Retry Failed) never collide with existing items.
    QStringList usedOutPaths;
    for (const auto &it : items) {
        if (!it.outputDir.isEmpty()) {
            const QString key = QDir::cleanPath(it.outputDir).toLower();
            if (!usedOutPaths.contains(key)) usedOutPaths.push_back(key);
        }
    }
    int totalEnabled = 0;
    for (auto &it : items) {
        if (it.displayName.isEmpty()) {
            const QFileInfo cfi(QDir::cleanPath(it.inputDir));
            const QString leafLower = cfi.fileName().toLower();
            if ((leafLower == QStringLiteral("projection data") || leafLower == QStringLiteral("projections") ||
                 leafLower == QStringLiteral("projection_data") || leafLower == QStringLiteral("raw")) &&
                !cfi.dir().dirName().isEmpty() && !cfi.dir().dirName().endsWith(QLatin1Char(':'))) {
                it.displayName = cfi.dir().dirName();
            } else {
                it.displayName = cfi.fileName();
            }
        }
        if (it.outputDir.isEmpty()) {
            it.outputDir = resolveBatchItemOutputDir(it.inputDir, options.outputMode,
                                                     options.unifiedOutputRoot, &usedOutPaths);
        }
        const bool shouldRun = it.enabled &&
                               (!options.retryFailedOnly ||
                                it.state == BatchQueueItemState::Failed ||
                                it.state == BatchQueueItemState::Canceled ||
                                it.state == BatchQueueItemState::Pending);
        if (shouldRun) ++totalEnabled;
    }
    summary.enabledItems = totalEnabled;

    int processedEnabled = 0;
    for (int idx = 0; idx < static_cast<int>(items.size()); ++idx) {
        auto &item = items[static_cast<std::size_t>(idx)];
        const bool shouldRun = item.enabled &&
                               (!options.retryFailedOnly ||
                                item.state == BatchQueueItemState::Failed ||
                                item.state == BatchQueueItemState::Canceled ||
                                item.state == BatchQueueItemState::Pending);
        if (!shouldRun) {
            if (!item.enabled) {
                item.state = BatchQueueItemState::Skipped;
                ++summary.skippedItems;
                if (itemUpdatedCb) itemUpdatedCb(idx, item);
            } else if (item.state == BatchQueueItemState::Completed) {
                ++summary.completedItems;
            }
            continue;
        }

        if (cancelFlag && cancelFlag->load()) {
            item.state = BatchQueueItemState::Canceled;
            item.errorText = QStringLiteral("Canceled");
            summary.canceled = true;
            if (itemUpdatedCb) itemUpdatedCb(idx, item);
            continue;
        }

        const auto tItem0 = std::chrono::steady_clock::now();
        item.clearRunOutputs();
        item.state = BatchQueueItemState::Scanning;
        if (itemUpdatedCb) itemUpdatedCb(idx, item);

        auto emitProgress = [&](BatchQueueItemState st, const QString &stage, const ReconProgress &sub = {}) {
            if (!progressCb) return;
            BatchQueueProgress bp;
            bp.currentIndex = idx;
            bp.totalEnabled = totalEnabled;
            bp.completedCount = processedEnabled;
            bp.itemState = st;
            bp.stageText = QStringLiteral("[%1/%2] %3 · %4")
                               .arg(processedEnabled + 1).arg(std::max(1, totalEnabled))
                               .arg(item.displayName, stage);
            bp.itemProgress = sub;
            progressCb(bp);
        };

        // 1) Enforce confirmed dataset kind / v1 archive identity BEFORE scanning or exporting
        //    (catches v1->non-v1, non-v1->v1 Complete/Aborted/Malformed, and v1->swapped v1 uniformly).
        emitProgress(BatchQueueItemState::Scanning, QStringLiteral("Scanning metadata & air field..."));
        const SessionV1ExpectedIdentity confirmedId = item.expectedIdentity();
        if (QString idErr; !verifyDatasetIdentityOnDisk(item.inputDir, QString(), confirmedId, &idErr)) {
            item.state = BatchQueueItemState::Failed; item.errorText = idErr;
            item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
            ++summary.failedItems; ++processedEnabled;
            if (itemUpdatedCb) itemUpdatedCb(idx, item);
            continue;
        }
        const bool forceRaw = item.useCustomGeometry && item.customGeometry.forceRawBinary;
        const ReconDatasetInfo info = scanReconDataset(item.inputDir, forceRaw);
        if (!info.valid) {
            item.state = BatchQueueItemState::Failed;
            item.errorText = info.errorText.isEmpty() ? QStringLiteral("Invalid projection directory") : info.errorText;
            item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
            ++summary.failedItems;
            ++processedEnabled;
            if (itemUpdatedCb) itemUpdatedCb(idx, item);
            continue;
        }

        if (QString idErr; !verifyScannedDatasetV1Identity(info, confirmedId, &idErr)) {
            item.state = BatchQueueItemState::Failed; item.errorText = idErr;
            item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
            ++summary.failedItems; ++processedEnabled;
            if (itemUpdatedCb) itemUpdatedCb(idx, item);
            continue;
        }

        item.hasMetadataFile = info.hasMetadataFile;
        const int actualFrames = static_cast<int>(info.framePaths.size());
        const int maxFrameIdx = std::max(0, actualFrames - 1);

        ReconGeometry geom = item.useCustomGeometry ? item.customGeometry : info.detectedGeometry;
        geom.totalFrames = actualFrames;
        if (info.isSessionV1Archive) {
            // Preserve immutable v1 archive hardware geometry (measured TX, offsetScan, modality,
            // detector/trajectory, intensity domain) and inherit ONLY shared recon recipe fields
            // (plus per-row voxel size & manual u/v when item.useCustomGeometry is enabled).
            const ReconGeometry &srcTpl = item.useCustomGeometry ? item.customGeometry : geom;
            applySharedTemplatePreservingScanHardware(srcTpl, info, &geom, item.useCustomGeometry);
            if (!item.useCustomGeometry) {
                geom.artifacts = options.artifactsTemplate;
                geom.filterKernel = options.cbctFilterKernel;
                geom.projectorModel = options.cbctProjectorModel;
                geom.shortScanMode = options.cbctShortScanMode;
            }
            geom.totalFrames = actualFrames;
        } else if (item.useCustomGeometry) {
            if (info.detectedGeometry.txOffset.enabled ||
                std::abs(info.detectedGeometry.txOffset.mechanicalOffsetMm()) > 1e-6) {
                geom.txOffset = info.detectedGeometry.txOffset;
                geom.offsetScan = true;
            }
            if (geom.modality == ReconModality::Helical) {
                if (geom.projsPerTurn <= 0 || geom.projsPerTurn > actualFrames) {
                    geom.projsPerTurn = std::min(1440, actualFrames);
                }
                if (geom.turns <= 0.0) {
                    geom.turns = static_cast<double>(actualFrames) / static_cast<double>(std::max(1, geom.projsPerTurn));
                }
                geom.darkFlat.darkMode = DarkFieldMode::None;
                geom.darkFlat.darkExternalPath.clear();
            } else if (geom.modality == ReconModality::ConeBeam) {
                if (!geom.anglesDeg.empty() && static_cast<int>(geom.anglesDeg.size()) != actualFrames) {
                    geom.anglesDeg.clear();
                }
            }
            if (geom.darkFlat.airMode == AirFieldMode::CustomFrameRange) {
                geom.darkFlat.airFrameStart = std::clamp(geom.darkFlat.airFrameStart, 0, maxFrameIdx);
                geom.darkFlat.airFrameEnd = std::clamp(geom.darkFlat.airFrameEnd, geom.darkFlat.airFrameStart, maxFrameIdx);
            }
        } else {
            // Apply dark/air policy safely: Helical Native Katsevich does not use dark fields,
            // and external dark/flat files from another scan are validated before applying.
            geom.darkFlat.airMode = options.darkFlatTemplate.airMode;
            if (options.darkFlatTemplate.airMode == AirFieldMode::CustomFrameRange) {
                geom.darkFlat.airFrameStart = std::clamp(options.darkFlatTemplate.airFrameStart, 0, maxFrameIdx);
                geom.darkFlat.airFrameEnd = std::clamp(options.darkFlatTemplate.airFrameEnd, geom.darkFlat.airFrameStart, maxFrameIdx);
            }
            geom.darkFlat.airExternalPath = options.darkFlatTemplate.airExternalPath;
            geom.darkFlat.airFixedValue = options.darkFlatTemplate.airFixedValue;
            geom.darkFlat.perViewAirDriftNorm = options.darkFlatTemplate.perViewAirDriftNorm;
            geom.darkFlat.airBorderWidthPx = options.darkFlatTemplate.airBorderWidthPx;

            if (geom.modality == ReconModality::ConeBeam ||
                geom.modality == ReconModality::FanBeam ||
                geom.modality == ReconModality::Laminography) {
                geom.darkFlat.darkMode = options.darkFlatTemplate.darkMode;
                geom.darkFlat.darkExternalPath = options.darkFlatTemplate.darkExternalPath;
                geom.darkFlat.darkFixedValue = options.darkFlatTemplate.darkFixedValue;
                geom.artifacts = options.artifactsTemplate;
                geom.filterKernel = options.cbctFilterKernel;
                geom.projectorModel = options.cbctProjectorModel;
                geom.shortScanMode = options.cbctShortScanMode;
                const bool hasScanTx = geom.txOffset.enabled || std::abs(geom.txOffset.effectiveTauMm()) > 1e-4;
                geom.offsetScan = hasScanTx ? true : (geom.offsetScan || options.cbctOffsetScan);
            } else {
                geom.darkFlat.darkMode = DarkFieldMode::None;
                geom.darkFlat.darkExternalPath.clear();
                // Helical safely inherits projection-domain stripe RAR and single-material BHC
                if (options.artifactsTemplate.ring.enabled &&
                    options.artifactsTemplate.ring.method == RingRemovalMethod::ProjectionStripeMedian) {
                    geom.artifacts.ring = options.artifactsTemplate.ring;
                }
                if (options.artifactsTemplate.bhc.enabled &&
                    (options.artifactsTemplate.bhc.method == BeamHardeningMethod::SingleMaterialPoly ||
                     options.artifactsTemplate.bhc.method == BeamHardeningMethod::LeapBHC)) {
                    geom.artifacts.bhc = options.artifactsTemplate.bhc;
                }
            }
        }

        item.inferredModality = geom.modality;
        item.frameCount = actualFrames;
        item.initialCorPx = geom.uCorPx;
        item.initialVCenterPx = geom.vCenterPx;
        const bool useAcqDirect = (item.centerPolicy == ReconCenterPolicy::AcquisitionGeometryDirect);
        const bool runAutoSearch = (item.centerPolicy == ReconCenterPolicy::AutoCalibrate) && item.autoCor;
        geom.centerPolicy = useAcqDirect ? ReconCenterPolicy::AcquisitionGeometryDirect
                                         : (runAutoSearch ? ReconCenterPolicy::AutoCalibrate : ReconCenterPolicy::ManualFixed);
        if (useAcqDirect) {
            double acqU = 0.0, acqV = 0.0;
            CorCenterSource acqSrc = CorCenterSource::LockedManual;
            QString acqNote, acqErr;
            if (!resolveAcquisitionDirectCenter(info.acquisitionGeometry, geom, &acqU, &acqV, &acqSrc, &acqNote, &acqErr)) {
                item.state = BatchQueueItemState::Failed;
                item.errorText = acqErr;
                item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
                ++summary.failedItems;
                ++processedEnabled;
                if (itemUpdatedCb) itemUpdatedCb(idx, item);
                continue;
            }
            geom.uCorPx = acqU;
            geom.vCenterPx = acqV;
            item.initialCorPx = acqU;
            item.initialVCenterPx = acqV;
            item.calibratedCorPx = acqU;
            item.calibratedVCenterPx = acqV;
            item.centerSourceText = acqNote;
        }

        if ((info.format == ProjectionFormat::RawBinary || geom.forceRawBinary) && !info.framePaths.isEmpty()) {
            QString rawSizeErr;
            if (!helical::validateRawFrameFileSize(info.framePaths.first(), geom.detRows, geom.detCols,
                                                   geom.rawHeaderBytes, geom.rawPixelType,
                                                   nullptr, nullptr, &rawSizeErr)) {
                item.state = BatchQueueItemState::Failed;
                item.errorText = rawSizeErr;
                item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
                ++summary.failedItems;
                ++processedEnabled;
                if (itemUpdatedCb) itemUpdatedCb(idx, item);
                continue;
            }
        }

        HardwareProfile itemHwProfile = options.hardwareProfile;
        const ReconBackendKind itemBackendKind =
            resolveItemBackendKind(geom.modality, options.preferredBackend, &itemHwProfile);

        auto backend = createReconBackend(geom.modality, itemBackendKind);
        const auto beCaps = backend->capabilities();
        const bool modalitySupported =
            (geom.modality == ReconModality::ConeBeam && beCaps.supportsConeBeam) ||
            (geom.modality == ReconModality::Helical && beCaps.supportsHelical) ||
            (geom.modality == ReconModality::FanBeam && beCaps.supportsFanBeam) ||
            (geom.modality == ReconModality::Laminography && beCaps.supportsLaminography);
        if (!modalitySupported) {
            item.state = BatchQueueItemState::Failed;
            item.errorText = QStringLiteral("Unavailable: %1 modality is not enabled")
                                 .arg(modalityDisplayCode(geom.modality));
            item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
            ++summary.failedItems;
            ++processedEnabled;
            if (itemUpdatedCb) itemUpdatedCb(idx, item);
            continue;
        }

        // 2) Estimate dark/flat fields (skip for v1 archives unless auto-ROI/preview needs temporary scouts;
        //    v1 official export strictly validates its own intensity domain & effectiveAirI0!)
        DarkFlatCache dfCache;
        QString dfErr;
        const bool needOfflineDarkFlat = !info.isSessionV1Archive || item.autoRoi || static_cast<bool>(previewCb);
        if (needOfflineDarkFlat && !ensureDarkFlatFields(info, geom, &dfCache, &dfErr)) {
            const bool hadExternal =
                (geom.darkFlat.darkMode == DarkFieldMode::ExternalFile) ||
                (geom.darkFlat.airMode == AirFieldMode::ExternalFile);
            if (!info.isSessionV1Archive && hadExternal && !(cancelFlag && cancelFlag->load())) {
                ct::logging::warn("recon.batch_queue",
                                  "External dark/flat incompatible for '{}' ({}); falling back to auto pure air",
                                  item.displayName.toStdString(), dfErr.toStdString());
                geom.darkFlat.darkMode = DarkFieldMode::None;
                geom.darkFlat.darkExternalPath.clear();
                geom.darkFlat.airMode = AirFieldMode::AutoPureAirPlane;
                geom.darkFlat.airExternalPath.clear();
                dfCache.clear();
                dfErr.clear();
            }
        }
        if (needOfflineDarkFlat && !info.isSessionV1Archive && !dfCache.key.valid &&
            !ensureDarkFlatFields(info, geom, &dfCache, &dfErr)) {
            item.state = (cancelFlag && cancelFlag->load()) ? BatchQueueItemState::Canceled : BatchQueueItemState::Failed;
            item.errorText = dfErr;
            item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
            if (item.state == BatchQueueItemState::Canceled) summary.canceled = true;
            else ++summary.failedItems;
            ++processedEnabled;
            if (itemUpdatedCb) itemUpdatedCb(idx, item);
            continue;
        }

        const ReconRoiBox geomFullRoi = computeGeometryFullFovRoi(geom);
        ReconRoiBox fullFovRoi = item.useCustomGeometry ? geomFullRoi : info.suggestedRoi;
        // Always ensure fullFovRoi spans at least the physical geometry full XY FOV so off-center
        // parts are never clipped during COR calibration.
        fullFovRoi.xMinMm = std::min(fullFovRoi.xMinMm, geomFullRoi.xMinMm);
        fullFovRoi.xMaxMm = std::max(fullFovRoi.xMaxMm, geomFullRoi.xMaxMm);
        fullFovRoi.yMinMm = std::min(fullFovRoi.yMinMm, geomFullRoi.yMinMm);
        fullFovRoi.yMaxMm = std::max(fullFovRoi.yMaxMm, geomFullRoi.yMaxMm);

        // Keep input recipe `item.manualRoi` strictly immutable across repeated runs / cancel / retry!
        // Only translate local `workingManualRoi` and persist the effective box to `item.usedRoi`.
        ReconRoiBox workingManualRoi = item.manualRoi;

        // 3) Build 4-angle orthogonal scouts when needed for auto ROI, auto COR, or live preview
        OrthogonalScoutResult scouts;
        ReconRoiBox corSearchRoi = fullFovRoi;
        double corZMm = (!item.autoRoi && workingManualRoi.depthMm() > 1e-3) ? workingManualRoi.centerZMm()
                                                                             : fullFovRoi.centerZMm();
        if ((item.autoRoi || (runAutoSearch && !info.isSessionV1Archive) || static_cast<bool>(previewCb)) &&
            dfCache.key.valid) {
            emitProgress(BatchQueueItemState::Scanning, QStringLiteral("Building 4-angle orthogonal scouts..."));
            scouts = backend->buildOrthogonalScouts(info, geom, dfCache.darkPixels, dfCache.airPixels, cancelFlag);
            if (cancelFlag && cancelFlag->load()) {
                item.state = BatchQueueItemState::Canceled;
                item.errorText = QStringLiteral("Canceled");
                summary.canceled = true;
                item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
                if (itemUpdatedCb) itemUpdatedCb(idx, item);
                helical::clearHelicalProjectionCache();
                continue;
            }
            if (item.autoRoi) {
                const ReconRoiBox estObjRoi = computeExpandedFourAngleRoi(
                    scouts, fullFovRoi, geom.uCorPx, options.expandXYFrac, options.expandZFrac, &corZMm, &geom);
                corSearchRoi.xMinMm = std::min(corSearchRoi.xMinMm, estObjRoi.xMinMm);
                corSearchRoi.xMaxMm = std::max(corSearchRoi.xMaxMm, estObjRoi.xMaxMm);
                corSearchRoi.yMinMm = std::min(corSearchRoi.yMinMm, estObjRoi.yMinMm);
                corSearchRoi.yMaxMm = std::max(corSearchRoi.yMaxMm, estObjRoi.yMaxMm);
            } else if (scouts.ok && scouts.validZMaxMm > scouts.validZMinMm + 1e-3) {
                corZMm = std::clamp(workingManualRoi.centerZMm(), scouts.validZMinMm, scouts.validZMaxMm);
            }
        }

        // 4) Joint calibration stage: high-accuracy multi-Z vertical center (vCenterPx) -> horizontal COR
        //    Completely bypassed in AcquisitionGeometryDirect and ManualFixed modes (zero image search!),
        //    and delegated to session-native finalization for ctstudio-recon-session/v1 archives.
        item.corZMm = corZMm;
        if (runAutoSearch && !info.isSessionV1Archive) {
            item.state = BatchQueueItemState::CalibratingCor;
            if (itemUpdatedCb) itemUpdatedCb(idx, item);
            emitProgress(BatchQueueItemState::CalibratingCor,
                         QStringLiteral("High-accuracy multi-Z vertical center (vCenterPx) calibration..."));

            VCenterSearchOptions vOpts;
            vOpts.allowProjectionSeed = true;
            vOpts.fullResolutionFinePass = options.useHighestAccuracyCor;
            ++item.vCenterSearchCalls;
            const VCenterSearchResult vRes = calibrateVerticalCenter(
                *backend, info, geom, corSearchRoi, dfCache.darkPixels, dfCache.airPixels, vOpts,
                itemHwProfile, cancelFlag,
                [&](const ReconProgress &p) { emitProgress(BatchQueueItemState::CalibratingCor, p.stageText, p); });

            if (cancelFlag && cancelFlag->load()) {
                item.state = BatchQueueItemState::Canceled;
                item.errorText = QStringLiteral("Canceled");
                summary.canceled = true;
                item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
                if (itemUpdatedCb) itemUpdatedCb(idx, item);
                helical::clearHelicalProjectionCache();
                continue;
            }
            if (vRes.ok && vRes.applied && std::isfinite(vRes.bestVCenterPx)) {
                const double oldV = geom.vCenterPx;
                const double dz = vCenterDeltaZMm(geom, oldV, vRes.bestVCenterPx);
                geom.vCenterPx = vRes.bestVCenterPx;
                corZMm += dz;
                item.corZMm = corZMm;
                corSearchRoi.zMinMm += dz;
                corSearchRoi.zMaxMm += dz;
                fullFovRoi = computeGeometryFullFovRoi(geom);
                if (!item.autoRoi) {
                    workingManualRoi.zMinMm += dz;
                    workingManualRoi.zMaxMm += dz;
                }
                if (std::abs(vRes.bestVCenterPx - oldV) >= 0.5 && (item.autoRoi || static_cast<bool>(previewCb))) {
                    scouts = backend->buildOrthogonalScouts(info, geom, dfCache.darkPixels, dfCache.airPixels, cancelFlag);
                }
            }
            item.calibratedVCenterPx = geom.vCenterPx;

            emitProgress(BatchQueueItemState::CalibratingCor, QStringLiteral("High-accuracy two-stage COR calibration..."));
            CorSearchOptions corOpts = options.corTemplate;
            corOpts.zMm = corZMm;
            corOpts.manualCenterPx =
                (vRes.ok && std::abs(geom.txOffset.effectiveTauMm()) < 1e-3 &&
                 std::abs(vRes.coarseUCorUsedPx - geom.uCorPx) > 15.0)
                    ? vRes.coarseUCorUsedPx
                    : geom.uCorPx;
            if (options.useHighestAccuracyCor) {
                corOpts.useProjectionCoarseInit = true;
                const double safeMaxHalf = std::max(4.0, 0.20 * static_cast<double>(geom.detCols));
                const double desiredCoarseHalf = std::max(28.0, corOpts.coarseHalfRangePx);
                corOpts.coarseHalfRangePx = std::min(desiredCoarseHalf, safeMaxHalf);
                corOpts.coarseStepPx = std::min(2.0, std::max(0.5, corOpts.coarseStepPx));
                corOpts.fineHalfRangePx = std::min(std::max(3.0, corOpts.fineHalfRangePx), safeMaxHalf * 0.5);
                corOpts.fineStepPx = std::min(0.25, std::max(0.1, corOpts.fineStepPx));
                corOpts.previewBinFactor = 1; // Full 1x resolution for highest accuracy!
            }

            // Always calibrate COR on the full-FOV ROI unioned with scout-detected XY bounds
            // so asymmetric/off-center parts are never clipped during COR optimization.
            ++item.corSearchCalls;
            const CorSearchResult corRes = backend->calibrateCor(
                info, geom, corSearchRoi, dfCache.darkPixels, dfCache.airPixels, corOpts,
                itemHwProfile, cancelFlag,
                [&](const ReconProgress &p) { emitProgress(BatchQueueItemState::CalibratingCor, p.stageText, p); });

            if (cancelFlag && cancelFlag->load()) {
                item.state = BatchQueueItemState::Canceled;
                item.errorText = QStringLiteral("Canceled");
                summary.canceled = true;
                item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
                if (itemUpdatedCb) itemUpdatedCb(idx, item);
                helical::clearHelicalProjectionCache();
                continue;
            }

            if (corRes.ok && std::isfinite(corRes.bestCorPx)) {
                geom.uCorPx = corRes.bestCorPx;
                item.calibratedCorPx = corRes.bestCorPx;
                item.centerSourceText = QStringLiteral("Auto image-calibrated -> u=%1 px, v=%2 px")
                                            .arg(geom.uCorPx, 0, 'f', 2)
                                            .arg(geom.vCenterPx, 0, 'f', 2);
            } else if (options.fallbackToHeaderCorOnFailure) {
                item.calibratedCorPx = geom.uCorPx;
                item.usedFallbackCor = true;
                item.centerSourceText = QStringLiteral("Fallback header center -> u=%1 px, v=%2 px")
                                            .arg(geom.uCorPx, 0, 'f', 2)
                                            .arg(geom.vCenterPx, 0, 'f', 2);
            } else {
                item.state = BatchQueueItemState::Failed;
                item.errorText = corRes.errorText.isEmpty() ? QStringLiteral("COR calibration failed") : corRes.errorText;
                item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
                ++summary.failedItems;
                ++processedEnabled;
                if (itemUpdatedCb) itemUpdatedCb(idx, item);
                helical::clearHelicalProjectionCache();
                continue;
            }
        } else if (!useAcqDirect && !runAutoSearch) {
            if (item.manualCorPx > 0.01 && std::isfinite(item.manualCorPx)) {
                geom.uCorPx = item.manualCorPx;
            }
            item.calibratedCorPx = geom.uCorPx;
            item.calibratedVCenterPx = geom.vCenterPx;
            item.centerSourceText = QStringLiteral("Manual fixed -> u=%1 px, v=%2 px")
                                        .arg(geom.uCorPx, 0, 'f', 2)
                                        .arg(geom.vCenterPx, 0, 'f', 2);
        }

        // 5) Final ROI: either COR-aligned 4-angle expanded auto ROI or local working manual ROI
        ReconRoiBox finalRoi;
        if (item.autoRoi) {
            finalRoi = computeExpandedFourAngleRoi(
                scouts, fullFovRoi, geom.uCorPx, options.expandXYFrac, options.expandZFrac, nullptr, &geom);
        } else {
            finalRoi = workingManualRoi;
            if (finalRoi.widthMm() <= 1e-4 || finalRoi.heightMm() <= 1e-4 || finalRoi.depthMm() <= 1e-4) {
                item.state = BatchQueueItemState::Failed;
                item.errorText = QStringLiteral("Invalid manual ROI dimensions");
                item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
                ++summary.failedItems;
                ++processedEnabled;
                if (itemUpdatedCb) itemUpdatedCb(idx, item);
                helical::clearHelicalProjectionCache();
                continue;
            }
        }
        item.usedRoi = finalRoi;
        const int nx = finalRoi.nx(geom.voxelWidthMm);
        const int ny = finalRoi.ny(geom.voxelWidthMm);
        const int nz = finalRoi.nz(geom.voxelHeightMm);
        item.totalSlices = nz;
        item.volumeDimsText = QStringLiteral("%1×%2×%3").arg(nx).arg(ny).arg(nz);

        // Live center-slice preview callback for unattended operator inspection
        const SessionV1ExpectedIdentity activeNonV1Id =
            confirmedId.hasExpectation()
                ? confirmedId
                : SessionV1ExpectedIdentity{QString(), QString(), ExpectedDatasetKind::ConfirmedNonV1};
        if (previewCb && dfCache.key.valid &&
            (info.isSessionV1Archive || verifyDatasetIdentityOnDisk(item.inputDir, info.directory, activeNonV1Id, nullptr))) {
            const ReconSliceResult centerSlice = backend->reconstructSingleSlice(
                info, geom, finalRoi, dfCache.darkPixels, dfCache.airPixels,
                corZMm, itemHwProfile, cancelFlag, nullptr);
            if (centerSlice.ok) {
                previewCb(idx, centerSlice, scouts, finalRoi, geom.uCorPx);
            }
        }

        // Check cancellation BEFORE creating output directory or writing recon_metadata.json
        if (cancelFlag && cancelFlag->load()) {
            item.state = BatchQueueItemState::Canceled;
            item.errorText = QStringLiteral("Canceled");
            summary.canceled = true;
            item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();
            if (itemUpdatedCb) itemUpdatedCb(idx, item);
            helical::clearHelicalProjectionCache();
            continue;
        }

        // 6) Full volume slab reconstruction & resume-safe export
        //    For ctstudio-recon-session/v1 archives, ALWAYS enforce the standard session finalization
        //    pipeline (final manifest, per-frame SHA-256, pose trust, TX drift, stationCalibrated,
        //    effectiveAirI0, and TX/ROI coverage) regardless of centerPolicy!
        item.state = BatchQueueItemState::Reconstructing;
        if (itemUpdatedCb) itemUpdatedCb(idx, item);
        emitProgress(BatchQueueItemState::Reconstructing, QStringLiteral("Reconstructing full volume..."));

        ReconExportOptions expOpts = options.exportTemplate;
        expOpts.outputDir = item.outputDir;
        expOpts.backend = itemBackendKind;

        ReconBatchResult batchRes;
        if (info.isSessionV1Archive) {
            const SessionV1ExpectedIdentity expId =
                confirmedId.hasExpectation() ? confirmedId : SessionV1ExpectedIdentity{info.sessionV1RunId, info.sessionV1Sha256};
            const SessionV1ExportOutcome v1Out = exportSessionV1OfficialVolume(
                info.sessionV1RootDir, geom, finalRoi, expOpts, itemHwProfile, cancelFlag,
                [&](const ReconProgress &p) { emitProgress(BatchQueueItemState::Reconstructing, p.stageText, p); },
                expId);
            batchRes = v1Out.batchResult;
            if (v1Out.effectiveUCorPx > 0.0 || v1Out.batchResult.ok) {
                item.calibratedCorPx = v1Out.effectiveUCorPx;
                item.calibratedVCenterPx = v1Out.effectiveVCenterPx;
            }
            if (!v1Out.centerSourceText.isEmpty()) item.centerSourceText = v1Out.centerSourceText;
            item.vCenterSearchCalls = v1Out.vCenterSearchCalls;
            item.corSearchCalls = v1Out.corSearchCalls;
            item.axialRayReachMinMm = v1Out.coverage.axialRayReachMinMm;
            item.axialRayReachMaxMm = v1Out.coverage.axialRayReachMaxMm;
            item.uncoveredSliceCount = v1Out.coverage.uncoveredSliceCount;
            item.coverageSummaryText = v1Out.coverageNote;
        } else {
            batchRes = reconstructNonV1VolumeWithIdentityGuard(
                *backend, item.inputDir, info, geom, finalRoi, dfCache.darkPixels, dfCache.airPixels, expOpts,
                itemHwProfile, options.hardwareOverrides, confirmedId, cancelFlag,
                [&](const ReconProgress &p) { emitProgress(BatchQueueItemState::Reconstructing, p.stageText, p); });
        }

        item.slicesWritten = batchRes.slicesWritten;
        item.slicesSkipped = batchRes.slicesSkipped;
        item.totalSlices = batchRes.ok ? (batchRes.totalSlices > 0 ? batchRes.totalSlices : nz) : batchRes.totalSlices;
        item.backendUsed = batchRes.backendUsed;
        item.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tItem0).count();

        if (batchRes.canceled) {
            item.state = BatchQueueItemState::Canceled;
            item.errorText = QStringLiteral("Canceled (%1 slices saved)").arg(item.slicesWritten + item.slicesSkipped);
            summary.canceled = true;
        } else if (batchRes.ok) {
            item.state = BatchQueueItemState::Completed;
            const QString corTag = useAcqDirect ? QStringLiteral(" (acq-geom)")
                                                : (!item.autoCor ? QStringLiteral(" (manual)")
                                                                 : (item.usedFallbackCor ? QStringLiteral(" (hdr)") : QString()));
            item.summaryText = QStringLiteral("COR=%1 px%2 · %3/%4 slices · %5s")
                                   .arg(item.calibratedCorPx, 0, 'f', 2)
                                   .arg(corTag)
                                   .arg(item.slicesWritten).arg(item.totalSlices)
                                   .arg(item.elapsedSec, 0, 'f', 1);
            ++summary.completedItems;
            if (cancelFlag && cancelFlag->load()) summary.canceled = true;
        } else {
            item.state = BatchQueueItemState::Failed;
            item.errorText = batchRes.errorText.isEmpty() ? QStringLiteral("Batch export failed") : batchRes.errorText;
            ++summary.failedItems;
            if (cancelFlag && cancelFlag->load()) summary.canceled = true;
        }
        ++processedEnabled;
        if (itemUpdatedCb) itemUpdatedCb(idx, item);

        // Always flush projection cache between scans to prevent cross-scan host RAM accumulation
        helical::clearHelicalProjectionCache();
    }

    summary.totalElapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tQueue0).count();
    summary.items = std::move(items);

    // Write atomic batch_recon_summary.json into unified root (or first item's parent dir in SiblingDirectory mode)
    QString summaryDir = (options.outputMode == BatchQueueOutputMode::UnifiedRoot)
                             ? options.unifiedOutputRoot.trimmed()
                             : QString();
    if (summaryDir.isEmpty()) {
        for (const auto &it : summary.items) {
            if (!it.outputDir.isEmpty()) {
                summaryDir = QFileInfo(it.outputDir).dir().absolutePath();
                break;
            }
        }
    }
    if (!summaryDir.isEmpty()) {
        const QString jsonPath = QDir(summaryDir).filePath(QStringLiteral("batch_recon_summary.json"));
        QString jErr;
        if (writeBatchQueueSummaryJson(jsonPath, summary, &jErr)) {
            summary.summaryJsonPath = jsonPath;
        } else {
            ct::logging::warn("recon.batch_queue", "Failed to write batch_recon_summary.json: {}", jErr.toStdString());
        }
    }

    storeBatchQueueDiagnosticSnapshot(summary);
    ct::logging::info("recon.batch_queue",
                      "Batch queue finished: completed={}/{} failed={} skipped={} canceled={} elapsed={:.1f}s",
                      summary.completedItems, summary.enabledItems, summary.failedItems,
                      summary.skippedItems, summary.canceled, summary.totalElapsedSec);
    return summary;
}

QJsonObject lastBatchQueueDiagnosticSnapshot() {
    std::lock_guard<std::mutex> lk(g_lastBatchDiagMtx);
    return g_lastBatchDiagSnapshot;
}

} // namespace ct::recon
