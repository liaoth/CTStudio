#pragma once

#include "Export.h"
#include <QHash>

class QWidget;
namespace ads { class CDockAreaWidget; }

namespace workbench {
WORKBENCH_WIDGETS_API QHash<QWidget *, int> captureSiblingSizes(
    ads::CDockAreaWidget *area);
WORKBENCH_WIDGETS_API void equalizeSplitPair(
    ads::CDockAreaWidget *target, ads::CDockAreaWidget *created,
    const QHash<QWidget *, int> &priorSizes = {});
}
