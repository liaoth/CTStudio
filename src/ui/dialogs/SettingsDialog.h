#pragma once

// Common desktop preferences dialog: startup/layout behaviour, confirmations,
// default image directory, logging level and About information.

#include <QDialog>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;

namespace ct {

namespace acq {
class AcquisitionRuntime;
}

class SettingsDialog final : public QDialog {
public:
    explicit SettingsDialog(QWidget *parent = nullptr,
                            acq::AcquisitionRuntime *runtime = nullptr);

protected:
    void reject() override;

private:
    void buildUi();
    void applyPreview();
    void loadFromSettings();
    void resetToDialogDefaults();
    bool saveToSettings();
    void exportDiagnostics();

    QCheckBox *restoreLayoutCheck_ = nullptr;
    QCheckBox *autoSaveLayoutCheck_ = nullptr;
    QCheckBox *maximizeCheck_ = nullptr;
    QCheckBox *confirmMultipleCheck_ = nullptr;
    QCheckBox *confirmExitCheck_ = nullptr;
    QCheckBox *fitNewImageCheck_ = nullptr;
    QLineEdit *imageDirectoryEdit_ = nullptr;
    QComboBox *logLevelCombo_ = nullptr;
    QComboBox *themeCombo_ = nullptr;
    QComboBox *fontScaleCombo_ = nullptr;
    QComboBox *densityCombo_ = nullptr;
    QCheckBox *contrastCheck_ = nullptr;
    QLineEdit *exportDirectoryEdit_ = nullptr;
    QComboBox *exportFormatCombo_ = nullptr;
    QComboBox *exportContentCombo_ = nullptr;
    QCheckBox *pixelProbeCheck_ = nullptr;
    QCheckBox *notificationsCheck_ = nullptr;
    QCheckBox *soundCheck_ = nullptr;
    QComboBox *retentionCombo_ = nullptr;
    QLabel *logFileLabel_ = nullptr;
    QLabel *aboutLabel_ = nullptr;
    int originalThemeMode_ = 0;
    int originalFontScale_ = 100;
    int originalDensity_ = 1;
    bool originalContrast_ = false;
    bool appearanceDirty_ = false;
    bool committed_ = false;
    acq::AcquisitionRuntime *runtime_ = nullptr;
};

} // namespace ct
