#pragma once

#include "ui/components/ImageCanvas.h"
#include "processing/MetrologyFramework.h"

#include <QWidget>

#include <functional>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class QSlider;
class QSpinBox;

namespace ct {

class ImageWindow;
class HistogramPlotWidget;
class LineProfileChartWidget;

// Non-modal floating Window/Level + Gamma + Interactive 256-bin Histogram dialog.
// Syncs live with the active ImageWindow and supports dragging Low/Center/High
// window bounds directly on the histogram plot, plus ROI-scoped histogram & Auto W/L.
class WindowLevelHistogramDialog final : public QWidget {
    Q_OBJECT
public:
    explicit WindowLevelHistogramDialog(std::function<ImageWindow *()> activeWindowGetter,
                                        QWidget *parent = nullptr);

    void syncFromActiveWindow();

    std::function<void(const QString &, bool)> onStatusFeedback;
    std::function<std::optional<std::pair<double, double>>(ImageWindow *)> onSequenceRangeRequested;

private:
    void applyControlsToWindow();
    void updateHistogramPlot();

    std::function<ImageWindow *()> activeWindowGetter_;
    bool syncingUi_ = false;
    QCheckBox *calibrated_ = nullptr;
    double slope_ = 1.0, intercept_ = 0.0;
    double sliderMin_ = 0.0, sliderMax_ = 65535.0;
    double currentMaxVal_ = 65535.0;
    std::uint64_t histReqGen_ = 0;
    std::uint64_t lastHistBufferId_ = 0;
    int lastHistBins_ = 0;
    bool lastHistUseRoi_ = false;
    std::uint64_t lastHistRoiId_ = 0;
    std::uint64_t lastHistMetrologyVer_ = 0;

    QLabel *targetWindowLabel_ = nullptr;
    QLabel *statsSummaryLabel_ = nullptr;
    QCheckBox *logScaleCheck_ = nullptr;
    QCheckBox *roiScopeCheck_ = nullptr;
    HistogramPlotWidget *plot_ = nullptr;

    QSlider *centerSlider_ = nullptr;
    QDoubleSpinBox *centerSpin_ = nullptr;
    QSlider *widthSlider_ = nullptr;
    QDoubleSpinBox *widthSpin_ = nullptr;
    QSlider *gammaSlider_ = nullptr;
    QDoubleSpinBox *gammaSpin_ = nullptr;
    QCheckBox *invertCheck_ = nullptr;
    QComboBox *quickPresetCombo_ = nullptr;
    QDoubleSpinBox *lowPctSpin_ = nullptr;
    QDoubleSpinBox *highPctSpin_ = nullptr;
};

// Non-modal floating 1D Grayscale Line Profile chart dialog.
// Automatically follows any Profile (or selected Line) measurement on the active
// ImageWindow, supports perpendicular averaging bandwidth, hover readout, and CSV export.
class LineProfileDialog final : public QWidget {
    Q_OBJECT
public:
    explicit LineProfileDialog(std::function<ImageWindow *()> activeWindowGetter,
                               QWidget *parent = nullptr);

    void refreshFromActiveWindow();

    std::function<void(const QString &, bool)> onStatusFeedback;

private:
    void exportCsv();

    std::function<ImageWindow *()> activeWindowGetter_;
    proc::LineProfileData lastProfile_;
    std::uint64_t profileReqGen_ = 0;

    QLabel *targetWindowLabel_ = nullptr;
    QLabel *summaryLabel_ = nullptr;
    QLabel *cursorReadoutLabel_ = nullptr;
    QSpinBox *bandWidthSpin_ = nullptr;
    QCheckBox *showGradientCheck_ = nullptr;
    LineProfileChartWidget *chart_ = nullptr;
    QPushButton *exportBtn_ = nullptr;
};

} // namespace ct
