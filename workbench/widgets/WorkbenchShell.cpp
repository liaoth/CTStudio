#include <workbench/WorkbenchShell.h>

#include <workbench/CommandRegistry.h>
#include <workbench/CommandSearch.h>
#include <workbench/DocumentHost.h>
#include <workbench/DockLayout.h>
#include <workbench/DockFocusFrame.h>
#include <workbench/SettingsStore.h>
#include <workbench/Services.h>

#include <DockAreaWidget.h>
#include <DockAreaTitleBar.h>
#include <DockAreaTabBar.h>
#include <DockManager.h>
#include <DockWidget.h>
#include <DockWidgetTab.h>
#include <SARibbonBar.h>
#include <SARibbonCategory.h>
#include <SARibbonMainWindow.h>
#include <SARibbonPanel.h>
#include <SARibbonTabBar.h>
#include <SARibbonThemeManager.h>

#include <QAction>
#include <QAbstractButton>
#include <QApplication>
#include <QBoxLayout>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QPointer>
#include <QPainter>
#include <QPainterPath>
#include <QSignalBlocker>
#include <QShortcut>
#include <QStyleHints>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>
#include <QSet>
#include <QStatusBar>
#include <QVBoxLayout>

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
void applyRibbonVisuals(SARibbonMainWindow *window, bool dark,
                        const QColor &accent) {
    if (!window) return;
    SA::applyRibbonTheme(window, window->ribbonBar(),
        dark ? SARibbonTheme::RibbonThemeDark2
             : SARibbonTheme::RibbonThemeOffice2021Blue);
    const QString top = dark ? QStringLiteral("#202027")
                             : QStringLiteral("#f5f5f8");
    const QString panel = dark ? QStringLiteral("#292932")
                               : QStringLiteral("#ffffff");
    const QString text = dark ? QStringLiteral("#f2f0f8")
                              : QStringLiteral("#24212b");
    const QString muted = dark ? QStringLiteral("#c5c0d0")
                               : QStringLiteral("#5d5868");
    const QString hover = dark ? QStringLiteral("#393742")
                               : QStringLiteral("#e9e6f0");
    const QString border = dark ? QStringLiteral("#4b4756")
                                : QStringLiteral("#c9c5d2");
    const QString sheet = QStringLiteral(R"QSS(
SARibbonBar, SARibbonTabBar { background: %1; color: %3; }
SARibbonCategory { background: %2; color: %3; }
SARibbonTabBar::tab {
  color: %3; background: transparent; padding: 3px 12px;
  min-width: 58px; border-top-left-radius: 5px; border-top-right-radius: 5px;
  border-bottom: 2px solid transparent;
}
SARibbonTabBar::tab:hover { background: %5; color: %3; }
SARibbonTabBar::tab:selected { background: %2; color: %3; border-bottom: 2px solid %7; }
SARibbonPanelLabel { color: %4; background: %2; }
SARibbonToolButton { color: %3; border-radius: 5px; padding: 3px; }
SARibbonToolButton:hover { background: %5; }
QLineEdit#CommandSearch {
  color: %3; background: %2; border: 1px solid %6;
  border-radius: 6px; padding: 3px 8px;
}
QLineEdit#CommandSearch:focus { border-color: %7; }
SARibbonSystemToolButton { color: %3; border-radius: 5px; }
SARibbonSystemToolButton:hover { background: %5; }
)QSS").arg(top, panel, text, muted, hover, border,
            accent.name(QColor::HexRgb));
    window->setStyleSheet(window->styleSheet() + sheet);
    // SARibbon's built-in light palette gives unselected tabs and native
    // caption glyphs near-white colors. Set the interactive children directly
    // so the shell theme wins regardless of stylesheet polish order.
    window->ribbonBar()->ribbonTabBar()->setStyleSheet(
        QStringLiteral(R"QSS(
SARibbonTabBar::tab { color: %1; background: transparent;
  padding: 3px 12px; min-width: 58px; margin: 0px 2px 0px 0px;
  border-bottom: 2px solid transparent; }
SARibbonTabBar::tab:hover { background: %2; color: %1; }
SARibbonTabBar::tab:selected { background: %3; color: %1;
  border-bottom: 2px solid %4; }
)QSS").arg(text, hover, panel, accent.name(QColor::HexRgb)));
    for (auto *button : window->findChildren<QToolButton *>()) {
        const QString name = button->objectName();
        if (name == QStringLiteral("SAMinimizeWindowButton") ||
            name == QStringLiteral("SAMaximizeWindowButton") ||
            name == QStringLiteral("SACloseWindowButton")) {
            button->setProperty("glyphColor", QColor(text));
            button->update();
        }
    }
}
} // namespace

struct WorkbenchShell::Impl {
    struct OpenDocument {
        QString typeId;
        QString id;
        quint64 generation = 0;
        QPointer<ads::CDockWidget> dock;
        QPointer<QWidget> content;
    };
    ApplicationInfo info;
    SettingsStore settings;
    CommandRegistry commands;
    Appearance appearance;
    IconProvider icons;
    NotificationService notifications;
    SARibbonMainWindow *window = nullptr;
    ads::CDockManager *outer = nullptr;
    ads::CDockManager *inner = nullptr;
    ads::CDockWidget *hostDock = nullptr;
    DockFocusFrame *focus = nullptr;
    CommandSearch *search = nullptr;
    QHash<QString, DocumentType> types;
    QHash<QString, OpenDocument> documents;
    quint64 nextGeneration = 0;
    QSet<QString> pinnedIds;
    QStringList pinnedOrder;
    bool reorderingPins = false;
    bool pinReorderQueued = false;
    QSet<QString> panelIds;
    QSet<QString> moduleIds;
    struct SettingsPage { QString id; QString title; SettingsPageFactory factory; };
    QVector<SettingsPage> settingsPages;

    explicit Impl(ApplicationInfo application)
        : info(std::move(application)), settings(info),
          icons(info.iconRoot), notifications(info.displayName) {}
};

WorkbenchShell::WorkbenchShell(ApplicationInfo info, QObject *parent)
    : QObject(parent), d_(std::make_unique<Impl>(std::move(info))) {
    d_->window = new SARibbonMainWindow;
    d_->window->setWindowTitle(d_->info.displayName);
    d_->window->resize(1200, 800);
    const int savedTheme = d_->settings.value(QStringLiteral("shell"),
        QStringLiteral("theme"), 0).toInt();
    d_->appearance.setThemeMode(static_cast<ThemeMode>(qBound(0, savedTheme, 2)));
    d_->appearance.setAccent(QColor(d_->info.accentColor));
    connect(QApplication::styleHints(), &QStyleHints::colorSchemeChanged,
            this, [this]() {
        if (d_->appearance.themeMode() == ThemeMode::System) {
            if (auto *app = qobject_cast<QApplication *>(QApplication::instance()))
                d_->appearance.apply(*app);
            applyRibbonVisuals(d_->window, d_->appearance.isDark(),
                               d_->appearance.accent());
            const auto mode = d_->appearance.isDark()
                ? ads::CDockManager::ColorSchemeMode::Dark
                : ads::CDockManager::ColorSchemeMode::Light;
            if (d_->outer) d_->outer->setColorSchemeMode(mode);
            if (d_->inner) d_->inner->setColorSchemeMode(mode);
        }
    });
    if (auto *app = qobject_cast<QApplication *>(QApplication::instance()))
        d_->appearance.apply(*app);
    connect(&d_->appearance, &Appearance::changed, this, [this]() {
        d_->settings.setValue(QStringLiteral("shell"), QStringLiteral("theme"),
                              static_cast<int>(d_->appearance.themeMode()));
        if (auto *app = qobject_cast<QApplication *>(QApplication::instance()))
            d_->appearance.apply(*app);
        applyRibbonVisuals(d_->window, d_->appearance.isDark(),
                           d_->appearance.accent());
        const auto mode = d_->appearance.isDark()
            ? ads::CDockManager::ColorSchemeMode::Dark
            : ads::CDockManager::ColorSchemeMode::Light;
        if (d_->outer) d_->outer->setColorSchemeMode(mode);
        if (d_->inner) d_->inner->setColorSchemeMode(mode);
        if (d_->focus) d_->focus->setAccent(d_->appearance.accent());
        for (const auto &document : d_->documents)
            if (document.dock) decorateDocumentTab(document.dock);
    });
    if (!d_->info.iconName.isEmpty()) {
        const auto icon = d_->icons.icon(d_->info.iconName, QSize(48, 48));
        d_->window->setWindowIcon(icon);
        d_->notifications.setIcon(icon);
    }
    d_->notifications.setEnabled(d_->settings.value(QStringLiteral("shell"),
        QStringLiteral("notifications"), true).toBool());
    d_->window->ribbonBar()->setRibbonStyle(SARibbonBar::RibbonStyleLooseTwoRow);
    d_->window->ribbonBar()->setApplicationButton(nullptr);
    d_->window->ribbonBar()->setTabOnTitle(false);
    applyRibbonVisuals(d_->window, d_->appearance.isDark(),
                       d_->appearance.accent());
    d_->outer = new ads::CDockManager(d_->window);
    d_->window->setCentralWidget(d_->outer);

    auto *host = new DocumentHost;
    d_->inner = host->dockManager();
    connect(d_->inner, &ads::CDockManager::dockWidgetAdded, this,
            [this](ads::CDockWidget *) { schedulePinnedReorder(); });
    connect(d_->inner, &ads::CDockManager::dockAreaCreated, this,
            [this](ads::CDockAreaWidget *area) {
        connect(area->titleBar()->tabBar(), &ads::CDockAreaTabBar::tabMoved,
                this, [this, area = QPointer(area)](int, int) {
            if (!d_->reorderingPins && area) {
                syncPinnedOrderFromTabs(area);
                schedulePinnedReorder();
            }
        });
    });
    const auto dockMode = d_->appearance.isDark()
        ? ads::CDockManager::ColorSchemeMode::Dark
        : ads::CDockManager::ColorSchemeMode::Light;
    d_->outer->setColorSchemeMode(dockMode);
    d_->inner->setColorSchemeMode(dockMode);
    d_->hostDock = new ads::CDockWidget(d_->info.displayName);
    d_->hostDock->setObjectName(QStringLiteral("workbench.documentHost"));
    d_->hostDock->setWidget(host, ads::CDockWidget::ForceNoScrollArea);
    d_->hostDock->setFeatures(ads::CDockWidget::NoDockWidgetFeatures);
    if (auto *area = d_->outer->setCentralWidget(d_->hostDock))
        area->setAllowedAreas(ads::OuterDockAreas);
    d_->focus = new DockFocusFrame(d_->outer, d_->inner, this);
    d_->focus->setIgnoredArea(d_->hostDock->dockAreaWidget());
    d_->focus->setAccent(d_->appearance.accent());

    d_->search = new CommandSearch(d_->window);
    d_->window->statusBar()->addPermanentWidget(d_->search);
    auto *searchShortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+K")),
                                         d_->window);
    connect(searchShortcut, &QShortcut::activated, d_->search,
            &CommandSearch::openSearch);
    connect(host->addButton(), &QToolButton::clicked,
            d_->search, &CommandSearch::openSearch);
    auto *settingsAction = new QAction(QStringLiteral("应用设置"), d_->window);
    connect(settingsAction, &QAction::triggered, this,
            [this]() { showSettings(); });
    addCommand(QStringLiteral("workbench.settings"), settingsAction,
               QStringLiteral("设置"), QStringLiteral("应用"));
    addSettingsPage(QStringLiteral("workbench.appearance"),
        QStringLiteral("外观与通知"), [this](QWidget *parent) -> QWidget * {
            auto *page = new QWidget(parent);
            auto *layout = new QVBoxLayout(page);
            auto *theme = new QComboBox(page);
            theme->addItems({QStringLiteral("跟随系统"), QStringLiteral("浅色"),
                             QStringLiteral("深色")});
            theme->setCurrentIndex(static_cast<int>(d_->appearance.themeMode()));
            layout->addWidget(theme);
            connect(theme, &QComboBox::currentIndexChanged, page,
                    [this](int index) {
                d_->appearance.setThemeMode(static_cast<ThemeMode>(index));
            });
            auto *notification = new QCheckBox(QStringLiteral("系统通知"), page);
            notification->setChecked(d_->settings.value(QStringLiteral("shell"),
                QStringLiteral("notifications"), true).toBool());
            layout->addWidget(notification);
            connect(notification, &QCheckBox::toggled, page, [this](bool enabled) {
                d_->notifications.setEnabled(enabled);
                d_->settings.setValue(QStringLiteral("shell"),
                                      QStringLiteral("notifications"), enabled);
            });
            layout->addStretch();
            return page;
        });
}

WorkbenchShell::~WorkbenchShell() {
    d_->settings.sync();
    delete d_->window;
}
QWidget *WorkbenchShell::window() const { return d_->window; }
const ApplicationInfo &WorkbenchShell::application() const { return d_->info; }
SettingsStore &WorkbenchShell::settings() { return d_->settings; }
CommandRegistry &WorkbenchShell::commands() { return d_->commands; }
Appearance &WorkbenchShell::appearance() { return d_->appearance; }
IconProvider &WorkbenchShell::icons() { return d_->icons; }
NotificationService &WorkbenchShell::notifications() { return d_->notifications; }

void WorkbenchShell::showSettings() {
    const auto priorTheme = d_->appearance.themeMode();
    const bool priorNotifications = d_->notifications.isEnabled();
    QDialog dialog(d_->window);
    dialog.setWindowTitle(QStringLiteral("应用设置"));
    dialog.resize(640, 480);
    auto *layout = new QVBoxLayout(&dialog);
    auto *tabs = new QTabWidget(&dialog);
    layout->addWidget(tabs);
    for (const auto &page : d_->settingsPages) {
        if (auto *widget = page.factory(tabs)) tabs->addTab(widget, page.title);
    }
    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted) {
        d_->appearance.setThemeMode(priorTheme);
        d_->notifications.setEnabled(priorNotifications);
        d_->settings.setValue(QStringLiteral("shell"), QStringLiteral("notifications"),
                              priorNotifications);
    }
}

bool WorkbenchShell::registerModule(IWorkbenchModule &module) {
    const QString id = module.moduleId();
    if (id.trimmed().isEmpty() || d_->moduleIds.contains(id)) return false;
    d_->moduleIds.insert(id);
    module.registerWith(*this);
    auto *ribbon = d_->window->ribbonBar();
    if (auto *settings = ribbon->categoryByName(QStringLiteral("设置"))) {
        const int from = ribbon->categoryIndex(settings);
        const int to = ribbon->categoryPages().size() - 1;
        if (from >= 0 && to > from) ribbon->moveCategory(from, to);
    }
    if (d_->moduleIds.size() == 1 && ribbon->categoryPages().size() > 1)
        ribbon->setCurrentIndex(0);
    return true;
}

bool WorkbenchShell::addCommand(const QString &id, QAction *action,
                                const QString &page, const QString &group) {
    if (page.isEmpty() || group.isEmpty() ||
        !d_->commands.registerAction(id, action, page, group)) return false;
    if (!action->parent()) action->setParent(d_->window);
    auto *ribbon = d_->window->ribbonBar();
    auto *category = ribbon->categoryByName(page);
    if (!category) category = ribbon->addCategoryPage(page);
    auto *panel = category->panelByName(group);
    if (!panel) panel = category->addPanel(group);
    panel->addSmallAction(action);
    d_->search->addCommand(action, page);
    return true;
}

bool WorkbenchShell::addPanel(const QString &id, const QString &title,
                              QWidget *content, DockLocation location) {
    if (id.isEmpty() || !content || d_->panelIds.contains(id)) return false;
    ads::DockWidgetArea area = ads::RightDockWidgetArea;
    switch (location) {
    case DockLocation::Left: area = ads::LeftDockWidgetArea; break;
    case DockLocation::Right: area = ads::RightDockWidgetArea; break;
    case DockLocation::Top: area = ads::TopDockWidgetArea; break;
    case DockLocation::Bottom: area = ads::BottomDockWidgetArea; break;
    }
    auto *dock = new ads::CDockWidget(title);
    dock->setObjectName(id);
    dock->setWidget(content);
    d_->outer->addDockWidget(area, dock);
    d_->panelIds.insert(id);
    return true;
}

bool WorkbenchShell::addDocumentType(DocumentType type) {
    if (type.typeId.isEmpty() || !type.create || !type.save ||
        d_->types.contains(type.typeId)) return false;
    d_->types.insert(type.typeId, std::move(type));
    return true;
}

bool WorkbenchShell::addSettingsPage(const QString &id, const QString &title,
                                    SettingsPageFactory factory) {
    if (id.isEmpty() || !factory) return false;
    for (const auto &page : d_->settingsPages) if (page.id == id) return false;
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
        button->setFocusPolicy(Qt::NoFocus);
        button->setCursor(Qt::PointingHandCursor);
        button->setFixedSize(18, 18);
        button->setIconSize(QSize(14, 14));
        if (auto *layout = qobject_cast<QBoxLayout *>(tab->layout())) {
            auto *close = tab->findChild<QAbstractButton *>(
                QStringLiteral("tabCloseButton"));
            const int closeIndex = close ? layout->indexOf(close) : -1;
            if (closeIndex >= 0) layout->insertWidget(closeIndex, button);
            else layout->addWidget(button);
        }
        connect(button, &QToolButton::toggled, this,
                [this, id = dock->objectName()](bool checked) {
            setDocumentPinned(id, checked);
        });
        tab->installEventFilter(this);
    }
    const bool pinned = d_->pinnedIds.contains(dock->objectName());
    {
        const QSignalBlocker blocker(button);
        button->setChecked(pinned);
    }
    button->setIcon(pinIcon(pinned, d_->appearance.accent()));
    button->setToolTip(pinned ? QStringLiteral("取消固定标签")
                              : QStringLiteral("固定标签"));
    tab->setProperty("pinned", pinned);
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

bool WorkbenchShell::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::MouseButtonRelease) {
        if (auto *tab = qobject_cast<ads::CDockWidgetTab *>(watched)) {
            QTimer::singleShot(0, this, [this, area = QPointer(tab->dockAreaWidget())]() {
                if (area) syncPinnedOrderFromTabs(area);
                schedulePinnedReorder();
            });
        }
    }
    return QObject::eventFilter(watched, event);
}

bool WorkbenchShell::openDocument(const QString &typeId,
                                  const QString &instanceId,
                                  const QString &title,
                                  const QJsonObject &state) {
    if (instanceId.isEmpty() || d_->documents.contains(instanceId) ||
        !d_->types.contains(typeId)) return false;
    auto *content = d_->types.value(typeId).create(state, d_->inner);
    if (!content) return false;
    auto *dock = new ads::CDockWidget(title);
    dock->setObjectName(instanceId);
    dock->setWidget(content, ads::CDockWidget::ForceNoScrollArea);
    if (auto *target = centralDocumentArea(d_->inner))
        d_->inner->addDockWidget(ads::CenterDockWidgetArea, dock, target);
    else
        d_->inner->addDockWidget(ads::CenterDockWidgetArea, dock);
    decorateDocumentTab(dock);
    const auto generation = ++d_->nextGeneration;
    d_->documents.insert(instanceId,
                         {typeId, instanceId, generation, dock, content});
    connect(dock, &QObject::destroyed, this, [this, instanceId, generation]() {
        auto it = d_->documents.find(instanceId);
        if (it != d_->documents.end() && it->generation == generation)
            d_->documents.erase(it);
    });
    return true;
}

QStringList WorkbenchShell::documentIds() const {
    QStringList ids;
    for (auto it = d_->documents.cbegin(); it != d_->documents.cend(); ++it)
        if (it->dock) ids.append(it.key());
    ids.sort();
    return ids;
}

bool WorkbenchShell::closeDocument(const QString &instanceId) {
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock) return false;
    it->dock->closeDockWidget();
    return true;
}

bool WorkbenchShell::activateDocument(const QString &instanceId) {
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock) return false;
    if (it->dock->isClosed()) it->dock->toggleView(true);
    it->dock->setAsCurrentTab();
    d_->inner->setDockWidgetFocused(it->dock);
    if (d_->focus) d_->focus->focusArea(it->dock->dockAreaWidget());
    return true;
}

bool WorkbenchShell::floatDocument(const QString &instanceId) {
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock) return false;
    return d_->inner->addDockWidgetFloating(it->dock) != nullptr;
}

bool WorkbenchShell::dockDocument(const QString &instanceId) {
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
    auto it = d_->documents.find(instanceId);
    if (it == d_->documents.end() || !it->dock) return false;
    auto *dock = it->dock.data();
    auto *target = dock->dockAreaWidget();
    if (!target || dock->isFloating()) return false;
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
    const auto prior = captureSiblingSizes(target);
    const auto area = orientation == Qt::Horizontal
        ? ads::RightDockWidgetArea : ads::BottomDockWidgetArea;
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

QString WorkbenchShell::layoutFilePath() const {
    return QDir(d_->settings.storageDirectory()).filePath(
        QStringLiteral("layout.json"));
}

bool WorkbenchShell::saveLayout(QString *error) const {
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    QJsonArray documents;
    for (const auto &document : d_->documents) {
        if (!document.dock || !document.content) continue;
        QJsonObject entry;
        entry.insert(QStringLiteral("id"), document.id);
        entry.insert(QStringLiteral("type"), document.typeId);
        entry.insert(QStringLiteral("title"), document.dock->windowTitle());
        entry.insert(QStringLiteral("state"),
                     d_->types.value(document.typeId).save(document.content.data()));
        documents.append(entry);
    }
    root.insert(QStringLiteral("documents"), documents);
    QJsonArray pinned;
    for (const auto &id : d_->pinnedOrder)
        if (d_->documents.contains(id)) pinned.append(id);
    root.insert(QStringLiteral("pinned"), pinned);
    root.insert(QStringLiteral("outer"),
                QString::fromLatin1(d_->outer->saveState().toBase64()));
    root.insert(QStringLiteral("inner"),
                QString::fromLatin1(d_->inner->saveState().toBase64()));
    QSaveFile file(layoutFilePath());
    if (!file.open(QIODevice::WriteOnly) ||
        file.write(QJsonDocument(root).toJson()) < 0 || !file.commit()) {
        if (error) *error = file.errorString();
        return false;
    }
    return true;
}

bool WorkbenchShell::restoreLayout(QString *error) {
    QFile file(layoutFilePath());
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) *error = file.errorString();
        return false;
    }
    QJsonParseError parseError;
    const auto json = QJsonDocument::fromJson(file.readAll(), &parseError);
    const auto root = json.object();
    if (parseError.error != QJsonParseError::NoError ||
        root.value(QStringLiteral("version")).toInt() != 1 ||
        !root.value(QStringLiteral("documents")).isArray()) {
        if (error) *error = QStringLiteral("Invalid workbench layout");
        return false;
    }
    const auto entries = root.value(QStringLiteral("documents")).toArray();
    const auto savedPins = root.value(QStringLiteral("pinned")).toArray();
    QSet<QString> ids;
    for (const auto &value : entries) {
        if (!value.isObject()) {
            if (error) *error = QStringLiteral("Invalid document entry");
            return false;
        }
        const auto entry = value.toObject();
        const QString id = entry.value(QStringLiteral("id")).toString();
        if (id.isEmpty() || ids.contains(id) ||
            !d_->types.contains(entry.value(QStringLiteral("type")).toString())) {
            if (error) *error = QStringLiteral("Invalid document identity or type");
            return false;
        }
        ids.insert(id);
    }
    for (const auto &value : savedPins) {
        if (!value.isString() || !ids.contains(value.toString())) {
            if (error) *error = QStringLiteral("Invalid pinned document");
            return false;
        }
    }
    QVector<QPointer<ads::CDockWidget>> oldDocks;
    for (const auto &document : d_->documents)
        if (document.dock) oldDocks.append(document.dock);
    d_->documents.clear();
    d_->pinnedIds.clear();
    d_->pinnedOrder.clear();
    for (const auto &dock : oldDocks) {
        if (!dock) continue;
        d_->inner->removeDockWidget(dock);
        delete dock;
    }
    for (const auto &value : entries) {
        const auto entry = value.toObject();
        if (!openDocument(entry.value(QStringLiteral("type")).toString(),
                          entry.value(QStringLiteral("id")).toString(),
                          entry.value(QStringLiteral("title")).toString(),
                          entry.value(QStringLiteral("state")).toObject())) {
            if (error) *error = QStringLiteral("Cannot restore document");
            return false;
        }
    }
    const auto outer = QByteArray::fromBase64(
        root.value(QStringLiteral("outer")).toString().toLatin1());
    const auto inner = QByteArray::fromBase64(
        root.value(QStringLiteral("inner")).toString().toLatin1());
    if (!outer.isEmpty() && !d_->outer->restoreState(outer)) {
        if (error) *error = QStringLiteral("Cannot restore dock layout");
        return false;
    }
    sanitizeDocumentHostArea(d_->outer, d_->hostDock);
    if (d_->focus) d_->focus->setIgnoredArea(d_->hostDock->dockAreaWidget());
    if (!inner.isEmpty() && !d_->inner->restoreState(inner)) {
        if (error) *error = QStringLiteral("Cannot restore dock layout");
        return false;
    }
    for (const auto &value : savedPins) {
        const auto id = value.toString();
        if (d_->pinnedIds.contains(id)) continue;
        d_->pinnedIds.insert(id);
        d_->pinnedOrder.append(id);
        if (auto it = d_->documents.find(id);
            it != d_->documents.end() && it->dock)
            decorateDocumentTab(it->dock);
    }
    schedulePinnedReorder();
    return true;
}

} // namespace workbench
