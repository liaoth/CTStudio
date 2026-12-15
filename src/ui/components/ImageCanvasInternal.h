#pragma once

#include <QPointF>
#include <Qt>

#include <algorithm>
#include <cmath>

namespace ct::detail::canvas {

inline constexpr double kMinimumZoom = 0.02;
inline constexpr double kMaximumZoom = 64.0;
inline constexpr double kHandleHitRadiusPx = 9.0;

inline double clampWindowWidth(double width, double span, bool isFloat = false) {
    const double minW = isFloat ? 1e-6 : 1.0;
    const double maxW = std::max(minW, std::isfinite(span) ? span * 4.0 : 1e38);
    if (!std::isfinite(width)) return std::max(minW, std::isfinite(span) ? span : 1.0);
    return std::clamp(width, minW, maxW);
}

inline double pointToSegmentDistance(const QPointF &p, const QPointF &a, const QPointF &b) {
    const QPointF ab = b - a;
    const double len2 = ab.x() * ab.x() + ab.y() * ab.y();
    if (len2 < 1e-9) return std::hypot(p.x() - a.x(), p.y() - a.y());
    const double t = std::clamp(
        ((p.x() - a.x()) * ab.x() + (p.y() - a.y()) * ab.y()) / len2, 0.0, 1.0);
    const QPointF proj(a.x() + t * ab.x(), a.y() + t * ab.y());
    return std::hypot(p.x() - proj.x(), p.y() - proj.y());
}

inline Qt::PenStyle penStyleFromSetting(int v) {
    if (v == 0) return Qt::SolidLine;
    if (v == 2) return Qt::DashDotLine;
    return Qt::DashLine;
}

} // namespace ct::detail::canvas
