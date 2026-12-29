#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "i18n/TranslatorLoader.h"
#include "io/CtImageCodec.h"
#include "ui/components/ImageCanvas.h"

#include <QCoreApplication>
#include <QDir>
#include <QMetaObject>
#include <QPointer>
#include <QThreadPool>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>

namespace ct::detail {

void HelicalReconStudioDialog::startBatchQueueExecution(bool retryFailedOnly) {
    if (busy_ || batchQueueItems_.empty()) return;

    const auto outMode = static_cast<recon::BatchQueueOutputMode>(batchOutputModeCombo_->currentData().toInt());
    if (outMode == recon::BatchQueueOutputMode::UnifiedRoot && batchOutputRootEdit_->text().trimmed().isEmpty()) {
        onBatchBrowseOutputRoot();
        if (batchOutputRootEdit_->text().trimmed().isEmpty()) return;
    }

    recon::BatchQueueOptions opts;
    opts.outputMode = outMode;
    opts.unifiedOutputRoot = (outMode == recon::BatchQueueOutputMode::UnifiedRoot)
                                 ? batchOutputRootEdit_->text().trimmed()
                                 : QString();
    opts.expandXYFrac = 0.05;
    opts.expandZFrac = batchExpandZSpin_ ? (batchExpandZSpin_->value() * 0.01) : 0.10;
    opts.useHighestAccuracyCor = true;
    opts.fallbackToHeaderCorOnFailure = batchFallbackCorCheck_ && batchFallbackCorCheck_->isChecked();
    opts.retryFailedOnly = retryFailedOnly;

    const auto uiGeom = readGeometryFromUi();
    opts.darkFlatTemplate = uiGeom.darkFlat;
    opts.artifactsTemplate = uiGeom.artifacts;
    opts.cbctFilterKernel = uiGeom.filterKernel;
    opts.cbctProjectorModel = uiGeom.projectorModel;
    opts.cbctShortScanMode = uiGeom.shortScanMode;
    opts.cbctOffsetScan = uiGeom.offsetScan;

    opts.corTemplate.useProjectionCoarseInit = corUseProjInitCheck_->isChecked();
    opts.corTemplate.coarseHalfRangePx = corCoarseHalfSpin_->value();
    opts.corTemplate.coarseStepPx = corCoarseStepSpin_->value();
    opts.corTemplate.fineHalfRangePx = corFineHalfSpin_->value();
    opts.corTemplate.fineStepPx = corFineStepSpin_->value();
    opts.corTemplate.previewBinFactor = 1; // Highest accuracy 1x sweep

    opts.exportTemplate = readExportOptsFromUi();
    // Always estimate 16-bit window per scan in batch mode so one scan's density never clips another.
    opts.exportTemplate.autoEstimateWindow = true;
    opts.hardwareProfile = readHardwareProfile();
    opts.hardwareOverrides = readHardwareOverrides();
    opts.preferredBackend = readBackendFromUi();

    // Reset output dirs for items about to run according to current output policy
    const bool outPolicyChanged =
        (outMode != lastBatchOutMode_) || (opts.unifiedOutputRoot != lastBatchOutRoot_);
    lastBatchOutMode_ = outMode;
    lastBatchOutRoot_ = opts.unifiedOutputRoot;
    auto resetRunOutputs = [](recon::BatchQueueItem &it) {
        it.errorText.clear(); it.summaryText.clear(); it.centerSourceText.clear();
        it.usedFallbackCor = false; it.vCenterSearchCalls = 0; it.corSearchCalls = 0;
        it.calibratedCorPx = 0.0; it.calibratedVCenterPx = 0.0; it.usedRoi = {};
        it.slicesWritten = 0; it.slicesSkipped = 0; it.totalSlices = 0;
        it.elapsedSec = 0.0; it.backendUsed.clear(); it.volumeDimsText.clear();
        it.axialRayReachMinMm = 0.0; it.axialRayReachMaxMm = 0.0;
        it.uncoveredSliceCount = 0; it.coverageSummaryText.clear();
    };
    if (!retryFailedOnly) {
        for (auto &it : batchQueueItems_) {
            if (it.enabled) {
                it.outputDir.clear();
                resetRunOutputs(it);
                it.state = recon::BatchQueueItemState::Pending;
            }
        }
        refreshBatchQueueTable();
    } else {
        for (auto &it : batchQueueItems_) {
            if (it.enabled && (it.state == recon::BatchQueueItemState::Failed ||
                               it.state == recon::BatchQueueItemState::Canceled ||
                               it.state == recon::BatchQueueItemState::Pending)) {
                resetRunOutputs(it);
                if (outPolicyChanged || it.outputDir.isEmpty() || !QDir(it.outputDir).exists()) {
                    it.outputDir.clear();
                }
            }
        }
    }

    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
    setBusyState(true, ct::i18n::tr("Batch Queue Running..."));
    progressBar_->setRange(0, 100);
    progressBar_->setValue(0);

    auto cancel = cancelFlag_;
    auto alive = dialogAlive_;
    if (hooks_.beginTask) {
        activeShellTaskId_ = hooks_.beginTask(
            ct::i18n::tr("Batch CT Reconstruction Queue"), 0,
            [cancel]() { if (cancel) cancel->store(true); });
    }

    auto itemsCopy = batchQueueItems_;
    QPointer<HelicalReconStudioDialog> self(this);
    auto postUi = [alive, self](std::function<void(HelicalReconStudioDialog *)> fn) {
        QCoreApplication *app = QCoreApplication::instance();
        if (!app || !alive || !alive->load()) return;
        QMetaObject::invokeMethod(
            app,
            [alive, self, fn = std::move(fn)]() {
                if (!alive || !alive->load() || !self) return;
                fn(self.data());
            },
            Qt::QueuedConnection);
    };

    QThreadPool::globalInstance()->start([postUi, itemsCopy = std::move(itemsCopy), opts, cancel]() mutable {
        auto itemCb = [postUi](int index, const recon::BatchQueueItem &updated) {
            postUi([index, updated](HelicalReconStudioDialog *dlg) {
                if (index < 0 || index >= static_cast<int>(dlg->batchQueueItems_.size())) return;
                dlg->batchQueueItems_[static_cast<std::size_t>(index)] = updated;
                dlg->updateBatchQueueRow(index);
                dlg->updateBatchQueueControls();
            });
        };

        auto progCb = [postUi](const recon::BatchQueueProgress &bp) {
            postUi([bp](HelicalReconStudioDialog *dlg) {
                const double itemFrac =
                    (bp.itemProgress.totalSlices > 0)
                        ? (static_cast<double>(bp.itemProgress.completedSlices) / bp.itemProgress.totalSlices)
                        : ((bp.itemProgress.slabViews > 0)
                               ? (static_cast<double>(bp.itemProgress.currentView) / bp.itemProgress.slabViews)
                               : 0.0);
                const double totalFrac =
                    (bp.totalEnabled > 0)
                        ? ((static_cast<double>(bp.completedCount) + std::clamp(itemFrac, 0.0, 1.0)) /
                           static_cast<double>(bp.totalEnabled))
                        : 0.0;
                const int pct = std::clamp(static_cast<int>(std::llround(totalFrac * 100.0)), 0, 100);
                dlg->progressBar_->setRange(0, 100);
                dlg->progressBar_->setValue(pct);
                dlg->telemetryLabel_->setText(bp.stageText);
                if (dlg->hooks_.updateTask && dlg->activeShellTaskId_ > 0) {
                    dlg->hooks_.updateTask(dlg->activeShellTaskId_, pct, bp.stageText);
                }
            });
        };

        auto prevCb = [postUi](int index, const recon::ReconSliceResult &sl,
                               const recon::OrthogonalScoutResult &sc,
                               const recon::ReconRoiBox &roi,
                               double corPx) {
            postUi([index, sl, sc, roi, corPx](HelicalReconStudioDialog *dlg) {
                dlg->lastSlice_ = sl;
                if (dlg->sliceCanvas_ && sl.width > 0 && sl.height > 0 &&
                    sl.pixels.size() == static_cast<std::size_t>(sl.width) * sl.height) {
                    io::LoadedCtImage loaded;
                    auto desc = std::make_shared<io::ImageDataDescriptor>();
                    desc->type = io::RawPixelType::Float32;
                    desc->width = sl.width;
                    desc->height = sl.height;
                    desc->bits = 32;
                    desc->low = sl.minVal;
                    desc->high = sl.maxVal;
                    desc->finite = static_cast<qsizetype>(sl.width) * sl.height;
                    const qsizetype byteCount = static_cast<qsizetype>(sl.pixels.size() * sizeof(float));
                    desc->storage.resize(byteCount);
                    if (byteCount > 0) {
                        std::memcpy(desc->storage.data(), sl.pixels.data(), static_cast<std::size_t>(byteCount));
                    }
                    QImage img16(sl.width, sl.height, QImage::Format_Grayscale16);
                    const float span = std::max(1e-6f, sl.maxVal - sl.minVal);
                    const float inv = 65535.0f / span;
                    for (int y = 0; y < sl.height; ++y) {
                        const float *src = sl.pixels.data() + static_cast<std::size_t>(y) * sl.width;
                        auto *dst = reinterpret_cast<quint16 *>(img16.scanLine(y));
                        for (int x = 0; x < sl.width; ++x) {
                            const float s = std::clamp((src[x] - sl.minVal) * inv, 0.0f, 65535.0f);
                            dst[x] = static_cast<quint16>(s + 0.5f);
                        }
                    }
                    loaded.native = desc;
                    loaded.image = img16;
                    loaded.validBits = 16;
                    loaded.formatDescription = QStringLiteral("CT Batch Preview Float32");
                    loaded.hasWindowPreset = true;
                    const double lo = std::min<double>(sl.p01Val, sl.p995Val);
                    const double hi = std::max<double>(lo + 1e-4, sl.p995Val);
                    loaded.windowWidth = hi - lo;
                    loaded.windowCenter = 0.5 * (lo + hi);
                    dlg->sliceCanvas_->applyLoadedCtImage(loaded, QStringLiteral("Batch Recon Preview"));
                    dlg->sliceCanvas_->fitToWindow();
                }
                if (dlg->sliceInfoLabel_) {
                    const QString name = (index >= 0 && index < static_cast<int>(dlg->batchQueueItems_.size()))
                                             ? dlg->batchQueueItems_[static_cast<std::size_t>(index)].displayName
                                             : QString();
                    dlg->sliceInfoLabel_->setText(
                        ct::i18n::tr("%1 · %2×%3 · Z=%4 mm · COR=%5 px (%6)")
                            .arg(name).arg(sl.width).arg(sl.height)
                            .arg(sl.zMm, 0, 'f', 2).arg(corPx, 0, 'f', 2).arg(sl.backendUsed));
                }
                if (sc.ok && dlg->front0Canvas_ && dlg->side90Canvas_) {
                    const double s0 = sc.effectiveShiftSignFront();
                    const double s180 = sc.effectiveShiftSignBack();
                    const double s90 = sc.effectiveShiftSignSidePrimary();
                    const double s270 = sc.effectiveShiftSignSideOpposite();
                    dlg->front0Canvas_->setDualScoutData(
                        sc.front0Deg, sc.back180Deg, sc.width, sc.height,
                        sc.uMinMm, sc.uMaxMm, sc.zMinMm, sc.zMaxMm,
                        sc.validZMinMm, sc.validZMaxMm, sc.baseCorPx, sc.isoMmPerDetPx, s0, s180,
                        sc.frontPrimaryAngleDeg, sc.frontOppositeAngleDeg);
                    dlg->side90Canvas_->setDualScoutData(
                        sc.side90Deg, sc.side270Deg, sc.width, sc.height,
                        sc.uMinMm, sc.uMaxMm, sc.zMinMm, sc.zMaxMm,
                        sc.validZMinMm, sc.validZMaxMm, sc.baseCorPx, sc.isoMmPerDetPx, s90, s270,
                        sc.sidePrimaryAngleDeg, sc.sideOppositeAngleDeg);
                    dlg->front0Canvas_->setCurrentCorPx(corPx);
                    dlg->side90Canvas_->setCurrentCorPx(corPx);
                    dlg->front0Canvas_->setRoiMm(roi.yMinMm, roi.yMaxMm, roi.zMinMm, roi.zMaxMm);
                    dlg->side90Canvas_->setRoiMm(roi.xMinMm, roi.xMaxMm, roi.zMinMm, roi.zMaxMm);
                }
            });
        };

        const recon::BatchQueueSummary summary = recon::runReconBatchQueue(
            std::move(itemsCopy), opts, cancel.get(), itemCb, progCb, prevCb);

        postUi([summary](HelicalReconStudioDialog *dlg) {
            dlg->batchQueueItems_ = summary.items;
            dlg->refreshBatchQueueTable();
            dlg->progressBar_->setRange(0, 100);
            dlg->progressBar_->setValue(summary.canceled ? dlg->progressBar_->value() : 100);

            const QString msg = ct::i18n::tr("Batch queue finished: %1/%2 completed, %3 failed (%4 min)")
                                    .arg(summary.completedItems)
                                    .arg(summary.enabledItems)
                                    .arg(summary.failedItems)
                                    .arg(summary.totalElapsedSec / 60.0, 0, 'f', 1);
            dlg->telemetryLabel_->setText(msg);

            if (dlg->hooks_.finishTask && dlg->activeShellTaskId_ > 0) {
                dlg->hooks_.finishTask(dlg->activeShellTaskId_);
                dlg->activeShellTaskId_ = 0;
            }
            if (summary.canceled) {
                dlg->setBusyState(false, ct::i18n::tr("Canceled"));
            } else if (summary.failedItems > 0) {
                dlg->setBusyState(false, ct::i18n::tr("Completed with Errors"));
            } else {
                dlg->setBusyState(false, ct::i18n::tr("Completed"));
            }
        });
    });
}

} // namespace ct::detail
