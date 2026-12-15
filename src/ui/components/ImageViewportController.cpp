#include "ui/components/ImageCanvas.h"
#include "ui/components/ImageCanvasInternal.h"

#include <QCoreApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace ct {

void ImageCanvas::wheelEvent(QWheelEvent *event) {
    if (!hasImage()) {
        QWidget::wheelEvent(event);
        return;
    }
    const int delta = event->angleDelta().y();
    if (delta == 0) {
        QWidget::wheelEvent(event);
        return;
    }
    const QPointF position = event->position();
    const QPointF imagePoint = widgetToImage(position);
    const double factor = std::pow(1.0015, static_cast<double>(delta));
    const double newZoom = std::clamp(state_.zoom * factor, detail::canvas::kMinimumZoom, detail::canvas::kMaximumZoom);
    if (newZoom == state_.zoom) {
        event->accept();
        return;
    }
    const QSize sz = imageSize();
    const double newWidth = sz.width() * newZoom;
    const double newHeight = sz.height() * newZoom;
    const QPointF newTopLeft(position.x() - imagePoint.x() * newZoom,
                             position.y() - imagePoint.y() * newZoom);
    const QPointF newCentre(newTopLeft.x() + newWidth * 0.5,
                            newTopLeft.y() + newHeight * 0.5);
    state_.zoom = newZoom;
    state_.panX = newCentre.x() - width() * 0.5;
    state_.panY = newCentre.y() - height() * 0.5;
    clampPan();
    requestViewportRepaint(false, true);
    notifyStateChanged();
    event->accept();
}

bool ImageCanvas::hitTestHandle(const QPointF &widgetPos,
                                std::uint64_t *outId,
                                int *outHandleIdx) const {
    const auto &items = measurements();
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        for (int i = 0; i < it->points.size(); ++i) {
            const QPointF wp = imageToWidget(it->points[i]);
            if (std::hypot(wp.x() - widgetPos.x(), wp.y() - widgetPos.y()) <= detail::canvas::kHandleHitRadiusPx) {
                if (outId) *outId = it->id;
                if (outHandleIdx) *outHandleIdx = i;
                return true;
            }
        }
    }
    return false;
}

std::uint64_t ImageCanvas::hitTestMeasurementBody(const QPointF &widgetPos) const {
    const auto &items = measurements();
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        const auto &m = *it;
        if ((m.kind == proc::MeasurementKind::Line || m.kind == proc::MeasurementKind::Profile) &&
            m.points.size() >= 2) {
            if (detail::canvas::pointToSegmentDistance(widgetPos, imageToWidget(m.points[0]),
                                       imageToWidget(m.points[1])) <= 7.0) {
                return m.id;
            }
        } else if (m.kind == proc::MeasurementKind::Angle && m.points.size() >= 3) {
            const QPointF w0 = imageToWidget(m.points[0]);
            const QPointF wv = imageToWidget(m.points[1]);
            const QPointF w2 = imageToWidget(m.points[2]);
            if (detail::canvas::pointToSegmentDistance(widgetPos, w0, wv) <= 7.0 ||
                detail::canvas::pointToSegmentDistance(widgetPos, wv, w2) <= 7.0) {
                return m.id;
            }
        } else if (m.kind == proc::MeasurementKind::Circle && m.points.size() >= 2) {
            const QPointF wc = imageToWidget(m.points[0]);
            const QPointF wr = imageToWidget(m.points[1]);
            const double r = std::hypot(wr.x() - wc.x(), wr.y() - wc.y());
            const double d = std::hypot(widgetPos.x() - wc.x(), widgetPos.y() - wc.y());
            if (std::abs(d - r) <= 8.0) return m.id;
        } else if ((m.kind == proc::MeasurementKind::Rectangle ||
                    m.kind == proc::MeasurementKind::Ellipse) &&
                   m.points.size() >= 2) {
            const QRectF r = QRectF(imageToWidget(m.points[0]),
                                    imageToWidget(m.points[1])).normalized();
            if (r.adjusted(-6, -6, 6, 6).contains(widgetPos)) return m.id;
        } else if (m.kind == proc::MeasurementKind::Polygon && m.points.size() >= 3) {
            QPolygonF poly;
            for (const auto &p : m.points) poly << imageToWidget(p);
            if (poly.containsPoint(widgetPos, Qt::OddEvenFill)) return m.id;
        }
    }
    return 0;
}

void ImageCanvas::commitDraftMeasurement() {
    if (!draft_.has_value()) return;
    proc::MeasurementItem item = std::move(*draft_);
    draft_.reset();
    item.id = allocateMeasurementId();
    const auto &buf = activeBuffer();
    if (!buf.isNull()) {
        proc::recomputeMeasurement(item, buf.analysisMat(), edgeDetectOptions());
    }
    selectedMeasurementId_ = item.id;
    if (onMeasurementCommitted) {
        onMeasurementCommitted(std::move(item));
        invalidateOverlay();
    } else {
        addMeasurementDirect(std::move(item));
    }
}

void ImageCanvas::mousePressEvent(QMouseEvent *event) {
    setFocus(Qt::MouseFocusReason);
    if (!hasImage()) {
        QWidget::mousePressEvent(event);
        return;
    }
    const QPointF wPos = event->position();
    const QPointF imgPos = widgetToImage(wPos);

    if (event->button() == Qt::RightButton) {
        if (toolMode_ == ToolMode::Polygon && draft_.has_value()) {
            if (draft_->points.size() >= 3) {
                commitDraftMeasurement();
            } else {
                draft_.reset();
                requestViewportRepaint();
            }
            event->accept();
            return;
        }
        windowing_ = true;
        lastMouse_ = wPos;
        setCursor(Qt::SizeVerCursor);
        event->accept();
        return;
    }

    if (event->button() != Qt::LeftButton) {
        QWidget::mousePressEvent(event);
        return;
    }

    if (crosshair_.enabled && (event->modifiers() & Qt::AltModifier)) {
        draggingCrosshair_ = true;
        setCrosshairPosition(QPointF(std::floor(imgPos.x()), std::floor(imgPos.y())));
        setCursor(Qt::CrossCursor);
        event->accept();
        return;
    }

    if (toolMode_ == ToolMode::Pan) {
        if (hitTestCrosshair(wPos)) {
            draggingCrosshair_ = true;
            setCursor(Qt::CrossCursor);
            event->accept();
            return;
        }
        std::uint64_t hitId = 0;
        int handleIdx = -1;
        if (hitTestHandle(wPos, &hitId, &handleIdx)) {
            selectedMeasurementId_ = hitId;
            draggingHandle_ = true;
            draggingId_ = hitId;
            draggingHandleIdx_ = handleIdx;
            interactiveMetrologyTimer_.invalidate();
            if (const auto *m = document()->findMeasurementMutable(hitId)) {
                dragStartSnapshot_ = *m;
            }
            setCursor(Qt::SizeAllCursor);
            requestViewportRepaint();
            if (onMeasurementsChanged) onMeasurementsChanged();
            event->accept();
            return;
        }
        const std::uint64_t bodyId = hitTestMeasurementBody(wPos);
        if (bodyId != 0 && bodyId != selectedMeasurementId_) {
            selectedMeasurementId_ = bodyId;
            requestViewportRepaint();
            if (onMeasurementsChanged) onMeasurementsChanged();
        }
        panning_ = true;
        lastMouse_ = wPos;
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }

    if (toolMode_ == ToolMode::Line || toolMode_ == ToolMode::Profile ||
        toolMode_ == ToolMode::Circle ||
        toolMode_ == ToolMode::Ellipse || toolMode_ == ToolMode::Rectangle) {
        proc::MeasurementItem item;
        if (toolMode_ == ToolMode::Line) item.kind = proc::MeasurementKind::Line;
        else if (toolMode_ == ToolMode::Profile) item.kind = proc::MeasurementKind::Profile;
        else if (toolMode_ == ToolMode::Circle) item.kind = proc::MeasurementKind::Circle;
        else if (toolMode_ == ToolMode::Ellipse) item.kind = proc::MeasurementKind::Ellipse;
        else item.kind = proc::MeasurementKind::Rectangle;
        const auto eo = edgeDetectOptions();
        item.autoEdgeEnabled = (toolMode_ == ToolMode::Line) && eo.enabled;
        item.caliperBandWidthPx = (toolMode_ == ToolMode::Profile) ? 3 : eo.bandWidthPx;
        item.points = {imgPos, imgPos};
        draft_ = std::move(item);
        requestViewportRepaint();
        event->accept();
        return;
    }

    if (toolMode_ == ToolMode::Angle) {
        if (!draft_.has_value()) {
            proc::MeasurementItem item;
            item.kind = proc::MeasurementKind::Angle;
            item.points = {imgPos, imgPos};
            draft_ = std::move(item);
        } else if (draft_->points.size() == 2) {
            draft_->points[1] = imgPos;
            draft_->points.push_back(imgPos);
        } else if (draft_->points.size() >= 3) {
            draft_->points[2] = imgPos;
            commitDraftMeasurement();
        }
        requestViewportRepaint();
        event->accept();
        return;
    }

    if (toolMode_ == ToolMode::Polygon) {
        if (!draft_.has_value()) {
            proc::MeasurementItem item;
            item.kind = proc::MeasurementKind::Polygon;
            item.points = {imgPos};
            draft_ = std::move(item);
        } else {
            draft_->points.push_back(imgPos);
        }
        hoverImagePt_ = imgPos;
        requestViewportRepaint();
        event->accept();
        return;
    }

    QWidget::mousePressEvent(event);
}

void ImageCanvas::mouseMoveEvent(QMouseEvent *event) {
    if (!hasImage()) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    const QPointF position = event->position();
    const QPointF imgPos = widgetToImage(position);
    hoverImagePt_ = imgPos;

    if (draggingCrosshair_) {
        setCrosshairPosition(QPointF(std::floor(imgPos.x()), std::floor(imgPos.y())));
        updateProbe(position);
        event->accept();
        return;
    }

    if (draggingHandle_) {
        if (auto *m = document()->findMeasurementMutable(draggingId_);
            m && draggingHandleIdx_ >= 0 && draggingHandleIdx_ < m->points.size()) {
            QPointF targetPt = imgPos;
            if (m->kind == proc::MeasurementKind::Ellipse &&
                m->points.size() >= 2 &&
                (event->modifiers() & Qt::ShiftModifier)) {
                const QPointF anchor = m->points[draggingHandleIdx_ == 0 ? 1 : 0];
                const double dx = targetPt.x() - anchor.x();
                const double dy = targetPt.y() - anchor.y();
                const double side = std::max(std::abs(dx), std::abs(dy));
                targetPt = QPointF(anchor.x() + (dx >= 0.0 ? side : -side),
                                   anchor.y() + (dy >= 0.0 ? side : -side));
            }
            m->points[draggingHandleIdx_] = targetPt;
            const auto eo = edgeDetectOptions();
            const bool fastLiveLine =
                (m->kind == proc::MeasurementKind::Line) &&
                m->autoEdgeEnabled && eo.enabled &&
                (eo.mode == proc::EdgeDetectorMode::Caliper1D);
            if (fastLiveLine) {
                proc::recomputeMeasurement(*m, activeBuffer().analysisMat(), eo);
            } else if (onInteractiveMetrologyUpdated) {
                proc::recomputeMeasurement(*m, cv::Mat(), eo);
                if (!interactiveMetrologyTimer_.isValid() ||
                    interactiveMetrologyTimer_.elapsed() >= 45) {
                    interactiveMetrologyTimer_.restart();
                    onInteractiveMetrologyUpdated();
                }
            } else {
                proc::recomputeMeasurement(*m, activeBuffer().analysisMat(), eo);
                if (onMeasurementsChanged) onMeasurementsChanged();
            }
            requestViewportRepaint(false, true);
        }
        event->accept();
        return;
    }

    if (draft_.has_value()) {
        if (draft_->kind == proc::MeasurementKind::Line ||
            draft_->kind == proc::MeasurementKind::Profile ||
            draft_->kind == proc::MeasurementKind::Circle ||
            draft_->kind == proc::MeasurementKind::Ellipse ||
            draft_->kind == proc::MeasurementKind::Rectangle) {
            QPointF endPt = imgPos;
            if (draft_->kind == proc::MeasurementKind::Ellipse &&
                (event->modifiers() & Qt::ShiftModifier)) {
                const QPointF anchor = draft_->points[0];
                const double dx = endPt.x() - anchor.x();
                const double dy = endPt.y() - anchor.y();
                const double side = std::max(std::abs(dx), std::abs(dy));
                endPt = QPointF(anchor.x() + (dx >= 0.0 ? side : -side),
                                anchor.y() + (dy >= 0.0 ? side : -side));
            }
            draft_->points[1] = endPt;
            const auto eo = edgeDetectOptions();
            const bool fastLiveLine =
                (draft_->kind == proc::MeasurementKind::Line) &&
                draft_->autoEdgeEnabled && eo.enabled &&
                (eo.mode == proc::EdgeDetectorMode::Caliper1D);
            if (fastLiveLine || !onInteractiveMetrologyUpdated) {
                proc::recomputeMeasurement(*draft_, activeBuffer().analysisMat(), eo);
            } else {
                // Lightweight pure-geometry update during interactive draft drag
                proc::recomputeMeasurement(*draft_, cv::Mat(), eo);
            }
            if (draft_->kind == proc::MeasurementKind::Profile && onMeasurementsChanged) {
                onMeasurementsChanged();
            }
        } else if (draft_->kind == proc::MeasurementKind::Angle) {
            draft_->points.back() = imgPos;
            if (draft_->points.size() >= 3) {
                proc::recomputeMeasurement(*draft_, activeBuffer().analysisMat(), edgeDetectOptions());
            }
        }
        requestViewportRepaint(false, true);
        updateProbe(position);
        event->accept();
        return;
    }

    if (panning_) {
        state_.panX += position.x() - lastMouse_.x();
        state_.panY += position.y() - lastMouse_.y();
        lastMouse_ = position;
        clampPan();
        requestViewportRepaint();
        notifyStateChanged();
        event->accept();
        return;
    }
    if (windowing_) {
        const double dx = position.x() - lastMouse_.x();
        const double dy = position.y() - lastMouse_.y();
        lastMouse_ = position;
        double newW = state_.width * std::exp(dx * 0.008);
        double newC = state_.center + dy * (newW / std::max(1, height()));
        clampWindowCenterAndWidth(newC, newW);
        state_.width = newW;
        state_.center = newC;
        ++displayMappingVersion_;
        if (onDisplayMappingRequested) {
            onDisplayMappingRequested(state_);
        } else if (isHardwareAccelerated()) {
            display_ = QImage();
            displayedMappingVersion_ = 0;
        } else {
            rebuildDisplay();
        }
        requestViewportRepaint();
        notifyStateChanged();
        event->accept();
        return;
    }
    updateProbe(position);
    QWidget::mouseMoveEvent(event);
}

void ImageCanvas::mouseReleaseEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton) {
        if (draggingCrosshair_) {
            draggingCrosshair_ = false;
            updateCursorForMode();
            event->accept();
            return;
        }
        if (draggingHandle_) {
            draggingHandle_ = false;
            interactiveMetrologyTimer_.invalidate();
            updateCursorForMode();
            if (auto *m = document()->findMeasurementMutable(draggingId_)) {
                bool geometryChanged = (m->points.size() != dragStartSnapshot_.points.size());
                if (!geometryChanged) {
                    for (int i = 0; i < m->points.size(); ++i) {
                        if (std::hypot(m->points[i].x() - dragStartSnapshot_.points[i].x(),
                                       m->points[i].y() - dragStartSnapshot_.points[i].y()) > 1e-6) {
                            geometryChanged = true;
                            break;
                        }
                    }
                }
                if (geometryChanged) {
                    if (onInteractiveMetrologyUpdated) {
                        onInteractiveMetrologyUpdated();
                    } else {
                        proc::recomputeMeasurement(*m, activeBuffer().analysisMat(), edgeDetectOptions());
                    }
                    if (onMeasurementModified) {
                        onMeasurementModified(dragStartSnapshot_, *m);
                    }
                    requestViewportRepaint(false, true);
                }
            }
            event->accept();
            return;
        }
        if (draft_.has_value() &&
            (draft_->kind == proc::MeasurementKind::Line ||
             draft_->kind == proc::MeasurementKind::Profile ||
             draft_->kind == proc::MeasurementKind::Circle ||
             draft_->kind == proc::MeasurementKind::Ellipse ||
             draft_->kind == proc::MeasurementKind::Rectangle)) {
            const double d = std::hypot(draft_->points[1].x() - draft_->points[0].x(),
                                        draft_->points[1].y() - draft_->points[0].y());
            if (d >= 2.0) {
                commitDraftMeasurement();
            } else {
                draft_.reset();
                requestViewportRepaint();
            }
            event->accept();
            return;
        }
        panning_ = false;
        updateCursorForMode();
        event->accept();
        return;
    }
    if (event->button() == Qt::RightButton) {
        windowing_ = false;
        updateCursorForMode();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void ImageCanvas::mouseDoubleClickEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton && hasImage()) {
        if (toolMode_ == ToolMode::Polygon && draft_.has_value()) {
            if (draft_->points.size() >= 4) {
                const auto &a = draft_->points[draft_->points.size() - 1];
                const auto &b = draft_->points[draft_->points.size() - 2];
                if (std::hypot(a.x() - b.x(), a.y() - b.y()) < 2.0) {
                    draft_->points.pop_back();
                }
            }
            if (draft_->points.size() >= 3) {
                commitDraftMeasurement();
            } else {
                draft_.reset();
                requestViewportRepaint();
            }
            event->accept();
            return;
        }
        if (toolMode_ == ToolMode::Pan) {
            fitToWindow();
            event->accept();
            return;
        }
    }
    QWidget::mouseDoubleClickEvent(event);
}

void ImageCanvas::keyPressEvent(QKeyEvent *event) {
    if (hasImage()) {
        if (event->key() == Qt::Key_Escape) {
            if (draft_.has_value()) {
                cancelActiveDraft();
            } else if (toolMode_ != ToolMode::Pan) {
                setToolMode(ToolMode::Pan);
            }
            event->accept();
            return;
        }
        if ((event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace) &&
            selectedMeasurementId_ != 0) {
            const auto id = selectedMeasurementId_;
            if (onMeasurementDeleteRequested) {
                onMeasurementDeleteRequested(id);
            } else {
                removeMeasurementDirect(id);
            }
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            if (toolMode_ == ToolMode::Polygon && draft_.has_value() &&
                draft_->points.size() >= 3) {
                commitDraftMeasurement();
                event->accept();
                return;
            }
        }
    }
    QWidget::keyPressEvent(event);
}

void ImageCanvas::updateProbe(const QPointF &position) {
    const auto &buf = activeBuffer();
    if (!onProbe || buf.isNull()) return;
    const QPointF imagePoint = widgetToImage(position);
    const int x = static_cast<int>(std::floor(imagePoint.x()));
    const int y = static_cast<int>(std::floor(imagePoint.y()));
    if (x < 0 || y < 0 || x >= buf.width() || y >= buf.height()) {
        onProbe(QString());
        return;
    }
    double raw = 0.0;
    if (!buf.samplePixel(x, y, &raw)) {
        onProbe(QString());
        return;
    }
    int displayed = 0;
    if (!display_.isNull() && y < display_.height() && x < display_.width() && isDisplayMappingCurrent()) {
        displayed = display_.constScanLine(y)[x];
    } else if (std::isfinite(raw)) {
        const double safeW = std::max(buf.isFloatFormat() ? 1e-9 : 1.0, state_.width);
        const double low = state_.center - safeW * 0.5;
        double m = std::clamp((raw - low) / safeW, 0.0, 1.0);
        if (std::abs(state_.gamma - 1.0) > 1e-9 && m > 0.0 && m < 1.0) {
            m = std::pow(m, 1.0 / std::max(0.05, state_.gamma));
        }
        if (state_.invert) m = 1.0 - m;
        displayed = static_cast<int>(m * 255.0 + 0.5);
    } else {
        displayed = state_.invert ? 255 : 0;
    }
    const auto d = buf.native;
    const double rawVal = d ? d->value(x, y) : raw;
    const QString rawStr = std::isfinite(rawVal) ? QString::number(rawVal, 'g', 12) : QString::number(rawVal);
    if (compactProbeReadout_) {
        onProbe(QCoreApplication::translate("CtStudio", "(%1, %2) · Raw %3")
                    .arg(x)
                    .arg(y)
                    .arg(rawStr));
        return;
    }
    if (d && d->hasCalibration()) {
        const double calVal = d->calibrated(rawVal);
        const QString unitSuffix = d->unit.isEmpty() ? QString() : (QStringLiteral(" ") + d->unit);
        onProbe(QCoreApplication::translate("CtStudio", "(%1, %2) · Raw %3 · Cal %4%5 · Screen %6/255")
                    .arg(x)
                    .arg(y)
                    .arg(rawStr)
                    .arg(QString::number(calVal, 'g', 12))
                    .arg(unitSuffix)
                    .arg(displayed));
        return;
    }
    onProbe(QCoreApplication::translate("CtStudio", "(%1, %2) · Raw %3 · Screen %4/255")
                .arg(x)
                .arg(y)
                .arg(rawStr)
                .arg(displayed));
}

} // namespace ct
