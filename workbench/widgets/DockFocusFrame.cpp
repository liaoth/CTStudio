#include <workbench/DockFocusFrame.h>

#include <DockAreaWidget.h>
#include <DockAreaTitleBar.h>
#include <DockAreaTabBar.h>
#include <DockWidgetTab.h>
#include <DockManager.h>
#include <DockWidget.h>

#include <QApplication>
#include <QEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPainterPathStroker>
#include <QRegion>
#include <QWidget>

namespace workbench {
namespace {

class FocusOutline final : public QWidget {
public:
    explicit FocusOutline(ads::CDockAreaWidget *parent, DockFocusFrame *owner)
        : QWidget(parent), area_(parent), owner_(owner) {
        setObjectName(QStringLiteral("DockFocusOutline"));
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
        setAttribute(Qt::WA_TranslucentBackground);
        setFocusPolicy(Qt::NoFocus);
    }
    void refresh() {
        QPainterPathStroker stroker;
        stroker.setWidth(3);
        stroker.setCapStyle(Qt::RoundCap);
        stroker.setJoinStyle(Qt::RoundJoin);
        QRegion border;
        for (const auto &polygon : stroker.createStroke(outlinePath()).toFillPolygons())
            border |= QRegion(polygon.toPolygon(), Qt::WindingFill);
        setMask(border);
        update();
    }
protected:
    void paintEvent(QPaintEvent *) override {
        if (!area_) return;
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(owner_->accent(), 1));
        painter.setBrush(Qt::NoBrush);
        painter.drawPath(outlinePath());
    }
private:
    QPainterPath outlinePath() const {
        QPainterPath outline;
        if (!area_) return outline;
        const int right = width() - 1;
        const int bottom = height() - 1;
        if (right <= 0 || bottom <= 0) return outline;
        const qreal outerRadius = qMin<qreal>(owner_->panelRadius(),
                                              qMin(right, bottom) / 2.0);
        auto *title = area_->titleBar();
        auto *tab = title && title->isVisible() ? title->tabBar()->currentTab() : nullptr;
        if (!tab || !tab->isVisible() ||
            tab->dragState() != ads::DraggingInactive) {
            outline.addRoundedRect(QRectF(0.5, 0.5, right - 1.0, bottom - 1.0),
                                   outerRadius, outerRadius);
            return outline;
        }
        const QRect selected(tab->mapTo(area_, QPoint(0, 0)), tab->size());
        const int join = qBound(0, title->geometry().bottom() + 1, bottom);
        const int left = qBound(0, selected.left(), right);
        const int tabRight = qBound(left, selected.right(), right);
        const int top = qBound(0, selected.top(), join);
        const qreal tabRadius = qMin<qreal>(owner_->tabRadius(),
                                            qMin(tabRight - left, join - top) / 2.0);
        const qreal leftShoulder = qMin<qreal>(outerRadius, left / 2.0);
        const qreal rightShoulder = qMin<qreal>(outerRadius, (right - tabRight) / 2.0);
        outline.moveTo(0, join + leftShoulder);
        outline.quadTo(0, join, leftShoulder, join);
        outline.lineTo(left, join);
        outline.lineTo(left, top + tabRadius);
        outline.quadTo(left, top, left + tabRadius, top);
        outline.lineTo(tabRight - tabRadius, top);
        outline.quadTo(tabRight, top, tabRight, top + tabRadius);
        outline.lineTo(tabRight, join);
        outline.lineTo(right - rightShoulder, join);
        outline.quadTo(right, join, right, join + rightShoulder);
        outline.lineTo(right, bottom - outerRadius);
        outline.quadTo(right, bottom, right - outerRadius, bottom);
        outline.lineTo(outerRadius, bottom);
        outline.quadTo(0, bottom, 0, bottom - outerRadius);
        outline.lineTo(0, join + leftShoulder);
        return outline;
    }
    QPointer<ads::CDockAreaWidget> area_;
    DockFocusFrame *owner_ = nullptr;
};

} // namespace

DockFocusFrame::DockFocusFrame(ads::CDockManager *outer,
                               ads::CDockManager *inner, QObject *parent)
    : QObject(parent), outer_(outer), inner_(inner) {
    if (qApp) qApp->installEventFilter(this);
    for (auto *manager : {outer, inner}) {
        if (!manager) continue;
        connect(manager, &ads::CDockManager::focusedDockWidgetChanged, this,
                [this](ads::CDockWidget *, ads::CDockWidget *now) {
            if (now) focusArea(now->dockAreaWidget());
        });
    }
}

DockFocusFrame::~DockFocusFrame() {
    if (qApp) qApp->removeEventFilter(this);
}

void DockFocusFrame::setAccent(QColor color) {
    if (!color.isValid() || accent_ == color) return;
    accent_ = color;
    refreshFrame();
}

void DockFocusFrame::setRadii(qreal panelRadius, qreal tabRadius) {
    panelRadius_ = qMax<qreal>(0, panelRadius);
    tabRadius_ = qMax<qreal>(0, tabRadius);
    refreshFrame();
}

ads::CDockAreaWidget *DockFocusFrame::activeArea() const { return area_; }

void DockFocusFrame::setIgnoredArea(ads::CDockAreaWidget *area) {
    ignoredArea_ = area;
}

bool DockFocusFrame::belongsToWorkspace(ads::CDockAreaWidget *area) const {
    return area && area != ignoredArea_ &&
           (area->dockManager() == outer_ || area->dockManager() == inner_);
}

void DockFocusFrame::focusArea(ads::CDockAreaWidget *area) {
    if (!belongsToWorkspace(area)) return;
    if (area == area_) {
        refreshFrame();
        return;
    }
    if (frame_) {
        frame_->hide();
        frame_->deleteLater();
        frame_ = nullptr;
    }
    if (area_) area_->removeEventFilter(this);
    area_ = area;
    frame_ = new FocusOutline(area, this);
    area->installEventFilter(this);
    connect(area, &ads::CDockAreaWidget::currentChanged, frame_,
            [this](int) { refreshFrame(); });
    updateFrameGeometry();
    frame_->show();
    frame_->raise();
}

void DockFocusFrame::refreshFrame() {
    if (frame_) static_cast<FocusOutline *>(frame_.data())->refresh();
}

void DockFocusFrame::updateFrameGeometry() {
    if (area_ && frame_) {
        frame_->setGeometry(area_->rect());
        refreshFrame();
        frame_->raise();
    }
}

bool DockFocusFrame::eventFilter(QObject *watched, QEvent *event) {
    if (frame_ && (event->type() == QEvent::Move ||
                   event->type() == QEvent::MouseMove ||
                   event->type() == QEvent::MouseButtonRelease)) {
        if (auto *tab = qobject_cast<ads::CDockWidgetTab *>(watched);
            tab && tab->dockAreaWidget() == area_) {
            refreshFrame();
        }
    }
    if (watched == area_) {
        if (event->type() == QEvent::Resize || event->type() == QEvent::Show ||
            event->type() == QEvent::ChildAdded || event->type() == QEvent::LayoutRequest)
            updateFrameGeometry();
    } else if (event->type() == QEvent::MouseButtonPress ||
               event->type() == QEvent::FocusIn ||
               event->type() == QEvent::WindowActivate) {
        if (auto *widget = qobject_cast<QWidget *>(watched)) {
            ads::CDockAreaWidget *foundArea = nullptr;
            for (auto *w = widget; w; w = w->parentWidget()) {
                if (auto *area = qobject_cast<ads::CDockAreaWidget *>(w)) {
                    foundArea = area;
                    break;
                }
            }
            if (!foundArea && event->type() == QEvent::WindowActivate) {
                foundArea = widget->findChild<ads::CDockAreaWidget *>();
            }
            if (foundArea && belongsToWorkspace(foundArea)) {
                focusArea(foundArea);
                if (onAreaFocused) onAreaFocused(foundArea);
            }
        }
    }
    return QObject::eventFilter(watched, event);
}

} // namespace workbench
