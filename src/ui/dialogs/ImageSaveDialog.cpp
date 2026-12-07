#include "ui/components/UiPrimitives.h"
#include "ui/dialogs/ImageSaveDialog.h"
#include "AppSettings.h"
#include "io/CtImageCodec.h"

#include <QComboBox>
#include <QCoreApplication>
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
    setWindowTitle(QCoreApplication::translate("CtStudio", "Save Image"));
    setMinimumWidth(560);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *form = new QFormLayout();
    ui::bindStandardLayout(form, false);

    auto *pathRow = new QWidget(this);
    auto *pathLayout = new QHBoxLayout(pathRow);
    pathLayout->setContentsMargins(0, 0, 0, 0);
    pathLayout->setSpacing(6);
    pathEdit_ = new QLineEdit(suggestedPath, pathRow);
    auto *browseButton = new QPushButton(QCoreApplication::translate("CtStudio", "Browse..."), pathRow);
    browseButton->setProperty("variant", QStringLiteral("secondary"));
    pathLayout->addWidget(pathEdit_, 1);
    pathLayout->addWidget(browseButton);
    form->addRow(QCoreApplication::translate("CtStudio", "File"), pathRow);

    formatCombo_ = new QComboBox(this);
    formatCombo_->addItem(QCoreApplication::translate("CtStudio", "Lossless TIFF (*.tif)"),
                          QStringLiteral("tiff"));
    formatCombo_->addItem(QStringLiteral("PNG (*.png)"), QStringLiteral("png"));
    formatCombo_->addItem(QStringLiteral("BMP (*.bmp)"), QStringLiteral("bmp"));
    formatCombo_->addItem(QStringLiteral("JPEG (*.jpg)"),
                          QStringLiteral("jpeg"));
    form->addRow(QCoreApplication::translate("CtStudio", "Format"), formatCombo_);

    contentCombo_ = new QComboBox(this);
    contentCombo_->addItem(QCoreApplication::translate("CtStudio", "Source Pixels (preserves source file)"),
                           static_cast<int>(ImageSaveContent::SourcePixels));
    contentCombo_->addItem(QCoreApplication::translate("CtStudio", "Displayed Image (Window/Level & Invert)"),
                           static_cast<int>(ImageSaveContent::DisplayedImage));
    contentCombo_->setCurrentIndex(AppSettings::instance().exportContent());
    form->addRow(QCoreApplication::translate("CtStudio", "Content"), contentCombo_);
    root->addLayout(form);

    auto *note = new QLabel(
        QCoreApplication::translate("CtStudio", "Images are always saved as new files; the original source file is never overwritten.\n"
                       "Source pixels preserve Mono8/Mono16 in PNG/TIFF, and map 16-bit dynamic range linearly to 8-bit for BMP/JPEG; Displayed Image uses the 8-bit display cache."),
        this);
    note->setObjectName(QStringLiteral("PanelNote"));
    note->setWordWrap(true);
    root->addWidget(note);

    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    if (auto *ok = buttons->button(QDialogButtonBox::Ok)) {
        ok->setText(QCoreApplication::translate("CtStudio", "Save"));
    }
    if (auto *cancel = buttons->button(QDialogButtonBox::Cancel)) {
        cancel->setText(QCoreApplication::translate("CtStudio", "Cancel"));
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
        this, QCoreApplication::translate("CtStudio", "Save Image"), startDirectory,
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
    if (suffix == QStringLiteral("tif")) {
        index = 0;
    } else if (suffix == QStringLiteral("png")) {
        index = 1;
    } else if (suffix == QStringLiteral("bmp")) {
        index = 2;
    } else if (suffix == QStringLiteral("jpg")) {
        index = 3;
    }
    if (index >= 0 && index != formatCombo_->currentIndex()) {
        formatCombo_->setCurrentIndex(index);
    }
}

void ImageSaveDialog::validateAndAccept() {
    QString path = selectedPath();
    if (path.isEmpty()) {
        QMessageBox::warning(this, QCoreApplication::translate("CtStudio", "Save Image"),
                             QCoreApplication::translate("CtStudio", "Please select a destination file."));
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
        suffix != QStringLiteral("bmp") && suffix != QStringLiteral("jpg")) {
        QMessageBox::warning(this, QCoreApplication::translate("CtStudio", "Save Image"),
                             QCoreApplication::translate("CtStudio", "Unsupported image extension: %1").arg(suffix));
        return;
    }

    const QFileInfo target(path);
    const QFileInfo source(sourcePath_);
    if (!sourcePath_.isEmpty() &&
        target.absoluteFilePath() == source.absoluteFilePath()) {
        QMessageBox::warning(this, QCoreApplication::translate("CtStudio", "Save Image"),
                             QCoreApplication::translate("CtStudio", "Cannot overwrite source file; choose another filename."));
        return;
    }
    if (!sourcePath_.isEmpty() && target.exists() &&
        !source.canonicalFilePath().isEmpty() &&
        target.canonicalFilePath() == source.canonicalFilePath()) {
        QMessageBox::warning(this, QCoreApplication::translate("CtStudio", "Save Image"),
                             QCoreApplication::translate("CtStudio", "Cannot overwrite source file; choose another filename."));
        return;
    }
    if (target.exists()) {
        const auto answer = QMessageBox::question(
            this, QCoreApplication::translate("CtStudio", "Save Image"),
            QCoreApplication::translate("CtStudio", "File already exists. Overwrite?\n%1").arg(path),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            return;
        }
    }

    accept();
}

} // namespace ct
