#include <workbench/DocumentHost.h>

#include <DockAreaWidget.h>
#include <DockManager.h>
#include <DockWidget.h>

#include <QResizeEvent>
#include <QToolButton>
#include <QVBoxLayout>

namespace workbench {

DocumentHost::DocumentHost(ads::CDockManager *manager, QWidget *parent)
    : QWidget(parent), manager_(manager ? manager : new ads::CDockManager) {
    manager_->setParent(this);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(manager_);
    addButton_ = new QToolButton(this);
    addButton_->setObjectName(QStringLiteral("EmptyWorkspaceAddButton"));
    addButton_->setText(QStringLiteral("+"));
    addButton_->setAutoRaise(true);
    addButton_->setFocusPolicy(Qt::NoFocus);
    addButton_->setCursor(Qt::PointingHandCursor);
    addButton_->setFixedSize(28, 28);
    addButton_->move(10, 10);
    connect(manager_, &ads::CDockManager::dockAreasAdded, this,
            [this]() { updateEmptyState(); });
    connect(manager_, &ads::CDockManager::dockAreasRemoved, this,
            [this]() { updateEmptyState(); });
    connect(manager_, &ads::CDockManager::stateRestored, this,
            [this]() { updateEmptyState(); });
    connect(manager_, &ads::CDockContainerWidget::dockAreaViewToggled, this,
            [this](ads::CDockAreaWidget *, bool) { updateEmptyState(); });
    updateEmptyState();
}

void DocumentHost::setEmptyPlaceholderWidget(QWidget *widget) {
    if (placeholder_ == widget) return;
    if (placeholder_) {
        placeholder_->hide();
        placeholder_->setParent(nullptr);
        placeholder_->deleteLater();
        placeholder_.clear();
    }
    if (widget) {
        widget->setParent(this);
        widget->setGeometry(rect());
        placeholder_ = widget;
    }
    updateEmptyState();
}

void DocumentHost::updateEmptyState() {
    const bool empty = (manager_->dockAreaCount() == 0) || !manager_->hasOpenDockAreas();
    if (placeholder_) {
        addButton_->setVisible(false);
        placeholder_->setVisible(empty);
        if (empty) {
            placeholder_->setGeometry(rect());
            placeholder_->raise();
        }
    } else {
        addButton_->setVisible(empty);
        if (empty) addButton_->raise();
    }
}

void DocumentHost::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    addButton_->move(10, 10);
    if (placeholder_) {
        placeholder_->setGeometry(rect());
        if (!placeholder_->isHidden()) {
            placeholder_->raise();
        }
    } else {
        addButton_->raise();
    }
}

void sanitizeDocumentHostArea(ads::CDockManager *toolManager,
                              ads::CDockWidget *hostDock) {
    if (!toolManager || !hostDock) return;
    auto *hostArea = hostDock->dockAreaWidget();
    if (!hostArea) return;
    hostArea->setAllowedAreas(ads::OuterDockAreas);
    for (auto *dock : hostArea->dockWidgets()) {
        if (dock && dock != hostDock)
            toolManager->addDockWidget(ads::RightDockWidgetArea, dock, hostArea);
    }
}

} // namespace workbench
