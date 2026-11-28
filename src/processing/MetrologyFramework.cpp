#include "MetrologyFramework.h"
#include "CvQtBridge.h"

#include "../../third_party/edges_subpix/EdgesSubPix.h"

#include <opencv2/imgproc.hpp>

#include <QTextStream>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace ct::proc {
namespace {

constexpr double kPi = 3.14159265358979323846;

double distPts(const QPointF &a, const QPointF &b) {
    return std::hypot(b.x() - a.x(), b.y() - a.y());
}

RoiPixelStats computeMaskStats(const cv::Mat &src, const cv::Mat &mask) {
    RoiPixelStats st;
    if (src.empty() || mask.empty()) return st;
    const int count = cv::countNonZero(mask);
    if (count <= 0) return st;

    double minV = 0.0, maxV = 0.0;
    cv::minMaxLoc(src, &minV, &maxV, nullptr, nullptr, mask);
    cv::Scalar meanS, stdS;
    cv::meanStdDev(src, meanS, stdS, mask);

    st.valid = true;
    st.pixelCount = static_cast<std::uint64_t>(count);
    st.minVal = minV;
    st.maxVal = maxV;
    st.meanVal = meanS[0];
    st.stdDev = stdS[0];
    st.snr = (st.stdDev > 1e-9) ? (st.meanVal / st.stdDev) : 0.0;
    return st;
}

// 1D Gaussian first-derivative sub-pixel caliper over a rotated OpenCV strip
bool detectEdgesCaliper1D(const cv::Mat &src,
                          const QPointF &p1,
                          const QPointF &p2,
                          const EdgeDetectOptions &opts,
                          QPointF *outEdge1,
                          QPointF *outEdge2) {
    if (src.empty()) return false;
    const double dx = p2.x() - p1.x();
    const double dy = p2.y() - p1.y();
    const double len = std::hypot(dx, dy);
    if (len < 4.0) return false;

    const double ux = dx / len;
    const double uy = dy / len;
    const double nx = -uy;
    const double ny = ux;

    const double step = 0.5; // 0.5 px oversampling along line
    const int nSamples = std::max(8, static_cast<int>(std::ceil(len / step)) + 1);
    const int halfBand = std::clamp(opts.bandWidthPx, 1, 21) / 2;

    cv::Mat f32;
    src.convertTo(f32, CV_32F);

    // Sample perpendicular band using OpenCV bilinear getRectSubPix
    std::vector<double> profile(static_cast<std::size_t>(nSamples), 0.0);
    cv::Mat patch(1, 1, CV_32FC1);
    for (int i = 0; i < nSamples; ++i) {
        const double t = std::min(len, i * step);
        const double cx = p1.x() + ux * t;
        const double cy = p1.y() + uy * t;
        double acc = 0.0;
        int cnt = 0;
        for (int b = -halfBand; b <= halfBand; ++b) {
            const float sx = static_cast<float>(cx + nx * b);
            const float sy = static_cast<float>(cy + ny * b);
            if (sx < 0.0f || sy < 0.0f ||
                sx > static_cast<float>(f32.cols - 1) ||
                sy > static_cast<float>(f32.rows - 1)) {
                continue;
            }
            cv::getRectSubPix(f32, cv::Size(1, 1), cv::Point2f(sx, sy), patch);
            acc += static_cast<double>(patch.at<float>(0, 0));
            ++cnt;
        }
        profile[static_cast<std::size_t>(i)] = (cnt > 0) ? (acc / cnt) : 0.0;
    }

    // Build 1D Gaussian first-derivative kernel in oversampled coordinates
    const double sigmaS = std::clamp(opts.smoothSigma, 0.5, 6.0) / step;
    const int kr = std::max(2, static_cast<int>(std::ceil(3.0 * sigmaS)));
    std::vector<double> dKernel(static_cast<std::size_t>(2 * kr + 1), 0.0);
    double normSum = 0.0;
    for (int k = -kr; k <= kr; ++k) {
        const double v = (-static_cast<double>(k) / (sigmaS * sigmaS)) *
                         std::exp(-(k * k) / (2.0 * sigmaS * sigmaS));
        dKernel[static_cast<std::size_t>(k + kr)] = v;
        if (k > 0) normSum += std::abs(v);
    }
    if (normSum > 1e-12) {
        for (auto &v : dKernel) v /= normSum;
    }

    // Convolve 1D profile with Gaussian derivative (sign: positive = dark->bright)
    std::vector<double> grad(static_cast<std::size_t>(nSamples), 0.0);
    double maxAbsGrad = 0.0;
    for (int i = 0; i < nSamples; ++i) {
        double g = 0.0;
        for (int k = -kr; k <= kr; ++k) {
            const int idx = std::clamp(i + k, 0, nSamples - 1);
            // Reverse sign so profile[i+1] - profile[i-1] > 0 gives positive grad
            g -= profile[static_cast<std::size_t>(idx)] *
                 dKernel[static_cast<std::size_t>(k + kr)];
        }
        grad[static_cast<std::size_t>(i)] = g;
        maxAbsGrad = std::max(maxAbsGrad, std::abs(g));
    }

    const double minFloor = dynamicRangeMax(src) * 0.012;
    const double thresh = std::max(minFloor,
                                   maxAbsGrad * std::clamp(opts.gradientThresholdRatio, 0.05, 0.85));
    if (maxAbsGrad < minFloor) {
        return false; // Flat/uniform background — no physical edge present!
    }

    struct Peak {
        double subIdx = 0.0;
        double strength = 0.0;
    };
    std::vector<Peak> peaks;
    for (int i = 2; i < nSamples - 2; ++i) {
        const double g = grad[static_cast<std::size_t>(i)];
        if (opts.polarity == EdgePolarity::DarkToBright && g <= 0.0) continue;
        if (opts.polarity == EdgePolarity::BrightToDark && g >= 0.0) continue;
        const double ag = std::abs(g);
        if (ag < thresh) continue;
        const double agPrev = std::abs(grad[static_cast<std::size_t>(i - 1)]);
        const double agNext = std::abs(grad[static_cast<std::size_t>(i + 1)]);
        if (ag >= agPrev && ag > agNext) {
            // 3-point parabolic sub-pixel peak refinement
            const double denom = agPrev - 2.0 * ag + agNext;
            double delta = 0.0;
            if (std::abs(denom) > 1e-12) {
                delta = std::clamp(0.5 * (agPrev - agNext) / denom, -0.5, 0.5);
            }
            peaks.push_back({static_cast<double>(i) + delta, ag});
        }
    }

    if (peaks.size() < 2) {
        return false;
    }

    // Select the outermost significant edge pair (first edge near P1, last edge near P2)
    // provided they are separated by at least 2.0 px.
    const double t1 = peaks.front().subIdx * step;
    const double t2 = peaks.back().subIdx * step;
    if (std::abs(t2 - t1) < 2.0) {
        return false;
    }
    if (outEdge1) *outEdge1 = QPointF(p1.x() + ux * t1, p1.y() + uy * t1);
    if (outEdge2) *outEdge2 = QPointF(p1.x() + ux * t2, p1.y() + uy * t2);
    return true;
}

// GitHub songyuncen/EdgesSubPix (Steger 2nd-order facet model) sub-pixel edge snapping
// inside the caliper corridor ROI, with fallback to Caliper1D.
bool detectEdgesSteger(const cv::Mat &src,
                       const QPointF &p1,
                       const QPointF &p2,
                       const EdgeDetectOptions &opts,
                       QPointF *outEdge1,
                       QPointF *outEdge2) {
    if (src.empty()) return false;
    const double dx = p2.x() - p1.x();
    const double dy = p2.y() - p1.y();
    const double len = std::hypot(dx, dy);
    if (len < 4.0) return false;

    const double ux = dx / len;
    const double uy = dy / len;
    const double halfBand = std::max(2.0, std::clamp(opts.bandWidthPx, 1, 21) * 0.5);
    const int margin = static_cast<int>(std::ceil(halfBand)) + 6;

    const int x0 = std::max(0, static_cast<int>(std::floor(std::min(p1.x(), p2.x()))) - margin);
    const int y0 = std::max(0, static_cast<int>(std::floor(std::min(p1.y(), p2.y()))) - margin);
    const int x1 = std::min(src.cols - 1,
                            static_cast<int>(std::ceil(std::max(p1.x(), p2.x()))) + margin);
    const int y1 = std::min(src.rows - 1,
                            static_cast<int>(std::ceil(std::max(p1.y(), p2.y()))) + margin);
    const cv::Rect roi(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
    if (roi.width < 8 || roi.height < 8) {
        return detectEdgesCaliper1D(src, p1, p2, opts, outEdge1, outEdge2);
    }

    // Local dynamic-range normalized 8-bit patch for Steger EdgesSubPix
    cv::Mat patch = src(roi);
    double minV = 0.0, maxV = 0.0;
    cv::minMaxLoc(patch, &minV, &maxV);
    if (maxV - minV < dynamicRangeMax(src) * 0.015) {
        return false;
    }
    cv::Mat patch8u;
    patch.convertTo(patch8u, CV_8UC1, 255.0 / std::max(1.0, maxV - minV),
                    -minV * 255.0 / std::max(1.0, maxV - minV));

    const int highT = std::clamp(static_cast<int>(std::lround(opts.gradientThresholdRatio * 80.0)), 8, 60);
    const int lowT = std::max(4, highT / 2);
    std::vector<Contour> contours;
    EdgesSubPix(patch8u, std::clamp(opts.smoothSigma, 0.8, 3.0), lowT, highT, contours);

    struct Hit {
        double t = 0.0;
        double perpDist = 0.0;
        QPointF pt;
    };
    std::vector<Hit> hits;
    for (const auto &c : contours) {
        for (const auto &pt : c.points) {
            const double gx = pt.x + x0;
            const double gy = pt.y + y0;
            const double rx = gx - p1.x();
            const double ry = gy - p1.y();
            const double t = rx * ux + ry * uy;
            const double perp = std::abs(-rx * uy + ry * ux);
            if (t >= 0.0 && t <= len && perp <= halfBand) {
                hits.push_back({t, perp, QPointF(gx, gy)});
            }
        }
    }
    if (hits.size() < 2) {
        return detectEdgesCaliper1D(src, p1, p2, opts, outEdge1, outEdge2);
    }

    std::sort(hits.begin(), hits.end(),
              [](const Hit &a, const Hit &b) { return a.t < b.t; });
    const double tFirst = hits.front().t;
    const double tLast = hits.back().t;
    if (tLast - tFirst < 2.0) {
        return detectEdgesCaliper1D(src, p1, p2, opts, outEdge1, outEdge2);
    }

    // Refine first/last cluster center along line
    auto averageCluster = [&](double targetT) -> QPointF {
        double sumT = 0.0;
        int cnt = 0;
        for (const auto &h : hits) {
            if (std::abs(h.t - targetT) <= 1.5) {
                sumT += h.t;
                ++cnt;
            }
        }
        const double avgT = (cnt > 0) ? (sumT / cnt) : targetT;
        return QPointF(p1.x() + ux * avgT, p1.y() + uy * avgT);
    };

    if (outEdge1) *outEdge1 = averageCluster(tFirst);
    if (outEdge2) *outEdge2 = averageCluster(tLast);
    return true;
}

// ============================================================================
// Registered Extensible Measurement Tool Descriptors
// ============================================================================

class LineToolDescriptor final : public IMeasurementToolDescriptor {
public:
    QString id() const override { return QStringLiteral("measure.line"); }
    QString displayName() const override { return QStringLiteral("直线测量"); }
    QString iconName() const override { return QStringLiteral("ruler"); }
    QString tooltip() const override {
        return QStringLiteral("两点直线测距，支持自动亚像素边界识别");
    }
    MeasurementKind kind() const override { return MeasurementKind::Line; }
    bool supportsAutoEdge() const override { return true; }
    void computeMetrics(MeasurementItem &item, const cv::Mat &src,
                        const EdgeDetectOptions &edgeOpts) const override {
        if (item.points.size() < 2) return;
        item.fullLengthPx = distPts(item.points[0], item.points[1]);
        item.caliperBandWidthPx = edgeOpts.bandWidthPx;
        item.edgeDetected = false;
        item.edgeDistancePx = item.fullLengthPx;
        if (item.autoEdgeEnabled && edgeOpts.enabled && !src.empty()) {
            QPointF e1, e2;
            if (detectLineSubpixelEdges(src, item.points[0], item.points[1],
                                        edgeOpts, &e1, &e2)) {
                item.edgeDetected = true;
                item.edgePoint1 = e1;
                item.edgePoint2 = e2;
                item.edgeDistancePx = distPts(e1, e2);
            }
        }
    }
};

class AngleToolDescriptor final : public IMeasurementToolDescriptor {
public:
    QString id() const override { return QStringLiteral("measure.angle"); }
    QString displayName() const override { return QStringLiteral("角度测量"); }
    QString iconName() const override { return QStringLiteral("triangle"); }
    QString tooltip() const override {
        return QStringLiteral("三点角度测量（起点 → 顶点 → 终点）");
    }
    MeasurementKind kind() const override { return MeasurementKind::Angle; }
    void computeMetrics(MeasurementItem &item, const cv::Mat &,
                        const EdgeDetectOptions &) const override {
        if (item.points.size() < 3) return;
        const QPointF v = item.points[1];
        const QPointF u = item.points[0] - v;
        const QPointF w = item.points[2] - v;
        const double nu = std::hypot(u.x(), u.y());
        const double nw = std::hypot(w.x(), w.y());
        if (nu < 1e-9 || nw < 1e-9) {
            item.angleDeg = 0.0;
            item.reflexAngleDeg = 360.0;
            return;
        }
        const double cosA = std::clamp((u.x() * w.x() + u.y() * w.y()) / (nu * nw), -1.0, 1.0);
        item.angleDeg = std::acos(cosA) * 180.0 / kPi;
        item.reflexAngleDeg = 360.0 - item.angleDeg;
    }
};

class CircleToolDescriptor final : public IMeasurementToolDescriptor {
public:
    QString id() const override { return QStringLiteral("measure.circle"); }
    QString displayName() const override { return QStringLiteral("圆形面积"); }
    QString iconName() const override { return QStringLiteral("circle_line"); }
    QString tooltip() const override {
        return QStringLiteral("圆心拖动测圆面积、直径、周长与 ROI 灰度统计");
    }
    MeasurementKind kind() const override { return MeasurementKind::Circle; }
    void computeMetrics(MeasurementItem &item, const cv::Mat &src,
                        const EdgeDetectOptions &) const override {
        if (item.points.size() < 2) return;
        const QPointF c = item.points[0];
        const double r = distPts(c, item.points[1]);
        item.radiusPx = r;
        item.widthPx = 2.0 * r;
        item.heightPx = 2.0 * r;
        item.areaPx2 = kPi * r * r;
        item.perimeterPx = 2.0 * kPi * r;
        if (!src.empty() && r >= 1.0) {
            cv::Mat mask = cv::Mat::zeros(src.size(), CV_8UC1);
            cv::circle(mask, cv::Point(static_cast<int>(std::lround(c.x())),
                                       static_cast<int>(std::lround(c.y()))),
                       static_cast<int>(std::lround(r)), cv::Scalar(255), cv::FILLED);
            item.roiStats = computeMaskStats(src, mask);
        }
    }
};

class EllipseToolDescriptor final : public IMeasurementToolDescriptor {
public:
    QString id() const override { return QStringLiteral("measure.ellipse"); }
    QString displayName() const override { return QStringLiteral("椭圆/圆面积"); }
    QString iconName() const override { return QStringLiteral("circle_line"); }
    QString tooltip() const override {
        return QStringLiteral("拖动测椭圆面积，按住 Shift 保持正圆；自动计算周长与 ROI 灰度统计");
    }
    MeasurementKind kind() const override { return MeasurementKind::Ellipse; }
    void computeMetrics(MeasurementItem &item, const cv::Mat &src,
                        const EdgeDetectOptions &) const override {
        if (item.points.size() < 2) return;
        const double w = std::abs(item.points[1].x() - item.points[0].x());
        const double h = std::abs(item.points[1].y() - item.points[0].y());
        const double a = w * 0.5;
        const double b = h * 0.5;
        item.widthPx = w;
        item.heightPx = h;
        item.radiusPx = (std::abs(w - h) < 0.5) ? ((a + b) * 0.5) : 0.0;
        item.areaPx2 = kPi * a * b;
        // Ramanujan accurate ellipse perimeter approximation
        item.perimeterPx = (a + b > 1e-9)
                               ? kPi * (3.0 * (a + b) -
                                        std::sqrt(std::max(0.0, (3.0 * a + b) * (a + 3.0 * b))))
                               : 0.0;
        if (!src.empty() && a >= 1.0 && b >= 1.0) {
            const double cx = (item.points[0].x() + item.points[1].x()) * 0.5;
            const double cy = (item.points[0].y() + item.points[1].y()) * 0.5;
            cv::Mat mask = cv::Mat::zeros(src.size(), CV_8UC1);
            cv::ellipse(mask,
                        cv::Point(static_cast<int>(std::lround(cx)),
                                  static_cast<int>(std::lround(cy))),
                        cv::Size(static_cast<int>(std::lround(a)),
                                 static_cast<int>(std::lround(b))),
                        0.0, 0.0, 360.0, cv::Scalar(255), cv::FILLED);
            item.roiStats = computeMaskStats(src, mask);
        }
    }
};

class RectangleToolDescriptor final : public IMeasurementToolDescriptor {
public:
    QString id() const override { return QStringLiteral("measure.rect"); }
    QString displayName() const override { return QStringLiteral("矩形面积"); }
    QString iconName() const override { return QStringLiteral("draw_shape"); }
    QString tooltip() const override {
        return QStringLiteral("对角拖动测矩形面积、宽高、周长与 ROI 灰度统计");
    }
    MeasurementKind kind() const override { return MeasurementKind::Rectangle; }
    void computeMetrics(MeasurementItem &item, const cv::Mat &src,
                        const EdgeDetectOptions &) const override {
        if (item.points.size() < 2) return;
        const double x0 = std::min(item.points[0].x(), item.points[1].x());
        const double y0 = std::min(item.points[0].y(), item.points[1].y());
        const double x1 = std::max(item.points[0].x(), item.points[1].x());
        const double y1 = std::max(item.points[0].y(), item.points[1].y());
        item.widthPx = x1 - x0;
        item.heightPx = y1 - y0;
        item.areaPx2 = item.widthPx * item.heightPx;
        item.perimeterPx = 2.0 * (item.widthPx + item.heightPx);
        if (!src.empty() && item.widthPx >= 1.0 && item.heightPx >= 1.0) {
            cv::Rect r(static_cast<int>(std::floor(x0)),
                       static_cast<int>(std::floor(y0)),
                       static_cast<int>(std::ceil(item.widthPx)),
                       static_cast<int>(std::ceil(item.heightPx)));
            r &= cv::Rect(0, 0, src.cols, src.rows);
            if (r.width > 0 && r.height > 0) {
                cv::Mat mask = cv::Mat::zeros(src.size(), CV_8UC1);
                cv::rectangle(mask, r, cv::Scalar(255), cv::FILLED);
                item.roiStats = computeMaskStats(src, mask);
            }
        }
    }
};

class PolygonToolDescriptor final : public IMeasurementToolDescriptor {
public:
    QString id() const override { return QStringLiteral("measure.polygon"); }
    QString displayName() const override { return QStringLiteral("多边形面积"); }
    QString iconName() const override { return QStringLiteral("pentagon"); }
    QString tooltip() const override {
        return QStringLiteral("连续点击添加顶点、双击或右键闭合测任意多边形面积与 ROI 统计");
    }
    MeasurementKind kind() const override { return MeasurementKind::Polygon; }
    void computeMetrics(MeasurementItem &item, const cv::Mat &src,
                        const EdgeDetectOptions &) const override {
        if (item.points.size() < 3) {
            item.areaPx2 = 0.0;
            item.perimeterPx = 0.0;
            return;
        }
        std::vector<cv::Point2f> polyF;
        std::vector<cv::Point> polyI;
        polyF.reserve(static_cast<std::size_t>(item.points.size()));
        polyI.reserve(static_cast<std::size_t>(item.points.size()));
        for (const auto &p : item.points) {
            polyF.emplace_back(static_cast<float>(p.x()), static_cast<float>(p.y()));
            polyI.emplace_back(static_cast<int>(std::lround(p.x())),
                               static_cast<int>(std::lround(p.y())));
        }
        // OpenCV native Shoelace area & perimeter
        item.areaPx2 = cv::contourArea(polyF);
        item.perimeterPx = cv::arcLength(polyF, true);
        if (!src.empty()) {
            cv::Mat mask = cv::Mat::zeros(src.size(), CV_8UC1);
            std::vector<std::vector<cv::Point>> pts{polyI};
            cv::fillPoly(mask, pts, cv::Scalar(255));
            item.roiStats = computeMaskStats(src, mask);
        }
    }
};

} // namespace

QString measurementKindName(MeasurementKind kind) {
    switch (kind) {
    case MeasurementKind::Line: return QStringLiteral("直线");
    case MeasurementKind::Angle: return QStringLiteral("角度");
    case MeasurementKind::Circle: return QStringLiteral("圆形");
    case MeasurementKind::Ellipse: return QStringLiteral("椭圆");
    case MeasurementKind::Rectangle: return QStringLiteral("矩形");
    case MeasurementKind::Polygon: return QStringLiteral("多边形");
    }
    return QStringLiteral("测量");
}

QString MeasurementItem::primaryDisplayText(double pixelSpacingMm) const {
    const bool hasMm = (pixelSpacingMm > 1e-9);
    switch (kind) {
    case MeasurementKind::Line: {
        const double dPx = edgeDetected ? edgeDistancePx : fullLengthPx;
        const QString prefix =
            (autoEdgeEnabled && edgeDetected) ? QStringLiteral("边界 ") : QStringLiteral("长度 ");
        return hasMm
                   ? QStringLiteral("%1%2 mm (%3 px)")
                         .arg(prefix)
                         .arg(dPx * pixelSpacingMm, 0, 'f', 3)
                         .arg(dPx, 0, 'f', 2)
                   : QStringLiteral("%1%2 px").arg(prefix).arg(dPx, 0, 'f', 2);
    }
    case MeasurementKind::Angle:
        return QStringLiteral("%1° (优角 %2°)")
            .arg(angleDeg, 0, 'f', 2)
            .arg(reflexAngleDeg, 0, 'f', 1);
    case MeasurementKind::Circle:
    case MeasurementKind::Ellipse:
    case MeasurementKind::Rectangle:
    case MeasurementKind::Polygon:
        return hasMm
                   ? QStringLiteral("面积 %1 mm² (%2 px²)")
                         .arg(areaPx2 * pixelSpacingMm * pixelSpacingMm, 0, 'f', 3)
                         .arg(areaPx2, 0, 'f', 1)
                   : QStringLiteral("面积 %1 px²").arg(areaPx2, 0, 'f', 1);
    }
    return {};
}

QString MeasurementItem::secondaryDisplayText(double pixelSpacingMm) const {
    const bool hasMm = (pixelSpacingMm > 1e-9);
    if (kind == MeasurementKind::Line) {
        if (autoEdgeEnabled && edgeDetected) {
            return QStringLiteral("全长 %1 px · 已自动吸附双边界")
                .arg(fullLengthPx, 0, 'f', 2);
        }
        if (autoEdgeEnabled && !edgeDetected) {
            return QStringLiteral("未检出双边界（显示端点全长）");
        }
        return QStringLiteral("手动两点测距");
    }
    if (kind == MeasurementKind::Angle) {
        return QStringLiteral("三点夹角测量");
    }
    QString geom;
    if (kind == MeasurementKind::Circle ||
        (kind == MeasurementKind::Ellipse && radiusPx > 0.0)) {
        const double r = (kind == MeasurementKind::Circle) ? radiusPx : radiusPx;
        geom = hasMm
                   ? QStringLiteral("圆 D=%1 mm (R=%2) · 周长 %3 mm")
                         .arg(2.0 * r * pixelSpacingMm, 0, 'f', 3)
                         .arg(r * pixelSpacingMm, 0, 'f', 3)
                         .arg(perimeterPx * pixelSpacingMm, 0, 'f', 3)
                   : QStringLiteral("圆 D=%1 px (R=%2) · 周长 %3 px")
                         .arg(2.0 * r, 0, 'f', 2)
                         .arg(r, 0, 'f', 2)
                         .arg(perimeterPx, 0, 'f', 2);
    } else if (kind == MeasurementKind::Ellipse || kind == MeasurementKind::Rectangle) {
        geom = hasMm
                   ? QStringLiteral("%1×%2 mm · 周长 %3 mm")
                         .arg(widthPx * pixelSpacingMm, 0, 'f', 3)
                         .arg(heightPx * pixelSpacingMm, 0, 'f', 3)
                         .arg(perimeterPx * pixelSpacingMm, 0, 'f', 3)
                   : QStringLiteral("%1×%2 px · 周长 %3 px")
                         .arg(widthPx, 0, 'f', 1)
                         .arg(heightPx, 0, 'f', 1)
                         .arg(perimeterPx, 0, 'f', 1);
    } else {
        geom = hasMm
                   ? QStringLiteral("%1 顶点 · 周长 %2 mm")
                         .arg(points.size())
                         .arg(perimeterPx * pixelSpacingMm, 0, 'f', 3)
                   : QStringLiteral("%1 顶点 · 周长 %2 px")
                         .arg(points.size())
                         .arg(perimeterPx, 0, 'f', 1);
    }
    if (roiStats.valid) {
        geom += QStringLiteral(" · μ=%1 σ=%2 SNR=%3")
                    .arg(roiStats.meanVal, 0, 'f', 1)
                    .arg(roiStats.stdDev, 0, 'f', 1)
                    .arg(roiStats.snr, 0, 'f', 1);
    }
    return geom;
}

bool detectLineSubpixelEdges(const cv::Mat &src,
                             const QPointF &p1,
                             const QPointF &p2,
                             const EdgeDetectOptions &opts,
                             QPointF *outEdge1,
                             QPointF *outEdge2) {
    if (opts.mode == EdgeDetectorMode::StegerEdgesSubPix) {
        return detectEdgesSteger(src, p1, p2, opts, outEdge1, outEdge2);
    }
    return detectEdgesCaliper1D(src, p1, p2, opts, outEdge1, outEdge2);
}

void recomputeMeasurement(MeasurementItem &item,
                          const cv::Mat &src,
                          const EdgeDetectOptions &edgeOpts) {
    if (auto tool = MeasurementToolRegistry::instance().find(item.kind)) {
        tool->computeMetrics(item, src, edgeOpts);
    } else if (item.kind == MeasurementKind::Circle) {
        // Backward compatibility for legacy Circle measurement items
        CircleToolDescriptor legacyCircle;
        legacyCircle.computeMetrics(item, src, edgeOpts);
    }
}

QString exportMeasurementsCsv(const std::vector<MeasurementItem> &items,
                              double pixelSpacingMm) {
    QString out;
    QTextStream ts(&out);
    ts << "ID,Type,PrimaryValue,Details,PixelSpacingMm,Mean,StdDev,Min,Max,SNR,PixelCount\n";
    for (const auto &it : items) {
        auto esc = [](QString s) {
            s.replace(QLatin1Char('"'), QStringLiteral("\"\""));
            return QStringLiteral("\"") + s + QStringLiteral("\"");
        };
        ts << it.id << ","
           << esc(measurementKindName(it.kind)) << ","
           << esc(it.primaryDisplayText(pixelSpacingMm)) << ","
           << esc(it.secondaryDisplayText(pixelSpacingMm)) << ","
           << pixelSpacingMm << ","
           << it.roiStats.meanVal << ","
           << it.roiStats.stdDev << ","
           << it.roiStats.minVal << ","
           << it.roiStats.maxVal << ","
           << it.roiStats.snr << ","
           << it.roiStats.pixelCount << "\n";
    }
    return out;
}

MeasurementToolRegistry::MeasurementToolRegistry() {
    registerTool(std::make_shared<LineToolDescriptor>());
    registerTool(std::make_shared<AngleToolDescriptor>());
    registerTool(std::make_shared<EllipseToolDescriptor>());
    registerTool(std::make_shared<RectangleToolDescriptor>());
    registerTool(std::make_shared<PolygonToolDescriptor>());
}

MeasurementToolRegistry &MeasurementToolRegistry::instance() {
    static MeasurementToolRegistry reg;
    return reg;
}

void MeasurementToolRegistry::registerTool(
    std::shared_ptr<IMeasurementToolDescriptor> tool) {
    if (!tool) return;
    for (auto &existing : tools_) {
        if (existing->id() == tool->id()) {
            existing = std::move(tool);
            return;
        }
    }
    tools_.push_back(std::move(tool));
}

std::vector<std::shared_ptr<IMeasurementToolDescriptor>>
MeasurementToolRegistry::all() const {
    return tools_;
}

std::shared_ptr<IMeasurementToolDescriptor>
MeasurementToolRegistry::find(MeasurementKind kind) const {
    for (const auto &t : tools_) {
        if (t->kind() == kind) return t;
    }
    return nullptr;
}

std::shared_ptr<IMeasurementToolDescriptor>
MeasurementToolRegistry::findById(const QString &id) const {
    for (const auto &t : tools_) {
        if (t->id() == id) return t;
    }
    return nullptr;
}

} // namespace ct::proc
