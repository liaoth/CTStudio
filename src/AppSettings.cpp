#include "AppSettings.h"
#include "acquisition/CaptureOutput.h"

#include <workbench/SettingsStore.h>

#include <QDir>
#include <QStringList>
#include <QStandardPaths>

namespace ct {

class ScopedSettingsAdapter final {
public:
    ScopedSettingsAdapter()
        : store_({QStringLiteral("ctstudio"), QStringLiteral("CTStudioPreferences"),
                  QStringLiteral("CTStudio"), QStringLiteral("1.0"),
                  QStringLiteral("image")}) {}
    QVariant value(const QString &path, const QVariant &fallback = {}) const {
        const int slash = path.indexOf(QLatin1Char('/'));
        return store_.value(path.left(slash), path.mid(slash + 1), fallback);
    }
    void setValue(const QString &path, const QVariant &value) {
        const int slash = path.indexOf(QLatin1Char('/'));
        store_.setValue(path.left(slash), path.mid(slash + 1), value);
    }
    void remove(const QString &path) {
        const int slash = path.indexOf(QLatin1Char('/'));
        store_.remove(path.left(slash), path.mid(slash + 1));
    }
    void clear() { store_.clear(); }
    void sync() { store_.sync(); }
    QString filePath() const { return store_.filePath(); }
private:
    workbench::SettingsStore store_;
};

namespace {

constexpr auto kRestoreLayout = "general/restoreLayoutOnStartup";
constexpr auto kAutoSaveLayout = "general/autoSaveLayoutOnClose";
constexpr auto kMaximize = "general/maximizeOnStartup";
constexpr auto kConfirmCloseMultiple = "general/confirmCloseMultipleImages";
constexpr auto kConfirmExit = "general/confirmExit";
constexpr auto kFitNewImage = "general/fitNewImageWindow";
constexpr auto kThemeMode = "appearance/themeMode";
constexpr auto kLastImageDirectory = "paths/lastImageDirectory";
constexpr auto kMinimumLogLevel = "logging/minimumLevel";

constexpr bool kDefaultRestoreLayout = true;
constexpr bool kDefaultAutoSaveLayout = true;
constexpr bool kDefaultMaximize = true;
constexpr bool kDefaultConfirmCloseMultiple = true;
constexpr bool kDefaultConfirmExit = false;
constexpr bool kDefaultFitNewImage = true;
constexpr int kDefaultLogLevel = 2; // ct::logging::Level::Info

} // namespace

AppSettings &AppSettings::instance() {
    static AppSettings settings;
    return settings;
}

AppSettings::AppSettings() {
    settings_ = std::make_unique<ScopedSettingsAdapter>();
    filePath_ = settings_->filePath();
    autoRefreshDevicePanels_ = acquisitionDefaults().autoRefreshDevicePanels;
}

AppSettings::~AppSettings() = default;

acq::CaptureOptions AppSettings::captureOptions() const {
    auto root=settings_->value("capture/root").toString();
    if(root.isEmpty()) root=QStandardPaths::writableLocation(QStandardPaths::PicturesLocation)+"/CTStudio";
    return {root,settings_->value("capture/dr","tif").toString(),
                 settings_->value("capture/ct","tif").toString(),{},settings_->value("capture/cacheGiB",64).toInt()};
}

void AppSettings::setCaptureOptions(const acq::CaptureOptions &o) {
    settings_->setValue("capture/root",o.root);
    settings_->setValue("capture/dr",o.dr);
    settings_->setValue("capture/ct",o.ct);
    settings_->setValue("capture/cacheGiB",o.cacheGiB);
}

bool AppSettings::boolValue(const char *key, bool defaultValue) const {
    return settings_->value(QString::fromLatin1(key), defaultValue).toBool();
}

void AppSettings::setBoolValue(const char *key, bool value) {
    settings_->setValue(QString::fromLatin1(key), value);
}

bool AppSettings::restoreLayoutOnStartup() const {
    return boolValue(kRestoreLayout, kDefaultRestoreLayout);
}

void AppSettings::setRestoreLayoutOnStartup(bool value) {
    setBoolValue(kRestoreLayout, value);
}

bool AppSettings::autoSaveLayoutOnClose() const {
    return boolValue(kAutoSaveLayout, kDefaultAutoSaveLayout);
}

void AppSettings::setAutoSaveLayoutOnClose(bool value) {
    setBoolValue(kAutoSaveLayout, value);
}

bool AppSettings::maximizeOnStartup() const {
    return boolValue(kMaximize, kDefaultMaximize);
}

void AppSettings::setMaximizeOnStartup(bool value) {
    setBoolValue(kMaximize, value);
}

bool AppSettings::confirmCloseMultipleImages() const {
    return boolValue(kConfirmCloseMultiple, kDefaultConfirmCloseMultiple);
}

void AppSettings::setConfirmCloseMultipleImages(bool value) {
    setBoolValue(kConfirmCloseMultiple, value);
}

bool AppSettings::confirmExit() const {
    return boolValue(kConfirmExit, kDefaultConfirmExit);
}

void AppSettings::setConfirmExit(bool value) {
    setBoolValue(kConfirmExit, value);
}

AppSettings::CloseAction AppSettings::closeAction() const {
    const auto key = QStringLiteral("general/closeActionV1");
    if (!settings_->value(key).isValid()) {
        // Legacy tray was the default. Preserve explicitly configured full exit.
        return boolValue("general/minimizeToTrayOnClose", true)
            ? CloseAction::Tray : CloseAction::Exit;
    }
    const QString value = settings_->value(key).toString();
    if (value == QStringLiteral("exit")) return CloseAction::Exit;
    if (value == QStringLiteral("taskbar")) return CloseAction::Taskbar;
    return CloseAction::Tray;
}

void AppSettings::setCloseAction(CloseAction action) {
    settings_->setValue(QStringLiteral("general/closeActionV1"),
        action == CloseAction::Exit ? QStringLiteral("exit") :
        action == CloseAction::Tray ? QStringLiteral("tray") : QStringLiteral("taskbar"));
}

bool AppSettings::minimizeToTrayOnClose() const {
    return closeAction() == CloseAction::Tray;
}

void AppSettings::setMinimizeToTrayOnClose(bool value) {
    setCloseAction(value ? CloseAction::Tray : CloseAction::Exit);
}

bool AppSettings::trayMinimizeNotice() const {
    return boolValue("general/trayMinimizeNotice", true);
}

void AppSettings::setTrayMinimizeNotice(bool value) {
    setBoolValue("general/trayMinimizeNotice", value);
}

bool AppSettings::fitNewImageWindow() const {
    return boolValue(kFitNewImage, kDefaultFitNewImage);
}

void AppSettings::setFitNewImageWindow(bool value) {
    setBoolValue(kFitNewImage, value);
}

AppSettings::ThemeMode AppSettings::themeMode() const {
    const int value = settings_->value(QString::fromLatin1(kThemeMode), 0).toInt();
    return value >= 0 && value <= 3 ? static_cast<ThemeMode>(value)
                                   : ThemeMode::System;
}

int AppSettings::fontScale() const {
    const int value = settings_->value(QStringLiteral("appearance/fontScale"), 100).toInt();
    return value == 110 || value == 125 || value == 150 ? value : 100;
}

void AppSettings::setFontScale(int percent) {
    settings_->setValue(QStringLiteral("appearance/fontScale"),
                        percent == 110 || percent == 125 || percent == 150 ? percent : 100);
}

int AppSettings::interfaceDensity() const {
    return qBound(0, settings_->value(QStringLiteral("appearance/density"), 1).toInt(), 2);
}

void AppSettings::setInterfaceDensity(int density) {
    settings_->setValue(QStringLiteral("appearance/density"), qBound(0, density, 2));
}

bool AppSettings::highContrast() const { return boolValue("appearance/highContrast", false); }
void AppSettings::setHighContrast(bool enabled) { setBoolValue("appearance/highContrast", enabled); }

QString AppSettings::language() const {
    const QString raw = settings_->value(QStringLiteral("appearance/language"), QStringLiteral("zh_CN"))
                            .toString()
                            .trimmed()
                            .toLower();
    if (raw.startsWith(QStringLiteral("en"))) {
        return QStringLiteral("en_US");
    }
    return QStringLiteral("zh_CN");
}

void AppSettings::setLanguage(const QString &locale) {
    const QString lower = locale.trimmed().toLower();
    settings_->setValue(QStringLiteral("appearance/language"),
                        lower.startsWith(QStringLiteral("en")) ? QStringLiteral("en_US")
                                                               : QStringLiteral("zh_CN"));
}

bool AppSettings::reducedMotion() const { return boolValue("appearance/reducedMotion", false); }
void AppSettings::setReducedMotion(bool enabled) { setBoolValue("appearance/reducedMotion", enabled); }

void AppSettings::setThemeMode(ThemeMode mode) {
    settings_->setValue(QString::fromLatin1(kThemeMode), static_cast<int>(mode));
}

bool AppSettings::panelExpanded(const QString &key) const {
    return settings_->value(QStringLiteral("panels/") + key, true).toBool();
}

void AppSettings::setPanelExpanded(const QString &key, bool expanded) {
    settings_->setValue(QStringLiteral("panels/") + key, expanded);
}

QString AppSettings::lastImageDirectory() const {
    return settings_
        ->value(QString::fromLatin1(kLastImageDirectory), QString())
        .toString();
}

void AppSettings::setLastImageDirectory(const QString &directory) {
    settings_->setValue(QString::fromLatin1(kLastImageDirectory), directory);
}

QString AppSettings::exportDirectory() const {
    return settings_->value(QStringLiteral("paths/exportDirectory")).toString();
}
void AppSettings::setExportDirectory(const QString &directory) {
    settings_->setValue(QStringLiteral("paths/exportDirectory"), directory);
}
QString AppSettings::exportFormat() const {
    const QString value = settings_->value(QStringLiteral("image/exportFormat"),
                                           QStringLiteral("tiff")).toString();
    return QStringList{QStringLiteral("tiff"), QStringLiteral("png"),
                       QStringLiteral("bmp"), QStringLiteral("jpeg")}.contains(value)
               ? value : QStringLiteral("tiff");
}
void AppSettings::setExportFormat(const QString &format) {
    settings_->setValue(QStringLiteral("image/exportFormat"), format);
}
int AppSettings::exportContent() const {
    return qBound(0, settings_->value(QStringLiteral("image/exportContent"), 0).toInt(), 1);
}
void AppSettings::setExportContent(int content) {
    settings_->setValue(QStringLiteral("image/exportContent"), qBound(0, content, 1));
}
bool AppSettings::showPixelProbe() const { return boolValue("image/showPixelProbe", true); }
void AppSettings::setShowPixelProbe(bool enabled) { setBoolValue("image/showPixelProbe", enabled); }
bool AppSettings::showFullImageStatus() const { return boolValue("image/showFullImageStatus", false); }
void AppSettings::setShowFullImageStatus(bool enabled) { setBoolValue("image/showFullImageStatus", enabled); }
bool AppSettings::notificationsEnabled() const { return boolValue("notifications/enabled", true); }
void AppSettings::setNotificationsEnabled(bool enabled) { setBoolValue("notifications/enabled", enabled); }
bool AppSettings::notificationSound() const { return boolValue("notifications/sound", false); }
void AppSettings::setNotificationSound(bool enabled) { setBoolValue("notifications/sound", enabled); }
int AppSettings::logRetentionDays() const {
    const int value = settings_->value(QStringLiteral("logging/retentionDays"), 30).toInt();
    return value == 7 || value == 90 ? value : 30;
}
void AppSettings::setLogRetentionDays(int days) {
    settings_->setValue(QStringLiteral("logging/retentionDays"),
                        days == 7 || days == 90 ? days : 30);
}

int AppSettings::minimumLogLevel() const {
    const int value = settings_
                          ->value(QString::fromLatin1(kMinimumLogLevel),
                                  kDefaultLogLevel)
                          .toInt();
    return qBound(0, value, 5);
}

void AppSettings::setMinimumLogLevel(int level) {
    settings_->setValue(QString::fromLatin1(kMinimumLogLevel),
                        qBound(0, level, 5));
}

double AppSettings::defaultPixelSpacingMm() const {
    return qMax(0.0, settings_->value(QStringLiteral("metrology/defaultPixelSpacingMm"), 0.0).toDouble());
}
void AppSettings::setDefaultPixelSpacingMm(double mmPerPx) {
    settings_->setValue(QStringLiteral("metrology/defaultPixelSpacingMm"), qMax(0.0, mmPerPx));
}
bool AppSettings::edgeDetectEnabled() const {
    return boolValue("metrology/edgeDetectEnabled", true);
}
void AppSettings::setEdgeDetectEnabled(bool enabled) {
    setBoolValue("metrology/edgeDetectEnabled", enabled);
}
int AppSettings::edgeDetectMode() const {
    return qBound(0, settings_->value(QStringLiteral("metrology/edgeDetectMode"), 0).toInt(), 1);
}
void AppSettings::setEdgeDetectMode(int mode) {
    settings_->setValue(QStringLiteral("metrology/edgeDetectMode"), qBound(0, mode, 1));
}
int AppSettings::edgeDetectBandWidth() const {
    return qBound(1, settings_->value(QStringLiteral("metrology/edgeDetectBandWidth"), 5).toInt(), 21);
}
void AppSettings::setEdgeDetectBandWidth(int px) {
    settings_->setValue(QStringLiteral("metrology/edgeDetectBandWidth"), qBound(1, px, 21));
}
double AppSettings::edgeDetectSmoothSigma() const {
    return qBound(0.5, settings_->value(QStringLiteral("metrology/edgeDetectSmoothSigma"), 1.5).toDouble(), 5.0);
}
void AppSettings::setEdgeDetectSmoothSigma(double sigma) {
    settings_->setValue(QStringLiteral("metrology/edgeDetectSmoothSigma"), qBound(0.5, sigma, 5.0));
}
double AppSettings::edgeDetectThresholdRatio() const {
    return qBound(0.05, settings_->value(QStringLiteral("metrology/edgeDetectThresholdRatio"), 0.25).toDouble(), 0.85);
}
void AppSettings::setEdgeDetectThresholdRatio(double ratio) {
    settings_->setValue(QStringLiteral("metrology/edgeDetectThresholdRatio"), qBound(0.05, ratio, 0.85));
}
int AppSettings::edgeDetectPolarity() const {
    return qBound(0, settings_->value(QStringLiteral("metrology/edgeDetectPolarity"), 0).toInt(), 2);
}
void AppSettings::setEdgeDetectPolarity(int polarity) {
    settings_->setValue(QStringLiteral("metrology/edgeDetectPolarity"), qBound(0, polarity, 2));
}

int AppSettings::lastRawWidth() const {
    return qMax(1, settings_->value(QStringLiteral("rawImport/width"), 1024).toInt());
}
void AppSettings::setLastRawWidth(int w) {
    settings_->setValue(QStringLiteral("rawImport/width"), qMax(1, w));
}
int AppSettings::lastRawHeight() const {
    return qMax(1, settings_->value(QStringLiteral("rawImport/height"), 1024).toInt());
}
void AppSettings::setLastRawHeight(int h) {
    settings_->setValue(QStringLiteral("rawImport/height"), qMax(1, h));
}
int AppSettings::lastRawPixelType() const {
    return qBound(0, settings_->value(QStringLiteral("rawImport/pixelType"), 1).toInt(), 8);
}
void AppSettings::setLastRawPixelType(int type) {
    settings_->setValue(QStringLiteral("rawImport/pixelType"), qBound(0, type, 8));
}
bool AppSettings::lastRawBigEndian() const {
    return boolValue("rawImport/bigEndian", false);
}
void AppSettings::setLastRawBigEndian(bool bigEndian) {
    setBoolValue("rawImport/bigEndian", bigEndian);
}
int AppSettings::lastRawHeaderBytes() const {
    return qMax(0, settings_->value(QStringLiteral("rawImport/headerBytes"), 0).toInt());
}
void AppSettings::setLastRawHeaderBytes(int bytes) {
    settings_->setValue(QStringLiteral("rawImport/headerBytes"), qMax(0, bytes));
}

bool AppSettings::fileExplorerSingleClickOpen() const {
    return boolValue("files/singleClickOpen", true);
}
void AppSettings::setFileExplorerSingleClickOpen(bool enabled) {
    setBoolValue("files/singleClickOpen", enabled);
}

bool AppSettings::defaultApplyOnRaw() const {
    return boolValue("processing/defaultApplyOnRaw", true);
}
void AppSettings::setDefaultApplyOnRaw(bool value) {
    setBoolValue("processing/defaultApplyOnRaw", value);
}
double AppSettings::autoWlLowPercent() const {
    return qBound(0.0, settings_->value(QStringLiteral("processing/autoWlLowPercent"), 0.5).toDouble(), 20.0);
}
void AppSettings::setAutoWlLowPercent(double pct) {
    settings_->setValue(QStringLiteral("processing/autoWlLowPercent"), qBound(0.0, pct, 20.0));
}
double AppSettings::autoWlHighPercent() const {
    return qBound(80.0, settings_->value(QStringLiteral("processing/autoWlHighPercent"), 99.5).toDouble(), 100.0);
}
void AppSettings::setAutoWlHighPercent(double pct) {
    settings_->setValue(QStringLiteral("processing/autoWlHighPercent"), qBound(80.0, pct, 100.0));
}
double AppSettings::defaultGamma() const {
    return qBound(0.1, settings_->value(QStringLiteral("processing/defaultGamma"), 1.0).toDouble(), 5.0);
}
void AppSettings::setDefaultGamma(double gamma) {
    settings_->setValue(QStringLiteral("processing/defaultGamma"), qBound(0.1, gamma, 5.0));
}
int AppSettings::histogramBins() const {
    const int v = settings_->value(QStringLiteral("processing/histogramBins"), 256).toInt();
    return (v == 128 || v == 512) ? v : 256;
}
void AppSettings::setHistogramBins(int bins) {
    settings_->setValue(QStringLiteral("processing/histogramBins"),
                        (bins == 128 || bins == 512) ? bins : 256);
}
bool AppSettings::filterLivePreview() const {
    return boolValue("processing/filterLivePreview", true);
}
void AppSettings::setFilterLivePreview(bool enabled) {
    setBoolValue("processing/filterLivePreview", enabled);
}
QString AppSettings::defectOverlayColor() const {
    const QString c = settings_->value(QStringLiteral("processing/defectOverlayColor"), QStringLiteral("#FF3C3C")).toString();
    return c.isEmpty() ? QStringLiteral("#FF3C3C") : c;
}
void AppSettings::setDefectOverlayColor(const QString &hex) {
    settings_->setValue(QStringLiteral("processing/defectOverlayColor"), hex);
}
int AppSettings::defectOverlayOpacity() const {
    return qBound(10, settings_->value(QStringLiteral("processing/defectOverlayOpacity"), 75).toInt(), 100);
}
void AppSettings::setDefectOverlayOpacity(int percent) {
    settings_->setValue(QStringLiteral("processing/defectOverlayOpacity"), qBound(10, percent, 100));
}
bool AppSettings::fftLogScaleDefault() const {
    return boolValue("processing/fftLogScaleDefault", true);
}
void AppSettings::setFftLogScaleDefault(bool enabled) {
    setBoolValue("processing/fftLogScaleDefault", enabled);
}
int AppSettings::multiImageAlignMode() const {
    return qBound(0, settings_->value(QStringLiteral("processing/multiImageAlignMode"), 0).toInt(), 2);
}
void AppSettings::setMultiImageAlignMode(int mode) {
    settings_->setValue(QStringLiteral("processing/multiImageAlignMode"), qBound(0, mode, 2));
}

QString AppSettings::measurementColor() const {
    const QString c = settings_->value(QStringLiteral("metrology/color"), QStringLiteral("#3CE1FF")).toString();
    return c.isEmpty() ? QStringLiteral("#3CE1FF") : c;
}
void AppSettings::setMeasurementColor(const QString &hex) {
    settings_->setValue(QStringLiteral("metrology/color"), hex);
}
QString AppSettings::measurementSelectedColor() const {
    const QString c = settings_->value(QStringLiteral("metrology/selectedColor"), QStringLiteral("#FFBE32")).toString();
    return c.isEmpty() ? QStringLiteral("#FFBE32") : c;
}
void AppSettings::setMeasurementSelectedColor(const QString &hex) {
    settings_->setValue(QStringLiteral("metrology/selectedColor"), hex);
}
QString AppSettings::measurementTextColor() const {
    const QString c = settings_->value(QStringLiteral("metrology/textColor"), QStringLiteral("#F5F7FA")).toString();
    return c.isEmpty() ? QStringLiteral("#F5F7FA") : c;
}
void AppSettings::setMeasurementTextColor(const QString &hex) {
    settings_->setValue(QStringLiteral("metrology/textColor"), hex);
}
QString AppSettings::measurementLabelBgColor() const {
    const QString c = settings_->value(QStringLiteral("metrology/labelBgColor"), QStringLiteral("#12161E")).toString();
    return c.isEmpty() ? QStringLiteral("#12161E") : c;
}
void AppSettings::setMeasurementLabelBgColor(const QString &hex) {
    settings_->setValue(QStringLiteral("metrology/labelBgColor"), hex);
}
int AppSettings::measurementLineWidth() const {
    return qBound(1, settings_->value(QStringLiteral("metrology/lineWidth"), 2).toInt(), 8);
}
void AppSettings::setMeasurementLineWidth(int px) {
    settings_->setValue(QStringLiteral("metrology/lineWidth"), qBound(1, px, 8));
}
int AppSettings::measurementFontSize() const {
    return qBound(7, settings_->value(QStringLiteral("metrology/fontSize"), 10).toInt(), 24);
}
void AppSettings::setMeasurementFontSize(int pt) {
    settings_->setValue(QStringLiteral("metrology/fontSize"), qBound(7, pt, 24));
}
int AppSettings::measurementOpacity() const {
    return qBound(15, settings_->value(QStringLiteral("metrology/opacity"), 95).toInt(), 100);
}
void AppSettings::setMeasurementOpacity(int percent) {
    settings_->setValue(QStringLiteral("metrology/opacity"), qBound(15, percent, 100));
}
int AppSettings::measurementLabelBgOpacity() const {
    return qBound(0, settings_->value(QStringLiteral("metrology/labelBgOpacity"), 82).toInt(), 100);
}
void AppSettings::setMeasurementLabelBgOpacity(int percent) {
    settings_->setValue(QStringLiteral("metrology/labelBgOpacity"), qBound(0, percent, 100));
}
int AppSettings::measurementHandleSize() const {
    return qBound(3, settings_->value(QStringLiteral("metrology/handleSize"), 5).toInt(), 10);
}
void AppSettings::setMeasurementHandleSize(int px) {
    settings_->setValue(QStringLiteral("metrology/handleSize"), qBound(3, px, 10));
}
int AppSettings::measurementUnit() const {
    return qBound(0, settings_->value(QStringLiteral("metrology/unit"), 0).toInt(), 3);
}
void AppSettings::setMeasurementUnit(int unit) {
    settings_->setValue(QStringLiteral("metrology/unit"), qBound(0, unit, 3));
}
int AppSettings::measurementDecimals() const {
    return qBound(0, settings_->value(QStringLiteral("metrology/decimals"), 2).toInt(), 4);
}
void AppSettings::setMeasurementDecimals(int decimals) {
    settings_->setValue(QStringLiteral("metrology/decimals"), qBound(0, decimals, 4));
}
bool AppSettings::measurementShowStats() const {
    return boolValue("metrology/showStats", true);
}
void AppSettings::setMeasurementShowStats(bool enabled) {
    setBoolValue("metrology/showStats", enabled);
}

bool AppSettings::crosshairEnabledByDefault() const {
    return boolValue("crosshair/enabledByDefault", false);
}
void AppSettings::setCrosshairEnabledByDefault(bool enabled) {
    setBoolValue("crosshair/enabledByDefault", enabled);
}
QString AppSettings::crosshairColor() const {
    const QString c = settings_->value(QStringLiteral("crosshair/color"), QStringLiteral("#00E5A0")).toString();
    return c.isEmpty() ? QStringLiteral("#00E5A0") : c;
}
void AppSettings::setCrosshairColor(const QString &hex) {
    settings_->setValue(QStringLiteral("crosshair/color"), hex);
}
int AppSettings::crosshairLineWidth() const {
    return qBound(1, settings_->value(QStringLiteral("crosshair/lineWidth"), 1).toInt(), 8);
}
void AppSettings::setCrosshairLineWidth(int px) {
    settings_->setValue(QStringLiteral("crosshair/lineWidth"), qBound(1, px, 8));
}
int AppSettings::crosshairLineStyle() const {
    return qBound(0, settings_->value(QStringLiteral("crosshair/lineStyle"), 1).toInt(), 2);
}
void AppSettings::setCrosshairLineStyle(int style) {
    settings_->setValue(QStringLiteral("crosshair/lineStyle"), qBound(0, style, 2));
}
int AppSettings::crosshairOpacity() const {
    return qBound(15, settings_->value(QStringLiteral("crosshair/opacity"), 85).toInt(), 100);
}
void AppSettings::setCrosshairOpacity(int percent) {
    settings_->setValue(QStringLiteral("crosshair/opacity"), qBound(15, percent, 100));
}
int AppSettings::crosshairCenterGap() const {
    return qBound(0, settings_->value(QStringLiteral("crosshair/centerGap"), 8).toInt(), 40);
}
void AppSettings::setCrosshairCenterGap(int px) {
    settings_->setValue(QStringLiteral("crosshair/centerGap"), qBound(0, px, 40));
}
bool AppSettings::crosshairShowCoords() const {
    return boolValue("crosshair/showCoords", true);
}
void AppSettings::setCrosshairShowCoords(bool enabled) {
    setBoolValue("crosshair/showCoords", enabled);
}

QString AppSettings::calibrationDirectory() const {
    return settings_->value(QStringLiteral("processing/calibrationDirectory")).toString();
}

void AppSettings::setCalibrationDirectory(const QString &directory) {
    settings_->setValue(QStringLiteral("processing/calibrationDirectory"), directory);
}

int AppSettings::frameAverageMode() const {
    return qBound(0, settings_->value(QStringLiteral("processing/frameAverageMode"), 0).toInt(), 2);
}

void AppSettings::setFrameAverageMode(int mode) {
    settings_->setValue(QStringLiteral("processing/frameAverageMode"), qBound(0, mode, 2));
}

AppSettings::AcquisitionDefaults AppSettings::acquisitionDefaults() const {
    const auto values = settings_->value(QStringLiteral("acquisition/uiDefaultsV1")).toMap();
    AcquisitionDefaults result;
    result.scanFlow = qBound(0, values.value(QStringLiteral("scanFlow"), result.scanFlow).toInt(), 5);
    result.samples = qBound(1, values.value(QStringLiteral("samples"), result.samples).toInt(), 3600);
    result.averageFrames = qBound(1, values.value(QStringLiteral("averageFrames"), result.averageFrames).toInt(), 64);
    result.discardFrames = qBound(0, values.value(QStringLiteral("discardFrames"), result.discardFrames).toInt(), 16);
    result.aeosMode = qBound(0, values.value(QStringLiteral("aeosMode"), result.aeosMode).toInt(), 1);
    result.aeosSearch = qBound(0, values.value(QStringLiteral("aeosSearch"), result.aeosSearch).toInt(), 1);
    result.aeosBudgetSeconds = qBound(1, values.value(QStringLiteral("aeosBudgetSeconds"), result.aeosBudgetSeconds).toInt(), 86400);
    result.aeosProfiles = values.value(QStringLiteral("aeosProfiles")).toMap();
    result.autoRefreshDevicePanels = values.value(QStringLiteral("autoRefreshDevicePanels"), true).toBool();
    return result;
}

void AppSettings::setAcquisitionDefaults(const AcquisitionDefaults &defaults) {
    autoRefreshDevicePanels_ = defaults.autoRefreshDevicePanels;
    settings_->setValue(QStringLiteral("acquisition/uiDefaultsV1"), QVariantMap{
        {QStringLiteral("scanFlow"), defaults.scanFlow},
        {QStringLiteral("samples"), defaults.samples},
        {QStringLiteral("averageFrames"), defaults.averageFrames},
        {QStringLiteral("discardFrames"), defaults.discardFrames},
        {QStringLiteral("aeosMode"), defaults.aeosMode},
        {QStringLiteral("aeosSearch"), defaults.aeosSearch},
        {QStringLiteral("aeosBudgetSeconds"), defaults.aeosBudgetSeconds},
        {QStringLiteral("aeosProfiles"), defaults.aeosProfiles},
        {QStringLiteral("autoRefreshDevicePanels"), defaults.autoRefreshDevicePanels}});
}

QVariantMap AppSettings::filterDefaults(const QString &id) const {
    return settings_->value(QStringLiteral("filterDefaultsV1/") + QString::fromLatin1(id.toUtf8().toHex())).toMap();
}

void AppSettings::setFilterDefaults(const QString &id, const QVariantMap &params) {
    const auto key = QStringLiteral("filterDefaultsV1/") + QString::fromLatin1(id.toUtf8().toHex());
    if (params.isEmpty()) settings_->remove(key);
    else settings_->setValue(key, params);
}

QString AppSettings::customRawPresetsJson() const {
    return settings_->value(QStringLiteral("rawImport/customPresets"), QString()).toString();
}
void AppSettings::setCustomRawPresetsJson(const QString &json) {
    settings_->setValue(QStringLiteral("rawImport/customPresets"), json);
}
QString AppSettings::customShortcutsJson() const {
    return settings_->value(QStringLiteral("shortcuts/overrides"), QString()).toString();
}
void AppSettings::setCustomShortcutsJson(const QString &json) {
    settings_->setValue(QStringLiteral("shortcuts/overrides"), json);
}

QStringList AppSettings::disabledPluginIds() const {
    QStringList list = settings_->value(QStringLiteral("plugins/disabledIds")).toStringList();
    QStringList normalized;
    for (const QString &item : list) {
        const QString trimmed = item.trimmed();
        if (!trimmed.isEmpty() && !normalized.contains(trimmed)) {
            normalized.append(trimmed);
        }
    }
    return normalized;
}
void AppSettings::setDisabledPluginIds(const QStringList &ids) {
    QStringList normalized;
    for (const QString &item : ids) {
        const QString trimmed = item.trimmed();
        if (!trimmed.isEmpty() && !normalized.contains(trimmed)) {
            normalized.append(trimmed);
        }
    }
    settings_->setValue(QStringLiteral("plugins/disabledIds"), normalized);
}

int AppSettings::defaultStartupRole() const {
    return qBound(0, settings_->value(QStringLiteral("security/defaultStartupRole"), 0).toInt(), 2);
}

void AppSettings::setDefaultStartupRole(int role) {
    settings_->setValue(QStringLiteral("security/defaultStartupRole"), qBound(0, role, 2));
}

void AppSettings::save() { settings_->sync(); }

void AppSettings::reset() {
    settings_->clear();
    autoRefreshDevicePanels_ = true;
    settings_->sync();
}

AppearanceSettings AppSettings::appearanceSettings() const {
    AppearanceSettings s;
    s.themeMode = themeMode();
    s.fontScale = fontScale();
    s.interfaceDensity = interfaceDensity();
    s.highContrast = highContrast();
    s.language = language();
    s.reducedMotion = reducedMotion();
    return s;
}

void AppSettings::setAppearanceSettings(const AppearanceSettings &s) {
    setThemeMode(s.themeMode);
    setFontScale(s.fontScale);
    setInterfaceDensity(s.interfaceDensity);
    setHighContrast(s.highContrast);
    setLanguage(s.language);
    setReducedMotion(s.reducedMotion);
}

WorkspaceSettings AppSettings::workspaceSettings() const {
    WorkspaceSettings s;
    s.restoreLayoutOnStartup = restoreLayoutOnStartup();
    s.autoSaveLayoutOnClose = autoSaveLayoutOnClose();
    s.maximizeOnStartup = maximizeOnStartup();
    s.closeAction = closeAction();
    s.trayMinimizeNotice = trayMinimizeNotice();
    s.confirmCloseMultipleImages = confirmCloseMultipleImages();
    s.confirmExit = confirmExit();
    s.fileExplorerSingleClickOpen = fileExplorerSingleClickOpen();
    s.notificationsEnabled = notificationsEnabled();
    s.notificationSound = notificationSound();
    s.logRetentionDays = logRetentionDays();
    s.minimumLogLevel = minimumLogLevel();
    return s;
}

void AppSettings::setWorkspaceSettings(const WorkspaceSettings &s) {
    setRestoreLayoutOnStartup(s.restoreLayoutOnStartup);
    setAutoSaveLayoutOnClose(s.autoSaveLayoutOnClose);
    setMaximizeOnStartup(s.maximizeOnStartup);
    setCloseAction(s.closeAction);
    setTrayMinimizeNotice(s.trayMinimizeNotice);
    setConfirmCloseMultipleImages(s.confirmCloseMultipleImages);
    setConfirmExit(s.confirmExit);
    setFileExplorerSingleClickOpen(s.fileExplorerSingleClickOpen);
    setNotificationsEnabled(s.notificationsEnabled);
    setNotificationSound(s.notificationSound);
    setLogRetentionDays(s.logRetentionDays);
    setMinimumLogLevel(s.minimumLogLevel);
}

FileAndImageSettings AppSettings::fileAndImageSettings() const {
    FileAndImageSettings s;
    s.lastImageDirectory = lastImageDirectory();
    s.exportDirectory = exportDirectory();
    s.exportFormat = exportFormat();
    s.exportContent = exportContent();
    s.fitNewImageWindow = fitNewImageWindow();
    s.showPixelProbe = showPixelProbe();
    s.showFullImageStatus = showFullImageStatus();
    s.calibrationDirectory = calibrationDirectory();
    s.frameAverageMode = frameAverageMode();
    s.lastRawWidth = lastRawWidth();
    s.lastRawHeight = lastRawHeight();
    s.lastRawPixelType = lastRawPixelType();
    s.lastRawBigEndian = lastRawBigEndian();
    s.lastRawHeaderBytes = lastRawHeaderBytes();
    return s;
}

void AppSettings::setFileAndImageSettings(const FileAndImageSettings &s) {
    setLastImageDirectory(s.lastImageDirectory);
    setExportDirectory(s.exportDirectory);
    setExportFormat(s.exportFormat);
    setExportContent(s.exportContent);
    setFitNewImageWindow(s.fitNewImageWindow);
    setShowPixelProbe(s.showPixelProbe);
    setShowFullImageStatus(s.showFullImageStatus);
    setCalibrationDirectory(s.calibrationDirectory);
    setFrameAverageMode(s.frameAverageMode);
    setLastRawWidth(s.lastRawWidth);
    setLastRawHeight(s.lastRawHeight);
    setLastRawPixelType(s.lastRawPixelType);
    setLastRawBigEndian(s.lastRawBigEndian);
    setLastRawHeaderBytes(s.lastRawHeaderBytes);
}

ProcessingSettings AppSettings::processingSettings() const {
    ProcessingSettings s;
    s.defaultApplyOnRaw = defaultApplyOnRaw();
    s.autoWlLowPercent = autoWlLowPercent();
    s.autoWlHighPercent = autoWlHighPercent();
    s.defaultGamma = defaultGamma();
    s.histogramBins = histogramBins();
    s.filterLivePreview = filterLivePreview();
    s.defectOverlayColor = defectOverlayColor();
    s.defectOverlayOpacity = defectOverlayOpacity();
    s.fftLogScaleDefault = fftLogScaleDefault();
    s.multiImageAlignMode = multiImageAlignMode();
    return s;
}

void AppSettings::setProcessingSettings(const ProcessingSettings &s) {
    setDefaultApplyOnRaw(s.defaultApplyOnRaw);
    setAutoWlLowPercent(s.autoWlLowPercent);
    setAutoWlHighPercent(s.autoWlHighPercent);
    setDefaultGamma(s.defaultGamma);
    setHistogramBins(s.histogramBins);
    setFilterLivePreview(s.filterLivePreview);
    setDefectOverlayColor(s.defectOverlayColor);
    setDefectOverlayOpacity(s.defectOverlayOpacity);
    setFftLogScaleDefault(s.fftLogScaleDefault);
    setMultiImageAlignMode(s.multiImageAlignMode);
}

MetrologySettings AppSettings::metrologySettings() const {
    MetrologySettings s;
    s.defaultPixelSpacingMm = defaultPixelSpacingMm();
    s.edgeDetectEnabled = edgeDetectEnabled();
    s.edgeDetectMode = edgeDetectMode();
    s.edgeDetectBandWidth = edgeDetectBandWidth();
    s.edgeDetectSmoothSigma = edgeDetectSmoothSigma();
    s.edgeDetectThresholdRatio = edgeDetectThresholdRatio();
    s.edgeDetectPolarity = edgeDetectPolarity();
    s.measurementColor = measurementColor();
    s.measurementSelectedColor = measurementSelectedColor();
    s.measurementTextColor = measurementTextColor();
    s.measurementLabelBgColor = measurementLabelBgColor();
    s.measurementLineWidth = measurementLineWidth();
    s.measurementFontSize = measurementFontSize();
    s.measurementOpacity = measurementOpacity();
    s.measurementLabelBgOpacity = measurementLabelBgOpacity();
    s.measurementHandleSize = measurementHandleSize();
    s.measurementUnit = measurementUnit();
    s.measurementDecimals = measurementDecimals();
    s.measurementShowStats = measurementShowStats();
    s.crosshairEnabledByDefault = crosshairEnabledByDefault();
    s.crosshairColor = crosshairColor();
    s.crosshairLineWidth = crosshairLineWidth();
    s.crosshairLineStyle = crosshairLineStyle();
    s.crosshairOpacity = crosshairOpacity();
    s.crosshairCenterGap = crosshairCenterGap();
    s.crosshairShowCoords = crosshairShowCoords();
    return s;
}

void AppSettings::setMetrologySettings(const MetrologySettings &s) {
    setDefaultPixelSpacingMm(s.defaultPixelSpacingMm);
    setEdgeDetectEnabled(s.edgeDetectEnabled);
    setEdgeDetectMode(s.edgeDetectMode);
    setEdgeDetectBandWidth(s.edgeDetectBandWidth);
    setEdgeDetectSmoothSigma(s.edgeDetectSmoothSigma);
    setEdgeDetectThresholdRatio(s.edgeDetectThresholdRatio);
    setEdgeDetectPolarity(s.edgeDetectPolarity);
    setMeasurementColor(s.measurementColor);
    setMeasurementSelectedColor(s.measurementSelectedColor);
    setMeasurementTextColor(s.measurementTextColor);
    setMeasurementLabelBgColor(s.measurementLabelBgColor);
    setMeasurementLineWidth(s.measurementLineWidth);
    setMeasurementFontSize(s.measurementFontSize);
    setMeasurementOpacity(s.measurementOpacity);
    setMeasurementLabelBgOpacity(s.measurementLabelBgOpacity);
    setMeasurementHandleSize(s.measurementHandleSize);
    setMeasurementUnit(s.measurementUnit);
    setMeasurementDecimals(s.measurementDecimals);
    setMeasurementShowStats(s.measurementShowStats);
    setCrosshairEnabledByDefault(s.crosshairEnabledByDefault);
    setCrosshairColor(s.crosshairColor);
    setCrosshairLineWidth(s.crosshairLineWidth);
    setCrosshairLineStyle(s.crosshairLineStyle);
    setCrosshairOpacity(s.crosshairOpacity);
    setCrosshairCenterGap(s.crosshairCenterGap);
    setCrosshairShowCoords(s.crosshairShowCoords);
}

} // namespace ct
