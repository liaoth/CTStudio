#include "ui/windows/ImageWindow.h"

#include "AppSettings.h"
#include "ui/theme/IconManager.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "ui/dialogs/RawImportDialog.h"
#include "ui/dialogs/UnsavedDocumentsDialog.h"
#include "TestImages.h"
#include "ui/theme/ThemeManager.h"
#include "io/CtImageCodec.h"
#include "processing/CvQtBridge.h"

#include <QAction>
#include <QColorDialog>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QImageWriter>
#include <QJsonValue>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QResizeEvent>
#include <QSaveFile>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSpinBox>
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
        if (metric == PM_ToolBarExtensionExtent) return 22;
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

bool isSameFilePath(const QString &a, const QString &b) {
    if (a.isEmpty() || b.isEmpty()) return false;
    const QFileInfo fa(a);
    const QFileInfo fb(b);
    if (fa.absoluteFilePath().compare(fb.absoluteFilePath(), Qt::CaseInsensitive) == 0) {
        return true;
    }
    if (fa.exists() && fb.exists()) {
        const QString ca = fa.canonicalFilePath();
        const QString cb = fb.canonicalFilePath();
        if (!ca.isEmpty() && ca.compare(cb, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return false;
}

bool writeAndVerifyLosslessWorkingFile(const QString &path,
                                       const imaging::ImageBuffer &workingBuf,
                                       double pixelSpacingMm,
                                       const ImageCanvas::ViewState &vs,
                                       const QString &originalSourcePath,
                                       QString *error) {
    if (error) error->clear();
    if (workingBuf.isNull()) {
        if (error) *error = QStringLiteral("没有可保存的工作图像数据");
        return false;
    }
    if (path.isEmpty()) {
        if (error) *error = QStringLiteral("保存路径为空");
        return false;
    }
    if (isSameFilePath(path, originalSourcePath)) {
        if (error) *error = QStringLiteral("禁止覆盖原始导入源文件，请另存为新文件");
        return false;
    }
    const QFileInfo target(path);
    const QString suffix = target.suffix().toLower();
    if (suffix != QStringLiteral("png") &&
        suffix != QStringLiteral("tif") && suffix != QStringLiteral("tiff")) {
        if (error) {
            *error = QStringLiteral("保存工作像素修改需使用无损格式（.tif / .png）");
        }
        return false;
    }
    if (!QDir().mkpath(target.absolutePath())) {
        if (error) *error = QStringLiteral("无法创建目录：%1").arg(target.absolutePath());
        return false;
    }

    const QImage image = workingBuf.toQImage();
    if (image.isNull()) {
        if (error) *error = QStringLiteral("工作图像数据转换失败");
        return false;
    }

    if (suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff")) {
        io::SaveLosslessTiffOptions opts;
        opts.validBits = (image.format() == QImage::Format_Grayscale16) ? workingBuf.validBits() : 8;
        opts.pixelSpacingMm = pixelSpacingMm;
        opts.windowCenter = vs.center;
        opts.windowWidth = vs.width;
        opts.gamma = vs.gamma;
        opts.invert = vs.invert;
        if (!io::saveLosslessTiffFile(path, image, opts, error)) return false;
    } else {
        QSaveFile outFile(path);
        if (!outFile.open(QIODevice::WriteOnly)) {
            if (error) *error = QStringLiteral("无法打开输出文件：%1").arg(outFile.errorString());
            return false;
        }
        QImageWriter writer(&outFile, QByteArrayLiteral("png"));
        if (!writer.write(image)) {
            outFile.cancelWriting();
            if (error) *error = writer.errorString();
            return false;
        }
        if (!outFile.commit()) {
            if (error) *error = QStringLiteral("原子提交文件失败：%1").arg(outFile.errorString());
            return false;
        }
    }

    // Mandatory read-back verification before marking document clean!
    io::LoadedCtImage verified;
    QString verifyErr;
    if (!io::loadCtImageFile(path, &verified, &verifyErr) || verified.image.isNull()) {
        if (error) {
            *error = QStringLiteral("保存后回读校验失败：%1")
                         .arg(verifyErr.isEmpty() ? QStringLiteral("文件不可读") : verifyErr);
        }
        return false;
    }
    if (verified.image.size() != image.size()) {
        if (error) *error = QStringLiteral("保存后回读校验失败：图像尺寸不匹配");
        return false;
    }
    const bool expect16 = (image.format() == QImage::Format_Grayscale16);
    const bool got16 = (verified.image.format() == QImage::Format_Grayscale16);
    if (expect16 && !got16) {
        if (error) *error = QStringLiteral("保存后回读校验失败：16-bit 位深丢失");
        return false;
    }
    return true;
}

ImageWindow::SourceKind toWindowSourceKind(imaging::DocumentSourceKind k) {
    switch (k) {
    case imaging::DocumentSourceKind::File: return ImageWindow::SourceKind::File;
    case imaging::DocumentSourceKind::Sample: return ImageWindow::SourceKind::Sample;
    case imaging::DocumentSourceKind::Memory: return ImageWindow::SourceKind::Memory;
    case imaging::DocumentSourceKind::LiveStream: return ImageWindow::SourceKind::LiveStream;
    case imaging::DocumentSourceKind::None:
    default: return ImageWindow::SourceKind::None;
    }
}

} // namespace

ImageWindow::ImageWindow(QString id, QWidget *parent)
    : QWidget(parent),
      id_(std::move(id)),
      document_(std::make_unique<imaging::ImageDocument>(id_)) {
    setObjectName(QStringLiteral("ImageWindow"));

    const auto &s = AppSettings::instance();
    document_->setPixelSpacingDirect(s.defaultPixelSpacingMm());
    proc::EdgeDetectOptions eo{};
    eo.enabled = s.edgeDetectEnabled();
    eo.mode = static_cast<proc::EdgeDetectorMode>(s.edgeDetectMode());
    eo.bandWidthPx = s.edgeDetectBandWidth();
    eo.smoothSigma = s.edgeDetectSmoothSigma();
    eo.gradientThresholdRatio = s.edgeDetectThresholdRatio();
    eo.polarity = static_cast<proc::EdgePolarity>(s.edgeDetectPolarity());
    document_->setEdgeDetectOptionsDirect(eo);

    document_->onHistoryChanged = [this]() {
        updateStatus();
        notifyTitleChanged();
        if (onHistoryChanged) onHistoryChanged();
    };

    buildUi();

    document_->onChanged = [this](bool pixelsChanged) {
        if (pixelsChanged) clearFilterPreview();
        if (canvas_ && !syncingScrollBars_) {
            canvas_->refreshPresentationFromDocument(pixelsChanged);
        }
        updateStatus();
        notifyTitleChanged();
    };
    document_->onMeasurementsChanged = [this]() {
        if (livePipeline_ && document_) {
            requiredLiveMetrologyVer_ = livePipeline_->updateMetrologySnapshot(
                document_->measurements(), document_->edgeDetectOptions(), document_->cnrReferenceId());
        }
        if (canvas_) {
            const auto selId = canvas_->selectedMeasurementId();
            if (selId != 0 && document_ && !document_->findMeasurementMutable(selId)) {
                canvas_->setSelectedMeasurementId(0);
            } else {
                canvas_->update();
                if (canvas_->onMeasurementsChanged) canvas_->onMeasurementsChanged();
            }
        }
    };
    document_->onMetrologyRecomputeNeeded = [this]() {
        scheduleAsyncMetrologyRecompute();
    };

    updateStatus();
}

ImageWindow::~ImageWindow() {
    activeJobId_ = 0;
    filterPreviewJob_.cancelToken.cancel();
    finishAllScopedTasks();
    stopLivePipelineAsync();
    if (document_) {
        imaging::ImageProcessingRuntime::instance().unregisterDocument(document_->instanceId());
    }
}

ImageWindow::ScopedTaskHandle ImageWindow::registerScopedTask(
    const QString &title, int initialPercent, std::function<void()> onCancel) {
    ScopedTaskHandle h;
    if (!onTaskBegin) {
        h.update = [](int, const QString &) {};
        h.finishOnce = []() {};
        return h;
    }
    const quint64 tid = onTaskBegin(title, initialPercent, std::move(onCancel));
    if (tid == 0) {
        h.update = [](int, const QString &) {};
        h.finishOnce = []() {};
        return h;
    }
    auto doneFlag = std::make_shared<std::atomic<bool>>(false);
    auto updateCb = onTaskUpdate;
    auto finishCb = onTaskFinish;
    QPointer<ImageWindow> selfGuard(this);

    h.id = tid;
    h.update = [doneFlag, updateCb, tid](int pct, const QString &detail) {
        if (doneFlag->load()) return;
        if (updateCb) updateCb(tid, pct, detail);
    };
    h.finishOnce = [doneFlag, finishCb, tid, selfGuard]() {
        if (doneFlag->exchange(true)) return;
        if (finishCb) finishCb(tid);
        if (selfGuard) {
            auto &vec = selfGuard->activeProgressTasks_;
            vec.erase(std::remove_if(vec.begin(), vec.end(),
                                     [tid](const ActiveProgressTask &t) { return t.taskId == tid; }),
                      vec.end());
        }
    };
    activeProgressTasks_.push_back({tid, h.finishOnce});
    return h;
}

void ImageWindow::finishAllScopedTasks() {
    auto pending = std::move(activeProgressTasks_);
    activeProgressTasks_.clear();
    for (auto &t : pending) {
        if (t.finishOnce) t.finishOnce();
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
    toolbar_->setMinimumWidth(0);
    toolbar_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    toolbar_->setFixedHeight(theme::metrics().imageToolbarHeight);
    connect(&theme::Events::instance(), &theme::Events::changed, this, [this](bool) {
        if (toolbar_) {
            toolbar_->setFixedHeight(theme::metrics().imageToolbarHeight);
            toolbar_->updateGeometry();
        }
        updateStatusPresentation();
    });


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
        QStringLiteral("浏览 / 平移与选择控制点（Esc）"), QStringLiteral("hand_draw"));
    panAction->setCheckable(true);
    panAction->setChecked(true);
    toolbarToolActions_.insert(static_cast<int>(ImageCanvas::ToolMode::Pan), panAction);
    connect(panAction, &QAction::triggered, this, [this]() {
        if (onToolModeRequested) {
            onToolModeRequested(ImageCanvas::ToolMode::Pan);
        } else if (canvas_) {
            canvas_->setToolMode(ImageCanvas::ToolMode::Pan);
        }
        if (canvas_) canvas_->setFocus(Qt::ShortcutFocusReason);
        syncToolbarToolButtons();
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
        QStringLiteral("适应窗口"), QStringLiteral("resize_image"));
    connect(fitAction, &QAction::triggered, this, [this]() {
        canvas_->fitToWindow();
        updateStatus();
    });

    auto *actualAction = addIconAction(QStringLiteral("1:1"),
        QStringLiteral("原始像素比例 (1:1)"), QStringLiteral("full_screen_maximize"));
    connect(actualAction, &QAction::triggered, this, [this]() {
        canvas_->actualSize();
        updateStatus();
    });

    toolbar_->addSeparator();
    auto *wlPanelAction = addIconAction(QStringLiteral("窗宽映射"),
        QStringLiteral("打开窗宽窗位与直方图映射面板"), QStringLiteral("data_histogram"));
    connect(wlPanelAction, &QAction::triggered, this, [this]() {
        if (onWindowLevelPanelRequested) onWindowLevelPanelRequested();
    });

    auto *autoWlAction = addIconAction(QStringLiteral("自动窗宽窗位"),
        QStringLiteral("按设置百分位自动拉伸窗宽窗位（避开坏点极值）"),
        QStringLiteral("wand"));
    connect(autoWlAction, &QAction::triggered, this, [this]() {
        if (canvas_) {
            const auto &s = AppSettings::instance();
            canvas_->autoWindowLevel(s.autoWlLowPercent() / 100.0, s.autoWlHighPercent() / 100.0);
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

    toolbar_->addSeparator();
    crosshairBtn_ = new QToolButton(toolbar_);
    crosshairBtn_->setObjectName(QStringLiteral("ImageCrosshairButton"));
    crosshairBtn_->setCheckable(true);
    crosshairBtn_->setPopupMode(QToolButton::MenuButtonPopup);
    crosshairBtn_->setToolTip(QStringLiteral("图像十字焦点（拖动交点或 Alt+单击定位，点下拉可配粗细/颜色/线型）"));
    IconManager::instance().bind(crosshairBtn_, QStringLiteral("my_location"), 20);
    populateCrosshairMenu(crosshairBtn_);
    toolbar_->addWidget(crosshairBtn_);
    connect(crosshairBtn_, &QToolButton::toggled, this, [this](bool on) {
        if (canvas_) canvas_->setCrosshairEnabled(on);
        syncCrosshairControls();
    });

    toolbar_->addSeparator();
    auto addToolModeBtn = [this, &addIconAction](ImageCanvas::ToolMode mode,
                                                 const QString &title,
                                                 const QString &tip,
                                                 const QString &iconName) {
        auto *act = addIconAction(title, tip, iconName);
        act->setCheckable(true);
        toolbarToolActions_.insert(static_cast<int>(mode), act);
        connect(act, &QAction::triggered, this, [this, mode]() {
            if (onToolModeRequested) {
                onToolModeRequested(mode);
            } else if (canvas_) {
                canvas_->setToolMode(mode);
            }
            if (canvas_) canvas_->setFocus(Qt::ShortcutFocusReason);
            syncToolbarToolButtons();
        });
    };
    addToolModeBtn(ImageCanvas::ToolMode::Line, QStringLiteral("直线测量"),
                   QStringLiteral("直线测距（支持亚像素自动寻边）"), QStringLiteral("ruler"));
    addToolModeBtn(ImageCanvas::ToolMode::Profile, QStringLiteral("灰度剖面"),
                   QStringLiteral("绘制灰度剖面线并查看剖面曲线"), QStringLiteral("data_line"));
    addToolModeBtn(ImageCanvas::ToolMode::Angle, QStringLiteral("角度测量"),
                   QStringLiteral("三点角度测量"), QStringLiteral("triangle"));
    addToolModeBtn(ImageCanvas::ToolMode::Circle, QStringLiteral("圆形测量"),
                   QStringLiteral("圆心-半径圆形测量"), QStringLiteral("circle"));
    addToolModeBtn(ImageCanvas::ToolMode::Ellipse, QStringLiteral("椭圆测量"),
                   QStringLiteral("椭圆区域测量（按住 Shift 绘制正圆）"), QStringLiteral("oval"));
    addToolModeBtn(ImageCanvas::ToolMode::Rectangle, QStringLiteral("矩形测量"),
                   QStringLiteral("矩形区域测量与灰度统计"), QStringLiteral("rectangle_landscape"));
    addToolModeBtn(ImageCanvas::ToolMode::Polygon, QStringLiteral("多边形测量"),
                   QStringLiteral("多边形区域测量（双击或回车闭合）"), QStringLiteral("pentagon"));

    auto *spacer = new QWidget(toolbar_);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    toolbar_->addWidget(spacer);

    auto *focusAction = addIconAction(QStringLiteral("专注图像"),
        QStringLiteral("专注当前图像／恢复分屏（也可双击标签）"),
        QStringLiteral("arrow_maximize"));
    connect(focusAction, &QAction::triggered, this, [this]() {
        if (onFocusRequested) onFocusRequested();
    });

    if (auto *extBtn = toolbar_->findChild<QToolButton *>(QStringLiteral("qt_toolbar_ext_button"))) {
        extBtn->setToolTip(QStringLiteral("展开更多工具"));
        IconManager::instance().bind(extBtn, QStringLiteral("chevron_double_right"), 16);
    }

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
    canvas_->bindDocument(document_.get());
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

    // Inline manual X/Y controls when crosshair focus is enabled
    crosshairBar_ = new QWidget(statusBar);
    auto *chLay = new QHBoxLayout(crosshairBar_);
    chLay->setContentsMargins(2, 0, 2, 0);
    chLay->setSpacing(4);
    auto *xLbl = new QLabel(QStringLiteral("十字 X"), crosshairBar_);
    xLbl->setObjectName(QStringLiteral("ImageInfo"));
    crosshairXSpin_ = new QSpinBox(crosshairBar_);
    crosshairXSpin_->setObjectName(QStringLiteral("ImageCrosshairSpin"));
    crosshairXSpin_->setRange(0, 32768);
    auto *yLbl = new QLabel(QStringLiteral("Y"), crosshairBar_);
    yLbl->setObjectName(QStringLiteral("ImageInfo"));
    crosshairYSpin_ = new QSpinBox(crosshairBar_);
    crosshairYSpin_->setObjectName(QStringLiteral("ImageCrosshairSpin"));
    crosshairYSpin_->setRange(0, 32768);
    auto *centerBtn = new QToolButton(crosshairBar_);
    centerBtn->setObjectName(QStringLiteral("ImageCrosshairCenterBtn"));
    centerBtn->setText(QStringLiteral("居中"));
    centerBtn->setToolTip(QStringLiteral("将十字焦点重置到图像中心"));
    chLay->addWidget(xLbl);
    chLay->addWidget(crosshairXSpin_);
    chLay->addWidget(yLbl);
    chLay->addWidget(crosshairYSpin_);
    chLay->addWidget(centerBtn);
    crosshairBar_->setVisible(false);
    statusLayout->addWidget(crosshairBar_);

    statusLayout->addStretch(1);
    statusLayout->addWidget(probeLabel_);
    layout->addWidget(statusBar);

    connect(crosshairXSpin_, &QSpinBox::valueChanged, this, [this](int x) {
        if (!canvas_ || !canvas_->hasImage()) return;
        const auto pos = canvas_->crosshairConfig().position;
        canvas_->setCrosshairPosition(QPointF(static_cast<double>(x), pos.y()));
    });
    connect(crosshairYSpin_, &QSpinBox::valueChanged, this, [this](int y) {
        if (!canvas_ || !canvas_->hasImage()) return;
        const auto pos = canvas_->crosshairConfig().position;
        canvas_->setCrosshairPosition(QPointF(pos.x(), static_cast<double>(y)));
    });
    connect(centerBtn, &QToolButton::clicked, this, [this]() {
        if (canvas_) canvas_->centerCrosshair();
    });
    canvas_->onCrosshairChanged = [this]() { syncCrosshairControls(); };
    canvas_->onToolModeChanged = [this](ImageCanvas::ToolMode) { syncToolbarToolButtons(); };
    syncCrosshairControls();

    canvas_->onViewStateChanged = [this]() {
        notifyLiveDisplayMappingChanged(/*userChangedWindow=*/true);
        updateStatus();
        updateScrollBars();
        if (onViewChanged) onViewChanged();
    };
    canvas_->onDisplayMappingRequested = [this](const ImageCanvas::ViewState &vs) {
        notifyLiveDisplayMappingChanged(/*userChangedWindow=*/true);
        scheduleAsyncDisplayMapping(vs, false);
    };
    canvas_->onPresentationPreparationRequested = [this](bool computeStats) {
        if (canvas_) {
            scheduleAsyncDisplayMapping(canvas_->viewState(), computeStats);
        }
    };
    canvas_->onInteractiveMetrologyUpdated = [this]() {
        scheduleAsyncMetrologyRecompute();
    };
    canvas_->onViewportChanged = [this]() { updateScrollBars(); };
    canvas_->onProbe = [this](const QString &text) {
        probeText_ = text;
        updateStatusPresentation();
    };
    // Wire per-document Undo/Redo hooks for all measurement interactions!
    canvas_->onMeasurementCommitted = [this](proc::MeasurementItem item) {
        if (document_) document_->addMeasurementUndoable(std::move(item));
    };
    canvas_->onMeasurementModified = [this](proc::MeasurementItem before,
                                            proc::MeasurementItem after) {
        if (document_) document_->recordMeasurementModifiedUndoable(std::move(before), std::move(after));
    };
    canvas_->onMeasurementDeleteRequested = [this](std::uint64_t id) {
        deleteMeasurementUndoable(id);
    };
    updateScrollBars();
}

// ============================================================================
// Per-Document Undo / Redo & Non-Destructive Processing
// ============================================================================

bool ImageWindow::isDirty() const noexcept {
    return document_ && document_->isDirty();
}

bool ImageWindow::isLiveStream() const noexcept {
    return document_ && document_->isLiveStream();
}

QString ImageWindow::sourcePath() const {
    return document_ ? document_->effectiveFilePath() : QString();
}

QString ImageWindow::originalSourcePath() const {
    return document_ ? document_->originalSourcePath() : QString();
}

QString ImageWindow::workingOutputPath() const {
    return document_ ? document_->workingOutputPath() : QString();
}

ImageWindow::SourceKind ImageWindow::sourceKind() const {
    return document_ ? toWindowSourceKind(document_->sourceKind()) : SourceKind::None;
}

int ImageWindow::sampleIndex() const {
    return document_ ? document_->sampleIndex() : -1;
}

ImageHistoryStack &ImageWindow::history() {
    return document_->history();
}

std::uint64_t ImageWindow::documentInstanceId() const noexcept {
    return document_ ? document_->instanceId() : 0;
}

std::uint64_t ImageWindow::contentVersion() const noexcept {
    return document_ ? document_->contentVersion() : 0;
}

bool ImageWindow::undo() {
    if (!document_) return false;
    const std::uint64_t beforeVer = document_->contentVersion();
    const bool ok = document_->undo();
    if (ok && document_->contentVersion() != beforeVer) {
        cancelRunningFilter();
    }
    return ok;
}

bool ImageWindow::redo() {
    if (!document_) return false;
    const std::uint64_t beforeVer = document_->contentVersion();
    const bool ok = document_->redo();
    if (ok && document_->contentVersion() != beforeVer) {
        cancelRunningFilter();
    }
    return ok;
}

bool ImageWindow::canUndo() const { return document_ && document_->canUndo(); }
bool ImageWindow::canRedo() const { return document_ && document_->canRedo(); }
QString ImageWindow::undoText() const { return document_ ? document_->undoText() : QString(); }
QString ImageWindow::redoText() const { return document_ ? document_->redoText() : QString(); }

bool ImageWindow::isFilterRunning() const {
    return document_ && imaging::ImageProcessingRuntime::instance().isDocumentBusy(document_->instanceId());
}

void ImageWindow::cancelRunningFilter() {
    activeJobId_ = 0;
    if (document_) {
        imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(document_->instanceId());
    }
}

ImageWindow *ImageWindow::resolveOfflineMutationTarget() {
    if (!isLiveStream()) return this;
    if (onFreezeLiveSnapshotRequested) {
        return onFreezeLiveSnapshotRequested(this);
    }
    return nullptr;
}

void ImageWindow::commitFilterResultUndoable(const proc::FilterExecutionResult &res, int validBits) {
    if (!document_ || !res.ok) return;
    imaging::ImageBuffer outBuf;
    if (!res.outputMat.empty()) {
        outBuf = imaging::ImageBuffer::fromCvMatCopy(
            res.outputMat, validBits, imaging::IntensitySemantics::NormalizedLinear);
    } else if (!res.outputImage.isNull()) {
        outBuf = imaging::ImageBuffer::fromQImage(
            res.outputImage, validBits, imaging::IntensitySemantics::NormalizedLinear);
    }
    if (outBuf.isNull()) return;
    document_->commitWorkingBufferUndoable(std::move(outBuf), res.algorithmName, res.summary, true);
}

void ImageWindow::clearFilterPreview() {
    if (!filterPreviewJob_.valid() && (!canvas_ || !canvas_->hasFilterPreview())) return;
    ++filterPreviewGeneration_;
    filterPreviewJob_.cancelToken.cancel();
    if (filterPreviewJob_.valid() && document_) {
        imaging::ImageProcessingRuntime::instance().cancelCoalescedKey(
            QStringLiteral("filter-preview:%1").arg(document_->instanceId()));
    }
    filterPreviewJob_ = {};
    if (canvas_) canvas_->setFilterPreviewBuffer({});
}

bool ImageWindow::requestFilterPreview(
    const QString &algorithmId, const proc::FilterParameterMap &params,
    bool applyOnRaw,
    std::function<void(const proc::FilterExecutionResult &)> onFinished) {
    clearFilterPreview();
    if (!document_ || !document_->hasImage() || isLiveStream()) return false;
    const auto algo = proc::ImageFilterRegistry::instance().find(algorithmId);
    if (!algo || algo->isTemporalMultiFrame()) return false;
    const auto input = applyOnRaw ? document_->rawBuffer() : document_->workingBuffer();
    if (input.isNull()) return false;
    const auto generation = filterPreviewGeneration_;
    const auto version = document_->contentVersion();
    const auto epoch = document_->sourceEpoch();
    const int validBits = input.validBits();
    QPointer<ImageWindow> guard(this);
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::InteractiveAnalysis;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputContentVersion = version;
    sub.coalesceKey = QStringLiteral("filter-preview:%1").arg(document_->instanceId());
    sub.inputBuffer = input;
    sub.receiver = this;
    sub.work = [algo, input, params](const imaging::JobExecutionContext &ctx,
                                    imaging::JobOutcome &out) {
        if (ctx.isCanceled()) { out.canceled = true; return; }
        // Unverified algorithms receive their own copy, just like formal filters.
        const cv::Mat src = algo->isInputReadOnly() ? input.readOnlyMatView() : input.cloneToCvMat();
        auto result = std::make_shared<proc::FilterExecutionResult>(
            algo->execute(src, params, ctx.toFilterContext(true)));
        out.ok = result->ok && !result->canceled && !ctx.isCanceled();
        out.canceled = result->canceled || ctx.isCanceled();
        out.errorMessage = result->errorMessage;
        out.payload = std::move(result);
    };
    sub.onCompleted = [guard, generation, version, epoch, validBits,
                       onFinished = std::move(onFinished)](const imaging::JobOutcome &out) {
        if (!guard || generation != guard->filterPreviewGeneration_ ||
            guard->document_->contentVersion() != version ||
            guard->document_->sourceEpoch() != epoch || guard->isLiveStream()) return;
        guard->filterPreviewJob_ = {};
        proc::FilterExecutionResult result;
        if (out.payload) result = *std::static_pointer_cast<proc::FilterExecutionResult>(out.payload);
        result.ok = out.ok && !out.canceled && result.ok;
        result.canceled = out.canceled;
        if (result.errorMessage.isEmpty()) result.errorMessage = out.errorMessage;
        if (result.ok) {
            auto buffer = !result.outputMat.empty()
                ? imaging::ImageBuffer::fromCvMatCopy(result.outputMat, validBits,
                                                     imaging::IntensitySemantics::NormalizedLinear)
                : imaging::ImageBuffer::fromQImage(result.outputImage, validBits,
                                                  imaging::IntensitySemantics::NormalizedLinear);
            if (buffer.isNull()) result.ok = false;
            else guard->canvas_->setFilterPreviewBuffer(std::move(buffer));
        }
        if (onFinished) onFinished(result);
    };
    filterPreviewJob_ = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    return filterPreviewJob_.valid();
}

bool ImageWindow::applyFilterAsync(
    const QString &algorithmId,
    const proc::FilterParameterMap &params,
    bool applyOnRaw,
    std::function<void(int)> onProgress,
    std::function<void(const proc::FilterExecutionResult &)> onFinished) {
    if (!document_ || !document_->hasImage()) return false;
    if (isLiveStream()) {
        ImageWindow *target = resolveOfflineMutationTarget();
        if (!target || target == this) return false;
        return target->applyFilterAsync(algorithmId, params, applyOnRaw,
                                        std::move(onProgress), std::move(onFinished));
    }
    auto algo = proc::ImageFilterRegistry::instance().find(algorithmId);
    if (!algo) return false;

    const auto inputBuf = applyOnRaw ? document_->rawBuffer() : document_->workingBuffer();
    if (inputBuf.isNull()) return false;

    const std::uint64_t expectedVer = document_->contentVersion();
    const int validBits = inputBuf.validBits();
    QPointer<ImageWindow> selfGuard(this);
    auto handleBox = std::make_shared<imaging::JobHandle>();
    const auto scoped = registerScopedTask(
        algo->displayName(), 5,
        [handleBox, selfGuard]() {
            if (handleBox->valid()) {
                handleBox->cancelToken.cancel();
                if (handleBox->documentInstanceId != 0) {
                    imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(
                        handleBox->documentInstanceId);
                }
            }
            if (selfGuard) {
                selfGuard->cancelRunningFilter();
            }
        });

    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputContentVersion = expectedVer;
    sub.inputBuffer = inputBuf;
    sub.receiver = this;
    sub.onProgress = [scopedUpdate = scoped.update, onProgress = std::move(onProgress)](int pct) {
        if (scopedUpdate) scopedUpdate(pct, QString());
        if (onProgress) onProgress(pct);
    };
    sub.work = [algo, inputBuf, params](const imaging::JobExecutionContext &ctx,
                                        imaging::JobOutcome &out) {
        imaging::ScratchBufferPool::Lease scratchLease;
        cv::Mat srcMat;
        if (algo->isInputReadOnly()) {
            srcMat = inputBuf.readOnlyMatView();
        } else {
            scratchLease = imaging::ScratchBufferPool::instance().acquire(
                inputBuf.height(), inputBuf.width(), inputBuf.cvType());
            if (!scratchLease.mat().empty()) {
                inputBuf.readOnlyMatView().copyTo(scratchLease.mat());
                srcMat = scratchLease.mat();
            } else {
                srcMat = inputBuf.cloneToCvMat();
            }
        }
        const auto fctx = ctx.toFilterContext(/*skipQImageCopy=*/true);
        auto res = std::make_shared<proc::FilterExecutionResult>(algo->execute(srcMat, params, fctx));
        if (ctx.isCanceled() || res->canceled) {
            res->ok = false;
            res->canceled = true;
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = res->errorMessage.isEmpty() ? QStringLiteral("操作已取消") : res->errorMessage;
            return;
        }
        out.ok = res->ok;
        out.errorMessage = res->errorMessage;
        out.payload = std::move(res);
    };
    sub.onCompleted = [selfGuard, algorithmId, expectedVer, validBits,
                       finishOnce = scoped.finishOnce,
                       onFinished = std::move(onFinished)](const imaging::JobOutcome &out) {
        if (finishOnce) finishOnce();
        if (!selfGuard || !selfGuard->document_) return;
        const bool isCurrent = (selfGuard->activeJobId_ == out.jobId);
        if (isCurrent) selfGuard->activeJobId_ = 0;

        proc::FilterExecutionResult finalRes;
        if (out.payload) {
            finalRes = *std::static_pointer_cast<proc::FilterExecutionResult>(out.payload);
        } else {
            finalRes.algorithmId = algorithmId;
            finalRes.ok = false;
            finalRes.canceled = out.canceled;
            finalRes.errorMessage = out.errorMessage;
        }

        const bool validCommit = out.ok && !out.canceled && isCurrent &&
                                 selfGuard->document_->contentVersion() == expectedVer &&
                                 finalRes.ok && !finalRes.canceled;
        if (validCommit) {
            selfGuard->commitFilterResultUndoable(finalRes, validBits);
        } else {
            finalRes.ok = false;
            if (out.canceled || !isCurrent || selfGuard->document_->contentVersion() != expectedVer) {
                finalRes.canceled = true;
                if (finalRes.errorMessage.isEmpty()) {
                    finalRes.errorMessage = QStringLiteral("操作已取消或图像内容已变更");
                }
            }
        }
        if (onFinished) onFinished(finalRes);
    };

    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    *handleBox = handle;
    if (!handle.valid()) {
        if (scoped.finishOnce) scoped.finishOnce();
        return false;
    }
    activeJobId_ = handle.jobId;
    return true;
}

bool ImageWindow::applyMultiFrameRecursiveStackAsync(
    std::vector<cv::Mat> frames,
    const proc::TemporalRecursiveFilter::Options &opts,
    std::function<void(int)> onProgress,
    std::function<void(const proc::FilterExecutionResult &)> onFinished) {
    if (!document_ || frames.empty()) return false;
    if (isLiveStream()) {
        ImageWindow *target = resolveOfflineMutationTarget();
        if (!target || target == this) return false;
        return target->applyMultiFrameRecursiveStackAsync(std::move(frames), opts,
                                                          std::move(onProgress), std::move(onFinished));
    }

    const std::uint64_t expectedVer = document_->contentVersion();
    const int validBits = document_->hasImage() ? document_->validBits() : 16;
    QPointer<ImageWindow> selfGuard(this);
    auto handleBox = std::make_shared<imaging::JobHandle>();
    const auto scoped = registerScopedTask(
        QStringLiteral("多帧递归滤波"), 5,
        [handleBox, selfGuard]() {
            if (handleBox->valid()) {
                handleBox->cancelToken.cancel();
                if (handleBox->documentInstanceId != 0) {
                    imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(
                        handleBox->documentInstanceId);
                }
            }
            if (selfGuard) {
                selfGuard->cancelRunningFilter();
            }
        });

    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputContentVersion = expectedVer;
    sub.receiver = this;
    sub.onProgress = [scopedUpdate = scoped.update, onProgress = std::move(onProgress)](int pct) {
        if (scopedUpdate) scopedUpdate(pct, QString());
        if (onProgress) onProgress(pct);
    };
    sub.work = [frames = std::move(frames), opts](const imaging::JobExecutionContext &ctx,
                                                  imaging::JobOutcome &out) {
        const auto fctx = ctx.toFilterContext(/*skipQImageCopy=*/true);
        auto res = std::make_shared<proc::FilterExecutionResult>(
            proc::TemporalRecursiveFilter::processStack(frames, opts, fctx));
        if (ctx.isCanceled() || res->canceled) {
            res->ok = false;
            res->canceled = true;
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = res->errorMessage.isEmpty() ? QStringLiteral("操作已取消") : res->errorMessage;
            return;
        }
        out.ok = res->ok;
        out.errorMessage = res->errorMessage;
        out.payload = std::move(res);
    };
    sub.onCompleted = [selfGuard, expectedVer, validBits,
                       finishOnce = scoped.finishOnce,
                       onFinished = std::move(onFinished)](const imaging::JobOutcome &out) {
        if (finishOnce) finishOnce();
        if (!selfGuard || !selfGuard->document_) return;
        const bool isCurrent = (selfGuard->activeJobId_ == out.jobId);
        if (isCurrent) selfGuard->activeJobId_ = 0;

        proc::FilterExecutionResult finalRes;
        if (out.payload) {
            finalRes = *std::static_pointer_cast<proc::FilterExecutionResult>(out.payload);
        } else {
            finalRes.ok = false;
            finalRes.canceled = out.canceled;
            finalRes.errorMessage = out.errorMessage;
        }

        const bool validCommit = out.ok && !out.canceled && isCurrent &&
                                 selfGuard->document_->contentVersion() == expectedVer &&
                                 finalRes.ok && !finalRes.canceled;
        if (validCommit) {
            if (!selfGuard->hasImage()) {
                auto buf = !finalRes.outputMat.empty()
                               ? imaging::ImageBuffer::fromCvMatCopy(finalRes.outputMat, validBits)
                               : imaging::ImageBuffer::fromQImage(finalRes.outputImage, validBits);
                selfGuard->openInMemoryBuffer(std::move(buf), QStringLiteral("多帧递归结果"));
            } else {
                selfGuard->commitFilterResultUndoable(finalRes, validBits);
            }
        } else {
            finalRes.ok = false;
            if (out.canceled || !isCurrent || selfGuard->document_->contentVersion() != expectedVer) {
                finalRes.canceled = true;
            }
        }
        if (onFinished) onFinished(finalRes);
    };

    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    *handleBox = handle;
    if (!handle.valid()) {
        if (scoped.finishOnce) scoped.finishOnce();
        return false;
    }
    activeJobId_ = handle.jobId;
    return true;
}

bool ImageWindow::applyCustomTaskAsync(
    std::function<proc::FilterExecutionResult(const cv::Mat &, const proc::FilterExecutionContext &)> task,
    bool applyOnRaw,
    std::function<void(int)> onProgress,
    std::function<void(const proc::FilterExecutionResult &)> onFinished,
    const QString &taskTitle) {
    if (!document_ || !document_->hasImage() || !task) return false;
    if (isLiveStream()) {
        ImageWindow *target = resolveOfflineMutationTarget();
        if (!target || target == this) return false;
        return target->applyCustomTaskAsync(std::move(task), applyOnRaw,
                                            std::move(onProgress), std::move(onFinished),
                                            taskTitle);
    }

    const auto inputBuf = applyOnRaw ? document_->rawBuffer() : document_->workingBuffer();
    if (inputBuf.isNull()) return false;

    const std::uint64_t expectedVer = document_->contentVersion();
    const int validBits = inputBuf.validBits();
    QPointer<ImageWindow> selfGuard(this);
    auto handleBox = std::make_shared<imaging::JobHandle>();
    const auto scoped = registerScopedTask(
        taskTitle.isEmpty() ? QStringLiteral("图像处理") : taskTitle, 5,
        [handleBox, selfGuard]() {
            if (handleBox->valid()) {
                handleBox->cancelToken.cancel();
                if (handleBox->documentInstanceId != 0) {
                    imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(
                        handleBox->documentInstanceId);
                }
            }
            if (selfGuard) {
                selfGuard->cancelRunningFilter();
            }
        });

    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputContentVersion = expectedVer;
    sub.inputBuffer = inputBuf;
    sub.receiver = this;
    sub.onProgress = [scopedUpdate = scoped.update, onProgress = std::move(onProgress)](int pct) {
        if (scopedUpdate) scopedUpdate(pct, QString());
        if (onProgress) onProgress(pct);
    };
    sub.work = [task = std::move(task), inputBuf](const imaging::JobExecutionContext &ctx,
                                                  imaging::JobOutcome &out) {
        // Unaudited custom tasks receive an isolated pooled scratch copy on boundary
        imaging::ScratchBufferPool::Lease scratchLease =
            imaging::ScratchBufferPool::instance().acquire(
                inputBuf.height(), inputBuf.width(), inputBuf.cvType());
        cv::Mat srcMat;
        if (!scratchLease.mat().empty()) {
            inputBuf.readOnlyMatView().copyTo(scratchLease.mat());
            srcMat = scratchLease.mat();
        } else {
            srcMat = inputBuf.cloneToCvMat();
        }
        const auto fctx = ctx.toFilterContext(/*skipQImageCopy=*/true);
        auto res = std::make_shared<proc::FilterExecutionResult>(task(srcMat, fctx));
        if (ctx.isCanceled() || res->canceled) {
            res->ok = false;
            res->canceled = true;
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = res->errorMessage.isEmpty() ? QStringLiteral("操作已取消") : res->errorMessage;
            return;
        }
        out.ok = res->ok;
        out.errorMessage = res->errorMessage;
        out.payload = std::move(res);
    };
    sub.onCompleted = [selfGuard, expectedVer, validBits,
                       finishOnce = scoped.finishOnce,
                       onFinished = std::move(onFinished)](const imaging::JobOutcome &out) {
        if (finishOnce) finishOnce();
        if (!selfGuard || !selfGuard->document_) return;
        const bool isCurrent = (selfGuard->activeJobId_ == out.jobId);
        if (isCurrent) selfGuard->activeJobId_ = 0;

        proc::FilterExecutionResult finalRes;
        if (out.payload) {
            finalRes = *std::static_pointer_cast<proc::FilterExecutionResult>(out.payload);
        } else {
            finalRes.ok = false;
            finalRes.canceled = out.canceled;
            finalRes.errorMessage = out.errorMessage;
        }

        const bool validCommit = out.ok && !out.canceled && isCurrent &&
                                 selfGuard->document_->contentVersion() == expectedVer &&
                                 finalRes.ok && !finalRes.canceled;
        if (validCommit) {
            selfGuard->commitFilterResultUndoable(finalRes, validBits);
        } else {
            finalRes.ok = false;
            if (out.canceled || !isCurrent || selfGuard->document_->contentVersion() != expectedVer) {
                finalRes.canceled = true;
                if (finalRes.errorMessage.isEmpty()) {
                    finalRes.errorMessage = QStringLiteral("操作已取消或图像内容已变更");
                }
            }
        }
        if (onFinished) onFinished(finalRes);
    };

    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    *handleBox = handle;
    if (!handle.valid()) {
        if (scoped.finishOnce) scoped.finishOnce();
        return false;
    }
    activeJobId_ = handle.jobId;
    return true;
}

bool ImageWindow::applyRecipeAsync(
    const proc::ProcessingRecipePreset &recipe,
    bool applyOnRaw,
    std::function<void(int)> onProgress,
    std::function<void(const proc::RecipeExecutionResult &)> onFinished) {
    if (!document_ || !document_->hasImage()) return false;
    if (isLiveStream()) {
        ImageWindow *target = resolveOfflineMutationTarget();
        if (!target || target == this) return false;
        return target->applyRecipeAsync(recipe, applyOnRaw,
                                        std::move(onProgress), std::move(onFinished));
    }

    const auto inputBuf = applyOnRaw ? document_->rawBuffer() : document_->workingBuffer();
    if (inputBuf.isNull()) return false;

    const std::uint64_t expectedVer = document_->contentVersion();
    const int validBits = inputBuf.validBits();
    QPointer<ImageWindow> selfGuard(this);
    auto handleBox = std::make_shared<imaging::JobHandle>();
    const auto scoped = registerScopedTask(
        QStringLiteral("配方：%1").arg(recipe.name), 5,
        [handleBox, selfGuard]() {
            if (handleBox->valid()) {
                handleBox->cancelToken.cancel();
                if (handleBox->documentInstanceId != 0) {
                    imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(
                        handleBox->documentInstanceId);
                }
            }
            if (selfGuard) {
                selfGuard->cancelRunningFilter();
            }
        });

    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputContentVersion = expectedVer;
    sub.inputBuffer = inputBuf;
    sub.receiver = this;
    sub.onProgress = [scopedUpdate = scoped.update, onProgress = std::move(onProgress)](int pct) {
        if (scopedUpdate) scopedUpdate(pct, QString());
        if (onProgress) onProgress(pct);
    };
    sub.work = [recipe, inputBuf](const imaging::JobExecutionContext &ctx,
                                  imaging::JobOutcome &out) {
        // executeRecipe handles read-only vs copy-boundary isolation per step
        const cv::Mat srcMat = inputBuf.readOnlyMatView();
        const auto fctx = ctx.toFilterContext(/*skipQImageCopy=*/true);
        auto res = std::make_shared<proc::RecipeExecutionResult>(
            proc::ProcessingPresetStore::executeRecipe(srcMat, recipe, fctx));
        if (ctx.isCanceled() || res->canceled) {
            res->ok = false;
            res->canceled = true;
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = res->errorMessage.isEmpty() ? QStringLiteral("操作已取消") : res->errorMessage;
            return;
        }
        out.ok = res->ok;
        out.errorMessage = res->errorMessage;
        out.payload = std::move(res);
    };
    sub.onCompleted = [selfGuard, recipeName = recipe.name, expectedVer, validBits,
                       finishOnce = scoped.finishOnce,
                       onFinished = std::move(onFinished)](const imaging::JobOutcome &out) {
        if (finishOnce) finishOnce();
        if (!selfGuard || !selfGuard->document_) return;
        const bool isCurrent = (selfGuard->activeJobId_ == out.jobId);
        if (isCurrent) selfGuard->activeJobId_ = 0;

        proc::RecipeExecutionResult finalRes;
        if (out.payload) {
            finalRes = *std::static_pointer_cast<proc::RecipeExecutionResult>(out.payload);
        } else {
            finalRes.recipeName = recipeName;
            finalRes.ok = false;
            finalRes.canceled = out.canceled;
            finalRes.errorMessage = out.errorMessage;
        }

        const bool validCommit = out.ok && !out.canceled && isCurrent &&
                                 selfGuard->document_->contentVersion() == expectedVer &&
                                 finalRes.ok && !finalRes.canceled;
        if (validCommit) {
            if (finalRes.stepsExecuted > 0) {
                imaging::ImageBuffer outBuf;
                if (!finalRes.outputMat.empty()) {
                    outBuf = imaging::ImageBuffer::fromCvMatCopy(
                        finalRes.outputMat, validBits, imaging::IntensitySemantics::NormalizedLinear);
                } else if (!finalRes.outputImage.isNull()) {
                    outBuf = imaging::ImageBuffer::fromQImage(
                        finalRes.outputImage, validBits, imaging::IntensitySemantics::NormalizedLinear);
                }
                if (!outBuf.isNull()) {
                    selfGuard->commitExternalBufferUndoable(
                        std::move(outBuf),
                        QStringLiteral("配方：%1").arg(finalRes.recipeName),
                        finalRes.summary);
                }
            }
            if (finalRes.display.applyDisplay && selfGuard->canvas_) {
                if (finalRes.display.autoWindowLevel) {
                    selfGuard->canvas_->autoWindowLevel(
                        finalRes.display.lowPercentile, finalRes.display.highPercentile);
                    auto st = selfGuard->canvas_->viewState();
                    selfGuard->canvas_->applyWindowLevel(
                        st.center, st.width, finalRes.display.gamma, finalRes.display.invert);
                } else {
                    selfGuard->canvas_->applyWindowLevel(
                        finalRes.display.windowCenter, finalRes.display.windowWidth,
                        finalRes.display.gamma, finalRes.display.invert);
                }
                if (selfGuard->invert_) {
                    const QSignalBlocker block(selfGuard->invert_);
                    selfGuard->invert_->setChecked(finalRes.display.invert);
                }
            }
        } else {
            finalRes.ok = false;
            if (out.canceled || !isCurrent || selfGuard->document_->contentVersion() != expectedVer) {
                finalRes.canceled = true;
                if (finalRes.errorMessage.isEmpty()) {
                    finalRes.errorMessage = QStringLiteral("操作已取消或图像内容已变更");
                }
            }
        }
        if (onFinished) onFinished(finalRes);
    };

    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    *handleBox = handle;
    if (!handle.valid()) {
        if (scoped.finishOnce) scoped.finishOnce();
        return false;
    }
    activeJobId_ = handle.jobId;
    return true;
}

void ImageWindow::commitExternalResultUndoable(const QImage &outputImage,
                                               const QString &commandTitle,
                                               const QString &summaryLabel) {
    if (!document_ || outputImage.isNull()) return;
    if (isLiveStream()) {
        if (ImageWindow *target = resolveOfflineMutationTarget(); target && target != this) {
            target->commitExternalResultUndoable(outputImage, commandTitle, summaryLabel);
        }
        return;
    }
    auto buf = imaging::ImageBuffer::fromQImage(
        outputImage, document_->validBits(), imaging::IntensitySemantics::NormalizedLinear);
    commitExternalBufferUndoable(std::move(buf), commandTitle, summaryLabel);
}

void ImageWindow::commitExternalBufferUndoable(imaging::ImageBuffer outputBuffer,
                                               const QString &commandTitle,
                                               const QString &summaryLabel) {
    if (!document_ || outputBuffer.isNull()) return;
    if (isLiveStream()) {
        if (ImageWindow *target = resolveOfflineMutationTarget(); target && target != this) {
            target->commitExternalBufferUndoable(std::move(outputBuffer), commandTitle, summaryLabel);
        }
        return;
    }
    document_->commitWorkingBufferUndoable(std::move(outputBuffer), commandTitle, summaryLabel, true);
}

bool ImageWindow::applyFilterSyncForTest(const QString &algorithmId,
                                         const proc::FilterParameterMap &params,
                                         bool applyOnRaw,
                                         proc::FilterExecutionResult *outResult) {
    if (!document_ || !document_->hasImage()) return false;
    if (isLiveStream()) {
        ImageWindow *target = resolveOfflineMutationTarget();
        if (!target || target == this) return false;
        return target->applyFilterSyncForTest(algorithmId, params, applyOnRaw, outResult);
    }
    auto algo = proc::ImageFilterRegistry::instance().find(algorithmId);
    if (!algo) return false;
    const auto inputBuf = applyOnRaw ? document_->rawBuffer() : document_->workingBuffer();
    const cv::Mat srcMat = algo->isInputReadOnly() ? inputBuf.readOnlyMatView() : inputBuf.cloneToCvMat();
    const auto res = algo->execute(srcMat, params, {});
    if (outResult) *outResult = res;
    if (!res.ok) return false;
    commitFilterResultUndoable(res, inputBuf.validBits());
    return true;
}

void ImageWindow::resetToRawUndoable() {
    if (!document_ || !document_->hasProcessedWorking() || isLiveStream()) return;
    cancelRunningFilter();
    document_->resetToRawUndoable();
}

void ImageWindow::toggleCompareRaw() {
    if (!canvas_ || !canvas_->hasProcessedImage()) return;
    setCompareRaw(!canvas_->isComparingRaw());
}

void ImageWindow::setCompareRaw(bool compare) {
    if (!canvas_) return;
    canvas_->setCompareRaw(compare);
    notifyLiveDisplayMappingChanged(/*userChangedWindow=*/false);
    if (compareRawBtn_) {
        const QSignalBlocker block(compareRawBtn_);
        compareRawBtn_->setChecked(canvas_->isComparingRaw());
    }
    updateStatus();
}

bool ImageWindow::isComparingRaw() const {
    return canvas_ && canvas_->isComparingRaw();
}

void ImageWindow::ensureLivePipeline() {
    if (livePipeline_) return;
    const std::uint64_t boundToken = ++liveSessionToken_;
    livePipeline_ = imaging::LivePreviewPipeline::create(&imaging::ImageProcessingRuntime::instance());
    lastPresentedLiveGen_ = 0;
    lastPresentedLiveConfigVer_ = 0;
    lastPresentedLiveSeq_ = 0;
    hasNotifiedLiveMapping_ = false;
    QPointer<ImageWindow> selfGuard(this);
    livePipeline_->setReceiver(this, [selfGuard, boundToken](imaging::LivePresentedPacket pkt) {
        if (selfGuard) selfGuard->handleLivePresentedPacket(boundToken, std::move(pkt));
    });
    syncLivePipelineConfig(true);
}

void ImageWindow::syncLivePipelineConfig(bool resetStatefulFilters) {
    if (!livePipeline_) return;
    imaging::LivePreviewConfig cfg;
    cfg.calibOpts = liveCalibOpts_;
    cfg.calibSnapshot = proc::CalibrationWorkspace::instance().snapshot();
    lastSyncedCalibVersion_ = cfg.calibSnapshot.version;
    cfg.slidingAverageEnabled = liveSlidingAvgEnabled_;
    cfg.slidingAverageWindow = liveSlidingAvgFilter_.windowSize();
    cfg.recursiveEnabled = liveRecursiveEnabled_;
    cfg.recursiveOpts = liveRecursiveFilter_.options();
    if (canvas_) {
        const auto st = canvas_->viewState();
        cfg.displayParams = {st.center, st.width, st.gamma, st.invert};
        cfg.compareRaw = canvas_->isComparingRaw();
        lastNotifiedLiveMapping_ = cfg.displayParams;
        lastNotifiedLiveCompareRaw_ = cfg.compareRaw;
        hasNotifiedLiveMapping_ = true;
    }
    cfg.autoWindowInitialized = liveAutoWindowInitialized_;
    if (document_) {
        cfg.measurements = document_->measurements();
        cfg.edgeOptions = document_->edgeDetectOptions();
        cfg.cnrReferenceId = document_->cnrReferenceId();
    }
    requiredLiveConfigVer_ = livePipeline_->updateConfig(cfg, resetStatefulFilters);
    requiredLiveMappingVer_ = livePipeline_->currentDisplayMappingVersion();
    requiredLiveMetrologyVer_ = livePipeline_->currentMetrologyVersion();
}

void ImageWindow::notifyLiveDisplayMappingChanged(bool userChangedWindow) {
    if (!livePipeline_ || !canvas_) return;
    const auto st = canvas_->viewState();
    const imaging::DisplayMappingParams cur{st.center, st.width, st.gamma, st.invert};
    const bool curCompare = canvas_->isComparingRaw();
    const bool windowChanged = !hasNotifiedLiveMapping_ || (cur != lastNotifiedLiveMapping_);
    const bool compareChanged = !hasNotifiedLiveMapping_ || (curCompare != lastNotifiedLiveCompareRaw_);
    if (!windowChanged && !compareChanged) {
        return; // Pure pan/zoom — do NOT bump displayMappingVersion or alter auto-WL!
    }
    if (userChangedWindow && windowChanged) {
        liveAutoWindowInitialized_ = true;
    }
    lastNotifiedLiveMapping_ = cur;
    lastNotifiedLiveCompareRaw_ = curCompare;
    hasNotifiedLiveMapping_ = true;
    requiredLiveMappingVer_ =
        livePipeline_->updateDisplayMapping(cur, curCompare, liveAutoWindowInitialized_);
}

void ImageWindow::stopLivePipelineAsync() {
    // Always advance liveSessionToken_ unconditionally (NEVER reset to 0!) so any
    // previously queued UI delivery for an old pipeline session is permanently invalidated.
    ++liveSessionToken_;
    if (livePipeline_) {
        livePipeline_->detachReceiver();
        livePipeline_->requestStopAsync();
        livePipeline_.reset();
    }
    lastPresentedLiveGen_ = 0;
    lastPresentedLiveConfigVer_ = 0;
    lastPresentedLiveSeq_ = 0;
    requiredLiveConfigVer_ = 0;
    requiredLiveMappingVer_ = 0;
    requiredLiveMetrologyVer_ = 0;
    hasNotifiedLiveMapping_ = false;
    liveAutoWindowInitialized_ = false;
}

imaging::LivePipelineStats ImageWindow::livePipelineStats() const {
    return livePipeline_ ? livePipeline_->stats() : imaging::LivePipelineStats{};
}

void ImageWindow::submitLiveStreamPacket(imaging::LivePreviewInput input) {
    if (!canvas_ || !document_ || input.rawBuffer.isNull()) return;
    const bool firstPipeline = !livePipeline_;
    ensureLivePipeline();
    if (!firstPipeline &&
        proc::CalibrationWorkspace::instance().version() != lastSyncedCalibVersion_) {
        syncLivePipelineConfig(false);
    }
    livePipeline_->submitFrame(std::move(input));
}

void ImageWindow::handleLivePresentedPacket(std::uint64_t sessionToken,
                                            imaging::LivePresentedPacket pkt) {
    // Strict R2 guard: reject any callback from a stopped, detached, or replaced pipeline session!
    if (sessionToken != liveSessionToken_ || !livePipeline_) return;
    if (!canvas_ || !document_ || !pkt.bundle.valid()) return;

    // Reject stale processing config, stale stream generation, or out-of-order packets
    // (NEVER reject a valid current-generation packet solely because a newer input arrived!)
    if (pkt.configVersion < requiredLiveConfigVer_) return;
    if (pkt.streamGeneration < lastPresentedLiveGen_) return;
    if (pkt.streamGeneration == lastPresentedLiveGen_ &&
        pkt.configVersion < lastPresentedLiveConfigVer_) {
        return;
    }
    if (pkt.streamGeneration == lastPresentedLiveGen_ &&
        pkt.processedSequence <= lastPresentedLiveSeq_) {
        return;
    }

    lastPresentedLiveGen_ = pkt.streamGeneration;
    lastPresentedLiveConfigVer_ = pkt.configVersion;
    lastPresentedLiveSeq_ = pkt.processedSequence;

    hasError_ = false;
    statusError_.clear();
    const QString prevTitle = document_->title();
    const QSize prevSize = canvas_->imageSize();
    const bool wasEmpty = !canvas_->hasImage();

    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->presentLiveFrameBundle(std::move(pkt.bundle), /*skipSyncMeasurementRecompute=*/true);
    if (!document_->measurements().empty()) {
        if (pkt.metrologyVersion == requiredLiveMetrologyVer_ && !pkt.measurements.empty()) {
            document_->applyPrecomputedMeasurements(std::move(pkt.measurements));
        } else {
            scheduleAsyncMetrologyRecompute();
        }
    }

    const bool currentCompareRaw = canvas_->isComparingRaw();
    const bool mappingFresh =
        (pkt.displayMappingVersion == requiredLiveMappingVer_) &&
        (pkt.appliedCompareRaw == currentCompareRaw);
    const bool sizeChanged = (canvas_->imageSize() != prevSize);

    if (mappingFresh) {
        if (pkt.usedInitialAutoWl && !liveAutoWindowInitialized_) {
            liveAutoWindowInitialized_ = true;
            canvas_->syncWindowStateWithoutRebuild(
                pkt.appliedMapping.center, pkt.appliedMapping.width,
                pkt.appliedMapping.gamma, pkt.appliedMapping.invert);
            lastNotifiedLiveMapping_ = pkt.appliedMapping;
            lastNotifiedLiveCompareRaw_ = currentCompareRaw;
            hasNotifiedLiveMapping_ = true;
        }
        ++displayMapGen_; // Supersede any older async display mapping job
        canvas_->presentPreparedDisplay(pkt.displayImage, pkt.stats, /*wasEmptyBeforePresent=*/false, sizeChanged);
    } else {
        // R4: User changed W/L/Gamma/Invert or CompareRaw while this frame was in flight or queued.
        // Keep the new frame pixels on document_, NEVER stamp stale displayImage or clobber manual W/L,
        // and immediately re-prepare display using the current interactive mapping!
        if (pkt.appliedCompareRaw == currentCompareRaw && pkt.stats.valid) {
            canvas_->injectPreparedStats(pkt.stats);
        }
        scheduleAsyncDisplayMapping(canvas_->viewState(), pkt.appliedCompareRaw != currentCompareRaw);
    }

    if (wasEmpty && canvas_->width() > 16 && canvas_->height() > 16) {
        canvas_->fitToWindow();
    }
    syncingScrollBars_ = prevSync;

    if (wasEmpty || sizeChanged) {
        updateStatus();
        updateScrollBars();
    } else {
        updateStatus();
    }
    if (!document_->title().isEmpty() && prevTitle != document_->title()) {
        notifyTitleChanged();
    }
}

void ImageWindow::scheduleAsyncDisplayMapping(const ImageCanvas::ViewState &vs, bool computeStats) {
    if (!canvas_ || !document_ || !document_->hasImage()) return;
    const auto activeBuf = canvas_->activeBuffer();
    if (activeBuf.isNull()) return;

    const std::uint64_t mapGen = ++displayMapGen_;
    const std::uint64_t mapVer = canvas_->displayMappingVersion();
    const std::uint64_t pixels =
        static_cast<std::uint64_t>(activeBuf.width()) * static_cast<std::uint64_t>(activeBuf.height());
    // Small images (< 512x512) map in < 0.2 ms directly; large CT frames coalesce off-UI!
    if (pixels < 262144ULL) {
        const QImage img = imaging::DisplayPreparationService::renderDisplayImage(
            activeBuf, {vs.center, vs.width, vs.gamma, vs.invert});
        if (computeStats) {
            const auto st = document_->statsForBuffer(activeBuf);
            canvas_->presentPreparedDisplay(img, st, false, false, mapVer);
            updateStatus();
        } else {
            canvas_->setPreparedDisplayOnly(img, activeBuf.bufferId(), mapVer);
        }
        return;
    }

    const std::uint64_t contentVer = document_->contentVersion();
    const std::uint64_t bufId = activeBuf.bufferId();
    QPointer<ImageWindow> selfGuard(this);
    imaging::DisplayPreparationService::requestDisplayMapping(
        imaging::ImageProcessingRuntime::instance(),
        document_->instanceId(),
        contentVer,
        mapGen,
        activeBuf,
        {vs.center, vs.width, vs.gamma, vs.invert},
        this,
        [selfGuard, mapGen, mapVer, contentVer, bufId](imaging::PreparedDisplayResult res) {
            if (!selfGuard || !selfGuard->canvas_ || !selfGuard->document_) return;
            if (!res.ok || res.mappingGeneration != selfGuard->displayMapGen_) return;
            if (selfGuard->canvas_->displayMappingVersion() != mapVer) return;
            if (selfGuard->document_->contentVersion() != contentVer) return;
            if (selfGuard->canvas_->activeBuffer().bufferId() != bufId) return;
            if (res.hasStats) {
                selfGuard->canvas_->presentPreparedDisplay(res.displayImage, res.stats, false, false, mapVer);
                selfGuard->updateStatus();
            } else {
                selfGuard->canvas_->setPreparedDisplayOnly(res.displayImage, bufId, mapVer);
            }
        },
        computeStats);
}

void ImageWindow::scheduleAsyncMetrologyRecompute() {
    if (!canvas_ || !document_ || !document_->hasImage()) return;
    const auto workBuf = document_->workingBuffer();
    if (workBuf.isNull() || document_->measurements().empty()) return;

    const std::uint64_t mGen = ++metrologyGen_;
    const std::uint64_t mInputVer = document_->metrologyInputVersion();
    const std::uint64_t bufId = workBuf.bufferId();
    QPointer<ImageWindow> selfGuard(this);
    imaging::DisplayPreparationService::requestMetrologyRecompute(
        imaging::ImageProcessingRuntime::instance(),
        document_->instanceId(),
        mGen,
        workBuf,
        document_->measurements(),
        document_->edgeDetectOptions(),
        document_->cnrReferenceId(),
        this,
        [selfGuard, mGen, mInputVer, bufId](imaging::PreparedMetrologyResult res) {
            if (!selfGuard || !selfGuard->document_ || !selfGuard->canvas_) return;
            if (!res.ok || res.metrologyGeneration != selfGuard->metrologyGen_) return;
            if (selfGuard->document_->metrologyInputVersion() != mInputVer) return;
            if (selfGuard->document_->workingBuffer().bufferId() != bufId) return;
            selfGuard->document_->applyPrecomputedMeasurements(std::move(res.items));
            selfGuard->canvas_->update();
        },
        mInputVer);
}

void ImageWindow::setLiveCalibrationOptions(const proc::LiveCalibrationOptions &opts) {
    liveCalibOpts_ = opts;
    syncLivePipelineConfig(true);
    updateStatus();
}

void ImageWindow::setLiveSlidingAverage(bool enabled, int windowSize) {
    liveSlidingAvgEnabled_ = enabled;
    liveSlidingAvgFilter_.setWindowSize(windowSize);
    if (!enabled) {
        liveSlidingAvgFilter_.reset();
    }
    syncLivePipelineConfig(true);
    updateStatus();
}

void ImageWindow::resetLiveSlidingAverage() {
    liveSlidingAvgFilter_.reset();
    if (livePipeline_) {
        livePipeline_->requestResetSlidingAverage();
        requiredLiveConfigVer_ = livePipeline_->currentConfigVersion();
    }
}

void ImageWindow::setLiveRecursiveFilter(
    bool enabled, const proc::TemporalRecursiveFilter::Options &opts) {
    liveRecursiveEnabled_ = enabled;
    liveRecursiveFilter_.setOptions(opts);
    if (!enabled) {
        liveRecursiveFilter_.reset();
    }
    syncLivePipelineConfig(true);
    updateStatus();
}

proc::TemporalRecursiveFilter::Options ImageWindow::liveRecursiveOptions() const {
    return liveRecursiveFilter_.options();
}

void ImageWindow::resetLiveRecursiveFilter() {
    liveRecursiveFilter_.reset();
    if (livePipeline_) {
        livePipeline_->requestResetRecursiveFilter();
        requiredLiveConfigVer_ = livePipeline_->currentConfigVersion();
    }
}

void ImageWindow::clearMeasurementsUndoable() {
    if (document_) document_->clearMeasurementsUndoable();
}

void ImageWindow::deleteMeasurementUndoable(std::uint64_t id) {
    if (document_) document_->deleteMeasurementUndoable(id);
}

void ImageWindow::setEdgeDetectOptionsUndoable(const proc::EdgeDetectOptions &opts) {
    if (document_) document_->setEdgeDetectOptionsUndoable(opts);
}

void ImageWindow::setPixelSpacingUndoable(double mmPerPx) {
    if (document_) document_->setPixelSpacingUndoable(mmPerPx);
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
    const double defaultGamma = std::clamp(AppSettings::instance().defaultGamma(), 0.05, 10.0);
    canvas_->applyWindowLevel(maximum * 0.5, maximum + 1.0, defaultGamma,
                              invert_ && invert_->isChecked());
}

bool ImageWindow::hasImage() const {
    return document_ && document_->hasImage();
}

bool ImageWindow::openFile(const QString &path, const QString &title,
                           QString *error) {
    if (!canvas_ || !document_) {
        if (error) *error = QStringLiteral("图像画布未初始化");
        return false;
    }
    // Decode BEFORE disrupting any currently loaded document or live stream (P1-23).
    io::LoadedCtImage loaded;
    QString loadError;
    if (!io::loadCtImageFile(path, &loaded, &loadError)) {
        if (!hasImage()) {
            setErrorStatus(loadError);
        }
        if (error) *error = loadError;
        return false;
    }
    cancelRunningFilter();
    stopLivePipelineAsync();
    liveRecursiveFilter_.reset();
    liveSlidingAvgFilter_.reset();
    hasError_ = false;
    statusError_.clear();

    const QString resolvedTitle = title.isEmpty() ? QFileInfo(path).completeBaseName() : title;
    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->loadFromLoadedImage(loaded, imaging::DocumentSourceKind::File,
                                   path, resolvedTitle, -1,
                                   AppSettings::instance().defaultPixelSpacingMm());
    canvas_->syncFromDocument(true, &loaded);
    syncingScrollBars_ = prevSync;

    updateScrollBars();
    if (AppSettings::instance().fitNewImageWindow()) {
        canvas_->fitToWindow();
    } else {
        canvas_->actualSize();
    }
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateStatus();
    notifyTitleChanged();
    ct::logging::info("image",
                      "打开图像 window={} file={} size={}x{} format={}",
                      id_.toStdString(), sourcePath().toStdString(),
                      canvas_->imageSize().width(), canvas_->imageSize().height(),
                      canvas_->formatDescription().toStdString());
    return true;
}

bool ImageWindow::openRawFile(const QString &path, const io::RawImportOptions &opts,
                              const QString &title, QString *error) {
    if (!canvas_ || !document_) {
        if (error) *error = QStringLiteral("图像画布未初始化");
        return false;
    }
    // Decode BEFORE disrupting any currently loaded document or live stream (P1-23).
    io::LoadedCtImage loaded;
    QString loadError;
    if (!io::loadRawBinaryImage(path, opts, &loaded, &loadError)) {
        if (!hasImage()) {
            setErrorStatus(loadError);
        }
        if (error) *error = loadError;
        return false;
    }
    cancelRunningFilter();
    stopLivePipelineAsync();
    liveRecursiveFilter_.reset();
    liveSlidingAvgFilter_.reset();
    hasError_ = false;
    statusError_.clear();

    const QString resolvedTitle = title.isEmpty() ? QFileInfo(path).completeBaseName() : title;
    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->loadFromLoadedImage(loaded, imaging::DocumentSourceKind::File,
                                   path, resolvedTitle, -1,
                                   AppSettings::instance().defaultPixelSpacingMm());
    document_->setRawImportOptions(opts);
    canvas_->syncFromDocument(true, &loaded);
    syncingScrollBars_ = prevSync;

    updateScrollBars();
    if (AppSettings::instance().fitNewImageWindow()) {
        canvas_->fitToWindow();
    } else {
        canvas_->actualSize();
    }
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateStatus();
    notifyTitleChanged();
    return true;
}

bool ImageWindow::openSample(int index, QString *error) {
    if (index < 0 || index >= demo::kSampleCount) {
        const QString detail =
            QStringLiteral("示例图像索引无效：%1（有效范围 0..%2）")
                .arg(index)
                .arg(demo::kSampleCount - 1);
        setErrorStatus(detail);
        if (document_) {
            document_->setErrorPlaceholder(
                imaging::DocumentSourceKind::Sample, QString(),
                QStringLiteral("示例 #%1").arg(index), index);
        }
        updateStatus();
        notifyTitleChanged();
        if (error) *error = detail;
        return false;
    }
    const QString directory =
        QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) +
        QStringLiteral("/samples");
    QString sampleError;
    const auto paths = demo::ensureSampleImages(directory, &sampleError);
    if (paths.isEmpty() || index >= paths.size()) {
        if (sampleError.isEmpty()) {
            sampleError = QStringLiteral("示例图像 #%1 文件缺失").arg(index);
        }
        setErrorStatus(sampleError);
        if (document_) {
            document_->setErrorPlaceholder(
                imaging::DocumentSourceKind::Sample, QString(),
                demo::sampleTitle(index), index);
        }
        updateStatus();
        notifyTitleChanged();
        if (error) *error = sampleError;
        return false;
    }
    cancelRunningFilter();
    stopLivePipelineAsync();
    io::LoadedCtImage loaded;
    QString loadError;
    const QString samplePath = paths.at(index);
    if (!io::loadCtImageFile(samplePath, &loaded, &loadError)) {
        setErrorStatus(loadError);
        if (document_) {
            document_->setErrorPlaceholder(
                imaging::DocumentSourceKind::Sample, samplePath,
                demo::sampleTitle(index), index);
        }
        updateStatus();
        notifyTitleChanged();
        if (error) *error = loadError;
        return false;
    }
    liveRecursiveFilter_.reset();
    liveSlidingAvgFilter_.reset();
    hasError_ = false;
    statusError_.clear();

    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->loadFromLoadedImage(loaded, imaging::DocumentSourceKind::Sample,
                                   samplePath, demo::sampleTitle(index), index,
                                   AppSettings::instance().defaultPixelSpacingMm());
    canvas_->syncFromDocument(true, &loaded);
    syncingScrollBars_ = prevSync;

    updateScrollBars();
    if (AppSettings::instance().fitNewImageWindow()) {
        canvas_->fitToWindow();
    } else {
        canvas_->actualSize();
    }
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateStatus();
    notifyTitleChanged();
    return true;
}

void ImageWindow::openInMemoryImage(const QImage &image, const QString &title,
                                    const QString &meta, bool markDirty) {
    if (image.isNull()) return;
    auto buf = imaging::ImageBuffer::fromQImage(image);
    openInMemoryBuffer(std::move(buf), title, QString(), meta, markDirty);
}

void ImageWindow::openInMemoryBuffer(imaging::ImageBuffer buffer, const QString &title,
                                     const QString &formatDescription,
                                     const QString &meta, bool markDirty) {
    if (!canvas_ || !document_ || buffer.isNull()) return;
    cancelRunningFilter();
    stopLivePipelineAsync();
    liveRecursiveFilter_.reset();
    liveSlidingAvgFilter_.reset();
    hasError_ = false;
    statusError_.clear();

    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->loadFromMemoryBuffer(std::move(buffer), title, formatDescription, meta, markDirty);
    canvas_->syncFromDocument(true);
    syncingScrollBars_ = prevSync;

    if (AppSettings::instance().fitNewImageWindow()) {
        canvas_->fitToWindow();
    } else {
        canvas_->actualSize();
    }
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateScrollBars();
    updateStatus();
    notifyTitleChanged();
}

void ImageWindow::openFrozenSnapshot(const imaging::FrozenSnapshotData &snapshot,
                                     const ImageCanvas::ViewState &viewState) {
    if (!canvas_ || !document_ || snapshot.rawBuffer.isNull()) return;
    cancelRunningFilter();
    stopLivePipelineAsync();
    liveRecursiveFilter_.reset();
    liveSlidingAvgFilter_.reset();
    hasError_ = false;
    statusError_.clear();

    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->loadFromFrozenSnapshot(snapshot);
    canvas_->syncFromDocument(false);
    canvas_->setViewState(viewState, false);
    syncingScrollBars_ = prevSync;

    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateScrollBars();
    updateStatus();
    notifyTitleChanged();
}

void ImageWindow::updateLiveStreamFrame(int width, int height,
                                        const std::uint16_t *pixels,
                                        int validBits,
                                        const QString &streamTitle,
                                        const QString &streamMeta) {
    if (!canvas_ || !document_ || !pixels || width <= 0 || height <= 0) return;
    hasError_ = false;
    statusError_.clear();

    const QString prevTitle = document_->title();
    const QSize prevSize = canvas_->imageSize();
    const bool wasEmpty = !canvas_->hasImage();

    const cv::Mat rawView(height, width, CV_16UC1, const_cast<std::uint16_t *>(pixels));
    auto rawBuf = imaging::ImageBuffer::fromCvMatCopy(
        rawView, std::clamp(validBits, 8, 16),
        imaging::IntensitySemantics::RawDetectorCounts);

    imaging::LiveFrameBundle bundle;
    bundle.rawBuffer = rawBuf;
    bundle.processedBuffer = rawBuf;
    bundle.hasProcessed = false;
    bundle.streamTitle = streamTitle;
    bundle.streamMeta = streamMeta;
    bundle.formatDescription = QStringLiteral("Mono%1 Live").arg(validBits);

    const bool anyCalib = liveCalibOpts_.enableDark || liveCalibOpts_.enableFlat || liveCalibOpts_.enableDefect;
    if (anyCalib || liveSlidingAvgEnabled_ || liveRecursiveEnabled_) {
        cv::Mat curMat = rawBuf.readOnlyMatView();
        QStringList tags;
        if (anyCalib) {
            const auto snap = proc::CalibrationWorkspace::instance().snapshot();
            if (snap.valid()) {
                curMat = proc::applyCalibrationPipeline(curMat, *snap.maps, liveCalibOpts_);
            }
            tags << QStringLiteral("软校准");
        }
        if (liveSlidingAvgEnabled_) {
            curMat = liveSlidingAvgFilter_.pushFrame(curMat);
            tags << QStringLiteral("帧均(%1/%2)")
                        .arg(liveSlidingAvgFilter_.currentCount())
                        .arg(liveSlidingAvgFilter_.windowSize());
        }
        if (liveRecursiveEnabled_) {
            curMat = liveRecursiveFilter_.pushFrame(curMat);
            tags << QStringLiteral("递归(%1帧)").arg(liveRecursiveFilter_.frameCount());
        }
        if (!curMat.empty() && curMat.depth() == CV_16U) {
            const QString tagJoined = tags.join(QStringLiteral("+"));
            bundle.processedBuffer = imaging::ImageBuffer::fromCvMatCopy(
                curMat, validBits, imaging::IntensitySemantics::NormalizedLinear);
            bundle.hasProcessed = true;
            bundle.filterTag = tagJoined;
            bundle.streamMeta = streamMeta + QStringLiteral(" · ") + tagJoined;
            bundle.formatDescription = QStringLiteral("Mono%1 Live·%2").arg(validBits).arg(tagJoined);
        }
    }

    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->presentLiveFrameBundle(std::move(bundle));
    const bool sizeChanged = (canvas_->imageSize() != prevSize);
    const auto st = document_->statsForBuffer(canvas_->activeBuffer());
    canvas_->presentPreparedDisplay(QImage(), st, wasEmpty, sizeChanged);
    syncingScrollBars_ = prevSync;

    if (wasEmpty || sizeChanged) {
        updateStatus();
        updateScrollBars();
    } else {
        updateStatus();
    }
    if (!streamTitle.isEmpty() && prevTitle != document_->title()) {
        notifyTitleChanged();
    }
}

bool ImageWindow::restoreSource(const QJsonObject &source, QString *error) {
    const QString kind = source.value(QStringLiteral("kind")).toString();
    const QString title = source.value(QStringLiteral("title")).toString();
    const QString path = source.value(QStringLiteral("path")).toString();
    if (kind == QStringLiteral("sample")) {
        const int index = source.value(QStringLiteral("index")).toInt(-1);
        QString loadError;
        if (openSample(index, &loadError)) return true;
        setErrorStatus(loadError);
        if (document_) {
            document_->setErrorPlaceholder(
                imaging::DocumentSourceKind::Sample, QString(),
                title.isEmpty() ? QStringLiteral("示例 #%1").arg(index) : title, index);
        }
        updateStatus();
        notifyTitleChanged();
        if (error) *error = loadError;
        return false;
    }
    if (kind == QStringLiteral("file")) {
        QString loadError;
        const auto rawVal = source.value(QStringLiteral("rawOptions"));
        if (rawVal.isObject()) {
            const auto rawObj = rawVal.toObject();
            io::RawImportOptions ro;
            ro.width = rawObj.value(QStringLiteral("width")).toInt(ro.width);
            ro.height = rawObj.value(QStringLiteral("height")).toInt(ro.height);
            const int pt = rawObj.value(QStringLiteral("pixelType")).toInt(static_cast<int>(ro.pixelType));
            if (pt >= static_cast<int>(io::RawPixelType::UInt8) &&
                pt <= static_cast<int>(io::RawPixelType::Float32)) {
                ro.pixelType = static_cast<io::RawPixelType>(pt);
            }
            ro.bigEndian = rawObj.value(QStringLiteral("bigEndian")).toBool(ro.bigEndian);
            ro.headerBytes = rawObj.value(QStringLiteral("headerBytes")).toInt(ro.headerBytes);
            ro.sliceIndex = rawObj.value(QStringLiteral("sliceIndex")).toInt(ro.sliceIndex);
            ro.pixelSpacingMm = rawObj.value(QStringLiteral("pixelSpacingMm")).toDouble(ro.pixelSpacingMm);
            if (openRawFile(path, ro, title, &loadError)) return true;
        } else {
            if (openFile(path, title, &loadError)) return true;
        }
        setErrorStatus(loadError);
        if (document_) {
            document_->setErrorPlaceholder(
                imaging::DocumentSourceKind::File, path,
                title.isEmpty() ? QFileInfo(path).completeBaseName() : title, -1);
        }
        updateStatus();
        notifyTitleChanged();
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
    return document_ ? document_->sourceDescriptor() : QJsonObject{};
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

QString ImageWindow::rawTitle() const {
    const QString t = document_ ? document_->title() : QString();
    return t.isEmpty() ? QStringLiteral("未命名图像") : t;
}

QString ImageWindow::displayTitle() const {
    QString title = document_ ? document_->displayTitleWithDirtyMarker() : QStringLiteral("未命名图像");
    if (hasError_) title += QStringLiteral("（图像不可用）");
    return title;
}

void ImageWindow::setDisplayTitle(const QString &title) {
    if (document_) document_->setTitle(title);
    updateStatus();
    notifyTitleChanged();
}

QString ImageWindow::statusText() const {
    if (hasError_) return statusError_;
    if (!hasImage()) return QStringLiteral("未打开图像");
    const auto state = canvas_->viewState();
    const QString sp = sourcePath();
    const QString name = sp.isEmpty() ? rawTitle() : fileDisplayName(sp);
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
    auto proceedOpen = [this, selfGuard = QPointer<ImageWindow>(this)]() {
        if (!selfGuard) return;
        QString startDirectory = AppSettings::instance().lastImageDirectory();
        if (!startDirectory.isEmpty() && !QFileInfo(startDirectory).isDir()) {
            startDirectory.clear();
        }
        const QStringList paths = QFileDialog::getOpenFileNames(
            this, QStringLiteral("打开 CT / 图像（支持多选）"), startDirectory,
            io::openImageDialogFilter());
        if (!selfGuard || paths.isEmpty()) return;

        const QString first = paths.first();
        QString error;
        bool opened = false;
        if (io::isRawBinaryPath(first) || !io::isSupportedImagePath(first)) {
            RawImportDialog dlg(first, this);
            const int rc = dlg.exec();
            if (!selfGuard) return;
            if (rc == QDialog::Accepted) {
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
    };

    if (!isDirty()) {
        proceedOpen();
        return;
    }

    cancelRunningFilter();
    const std::uint64_t expectedInstId = documentInstanceId();
    const std::uint64_t expectedVer = contentVersion();
    const std::uint64_t expectedBufId = document_ ? document_->workingBuffer().bufferId() : 0;

    UnsavedDocumentEntry entry;
    entry.documentId = id_;
    entry.displayName = rawTitle();
    entry.sourceKindText = (sourceKind() == SourceKind::Memory)
                               ? QStringLiteral("内存结果 / 快照")
                               : QStringLiteral("已修改工作图");
    entry.detailText = QStringLiteral("%1 × %2 · %3")
                           .arg(canvas_->imageSize().width())
                           .arg(canvas_->imageSize().height())
                           .arg(canvas_->formatDescription());
    UnsavedDocumentsDialog dlg(
        {entry},
        QStringLiteral("替换当前图像前保存修改"),
        QStringLiteral("当前窗口存在未保存的像素修改，替换打开新图像将丢失这些修改。"),
        this);
    dlg.exec();
    const auto res = dlg.result();
    if (res.action == UnsavedPromptAction::Cancel) {
        return;
    }
    if (!document_ || documentInstanceId() != expectedInstId ||
        contentVersion() != expectedVer ||
        document_->workingBuffer().bufferId() != expectedBufId) {
        QMessageBox::information(this, QStringLiteral("替换图像已中止"),
                                 QStringLiteral("确认期间图像内容已变更，已取消替换以保留最新修改。"));
        return;
    }
    if (res.action == UnsavedPromptAction::DiscardAll) {
        proceedOpen();
        return;
    }
    QPointer<ImageWindow> selfGuard(this);
    saveWorkingInteractiveAsync([selfGuard, expectedInstId, expectedVer, expectedBufId, proceedOpen](
                                    bool saved, bool canceled, const QString &err) {
        if (!selfGuard || !selfGuard->document_) return;
        if (canceled) return;
        if (!saved) {
            if (!err.isEmpty()) {
                QMessageBox::warning(selfGuard, QStringLiteral("保存图像失败"), err);
            }
            return;
        }
        if (selfGuard->documentInstanceId() != expectedInstId ||
            selfGuard->contentVersion() != expectedVer ||
            selfGuard->document_->workingBuffer().bufferId() != expectedBufId ||
            selfGuard->isDirty()) {
            QMessageBox::information(
                selfGuard, QStringLiteral("替换图像已中止"),
                QStringLiteral("保存期间图像产生了新修改，已取消替换以保留最新像素。"));
            return;
        }
        proceedOpen();
    });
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
    const QString sp = sourcePath();
    if (!sp.isEmpty()) {
        if (directory.isEmpty()) directory = QFileInfo(sp).absolutePath();
    }
    if (directory.isEmpty()) directory = AppSettings::instance().lastImageDirectory();
    if (directory.isEmpty())
        directory = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (directory.isEmpty()) directory = QDir::homePath();
    QString base = sp.isEmpty() ? rawTitle() : QFileInfo(sp).completeBaseName();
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
    if (canvas_) {
        canvas_->reloadAppearanceFromSettings();
    }
    syncCrosshairControls();
    updateStatusPresentation();
}

void ImageWindow::syncToolbarToolButtons() {
    if (!canvas_) return;
    const int cur = static_cast<int>(canvas_->toolMode());
    for (auto it = toolbarToolActions_.cbegin(); it != toolbarToolActions_.cend(); ++it) {
        if (it.value()) {
            const QSignalBlocker block(it.value());
            it.value()->setChecked(it.key() == cur);
        }
    }
}

void ImageWindow::syncCrosshairControls() {
    if (!canvas_) return;
    const auto cfg = canvas_->crosshairConfig();
    if (crosshairBtn_) {
        const QSignalBlocker block(crosshairBtn_);
        crosshairBtn_->setChecked(cfg.enabled);
    }
    if (!crosshairBar_ || !crosshairXSpin_ || !crosshairYSpin_) return;
    const bool show = hasImage() && cfg.enabled;
    crosshairBar_->setVisible(show);
    if (!show) return;
    const QSize sz = canvas_->imageSize();
    const QSignalBlocker bx(crosshairXSpin_);
    const QSignalBlocker by(crosshairYSpin_);
    crosshairXSpin_->setRange(0, std::max(0, sz.width() - 1));
    crosshairYSpin_->setRange(0, std::max(0, sz.height() - 1));
    QPointF pos = cfg.position;
    if (pos.x() < 0.0 || pos.y() < 0.0) {
        pos = QPointF(sz.width() * 0.5, sz.height() * 0.5);
    }
    crosshairXSpin_->setValue(static_cast<int>(std::lround(pos.x())));
    crosshairYSpin_->setValue(static_cast<int>(std::lround(pos.y())));
}

void ImageWindow::populateCrosshairMenu(QToolButton *button) {
    auto *menu = new QMenu(button);
    auto applyAndSave = [this](const QColor &c, int w, Qt::PenStyle st, int op, int gap, bool coords) {
        auto &s = AppSettings::instance();
        s.setCrosshairColor(c.name());
        s.setCrosshairLineWidth(w);
        s.setCrosshairLineStyle(st == Qt::SolidLine ? 0 : (st == Qt::DashDotLine ? 2 : 1));
        s.setCrosshairOpacity(op);
        s.setCrosshairCenterGap(gap);
        s.setCrosshairShowCoords(coords);
        s.save();
        if (canvas_) {
            canvas_->setCrosshairStyle(c, w, st, op, gap, coords);
            if (!canvas_->crosshairConfig().enabled) canvas_->setCrosshairEnabled(true);
        }
        syncCrosshairControls();
    };

    auto *styleMenu = menu->addMenu(QStringLiteral("线型"));
    const QList<QPair<QString, Qt::PenStyle>> styles = {
        {QStringLiteral("实线"), Qt::SolidLine},
        {QStringLiteral("虚线"), Qt::DashLine},
        {QStringLiteral("点划线"), Qt::DashDotLine}
    };
    for (const auto &[label, penStyle] : styles) {
        styleMenu->addAction(label, this, [this, penStyle, applyAndSave]() {
            if (!canvas_) return;
            const auto cfg = canvas_->crosshairConfig();
            applyAndSave(cfg.color, cfg.lineWidth, penStyle, cfg.opacity, cfg.centerGap, cfg.showCoords);
        });
    }

    auto *widthMenu = menu->addMenu(QStringLiteral("粗细"));
    for (int w = 1; w <= 5; ++w) {
        widthMenu->addAction(QStringLiteral("%1 px").arg(w), this, [this, w, applyAndSave]() {
            if (!canvas_) return;
            const auto cfg = canvas_->crosshairConfig();
            applyAndSave(cfg.color, w, cfg.lineStyle, cfg.opacity, cfg.centerGap, cfg.showCoords);
        });
    }

    auto *colorMenu = menu->addMenu(QStringLiteral("颜色"));
    const QList<QPair<QString, QString>> presets = {
        {QStringLiteral("翡翠绿"), QStringLiteral("#00E5A0")},
        {QStringLiteral("亮青色"), QStringLiteral("#38BDF8")},
        {QStringLiteral("警戒黄"), QStringLiteral("#FACC15")},
        {QStringLiteral("朱红色"), QStringLiteral("#F87171")},
        {QStringLiteral("纯白色"), QStringLiteral("#FFFFFF")}
    };
    for (const auto &[name, hex] : presets) {
        colorMenu->addAction(name, this, [this, hex, applyAndSave]() {
            if (!canvas_) return;
            const auto cfg = canvas_->crosshairConfig();
            applyAndSave(QColor(hex), cfg.lineWidth, cfg.lineStyle, cfg.opacity, cfg.centerGap, cfg.showCoords);
        });
    }
    colorMenu->addSeparator();
    colorMenu->addAction(QStringLiteral("自定义颜色…"), this, [this, applyAndSave]() {
        if (!canvas_) return;
        const auto cfg = canvas_->crosshairConfig();
        const QColor picked = QColorDialog::getColor(cfg.color, this, QStringLiteral("选择十字焦点颜色"));
        if (picked.isValid()) {
            applyAndSave(picked, cfg.lineWidth, cfg.lineStyle, cfg.opacity, cfg.centerGap, cfg.showCoords);
        }
    });

    menu->addSeparator();
    menu->addAction(QStringLiteral("重置到图像中心"), this, [this]() {
        if (canvas_) {
            if (!canvas_->crosshairConfig().enabled) canvas_->setCrosshairEnabled(true);
            canvas_->centerCrosshair();
        }
    });
    button->setMenu(menu);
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

bool ImageWindow::isLosslessWorkingFormat(const QString &path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    return suffix == QStringLiteral("tif") ||
           suffix == QStringLiteral("tiff") ||
           suffix == QStringLiteral("png");
}

QString ImageWindow::suggestedLosslessSavePath() const {
    const QString derived = workingOutputPath();
    if (!derived.isEmpty()) return derived;
    QString directory = AppSettings::instance().exportDirectory();
    const QString sp = sourcePath();
    if (!sp.isEmpty() && directory.isEmpty()) {
        directory = QFileInfo(sp).absolutePath();
    }
    if (directory.isEmpty()) directory = AppSettings::instance().lastImageDirectory();
    if (directory.isEmpty())
        directory = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (directory.isEmpty()) directory = QDir::homePath();
    QString base = sp.isEmpty() ? rawTitle() : QFileInfo(sp).completeBaseName();
    base.remove(QStringLiteral(" *"));
    base.replace(QLatin1Char('/'), QLatin1Char('_'));
    base.replace(QLatin1Char('\\'), QLatin1Char('_'));
    base.replace(QLatin1Char(':'), QLatin1Char('_'));
    if (base.isEmpty()) base = QStringLiteral("图像");
    return QDir(directory).filePath(base + QStringLiteral("-已处理.tif"));
}

bool ImageWindow::saveWorkingLosslessSync(const QString &path, QString *error) {
    if (!document_ || !canvas_ || !document_->hasImage()) {
        if (error) *error = QStringLiteral("没有可保存的图像");
        return false;
    }
    const auto workingBuf = document_->workingBuffer();
    const std::uint64_t savedBufId = workingBuf.bufferId();
    const std::uint64_t savedSourceEpoch = document_->sourceEpoch();
    if (!writeAndVerifyLosslessWorkingFile(path, workingBuf, document_->pixelSpacingMm(),
                                           canvas_->viewState(), document_->originalSourcePath(),
                                           error)) {
        return false;
    }
    document_->markSavedToFile(path, savedBufId, savedSourceEpoch);
    ct::logging::info("image", "无损保存工作图并回读校验通过 window={} path={}",
                      id_.toStdString(), path.toStdString());
    return true;
}

void ImageWindow::saveWorkingLosslessAsync(
    const QString &path,
    std::function<void(bool ok, const QString &error)> done) {
    if (!document_ || !canvas_ || !document_->hasImage()) {
        if (done) done(false, QStringLiteral("没有可保存的图像"));
        return;
    }
    const auto workingBuf = document_->workingBuffer();
    const std::uint64_t savedBufId = workingBuf.bufferId();
    const std::uint64_t savedSourceEpoch = document_->sourceEpoch();
    const double spacing = document_->pixelSpacingMm();
    const auto vs = canvas_->viewState();
    const QString origPath = document_->originalSourcePath();
    QPointer<ImageWindow> selfGuard(this);

    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::FileIo;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputBuffer = workingBuf;
    sub.receiver = this;
    sub.work = [path, workingBuf, spacing, vs, origPath](
                   const imaging::JobExecutionContext &, imaging::JobOutcome &out) {
        QString err;
        const bool ok = writeAndVerifyLosslessWorkingFile(
            path, workingBuf, spacing, vs, origPath, &err);
        out.ok = ok;
        out.errorMessage = err;
    };
    const auto scoped = registerScopedTask(
        QStringLiteral("保存 %1").arg(QFileInfo(path).fileName()), -1, {});
    sub.onCompleted = [selfGuard, path, savedBufId, savedSourceEpoch,
                       finishOnce = scoped.finishOnce, done = std::move(done)](
                          const imaging::JobOutcome &out) {
        if (finishOnce) finishOnce();
        if (!out.ok || out.canceled) {
            if (done) {
                done(false, out.errorMessage.isEmpty() ? QStringLiteral("保存已取消或失败")
                                                       : out.errorMessage);
            }
            return;
        }
        if (!selfGuard || !selfGuard->document_ ||
            !selfGuard->document_->markSavedToFile(path, savedBufId, savedSourceEpoch)) {
            ct::logging::info("image", "丢弃过期保存回调（窗口图像来源已替换）window={} path={}",
                              selfGuard ? selfGuard->id_.toStdString() : std::string(),
                              path.toStdString());
            if (done) done(false, QStringLiteral("保存完成前窗口图像已替换"));
            return;
        }
        ct::logging::info("image", "异步无损保存并校验完成 window={} path={}",
                          selfGuard->id_.toStdString(), path.toStdString());
        if (done) done(true, QString());
    };
    if (!imaging::ImageProcessingRuntime::instance().submit(std::move(sub)).valid()) {
        if (scoped.finishOnce) scoped.finishOnce();
        if (done) done(false, QStringLiteral("I/O 调度队列不可用"));
    }
}

void ImageWindow::saveWorkingInteractiveAsync(
    std::function<void(bool saved, bool canceled, const QString &error)> done) {
    if (!document_ || !hasImage()) {
        if (done) done(false, false, QStringLiteral("没有可保存的图像"));
        return;
    }
    const QString existingDerived = workingOutputPath();
    if (!existingDerived.isEmpty() && isLosslessWorkingFormat(existingDerived) &&
        !isSameFilePath(existingDerived, originalSourcePath())) {
        saveWorkingLosslessAsync(existingDerived, [done = std::move(done)](bool ok, const QString &err) {
            if (done) done(ok, false, err);
        });
        return;
    }
    saveWorkingAsInteractiveAsync(std::move(done));
}

void ImageWindow::saveWorkingAsInteractiveAsync(
    std::function<void(bool saved, bool canceled, const QString &error)> done) {
    if (!document_ || !hasImage()) {
        if (done) done(false, false, QStringLiteral("没有可保存的图像"));
        return;
    }
    QString initialPath = suggestedLosslessSavePath();
    const QString filter = QStringLiteral(
        "无损 TIFF (*.tif *.tiff);;16/8-bit 无损 PNG (*.png)");
    QPointer<ImageWindow> selfGuard(this);
    while (true) {
        if (!selfGuard || !document_ || !hasImage()) {
            if (done) done(false, true, QString());
            return;
        }
        QString selected = QFileDialog::getSaveFileName(
            this, QStringLiteral("无损保存工作图像（%1）").arg(rawTitle()), initialPath, filter);
        if (!selfGuard || !document_ || !hasImage()) {
            if (done) done(false, true, QString());
            return;
        }
        if (selected.isEmpty()) {
            if (done) done(false, true, QString());
            return;
        }
        if (QFileInfo(selected).suffix().isEmpty()) {
            selected += QStringLiteral(".tif");
        }
        if (!isLosslessWorkingFormat(selected)) {
            QMessageBox::warning(
                this, QStringLiteral("保存工作图像"),
                QStringLiteral("为避免丢失 16-bit 像素精度，保存修改必须使用无损格式（.tif / .png）。"));
            if (!selfGuard) {
                if (done) done(false, true, QString());
                return;
            }
            initialPath = selected;
            continue;
        }
        if (isSameFilePath(selected, originalSourcePath())) {
            QMessageBox::warning(
                this, QStringLiteral("保存工作图像"),
                QStringLiteral("禁止覆盖原始导入源文件，请另存为新文件名或新目录。"));
            if (!selfGuard) {
                if (done) done(false, true, QString());
                return;
            }
            initialPath = suggestedLosslessSavePath();
            continue;
        }
        AppSettings::instance().setExportDirectory(QFileInfo(selected).absolutePath());
        AppSettings::instance().save();
        saveWorkingLosslessAsync(selected, [done = std::move(done)](bool ok, const QString &err) {
            if (done) done(ok, false, err);
        });
        return;
    }
}

bool ImageWindow::saveImageToPath(const QString &path, ImageSaveContent content,
                                  QString *error) {
    if (error) error->clear();
    if (!canvas_ || !document_ || !canvas_->hasImage()) {
        if (error) *error = QStringLiteral("没有可保存的图像");
        return false;
    }
    if (path.isEmpty()) {
        if (error) *error = QStringLiteral("保存路径为空");
        return false;
    }

    if (content == ImageSaveContent::SourcePixels && isLosslessWorkingFormat(path)) {
        // Lossless working-pixel save: atomic commit + read-back verification + updates saved version!
        return saveWorkingLosslessSync(path, error);
    }

    if (isSameFilePath(path, originalSourcePath())) {
        if (error) *error = QStringLiteral("不能覆盖源文件");
        return false;
    }

    const QFileInfo target(path);
    const QString suffix = target.suffix().toLower();
    auto resolveCurrentDisplayedImage = [&]() -> QImage {
        const auto vs = canvas_->viewState();
        if (canvas_->isDisplayMappingCurrent()) {
            return canvas_->displayImage();
        }
        return imaging::DisplayPreparationService::renderDisplayImage(
            canvas_->activeBuffer(), {vs.center, vs.width, vs.gamma, vs.invert});
    };
    if (suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff")) {
        // DisplayedImage exported to .tif — does NOT clear working-pixel dirty flag!
        const auto vs = canvas_->viewState();
        const QImage image = resolveCurrentDisplayedImage();
        io::SaveLosslessTiffOptions opts;
        opts.validBits = 8;
        opts.pixelSpacingMm = canvas_->pixelSpacingMm();
        opts.windowCenter = vs.center;
        opts.windowWidth = vs.width;
        opts.gamma = vs.gamma;
        opts.invert = vs.invert;
        if (!io::saveLosslessTiffFile(path, image, opts, error)) return false;
        ct::logging::info("image", "导出显示图 TIFF window={} path={}",
                          id_.toStdString(), path.toStdString());
        return true;
    }

    QString format;
    if (suffix == QStringLiteral("png")) format = QStringLiteral("png");
    else if (suffix == QStringLiteral("bmp")) format = QStringLiteral("bmp");
    else if (suffix == QStringLiteral("jpg") || suffix == QStringLiteral("jpeg"))
        format = QStringLiteral("jpeg");
    else {
        if (error) *error = QStringLiteral("不支持的图像扩展名：%1").arg(suffix);
        return false;
    }

    QImage image;
    if (content == ImageSaveContent::SourcePixels) {
        image = document_->workingBuffer().toQImage();
    } else {
        image = resolveCurrentDisplayedImage();
    }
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
    QSaveFile outFile(path);
    if (!outFile.open(QIODevice::WriteOnly)) {
        if (error) *error = outFile.errorString();
        return false;
    }
    QImageWriter writer(&outFile, format.toLatin1());
    if (!writer.write(image)) {
        outFile.cancelWriting();
        if (error) *error = writer.errorString();
        return false;
    }
    if (!outFile.commit()) {
        if (error) *error = outFile.errorString();
        return false;
    }
    ct::logging::info("image", "导出图像 window={} path={} content={}",
                      id_.toStdString(), path.toStdString(),
                      content == ImageSaveContent::SourcePixels ? "source-lossy" : "display");
    return true;
}

bool ImageWindow::saveImageAs(QString *error) {
    if (error) error->clear();
    if (!canvas_ || !canvas_->hasImage()) {
        if (error) *error = QStringLiteral("没有可保存的图像");
        return false;
    }
    ImageSaveDialog dialog(suggestedSavePath(), originalSourcePath(), this);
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
    const QString meta = document_ ? document_->liveStreamMeta() : QString();
    infoText_ = hasImg
        ? QStringLiteral("%1 × %2 · %3%4")
              .arg(canvas_->imageSize().width())
              .arg(canvas_->imageSize().height())
              .arg(canvas_->formatDescription().section(QStringLiteral("（"), 0, 0).trimmed())
              .arg(meta.isEmpty() ? QString()
                                  : QStringLiteral(" · ") + meta)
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
            const QString txt = (std::abs(st.gamma - 1.0) > 1e-2)
                                    ? QStringLiteral("W %1 / L %2 · γ %3")
                                          .arg(st.width, 0, 'f', 0)
                                          .arg(st.center, 0, 'f', 0)
                                          .arg(st.gamma, 0, 'f', 2)
                                    : QStringLiteral("W %1 / L %2")
                                          .arg(st.width, 0, 'f', 0)
                                          .arg(st.center, 0, 'f', 0);
            if (wlLabel_->text() != txt) wlLabel_->setText(txt);
        }
    }
    syncToolbarToolButtons();
    syncCrosshairControls();
    updateStatusPresentation();
}

void ImageWindow::setErrorStatus(const QString &detail) {
    stopLivePipelineAsync();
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
