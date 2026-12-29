#include "processing/recon/ReconSessionExportBridge.h"

#include "processing/recon/HelicalIncrementalSession.h"
#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/ReconProjectionSource.h"

#include <QDir>

#include <chrono>
#include <cmath>
#include <memory>

namespace ct::recon {

SessionV1ExportOutcome exportSessionV1OfficialVolume(
    const QString &sessionRootDir,
    const ReconGeometry &requestedGeom,
    const ReconRoiBox &roi,
    const ReconExportOptions &exportOpts,
    HardwareProfile hardwareProfile,
    const std::atomic<bool> *cancelFlag,
    const ProgressCallback &progressCb) {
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
        out.batchResult.ok = false;
        out.batchResult.errorText = err.isEmpty() ? QStringLiteral("Failed to open v1 scan session") : err;
        out.batchResult.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return out;
    }

    const ReconSessionHeader hdr = src->header();
    IncrementalSessionOptions sOpts;
    sOpts.exportOpts = exportOpts;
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

} // namespace ct::recon
