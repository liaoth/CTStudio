#pragma once

#include <QDialog>
#include <QString>

class QComboBox;
class QLineEdit;

namespace ct {

enum class ImageSaveContent {
    SourcePixels,
    DisplayedImage,
};

// Save-as dialog: path, format and whether to write the normalized source
// pixels or the current window/level/invert result. Source files are never
// overwritten.
class ImageSaveDialog final : public QDialog {
public:
    ImageSaveDialog(const QString &suggestedPath, const QString &sourcePath,
                    QWidget *parent = nullptr);

    QString selectedPath() const;
    ImageSaveContent contentMode() const;

private:
    void browse();
    void syncFormatFromPath();
    void validateAndAccept();

    QString sourcePath_;
    QLineEdit *pathEdit_ = nullptr;
    QComboBox *formatCombo_ = nullptr;
    QComboBox *contentCombo_ = nullptr;
};

} // namespace ct
