#include <workbench/CommandRegistry.h>

#include <QAction>

namespace workbench {

CommandRegistry::CommandRegistry(QObject *parent) : QObject(parent) {}

bool CommandRegistry::registerAction(const QString &id, QAction *action,
                                     const QString &page, const QString &group) {
    if (id.trimmed().isEmpty() || !action) return false;
    for (const auto &existing : commands_)
        if (existing.id == id) return false;
    commands_.append({id, page, group, action});
    connect(action, &QObject::destroyed, this, [this]() { emit changed(); });
    emit changed();
    return true;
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
