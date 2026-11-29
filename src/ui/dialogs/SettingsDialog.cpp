#include "ui/dialogs/SettingsDialog.h"

#include "AppSettings.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "ui/theme/ThemeManager.h"
#include "acquisition/AcquisitionRuntime.h"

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
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStackedWidget>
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

class CardBuilder final {
public:
    CardBuilder(QVBoxLayout *page, const QString &title, QWidget *parent) {
        auto *card = new QFrame(parent);
        card->setObjectName(QStringLiteral("SettingsCard"));
        layout_ = new QVBoxLayout(card);
        ui::bindStandardLayout(layout_);
        layout_->setSpacing(0);
        if (!title.isEmpty()) {
            auto *caption = new QLabel(title, card);
            caption->setObjectName(QStringLiteral("SettingsCardTitle"));
            layout_->addWidget(caption);
            layout_->addSpacing(8);
        }
        page->addWidget(card);
        card_ = card;
    }

    void addRow(const QString &title, const QString &desc, QWidget *control) {
        addDividerIfNeeded();
        auto *rowWidget = new QWidget(card_);
        auto *row = new QHBoxLayout(rowWidget);
        row->setContentsMargins(0, 10, 0, 10);
        row->setSpacing(16);
        auto *left = new QVBoxLayout;
        left->setContentsMargins(0, 0, 0, 0);
        left->setSpacing(2);
        auto *t = new QLabel(title, rowWidget);
        t->setWordWrap(true);
        t->setObjectName(QStringLiteral("SettingsRowTitle"));
        left->addWidget(t);
        if (!desc.isEmpty()) {
            auto *d = new QLabel(desc, rowWidget);
            d->setObjectName(QStringLiteral("SettingsRowDesc"));
            d->setWordWrap(true);
            left->addWidget(d);
        }
        row->addLayout(left, 1);
        if (control) {
            row->addWidget(control, 0, Qt::AlignVCenter);
        }
        layout_->addWidget(rowWidget);
    }

    void addFullWidthRow(const QString &title, const QString &desc, QWidget *widget) {
        addDividerIfNeeded();
        auto *block = new QWidget(card_);
        auto *col = new QVBoxLayout(block);
        col->setContentsMargins(0, 10, 0, 10);
        col->setSpacing(6);
        if (!title.isEmpty()) {
            auto *t = new QLabel(title, block);
            t->setWordWrap(true);
        t->setObjectName(QStringLiteral("SettingsRowTitle"));
            col->addWidget(t);
        }
        if (!desc.isEmpty()) {
            auto *d = new QLabel(desc, block);
            d->setObjectName(QStringLiteral("SettingsRowDesc"));
            d->setWordWrap(true);
            col->addWidget(d);
        }
        if (widget) col->addWidget(widget);
        layout_->addWidget(block);
    }

private:
    void addDividerIfNeeded() {
        if (rowCount_++ > 0) {
            auto *line = new QFrame(card_);
            line->setObjectName(QStringLiteral("PanelRowDivider"));
            layout_->addWidget(line);
        }
    }

    QFrame *card_ = nullptr;
    QVBoxLayout *layout_ = nullptr;
    int rowCount_ = 0;
};

QWidget *directoryField(QWidget *parent, QLineEdit **edit, const QString &title) {
    auto *row = new QWidget(parent);
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);
    *edit = new QLineEdit(row);
    (*edit)->setPlaceholderText(QStringLiteral("留空时默认使用上次访问位置"));
    auto *browse = new QPushButton(QStringLiteral("浏览…"), row);
    browse->setProperty("variant", QStringLiteral("secondary"));
    layout->addWidget(*edit, 1);
    layout->addWidget(browse);
    QObject::connect(browse, &QPushButton::clicked, row, [parent, edit, title]() {
        const QString path = QFileDialog::getExistingDirectory(
            parent, title, (*edit)->text(), QFileDialog::ShowDirsOnly);
        if (!path.isEmpty()) (*edit)->setText(path);
    });
    return row;
}

} // namespace

SettingsDialog::SettingsDialog(QWidget *parent, acq::AcquisitionRuntime *runtime)
    : QDialog(parent), runtime_(runtime) {
    auto &settings = AppSettings::instance();
    originalThemeMode_ = static_cast<int>(settings.themeMode());
    originalFontScale_ = settings.fontScale();
    originalDensity_ = settings.interfaceDensity();
    originalContrast_ = settings.highContrast();
    setWindowTitle(QStringLiteral("CTStudio 设置"));
    setMinimumSize(760, 500);
    buildUi();
    loadFromSettings();
    const QRect available = screen() ? screen()->availableGeometry()
                                     : QGuiApplication::primaryScreen()->availableGeometry();
    resize(qMin(1000, available.width() - 40), qMin(720, available.height() - 40));
}

void SettingsDialog::buildUi() {
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *body = new QWidget(this);
    auto *bodyLayout = new QHBoxLayout(body);
    bodyLayout->setContentsMargins(0, 0, 0, 0);
    bodyLayout->setSpacing(0);

    auto *sidebar = new QWidget(body);
    sidebar->setObjectName(QStringLiteral("SettingsSidebar"));
    const auto updateSidebar = [sidebar]() {
        sidebar->setFixedWidth(qMax(208, sidebar->fontMetrics().horizontalAdvance(QStringLiteral("外观与无障碍")) + 80));
    };
    updateSidebar();
    connect(&theme::Events::instance(), &theme::Events::changed, sidebar, updateSidebar);
    auto *sideLayout = new QVBoxLayout(sidebar);
    sideLayout->setContentsMargins(0, 18, 0, 12);
    sideLayout->setSpacing(10);

    auto *brandBox = new QWidget(sidebar);
    auto *brandLayout = new QVBoxLayout(brandBox);
    brandLayout->setContentsMargins(18, 0, 14, 6);
    brandLayout->setSpacing(2);
    auto *brandTitle = new QLabel(QStringLiteral("应用设置"), brandBox);
    brandTitle->setObjectName(QStringLiteral("SettingsBrandTitle"));
    auto *brandSub = new QLabel(QStringLiteral("CTStudio 工作站配置"), brandBox);
    brandSub->setObjectName(QStringLiteral("SettingsBrandSubtitle"));
    brandLayout->addWidget(brandTitle);
    brandLayout->addWidget(brandSub);
    sideLayout->addWidget(brandBox);

    auto *nav = new QListWidget(sidebar);
    nav->setObjectName(QStringLiteral("SettingsNav"));
    nav->setIconSize(QSize(18, 18));
    nav->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sideLayout->addWidget(nav, 1);
    bodyLayout->addWidget(sidebar);

    auto *stack = new QStackedWidget(body);
    stack->setObjectName(QStringLiteral("SettingsStack"));
    bodyLayout->addWidget(stack, 1);
    root->addWidget(body, 1);

    auto addPage = [nav, stack](const QString &name, const QString &subtitle,
                                const QString &iconName) {
        auto *item = new QListWidgetItem(
            IconManager::instance().icon(iconName, 18), name);
        nav->addItem(item);

        auto *scroll = new QScrollArea(stack);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto *page = new QWidget(scroll);
        auto *layout = new QVBoxLayout(page);
        ui::bindStandardLayout(layout);

        auto *header = new QWidget(page);
        auto *hLayout = new QVBoxLayout(header);
        hLayout->setContentsMargins(0, 0, 0, 4);
        hLayout->setSpacing(3);
        auto *titleLabel = new QLabel(name, header);
        titleLabel->setObjectName(QStringLiteral("SettingsPageTitle"));
        auto *subLabel = new QLabel(subtitle, header);
        subLabel->setObjectName(QStringLiteral("SettingsPageSubtitle"));
        hLayout->addWidget(titleLabel);
        subLabel->setWordWrap(true);
        hLayout->addWidget(subLabel);
        layout->addWidget(header);

        scroll->setWidget(page);
        stack->addWidget(scroll);
        return layout;
    };

    connect(nav, &QListWidget::currentRowChanged, stack,
            &QStackedWidget::setCurrentIndex);

    // 1. 外观与无障碍
    auto *appearance = addPage(
        QStringLiteral("外观与无障碍"),
        QStringLiteral("调整主题配色、界面字号与控件密度；改动即时预览，取消即回滚。"),
        QStringLiteral("color"));
    CardBuilder displayCard(appearance, QStringLiteral("主题与排版"), this);
    themeCombo_ = new QComboBox(this);
    themeCombo_->setObjectName(QStringLiteral("SettingsTheme"));
    themeCombo_->setFixedWidth(200);
    themeCombo_->addItem(QStringLiteral("跟随系统"), 0);
    themeCombo_->addItem(QStringLiteral("VS 2026 浅色"), 1);
    themeCombo_->addItem(QStringLiteral("VS 2026 深色"), 2);
    themeCombo_->addItem(QStringLiteral("VS 2026 冷风 (Cool Breeze)"), 3);
    displayCard.addRow(QStringLiteral("外观主题"),
                       QStringLiteral("Visual Studio 2026 Fluent UI 深色、浅色或冷风工程主题"), themeCombo_);

    fontScaleCombo_ = new QComboBox(this);
    fontScaleCombo_->setObjectName(QStringLiteral("SettingsFontScale"));
    fontScaleCombo_->setFixedWidth(200);
    for (int percent : {100, 110, 125, 150})
        fontScaleCombo_->addItem(QStringLiteral("%1%").arg(percent), percent);
    displayCard.addRow(QStringLiteral("界面字号"),
                       QStringLiteral("等比缩放界面文字、顶栏与状态栏高度"), fontScaleCombo_);

    densityCombo_ = new QComboBox(this);
    densityCombo_->setObjectName(QStringLiteral("SettingsDensity"));
    densityCombo_->setFixedWidth(200);
    densityCombo_->addItem(QStringLiteral("紧凑"), 0);
    densityCombo_->addItem(QStringLiteral("均衡"), 1);
    densityCombo_->addItem(QStringLiteral("宽松"), 2);
    displayCard.addRow(QStringLiteral("界面密度"),
                       QStringLiteral("控制按钮、表格与标签栏的垂直留白"), densityCombo_);

    contrastCheck_ = new QCheckBox(QStringLiteral("启用高对比度"), this);
    contrastCheck_->setObjectName(QStringLiteral("SettingsContrast"));
    displayCard.addRow(QStringLiteral("高对比度模式"),
                       QStringLiteral("强化文字与控件边界对比度，便于弱光或无障碍环境"),
                       contrastCheck_);
    appearance->addStretch();

    connect(themeCombo_, &QComboBox::currentIndexChanged, this,
            [this]() { applyPreview(); });
    connect(fontScaleCombo_, &QComboBox::currentIndexChanged, this,
            [this]() { applyPreview(); });
    connect(densityCombo_, &QComboBox::currentIndexChanged, this,
            [this]() { applyPreview(); });
    connect(contrastCheck_, &QCheckBox::toggled, this,
            [this]() { applyPreview(); });

    // 2. 工作区
    auto *workspace = addPage(
        QStringLiteral("工作区"),
        QStringLiteral("管理多图像布局的自动持久化与防误操作确认提示。"),
        QStringLiteral("window"));
    CardBuilder startupCard(workspace, QStringLiteral("启动与布局"), this);
    restoreLayoutCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    startupCard.addRow(QStringLiteral("启动时恢复上次工作区"),
                       QStringLiteral("下次启动时自动还原停靠分屏、图像来源与视图状态"),
                       restoreLayoutCheck_);
    autoSaveLayoutCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    startupCard.addRow(QStringLiteral("退出时自动保存布局"),
                       QStringLiteral("关闭主窗口前自动将当前工作区写入布局文件"),
                       autoSaveLayoutCheck_);
    maximizeCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    startupCard.addRow(QStringLiteral("启动时最大化窗口"),
                       QStringLiteral("下次启动主窗口时默认全屏最大化显示"),
                       maximizeCheck_);

    CardBuilder confirmCard(workspace, QStringLiteral("操作确认"), this);
    confirmMultipleCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    confirmCard.addRow(QStringLiteral("关闭多个图像窗口时确认"),
                       QStringLiteral("执行“关闭全部”等批量操作前弹出二次确认"),
                       confirmMultipleCheck_);
    confirmExitCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    confirmCard.addRow(QStringLiteral("退出应用时确认"),
                       QStringLiteral("点击关闭窗口或 Ctrl+Q 时确认是否退出"),
                       confirmExitCheck_);
    workspace->addStretch();

    // 3. 文件与图像
    auto *files = addPage(
        QStringLiteral("文件与图像"),
        QStringLiteral("配置默认图像读写路径、看片初始缩放与导出格式。"),
        QStringLiteral("image"));
    CardBuilder dirCard(files, QStringLiteral("默认目录"), this);
    dirCard.addFullWidthRow(
        QStringLiteral("打开图像目录"),
        QStringLiteral("文件选择器默认定位的图像源目录"),
        directoryField(this, &imageDirectoryEdit_, QStringLiteral("选择默认图像目录")));
    imageDirectoryEdit_->setObjectName(QStringLiteral("SettingsOpenDirectory"));
    dirCard.addFullWidthRow(
        QStringLiteral("导出图像目录"),
        QStringLiteral("“保存图像”另存为对话框的默认输出目录"),
        directoryField(this, &exportDirectoryEdit_, QStringLiteral("选择默认导出目录")));
    exportDirectoryEdit_->setObjectName(QStringLiteral("SettingsExportDirectory"));

    CardBuilder imgCard(files, QStringLiteral("视口与导出默认行为"), this);
    fitNewImageCheck_ = new QCheckBox(QStringLiteral("适应窗口"), this);
    imgCard.addRow(QStringLiteral("新打开图像初始缩放"),
                   QStringLiteral("勾选自动适应视口；取消则按 1:1 原始像素显示"),
                   fitNewImageCheck_);
    exportFormatCombo_ = new QComboBox(this);
    exportFormatCombo_->setFixedWidth(200);
    exportFormatCombo_->addItem(QStringLiteral("PNG (*.png)"), QStringLiteral("png"));
    exportFormatCombo_->addItem(QStringLiteral("TIFF (*.tif)"), QStringLiteral("tiff"));
    exportFormatCombo_->addItem(QStringLiteral("CTStudio 无损 CT (*.ctimg)"), QStringLiteral("ctimg"));
    exportFormatCombo_->addItem(QStringLiteral("BMP (*.bmp)"), QStringLiteral("bmp"));
    exportFormatCombo_->addItem(QStringLiteral("JPEG (*.jpg)"), QStringLiteral("jpeg"));
    imgCard.addRow(QStringLiteral("默认导出格式"),
                   QStringLiteral("PNG/TIFF 保留 16 位精度；BMP/JPEG 自动映射 8 位"),
                   exportFormatCombo_);
    exportContentCombo_ = new QComboBox(this);
    exportContentCombo_->setFixedWidth(200);
    exportContentCombo_->addItem(QStringLiteral("原始像素"), 0);
    exportContentCombo_->addItem(QStringLiteral("当前显示效果"), 1);
    imgCard.addRow(QStringLiteral("默认导出内容"),
                   QStringLiteral("选择保存源灰度数据或窗宽窗位/反相后的显示画面"),
                   exportContentCombo_);
    pixelProbeCheck_ = new QCheckBox(QStringLiteral("显示"), this);
    imgCard.addRow(QStringLiteral("图像信息栏像素探针"),
                   QStringLiteral("鼠标悬停图像时实时展示坐标、原始灰度值与显示值"),
                   pixelProbeCheck_);
    files->addStretch();

    // 4. 通知
    auto *notifications = addPage(
        QStringLiteral("通知"),
        QStringLiteral("管理系统级错误警告推送与提示音；关键错误始终在应用内展示。"),
        QStringLiteral("settings"));
    CardBuilder notifyCard(notifications, QStringLiteral("Windows 系统通知"), this);
    notificationsCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    notifyCard.addRow(QStringLiteral("显示错误与警告系统通知"),
                      QStringLiteral("发生文件读取、布局恢复等实际错误时推送桌面通知"),
                      notificationsCheck_);
    soundCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    notifyCard.addRow(QStringLiteral("通知提示音"),
                      QStringLiteral("弹出桌面通知时播放系统提示音"), soundCheck_);
    auto *testButton = new QPushButton(QStringLiteral("发送测试通知"), this);
    testButton->setProperty("variant", QStringLiteral("secondary"));
    notifyCard.addRow(QStringLiteral("通知通道测试"),
                      QStringLiteral("验证 Windows 桌面通知服务是否可用"), testButton);
    connect(testButton, &QPushButton::clicked, this, [this] {
        if (!NotificationManager::instance().notify(QStringLiteral("CTStudio 测试通知"),
                                                   QStringLiteral("系统通知已连接。"), true))
            QMessageBox::information(this, QStringLiteral("系统通知不可用"),
                                     QStringLiteral("Windows 当前未提供通知；应用内错误提示仍可用。"));
    });
    notifications->addWidget(note(QStringLiteral(
        "双源双探联锁阻断、飞弧告警与采集异常将自动同步推送到告警面板与桌面通知通道。"), this));
    notifications->addStretch();

    // 5. 诊断与关于
    auto *diagnostics = addPage(
        QStringLiteral("诊断与关于"),
        QStringLiteral("配置日志过滤与保留策略，导出排障包及查看软件版本信息。"),
        QStringLiteral("text_bullet_list"));
    CardBuilder logCard(diagnostics, QStringLiteral("日志与诊断"), this);
    logLevelCombo_ = new QComboBox(this);
    logLevelCombo_->setFixedWidth(200);
    logLevelCombo_->addItem(QStringLiteral("全部"), static_cast<int>(logging::Level::Trace));
    logLevelCombo_->addItem(QStringLiteral("信息及以上"), static_cast<int>(logging::Level::Info));
    logLevelCombo_->addItem(QStringLiteral("警告及以上"), static_cast<int>(logging::Level::Warn));
    logLevelCombo_->addItem(QStringLiteral("错误"), static_cast<int>(logging::Level::Error));
    logCard.addRow(QStringLiteral("界面日志级别"),
                   QStringLiteral("控制底部采集日志面板显示的最低日志等级"), logLevelCombo_);
    retentionCombo_ = new QComboBox(this);
    retentionCombo_->setFixedWidth(200);
    for (int days : {7, 30, 90})
        retentionCombo_->addItem(QStringLiteral("%1 天").arg(days), days);
    logCard.addRow(QStringLiteral("日志保留期限"),
                   QStringLiteral("启动时自动清理超过保留天数的历史滚动日志文件"),
                   retentionCombo_);
    logFileLabel_ = note(QString(), this);
    logFileLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    logCard.addRow(QStringLiteral("当前日志文件"), QString(), logFileLabel_);
    auto *actions = new QWidget(this);
    auto *actionLayout = new QHBoxLayout(actions);
    actionLayout->setContentsMargins(0, 0, 0, 0);
    actionLayout->setSpacing(8);
    auto *openLog = new QPushButton(QStringLiteral("打开日志目录"), actions);
    openLog->setProperty("variant", QStringLiteral("secondary"));
    auto *exportButton = new QPushButton(QStringLiteral("导出诊断信息…"), actions);
    exportButton->setProperty("variant", QStringLiteral("secondary"));
    actionLayout->addWidget(openLog);
    actionLayout->addWidget(exportButton);
    actionLayout->addStretch();
    logCard.addFullWidthRow(QString(), QString(), actions);
    connect(openLog, &QPushButton::clicked, this, [] {
        const auto path = logging::logFilePath();
        if (!path.empty()) QDesktopServices::openUrl(QUrl::fromLocalFile(
            QString::fromStdWString(path.parent_path().wstring())));
    });
    connect(exportButton, &QPushButton::clicked, this, &SettingsDialog::exportDiagnostics);

    CardBuilder aboutCard(diagnostics, QStringLiteral("关于 CTStudio"), this);
    aboutLabel_ = note(QString(), this);
    aboutLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    aboutCard.addFullWidthRow(QString(), QString(), aboutLabel_);
    diagnostics->addStretch();

    nav->setCurrentRow(0);

    // 底部操作栏
    auto *footer = new QWidget(this);
    footer->setObjectName(QStringLiteral("SettingsFooter"));
    auto *footerLayout = new QHBoxLayout(footer);
    footerLayout->setContentsMargins(20, 12, 20, 12);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok |
        QDialogButtonBox::Cancel | QDialogButtonBox::RestoreDefaults, footer);
    if (auto *ok = buttons->button(QDialogButtonBox::Ok)) {
        ok->setText(QStringLiteral("保存设置"));
        ok->setProperty("variant", QStringLiteral("primary"));
        ok->setDefault(true);
    }
    if (auto *cancel = buttons->button(QDialogButtonBox::Cancel)) {
        cancel->setText(QStringLiteral("取消"));
        cancel->setProperty("variant", QStringLiteral("secondary"));
    }
    if (auto *restore = buttons->button(QDialogButtonBox::RestoreDefaults)) {
        restore->setText(QStringLiteral("恢复默认"));
        restore->setProperty("variant", QStringLiteral("secondary"));
    }
    footerLayout->addWidget(buttons);
    root->addWidget(footer);

    connect(buttons, &QDialogButtonBox::accepted, this, [this] {
        if (saveToSettings()) accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked,
            this, &SettingsDialog::resetToDialogDefaults);
}

void SettingsDialog::applyPreview() {
    appearanceDirty_ = true;
    auto &settings = AppSettings::instance();
    settings.setFontScale(fontScaleCombo_->currentData().toInt());
    settings.setInterfaceDensity(densityCombo_->currentData().toInt());
    settings.setHighContrast(contrastCheck_->isChecked());
    const int mode = themeCombo_->currentIndex() >= 0
                         ? themeCombo_->currentData().toInt()
                         : static_cast<int>(settings.themeMode());
    theme::applyAppearance(mode);
}

void SettingsDialog::loadFromSettings() {
    auto &s = AppSettings::instance();
    const QSignalBlocker blockTheme(themeCombo_);
    const QSignalBlocker blockFont(fontScaleCombo_);
    const QSignalBlocker blockDensity(densityCombo_);
    const QSignalBlocker blockContrast(contrastCheck_);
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
    {
        const QSignalBlocker blockTheme(themeCombo_);
        const QSignalBlocker blockFont(fontScaleCombo_);
        const QSignalBlocker blockDensity(densityCombo_);
        const QSignalBlocker blockContrast(contrastCheck_);
        themeCombo_->setCurrentIndex(0);
        fontScaleCombo_->setCurrentIndex(fontScaleCombo_->findData(100));
        densityCombo_->setCurrentIndex(densityCombo_->findData(1));
        contrastCheck_->setChecked(false);
    }
    applyPreview();
    restoreLayoutCheck_->setChecked(true);
    autoSaveLayoutCheck_->setChecked(true);
    maximizeCheck_->setChecked(true);
    confirmMultipleCheck_->setChecked(true);
    confirmExitCheck_->setChecked(false);
    fitNewImageCheck_->setChecked(true);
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
    theme::applyAppearance(static_cast<int>(s.themeMode()));
    return true;
}

void SettingsDialog::reject() {
    if (!committed_ && appearanceDirty_) {
        auto &s = AppSettings::instance();
        s.setFontScale(originalFontScale_);
        s.setInterfaceDensity(originalDensity_);
        s.setHighContrast(originalContrast_);
        theme::applyAppearance(originalThemeMode_);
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
    if (runtime_) {
        const std::string extra =
            std::string("{\"activePair\":\"") +
            acq::toString(runtime_->devices().activePair()) +
            "\",\"systemState\":\"" +
            acq::toString(runtime_->devices().systemState()) + "\"}";
        std::string diagErr;
        runtime_->alarms().writeRedactedDiagnosticsFile(
            std::filesystem::path(
                QDir(directory).filePath(QStringLiteral("diagnostics.json")).toStdWString()),
            extra, &diagErr);
    }
    const auto logPath = logging::logFilePath();
    if (!logPath.empty()) {
        const QDir logs(QString::fromStdWString(logPath.parent_path().wstring()));
        const QString home = QDir::homePath();
        for (const QFileInfo &info : logs.entryInfoList({QStringLiteral("CTStudio.log*")}, QDir::Files)) {
            QFile input(info.absoluteFilePath());
            if (!input.open(QIODevice::ReadOnly | QIODevice::Text)) continue;
            std::string redacted = acq::AlarmAuditService::redactSensitiveText(
                input.readAll().toStdString());
            QString content = QString::fromUtf8(redacted.c_str());
            content.replace(home, QStringLiteral("<USER_HOME>"), Qt::CaseInsensitive);
            content.replace(QDir::toNativeSeparators(home), QStringLiteral("<USER_HOME>"),
                            Qt::CaseInsensitive);
            QFile output(QDir(directory).filePath(info.fileName() + QStringLiteral(".txt")));
            if (output.open(QIODevice::WriteOnly | QIODevice::Text))
                output.write(content.toUtf8());
        }
    }
    QMessageBox::information(this, QStringLiteral("诊断信息已导出"), directory);
}

} // namespace ct
