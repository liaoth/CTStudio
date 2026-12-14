#include "WorkbenchShellImpl.h"
#include "CommandPanel.h"

static void initWorkbenchResources() {
    Q_INIT_RESOURCE(workbench_theme_rcc);
    Q_INIT_RESOURCE(workbench_i18n_rcc);
}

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
QString loadWorkbenchResourceText(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(file.readAll());
}

void applyRibbonVisuals(SARibbonMainWindow *window, bool dark,
                        const QColor &accent) {
    if (!window || !window->ribbonBar()) return;
    // Pass nullptr for the target widget so SARibbon does NOT attach a 535-line
    // stylesheet to the root SARibbonMainWindow (which would force Qt to match
    // Ribbon QSS rules against every dock panel and document view in the app).
    SA::applyRibbonTheme(nullptr, window->ribbonBar(),
        dark ? SARibbonTheme::RibbonThemeDark2
             : SARibbonTheme::RibbonThemeOffice2021Blue);
    const QString top = dark ? QStringLiteral("#12161E")
                             : QStringLiteral("#E9EDF4");
    const QString panel = dark ? QStringLiteral("#1B212D")
                               : QStringLiteral("#FFFFFF");
    const QString text = dark ? QStringLiteral("#F1F5F9")
                              : QStringLiteral("#0F172A");
    const QString muted = dark ? QStringLiteral("#7C8CA4")
                               : QStringLiteral("#64748B");
    const QString contextText = dark ? QStringLiteral("#94A3B8")
                                     : QStringLiteral("#475569");
    const QString hover = dark ? QStringLiteral("#252E3F")
                               : QStringLiteral("#E2E8F0");
    const QString border = dark ? QStringLiteral("#262E3E")
                                : QStringLiteral("#D2DAE6");
    const QString searchBg = dark ? QStringLiteral("#0F131B")
                                  : QStringLiteral("#F8FAFC");
    const QString accentHex = accent.name(QColor::HexRgb);
    QString sheet = loadWorkbenchResourceText(QStringLiteral(":/workbench/themes/default_ribbon.qss"));
    sheet.replace(QStringLiteral("@CONTEXT_TEXT"), contextText);
    sheet.replace(QStringLiteral("@SEARCH_BG"), searchBg);
    sheet.replace(QStringLiteral("@ACCENT"), accentHex);
    sheet.replace(QStringLiteral("@BORDER"), border);
    sheet.replace(QStringLiteral("@HOVER"), hover);
    sheet.replace(QStringLiteral("@MUTED"), muted);
    sheet.replace(QStringLiteral("@TEXT"), text);
    sheet.replace(QStringLiteral("@PANEL"), panel);
    sheet.replace(QStringLiteral("@TOP"), top);
    window->ribbonBar()->setStyleSheet(sheet);
    if (auto *bar = window->windowButtonBar()) {
        QString sysSheet = loadWorkbenchResourceText(QStringLiteral(":/workbench/themes/default_sysbuttons.qss"));
        sysSheet.replace(QStringLiteral("@HOVER"), hover);
        sysSheet.replace(QStringLiteral("@TEXT"), text);
        bar->setStyleSheet(sysSheet);
        for (auto *systemButton : bar->findChildren<SARibbonSystemToolButton *>()) {
            systemButton->setGlyphColor(QColor(text));
            systemButton->update();
        }
    }
}
} // namespace

WorkbenchShell::WorkbenchShell(ApplicationInfo info, QObject *parent)
    : QObject(parent), d_(std::make_unique<Impl>(std::move(info))) {
    ::initWorkbenchResources();
#ifdef SA_RIBBON_BAR_NO_EXPORT
    Q_INIT_RESOURCE(SARibbonResource);
#endif
    d_->window = new SARibbonMainWindow;
    d_->ribbon = d_->window->ribbonBar();
    qApp->installEventFilter(this);
    d_->window->setWindowTitle(d_->info.displayName);
    d_->window->setAcceptDrops(true);
    d_->window->resize(1200, 800);
    // Realize hidden top-level HWND upfront so QWindowKit's process-wide
    // g_qtWindowProc captures Qt's standard raster WndProc cleanly before any
    // child QOpenGLWidget prewarm upgrades the surface prior to first show().
    (void)d_->window->winId();
    d_->hostManagesAppTheme =
        ads::CDockManager::testConfigFlag(ads::CDockManager::DisableStylesheet);
    const auto syncRibbonVisuals = [this]() {
        const bool dark = d_->appearance.isDark();
        const QColor accent = d_->appearance.accent();
        if (!d_->customRibbonStyle.isEmpty()) {
            d_->window->ribbonBar()->setStyleSheet(d_->customRibbonStyle);
            if (auto *bar = d_->window->windowButtonBar())
                bar->setStyleSheet(d_->customRibbonStyle);
            d_->ribbonVisualsApplied = true;
            d_->lastRibbonDark = dark;
            d_->lastRibbonAccent = accent;
            return;
        }
        if (d_->ribbonVisualsApplied && d_->lastRibbonDark == dark &&
            d_->lastRibbonAccent == accent) {
            return;
        }
        applyRibbonVisuals(d_->window, dark, accent);
        d_->ribbonVisualsApplied = true;
        d_->lastRibbonDark = dark;
        d_->lastRibbonAccent = accent;
    };
    const auto syncDockColorScheme = [this]() {
        if (d_->hostManagesAppTheme) return;
        const auto mode = d_->appearance.isDark()
            ? ads::CDockManager::ColorSchemeMode::Dark
            : ads::CDockManager::ColorSchemeMode::Light;
        if (d_->outer) {
            d_->outer->setColorSchemeMode(mode);
            if (d_->outer->styleSheet() !=
                d_->outerDockBaseStyle + d_->dockOverlayStyle)
                d_->outerDockBaseStyle = d_->outer->styleSheet();
        }
        if (d_->inner) {
            d_->inner->setColorSchemeMode(mode);
            if (d_->inner->styleSheet() !=
                d_->innerDockBaseStyle + d_->dockOverlayStyle)
                d_->innerDockBaseStyle = d_->inner->styleSheet();
        }
        if (d_->outer && d_->inner) setDockStyleSheet(d_->dockOverlayStyle);
    };
    const int savedTheme = d_->settings.value(QStringLiteral("shell"),
        QStringLiteral("theme"), 0).toInt();
    d_->appearance.setThemeMode(static_cast<ThemeMode>(qBound(0, savedTheme, 2)));
    d_->appearance.setAccent(QColor(d_->info.accentColor));
    connect(QApplication::styleHints(), &QStyleHints::colorSchemeChanged,
            this, [this, syncRibbonVisuals, syncDockColorScheme]() {
        if (d_->appearance.themeMode() == ThemeMode::System) {
            if (!d_->hostManagesAppTheme) {
                if (auto *app = qobject_cast<QApplication *>(QApplication::instance()))
                    d_->appearance.apply(*app);
            }
            syncRibbonVisuals();
            syncDockColorScheme();
        }
    });
    if (!d_->hostManagesAppTheme) {
        if (auto *app = qobject_cast<QApplication *>(QApplication::instance()))
            d_->appearance.apply(*app);
    }
    connect(&d_->appearance, &Appearance::changed, this,
            [this, syncRibbonVisuals, syncDockColorScheme]() {
        d_->settings.setValue(QStringLiteral("shell"), QStringLiteral("theme"),
                              static_cast<int>(d_->appearance.themeMode()));
        if (!d_->hostManagesAppTheme) {
            if (auto *app = qobject_cast<QApplication *>(QApplication::instance()))
                d_->appearance.apply(*app);
        }
        syncRibbonVisuals();
        syncDockColorScheme();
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
    d_->window->ribbonBar()->setButtonMaximumAspectRatio(2.2);
    d_->window->ribbonBar()->setApplicationButton(nullptr);
    d_->window->ribbonBar()->setTabOnTitle(false);
    d_->window->ribbonBar()->setTitleVisible(false);
    d_->window->ribbonBar()->setTitleBarHeight(36);
    d_->window->ribbonBar()->setTabBarHeight(27);
    d_->window->ribbonBar()->setEnableShowPanelTitle(true);
    d_->window->ribbonBar()->setPanelTitleHeight(21);
    d_->window->ribbonBar()->setCategoryHeight(94);
    syncRibbonVisuals();
    ads::CDockManager::setConfigFlag(ads::CDockManager::EqualSplitOnInsertion, true);
    ads::CDockManager::setConfigFlag(ads::CDockManager::DisableTabTextEliding, false);
    ads::CDockManager::setConfigFlag(ads::CDockManager::FocusHighlighting, true);
    ads::CDockManager::setAutoHideConfigFlags(
        ads::CDockManager::AutoHideFlags(ads::CDockManager::DefaultAutoHideConfig)
        | ads::CDockManager::AutoHideButtonTogglesArea
        | ads::CDockManager::AutoHideHasCloseButton
        | ads::CDockManager::AutoHideOpenOnDragHover);
    d_->centralContainer = new QWidget(d_->window);
    d_->centralContainer->setObjectName(QStringLiteral("WorkbenchCentralContainer"));
    auto *centralLayout = new QVBoxLayout(d_->centralContainer);
    centralLayout->setContentsMargins(0, 0, 0, 0);
    centralLayout->setSpacing(0);
    d_->topBannerHost = new QWidget(d_->centralContainer);
    d_->topBannerHost->setObjectName(QStringLiteral("WorkbenchTopBannerHost"));
    d_->topBannerLayout = new QVBoxLayout(d_->topBannerHost);
    d_->topBannerLayout->setContentsMargins(0, 0, 0, 0);
    d_->topBannerLayout->setSpacing(0);
    d_->topBannerHost->setVisible(false);
    d_->outer = new ads::CDockManager(d_->centralContainer);
    centralLayout->addWidget(d_->topBannerHost, 0);
    centralLayout->addWidget(d_->outer, 1);
    d_->window->setCentralWidget(d_->centralContainer);
    connect(d_->outer, &ads::CDockManager::floatingWidgetCreated, this,
            [this](ads::CFloatingDockContainer *floating) {
        attachAllCommandsToFloatingWindow(floating);
    });

    auto *host = new DocumentHost;
    d_->documentHost = host;
    d_->inner = host->dockManager();
    connect(d_->inner, &ads::CDockManager::floatingWidgetCreated, this,
            [this](ads::CFloatingDockContainer *floating) {
        attachAllCommandsToFloatingWindow(floating);
    });
    installEvenSplitTracking(d_->inner, this);
    connect(d_->inner, &ads::CDockManager::focusedDockWidgetChanged, this,
            [this](ads::CDockWidget *, ads::CDockWidget *now) {
        setActiveDocumentDock(now);
    });
    connect(d_->inner, &ads::CDockManager::dockWidgetAdded, this,
            [this](ads::CDockWidget *) { schedulePinnedReorder(); });
    connect(d_->inner, &ads::CDockManager::dockAreaCreated, this,
            [this](ads::CDockAreaWidget *area) {
        if (!area) return;
        connect(area, &ads::CDockAreaWidget::currentChanged, this,
                [this, area = QPointer(area)](int) {
            if (!area || d_->inner->isRestoringState()) return;
            setActiveDocumentDock(area->currentDockWidget());
        });
        connect(area->titleBar()->tabBar(), &ads::CDockAreaTabBar::tabMoved,
                this, [this, area = QPointer(area)](int, int) {
            if (!d_->reorderingPins && area) {
                syncPinnedOrderFromTabs(area);
                schedulePinnedReorder();
            }
        });
        connect(area->titleBar()->tabBar(), &ads::CDockAreaTabBar::tabInserted,
                this, [area = QPointer(area)](int) {
            QTimer::singleShot(0, area, [area]() {
                if (!area || !area->titleBar()) return;
                if (auto *tb = area->titleBar()->tabBar()) tb->updateGeometry();
                area->titleBar()->updateGeometry();
            });
        });
    });
    if (!d_->hostManagesAppTheme) {
        const auto dockMode = d_->appearance.isDark()
            ? ads::CDockManager::ColorSchemeMode::Dark
            : ads::CDockManager::ColorSchemeMode::Light;
        d_->outer->setColorSchemeMode(dockMode);
        d_->inner->setColorSchemeMode(dockMode);
        d_->outerDockBaseStyle = d_->outer->styleSheet();
        d_->innerDockBaseStyle = d_->inner->styleSheet();
    }
    d_->hostDock = new ads::CDockWidget(d_->outer, d_->info.displayName);
    d_->hostDock->setObjectName(QStringLiteral("workbench.documentHost"));
    d_->hostDock->setWidget(host, ads::CDockWidget::ForceNoScrollArea);
    d_->hostDock->setFeatures(ads::CDockWidget::NoDockWidgetFeatures);
    if (auto *area = d_->outer->setCentralWidget(d_->hostDock))
        area->setAllowedAreas(ads::OuterDockAreas);
    installDocumentDropPolicy(d_->outer, d_->inner, d_->hostDock, this, [this]() {
        if (isDocumentFocused()) toggleDocumentFocus();
    });
    d_->focus = new DockFocusFrame(d_->outer, d_->inner, this);
    d_->focus->setIgnoredArea(d_->hostDock->dockAreaWidget());
    d_->focus->setAccent(d_->appearance.accent());
    d_->focus->setRadii(0, 4);
    d_->focus->onAreaFocused = [this](ads::CDockAreaWidget *area) {
        if (!area || area->dockManager() != d_->inner) return;
        setActiveDocumentDock(area->currentDockWidget());
    };

    d_->search = new CommandSearch(d_->window->ribbonBar());
    d_->search->setPlaceholderText(tr("Search commands (Ctrl+K)"));
    d_->window->ribbonBar()->quickAccessBar()->hide();
    d_->titleQuickBar = new QToolBar(d_->window->ribbonBar());
    d_->titleQuickBar->setObjectName(QStringLiteral("TitleQuickBar"));
    d_->titleQuickBar->setMovable(false);
    d_->titleQuickBar->setFloatable(false);
    d_->titleQuickBar->setIconSize(QSize(16, 16));
    d_->applicationIcon = new QLabel(d_->window->ribbonBar());
    d_->applicationIcon->setAttribute(Qt::WA_TransparentForMouseEvents);
    d_->applicationIcon->setAlignment(Qt::AlignCenter);
    d_->searchButton = new QToolButton(d_->window->ribbonBar());
    d_->titleContext = new QLabel(d_->info.displayName, d_->window->ribbonBar());
    d_->titleContext->setObjectName(QStringLiteral("WorkbenchTitleContext"));
    d_->titleContext->setAttribute(Qt::WA_TransparentForMouseEvents);
    connect(this, &WorkbenchShell::activeDocumentChanged, this,
            [this](const QString &id) {
        const auto it = d_->documents.constFind(id);
        const QString title = it != d_->documents.cend() && it->dock
            ? it->dock->windowTitle() : QString();
        d_->titleContext->setToolTip(d_->info.displayName +
            (title.isEmpty() ? QString() : QStringLiteral(" · ") + title));
        layoutTitleSearch();
    });
    d_->titleContext->setToolTip(d_->info.displayName);
    d_->searchButton->setToolTip(tr("Search commands (Ctrl+K)"));
    d_->searchButton->setObjectName(QStringLiteral("TitleSearchButton"));
    d_->searchButton->setIcon(d_->window->style()->standardIcon(
        QStyle::SP_FileDialogContentsView));
#if SARIBBON_USE_3RDPARTY_FRAMELESSHELPER
    d_->window->setFramelessHitTestVisible(d_->titleQuickBar);
    d_->window->setFramelessHitTestVisible(d_->search);
    d_->window->setFramelessHitTestVisible(d_->searchButton);
#endif
    d_->window->ribbonBar()->installEventFilter(this);
    d_->search->installEventFilter(this);
    auto *status = d_->window->statusBar();
    status->setObjectName(QStringLiteral("WorkbenchStatusBar"));
    status->setFixedHeight(34);
    status->setSizeGripEnabled(false);

    addStatusPill(QStringLiteral("active"), false, false);
    if (auto *pill = d_->statusPills.value(QStringLiteral("active")).container) {
        pill->setMinimumWidth(140);
        pill->setMaximumWidth(280);
    }
    addStatusPill(QStringLiteral("count"), false, false);
    if (auto *pill = d_->statusPills.value(QStringLiteral("count")).container) {
        pill->setMinimumWidth(56);
    }

    auto *msgLabel = new QLabel(status);
    msgLabel->setObjectName(QStringLiteral("WorkbenchStatus_message"));
    msgLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    status->addWidget(msgLabel, 1);
    d_->statusFields.insert(QStringLiteral("message"), msgLabel);

    // Unified task progress capsule (hidden when idle)
    d_->progressCapsule = new QFrame(status);
    d_->progressCapsule->setObjectName(QStringLiteral("WorkbenchProgressCapsule"));
    d_->progressCapsule->setCursor(Qt::PointingHandCursor);
    d_->progressCapsule->setToolTip(tr("Click to view all background tasks"));
    d_->progressCapsule->installEventFilter(this);
    auto *progLay = new QHBoxLayout(d_->progressCapsule);
    progLay->setContentsMargins(6, 0, 4, 0);
    progLay->setSpacing(6);
    d_->progressTitle = new QLabel(d_->progressCapsule);
    d_->progressTitle->setObjectName(QStringLiteral("WorkbenchProgressTitle"));
    d_->progressTitle->setMaximumWidth(180);
    d_->progressBar = new QProgressBar(d_->progressCapsule);
    d_->progressBar->setObjectName(QStringLiteral("WorkbenchProgressBar"));
    d_->progressBar->setTextVisible(false);
    d_->progressBar->setFixedWidth(96);
    d_->progressPercent = new QLabel(d_->progressCapsule);
    d_->progressPercent->setObjectName(QStringLiteral("WorkbenchProgressPercent"));
    d_->progressCount = new QLabel(d_->progressCapsule);
    d_->progressCount->setObjectName(QStringLiteral("WorkbenchProgressCount"));
    d_->progressCount->setVisible(false);
    d_->progressCancel = new QToolButton(d_->progressCapsule);
    d_->progressCancel->setObjectName(QStringLiteral("WorkbenchProgressCancelBtn"));
    d_->progressCancel->setText(QStringLiteral("×"));
    d_->progressCancel->setToolTip(tr("Cancel current task"));
    d_->progressCancel->setAutoRaise(true);
    connect(d_->progressCancel, &QToolButton::clicked, this, [this]() {
        if (!d_->activeTasks.isEmpty()) {
            cancelTask(d_->activeTasks.first().id);
        }
    });
    progLay->addWidget(d_->progressTitle);
    progLay->addWidget(d_->progressBar);
    progLay->addWidget(d_->progressPercent);
    progLay->addWidget(d_->progressCount);
    progLay->addWidget(d_->progressCancel);
    d_->progressCapsule->setVisible(false);
    status->addPermanentWidget(d_->progressCapsule);

    auto *product = new QLabel(status);
    product->setObjectName(QStringLiteral("WorkbenchStatus_product"));
    status->addPermanentWidget(product);
    d_->statusFields.insert(QStringLiteral("product"), product);
    setStatusField(QStringLiteral("active"), tr("No document"));
    setStatusField(QStringLiteral("count"), tr("0 windows"));
    setStatusField(QStringLiteral("message"), tr("Ready"));
    setStatusField(QStringLiteral("product"), d_->info.displayName);
    const auto updateDocumentStatus = [this]() {
        QTimer::singleShot(0, this, [this]() {
            const auto it = d_->documents.constFind(activeDocumentId());
            setStatusField(QStringLiteral("active"),
                it != d_->documents.cend() && it->dock
                    ? it->dock->windowTitle()
                    : tr("No document"));
            setStatusField(QStringLiteral("count"),
                tr("%1 windows").arg(d_->documents.size()));
        });
    };
    connect(this, &WorkbenchShell::documentOpened, this, updateDocumentStatus);
    connect(this, &WorkbenchShell::documentClosed, this, updateDocumentStatus);
    connect(this, &WorkbenchShell::activeDocumentChanged, this,
            [updateDocumentStatus](const QString &) { updateDocumentStatus(); });
    d_->statusReset = new QTimer(status);
    d_->statusReset->setSingleShot(true);
    connect(d_->statusReset, &QTimer::timeout, this, [this]() {
        showStatusMessage(tr("Ready"), false, 0);
    });
    layoutTitleSearch();
    auto *searchAction = new QAction(tr("Command Search"), d_->window);
    searchAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+K")));
    searchAction->setShortcutContext(Qt::WindowShortcut);
    connect(searchAction, &QAction::triggered, this, [this]() {
        if (d_->window && d_->window->isVisible()) {
            d_->window->raise();
            d_->window->activateWindow();
        }
        d_->search->openSearch();
        layoutTitleSearch();
    });
    d_->commands.registerAction(QStringLiteral("workbench.command_search"), searchAction,
                                tr("Workspace"), tr("Navigation"));
    attachActionToShellWindows(searchAction);
    connect(&d_->commands, &CommandRegistry::shortcutChanged, this,
            [this](const QString &id, const QKeySequence &shortcut) {
        if (id != QStringLiteral("workbench.command_search") || !d_->search) return;
        const QString text = shortcut.toString(QKeySequence::NativeText);
        d_->search->setPlaceholderText(
            text.isEmpty() ? tr("Search commands")
                           : tr("Search commands (%1)").arg(text));
    });
    connect(d_->searchButton, &QToolButton::clicked, this, [this]() {
        d_->search->openSearch();
        layoutTitleSearch();
    });
    connect(host->addButton(), &QToolButton::clicked,
            d_->search, &CommandSearch::openSearch);
    auto *settingsAction = new QAction(tr("Application Settings"), d_->window);
    connect(settingsAction, &QAction::triggered, this,
            [this]() { showSettings(); });
    addCommand(QStringLiteral("workbench.settings"), settingsAction,
               {tr("Settings"), tr("Application"), CommandSize::Small, {},
                QStringLiteral("workbench.page.settings")});
    addSettingsPage(QStringLiteral("workbench.appearance"),
        tr("Appearance & Notifications"), [this](QWidget *parent) -> QWidget * {
            auto *page = new QWidget(parent);
            auto *layout = new QVBoxLayout(page);
            auto *theme = new QComboBox(page);
            theme->addItems({tr("Follow System"), tr("Light"), tr("Dark")});
            theme->setCurrentIndex(static_cast<int>(d_->appearance.themeMode()));
            layout->addWidget(theme);
            connect(theme, &QComboBox::currentIndexChanged, page,
                    [this](int index) {
                d_->appearance.setThemeMode(static_cast<ThemeMode>(index));
            });
            auto *notification = new QCheckBox(tr("System notifications"), page);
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
    setInterfaceScale(100);
}

WorkbenchShell::~WorkbenchShell() {
    if (qApp) qApp->removeEventFilter(this);
    d_->documentCloseGuard = {};
    d_->closeHandler = {};
    d_->fileDropHandler = {};
    d_->settings.sync();
    if (d_->progressPopup) {
        d_->progressPopup->close();
        delete d_->progressPopup;
        d_->progressPopup.clear();
    }
    if (d_->search) d_->search->removeEventFilter(this);
    if (d_->ribbon) d_->ribbon->removeEventFilter(this);
    if (d_->progressCapsule) d_->progressCapsule->removeEventFilter(this);
    if (d_->window) d_->window->removeEventFilter(this);
    // Destroy DockFocusFrame BEFORE d_->window so FocusOutline cannot outlive its owner during teardown!
    if (d_->focus) {
        delete d_->focus;
        d_->focus = nullptr;
    }
    if (d_->outer) {
        for (auto *fc : d_->outer->floatingWidgets()) {
            if (fc) fc->hide();
        }
    }
    if (d_->inner) {
        for (auto *fc : d_->inner->floatingWidgets()) {
            if (fc) fc->hide();
        }
    }
    delete d_->window;
    d_->window = nullptr;
}
void WorkbenchShell::prepareHighDpi() { SARibbonBar::initHighDpi(); }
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
    dialog.setWindowTitle(tr("Application Settings"));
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
    if (id.trimmed().isEmpty() || d_->moduleIds.contains(id)) {
        showStatus(tr("Module ID is empty or duplicate: %1").arg(id));
        return false;
    }
    d_->registrationFailed = false;
    d_->moduleIds.insert(id);
    module.registerWith(*this);
    if (d_->registrationFailed) {
        showStatus(tr("Module registration failed: %1 (duplicate command, panel, or document type)").arg(id));
        return false;
    }
    auto *ribbon = d_->window->ribbonBar();
    auto *settings = d_->pagesById.value(QStringLiteral("workbench.page.settings")).data();
    if (!settings) settings = d_->pagesById.value(QStringLiteral("page.settings")).data();
    if (!settings) settings = ribbon->categoryByName(tr("Settings"));
    if (settings) {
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
    return addCommand(id, action, {page, group, CommandSize::Small, {}, {}});
}

bool WorkbenchShell::addCommand(const QString &id, QAction *action,
                                const CommandPlacement &placement) {
    const auto &page = placement.page;
    const auto &group = placement.group;
    if (page.isEmpty() || group.isEmpty() ||
        !d_->commands.registerAction(id, action, page, group)) {
        d_->registrationFailed = true;
        return false;
    }
    if (!action->parent()) action->setParent(d_->window);
    attachActionToShellWindows(action);
    const QString effPageId = !placement.pageId.isEmpty() ? placement.pageId : page;
    auto *ribbon = d_->window->ribbonBar();
    auto *category = d_->pagesById.value(effPageId).data();
    if (!category) category = ribbon->categoryByName(page);
    if (!category) category = ribbon->addCategoryPage(page);
    d_->pagesById.insert(effPageId, category);
    if (!placement.pageId.isEmpty() || !d_->categoryIds.contains(category)) {
        d_->categoryIds.insert(category, effPageId);
    }
    auto *panel = dynamic_cast<CommandPanel *>(category->panelByName(group));
    if (!panel) {
        panel = new CommandPanel(group, category);
        category->addPanel(panel);
    }
    if (placement.size == CommandSize::MenuOnly) {
        const QString menuName = placement.menu.isEmpty() ? group : placement.menu;
        const QString key = page + QLatin1Char('/') + group + QLatin1Char('/') + menuName;
        auto *menu = d_->commandMenus.value(key).data();
        if (!menu) {
            menu = new QMenu(menuName, panel);
            menu->setIcon(action->icon());
            QObject::connect(action, &QAction::changed, menu, [menu, action] {
                if (menu->icon().cacheKey() != action->icon().cacheKey())
                    menu->setIcon(action->icon());
            });
            panel->append(menu->menuAction(), false);
            d_->commandMenus.insert(key, menu);
        }
        menu->addAction(action);
    } else if (placement.size == CommandSize::Large) {
        panel->append(action, true);
    } else {
        panel->append(action, false);
    }
    d_->search->addCommand(action, page);
    return true;
}

bool WorkbenchShell::addPanel(const QString &id, const QString &title,
                              QWidget *content, DockLocation location) {
    return addPanel(id, title, content, {location, {}, 0, 0});
}

bool WorkbenchShell::addPanel(const QString &id, const QString &title,
                              QWidget *content, const PanelPlacement &placement) {
    if (id.isEmpty() || !content || d_->panelIds.contains(id)) {
        d_->registrationFailed = true;
        return false;
    }
    ads::DockWidgetArea area = ads::RightDockWidgetArea;
    switch (placement.location) {
    case DockLocation::Left: area = ads::LeftDockWidgetArea; break;
    case DockLocation::Right: area = ads::RightDockWidgetArea; break;
    case DockLocation::Top: area = ads::TopDockWidgetArea; break;
    case DockLocation::Bottom: area = ads::BottomDockWidgetArea; break;
    }
    auto *dock = new ads::CDockWidget(d_->outer, title);
    dock->setObjectName(id);
    dock->setFeatures(dock->features()
                      | ads::CDockWidget::DockWidgetClosable
                      | ads::CDockWidget::DockWidgetMovable
                      | ads::CDockWidget::DockWidgetFloatable
                      | ads::CDockWidget::DockWidgetPinnable);
    if (!placement.floatingByDefault && (placement.initialWidth > 0 || placement.initialHeight > 0))
        content->setMinimumWidth(qMax(content->minimumWidth(), placement.initialWidth));
    const bool selfScrollable =
        qobject_cast<QAbstractScrollArea *>(content) != nullptr ||
        content->findChild<QAbstractScrollArea *>() != nullptr;
    dock->setWidget(content, selfScrollable
                                 ? ads::CDockWidget::ForceNoScrollArea
                                 : ads::CDockWidget::AutoScrollArea);
    dock->setMinimumSizeHintMode(ads::CDockWidget::MinimumSizeHintFromContentMinimumSize);
    if (placement.floatingByDefault) {
        if (placement.visibleByDefault) {
            auto *floating = d_->outer->addDockWidgetFloating(dock);
            if (floating) {
                const int w = placement.initialWidth > 0 ? placement.initialWidth : qMax(380, content->sizeHint().width() + 16);
                const int h = placement.initialHeight > 0 ? placement.initialHeight : qMax(320, content->sizeHint().height() + 36);
                floating->resize(w, h);
            }
        } else {
            // Register inside outer dock manager in one shared hidden dock area
            // until first open (avoids splitting root layout or spawning OS windows).
            if (d_->hiddenFloatingArea) {
                d_->outer->addDockWidget(ads::CenterDockWidgetArea, dock, d_->hiddenFloatingArea);
            } else {
                d_->hiddenFloatingArea = d_->outer->addDockWidget(area, dock);
            }
            dock->toggleView(false);
        }
    } else {
        auto *group = d_->panelGroups.value(placement.tabGroup).data();
        if (!placement.tabGroup.isEmpty() && group)
            d_->outer->addDockWidget(ads::CenterDockWidgetArea, dock, group);
        else {
            group = d_->outer->addDockWidget(area, dock);
            d_->preferredPanels.append({dock, placement});
            if (!placement.tabGroup.isEmpty())
                d_->panelGroups.insert(placement.tabGroup, group);
        }
        if (!placement.visibleByDefault) {
            dock->toggleView(false);
        }
    }
    d_->panelIds.insert(id);
    d_->panels.insert(id, dock);
    d_->panelPlacements.insert(id, placement);
    return true;
}

void WorkbenchShell::applyInitialPanelSizes() {
    // Resolve all requested sizes together. Applying one area at a time used to
    // redistribute already sized neighbours and could starve the document well.
    QHash<ads::CDockSplitter *, QHash<int, int>> requests;
    for (const auto &preferred : d_->preferredPanels) {
        auto *area = preferred.dock ? preferred.dock->dockAreaWidget() : nullptr;
        auto *splitter = area ? area->parentSplitter() : nullptr;
        if (!splitter || splitter->count() < 2) continue;
        const int requested = splitter->orientation() == Qt::Horizontal
            ? preferred.placement.initialWidth : preferred.placement.initialHeight;
        const int index = splitter->indexOf(area);
        if (requested > 0 && index >= 0) requests[splitter].insert(index, requested);
    }
    for (auto it = requests.cbegin(); it != requests.cend(); ++it) {
        auto *splitter = it.key();
        auto sizes = splitter->sizes();
        const int available = (splitter->orientation() == Qt::Horizontal
            ? splitter->width() : splitter->height())
            - splitter->handleWidth() * (splitter->count() - 1);
        int reserved = 0, flexibleWeight = 0, flexibleCount = 0;
        for (int i = 0; i < sizes.size(); ++i) {
            if (it.value().contains(i)) reserved += it.value().value(i);
            else { flexibleWeight += qMax(1, sizes[i]); ++flexibleCount; }
        }
        if (!flexibleCount || available <= reserved) continue;
        for (int i = 0; i < sizes.size(); ++i)
            sizes[i] = it.value().contains(i) ? it.value().value(i)
                : qMax(1, qRound(double(available - reserved) * qMax(1, sizes[i]) / flexibleWeight));
        splitter->setSizes(sizes);
    }
}

void WorkbenchShell::setFileDropHandler(std::function<void(const QStringList &)> handler) {
    d_->fileDropHandler = std::move(handler);
}

bool WorkbenchShell::setPanelVisible(const QString &id, bool visible) {
    auto *dock = d_->panels.value(id).data();
    if (!dock) return false;
    dock->toggleView(visible);
    return true;
}

bool WorkbenchShell::showPanel(const QString &id, bool raiseAndActivate) {
    auto *dock = d_->panels.value(id).data();
    if (!dock) return false;
    if (auto *w = dock->widget(); w && w->isHidden()) {
        w->show();
    }
    const auto placement = d_->panelPlacements.value(id);
    if (placement.floatingByDefault && !d_->positionedFloatingPanels.contains(id) && dock->isClosed()) {
        d_->positionedFloatingPanels.insert(id);
        auto *floating = d_->outer->addDockWidgetFloating(dock);
        if (dock->isClosed()) {
            dock->toggleView(true);
        }
        if (floating && d_->window) {
            const QSize sz = (placement.initialWidth > 0 && placement.initialHeight > 0)
                                 ? QSize(placement.initialWidth, placement.initialHeight)
                                 : floating->size().expandedTo(QSize(380, 320));
            floating->resize(sz);
            const QRect hostRect = d_->window->frameGeometry();
            const int offset = (d_->positionedFloatingPanels.size() % 5) * 24;
            QPoint pos(hostRect.right() - sz.width() - 36 - offset,
                       hostRect.top() + 110 + offset);
            if (auto *screen = d_->window->screen() ? d_->window->screen() : QGuiApplication::primaryScreen()) {
                const QRect avail = screen->availableGeometry();
                pos.setX(qBound(avail.left() + 12, pos.x(), qMax(avail.left() + 12, avail.right() - sz.width() - 12)));
                pos.setY(qBound(avail.top() + 12, pos.y(), qMax(avail.top() + 12, avail.bottom() - sz.height() - 12)));
            }
            floating->move(pos);
            floating->show();
            if (raiseAndActivate) {
                floating->raise();
                floating->activateWindow();
            }
        }
        return true;
    }
    if (dock->isClosed()) {
        dock->toggleView(true);
    }
    if (dock->isInFloatingContainer()) {
        if (auto *floating = dock->floatingDockContainer()) {
            floating->show();
            if (raiseAndActivate) {
                floating->raise();
                floating->activateWindow();
            }
        }
    } else if (dock->isAutoHide()) {
        if (auto *ah = dock->autoHideDockContainer()) {
            ah->collapseView(false);
        }
    } else {
        dock->setAsCurrentTab();
        if (raiseAndActivate && d_->outer) {
            d_->outer->setDockWidgetFocused(dock);
        }
    }
    return true;
}

bool WorkbenchShell::setPanelTitle(const QString &id, const QString &title) {
    auto *dock = d_->panels.value(id).data();
    if (!dock) return false;
    dock->setWindowTitle(title);
    return true;
}

bool WorkbenchShell::isPanelVisible(const QString &id) const {
    auto *dock = d_->panels.value(id).data();
    return dock && !dock->isClosed();
}

void WorkbenchShell::captureDefaultLayout() {
    d_->defaultOuterState = d_->outer->saveState();
}

void WorkbenchShell::resetToDefaultLayout(std::function<void(bool ok)> done) {
    if (d_->defaultOuterState.isEmpty()) {
        if (done) done(false);
        return;
    }
    const QStringList ids = documentIds();
    QPointer<WorkbenchShell> self(this);
    requestClosePrecheck(ids, DocumentCloseReason::ResetLayout,
                         [this, self, ids, done = std::move(done)](bool proceed) {
        if (!self) return;
        if (!proceed) {
            if (done) done(false);
            return;
        }
        if (isDocumentFocused()) toggleDocumentFocus();
        for (const auto &id : ids) {
            if (d_->documents.contains(id) && d_->documents.value(id).dock) {
                forceCloseDocumentNow(id);
            }
        }
        if (d_->defaultOuterState.isEmpty()) {
            if (done) done(false);
            return;
        }
        const bool restored = d_->outer->restoreState(d_->defaultOuterState);
        if (restored) {
            d_->positionedFloatingPanels.clear();
        }
        sanitizeDocumentHostArea(d_->outer, d_->hostDock);
        if (d_->focus) d_->focus->setIgnoredArea(d_->hostDock->dockAreaWidget());
        if (done) done(restored);
    });
}

bool WorkbenchShell::addTitleAction(QAction *action) {
    if (!action) return false;
    d_->titleQuickBar->addAction(action);
    layoutTitleSearch();
    return true;
}

QStringList WorkbenchShell::pageTitles() const {
    QStringList titles;
    for (auto *page : d_->window->ribbonBar()->categoryPages())
        if (page) titles.append(page->categoryName());
    return titles;
}

bool WorkbenchShell::movePage(const QString &pageId, int index) {
    auto *bar = d_->window->ribbonBar();
    auto *page = d_->pagesById.value(pageId).data();
    if (!page || index < 0 || index >= bar->categoryPages().size()) return false;
    const int from = bar->categoryIndex(page);
    if (from < 0) return false;
    if (from != index) bar->moveCategory(from, index);
    return true;
}

bool WorkbenchShell::setGroupOption(const QString &page, const QString &group, QAction *action) {
    auto *category = d_->window->ribbonBar()->categoryByName(page);
    auto *panel = category ? category->panelByName(group) : nullptr;
    if (!panel || !action) return false;
    auto *commands = dynamic_cast<CommandPanel *>(panel);
    if (!commands) return false;
    commands->setLauncher(action);
    return true;
}

void WorkbenchShell::orderGroups(const QString &pageId, const QStringList &titles) {
    auto *category = d_->pagesById.value(pageId).data();
    if (!category) return;
    int index = 0;
    for (const auto &title : titles) {
        if (auto *panel = category->panelByName(title)) {
            const int from = category->panelIndex(panel);
            if (from != index) category->movePanel(from, index);
            ++index;
        }
    }
}

QStringList WorkbenchShell::pageIds() const {
    QStringList ids;
    for (auto *page : d_->window->ribbonBar()->categoryPages()) {
        if (!page) continue;
        const QString pid = d_->categoryIds.value(page);
        ids.append(pid.isEmpty() ? page->categoryName() : pid);
    }
    return ids;
}

void WorkbenchShell::setFrameworkSettingsCommandVisible(bool visible) {
    auto *action = d_->commands.action(QStringLiteral("workbench.settings"));
    if (action) action->setVisible(visible);
    auto *page = d_->pagesById.value(QStringLiteral("workbench.page.settings")).data();
    if (!page) page = d_->window->ribbonBar()->categoryByName(tr("Settings"));
    auto *panel = page ? page->panelByName(tr("Application")) : nullptr;
    if (panel) panel->setVisible(visible);
}

void WorkbenchShell::setHostManagesAppTheme(bool managed) {
    d_->hostManagesAppTheme = managed;
    if (managed) {
        if (d_->outer && !d_->outer->styleSheet().isEmpty())
            d_->outer->setStyleSheet(QString());
        if (d_->inner && !d_->inner->styleSheet().isEmpty())
            d_->inner->setStyleSheet(QString());
    }
}

void WorkbenchShell::setDockStyleSheet(const QString &styleSheet) {
    d_->dockOverlayStyle = styleSheet;
    if (d_->hostManagesAppTheme) return;
    const QString outerSheet = d_->outerDockBaseStyle + styleSheet;
    if (d_->outer && d_->outer->styleSheet() != outerSheet)
        d_->outer->setStyleSheet(outerSheet);
    const QString innerSheet = d_->innerDockBaseStyle + styleSheet;
    if (d_->inner && d_->inner->styleSheet() != innerSheet)
        d_->inner->setStyleSheet(innerSheet);
}

void WorkbenchShell::setRibbonStyleSheet(const QString &styleSheet) {
    d_->customRibbonStyle = styleSheet;
    if (!d_->window || !d_->window->ribbonBar()) return;
    if (styleSheet.isEmpty()) {
        d_->ribbonVisualsApplied = false;
        applyRibbonVisuals(d_->window, d_->appearance.isDark(),
                           d_->appearance.accent());
        return;
    }
    d_->window->ribbonBar()->setStyleSheet(styleSheet);
    if (auto *bar = d_->window->windowButtonBar())
        bar->setStyleSheet(styleSheet);
}

void WorkbenchShell::setEmptyWorkspaceWidget(QWidget *widget) {
    if (d_->documentHost) d_->documentHost->setEmptyPlaceholderWidget(widget);
}

QWidget *WorkbenchShell::emptyWorkspaceWidget() const {
    return d_->documentHost ? d_->documentHost->emptyPlaceholderWidget() : nullptr;
}

void WorkbenchShell::setTopBannerWidget(QWidget *banner) {
    if (!d_->topBannerHost || !d_->topBannerLayout) return;
    if (d_->topBanner == banner) return;
    if (d_->topBanner) {
        d_->topBannerLayout->removeWidget(d_->topBanner);
        d_->topBanner->hide();
        d_->topBanner->setParent(nullptr);
        d_->topBanner->deleteLater();
        d_->topBanner.clear();
    }
    if (banner) {
        banner->setParent(d_->topBannerHost);
        d_->topBannerLayout->addWidget(banner);
        banner->show();
        d_->topBanner = banner;
        d_->topBannerHost->setVisible(true);
    } else {
        d_->topBannerHost->setVisible(false);
    }
}

QWidget *WorkbenchShell::topBannerWidget() const {
    return d_->topBanner.data();
}

void WorkbenchShell::setTitleBarRightWidget(QWidget *widget) {
    auto *ribbon = d_->window ? d_->window->ribbonBar() : nullptr;
    if (!ribbon) return;
    if (d_->titleRightWidget == widget) return;
    if (d_->titleRightWidget) {
        d_->titleRightWidget->removeEventFilter(this);
#if SARIBBON_USE_3RDPARTY_FRAMELESSHELPER
        if (d_->window) {
            d_->window->setFramelessHitTestVisible(d_->titleRightWidget, false);
        }
#endif
        d_->titleRightWidget->hide();
        d_->titleRightWidget->setParent(nullptr);
        d_->titleRightWidget->deleteLater();
        d_->titleRightWidget.clear();
    }
    d_->titleRightLastFullW = 0;
    if (widget) {
        widget->setParent(ribbon);
#if SARIBBON_USE_3RDPARTY_FRAMELESSHELPER
        if (d_->window) {
            d_->window->setFramelessHitTestVisible(widget, true);
            for (auto *btn : widget->findChildren<QAbstractButton *>()) {
                d_->window->setFramelessHitTestVisible(btn, true);
            }
        }
#endif
        widget->show();
        d_->titleRightWidget = widget;
    }
    layoutTitleSearch();
}

QWidget *WorkbenchShell::titleBarRightWidget() const {
    return d_->titleRightWidget.data();
}

void WorkbenchShell::installPrewarmWidget(QWidget *widget) {
    if (!d_->centralContainer) return;
    if (d_->prewarmWidget == widget) return;
    if (d_->prewarmWidget) {
        d_->prewarmWidget->hide();
        d_->prewarmWidget->setParent(nullptr);
        d_->prewarmWidget->deleteLater();
        d_->prewarmWidget.clear();
    }
    if (!widget) return;
    widget->setParent(d_->centralContainer);
    widget->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    widget->setFocusPolicy(Qt::NoFocus);
    widget->setFixedSize(1, 1);
    widget->move(0, 0);
    widget->lower();
    widget->show();
    d_->prewarmWidget = widget;
}

bool WorkbenchShell::setCurrentPageById(const QString &pageId) {
    auto *ribbon = d_->window->ribbonBar();
    auto *page = d_->pagesById.value(pageId).data();
    if (!page) return false;
    const int idx = ribbon->categoryIndex(page);
    if (idx < 0) return false;
    ribbon->setCurrentIndex(idx);
    return true;
}

bool WorkbenchShell::setCurrentPage(const QString &title) {
    if (setCurrentPageById(title)) return true;
    auto *ribbon = d_->window->ribbonBar();
    auto *page = ribbon->categoryByName(title);
    if (!page) return false;
    ribbon->setCurrentIndex(ribbon->categoryIndex(page));
    return true;
}

void WorkbenchShell::showStatus(const QString &message, int timeoutMs) {
    showStatusMessage(message, false, timeoutMs);
}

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
    for (const auto &page : d_->settingsPages) if (page.id == id) {
        d_->registrationFailed = true;
        return false;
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
        button->setFixedSize(qRound(22 * d_->interfaceScale / 100.0), qRound(22 * d_->interfaceScale / 100.0));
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
                if (tabPtr && tabPtr->parentWidget()) tabPtr->parentWidget()->updateGeometry();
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
                    ? tr("Unpin tab") : tr("Pin tab"),
                this, [this, id]() { setDocumentPinned(id, !isDocumentPinned(id)); });
            menu.addAction(tr("Focus active document"), this,
                [this, id]() { activateDocument(id); toggleDocumentFocus(); });
            menu.addAction(tr("Float window"), this,
                [this, id]() { floatDocument(id); });
            menu.addAction(tr("Close"), this,
                [this, id]() { closeDocument(id); });
            menu.exec(tab->mapToGlobal(point));
        });
    }
    button->setFixedSize(qRound(22 * d_->interfaceScale / 100.0), qRound(22 * d_->interfaceScale / 100.0));
    const bool pinned = d_->pinnedIds.contains(dock->objectName());
    button->setAccessibleName(pinned ? tr("Unpin tab") : tr("Pin tab"));
    {
        const QSignalBlocker blocker(button);
        button->setChecked(pinned);
    }
    const QIcon configured = pinned ? d_->chromeIcons.pinFilled
                                   : d_->chromeIcons.pinRegular;
    button->setIcon(configured.isNull()
        ? pinIcon(pinned, d_->appearance.accent()) : configured);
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
        ? it->dock->dockAreaWidget() : nullptr;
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
    if (!target || dock->isInFloatingContainer() || targetIt->dock->isInFloatingContainer()) return false;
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

bool installWorkbenchTranslator(QCoreApplication &app, const QString &locale) {
    ::initWorkbenchResources();
    static QPointer<QTranslator> activeTranslator;
    if (activeTranslator) {
        app.removeTranslator(activeTranslator);
        delete activeTranslator;
        activeTranslator.clear();
    }
    const QString lower = locale.trimmed().toLower();
    const QString normalized = lower.startsWith(QStringLiteral("en"))
                                   ? QStringLiteral("en_US")
                                   : QStringLiteral("zh_CN");
    auto *translator = new QTranslator(&app);
    const QString qmPath =
        QStringLiteral(":/workbench/i18n/workbenchkit_%1.qm").arg(normalized);
    if (!translator->load(qmPath)) {
        delete translator;
        return false;
    }
    if (!app.installTranslator(translator)) {
        delete translator;
        return false;
    }
    activeTranslator = translator;
    return true;
}

} // namespace workbench
