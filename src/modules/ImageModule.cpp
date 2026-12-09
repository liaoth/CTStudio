#include "CtModules.h"
#include "modules/ModuleHelpers.h"

#include "AppSettings.h"
#include "NotificationManager.h"
#include "TestImages.h"
#include "imaging/ImageDocument.h"
#include "io/CtImageCodec.h"
#include "ui/components/FileExplorerPanel.h"
#include "ui/dialogs/AdvancedImageDialogs.h"
#include "ui/dialogs/DisplayAnalysisDialogs.h"
#include "ui/dialogs/ImageToolDialogs.h"
#include "ui/dialogs/RawImportDialog.h"
#include "ui/dialogs/UnsavedDocumentsDialog.h"
#include "ui/theme/IconManager.h"
#include "ui/viewport/IImageViewportRenderer.h"
#include "ui/windows/ImageWindow.h"

#include <workbench/CommandRegistry.h>

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QLabel>
#include <QLayout>
#include <QMenu>
#include <QMessageBox>
#include <QOpenGLWidget>
#include <QPushButton>
#include <QSet>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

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
    if (io::isRawBinaryPath(path)) {
        return openRawFile(path);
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
    if (!img->openRawFile(path, dlg.options(), title, &err)) {
        shell_.closeDocument(id);
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Failed to import RAW: %1").arg(err), true);
        return false;
    }
    AppSettings::instance().setLastImageDirectory(QFileInfo(path).absolutePath());
    AppSettings::instance().save();
    detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Imported RAW image %1").arg(title));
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
        [this, getActive, statusCb](QWidget *parent) -> QWidget * {
            if (!windowLevelDialog_) {
                windowLevelDialog_ = new WindowLevelHistogramDialog(getActive, parent);
                windowLevelDialog_->onStatusFeedback = statusCb;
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
        [this, getActive, openWindowsGetter, createResCb, statusCb, bindProgress](QWidget *parent) -> QWidget * {
            if (!multiImageDialog_) {
                multiImageDialog_ = new MultiImageStudioDialog(getActive, openWindowsGetter, createResCb, parent);
                multiImageDialog_->onStatusFeedback = statusCb;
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
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Please open or select an image window first"), true);
        syncActiveImageUi();
        return;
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

bool ImageModule::hasDirtyDocuments() const {
    for (const auto &docId : shell_.documentIds()) {
        if (auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId))) {
            if (win->isDirty()) return true;
        }
    }
    return false;
}

void ImageModule::discardTransientMemoryDocumentsForExit() {
    QStringList transientIds;
    for (const auto &docId : shell_.documentIds()) {
        if (auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId))) {
            if (win->sourceKind() == ImageWindow::SourceKind::Memory ||
                win->sourceKind() == ImageWindow::SourceKind::LiveStream) {
                transientIds.append(docId);
            }
        }
    }
    if (transientIds.isEmpty()) return;
    auto prevGuard = onUnsavedPromptOverride;
    shell_.setDocumentCloseGuard({});
    shell_.closeDocuments(transientIds, workbench::DocumentCloseReason::ApplicationExit);
    shell_.setDocumentCloseGuard([this](const workbench::DocumentCloseRequest &req,
                                        std::function<void(bool)> finish) {
        runDocumentCloseGuard(req, std::move(finish));
    });
    onUnsavedPromptOverride = std::move(prevGuard);
}

void ImageModule::runDocumentCloseGuard(const workbench::DocumentCloseRequest &request,
                                        std::function<void(bool proceed)> finish) {
    struct TargetSnapshot {
        QString documentId;
        QPointer<ImageWindow> window;
        std::uint64_t instanceId = 0;
        std::uint64_t initialContentVersion = 0;
        std::uint64_t initialWorkingBufferId = 0;
        bool initiallyLiveStream = false;
        bool initiallyDirty = false;
        bool selectedForSave = false;
        bool authorizedDiscard = false;
        bool savedVerified = false;
        std::uint64_t postSaveContentVersion = 0;
        std::uint64_t postSaveWorkingBufferId = 0;
    };

    const bool workspaceWideClose =
        (request.reason == workbench::DocumentCloseReason::ApplicationExit ||
         request.reason == workbench::DocumentCloseReason::ReplaceLayout ||
         request.reason == workbench::DocumentCloseReason::ResetLayout);

    auto targets = std::make_shared<std::vector<TargetSnapshot>>();
    auto trackedIds = std::make_shared<QSet<QString>>();
    std::vector<UnsavedDocumentEntry> entries;
    for (const auto &docId : request.documentIds) {
        auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId));
        if (!win || !win->document()) continue;
        win->cancelRunningFilter();

        TargetSnapshot snap;
        snap.documentId = docId;
        snap.window = win;
        snap.instanceId = win->documentInstanceId();
        snap.initialContentVersion = win->contentVersion();
        snap.initialWorkingBufferId = win->document()->workingBuffer().bufferId();
        snap.initiallyLiveStream = win->isLiveStream();
        snap.initiallyDirty = win->isDirty();
        targets->push_back(snap);
        trackedIds->insert(docId);

        if (snap.initiallyDirty) {
            UnsavedDocumentEntry e;
            e.documentId = docId;
            e.displayName = win->rawTitle();
            e.sourceKindText = (win->sourceKind() == ImageWindow::SourceKind::Memory)
                                   ? QCoreApplication::translate("CtStudio", "In-memory Result / Snapshot")
                                   : QCoreApplication::translate("CtStudio", "Modified Working Image");
            e.detailText = QStringLiteral("%1 × %2 · %3")
                               .arg(win->canvas() ? win->canvas()->imageSize().width() : 0)
                               .arg(win->canvas() ? win->canvas()->imageSize().height() : 0)
                               .arg(win->canvas() ? win->canvas()->formatDescription() : QString());
            e.selectedForSave = true;
            entries.push_back(std::move(e));
        }
    }
    if (entries.empty()) {
        if (finish) finish(true);
        return;
    }

    QString ctxTitle;
    QString ctxSummary;
    switch (request.reason) {
    case workbench::DocumentCloseReason::ApplicationExit:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Unsaved Images Before Exit");
        ctxSummary = QCoreApplication::translate("CtStudio", "The following images have unsaved edits. Canceling or save failure will abort exit without closing the application or stopping equipment.");
        break;
    case workbench::DocumentCloseReason::ReplaceLayout:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Unsaved Images Before Restoring Layout");
        ctxSummary = QCoreApplication::translate("CtStudio", "Restoring the layout will replace currently open image windows. Canceling or save failure will keep current windows.");
        break;
    case workbench::DocumentCloseReason::ResetLayout:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Unsaved Images Before Resetting Layout");
        ctxSummary = QCoreApplication::translate("CtStudio", "Restoring default layout will close current image windows. Canceling or save failure will abort reset.");
        break;
    case workbench::DocumentCloseReason::FloatingWindow:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Changes Before Closing Floating Window");
        ctxSummary = QCoreApplication::translate("CtStudio", "The floating window contains unsaved image edits. Saving always writes working pixels and never overwrites source files.");
        break;
    case workbench::DocumentCloseReason::BatchDocuments:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Changes Before Batch Closing Images");
        ctxSummary = QCoreApplication::translate("CtStudio", "Checked images will be saved losslessly in order and verified before closing; any cancel or failure aborts closing (already saved files are kept).");
        break;
    case workbench::DocumentCloseReason::SingleDocument:
    default:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Changes Before Closing Image");
        ctxSummary = QCoreApplication::translate("CtStudio", "Current image has unsaved pixel edits. Saving always writes working pixels and never overwrites source files.");
        break;
    }

    UnsavedPromptResult promptRes;
    if (onUnsavedPromptOverride) {
        promptRes = onUnsavedPromptOverride(entries, request.reason);
    } else {
        UnsavedDocumentsDialog dlg(entries, ctxTitle, ctxSummary, shell_.window());
        dlg.exec();
        promptRes = dlg.result();
    }

    auto hasUnseenNewDirtyDocument = [this, workspaceWideClose, trackedIds]() -> bool {
        if (!workspaceWideClose) return false;
        for (const auto &docId : shell_.documentIds()) {
            if (trackedIds->contains(docId)) continue;
            if (auto *w = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId));
                w && w->isDirty()) {
                return true;
            }
        }
        return false;
    };

    auto verifyNoTargetChangedSinceInitial = [this, targets, hasUnseenNewDirtyDocument]() -> bool {
        if (hasUnseenNewDirtyDocument()) return false;
        for (const auto &t : *targets) {
            auto *cur = dynamic_cast<ImageWindow *>(shell_.documentWidget(t.documentId));
            if (cur != t.window.data()) return false;
            if (!cur || !cur->document()) continue;
            if (cur->documentInstanceId() != t.instanceId) return false;
            if (t.initiallyLiveStream && !t.initiallyDirty) {
                if (!cur->isLiveStream() || cur->isDirty()) return false;
                continue;
            }
            if (cur->isLiveStream()) return false;
            if (cur->contentVersion() != t.initialContentVersion ||
                cur->document()->workingBuffer().bufferId() != t.initialWorkingBufferId) {
                return false;
            }
            if (!t.initiallyDirty && cur->isDirty()) return false;
        }
        return true;
    };

    if (promptRes.action == UnsavedPromptAction::Cancel) {
        if (finish) finish(false);
        return;
    }
    if (!verifyNoTargetChangedSinceInitial()) {
        detail::reportModuleStatus(
            shell_, QCoreApplication::translate("CtStudio", "Image content changed during pre-close check; close aborted to preserve latest edits"), true);
        if (finish) finish(false);
        return;
    }
    if (promptRes.action == UnsavedPromptAction::DiscardAll) {
        if (finish) finish(true);
        return;
    }

    auto saveQueue = std::make_shared<std::vector<std::size_t>>();
    for (std::size_t i = 0; i < targets->size(); ++i) {
        auto &t = (*targets)[i];
        if (!t.initiallyDirty) continue;
        if (promptRes.selectedIdsToSave.contains(t.documentId)) {
            t.selectedForSave = true;
            saveQueue->push_back(i);
        } else {
            t.authorizedDiscard = true;
        }
    }

    auto verifyAllTargetsSafeToClose = [this, targets, hasUnseenNewDirtyDocument]() -> bool {
        if (hasUnseenNewDirtyDocument()) return false;
        for (const auto &t : *targets) {
            auto *cur = dynamic_cast<ImageWindow *>(shell_.documentWidget(t.documentId));
            if (cur != t.window.data()) return false;
            if (!cur || !cur->document()) continue;
            if (cur->documentInstanceId() != t.instanceId) return false;
            if (t.initiallyLiveStream && !t.initiallyDirty) {
                if (!cur->isLiveStream() || cur->isDirty()) return false;
                continue;
            }
            if (cur->isLiveStream()) return false;
            const std::uint64_t curVer = cur->contentVersion();
            const std::uint64_t curBuf = cur->document()->workingBuffer().bufferId();
            if (t.selectedForSave) {
                if (!t.savedVerified || cur->isDirty() ||
                    curVer != t.postSaveContentVersion ||
                    curBuf != t.postSaveWorkingBufferId) {
                    return false;
                }
            } else if (t.authorizedDiscard) {
                if (curVer != t.initialContentVersion ||
                    curBuf != t.initialWorkingBufferId) {
                    return false;
                }
            } else {
                if (cur->isDirty() ||
                    curVer != t.initialContentVersion ||
                    curBuf != t.initialWorkingBufferId) {
                    return false;
                }
            }
        }
        return true;
    };

    auto stepFn = std::make_shared<std::function<void(std::size_t)>>();
    auto finishCb = std::make_shared<std::function<void(bool)>>(std::move(finish));
    auto completeGuard = [stepFn, finishCb](bool proceed) {
        auto keepFn = std::move(*stepFn);
        *stepFn = nullptr;
        auto cb = std::move(*finishCb);
        *finishCb = nullptr;
        if (cb) cb(proceed);
    };
    *stepFn = [this, targets, saveQueue, verifyAllTargetsSafeToClose, stepFn, completeGuard](std::size_t idx) {
        if (idx >= saveQueue->size()) {
            if (!verifyAllTargetsSafeToClose()) {
                detail::reportModuleStatus(
                    shell_,
                    QCoreApplication::translate("CtStudio", "Image modified again before close; close aborted to preserve latest pixels (saved files are kept)"),
                    true);
                completeGuard(false);
                return;
            }
            completeGuard(true);
            return;
        }
        const std::size_t targetIdx = (*saveQueue)[idx];
        auto &target = (*targets)[targetIdx];
        auto win = target.window;
        if (!win || !win->document()) {
            detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Target image window state changed; close aborted"), true);
            completeGuard(false);
            return;
        }
        if (win->documentInstanceId() != target.instanceId ||
            win->contentVersion() != target.initialContentVersion ||
            win->document()->workingBuffer().bufferId() != target.initialWorkingBufferId) {
            detail::reportModuleStatus(
                shell_, QCoreApplication::translate("CtStudio", "Image changed while waiting to save; close aborted to preserve latest edits"), true);
            completeGuard(false);
            return;
        }

        const std::uint64_t expectedVer = target.initialContentVersion;
        const std::uint64_t expectedBufId = target.initialWorkingBufferId;
        const std::uint64_t expectedInstId = target.instanceId;

        auto afterSave = [this, targets, targetIdx, expectedVer, expectedBufId, expectedInstId,
                          idx, stepFn, completeGuard](bool saved, bool canceled, const QString &err) {
            if (canceled) {
                detail::reportModuleStatus(
                    shell_, QCoreApplication::translate("CtStudio", "Save canceled; close aborted (previously saved files are kept)"));
                completeGuard(false);
                return;
            }
            if (!saved) {
                const QString msg = err.isEmpty() ? QCoreApplication::translate("CtStudio", "Lossless save or read-back verification failed") : err;
                detail::reportModuleStatus(
                    shell_, QCoreApplication::translate("CtStudio", "Save failed, close aborted: %1").arg(msg), true);
                if (!onUnsavedPromptOverride && !onSaveDocumentOverride) {
                    QMessageBox::warning(shell_.window(), QCoreApplication::translate("CtStudio", "Save Image Failed"), msg);
                }
                completeGuard(false);
                return;
            }
            auto &t = (*targets)[targetIdx];
            if (t.window && t.window->document()) {
                const bool stillExactSavedVersion =
                    t.window->documentInstanceId() == expectedInstId &&
                    t.window->contentVersion() == expectedVer &&
                    t.window->document()->workingBuffer().bufferId() == expectedBufId &&
                    !t.window->isDirty();
                if (!stillExactSavedVersion) {
                    detail::reportModuleStatus(
                        shell_,
                        QCoreApplication::translate("CtStudio", "New edits occurred during save; close aborted to preserve latest pixels (older saved version on disk is kept)"),
                        true);
                    completeGuard(false);
                    return;
                }
                t.savedVerified = true;
                t.postSaveContentVersion = t.window->contentVersion();
                t.postSaveWorkingBufferId = t.window->document()->workingBuffer().bufferId();
            } else {
                t.savedVerified = true;
            }
            if (*stepFn) (*stepFn)(idx + 1);
            else completeGuard(false);
        };
        if (onSaveDocumentOverride) {
            onSaveDocumentOverride(win.data(), std::move(afterSave));
        } else {
            win->saveWorkingInteractiveAsync(std::move(afterSave));
        }
    };
    (*stepFn)(0);
}

void ImageModule::closeOtherImages(const QString &keepId) {
    if (!shell_.documentWidget(keepId)) return;
    QStringList targets;
    for (const auto &id : shell_.documentIds()) {
        if (id != keepId && !shell_.isDocumentPinned(id)) targets.append(id);
    }
    if (!targets.isEmpty()) {
        shell_.closeDocuments(targets, workbench::DocumentCloseReason::BatchDocuments);
    }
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
                if (!image->restoreSource(source, &error)) {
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
                if (!image) return;
                image->saveWorkingInteractiveAsync([this](bool saved, bool canceled, const QString &err) {
                    if (canceled) return;
                    if (saved) {
                        detail::reportModuleStatus(
                            shell_, QCoreApplication::translate("CtStudio", "Working image saved losslessly and verified"));
                    } else if (!err.isEmpty()) {
                        detail::reportModuleStatus(
                            shell_, QCoreApplication::translate("CtStudio", "Save failed: %1").arg(err), true);
                    }
                });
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
    fileExplorer_->onOpenImageRequested = [this](const QString &path) { openFile(path); };
    fileExplorer_->onOpenAsRawRequested = [this](const QString &path) { openRawFile(path); };
    registered_ &= context.addPanel(QStringLiteral("panel.files"), QCoreApplication::translate("CtStudio", "File Explorer"),
        fileExplorer_, {DockLocation::Left, QStringLiteral("explorer"), 248, 240});
    ensureToolPanelsRegistered(context);

    buildImageRibbon(context);

    auto *guide = new QWidget;
    guide->setObjectName(QStringLiteral("EmptyWorkspaceGuide"));
    auto *outerLay = new QVBoxLayout(guide);
    outerLay->setContentsMargins(24, 24, 24, 24);
    outerLay->addStretch(1);

    auto *centerRow = new QHBoxLayout;
    centerRow->addStretch(1);
    auto *box = new QFrame(guide);
    box->setObjectName(QStringLiteral("EmptyWorkspaceBox"));
    box->setMinimumWidth(340);
    box->setMaximumWidth(580);
    auto *boxLay = new QVBoxLayout(box);
    boxLay->setContentsMargins(28, 24, 28, 24);
    boxLay->setSpacing(12);
    boxLay->setSizeConstraint(QLayout::SetMinimumSize);

    auto *heroIcon = new QToolButton(box);
    heroIcon->setObjectName(QStringLiteral("EmptyWorkspaceHeroIcon"));
    heroIcon->setFocusPolicy(Qt::NoFocus);
    heroIcon->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    heroIcon->setAutoRaise(true);
    heroIcon->setFixedSize(48, 48);
    heroIcon->setIconSize(QSize(32, 32));
    IconManager::instance().bind(heroIcon, QStringLiteral("image"), 32);
    boxLay->addWidget(heroIcon, 0, Qt::AlignHCenter);

    auto *guideTitle = new QLabel(QCoreApplication::translate("CtStudio", "CTStudio Workspace"), box);
    guideTitle->setObjectName(QStringLiteral("EmptyWorkspaceTitle"));
    guideTitle->setAlignment(Qt::AlignCenter);
    boxLay->addWidget(guideTitle);

    auto *guideHint = new QLabel(
        QCoreApplication::translate("CtStudio", "Drag and drop DICOM / TIFF / PNG / RAW images here to inspect and analyze"),
        box);
    guideHint->setObjectName(QStringLiteral("EmptyWorkspaceHint"));
    guideHint->setAlignment(Qt::AlignCenter);
    guideHint->setWordWrap(true);
    guideHint->setMaximumWidth(460);
    guideHint->setMinimumHeight(46);
    guideHint->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    boxLay->addWidget(guideHint, 0, Qt::AlignHCenter);

    auto *btnRow = new QHBoxLayout;
    btnRow->setSpacing(10);
    btnRow->addStretch(1);
    const std::weak_ptr<bool> weakAlive = alive_;
    QPointer<workbench::WorkbenchShell> shellPtr(&shell_);
    auto *openBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Open Image"), box);
    openBtn->setToolTip(QCoreApplication::translate("CtStudio", "Open Image (Ctrl+O)"));
    openBtn->setProperty("variant", QStringLiteral("primary"));
    openBtn->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    IconManager::instance().bind(openBtn, QStringLiteral("open"), 16);
    QObject::connect(openBtn, &QPushButton::clicked, box, [weakAlive, shellPtr]() {
        const auto guard = weakAlive.lock();
        if (guard && *guard && shellPtr) {
            shellPtr->commands().execute(QStringLiteral("ct.image.open"));
        }
    });
    auto *rawBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Import RAW"), box);
    rawBtn->setProperty("variant", QStringLiteral("secondary"));
    rawBtn->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    IconManager::instance().bind(rawBtn, QStringLiteral("document_table"), 16);
    QObject::connect(rawBtn, &QPushButton::clicked, box, [weakAlive, shellPtr]() {
        const auto guard = weakAlive.lock();
        if (guard && *guard && shellPtr) {
            shellPtr->commands().execute(QStringLiteral("ct.image.open_raw"));
        }
    });
    auto *demoBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Open Samples"), box);
    demoBtn->setProperty("variant", QStringLiteral("secondary"));
    demoBtn->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    IconManager::instance().bind(demoBtn, QStringLiteral("image"), 16);
    QObject::connect(demoBtn, &QPushButton::clicked, box, [weakAlive, shellPtr]() {
        const auto guard = weakAlive.lock();
        if (guard && *guard && shellPtr) {
            shellPtr->commands().execute(QStringLiteral("ct.image.demo"));
        }
    });
    for (auto *btn : {openBtn, rawBtn, demoBtn}) {
        btn->ensurePolished();
        btn->setMinimumWidth(btn->fontMetrics().horizontalAdvance(btn->text()) + 54);
    }
    btnRow->addWidget(openBtn);
    btnRow->addWidget(rawBtn);
    btnRow->addWidget(demoBtn);
    btnRow->addStretch(1);
    boxLay->addLayout(btnRow);

    centerRow->addWidget(box);
    centerRow->addStretch(1);
    outerLay->addLayout(centerRow);
    outerLay->addStretch(1);
    shell_.setEmptyWorkspaceWidget(guide);

    shell_.setDocumentHostAddAction(context.commands().action(
        QStringLiteral("ct.image.new")));
    syncActiveImageUi();
}

} // namespace ct
