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
#include <QTimer>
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
    void refresh(bool forcePaint = false) {
        const OutlineKey key = currentKey();
        if (hasKey_ && key == lastKey_) {
            if (forcePaint) update();
            return;
        }
        lastKey_ = key;
        hasKey_ = true;
        cachedPath_ = buildOutlinePath(key);

        QPainterPathStroker stroker;
        stroker.setWidth(3);
        stroker.setCapStyle(Qt::RoundCap);
        stroker.setJoinStyle(Qt::RoundJoin);
        QRegion border;
        for (const auto &polygon : stroker.createStroke(cachedPath_).toFillPolygons())
            border |= QRegion(polygon.toPolygon(), Qt::WindingFill);
        setMask(border);
        update();
    }
protected:
    void paintEvent(QPaintEvent *) override {
        if (!area_ || !owner_) return;
        if (!hasKey_) refresh(false);
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(owner_->accent(), 1));
        painter.setBrush(Qt::NoBrush);
        painter.drawPath(cachedPath_);
    }
private:
    struct OutlineKey {
        QSize size;
        bool hasTab = false;
        QRect tabRect;
        int joinY = 0;
        qreal panelRadius = 0.0;
        qreal tabRadius = 0.0;
        bool operator==(const OutlineKey &o) const = default;
    };

    OutlineKey currentKey() const {
        OutlineKey key;
        key.size = size();
        if (!owner_) return key;
        key.panelRadius = owner_->panelRadius();
        key.tabRadius = owner_->tabRadius();
        if (!area_) return key;
        auto *title = area_->titleBar();
        auto *tab = title && title->isVisible() ? title->tabBar()->currentTab() : nullptr;
        if (tab && tab->isVisible() && tab->dragState() == ads::DraggingInactive) {
            key.hasTab = true;
            key.tabRect = QRect(tab->mapTo(area_, QPoint(0, 0)), tab->size());
            key.joinY = title->geometry().bottom() + 1;
        }
        return key;
    }

    QPainterPath buildOutlinePath(const OutlineKey &key) const {
        QPainterPath outline;
        if (!area_) return outline;
        const int right = key.size.width() - 1;
        const int bottom = key.size.height() - 1;
        if (right <= 0 || bottom <= 0) return outline;
        const qreal outerRadius = qMin<qreal>(key.panelRadius,
                                              qMin(right, bottom) / 2.0);
        if (!key.hasTab) {
            outline.addRoundedRect(QRectF(0.5, 0.5, right - 1.0, bottom - 1.0),
                                   outerRadius, outerRadius);
            return outline;
        }
        const int join = qBound(0, key.joinY, bottom);
        const int left = qBound(0, key.tabRect.left(), right);
        const int tabRight = qBound(left, key.tabRect.right(), right);
        const int top = qBound(0, key.tabRect.top(), join);
        const qreal tabRadius = qMin<qreal>(key.tabRadius,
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
    QPointer<DockFocusFrame> owner_;
    OutlineKey lastKey_;
    bool hasKey_ = false;
    QPainterPath cachedPath_;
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
    if (area_) area_->removeEventFilter(this);
    if (frame_) {
        frame_->hide();
        delete frame_;
        frame_ = nullptr;
    }
}

void DockFocusFrame::setAccent(QColor color) {
    if (!color.isValid() || accent_ == color) return;
    accent_ = color;
    if (frame_) static_cast<FocusOutline *>(frame_.data())->refresh(true);
}

void DockFocusFrame::setRadii(qreal panelRadius, qreal tabRadius) {
    const qreal p = qMax<qreal>(0, panelRadius);
    const qreal t = qMax<qreal>(0, tabRadius);
    if (qFuzzyCompare(panelRadius_, p) && qFuzzyCompare(tabRadius_, t)) return;
    panelRadius_ = p;
    tabRadius_ = t;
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
    focusedDock_ = area->currentDockWidget();
    if (area == area_ && frame_) {
        updateFrameGeometry();
        scheduleRefresh();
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
            [this, area](int) {
                focusedDock_ = area->currentDockWidget();
                scheduleRefresh();
            });
    updateFrameGeometry();
    frame_->show();
    frame_->raise();
    scheduleRefresh();
}

void DockFocusFrame::scheduleRefresh() {
    if (refreshPending_) return;
    refreshPending_ = true;
    QTimer::singleShot(0, this, [this]() {
        refreshPending_ = false;
        // ADS may replace the area or restack content after emitting focus/currentChanged.
        if (focusedDock_ && !focusedDock_->isClosed()) {
            auto *target = focusedDock_->dockAreaWidget();
            if (target && target != area_ && belongsToWorkspace(target)) {
                focusArea(target);
                return;
            }
        }
        updateFrameGeometry();
    });
}

void DockFocusFrame::refreshFrame() {
    if (frame_) static_cast<FocusOutline *>(frame_.data())->refresh(false);
}

void DockFocusFrame::updateFrameGeometry() {
    if (area_ && frame_) {
        const QRect target = area_->rect();
        if (frame_->geometry() != target) {
            frame_->setGeometry(target);
            frame_->raise();
        }
        refreshFrame();
        frame_->show();
        frame_->raise();
    }
}

bool DockFocusFrame::eventFilter(QObject *watched, QEvent *event) {
    const auto type = event->type();
    if (watched == frame_) return false;
    if (auto *widget = qobject_cast<QWidget *>(watched)) {
        bool relevant = widget == area_ || (area_ && area_->isAncestorOf(widget));
        if (auto *dock = qobject_cast<ads::CDockWidget *>(widget)) relevant |= dock == focusedDock_;
        if (relevant && (type == QEvent::Show || type == QEvent::Hide ||
            type == QEvent::ParentChange || type == QEvent::ZOrderChange ||
            type == QEvent::Resize || type == QEvent::Move || type == QEvent::LayoutRequest))
            scheduleRefresh();
    }
    if (frame_ && (type == QEvent::Move ||
                   type == QEvent::MouseMove ||
                   type == QEvent::MouseButtonRelease)) {
        if (auto *tab = qobject_cast<ads::CDockWidgetTab *>(watched);
            tab && tab->dockAreaWidget() == area_) {
            if (type != QEvent::MouseMove ||
                tab->dragState() != ads::DraggingInactive) {
                refreshFrame();
            }
        }
    }
    if (watched == area_) {
        if (type == QEvent::Resize || type == QEvent::Show ||
            type == QEvent::ChildAdded || type == QEvent::LayoutRequest)
            updateFrameGeometry();
    } else if (type == QEvent::MouseButtonPress ||
               type == QEvent::FocusIn ||
               type == QEvent::WindowActivate) {
        if (auto *widget = qobject_cast<QWidget *>(watched)) {
            // Qt propagates WindowActivate to every child. Only the top-level
            // window may choose an area; visiting children would focus the last one.
            if (type == QEvent::WindowActivate && !widget->isWindow()) return false;
            ads::CDockAreaWidget *foundArea = nullptr;
            for (auto *w = widget; w; w = w->parentWidget()) {
                if (auto *area = qobject_cast<ads::CDockAreaWidget *>(w)) {
                    foundArea = area;
                    break;
                }
            }
            if (!foundArea && type == QEvent::WindowActivate) {
                // Main-window activation alone does not select its first child area.
                // Floating containers, however, must reattach the outline to their dock.
                if (widget->inherits("ads::CFloatingDockContainer"))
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
