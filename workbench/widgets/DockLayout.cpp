#include <workbench/DockLayout.h>
#include <DockAreaWidget.h>
#include <DockSplitter.h>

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
}
