#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "AppSettings.h"
#include "i18n/TranslatorLoader.h"
#include "io/CtImageCodec.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalEngine.h"
#include "ui/components/ImageCanvas.h"
#include "ui/components/UiPrimitives.h"

#include <QDir>
#include <QFileDialog>
#include <QMetaObject>
#include <QPointer>
#include <QStandardPaths>
#include <QThreadPool>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ct::detail {
namespace {

io::LoadedCtImage makeLoadedFloatSlice(const helical::ReconSliceResult &res, double voxelMm) {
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
    loaded.formatDescription = QStringLiteral("Helical Katsevich Float32");
    loaded.hasWindowPreset = true;
    const double lo = std::min<double>(res.p01Val, res.p995Val);
    const double hi = std::max<double>(res.p01Val + 1e-4, res.p995Val);
    loaded.windowCenter = 0.5 * (lo + hi);
    loaded.windowWidth = std::max(1e-4, hi - lo);
    return loaded;
}

} // namespace

void HelicalReconStudioDialog::onBrowseInputDir() {
    const QString init = inputDirEdit_->text().isEmpty() ? AppSettings::instance().lastImageDirectory() : inputDirEdit_->text();
    const QString dir = QFileDialog::getExistingDirectory(this, ct::i18n::tr("Select Projection Directory"), init);
    if (!dir.isEmpty()) {
        loadDirectory(dir);
    }
}

void HelicalReconStudioDialog::onBrowseOutputDir() {
    const QString init = outputDirEdit_->text().isEmpty() ? AppSettings::instance().exportDirectory() : outputDirEdit_->text();
    const QString dir = QFileDialog::getExistingDirectory(this, ct::i18n::tr("Select Output Directory"), init);
    if (!dir.isEmpty()) {
        outputDirEdit_->setText(dir);
    }
}

void HelicalReconStudioDialog::onBrowseAirFile() {
    const QString path = QFileDialog::getOpenFileName(
        this, ct::i18n::tr("Select External Air / Flat-Field File"),
        inputDirEdit_->text(), ct::i18n::tr("Images / RVCT (*.tif *.tiff *.rvct *.raw *.*)"));
    if (!path.isEmpty()) {
        airFileEdit_->setText(path);
    }
}

void HelicalReconStudioDialog::loadDirectory(const QString &dirPath) {
    inputDirEdit_->setText(dirPath);
    if (outputDirEdit_->text().trimmed().isEmpty()) {
        QDir d(dirPath);
        d.cdUp();
        outputDirEdit_->setText(d.filePath(QStringLiteral("Recon_Helical_16bit")));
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

    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
    setBusyState(true, ct::i18n::tr("Loading..."));
    progressBar_->setRange(0, 0);
    telemetryLabel_->setText(ct::i18n::tr("Scanning projection metadata, estimating air field, and building 0°/90° scouts..."));

    const bool reuseEditedParams = scanInfo_.valid && scanInfo_.directory == dir;
    const auto editedParams = readParamsFromUi();
    auto cancel = cancelFlag_;
    QPointer<HelicalReconStudioDialog> self(this);

    QThreadPool::globalInstance()->start([self, dir, reuseEditedParams, editedParams, cancel]() {
        helical::DatasetScanInfo info = helical::scanProjectionDataset(dir);
        helical::HelicalGeometryParams params = reuseEditedParams ? editedParams : info.detectedParams;
        helical::AirFieldCache airCache;
        QString airErr;
        helical::OrthogonalScoutResult scouts;
        if (info.valid) {
            if (helical::ensureAirField(info, params, &airCache, &airErr)) {
                scouts = helical::buildOrthogonalHelicalScouts(info, params, airCache.pixels, cancel.get());
            } else {
                scouts.errorText = airErr;
            }
        }
        QMetaObject::invokeMethod(
            self,
            [self, info = std::move(info), params, reuseEditedParams, airCache = std::move(airCache), scouts = std::move(scouts)]() mutable {
                if (!self) return;
                self->progressBar_->setRange(0, 100);
                self->progressBar_->setValue(100);
                if (!info.valid) {
                    self->setBusyState(false, ct::i18n::tr("Load Failed"));
                    ui::setPropertyIfChanged(self->statusLed_, "status", QStringLiteral("fault"));
                    self->telemetryLabel_->setText(info.errorText);
                    return;
                }
                self->scanInfo_ = std::move(info);
                self->airCache_ = std::move(airCache);
                if (!reuseEditedParams) {
                    self->applyParamsToUi(params);
                    self->applyRoiToUi(self->scanInfo_.suggestedRoi);
                    self->syncPreviewZUi(0.5 * (self->scanInfo_.suggestedRoi.zMinMm + self->scanInfo_.suggestedRoi.zMaxMm));
                }
                self->datasetSummaryLabel_->setText(
                    ct::i18n::tr("%1 frames · %2").arg(self->scanInfo_.framePaths.size()).arg(self->scanInfo_.metadataSourceSummary));
                self->airSummaryLabel_->setText(self->airCache_.summary.isEmpty() ? scouts.errorText : self->airCache_.summary);

                if (scouts.ok) {
                    self->lastScouts_ = std::move(scouts);
                    const double s0 = self->lastScouts_.rotationCcw ? -1.0 : +1.0;
                    const double s180 = -s0;
                    const double s90 = self->lastScouts_.rotationCcw ? +1.0 : -1.0;
                    const double s270 = -s90;
                    self->front0Canvas_->setDualScoutData(
                        self->lastScouts_.front0Deg, self->lastScouts_.back180Deg,
                        self->lastScouts_.width, self->lastScouts_.height,
                        self->lastScouts_.uMinMm, self->lastScouts_.uMaxMm,
                        self->lastScouts_.zMinMm, self->lastScouts_.zMaxMm,
                        self->lastScouts_.validZMinMm, self->lastScouts_.validZMaxMm,
                        self->lastScouts_.baseCorPx, self->lastScouts_.isoMmPerDetPx, s0, s180);
                    self->side90Canvas_->setDualScoutData(
                        self->lastScouts_.side90Deg, self->lastScouts_.side270Deg,
                        self->lastScouts_.width, self->lastScouts_.height,
                        self->lastScouts_.uMinMm, self->lastScouts_.uMaxMm,
                        self->lastScouts_.zMinMm, self->lastScouts_.zMaxMm,
                        self->lastScouts_.validZMinMm, self->lastScouts_.validZMaxMm,
                        self->lastScouts_.baseCorPx, self->lastScouts_.isoMmPerDetPx, s90, s270);
                    self->front0Canvas_->setCurrentCorPx(self->corSpin_->value());
                    self->side90Canvas_->setCurrentCorPx(self->corSpin_->value());
                    self->syncRoiToCanvases();
                    self->syncPreviewZUi(self->previewZSpin_->value());
                    self->viewTabs_->setCurrentIndex(0);
                    self->telemetryLabel_->setText(
                        ct::i18n::tr("Loaded %1 frames · 4-angle overlays (0°+180° / 90°+270°) ready. Frame outer silhouette to avoid clipping.")
                            .arg(self->scanInfo_.framePaths.size()));
                    self->setBusyState(false, ct::i18n::tr("Scouts Ready"));
                } else {
                    self->telemetryLabel_->setText(scouts.errorText);
                    self->setBusyState(false, ct::i18n::tr("Scout Error"));
                }
                self->refreshScheduleSummary();
            },
            Qt::QueuedConnection);
    });
}

void HelicalReconStudioDialog::onRunAutoCor() {
    if (busy_ || !scanInfo_.valid) return;
    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
    setBusyState(true, ct::i18n::tr("Calibrating COR..."));
    progressBar_->setRange(0, 0);

    const auto info = scanInfo_;
    const auto params = readParamsFromUi();
    const auto roi = readRoiFromUi();
    const auto airCacheSnapshot = airCache_;
    const auto profile = readHardwareProfile();
    helical::CorSearchOptions opts;
    opts.zMm = previewZSpin_->value();
    opts.useProjectionCoarseInit = corUseProjInitCheck_->isChecked();
    opts.manualCenterPx = corSpin_->value();
    opts.coarseHalfRangePx = corCoarseHalfSpin_->value();
    opts.coarseStepPx = corCoarseStepSpin_->value();
    opts.fineHalfRangePx = corFineHalfSpin_->value();
    opts.fineStepPx = corFineStepSpin_->value();
    opts.previewBinFactor = corBinCombo_->currentData().toInt();

    auto cancel = cancelFlag_;
    QPointer<HelicalReconStudioDialog> self(this);

    QThreadPool::globalInstance()->start([self, info, params, roi, airCache = airCacheSnapshot, opts, profile, cancel]() mutable {
        auto cb = [self](const helical::ReconProgress &p) {
            QMetaObject::invokeMethod(self, [self, p]() { if (self) self->updateStatusTelemetry(p); }, Qt::QueuedConnection);
        };
        helical::CorSearchResult res;
        bool airUpdated = false;
        QString airErr;
        if (!helical::ensureAirField(info, params, &airCache, &airErr, &airUpdated)) {
            res.errorText = airErr;
        } else {
            res = helical::calibrateCorTwoStage(info, params, roi, airCache.pixels, opts, profile, cancel.get(), cb);
        }
        QMetaObject::invokeMethod(
            self,
            [self, res = std::move(res), corZ = opts.zMm, airCache = std::move(airCache), airUpdated]() mutable {
                if (!self) return;
                if (airUpdated) {
                    self->airCache_ = std::move(airCache);
                    self->airSummaryLabel_->setText(self->airCache_.summary);
                }
                self->progressBar_->setRange(0, 100);
                self->progressBar_->setValue(res.ok ? 100 : 0);
                if (res.ok) {
                    self->corSpin_->setValue(res.bestCorPx);
                    self->lastCorCandidates_ = std::move(res.fineCandidates);
                    self->lastCorZMm_ = corZ;
                    self->setCorStripExpanded(true);
                    self->corStrip_->setCandidates(self->lastCorCandidates_, res.bestCorPx);
                    int bestTileIdx = 0;
                    double bestDiff = 1e18;
                    for (std::size_t i = 0; i < self->lastCorCandidates_.size(); ++i) {
                        const double d = std::abs(self->lastCorCandidates_[i].uCorPx - res.bestCorPx);
                        if (d < bestDiff) {
                            bestDiff = d;
                            bestTileIdx = static_cast<int>(i);
                        }
                    }
                    self->showCorCandidateInCanvas(bestTileIdx, /*preserveZoom=*/false);
                    self->corResultLabel_->setText(res.summary);
                    self->telemetryLabel_->setText(
                        ct::i18n::tr("COR calibrated: %1 · Click tiles below to zoom-compare edges").arg(res.summary));
                    self->setBusyState(false, ct::i18n::tr("COR Ready"));
                } else {
                    self->corResultLabel_->setText(res.errorText);
                    self->telemetryLabel_->setText(res.errorText);
                    self->setBusyState(false, ct::i18n::tr("COR Failed"));
                }
            },
            Qt::QueuedConnection);
    });
}

void HelicalReconStudioDialog::onPreviewSingleSlice() {
    if (busy_ || !scanInfo_.valid) return;
    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
    setBusyState(true, ct::i18n::tr("Reconstructing Slice..."));
    progressBar_->setRange(0, 100);
    progressBar_->setValue(0);

    const auto info = scanInfo_;
    const auto params = readParamsFromUi();
    const auto roi = readRoiFromUi();
    const auto airCacheSnapshot = airCache_;
    const double zMm = previewZSpin_->value();
    const auto profile = readHardwareProfile();
    auto cancel = cancelFlag_;
    QPointer<HelicalReconStudioDialog> self(this);

    QThreadPool::globalInstance()->start([self, info, params, roi, airCache = airCacheSnapshot, zMm, profile, cancel]() mutable {
        auto cb = [self](const helical::ReconProgress &p) {
            QMetaObject::invokeMethod(self, [self, p]() { if (self) self->updateStatusTelemetry(p); }, Qt::QueuedConnection);
        };
        helical::ReconSliceResult res;
        bool airUpdated = false;
        QString airErr;
        if (!helical::ensureAirField(info, params, &airCache, &airErr, &airUpdated)) {
            res.errorText = airErr;
        } else {
            res = helical::reconstructSingleSlice(info, params, roi, airCache.pixels, zMm, profile, cancel.get(), cb);
        }
        QMetaObject::invokeMethod(
            self,
            [self, res = std::move(res), vox = params.voxelSizeMm, airCache = std::move(airCache), airUpdated]() mutable {
                if (!self) return;
                if (airUpdated) {
                    self->airCache_ = std::move(airCache);
                    self->airSummaryLabel_->setText(self->airCache_.summary);
                }
                self->progressBar_->setValue(res.ok ? 100 : 0);
                if (res.ok) {
                    const bool sameDims = self->sliceCanvas_->hasImage() &&
                                          self->sliceCanvas_->imageSize() == QSize(res.width, res.height);
                    const auto prevView = self->sliceCanvas_->viewState();
                    self->lastSlice_ = std::move(res);
                    const auto loaded = makeLoadedFloatSlice(self->lastSlice_, vox);
                    self->sliceCanvas_->applyLoadedCtImage(loaded, QStringLiteral("Helical Preview"));
                    if (sameDims) {
                        self->sliceCanvas_->setViewState(prevView, false);
                    } else {
                        self->sliceCanvas_->fitToWindow();
                    }
                    self->viewTabs_->setCurrentIndex(1);
                    if (self->autoWindowCheck_->isChecked()) {
                        self->floatMinSpin_->setValue(std::max(0.0, static_cast<double>(self->lastSlice_.p01Val)));
                        self->floatMaxSpin_->setValue(std::max(static_cast<double>(self->lastSlice_.p01Val) + 0.005,
                                                               static_cast<double>(self->lastSlice_.p995Val) * 1.35));
                    }
                    self->sliceInfoLabel_->setText(
                        ct::i18n::tr("%1×%2 · Z=%3 mm · COR=%4 px · %5 (%6 s) · [%7, %8]")
                            .arg(self->lastSlice_.width).arg(self->lastSlice_.height)
                            .arg(self->lastSlice_.zMm, 0, 'f', 2)
                            .arg(self->lastSlice_.uCorPx, 0, 'f', 2)
                            .arg(self->lastSlice_.backendUsed)
                            .arg(self->lastSlice_.elapsedSec, 0, 'f', 2)
                            .arg(self->lastSlice_.p01Val, 0, 'f', 4)
                            .arg(self->lastSlice_.p995Val, 0, 'f', 4));
                    self->telemetryLabel_->setText(self->sliceInfoLabel_->text());
                    self->setBusyState(false, ct::i18n::tr("Preview Ready"));
                } else {
                    self->telemetryLabel_->setText(res.errorText);
                    self->setBusyState(false, ct::i18n::tr("Preview Failed"));
                }
            },
            Qt::QueuedConnection);
    });
}

void HelicalReconStudioDialog::onOpenSliceInMainWindow() {
    if (!lastSlice_.ok || !hooks_.openInMainWindow) return;
    const QString tmpDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    const QString path = QDir(tmpDir).filePath(
        QStringLiteral("ctstudio_helical_z%1_cor%2.tiff")
            .arg(lastSlice_.zMm, 0, 'f', 2)
            .arg(lastSlice_.uCorPx, 0, 'f', 2));
    QString err;
    if (helical::saveSliceTiffFloat32(path, lastSlice_.pixels.data(), lastSlice_.width, lastSlice_.height,
                                      voxelSizeSpin_->value(), &err)) {
        lastPreviewTempPath_ = path;
        hooks_.openInMainWindow(path);
    } else {
        telemetryLabel_->setText(err);
    }
}

void HelicalReconStudioDialog::onStartBatchExport() {
    if (busy_ || !scanInfo_.valid) return;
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
            ct::i18n::tr("Helical CT Volume Reconstruction"), 0,
            [cancel]() { if (cancel) cancel->store(true); });
    }

    const auto info = scanInfo_;
    const auto params = readParamsFromUi();
    const auto roi = readRoiFromUi();
    const auto airCacheSnapshot = airCache_;
    const auto profile = readHardwareProfile();
    const auto overrides = readHardwareOverrides();
    auto cancel = cancelFlag_;
    QPointer<HelicalReconStudioDialog> self(this);

    QThreadPool::globalInstance()->start([self, info, params, roi, airCache = airCacheSnapshot, expOpts, profile, overrides, cancel]() mutable {
        auto cb = [self](const helical::ReconProgress &p) {
            QMetaObject::invokeMethod(self, [self, p]() { if (self) self->updateStatusTelemetry(p); }, Qt::QueuedConnection);
        };
        helical::ReconBatchResult res;
        bool airUpdated = false;
        QString airErr;
        if (!helical::ensureAirField(info, params, &airCache, &airErr, &airUpdated)) {
            res.errorText = airErr;
        } else {
            res = helical::reconstructVolumeBatch(info, params, roi, airCache.pixels, expOpts, profile, overrides, cancel.get(), cb);
        }
        QMetaObject::invokeMethod(
            self,
            [self, res = std::move(res), airCache = std::move(airCache), airUpdated]() mutable {
                if (!self) return;
                if (airUpdated) {
                    self->airCache_ = std::move(airCache);
                    self->airSummaryLabel_->setText(self->airCache_.summary);
                }
                if (self->hooks_.finishTask && self->activeShellTaskId_ > 0) {
                    self->hooks_.finishTask(self->activeShellTaskId_);
                    self->activeShellTaskId_ = 0;
                }
                self->progressBar_->setValue(res.ok ? 100 : 0);
                if (res.ok) {
                    self->telemetryLabel_->setText(
                        ct::i18n::tr("Exported %1 slices (%2 skipped) in %3 min · Window [%4, %5]")
                            .arg(res.slicesWritten).arg(res.slicesSkipped)
                            .arg(res.elapsedSec / 60.0, 0, 'f', 1)
                            .arg(res.usedFloatMin, 0, 'f', 5)
                            .arg(res.usedFloatMax, 0, 'f', 5));
                    self->setBusyState(false, ct::i18n::tr("Completed"));
                } else if (res.canceled) {
                    self->telemetryLabel_->setText(ct::i18n::tr("Export canceled (%1 slices already saved; resumable)")
                                                       .arg(res.slicesWritten + res.slicesSkipped));
                    self->setBusyState(false, ct::i18n::tr("Canceled"));
                } else {
                    self->telemetryLabel_->setText(res.errorText);
                    self->setBusyState(false, ct::i18n::tr("Export Failed"));
                    ui::setPropertyIfChanged(self->statusLed_, "status", QStringLiteral("fault"));
                }
            },
            Qt::QueuedConnection);
    });
}

void HelicalReconStudioDialog::onCancelActiveWork() {
    if (cancelFlag_) cancelFlag_->store(true);
    telemetryLabel_->setText(ct::i18n::tr("Stopping active reconstruction job..."));
}

void HelicalReconStudioDialog::showCorCandidateInCanvas(int index, bool preserveZoom) {
    if (index < 0 || index >= static_cast<int>(lastCorCandidates_.size())) return;
    const auto &cand = lastCorCandidates_[static_cast<std::size_t>(index)];
    if (cand.sliceWidth <= 0 || cand.sliceHeight <= 0 ||
        cand.slicePixels.size() < static_cast<std::size_t>(cand.sliceWidth) * cand.sliceHeight) {
        return;
    }

    helical::ReconSliceResult sr;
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
    float mn = sr.pixels[0], mx = sr.pixels[0];
    for (std::size_t i = 0; i < n; i += step) {
        const float v = sr.pixels[i];
        if (std::isfinite(v)) {
            mn = std::min(mn, v);
            mx = std::max(mx, v);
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
