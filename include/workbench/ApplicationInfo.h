#pragma once

#include "Export.h"
#include <QString>

namespace workbench {

struct WORKBENCH_CORE_API ApplicationInfo {
    QString organizationId;
    QString applicationId;
    QString displayName;
    QString version;
    QString iconName;
    QString accentColor = QStringLiteral("#8b7cf6");
    QString iconRoot;

    bool isValid() const;
};

} // namespace workbench
