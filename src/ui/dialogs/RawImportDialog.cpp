#include "ui/dialogs/RawImportDialog.h"

#include "AppSettings.h"
#include "imaging/ImageProcessingRuntime.h"
#include "ui/components/UiPrimitives.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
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
    setWindowTitle(QCoreApplication::translate("CtStudio", "Custom / RAW Image Import"));
    setMinimumWidth(680);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *fileLbl = new QLabel(
        QCoreApplication::translate("CtStudio", "File: %1  (%2 bytes)")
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
    presetCombo_->setToolTip(QCoreApplication::translate("CtStudio", "Select a saved custom format preset"));
    savePresetBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Save Preset"), this);
    savePresetBtn_->setProperty("variant", QStringLiteral("secondary"));
    delPresetBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Delete"), this);
    delPresetBtn_->setProperty("variant", QStringLiteral("secondary"));
    presetRow->addWidget(presetCombo_, 1);
    presetRow->addWidget(savePresetBtn_);
    presetRow->addWidget(delPresetBtn_);

    auto *form = new QFormLayout;
    ui::bindStandardLayout(form, false);
    form->addRow(QCoreApplication::translate("CtStudio", "Format Preset"), presetRow);

    auto &s = AppSettings::instance();

    headerSpin_ = new QSpinBox(this);
    headerSpin_->setRange(0, 16777216);
    headerSpin_->setValue(s.lastRawHeaderBytes());
    headerSpin_->setSuffix(QStringLiteral(" B"));
    headerSpin_->setToolTip(QCoreApplication::translate("CtStudio", "When header skip bytes change, dimensions are preferentially parsed from file header"));
    form->addRow(QCoreApplication::translate("CtStudio", "Header Skip"), headerSpin_);

    typeCombo_ = new QComboBox(this);
    typeCombo_->addItem(QCoreApplication::translate("CtStudio", "8-bit Unsigned (UInt8)"),
                        static_cast<int>(io::RawPixelType::UInt8));
    typeCombo_->addItem(QCoreApplication::translate("CtStudio", "16-bit Unsigned (UInt16)"),
                        static_cast<int>(io::RawPixelType::UInt16));
    typeCombo_->addItem(QCoreApplication::translate("CtStudio", "16-bit Signed (Int16)"),
                        static_cast<int>(io::RawPixelType::Int16));
    typeCombo_->addItem(QCoreApplication::translate("CtStudio", "32-bit Float (Float32)"),
                        static_cast<int>(io::RawPixelType::Float32));
    for (int i = 4; i <= 8; ++i)
        typeCombo_->addItem(io::pixelInfo(io::RawPixelType(i)).name, i);
    typeCombo_->setCurrentIndex(std::clamp(s.lastRawPixelType(), 0, 8));
    form->addRow(QCoreApplication::translate("CtStudio", "Pixel Type"), typeCombo_);

    bigEndianCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Big-Endian (MSB)"), this);
    bigEndianCheck_->setChecked(s.lastRawBigEndian());
    form->addRow(QCoreApplication::translate("CtStudio", "Byte Order"), bigEndianCheck_);

    guessCombo_ = new QComboBox(this);
    guessCombo_->setToolTip(QCoreApplication::translate("CtStudio", "Candidate dimensions inferred from header bytes or file size"));
    form->addRow(QCoreApplication::translate("CtStudio", "Header Guess"), guessCombo_);

    widthSpin_ = new QSpinBox(this);
    widthSpin_->setRange(1, 32768);
    widthSpin_->setValue(s.lastRawWidth());
    widthSpin_->setSuffix(QStringLiteral(" px"));
    form->addRow(QCoreApplication::translate("CtStudio", "Width"), widthSpin_);

    heightSpin_ = new QSpinBox(this);
    heightSpin_->setRange(1, 32768);
    heightSpin_->setValue(s.lastRawHeight());
    heightSpin_->setSuffix(QStringLiteral(" px"));
    form->addRow(QCoreApplication::translate("CtStudio", "Height"), heightSpin_);

    sliceSpin_ = new QSpinBox(this);
    sliceSpin_->setRange(0, 65535);
    sliceSpin_->setValue(0);
    form->addRow(QCoreApplication::translate("CtStudio", "Slice Index (Z)"), sliceSpin_);

    spacingSpin_ = new QDoubleSpinBox(this);
    spacingSpin_->setRange(0.0, 10.0);
    spacingSpin_->setDecimals(5);
    spacingSpin_->setSingleStep(0.01);
    spacingSpin_->setValue(s.defaultPixelSpacingMm());
    spacingSpin_->setSuffix(QStringLiteral(" mm/px"));
    form->addRow(QCoreApplication::translate("CtStudio", "Pixel Size"), spacingSpin_);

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
    auto *prevHdr = new QLabel(QCoreApplication::translate("CtStudio", "Live Preview"), previewFrame);
    prevHdr->setObjectName(QStringLiteral("PanelTitle"));
    previewLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Waiting for valid parameters..."), previewFrame);
    previewLabel_->setObjectName(QStringLiteral("RawPreviewLabel"));
    previewLabel_->setAlignment(Qt::AlignCenter);
    previewLabel_->setFixedSize(232, 232);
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
        ok->setText(QCoreApplication::translate("CtStudio", "Import Image"));
        ok->setProperty("variant", QStringLiteral("primary"));
    }
    if (auto *cancel = buttons->button(QDialogButtonBox::Cancel)) {
        cancel->setText(QCoreApplication::translate("CtStudio", "Cancel"));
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

    bool autoDetected = false;
    if (const auto det = io::detectCustomRawFormat(filePath_); det.found && det.highConfidence) {
        const QSignalBlocker bh(headerSpin_);
        const QSignalBlocker bt(typeCombo_);
        const QSignalBlocker be(bigEndianCheck_);
        const QSignalBlocker bw(widthSpin_);
        const QSignalBlocker bhh(heightSpin_);
        const QSignalBlocker bs(spacingSpin_);
        headerSpin_->setValue(det.options.headerBytes);
        const int idx = typeCombo_->findData(static_cast<int>(det.options.pixelType));
        if (idx >= 0) typeCombo_->setCurrentIndex(idx);
        bigEndianCheck_->setChecked(det.options.bigEndian);
        widthSpin_->setValue(det.options.width);
        heightSpin_->setValue(det.options.height);
        if (det.options.pixelSpacingMm > 0.0)
            spacingSpin_->setValue(det.options.pixelSpacingMm);
        autoDetected = true;
    }
    runDimensionGuess(/*autoApplyTop=*/!autoDetected);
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
    presetCombo_->addItem(QCoreApplication::translate("CtStudio", "— Select Saved Preset —"));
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
        typeCombo_->setCurrentIndex(std::clamp(obj.value(QStringLiteral("pixelType")).toInt(1), 0, 8));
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
        this, QCoreApplication::translate("CtStudio", "Save Format Preset"),
        QCoreApplication::translate("CtStudio", "Preset name (e.g. CustomerA_HIS_100B):"),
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
        guessCombo_->addItem(QCoreApplication::translate("CtStudio", "No matching dimensions found; enter manually"));
        guessCombo_->setEnabled(false);
    } else {
        guessCombo_->setEnabled(true);
        for (const auto &c : candidates_) {
            const QString text = QCoreApplication::translate("CtStudio", "%1 × %2 (%3 slices) · %4")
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
    const int elemBytes = io::pixelInfo(t).bytes;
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
                ? QCoreApplication::translate("CtStudio", "Exact match: %1 bytes/frame · %2 slices (0 extra bytes)")
                      .arg(frameBytes).arg(slices)
                : QCoreApplication::translate("CtStudio", "%1 bytes/frame · %2 readable slices (%3 extra bytes)")
                      .arg(frameBytes).arg(slices).arg(remainder));
    } else {
        fitHintLabel_->setProperty("semanticRole", QStringLiteral("warning"));
        fitHintLabel_->setText(
            QCoreApplication::translate("CtStudio", "Frame requires %1 bytes, exceeding available payload (%2 bytes)")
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
    const int elemBytes = io::pixelInfo(opts.pixelType).bytes;
    const qint64 frameBytes = static_cast<qint64>(opts.width) * opts.height * elemBytes;
    if (frameBytes <= 0 || frameBytes > 64LL * 1024 * 1024 ||
        opts.headerBytes + frameBytes > fileSizeBytes_) {
        ++previewReqGen_;
        previewLabel_->setPixmap(QPixmap());
        previewLabel_->setText(QCoreApplication::translate("CtStudio", "Parameters exceed payload\nUnable to preview"));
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
    previewInfoLabel_->setText(QCoreApplication::translate("CtStudio", "Generating preview in background..."));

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
            guard->previewLabel_->setText(QCoreApplication::translate("CtStudio", "Preview failed"));
            guard->previewInfoLabel_->setText(out.errorMessage);
            return;
        }
        auto payload = std::static_pointer_cast<RawPreviewPayload>(out.payload);
        if (payload->display.isNull()) {
            guard->previewLabel_->setPixmap(QPixmap());
            guard->previewLabel_->setText(QCoreApplication::translate("CtStudio", "Preview failed"));
            guard->previewInfoLabel_->setText(QString());
            return;
        }
        guard->previewLabel_->setPixmap(QPixmap::fromImage(payload->display));
        guard->previewInfoLabel_->setText(
            QCoreApplication::translate("CtStudio", "%1 × %2 · %3 · Slice %4/%5")
                .arg(opts.width).arg(opts.height)
                .arg(payload->formatDesc)
                .arg(opts.sliceIndex + 1).arg(payload->sliceCount));
    };
    (void)imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
}

} // namespace ct
