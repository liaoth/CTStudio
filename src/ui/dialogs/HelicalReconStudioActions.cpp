#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "i18n/TranslatorLoader.h"
#include "io/CtImageCodec.h"
#include "processing/helical/HelicalProjectionCache.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconRouter.h"
#include "processing/recon/ReconSessionExportBridge.h"
#include "processing/recon/ReconSessionPreview.h"
#include "processing/recon/ReconVCenterCalibrator.h"
#include "ui/components/ImageCanvas.h"
#include "ui/components/UiPrimitives.h"

#include <QCoreApplication>
#include <QDir>
#include <QMetaObject>
#include <QPointer>
#include <QThreadPool>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

namespace ct::detail {
namespace {

void postToStudioUi(const std::shared_ptr<std::atomic<bool>> &alive,
                    const QPointer<HelicalReconStudioDialog> &self,
                    std::function<void(HelicalReconStudioDialog *)> fn) {
    QCoreApplication *app = QCoreApplication::instance();
    if (!app || !alive || !alive->load()) return;
    QMetaObject::invokeMethod(
        app,
        [alive, self, fn = std::move(fn)]() {
            if (!alive || !alive->load() || !self) return;
            fn(self.data());
        },
        Qt::QueuedConnection);
}

void applyScoutsToCanvases(OrthogonalRoiCanvas *front, OrthogonalRoiCanvas *side, const recon::OrthogonalScoutResult &s) {
    if (front) {
        front->setDualScoutData(s.front0Deg, s.back180Deg, s.width, s.height, s.uMinMm, s.uMaxMm, s.zMinMm, s.zMaxMm,
                                s.validZMinMm, s.validZMaxMm, s.baseCorPx, s.isoMmPerDetPx,
                                s.effectiveShiftSignFront(), s.effectiveShiftSignBack(),
                                s.frontPrimaryAngleDeg, s.frontOppositeAngleDeg);
    }
    if (side) {
        side->setDualScoutData(s.side90Deg, s.side270Deg, s.width, s.height, s.uMinMm, s.uMaxMm, s.zMinMm, s.zMaxMm,
                               s.validZMinMm, s.validZMaxMm, s.baseCorPx, s.isoMmPerDetPx,
                               s.effectiveShiftSignSidePrimary(), s.effectiveShiftSignSideOpposite(),
                               s.sidePrimaryAngleDeg, s.sideOppositeAngleDeg);
    }
}

io::LoadedCtImage makeLoadedFloatSlice(const recon::ReconSliceResult &res, double voxelMm) {
    io::LoadedCtImage loaded;
    auto desc = std::make_shared<io::ImageDataDescriptor>();
    desc->type = io::RawPixelType::Float32;
    desc->width = res.width;
    desc->height = res.height;
    desc->bits = 32;
    desc->low = res.minVal;
    desc->high = res.maxVal;
    desc->finite = static_cast<qsizetype>(res.width) * res.height;
    desc->spacing = {voxelMm, voxelMm, voxelMm};
    const qsizetype byteCount = static_cast<qsizetype>(res.pixels.size() * sizeof(float));
    desc->storage.resize(byteCount);
    if (byteCount > 0) {
        std::memcpy(desc->storage.data(), res.pixels.data(), static_cast<std::size_t>(byteCount));
    }

    QImage img16(res.width, res.height, QImage::Format_Grayscale16);
    const float span = std::max(1e-6f, res.maxVal - res.minVal);
    const float inv = 65535.0f / span;
    for (int y = 0; y < res.height; ++y) {
        const float *src = res.pixels.data() + static_cast<std::size_t>(y) * res.width;
        auto *dst = reinterpret_cast<quint16 *>(img16.scanLine(y));
        for (int x = 0; x < res.width; ++x) {
            const float s = std::clamp((src[x] - res.minVal) * inv, 0.0f, 65535.0f);
            dst[x] = static_cast<quint16>(s + 0.5f);
        }
    }
    loaded.native = desc;
    loaded.image = img16;
    loaded.validBits = 16;
    loaded.pixelSpacingMm = voxelMm;
    loaded.formatDescription = QStringLiteral("CT Reconstruction Float32");
    loaded.hasWindowPreset = true;
    const double lo = std::min<double>(res.p01Val, res.p995Val);
    const double hi = std::max<double>(res.p01Val + 1e-4, res.p995Val);
    loaded.windowCenter = 0.5 * (lo + hi);
    loaded.windowWidth = std::max(1e-4, hi - lo);
    return loaded;
}

} // namespace

void HelicalReconStudioDialog::loadDirectory(const QString &dirPath) {
    syncingUi_ = true;
    inputDirEdit_->setText(dirPath);
    syncingUi_ = false;
    if (outputDirEdit_->text().trimmed().isEmpty()) {
        QDir d(dirPath);
        d.cdUp();
        outputDirEdit_->setText(d.filePath(QStringLiteral("Recon_CT_16bit")));
    }
    onLoadAndBuildScouts();
}

void HelicalReconStudioDialog::onLoadAndBuildScouts() {
    if (busy_) return;
    const QString dir = inputDirEdit_->text().trimmed();
    if (dir.isEmpty()) {
        onBrowseInputDir();
        return;
    }

    const QString cleanDir = QDir::cleanPath(dir);
    const bool sameDir = (scanInfo_.valid && QDir::cleanPath(scanInfo_.directory) == cleanDir) ||
                         (!scanInputRootDir_.isEmpty() && QDir::cleanPath(scanInputRootDir_) == cleanDir);
    const bool prevIsV1 = scanInfo_.valid && scanInfo_.isSessionV1Archive;
    const QString prevV1RunId = prevIsV1 ? scanInfo_.sessionV1RunId : QString();
    const QString prevV1Sha = prevIsV1 ? scanInfo_.sessionV1Sha256 : QString();
    const auto editedGeom = readGeometryFromUi();
    const auto userSelectedPolicy = editedGeom.centerPolicy;
    const bool reuseEdited = keepUiParamsOnNextLoad_ || sameDir;
    keepUiParamsOnNextLoad_ = false;
    const auto reqBackend = readBackendFromUi();
    const quint64 gen = ++loadGeneration_;

    const bool hasBatchTarget =
        pendingBatchEditApply_ && editingBatchRow_ >= 0 &&
        editingBatchRow_ < static_cast<int>(batchQueueItems_.size());
    bool targetBatchUseCustom = false;
    recon::ReconGeometry targetBatchGeom;
    recon::ReconCenterPolicy targetBatchPolicy = userSelectedPolicy;
    recon::SessionV1ExpectedIdentity targetBatchId;
    if (hasBatchTarget) {
        const auto &bit = batchQueueItems_[static_cast<std::size_t>(editingBatchRow_)];
        targetBatchUseCustom = bit.useCustomGeometry;
        targetBatchGeom = bit.customGeometry;
        targetBatchPolicy = bit.centerPolicy;
        targetBatchGeom.centerPolicy = bit.centerPolicy;
        if (bit.centerPolicy == recon::ReconCenterPolicy::ManualFixed && bit.manualCorPx > 0.01) {
            targetBatchGeom.uCorPx = bit.manualCorPx;
        }
        targetBatchId = bit.expectedIdentity();
    }

    if (!sameDir) {
        clearLoadedDatasetState(ct::i18n::tr("Loading new directory..."));
    }

    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
    setBusyState(true, ct::i18n::tr("Loading..."));
    progressBar_->setRange(0, 0);
    telemetryLabel_->setText(ct::i18n::tr("Scanning projection metadata, estimating air field, and building 0°/90° scouts..."));

    auto cancel = cancelFlag_;
    auto alive = dialogAlive_;
    QPointer<HelicalReconStudioDialog> self(this);

    QThreadPool::globalInstance()->start([alive, self, gen, dir, cleanDir, reuseEdited, prevIsV1, prevV1RunId, prevV1Sha, hasBatchTarget, targetBatchUseCustom, targetBatchGeom, targetBatchPolicy, targetBatchId, editedGeom, userSelectedPolicy, reqBackend, cancel]() {
        recon::ReconDatasetInfo info = recon::scanReconDataset(dir, reuseEdited && editedGeom.forceRawBinary);
        if (!info.valid && editedGeom.forceRawBinary) {
            info = recon::scanReconDataset(dir, true);
        }
        const bool sameV1Identity =
            prevIsV1 && info.valid && info.isSessionV1Archive &&
            (info.sessionV1RunId == prevV1RunId) &&
            (info.sessionV1Sha256.compare(prevV1Sha, Qt::CaseInsensitive) == 0);
        const bool archiveIdentityChanged =
            info.valid && ((prevIsV1 != info.isSessionV1Archive) || (prevIsV1 && !sameV1Identity));

        bool batchTargetIdMismatch = false;
        QString batchTargetMismatchReason;
        bool useEditedParams = !archiveIdentityChanged &&
                               (reuseEdited || (!info.hasMetadataFile && editedGeom.forceRawBinary));
        recon::ReconGeometry geom;
        if (hasBatchTarget && info.valid) {
            // Check any expected v1 identity BEFORE branching on target format so replacing a
            // v1-bound row with plain TIFF / RAW / other non-v1 data is rejected identically
            // to swapping v1 A -> v1 B and never leaks stale TX / manual center / ROI!
            if (targetBatchId.hasExpectation() &&
                !recon::verifyScannedDatasetV1Identity(info, targetBatchId, &batchTargetMismatchReason)) {
                batchTargetIdMismatch = true;
                useEditedParams = false;
                geom = info.detectedGeometry;
            } else if (info.isSessionV1Archive) {
                if (targetBatchUseCustom) {
                    recon::applySharedTemplatePreservingScanHardware(targetBatchGeom, info, &geom, true);
                    useEditedParams = false;
                } else {
                    useEditedParams = false;
                    geom = info.detectedGeometry;
                    geom.centerPolicy = targetBatchPolicy;
                }
            } else {
                useEditedParams = targetBatchUseCustom;
                geom = useEditedParams ? editedGeom : info.detectedGeometry;
                if (!useEditedParams) geom.centerPolicy = targetBatchPolicy;
            }
        } else if (info.valid && info.isSessionV1Archive) {
            if (sameV1Identity && useEditedParams) {
                recon::applySharedTemplatePreservingScanHardware(editedGeom, info, &geom, true);
            } else {
                useEditedParams = false;
                geom = info.detectedGeometry;
                geom.centerPolicy = userSelectedPolicy;
            }
        } else {
            geom = useEditedParams ? editedGeom : info.detectedGeometry;
            if (!useEditedParams) {
                geom.centerPolicy = userSelectedPolicy;
            }
        }
        if (info.valid) {
            info.cacheIdentityToken = info.isSessionV1Archive
                                          ? QStringLiteral("v1|%1|%2|gen=%3").arg(info.sessionV1RunId, info.sessionV1Sha256).arg(gen)
                                          : QStringLiteral("nonv1|%1|gen=%2").arg(cleanDir).arg(gen);
            geom.totalFrames = static_cast<int>(info.framePaths.size());
        }
        recon::DarkFlatCache dfCache;
        QString dfErr;
        recon::OrthogonalScoutResult scouts;
        if (info.valid) {
            if (recon::ensureDarkFlatFields(info, geom, &dfCache, &dfErr)) {
                auto be = recon::createReconBackend(geom.modality, reqBackend);
                scouts = be->buildOrthogonalScouts(info, geom, dfCache.darkPixels, dfCache.airPixels, cancel.get());
            } else {
                scouts.errorText = dfErr;
            }
        }
        postToStudioUi(alive, self, [gen, info = std::move(info), cleanDir, geom, reuseEdited = useEditedParams, archiveIdentityChanged, batchTargetIdMismatch, batchTargetMismatchReason, dfCache = std::move(dfCache), scouts = std::move(scouts)](HelicalReconStudioDialog *dlg) mutable {
                if (gen != dlg->loadGeneration_) return;
                dlg->progressBar_->setRange(0, 100);
                dlg->progressBar_->setValue(info.valid ? 100 : 0);
                if (!info.valid) {
                    dlg->pendingBatchEditApply_ = false;
                    dlg->clearLoadedDatasetState(info.errorText);
                    dlg->setBusyState(false, ct::i18n::tr("Load Failed"));
                    ui::setPropertyIfChanged(dlg->statusLed_, "status", QStringLiteral("fault"));
                    dlg->telemetryLabel_->setText(info.errorText);
                    return;
                }
                if (archiveIdentityChanged || !reuseEdited) {
                    helical::clearProjectionMemoryCache();
                    recon::clearSessionV1PreviewCache();
                    dlg->clearPreviewAndCorState();
                }
                dlg->scanInfo_ = std::move(info);
                dlg->scanInputRootDir_ = cleanDir;
                dlg->darkFlatCache_ = std::move(dfCache);
                if (!reuseEdited) {
                    dlg->applyGeometryToUi(geom);
                    dlg->applyRoiToUi(dlg->scanInfo_.suggestedRoi);
                    dlg->syncPreviewZUi(0.5 * (dlg->scanInfo_.suggestedRoi.zMinMm + dlg->scanInfo_.suggestedRoi.zMaxMm));
                } else {
                    dlg->totalFramesSpin_->setValue(dlg->scanInfo_.framePaths.size());
                    dlg->updateRawSizeValidation();
                }
                dlg->updateV1ArchiveFieldLocks();
                if (dlg->pendingBatchEditApply_) {
                    dlg->pendingBatchEditApply_ = false;
                    if (!batchTargetIdMismatch && dlg->editingBatchRow_ >= 0 &&
                        dlg->editingBatchRow_ < static_cast<int>(dlg->batchQueueItems_.size())) {
                        const auto &bit = dlg->batchQueueItems_[static_cast<std::size_t>(dlg->editingBatchRow_)];
                        if (dlg->centerPolicyCombo_) {
                            const int idx = dlg->centerPolicyCombo_->findData(static_cast<int>(bit.centerPolicy));
                            if (idx >= 0) dlg->centerPolicyCombo_->setCurrentIndex(idx);
                        }
                        if (bit.centerPolicy == recon::ReconCenterPolicy::ManualFixed && bit.manualCorPx > 0.01) {
                            dlg->corSpin_->setValue(bit.manualCorPx);
                        }
                        if (!bit.autoRoi && bit.manualRoi.widthMm() > 1e-4 && bit.manualRoi.heightMm() > 1e-4 &&
                            bit.manualRoi.depthMm() > 1e-4) {
                            dlg->applyRoiToUi(bit.manualRoi);
                        }
                    }
                    dlg->editingLoadedCorPx_ = dlg->corSpin_->value();
                    dlg->editingLoadedRoi_ = dlg->readRoiFromUi();
                }
                dlg->datasetSummaryLabel_->setText(
                    ct::i18n::tr("%1 frames · %2 · %3")
                        .arg(dlg->scanInfo_.framePaths.size())
                        .arg(recon::modalityDisplayCode(dlg->scanInfo_.inferredModality))
                        .arg(dlg->scanInfo_.metadataSourceSummary));
                dlg->airSummaryLabel_->setText(dlg->darkFlatCache_.summary.isEmpty() ? scouts.errorText : dlg->darkFlatCache_.summary);

                if (scouts.ok) {
                    dlg->lastScouts_ = std::move(scouts);
                    applyScoutsToCanvases(dlg->front0Canvas_, dlg->side90Canvas_, dlg->lastScouts_);
                    dlg->front0Canvas_->setCurrentCorPx(dlg->corSpin_->value());
                    dlg->side90Canvas_->setCurrentCorPx(dlg->corSpin_->value());
                    dlg->syncRoiToCanvases();
                    dlg->syncPreviewZUi(dlg->previewZSpin_->value());
                    dlg->viewTabs_->setCurrentIndex(0);
                    dlg->telemetryLabel_->setText(
                        batchTargetIdMismatch
                            ? ct::i18n::tr("Queued row archive changed on disk: loaded fresh geometry & default ROI; please re-confirm ROI and save row.")
                            : ct::i18n::tr("Loaded %1 frames · 4-angle overlays (0°+180° / 90°+270°) ready. Frame outer silhouette to avoid clipping.")
                                  .arg(dlg->scanInfo_.framePaths.size()));
                    dlg->setBusyState(false, ct::i18n::tr("Scouts Ready"));
                } else {
                    dlg->telemetryLabel_->setText(scouts.errorText);
                    dlg->setBusyState(false, ct::i18n::tr("Scout Error"));
                }
                dlg->refreshScheduleSummary();
                dlg->updateCenterPolicyUi();
        });
    });
}

void HelicalReconStudioDialog::onRunAutoCor() {
    if (busy_ || !isLoadedInputMatchingCurrentDir()) {
        if (!busy_) {
            telemetryLabel_->setText(
                ct::i18n::tr("Input directory is not loaded or failed to load; please reload a valid dataset first."));
            setBusyState(false, ct::i18n::tr("Reload Required"));
        }
        return;
    }
    if (centerPolicyCombo_ &&
        static_cast<recon::ReconCenterPolicy>(centerPolicyCombo_->currentData().toInt()) ==
            recon::ReconCenterPolicy::AcquisitionGeometryDirect) {
        updateCenterPolicyUi();
        telemetryLabel_->setText(
            ct::i18n::tr("Acquisition Geometry Direct mode is active: image-based vCenter/COR search is disabled."));
        return;
    }
    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
    setBusyState(true, ct::i18n::tr("Calibrating COR..."));
    progressBar_->setRange(0, 0);

    const auto info = scanInfo_;
    const QString inputRoot = scanInputRootDir_.isEmpty() ? info.directory : scanInputRootDir_;
    const recon::SessionV1ExpectedIdentity expId =
        info.isSessionV1Archive
            ? recon::SessionV1ExpectedIdentity{info.sessionV1RunId, info.sessionV1Sha256,
                                               recon::ExpectedDatasetKind::ConfirmedSessionV1}
            : recon::SessionV1ExpectedIdentity{QString(), QString(), recon::ExpectedDatasetKind::ConfirmedNonV1};
    recon::ReconGeometry geom = readGeometryFromUi();
    recon::ReconRoiBox roi = readRoiFromUi();
    const auto dfSnap = darkFlatCache_;
    const auto profile = readHardwareProfile();
    const auto reqBackend = readBackendFromUi();
    recon::CorSearchOptions opts;
    opts.zMm = previewZSpin_->value();
    opts.useProjectionCoarseInit = corUseProjInitCheck_->isChecked();
    opts.manualCenterPx = corSpin_->value();
    opts.coarseHalfRangePx = corCoarseHalfSpin_->value();
    opts.coarseStepPx = corCoarseStepSpin_->value();
    opts.fineHalfRangePx = corFineHalfSpin_->value();
    opts.fineStepPx = corFineStepSpin_->value();
    opts.previewBinFactor = corBinCombo_->currentData().toInt();

    const quint64 corGen = loadGeneration_;
    auto cancel = cancelFlag_;
    auto alive = dialogAlive_;
    QPointer<HelicalReconStudioDialog> self(this);

    QThreadPool::globalInstance()->start([alive, self, corGen, info, inputRoot, expId, geom, roi, dfCache = dfSnap, opts, profile, reqBackend, cancel]() mutable {
        auto cb = [alive, self](const recon::ReconProgress &p) {
            postToStudioUi(alive, self, [p](HelicalReconStudioDialog *dlg) { dlg->updateStatusTelemetry(p); });
        };
        recon::CorSearchResult res;
        recon::VCenterSearchResult vRes;
        recon::OrthogonalScoutResult updatedScouts;
        double finalVCenterPx = geom.vCenterPx;
        double appliedDeltaZMm = 0.0;
        bool dfUpdated = false;
        bool identityMismatch = false;
        QString dfErr;
        if (!recon::verifyDatasetIdentityOnDisk(
                info.isSessionV1Archive ? info.sessionV1RootDir : inputRoot, info.directory, expId, &dfErr)) {
            identityMismatch = true;
            res.errorText = dfErr;
        } else if (!recon::ensureDarkFlatFields(info, geom, &dfCache, &dfErr, &dfUpdated)) {
            res.errorText = dfErr;
        } else {
            auto be = recon::createReconBackend(geom.modality, reqBackend);
            // Stage A: High-accuracy full-resolution multi-Z vertical optical center (vCenterPx) calibration
            // across ALL formats & 3D modalities before horizontal COR refinement.
            recon::VCenterSearchOptions vOpts;
            vOpts.allowProjectionSeed = opts.useProjectionCoarseInit;
            vOpts.fullResolutionFinePass = true;
            vRes = recon::calibrateVerticalCenter(
                *be, info, geom, roi, dfCache.darkPixels, dfCache.airPixels, vOpts, profile, cancel.get(), cb);
            if (!(cancel && cancel->load())) {
                if (vRes.ok && vRes.applied && std::isfinite(vRes.bestVCenterPx)) {
                    const double oldV = geom.vCenterPx;
                    appliedDeltaZMm = recon::vCenterDeltaZMm(geom, oldV, vRes.bestVCenterPx);
                    geom.vCenterPx = vRes.bestVCenterPx;
                    finalVCenterPx = vRes.bestVCenterPx;
                    roi.zMinMm += appliedDeltaZMm;
                    roi.zMaxMm += appliedDeltaZMm;
                    opts.zMm += appliedDeltaZMm;
                    if (std::abs(vRes.bestVCenterPx - oldV) >= 0.5) {
                        updatedScouts = be->buildOrthogonalScouts(info, geom, dfCache.darkPixels, dfCache.airPixels, cancel.get());
                    }
                }
                if (vRes.ok && opts.useProjectionCoarseInit &&
                    std::abs(geom.txOffset.effectiveTauMm()) < 1e-3 &&
                    std::abs(vRes.coarseUCorUsedPx - opts.manualCenterPx) > 15.0) {
                    opts.manualCenterPx = vRes.coarseUCorUsedPx;
                }
                // Stage B: Full horizontal COR calibration using the newly calibrated vCenterPx
                res = be->calibrateCor(info, geom, roi, dfCache.darkPixels, dfCache.airPixels, opts, profile, cancel.get(), cb);
            } else {
                res.errorText = QStringLiteral("Canceled");
            }
        }
        postToStudioUi(alive, self, [corGen, res = std::move(res), vRes = std::move(vRes), updatedScouts = std::move(updatedScouts),
                                     finalVCenterPx, appliedDeltaZMm, corZ = opts.zMm, identityMismatch,
                                     dfCache = std::move(dfCache), dfUpdated](HelicalReconStudioDialog *dlg) mutable {
                if (corGen != dlg->loadGeneration_) return;
                if (dfUpdated) {
                    dlg->darkFlatCache_ = std::move(dfCache);
                    dlg->airSummaryLabel_->setText(dlg->darkFlatCache_.summary);
                }
                dlg->progressBar_->setRange(0, 100);
                dlg->progressBar_->setValue(res.ok ? 100 : 0);
                if (vRes.ok && vRes.applied) {
                    dlg->syncingUi_ = true;
                    if (dlg->vCenterSpin_) dlg->vCenterSpin_->setValue(finalVCenterPx);
                    if (std::abs(appliedDeltaZMm) > 1e-4) {
                        dlg->zMinSpin_->setValue(dlg->zMinSpin_->value() + appliedDeltaZMm);
                        dlg->zMaxSpin_->setValue(dlg->zMaxSpin_->value() + appliedDeltaZMm);
                    }
                    dlg->syncingUi_ = false;
                    if (updatedScouts.ok) {
                        dlg->lastScouts_ = std::move(updatedScouts);
                        applyScoutsToCanvases(dlg->front0Canvas_, dlg->side90Canvas_, dlg->lastScouts_);
                    }
                    dlg->syncRoiToCanvases();
                    dlg->syncPreviewZUi(corZ);
                }
                if (res.ok) {
                    dlg->corSpin_->setValue(res.bestCorPx);
                    dlg->lastCorCandidates_ = std::move(res.fineCandidates);
                    dlg->lastCorZMm_ = corZ;
                    dlg->setCorStripExpanded(true);
                    dlg->corStrip_->setCandidates(dlg->lastCorCandidates_, res.bestCorPx);
                    int bestIdx = 0;
                    double bestDiff = 1e18;
                    for (std::size_t i = 0; i < dlg->lastCorCandidates_.size(); ++i) {
                        const double d = std::abs(dlg->lastCorCandidates_[i].uCorPx - res.bestCorPx);
                        if (d < bestDiff) {
                            bestDiff = d;
                            bestIdx = static_cast<int>(i);
                        }
                    }
                    dlg->showCorCandidateInCanvas(bestIdx, /*preserveZoom=*/false);
                    const QString fullSummary = vRes.ok && !vRes.summary.isEmpty()
                                                    ? QStringLiteral("%1 · %2").arg(vRes.summary, res.summary)
                                                    : res.summary;
                    dlg->corResultLabel_->setText(fullSummary);
                    dlg->telemetryLabel_->setText(
                        ct::i18n::tr("COR calibrated: %1 · Click tiles below to zoom-compare edges").arg(fullSummary));
                    dlg->setBusyState(false, ct::i18n::tr("COR Ready"));
                } else {
                    if (identityMismatch) dlg->clearLoadedDatasetState(res.errorText);
                    dlg->corResultLabel_->setText(res.errorText);
                    dlg->telemetryLabel_->setText(res.errorText);
                    dlg->setBusyState(false, identityMismatch ? ct::i18n::tr("Reload Required") : ct::i18n::tr("COR Failed"));
                }
        });
    });
}

void HelicalReconStudioDialog::onPreviewSingleSlice() {
    if (busy_ || !isLoadedInputMatchingCurrentDir()) {
        if (!busy_) {
            telemetryLabel_->setText(
                ct::i18n::tr("Input directory is not loaded or failed to load; please reload a valid dataset first."));
            setBusyState(false, ct::i18n::tr("Reload Required"));
        }
        return;
    }
    const auto info = scanInfo_;
    const QString inputRoot = scanInputRootDir_.isEmpty() ? info.directory : scanInputRootDir_;
    const recon::SessionV1ExpectedIdentity expId =
        info.isSessionV1Archive
            ? recon::SessionV1ExpectedIdentity{info.sessionV1RunId, info.sessionV1Sha256,
                                               recon::ExpectedDatasetKind::ConfirmedSessionV1}
            : recon::SessionV1ExpectedIdentity{QString(), QString(), recon::ExpectedDatasetKind::ConfirmedNonV1};
    recon::ReconGeometry geom = readGeometryFromUi();
    if (geom.centerPolicy == recon::ReconCenterPolicy::AcquisitionGeometryDirect) {
        double acqU = 0.0, acqV = 0.0;
        QString acqNote, acqErr;
        if (!recon::resolveAcquisitionDirectCenter(info.acquisitionGeometry, geom, &acqU, &acqV, nullptr, &acqNote, &acqErr)) {
            telemetryLabel_->setText(acqErr);
            if (centerSourceLabel_) centerSourceLabel_->setText(acqErr);
            return;
        }
        geom.uCorPx = acqU;
        geom.vCenterPx = acqV;
        if (centerSourceLabel_) centerSourceLabel_->setText(acqNote);
    }
    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
    setBusyState(true, ct::i18n::tr("Reconstructing Slice..."));
    progressBar_->setRange(0, 100);
    progressBar_->setValue(0);

    recon::ReconRoiBox roi = readRoiFromUi();
    const auto dfSnap = darkFlatCache_;
    const double zMm = previewZSpin_->value();
    const auto profile = readHardwareProfile();
    const auto reqBackend = readBackendFromUi();
    const quint64 previewGen = loadGeneration_;
    auto cancel = cancelFlag_;
    auto alive = dialogAlive_;
    QPointer<HelicalReconStudioDialog> self(this);

    QThreadPool::globalInstance()->start([alive, self, previewGen, info, inputRoot, expId, geom, roi, dfCache = dfSnap, zMm, profile, reqBackend, cancel]() mutable {
        auto cb = [alive, self, previewGen](const recon::ReconProgress &p) {
            postToStudioUi(alive, self, [previewGen, p](HelicalReconStudioDialog *dlg) {
                if (previewGen == dlg->loadGeneration_) dlg->updateStatusTelemetry(p);
            });
        };
        recon::ReconSliceResult res;
        QStringList deferredArtifacts;
        bool dfUpdated = false;
        bool identityMismatch = false;
        QString dfErr;
        if (info.isSessionV1Archive) {
            // Session v1 preview uses the authoritative v1 pose/Z-convention/intensity-domain/direct-mapping path
            // with per-(runId, sha256, loadGen) isolated preview cache.
            auto prevRes = recon::reconstructSessionV1PreviewSlice(
                info.sessionV1RootDir, geom, roi, zMm, profile, expId, info.cacheIdentityToken, cancel.get(), cb);
            identityMismatch = prevRes.archiveIdentityMismatch;
            deferredArtifacts = std::move(prevRes.deferredArtifacts);
            res = std::move(prevRes.slice);
        } else if (!recon::verifyDatasetIdentityOnDisk(inputRoot, info.directory, expId, &dfErr)) {
            identityMismatch = true;
            res.errorText = dfErr;
        } else if (!recon::ensureDarkFlatFields(info, geom, &dfCache, &dfErr, &dfUpdated)) {
            res.errorText = dfErr;
        } else {
            auto be = recon::createReconBackend(geom.modality, reqBackend);
            res = be->reconstructSingleSlice(info, geom, roi, dfCache.darkPixels, dfCache.airPixels,
                                             zMm, profile, cancel.get(), cb);
        }
        postToStudioUi(alive, self, [previewGen, res = std::move(res), deferredArtifacts = std::move(deferredArtifacts), vox = geom.voxelWidthMm, identityMismatch, dfCache = std::move(dfCache), dfUpdated](HelicalReconStudioDialog *dlg) mutable {
                if (previewGen != dlg->loadGeneration_) return;
                if (dfUpdated) {
                    dlg->darkFlatCache_ = std::move(dfCache);
                    dlg->airSummaryLabel_->setText(dlg->darkFlatCache_.summary);
                }
                dlg->progressBar_->setValue(res.ok ? 100 : 0);
                if (res.ok) {
                    const bool sameDims = dlg->sliceCanvas_->hasImage() &&
                                          dlg->sliceCanvas_->imageSize() == QSize(res.width, res.height);
                    const auto prevView = dlg->sliceCanvas_->viewState();
                    dlg->lastSlice_ = std::move(res);
                    const auto loaded = makeLoadedFloatSlice(dlg->lastSlice_, vox);
                    dlg->sliceCanvas_->applyLoadedCtImage(loaded, QStringLiteral("CT Recon Preview"));
                    if (sameDims) {
                        dlg->sliceCanvas_->setViewState(prevView, false);
                    } else {
                        dlg->sliceCanvas_->fitToWindow();
                    }
                    dlg->viewTabs_->setCurrentIndex(1);
                    if (dlg->autoWindowCheck_->isChecked()) {
                        const double fMinEst = 0.0;
                        const double p995 = static_cast<double>(dlg->lastSlice_.p995Val);
                        const double mx = static_cast<double>(dlg->lastSlice_.maxVal);
                        const double spikeCap = std::max(p995 * 4.0, 0.05);
                        const double fMaxEst = std::max({fMinEst + 0.005, p995 * 1.35, std::min(mx * 1.12, spikeCap)});
                        dlg->floatMinSpin_->setValue(fMinEst);
                        dlg->floatMaxSpin_->setValue(fMaxEst);
                    }
                    QString infoTxt = ct::i18n::tr("%1×%2 · Z=%3 mm · COR=%4 px · %5 (%6 s) · [%7, %8]")
                                          .arg(dlg->lastSlice_.width).arg(dlg->lastSlice_.height)
                                          .arg(dlg->lastSlice_.zMm, 0, 'f', 2)
                                          .arg(dlg->lastSlice_.uCorPx, 0, 'f', 2)
                                          .arg(dlg->lastSlice_.backendUsed)
                                          .arg(dlg->lastSlice_.elapsedSec, 0, 'f', 2)
                                          .arg(dlg->lastSlice_.p01Val, 0, 'f', 4)
                                          .arg(dlg->lastSlice_.p995Val, 0, 'f', 4);
                    if (!deferredArtifacts.isEmpty()) {
                        infoTxt += ct::i18n::tr(" · Deferred (pending full scan): %1")
                                       .arg(deferredArtifacts.join(QStringLiteral(", ")));
                    }
                    dlg->sliceInfoLabel_->setText(infoTxt);
                    dlg->telemetryLabel_->setText(infoTxt);
                    dlg->setBusyState(false, deferredArtifacts.isEmpty()
                                                 ? ct::i18n::tr("Preview Ready")
                                                 : ct::i18n::tr("Preview Ready (Deferred Artifacts)"));
                } else {
                    if (identityMismatch) dlg->clearLoadedDatasetState(res.errorText);
                    dlg->telemetryLabel_->setText(res.errorText);
                    dlg->setBusyState(false, identityMismatch ? ct::i18n::tr("Reload Required") : ct::i18n::tr("Preview Failed"));
                }
        });
    });
}

void HelicalReconStudioDialog::onStartBatchExport() {
    if (busy_ || !isLoadedInputMatchingCurrentDir()) {
        if (!busy_) {
            telemetryLabel_->setText(
                ct::i18n::tr("Input directory is not loaded or failed to load; please reload a valid dataset first."));
            setBusyState(false, ct::i18n::tr("Reload Required"));
            ui::setPropertyIfChanged(statusLed_, "status", QStringLiteral("fault"));
        }
        return;
    }
    auto expOpts = readExportOptsFromUi();
    if (expOpts.outputDir.isEmpty()) {
        onBrowseOutputDir();
        expOpts = readExportOptsFromUi();
        if (expOpts.outputDir.isEmpty()) return;
    }

    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
    setBusyState(true, ct::i18n::tr("Exporting..."));
    progressBar_->setRange(0, 100);
    progressBar_->setValue(0);

    if (hooks_.beginTask) {
        auto cancel = cancelFlag_;
        activeShellTaskId_ = hooks_.beginTask(
            ct::i18n::tr("CT Volume Reconstruction"), 0,
            [cancel]() { if (cancel) cancel->store(true); });
    }

    const auto info = scanInfo_;
    const QString inputRoot = scanInputRootDir_.isEmpty() ? info.directory : scanInputRootDir_;
    const recon::SessionV1ExpectedIdentity expId =
        info.isSessionV1Archive
            ? recon::SessionV1ExpectedIdentity{info.sessionV1RunId, info.sessionV1Sha256,
                                               recon::ExpectedDatasetKind::ConfirmedSessionV1}
            : recon::SessionV1ExpectedIdentity{QString(), QString(), recon::ExpectedDatasetKind::ConfirmedNonV1};
    recon::ReconGeometry geom = readGeometryFromUi();
    if (geom.centerPolicy == recon::ReconCenterPolicy::AcquisitionGeometryDirect) {
        double acqU = 0.0, acqV = 0.0;
        QString acqNote, acqErr;
        if (!recon::resolveAcquisitionDirectCenter(info.acquisitionGeometry, geom, &acqU, &acqV, nullptr, &acqNote, &acqErr)) {
            telemetryLabel_->setText(acqErr);
            if (centerSourceLabel_) centerSourceLabel_->setText(acqErr);
            if (hooks_.finishTask && activeShellTaskId_ > 0) {
                hooks_.finishTask(activeShellTaskId_);
                activeShellTaskId_ = 0;
            }
            setBusyState(false, ct::i18n::tr("Invalid Geometry"));
            return;
        }
        geom.uCorPx = acqU;
        geom.vCenterPx = acqV;
        if (centerSourceLabel_) centerSourceLabel_->setText(acqNote);
    }
    recon::ReconRoiBox roi = readRoiFromUi();
    const auto dfSnap = darkFlatCache_;
    const auto profile = readHardwareProfile();
    const auto overrides = readHardwareOverrides();
    auto cancel = cancelFlag_;
    auto alive = dialogAlive_;
    QPointer<HelicalReconStudioDialog> self(this);

    QThreadPool::globalInstance()->start([alive, self, info, inputRoot, expId, geom, roi, dfCache = dfSnap, expOpts, profile, overrides, cancel]() mutable {
        auto cb = [alive, self](const recon::ReconProgress &p) {
            postToStudioUi(alive, self, [p](HelicalReconStudioDialog *dlg) { dlg->updateStatusTelemetry(p); });
        };
        recon::ReconBatchResult res;
        QString coverageNote;
        bool identityMismatch = false;
        bool dfUpdated = false;
        QString dfErr;
        if (info.isSessionV1Archive) {
            // ctstudio-recon-session/v1 official export MUST go through standard session finalization
            // AND verify the on-disk archive still matches the loaded (runId, scanSessionSha256)!
            const auto v1Out = recon::exportSessionV1OfficialVolume(
                info.sessionV1RootDir, geom, roi, expOpts, profile, cancel.get(), cb, expId);
            res = v1Out.batchResult;
            coverageNote = v1Out.coverageNote;
            identityMismatch = v1Out.archiveIdentityMismatch;
        } else if (!recon::verifyDatasetIdentityOnDisk(inputRoot, info.directory, expId, &dfErr)) {
            identityMismatch = true;
            res.errorText = dfErr;
        } else if (!recon::ensureDarkFlatFields(info, geom, &dfCache, &dfErr, &dfUpdated)) {
            res.errorText = dfErr;
        } else {
            auto be = recon::createReconBackend(geom.modality, expOpts.backend);
            res = recon::reconstructNonV1VolumeWithIdentityGuard(
                *be, inputRoot, info, geom, roi, dfCache.darkPixels, dfCache.airPixels,
                expOpts, profile, overrides, expId, cancel.get(), cb, &identityMismatch);
        }
        postToStudioUi(alive, self, [res = std::move(res), coverageNote, identityMismatch, dfCache = std::move(dfCache), dfUpdated](HelicalReconStudioDialog *dlg) mutable {
                if (dfUpdated) {
                    dlg->darkFlatCache_ = std::move(dfCache);
                    dlg->airSummaryLabel_->setText(dlg->darkFlatCache_.summary);
                }
                if (dlg->hooks_.finishTask && dlg->activeShellTaskId_ > 0) {
                    dlg->hooks_.finishTask(dlg->activeShellTaskId_);
                    dlg->activeShellTaskId_ = 0;
                }
                dlg->progressBar_->setValue(res.ok ? 100 : 0);
                if (res.ok) {
                    QString msg = ct::i18n::tr("Exported %1 slices (%2 skipped) in %3 min · Window [%4, %5]")
                                      .arg(res.slicesWritten).arg(res.slicesSkipped)
                                      .arg(res.elapsedSec / 60.0, 0, 'f', 1)
                                      .arg(res.usedFloatMin, 0, 'f', 5)
                                      .arg(res.usedFloatMax, 0, 'f', 5);
                    if (!coverageNote.isEmpty()) msg += QStringLiteral(" · ") + coverageNote;
                    dlg->telemetryLabel_->setText(msg);
                    dlg->setBusyState(false, ct::i18n::tr("Completed"));
                } else if (res.canceled) {
                    dlg->telemetryLabel_->setText(ct::i18n::tr("Export canceled (%1 slices already saved; resumable)")
                                                       .arg(res.slicesWritten + res.slicesSkipped));
                    dlg->setBusyState(false, ct::i18n::tr("Canceled"));
                } else {
                    if (identityMismatch) {
                        dlg->clearLoadedDatasetState(res.errorText);
                    }
                    dlg->telemetryLabel_->setText(res.errorText);
                    dlg->setBusyState(false, identityMismatch ? ct::i18n::tr("Reload Required") : ct::i18n::tr("Export Failed"));
                    ui::setPropertyIfChanged(dlg->statusLed_, "status", QStringLiteral("fault"));
                }
        });
    });
}

void HelicalReconStudioDialog::showCorCandidateInCanvas(int index, bool preserveZoom) {
    if (index < 0 || index >= static_cast<int>(lastCorCandidates_.size())) return;
    const auto &cand = lastCorCandidates_[static_cast<std::size_t>(index)];
    if (cand.sliceWidth <= 0 || cand.sliceHeight <= 0 ||
        cand.slicePixels.size() < static_cast<std::size_t>(cand.sliceWidth) * cand.sliceHeight) {
        return;
    }

    recon::ReconSliceResult sr;
    sr.ok = true;
    sr.width = cand.sliceWidth;
    sr.height = cand.sliceHeight;
    sr.zMm = lastCorZMm_;
    sr.uCorPx = cand.uCorPx;
    sr.pixels = cand.slicePixels;
    sr.backendUsed = ct::i18n::tr("COR Candidate");

    std::vector<float> sample;
    const std::size_t n = sr.pixels.size();
    const std::size_t step = std::max<std::size_t>(1, n / 32768);
    sample.reserve(n / step + 1);
    float mn = 0.0f, mx = 0.0f;
    bool hasFinite = false;
    for (std::size_t i = 0; i < n; i += step) {
        const float v = sr.pixels[i];
        if (std::isfinite(v)) {
            if (!hasFinite) { mn = mx = v; hasFinite = true; }
            else { mn = std::min(mn, v); mx = std::max(mx, v); }
            sample.push_back(v);
        }
    }
    if (!sample.empty()) {
        std::sort(sample.begin(), sample.end());
        sr.minVal = mn;
        sr.maxVal = mx;
        sr.p01Val = sample[sample.size() * 1 / 100];
        sr.p995Val = sample[sample.size() * 995 / 1000];
    }

    const bool keepView = preserveZoom && sliceCanvas_->hasImage() &&
                          sliceCanvas_->imageSize() == QSize(sr.width, sr.height);
    const auto prevView = sliceCanvas_->viewState();

    lastSlice_ = std::move(sr);
    const double vox = cand.voxelSizeMm > 1e-6 ? cand.voxelSizeMm : voxelSizeSpin_->value();
    const auto loaded = makeLoadedFloatSlice(lastSlice_, vox);
    sliceCanvas_->applyLoadedCtImage(loaded, QStringLiteral("COR %1 px").arg(cand.uCorPx, 0, 'f', 2));
    if (keepView) {
        sliceCanvas_->setViewState(prevView, false);
    } else {
        sliceCanvas_->fitToWindow();
    }
    viewTabs_->setCurrentIndex(1);
    openMainBtn_->setEnabled(!busy_ && hooks_.openInMainWindow);
    sliceInfoLabel_->setText(
        ct::i18n::tr("COR = %1 px · %2×%3 · Z=%4 mm · S=%5 (scroll to zoom, click tiles below to compare)")
            .arg(cand.uCorPx, 0, 'f', 2)
            .arg(cand.sliceWidth).arg(cand.sliceHeight)
            .arg(lastCorZMm_, 0, 'f', 2)
            .arg(cand.combinedScore * 1000.0, 0, 'f', 2));
}

} // namespace ct::detail
