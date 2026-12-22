#pragma once
#include "AppSettingsTypes.h"

#include <QVariantMap>

// Small INI-backed settings store for common desktop application preferences.
// The file lives under QStandardPaths::AppConfigLocation so it is independent
// from the image workspace layout JSON and from the log directory.

#include <QString>

#include <memory>

namespace ct {

class ScopedSettingsAdapter;
namespace acq {struct CaptureOptions;}

class AppSettings final {
public:
    using ThemeMode = ct::ThemeMode;
    using CloseAction = ct::CloseAction;
    static AppSettings &instance();

    ~AppSettings();

    // Domain-grouped preference snapshots (preferred for new callers & settings pages).
    AppearanceSettings appearanceSettings() const;
    void setAppearanceSettings(const AppearanceSettings &settings);
    WorkspaceSettings workspaceSettings() const;
    void setWorkspaceSettings(const WorkspaceSettings &settings);
    FileAndImageSettings fileAndImageSettings() const;
    void setFileAndImageSettings(const FileAndImageSettings &settings);
    ProcessingSettings processingSettings() const;
    void setProcessingSettings(const ProcessingSettings &settings);
    MetrologySettings metrologySettings() const;
    void setMetrologySettings(const MetrologySettings &settings);

    bool restoreLayoutOnStartup() const;
    void setRestoreLayoutOnStartup(bool value);
    bool autoSaveLayoutOnClose() const;
    void setAutoSaveLayoutOnClose(bool value);
    bool maximizeOnStartup() const;
    void setMaximizeOnStartup(bool value);
    bool confirmCloseMultipleImages() const;
    void setConfirmCloseMultipleImages(bool value);
    bool confirmExit() const;
    void setConfirmExit(bool value);
    CloseAction closeAction() const;
    void setCloseAction(CloseAction action);
    bool minimizeToTrayOnClose() const;
    void setMinimizeToTrayOnClose(bool value);
    bool trayMinimizeNotice() const;
    void setTrayMinimizeNotice(bool value);
    bool fitNewImageWindow() const;
    void setFitNewImageWindow(bool value);
    ThemeMode themeMode() const;
    void setThemeMode(ThemeMode mode);
    int fontScale() const;
    void setFontScale(int percent);
    int interfaceDensity() const;
    void setInterfaceDensity(int density);
    bool highContrast() const;
    void setHighContrast(bool enabled);
    QString language() const;
    void setLanguage(const QString &locale);
    bool reducedMotion() const;
    void setReducedMotion(bool enabled);
    bool panelExpanded(const QString &key) const;
    void setPanelExpanded(const QString &key, bool expanded);

    QString lastImageDirectory() const;
    void setLastImageDirectory(const QString &directory);
    QString exportDirectory() const;
    void setExportDirectory(const QString &directory);
    QString exportFormat() const;
    void setExportFormat(const QString &format);
    int exportContent() const;
    void setExportContent(int content);
    bool showPixelProbe() const;
    void setShowPixelProbe(bool enabled);
    bool showFullImageStatus() const;
    void setShowFullImageStatus(bool enabled);
    bool notificationsEnabled() const;
    void setNotificationsEnabled(bool enabled);
    bool notificationSound() const;
    void setNotificationSound(bool enabled);
    int logRetentionDays() const;
    void setLogRetentionDays(int days);

    int minimumLogLevel() const;
    void setMinimumLogLevel(int level);

    // Metrology & Raw import persistence
    double defaultPixelSpacingMm() const;
    void setDefaultPixelSpacingMm(double mmPerPx);
    bool edgeDetectEnabled() const;
    void setEdgeDetectEnabled(bool enabled);
    int edgeDetectMode() const;
    void setEdgeDetectMode(int mode);
    int edgeDetectBandWidth() const;
    void setEdgeDetectBandWidth(int px);
    double edgeDetectSmoothSigma() const;
    void setEdgeDetectSmoothSigma(double sigma);
    double edgeDetectThresholdRatio() const;
    void setEdgeDetectThresholdRatio(double ratio);
    int edgeDetectPolarity() const;
    void setEdgeDetectPolarity(int polarity);

    int lastRawWidth() const;
    void setLastRawWidth(int w);
    int lastRawHeight() const;
    void setLastRawHeight(int h);
    int lastRawPixelType() const;
    void setLastRawPixelType(int type);
    bool lastRawBigEndian() const;
    void setLastRawBigEndian(bool bigEndian);
    int lastRawHeaderBytes() const;
    void setLastRawHeaderBytes(int bytes);

    bool fileExplorerSingleClickOpen() const;
    void setFileExplorerSingleClickOpen(bool enabled);

    // Image enhancement, calibration, restoration & fusion defaults
    bool defaultApplyOnRaw() const;
    void setDefaultApplyOnRaw(bool value);
    double autoWlLowPercent() const;
    void setAutoWlLowPercent(double pct);
    double autoWlHighPercent() const;
    void setAutoWlHighPercent(double pct);
    double defaultGamma() const;
    void setDefaultGamma(double gamma);
    int histogramBins() const;
    void setHistogramBins(int bins);
    bool filterLivePreview() const;
    void setFilterLivePreview(bool enabled);
    QString defectOverlayColor() const;
    void setDefectOverlayColor(const QString &hex);
    int defectOverlayOpacity() const;
    void setDefectOverlayOpacity(int percent);
    bool fftLogScaleDefault() const;
    void setFftLogScaleDefault(bool enabled);
    int multiImageAlignMode() const;
    void setMultiImageAlignMode(int mode);

    // Measurement appearance & units
    QString measurementColor() const;
    void setMeasurementColor(const QString &hex);
    QString measurementSelectedColor() const;
    void setMeasurementSelectedColor(const QString &hex);
    QString measurementTextColor() const;
    void setMeasurementTextColor(const QString &hex);
    QString measurementLabelBgColor() const;
    void setMeasurementLabelBgColor(const QString &hex);
    int measurementLineWidth() const;
    void setMeasurementLineWidth(int px);
    int measurementFontSize() const;
    void setMeasurementFontSize(int pt);
    int measurementOpacity() const;
    void setMeasurementOpacity(int percent);
    int measurementLabelBgOpacity() const;
    void setMeasurementLabelBgOpacity(int percent);
    int measurementHandleSize() const;
    void setMeasurementHandleSize(int px);
    int measurementUnit() const; // 0=Auto(mm/px), 1=mm, 2=um, 3=px
    void setMeasurementUnit(int unit);
    int measurementDecimals() const;
    void setMeasurementDecimals(int decimals);
    bool measurementShowStats() const;
    void setMeasurementShowStats(bool enabled);

    // Image crosshair defaults
    bool crosshairEnabledByDefault() const;
    void setCrosshairEnabledByDefault(bool enabled);
    QString crosshairColor() const;
    void setCrosshairColor(const QString &hex);
    int crosshairLineWidth() const;
    void setCrosshairLineWidth(int px);
    int crosshairLineStyle() const; // 0=Solid, 1=Dash, 2=DashDot
    void setCrosshairLineStyle(int style);
    int crosshairOpacity() const;
    void setCrosshairOpacity(int percent);
    int crosshairCenterGap() const;
    void setCrosshairCenterGap(int px);
    bool crosshairShowCoords() const;
    void setCrosshairShowCoords(bool enabled);

    // Custom RAW customer presets & custom user shortcuts (JSON strings)
    QString calibrationDirectory() const;
    void setCalibrationDirectory(const QString &directory);
    int frameAverageMode() const;
    void setFrameAverageMode(int mode);
    struct AcquisitionDefaults {
        int scanFlow = 1;
        int samples = 8;
        int averageFrames = 2;
        int discardFrames = 0;
        int aeosMode = 0;
        int aeosSearch = 0;
        int aeosBudgetSeconds = 180;
        QVariantMap aeosProfiles;
        bool autoRefreshDevicePanels = true;
    };
    bool autoRefreshDevicePanels() const { return autoRefreshDevicePanels_; }
    AcquisitionDefaults acquisitionDefaults() const;
    void setAcquisitionDefaults(const AcquisitionDefaults &defaults);

    QVariantMap filterDefaults(const QString &id) const;
    void setFilterDefaults(const QString &id, const QVariantMap &params);
    QString customRawPresetsJson() const;
    void setCustomRawPresetsJson(const QString &json);
    QString customShortcutsJson() const;
    void setCustomShortcutsJson(const QString &json);

    QStringList disabledPluginIds() const;
    void setDisabledPluginIds(const QStringList &ids);

    // 0 = Operator (default), 1 = MaintenanceEngineer, 2 = Admin
    int defaultStartupRole() const;
    void setDefaultStartupRole(int role);

    acq::CaptureOptions captureOptions() const;
    void setCaptureOptions(const acq::CaptureOptions &);
    void save();
    void reset();
    QString filePath() const { return filePath_; }

private:
    AppSettings();
    bool boolValue(const char *key, bool defaultValue) const;
    void setBoolValue(const char *key, bool value);

    std::unique_ptr<ScopedSettingsAdapter> settings_;
    QString filePath_;
    bool autoRefreshDevicePanels_ = true;
};

} // namespace ct
