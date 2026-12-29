#include "processing/recon/ReconSessionExportBridge.h"

#include "processing/helical/OfflineSlabLedger.h"
#include "processing/recon/HelicalIncrementalSession.h"
#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconProjectionSource.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUuid>

#include <chrono>
#include <cmath>
#include <memory>
#include <unordered_set>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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
    auto probeDirWithSharedResolver = [](const QString &rawDir) -> QString {
        const QString clean = QDir::cleanPath(rawDir.trimmed());
        if (clean.isEmpty()) return {};
        if (CommittedStreamProjectionSource::isSessionV1Directory(clean)) return clean;
        for (bool forceRaw : {false, true}) {
            QString metaDir;
            const QString projDir = resolveProjectionDir(clean, forceRaw, &metaDir);
            if (!metaDir.isEmpty() && CommittedStreamProjectionSource::isSessionV1Directory(metaDir)) {
                return QDir::cleanPath(metaDir);
            }
            if (!projDir.isEmpty() && CommittedStreamProjectionSource::isSessionV1Directory(projDir)) {
                return QDir::cleanPath(projDir);
            }
        }
        return {};
    };
    if (const QString r = probeDirWithSharedResolver(inputDir); !r.isEmpty()) return r;
    return probeDirWithSharedResolver(scanDir);
}

QString sliceTiffPath(const QString &dir, const QString &prefix, int index) {
    return QDir(dir).filePath(QStringLiteral("%1%2.tiff").arg(prefix).arg(index, 5, 10, QLatin1Char('0')));
}

bool moveReplaceFile(const QString &srcPath, const QString &dstPath, QString *outError) {
#ifdef Q_OS_WIN
    const std::wstring wSrc = QDir::toNativeSeparators(srcPath).toStdWString();
    const std::wstring wDst = QDir::toNativeSeparators(dstPath).toStdWString();
    if (::MoveFileExW(wSrc.c_str(), wDst.c_str(), MOVEFILE_REPLACE_EXISTING) != 0) {
        return true;
    }
    if (outError) {
        *outError = QStringLiteral("MoveFileExW failed (%1 -> %2, err=%3)")
                        .arg(srcPath, dstPath)
                        .arg(static_cast<unsigned long>(::GetLastError()));
    }
    return false;
#else
    if (QFileInfo::exists(dstPath) && !QFile::remove(dstPath)) {
        if (outError) *outError = QStringLiteral("Failed to replace existing file: %1").arg(dstPath);
        return false;
    }
    if (!QFile::rename(srcPath, dstPath)) {
        if (outError) *outError = QStringLiteral("Failed to rename %1 -> %2").arg(srcPath, dstPath);
        return false;
    }
    return true;
#endif
}

bool writeBytesAtomic(const QString &dstPath, const QByteArray &bytes, QString *outError) {
    const QString tmpPath =
        QStringLiteral("%1.tmp.%2").arg(dstPath, QUuid::createUuid().toString(QUuid::Id128).left(12));
    QFile f(tmpPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (outError) *outError = QStringLiteral("Failed to open temp file for atomic write: %1").arg(tmpPath);
        return false;
    }
    if (f.write(bytes) != bytes.size() || !f.flush()) {
        f.close();
        QFile::remove(tmpPath);
        if (outError) *outError = QStringLiteral("Failed to write temp file: %1").arg(tmpPath);
        return false;
    }
    f.close();
    if (!moveReplaceFile(tmpPath, dstPath, outError)) {
        QFile::remove(tmpPath);
        return false;
    }
    return true;
}

bool publishStagedMetadataJson(const QString &stageMetaPath,
                               const QString &officialOutDir,
                               const QString &officialMetaPath,
                               QString *outError) {
    QFile f(stageMetaPath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (outError) *outError = QStringLiteral("Failed to read staged metadata: %1").arg(stageMetaPath);
        return false;
    }
    const QByteArray raw = f.readAll();
    f.close();
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &pe);
    if (pe.error == QJsonParseError::NoError && doc.isObject()) {
        QJsonObject obj = doc.object();
        if (obj.contains(QStringLiteral("outputDir"))) {
            // Rewrite Helical schema v4 outputDir from stage dir to official output dir.
            obj.insert(QStringLiteral("outputDir"), officialOutDir);
            if (!helical::writeMetadataJsonAtomic(officialMetaPath, obj, outError)) return false;
            QFile::remove(stageMetaPath);
            return true;
        }
    }
    return moveReplaceFile(stageMetaPath, officialMetaPath, outError);
}

bool hasPriorOwnedArtifacts(const QString &outputDir, const QString &filePrefix) {
    const QDir d(outputDir);
    if (!d.exists()) return false;
    if (QFileInfo::exists(d.filePath(QStringLiteral("recon_metadata.json")))) return true;
    const QString pat = QStringLiteral("%1*.tif*").arg(filePrefix);
    return !d.entryList({pat}, QDir::Files).isEmpty();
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

ReconBatchResult reconstructNonV1VolumeWithIdentityGuard(
    IReconBackend &backend,
    const QString &inputDir,
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    const ReconExportOptions &exportOpts,
    HardwareProfile profile,
    const HardwareOverrides &overrides,
    const SessionV1ExpectedIdentity &expectedIdentity,
    const std::atomic<bool> *cancelFlag,
    const ProgressCallback &progressCb,
    bool *outIdentityMismatch) {
    ReconBatchResult res;
    const QString officialOutDir = exportOpts.outputDir;
    res.outputDir = officialOutDir;
    if (outIdentityMismatch) *outIdentityMismatch = false;

    const SessionV1ExpectedIdentity effId =
        expectedIdentity.hasExpectation()
            ? expectedIdentity
            : SessionV1ExpectedIdentity{QString(), QString(), ExpectedDatasetKind::ConfirmedNonV1};
    QString idErr;
    if (!verifyDatasetIdentityOnDisk(inputDir, info.directory, effId, &idErr)) {
        res.ok = false;
        res.errorText = idErr;
        if (outIdentityMismatch) *outIdentityMismatch = true;
        return res;
    }

    const double effVoxelH = (geom.modality == ReconModality::Laminography) ? geom.voxelWidthMm : geom.voxelHeightMm;
    const int expectedNz = std::max(0, roi.nz(effVoxelH));
    const QString officialMetaPath = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));

    // Use an isolated job-exclusive staging directory for fresh / overwrite runs so unrelated files
    // in officialOutDir (pre-existing or concurrently added) are NEVER touched and failed runs NEVER
    // expose partial slices or recon_metadata.json. For genuine resume runs (skipExistingSlabs=true
    // with existing prior owned output), run in place with exact owned-file tracking + atomic metadata
    // snapshot so valid prior resumable slices & unrelated files are preserved on rollback.
    const bool useIsolatedStaging =
        !exportOpts.skipExistingSlabs || !hasPriorOwnedArtifacts(officialOutDir, exportOpts.filePrefix);

    bool midRunTypeSwap = false;
    QString midRunErr;
    auto guardedProgress = [&](const ReconProgress &p) {
        if (!midRunTypeSwap && !verifyDatasetIdentityOnDisk(inputDir, info.directory, effId, &midRunErr)) {
            midRunTypeSwap = true;
        }
        if (progressCb) progressCb(p);
    };

    if (useIsolatedStaging) {
        if (!QDir().mkpath(officialOutDir)) {
            res.ok = false;
            res.errorText = QStringLiteral("Failed to create output directory: %1").arg(officialOutDir);
            return res;
        }
        const QString stageDir = QDir(officialOutDir).filePath(
            QStringLiteral(".ctstudio_stage_%1").arg(QUuid::createUuid().toString(QUuid::Id128).left(16)));
        if (!QDir().mkpath(stageDir)) {
            res.ok = false;
            res.errorText = QStringLiteral("Failed to create staging directory: %1").arg(stageDir);
            return res;
        }
        ReconExportOptions stageOpts = exportOpts;
        stageOpts.outputDir = stageDir;
        stageOpts.skipExistingSlabs = false;

        res = backend.reconstructVolumeBatch(info, geom, roi, darkField, airField, stageOpts,
                                             profile, overrides, cancelFlag, guardedProgress);
        res.outputDir = officialOutDir;

        QString postErr;
        const bool typeSwap = midRunTypeSwap || !verifyDatasetIdentityOnDisk(inputDir, info.directory, effId, &postErr);
        const bool canPublish = !typeSwap && (res.ok || (res.canceled && exportOpts.skipExistingSlabs));
        if (!canPublish) {
            QString cleanupErr;
            if (!QDir(stageDir).removeRecursively() && QDir(stageDir).exists()) {
                cleanupErr = QStringLiteral(" | Staging cleanup incomplete; residual directory: %1").arg(stageDir);
            }
            if (typeSwap) {
                res.ok = false;
                res.canceled = false;
                res.errorText = (midRunTypeSwap ? midRunErr : postErr) + cleanupErr;
                if (outIdentityMismatch) *outIdentityMismatch = true;
            } else if (!cleanupErr.isEmpty()) {
                res.errorText += cleanupErr;
            }
            res.slicesWritten = 0;
            res.slicesSkipped = 0;
            res.totalSlices = 0;
            res.metadataJsonPath.clear();
            return res;
        }

        // Publish ONLY exact owned slice files and recon_metadata.json from stageDir to officialOutDir.
        const int publishNz = std::max(expectedNz, res.totalSlices);
        QStringList publishedFiles;
        QString pubErr;
        for (int k = 0; k < publishNz; ++k) {
            const QString srcSlice = sliceTiffPath(stageDir, exportOpts.filePrefix, k);
            if (!QFileInfo::exists(srcSlice)) continue;
            const QString dstSlice = sliceTiffPath(officialOutDir, exportOpts.filePrefix, k);
            if (!moveReplaceFile(srcSlice, dstSlice, &pubErr)) {
                QStringList rollbackFails;
                for (const QString &pf : publishedFiles) {
                    if (!QFile::remove(pf) && QFileInfo::exists(pf)) rollbackFails.push_back(pf);
                }
                if (!QDir(stageDir).removeRecursively() && QDir(stageDir).exists()) rollbackFails.push_back(stageDir);
                res.ok = false;
                res.slicesWritten = static_cast<int>(rollbackFails.size());
                res.slicesSkipped = 0;
                res.totalSlices = 0;
                res.metadataJsonPath.clear();
                res.errorText = QStringLiteral("Failed to publish staged slice: %1").arg(pubErr);
                if (!rollbackFails.isEmpty()) {
                    res.errorText += QStringLiteral(" | Residual files: %1").arg(rollbackFails.join(QStringLiteral(", ")));
                }
                return res;
            }
            publishedFiles.push_back(dstSlice);
        }
        const QString stageMetaPath = QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"));
        if (QFileInfo::exists(stageMetaPath)) {
            if (!publishStagedMetadataJson(stageMetaPath, officialOutDir, officialMetaPath, &pubErr)) {
                QStringList rollbackFails;
                for (const QString &pf : publishedFiles) {
                    if (!QFile::remove(pf) && QFileInfo::exists(pf)) rollbackFails.push_back(pf);
                }
                if (!QDir(stageDir).removeRecursively() && QDir(stageDir).exists()) rollbackFails.push_back(stageDir);
                res.ok = false;
                res.slicesWritten = static_cast<int>(rollbackFails.size());
                res.slicesSkipped = 0;
                res.totalSlices = 0;
                res.metadataJsonPath.clear();
                res.errorText = QStringLiteral("Failed to publish staged metadata: %1").arg(pubErr);
                if (!rollbackFails.isEmpty()) {
                    res.errorText += QStringLiteral(" | Residual files: %1").arg(rollbackFails.join(QStringLiteral(", ")));
                }
                return res;
            }
            res.metadataJsonPath = officialMetaPath;
        } else {
            res.metadataJsonPath.clear();
        }
        QDir(stageDir).removeRecursively();
        return res;
    }

    // Resume path (skipExistingSlabs=true with existing prior owned output in officialOutDir):
    // Snapshot exact pre-existing owned slices + recon_metadata.json bytes before running so any
    // mid-run type swap removes ONLY newly created slices and restores prior resumable metadata intact.
    const bool hadOrigMeta = QFileInfo::exists(officialMetaPath);
    QByteArray origMetaBytes;
    bool origMetaReadOk = false;
    if (hadOrigMeta) {
        QFile mf(officialMetaPath);
        if (mf.open(QIODevice::ReadOnly)) {
            origMetaBytes = mf.readAll();
            origMetaReadOk = true;
        }
    }
    std::unordered_set<int> preExistingSliceIndices;
    preExistingSliceIndices.reserve(static_cast<std::size_t>(expectedNz));
    for (int k = 0; k < expectedNz; ++k) {
        if (QFileInfo::exists(sliceTiffPath(officialOutDir, exportOpts.filePrefix, k))) {
            preExistingSliceIndices.insert(k);
        }
    }

    res = backend.reconstructVolumeBatch(info, geom, roi, darkField, airField, exportOpts,
                                         profile, overrides, cancelFlag, guardedProgress);

    QString postErr;
    if (midRunTypeSwap || !verifyDatasetIdentityOnDisk(inputDir, info.directory, effId, &postErr)) {
        const int checkNz = std::max(expectedNz, res.totalSlices);
        QStringList cleanupErrors;
        int residualNewSlices = 0;
        for (int k = 0; k < checkNz; ++k) {
            if (preExistingSliceIndices.count(k) > 0) continue;
            const QString p = sliceTiffPath(officialOutDir, exportOpts.filePrefix, k);
            if (!QFileInfo::exists(p)) continue;
            if (!QFile::remove(p) && QFileInfo::exists(p)) {
                ++residualNewSlices;
                cleanupErrors.push_back(p);
            }
        }
        if (hadOrigMeta) {
            QString restoreErr;
            if (!origMetaReadOk || !writeBytesAtomic(officialMetaPath, origMetaBytes, &restoreErr)) {
                cleanupErrors.push_back(
                    restoreErr.isEmpty() ? QStringLiteral("failed to restore %1").arg(officialMetaPath) : restoreErr);
            }
        } else if (QFileInfo::exists(officialMetaPath)) {
            if (!QFile::remove(officialMetaPath) && QFileInfo::exists(officialMetaPath)) {
                cleanupErrors.push_back(officialMetaPath);
            }
        }
        res.ok = false;
        res.canceled = false;
        res.slicesWritten = residualNewSlices;
        res.slicesSkipped = 0;
        res.totalSlices = 0;
        res.metadataJsonPath.clear();
        res.errorText = midRunTypeSwap ? midRunErr : postErr;
        if (!cleanupErrors.isEmpty()) {
            res.errorText += QStringLiteral(" | Rollback incomplete; residual files: %1")
                                 .arg(cleanupErrors.join(QStringLiteral(", ")));
        }
        if (outIdentityMismatch) *outIdentityMismatch = true;
    }
    return res;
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
