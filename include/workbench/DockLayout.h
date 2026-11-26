#pragma once

#include "Export.h"
#include <QHash>

class QWidget;
class QObject;
namespace ads { class CDockAreaWidget; class CDockManager; }

namespace workbench {
WORKBENCH_WIDGETS_API QHash<QWidget *, int> captureSiblingSizes(
    ads::CDockAreaWidget *area);
WORKBENCH_WIDGETS_API void equalizeSplitPair(
    ads::CDockAreaWidget *target, ads::CDockAreaWidget *created,
    const QHash<QWidget *, int> &priorSizes = {});
WORKBENCH_WIDGETS_API void installEvenSplitTracking(ads::CDockManager *manager,
                                                     QObject *lifetime);
}
