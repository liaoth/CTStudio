#include "ImageWorkspaceManager.h"

#include "Logging.h"
#include "StudioDockComponents.h"
#include "TestImages.h"

#include <DockAreaWidget.h>
#include <DockAreaTitleBar.h>
#include <DockAreaTabBar.h>
#include <DockManager.h>
#include <DockSplitter.h>
#include <DockWidget.h>
#include <FloatingDockContainer.h>

#include <QClipboard>
#include <QCursor>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QSaveFile>
#include <QScreen>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <QVector>
#include <QWidget>

#include <algorithm>
#include <utility>

namespace ct {
namespace {

QString newWindowId() {
    return QStringLiteral("image-") +
           QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QString defaultLayoutDirectory() {
    QString base =
        QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (base.isEmpty()) {
        base = QDir::homePath() + QStringLiteral("/.ctstudio");
    }
    return base;
}

QHash<QWidget *, int> siblingSizes(ads::CDockAreaWidget *area) {
    QHash<QWidget *, int> result;
    auto *splitter = area ? area->parentSplitter() : nullptr;
    if (!splitter) return result;
    const auto sizes = splitter->sizes();
    for (int i = 0; i < splitter->count() && i < sizes.size(); ++i)
        result.insert(splitter->widget(i), sizes.at(i));
    return result;
}

} // namespace

ImageWorkspaceManager::ImageWorkspaceManager(ads::CDockManager *dockManager,
                                             QObject *parent)
    : QObject(parent), dockManager_(dockManager) {
    Q_ASSERT(dockManager_);
    defaultLayoutPath_ =
        QDir(defaultLayoutDirectory()).filePath(QStringLiteral("workspace.json"));
    if (dockManager_) {
        focusConnection_ = QObject::connect(
            dockManager_, &ads::CDockManager::focusedDockWidgetChanged, this,
            [this](ads::CDockWidget *, ads::CDockWidget *now) {
                if (!now) {
                    return;
                }
                const QString id = now->objectName();
                if (entries_.contains(id)) {
                    setActive(id);
                }
            });
        QObject::connect(dockManager_, &ads::CDockManager::dockWidgetAdded,
                         this, [this](ads::CDockWidget *) {
                             schedulePinnedReorder();
                         });
        QObject::connect(dockManager_, &ads::CDockManager::dockAreaCreated,
                         this, [this](ads::CDockAreaWidget *created) {
            QObject::connect(created->titleBar()->tabBar(),
                             &ads::CDockAreaTabBar::tabMoved, this,
                             [this, area = QPointer(created)](int, int) {
                if (!area || reorderingPins_) return;
                syncPinnedOrderFromTabs(area);
                schedulePinnedReorder();
            });
            if (dockManager_->isRestoringState() || splittingByCommand_) return;
            struct ExistingArea {
                QPointer<ads::CDockAreaWidget> area;
                QRect rect;
                QHash<QWidget *, int> siblings;
            };
            QList<ExistingArea> existing;
            QPointer<ads::CDockAreaWidget> cursorTarget;
            QPointer<ads::CDockAreaWidget> activeTarget;
            auto *active = activeDock();
            for (auto *area : dockManager_->openedDockAreas()) {
                if (area && area != created &&
                    area->dockContainer() == dockManager_ && area->isVisible()) {
                    const QRect rect(area->mapToGlobal(QPoint()), area->size());
                    existing.append({area, rect, siblingSizes(area)});
                    if (rect.contains(QCursor::pos())) cursorTarget = area;
                    if (active && active->dockAreaWidget() == area)
                        activeTarget = area;
                }
            }
            QTimer::singleShot(0, this,
                [this, created = QPointer(created), existing,
                 preferred = cursorTarget ? cursorTarget : activeTarget]() {
                if (!created || created->dockContainer() != dockManager_ ||
                    dockManager_->isRestoringState()) return;
                const QRect placed(created->mapToGlobal(QPoint()), created->size());
                if (placed.isEmpty()) return;
                const ExistingArea *best = nullptr;
                int bestOverlap = 0;
                for (const auto &candidate : existing) {
                    if (!candidate.area || candidate.rect.isEmpty()) continue;
                    if (candidate.area == preferred &&
                        candidate.area->parentSplitter() == created->parentSplitter()) {
                        best = &candidate;
                        break;
                    }
                    const QRect overlap = candidate.rect.intersected(placed);
                    const int overlapSize = overlap.width() * overlap.height();
                    if (overlapSize > bestOverlap &&
                        candidate.area->parentSplitter() == created->parentSplitter()) {
                        best = &candidate;
                        bestOverlap = overlapSize;
                    }
                }
                if (best) equalizeSplitPair(best->area, created, best->siblings);
            });
        });
    }

    ct::logging::info("workspace", "图像工作区管理器已创建，默认布局：{}",
                      defaultLayoutPath_.toStdString());
}

ImageWorkspaceManager::~ImageWorkspaceManager() {
    QObject::disconnect(focusConnection_);
}

QString ImageWorkspaceManager::createImageWindow(const QString &title) {
    QString id = newWindowId();
    const QString actualTitle =
        title.isEmpty() ? QStringLiteral("新图像") : title;
    return createImageWindowWithId(id, actualTitle);
}

QString ImageWorkspaceManager::createImageWindowWithId(const QString &id,
                                                       const QString &title) {
    exitFocusMode();
    if (!dockManager_) {
        return {};
    }
    QString finalId = id.isEmpty() ? newWindowId() : id;
    if (entries_.contains(finalId)) {
        finalId = newWindowId();
    }
    auto *window = new ImageWindow(finalId);
    auto *dock = dockManager_->createDockWidget(
        title.isEmpty() ? QStringLiteral("新图像") : title);
    dock->setObjectName(finalId);
    dock->setFeatures(ads::CDockWidget::DockWidgetFeatures(
        ads::CDockWidget::DockWidgetClosable |
        ads::CDockWidget::DockWidgetMovable |
        ads::CDockWidget::DockWidgetFloatable |
        ads::CDockWidget::DockWidgetFocusable |
        ads::CDockWidget::CustomCloseHandling |
        ads::CDockWidget::DockWidgetDeleteOnClose));
    dock->setMinimumSizeHintMode(
        ads::CDockWidget::MinimumSizeHintFromContentMinimumSize);
    dock->setWidget(window, ads::CDockWidget::ForceNoScrollArea);
    dock->setTitleBarActions(titleBarActions_);
    window->setDisplayTitle(title);

    attachDock(finalId, dock, window);
    configureImageTab(finalId, dock);
    ensureVisible(dock);
    refreshTitle(finalId);
    activateImage(finalId);
    schedulePinnedReorder();
    notifyImagesChanged();
    ct::logging::info("workspace", "创建图像窗口 id={} title={}",
                      finalId.toStdString(), title.toStdString());
    return finalId;
}

void ImageWorkspaceManager::attachDock(const QString &id,
                                       ads::CDockWidget *dock,
                                       ImageWindow *window) {
    entries_.insert(id, Entry{dock, window});
    order_.append(id);
    window->onTitleChanged = [this, id]() { refreshTitle(id); };
    window->onCloseRequested = [this, id]() { closeImage(id); };
    window->onFocusRequested = [this, id]() {
        activateImage(id);
        toggleFocusMode();
    };
    connect(dock, &ads::CDockWidget::closed, this,
            [this, id]() { removeEntry(id); });
    connect(dock, &ads::CDockWidget::closeRequested, this,
            [this, id]() { closeImage(id); });
    dock->installEventFilter(this);

    if (auto *target = centralTargetArea()) {
        dockManager_->addDockWidgetTabToArea(dock, target);
    } else {
        dockManager_->addDockWidget(ads::CenterDockWidgetArea, dock);
    }
}

void ImageWorkspaceManager::refreshTitle(const QString &id) {
    auto *dock = dockWidget(id);
    auto *win = window(id);
    if (!dock || !win) {
        return;
    }
    dock->setWindowTitle(win->displayTitle());
    dock->setTabToolTip(win->statusText());
}

void ImageWorkspaceManager::removeEntry(const QString &id) {
    if (!entries_.contains(id)) {
        return;
    }
    entries_.remove(id);
    order_.removeAll(id);
    pinnedIds_.remove(id);
    pinnedOrder_.removeAll(id);
    if (activeId_ == id) {
        QString next;
        for (const auto &candidate : order_) {
            auto *candidateDock = dockWidget(candidate);
            if (candidateDock && !candidateDock->isClosed()) {
                next = candidate;
                break;
            }
        }
        activeId_.clear();
        if (!next.isEmpty()) {
            setActive(next);
        } else if (activeChanged_) {
            activeChanged_(QString());
        }
    }
    notifyImagesChanged();
    ct::logging::info("workspace", "图像窗口已关闭 id={} 剩余={}",
                      id.toStdString(), entries_.size());
}

void ImageWorkspaceManager::setActive(const QString &id) {
    if (activeId_ == id) {
        return;
    }
    activeId_ = id;
    if (activeChanged_) {
        activeChanged_(activeId_);
    }
}

ads::CDockWidget *ImageWorkspaceManager::activeDock() const {
    return dockWidget(activeId_);
}

QStringList ImageWorkspaceManager::imageIds() const {
    QStringList ids;
    ids.reserve(order_.size());
    for (const auto &id : order_) {
        if (entries_.contains(id)) {
            ids.append(id);
        }
    }
    return ids;
}

bool ImageWorkspaceManager::activateImage(const QString &id) {
    if (focusMode_ && id != focusedImageId_) exitFocusMode();
    auto *dock = dockWidget(id);
    if (!dock) {
        return false;
    }
    if (dock->isClosed()) {
        dock->toggleView(true);
    }
    if (dock->isAutoHide()) {
        dock->toggleView(true);
    }
    dock->setAsCurrentTab();
    dockManager_->setDockWidgetFocused(dock);
    setActive(id);
    return true;
}

ImageWindow *ImageWorkspaceManager::window(const QString &id) const {
    const auto found = entries_.constFind(id);
    return found == entries_.constEnd() ? nullptr : found->window.data();
}

ads::CDockWidget *ImageWorkspaceManager::dockWidget(const QString &id) const {
    const auto found = entries_.constFind(id);
    return found == entries_.constEnd() ? nullptr : found->dock.data();
}

QString ImageWorkspaceManager::imageTitle(const QString &id) const {
    auto *dock = dockWidget(id);
    return dock ? dock->windowTitle() : QString();
}

ImageWorkspaceManager::OpenResult
ImageWorkspaceManager::openImageFile(const QString &path,
                                     const QString &title) {
    if (path.isEmpty()) {
        return {QString(), QStringLiteral("图像路径为空")};
    }
    QString targetId;
    auto *active = window(activeId_);
    if (active && !active->hasImage() && !active->hasError()) {
        targetId = activeId_;
    } else {
        targetId = createImageWindow();
    }
    auto *target = window(targetId);
    if (!target) {
        return {QString(), QStringLiteral("无法创建图像窗口")};
    }
    QString error;
    if (!target->openFile(path, title, &error)) {
        refreshTitle(targetId);
        notifyImagesChanged();
        return {targetId, error};
    }
    refreshTitle(targetId);
    activateImage(targetId);
    notifyImagesChanged();
    return {targetId, QString()};
}

QList<ImageWorkspaceManager::OpenResult>
ImageWorkspaceManager::openImageFiles(const QStringList &paths) {
    QList<OpenResult> results;
    results.reserve(paths.size());
    for (const auto &path : paths) {
        results.append(openImageFile(path));
    }
    return results;
}

ImageWorkspaceManager::OpenResult
ImageWorkspaceManager::openSampleImage(int index) {
    const QString directory =
        QDir(defaultLayoutDirectory()).filePath(QStringLiteral("samples"));
    QString sampleError;
    const auto paths = demo::ensureSampleImages(directory, &sampleError);
    if (paths.isEmpty()) {
        return {QString(), sampleError};
    }
    const int normalized =
        ((index % demo::kSampleCount) + demo::kSampleCount) % demo::kSampleCount;
    QString targetId;
    auto *active = window(activeId_);
    if (active && !active->hasImage() && !active->hasError()) {
        targetId = activeId_;
    } else {
        targetId = createImageWindow(demo::sampleTitle(normalized));
    }
    auto *target = window(targetId);
    if (!target) {
        return {QString(), QStringLiteral("无法创建图像窗口")};
    }
    QString error;
    if (!target->openSample(normalized, &error)) {
        refreshTitle(targetId);
        notifyImagesChanged();
        return {targetId, error};
    }
    refreshTitle(targetId);
    activateImage(targetId);
    notifyImagesChanged();
    return {targetId, QString()};
}

QList<ImageWorkspaceManager::OpenResult>
ImageWorkspaceManager::openAllSampleImages() {
    QList<OpenResult> results;
    for (int index = 0; index < demo::kSampleCount; ++index) {
        results.append(openSampleImage(index));
    }
    return results;
}

void ImageWorkspaceManager::closeImageInternal(const QString &id) {
    auto *dock = dockWidget(id);
    if (dock && !dock->isClosed()) {
        dock->closeDockWidget();
    }
}

bool ImageWorkspaceManager::closeImage(const QString &id) {
    exitFocusMode();
    auto *dock = dockWidget(id);
    if (!dock) {
        return false;
    }
    closeImageInternal(id);
    return true;
}

void ImageWorkspaceManager::closeCurrentImage() { closeImage(activeId_); }

void ImageWorkspaceManager::closeOtherImages() {
    closeOtherImages(activeId_);
}

void ImageWorkspaceManager::closeOtherImages(const QString &keepId) {
    exitFocusMode();
    const QStringList copy = imageIds();
    for (const auto &id : copy) {
        if (id != keepId && !pinnedIds_.contains(id)) {
            closeImageInternal(id);
        }
    }
}

void ImageWorkspaceManager::closeAllImages(bool includePinned) {
    exitFocusMode();
    if (includePinned) {
        clearPinnedState();
    }
    const QStringList copy = imageIds();
    for (const auto &id : copy) {
        if (includePinned || !pinnedIds_.contains(id)) {
            closeImageInternal(id);
        }
    }
    if (entries_.isEmpty()) {
        if (activeChanged_) {
            activeChanged_(QString());
        }
    } else if (!entries_.contains(activeId_)) {
        setActive(entries_.constBegin().key());
    }
}

int ImageWorkspaceManager::closableImageCount(const QString &excludeId) const {
    int count = 0;
    for (const auto &id : order_) {
        if (id == excludeId || pinnedIds_.contains(id)) {
            continue;
        }
        auto *dock = dockWidget(id);
        if (dock && !dock->isClosed()) {
            ++count;
        }
    }
    return count;
}

ads::CDockAreaWidget *ImageWorkspaceManager::centralTargetArea() const {
    if (!dockManager_) {
        return nullptr;
    }
    if (auto *active = dockWidget(activeId_)) {
        if (!active->isFloating() && !active->isAutoHide()) {
            auto *area = active->dockAreaWidget();
            if (area && area->dockContainer() == dockManager_) {
                return area;
            }
        }
    }
    const auto areas = dockManager_->openedDockAreas();
    for (auto *area : areas) {
        if (!area || area->isAutoHide()) {
            continue;
        }
        for (auto *dock : area->dockWidgets()) {
            if (dock && entries_.contains(dock->objectName())) {
                return area;
            }
        }
    }
    return nullptr;
}

ads::CDockAreaWidget *ImageWorkspaceManager::otherImageArea(
    const QString &excludeId) const {
    if (!dockManager_) {
        return nullptr;
    }
    auto *excludedDock = dockWidget(excludeId);
    auto *excludedArea =
        excludedDock ? excludedDock->dockAreaWidget() : nullptr;
    for (auto *area : dockManager_->openedDockAreas()) {
        if (!area || area == excludedArea || area->isAutoHide()) {
            continue;
        }
        for (auto *dock : area->dockWidgets()) {
            if (dock && !dock->isClosed() &&
                entries_.contains(dock->objectName())) {
                return area;
            }
        }
    }
    return nullptr;
}

void ImageWorkspaceManager::setImageDockTitleBarActions(
    const QList<QAction *> &actions) {
    titleBarActions_ = actions;
    for (const auto &entry : entries_) {
        if (entry.dock) {
            entry.dock->setTitleBarActions(titleBarActions_);
        }
    }
}

bool ImageWorkspaceManager::isImageDock(ads::CDockWidget *dock) const {
    return dock && entries_.contains(dock->objectName());
}

void ImageWorkspaceManager::configureImageTab(const QString &id,
                                              ads::CDockWidget *dock) {
    if (!dock) {
        return;
    }
    auto *tab = qobject_cast<StudioDockWidgetTab *>(dock->tabWidget());
    if (!tab) {
        return;
    }
    tab->setImageDock(true);
    tab->setPinHandler([this](const QString &imageId, bool pinned) {
        return setImagePinned(imageId, pinned);
    });
    tab->setContextMenuBuilder(contextMenuBuilder_);
    tab->setDoubleClickHandler([this, id]() {
        activateImage(id);
        toggleFocusMode();
    });
    tab->setPinnedState(pinnedIds_.contains(id));
    tab->setDragFinishedHandler([this]() { schedulePinnedReorder(); });
}

bool ImageWorkspaceManager::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::ParentChange &&
        qobject_cast<ads::CDockWidget *>(watched)) {
        schedulePinnedReorder();
    }
    return QObject::eventFilter(watched, event);
}

bool ImageWorkspaceManager::setImagePinned(const QString &id, bool pinned) {
    auto *dock = dockWidget(id);
    if (!dock || dock->isClosed()) {
        return false;
    }
    const bool currentlyPinned = pinnedIds_.contains(id);
    if (currentlyPinned == pinned) {
        if (auto *tab =
                qobject_cast<StudioDockWidgetTab *>(dock->tabWidget())) {
            tab->setPinnedState(pinned);
        }
        return pinned;
    }

    if (pinned) {
        pinnedIds_.insert(id);
        if (!pinnedOrder_.contains(id)) {
            pinnedOrder_.append(id);
        }
    } else {
        pinnedIds_.remove(id);
        pinnedOrder_.removeAll(id);
    }

    if (auto *tab = qobject_cast<StudioDockWidgetTab *>(dock->tabWidget())) {
        tab->setPinnedState(pinned);
    }

    if (auto *area = dock->dockAreaWidget();
        area && area->dockWidgetsCount() > 1 && !reorderingPins_) {
        reorderingPins_ = true;
        reorderPinnedTabs(area);
        reorderingPins_ = false;
    }
    schedulePinnedReorder();
    return isImagePinned(id);
}

bool ImageWorkspaceManager::isImagePinned(const QString &id) const {
    return pinnedIds_.contains(id) && dockWidget(id);
}

QStringList ImageWorkspaceManager::pinnedImageIds() const {
    QStringList result;
    for (const auto &id : pinnedOrder_) {
        if (entries_.contains(id)) {
            result.append(id);
        }
    }
    return result;
}

void ImageWorkspaceManager::syncPinnedOrderFromTabs(ads::CDockAreaWidget *area) {
    if (!area || pinnedOrder_.isEmpty()) return;
    QStringList visualOrder;
    auto *bar = area->titleBar()->tabBar();
    for (int i = 0; i < bar->count(); ++i) {
        auto *tab = bar->tab(i);
        auto *dock = tab ? tab->dockWidget() : nullptr;
        if (dock && !dock->isClosed() && dock->dockAreaWidget() == area &&
            pinnedIds_.contains(dock->objectName())) {
            visualOrder.append(dock->objectName());
        }
    }
    if (visualOrder.isEmpty()) return;
    int index = 0;
    for (auto &id : pinnedOrder_) {
        auto *dock = dockWidget(id);
        if (dock && !dock->isClosed() && dock->dockAreaWidget() == area &&
            index < visualOrder.size()) {
            id = visualOrder.at(index++);
        }
    }
}

void ImageWorkspaceManager::reorderPinnedTabs(ads::CDockAreaWidget *area) {
    if (!dockManager_ || !area || area->dockWidgetsCount() <= 1) {
        return;
    }
    QList<ads::CDockWidget *> pinnedDocks;
    for (const auto &id : pinnedOrder_) {
        auto *dock = dockWidget(id);
        if (dock && !dock->isClosed() && dock->dockAreaWidget() == area) {
            pinnedDocks.append(dock);
        }
    }
    if (pinnedDocks.isEmpty()) {
        return;
    }

    const QString previousActive = activeId_;
    auto *previousCurrent = area->currentDockWidget();
    // Move only misplaced pins. Re-inserting a tab while ADS is dragging it
    // leaves stale geometry and repeated signal connections in the tab bar.
    for (int targetIndex = 0; targetIndex < pinnedDocks.size(); ++targetIndex) {
        auto *dock = pinnedDocks.at(targetIndex);
        if (!dock || dock->isClosed() || dock->dockAreaWidget() != area) {
            continue;
        }
        if (area->dockWidgetsCount() <= 1) {
            break;
        }
        if (area->dockWidget(targetIndex) == dock) {
            continue;
        }
        // ADS connects the tab signals again on every insertion. Remove the
        // old tab-to-bar connections first so repeated pin changes cannot
        // make one click activate or close a tab more than once.
        QObject::disconnect(dock->tabWidget(), nullptr,
                            area->titleBar()->tabBar(), nullptr);
        dockManager_->addDockWidgetTabToArea(dock, area, targetIndex);
        if (previousCurrent && !previousCurrent->isClosed() &&
            previousCurrent->dockAreaWidget() == area) {
            area->setCurrentDockWidget(previousCurrent);
        }
    }
    if (!previousActive.isEmpty() && entries_.contains(previousActive)) {
        setActive(previousActive);
    }
}

void ImageWorkspaceManager::schedulePinnedReorder() {
    if (!dockManager_ || pinnedIds_.isEmpty() || reorderingPins_ ||
        pinReorderQueued_) {
        return;
    }
    pinReorderQueued_ = true;
    QTimer::singleShot(0, this, [this]() {
        pinReorderQueued_ = false;
        if (!dockManager_ || pinnedIds_.isEmpty() || reorderingPins_ ||
            dockManager_->isRestoringState()) {
            return;
        }
        for (const auto &entry : entries_) {
            if (entry.dock && entry.dock->tabWidget() &&
                entry.dock->tabWidget()->dragState() != ads::DraggingInactive) {
                QTimer::singleShot(50, this,
                    [this]() { schedulePinnedReorder(); });
                return;
            }
        }
        QSet<ads::CDockAreaWidget *> areas;
        for (const auto &id : pinnedOrder_) {
            auto *dock = dockWidget(id);
            if (dock && !dock->isClosed()) {
                if (auto *area = dock->dockAreaWidget()) {
                    areas.insert(area);
                }
            }
        }
        if (areas.isEmpty()) {
            return;
        }
        reorderingPins_ = true;
        for (auto *area : areas) {
            reorderPinnedTabs(area);
        }
        reorderingPins_ = false;
    });
}

void ImageWorkspaceManager::equalizeSplitPair(ads::CDockAreaWidget *target,
                                               ads::CDockAreaWidget *created,
                                               const QHash<QWidget *, int> &priorSizes) {
    if (!target || !created || target == created ||
        target->dockContainer() != dockManager_ ||
        created->dockContainer() != dockManager_) return;
    auto *splitter = created->parentSplitter();
    if (!splitter || splitter != target->parentSplitter()) return;
    const int targetIndex = splitter->indexOf(target);
    const int createdIndex = splitter->indexOf(created);
    QList<int> sizes = splitter->sizes();
    if (targetIndex < 0 || createdIndex < 0 ||
        targetIndex >= sizes.size() || createdIndex >= sizes.size()) return;
    int total = sizes[targetIndex] + sizes[createdIndex];
    int preserved = 0;
    bool hasOtherSiblings = false;
    for (int i = 0; i < sizes.size(); ++i) {
        if (i != targetIndex && i != createdIndex &&
            priorSizes.contains(splitter->widget(i))) {
            sizes[i] = priorSizes.value(splitter->widget(i));
            preserved += sizes[i];
            hasOtherSiblings = true;
        }
    }
    if (hasOtherSiblings) {
        int available = 0;
        for (int size : splitter->sizes()) available += size;
        total = available - preserved;
    }
    if (total <= 0) return;
    sizes[targetIndex] = total / 2;
    sizes[createdIndex] = total - sizes[targetIndex];
    splitter->setSizes(sizes);
}

void ImageWorkspaceManager::clearPinnedState() {
    pinnedIds_.clear();
    pinnedOrder_.clear();
    for (const auto &entry : entries_) {
        if (!entry.dock) {
            continue;
        }
        if (auto *tab =
                qobject_cast<StudioDockWidgetTab *>(entry.dock->tabWidget())) {
            tab->setPinnedState(false);
        }
    }
}

void ImageWorkspaceManager::setImageTabContextMenuBuilder(
    std::function<void(QMenu *, const QString &)> builder) {
    contextMenuBuilder_ = std::move(builder);
    for (const auto &entry : entries_) {
        if (!entry.dock) {
            continue;
        }
        if (auto *tab =
                qobject_cast<StudioDockWidgetTab *>(entry.dock->tabWidget())) {
            tab->setContextMenuBuilder(contextMenuBuilder_);
        }
    }
}

bool ImageWorkspaceManager::saveImageAs(const QString &id, QString *error) {
    auto *win = window(id);
    return win && win->saveImageAs(error);
}

bool ImageWorkspaceManager::copyImagePath(const QString &id) const {
    auto *win = window(id);
    if (!win || win->sourcePath().isEmpty()) {
        return false;
    }
    QGuiApplication::clipboard()->setText(win->sourcePath());
    ct::logging::info("image", "已复制图像路径 path={}",
                      win->sourcePath().toStdString());
    return true;
}

bool ImageWorkspaceManager::openImageFolder(const QString &id) const {
    auto *win = window(id);
    if (!win || win->sourcePath().isEmpty()) {
        return false;
    }
    const QFileInfo info(win->sourcePath());
    const QString directory = info.absolutePath();
    if (directory.isEmpty()) {
        return false;
    }
    return QDesktopServices::openUrl(QUrl::fromLocalFile(directory));
}

void ImageWorkspaceManager::ensureVisible(ads::CDockWidget *dock) {
    if (!dock) {
        return;
    }
    if (dock->isClosed()) {
        dock->toggleView(true);
    }
    if (!dock->dockAreaWidget()) {
        if (auto *target = centralTargetArea()) {
            dockManager_->addDockWidget(ads::CenterDockWidgetArea, dock, target);
        } else {
            dockManager_->addDockWidget(ads::CenterDockWidgetArea, dock);
        }
    }
}

bool ImageWorkspaceManager::splitImage(const QString &id,
                                       Qt::Orientation orientation) {
    exitFocusMode();
    auto *dock = dockWidget(id);
    if (!dock) {
        return false;
    }
    if (dock->isAutoHide()) {
        dock->setAutoHide(false);
    }
    if (!dock->isFloating() && dock->dockAreaWidget()) {
        // Already docked in the central workspace.
    } else {
        if (auto *target = centralTargetArea()) {
            dockManager_->addDockWidget(ads::CenterDockWidgetArea, dock, target);
        } else {
            dockManager_->addDockWidget(ads::CenterDockWidgetArea, dock);
        }
    }
    auto *targetArea = dock->dockAreaWidget();
    if (!targetArea) {
        targetArea = centralTargetArea();
    }
    if (!targetArea) {
        return false;
    }

    // Moving the only tab out of its area lets ADS delete that area. Splitting
    // is meaningless with a single image anyway, and using the deleted area as
    // the drop target would be a use-after-free. Split against another image
    // area when one exists, otherwise report that a second window is required.
    int siblings = 0;
    for (auto *sibling : targetArea->dockWidgets()) {
        if (sibling && sibling != dock &&
            entries_.contains(sibling->objectName())) {
            ++siblings;
        }
    }
    if (siblings == 0) {
        ads::CDockAreaWidget *alternative = nullptr;
        for (auto *area : dockManager_->openedDockAreas()) {
            if (!area || area == targetArea || area->isAutoHide()) {
                continue;
            }
            for (auto *candidate : area->dockWidgets()) {
                if (candidate && entries_.contains(candidate->objectName())) {
                    alternative = area;
                    break;
                }
            }
            if (alternative) {
                break;
            }
        }
        if (!alternative) {
            ct::logging::warn("workspace",
                              "分屏需要至少两个图像窗口（id={}）",
                              id.toStdString());
            return false;
        }
        targetArea = alternative;
    }

    const auto area = orientation == Qt::Horizontal ? ads::RightDockWidgetArea
                                                    : ads::BottomDockWidgetArea;
    const auto priorSizes = siblingSizes(targetArea);
    splittingByCommand_ = true;
    auto *createdArea = dockManager_->addDockWidget(area, dock, targetArea);
    splittingByCommand_ = false;
    equalizeSplitPair(targetArea, createdArea, priorSizes);
    QTimer::singleShot(0, this,
        [this, target = QPointer(targetArea), created = QPointer(createdArea),
         priorSizes]() {
            equalizeSplitPair(target, created, priorSizes);
        });
    activateImage(id);
    ct::logging::info("workspace", "图像窗口分屏 id={} direction={}",
                      id.toStdString(),
                      orientation == Qt::Horizontal ? "left-right"
                                                    : "top-bottom");
    return true;
}

bool ImageWorkspaceManager::splitCurrentHorizontally() {
    return splitImage(activeId_, Qt::Horizontal);
}

bool ImageWorkspaceManager::splitCurrentVertically() {
    return splitImage(activeId_, Qt::Vertical);
}

bool ImageWorkspaceManager::floatCurrentImage() {
    exitFocusMode();
    auto *dock = activeDock();
    if (!dock) {
        return false;
    }
    if (dock->isAutoHide()) {
        dock->setAutoHide(false);
        dock->toggleView(true);
    }
    // addDockWidgetFloating() is the documented programmatic floating API and
    // detaches the dock widget from its current area as part of the move.
    auto *floating = dockManager_->addDockWidgetFloating(dock);
    if (!floating) {
        ct::logging::warn("workspace", "无法浮动图像窗口 id={}",
                          activeId_.toStdString());
        return false;
    }
    clampWindow(floating);
    ct::logging::info("workspace",
                      "图像窗口浮动 id={} isFloating={} features={}",
                      activeId_.toStdString(), dock->isFloating(),
                      static_cast<int>(dock->features()));
    return dock->isFloating();
}

bool ImageWorkspaceManager::redockCurrentImage() {
    exitFocusMode();
    auto *dock = activeDock();
    if (!dock) {
        return false;
    }
    if (dock->isAutoHide()) {
        dock->setAutoHide(false);
    }
    if (dock->isFloating()) {
        if (auto *target = centralTargetArea(); target) {
            dockManager_->addDockWidget(ads::CenterDockWidgetArea, dock,
                                        target);
        } else {
            dockManager_->addDockWidget(ads::CenterDockWidgetArea, dock);
        }
    }
    dock->setAsCurrentTab();
    dockManager_->setDockWidgetFocused(dock);
    setActive(activeId_);
    ct::logging::info("workspace", "图像窗口重新停靠 id={}",
                      activeId_.toStdString());
    return true;
}

bool ImageWorkspaceManager::mergeCurrentToCentralTabs() {
    exitFocusMode();
    auto *dock = activeDock();
    if (!dock) {
        return false;
    }
    if (dock->isAutoHide()) {
        dock->setAutoHide(false);
    }
    auto *target = otherImageArea(activeId_);
    if (!target) {
        // Only one image tab group exists; there is nothing to merge.
        return false;
    }
    dockManager_->addDockWidget(ads::CenterDockWidgetArea, dock, target);
    dock->setAsCurrentTab();
    dockManager_->setDockWidgetFocused(dock);
    setActive(activeId_);
    ct::logging::info("workspace", "图像窗口合并到其他标签组 id={}",
                      activeId_.toStdString());
    return true;
}

bool ImageWorkspaceManager::toggleFocusMode() {
    if (focusMode_) {
        exitFocusMode();
        return false;
    }
    auto *dock = activeDock();
    if (!dock || dock->isFloating() || imageCount() < 2) return false;
    focusDockState_ = dockManager_->saveState();
    focusedImageId_ = activeId_;
    focusMode_ = true;
    auto *focusedArea = dock->dockAreaWidget();
    hiddenFocusAreas_.clear();
    for (auto *area : dockManager_->openedDockAreas()) {
        if (area && area != focusedArea && area->dockContainer() == dockManager_) {
            hiddenFocusAreas_.append(area);
            area->hide();
        }
    }
    activateImage(focusedImageId_);
    notifyImagesChanged();
    return true;
}

void ImageWorkspaceManager::exitFocusMode() {
    if (!focusMode_) return;
    focusMode_ = false;
    for (const auto &area : std::as_const(hiddenFocusAreas_)) {
        if (area) area->show();
    }
    hiddenFocusAreas_.clear();
    const QByteArray state = std::exchange(focusDockState_, QByteArray());
    const QString id = std::exchange(focusedImageId_, QString());
    if (!state.isEmpty()) dockManager_->restoreState(state);
    if (!id.isEmpty() && entries_.contains(id)) activateImage(id);
    notifyImagesChanged();
}

void ImageWorkspaceManager::clampWindow(QWidget *window) {
    if (!window) {
        return;
    }
    const QRect frame = window->frameGeometry();
    auto *screen = QGuiApplication::screenAt(frame.center());
    if (!screen) {
        screen = QGuiApplication::primaryScreen();
    }
    if (!screen) {
        return;
    }
    const QRect available = screen->availableGeometry();
    if (available.contains(frame.center())) {
        if (frame.size().width() > available.width() ||
            frame.size().height() > available.height()) {
            window->resize(frame.size().boundedTo(available.size()));
        }
        return;
    }
    const QSize size = frame.size().boundedTo(available.size());
    QRect target(QPoint(0, 0), size);
    target.moveCenter(available.center());
    window->resize(size);
    window->move(target.topLeft());
    ct::logging::warn("workspace", "浮动窗口超出可用屏幕，已重新定位到 {}",
                      screen->name().toStdString());
}

void ImageWorkspaceManager::clampFloatingWindows() {
    for (const auto &id : order_) {
        auto *dock = dockWidget(id);
        if (dock && dock->isFloating()) {
            if (auto *window = dock->window()) {
                // A restored outer tool layout can transiently hide the
                // document host; make sure restored floating image windows
                // remain visible.
                window->show();
                clampWindow(window);
            }
        }
    }
}

QString ImageWorkspaceManager::defaultLayoutPath() const {
    return defaultLayoutPath_;
}

QJsonObject ImageWorkspaceManager::serializeImage(const QString &id) const {
    QJsonObject object;
    auto *dock = dockWidget(id);
    auto *win = window(id);
    if (!dock || !win) {
        return object;
    }
    object.insert(QStringLiteral("id"), id);
    object.insert(QStringLiteral("title"), dock->windowTitle());
    object.insert(QStringLiteral("source"), win->sourceDescriptor());
    object.insert(QStringLiteral("view"), win->viewStateJson());
    object.insert(QStringLiteral("pinned"), pinnedIds_.contains(id));
    return object;
}

bool ImageWorkspaceManager::saveWorkspace(const QString &filePath,
                                          QString *error) const {
    if (error) error->clear();
    if (filePath.isEmpty()) {
        if (error) *error = QStringLiteral("布局文件路径为空");
        return false;
    }
    const QFileInfo info(filePath);
    if (!QDir().mkpath(info.absolutePath())) {
        if (error) {
            *error = QStringLiteral("无法创建布局目录：%1").arg(info.absolutePath());
        }
        return false;
    }

    QJsonObject root;
    root.insert(QStringLiteral("format"),
                QStringLiteral("CTStudio.ImageWorkspace"));
    root.insert(QStringLiteral("version"), 2);
    root.insert(QStringLiteral("activeImage"), activeId_);

    QJsonArray images;
    for (const auto &id : order_) {
        if (!entries_.contains(id)) {
            continue;
        }
        const QJsonObject object = serializeImage(id);
        if (!object.isEmpty()) {
            images.append(object);
        }
    }
    root.insert(QStringLiteral("images"), images);
    root.insert(QStringLiteral("imageDockState"),
                QString::fromLatin1((focusMode_ ? focusDockState_
                                              : dockManager_->saveState()).toBase64()));
    if (shellStateCapture_) {
        root.insert(
            QStringLiteral("toolDockState"),
            QString::fromLatin1(shellStateCapture_().toBase64()));
    }

    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error) {
            *error = QStringLiteral("无法写入布局文件：%1").arg(file.errorString());
        }
        return false;
    }
    const QByteArray data = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (file.write(data) != data.size() || !file.commit()) {
        if (error) {
            *error = QStringLiteral("布局文件写入失败：%1").arg(file.errorString());
        }
        return false;
    }
    ct::logging::info("workspace", "保存工作区布局 file={} images={}",
                      filePath.toStdString(), images.size());
    return true;
}

bool ImageWorkspaceManager::restoreWorkspace(const QString &filePath,
                                             QString *message) {
    exitFocusMode();
    lastError_.clear();
    if (message) message->clear();
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        return fail(message, QStringLiteral("无法读取布局文件：%1")
                                .arg(file.errorString()));
    }
    QJsonParseError parseError{};
    const auto document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return fail(message, QStringLiteral("布局文件不是有效 JSON：%1")
                                .arg(parseError.errorString()));
    }
    const QJsonObject root = document.object();
    if (root.value(QStringLiteral("format")).toString() !=
        QStringLiteral("CTStudio.ImageWorkspace")) {
        return fail(message, QStringLiteral("布局文件格式不匹配"));
    }
    const int version = root.value(QStringLiteral("version")).toInt(0);
    if (version != 1 && version != 2) {
        return fail(message,
                    QStringLiteral("不支持的布局版本：%1").arg(version));
    }

    QVector<SavedImage> savedImages;
    QStringList warnings;
    const QJsonArray images = root.value(QStringLiteral("images")).toArray();
    for (const auto &value : images) {
        if (!value.isObject()) {
            warnings.append(QStringLiteral("忽略无效的图像记录"));
            continue;
        }
        const QJsonObject object = value.toObject();
        SavedImage saved;
        saved.id = object.value(QStringLiteral("id")).toString();
        saved.title = object.value(QStringLiteral("title")).toString();
        saved.source = object.value(QStringLiteral("source")).toObject();
        saved.view = object.value(QStringLiteral("view")).toObject();
        saved.pinned = object.value(QStringLiteral("pinned")).toBool(false);
        if (saved.id.isEmpty()) {
            warnings.append(QStringLiteral("忽略缺少 ID 的图像记录"));
            continue;
        }
        const bool duplicate = std::any_of(
            savedImages.begin(), savedImages.end(),
            [&saved](const SavedImage &other) { return other.id == saved.id; });
        if (duplicate) {
            warnings.append(
                QStringLiteral("忽略重复的图像 ID：%1").arg(saved.id));
            continue;
        }
        savedImages.append(saved);
    }

    const QByteArray imageDockState = QByteArray::fromBase64(
        root.value(version >= 2 ? QStringLiteral("imageDockState")
                                : QStringLiteral("dockState"))
            .toString()
            .toLatin1());
    const QByteArray toolDockState = QByteArray::fromBase64(
        root.value(QStringLiteral("toolDockState")).toString().toLatin1());
    const QString wantedActive =
        root.value(QStringLiteral("activeImage")).toString();

    closeAllImages(true);
    pinnedIds_.clear();
    pinnedOrder_.clear();
    for (const auto &saved : savedImages) {
        if (saved.pinned && !saved.id.isEmpty()) {
            pinnedIds_.insert(saved.id);
            pinnedOrder_.append(saved.id);
        }
    }

    if (version == 1) {
        // Version 1 stored one mixed ADS state containing image docks and tool
        // docks in the same manager. It cannot be split into the new outer and
        // inner managers, so only the image content is restored.
        warnings.append(QStringLiteral("旧版布局：仅恢复图像内容，工具停靠布局未恢复"));
    } else if (!toolDockState.isEmpty() && shellStateRestore_) {
        if (!shellStateRestore_(toolDockState)) {
            warnings.append(QStringLiteral("工具停靠布局恢复失败"));
        }
    }

    for (const auto &saved : savedImages) {
        const QString id = createImageWindowWithId(saved.id, saved.title);
        auto *win = window(id);
        if (!win) {
            warnings.append(
                QStringLiteral("无法创建图像窗口：%1").arg(saved.title));
            continue;
        }
        QString loadError;
        if (!win->restoreSource(saved.source, &loadError)) {
            warnings.append(QStringLiteral("%1：%2")
                                .arg(saved.title.isEmpty() ? saved.id
                                                           : saved.title,
                                     loadError));
        }
        win->restoreViewState(saved.view);
        refreshTitle(id);
    }

    if (version >= 2 && !imageDockState.isEmpty()) {
        if (!dockManager_->restoreState(imageDockState)) {
            warnings.append(
                QStringLiteral("图像停靠布局恢复失败，已回退为中央标签组"));
        }
    } else if (version >= 2) {
        warnings.append(
            QStringLiteral("布局中没有图像停靠状态，已回退为中央标签组"));
    }

    for (const auto &id : order_) {
        ensureVisible(dockWidget(id));
    }

    if (!pinnedIds_.isEmpty()) {
        QSet<ads::CDockAreaWidget *> pinnedAreas;
        for (const auto &id : pinnedOrder_) {
            auto *dock = dockWidget(id);
            if (dock && !dock->isClosed()) {
                if (auto *area = dock->dockAreaWidget()) {
                    pinnedAreas.insert(area);
                }
            }
        }
        for (auto *area : pinnedAreas) syncPinnedOrderFromTabs(area);
        reorderingPins_ = true;
        for (auto *area : pinnedAreas) {
            reorderPinnedTabs(area);
        }
        reorderingPins_ = false;
    }

    QString active = wantedActive;
    if (!entries_.contains(active)) {
        active = order_.value(0);
    }
    if (!active.isEmpty()) {
        activateImage(active);
    }
    clampFloatingWindows();
    QTimer::singleShot(0, this, [this]() { clampFloatingWindows(); });

    QString summary =
        QStringLiteral("已恢复工作区布局：%1 个图像窗口").arg(entries_.size());
    if (!warnings.isEmpty()) {
        summary += QStringLiteral("；") + warnings.join(QStringLiteral("；"));
    }
    if (message) *message = summary;
    ct::logging::info("workspace", "恢复工作区布局 file={} images={} warnings={}",
                      filePath.toStdString(), entries_.size(),
                      warnings.size());
    for (const auto &warning : warnings) {
        ct::logging::warn("workspace", "{}", warning.toStdString());
    }
    return true;
}

bool ImageWorkspaceManager::saveToDefaultLocation(QString *error) const {
    return saveWorkspace(defaultLayoutPath_, error);
}

bool ImageWorkspaceManager::restoreFromDefaultLocation(QString *message) {
    if (!QFileInfo::exists(defaultLayoutPath_)) {
        if (message) *message = QStringLiteral("没有已保存的工作区布局");
        return false;
    }
    return restoreWorkspace(defaultLayoutPath_, message);
}

bool ImageWorkspaceManager::resetToDefaultLayout(QString *message) {
    exitFocusMode();
    if (message) message->clear();
    closeAllImages(true);

    QStringList warnings;
    if (!defaultToolState_.isEmpty()) {
        if (shellStateRestore_) {
            if (!shellStateRestore_(defaultToolState_)) {
                warnings.append(QStringLiteral("默认工具停靠状态恢复失败"));
            }
        } else {
            warnings.append(QStringLiteral("没有工具停靠状态恢复回调"));
        }
    }
    // closeAllImages(true) leaves the image manager empty: the default layout
    // is a blank document well, matching a fresh start.

    QString summary = QStringLiteral("已恢复默认布局");
    if (!warnings.isEmpty()) {
        summary += QStringLiteral("；") + warnings.join(QStringLiteral("；"));
    }
    if (message) *message = summary;
    ct::logging::info("workspace", "恢复默认布局 images={}", entries_.size());
    return true;
}

void ImageWorkspaceManager::captureDefaultLayout() {
    defaultToolState_ =
        shellStateCapture_ ? shellStateCapture_() : QByteArray();
    ct::logging::info("workspace", "已捕获默认布局（空文档井）");
}

void ImageWorkspaceManager::setShellDockStateCallbacks(
    ShellStateCapture capture, ShellStateRestore restore) {
    shellStateCapture_ = std::move(capture);
    shellStateRestore_ = std::move(restore);
}

void ImageWorkspaceManager::notifyImagesChanged() {
    if (imagesChanged_) {
        imagesChanged_();
    }
}

bool ImageWorkspaceManager::fail(QString *error, const QString &message) {
    lastError_ = message;
    if (error) *error = message;
    ct::logging::error("workspace", "{}", message.toStdString());
    return false;
}

void ImageWorkspaceManager::setActiveImageChanged(
    std::function<void(const QString &)> callback) {
    activeChanged_ = std::move(callback);
}

void ImageWorkspaceManager::setImagesChanged(
    std::function<void()> callback) {
    imagesChanged_ = std::move(callback);
}

} // namespace ct
