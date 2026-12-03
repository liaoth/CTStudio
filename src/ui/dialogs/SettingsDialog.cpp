#include "ui/dialogs/SettingsDialog.h"

#include "AppSettings.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "ui/theme/ThemeManager.h"
#include "acquisition/AcquisitionRuntime.h"

#include <workbench/CommandRegistry.h>

#include <QAction>
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequenceEdit>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTableWidget>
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

SettingsDialog::SettingsDialog(QWidget *parent, acq::AcquisitionRuntime *runtime,
                               workbench::CommandRegistry *commands)
    : QDialog(parent), runtime_(runtime), commands_(commands) {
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
    nav_ = nav;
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

    CardBuilder confirmCard(workspace, QStringLiteral("关闭与操作确认"), this);
    closeActionCombo_ = new QComboBox(this);
    closeActionCombo_->setFixedWidth(200);
    closeActionCombo_->addItem(QStringLiteral("最小化到系统托盘"), 1);
    closeActionCombo_->addItem(QStringLiteral("直接退出软件"), 0);
    confirmCard.addRow(QStringLiteral("点击关闭按钮 (×)"),
                       QStringLiteral("选择主窗口点击关闭时是缩小为托盘图标还是直接退出"),
                       closeActionCombo_);
    trayNoticeCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    confirmCard.addRow(QStringLiteral("最小化到托盘时提示"),
                       QStringLiteral("首次缩小为系统托盘图标时显示一次气泡提醒"),
                       trayNoticeCheck_);
    confirmMultipleCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    confirmCard.addRow(QStringLiteral("关闭多个图像窗口时确认"),
                       QStringLiteral("执行“关闭全部”等批量操作前弹出二次确认"),
                       confirmMultipleCheck_);
    confirmExitCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    confirmCard.addRow(QStringLiteral("退出应用时确认"),
                       QStringLiteral("从托盘或 Ctrl+Q 退出时确认是否退出"),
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
    exportFormatCombo_->addItem(QStringLiteral("无损 TIFF (*.tif)"), QStringLiteral("tiff"));
    exportFormatCombo_->addItem(QStringLiteral("PNG (*.png)"), QStringLiteral("png"));
    exportFormatCombo_->addItem(QStringLiteral("BMP (*.bmp)"), QStringLiteral("bmp"));
    exportFormatCombo_->addItem(QStringLiteral("JPEG (*.jpg)"), QStringLiteral("jpeg"));
    imgCard.addRow(QStringLiteral("默认导出格式"),
                   QStringLiteral("TIFF/PNG 保留 16 位无损精度；BMP/JPEG 自动映射 8 位"),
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

    auto makeColorPicker = [this](const QString &title) {
        auto *btn = new QPushButton(this);
        btn->setFixedWidth(120);
        connect(btn, &QPushButton::clicked, this, [this, btn, title]() {
            const QColor cur(btn->property("colorHex").toString());
            const QColor picked = QColorDialog::getColor(cur.isValid() ? cur : Qt::cyan, this, title);
            if (picked.isValid()) setColorButtonHex(btn, picked.name());
        });
        return btn;
    };

    // 4. 图像处理（增强与校准、高级复原与融合）
    auto *processing = addPage(
        QStringLiteral("图像处理"),
        QStringLiteral("配置图像增强、校准、窗宽拉伸、频域滤波与多图融合的默认参数。"),
        QStringLiteral("wand"));
    CardBuilder enhanceCard(processing, QStringLiteral("增强与显示映射"), this);
    procApplyRawCheck_ = new QCheckBox(QStringLiteral("基于原始像素执行"), this);
    enhanceCard.addRow(QStringLiteral("默认滤波作用基准"),
                       QStringLiteral("勾选时算法默认在原始未修改像素上执行，取消则在当前结果上叠加"),
                       procApplyRawCheck_);
    procAutoWlLowSpin_ = new QDoubleSpinBox(this);
    procAutoWlLowSpin_->setRange(0.0, 20.0);
    procAutoWlLowSpin_->setDecimals(2);
    procAutoWlLowSpin_->setSingleStep(0.1);
    procAutoWlLowSpin_->setSuffix(QStringLiteral(" %"));
    procAutoWlLowSpin_->setFixedWidth(130);
    enhanceCard.addRow(QStringLiteral("自动窗宽下限裁剪"),
                       QStringLiteral("自动拉伸窗宽窗位时忽略最暗像素的百分位比例"),
                       procAutoWlLowSpin_);
    procAutoWlHighSpin_ = new QDoubleSpinBox(this);
    procAutoWlHighSpin_->setRange(80.0, 100.0);
    procAutoWlHighSpin_->setDecimals(2);
    procAutoWlHighSpin_->setSingleStep(0.1);
    procAutoWlHighSpin_->setSuffix(QStringLiteral(" %"));
    procAutoWlHighSpin_->setFixedWidth(130);
    enhanceCard.addRow(QStringLiteral("自动窗宽上限裁剪"),
                       QStringLiteral("自动拉伸窗宽窗位时忽略最亮坏点极值的百分位比例"),
                       procAutoWlHighSpin_);
    procDefaultGammaSpin_ = new QDoubleSpinBox(this);
    procDefaultGammaSpin_->setRange(0.1, 5.0);
    procDefaultGammaSpin_->setDecimals(2);
    procDefaultGammaSpin_->setSingleStep(0.1);
    procDefaultGammaSpin_->setFixedWidth(130);
    enhanceCard.addRow(QStringLiteral("默认 Gamma 值"),
                       QStringLiteral("打开图像或重置显示映射时的初始 Gamma 曲线"),
                       procDefaultGammaSpin_);
    procHistBinsCombo_ = new QComboBox(this);
    procHistBinsCombo_->setFixedWidth(130);
    procHistBinsCombo_->addItem(QStringLiteral("128 柱"), 128);
    procHistBinsCombo_->addItem(QStringLiteral("256 柱"), 256);
    procHistBinsCombo_->addItem(QStringLiteral("512 柱"), 512);
    enhanceCard.addRow(QStringLiteral("直方图分箱精度"),
                       QStringLiteral("窗宽映射面板中灰度分布直方图的统计分箱数"),
                       procHistBinsCombo_);
    procLivePreviewCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    enhanceCard.addRow(QStringLiteral("算法参数实时预览"),
                       QStringLiteral("调节滤波/增强参数后自动提示并支持快速预览"),
                       procLivePreviewCheck_);

    CardBuilder advCard(processing, QStringLiteral("校准、频域与多图融合"), this);
    procDefectColorBtn_ = makeColorPicker(QStringLiteral("选择坏点高亮颜色"));
    advCard.addRow(QStringLiteral("坏点掩膜高亮颜色"),
                   QStringLiteral("校准面板预览坏点图时在画布上标记坏点的颜色"),
                   procDefectColorBtn_);
    procDefectOpacitySpin_ = new QSpinBox(this);
    procDefectOpacitySpin_->setRange(10, 100);
    procDefectOpacitySpin_->setSuffix(QStringLiteral(" %"));
    procDefectOpacitySpin_->setFixedWidth(130);
    advCard.addRow(QStringLiteral("坏点掩膜透明度"),
                   QStringLiteral("坏点高亮层覆盖在原图上的不透明度"),
                   procDefectOpacitySpin_);
    procFftLogCheck_ = new QCheckBox(QStringLiteral("默认对数显示"), this);
    advCard.addRow(QStringLiteral("FFT 频谱默认尺度"),
                   QStringLiteral("打开 FFT 频域滤波时默认使用对数幅度谱便于观察高频噪声"),
                   procFftLogCheck_);
    procAlignModeCombo_ = new QComboBox(this);
    procAlignModeCombo_->setFixedWidth(180);
    procAlignModeCombo_->addItem(QStringLiteral("平移 (Translation)"), 0);
    procAlignModeCombo_->addItem(QStringLiteral("刚体 (Rigid)"), 1);
    procAlignModeCombo_->addItem(QStringLiteral("仿射 (Affine)"), 2);
    advCard.addRow(QStringLiteral("多图配准默认变换"),
                   QStringLiteral("多图配准与融合工作台的初始几何变换模型"),
                   procAlignModeCombo_);
    processing->addStretch();

    // 5. 测量与十字线
    auto *metrology = addPage(
        QStringLiteral("测量与十字线"),
        QStringLiteral("自定义测量标注的外观、单位、精度、寻边参数及图像十字焦点样式。"),
        QStringLiteral("ruler"));
    CardBuilder metStyleCard(metrology, QStringLiteral("测量标注外观"), this);
    metColorBtn_ = makeColorPicker(QStringLiteral("选择测量线条颜色"));
    metStyleCard.addRow(QStringLiteral("测量线条颜色"), QStringLiteral("常规状态下几何测量图形与标注边框颜色"), metColorBtn_);
    metSelColorBtn_ = makeColorPicker(QStringLiteral("选择选中高亮颜色"));
    metStyleCard.addRow(QStringLiteral("选中高亮颜色"), QStringLiteral("选中某条测量项时的强调高亮颜色"), metSelColorBtn_);
    metTextColorBtn_ = makeColorPicker(QStringLiteral("选择标注文字颜色"));
    metStyleCard.addRow(QStringLiteral("标注文字颜色"), QStringLiteral("画布测量结果胶囊标签内的文字颜色"), metTextColorBtn_);
    metBgColorBtn_ = makeColorPicker(QStringLiteral("选择标注背景颜色"));
    metStyleCard.addRow(QStringLiteral("标注背景颜色"), QStringLiteral("画布测量结果胶囊标签的背景填充色"), metBgColorBtn_);
    metLineWidthSpin_ = new QSpinBox(this);
    metLineWidthSpin_->setRange(1, 8);
    metLineWidthSpin_->setSuffix(QStringLiteral(" px"));
    metLineWidthSpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("测量线条粗细"), QStringLiteral("直线、角度、圆/椭圆/矩形/多边形的线条宽度"), metLineWidthSpin_);
    metFontSizeSpin_ = new QSpinBox(this);
    metFontSizeSpin_->setRange(7, 24);
    metFontSizeSpin_->setSuffix(QStringLiteral(" pt"));
    metFontSizeSpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("标注字体大小"), QStringLiteral("画布上数值标注标签的显示字号"), metFontSizeSpin_);
    metOpacitySpin_ = new QSpinBox(this);
    metOpacitySpin_->setRange(15, 100);
    metOpacitySpin_->setSuffix(QStringLiteral(" %"));
    metOpacitySpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("测量整体透明度"), QStringLiteral("控制测量线条与文字的不透明度"), metOpacitySpin_);
    metBgOpacitySpin_ = new QSpinBox(this);
    metBgOpacitySpin_->setRange(0, 100);
    metBgOpacitySpin_->setSuffix(QStringLiteral(" %"));
    metBgOpacitySpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("标签背景透明度"), QStringLiteral("设为 0% 时标注仅保留边框与文字"), metBgOpacitySpin_);
    metHandleSizeSpin_ = new QSpinBox(this);
    metHandleSizeSpin_->setRange(3, 10);
    metHandleSizeSpin_->setSuffix(QStringLiteral(" px"));
    metHandleSizeSpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("控制点手柄半径"), QStringLiteral("拖拽调整测量端点时的圆点手柄大小"), metHandleSizeSpin_);

    CardBuilder metUnitCard(metrology, QStringLiteral("单位、精度与自动寻边"), this);
    metUnitCombo_ = new QComboBox(this);
    metUnitCombo_->setFixedWidth(180);
    metUnitCombo_->addItem(QStringLiteral("自动 (已标定用 mm，否则 px)"), 0);
    metUnitCombo_->addItem(QStringLiteral("毫米 (mm)"), 1);
    metUnitCombo_->addItem(QStringLiteral("微米 (µm)"), 2);
    metUnitCombo_->addItem(QStringLiteral("像素 (px)"), 3);
    metUnitCard.addRow(QStringLiteral("默认测量单位"), QStringLiteral("几何长度与面积标注优先采用的显示单位"), metUnitCombo_);
    metDecimalsSpin_ = new QSpinBox(this);
    metDecimalsSpin_->setRange(0, 4);
    metDecimalsSpin_->setSuffix(QStringLiteral(" 位"));
    metDecimalsSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("小数保留位数"), QStringLiteral("控制距离、面积与角度显示的小数位数"), metDecimalsSpin_);
    metShowStatsCheck_ = new QCheckBox(QStringLiteral("显示均值 μ"), this);
    metUnitCard.addRow(QStringLiteral("标注附带灰度统计"), QStringLiteral("在区域/剖面测量标签中同时显示区域平均灰度"), metShowStatsCheck_);
    metSpacingSpin_ = new QDoubleSpinBox(this);
    metSpacingSpin_->setRange(0.0, 10.0);
    metSpacingSpin_->setDecimals(5);
    metSpacingSpin_->setSingleStep(0.01);
    metSpacingSpin_->setSuffix(QStringLiteral(" mm/px"));
    metSpacingSpin_->setFixedWidth(150);
    metUnitCard.addRow(QStringLiteral("默认物理像素尺寸"), QStringLiteral("图像文件未自带标定时使用的默认像素当量"), metSpacingSpin_);
    metEdgeEnabledCheck_ = new QCheckBox(QStringLiteral("启用亚像素寻边"), this);
    metUnitCard.addRow(QStringLiteral("直线测量自动寻边"), QStringLiteral("绘制直线时自动检测工件双边界并计算精确边间距"), metEdgeEnabledCheck_);
    metEdgeModeCombo_ = new QComboBox(this);
    metEdgeModeCombo_->setFixedWidth(180);
    metEdgeModeCombo_->addItem(QStringLiteral("1D 高斯导数卡尺"), 0);
    metEdgeModeCombo_->addItem(QStringLiteral("Steger 亚像素轮廓"), 1);
    metUnitCard.addRow(QStringLiteral("默认寻边算法"), QStringLiteral("新打开图像窗口使用的亚像素边界检测器"), metEdgeModeCombo_);
    metEdgeBandSpin_ = new QSpinBox(this);
    metEdgeBandSpin_->setRange(1, 21);
    metEdgeBandSpin_->setSuffix(QStringLiteral(" px"));
    metEdgeBandSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("寻边搜索带宽"), QStringLiteral("垂直于测线的平均采样带宽"), metEdgeBandSpin_);
    metEdgeSigmaSpin_ = new QDoubleSpinBox(this);
    metEdgeSigmaSpin_->setRange(0.5, 5.0);
    metEdgeSigmaSpin_->setDecimals(2);
    metEdgeSigmaSpin_->setSingleStep(0.25);
    metEdgeSigmaSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("平滑 Sigma"), QStringLiteral("计算边界梯度前的高斯平滑半径"), metEdgeSigmaSpin_);
    metEdgeThreshSpin_ = new QDoubleSpinBox(this);
    metEdgeThreshSpin_->setRange(0.05, 0.85);
    metEdgeThreshSpin_->setDecimals(2);
    metEdgeThreshSpin_->setSingleStep(0.05);
    metEdgeThreshSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("梯度阈值比例"), QStringLiteral("相对最大梯度的最小边缘响应比例"), metEdgeThreshSpin_);
    metEdgePolarityCombo_ = new QComboBox(this);
    metEdgePolarityCombo_->setFixedWidth(180);
    metEdgePolarityCombo_->addItem(QStringLiteral("任意极性"), 0);
    metEdgePolarityCombo_->addItem(QStringLiteral("暗到亮 (上升沿)"), 1);
    metEdgePolarityCombo_->addItem(QStringLiteral("亮到暗 (下降沿)"), 2);
    metUnitCard.addRow(QStringLiteral("边缘极性筛选"), QStringLiteral("按灰度跃变方向筛选工件边界"), metEdgePolarityCombo_);

    CardBuilder chCard(metrology, QStringLiteral("图像十字焦点"), this);
    chDefaultOnCheck_ = new QCheckBox(QStringLiteral("新图像默认显示"), this);
    chCard.addRow(QStringLiteral("默认开启十字焦点"), QStringLiteral("打开新图像时是否自动显示十字参考线"), chDefaultOnCheck_);
    chColorBtn_ = makeColorPicker(QStringLiteral("选择十字焦点颜色"));
    chCard.addRow(QStringLiteral("十字线颜色"), QStringLiteral("图像十字参考线的显示颜色"), chColorBtn_);
    chLineWidthSpin_ = new QSpinBox(this);
    chLineWidthSpin_->setRange(1, 8);
    chLineWidthSpin_->setSuffix(QStringLiteral(" px"));
    chLineWidthSpin_->setFixedWidth(120);
    chCard.addRow(QStringLiteral("十字线粗细"), QStringLiteral("十字参考线的像素线宽"), chLineWidthSpin_);
    chLineStyleCombo_ = new QComboBox(this);
    chLineStyleCombo_->setFixedWidth(160);
    chLineStyleCombo_->addItem(QStringLiteral("实线"), 0);
    chLineStyleCombo_->addItem(QStringLiteral("虚线"), 1);
    chLineStyleCombo_->addItem(QStringLiteral("点划线"), 2);
    chCard.addRow(QStringLiteral("十字线型"), QStringLiteral("实线、虚线或点划线样式"), chLineStyleCombo_);
    chOpacitySpin_ = new QSpinBox(this);
    chOpacitySpin_->setRange(15, 100);
    chOpacitySpin_->setSuffix(QStringLiteral(" %"));
    chOpacitySpin_->setFixedWidth(120);
    chCard.addRow(QStringLiteral("十字线透明度"), QStringLiteral("十字参考线的不透明度"), chOpacitySpin_);
    chCenterGapSpin_ = new QSpinBox(this);
    chCenterGapSpin_->setRange(0, 40);
    chCenterGapSpin_->setSuffix(QStringLiteral(" px"));
    chCenterGapSpin_->setFixedWidth(120);
    chCard.addRow(QStringLiteral("中心留空半径"), QStringLiteral("在交点附近留出视野空隙，0 为完全交叉"), chCenterGapSpin_);
    chShowCoordsCheck_ = new QCheckBox(QStringLiteral("显示 (X, Y) 坐标"), this);
    chCard.addRow(QStringLiteral("交点坐标标签"), QStringLiteral("在十字焦点旁显示当前像素坐标"), chShowCoordsCheck_);
    metrology->addStretch();

    // 6. 快捷键
    shortcutsPageIndex_ = nav->count();
    auto *shortcutsPage = addPage(
        QStringLiteral("快捷键"),
        QStringLiteral("自定义常用功能的组合键绑定（保留 Ctrl+S 保存布局），修改保存后立即生效。"),
        QStringLiteral("keyboard"));
    auto *scFilterRow = new QHBoxLayout;
    shortcutSearchEdit_ = new QLineEdit(this);
    shortcutSearchEdit_->setPlaceholderText(QStringLiteral("筛选命令名称或分组…"));
    auto *resetScBtn = new QPushButton(QStringLiteral("恢复默认快捷键"), this);
    resetScBtn->setProperty("variant", QStringLiteral("secondary"));
    scFilterRow->addWidget(shortcutSearchEdit_, 1);
    scFilterRow->addWidget(resetScBtn);
    shortcutsPage->addLayout(scFilterRow);

    shortcutConflictLabel_ = new QLabel(this);
    shortcutConflictLabel_->setProperty("semanticRole", QStringLiteral("warning"));
    shortcutConflictLabel_->setVisible(false);
    shortcutsPage->addWidget(shortcutConflictLabel_);

    shortcutTable_ = new QTableWidget(0, 4, this);
    shortcutTable_->setHorizontalHeaderLabels(
        {QStringLiteral("分类"), QStringLiteral("命令"),
         QStringLiteral("快捷键"), QStringLiteral("操作")});
    shortcutTable_->verticalHeader()->setVisible(false);
    shortcutTable_->setMinimumHeight(340);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    shortcutTable_->setColumnWidth(0, 145);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
    shortcutTable_->setColumnWidth(2, 175);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Fixed);
    shortcutTable_->setColumnWidth(3, 76);
    shortcutsPage->addWidget(shortcutTable_, 1);

    connect(shortcutSearchEdit_, &QLineEdit::textChanged, this, [this](const QString &txt) {
        populateShortcutsTable(txt);
    });
    connect(resetScBtn, &QPushButton::clicked, this, [this]() {
        if (!commands_) return;
        for (const auto &cmd : commands_->commands()) {
            pendingShortcuts_.insert(cmd.id, cmd.defaultShortcut);
        }
        populateShortcutsTable(shortcutSearchEdit_->text());
    });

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
    closeActionCombo_->setCurrentIndex(closeActionCombo_->findData(s.minimizeToTrayOnClose() ? 1 : 0));
    trayNoticeCheck_->setChecked(s.trayMinimizeNotice());
    confirmMultipleCheck_->setChecked(s.confirmCloseMultipleImages());
    confirmExitCheck_->setChecked(s.confirmExit());
    fitNewImageCheck_->setChecked(s.fitNewImageWindow());
    themeCombo_->setCurrentIndex(themeCombo_->findData(static_cast<int>(s.themeMode())));
    fontScaleCombo_->setCurrentIndex(fontScaleCombo_->findData(s.fontScale()));
    densityCombo_->setCurrentIndex(densityCombo_->findData(s.interfaceDensity()));
    contrastCheck_->setChecked(s.highContrast());
    imageDirectoryEdit_->setText(s.lastImageDirectory());
    exportDirectoryEdit_->setText(s.exportDirectory());
    exportFormatCombo_->setCurrentIndex(qMax(0, exportFormatCombo_->findData(s.exportFormat())));
    exportContentCombo_->setCurrentIndex(exportContentCombo_->findData(s.exportContent()));
    pixelProbeCheck_->setChecked(s.showPixelProbe());

    // Processing page
    procApplyRawCheck_->setChecked(s.defaultApplyOnRaw());
    procAutoWlLowSpin_->setValue(s.autoWlLowPercent());
    procAutoWlHighSpin_->setValue(s.autoWlHighPercent());
    procDefaultGammaSpin_->setValue(s.defaultGamma());
    procHistBinsCombo_->setCurrentIndex(qMax(0, procHistBinsCombo_->findData(s.histogramBins())));
    procLivePreviewCheck_->setChecked(s.filterLivePreview());
    setColorButtonHex(procDefectColorBtn_, s.defectOverlayColor());
    procDefectOpacitySpin_->setValue(s.defectOverlayOpacity());
    procFftLogCheck_->setChecked(s.fftLogScaleDefault());
    procAlignModeCombo_->setCurrentIndex(qMax(0, procAlignModeCombo_->findData(s.multiImageAlignMode())));

    // Metrology & Crosshair page
    setColorButtonHex(metColorBtn_, s.measurementColor());
    setColorButtonHex(metSelColorBtn_, s.measurementSelectedColor());
    setColorButtonHex(metTextColorBtn_, s.measurementTextColor());
    setColorButtonHex(metBgColorBtn_, s.measurementLabelBgColor());
    metLineWidthSpin_->setValue(s.measurementLineWidth());
    metFontSizeSpin_->setValue(s.measurementFontSize());
    metOpacitySpin_->setValue(s.measurementOpacity());
    metBgOpacitySpin_->setValue(s.measurementLabelBgOpacity());
    metHandleSizeSpin_->setValue(s.measurementHandleSize());
    metUnitCombo_->setCurrentIndex(qMax(0, metUnitCombo_->findData(s.measurementUnit())));
    metDecimalsSpin_->setValue(s.measurementDecimals());
    metShowStatsCheck_->setChecked(s.measurementShowStats());
    metSpacingSpin_->setValue(s.defaultPixelSpacingMm());
    metEdgeEnabledCheck_->setChecked(s.edgeDetectEnabled());
    metEdgeModeCombo_->setCurrentIndex(qMax(0, metEdgeModeCombo_->findData(s.edgeDetectMode())));
    metEdgeBandSpin_->setValue(s.edgeDetectBandWidth());
    metEdgeSigmaSpin_->setValue(s.edgeDetectSmoothSigma());
    metEdgeThreshSpin_->setValue(s.edgeDetectThresholdRatio());
    metEdgePolarityCombo_->setCurrentIndex(qMax(0, metEdgePolarityCombo_->findData(s.edgeDetectPolarity())));

    chDefaultOnCheck_->setChecked(s.crosshairEnabledByDefault());
    setColorButtonHex(chColorBtn_, s.crosshairColor());
    chLineWidthSpin_->setValue(s.crosshairLineWidth());
    chLineStyleCombo_->setCurrentIndex(qMax(0, chLineStyleCombo_->findData(s.crosshairLineStyle())));
    chOpacitySpin_->setValue(s.crosshairOpacity());
    chCenterGapSpin_->setValue(s.crosshairCenterGap());
    chShowCoordsCheck_->setChecked(s.crosshairShowCoords());

    // Shortcuts page
    pendingShortcuts_.clear();
    if (commands_) {
        for (const auto &cmd : commands_->commands()) {
            if (cmd.action) pendingShortcuts_.insert(cmd.id, cmd.action->shortcut());
        }
    }
    populateShortcutsTable();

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
    closeActionCombo_->setCurrentIndex(0);
    trayNoticeCheck_->setChecked(true);
    confirmMultipleCheck_->setChecked(true);
    confirmExitCheck_->setChecked(false);
    fitNewImageCheck_->setChecked(true);
    imageDirectoryEdit_->clear();
    exportDirectoryEdit_->clear();
    exportFormatCombo_->setCurrentIndex(0);
    exportContentCombo_->setCurrentIndex(0);
    pixelProbeCheck_->setChecked(true);

    procApplyRawCheck_->setChecked(true);
    procAutoWlLowSpin_->setValue(0.5);
    procAutoWlHighSpin_->setValue(99.5);
    procDefaultGammaSpin_->setValue(1.0);
    procHistBinsCombo_->setCurrentIndex(1);
    procLivePreviewCheck_->setChecked(true);
    setColorButtonHex(procDefectColorBtn_, QStringLiteral("#FF3C3C"));
    procDefectOpacitySpin_->setValue(75);
    procFftLogCheck_->setChecked(true);
    procAlignModeCombo_->setCurrentIndex(0);

    setColorButtonHex(metColorBtn_, QStringLiteral("#3CE1FF"));
    setColorButtonHex(metSelColorBtn_, QStringLiteral("#FFBE32"));
    setColorButtonHex(metTextColorBtn_, QStringLiteral("#F5F7FA"));
    setColorButtonHex(metBgColorBtn_, QStringLiteral("#12161E"));
    metLineWidthSpin_->setValue(2);
    metFontSizeSpin_->setValue(10);
    metOpacitySpin_->setValue(95);
    metBgOpacitySpin_->setValue(82);
    metHandleSizeSpin_->setValue(5);
    metUnitCombo_->setCurrentIndex(0);
    metDecimalsSpin_->setValue(2);
    metShowStatsCheck_->setChecked(true);
    metSpacingSpin_->setValue(0.0);
    metEdgeEnabledCheck_->setChecked(true);
    metEdgeModeCombo_->setCurrentIndex(0);
    metEdgeBandSpin_->setValue(5);
    metEdgeSigmaSpin_->setValue(1.5);
    metEdgeThreshSpin_->setValue(0.25);
    metEdgePolarityCombo_->setCurrentIndex(0);

    chDefaultOnCheck_->setChecked(false);
    setColorButtonHex(chColorBtn_, QStringLiteral("#00E5A0"));
    chLineWidthSpin_->setValue(1);
    chLineStyleCombo_->setCurrentIndex(1);
    chOpacitySpin_->setValue(85);
    chCenterGapSpin_->setValue(8);
    chShowCoordsCheck_->setChecked(true);

    if (commands_) {
        for (const auto &cmd : commands_->commands()) {
            pendingShortcuts_.insert(cmd.id, cmd.defaultShortcut);
        }
        populateShortcutsTable(shortcutSearchEdit_->text());
    }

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
    if (commands_) {
        const QStringList conflicts = detectShortcutConflicts();
        if (!conflicts.isEmpty()) {
            if (shortcutConflictLabel_) {
                shortcutConflictLabel_->setVisible(true);
                shortcutConflictLabel_->setText(
                    QStringLiteral("快捷键冲突，无法保存：%1").arg(conflicts.join(QStringLiteral("；"))));
            }
            if (nav_ && shortcutsPageIndex_ >= 0) {
                nav_->setCurrentRow(shortcutsPageIndex_);
            }
            if (isVisible()) {
                QMessageBox::warning(
                    this, QStringLiteral("快捷键冲突"),
                    QStringLiteral("存在快捷键冲突或与保留快捷键重叠，请调整后再保存：\n\n%1")
                        .arg(conflicts.join(QStringLiteral("\n"))));
            }
            return false;
        }
    }
    s.setRestoreLayoutOnStartup(restoreLayoutCheck_->isChecked());
    s.setAutoSaveLayoutOnClose(autoSaveLayoutCheck_->isChecked());
    s.setMaximizeOnStartup(maximizeCheck_->isChecked());
    s.setMinimizeToTrayOnClose(closeActionCombo_->currentData().toInt() == 1);
    s.setTrayMinimizeNotice(trayNoticeCheck_->isChecked());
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

    s.setDefaultApplyOnRaw(procApplyRawCheck_->isChecked());
    s.setAutoWlLowPercent(procAutoWlLowSpin_->value());
    s.setAutoWlHighPercent(procAutoWlHighSpin_->value());
    s.setDefaultGamma(procDefaultGammaSpin_->value());
    s.setHistogramBins(procHistBinsCombo_->currentData().toInt());
    s.setFilterLivePreview(procLivePreviewCheck_->isChecked());
    s.setDefectOverlayColor(procDefectColorBtn_->property("colorHex").toString());
    s.setDefectOverlayOpacity(procDefectOpacitySpin_->value());
    s.setFftLogScaleDefault(procFftLogCheck_->isChecked());
    s.setMultiImageAlignMode(procAlignModeCombo_->currentData().toInt());

    s.setMeasurementColor(metColorBtn_->property("colorHex").toString());
    s.setMeasurementSelectedColor(metSelColorBtn_->property("colorHex").toString());
    s.setMeasurementTextColor(metTextColorBtn_->property("colorHex").toString());
    s.setMeasurementLabelBgColor(metBgColorBtn_->property("colorHex").toString());
    s.setMeasurementLineWidth(metLineWidthSpin_->value());
    s.setMeasurementFontSize(metFontSizeSpin_->value());
    s.setMeasurementOpacity(metOpacitySpin_->value());
    s.setMeasurementLabelBgOpacity(metBgOpacitySpin_->value());
    s.setMeasurementHandleSize(metHandleSizeSpin_->value());
    s.setMeasurementUnit(metUnitCombo_->currentData().toInt());
    s.setMeasurementDecimals(metDecimalsSpin_->value());
    s.setMeasurementShowStats(metShowStatsCheck_->isChecked());
    s.setDefaultPixelSpacingMm(metSpacingSpin_->value());
    s.setEdgeDetectEnabled(metEdgeEnabledCheck_->isChecked());
    s.setEdgeDetectMode(metEdgeModeCombo_->currentData().toInt());
    s.setEdgeDetectBandWidth(metEdgeBandSpin_->value());
    s.setEdgeDetectSmoothSigma(metEdgeSigmaSpin_->value());
    s.setEdgeDetectThresholdRatio(metEdgeThreshSpin_->value());
    s.setEdgeDetectPolarity(metEdgePolarityCombo_->currentData().toInt());

    s.setCrosshairEnabledByDefault(chDefaultOnCheck_->isChecked());
    s.setCrosshairColor(chColorBtn_->property("colorHex").toString());
    s.setCrosshairLineWidth(chLineWidthSpin_->value());
    s.setCrosshairLineStyle(chLineStyleCombo_->currentData().toInt());
    s.setCrosshairOpacity(chOpacitySpin_->value());
    s.setCrosshairCenterGap(chCenterGapSpin_->value());
    s.setCrosshairShowCoords(chShowCoordsCheck_->isChecked());

    if (commands_) {
        QJsonObject scObj;
        for (const auto &cmd : commands_->commands()) {
            if (commands_->isShortcutLocked(cmd.id)) {
                commands_->setShortcut(cmd.id, cmd.defaultShortcut);
                continue;
            }
            const QKeySequence seq = pendingShortcuts_.value(cmd.id, cmd.action ? cmd.action->shortcut() : QKeySequence());
            if (!commands_->setShortcut(cmd.id, seq)) {
                return false;
            }
            if (seq != cmd.defaultShortcut) {
                scObj.insert(cmd.id, seq.toString(QKeySequence::PortableText));
            }
        }
        s.setCustomShortcutsJson(QString::fromUtf8(QJsonDocument(scObj).toJson(QJsonDocument::Compact)));
    }

    s.setNotificationsEnabled(notificationsCheck_->isChecked());
    s.setNotificationSound(soundCheck_->isChecked());
    s.setMinimumLogLevel(logLevelCombo_->currentData().toInt());
    s.setLogRetentionDays(retentionCombo_->currentData().toInt());
    s.save();
    committed_ = true;
    theme::applyAppearance(static_cast<int>(s.themeMode()));
    return true;
}

void SettingsDialog::setColorButtonHex(QPushButton *btn, const QString &hex) {
    if (!btn) return;
    const QColor c(hex);
    const QString safe = c.isValid() ? c.name().toUpper() : QStringLiteral("#3CE1FF");
    btn->setProperty("colorHex", safe);
    btn->setText(safe);
    const bool darkText = c.isValid() && (0.299 * c.red() + 0.587 * c.green() + 0.114 * c.blue() > 145.0);
    btn->setStyleSheet(
        QStringLiteral("background: %1; color: %2; border: 1px solid #666; font-family: 'Cascadia Mono', Consolas;")
            .arg(safe, darkText ? QStringLiteral("#111111") : QStringLiteral("#FFFFFF")));
}

QStringList SettingsDialog::detectShortcutConflicts() const {
    QStringList conflicts;
    if (!commands_) return conflicts;

    struct Entry {
        QString id;
        QString title;
        QKeySequence seq;
        QKeySequence defaultSeq;
        bool locked = false;
    };
    QVector<Entry> entries;
    const auto allCmds = commands_->commands();
    entries.reserve(allCmds.size());
    for (const auto &cmd : allCmds) {
        if (!cmd.action) continue;
        const bool locked = commands_->isShortcutLocked(cmd.id);
        const QKeySequence seq = locked
                                     ? cmd.defaultShortcut
                                     : pendingShortcuts_.value(cmd.id, cmd.action->shortcut());
        if (locked && pendingShortcuts_.contains(cmd.id) &&
            pendingShortcuts_.value(cmd.id) != cmd.defaultShortcut) {
            conflicts.append(QStringLiteral("%1 为保留快捷键 (%2)，不可修改或清空")
                                 .arg(cmd.action->text(),
                                      cmd.defaultShortcut.toString(QKeySequence::PortableText)));
        }
        entries.append({cmd.id, cmd.action->text(), seq, cmd.defaultShortcut, locked});
    }

    for (int i = 0; i < entries.size(); ++i) {
        if (entries[i].seq.isEmpty()) continue;
        for (int j = i + 1; j < entries.size(); ++j) {
            if (entries[j].seq.isEmpty()) continue;
            if (!workbench::CommandRegistry::shortcutsConflict(entries[i].seq, entries[j].seq)) {
                continue;
            }
            const QString s1 = entries[i].seq.toString(QKeySequence::PortableText);
            const QString s2 = entries[j].seq.toString(QKeySequence::PortableText);
            if (entries[i].locked || entries[j].locked) {
                const auto &lockedEntry = entries[i].locked ? entries[i] : entries[j];
                const auto &otherEntry = entries[i].locked ? entries[j] : entries[i];
                conflicts.append(QStringLiteral("%1 与保留快捷键 %2 冲突（%3 / %4）")
                                     .arg(otherEntry.seq.toString(QKeySequence::PortableText),
                                          lockedEntry.seq.toString(QKeySequence::PortableText),
                                          otherEntry.title, lockedEntry.title));
            } else if (s1 == s2) {
                conflicts.append(QStringLiteral("%1（%2 / %3）")
                                     .arg(s1, entries[i].title, entries[j].title));
            } else {
                conflicts.append(QStringLiteral("前缀冲突 %1 / %2（%3 / %4）")
                                     .arg(s1, s2, entries[i].title, entries[j].title));
            }
        }
    }
    return conflicts;
}

void SettingsDialog::refreshShortcutConflictBanner() {
    if (!shortcutConflictLabel_) return;
    const QStringList conflicts = detectShortcutConflicts();
    shortcutConflictLabel_->setVisible(!conflicts.isEmpty());
    if (!conflicts.isEmpty()) {
        shortcutConflictLabel_->setText(
            QStringLiteral("快捷键冲突：%1").arg(conflicts.join(QStringLiteral("；"))));
    } else {
        shortcutConflictLabel_->clear();
    }
}

void SettingsDialog::populateShortcutsTable(const QString &filter) {
    if (!shortcutTable_) return;
    shortcutTable_->setRowCount(0);
    if (!commands_) {
        shortcutTable_->setRowCount(1);
        shortcutTable_->setItem(0, 1, new QTableWidgetItem(QStringLiteral("未连接到命令注册表")));
        return;
    }
    const QString needle = filter.trimmed().toLower();

    for (const auto &cmd : commands_->commands()) {
        if (!cmd.action) continue;
        const bool locked = commands_->isShortcutLocked(cmd.id);
        if (locked) {
            pendingShortcuts_.insert(cmd.id, cmd.defaultShortcut);
        }
        const QString title = cmd.action->text();
        const QString cat = cmd.page + QStringLiteral(" / ") + cmd.group;
        if (!needle.isEmpty() && !title.toLower().contains(needle) &&
            !cat.toLower().contains(needle) && !cmd.id.toLower().contains(needle)) {
            continue;
        }
        const int row = shortcutTable_->rowCount();
        shortcutTable_->insertRow(row);
        auto *catItem = new QTableWidgetItem(cat);
        catItem->setFlags(catItem->flags() & ~Qt::ItemIsEditable);
        auto *titleItem = new QTableWidgetItem(title);
        titleItem->setFlags(titleItem->flags() & ~Qt::ItemIsEditable);
        if (locked) {
            titleItem->setToolTip(QStringLiteral("保留快捷键，不可修改或清空"));
        }
        shortcutTable_->setItem(row, 0, catItem);
        shortcutTable_->setItem(row, 1, titleItem);

        auto *edit = new QKeySequenceEdit(
            locked ? cmd.defaultShortcut : pendingShortcuts_.value(cmd.id), shortcutTable_);
        edit->setObjectName(QStringLiteral("ShortcutEdit_") + cmd.id);
        edit->setMaximumSequenceLength(2);
        if (auto *le = edit->findChild<QLineEdit *>()) {
            le->setPlaceholderText(QStringLiteral("按下组合键…"));
        }
        const QString cmdId = cmd.id;
        if (locked) {
            edit->setEnabled(false);
            edit->setToolTip(QStringLiteral("保留快捷键，不可修改或清空"));
        } else {
            connect(edit, &QKeySequenceEdit::keySequenceChanged, this,
                    [this, cmdId](const QKeySequence &seq) {
                        pendingShortcuts_.insert(cmdId, seq);
                        refreshShortcutConflictBanner();
                    });
        }
        shortcutTable_->setCellWidget(row, 2, edit);

        auto *clearBtn = new QPushButton(locked ? QStringLiteral("已保留") : QStringLiteral("清空"),
                                         shortcutTable_);
        clearBtn->setObjectName(QStringLiteral("ShortcutClear_") + cmd.id);
        clearBtn->setProperty("variant", QStringLiteral("secondary"));
        clearBtn->setStyleSheet(QStringLiteral("padding: 2px 6px; min-height: 20px;"));
        if (locked) {
            clearBtn->setEnabled(false);
            clearBtn->setToolTip(QStringLiteral("保留快捷键，不可修改或清空"));
        } else {
            connect(clearBtn, &QPushButton::clicked, this, [this, cmdId, edit]() {
                edit->clear();
                pendingShortcuts_.insert(cmdId, QKeySequence());
                refreshShortcutConflictBanner();
            });
        }
        shortcutTable_->setCellWidget(row, 3, clearBtn);
    }
    refreshShortcutConflictBanner();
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
