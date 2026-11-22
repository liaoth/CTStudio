#include "ImageDropPolicy.h"

#include <DockAreaWidget.h>
#include <DockContainerWidget.h>
#include <DockManager.h>
#include <DockWidget.h>
#include <DockWidgetTab.h>
#include <FloatingDockContainer.h>

#include <QApplication>
#include <QCoreApplication>
#include <QDateTime>
#include <QEvent>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QTimer>
#include <QWidget>

#include <utility>

namespace ct {
namespace {

constexpr int kEndGraceMs = 400;
constexpr int kWatchdogMs = 80;

} // namespace

ImageDropPolicy::ImageDropPolicy(ads::CDockManager *imageManager,
                                 ToolRegionPredicate isToolRegion,
                                 DockPredicate isImageDock, QObject *parent)
    : QObject(parent),
      manager_(imageManager),
      isToolRegion_(std::move(isToolRegion)),
      isImageDock_(std::move(isImageDock)) {
    watchdog_ = new QTimer(this);
    watchdog_->setInterval(kWatchdogMs);
    connect(watchdog_, &QTimer::timeout, this, &ImageDropPolicy::onWatchdog);

    qApp->installEventFilter(this);
}

ImageDropPolicy::~ImageDropPolicy() {
    if (qApp) {
        qApp->removeEventFilter(this);
    }
}

void ImageDropPolicy::endImageDragSession() { endSession(); }

ads::CDockAreaWidget *ImageDropPolicy::draggedSourceArea(
    QObject *source) const {
    if (auto *dock = qobject_cast<ads::CDockWidget *>(source)) {
        return dock->dockAreaWidget();
    }
    if (auto *area = qobject_cast<ads::CDockAreaWidget *>(source)) {
        return area;
    }
    return nullptr;
}

ads::CDockWidgetTab *ImageDropPolicy::draggedImageTab() const {
    if (!manager_ || !isImageDock_) {
        return nullptr;
    }
    for (auto *dock : manager_->dockWidgetsMap()) {
        if (!dock || !isImageDock_(dock)) {
            continue;
        }
        auto *tab = dock->tabWidget();
        if (tab && tab->dragState() == ads::DraggingFloatingWidget) {
            return tab;
        }
    }
    return nullptr;
}

bool ImageDropPolicy::hasVisiblePreview() const {
    if (!manager_) {
        return false;
    }
    // CFloatingDragPreview is a top-level Qt::Tool window with the manager as
    // its QObject parent. It is created for both tab drags and dock-area title
    // bar drags. The image manager only contains images, so any preview here
    // belongs to an image drag.
    const auto children =
        manager_->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly);
    for (auto *child : children) {
        if (!child || !child->isVisible()) {
            continue;
        }
        if (QString::fromLatin1(child->metaObject()->className())
                .contains(QStringLiteral("CFloatingDragPreview"))) {
            return true;
        }
    }
    return false;
}

bool ImageDropPolicy::liveImageDrag() const {
    if (draggedImageTab()) {
        return true;
    }
    if (hasVisiblePreview()) {
        return true;
    }
    if (!manager_) {
        return false;
    }
    for (auto *floating : manager_->floatingWidgets()) {
        if (!floating || !floating->isDraggingActive()) {
            continue;
        }
        for (auto *dock : floating->dockWidgets()) {
            if (isImageDock_ && isImageDock_(dock)) {
                return true;
            }
        }
    }
    return false;
}

void ImageDropPolicy::activateSession(QObject *source) {
    if (sessionActive_) {
        return;
    }
    if (beforeImageDrag_) beforeImageDrag_();
    if (source) {
        sourceArea_ = draggedSourceArea(source);
    } else {
        // Area title-bar drags have no public source accessor; the area under
        // the initial press is the area being dragged.
        sourceArea_ = pressedArea_;
    }
    sourceAreaSingleTab_ =
        sourceArea_ && sourceArea_->openDockWidgetsCount() == 1;
    sessionActive_ = true;
    endDeadlineMs_ = 0;
    startWatchdog();
}

void ImageDropPolicy::endSession() {
    if (!sessionActive_) {
        return;
    }
    sessionActive_ = false;
    endDeadlineMs_ = 0;
    if (watchdog_) {
        watchdog_->stop();
    }
    sourceArea_.clear();
    pressedArea_.clear();
    sourceAreaSingleTab_ = false;
}

void ImageDropPolicy::startWatchdog() {
    if (watchdog_ && !watchdog_->isActive()) {
        watchdog_->start();
    }
}

void ImageDropPolicy::scheduleEnd() {
    endDeadlineMs_ = QDateTime::currentMSecsSinceEpoch() + kEndGraceMs;
    startWatchdog();
}

void ImageDropPolicy::onWatchdog() {
    if (!sessionActive_) {
        if (watchdog_) {
            watchdog_->stop();
        }
        return;
    }
    if (liveImageDrag()) {
        return;
    }
    if (QGuiApplication::mouseButtons() != Qt::NoButton) {
        return;
    }
    if (endDeadlineMs_ == 0) {
        scheduleEnd();
        return;
    }
    if (QDateTime::currentMSecsSinceEpoch() >= endDeadlineMs_) {
        endSession();
    }
}

ads::CDockAreaWidget *ImageDropPolicy::areaAt(const QPoint &globalPos) const {
    if (!manager_) {
        return nullptr;
    }
    for (auto *container : manager_->dockContainers()) {
        if (!container || !container->isVisible()) {
            continue;
        }
        if (auto *area = container->dockAreaAt(globalPos)) {
            return area;
        }
    }
    return nullptr;
}

bool ImageDropPolicy::cancelPreview() {
    if (!manager_) {
        return false;
    }
    bool cancelled = false;
    const auto children =
        manager_->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly);
    for (auto *child : children) {
        if (!child || !child->isVisible() ||
            !QString::fromLatin1(child->metaObject()->className())
                 .contains(QStringLiteral("CFloatingDragPreview"))) {
            continue;
        }
        // The preview installs an application event filter that turns Escape
        // into cancelDragging(), which emits draggingCanceled. Both the tab and
        // the area title bar use that signal to reset their private drag state.
        QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QCoreApplication::sendEvent(child, &escape);
        cancelled = true;
    }
    return cancelled;
}

void ImageDropPolicy::beginImageDragForTests(ads::CDockWidget *dock) {
    if (dock && isImageDock_ && isImageDock_(dock)) {
        activateSession(dock);
    }
}

bool ImageDropPolicy::handleRelease(const QPoint &globalPos) {
    if (!sessionActive_) {
        if (!liveImageDrag()) {
            return false;
        }
        if (auto *tab = draggedImageTab()) {
            activateSession(tab->dockWidget());
        } else {
            activateSession(nullptr);
        }
    }

    // Check the image manager first. A floating image window may overlap a tool
    // panel geometrically; ADS's dockAreaAt() ignores Z order, so the image
    // container must win whenever the cursor is physically over it.
    auto *targetArea = areaAt(globalPos);
    const bool selfBlocked = targetArea && sourceArea_ &&
                             targetArea == sourceArea_ &&
                             sourceAreaSingleTab_;
    if (targetArea && !selfBlocked) {
        scheduleEnd();
        return false;
    }

    if (isToolRegion_ && isToolRegion_(globalPos)) {
        if (cancelPreview()) {
            scheduleEnd();
            return true;
        }
        // A floating image window has no drag preview; its native move is left
        // untouched (the window simply stays floating over the tool panel).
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

bool ImageDropPolicy::eventFilter(QObject *watched, QEvent *event) {
    if (!event) {
        return QObject::eventFilter(watched, event);
    }

    if (event->type() == QEvent::MouseButtonPress) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::LeftButton) {
            pressedArea_ = areaAt(mouse->globalPosition().toPoint());
        }
    }

    if (event->type() == QEvent::MouseMove) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (!sessionActive_ && (mouse->buttons() & Qt::LeftButton) &&
            liveImageDrag()) {
            if (auto *tab = draggedImageTab()) {
                activateSession(tab->dockWidget());
            } else {
                activateSession(nullptr);
            }
        }
    }

    if (event->type() == QEvent::MouseButtonRelease) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::LeftButton) {
            if (handleRelease(mouse->globalPosition().toPoint())) {
                return true;
            }
            scheduleEnd();
        }
    } else if (event->type() == QEvent::KeyPress) {
        auto *key = static_cast<QKeyEvent *>(event);
        if (key->key() == Qt::Key_Escape && sessionActive_) {
            scheduleEnd();
        }
    }

    return QObject::eventFilter(watched, event);
}

} // namespace ct
