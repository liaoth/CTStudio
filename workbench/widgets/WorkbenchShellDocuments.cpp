#include "WorkbenchShellImpl.h"

namespace workbench {

namespace {

QIcon pinIcon(bool filled, QColor color) {
    QPixmap image(16, 16);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    QPainterPath body;
    body.moveTo(5, 2);
    body.lineTo(11, 2);
    body.lineTo(10, 5);
    body.lineTo(12, 8);
    body.lineTo(12, 9);
    body.lineTo(4, 9);
    body.lineTo(4, 8);
    body.lineTo(6, 5);
    body.closeSubpath();
    painter.setPen(QPen(color, 1.2));
    painter.setBrush(filled ? QBrush(color) : Qt::NoBrush);
    painter.drawPath(body);
    painter.drawLine(QPointF(8, 9), QPointF(8, 14));
    return QIcon(image);
}

ads::CDockAreaWidget *centralDocumentArea(ads::CDockManager *manager) {
    if (!manager) return nullptr;
    for (auto *area : manager->openedDockAreas())
        if (area && area->dockContainer() == manager && !area->isAutoHide())
            return area;
    return nullptr;
}

} // namespace

void WorkbenchShell::observeDocuments(QObject *lifetime,
                                      DocumentEventHandler handler) {
    if (!lifetime || !handler) return;
    connect(this, &WorkbenchShell::documentOpened, lifetime,
            [handler](const QString &id) { handler(DocumentEvent::Opened, id); });
    connect(this, &WorkbenchShell::documentClosed, lifetime,
            [handler](const QString &id) { handler(DocumentEvent::Closed, id); });
    connect(this, &WorkbenchShell::activeDocumentChanged, lifetime,
            [handler](const QString &id) { handler(DocumentEvent::Activated, id); });
}

bool WorkbenchShell::addDocumentType(DocumentType type) {
    if (type.typeId.isEmpty() || !type.create || !type.save ||
        d_->types.contains(type.typeId)) {
        d_->registrationFailed = true;
        return false;
    }
    d_->types.insert(type.typeId, std::move(type));
    return true;
}

bool WorkbenchShell::addSettingsPage(const QString &id, const QString &title,
                                     SettingsPageFactory factory) {
    if (id.isEmpty() || !factory) {
        d_->registrationFailed = true;
        return false;
    }
    for (const auto &page : d_->settingsPages) {
        if (page.id == id) {
            d_->registrationFailed = true;
            return false;
        }
    }
    d_->settingsPages.append({id, title, std::move(factory)});
    return true;
}

void WorkbenchShell::decorateDocumentTab(ads::CDockWidget *dock) {
    if (!dock || !dock->tabWidget()) return;
    auto *tab = dock->tabWidget();
    auto *button = tab->findChild<QToolButton *>(QStringLiteral("workbenchPinButton"));
    if (!button) {
        button = new QToolButton(tab);
        button->setObjectName(QStringLiteral("workbenchPinButton"));
        button->setCheckable(true);
        button->setAutoRaise(true);
        button->setFocusPolicy(Qt::StrongFocus);
        button->setCursor(Qt::PointingHandCursor);
        button->setFixedSize(qRound(22 * d_->interfaceScale / 100.0),
                             qRound(22 * d_->interfaceScale / 100.0));
        button->setIconSize(QSize(14, 14));
        if (auto *layout = qobject_cast<QBoxLayout *>(tab->layout())) {
            layout->setContentsMargins(6, 0, 4, 0);
            layout->setSpacing(3);
            auto *close = tab->findChild<QAbstractButton *>(
                QStringLiteral("tabCloseButton"));
            const int closeIndex = close ? layout->indexOf(close) : -1;
            if (closeIndex >= 0) layout->insertWidget(closeIndex, button);
            else layout->addWidget(button);
        }
        if (auto *label = tab->findChild<QLabel *>(
                QStringLiteral("dockWidgetTabLabel"))) {
            label->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
            connect(dock, &QWidget::windowTitleChanged, label,
                    [tabPtr = QPointer(tab)](const QString &) {
                        if (tabPtr && tabPtr->parentWidget())
                            tabPtr->parentWidget()->updateGeometry();
                    });
        }
        connect(button, &QToolButton::toggled, this,
                [this, id = dock->objectName()](bool checked) {
                    setDocumentPinned(id, checked);
                });
        tab->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(tab, &QWidget::customContextMenuRequested, this,
                [this, tab = QPointer(tab), id = dock->objectName()](const QPoint &point) {
                    if (!tab) return;
                    const auto it = d_->documents.constFind(id);
                    if (it == d_->documents.cend() || !it->content) return;
                    QMenu menu(d_->window);
                    const auto type = d_->types.value(it->typeId);
                    if (type.populateContextMenu)
                        type.populateContextMenu(it->content, &menu);
                    if (!menu.actions().isEmpty()) menu.addSeparator();
                    menu.addAction(d_->pinnedIds.contains(id)
                                       ? tr("Unpin tab")
                                       : tr("Pin tab"),
                                   this, [this, id]() {
                                       setDocumentPinned(id, !isDocumentPinned(id));
                                   });
                    menu.addAction(tr("Focus active document"), this,
                                   [this, id]() {
                                       activateDocument(id);
                                       toggleDocumentFocus();
                                   });
                    menu.addAction(tr("Float window"), this,
                                   [this, id]() { floatDocument(id); });
                    menu.addAction(tr("Close"), this,
                                   [this, id]() { closeDocument(id); });
                    menu.exec(tab->mapToGlobal(point));
                });
    }
    button->setFixedSize(qRound(22 * d_->interfaceScale / 100.0),
                         qRound(22 * d_->interfaceScale / 100.0));
    const bool pinned = d_->pinnedIds.contains(dock->objectName());
    button->setAccessibleName(pinned ? tr("Unpin tab") : tr("Pin tab"));
    {
        const QSignalBlocker blocker(button);
        button->setChecked(pinned);
    }
    const QIcon configured = pinned ? d_->chromeIcons.pinFilled
                                    : d_->chromeIcons.pinRegular;
    button->setIcon(configured.isNull()
                        ? pinIcon(pinned, d_->appearance.accent())
                        : configured);
    button->setToolTip(pinned ? tr("Unpin tab") : tr("Pin tab"));
    tab->setProperty("pinned", pinned);
    if (tab->layout()) tab->layout()->activate();
    tab->updateGeometry();
    if (auto *bar = tab->parentWidget()) {
        if (bar->layout()) bar->layout()->activate();
        bar->updateGeometry();
    }
    if (auto *area = dock->dockAreaWidget()) {
        if (auto *titleBar = area->titleBar()) {
            if (auto *tabBar = titleBar->tabBar()) tabBar->updateGeometry();
            titleBar->updateGeometry();
        }
    }
}

bool WorkbenchShell::setDocumentPinned(const QString &instanceId, bool pinned) {
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock || it->dock->isClosed()) return false;
    if (pinned) {
        d_->pinnedIds.insert(instanceId);
        if (!d_->pinnedOrder.contains(instanceId)) d_->pinnedOrder.append(instanceId);
    } else {
        d_->pinnedIds.remove(instanceId);
        d_->pinnedOrder.removeAll(instanceId);
    }
    decorateDocumentTab(it->dock);
    if (auto *area = it->dock->dockAreaWidget()) {
        d_->reorderingPins = true;
        reorderPinnedTabs(area);
        d_->reorderingPins = false;
    }
    schedulePinnedReorder();
    return pinned;
}

bool WorkbenchShell::isDocumentPinned(const QString &instanceId) const {
    return d_->pinnedIds.contains(instanceId) && d_->documents.contains(instanceId);
}

QStringList WorkbenchShell::pinnedDocumentIds() const {
    QStringList ids;
    for (const auto &id : d_->pinnedOrder)
        if (d_->documents.contains(id)) ids.append(id);
    return ids;
}

void WorkbenchShell::syncPinnedOrderFromTabs(ads::CDockAreaWidget *area) {
    if (!area || d_->pinnedOrder.isEmpty()) return;
    QStringList visual;
    auto *bar = area->titleBar()->tabBar();
    for (int i = 0; i < bar->count(); ++i) {
        auto *tab = bar->tab(i);
        auto *dock = tab ? tab->dockWidget() : nullptr;
        if (dock && !dock->isClosed() && dock->dockAreaWidget() == area &&
            d_->pinnedIds.contains(dock->objectName()))
            visual.append(dock->objectName());
    }
    int index = 0;
    for (auto &id : d_->pinnedOrder) {
        auto it = d_->documents.find(id);
        if (it != d_->documents.end() && it->dock &&
            it->dock->dockAreaWidget() == area && index < visual.size())
            id = visual.at(index++);
    }
}

void WorkbenchShell::reorderPinnedTabs(ads::CDockAreaWidget *area) {
    if (!area || area->dockWidgetsCount() < 2) return;
    QList<ads::CDockWidget *> pins;
    for (const auto &id : d_->pinnedOrder) {
        auto it = d_->documents.find(id);
        if (it != d_->documents.end() && it->dock && !it->dock->isClosed() &&
            it->dock->dockAreaWidget() == area) pins.append(it->dock);
    }
    auto *current = area->currentDockWidget();
    for (int index = 0; index < pins.size(); ++index) {
        auto *dock = pins.at(index);
        if (!dock || dock->dockAreaWidget() != area ||
            area->dockWidget(index) == dock) continue;
        QObject::disconnect(dock->tabWidget(), nullptr,
                            area->titleBar()->tabBar(), nullptr);
        d_->inner->addDockWidgetTabToArea(dock, area, index);
        if (current && !current->isClosed() &&
            current->dockAreaWidget() == area)
            area->setCurrentDockWidget(current);
    }
}

void WorkbenchShell::schedulePinnedReorder() {
    if (d_->pinnedIds.isEmpty() || d_->reorderingPins || d_->pinReorderQueued)
        return;
    d_->pinReorderQueued = true;
    QTimer::singleShot(0, this, [this]() {
        d_->pinReorderQueued = false;
        if (d_->pinnedIds.isEmpty() || d_->reorderingPins ||
            d_->inner->isRestoringState()) return;
        QSet<ads::CDockAreaWidget *> areas;
        for (const auto &id : d_->pinnedOrder) {
            auto it = d_->documents.find(id);
            if (it == d_->documents.end() || !it->dock || it->dock->isClosed())
                continue;
            if (it->dock->tabWidget() &&
                it->dock->tabWidget()->dragState() != ads::DraggingInactive) {
                QTimer::singleShot(50, this,
                                   [this]() { schedulePinnedReorder(); });
                return;
            }
            if (auto *area = it->dock->dockAreaWidget()) areas.insert(area);
        }
        d_->reorderingPins = true;
        for (auto *area : areas) reorderPinnedTabs(area);
        d_->reorderingPins = false;
    });
}

bool WorkbenchShell::openDocument(const QString &typeId,
                                  const QString &instanceId,
                                  const QString &title,
                                  const QJsonObject &state) {
    if (instanceId.isEmpty() || d_->documents.contains(instanceId) ||
        !d_->types.contains(typeId)) {
        showStatus(tr("Cannot open document: invalid type or instance ID (%1 / %2)")
                       .arg(typeId, instanceId));
        return false;
    }
    auto *content = d_->types.value(typeId).create(state, d_->inner);
    if (!content) {
        showStatus(tr("Failed to create document: %1").arg(typeId));
        return false;
    }
    if (isDocumentFocused()) toggleDocumentFocus();
    attachDocument(typeId, instanceId, title, content);
    activateDocument(instanceId);
    emit documentOpened(instanceId);
    return true;
}

void WorkbenchShell::attachDocument(const QString &typeId, const QString &instanceId,
                                    const QString &title, QWidget *content) {
    auto *dock = new ads::CDockWidget(d_->inner, title);
    dock->setObjectName(instanceId);
    dock->setFeatures(dock->features()
                      | ads::CDockWidget::DockWidgetDeleteOnClose
                      | ads::CDockWidget::DockWidgetPinnable
                      | ads::CDockWidget::CustomCloseHandling);
    dock->setWidget(content, ads::CDockWidget::ForceNoScrollArea);
    decorateDocumentTab(dock);
    if (auto *target = centralDocumentArea(d_->inner))
        d_->inner->addDockWidget(ads::CenterDockWidgetArea, dock, target);
    else
        d_->inner->addDockWidget(ads::CenterDockWidgetArea, dock);
    decorateDocumentTab(dock);
    const auto generation = ++d_->nextGeneration;
    d_->documents.insert(instanceId,
                         {typeId, instanceId, generation, dock, content});
    connect(dock, &ads::CDockWidget::closeRequested, this,
            [this, instanceId]() { closeDocument(instanceId); });
    connect(dock, &ads::CDockWidget::closed, this,
            [this, instanceId]() {
                const bool wasActive = d_->activeDocument &&
                                       d_->activeDocument->objectName() == instanceId;
                d_->documents.remove(instanceId);
                d_->pinnedIds.remove(instanceId);
                d_->pinnedOrder.removeAll(instanceId);
                if (wasActive) {
                    d_->activeDocument.clear();
                    const QString nextId = activeDocumentId();
                    auto next = d_->documents.constFind(nextId);
                    if (next != d_->documents.cend()) d_->activeDocument = next->dock;
                    emit activeDocumentChanged(nextId);
                }
                emit documentClosed(instanceId);
            });
    connect(dock, &QObject::destroyed, this, [this, instanceId, generation]() {
        auto it = d_->documents.find(instanceId);
        if (it != d_->documents.end() && it->generation == generation)
            d_->documents.erase(it);
    });
}

QWidget *WorkbenchShell::documentWidget(const QString &instanceId) const {
    const auto it = d_->documents.constFind(instanceId);
    return it == d_->documents.cend() ? nullptr : it->content.data();
}

QString WorkbenchShell::activeDocumentId() const {
    if (d_->activeDocument && !d_->activeDocument->isClosed() &&
        d_->documents.contains(d_->activeDocument->objectName()))
        return d_->activeDocument->objectName();
    if (auto *dock = d_->inner->focusedDockWidget(); dock &&
        d_->documents.contains(dock->objectName())) return dock->objectName();
    for (auto *area : d_->inner->openedDockAreas()) {
        auto *dock = area ? area->currentDockWidget() : nullptr;
        if (dock && !dock->isClosed() &&
            d_->documents.contains(dock->objectName())) return dock->objectName();
    }
    for (const auto &id : documentIds()) {
        const auto it = d_->documents.constFind(id);
        if (it != d_->documents.cend() && it->dock && !it->dock->isClosed())
            return id;
    }
    return {};
}

int WorkbenchShell::documentAreaCount() const {
    return d_->inner->openedDockAreas().size();
}

QSize WorkbenchShell::documentPaneSize(const QString &instanceId) const {
    const auto it = d_->documents.constFind(instanceId);
    auto *area = it != d_->documents.cend() && it->dock
                     ? it->dock->dockAreaWidget()
                     : nullptr;
    return area ? area->size() : QSize();
}

bool WorkbenchShell::setDocumentTitle(const QString &instanceId,
                                      const QString &title) {
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock) return false;
    it->dock->setWindowTitle(title);
    if (activeDocumentId() == instanceId)
        emit activeDocumentChanged(instanceId);
    return true;
}

bool WorkbenchShell::toggleDocumentFocus() {
    if (!d_->focusDockState.isEmpty()) {
        for (const auto &area : d_->hiddenFocusAreas) if (area) area->show();
        d_->hiddenFocusAreas.clear();
        const auto saved = std::exchange(d_->focusDockState, QByteArray());
        const auto id = std::exchange(d_->focusedDocumentId, QString());
        d_->inner->restoreState(saved);
        if (!id.isEmpty()) activateDocument(id);
        return false;
    }
    const QString id = activeDocumentId();
    const auto it = d_->documents.constFind(id);
    if (it == d_->documents.cend() || !it->dock || it->dock->isInFloatingContainer())
        return false;
    auto *focusedArea = it->dock->dockAreaWidget();
    if (!focusedArea || d_->inner->openedDockAreas().size() < 2) return false;
    d_->focusDockState = d_->inner->saveState();
    d_->focusedDocumentId = id;
    for (auto *area : d_->inner->openedDockAreas()) {
        if (area && area != focusedArea && area->dockContainer() == d_->inner) {
            d_->hiddenFocusAreas.append(area);
            area->hide();
        }
    }
    activateDocument(id);
    return true;
}

bool WorkbenchShell::isDocumentFocused() const {
    return !d_->focusDockState.isEmpty();
}

void WorkbenchShell::attachActionToShellWindows(QAction *action) {
    if (!action) return;
    action->setShortcutContext(Qt::WindowShortcut);
    if (d_->window && !d_->window->actions().contains(action)) {
        d_->window->addAction(action);
    }
    for (auto *manager : {d_->outer, d_->inner}) {
        if (!manager) continue;
        for (auto *floating : manager->floatingWidgets()) {
            if (floating && !floating->actions().contains(action)) {
                floating->addAction(action);
            }
        }
    }
}

void WorkbenchShell::attachAllCommandsToFloatingWindow(
    ads::CFloatingDockContainer *floating) {
    if (!floating) return;
    floating->setAcceptDrops(true);
    for (const auto &cmd : d_->commands.commands()) {
        if (cmd.action && !floating->actions().contains(cmd.action)) {
            cmd.action->setShortcutContext(Qt::WindowShortcut);
            floating->addAction(cmd.action);
        }
    }
}

void WorkbenchShell::setDocumentHostAddAction(QAction *action) {
    if (!d_->documentHost) return;
    auto *button = d_->documentHost->addButton();
    QObject::disconnect(button, nullptr, d_->search, nullptr);
    if (action) {
        button->setDefaultAction(action);
    }
}

void WorkbenchShell::setCloseHandler(std::function<bool()> handler) {
    d_->closeHandler = std::move(handler);
}

void WorkbenchShell::setDocumentCloseGuard(DocumentCloseGuard guard) {
    d_->documentCloseGuard = std::move(guard);
}

void WorkbenchShell::requestClosePrecheck(const QStringList &instanceIds,
                                          DocumentCloseReason reason,
                                          std::function<void(bool proceed)> done) {
    QStringList validIds;
    QSet<QString> seen;
    for (const auto &id : instanceIds) {
        if (!id.isEmpty() && !seen.contains(id) &&
            d_->documents.contains(id) && d_->documents.value(id).dock) {
            seen.insert(id);
            validIds.append(id);
        }
    }
    // P1-22: Copy guard BEFORE invoking so mutating documentCloseGuard inside callback is safe!
    auto guard = d_->documentCloseGuard;
    if (validIds.isEmpty() || !guard) {
        if (done) done(true);
        return;
    }
    if (d_->closeGuardInFlight) {
        if (done) done(false);
        return;
    }
    d_->closeGuardInFlight = true;
    struct GuardToken {
        QPointer<WorkbenchShell> shell;
        std::function<void(bool)> done;
        std::atomic<bool> completed{false};
        ~GuardToken() {
            if (!completed.exchange(true, std::memory_order_acq_rel) && shell) {
                shell->d_->closeGuardInFlight = false;
                auto cb = std::move(done);
                if (cb) cb(false);
            }
        }
    };
    auto token = std::make_shared<GuardToken>();
    token->shell = this;
    token->done = std::move(done);

    DocumentCloseRequest req;
    req.documentIds = std::move(validIds);
    req.reason = reason;
    guard(req, [token](bool proceed) {
        if (token->completed.exchange(true, std::memory_order_acq_rel)) return;
        auto cb = std::move(token->done);
        if (!token->shell) return;
        token->shell->d_->closeGuardInFlight = false;
        if (cb) cb(proceed);
    });
}

void WorkbenchShell::forceCloseDocumentNow(const QString &instanceId) {
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock) return;
    const bool prevBypass = d_->bypassFloatingCloseCheck;
    d_->bypassFloatingCloseCheck = true;
    auto restoreBypass = qScopeGuard([this, prevBypass]() {
        d_->bypassFloatingCloseCheck = prevBypass;
    });
    it->dock->setFeature(ads::CDockWidget::CustomCloseHandling, false);
    it->dock->closeDockWidget();
}

QStringList WorkbenchShell::documentIds() const {
    QStringList ids;
    for (auto it = d_->documents.cbegin(); it != d_->documents.cend(); ++it)
        if (it->dock) ids.append(it.key());
    ids.sort();
    return ids;
}

void WorkbenchShell::closeDocument(const QString &instanceId,
                                   std::function<void(bool closed)> done) {
    closeDocuments(QStringList{instanceId}, DocumentCloseReason::SingleDocument, std::move(done));
}

void WorkbenchShell::closeDocuments(const QStringList &instanceIds,
                                    DocumentCloseReason reason,
                                    std::function<void(bool closed)> done) {
    QStringList validIds;
    QSet<QString> seen;
    for (const auto &id : instanceIds) {
        if (!id.isEmpty() && !seen.contains(id) &&
            d_->documents.contains(id) && d_->documents.value(id).dock) {
            seen.insert(id);
            validIds.append(id);
        }
    }
    if (validIds.isEmpty()) {
        if (done) done(false);
        return;
    }
    QPointer<WorkbenchShell> self(this);
    requestClosePrecheck(validIds, reason,
                         [this, self, validIds, done = std::move(done)](bool proceed) {
                             if (!self) return;
                             if (!proceed) {
                                 if (done) done(false);
                                 return;
                             }
                             if (isDocumentFocused()) toggleDocumentFocus();
                             bool anyClosed = false;
                             for (const auto &id : validIds) {
                                 if (d_->documents.contains(id) && d_->documents.value(id).dock) {
                                     forceCloseDocumentNow(id);
                                     anyClosed = true;
                                 }
                             }
                             if (done) done(anyClosed);
                         });
}

bool WorkbenchShell::activateDocument(const QString &instanceId) {
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock) return false;
    if (it->dock->isClosed()) it->dock->toggleView(true);
    it->dock->setAsCurrentTab();
    d_->activeDocument = it->dock;
    d_->inner->setDockWidgetFocused(it->dock);
    if (d_->focus) d_->focus->focusArea(it->dock->dockAreaWidget());
    emit activeDocumentChanged(instanceId);
    return true;
}

bool WorkbenchShell::floatDocument(const QString &instanceId) {
    if (isDocumentFocused()) toggleDocumentFocus();
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock) return false;
    if (!d_->inner->addDockWidgetFloating(it->dock)) return false;
    return activateDocument(instanceId);
}

bool WorkbenchShell::dockDocument(const QString &instanceId) {
    if (isDocumentFocused()) toggleDocumentFocus();
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock) return false;
    auto *target = centralDocumentArea(d_->inner);
    if (target)
        d_->inner->addDockWidget(ads::CenterDockWidgetArea, it->dock, target);
    else
        d_->inner->addDockWidget(ads::CenterDockWidgetArea, it->dock);
    return activateDocument(instanceId);
}

bool WorkbenchShell::splitDocument(const QString &instanceId,
                                   Qt::Orientation orientation) {
    if (isDocumentFocused()) toggleDocumentFocus();
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock) return false;
    auto *dock = it->dock.data();
    auto *target = dock->dockAreaWidget();
    if (!target || dock->isInFloatingContainer()) return false;
    if (target->dockWidgetsCount() < 2) {
        target = nullptr;
        for (auto *area : d_->inner->openedDockAreas()) {
            if (area != dock->dockAreaWidget() && area &&
                area->dockContainer() == d_->inner) {
                target = area;
                break;
            }
        }
        if (!target) return false;
    }
    QString targetId;
    for (auto *candidate : target->dockWidgets()) {
        if (candidate && candidate != dock) {
            targetId = candidate->objectName();
            break;
        }
    }
    if (targetId.isEmpty()) return false;
    return splitDocumentRelative(instanceId, targetId, orientation);
}

bool WorkbenchShell::splitDocumentRelative(const QString &instanceId,
                                           const QString &targetId,
                                           Qt::Orientation orientation) {
    if (isDocumentFocused()) toggleDocumentFocus();
    auto it = d_->documents.find(instanceId);
    auto targetIt = d_->documents.find(targetId);
    if (it == d_->documents.end() || targetIt == d_->documents.end() ||
        !it->dock || !targetIt->dock || instanceId == targetId) return false;
    auto *dock = it->dock.data();
    auto *target = targetIt->dock->dockAreaWidget();
    if (!target || dock->isInFloatingContainer() ||
        targetIt->dock->isInFloatingContainer()) return false;
    const auto prior = captureSiblingSizes(target);
    const auto area = orientation == Qt::Horizontal
                          ? ads::RightDockWidgetArea
                          : ads::BottomDockWidgetArea;
    auto *created = d_->inner->addDockWidget(area, dock, target);
    if (!created) return false;
    auto equalize = [target = QPointer(target), created = QPointer(created),
                     prior]() {
        workbench::equalizeSplitPair(target, created, prior);
    };
    equalize();
    QTimer::singleShot(0, this, equalize);
    return activateDocument(instanceId);
}

void WorkbenchShell::setupRibbonCollapse() {
    auto *ribbon = d_->window ? d_->window->ribbonBar() : nullptr;
    if (!ribbon) return;
    ribbon->setTabDoubleClickToMinimumMode(true);
    auto *rightGroup = ribbon->activeRightButtonGroup();
    if (rightGroup) {
        rightGroup->setObjectName(QStringLiteral("RibbonRightButtonGroup"));
        rightGroup->setIconSize(QSize(14, 14));
        d_->ribbonCollapseAction = new QAction(this);
        d_->ribbonCollapseAction->setObjectName(QStringLiteral("RibbonCollapseAction"));
        connect(d_->ribbonCollapseAction, &QAction::triggered, this, [this]() {
            setRibbonCollapsed(!isRibbonCollapsed());
        });
        rightGroup->addAction(d_->ribbonCollapseAction);
        if (auto *btn = rightGroup->widgetForAction(d_->ribbonCollapseAction)) {
            btn->setObjectName(QStringLiteral("RibbonCollapseButton"));
            btn->setFixedSize(26, 24);
            btn->setCursor(Qt::PointingHandCursor);
#if SARIBBON_USE_3RDPARTY_FRAMELESSHELPER
            if (d_->window) {
                d_->window->setFramelessHitTestVisible(rightGroup, true);
                d_->window->setFramelessHitTestVisible(btn, true);
            }
#endif
        }
    }

    d_->ribbonCollapseShortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+F1")), d_->window);
    d_->ribbonCollapseShortcut->setContext(Qt::WindowShortcut);
    connect(d_->ribbonCollapseShortcut, &QShortcut::activated, this, [this]() {
        setRibbonCollapsed(!isRibbonCollapsed());
    });

    connect(ribbon, &SARibbonBar::ribbonModeChanged, this, [this](SARibbonBar::RibbonMode mode) {
        const bool collapsed = (mode == SARibbonBar::MinimumRibbonMode);
        d_->settings.setValue(QStringLiteral("shell"), QStringLiteral("ribbonCollapsed"), collapsed);
        syncRibbonCollapseUi();
        emit ribbonCollapsedChanged(collapsed);
    });

    const bool savedCollapsed =
        d_->settings.value(QStringLiteral("shell"), QStringLiteral("ribbonCollapsed"), false).toBool();
    if (savedCollapsed) {
        ribbon->setMinimumMode(true);
    }
    syncRibbonCollapseUi();
}

void WorkbenchShell::syncRibbonCollapseUi() {
    if (!d_->ribbonCollapseAction) return;
    const bool collapsed = isRibbonCollapsed();
    QIcon icon = collapsed ? d_->chromeIcons.ribbonExpand : d_->chromeIcons.ribbonCollapse;
    if (icon.isNull() && d_->window) {
        icon = d_->window->style()->standardIcon(
            collapsed ? QStyle::SP_TitleBarUnshadeButton : QStyle::SP_TitleBarShadeButton);
    }
    d_->ribbonCollapseAction->setIcon(icon);
    d_->ribbonCollapseAction->setText(collapsed ? tr("Expand the Ribbon") : tr("Collapse the Ribbon"));
    d_->ribbonCollapseAction->setToolTip(
        collapsed ? tr("Expand the Ribbon (Ctrl+F1)") : tr("Collapse the Ribbon (Ctrl+F1)"));
}

void WorkbenchShell::setRibbonCollapsed(bool collapsed) {
    auto *ribbon = d_->window ? d_->window->ribbonBar() : nullptr;
    if (!ribbon) return;
    if (ribbon->isMinimumMode() == collapsed) {
        syncRibbonCollapseUi();
        return;
    }
    ribbon->setMinimumMode(collapsed);
}

bool WorkbenchShell::isRibbonCollapsed() const {
    auto *ribbon = d_->window ? d_->window->ribbonBar() : nullptr;
    return ribbon && ribbon->isMinimumMode();
}

} // namespace workbench
