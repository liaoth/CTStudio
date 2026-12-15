#include "BatchStudioInternal.h"
#include "AppSettings.h"
#include "imaging/ImageDocument.h"
#include "ui/components/ImageCanvas.h"
#include "ui/theme/IconManager.h"
#include "ui/windows/ImageWindow.h"

#include <QApplication>
#include <QClipboard>
#include <QCollator>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QInputDialog>
#include <QJsonDocument>
#include <QMenu>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QSaveFile>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSplitter>
#include <QToolBar>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#ifdef _WIN32
#include <qt_windows.h>
#endif

namespace ct {
namespace detail {
using namespace proc;

namespace {
QString t(const char *en, const char *zh) { return batchText(en, zh); }
template <class Fn, class Done>
void background(QObject *owner, Fn fn, Done done) { runBackground(owner, std::move(fn), std::move(done)); }
} // namespace

QFormLayout *BatchStudioDialog::page(QString title) {
    auto *body = new QWidget;
    auto *layout = new QFormLayout(body);
    layout->setContentsMargins(8, 6, 8, 6);
    layout->setVerticalSpacing(5);
    layout->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    layout->setRowWrapPolicy(QFormLayout::WrapLongRows);
    auto *scroller = new QScrollArea;
    scroller->setFrameShape(QFrame::NoFrame);
    scroller->setWidgetResizable(true);
    scroller->setWidget(body);
    tabs->addTab(scroller, title);
    return layout;
}

QSpinBox *BatchStudioDialog::spin(int value, int min, int max) {
    auto *box = new QSpinBox;
    box->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    box->setMinimumWidth(75);
    box->setRange(min, max);
    box->setValue(value);
    return box;
}

QHBoxLayout *BatchStudioDialog::line(std::initializer_list<QWidget *> items) {
    auto *row = new QHBoxLayout;
    for (auto *item : items)
        row->addWidget(item);
    return row;
}

QString BatchStudioDialog::itemPath(const QListWidgetItem *item) const {
    if (!item) return {};
    const QString p = item->data(Qt::UserRole + 2).toString();
    return p.isEmpty() ? item->toolTip() : p;
}


QString BatchStudioDialog::currentFilePath() const { return itemPath(files->currentItem()); }

void BatchStudioDialog::updateCountLabel() {
    int checked = 0;
    for (int i = 0; i < files->count(); ++i) {
        if (files->item(i)->checkState() == Qt::Checked) ++checked;
    }
    count->setText(t("Inputs · %1 (%2 checked)", "共 %1 项（已选 %2）").arg(files->count()).arg(checked));
}


void BatchStudioDialog::applyFileFilter(const QString &filterText) {
    const QString needle = filterText.trimmed();
    for (int i = 0; i < files->count(); ++i) {
        auto *item = files->item(i);
        const bool match = needle.isEmpty() ||
                           item->text().contains(needle, Qt::CaseInsensitive) ||
                           itemPath(item).contains(needle, Qt::CaseInsensitive);
        item->setHidden(!match);
    }
}


void BatchStudioDialog::updateResourceTelemetry() {
    if (telemetryInFlight_) return;
    telemetryInFlight_ = true;
    struct TelemetrySnapshot {
        bool hasRam = false;
        double ramUsedGb = 0.0;
        double ramTotalGb = 0.0;
        CudaDeviceSummary gpu;
    };
    background(
        this,
        []() -> TelemetrySnapshot {
            TelemetrySnapshot snap;
#ifdef _WIN32
            MEMORYSTATUSEX st{};
            st.dwLength = sizeof(st);
            if (GlobalMemoryStatusEx(&st)) {
                snap.hasRam = true;
                snap.ramTotalGb = double(st.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0);
                snap.ramUsedGb = double(st.ullTotalPhys - st.ullAvailPhys) / (1024.0 * 1024.0 * 1024.0);
            }
#endif
            snap.gpu = BatchProcessingEngine::queryCudaDevice();
            return snap;
        },
        [this](const TelemetrySnapshot &snap) {
            telemetryInFlight_ = false;
            QStringList parts;
            if (snap.hasRam) {
                parts << t("RAM %1 / %2 GB", "内存 %1 / %2 GB")
                             .arg(snap.ramUsedGb, 0, 'f', 1)
                             .arg(snap.ramTotalGb, 0, 'f', 1);
            }
            if (snap.gpu.available) {
                const double totalGb = double(snap.gpu.totalVramBytes) / (1024.0 * 1024.0 * 1024.0);
                const double usedGb = double(snap.gpu.totalVramBytes - snap.gpu.freeVramBytes) / (1024.0 * 1024.0 * 1024.0);
                parts << t("GPU %1 · VRAM %2 / %3 GB", "GPU %1 · 显存 %2 / %3 GB")
                             .arg(snap.gpu.name)
                             .arg(usedGb, 0, 'f', 1)
                             .arg(totalGb, 0, 'f', 1);
            } else {
                parts << t("GPU: CPU only", "GPU：当前仅 CPU");
            }
            resourceLabel->setText(parts.join(QStringLiteral("   |   ")));
        });
}


void BatchStudioDialog::setRegion(QRect r) {
    const QSignalBlocker bx(x), by(y), bw(w), bh(h);
    x->setValue(r.x());
    y->setValue(r.y());
    w->setValue(r.width());
    h->setValue(r.height());
    syncRoiToPreviewWindow();
}

QRect BatchStudioDialog::region() const { return {x->value(), y->value(), w->value(), h->value()}; }

void BatchStudioDialog::syncRoiToPreviewWindow() {
    if (syncingRoi_ || !previewWin || !previewWin->canvas() || !previewWin->hasImage())
        return;
    if (view->currentIndex() != 0)
        return; // Show crop ROI box on Original view
    syncingRoi_ = true;
    auto *canvas = previewWin->canvas();
    auto *doc = canvas->document();
    const QRect r = region();
    if (!r.isValid() || r.isEmpty()) {
        if (roiMeasurementId_ != 0) {
            doc->removeMeasurementDirect(roiMeasurementId_);
            roiMeasurementId_ = 0;
            canvas->invalidateOverlay();
        }
        syncingRoi_ = false;
        return;
    }
    proc::MeasurementItem item;
    if (roiMeasurementId_ != 0) {
        if (auto *existingItem = doc->findMeasurementMutable(roiMeasurementId_)) {
            item = *existingItem;
        } else {
            roiMeasurementId_ = 0;
        }
    }
    if (roiMeasurementId_ == 0) {
        roiMeasurementId_ = doc->allocateMeasurementId();
        item.id = roiMeasurementId_;
        item.kind = proc::MeasurementKind::Rectangle;
        item.label = QStringLiteral("ROI");
        item.points = {QPointF(r.left(), r.top()), QPointF(r.left() + r.width(), r.top() + r.height())};
        doc->addMeasurementDirect(item);
    } else {
        item.points = {QPointF(r.left(), r.top()), QPointF(r.left() + r.width(), r.top() + r.height())};
        doc->replaceMeasurementDirect(item);
    }
    canvas->invalidateOverlay();
    syncingRoi_ = false;
}


void BatchStudioDialog::syncRoiFromPreviewWindow() {
    if (syncingRoi_ || !previewWin || !previewWin->canvas() || !previewWin->hasImage())
        return;
    if (view->currentIndex() != 0)
        return;
    auto *canvas = previewWin->canvas();
    auto *doc = canvas->document();
    const auto &items = doc->measurements();
    const proc::MeasurementItem *rectItem = nullptr;
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        if (it->kind == proc::MeasurementKind::Rectangle && it->points.size() >= 2) {
            rectItem = &(*it);
            break;
        }
    }
    if (!rectItem) {
        if (roiMeasurementId_ != 0) {
            roiMeasurementId_ = 0;
            syncingRoi_ = true;
            const QSignalBlocker bx(x), by(y), bw(w), bh(h);
            x->setValue(0);
            y->setValue(0);
            w->setValue(0);
            h->setValue(0);
            syncingRoi_ = false;
        }
        return;
    }
    syncingRoi_ = true;
    // Keep only the latest rectangle as the active crop ROI so dragging doesn't leave stale boxes
    const std::uint64_t latestId = rectItem->id;
    QRect r = QRectF(rectItem->points[0], rectItem->points[1]).normalized().toAlignedRect();
    const QRect imgBounds(QPoint(0, 0), previewWin->canvas()->imageSize());
    r = r.intersected(imgBounds);
    if (roiMeasurementId_ != 0 && roiMeasurementId_ != latestId) {
        doc->removeMeasurementDirect(roiMeasurementId_);
    }
    roiMeasurementId_ = latestId;
    {
        const QSignalBlocker bx(x), by(y), bw(w), bh(h);
        x->setValue(r.x());
        y->setValue(r.y());
        w->setValue(r.width());
        h->setValue(r.height());
    }
    syncingRoi_ = false;
}


void BatchStudioDialog::addStep(const ProcessingRecipeStep &s) {
    auto *item = new QListWidgetItem(s.displayName.isEmpty() ? s.algorithmId : s.displayName, steps);
    item->setData(Qt::UserRole, s.algorithmId);
    item->setData(Qt::UserRole + 1, s.params);
    item->setCheckState(s.enabled ? Qt::Checked : Qt::Unchecked);
    steps->setCurrentItem(item);
}


QStringList BatchStudioDialog::previewGroupPaths() const {
    QStringList checked;
    for (int i = 0; i < files->count(); ++i) {
        auto *it = files->item(i);
        if (it->checkState() == Qt::Checked)
            checked << itemPath(it);
    }
    if (checked.isEmpty()) {
        const QString cur = currentFilePath();
        if (!cur.isEmpty()) checked << cur;
        return checked;
    }
    const int gs = groupSize->value();
    const int limit = gs > 0 ? std::min(gs, 12) : std::min(int(checked.size()), 12);
    return checked.mid(0, limit);
}


void BatchStudioDialog::schedulePreview() {
    previewDebounce.start(180);
}


void BatchStudioDialog::updatePreview() {
    const int token = ++version;
    const QString path = currentFilePath();
    if (path.isEmpty()) {
        if (previewWin && previewWin->canvas()) previewWin->canvas()->clear();
        if (rgbPreviewWidget) rgbPreviewWidget->setImage({});
        if (previewStack && previewWin) previewStack->setCurrentWidget(previewWin);
        info->clear();
        return;
    }
    auto p = plan(false);
    const int mode = view->currentIndex();
    if (auto *cur = files->currentItem())
        p.groups[path] = cur->data(Qt::UserRole).toString();
    const bool isGroupMode = (mode != 0 && p.combine != Combine::Separate && p.combine != Combine::Volume);
    const QStringList grpPaths = isGroupMode ? previewGroupPaths() : QStringList{};

    struct PreviewResult {
        bool ok = false;
        io::LoadedCtImage loaded;
        QString text;
    };
    background(
        this,
        [p, path, mode, isGroupMode, grpPaths]() -> PreviewResult {
            PreviewResult res;
            if (mode == 2) {
                // Side-by-side comparison: Original | Processed
                QString tSrc, tDst;
                QImage src = BatchProcessingEngine::preview(p, path, tSrc, false);
                QImage dst;
                if (isGroupMode) {
                    io::LoadedCtImage gLoaded;
                    if (BatchProcessingEngine::previewGroupBuffer(p, grpPaths, &gLoaded, tDst)) {
                        dst = gLoaded.image;
                    }
                } else {
                    dst = BatchProcessingEngine::preview(p, path, tDst, true);
                }
                if (!src.isNull() && !dst.isNull()) {
                    QImage pair(src.width() + dst.width(), qMax(src.height(), dst.height()), QImage::Format_RGB888);
                    pair.fill(Qt::black);
                    QPainter painter(&pair);
                    painter.drawImage(0, 0, src.convertToFormat(QImage::Format_RGB888));
                    painter.drawImage(src.width(), 0, dst.convertToFormat(QImage::Format_RGB888));
                    painter.end();
                    res.loaded.image = std::move(pair);
                    res.loaded.formatDescription = QStringLiteral("Compare (Original | Processed)");
                    res.loaded.validBits = 8;
                    res.text = tDst;
                    res.ok = true;
                } else {
                    res.text = tDst.isEmpty() ? tSrc : tDst;
                }
                return res;
            }
            if (isGroupMode) {
                res.ok = BatchProcessingEngine::previewGroupBuffer(p, grpPaths, &res.loaded, res.text);
            } else {
                res.ok = BatchProcessingEngine::previewBuffer(p, path, &res.loaded, res.text, mode == 1);
            }
            return res;
        },
        [this, token, path](const PreviewResult &value) {
            if (version != token) return;
            QString summary = value.text.trimmed();
            const int lw = (value.loaded.native && value.loaded.native->width > 0)
                               ? value.loaded.native->width
                               : value.loaded.image.width();
            const int lh = (value.loaded.native && value.loaded.native->height > 0)
                               ? value.loaded.native->height
                               : value.loaded.image.height();
            if (value.ok && lw > 0 && lh > 0) {
                const QString dimPrefix = QStringLiteral("%1 × %2").arg(lw).arg(lh);
                if (summary.startsWith(dimPrefix))
                    summary = summary.mid(dimPrefix.size()).trimmed();
            }
            info->setText(summary);
            if (!value.ok || !previewWin) return;
            const bool isTrueColorRgb =
                (view->currentIndex() != 0) &&
                !value.loaded.image.isNull() &&
                (value.loaded.image.format() == QImage::Format_RGB888 ||
                 value.loaded.image.format() == QImage::Format_RGB32 ||
                 value.loaded.image.format() == QImage::Format_ARGB32) &&
                !value.loaded.image.isGrayscale();
            if (isTrueColorRgb && previewStack && rgbPreviewWidget) {
                rgbPreviewWidget->setImage(value.loaded.image);
                previewStack->setCurrentWidget(rgbPreviewWidget);
                return;
            }
            if (previewStack) previewStack->setCurrentWidget(previewWin);
            roiMeasurementId_ = 0;
            previewWin->openDecoded(path, QFileInfo(path).fileName(), value.loaded);
            syncRoiToPreviewWindow();
        });
}


void BatchStudioDialog::analyzeConversion() {
    const QString path = currentFilePath();
    if (path.isEmpty()) {
        convStatsLabel->setText(t("Select an input image first", "请先选择输入图像"));
        return;
    }
    auto p = plan(false);
    convStatsLabel->setText(t("Analyzing…", "正在分析直方图与量化误差…"));
    background(
        this, [p, path] { return BatchProcessingEngine::analyzeConversionPreview(p, path); },
        [this](const ConversionPreviewStats &s) {
            histWidget->setStats(s);
            if (!s.ok) {
                convStatsLabel->setText(s.error);
                return;
            }
            convStatsLabel->setText(
                t("%1 → %2 · Clip %3% (%4 low / %5 high) · RMS err %6 · Max err %7 · Invalid %8",
                  "%1 → %2 · 截断 %3%（低 %4 / 高 %5）· RMS误差 %6 · 最大误差 %7 · 无效 %8")
                    .arg(s.sourceTypeName, s.targetTypeName)
                    .arg(s.clippedPercent, 0, 'f', 3)
                    .arg(s.clippedLow)
                    .arg(s.clippedHigh)
                    .arg(s.rmsQuantError, 0, 'g', 4)
                    .arg(s.maxQuantError, 0, 'g', 4)
                    .arg(s.invalidPixels));
        });
}


void BatchStudioDialog::checkOutOfBoundsFiles() {
    auto p = plan(true);
    if (p.inputs.isEmpty() || p.roi.isNull()) {
        status->setText(t("Set an ROI and add inputs before checking bounds", "请先设置 ROI 并添加输入文件"));
        return;
    }
    status->setText(t("Checking image bounds…", "正在预检越界文件…"));
    background(
        this, [p] { return BatchProcessingEngine::inspectOutOfBounds(p); },
        [this](const std::vector<OutOfBoundsCheckItem> &items) {
            QHash<QString, OutOfBoundsCheckItem> byPath;
            int bad = 0;
            for (const auto &it : items) {
                byPath.insert(it.path, it);
                if (it.outOfBounds) ++bad;
            }
            for (int i = 0; i < files->count(); ++i) {
                auto *item = files->item(i);
                const QString path = itemPath(item);
                const auto found = byPath.constFind(path);
                if (found != byPath.constEnd() && found->outOfBounds) {
                    item->setForeground(QBrush(QColor(210, 60, 50)));
                    item->setToolTip(path + t("\n[Out of bounds] ", "\n[越界] ") + found->reason);
                } else {
                    item->setForeground(QBrush());
                    item->setToolTip(path);
                }
            }
            status->setText(
                bad > 0
                    ? t("%1 of %2 files exceed ROI bounds (highlighted in red)", "检测到 %1 / %2 个文件越界（已标红）")
                          .arg(bad).arg(int(items.size()))
                    : t("All %1 files fit inside ROI bounds", "全部 %1 个文件均在 ROI 范围内").arg(int(items.size())));
        });
}


void BatchStudioDialog::runSmartDetectRaw(const QString &explicitSample) {
    const QString sample = explicitSample.isEmpty() ? currentFilePath() : explicitSample;
    if (sample.isEmpty()) {
        status->setText(t("Select a RAW file first", "请先选择一个 RAW 文件"));
        return;
    }
    const int gen = ++detectGen_;
    io::RawImportOptions hint{rw->value(), rh->value(), io::RawPixelType(rawType->currentIndex()),
                              rawBig->isChecked(), offset->value(), 0, 0.0};
    background(
        this,
        [sample, hint]() { return io::detectCustomRawFormat(sample, &hint); },
        [this, gen](const auto &det) {
            if (gen != detectGen_) return;
            if (!det.found) {
                status->setText(t("Could not infer RAW dimensions automatically", "未能自动推断出 RAW 尺寸，请手动填写"));
                return;
            }
            rw->setValue(det.options.width);
            rh->setValue(det.options.height);
            offset->setValue(det.options.headerBytes);
            rawType->setCurrentIndex(int(det.options.pixelType));
            if (det.options.pixelSpacingMm > 0.0) {
                spacing->setText(QStringLiteral("%1, %1, %1").arg(det.options.pixelSpacingMm, 0, 'g', 6));
            }
            status->setText(t("Detected RAW: ", "自动识别 RAW：") + det.summary);
            updatePreview();
        });
}


void BatchStudioDialog::showFailureDetailsDialog() {
    QStringList lines;
    if (!last.error.isEmpty())
        lines << (t("Job error: ", "任务错误：") + last.error);
    for (const auto &entry : last.entries) {
        const auto o = entry.toObject();
        if (o.contains(QStringLiteral("error")) && !o[QStringLiteral("skipped")].toBool()) {
            lines << QStringLiteral("%1  ->  %2")
                         .arg(o[QStringLiteral("input")].toString(), o[QStringLiteral("error")].toString());
        }
    }
    QDialog dlg(this);
    dlg.setWindowTitle(t("Failed Items Details", "失败项详情"));
    dlg.resize(680, 420);
    auto *lay = new QVBoxLayout(&dlg);
    auto *text = new QPlainTextEdit(&dlg);
    text->setReadOnly(true);
    text->setPlainText(lines.join(QLatin1Char('\n')));
    lay->addWidget(text, 1);
    auto *btns = new QHBoxLayout;
    auto *copyBtn = new QPushButton(t("Copy all", "复制全部"), &dlg);
    connect(copyBtn, &QPushButton::clicked, &dlg, [text] {
        QApplication::clipboard()->setText(text->toPlainText());
    });
    auto *closeBtn = new QPushButton(t("Close", "关闭"), &dlg);
    connect(closeBtn, &QPushButton::clicked, &dlg, &QDialog::accept);
    btns->addWidget(copyBtn);
    btns->addStretch(1);
    btns->addWidget(closeBtn);
    lay->addLayout(btns);
    dlg.exec();
}


void BatchStudioDialog::append(const QStringList &items, const QHash<QString, QString> &groups) {
    files->setUpdatesEnabled(false);
    for (const auto &path : items) {
        if (existing.contains(path)) continue;
        existing.insert(path);
        auto *item = new QListWidgetItem(QFileInfo(path).fileName(), files);
        item->setToolTip(path);
        item->setData(Qt::UserRole + 2, path);
        item->setCheckState(Qt::Checked);
        if (groups.contains(path)) {
            item->setData(Qt::UserRole, groups.value(path));
            item->setText(groups.value(path) + QStringLiteral(" · ") + item->text());
        }
    }
    files->setUpdatesEnabled(true);
    applyFileFilter(fileFilterEdit->text());
    updateCountLabel();
    if (files->currentRow() < 0 && files->count())
        files->setCurrentRow(0);
}


void BatchStudioDialog::clear() {
    ++scan;
    files->clear();
    existing.clear();
    updateCountLabel();
    groupRegions.clear();
    reference = {};
}


void BatchStudioDialog::load(bool recover) {
    QFile f(QFileDialog::getOpenFileName(this, t("Load plan", "加载方案"), {}, QStringLiteral("JSON (*.json)")));
    if (!f.open(QIODevice::ReadOnly)) return;
    try {
        auto obj = QJsonDocument::fromJson(f.readAll()).object();
        const int ver = obj[QStringLiteral("version")].toInt();
        if (ver != 1 && ver != 2) throw t("Invalid plan file", "无效的方案文件");
        auto p = BatchProcessingPlan::fromJson(obj);
        if (ext->findText(p.extension) < 0 || unsigned(p.raw.pixelType) > 8)
            throw t("Unsupported output format in plan", "方案中包含当前构建不支持的输出格式");
        applyPlanToUi(p, /*replaceInputs=*/true);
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


QString BatchStudioDialog::firstWrittenOutputPath() const {
    if (last.folder.isEmpty()) return {};
    for (const auto &entry : last.entries) {
        const auto o = entry.toObject();
        const QString rel = o[QStringLiteral("output")].toString();
        if (!rel.isEmpty() && !o[QStringLiteral("skipped")].toBool()) {
            const QString full = QDir(last.folder).filePath(rel);
            if (QFileInfo::exists(full)) return full;
        }
    }
    return {};
}


void BatchStudioDialog::run(BatchProcessingPlan p) {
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
        status->setText(t("Choose inputs and a separate output folder", "请选择输入文件和单独的输出目录"));
        return;
    }
    previous = p;
    control = std::make_shared<BatchControl>();
    start->setEnabled(false);
    pause->setEnabled(true);
    stop->setEnabled(true);
    retry->setEnabled(false);
    retryFailed->setEnabled(false);
    folder->setEnabled(false);
    openResultBtn->setEnabled(false);
    failDetailsBtn->setEnabled(false);
    pause->setText(t("Pause", "暂停"));
    clock.restart();
    stageClock.restart();
    phase = 0;
    refresh.start(200);

    if (hooks_.beginTask) {
        auto c = control;
        activeShellTaskId_ = hooks_.beginTask(
            t("Batch processing (%1 items)", "批量处理（%1 项）").arg(p.inputs.size()), 0,
            [c]() {
                if (c) c->cancel = true;
            });
    }

    background(
        this, [p, c = control] { return BatchProcessingEngine::run(p, *c); },
        [this](BatchJobReport r) {
            last = r;
            previous.recoverFrom = r.folder;
            refresh.stop();
            control.reset();
            if (hooks_.finishTask && activeShellTaskId_ > 0) {
                hooks_.finishTask(activeShellTaskId_);
                activeShellTaskId_ = 0;
            }
            start->setEnabled(true);
            pause->setEnabled(false);
            stop->setEnabled(false);
            retry->setEnabled(!r.ok() && !r.folder.isEmpty());
            retryFailed->setEnabled(r.failed > 0);
            failDetailsBtn->setEnabled(r.failed > 0 || !r.error.isEmpty());
            folder->setEnabled(!r.folder.isEmpty());
            openResultBtn->setEnabled(r.written > 0 && bool(hooks_.openInMainWindow));
            progress->setRange(0, 100);
            progress->setValue(r.ok() ? 100 : 0);
            QString msg = r.error;
            for (const auto &entry : r.entries) {
                const auto o = entry.toObject();
                if (o.contains(QStringLiteral("error")) && !o[QStringLiteral("skipped")].toBool()) {
                    msg = o[QStringLiteral("error")].toString();
                    break;
                }
            }
            const QString skipStr = r.skipped > 0
                                        ? t(" · %1 skipped", " · 跳过 %1 项").arg(r.skipped)
                                        : QString();
            status->setText((r.canceled ? t("Canceled · ", "已取消 · ") : QString()) +
                            t("%1 written · %2 failed%3 · %4 s  ", "输出 %1 项 · 失败 %2 项%3 · %4 秒  ")
                                .arg(r.written)
                                .arg(r.failed)
                                .arg(skipStr)
                                .arg(r.ms / 1000.0, 0, 'f', 1) +
                            msg);
            status->setToolTip(r.folder + QStringLiteral("\n") + msg);
            updateResourceTelemetry();
        });
}

void BatchStudioDialog::openWithPlan(int tabIndex, const BatchProcessingPlan &preset) {
    tabs->setCurrentIndex(tabIndex);
    applyPlanToUi(preset, /*replaceInputs=*/!preset.inputs.isEmpty());
    show();
    raise();
    activateWindow();
    updateResourceTelemetry();
    updatePreview();
}


void BatchStudioDialog::openTab(int index, const QStringList &inputs) {
    tabs->setCurrentIndex(index);
    show();
    raise();
    activateWindow();
    updateResourceTelemetry();
    if (inputs.isEmpty()) return;
    const int epoch = scan;
    const bool forceRaw = forceRawCheck->isChecked();
    background(
        this,
        [inputs, forceRaw] {
            QStringList standardItems;
            QStringList fallbackRawItems;
            for (const auto &input : inputs) {
                if (QFileInfo(input).isDir()) {
                    QDirIterator it(input, QDir::Files | QDir::NoSymLinks);
                    while (it.hasNext()) {
                        const QString path = it.next();
                        if (forceRaw) {
                            if (io::isCustomRawCandidatePath(path))
                                fallbackRawItems << path;
                        } else if (io::isSupportedImagePath(path) || io::isRawBinaryPath(path)) {
                            standardItems << path;
                        } else if (io::isCustomRawCandidatePath(path)) {
                            fallbackRawItems << path;
                        }
                    }
                } else {
                    if (io::isSupportedImagePath(input) || io::isRawBinaryPath(input))
                        standardItems << input;
                    else
                        fallbackRawItems << input;
                }
            }
            const bool autoEnabledRaw = forceRaw || (standardItems.isEmpty() && !fallbackRawItems.isEmpty());
            QStringList items = autoEnabledRaw ? (standardItems + fallbackRawItems) : standardItems;
            QCollator col;
            col.setNumericMode(true);
            col.setCaseSensitivity(Qt::CaseInsensitive);
            std::stable_sort(items.begin(), items.end(),
                             [&](const QString &a, const QString &b) { return col.compare(a, b) < 0; });
            return std::make_pair(items, autoEnabledRaw);
        },
        [this, epoch](const std::pair<QStringList, bool> &res) {
            if (epoch != scan) return;
            if (res.second && !forceRawCheck->isChecked()) {
                forceRawCheck->setChecked(true);
            }
            append(res.first);
            if (res.second && !res.first.isEmpty()) {
                runSmartDetectRaw(res.first.first());
            }
        });
}

void BatchStudioDialog::dragEnterEvent(QDragEnterEvent *e) {
    if (e->mimeData()->hasUrls()) e->acceptProposedAction();
}

void BatchStudioDialog::dropEvent(QDropEvent *e) {
    QStringList items;
    for (const auto &u : e->mimeData()->urls())
        if (u.isLocalFile()) items << u.toLocalFile();
    openTab(tabs->currentIndex(), items);
    e->acceptProposedAction();
}

BatchStudioDialog::~BatchStudioDialog() {
    refresh.stop();
    previewDebounce.stop();
    if (control) control->cancel = true;
    if (hooks_.finishTask && activeShellTaskId_ > 0) {
        hooks_.finishTask(activeShellTaskId_);
        activeShellTaskId_ = 0;
    }
}


BatchStudioDialog::BatchStudioDialog(QWidget *parent) : QDialog(parent) {
    setObjectName(QStringLiteral("BatchStudio"));
    setWindowTitle(t("Batch processing", "批量处理中心"));
    setWindowFlag(Qt::WindowMaximizeButtonHint);
    setAcceptDrops(true);
    auto *root = new QVBoxLayout(this);

    // Top toolbar
    auto *bar = new QToolBar;
    bar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    bar->setIconSize({16, 16});
    auto action = [&](const QString &icon, const QString &title, auto fn) {
        QAction *act = bar->addAction(title, this, fn);
        IconManager::instance().bind(act, icon, 16);
    };
    action(QStringLiteral("open"), t("Add files", "添加文件"),
           [this] { append(QFileDialog::getOpenFileNames(this, t("Select images", "选择图像"))); });
    action(QStringLiteral("folder_open"), t("Add folder", "添加目录"), [this] {
        auto path = QFileDialog::getExistingDirectory(this);
        if (!path.isEmpty()) openTab(tabs->currentIndex(), {path});
    });
    action(QStringLiteral("image"), t("Import series", "导入序列"), [this] {
        auto path = QFileDialog::getExistingDirectory(this, t("Select series folder", "选择序列目录"));
        if (!path.isEmpty()) {
            combine->setCurrentIndex(int(Combine::Volume));
            openTab(3, {path});
        }
    });
    action(QStringLiteral("dismiss"), t("Clear", "清空"), [this] { clear(); });
    bar->addSeparator();
    action(QStringLiteral("save"), t("Save plan", "保存方案"), [this] {
        auto name = QFileDialog::getSaveFileName(this, t("Save plan", "保存方案"),
                                                 QStringLiteral("plan.json"), QStringLiteral("JSON (*.json)"));
        if (name.isEmpty()) return;
        const QString saveDir = QDir::cleanPath(QFileInfo(name).absolutePath());
        for (int i = 0; i < files->count(); ++i) {
            const QString inDir = QDir::cleanPath(QFileInfo(itemPath(files->item(i))).absolutePath());
            if (!inDir.isEmpty() && saveDir.compare(inDir, Qt::CaseInsensitive) == 0) {
                status->setText(t("Choose a folder separate from input images to save plan",
                                  "请选择与原始输入目录分离的目录保存方案"));
                return;
            }
        }
        QSaveFile file(name);
        auto bytes = QJsonDocument(plan().toJson()).toJson();
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
            status->setText(file.errorString());
    });
    action(QStringLiteral("document_table"), t("Load plan", "加载方案"), [this] { load(); });
    root->addWidget(bar);

    auto *splitter = new QSplitter;
    root->addWidget(splitter, 1);

    // Left pane: Search filter + input file list + quick selection/group tools + context menu
    auto *left = new QWidget;
    auto *l = new QVBoxLayout(left);
    l->setContentsMargins(0, 0, 0, 0);
    fileFilterEdit->setPlaceholderText(t("Filter files…", "搜索文件名…"));
    fileFilterEdit->setClearButtonEnabled(true);
    connect(fileFilterEdit, &QLineEdit::textChanged, this, [this](const QString &s) { applyFileFilter(s); });
    l->addWidget(fileFilterEdit);

    files->setSelectionMode(QAbstractItemView::ExtendedSelection);
    files->setUniformItemSizes(true);
    files->setMinimumWidth(160);
    files->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(files, &QListWidget::itemChanged, this, [this](QListWidgetItem *) { updateCountLabel(); });
    connect(files, &QListWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        auto *clicked = files->itemAt(pos);
        if (!clicked) return;
        const QString path = itemPath(clicked);
        QMenu menu(this);
        if (hooks_.openInMainWindow) {
            menu.addAction(t("Open in main window", "在主窗口打开原图"), this, [this, path] {
                hooks_.openInMainWindow(path);
            });
        }
        menu.addAction(t("Set as registration fixed reference", "设为配准固定基准图"), this, [this, path] {
            regFixedEdit->setText(path);
            combine->setCurrentIndex(int(Combine::Register));
            tabs->setCurrentIndex(3);
            updateCombinePanels();
        });
        menu.addAction(t("Show in Explorer", "在资源管理器中显示"), this, [path] {
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
        });
        menu.addSeparator();
        menu.addAction(t("Remove selected", "从列表移除选中项"), this, [this] {
            const auto sel = files->selectedItems();
            for (auto *it : sel) {
                existing.remove(itemPath(it));
                delete files->takeItem(files->row(it));
            }
            updateCountLabel();
        });
        menu.exec(files->viewport()->mapToGlobal(pos));
    });
    l->addWidget(files, 1);
    l->addWidget(count);
    l->addLayout(line({
        button(t("All", "全选"), [this] {
            const QSignalBlocker b(files);
            for (int i = 0; i < files->count(); ++i)
                if (!files->item(i)->isHidden()) files->item(i)->setCheckState(Qt::Checked);
            updateCountLabel();
        }),
        button(t("Invert", "反选"), [this] {
            const QSignalBlocker b(files);
            for (int i = 0; i < files->count(); ++i) {
                if (files->item(i)->isHidden()) continue;
                auto *it = files->item(i);
                it->setCheckState(it->checkState() == Qt::Checked ? Qt::Unchecked : Qt::Checked);
            }
            updateCountLabel();
        }),
        button(t("Remove", "移除"), [this] {
            const auto sel = files->selectedItems();
            for (auto *it : sel) {
                existing.remove(itemPath(it));
                delete files->takeItem(files->row(it));
            }
            updateCountLabel();
        }),
        button(t("Group", "分组"), [this] {
            auto name = QInputDialog::getText(this, t("Group", "手动分组"), t("Group name", "组名"));
            if (name.isEmpty()) return;
            for (auto *i : files->selectedItems()) {
                const QString fp = itemPath(i);
                i->setData(Qt::UserRole, name);
                i->setText(name + QStringLiteral(" · ") + QFileInfo(fp).fileName());
            }
        })
    }));
    splitter->addWidget(left);

    // Center pane: Real embedded ImageWindow (full zoom/pan/W-L/LUT/crosshair/status bar + native precision!)
    auto *center = new QWidget;
    auto *mid = new QVBoxLayout(center);
    mid->setContentsMargins(0, 0, 0, 0);
    mid->setSpacing(4);

    previewStack = new QStackedWidget(center);
    previewWin = new ImageWindow(QStringLiteral("batch_preview"), previewStack);
    previewWin->setObjectName(QStringLiteral("BatchPreviewImageWindow"));
    previewWin->setEmbeddedPreviewMode(true);
    previewWin->setFullStatusVisible(false, false);
    rgbPreviewWidget = new ScaledRgbPreviewWidget(previewStack);
    previewStack->addWidget(previewWin);
    previewStack->addWidget(rgbPreviewWidget);
    previewStack->setCurrentWidget(previewWin);
    if (auto *c = previewWin->canvas()) {
        c->onFormatMeasurementCallout = [this](const proc::MeasurementItem &item) -> QString {
            if (item.id == roiMeasurementId_ && item.kind == proc::MeasurementKind::Rectangle && item.points.size() >= 2) {
                const QRect r = QRectF(item.points[0], item.points[1]).normalized().toAlignedRect();
                return QStringLiteral("ROI %1×%2").arg(r.width()).arg(r.height());
            }
            return {};
        };
        auto prevOnChanged = c->onMeasurementsChanged;
        c->onMeasurementsChanged = [this, prevOnChanged]() {
            if (prevOnChanged) prevOnChanged();
            syncRoiFromPreviewWindow();
        };
        auto prevCommitted = c->onMeasurementCommitted;
        c->onMeasurementCommitted = [this, prevCommitted](proc::MeasurementItem item) {
            if (prevCommitted) prevCommitted(item);
            if (item.kind == proc::MeasurementKind::Rectangle) {
                syncRoiFromPreviewWindow();
                if (roiDrawBtn && roiDrawBtn->isChecked()) {
                    tabs->setCurrentIndex(1);
                }
            }
        };
        auto prevModified = c->onMeasurementModified;
        c->onMeasurementModified = [this, prevModified](proc::MeasurementItem before, proc::MeasurementItem after) {
            if (prevModified) prevModified(before, after);
            if (after.kind == proc::MeasurementKind::Rectangle) {
                syncRoiFromPreviewWindow();
            }
        };
        auto prevToolChanged = c->onToolModeChanged;
        c->onToolModeChanged = [this, prevToolChanged](ImageCanvas::ToolMode mode) {
            if (prevToolChanged) prevToolChanged(mode);
            if (roiDrawBtn) {
                const QSignalBlocker br(roiDrawBtn);
                roiDrawBtn->setChecked(mode == ImageCanvas::ToolMode::Rectangle);
            }
        };
    }
    mid->addWidget(previewStack, 1);

    info->setWordWrap(true);
    info->setContentsMargins(8, 2, 8, 2);
    mid->addWidget(info);

    view->addItems({t("Original (Native)", "原图（原生精度）"),
                    t("Processed / Group Result", "处理结果 / 组融合预览"),
                    t("Side-by-side Compare", "原图与结果对比")});
    roiDrawBtn = new QPushButton(t("Draw ROI", "框选裁剪 ROI"));
    IconManager::instance().bind(roiDrawBtn, QStringLiteral("crop"), 14);
    roiDrawBtn->setCheckable(true);
    roiDrawBtn->setAutoDefault(false);
    roiDrawBtn->setToolTip(t("Drag on the original image to draw or adjust the batch crop ROI rectangle",
                             "开启后在原图上直接拖动绘制或调整批量裁剪 ROI 矩形"));
    connect(roiDrawBtn, &QPushButton::toggled, this, [this](bool on) {
        if (!previewWin || !previewWin->canvas()) return;
        if (on && view->currentIndex() != 0) view->setCurrentIndex(0);
        previewWin->canvas()->setToolMode(on ? ImageCanvas::ToolMode::Rectangle : ImageCanvas::ToolMode::Pan);
    });
    mid->addLayout(line({view, roiDrawBtn, button(t("Refresh", "更新预览"), [this] { updatePreview(); })}));
    connect(view, &QComboBox::currentIndexChanged, this, [this](int idx) {
        if (idx != 0 && roiDrawBtn && roiDrawBtn->isChecked())
            roiDrawBtn->setChecked(false);
        updatePreview();
    });
    connect(files, &QListWidget::currentRowChanged, this, [this] { updatePreview(); });
    splitter->addWidget(center);

    // Right pane: 5 parameter tabs
    splitter->addWidget(tabs);
    tabs->setMinimumWidth(370);
    splitter->setChildrenCollapsible(false);
    splitter->setSizes({215, 515, 430});
    splitter->setStretchFactor(1, 1);


    buildParameterTabs();

    // Footer
    root->addLayout(line({new QLabel(t("Output", "输出目录")), dest, button(t("Browse…", "浏览…"), [this] {
        auto dir = QFileDialog::getExistingDirectory(this);
        if (!dir.isEmpty()) dest->setText(dir);
    })}));
    dest->setText(AppSettings::instance().exportDirectory());
    dest->setPlaceholderText(t("Choose a separate folder for results", "选择独立结果目录"));

    resourceLabel->setWordWrap(false);
    updateResourceTelemetry();
    root->addWidget(resourceLabel);

    status->setWordWrap(true);
    status->setText(t("Ready", "就绪"));
    root->addWidget(status);

    root->addLayout(line({progress,
                          start = button(t("Start", "开始"), [this] { run(plan()); }),
                          pause = button(t("Pause", "暂停"),
                                         [this] {
                                             if (control) {
                                                 control->pause = !control->pause;
                                                 pause->setText(control->pause ? t("Resume", "继续")
                                                                               : t("Pause", "暂停"));
                                             }
                                         }),
                          stop = button(t("Cancel", "取消"), [this] {
                              if (control) control->cancel = true;
                          })}));
    pause->setEnabled(false);
    stop->setEnabled(false);
    progress->setValue(0);

    previewDebounce.setSingleShot(true);
    connect(&previewDebounce, &QTimer::timeout, this, [this] {
        if (view->currentIndex() != 0) updatePreview();
    });

    connect(&refresh, &QTimer::timeout, this, [this] {
        if (!control) return;
        const int n = control->completed;
        const int total = control->total;
        progress->setRange(0, qMax(1, total));
        progress->setValue(n);
        const QString stage = control->stage == 1   ? t("Inspecting", "检查输入")
                              : control->stage == 2 ? t("Processing", "处理与统计")
                                                    : t("Encoding and verifying", "写入并校验");
        if (phase != control->stage) {
            phase = control->stage;
            stageClock.restart();
        }
        QString message = QStringLiteral("%1   %2 / %3   ·   %4 s")
                              .arg(stage)
                              .arg(n)
                              .arg(total)
                              .arg(clock.elapsed() / 1000);
        if (n > 0 && stageClock.elapsed() > 300) {
            const double rate = 1000.0 * n / stageClock.elapsed();
            message += t("   ·   %1 items/s   ·   ETA %2 s", "   ·   %1 项/秒   ·   剩余约 %2 秒")
                           .arg(rate, 0, 'f', 1)
                           .arg(qRound(qMax(0, total - n) / std::max(0.01, rate)));
        }
        status->setText(message);
        updateResourceTelemetry();
        if (hooks_.updateTask && activeShellTaskId_ > 0 && total > 0) {
            const int pct = std::clamp(int(std::round(100.0 * n / total)), 0, 100);
            hooks_.updateTask(activeShellTaskId_, pct, message);
        }
    });
    resize(1200, 760);
}

} // namespace detail

void showBatchStudio(QWidget *parent,
                     int tab,
                     const QStringList &files,
                     QRect roi,
                     BatchTaskHooks hooks) {
    auto *studio = parent ? dynamic_cast<detail::BatchStudioDialog *>(parent->findChild<QDialog *>(QStringLiteral("BatchStudio"))) : nullptr;
    if (!studio) {
        studio = new detail::BatchStudioDialog(parent);
        if (!parent) studio->setAttribute(Qt::WA_DeleteOnClose, true);
    }
    if (hooks.beginTask || hooks.openInMainWindow)
        studio->setTaskHooks(std::move(hooks));
    studio->openTab(tab, files);
    if (roi.isValid()) studio->adopt(roi);
}

void showBatchStudioWithPlan(QWidget *parent,
                             int tab,
                             const proc::BatchProcessingPlan &presetPlan,
                             BatchTaskHooks hooks) {
    auto *studio = parent ? dynamic_cast<detail::BatchStudioDialog *>(parent->findChild<QDialog *>(QStringLiteral("BatchStudio"))) : nullptr;
    if (!studio) {
        studio = new detail::BatchStudioDialog(parent);
        if (!parent) studio->setAttribute(Qt::WA_DeleteOnClose, true);
    }
    if (hooks.beginTask || hooks.openInMainWindow)
        studio->setTaskHooks(std::move(hooks));
    studio->openWithPlan(tab, presetPlan);
}

} // namespace ct
