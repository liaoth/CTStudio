#include "AppSettings.h"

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
constexpr bool kDefaultMaximize = false;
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
}

AppSettings::~AppSettings() = default;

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

bool AppSettings::fitNewImageWindow() const {
    return boolValue(kFitNewImage, kDefaultFitNewImage);
}

void AppSettings::setFitNewImageWindow(bool value) {
    setBoolValue(kFitNewImage, value);
}

AppSettings::ThemeMode AppSettings::themeMode() const {
    const int value = settings_->value(QString::fromLatin1(kThemeMode), 0).toInt();
    return value >= 0 && value <= 2 ? static_cast<ThemeMode>(value)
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
                                           QStringLiteral("png")).toString();
    return QStringList{QStringLiteral("png"), QStringLiteral("tiff"),
                       QStringLiteral("bmp"), QStringLiteral("jpeg")}.contains(value)
               ? value : QStringLiteral("png");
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

void AppSettings::save() { settings_->sync(); }

void AppSettings::reset() {
    settings_->clear();
    settings_->sync();
}

} // namespace ct
