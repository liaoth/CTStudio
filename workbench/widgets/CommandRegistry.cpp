#include <workbench/CommandRegistry.h>

#include <QAction>

namespace workbench {

CommandRegistry::CommandRegistry(QObject *parent) : QObject(parent) {}

bool CommandRegistry::registerAction(const QString &id, QAction *action,
                                     const QString &page, const QString &group) {
    if (id.trimmed().isEmpty() || !action) return false;
    for (const auto &existing : commands_)
        if (existing.id == id) return false;
    commands_.append({id, page, group, action, action->shortcut()});
    connect(action, &QObject::destroyed, this, [this]() { emit changed(); });
    emit changed();
    return true;
}

QKeySequence CommandRegistry::defaultShortcut(const QString &id) const {
    for (const auto &command : commands_)
        if (command.id == id) return command.defaultShortcut;
    return {};
}

bool CommandRegistry::setShortcut(const QString &id, const QKeySequence &shortcut) {
    for (auto &command : commands_) {
        if (command.id == id && command.action) {
            if (command.action->shortcut() != shortcut) {
                command.action->setShortcut(shortcut);
                emit shortcutChanged(id, shortcut);
                emit changed();
            }
            return true;
        }
    }
    return false;
}

void CommandRegistry::resetAllShortcuts() {
    for (auto &command : commands_) {
        if (command.action && command.action->shortcut() != command.defaultShortcut) {
            command.action->setShortcut(command.defaultShortcut);
            emit shortcutChanged(command.id, command.defaultShortcut);
        }
    }
    emit changed();
}

QAction *CommandRegistry::action(const QString &id) const {
    for (const auto &command : commands_)
        if (command.id == id) return command.action;
    return nullptr;
}

QVector<Command> CommandRegistry::commands() const {
    QVector<Command> live;
    for (const auto &command : commands_)
        if (command.action) live.append(command);
    return live;
}

bool CommandRegistry::execute(const QString &id) {
    auto *target = action(id);
    if (!target || !target->isEnabled() || !target->isVisible()) return false;
    target->trigger();
    return true;
}

} // namespace workbench
