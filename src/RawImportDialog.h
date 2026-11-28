#pragma once

#include "io/CtImageCodec.h"

#include <QDialog>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QSpinBox;

namespace ct {

class RawImportDialog final : public QDialog {
    Q_OBJECT
public:
    explicit RawImportDialog(const QString &filePath, QWidget *parent = nullptr);

    io::RawImportOptions options() const;

private:
    void updateFileFitHint();

    qint64 fileSizeBytes_ = 0;
    QSpinBox *widthSpin_ = nullptr;
    QSpinBox *heightSpin_ = nullptr;
    QComboBox *typeCombo_ = nullptr;
    QCheckBox *bigEndianCheck_ = nullptr;
    QSpinBox *headerSpin_ = nullptr;
    QSpinBox *sliceSpin_ = nullptr;
    QDoubleSpinBox *spacingSpin_ = nullptr;
    QLabel *fitHintLabel_ = nullptr;
};

} // namespace ct
