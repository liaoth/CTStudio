#pragma once

// SARibbon main window: ribbon categories on top, image docking workspace in
// the centre, read-only device panels on the right, log/alarm/task panels at
// the bottom. All image-window commands are forwarded to
// ImageWorkspaceManager; the ribbon never manipulates docks directly.

#include <SARibbonMainWindow.h>
#include <workbench/CommandRegistry.h>

#include <QList>
#include <QPoint>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <memory>

class QAction;
class QLabel;
class QCloseEvent;
class QComboBox;
class QEvent;
class QMenu;
class QToolBar;
class QToolButton;

namespace ads {
class CDockManager;
class CDockWidget;
} // namespace ads

namespace ct {

class AlarmPanel;
class CommandSearch;
class DeviceStatusPanel;
class DockFocusFrame;
class ImageDocumentHost;
class ImageDropPolicy;
class ImageWorkspaceManager;
class LogPanel;
class MotionStatusPanel;
class StudioDockManager;
class TaskQueuePanel;

class MainWindow final : public SARibbonMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget *parent = nullptr,
                        bool restoreLastLayout = true,
                        bool persistLayout = true);
    ~MainWindow() override;

    void openImagePaths(const QStringList &paths);
    void openDemoImages();
    ImageWorkspaceManager *imageWorkspace() const { return workspace_.get(); }
    CommandSearch *commandSearch() const { return commandSearch_; }

    // Diagnostic acceptance walkthrough used by --ui-snapshot. It opens the
    // four sample images, splits/floats/re-docks/closes them, saves and
    // restores the layout, and writes PNGs plus report.txt into directory.
    int runUiSnapshot(const QString &directory);

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void layoutTitleControls();
    void buildDockWorkspace();
#if defined(Q_OS_WIN)
    bool querySnapLayoutHit(const QPoint &globalLogical, qintptr *hit) const;
#endif
    void applyDefaultPanelSizes();
    void buildActions();
    void buildRibbon();
    void buildStatusBar();
    void connectActions();
    void connectWorkspace();
    void updateActionStates();
    void updateStatus();
    void setStatusMessage(const QString &message, bool error = false);
    void createNewImageWindow();
    void openSettingsDialog();
    void applySettingsFromStore();
    bool confirmCloseImages(int count, const QString &title);
    void closeAllImagesWithConfirmation();
    void closeOtherImagesWithConfirmation(const QString &keepId);
    void populateImageTabContextMenu(QMenu *menu, const QString &id);
    bool confirmExitApplication();
    void applyVs2026RibbonTheme();
    void refreshTheme();
    void refreshPanels();
    void openImagesInteractive();
    void saveLayoutInteractive();
    void restoreLayoutInteractive();
    void resetLayout();
    void showAllPanels();
    void hideAllPanels();
    void autoHidePanelGroup(const QList<ads::CDockWidget *> &docks,
                            bool rightSide);
    void setPanelVisibility(ads::CDockWidget *dock, bool visible);
    QAction *makeAction(const QString &text, const QString &glyph,
                        const QString &tooltip, const QKeySequence &shortcut =
                                                    QKeySequence());
    QAction *panelToggle(ads::CDockWidget *dock, const QString &glyph,
                         const QString &tooltip);
    ads::CDockWidget *createPanelDock(const QString &id, const QString &title,
                                      QWidget *content, int minimumWidth,
                                      int minimumHeight);
    QWidget *createAboutWidget();

    bool restoreLastLayout_ = true;
    bool persistLayout_ = true;
    bool layoutRestored_ = false;
    ads::CDockManager *dockManager_ = nullptr;
    StudioDockManager *studioDockManager_ = nullptr;
    ads::CDockManager *imageDockManager_ = nullptr;
    ImageDocumentHost *imageDocumentHost_ = nullptr;
    ads::CDockWidget *imageDocumentDock_ = nullptr;
    std::unique_ptr<ImageWorkspaceManager> workspace_;
    std::unique_ptr<ImageDropPolicy> dropPolicy_;
    DockFocusFrame *dockFocusFrame_ = nullptr;

    LogPanel *logPanel_ = nullptr;
    DeviceStatusPanel *sourcePanel_ = nullptr;
    DeviceStatusPanel *detectorPanel_ = nullptr;
    MotionStatusPanel *motionPanel_ = nullptr;
    AlarmPanel *alarmPanel_ = nullptr;
    TaskQueuePanel *taskPanel_ = nullptr;

    ads::CDockWidget *sourceDock_ = nullptr;
    ads::CDockWidget *detectorDock_ = nullptr;
    ads::CDockWidget *motionDock_ = nullptr;
    ads::CDockWidget *logDock_ = nullptr;
    ads::CDockWidget *alarmDock_ = nullptr;
    ads::CDockWidget *taskDock_ = nullptr;
    QList<ads::CDockWidget *> panelDocks_;

    QLabel *statusActive_ = nullptr;
    QLabel *statusCount_ = nullptr;
    QLabel *statusMessage_ = nullptr;
    QComboBox *logLevelCombo_ = nullptr;
    CommandSearch *commandSearch_ = nullptr;
    QToolButton *searchButton_ = nullptr;
    QToolBar *titleQuickBar_ = nullptr;
    QLabel *titleContext_ = nullptr;

    QAction *newImageAction_ = nullptr;
    QAction *addImageTabAction_ = nullptr;
    QAction *openAction_ = nullptr;
    QAction *openDemoAction_ = nullptr;
    QAction *closeImageAction_ = nullptr;
    QAction *closeOthersAction_ = nullptr;
    QAction *closeAllAction_ = nullptr;
    QAction *saveLayoutAction_ = nullptr;
    QAction *restoreLayoutAction_ = nullptr;
    QAction *resetLayoutAction_ = nullptr;
    QAction *settingsAction_ = nullptr;
    QAction *quitAction_ = nullptr;
    QAction *sampleActions_[4] = {};
    QAction *refreshAction_ = nullptr;
    QAction *splitHorizontalAction_ = nullptr;
    QAction *splitVerticalAction_ = nullptr;
    QAction *floatImageAction_ = nullptr;
    QAction *redockImageAction_ = nullptr;
    QAction *mergeImageAction_ = nullptr;
    QAction *fitImageAction_ = nullptr;
    QAction *actualSizeAction_ = nullptr;
    QAction *focusImageAction_ = nullptr;
    QString outerDockBaseStyle_;
    QString imageDockBaseStyle_;
    QAction *showAllPanelsAction_ = nullptr;
    QAction *hideAllPanelsAction_ = nullptr;
    QAction *autoHideRightAction_ = nullptr;
    QAction *autoHideBottomAction_ = nullptr;

    QAction *sourceToggle_ = nullptr;
    QAction *detectorToggle_ = nullptr;
    QAction *motionToggle_ = nullptr;
    QAction *logToggle_ = nullptr;
    QAction *alarmToggle_ = nullptr;
    QAction *taskToggle_ = nullptr;
    workbench::CommandRegistry commandRegistry_;
};

} // namespace ct
