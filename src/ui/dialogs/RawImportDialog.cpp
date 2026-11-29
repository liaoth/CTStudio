#include "ui/components/UiPrimitives.h"
#include "ui/dialogs/RawImportDialog.h"

#include "AppSettings.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QLabel>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace ct {

RawImportDialog::RawImportDialog(const QString &filePath, QWidget *parent)
    : QDialog(parent) {
    const QFileInfo fi(filePath);
    fileSizeBytes_ = fi.size();
    setWindowTitle(QStringLiteral("导入原始 RAW 图像参数"));
    setMinimumWidth(420);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *fileLbl = new QLabel(
        QStringLiteral("文件：%1  (%2 字节)")
            .arg(fi.fileName())
            .arg(fileSizeBytes_),
        this);
    fileLbl->setWordWrap(true);
    fileLbl->setObjectName(QStringLiteral("PanelNote"));
    root->addWidget(fileLbl);

    auto *form = new QFormLayout;
    ui::bindStandardLayout(form, false);

    auto &s = AppSettings::instance();
    int initW = s.lastRawWidth();
    int initH = s.lastRawHeight();
    int initType = s.lastRawPixelType();

    // Auto-guess square 16-bit dimensions if file size matches an exact square
    if (fileSizeBytes_ > 0 && (fileSizeBytes_ % 2 == 0)) {
        const qint64 pixels = fileSizeBytes_ / 2;
        const int side = static_cast<int>(std::llround(std::sqrt(static_cast<double>(pixels))));
        if (side >= 32 && static_cast<qint64>(side) * side == pixels) {
            initW = side;
            initH = side;
            initType = static_cast<int>(io::RawPixelType::UInt16);
        }
    }

    widthSpin_ = new QSpinBox(this);
    widthSpin_->setRange(1, 32768);
    widthSpin_->setValue(initW);
    widthSpin_->setSuffix(QStringLiteral(" px"));
    form->addRow(QStringLiteral("图像宽度："), widthSpin_);

    heightSpin_ = new QSpinBox(this);
    heightSpin_->setRange(1, 32768);
    heightSpin_->setValue(initH);
    heightSpin_->setSuffix(QStringLiteral(" px"));
    form->addRow(QStringLiteral("图像高度："), heightSpin_);

    typeCombo_ = new QComboBox(this);
    typeCombo_->addItem(QStringLiteral("8-bit 无符号 (UInt8)"),
                        static_cast<int>(io::RawPixelType::UInt8));
    typeCombo_->addItem(QStringLiteral("16-bit 无符号 (UInt16)"),
                        static_cast<int>(io::RawPixelType::UInt16));
    typeCombo_->addItem(QStringLiteral("16-bit 有符号 (Int16)"),
                        static_cast<int>(io::RawPixelType::Int16));
    typeCombo_->addItem(QStringLiteral("32-bit 浮点 (Float32)"),
                        static_cast<int>(io::RawPixelType::Float32));
    typeCombo_->setCurrentIndex(std::clamp(initType, 0, 3));
    form->addRow(QStringLiteral("像素位深："), typeCombo_);

    bigEndianCheck_ = new QCheckBox(QStringLiteral("大端字节序 (Big-Endian / MSB)"), this);
    bigEndianCheck_->setChecked(s.lastRawBigEndian());
    form->addRow(QStringLiteral("字节序："), bigEndianCheck_);

    headerSpin_ = new QSpinBox(this);
    headerSpin_->setRange(0, 1048576);
    headerSpin_->setValue(s.lastRawHeaderBytes());
    headerSpin_->setSuffix(QStringLiteral(" B"));
    form->addRow(QStringLiteral("文件头偏移："), headerSpin_);

    sliceSpin_ = new QSpinBox(this);
    sliceSpin_->setRange(0, 65535);
    sliceSpin_->setValue(0);
    form->addRow(QStringLiteral("切片索引 (Z)："), sliceSpin_);

    spacingSpin_ = new QDoubleSpinBox(this);
    spacingSpin_->setRange(0.0, 10.0);
    spacingSpin_->setDecimals(5);
    spacingSpin_->setSingleStep(0.01);
    spacingSpin_->setValue(s.defaultPixelSpacingMm());
    spacingSpin_->setSuffix(QStringLiteral(" mm/px"));
    form->addRow(QStringLiteral("物理像素尺寸："), spacingSpin_);

    root->addLayout(form);

    fitHintLabel_ = new QLabel(this);
    fitHintLabel_->setObjectName(QStringLiteral("PanelNote"));
    fitHintLabel_->setWordWrap(true);
    root->addWidget(fitHintLabel_);

    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    if (auto *ok = buttons->button(QDialogButtonBox::Ok)) {
        ok->setText(QStringLiteral("导入图像"));
        ok->setProperty("variant", QStringLiteral("primary"));
    }
    if (auto *cancel = buttons->button(QDialogButtonBox::Cancel)) {
        cancel->setText(QStringLiteral("取消"));
        cancel->setProperty("variant", QStringLiteral("secondary"));
    }
    root->addWidget(buttons);

    connect(widthSpin_, &QSpinBox::valueChanged, this, [this]() { updateFileFitHint(); });
    connect(heightSpin_, &QSpinBox::valueChanged, this, [this]() { updateFileFitHint(); });
    connect(typeCombo_, &QComboBox::currentIndexChanged, this, [this]() { updateFileFitHint(); });
    connect(headerSpin_, &QSpinBox::valueChanged, this, [this]() { updateFileFitHint(); });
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

    updateFileFitHint();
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

void RawImportDialog::updateFileFitHint() {
    const auto t = static_cast<io::RawPixelType>(typeCombo_->currentData().toInt());
    const int elemBytes = (t == io::RawPixelType::UInt8) ? 1
                          : (t == io::RawPixelType::Float32) ? 4 : 2;
    const qint64 frameBytes =
        static_cast<qint64>(widthSpin_->value()) * heightSpin_->value() * elemBytes;
    const qint64 payload = std::max<qint64>(0, fileSizeBytes_ - headerSpin_->value());
    const qint64 slices = (frameBytes > 0) ? (payload / frameBytes) : 0;
    sliceSpin_->setMaximum(static_cast<int>(std::max<qint64>(0, slices - 1)));
    if (slices >= 1) {
        fitHintLabel_->setText(
            QStringLiteral("单帧 %1 字节 · 可读取 %2 层切片")
                .arg(frameBytes)
                .arg(slices));
    } else {
        fitHintLabel_->setText(
            QStringLiteral("警告：单帧需 %1 字节，大于当前文件可用数据（%2 字节）")
                .arg(frameBytes)
                .arg(payload));
    }
}

} // namespace ct
