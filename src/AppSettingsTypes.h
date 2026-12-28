#pragma once

#include <QString>
#include <QVariantMap>

namespace ct {

enum class ThemeMode { System = 0, Light = 1, Dark = 2, CoolBreeze = 3 };
enum class CloseAction { Exit, Tray, Taskbar };

struct AppearanceSettings {
    ThemeMode themeMode = ThemeMode::System;
    int fontScale = 100;
    int interfaceDensity = 1;
    bool highContrast = false;
    QString language = QStringLiteral("zh_CN");
    bool reducedMotion = false;
};

enum class WorkstationMode { Single, Acquisition, Reconstruction };
struct WorkstationSettings {
    WorkstationMode mode = WorkstationMode::Single;
    QString progressRoot;
    QString receiverConfig;
    QString localConfig;
    bool receives() const {
        return (mode==WorkstationMode::Reconstruction && !receiverConfig.isEmpty()) ||
               (mode==WorkstationMode::Single && !localConfig.isEmpty());
    }
    bool tracksProgress() const {
        return receives() || (mode==WorkstationMode::Acquisition && !progressRoot.isEmpty());
    }
    bool retainsCache() const { return mode==WorkstationMode::Acquisition || receives(); }
};

struct WorkspaceSettings {
    bool restoreLayoutOnStartup = true;
    bool autoSaveLayoutOnClose = true;
    bool maximizeOnStartup = true;
    CloseAction closeAction = CloseAction::Tray;
    bool trayMinimizeNotice = true;
    bool confirmCloseMultipleImages = true;
    bool confirmExit = false;
    bool fileExplorerSingleClickOpen = true;
    bool notificationsEnabled = true;
    bool notificationSound = false;
    int logRetentionDays = 30;
    int minimumLogLevel = 2;
};

struct FileAndImageSettings {
    QString lastImageDirectory;
    QString exportDirectory;
    QString exportFormat = QStringLiteral("tiff");
    int exportContent = 0;
    bool fitNewImageWindow = true;
    bool showPixelProbe = true;
    bool showFullImageStatus = false;
    QString calibrationDirectory;
    int frameAverageMode = 0;
    int lastRawWidth = 1024;
    int lastRawHeight = 1024;
    int lastRawPixelType = 1;
    bool lastRawBigEndian = false;
    int lastRawHeaderBytes = 0;
};

struct ProcessingSettings {
    bool defaultApplyOnRaw = true;
    double autoWlLowPercent = 0.5;
    double autoWlHighPercent = 99.5;
    double defaultGamma = 1.0;
    int histogramBins = 256;
    bool filterLivePreview = true;
    QString defectOverlayColor = QStringLiteral("#FF3C3C");
    int defectOverlayOpacity = 75;
    bool fftLogScaleDefault = true;
    int multiImageAlignMode = 0;
};

struct MetrologySettings {
    double defaultPixelSpacingMm = 0.0;
    bool edgeDetectEnabled = true;
    int edgeDetectMode = 0;
    int edgeDetectBandWidth = 5;
    double edgeDetectSmoothSigma = 1.5;
    double edgeDetectThresholdRatio = 0.25;
    int edgeDetectPolarity = 0;

    QString measurementColor = QStringLiteral("#3CE1FF");
    QString measurementSelectedColor = QStringLiteral("#FFBE32");
    QString measurementTextColor = QStringLiteral("#F5F7FA");
    QString measurementLabelBgColor = QStringLiteral("#12161E");
    int measurementLineWidth = 2;
    int measurementFontSize = 10;
    int measurementOpacity = 95;
    int measurementLabelBgOpacity = 82;
    int measurementHandleSize = 5;
    int measurementUnit = 0;
    int measurementDecimals = 2;
    bool measurementShowStats = true;

    bool crosshairEnabledByDefault = false;
    QString crosshairColor = QStringLiteral("#00E5A0");
    int crosshairLineWidth = 1;
    int crosshairLineStyle = 1;
    int crosshairOpacity = 85;
    int crosshairCenterGap = 8;
    bool crosshairShowCoords = true;
};

} // namespace ct
