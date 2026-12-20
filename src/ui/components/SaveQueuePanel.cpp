#include "acquisition/ImageSaveService.h"
#include "acquisition/CaptureOutput.h"
#include "AppSettings.h"
#include <QAbstractTableModel>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QProgressBar>
#include <QPushButton>
#include <QSortFilterProxyModel>
#include <QStorageInfo>
#include <QStyle>
#include <QTableView>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <cmath>
#include <functional>
#include <future>

namespace ct {
namespace {
using namespace acq;

QStringList savePhaseLabels() {
    return {
        QCoreApplication::translate("CtStudio", "Waiting"),
        QCoreApplication::translate("CtStudio", "Writing"),
        QCoreApplication::translate("CtStudio", "Saved"),
        QCoreApplication::translate("CtStudio", "Save Failed"),
        QCoreApplication::translate("CtStudio", "Incomplete"),
    };
}

QStringList saveHeaderLabels() {
    return {
        QCoreApplication::translate("CtStudio", "File"),
        QCoreApplication::translate("CtStudio", "Task"),
        QCoreApplication::translate("CtStudio", "Type"),
        QCoreApplication::translate("CtStudio", "Seq"),
        QCoreApplication::translate("CtStudio", "Angle"),
        QCoreApplication::translate("CtStudio", "Size"),
        QCoreApplication::translate("CtStudio", "Status"),
        QCoreApplication::translate("CtStudio", "Progress"),
    };
}

QString mib(quint64 n) { return QString::number(n / 1048576., 'f', 1) + QStringLiteral(" MiB"); }
QString gib(quint64 n) { return QString::number(n / 1073741824., 'f', 1) + QStringLiteral(" GiB"); }

class SaveQueueRefresher final : public QObject {
  public:
    explicit SaveQueueRefresher(QObject *parent) : QObject(parent) {
        setObjectName(QStringLiteral("SaveQueueRefresher"));
    }
    std::function<void()> tick;
};

class SaveModel final : public QAbstractTableModel {
  public:
    using QAbstractTableModel::QAbstractTableModel;
    QList<SaveRow> rows;
    int rowCount(const QModelIndex &idx = {}) const override { return idx.isValid() ? 0 : int(rows.size()); }
    int columnCount(const QModelIndex &idx = {}) const override { return idx.isValid() ? 0 : 8; }
    QVariant headerData(int n, Qt::Orientation orient, int role) const override {
        if (role == Qt::DisplayRole && orient == Qt::Horizontal)
            return saveHeaderLabels().value(n);
        return {};
    }
    QVariant data(const QModelIndex &idx, int role) const override {
        if (!idx.isValid() || idx.row() >= rows.size())
            return {};
        const auto &r = rows[idx.row()];
        if (role == Qt::ToolTipRole)
            return r.error.isEmpty() ? r.path : r.error + "\n" + r.path;
        if (role == Qt::TextAlignmentRole && idx.column() > 1)
            return int(Qt::AlignCenter);
        if (role != Qt::DisplayRole)
            return {};
        switch (idx.column()) {
        case 0:
            return QFileInfo(r.path).fileName();
        case 1:
            return r.task;
        case 2:
            return r.type;
        case 3:
            return r.sequence ? QString::number(r.sequence) : QStringLiteral("—");
        case 4:
            return r.angle;
        case 5:
            return mib(r.bytes);
        case 6:
            return savePhaseLabels().value(int(r.phase));
        default:
            return r.phase == SavePhase::Saved ? QStringLiteral("100%")
                                               : r.phase == SavePhase::Waiting ? QStringLiteral("0%")
                                                                               : QStringLiteral("—");
        }
    }
    void refresh() {
        auto changes = ImageSaveService::instance().takeChanges();
        if (changes.reset) {
            beginResetModel();
            rows.clear();
            for (auto &v : changes.rows)
                rows.append(std::move(v.second));
            endResetModel();
            return;
        }
        if (changes.rows.isEmpty())
            return;
        std::sort(changes.rows.begin(), changes.rows.end(),
                  [](auto &a, auto &b) { return a.first < b.first; });
        int start = -1, last = -1;
        auto flush = [&] {
            if (start >= 0)
                emit dataChanged(index(start, 0), index(last, columnCount() - 1));
            start = -1;
        };
        for (auto &[i, r] : changes.rows) {
            if (i >= rows.size()) {
                if (i == rows.size() && changes.rows.last().first >= i && start != -2) {
                    flush();
                    beginInsertRows({}, i, changes.rows.last().first);
                    start = -2;
                }
                rows.append(std::move(r));
                continue;
            }
            if (i != last + 1)
                flush();
            if (start < 0)
                start = i;
            rows[i] = std::move(r);
            last = i;
        }
        if (start == -2)
            endInsertRows();
        else
            flush();
    }
};
class SaveFilter final : public QSortFilterProxyModel {
  public:
    using QSortFilterProxyModel::QSortFilterProxyModel;
    QString task, type;
    int phase = -1;
    bool filterAcceptsRow(int i, const QModelIndex &) const override {
        const auto &r = static_cast<SaveModel *>(sourceModel())->rows.at(i);
        return (phase < 0 || int(r.phase) == phase) && (type.isEmpty() || type == r.type) &&
               (task.isEmpty() || r.task.contains(task, Qt::CaseInsensitive) ||
                r.path.contains(task, Qt::CaseInsensitive));
    }
};
} // namespace
QWidget *makeSaveQueuePanel(bool ownTimer) {
    auto *panel = new QWidget;
    panel->setObjectName(QStringLiteral("SaveQueuePanel"));
    auto *layout = new QVBoxLayout(panel);
    auto *info = new QHBoxLayout;
    auto *actions = new QHBoxLayout;
    auto *bar = new QProgressBar;
    bar->setRange(0, 100);
    auto *label = new QLabel;
    auto *space = new QLabel;
    info->addWidget(bar, 1);
    info->addWidget(label, 3);
    info->addWidget(space);
    layout->addLayout(info);
    auto *table = new QTableView;
    auto *model = new SaveModel(table);
    auto *filter = new SaveFilter(table);
    filter->setSourceModel(model);
    table->setModel(filter);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->verticalHeader()->hide();
    auto *header = table->horizontalHeader();
    header->setSectionResizeMode(1, QHeaderView::Stretch);
    header->setMinimumSectionSize(table->fontMetrics().horizontalAdvance(QStringLiteral("00000000")));
    table->setColumnWidth(0, table->fontMetrics().horizontalAdvance(QStringLiteral("Proj_000000.tiff     ")));
    table->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    layout->addWidget(table, 1);
    layout->addLayout(actions);
    auto *search = new QLineEdit;
    search->setPlaceholderText(QCoreApplication::translate("CtStudio", "Task or file name"));
    auto *type = new QComboBox;
    type->addItems({QCoreApplication::translate("CtStudio", "All types"), QStringLiteral("DR"), QStringLiteral("CT")});
    auto *state = new QComboBox;
    state->addItem(QCoreApplication::translate("CtStudio", "All statuses"));
    state->addItems(savePhaseLabels());
    actions->addWidget(search, 1);
    actions->addWidget(type);
    actions->addWidget(state);
    auto apply = [=] {
        filter->task = search->text();
        filter->type = type->currentIndex() ? type->currentText() : QString();
        filter->phase = state->currentIndex() - 1;
        filter->invalidate();
    };
    QObject::connect(search, &QLineEdit::textChanged, panel, apply);
    QObject::connect(type, &QComboBox::currentIndexChanged, panel, apply);
    QObject::connect(state, &QComboBox::currentIndexChanged, panel, apply);
    auto selected = [=] { return model->rows.value(filter->mapToSource(table->currentIndex()).row()); };
    auto open = [=] {
        auto r = selected();
        QDesktopServices::openUrl(QUrl::fromLocalFile((!r.sequence || r.path.isEmpty())
                                                          ? AppSettings::instance().captureOptions().root
                                                          : QFileInfo(r.path).absolutePath()));
    };
    auto button = [&](const QString &name, auto action) {
        auto *b = new QPushButton(name);
        actions->addWidget(b);
        QObject::connect(b, &QPushButton::clicked, panel, action);
        return b;
    };
    button(QCoreApplication::translate("CtStudio", "Open Folder"), open);
    auto *retry = button(QCoreApplication::translate("CtStudio", "Retry Failed"),
                         [] { ImageSaveService::instance().retry({}); });
    button(QCoreApplication::translate("CtStudio", "Clear Completed"), [=] {
        ImageSaveService::instance().clearSaved();
        model->refresh();
    });
    table->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(table, &QTableView::customContextMenuRequested, panel, [=](QPoint pos) {
        auto idx = table->indexAt(pos);
        if (!idx.isValid())
            return;
        table->setCurrentIndex(idx);
        const auto r = selected();
        QMenu menu(table);
        menu.addAction(QCoreApplication::translate("CtStudio", "Open Folder"), panel, open);
        menu.addAction(QCoreApplication::translate("CtStudio", "Copy Path"), panel,
                       [r] { QApplication::clipboard()->setText(r.path); });
        if (!r.error.isEmpty())
            menu.addAction(r.error)->setEnabled(false);
        if (r.phase == SavePhase::Failed) {
            menu.addAction(QCoreApplication::translate("CtStudio", "Retry This Task"), panel,
                           [r] { ImageSaveService::instance().retry(r.task); });
            menu.addAction(QCoreApplication::translate("CtStudio", "Change Folder & Retry"), panel, [panel, r] {
                auto root = QFileDialog::getExistingDirectory(
                    panel, QCoreApplication::translate("CtStudio", "Select Save Root Directory"));
                if (!root.isEmpty())
                    ImageSaveService::instance().retry(r.task, root);
            });
        }
        menu.exec(table->viewport()->mapToGlobal(pos));
    });
    auto disk = std::make_shared<std::future<qint64>>();
    QElapsedTimer elapsed;
    elapsed.start();
    auto *refresher = new SaveQueueRefresher(panel);
    refresher->tick = [=, last = quint64(0), speed = 0., tick = 0]() mutable {
        const auto s = ImageSaveService::instance().stats();
        if (elapsed.elapsed() >= 1000) {
            speed = (s.written - last) * 1000. / elapsed.restart();
            last = s.written;
        }
        if (!panel->isVisible())
            return;
        model->refresh();
        {
            if (disk->valid() && disk->wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                const auto n = disk->get();
                space->setText(n >= 0 ? QCoreApplication::translate("CtStudio", "Free %1").arg(gib(n))
                                      : QCoreApplication::translate("CtStudio", "Disk unavailable"));
            }
            if (++tick % 8 == 1 && !disk->valid()) {
                const auto root = AppSettings::instance().captureOptions().root;
                *disk =
                    std::async(std::launch::async, [root] { return QStorageInfo(root).bytesAvailable(); });
            }
        }
        retry->setEnabled(s.failures != 0);
        bar->setValue(int(std::min<quint64>(100, s.used * 100 / s.capacity)));
        bar->setFormat(QCoreApplication::translate("CtStudio", "Cache %p%"));
        const QString role = s.failures || s.pressure        ? QStringLiteral("error")
                             : s.used >= s.capacity * 8 / 10 ? QStringLiteral("warning")
                                                             : QString();
        if (label->property("semanticRole") != role) {
            label->setProperty("semanticRole", role);
            label->style()->unpolish(label);
            label->style()->polish(label);
        }
        const auto eta = speed > 0 && s.remaining && !s.failures
                             ? QString::number(qint64(std::ceil(s.remaining / speed))) + QStringLiteral(" s")
                             : QStringLiteral("—");
        const QString tail =
            s.failures        ? QCoreApplication::translate("CtStudio", "    Failed %1").arg(s.failures)
            : !role.isEmpty() ? QCoreApplication::translate("CtStudio", "    Cache warning")
                              : QString();
        label->setText(QCoreApplication::translate("CtStudio", "%1 / %2    Pending %3    %4/s    ETA %5%6")
                           .arg(gib(s.used), gib(s.capacity))
                           .arg(s.pending)
                           .arg(mib(quint64(speed)), eta, tail));
    };
    if (ownTimer) {
        auto *timer = new QTimer(panel);
        QObject::connect(timer, &QTimer::timeout, panel, [refresher]() {
            if (refresher && refresher->tick) refresher->tick();
        });
        timer->start(250);
    }
    return panel;
}

QWidget *makeSaveQueuePanel() {
    return makeSaveQueuePanel(true);
}

void refreshSaveQueuePanel(QWidget *panel) {
    if (!panel) return;
    if (auto *obj = panel->findChild<QObject *>(QStringLiteral("SaveQueueRefresher"))) {
        if (auto *refresher = dynamic_cast<SaveQueueRefresher *>(obj); refresher && refresher->tick) {
            refresher->tick();
        }
    }
}
} // namespace ct
