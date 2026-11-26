#pragma once

#include "WorkbenchContext.h"
#include "Export.h"

#include <QObject>

#include <memory>

class QWidget;
namespace ads { class CDockAreaWidget; class CDockWidget; }

namespace workbench {

class WORKBENCH_WIDGETS_API WorkbenchShell final : public QObject, public WorkbenchContext {
    Q_OBJECT
public:
    explicit WorkbenchShell(ApplicationInfo info, QObject *parent = nullptr);
    ~WorkbenchShell() override;

    QWidget *window() const;
    bool registerModule(IWorkbenchModule &module);
    bool saveLayout(QString *error = nullptr) const;
    bool restoreLayout(QString *error = nullptr);
    QString layoutFilePath() const;
    void showSettings();
    bool closeDocument(const QString &instanceId);
    bool splitDocument(const QString &instanceId, Qt::Orientation orientation);
    bool floatDocument(const QString &instanceId);
    bool dockDocument(const QString &instanceId);
    bool activateDocument(const QString &instanceId);
    bool setDocumentPinned(const QString &instanceId, bool pinned);
    bool isDocumentPinned(const QString &instanceId) const;
    QStringList pinnedDocumentIds() const;
    QStringList documentIds() const;

    const ApplicationInfo &application() const override;
    SettingsStore &settings() override;
    CommandRegistry &commands() override;
    Appearance &appearance() override;
    IconProvider &icons() override;
    NotificationService &notifications() override;
    bool addCommand(const QString &id, QAction *action,
                    const QString &page, const QString &group) override;
    bool addPanel(const QString &id, const QString &title,
                  QWidget *content, DockLocation location) override;
    bool addDocumentType(DocumentType type) override;
    bool addSettingsPage(const QString &id, const QString &title,
                         SettingsPageFactory factory) override;
    bool openDocument(const QString &typeId, const QString &instanceId,
                      const QString &title, const QJsonObject &state = {}) override;

private:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void decorateDocumentTab(ads::CDockWidget *dock);
    void syncPinnedOrderFromTabs(ads::CDockAreaWidget *area);
    void reorderPinnedTabs(ads::CDockAreaWidget *area);
    void schedulePinnedReorder();
    struct Impl;
    std::unique_ptr<Impl> d_;
};

} // namespace workbench
