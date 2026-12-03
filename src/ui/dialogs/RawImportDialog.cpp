#include "ui/dialogs/RawImportDialog.h"

#include "AppSettings.h"
#include "imaging/ImageProcessingRuntime.h"
#include "ui/components/UiPrimitives.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPixmap>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ct {
namespace {

QImage autoStretchForPreview(const QImage &src) {
    if (src.isNull()) return {};
    if (src.format() == QImage::Format_Grayscale8) {
        return src;
    }
    if (src.format() != QImage::Format_Grayscale16) {
        return src.convertToFormat(QImage::Format_Grayscale8);
    }
    const int w = src.width();
    const int h = src.height();
    const int stepX = std::max(1, w / 256);
    const int stepY = std::max(1, h / 256);
    std::vector<quint16> samples;
    samples.reserve(static_cast<std::size_t>((w / stepX + 1) * (h / stepY + 1)));
    for (int y = 0; y < h; y += stepY) {
        const auto *line = reinterpret_cast<const quint16 *>(src.constScanLine(y));
        for (int x = 0; x < w; x += stepX) {
            samples.push_back(line[x]);
        }
    }
    if (samples.empty()) return {};
    std::sort(samples.begin(), samples.end());
    const quint16 lo = samples[samples.size() / 50];
    const quint16 hi = samples[std::min(samples.size() - 1, (samples.size() * 49) / 50)];
    const double span = (hi > lo) ? static_cast<double>(hi - lo) : 1.0;
    const double scale = 255.0 / span;

    const int outW = std::min(w, 256);
    const int outH = std::max(1, static_cast<int>(std::llround(static_cast<double>(h) * outW / std::max(1, w))));
    QImage out(outW, outH, QImage::Format_Grayscale8);
    for (int oy = 0; oy < outH; ++oy) {
        const int sy = std::min(h - 1, (oy * h) / outH);
        const auto *inLine = reinterpret_cast<const quint16 *>(src.constScanLine(sy));
        auto *outLine = out.scanLine(oy);
        for (int ox = 0; ox < outW; ++ox) {
            const int sx = std::min(w - 1, (ox * w) / outW);
            const double v = (static_cast<double>(inLine[sx]) - lo) * scale;
            outLine[ox] = static_cast<quint8>(std::clamp(std::lround(v), 0L, 255L));
        }
    }
    return out;
}

} // namespace

RawImportDialog::RawImportDialog(const QString &filePath, QWidget *parent)
    : QDialog(parent), filePath_(filePath) {
    const QFileInfo fi(filePath);
    fileSizeBytes_ = fi.size();
    setWindowTitle(QStringLiteral("自定义 / RAW 图像导入"));
    setMinimumWidth(680);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *fileLbl = new QLabel(
        QStringLiteral("文件：%1  (%2 字节)")
            .arg(fi.fileName())
            .arg(fileSizeBytes_),
        this);
    fileLbl->setWordWrap(true);
    fileLbl->setObjectName(QStringLiteral("PanelTitle"));
    root->addWidget(fileLbl);

    auto *body = new QHBoxLayout;
    body->setSpacing(16);

    auto *leftCol = new QVBoxLayout;
    leftCol->setSpacing(8);

    // Customer format presets row
    auto *presetRow = new QHBoxLayout;
    presetRow->setSpacing(6);
    presetCombo_ = new QComboBox(this);
    presetCombo_->setToolTip(QStringLiteral("选择已保存的客户自定义格式模板"));
    savePresetBtn_ = new QPushButton(QStringLiteral("保存预设"), this);
    savePresetBtn_->setProperty("variant", QStringLiteral("secondary"));
    delPresetBtn_ = new QPushButton(QStringLiteral("删除"), this);
    delPresetBtn_->setProperty("variant", QStringLiteral("secondary"));
    presetRow->addWidget(presetCombo_, 1);
    presetRow->addWidget(savePresetBtn_);
    presetRow->addWidget(delPresetBtn_);

    auto *form = new QFormLayout;
    ui::bindStandardLayout(form, false);
    form->addRow(QStringLiteral("客户格式预设"), presetRow);

    auto &s = AppSettings::instance();

    headerSpin_ = new QSpinBox(this);
    headerSpin_->setRange(0, 16777216);
    headerSpin_->setValue(s.lastRawHeaderBytes());
    headerSpin_->setSuffix(QStringLiteral(" B"));
    headerSpin_->setToolTip(QStringLiteral("修改跳过字节数后将优先从文件头解析图像宽高"));
    form->addRow(QStringLiteral("跳过字节数"), headerSpin_);

    typeCombo_ = new QComboBox(this);
    typeCombo_->addItem(QStringLiteral("8-bit 无符号 (UInt8)"),
                        static_cast<int>(io::RawPixelType::UInt8));
    typeCombo_->addItem(QStringLiteral("16-bit 无符号 (UInt16)"),
                        static_cast<int>(io::RawPixelType::UInt16));
    typeCombo_->addItem(QStringLiteral("16-bit 有符号 (Int16)"),
                        static_cast<int>(io::RawPixelType::Int16));
    typeCombo_->addItem(QStringLiteral("32-bit 浮点 (Float32)"),
                        static_cast<int>(io::RawPixelType::Float32));
    typeCombo_->setCurrentIndex(std::clamp(s.lastRawPixelType(), 0, 3));
    form->addRow(QStringLiteral("数据类型"), typeCombo_);

    bigEndianCheck_ = new QCheckBox(QStringLiteral("大端字节序 (Big-Endian / MSB)"), this);
    bigEndianCheck_->setChecked(s.lastRawBigEndian());
    form->addRow(QStringLiteral("字节序"), bigEndianCheck_);

    guessCombo_ = new QComboBox(this);
    guessCombo_->setToolTip(QStringLiteral("优先从文件头跳过字节中猜测的宽高候选"));
    form->addRow(QStringLiteral("头信息猜测"), guessCombo_);

    widthSpin_ = new QSpinBox(this);
    widthSpin_->setRange(1, 32768);
    widthSpin_->setValue(s.lastRawWidth());
    widthSpin_->setSuffix(QStringLiteral(" px"));
    form->addRow(QStringLiteral("图像宽度"), widthSpin_);

    heightSpin_ = new QSpinBox(this);
    heightSpin_->setRange(1, 32768);
    heightSpin_->setValue(s.lastRawHeight());
    heightSpin_->setSuffix(QStringLiteral(" px"));
    form->addRow(QStringLiteral("图像高度"), heightSpin_);

    sliceSpin_ = new QSpinBox(this);
    sliceSpin_->setRange(0, 65535);
    sliceSpin_->setValue(0);
    form->addRow(QStringLiteral("切片索引 (Z)"), sliceSpin_);

    spacingSpin_ = new QDoubleSpinBox(this);
    spacingSpin_->setRange(0.0, 10.0);
    spacingSpin_->setDecimals(5);
    spacingSpin_->setSingleStep(0.01);
    spacingSpin_->setValue(s.defaultPixelSpacingMm());
    spacingSpin_->setSuffix(QStringLiteral(" mm/px"));
    form->addRow(QStringLiteral("像素尺寸"), spacingSpin_);

    leftCol->addLayout(form);

    fitHintLabel_ = new QLabel(this);
    fitHintLabel_->setObjectName(QStringLiteral("PanelNote"));
    fitHintLabel_->setWordWrap(true);
    leftCol->addWidget(fitHintLabel_);
    leftCol->addStretch(1);

    // Right column: live thumbnail preview
    auto *previewFrame = new QFrame(this);
    previewFrame->setObjectName(QStringLiteral("SettingsCard"));
    auto *previewLay = new QVBoxLayout(previewFrame);
    previewLay->setContentsMargins(10, 10, 10, 10);
    previewLay->setSpacing(8);
    auto *prevHdr = new QLabel(QStringLiteral("实时预览"), previewFrame);
    prevHdr->setObjectName(QStringLiteral("PanelTitle"));
    previewLabel_ = new QLabel(QStringLiteral("等待有效参数…"), previewFrame);
    previewLabel_->setAlignment(Qt::AlignCenter);
    previewLabel_->setFixedSize(232, 232);
    previewLabel_->setStyleSheet(QStringLiteral("background: #101216; color: #E6EAF0; border: 1px solid #3D3D3D; border-radius: 4px;"));
    previewInfoLabel_ = new QLabel(previewFrame);
    previewInfoLabel_->setObjectName(QStringLiteral("PanelNote"));
    previewInfoLabel_->setWordWrap(true);
    previewLay->addWidget(prevHdr);
    previewLay->addWidget(previewLabel_, 0, Qt::AlignCenter);
    previewLay->addWidget(previewInfoLabel_);
    previewLay->addStretch(1);

    body->addLayout(leftCol, 1);
    body->addWidget(previewFrame, 0);
    root->addLayout(body, 1);

    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    if (auto *ok = buttons->button(QDialogButtonBox::Ok)) {
        okButton_ = ok;
        ok->setText(QStringLiteral("导入图像"));
        ok->setProperty("variant", QStringLiteral("primary"));
    }
    if (auto *cancel = buttons->button(QDialogButtonBox::Cancel)) {
        cancel->setText(QStringLiteral("取消"));
        cancel->setProperty("variant", QStringLiteral("secondary"));
    }
    root->addWidget(buttons);

    previewTimer_ = new QTimer(this);
    previewTimer_->setSingleShot(true);
    previewTimer_->setInterval(100);
    connect(previewTimer_, &QTimer::timeout, this, [this]() { updatePreview(); });

    loadPresets();

    connect(presetCombo_, &QComboBox::currentIndexChanged, this, [this](int idx) {
        if (idx > 0) applySelectedPreset();
    });
    connect(savePresetBtn_, &QPushButton::clicked, this, [this]() { saveCurrentAsPreset(); });
    connect(delPresetBtn_, &QPushButton::clicked, this, [this]() { deleteSelectedPreset(); });

    connect(headerSpin_, &QSpinBox::valueChanged, this, [this]() {
        runDimensionGuess(/*autoApplyTop=*/true);
        updateFileFitHint();
        schedulePreview();
    });
    connect(typeCombo_, &QComboBox::currentIndexChanged, this, [this]() {
        runDimensionGuess(/*autoApplyTop=*/true);
        updateFileFitHint();
        schedulePreview();
    });
    connect(bigEndianCheck_, &QCheckBox::toggled, this, [this]() {
        runDimensionGuess(/*autoApplyTop=*/true);
        updateFileFitHint();
        schedulePreview();
    });
    connect(guessCombo_, &QComboBox::currentIndexChanged, this, [this](int idx) {
        if (applyingGuess_ || idx < 0 || static_cast<std::size_t>(idx) >= candidates_.size()) return;
        const auto &c = candidates_[static_cast<std::size_t>(idx)];
        const QSignalBlocker bw(widthSpin_);
        const QSignalBlocker bh(heightSpin_);
        widthSpin_->setValue(c.width);
        heightSpin_->setValue(c.height);
        updateFileFitHint();
        schedulePreview();
    });
    connect(widthSpin_, &QSpinBox::valueChanged, this, [this]() {
        updateFileFitHint();
        schedulePreview();
    });
    connect(heightSpin_, &QSpinBox::valueChanged, this, [this]() {
        updateFileFitHint();
        schedulePreview();
    });
    connect(sliceSpin_, &QSpinBox::valueChanged, this, [this]() { schedulePreview(); });

    connect(buttons, &QDialogButtonBox::accepted, this, [this]() {
        auto &st = AppSettings::instance();
        st.setLastRawWidth(widthSpin_->value());
        st.setLastRawHeight(heightSpin_->value());
        st.setLastRawPixelType(typeCombo_->currentData().toInt());
        st.setLastRawBigEndian(bigEndianCheck_->isChecked());
        st.setLastRawHeaderBytes(headerSpin_->value());
        st.save();
        accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    runDimensionGuess(/*autoApplyTop=*/true);
    updateFileFitHint();
    previewInstanceId_ = imaging::ImageProcessingRuntime::allocateDocumentInstanceId();
    updatePreview();
}

RawImportDialog::~RawImportDialog() {
    ++previewReqGen_;
    if (previewInstanceId_ != 0) {
        imaging::ImageProcessingRuntime::instance().unregisterDocument(previewInstanceId_);
    }
}

io::RawImportOptions RawImportDialog::options() const {
    io::RawImportOptions opts;
    opts.width = widthSpin_->value();
    opts.height = heightSpin_->value();
    opts.pixelType = static_cast<io::RawPixelType>(typeCombo_->currentData().toInt());
    opts.bigEndian = bigEndianCheck_->isChecked();
    opts.headerBytes = headerSpin_->value();
    opts.sliceIndex = sliceSpin_->value();
    opts.pixelSpacingMm = spacingSpin_->value();
    return opts;
}

void RawImportDialog::loadPresets() {
    const QSignalBlocker block(presetCombo_);
    presetCombo_->clear();
    presetCombo_->addItem(QStringLiteral("— 选择已保存预设 —"));
    const QString rawJson = AppSettings::instance().customRawPresetsJson();
    if (rawJson.isEmpty()) return;
    const QJsonDocument doc = QJsonDocument::fromJson(rawJson.toUtf8());
    if (!doc.isArray()) return;
    for (const auto &v : doc.array()) {
        if (!v.isObject()) continue;
        const QJsonObject obj = v.toObject();
        const QString name = obj.value(QStringLiteral("name")).toString();
        if (!name.isEmpty()) {
            presetCombo_->addItem(name, obj);
        }
    }
}

void RawImportDialog::savePresets() {
    QJsonArray arr;
    for (int i = 1; i < presetCombo_->count(); ++i) {
        arr.append(presetCombo_->itemData(i).toJsonObject());
    }
    AppSettings::instance().setCustomRawPresetsJson(
        QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact)));
    AppSettings::instance().save();
}

void RawImportDialog::applySelectedPreset() {
    const int idx = presetCombo_->currentIndex();
    if (idx <= 0) return;
    const QJsonObject obj = presetCombo_->itemData(idx).toJsonObject();
    if (obj.isEmpty()) return;
    {
        const QSignalBlocker bh(headerSpin_);
        const QSignalBlocker bt(typeCombo_);
        const QSignalBlocker be(bigEndianCheck_);
        const QSignalBlocker bw(widthSpin_);
        const QSignalBlocker bht(heightSpin_);
        const QSignalBlocker bsp(spacingSpin_);
        headerSpin_->setValue(obj.value(QStringLiteral("headerBytes")).toInt(0));
        typeCombo_->setCurrentIndex(std::clamp(obj.value(QStringLiteral("pixelType")).toInt(1), 0, 3));
        bigEndianCheck_->setChecked(obj.value(QStringLiteral("bigEndian")).toBool(false));
        widthSpin_->setValue(std::max(1, obj.value(QStringLiteral("width")).toInt(1024)));
        heightSpin_->setValue(std::max(1, obj.value(QStringLiteral("height")).toInt(1024)));
        spacingSpin_->setValue(std::max(0.0, obj.value(QStringLiteral("pixelSpacingMm")).toDouble(0.0)));
    }
    runDimensionGuess(/*autoApplyTop=*/false);
    updateFileFitHint();
    schedulePreview();
}

void RawImportDialog::saveCurrentAsPreset() {
    bool ok = false;
    const QString name = QInputDialog::getText(
        this, QStringLiteral("保存客户格式预设"),
        QStringLiteral("预设名称（例如：客户A_HIS_100B）："),
        QLineEdit::Normal, QString(), &ok).trimmed();
    if (!ok || name.isEmpty()) return;

    QJsonObject obj;
    obj.insert(QStringLiteral("name"), name);
    obj.insert(QStringLiteral("headerBytes"), headerSpin_->value());
    obj.insert(QStringLiteral("pixelType"), typeCombo_->currentData().toInt());
    obj.insert(QStringLiteral("bigEndian"), bigEndianCheck_->isChecked());
    obj.insert(QStringLiteral("width"), widthSpin_->value());
    obj.insert(QStringLiteral("height"), heightSpin_->value());
    obj.insert(QStringLiteral("pixelSpacingMm"), spacingSpin_->value());

    const QSignalBlocker block(presetCombo_);
    int existing = -1;
    for (int i = 1; i < presetCombo_->count(); ++i) {
        if (presetCombo_->itemText(i) == name) { existing = i; break; }
    }
    if (existing >= 1) {
        presetCombo_->setItemData(existing, obj);
        presetCombo_->setCurrentIndex(existing);
    } else {
        presetCombo_->addItem(name, obj);
        presetCombo_->setCurrentIndex(presetCombo_->count() - 1);
    }
    savePresets();
}

void RawImportDialog::deleteSelectedPreset() {
    const int idx = presetCombo_->currentIndex();
    if (idx <= 0) return;
    presetCombo_->removeItem(idx);
    presetCombo_->setCurrentIndex(0);
    savePresets();
}

void RawImportDialog::runDimensionGuess(bool autoApplyTop) {
    const auto t = static_cast<io::RawPixelType>(typeCombo_->currentData().toInt());
    candidates_ = io::guessRawImageDimensions(
        filePath_, headerSpin_->value(), t, bigEndianCheck_->isChecked());

    applyingGuess_ = true;
    guessCombo_->clear();
    if (candidates_.empty()) {
        guessCombo_->addItem(QStringLiteral("未检测到匹配尺寸，请手动输入"));
        guessCombo_->setEnabled(false);
    } else {
        guessCombo_->setEnabled(true);
        for (const auto &c : candidates_) {
            const QString text = QStringLiteral("%1 × %2 (%3层) · %4")
                                     .arg(c.width).arg(c.height).arg(c.slices).arg(c.source);
            guessCombo_->addItem(text);
        }
        if (autoApplyTop) {
            const QSignalBlocker bw(widthSpin_);
            const QSignalBlocker bh(heightSpin_);
            widthSpin_->setValue(candidates_.front().width);
            heightSpin_->setValue(candidates_.front().height);
            guessCombo_->setCurrentIndex(0);
        }
    }
    applyingGuess_ = false;
}

void RawImportDialog::updateFileFitHint() {
    const auto t = static_cast<io::RawPixelType>(typeCombo_->currentData().toInt());
    const int elemBytes = (t == io::RawPixelType::UInt8) ? 1
                          : (t == io::RawPixelType::Float32) ? 4 : 2;
    const qint64 frameBytes =
        static_cast<qint64>(widthSpin_->value()) * heightSpin_->value() * elemBytes;
    const qint64 payload = std::max<qint64>(0, fileSizeBytes_ - headerSpin_->value());
    const qint64 slices = (frameBytes > 0) ? (payload / frameBytes) : 0;
    const qint64 remainder = (frameBytes > 0 && slices > 0) ? (payload % frameBytes) : payload;
    sliceSpin_->setMaximum(static_cast<int>(std::max<qint64>(0, slices - 1)));
    if (slices >= 1) {
        fitHintLabel_->setProperty("semanticRole", remainder == 0 ? QStringLiteral("ready") : QString());
        fitHintLabel_->setText(
            remainder == 0
                ? QStringLiteral("精确匹配：单帧 %1 字节 · 共 %2 层切片（无多余字节）")
                      .arg(frameBytes).arg(slices)
                : QStringLiteral("单帧 %1 字节 · 可读 %2 层（剩余 %3 字节）")
                      .arg(frameBytes).arg(slices).arg(remainder));
    } else {
        fitHintLabel_->setProperty("semanticRole", QStringLiteral("warning"));
        fitHintLabel_->setText(
            QStringLiteral("单帧需 %1 字节，超过可用载荷（%2 字节）")
                .arg(frameBytes).arg(payload));
    }
    if (okButton_) okButton_->setEnabled(slices >= 1);
    ui::repolishWidget(fitHintLabel_);
}

void RawImportDialog::schedulePreview() {
    if (previewTimer_) previewTimer_->start();
}

void RawImportDialog::updatePreview() {
    if (!previewLabel_) return;
    const auto opts = options();
    const int elemBytes = (opts.pixelType == io::RawPixelType::UInt8) ? 1
                          : (opts.pixelType == io::RawPixelType::Float32) ? 4 : 2;
    const qint64 frameBytes = static_cast<qint64>(opts.width) * opts.height * elemBytes;
    if (frameBytes <= 0 || frameBytes > 64LL * 1024 * 1024 ||
        opts.headerBytes + frameBytes > fileSizeBytes_) {
        ++previewReqGen_;
        previewLabel_->setPixmap(QPixmap());
        previewLabel_->setText(QStringLiteral("参数超出载荷范围\n无法预览"));
        previewInfoLabel_->setText(QString());
        return;
    }

    struct RawPreviewPayload {
        QImage display;
        QString formatDesc;
        int sliceCount = 1;
    };
    const std::uint64_t reqGen = ++previewReqGen_;
    const QString path = filePath_;
    const QSize targetSize = previewLabel_->size() - QSize(4, 4);
    previewInfoLabel_->setText(QStringLiteral("正在后台生成预览…"));

    QPointer<RawImportDialog> guard(this);
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::InteractiveAnalysis;
    sub.documentId = QStringLiteral("dialog.raw_import");
    sub.documentInstanceId = previewInstanceId_;
    sub.coalesceKey = QStringLiteral("raw.preview.%1").arg(previewInstanceId_);
    sub.receiver = this;
    sub.work = [path, opts, targetSize](const imaging::JobExecutionContext &ctx,
                                        imaging::JobOutcome &out) {
        if (ctx.isCanceled()) {
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            return;
        }
        io::LoadedCtImage loaded;
        QString err;
        if (!io::loadRawBinaryImage(path, opts, &loaded, &err) || loaded.image.isNull()) {
            out.ok = false;
            out.errorMessage = err;
            return;
        }
        if (ctx.isCanceled()) {
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            return;
        }
        QImage disp = autoStretchForPreview(loaded.image);
        if (!disp.isNull() && targetSize.isValid()) {
            disp = disp.scaled(targetSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
        auto payload = std::make_shared<RawPreviewPayload>();
        payload->display = std::move(disp);
        payload->formatDesc = loaded.formatDescription;
        payload->sliceCount = loaded.sliceCount;
        out.ok = true;
        out.payload = std::move(payload);
    };
    sub.onCompleted = [guard, reqGen, opts](const imaging::JobOutcome &out) {
        if (!guard || reqGen != guard->previewReqGen_ || out.canceled) return;
        if (!out.ok || !out.payload) {
            guard->previewLabel_->setPixmap(QPixmap());
            guard->previewLabel_->setText(QStringLiteral("预览失败"));
            guard->previewInfoLabel_->setText(out.errorMessage);
            return;
        }
        auto payload = std::static_pointer_cast<RawPreviewPayload>(out.payload);
        if (payload->display.isNull()) {
            guard->previewLabel_->setPixmap(QPixmap());
            guard->previewLabel_->setText(QStringLiteral("预览失败"));
            guard->previewInfoLabel_->setText(QString());
            return;
        }
        guard->previewLabel_->setPixmap(QPixmap::fromImage(payload->display));
        guard->previewInfoLabel_->setText(
            QStringLiteral("%1 × %2 · %3 · 第 %4/%5 层")
                .arg(opts.width).arg(opts.height)
                .arg(payload->formatDesc)
                .arg(opts.sliceIndex + 1).arg(payload->sliceCount));
    };
    (void)imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
}

} // namespace ct
