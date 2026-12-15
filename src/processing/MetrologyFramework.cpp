#include "processing/MetrologyFramework.h"
#include "processing/CvQtBridge.h"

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

    // Explicit exact double-precision path (Welford + sorted quantiles) for
    // signed integers, 32-bit integers, and floating-point images (filtering NaN/Inf).
    if (src.depth() == CV_32F || src.depth() == CV_64F ||
        src.depth() == CV_8S || src.depth() == CV_16S || src.depth() == CV_32S) {
        std::vector<double> vals;
        vals.reserve(static_cast<std::size_t>(count));
        double mean = 0.0;
        double m2 = 0.0;
        for (int y = 0; y < src.rows; ++y) {
            const auto *mRow = mask.ptr<std::uint8_t>(y);
            for (int x = 0; x < src.cols; ++x) {
                if (!mRow[x]) continue;
                double v = 0.0;
                switch (src.depth()) {
                case CV_32F: v = static_cast<double>(src.ptr<float>(y)[x]); break;
                case CV_64F: v = src.ptr<double>(y)[x]; break;
                case CV_8S:  v = static_cast<double>(src.ptr<std::int8_t>(y)[x]); break;
                case CV_16S: v = static_cast<double>(src.ptr<std::int16_t>(y)[x]); break;
                case CV_32S: v = static_cast<double>(src.ptr<std::int32_t>(y)[x]); break;
                default: break;
                }
                if (!std::isfinite(v)) continue;
                vals.push_back(v);
                const double delta = v - mean;
                mean += delta / static_cast<double>(vals.size());
                m2 += delta * (v - mean);
            }
        }
        if (vals.empty()) return st;
        std::sort(vals.begin(), vals.end());
        const std::size_t n = vals.size();
        st.valid = true;
        st.pixelCount = static_cast<std::uint64_t>(n);
        st.minVal = vals.front();
        st.maxVal = vals.back();
        st.meanVal = mean;
        st.stdDev = std::sqrt(std::max(0.0, m2 / static_cast<double>(n)));
        st.p05Val = vals[static_cast<std::size_t>(0.05 * static_cast<double>(n - 1))];
        st.medianVal = vals[n / 2];
        st.p95Val = vals[static_cast<std::size_t>(0.95 * static_cast<double>(n - 1))];
        st.snr = (st.stdDev > 1e-9) ? (st.meanVal / st.stdDev) : 0.0;
        return st;
    }

    double minV = 0.0, maxV = 0.0;
    cv::minMaxLoc(src, &minV, &maxV, nullptr, nullptr, mask);
    cv::Scalar meanS, stdS;
    cv::meanStdDev(src, meanS, stdS, mask);

    // Exact percentiles (P05, Median, P95) via histogram for 8U/16U
    const int bins = (src.depth() == CV_16U) ? 65536 : 256;
    std::vector<std::uint64_t> hist(static_cast<std::size_t>(bins), 0);
    std::uint64_t total = 0;
    for (int y = 0; y < src.rows; ++y) {
        const auto *mRow = mask.ptr<std::uint8_t>(y);
        if (src.depth() == CV_16U) {
            const auto *sRow = src.ptr<std::uint16_t>(y);
            for (int x = 0; x < src.cols; ++x) {
                if (mRow[x]) {
                    ++hist[sRow[x]];
                    ++total;
                }
            }
        } else {
            const auto *sRow = src.ptr<std::uint8_t>(y);
            for (int x = 0; x < src.cols; ++x) {
                if (mRow[x]) {
                    ++hist[sRow[x]];
                    ++total;
                }
            }
        }
    }

    auto quantileAt = [&](double q) -> double {
        if (total == 0) return 0.0;
        const std::uint64_t target =
            static_cast<std::uint64_t>(std::clamp(q, 0.0, 1.0) * static_cast<double>(total - 1));
        std::uint64_t acc = 0;
        for (int i = 0; i < bins; ++i) {
            acc += hist[static_cast<std::size_t>(i)];
            if (acc > target) return static_cast<double>(i);
        }
        return static_cast<double>(bins - 1);
    };

    st.valid = true;
    st.pixelCount = static_cast<std::uint64_t>(count);
    st.minVal = minV;
    st.maxVal = maxV;
    st.meanVal = meanS[0];
    st.stdDev = stdS[0];
    st.p05Val = quantileAt(0.05);
    st.medianVal = quantileAt(0.50);
    st.p95Val = quantileAt(0.95);
    st.snr = (st.stdDev > 1e-9) ? (st.meanVal / st.stdDev) : 0.0;
    return st;
}

double readPixelScalar(const cv::Mat &src, int y, int x) {
    const int ch = src.channels();
    switch (src.depth()) {
    case CV_8U:
        return static_cast<double>(src.ptr<std::uint8_t>(y)[x * ch]);
    case CV_8S:
        return static_cast<double>(src.ptr<std::int8_t>(y)[x * ch]);
    case CV_16U:
        return static_cast<double>(src.ptr<std::uint16_t>(y)[x * ch]);
    case CV_16S:
        return static_cast<double>(src.ptr<std::int16_t>(y)[x * ch]);
    case CV_32S:
        return static_cast<double>(src.ptr<std::int32_t>(y)[x * ch]);
    case CV_32F:
        return static_cast<double>(src.ptr<float>(y)[x * ch]);
    case CV_64F:
        return src.ptr<double>(y)[x * ch];
    default:
        return 0.0;
    }
}

double sampleBilinear(const cv::Mat &src, double x, double y) {
    const double cx = std::clamp(x, 0.0, static_cast<double>(src.cols - 1));
    const double cy = std::clamp(y, 0.0, static_cast<double>(src.rows - 1));
    const int x0 = static_cast<int>(std::floor(cx));
    const int y0 = static_cast<int>(std::floor(cy));
    const int x1 = std::min(x0 + 1, src.cols - 1);
    const int y1 = std::min(y0 + 1, src.rows - 1);
    const double tx = cx - static_cast<double>(x0);
    const double ty = cy - static_cast<double>(y0);
    const double v00 = readPixelScalar(src, y0, x0);
    const double v10 = readPixelScalar(src, y0, x1);
    const double v01 = readPixelScalar(src, y1, x0);
    const double v11 = readPixelScalar(src, y1, x1);
    const double top = v00 + (v10 - v00) * tx;
    const double bot = v01 + (v11 - v01) * tx;
    return top + (bot - top) * ty;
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

    // Bounded 1D caliper sample count (cap at 8192 to prevent huge allocations on extreme lines)
    constexpr int kMaxCaliperSamples = 8192;
    const int nSamples =
        std::clamp(static_cast<int>(std::ceil(len / 0.5)) + 1, 8, kMaxCaliperSamples);
    const double step = len / static_cast<double>(nSamples - 1);
    const int halfBand = std::clamp(opts.bandWidthPx, 1, 21) / 2;

    std::vector<double> profile(static_cast<std::size_t>(nSamples), 0.0);
    const double maxCol = static_cast<double>(src.cols - 1);
    const double maxRow = static_cast<double>(src.rows - 1);
    for (int i = 0; i < nSamples; ++i) {
        const double t = std::min(len, i * step);
        const double cx = p1.x() + ux * t;
        const double cy = p1.y() + uy * t;
        double acc = 0.0;
        int cnt = 0;
        for (int b = -halfBand; b <= halfBand; ++b) {
            const double sx = cx + nx * b;
            const double sy = cy + ny * b;
            if (sx < 0.0 || sy < 0.0 || sx > maxCol || sy > maxRow) {
                continue;
            }
            const double v = sampleBilinear(src, sx, sy);
            if (std::isfinite(v)) {
                acc += v;
                ++cnt;
            }
        }
        profile[static_cast<std::size_t>(i)] = (cnt > 0) ? (acc / cnt) : 0.0;
    }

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

    std::vector<double> grad(static_cast<std::size_t>(nSamples), 0.0);
    double maxAbsGrad = 0.0;
    for (int i = 0; i < nSamples; ++i) {
        double g = 0.0;
        for (int k = -kr; k <= kr; ++k) {
            const int idx = std::clamp(i + k, 0, nSamples - 1);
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
        return false;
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

    const double t1 = peaks.front().subIdx * step;
    const double t2 = peaks.back().subIdx * step;
    if (std::abs(t2 - t1) < 2.0) {
        return false;
    }
    if (outEdge1) *outEdge1 = QPointF(p1.x() + ux * t1, p1.y() + uy * t1);
    if (outEdge2) *outEdge2 = QPointF(p1.x() + ux * t2, p1.y() + uy * t2);
    return true;
}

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
    auto samplePatch8 = [&](double lx, double ly) -> double {
        const int ix = std::clamp(static_cast<int>(std::lround(lx)), 0, patch8u.cols - 1);
        const int iy = std::clamp(static_cast<int>(std::lround(ly)), 0, patch8u.rows - 1);
        return static_cast<double>(patch8u.at<std::uint8_t>(iy, ix));
    };
    for (const auto &c : contours) {
        for (const auto &pt : c.points) {
            const double gx = pt.x + x0;
            const double gy = pt.y + y0;
            const double rx = gx - p1.x();
            const double ry = gy - p1.y();
            const double t = rx * ux + ry * uy;
            const double perp = std::abs(-rx * uy + ry * ux);
            if (t >= 0.0 && t <= len && perp <= halfBand) {
                if (opts.polarity != EdgePolarity::Any) {
                    const double vFwd = samplePatch8(pt.x + ux * 1.5, pt.y + uy * 1.5);
                    const double vBwd = samplePatch8(pt.x - ux * 1.5, pt.y - uy * 1.5);
                    const double gAlong = vFwd - vBwd;
                    if (opts.polarity == EdgePolarity::DarkToBright && gAlong <= 0.0) continue;
                    if (opts.polarity == EdgePolarity::BrightToDark && gAlong >= 0.0) continue;
                }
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
        if (!item.autoEdgeEnabled || !edgeOpts.enabled) {
            item.edgeDetected = false;
            item.edgeDistancePx = item.fullLengthPx;
            return;
        }
        if (src.empty()) {
            return;
        }
        item.edgeDetected = false;
        item.edgeDistancePx = item.fullLengthPx;
        QPointF e1, e2;
        if (detectLineSubpixelEdges(src, item.points[0], item.points[1],
                                    edgeOpts, &e1, &e2)) {
            item.edgeDetected = true;
            item.edgePoint1 = e1;
            item.edgePoint2 = e2;
            item.edgeDistancePx = distPts(e1, e2);
        }
    }
};

class ProfileToolDescriptor final : public IMeasurementToolDescriptor {
public:
    QString id() const override { return QStringLiteral("measure.profile"); }
    QString displayName() const override { return QStringLiteral("灰度剖面"); }
    QString iconName() const override { return QStringLiteral("data_line"); }
    QString tooltip() const override {
        return QStringLiteral("绘制剖面线，实时查看沿线 8/16-bit 原始灰度剖面曲线与梯度统计");
    }
    MeasurementKind kind() const override { return MeasurementKind::Profile; }
    void computeMetrics(MeasurementItem &item, const cv::Mat &src,
                        const EdgeDetectOptions &edgeOpts) const override {
        if (item.points.size() < 2) return;
        item.fullLengthPx = distPts(item.points[0], item.points[1]);
        item.edgeDetected = false;
        item.edgeDistancePx = item.fullLengthPx;
        if (item.caliperBandWidthPx < 1) item.caliperBandWidthPx = std::max(1, edgeOpts.bandWidthPx);
        if (!src.empty()) {
            const auto prof = extractLineProfile(src, item.points[0], item.points[1],
                                                 item.caliperBandWidthPx, 0.0);
            if (prof.valid) {
                item.roiStats.valid = true;
                item.roiStats.pixelCount = prof.samples.size();
                item.roiStats.minVal = prof.minVal;
                item.roiStats.maxVal = prof.maxVal;
                item.roiStats.meanVal = prof.meanVal;
                item.roiStats.stdDev = prof.stdDev;
                item.roiStats.snr = (prof.stdDev > 1e-9) ? (prof.meanVal / prof.stdDev) : 0.0;
                std::vector<double> vals;
                vals.reserve(prof.samples.size());
                for (const auto &s : prof.samples) vals.push_back(s.intensity);
                std::sort(vals.begin(), vals.end());
                const std::size_t n = vals.size();
                item.roiStats.p05Val = vals[static_cast<std::size_t>(0.05 * (n - 1))];
                item.roiStats.medianVal = vals[n / 2];
                item.roiStats.p95Val = vals[static_cast<std::size_t>(0.95 * (n - 1))];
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
            cv::Mat mask = buildMeasurementMask(item, src.size());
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
        item.perimeterPx = (a + b > 1e-9)
                               ? kPi * (3.0 * (a + b) -
                                        std::sqrt(std::max(0.0, (3.0 * a + b) * (a + 3.0 * b))))
                               : 0.0;
        if (!src.empty() && a >= 1.0 && b >= 1.0) {
            cv::Mat mask = buildMeasurementMask(item, src.size());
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
            cv::Mat mask = buildMeasurementMask(item, src.size());
            item.roiStats = computeMaskStats(src, mask);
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
        polyF.reserve(static_cast<std::size_t>(item.points.size()));
        for (const auto &p : item.points) {
            polyF.emplace_back(static_cast<float>(p.x()), static_cast<float>(p.y()));
        }
        item.areaPx2 = cv::contourArea(polyF);
        item.perimeterPx = cv::arcLength(polyF, true);
        if (!src.empty()) {
            cv::Mat mask = buildMeasurementMask(item, src.size());
            item.roiStats = computeMaskStats(src, mask);
        }
    }
};

} // namespace

cv::Mat buildMeasurementMask(const MeasurementItem &item, const cv::Size &imageSize) {
    if (imageSize.width <= 0 || imageSize.height <= 0) return {};
    cv::Mat mask = cv::Mat::zeros(imageSize, CV_8UC1);
    switch (item.kind) {
    case MeasurementKind::Circle: {
        if (item.points.size() < 2) return {};
        const double r = distPts(item.points[0], item.points[1]);
        if (r < 1.0) return {};
        cv::circle(mask,
                   cv::Point(static_cast<int>(std::lround(item.points[0].x())),
                             static_cast<int>(std::lround(item.points[0].y()))),
                   static_cast<int>(std::lround(r)), cv::Scalar(255), cv::FILLED);
        return mask;
    }
    case MeasurementKind::Ellipse: {
        if (item.points.size() < 2) return {};
        const double a = std::abs(item.points[1].x() - item.points[0].x()) * 0.5;
        const double b = std::abs(item.points[1].y() - item.points[0].y()) * 0.5;
        if (a < 1.0 || b < 1.0) return {};
        const double cx = (item.points[0].x() + item.points[1].x()) * 0.5;
        const double cy = (item.points[0].y() + item.points[1].y()) * 0.5;
        cv::ellipse(mask,
                    cv::Point(static_cast<int>(std::lround(cx)),
                              static_cast<int>(std::lround(cy))),
                    cv::Size(static_cast<int>(std::lround(a)),
                             static_cast<int>(std::lround(b))),
                    0.0, 0.0, 360.0, cv::Scalar(255), cv::FILLED);
        return mask;
    }
    case MeasurementKind::Rectangle: {
        if (item.points.size() < 2) return {};
        const double x0 = std::min(item.points[0].x(), item.points[1].x());
        const double y0 = std::min(item.points[0].y(), item.points[1].y());
        const double w = std::abs(item.points[1].x() - item.points[0].x());
        const double h = std::abs(item.points[1].y() - item.points[0].y());
        cv::Rect r(static_cast<int>(std::floor(x0)), static_cast<int>(std::floor(y0)),
                   static_cast<int>(std::ceil(w)), static_cast<int>(std::ceil(h)));
        r &= cv::Rect(0, 0, imageSize.width, imageSize.height);
        if (r.width <= 0 || r.height <= 0) return {};
        cv::rectangle(mask, r, cv::Scalar(255), cv::FILLED);
        return mask;
    }
    case MeasurementKind::Polygon: {
        if (item.points.size() < 3) return {};
        std::vector<cv::Point> polyI;
        polyI.reserve(static_cast<std::size_t>(item.points.size()));
        for (const auto &p : item.points) {
            polyI.emplace_back(static_cast<int>(std::lround(p.x())),
                               static_cast<int>(std::lround(p.y())));
        }
        std::vector<std::vector<cv::Point>> pts{polyI};
        cv::fillPoly(mask, pts, cv::Scalar(255));
        return mask;
    }
    case MeasurementKind::Line:
    case MeasurementKind::Angle:
    case MeasurementKind::Profile:
        return {};
    }
    return {};
}

LineProfileData extractLineProfile(const cv::Mat &src,
                                   const QPointF &p1,
                                   const QPointF &p2,
                                   int bandWidthPx,
                                   double pixelSpacingMm) {
    LineProfileData out;
    if (src.empty()) return out;
    const double dx = p2.x() - p1.x();
    const double dy = p2.y() - p1.y();
    const double len = std::hypot(dx, dy);
    if (len < 1.0) return out;

    const double ux = dx / len;
    const double uy = dy / len;
    const double nx = -uy;
    const double ny = ux;
    const int bw = std::clamp(bandWidthPx, 1, 21);
    const int halfBand = bw / 2;

    const int nSamples = std::clamp(static_cast<int>(std::ceil(len)) + 1, 2, 4096);
    const double step = len / static_cast<double>(nSamples - 1);

    cv::Mat f64;
    if (src.depth() == CV_64F) {
        f64 = src;
    } else {
        src.convertTo(f64, CV_64F);
    }

    auto sampleBilinearFinite = [&](double sx, double sy, double *outVal) -> bool {
        if (sx < 0.0 || sy < 0.0 || sx > static_cast<double>(f64.cols - 1) || sy > static_cast<double>(f64.rows - 1))
            return false;
        const int x0 = static_cast<int>(std::floor(sx));
        const int y0 = static_cast<int>(std::floor(sy));
        const int x1 = std::min(x0 + 1, f64.cols - 1);
        const int y1 = std::min(y0 + 1, f64.rows - 1);
        const double fx = sx - static_cast<double>(x0);
        const double fy = sy - static_cast<double>(y0);
        const double v00 = f64.at<double>(y0, x0);
        const double v10 = f64.at<double>(y0, x1);
        const double v01 = f64.at<double>(y1, x0);
        const double v11 = f64.at<double>(y1, x1);
        if (!std::isfinite(v00) || !std::isfinite(v10) || !std::isfinite(v01) || !std::isfinite(v11)) {
            const int rx = std::clamp(static_cast<int>(std::llround(sx)), 0, f64.cols - 1);
            const int ry = std::clamp(static_cast<int>(std::llround(sy)), 0, f64.rows - 1);
            const double vr = f64.at<double>(ry, rx);
            if (!std::isfinite(vr)) return false;
            *outVal = vr;
            return true;
        }
        const double top = v00 * (1.0 - fx) + v10 * fx;
        const double bot = v01 * (1.0 - fx) + v11 * fx;
        *outVal = top * (1.0 - fy) + bot * fy;
        return std::isfinite(*outVal);
    };

    out.p1 = p1;
    out.p2 = p2;
    out.bandWidthPx = bw;
    out.totalLengthPx = len;
    out.pixelSpacingMm = std::max(0.0, pixelSpacingMm);
    out.samples.reserve(static_cast<std::size_t>(nSamples));

    double minV = std::numeric_limits<double>::max();
    double maxV = std::numeric_limits<double>::lowest();
    double sum = 0.0;
    double sumSq = 0.0;
    int validSamples = 0;

    for (int i = 0; i < nSamples; ++i) {
        const double dist = i * step;
        const double cx = p1.x() + ux * dist;
        const double cy = p1.y() + uy * dist;
        double acc = 0.0;
        int cnt = 0;
        for (int b = -halfBand; b <= halfBand; ++b) {
            double sv = 0.0;
            if (sampleBilinearFinite(cx + nx * b, cy + ny * b, &sv)) {
                acc += sv;
                ++cnt;
            }
        }
        const double val = (cnt > 0) ? (acc / cnt) : 0.0;
        if (cnt > 0) {
            minV = std::min(minV, val);
            maxV = std::max(maxV, val);
            sum += val;
            sumSq += val * val;
            ++validSamples;
        }

        LineProfileSample s;
        s.distancePx = dist;
        s.distanceMm = (pixelSpacingMm > 1e-9) ? (dist * pixelSpacingMm) : 0.0;
        s.imageX = cx;
        s.imageY = cy;
        s.intensity = val;
        out.samples.push_back(s);
    }
    if (validSamples == 0) {
        minV = 0.0;
        maxV = 0.0;
    }

    // Central difference gradient along profile
    double maxG = 0.0;
    for (std::size_t i = 0; i < out.samples.size(); ++i) {
        double g = 0.0;
        if (i == 0 && out.samples.size() > 1) {
            g = (out.samples[1].intensity - out.samples[0].intensity) / std::max(1e-6, step);
        } else if (i + 1 == out.samples.size() && out.samples.size() > 1) {
            g = (out.samples[i].intensity - out.samples[i - 1].intensity) / std::max(1e-6, step);
        } else if (out.samples.size() > 2) {
            g = (out.samples[i + 1].intensity - out.samples[i - 1].intensity) / std::max(1e-6, 2.0 * step);
        }
        out.samples[i].gradient = g;
        maxG = std::max(maxG, std::abs(g));
    }

    out.valid = (validSamples > 0);
    out.minVal = minV;
    out.maxVal = maxV;
    if (validSamples > 0) {
        const double invN = 1.0 / static_cast<double>(validSamples);
        out.meanVal = sum * invN;
        out.stdDev = std::sqrt(std::max(0.0, sumSq * invN - out.meanVal * out.meanVal));
    } else {
        out.meanVal = 0.0;
        out.stdDev = 0.0;
    }
    out.maxAbsGrad = maxG;
    return out;
}

QString exportLineProfileCsv(const LineProfileData &profile) {
    QString out;
    QTextStream ts(&out);
    ts << "Index,DistancePx,DistanceMm,ImageX,ImageY,Intensity,Gradient\n";
    for (std::size_t i = 0; i < profile.samples.size(); ++i) {
        const auto &s = profile.samples[i];
        ts << i << ","
           << s.distancePx << ","
           << s.distanceMm << ","
           << s.imageX << ","
           << s.imageY << ","
           << s.intensity << ","
           << s.gradient << "\n";
    }
    return out;
}

double computeRoiCnr(const RoiPixelStats &target, const RoiPixelStats &background) {
    if (!target.valid || !background.valid) return 0.0;
    const double denom = std::sqrt(0.5 * (target.stdDev * target.stdDev +
                                          background.stdDev * background.stdDev));
    if (denom <= 1e-9) return 0.0;
    return std::abs(target.meanVal - background.meanVal) / denom;
}

QString measurementKindName(MeasurementKind kind) {
    switch (kind) {
    case MeasurementKind::Line: return QStringLiteral("直线");
    case MeasurementKind::Angle: return QStringLiteral("角度");
    case MeasurementKind::Circle: return QStringLiteral("圆形");
    case MeasurementKind::Ellipse: return QStringLiteral("椭圆");
    case MeasurementKind::Rectangle: return QStringLiteral("矩形");
    case MeasurementKind::Polygon: return QStringLiteral("多边形");
    case MeasurementKind::Profile: return QStringLiteral("剖面");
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
    case MeasurementKind::Profile:
        return hasMm
                   ? QStringLiteral("剖面 %1 mm (%2 px)")
                         .arg(fullLengthPx * pixelSpacingMm, 0, 'f', 3)
                         .arg(fullLengthPx, 0, 'f', 1)
                   : QStringLiteral("剖面 %1 px").arg(fullLengthPx, 0, 'f', 1);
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
    if (kind == MeasurementKind::Profile) {
        if (roiStats.valid) {
            return QStringLiteral("带宽 %1 px · Min=%2 Max=%3 μ=%4 σ=%5")
                .arg(caliperBandWidthPx)
                .arg(roiStats.minVal, 0, 'f', 0)
                .arg(roiStats.maxVal, 0, 'f', 0)
                .arg(roiStats.meanVal, 0, 'f', 1)
                .arg(roiStats.stdDev, 0, 'f', 1);
        }
        return QStringLiteral("1D 灰度剖面线");
    }
    if (kind == MeasurementKind::Angle) {
        return QStringLiteral("三点夹角测量");
    }
    QString geom;
    if (kind == MeasurementKind::Circle ||
        (kind == MeasurementKind::Ellipse && radiusPx > 0.0)) {
        const double r = radiusPx;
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
        geom += QStringLiteral(" · μ=%1 中位=%2 σ=%3 P5/95=%4/%5 SNR=%6")
                    .arg(roiStats.meanVal, 0, 'f', 1)
                    .arg(roiStats.medianVal, 0, 'f', 0)
                    .arg(roiStats.stdDev, 0, 'f', 1)
                    .arg(roiStats.p05Val, 0, 'f', 0)
                    .arg(roiStats.p95Val, 0, 'f', 0)
                    .arg(roiStats.snr, 0, 'f', 1);
        if (roiStats.cnr > 1e-6) {
            geom += QStringLiteral(" CNR=%1").arg(roiStats.cnr, 0, 'f', 2);
        }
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
        CircleToolDescriptor legacyCircle;
        legacyCircle.computeMetrics(item, src, edgeOpts);
    }
}

QString exportMeasurementsCsv(const std::vector<MeasurementItem> &items,
                              double pixelSpacingMm) {
    QString out;
    QTextStream ts(&out);
    ts << "ID,Type,PrimaryValue,Details,PixelSpacingMm,Mean,Median,StdDev,Min,Max,P05,P95,SNR,CNR,PixelCount\n";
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
           << it.roiStats.medianVal << ","
           << it.roiStats.stdDev << ","
           << it.roiStats.minVal << ","
           << it.roiStats.maxVal << ","
           << it.roiStats.p05Val << ","
           << it.roiStats.p95Val << ","
           << it.roiStats.snr << ","
           << it.roiStats.cnr << ","
           << it.roiStats.pixelCount << "\n";
    }
    return out;
}

MeasurementToolRegistry::MeasurementToolRegistry() {
    registerTool(std::make_shared<LineToolDescriptor>());
    registerTool(std::make_shared<ProfileToolDescriptor>());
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
