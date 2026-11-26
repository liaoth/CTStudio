#include <workbench/DockLayout.h>
#include <DockAreaWidget.h>
#include <DockManager.h>
#include <DockSplitter.h>
#include <DockWidget.h>
#include <QCursor>
#include <QPointer>
#include <QTimer>
#include <algorithm>
#include <memory>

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
        if (i != first && i != second && priorSizes.contains(splitter->widget(i))) {
            sizes[i] = priorSizes.value(splitter->widget(i));
            available -= sizes[i];
        }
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
    auto previous = std::make_shared<QList<AreaState>>();
    auto dockAreas = std::make_shared<QHash<ads::CDockWidget *,
                                            QPointer<ads::CDockAreaWidget>>>();
    QObject::connect(manager, &ads::CDockManager::dockWidgetAdded, lifetime,
        [manager = QPointer(manager), lifetime, previous, dockAreas](ads::CDockWidget *dock) {
            if (!manager || !dock) return;
            const auto before = *previous;
            const QPointer<ads::CDockAreaWidget> oldArea = dockAreas->value(dock);
            const QPoint cursor = QCursor::pos();
            QTimer::singleShot(0, lifetime,
                [manager, dock = QPointer(dock), previous, dockAreas,
                 before, oldArea, cursor]() {
                    if (!manager) return;
                    auto *created = dock ? dock->dockAreaWidget() : nullptr;
                    const bool known = std::any_of(before.cbegin(), before.cend(),
                        [created](const AreaState &state) {
                            return state.area == created;
                        });
                    if (created && !known && !manager->isRestoringState() &&
                        created->dockContainer() == manager) {
                        const AreaState *target = nullptr;
                        for (const auto &state : before)
                            if (state.area == oldArea &&
                                state.area->parentSplitter() == created->parentSplitter()) {
                                target = &state;
                                break;
                            }
                        for (const auto &state : before) {
                            if (!target && state.area && state.globalRect.contains(cursor) &&
                                state.area->parentSplitter() == created->parentSplitter()) {
                                target = &state;
                                break;
                            }
                        }
                        if (target)
                            equalizeSplitPair(target->area, created, target->siblings);
                    }
                    previous->clear();
                    dockAreas->clear();
                    for (auto *area : manager->openedDockAreas()) {
                        if (area && area->dockContainer() == manager &&
                            !area->isAutoHide() && area->isVisible()) {
                            previous->append({area,
                                QRect(area->mapToGlobal(QPoint()), area->size()),
                                captureSiblingSizes(area)});
                            for (auto *item : area->dockWidgets())
                                dockAreas->insert(item, area);
                        }
                    }
                });
        });
}
}
