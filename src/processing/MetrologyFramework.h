#pragma once

#include <QPointF>
#include <QString>
#include <QVector>

#include <opencv2/core.hpp>

#include <cstdint>
#include <memory>
#include <vector>

namespace ct::proc {

enum class MeasurementKind {
    Line,
    Angle,
    Circle,
    Ellipse,
    Rectangle,
    Polygon,
    Profile
};

enum class EdgePolarity {
    Any,
    DarkToBright,
    BrightToDark
};

enum class EdgeDetectorMode {
    Caliper1D,        // OpenCV rotated-strip 1D Gaussian-derivative sub-pixel caliper
    StegerEdgesSubPix // GitHub songyuncen/EdgesSubPix (BSD-3-Clause) + caliper projection
};

struct EdgeDetectOptions {
    bool enabled = true;
    EdgeDetectorMode mode = EdgeDetectorMode::Caliper1D;
    int bandWidthPx = 5;            // Perpendicular averaging width (1..21 px)
    double smoothSigma = 1.5;       // 1D Gaussian smoothing sigma
    double gradientThresholdRatio = 0.25; // Fraction of max |grad| in corridor
    EdgePolarity polarity = EdgePolarity::Any;
};

struct RoiPixelStats {
    bool valid = false;
    std::uint64_t pixelCount = 0;
    double minVal = 0.0;
    double maxVal = 0.0;
    double meanVal = 0.0;
    double stdDev = 0.0;
    double medianVal = 0.0;
    double p05Val = 0.0;
    double p95Val = 0.0;
    double snr = 0.0;
    double cnr = 0.0; // Optional CNR vs selected reference background ROI
};

struct LineProfileSample {
    double distancePx = 0.0;
    double distanceMm = 0.0;
    double imageX = 0.0;
    double imageY = 0.0;
    double intensity = 0.0;
    double gradient = 0.0;
};

struct LineProfileData {
    bool valid = false;
    QPointF p1;
    QPointF p2;
    int bandWidthPx = 1;
    double totalLengthPx = 0.0;
    double pixelSpacingMm = 0.0;
    double minVal = 0.0;
    double maxVal = 0.0;
    double meanVal = 0.0;
    double stdDev = 0.0;
    double maxAbsGrad = 0.0;
    std::vector<LineProfileSample> samples;
};

struct MeasurementItem {
    std::uint64_t id = 0;
    MeasurementKind kind = MeasurementKind::Line;
    QString label;

    // Image-space control points:
    //   Line / Profile: [P1, P2]
    //   Angle:          [P1, Vertex, P2]
    //   Circle:         [Center, RimPoint]
    //   Ellipse:        [TopLeft, BottomRight]
    //   Rectangle:      [TopLeft, BottomRight]
    //   Polygon:        [V0, V1, ..., Vn-1]
    QVector<QPointF> points;

    // Auto-edge detection result (Line only)
    bool autoEdgeEnabled = true;
    bool edgeDetected = false;
    QPointF edgePoint1;
    QPointF edgePoint2;
    double edgeDistancePx = 0.0;
    double fullLengthPx = 0.0;
    int caliperBandWidthPx = 5;

    // Geometric measurements (px / deg)
    double angleDeg = 0.0;
    double reflexAngleDeg = 0.0;
    double areaPx2 = 0.0;
    double perimeterPx = 0.0;
    double widthPx = 0.0;
    double heightPx = 0.0;
    double radiusPx = 0.0;

    // Interior raw pixel statistics (Area ROIs & Profile line summary)
    RoiPixelStats roiStats;

    QString primaryDisplayText(double pixelSpacingMm) const;
    QString secondaryDisplayText(double pixelSpacingMm) const;
};

// Extensible metrology tool descriptor so new measurement tools register cleanly.
class IMeasurementToolDescriptor {
public:
    virtual ~IMeasurementToolDescriptor() = default;
    virtual QString id() const = 0;
    virtual QString displayName() const = 0;
    virtual QString iconName() const = 0;
    virtual QString tooltip() const = 0;
    virtual MeasurementKind kind() const = 0;
    virtual bool supportsAutoEdge() const { return false; }
    virtual void computeMetrics(MeasurementItem &item,
                                const cv::Mat &src,
                                const EdgeDetectOptions &edgeOpts) const = 0;
};

class MeasurementToolRegistry final {
public:
    static MeasurementToolRegistry &instance();

    void registerTool(std::shared_ptr<IMeasurementToolDescriptor> tool);
    std::vector<std::shared_ptr<IMeasurementToolDescriptor>> all() const;
    std::shared_ptr<IMeasurementToolDescriptor> find(MeasurementKind kind) const;
    std::shared_ptr<IMeasurementToolDescriptor> findById(const QString &id) const;

private:
    MeasurementToolRegistry();
    std::vector<std::shared_ptr<IMeasurementToolDescriptor>> tools_;
};

// Standalone computation helpers (callable directly from ImageCanvas & unit tests)
bool detectLineSubpixelEdges(const cv::Mat &src,
                             const QPointF &p1,
                             const QPointF &p2,
                             const EdgeDetectOptions &opts,
                             QPointF *outEdge1,
                             QPointF *outEdge2);

LineProfileData extractLineProfile(const cv::Mat &src,
                                   const QPointF &p1,
                                   const QPointF &p2,
                                   int bandWidthPx = 1,
                                   double pixelSpacingMm = 0.0);

QString exportLineProfileCsv(const LineProfileData &profile);

// Computes Contrast-to-Noise Ratio: |mean(target) - mean(bg)| / sqrt(0.5*(stdT^2 + stdBg^2))
double computeRoiCnr(const RoiPixelStats &target, const RoiPixelStats &background);

// Build binary 8U ROI mask matching a MeasurementItem (returns empty for non-area shapes)
cv::Mat buildMeasurementMask(const MeasurementItem &item, const cv::Size &imageSize);

void recomputeMeasurement(MeasurementItem &item,
                          const cv::Mat &src,
                          const EdgeDetectOptions &edgeOpts);

QString exportMeasurementsCsv(const std::vector<MeasurementItem> &items,
                              double pixelSpacingMm);

QString measurementKindName(MeasurementKind kind);

} // namespace ct::proc
