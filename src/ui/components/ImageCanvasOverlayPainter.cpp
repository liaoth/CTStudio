#include "ui/components/ImageCanvas.h"
#include "ui/components/ImageCanvasInternal.h"
#include "AppSettings.h"
#include "ui/theme/ThemeManager.h"

#include <QCoreApplication>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <cmath>

namespace ct {
namespace {

QFont makeOverlayFont(const QString &family, qreal pointSize,
                      QFont::Weight weight = QFont::Normal) {
    QFont font(family);
    font.setPointSizeF(pointSize);
    font.setWeight(weight);
    font.setStyleStrategy(static_cast<QFont::StyleStrategy>(
        QFont::PreferAntialias | QFont::PreferQuality));
    font.setHintingPreference(QFont::PreferNoHinting);
    return font;
}

QString formatMeasurementCalloutImpl(const proc::MeasurementItem &item, double pixelSpacingMm) {
    const auto &s = AppSettings::instance();
    const int unitMode = s.measurementUnit(); // 0=Auto, 1=mm, 2=um, 3=px
    const int dec = s.measurementDecimals();
    const bool showStats = s.measurementShowStats();

    const bool hasCalibration = (pixelSpacingMm > 1e-9);
    auto fmtLen = [&](double px) -> QString {
        if (unitMode == 3 || !hasCalibration) {
            return QStringLiteral("%1 px").arg(px, 0, 'f', dec);
        }
        if (unitMode == 2) {
            return QStringLiteral("%1 µm").arg(px * pixelSpacingMm * 1000.0, 0, 'f', dec);
        }
        return QStringLiteral("%1 mm").arg(px * pixelSpacingMm, 0, 'f', dec);
    };
    auto fmtArea = [&](double px2) -> QString {
        if (unitMode == 3 || !hasCalibration) {
            return QStringLiteral("%1 px²").arg(px2, 0, 'f', dec);
        }
        if (unitMode == 2) {
            return QStringLiteral("%1 µm²").arg(px2 * pixelSpacingMm * pixelSpacingMm * 1e6, 0, 'f', dec);
        }
        return QStringLiteral("%1 mm²").arg(px2 * pixelSpacingMm * pixelSpacingMm, 0, 'f', dec);
    };

    QString out;
    switch (item.kind) {
    case proc::MeasurementKind::Line: {
        const double len = (item.autoEdgeEnabled && item.edgeDetected)
                               ? item.edgeDistancePx : item.fullLengthPx;
        out = fmtLen(len);
        if (item.autoEdgeEnabled && item.edgeDetected) out += QCoreApplication::translate("CtStudio", " (Edge)");
        break;
    }
    case proc::MeasurementKind::Profile:
        out = QCoreApplication::translate("CtStudio", "Profile %1").arg(fmtLen(item.fullLengthPx));
        break;
    case proc::MeasurementKind::Angle:
        out = QStringLiteral("%1°").arg(item.angleDeg, 0, 'f', dec);
        break;
    case proc::MeasurementKind::Circle:
        out = QStringLiteral("Ø %1 · A %2").arg(fmtLen(item.radiusPx * 2.0), fmtArea(item.areaPx2));
        break;
    case proc::MeasurementKind::Ellipse:
    case proc::MeasurementKind::Rectangle:
        out = QStringLiteral("%1 × %2 · A %3")
                  .arg(fmtLen(item.widthPx), fmtLen(item.heightPx), fmtArea(item.areaPx2));
        break;
    case proc::MeasurementKind::Polygon:
        out = QStringLiteral("A %1 · P %2").arg(fmtArea(item.areaPx2), fmtLen(item.perimeterPx));
        break;
    }
    if (showStats && item.roiStats.valid) {
        out += QStringLiteral(" · μ %1").arg(item.roiStats.meanVal, 0, 'f', 1);
    }
    return out;
}

void drawCalloutPill(QPainter &painter, const QPointF &anchor, const QString &text,
                     bool selected, const QSize &viewportSize) {
    if (text.isEmpty()) return;
    const auto &s = AppSettings::instance();
    const QFont font = makeOverlayFont(QStringLiteral("Cascadia Mono"),
                                       static_cast<double>(s.measurementFontSize()),
                                       QFont::Medium);
    painter.setFont(font);
    const QFontMetricsF fm(font);
    const QRectF textRect = fm.boundingRect(text);
    const qreal bw = textRect.width() + 12.0;
    const qreal bh = textRect.height() + 6.0;
    const QRect vp(QPoint(0, 0), viewportSize);
    qreal bx = anchor.x() + 8.0;
    qreal by = anchor.y() - textRect.height() - 10.0;
    if (vp.width() > bw + 8.0) {
        bx = std::clamp(bx, 4.0, static_cast<qreal>(vp.width()) - bw - 4.0);
    }
    if (vp.height() > bh + 8.0) {
        by = std::clamp(by, 4.0, static_cast<qreal>(vp.height()) - bh - 4.0);
    }
    const QRectF box(bx, by, bw, bh);
    QColor bg(s.measurementLabelBgColor());
    if (!bg.isValid()) bg = QColor(24, 24, 24);
    bg.setAlpha(qRound(s.measurementLabelBgOpacity() * 2.55));
    QColor border(selected ? s.measurementSelectedColor() : s.measurementColor());
    if (!border.isValid()) border = selected ? QColor(QStringLiteral("#FFBE32")) : QColor(QStringLiteral("#3CE1FF"));
    border.setAlpha(qRound(s.measurementOpacity() * 2.55));
    QColor fg(s.measurementTextColor());
    if (!fg.isValid()) fg = QColor(QStringLiteral("#F5F7FA"));
    fg.setAlpha(qRound(s.measurementOpacity() * 2.55));

    painter.setBrush(bg);
    painter.setPen(QPen(border, 1.0));
    painter.drawRoundedRect(box, 3.0, 3.0);
    painter.setPen(fg);
    painter.drawText(box, Qt::AlignCenter, text);
}

} // namespace

QString ImageCanvas::formatMeasurementCallout(const proc::MeasurementItem &item,
                                              double pixelSpacingMm) {
    return formatMeasurementCalloutImpl(item, pixelSpacingMm);
}

bool ImageCanvas::hitTestCrosshair(const QPointF &widgetPos) const {
    if (!crosshair_.enabled || !hasImage()) return false;
    const QPointF center = imageToWidget(crosshair_.position);
    return std::hypot(widgetPos.x() - center.x(), widgetPos.y() - center.y()) <= 12.0;
}

void ImageCanvas::drawCrosshair(QPainter &painter) const {
    if (!crosshair_.enabled || !hasImage()) return;
    QPointF pos = crosshair_.position;
    if (pos.x() < 0.0 || pos.y() < 0.0) {
        const QSize sz = imageSize();
        pos = QPointF(sz.width() * 0.5, sz.height() * 0.5);
    }
    const QRectF target = targetRect();
    const QPointF c = imageToWidget(pos);

    QColor col = crosshair_.color.isValid() ? crosshair_.color : QColor(QStringLiteral("#00E5A0"));
    col.setAlpha(qRound(crosshair_.opacity * 2.55));
    QPen pen(col, static_cast<qreal>(crosshair_.lineWidth), crosshair_.lineStyle);
    pen.setCosmetic(true);

    painter.save();
    painter.setClipRect(target);
    painter.setPen(pen);
    const double gap = static_cast<double>(crosshair_.centerGap);
    if (gap <= 0.5) {
        painter.drawLine(QPointF(target.left(), c.y()), QPointF(target.right(), c.y()));
        painter.drawLine(QPointF(c.x(), target.top()), QPointF(c.x(), target.bottom()));
    } else {
        painter.drawLine(QPointF(target.left(), c.y()), QPointF(c.x() - gap, c.y()));
        painter.drawLine(QPointF(c.x() + gap, c.y()), QPointF(target.right(), c.y()));
        painter.drawLine(QPointF(c.x(), target.top()), QPointF(c.x(), c.y() - gap));
        painter.drawLine(QPointF(c.x(), c.y() + gap), QPointF(c.x(), target.bottom()));
        QPen dotPen(col, 1.0, Qt::SolidLine);
        painter.setPen(dotPen);
        painter.setBrush(Qt::NoBrush);
        painter.drawEllipse(c, 2.5, 2.5);
    }
    if (crosshair_.showCoords) {
        painter.setClipping(false);
        const QString coordText = QStringLiteral("(%1, %2)")
                                      .arg(std::lround(pos.x()))
                                      .arg(std::lround(pos.y()));
        const QFont cf = makeOverlayFont(QStringLiteral("Cascadia Mono"), 8.5);
        painter.setFont(cf);
        const QRectF tr = QFontMetricsF(cf).boundingRect(coordText);
        const QRectF pill(c.x() + 10.0, c.y() + 10.0, tr.width() + 10.0, tr.height() + 4.0);
        painter.setBrush(QColor(16, 20, 28, 210));
        painter.setPen(QPen(col, 1.0));
        painter.drawRoundedRect(pill, 3.0, 3.0);
        painter.setPen(QColor(QStringLiteral("#F0F4F8")));
        painter.drawText(pill, Qt::AlignCenter, coordText);
    }
    painter.restore();
}

void ImageCanvas::drawSingleMeasurement(QPainter &painter,
                                        const proc::MeasurementItem &item,
                                        bool selected,
                                        bool isDraft) const {
    if (item.points.isEmpty()) return;
    const auto &s = AppSettings::instance();
    const int alpha = qRound(s.measurementOpacity() * 2.55);
    QColor baseColor(selected ? s.measurementSelectedColor() : s.measurementColor());
    if (!baseColor.isValid()) {
        baseColor = selected ? QColor(QStringLiteral("#FFBE32")) : QColor(QStringLiteral("#3CE1FF"));
    }
    if (isDraft && !selected) baseColor = baseColor.lighter(115);
    baseColor.setAlpha(alpha);
    const QColor mainColor = baseColor;
    QColor fillColor = mainColor;
    fillColor.setAlpha(std::min(alpha, 34));
    const double baseW = static_cast<double>(s.measurementLineWidth());
    QPen mainPen(mainColor, selected ? baseW + 0.6 : baseW);
    mainPen.setCapStyle(Qt::RoundCap);
    mainPen.setJoinStyle(Qt::RoundJoin);
    if (isDraft) mainPen.setStyle(Qt::DashLine);
    const QString calloutText = onFormatMeasurementCallout
        ? onFormatMeasurementCallout(item) : formatMeasurementCallout(item, pixelSpacingMm());

    painter.save();
    painter.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing, true);

    switch (item.kind) {
    case proc::MeasurementKind::Line: {
        if (item.points.size() < 2) break;
        const QPointF w1 = imageToWidget(item.points[0]);
        const QPointF w2 = imageToWidget(item.points[1]);
        const QPointF dv = w2 - w1;
        const double wlen = std::hypot(dv.x(), dv.y());

        // Draw caliper search corridor if auto-edge enabled
        if (item.autoEdgeEnabled && wlen > 2.0) {
            const double halfBandW =
                std::max(3.0, item.caliperBandWidthPx * 0.5 * state_.zoom);
            const QPointF n(-dv.y() / wlen * halfBandW, dv.x() / wlen * halfBandW);
            QPolygonF corridor;
            corridor << (w1 + n) << (w2 + n) << (w2 - n) << (w1 - n);
            QPen corrPen(QColor(56, 189, 248, 110), 1.0, Qt::DotLine);
            painter.setPen(corrPen);
            painter.setBrush(QColor(56, 189, 248, 16));
            painter.drawPolygon(corridor);
        }

        painter.setPen(mainPen);
        painter.drawLine(w1, w2);

        // Draw sub-pixel detected boundary ticks E1 & E2
        if (item.autoEdgeEnabled && item.edgeDetected && wlen > 2.0) {
            const QPointF e1 = imageToWidget(item.edgePoint1);
            const QPointF e2 = imageToWidget(item.edgePoint2);
            const QPointF n(-dv.y() / wlen * 9.0, dv.x() / wlen * 9.0);
            painter.setPen(QPen(QColor(QStringLiteral("#22D3EE")), 2.4));
            painter.drawLine(e1, e2);
            painter.setPen(QPen(QColor(QStringLiteral("#F59E0B")), 2.2));
            painter.drawLine(e1 - n, e1 + n);
            painter.drawLine(e2 - n, e2 + n);
            painter.setBrush(QColor(QStringLiteral("#F59E0B")));
            painter.drawEllipse(e1, 3.0, 3.0);
            painter.drawEllipse(e2, 3.0, 3.0);
        }
        drawCalloutPill(painter, (w1 + w2) * 0.5, calloutText, selected, size());
        break;
    }
    case proc::MeasurementKind::Profile: {
        if (item.points.size() < 2) break;
        const QPointF w1 = imageToWidget(item.points[0]);
        const QPointF w2 = imageToWidget(item.points[1]);
        const QPointF dv = w2 - w1;
        const double wlen = std::hypot(dv.x(), dv.y());
        const QColor profColor = selected ? QColor(QStringLiteral("#F59E0B"))
                                          : QColor(QStringLiteral("#10B981"));
        if (item.caliperBandWidthPx > 1 && wlen > 2.0) {
            const double halfBandW = std::max(2.0, item.caliperBandWidthPx * 0.5 * state_.zoom);
            const QPointF n(-dv.y() / wlen * halfBandW, dv.x() / wlen * halfBandW);
            QPolygonF corridor;
            corridor << (w1 + n) << (w2 + n) << (w2 - n) << (w1 - n);
            painter.setPen(QPen(QColor(16, 185, 129, 120), 1.0, Qt::DotLine));
            painter.setBrush(QColor(16, 185, 129, 20));
            painter.drawPolygon(corridor);
        }
        QPen pPen(profColor, selected ? 2.4 : 1.9, isDraft ? Qt::DashLine : Qt::SolidLine);
        painter.setPen(pPen);
        painter.drawLine(w1, w2);
        // Direction arrowhead at P2 to match 1D profile X-axis direction (P1 -> P2)
        if (wlen > 12.0) {
            const QPointF u(dv.x() / wlen, dv.y() / wlen);
            const QPointF n(-u.y(), u.x());
            const QPointF tip = w2;
            const QPointF base = w2 - u * 10.0;
            QPolygonF arrow;
            arrow << tip << (base + n * 4.5) << (base - n * 4.5);
            painter.setBrush(profColor);
            painter.drawPolygon(arrow);
        }
        drawCalloutPill(painter, (w1 + w2) * 0.5, calloutText, selected, size());
        break;
    }
    case proc::MeasurementKind::Angle: {
        painter.setPen(mainPen);
        const QPointF w0 = imageToWidget(item.points[0]);
        if (item.points.size() >= 2) {
            const QPointF wv = imageToWidget(item.points[1]);
            painter.drawLine(w0, wv);
            if (item.points.size() >= 3) {
                const QPointF w2 = imageToWidget(item.points[2]);
                painter.drawLine(wv, w2);
                // Draw angle arc around vertex
                const double a1 = std::atan2(-(w0.y() - wv.y()), w0.x() - wv.x()) * 180.0 / 3.14159265358979323846;
                const double a2 = std::atan2(-(w2.y() - wv.y()), w2.x() - wv.x()) * 180.0 / 3.14159265358979323846;
                double span = a2 - a1;
                while (span > 180.0) span -= 360.0;
                while (span < -180.0) span += 360.0;
                const double arcR = 24.0;
                const QRectF arcRect(wv.x() - arcR, wv.y() - arcR, arcR * 2.0, arcR * 2.0);
                painter.setPen(QPen(QColor(QStringLiteral("#22D3EE")), 1.6));
                painter.drawArc(arcRect, static_cast<int>(std::lround(a1 * 16.0)),
                                static_cast<int>(std::lround(span * 16.0)));
                drawCalloutPill(painter, wv, calloutText, selected, size());
            }
        }
        break;
    }
    case proc::MeasurementKind::Circle: {
        if (item.points.size() < 2) break;
        const QPointF wc = imageToWidget(item.points[0]);
        const QPointF wr = imageToWidget(item.points[1]);
        const double rW = std::hypot(wr.x() - wc.x(), wr.y() - wc.y());
        painter.setPen(mainPen);
        painter.setBrush(fillColor);
        painter.drawEllipse(wc, rW, rW);
        painter.setPen(QPen(mainColor, 1.0, Qt::DotLine));
        painter.drawLine(wc, wr);
        drawCalloutPill(painter, QPointF(wc.x(), wc.y() - rW), calloutText, selected, size());
        break;
    }
    case proc::MeasurementKind::Ellipse: {
        if (item.points.size() < 2) break;
        const QRectF r = QRectF(imageToWidget(item.points[0]),
                                imageToWidget(item.points[1])).normalized();
        painter.setPen(mainPen);
        painter.setBrush(fillColor);
        painter.drawEllipse(r);
        drawCalloutPill(painter, QPointF(r.center().x(), r.top()), calloutText, selected, size());
        break;
    }
    case proc::MeasurementKind::Rectangle: {
        if (item.points.size() < 2) break;
        const QRectF r = QRectF(imageToWidget(item.points[0]),
                                imageToWidget(item.points[1])).normalized();
        painter.setPen(mainPen);
        painter.setBrush(fillColor);
        painter.drawRect(r);
        drawCalloutPill(painter, QPointF(r.left(), r.top()), calloutText, selected, size());
        break;
    }
    case proc::MeasurementKind::Polygon: {
        QPolygonF poly;
        for (const auto &p : item.points) poly << imageToWidget(p);
        painter.setPen(mainPen);
        if (isDraft) {
            painter.drawPolyline(poly);
            if (!poly.isEmpty()) {
                painter.drawLine(poly.last(), imageToWidget(hoverImagePt_));
            }
        } else {
            painter.setBrush(fillColor);
            painter.drawPolygon(poly);
            if (!poly.isEmpty()) {
                drawCalloutPill(painter, poly.boundingRect().topLeft(), calloutText, selected, size());
            }
        }
        break;
    }
    }

    // Draw crisp control handles
    const double hr = static_cast<double>(s.measurementHandleSize());
    painter.setPen(QPen(QColor(QStringLiteral("#0F172A")), 1.2));
    painter.setBrush(selected ? mainColor : QColor(QStringLiteral("#E2E8F0")));
    for (const auto &p : item.points) {
        painter.drawEllipse(imageToWidget(p), selected ? hr : std::max(2.5, hr - 1.0),
                            selected ? hr : std::max(2.5, hr - 1.0));
    }
    painter.restore();
}

void ImageCanvas::drawMeasurements(QPainter &painter) const {
    for (const auto &m : measurements()) {
        drawSingleMeasurement(painter, m, m.id == selectedMeasurementId_, false);
    }
    if (draft_.has_value()) {
        drawSingleMeasurement(painter, *draft_, false, true);
    }
}

void ImageCanvas::paintOverlays(QPainter &painter, const QSize &viewportSize) const {
    painter.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing, true);
    const QRect vpRect(QPoint(0, 0), viewportSize);
    if (!hasImage()) {
        painter.setPen(QColor(QStringLiteral("#94A3B8")));
        QFont titleFont = painter.font();
        titleFont.setPointSizeF(11.0);
        titleFont.setWeight(QFont::Medium);
        titleFont.setStyleStrategy(static_cast<QFont::StyleStrategy>(
            QFont::PreferAntialias | QFont::PreferQuality));
        titleFont.setHintingPreference(QFont::PreferNoHinting);
        painter.setFont(titleFont);
        const QRect centerBox = vpRect.adjusted(24, -14, -24, -14);
        painter.drawText(centerBox, Qt::AlignCenter,
                         QCoreApplication::translate("CtStudio", "Open an image or load from File -> Sample Images"));
        painter.setPen(QColor(QStringLiteral("#64748B")));
        QFont hintFont = painter.font();
        hintFont.setPointSizeF(9.0);
        hintFont.setWeight(QFont::Normal);
        painter.setFont(hintFont);
        painter.drawText(vpRect.adjusted(24, 24, -24, 24), Qt::AlignCenter,
                         QCoreApplication::translate("CtStudio", "Left-drag to pan · Wheel to zoom · Right-drag for W/L · Double-click to fit"));
        return;
    }

    // Overlay measurements & configurable crosshair in image coordinates
    drawMeasurements(painter);
    drawCrosshair(painter);

    // Non-destructive raw/filtered badge at top-left when processed
    if (hasProcessedImage()) {
        const QString badgeText = showingRawComparison_
                                      ? QCoreApplication::translate("CtStudio", "Comparing Raw (source pixels untouched)")
                                      : QCoreApplication::translate("CtStudio", "Filtered: %1").arg(activeFilterLabel());
        const QFont bf = makeOverlayFont(QStringLiteral("Microsoft YaHei UI"), 8.5);
        painter.setFont(bf);
        const QRectF br = QFontMetricsF(bf).boundingRect(badgeText);
        const QRectF pill(10.0, 10.0, br.width() + 18.0, br.height() + 10.0);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setBrush(showingRawComparison_ ? QColor(180, 83, 9, 220)
                                               : QColor(30, 58, 138, 220));
        painter.setPen(QPen(QColor(255, 255, 255, 80), 1.0));
        painter.drawRoundedRect(pill, 5.0, 5.0);
        painter.setPen(QColor(QStringLiteral("#F8FAFC")));
        painter.drawText(pill, Qt::AlignCenter, badgeText);
    }

    if (showHistogramOverlay_ && stats_.valid) {
        const QRectF box(viewportSize.width() - 224.0, 10.0, 214.0, 118.0);
        painter.setBrush(QColor(15, 20, 30, 218));
        painter.setPen(QPen(QColor(79, 148, 255, 110), 1.0));
        painter.drawRoundedRect(box, 6.0, 6.0);

        std::uint32_t peak = 1;
        for (const auto c : stats_.histogram) peak = std::max(peak, c);
        const qreal barBaseY = box.top() + 64.0;
        const qreal barLeft = box.left() + 10.0;
        const qreal barW = (box.width() - 20.0) / 64.0;
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(QStringLiteral("#4F94FF")));
        for (std::size_t i = 0; i < 64; ++i) {
            const double hNorm =
                std::log1p(static_cast<double>(stats_.histogram[i])) /
                std::log1p(static_cast<double>(peak));
            const qreal bh = std::max(1.0, hNorm * 48.0);
            painter.drawRect(QRectF(barLeft + i * barW, barBaseY - bh,
                                    std::max(1.0, barW - 0.5), bh));
        }

        const QFont statFont = makeOverlayFont(QStringLiteral("Cascadia Mono"), 8.0);
        painter.setFont(statFont);
        const auto d = activeBuffer().native;
        const bool useCal = useCalibratedDisplay_ && d && d->hasCalibration();
        const double s = useCal ? d->slope : 1.0;
        const double b = useCal ? d->intercept : 0.0;
        const double dispMean = stats_.meanVal * s + b;
        const double dispStd = stats_.stdDev * std::abs(s);
        double dispMin = stats_.minVal * s + b;
        double dispMax = stats_.maxVal * s + b;
        if (s < 0.0) std::swap(dispMin, dispMax);
        auto fmtStat = [](double v) { return QString::number(v, 'g', 6); };
        painter.setPen(QColor(QStringLiteral("#CBD5E1")));
        painter.drawText(
            QRectF(box.left() + 10.0, barBaseY + 6.0, box.width() - 20.0, 20.0),
            Qt::AlignLeft | Qt::AlignVCenter,
            QStringLiteral("μ %1 · σ %2").arg(fmtStat(dispMean), fmtStat(dispStd)));
        painter.setPen(stats_.saturatedRatio > 0.001
                           ? QColor(QStringLiteral("#F59E0B"))
                           : QColor(QStringLiteral("#94A3B8")));
        painter.drawText(
            QRectF(box.left() + 10.0, barBaseY + 24.0, box.width() - 20.0, 20.0),
            Qt::AlignLeft | Qt::AlignVCenter,
            QStringLiteral("Min %1 · Max %2 · Sat %3%")
                .arg(fmtStat(dispMin), fmtStat(dispMax))
                .arg(stats_.saturatedRatio * 100.0, 0, 'f', 2));
    }
}

} // namespace ct
