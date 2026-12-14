#pragma once

#include <QWidget>

#include <functional>

class QCheckBox;
class QComboBox;
class QAbstractItemModel;
class QLineEdit;
class QModelIndex;
class QToolButton;
class QTreeView;

namespace ct {
class DirectoryModel;

// Dockable system file browser panel (supports Auto-Hide).
// Lists all drives, directories, and files on the system; clicking any
// supported image / CT file opens it directly into the image workspace.
class FileExplorerPanel final : public QWidget {
    Q_OBJECT
public:
    explicit FileExplorerPanel(QWidget *parent = nullptr);

    void setRootDirectory(const QString &path);
    QString currentRootDirectory() const;
    QTreeView *treeView() const { return tree_; }
    QAbstractItemModel *fileModel() const;
    std::function<void(const QStringList &)> onBatchRequested;

    std::function<void(const QString &)> onOpenImageRequested;
    std::function<void(const QString &)> onOpenAsRawRequested;

private:
    void populateQuickRoots();
    void applyFilterMode();
    void handleItemActivation(const QModelIndex &index, bool fromSingleClick);
    void showContextMenu(const QPoint &pos);

    QComboBox *quickRootCombo_ = nullptr;
    QLineEdit *pathEdit_ = nullptr;
    QToolButton *upBtn_ = nullptr;
    QToolButton *refreshBtn_ = nullptr;
    QToolButton *filterImagesBtn_ = nullptr;
    QCheckBox *singleClickCheck_ = nullptr;
    DirectoryModel *model_ = nullptr;
    QTreeView *tree_ = nullptr;
    bool imagesOnly_ = false;
};

} // namespace ct
