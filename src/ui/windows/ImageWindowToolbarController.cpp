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

} // namespace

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
