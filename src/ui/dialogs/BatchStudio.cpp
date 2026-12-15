#include "BatchStudio.h"
#include "AppSettings.h"
#include "i18n/TranslatorLoader.h"
#include "imaging/ImageDocument.h"
#include "processing/BatchProcessing.h"
#include "ui/components/ImageCanvas.h"
#include "ui/theme/IconManager.h"
#include "ui/windows/ImageWindow.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCollator>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QDoubleSpinBox>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QGroupBox>
#include <QInputDialog>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMimeData>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPromise>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QSplitter>
#include <QTabWidget>
#include <QThreadPool>
#include <QTimer>
#include <QToolBar>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#ifdef _WIN32
#include <qt_windows.h>
#endif

namespace ct {
namespace {
using namespace proc;

QString translated(const QString &value) {
    return value.isEmpty() ? value : QCoreApplication::translate("CtDynamic", value.toUtf8().constData());
}

QString t(const char *en, const char *zh) {
    return i18n::activeLocale().startsWith("zh") ? QString::fromUtf8(zh) : QString::fromUtf8(en);
}

template <class Fn, class Done>
void background(QObject *owner, Fn fn, Done done) {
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

class MiniHistogramWidget final : public QWidget {
  public:
    std::array<int, 256> bins{};
    double minVal = 0.0, maxVal = 0.0, low = 0.0, high = 0.0;
    bool valid = false;

    explicit MiniHistogramWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setMinimumHeight(52);
        setMaximumHeight(64);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

    void setStats(const ConversionPreviewStats &s) {
        bins = s.histogram;
        minVal = s.minVal;
        maxVal = s.maxVal;
        low = s.low;
        high = s.high;
        valid = s.ok;
        update();
    }

    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), palette().base());
        p.setPen(palette().mid().color());
        p.drawRect(rect().adjusted(0, 0, -1, -1));
        if (!valid) {
            p.setPen(palette().placeholderText().color());
            p.drawText(rect(), Qt::AlignCenter,
                       t("Click 'Analyze conversion' to preview histogram", "点击「转换预检」查看直方图与量化误差"));
            return;
        }
        int peak = 1;
        for (int b : bins)
            peak = std::max(peak, b);
        const QRect inner = rect().adjusted(4, 4, -4, -4);
        const double logPeak = std::log1p(double(peak));
        const QColor barColor = palette().highlight().color();
        for (int i = 0; i < 256; ++i) {
            if (bins[static_cast<std::size_t>(i)] <= 0)
                continue;
            const double hNorm = std::log1p(double(bins[static_cast<std::size_t>(i)])) / logPeak;
            const int x0 = inner.left() + int(i * inner.width() / 256.0);
            const int x1 = std::max(x0 + 1, inner.left() + int((i + 1) * inner.width() / 256.0));
            const int h = std::max(1, int(std::round(hNorm * inner.height())));
            p.fillRect(QRect(x0, inner.bottom() - h + 1, x1 - x0, h), barColor);
        }
        if (maxVal > minVal) {
            auto xFor = [&](double v) {
                const double n = std::clamp((v - minVal) / (maxVal - minVal), 0.0, 1.0);
                return inner.left() + int(std::round(n * inner.width()));
            };
            p.setPen(QPen(QColor(220, 80, 60), 1.5, Qt::DashLine));
            p.drawLine(xFor(low), inner.top(), xFor(low), inner.bottom());
            p.drawLine(xFor(high), inner.top(), xFor(high), inner.bottom());
        }
    }
};

class ScaledRgbPreviewWidget final : public QWidget {
    QImage image_;
  public:
    explicit ScaledRgbPreviewWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setObjectName(QStringLiteral("BatchRgbPreviewWidget"));
        setMinimumSize(200, 200);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    }
    void setImage(const QImage &img) {
        image_ = img;
        update();
    }
    const QImage &image() const { return image_; }
  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), palette().color(QPalette::Window));
        if (image_.isNull())
            return;
        const QSizeF imgSize(image_.size());
        if (imgSize.isEmpty())
            return;
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        const QSizeF avail(rect().size());
        const QSizeF fitted = imgSize.scaled(avail, Qt::KeepAspectRatio);
        const QRectF target(
            (avail.width() - fitted.width()) * 0.5,
            (avail.height() - fitted.height()) * 0.5,
            fitted.width(),
            fitted.height());
        p.drawImage(target, image_);
    }
};

class Studio final : public QDialog {
    QLineEdit *fileFilterEdit = new QLineEdit;
    QListWidget *files = new QListWidget, *steps = new QListWidget;
    QStackedWidget *previewStack = nullptr;
    ImageWindow *previewWin = nullptr;
    ScaledRgbPreviewWidget *rgbPreviewWidget = nullptr;
    MiniHistogramWidget *histWidget = new MiniHistogramWidget;
    QTabWidget *tabs = new QTabWidget;
    QComboBox *ext = new QComboBox, *type = new QComboBox, *mapping = new QComboBox, *backend = new QComboBox,
              *combine = new QComboBox, *rawType = new QComboBox, *filters = new QComboBox,
              *view = new QComboBox, *oobMode = new QComboBox;
    QSpinBox *x, *y, *w, *h, *z0, *z1, *rw, *rh, *offset, *threads, *memBudgetSpin = nullptr, *quality, *groupSize, *window, *cols;
    QLineEdit *dest = new QLineEdit, *prefix = new QLineEdit, *suffix = new QLineEdit, *rule = new QLineEdit,
              *weights = new QLineEdit, *spacing = new QLineEdit("1, 1, 1"), *low = new QLineEdit("0"),
              *high = new QLineEdit("65535");
    QCheckBox *after, *split, *big, *rawBig, *manual, *relative;
    QCheckBox *forceRawCheck, *createJobFolderCheck, *preserveDirCheck, *addSeqNumCheck, *deidentifyCheck, *strictVerifyCheck, *verifyPixelsCheck = nullptr;

    // Registration / Stitching / HDR full batch controls
    QGroupBox *regBox = nullptr, *stitchBox = nullptr, *hdrBox = nullptr;
    QLineEdit *regFixedEdit = new QLineEdit;
    QComboBox *regTransformCombo = new QComboBox, *regMetricCombo = new QComboBox, *regOutputCombo = new QComboBox;
    QSpinBox *regItersSpin = nullptr, *regLevelsSpin = nullptr;
    QComboBox *stitch = new QComboBox, *stitchBlendCombo = new QComboBox;
    QDoubleSpinBox *stitchOverlapSpin = nullptr;
    QCheckBox *stitchGainCheck = nullptr, *stitchManualCheck = nullptr;
    QSpinBox *stitchStepXSpin = nullptr, *stitchStepYSpin = nullptr;
    QComboBox *hdrModeCombo = new QComboBox, *hdrToneCombo = new QComboBox;
    QDoubleSpinBox *hdrDarkSpin = nullptr, *hdrSatSpin = nullptr, *hdrGammaSpin = nullptr;

    QLabel *info = new QLabel, *status = new QLabel, *count = new QLabel, *convStatsLabel = new QLabel, *resourceLabel = new QLabel;
    QProgressBar *progress = new QProgressBar;
    QPushButton *start = nullptr, *pause = nullptr, *stop = nullptr, *retry = nullptr, *retryFailed = nullptr,
                *folder = nullptr, *openResultBtn = nullptr, *failDetailsBtn = nullptr, *roiDrawBtn = nullptr;
    std::shared_ptr<BatchControl> control;
    BatchTaskHooks hooks_;
    int activeShellTaskId_ = 0;
    QElapsedTimer clock, stageClock;
    int phase = 0;
    QTimer refresh, previewDebounce;
    int version = 0, scan = 0;
    QHash<QString, QRect> groupRegions;
    BatchJobReport last;
    BatchProcessingPlan previous;
    QSize reference;
    QSet<QString> existing;
    std::uint64_t roiMeasurementId_ = 0;
    bool syncingRoi_ = false;
    bool telemetryInFlight_ = false;
    int detectGen_ = 0;

    QFormLayout *page(QString title) {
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
    template <class Fn>
    QPushButton *button(QString text, Fn fn) {
        auto *btn = new QPushButton(text);
        btn->setAutoDefault(false);
        connect(btn, &QPushButton::clicked, this, fn);
        return btn;
    }

    QString itemPath(const QListWidgetItem *item) const {
        if (!item) return {};
        const QString p = item->data(Qt::UserRole + 2).toString();
        return p.isEmpty() ? item->toolTip() : p;
    }

    QString currentFilePath() const { return itemPath(files->currentItem()); }

    void updateCountLabel() {
        int checked = 0;
        for (int i = 0; i < files->count(); ++i) {
            if (files->item(i)->checkState() == Qt::Checked) ++checked;
        }
        count->setText(t("Inputs · %1 (%2 checked)", "共 %1 项（已选 %2）").arg(files->count()).arg(checked));
    }

    void applyFileFilter(const QString &filterText) {
        const QString needle = filterText.trimmed();
        for (int i = 0; i < files->count(); ++i) {
            auto *item = files->item(i);
            const bool match = needle.isEmpty() ||
                               item->text().contains(needle, Qt::CaseInsensitive) ||
                               itemPath(item).contains(needle, Qt::CaseInsensitive);
            item->setHidden(!match);
        }
    }

    void updateResourceTelemetry() {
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

    void updateCombinePanels() {
        const auto c = Combine(combine->currentIndex());
        if (regBox) regBox->setVisible(c == Combine::Register);
        if (stitchBox) stitchBox->setVisible(c == Combine::Stitch);
        if (hdrBox) hdrBox->setVisible(c == Combine::Hdr);
    }

    void types() {
        auto id = type->currentData().toInt();
        type->clear();
        type->addItem(t("Source", "保持原类型"), -1);
        for (int i = 0; i < 9; ++i)
            if (io::ImageCodecRegistry::supports(ext->currentText(), io::RawPixelType(i)))
                type->addItem(io::pixelInfo(io::RawPixelType(i)).name, i);
        type->setCurrentIndex(qMax(0, type->findData(id)));
        const QString e = ext->currentText().toLower();
        const bool isDcm = (e == QStringLiteral("dcm") || e == QStringLiteral("ima") || e == QStringLiteral("dicom"));
        if (deidentifyCheck)
            deidentifyCheck->setEnabled(isDcm);
    }

    void setRegion(QRect r) {
        const QSignalBlocker bx(x), by(y), bw(w), bh(h);
        x->setValue(r.x());
        y->setValue(r.y());
        w->setValue(r.width());
        h->setValue(r.height());
        syncRoiToPreviewWindow();
    }
    QRect region() const { return {x->value(), y->value(), w->value(), h->value()}; }

    void syncRoiToPreviewWindow() {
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

    void syncRoiFromPreviewWindow() {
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

    void addStep(const ProcessingRecipeStep &s) {
        auto *item = new QListWidgetItem(s.displayName.isEmpty() ? s.algorithmId : s.displayName, steps);
        item->setData(Qt::UserRole, s.algorithmId);
        item->setData(Qt::UserRole + 1, s.params);
        item->setCheckState(s.enabled ? Qt::Checked : Qt::Unchecked);
        steps->setCurrentItem(item);
    }

    void parameters() {
        auto *item = steps->currentItem();
        if (!item) return;
        const QString algId = item->data(Qt::UserRole).toString();
        auto values = item->data(Qt::UserRole + 1).toMap();

        if (algId == QStringLiteral("display.map")) {
            QDialog dialog(this);
            dialog.setWindowTitle(item->text());
            auto *layout = new QFormLayout(&dialog);
            auto *autoBox = new QCheckBox;
            autoBox->setChecked(values.value(QStringLiteral("autoRange"), true).toBool());
            auto *wcSpin = new QDoubleSpinBox;
            wcSpin->setRange(-1e9, 1e9);
            wcSpin->setDecimals(2);
            wcSpin->setValue(values.value(QStringLiteral("windowCenter"), 32768.0).toDouble());
            auto *wwSpin = new QDoubleSpinBox;
            wwSpin->setRange(1e-6, 1e9);
            wwSpin->setDecimals(2);
            wwSpin->setValue(values.value(QStringLiteral("windowWidth"), 65535.0).toDouble());
            auto *gammaSpin = new QDoubleSpinBox;
            gammaSpin->setRange(0.1, 5.0);
            gammaSpin->setSingleStep(0.1);
            gammaSpin->setDecimals(2);
            gammaSpin->setValue(values.value(QStringLiteral("gamma"), 1.0).toDouble());
            auto *invBox = new QCheckBox;
            invBox->setChecked(values.value(QStringLiteral("invert"), false).toBool());
            auto *lutCombo = new QComboBox;
            const QStringList luts = {"none", "hot", "jet", "bone", "viridis", "inferno", "turbo", "plasma", "magma", "cool"};
            for (const auto &l : luts) lutCombo->addItem(l, l);
            lutCombo->setCurrentIndex(qMax(0, lutCombo->findData(values.value(QStringLiteral("pseudocolor"), QStringLiteral("none")).toString())));

            layout->addRow(t("Auto range (min..max)", "自动适配范围"), autoBox);
            layout->addRow(t("Window center (L)", "窗位 (L)"), wcSpin);
            layout->addRow(t("Window width (W)", "窗宽 (W)"), wwSpin);
            layout->addRow(t("Gamma", "Gamma"), gammaSpin);
            layout->addRow(t("Invert", "反相"), invBox);
            layout->addRow(t("Pseudocolor LUT", "伪彩色表"), lutCombo);
            auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
            layout->addRow(buttons);
            connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
            connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
            if (dialog.exec()) {
                values[QStringLiteral("autoRange")] = autoBox->isChecked();
                values[QStringLiteral("windowCenter")] = wcSpin->value();
                values[QStringLiteral("windowWidth")] = wwSpin->value();
                values[QStringLiteral("gamma")] = gammaSpin->value();
                values[QStringLiteral("invert")] = invBox->isChecked();
                values[QStringLiteral("pseudocolor")] = lutCombo->currentData().toString();
                item->setData(Qt::UserRole + 1, values);
                schedulePreview();
            }
            return;
        }

        auto alg = ImageFilterRegistry::instance().find(algId);
        if (!alg) return;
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
                    if (!file.isEmpty()) edit->setText(file);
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
        if (dialog.exec()) {
            item->setData(Qt::UserRole + 1, values);
            schedulePreview();
        }
    }

    BatchProcessingPlan plan(bool collect = true) const {
        BatchProcessingPlan p;
        if (collect) {
            for (int i = 0; i < files->count(); ++i) {
                auto *item = files->item(i);
                if (item->checkState() != Qt::Checked) continue;
                const QString filePath = itemPath(item);
                p.inputs << filePath;
                auto name = item->data(Qt::UserRole).toString();
                if (!name.isEmpty()) p.groups.insert(filePath, name);
            }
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
        p.memoryBudgetPercent = memBudgetSpin ? memBudgetSpin->value() : 75;
        p.roi = region();
        p.outOfBounds = OutOfBoundsMode(oobMode->currentIndex());
        p.clip = (p.outOfBounds == OutOfBoundsMode::Clip);
        p.cropLast = after->isChecked();
        p.groupRegions = groupRegions;
        p.bigEndian = big->isChecked();
        p.forceRawInput = forceRawCheck->isChecked();
        p.createJobFolder = createJobFolderCheck->isChecked();
        p.preserveDirectoryStructure = preserveDirCheck->isChecked();
        p.addSequenceNumber = addSeqNumCheck->isChecked();
        p.deidentifyDicom = deidentifyCheck->isChecked();
        p.strictCudaVerify = strictVerifyCheck->isChecked();
        p.verifyPixels = verifyPixelsCheck && verifyPixelsCheck->isChecked();
        p.raw = {rw->value(), rh->value(), io::RawPixelType(rawType->currentIndex()), rawBig->isChecked(),
                 offset->value()};
        p.combine = Combine(combine->currentIndex());
        p.groupSize = groupSize->value();
        p.groupPattern = rule->text();
        p.firstZ = z0->value();
        p.lastZ = z1->value();
        p.split = split->isChecked();
        if (relative->isChecked()) p.proportionalBase = reference;
        p.manualGeometry = manual->isChecked();
        const auto parts = spacing->text().split(',');
        for (int i = 0; i < 3; ++i) p.spacing[i] = parts.value(i).toDouble();
        for (auto &part : weights->text().split(',', Qt::SkipEmptyParts))
            p.exposures.push_back(part.toDouble());
        p.stitchMode = stitch->currentIndex();
        p.stitchBlendMode = stitchBlendCombo->currentIndex();
        p.columns = cols->value();
        p.stitchOverlapRatio = stitchOverlapSpin->value() * 0.01;
        p.stitchGainComp = stitchGainCheck->isChecked();
        p.stitchUseManualStep = stitchManualCheck->isChecked();
        p.stitchManualStepX = stitchStepXSpin->value();
        p.stitchManualStepY = stitchStepYSpin->value();
        p.window = window->value();
        p.fixedReferencePath = regFixedEdit->text().trimmed();
        p.regTransform = regTransformCombo->currentIndex();
        p.regMetric = regMetricCombo->currentIndex();
        p.regMaxIterations = regItersSpin->value();
        p.regPyramidLevels = regLevelsSpin->value();
        p.regOutputMode = regOutputCombo->currentIndex();
        p.hdrMode = hdrModeCombo->currentIndex();
        p.hdrToneCurve = hdrToneCombo->currentIndex();
        p.hdrDarkFloor = hdrDarkSpin->value();
        p.hdrSatCeil = hdrSatSpin->value();
        p.hdrToneGamma = hdrGammaSpin->value();
        p.recipe.name = QStringLiteral("Batch");
        for (int i = 0; i < steps->count(); ++i) {
            auto *s = steps->item(i);
            p.recipe.steps.push_back({s->data(Qt::UserRole).toString(), s->text(),
                                      s->data(Qt::UserRole + 1).toMap(), s->checkState() == Qt::Checked});
        }
        return p;
    }

    QStringList previewGroupPaths() const {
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

    void schedulePreview() {
        previewDebounce.start(180);
    }

    void updatePreview() {
        const int token = ++version;
        const QString path = currentFilePath();
        if (path.isEmpty()) {
            if (previewWin && previewWin->canvas()) previewWin->canvas()->clear();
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

    void analyzeConversion() {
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

    void checkOutOfBoundsFiles() {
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

    void runSmartDetectRaw(const QString &explicitSample = {}) {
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

    void showFailureDetailsDialog() {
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

    void append(const QStringList &items, const QHash<QString, QString> &groups = {}) {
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

    void clear() {
        ++scan;
        files->clear();
        existing.clear();
        updateCountLabel();
        groupRegions.clear();
        reference = {};
    }

    void applyPlanToUi(const BatchProcessingPlan &p, bool replaceInputs = true) {
        if (replaceInputs) {
            clear();
            steps->clear();
        }
        if (!p.directory.isEmpty()) dest->setText(p.directory);
        if (ext->findText(p.extension) >= 0) ext->setCurrentText(p.extension);
        type->setCurrentIndex(qMax(0, type->findData(p.target)));
        mapping->setCurrentIndex(std::clamp(int(p.mapping), 0, 3));
        backend->setCurrentIndex(std::clamp(int(p.backend), 0, 2));
        prefix->setText(p.prefix);
        suffix->setText(p.suffix);
        quality->setValue(std::clamp(p.quality, 1, 100));
        low->setText(QString::number(p.low, 'g', 17));
        high->setText(QString::number(p.high, 'g', 17));
        threads->setValue(std::clamp(p.workers, 0, threads->maximum()));
        if (memBudgetSpin) memBudgetSpin->setValue(std::clamp(p.memoryBudgetPercent, 10, 90));
        setRegion(p.roi);
        oobMode->setCurrentIndex(int(p.effectiveOutOfBoundsMode()));
        after->setChecked(p.cropLast);
        groupRegions = p.groupRegions;
        big->setChecked(p.bigEndian);
        forceRawCheck->setChecked(p.forceRawInput);
        createJobFolderCheck->setChecked(p.createJobFolder);
        preserveDirCheck->setChecked(p.preserveDirectoryStructure);
        addSeqNumCheck->setChecked(p.addSequenceNumber);
        deidentifyCheck->setChecked(p.deidentifyDicom);
        strictVerifyCheck->setChecked(p.strictCudaVerify);
        if (verifyPixelsCheck) verifyPixelsCheck->setChecked(p.verifyPixels);
        if (p.raw.width > 0) rw->setValue(p.raw.width);
        if (p.raw.height > 0) rh->setValue(p.raw.height);
        offset->setValue(std::max(0, p.raw.headerBytes));
        rawType->setCurrentIndex(std::clamp(int(p.raw.pixelType), 0, 8));
        rawBig->setChecked(p.raw.bigEndian);
        combine->setCurrentIndex(std::clamp(int(p.combine), 0, 7));
        groupSize->setValue(std::max(0, p.groupSize));
        rule->setText(p.groupPattern);
        z0->setValue(std::max(0, p.firstZ));
        z1->setValue(p.lastZ);
        split->setChecked(p.split);
        reference = p.proportionalBase;
        relative->setChecked(!reference.isEmpty());
        manual->setChecked(p.manualGeometry);
        QStringList parts;
        for (double n : p.spacing) parts << QString::number(n, 'g', 17);
        spacing->setText(parts.join(QStringLiteral(", ")));
        parts.clear();
        for (double n : p.exposures) parts << QString::number(n, 'g', 17);
        weights->setText(parts.join(QStringLiteral(", ")));
        stitch->setCurrentIndex(std::clamp(p.stitchMode, 0, 4));
        stitchBlendCombo->setCurrentIndex(std::clamp(p.stitchBlendMode, 0, 1));
        cols->setValue(std::clamp(p.columns, 1, 200));
        stitchOverlapSpin->setValue(std::clamp(p.stitchOverlapRatio * 100.0, 5.0, 80.0));
        stitchGainCheck->setChecked(p.stitchGainComp);
        stitchManualCheck->setChecked(p.stitchUseManualStep);
        stitchStepXSpin->setValue(p.stitchManualStepX);
        stitchStepYSpin->setValue(p.stitchManualStepY);
        window->setValue(std::clamp(p.window, 1, 256));
        regFixedEdit->setText(p.fixedReferencePath);
        regTransformCombo->setCurrentIndex(std::clamp(p.regTransform, 0, 3));
        regMetricCombo->setCurrentIndex(std::clamp(p.regMetric, 0, 1));
        regItersSpin->setValue(std::clamp(p.regMaxIterations, 10, 1000));
        regLevelsSpin->setValue(std::clamp(p.regPyramidLevels, 1, 5));
        regOutputCombo->setCurrentIndex(std::clamp(p.regOutputMode, 0, 3));
        hdrModeCombo->setCurrentIndex(std::clamp(p.hdrMode, 0, 1));
        hdrToneCombo->setCurrentIndex(std::clamp(p.hdrToneCurve, 0, 3));
        hdrDarkSpin->setValue(std::clamp(p.hdrDarkFloor, 0.0, 0.5));
        hdrSatSpin->setValue(std::clamp(p.hdrSatCeil, 0.5, 1.0));
        hdrGammaSpin->setValue(std::clamp(p.hdrToneGamma, 0.2, 4.0));
        for (const auto &s : p.recipe.steps) addStep(s);
        if (!p.inputs.isEmpty()) append(p.inputs, p.groups);
        updateCombinePanels();
    }

    void load(bool recover = false) {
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

    QString firstWrittenOutputPath() const {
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

  public:
    void setTaskHooks(BatchTaskHooks hooks) { hooks_ = std::move(hooks); }
    void adopt(QRect r) { setRegion(r); }

    void openWithPlan(int tabIndex, const BatchProcessingPlan &preset) {
        tabs->setCurrentIndex(tabIndex);
        applyPlanToUi(preset, /*replaceInputs=*/!preset.inputs.isEmpty());
        show();
        raise();
        activateWindow();
        updateResourceTelemetry();
        updatePreview();
    }

    void openTab(int index, const QStringList &inputs) {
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

    void dragEnterEvent(QDragEnterEvent *e) override {
        if (e->mimeData()->hasUrls()) e->acceptProposedAction();
    }
    void dropEvent(QDropEvent *e) override {
        QStringList items;
        for (const auto &u : e->mimeData()->urls())
            if (u.isLocalFile()) items << u.toLocalFile();
        openTab(tabs->currentIndex(), items);
        e->acceptProposedAction();
    }
    ~Studio() override {
        refresh.stop();
        previewDebounce.stop();
        if (control) control->cancel = true;
        if (hooks_.finishTask && activeShellTaskId_ > 0) {
            hooks_.finishTask(activeShellTaskId_);
            activeShellTaskId_ = 0;
        }
    }

    explicit Studio(QWidget *parent) : QDialog(parent) {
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

        // Tab 0: Convert
        auto *output = page(t("Convert", "转换"));
        deidentifyCheck = new QCheckBox(t("DICOM de-identification", "DICOM 去标识化"));
        ext->addItems(io::ImageCodecRegistry::extensions());
        ext->setCurrentText(QStringLiteral("tif"));
        connect(ext, &QComboBox::currentIndexChanged, this, [this] { types(); });
        types();
        type->setCurrentIndex(0);
        output->addRow(t("Format", "输出格式"), ext);
        output->addRow(t("Pixel type", "像素类型"), type);
        mapping->addItems({t("Shared range", "整批统一映射"), t("Per slice", "逐张自动映射"),
                           t("Custom", "自定义范围"), t("Round and clamp", "保留数值并限幅")});
        output->addRow(t("Mapping", "数值映射"), mapping);
        output->addRow(t("Low / High", "下限 / 上限"), line({low, high}));
        auto updateMappingInputs = [this] {
            low->setEnabled(mapping->currentIndex() == 2);
            high->setEnabled(low->isEnabled());
        };
        connect(mapping, &QComboBox::currentIndexChanged, this, updateMappingInputs);
        updateMappingInputs();

        output->addRow(histWidget);
        convStatsLabel->setWordWrap(true);
        output->addRow(convStatsLabel);
        output->addRow(button(t("Analyze conversion (histogram && error)", "转换预检（直方图与量化误差）"),
                              [this] { analyzeConversion(); }));

        auto *note = new QLabel(t("Reducing bit depth is not strictly reversible. A mapping report is saved.",
                                  "降低位深不可完全逆转，任务目录将保存完整映射参数与报告。"));
        note->setWordWrap(true);
        output->addRow(note);
        output->addRow(t("Prefix / suffix", "前缀 / 后缀"), line({prefix, suffix}));
        output->addRow(t("JPEG quality", "JPEG 质量"), quality = spin(95, 1, 100));
        output->addRow(createJobFolderCheck = new QCheckBox(t("Create timestamped job folder", "创建独立任务目录（CTStudio_时间）")));
        createJobFolderCheck->setChecked(true);
        output->addRow(preserveDirCheck = new QCheckBox(t("Preserve source directory structure", "保留源目录结构")));
        output->addRow(addSeqNumCheck = new QCheckBox(t("Add sequence number prefix", "文件名前添加顺序编号")));
        output->addRow(deidentifyCheck);
        output->addRow(big = new QCheckBox(t("Big-endian RAW output", "RAW 输出大端字节序")));

        auto &settings = AppSettings::instance();
        output->addRow(forceRawCheck = new QCheckBox(t("Custom RAW mode (e.g. .rvct / .bin)", "自定义 RAW 模式（如 .rvct / .bin）")));
        output->addRow(t("RAW input W / H", "RAW 输入宽高"),
                       line({rw = spin(settings.lastRawWidth(), 1),
                             rh = spin(settings.lastRawHeight(), 1),
                             button(t("Detect", "智能推断"), [this] { runSmartDetectRaw(); })}));
        for (int i = 0; i < 9; ++i)
            rawType->addItem(io::pixelInfo(io::RawPixelType(i)).name);
        rawType->setCurrentIndex(settings.lastRawPixelType());
        output->addRow(t("RAW input type", "RAW 输入类型"), rawType);
        output->addRow(t("Header bytes", "头偏移字节"),
                       offset = spin(settings.lastRawHeaderBytes(), 0, INT_MAX));
        output->addRow(rawBig = new QCheckBox(t("Big-endian RAW input", "RAW 输入大端字节序")));
        rawBig->setChecked(settings.lastRawBigEndian());

        // Tab 1: Crop
        auto *crop = page(t("Crop", "裁剪"));
        auto *hint = new QLabel(t("Enable 'Draw ROI' below the preview window to drag a crop box directly on the image.",
                                  "点击预览下方「框选裁剪 ROI」即可在原图上直接拖动绘制/调整裁剪框，与坐标实时双向同步。"));
        hint->setWordWrap(true);
        crop->addRow(hint);
        crop->addRow(QStringLiteral("X / Y"), line({x = spin(), y = spin()}));
        crop->addRow(t("W / H", "宽 / 高"), line({w = spin(), h = spin()}));
        crop->addRow(t("Z range", "Z 起止"), line({z0 = spin(), z1 = spin(-1, -1)}));
        z1->setSpecialValueText(t("End", "末层"));
        oobMode->addItems({t("Reject out-of-bounds (default)", "阻止越界裁剪（默认）"),
                           t("Auto-clip to image bounds", "自动裁边至图像范围"),
                           t("Skip out-of-bounds files", "跳过越界文件")});
        crop->addRow(t("Out-of-bounds", "越界处理"), oobMode);
        crop->addRow(button(t("Pre-check out-of-bounds files", "预检越界文件（标红提示）"),
                            [this] { checkOutOfBoundsFiles(); }));
        crop->addRow(after = new QCheckBox(t("Crop after filters", "处理后裁剪")));
        crop->addRow(relative = new QCheckBox(t("Scale with image size", "按原图比例适配")));
        connect(relative, &QCheckBox::toggled, this, [this](bool on) {
            if (on && previewWin && previewWin->canvas())
                reference = previewWin->canvas()->imageSize();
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
        for (auto *box : {x, y, w, h}) {
            connect(box, &QSpinBox::valueChanged, this, [this] { syncRoiToPreviewWindow(); });
        }

        // Tab 2: Filters
        auto *alg = page(t("Filters", "处理"));
        filters->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        auto addFilterItem = [&](const QString &iconName, const QString &label, const QString &id) {
            const int row = filters->count();
            filters->addItem(IconManager::instance().icon(iconName, 16), label, id);
            filters->setItemData(row, iconName, Qt::UserRole + 10);
        };
        for (auto &a : ImageFilterRegistry::instance().all()) {
            if (!a->isTemporalMultiFrame()) {
                addFilterItem(a->iconName(), translated(a->displayName()), a->id());
            }
        }
        addFilterItem(QStringLiteral("arrow_reset"), t("Rotate 90°", "旋转 90°"), QStringLiteral("rotate90"));
        addFilterItem(QStringLiteral("color"),
                      t("Display Mapping (W/L, Gamma, Pseudocolor)", "显示映射导出（窗宽窗位/Gamma/伪彩色）"),
                      QStringLiteral("display.map"));
        connect(&IconManager::instance(), &IconManager::iconsChanged, this, [this] {
            for (int r = 0; r < filters->count(); ++r) {
                const QString ic = filters->itemData(r, Qt::UserRole + 10).toString();
                if (!ic.isEmpty()) filters->setItemIcon(r, IconManager::instance().icon(ic, 16));
            }
        });
        alg->addRow(filters);
        alg->addRow(line({button(t("Add step", "添加步骤"),
                                 [this] {
                                     auto id = filters->currentData().toString();
                                     QVariantMap values;
                                     if (id == QStringLiteral("display.map")) {
                                         values[QStringLiteral("autoRange")] = true;
                                         values[QStringLiteral("windowCenter")] = 32768.0;
                                         values[QStringLiteral("windowWidth")] = 65535.0;
                                         values[QStringLiteral("gamma")] = 1.0;
                                         values[QStringLiteral("invert")] = false;
                                         values[QStringLiteral("pseudocolor")] = QStringLiteral("none");
                                     } else {
                                         auto a = ImageFilterRegistry::instance().find(id);
                                         values = a ? a->defaultParameters() : QVariantMap{};
                                         auto defaults = AppSettings::instance().filterDefaults(id);
                                         for (auto it = defaults.cbegin(); it != defaults.cend(); ++it)
                                             values[it.key()] = it.value();
                                     }
                                     addStep({id, filters->currentText(), values});
                                     schedulePreview();
                                 }),
                          button(t("Import recipe", "导入配方"), [this] {
                              auto path = QFileDialog::getOpenFileName(this, {}, {}, QStringLiteral("JSON (*.json)"));
                              ProcessingRecipePreset recipe;
                              QString error;
                              if (!path.isEmpty() && ProcessingPresetStore::instance().importRecipeFromFile(
                                                         path, &recipe, &error)) {
                                  for (auto &s : recipe.steps) addStep(s);
                                  schedulePreview();
                              } else {
                                  status->setText(error);
                              }
                          })}));
        steps->setDragDropMode(QAbstractItemView::InternalMove);
        steps->setMinimumHeight(130);
        alg->addRow(steps);
        connect(steps, &QListWidget::itemDoubleClicked, this, [this] { parameters(); });
        connect(steps, &QListWidget::itemChanged, this, [this](QListWidgetItem *) { schedulePreview(); });
        alg->addRow(line({button(t("Parameters", "编辑参数"), [this] { parameters(); }),
                          button(t("Remove", "移除"), [this] {
                              delete steps->takeItem(steps->currentRow());
                              schedulePreview();
                          })}));
        alg->addRow(new QLabel(t("Drag to reorder. Uncheck to skip.", "拖动排序，取消勾选可跳过步骤。")));

        // Tab 3: Series & Multi-Image (Registration / Stitching / HDR full options!)
        auto *series = page(t("Series", "序列与多图"));
        combine->addItems({t("Separate", "独立输出"),
                           t("Merge volume", "合并体数据"),
                           t("Average", "帧平均"),
                           t("Sliding average", "滑动平均"),
                           t("Recursive", "递归滤波"),
                           t("Stitch", "批量图像拼接"),
                           t("HDR fusion", "批量 HDR 融合"),
                           t("Register (ITK)", "批量图像配准 (ITK)")});
        series->addRow(t("Mode", "处理模式"), combine);
        series->addRow(split = new QCheckBox(t("Read all slices", "读取全部切片")));
        series->addRow(t("Group size", "每组张数"), groupSize = spin());
        groupSize->setSpecialValueText(t("Automatic (by folder/series)", "自动（按目录或序列）"));
        series->addRow(t("Filename regex", "文件名分组正则"), rule);
        series->addRow(manual = new QCheckBox(t("Use identity axes and zero origin", "指定单位方向和零原点")));
        series->addRow(t("Spacing XYZ (mm)", "间距 XYZ (mm)"), spacing);
        series->addRow(t("Sliding window", "滑动窗口"), window = spin(4, 1, 256));

        // Registration sub-panel
        regBox = new QGroupBox(t("ITK Registration Options", "批量图像配准参数 (ITK)"));
        auto *rf = new QFormLayout(regBox);
        regFixedEdit->setPlaceholderText(t("Empty = align to 1st image of each group", "留空 = 以每组首帧为基准"));
        rf->addRow(t("Fixed reference", "固定基准图"),
                   line({regFixedEdit,
                         button(t("Browse", "选择"), [this] {
                             auto f = QFileDialog::getOpenFileName(this, t("Select fixed reference", "选择配准基准图"));
                             if (!f.isEmpty()) regFixedEdit->setText(f);
                         }),
                         button(t("Clear", "清空"), [this] { regFixedEdit->clear(); })}));
        regTransformCombo->addItems({t("Translation 2D", "二维平移 (Translation)"),
                                     t("Rigid Euler 2D", "二维刚体平移+旋转 (Rigid)"),
                                     t("Affine 2D", "二维仿射变换 (Affine)"),
                                     t("B-Spline Deformable", "B 样条非刚性形变 (B-Spline)")});
        regTransformCombo->setCurrentIndex(1);
        rf->addRow(t("Transform", "变换模型"), regTransformCombo);
        regMetricCombo->addItems({t("Mattes Mutual Info", "互信息 (Mattes MI)"),
                                  t("Mean Squares", "均方差 (Mean Squares)")});
        rf->addRow(t("Metric", "相似性测度"), regMetricCombo);
        regItersSpin = spin(120, 10, 1000);
        regLevelsSpin = spin(3, 1, 5);
        rf->addRow(t("Iterations / Levels", "迭代 / 金字塔层"), line({regItersSpin, regLevelsSpin}));
        regOutputCombo->addItems({t("Aligned image", "配准对齐灰度图"),
                                  t("Absolute difference", "绝对差异图 |Fixed - Aligned|"),
                                  t("Checkerboard", "棋盘格对比图"),
                                  t("Red-Cyan overlay (RGB)", "红青叠加对比图 (RGB)")});
        rf->addRow(t("Output type", "输出视图"), regOutputCombo);
        series->addRow(regBox);

        // Stitching sub-panel
        stitchBox = new QGroupBox(t("Batch Stitching Options", "批量图像拼接参数"));
        auto *sf = new QFormLayout(stitchBox);
        stitch->addItems({t("16-bit Horizontal", "16位横向拼接"),
                          t("16-bit Vertical", "16位纵向拼接"),
                          t("16-bit Grid", "16位网格拼接"),
                          t("OpenCV Scans", "OpenCV 扫描拼接"),
                          t("OpenCV Panorama", "OpenCV 全景拼接")});
        sf->addRow(t("Layout mode", "拼接模式"), stitch);
        stitchBlendCombo->addItems({t("Feather blend", "羽化融合 (Feather)"),
                                    t("Multi-band Laplacian", "多频带拉普拉斯融合")});
        stitchBlendCombo->setCurrentIndex(1);
        sf->addRow(t("Blend mode", "接缝融合"), stitchBlendCombo);
        cols = spin(2, 1, 200);
        stitchOverlapSpin = new QDoubleSpinBox;
        stitchOverlapSpin->setRange(5.0, 80.0);
        stitchOverlapSpin->setValue(25.0);
        stitchOverlapSpin->setSuffix(QStringLiteral(" %"));
        sf->addRow(t("Grid cols / Overlap", "网格列数 / 重叠率"), line({cols, stitchOverlapSpin}));
        stitchGainCheck = new QCheckBox(t("Exposure / gain compensation", "自动增益与曝光均衡"));
        stitchGainCheck->setChecked(true);
        sf->addRow(stitchGainCheck);
        stitchManualCheck = new QCheckBox(t("Use manual stage step (px)", "启用手动机械步距 (px)"));
        sf->addRow(stitchManualCheck);
        stitchStepXSpin = spin(0, -100000, 100000);
        stitchStepYSpin = spin(0, -100000, 100000);
        sf->addRow(t("Step X / Y (px)", "步距 X / Y"), line({stitchStepXSpin, stitchStepYSpin}));
        series->addRow(stitchBox);

        // HDR sub-panel
        hdrBox = new QGroupBox(t("Batch HDR Fusion Options", "批量 HDR 图像融合参数"));
        auto *hf = new QFormLayout(hdrBox);
        hdrModeCombo->addItems({t("Industrial 16-bit Linear", "16位工业线性加权融合"),
                                t("Mertens Exposure Fusion", "Mertens 多曝光融合")});
        hf->addRow(t("Fusion mode", "融合模式"), hdrModeCombo);
        hdrToneCombo->addItems({t("Linear", "线性映射"),
                                t("Log compress", "对数压缩 (Log)"),
                                t("Reinhard", "Reinhard 色调映射"),
                                t("Drago", "Drago 色调映射")});
        hdrToneCombo->setCurrentIndex(1);
        hf->addRow(t("Tone curve", "色调映射"), hdrToneCombo);
        weights->setPlaceholderText(t("Empty = auto 1, 2, 4… or enter comma list", "留空自动 1, 2, 4… 或手动填逗号序列"));
        hf->addRow(t("Exposures", "曝光权重序列"), weights);
        hdrDarkSpin = new QDoubleSpinBox;
        hdrDarkSpin->setRange(0.0, 0.5);
        hdrDarkSpin->setDecimals(3);
        hdrDarkSpin->setSingleStep(0.01);
        hdrDarkSpin->setValue(0.02);
        hdrSatSpin = new QDoubleSpinBox;
        hdrSatSpin->setRange(0.5, 1.0);
        hdrSatSpin->setDecimals(3);
        hdrSatSpin->setSingleStep(0.01);
        hdrSatSpin->setValue(0.96);
        hdrGammaSpin = new QDoubleSpinBox;
        hdrGammaSpin->setRange(0.2, 4.0);
        hdrGammaSpin->setDecimals(2);
        hdrGammaSpin->setSingleStep(0.1);
        hdrGammaSpin->setValue(1.0);
        hf->addRow(t("Dark / Sat / Gamma", "暗底 / 饱和 / γ"), line({hdrDarkSpin, hdrSatSpin, hdrGammaSpin}));
        series->addRow(hdrBox);

        series->addRow(button(t("Preview current group result", "预览当前组配准/拼接/HDR 效果"), [this] {
            view->setCurrentIndex(1);
            updatePreview();
        }));
        connect(combine, &QComboBox::currentIndexChanged, this, [this] { updateCombinePanels(); });
        updateCombinePanels();

        // Tab 4: Tasks
        auto *jobs = page(t("Tasks", "任务"));
        backend->addItems({t("Auto", "自动"), QStringLiteral("CPU"), t("Prefer CUDA", "GPU 优先")});
        jobs->addRow(t("Backend", "计算后端"), backend);
        jobs->addRow(t("Workers", "工作线程"), threads = spin(0, 0, std::max(10, QThread::idealThreadCount())));
        threads->setSpecialValueText(t("Auto", "自动"));
        memBudgetSpin = spin(75, 10, 90);
        memBudgetSpin->setSuffix(QStringLiteral("%"));
        memBudgetSpin->setSingleStep(5);
        memBudgetSpin->setToolTip(t("Maximum physical RAM budget for batch processing (10%–90%, default 75%)",
                                    "批处理可占用的物理内存上限（10%～90%，默认 75%）"));
        jobs->addRow(t("Memory limit", "内存上限"), memBudgetSpin);
        verifyPixelsCheck = new QCheckBox(t("Write-time pixel readback verify", "写后逐像素回读校验"));
        verifyPixelsCheck->setToolTip(
            t("Default checks file size and format headers only for maximum speed. Enable to re-decode and verify every pixel after writing.",
              "默认仅校验返回码、文件大小与格式头以获得最高吞吐；勾选后会在写盘后重新解码并逐像素比对。"));
        jobs->addRow(verifyPixelsCheck);
        jobs->addRow(strictVerifyCheck = new QCheckBox(t("Strict GPU/CPU per-frame verify (debug)", "严格 GPU/CPU 逐帧核验（调试）")));
        jobs->addRow(line({
            folder = button(t("Open job folder", "打开任务目录"), [this] {
                QDesktopServices::openUrl(QUrl::fromLocalFile(last.folder));
            }),
            openResultBtn = button(t("Open first output", "在主窗口打开结果"), [this] {
                const QString outPath = firstWrittenOutputPath();
                if (!outPath.isEmpty() && hooks_.openInMainWindow)
                    hooks_.openInMainWindow(outPath);
            })
        }));
        jobs->addRow(button(t("Load interrupted plan", "加载中断任务 plan.json"), [this] {
            if (!control) load(true);
        }));
        jobs->addRow(line({
            retry = button(t("Resume job", "恢复任务"), [this] {
                auto resume = plan();
                resume.recoverFrom = previous.recoverFrom;
                run(resume);
            }),
            retryFailed = button(t("Retry failed only", "仅重试失败项"), [this] {
                QStringList failedInputs;
                for (const auto &entry : last.entries) {
                    const auto o = entry.toObject();
                    if (o.contains(QStringLiteral("error")) && !o[QStringLiteral("skipped")].toBool()) {
                        const QString inp = o[QStringLiteral("input")].toString();
                        if (!inp.isEmpty()) failedInputs << inp;
                    }
                }
                if (failedInputs.isEmpty()) return;
                auto retryPlan = plan();
                retryPlan.retryOnlyInputs = failedInputs;
                run(retryPlan);
            })
        }));
        jobs->addRow(failDetailsBtn = button(t("Inspect failure details", "查看失败详情"), [this] {
            showFailureDetailsDialog();
        }));
        retry->setEnabled(false);
        retryFailed->setEnabled(false);
        folder->setEnabled(false);
        openResultBtn->setEnabled(false);
        failDetailsBtn->setEnabled(false);

        // Footer
        root->addLayout(line({new QLabel(t("Output", "输出目录")), dest, button(t("Browse…", "浏览…"), [this] {
            auto dir = QFileDialog::getExistingDirectory(this);
            if (!dir.isEmpty()) dest->setText(dir);
        })}));
        dest->setText(settings.exportDirectory());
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
};

} // namespace

void showBatchStudio(QWidget *parent,
                     int tab,
                     const QStringList &files,
                     QRect roi,
                     BatchTaskHooks hooks) {
    auto *studio = parent ? dynamic_cast<Studio *>(parent->findChild<QDialog *>(QStringLiteral("BatchStudio"))) : nullptr;
    if (!studio) {
        studio = new Studio(parent);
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
    auto *studio = parent ? dynamic_cast<Studio *>(parent->findChild<QDialog *>(QStringLiteral("BatchStudio"))) : nullptr;
    if (!studio) {
        studio = new Studio(parent);
        if (!parent) studio->setAttribute(Qt::WA_DeleteOnClose, true);
    }
    if (hooks.beginTask || hooks.openInMainWindow)
        studio->setTaskHooks(std::move(hooks));
    studio->openWithPlan(tab, presetPlan);
}

} // namespace ct
