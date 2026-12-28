#pragma once

#include "WorkbenchContext.h"
#include "Export.h"

#include <QObject>
#include <QSize>
#include <QStringList>

#include <functional>
#include <memory>

class QCoreApplication;
class QWidget;
namespace ads { class CDockAreaWidget; class CDockWidget; class CFloatingDockContainer; }

namespace workbench {

enum class DocumentCloseReason {
    SingleDocument,
    BatchDocuments,
    FloatingWindow,
    ReplaceLayout,
    ResetLayout,
    ApplicationExit
};

struct DocumentCloseRequest {
    QStringList documentIds;
    DocumentCloseReason reason = DocumentCloseReason::SingleDocument;
};

using DocumentCloseGuard = std::function<void(
    const DocumentCloseRequest &request,
    std::function<void(bool proceed)> finish)>;

class WORKBENCH_WIDGETS_API WorkbenchShell final : public QObject, public WorkbenchContext {
    Q_OBJECT
public:
    static void prepareHighDpi();
    explicit WorkbenchShell(ApplicationInfo info, QObject *parent = nullptr);
    ~WorkbenchShell() override;

    QWidget *window() const;
    bool registerModule(IWorkbenchModule &module);
    bool saveLayout(QString *error = nullptr) const;
    void restoreLayout(std::function<void(bool ok, const QString &error)> done = {});
    QString layoutFilePath() const;
    void showSettings();
    void setDocumentCloseGuard(DocumentCloseGuard guard);
    void requestClosePrecheck(const QStringList &instanceIds,
                              DocumentCloseReason reason,
                              std::function<void(bool proceed)> done);
    void closeDocument(const QString &instanceId,
                       std::function<void(bool closed)> done = {});
    void closeDocuments(const QStringList &instanceIds,
                        DocumentCloseReason reason = DocumentCloseReason::BatchDocuments,
                        std::function<void(bool closed)> done = {});
    bool splitDocument(const QString &instanceId, Qt::Orientation orientation);
    bool splitDocumentRelative(const QString &instanceId,
                               const QString &targetId,
                               Qt::Orientation orientation);
    bool floatDocument(const QString &instanceId);
    bool dockDocument(const QString &instanceId);
    bool activateDocument(const QString &instanceId);
    bool setDocumentPinned(const QString &instanceId, bool pinned);
    bool isDocumentPinned(const QString &instanceId) const;
    QStringList pinnedDocumentIds() const;
    QStringList documentIds() const;
    QWidget *documentWidget(const QString &instanceId) const;
    QString activeDocumentId() const;
    int documentAreaCount() const;
    QSize documentPaneSize(const QString &instanceId) const;
    bool setDocumentTitle(const QString &instanceId, const QString &title);
    bool toggleDocumentFocus();
    bool isDocumentFocused() const;
    void setDocumentHostAddAction(QAction *action);
    void setEmptyWorkspaceWidget(QWidget *widget);
    QWidget *emptyWorkspaceWidget() const;
    void setCloseHandler(std::function<bool()> handler);
    void setFileDropHandler(std::function<void(const QStringList &)> handler);
    bool setPanelVisible(const QString &id, bool visible);
    bool showPanel(const QString &id, bool raiseAndActivate = true);
    bool setPanelTitle(const QString &id, const QString &title);
    bool isPanelVisible(const QString &id) const;
    void resetToDefaultLayout(std::function<void(bool ok)> done = {});
    void captureDefaultLayout();
    void applyInitialPanelSizes();
    QStringList pageTitles() const;
    QStringList pageIds() const;
    void orderGroups(const QString &pageId, const QStringList &titles);
    bool movePage(const QString &pageId, int index);
    bool setGroupOption(const QString &page, const QString &group, QAction *action);
    bool setCurrentPage(const QString &title);
    bool setCurrentPageById(const QString &pageId);
    void setRibbonCollapsed(bool collapsed);
    bool isRibbonCollapsed() const;
    void setFrameworkSettingsCommandVisible(bool visible);
    void setHostManagesAppTheme(bool managed);
    void setDockStyleSheet(const QString &styleSheet);
    void setRibbonStyleSheet(const QString &styleSheet);
    void setTopBannerWidget(QWidget *banner);
    QWidget *topBannerWidget() const;
    void setTitleBarRightWidget(QWidget *widget);
    QWidget *titleBarRightWidget() const;
    void installPrewarmWidget(QWidget *widget);
    void setInterfaceScale(int percent);
    void setChromeIcons(const ChromeIcons &icons);
    void showStatusMessage(const QString &message, bool error = false,
                           int timeoutMs = 5000);
    void addStatusPill(const QString &id, bool permanent = true, bool withDot = false);
    void setStatusPillClickHandler(const QString &id, std::function<void()> onClick);
    void setStatusFieldRich(const QString &id, const QString &text,
                            const QString &tooltip = QString(),
                            const QString &statusState = QString());
    void setStatusFieldVisible(const QString &id, bool visible);

    // Unified task progress bar in the shell status bar (supports cancellation)
    using TaskCancelCallback = std::function<void()>;
    quint64 beginTask(const QString &title, int initialPercent = -1,
                      TaskCancelCallback onCancel = {});
    void updateTask(quint64 taskId, int percent,
                    const QString &detail = QString());
    void finishTask(quint64 taskId);
    bool cancelTask(quint64 taskId);
    int activeTaskCount() const;

    const ApplicationInfo &application() const override;
    SettingsStore &settings() override;
    CommandRegistry &commands() override;
    Appearance &appearance() override;
    IconProvider &icons() override;
    NotificationService &notifications() override;
    bool addCommand(const QString &id, QAction *action,
                    const QString &page, const QString &group) override;
    bool addCommand(const QString &id, QAction *action,
                    const CommandPlacement &placement) override;
    bool addPanel(const QString &id, const QString &title,
                  QWidget *content, DockLocation location) override;
    bool addPanel(const QString &id, const QString &title,
                  QWidget *content, const PanelPlacement &placement) override;
    bool addTitleAction(QAction *action) override;
    void setStatusField(const QString &id, const QString &text) override;
    void showStatus(const QString &message, int timeoutMs = 5000) override;
    void observeDocuments(QObject *lifetime,
                          DocumentEventHandler handler) override;
    bool addDocumentType(DocumentType type) override;
    bool addSettingsPage(const QString &id, const QString &title,
                         SettingsPageFactory factory) override;
    bool openDocument(const QString &typeId, const QString &instanceId,
                      const QString &title, const QJsonObject &state = {}) override;

signals:
    void documentOpened(const QString &instanceId);
    void documentClosed(const QString &instanceId);
    void activeDocumentChanged(const QString &instanceId);
    void ribbonCollapsedChanged(bool collapsed);

private:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void layoutTitleSearch();
    void setupRibbonCollapse();
    void syncRibbonCollapseUi();
    void attachDocument(const QString &typeId, const QString &instanceId,
                        const QString &title, QWidget *content);
    void decorateDocumentTab(ads::CDockWidget *dock);
    void setActiveDocumentDock(ads::CDockWidget *dock);
    void syncPinnedOrderFromTabs(ads::CDockAreaWidget *area);
    void reorderPinnedTabs(ads::CDockAreaWidget *area);
    void schedulePinnedReorder();
    void forceCloseDocumentNow(const QString &instanceId);
    void refreshProgressUi();
    void toggleProgressPopup();
    void attachActionToShellWindows(QAction *action);
    void attachAllCommandsToFloatingWindow(ads::CFloatingDockContainer *floating);
    struct Impl;
    std::unique_ptr<Impl> d_;
};

WORKBENCH_WIDGETS_API bool installWorkbenchTranslator(QCoreApplication &app,
                                                    const QString &locale);

} // namespace workbench
