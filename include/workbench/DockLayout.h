#pragma once

#include "Export.h"
#include <QHash>
#include <functional>

class QWidget;
class QObject;
namespace ads { class CDockAreaWidget; class CDockManager; class CDockWidget; }

namespace workbench {
WORKBENCH_WIDGETS_API QHash<QWidget *, int> captureSiblingSizes(
    ads::CDockAreaWidget *area);
WORKBENCH_WIDGETS_API void equalizeSplitPair(
    ads::CDockAreaWidget *target, ads::CDockAreaWidget *created,
    const QHash<QWidget *, int> &priorSizes = {});
WORKBENCH_WIDGETS_API void installEvenSplitTracking(ads::CDockManager *manager,
                                                     QObject *lifetime);
WORKBENCH_WIDGETS_API void installDocumentDropPolicy(
    ads::CDockManager *outer, ads::CDockManager *inner,
    ads::CDockWidget *hostDock, QObject *lifetime,
    std::function<void()> beforeDrag = {});
}
