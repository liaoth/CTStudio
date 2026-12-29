#include "processing/recon/ReconSessionExportBridge.h"

#include "processing/recon/HelicalIncrementalSession.h"
#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/ReconProjectionSource.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonObject>

#include <chrono>
#include <cmath>
#include <memory>

namespace ct::recon {

namespace {

bool checkHeaderAgainstExpectedIdentity(const ReconSessionHeader &hdr,
                                        const SessionV1ExpectedIdentity &expected,
                                        QString *outError) {
    if (!expected.hasExpectation()) return true;
    const bool runIdMismatch = !expected.runId.trimmed().isEmpty() && hdr.runId != expected.runId;
    const bool shaMismatch = !expected.scanSessionSha256.trimmed().isEmpty() &&
                             hdr.rawSessionSha256.compare(expected.scanSessionSha256, Qt::CaseInsensitive) != 0;
    if (!runIdMismatch && !shaMismatch) return true;
    if (outError) {
        *outError = QStringLiteral(
            "Loaded v1 archive identity changed on disk (expected runId='%1', actual='%2', header SHA-256 mismatch=%3); "
            "refusing stale operation — please reload the directory first")
                        .arg(expected.runId, hdr.runId, shaMismatch ? QStringLiteral("true") : QStringLiteral("false"));
    }
    return false;
}

QString detectSessionV1RootDir(const QString &inputDir, const QString &scanDir) {
    const QString cleanIn = QDir::cleanPath(inputDir.trimmed());
    if (!cleanIn.isEmpty() && CommittedStreamProjectionSource::isSessionV1Directory(cleanIn)) {
        return cleanIn;
    }
    const QString cleanScan = QDir::cleanPath(scanDir.trimmed());
    if (!cleanScan.isEmpty()) {
        if (CommittedStreamProjectionSource::isSessionV1Directory(cleanScan)) {
            return cleanScan;
        }
        QDir up(cleanScan);
        if (up.cdUp() && CommittedStreamProjectionSource::isSessionV1Directory(up.absolutePath())) {
            return QDir::cleanPath(up.absolutePath());
        }
    }
    if (!cleanIn.isEmpty()) {
        // Mirror ReconDatasetIO::resolveProjectionDir: when inputDir directly holds projection files
        // (e.g. <scan>/Projections), scan_session.json resides in its parent directory.
        const QDir d(cleanIn);
        const QStringList files = d.entryList(QDir::Files | QDir::Readable, QDir::NoSort);
        bool hasDirectProj = false;
        for (const QString &fn : files) {
            const QString lo = fn.toLower();
            if (lo.endsWith(QStringLiteral(".rvct")) || lo.endsWith(QStringLiteral(".tif")) ||
                lo.endsWith(QStringLiteral(".tiff")) || lo.endsWith(QStringLiteral(".raw")) ||
                lo.endsWith(QStringLiteral(".bin")) || lo.endsWith(QStringLiteral(".img")) ||
                lo.endsWith(QStringLiteral(".dat"))) {
                hasDirectProj = true;
                break;
            }
        }
        if (hasDirectProj) {
            QDir up(cleanIn);
            if (up.cdUp() && CommittedStreamProjectionSource::isSessionV1Directory(up.absolutePath())) {
                return QDir::cleanPath(up.absolutePath());
            }
        }
    }
    return {};
}

} // namespace

bool verifySessionV1IdentityOnDisk(const QString &sessionRootDir,
                                   const SessionV1ExpectedIdentity &expectedIdentity,
                                   QString *outError) {
    if (expectedIdentity.effectiveKind() != ExpectedDatasetKind::ConfirmedSessionV1) return true;
    auto src = std::make_shared<CommittedStreamProjectionSource>(
        PrincipalPointResolutionMode::AllowRawSizeMidpointFallback);
    QString err;
    if (!src->open(sessionRootDir, &err)) {
        if (outError) {
            *outError = QStringLiteral("Archive on disk is no longer readable (%1); please reload").arg(err);
        }
        return false;
    }
    return checkHeaderAgainstExpectedIdentity(src->header(), expectedIdentity, outError);
}

bool verifyDatasetIdentityOnDisk(const QString &inputDir,
                                 const QString &scanDir,
                                 const SessionV1ExpectedIdentity &expectedIdentity,
                                 QString *outError) {
    const ExpectedDatasetKind kind = expectedIdentity.effectiveKind();
    if (kind == ExpectedDatasetKind::Unconfirmed) return true;

    const QString v1Root = detectSessionV1RootDir(inputDir, scanDir);
    if (kind == ExpectedDatasetKind::ConfirmedNonV1) {
        if (!v1Root.isEmpty()) {
            if (outError) {
                *outError = QStringLiteral(
                    "Dataset on disk changed from non-v1 to a ctstudio-recon-session/v1 manifest (%1); "
                    "refusing stale operation — please reload and re-confirm")
                                .arg(v1Root);
            }
            return false;
        }
        return true;
    }

    // ConfirmedSessionV1
    if (v1Root.isEmpty()) {
        if (outError) {
            *outError = QStringLiteral(
                "Loaded v1 archive manifest scan_session.json is missing on disk (%1); "
                "refusing stale operation — please reload")
                            .arg(inputDir);
        }
        return false;
    }
    return verifySessionV1IdentityOnDisk(v1Root, expectedIdentity, outError);
}

bool verifyScannedDatasetV1Identity(const ReconDatasetInfo &scannedInfo,
                                    const SessionV1ExpectedIdentity &expectedIdentity,
                                    QString *outError) {
    const ExpectedDatasetKind kind = expectedIdentity.effectiveKind();
    if (kind == ExpectedDatasetKind::Unconfirmed) return true;
    if (kind == ExpectedDatasetKind::ConfirmedNonV1) {
        if (scannedInfo.isSessionV1Archive) {
            if (outError) {
                *outError = QStringLiteral(
                    "Queued non-v1 dataset changed on disk to v1 archive (runId='%1'); "
                    "reload and re-confirm ROI")
                                .arg(scannedInfo.sessionV1RunId);
            }
            return false;
        }
        return true;
    }

    const bool runMismatch = !expectedIdentity.runId.trimmed().isEmpty() &&
                             (!scannedInfo.isSessionV1Archive || scannedInfo.sessionV1RunId != expectedIdentity.runId);
    const bool shaMismatch = !expectedIdentity.scanSessionSha256.trimmed().isEmpty() &&
                             (!scannedInfo.isSessionV1Archive ||
                              scannedInfo.sessionV1Sha256.compare(expectedIdentity.scanSessionSha256, Qt::CaseInsensitive) != 0);
    if (!runMismatch && !shaMismatch) return true;
    if (outError) {
        *outError = QStringLiteral(
            "Queued v1 archive identity changed on disk (expected runId='%1', actual='%2', header SHA-256 mismatch=%3); "
            "reload and re-confirm ROI")
                        .arg(expectedIdentity.runId,
                             scannedInfo.isSessionV1Archive ? scannedInfo.sessionV1RunId : QStringLiteral("<non-v1>"),
                             shaMismatch ? QStringLiteral("true") : QStringLiteral("false"));
    }
    return false;
}

SessionV1ExportOutcome exportSessionV1OfficialVolume(
    const QString &sessionRootDir,
    const ReconGeometry &requestedGeom,
    const ReconRoiBox &roi,
    const ReconExportOptions &exportOpts,
    HardwareProfile hardwareProfile,
    const std::atomic<bool> *cancelFlag,
    const ProgressCallback &progressCb,
    const SessionV1ExpectedIdentity &expectedIdentity) {
    SessionV1ExportOutcome out;
    const auto t0 = std::chrono::steady_clock::now();

    auto emitProg = [&](int cur, int total, const QString &stage) {
        if (!progressCb) return;
        ReconProgress p;
        p.completedSlices = cur;
        p.totalSlices = std::max(1, total);
        p.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        p.stageText = stage;
        progressCb(p);
    };

    const PrincipalPointResolutionMode ppMode =
        (requestedGeom.centerPolicy == ReconCenterPolicy::AcquisitionGeometryDirect)
            ? PrincipalPointResolutionMode::AllowRawSizeMidpointFallback
            : PrincipalPointResolutionMode::RequireExplicit;

    auto src = std::make_shared<CommittedStreamProjectionSource>(ppMode);
    QString err;
    if (!src->open(sessionRootDir, &err)) {
        if (expectedIdentity.hasExpectation()) {
            out.archiveIdentityMismatch = true;
        }
        out.batchResult.ok = false;
        out.batchResult.errorText = err.isEmpty() ? QStringLiteral("Failed to open v1 scan session") : err;
        out.batchResult.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return out;
    }

    const ReconSessionHeader hdr = src->header();
    if (!checkHeaderAgainstExpectedIdentity(hdr, expectedIdentity, &err)) {
        out.archiveIdentityMismatch = true;
        out.batchResult.ok = false;
        out.batchResult.errorText = err;
        out.batchResult.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return out;
    }
    IncrementalSessionOptions sOpts;
    sOpts.exportOpts = exportOpts;
    sOpts.allowZeroRayUncoveredSlices = exportOpts.allowZeroRayUncoveredSlices;
    sOpts.artifacts = requestedGeom.artifacts;
    sOpts.filterKernel = requestedGeom.filterKernel;
    sOpts.projectorModel = requestedGeom.projectorModel;
    sOpts.shortScanMode = requestedGeom.shortScanMode;
    if (std::isfinite(requestedGeom.voxelWidthMm) && requestedGeom.voxelWidthMm > 1e-6) {
        sOpts.voxelWidthOverrideMm = requestedGeom.voxelWidthMm;
    }
    if (std::isfinite(requestedGeom.voxelHeightMm) && requestedGeom.voxelHeightMm > 1e-6) {
        sOpts.voxelHeightOverrideMm = requestedGeom.voxelHeightMm;
    }
    sOpts.hardwareProfile = hardwareProfile;
    sOpts.centerPolicy = requestedGeom.centerPolicy;
    sOpts.allowUnverifiedPreview = false;
    sOpts.executeDeferredStage2InFinalize = true;
    if (requestedGeom.centerPolicy == ReconCenterPolicy::ManualFixed) {
        if (std::isfinite(requestedGeom.uCorPx) && requestedGeom.uCorPx >= 0.0) {
            sOpts.hasManualUCorOverride = true;
            sOpts.manualUCorOverridePx = requestedGeom.uCorPx;
        }
        if (std::isfinite(requestedGeom.vCenterPx)) {
            sOpts.hasManualVCenterOverride = true;
            sOpts.manualVCenterOverridePx = requestedGeom.vCenterPx;
        }
    }

    std::unique_ptr<IIncrementalReconSession> session;
    if (hdr.modality == ReconModality::Helical) {
        session = std::make_unique<HelicalIncrementalReconSession>();
        out.batchResult.backendUsed = QStringLiteral("SessionV1-Helical");
    } else if (hdr.modality == ReconModality::ConeBeam) {
        session = std::make_unique<LeapIncrementalReconSession>();
        out.batchResult.backendUsed = QStringLiteral("SessionV1-LEAP");
    } else {
        out.batchResult.ok = false;
        out.batchResult.errorText = QStringLiteral("Session v1 official export supports ConeBeam/TX/Helical modalities");
        return out;
    }

    emitProg(0, 100, QStringLiteral("Opening v1 session & checking calibration/integrity..."));
    if (!session->open(src, roi, sOpts, &err)) {
        out.batchResult.ok = false;
        out.batchResult.errorText = err.isEmpty() ? QStringLiteral("Failed to initialize v1 session") : err;
        out.batchResult.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return out;
    }

    if (session->state() == SessionRunState::WaitingForCalibrationScale) {
        const auto pw = session->pendingWork();
        out.batchResult.ok = false;
        out.batchResult.errorText =
            pw.reasons.isEmpty()
                ? QStringLiteral("Official export rejected: missing valid intensity calibrationScale.effectiveAirI0")
                : pw.reasons.join(QStringLiteral("; "));
        out.batchResult.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return out;
    }

    emitProg(25, 100, QStringLiteral("Processing committed v1 projections..."));
    const IncrementalStepResult st = session->stepIncremental(cancelFlag);
    if (cancelFlag && cancelFlag->load()) {
        out.batchResult.ok = false;
        out.batchResult.canceled = true;
        out.batchResult.errorText = QStringLiteral("Canceled");
        out.batchResult.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return out;
    }
    if (!st.ok || st.state == SessionRunState::Conflict || st.state == SessionRunState::Failed ||
        st.state == SessionRunState::MemoryInsufficient) {
        out.batchResult.ok = false;
        out.batchResult.errorText =
            !st.errorText.isEmpty()
                ? st.errorText
                : (!st.pendingWork.reasons.isEmpty()
                       ? st.pendingWork.reasons.join(QStringLiteral("; "))
                       : QStringLiteral("Session v1 step failed (%1)").arg(sessionRunStateToString(st.state)));
        out.batchResult.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return out;
    }

    emitProg(75, 100, QStringLiteral("Finalizing & verifying v1 manifest, poses, SHA-256 & coverage..."));
    const IncrementalFinalizeResult fin = session->finalizeAndVerify(cancelFlag);
    out.batchResult.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    out.coverage = fin.coverage;
    out.coverageNote = formatCoverageDiagnosticNote(fin.coverage, sOpts.allowZeroRayUncoveredSlices,
                                                    !fin.ok || !fin.publishable);
    out.centerSource = fin.progress.corRecord.centerSource;
    out.centerSourceText = fin.progress.corRecord.note;
    out.vCenterSearchCalls = fin.progress.corRecord.vCenterSearchInvocationCount;
    out.corSearchCalls = fin.progress.corRecord.autoCorSearchInvocationCount;
    out.effectiveUCorPx = hdr.detector.principalPointOutputX + fin.progress.corRecord.solvedCorResidualPx;
    out.effectiveVCenterPx = (sOpts.centerPolicy == ReconCenterPolicy::ManualFixed && sOpts.hasManualVCenterOverride)
                                 ? sOpts.manualVCenterOverridePx
                                 : hdr.detector.principalPointOutputY;

    if (cancelFlag && cancelFlag->load()) {
        out.batchResult.ok = false;
        out.batchResult.canceled = true;
        out.batchResult.errorText = QStringLiteral("Canceled");
        return out;
    }
    if (!fin.ok || !fin.publishable || fin.exportedSlices <= 0) {
        out.batchResult.ok = false;
        out.batchResult.slicesWritten = 0;
        out.batchResult.slicesSkipped = 0;
        out.batchResult.totalSlices = 0;
        if (!fin.errorText.isEmpty()) {
            out.batchResult.errorText = fin.errorText;
        } else if (!fin.pendingWork.reasons.isEmpty()) {
            out.batchResult.errorText = fin.pendingWork.reasons.join(QStringLiteral("; "));
        } else {
            out.batchResult.errorText = QStringLiteral("Official export rejected: v1 session is not publishable");
        }
        return out;
    }

    out.batchResult.ok = true;
    out.batchResult.slicesWritten = fin.exportedSlices;
    out.batchResult.slicesSkipped = 0;
    out.batchResult.totalSlices = fin.exportedSlices;
    out.batchResult.usedFloatMin = fin.quantizationFloatMin;
    out.batchResult.usedFloatMax = fin.quantizationFloatMax;
    out.batchResult.metadataJsonPath = fin.metadataJsonPath;
    emitProg(100, 100, QStringLiteral("Official v1 export verified & completed"));
    return out;
}

void applySharedTemplatePreservingScanHardware(const ReconGeometry &sharedTemplate,
                                               const ReconDatasetInfo &targetProbe,
                                               ReconGeometry *dstGeom,
                                               bool preserveVoxelAndManualCenter) {
    if (!dstGeom) return;
    if (targetProbe.valid && targetProbe.isSessionV1Archive) {
        // Immutable v1 archive: preserve ALL per-scan hardware/acquisition geometry (TX, offsetScan,
        // modality, detector dims/pitch, SOD/SDD, angles, verticalFlip, raw format) and copy ONLY
        // shared reconstruction recipe settings (centerPolicy, filterKernel, projector, shortScan, artifacts).
        ReconGeometry g = targetProbe.detectedGeometry;
        g.centerPolicy = sharedTemplate.centerPolicy;
        g.filterKernel = sharedTemplate.filterKernel;
        g.projectorModel = sharedTemplate.projectorModel;
        g.shortScanMode = sharedTemplate.shortScanMode;
        g.artifacts = sharedTemplate.artifacts;
        if (preserveVoxelAndManualCenter) {
            if (std::isfinite(sharedTemplate.voxelWidthMm) && sharedTemplate.voxelWidthMm > 1e-6) {
                g.voxelWidthMm = sharedTemplate.voxelWidthMm;
            }
            if (std::isfinite(sharedTemplate.voxelHeightMm) && sharedTemplate.voxelHeightMm > 1e-6) {
                g.voxelHeightMm = sharedTemplate.voxelHeightMm;
            }
            if (sharedTemplate.centerPolicy == ReconCenterPolicy::ManualFixed) {
                if (std::isfinite(sharedTemplate.uCorPx) && sharedTemplate.uCorPx >= 0.0) {
                    g.uCorPx = sharedTemplate.uCorPx;
                }
                if (std::isfinite(sharedTemplate.vCenterPx)) {
                    g.vCenterPx = sharedTemplate.vCenterPx;
                }
            }
        }
        *dstGeom = std::move(g);
        return;
    }

    ReconGeometry g = sharedTemplate;
    if (targetProbe.valid) {
        // Recover per-scan independent TX stage offset & scan-kind offsetScan from the target archive!
        g.txOffset = targetProbe.detectedGeometry.txOffset;
        const bool targetHasTx = g.txOffset.enabled || std::abs(g.txOffset.mechanicalOffsetMm()) > 1e-6;
        if (targetHasTx) {
            g.offsetScan = true;
        } else if (targetProbe.hasMetadataFile) {
            g.offsetScan = targetProbe.detectedGeometry.offsetScan;
        } else if (sharedTemplate.txOffset.enabled || std::abs(sharedTemplate.txOffset.mechanicalOffsetMm()) > 1e-6) {
            // Do not leak a TX scan's auto-enabled offsetScan flag onto a non-TX circular scan.
            g.offsetScan = false;
        }
        if (targetProbe.hasMetadataFile) {
            g.modality = targetProbe.detectedGeometry.modality;
            g.detRows = targetProbe.detectedGeometry.detRows;
            g.detCols = targetProbe.detectedGeometry.detCols;
            g.totalFrames = static_cast<int>(targetProbe.framePaths.size());
            g.uCorPx = targetProbe.detectedGeometry.uCorPx;
            g.vCenterPx = targetProbe.detectedGeometry.vCenterPx;
        }
    } else {
        g.txOffset = TxOffsetConfig{};
        if (sharedTemplate.txOffset.enabled || std::abs(sharedTemplate.txOffset.mechanicalOffsetMm()) > 1e-6) {
            g.offsetScan = false;
        }
    }
    *dstGeom = std::move(g);
}

void appendCoverageMetadataJson(QJsonObject *meta, const RoiValidReconCoverage &cov) {
    if (!meta) return;
    meta->insert(QStringLiteral("rotationAxisInsideRoi"), cov.rotationAxisInsideRoi);
    meta->insert(QStringLiteral("txOverlapPx"), cov.txOverlapPx);
    meta->insert(QStringLiteral("zValidMinMm"), cov.zValidMinMm);
    meta->insert(QStringLiteral("zValidMaxMm"), cov.zValidMaxMm);
    meta->insert(QStringLiteral("axialRayReachMinMm"), cov.axialRayReachMinMm);
    meta->insert(QStringLiteral("axialRayReachMaxMm"), cov.axialRayReachMaxMm);
    meta->insert(QStringLiteral("requestedSliceCount"), cov.requestedSliceCount);
    meta->insert(QStringLiteral("coveredSliceCount"), cov.coveredSliceCount);
    meta->insert(QStringLiteral("uncoveredSliceCount"), cov.uncoveredSliceCount);
    meta->insert(QStringLiteral("uncoveredBottomSliceCount"), cov.uncoveredBottomSliceCount);
    meta->insert(QStringLiteral("uncoveredTopSliceCount"), cov.uncoveredTopSliceCount);
    meta->insert(QStringLiteral("partialConeEdgeCoverage"), cov.partialConeEdgeCoverage);
    if (!cov.warnings.isEmpty()) {
        QJsonArray wArr;
        for (const QString &w : cov.warnings) wArr.append(w);
        meta->insert(QStringLiteral("coverageWarnings"), wArr);
    }
}

QString formatCoverageDiagnosticNote(const RoiValidReconCoverage &cov,
                                     bool zeroRaySlicesExplicitlyAllowed,
                                     bool publishRejected) {
    if (cov.requestedSliceCount > 0 && cov.coveredSliceCount <= 0) {
        return QStringLiteral("Coverage: 0/%1 slices covered (outside ray-reachable Z [%2,%3] mm; publish rejected)")
            .arg(cov.requestedSliceCount)
            .arg(cov.axialRayReachMinMm, 0, 'f', 2).arg(cov.axialRayReachMaxMm, 0, 'f', 2);
    }
    if (cov.uncoveredSliceCount > 0) {
        const QString disposition = (zeroRaySlicesExplicitlyAllowed && !publishRejected)
                                        ? QStringLiteral("explicitly allowed")
                                        : QStringLiteral("publish rejected");
        return QStringLiteral("Coverage: %1/%2 zero-ray slices outside ray-reachable Z [%3,%4] mm (%5)")
            .arg(cov.uncoveredSliceCount).arg(cov.requestedSliceCount)
            .arg(cov.axialRayReachMinMm, 0, 'f', 2).arg(cov.axialRayReachMaxMm, 0, 'f', 2)
            .arg(disposition);
    }
    if (cov.partialConeEdgeCoverage) {
        return QStringLiteral("Coverage: partial cone-beam edge outside [%1,%2] mm (ray-reachable [%3,%4] mm)")
            .arg(cov.zValidMinMm, 0, 'f', 2).arg(cov.zValidMaxMm, 0, 'f', 2)
            .arg(cov.axialRayReachMinMm, 0, 'f', 2).arg(cov.axialRayReachMaxMm, 0, 'f', 2);
    }
    return QString();
}

} // namespace ct::recon
