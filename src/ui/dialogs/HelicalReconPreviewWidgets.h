#pragma once

#include "processing/helical/HelicalTypes.h"

#include <QImage>
#include <QRectF>
#include <QString>
#include <QWidget>

#include <vector>

namespace ct::detail {

// VG-style interactive orthogonal helical scout radiogram canvas.
// Displays overlaid opposing cardinal angles (0+180 deg Y-Z or 90+270 deg X-Z)
// with real-time COR realignment, PI-complete Z guides, draggable/resizable 3D ROI box,
// and preview Z line.
class OrthogonalRoiCanvas final : public QWidget {
    Q_OBJECT
public:
    enum class AxisKind {
        Front0DegYZ = 0, // Horizontal = Y (mm), Vertical = Z (mm): 0° + 180° mirrored
        Side90DegXZ = 1, // Horizontal = X (mm), Vertical = Z (mm): 90° + 270° mirrored
    };

    enum class OverlayMode {
        MaxEnvelope = 0,  // Per-pixel max(primary, opposite) grayscale outer envelope
        DualColor = 1,    // Cyan (0°/90°) + Amber-Orange (180°/270° mirrored) alignment overlay
        PrimaryOnly = 2,  // 0° or 90° only
        OppositeOnly = 3, // 180° or 270° mirrored only
    };

    explicit OrthogonalRoiCanvas(AxisKind axis, QWidget *parent = nullptr);

    AxisKind axisKind() const noexcept { return axis_; }
    void setDualScoutData(const std::vector<float> &primaryPixels,
                          const std::vector<float> &oppositePixels,
                          int width,
                          int height,
                          double uMinMm,
                          double uMaxMm,
                          double zMinMm,
                          double zMaxMm,
                          double validZMinMm,
                          double validZMaxMm,
                          double baseCorPx,
                          double isoMmPerDetPx,
                          double shiftSignPrimary,
                          double shiftSignOpposite,
                          int primaryAngleDeg = -1,
                          int oppositeAngleDeg = -1);
    void setOverlayMode(OverlayMode mode);
    void setCurrentCorPx(double corPx);
    void clearScout();
    bool hasScout() const noexcept { return !image_.isNull(); }
    bool hasPrimaryView() const noexcept;
    bool hasOppositeView() const noexcept;
    QString currentDisplayTitle() const;
    QString currentPlaceholderText() const;
    QImage renderedCompositeImage() const { return image_; }

    void setRoiMm(double uMinMm, double uMaxMm, double zMinMm, double zMaxMm);
    void setPreviewZMm(double zMm);

signals:
    void roiEdited(double uMinMm, double uMaxMm, double zMinMm, double zMaxMm);
    void previewZSelected(double zMm);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;

private:
    enum class DragMode {
        None = 0,
        MoveBox,
        Left,
        Right,
        Top,
        Bottom,
        TopLeft,
        TopRight,
        BottomLeft,
        BottomRight,
        MoveZLine,
    };

    void rebuildCompositeImage();
    QRectF imageTargetRect() const;
    QPointF mmToWidget(double uMm, double zMm) const;
    QPointF widgetToMm(const QPointF &pos) const;
    QRectF roiWidgetRect() const;
    DragMode hitTest(const QPointF &pos) const;
    void updateHoverCursor(const QPointF &pos);

    AxisKind axis_;
    OverlayMode overlayMode_ = OverlayMode::MaxEnvelope;
    int dataWidth_ = 0;
    int dataHeight_ = 0;
    std::vector<float> primaryPixels_;
    std::vector<float> oppositePixels_;
    float dispLo_ = 0.0f;
    float dispHi_ = 1.0f;
    double baseCorPx_ = 0.0;
    double currentCorPx_ = 0.0;
    double isoMmPerDetPx_ = 0.0;
    double shiftSignPrimary_ = 1.0;
    double shiftSignOpposite_ = -1.0;
    int primaryAngleDeg_ = 0;
    int oppositeAngleDeg_ = 180;

    QImage image_;
    bool scoutLoaded_ = false;
    double dataUMinMm_ = -36.0;
    double dataUMaxMm_ = 36.0;
    double dataZMinMm_ = -200.0;
    double dataZMaxMm_ = 200.0;
    double validZMinMm_ = -188.0;
    double validZMaxMm_ = 188.0;
    bool hasValidZGuides_ = false;

    double roiUMinMm_ = -34.0;
    double roiUMaxMm_ = 34.0;
    double roiZMinMm_ = -188.0;
    double roiZMaxMm_ = 188.0;
    double previewZMm_ = 0.0;

    DragMode dragMode_ = DragMode::None;
    QPointF dragStartMm_;
    double startUMin_ = 0.0;
    double startUMax_ = 0.0;
    double startZMin_ = 0.0;
    double startZMax_ = 0.0;
};

// Horizontal strip of clickable multi-COR reconstructed candidate tiles.
// Allows instant visual verification and one-click selection of sub-pixel COR.
class CorCandidateStripWidget final : public QWidget {
    Q_OBJECT
public:
    explicit CorCandidateStripWidget(QWidget *parent = nullptr);

    void setCandidates(const std::vector<helical::CorCandidate> &candidates, double bestCorPx);
    void setSelectedCorPx(double corPx);
    void clearCandidates();
    bool hasCandidates() const noexcept { return !tiles_.empty(); }

signals:
    void candidateSelected(int index, double uCorPx);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    struct Tile {
        double uCorPx = 0.0;
        double score = 0.0;
        bool isBest = false;
        QImage image;
        QRect rect;
    };

    void relayoutTiles() const;
    int hitTestTile(const QPoint &pos) const;

    mutable std::vector<Tile> tiles_;
    double selectedCorPx_ = -1.0;
    int hoverIndex_ = -1;
};

} // namespace ct::detail
