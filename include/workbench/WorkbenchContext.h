#pragma once

#include "ApplicationInfo.h"

#include <QJsonObject>
#include <QString>

#include <functional>

class QAction;
class QWidget;

namespace workbench {

class CommandRegistry;
class SettingsStore;
class Appearance;
class IconProvider;
class NotificationService;
enum class DockLocation { Left, Right, Top, Bottom };
using SettingsPageFactory = std::function<QWidget *(QWidget *)>;

struct DocumentType {
    QString typeId;
    std::function<QWidget *(const QJsonObject &, QWidget *)> create;
    std::function<QJsonObject(QWidget *)> save;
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
    virtual bool addPanel(const QString &id, const QString &title,
                          QWidget *content, DockLocation location) = 0;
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
