#include "SettingsDialog.h"

#include "AppSettings.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "Theme.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGuiApplication>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QTabWidget>
#include <QTextStream>
#include <QUrl>
#include <QVBoxLayout>

namespace ct {
namespace {

QLabel *note(const QString &text, QWidget *parent) {
    auto *label = new QLabel(text, parent);
    label->setObjectName(QStringLiteral("PanelNote"));
    label->setWordWrap(true);
    return label;
}

QFormLayout *group(QVBoxLayout *page, const QString &title) {
    auto *box = new QGroupBox(title);
    auto *form = new QFormLayout(box);
    form->setContentsMargins(16, 18, 16, 16);
    form->setHorizontalSpacing(20);
    form->setVerticalSpacing(12);
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    page->addWidget(box);
    return form;
}

QWidget *directoryField(QWidget *parent, QLineEdit **edit, const QString &title) {
    auto *row = new QWidget(parent);
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    *edit = new QLineEdit(row);
    (*edit)->setPlaceholderText(QStringLiteral("留空时使用上次位置"));
    auto *browse = new QPushButton(QStringLiteral("浏览…"), row);
    layout->addWidget(*edit, 1);
    layout->addWidget(browse);
    QObject::connect(browse, &QPushButton::clicked, row, [parent, edit, title]() {
        const QString path = QFileDialog::getExistingDirectory(
            parent, title, (*edit)->text(), QFileDialog::ShowDirsOnly |
                                              QFileDialog::DontUseNativeDialog);
        if (!path.isEmpty()) (*edit)->setText(path);
    });
    return row;
}

} // namespace

SettingsDialog::SettingsDialog(QWidget *parent) : QDialog(parent) {
    auto &settings = AppSettings::instance();
    originalThemeMode_ = static_cast<int>(settings.themeMode());
    originalFontScale_ = settings.fontScale();
    originalDensity_ = settings.interfaceDensity();
    originalContrast_ = settings.highContrast();
    setWindowTitle(QStringLiteral("设置"));
    setMinimumSize(700, 500);
    buildUi();
    loadFromSettings();
    const QRect available = screen() ? screen()->availableGeometry()
                                     : QGuiApplication::primaryScreen()->availableGeometry();
    resize(qMin(860, available.width() - 40), qMin(610, available.height() - 40));
}

void SettingsDialog::buildUi() {
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(18, 16, 18, 16);
    root->setSpacing(12);
    auto *tabs = new QTabWidget(this);
    tabs->setObjectName(QStringLiteral("SettingsTabs"));
    root->addWidget(tabs, 1);

    auto addPage = [tabs](const QString &name) {
        auto *scroll = new QScrollArea(tabs);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto *body = new QWidget(scroll);
        auto *layout = new QVBoxLayout(body);
        layout->setContentsMargins(12, 14, 12, 14);
        layout->setSpacing(14);
        scroll->setWidget(body);
        tabs->addTab(scroll, name);
        return layout;
    };

    auto *appearance = addPage(QStringLiteral("外观与无障碍"));
    auto *appearanceForm = group(appearance, QStringLiteral("显示"));
    themeCombo_ = new QComboBox(this);
    themeCombo_->setObjectName(QStringLiteral("SettingsTheme"));
    themeCombo_->addItem(QStringLiteral("跟随系统"), 0);
    themeCombo_->addItem(QStringLiteral("浅色"), 1);
    themeCombo_->addItem(QStringLiteral("深色"), 2);
    appearanceForm->addRow(QStringLiteral("外观主题"), themeCombo_);
    fontScaleCombo_ = new QComboBox(this);
    fontScaleCombo_->setObjectName(QStringLiteral("SettingsFontScale"));
    for (int percent : {100, 110, 125, 150})
        fontScaleCombo_->addItem(QStringLiteral("%1%").arg(percent), percent);
    appearanceForm->addRow(QStringLiteral("界面字号"), fontScaleCombo_);
    densityCombo_ = new QComboBox(this);
    densityCombo_->setObjectName(QStringLiteral("SettingsDensity"));
    densityCombo_->addItem(QStringLiteral("紧凑"), 0);
    densityCombo_->addItem(QStringLiteral("均衡"), 1);
    densityCombo_->addItem(QStringLiteral("宽松"), 2);
    appearanceForm->addRow(QStringLiteral("界面密度"), densityCombo_);
    contrastCheck_ = new QCheckBox(QStringLiteral("提高文字与控件边界对比度"), this);
    contrastCheck_->setObjectName(QStringLiteral("SettingsContrast"));
    appearanceForm->addRow(QStringLiteral("高对比度"), contrastCheck_);
    appearance->addWidget(note(QStringLiteral("这些选项会立即预览；取消设置将恢复原来的外观。"), this));
    appearance->addStretch();
    auto preview = [this]() {
        if (themeCombo_->currentIndex() >= 0)
            theme::setMode(themeCombo_->currentData().toInt());
        auto &settings = AppSettings::instance();
        settings.setFontScale(fontScaleCombo_->currentData().toInt());
        settings.setInterfaceDensity(densityCombo_->currentData().toInt());
        settings.setHighContrast(contrastCheck_->isChecked());
        theme::refreshAppearance();
    };
    connect(themeCombo_, &QComboBox::currentIndexChanged, this, preview);
    connect(fontScaleCombo_, &QComboBox::currentIndexChanged, this, preview);
    connect(densityCombo_, &QComboBox::currentIndexChanged, this, preview);
    connect(contrastCheck_, &QCheckBox::toggled, this, preview);

    auto *workspace = addPage(QStringLiteral("工作区"));
    auto *startup = group(workspace, QStringLiteral("启动与布局"));
    restoreLayoutCheck_ = new QCheckBox(QStringLiteral("启动时恢复上次工作区（下次启动生效）"), this);
    autoSaveLayoutCheck_ = new QCheckBox(QStringLiteral("退出时自动保存布局"), this);
    maximizeCheck_ = new QCheckBox(QStringLiteral("启动时最大化（下次启动生效）"), this);
    startup->addRow(restoreLayoutCheck_);
    startup->addRow(autoSaveLayoutCheck_);
    startup->addRow(maximizeCheck_);
    auto *confirmation = group(workspace, QStringLiteral("操作确认"));
    confirmMultipleCheck_ = new QCheckBox(QStringLiteral("关闭多个图像窗口时确认"), this);
    confirmExitCheck_ = new QCheckBox(QStringLiteral("退出应用时确认"), this);
    confirmation->addRow(confirmMultipleCheck_);
    confirmation->addRow(confirmExitCheck_);
    workspace->addStretch();

    auto *files = addPage(QStringLiteral("文件与图像"));
    auto *paths = group(files, QStringLiteral("目录"));
    paths->addRow(QStringLiteral("打开图像"), directoryField(this, &imageDirectoryEdit_,
                                                   QStringLiteral("选择默认图像目录")));
    imageDirectoryEdit_->setObjectName(QStringLiteral("SettingsOpenDirectory"));
    paths->addRow(QStringLiteral("导出图像"), directoryField(this, &exportDirectoryEdit_,
                                                   QStringLiteral("选择默认导出目录")));
    exportDirectoryEdit_->setObjectName(QStringLiteral("SettingsExportDirectory"));
    auto *image = group(files, QStringLiteral("图像默认行为"));
    fitNewImageCheck_ = new QCheckBox(QStringLiteral("新打开图像适应窗口；关闭时使用 1:1"), this);
    image->addRow(fitNewImageCheck_);
    exportFormatCombo_ = new QComboBox(this);
    exportFormatCombo_->addItem(QStringLiteral("PNG"), QStringLiteral("png"));
    exportFormatCombo_->addItem(QStringLiteral("TIFF"), QStringLiteral("tiff"));
    exportFormatCombo_->addItem(QStringLiteral("BMP"), QStringLiteral("bmp"));
    exportFormatCombo_->addItem(QStringLiteral("JPEG"), QStringLiteral("jpeg"));
    image->addRow(QStringLiteral("默认导出格式"), exportFormatCombo_);
    exportContentCombo_ = new QComboBox(this);
    exportContentCombo_->addItem(QStringLiteral("原始像素"), 0);
    exportContentCombo_->addItem(QStringLiteral("当前显示效果"), 1);
    image->addRow(QStringLiteral("默认导出内容"), exportContentCombo_);
    pixelProbeCheck_ = new QCheckBox(QStringLiteral("在图像信息栏显示像素探针"), this);
    image->addRow(pixelProbeCheck_);
    files->addStretch();

    auto *notifications = addPage(QStringLiteral("通知"));
    auto *notifyForm = group(notifications, QStringLiteral("Windows 通知"));
    notificationsCheck_ = new QCheckBox(QStringLiteral("对实际发生的错误和警告显示系统通知"), this);
    soundCheck_ = new QCheckBox(QStringLiteral("通知时播放提示音"), this);
    notifyForm->addRow(notificationsCheck_);
    notifyForm->addRow(soundCheck_);
    auto *testButton = new QPushButton(QStringLiteral("发送测试通知"), this);
    notifyForm->addRow(testButton);
    connect(testButton, &QPushButton::clicked, this, [this] {
        if (!NotificationManager::instance().notify(QStringLiteral("CTStudio 测试通知"),
                                                   QStringLiteral("系统通知已连接。"), true))
            QMessageBox::information(this, QStringLiteral("系统通知不可用"),
                                     QStringLiteral("Windows 当前未提供通知；应用内错误提示仍可用。"));
    });
    notifications->addWidget(note(QStringLiteral(
        "设备告警和任务完成尚无真实后端事件；接入后会使用同一通知设置。关键错误始终在应用内显示。"), this));
    notifications->addStretch();

    auto *diagnostics = addPage(QStringLiteral("诊断与关于"));
    auto *logging = group(diagnostics, QStringLiteral("日志"));
    logLevelCombo_ = new QComboBox(this);
    logLevelCombo_->addItem(QStringLiteral("全部"), static_cast<int>(logging::Level::Trace));
    logLevelCombo_->addItem(QStringLiteral("信息及以上"), static_cast<int>(logging::Level::Info));
    logLevelCombo_->addItem(QStringLiteral("警告及以上"), static_cast<int>(logging::Level::Warn));
    logLevelCombo_->addItem(QStringLiteral("错误"), static_cast<int>(logging::Level::Error));
    logging->addRow(QStringLiteral("界面日志级别"), logLevelCombo_);
    retentionCombo_ = new QComboBox(this);
    for (int days : {7, 30, 90})
        retentionCombo_->addItem(QStringLiteral("%1 天").arg(days), days);
    logging->addRow(QStringLiteral("日志保留期限"), retentionCombo_);
    logFileLabel_ = note(QString(), this);
    logFileLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    logging->addRow(QStringLiteral("日志文件"), logFileLabel_);
    auto *actions = new QWidget(this);
    auto *actionLayout = new QHBoxLayout(actions);
    actionLayout->setContentsMargins(0, 0, 0, 0);
    auto *openLog = new QPushButton(QStringLiteral("打开日志目录"), actions);
    auto *exportButton = new QPushButton(QStringLiteral("导出诊断信息…"), actions);
    actionLayout->addWidget(openLog);
    actionLayout->addWidget(exportButton);
    actionLayout->addStretch();
    logging->addRow(actions);
    connect(openLog, &QPushButton::clicked, this, [] {
        const auto path = logging::logFilePath();
        if (!path.empty()) QDesktopServices::openUrl(QUrl::fromLocalFile(
            QString::fromStdWString(path.parent_path().wstring())));
    });
    connect(exportButton, &QPushButton::clicked, this, &SettingsDialog::exportDiagnostics);
    auto *about = group(diagnostics, QStringLiteral("关于"));
    aboutLabel_ = note(QString(), this);
    aboutLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    about->addRow(aboutLabel_);
    diagnostics->addStretch();

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok |
        QDialogButtonBox::Cancel | QDialogButtonBox::RestoreDefaults, this);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("保存设置"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    buttons->button(QDialogButtonBox::RestoreDefaults)->setText(QStringLiteral("恢复默认"));
    root->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, [this] {
        if (saveToSettings()) accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked,
            this, &SettingsDialog::resetToDialogDefaults);
}

void SettingsDialog::loadFromSettings() {
    auto &s = AppSettings::instance();
    restoreLayoutCheck_->setChecked(s.restoreLayoutOnStartup());
    autoSaveLayoutCheck_->setChecked(s.autoSaveLayoutOnClose());
    maximizeCheck_->setChecked(s.maximizeOnStartup());
    confirmMultipleCheck_->setChecked(s.confirmCloseMultipleImages());
    confirmExitCheck_->setChecked(s.confirmExit());
    fitNewImageCheck_->setChecked(s.fitNewImageWindow());
    themeCombo_->setCurrentIndex(themeCombo_->findData(static_cast<int>(s.themeMode())));
    fontScaleCombo_->setCurrentIndex(fontScaleCombo_->findData(s.fontScale()));
    densityCombo_->setCurrentIndex(densityCombo_->findData(s.interfaceDensity()));
    contrastCheck_->setChecked(s.highContrast());
    imageDirectoryEdit_->setText(s.lastImageDirectory());
    exportDirectoryEdit_->setText(s.exportDirectory());
    exportFormatCombo_->setCurrentIndex(exportFormatCombo_->findData(s.exportFormat()));
    exportContentCombo_->setCurrentIndex(exportContentCombo_->findData(s.exportContent()));
    pixelProbeCheck_->setChecked(s.showPixelProbe());
    notificationsCheck_->setChecked(s.notificationsEnabled());
    soundCheck_->setChecked(s.notificationSound());
    logLevelCombo_->setCurrentIndex(logLevelCombo_->findData(s.minimumLogLevel()));
    retentionCombo_->setCurrentIndex(retentionCombo_->findData(s.logRetentionDays()));
    const auto path = logging::logFilePath();
    logFileLabel_->setText(path.empty() ? QStringLiteral("未初始化")
        : QString::fromStdWString(path.filename().wstring()));
    if (!path.empty()) logFileLabel_->setToolTip(QString::fromStdWString(path.wstring()));
    aboutLabel_->setText(QStringLiteral("CTStudio %1 · Qt %2\n"
        "Fluent Icons / SARibbon：MIT · QWindowKit：Apache-2.0 · Qt ADS：LGPL-2.1\n"
        "设置文件：%3")
        .arg(QCoreApplication::applicationVersion(), QString::fromLatin1(qVersion()),
             s.filePath()));
}

void SettingsDialog::resetToDialogDefaults() {
    restoreLayoutCheck_->setChecked(true);
    autoSaveLayoutCheck_->setChecked(true);
    maximizeCheck_->setChecked(false);
    confirmMultipleCheck_->setChecked(true);
    confirmExitCheck_->setChecked(false);
    fitNewImageCheck_->setChecked(true);
    themeCombo_->setCurrentIndex(0);
    fontScaleCombo_->setCurrentIndex(fontScaleCombo_->findData(100));
    densityCombo_->setCurrentIndex(densityCombo_->findData(1));
    contrastCheck_->setChecked(false);
    imageDirectoryEdit_->clear();
    exportDirectoryEdit_->clear();
    exportFormatCombo_->setCurrentIndex(0);
    exportContentCombo_->setCurrentIndex(0);
    pixelProbeCheck_->setChecked(true);
    notificationsCheck_->setChecked(true);
    soundCheck_->setChecked(false);
    logLevelCombo_->setCurrentIndex(logLevelCombo_->findData(static_cast<int>(logging::Level::Info)));
    retentionCombo_->setCurrentIndex(retentionCombo_->findData(30));
}

bool SettingsDialog::saveToSettings() {
    auto &s = AppSettings::instance();
    const auto validateDirectory = [this](QLineEdit *edit) {
        const QString path = edit->text().trimmed();
        if (path.isEmpty()) return true;
        if (QDir(path).exists()) return true;
        QMessageBox::warning(this, QStringLiteral("目录不可用"),
                             QStringLiteral("目录不存在：%1").arg(path));
        edit->setFocus();
        return false;
    };
    if (!validateDirectory(imageDirectoryEdit_) || !validateDirectory(exportDirectoryEdit_))
        return false;
    s.setRestoreLayoutOnStartup(restoreLayoutCheck_->isChecked());
    s.setAutoSaveLayoutOnClose(autoSaveLayoutCheck_->isChecked());
    s.setMaximizeOnStartup(maximizeCheck_->isChecked());
    s.setConfirmCloseMultipleImages(confirmMultipleCheck_->isChecked());
    s.setConfirmExit(confirmExitCheck_->isChecked());
    s.setFitNewImageWindow(fitNewImageCheck_->isChecked());
    s.setThemeMode(static_cast<AppSettings::ThemeMode>(themeCombo_->currentData().toInt()));
    s.setFontScale(fontScaleCombo_->currentData().toInt());
    s.setInterfaceDensity(densityCombo_->currentData().toInt());
    s.setHighContrast(contrastCheck_->isChecked());
    s.setLastImageDirectory(imageDirectoryEdit_->text().trimmed());
    s.setExportDirectory(exportDirectoryEdit_->text().trimmed());
    s.setExportFormat(exportFormatCombo_->currentData().toString());
    s.setExportContent(exportContentCombo_->currentData().toInt());
    s.setShowPixelProbe(pixelProbeCheck_->isChecked());
    s.setNotificationsEnabled(notificationsCheck_->isChecked());
    s.setNotificationSound(soundCheck_->isChecked());
    s.setMinimumLogLevel(logLevelCombo_->currentData().toInt());
    s.setLogRetentionDays(retentionCombo_->currentData().toInt());
    s.save();
    committed_ = true;
    theme::refreshAppearance();
    return true;
}

void SettingsDialog::reject() {
    if (!committed_) {
        auto &s = AppSettings::instance();
        s.setFontScale(originalFontScale_);
        s.setInterfaceDensity(originalDensity_);
        s.setHighContrast(originalContrast_);
        theme::setMode(originalThemeMode_);
        theme::refreshAppearance();
    }
    QDialog::reject();
}

void SettingsDialog::exportDiagnostics() {
    const QString parent = QFileDialog::getExistingDirectory(
        this, QStringLiteral("选择诊断信息导出目录"), QDir::homePath());
    if (parent.isEmpty()) return;
    const QString directory = QDir(parent).filePath(QStringLiteral("CTStudio-Diagnostics-") +
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
    if (!QDir().mkpath(directory)) {
        QMessageBox::warning(this, QStringLiteral("导出失败"), QStringLiteral("无法创建导出目录"));
        return;
    }
    QFile report(QDir(directory).filePath(QStringLiteral("report.txt")));
    if (!report.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QMessageBox::warning(this, QStringLiteral("导出失败"), report.errorString());
        return;
    }
    QTextStream stream(&report);
    stream << "CTStudio " << QCoreApplication::applicationVersion()
           << "\nQt " << qVersion()
           << "\nTheme mode " << static_cast<int>(AppSettings::instance().themeMode())
           << "\nFont scale " << AppSettings::instance().fontScale()
           << "\nDensity " << AppSettings::instance().interfaceDensity()
           << "\nLog retention days " << AppSettings::instance().logRetentionDays() << "\n";
    report.close();
    const auto logPath = logging::logFilePath();
    if (!logPath.empty()) {
        const QDir logs(QString::fromStdWString(logPath.parent_path().wstring()));
        const QString home = QDir::homePath();
        for (const QFileInfo &info : logs.entryInfoList({QStringLiteral("CTStudio.log*")}, QDir::Files)) {
            QFile input(info.absoluteFilePath());
            if (!input.open(QIODevice::ReadOnly | QIODevice::Text)) continue;
            QString content = QString::fromUtf8(input.readAll());
            content.replace(home, QStringLiteral("<用户目录>"), Qt::CaseInsensitive);
            content.replace(QDir::toNativeSeparators(home), QStringLiteral("<用户目录>"),
                            Qt::CaseInsensitive);
            QFile output(QDir(directory).filePath(info.fileName() + QStringLiteral(".txt")));
            if (output.open(QIODevice::WriteOnly | QIODevice::Text))
                output.write(content.toUtf8());
        }
    }
    QMessageBox::information(this, QStringLiteral("诊断信息已导出"), directory);
}

} // namespace ct
