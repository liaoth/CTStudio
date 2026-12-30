#include "ui/dialogs/HelicalReconPreviewWidgets.h"

#include "i18n/TranslatorLoader.h"
#include "ui/theme/IconManager.h"

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPalette>
#include <QPen>

#include <algorithm>
#include <cmath>

namespace ct::detail {
namespace {

QImage floatToGray8AutoWindow(const std::vector<float> &pixels, int width, int height,
                              double loPct = 0.01, double hiPct = 0.995) {
    if (width <= 0 || height <= 0 || pixels.size() < static_cast<std::size_t>(width) * height) {
        return {};
    }
    const std::size_t n = static_cast<std::size_t>(width) * height;
    const std::size_t stride = std::max<std::size_t>(1, n / 32768);
    std::vector<float> sample;
    sample.reserve(n / stride + 1);
    for (std::size_t i = 0; i < n; i += stride) {
        const float v = pixels[i];
        if (std::isfinite(v)) sample.push_back(v);
    }
    if (sample.empty()) return {};
    std::sort(sample.begin(), sample.end());
    const float lo = sample[static_cast<std::size_t>(std::clamp(loPct, 0.0, 0.99) * (sample.size() - 1))];
    const float hi = sample[static_cast<std::size_t>(std::clamp(hiPct, 0.01, 1.0) * (sample.size() - 1))];
    const float inv = (hi > lo + 1e-7f) ? (255.0f / (hi - lo)) : 1.0f;

    QImage img(width, height, QImage::Format_Grayscale8);
    for (int y = 0; y < height; ++y) {
        const float *src = pixels.data() + static_cast<std::size_t>(y) * width;
        auto *dst = img.scanLine(y);
        for (int x = 0; x < width; ++x) {
            const float s = std::clamp((src[x] - lo) * inv, 0.0f, 255.0f);
            dst[x] = static_cast<uchar>(s + 0.5f);
        }
    }
    return img;
}

} // namespace

OrthogonalRoiCanvas::OrthogonalRoiCanvas(AxisKind axis, QWidget *parent)
    : QWidget(parent),
      axis_(axis),
      primaryAngleDeg_(axis == AxisKind::Front0DegYZ ? 0 : 90),
      oppositeAngleDeg_(axis == AxisKind::Front0DegYZ ? 180 : 270) {
    setObjectName(QStringLiteral("HelicalOrthogonalRoiCanvas"));
    setMinimumSize(120, 64);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setMouseTracking(true);
}

void OrthogonalRoiCanvas::setDualScoutData(const std::vector<float> &primaryPixels,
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
                                           int primaryAngleDeg,
                                           int oppositeAngleDeg) {
    dataWidth_ = width;
    dataHeight_ = height;
    primaryPixels_ = primaryPixels;
    oppositePixels_ = oppositePixels;
    dataUMinMm_ = uMinMm;
    dataUMaxMm_ = uMaxMm;
    dataZMinMm_ = zMinMm;
    dataZMaxMm_ = zMaxMm;
    validZMinMm_ = validZMinMm;
    validZMaxMm_ = validZMaxMm;
    hasValidZGuides_ = (validZMaxMm > validZMinMm + 1.0);
    baseCorPx_ = baseCorPx;
    currentCorPx_ = baseCorPx;
    isoMmPerDetPx_ = isoMmPerDetPx;
    shiftSignPrimary_ = shiftSignPrimary;
    shiftSignOpposite_ = shiftSignOpposite;
    primaryAngleDeg_ = (primaryAngleDeg >= 0) ? primaryAngleDeg : (axis_ == AxisKind::Front0DegYZ ? 0 : 90);
    oppositeAngleDeg_ = (oppositeAngleDeg >= 0) ? oppositeAngleDeg : (axis_ == AxisKind::Front0DegYZ ? 180 : 270);
    scoutLoaded_ = (width > 0 && height > 0);

    // Shared display window across primary + opposite for consistent brightness
    std::vector<float> sample;
    auto collectSample = [&](const std::vector<float> &buf) {
        if (buf.empty()) return;
        const std::size_t stride = std::max<std::size_t>(1, buf.size() / 16384);
        for (std::size_t i = 0; i < buf.size(); i += stride) {
            if (std::isfinite(buf[i])) sample.push_back(buf[i]);
        }
    };
    collectSample(primaryPixels_);
    collectSample(oppositePixels_);
    if (!sample.empty()) {
        std::sort(sample.begin(), sample.end());
        dispLo_ = sample[static_cast<std::size_t>(0.02 * (sample.size() - 1))];
        dispHi_ = sample[static_cast<std::size_t>(0.995 * (sample.size() - 1))];
    } else {
        dispLo_ = 0.0f;
        dispHi_ = 1.0f;
    }
    rebuildCompositeImage();
}

void OrthogonalRoiCanvas::setOverlayMode(OverlayMode mode) {
    if (overlayMode_ == mode) return;
    overlayMode_ = mode;
    if (scoutLoaded_) rebuildCompositeImage();
    else update();
}

void OrthogonalRoiCanvas::setCurrentCorPx(double corPx) {
    if (std::abs(currentCorPx_ - corPx) < 1e-4) return;
    currentCorPx_ = corPx;
    if (scoutLoaded_) rebuildCompositeImage();
}

bool OrthogonalRoiCanvas::hasPrimaryView() const noexcept {
    return dataWidth_ > 0 && dataHeight_ > 0 &&
           primaryPixels_.size() >= static_cast<std::size_t>(dataWidth_) * static_cast<std::size_t>(dataHeight_);
}

bool OrthogonalRoiCanvas::hasOppositeView() const noexcept {
    return dataWidth_ > 0 && dataHeight_ > 0 &&
           oppositePixels_.size() >= static_cast<std::size_t>(dataWidth_) * static_cast<std::size_t>(dataHeight_);
}

QString OrthogonalRoiCanvas::currentDisplayTitle() const {
    const QString axisTag = (axis_ == AxisKind::Front0DegYZ) ? QStringLiteral("Y-Z") : QStringLiteral("X-Z");
    const bool hasPri = hasPrimaryView();
    const bool hasOpp = hasOppositeView();
    if (!scoutLoaded_) {
        if (overlayMode_ == OverlayMode::PrimaryOnly) {
            return ct::i18n::tr("%1° Primary Scout (%2)").arg(primaryAngleDeg_).arg(axisTag);
        }
        if (overlayMode_ == OverlayMode::OppositeOnly) {
            return ct::i18n::tr("%1° Mirrored Scout (%2)").arg(oppositeAngleDeg_).arg(axisTag);
        }
        return ct::i18n::tr("%1° + %2° Mirrored (%3)").arg(primaryAngleDeg_).arg(oppositeAngleDeg_).arg(axisTag);
    }
    if (overlayMode_ == OverlayMode::PrimaryOnly) {
        return hasPri
                   ? ct::i18n::tr("%1° Primary Scout (%2)").arg(primaryAngleDeg_).arg(axisTag)
                   : ct::i18n::tr("%1° Primary Missing (%2)").arg(primaryAngleDeg_).arg(axisTag);
    }
    if (overlayMode_ == OverlayMode::OppositeOnly) {
        return hasOpp
                   ? ct::i18n::tr("%1° Mirrored Scout (%2)").arg(oppositeAngleDeg_).arg(axisTag)
                   : ct::i18n::tr("%1° Mirrored Missing (%2)").arg(oppositeAngleDeg_).arg(axisTag);
    }
    if (hasPri && hasOpp) {
        return ct::i18n::tr("%1° + %2° Mirrored (%3)").arg(primaryAngleDeg_).arg(oppositeAngleDeg_).arg(axisTag);
    }
    if (hasPri) {
        return ct::i18n::tr("%1° Primary Only (%2 · %3° Missing)")
            .arg(primaryAngleDeg_)
            .arg(axisTag)
            .arg(oppositeAngleDeg_);
    }
    if (hasOpp) {
        return ct::i18n::tr("%1° Mirrored Only (%2 · %3° Missing)")
            .arg(oppositeAngleDeg_)
            .arg(axisTag)
            .arg(primaryAngleDeg_);
    }
    return ct::i18n::tr("%1° / %2° Missing (%3)").arg(primaryAngleDeg_).arg(oppositeAngleDeg_).arg(axisTag);
}

QString OrthogonalRoiCanvas::currentPlaceholderText() const {
    if (scoutLoaded_) {
        if (overlayMode_ == OverlayMode::PrimaryOnly && !hasPrimaryView()) {
            return ct::i18n::tr("%1° primary projection missing (not covered by scan arc)").arg(primaryAngleDeg_);
        }
        if (overlayMode_ == OverlayMode::OppositeOnly && !hasOppositeView()) {
            return ct::i18n::tr("%1° mirrored opposite projection missing (not covered by scan arc)").arg(oppositeAngleDeg_);
        }
        return ct::i18n::tr("%1° / %2° orthogonal projections unavailable for this scan arc")
            .arg(primaryAngleDeg_)
            .arg(oppositeAngleDeg_);
    }
    if (height() < 165 || width() < 280) {
        return ct::i18n::tr("Load projections to build scouts and drag 3D ROI.");
    }
    return ct::i18n::tr("Select a projection directory and click 'Load / Build Scouts' to inspect full-height orthogonal projections and drag the 3D ROI box.");
}

void OrthogonalRoiCanvas::rebuildCompositeImage() {
    const bool hasPri = hasPrimaryView();
    const bool hasOpp = hasOppositeView();
    if (dataWidth_ <= 0 || dataHeight_ <= 0 || (!hasPri && !hasOpp)) {
        image_ = QImage();
        update();
        return;
    }
    if ((overlayMode_ == OverlayMode::PrimaryOnly && !hasPri) ||
        (overlayMode_ == OverlayMode::OppositeOnly && !hasOpp)) {
        // Never substitute the other angle when the requested single view is absent.
        image_ = QImage();
        update();
        return;
    }
    const double mmPerPxU = (dataUMaxMm_ - dataUMinMm_) / static_cast<double>(std::max(1, dataWidth_));
    const double dIsoMm = (currentCorPx_ - baseCorPx_) * isoMmPerDetPx_;
    const float shiftPxA = (mmPerPxU > 1e-9) ? static_cast<float>((shiftSignPrimary_ * dIsoMm) / mmPerPxU) : 0.0f;
    const float shiftPxB = (mmPerPxU > 1e-9) ? static_cast<float>((shiftSignOpposite_ * dIsoMm) / mmPerPxU) : 0.0f;
    const float inv = (dispHi_ > dispLo_ + 1e-7f) ? (1.0f / (dispHi_ - dispLo_)) : 1.0f;

    auto sampleRow = [&](const float *row, float xf) -> float {
        if (xf < 0.0f || xf > static_cast<float>(dataWidth_ - 1)) return 0.0f;
        const int x0 = std::clamp(static_cast<int>(std::floor(xf)), 0, dataWidth_ - 2);
        const float fr = xf - static_cast<float>(x0);
        return row[x0] * (1.0f - fr) + row[x0 + 1] * fr;
    };

    if (overlayMode_ == OverlayMode::DualColor && hasPri && hasOpp) {
        QImage rgb(dataWidth_, dataHeight_, QImage::Format_RGB32);
        for (int y = 0; y < dataHeight_; ++y) {
            const float *rowA = primaryPixels_.data() + static_cast<std::size_t>(y) * dataWidth_;
            const float *rowB = oppositePixels_.data() + static_cast<std::size_t>(y) * dataWidth_;
            auto *dst = reinterpret_cast<QRgb *>(rgb.scanLine(y));
            for (int x = 0; x < dataWidth_; ++x) {
                const float nA = std::clamp((sampleRow(rowA, static_cast<float>(x) + shiftPxA) - dispLo_) * inv, 0.0f, 1.0f);
                const float nB = std::clamp((sampleRow(rowB, static_cast<float>(x) + shiftPxB) - dispLo_) * inv, 0.0f, 1.0f);
                // Primary (0°/90°) = Cyan (0, 220, 255), Opposite (180°/270° mirrored) = Amber-Orange (255, 165, 30)
                // Clean overlap sums to neutral bright white/gray; cone overhang or COR offset glows cyan vs orange!
                const int r = std::clamp(static_cast<int>(255.0f * nB + 25.0f * nA), 0, 255);
                const int g = std::clamp(static_cast<int>(210.0f * nA + 150.0f * nB), 0, 255);
                const int b = std::clamp(static_cast<int>(255.0f * nA + 35.0f * nB), 0, 255);
                dst[x] = qRgb(r, g, b);
            }
        }
        image_ = std::move(rgb);
    } else {
        QImage gray(dataWidth_, dataHeight_, QImage::Format_Grayscale8);
        for (int y = 0; y < dataHeight_; ++y) {
            const float *rowA = hasPri ? (primaryPixels_.data() + static_cast<std::size_t>(y) * dataWidth_) : nullptr;
            const float *rowB = hasOpp ? (oppositePixels_.data() + static_cast<std::size_t>(y) * dataWidth_) : nullptr;
            auto *dst = gray.scanLine(y);
            for (int x = 0; x < dataWidth_; ++x) {
                float val = 0.0f;
                if (overlayMode_ == OverlayMode::PrimaryOnly) {
                    val = rowA ? sampleRow(rowA, static_cast<float>(x) + shiftPxA) : 0.0f;
                } else if (overlayMode_ == OverlayMode::OppositeOnly) {
                    val = rowB ? sampleRow(rowB, static_cast<float>(x) + shiftPxB) : 0.0f;
                } else if (rowA && rowB) {
                    const float vA = sampleRow(rowA, static_cast<float>(x) + shiftPxA);
                    const float vB = sampleRow(rowB, static_cast<float>(x) + shiftPxB);
                    val = std::max(vA, vB);
                } else if (rowA) {
                    val = sampleRow(rowA, static_cast<float>(x) + shiftPxA);
                } else if (rowB) {
                    val = sampleRow(rowB, static_cast<float>(x) + shiftPxB);
                }
                const float n = std::clamp((val - dispLo_) * inv, 0.0f, 1.0f);
                dst[x] = static_cast<uchar>(n * 255.0f + 0.5f);
            }
        }
        image_ = std::move(gray);
    }
    update();
}

void OrthogonalRoiCanvas::clearScout() {
    dataWidth_ = 0;
    dataHeight_ = 0;
    primaryPixels_.clear();
    oppositePixels_.clear();
    primaryAngleDeg_ = (axis_ == AxisKind::Front0DegYZ) ? 0 : 90;
    oppositeAngleDeg_ = (axis_ == AxisKind::Front0DegYZ) ? 180 : 270;
    hasValidZGuides_ = false;
    scoutLoaded_ = false;
    dragMode_ = DragMode::None;
    image_ = QImage();
    unsetCursor();
    update();
}

void OrthogonalRoiCanvas::setRoiMm(double uMinMm, double uMaxMm, double zMinMm, double zMaxMm) {
    roiUMinMm_ = std::min(uMinMm, uMaxMm);
    roiUMaxMm_ = std::max(uMinMm, uMaxMm);
    roiZMinMm_ = std::min(zMinMm, zMaxMm);
    roiZMaxMm_ = std::max(zMinMm, zMaxMm);
    update();
}

void OrthogonalRoiCanvas::setPreviewZMm(double zMm) {
    previewZMm_ = zMm;
    update();
}

QRectF OrthogonalRoiCanvas::imageTargetRect() const {
    const QRectF avail = QRectF(rect()).adjusted(46.0, 36.0, -12.0, -24.0);
    if (avail.width() <= 10.0 || avail.height() <= 10.0) return {};
    if (image_.isNull()) return avail;
    const QSizeF fitted = QSizeF(image_.size()).scaled(avail.size(), Qt::KeepAspectRatio);
    return QRectF(avail.left() + 0.5 * (avail.width() - fitted.width()),
                  avail.top() + 0.5 * (avail.height() - fitted.height()),
                  fitted.width(), fitted.height());
}

QPointF OrthogonalRoiCanvas::mmToWidget(double uMm, double zMm) const {
    const QRectF r = imageTargetRect();
    const double uSpan = std::max(1e-6, dataUMaxMm_ - dataUMinMm_);
    const double zSpan = std::max(1e-6, dataZMaxMm_ - dataZMinMm_);
    const double fx = (uMm - dataUMinMm_) / uSpan;
    const double fy = (dataZMaxMm_ - zMm) / zSpan;
    return {r.left() + fx * r.width(), r.top() + fy * r.height()};
}

QPointF OrthogonalRoiCanvas::widgetToMm(const QPointF &pos) const {
    const QRectF r = imageTargetRect();
    const double fx = (r.width() > 1e-6) ? ((pos.x() - r.left()) / r.width()) : 0.5;
    const double fy = (r.height() > 1e-6) ? ((pos.y() - r.top()) / r.height()) : 0.5;
    const double uMm = dataUMinMm_ + fx * (dataUMaxMm_ - dataUMinMm_);
    const double zMm = dataZMaxMm_ - fy * (dataZMaxMm_ - dataZMinMm_);
    return {uMm, zMm};
}

QRectF OrthogonalRoiCanvas::roiWidgetRect() const {
    const QPointF tl = mmToWidget(roiUMinMm_, roiZMaxMm_);
    const QPointF br = mmToWidget(roiUMaxMm_, roiZMinMm_);
    return QRectF(tl, br).normalized();
}

OrthogonalRoiCanvas::DragMode OrthogonalRoiCanvas::hitTest(const QPointF &pos) const {
    if (!hasScout()) return DragMode::None;
    const QRectF rr = roiWidgetRect();
    constexpr double tol = 8.0;
    const bool nearL = std::abs(pos.x() - rr.left()) <= tol && pos.y() >= rr.top() - tol && pos.y() <= rr.bottom() + tol;
    const bool nearR = std::abs(pos.x() - rr.right()) <= tol && pos.y() >= rr.top() - tol && pos.y() <= rr.bottom() + tol;
    const bool nearT = std::abs(pos.y() - rr.top()) <= tol && pos.x() >= rr.left() - tol && pos.x() <= rr.right() + tol;
    const bool nearB = std::abs(pos.y() - rr.bottom()) <= tol && pos.x() >= rr.left() - tol && pos.x() <= rr.right() + tol;

    if (nearL && nearT) return DragMode::TopLeft;
    if (nearR && nearT) return DragMode::TopRight;
    if (nearL && nearB) return DragMode::BottomLeft;
    if (nearR && nearB) return DragMode::BottomRight;
    if (nearL) return DragMode::Left;
    if (nearR) return DragMode::Right;
    if (nearT) return DragMode::Top;
    if (nearB) return DragMode::Bottom;

    const QPointF zPt = mmToWidget(0.0, previewZMm_);
    const QRectF imgR = imageTargetRect();
    if (std::abs(pos.y() - zPt.y()) <= 6.0 && pos.x() >= imgR.left() && pos.x() <= imgR.right()) {
        return DragMode::MoveZLine;
    }
    if (rr.contains(pos)) return DragMode::MoveBox;
    return DragMode::None;
}

void OrthogonalRoiCanvas::updateHoverCursor(const QPointF &pos) {
    switch (hitTest(pos)) {
    case DragMode::TopLeft:
    case DragMode::BottomRight: setCursor(Qt::SizeFDiagCursor); break;
    case DragMode::TopRight:
    case DragMode::BottomLeft: setCursor(Qt::SizeBDiagCursor); break;
    case DragMode::Left:
    case DragMode::Right: setCursor(Qt::SizeHorCursor); break;
    case DragMode::Top:
    case DragMode::Bottom:
    case DragMode::MoveZLine: setCursor(Qt::SizeVerCursor); break;
    case DragMode::MoveBox: setCursor(Qt::OpenHandCursor); break;
    case DragMode::None: setCursor(Qt::CrossCursor); break;
    }
}

void OrthogonalRoiCanvas::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    const bool dark = IconManager::instance().isDark();
    const QColor bgColor = dark ? QColor(20, 22, 26) : QColor(238, 240, 244);
    const QColor frameColor = palette().color(QPalette::Mid);
    const QColor textColor = dark ? QColor(225, 230, 238) : QColor(32, 36, 44);
    const QColor mutedColor = dark ? QColor(145, 152, 165) : QColor(95, 102, 114);
    const QColor roiColor = QColor(0, 212, 170);
    const QColor zLineColor = QColor(255, 184, 56);

    p.fillRect(rect(), bgColor);
    p.setPen(frameColor);
    p.drawRect(rect().adjusted(0, 0, -1, -1));

    const QString title = currentDisplayTitle();
    QFont titleFont = font();
    titleFont.setBold(true);
    p.setFont(titleFont);
    p.setPen(textColor);
    p.drawText(QRect(10, 4, width() - 20, 20), Qt::AlignLeft | Qt::AlignVCenter, title);

    const QRectF imgR = imageTargetRect();
    if (!hasScout()) {
        p.setFont(font());
        p.setPen(mutedColor);
        const QRectF textBox = QRectF(rect()).adjusted(12.0, 26.0, -12.0, -8.0);
        p.drawText(textBox, Qt::AlignCenter | Qt::TextWordWrap, currentPlaceholderText());
        return;
    }

    p.drawImage(imgR, image_);
    p.setPen(QPen(frameColor, 1.0));
    p.drawRect(imgR);

    // Rotation axis centerline (u = 0)
    const QPointF axisTop = mmToWidget(0.0, dataZMaxMm_);
    const QPointF axisBot = mmToWidget(0.0, dataZMinMm_);
    p.setPen(QPen(QColor(120, 175, 255, 130), 1.0, Qt::DotLine));
    p.drawLine(axisTop, axisBot);

    // Z ruler ticks on left margin
    p.setFont(font());
    p.setPen(mutedColor);
    for (int i = 0; i <= 4; ++i) {
        const double zVal = dataZMaxMm_ - (dataZMaxMm_ - dataZMinMm_) * (static_cast<double>(i) / 4.0);
        const QPointF pt = mmToWidget(dataUMinMm_, zVal);
        p.drawLine(QPointF(imgR.left() - 4.0, pt.y()), QPointF(imgR.left(), pt.y()));
        const double lblY = std::max(28.0, pt.y() - 8.0);
        p.drawText(QRectF(2.0, lblY, 40.0, 16.0), Qt::AlignRight | Qt::AlignVCenter,
                   QString::number(zVal, 'f', 0));
    }

    // Horizontal U ruler labels on bottom
    const QString uAxisLabel = (axis_ == AxisKind::Front0DegYZ) ? QStringLiteral("Y (mm)") : QStringLiteral("X (mm)");
    p.drawText(QRectF(imgR.left(), imgR.bottom() + 4.0, 60.0, 16.0), Qt::AlignLeft | Qt::AlignVCenter,
               QString::number(dataUMinMm_, 'f', 0));
    p.drawText(QRectF(imgR.center().x() - 35.0, imgR.bottom() + 4.0, 70.0, 16.0), Qt::AlignCenter, uAxisLabel);
    p.drawText(QRectF(imgR.right() - 60.0, imgR.bottom() + 4.0, 60.0, 16.0), Qt::AlignRight | Qt::AlignVCenter,
               QString::number(dataUMaxMm_, 'f', 0));

    // Helical PI-complete valid Z zone boundary guides (kept strictly inside imgR so bottom PI badge never
    // overlaps the horizontal U-axis tick labels drawn below imgR.bottom(), even at 150%+ DPI scaling).
    if (hasValidZGuides_) {
        const QColor piColor = dark ? QColor(125, 200, 255, 210) : QColor(20, 100, 205, 220);
        const QColor piBg = dark ? QColor(15, 23, 42, 180) : QColor(248, 250, 252, 205);
        p.setPen(QPen(piColor, 1.0, Qt::DashDotLine));
        const QPointF tL = mmToWidget(dataUMinMm_, validZMaxMm_);
        const QPointF tR = mmToWidget(dataUMaxMm_, validZMaxMm_);
        const QPointF bL = mmToWidget(dataUMinMm_, validZMinMm_);
        const QPointF bR = mmToWidget(dataUMaxMm_, validZMinMm_);
        p.drawLine(tL, tR);
        p.drawLine(bL, bR);

        const QFontMetricsF fm(p.font());
        const double badgeH = std::max(14.0, fm.height() + 2.0);
        const QString topTxt = QStringLiteral("PI +%1").arg(validZMaxMm_, 0, 'f', 0);
        const QString botTxt = QStringLiteral("PI %1").arg(validZMinMm_, 0, 'f', 0);
        const double topW = std::min(imgR.width() - 8.0, std::max(54.0, fm.horizontalAdvance(topTxt) + 10.0));
        const double botW = std::min(imgR.width() - 8.0, std::max(54.0, fm.horizontalAdvance(botTxt) + 10.0));
        const double minY = imgR.top() + 2.0;
        const double maxY = std::max(minY, imgR.bottom() - badgeH - 2.0);
        const QRectF topRect(imgR.right() - topW - 4.0, std::clamp(tR.y() + 2.0, minY, maxY), topW, badgeH);
        const QRectF botRect(imgR.right() - botW - 4.0, std::clamp(bR.y() - badgeH - 2.0, minY, maxY), botW, badgeH);

        const auto drawPiBadge = [&](const QRectF &br, const QString &txt) {
            if (br.width() < 20.0 || br.height() < 10.0) return;
            p.setPen(Qt::NoPen);
            p.setBrush(piBg);
            p.drawRoundedRect(br, 3.0, 3.0);
            p.setBrush(Qt::NoBrush);
            p.setPen(piColor);
            p.drawText(br.adjusted(3.0, 0.0, -3.0, 0.0), Qt::AlignRight | Qt::AlignVCenter, txt);
        };
        drawPiBadge(topRect, topTxt);
        if (!topRect.intersects(botRect)) {
            drawPiBadge(botRect, botTxt);
        }
    }

    // Preview Z horizontal slice indicator line
    const QPointF zL = mmToWidget(dataUMinMm_, previewZMm_);
    const QPointF zR = mmToWidget(dataUMaxMm_, previewZMm_);
    p.setPen(QPen(zLineColor, 1.5, Qt::DashLine));
    p.drawLine(zL, zR);
    p.setPen(zLineColor);
    p.drawText(QRectF(imgR.left() + 4.0, zL.y() - 16.0, 130.0, 16.0), Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("Z = %1 mm").arg(previewZMm_, 0, 'f', 1));

    // ROI box overlay (VG-style crisp emerald rectangle + 8 handles)
    const QRectF rr = roiWidgetRect().intersected(imgR);
    p.fillRect(rr, QColor(0, 212, 170, 28));
    p.setPen(QPen(roiColor, 2.0));
    p.drawRect(rr);

    const QPointF handles[8] = {
        rr.topLeft(), {rr.center().x(), rr.top()}, rr.topRight(),
        {rr.right(), rr.center().y()}, rr.bottomRight(), {rr.center().x(), rr.bottom()},
        rr.bottomLeft(), {rr.left(), rr.center().y()},
    };
    p.setBrush(roiColor);
    p.setPen(QPen(bgColor, 1.0));
    for (const auto &h : handles) {
        p.drawRect(QRectF(h.x() - 3.5, h.y() - 3.5, 7.0, 7.0));
    }

    // Compact live ROI readout pill in top-right
    const QString axisChar = (axis_ == AxisKind::Front0DegYZ) ? QStringLiteral("Y") : QStringLiteral("X");
    const QString readout = QStringLiteral("%1:[%2,%3]  Z:[%4,%5] mm")
                                .arg(axisChar)
                                .arg(roiUMinMm_, 0, 'f', 1)
                                .arg(roiUMaxMm_, 0, 'f', 1)
                                .arg(roiZMinMm_, 0, 'f', 1)
                                .arg(roiZMaxMm_, 0, 'f', 1);
    p.setPen(roiColor);
    p.drawText(QRect(10, 4, width() - 18, 20), Qt::AlignRight | Qt::AlignVCenter, readout);
}

void OrthogonalRoiCanvas::mousePressEvent(QMouseEvent *event) {
    if (!hasScout() || event->button() != Qt::LeftButton) return;
    const QPointF pos = event->position();
    if (event->modifiers() & Qt::ShiftModifier) {
        const QPointF mm = widgetToMm(pos);
        previewZMm_ = std::clamp(mm.y(), dataZMinMm_, dataZMaxMm_);
        update();
        emit previewZSelected(previewZMm_);
        return;
    }
    dragMode_ = hitTest(pos);
    dragStartMm_ = widgetToMm(pos);
    startUMin_ = roiUMinMm_;
    startUMax_ = roiUMaxMm_;
    startZMin_ = roiZMinMm_;
    startZMax_ = roiZMaxMm_;
    if (dragMode_ == DragMode::MoveBox) setCursor(Qt::ClosedHandCursor);
}

void OrthogonalRoiCanvas::mouseMoveEvent(QMouseEvent *event) {
    const QPointF pos = event->position();
    if (dragMode_ == DragMode::None) {
        updateHoverCursor(pos);
        return;
    }
    const QPointF cur = widgetToMm(pos);
    const double du = cur.x() - dragStartMm_.x();
    const double dz = cur.y() - dragStartMm_.y();
    constexpr double minSpanU = 2.0;
    constexpr double minSpanZ = 2.0;

    if (dragMode_ == DragMode::MoveZLine) {
        previewZMm_ = std::clamp(cur.y(), dataZMinMm_, dataZMaxMm_);
        update();
        emit previewZSelected(previewZMm_);
        return;
    }

    double u0 = startUMin_, u1 = startUMax_, z0 = startZMin_, z1 = startZMax_;
    switch (dragMode_) {
    case DragMode::MoveBox: {
        const double w = startUMax_ - startUMin_;
        const double h = startZMax_ - startZMin_;
        u0 = std::clamp(startUMin_ + du, dataUMinMm_, dataUMaxMm_ - w);
        u1 = u0 + w;
        z0 = std::clamp(startZMin_ + dz, dataZMinMm_, dataZMaxMm_ - h);
        z1 = z0 + h;
        break;
    }
    case DragMode::Left: u0 = std::clamp(startUMin_ + du, dataUMinMm_, startUMax_ - minSpanU); break;
    case DragMode::Right: u1 = std::clamp(startUMax_ + du, startUMin_ + minSpanU, dataUMaxMm_); break;
    case DragMode::Top: z1 = std::clamp(startZMax_ + dz, startZMin_ + minSpanZ, dataZMaxMm_); break;
    case DragMode::Bottom: z0 = std::clamp(startZMin_ + dz, dataZMinMm_, startZMax_ - minSpanZ); break;
    case DragMode::TopLeft:
        u0 = std::clamp(startUMin_ + du, dataUMinMm_, startUMax_ - minSpanU);
        z1 = std::clamp(startZMax_ + dz, startZMin_ + minSpanZ, dataZMaxMm_);
        break;
    case DragMode::TopRight:
        u1 = std::clamp(startUMax_ + du, startUMin_ + minSpanU, dataUMaxMm_);
        z1 = std::clamp(startZMax_ + dz, startZMin_ + minSpanZ, dataZMaxMm_);
        break;
    case DragMode::BottomLeft:
        u0 = std::clamp(startUMin_ + du, dataUMinMm_, startUMax_ - minSpanU);
        z0 = std::clamp(startZMin_ + dz, dataZMinMm_, startZMax_ - minSpanZ);
        break;
    case DragMode::BottomRight:
        u1 = std::clamp(startUMax_ + du, startUMin_ + minSpanU, dataUMaxMm_);
        z0 = std::clamp(startZMin_ + dz, dataZMinMm_, startZMax_ - minSpanZ);
        break;
    default: break;
    }
    roiUMinMm_ = u0;
    roiUMaxMm_ = u1;
    roiZMinMm_ = z0;
    roiZMaxMm_ = z1;
    update();
    emit roiEdited(roiUMinMm_, roiUMaxMm_, roiZMinMm_, roiZMaxMm_);
}

void OrthogonalRoiCanvas::mouseReleaseEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton && dragMode_ != DragMode::None) {
        dragMode_ = DragMode::None;
        updateHoverCursor(event->position());
    }
}

void OrthogonalRoiCanvas::mouseDoubleClickEvent(QMouseEvent *event) {
    if (!hasScout()) return;
    const QPointF mm = widgetToMm(event->position());
    previewZMm_ = std::clamp(mm.y(), dataZMinMm_, dataZMaxMm_);
    update();
    emit previewZSelected(previewZMm_);
}

CorCandidateStripWidget::CorCandidateStripWidget(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("HelicalCorStripWidget"));
    setMinimumHeight(88);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setMouseTracking(true);
    setFocusPolicy(Qt::ClickFocus);
}

void CorCandidateStripWidget::setCandidates(const std::vector<helical::CorCandidate> &candidates, double bestCorPx) {
    tiles_.clear();
    tiles_.reserve(candidates.size());
    int bestTileIdx = -1;
    double bestDiff = 1e30;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto &c = candidates[i];
        Tile t;
        t.uCorPx = c.uCorPx;
        t.score = c.combinedScore;
        t.isBest = false;
        t.image = floatToGray8AutoWindow(c.thumbPixels, c.thumbWidth, c.thumbHeight, 0.01, 0.995);
        tiles_.push_back(std::move(t));
        const double d = std::abs(c.uCorPx - bestCorPx);
        if (d < bestDiff) {
            bestDiff = d;
            bestTileIdx = static_cast<int>(i);
        }
    }
    if (bestTileIdx >= 0 && bestTileIdx < static_cast<int>(tiles_.size())) {
        tiles_[static_cast<std::size_t>(bestTileIdx)].isBest = true;
        selectedCorPx_ = tiles_[static_cast<std::size_t>(bestTileIdx)].uCorPx;
    } else {
        selectedCorPx_ = bestCorPx;
    }
    update();
}

void CorCandidateStripWidget::setSelectedCorPx(double corPx) {
    selectedCorPx_ = corPx;
    update();
}

void CorCandidateStripWidget::clearCandidates() {
    tiles_.clear();
    hoverIndex_ = -1;
    update();
}

void CorCandidateStripWidget::relayoutTiles() const {
    if (tiles_.empty()) return;
    const int n = static_cast<int>(tiles_.size());
    const int pad = 8;
    const int availW = std::max(100, width() - pad * (n + 1));
    const int tileW = std::min(148, availW / n);
    const int tileH = std::max(80, height() - 14);
    const int totalW = n * tileW + (n - 1) * pad;
    const int startX = std::max(pad, (width() - totalW) / 2);
    for (int i = 0; i < n; ++i) {
        tiles_[static_cast<std::size_t>(i)].rect = QRect(startX + i * (tileW + pad), 7, tileW, tileH);
    }
}

int CorCandidateStripWidget::hitTestTile(const QPoint &pos) const {
    relayoutTiles();
    for (std::size_t i = 0; i < tiles_.size(); ++i) {
        if (tiles_[i].rect.contains(pos)) return static_cast<int>(i);
    }
    return -1;
}

void CorCandidateStripWidget::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    const bool dark = IconManager::instance().isDark();
    p.fillRect(rect(), dark ? QColor(24, 27, 32) : QColor(242, 244, 248));
    p.setPen(palette().color(QPalette::Mid));
    p.drawRect(rect().adjusted(0, 0, -1, -1));

    if (tiles_.empty()) {
        p.setPen(palette().color(QPalette::PlaceholderText));
        p.drawText(rect().adjusted(10, 4, -10, -4), Qt::AlignCenter | Qt::TextWordWrap,
                   ct::i18n::tr("Click 'One-Click COR' to sweep candidate rotation centers and visually pick the sharpest tile."));
        return;
    }

    relayoutTiles();
    const QColor accent = palette().color(QPalette::Highlight);
    const QColor bestCol = QColor(0, 200, 140);
    const QColor textCol = dark ? QColor(232, 236, 242) : QColor(28, 32, 40);
    const QColor mutedCol = dark ? QColor(150, 158, 170) : QColor(90, 98, 110);

    for (std::size_t i = 0; i < tiles_.size(); ++i) {
        const auto &t = tiles_[i];
        const bool isSel = std::abs(t.uCorPx - selectedCorPx_) < 1e-3;
        const bool isHover = (static_cast<int>(i) == hoverIndex_);
        const QRect r = t.rect;

        p.fillRect(r, dark ? QColor(32, 36, 44) : QColor(252, 253, 255));
        const QRect imgBox = r.adjusted(4, 4, -4, -34);
        if (!t.image.isNull() && imgBox.isValid()) {
            const QSize fitted = t.image.size().scaled(imgBox.size(), Qt::KeepAspectRatio);
            const QRect target(imgBox.left() + (imgBox.width() - fitted.width()) / 2,
                               imgBox.top() + (imgBox.height() - fitted.height()) / 2,
                               fitted.width(), fitted.height());
            p.drawImage(target, t.image);
        }

        const QColor borderCol = isSel ? accent : (t.isBest ? bestCol : (isHover ? textCol : palette().color(QPalette::Mid)));
        p.setPen(QPen(borderCol, isSel ? 2.2 : (t.isBest ? 1.8 : 1.0)));
        p.drawRect(r.adjusted(0, 0, -1, -1));

        QFont f = font();
        f.setBold(isSel || t.isBest);
        p.setFont(f);
        p.setPen(isSel ? accent : (t.isBest ? bestCol : textCol));
        const QString label = t.isBest ? QStringLiteral("★ %1 px").arg(t.uCorPx, 0, 'f', 2)
                                       : QStringLiteral("%1 px").arg(t.uCorPx, 0, 'f', 2);
        p.drawText(QRect(r.left() + 2, r.bottom() - 31, r.width() - 4, 15), Qt::AlignCenter, label);

        p.setFont(font());
        p.setPen(mutedCol);
        p.drawText(QRect(r.left() + 2, r.bottom() - 16, r.width() - 4, 14), Qt::AlignCenter,
                   QStringLiteral("S=%1").arg(t.score * 1000.0, 0, 'f', 2));
    }
}

void CorCandidateStripWidget::mousePressEvent(QMouseEvent *event) {
    if (event->button() != Qt::LeftButton) return;
    const int idx = hitTestTile(event->pos());
    if (idx >= 0 && idx < static_cast<int>(tiles_.size())) {
        selectedCorPx_ = tiles_[static_cast<std::size_t>(idx)].uCorPx;
        update();
        emit candidateSelected(idx, selectedCorPx_);
    }
}

void CorCandidateStripWidget::keyPressEvent(QKeyEvent *event) {
    if (tiles_.empty()) {
        QWidget::keyPressEvent(event);
        return;
    }
    int cur = 0;
    double bestDist = 1e18;
    for (std::size_t i = 0; i < tiles_.size(); ++i) {
        const double d = std::abs(tiles_[i].uCorPx - selectedCorPx_);
        if (d < bestDist) {
            bestDist = d;
            cur = static_cast<int>(i);
        }
    }
    int next = cur;
    if (event->key() == Qt::Key_Left) next = std::max(0, cur - 1);
    else if (event->key() == Qt::Key_Right) next = std::min(static_cast<int>(tiles_.size()) - 1, cur + 1);
    else {
        QWidget::keyPressEvent(event);
        return;
    }
    if (next != cur) {
        selectedCorPx_ = tiles_[static_cast<std::size_t>(next)].uCorPx;
        update();
        emit candidateSelected(next, selectedCorPx_);
    }
}

void CorCandidateStripWidget::mouseMoveEvent(QMouseEvent *event) {
    const int idx = hitTestTile(event->pos());
    if (idx != hoverIndex_) {
        hoverIndex_ = idx;
        setCursor(idx >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
        update();
    }
}

void CorCandidateStripWidget::leaveEvent(QEvent *) {
    if (hoverIndex_ != -1) {
        hoverIndex_ = -1;
        setCursor(Qt::ArrowCursor);
        update();
    }
}

} // namespace ct::detail
