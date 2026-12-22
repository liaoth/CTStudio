#include "ui/dialogs/DisplayAnalysisDialogs.h"
#include "i18n/TranslatorLoader.h"

#include "AppSettings.h"
#include "imaging/DisplayPreparationService.h"
#include "imaging/ImageProcessingRuntime.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/ThemeManager.h"
#include "ui/windows/ImageWindow.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QSaveFile>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace ct {

// ============================================================================
// Theme-Aware Interactive 256-Bin Histogram + Draggable W/L Window Widget
// ============================================================================

class HistogramPlotWidget final : public QWidget {
public:
    explicit HistogramPlotWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setMinimumSize(360, 176);
        setMouseTracking(true);
        setCursor(Qt::CrossCursor);
        connect(&theme::Events::instance(), &theme::Events::changed, this, [this]() { update(); });
    }

    double slope = 1.0, intercept = 0.0;
    void setHistogram(const ImageCanvas::DetailedHistogram &hist) {
        hist_ = hist;
        update();
    }
    void setWindowState(double center, double width, double gamma, bool invert) {
        center_ = center;
        width_ = std::max(1e-9, width);
        gamma_ = std::clamp(gamma, 0.05, 10.0);
        invert_ = invert;
        update();
    }
    void setLogScale(bool logScale) {
        logScale_ = logScale;
        update();
    }

    std::function<void(double center, double width)> onWindowDragged;

protected:
    QRectF plotRect() const {
        return QRectF(12.0, 12.0, std::max(10.0, width() - 24.0), std::max(10.0, height() - 32.0));
    }

    double valueToX(double v) const {
        const QRectF r = plotRect();
        const double minV = hist_.valid ? hist_.rangeMin : 0.0;
        const double maxV = hist_.valid ? hist_.rangeMax : 65535.0;
        const double span = std::max(1e-12, maxV - minV);
        const double norm = std::clamp((v - minV) / span, 0.0, 1.0);
        return r.left() + norm * r.width();
    }

    double xToValue(double x) const {
        const QRectF r = plotRect();
        const double minV = hist_.valid ? hist_.rangeMin : 0.0;
        const double maxV = hist_.valid ? hist_.rangeMax : 65535.0;
        const double span = std::max(1e-12, maxV - minV);
        const double norm = std::clamp((x - r.left()) / std::max(1.0, r.width()), 0.0, 1.0);
        return minV + norm * span;
    }

    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const auto &tok = theme::tokens();
        const auto &pal = theme::visualPalette();

        const QRectF frame = rect().adjusted(0.5, 0.5, -0.5, -0.5);
        p.fillRect(frame, theme::isDark() ? pal.canvas : tok.surface);
        p.setPen(QPen(tok.border, 1.0));
        p.drawRoundedRect(frame, 4.0, 4.0);

        const QRectF r = plotRect();

        // Subtle 4x4 grid lines
        QColor gridColor = tok.border;
        gridColor.setAlpha(90);
        p.setPen(QPen(gridColor, 1.0, Qt::DotLine));
        for (int i = 1; i <= 3; ++i) {
            const qreal gx = r.left() + r.width() * i / 4.0;
            const qreal gy = r.top() + r.height() * i / 4.0;
            p.drawLine(QPointF(gx, r.top()), QPointF(gx, r.bottom()));
            p.drawLine(QPointF(r.left(), gy), QPointF(r.right(), gy));
        }

        if (!hist_.valid || hist_.bins.empty()) {
            p.setPen(tok.secondaryText);
            p.drawText(r, Qt::AlignCenter, ct::i18n::tr("No active image histogram"));
            return;
        }

        // Draw histogram bars
        std::uint32_t peak = 1;
        for (const auto c : hist_.bins) peak = std::max(peak, c);
        const double denom = logScale_ ? std::log1p(static_cast<double>(peak))
                                       : static_cast<double>(peak);

        const qreal barW = r.width() / static_cast<double>(hist_.bins.size());
        QColor barColor = tok.accent;
        barColor.setAlpha(180);
        p.setPen(Qt::NoPen);
        p.setBrush(barColor);
        for (std::size_t i = 0; i < hist_.bins.size(); ++i) {
            const double val = logScale_ ? std::log1p(static_cast<double>(hist_.bins[i]))
                                         : static_cast<double>(hist_.bins[i]);
            const double hNorm = (denom > 1e-9) ? (val / denom) : 0.0;
            const qreal bh = hNorm * r.height();
            if (bh > 0.3) {
                p.drawRect(QRectF(r.left() + i * barW, r.bottom() - bh,
                                  std::max<qreal>(1.0, barW), bh));
            }
        }

        // Draw active W/L range shaded band + gamma transfer curve
        const double lowV = center_ - width_ * 0.5;
        const double highV = center_ + width_ * 0.5;
        const double xLow = valueToX(lowV);
        const double xHigh = valueToX(highV);
        const double xMid = valueToX(center_);

        QColor spanFill = tok.accent;
        spanFill.setAlpha(34);
        p.fillRect(QRectF(std::min(xLow, xHigh), r.top(),
                          std::max(1.0, std::abs(xHigh - xLow)), r.height()),
                   spanFill);

        // Gamma / LUT transfer curve
        QPainterPath lutPath;
        const int curveSteps = 96;
        const double minV = hist_.rangeMin;
        const double maxV = hist_.rangeMax;
        const double spanV = std::max(1e-12, maxV - minV);
        const double invW = 1.0 / std::max(1e-9, width_);
        const double invGamma = 1.0 / std::max(0.05, gamma_);
        for (int i = 0; i <= curveSteps; ++i) {
            const double v = minV + spanV * static_cast<double>(i) / curveSteps;
            double m = std::clamp((v - lowV) * invW, 0.0, 1.0);
            if (m > 0.0 && m < 1.0 && std::abs(gamma_ - 1.0) > 1e-4) {
                m = std::pow(m, invGamma);
            }
            if (invert_) m = 1.0 - m;
            const QPointF pt(r.left() + r.width() * static_cast<double>(i) / curveSteps,
                             r.bottom() - m * r.height());
            if (i == 0) lutPath.moveTo(pt);
            else lutPath.lineTo(pt);
        }
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(tok.warning, 1.8));
        p.drawPath(lutPath);

        // Draggable Low / Center / High vertical handles
        p.setPen(QPen(tok.ready, 1.5, Qt::DashLine));
        p.drawLine(QPointF(xLow, r.top()), QPointF(xLow, r.bottom()));
        p.drawLine(QPointF(xHigh, r.top()), QPointF(xHigh, r.bottom()));
        p.setPen(QPen(tok.accent, 1.8));
        p.drawLine(QPointF(xMid, r.top()), QPointF(xMid, r.bottom()));

        // Axis ticks (0%, 25%, 50%, 75%, 100%) — keep endpoints strictly inside plotRect
        QFont f(QStringLiteral("Cascadia Mono"));
        f.setPointSizeF(8.0);
        p.setFont(f);
        p.setPen(tok.secondaryText);
        for (int i = 0; i <= 4; ++i) {
            const double tv = minV + spanV * i / 4.0;
            const qreal tx = r.left() + r.width() * i / 4.0;
            const QString label = QString::number(tv * slope + intercept, 'g', 7);
            const QRectF tr = (i == 0)
                                  ? QRectF(r.left(), r.bottom() + 2.0, 64.0, 16.0)
                                  : (i == 4)
                                        ? QRectF(r.right() - 64.0, r.bottom() + 2.0, 64.0, 16.0)
                                        : QRectF(tx - 32.0, r.bottom() + 2.0, 64.0, 16.0);
            const Qt::Alignment al = (i == 0) ? Qt::AlignLeft : (i == 4 ? Qt::AlignRight : Qt::AlignHCenter);
            p.drawText(tr, al | Qt::AlignVCenter, label);
        }
    }

    void mousePressEvent(QMouseEvent *event) override {
        if (event->button() != Qt::LeftButton || !hist_.valid) return;
        const double x = event->position().x();
        const double xLow = valueToX(center_ - width_ * 0.5);
        const double xHigh = valueToX(center_ + width_ * 0.5);
        const double xMid = valueToX(center_);
        const double dLow = std::abs(x - xLow);
        const double dHigh = std::abs(x - xHigh);
        const double dMid = std::abs(x - xMid);
        if (dLow <= 10.0 && dLow <= dHigh && dLow <= dMid) dragMode_ = DragLow;
        else if (dHigh <= 10.0 && dHigh <= dMid) dragMode_ = DragHigh;
        else dragMode_ = DragCenter;
        dragStartVal_ = xToValue(x);
        dragStartCenter_ = center_;
        dragStartLow_ = center_ - width_ * 0.5;
        dragStartHigh_ = center_ + width_ * 0.5;
        event->accept();
    }

    void mouseMoveEvent(QMouseEvent *event) override {
        if (dragMode_ == DragNone || !hist_.valid) return;
        const double curVal = xToValue(event->position().x());
        const double minV = hist_.rangeMin;
        const double maxV = hist_.rangeMax;
        const double minStep = std::max(1e-6, (maxV - minV) * 1e-4);
        double newC = center_;
        double newW = width_;
        if (dragMode_ == DragLow) {
            const double lo = std::clamp(curVal, minV, dragStartHigh_ - minStep);
            newW = std::max(minStep, dragStartHigh_ - lo);
            newC = 0.5 * (lo + dragStartHigh_);
        } else if (dragMode_ == DragHigh) {
            const double hi = std::clamp(curVal, dragStartLow_ + minStep, maxV);
            newW = std::max(minStep, hi - dragStartLow_);
            newC = 0.5 * (dragStartLow_ + hi);
        } else {
            newC = std::clamp(dragStartCenter_ + (curVal - dragStartVal_), minV, maxV);
        }
        center_ = newC;
        width_ = newW;
        update();
        if (onWindowDragged) onWindowDragged(newC, newW);
        event->accept();
    }

    void mouseReleaseEvent(QMouseEvent *event) override {
        if (event->button() == Qt::LeftButton) {
            dragMode_ = DragNone;
            event->accept();
        }
    }

private:
    enum DragMode { DragNone, DragLow, DragHigh, DragCenter };
    ImageCanvas::DetailedHistogram hist_;
    double center_ = 32768.0;
    double width_ = 65536.0;
    double gamma_ = 1.0;
    bool invert_ = false;
    bool logScale_ = true;
    DragMode dragMode_ = DragNone;
    double dragStartVal_ = 0.0;
    double dragStartCenter_ = 0.0;
    double dragStartLow_ = 0.0;
    double dragStartHigh_ = 0.0;
};

// ============================================================================
// WindowLevelHistogramDialog
// ============================================================================

WindowLevelHistogramDialog::WindowLevelHistogramDialog(
    std::function<ImageWindow *()> activeWindowGetter, QWidget *parent)
    : QWidget(parent),
      activeWindowGetter_(std::move(activeWindowGetter)) {
    setObjectName(QStringLiteral("WindowLevelHistogramDialog"));
    setWindowTitle(ct::i18n::tr("Window/Level"));
    setMinimumWidth(340);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *headRow = new QHBoxLayout;
    auto *title = new QLabel(ct::i18n::tr("Display Mapping & Histogram"), this);
    title->setObjectName(QStringLiteral("PanelTitle"));
    targetWindowLabel_ = new QLabel(ct::i18n::tr("No active image"), this);
    targetWindowLabel_->setObjectName(QStringLiteral("PanelBadge"));
    headRow->addWidget(title, 1);
    headRow->addWidget(targetWindowLabel_);
    root->addLayout(headRow);

    auto *histCard = new QFrame(this);
    histCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *hcLay = new QVBoxLayout(histCard);
    ui::bindStandardLayout(hcLay, false);

    auto *optRow = new QHBoxLayout;
    logScaleCheck_ = new QCheckBox(ct::i18n::tr("Log Y-Axis"), histCard);
    logScaleCheck_->setChecked(true);
    roiScopeCheck_ = new QCheckBox(ct::i18n::tr("Selected ROI Only"), histCard);
    statsSummaryLabel_ = new QLabel(ct::i18n::tr("Ready"), histCard);
    statsSummaryLabel_->setObjectName(QStringLiteral("PanelNote"));
    statsSummaryLabel_->setWordWrap(true);
    optRow->addWidget(logScaleCheck_);
    calibrated_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Calibrated values"), histCard);
    optRow->addWidget(calibrated_);
    connect(calibrated_, &QCheckBox::toggled, this, [this](bool on) {
        if (syncingUi_) return;
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr; win && win->canvas()) {
            win->canvas()->setUseCalibratedDisplay(on);
        }
        lastHistBufferId_ = 0;
        syncFromActiveWindow();
    });
    optRow->addWidget(roiScopeCheck_);
    optRow->addStretch(1);
    hcLay->addLayout(optRow);

    plot_ = new HistogramPlotWidget(histCard);
    plot_->setToolTip(ct::i18n::tr("Drag the green min/max dashed lines or purple center line on the histogram to adjust W/L live"));
    hcLay->addWidget(plot_);
    hcLay->addWidget(statsSummaryLabel_);
    root->addWidget(histCard);

    // Numeric & slider controls for W / L / Gamma / Invert
    auto *ctrlCard = new QFrame(this);
    ctrlCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *grid = new QGridLayout(ctrlCard);
    ui::bindStandardLayout(grid, false);

    centerSlider_ = new QSlider(Qt::Horizontal, ctrlCard);
    centerSlider_->setRange(0, 65535);
    centerSpin_ = new QDoubleSpinBox(ctrlCard);
    centerSpin_->setRange(0.0, 65535.0);
    centerSpin_->setDecimals(1);
    centerSpin_->setMinimumWidth(92);

    widthSlider_ = new QSlider(Qt::Horizontal, ctrlCard);
    widthSlider_->setRange(1, 65536);
    widthSpin_ = new QDoubleSpinBox(ctrlCard);
    widthSpin_->setRange(1.0, 262144.0);
    widthSpin_->setDecimals(1);
    widthSpin_->setMinimumWidth(92);

    gammaSlider_ = new QSlider(Qt::Horizontal, ctrlCard);
    gammaSlider_->setRange(10, 500); // 0.10 .. 5.00
    gammaSlider_->setValue(100);
    gammaSpin_ = new QDoubleSpinBox(ctrlCard);
    gammaSpin_->setRange(0.10, 5.00);
    gammaSpin_->setSingleStep(0.05);
    gammaSpin_->setDecimals(2);
    gammaSpin_->setValue(1.00);
    gammaSpin_->setMinimumWidth(92);

    grid->addWidget(new QLabel(ct::i18n::tr("Level (L):"), ctrlCard), 0, 0);
    grid->addWidget(centerSlider_, 0, 1);
    grid->addWidget(centerSpin_, 0, 2);
    grid->addWidget(new QLabel(ct::i18n::tr("Width (W):"), ctrlCard), 1, 0);
    grid->addWidget(widthSlider_, 1, 1);
    grid->addWidget(widthSpin_, 1, 2);
    grid->addWidget(new QLabel(QStringLiteral("Gamma (γ)："), ctrlCard), 2, 0);
    grid->addWidget(gammaSlider_, 2, 1);
    grid->addWidget(gammaSpin_, 2, 2);

    auto *extraRow = new QHBoxLayout;
    invertCheck_ = new QCheckBox(ct::i18n::tr("Invert display (non-destructive LUT)"), ctrlCard);
    quickPresetCombo_ = new QComboBox(ctrlCard);
    quickPresetCombo_->addItem(QCoreApplication::translate("CtStudio", "Quick display presets…"), QString());
    quickPresetCombo_->addItem(QCoreApplication::translate("CtStudio", "Full Type Range (γ=1.0)"), QStringLiteral("full"));
    quickPresetCombo_->addItem(QCoreApplication::translate("CtStudio", "Actual Data Range (Min–Max)"), QStringLiteral("actual"));
    quickPresetCombo_->addItem(QCoreApplication::translate("CtStudio", "High Contrast 2%–98%"), QStringLiteral("high_contrast"));
    quickPresetCombo_->addItem(QCoreApplication::translate("CtStudio", "Sequence Unified Range"), QStringLiteral("sequence"));
    quickPresetCombo_->addItem(QCoreApplication::translate("CtStudio", "Dark detail boost (γ=1.6)"), QStringLiteral("dark_detail"));
    quickPresetCombo_->addItem(QCoreApplication::translate("CtStudio", "Thick-wall highlight (γ=0.6)"), QStringLiteral("bright_pen"));
    extraRow->addWidget(invertCheck_);
    extraRow->addStretch(1);
    extraRow->addWidget(quickPresetCombo_);
    grid->addLayout(extraRow, 3, 0, 1, 3);
    root->addWidget(ctrlCard);

    // Auto Window/Level toolbar (Percentile / Min-Max / ROI / Reset)
    auto *autoCard = new QFrame(this);
    autoCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *autoLay = new QVBoxLayout(autoCard);
    ui::bindStandardLayout(autoLay, false);

    auto *pctRow = new QHBoxLayout;
    lowPctSpin_ = new QDoubleSpinBox(autoCard);
    lowPctSpin_->setRange(0.0, 25.0);
    lowPctSpin_->setDecimals(2);
    lowPctSpin_->setValue(0.50);
    lowPctSpin_->setSuffix(QStringLiteral(" %"));
    highPctSpin_ = new QDoubleSpinBox(autoCard);
    highPctSpin_->setRange(75.0, 100.0);
    highPctSpin_->setDecimals(2);
    highPctSpin_->setValue(99.50);
    highPctSpin_->setSuffix(QStringLiteral(" %"));
    pctRow->addWidget(new QLabel(ct::i18n::tr("Auto W/L clip range:"), autoCard));
    pctRow->addWidget(lowPctSpin_);
    pctRow->addWidget(new QLabel(QStringLiteral("—"), autoCard));
    pctRow->addWidget(highPctSpin_);
    pctRow->addStretch(1);
    autoLay->addLayout(pctRow);

    auto *btnRow = new QHBoxLayout;
    auto *autoPctBtn = new QPushButton(ct::i18n::tr("Percentile Auto W/L"), autoCard);
    autoPctBtn->setProperty("variant", QStringLiteral("primary"));
    auto *autoMinMaxBtn = new QPushButton(ct::i18n::tr("Min–Max Stretch"), autoCard);
    autoMinMaxBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *autoRoiBtn = new QPushButton(ct::i18n::tr("Selected ROI Auto W/L"), autoCard);
    autoRoiBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *resetBtn = new QPushButton(ct::i18n::tr("Reset"), autoCard);
    resetBtn->setProperty("variant", QStringLiteral("secondary"));
    btnRow->addWidget(autoPctBtn);
    btnRow->addWidget(autoMinMaxBtn);
    btnRow->addWidget(autoRoiBtn);
    btnRow->addWidget(resetBtn);
    autoLay->addLayout(btnRow);
    root->addWidget(autoCard);

    // Wire interactive signals (sliders normalized to [0..10000] over [sliderMin_, sliderMax_])
    auto valToSlider = [this](double rawV) -> int {
        const double span = std::max(1e-12, sliderMax_ - sliderMin_);
        const double norm = std::clamp((rawV - sliderMin_) / span, 0.0, 1.0);
        return static_cast<int>(std::lround(norm * 10000.0));
    };
    auto sliderToVal = [this](int pos) -> double {
        const double span = std::max(1e-12, sliderMax_ - sliderMin_);
        return sliderMin_ + (static_cast<double>(pos) / 10000.0) * span;
    };
    auto widthToSlider = [this](double rawW) -> int {
        const double span = std::max(1e-12, sliderMax_ - sliderMin_);
        const double norm = std::clamp(rawW / span, 0.0, 1.0);
        return std::clamp(static_cast<int>(std::lround(norm * 10000.0)), 1, 10000);
    };
    auto sliderToWidth = [this](int pos) -> double {
        const double span = std::max(1e-12, sliderMax_ - sliderMin_);
        return std::max(1e-6, (static_cast<double>(pos) / 10000.0) * span);
    };

    plot_->onWindowDragged = [this, valToSlider, widthToSlider](double c, double w) {
        if (syncingUi_) return;
        syncingUi_ = true;
        centerSpin_->setValue(c * slope_ + intercept_);
        centerSlider_->setValue(valToSlider(c));
        widthSpin_->setValue(w * std::abs(slope_));
        widthSlider_->setValue(widthToSlider(w));
        syncingUi_ = false;
        applyControlsToWindow();
    };

    connect(logScaleCheck_, &QCheckBox::toggled, this, [this](bool on) {
        plot_->setLogScale(on);
    });
    connect(roiScopeCheck_, &QCheckBox::toggled, this, [this](bool) {
        updateHistogramPlot();
    });
    connect(centerSlider_, &QSlider::valueChanged, this, [this, sliderToVal](int v) {
        if (syncingUi_) return;
        syncingUi_ = true;
        centerSpin_->setValue(sliderToVal(v) * slope_ + intercept_);
        syncingUi_ = false;
        applyControlsToWindow();
    });
    connect(centerSpin_, &QDoubleSpinBox::valueChanged, this, [this, valToSlider](double v) {
        if (syncingUi_) return;
        syncingUi_ = true;
        const double rawC = (std::abs(slope_) > 1e-15) ? ((v - intercept_) / slope_) : v;
        centerSlider_->setValue(valToSlider(rawC));
        syncingUi_ = false;
        applyControlsToWindow();
    });
    connect(widthSlider_, &QSlider::valueChanged, this, [this, sliderToWidth](int v) {
        if (syncingUi_) return;
        syncingUi_ = true;
        widthSpin_->setValue(sliderToWidth(v) * std::abs(slope_));
        syncingUi_ = false;
        applyControlsToWindow();
    });
    connect(widthSpin_, &QDoubleSpinBox::valueChanged, this, [this, widthToSlider](double v) {
        if (syncingUi_) return;
        syncingUi_ = true;
        const double rawW = (std::abs(slope_) > 1e-15) ? (v / std::abs(slope_)) : v;
        widthSlider_->setValue(widthToSlider(rawW));
        syncingUi_ = false;
        applyControlsToWindow();
    });
    connect(gammaSlider_, &QSlider::valueChanged, this, [this](int v) {
        if (syncingUi_) return;
        syncingUi_ = true;
        gammaSpin_->setValue(v / 100.0);
        syncingUi_ = false;
        applyControlsToWindow();
    });
    connect(gammaSpin_, &QDoubleSpinBox::valueChanged, this, [this](double v) {
        if (syncingUi_) return;
        syncingUi_ = true;
        gammaSlider_->setValue(std::clamp(static_cast<int>(std::lround(v * 100.0)), 10, 500));
        syncingUi_ = false;
        applyControlsToWindow();
    });
    connect(invertCheck_, &QCheckBox::toggled, this, [this](bool) {
        if (!syncingUi_) applyControlsToWindow();
    });

    connect(autoPctBtn, &QPushButton::clicked, this, [this]() {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win || !win->canvas() || !win->hasImage()) return;
        win->canvas()->autoWindowLevel(lowPctSpin_->value() * 0.01, highPctSpin_->value() * 0.01);
        syncFromActiveWindow();
    });
    connect(autoMinMaxBtn, &QPushButton::clicked, this, [this]() {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win || !win->canvas() || !win->hasImage()) return;
        win->canvas()->autoWindowLevelMinMax();
        syncFromActiveWindow();
    });
    connect(autoRoiBtn, &QPushButton::clicked, this, [this]() {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win || !win->canvas() || !win->hasImage()) return;
        if (!win->canvas()->autoWindowLevelFromSelectedRoi(lowPctSpin_->value() * 0.01, highPctSpin_->value() * 0.01)) {
            if (onStatusFeedback) onStatusFeedback(ct::i18n::tr("Please draw and select an area ROI on the current image first"), true);
            return;
        }
        syncFromActiveWindow();
        if (onStatusFeedback) onStatusFeedback(ct::i18n::tr("Adjusted W/L automatically to the selected ROI dynamic range"), false);
    });
    connect(resetBtn, &QPushButton::clicked, this, [this]() {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win || !win->canvas() || !win->hasImage()) return;
        win->canvas()->applyWindowLevelFullTypeRange();
        const auto st = win->canvas()->viewState();
        const double defGamma = std::clamp(AppSettings::instance().defaultGamma(), 0.05, 10.0);
        win->canvas()->applyWindowLevel(st.center, st.width, defGamma, false);
        syncFromActiveWindow();
    });
    connect(quickPresetCombo_, &QComboBox::currentIndexChanged, this, [this](int idx) {
        if (idx <= 0) return;
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        const QString key = quickPresetCombo_->currentData().toString();
        const QSignalBlocker block(quickPresetCombo_);
        quickPresetCombo_->setCurrentIndex(0);
        if (!win || !win->canvas() || !win->hasImage()) return;
        auto st = win->canvas()->viewState();
        if (key == QStringLiteral("full")) {
            win->canvas()->applyWindowLevelFullTypeRange();
            const auto ns = win->canvas()->viewState();
            win->canvas()->applyWindowLevel(ns.center, ns.width, 1.0, st.invert);
        } else if (key == QStringLiteral("actual")) {
            win->canvas()->autoWindowLevelMinMax();
        } else if (key == QStringLiteral("sequence")) {
            if (onSequenceRangeRequested) {
                if (auto range = onSequenceRangeRequested(win)) {
                    win->canvas()->applyWindowLevelSequenceRange(range->first, range->second);
                }
            } else {
                win->canvas()->autoWindowLevelMinMax();
            }
        } else if (key == QStringLiteral("high_contrast")) {
            win->canvas()->autoWindowLevel(0.02, 0.98);
        } else if (key == QStringLiteral("dark_detail")) {
            win->canvas()->applyWindowLevel(st.center, st.width, 1.60, st.invert);
        } else if (key == QStringLiteral("bright_pen")) {
            win->canvas()->applyWindowLevel(st.center, st.width, 0.60, st.invert);
        }
        syncFromActiveWindow();
    });
}

void WindowLevelHistogramDialog::applyControlsToWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->canvas() || !win->hasImage()) return;
    const double rawC = (std::abs(slope_) > 1e-15) ? ((centerSpin_->value() - intercept_) / slope_) : centerSpin_->value();
    const double rawW = (std::abs(slope_) > 1e-15) ? (widthSpin_->value() / std::abs(slope_)) : widthSpin_->value();
    win->canvas()->applyWindowLevel(rawC, rawW, gammaSpin_->value(), invertCheck_->isChecked());
    plot_->setWindowState(rawC, rawW, gammaSpin_->value(), invertCheck_->isChecked());
}

void WindowLevelHistogramDialog::updateHistogramPlot() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->canvas() || !win->hasImage()) {
        ++histReqGen_;
        lastHistBufferId_ = 0;
        lastHistBins_ = 0;
        lastHistUseRoi_ = false;
        lastHistRoiId_ = 0;
        lastHistMetrologyVer_ = 0;
        plot_->setHistogram({});
        statsSummaryLabel_->setText(ct::i18n::tr("Open or select an image window first"));
        return;
    }

    const auto buf = win->canvas()->activeBuffer();
    if (buf.isNull()) return;

    std::optional<proc::MeasurementItem> selectedRoi;
    const bool useRoi = roiScopeCheck_->isChecked();
    std::uint64_t roiId = 0;
    if (useRoi) {
        const auto selId = win->canvas()->selectedMeasurementId();
        for (const auto &m : win->canvas()->measurements()) {
            if (m.id == selId) {
                selectedRoi = m;
                roiId = m.id;
                break;
            }
        }
    }

    const int histBins = std::clamp(AppSettings::instance().histogramBins(), 32, 1024);
    const std::uint64_t metrologyVer = win->document() ? win->document()->metrologyInputVersion() : 0;
    // Skip redundant full histogram recomputation on pan/zoom/W-L view changes when
    // source buffer, bin count, and ROI scope are unchanged (P1-24 / P2).
    if (buf.bufferId() == lastHistBufferId_ &&
        histBins == lastHistBins_ &&
        useRoi == lastHistUseRoi_ &&
        roiId == lastHistRoiId_ &&
        (!useRoi || metrologyVer == lastHistMetrologyVer_)) {
        return;
    }
    lastHistBufferId_ = buf.bufferId();
    lastHistBins_ = histBins;
    lastHistUseRoi_ = useRoi;
    lastHistRoiId_ = roiId;
    lastHistMetrologyVer_ = metrologyVer;

    const std::uint64_t reqGen = ++histReqGen_;
    const std::uint64_t docInst = win->documentInstanceId();
    QPointer<WindowLevelHistogramDialog> guard(this);
    imaging::DisplayPreparationService::requestDetailedHistogram(
        imaging::ImageProcessingRuntime::instance(),
        docInst,
        reqGen,
        buf,
        histBins,
        std::move(selectedRoi),
        this,
        [guard, reqGen](imaging::PreparedHistogramResult res) {
            if (!guard || reqGen != guard->histReqGen_) return;
            ImageCanvas::DetailedHistogram hist;
            hist.valid = res.valid;
            hist.usingRoi = res.usingRoi;
            hist.scopeLabel = res.scopeLabel;
            hist.rangeMin = res.rangeMin;
            hist.rangeMax = res.rangeMax;
            hist.minVal = res.minVal;
            hist.maxVal = res.maxVal;
            hist.meanVal = res.meanVal;
            hist.stdDev = res.stdDev;
            hist.medianVal = res.medianVal;
            hist.p05Val = res.p05Val;
            hist.p95Val = res.p95Val;
            for (auto *v :
                 {&hist.minVal, &hist.maxVal, &hist.meanVal, &hist.medianVal, &hist.p05Val, &hist.p95Val})
                *v = *v * guard->slope_ + guard->intercept_;
            if (guard->slope_ < 0) {
                std::swap(hist.minVal, hist.maxVal);
                std::swap(hist.p05Val, hist.p95Val);
            }
            hist.stdDev *= std::abs(guard->slope_);
            hist.saturatedRatio = res.saturatedRatio;
            hist.bins = std::move(res.bins);
            guard->plot_->setProperty("histogramBinCount", static_cast<int>(hist.bins.size()));
            guard->plot_->setHistogram(hist);
            if (hist.valid) {
                guard->statsSummaryLabel_->setText(
                    ct::i18n::tr("%1 · Min %2 / Max %3 · μ=%4 Med=%5 σ=%6 · P5/P95=%7/%8 · Saturated %9%")
                        .arg(hist.scopeLabel)
                        .arg(hist.minVal, 0, 'g', 12)
                        .arg(hist.maxVal, 0, 'g', 12)
                        .arg(hist.meanVal, 0, 'g', 12)
                        .arg(hist.medianVal, 0, 'g', 12)
                        .arg(hist.stdDev, 0, 'g', 12)
                        .arg(hist.p05Val, 0, 'g', 12)
                        .arg(hist.p95Val, 0, 'g', 12)
                        .arg(hist.saturatedRatio * 100.0, 0, 'f', 2));
            }
        });
}

void WindowLevelHistogramDialog::syncFromActiveWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    syncingUi_ = true;
    if (!win || !win->canvas() || !win->hasImage()) {
        targetWindowLabel_->setText(ct::i18n::tr("No active image"));
        plot_->setHistogram({});
        statsSummaryLabel_->setText(ct::i18n::tr("Open or select an image window first"));
        syncingUi_ = false;
        return;
    }
    targetWindowLabel_->setText(win->displayTitle());
    const auto &buf = win->canvas()->activeBuffer();
    const auto d = buf.native;
    const bool hasCal = d && d->hasCalibration();
    calibrated_->setEnabled(hasCal);
    calibrated_->setChecked(hasCal && win->canvas()->useCalibratedDisplay());
    slope_ = (hasCal && calibrated_->isChecked()) ? d->slope : 1.0;
    intercept_ = (hasCal && calibrated_->isChecked()) ? d->intercept : 0.0;
    plot_->slope = slope_;
    plot_->intercept = intercept_;

    if (buf.isFloatFormat()) {
        const bool hasFinite = d && d->finite > 0;
        sliderMin_ = hasFinite ? d->low : 0.0;
        sliderMax_ = hasFinite ? d->high : 1.0;
        if (!(sliderMax_ > sliderMin_)) {
            sliderMin_ -= 0.5;
            sliderMax_ += 0.5;
        }
    } else {
        sliderMin_ = win->canvas()->minimumRawValue();
        sliderMax_ = win->canvas()->maximumRawValue();
    }
    currentMaxVal_ = sliderMax_;
    const double rawSpan = std::max(buf.isFloatFormat() ? 1e-6 : 1.0, sliderMax_ - sliderMin_);
    const double calA = sliderMin_ * slope_ + intercept_;
    const double calB = sliderMax_ * slope_ + intercept_;
    const double calMin = std::min(calA, calB);
    const double calMax = std::max(calA, calB);
    const double calSpan = std::max(1e-6, std::abs(rawSpan * slope_));
    const int decimals = buf.isFloatFormat() ? std::clamp(int(std::ceil(-std::log10(calSpan))) + 3, 2, 6)
                                             : (std::abs(slope_ - 1.0) > 1e-9 ? 3 : 1);
    const double step = buf.isFloatFormat() ? (calSpan / 500.0) : std::max(0.1, std::abs(slope_));

    centerSlider_->setRange(0, 10000);
    widthSlider_->setRange(1, 10000);
    centerSpin_->setDecimals(decimals);
    widthSpin_->setDecimals(decimals);
    centerSpin_->setSingleStep(step);
    widthSpin_->setSingleStep(step);
    centerSpin_->setRange(calMin - calSpan * 2.0, calMax + calSpan * 2.0);
    widthSpin_->setRange(buf.isFloatFormat() ? 1e-6 : std::min(1.0, std::abs(slope_)), calSpan * 4.0);

    const auto st = win->canvas()->viewState();
    const double normC = std::clamp((st.center - sliderMin_) / rawSpan, 0.0, 1.0);
    const double normW = std::clamp(st.width / rawSpan, 0.0, 1.0);
    centerSlider_->setValue(static_cast<int>(std::lround(normC * 10000.0)));
    centerSpin_->setValue(st.center * slope_ + intercept_);
    widthSlider_->setValue(std::clamp(static_cast<int>(std::lround(normW * 10000.0)), 1, 10000));
    widthSpin_->setValue(st.width * std::abs(slope_));
    gammaSlider_->setValue(std::clamp(static_cast<int>(std::lround(st.gamma * 100.0)), 10, 500));
    gammaSpin_->setValue(st.gamma);
    invertCheck_->setChecked(st.invert);
    plot_->setWindowState(st.center, st.width, st.gamma, st.invert);
    syncingUi_ = false;
    updateHistogramPlot();
}

// ============================================================================
// Theme-Aware Interactive 1D Grayscale Line Profile Chart Widget
// ============================================================================

class LineProfileChartWidget final : public QWidget {
public:
    explicit LineProfileChartWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setMinimumSize(420, 210);
        setMouseTracking(true);
        setCursor(Qt::CrossCursor);
        connect(&theme::Events::instance(), &theme::Events::changed, this, [this]() { update(); });
    }

    void setProfile(const proc::LineProfileData &profile) {
        data_ = profile;
        hoverIdx_ = -1;
        update();
    }
    void setShowGradient(bool show) {
        showGrad_ = show;
        update();
    }

    std::function<void(const QString &)> onCursorReadout;

protected:
    QRectF plotRect() const {
        return QRectF(56.0, 14.0, std::max(10.0, width() - 72.0), std::max(10.0, height() - 42.0));
    }

    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const auto &tok = theme::tokens();
        const auto &pal = theme::visualPalette();

        const QRectF frame = rect().adjusted(0.5, 0.5, -0.5, -0.5);
        p.fillRect(frame, theme::isDark() ? pal.canvas : tok.surface);
        p.setPen(QPen(tok.border, 1.0));
        p.drawRoundedRect(frame, 4.0, 4.0);

        const QRectF r = plotRect();
        if (!data_.valid || data_.samples.size() < 2) {
            p.setPen(tok.secondaryText);
            p.drawText(r, Qt::AlignCenter, ct::i18n::tr("Use Measurement Tools -> Grayscale Profile or select a line measurement"));
            return;
        }

        // Grid & axes
        QColor gridColor = tok.border;
        gridColor.setAlpha(95);
        p.setPen(QPen(gridColor, 1.0, Qt::DotLine));
        for (int i = 0; i <= 4; ++i) {
            const qreal gy = r.top() + r.height() * i / 4.0;
            const qreal gx = r.left() + r.width() * i / 4.0;
            p.drawLine(QPointF(r.left(), gy), QPointF(r.right(), gy));
            p.drawLine(QPointF(gx, r.top()), QPointF(gx, r.bottom()));
        }

        const double yMin = data_.minVal;
        const double ySpan = std::max(1.0, data_.maxVal - data_.minVal);
        const double xMax = std::max(1e-6, data_.totalLengthPx);
        const bool hasMm = (data_.pixelSpacingMm > 1e-9);

        // Optional gradient overlay (scaled symmetrically around vertical center)
        if (showGrad_ && data_.maxAbsGrad > 1e-6) {
            QPainterPath gPath;
            for (std::size_t i = 0; i < data_.samples.size(); ++i) {
                const auto &s = data_.samples[i];
                const qreal sx = r.left() + (s.distancePx / xMax) * r.width();
                const qreal sy = r.center().y() - (s.gradient / data_.maxAbsGrad) * (r.height() * 0.42);
                if (i == 0) gPath.moveTo(sx, sy);
                else gPath.lineTo(sx, sy);
            }
            QColor gradColor = tok.warning;
            gradColor.setAlpha(180);
            p.setPen(QPen(gradColor, 1.3));
            p.setBrush(Qt::NoBrush);
            p.drawPath(gPath);
        }

        // Intensity curve + subtle area fill
        QPainterPath linePath;
        QPainterPath areaPath;
        for (std::size_t i = 0; i < data_.samples.size(); ++i) {
            const auto &s = data_.samples[i];
            const qreal sx = r.left() + (s.distancePx / xMax) * r.width();
            const qreal sy = r.bottom() - ((s.intensity - yMin) / ySpan) * r.height();
            if (i == 0) {
                linePath.moveTo(sx, sy);
                areaPath.moveTo(sx, r.bottom());
                areaPath.lineTo(sx, sy);
            } else {
                linePath.lineTo(sx, sy);
                areaPath.lineTo(sx, sy);
            }
        }
        areaPath.lineTo(r.right(), r.bottom());
        areaPath.closeSubpath();

        QColor fill = tok.accent;
        fill.setAlpha(35);
        p.setPen(Qt::NoPen);
        p.setBrush(fill);
        p.drawPath(areaPath);

        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(tok.accent, 2.0));
        p.drawPath(linePath);

        // Hover crosshair
        if (hoverIdx_ >= 0 && hoverIdx_ < static_cast<int>(data_.samples.size())) {
            const auto &s = data_.samples[static_cast<std::size_t>(hoverIdx_)];
            const qreal sx = r.left() + (s.distancePx / xMax) * r.width();
            const qreal sy = r.bottom() - ((s.intensity - yMin) / ySpan) * r.height();
            p.setPen(QPen(tok.ready, 1.2, Qt::DashLine));
            p.drawLine(QPointF(sx, r.top()), QPointF(sx, r.bottom()));
            p.drawLine(QPointF(r.left(), sy), QPointF(r.right(), sy));
            p.setBrush(tok.ready);
            p.setPen(Qt::NoPen);
            p.drawEllipse(QPointF(sx, sy), 3.8, 3.8);
        }

        // Axis tick labels
        QFont f(QStringLiteral("Cascadia Mono"));
        f.setPointSizeF(8.0);
        p.setFont(f);
        p.setPen(tok.secondaryText);
        for (int i = 0; i <= 4; ++i) {
            const double yv = yMin + ySpan * (4 - i) / 4.0;
            const qreal gy = r.top() + r.height() * i / 4.0;
            p.drawText(QRectF(2.0, gy - 8.0, 50.0, 16.0),
                       Qt::AlignRight | Qt::AlignVCenter,
                       QString::number(static_cast<long long>(std::llround(yv))));

            const double xv = hasMm ? (xMax * data_.pixelSpacingMm * i / 4.0) : (xMax * i / 4.0);
            const qreal gx = r.left() + r.width() * i / 4.0;
            const QString xLbl = hasMm ? QStringLiteral("%1 mm").arg(xv, 0, 'f', 2)
                                       : QStringLiteral("%1 px").arg(xv, 0, 'f', 0);
            const QRectF xRect = (i == 0)
                                     ? QRectF(r.left(), r.bottom() + 4.0, 76.0, 18.0)
                                     : (i == 4)
                                           ? QRectF(r.right() - 76.0, r.bottom() + 4.0, 76.0, 18.0)
                                           : QRectF(gx - 38.0, r.bottom() + 4.0, 76.0, 18.0);
            const Qt::Alignment al = (i == 0) ? Qt::AlignLeft : (i == 4 ? Qt::AlignRight : Qt::AlignHCenter);
            p.drawText(xRect, al | Qt::AlignVCenter, xLbl);
        }
    }

    void mouseMoveEvent(QMouseEvent *event) override {
        if (!data_.valid || data_.samples.size() < 2) return;
        const QRectF r = plotRect();
        const double t = std::clamp((event->position().x() - r.left()) / std::max(1.0, r.width()), 0.0, 1.0);
        hoverIdx_ = static_cast<int>(std::lround(t * static_cast<double>(data_.samples.size() - 1)));
        update();
        if (onCursorReadout && hoverIdx_ >= 0 && hoverIdx_ < static_cast<int>(data_.samples.size())) {
            const auto &s = data_.samples[static_cast<std::size_t>(hoverIdx_)];
            const QString distStr = (data_.pixelSpacingMm > 1e-9)
                                        ? QStringLiteral("%1 mm (%2 px)").arg(s.distanceMm, 0, 'f', 3).arg(s.distancePx, 0, 'f', 1)
                                        : QStringLiteral("%1 px").arg(s.distancePx, 0, 'f', 1);
            onCursorReadout(ct::i18n::tr("Pos %1 · Coord (%2, %3) · Intensity %4 · Gradient %5")
                                .arg(distStr)
                                .arg(s.imageX, 0, 'f', 1)
                                .arg(s.imageY, 0, 'f', 1)
                                .arg(s.intensity, 0, 'f', 1)
                                .arg(s.gradient, 0, 'f', 1));
        }
    }

    void leaveEvent(QEvent *) override {
        hoverIdx_ = -1;
        update();
    }

private:
    proc::LineProfileData data_;
    bool showGrad_ = false;
    int hoverIdx_ = -1;
};

// ============================================================================
// LineProfileDialog
// ============================================================================

LineProfileDialog::LineProfileDialog(
    std::function<ImageWindow *()> activeWindowGetter, QWidget *parent)
    : QWidget(parent),
      activeWindowGetter_(std::move(activeWindowGetter)) {
    setObjectName(QStringLiteral("LineProfileDialog"));
    setWindowTitle(ct::i18n::tr("Grayscale Profile"));
    setMinimumSize(340, 260);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *headRow = new QHBoxLayout;
    auto *title = new QLabel(ct::i18n::tr("1D Grayscale Intensity Profile"), this);
    title->setObjectName(QStringLiteral("PanelTitle"));
    targetWindowLabel_ = new QLabel(ct::i18n::tr("No active image"), this);
    targetWindowLabel_->setObjectName(QStringLiteral("PanelBadge"));
    headRow->addWidget(title, 1);
    headRow->addWidget(targetWindowLabel_);
    root->addLayout(headRow);

    auto *optRow = new QHBoxLayout;
    bandWidthSpin_ = new QSpinBox(this);
    bandWidthSpin_->setRange(1, 21);
    bandWidthSpin_->setSingleStep(2);
    bandWidthSpin_->setSuffix(QStringLiteral(" px"));
    bandWidthSpin_->setValue(3);
    showGradientCheck_ = new QCheckBox(ct::i18n::tr("Overlay 1st-order gradient"), this);
    exportBtn_ = new QPushButton(ct::i18n::tr("Export CSV..."), this);
    exportBtn_->setProperty("variant", QStringLiteral("primary"));
    optRow->addWidget(new QLabel(ct::i18n::tr("Perpendicular averaging width:"), this));
    optRow->addWidget(bandWidthSpin_);
    optRow->addWidget(showGradientCheck_);
    optRow->addStretch(1);
    optRow->addWidget(exportBtn_);
    root->addLayout(optRow);

    chart_ = new LineProfileChartWidget(this);
    root->addWidget(chart_, 1);

    summaryLabel_ = new QLabel(ct::i18n::tr("Use Measurement Tools -> Grayscale Profile to drag a profile line on the canvas"), this);
    summaryLabel_->setObjectName(QStringLiteral("PanelNote"));
    summaryLabel_->setWordWrap(true);
    cursorReadoutLabel_ = new QLabel(ct::i18n::tr("Hover over the curve to inspect point-by-point values"), this);
    cursorReadoutLabel_->setObjectName(QStringLiteral("PanelValue"));
    root->addWidget(summaryLabel_);
    root->addWidget(cursorReadoutLabel_);

    chart_->onCursorReadout = [this](const QString &text) {
        cursorReadoutLabel_->setText(text);
    };
    connect(bandWidthSpin_, &QSpinBox::valueChanged, this, [this](int) {
        refreshFromActiveWindow();
    });
    connect(showGradientCheck_, &QCheckBox::toggled, this, [this](bool on) {
        chart_->setShowGradient(on);
    });
    connect(exportBtn_, &QPushButton::clicked, this, &LineProfileDialog::exportCsv);
}

void LineProfileDialog::refreshFromActiveWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->canvas() || !win->hasImage()) {
        ++profileReqGen_;
        targetWindowLabel_->setText(ct::i18n::tr("No active image"));
        lastProfile_ = {};
        chart_->setProfile({});
        exportBtn_->setEnabled(false);
        return;
    }
    targetWindowLabel_->setText(win->displayTitle());

    // Locate target Profile or Line geometry on UI (O(N) lightweight check, zero pixel reads)
    const auto &items = win->canvas()->measurements();
    const auto selId = win->canvas()->selectedMeasurementId();
    const proc::MeasurementItem *target = nullptr;
    if (selId != 0) {
        for (const auto &m : items) {
            if (m.id == selId &&
                (m.kind == proc::MeasurementKind::Profile || m.kind == proc::MeasurementKind::Line) &&
                m.points.size() >= 2) {
                target = &m;
                break;
            }
        }
    }
    if (!target) {
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            if (it->kind == proc::MeasurementKind::Profile && it->points.size() >= 2) {
                target = &(*it);
                break;
            }
        }
    }
    if (!target) {
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            if (it->kind == proc::MeasurementKind::Line && it->points.size() >= 2) {
                target = &(*it);
                break;
            }
        }
    }

    if (!target) {
        ++profileReqGen_;
        lastProfile_ = {};
        chart_->setProfile({});
        exportBtn_->setEnabled(false);
        summaryLabel_->setText(ct::i18n::tr("No profile line in active window (use Measurement Tools -> Grayscale Profile or select a line)"));
        return;
    }

    const auto buf = win->canvas()->activeBuffer();
    if (buf.isNull()) return;
    const std::uint64_t reqGen = ++profileReqGen_;
    const int bw = std::max(1, bandWidthSpin_->value());
    QPointer<LineProfileDialog> guard(this);
    imaging::DisplayPreparationService::requestLineProfile(
        imaging::ImageProcessingRuntime::instance(),
        win->documentInstanceId(),
        reqGen,
        buf,
        target->points[0],
        target->points[1],
        bw,
        win->canvas()->pixelSpacingMm(),
        this,
        [guard, reqGen](imaging::PreparedProfileResult res) {
            if (!guard || reqGen != guard->profileReqGen_) return;
            guard->lastProfile_ = std::move(res.profile);
            guard->chart_->setProfile(guard->lastProfile_);
            guard->exportBtn_->setEnabled(guard->lastProfile_.valid);
            if (guard->lastProfile_.valid) {
                const auto &lp = guard->lastProfile_;
                const QString lenStr = (lp.pixelSpacingMm > 1e-9)
                                           ? QStringLiteral("%1 mm (%2 px)")
                                                 .arg(lp.totalLengthPx * lp.pixelSpacingMm, 0, 'f', 3)
                                                 .arg(lp.totalLengthPx, 0, 'f', 1)
                                           : QStringLiteral("%1 px").arg(lp.totalLengthPx, 0, 'f', 1);
                guard->summaryLabel_->setText(
                    ct::i18n::tr("Length %1 · %2 samples · Min %3 · Max %4 · Δ=%5 · μ=%6 · σ=%7 · Max|∇|=%8")
                        .arg(lenStr)
                        .arg(lp.samples.size())
                        .arg(lp.minVal, 0, 'f', 1)
                        .arg(lp.maxVal, 0, 'f', 1)
                        .arg(lp.maxVal - lp.minVal, 0, 'f', 1)
                        .arg(lp.meanVal, 0, 'f', 1)
                        .arg(lp.stdDev, 0, 'f', 1)
                        .arg(lp.maxAbsGrad, 0, 'f', 1));
            } else {
                guard->summaryLabel_->setText(ct::i18n::tr("No profile line in active window (use Measurement Tools -> Grayscale Profile or select a line)"));
            }
        });
}

void LineProfileDialog::exportCsv() {
    if (!lastProfile_.valid) return;
    const QString path = QFileDialog::getSaveFileName(
        this, ct::i18n::tr("Export Grayscale Profile CSV"),
        QStringLiteral("line_profile.csv"), QStringLiteral("CSV (*.csv)"));
    if (path.isEmpty()) return;
    QSaveFile f(path);
    if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        f.write("\xEF\xBB\xBF");
        f.write(proc::exportLineProfileCsv(lastProfile_).toUtf8());
        if (f.commit() && onStatusFeedback) {
            onStatusFeedback(ct::i18n::tr("Exported grayscale profile CSV to %1").arg(path), false);
        }
    }
}

} // namespace ct
