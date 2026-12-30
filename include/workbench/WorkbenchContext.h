#pragma once

#include "ApplicationInfo.h"

#include <QJsonObject>
#include <QIcon>
#include <QString>

#include <functional>

class QAction;
class QObject;
class QMenu;
class QWidget;

namespace workbench {

class CommandRegistry;
class SettingsStore;
class Appearance;
class IconProvider;
class NotificationService;
enum class DockLocation { Left, Right, Top, Bottom };
enum class CommandSize { Small, Large, MenuOnly };
struct CommandPlacement {
    QString page;
    QString group;
    CommandSize size = CommandSize::Small;
    QString menu;
    QString pageId;
};
struct PanelPlacement {
    DockLocation location = DockLocation::Right;
    QString tabGroup;
    int initialWidth = 0;
    int initialHeight = 0;
    bool floatingByDefault = false;
    bool visibleByDefault = true;
};
struct ChromeIcons {
    QIcon application;
    QIcon search;
    QIcon addDocument;
    QIcon pinRegular;
    QIcon pinFilled;
    QIcon ribbonCollapse;
    QIcon ribbonExpand;
};
using SettingsPageFactory = std::function<QWidget *(QWidget *)>;
enum class DocumentEvent { Opened, Closed, Activated };
using DocumentEventHandler = std::function<void(DocumentEvent, const QString &)>;

struct DocumentType {
    QString typeId;
    std::function<QWidget *(const QJsonObject &, QWidget *)> create;
    std::function<QJsonObject(QWidget *)> save;
    std::function<void(QWidget *, QMenu *)> populateContextMenu;
    // Optional predicate returning false for transient documents that should be
    // skipped during layout persistence (defaults to persisting every document).
    std::function<bool(QWidget *)> canPersist;
};

class WorkbenchContext {
public:
    virtual ~WorkbenchContext() = default;
    virtual const ApplicationInfo &application() const = 0;
    virtual SettingsStore &settings() = 0;
    virtual CommandRegistry &commands() = 0;
    virtual Appearance &appearance() = 0;
    virtual IconProvider &icons() = 0;
    virtual NotificationService &notifications() = 0;
    virtual bool addCommand(const QString &id, QAction *action,
                            const QString &page, const QString &group) = 0;
    virtual bool addCommand(const QString &id, QAction *action,
                            const CommandPlacement &placement) = 0;
    virtual bool addPanel(const QString &id, const QString &title,
                          QWidget *content, DockLocation location) = 0;
    virtual bool addPanel(const QString &id, const QString &title,
                          QWidget *content, const PanelPlacement &placement) = 0;
    virtual bool addTitleAction(QAction *action) = 0;
    virtual void setStatusField(const QString &id, const QString &text) = 0;
    virtual void showStatus(const QString &message, int timeoutMs = 5000) = 0;
    virtual void observeDocuments(QObject *lifetime,
                                  DocumentEventHandler handler) = 0;
    virtual bool addDocumentType(DocumentType type) = 0;
    virtual bool addSettingsPage(const QString &id, const QString &title,
                                 SettingsPageFactory factory) = 0;
    virtual bool openDocument(const QString &typeId, const QString &instanceId,
                              const QString &title, const QJsonObject &state = {}) = 0;
};

class IWorkbenchModule {
public:
    virtual ~IWorkbenchModule() = default;
    virtual QString moduleId() const = 0;
    virtual void registerWith(WorkbenchContext &context) = 0;
};

} // namespace workbench
