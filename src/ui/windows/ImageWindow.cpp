#include "ui/windows/ImageWindow.h"

#include "AppSettings.h"
#include "ui/theme/IconManager.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "ui/dialogs/RawImportDialog.h"
#include "TestImages.h"
#include "ui/theme/ThemeManager.h"
#include "io/CtImageCodec.h"
#include "processing/CvQtBridge.h"

#include <QAction>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QImageWriter>
#include <QJsonValue>
#include <QLabel>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QResizeEvent>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QStandardPaths>
#include <QStyle>
#include <QProxyStyle>
#include <QStyleFactory>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ct {
namespace {

// QToolBarLayout uses style pixel metrics instead of QLayout contents margins.
// Give it the same vertical inset as the design metrics, without moving children.
class ImageToolbarStyle final : public QProxyStyle {
public:
    ImageToolbarStyle() : QProxyStyle(QStyleFactory::create(QStringLiteral("Fusion"))) {}
    int pixelMetric(PixelMetric metric, const QStyleOption *option = nullptr,
                    const QWidget *widget = nullptr) const override {
        if (metric == PM_ToolBarItemMargin) {
            const auto m = theme::metrics();
            return (m.imageToolbarHeight - m.imageButtonSize) / 2;
        }
        if (metric == PM_ToolBarFrameWidth) return 0;
        return QProxyStyle::pixelMetric(metric, option, widget);
    }
};

QString fileDisplayName(const QString &path) {
    if (path.isEmpty()) return {};
    return QFileInfo(path).fileName();
}

QImage normalize16To8Bit(const QImage &src) {
    if (src.isNull() || src.format() != QImage::Format_Grayscale16) {
        return src;
    }
    quint16 minVal = std::numeric_limits<quint16>::max();
    quint16 maxVal = 0;
    for (int y = 0; y < src.height(); ++y) {
        const auto *line = reinterpret_cast<const quint16 *>(src.constScanLine(y));
        for (int x = 0; x < src.width(); ++x) {
            minVal = std::min(minVal, line[x]);
            maxVal = std::max(maxVal, line[x]);
        }
    }
    QImage out(src.size(), QImage::Format_Grayscale8);
    if (out.isNull()) return {};
    if (maxVal == minVal) {
        out.fill(static_cast<quint8>(std::lround(minVal / 257.0)));
        return out;
    }
    const double scale = 255.0 / static_cast<double>(maxVal - minVal);
    for (int y = 0; y < src.height(); ++y) {
        const auto *in = reinterpret_cast<const quint16 *>(src.constScanLine(y));
        auto *dst = out.scanLine(y);
        for (int x = 0; x < src.width(); ++x) {
            dst[x] = static_cast<quint8>(
                std::clamp<long>(std::lround((in[x] - minVal) * scale), 0, 255));
        }
    }
    return out;
}

// ============================================================================
// Per-Window Undo/Redo Command Implementations
// ============================================================================

class WorkingImageCommand final : public IImageUndoCommand {
public:
    WorkingImageCommand(QPointer<ImageCanvas> canvas,
                        QString title,
                        QImage beforeImg, QString beforeLabel, bool beforeProcessed,
                        QImage afterImg, QString afterLabel, bool afterProcessed)
        : canvas_(canvas), title_(std::move(title)),
          beforeImg_(std::move(beforeImg)), beforeLabel_(std::move(beforeLabel)),
          beforeProcessed_(beforeProcessed),
          afterImg_(std::move(afterImg)), afterLabel_(std::move(afterLabel)),
          afterProcessed_(afterProcessed) {}

    QString label() const override { return title_; }
    void undo() override {
        if (canvas_) canvas_->restoreWorkingImageDirect(beforeImg_, beforeLabel_, beforeProcessed_);
    }
    void redo() override {
        if (canvas_) canvas_->restoreWorkingImageDirect(afterImg_, afterLabel_, afterProcessed_);
    }

private:
    QPointer<ImageCanvas> canvas_;
    QString title_;
    QImage beforeImg_;
    QString beforeLabel_;
    bool beforeProcessed_ = false;
    QImage afterImg_;
    QString afterLabel_;
    bool afterProcessed_ = false;
};

class AddMeasurementCommand final : public IImageUndoCommand {
public:
    AddMeasurementCommand(QPointer<ImageCanvas> canvas, proc::MeasurementItem item)
        : canvas_(canvas), item_(std::move(item)) {}
    QString label() const override {
        return QStringLiteral("添加%1测量").arg(proc::measurementKindName(item_.kind));
    }
    void undo() override {
        if (canvas_) canvas_->removeMeasurementDirect(item_.id);
    }
    void redo() override {
        if (canvas_) canvas_->addMeasurementDirect(item_);
    }

private:
    QPointer<ImageCanvas> canvas_;
    proc::MeasurementItem item_;
};

class ModifyMeasurementCommand final : public IImageUndoCommand {
public:
    ModifyMeasurementCommand(QPointer<ImageCanvas> canvas,
                             proc::MeasurementItem before,
                             proc::MeasurementItem after)
        : canvas_(canvas), before_(std::move(before)), after_(std::move(after)) {}
    QString label() const override {
        return QStringLiteral("调整%1测量").arg(proc::measurementKindName(after_.kind));
    }
    void undo() override {
        if (canvas_) canvas_->replaceMeasurementDirect(before_);
    }
    void redo() override {
        if (canvas_) canvas_->replaceMeasurementDirect(after_);
    }

private:
    QPointer<ImageCanvas> canvas_;
    proc::MeasurementItem before_;
    proc::MeasurementItem after_;
};

class RemoveMeasurementCommand final : public IImageUndoCommand {
public:
    RemoveMeasurementCommand(QPointer<ImageCanvas> canvas, proc::MeasurementItem removed)
        : canvas_(canvas), removed_(std::move(removed)) {}
    QString label() const override {
        return QStringLiteral("删除%1测量").arg(proc::measurementKindName(removed_.kind));
    }
    void undo() override {
        if (canvas_) canvas_->addMeasurementDirect(removed_);
    }
    void redo() override {
        if (canvas_) canvas_->removeMeasurementDirect(removed_.id);
    }

private:
    QPointer<ImageCanvas> canvas_;
    proc::MeasurementItem removed_;
};

class ClearMeasurementsCommand final : public IImageUndoCommand {
public:
    ClearMeasurementsCommand(QPointer<ImageCanvas> canvas,
                             std::vector<proc::MeasurementItem> oldItems)
        : canvas_(canvas), oldItems_(std::move(oldItems)) {}
    QString label() const override { return QStringLiteral("清除全部测量"); }
    void undo() override {
        if (canvas_) canvas_->setMeasurementsDirect(oldItems_);
    }
    void redo() override {
        if (canvas_) canvas_->setMeasurementsDirect({});
    }

private:
    QPointer<ImageCanvas> canvas_;
    std::vector<proc::MeasurementItem> oldItems_;
};

class EdgeOptionsCommand final : public IImageUndoCommand {
public:
    EdgeOptionsCommand(QPointer<ImageCanvas> canvas,
                       proc::EdgeDetectOptions before,
                       proc::EdgeDetectOptions after)
        : canvas_(canvas), before_(before), after_(after) {}
    QString label() const override { return QStringLiteral("修改自动寻边参数"); }
    void undo() override {
        if (canvas_) canvas_->setEdgeDetectOptionsDirect(before_);
    }
    void redo() override {
        if (canvas_) canvas_->setEdgeDetectOptionsDirect(after_);
    }

private:
    QPointer<ImageCanvas> canvas_;
    proc::EdgeDetectOptions before_;
    proc::EdgeDetectOptions after_;
};

class PixelSpacingCommand final : public IImageUndoCommand {
public:
    PixelSpacingCommand(QPointer<ImageCanvas> canvas, double before, double after)
        : canvas_(canvas), before_(before), after_(after) {}
    QString label() const override { return QStringLiteral("修改物理像素标定"); }
    void undo() override {
        if (canvas_) canvas_->setPixelSpacingMmDirect(before_);
    }
    void redo() override {
        if (canvas_) canvas_->setPixelSpacingMmDirect(after_);
    }

private:
    QPointer<ImageCanvas> canvas_;
    double before_ = 0.0;
    double after_ = 0.0;
};

} // namespace

ImageWindow::ImageWindow(QString id, QWidget *parent)
    : QWidget(parent), id_(std::move(id)) {
    setObjectName(QStringLiteral("ImageWindow"));
    history_.onChanged = [this]() {
        updateStatus();
        if (onHistoryChanged) onHistoryChanged();
    };
    buildUi();
    updateStatus();
}

ImageWindow::~ImageWindow() {
    filterCancel_ = true;
    ++filterJobGen_;
    if (filterWorker_.joinable()) {
        filterWorker_.join();
    }
}

void ImageWindow::buildUi() {
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    toolbar_ = new QToolBar(this);
    toolbar_->setObjectName(QStringLiteral("ImageToolbar"));
    auto *toolbarStyle = new ImageToolbarStyle;
    toolbarStyle->setParent(toolbar_);
    toolbar_->setStyle(toolbarStyle);
    toolbar_->setMovable(false);
    toolbar_->setFloatable(false);
    toolbar_->setToolButtonStyle(Qt::ToolButtonIconOnly);
    toolbar_->setIconSize(QSize(18, 18));
    toolbar_->setFixedHeight(theme::metrics().imageToolbarHeight);


    auto addIconAction = [this](const QString &title, const QString &tip,
                                const QString &iconName) {
        auto *action = toolbar_->addAction(title);
        action->setToolTip(tip);
        IconManager::instance().bind(action, iconName, 20);
        return action;
    };

    auto *openAction = addIconAction(QStringLiteral("打开"),
        QStringLiteral("打开图像（在此窗口替换当前图像）"), QStringLiteral("open"));
    connect(openAction, &QAction::triggered, this, [this]() { openFileDialog(); });

    auto *panAction = addIconAction(QStringLiteral("平移"),
        QStringLiteral("平移与选择控制点（Esc 返回平移）"), QStringLiteral("hand_draw"));
    connect(panAction, &QAction::triggered, this, [this]() {
        if (canvas_) {
            canvas_->setToolMode(ImageCanvas::ToolMode::Pan);
            canvas_->setFocus(Qt::ShortcutFocusReason);
        }
    });
    toolbar_->addSeparator();

    auto *zoomIn = addIconAction(QStringLiteral("放大"),
        QStringLiteral("放大图像"), QStringLiteral("zoom_in"));
    connect(zoomIn, &QAction::triggered, this, [this]() {
        auto state = canvas_->viewState();
        state.zoom = std::min(64.0, state.zoom * 1.25);
        canvas_->setViewState(state);
    });
    auto *zoomOut = addIconAction(QStringLiteral("缩小"),
        QStringLiteral("缩小图像"), QStringLiteral("zoom_out"));
    connect(zoomOut, &QAction::triggered, this, [this]() {
        auto state = canvas_->viewState();
        state.zoom = std::max(0.02, state.zoom / 1.25);
        canvas_->setViewState(state);
    });

    auto *fitAction = addIconAction(QStringLiteral("适应窗口"),
        QStringLiteral("适应窗口（F）"), QStringLiteral("resize_image"));
    connect(fitAction, &QAction::triggered, this, [this]() {
        canvas_->fitToWindow();
        updateStatus();
    });

    auto *actualAction = addIconAction(QStringLiteral("1:1"),
        QStringLiteral("原始像素比例（1）"), QStringLiteral("full_screen_maximize"));
    connect(actualAction, &QAction::triggered, this, [this]() {
        canvas_->actualSize();
        updateStatus();
    });

    toolbar_->addSeparator();
    auto *autoWlAction = addIconAction(QStringLiteral("自动窗宽窗位"),
        QStringLiteral("按当前帧最小/最大动态范围自动拉伸窗宽窗位"),
        QStringLiteral("wand"));
    connect(autoWlAction, &QAction::triggered, this, [this]() {
        if (canvas_) {
            canvas_->autoWindowLevel();
            updateStatus();
        }
    });

    auto *resetWindowAction = addIconAction(QStringLiteral("重置窗宽窗位"),
        QStringLiteral("重置窗宽窗位（也可在画布上右键拖动调整）"),
        QStringLiteral("brightness_high"));
    connect(resetWindowAction, &QAction::triggered, this, [this]() { resetWindowLevel(); });

    invert_ = new QToolButton(toolbar_);
    invert_->setObjectName(QStringLiteral("ImageInvertButton"));
    invert_->setCheckable(true);
    invert_->setToolTip(QStringLiteral("反相显示（只改显示，不改源像素）"));
    IconManager::instance().bind(invert_, QStringLiteral("color"), 20);
    toolbar_->addWidget(invert_);
    connect(invert_, &QToolButton::toggled, this, [this](bool) { applyInvert(); });

    histToggle_ = new QToolButton(toolbar_);
    histToggle_->setObjectName(QStringLiteral("ImageHistogramButton"));
    histToggle_->setCheckable(true);
    histToggle_->setToolTip(QStringLiteral("显示/隐藏实时灰度直方图、均值标准差与过饱和统计"));
    IconManager::instance().bind(histToggle_, QStringLiteral("text_bullet_list"), 20);
    toolbar_->addWidget(histToggle_);
    connect(histToggle_, &QToolButton::toggled, this, [this](bool on) {
        if (canvas_) canvas_->setHistogramOverlayVisible(on);
    });

    compareRawBtn_ = new QToolButton(toolbar_);
    compareRawBtn_->setObjectName(QStringLiteral("ImageCompareRawButton"));
    compareRawBtn_->setCheckable(true);
    compareRawBtn_->setEnabled(false);
    compareRawBtn_->setToolTip(QStringLiteral("原图/滤波结果即时对比"));
    IconManager::instance().bind(compareRawBtn_, QStringLiteral("eye"), 20);
    toolbar_->addWidget(compareRawBtn_);
    connect(compareRawBtn_, &QToolButton::toggled, this, [this](bool on) {
        setCompareRaw(on);
    });

    auto *spacer = new QWidget(toolbar_);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    toolbar_->addWidget(spacer);

    auto *focusAction = addIconAction(QStringLiteral("专注图像"),
        QStringLiteral("专注当前图像／恢复分屏（也可双击标签）"),
        QStringLiteral("arrow_maximize"));
    connect(focusAction, &QAction::triggered, this, [this]() {
        if (onFocusRequested) onFocusRequested();
    });

    layout->addWidget(toolbar_);
    auto *toolbarDivider = new QFrame(this);
    toolbarDivider->setObjectName(QStringLiteral("PanelRowDivider"));
    toolbarDivider->setFixedHeight(1);
    layout->addWidget(toolbarDivider);

    auto *canvasHost = new QWidget(this);
    canvasHost->setObjectName(QStringLiteral("ImageCanvasHost"));
    auto *canvasLayout = new QGridLayout(canvasHost);
    canvasLayout->setContentsMargins(0, 0, 0, 0);
    canvasLayout->setSpacing(0);
    canvas_ = new ImageCanvas(canvasHost);
    verticalScroll_ = new QScrollBar(Qt::Vertical, canvasHost);
    verticalScroll_->setObjectName(QStringLiteral("ImageVerticalScrollBar"));
    horizontalScroll_ = new QScrollBar(Qt::Horizontal, canvasHost);
    horizontalScroll_->setObjectName(QStringLiteral("ImageHorizontalScrollBar"));
    scrollCorner_ = new QWidget(canvasHost);
    scrollCorner_->setObjectName(QStringLiteral("ImageScrollCorner"));
    scrollCorner_->setFixedSize(12, 12);
    verticalScroll_->setFocusPolicy(Qt::NoFocus);
    horizontalScroll_->setFocusPolicy(Qt::NoFocus);
    verticalScroll_->setSingleStep(40);
    horizontalScroll_->setSingleStep(40);
    verticalScroll_->hide();
    horizontalScroll_->hide();
    scrollCorner_->hide();
    canvasLayout->addWidget(canvas_, 0, 0);
    canvasLayout->addWidget(verticalScroll_, 0, 1);
    canvasLayout->addWidget(horizontalScroll_, 1, 0);
    canvasLayout->addWidget(scrollCorner_, 1, 1);
    canvasLayout->setRowStretch(0, 1);
    canvasLayout->setColumnStretch(0, 1);
    layout->addWidget(canvasHost, 1);

    connect(verticalScroll_, &QScrollBar::valueChanged, this, [this](int value) {
        if (syncingScrollBars_ || !canvas_ || !canvas_->hasImage()) return;
        const auto state = canvas_->viewState();
        const double scaledH = canvas_->imageSize().height() * state.zoom;
        const double maxPanY = scaledH > canvas_->height() ? scaledH * 0.5 : 0.0;
        const double scaledW = canvas_->imageSize().width() * state.zoom;
        const double maxPanX = scaledW > canvas_->width() ? scaledW * 0.5 : 0.0;
        const double panX = horizontalScroll_ ? maxPanX - horizontalScroll_->value() : state.panX;
        canvas_->setPan(QPointF(panX, maxPanY - value), false);
    });
    connect(horizontalScroll_, &QScrollBar::valueChanged, this, [this](int value) {
        if (syncingScrollBars_ || !canvas_ || !canvas_->hasImage()) return;
        const auto state = canvas_->viewState();
        const double scaledW = canvas_->imageSize().width() * state.zoom;
        const double maxPanX = scaledW > canvas_->width() ? scaledW * 0.5 : 0.0;
        const double scaledH = canvas_->imageSize().height() * state.zoom;
        const double maxPanY = scaledH > canvas_->height() ? scaledH * 0.5 : 0.0;
        const double panY = verticalScroll_ ? maxPanY - verticalScroll_->value() : state.panY;
        canvas_->setPan(QPointF(maxPanX - value, panY), false);
    });

    auto *statusBar = new QWidget(this);
    statusBar->setObjectName(QStringLiteral("ImageStatusBar"));
    auto *statusLayout = new QHBoxLayout(statusBar);
    statusLayout->setContentsMargins(8, 2, 10, 2);
    statusLayout->setSpacing(10);
    infoLabel_ = new QLabel(statusBar);
    infoLabel_->setObjectName(QStringLiteral("ImageInfo"));
    infoLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    wlLabel_ = new QLabel(statusBar);
    wlLabel_->setObjectName(QStringLiteral("ImageWL"));
    satLabel_ = new QLabel(statusBar);
    satLabel_->setObjectName(QStringLiteral("PanelBadge"));
    satLabel_->setVisible(false);
    probeLabel_ = new QLabel(statusBar);
    probeLabel_->setVisible(AppSettings::instance().showPixelProbe());
    zoomLabel_ = new QLabel(statusBar);
    zoomLabel_->setObjectName(QStringLiteral("ImageZoom"));
    probeLabel_->setObjectName(QStringLiteral("ImageProbe"));
    probeLabel_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    statusLayout->addWidget(zoomLabel_);
    statusLayout->addWidget(infoLabel_);
    statusLayout->addWidget(wlLabel_);
    statusLayout->addWidget(satLabel_);
    statusLayout->addStretch(1);
    statusLayout->addWidget(probeLabel_);
    layout->addWidget(statusBar);

    canvas_->onViewStateChanged = [this]() {
        updateStatus();
        updateScrollBars();
    };
    canvas_->onViewportChanged = [this]() { updateScrollBars(); };
    canvas_->onProbe = [this](const QString &text) {
        probeText_ = text;
        updateStatusPresentation();
    };
    // Wire per-window Undo/Redo hooks for all measurement interactions!
    canvas_->onMeasurementCommitted = [this](proc::MeasurementItem item) {
        history_.pushAndExecute(
            std::make_unique<AddMeasurementCommand>(QPointer(canvas_), std::move(item)));
    };
    canvas_->onMeasurementModified = [this](proc::MeasurementItem before,
                                            proc::MeasurementItem after) {
        history_.pushAlreadyExecuted(
            std::make_unique<ModifyMeasurementCommand>(
                QPointer(canvas_), std::move(before), std::move(after)));
    };
    canvas_->onMeasurementDeleteRequested = [this](std::uint64_t id) {
        deleteMeasurementUndoable(id);
    };
    updateScrollBars();
}

// ============================================================================
// Per-Window Undo / Redo & Non-Destructive Processing
// ============================================================================

bool ImageWindow::undo() { return history_.undo(); }
bool ImageWindow::redo() { return history_.redo(); }
bool ImageWindow::canUndo() const { return history_.canUndo(); }
bool ImageWindow::canRedo() const { return history_.canRedo(); }
QString ImageWindow::undoText() const { return history_.undoText(); }
QString ImageWindow::redoText() const { return history_.redoText(); }

void ImageWindow::cancelRunningFilter() {
    filterCancel_ = true;
}

void ImageWindow::commitFilterResultUndoable(const proc::FilterExecutionResult &res) {
    if (!canvas_ || !res.ok || res.outputImage.isNull()) return;
    const QImage beforeImg = canvas_->workingImage();
    const QString beforeLabel = canvas_->activeFilterLabel();
    const bool beforeProcessed = canvas_->hasProcessedImage();
    history_.pushAndExecute(std::make_unique<WorkingImageCommand>(
        QPointer(canvas_), res.algorithmName,
        beforeImg, beforeLabel, beforeProcessed,
        res.outputImage, res.summary, true));
}

bool ImageWindow::applyFilterAsync(
    const QString &algorithmId,
    const proc::FilterParameterMap &params,
    bool applyOnRaw,
    std::function<void(int)> onProgress,
    std::function<void(const proc::FilterExecutionResult &)> onFinished) {
    if (!canvas_ || !canvas_->hasImage()) return false;
    auto algo = proc::ImageFilterRegistry::instance().find(algorithmId);
    if (!algo) return false;

    if (filterRunning_.load()) {
        filterCancel_ = true;
    }
    if (filterWorker_.joinable()) {
        filterWorker_.join();
    }

    const QImage srcQImg = applyOnRaw ? canvas_->rawSourceImage() : canvas_->workingImage();
    const cv::Mat srcMat = proc::qImageToCvMatCopy(srcQImg);
    if (srcMat.empty()) return false;

    filterCancel_ = false;
    filterRunning_ = true;
    const std::uint64_t myGen = ++filterJobGen_;
    QPointer<ImageWindow> selfGuard(this);

    filterWorker_ = std::thread([this, selfGuard, algo, srcMat, params, myGen,
                                 onProgress = std::move(onProgress),
                                 onFinished = std::move(onFinished)]() {
        proc::FilterExecutionContext ctx;
        ctx.cancel = &filterCancel_;
        if (onProgress) {
            ctx.onProgress = [selfGuard, onProgress](int pct) {
                if (selfGuard) {
                    QMetaObject::invokeMethod(
                        selfGuard, [onProgress, pct]() { onProgress(pct); },
                        Qt::QueuedConnection);
                }
            };
        }
        const auto res = algo->execute(srcMat, params, ctx);
        filterRunning_ = false;
        if (selfGuard) {
            QMetaObject::invokeMethod(
                selfGuard,
                [selfGuard, myGen, res, onFinished]() {
                    if (!selfGuard || selfGuard->filterJobGen_.load() != myGen) return;
                    if (res.ok && !res.canceled) {
                        selfGuard->commitFilterResultUndoable(res);
                    }
                    if (onFinished) onFinished(res);
                },
                Qt::QueuedConnection);
        }
    });
    return true;
}

bool ImageWindow::applyMultiFrameRecursiveStackAsync(
    std::vector<cv::Mat> frames,
    const proc::TemporalRecursiveFilter::Options &opts,
    std::function<void(int)> onProgress,
    std::function<void(const proc::FilterExecutionResult &)> onFinished) {
    if (!canvas_ || frames.empty()) return false;
    if (filterRunning_.load()) filterCancel_ = true;
    if (filterWorker_.joinable()) filterWorker_.join();

    filterCancel_ = false;
    filterRunning_ = true;
    const std::uint64_t myGen = ++filterJobGen_;
    QPointer<ImageWindow> selfGuard(this);

    filterWorker_ = std::thread([this, selfGuard, frames = std::move(frames), opts, myGen,
                                 onProgress = std::move(onProgress),
                                 onFinished = std::move(onFinished)]() {
        proc::FilterExecutionContext ctx;
        ctx.cancel = &filterCancel_;
        if (onProgress) {
            ctx.onProgress = [selfGuard, onProgress](int pct) {
                if (selfGuard) {
                    QMetaObject::invokeMethod(
                        selfGuard, [onProgress, pct]() { onProgress(pct); },
                        Qt::QueuedConnection);
                }
            };
        }
        const auto res = proc::TemporalRecursiveFilter::processStack(frames, opts, ctx);
        filterRunning_ = false;
        if (selfGuard) {
            QMetaObject::invokeMethod(
                selfGuard,
                [selfGuard, myGen, res, onFinished]() {
                    if (!selfGuard || selfGuard->filterJobGen_.load() != myGen) return;
                    if (res.ok && !res.canceled) {
                        if (!selfGuard->hasImage()) {
                            selfGuard->canvas_->setImage(res.outputImage);
                        } else {
                            selfGuard->commitFilterResultUndoable(res);
                        }
                    }
                    if (onFinished) onFinished(res);
                },
                Qt::QueuedConnection);
        }
    });
    return true;
}

bool ImageWindow::applyFilterSyncForTest(const QString &algorithmId,
                                         const proc::FilterParameterMap &params,
                                         bool applyOnRaw,
                                         proc::FilterExecutionResult *outResult) {
    if (!canvas_ || !canvas_->hasImage()) return false;
    auto algo = proc::ImageFilterRegistry::instance().find(algorithmId);
    if (!algo) return false;
    const QImage srcQImg = applyOnRaw ? canvas_->rawSourceImage() : canvas_->workingImage();
    const cv::Mat srcMat = proc::qImageToCvMatCopy(srcQImg);
    const auto res = algo->execute(srcMat, params, {});
    if (outResult) *outResult = res;
    if (!res.ok) return false;
    commitFilterResultUndoable(res);
    return true;
}

void ImageWindow::resetToRawUndoable() {
    if (!canvas_ || !canvas_->hasProcessedImage()) return;
    const QImage beforeImg = canvas_->workingImage();
    const QString beforeLabel = canvas_->activeFilterLabel();
    history_.pushAndExecute(std::make_unique<WorkingImageCommand>(
        QPointer(canvas_), QStringLiteral("还原原图"),
        beforeImg, beforeLabel, true,
        canvas_->rawSourceImage(), QString(), false));
}

void ImageWindow::toggleCompareRaw() {
    if (!canvas_ || !canvas_->hasProcessedImage()) return;
    setCompareRaw(!canvas_->isComparingRaw());
}

void ImageWindow::setCompareRaw(bool compare) {
    if (!canvas_) return;
    canvas_->setCompareRaw(compare);
    if (compareRawBtn_) {
        const QSignalBlocker block(compareRawBtn_);
        compareRawBtn_->setChecked(canvas_->isComparingRaw());
    }
    updateStatus();
}

bool ImageWindow::isComparingRaw() const {
    return canvas_ && canvas_->isComparingRaw();
}

void ImageWindow::setLiveRecursiveFilter(
    bool enabled, const proc::TemporalRecursiveFilter::Options &opts) {
    liveRecursiveEnabled_ = enabled;
    liveRecursiveFilter_.setOptions(opts);
    if (!enabled) {
        liveRecursiveFilter_.reset();
    }
    updateStatus();
}

proc::TemporalRecursiveFilter::Options ImageWindow::liveRecursiveOptions() const {
    return liveRecursiveFilter_.options();
}

void ImageWindow::resetLiveRecursiveFilter() {
    liveRecursiveFilter_.reset();
}

void ImageWindow::clearMeasurementsUndoable() {
    if (!canvas_ || canvas_->measurements().empty()) return;
    history_.pushAndExecute(std::make_unique<ClearMeasurementsCommand>(
        QPointer(canvas_), canvas_->measurements()));
}

void ImageWindow::deleteMeasurementUndoable(std::uint64_t id) {
    if (!canvas_) return;
    for (const auto &m : canvas_->measurements()) {
        if (m.id == id) {
            history_.pushAndExecute(std::make_unique<RemoveMeasurementCommand>(
                QPointer(canvas_), m));
            return;
        }
    }
}

void ImageWindow::setEdgeDetectOptionsUndoable(const proc::EdgeDetectOptions &opts) {
    if (!canvas_) return;
    const auto prev = canvas_->edgeDetectOptions();
    history_.pushAndExecute(std::make_unique<EdgeOptionsCommand>(
        QPointer(canvas_), prev, opts));
}

void ImageWindow::setPixelSpacingUndoable(double mmPerPx) {
    if (!canvas_) return;
    const double prev = canvas_->pixelSpacingMm();
    if (std::abs(prev - mmPerPx) < 1e-12) return;
    history_.pushAndExecute(std::make_unique<PixelSpacingCommand>(
        QPointer(canvas_), prev, mmPerPx));
}

// ============================================================================
// Standard Image Operations
// ============================================================================

void ImageWindow::applyInvert() {
    if (!canvas_ || !canvas_->hasImage()) return;
    const auto state = canvas_->viewState();
    canvas_->applyWindowLevel(state.center, state.width, state.gamma,
                              invert_ && invert_->isChecked());
}

void ImageWindow::resetWindowLevel() {
    if (!canvas_ || !canvas_->hasImage()) return;
    const double maximum = canvas_->maximumRawValue();
    canvas_->applyWindowLevel(maximum * 0.5, maximum + 1.0, 1.0,
                              invert_ && invert_->isChecked());
}

bool ImageWindow::hasImage() const {
    return canvas_ && canvas_->hasImage();
}

bool ImageWindow::openFile(const QString &path, const QString &title,
                           QString *error) {
    if (!canvas_) {
        if (error) *error = QStringLiteral("图像画布未初始化");
        return false;
    }
    cancelRunningFilter();
    QString loadError;
    if (!canvas_->loadImage(path, &loadError)) {
        setErrorStatus(loadError);
        if (error) *error = loadError;
        return false;
    }
    history_.clear();
    liveRecursiveFilter_.reset();
    updateScrollBars();
    if (AppSettings::instance().fitNewImageWindow()) {
        canvas_->fitToWindow();
    } else {
        canvas_->actualSize();
    }
    hasError_ = false;
    statusError_.clear();
    sourceKind_ = SourceKind::File;
    sourcePath_ = QFileInfo(path).absoluteFilePath();
    sampleIndex_ = -1;
    title_ = title.isEmpty() ? QFileInfo(path).completeBaseName() : title;
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateStatus();
    notifyTitleChanged();
    ct::logging::info("image",
                      "打开图像 window={} file={} size={}x{} format={}",
                      id_.toStdString(), sourcePath_.toStdString(),
                      canvas_->imageSize().width(), canvas_->imageSize().height(),
                      canvas_->formatDescription().toStdString());
    return true;
}

bool ImageWindow::openRawFile(const QString &path, const io::RawImportOptions &opts,
                              const QString &title, QString *error) {
    if (!canvas_) {
        if (error) *error = QStringLiteral("图像画布未初始化");
        return false;
    }
    cancelRunningFilter();
    QString loadError;
    if (!canvas_->loadRawImage(path, opts, &loadError)) {
        setErrorStatus(loadError);
        if (error) *error = loadError;
        return false;
    }
    history_.clear();
    liveRecursiveFilter_.reset();
    updateScrollBars();
    if (AppSettings::instance().fitNewImageWindow()) {
        canvas_->fitToWindow();
    } else {
        canvas_->actualSize();
    }
    hasError_ = false;
    statusError_.clear();
    sourceKind_ = SourceKind::File;
    sourcePath_ = QFileInfo(path).absoluteFilePath();
    sampleIndex_ = -1;
    title_ = title.isEmpty() ? QFileInfo(path).completeBaseName() : title;
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateStatus();
    notifyTitleChanged();
    return true;
}

bool ImageWindow::openSample(int index, QString *error) {
    const QString directory =
        QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) +
        QStringLiteral("/samples");
    QString sampleError;
    const auto paths = demo::ensureSampleImages(directory, &sampleError);
    if (paths.isEmpty()) {
        setErrorStatus(sampleError);
        if (error) *error = sampleError;
        return false;
    }
    const int normalized = ((index % demo::kSampleCount) + demo::kSampleCount) %
                           demo::kSampleCount;
    if (!openFile(paths.at(normalized), demo::sampleTitle(normalized), error)) {
        return false;
    }
    sourceKind_ = SourceKind::Sample;
    sampleIndex_ = normalized;
    liveStreamMeta_.clear();
    updateStatus();
    return true;
}

void ImageWindow::updateLiveStreamFrame(int width, int height,
                                        const std::uint16_t *pixels,
                                        int validBits,
                                        const QString &streamTitle,
                                        const QString &streamMeta) {
    if (!canvas_ || !pixels) return;
    hasError_ = false;
    statusError_.clear();
    sourceKind_ = SourceKind::LiveStream;
    sourcePath_.clear();
    sampleIndex_ = -1;
    liveStreamMeta_ = streamMeta;
    const bool titleChanged = (!streamTitle.isEmpty() && title_ != streamTitle);
    if (!streamTitle.isEmpty()) title_ = streamTitle;

    const QSize prevSize = canvas_->imageSize();
    const bool wasEmpty = !canvas_->hasImage();
    if (liveRecursiveEnabled_) {
        cv::Mat rawMat(height, width, CV_16UC1,
                       const_cast<std::uint16_t *>(pixels));
        cv::Mat filtered = liveRecursiveFilter_.pushFrame(rawMat);
        if (!filtered.empty() && filtered.isContinuous() && filtered.depth() == CV_16U) {
            liveStreamMeta_ =
                streamMeta +
                QStringLiteral(" · 递归(%1帧)").arg(liveRecursiveFilter_.frameCount());
            canvas_->updateLiveMono16Frame(
                filtered.cols, filtered.rows,
                filtered.ptr<std::uint16_t>(0), validBits,
                QStringLiteral("Mono%1 Live·递归").arg(validBits));
        } else {
            canvas_->updateLiveMono16Frame(width, height, pixels, validBits,
                                           QStringLiteral("Mono%1 Live").arg(validBits));
        }
    } else {
        canvas_->updateLiveMono16Frame(width, height, pixels, validBits,
                                       QStringLiteral("Mono%1 Live").arg(validBits));
    }
    if (wasEmpty || canvas_->imageSize() != prevSize) {
        updateStatus();
        updateScrollBars();
    } else {
        // canvas_->updateLiveMono16Frame already emits onViewStateChanged -> updateStatus()
        // Only ensure status bar stays current without redundant scrollbar relayout.
        updateStatus();
    }
    if (titleChanged) notifyTitleChanged();
}

bool ImageWindow::restoreSource(const QJsonObject &source, QString *error) {
    const QString kind = source.value(QStringLiteral("kind")).toString();
    const QString title = source.value(QStringLiteral("title")).toString();
    const QString path = source.value(QStringLiteral("path")).toString();
    if (kind == QStringLiteral("sample")) {
        const int index = source.value(QStringLiteral("index")).toInt(0);
        QString loadError;
        if (openSample(index, &loadError)) return true;
        sourceKind_ = SourceKind::Sample;
        sampleIndex_ = index;
        title_ = title.isEmpty() ? demo::sampleTitle(index) : title;
        setErrorStatus(loadError);
        if (error) *error = loadError;
        return false;
    }
    if (kind == QStringLiteral("file")) {
        QString loadError;
        if (openFile(path, title, &loadError)) return true;
        sourceKind_ = SourceKind::File;
        sourcePath_ = path;
        title_ = title.isEmpty() ? QFileInfo(path).completeBaseName() : title;
        setErrorStatus(loadError);
        if (error) *error = loadError;
        return false;
    }
    const QString detail =
        QStringLiteral("布局中的图像来源无效（kind=%1）").arg(kind);
    setErrorStatus(detail);
    if (error) *error = detail;
    return false;
}

QJsonObject ImageWindow::sourceDescriptor() const {
    QJsonObject source;
    if (sourceKind_ == SourceKind::None || sourceKind_ == SourceKind::LiveStream) {
        return source;
    }
    source.insert(QStringLiteral("kind"),
                  sourceKind_ == SourceKind::Sample ? QStringLiteral("sample")
                                                    : QStringLiteral("file"));
    source.insert(QStringLiteral("path"), sourcePath_);
    source.insert(QStringLiteral("title"), title_);
    if (sourceKind_ == SourceKind::Sample) {
        source.insert(QStringLiteral("index"), sampleIndex_);
    }
    return source;
}

QJsonObject ImageWindow::viewStateJson() const {
    const auto state = canvas_ ? canvas_->viewState() : ImageCanvas::ViewState{};
    QJsonObject object;
    object.insert(QStringLiteral("zoom"), state.zoom);
    object.insert(QStringLiteral("panX"), state.panX);
    object.insert(QStringLiteral("panY"), state.panY);
    object.insert(QStringLiteral("center"), state.center);
    object.insert(QStringLiteral("width"), state.width);
    object.insert(QStringLiteral("gamma"), state.gamma);
    object.insert(QStringLiteral("invert"), state.invert);
    if (canvas_) {
        object.insert(QStringLiteral("pixelSpacingMm"), canvas_->pixelSpacingMm());
        const auto eo = canvas_->edgeDetectOptions();
        QJsonObject edgeJson;
        edgeJson.insert(QStringLiteral("enabled"), eo.enabled);
        edgeJson.insert(QStringLiteral("mode"), static_cast<int>(eo.mode));
        edgeJson.insert(QStringLiteral("bandWidthPx"), eo.bandWidthPx);
        edgeJson.insert(QStringLiteral("smoothSigma"), eo.smoothSigma);
        edgeJson.insert(QStringLiteral("gradientThresholdRatio"), eo.gradientThresholdRatio);
        edgeJson.insert(QStringLiteral("polarity"), static_cast<int>(eo.polarity));
        object.insert(QStringLiteral("edgeOptions"), edgeJson);
    }
    return object;
}

void ImageWindow::restoreViewState(const QJsonObject &state) {
    if (!canvas_) return;
    ImageCanvas::ViewState value = canvas_->viewState();
    value.zoom = state.value(QStringLiteral("zoom")).toDouble(value.zoom);
    value.panX = state.value(QStringLiteral("panX")).toDouble(value.panX);
    value.panY = state.value(QStringLiteral("panY")).toDouble(value.panY);
    value.center = state.value(QStringLiteral("center")).toDouble(value.center);
    value.width = state.value(QStringLiteral("width")).toDouble(value.width);
    value.gamma = state.value(QStringLiteral("gamma")).toDouble(value.gamma);
    value.invert = state.value(QStringLiteral("invert")).toBool(value.invert);
    canvas_->setViewState(value, false);
    if (state.contains(QStringLiteral("pixelSpacingMm"))) {
        canvas_->setPixelSpacingMmDirect(
            state.value(QStringLiteral("pixelSpacingMm")).toDouble(canvas_->pixelSpacingMm()));
    }
    if (state.value(QStringLiteral("edgeOptions")).isObject()) {
        const auto eoObj = state.value(QStringLiteral("edgeOptions")).toObject();
        auto eo = canvas_->edgeDetectOptions();
        eo.enabled = eoObj.value(QStringLiteral("enabled")).toBool(eo.enabled);
        eo.mode = static_cast<proc::EdgeDetectorMode>(
            eoObj.value(QStringLiteral("mode")).toInt(static_cast<int>(eo.mode)));
        eo.bandWidthPx = eoObj.value(QStringLiteral("bandWidthPx")).toInt(eo.bandWidthPx);
        eo.smoothSigma = eoObj.value(QStringLiteral("smoothSigma")).toDouble(eo.smoothSigma);
        eo.gradientThresholdRatio = eoObj.value(QStringLiteral("gradientThresholdRatio"))
                                        .toDouble(eo.gradientThresholdRatio);
        eo.polarity = static_cast<proc::EdgePolarity>(
            eoObj.value(QStringLiteral("polarity")).toInt(static_cast<int>(eo.polarity)));
        canvas_->setEdgeDetectOptionsDirect(eo);
    }
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(value.invert);
    }
    updateStatus();
    updateScrollBars();
}

QString ImageWindow::displayTitle() const {
    QString title = title_.isEmpty() ? QStringLiteral("未命名图像") : title_;
    if (hasError_) title += QStringLiteral("（图像不可用）");
    return title;
}

void ImageWindow::setDisplayTitle(const QString &title) {
    title_ = title;
    updateStatus();
    notifyTitleChanged();
}

QString ImageWindow::statusText() const {
    if (hasError_) return statusError_;
    if (!hasImage()) return QStringLiteral("未打开图像");
    const auto state = canvas_->viewState();
    const QString name =
        sourcePath_.isEmpty() ? title_ : fileDisplayName(sourcePath_);
    QString suffix;
    if (state.invert) suffix = QStringLiteral(" · 反相");
    return QStringLiteral("%1 · %2×%3 · %4 · 缩放 %5% · 窗位 %6 · 窗宽 %7 · γ %8%9")
        .arg(name)
        .arg(canvas_->imageSize().width())
        .arg(canvas_->imageSize().height())
        .arg(canvas_->formatDescription())
        .arg(state.zoom * 100.0, 0, 'f', 1)
        .arg(state.center, 0, 'g', 6)
        .arg(state.width, 0, 'g', 6)
        .arg(state.gamma, 0, 'g', 4)
        .arg(suffix);
}

void ImageWindow::openFileDialog() {
    QString startDirectory = AppSettings::instance().lastImageDirectory();
    if (!startDirectory.isEmpty() && !QFileInfo(startDirectory).isDir()) {
        startDirectory.clear();
    }
    // Use native Windows file dialog supporting multi-file selection
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, QStringLiteral("打开 CT / 图像（支持多选）"), startDirectory,
        io::openImageDialogFilter());
    if (paths.isEmpty()) return;

    const QString first = paths.first();
    QString error;
    bool opened = false;
    if (io::isRawBinaryPath(first)) {
        RawImportDialog dlg(first, this);
        if (dlg.exec() == QDialog::Accepted) {
            opened = openRawFile(first, dlg.options(), QString(), &error);
        } else {
            return;
        }
    } else {
        opened = openFile(first, QString(), &error);
    }
    if (opened) {
        AppSettings::instance().setLastImageDirectory(QFileInfo(first).absolutePath());
        AppSettings::instance().save();
    } else if (!error.isEmpty()) {
        ct::logging::warn("image", "打开图像失败 file={} error={}",
                          first.toStdString(), error.toStdString());
        NotificationManager::instance().notify(QStringLiteral("打开图像失败"), error);
    }
    if (paths.size() > 1 && onOpenAdditionalFiles) {
        onOpenAdditionalFiles(paths.mid(1));
    }
}

void ImageWindow::updateScrollBars() {
    if (!canvas_ || !verticalScroll_ || !horizontalScroll_) return;
    const bool visible = canvas_->hasImage();
    if (!visible) {
        verticalScroll_->setVisible(false);
        horizontalScroll_->setVisible(false);
        if (scrollCorner_) scrollCorner_->setVisible(false);
        return;
    }

    const auto state = canvas_->viewState();
    const QSize imageSize = canvas_->imageSize();
    const int viewportWidth = canvas_->width();
    const int viewportHeight = canvas_->height();
    const double scaledW = imageSize.width() * state.zoom;
    const double scaledH = imageSize.height() * state.zoom;
    const int maxPanX = scaledW > viewportWidth ? qRound(scaledW * 0.5) : 0;
    const int maxPanY = scaledH > viewportHeight ? qRound(scaledH * 0.5) : 0;
    const int rangeX = 2 * maxPanX;
    const int rangeY = 2 * maxPanY;

    const QSignalBlocker blockH(horizontalScroll_);
    const QSignalBlocker blockV(verticalScroll_);
    syncingScrollBars_ = true;
    horizontalScroll_->setRange(0, rangeX);
    horizontalScroll_->setPageStep(qMax(1, viewportWidth));
    horizontalScroll_->setSingleStep(qMax(24, viewportWidth / 20));
    verticalScroll_->setRange(0, rangeY);
    verticalScroll_->setPageStep(qMax(1, viewportHeight));
    verticalScroll_->setSingleStep(qMax(24, viewportHeight / 20));
    horizontalScroll_->setValue(qBound(0, qRound(maxPanX - state.panX), rangeX));
    verticalScroll_->setValue(qBound(0, qRound(maxPanY - state.panY), rangeY));
    horizontalScroll_->setVisible(rangeX > 0);
    verticalScroll_->setVisible(rangeY > 0);
    if (scrollCorner_) scrollCorner_->setVisible(rangeX > 0 && rangeY > 0);
    syncingScrollBars_ = false;
}

QString ImageWindow::suggestedSavePath() const {
    QString directory = AppSettings::instance().exportDirectory();
    if (!sourcePath_.isEmpty()) {
        if (directory.isEmpty()) directory = QFileInfo(sourcePath_).absolutePath();
    }
    if (directory.isEmpty()) directory = AppSettings::instance().lastImageDirectory();
    if (directory.isEmpty())
        directory = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (directory.isEmpty()) directory = QDir::homePath();
    QString base = sourcePath_.isEmpty() ? title_ : QFileInfo(sourcePath_).completeBaseName();
    if (base.isEmpty()) base = QStringLiteral("图像");
    QString suffix = AppSettings::instance().exportFormat();
    if (suffix == QStringLiteral("tiff")) suffix = QStringLiteral("tif");
    if (suffix == QStringLiteral("jpeg")) suffix = QStringLiteral("jpg");
    return QDir(directory).filePath(base + QStringLiteral("-导出.") + suffix);
}

void ImageWindow::applyDisplaySettings() {
    if (probeLabel_) probeLabel_->setVisible(AppSettings::instance().showPixelProbe());
    if (toolbar_) {
        const auto m = theme::metrics();
        toolbar_->setFixedHeight(m.imageToolbarHeight);
    }
    updateStatusPresentation();
}

void ImageWindow::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    updateStatusPresentation();
}

void ImageWindow::updateStatusPresentation() {
    if (!infoLabel_ || !probeLabel_) return;
    const int available = width();
    QString info = infoText_;
    if (hasImage() && available < 520)
        info = QStringLiteral("%1×%2")
                   .arg(canvas_->imageSize().width())
                   .arg(canvas_->imageSize().height());
    if (wlLabel_) {
        const bool showWl = hasImage() && available >= 480;
        if (wlLabel_->isVisible() != showWl) wlLabel_->setVisible(showWl);
    }
    const bool showInfo = available >= 260;
    if (infoLabel_->isVisible() != showInfo) infoLabel_->setVisible(showInfo);
    if (infoLabel_->text() != info) infoLabel_->setText(info);
    QString probe = probeText_.isEmpty() && hasImage()
                        ? QStringLiteral("像素 —") : probeText_;
    if (available < 420 && !probe.isEmpty())
        probe = probe.section(QStringLiteral(" · "), 0, 0).remove(QStringLiteral("像素 "));
    if (probeLabel_->text() != probe) probeLabel_->setText(probe);
    if (probeLabel_->toolTip() != probeText_) probeLabel_->setToolTip(probeText_);
}

bool ImageWindow::saveImageToPath(const QString &path, ImageSaveContent content,
                                  QString *error) {
    if (error) error->clear();
    if (!canvas_ || !canvas_->hasImage()) {
        if (error) *error = QStringLiteral("没有可保存的图像");
        return false;
    }
    if (path.isEmpty()) {
        if (error) *error = QStringLiteral("保存路径为空");
        return false;
    }

    const QFileInfo target(path);
    const QFileInfo source(sourcePath_);
    if (!sourcePath_.isEmpty() &&
        target.absoluteFilePath() == source.absoluteFilePath()) {
        if (error) *error = QStringLiteral("不能覆盖源文件");
        return false;
    }
    if (!sourcePath_.isEmpty() && target.exists() &&
        !source.canonicalFilePath().isEmpty() &&
        target.canonicalFilePath() == source.canonicalFilePath()) {
        if (error) *error = QStringLiteral("不能覆盖源文件");
        return false;
    }

    const QString suffix = target.suffix().toLower();
    if (suffix == QStringLiteral("ctimg")) {
        const QImage image = content == ImageSaveContent::SourcePixels
                                 ? canvas_->sourceImage()
                                 : canvas_->displayImage();
        io::SaveCtImgOptions opts;
        opts.validBits = (image.format() == QImage::Format_Grayscale16) ? 16 : 8;
        opts.pixelSpacingMm = canvas_->pixelSpacingMm();
        const auto vs = canvas_->viewState();
        opts.windowCenter = vs.center;
        opts.windowWidth = vs.width;
        opts.gamma = vs.gamma;
        opts.invert = vs.invert;
        if (!io::saveCtImgFile(path, image, opts, error)) return false;
        ct::logging::info("image", "保存自定义 CTIMG window={} path={}",
                          id_.toStdString(), path.toStdString());
        return true;
    }

    QString format;
    if (suffix == QStringLiteral("png")) format = QStringLiteral("png");
    else if (suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff"))
        format = QStringLiteral("tiff");
    else if (suffix == QStringLiteral("bmp")) format = QStringLiteral("bmp");
    else if (suffix == QStringLiteral("jpg") || suffix == QStringLiteral("jpeg"))
        format = QStringLiteral("jpeg");
    else {
        if (error) *error = QStringLiteral("不支持的图像扩展名：%1").arg(suffix);
        return false;
    }

    QImage image = content == ImageSaveContent::SourcePixels
                       ? canvas_->sourceImage()
                       : canvas_->displayImage();
    if (image.isNull()) {
        if (error) *error = QStringLiteral("图像数据为空");
        return false;
    }
    if (format == QStringLiteral("jpeg") || format == QStringLiteral("bmp")) {
        if (image.format() == QImage::Format_Grayscale16) {
            image = normalize16To8Bit(image);
            if (image.isNull()) {
                if (error) *error = QStringLiteral("图像转换失败");
                return false;
            }
        }
        if (image.format() == QImage::Format_Grayscale8 || image.hasAlphaChannel()) {
            image = image.convertToFormat(QImage::Format_RGB888);
        }
    }

    if (!QDir().mkpath(target.absolutePath())) {
        if (error) *error = QStringLiteral("无法创建目录：%1").arg(target.absolutePath());
        return false;
    }
    QImageWriter writer(path);
    writer.setFormat(format.toLatin1());
    if (!writer.write(image)) {
        if (error) *error = writer.errorString();
        return false;
    }
    ct::logging::info("image", "保存图像 window={} path={} content={}",
                      id_.toStdString(), path.toStdString(),
                      content == ImageSaveContent::SourcePixels ? "source" : "display");
    return true;
}

bool ImageWindow::saveImageAs(QString *error) {
    if (error) error->clear();
    if (!canvas_ || !canvas_->hasImage()) {
        if (error) *error = QStringLiteral("没有可保存的图像");
        return false;
    }
    ImageSaveDialog dialog(suggestedSavePath(), sourcePath_, this);
    while (dialog.exec() == QDialog::Accepted) {
        QString saveError;
        if (saveImageToPath(dialog.selectedPath(), dialog.contentMode(), &saveError)) {
            AppSettings::instance().setExportDirectory(
                QFileInfo(dialog.selectedPath()).absolutePath());
            AppSettings::instance().save();
            return true;
        }
        if (error) *error = saveError;
        QMessageBox::warning(this, QStringLiteral("保存图像"), saveError);
    }
    return false;
}

void ImageWindow::updateStatus() {
    if (!infoLabel_) return;
    const bool hasImg = hasImage();
    if (invert_ && invert_->isEnabled() != hasImg) invert_->setEnabled(hasImg);
    if (compareRawBtn_ && canvas_) {
        const bool hasProc = canvas_->hasProcessedImage();
        if (compareRawBtn_->isEnabled() != hasProc) compareRawBtn_->setEnabled(hasProc);
        const bool cmp = canvas_->isComparingRaw();
        if (compareRawBtn_->isChecked() != cmp) {
            const QSignalBlocker block(compareRawBtn_);
            compareRawBtn_->setChecked(cmp);
        }
    }
    infoText_ = hasImg
        ? QStringLiteral("%1 × %2 · %3%4")
              .arg(canvas_->imageSize().width())
              .arg(canvas_->imageSize().height())
              .arg(canvas_->formatDescription().section(QStringLiteral("（"), 0, 0).trimmed())
              .arg(liveStreamMeta_.isEmpty() ? QString()
                                             : QStringLiteral(" · ") + liveStreamMeta_)
        : (hasError_ ? statusError_ : QStringLiteral("未打开图像"));
    if (satLabel_ && canvas_) {
        const auto st = canvas_->frameStats();
        const bool saturated = hasImg && st.valid && st.saturatedRatio > 0.001;
        if (satLabel_->isVisible() != saturated) satLabel_->setVisible(saturated);
        if (saturated) {
            const QString txt = QStringLiteral("过饱和 %1%")
                                    .arg(st.saturatedRatio * 100.0, 0, 'f', 1);
            if (satLabel_->text() != txt) satLabel_->setText(txt);
        }
    }
    if (zoomLabel_) {
        if (zoomLabel_->isVisible() != hasImg) zoomLabel_->setVisible(hasImg);
        if (hasImg) {
            const QString txt = QStringLiteral("%1%")
                                    .arg(canvas_->viewState().zoom * 100.0, 0, 'f', 0);
            if (zoomLabel_->text() != txt) zoomLabel_->setText(txt);
        }
    }
    if (wlLabel_) {
        if (wlLabel_->isVisible() != hasImg) wlLabel_->setVisible(hasImg);
        if (hasImg) {
            const auto st = canvas_->viewState();
            const QString txt = QStringLiteral("W %1  /  L %2")
                                    .arg(st.width, 0, 'f', 0)
                                    .arg(st.center, 0, 'f', 0);
            if (wlLabel_->text() != txt) wlLabel_->setText(txt);
        }
    }
    updateStatusPresentation();
}

void ImageWindow::setErrorStatus(const QString &detail) {
    hasError_ = true;
    statusError_ = detail;
    if (canvas_) canvas_->clear();
    updateStatus();
    notifyTitleChanged();
}

void ImageWindow::notifyTitleChanged() {
    if (onTitleChanged) onTitleChanged();
}

} // namespace ct
