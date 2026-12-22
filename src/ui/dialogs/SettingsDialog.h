#pragma once

// Common desktop preferences dialog: startup/layout behaviour, confirmations,
// default image directory, logging level and About information.

#include <QDialog>
#include <QHash>
#include <QKeySequence>
#include <QVector>
#include <functional>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QDialogButtonBox;
class QTimer;
class QKeySequenceEdit;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QSpinBox;
class QStackedWidget;
class QTableWidget;
class QVBoxLayout;

namespace workbench {
class CommandRegistry;
}

namespace ct {

namespace acq {
class AcquisitionRuntime;
}

class SettingsDialog final : public QDialog {
public:
    using DirectoryProbe = std::function<bool(const QString &)>;
    explicit SettingsDialog(QWidget *parent = nullptr,
                            acq::AcquisitionRuntime *runtime = nullptr,
                            workbench::CommandRegistry *commands = nullptr,
                            DirectoryProbe probe = {});

    void openForCommand(const QString &id);
    void openForGroup(const QString &page, const QString &group);
    std::function<void()> onApplied;

    static bool exportDiagnosticBundleInteractive(QWidget *parent,
                                                acq::AcquisitionRuntime *runtime,
                                                QString *savedZipPath = nullptr);

protected:
    void reject() override;

private:
    void buildUi();
    QVBoxLayout *addSettingsPage(const QString &name, const QString &subtitle,
                                 const QString &iconName);
    void buildAppearancePage();
    void buildWorkspacePage();
    void buildFilesAndImagesPage();
    void buildImageProcessingPage();
    void buildMetrologyAndCrosshairPage();
    void buildShortcutsPage();
    void buildNotificationsPage();
    void buildDiagnosticsAndAboutPage();
    void buildRbacPage();
    void buildPluginsPage();
    void buildAcquisitionPages();
    void buildAlgorithmDefaultsPage();

    void applyPreview();
    void loadFromSettings();
    void resetToDialogDefaults();
    void bindDirectoryChecks(QDialogButtonBox *buttons);
    void requestSave(bool closeAfter);
    void checkNextDirectory(int index, quint64 request);
    void checkDirectory(QLineEdit *edit, bool create, std::function<void(bool)> done = {});
    void cancelDirectorySave();
    void confirmMissingDirectory(QLineEdit *edit, int index, quint64 request, bool createFailed);
    DirectoryProbe directoryProbe_;
    QHash<QLineEdit *, QTimer *> directoryTimers_;
    QHash<QLineEdit *, quint64> directoryVersions_;
    QDialogButtonBox *saveButtons_ = nullptr;
    quint64 saveRequest_ = 0;
    bool saving_ = false;
    bool closeAfterSave_ = false;
    bool saveToSettings();
    void exportDiagnostics();
    void populateShortcutsTable(const QString &filter = QString());
    QStringList detectShortcutConflicts() const;
    void refreshShortcutConflictBanner();
    void refreshRbacPage();
    void refreshPluginsPage();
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
    QComboBox *languageCombo_ = nullptr;
    QLabel *languageRestartHint_ = nullptr;
    QCheckBox *contrastCheck_ = nullptr;
    QCheckBox *reducedMotionCheck_ = nullptr;
    QSpinBox *captureCache_ = nullptr;
    QLineEdit *captureDirectory_ = nullptr;
    QComboBox *captureDr_ = nullptr, *captureCt_ = nullptr;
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

    // Navigation & Shortcuts page controls
    QListWidget *nav_ = nullptr;
    QStackedWidget *stack_ = nullptr;
    int shortcutsPageIndex_ = -1;
    QLineEdit *shortcutSearchEdit_ = nullptr;
    QTableWidget *shortcutTable_ = nullptr;
    QLabel *shortcutConflictLabel_ = nullptr;
    QHash<QString, QKeySequence> pendingShortcuts_;

    // RBAC & Security page controls
    int rbacPageIndex_ = -1;
    QLabel *rbacSessionLabel_ = nullptr;
    QLabel *rbacNoticeLabel_ = nullptr;
    QPushButton *rbacSwitchBtn_ = nullptr;
    QPushButton *rbacChangePwBtn_ = nullptr;
    QPushButton *rbacLockBtn_ = nullptr;
    QSpinBox *rbacMaxFailSpin_ = nullptr;
    QSpinBox *rbacLockoutSecSpin_ = nullptr;
    QSpinBox *rbacIdleTimeoutSpin_ = nullptr;
    QComboBox *rbacStartupRoleCombo_ = nullptr;
    QTableWidget *rbacUsersTable_ = nullptr;
    QPushButton *rbacCreateUserBtn_ = nullptr;
    QPushButton *rbacRoleBtn_ = nullptr;
    QPushButton *rbacResetPwBtn_ = nullptr;
    QPushButton *rbacToggleEnableBtn_ = nullptr;
    QPushButton *rbacDeleteUserBtn_ = nullptr;
    QPushButton *rbacExportAuditBtn_ = nullptr;
    QPushButton *manualBtn_ = nullptr;

    // Plugin Manager page controls (Admin-only enable/disable)
    int pluginsPageIndex_ = -1;
    int detectorImagePageIndex_ = -1;
    int algorithmsPageIndex_ = -1;
    QLabel *pluginRestartBanner_ = nullptr;
    QLabel *pluginRoleNotice_ = nullptr;
    QTableWidget *pluginsTable_ = nullptr;
    QPushButton *pluginEnableBtn_ = nullptr;
    QPushButton *pluginDisableBtn_ = nullptr;
    QPushButton *pluginRescanBtn_ = nullptr;

    int originalThemeMode_ = 0;
    int originalFontScale_ = 100;
    int originalDensity_ = 1;
    bool originalContrast_ = false;
    bool appearanceDirty_ = false;
    QString initialImageDir_;
    QString initialExportDir_;
    QString initialCalibrationDir_;

    void reveal(QWidget *control);
    void loadAcquisitionDefaults();
    void saveAcquisitionDefaults();
    QComboBox *scanFlow_ = nullptr;
    QSpinBox *scanSamples_ = nullptr;
    QSpinBox *scanAverage_ = nullptr;
    QSpinBox *scanDiscard_ = nullptr;
    QComboBox *aeosMode_ = nullptr;
    QComboBox *aeosSearch_ = nullptr;
    QComboBox *aeosProfile_ = nullptr;
    QSpinBox *aeosBudget_ = nullptr;
    QCheckBox *deviceRefresh_ = nullptr;
    QString aeosPairKey_;
    QString shortcutCategory_;
    QWidget *sectionAnchor_ = nullptr;
    QLineEdit *calibrationDirectory_ = nullptr;
    QComboBox *averageMode_ = nullptr;
    QSpinBox *rawWidth_ = nullptr;
    QSpinBox *rawHeight_ = nullptr;
    QSpinBox *rawHeader_ = nullptr;
    QCheckBox *rawEndian_ = nullptr;
    QComboBox *rawType_ = nullptr;
    QComboBox *algorithms_ = nullptr;
    QVector<std::function<void(bool)>> algorithmBindings_;
    class DetectorImagePage *imagePage_ = nullptr;
    acq::AcquisitionRuntime *runtime_ = nullptr;
    workbench::CommandRegistry *commands_ = nullptr;
};

} // namespace ct
