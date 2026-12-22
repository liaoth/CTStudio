#include "ui/dialogs/SettingsDialogInternal.h"

#include "AppSettings.h"
#include "processing/ImageFilterFramework.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLineEdit>
#include <QListWidget>
#include <QMetaProperty>
#include <QSpinBox>
#include <QStackedWidget>
#include <QVBoxLayout>

namespace ct {

using settings_detail::CardBuilder;
using settings_detail::directoryField;
using settings_detail::makeColorPicker;

void SettingsDialog::buildImageProcessingPage() {
    auto applyHex = [this](QPushButton *btn, const QString &hex) { setColorButtonHex(btn, hex); };
    auto *processing = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Image Processing"),
        QCoreApplication::translate(
            "CtStudio",
            "Configure defaults for enhancement, calibration, W/L mapping, FFT filtering, and multi-image fusion."),
        QStringLiteral("wand"));

    CardBuilder enhanceCard(processing, QStringLiteral("增强与显示映射"), this);
    procApplyRawCheck_ = new QCheckBox(QStringLiteral("基于原始像素执行"), this);
    enhanceCard.addRow(
        QStringLiteral("默认滤波作用基准"),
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
    advCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "Calibration files"), {},
        directoryField(this, &calibrationDirectory_,
                       QCoreApplication::translate("CtStudio", "Calibration files"), true));
    calibrationDirectory_->setObjectName(QStringLiteral("SettingsCalibrationDirectory"));
    averageMode_ = new QComboBox(this);
    averageMode_->addItems({QCoreApplication::translate("CtStudio", "Mean"),
                            QCoreApplication::translate("CtStudio", "Median"),
                            QCoreApplication::translate("CtStudio", "Trimmed mean")});
    advCard.addRow(QCoreApplication::translate("CtStudio", "Frame averaging"), {}, averageMode_);
    procDefectColorBtn_ = makeColorPicker(this, QStringLiteral("选择坏点高亮颜色"), applyHex);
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
}

void SettingsDialog::buildMetrologyAndCrosshairPage() {
    auto applyHex = [this](QPushButton *btn, const QString &hex) { setColorButtonHex(btn, hex); };
    auto *metrology = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Metrology & Crosshair"),
        QCoreApplication::translate(
            "CtStudio",
            "Customize measurement annotation styling, units, precision, edge detection, and crosshair defaults."),
        QStringLiteral("ruler"));

    CardBuilder metStyleCard(metrology, QStringLiteral("测量标注外观"), this);
    metColorBtn_ = makeColorPicker(this, QStringLiteral("选择测量线条颜色"), applyHex);
    metStyleCard.addRow(QStringLiteral("测量线条颜色"),
                        QStringLiteral("常规状态下几何测量图形与标注边框颜色"), metColorBtn_);
    metSelColorBtn_ = makeColorPicker(this, QStringLiteral("选择选中高亮颜色"), applyHex);
    metStyleCard.addRow(QStringLiteral("选中高亮颜色"),
                        QStringLiteral("选中某条测量项时的强调高亮颜色"), metSelColorBtn_);
    metTextColorBtn_ = makeColorPicker(this, QStringLiteral("选择标注文字颜色"), applyHex);
    metStyleCard.addRow(QStringLiteral("标注文字颜色"),
                        QStringLiteral("画布测量结果胶囊标签内的文字颜色"), metTextColorBtn_);
    metBgColorBtn_ = makeColorPicker(this, QStringLiteral("选择标注背景颜色"), applyHex);
    metStyleCard.addRow(QStringLiteral("标注背景颜色"),
                        QStringLiteral("画布测量结果胶囊标签的背景填充色"), metBgColorBtn_);
    metLineWidthSpin_ = new QSpinBox(this);
    metLineWidthSpin_->setRange(1, 8);
    metLineWidthSpin_->setSuffix(QStringLiteral(" px"));
    metLineWidthSpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("测量线条粗细"),
                        QStringLiteral("直线、角度、圆/椭圆/矩形/多边形的线条宽度"),
                        metLineWidthSpin_);
    metFontSizeSpin_ = new QSpinBox(this);
    metFontSizeSpin_->setRange(7, 24);
    metFontSizeSpin_->setSuffix(QStringLiteral(" pt"));
    metFontSizeSpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("标注字体大小"),
                        QStringLiteral("画布上数值标注标签的显示字号"), metFontSizeSpin_);
    metOpacitySpin_ = new QSpinBox(this);
    metOpacitySpin_->setRange(15, 100);
    metOpacitySpin_->setSuffix(QStringLiteral(" %"));
    metOpacitySpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("测量整体透明度"),
                        QStringLiteral("控制测量线条与文字的不透明度"), metOpacitySpin_);
    metBgOpacitySpin_ = new QSpinBox(this);
    metBgOpacitySpin_->setRange(0, 100);
    metBgOpacitySpin_->setSuffix(QStringLiteral(" %"));
    metBgOpacitySpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("标签背景透明度"),
                        QStringLiteral("设为 0% 时标注仅保留边框与文字"), metBgOpacitySpin_);
    metHandleSizeSpin_ = new QSpinBox(this);
    metHandleSizeSpin_->setRange(3, 10);
    metHandleSizeSpin_->setSuffix(QStringLiteral(" px"));
    metHandleSizeSpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("控制点手柄半径"),
                        QStringLiteral("拖拽调整测量端点时的圆点手柄大小"), metHandleSizeSpin_);

    CardBuilder metUnitCard(metrology, QStringLiteral("单位、精度与自动寻边"), this);
    metUnitCombo_ = new QComboBox(this);
    metUnitCombo_->setFixedWidth(180);
    metUnitCombo_->addItem(QStringLiteral("自动 (已标定用 mm，否则 px)"), 0);
    metUnitCombo_->addItem(QStringLiteral("毫米 (mm)"), 1);
    metUnitCombo_->addItem(QStringLiteral("微米 (µm)"), 2);
    metUnitCombo_->addItem(QStringLiteral("像素 (px)"), 3);
    metUnitCard.addRow(QStringLiteral("默认测量单位"),
                       QStringLiteral("几何长度与面积标注优先采用的显示单位"), metUnitCombo_);
    metDecimalsSpin_ = new QSpinBox(this);
    metDecimalsSpin_->setRange(0, 4);
    metDecimalsSpin_->setSuffix(QStringLiteral(" 位"));
    metDecimalsSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("小数保留位数"),
                       QStringLiteral("控制距离、面积与角度显示的小数位数"), metDecimalsSpin_);
    metShowStatsCheck_ = new QCheckBox(QStringLiteral("显示均值 μ"), this);
    metUnitCard.addRow(QStringLiteral("标注附带灰度统计"),
                       QStringLiteral("在区域/剖面测量标签中同时显示区域平均灰度"),
                       metShowStatsCheck_);
    metSpacingSpin_ = new QDoubleSpinBox(this);
    metSpacingSpin_->setRange(0.0, 10.0);
    metSpacingSpin_->setDecimals(5);
    metSpacingSpin_->setSingleStep(0.01);
    metSpacingSpin_->setSuffix(QStringLiteral(" mm/px"));
    metSpacingSpin_->setFixedWidth(150);
    metUnitCard.addRow(QStringLiteral("默认物理像素尺寸"),
                       QStringLiteral("图像文件未自带标定时使用的默认像素当量"), metSpacingSpin_);
    metEdgeEnabledCheck_ = new QCheckBox(QStringLiteral("启用亚像素寻边"), this);
    metUnitCard.addRow(QStringLiteral("直线测量自动寻边"),
                       QStringLiteral("绘制直线时自动检测工件双边界并计算精确边间距"),
                       metEdgeEnabledCheck_);
    metEdgeModeCombo_ = new QComboBox(this);
    metEdgeModeCombo_->setFixedWidth(180);
    metEdgeModeCombo_->addItem(QStringLiteral("1D 高斯导数卡尺"), 0);
    metEdgeModeCombo_->addItem(QStringLiteral("Steger 亚像素轮廓"), 1);
    metUnitCard.addRow(QStringLiteral("默认寻边算法"),
                       QStringLiteral("新打开图像窗口使用的亚像素边界检测器"), metEdgeModeCombo_);
    metEdgeBandSpin_ = new QSpinBox(this);
    metEdgeBandSpin_->setRange(1, 21);
    metEdgeBandSpin_->setSuffix(QStringLiteral(" px"));
    metEdgeBandSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("寻边搜索带宽"),
                       QStringLiteral("垂直于测线的平均采样带宽"), metEdgeBandSpin_);
    metEdgeSigmaSpin_ = new QDoubleSpinBox(this);
    metEdgeSigmaSpin_->setRange(0.5, 5.0);
    metEdgeSigmaSpin_->setDecimals(2);
    metEdgeSigmaSpin_->setSingleStep(0.25);
    metEdgeSigmaSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("平滑 Sigma"),
                       QStringLiteral("计算边界梯度前的高斯平滑半径"), metEdgeSigmaSpin_);
    metEdgeThreshSpin_ = new QDoubleSpinBox(this);
    metEdgeThreshSpin_->setRange(0.05, 0.85);
    metEdgeThreshSpin_->setDecimals(2);
    metEdgeThreshSpin_->setSingleStep(0.05);
    metEdgeThreshSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("梯度阈值比例"),
                       QStringLiteral("相对最大梯度的最小边缘响应比例"), metEdgeThreshSpin_);
    metEdgePolarityCombo_ = new QComboBox(this);
    metEdgePolarityCombo_->setFixedWidth(180);
    metEdgePolarityCombo_->addItem(QStringLiteral("任意极性"), 0);
    metEdgePolarityCombo_->addItem(QStringLiteral("暗到亮 (上升沿)"), 1);
    metEdgePolarityCombo_->addItem(QStringLiteral("亮到暗 (下降沿)"), 2);
    metUnitCard.addRow(QStringLiteral("边缘极性筛选"),
                       QStringLiteral("按灰度跃变方向筛选工件边界"), metEdgePolarityCombo_);

    CardBuilder chCard(metrology, QStringLiteral("图像十字焦点"), this);
    chDefaultOnCheck_ = new QCheckBox(QStringLiteral("新图像默认显示"), this);
    chCard.addRow(QStringLiteral("默认开启十字焦点"),
                  QStringLiteral("打开新图像时是否自动显示十字参考线"), chDefaultOnCheck_);
    chColorBtn_ = makeColorPicker(this, QStringLiteral("选择十字焦点颜色"), applyHex);
    chCard.addRow(QStringLiteral("十字线颜色"), QStringLiteral("图像十字参考线的显示颜色"),
                  chColorBtn_);
    chLineWidthSpin_ = new QSpinBox(this);
    chLineWidthSpin_->setRange(1, 8);
    chLineWidthSpin_->setSuffix(QStringLiteral(" px"));
    chLineWidthSpin_->setFixedWidth(120);
    chCard.addRow(QStringLiteral("十字线粗细"), QStringLiteral("十字参考线的像素线宽"),
                  chLineWidthSpin_);
    chLineStyleCombo_ = new QComboBox(this);
    chLineStyleCombo_->setFixedWidth(160);
    chLineStyleCombo_->addItem(QStringLiteral("实线"), 0);
    chLineStyleCombo_->addItem(QStringLiteral("虚线"), 1);
    chLineStyleCombo_->addItem(QStringLiteral("点划线"), 2);
    chCard.addRow(QStringLiteral("十字线型"), QStringLiteral("实线、虚线或点划线样式"),
                  chLineStyleCombo_);
    chOpacitySpin_ = new QSpinBox(this);
    chOpacitySpin_->setRange(15, 100);
    chOpacitySpin_->setSuffix(QStringLiteral(" %"));
    chOpacitySpin_->setFixedWidth(120);
    chCard.addRow(QStringLiteral("十字线透明度"), QStringLiteral("十字参考线的不透明度"),
                  chOpacitySpin_);
    chCenterGapSpin_ = new QSpinBox(this);
    chCenterGapSpin_->setRange(0, 40);
    chCenterGapSpin_->setSuffix(QStringLiteral(" px"));
    chCenterGapSpin_->setFixedWidth(120);
    chCard.addRow(QStringLiteral("中心留空半径"),
                  QStringLiteral("在交点附近留出视野空隙，0 为完全交叉"), chCenterGapSpin_);
    chShowCoordsCheck_ = new QCheckBox(QStringLiteral("显示 (X, Y) 坐标"), this);
    chCard.addRow(QStringLiteral("交点坐标标签"), QStringLiteral("在十字焦点旁显示当前像素坐标"),
                  chShowCoordsCheck_);
    metrology->addStretch();
}

void SettingsDialog::buildAlgorithmDefaultsPage() {
    auto *filters = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Algorithm defaults"),
        QCoreApplication::translate("CtStudio", "Initial parameters for new filter sessions."),
        QStringLiteral("filter"));
    algorithmsPageIndex_ = nav_->count() - 1;
    algorithms_ = new QComboBox(this);
    algorithms_->setObjectName(QStringLiteral("AlgorithmDefaults"));
    algorithms_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    filters->addWidget(algorithms_);
    auto *forms = new QStackedWidget(this);
    filters->addWidget(forms);
    filters->addStretch();
    connect(algorithms_, &QComboBox::currentIndexChanged, forms, &QStackedWidget::setCurrentIndex);

    for (const auto &algo : proc::ImageFilterRegistry::instance().all()) {
        if (!algo || algo->parameterSchema().empty()) continue;
        const auto id = algo->id();
        auto *page = new QWidget(forms);
        auto *form = new QFormLayout(page);
        form->setRowWrapPolicy(QFormLayout::WrapLongRows);
        forms->addWidget(page);
        algorithms_->addItem(
            QCoreApplication::translate("CtDynamic", algo->displayName().toUtf8().constData()),
            id);
        const auto values = AppSettings::instance().filterDefaults(id);
        const auto defaults = algo->defaultParameters();
        const auto translated = [](const QString &text) {
            return text.isEmpty()
                       ? text
                       : QCoreApplication::translate("CtDynamic", text.toUtf8().constData());
        };
        QVector<std::function<void(QVariantMap &, bool)>> fields;
        for (const auto &d : algo->parameterSchema()) {
            QWidget *editor = nullptr;
            const auto value = values.value(d.key, d.defaultValue);
            using Kind = proc::ParameterKind;
            if (d.kind == Kind::Enum) {
                auto *box = new QComboBox(page);
                for (int i = 0; i < d.enumLabels.size(); ++i)
                    box->addItem(translated(d.enumLabels.at(i)),
                                 d.enumValues.value(i, d.enumLabels.at(i)));
                box->setCurrentIndex(qMax(0, box->findData(value)));
                editor = box;
            } else if (d.kind == Kind::Int) {
                auto *spin = new QSpinBox(page);
                spin->setRange(int(d.minValue), int(d.maxValue));
                spin->setSingleStep(qMax(1, int(d.step)));
                spin->setValue(value.toInt());
                editor = spin;
            } else if (d.kind == Kind::Double) {
                auto *spin = new QDoubleSpinBox(page);
                spin->setDecimals(d.decimals);
                spin->setRange(d.minValue, d.maxValue);
                spin->setSingleStep(d.step);
                spin->setValue(value.toDouble());
                editor = spin;
            } else if (d.kind == Kind::Bool) {
                auto *box = new QCheckBox(page);
                box->setChecked(value.toBool());
                editor = box;
            } else {
                editor = new QLineEdit(value.toString(), page);
            }
            editor->setObjectName(id + QLatin1Char('.') + d.key);
            editor->setToolTip(translated(d.tooltip));
            form->addRow((translated(d.label) + QLatin1Char(' ') + translated(d.unit)).trimmed(),
                         editor);
            fields.append([editor, d](QVariantMap &out, bool reset) {
                if (auto *box = qobject_cast<QComboBox *>(editor)) {
                    if (reset) box->setCurrentIndex(qMax(0, box->findData(d.defaultValue)));
                    else out.insert(d.key, box->currentData());
                } else {
                    const auto property = editor->metaObject()->userProperty();
                    if (reset) property.write(editor, d.defaultValue);
                    else out.insert(d.key, property.read(editor));
                }
            });
        }
        QVariantMap initial;
        for (const auto &field : fields) field(initial, false);
        algorithmBindings_.append(
            [fields, id, defaults, initial, saved = values](bool reset) mutable {
                QVariantMap params;
                for (const auto &field : fields) field(params, reset);
                if (reset) return;
                QVariantMap overrides;
                for (auto it = params.cbegin(); it != params.cend(); ++it) {
                    if (it.value() == defaults.value(it.key())) continue;
                    if (saved.contains(it.key()) || initial.value(it.key()) != it.value())
                        overrides.insert(it.key(), it.value());
                }
                if (overrides != saved) {
                    AppSettings::instance().setFilterDefaults(id, overrides);
                    saved = overrides;
                }
                initial = params;
            });
    }
}

} // namespace ct
