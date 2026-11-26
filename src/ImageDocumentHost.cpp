#include "ImageDocumentHost.h"

#include "StudioDockComponents.h"
#include "Theme.h"
#include "IconManager.h"

#include <DockManager.h>

#include <QToolButton>

namespace ct {
ImageDocumentHost::ImageDocumentHost(QWidget *parent)
    : workbench::DocumentHost(new StudioDockManager, parent) {
    setObjectName(QStringLiteral("ImageDocumentHost"));
    auto *manager = imageDockManager();
    manager->setObjectName(QStringLiteral("ImageDockManager"));
    manager->setComponentsFactory(new StudioDockComponentsFactory);
    manager->setColorSchemeMode(
        theme::isDark() ? ads::CDockManager::ColorSchemeMode::Dark
                        : ads::CDockManager::ColorSchemeMode::Light);
    addButton()->setIconSize(QSize(16, 16));
    IconManager::instance().bind(addButton(), QStringLiteral("add"), 18);
    addButton()->setToolTip(QStringLiteral("新建图像窗口"));
}

StudioDockManager *ImageDocumentHost::imageDockManager() const {
    return static_cast<StudioDockManager *>(dockManager());
}

void sanitizeDocumentHostArea(ads::CDockManager *toolManager,
                              ads::CDockWidget *hostDock) {
    workbench::sanitizeDocumentHostArea(toolManager, hostDock);
}

} // namespace ct
