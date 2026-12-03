#include <workbench/DockLayout.h>
#include <DockAreaTitleBar.h>
#include <DockAreaWidget.h>
#include <DockContainerWidget.h>
#include <DockManager.h>
#include <DockSplitter.h>
#include <DockWidget.h>
#include <DockWidgetTab.h>
#include <FloatingDockContainer.h>
#include <QApplication>
#include <QCoreApplication>
#include <QCursor>
#include <QDateTime>
#include <QEvent>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPointer>
#include <QTimer>
#include <algorithm>
#include <memory>
#include <utility>

namespace workbench {
QHash<QWidget *, int> captureSiblingSizes(ads::CDockAreaWidget *area) {
    QHash<QWidget *, int> result;
    auto *splitter = area ? area->parentSplitter() : nullptr;
    if (!splitter) return result;
    const auto sizes = splitter->sizes();
    for (int i = 0; i < splitter->count() && i < sizes.size(); ++i)
        result.insert(splitter->widget(i), sizes.at(i));
    return result;
}

void equalizeSplitPair(ads::CDockAreaWidget *target,
                       ads::CDockAreaWidget *created,
                       const QHash<QWidget *, int> &priorSizes) {
    if (!target || !created || target == created ||
        target->dockContainer() != created->dockContainer()) return;
    auto *splitter = created->parentSplitter();
    if (!splitter || splitter != target->parentSplitter()) return;
    const int first = splitter->indexOf(target);
    const int second = splitter->indexOf(created);
    auto sizes = splitter->sizes();
    if (first < 0 || second < 0 || first >= sizes.size() ||
        second >= sizes.size()) return;
    int available = 0;
    for (int size : sizes) available += size;
    for (int i = 0; i < sizes.size(); ++i) {
        if (i == first || i == second) continue;
        if (priorSizes.contains(splitter->widget(i))) {
            sizes[i] = priorSizes.value(splitter->widget(i));
        }
        available -= sizes[i];
    }
    if (available <= 0) return;
    sizes[first] = available / 2;
    sizes[second] = available - sizes[first];
    splitter->setSizes(sizes);
}

void installEvenSplitTracking(ads::CDockManager *manager, QObject *lifetime) {
    if (!manager || !lifetime) return;
    struct AreaState {
        QPointer<ads::CDockAreaWidget> area;
        QRect globalRect;
        QHash<QWidget *, int> siblings;
    };
    QObject::connect(manager, &ads::CDockManager::dockAreaCreated, lifetime,
        [manager = QPointer(manager), lifetime](ads::CDockAreaWidget *created) {
            if (!manager || !created || manager->isRestoringState()) return;
            QList<AreaState> existing;
            QPointer<ads::CDockAreaWidget> cursorTarget;
            QPointer<ads::CDockAreaWidget> activeTarget;
            const QPoint cursor = QCursor::pos();
            auto *focused = manager->focusedDockWidget();
            auto *focusedArea = focused ? focused->dockAreaWidget() : nullptr;
            for (auto *area : manager->openedDockAreas()) {
                if (area && area != created && area->dockContainer() == manager &&
                    !area->isAutoHide() && area->isVisible()) {
                    const QRect rect(area->mapToGlobal(QPoint()), area->size());
                    existing.append({area, rect, captureSiblingSizes(area)});
                    if (rect.contains(cursor)) cursorTarget = area;
                    if (area == focusedArea) activeTarget = area;
                }
            }
            QTimer::singleShot(0, lifetime,
                [manager, created = QPointer(created), existing,
                 preferred = cursorTarget ? cursorTarget : activeTarget]() {
                    if (!manager || !created ||
                        created->dockContainer() != manager ||
                        manager->isRestoringState()) {
                        return;
                    }
                    auto *splitter = created->parentSplitter();
                    if (!splitter || splitter->count() < 2) return;

                    const QRect placed(created->mapToGlobal(QPoint()),
                                       created->size());
                    const AreaState *best = nullptr;
                    int bestOverlap = -1;
                    for (const auto &candidate : existing) {
                        if (!candidate.area ||
                            candidate.area->parentSplitter() != splitter) {
                            continue;
                        }
                        if (candidate.area == preferred) {
                            best = &candidate;
                            break;
                        }
                        const QRect overlap = candidate.globalRect.intersected(placed);
                        const int areaSize = overlap.width() * overlap.height();
                        if (areaSize > bestOverlap) {
                            best = &candidate;
                            bestOverlap = areaSize;
                        }
                    }
                    if (best) {
                        equalizeSplitPair(best->area, created, best->siblings);
                    } else if (splitter->count() == 2) {
                        auto sizes = splitter->sizes();
                        const int total = sizes.value(0) + sizes.value(1);
                        if (total > 0) {
                            sizes[0] = total / 2;
                            sizes[1] = total - sizes[0];
                            splitter->setSizes(sizes);
                        }
                    }
                });
        });
}

namespace {

constexpr int kDropEndGraceMs = 400;
constexpr int kDropWatchdogMs = 80;

class DocumentDropGuard final : public QObject {
public:
    DocumentDropGuard(ads::CDockManager *outer, ads::CDockManager *inner,
                      ads::CDockWidget *hostDock, QObject *parent,
                      std::function<void()> beforeDrag)
        : QObject(parent),
          outer_(outer),
          inner_(inner),
          hostDock_(hostDock),
          beforeDrag_(std::move(beforeDrag)) {
        watchdog_ = new QTimer(this);
        watchdog_->setInterval(kDropWatchdogMs);
        connect(watchdog_, &QTimer::timeout, this,
                &DocumentDropGuard::onWatchdog);
        if (qApp) qApp->installEventFilter(this);
    }

    ~DocumentDropGuard() override {
        if (qApp) qApp->removeEventFilter(this);
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (!event) return QObject::eventFilter(watched, event);

        if (event->type() == QEvent::MouseButtonPress) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() == Qt::LeftButton) {
                pressMayStartDockDrag_ = isDockDragOrigin(watched);
                pressedArea_ = pressMayStartDockDrag_
                                   ? areaAt(mouse->globalPosition().toPoint())
                                   : nullptr;
            }
        } else if (event->type() == QEvent::MouseMove) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            if (!sessionActive_ && pressMayStartDockDrag_ &&
                (mouse->buttons() & Qt::LeftButton) && liveDrag()) {
                if (auto *tab = draggedDocumentTab()) {
                    activateSession(tab->dockWidget());
                } else {
                    activateSession(nullptr);
                }
            }
        } else if (event->type() == QEvent::MouseButtonRelease) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() == Qt::LeftButton) {
                pressMayStartDockDrag_ = false;
                if (handleRelease(mouse->globalPosition().toPoint())) {
                    return true;
                }
                if (sessionActive_) {
                    scheduleEnd();
                }
            }
        } else if (event->type() == QEvent::KeyPress) {
            auto *key = static_cast<QKeyEvent *>(event);
            if (key->key() == Qt::Key_Escape && sessionActive_) {
                scheduleEnd();
            }
        }
        return QObject::eventFilter(watched, event);
    }

private:
    static bool isDockDragOrigin(QObject *watched) {
        auto *w = qobject_cast<QWidget *>(watched);
        if (!w) return false;
        if (qobject_cast<ads::CFloatingDockContainer *>(w)) return true;
        for (auto *cur = w; cur; cur = cur->parentWidget()) {
            if (qobject_cast<ads::CDockWidgetTab *>(cur) ||
                qobject_cast<ads::CDockAreaTitleBar *>(cur)) {
                return true;
            }
        }
        return false;
    }

    bool isToolRegion(const QPoint &globalPos) const {
        if (!outer_) return false;
        auto *hostArea = hostDock_ ? hostDock_->dockAreaWidget() : nullptr;
        // Check floating containers first (higher Z-order above main window)
        for (auto *container : outer_->dockContainers()) {
            if (!container || !container->isVisible() || container == outer_) continue;
            if (container->dockAreaAt(globalPos)) return true;
        }
        if (auto *area = outer_->dockAreaAt(globalPos)) {
            if (area != hostArea) return true;
        }
        return false;
    }

    ads::CDockAreaWidget *areaAt(const QPoint &globalPos) const {
        if (!inner_) return nullptr;
        // Check top-level window under cursor first for accurate floating Z-order
        if (auto *top = QApplication::topLevelAt(globalPos)) {
            if (auto *floating = qobject_cast<ads::CFloatingDockContainer *>(top)) {
                if (floating->dockContainer() &&
                    floating->dockContainer()->dockManager() == inner_) {
                    if (auto *area = floating->dockContainer()->dockAreaAt(globalPos)) {
                        return area;
                    }
                }
            }
        }
        for (auto *container : inner_->dockContainers()) {
            if (!container || !container->isVisible() || container == inner_) continue;
            if (auto *area = container->dockAreaAt(globalPos)) return area;
        }
        if (inner_->isVisible()) {
            if (auto *area = inner_->dockAreaAt(globalPos)) return area;
        }
        return nullptr;
    }

    ads::CDockWidgetTab *draggedDocumentTab() const {
        if (!inner_) return nullptr;
        for (auto *dock : inner_->dockWidgetsMap()) {
            if (!dock) continue;
            auto *tab = dock->tabWidget();
            if (tab && tab->dragState() == ads::DraggingFloatingWidget) {
                return tab;
            }
        }
        return nullptr;
    }

    bool hasVisiblePreview() const {
        if (!inner_) return false;
        const auto children =
            inner_->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly);
        for (auto *child : children) {
            if (!child || !child->isVisible()) continue;
            if (QString::fromLatin1(child->metaObject()->className())
                    .contains(QStringLiteral("CFloatingDragPreview"))) {
                return true;
            }
        }
        return false;
    }

    bool liveDrag() const {
        if (draggedDocumentTab() || hasVisiblePreview()) return true;
        if (!inner_) return false;
        for (auto *floating : inner_->floatingWidgets()) {
            if (floating && floating->isDraggingActive()) return true;
        }
        return false;
    }

    void activateSession(ads::CDockWidget *sourceDock) {
        if (sessionActive_) return;
        if (beforeDrag_) beforeDrag_();
        sourceArea_ = sourceDock ? sourceDock->dockAreaWidget() : pressedArea_.data();
        sourceSingleTab_ =
            sourceArea_ && sourceArea_->openDockWidgetsCount() == 1;
        sessionActive_ = true;
        endDeadlineMs_ = 0;
        if (watchdog_ && !watchdog_->isActive()) watchdog_->start();
    }

    void scheduleEnd() {
        endDeadlineMs_ = QDateTime::currentMSecsSinceEpoch() + kDropEndGraceMs;
        if (watchdog_ && !watchdog_->isActive()) watchdog_->start();
    }

    void endSession() {
        sessionActive_ = false;
        endDeadlineMs_ = 0;
        if (watchdog_) watchdog_->stop();
        sourceArea_.clear();
        pressedArea_.clear();
        sourceSingleTab_ = false;
    }

    void onWatchdog() {
        if (!sessionActive_) {
            if (watchdog_) watchdog_->stop();
            return;
        }
        if (liveDrag()) return;
        if (QGuiApplication::mouseButtons() != Qt::NoButton) return;
        if (endDeadlineMs_ == 0) {
            scheduleEnd();
            return;
        }
        if (QDateTime::currentMSecsSinceEpoch() >= endDeadlineMs_) {
            endSession();
        }
    }

    bool cancelPreview() {
        if (!inner_) return false;
        bool cancelled = false;
        const auto children =
            inner_->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly);
        for (auto *child : children) {
            if (!child || !child->isVisible() ||
                !QString::fromLatin1(child->metaObject()->className())
                     .contains(QStringLiteral("CFloatingDragPreview"))) {
                continue;
            }
            QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
            QCoreApplication::sendEvent(child, &escape);
            cancelled = true;
        }
        return cancelled;
    }

    bool handleRelease(const QPoint &globalPos) {
        if (!sessionActive_) {
            if (!liveDrag()) return false;
            if (auto *tab = draggedDocumentTab()) {
                activateSession(tab->dockWidget());
            } else {
                activateSession(nullptr);
            }
        }
        auto *targetArea = areaAt(globalPos);
        const bool selfBlocked = targetArea && sourceArea_ &&
                                 targetArea == sourceArea_ && sourceSingleTab_;
        if (targetArea && !selfBlocked) {
            scheduleEnd();
            return false;
        }
        if (isToolRegion(globalPos)) {
            if (cancelPreview()) {
                scheduleEnd();
                return true;
            }
            scheduleEnd();
            return false;
        }
        if (selfBlocked && cancelPreview()) {
            scheduleEnd();
            return true;
        }
        scheduleEnd();
        return false;
    }

    QPointer<ads::CDockManager> outer_;
    QPointer<ads::CDockManager> inner_;
    QPointer<ads::CDockWidget> hostDock_;
    std::function<void()> beforeDrag_;
    QPointer<ads::CDockAreaWidget> pressedArea_;
    QPointer<ads::CDockAreaWidget> sourceArea_;
    bool sourceSingleTab_ = false;
    bool pressMayStartDockDrag_ = false;
    bool sessionActive_ = false;
    qint64 endDeadlineMs_ = 0;
    QTimer *watchdog_ = nullptr;
};

} // namespace

void installDocumentDropPolicy(ads::CDockManager *outer, ads::CDockManager *inner,
                               ads::CDockWidget *hostDock, QObject *lifetime,
                               std::function<void()> beforeDrag) {
    if (!outer || !inner || !hostDock || !lifetime) return;
    new DocumentDropGuard(outer, inner, hostDock, lifetime,
                          std::move(beforeDrag));
}
}
