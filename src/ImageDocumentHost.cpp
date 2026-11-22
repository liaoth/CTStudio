#include "ImageDocumentHost.h"

#include "Logging.h"
#include "StudioDockComponents.h"
#include "Theme.h"
#include "IconManager.h"

#include <DockAreaWidget.h>
#include <DockManager.h>
#include <DockWidget.h>

#include <QColor>
#include <QResizeEvent>
#include <QToolButton>
#include <QVBoxLayout>

namespace ct {
namespace {

constexpr int kAddButtonSize = 28;
constexpr int kAddButtonMargin = 10;

} // namespace

ImageDocumentHost::ImageDocumentHost(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("ImageDocumentHost"));

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // The inner manager is never a QMainWindow child, so its constructor does
    // not try to install itself as the main window's central widget.
    imageDockManager_ = new StudioDockManager(this);
    imageDockManager_->setObjectName(QStringLiteral("ImageDockManager"));
    imageDockManager_->setComponentsFactory(new StudioDockComponentsFactory);
    imageDockManager_->setColorSchemeMode(
        theme::isDark() ? ads::CDockManager::ColorSchemeMode::Dark
                        : ads::CDockManager::ColorSchemeMode::Light);
    layout->addWidget(imageDockManager_);

    addButton_ = new QToolButton(this);
    addButton_->setObjectName(QStringLiteral("EmptyWorkspaceAddButton"));
    addButton_->setAutoRaise(true);
    addButton_->setFocusPolicy(Qt::NoFocus);
    addButton_->setCursor(Qt::PointingHandCursor);
    addButton_->setFixedSize(kAddButtonSize, kAddButtonSize);
    addButton_->setIconSize(QSize(16, 16));
    IconManager::instance().bind(addButton_, QStringLiteral("add"), 18);
    addButton_->setToolTip(QStringLiteral("新建图像窗口"));
    addButton_->move(kAddButtonMargin, kAddButtonMargin);
    addButton_->raise();

    connect(imageDockManager_, &ads::CDockManager::dockAreasAdded, this,
            [this]() { updateEmptyState(); });
    connect(imageDockManager_, &ads::CDockManager::dockAreasRemoved, this,
            [this]() { updateEmptyState(); });
    updateEmptyState();
}

void ImageDocumentHost::updateEmptyState() {
    if (!addButton_ || !imageDockManager_) {
        return;
    }
    const bool empty = imageDockManager_->dockAreaCount() == 0;
    addButton_->setVisible(empty);
    if (empty) {
        addButton_->raise();
    }
}

void ImageDocumentHost::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    if (addButton_) {
        addButton_->move(kAddButtonMargin, kAddButtonMargin);
        addButton_->raise();
    }
}

void sanitizeDocumentHostArea(ads::CDockManager *toolManager,
                              ads::CDockWidget *hostDock) {
    if (!toolManager || !hostDock) {
        return;
    }
    auto *hostArea = hostDock->dockAreaWidget();
    if (!hostArea) {
        ct::logging::warn("ui", "恢复的工具布局缺少文档井 area");
        return;
    }
    hostArea->setAllowedAreas(ads::OuterDockAreas);
    if (hostArea->dockWidgetsCount() <= 1) {
        return;
    }
    // A corrupted or hand-edited state may have tabified a tool into the
    // document well. That would break isCentralWidgetArea() and the stretch
    // protection, so move the tool beside it.
    const auto docks = hostArea->dockWidgets();
    for (auto *dock : docks) {
        if (!dock || dock == hostDock) {
            continue;
        }
        toolManager->addDockWidget(ads::RightDockWidgetArea, dock, hostArea);
    }
    ct::logging::warn("ui", "恢复的工具布局把工具 tab 进了文档井，已移到右侧");
}

} // namespace ct
