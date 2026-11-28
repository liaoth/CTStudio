#include "ImageSaveDialog.h"
#include "AppSettings.h"
#include "io/CtImageCodec.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

namespace ct {
namespace {

QString formatSuffix(const QString &format) {
    const QString lower = format.toLower();
    if (lower == QStringLiteral("jpeg")) {
        return QStringLiteral("jpg");
    }
    if (lower == QStringLiteral("tiff")) {
        return QStringLiteral("tif");
    }
    return lower;
}

QString normalizedSuffix(const QString &path) {
    QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == QStringLiteral("jpeg")) {
        suffix = QStringLiteral("jpg");
    } else if (suffix == QStringLiteral("tiff")) {
        suffix = QStringLiteral("tif");
    }
    return suffix;
}

} // namespace

ImageSaveDialog::ImageSaveDialog(const QString &suggestedPath,
                                 const QString &sourcePath, QWidget *parent)
    : QDialog(parent), sourcePath_(sourcePath) {
    setWindowTitle(QStringLiteral("保存图像"));
    setMinimumWidth(560);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(16, 14, 16, 14);
    root->setSpacing(12);

    auto *form = new QFormLayout();
    form->setHorizontalSpacing(12);
    form->setVerticalSpacing(10);

    auto *pathRow = new QWidget(this);
    auto *pathLayout = new QHBoxLayout(pathRow);
    pathLayout->setContentsMargins(0, 0, 0, 0);
    pathLayout->setSpacing(6);
    pathEdit_ = new QLineEdit(suggestedPath, pathRow);
    auto *browseButton = new QPushButton(QStringLiteral("浏览…"), pathRow);
    browseButton->setProperty("variant", QStringLiteral("secondary"));
    pathLayout->addWidget(pathEdit_, 1);
    pathLayout->addWidget(browseButton);
    form->addRow(QStringLiteral("文件"), pathRow);

    formatCombo_ = new QComboBox(this);
    formatCombo_->addItem(QStringLiteral("PNG (*.png)"), QStringLiteral("png"));
    formatCombo_->addItem(QStringLiteral("TIFF (*.tif)"),
                          QStringLiteral("tiff"));
    formatCombo_->addItem(QStringLiteral("CTStudio 无损 CT (*.ctimg)"),
                          QStringLiteral("ctimg"));
    formatCombo_->addItem(QStringLiteral("BMP (*.bmp)"), QStringLiteral("bmp"));
    formatCombo_->addItem(QStringLiteral("JPEG (*.jpg)"),
                          QStringLiteral("jpeg"));
    form->addRow(QStringLiteral("格式"), formatCombo_);

    contentCombo_ = new QComboBox(this);
    contentCombo_->addItem(QStringLiteral("原始像素（不改变源文件）"),
                           static_cast<int>(ImageSaveContent::SourcePixels));
    contentCombo_->addItem(QStringLiteral("当前显示效果（窗宽窗位/反相）"),
                           static_cast<int>(ImageSaveContent::DisplayedImage));
    contentCombo_->setCurrentIndex(AppSettings::instance().exportContent());
    form->addRow(QStringLiteral("内容"), contentCombo_);
    root->addLayout(form);

    auto *note = new QLabel(
        QStringLiteral("图像始终另存为新文件；源文件不会被覆盖。\n"
                       "原始像素在 PNG/TIFF 中保留 Mono8/Mono16 数据，导出为 BMP/JPEG 时自动将 16 位动态范围线性映射到 8 位；当前显示效果使用 8 位显示缓存。"),
        this);
    note->setObjectName(QStringLiteral("PanelNote"));
    note->setWordWrap(true);
    root->addWidget(note);

    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    if (auto *ok = buttons->button(QDialogButtonBox::Ok)) {
        ok->setText(QStringLiteral("保存"));
    }
    if (auto *cancel = buttons->button(QDialogButtonBox::Cancel)) {
        cancel->setText(QStringLiteral("取消"));
    }
    root->addWidget(buttons);

    connect(browseButton, &QPushButton::clicked, this,
            [this]() { browse(); });
    connect(pathEdit_, &QLineEdit::textChanged, this,
            [this]() { syncFormatFromPath(); });
    connect(formatCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
        const QString current = selectedPath();
        if (current.isEmpty()) return;
        const QString suffix = formatSuffix(formatCombo_->currentData().toString());
        if (normalizedSuffix(current) == suffix) return;
        const QFileInfo info(current);
        const QString updated =
            info.path() == QStringLiteral(".")
                ? info.completeBaseName() + QLatin1Char('.') + suffix
                : QDir(info.path()).filePath(info.completeBaseName() +
                                             QLatin1Char('.') + suffix);
        const QSignalBlocker blocker(pathEdit_);
        pathEdit_->setText(updated);
    });
    connect(buttons, &QDialogButtonBox::accepted, this,
            [this]() { validateAndAccept(); });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    syncFormatFromPath();
}

QString ImageSaveDialog::selectedPath() const {
    return pathEdit_ ? pathEdit_->text().trimmed() : QString();
}

ImageSaveContent ImageSaveDialog::contentMode() const {
    if (!contentCombo_) {
        return ImageSaveContent::SourcePixels;
    }
    return static_cast<ImageSaveContent>(contentCombo_->currentData().toInt());
}

void ImageSaveDialog::browse() {
    const QString path = selectedPath();
    const QString startDirectory =
        path.isEmpty() ? QDir::homePath() : QFileInfo(path).absolutePath();
    const QString selected = QFileDialog::getSaveFileName(
        this, QStringLiteral("保存图像"), startDirectory,
        io::saveImageDialogFilter());
    if (!selected.isEmpty()) {
        pathEdit_->setText(selected);
    }
}

void ImageSaveDialog::syncFormatFromPath() {
    if (!formatCombo_) {
        return;
    }
    const QString suffix = normalizedSuffix(selectedPath());
    int index = -1;
    if (suffix == QStringLiteral("png")) {
        index = 0;
    } else if (suffix == QStringLiteral("tif")) {
        index = 1;
    } else if (suffix == QStringLiteral("ctimg")) {
        index = 2;
    } else if (suffix == QStringLiteral("bmp")) {
        index = 3;
    } else if (suffix == QStringLiteral("jpg")) {
        index = 4;
    }
    if (index >= 0 && index != formatCombo_->currentIndex()) {
        formatCombo_->setCurrentIndex(index);
    }
}

void ImageSaveDialog::validateAndAccept() {
    QString path = selectedPath();
    if (path.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("保存图像"),
                             QStringLiteral("请选择保存文件。"));
        return;
    }

    QString suffix = normalizedSuffix(path);
    if (suffix.isEmpty()) {
        const QString format = formatCombo_->currentData().toString();
        suffix = formatSuffix(format);
        path += QLatin1Char('.') + suffix;
        pathEdit_->setText(path);
    }
    if (suffix != QStringLiteral("png") && suffix != QStringLiteral("tif") &&
        suffix != QStringLiteral("ctimg") && suffix != QStringLiteral("bmp") &&
        suffix != QStringLiteral("jpg")) {
        QMessageBox::warning(this, QStringLiteral("保存图像"),
                             QStringLiteral("不支持的图像扩展名：%1").arg(suffix));
        return;
    }

    const QFileInfo target(path);
    const QFileInfo source(sourcePath_);
    if (!sourcePath_.isEmpty() &&
        target.absoluteFilePath() == source.absoluteFilePath()) {
        QMessageBox::warning(this, QStringLiteral("保存图像"),
                             QStringLiteral("不能覆盖源文件，请选择其他文件名。"));
        return;
    }
    if (!sourcePath_.isEmpty() && target.exists() &&
        !source.canonicalFilePath().isEmpty() &&
        target.canonicalFilePath() == source.canonicalFilePath()) {
        QMessageBox::warning(this, QStringLiteral("保存图像"),
                             QStringLiteral("不能覆盖源文件，请选择其他文件名。"));
        return;
    }
    if (target.exists()) {
        const auto answer = QMessageBox::question(
            this, QStringLiteral("保存图像"),
            QStringLiteral("文件已存在，是否覆盖？\n%1").arg(path),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            return;
        }
    }

    accept();
}

} // namespace ct
