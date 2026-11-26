#pragma once

#include <QLineEdit>
#include "Export.h"
#include <QPointer>
#include <QVector>

class QAction;
class QCompleter;
class QStandardItemModel;

namespace workbench {

class WORKBENCH_WIDGETS_API CommandSearch : public QLineEdit {
    Q_OBJECT
public:
    explicit CommandSearch(QWidget *parent = nullptr);
    void addCommand(QAction *action, const QString &page);
    void openSearch();
    void setQuery(const QString &query);
    bool executeResult(int row);
    QStringList matches(const QString &query) const;

private:
    struct Entry { QPointer<QAction> action; QString page; };
    void refreshResults(const QString &query);
    QVector<Entry> entries_;
    QStandardItemModel *model_ = nullptr;
    QCompleter *completer_ = nullptr;
};

} // namespace workbench
