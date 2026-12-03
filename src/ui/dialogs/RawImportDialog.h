#pragma once

#include "io/CtImageCodec.h"

#include <QDialog>
#include <QString>

#include <vector>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class QSpinBox;
class QTimer;

namespace ct {

class RawImportDialog final : public QDialog {
    Q_OBJECT
public:
    explicit RawImportDialog(const QString &filePath, QWidget *parent = nullptr);
    ~RawImportDialog() override;

    io::RawImportOptions options() const;

private:
    void loadPresets();
    void savePresets();
    void applySelectedPreset();
    void saveCurrentAsPreset();
    void deleteSelectedPreset();
    void runDimensionGuess(bool autoApplyTop);
    void updateFileFitHint();
    void schedulePreview();
    void updatePreview();

    QString filePath_;
    qint64 fileSizeBytes_ = 0;
    std::vector<io::RawDimensionCandidate> candidates_;
    bool applyingGuess_ = false;
    std::uint64_t previewInstanceId_ = 0;
    std::uint64_t previewReqGen_ = 0;

    QComboBox *presetCombo_ = nullptr;
    QPushButton *savePresetBtn_ = nullptr;
    QPushButton *delPresetBtn_ = nullptr;
    QSpinBox *headerSpin_ = nullptr;
    QComboBox *typeCombo_ = nullptr;
    QCheckBox *bigEndianCheck_ = nullptr;
    QComboBox *guessCombo_ = nullptr;
    QSpinBox *widthSpin_ = nullptr;
    QSpinBox *heightSpin_ = nullptr;
    QSpinBox *sliceSpin_ = nullptr;
    QDoubleSpinBox *spacingSpin_ = nullptr;
    QLabel *fitHintLabel_ = nullptr;
    QLabel *previewLabel_ = nullptr;
    QLabel *previewInfoLabel_ = nullptr;
    QPushButton *okButton_ = nullptr;
    QTimer *previewTimer_ = nullptr;
};

} // namespace ct
