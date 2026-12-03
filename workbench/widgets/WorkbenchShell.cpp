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
#include <DockSplitter.h>
#include <DockWidget.h>
#include <DockWidgetTab.h>
#include <FloatingDockContainer.h>
#include <AutoHideTab.h>
#include <AutoHideDockContainer.h>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QFocusEvent>
#include <QContextMenuEvent>
#include <SARibbonBar.h>
#include <SARibbonCategory.h>
#include <SARibbonMainWindow.h>
#include <SARibbonPanel.h>
#include <SARibbonQuickAccessBar.h>
#include <SARibbonTabBar.h>
#include <SARibbonSystemButtonBar.h>
#include <SARibbonThemeManager.h>

#include <QAction>
#include <QAbstractButton>
#include <QAbstractScrollArea>
#include <QApplication>
#include <QBoxLayout>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileInfo>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QEvent>
#include <QLabel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QMimeData>
#include <QProgressBar>
#include <QSaveFile>
#include <QScreen>
#include <QScrollArea>
#include <QPointer>
#include <QPainter>
#include <QPainterPath>
#include <QScopeGuard>
#include <QSignalBlocker>
#include <QShortcut>
#include <QStyleHints>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>
#include <QtEndian>
#include <QUrl>
#include <QSet>
#include <QStatusBar>
#include <QStyle>
#include <QToolBar>
#include <QVBoxLayout>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

#include <atomic>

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
    const QString hover = dark ? QStringLiteral("#252E3F")
                               : QStringLiteral("#E2E8F0");
    const QString border = dark ? QStringLiteral("#262E3E")
                                : QStringLiteral("#D2DAE6");
    const QString searchBg = dark ? QStringLiteral("#0F131B")
                                  : QStringLiteral("#F8FAFC");
    const QString accentHex = accent.name(QColor::HexRgb);
    const QString sheet = QStringLiteral(R"QSS(
SARibbonBar, SARibbonTabBar { background: %1; color: %3; border: none; }
SARibbonStackedWidget, SARibbonCategory {
  background: %2; color: %3; border: none; border-bottom: 1px solid %6;
}
SARibbonPanel {
  background: %2; color: %3; border: none;
  border-right: 1px solid %6; margin: 2px 0px;
}
SARibbonPanelLabel {
  color: %4; background: transparent; border: none;
  font-size: 9pt; padding-top: 1px;
}
SARibbonSeparatorWidget { background: %6; }
SARibbonTabBar::tab {
  color: %4; background: transparent; padding: 3px 14px;
  min-width: 58px; margin: 0px 2px 0px 0px;
  border-top-left-radius: 6px; border-top-right-radius: 6px;
  border-bottom: 2px solid transparent;
}
SARibbonTabBar::tab:hover { background: %5; color: %3; }
SARibbonTabBar::tab:selected {
  background: %2; color: %3; font-weight: 600;
  border-bottom: 2px solid %7;
}
SARibbonToolButton {
  color: %3; background: transparent; border: 1px solid transparent;
  border-radius: 6px; padding: 3px 6px;
}
SARibbonToolButton:hover { background: %5; border-color: %6; }
SARibbonToolButton:pressed { background: %6; }
QLineEdit#CommandSearch {
  color: %3; background: %8; border: 1px solid %6;
  border-radius: 7px; padding: 2px 10px;
}
QLineEdit#CommandSearch:hover { border-color: %4; }
QLineEdit#CommandSearch:focus { border-color: %7; background: %2; }
QToolBar#TitleQuickBar { background: transparent; border: none; spacing: 3px; }
QToolBar#TitleQuickBar QToolButton, QToolButton#TitleSearchButton {
  background: transparent; color: %3; border: none; border-radius: 6px;
  padding: 2px;
}
QToolBar#TitleQuickBar QToolButton:hover, QToolButton#TitleSearchButton:hover {
  background: %5;
}
QToolBar#TitleQuickBar QToolButton:pressed, QToolButton#TitleSearchButton:pressed {
  background: %6;
}
SARibbonSystemToolButton {
  color: %3; qproperty-glyphColor: %3; background: transparent;
  border: none; border-radius: 5px;
}
SARibbonSystemToolButton:hover { background: %5; }
SARibbonSystemToolButton#SACloseWindowButton:hover {
  background: #C42B1C; color: #FFFFFF; qproperty-glyphColor: #FFFFFF;
}
)QSS").arg(top, panel, text, muted, hover, border, accentHex, searchBg);
    window->ribbonBar()->setStyleSheet(sheet);
    if (auto *bar = window->windowButtonBar()) {
        bar->setStyleSheet(QStringLiteral(R"QSS(
SARibbonSystemToolButton {
  color: %1; qproperty-glyphColor: %1; background: transparent;
  border: none; border-radius: 5px;
}
SARibbonSystemToolButton:hover { background: %2; }
SARibbonSystemToolButton#SACloseWindowButton:hover {
  background: #C42B1C; color: #FFFFFF; qproperty-glyphColor: #FFFFFF;
}
)QSS").arg(text, hover));
        for (auto *systemButton : bar->findChildren<SARibbonSystemToolButton *>()) {
            systemButton->setGlyphColor(QColor(text));
            systemButton->update();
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
    QPointer<SARibbonBar> ribbon;
    ads::CDockManager *outer = nullptr;
    ads::CDockManager *inner = nullptr;
    ads::CDockWidget *hostDock = nullptr;
    QWidget *centralContainer = nullptr;
    QWidget *topBannerHost = nullptr;
    QVBoxLayout *topBannerLayout = nullptr;
    QPointer<QWidget> topBanner;
    DocumentHost *documentHost = nullptr;
    DockFocusFrame *focus = nullptr;
    CommandSearch *search = nullptr;
    QToolButton *searchButton = nullptr;
    QToolBar *titleQuickBar = nullptr;
    QLabel *applicationIcon = nullptr;
    QLabel *titleContext = nullptr;
    QHash<QString, QLabel *> statusFields;
    struct StatusPill {
        QFrame *container = nullptr;
        QLabel *dot = nullptr;
        QLabel *label = nullptr;
    };
    QHash<QString, StatusPill> statusPills;
    struct ActiveTask {
        quint64 id = 0;
        QString title;
        QString detail;
        int percent = -1;
        TaskCancelCallback onCancel;
        bool canceling = false;
    };
    QVector<ActiveTask> activeTasks;
    quint64 nextTaskId = 0;
    QFrame *progressCapsule = nullptr;
    QLabel *progressTitle = nullptr;
    QProgressBar *progressBar = nullptr;
    QLabel *progressPercent = nullptr;
    QLabel *progressCount = nullptr;
    QToolButton *progressCancel = nullptr;
    QPointer<QFrame> progressPopup;
    QPointer<QLabel> progressPopupHeader;
    QPointer<QWidget> progressPopupList;
    QPointer<QVBoxLayout> progressPopupListLayout;
    QTimer *statusReset = nullptr;
    ChromeIcons chromeIcons;
    QString outerDockBaseStyle;
    QString innerDockBaseStyle;
    QString dockOverlayStyle;
    QString customRibbonStyle;
    bool activatingDocument = false;
    QHash<QString, DocumentType> types;
    QHash<QString, OpenDocument> documents;
    quint64 nextGeneration = 0;
    QSet<QString> pinnedIds;
    QStringList pinnedOrder;
    bool reorderingPins = false;
    bool pinReorderQueued = false;
    QSet<QString> panelIds;
    QHash<QString, QPointer<ads::CDockWidget>> panels;
    QHash<QString, PanelPlacement> panelPlacements;
    QSet<QString> positionedFloatingPanels;
    QHash<QString, QPointer<ads::CDockAreaWidget>> panelGroups;
    QPointer<ads::CDockAreaWidget> hiddenFloatingArea;
    struct PreferredPanel { QPointer<ads::CDockWidget> dock; PanelPlacement placement; };
    QVector<PreferredPanel> preferredPanels;
    QHash<QString, QPointer<QMenu>> commandMenus;
    QSet<QString> moduleIds;
    bool registrationFailed = false;
    QPointer<ads::CDockWidget> activeDocument;
    QByteArray focusDockState;
    QByteArray defaultOuterState;
    QString focusedDocumentId;
    int interfaceScale = -1;
    bool hostManagesAppTheme = false;
    bool ribbonVisualsApplied = false;
    bool lastRibbonDark = true;
    QColor lastRibbonAccent;
    QList<QPointer<ads::CDockAreaWidget>> hiddenFocusAreas;
    std::function<bool()> closeHandler;
    std::function<void(const QStringList &)> fileDropHandler;
    DocumentCloseGuard documentCloseGuard;
    bool closeGuardInFlight = false;
    bool bypassFloatingCloseCheck = false;
    struct SettingsPage { QString id; QString title; SettingsPageFactory factory; };
    QVector<SettingsPage> settingsPages;

    explicit Impl(ApplicationInfo application)
        : info(std::move(application)), settings(info),
          icons(info.iconRoot), notifications(info.displayName) {}
};

WorkbenchShell::WorkbenchShell(ApplicationInfo info, QObject *parent)
    : QObject(parent), d_(std::make_unique<Impl>(std::move(info))) {
#ifdef SA_RIBBON_BAR_NO_EXPORT
    Q_INIT_RESOURCE(SARibbonResource);
#endif
    d_->window = new SARibbonMainWindow;
    d_->ribbon = d_->window->ribbonBar();
    qApp->installEventFilter(this);
    d_->window->setWindowTitle(d_->info.displayName);
    d_->window->setAcceptDrops(true);
    d_->window->resize(1200, 800);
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
    d_->window->ribbonBar()->setApplicationButton(nullptr);
    d_->window->ribbonBar()->setTabOnTitle(false);
    d_->window->ribbonBar()->setTitleVisible(false);
    d_->window->ribbonBar()->setTitleBarHeight(36);
    d_->window->ribbonBar()->setTabBarHeight(27);
    d_->window->ribbonBar()->setEnableShowPanelTitle(true);
    d_->window->ribbonBar()->setPanelTitleHeight(18);
    syncRibbonVisuals();
    ads::CDockManager::setConfigFlag(ads::CDockManager::EqualSplitOnInsertion, true);
    ads::CDockManager::setConfigFlag(ads::CDockManager::DisableTabTextEliding, true);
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
    d_->search->setPlaceholderText(QStringLiteral("搜索命令（Ctrl+K）"));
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
    connect(&d_->appearance, &Appearance::changed, d_->titleContext,
            [this]() {
        d_->titleContext->setStyleSheet(d_->appearance.isDark()
            ? QStringLiteral("color: #94A3B8; background: transparent; font-weight: 500;")
            : QStringLiteral("color: #475569; background: transparent; font-weight: 500;"));
    });
    d_->titleContext->setStyleSheet(d_->appearance.isDark()
        ? QStringLiteral("color: #94A3B8; background: transparent; font-weight: 500;")
        : QStringLiteral("color: #475569; background: transparent; font-weight: 500;"));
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
    d_->searchButton->setToolTip(QStringLiteral("搜索命令（Ctrl+K）"));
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
    d_->progressCapsule->setToolTip(QStringLiteral("点击查看全部后台任务"));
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
    d_->progressCancel->setToolTip(QStringLiteral("终止当前任务"));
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
    setStatusField(QStringLiteral("active"), QStringLiteral("无文档"));
    setStatusField(QStringLiteral("count"), QStringLiteral("0 窗口"));
    setStatusField(QStringLiteral("message"), QStringLiteral("就绪"));
    setStatusField(QStringLiteral("product"), d_->info.displayName);
    const auto updateDocumentStatus = [this]() {
        QTimer::singleShot(0, this, [this]() {
            const auto it = d_->documents.constFind(activeDocumentId());
            setStatusField(QStringLiteral("active"),
                it != d_->documents.cend() && it->dock
                    ? it->dock->windowTitle()
                    : QStringLiteral("无文档"));
            setStatusField(QStringLiteral("count"),
                QStringLiteral("%1 窗口").arg(d_->documents.size()));
        });
    };
    connect(this, &WorkbenchShell::documentOpened, this, updateDocumentStatus);
    connect(this, &WorkbenchShell::documentClosed, this, updateDocumentStatus);
    connect(this, &WorkbenchShell::activeDocumentChanged, this,
            [updateDocumentStatus](const QString &) { updateDocumentStatus(); });
    d_->statusReset = new QTimer(status);
    d_->statusReset->setSingleShot(true);
    connect(d_->statusReset, &QTimer::timeout, this, [this]() {
        showStatusMessage(QStringLiteral("就绪"), false, 0);
    });
    layoutTitleSearch();
    auto *searchAction = new QAction(QStringLiteral("命令搜索"), d_->window);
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
                                QStringLiteral("工作区"), QStringLiteral("导航"));
    attachActionToShellWindows(searchAction);
    connect(&d_->commands, &CommandRegistry::shortcutChanged, this,
            [this](const QString &id, const QKeySequence &shortcut) {
        if (id != QStringLiteral("workbench.command_search") || !d_->search) return;
        const QString text = shortcut.toString(QKeySequence::NativeText);
        d_->search->setPlaceholderText(
            text.isEmpty() ? QStringLiteral("搜索命令")
                           : QStringLiteral("搜索命令（%1）").arg(text));
    });
    connect(d_->searchButton, &QToolButton::clicked, this, [this]() {
        d_->search->openSearch();
        layoutTitleSearch();
    });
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
    if (id.trimmed().isEmpty() || d_->moduleIds.contains(id)) {
        showStatus(QStringLiteral("模块 ID 为空或重复：%1").arg(id));
        return false;
    }
    d_->registrationFailed = false;
    d_->moduleIds.insert(id);
    module.registerWith(*this);
    if (d_->registrationFailed) {
        showStatus(QStringLiteral("模块注册失败：%1（命令、面板或文档类型重复）").arg(id));
        return false;
    }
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
    return addCommand(id, action, {page, group, CommandSize::Small, {}});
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
    auto *ribbon = d_->window->ribbonBar();
    auto *category = ribbon->categoryByName(page);
    if (!category) category = ribbon->addCategoryPage(page);
    auto *panel = category->panelByName(group);
    if (!panel) panel = category->addPanel(group);
    if (placement.size == CommandSize::MenuOnly) {
        const QString menuName = placement.menu.isEmpty() ? group : placement.menu;
        const QString key = page + QLatin1Char('/') + group + QLatin1Char('/') + menuName;
        auto *menu = d_->commandMenus.value(key).data();
        if (!menu) {
            menu = new QMenu(menuName, panel);
            panel->addSmallMenu(menu);
            d_->commandMenus.insert(key, menu);
        }
        menu->addAction(action);
    } else if (placement.size == CommandSize::Large) {
        panel->addLargeAction(action);
    } else {
        panel->addSmallAction(action);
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

void WorkbenchShell::addStatusPill(const QString &id, bool permanent, bool withDot) {
    if (id.isEmpty() || d_->statusPills.contains(id)) return;
    auto *status = d_->window ? d_->window->statusBar() : nullptr;
    if (!status) return;
    auto *pill = new QFrame(status);
    pill->setObjectName(QStringLiteral("WorkbenchStatusPill"));
    auto *lay = new QHBoxLayout(pill);
    lay->setContentsMargins(6, 0, 6, 0);
    lay->setSpacing(5);
    QLabel *dot = nullptr;
    if (withDot) {
        dot = new QLabel(pill);
        dot->setObjectName(QStringLiteral("WorkbenchStatusDot"));
        dot->setProperty("statusState", QStringLiteral("idle"));
        lay->addWidget(dot);
    }
    auto *label = new QLabel(pill);
    label->setObjectName(QStringLiteral("WorkbenchStatus_%1").arg(id));
    lay->addWidget(label);
    if (permanent) {
        status->addPermanentWidget(pill);
    } else {
        status->addWidget(pill, 0);
    }
    d_->statusPills.insert(id, {pill, dot, label});
    d_->statusFields.insert(id, label);
}

void WorkbenchShell::setStatusField(const QString &id, const QString &text) {
    auto *label = d_->statusFields.value(id, nullptr);
    if (!label) return;
    if (label->text() == text) return;
    label->setText(text);
    if (d_->statusPills.contains(id)) {
        auto &pill = d_->statusPills[id];
        if (pill.container) pill.container->setToolTip(text);
    }
    label->setToolTip(text);
}

void WorkbenchShell::setStatusFieldRich(const QString &id, const QString &text,
                                        const QString &tooltip,
                                        const QString &statusState) {
    auto *label = d_->statusFields.value(id, nullptr);
    if (!label) return;
    const QString tip = tooltip.isEmpty() ? text : tooltip;
    if (label->text() != text) label->setText(text);
    if (label->toolTip() != tip) label->setToolTip(tip);
    if (d_->statusPills.contains(id)) {
        auto &pill = d_->statusPills[id];
        if (pill.container && pill.container->toolTip() != tip) {
            pill.container->setToolTip(tip);
        }
        if (pill.container && !statusState.isEmpty() &&
            pill.container->property("statusState").toString() != statusState) {
            pill.container->setProperty("statusState", statusState);
            pill.container->style()->unpolish(pill.container);
            pill.container->style()->polish(pill.container);
        }
        if (pill.dot && !statusState.isEmpty() &&
            pill.dot->property("statusState").toString() != statusState) {
            pill.dot->setProperty("statusState", statusState);
            pill.dot->style()->unpolish(pill.dot);
            pill.dot->style()->polish(pill.dot);
        }
    }
}

void WorkbenchShell::setStatusFieldVisible(const QString &id, bool visible) {
    if (d_->statusPills.contains(id)) {
        if (auto *c = d_->statusPills[id].container) c->setVisible(visible);
        return;
    }
    if (auto *label = d_->statusFields.value(id, nullptr)) {
        label->setVisible(visible);
    }
}

quint64 WorkbenchShell::beginTask(const QString &title, int initialPercent,
                                  TaskCancelCallback onCancel) {
    const quint64 id = ++d_->nextTaskId;
    d_->activeTasks.append({id, title, QString(), initialPercent, std::move(onCancel), false});
    refreshProgressUi();
    return id;
}

void WorkbenchShell::updateTask(quint64 taskId, int percent, const QString &detail) {
    for (auto &t : d_->activeTasks) {
        if (t.id == taskId) {
            t.percent = percent;
            if (!detail.isEmpty()) t.detail = detail;
            refreshProgressUi();
            return;
        }
    }
}

void WorkbenchShell::finishTask(quint64 taskId) {
    for (int i = 0; i < d_->activeTasks.size(); ++i) {
        if (d_->activeTasks[i].id == taskId) {
            d_->activeTasks.removeAt(i);
            refreshProgressUi();
            return;
        }
    }
}

bool WorkbenchShell::cancelTask(quint64 taskId) {
    for (int i = 0; i < d_->activeTasks.size(); ++i) {
        if (d_->activeTasks[i].id == taskId) {
            if (d_->activeTasks[i].canceling) return false;
            auto cb = d_->activeTasks[i].onCancel;
            if (cb) {
                d_->activeTasks[i].canceling = true;
                d_->activeTasks[i].detail = QStringLiteral("正在终止...");
                refreshProgressUi();
                cb();
                return true;
            }
            return false;
        }
    }
    return false;
}

int WorkbenchShell::activeTaskCount() const {
    return d_->activeTasks.size();
}

void WorkbenchShell::refreshProgressUi() {
    if (!d_->progressCapsule) return;
    if (d_->activeTasks.isEmpty()) {
        d_->progressCapsule->setVisible(false);
        if (d_->progressPopup) {
            d_->progressPopup->close();
        }
        return;
    }
    const auto &primary = d_->activeTasks.first();
    const QString label = primary.detail.isEmpty()
                              ? primary.title
                              : QStringLiteral("%1 · %2").arg(primary.title, primary.detail);
    d_->progressTitle->setText(
        d_->progressTitle->fontMetrics().elidedText(label, Qt::ElideRight, 176));
    if (primary.percent < 0) {
        d_->progressBar->setRange(0, 0);
        d_->progressPercent->setText(QStringLiteral("…"));
    } else {
        d_->progressBar->setRange(0, 100);
        d_->progressBar->setValue(qBound(0, primary.percent, 100));
        d_->progressPercent->setText(QStringLiteral("%1%").arg(qBound(0, primary.percent, 100)));
    }
    d_->progressCancel->setVisible(static_cast<bool>(primary.onCancel));
    d_->progressCancel->setEnabled(!primary.canceling);
    if (d_->activeTasks.size() > 1) {
        d_->progressCount->setText(QStringLiteral("+%1").arg(d_->activeTasks.size() - 1));
        d_->progressCount->setVisible(true);
    } else {
        d_->progressCount->setVisible(false);
    }
    d_->progressCapsule->setVisible(true);

    // Update visible task popup IN-PLACE instead of destroying & recreating on every progress tick
    if (d_->progressPopup && d_->progressPopup->isVisible() && d_->progressPopupListLayout) {
        if (d_->progressPopupHeader) {
            d_->progressPopupHeader->setText(
                QStringLiteral("运行中的任务（%1）").arg(d_->activeTasks.size()));
        }
        while (auto *item = d_->progressPopupListLayout->takeAt(0)) {
            if (auto *w = item->widget()) w->deleteLater();
            delete item;
        }
        for (const auto &task : d_->activeTasks) {
            auto *rowWidget = new QWidget(d_->progressPopupList);
            auto *row = new QHBoxLayout(rowWidget);
            row->setContentsMargins(0, 0, 0, 0);
            row->setSpacing(6);
            const QString title = task.detail.isEmpty()
                                      ? task.title
                                      : QStringLiteral("%1 · %2").arg(task.title, task.detail);
            auto *lbl = new QLabel(title, rowWidget);
            lbl->setObjectName(QStringLiteral("WorkbenchProgressTitle"));
            auto *bar = new QProgressBar(rowWidget);
            bar->setObjectName(QStringLiteral("WorkbenchProgressBar"));
            bar->setTextVisible(false);
            bar->setFixedWidth(96);
            if (task.percent < 0) {
                bar->setRange(0, 0);
            } else {
                bar->setRange(0, 100);
                bar->setValue(qBound(0, task.percent, 100));
            }
            auto *pct = new QLabel(task.percent < 0
                                       ? QStringLiteral("…")
                                       : QStringLiteral("%1%").arg(qBound(0, task.percent, 100)),
                                   rowWidget);
            pct->setObjectName(QStringLiteral("WorkbenchProgressPercent"));
            row->addWidget(lbl, 1);
            row->addWidget(bar);
            row->addWidget(pct);
            if (task.onCancel) {
                auto *btn = new QToolButton(rowWidget);
                btn->setObjectName(QStringLiteral("WorkbenchProgressCancelBtn"));
                btn->setText(QStringLiteral("×"));
                btn->setToolTip(QStringLiteral("终止任务"));
                btn->setEnabled(!task.canceling);
                const quint64 tid = task.id;
                connect(btn, &QToolButton::clicked, this, [this, tid]() { cancelTask(tid); });
                row->addWidget(btn);
            }
            d_->progressPopupListLayout->addWidget(rowWidget);
        }
        d_->progressPopup->adjustSize();
    }
}

void WorkbenchShell::toggleProgressPopup() {
    if (d_->progressPopup && d_->progressPopup->isVisible()) {
        d_->progressPopup->close();
        return;
    }
    if (d_->activeTasks.isEmpty() || !d_->progressCapsule) return;
    auto *popup = new QFrame(d_->window, Qt::Popup | Qt::FramelessWindowHint);
    popup->setAttribute(Qt::WA_DeleteOnClose, true);
    popup->setAttribute(Qt::WA_NoMouseReplay, true);
    popup->setObjectName(QStringLiteral("WorkbenchProgressPopup"));
    popup->setMinimumWidth(340);
    popup->setMaximumHeight(320);
    auto *lay = new QVBoxLayout(popup);
    lay->setContentsMargins(10, 8, 10, 8);
    lay->setSpacing(6);
    auto *hdr = new QLabel(QStringLiteral("运行中的任务（%1）").arg(d_->activeTasks.size()), popup);
    hdr->setObjectName(QStringLiteral("PanelTitle"));
    lay->addWidget(hdr);

    auto *scroll = new QScrollArea(popup);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setMaximumHeight(260);
    auto *listWidget = new QWidget(scroll);
    auto *listLay = new QVBoxLayout(listWidget);
    listLay->setContentsMargins(0, 0, 0, 0);
    listLay->setSpacing(6);
    scroll->setWidget(listWidget);
    lay->addWidget(scroll);

    d_->progressPopup = popup;
    d_->progressPopupHeader = hdr;
    d_->progressPopupList = listWidget;
    d_->progressPopupListLayout = listLay;

    popup->show();
    refreshProgressUi();
    popup->adjustSize();

    const QPoint anchor = d_->progressCapsule->mapToGlobal(QPoint(0, 0));
    QPoint target(anchor.x() + d_->progressCapsule->width() - popup->width(),
                  anchor.y() - popup->height() - 6);
    if (auto *screen = d_->window && d_->window->screen()
                           ? d_->window->screen()
                           : QGuiApplication::primaryScreen()) {
        const QRect avail = screen->availableGeometry();
        target.setX(qBound(avail.left() + 8, target.x(),
                           qMax(avail.left() + 8, avail.right() - popup->width() - 8)));
        target.setY(qBound(avail.top() + 8, target.y(),
                           qMax(avail.top() + 8, avail.bottom() - popup->height() - 8)));
    }
    popup->move(target);
}

void WorkbenchShell::showStatusMessage(const QString &message, bool error,
                                       int timeoutMs) {
    auto *label = d_->statusFields.value(QStringLiteral("message"), nullptr);
    if (!label) return;
    setStatusField(QStringLiteral("message"), message);
    label->setStyleSheet(error ? QStringLiteral("color: #d94b60;") : QString());
    if (d_->statusReset) {
        d_->statusReset->stop();
        if (timeoutMs > 0) d_->statusReset->start(timeoutMs);
    }
}

QStringList WorkbenchShell::pageTitles() const {
    QStringList titles;
    for (auto *page : d_->window->ribbonBar()->categoryPages())
        if (page) titles.append(page->categoryName());
    return titles;
}

void WorkbenchShell::setFrameworkSettingsCommandVisible(bool visible) {
    auto *action = d_->commands.action(QStringLiteral("workbench.settings"));
    if (action) action->setVisible(visible);
    auto *page = d_->window->ribbonBar()->categoryByName(QStringLiteral("设置"));
    auto *panel = page ? page->panelByName(QStringLiteral("应用")) : nullptr;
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
    ribbon->setPanelTitleHeight(qMax(qRound(18 * scale), fontH + 4));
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

bool WorkbenchShell::setCurrentPage(const QString &title) {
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
            layout->setContentsMargins(4, 0, 3, 0);
            layout->setSpacing(2);
            auto *close = tab->findChild<QAbstractButton *>(
                QStringLiteral("tabCloseButton"));
            const int closeIndex = close ? layout->indexOf(close) : -1;
            if (closeIndex >= 0) layout->insertWidget(closeIndex, button);
            else layout->addWidget(button);
        }
        if (auto *label = tab->findChild<QLabel *>(
                QStringLiteral("dockWidgetTabLabel")))
            label->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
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
                    ? QStringLiteral("取消固定") : QStringLiteral("固定标签"),
                this, [this, id]() { setDocumentPinned(id, !isDocumentPinned(id)); });
            menu.addAction(QStringLiteral("专注当前文档"), this,
                [this, id]() { activateDocument(id); toggleDocumentFocus(); });
            menu.addAction(QStringLiteral("浮动窗口"), this,
                [this, id]() { floatDocument(id); });
            menu.addAction(QStringLiteral("关闭"), this,
                [this, id]() { closeDocument(id); });
            menu.exec(tab->mapToGlobal(point));
        });
    }
    button->setFixedSize(qRound(22 * d_->interfaceScale / 100.0), qRound(22 * d_->interfaceScale / 100.0));
    const bool pinned = d_->pinnedIds.contains(dock->objectName());
    button->setAccessibleName(pinned ? QStringLiteral("取消固定标签") : QStringLiteral("固定标签"));
    {
        const QSignalBlocker blocker(button);
        button->setChecked(pinned);
    }
    const QIcon configured = pinned ? d_->chromeIcons.pinFilled
                                   : d_->chromeIcons.pinRegular;
    button->setIcon(configured.isNull()
        ? pinIcon(pinned, d_->appearance.accent()) : configured);
    button->setToolTip(pinned ? QStringLiteral("取消固定标签")
                              : QStringLiteral("固定标签"));
    tab->setProperty("pinned", pinned);
    tab->updateGeometry();
    if (auto *bar = tab->parentWidget()) bar->updateGeometry();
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
    if (ownsDock) {
        if (event->type() == QEvent::Show) {
            widget->setFocusPolicy(Qt::StrongFocus);
            widget->setAccessibleName(dock->windowTitle());
            widget->setToolTip(dock->windowTitle() + QStringLiteral("（方向键切换，Enter 打开，Shift+F10 菜单）"));
        }
        auto state = [widget](const char *name, bool value) {
            if (widget->property(name).toBool() == value) return;
            widget->setProperty(name, value);
            widget->style()->unpolish(widget); widget->style()->polish(widget); widget->update();
        };
        if (event->type() == QEvent::MouseButtonPress)
            state("uiPressed", static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton);
        if (event->type() == QEvent::MouseButtonRelease || event->type() == QEvent::Hide || event->type() == QEvent::UngrabMouse)
            state("uiPressed", false);
        if (event->type() == QEvent::FocusIn) {
            const auto reason = static_cast<QFocusEvent *>(event)->reason();
            state("uiKeyboardFocus", reason != Qt::MouseFocusReason && reason != Qt::ActiveWindowFocusReason);
        }
        if (event->type() == QEvent::FocusOut) state("uiKeyboardFocus", false);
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
    const int control = qRound(27 * d_->interfaceScale / 100.0);
    const int searchWidth = qMin(380, qMax(260, width / 4));
    const int x = (width - searchWidth) / 2;
    const int y = (height - control) / 2;
    const int quickX = height;
    if (d_->applicationIcon)
        d_->applicationIcon->setGeometry(4, y, control, control);
    const int quickWidth = d_->titleQuickBar ? d_->titleQuickBar->sizeHint().width() : 0;
    if (d_->titleQuickBar)
        d_->titleQuickBar->setGeometry(quickX, y, quickWidth, control);
    if (d_->titleContext) {
        const int labelX = quickX + quickWidth + 8;
        const int labelWidth = qMax(0, x - labelX - 12);
        d_->titleContext->setGeometry(labelX, y, labelWidth, control);
        d_->titleContext->setText(d_->titleContext->fontMetrics().elidedText(
            d_->titleContext->toolTip(), Qt::ElideRight, labelWidth));
        d_->titleContext->setVisible(labelWidth >= 80);
    }
    if (width < 1100 && !d_->search->hasFocus()) {
        d_->search->hide();
        d_->searchButton->setGeometry(width / 2 - control / 2, y,
                                      control, control);
        d_->searchButton->show();
    } else {
        d_->searchButton->hide();
        d_->search->setGeometry(x, y, searchWidth, control);
        d_->search->show();
        d_->search->raise();
    }
}

bool WorkbenchShell::openDocument(const QString &typeId,
                                  const QString &instanceId,
                                  const QString &title,
                                  const QJsonObject &state) {
    if (instanceId.isEmpty() || d_->documents.contains(instanceId) ||
        !d_->types.contains(typeId)) {
        showStatus(QStringLiteral("无法打开文档：类型或实例 ID 无效（%1 / %2）")
                   .arg(typeId, instanceId));
        return false;
    }
    auto *content = d_->types.value(typeId).create(state, d_->inner);
    if (!content) {
        showStatus(QStringLiteral("文档创建失败：%1").arg(typeId));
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

QString WorkbenchShell::layoutFilePath() const {
    return QDir(d_->settings.storageDirectory()).filePath(
        QStringLiteral("layout.json"));
}

namespace {

struct AdsXmlNode {
    QString name;
    QList<QPair<QString, QString>> attrs;
    QString text;
    QList<AdsXmlNode> children;

    QString attr(const QString &key) const {
        for (const auto &kv : attrs) {
            if (kv.first == key) return kv.second;
        }
        return {};
    }
    void setAttr(const QString &key, const QString &val) {
        for (auto &kv : attrs) {
            if (kv.first == key) {
                kv.second = val;
                return;
            }
        }
        attrs.append({key, val});
    }
};

bool parseAdsXmlNode(QXmlStreamReader &reader, AdsXmlNode *out) {
    out->name = reader.name().toString();
    for (const auto &a : reader.attributes()) {
        out->attrs.append({a.name().toString(), a.value().toString()});
    }
    while (!reader.atEnd()) {
        const auto tok = reader.readNext();
        if (tok == QXmlStreamReader::StartElement) {
            AdsXmlNode child;
            if (!parseAdsXmlNode(reader, &child)) return false;
            out->children.append(std::move(child));
        } else if (tok == QXmlStreamReader::Characters) {
            out->text += reader.text().toString();
        } else if (tok == QXmlStreamReader::EndElement) {
            return true;
        }
    }
    return !reader.hasError();
}

bool pruneAdsNode(AdsXmlNode &node, const QSet<QString> &keepIds) {
    if (node.name == QStringLiteral("Widget")) {
        return keepIds.contains(node.attr(QStringLiteral("Name")));
    }
    if (node.name == QStringLiteral("Area")) {
        QList<AdsXmlNode> kept;
        QStringList keptWidgetNames;
        for (auto &ch : node.children) {
            if (pruneAdsNode(ch, keepIds)) {
                if (ch.name == QStringLiteral("Widget")) {
                    keptWidgetNames.append(ch.attr(QStringLiteral("Name")));
                }
                kept.append(std::move(ch));
            }
        }
        if (keptWidgetNames.isEmpty()) return false;
        node.children = std::move(kept);
        node.setAttr(QStringLiteral("Tabs"), QString::number(keptWidgetNames.size()));
        const QString cur = node.attr(QStringLiteral("Current"));
        if (!keptWidgetNames.contains(cur)) {
            node.setAttr(QStringLiteral("Current"), keptWidgetNames.first());
        }
        return true;
    }
    if (node.name == QStringLiteral("SideBar")) {
        QList<AdsXmlNode> kept;
        int tabCount = 0;
        for (auto &ch : node.children) {
            if (pruneAdsNode(ch, keepIds)) {
                if (ch.name == QStringLiteral("Widget")) ++tabCount;
                kept.append(std::move(ch));
            }
        }
        if (tabCount == 0) return false;
        node.children = std::move(kept);
        node.setAttr(QStringLiteral("Tabs"), QString::number(tabCount));
        return true;
    }
    if (node.name == QStringLiteral("Splitter")) {
        QStringList origSizes;
        bool hasSizesNode = false;
        for (const auto &ch : node.children) {
            if (ch.name == QStringLiteral("Sizes")) {
                hasSizesNode = true;
                origSizes = ch.text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
                break;
            }
        }
        QList<AdsXmlNode> kept;
        QStringList keptSizes;
        int nonSizeIdx = 0;
        for (auto &ch : node.children) {
            if (ch.name == QStringLiteral("Sizes")) continue;
            const int curIdx = nonSizeIdx++;
            if (pruneAdsNode(ch, keepIds)) {
                kept.append(std::move(ch));
                if (curIdx < origSizes.size()) {
                    keptSizes.append(origSizes[curIdx]);
                }
            }
        }
        if (kept.isEmpty()) return false;
        node.setAttr(QStringLiteral("Count"), QString::number(kept.size()));
        if (hasSizesNode) {
            AdsXmlNode sizesNode;
            sizesNode.name = QStringLiteral("Sizes");
            if (!keptSizes.isEmpty()) {
                sizesNode.text = keptSizes.join(QLatin1Char(' ')) + QLatin1Char(' ');
            }
            kept.append(std::move(sizesNode));
        }
        node.children = std::move(kept);
        return true;
    }
    if (node.name == QStringLiteral("Container")) {
        QList<AdsXmlNode> kept;
        int structuralCount = 0;
        for (auto &ch : node.children) {
            if (pruneAdsNode(ch, keepIds)) {
                if (ch.name == QStringLiteral("Splitter") ||
                    ch.name == QStringLiteral("Area") ||
                    ch.name == QStringLiteral("SideBar")) {
                    ++structuralCount;
                }
                kept.append(std::move(ch));
            }
        }
        const bool isFloating = (node.attr(QStringLiteral("Floating")) == QStringLiteral("1"));
        if (isFloating && structuralCount == 0) return false;
        node.children = std::move(kept);
        return true;
    }
    if (node.name == QStringLiteral("QtAdvancedDockingSystem")) {
        QList<AdsXmlNode> kept;
        int containerCount = 0;
        for (auto &ch : node.children) {
            if (pruneAdsNode(ch, keepIds)) {
                if (ch.name == QStringLiteral("Container")) ++containerCount;
                kept.append(std::move(ch));
            }
        }
        node.children = std::move(kept);
        node.setAttr(QStringLiteral("Containers"), QString::number(containerCount));
        return true;
    }
    QList<AdsXmlNode> kept;
    for (auto &ch : node.children) {
        if (pruneAdsNode(ch, keepIds)) kept.append(std::move(ch));
    }
    node.children = std::move(kept);
    return true;
}

void writeAdsXmlNode(QXmlStreamWriter &writer, const AdsXmlNode &node) {
    writer.writeStartElement(node.name);
    for (const auto &kv : node.attrs) {
        writer.writeAttribute(kv.first, kv.second);
    }
    if (!node.text.isEmpty() && node.children.isEmpty()) {
        writer.writeCharacters(node.text);
    }
    for (const auto &ch : node.children) {
        writeAdsXmlNode(writer, ch);
    }
    writer.writeEndElement();
}

QByteArray pruneAdsXmlState(const QByteArray &rawState, const QSet<QString> &keepIds) {
    if (rawState.isEmpty()) return rawState;
    const bool isPlainXml = rawState.startsWith("<?xml");
    QByteArray xml;
    if (isPlainXml) {
        xml = rawState;
    } else {
        if (rawState.size() < 4) return rawState;
        const quint32 declared = qFromBigEndian<quint32>(
            reinterpret_cast<const uchar *>(rawState.constData()));
        if (declared == 0 || declared > 16U * 1024U * 1024U) return rawState;
        xml = qUncompress(rawState);
    }
    if (xml.isEmpty()) return rawState;
    QXmlStreamReader reader(xml);
    if (!reader.readNextStartElement() || reader.name() != u"QtAdvancedDockingSystem") {
        return rawState;
    }
    AdsXmlNode rootNode;
    if (!parseAdsXmlNode(reader, &rootNode)) return rawState;
    pruneAdsNode(rootNode, keepIds);
    QByteArray outXml;
    QXmlStreamWriter writer(&outXml);
    writer.writeStartDocument();
    writeAdsXmlNode(writer, rootNode);
    writer.writeEndDocument();
    return isPlainXml ? outXml : qCompress(outXml);
}

} // namespace

bool WorkbenchShell::saveLayout(QString *error) const {
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    QJsonArray documents;
    QSet<QString> persistedIds;
    QString firstPersistedId;
    bool skippedAny = false;
    for (const auto &document : d_->documents) {
        if (!document.dock || !document.content) continue;
        const auto type = d_->types.value(document.typeId);
        if (type.canPersist && !type.canPersist(document.content.data())) {
            skippedAny = true;
            continue;
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("id"), document.id);
        entry.insert(QStringLiteral("type"), document.typeId);
        entry.insert(QStringLiteral("title"), document.dock->windowTitle());
        entry.insert(QStringLiteral("state"),
                     type.save ? type.save(document.content.data()) : QJsonObject{});
        documents.append(entry);
        persistedIds.insert(document.id);
        if (firstPersistedId.isEmpty()) firstPersistedId = document.id;
    }
    root.insert(QStringLiteral("documents"), documents);
    const QString activeId = activeDocumentId();
    root.insert(QStringLiteral("activeDocument"),
                persistedIds.contains(activeId) ? activeId : firstPersistedId);
    QJsonArray pinned;
    for (const auto &id : d_->pinnedOrder)
        if (persistedIds.contains(id)) pinned.append(id);
    root.insert(QStringLiteral("pinned"), pinned);
    root.insert(QStringLiteral("outer"),
                QString::fromLatin1(d_->outer->saveState().toBase64()));
    QByteArray innerState = isDocumentFocused() ? d_->focusDockState : d_->inner->saveState();
    if (skippedAny) {
        innerState = pruneAdsXmlState(innerState, persistedIds);
    }
    root.insert(QStringLiteral("inner"),
                QString::fromLatin1(innerState.toBase64()));
    QSaveFile file(layoutFilePath());
    if (!file.open(QIODevice::WriteOnly) ||
        file.write(QJsonDocument(root).toJson()) < 0 || !file.commit()) {
        if (error) *error = file.errorString();
        return false;
    }
    return true;
}

void WorkbenchShell::restoreLayout(std::function<void(bool ok, const QString &error)> done) {
    auto fail = [&done](const QString &msg) {
        if (done) done(false, msg);
    };
    QFile file(layoutFilePath());
    if (!file.open(QIODevice::ReadOnly)) {
        fail(file.errorString());
        return;
    }
    QJsonParseError parseError;
    const auto json = QJsonDocument::fromJson(file.readAll(), &parseError);
    const auto root = json.object();
    if (parseError.error != QJsonParseError::NoError ||
        root.value(QStringLiteral("version")).toInt() != 1 ||
        !root.value(QStringLiteral("documents")).isArray()) {
        fail(QStringLiteral("Invalid workbench layout"));
        return;
    }
    const auto entries = root.value(QStringLiteral("documents")).toArray();
    const auto savedPins = root.value(QStringLiteral("pinned")).toArray();
    QSet<QString> ids;
    for (const auto &value : entries) {
        if (!value.isObject()) {
            fail(QStringLiteral("Invalid document entry"));
            return;
        }
        const auto entry = value.toObject();
        const QString id = entry.value(QStringLiteral("id")).toString();
        if (!entry.value(QStringLiteral("state")).isObject() ||
            id.isEmpty() || ids.contains(id) ||
            !d_->types.contains(entry.value(QStringLiteral("type")).toString())) {
            fail(QStringLiteral("Invalid document identity or type"));
            return;
        }
        ids.insert(id);
    }
    for (const auto &value : savedPins) {
        if (!value.isString() || !ids.contains(value.toString())) {
            fail(QStringLiteral("Invalid pinned document"));
            return;
        }
    }
    // ADS accepts both its compressed output and the original XML. Check the
    // complete stream before asking either live manager to change its layout.
    const auto decodeState = [&](const QString &key, bool innerLayer) -> QByteArray {
        const auto encoded = root.value(key).toString().toLatin1();
        const auto raw = QByteArray::fromBase64(encoded, QByteArray::AbortOnBase64DecodingErrors);
        if (raw.isEmpty()) return {};
        QByteArray xml;
        if (raw.startsWith("<?xml")) {
            if (raw.size() > 16 * 1024 * 1024) return {};
            xml = raw;
        } else {
            // Bound Qt qCompress 4-byte big-endian declared uncompressed size (max 16 MiB)
            if (raw.size() < 4) return {};
            const quint32 declared = qFromBigEndian<quint32>(
                reinterpret_cast<const uchar *>(raw.constData()));
            if (declared == 0 || declared > 16U * 1024U * 1024U) return {};
            xml = qUncompress(raw);
        }
        if (xml.isEmpty()) return {};
        QXmlStreamReader reader(xml);
        if (!reader.readNextStartElement() || reader.name() != u"QtAdvancedDockingSystem")
            return {};
        const int expected = reader.attributes().value(u"Containers").toInt();
        if (!innerLayer && reader.attributes().value(u"CentralWidget") != d_->hostDock->objectName())
            return {};
        QSet<QString> widgets;
        int containers = 0;
        while (!reader.atEnd()) {
            if (reader.readNext() != QXmlStreamReader::StartElement) continue;
            if (reader.name() == u"Container") ++containers;
            if (reader.name() == u"Widget") {
                const auto id = reader.attributes().value(u"Name").toString();
                if (widgets.contains(id)) return {};
                widgets.insert(id);
            }
        }
        if (reader.hasError() || containers < 1 || containers != expected ||
            (innerLayer && widgets != ids)) return {};
        return xml;
    };
    const auto outer = decodeState(QStringLiteral("outer"), false);
    const auto inner = decodeState(QStringLiteral("inner"), true);
    if (outer.isEmpty() || inner.isEmpty()) {
        fail(QStringLiteral("停靠布局数据无效"));
        return;
    }

    const QString activeId = root.value(QStringLiteral("activeDocument")).toString();
    const QStringList existingIds = documentIds();

    // Run async close pre-check on all currently open documents BEFORE modifying or destroying any!
    QPointer<WorkbenchShell> self(this);
    requestClosePrecheck(existingIds, DocumentCloseReason::ReplaceLayout,
                         [this, self, existingIds, entries, savedPins, outer, inner, activeId,
                          done = std::move(done)](bool proceed) {
        if (!self) return;
        if (!proceed) {
            if (done) done(false, QString());
            return;
        }
        // Guard against newly opened documents arriving during async precheck without approval
        const QSet<QString> approvedSet(existingIds.cbegin(), existingIds.cend());
        for (const auto &curId : documentIds()) {
            if (!approvedSet.contains(curId)) {
                if (done) done(false, QStringLiteral("恢复布局前工作区文档集合已变更，操作已取消"));
                return;
            }
        }
        QWidget staging;
        QList<QWidget *> prepared;
        for (const auto &value : entries) {
            const auto entry = value.toObject();
            auto *widget = d_->types.value(entry.value("type").toString()).create(
                entry.value("state").toObject(), &staging);
            if (!widget) {
                if (done) done(false, QStringLiteral("无法恢复文档 %1").arg(entry.value("id").toString()));
                return;
            }
            widget->setParent(&staging);
            prepared.append(widget);
        }

        // Keep the actual old docks alive until both managers accept the new state.
        // Observers should see only the committed document set.
        const bool prevUpdates = d_->window->updatesEnabled();
        d_->window->setUpdatesEnabled(false);
        auto restoreUpdates = qScopeGuard([this, prevUpdates]() {
            if (d_->window) d_->window->setUpdatesEnabled(prevUpdates);
        });
        QSignalBlocker events(this);
        const bool wasFocused = isDocumentFocused();
        const auto oldActive = activeDocumentId();
        if (wasFocused) toggleDocumentFocus();
        const auto oldInner = d_->inner->saveState();
        const auto oldOuter = d_->outer->saveState();
        const auto oldDocs = std::exchange(d_->documents, {});
        const auto oldPinOrder = std::exchange(d_->pinnedOrder, {});
        const auto oldPins = std::exchange(d_->pinnedIds, {});
        for (const auto &doc : oldDocs) {
            if (!doc.dock) continue;
            d_->inner->removeDockWidget(doc.dock);
            doc.dock->setParent(&staging);
        }
        d_->activeDocument.clear();
        for (qsizetype i = 0; i < entries.size(); ++i) {
            const auto entry = entries.at(i).toObject();
            const QString title = prepared.at(i)->windowTitle().isEmpty()
                ? entry.value("title").toString()
                : prepared.at(i)->windowTitle();
            attachDocument(entry.value("type").toString(), entry.value("id").toString(),
                           title, prepared.at(i));
        }
        const bool restored = d_->outer->restoreState(outer) && d_->inner->restoreState(inner);
        if (!restored) {
            const auto failedDocs = std::exchange(d_->documents, {});
            for (const auto &doc : failedDocs) {
                if (!doc.dock) continue;
                QObject::disconnect(doc.dock, nullptr, this, nullptr);
                d_->inner->removeDockWidget(doc.dock);
                delete doc.dock;
            }
            d_->documents = oldDocs;
            d_->pinnedOrder = oldPinOrder;
            d_->pinnedIds = oldPins;
            for (const auto &doc : oldDocs)
                if (doc.dock) d_->inner->addDockWidget(ads::CenterDockWidgetArea, doc.dock);
            d_->outer->restoreState(oldOuter);
            d_->inner->restoreState(oldInner);
        } else {
            for (const auto &doc : oldDocs) {
                if (doc.dock) QObject::disconnect(doc.dock, nullptr, this, nullptr);
            }
            d_->positionedFloatingPanels.clear();
        }
        sanitizeDocumentHostArea(d_->outer, d_->hostDock);
        if (d_->focus) d_->focus->setIgnoredArea(d_->hostDock->dockAreaWidget());
        if (!restored) {
            activateDocument(oldActive);
            if (wasFocused) toggleDocumentFocus();
            events.unblock();
            if (done) done(false, QStringLiteral("无法应用停靠布局"));
            return;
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
        if (!activeId.isEmpty() && d_->documents.contains(activeId))
            activateDocument(activeId);
        events.unblock();
        for (const auto &id : oldDocs.keys()) emit documentClosed(id);
        for (const auto &id : documentIds()) emit documentOpened(id);
        emit activeDocumentChanged(activeDocumentId());
        if (done) done(true, QString());
    });
}

} // namespace workbench
