#include "WorkbenchShellImpl.h"

#include <QAbstractItemView>

namespace workbench {

void WorkbenchShell::setActiveDocumentDock(ads::CDockWidget *dock) {
    if (d_->activatingDocument || !dock || dock->isClosed()) return;
    const QString id = dock->objectName();
    if (!d_->documents.contains(id)) return;
    if (d_->activeDocument == dock) {
        if (d_->focus) d_->focus->focusArea(dock->dockAreaWidget());
        return;
    }
    d_->activatingDocument = true;
    d_->activeDocument = dock;
    if (d_->inner && d_->inner->focusedDockWidget() != dock) {
        d_->inner->setDockWidgetFocused(dock);
    }
    if (d_->focus && dock->dockAreaWidget()) {
        d_->focus->focusArea(dock->dockAreaWidget());
    }
    d_->activatingDocument = false;
    emit activeDocumentChanged(id);
}

void WorkbenchShell::setChromeIcons(const ChromeIcons &icons) {
    d_->chromeIcons = icons;
    if (!icons.application.isNull()) {
        d_->window->setWindowIcon(icons.application);
        d_->applicationIcon->setPixmap(icons.application.pixmap(QSize(24, 24)));
    }
    if (!icons.search.isNull()) d_->searchButton->setIcon(icons.search);
    if (d_->documentHost && !icons.addDocument.isNull())
        d_->documentHost->addButton()->setIcon(icons.addDocument);
    for (const auto &document : d_->documents)
        if (document.dock) decorateDocumentTab(document.dock);
    syncRibbonCollapseUi();
}

void WorkbenchShell::setInterfaceScale(int percent) {
    const int clamped = qBound(75, percent, 150);
    const bool scaleChanged = (clamped != d_->interfaceScale);
    d_->interfaceScale = clamped;
    const qreal scale = d_->interfaceScale / 100.0;
    auto *ribbon = d_->window->ribbonBar();
    const int fontH = qMax(ribbon->fontMetrics().height(),
                           QApplication::fontMetrics().height());
    ribbon->setTitleBarHeight(qMax(qRound(36 * scale), fontH + 12));
    ribbon->setTabBarHeight(qMax(qRound(27 * scale), fontH + 6));
    ribbon->setPanelTitleHeight(qMax(20, fontH + 4));
    ribbon->setCategoryHeight(qMax(94, 3 * fontH + 36));
    ribbon->updateRibbonGeometry();
    if (auto *buttons = d_->window->windowButtonBar()) {
        buttons->setButtonWidthStretch(1, 1, 1);
        buttons->setWindowButtonWidth(qRound(35 * scale));
    }
    d_->titleQuickBar->setIconSize(QSize(qRound(16 * scale),
                                        qRound(16 * scale)));
    d_->window->statusBar()->setFixedHeight(qMax(qRound(34 * scale), fontH + 10));
    if (auto *pill = d_->statusPills.value(QStringLiteral("active")).container) {
        pill->setMinimumWidth(qRound(140 * scale));
        pill->setMaximumWidth(qRound(280 * scale));
    }
    if (auto *pill = d_->statusPills.value(QStringLiteral("count")).container) {
        pill->setMinimumWidth(qRound(56 * scale));
    }
    if (scaleChanged) {
        for (const auto &document : d_->documents) {
            if (document.dock) decorateDocumentTab(document.dock);
        }
    }
    layoutTitleSearch();
}

bool WorkbenchShell::eventFilter(QObject *watched, QEvent *event) {
    auto *widget = qobject_cast<QWidget *>(watched);
    auto *tab = qobject_cast<ads::CDockWidgetTab *>(widget);
    auto *autoTab = qobject_cast<ads::CAutoHideTab *>(widget);
    ads::CDockWidget *dock = tab ? tab->dockWidget() : autoTab ? autoTab->dockWidget() : nullptr;
    const bool ownsDock = dock && (dock->dockManager() == d_->outer || dock->dockManager() == d_->inner);
    bool belongs = widget && (widget == d_->window || d_->window->isAncestorOf(widget));
    for (auto *parent = widget; parent && !belongs; parent = parent->parentWidget()) {
        if (auto *parentDock = qobject_cast<ads::CDockWidget *>(parent))
            belongs = parentDock->dockManager() == d_->outer || parentDock->dockManager() == d_->inner;
    }
    if (!belongs && !ownsDock) return false;
    if (event->type() == QEvent::Show && widget) {
        if (qobject_cast<QAbstractButton *>(widget) && qobject_cast<ads::CDockAreaTitleBar *>(widget->parentWidget()))
            widget->setFocusPolicy(Qt::StrongFocus);
    }
    auto setUiKeyboardFocus = [](QWidget *target, bool value) {
        if (!target || target->property("uiKeyboardFocus").toBool() == value) return;
        target->setProperty("uiKeyboardFocus", value);
        if (target->style()) {
            target->style()->unpolish(target);
            target->style()->polish(target);
        }
        target->update();
    };
    const QEvent::Type evType = event->type();
    if (ownsDock) {
        if (evType == QEvent::Show) {
            widget->setFocusPolicy(Qt::StrongFocus);
            widget->setAccessibleName(dock->windowTitle());
            widget->setToolTip(dock->windowTitle() + QCoreApplication::translate("workbench::WorkbenchShell", " (Arrow keys to switch, Enter to open, Shift+F10 for menu)"));
        }
        auto state = [widget](const char *name, bool value) {
            if (widget->property(name).toBool() == value) return;
            widget->setProperty(name, value);
            widget->style()->unpolish(widget); widget->style()->polish(widget); widget->update();
        };
        if (evType == QEvent::MouseButtonPress)
            state("uiPressed", static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton);
        if (evType == QEvent::MouseButtonRelease || evType == QEvent::Hide || evType == QEvent::UngrabMouse)
            state("uiPressed", false);
        if (evType == QEvent::FocusIn) {
            const auto reason = static_cast<QFocusEvent *>(event)->reason();
            state("uiKeyboardFocus",
                  reason == Qt::TabFocusReason ||
                      reason == Qt::BacktabFocusReason ||
                      reason == Qt::ShortcutFocusReason);
        }
        if (evType == QEvent::FocusOut) state("uiKeyboardFocus", false);
    } else if (widget && (evType == QEvent::MouseButtonPress ||
                          evType == QEvent::FocusIn ||
                          evType == QEvent::FocusOut)) {
        if (qobject_cast<QAbstractButton *>(widget) ||
            qobject_cast<QTabBar *>(widget) ||
            qobject_cast<QAbstractItemView *>(widget)) {
            if (evType == QEvent::MouseButtonPress) {
                setUiKeyboardFocus(widget, false);
            } else if (evType == QEvent::FocusIn) {
                const auto reason = static_cast<QFocusEvent *>(event)->reason();
                setUiKeyboardFocus(widget,
                                   reason == Qt::TabFocusReason ||
                                       reason == Qt::BacktabFocusReason ||
                                       reason == Qt::ShortcutFocusReason);
            } else {
                setUiKeyboardFocus(widget, false);
            }
        } else if (evType == QEvent::MouseButtonPress) {
            if (auto *view = qobject_cast<QAbstractItemView *>(widget->parentWidget());
                view && view->viewport() == widget) {
                setUiKeyboardFocus(view, false);
            }
        }
    }
    if (event->type() == QEvent::ShortcutOverride) {
        if (widget && (qobject_cast<QDialog *>(widget->window()) ||
                       widget->window()->windowType() == Qt::Popup)) return false;
        auto *key = static_cast<QKeyEvent *>(event);
        if (key->key() == Qt::Key_Escape) {
            if (d_->search && (watched == d_->search || (widget && d_->search->isAncestorOf(widget)))) {
                event->accept();
                return true;
            }
            for (auto *parent = widget; parent; parent = parent->parentWidget()) {
                if (auto *flyout = qobject_cast<ads::CAutoHideDockContainer *>(parent)) {
                    if (!flyout->isHidden()) {
                        event->accept();
                        return true;
                    }
                }
            }
        }
    }
    if (event->type() == QEvent::KeyPress) {
        // Modal dialogs and popup menus own their key handling, even when their
        // QObject parent is inside an auto-hide panel.
        if (widget && (qobject_cast<QDialog *>(widget->window()) ||
                       widget->window()->windowType() == Qt::Popup)) return false;
        auto *key = static_cast<QKeyEvent *>(event);
        if (key->key() == Qt::Key_Escape && d_->search &&
            (watched == d_->search || (widget && d_->search->isAncestorOf(widget)))) {
            d_->search->clear();
            if (d_->window && d_->window->ribbonBar()) {
                d_->window->ribbonBar()->setFocus();
            }
            layoutTitleSearch();
            return true;
        }
        if (key->key() == Qt::Key_F6 && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier))) {
            QList<ads::CDockWidgetTab *> tabs;
            for (auto *manager : {d_->inner, d_->outer})
                for (int areaIndex = 0; areaIndex < manager->dockAreaCount(); ++areaIndex) {
                    auto *area = manager->dockArea(areaIndex);
                    auto *current = area->currentDockWidget();
                    if (current && current != d_->hostDock && !current->isClosed() && area->isVisible())
                        tabs.append(current->tabWidget());
                }
            int index = -1;
            for (int i = 0; i < tabs.size(); ++i)
                if (tabs[i] == widget || tabs[i]->dockAreaWidget()->isAncestorOf(widget)) index = i;
            if (!tabs.isEmpty()) {
                auto *target=tabs[(index + (key->modifiers() & Qt::ShiftModifier ? tabs.size()-1 : 1) + tabs.size()) % tabs.size()];
                if (target->window() != widget->window()) {
                    target->window()->raise(); target->window()->activateWindow();
                    QTimer::singleShot(0,target,[target]() { target->setFocus(Qt::TabFocusReason); });
                } else target->setFocus(Qt::TabFocusReason);
            }
            return true;
        }
        if (ownsDock && (key->key() == Qt::Key_Menu || (key->key() == Qt::Key_F10 && key->modifiers() == Qt::ShiftModifier))) {
            QContextMenuEvent menu(QContextMenuEvent::Keyboard, widget->rect().center(), widget->mapToGlobal(widget->rect().center()));
            QApplication::sendEvent(widget, &menu); return true;
        }
        if (ownsDock && (key->key() == Qt::Key_Left || key->key() == Qt::Key_Right || key->key() == Qt::Key_Home || key->key() == Qt::Key_End)) {
            QList<QWidget *> siblings;
            if (tab && tab->dockAreaWidget()) {
                for (auto *item : tab->dockAreaWidget()->dockWidgets())
                    if (!item->isClosed()) siblings.append(item->tabWidget());
            } else if (autoTab && autoTab->parentWidget()) {
                for (auto *item : autoTab->parentWidget()->findChildren<ads::CAutoHideTab *>())
                    if (item->isVisible()) siblings.append(item);
            }
            if (!siblings.isEmpty()) {
                int i = siblings.indexOf(widget);
                i = key->key() == Qt::Key_Home ? 0 : key->key() == Qt::Key_End ? siblings.size()-1
                    : (i + (key->key() == Qt::Key_Left ? siblings.size()-1 : 1)) % siblings.size();
                if (auto *next = qobject_cast<ads::CDockWidgetTab *>(siblings[i])) next->dockWidget()->setAsCurrentTab();
                siblings[i]->setFocus(Qt::TabFocusReason);
            }
            return true;
        }
        if (ownsDock && (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter || key->key() == Qt::Key_Space)) {
            if (autoTab && dock->autoHideDockContainer()) dock->autoHideDockContainer()->collapseView(false);
            else if (tab) dock->setAsCurrentTab();
            if (auto *content = dock->widget()) {
                auto *next = content->nextInFocusChain();
                while (next != content && (!next->isVisible() || !next->isEnabled() || !(next->focusPolicy() & Qt::TabFocus))) next = next->nextInFocusChain();
                next->setFocus(Qt::TabFocusReason);
            }
            return true;
        }
        if (key->key() == Qt::Key_Escape) {
            auto *parent = widget;
            while (parent) {
                if (auto *flyout = qobject_cast<ads::CAutoHideDockContainer *>(parent)) {
                    auto *returnTab = flyout->autoHideTab();
                    flyout->collapseView(true);
                    returnTab->setFocus(Qt::TabFocusReason); return true;
                }
                parent = parent->parentWidget();
            }
        }
    }

    if (watched == d_->progressCapsule && event->type() == QEvent::MouseButtonRelease) {
        auto *me = static_cast<QMouseEvent *>(event);
        if (me->button() == Qt::LeftButton) {
            toggleProgressPopup();
            return true;
        }
    }
    if (d_->fileDropHandler &&
        (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove ||
         event->type() == QEvent::Drop)) {
        auto *w = qobject_cast<QWidget *>(watched);
        auto *fc = (w && w->window()) ? qobject_cast<ads::CFloatingDockContainer *>(w->window()) : nullptr;
        const bool ownsFloating = fc && fc->dockContainer() &&
                                  (fc->dockContainer()->dockManager() == d_->outer ||
                                   fc->dockContainer()->dockManager() == d_->inner);
        const bool inShell =
            w && d_->window && (w == d_->window || d_->window->isAncestorOf(w) || ownsFloating);
        if (inShell) {
            if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove) {
                auto *de = static_cast<QDragMoveEvent *>(event);
                if (de->mimeData() && de->mimeData()->hasUrls()) {
                    bool hasLocalFile = false;
                    for (const QUrl &u : de->mimeData()->urls()) {
                        if (u.isLocalFile() && QFileInfo(u.toLocalFile()).isFile()) {
                            hasLocalFile = true;
                            break;
                        }
                    }
                    if (hasLocalFile) {
                        de->acceptProposedAction();
                        return true;
                    }
                }
            } else if (event->type() == QEvent::Drop) {
                auto *de = static_cast<QDropEvent *>(event);
                if (de->mimeData() && de->mimeData()->hasUrls()) {
                    QStringList paths;
                    for (const QUrl &u : de->mimeData()->urls()) {
                        if (u.isLocalFile()) {
                            const QString p = u.toLocalFile();
                            if (QFileInfo(p).isFile()) paths.append(p);
                        }
                    }
                    if (!paths.isEmpty()) {
                        de->acceptProposedAction();
                        QTimer::singleShot(0, this, [this, paths]() {
                            if (d_->fileDropHandler) d_->fileDropHandler(paths);
                        });
                        return true;
                    }
                }
            }
        }
    }
    if (watched == d_->search && event->type() == QEvent::FocusOut)
        QTimer::singleShot(0, this, [this]() { layoutTitleSearch(); });
    if (watched == d_->window && event->type() == QEvent::Show) {
        QTimer::singleShot(0, this, [this]() {
            const QColor color(d_->appearance.isDark() ? "#F1F5F9" : "#0F172A");
            for (auto *button : d_->window->findChildren<SARibbonSystemToolButton *>())
                button->setGlyphColor(color);
        });
    }
    if (event->type() == QEvent::MouseButtonDblClick) {
        if (auto *dblTab = qobject_cast<ads::CDockWidgetTab *>(watched)) {
            if (auto *dblDock = dblTab->dockWidget(); dblDock && d_->documents.contains(dblDock->objectName())) {
                activateDocument(dblDock->objectName());
                toggleDocumentFocus();
                return true;
            }
        }
    }
    if (watched == d_->ribbon && event->type() == QEvent::Resize)
        layoutTitleSearch();
    if (d_->titleRightWidget && watched == d_->titleRightWidget &&
        event->type() == QEvent::LayoutRequest && !d_->titleLayoutPending) {
        d_->titleLayoutPending = true;
        QTimer::singleShot(0, this, [this]() {
            d_->titleLayoutPending = false;
            layoutTitleSearch();
        });
    }
    if (watched == d_->window && event->type() == QEvent::Close &&
        d_->closeHandler && !d_->closeHandler()) {
        event->ignore();
        return true;
    }
    if (event->type() == QEvent::Close && !d_->bypassFloatingCloseCheck) {
        if (auto *floating = qobject_cast<ads::CFloatingDockContainer *>(watched)) {
            if (floating->dockContainer() &&
                floating->dockContainer()->dockManager() == d_->inner) {
                QStringList ids;
                for (auto *dw : floating->dockContainer()->openedDockWidgets()) {
                    if (dw && d_->documents.contains(dw->objectName())) {
                        ids.append(dw->objectName());
                    }
                }
                if (!ids.isEmpty()) {
                    event->ignore();
                    closeDocuments(ids, DocumentCloseReason::FloatingWindow);
                    return true;
                }
            }
        }
    }
    if (event->type() == QEvent::Resize || event->type() == QEvent::LayoutRequest || event->type() == QEvent::Show) {
        ads::CDockAreaTitleBar *titleBar = qobject_cast<ads::CDockAreaTitleBar *>(watched);
        ads::CDockAreaTabBar *tabBar = titleBar ? titleBar->tabBar()
                                                : qobject_cast<ads::CDockAreaTabBar *>(watched);
        if (tabBar && !titleBar) {
            titleBar = qobject_cast<ads::CDockAreaTitleBar *>(tabBar->parentWidget());
        }
        ads::CDockWidget *firstDoc = (tabBar && tabBar->count() > 0 && tabBar->tab(0))
            ? tabBar->tab(0)->dockWidget() : nullptr;
        const bool isDocArea = firstDoc && firstDoc->dockManager() == d_->inner;
        if (tabBar && titleBar && isDocArea) {
            int availW = titleBar->width();
            for (auto *btn : titleBar->findChildren<QAbstractButton *>(QString(), Qt::FindDirectChildrenOnly)) {
                if (!btn->isHidden()) availW -= qMax(btn->width(), btn->sizeHint().width());
            }
            availW -= 8;
            if (availW > 20) {
                struct Entry { ads::CDockWidgetTab *tab; QLabel *label; int idealLabelW; };
                QList<Entry> entries;
                int totalIdeal = 0;
                int totalOverhead = 0;
                for (int i = 0; i < tabBar->count(); ++i) {
                    auto *t = tabBar->tab(i);
                    if (!t || t->isHidden()) continue;
                    auto *lbl = t->findChild<QLabel *>(QStringLiteral("dockWidgetTabLabel"));
                    if (!lbl) continue;
                    lbl->ensurePolished();
                    const QFontMetrics fm(lbl->font());
                    const QString fullText = t->dockWidget() ? t->dockWidget()->windowTitle() : lbl->text();
                    const int idealLbl = qMax(fm.horizontalAdvance(fullText),
                                              fm.boundingRect(fullText).width()) + 8;
                    int overhead = 16;
                    if (auto *ly = t->layout()) {
                        const auto m = ly->contentsMargins();
                        overhead = m.left() + m.right() + qMax(0, ly->spacing()) * 2 + 8;
                    }
                    for (auto *btn : t->findChildren<QAbstractButton *>()) {
                        if (!btn->isHidden()) {
                            overhead += qMax(btn->width(), btn->sizeHint().width());
                        }
                    }
                    entries.append({t, lbl, idealLbl});
                    totalIdeal += idealLbl + overhead;
                    totalOverhead += overhead;
                }
                if (!entries.isEmpty()) {
                    const bool fitsAll = (totalIdeal <= availW);
                    const int perTabBudget = qMax(0, (availW - totalOverhead) / static_cast<int>(entries.size()));
                    bool anyChanged = false;
                    for (const auto &e : entries) {
                        const int targetMin = fitsAll
                            ? qMin(e.idealLabelW, 180)
                            : qMin(e.idealLabelW, perTabBudget);
                        if (e.label->minimumWidth() != targetMin) {
                            e.label->setMinimumWidth(targetMin);
                            e.tab->updateGeometry();
                            anyChanged = true;
                        }
                    }
                    if (anyChanged) {
                        tabBar->updateGeometry();
                        titleBar->updateGeometry();
                    }
                }
            }
        }
    }
    if (event->type() == QEvent::MouseButtonRelease) {
        if (auto *relTab = qobject_cast<ads::CDockWidgetTab *>(watched)) {
            QTimer::singleShot(0, this, [this, area = QPointer(relTab->dockAreaWidget())]() {
                if (area) syncPinnedOrderFromTabs(area);
                schedulePinnedReorder();
            });
        }
    }
    return QObject::eventFilter(watched, event);
}

void WorkbenchShell::layoutTitleSearch() {
    if (!d_->search || !d_->searchButton) return;
    auto *ribbon = d_->window->ribbonBar();
    const int width = ribbon->width();
    const int height = qMax(24, ribbon->titleBarHeight());
    const qreal scale = d_->interfaceScale / 100.0;
    const int control = qRound(27 * scale);
    const int y = (height - control) / 2;
    const int quickX = height;
    if (d_->applicationIcon)
        d_->applicationIcon->setGeometry(4, y, control, control);
    const int quickWidth = d_->titleQuickBar ? d_->titleQuickBar->sizeHint().width() : 0;
    if (d_->titleQuickBar)
        d_->titleQuickBar->setGeometry(quickX, y, quickWidth, control);

    const int labelX = quickX + quickWidth + 8;
    int winBtnsW = qRound(108 * scale);
    if (auto *winButtons = d_->window ? d_->window->windowButtonBar() : nullptr) {
        winBtnsW = qMax(winBtnsW, winButtons->width());
        if (winButtons->isVisible()) {
            const int mappedX = ribbon->mapFromGlobal(winButtons->mapToGlobal(QPoint(0, 0))).x();
            if (mappedX > 0 && mappedX < width) {
                winBtnsW = qMax(winBtnsW, width - mappedX);
            }
        }
    }

    int rightLimit = width - winBtnsW - 10;
    if (d_->titleRightWidget && !d_->titleRightWidget->isHidden()) {
        const int minBannerX = labelX + control + 8;
        const int rightEdge = width - winBtnsW - 6;
        const int hardMaxBannerW = qMax(0, rightEdge - minBannerX);
        const int minLeftW = qRound(76 * scale) + control + 16;
        const int maxBannerW = qMin(hardMaxBannerW, qMax(180, width - winBtnsW - labelX - minLeftW - 8));
        const bool wasCompact = d_->titleRightWidget->property("compactBanner").toBool();
        const int curHintW = qMax(d_->titleRightWidget->minimumSizeHint().width(),
                                  d_->titleRightWidget->sizeHint().width());
        bool needCompact = (width < 1120);
        if (!wasCompact) {
            d_->titleRightLastFullW = curHintW;
            if (!needCompact) {
                needCompact = (curHintW > maxBannerW);
            }
        } else if (!needCompact) {
            const int expandThreshold = qMax(d_->titleRightLastFullW, curHintW + 120) + 24;
            needCompact = (maxBannerW < expandThreshold);
        }
        if (wasCompact != needCompact) {
            d_->titleRightWidget->setProperty("compactBanner", needCompact);
        }
        if (d_->titleRightWidget->property("titleBarMaxWidth").toInt() != hardMaxBannerW) {
            d_->titleRightWidget->setProperty("titleBarMaxWidth", hardMaxBannerW);
        }
        const int hintW = qMax(d_->titleRightWidget->minimumSizeHint().width(),
                               d_->titleRightWidget->sizeHint().width());
        const int bannerW = qMin(hintW, hardMaxBannerW);
        const int bannerX = qMax(minBannerX, rightEdge - bannerW);
        const QRect targetGeo(bannerX, 0, bannerW, height);
        if (d_->titleRightWidget->geometry() != targetGeo) {
            d_->titleRightWidget->setGeometry(targetGeo);
        }
        d_->titleRightWidget->raise();
        rightLimit = bannerX - 8;
    }

    const int availSpace = qMax(0, rightLimit - labelX);
    const int idealSearchW = qMin(300, qMax(190, width / 5));
    const bool showFullSearch =
        (d_->search->hasFocus() && availSpace >= 180) ||
        (width >= 1100 && availSpace >= 260);
    if (showFullSearch) {
        const int searchW = d_->search->hasFocus()
            ? qMin(320, qMax(160, availSpace - 8))
            : qMin(idealSearchW, qMax(180, availSpace - 96));
        const int centeredX = (width - searchW) / 2;
        const int searchX = (centeredX >= labelX + 96 && centeredX + searchW <= rightLimit)
            ? centeredX
            : (rightLimit - searchW);
        if (d_->titleContext) {
            const int labelWidth = qMax(0, searchX - labelX - 10);
            d_->titleContext->setGeometry(labelX, y, labelWidth, control);
            d_->titleContext->setText(d_->titleContext->fontMetrics().elidedText(
                d_->titleContext->toolTip(), Qt::ElideRight, labelWidth));
            d_->titleContext->setVisible(labelWidth >= 72);
        }
        d_->searchButton->hide();
        d_->search->setGeometry(searchX, y, searchW, control);
        d_->search->show();
        d_->search->raise();
    } else {
        d_->search->hide();
        const int btnX = qMax(labelX, rightLimit - control);
        if (d_->titleContext) {
            const int labelWidth = qMax(0, btnX - labelX - 8);
            d_->titleContext->setGeometry(labelX, y, labelWidth, control);
            d_->titleContext->setText(d_->titleContext->fontMetrics().elidedText(
                d_->titleContext->toolTip(), Qt::ElideRight, labelWidth));
            d_->titleContext->setVisible(labelWidth >= 72);
        }
        d_->searchButton->setGeometry(btnX, y, control, control);
        d_->searchButton->show();
    }
}

} // namespace workbench
