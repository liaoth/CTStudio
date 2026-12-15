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
#include <QCoreApplication>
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

// Mouse coordinates and pixel values vary in length. They must not change the
// minimum width of the image window while the user is drawing a measurement.
class ImageWindow::ProbeLabel final : public QLabel {
public:
    explicit ProbeLabel(QWidget *parent) : QLabel(parent) {
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        setTextFormat(Qt::PlainText);
    }

    void setReading(const QString &reading) {
        if (reading_ == reading) return;
        reading_ = reading;
        refresh();
    }

protected:
    void resizeEvent(QResizeEvent *event) override {
        QLabel::resizeEvent(event);
        refresh();
    }

    void changeEvent(QEvent *event) override {
        QLabel::changeEvent(event);
        if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange)
            refresh();
    }

private:
    void refresh() {
        const QString visible = fontMetrics().elidedText(reading_, Qt::ElideRight, contentsRect().width());
        if (text() != visible) setText(visible);
    }
    QString reading_;
};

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
        if (canvas_) canvas_->invalidateOverlay();
        updateStatusPresentation();
    });


    auto addIconAction = [this](const QString &title, const QString &tip,
                                const QString &iconName) {
        auto *action = toolbar_->addAction(title);
        action->setToolTip(tip);
        IconManager::instance().bind(action, iconName, 20);
        return action;
    };

    openAction_ = addIconAction(QCoreApplication::translate("CtStudio", "Open"),
        QCoreApplication::translate("CtStudio", "Open image (replace image in this window)"), QStringLiteral("open"));
    connect(openAction_, &QAction::triggered, this, [this]() { openFileDialog(); });

    auto *panAction = addIconAction(QCoreApplication::translate("CtStudio", "Pan"),
        QCoreApplication::translate("CtStudio", "Browse / Pan and select control points (Esc)"), QStringLiteral("hand_draw"));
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

    auto *zoomIn = addIconAction(QCoreApplication::translate("CtStudio", "Zoom In"),
        QCoreApplication::translate("CtStudio", "Zoom in"), QStringLiteral("zoom_in"));
    connect(zoomIn, &QAction::triggered, this, [this]() {
        auto state = canvas_->viewState();
        state.zoom = std::min(64.0, state.zoom * 1.25);
        canvas_->setViewState(state);
    });
    auto *zoomOut = addIconAction(QCoreApplication::translate("CtStudio", "Zoom Out"),
        QCoreApplication::translate("CtStudio", "Zoom out"), QStringLiteral("zoom_out"));
    connect(zoomOut, &QAction::triggered, this, [this]() {
        auto state = canvas_->viewState();
        state.zoom = std::max(0.02, state.zoom / 1.25);
        canvas_->setViewState(state);
    });

    auto *fitAction = addIconAction(QCoreApplication::translate("CtStudio", "Fit Window"),
        QCoreApplication::translate("CtStudio", "Fit Window"), QStringLiteral("resize_image"));
    connect(fitAction, &QAction::triggered, this, [this]() {
        canvas_->fitToWindow();
        updateStatus();
    });

    auto *actualAction = addIconAction(QStringLiteral("1:1"),
        QCoreApplication::translate("CtStudio", "Original pixel ratio (1:1)"), QStringLiteral("full_screen_maximize"));
    connect(actualAction, &QAction::triggered, this, [this]() {
        canvas_->actualSize();
        updateStatus();
    });

    toolbar_->addSeparator();
    auto *wlPanelAction = addIconAction(QCoreApplication::translate("CtStudio", "Window/Level"),
        QCoreApplication::translate("CtStudio", "Open Window/Level and Histogram Mapping panel"), QStringLiteral("data_histogram"));
    connect(wlPanelAction, &QAction::triggered, this, [this]() {
        if (onWindowLevelPanelRequested) onWindowLevelPanelRequested();
    });

    auto *autoWlAction = addIconAction(QCoreApplication::translate("CtStudio", "Auto W/L"),
        QCoreApplication::translate("CtStudio", "Auto-stretch Window/Level by configured percentiles (avoiding defective pixel extremes)"),
        QStringLiteral("wand"));
    connect(autoWlAction, &QAction::triggered, this, [this]() {
        if (canvas_) {
            const auto &s = AppSettings::instance();
            canvas_->autoWindowLevel(s.autoWlLowPercent() / 100.0, s.autoWlHighPercent() / 100.0);
            updateStatus();
        }
    });

    rangePresetBtn_ = new QToolButton(toolbar_);
    rangePresetBtn_->setObjectName(QStringLiteral("ImageRangePresetButton"));
    rangePresetBtn_->setPopupMode(QToolButton::MenuButtonPopup);
    rangePresetBtn_->setToolTip(QCoreApplication::translate(
        "CtStudio", "Reset W/L or switch display range preset (Full Type / Actual / Percentile / Sequence)"));
    IconManager::instance().bind(rangePresetBtn_, QStringLiteral("brightness_high"), 20);
    auto *rangeMenu = new QMenu(rangePresetBtn_);
    rangeMenu->addAction(QCoreApplication::translate("CtStudio", "Full Type Range"), this, [this]() {
        resetWindowLevel();
        updateStatus();
    });
    rangeMenu->addAction(QCoreApplication::translate("CtStudio", "Actual Finite Range"), this, [this]() {
        if (canvas_) {
            canvas_->autoWindowLevelMinMax();
            updateStatus();
        }
    });
    rangeMenu->addAction(QCoreApplication::translate("CtStudio", "Percentile Range"), this, [this]() {
        if (canvas_) {
            const auto &s = AppSettings::instance();
            canvas_->autoWindowLevel(s.autoWlLowPercent() / 100.0, s.autoWlHighPercent() / 100.0);
            updateStatus();
        }
    });
    rangeMenu->addAction(QCoreApplication::translate("CtStudio", "Sequence Unified Range"), this, [this]() {
        if (canvas_ && onSequenceRangeRequested) {
            if (auto range = onSequenceRangeRequested(this)) {
                canvas_->applyWindowLevelSequenceRange(range->first, range->second);
                updateStatus();
            }
        } else if (canvas_) {
            canvas_->autoWindowLevelMinMax();
            updateStatus();
        }
    });
    rangePresetBtn_->setMenu(rangeMenu);
    connect(rangePresetBtn_, &QToolButton::clicked, this, [this]() { resetWindowLevel(); });
    toolbar_->addWidget(rangePresetBtn_);

    calUnitBtn_ = new QToolButton(toolbar_);
    calUnitBtn_->setObjectName(QStringLiteral("ImageCalibratedUnitButton"));
    calUnitBtn_->setCheckable(true);
    calUnitBtn_->setEnabled(false);
    calUnitBtn_->setToolTip(QCoreApplication::translate(
        "CtStudio", "Toggle raw stored values vs DICOM/NIfTI calibrated values (Rescale Slope/Intercept)"));
    IconManager::instance().bind(calUnitBtn_, QStringLiteral("ruler"), 18);
    toolbar_->addWidget(calUnitBtn_);
    connect(calUnitBtn_, &QToolButton::toggled, this, [this](bool on) {
        if (canvas_) {
            canvas_->setUseCalibratedDisplay(on);
            updateStatus();
        }
    });

    invert_ = new QToolButton(toolbar_);
    invert_->setObjectName(QStringLiteral("ImageInvertButton"));
    invert_->setCheckable(true);
    invert_->setToolTip(QCoreApplication::translate("CtStudio", "Invert display (display only, source pixels untouched)"));
    IconManager::instance().bind(invert_, QStringLiteral("color"), 20);
    toolbar_->addWidget(invert_);
    connect(invert_, &QToolButton::toggled, this, [this](bool) { applyInvert(); });

    histToggle_ = new QToolButton(toolbar_);
    histToggle_->setObjectName(QStringLiteral("ImageHistogramButton"));
    histToggle_->setCheckable(true);
    histToggle_->setToolTip(QCoreApplication::translate("CtStudio", "Show/hide live grayscale histogram, mean/std-dev and saturation statistics"));
    IconManager::instance().bind(histToggle_, QStringLiteral("text_bullet_list"), 20);
    toolbar_->addWidget(histToggle_);
    connect(histToggle_, &QToolButton::toggled, this, [this](bool on) {
        if (canvas_) canvas_->setHistogramOverlayVisible(on);
    });

    compareRawBtn_ = new QToolButton(toolbar_);
    compareRawBtn_->setObjectName(QStringLiteral("ImageCompareRawButton"));
    compareRawBtn_->setCheckable(true);
    compareRawBtn_->setEnabled(false);
    compareRawBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Instant comparison between raw and filtered image"));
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
    crosshairBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Image crosshair focus (drag intersection or Alt+Click to position; use dropdown to configure width/color/style)"));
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
    addToolModeBtn(ImageCanvas::ToolMode::Line, QCoreApplication::translate("CtStudio", "Line Measurement"),
                   QCoreApplication::translate("CtStudio", "Line distance measurement (supports subpixel auto-edge detection)"), QStringLiteral("ruler"));
    addToolModeBtn(ImageCanvas::ToolMode::Profile, QCoreApplication::translate("CtStudio", "Grayscale Profile"),
                   QCoreApplication::translate("CtStudio", "Draw grayscale profile line and inspect intensity curve"), QStringLiteral("data_line"));
    addToolModeBtn(ImageCanvas::ToolMode::Angle, QCoreApplication::translate("CtStudio", "Angle Measurement"),
                   QCoreApplication::translate("CtStudio", "Three-point angle measurement"), QStringLiteral("triangle"));
    addToolModeBtn(ImageCanvas::ToolMode::Circle, QCoreApplication::translate("CtStudio", "Circle Measurement"),
                   QCoreApplication::translate("CtStudio", "Center-radius circle measurement"), QStringLiteral("circle"));
    addToolModeBtn(ImageCanvas::ToolMode::Ellipse, QCoreApplication::translate("CtStudio", "Ellipse Measurement"),
                   QCoreApplication::translate("CtStudio", "Ellipse ROI measurement (hold Shift for circle)"), QStringLiteral("oval"));
    addToolModeBtn(ImageCanvas::ToolMode::Rectangle, QCoreApplication::translate("CtStudio", "Rectangle Measurement"),
                   QCoreApplication::translate("CtStudio", "Rectangle ROI measurement and intensity statistics"), QStringLiteral("rectangle_landscape"));
    addToolModeBtn(ImageCanvas::ToolMode::Polygon, QCoreApplication::translate("CtStudio", "Polygon Measurement"),
                   QCoreApplication::translate("CtStudio", "Polygon ROI measurement (double-click or Enter to close)"), QStringLiteral("pentagon"));

    auto *spacer = new QWidget(toolbar_);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    toolbar_->addWidget(spacer);

    focusAction_ = addIconAction(QCoreApplication::translate("CtStudio", "Focus Image"),
        QCoreApplication::translate("CtStudio", "Focus current image / restore split view (or double-click tab)"),
        QStringLiteral("arrow_maximize"));
    connect(focusAction_, &QAction::triggered, this, [this]() {
        if (onFocusRequested) onFocusRequested();
    });

    if (auto *extBtn = toolbar_->findChild<QToolButton *>(QStringLiteral("qt_toolbar_ext_button"))) {
        extBtn->setToolTip(QCoreApplication::translate("CtStudio", "Show more tools"));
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
    auto *rows = new QVBoxLayout(statusBar);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(0);
    auto *nativeInfo = new QLabel(statusBar);
    nativeInfo->setObjectName(QStringLiteral("NativeImageInfo"));
    nativeInfo->setContentsMargins(8, 2, 8, 0);
    nativeInfo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    nativeInfo->setTextInteractionFlags(Qt::TextSelectableByMouse);
    nativeInfo->hide();
    rows->addWidget(nativeInfo);
    auto *statusLayout = new QHBoxLayout;
    rows->addLayout(statusLayout);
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
    probeLabel_ = new ProbeLabel(statusBar);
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
    auto *xLbl = new QLabel(QCoreApplication::translate("CtStudio", "X"), crosshairBar_);
    xLbl->setObjectName(QStringLiteral("ImageInfo"));
    xLbl->setToolTip(QCoreApplication::translate("CtStudio", "Crosshair X"));
    xLbl->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    crosshairXSpin_ = new QSpinBox(crosshairBar_);
    crosshairXSpin_->setObjectName(QStringLiteral("ImageCrosshairSpin"));
    crosshairXSpin_->setRange(0, 32768);
    auto *yLbl = new QLabel(QStringLiteral("Y"), crosshairBar_);
    yLbl->setObjectName(QStringLiteral("ImageInfo"));
    yLbl->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    crosshairYSpin_ = new QSpinBox(crosshairBar_);
    crosshairYSpin_->setObjectName(QStringLiteral("ImageCrosshairSpin"));
    crosshairYSpin_->setRange(0, 32768);
    auto *centerBtn = new QToolButton(crosshairBar_);
    centerBtn->setObjectName(QStringLiteral("ImageCrosshairCenterBtn"));
    centerBtn->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    centerBtn->setText(QCoreApplication::translate("CtStudio", "Center"));
    centerBtn->setMinimumWidth(centerBtn->fontMetrics().horizontalAdvance(centerBtn->text()) + 20);
    centerBtn->setToolTip(QCoreApplication::translate("CtStudio", "Reset crosshair focus to image center"));
    chLay->addWidget(xLbl);
    chLay->addWidget(crosshairXSpin_);
    chLay->addWidget(yLbl);
    chLay->addWidget(crosshairYSpin_);
    chLay->addWidget(centerBtn);
    crosshairBar_->setVisible(false);
    statusLayout->addWidget(crosshairBar_);

    statusLayout->addWidget(probeLabel_, 1);

    fullStatusVisible_ = AppSettings::instance().showFullImageStatus();
    if (canvas_) canvas_->setCompactProbeReadout(!fullStatusVisible_);
    statusDetailBtn_ = new QToolButton(statusBar);
    statusDetailBtn_->setObjectName(QStringLiteral("ImageStatusDetailToggle"));
    statusDetailBtn_->setCheckable(true);
    statusDetailBtn_->setChecked(fullStatusVisible_);
    statusDetailBtn_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    statusDetailBtn_->setIconSize(QSize(13, 13));
    IconManager::instance().bind(statusDetailBtn_, QStringLiteral("document_bullet_list"), 13);
    statusDetailBtn_->setText(fullStatusVisible_
                                  ? QCoreApplication::translate("CtStudio", "Brief")
                                  : QCoreApplication::translate("CtStudio", "Full Info"));
    statusDetailBtn_->setToolTip(QCoreApplication::translate(
        "CtStudio", "Toggle full image info (data type, valid bits, range, W/L, calibrated & screen values)"));
    connect(statusDetailBtn_, &QToolButton::toggled, this, [this](bool checked) {
        setFullStatusVisible(checked, /*persistSetting=*/!embeddedPreviewMode_);
    });
    statusLayout->addWidget(statusDetailBtn_);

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
    if (hasImage() && cfg.enabled) {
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
    updateStatusPresentation();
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

    auto *styleMenu = menu->addMenu(QCoreApplication::translate("CtStudio", "Style"));
    const QList<QPair<QString, Qt::PenStyle>> styles = {
        {QCoreApplication::translate("CtStudio", "Solid"), Qt::SolidLine},
        {QCoreApplication::translate("CtStudio", "Dashed"), Qt::DashLine},
        {QCoreApplication::translate("CtStudio", "Dash-Dot"), Qt::DashDotLine}
    };
    for (const auto &[label, penStyle] : styles) {
        styleMenu->addAction(label, this, [this, penStyle, applyAndSave]() {
            if (!canvas_) return;
            const auto cfg = canvas_->crosshairConfig();
            applyAndSave(cfg.color, cfg.lineWidth, penStyle, cfg.opacity, cfg.centerGap, cfg.showCoords);
        });
    }

    auto *widthMenu = menu->addMenu(QCoreApplication::translate("CtStudio", "Width"));
    for (int w = 1; w <= 5; ++w) {
        widthMenu->addAction(QStringLiteral("%1 px").arg(w), this, [this, w, applyAndSave]() {
            if (!canvas_) return;
            const auto cfg = canvas_->crosshairConfig();
            applyAndSave(cfg.color, w, cfg.lineStyle, cfg.opacity, cfg.centerGap, cfg.showCoords);
        });
    }

    auto *colorMenu = menu->addMenu(QCoreApplication::translate("CtStudio", "Color"));
    const QList<QPair<QString, QString>> presets = {
        {QCoreApplication::translate("CtStudio", "Emerald"), QStringLiteral("#00E5A0")},
        {QCoreApplication::translate("CtStudio", "Bright Cyan"), QStringLiteral("#38BDF8")},
        {QCoreApplication::translate("CtStudio", "Warning Yellow"), QStringLiteral("#FACC15")},
        {QCoreApplication::translate("CtStudio", "Vermilion"), QStringLiteral("#F87171")},
        {QCoreApplication::translate("CtStudio", "Pure White"), QStringLiteral("#FFFFFF")}
    };
    for (const auto &[name, hex] : presets) {
        colorMenu->addAction(name, this, [this, hex, applyAndSave]() {
            if (!canvas_) return;
            const auto cfg = canvas_->crosshairConfig();
            applyAndSave(QColor(hex), cfg.lineWidth, cfg.lineStyle, cfg.opacity, cfg.centerGap, cfg.showCoords);
        });
    }
    colorMenu->addSeparator();
    colorMenu->addAction(QCoreApplication::translate("CtStudio", "Custom Color..."), this, [this, applyAndSave]() {
        if (!canvas_) return;
        const auto cfg = canvas_->crosshairConfig();
        const QColor picked = QColorDialog::getColor(cfg.color, this, QCoreApplication::translate("CtStudio", "Select Crosshair Focus Color"));
        if (picked.isValid()) {
            applyAndSave(picked, cfg.lineWidth, cfg.lineStyle, cfg.opacity, cfg.centerGap, cfg.showCoords);
        }
    });

    menu->addSeparator();
    menu->addAction(QCoreApplication::translate("CtStudio", "Reset to Image Center"), this, [this]() {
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

void ImageWindow::setFullStatusVisible(bool full, bool persistSetting) {
    fullStatusVisible_ = full;
    if (canvas_) canvas_->setCompactProbeReadout(!full);
    if (statusDetailBtn_) {
        const QSignalBlocker block(statusDetailBtn_);
        statusDetailBtn_->setChecked(full);
        statusDetailBtn_->setText(full
                                      ? QCoreApplication::translate("CtStudio", "Brief")
                                      : QCoreApplication::translate("CtStudio", "Full Info"));
    }
    if (persistSetting) {
        AppSettings::instance().setShowFullImageStatus(full);
        AppSettings::instance().save();
    }
    probeText_.clear();
    updateStatus();
}

void ImageWindow::setEmbeddedPreviewMode(bool embedded) {
    embeddedPreviewMode_ = embedded;
    if (openAction_) openAction_->setVisible(!embedded);
    if (focusAction_) focusAction_->setVisible(!embedded);
    setAcceptDrops(!embedded);
}

void ImageWindow::updateStatusPresentation() {
    if (!infoLabel_ || !probeLabel_) return;
    const int available = width();
    const bool showCrosshairBar = hasImage() && canvas_ && canvas_->crosshairConfig().enabled && available >= 620;
    if (crosshairBar_ && crosshairBar_->isVisible() != showCrosshairBar) {
        crosshairBar_->setVisible(showCrosshairBar);
    }
    const int crosshairW = crosshairBar_ ? (crosshairBar_->sizeHint().width() + 14) : 230;
    const int effectiveW = available - (showCrosshairBar ? crosshairW : 0);

    if (!fullStatusVisible_) {
        if (auto *nativeInfo = infoLabel_->parentWidget()->findChild<QLabel *>(QStringLiteral("NativeImageInfo"))) {
            if (nativeInfo->isVisible()) nativeInfo->setVisible(false);
        }
        if (wlLabel_ && wlLabel_->isVisible()) wlLabel_->setVisible(false);
        if (satLabel_ && satLabel_->isVisible()) satLabel_->setVisible(false);
        const QString resInfo = hasImage()
                                    ? QStringLiteral("%1 × %2")
                                          .arg(canvas_->imageSize().width())
                                          .arg(canvas_->imageSize().height())
                                    : infoText_;
        if (!infoLabel_->isVisible()) infoLabel_->setVisible(true);
        if (infoLabel_->text() != resInfo) infoLabel_->setText(resInfo);
        const QString probe = probeText_.isEmpty() && hasImage()
                                  ? QCoreApplication::translate("CtStudio", "Pixel —")
                                  : probeText_;
        probeLabel_->setReading(probe);
        if (probeLabel_->toolTip() != probeText_) probeLabel_->setToolTip(probeText_);
        return;
    }

    QString info = infoText_;
    if (hasImage() && effectiveW < 480)
        info = QStringLiteral("%1×%2")
                   .arg(canvas_->imageSize().width())
                   .arg(canvas_->imageSize().height());
    if (wlLabel_) {
        const bool showWl = hasImage() && effectiveW >= 300;
        if (wlLabel_->isVisible() != showWl) wlLabel_->setVisible(showWl);
    }
    const bool separate = hasImage() && canvas_->activeBuffer().native && effectiveW < 900;
    if (auto *nativeInfo = infoLabel_->parentWidget()->findChild<QLabel *>(QStringLiteral("NativeImageInfo"))) {
        nativeInfo->setVisible(separate);
        if (separate) {
            const auto summary = nativeInfo->fontMetrics().elidedText(infoText_, Qt::ElideRight,
                                                                       qMax(40, available - 20));
            if (nativeInfo->text() != summary) {
                nativeInfo->setText(summary);
                nativeInfo->setToolTip(infoLabel_->toolTip());
            }
        }
    }
    const bool showInfo = !separate && effectiveW >= 240;
    if (infoLabel_->isVisible() != showInfo) infoLabel_->setVisible(showInfo);
    if (hasImage() && canvas_->activeBuffer().native && effectiveW >= 480)
        info = infoLabel_->fontMetrics().elidedText(info, Qt::ElideMiddle, qMax(140, effectiveW - 410));
    if (infoLabel_->text() != info) infoLabel_->setText(info);
    QString probe = probeText_.isEmpty() && hasImage()
                        ? QCoreApplication::translate("CtStudio", "Pixel —") : probeText_;
    if (effectiveW < 400 && !probe.isEmpty())
        probe = probe.section(QStringLiteral(" · "), 0, 0).remove(QCoreApplication::translate("CtStudio", "Pixel "));
    probeLabel_->setReading(probe);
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
              .arg(canvas_->formatDescription()
                       .section(QStringLiteral("（"), 0, 0)
                       .section(QStringLiteral(" ("), 0, 0)
                       .trimmed())
              .arg(meta.isEmpty() ? QString()
                                  : QStringLiteral(" · ") + meta)
        : (hasError_ ? statusError_ : QCoreApplication::translate("CtStudio", "No image opened"));
    const QString fullSummary = (hasImg && canvas_->activeBuffer().native) ? statusText() : QString();
    if (!fullSummary.isEmpty()) {
        infoText_ = fullSummary.section(QStringLiteral(" | "), 0, 4);
        if (infoLabel_->toolTip() != fullSummary) infoLabel_->setToolTip(fullSummary);
    }
    if (calUnitBtn_ && canvas_) {
        const auto d = hasImg ? canvas_->activeBuffer().native : nullptr;
        const bool hasCal = d && d->hasCalibration();
        if (calUnitBtn_->isEnabled() != hasCal) calUnitBtn_->setEnabled(hasCal);
        const bool checked = hasCal && canvas_->useCalibratedDisplay();
        if (calUnitBtn_->isChecked() != checked) {
            const QSignalBlocker block(calUnitBtn_);
            calUnitBtn_->setChecked(checked);
        }
    }
    if (satLabel_ && canvas_) {
        const auto st = canvas_->frameStats();
        const bool saturated = fullStatusVisible_ && hasImg && st.valid && st.saturatedRatio > 0.001;
        satLabel_->setVisible(saturated);
        if (saturated) {
            const QString txt = QCoreApplication::translate("CtStudio", "Sat %1%")
                                    .arg(st.saturatedRatio * 100.0, 0, 'f', 1);
            if (satLabel_->text() != txt) satLabel_->setText(txt);
        }
    }
    if (zoomLabel_) {
        zoomLabel_->setVisible(hasImg);
        if (hasImg) {
            const QString txt = QStringLiteral("%1%")
                                    .arg(canvas_->viewState().zoom * 100.0, 0, 'f', 0);
            if (zoomLabel_->text() != txt) zoomLabel_->setText(txt);
        }
    }
    if (wlLabel_) {
        wlLabel_->setVisible(fullStatusVisible_ && hasImg);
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
            if (!fullSummary.isEmpty()) {
                const QString wlTxt = fullSummary.section(QStringLiteral(" | "), 5);
                if (wlLabel_->text() != wlTxt) wlLabel_->setText(wlTxt);
            } else if (wlLabel_->text() != txt) {
                wlLabel_->setText(txt);
            }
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
