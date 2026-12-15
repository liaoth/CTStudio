#include "ui/dialogs/BatchStudio.h"
#include "CtModules.h"
#include "modules/ModuleHelpers.h"

#include "AppSettings.h"
#include "imaging/ImageProcessingRuntime.h"
#include "ui/components/ImageCanvas.h"
#include "NotificationManager.h"
#include "TestImages.h"
#include "io/CtImageCodec.h"
#include "processing/ImageFilterFramework.h"
#include "processing/MetrologyFramework.h"
#include "ui/theme/IconManager.h"
#include "ui/windows/ImageWindow.h"

#include <workbench/CommandRegistry.h>
#include <workbench/Services.h>

#include <QAction>
#include <QCoreApplication>
#include <QFileDialog>
#include <QKeySequence>
#include <QMessageBox>
#include <QVBoxLayout>

#include <algorithm>

namespace ct::detail {

namespace {
QString translateDynamic(const QString &source) {
    return source.isEmpty() ? source
                            : QCoreApplication::translate("CtDynamic", source.toUtf8().constData());
}
} // namespace

QAction *makeModuleAction(QWidget *owner, const QString &text, const QString &icon,
                          const QKeySequence &shortcut) {
    auto *created = new QAction(text, owner);
    created->setShortcut(shortcut);
    created->setToolTip(text);
    IconManager::instance().bind(created, icon, 20);
    return created;
}

void reportModuleStatus(workbench::WorkbenchShell &shell, const QString &message,
                        bool error) {
    shell.showStatusMessage(message, error, error ? 10000 : 5000);
    if (error) NotificationManager::instance().notify(QStringLiteral("CTStudio"), message);
}

QString friendlyPairShort(acq::PairId pair) {
    switch (pair) {
    case acq::PairId::P300_AREA: return QCoreApplication::translate("CtStudio", "300kV Area");
    case acq::PairId::P300_LINE: return QCoreApplication::translate("CtStudio", "300kV Line");
    case acq::PairId::P600_AREA: return QCoreApplication::translate("CtStudio", "600kV Area");
    case acq::PairId::P600_LINE: return QCoreApplication::translate("CtStudio", "600kV Line");
    }
    return QCoreApplication::translate("CtStudio", "Unknown Pair");
}

QString friendlySysStateShort(acq::SystemState st, QString *outVisualState) {
    switch (st) {
    case acq::SystemState::Idle:
        if (outVisualState) *outVisualState = QStringLiteral("ready");
        return QCoreApplication::translate("CtStudio", "Idle");
    case acq::SystemState::Preparing:
    case acq::SystemState::Acquiring:
        if (outVisualState) *outVisualState = QStringLiteral("busy");
        return QCoreApplication::translate("CtStudio", "Acquiring");
    case acq::SystemState::Switching:
        if (outVisualState) *outVisualState = QStringLiteral("busy");
        return QCoreApplication::translate("CtStudio", "Switching");
    case acq::SystemState::Stopping:
        if (outVisualState) *outVisualState = QStringLiteral("warn");
        return QCoreApplication::translate("CtStudio", "Stopping");
    case acq::SystemState::Maintenance:
        if (outVisualState) *outVisualState = QStringLiteral("warn");
        return QCoreApplication::translate("CtStudio", "Maintenance");
    case acq::SystemState::FaultLocked:
        if (outVisualState) *outVisualState = QStringLiteral("fault");
        return QCoreApplication::translate("CtStudio", "Fault Locked");
    default:
        if (outVisualState) *outVisualState = QStringLiteral("idle");
        return QCoreApplication::translate("CtStudio", "Unconfigured");
    }
}

void updateHardwareStatusPills(workbench::WorkbenchShell &shell,
                               acq::AcquisitionRuntime &rt) {
    // Hardware, pair, interlock, and state indicators are consolidated in the
    // compact top titlebar SafetyStatusBanner to avoid duplicate status strips,
    // while keeping the concise [SIM]/[REAL] identity badge in the status bar.
    const auto srcSnap = rt.devices().activeSource()
                             ? rt.devices().activeSource()->snapshot()
                             : acq::SourceSnapshot{};
    const bool sim = srcSnap.identity.simulated;
    shell.setStatusField(
        QStringLiteral("product"),
        sim ? QStringLiteral("CTStudio [SIM]")
            : QStringLiteral("CTStudio [REAL]"));
}

LazyPanelHost::LazyPanelHost(std::function<void()> ensureFn, QWidget *parent)
    : QWidget(parent), ensureFn_(std::move(ensureFn)) {
    auto *lay = new QVBoxLayout(this);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);
}

void LazyPanelHost::setHostedWidget(QWidget *w) {
    if (!w || hosted_) return;
    hosted_ = w;
    layout()->addWidget(w);
}

void LazyPanelHost::ensureInitialized() {
    if (!hosted_ && ensureFn_) {
        ensureFn_();
    }
}

void LazyPanelHost::showEvent(QShowEvent *ev) {
    ensureInitialized();
    QWidget::showEvent(ev);
}

} // namespace ct::detail

namespace ct {

using workbench::CommandSize;

void ImageModule::buildImageRibbon(workbench::WorkbenchContext &context) {
    const QString pFile = QCoreApplication::translate("CtStudio", "File");
    const QString pImage = QCoreApplication::translate("CtStudio", "Image");
    const QString pEnhance = QCoreApplication::translate("CtStudio", "Enhance & Calibrate");
    const QString pRestore = QCoreApplication::translate("CtStudio", "Restore & Fuse");
    const QString pMeasure = QCoreApplication::translate("CtStudio", "Measure");
    const QString pWorkspace = QCoreApplication::translate("CtStudio", "Workspace");

    const QString idFile = QString::fromLatin1(pages::kFile);
    const QString idImage = QString::fromLatin1(pages::kImage);
    const QString idEnhance = QString::fromLatin1(pages::kEnhance);
    const QString idRestore = QString::fromLatin1(pages::kRestore);
    const QString idMeasure = QString::fromLatin1(pages::kMeasure);
    const QString idWorkspace = QString::fromLatin1(pages::kWorkspace);

    const QString grpWindow = QCoreApplication::translate("CtStudio", "Image Window");
    const QString grpSamples = QCoreApplication::translate("CtStudio", "Sample Images");
    const QString grpView = QCoreApplication::translate("CtStudio", "Zoom & Rotate");
    const QString grpCalib = QCoreApplication::translate("CtStudio", "Calibration & Averaging");
    const QString grpDisplay = QCoreApplication::translate("CtStudio", "Display Adjustments");
    const QString grpPresets = QCoreApplication::translate("CtStudio", "Presets");
    const QString grpFreq = QCoreApplication::translate("CtStudio", "Frequency");
    const QString grpFusion = QCoreApplication::translate("CtStudio", "Registration & Fusion");
    const QString grpGeom = QCoreApplication::translate("CtStudio", "Geometric Measurement");
    const QString grpMetRes = QCoreApplication::translate("CtStudio", "Results");
    const QString grpUndoRedo = QCoreApplication::translate("CtStudio", "Undo & Redo");
    const QString grpSplitWin = QCoreApplication::translate("CtStudio", "Split");
    const QString grpLayout = QCoreApplication::translate("CtStudio", "Layouts");

    registerAction(context, QStringLiteral("ct.image.new"), QCoreApplication::translate("CtStudio", "New"),
        QStringLiteral("add"), QKeySequence(QStringLiteral("Ctrl+N")),
        {pFile, QCoreApplication::translate("CtStudio", "Open & Import"), CommandSize::Large, {}, idFile},
        [this]() { newImage(); }, true);
    registerAction(context, QStringLiteral("ct.image.open"), QCoreApplication::translate("CtStudio", "Open"),
        QStringLiteral("open"), QKeySequence(QStringLiteral("Ctrl+O")),
        {pFile, QCoreApplication::translate("CtStudio", "Open & Import"), CommandSize::Large, {}, idFile},
        [this]() {
            const auto paths = QFileDialog::getOpenFileNames(shell_.window(),
                QCoreApplication::translate("CtStudio", "Open CT / Image (Multi-Select)"),
                AppSettings::instance().lastImageDirectory(),
                io::openImageDialogFilter());
            for (const auto &path : paths) openFile(path);
        }, true);
    registerAction(context, QStringLiteral("ct.image.open_raw"), QCoreApplication::translate("CtStudio", "Import Custom/RAW"),
        QStringLiteral("document_table"), QKeySequence(QStringLiteral("Ctrl+Shift+O")),
        {pFile, QCoreApplication::translate("CtStudio", "Open & Import"), CommandSize::Small, {}, idFile},
        [this]() {
            const QString path = QFileDialog::getOpenFileName(shell_.window(),
                QCoreApplication::translate("CtStudio", "Select Custom Format / RAW Image"),
                AppSettings::instance().lastImageDirectory(),
                QCoreApplication::translate("CtStudio", "All Files (*.*);;Raw Binary (*.raw *.bin *.img *.vol)"));
            if (!path.isEmpty()) openRawFile(path);
        });
    registerAction(context, QStringLiteral("ct.image.files"), QCoreApplication::translate("CtStudio", "File Explorer"),
        QStringLiteral("folder_open"), {},
        {pFile, QCoreApplication::translate("CtStudio", "Open & Import"), CommandSize::Large, {}, idFile},
        [this]() {
            shell_.setPanelVisible(QStringLiteral("panel.files"),
                                   !shell_.isPanelVisible(QStringLiteral("panel.files")));
        });
    const auto batchGroup = QCoreApplication::translate("CtStudio", "Batch Processing");
    const QStringList batchNames = {QCoreApplication::translate("CtStudio", "Batch Convert"),
                                    QCoreApplication::translate("CtStudio", "Batch Crop"),
                                    QCoreApplication::translate("CtStudio", "Batch Filters"),
                                    QCoreApplication::translate("CtStudio", "Series & Volumes"),
                                    QCoreApplication::translate("CtStudio", "Tasks")};
    const QStringList batchIcons = {"document_table", "crop", "filter", "image", "list"};
    const QStringList batchIds = {"convert", "crop", "process", "series", "tasks"};
    for (int i = 0; i < batchNames.size(); ++i) {
        registerAction(
            context, "ct.batch." + batchIds[i], batchNames[i], batchIcons[i], {},
            {pFile, batchGroup, i == 0 ? CommandSize::Large : CommandSize::Small, {}, idFile}, [this, i] {
                QStringList files;
                QRect roi;
                if (auto *img = activeImage();
                    i != 4 && img && img->hasImage() && !img->sourcePath().isEmpty()) {
                    files << img->sourcePath();
                    if (i == 1)
                        for (const auto &m : img->canvas()->measurements()) {
                            if (m.kind == proc::MeasurementKind::Rectangle && m.points.size() >= 2 &&
                                m.id == img->canvas()->selectedMeasurementId())
                                roi = QRectF(m.points[0], m.points[1]).normalized().toAlignedRect();
                        }
                }
                BatchTaskHooks hooks;
                hooks.beginTask = [this, alive = alive_](const QString &title, int pct, std::function<void()> onCancel) {
                    return *alive ? shell_.beginTask(title, pct, std::move(onCancel)) : 0;
                };
                hooks.updateTask = [this, alive = alive_](int tid, int pct, const QString &detail) {
                    if (*alive) shell_.updateTask(tid, pct, detail);
                };
                hooks.finishTask = [this, alive = alive_](int tid) {
                    if (*alive) shell_.finishTask(tid);
                };
                hooks.openInMainWindow = [this, alive = alive_](const QString &path) {
                    if (*alive) openFile(path);
                };
                showBatchStudio(shell_.window(), i, files, roi, std::move(hooks));
            });
    }
    registerAction(context, QStringLiteral("ct.image.save"), QCoreApplication::translate("CtStudio", "Save Image"),
        QStringLiteral("save"), QKeySequence(QStringLiteral("Ctrl+Shift+S")),
        {pFile, QCoreApplication::translate("CtStudio", "Save & Export"), CommandSize::Large, {}, idFile},
        [this]() {
            if (auto *img = activeImage(); img && img->hasImage()) {
                if (img->isLiveStream()) {
                    detail::reportModuleStatus(
                        shell_, QCoreApplication::translate("CtStudio", "For live acquisition preview, take a snapshot first or use \"Save As / Export\""));
                    return;
                }
                img->saveWorkingInteractiveAsync([this](bool saved, bool canceled, const QString &err) {
                    if (canceled) return;
                    if (saved) {
                        detail::reportModuleStatus(
                            shell_, QCoreApplication::translate("CtStudio", "Working image saved losslessly and verified"));
                    } else if (!err.isEmpty()) {
                        detail::reportModuleStatus(
                            shell_, QCoreApplication::translate("CtStudio", "Failed to save image: %1").arg(err), true);
                    }
                });
            }
        });
    registerAction(context, QStringLiteral("ct.image.save_as"), QCoreApplication::translate("CtStudio", "Save As"),
        QStringLiteral("save_copy"), {},
        {pFile, QCoreApplication::translate("CtStudio", "Save & Export"), CommandSize::Large, {}, idFile},
        [this]() {
            if (auto *img = activeImage(); img && img->hasImage()) {
                QString err;
                if (!img->saveImageAs(&err) && !err.isEmpty()) {
                    detail::reportModuleStatus(
                        shell_, QCoreApplication::translate("CtStudio", "Failed to save image: %1").arg(err), true);
                }
            }
        });
    registerAction(context, QStringLiteral("ct.image.demo"), QCoreApplication::translate("CtStudio", "All Samples"),
        QStringLiteral("image"), {},
        {pFile, grpSamples, CommandSize::MenuOnly, grpSamples, idFile},
        [this]() { openDemoImages(); });
    for (int i = 0; i < demo::kSampleCount; ++i)
        registerAction(context, QStringLiteral("ct.image.sample.%1").arg(i),
            QCoreApplication::translate("CtStudio", "Sample %1").arg(QChar('A' + i)),
            QStringLiteral("image"), {},
            {pFile, grpSamples, CommandSize::MenuOnly, grpSamples, idFile},
            [this, i]() { openSample(i); });
    const QString menuClose = QCoreApplication::translate("CtStudio", "Close Image");
    registerAction(context, QStringLiteral("ct.image.close"), QCoreApplication::translate("CtStudio", "Close Current"),
        QStringLiteral("dismiss"), QKeySequence(QStringLiteral("Ctrl+W")),
        {pImage, grpWindow, CommandSize::MenuOnly, menuClose, idImage},
        [this]() { shell_.closeDocument(shell_.activeDocumentId()); });
    registerAction(context, QStringLiteral("ct.image.close.all"), QCoreApplication::translate("CtStudio", "Close All"),
        QStringLiteral("dismiss"), {},
        {pImage, grpWindow, CommandSize::MenuOnly, menuClose, idImage}, [this]() {
            QStringList targets;
            for (const auto &id : shell_.documentIds()) {
                if (!shell_.isDocumentPinned(id)) targets.append(id);
            }
            if (targets.isEmpty()) return;
            if (targets.size() > 1 && AppSettings::instance().confirmCloseMultipleImages() &&
                !hasDirtyDocuments() &&
                QMessageBox::question(shell_.window(),
                    QCoreApplication::translate("CtStudio", "Close Images"),
                    QCoreApplication::translate("CtStudio", "Close all %1 image windows?").arg(targets.size()))
                    != QMessageBox::Yes) return;
            shell_.closeDocuments(targets, workbench::DocumentCloseReason::BatchDocuments);
        });
    registerAction(context, QStringLiteral("ct.image.close.others"), QCoreApplication::translate("CtStudio", "Close Others"),
        QStringLiteral("dismiss"), {},
        {pImage, grpWindow, CommandSize::MenuOnly, menuClose, idImage}, [this]() {
            closeOtherImages(shell_.activeDocumentId());
        });
    registerAction(context, QStringLiteral("ct.image.fit"), QCoreApplication::translate("CtStudio", "Fit Window"),
        QStringLiteral("resize_image"), QKeySequence(QStringLiteral("Ctrl+0")),
        {pImage, grpView, CommandSize::Large, {}, idImage},
        [this]() { if (auto *image = activeImage()) image->canvas()->fitToWindow(); });
    registerAction(context, QStringLiteral("ct.image.actual"), QCoreApplication::translate("CtStudio", "Original Scale"),
        QStringLiteral("full_screen_maximize"), QKeySequence(QStringLiteral("Ctrl+1")),
        {pImage, grpView, CommandSize::Large, {}, idImage},
        [this]() { if (auto *image = activeImage()) image->canvas()->actualSize(); });
    registerAction(context, QStringLiteral("ct.image.zoom_in"), QCoreApplication::translate("CtStudio", "Zoom In"),
        QStringLiteral("zoom_in"), QKeySequence(QStringLiteral("Ctrl+=")),
        {pImage, grpView, CommandSize::Small, {}, idImage},
        [this]() {
            if (auto *image = activeImage(); image && image->canvas() && image->hasImage()) {
                auto st = image->canvas()->viewState();
                st.zoom = std::min(64.0, st.zoom * 1.25);
                image->canvas()->setViewState(st);
            }
        });
    registerAction(context, QStringLiteral("ct.image.zoom_out"), QCoreApplication::translate("CtStudio", "Zoom Out"),
        QStringLiteral("zoom_out"), QKeySequence(QStringLiteral("Ctrl+-")),
        {pImage, grpView, CommandSize::Small, {}, idImage},
        [this]() {
            if (auto *image = activeImage(); image && image->canvas() && image->hasImage()) {
                auto st = image->canvas()->viewState();
                st.zoom = std::max(0.02, st.zoom / 1.25);
                image->canvas()->setViewState(st);
            }
        });
    // Rotate into a separate document so annotations and calibration on the
    // source stay in their original coordinate system.
    registerAction(context, QStringLiteral("ct.image.rotate_copy"),
        QCoreApplication::translate("CtStudio", "Rotate copy 90°"), QStringLiteral("arrow_reset"), {},
        {pImage, grpView, CommandSize::Small, {}, idImage}, [this] {
            auto *source = activeImage();
            if (!source || !source->hasImage() || source->isLiveStream()) {
                detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Open a still image first."), true);
                return;
            }
            const auto buffer = source->canvas()->document()->activeBuffer(false);
            if (buffer.isNull()) return;
            const auto title = source->rawTitle() + QStringLiteral(" · 90° CW");
            const auto spacing = source->canvas()->pixelSpacingMm();
            imaging::JobSubmission job;
            job.receiver = source;
            job.documentId = QStringLiteral("image.rotate");
            job.documentInstanceId = source->documentInstanceId();
            job.inputContentVersion = source->contentVersion();
            job.work = [buffer](const imaging::JobExecutionContext &ctx, imaging::JobOutcome &out) {
                if (ctx.isCanceled()) { out.canceled = true; return; }
                std::shared_ptr<imaging::ImageBuffer> result;
                if (buffer.format() == imaging::PixelFormat::UInt32 ||
                    buffer.format() == imaging::PixelFormat::UInt24) {
                    const int w = buffer.width(), h = buffer.height();
                    auto rotatedPlane = std::make_shared<io::ImageDataDescriptor>();
                    if (buffer.native) *rotatedPlane = *buffer.native;
                    rotatedPlane->counts = {};
                    rotatedPlane->type = imaging::ImageBuffer::toRawPixelType(buffer.format());
                    rotatedPlane->width = h;
                    rotatedPlane->height = w;
                    rotatedPlane->bits = buffer.validBits();
                    rotatedPlane->storage.resize(qsizetype(w) * h * 4);
                    auto *dst = reinterpret_cast<std::uint32_t *>(rotatedPlane->storage.data());
                    for (int y = 0; y < h; ++y) {
                        const auto *src = reinterpret_cast<const std::uint32_t *>(buffer.constRowPtr(y));
                        for (int x = 0; x < w; ++x) {
                            dst[qsizetype(x) * h + (h - 1 - y)] = src[x];
                        }
                    }
                    std::swap(rotatedPlane->spacing[0], rotatedPlane->spacing[1]);
                    result = std::make_shared<imaging::ImageBuffer>(
                        imaging::ImageBuffer::fromNativePlane(std::move(rotatedPlane), buffer.semantics()));
                } else {
                    cv::Mat rotated;
                    cv::rotate(buffer.readOnlyMatView(), rotated, cv::ROTATE_90_CLOCKWISE);
                    auto tmp = imaging::ImageBuffer::fromCvMatMove(
                        std::move(rotated), buffer.validBits(), buffer.semantics());
                    io::ImageDataDescriptor rotatedMeta;
                    const io::ImageDataDescriptor *metaPtr = nullptr;
                    if (buffer.native) {
                        rotatedMeta = *buffer.native;
                        std::swap(rotatedMeta.spacing[0], rotatedMeta.spacing[1]);
                        metaPtr = &rotatedMeta;
                    }
                    result = std::make_shared<imaging::ImageBuffer>(tmp.withNativeMetadata(metaPtr));
                }
                out.ok = result && !result->isNull();
                out.payload = result;
            };
            job.onCompleted = [this, alive = alive_, title, spacing, source](const imaging::JobOutcome &out) {
                if (!*alive || out.canceled || source->contentVersion() != out.inputContentVersion) return;
                if (!out.ok) {
                    detail::reportModuleStatus(shell_, out.errorMessage, true);
                    return;
                }
                const QString id = nextId();
                if (!shell_.openDocument(QStringLiteral("ct.image"), id, title, {{QStringLiteral("id"), id}})) {
                    detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Cannot create rotated copy."), true);
                    return;
                }
                if (auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(id))) {
                    win->openInMemoryBuffer(*std::static_pointer_cast<imaging::ImageBuffer>(out.payload), title);
                    win->canvas()->setPixelSpacingMmDirect(spacing);
                    shell_.activateDocument(id);
                    syncActiveImageUi();
                }
            };
            if (!imaging::ImageProcessingRuntime::instance().submit(std::move(job)).valid())
                detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Cannot create rotated copy."), true);
        });
    registerAction(context, QStringLiteral("ct.image.crosshair"), QCoreApplication::translate("CtStudio", "Crosshair"),
        QStringLiteral("my_location"), QKeySequence(QStringLiteral("Ctrl+Alt+X")),
        {pImage, QCoreApplication::translate("CtStudio", "Crosshair"), CommandSize::Small, {}, idImage},
        [this]() {
            if (auto *image = activeImage(); image && image->canvas() && image->hasImage()) {
                image->canvas()->setCrosshairEnabled(!image->canvas()->crosshairConfig().enabled);
            }
        });
    registerAction(context, QStringLiteral("ct.image.focus"), QCoreApplication::translate("CtStudio", "Focus Image"),
        QStringLiteral("arrow_maximize"), QKeySequence(QStringLiteral("F11")),
        {pImage, QCoreApplication::translate("CtStudio", "Image Window"), CommandSize::Small, {}, idImage},
        [this]() { shell_.toggleDocumentFocus(); });

    registerAction(context, QStringLiteral("ct.calib.dark"), QCoreApplication::translate("CtStudio", "Dark Field Calibration"),
        QStringLiteral("brightness_low"), QKeySequence(QStringLiteral("Ctrl+Alt+D")),
        {pEnhance, grpCalib, CommandSize::Small, {}, idEnhance},
        [this]() { openCalibrationDialog(0); });
    registerAction(context, QStringLiteral("ct.calib.flat"), QCoreApplication::translate("CtStudio", "Flat Field Calibration"),
        QStringLiteral("brightness_high"), {},
        {pEnhance, grpCalib, CommandSize::Small, {}, idEnhance},
        [this]() { openCalibrationDialog(0); });
    registerAction(context, QStringLiteral("ct.calib.defect"), QCoreApplication::translate("CtStudio", "Defect Correction"),
        QStringLiteral("border_all"), {},
        {pEnhance, grpCalib, CommandSize::Small, {}, idEnhance},
        [this]() { openCalibrationDialog(1); });
    registerAction(context, QStringLiteral("ct.calib.average"), QCoreApplication::translate("CtStudio", "Frame Average"),
        QStringLiteral("image_multiple"), {},
        {pEnhance, grpCalib, CommandSize::Small, {}, idEnhance},
        [this]() { openCalibrationDialog(2); });

    auto *wlHistAct = registerAction(context, QStringLiteral("ct.display.wl_hist"), QCoreApplication::translate("CtStudio", "W/L Map"),
        QStringLiteral("data_histogram"), QKeySequence(QStringLiteral("Ctrl+Alt+W")),
        {pImage, grpDisplay, CommandSize::Large, {}, idImage},
        [this]() { openWindowLevelHistogramDialog(); });
    if (wlHistAct) wlHistAct->setToolTip(QCoreApplication::translate("CtStudio", "Window/Level · Gamma · Interactive Grayscale Histogram"));
    registerAction(context, QStringLiteral("ct.display.auto_wl"), QCoreApplication::translate("CtStudio", "Auto W/L"),
        QStringLiteral("wand"), QKeySequence(QStringLiteral("Ctrl+Alt+A")),
        {pImage, grpDisplay, CommandSize::Small, {}, idImage},
        [this]() {
            if (auto *img = activeImage(); img && img->canvas() && img->hasImage()) {
                const auto &s = AppSettings::instance();
                img->canvas()->autoWindowLevel(s.autoWlLowPercent() / 100.0, s.autoWlHighPercent() / 100.0);
                syncActiveImageUi();
            }
        });
    registerAction(context, QStringLiteral("ct.display.invert"), QCoreApplication::translate("CtStudio", "Invert Display"),
        QStringLiteral("color"), QKeySequence(QStringLiteral("Ctrl+Alt+I")),
        {pImage, grpDisplay, CommandSize::Small, {}, idImage},
        [this]() {
            if (auto *img = activeImage(); img && img->canvas() && img->hasImage()) {
                const auto st = img->canvas()->viewState();
                img->canvas()->applyWindowLevel(st.center, st.width, st.gamma, !st.invert);
                syncActiveImageUi();
            }
        });
    registerAction(context, QStringLiteral("ct.display.reset_wl"), QCoreApplication::translate("CtStudio", "Reset W/L"),
        QStringLiteral("arrow_sync"), {},
        {pImage, grpDisplay, CommandSize::Small, {}, idImage},
        [this]() {
            if (auto *img = activeImage(); img && img->canvas() && img->hasImage()) {
                img->canvas()->autoWindowLevelMinMax();
                syncActiveImageUi();
            }
        });
    registerAction(context, QStringLiteral("ct.proc.enhance.invert"), QCoreApplication::translate("CtStudio", "Invert Pixels"),
        QStringLiteral("image_edit"), {},
        {pEnhance, QCoreApplication::translate("CtStudio", "Contrast"), CommandSize::Small, {}, idEnhance},
        [this]() {
            if (auto *img = activeImage(); img && img->hasImage()) {
                img->applyFilterAsync(QStringLiteral("enhance.invert"), {}, false, {},
                                      [this](const proc::FilterExecutionResult &res) {
                                          detail::reportModuleStatus(
                                              shell_, res.ok ? res.summary : res.errorMessage, !res.ok);
                                          syncActiveImageUi();
                                      });
            }
        });

    for (const auto &algo : proc::ImageFilterRegistry::instance().all()) {
        if (!algo || !algo->exposeInGenericRibbon()) continue;
        if (!proc::isEnhanceRibbonPage(algo->ribbonPage()) && algo->ribbonPage() != pEnhance) continue;
        const QString cmdId = QStringLiteral("ct.proc.") + algo->id();
        const QString dispName = detail::translateDynamic(algo->displayName());
        const QString grpName = algo->id().startsWith(QStringLiteral("denoise.")) ? QCoreApplication::translate("CtStudio", "Denoise")
            : algo->id().startsWith(QStringLiteral("calib.")) ? grpCalib
            : (algo->id() == QStringLiteral("enhance.usm") || algo->id() == QStringLiteral("enhance.multiband"))
                ? QCoreApplication::translate("CtStudio", "Sharpen")
                : QCoreApplication::translate("CtStudio", "Contrast");
        const QString descText = detail::translateDynamic(algo->description());
        auto *algoAct = registerAction(
            context, cmdId, dispName, algo->iconName(), {},
            {pEnhance, grpName, CommandSize::Small, {}, idEnhance},
            [this, id = algo->id()]() { openFilterDialog(id); });
        if (algoAct) {
            algoAct->setToolTip(dispName + QStringLiteral(" — ") + descText);
        }
    }

    registerAction(
        context, QStringLiteral("ct.proc.presets"), QCoreApplication::translate("CtStudio", "Preset Recipes"),
        QStringLiteral("bookmark_multiple"), QKeySequence(QStringLiteral("Ctrl+Alt+B")),
        {pEnhance, grpPresets, CommandSize::Large, {}, idEnhance},
        [this]() { openPresetRecipeDialog(); });
    undoAction_ = registerAction(
        context, QStringLiteral("ct.proc.undo"), QCoreApplication::translate("CtStudio", "Undo"),
        QStringLiteral("arrow_undo"), QKeySequence::Undo,
        {pEnhance, grpPresets, CommandSize::Small, {}, idEnhance},
        [this]() {
            if (auto *img = activeImage()) {
                if (!img->undo()) {
                    detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "No undoable operation in current image window"));
                }
                syncActiveImageUi();
            }
        });
    redoAction_ = registerAction(
        context, QStringLiteral("ct.proc.redo"), QCoreApplication::translate("CtStudio", "Redo"),
        QStringLiteral("arrow_redo"), QKeySequence::Redo,
        {pEnhance, grpPresets, CommandSize::Small, {}, idEnhance},
        [this]() {
            if (auto *img = activeImage()) {
                if (!img->redo()) {
                    detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "No redoable operation in current image window"));
                }
                syncActiveImageUi();
            }
        });
    compareRawAction_ = registerAction(
        context, QStringLiteral("ct.proc.compare"), QCoreApplication::translate("CtStudio", "Compare Original"),
        QStringLiteral("eye"), QKeySequence(QStringLiteral("Ctrl+Alt+C")),
        {pEnhance, grpPresets, CommandSize::Small, {}, idEnhance},
        [this]() {
            if (auto *img = activeImage()) {
                img->toggleCompareRaw();
                syncActiveImageUi();
            }
        });
    if (compareRawAction_) compareRawAction_->setCheckable(true);

    registerAction(
        context, QStringLiteral("ct.proc.reset"), QCoreApplication::translate("CtStudio", "Restore Original"),
        QStringLiteral("arrow_reset"), {},
        {pEnhance, grpPresets, CommandSize::Small, {}, idEnhance},
        [this]() {
            if (auto *img = activeImage()) {
                if (img->isLiveStream()) {
                    detail::reportModuleStatus(
                        shell_,
                        QCoreApplication::translate("CtStudio", "Live acquisition window does not support pixel restore (disable live preview processing in Calibration/Filter panel)"));
                    return;
                }
                img->resetToRawUndoable();
                detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Restored current image to raw pixels (Ctrl+Z to undo)"));
                syncActiveImageUi();
            }
        });

    for (const auto &algo : proc::ImageFilterRegistry::instance().all()) {
        if (!algo || !algo->exposeInGenericRibbon()) continue;
        if (!proc::isAdvancedRibbonPage(algo->ribbonPage()) && algo->ribbonPage() != pRestore) continue;
        const QString cmdId = QStringLiteral("ct.proc.") + algo->id();
        const CommandSize sz =
            (algo->id() == QStringLiteral("restore.deconv") ||
             algo->id() == QStringLiteral("morph.ops"))
                ? CommandSize::Large
                : CommandSize::Small;
        QString label = detail::translateDynamic(algo->displayName());
        if (algo->id() == QStringLiteral("morph.ops")) label = QCoreApplication::translate("CtStudio", "Morphology");
        else if (algo->id() == QStringLiteral("restore.deconv")) label = QCoreApplication::translate("CtStudio", "Deconvolution");
        const QString grpName = algo->id().startsWith(QStringLiteral("morph."))
            ? QCoreApplication::translate("CtStudio", "Morphology")
            : QCoreApplication::translate("CtStudio", "Restoration");
        const QString descText = detail::translateDynamic(algo->description());
        auto *algoAct = registerAction(
            context, cmdId, label, algo->iconName(), {},
            {pRestore, grpName, sz, {}, idRestore},
            [this, id = algo->id()]() { openFilterDialog(id); });
        if (algoAct) {
            algoAct->setToolTip(detail::translateDynamic(algo->displayName()) + QStringLiteral(" — ") + descText);
        }
    }

    auto *fftAct = registerAction(
        context, QStringLiteral("ct.proc.freq.fft"), QCoreApplication::translate("CtStudio", "FFT Filter"),
        QStringLiteral("pulse"), QKeySequence(QStringLiteral("Ctrl+Alt+F")),
        {pRestore, grpFreq, CommandSize::Large, {}, idRestore},
        [this]() { openFftFilterDialog(); });
    if (fftAct) fftAct->setToolTip(QCoreApplication::translate("CtStudio", "2D Fourier spectrum & notch/bandpass frequency filtering"));
    registerAction(
        context, QStringLiteral("ct.multi.register"), QCoreApplication::translate("CtStudio", "Image Registration"),
        QStringLiteral("dual_screen"), {},
        {pRestore, grpFusion, CommandSize::Large, {}, idRestore},
        [this]() { openMultiImageStudioDialog(0); });
    registerAction(
        context, QStringLiteral("ct.multi.stitch"), QCoreApplication::translate("CtStudio", "Image Stitching"),
        QStringLiteral("slide_grid"), {},
        {pRestore, grpFusion, CommandSize::Large, {}, idRestore},
        [this]() { openMultiImageStudioDialog(1); });
    registerAction(
        context, QStringLiteral("ct.multi.hdr"), QCoreApplication::translate("CtStudio", "HDR Fusion"),
        QStringLiteral("merge"), {},
        {pRestore, grpFusion, CommandSize::Large, {}, idRestore},
        [this]() { openMultiImageStudioDialog(2); });

    registerAction(
        context, QStringLiteral("ct.proc.adv.presets"), QCoreApplication::translate("CtStudio", "Preset Recipes"),
        QStringLiteral("bookmark_multiple"), {},
        {pRestore, QCoreApplication::translate("CtStudio", "History"), CommandSize::Large, {}, idRestore},
        [this]() { openPresetRecipeDialog(); });
    advUndoAction_ = registerAction(
        context, QStringLiteral("ct.proc.adv.undo"), QCoreApplication::translate("CtStudio", "Undo"),
        QStringLiteral("arrow_undo"), {},
        {pRestore, QCoreApplication::translate("CtStudio", "History"), CommandSize::Small, {}, idRestore},
        [this]() {
            if (auto *img = activeImage()) { img->undo(); syncActiveImageUi(); }
        });
    advRedoAction_ = registerAction(
        context, QStringLiteral("ct.proc.adv.redo"), QCoreApplication::translate("CtStudio", "Redo"),
        QStringLiteral("arrow_redo"), {},
        {pRestore, QCoreApplication::translate("CtStudio", "History"), CommandSize::Small, {}, idRestore},
        [this]() {
            if (auto *img = activeImage()) { img->redo(); syncActiveImageUi(); }
        });
    advCompareRawAction_ = registerAction(
        context, QStringLiteral("ct.proc.adv.compare"), QCoreApplication::translate("CtStudio", "Compare Original"),
        QStringLiteral("eye"), {},
        {pRestore, QCoreApplication::translate("CtStudio", "History"), CommandSize::Small, {}, idRestore},
        [this]() {
            if (auto *img = activeImage()) { img->toggleCompareRaw(); syncActiveImageUi(); }
        });
    if (advCompareRawAction_) advCompareRawAction_->setCheckable(true);

    auto *panAct = registerAction(
        context, QStringLiteral("ct.measure.pan"), QCoreApplication::translate("CtStudio", "Browse / Select"),
        QStringLiteral("cursor"), QKeySequence(Qt::Key_Escape),
        {pMeasure, grpGeom, CommandSize::Large, {}, idMeasure},
        [this]() { setActiveToolMode(ImageCanvas::ToolMode::Pan); });
    if (panAct) {
        panAct->setCheckable(true);
        panAct->setChecked(true);
        toolActions_.insert(static_cast<int>(ImageCanvas::ToolMode::Pan), panAct);
    }

    const auto kindToToolMode = [](proc::MeasurementKind kind) -> ImageCanvas::ToolMode {
        switch (kind) {
        case proc::MeasurementKind::Line: return ImageCanvas::ToolMode::Line;
        case proc::MeasurementKind::Profile: return ImageCanvas::ToolMode::Profile;
        case proc::MeasurementKind::Angle: return ImageCanvas::ToolMode::Angle;
        case proc::MeasurementKind::Circle: return ImageCanvas::ToolMode::Circle;
        case proc::MeasurementKind::Ellipse: return ImageCanvas::ToolMode::Ellipse;
        case proc::MeasurementKind::Rectangle: return ImageCanvas::ToolMode::Rectangle;
        case proc::MeasurementKind::Polygon: return ImageCanvas::ToolMode::Polygon;
        }
        return ImageCanvas::ToolMode::Pan;
    };

    for (const auto &tool : proc::MeasurementToolRegistry::instance().all()) {
        if (!tool) continue;
        const auto mode = kindToToolMode(tool->kind());
        const CommandSize sz =
            (tool->kind() == proc::MeasurementKind::Line ||
             tool->kind() == proc::MeasurementKind::Profile ||
             tool->kind() == proc::MeasurementKind::Angle)
                ? CommandSize::Large
                : CommandSize::Small;
        QKeySequence toolShortcut;
        switch (tool->kind()) {
        case proc::MeasurementKind::Line: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+L")); break;
        case proc::MeasurementKind::Profile: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+P")); break;
        case proc::MeasurementKind::Angle: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+N")); break;
        case proc::MeasurementKind::Circle: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+O")); break;
        case proc::MeasurementKind::Ellipse: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+E")); break;
        case proc::MeasurementKind::Rectangle: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+R")); break;
        case proc::MeasurementKind::Polygon: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+G")); break;
        }
        auto *toolAct = registerAction(
            context, QStringLiteral("ct.") + tool->id(),
            detail::translateDynamic(tool->displayName()),
            tool->iconName(), toolShortcut,
            {pMeasure, grpGeom, sz, {}, idMeasure},
            [this, mode]() { setActiveToolMode(mode); });
        if (toolAct) {
            toolAct->setCheckable(true);
            toolAct->setToolTip(detail::translateDynamic(tool->tooltip()));
            toolActions_.insert(static_cast<int>(mode), toolAct);
        }
    }

    registerAction(
        context, QStringLiteral("ct.measure.settings"), QCoreApplication::translate("CtStudio", "Edge Calibration"),
        QStringLiteral("wrench"), QKeySequence(QStringLiteral("Ctrl+Alt+K")),
        {pMeasure, QCoreApplication::translate("CtStudio", "Edge Detection"), CommandSize::Large, {}, idMeasure},
        [this]() { openMetrologySettingsDialog(); });
    registerAction(
        context, QStringLiteral("ct.measure.list"), QCoreApplication::translate("CtStudio", "Measurement List"),
        QStringLiteral("document_table"), QKeySequence(QStringLiteral("Ctrl+Alt+M")),
        {pMeasure, grpMetRes, CommandSize::Large, {}, idMeasure},
        [this]() { openMeasurementListDialog(); });
    registerAction(
        context, QStringLiteral("ct.measure.profile_chart"), QCoreApplication::translate("CtStudio", "Profile Chart"),
        QStringLiteral("data_trending"), {},
        {pMeasure, grpMetRes, CommandSize::Small, {}, idMeasure},
        [this]() { openLineProfileDialog(); });
    registerAction(
        context, QStringLiteral("ct.measure.clear"), QCoreApplication::translate("CtStudio", "Clear Measurements"),
        QStringLiteral("eraser"), {},
        {pMeasure, grpMetRes, CommandSize::Small, {}, idMeasure},
        [this]() {
            if (auto *img = activeImage()) {
                img->clearMeasurementsUndoable();
                detail::reportModuleStatus(
                    shell_, QCoreApplication::translate("CtStudio", "Cleared all measurements in active image window (Ctrl+Z to undo)"));
                syncActiveImageUi();
            }
        });

    measureUndoAction_ = registerAction(
        context, QStringLiteral("ct.measure.undo"), QCoreApplication::translate("CtStudio", "Undo"),
        QStringLiteral("arrow_undo"), {},
        {pMeasure, grpUndoRedo, CommandSize::Large, {}, idMeasure},
        [this]() {
            if (auto *img = activeImage()) {
                img->undo();
                syncActiveImageUi();
            }
        });
    measureRedoAction_ = registerAction(
        context, QStringLiteral("ct.measure.redo"), QCoreApplication::translate("CtStudio", "Redo"),
        QStringLiteral("arrow_redo"), {},
        {pMeasure, grpUndoRedo, CommandSize::Large, {}, idMeasure},
        [this]() {
            if (auto *img = activeImage()) {
                img->redo();
                syncActiveImageUi();
            }
        });

    const QString menuWinPos = QCoreApplication::translate("CtStudio", "Window Placement");
    registerAction(context, QStringLiteral("ct.workspace.split.right"), QCoreApplication::translate("CtStudio", "Split Horizontal"),
        QStringLiteral("split_horizontal"), {},
        {pWorkspace, grpSplitWin, CommandSize::Large, {}, idWorkspace},
        [this]() { shell_.splitDocument(shell_.activeDocumentId(), Qt::Horizontal); });
    registerAction(context, QStringLiteral("ct.workspace.split.bottom"), QCoreApplication::translate("CtStudio", "Split Vertical"),
        QStringLiteral("split_vertical"), {},
        {pWorkspace, grpSplitWin, CommandSize::Large, {}, idWorkspace},
        [this]() { shell_.splitDocument(shell_.activeDocumentId(), Qt::Vertical); });
    registerAction(context, QStringLiteral("ct.workspace.float"), QCoreApplication::translate("CtStudio", "Float Current"),
        QStringLiteral("window_new"), {},
        {pWorkspace, QCoreApplication::translate("CtStudio", "Arrange Windows"), CommandSize::MenuOnly, menuWinPos, idWorkspace},
        [this]() { shell_.floatDocument(shell_.activeDocumentId()); });
    registerAction(context, QStringLiteral("ct.workspace.dock"), QCoreApplication::translate("CtStudio", "Dock Again"),
        QStringLiteral("window"), {},
        {pWorkspace, QCoreApplication::translate("CtStudio", "Arrange Windows"), CommandSize::MenuOnly, menuWinPos, idWorkspace},
        [this]() { shell_.dockDocument(shell_.activeDocumentId()); });
    registerAction(context, QStringLiteral("ct.image.next_tab"), QCoreApplication::translate("CtStudio", "Next Image Window"),
        QStringLiteral("arrow_sync"), QKeySequence(QStringLiteral("Ctrl+Tab")),
        {pWorkspace, QCoreApplication::translate("CtStudio", "Arrange Windows"), CommandSize::MenuOnly, menuWinPos, idWorkspace},
        [this]() {
            const auto ids = shell_.documentIds();
            if (ids.size() < 2) return;
            const int cur = ids.indexOf(shell_.activeDocumentId());
            shell_.activateDocument(ids[(cur + 1) % ids.size()]);
        });
    registerAction(context, QStringLiteral("ct.workspace.save"), QCoreApplication::translate("CtStudio", "Save Layout"),
        QStringLiteral("save"), QKeySequence(QStringLiteral("Ctrl+S")),
        {pWorkspace, grpLayout, CommandSize::Large, {}, idWorkspace},
        [this]() {
            int skippedTransient = 0;
            for (const auto &id : shell_.documentIds()) {
                if (auto *img = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
                    img && img->sourceDescriptor().isEmpty()) {
                    ++skippedTransient;
                }
            }
            QString error;
            const bool ok = shell_.saveLayout(&error);
            if (!ok) {
                detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Failed to save layout: %1").arg(error), true);
            } else if (skippedTransient > 0) {
                detail::reportModuleStatus(
                    shell_,
                    QCoreApplication::translate("CtStudio", "Layout saved (skipped %1 unsaved transient/live image windows)")
                        .arg(skippedTransient),
                    false);
            } else {
                detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Layout saved"), false);
            }
        }, true);
    shell_.commands().setShortcutLocked(QStringLiteral("ct.workspace.save"), true);
    registerAction(context, QStringLiteral("ct.workspace.restore"), QCoreApplication::translate("CtStudio", "Restore Layout"),
        QStringLiteral("arrow_undo"), QKeySequence(QStringLiteral("Ctrl+Shift+R")),
        {pWorkspace, grpLayout, CommandSize::Small, {}, idWorkspace},
        [this]() {
            shell_.restoreLayout([this](bool ok, const QString &error) {
                if (ok) {
                    detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Layout restored"), false);
                } else if (!error.isEmpty()) {
                    detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Failed to restore layout: %1").arg(error), true);
                }
            });
        });
    registerAction(context, QStringLiteral("ct.workspace.reset"), QCoreApplication::translate("CtStudio", "Reset Layout"),
        QStringLiteral("arrow_undo"), {},
        {pWorkspace, grpLayout, CommandSize::Small, {}, idWorkspace},
        [this]() {
            shell_.resetToDefaultLayout([this](bool ok) {
                if (ok) detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Default layout restored"), false);
            });
        });
    registerAction(context, QStringLiteral("ct.app.quit"), QCoreApplication::translate("CtStudio", "Exit"),
        QStringLiteral("dismiss"), QKeySequence(QStringLiteral("Ctrl+Q")),
        {pFile, QCoreApplication::translate("CtStudio", "Application"), CommandSize::Small, {}, idFile},
        [this]() {
            if (onQuitRequested) onQuitRequested();
            else shell_.window()->close();
        });
}

} // namespace ct
