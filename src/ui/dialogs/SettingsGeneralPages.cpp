#include "ui/dialogs/SettingsDialogInternal.h"

#include "AppSettings.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "i18n/TranslatorLoader.h"
#include "ui/dialogs/UserManualDialog.h"
#include "ui/theme/IconManager.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSpinBox>
#include <QStorageInfo>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <atomic>
#include <memory>
#include <thread>

namespace ct {

using settings_detail::CardBuilder;
using settings_detail::directoryField;
using settings_detail::noteLabel;

void SettingsDialog::buildAppearancePage() {
    auto *appearance = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Appearance & Accessibility"),
        QCoreApplication::translate(
            "CtStudio",
            "Adjust theme palette, UI font scale, density, language and accessibility options; theme changes preview immediately."),
        QStringLiteral("color"));
    CardBuilder displayCard(
        appearance, QCoreApplication::translate("CtStudio", "Theme & Typography"), this);

    themeCombo_ = new QComboBox(this);
    themeCombo_->setObjectName(QStringLiteral("SettingsTheme"));
    themeCombo_->setFixedWidth(200);
    themeCombo_->addItem(QCoreApplication::translate("CtStudio", "Follow System"), 0);
    themeCombo_->addItem(QCoreApplication::translate("CtStudio", "VS 2026 Light"), 1);
    themeCombo_->addItem(QCoreApplication::translate("CtStudio", "VS 2026 Dark"), 2);
    themeCombo_->addItem(QCoreApplication::translate("CtStudio", "VS 2026 Cool Breeze"), 3);
    displayCard.addRow(
        QCoreApplication::translate("CtStudio", "Color Theme"),
        QCoreApplication::translate(
            "CtStudio",
            "Visual Studio 2026 Fluent UI Dark, Light, or Cool Breeze engineering theme"),
        themeCombo_);

    fontScaleCombo_ = new QComboBox(this);
    fontScaleCombo_->setObjectName(QStringLiteral("SettingsFontScale"));
    fontScaleCombo_->setFixedWidth(200);
    for (int percent : {100, 110, 125, 150})
        fontScaleCombo_->addItem(QStringLiteral("%1%").arg(percent), percent);
    displayCard.addRow(
        QCoreApplication::translate("CtStudio", "Interface Scale"),
        QCoreApplication::translate(
            "CtStudio",
            "Proportionally scale interface text, title bar, and status bar metrics"),
        fontScaleCombo_);

    densityCombo_ = new QComboBox(this);
    densityCombo_->setObjectName(QStringLiteral("SettingsDensity"));
    densityCombo_->setFixedWidth(200);
    densityCombo_->addItem(QCoreApplication::translate("CtStudio", "Compact"), 0);
    densityCombo_->addItem(QCoreApplication::translate("CtStudio", "Balanced"), 1);
    densityCombo_->addItem(QCoreApplication::translate("CtStudio", "Comfortable"), 2);
    displayCard.addRow(
        QCoreApplication::translate("CtStudio", "Interface Density"),
        QCoreApplication::translate(
            "CtStudio", "Control vertical spacing of buttons, tables, and tab strips"),
        densityCombo_);

    languageCombo_ = new QComboBox(this);
    languageCombo_->setObjectName(QStringLiteral("SettingsLanguageCombo"));
    languageCombo_->setFixedWidth(200);
    languageCombo_->addItem(ct::i18n::tr("Chinese (Simplified)"), QStringLiteral("zh_CN"));
    languageCombo_->addItem(QStringLiteral("English (US)"), QStringLiteral("en_US"));
    displayCard.addRow(
        QCoreApplication::translate("CtStudio", "Display Language"),
        QCoreApplication::translate("CtStudio", "Select interface language (zh_CN / en_US)"),
        languageCombo_);

    languageRestartHint_ = noteLabel(
        QCoreApplication::translate("CtStudio", "Language changes apply on next startup of CTStudio."),
        this);
    languageRestartHint_->setObjectName(QStringLiteral("SettingsLanguageHint"));
    languageRestartHint_->setProperty("semanticRole", QStringLiteral("warning"));
    languageRestartHint_->setVisible(false);
    displayCard.addFullWidthRow(QString(), QString(), languageRestartHint_);

    contrastCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Enable High Contrast"), this);
    contrastCheck_->setObjectName(QStringLiteral("SettingsContrast"));
    displayCard.addRow(
        QCoreApplication::translate("CtStudio", "High Contrast Mode"),
        QCoreApplication::translate(
            "CtStudio",
            "Enhance text and control boundary contrast for low-light or accessibility needs"),
        contrastCheck_);

    reducedMotionCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Reduce motion animations"), this);
    reducedMotionCheck_->setObjectName(QStringLiteral("SettingsReducedMotion"));
    displayCard.addRow(
        QCoreApplication::translate("CtStudio", "Reduced Motion"),
        QCoreApplication::translate(
            "CtStudio",
            "Disable 80-120 ms smooth hover and banner transitions for instant feedback"),
        reducedMotionCheck_);
    appearance->addStretch();

    connect(themeCombo_, &QComboBox::currentIndexChanged, this, [this]() { applyPreview(); });
    connect(fontScaleCombo_, &QComboBox::currentIndexChanged, this, [this]() { applyPreview(); });
    connect(densityCombo_, &QComboBox::currentIndexChanged, this, [this]() { applyPreview(); });
    connect(contrastCheck_, &QCheckBox::toggled, this, [this]() { applyPreview(); });
    connect(languageCombo_, &QComboBox::currentIndexChanged, this, [this]() {
        if (languageRestartHint_) {
            const QString chosen = languageCombo_->currentData().toString();
            languageRestartHint_->setVisible(chosen != i18n::activeLocale());
        }
    });
}

void SettingsDialog::buildWorkspacePage() {
    auto *workspace = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Workspace"),
        QCoreApplication::translate(
            "CtStudio",
            "Manage multi-image layout persistence and accidental-close confirmations."),
        QStringLiteral("window"));
    CardBuilder startupCard(
        workspace, QCoreApplication::translate("CtStudio", "Startup and layout"), this);
    restoreLayoutCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
    startupCard.addRow(
        QCoreApplication::translate("CtStudio", "Restore the previous workspace"),
        QCoreApplication::translate(
            "CtStudio",
            "Restore dock panels, split views, image sources and view settings on startup."),
        restoreLayoutCheck_);
    autoSaveLayoutCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
    startupCard.addRow(
        QCoreApplication::translate("CtStudio", "Save layout on exit"),
        QCoreApplication::translate(
            "CtStudio", "Save the current workspace before closing the main window."),
        autoSaveLayoutCheck_);
    maximizeCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
    startupCard.addRow(
        QCoreApplication::translate("CtStudio", "Start maximized"),
        QCoreApplication::translate("CtStudio", "Maximize the main window on startup."),
        maximizeCheck_);

    CardBuilder confirmCard(
        workspace, QCoreApplication::translate("CtStudio", "Close and confirmation settings"), this);
    closeActionCombo_ = new QComboBox(this);
    closeActionCombo_->setObjectName(QStringLiteral("CloseAction"));
    using CloseAction = AppSettings::CloseAction;
    closeActionCombo_->addItem(QCoreApplication::translate("CtStudio", "Minimize to tray"),
                               static_cast<int>(CloseAction::Tray));
    closeActionCombo_->addItem(QCoreApplication::translate("CtStudio", "Minimize to taskbar"),
                               static_cast<int>(CloseAction::Taskbar));
    closeActionCombo_->addItem(QCoreApplication::translate("CtStudio", "Exit application"),
                               static_cast<int>(CloseAction::Exit));
    confirmCard.addRow(
        QCoreApplication::translate("CtStudio", "When clicking Close (×)"),
        QCoreApplication::translate("CtStudio", "Choose what happens when the main window closes."),
        closeActionCombo_);
    trayNoticeCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
#ifdef Q_OS_WIN
    auto *traySettings = new QPushButton(
        QCoreApplication::translate("CtStudio", "Taskbar settings"), this);
    connect(traySettings, &QPushButton::clicked, this, [] {
        QDesktopServices::openUrl(QUrl(QStringLiteral("ms-settings:taskbar")));
    });
    confirmCard.addRow(
        QCoreApplication::translate("CtStudio", "Tray icon visibility"),
        QCoreApplication::translate(
            "CtStudio",
            "To keep CTStudio beside the clock, drag its icon out of the hidden icons menu or enable it in taskbar settings."),
        traySettings);
#endif
    connect(closeActionCombo_, &QComboBox::currentIndexChanged, this, [this] {
        trayNoticeCheck_->setEnabled(
            closeActionCombo_->currentData().toInt() == static_cast<int>(CloseAction::Tray));
    });
    confirmCard.addRow(
        QCoreApplication::translate("CtStudio", "Show tray notification"),
        QCoreApplication::translate(
            "CtStudio", "Show a notification the first time the window minimizes to the tray."),
        trayNoticeCheck_);
    confirmMultipleCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
    confirmCard.addRow(
        QCoreApplication::translate("CtStudio", "Confirm closing multiple images"),
        QCoreApplication::translate("CtStudio", "Ask before closing multiple images at once."),
        confirmMultipleCheck_);
    confirmExitCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
    confirmCard.addRow(
        QCoreApplication::translate("CtStudio", "Confirm exit"),
        QCoreApplication::translate(
            "CtStudio", "Ask before exiting from the tray or with Ctrl+Q."),
        confirmExitCheck_);
    workspace->addStretch();
}

void SettingsDialog::buildFilesAndImagesPage() {
    auto *files = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Files & Images"),
        QCoreApplication::translate(
            "CtStudio",
            "Configure default image paths, initial viewer scaling, and export formats."),
        QStringLiteral("image"));
    CardBuilder dirCard(
        files, QCoreApplication::translate("CtStudio", "Default directories"), this);
    dirCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "Open images from"),
        QCoreApplication::translate("CtStudio", "Initial folder for the image picker"),
        directoryField(this, &imageDirectoryEdit_,
                       QCoreApplication::translate("CtStudio", "Select image directory"), true));
    imageDirectoryEdit_->setObjectName(QStringLiteral("SettingsOpenDirectory"));
    dirCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "Export images to"),
        QCoreApplication::translate("CtStudio", "Default folder for Save As"),
        directoryField(this, &exportDirectoryEdit_,
                       QCoreApplication::translate("CtStudio", "Select export directory"), true));
    exportDirectoryEdit_->setObjectName(QStringLiteral("SettingsExportDirectory"));

    dirCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "Acquisition folder"),
        QCoreApplication::translate("CtStudio", "Year / DR or CT / Run"),
        directoryField(this, &captureDirectory_,
                       QCoreApplication::translate("CtStudio", "Acquisition folder")));
    captureDirectory_->setObjectName(QStringLiteral("SettingsCaptureDirectory"));

    auto *formats = new QWidget(this);
    auto *formatRow = new QHBoxLayout(formats);
    formatRow->setContentsMargins(0, 0, 0, 0);
    captureDr_ = new QComboBox(formats);
    captureCt_ = new QComboBox(formats);
    for (auto *box : {captureDr_, captureCt_}) {
        box->addItem(QStringLiteral("TIFF 16-bit"), QStringLiteral("tif"));
        box->addItem(QStringLiteral("RAW 16-bit LE"), QStringLiteral("raw"));
    }
    captureDr_->addItem(QStringLiteral("PNG 16-bit"), QStringLiteral("png"));
    captureDr_->addItem(QStringLiteral("DICOM 16-bit"), QStringLiteral("dcm"));
    captureDr_->addItem(QStringLiteral("BMP 8-bit"), QStringLiteral("bmp"));
    captureDr_->addItem(QStringLiteral("JPEG 8-bit"), QStringLiteral("jpg"));
    formatRow->addWidget(new QLabel(QStringLiteral("DR"), formats));
    formatRow->addWidget(captureDr_, 1);
    formatRow->addWidget(new QLabel(QStringLiteral("CT"), formats));
    formatRow->addWidget(captureCt_, 1);
    auto *space = new QLabel(formats);
    formatRow->addWidget(space);
    auto *spaceTimer = new QTimer(this);
    spaceTimer->setSingleShot(true);
    spaceTimer->setInterval(200);
    auto spaceSeq = std::make_shared<std::atomic<quint64>>(0);
    QPointer<QLabel> spaceGuard(space);
    connect(spaceTimer, &QTimer::timeout, this, [this, spaceGuard, spaceSeq]() {
        if (!spaceGuard || !captureDirectory_) return;
        const QString path = captureDirectory_->text().trimmed();
        if (path.isEmpty()) {
            spaceGuard->clear();
            return;
        }
        const quint64 seq = spaceSeq->fetch_add(1, std::memory_order_acq_rel) + 1;
        std::thread([path, spaceGuard, spaceSeq, seq]() {
            QDir dir(path);
            while (!dir.exists() && dir.cdUp()) {}
            const qint64 n = QStorageInfo(dir).bytesAvailable();
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [spaceGuard, spaceSeq, seq, n]() {
                        if (!spaceGuard || spaceSeq->load(std::memory_order_acquire) != seq)
                            return;
                        spaceGuard->setText(
                            n > 0 ? QCoreApplication::translate("CtStudio", "%1 GB free")
                                        .arg(n / 1073741824., 0, 'f', 1)
                                  : QString());
                    },
                    Qt::QueuedConnection);
            }
        }).detach();
    });
    connect(captureDirectory_, &QLineEdit::textChanged, this, [spaceTimer](const QString &) {
        spaceTimer->start();
    });
    dirCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "Acquisition formats"), QString(), formats);

    captureCache_ = new QSpinBox(this);
    captureCache_->setObjectName(QStringLiteral("SettingsCaptureCache"));
    captureCache_->setRange(1, 192);
    captureCache_->setSuffix(QStringLiteral(" GiB"));
    dirCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "Image save cache"),
        QCoreApplication::translate(
            "CtStudio", "Allocated on demand with dynamic system memory reserve (1-16 GiB)"),
        captureCache_);

    CardBuilder raw(files, QCoreApplication::translate("CtStudio", "RAW import"), this);
    const auto rawNumber = [&](const QString &label, int low, int high) {
        auto *spin = new QSpinBox(this);
        spin->setRange(low, high);
        raw.addRow(label, {}, spin);
        return spin;
    };
    rawWidth_ = rawNumber(QCoreApplication::translate("CtStudio", "Width"), 1, 32768);
    rawWidth_->setObjectName(QStringLiteral("RawDefaultWidth"));
    rawHeight_ = rawNumber(QCoreApplication::translate("CtStudio", "Height"), 1, 32768);
    rawHeader_ = rawNumber(QCoreApplication::translate("CtStudio", "Header bytes"), 0, 16777216);
    rawType_ = new QComboBox(this);
    rawType_->addItems({QStringLiteral("UInt8"), QStringLiteral("UInt16"), QStringLiteral("Int16"),
                        QStringLiteral("Float32"), QStringLiteral("Int8"), QStringLiteral("UInt24"),
                        QStringLiteral("Int24"), QStringLiteral("UInt32"), QStringLiteral("Int32")});
    raw.addRow(QCoreApplication::translate("CtStudio", "Pixel type"), {}, rawType_);
    rawEndian_ = new QCheckBox(this);
    raw.addRow(QCoreApplication::translate("CtStudio", "Big endian"), {}, rawEndian_);

    CardBuilder imgCard(
        files, QCoreApplication::translate("CtStudio", "Viewer and export defaults"), this);
    fitNewImageCheck_ = new QCheckBox(
        QCoreApplication::translate("CtStudio", "Fit to window"), this);
    imgCard.addRow(
        QCoreApplication::translate("CtStudio", "Initial image zoom"),
        QCoreApplication::translate(
            "CtStudio", "Fit new images to the window or show them at 1:1."),
        fitNewImageCheck_);
    exportFormatCombo_ = new QComboBox(this);
    exportFormatCombo_->setFixedWidth(200);
    exportFormatCombo_->addItem(
        QCoreApplication::translate("CtStudio", "Lossless TIFF (*.tif)"), QStringLiteral("tiff"));
    exportFormatCombo_->addItem(QStringLiteral("PNG (*.png)"), QStringLiteral("png"));
    exportFormatCombo_->addItem(QStringLiteral("BMP (*.bmp)"), QStringLiteral("bmp"));
    exportFormatCombo_->addItem(QStringLiteral("JPEG (*.jpg)"), QStringLiteral("jpeg"));
    imgCard.addRow(
        QCoreApplication::translate("CtStudio", "Default export format"),
        QCoreApplication::translate(
            "CtStudio", "TIFF and PNG preserve 16-bit data. BMP and JPEG use 8-bit mapping."),
        exportFormatCombo_);
    exportContentCombo_ = new QComboBox(this);
    exportContentCombo_->setFixedWidth(200);
    exportContentCombo_->addItem(QCoreApplication::translate("CtStudio", "Original pixels"), 0);
    exportContentCombo_->addItem(QCoreApplication::translate("CtStudio", "Displayed image"), 1);
    imgCard.addRow(
        QCoreApplication::translate("CtStudio", "Default export content"),
        QCoreApplication::translate(
            "CtStudio", "Save original intensities or the displayed windowing and inversion."),
        exportContentCombo_);
    pixelProbeCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Show"), this);
    imgCard.addRow(
        QCoreApplication::translate("CtStudio", "Pixel probe in the image status bar"),
        QCoreApplication::translate(
            "CtStudio", "Show coordinates, original intensity and display value on hover."),
        pixelProbeCheck_);
    files->addStretch();
}

void SettingsDialog::buildNotificationsPage() {
    auto *notifications = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Notifications"),
        QCoreApplication::translate(
            "CtStudio",
            "Manage Windows system warning notifications and alert sounds; critical errors always appear in-app."),
        QStringLiteral("settings"));
    CardBuilder notifyCard(notifications, ct::i18n::tr("Windows System Notifications"), this);
    notificationsCheck_ = new QCheckBox(ct::i18n::tr("Enable"), this);
    notifyCard.addRow(ct::i18n::tr("Show system notifications for errors and warnings"),
                      ct::i18n::tr("Push desktop notifications when file I/O, layout restoration, or runtime errors occur"),
                      notificationsCheck_);
    soundCheck_ = new QCheckBox(ct::i18n::tr("Enable"), this);
    notifyCard.addRow(ct::i18n::tr("Notification sound"),
                      ct::i18n::tr("Play a system alert sound when showing desktop notifications"), soundCheck_);
    auto *testButton = new QPushButton(ct::i18n::tr("Send Test Notification"), this);
    testButton->setProperty("variant", QStringLiteral("secondary"));
    notifyCard.addRow(ct::i18n::tr("Notification channel test"),
                      ct::i18n::tr("Verify whether the Windows desktop notification service is available"), testButton);
    connect(testButton, &QPushButton::clicked, this, [this] {
        if (!NotificationManager::instance().notify(ct::i18n::tr("CTStudio Test Notification"),
                                                   ct::i18n::tr("System notifications are connected."), true))
            QMessageBox::information(
                this, ct::i18n::tr("System Notifications Unavailable"),
                ct::i18n::tr("Windows notifications are currently unavailable; in-app error alerts remain active."));
    });
    notifications->addWidget(
        noteLabel(ct::i18n::tr("Dual-source/dual-detector interlock trips, flashover alarms, and acquisition faults are automatically forwarded to both the Alarm Panel and desktop notifications."),
                  this));
    notifications->addStretch();
}

void SettingsDialog::buildDiagnosticsAndAboutPage() {
    auto *diagnostics = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Diagnostics & About"),
        QCoreApplication::translate(
            "CtStudio",
            "Configure log filtering and retention, export diagnostic bundles, and view version information."),
        QStringLiteral("text_bullet_list"));
    CardBuilder logCard(diagnostics, ct::i18n::tr("Logging & Diagnostics"), this);
    logLevelCombo_ = new QComboBox(this);
    logLevelCombo_->setFixedWidth(200);
    logLevelCombo_->addItem(ct::i18n::tr("All"), static_cast<int>(logging::Level::Trace));
    logLevelCombo_->addItem(ct::i18n::tr("Info & Above"), static_cast<int>(logging::Level::Info));
    logLevelCombo_->addItem(ct::i18n::tr("Warning & Above"), static_cast<int>(logging::Level::Warn));
    logLevelCombo_->addItem(ct::i18n::tr("Error"), static_cast<int>(logging::Level::Error));
    logCard.addRow(ct::i18n::tr("UI log level"),
                   ct::i18n::tr("Control the minimum severity displayed in the bottom Acquisition Log panel"), logLevelCombo_);
    retentionCombo_ = new QComboBox(this);
    retentionCombo_->setFixedWidth(200);
    for (int days : {7, 30, 90})
        retentionCombo_->addItem(ct::i18n::tr("%1 days").arg(days), days);
    logCard.addRow(ct::i18n::tr("Log retention period"),
                   ct::i18n::tr("Automatically prune rolled log files older than the retention window on startup"),
                   retentionCombo_);
    logFileLabel_ = noteLabel(QString(), this);
    logFileLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    logCard.addRow(ct::i18n::tr("Current log file"), QString(), logFileLabel_);
    auto *actions = new QWidget(this);
    auto *actionLayout = new QHBoxLayout(actions);
    actionLayout->setContentsMargins(0, 0, 0, 0);
    actionLayout->setSpacing(8);
    auto *openLog = new QPushButton(ct::i18n::tr("Open Log Folder"), actions);
    openLog->setProperty("variant", QStringLiteral("secondary"));
    auto *exportButton = new QPushButton(ct::i18n::tr("Export Diagnostic Info..."), actions);
    exportButton->setProperty("variant", QStringLiteral("secondary"));
    actionLayout->addWidget(openLog);
    actionLayout->addWidget(exportButton);
    actionLayout->addStretch();
    logCard.addFullWidthRow(QString(), QString(), actions);
    connect(openLog, &QPushButton::clicked, this, [] {
        const auto path = logging::logFilePath();
        if (!path.empty())
            QDesktopServices::openUrl(
                QUrl::fromLocalFile(QString::fromStdWString(path.parent_path().wstring())));
    });
    connect(exportButton, &QPushButton::clicked, this, &SettingsDialog::exportDiagnostics);

    CardBuilder aboutCard(diagnostics, ct::i18n::tr("About CTStudio"), this);
    auto *brandIcon = new QLabel(this);
    brandIcon->setPixmap(QIcon(QStringLiteral(":/ct/ctstudio.ico")).pixmap(48, 48));
    aboutCard.addFullWidthRow({}, {}, brandIcon);
    aboutLabel_ = noteLabel(QString(), this);
    aboutLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    aboutCard.addFullWidthRow(QString(), QString(), aboutLabel_);
    manualBtn_ = new QPushButton(
        QCoreApplication::translate("CtStudio", "Open User Manual"), this);
    manualBtn_->setObjectName(QStringLiteral("SettingsManualButton"));
    manualBtn_->setProperty("variant", QStringLiteral("secondary"));
    manualBtn_->setIcon(IconManager::instance().icon(QStringLiteral("document_bullet_list"), 16));
    connect(manualBtn_, &QPushButton::clicked, this, [this]() {
        UserManualDialog dialog(this);
        dialog.exec();
    });
    aboutCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "User Manual"),
        QCoreApplication::translate(
            "CtStudio", "Open the complete feature, operation and safety guide."),
        manualBtn_);
    diagnostics->addStretch();
}

} // namespace ct
