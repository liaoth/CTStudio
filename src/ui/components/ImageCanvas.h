#pragma once

// Minimal grayscale image viewport used by each image window.
//
// It is deliberately independent from the docking layer: pixel, source,
// measurement, and history ownership live in ct::imaging::ImageDocument;
// ImageCanvas owns only view state (zoom, pan, W/L, gamma, invert), selection,
// interactive draft geometry, defect overlay, and presentation cache.

#include "imaging/ImageDocument.h"
#include "io/CtImageCodec.h"
#include "processing/MetrologyFramework.h"
#include "ui/viewport/IImageViewportRenderer.h"

#include <QElapsedTimer>
#include <QImage>
#include <QWidget>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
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
        Polygon,
        Profile
    };

    struct DetailedHistogram {
        bool valid = false;
        bool usingRoi = false;
        QString scopeLabel;
        double rangeMin = 0.0;
        double rangeMax = 65535.0;
        double minVal = 0.0;
        double maxVal = 0.0;
        double meanVal = 0.0;
        double stdDev = 0.0;
        double medianVal = 0.0;
        double p05Val = 0.0;
        double p95Val = 0.0;
        double saturatedRatio = 0.0;
        std::vector<std::uint32_t> bins;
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

    struct CrosshairConfig {
        bool enabled = false;
        QPointF position = QPointF(-1.0, -1.0); // image pixel coordinates; <0 => center
        QColor color = QColor(QStringLiteral("#00E5A0"));
        int lineWidth = 1;
        Qt::PenStyle lineStyle = Qt::DashLine;
        int opacity = 85;
        int centerGap = 8;
        bool showCoords = true;
    };

    explicit ImageCanvas(QWidget *parent = nullptr);
    ~ImageCanvas() override;

    ui::ViewportBackendKind activeBackendKind() const noexcept;
    bool isHardwareAccelerated() const noexcept;
    ui::IImageViewportRenderer *viewportRenderer() const noexcept { return renderer_.get(); }
    void setPseudocolorLut(ui::PseudocolorLut lut);
    ui::PseudocolorLut pseudocolorLut() const noexcept { return pseudocolorLut_; }
    void setHighlightSaturation(bool enabled);
    bool highlightSaturation() const noexcept { return highlightSaturation_; }
    QImage captureRenderedViewport();
    void forceSoftwareBackendForCurrentCanvas();

    // Bind to an external ImageDocument (owned by ImageWindow). If never bound,
    // ImageCanvas uses an internal fallback document so standalone tests use the
    // exact same single codepath.
    void bindDocument(imaging::ImageDocument *document);
    imaging::ImageDocument *document() const noexcept {
        return document_ ? document_ : ownedFallbackDoc_.get();
    }

    // Presentation sync entrypoints driven by ImageDocument / DisplayPreparationService
    void syncFromDocument(bool resetView, const io::LoadedCtImage *viewPreset = nullptr);
    void refreshPresentationFromDocument(bool pixelsChanged);
    void presentPreparedDisplay(const QImage &display,
                                const imaging::CachedBufferStats &stats,
                                bool wasEmptyBeforePresent = false,
                                bool sizeChanged = false,
                                std::uint64_t mappingVersion = 0);
    void syncWindowStateWithoutRebuild(double center, double width, double gamma, bool invert);
    void setPreparedDisplayOnly(const QImage &display, std::uint64_t bufferId,
                                std::uint64_t mappingVersion = 0);
    void injectPreparedStats(const imaging::CachedBufferStats &stats);
    std::uint64_t displayedBufferId() const noexcept { return displayedBufferId_; }
    std::uint64_t displayMappingVersion() const noexcept { return displayMappingVersion_; }
    std::uint64_t displayedMappingVersion() const noexcept { return displayedMappingVersion_; }
    bool isDisplayMappingCurrent() const noexcept {
        return !display_.isNull() &&
               displayedBufferId_ != 0 &&
               displayedBufferId_ == activeBuffer().bufferId() &&
               displayedMappingVersion_ == displayMappingVersion_;
    }

    bool loadImage(const QString &path, QString *error = nullptr);
    bool loadRawImage(const QString &path, const io::RawImportOptions &opts,
                      QString *error = nullptr);
    void applyLoadedCtImage(const io::LoadedCtImage &loaded, const QString &sourcePath);
    void setImage(const QImage &image);
    // Compatibility adapter for direct Mono16 live frame injection
    void updateLiveMono16Frame(int width, int height,
                               const std::uint16_t *pixels,
                               int validBits = 16,
                               const QString &formatLabel = QStringLiteral("Mono16 Live"));
    void clear();

    // Non-destructive processing presentation adapters (backed by ImageDocument)
    void applyProcessedImage(const QImage &processed, const QString &filterLabel);
    void restoreWorkingImageDirect(const QImage &working, const QString &filterLabel,
                                   bool isProcessed);
    void setCompareRaw(bool showRaw);
    bool isComparingRaw() const noexcept { return showingRawComparison_; }
    bool hasProcessedImage() const noexcept { return document()->hasProcessedWorking(); }
    QString activeFilterLabel() const { return document()->activeFilterLabel(); }
    // Transient presentation only: never replaces ImageDocument working pixels.
    void setFilterPreviewBuffer(imaging::ImageBuffer buffer);
    bool hasFilterPreview() const noexcept { return !filterPreviewBuffer_.isNull(); }
    const imaging::ImageBuffer &activeBuffer() const noexcept {
        if (!showingRawComparison_ && !filterPreviewBuffer_.isNull()) return filterPreviewBuffer_;
        return document()->activeBuffer(showingRawComparison_);
    }
    QImage rawSourceImage() const { return document()->rawBuffer().toQImage(); }
    QImage workingImage() const { return document()->workingBuffer().toQImage(); }

    // Interactive metrology tools & calibration (forwarded to ImageDocument)
    void setToolMode(ToolMode mode);
    ToolMode toolMode() const noexcept { return toolMode_; }
    void cancelActiveDraft();

    void setEdgeDetectOptionsDirect(const proc::EdgeDetectOptions &opts);
    proc::EdgeDetectOptions edgeDetectOptions() const noexcept {
        return document()->edgeDetectOptions();
    }

    void setPixelSpacingMmDirect(double mmPerPx);
    double pixelSpacingMm() const noexcept { return document()->pixelSpacingMm(); }

    const std::vector<proc::MeasurementItem> &measurements() const noexcept {
        return document()->measurements();
    }
    static QString formatMeasurementCallout(const proc::MeasurementItem &item,
                                            double pixelSpacingMm);
    std::uint64_t selectedMeasurementId() const noexcept { return selectedMeasurementId_; }
    void setSelectedMeasurementId(std::uint64_t id);
    std::uint64_t allocateMeasurementId() noexcept { return document()->allocateMeasurementId(); }

    // Direct measurement mutators forwarded to ImageDocument
    void addMeasurementDirect(proc::MeasurementItem item);
    void replaceMeasurementDirect(const proc::MeasurementItem &item);
    void removeMeasurementDirect(std::uint64_t id);
    void setMeasurementsDirect(std::vector<proc::MeasurementItem> items);
    void recomputeAllMeasurements();
    void invalidateOverlay();

    void autoWindowLevel(double lowPct = 0.005, double highPct = 0.995);
    void autoWindowLevelMinMax();
    void applyWindowLevelFullTypeRange();
    void applyWindowLevelSequenceRange(double lo, double hi);
    bool autoWindowLevelFromSelectedRoi(double lowPct = 0.005, double highPct = 0.995);
    DetailedHistogram computeDetailedHistogram(int numBins = 256, bool selectedRoiOnly = false);
    bool useCalibratedDisplay() const noexcept { return useCalibratedDisplay_; }
    void setUseCalibratedDisplay(bool calibrated);
    bool compactProbeReadout() const noexcept { return compactProbeReadout_; }
    void setCompactProbeReadout(bool compact) noexcept { compactProbeReadout_ = compact; }

    // Grayscale line profile extraction for active Profile/Line measurement
    proc::LineProfileData extractActiveProfile(int overrideBandWidthPx = -1);

    // Reference background ROI ID for live CNR computation across area ROIs
    void setCnrReferenceMeasurementId(std::uint64_t id);
    std::uint64_t cnrReferenceMeasurementId() const noexcept {
        return document()->cnrReferenceId();
    }

    // Calibration defect pixel overlay preview (non-destructive)
    void setDefectOverlayMask(const QImage &mask8U, bool visible);
    bool isDefectOverlayVisible() const noexcept { return showDefectOverlay_ && !defectOverlayMask_.isNull(); }

    // Configurable image crosshair focus overlay
    CrosshairConfig crosshairConfig() const noexcept { return crosshair_; }
    void setCrosshairEnabled(bool enabled);
    void setCrosshairPosition(const QPointF &imgPos);
    void centerCrosshair();
    void setCrosshairStyle(const QColor &color, int lineWidth, Qt::PenStyle style,
                           int opacity, int centerGap, bool showCoords);
    void reloadAppearanceFromSettings();

    void setHistogramOverlayVisible(bool visible);
    bool isHistogramOverlayVisible() const { return showHistogramOverlay_; }
    FrameStats frameStats() const { return stats_; }

    bool hasImage() const { return document()->hasImage(); }
    QSize imageSize() const { return document()->imageSize(); }
    QString sourcePath() const { return document()->effectiveFilePath(); }
    QString formatDescription() const { return document()->formatDescription(); }
    double minimumRawValue() const { return document()->minimumRawValue(); }
    double maximumRawValue() const { return document()->maximumRawValue(); }
    QImage displayImage() const;
    QImage sourceImage() const { return activeBuffer().toQImage(); }
    QRectF imageRect() const { return targetRect(); }
    QPointF pan() const { return QPointF(state_.panX, state_.panY); }
    void setPan(const QPointF &pan, bool notify = true);

    ViewState viewState() const { return state_; }
    void setViewState(const ViewState &state, bool notify = true);
    void fitToWindow();
    void actualSize();
    void applyWindowLevel(double center, double width, double gamma,
                          bool invert);

    // Optional async display/metrology request hooks wired in Phase 3/6
    std::function<void(const ViewState &)> onDisplayMappingRequested;
    std::function<void(bool computeStats)> onPresentationPreparationRequested;
    std::function<void()> onInteractiveMetrologyUpdated;

    std::function<void()> onViewStateChanged;
    std::function<void()> onViewportChanged;
    std::function<void(const QString &)> onProbe;
    std::function<void(ToolMode)> onToolModeChanged;
    std::function<void()> onMeasurementsChanged;
    std::function<void()> onCrosshairChanged;

    // Undoable interaction hooks handled by owning ImageWindow
    std::function<void(proc::MeasurementItem)> onMeasurementCommitted;
    // Optional presentation formatter for task-specific ROI labels; pixels and
    // measurements retain the normal ImageDocument ownership and coordinates.
    std::function<QString(const proc::MeasurementItem &)> onFormatMeasurementCallout;
    std::function<void(proc::MeasurementItem, proc::MeasurementItem)> onMeasurementModified;
    std::function<void(std::uint64_t)> onMeasurementDeleteRequested;

protected:
    void resizeEvent(QResizeEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    void installRenderer(bool forceSoftware);
    void syncRendererState(bool bufferChanged);
    void requestViewportRepaint(bool bufferChanged = false, bool overlayChanged = true);
    void paintOverlays(QPainter &painter, const QSize &viewportSize) const;
    double minimumValue() const;
    double maximumValue() const;
    void clampWindowCenterAndWidth(double &center, double &width) const;
    void applyStatsToFrameStats(const imaging::CachedBufferStats &cached);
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
    void drawCrosshair(QPainter &painter) const;
    bool hitTestCrosshair(const QPointF &widgetPos) const;
    bool hitTestHandle(const QPointF &widgetPos, std::uint64_t *outId,
                       int *outHandleIdx) const;
    std::uint64_t hitTestMeasurementBody(const QPointF &widgetPos) const;
    void commitDraftMeasurement();
    void updateCursorForMode();

    imaging::ImageDocument *document_ = nullptr;
    std::unique_ptr<imaging::ImageDocument> ownedFallbackDoc_;

    QImage display_;
    bool displayDirty_ = true;
    imaging::ImageBuffer filterPreviewBuffer_;
    std::uint64_t displayedBufferId_ = 0;
    std::uint64_t displayMappingVersion_ = 1;
    std::uint64_t displayedMappingVersion_ = 0;
    std::uint64_t overlayRevision_ = 1;

    // Cached W/L/gamma/invert lookup table (avoids rebuilding 65536-entry LUT on every frame)
    std::vector<quint8> cachedLut_;
    bool lutValid_ = false;
    bool lutSixteenBit_ = false;
    double lutCenter_ = 0.0;
    double lutWidth_ = 0.0;
    double lutGamma_ = 1.0;
    bool lutInvert_ = false;

    ViewState state_;
    FrameStats stats_;
    bool showingRawComparison_ = false;
    bool showHistogramOverlay_ = false;
    bool fitPending_ = false;
    bool panning_ = false;
    bool windowing_ = false;
    QPointF lastMouse_;

    // Interactive metrology UI state (selection & draft only — committed items live in ImageDocument)
    ToolMode toolMode_ = ToolMode::Pan;
    std::uint64_t selectedMeasurementId_ = 0;
    std::optional<proc::MeasurementItem> draft_;
    QPointF hoverImagePt_;
    bool draggingHandle_ = false;
    std::uint64_t draggingId_ = 0;
    int draggingHandleIdx_ = -1;
    proc::MeasurementItem dragStartSnapshot_;
    QElapsedTimer interactiveMetrologyTimer_;

    QImage defectOverlayMask_;
    QImage defectOverlayRgba_;
    bool showDefectOverlay_ = false;

    CrosshairConfig crosshair_;
    bool draggingCrosshair_ = false;

    std::unique_ptr<ui::IImageViewportRenderer> renderer_;
    ui::PseudocolorLut pseudocolorLut_ = ui::PseudocolorLut::Grayscale;
    bool highlightSaturation_ = false;
    bool useCalibratedDisplay_ = false;
    bool compactProbeReadout_ = true;
};

} // namespace ct
