#pragma once
#include "io/CtImageCodec.h"
#include "ui/theme/IconManager.h"
#include <QAbstractItemModel>
#include <QCollator>
#include <QCoreApplication>
#include <QDirIterator>
#include <QMetaObject>
#include <QPointer>
#include <QThreadPool>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <memory>
#include <numeric>
#include <vector>

namespace ct {
// Workers never touch the model or a QWidget. Dropping a request invalidates
// the corresponding subtree, even when a filesystem call cannot be interrupted.
class DirectoryModel final : public QAbstractItemModel {
    struct Entry {
        QString path, name;
        qint64 bytes = 0;
        bool directory = true;
    };
    struct Scan {
        std::atomic_bool canceled{}, ready{};
        QVector<Entry> entries;
        bool failed = false;
    };
    struct Node {
        Entry item;
        Node *parent = nullptr;
        int row = 0;
        bool started = false;
        std::vector<std::unique_ptr<Node>> children;
        std::shared_ptr<Scan> scan;
        ~Node() {
            if (scan)
                scan->canceled = true;
        }
    };
    Node root_;
    QList<Node *> pending_;
    QTimer pump_;
    int column_ = 0;
    bool descending_ = false, imagesOnly_ = false;
    std::uint64_t sortEpoch_ = 0;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

    Node *node(const QModelIndex &idx) const {
        return idx.isValid() ? static_cast<Node *>(idx.internalPointer()) : const_cast<Node *>(&root_);
    }
    QModelIndex asIndex(Node *n) const {
        return n && n != &root_ ? createIndex(n->row, 0, n) : QModelIndex{};
    }
    void collectLoadedNodes(Node *n, std::vector<Node *> &out) const {
        if (!n)
            return;
        if (n->children.size() > 1)
            out.push_back(n);
        for (const auto &c : n->children) {
            if (!c->children.empty())
                collectLoadedNodes(c.get(), out);
        }
    }
    void pump() {
        for (auto *n : std::as_const(pending_)) {
            auto job = n->scan;
            if (!job->ready.load())
                continue;
            const int first = int(n->children.size());
            const int end = qMin(first + 256, int(job->entries.size()));
            if (end > first) {
                beginInsertRows(asIndex(n), first, end - 1);
                for (int i = first; i < end; ++i) {
                    auto child = std::make_unique<Node>();
                    child->item = std::move(job->entries[i]);
                    child->parent = n;
                    child->row = i;
                    n->children.push_back(std::move(child));
                }
                endInsertRows();
            }
            if (end == job->entries.size()) {
                n->scan.reset();
                pending_.removeOne(n);
                if (pending_.isEmpty())
                    pump_.stop();
                if (status)
                    status(!pending_.isEmpty(), job->failed);
            }
            return;
        }
    }

  public:
    std::function<void(bool, bool)> status;
    explicit DirectoryModel(QObject *p) : QAbstractItemModel(p) {
        connect(&pump_, &QTimer::timeout, this, [this] { pump(); });
    }
    QString path(const QModelIndex &idx = {}) const { return node(idx)->item.path; }
    bool directory(const QModelIndex &idx) const { return node(idx)->item.directory; }
    QModelIndex index(int row, int col, const QModelIndex &p = {}) const override {
        if (row < 0 || col < 0 || col > 1 || p.column() > 0 || row >= rowCount(p))
            return {};
        return createIndex(row, col, node(p)->children[row].get());
    }
    QModelIndex parent(const QModelIndex &idx) const override { return asIndex(node(idx)->parent); }
    int columnCount(const QModelIndex & = {}) const override { return 2; }
    int rowCount(const QModelIndex &idx = {}) const override {
        return idx.column() > 0 ? 0 : int(node(idx)->children.size());
    }
    bool hasChildren(const QModelIndex &idx = {}) const override {
        return idx.column() <= 0 && directory(idx) &&
               (!node(idx)->started || node(idx)->scan || rowCount(idx) > 0);
    }
    QVariant headerData(int c, Qt::Orientation orientation, int role) const override {
        if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
            return {};
        return QCoreApplication::translate("CtStudio", c ? "Size" : "Name");
    }
    QVariant data(const QModelIndex &idx, int role) const override {
        if (!idx.isValid())
            return {};
        const auto &e = node(idx)->item;
        if (role == Qt::ToolTipRole)
            return QDir::toNativeSeparators(e.path);
        if (role == Qt::DecorationRole && !idx.column())
            return IconManager::instance().icon(
                e.directory ? "folder_open"
                            : (io::isSupportedImagePath(e.path) || io::isRawBinaryPath(e.path) ||
                               QFileInfo(e.path).suffix().compare(QStringLiteral("rvct"), Qt::CaseInsensitive) == 0)
                                  ? "image"
                                  : "document",
                16);
        if (role == Qt::DisplayRole) {
            if (!idx.column())
                return e.name;
            if (!e.directory)
                return QLocale().formattedDataSize(e.bytes, 1);
        }
        return {};
    }
    void stop() {
        ++sortEpoch_;
        pump_.stop();
        for (auto *n : std::as_const(pending_)) {
            n->scan->canceled = true;
            n->scan.reset();
            n->started = !n->children.empty();
        }
        pending_.clear();
        if (status)
            status(false, false);
    }
    void open(QString path, bool imagesOnly) {
        stop();
        beginResetModel();
        root_.children.clear();
        root_.item.path = path;
        root_.started = false;
        imagesOnly_ = imagesOnly;
        endResetModel();
        load({});
    }
    void sort(int column, Qt::SortOrder order) override {
        if (column_ == column && descending_ == (order == Qt::DescendingOrder))
            return;
        column_ = column;
        descending_ = (order == Qt::DescendingOrder);
        if (!pending_.isEmpty()) {
            open(path(), imagesOnly_);
            return;
        }
        const std::uint64_t epoch = ++sortEpoch_;
        std::vector<Node *> targets;
        collectLoadedNodes(&root_, targets);
        if (targets.empty())
            return;

        struct SortJob {
            Node *parent = nullptr;
            std::vector<Entry> items;
            std::vector<int> order;
        };
        auto jobs = std::make_shared<std::vector<SortJob>>();
        jobs->reserve(targets.size());
        for (Node *parent : targets) {
            SortJob j;
            j.parent = parent;
            j.items.reserve(parent->children.size());
            for (const auto &c : parent->children)
                j.items.push_back(c->item);
            jobs->push_back(std::move(j));
        }

        const int col = column_;
        const bool reverse = descending_;
        const QPointer<DirectoryModel> self(this);
        const auto alive = alive_;
        QThreadPool::globalInstance()->start([self, alive, jobs, epoch, col, reverse]() {
            if (!alive->load(std::memory_order_acquire))
                return;
            QCollator collator;
            collator.setNumericMode(true);
            collator.setCaseSensitivity(Qt::CaseInsensitive);
            for (auto &j : *jobs) {
                if (!alive->load(std::memory_order_acquire))
                    return;
                j.order.resize(j.items.size());
                std::iota(j.order.begin(), j.order.end(), 0);
                std::sort(j.order.begin(), j.order.end(), [&](int ia, int ib) {
                    const auto &a = j.items[static_cast<std::size_t>(ia)];
                    const auto &b = j.items[static_cast<std::size_t>(ib)];
                    if (a.directory != b.directory)
                        return a.directory;
                    if (col == 1 && a.bytes != b.bytes)
                        return reverse ? a.bytes > b.bytes : a.bytes < b.bytes;
                    const int cmp = collator.compare(a.name, b.name);
                    return reverse ? cmp > 0 : cmp < 0;
                });
            }
            if (!alive->load(std::memory_order_acquire))
                return;
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [self, alive, jobs, epoch]() {
                        if (!self || !alive->load(std::memory_order_acquire) || epoch != self->sortEpoch_)
                            return;
                        emit self->layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);
                        const QModelIndexList oldPersistent = self->persistentIndexList();
                        QHash<Node *, int> newRowForNode;
                        for (const auto &j : *jobs) {
                            Node *parent = j.parent;
                            if (parent->children.size() != j.order.size())
                                continue;
                            std::vector<std::unique_ptr<Node>> reordered;
                            reordered.reserve(j.order.size());
                            for (int newRow = 0; newRow < int(j.order.size()); ++newRow) {
                                auto &child = parent->children[static_cast<std::size_t>(j.order[static_cast<std::size_t>(newRow)])];
                                child->row = newRow;
                                newRowForNode.insert(child.get(), newRow);
                                reordered.push_back(std::move(child));
                            }
                            parent->children = std::move(reordered);
                        }
                        QModelIndexList newPersistent;
                        newPersistent.reserve(oldPersistent.size());
                        for (const QModelIndex &idx : oldPersistent) {
                            auto *n = static_cast<Node *>(idx.internalPointer());
                            if (n && newRowForNode.contains(n))
                                newPersistent.append(self->createIndex(newRowForNode.value(n), idx.column(), n));
                            else
                                newPersistent.append(idx);
                        }
                        self->changePersistentIndexList(oldPersistent, newPersistent);
                        emit self->layoutChanged({}, QAbstractItemModel::VerticalSortHint);
                    },
                    Qt::QueuedConnection);
            }
        });
    }
    ~DirectoryModel() override {
        alive_->store(false, std::memory_order_release);
        ++sortEpoch_;
        pump_.stop();
    }
    void load(const QModelIndex &idx) {
        auto *n = node(idx);
        if (n->started || !n->item.directory)
            return;
        n->started = true;
        auto job = n->scan = std::make_shared<Scan>();
        pending_.append(n);
        pump_.start(5);
        if (status)
            status(true, false);
        QThreadPool::globalInstance()->start(
            [job, dir = n->item.path, only = imagesOnly_, col = column_, reverse = descending_] {
                auto &list = job->entries;
                if (dir.isEmpty()) {
                    for (const auto &d : QDir::drives())
                        list.append(Entry{d.filePath(), d.filePath()});
                } else {
                    const QFileInfo info(dir);
                    job->failed = !info.isDir() || !info.isReadable();
                    QDirIterator it(dir, QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot);
                    while (!job->canceled && it.hasNext()) {
                        auto f = it.nextFileInfo();
                        const bool folder = f.isDir();
                        if (!folder && only &&
                            !io::isSupportedImagePath(f.filePath()) &&
                            !io::isRawBinaryPath(f.filePath()) &&
                            f.suffix().compare(QStringLiteral("rvct"), Qt::CaseInsensitive) != 0)
                            continue;
                        list.append(Entry{f.absoluteFilePath(), f.fileName(), folder ? 0 : f.size(), folder});
                    }
                }
                if (job->canceled)
                    return;
                QCollator collator;
                collator.setNumericMode(true);
                collator.setCaseSensitivity(Qt::CaseInsensitive);
                std::sort(list.begin(), list.end(), [&](const Entry &a, const Entry &b) {
                    if (a.directory != b.directory)
                        return a.directory;
                    if (col == 1 && a.bytes != b.bytes)
                        return reverse ? a.bytes > b.bytes : a.bytes < b.bytes;
                    const int cmp = collator.compare(a.name, b.name);
                    return reverse ? cmp > 0 : cmp < 0;
                });
                job->ready = true;
            });
    }
};
} // namespace ct
