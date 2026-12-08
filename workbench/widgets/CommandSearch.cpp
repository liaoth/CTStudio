#include <workbench/CommandSearch.h>

#include <QAction>
#include <QAbstractItemView>
#include <QCompleter>
#include <QCoreApplication>
#include <QKeySequence>
#include <QStandardItemModel>

namespace workbench {

CommandSearch::CommandSearch(QWidget *parent) : QLineEdit(parent) {
    setObjectName(QStringLiteral("CommandSearch"));
    setPlaceholderText(QCoreApplication::translate("workbench::WorkbenchShell", "Search commands (Ctrl+K)"));
    setClearButtonEnabled(true);
    setAccessibleName(QCoreApplication::translate("workbench::WorkbenchShell", "Search commands"));
    model_ = new QStandardItemModel(this);
    completer_ = new QCompleter(model_, this);
    completer_->setCompletionMode(QCompleter::UnfilteredPopupCompletion);
    completer_->setCaseSensitivity(Qt::CaseInsensitive);
    setCompleter(completer_);
    connect(this, &QLineEdit::textEdited, this, &CommandSearch::refreshResults);
    connect(this, &QLineEdit::returnPressed, this, [this]() {
        if (model_->rowCount() <= 0) return;
        int row = 0;
        if (auto *popup = completer_->popup(); popup && popup->isVisible()) {
            const auto cur = popup->currentIndex();
            if (cur.isValid() && cur.row() >= 0 && cur.row() < model_->rowCount()) {
                row = cur.row();
            }
        }
        for (int i = 0; i < model_->rowCount(); ++i) {
            const int candidate = (row + i) % model_->rowCount();
            if (executeResult(candidate)) return;
        }
    });
    connect(completer_, QOverload<const QModelIndex &>::of(&QCompleter::activated),
            this, [this](const QModelIndex &index) {
        executeResult(index.row());
    });
}

void CommandSearch::setQuery(const QString &query) {
    setText(query);
    refreshResults(query);
}

bool CommandSearch::executeResult(int row) {
    if (row < 0 || row >= model_->rowCount()) return false;
    const int entryIndex = model_->item(row)->data(Qt::UserRole).toInt();
    auto *action = entryIndex >= 0 && entryIndex < entries_.size()
                       ? entries_.at(entryIndex).action.data() : nullptr;
    if (!action || !action->isEnabled()) return false;
    completer_->popup()->hide();
    clear();
    action->trigger();
    return true;
}

void CommandSearch::addCommand(QAction *action, const QString &page) {
    if (!action) return;
    for (const auto &entry : entries_) if (entry.action == action) return;
    entries_.append({action, page});
}

QStringList CommandSearch::matches(const QString &query) const {
    QStringList result;
    const QString needle = query.trimmed();
    for (const auto &entry : entries_) {
        if (!entry.action || !entry.action->isVisible()) continue;
        const QString label = entry.action->text().remove(QLatin1Char('&'));
        if (!needle.isEmpty() &&
            !label.contains(needle, Qt::CaseInsensitive) &&
            !entry.page.contains(needle, Qt::CaseInsensitive) &&
            !entry.action->toolTip().contains(needle, Qt::CaseInsensitive) &&
            !entry.action->shortcut().toString(QKeySequence::NativeText)
                 .contains(needle, Qt::CaseInsensitive)) continue;
        result.append(label);
    }
    return result;
}

void CommandSearch::openSearch() {
    show();
    setFocus(Qt::ShortcutFocusReason);
    selectAll();
    refreshResults(text());
}

void CommandSearch::refreshResults(const QString &query) {
    model_->clear();
    const QString needle = query.trimmed();
    if (needle.isEmpty()) {
        if (completer_ && completer_->popup()) {
            completer_->popup()->hide();
        }
        return;
    }
    for (int index = 0; index < entries_.size(); ++index) {
        const auto &entry = entries_.at(index);
        if (!entry.action || !entry.action->isVisible()) continue;
        const QString label = entry.action->text().remove(QLatin1Char('&'));
        const QString shortcut = entry.action->shortcut().toString(QKeySequence::NativeText);
        if (!label.contains(needle, Qt::CaseInsensitive) &&
            !entry.page.contains(needle, Qt::CaseInsensitive) &&
            !entry.action->toolTip().contains(needle, Qt::CaseInsensitive) &&
            !shortcut.contains(needle, Qt::CaseInsensitive)) continue;
        QString display = label + QStringLiteral("  ·  ") + entry.page;
        if (!shortcut.isEmpty()) display += QStringLiteral("    ") + shortcut;
        auto *item = new QStandardItem(entry.action->icon(), display);
        item->setData(index, Qt::UserRole);
        item->setEnabled(entry.action->isEnabled());
        model_->appendRow(item);
        if (model_->rowCount() == 12) break;
    }
    if (model_->rowCount()) completer_->complete();
    else completer_->popup()->hide();
}

} // namespace workbench
