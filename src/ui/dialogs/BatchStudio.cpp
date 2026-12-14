#include "BatchStudio.h"
#include "processing/BatchProcessing.h"
#include "ui/theme/IconManager.h"
#include "i18n/TranslatorLoader.h"
#include "AppSettings.h"
#include <QApplication>
#include <QDialog>
#include <QDropEvent>
#include <QMimeData>
#include <QPainter>
#include <QSplitter>
#include <QToolBar>
#include <QTabWidget>
#include <QListWidget>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QComboBox>
#include <QCheckBox>
#include <QProgressBar>
#include <QMessageBox>
#include <QInputDialog>
#include <QFileDialog>
#include <QDialogButtonBox>
#include <QScrollArea>
#include <QThreadPool>
#include <QTimer>
#include <QJsonDocument>
#include <QSaveFile>
#include <QDesktopServices>
#include <QElapsedTimer>
#include <QDirIterator>
#include <QRegularExpression>
#include <QFutureWatcher>
#include <QPromise>

namespace ct {
namespace {
using namespace proc;
QString translated(const QString &value) {
    return value.isEmpty() ? value : QCoreApplication::translate("CtDynamic", value.toUtf8().constData());
}
QString t(const char *en, const char *zh) {
    return i18n::activeLocale().startsWith("zh") ? QString::fromUtf8(zh) : QString::fromUtf8(en);
}
template <class Fn, class Done> void background(QObject *owner, Fn fn, Done done) {
    using Result = decltype(fn());
    auto *watcher = new QFutureWatcher<Result>(owner);
    QObject::connect(watcher, &QFutureWatcher<Result>::finished, owner, [watcher, done] {
        watcher->deleteLater();
        done(watcher->result());
    });
    auto p = std::make_shared<QPromise<Result>>();
    watcher->setFuture(p->future());
    QThreadPool::globalInstance()->start([fn, p] {
        p->start();
        p->addResult(fn());
        p->finish();
    });
}
class Preview final : public QWidget {
  public:
    QImage image;
    QRect roi;
    bool editing = true;
    QPoint anchor;
    QRect initial;
    int mode = 0;
    std::function<void(QRect)> changed;
    QRect area() const {
        QRect r(QPoint(), image.size().scaled(size(), Qt::KeepAspectRatio));
        r.moveCenter(rect().center());
        return r;
    }
    QPoint pixel(QPoint pt) const {
        auto r = area();
        return {
            qBound(0, int((pt.x() - r.x()) * double(image.width()) / qMax(1, r.width())), image.width() - 1),
            qBound(0, int((pt.y() - r.y()) * double(image.height()) / qMax(1, r.height())),
                   image.height() - 1)};
    }
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        painter.fillRect(rect(), palette().base());
        if (image.isNull()) {
            painter.setPen(palette().placeholderText().color());
            painter.drawText(rect(), Qt::AlignCenter, t("Select a file to preview", "选择文件预览"));
            return;
        }
        auto r = area();
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        painter.drawImage(r, image);
        if (!editing || !roi.isValid())
            return;
        QRectF box(roi);
        box = QTransform::fromScale(double(r.width()) / image.width(), double(r.height()) / image.height())
                  .mapRect(box);
        box.translate(r.topLeft());
        painter.setPen(QPen(palette().highlight().color(), 2));
        painter.drawRect(box);
        painter.fillRect(QRectF(box.bottomRight() - QPointF(4, 4), QSizeF(8, 8)), palette().highlight());
    }
    void mousePressEvent(QMouseEvent *e) override {
        if (!editing || image.isNull() || !area().contains(e->pos()))
            return;
        anchor = pixel(e->pos());
        initial = roi;
        if (roi.isValid() &&
            (anchor - roi.bottomRight()).manhattanLength() < 12. * image.width() / qMax(1, area().width())) {
            anchor = roi.topLeft();
            mode = 1;
        } else
            mode = roi.contains(anchor) ? 2 : 1;
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (!mode || !editing || image.isNull())
            return;
        auto pt = pixel(e->pos());
        roi = mode == 2 ? initial.translated(pt - anchor) : QRect(anchor, pt).normalized();
        roi.moveLeft(qBound(0, roi.left(), qMax(0, image.width() - roi.width())));
        roi.moveTop(qBound(0, roi.top(), qMax(0, image.height() - roi.height())));
        changed(roi);
        update();
    }
    void mouseReleaseEvent(QMouseEvent *) override { mode = 0; }
};
class Studio final : public QDialog {
    QListWidget *files = new QListWidget, *steps = new QListWidget;
    Preview *preview = new Preview;
    QTabWidget *tabs = new QTabWidget;
    QComboBox *ext = new QComboBox, *type = new QComboBox, *mapping = new QComboBox, *backend = new QComboBox,
              *combine = new QComboBox, *rawType = new QComboBox, *filters = new QComboBox,
              *view = new QComboBox;
    QSpinBox *x, *y, *w, *h, *z0, *z1, *rw, *rh, *offset, *threads, *quality, *groupSize, *window, *cols;
    QLineEdit *dest = new QLineEdit, *prefix = new QLineEdit, *suffix = new QLineEdit, *rule = new QLineEdit,
              *weights = new QLineEdit, *spacing = new QLineEdit("1, 1, 1"), *low = new QLineEdit("0"),
              *high = new QLineEdit("65535");
    QCheckBox *clip, *after, *split, *big, *rawBig, *manual, *relative;
    QComboBox *stitch = new QComboBox;
    QLabel *info = new QLabel, *status = new QLabel, *count = new QLabel;
    QProgressBar *progress = new QProgressBar;
    QPushButton *start, *pause, *stop, *retry, *folder;
    std::shared_ptr<BatchControl> control;
    QElapsedTimer clock, stageClock;
    int phase = 0;
    QTimer refresh;
    int version = 0, scan = 0;
    QHash<QString, QRect> groupRegions;
    BatchJobReport last;
    BatchProcessingPlan previous;
    QSize reference;
    QSet<QString> existing;
    QFormLayout *page(QString title) {
        auto *body = new QWidget;
        auto *layout = new QFormLayout(body);
        layout->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        layout->setRowWrapPolicy(QFormLayout::WrapLongRows);
        auto *scroller = new QScrollArea;
        scroller->setFrameShape(QFrame::NoFrame);
        scroller->setWidgetResizable(true);
        scroller->setWidget(body);
        tabs->addTab(scroller, title);
        return layout;
    }
    static QSpinBox *spin(int value = 0, int min = 0, int max = 1000000) {
        auto *box = new QSpinBox;
        box->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        box->setMinimumWidth(75);
        box->setRange(min, max);
        box->setValue(value);
        return box;
    }
    static QHBoxLayout *line(std::initializer_list<QWidget *> items) {
        auto *row = new QHBoxLayout;
        for (auto *item : items)
            row->addWidget(item);
        return row;
    }
    template <class Fn> QPushButton *button(QString text, Fn fn) {
        auto *btn = new QPushButton(text);
        btn->setAutoDefault(false);
        connect(btn, &QPushButton::clicked, this, fn);
        return btn;
    }
    void types() {
        auto id = type->currentData().toInt();
        type->clear();
        type->addItem(t("Source", "保持原类型"), -1);
        for (int i = 0; i < 9; ++i)
            if (io::ImageCodecRegistry::supports(ext->currentText(), io::RawPixelType(i)))
                type->addItem(io::pixelInfo(io::RawPixelType(i)).name, i);
        type->setCurrentIndex(qMax(0, type->findData(id)));
    }
    void setRegion(QRect r) {
        x->setValue(r.x());
        y->setValue(r.y());
        w->setValue(r.width());
        h->setValue(r.height());
    }
    QRect region() const { return {x->value(), y->value(), w->value(), h->value()}; }
    void addStep(const ProcessingRecipeStep &s) {
        auto *item = new QListWidgetItem(s.displayName.isEmpty() ? s.algorithmId : s.displayName, steps);
        item->setData(Qt::UserRole, s.algorithmId);
        item->setData(Qt::UserRole + 1, s.params);
        item->setCheckState(s.enabled ? Qt::Checked : Qt::Unchecked);
        steps->setCurrentItem(item);
    }
    void parameters() {
        auto *item = steps->currentItem();
        if (!item)
            return;
        auto alg = ImageFilterRegistry::instance().find(item->data(Qt::UserRole).toString());
        if (!alg)
            return;
        auto values = item->data(Qt::UserRole + 1).toMap();
        QDialog dialog(this);
        dialog.setWindowTitle(item->text());
        auto *body = new QWidget;
        auto *layout = new QFormLayout(body);
        auto *scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setWidget(body);
        auto *root = new QVBoxLayout(&dialog);
        root->addWidget(scroll);
        dialog.resize(460, 500);
        for (auto &d : alg->parameterSchema()) {
            auto key = d.key;
            auto v = values.value(key, d.defaultValue);
            QWidget *widget = nullptr;
            if (d.kind == ParameterKind::Bool) {
                auto *box = new QCheckBox;
                box->setChecked(v.toBool());
                widget = box;
                connect(box, &QCheckBox::toggled, &dialog, [&, key](bool b) { values[key] = b; });
            } else if (d.kind == ParameterKind::Enum) {
                auto *box = new QComboBox;
                widget = box;
                for (int j = 0; j < d.enumLabels.size(); ++j)
                    box->addItem(translated(d.enumLabels[j]), d.enumValues.value(j, d.enumLabels[j]));
                box->setCurrentIndex(qMax(0, box->findData(v.toString())));
                connect(box, &QComboBox::currentIndexChanged, &dialog,
                        [&, key, box] { values[key] = box->currentData(); });
            } else if (d.kind == ParameterKind::FilePath) {
                auto *edit = new QLineEdit(v.toString());
                widget = edit;
                connect(edit, &QLineEdit::textChanged, &dialog, [&, key](QString s) { values[key] = s; });
                auto *action = edit->addAction(IconManager::instance().icon("folder_open", 16),
                                               QLineEdit::TrailingPosition);
                connect(action, &QAction::triggered, &dialog, [edit] {
                    auto file = QFileDialog::getOpenFileName(edit);
                    if (!file.isEmpty())
                        edit->setText(file);
                });
            } else {
                auto *box = new QDoubleSpinBox;
                widget = box;
                box->setDecimals(d.kind == ParameterKind::Int ? 0 : d.decimals);
                box->setRange(d.minValue, d.maxValue);
                box->setSingleStep(d.step);
                box->setValue(v.toDouble());
                connect(box, &QDoubleSpinBox::valueChanged, &dialog, [&, key](double n) { values[key] = n; });
            }
            widget->setToolTip(translated(d.tooltip));
            layout->addRow(translated(d.label), widget);
        }
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        root->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        if (dialog.exec())
            item->setData(Qt::UserRole + 1, values);
    }
    BatchProcessingPlan plan(bool collect = true) const {
        BatchProcessingPlan p;
        if (collect)
            for (int i = 0; i < files->count(); ++i) {
                auto item = files->item(i);
                if (item->checkState() != Qt::Checked)
                    continue;
                p.inputs << item->toolTip();
                auto name = item->data(Qt::UserRole).toString();
                if (!name.isEmpty())
                    p.groups.insert(item->toolTip(), name);
            }
        p.directory = dest->text();
        p.extension = ext->currentText();
        p.target = type->currentData().toInt();
        p.prefix = prefix->text();
        p.suffix = suffix->text();
        p.quality = quality->value();
        p.mapping = Mapping(mapping->currentIndex());
        p.backend = ProcessingBackend(backend->currentIndex());
        p.low = low->text().toDouble();
        p.high = high->text().toDouble();
        p.workers = threads->value();
        p.roi = region();
        p.clip = clip->isChecked();
        p.cropLast = after->isChecked();
        p.groupRegions = groupRegions;
        p.bigEndian = big->isChecked();
        p.raw = {rw->value(), rh->value(), io::RawPixelType(rawType->currentIndex()), rawBig->isChecked(),
                 offset->value()};
        p.combine = Combine(combine->currentIndex());
        p.groupSize = groupSize->value();
        p.groupPattern = rule->text();
        p.firstZ = z0->value();
        p.lastZ = z1->value();
        p.split = split->isChecked();
        if (relative->isChecked())
            p.proportionalBase = reference;
        p.manualGeometry = manual->isChecked();
        const auto parts = spacing->text().split(',');
        for (int i = 0; i < 3; ++i)
            p.spacing[i] = parts.value(i).toDouble();
        for (auto &part : weights->text().split(',', Qt::SkipEmptyParts))
            p.exposures.push_back(part.toDouble());
        p.stitchMode = stitch->currentIndex();
        p.columns = cols->value();
        p.window = window->value();
        p.recipe.name = "Batch";
        for (int i = 0; i < steps->count(); ++i) {
            auto *s = steps->item(i);
            p.recipe.steps.push_back({s->data(Qt::UserRole).toString(), s->text(),
                                      s->data(Qt::UserRole + 1).toMap(), s->checkState() == Qt::Checked});
        }
        return p;
    }
    void updatePreview() {
        const int token = ++version;
        if (!files->currentItem()) {
            preview->image = {};
            preview->update();
            info->clear();
            return;
        }
        auto path = files->currentItem()->toolTip();
        auto p = plan(false);
        int mode = view->currentIndex();
        p.groups[path] = files->currentItem()->data(Qt::UserRole).toString();
        background(
            this,
            [p, path, mode] {
                QString text;
                auto img = BatchProcessingEngine::preview(p, path, text, mode != 0);
                if (mode == 2 && !img.isNull()) {
                    QString other;
                    auto src = BatchProcessingEngine::preview(p, path, other, false);
                    QImage pair(src.width() + img.width(), qMax(src.height(), img.height()),
                                QImage::Format_RGB32);
                    pair.fill(Qt::black);
                    QPainter painter(&pair);
                    painter.drawImage(0, 0, src);
                    painter.drawImage(src.width(), 0, img);
                    painter.end();
                    img = pair;
                }
                return std::make_pair(img, text);
            },
            [this, token, mode](const auto &value) {
                if (version != token)
                    return;
                preview->editing = !mode;
                preview->image = value.first;
                preview->update();
                info->setText(value.second);
            });
    }

    void append(const QStringList &items, const QHash<QString, QString> &groups = {}) {
        files->setUpdatesEnabled(false);
        for (auto &path : items) {
            if (existing.contains(path))
                continue;
            existing.insert(path);
            auto *item = new QListWidgetItem(QFileInfo(path).fileName(), files);
            item->setToolTip(path);
            item->setCheckState(Qt::Checked);
            if (groups.contains(path)) {
                item->setData(Qt::UserRole, groups.value(path));
                item->setText(groups.value(path) + " · " + item->text());
            }
        }
        files->setUpdatesEnabled(true);
        count->setText(t("Inputs · %1", "共 %1 项").arg(files->count()));
        if (files->currentRow() < 0 && files->count())
            files->setCurrentRow(0);
    }
    void clear() {
        ++scan;
        files->clear();
        existing.clear();
        count->clear();
        groupRegions.clear();
        reference = {};
    }
    void load(bool recover = false) {
        QFile f(QFileDialog::getOpenFileName(this, t("Load plan", "加载方案"), {}, "JSON (*.json)"));
        if (!f.open(QIODevice::ReadOnly))
            return;
        try {
            auto obj = QJsonDocument::fromJson(f.readAll()).object();
            if (obj["version"].toInt() != 1)
                throw QString("Invalid plan");
            auto p = BatchProcessingPlan::fromJson(obj);
            if (ext->findText(p.extension) < 0 || unsigned(p.raw.pixelType) > 8)
                throw QString("Unsupported format");
            clear();
            steps->clear();
            dest->setText(p.directory);
            ext->setCurrentText(p.extension);
            type->setCurrentIndex(type->findData(p.target));
            mapping->setCurrentIndex(int(p.mapping));
            backend->setCurrentIndex(int(p.backend));
            prefix->setText(p.prefix);
            suffix->setText(p.suffix);
            quality->setValue(p.quality);
            low->setText(QString::number(p.low, 'g', 17));
            high->setText(QString::number(p.high, 'g', 17));
            threads->setValue(p.workers);
            setRegion(p.roi);
            clip->setChecked(p.clip);
            after->setChecked(p.cropLast);
            groupRegions = p.groupRegions;
            big->setChecked(p.bigEndian);
            rw->setValue(p.raw.width);
            rh->setValue(p.raw.height);
            offset->setValue(p.raw.headerBytes);
            rawType->setCurrentIndex(int(p.raw.pixelType));
            rawBig->setChecked(p.raw.bigEndian);
            combine->setCurrentIndex(int(p.combine));
            groupSize->setValue(p.groupSize);
            rule->setText(p.groupPattern);
            z0->setValue(p.firstZ);
            z1->setValue(p.lastZ);
            split->setChecked(p.split);
            reference = p.proportionalBase;
            relative->setChecked(!reference.isEmpty());
            manual->setChecked(p.manualGeometry);
            QStringList parts;
            for (double n : p.spacing)
                parts << QString::number(n, 'g', 17);
            spacing->setText(parts.join(", "));
            parts.clear();
            for (double n : p.exposures)
                parts << QString::number(n, 'g', 17);
            weights->setText(parts.join(", "));
            stitch->setCurrentIndex(p.stitchMode);
            cols->setValue(p.columns);
            window->setValue(p.window);
            for (auto &s : p.recipe.steps)
                addStep(s);
            append(p.inputs, p.groups);
            if (recover) {
                p.recoverFrom = QFileInfo(f).absolutePath();
                previous = p;
                retry->setEnabled(true);
                status->setText(t("Plan loaded. Review it, then choose Resume job.",
                                  "已加载中断任务，请核对方案后点击恢复任务。"));
            }
        } catch (const QString &msg) {
            status->setText(msg);
        }
    }
    void run(BatchProcessingPlan p) {
        if (!p.recoverFrom.isEmpty() && p.toJson() != previous.toJson()) {
            status->setText(t("The plan changed. Start a new job.", "方案已更改，请开始新任务。"));
            return;
        }
        if ((w->value() == 0) != (h->value() == 0)) {
            status->setText(t("Set both ROI dimensions", "请同时填写裁剪宽度和高度"));
            return;
        }
        if (p.mapping == Mapping::Custom) {
            bool a = false, b = false;
            low->text().toDouble(&a);
            high->text().toDouble(&b);
            if (!a || !b) {
                status->setText(t("Invalid range", "请填写有效数值范围"));
                return;
            }
        }
        if (control || p.inputs.isEmpty() || p.directory.isEmpty()) {
            status->setText(
                t("Choose inputs and a separate output folder", "请选择输入文件和单独的输出目录"));
            return;
        }
        previous = p;
        control = std::make_shared<BatchControl>();
        start->setEnabled(false);
        pause->setEnabled(true);
        stop->setEnabled(true);
        retry->setEnabled(false);
        folder->setEnabled(false);
        pause->setText(t("Pause", "暂停"));
        clock.restart();
        refresh.start(200);
        background(
            this, [p, c = control] { return BatchProcessingEngine::run(p, *c); },
            [this](BatchJobReport r) {
                last = r;
                previous.recoverFrom = r.folder;
                refresh.stop();
                control.reset();
                start->setEnabled(true);
                pause->setEnabled(false);
                stop->setEnabled(false);
                retry->setEnabled(!r.ok());
                folder->setEnabled(!r.folder.isEmpty());
                progress->setRange(0, 100);
                progress->setValue(r.ok() ? 100 : 0);
                auto msg = r.error;
                for (auto entry : r.entries)
                    if (entry.toObject().contains("error")) {
                        msg = entry.toObject()["error"].toString();
                        break;
                    }
                status->setText((r.canceled ? t("Canceled · ", "已取消 · ") : QString()) +
                                t("%1 written · %2 failed · %3 s  ", "输出 %1 项 · 失败 %2 项 · %3 秒  ")
                                    .arg(r.written)
                                    .arg(r.failed)
                                    .arg(r.ms / 1000., 0, 'f', 1) +
                                msg);
                status->setToolTip(r.folder + "\n" + msg);
            });
    }

  public:
    void adopt(QRect r) { setRegion(r); }
    void openTab(int index, const QStringList &inputs) {
        tabs->setCurrentIndex(index);
        show();
        raise();
        activateWindow();
        if (inputs.isEmpty())
            return;
        int epoch = scan;
        background(
            this,
            [inputs] {
                QStringList items;
                for (auto &input : inputs) {
                    if (QFileInfo(input).isDir()) {
                        QDirIterator it(input, QDir::Files | QDir::NoSymLinks);
                        while (it.hasNext()) {
                            auto path = it.next();
                            if (io::isSupportedImagePath(path) || io::isRawBinaryPath(path))
                                items << path;
                        }
                    } else
                        items << input;
                }
                return items;
            },
            [this, epoch](QStringList paths) {
                if (epoch == scan)
                    append(paths);
            });
    }
    void dragEnterEvent(QDragEnterEvent *e) override {
        if (e->mimeData()->hasUrls())
            e->acceptProposedAction();
    }
    void dropEvent(QDropEvent *e) override {
        QStringList items;
        for (auto &u : e->mimeData()->urls())
            if (u.isLocalFile())
                items << u.toLocalFile();
        openTab(tabs->currentIndex(), items);
        e->acceptProposedAction();
    }
    ~Studio() override {
        if (control)
            control->cancel = true;
    }
    explicit Studio(QWidget *parent) : QDialog(parent) {
        setObjectName("BatchStudio");
        setWindowTitle(t("Batch processing", "批量处理中心"));
        setWindowFlag(Qt::WindowMaximizeButtonHint);
        setAcceptDrops(true);
        auto *root = new QVBoxLayout(this);
        auto *bar = new QToolBar;
        bar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        bar->setIconSize({16, 16});
        auto action = [&](QString icon, QString title, auto fn) {
            bar->addAction(IconManager::instance().icon(icon, 16), title, this, fn);
        };
        action("open", t("Add files", "添加文件"),
               [this] { append(QFileDialog::getOpenFileNames(this, t("Select images", "选择图像"))); });
        action("folder_open", t("Add folder", "添加目录"), [this] {
            auto path = QFileDialog::getExistingDirectory(this);
            if (!path.isEmpty())
                openTab(tabs->currentIndex(), {path});
        });
        action("dismiss", t("Clear", "清空"), [this] { clear(); });
        bar->addSeparator();
        action("save", t("Save plan", "保存方案"), [this] {
            auto name =
                QFileDialog::getSaveFileName(this, t("Save plan", "保存方案"), "plan.json", "JSON (*.json)");
            if (QDir::fromNativeSeparators(name).startsWith("F:/CT/电路板-2/DCIM/", Qt::CaseInsensitive)) {
                status->setText(t("Read-only input folder", "输入文件夹只读"));
                return;
            }
            if (name.isEmpty())
                return;
            QSaveFile file(name);
            auto bytes = QJsonDocument(plan().toJson()).toJson();
            if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
                status->setText(file.errorString());
        });
        action("document_table", t("Load plan", "加载方案"), [this] { load(); });
        root->addWidget(bar);
        auto *splitter = new QSplitter;
        root->addWidget(splitter, 1);
        auto *left = new QWidget;
        auto *l = new QVBoxLayout(left);
        l->setContentsMargins(0, 0, 0, 0);
        files->setSelectionMode(QAbstractItemView::ExtendedSelection);
        files->setUniformItemSizes(true);
        files->setMinimumWidth(130);
        l->addWidget(files);
        l->addWidget(count);
        l->addLayout(line({button(t("Check all", "全选"),
                                  [this] {
                                      for (int i = 0; i < files->count(); ++i)
                                          files->item(i)->setCheckState(Qt::Checked);
                                  }),
                           button(t("Group", "手动分组"), [this] {
                               auto name = QInputDialog::getText(this, t("Group", "手动分组"),
                                                                 t("Group name", "组名"));
                               if (name.isEmpty())
                                   return;
                               for (auto *i : files->selectedItems()) {
                                   i->setData(Qt::UserRole, name);
                                   i->setText(name + " · " + QFileInfo(i->toolTip()).fileName());
                               }
                           })}));
        splitter->addWidget(left);
        auto *center = new QWidget;
        auto *mid = new QVBoxLayout(center);
        mid->setContentsMargins(0, 0, 0, 0);
        mid->addWidget(preview, 1);
        info->setWordWrap(true);
        mid->addWidget(info);
        view->addItems({t("Original", "原图"), t("Processed", "处理结果"), t("Compare", "原图与结果对比")});
        mid->addLayout(line({view, button(t("Preview", "更新预览"), [this] { updatePreview(); })}));
        connect(view, &QComboBox::currentIndexChanged, this, [this] { updatePreview(); });
        connect(files, &QListWidget::currentRowChanged, this, [this] { updatePreview(); });
        splitter->addWidget(center);
        splitter->addWidget(tabs);
        tabs->setMinimumWidth(345);
        splitter->setChildrenCollapsible(false);
        splitter->setSizes({205, 470, 410});
        splitter->setStretchFactor(1, 1);
        auto *output = page(t("Convert", "转换"));
        ext->addItems(io::ImageCodecRegistry::extensions());
        ext->setCurrentText("tif");
        connect(ext, &QComboBox::currentIndexChanged, this, [this] { types(); });
        types();
        type->setCurrentIndex(0);
        output->addRow(t("Format", "输出格式"), ext);
        output->addRow(t("Pixel type", "像素类型"), type);
        mapping->addItems({t("Shared range", "整批统一映射"), t("Per slice", "逐张自动映射"),
                           t("Custom", "自定义范围"), t("Round and clamp", "保留数值并限幅")});
        output->addRow(t("Mapping", "数值映射"), mapping);
        output->addRow(t("Low / High", "下限 / 上限"), line({low, high}));
        auto update = [this] {
            low->setEnabled(mapping->currentIndex() == 2);
            high->setEnabled(low->isEnabled());
        };
        connect(mapping, &QComboBox::currentIndexChanged, this, update);
        update();
        auto *note = new QLabel(t("Reducing bit depth may lose precision. Each job writes a mapping report.",
                                  "降低位深可能损失精度。任务目录将保存映射参数。"));
        note->setWordWrap(true);
        output->addRow(note);
        output->addRow(t("Prefix / suffix", "前缀 / 后缀"), line({prefix, suffix}));
        output->addRow(t("JPEG quality", "JPEG 质量"), quality = spin(95, 1, 100));
        output->addRow(big = new QCheckBox(t("Big-endian RAW output", "RAW 输出大端字节序")));
        auto &settings = AppSettings::instance();
        output->addRow(t("RAW input W / H", "RAW 输入宽高"),
                       line({rw = spin(settings.lastRawWidth(), 1), rh = spin(settings.lastRawHeight(), 1)}));
        for (int i = 0; i < 9; ++i)
            rawType->addItem(io::pixelInfo(io::RawPixelType(i)).name);
        rawType->setCurrentIndex(settings.lastRawPixelType());
        output->addRow(t("RAW input type", "RAW 输入类型"), rawType);
        output->addRow(t("Header bytes", "头偏移字节"),
                       offset = spin(settings.lastRawHeaderBytes(), 0, INT_MAX));
        output->addRow(rawBig = new QCheckBox(t("Big-endian RAW input", "RAW 输入大端字节序")));
        rawBig->setChecked(settings.lastRawBigEndian());
        auto *crop = page(t("Crop", "裁剪"));
        auto *hint = new QLabel(t("Drag on the original image. Drag the lower right corner to resize.",
                                  "在原图上拖动框选，拖动右下角调整大小。"));
        hint->setWordWrap(true);
        crop->addRow(hint);
        crop->addRow("X / Y", line({x = spin(), y = spin()}));
        crop->addRow(t("W / H", "宽 / 高"), line({w = spin(), h = spin()}));
        crop->addRow(t("Z range", "Z 起止"), line({z0 = spin(), z1 = spin(-1, -1)}));
        z1->setSpecialValueText(t("End", "末层"));
        crop->addRow(clip = new QCheckBox(t("Clip to image bounds", "允许自动裁边")));
        crop->addRow(after = new QCheckBox(t("Crop after filters", "处理后裁剪")));
        crop->addRow(relative = new QCheckBox(t("Scale with image size", "按原图比例适配")));
        connect(relative, &QCheckBox::toggled, this, [this](bool on) {
            if (on)
                reference = preview->image.size();
        });
        crop->addRow(button(t("Set ROI for selected group", "为当前手动分组设置 ROI"), [this] {
            if (auto *item = files->currentItem()) {
                auto group = item->data(Qt::UserRole).toString();
                if (!group.isEmpty())
                    groupRegions[group] = region();
                else
                    status->setText(t("Assign a manual group first", "请先在左侧手动分组"));
            }
        }));
        crop->addRow(button(t("Reset crops", "重置全部裁剪"), [this] {
            setRegion({});
            groupRegions.clear();
        }));
        for (auto *box : {x, y, w, h})
            connect(box, &QSpinBox::valueChanged, this, [this] {
                preview->roi = region();
                preview->update();
            });
        preview->changed = [this](QRect r) {
            setRegion(r);
            tabs->setCurrentIndex(1);
        };

        auto *alg = page(t("Filters", "处理"));
        filters->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        for (auto &a : ImageFilterRegistry::instance().all())
            if (!a->isTemporalMultiFrame())
                filters->addItem(IconManager::instance().icon(a->iconName(), 16),
                                 translated(a->displayName()), a->id());
        filters->addItem(t("Rotate 90°", "旋转 90°"), "rotate90");
        alg->addRow(filters);
        alg->addRow(line({button(t("Add step", "添加步骤"),
                                 [this] {
                                     auto id = filters->currentData().toString();
                                     auto a = ImageFilterRegistry::instance().find(id);
                                     auto values = a ? a->defaultParameters() : QVariantMap{};
                                     auto defaults = AppSettings::instance().filterDefaults(id);
                                     for (auto it = defaults.cbegin(); it != defaults.cend(); ++it)
                                         values[it.key()] = it.value();
                                     addStep({id, filters->currentText(), values});
                                 }),
                          button(t("Import recipe", "导入配方"), [this] {
                              auto path = QFileDialog::getOpenFileName(this, {}, {}, "JSON (*.json)");
                              ProcessingRecipePreset recipe;
                              QString error;
                              if (!path.isEmpty() && ProcessingPresetStore::instance().importRecipeFromFile(
                                                         path, &recipe, &error)) {
                                  for (auto &s : recipe.steps)
                                      addStep(s);
                              } else
                                  status->setText(error);
                          })}));
        steps->setDragDropMode(QAbstractItemView::InternalMove);
        steps->setMinimumHeight(130);
        alg->addRow(steps);
        connect(steps, &QListWidget::itemDoubleClicked, this, [this] { parameters(); });
        alg->addRow(
            line({button(t("Parameters", "编辑参数"), [this] { parameters(); }),
                  button(t("Remove", "移除"), [this] { delete steps->takeItem(steps->currentRow()); })}));
        alg->addRow(new QLabel(t("Drag to reorder. Uncheck to skip.", "拖动排序，取消勾选可跳过步骤。")));
        auto *series = page(t("Series", "序列"));
        combine->addItems({t("Separate", "独立输出"), t("Merge volume", "合并体数据"), t("Average", "帧平均"),
                           t("Sliding average", "滑动平均"), t("Recursive", "递归滤波"), t("Stitch", "拼接"),
                           t("HDR fusion", "HDR 融合"), t("Align to first", "配准至首帧")});
        series->addRow(t("Mode", "组内处理"), combine);
        series->addRow(split = new QCheckBox(t("Read all slices", "读取全部切片")));
        series->addRow(t("Group size", "固定张数"), groupSize = spin());
        groupSize->setSpecialValueText(t("Automatic", "自动"));
        series->addRow(t("Filename regex", "文件名正则"), rule);
        series->addRow(manual =
                           new QCheckBox(t("Use identity axes and zero origin", "指定单位方向和零原点")));
        series->addRow(t("Spacing XYZ (mm)", "间距 XYZ (mm)"), spacing);
        series->addRow(t("Exposures", "曝光序列"), weights);
        weights->setPlaceholderText("1, 2, 4");
        series->addRow(t("Window", "滑动窗口"), window = spin(4, 1, 256));
        stitch->addItems(
            {t("Horizontal", "横向"), t("Vertical", "纵向"), t("Grid", "网格"), "Scans", "Panorama"});
        series->addRow(t("Stitch", "拼接模式"), stitch);
        series->addRow(t("Columns", "列数"), cols = spin(2, 1, 200));
        auto *jobs = page(t("Tasks", "任务"));
        backend->addItems({t("Auto", "自动"), "CPU", t("Prefer CUDA", "GPU 优先")});
        jobs->addRow(t("Backend", "计算后端"), backend);
        jobs->addRow(t("Workers", "工作线程"), threads = spin(0, 0, 10));
        threads->setSpecialValueText(t("Auto", "自动"));
        jobs->addRow(folder = button(t("Open job folder", "打开任务目录"), [this] {
                         QDesktopServices::openUrl(QUrl::fromLocalFile(last.folder));
                     }));
        jobs->addRow(button(t("Load interrupted plan", "加载中断任务 plan.json"), [this] {
            if (!control)
                load(true);
        }));
        jobs->addRow(retry = button(t("Resume job", "恢复任务"), [this] {
                         auto resume = plan();
                         resume.recoverFrom = previous.recoverFrom;
                         run(resume);
                     }));
        retry->setEnabled(false);
        folder->setEnabled(false);
        root->addLayout(
            line({new QLabel(t("Output", "输出目录")), dest, button(t("Browse…", "浏览…"), [this] {
                      auto dir = QFileDialog::getExistingDirectory(this);
                      if (!dir.isEmpty())
                          dest->setText(dir);
                  })}));
        dest->setText(settings.exportDirectory());
        dest->setPlaceholderText(t("Choose a separate folder for results", "选择独立结果目录"));
        status->setWordWrap(true);
        status->setText(t("Ready", "就绪"));
        root->addWidget(status);
        root->addLayout(line({progress, start = button(t("Start", "开始"), [this] { run(plan()); }),
                              pause = button(t("Pause", "暂停"),
                                             [this] {
                                                 if (control) {
                                                     control->pause = !control->pause;
                                                     pause->setText(control->pause ? t("Resume", "继续")
                                                                                   : t("Pause", "暂停"));
                                                 }
                                             }),
                              stop = button(t("Cancel", "取消"), [this] {
                                  if (control)
                                      control->cancel = true;
                              })}));
        pause->setEnabled(false);
        stop->setEnabled(false);
        start->setDefault(true);
        progress->setValue(0);
        connect(&refresh, &QTimer::timeout, this, [this] {
            if (!control)
                return;
            int n = control->completed, total = control->total;
            progress->setRange(0, total);
            progress->setValue(n);
            auto stage = control->stage == 1   ? t("Inspecting", "检查输入")
                         : control->stage == 2 ? t("Processing", "处理与统计")
                                               : t("Encoding and verifying", "写入并校验");
            if (phase != control->stage) {
                phase = control->stage;
                stageClock.restart();
            }
            auto message =
                QString("%1   %2 / %3   ·   %4 s").arg(stage).arg(n).arg(total).arg(clock.elapsed() / 1000);
            if (n > 0 && stageClock.elapsed() > 300) {
                double rate = 1000. * n / stageClock.elapsed();
                message +=
                    t("   ·   %1 groups/s   ·   stage ETA %2 s", "   ·   %1 组/秒   ·   本阶段剩余约 %2 秒")
                        .arg(rate, 0, 'f', 1)
                        .arg(qRound((total - n) / rate));
            }
            status->setText(message);
        });
        resize(1100, 690);
    }
};
} // namespace
void showBatchStudio(QWidget *parent, int tab, const QStringList &files, QRect roi) {
    auto *studio = dynamic_cast<Studio *>(parent->findChild<QDialog *>("BatchStudio"));
    if (!studio)
        studio = new Studio(parent);
    studio->openTab(tab, files);
    if (roi.isValid())
        studio->adopt(roi);
}
} // namespace ct
