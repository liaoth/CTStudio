#pragma once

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
#include <SARibbonButtonGroupWidget.h>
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
#include <QHash>
#include <QScopeGuard>
#include <QSignalBlocker>
#include <QShortcut>
#include <QStyleHints>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>
#include <QTranslator>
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
    QPointer<QWidget> titleRightWidget;
    QPointer<QWidget> prewarmWidget;
    QPointer<QAction> ribbonCollapseAction;
    QPointer<QShortcut> ribbonCollapseShortcut;
    bool titleLayoutPending = false;
    int titleRightLastFullW = 0;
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
        QObject *clickFilter = nullptr;
    };
    QHash<QString, StatusPill> statusPills;
    int leftStatusPillCount = 0;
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
    QHash<QString, QPointer<SARibbonCategory>> pagesById;
    QHash<SARibbonCategory *, QString> categoryIds;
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

} // namespace workbench
