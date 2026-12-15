#include "ui/components/UiPrimitives.h"
#include "ui/components/FileExplorerPanel.h"

#include "AppSettings.h"
#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"
#include "io/CtImageCodec.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include "DirectoryModel.h"
#include <QLabel>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLineEdit>
#include <QMenu>
#include <QSignalBlocker>
#include <QStandardPaths>
#ifdef _WIN32
#include <qt_windows.h>
#endif
#include <QToolButton>
#include <QTreeView>
#include <QResizeEvent>
#include <QUrl>
#include <QVBoxLayout>

namespace ct {

FileExplorerPanel::FileExplorerPanel(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("FileExplorerPanel"));

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);
    const auto updateInsets = [root] {
        const auto m = theme::metrics();
        root->setContentsMargins(m.panelPadding, m.formGap, m.panelPadding, m.formGap);
    };
    updateInsets();
    connect(&theme::Events::instance(), &theme::Events::changed, root, updateInsets);

    // Row 1: Quick root selector (Computer / Drives / Desktop / Last folder) + Up + Refresh
    auto *navRow = new QHBoxLayout;
    navRow->setContentsMargins(0, 0, 0, 0);
    navRow->setSpacing(4);

    quickRootCombo_ = new QComboBox(this);
    quickRootCombo_->setObjectName(QStringLiteral("FileExplorerQuickRoot"));
    quickRootCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    quickRootCombo_->setMinimumContentsLength(6);
    quickRootCombo_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);

    upBtn_ = new QToolButton(this);
    upBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Parent Directory"));
    upBtn_->setAutoRaise(true);
    IconManager::instance().bind(upBtn_, QStringLiteral("arrow_up"), 16);

    refreshBtn_ = new QToolButton(this);
    refreshBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Refresh File List"));
    refreshBtn_->setAutoRaise(true);
    IconManager::instance().bind(refreshBtn_, QStringLiteral("arrow_sync"), 16);

    filterImagesBtn_ = new QToolButton(this);
    filterImagesBtn_->setCheckable(true);
    filterImagesBtn_->setChecked(false);
    filterImagesBtn_->setToolTip(QCoreApplication::translate("CtStudio", "Show supported CT and image files only (all system files by default)"));
    filterImagesBtn_->setAutoRaise(true);
    IconManager::instance().bind(filterImagesBtn_, QStringLiteral("filter"), 16);

    navRow->addWidget(quickRootCombo_, 1);
    navRow->addWidget(upBtn_);
    navRow->addWidget(refreshBtn_);
    navRow->addWidget(filterImagesBtn_);
    root->addLayout(navRow);
    const auto updateMinimum = [this]() {
        const auto m = theme::metrics();
        setMinimumWidth(qMax(190, 3 * m.imageButtonSize + 2 * m.panelPadding + 96));
    };
    updateMinimum();
    connect(&theme::Events::instance(), &theme::Events::changed, this, updateMinimum);

    // Row 2: Editable path bar
    pathEdit_ = new QLineEdit(this);
    pathEdit_->setObjectName(QStringLiteral("FileExplorerPathEdit"));
    pathEdit_->setPlaceholderText(QCoreApplication::translate("CtStudio", "Enter directory path and press Enter"));
    pathEdit_->setToolTip(QCoreApplication::translate("CtStudio", "Enter directory path and press Enter; leave blank to show all drives."));
    root->addWidget(pathEdit_);

    // Row 3: System file tree (shows all drives, folders, and files)
    model_ = new DirectoryModel(this);
    auto *cancel = new QToolButton(this);
    cancel->setText(QCoreApplication::translate("CtStudio","Cancel"));
    auto *state = new QLabel(this);
    navRow->addWidget(cancel);
    root->addWidget(state);
    connect(cancel, &QToolButton::clicked, model_, &DirectoryModel::stop);
    model_->status = [cancel, state](bool busy, bool failed) {
        cancel->setVisible(busy);
        state->setVisible(busy || failed);
        state->setText(failed ? QCoreApplication::translate("CtStudio","Cannot read directory") : QCoreApplication::translate("CtStudio","Loading…"));
    };

    // When both activity and acquisition docks are open, preserve the
    // footer and use the last available row for files instead of a header.
    class FileTree final : public QTreeView {
    public:
        using QTreeView::QTreeView;
    protected:
        void resizeEvent(QResizeEvent *event) override {
            QTreeView::resizeEvent(event);
            const int row = fontMetrics().height() + 2 * frameWidth();
            const bool compact = height() < header()->sizeHint().height() + row;
            if (isHeaderHidden() != compact) setHeaderHidden(compact);
        }
    };
    tree_ = new FileTree(this);
    tree_->setObjectName(QStringLiteral("FileExplorerTree"));
    tree_->setModel(model_);
    tree_->setAnimated(false);
    tree_->setIndentation(16);
    tree_->setSortingEnabled(true);
    tree_->sortByColumn(0, Qt::AscendingOrder);
    tree_->setUniformRowHeights(true);
    tree_->setContextMenuPolicy(Qt::CustomContextMenu);
    tree_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    tree_->setAlternatingRowColors(false);
    tree_->setEditTriggers(QAbstractItemView::NoEditTriggers);

    // Keep Name & Size columns crisp; hide verbose Type/Date columns for compact sidebar
    tree_->header()->setStretchLastSection(false);
    tree_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    tree_->header()->setSectionResizeMode(1, QHeaderView::Interactive);
    tree_->setColumnWidth(1, 88);
    tree_->setExpandsOnDoubleClick(false);
    connect(tree_, &QTreeView::expanded, model_, &DirectoryModel::load);
    tree_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Ignored);
    tree_->setMinimumHeight(tree_->fontMetrics().height());
    root->addWidget(tree_, 1);

    // Row 4: Click behavior toggle
    auto *footRow = new QHBoxLayout;
    footRow->setContentsMargins(2, 0, 2, 0);
    footRow->setSpacing(6);
    singleClickCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Single-click to open image"), this);
    singleClickCheck_->setChecked(AppSettings::instance().fileExplorerSingleClickOpen());
    footRow->addWidget(singleClickCheck_);
    footRow->addStretch(1);
    root->addLayout(footRow);

    populateQuickRoots();

    // Default root: empty string displays "This PC" (all drives & system files on Windows!)
    model_->open({}, false);
    connect(quickRootCombo_, &QComboBox::currentIndexChanged, this, [this](int idx) {
        if (idx < 0) return;
        setRootDirectory(quickRootCombo_->itemData(idx).toString());
    });
    connect(pathEdit_, &QLineEdit::returnPressed, this, [this]() {
        setRootDirectory(pathEdit_->text().trimmed());
    });
    connect(upBtn_, &QToolButton::clicked, this, [this]() {
        const QString cur = currentRootDirectory();
        if (cur.isEmpty()) return;
        const auto parent = QDir::cleanPath(cur + "/..");
        setRootDirectory(parent == cur ? QString{} : parent);
    });
    connect(refreshBtn_, &QToolButton::clicked, this, [this]() {
        populateQuickRoots();
        applyFilterMode();
    });
    connect(filterImagesBtn_, &QToolButton::toggled, this, [this](bool on) {
        imagesOnly_ = on;
        applyFilterMode();
    });
    connect(singleClickCheck_, &QCheckBox::toggled, this, [](bool on) {
        AppSettings::instance().setFileExplorerSingleClickOpen(on);
        AppSettings::instance().save();
    });

    connect(tree_, &QTreeView::clicked, this, [this](const QModelIndex &idx) {
        handleItemActivation(idx, true);
    });
    connect(tree_, &QTreeView::doubleClicked, this, [this](const QModelIndex &idx) {
        handleItemActivation(idx, false);
    });
    connect(tree_, &QTreeView::customContextMenuRequested, this,
            &FileExplorerPanel::showContextMenu);
}

void FileExplorerPanel::populateQuickRoots() {
    const QSignalBlocker block(quickRootCombo_);
    const QString previous = quickRootCombo_->currentData().toString();
    quickRootCombo_->clear();
    quickRootCombo_->addItem(QCoreApplication::translate("CtStudio", "All Drives"), QString());

    const QString lastDir = AppSettings::instance().lastImageDirectory();
    if (!lastDir.isEmpty()) {
        quickRootCombo_->addItem(QCoreApplication::translate("CtStudio", "Recent Image Folder"), lastDir);
    }
    const QString desktop = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
    if (!desktop.isEmpty()) quickRootCombo_->addItem(QCoreApplication::translate("CtStudio", "Desktop"), desktop);
    const QString docs = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (!docs.isEmpty()) quickRootCombo_->addItem(QCoreApplication::translate("CtStudio", "Documents"), docs);
    const QString pics = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (!pics.isEmpty()) quickRootCombo_->addItem(QCoreApplication::translate("CtStudio", "Pictures"), pics);

#ifdef _WIN32
    const auto mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i)))
            continue;
        const QString p = QString(QChar('A' + i)) + ":/";
#else
    for (const QFileInfo &drive : QDir::drives()) {
        const QString p = drive.absoluteFilePath();
#endif
        quickRootCombo_->addItem(QCoreApplication::translate("CtStudio", "Drive %1").arg(QDir::toNativeSeparators(p)), p);
    }

    const int prevIdx = quickRootCombo_->findData(previous);
    quickRootCombo_->setCurrentIndex(prevIdx >= 0 ? prevIdx : 0);
}

QAbstractItemModel *FileExplorerPanel::fileModel() const {
    return model_;
}
void FileExplorerPanel::setRootDirectory(const QString &path) {
    const auto dir = path.isEmpty() ? QString() : QDir::cleanPath(QDir(path).absolutePath());
    pathEdit_->setText(QDir::toNativeSeparators(dir));
    model_->open(dir, imagesOnly_);
}
QString FileExplorerPanel::currentRootDirectory() const {
    return model_->path();
}
void FileExplorerPanel::applyFilterMode() {
    model_->open(model_->path(), imagesOnly_);
}

void FileExplorerPanel::handleItemActivation(const QModelIndex &index, bool fromSingleClick) {
    if (!index.isValid()) return;
    const QString filePath = model_->path(index);
    if (filePath.isEmpty()) return;
    if (QApplication::keyboardModifiers() & (Qt::ControlModifier | Qt::ShiftModifier))
        return;
    if (model_->directory(index)) {
        if (fromSingleClick) {
            tree_->setExpanded(index.siblingAtColumn(0), !tree_->isExpanded(index.siblingAtColumn(0)));
        } else {
            setRootDirectory(filePath);
        }
        return;
    }
    const bool singleMode = singleClickCheck_ && singleClickCheck_->isChecked();
    if (fromSingleClick && !singleMode) {
        return;
    }
    if (!fromSingleClick && singleMode) {
        // Already opened on the first click of a double-click!
        return;
    }
    if (io::isSupportedImagePath(filePath) || io::isRawBinaryPath(filePath) ||
        io::isCustomRawCandidatePath(filePath)) {
        if (onOpenImageRequested) onOpenImageRequested(filePath);
    }
}

void FileExplorerPanel::showContextMenu(const QPoint &pos) {
    const QModelIndex idx = tree_->indexAt(pos);
    if (!idx.isValid()) return;
    const QString filePath = model_->path(idx);
    const QFileInfo fi(filePath);

    QMenu menu(this);
    if (onBatchRequested) {
        QStringList paths;
        for (const auto &i : tree_->selectionModel()->selectedRows())
            paths << model_->path(i);
        if (!paths.contains(filePath))
            paths = {filePath};
        menu.addAction(QCoreApplication::translate("CtStudio", "Batch Processing"), this,
                       [this, paths] { onBatchRequested(paths); });
    }
    if (model_->directory(idx)) {
        menu.addAction(QCoreApplication::translate("CtStudio", "Open Directory"), this,
                       [this, filePath]() { setRootDirectory(filePath); });
    } else {
        menu.addAction(QCoreApplication::translate("CtStudio", "Open Image"), this, [this, filePath]() {
            if (onOpenImageRequested) onOpenImageRequested(filePath);
        });
        menu.addAction(QCoreApplication::translate("CtStudio", "Import as Custom / RAW..."), this, [this, filePath]() {
            if (onOpenAsRawRequested) onOpenAsRawRequested(filePath);
        });
        menu.addSeparator();
    }
    menu.addAction(QCoreApplication::translate("CtStudio", "Select All"), this,
                   [this]() { tree_->selectAll(); });
    menu.addSeparator();
    menu.addAction(QCoreApplication::translate("CtStudio", "Show in System Explorer"), this, [fi]() {
        const QString dirPath = fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath();
        QDesktopServices::openUrl(QUrl::fromLocalFile(dirPath));
    });
    menu.addAction(QCoreApplication::translate("CtStudio", "Copy Full Path"), this, [filePath]() {
        QApplication::clipboard()->setText(QDir::toNativeSeparators(filePath));
    });
    menu.exec(tree_->viewport()->mapToGlobal(pos));
}

} // namespace ct
