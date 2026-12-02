#pragma once

#include <QKeySequence>
#include <QObject>
#include "Export.h"
#include <QPointer>
#include <QVector>

class QAction;

namespace workbench {

struct Command {
    QString id;
    QString page;
    QString group;
    QPointer<QAction> action;
    QKeySequence defaultShortcut;
    bool shortcutLocked = false;
};

class WORKBENCH_WIDGETS_API CommandRegistry final : public QObject {
    Q_OBJECT
public:
    explicit CommandRegistry(QObject *parent = nullptr);
    bool registerAction(const QString &id, QAction *action,
                        const QString &page, const QString &group);
    QAction *action(const QString &id) const;
    QVector<Command> commands() const;
    QKeySequence defaultShortcut(const QString &id) const;
    bool setShortcut(const QString &id, const QKeySequence &shortcut);
    bool setShortcutLocked(const QString &id, bool locked);
    bool isShortcutLocked(const QString &id) const;
    bool isShortcutReserved(const QKeySequence &shortcut,
                            const QString &excludeId = QString()) const;
    static bool shortcutsConflict(const QKeySequence &a, const QKeySequence &b);
    void resetAllShortcuts();
    bool execute(const QString &id);
signals:
    void changed();
    void shortcutChanged(const QString &id, const QKeySequence &shortcut);
private:
    QVector<Command> commands_;
};

} // namespace workbench
