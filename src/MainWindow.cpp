#include "MainWindow.h"

#include "AppSettings.h"
#include "CommandSearch.h"
#include "DockFocusFrame.h"
#include "ImageCanvas.h"
#include "ImageDocumentHost.h"
#include "ImageDropPolicy.h"
#include "ImageSaveDialog.h"
#include "ImageWindow.h"
#include "IconManager.h"
#include "ImageWorkspaceManager.h"
#include "LogPanel.h"
#include "Logging.h"
#include "SettingsDialog.h"
#include "NotificationManager.h"
#include "StatusPanels.h"
#include "StudioDockComponents.h"
#include "Theme.h"

#include <DockAreaWidget.h>
#include <DockAreaTitleBar.h>
#include <DockManager.h>
#include <DockOverlay.h>
#include <DockSplitter.h>
#include <DockWidget.h>
#include <FloatingDockContainer.h>
#include <ads_globals.h>
#include <SARibbonBar.h>
#include <SARibbonCategory.h>
#include <SARibbonPanel.h>
#include <SARibbonQuickAccessBar.h>
#include <SARibbonSystemButtonBar.h>
#include <SARibbonThemeManager.h>
#include <SARibbonThemePalette.h>

#include <QAction>
#include <QAbstractButton>
#include <QApplication>
#include <QByteArray>
#include <QClipboard>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QCoreApplication>
#include <QCursor>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QStatusBar>
#include <QTextStream>
#include <QTabWidget>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QToolBar>
#include <QShortcut>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#ifndef HTMAXBUTTON
#define HTMAXBUTTON 9
#endif
#endif

namespace ct {
namespace {

QString actionIconName(const QString &text) {
    if (text.contains(QStringLiteral("新建"))) return QStringLiteral("add");
    if (text.contains(QStringLiteral("示例"))) return QStringLiteral("image");
    if (text.contains(QStringLiteral("打开日志"))) return QStringLiteral("folder_open");
    if (text.contains(QStringLiteral("打开"))) return QStringLiteral("open");
    if (text.contains(QStringLiteral("关闭")) || text == QStringLiteral("退出")) return QStringLiteral("dismiss");
    if (text.contains(QStringLiteral("保存"))) return QStringLiteral("save");
    if (text.contains(QStringLiteral("恢复")) || text.contains(QStringLiteral("重新"))) return QStringLiteral("arrow_undo");
    if (text.contains(QStringLiteral("设置"))) return QStringLiteral("settings");
    if (text.contains(QStringLiteral("刷新"))) return QStringLiteral("arrow_sync");
    if (text.contains(QStringLiteral("左右"))) return QStringLiteral("split_horizontal");
    if (text.contains(QStringLiteral("上下"))) return QStringLiteral("split_vertical");
    if (text.contains(QStringLiteral("浮动"))) return QStringLiteral("window_new");
    if (text.contains(QStringLiteral("合并"))) return QStringLiteral("window");
    if (text.contains(QStringLiteral("适应"))) return QStringLiteral("resize_image");
    if (text.contains(QStringLiteral("比例"))) return QStringLiteral("zoom_in");
    if (text.contains(QStringLiteral("专注"))) return QStringLiteral("arrow_maximize");
    if (text.contains(QStringLiteral("面板"))) return QStringLiteral("panel_right");
    if (text.contains(QStringLiteral("日志"))) return QStringLiteral("text_bullet_list");
    return QStringLiteral("image");
}

const char *kImageFilter =
    "图像 (*.png *.bmp *.jpg *.jpeg *.tif *.tiff);;所有文件 (*.*)";

void pumpEvents(int milliseconds = 120) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < milliseconds) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
}

QString describeSplitter(ads::CDockSplitter *splitter, int depth = 0) {
    if (!splitter) {
        return QStringLiteral("<null>\n");
    }
    QString text = QString(depth * 2, QLatin1Char(' '));
    text += splitter->orientation() == Qt::Horizontal ? QStringLiteral("H")
                                                      : QStringLiteral("V");
    text += QStringLiteral("(%1)\n").arg(splitter->count());
    for (int index = 0; index < splitter->count(); ++index) {
        QWidget *child = splitter->widget(index);
        const QString pad(depth * 2 + 2, QLatin1Char(' '));
        if (auto *area = qobject_cast<ads::CDockAreaWidget *>(child)) {
            QStringList titles;
            for (auto *dock : area->dockWidgets()) {
                if (dock) titles.append(dock->windowTitle());
            }
            text += pad + QStringLiteral("AREA[%1]\n")
                               .arg(titles.join(QLatin1Char('|')));
        } else if (auto *nested = qobject_cast<ads::CDockSplitter *>(child)) {
            text += describeSplitter(nested, depth + 1);
        } else if (child) {
            text += pad + QStringLiteral("OTHER[%1]\n")
                               .arg(QString::fromLatin1(child->metaObject()->className()));
        } else {
            text += pad + QStringLiteral("NULL\n");
        }
    }
    return text;
}

ads::CDockSplitter *rootSplitterOf(ads::CDockManager *manager) {
    if (!manager || manager->dockAreaCount() <= 0) {
        return nullptr;
    }
    auto *area = manager->dockArea(0);
    auto *splitter = area ? area->parentSplitter() : nullptr;
    while (splitter) {
        auto *parent = qobject_cast<ads::CDockSplitter *>(splitter->parentWidget());
        if (!parent) {
            break;
        }
        splitter = parent;
    }
    return splitter;
}

} // namespace

MainWindow::MainWindow(QWidget *parent, bool restoreLastLayout,
                       bool persistLayout)
    : SARibbonMainWindow(parent),
      restoreLastLayout_(restoreLastLayout),
      persistLayout_(persistLayout) {
    setWindowTitle(QStringLiteral("CTStudio · 多图像停靠工作区"));
    setMinimumSize(1000, 620);
    resize(1600, 1000);
    setWindowIcon(IconManager::instance().icon(QStringLiteral("image"), 48));
    connect(&IconManager::instance(), &IconManager::iconsChanged, this,
            [this]() { setWindowIcon(IconManager::instance().icon(QStringLiteral("image"), 48)); });

    buildDockWorkspace();
    buildActions();
    buildRibbon();
    buildStatusBar();
    connectActions();
    connectWorkspace();
    connect(&theme::Events::instance(), &theme::Events::changed, this,
            [this](bool) { refreshTheme(); });

    if (logPanel_) {
        logPanel_->setMinimumLevel(static_cast<logging::Level>(
            AppSettings::instance().minimumLogLevel()));
    }
    applySettingsFromStore();

    applyVs2026RibbonTheme();
    QTimer::singleShot(0, this,
                       [this]() { applyVs2026RibbonTheme(); });

    if (restoreLastLayout_ &&
        QFileInfo::exists(workspace_->defaultLayoutPath())) {
        QString message;
        if (workspace_->restoreFromDefaultLocation(&message)) {
            layoutRestored_ = true;
            setStatusMessage(QStringLiteral("启动时恢复布局：") + message);
        } else {
            setStatusMessage(QStringLiteral("启动布局恢复失败：") + message,
                             true);
        }
    }
    QTimer::singleShot(0, this, [this]() {
        if (!workspace_ || layoutRestored_) {
            return;
        }
        // Re-apply the default tool extents after the first real layout pass,
        // then refresh the default-layout snapshot. A restored layout keeps
        // its saved extents untouched.
        applyDefaultPanelSizes();
        workspace_->captureDefaultLayout();
    });

    updateActionStates();
    updateStatus();
    ct::logging::info("ui", "主窗口已创建 restoreLastLayout={} persist={}",
                      restoreLastLayout_, persistLayout_);
}

MainWindow::~MainWindow() = default;

void MainWindow::buildDockWorkspace() {
    using DM = ads::CDockManager;
    DM::setConfigFlags(DM::ConfigFlags(DM::DefaultOpaqueConfig |
                                       DM::EqualSplitOnInsertion |
                                       DM::DisableTabTextEliding |
                                       DM::DockAreaCloseButtonClosesTab));
    DM::setAutoHideConfigFlags(
        DM::AutoHideFlags(DM::DefaultAutoHideConfig |
                          DM::AutoHideShowOnMouseOver));

    dockManager_ = new StudioDockManager(this);
    studioDockManager_ = static_cast<StudioDockManager *>(dockManager_);
    dockManager_->setObjectName(QStringLiteral("DockManager"));
    dockManager_->setComponentsFactory(new StudioDockComponentsFactory);
    dockManager_->setColorSchemeMode(theme::isDark() ? DM::ColorSchemeMode::Dark
                                                    : DM::ColorSchemeMode::Light);
    outerDockBaseStyle_ = dockManager_->styleSheet();
    dockManager_->setStyleSheet(outerDockBaseStyle_ + theme::dockStyleSheet());
    setCentralWidget(dockManager_);

    // The central document well is the outer manager's ADS central widget.
    // It must be the first dock added to this manager. Registering it as the
    // ADS central widget enables the splitter stretch protection that keeps
    // the tool-panel sizes fixed; the host itself is non-closable.
    imageDocumentHost_ = new ImageDocumentHost(this);
    imageDocumentDock_ = dockManager_->createDockWidget(QStringLiteral("图像工作区"));
    imageDocumentDock_->setObjectName(QStringLiteral("workspace.documentHost"));
    imageDocumentDock_->setWidget(imageDocumentHost_,
                                  ads::CDockWidget::ForceNoScrollArea);
    imageDocumentDock_->setMinimumSizeHintMode(
        ads::CDockWidget::MinimumSizeHintFromDockWidget);
    auto *centralArea = dockManager_->setCentralWidget(imageDocumentDock_);
    if (centralArea) {
        // Tool panels may dock beside the document well, but must never be
        // tabified into it (that would hide the image manager behind a tab).
        centralArea->setAllowedAreas(ads::OuterDockAreas);
    }

    imageDockManager_ = imageDocumentHost_->imageDockManager();
    imageDockManager_->setObjectName(QStringLiteral("ImageDockManager"));
    imageDockManager_->setColorSchemeMode(theme::isDark() ? DM::ColorSchemeMode::Dark
                                                         : DM::ColorSchemeMode::Light);
    imageDockBaseStyle_ = imageDockManager_->styleSheet();
    imageDockManager_->setStyleSheet(imageDockBaseStyle_ + theme::dockStyleSheet());

    workspace_ = std::make_unique<ImageWorkspaceManager>(imageDockManager_);
    workspace_->setShellDockStateCallbacks(
        [this]() { return dockManager_->saveState(); },
        [this](const QByteArray &state) {
            const bool restored = dockManager_->restoreState(state);
            if (restored) {
                sanitizeDocumentHostArea(dockManager_, imageDocumentDock_);
            }
            return restored;
        });
    connect(imageDocumentHost_->addButton(), &QToolButton::clicked, this,
            &MainWindow::createNewImageWindow);

    sourcePanel_ = new DeviceStatusPanel(
        QStringLiteral("射线源"), QStringLiteral("X 射线源状态（只读）"),
        {QStringLiteral("状态"), QStringLiteral("管电压"),
         QStringLiteral("管电流"), QStringLiteral("焦点"),
         QStringLiteral("冷却"), QStringLiteral("联锁")},
        this);
    sourcePanel_->setFieldValue(0, QStringLiteral("未接入"));
    detectorPanel_ = new DeviceStatusPanel(
        QStringLiteral("探测器"), QStringLiteral("探测器状态（只读）"),
        {QStringLiteral("状态"), QStringLiteral("分辨率"),
         QStringLiteral("帧率"), QStringLiteral("温度"),
         QStringLiteral("触发"), QStringLiteral("校正")},
        this);
    detectorPanel_->setFieldValue(0, QStringLiteral("未接入"));
    motionPanel_ = new MotionStatusPanel(this);
    logPanel_ = new LogPanel(this);
    alarmPanel_ = new AlarmPanel(this);
    taskPanel_ = new TaskQueuePanel(this);

    sourceDock_ = createPanelDock(QStringLiteral("panel.source"),
                                  QStringLiteral("射线源"), sourcePanel_, 270,
                                  180);
    detectorDock_ = createPanelDock(QStringLiteral("panel.detector"),
                                    QStringLiteral("探测器"), detectorPanel_,
                                    270, 180);
    motionDock_ = createPanelDock(QStringLiteral("panel.motion"),
                                  QStringLiteral("运动控制"), motionPanel_,
                                  270, 220);
    logDock_ = createPanelDock(QStringLiteral("panel.log"),
                               QStringLiteral("采集日志"), logPanel_, 460, 200);
    alarmDock_ = createPanelDock(QStringLiteral("panel.alarms"),
                                 QStringLiteral("设备告警"), alarmPanel_, 460,
                                 200);
    taskDock_ = createPanelDock(QStringLiteral("panel.tasks"),
                                QStringLiteral("任务队列"), taskPanel_, 460, 200);

    dockManager_->addDockWidget(ads::RightDockWidgetArea, sourceDock_);
    auto *rightArea = sourceDock_->dockAreaWidget();
    dockManager_->addDockWidget(ads::CenterDockWidgetArea, detectorDock_,
                                rightArea);
    dockManager_->addDockWidget(ads::CenterDockWidgetArea, motionDock_,
                                rightArea);
    sourceDock_->setAsCurrentTab();

    dockManager_->addDockWidget(ads::BottomDockWidgetArea, logDock_);
    if (auto *bottomArea = logDock_->dockAreaWidget()) {
        dockManager_->addDockWidget(ads::CenterDockWidgetArea, alarmDock_,
                                    bottomArea);
        dockManager_->addDockWidget(ads::CenterDockWidgetArea, taskDock_,
                                    bottomArea);
        logDock_->setAsCurrentTab();
    } else {
        dockManager_->addDockWidget(ads::BottomDockWidgetArea, alarmDock_);
        dockManager_->addDockWidget(ads::BottomDockWidgetArea, taskDock_);
    }

    dropPolicy_ = std::make_unique<ImageDropPolicy>(
        imageDockManager_,
        [this](const QPoint &pos) {
            auto *hostArea =
                imageDocumentDock_ ? imageDocumentDock_->dockAreaWidget()
                                   : nullptr;
            for (auto *container : dockManager_->dockContainers()) {
                if (!container || !container->isVisible()) {
                    continue;
                }
                auto *area = container->dockAreaAt(pos);
                if (!area) {
                    continue;
                }
                if (container != dockManager_) {
                    return true; // floating tool window
                }
                if (area != hostArea) {
                    return true; // right/bottom tool area
                }
            }
            return false;
        },
        [this](ads::CDockWidget *dock) {
            return workspace_->isImageDock(dock);
        });
    dropPolicy_->setBeforeImageDrag([this]() { workspace_->exitFocusMode(); });

    dockFocusFrame_ = new DockFocusFrame(dockManager_, imageDockManager_, this);
    dockFocusFrame_->setIgnoredArea(imageDocumentDock_->dockAreaWidget());
    dockFocusFrame_->focusArea(sourceDock_->dockAreaWidget());

    applyDefaultPanelSizes();
    workspace_->captureDefaultLayout();

    ct::logging::info("ui", "停靠工作区已建立：右侧射线源/探测器/运动控制，"
                            "底部采集日志/设备告警/任务队列");
}

void MainWindow::applyDefaultPanelSizes() {
    if (!dockManager_) {
        return;
    }
    const auto setAreaSizes = [this](ads::CDockAreaWidget *area, int areaSize,
                                     int total) {
        auto *splitter = area ? area->parentSplitter() : nullptr;
        if (!splitter || splitter->count() <= 0) {
            return;
        }
        const int index = splitter->indexOf(area);
        if (index < 0) {
            return;
        }
        const int other =
            std::max(60, (total - areaSize) / std::max(1, splitter->count() - 1));
        QList<int> sizes;
        for (int child = 0; child < splitter->count(); ++child) {
            sizes.append(child == index ? areaSize : other);
        }
        dockManager_->setSplitterSizes(area, sizes);
    };

    // Only the outer tool panels get an initial extent. ADS's central-widget
    // stretch protection keeps these pixel sizes fixed while the document
    // well absorbs window resizes and image layout changes.
    if (sourceDock_) {
        setAreaSizes(sourceDock_->dockAreaWidget(), 420,
                     std::max(1000, width()));
    }
    if (logDock_) {
        setAreaSizes(logDock_->dockAreaWidget(), 230,
                     std::max(700, height()));
    }
}

ads::CDockWidget *MainWindow::createPanelDock(const QString &id,
                                              const QString &title,
                                              QWidget *content,
                                              int minimumWidth,
                                              int minimumHeight) {
    auto *dock = dockManager_->createDockWidget(title);
    dock->setObjectName(id);
    const bool devicePanel = id == QStringLiteral("panel.source") ||
                             id == QStringLiteral("panel.detector") ||
                             id == QStringLiteral("panel.motion");
    dock->setWidget(content, devicePanel ? ads::CDockWidget::ForceScrollArea
                                         : ads::CDockWidget::ForceNoScrollArea);
    dock->setFeatures(ads::CDockWidget::DockWidgetClosable |
                      ads::CDockWidget::DockWidgetMovable |
                      ads::CDockWidget::DockWidgetFloatable |
                      ads::CDockWidget::DockWidgetFocusable |
                      ads::CDockWidget::DockWidgetPinnable);
    dock->setMinimumSizeHintMode(
        ads::CDockWidget::MinimumSizeHintFromContentMinimumSize);
    dock->setToggleViewActionMode(ads::CDockWidget::ActionModeToggle);
    if (minimumWidth > 0) {
        content->setMinimumWidth(minimumWidth);
    }
    if (minimumHeight > 0) {
        content->setMinimumHeight(minimumHeight);
    }
    panelDocks_.append(dock);
    return dock;
}

QAction *MainWindow::makeAction(const QString &text, const QString &glyph,
                                const QString &tooltip,
                                const QKeySequence &shortcut) {
    auto *action = new QAction(text, this);
    action->setToolTip(tooltip);
    Q_UNUSED(glyph);
    IconManager::instance().bind(action, actionIconName(text), 20);
    if (!shortcut.isEmpty()) {
        action->setShortcut(shortcut);
    }
    addAction(action);
    return action;
}

QAction *MainWindow::panelToggle(ads::CDockWidget *dock, const QString &glyph,
                                 const QString &tooltip) {
    if (!dock) {
        return nullptr;
    }
    auto *action = dock->toggleViewAction();
    Q_UNUSED(glyph);
    IconManager::instance().bind(action, actionIconName(tooltip), 20);
    action->setToolTip(tooltip);
    return action;
}

void MainWindow::buildActions() {
    newImageAction_ = makeAction(
        QStringLiteral("新建"), QStringLiteral("＋"),
        QStringLiteral("创建一个独立的空图像窗口"),
        QKeySequence(QStringLiteral("Ctrl+N")));
    // The same command is exposed as a compact "+" button in the image dock
    // area title bar (like the VS editor tab strip).
    addImageTabAction_ = new QAction(this);
    addImageTabAction_->setText(QStringLiteral("＋"));
    addImageTabAction_->setToolTip(QStringLiteral("新建图像窗口"));
    IconManager::instance().bind(addImageTabAction_, QStringLiteral("add"), 18);
    if (workspace_) {
        workspace_->setImageDockTitleBarActions({addImageTabAction_});
    }
    openAction_ = makeAction(
        QStringLiteral("打开"), QStringLiteral("▣"),
        QStringLiteral("打开一个或多个图像，每个文件进入独立窗口"),
        QKeySequence(QStringLiteral("Ctrl+O")));
    openDemoAction_ = makeAction(
        QStringLiteral("全部示例"), QStringLiteral("◈"),
        QStringLiteral("生成并打开 A/B/C/D 四幅独立测试图像"));
    closeImageAction_ = makeAction(
        QStringLiteral("关闭当前"), QStringLiteral("✕"),
        QStringLiteral("关闭活动图像窗口"),
        QKeySequence(QStringLiteral("Ctrl+W")));
    closeOthersAction_ = makeAction(
        QStringLiteral("关闭其他"), QStringLiteral("⊘"),
        QStringLiteral("关闭除活动图像外的所有图像窗口"));
    closeAllAction_ = makeAction(
        QStringLiteral("关闭全部"), QStringLiteral("⊗"),
        QStringLiteral("关闭所有图像窗口"));

    for (int index = 0; index < 4; ++index) {
        sampleActions_[index] = makeAction(
            QStringLiteral("示例 %1").arg(QChar(static_cast<char16_t>('A' + index))),
            QString(1, QChar(static_cast<char16_t>('A' + index))),
            QStringLiteral("打开示例图像 %1")
                .arg(QChar(static_cast<char16_t>('A' + index))));
    }

    saveLayoutAction_ = makeAction(
        QStringLiteral("保存布局…"), QStringLiteral("▤"),
        QStringLiteral("保存图像窗口、分屏比例、浮动位置和活动窗口"),
        QKeySequence(QStringLiteral("Ctrl+S")));
    restoreLayoutAction_ = makeAction(
        QStringLiteral("恢复布局…"), QStringLiteral("↺"),
        QStringLiteral("从文件恢复图像工作区布局"),
        QKeySequence(QStringLiteral("Ctrl+Shift+R")));
    resetLayoutAction_ = makeAction(
        QStringLiteral("恢复默认布局"), QStringLiteral("⟲"),
        QStringLiteral("关闭图像窗口并恢复启动时的停靠布局"));
    settingsAction_ = makeAction(
        QStringLiteral("通用设置…"), QStringLiteral("⚙"),
        QStringLiteral("打开启动、确认、默认目录和日志等通用设置"),
        QKeySequence(QStringLiteral("Ctrl+,")));
    quitAction_ = makeAction(QStringLiteral("退出"), QStringLiteral("⏻"),
                             QStringLiteral("保存布局并退出"),
                             QKeySequence(QStringLiteral("Ctrl+Q")));

    refreshAction_ = makeAction(
        QStringLiteral("刷新面板"), QStringLiteral("⟳"),
        QStringLiteral("刷新只读设备面板占位状态"),
        QKeySequence(QStringLiteral("F5")));

    splitHorizontalAction_ = makeAction(
        QStringLiteral("左右分屏"), QStringLiteral("↔"),
        QStringLiteral("把活动图像拆到右侧分屏（也可直接拖动标签）"));
    splitVerticalAction_ = makeAction(
        QStringLiteral("上下分屏"), QStringLiteral("↕"),
        QStringLiteral("把活动图像拆到底部分屏（也可直接拖动标签）"));
    floatImageAction_ = makeAction(
        QStringLiteral("浮动当前"), QStringLiteral("⇱"),
        QStringLiteral("把活动图像拖出为独立浮动窗口"));
    redockImageAction_ = makeAction(
        QStringLiteral("重新停靠"), QStringLiteral("⇲"),
        QStringLiteral("把活动图像重新放入中央标签组"));
    mergeImageAction_ = makeAction(
        QStringLiteral("合并标签组"), QStringLiteral("⧉"),
        QStringLiteral("把活动图像合并到中央标签组"));
    fitImageAction_ = makeAction(
        QStringLiteral("适应窗口"), QStringLiteral("⤢"),
        QStringLiteral("活动图像适应窗口显示"));
    actualSizeAction_ = makeAction(
        QStringLiteral("原始比例"), QStringLiteral("⊙"),
        QStringLiteral("活动图像按 1:1 像素比例显示"));
    focusImageAction_ = makeAction(
        QStringLiteral("专注当前图像"), QStringLiteral("□"),
        QStringLiteral("临时放大当前图像窗格，再次点击恢复分屏"));
    focusImageAction_->setCheckable(true);

    showAllPanelsAction_ = makeAction(
        QStringLiteral("显示全部面板"), QStringLiteral("◫"),
        QStringLiteral("显示射线源、探测器、运动控制和底部面板"));
    hideAllPanelsAction_ = makeAction(
        QStringLiteral("隐藏全部面板"), QStringLiteral("◨"),
        QStringLiteral("隐藏所有工具面板，保留图像工作区"));
    autoHideRightAction_ = makeAction(
        QStringLiteral("自动隐藏右侧面板"), QStringLiteral("⇥"),
        QStringLiteral("把射线源、探测器、运动控制切换为自动隐藏"));
    autoHideBottomAction_ = makeAction(
        QStringLiteral("自动隐藏底部面板"), QStringLiteral("⇩"),
        QStringLiteral("把采集日志、设备告警、任务队列切换为自动隐藏"));

    sourceToggle_ = panelToggle(sourceDock_, QStringLiteral("◉"),
                                QStringLiteral("显示/隐藏射线源面板"));
    detectorToggle_ = panelToggle(detectorDock_, QStringLiteral("◎"),
                                  QStringLiteral("显示/隐藏探测器面板"));
    motionToggle_ = panelToggle(motionDock_, QStringLiteral("⚙"),
                                QStringLiteral("显示/隐藏运动控制面板"));
    logToggle_ = panelToggle(logDock_, QStringLiteral("≡"),
                             QStringLiteral("显示/隐藏采集日志"));
    alarmToggle_ = panelToggle(alarmDock_, QStringLiteral("⚠"),
                               QStringLiteral("显示/隐藏设备告警"));
    taskToggle_ = panelToggle(taskDock_, QStringLiteral("▤"),
                              QStringLiteral("显示/隐藏任务队列"));
}

void MainWindow::buildRibbon() {
    auto *ribbon = ribbonBar();
    if (!ribbon) {
        return;
    }
    ribbon->setRibbonStyle(SARibbonBar::RibbonStyleLooseTwoRow);
    ribbon->setTabOnTitle(false);
    ribbon->setApplicationButton(nullptr);
    ribbon->setTitleVisible(false);
    ribbon->setTitleBarHeight(theme::metrics().titleBarHeight);
    ribbon->setTabBarHeight(qMax(theme::metrics().ribbonTabHeight,
                                 ribbon->fontMetrics().height() + 8));
    if (auto *buttons = windowButtonBar()) {
        buttons->setButtonWidthStretch(1, 1, 1);
        buttons->setWindowButtonWidth(theme::metrics().titleButtonWidth);
    }
    ribbon->setEnableShowPanelTitle(true);
    ribbon->setPanelTitleHeight(18);

    auto *file = ribbon->addCategoryPage(QStringLiteral("文件"));
    auto *windowPanel = file->addPanel(QStringLiteral("图像窗口"));
    windowPanel->addLargeAction(newImageAction_);
    windowPanel->addLargeAction(openAction_);
    auto *closeMenu = new QMenu(QStringLiteral("关闭图像"), file);
    IconManager::instance().bind(closeMenu->menuAction(), QStringLiteral("dismiss"), 20);
    closeMenu->addAction(closeImageAction_);
    closeMenu->addAction(closeOthersAction_);
    closeMenu->addAction(closeAllAction_);
    windowPanel->addSmallMenu(closeMenu);
    auto *samplePanel = file->addPanel(QStringLiteral("示例图像"));
    auto *sampleMenu = new QMenu(QStringLiteral("示例图像"), file);
    IconManager::instance().bind(sampleMenu->menuAction(), QStringLiteral("image"), 20);
    sampleMenu->addAction(openDemoAction_);
    sampleMenu->addSeparator();
    for (auto *action : sampleActions_) {
        sampleMenu->addAction(action);
    }
    samplePanel->addSmallMenu(sampleMenu);
    auto *applicationPanel = file->addPanel(QStringLiteral("应用"));
    applicationPanel->addSmallAction(quitAction_);

    auto *processing = ribbon->addCategoryPage(QStringLiteral("图像"));
    auto *viewPanel = processing->addPanel(QStringLiteral("视图"));
    viewPanel->addLargeAction(fitImageAction_);
    viewPanel->addLargeAction(actualSizeAction_);
    viewPanel->addSmallAction(focusImageAction_);

    auto *workspacePage = ribbon->addCategoryPage(QStringLiteral("工作区"));
    auto *layoutPanel = workspacePage->addPanel(QStringLiteral("分屏与窗口"));
    layoutPanel->addLargeAction(splitHorizontalAction_);
    layoutPanel->addLargeAction(splitVerticalAction_);
    auto *windowMenu = new QMenu(QStringLiteral("窗口位置"), workspacePage);
    windowMenu->addAction(floatImageAction_);
    windowMenu->addAction(redockImageAction_);
    windowMenu->addAction(mergeImageAction_);
    layoutPanel->addSmallMenu(windowMenu);
    auto *workspacePanel = workspacePage->addPanel(QStringLiteral("布局"));
    workspacePanel->addLargeAction(saveLayoutAction_);
    workspacePanel->addSmallAction(restoreLayoutAction_);
    workspacePanel->addSmallAction(resetLayoutAction_);
    auto *panelBehavior = workspacePage->addPanel(QStringLiteral("面板"));
    auto *visibilityMenu = new QMenu(QStringLiteral("面板显示"), workspacePage);
    visibilityMenu->addAction(showAllPanelsAction_);
    visibilityMenu->addAction(hideAllPanelsAction_);
    panelBehavior->addSmallMenu(visibilityMenu);
    auto *autoHideMenu = new QMenu(QStringLiteral("自动隐藏"), workspacePage);
    autoHideMenu->addAction(autoHideRightAction_);
    autoHideMenu->addAction(autoHideBottomAction_);
    panelBehavior->addSmallMenu(autoHideMenu);

    auto *device = ribbon->addCategoryPage(QStringLiteral("设备"));
    auto *devicePanel = device->addPanel(QStringLiteral("停靠面板"));
    devicePanel->addLargeAction(sourceToggle_);
    devicePanel->addLargeAction(detectorToggle_);
    devicePanel->addSmallAction(refreshAction_);
    auto *motionPanel = device->addPanel(QStringLiteral("运动"));
    motionPanel->addLargeAction(motionToggle_);
    auto *acquisitionPanel = device->addPanel(QStringLiteral("记录与告警"));
    acquisitionPanel->addLargeAction(logToggle_);
    acquisitionPanel->addSmallAction(alarmToggle_);
    acquisitionPanel->addSmallAction(taskToggle_);
    auto *logActions = device->addPanel(QStringLiteral("日志"));
    auto *clearLogAction = makeAction(
        QStringLiteral("清空日志视图"), QStringLiteral("⌫"),
        QStringLiteral("清空采集日志显示，不删除磁盘日志文件"));
    auto *openLogDirAction = makeAction(
        QStringLiteral("打开日志目录"), QStringLiteral("▣"),
        QStringLiteral("打开 spdlog 日志文件所在目录"));
    logActions->addSmallAction(clearLogAction);
    logActions->addSmallAction(openLogDirAction);
    connect(clearLogAction, &QAction::triggered, this, [this]() {
        logPanel_->clearLog();
        setStatusMessage(QStringLiteral("已清空日志视图"));
    });
    connect(openLogDirAction, &QAction::triggered, this, []() {
        const auto path = ct::logging::logFilePath();
        if (!path.empty()) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(
                QString::fromStdWString(path.parent_path().wstring())));
        }
    });
    auto *settings = ribbon->addCategoryPage(QStringLiteral("设置"));

    auto *logLevelPanel = settings->addPanel(QStringLiteral("日志级别"));
    logLevelCombo_ = new QComboBox(settings);
    logLevelCombo_->addItem(QStringLiteral("全部"),
                            static_cast<int>(ct::logging::Level::Trace));
    logLevelCombo_->addItem(QStringLiteral("信息及以上"),
                            static_cast<int>(ct::logging::Level::Info));
    logLevelCombo_->addItem(QStringLiteral("警告及以上"),
                            static_cast<int>(ct::logging::Level::Warn));
    logLevelCombo_->addItem(QStringLiteral("错误"),
                            static_cast<int>(ct::logging::Level::Error));
    const int savedLevel = AppSettings::instance().minimumLogLevel();
    const int savedLevelIndex = logLevelCombo_->findData(savedLevel);
    logLevelCombo_->setCurrentIndex(savedLevelIndex >= 0 ? savedLevelIndex : 1);
    logLevelCombo_->setMinimumWidth(120);
    logLevelPanel->addSmallWidget(logLevelCombo_);
    connect(logLevelCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
        const auto level = static_cast<ct::logging::Level>(
            logLevelCombo_->currentData().toInt());
        if (logPanel_) {
            logPanel_->setMinimumLevel(level);
        }
        AppSettings::instance().setMinimumLogLevel(static_cast<int>(level));
        AppSettings::instance().save();
    });

    auto *applicationSettingsPanel =
        settings->addPanel(QStringLiteral("应用设置"));
    applicationSettingsPanel->addLargeAction(settingsAction_);

    if (auto *quick = ribbon->quickAccessBar()) {
        quick->hide();
    }
    titleQuickBar_ = new QToolBar(ribbon);
    titleQuickBar_->setObjectName(QStringLiteral("TitleQuickBar"));
    titleQuickBar_->setMovable(false);
    titleQuickBar_->setFloatable(false);
    titleQuickBar_->setIconSize(QSize(16, 16));
    titleQuickBar_->addAction(newImageAction_);
    titleQuickBar_->addAction(openAction_);
    titleQuickBar_->addSeparator();
    titleQuickBar_->addAction(saveLayoutAction_);
    titleContext_ = new QLabel(QStringLiteral("CTStudio"), ribbon);
    titleContext_->setObjectName(QStringLiteral("TitleContext"));
    titleContext_->setAttribute(Qt::WA_TransparentForMouseEvents);
    commandSearch_ = new CommandSearch(ribbon);
    searchButton_ = new QToolButton(ribbon);
    searchButton_->setObjectName(QStringLiteral("TitleSearchButton"));
    searchButton_->setToolTip(QStringLiteral("搜索命令（Ctrl+K）"));
    searchButton_->setIcon(IconManager::instance().icon(QStringLiteral("search"), 18));
#if SARIBBON_USE_3RDPARTY_FRAMELESSHELPER
    setFramelessHitTestVisible(titleQuickBar_);
    setFramelessHitTestVisible(commandSearch_);
    setFramelessHitTestVisible(searchButton_);
#endif
    connect(searchButton_, &QToolButton::clicked, this, [this]() {
        commandSearch_->openSearch();
        layoutTitleControls();
    });
    const auto registerPage = [this](
        const QString &page,
        std::initializer_list<std::pair<const char *, QAction *>> actions) {
        for (const auto &[id, action] : actions) {
            commandRegistry_.registerAction(QString::fromLatin1(id), action,
                                            page, QStringLiteral("命令"));
            commandSearch_->addCommand(action, page);
        }
    };
    registerPage(QStringLiteral("文件"), {{"ct.file.new", newImageAction_},
        {"ct.file.open", openAction_}, {"ct.file.close", closeImageAction_},
        {"ct.file.closeOthers", closeOthersAction_},
        {"ct.file.closeAll", closeAllAction_},
        {"ct.file.samples", openDemoAction_}, {"ct.file.quit", quitAction_}});
    for (int i = 0; i < 4; ++i) {
        commandRegistry_.registerAction(QStringLiteral("ct.file.sample.%1").arg(i),
                                        sampleActions_[i], QStringLiteral("文件"),
                                        QStringLiteral("示例图像"));
        commandSearch_->addCommand(sampleActions_[i], QStringLiteral("文件"));
    }
    registerPage(QStringLiteral("图像"), {{"ct.image.fit", fitImageAction_},
        {"ct.image.actual", actualSizeAction_}, {"ct.image.focus", focusImageAction_}});
    registerPage(QStringLiteral("工作区"), {{"ct.workspace.splitHorizontal", splitHorizontalAction_},
        {"ct.workspace.splitVertical", splitVerticalAction_},
        {"ct.workspace.float", floatImageAction_}, {"ct.workspace.redock", redockImageAction_},
        {"ct.workspace.merge", mergeImageAction_}, {"ct.workspace.save", saveLayoutAction_},
        {"ct.workspace.restore", restoreLayoutAction_}, {"ct.workspace.reset", resetLayoutAction_},
        {"ct.workspace.showPanels", showAllPanelsAction_},
        {"ct.workspace.hidePanels", hideAllPanelsAction_},
        {"ct.workspace.autoHideRight", autoHideRightAction_},
        {"ct.workspace.autoHideBottom", autoHideBottomAction_}});
    registerPage(QStringLiteral("设备"), {{"ct.device.source", sourceToggle_},
        {"ct.device.detector", detectorToggle_}, {"ct.device.motion", motionToggle_},
        {"ct.device.log", logToggle_}, {"ct.device.alarms", alarmToggle_},
        {"ct.device.tasks", taskToggle_}, {"ct.device.refresh", refreshAction_},
        {"ct.device.clearLog", clearLogAction}, {"ct.device.openLog", openLogDirAction}});
    registerPage(QStringLiteral("设置"), {{"ct.settings.open", settingsAction_}});
    auto *searchShortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+K")), this);
    connect(searchShortcut, &QShortcut::activated, this, [this]() {
        commandSearch_->openSearch();
        layoutTitleControls();
    });
    auto *closeSearchShortcut = new QShortcut(QKeySequence(Qt::Key_Escape), commandSearch_);
    closeSearchShortcut->setContext(Qt::WidgetShortcut);
    connect(closeSearchShortcut, &QShortcut::activated, this, [this]() {
        commandSearch_->clear();
        if (width() < 1100) commandSearch_->hide();
        ribbonBar()->setFocus();
    });
    ribbon->installEventFilter(this);
    QTimer::singleShot(0, this, [this]() { layoutTitleControls(); });
}

void MainWindow::applyVs2026RibbonTheme() {
    auto *ribbon = ribbonBar();
    if (!ribbon) {
        return;
    }
    if (!theme::isDark()) {
        SA::applyRibbonTheme(this, ribbon,
                             SARibbonTheme::RibbonThemeOffice2021Blue);
        setStyleSheet(styleSheet() + theme::ribbonStyleSheet());
        QTimer::singleShot(0, this, [this]() { layoutTitleControls(); });
        return;
    }
    SA::SARibbonThemePalette palette;
    if (!palette.loadFromJson(theme::ribbonPaletteJson())) {
        ct::logging::warn("ui", "VS2026 ribbon palette load failed");
        return;
    }
    SA::applyRibbonTheme(this, ribbon, SARibbonTheme::RibbonThemeDark2, palette);
    setStyleSheet(styleSheet() + theme::ribbonStyleSheet());
    QTimer::singleShot(0, this, [this]() { layoutTitleControls(); });
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event) {
    if (watched == ribbonBar() &&
        (event->type() == QEvent::Resize || event->type() == QEvent::LayoutRequest)) {
        QTimer::singleShot(0, this, [this]() { layoutTitleControls(); });
    }
    return SARibbonMainWindow::eventFilter(watched, event);
}

void MainWindow::layoutTitleControls() {
    auto *ribbon = ribbonBar();
    if (!ribbon || !titleQuickBar_ || !titleContext_ || !commandSearch_) return;
    const int height = ribbon->titleBarHeight();
    const int controlHeight = theme::metrics().titleControlHeight;
    const int y = (height - controlHeight) / 2;
    const int width = ribbon->width();
    const int quickWidth = titleQuickBar_->sizeHint().width();
    const int quickX = height;
    titleQuickBar_->setGeometry(quickX, y, quickWidth, controlHeight);
    const int searchWidth = qMin(380, qMax(260, width / 4));
    const int searchX = (width - searchWidth) / 2;
    const int labelX = quickX + quickWidth + 8;
    const int labelWidth = qMax(60, searchX - labelX - 20);
    titleContext_->setGeometry(labelX, y, labelWidth, controlHeight);
    titleContext_->setText(titleContext_->fontMetrics().elidedText(
        titleContext_->toolTip().isEmpty() ? QStringLiteral("CTStudio")
                                           : titleContext_->toolTip(),
        Qt::ElideRight, labelWidth));
    if (width >= 1100) {
        searchButton_->hide();
        commandSearch_->setGeometry(searchX, y, searchWidth, controlHeight);
        commandSearch_->show();
    } else {
        searchButton_->setGeometry(searchX + searchWidth / 2 - controlHeight / 2,
                                   y, controlHeight, controlHeight);
        searchButton_->show();
        if (commandSearch_->hasFocus()) {
            commandSearch_->setGeometry(searchX, y, searchWidth, controlHeight);
            commandSearch_->raise();
        } else {
            commandSearch_->hide();
        }
    }
}

void MainWindow::refreshTheme() {
    if (auto *ribbon = ribbonBar()) {
        ribbon->setTitleBarHeight(theme::metrics().titleBarHeight);
        ribbon->setTabBarHeight(qMax(theme::metrics().ribbonTabHeight,
                                     ribbon->fontMetrics().height() + 8));
    }
    if (auto *buttons = windowButtonBar())
        buttons->setWindowButtonWidth(theme::metrics().titleButtonWidth);
    if (dockManager_) {
        dockManager_->setColorSchemeMode(theme::isDark()
            ? ads::CDockManager::ColorSchemeMode::Dark
            : ads::CDockManager::ColorSchemeMode::Light);
        outerDockBaseStyle_ = dockManager_->styleSheet();
        dockManager_->setStyleSheet(outerDockBaseStyle_ + theme::dockStyleSheet());
    }
    if (imageDockManager_) {
        imageDockManager_->setColorSchemeMode(theme::isDark()
            ? ads::CDockManager::ColorSchemeMode::Dark
            : ads::CDockManager::ColorSchemeMode::Light);
        imageDockBaseStyle_ = imageDockManager_->styleSheet();
        imageDockManager_->setStyleSheet(imageDockBaseStyle_ + theme::dockStyleSheet());
    }
    applyVs2026RibbonTheme();
    QTimer::singleShot(0, this, [this]() { layoutTitleControls(); });
}

QWidget *MainWindow::createAboutWidget() {
    auto *widget = new QWidget;
    auto *layout = new QVBoxLayout(widget);
    layout->setContentsMargins(2, 0, 2, 0);
    layout->setSpacing(2);
    auto *title = new QLabel(QStringLiteral("CTStudio 多图像停靠工作区"), widget);
    title->setObjectName(QStringLiteral("PanelNote"));
    auto *detail = new QLabel(
        QStringLiteral("Qt 6 · SARibbon · Qt ADS · spdlog"), widget);
    detail->setObjectName(QStringLiteral("PanelNote"));
    detail->setMinimumWidth(190);
    layout->addWidget(title);
    layout->addWidget(detail);
    return widget;
}

void MainWindow::buildStatusBar() {
    auto *bar = statusBar();
    bar->setFixedHeight(34);
    bar->setSizeGripEnabled(false);

    statusActive_ = new QLabel(QStringLiteral("活动图像：无"), bar);
    statusActive_->setObjectName(QStringLiteral("Secondary"));
    statusActive_->setMinimumWidth(260);
    statusCount_ = new QLabel(QStringLiteral("窗口：0"), bar);
    statusCount_->setObjectName(QStringLiteral("Secondary"));
    statusCount_->setMinimumWidth(80);
    statusMessage_ = new QLabel(QStringLiteral("就绪"), bar);
    statusMessage_->setObjectName(QStringLiteral("Secondary"));
    statusMessage_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    auto *product = new QLabel(
        QStringLiteral("Qt 6 · SARibbon · Qt ADS · spdlog"), bar);
    product->setObjectName(QStringLiteral("Secondary"));

    bar->addWidget(statusActive_);
    bar->addWidget(statusCount_);
    bar->addWidget(statusMessage_, 1);
    bar->addPermanentWidget(product);
}

void MainWindow::connectActions() {
    connect(newImageAction_, &QAction::triggered, this,
            [this]() { createNewImageWindow(); });
    connect(addImageTabAction_, &QAction::triggered, this,
            [this]() { createNewImageWindow(); });
    connect(openAction_, &QAction::triggered, this,
            [this]() { openImagesInteractive(); });
    connect(openDemoAction_, &QAction::triggered, this,
            [this]() { openDemoImages(); });
    connect(closeImageAction_, &QAction::triggered, this, [this]() {
        workspace_->closeCurrentImage();
        updateActionStates();
        updateStatus();
    });
    connect(closeOthersAction_, &QAction::triggered, this,
            [this]() { closeOtherImagesWithConfirmation(workspace_->activeImageId()); });
    connect(closeAllAction_, &QAction::triggered, this,
            [this]() { closeAllImagesWithConfirmation(); });

    for (int index = 0; index < 4; ++index) {
        connect(sampleActions_[index], &QAction::triggered, this,
                [this, index]() {
                    const auto result = workspace_->openSampleImage(index);
                    if (result.ok()) {
                        setStatusMessage(
                            QStringLiteral("已打开示例图像 %1")
                                .arg(QChar(static_cast<char16_t>('A' + index))));
                    } else {
                        setStatusMessage(
                            QStringLiteral("打开示例图像失败：") + result.error,
                            true);
                    }
                    updateActionStates();
                    updateStatus();
                });
    }

    connect(saveLayoutAction_, &QAction::triggered, this,
            [this]() { saveLayoutInteractive(); });
    connect(restoreLayoutAction_, &QAction::triggered, this,
            [this]() { restoreLayoutInteractive(); });
    connect(resetLayoutAction_, &QAction::triggered, this,
            [this]() { resetLayout(); });
    connect(settingsAction_, &QAction::triggered, this,
            [this]() { openSettingsDialog(); });
    connect(quitAction_, &QAction::triggered, this, [this]() { close(); });

    connect(refreshAction_, &QAction::triggered, this,
            [this]() { refreshPanels(); });
    connect(splitHorizontalAction_, &QAction::triggered, this, [this]() {
        if (workspace_->splitCurrentHorizontally()) {
            setStatusMessage(QStringLiteral("已创建左右分屏"));
        } else {
            setStatusMessage(QStringLiteral("没有可执行分屏的活动图像"), true);
        }
        updateActionStates();
        updateStatus();
    });
    connect(splitVerticalAction_, &QAction::triggered, this, [this]() {
        if (workspace_->splitCurrentVertically()) {
            setStatusMessage(QStringLiteral("已创建上下分屏"));
        } else {
            setStatusMessage(QStringLiteral("没有可执行分屏的活动图像"), true);
        }
        updateActionStates();
        updateStatus();
    });
    connect(floatImageAction_, &QAction::triggered, this, [this]() {
        if (workspace_->floatCurrentImage()) {
            setStatusMessage(QStringLiteral("活动图像已浮动"));
        }
        updateActionStates();
        updateStatus();
    });
    connect(redockImageAction_, &QAction::triggered, this, [this]() {
        if (workspace_->redockCurrentImage()) {
            setStatusMessage(QStringLiteral("活动图像已重新停靠"));
        }
        updateActionStates();
        updateStatus();
    });
    connect(mergeImageAction_, &QAction::triggered, this, [this]() {
        if (workspace_->mergeCurrentToCentralTabs()) {
            setStatusMessage(QStringLiteral("活动图像已合并到中央标签组"));
        }
        updateActionStates();
        updateStatus();
    });
    connect(fitImageAction_, &QAction::triggered, this, [this]() {
        if (auto *win = workspace_->window(workspace_->activeImageId())) {
            win->canvas()->fitToWindow();
            updateStatus();
        }
    });
    connect(actualSizeAction_, &QAction::triggered, this, [this]() {
        if (auto *win = workspace_->window(workspace_->activeImageId())) {
            win->canvas()->actualSize();
            updateStatus();
        }
    });
    connect(focusImageAction_, &QAction::triggered, this, [this]() {
        workspace_->toggleFocusMode();
        updateActionStates();
    });

    connect(showAllPanelsAction_, &QAction::triggered, this,
            [this]() { showAllPanels(); });
    connect(hideAllPanelsAction_, &QAction::triggered, this,
            [this]() { hideAllPanels(); });
    connect(autoHideRightAction_, &QAction::triggered, this, [this]() {
        autoHidePanelGroup({sourceDock_, detectorDock_, motionDock_}, true);
    });
    connect(autoHideBottomAction_, &QAction::triggered, this, [this]() {
        autoHidePanelGroup({logDock_, alarmDock_, taskDock_}, false);
    });
}

void MainWindow::connectWorkspace() {
    workspace_->setActiveImageChanged([this](const QString &) {
        if (dockFocusFrame_) {
            if (auto *dock = workspace_->dockWidget(workspace_->activeImageId()))
                dockFocusFrame_->focusArea(dock->dockAreaWidget());
        }
        updateActionStates();
        updateStatus();
    });
    workspace_->setImagesChanged([this]() {
        if (imageDocumentHost_) {
            imageDocumentHost_->updateEmptyState();
        }
        updateActionStates();
        updateStatus();
        QTimer::singleShot(0, this, [this]() {
            if (!dockFocusFrame_ || !workspace_) return;
            if (auto *dock = workspace_->dockWidget(workspace_->activeImageId()))
                dockFocusFrame_->focusArea(dock->dockAreaWidget());
        });
    });
    workspace_->setImageTabContextMenuBuilder(
        [this](QMenu *menu, const QString &id) {
            populateImageTabContextMenu(menu, id);
        });
}

void MainWindow::updateActionStates() {
    if (!workspace_) {
        return;
    }
    const bool hasActive = !workspace_->activeImageId().isEmpty();
    auto *activeWindow = workspace_->window(workspace_->activeImageId());
    const bool hasImage = activeWindow && activeWindow->hasImage();
    const int count = workspace_->imageCount();
    const int closable = workspace_->closableImageCount();
    const int closableOthers =
        workspace_->closableImageCount(workspace_->activeImageId());

    if (closeImageAction_) closeImageAction_->setEnabled(hasActive);
    if (closeOthersAction_) closeOthersAction_->setEnabled(closableOthers > 0);
    if (closeAllAction_) closeAllAction_->setEnabled(closable > 0);
    if (splitHorizontalAction_) {
        splitHorizontalAction_->setEnabled(hasActive && count > 1);
    }
    if (splitVerticalAction_) {
        splitVerticalAction_->setEnabled(hasActive && count > 1);
    }
    if (floatImageAction_) floatImageAction_->setEnabled(hasActive);
    if (redockImageAction_) redockImageAction_->setEnabled(hasActive);
    if (mergeImageAction_) {
        mergeImageAction_->setEnabled(hasActive && count > 1);
    }
    if (fitImageAction_) fitImageAction_->setEnabled(hasImage);
    if (actualSizeAction_) actualSizeAction_->setEnabled(hasImage);
    if (focusImageAction_) {
        focusImageAction_->setEnabled(hasActive && count > 1);
        focusImageAction_->setChecked(workspace_->isFocusMode());
    }
}

void MainWindow::updateStatus() {
    if (!workspace_) {
        return;
    }
    if (statusActive_) {
        const QString activeId = workspace_->activeImageId();
        auto *win = workspace_->window(activeId);
        if (activeId.isEmpty() || !win) {
            statusActive_->setText(QStringLiteral("活动图像：无"));
            statusActive_->setToolTip(QString());
            if (titleContext_) titleContext_->setToolTip(QStringLiteral("CTStudio"));
        } else {
            statusActive_->setText(QStringLiteral("活动图像：") +
                                   win->displayTitle());
            statusActive_->setToolTip(win->statusText());
            if (titleContext_) titleContext_->setToolTip(
                QStringLiteral("CTStudio · ") + win->displayTitle());
        }
        layoutTitleControls();
    }
    if (statusCount_) {
        statusCount_->setText(
            QStringLiteral("窗口：%1").arg(workspace_->imageCount()));
    }
    updateActionStates();
}

void MainWindow::setStatusMessage(const QString &message, bool error) {
    if (statusMessage_) {
        statusMessage_->setText(message);
        statusMessage_->setToolTip(message);
        statusMessage_->setStyleSheet(
            error ? QStringLiteral("color:#FF99A4;") : QString());
    }
    ct::logging::log(error ? logging::Level::Warn : logging::Level::Info, "ui",
                     message.toStdString());
    if (error) NotificationManager::instance().notify(QStringLiteral("CTStudio"), message);
}

void MainWindow::refreshPanels() {
    if (sourcePanel_) sourcePanel_->refresh();
    if (detectorPanel_) detectorPanel_->refresh();
    if (motionPanel_) motionPanel_->refresh();
    setStatusMessage(QStringLiteral("面板已刷新（只读占位，未接入设备后端）"));
}

void MainWindow::openImagesInteractive() {
    QString startDirectory = AppSettings::instance().lastImageDirectory();
    if (!startDirectory.isEmpty() && !QFileInfo(startDirectory).isDir()) {
        startDirectory.clear();
    }
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, QStringLiteral("打开图像"), startDirectory,
        QString::fromLatin1(kImageFilter), nullptr,
        QFileDialog::DontUseNativeDialog);
    if (paths.isEmpty()) {
        return;
    }
    if (!paths.isEmpty()) {
        AppSettings::instance().setLastImageDirectory(
            QFileInfo(paths.first()).absolutePath());
        AppSettings::instance().save();
    }
    const auto results = workspace_->openImageFiles(paths);
    int opened = 0;
    QStringList failures;
    for (const auto &result : results) {
        if (result.error.isEmpty()) {
            ++opened;
        } else {
            failures.append(result.error);
        }
    }
    QString message = QStringLiteral("已打开 %1/%2 个图像窗口")
                          .arg(opened)
                          .arg(results.size());
    if (!failures.isEmpty()) {
        message += QStringLiteral("；失败：") + failures.join(QStringLiteral("；"));
    }
    setStatusMessage(message, !failures.isEmpty());
    updateActionStates();
    updateStatus();
}

void MainWindow::openImagePaths(const QStringList &paths) {
    if (paths.isEmpty()) {
        return;
    }
    const auto results = workspace_->openImageFiles(paths);
    int opened = 0;
    for (const auto &result : results) {
        if (result.error.isEmpty()) ++opened;
    }
    setStatusMessage(QStringLiteral("已打开 %1/%2 个图像窗口")
                         .arg(opened)
                         .arg(results.size()));
    updateActionStates();
    updateStatus();
}

void MainWindow::openDemoImages() {
    const auto results = workspace_->openAllSampleImages();
    int opened = 0;
    QStringList failures;
    for (const auto &result : results) {
        if (result.error.isEmpty()) {
            ++opened;
        } else {
            failures.append(result.error);
        }
    }
    QString message =
        QStringLiteral("已打开示例图像 %1/%2").arg(opened).arg(results.size());
    if (!failures.isEmpty()) {
        message += QStringLiteral("；失败：") + failures.join(QStringLiteral("；"));
    }
    setStatusMessage(message, !failures.isEmpty());
    updateActionStates();
    updateStatus();
}

void MainWindow::saveLayoutInteractive() {
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("保存工作区布局"),
        workspace_->defaultLayoutPath(),
        QStringLiteral("CTStudio 布局 (*.json);;所有文件 (*.*)"));
    if (path.isEmpty()) {
        return;
    }
    QString error;
    if (workspace_->saveWorkspace(path, &error)) {
        setStatusMessage(QStringLiteral("已保存工作区布局：") + path);
    } else {
        setStatusMessage(QStringLiteral("保存布局失败：") + error, true);
    }
}

void MainWindow::restoreLayoutInteractive() {
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("恢复工作区布局"),
        workspace_->defaultLayoutPath(),
        QStringLiteral("CTStudio 布局 (*.json);;所有文件 (*.*)"));
    if (path.isEmpty()) {
        return;
    }
    QString message;
    if (workspace_->restoreWorkspace(path, &message)) {
        setStatusMessage(message);
    } else {
        setStatusMessage(QStringLiteral("恢复布局失败：") + message, true);
    }
    updateActionStates();
    updateStatus();
}

void MainWindow::resetLayout() {
    QString message;
    workspace_->resetToDefaultLayout(&message);
    setStatusMessage(message);
    updateActionStates();
    updateStatus();
}

void MainWindow::setPanelVisibility(ads::CDockWidget *dock, bool visible) {
    if (!dock) {
        return;
    }
    if (visible) {
        if (dock->isAutoHide()) {
            dock->setAutoHide(false);
        }
        dock->toggleView(true);
    } else {
        dock->toggleView(false);
    }
}

void MainWindow::showAllPanels() {
    for (auto *dock : panelDocks_) {
        setPanelVisibility(dock, true);
    }
    setStatusMessage(QStringLiteral("已显示全部工具面板"));
}

void MainWindow::hideAllPanels() {
    for (auto *dock : panelDocks_) {
        setPanelVisibility(dock, false);
    }
    setStatusMessage(QStringLiteral("已隐藏全部工具面板"));
}

void MainWindow::autoHidePanelGroup(const QList<ads::CDockWidget *> &docks,
                                    bool rightSide) {
    bool allAutoHidden = !docks.isEmpty();
    for (auto *dock : docks) {
        if (!dock || !dock->isAutoHide()) {
            allAutoHidden = false;
            break;
        }
    }
    for (auto *dock : docks) {
        if (!dock) {
            continue;
        }
        if (allAutoHidden) {
            dock->setAutoHide(false);
            dock->toggleView(true);
        } else {
            dock->setAutoHide(true, rightSide ? ads::SideBarRight
                                              : ads::SideBarBottom);
        }
    }
    setStatusMessage(allAutoHidden ? QStringLiteral("面板已恢复停靠")
                                  : QStringLiteral("面板已切换为自动隐藏"));
}

void MainWindow::createNewImageWindow() {
    if (!workspace_) {
        return;
    }
    workspace_->createImageWindow();
    setStatusMessage(QStringLiteral("已创建图像窗口"));
    updateActionStates();
    updateStatus();
}

void MainWindow::openSettingsDialog() {
    SettingsDialog dialog(this);
    if (dialog.exec() == QDialog::Accepted) {
        applySettingsFromStore();
        setStatusMessage(QStringLiteral("通用设置已更新"));
    }
}

void MainWindow::applySettingsFromStore() {
    if (workspace_) {
        for (const QString &id : workspace_->imageIds())
            if (auto *window = workspace_->window(id)) window->applyDisplaySettings();
    }
    const auto level = static_cast<logging::Level>(
        AppSettings::instance().minimumLogLevel());
    if (logPanel_) {
        logPanel_->setMinimumLevel(level);
    }
    if (logLevelCombo_) {
        const QSignalBlocker blocker(logLevelCombo_);
        const int index = logLevelCombo_->findData(static_cast<int>(level));
        if (index >= 0) {
            logLevelCombo_->setCurrentIndex(index);
        }
    }
    updateActionStates();
}

bool MainWindow::confirmCloseImages(int count, const QString &title) {
    if (count <= 1 ||
        !AppSettings::instance().confirmCloseMultipleImages()) {
        return true;
    }
    return QMessageBox::question(
               this, title,
               QStringLiteral("将关闭 %1 个图像窗口，继续吗？").arg(count),
               QMessageBox::Yes | QMessageBox::No, QMessageBox::No) ==
           QMessageBox::Yes;
}

void MainWindow::closeAllImagesWithConfirmation() {
    if (!workspace_) {
        return;
    }
    const int count = workspace_->closableImageCount();
    if (count <= 0) {
        return;
    }
    if (!confirmCloseImages(count, QStringLiteral("关闭所有图像窗口"))) {
        return;
    }
    workspace_->closeAllImages();
    setStatusMessage(workspace_->imageCount() > 0
                         ? QStringLiteral("已关闭全部未固定图像窗口（固定标签保留）")
                         : QStringLiteral("已关闭全部图像窗口"));
    updateActionStates();
    updateStatus();
}

void MainWindow::closeOtherImagesWithConfirmation(const QString &keepId) {
    if (!workspace_) {
        return;
    }
    const int count = workspace_->closableImageCount(keepId);
    if (count <= 0) {
        return;
    }
    if (!confirmCloseImages(count, QStringLiteral("关闭其他图像窗口"))) {
        return;
    }
    if (!keepId.isEmpty()) {
        workspace_->activateImage(keepId);
    }
    workspace_->closeOtherImages(keepId);
    setStatusMessage(workspace_->imageCount() > 1
                         ? QStringLiteral("已关闭其他未固定图像窗口（固定标签保留）")
                         : QStringLiteral("已关闭其他图像窗口"));
    updateActionStates();
    updateStatus();
}

void MainWindow::populateImageTabContextMenu(QMenu *menu, const QString &id) {
    if (!menu || !workspace_) {
        return;
    }
    auto *win = workspace_->window(id);
    const bool hasImage = win && win->hasImage();
    const bool hasPath = win && !win->sourcePath().isEmpty();

    auto *saveAction = menu->addAction(QStringLiteral("保存图像…"));
    saveAction->setEnabled(hasImage);
    connect(saveAction, &QAction::triggered, this, [this, id]() {
        QString error;
        if (workspace_->saveImageAs(id, &error)) {
            setStatusMessage(QStringLiteral("图像已另存为"));
        } else if (!error.isEmpty()) {
            setStatusMessage(QStringLiteral("保存图像失败：") + error, true);
        }
        updateStatus();
    });

    auto *closeAction = menu->addAction(QStringLiteral("关闭"));
    closeAction->setEnabled(win != nullptr);
    connect(closeAction, &QAction::triggered, this, [this, id]() {
        workspace_->closeImage(id);
        updateActionStates();
        updateStatus();
    });

    auto *closeAllAction = menu->addAction(QStringLiteral("关闭所有图像窗口"));
    closeAllAction->setEnabled(workspace_->closableImageCount() > 0);
    connect(closeAllAction, &QAction::triggered, this,
            [this]() { closeAllImagesWithConfirmation(); });

    auto *closeOthersAction =
        menu->addAction(QStringLiteral("关闭其他图像窗口"));
    closeOthersAction->setEnabled(workspace_->closableImageCount(id) > 0);
    connect(closeOthersAction, &QAction::triggered, this, [this, id]() {
        closeOtherImagesWithConfirmation(id);
    });

    auto *copyPathAction = menu->addAction(QStringLiteral("复制完整路径"));
    copyPathAction->setEnabled(hasPath);
    connect(copyPathAction, &QAction::triggered, this, [this, id]() {
        if (workspace_->copyImagePath(id)) {
            setStatusMessage(QStringLiteral("已复制图像完整路径"));
        } else {
            setStatusMessage(QStringLiteral("复制路径失败：系统剪贴板不可用"), true);
        }
    });

    auto *openFolderAction = menu->addAction(QStringLiteral("打开所在文件夹"));
    openFolderAction->setEnabled(hasPath);
    connect(openFolderAction, &QAction::triggered, this, [this, id]() {
        if (!workspace_->openImageFolder(id)) {
            setStatusMessage(QStringLiteral("无法打开图像所在文件夹"), true);
        }
    });
}

bool MainWindow::confirmExitApplication() {
    const int count = workspace_ ? workspace_->imageCount() : 0;
    const bool needExit = AppSettings::instance().confirmExit();
    const bool needMultiple =
        AppSettings::instance().confirmCloseMultipleImages() && count > 1;
    if (!needExit && !needMultiple) {
        return true;
    }
    QString text = needMultiple
                       ? QStringLiteral("当前有 %1 个图像窗口。确定退出吗？")
                             .arg(count)
                       : QStringLiteral("确定退出 CTStudio 吗？");
    if (persistLayout_ &&
        AppSettings::instance().autoSaveLayoutOnClose()) {
        text += QStringLiteral("\n当前工作区布局将自动保存。");
    }
    return QMessageBox::question(this, QStringLiteral("确认退出"), text,
                                 QMessageBox::Yes | QMessageBox::No,
                                 QMessageBox::No) == QMessageBox::Yes;
}

void MainWindow::closeEvent(QCloseEvent *event) {
    if (!confirmExitApplication()) {
        event->ignore();
        return;
    }
    if (persistLayout_ && workspace_ &&
        AppSettings::instance().autoSaveLayoutOnClose()) {
        QString error;
        if (workspace_->saveToDefaultLocation(&error)) {
            ct::logging::info("ui", "退出时已自动保存工作区布局");
        } else {
            ct::logging::warn("ui", "退出时自动保存布局失败：{}",
                              error.toStdString());
        }
    }
    QMainWindow::closeEvent(event);
}

#if defined(Q_OS_WIN)
bool MainWindow::querySnapLayoutHit(const QPoint &globalLogical,
                                    qintptr *hit) const {
    if (!hit) {
        return false;
    }
    const qreal dpr = devicePixelRatioF();
    POINT screenPoint{qRound(globalLogical.x() * dpr),
                      qRound(globalLogical.y() * dpr)};
    *hit = static_cast<qintptr>(
        ::SendMessageW(reinterpret_cast<HWND>(winId()), WM_NCHITTEST, 0,
                       MAKELPARAM(screenPoint.x, screenPoint.y)));
    return true;
}
#endif

int MainWindow::runUiSnapshot(const QString &directory) {
    QDir().mkpath(directory);
    QDir dir(directory);
    QStringList report;
    int failures = 0;
    QString message;

    const auto saveMain = [&](const QString &name) {
        pumpEvents();
        const QString path = dir.filePath(name);
        const bool ok = grab().save(path);
        report.append(QStringLiteral("%1: %2")
                          .arg(name, ok ? QStringLiteral("ok")
                                        : QStringLiteral("failed")));
        if (!ok) {
            ++failures;
        }
    };
    const auto layoutText = [this]() {
        QString text = QStringLiteral("outer:\n") +
                       describeSplitter(rootSplitterOf(dockManager_));
        text += QStringLiteral("images:\n");
        if (imageDockManager_ && imageDockManager_->dockAreaCount() > 0) {
            text += describeSplitter(rootSplitterOf(imageDockManager_));
        } else {
            text += QStringLiteral("<empty>\n");
        }
        return text;
    };

    workspace_->resetToDefaultLayout(&message);
    report.append(QStringLiteral("default: ") + message);
    pumpEvents(80);
    {
        auto *hostArea = imageDocumentDock_
                             ? imageDocumentDock_->dockAreaWidget()
                             : nullptr;
        const bool emptyImages = workspace_->imageCount() == 0;
        const bool emptyInner = imageDockManager_->dockAreaCount() == 0;
        const bool hostVisible = imageDocumentHost_->isVisible();
        const bool titleBarHidden =
            hostArea && hostArea->titleBar() &&
            !hostArea->titleBar()->isVisible();
        const bool plusVisible = imageDocumentHost_->addButton()->isVisible();
        report.append(
            QStringLiteral("empty-workspace: noImages=%1 noInnerAreas=%2 "
                           "hostVisible=%3 titleBarHidden=%4 emptyPlus=%5")
                .arg(emptyImages ? 1 : 0)
                .arg(emptyInner ? 1 : 0)
                .arg(hostVisible ? 1 : 0)
                .arg(titleBarHidden ? 1 : 0)
                .arg(plusVisible ? 1 : 0));
        if (!emptyImages || !emptyInner || !hostVisible || !titleBarHidden ||
            !plusVisible) {
            ++failures;
        }
    }
    saveMain(QStringLiteral("01-default.png"));
    report.append(QStringLiteral("layout-01:\n") + layoutText());

    const int originalThemeMode = static_cast<int>(AppSettings::instance().themeMode());
    theme::setMode(1);
    pumpEvents(80);
    saveMain(QStringLiteral("15-theme-light.png"));
    theme::setMode(2);
    pumpEvents(80);
    saveMain(QStringLiteral("15-theme-dark.png"));
    theme::setMode(originalThemeMode);
    pumpEvents(80);
    const auto themePalette = QApplication::palette();
    const QString themeWindow = themePalette.color(QPalette::Window).name();
    const QString themeAccent = themePalette.color(QPalette::Highlight).name();
    const bool ribbonThemeApplied =
        styleSheet().contains(theme::isDark() ? QStringLiteral("9184ee")
                                              : QStringLiteral("6757ce"),
                              Qt::CaseInsensitive);
    report.append(QStringLiteral("theme: window=%1 accent=%2 ribbon=%3")
                      .arg(themeWindow, themeAccent)
                      .arg(ribbonThemeApplied ? 1 : 0));
    if (themeWindow.compare(theme::isDark() ? QStringLiteral("#1c1c1c")
                                           : QStringLiteral("#f6f6fa"),
                            Qt::CaseInsensitive) != 0 ||
        themeAccent.compare(theme::isDark() ? QStringLiteral("#9184ee")
                                           : QStringLiteral("#6757ce"),
                            Qt::CaseInsensitive) != 0 ||
        !ribbonThemeApplied) {
        ++failures;
    }
    saveMain(QStringLiteral("15-vs2026-style.png"));
    const bool originalContrast = AppSettings::instance().highContrast();
    AppSettings::instance().setHighContrast(true);
    theme::refreshAppearance();
    pumpEvents(100);
    saveMain(QStringLiteral("15-high-contrast.png"));
    AppSettings::instance().setHighContrast(originalContrast);
    theme::refreshAppearance();

#if defined(Q_OS_WIN)
    if (auto *bar = windowButtonBar()) {
        const bool titleHeightCorrect = ribbonBar() &&
            ribbonBar()->titleBarHeight() == theme::metrics().titleBarHeight &&
            bar->height() == theme::metrics().titleBarHeight;
        report.append(QStringLiteral("title-bar-height=%1 button-bar-height=%2 expected=%3")
                          .arg(ribbonBar() ? ribbonBar()->titleBarHeight() : 0)
                          .arg(bar->height()).arg(theme::metrics().titleBarHeight));
        if (!titleHeightCorrect) ++failures;
        auto *minimizeButton = bar->minimizeButton();
        auto *maximizeButton = bar->maximizeButton();
        auto *closeButton = bar->closeButton();
        if (minimizeButton && maximizeButton && closeButton) {
            const bool equalButtons = minimizeButton->size() == maximizeButton->size() &&
                                      maximizeButton->size() == closeButton->size();
            report.append(QStringLiteral("window-buttons: min=%1x%2 max=%3x%4 close=%5x%6 equal=%7")
                              .arg(minimizeButton->width()).arg(minimizeButton->height())
                              .arg(maximizeButton->width()).arg(maximizeButton->height())
                              .arg(closeButton->width()).arg(closeButton->height())
                              .arg(equalButtons ? 1 : 0));
            if (!equalButtons) ++failures;
        } else {
            report.append(QStringLiteral("window-buttons: missing"));
            ++failures;
        }
        if (maximizeButton && maximizeButton->isVisible()) {
            const QPoint globalLogical =
                maximizeButton->mapToGlobal(maximizeButton->rect().center());
            qintptr hit = 0;
            querySnapLayoutHit(globalLogical, &hit);
            report.append(QStringLiteral("snap-layout-hit=%1 (expected %2)")
                              .arg(hit)
                              .arg(HTMAXBUTTON));
            const LONG_PTR style = ::GetWindowLongPtrW(
                reinterpret_cast<HWND>(winId()), GWL_STYLE);
            report.append(
                QStringLiteral("window-style: maximizebox=%1 thickframe=%2")
                    .arg((style & WS_MAXIMIZEBOX) ? 1 : 0)
                    .arg((style & WS_THICKFRAME) ? 1 : 0));
            if (hit != HTMAXBUTTON) {
                ++failures;
            }
        } else {
            report.append(QStringLiteral("snap-layout-hit: maximize button missing"));
            ++failures;
        }
    }
#endif

    workspace_->closeAllImages(true);
    const auto results = workspace_->openAllSampleImages();
    int opened = 0;
    for (const auto &result : results) {
        if (result.error.isEmpty()) {
            ++opened;
        } else {
            report.append(QStringLiteral("open-error: ") + result.error);
        }
    }
    report.append(QStringLiteral("opened-samples: %1/%2")
                      .arg(opened)
                      .arg(results.size()));
    if (opened != 4) ++failures;
    {
        int plusActions = 0;
        for (const auto &id : workspace_->imageIds()) {
            if (auto *dock = workspace_->dockWidget(id)) {
                plusActions =
                    qMax(plusActions, dock->titleBarActions().size());
            }
        }
        report.append(
            QStringLiteral("titlebar-plus-actions=%1").arg(plusActions));
        if (plusActions <= 0) {
            ++failures;
        }
    }
    saveMain(QStringLiteral("02-four-tabs.png"));
    report.append(QStringLiteral("layout-02:\n") + layoutText());

    const QStringList ids = workspace_->imageIds();
    if (ids.size() >= 2 && workspace_->setImagePinned(ids[1], true)) {
        auto *pinnedDock = workspace_->dockWidget(ids[1]);
        auto *pinnedArea = pinnedDock ? pinnedDock->dockAreaWidget() : nullptr;
        const bool leftmost =
            pinnedArea && pinnedArea->dockWidget(0) == pinnedDock;
        report.append(QStringLiteral("pin: id=%1 leftmost=%2")
                          .arg(ids[1])
                          .arg(leftmost ? 1 : 0));
        if (!leftmost) {
            ++failures;
        }
        saveMain(QStringLiteral("16-pinned-tab.png"));

        if (auto *tab = qobject_cast<StudioDockWidgetTab *>(
                pinnedDock->tabWidget())) {
            QMenu menu;
            tab->buildContextMenu(&menu);
            QStringList labels;
            for (auto *action : menu.actions()) {
                if (!action->isSeparator()) {
                    labels.append(action->text());
                }
            }
            report.append(QStringLiteral("tab-menu: ") +
                          labels.join(QStringLiteral(" | ")));
            if (labels.size() != 6) {
                ++failures;
            }
            menu.ensurePolished();
            menu.adjustSize();
            const bool ok = menu.grab().save(
                dir.filePath(QStringLiteral("17-tab-menu.png")));
            report.append(QStringLiteral("17-tab-menu.png: %1")
                              .arg(ok ? QStringLiteral("ok")
                                      : QStringLiteral("failed")));
            if (!ok) {
                ++failures;
            }
        }
    }

    if (ids.size() >= 2) {
        workspace_->activateImage(ids[1]);
        if (!workspace_->splitCurrentHorizontally()) ++failures;
        saveMain(QStringLiteral("03-split-h.png"));
        report.append(QStringLiteral("layout-03:\n") + layoutText());
    }
    if (ids.size() >= 3) {
        workspace_->activateImage(ids[2]);
        if (!workspace_->splitCurrentVertically()) ++failures;
        saveMain(QStringLiteral("04-split-v.png"));
        report.append(QStringLiteral("layout-04:\n") + layoutText());
    }
    if (ids.size() >= 4) {
        workspace_->activateImage(ids[3]);
        if (!workspace_->splitCurrentHorizontally()) ++failures;
        saveMain(QStringLiteral("05-four-panes.png"));
        report.append(QStringLiteral("layout-05:\n") + layoutText());
        const int beforeFocusAreas = imageDockManager_->dockAreaCount();
        if (!workspace_->toggleFocusMode()) ++failures;
        saveMain(QStringLiteral("05-focus-mode.png"));
        workspace_->exitFocusMode();
        if (imageDockManager_->dockAreaCount() != beforeFocusAreas) ++failures;
        workspace_->activateImage(ids[3]);
        const QString floatTarget = workspace_->activeImageId();
        report.append(QStringLiteral("float-target: ") + floatTarget);
        if (!workspace_->floatCurrentImage()) ++failures;
        pumpEvents(250);
        if (auto *dock = workspace_->dockWidget(floatTarget)) {
            QWidget *top = dock->window();
            report.append(
                QStringLiteral("float-state: floating=%1 top=%2 sameAsMain=%3")
                    .arg(dock->isFloating())
                    .arg(top ? QString::fromLatin1(top->metaObject()->className())
                             : QStringLiteral("null"))
                    .arg(top == this));
            if (top && top != this) {
                top->raise();
                QApplication::processEvents();
                const bool ok = top->grab().save(
                    dir.filePath(QStringLiteral("06-float-window.png")));
                report.append(QStringLiteral("06-float-window.png: %1")
                                  .arg(ok ? QStringLiteral("ok")
                                          : QStringLiteral("failed")));
                if (!ok) ++failures;
            }
        }
        saveMain(QStringLiteral("06-float-main.png"));
        if (!workspace_->redockCurrentImage()) ++failures;
        workspace_->activateImage(ids[3]);
        saveMain(QStringLiteral("07-redock.png"));
    }

    const QString layoutPath = dir.filePath(QStringLiteral("layout.json"));
    const int savedRightExtent =
        sourceDock_ ? sourceDock_->dockAreaWidget()->width() : 0;
    const int savedBottomExtent =
        logDock_ ? logDock_->dockAreaWidget()->height() : 0;
    QString layoutError;
    if (!workspace_->saveWorkspace(layoutPath, &layoutError)) {
        report.append(QStringLiteral("save-layout-error: ") + layoutError);
        ++failures;
    } else {
        report.append(QStringLiteral("save-layout: ") + layoutPath);
    }

    if (ids.size() >= 2) {
        workspace_->activateImage(ids[1]);
        workspace_->closeCurrentImage();
        pumpEvents();
        report.append(QStringLiteral("after-close-B images=%1")
                          .arg(workspace_->imageCount()));
        saveMain(QStringLiteral("08-closed-b.png"));
    }

    const int rightBeforeCloseAll =
        sourceDock_ ? sourceDock_->dockAreaWidget()->width() : 0;
    workspace_->closeAllImages(true);
    pumpEvents();
    report.append(QStringLiteral("after-close-all images=%1")
                      .arg(workspace_->imageCount()));
    {
        auto *hostArea = imageDocumentDock_
                             ? imageDocumentDock_->dockAreaWidget()
                             : nullptr;
        const bool innerEmpty = imageDockManager_->dockAreaCount() == 0;
        const bool titleBarHidden =
            hostArea && hostArea->titleBar() &&
            !hostArea->titleBar()->isVisible();
        const bool plusVisible = imageDocumentHost_->addButton()->isVisible();
        const int rightAfterCloseAll =
            sourceDock_ ? sourceDock_->dockAreaWidget()->width() : 0;
        report.append(
            QStringLiteral("empty-workspace-close-all: noInnerAreas=%1 "
                           "titleBarHidden=%2 emptyPlus=%3 right=%4->%5")
                .arg(innerEmpty ? 1 : 0)
                .arg(titleBarHidden ? 1 : 0)
                .arg(plusVisible ? 1 : 0)
                .arg(rightBeforeCloseAll)
                .arg(rightAfterCloseAll));
        if (!innerEmpty || !titleBarHidden || !plusVisible ||
            rightAfterCloseAll != rightBeforeCloseAll) {
            ++failures;
        }
    }
    saveMain(QStringLiteral("08b-empty-workspace.png"));

    QString restoreMessage;
    if (!workspace_->restoreWorkspace(layoutPath, &restoreMessage)) {
        report.append(QStringLiteral("restore-layout-error: ") + restoreMessage);
        ++failures;
    } else {
        report.append(QStringLiteral("restore-layout: ") + restoreMessage);
    }
    pumpEvents(200);
    {
        const int restoredRight =
            sourceDock_ ? sourceDock_->dockAreaWidget()->width() : 0;
        const int restoredBottom =
            logDock_ ? logDock_->dockAreaWidget()->height() : 0;
        report.append(
            QStringLiteral("restored-tool-extents: right=%1 bottom=%2 "
                           "(saved %3/%4)")
                .arg(restoredRight)
                .arg(restoredBottom)
                .arg(savedRightExtent)
                .arg(savedBottomExtent));
        if (restoredRight != savedRightExtent ||
            restoredBottom != savedBottomExtent) {
            ++failures;
        }
    }
    saveMain(QStringLiteral("09-restored.png"));

    if (workspace_->imageCount() != 4) {
        report.append(QStringLiteral("restored-image-count=%1 (expected 4)")
                          .arg(workspace_->imageCount()));
        ++failures;
    }
    if (workspace_->activeImageId().isEmpty()) {
        report.append(QStringLiteral("restored-active-image: none"));
        ++failures;
    }
    if (ids.size() >= 2) {
        report.append(QStringLiteral("restored-pin: %1")
                          .arg(workspace_->isImagePinned(ids[1]) ? 1 : 0));
        if (!workspace_->isImagePinned(ids[1])) {
            ++failures;
        }
    }

    // Scrollbar evidence: zoom to 1:1 so both ranges are non-zero.
    if (!workspace_->imageIds().isEmpty()) {
        const QString scrollId = workspace_->imageIds().first();
        workspace_->activateImage(scrollId);
        auto *scrollWindow = workspace_->window(scrollId);
        if (scrollWindow) {
            scrollWindow->canvas()->actualSize();
            pumpEvents(250);
            auto *vbar = scrollWindow->findChild<QScrollBar *>(
                QStringLiteral("ImageVerticalScrollBar"));
            auto *hbar = scrollWindow->findChild<QScrollBar *>(
                QStringLiteral("ImageHorizontalScrollBar"));
            report.append(
                QStringLiteral("scrollbars: vertical=%1 horizontal=%2")
                    .arg(vbar ? vbar->maximum() : -1)
                    .arg(hbar ? hbar->maximum() : -1));
            if (!vbar || !hbar || vbar->maximum() <= 0 ||
                hbar->maximum() <= 0) {
                ++failures;
            }
            saveMain(QStringLiteral("18-scrollbars.png"));
            scrollWindow->canvas()->fitToWindow();
            pumpEvents(120);
        }
    }

    // Capture every ribbon category so the six functional areas are part of
    // the acceptance evidence. Do this before the panel auto-hide/float checks
    // so the screenshots show the restored four-pane workspace.
    if (auto *ribbon = ribbonBar()) {
        const QStringList categoryNames = {
            QStringLiteral("文件"), QStringLiteral("图像"),
            QStringLiteral("工作区"), QStringLiteral("设备"),
            QStringLiteral("设置")};
        for (int index = 0; index < categoryNames.size(); ++index) {
            auto *category = ribbon->categoryByIndex(index);
            if (!category) {
                continue;
            }
            ribbon->showCategory(category);
            saveMain(QStringLiteral("12-ribbon-%1-%2.png")
                         .arg(index + 1)
                         .arg(categoryNames[index]));
        }
        if (auto *first = ribbon->categoryByIndex(0)) {
            ribbon->showCategory(first);
        }
    }
    {
        const QSize normalSize = size();
        resize(1080, 680);
        pumpEvents(160);
        saveMain(QStringLiteral("20-narrow-workspace.png"));
        resize(normalSize);
        pumpEvents(100);
    }

    // Verify structural isolation: the tool docks live in the outer manager and
    // the image docks in the inner document-well manager. The image manager can
    // never target a tool area, so its compass cannot appear there.
    if (!workspace_->imageIds().isEmpty() && sourceDock_) {
        const QString targetId = workspace_->imageIds().first();
        auto *imageDock = workspace_->dockWidget(targetId);
        auto *imageArea = imageDock ? imageDock->dockAreaWidget() : nullptr;
        auto *toolArea = sourceDock_->dockAreaWidget();
        if (imageDock && imageArea && toolArea) {
            const bool imageInInner =
                imageDock->dockContainer() == imageDockManager_;
            const bool toolInOuter =
                sourceDock_->dockContainer() == dockManager_;
            const QPoint toolPos =
                toolArea->mapToGlobal(toolArea->rect().center());
            const bool innerHitsTool =
                imageDockManager_->dockAreaAt(toolPos) != nullptr;
            report.append(
                QStringLiteral("dock-isolation: imageContainer=%1 "
                               "toolContainer=%2 toolAreaInInner=%3")
                    .arg(imageInInner ? QStringLiteral("inner")
                                      : QStringLiteral("other"),
                         toolInOuter ? QStringLiteral("outer")
                                     : QStringLiteral("other"))
                    .arg(innerHitsTool ? 1 : 0));
            if (!imageInInner || !toolInOuter || innerHitsTool) {
                ++failures;
            }

            // Visual compass evidence: the image manager can show its compass
            // over an image pane only. It is never shown over the tool panels.
            if (auto *overlay = imageDocumentHost_->imageDockManager()
                                    ->areaOverlay()) {
                const QPoint centralPos =
                    imageArea->mapToGlobal(imageArea->rect().center());
                overlay->setAllowedAreas(ads::AllDockAreas);
                overlay->showOverlay(imageArea, centralPos);
                QCoreApplication::processEvents();
                const bool compassVisible =
                    !overlay->isHidden() &&
                    overlay->dropAreaUnderCursor(centralPos) !=
                        ads::InvalidDockWidgetArea;
                report.append(QStringLiteral("image-compass: visible=%1")
                                  .arg(compassVisible ? 1 : 0));
                if (!compassVisible) {
                    ++failures;
                }
                saveMain(QStringLiteral("13-image-compass.png"));
                overlay->hideOverlay();
            }

            if (dropPolicy_) {
                dropPolicy_->beginImageDragForTests(imageDock);
                report.append(QStringLiteral("image-drag-guard: active=%1")
                                  .arg(dropPolicy_->isImageDragActive() ? 1 : 0));
                if (!dropPolicy_->isImageDragActive()) {
                    ++failures;
                }
                dropPolicy_->endImageDragSession();
            }
        }
    }

    // Reproduce the two-pane close scenario: closing a split image must not
    // change any outer tool-panel extent (horizontal and vertical variants).
    workspace_->closeAllImages(true);
    pumpEvents(200);
    const auto twoPaneA = workspace_->openSampleImage(0);
    const auto twoPaneB = workspace_->openSampleImage(1);
    if (twoPaneA.ok() && twoPaneB.ok()) {
        workspace_->activateImage(twoPaneA.id);
        if (!workspace_->splitCurrentHorizontally()) {
            ++failures;
        }
        pumpEvents(300);
        const int rightBefore =
            sourceDock_ ? sourceDock_->dockAreaWidget()->width() : 0;
        const int hostBefore = imageDocumentHost_->width();
        workspace_->activateImage(twoPaneA.id);
        workspace_->closeCurrentImage();
        pumpEvents(300);
        const int rightAfter =
            sourceDock_ ? sourceDock_->dockAreaWidget()->width() : 0;
        const int hostAfter = imageDocumentHost_->width();
        report.append(
            QStringLiteral("two-pane-close: right %1->%2 host %3->%4")
                .arg(rightBefore)
                .arg(rightAfter)
                .arg(hostBefore)
                .arg(hostAfter));
        if (rightBefore != rightAfter || hostBefore != hostAfter) {
            ++failures;
        }
        saveMain(QStringLiteral("13-two-pane-close.png"));

        workspace_->closeAllImages(true);
        pumpEvents(150);
        const auto verticalA = workspace_->openSampleImage(2);
        const auto verticalB = workspace_->openSampleImage(3);
        if (verticalA.ok() && verticalB.ok()) {
            workspace_->activateImage(verticalA.id);
            if (!workspace_->splitCurrentVertically()) {
                ++failures;
            }
            pumpEvents(300);
            const int bottomBefore =
                logDock_ ? logDock_->dockAreaWidget()->height() : 0;
            const int hostVerticalBefore = imageDocumentHost_->height();
            workspace_->activateImage(verticalA.id);
            workspace_->closeCurrentImage();
            pumpEvents(300);
            const int bottomAfter =
                logDock_ ? logDock_->dockAreaWidget()->height() : 0;
            const int hostVerticalAfter = imageDocumentHost_->height();
            report.append(
                QStringLiteral("two-pane-close-v: bottom %1->%2 host %3->%4")
                    .arg(bottomBefore)
                    .arg(bottomAfter)
                    .arg(hostVerticalBefore)
                    .arg(hostVerticalAfter));
            if (bottomBefore != bottomAfter ||
                hostVerticalBefore != hostVerticalAfter) {
                ++failures;
            }
            saveMain(QStringLiteral("13-two-pane-close-v.png"));
        } else {
            report.append(
                QStringLiteral("two-pane-close-v: cannot open samples"));
            ++failures;
        }
    } else {
        report.append(QStringLiteral("two-pane-close: cannot open samples"));
        ++failures;
    }

    // General settings dialog evidence.
    if (sourcePanel_) {
        auto *section = sourcePanel_->findChild<QToolButton *>(QStringLiteral("PanelSectionHeader"));
        if (section) {
            const bool wasExpanded = section->isChecked();
            section->setChecked(!wasExpanded);
            pumpEvents(200);
            saveMain(QStringLiteral("14-panel-collapsed.png"));
            section->setChecked(wasExpanded);
            pumpEvents(200);
        }
    }
    {
        SettingsDialog dialog(this);
        dialog.show();
        dialog.raise();
        pumpEvents(180);
        const bool ok =
            dialog.grab().save(dir.filePath(QStringLiteral("14-settings.png")));
        report.append(QStringLiteral("14-settings.png: %1")
                          .arg(ok ? QStringLiteral("ok")
                                  : QStringLiteral("failed")));
        if (!ok) {
            ++failures;
        }
        if (auto *tabs = dialog.findChild<QTabWidget *>(QStringLiteral("SettingsTabs"))) {
            for (int index = 0; index < tabs->count(); ++index) {
                tabs->setCurrentIndex(index);
                pumpEvents(80);
                const QString name = QStringLiteral("14-settings-%1.png").arg(index + 1);
                const bool pageOk = dialog.grab().save(dir.filePath(name));
                report.append(name + (pageOk ? QStringLiteral(": ok")
                                             : QStringLiteral(": failed")));
                if (!pageOk) ++failures;
            }
        }
        dialog.close();
        pumpEvents(100);
    }

    // Save-as dialog evidence (content mode + target path).
    if (!workspace_->imageIds().isEmpty()) {
        auto *win = workspace_->window(workspace_->imageIds().first());
        if (win) {
            ImageSaveDialog dialog(win->suggestedSavePath(),
                                   win->sourcePath(), this);
            dialog.show();
            dialog.raise();
            pumpEvents(180);
            const bool ok = dialog.grab().save(
                dir.filePath(QStringLiteral("19-image-save-dialog.png")));
            report.append(QStringLiteral("19-image-save-dialog.png: %1")
                              .arg(ok ? QStringLiteral("ok")
                                      : QStringLiteral("failed")));
            if (!ok) {
                ++failures;
            }
            dialog.close();
            pumpEvents(100);
        }
    }

    // Verify that the right/bottom ADS tool panels are independently
    // auto-hidable and floatable (the image workspace uses the same ADS APIs).
    if (sourceDock_) {
        sourceDock_->toggleAutoHide(ads::SideBarRight);
        pumpEvents();
        report.append(QStringLiteral("panel-autohide: source isAutoHide=%1")
                          .arg(sourceDock_->isAutoHide()));
        saveMain(QStringLiteral("10-panel-autohide.png"));
        sourceDock_->setAutoHide(false);
        sourceDock_->toggleView(true);
    }
    if (detectorDock_) {
        auto *floating = dockManager_->addDockWidgetFloating(detectorDock_);
        pumpEvents(200);
        report.append(QStringLiteral("panel-float: isFloating=%1")
                          .arg(detectorDock_->isFloating()));
        if (floating) {
            const bool ok = floating->grab().save(
                dir.filePath(QStringLiteral("11-panel-float-window.png")));
            report.append(QStringLiteral("11-panel-float-window.png: %1")
                              .arg(ok ? QStringLiteral("ok")
                                      : QStringLiteral("failed")));
            if (!ok) ++failures;
        }
        saveMain(QStringLiteral("11-panel-float-main.png"));
        if (auto *target = sourceDock_ ? sourceDock_->dockAreaWidget() : nullptr) {
            dockManager_->addDockWidget(ads::CenterDockWidgetArea, detectorDock_,
                                        target);
        }
    }

    QFile reportFile(dir.filePath(QStringLiteral("report.txt")));
    if (reportFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QTextStream out(&reportFile);
        out << "CTStudio UI snapshot\n";
        out << "images=" << workspace_->imageCount() << "\n";
        out << "active=" << workspace_->activeImageId() << "\n";
        out << "layout=" << layoutPath << "\n";
        out << "failures=" << failures << "\n";
        for (const auto &line : report) {
            out << line << "\n";
        }
    }

    setStatusMessage(
        QStringLiteral("UI 快照完成：%1 个文件，失败 %2 项")
            .arg(dir.entryList(QStringList{QStringLiteral("*.png")},
                               QDir::Files)
                     .size())
            .arg(failures),
        failures != 0);
    updateActionStates();
    updateStatus();
    return failures == 0 ? 0 : 1;
}

} // namespace ct
