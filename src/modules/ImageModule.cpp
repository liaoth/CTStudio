#include "CtModules.h"
#include "modules/ModuleHelpers.h"

#include "AppSettings.h"
#include "NotificationManager.h"
#include "TestImages.h"
#include "imaging/ImageDocument.h"
#include "io/CtImageCodec.h"
#include "ui/components/EmptyWorkspaceGuideWidget.h"
#include "ui/components/FileExplorerPanel.h"
#include "ui/dialogs/AdvancedImageDialogs.h"
#include "ui/dialogs/BatchStudio.h"
#include "ui/dialogs/DisplayAnalysisDialogs.h"
#include "ui/dialogs/ImageToolDialogs.h"
#include "ui/dialogs/RawImportDialog.h"
#include "ui/viewport/IImageViewportRenderer.h"
#include "ui/windows/ImageWindow.h"

#include <workbench/CommandRegistry.h>

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonObject>
#include <QLayout>
#include <QMenu>
#include <QOpenGLWidget>
#include <QPromise>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace ct {

using workbench::CommandPlacement;
using workbench::DockLocation;
using workbench::PanelPlacement;

ImageModule::ImageModule(workbench::WorkbenchShell &shell) : shell_(shell) {}

ImageModule::~ImageModule() {
    if (alive_) *alive_ = false;
    if (auto *g = shell_.emptyWorkspaceWidget();
        g && g->objectName() == QStringLiteral("EmptyWorkspaceGuide")) {
        shell_.setEmptyWorkspaceWidget(nullptr);
    }
    auto safeDelete = [](auto &ptr) {
        if (ptr && !ptr->parent()) delete ptr;
    };
    safeDelete(filterDialog_);
    safeDelete(metrologyDialog_);
    safeDelete(measureListDialog_);
    safeDelete(windowLevelDialog_);
    safeDelete(lineProfileDialog_);
    safeDelete(calibrationDialog_);
    safeDelete(fftDialog_);
    safeDelete(presetRecipeDialog_);
    safeDelete(multiImageDialog_);
}

QString ImageModule::moduleId() const { return QStringLiteral("ct.image"); }

QString ImageModule::nextId() {
    QString id;
    do { id = QStringLiteral("image.%1").arg(++nextSequence_); }
    while (shell_.documentIds().contains(id));
    return id;
}

BatchTaskHooks ImageModule::makeBatchTaskHooks() {
    BatchTaskHooks hooks;
    auto alive = alive_;
    hooks.beginTask = [this, alive](const QString &title, int pct, std::function<void()> onCancel) {
        return *alive ? shell_.beginTask(title, pct, std::move(onCancel)) : 0;
    };
    hooks.updateTask = [this, alive](int tid, int pct, const QString &detail) {
        if (*alive) shell_.updateTask(tid, pct, detail);
    };
    hooks.finishTask = [this, alive](int tid) {
        if (*alive) shell_.finishTask(tid);
    };
    hooks.openInMainWindow = [this, alive](const QString &path) {
        if (*alive) openFile(path);
    };
    return hooks;
}

std::optional<std::pair<double, double>> ImageModule::computeSequenceRange(ImageWindow *target) const {
    QString targetSeries;
    if (target && target->canvas() && target->canvas()->activeBuffer().native) {
        targetSeries = target->canvas()->activeBuffer().native->series;
    }
    double lo = std::numeric_limits<double>::infinity();
    double hi = -std::numeric_limits<double>::infinity();
    for (const auto &docId : shell_.documentIds()) {
        auto *w = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId));
        if (!w || !w->hasImage() || !w->canvas()) continue;
        const auto &buf = w->canvas()->activeBuffer();
        if (auto d = buf.native; d && d->finite > 0) {
            if (!targetSeries.isEmpty() && !d->series.isEmpty() && d->series != targetSeries) continue;
            lo = std::min(lo, d->low);
            hi = std::max(hi, d->high);
        } else if (const auto st = w->canvas()->frameStats(); st.valid) {
            lo = std::min(lo, st.minVal);
            hi = std::max(hi, st.maxVal);
        }
    }
    if (!std::isfinite(lo) || !std::isfinite(hi)) return std::nullopt;
    return std::make_pair(lo, hi);
}

void ImageModule::saveWorkingImageWithStatus(ImageWindow *image) {
    if (!image) return;
    image->saveWorkingInteractiveAsync([this, alive = alive_](bool saved, bool canceled, const QString &err) {
        if (!*alive || canceled) return;
        if (saved) {
            detail::reportModuleStatus(
                shell_, QCoreApplication::translate("CtStudio", "Working image saved losslessly and verified"));
        } else if (!err.isEmpty()) {
            detail::reportModuleStatus(
                shell_, QCoreApplication::translate("CtStudio", "Failed to save image: %1").arg(err), true);
        }
    });
}

ImageWindow *ImageModule::activeImage() const {
    return dynamic_cast<ImageWindow *>(
        shell_.documentWidget(shell_.activeDocumentId()));
}

QString ImageModule::newImage() {
    const QString id = nextId();
    const QString title = QCoreApplication::translate("CtStudio", "New Image %1").arg(nextSequence_);
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, title,
                             {{QStringLiteral("id"), id}})) {
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Failed to create image window"), true);
        return {};
    }
    return id;
}

bool ImageModule::openFile(const QString &path) {
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        detail::reportModuleStatus(
            shell_, QCoreApplication::translate("CtStudio", "Image file does not exist or is invalid: %1").arg(path), true);
        return false;
    }
    if (io::isRawBinaryPath(path) || (!io::isSupportedImagePath(path) && io::isCustomRawCandidatePath(path))) {
        return openRawOrCustomSmart(path, /*asyncFromExplorer=*/false);
    }
    const auto id = nextId();
    const auto title = fi.completeBaseName();
    const QJsonObject source{{QStringLiteral("kind"), QStringLiteral("file")},
                             {QStringLiteral("path"), path},
                             {QStringLiteral("title"), title}};
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, title,
                             {{QStringLiteral("id"), id},
                              {QStringLiteral("source"), source},
                              {QStringLiteral("requireImage"), true}})) {
        if (!io::isSupportedImagePath(path)) {
            return openRawFile(path);
        }
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Failed to open image: %1").arg(path), true);
        return false;
    }
    AppSettings::instance().setLastImageDirectory(fi.absolutePath());
    AppSettings::instance().save();
    detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Opened %1").arg(title));
    return true;
}

bool ImageModule::openRawFile(const QString &path) {
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        detail::reportModuleStatus(
            shell_, QCoreApplication::translate("CtStudio", "RAW file does not exist or is invalid: %1").arg(path), true);
        return false;
    }
    RawImportDialog dlg(path, shell_.window());
    if (dlg.exec() != QDialog::Accepted) return false;
    const auto opts = dlg.options();
    const QString cacheKey = fi.canonicalPath().toCaseFolded() + QLatin1Char('|') +
                             fi.suffix().toLower() + QLatin1Char('|') + QString::number(fi.size());
    recentRawByDir_.insert(cacheKey, opts);
    const auto id = nextId();
    const auto title = QFileInfo(path).completeBaseName();
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, title,
                             {{QStringLiteral("id"), id}})) {
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Failed to create image window"), true);
        return false;
    }
    auto *img = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
    if (!img) return false;
    QString err;
    if (!img->openRawFile(path, opts, title, &err)) {
        shell_.closeDocument(id);
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Failed to import RAW: %1").arg(err), true);
        return false;
    }
    AppSettings::instance().setLastImageDirectory(QFileInfo(path).absolutePath());
    AppSettings::instance().save();
    detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Imported RAW image %1").arg(title));
    return true;
}

bool ImageModule::openRawOrCustomSmart(const QString &path, bool asyncFromExplorer) {
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        detail::reportModuleStatus(
            shell_, QCoreApplication::translate("CtStudio", "RAW file does not exist or is invalid: %1").arg(path), true);
        return false;
    }
    const QString cacheKey = fi.canonicalPath().toCaseFolded() + QLatin1Char('|') +
                             fi.suffix().toLower() + QLatin1Char('|') + QString::number(fi.size());
    io::RawImportOptions opts;
    QString note;
    if (recentRawByDir_.contains(cacheKey)) {
        opts = recentRawByDir_.value(cacheKey);
        note = QStringLiteral("%1×%2 %3")
                   .arg(opts.width).arg(opts.height)
                   .arg(QString::fromLatin1(io::pixelInfo(opts.pixelType).name));
    } else {
        const auto det = io::detectCustomRawFormat(path);
        if (!det.found || !det.highConfidence) {
            return openRawFile(path);
        }
        opts = det.options;
        note = det.summary;
        recentRawByDir_.insert(cacheKey, opts);
    }

    if (!asyncFromExplorer || !fileExplorer_) {
        const auto id = nextId();
        const auto title = fi.completeBaseName();
        if (!shell_.openDocument(QStringLiteral("ct.image"), id, title, {{QStringLiteral("id"), id}})) {
            return false;
        }
        auto *img = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
        if (!img) return false;
        QString err;
        if (!img->openRawFile(path, opts, title, &err)) {
            shell_.closeDocument(id);
            recentRawByDir_.remove(cacheKey);
            return openRawFile(path);
        }
        AppSettings::instance().setLastImageDirectory(fi.absolutePath());
        AppSettings::instance().save();
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Opened RAW %1 (%2)").arg(title, note));
        return true;
    }

    using Result = std::pair<io::LoadedCtImage, QString>;
    auto promise = std::make_shared<QPromise<Result>>();
    auto *watcher = new QFutureWatcher<Result>(fileExplorer_);
    QObject::connect(
        watcher, &QFutureWatcher<Result>::finished, fileExplorer_,
        [this, alive = alive_, watcher, path, opts, cacheKey, note, token = ++explorerVersion_] {
            watcher->deleteLater();
            if (!*alive || token != explorerVersion_)
                return;
            auto [loaded, error] = watcher->result();
            if (loaded.image.isNull() && !loaded.native) {
                recentRawByDir_.remove(cacheKey);
                detail::reportModuleStatus(shell_, error, true);
                openRawFile(path);
                return;
            }
            const auto id = nextId(), title = QFileInfo(path).completeBaseName();
            decoded_.insert(id, loaded);
            QJsonObject rawObj{
                {QStringLiteral("width"), opts.width},
                {QStringLiteral("height"), opts.height},
                {QStringLiteral("pixelType"), static_cast<int>(opts.pixelType)},
                {QStringLiteral("bigEndian"), opts.bigEndian},
                {QStringLiteral("headerBytes"), opts.headerBytes},
                {QStringLiteral("sliceIndex"), opts.sliceIndex},
                {QStringLiteral("pixelSpacingMm"), opts.pixelSpacingMm}
            };
            QJsonObject source{
                {QStringLiteral("kind"), QStringLiteral("raw")},
                {QStringLiteral("path"), path},
                {QStringLiteral("title"), title},
                {QStringLiteral("raw"), rawObj}
            };
            const bool ok = shell_.openDocument(QStringLiteral("ct.image"), id, title,
                                                {{QStringLiteral("id"), id},
                                                 {QStringLiteral("source"), source},
                                                 {QStringLiteral("requireImage"), true}});
            decoded_.remove(id);
            if (ok) {
                AppSettings::instance().setLastImageDirectory(QFileInfo(path).absolutePath());
                AppSettings::instance().save();
                detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Opened RAW %1 (%2)").arg(title, note));
            }
        });
    watcher->setFuture(promise->future());
    QThreadPool::globalInstance()->start([path, opts, promise] {
        promise->start();
        Result r;
        try {
            io::loadRawBinaryImage(path, opts, &r.first, &r.second);
        } catch (const std::exception &e) {
            r.second = QString::fromUtf8(e.what());
        }
        promise->addResult(std::move(r));
        promise->finish();
    });
    return true;
}

bool ImageModule::openSample(int index, QString *createdId) {
    const auto id = nextId();
    const auto title = demo::sampleTitle(index);
    const QJsonObject source{{QStringLiteral("kind"), QStringLiteral("sample")},
                             {QStringLiteral("index"), index},
                             {QStringLiteral("title"), title}};
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, title,
                             {{QStringLiteral("id"), id},
                              {QStringLiteral("source"), source},
                              {QStringLiteral("requireImage"), true}})) {
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Failed to load sample image: %1").arg(title), true);
        return false;
    }
    if (createdId) *createdId = id;
    return true;
}

void ImageModule::openDemoImages() {
    QStringList ids;
    for (int index = 0; index < demo::kSampleCount; ++index) {
        QString id;
        if (openSample(index, &id) && !id.isEmpty()) ids.append(id);
    }
    if (ids.size() >= 2)
        shell_.splitDocumentRelative(ids.at(1), ids.at(0), Qt::Horizontal);
    if (ids.size() >= 3)
        shell_.splitDocumentRelative(ids.at(2), ids.at(0), Qt::Vertical);
    if (ids.size() >= 4)
        shell_.splitDocumentRelative(ids.at(3), ids.at(1), Qt::Vertical);
    QTimer::singleShot(0, shell_.window(), [this, ids]() {
        for (const auto &id : ids)
            if (auto *image = dynamic_cast<ImageWindow *>(shell_.documentWidget(id)))
                image->canvas()->fitToWindow();
    });
    if (!ids.isEmpty()) shell_.activateDocument(ids.first());
}

QAction *ImageModule::registerAction(workbench::WorkbenchContext &context,
        const QString &id, const QString &text, const QString &icon,
        const QKeySequence &shortcut, const CommandPlacement &placement,
        const std::function<void()> &callback, bool titleAction) {
    auto *created = detail::makeModuleAction(shell_.window(), text, icon, shortcut);
    QObject::connect(created, &QAction::triggered, shell_.window(), callback);
    const bool ok = context.addCommand(id, created, placement);
    if (titleAction) context.addTitleAction(created);
    registered_ &= ok;
    return created;
}

FilterParameterDialog *ImageModule::filterDialog() const { return filterDialog_; }
MetrologySettingsDialog *ImageModule::metrologyDialog() const { return metrologyDialog_; }
MeasurementListDialog *ImageModule::measureListDialog() const { return measureListDialog_; }
WindowLevelHistogramDialog *ImageModule::windowLevelDialog() const { return windowLevelDialog_; }
LineProfileDialog *ImageModule::lineProfileDialog() const { return lineProfileDialog_; }
CalibrationDialog *ImageModule::calibrationDialog() const { return calibrationDialog_; }
FftFilterDialog *ImageModule::fftDialog() const { return fftDialog_; }
PresetRecipeDialog *ImageModule::presetRecipeDialog() const { return presetRecipeDialog_; }
MultiImageStudioDialog *ImageModule::multiImageDialog() const { return multiImageDialog_; }
FileExplorerPanel *ImageModule::fileExplorer() const { return fileExplorer_; }

QString ImageModule::openInMemoryResultImage(const QImage &image, const QString &title,
                                             const QString &meta) {
    if (image.isNull()) return {};
    const QString id = nextId();
    const QString caption = title.isEmpty() ? QCoreApplication::translate("CtStudio", "Processed Result %1").arg(nextSequence_) : title;
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, caption,
                             {{QStringLiteral("id"), id}})) {
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Failed to create result image window"), true);
        return {};
    }
    if (auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(id))) {
        win->openInMemoryImage(image, caption, meta);
        shell_.setDocumentTitle(id, win->displayTitle());
        shell_.activateDocument(id);
    }
    syncActiveImageUi();
    return id;
}

ImageWindow *ImageModule::createFrozenSnapshotFromLive(ImageWindow *liveWindow) {
    if (!liveWindow || !liveWindow->document() || !liveWindow->hasImage()) {
        return nullptr;
    }
    const QString snapTitle =
        QCoreApplication::translate("CtStudio", "%1 · Snapshot #%2").arg(liveWindow->rawTitle()).arg(++nextSnapshotSequence_);
    const auto snapOpt = liveWindow->document()->extractFreezeSnapshot(snapTitle);
    if (!snapOpt.has_value()) return nullptr;

    const ImageCanvas::ViewState vs =
        liveWindow->canvas() ? liveWindow->canvas()->viewState() : ImageCanvas::ViewState{};
    const QString id = nextId();
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, snapTitle,
                             {{QStringLiteral("id"), id}})) {
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Failed to create live snapshot window"), true);
        return nullptr;
    }
    auto *snapWin = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
    if (!snapWin) return nullptr;
    snapWin->openFrozenSnapshot(*snapOpt, vs);
    shell_.setDocumentTitle(id, snapWin->displayTitle());
    shell_.activateDocument(id);
    detail::reportModuleStatus(
        shell_, QCoreApplication::translate("CtStudio", "Frozen snapshot \"%1\" created from live preview; live stream continues").arg(snapTitle));
    syncActiveImageUi();
    return snapWin;
}

void ImageModule::ensureToolPanelsRegistered(workbench::WorkbenchContext &context) {
    auto alive = alive_;
    auto getActive = [this, alive]() -> ImageWindow * {
        return *alive ? activeImage() : nullptr;
    };
    auto statusCb = [this, alive](const QString &msg, bool err) {
        if (*alive) detail::reportModuleStatus(shell_, msg, err);
    };
    auto bindProgress = [this, alive](auto *panel) {
        panel->onTaskBegin = [this, alive](const QString &title, int pct, std::function<void()> onCancel) -> quint64 {
            return *alive ? shell_.beginTask(title, pct, std::move(onCancel)) : 0;
        };
        panel->onTaskUpdate = [this, alive](quint64 tid, int pct, const QString &detail) {
            if (*alive) shell_.updateTask(tid, pct, detail);
        };
        panel->onTaskFinish = [this, alive](quint64 tid) {
            if (*alive) shell_.finishTask(tid);
        };
    };
    auto openWindowsGetter = [this, alive]() {
        std::vector<OpenWindowEntry> list;
        if (!*alive) return list;
        for (const auto &docId : shell_.documentIds()) {
            if (auto *w = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId))) {
                list.push_back({docId, w->displayTitle(), w});
            }
        }
        return list;
    };
    auto createResCb = [this, alive](const QImage &img, const QString &title, const QString &meta) {
        if (*alive) openInMemoryResultImage(img, title, meta);
    };

    auto registerLazyTool = [&](const QString &panelId, const QString &title,
                                const PanelPlacement &placement,
                                std::function<QWidget *(QWidget *parent)> factory) {
        auto hostPtr = std::make_shared<QPointer<detail::LazyPanelHost>>();
        auto ensureFn = [hostPtr, factory = std::move(factory), alive]() {
            if (!*alive || !hostPtr || !*hostPtr) return;
            detail::LazyPanelHost *h = hostPtr->data();
            if (h->layout() && h->layout()->count() > 0) return;
            if (QWidget *w = factory(h)) {
                h->setHostedWidget(w);
            }
        };
        auto *host = new detail::LazyPanelHost(ensureFn);
        *hostPtr = host;
        toolInitializers_.insert(panelId, ensureFn);
        registered_ &= context.addPanel(panelId, title, host, placement);
    };

    registerLazyTool(QStringLiteral("tool.filter"), QCoreApplication::translate("CtStudio", "Image Processing Parameters"),
        {DockLocation::Right, {}, 460, 540, true, false},
        [this, getActive, statusCb, bindProgress, alive](QWidget *parent) -> QWidget * {
            if (!filterDialog_) {
                filterDialog_ = new FilterParameterDialog(getActive, parent);
                filterDialog_->onStatusFeedback = statusCb;
                filterDialog_->onTitleChanged = [this, alive](const QString &t) {
                    if (*alive) shell_.setPanelTitle(QStringLiteral("tool.filter"), t);
                };
                bindProgress(filterDialog_.data());
            }
            return filterDialog_;
        });

    registerLazyTool(QStringLiteral("tool.metrology"), QCoreApplication::translate("CtStudio", "Edge Calibration"),
        {DockLocation::Right, {}, 390, 440, true, false},
        [this, getActive, statusCb](QWidget *parent) -> QWidget * {
            if (!metrologyDialog_) {
                metrologyDialog_ = new MetrologySettingsDialog(getActive, parent);
                metrologyDialog_->onStatusFeedback = statusCb;
            }
            return metrologyDialog_;
        });

    registerLazyTool(QStringLiteral("tool.measure_list"), QCoreApplication::translate("CtStudio", "Measurement List"),
        {DockLocation::Bottom, {}, 640, 340, true, false},
        [this, getActive, statusCb](QWidget *parent) -> QWidget * {
            if (!measureListDialog_) {
                measureListDialog_ = new MeasurementListDialog(getActive, parent);
                measureListDialog_->onStatusFeedback = statusCb;
            }
            return measureListDialog_;
        });

    registerLazyTool(QStringLiteral("tool.wl_hist"), QCoreApplication::translate("CtStudio", "Window/Level Map"),
        {DockLocation::Right, {}, 520, 460, true, false},
        [this, getActive, statusCb, alive](QWidget *parent) -> QWidget * {
            if (!windowLevelDialog_) {
                windowLevelDialog_ = new WindowLevelHistogramDialog(getActive, parent);
                windowLevelDialog_->onStatusFeedback = statusCb;
                windowLevelDialog_->onSequenceRangeRequested =
                    [this, alive](ImageWindow *target) -> std::optional<std::pair<double, double>> {
                        return *alive ? computeSequenceRange(target) : std::nullopt;
                    };
            }
            return windowLevelDialog_;
        });

    registerLazyTool(QStringLiteral("tool.line_profile"), QCoreApplication::translate("CtStudio", "Grayscale Profile"),
        {DockLocation::Bottom, {}, 600, 370, true, false},
        [this, getActive, statusCb](QWidget *parent) -> QWidget * {
            if (!lineProfileDialog_) {
                lineProfileDialog_ = new LineProfileDialog(getActive, parent);
                lineProfileDialog_->onStatusFeedback = statusCb;
            }
            return lineProfileDialog_;
        });

    registerLazyTool(QStringLiteral("tool.calibration"), QCoreApplication::translate("CtStudio", "Calibration & Averaging"),
        {DockLocation::Right, {}, 640, 500, true, false},
        [this, getActive, openWindowsGetter, createResCb, statusCb, bindProgress](QWidget *parent) -> QWidget * {
            if (!calibrationDialog_) {
                calibrationDialog_ = new CalibrationDialog(getActive, openWindowsGetter, createResCb, parent);
                calibrationDialog_->onStatusFeedback = statusCb;
                bindProgress(calibrationDialog_.data());
            }
            return calibrationDialog_;
        });

    registerLazyTool(QStringLiteral("tool.fft"), QCoreApplication::translate("CtStudio", "FFT Frequency Filter"),
        {DockLocation::Right, {}, 660, 460, true, false},
        [this, getActive, statusCb, bindProgress](QWidget *parent) -> QWidget * {
            if (!fftDialog_) {
                fftDialog_ = new FftFilterDialog(getActive, parent);
                fftDialog_->onStatusFeedback = statusCb;
                bindProgress(fftDialog_.data());
            }
            return fftDialog_;
        });

    registerLazyTool(QStringLiteral("tool.presets"), QCoreApplication::translate("CtStudio", "Preset Recipes"),
        {DockLocation::Right, {}, 820, 540, true, false},
        [this, getActive, statusCb, bindProgress](QWidget *parent) -> QWidget * {
            if (!presetRecipeDialog_) {
                presetRecipeDialog_ = new PresetRecipeDialog(getActive, parent);
                presetRecipeDialog_->onStatusFeedback = statusCb;
                bindProgress(presetRecipeDialog_.data());
            }
            return presetRecipeDialog_;
        });

    registerLazyTool(QStringLiteral("tool.multi_image"), QCoreApplication::translate("CtStudio", "Multi-Image Registration & Fusion"),
        {DockLocation::Right, {}, 660, 540, true, false},
        [this, getActive, openWindowsGetter, createResCb, statusCb, bindProgress, alive](QWidget *parent) -> QWidget * {
            if (!multiImageDialog_) {
                multiImageDialog_ = new MultiImageStudioDialog(getActive, openWindowsGetter, createResCb, parent);
                multiImageDialog_->onStatusFeedback = statusCb;
                multiImageDialog_->onSendToBatchRequested = [this, alive](const proc::BatchProcessingPlan &preset) {
                    if (!*alive) return;
                    showBatchStudioWithPlan(shell_.window(), 3, preset, makeBatchTaskHooks());
                };
                bindProgress(multiImageDialog_.data());
            }
            return multiImageDialog_;
        });
}

void ImageModule::openFilterDialog(const QString &algorithmId) {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.filter"))) fn();
    if (!filterDialog_) return;
    filterDialog_->openForAlgorithm(algorithmId);
    shell_.showPanel(QStringLiteral("tool.filter"));
    syncActiveImageUi();
}

void ImageModule::openMetrologySettingsDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.metrology"))) fn();
    if (!metrologyDialog_) return;
    metrologyDialog_->syncFromActiveWindow();
    shell_.showPanel(QStringLiteral("tool.metrology"));
}

void ImageModule::openMeasurementListDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.measure_list"))) fn();
    if (!measureListDialog_) return;
    measureListDialog_->refreshTable();
    shell_.showPanel(QStringLiteral("tool.measure_list"));
}

void ImageModule::openWindowLevelHistogramDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.wl_hist"))) fn();
    if (!windowLevelDialog_) return;
    windowLevelDialog_->syncFromActiveWindow();
    shell_.showPanel(QStringLiteral("tool.wl_hist"));
}

void ImageModule::openLineProfileDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.line_profile"))) fn();
    if (!lineProfileDialog_) return;
    lineProfileDialog_->refreshFromActiveWindow();
    shell_.showPanel(QStringLiteral("tool.line_profile"));
}

void ImageModule::openCalibrationDialog(int tabIndex) {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.calibration"))) fn();
    if (!calibrationDialog_) return;
    calibrationDialog_->selectTab(tabIndex);
    calibrationDialog_->syncActiveWindow();
    shell_.showPanel(QStringLiteral("tool.calibration"));
}

void ImageModule::openFftFilterDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.fft"))) fn();
    if (!fftDialog_) return;
    fftDialog_->syncActiveWindow();
    shell_.showPanel(QStringLiteral("tool.fft"));
}

void ImageModule::openPresetRecipeDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.presets"))) fn();
    if (!presetRecipeDialog_) return;
    presetRecipeDialog_->syncActiveWindow();
    shell_.showPanel(QStringLiteral("tool.presets"));
}

void ImageModule::openMultiImageStudioDialog(int tabIndex) {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.multi_image"))) fn();
    if (!multiImageDialog_) return;
    multiImageDialog_->selectTab(tabIndex);
    multiImageDialog_->syncOpenWindows();
    shell_.showPanel(QStringLiteral("tool.multi_image"));
}

void ImageModule::setActiveToolMode(ImageCanvas::ToolMode mode) {
    activeToolMode_ = mode;
    auto *img = activeImage();
    if (!img || !img->canvas()) {
        if (mode != ImageCanvas::ToolMode::Pan)
            detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Please open or select an image window first"), true);
        syncActiveImageUi(); return;
    }
    img->canvas()->setToolMode(mode);
    if (mode == ImageCanvas::ToolMode::Profile) {
        openLineProfileDialog();
    }
    syncActiveImageUi();
}

void ImageModule::syncActiveImageUi() {
    auto *img = activeImage();
    if (img && img->canvas() && img->canvas()->toolMode() != activeToolMode_) {
        img->canvas()->setToolMode(activeToolMode_);
    }
    const bool canUndo = img && img->canUndo();
    const bool canRedo = img && img->canRedo();
    const QString undoTip = canUndo
                                ? QCoreApplication::translate("CtStudio", "Undo: %1 (Ctrl+Z)").arg(img->undoText())
                                : QCoreApplication::translate("CtStudio", "Undo (Ctrl+Z)");
    const QString redoTip = canRedo
                                ? QCoreApplication::translate("CtStudio", "Redo: %1 (Ctrl+Y)").arg(img->redoText())
                                : QCoreApplication::translate("CtStudio", "Redo (Ctrl+Y)");
    for (QAction *a : {undoAction_.data(), advUndoAction_.data(), measureUndoAction_.data()}) {
        if (!a) continue;
        a->setEnabled(canUndo);
        a->setToolTip(undoTip);
    }
    for (QAction *a : {redoAction_.data(), advRedoAction_.data(), measureRedoAction_.data()}) {
        if (!a) continue;
        a->setEnabled(canRedo);
        a->setToolTip(redoTip);
    }
    for (QAction *a : {compareRawAction_.data(), advCompareRawAction_.data()}) {
        if (!a) continue;
        a->setEnabled(img && img->canvas() && img->canvas()->hasProcessedImage());
        const bool blocked = a->blockSignals(true);
        a->setChecked(img && img->isComparingRaw());
        a->blockSignals(blocked);
    }
    const ImageCanvas::ToolMode activeMode = activeToolMode_;
    for (auto it = toolActions_.cbegin(); it != toolActions_.cend(); ++it) {
        if (QAction *a = it.value()) {
            const bool blocked = a->blockSignals(true);
            a->setChecked(it.key() == static_cast<int>(activeMode));
            a->blockSignals(blocked);
        }
    }
    if (filterDialog_ && filterDialog_->isVisible()) filterDialog_->syncActiveWindow();
    if (metrologyDialog_ && metrologyDialog_->isVisible()) metrologyDialog_->syncFromActiveWindow();
    if (measureListDialog_ && measureListDialog_->isVisible()) measureListDialog_->refreshTable();
    if (windowLevelDialog_ && windowLevelDialog_->isVisible()) windowLevelDialog_->syncFromActiveWindow();
    if (lineProfileDialog_ && lineProfileDialog_->isVisible()) lineProfileDialog_->refreshFromActiveWindow();
    if (calibrationDialog_ && calibrationDialog_->isVisible()) calibrationDialog_->syncActiveWindow();
    if (fftDialog_ && fftDialog_->isVisible()) fftDialog_->syncActiveWindow();
    if (presetRecipeDialog_ && presetRecipeDialog_->isVisible()) presetRecipeDialog_->syncActiveWindow();
    if (multiImageDialog_ && multiImageDialog_->isVisible()) multiImageDialog_->syncOpenWindows();
}

void ImageModule::registerWith(workbench::WorkbenchContext &context) {
    if (!ui::ViewportRenderSettings::isForceSoftwareRender() &&
        shell_.window() && !shell_.window()->isVisible()) {
        auto *glPrewarm = new QOpenGLWidget;
        glPrewarm->setObjectName(QStringLiteral("OpenGLSurfacePrewarm"));
        shell_.installPrewarmWidget(glPrewarm);
    }
    NotificationManager::instance().bind(shell_.notifications());
    shell_.setDocumentCloseGuard([this](const workbench::DocumentCloseRequest &req,
                                        std::function<void(bool)> finish) {
        runDocumentCloseGuard(req, std::move(finish));
    });
    shell_.setFileDropHandler([this](const QStringList &paths) {
        for (const auto &p : paths) {
            openFile(p);
        }
    });
    context.setStatusField(QStringLiteral("active"),
                           QCoreApplication::translate("CtStudio", "No image"));
    context.setStatusField(QStringLiteral("count"),
                           QCoreApplication::translate("CtStudio", "0 windows"));
    const auto refreshDocumentStatus = [this, &context]() {
        const auto id = shell_.activeDocumentId();
        auto *image = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
        context.setStatusField(QStringLiteral("active"), image
            ? image->displayTitle()
            : QCoreApplication::translate("CtStudio", "No image"));
        context.setStatusField(QStringLiteral("count"),
            QCoreApplication::translate("CtStudio", "%1 windows").arg(shell_.documentIds().size()));
        syncActiveImageUi();
    };
    context.observeDocuments(shell_.window(), [this, refreshDocumentStatus](
            workbench::DocumentEvent ev, const QString &docId) {
        if (ev == workbench::DocumentEvent::Closed) {
            if (auto img = trackedImages_.take(docId)) {
                img->cancelRunningFilter();
                img->finishAllScopedTasks();
            }
        }
        refreshDocumentStatus();
        QTimer::singleShot(0, shell_.window(), refreshDocumentStatus);
    });
    registered_ &= context.addDocumentType({
        QStringLiteral("ct.image"),
        [this](const QJsonObject &state, QWidget *parent) -> QWidget * {
            const auto id = state.value(QStringLiteral("id")).toString();
            auto *image = new ImageWindow(id, parent);
            trackedImages_.insert(id, image);
            const auto source = state.value(QStringLiteral("source")).toObject();
            if (!source.isEmpty()) {
                QString error;
                const bool restored = decoded_.contains(id)
                                          ? image->openDecoded(source["path"].toString(),
                                                               source["title"].toString(), decoded_.take(id))
                                          : image->restoreSource(source, &error);
                if (!restored) {
                    if (state.value(QStringLiteral("requireImage")).toBool()) {
                        delete image;
                        return nullptr;
                    }
                    detail::reportModuleStatus(
                        shell_, QCoreApplication::translate("CtStudio", "Failed to restore image: %1").arg(error), true);
                }
                image->restoreViewState(state.value(QStringLiteral("view")).toObject());
            }
            image->onTitleChanged = [this, image = QPointer(image), id]() {
                if (image && shell_.documentWidget(id) == image) {
                    shell_.setDocumentTitle(id, image->displayTitle());
                }
            };
            image->onCloseRequested = [this, id]() { shell_.closeDocument(id); };
            image->onFocusRequested = [this, id]() {
                shell_.activateDocument(id);
                shell_.toggleDocumentFocus();
            };
            image->onHistoryChanged = [this, image = QPointer(image)]() {
                if (image && image == activeImage()) {
                    syncActiveImageUi();
                }
            };
            image->onViewChanged = [this, image = QPointer(image)]() {
                if (image && image == activeImage() &&
                    windowLevelDialog_ && windowLevelDialog_->isVisible()) {
                    windowLevelDialog_->syncFromActiveWindow();
                }
            };
            image->onOpenAdditionalFiles = [this](const QStringList &paths) {
                for (const auto &p : paths) openFile(p);
            };
            image->onWindowLevelPanelRequested = [this]() {
                openWindowLevelHistogramDialog();
            };
            image->onSequenceRangeRequested = [this, alive = alive_](ImageWindow *target) -> std::optional<std::pair<double, double>> {
                return *alive ? computeSequenceRange(target) : std::nullopt;
            };
            image->onToolModeRequested = [this](ImageCanvas::ToolMode mode) {
                setActiveToolMode(mode);
            };
            auto alive = alive_;
            image->onTaskBegin = [this, alive](const QString &title, int pct, std::function<void()> onCancel) -> quint64 {
                return *alive ? shell_.beginTask(title, pct, std::move(onCancel)) : 0;
            };
            image->onTaskUpdate = [this, alive](quint64 tid, int pct, const QString &detail) {
                if (*alive) shell_.updateTask(tid, pct, detail);
            };
            image->onTaskFinish = [this, alive](quint64 tid) {
                if (*alive) shell_.finishTask(tid);
            };
            image->onFreezeLiveSnapshotRequested = [this](ImageWindow *liveWin) -> ImageWindow * {
                return createFrozenSnapshotFromLive(liveWin);
            };
            if (auto *cv = image->canvas()) {
                auto prevToolCb = cv->onToolModeChanged;
                cv->onToolModeChanged = [this, image = QPointer(image), prevToolCb](
                                            ImageCanvas::ToolMode mode) {
                    if (prevToolCb) prevToolCb(mode);
                    if (image && image == activeImage()) {
                        activeToolMode_ = mode;
                        syncActiveImageUi();
                    }
                };
                auto prevMeasCb = cv->onMeasurementsChanged;
                cv->onMeasurementsChanged = [this, image = QPointer(image), prevMeasCb]() {
                    if (prevMeasCb) prevMeasCb();
                    if (image && image == activeImage()) syncActiveImageUi();
                };
            }
            return image;
        },
        [](QWidget *widget) {
            auto *image = dynamic_cast<ImageWindow *>(widget);
            if (!image) return QJsonObject{};
            return QJsonObject{{QStringLiteral("id"), image->id()},
                               {QStringLiteral("source"), image->sourceDescriptor()},
                               {QStringLiteral("view"), image->viewStateJson()}};
        },
        [this](QWidget *widget, QMenu *menu) {
            auto *image = dynamic_cast<ImageWindow *>(widget);
            if (!image) return;
            auto *saveWork = menu->addAction(QCoreApplication::translate("CtStudio", "Save Working Image (Lossless)"));
            saveWork->setEnabled(image->hasImage() && !image->isLiveStream());
            QObject::connect(saveWork, &QAction::triggered, menu, [this, image = QPointer(image)]() {
                saveWorkingImageWithStatus(image.data());
            });
            auto *save = menu->addAction(QCoreApplication::translate("CtStudio", "Save As / Export Image..."));
            save->setEnabled(image->hasImage());
            QObject::connect(save, &QAction::triggered, menu, [this, image = QPointer(image)]() {
                if (!image) return;
                QString error;
                if (!image->saveImageAs(&error) && !error.isEmpty())
                    detail::reportModuleStatus(
                        shell_, QCoreApplication::translate("CtStudio", "Failed to save image: %1").arg(error), true);
            });
            if (!image->sourcePath().isEmpty()) {
                auto *copy = menu->addAction(QCoreApplication::translate("CtStudio", "Copy Full Path"));
                QObject::connect(copy, &QAction::triggered, menu, [this, image = QPointer(image)]() {
                    if (!image) return;
                    QApplication::clipboard()->setText(image->sourcePath());
                    if (QApplication::clipboard()->text() != image->sourcePath())
                        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "System clipboard unavailable"), true);
                });
                auto *folder = menu->addAction(QCoreApplication::translate("CtStudio", "Open Containing Folder"));
                QObject::connect(folder, &QAction::triggered, menu, [image = QPointer(image)]() {
                    if (!image) return;
                    QDesktopServices::openUrl(QUrl::fromLocalFile(
                        QFileInfo(image->sourcePath()).absolutePath()));
                });
            }
            menu->addSeparator();
            auto *others = menu->addAction(QCoreApplication::translate("CtStudio", "Close Other Image Windows"));
            QObject::connect(others, &QAction::triggered, menu, [this, keepId = image->id()]() {
                closeOtherImages(keepId);
            });
            auto *all = menu->addAction(QCoreApplication::translate("CtStudio", "Close All Image Windows"));
            QObject::connect(all, &QAction::triggered, menu, [this]() {
                shell_.commands().execute(QStringLiteral("ct.image.close.all"));
            });
        },
        [](QWidget *widget) {
            auto *image = dynamic_cast<ImageWindow *>(widget);
            return image && !image->sourceDescriptor().isEmpty();
        }});

    fileExplorer_ = new FileExplorerPanel;
    fileExplorer_->onBatchRequested = [this](const QStringList &paths) {
        showBatchStudio(shell_.window(), 0, paths, {}, makeBatchTaskHooks());
    };
    fileExplorer_->onOpenImageRequested = [this](const QString &path) {
        if (io::isRawBinaryPath(path) || (!io::isSupportedImagePath(path) && io::isCustomRawCandidatePath(path))) {
            openRawOrCustomSmart(path, /*asyncFromExplorer=*/true);
            return;
        }
        using Result = std::pair<io::LoadedCtImage, QString>;
        auto promise = std::make_shared<QPromise<Result>>();
        auto *watcher = new QFutureWatcher<Result>(fileExplorer_);
        QObject::connect(
            watcher, &QFutureWatcher<Result>::finished, fileExplorer_,
            [this, alive = alive_, watcher, path, token = ++explorerVersion_] {
                watcher->deleteLater();
                if (!*alive || token != explorerVersion_)
                    return;
                auto [loaded, error] = watcher->result();
                if (loaded.image.isNull()) {
                    detail::reportModuleStatus(shell_, error, true);
                    return;
                }
                const auto id = nextId(), title = QFileInfo(path).completeBaseName();
                decoded_.insert(id, loaded);
                QJsonObject source{{"kind", "file"}, {"path", path}, {"title", title}};
                bool ok = shell_.openDocument("ct.image", id, title,
                                              {{"id", id}, {"source", source}, {"requireImage", true}});
                decoded_.remove(id);
                if (ok) {
                    AppSettings::instance().setLastImageDirectory(QFileInfo(path).absolutePath());
                    AppSettings::instance().save();
                    detail::reportModuleStatus(shell_, title);
                }
            });
        watcher->setFuture(promise->future());
        QThreadPool::globalInstance()->start([path, promise] {
            promise->start();
            Result r;
            try {
                io::loadCtImageFile(path, &r.first, &r.second);
            } catch (const std::exception &e) {
                r.second = QString::fromUtf8(e.what());
            }
            promise->addResult(std::move(r));
            promise->finish();
        });
    };
    fileExplorer_->onOpenAsRawRequested = [this](const QString &path) { openRawFile(path); };
    registered_ &= context.addPanel(QStringLiteral("panel.files"), QCoreApplication::translate("CtStudio", "File Explorer"),
        fileExplorer_, {DockLocation::Left, QStringLiteral("explorer"), 248, 240});
    ensureToolPanelsRegistered(context);

    buildImageRibbon(context); registerReconStudioAndWorkspaceExtras(context);

    auto *guide = new EmptyWorkspaceGuideWidget(shell_, alive_);
    shell_.setEmptyWorkspaceWidget(guide);

    shell_.setDocumentHostAddAction(context.commands().action(
        QStringLiteral("ct.image.new")));
    syncActiveImageUi();
}

} // namespace ct
