#pragma once

// Small INI-backed settings store for common desktop application preferences.
// The file lives under QStandardPaths::AppConfigLocation so it is independent
// from the image workspace layout JSON and from the log directory.

#include <QString>

#include <memory>

namespace ct {

class ScopedSettingsAdapter;

class AppSettings final {
public:
    enum class ThemeMode { System = 0, Light = 1, Dark = 2 };
    static AppSettings &instance();

    ~AppSettings();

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
    bool notificationsEnabled() const;
    void setNotificationsEnabled(bool enabled);
    bool notificationSound() const;
    void setNotificationSound(bool enabled);
    int logRetentionDays() const;
    void setLogRetentionDays(int days);

    int minimumLogLevel() const;
    void setMinimumLogLevel(int level);

    void save();
    void reset();
    QString filePath() const { return filePath_; }

private:
    AppSettings();
    bool boolValue(const char *key, bool defaultValue) const;
    void setBoolValue(const char *key, bool value);

    std::unique_ptr<ScopedSettingsAdapter> settings_;
    QString filePath_;
};

} // namespace ct
