#pragma once

// Minimal grayscale image viewport used by each image window.
//
// It is deliberately independent from the docking layer: it owns one image and
// one display state (zoom, pan, window/level, invert). Window management never
// creates a second image pipeline and moving a dock never reloads the image.

#include <QImage>
#include <QWidget>

#include <array>
#include <cstdint>
#include <functional>

namespace ct {

class ImageCanvas final : public QWidget {
public:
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
    void setImage(const QImage &image);
    // Zero-reset live frame update: reuses pre-allocated 16-bit buffer and
    // preserves current zoom, pan, window/level, and invert (Section 11).
    void updateLiveMono16Frame(int width, int height,
                               const std::uint16_t *pixels,
                               int validBits = 16,
                               const QString &formatLabel = QStringLiteral("Mono16 Live"));
    void clear();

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
    void clampPan();
    void notifyStateChanged();
    void updateProbe(const QPointF &position);
    void recomputeStats();

    QImage image_;
    QImage display_;
    QString sourcePath_;
    QString formatDescription_;
    ViewState state_;
    FrameStats stats_;
    int validBits_ = 16;
    bool sixteenBit_ = false;
    bool showHistogramOverlay_ = false;
    bool fitPending_ = false;
    bool panning_ = false;
    bool windowing_ = false;
    QPointF lastMouse_;
};

} // namespace ct
