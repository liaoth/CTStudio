#pragma once

// Minimal grayscale image viewport used by each image window.
//
// It is deliberately independent from the docking layer: it owns one image and
// one display state (zoom, pan, window/level, invert), plus non-destructive
// raw/processed separation and interactive industrial metrology overlays.

#include "io/CtImageCodec.h"
#include "processing/MetrologyFramework.h"

#include <QImage>
#include <QWidget>

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace ct {

class ImageCanvas final : public QWidget {
public:
    enum class ToolMode {
        Pan,
        Line,
        Angle,
        Circle,
        Ellipse,
        Rectangle,
        Polygon
    };

    struct ViewState {
        double zoom = 1.0;
        double panX = 0.0;
        double panY = 0.0;
        double center = 32768.0;
        double width = 65536.0;
        double gamma = 1.0;
        bool invert = false;
    };

    struct FrameStats {
        bool valid = false;
        double minVal = 0.0;
        double maxVal = 0.0;
        double meanVal = 0.0;
        double stdDev = 0.0;
        double saturatedRatio = 0.0;
        std::array<std::uint32_t, 64> histogram{};
    };

    explicit ImageCanvas(QWidget *parent = nullptr);

    bool loadImage(const QString &path, QString *error = nullptr);
    bool loadRawImage(const QString &path, const io::RawImportOptions &opts,
                      QString *error = nullptr);
    void applyLoadedCtImage(const io::LoadedCtImage &loaded, const QString &sourcePath);
    void setImage(const QImage &image);
    // Zero-reset live frame update: reuses pre-allocated 16-bit buffer and
    // preserves current zoom, pan, window/level, and invert (Section 11).
    void updateLiveMono16Frame(int width, int height,
                               const std::uint16_t *pixels,
                               int validBits = 16,
                               const QString &formatLabel = QStringLiteral("Mono16 Live"));
    void clear();

    // Non-destructive processing pipeline (preserves rawImage_ untouched!)
    void applyProcessedImage(const QImage &processed, const QString &filterLabel);
    void restoreWorkingImageDirect(const QImage &working, const QString &filterLabel,
                                   bool isProcessed);
    void setCompareRaw(bool showRaw);
    bool isComparingRaw() const noexcept { return showingRawComparison_; }
    bool hasProcessedImage() const noexcept { return hasProcessedImage_; }
    QString activeFilterLabel() const { return activeFilterLabel_; }
    QImage rawSourceImage() const { return rawImage_.isNull() ? image_ : rawImage_; }
    QImage workingImage() const { return processedImage_.isNull() ? image_ : processedImage_; }

    // Interactive metrology tools & calibration
    void setToolMode(ToolMode mode);
    ToolMode toolMode() const noexcept { return toolMode_; }
    void cancelActiveDraft();

    void setEdgeDetectOptionsDirect(const proc::EdgeDetectOptions &opts);
    proc::EdgeDetectOptions edgeDetectOptions() const noexcept { return edgeOptions_; }

    void setPixelSpacingMmDirect(double mmPerPx);
    double pixelSpacingMm() const noexcept { return pixelSpacingMm_; }

    const std::vector<proc::MeasurementItem> &measurements() const noexcept {
        return measurements_;
    }
    std::uint64_t selectedMeasurementId() const noexcept { return selectedMeasurementId_; }
    void setSelectedMeasurementId(std::uint64_t id);
    std::uint64_t allocateMeasurementId() noexcept { return ++nextMeasurementId_; }

    // Direct measurement mutators driven by per-window Undo/Redo commands
    void addMeasurementDirect(proc::MeasurementItem item);
    void replaceMeasurementDirect(const proc::MeasurementItem &item);
    void removeMeasurementDirect(std::uint64_t id);
    void setMeasurementsDirect(std::vector<proc::MeasurementItem> items);
    void recomputeAllMeasurements();

    void autoWindowLevel();
    void setHistogramOverlayVisible(bool visible);
    bool isHistogramOverlayVisible() const { return showHistogramOverlay_; }
    FrameStats frameStats() const { return stats_; }

    bool hasImage() const { return !image_.isNull(); }
    QSize imageSize() const { return image_.size(); }
    QString sourcePath() const { return sourcePath_; }
    QString formatDescription() const { return formatDescription_; }
    double maximumRawValue() const { return sixteenBit_ ? 65535.0 : 255.0; }
    QImage displayImage() const { return display_; }
    QImage sourceImage() const { return image_; }
    QRectF imageRect() const { return targetRect(); }
    QPointF pan() const { return QPointF(state_.panX, state_.panY); }
    void setPan(const QPointF &pan, bool notify = true);

    ViewState viewState() const { return state_; }
    void setViewState(const ViewState &state, bool notify = true);
    void fitToWindow();
    void actualSize();
    void applyWindowLevel(double center, double width, double gamma,
                          bool invert);

    std::function<void()> onViewStateChanged;
    std::function<void()> onViewportChanged;
    std::function<void(const QString &)> onProbe;
    std::function<void(ToolMode)> onToolModeChanged;
    std::function<void()> onMeasurementsChanged;

    // Undoable interaction hooks handled by owning ImageWindow
    std::function<void(proc::MeasurementItem)> onMeasurementCommitted;
    std::function<void(proc::MeasurementItem, proc::MeasurementItem)> onMeasurementModified;
    std::function<void(std::uint64_t)> onMeasurementDeleteRequested;

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    double maximumValue() const;
    void normalizeImage(const QImage &image);
    void rebuildDisplay();
    void resetWindowToImage();
    QRectF targetRect() const;
    QPointF widgetToImage(const QPointF &position) const;
    QPointF imageToWidget(const QPointF &imgPos) const;
    void clampPan();
    void notifyStateChanged();
    void updateProbe(const QPointF &position);
    void recomputeStats();
    void drawMeasurements(QPainter &painter) const;
    void drawSingleMeasurement(QPainter &painter, const proc::MeasurementItem &item,
                               bool selected, bool isDraft) const;
    bool hitTestHandle(const QPointF &widgetPos, std::uint64_t *outId,
                       int *outHandleIdx) const;
    std::uint64_t hitTestMeasurementBody(const QPointF &widgetPos) const;
    void commitDraftMeasurement();
    void updateCursorForMode();
    const cv::Mat &ensureCvMat();

    QImage rawImage_;
    QImage processedImage_;
    QImage image_;
    QImage display_;
    cv::Mat cachedCvMat_;
    bool cvMatDirty_ = true;

    // Cached W/L/gamma/invert lookup table (avoids rebuilding 65536-entry LUT on every live frame)
    std::vector<quint8> cachedLut_;
    bool lutValid_ = false;
    bool lutSixteenBit_ = false;
    double lutCenter_ = 0.0;
    double lutWidth_ = 0.0;
    double lutGamma_ = 1.0;
    bool lutInvert_ = false;
    QString sourcePath_;
    QString formatDescription_;
    QString activeFilterLabel_;
    ViewState state_;
    FrameStats stats_;
    int validBits_ = 16;
    bool sixteenBit_ = false;
    bool hasProcessedImage_ = false;
    bool showingRawComparison_ = false;
    bool showHistogramOverlay_ = false;
    bool fitPending_ = false;
    bool panning_ = false;
    bool windowing_ = false;
    QPointF lastMouse_;

    // Metrology state
    ToolMode toolMode_ = ToolMode::Pan;
    proc::EdgeDetectOptions edgeOptions_{};
    double pixelSpacingMm_ = 0.0;
    std::uint64_t nextMeasurementId_ = 0;
    std::uint64_t selectedMeasurementId_ = 0;
    std::vector<proc::MeasurementItem> measurements_;
    std::optional<proc::MeasurementItem> draft_;
    QPointF hoverImagePt_;
    bool draggingHandle_ = false;
    std::uint64_t draggingId_ = 0;
    int draggingHandleIdx_ = -1;
    proc::MeasurementItem dragStartSnapshot_;
};

} // namespace ct
