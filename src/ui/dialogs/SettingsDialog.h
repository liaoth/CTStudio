#pragma once

// Common desktop preferences dialog: startup/layout behaviour, confirmations,
// default image directory, logging level and About information.

#include <QDialog>
#include <QHash>
#include <QKeySequence>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QKeySequenceEdit;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QSpinBox;
class QTableWidget;

namespace workbench {
class CommandRegistry;
}

namespace ct {

namespace acq {
class AcquisitionRuntime;
}

class SettingsDialog final : public QDialog {
public:
    explicit SettingsDialog(QWidget *parent = nullptr,
                            acq::AcquisitionRuntime *runtime = nullptr,
                            workbench::CommandRegistry *commands = nullptr);

protected:
    void reject() override;

private:
    void buildUi();
    void applyPreview();
    void loadFromSettings();
    void resetToDialogDefaults();
    bool saveToSettings();
    void exportDiagnostics();
    void populateShortcutsTable(const QString &filter = QString());
    QStringList detectShortcutConflicts() const;
    void refreshShortcutConflictBanner();
    void setColorButtonHex(QPushButton *btn, const QString &hex);

    QCheckBox *restoreLayoutCheck_ = nullptr;
    QCheckBox *autoSaveLayoutCheck_ = nullptr;
    QCheckBox *maximizeCheck_ = nullptr;
    QComboBox *closeActionCombo_ = nullptr;
    QCheckBox *trayNoticeCheck_ = nullptr;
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

    // Image Processing page controls
    QCheckBox *procApplyRawCheck_ = nullptr;
    QDoubleSpinBox *procAutoWlLowSpin_ = nullptr;
    QDoubleSpinBox *procAutoWlHighSpin_ = nullptr;
    QDoubleSpinBox *procDefaultGammaSpin_ = nullptr;
    QComboBox *procHistBinsCombo_ = nullptr;
    QCheckBox *procLivePreviewCheck_ = nullptr;
    QPushButton *procDefectColorBtn_ = nullptr;
    QSpinBox *procDefectOpacitySpin_ = nullptr;
    QCheckBox *procFftLogCheck_ = nullptr;
    QComboBox *procAlignModeCombo_ = nullptr;

    // Metrology & Crosshair page controls
    QPushButton *metColorBtn_ = nullptr;
    QPushButton *metSelColorBtn_ = nullptr;
    QPushButton *metTextColorBtn_ = nullptr;
    QPushButton *metBgColorBtn_ = nullptr;
    QSpinBox *metLineWidthSpin_ = nullptr;
    QSpinBox *metFontSizeSpin_ = nullptr;
    QSpinBox *metOpacitySpin_ = nullptr;
    QSpinBox *metBgOpacitySpin_ = nullptr;
    QSpinBox *metHandleSizeSpin_ = nullptr;
    QComboBox *metUnitCombo_ = nullptr;
    QSpinBox *metDecimalsSpin_ = nullptr;
    QCheckBox *metShowStatsCheck_ = nullptr;
    QDoubleSpinBox *metSpacingSpin_ = nullptr;
    QCheckBox *metEdgeEnabledCheck_ = nullptr;
    QComboBox *metEdgeModeCombo_ = nullptr;
    QSpinBox *metEdgeBandSpin_ = nullptr;
    QDoubleSpinBox *metEdgeSigmaSpin_ = nullptr;
    QDoubleSpinBox *metEdgeThreshSpin_ = nullptr;
    QComboBox *metEdgePolarityCombo_ = nullptr;

    QCheckBox *chDefaultOnCheck_ = nullptr;
    QPushButton *chColorBtn_ = nullptr;
    QSpinBox *chLineWidthSpin_ = nullptr;
    QComboBox *chLineStyleCombo_ = nullptr;
    QSpinBox *chOpacitySpin_ = nullptr;
    QSpinBox *chCenterGapSpin_ = nullptr;
    QCheckBox *chShowCoordsCheck_ = nullptr;

    // Shortcuts page controls
    QListWidget *nav_ = nullptr;
    int shortcutsPageIndex_ = -1;
    QLineEdit *shortcutSearchEdit_ = nullptr;
    QTableWidget *shortcutTable_ = nullptr;
    QLabel *shortcutConflictLabel_ = nullptr;
    QHash<QString, QKeySequence> pendingShortcuts_;

    int originalThemeMode_ = 0;
    int originalFontScale_ = 100;
    int originalDensity_ = 1;
    bool originalContrast_ = false;
    bool appearanceDirty_ = false;
    bool committed_ = false;
    acq::AcquisitionRuntime *runtime_ = nullptr;
    workbench::CommandRegistry *commands_ = nullptr;
};

} // namespace ct
