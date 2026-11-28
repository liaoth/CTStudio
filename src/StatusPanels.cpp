#include "StatusPanels.h"

#include "AppSettings.h"
#include "IconManager.h"
#include "Logging.h"
#include "Theme.h"

#include <QComboBox>
#include <QDateTime>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStyle>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVBoxLayout>

namespace ct {
namespace {

void repolishWidget(QWidget *w) {
    if (w && w->style()) {
        w->style()->unpolish(w);
        w->style()->polish(w);
        w->update();
    }
}

inline void setTextIfChanged(QLabel *label, const QString &text) {
    if (label && label->text() != text) {
        label->setText(text);
    }
}

inline void setEnabledIfChanged(QWidget *widget, bool enabled) {
    if (widget && widget->isEnabled() != enabled) {
        widget->setEnabled(enabled);
    }
}

inline void setToolTipIfChanged(QWidget *widget, const QString &tip) {
    if (widget && widget->toolTip() != tip) {
        widget->setToolTip(tip);
    }
}

inline void setCellTextIfChanged(QTableWidget *table, int row, int col,
                                 const QString &text) {
    if (!table) return;
    if (auto *existing = table->item(row, col)) {
        if (existing->text() != text) {
            existing->setText(text);
        }
    } else {
        auto *it = new QTableWidgetItem(text);
        it->setFlags(it->flags() & ~Qt::ItemIsEditable);
        table->setItem(row, col, it);
    }
}

QWidget *buildPanelHeader(const QString &title, const QString &subtitle,
                          QLabel **outLed, QLabel **outBadge, QWidget *parent) {
    auto *header = new QWidget(parent);
    auto *row = new QHBoxLayout(header);
    row->setContentsMargins(0, 0, 0, 2);
    row->setSpacing(8);
    auto *col = new QVBoxLayout;
    col->setSpacing(2);
    auto *titleRow = new QHBoxLayout;
    titleRow->setContentsMargins(0, 0, 0, 0);
    titleRow->setSpacing(6);
    auto *led = new QLabel(header);
    led->setObjectName(QStringLiteral("StatusLed"));
    led->setProperty("status", QStringLiteral("ready"));
    auto *titleLbl = new QLabel(title, header);
    titleLbl->setObjectName(QStringLiteral("PanelTitle"));
    titleRow->addWidget(led, 0, Qt::AlignVCenter);
    titleRow->addWidget(titleLbl, 0, Qt::AlignVCenter);
    titleRow->addStretch(1);
    auto *subLbl = new QLabel(subtitle, header);
    subLbl->setObjectName(QStringLiteral("PanelSubtitle"));
    subLbl->setWordWrap(true);
    col->addLayout(titleRow);
    col->addWidget(subLbl);
    row->addLayout(col, 1);

    auto *badge = new QLabel(QStringLiteral("模拟就绪"), header);
    badge->setObjectName(QStringLiteral("PanelBadge"));
    badge->setAlignment(Qt::AlignCenter);
    row->addWidget(badge, 0, Qt::AlignTop);
    if (outLed) *outLed = led;
    if (outBadge) *outBadge = badge;
    return header;
}

QScrollArea *wrapScrollableBody(QWidget *content, QWidget *parent) {
    auto *scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setWidget(content);
    return scroll;
}

QTableWidget *createStandardTable(const QStringList &headers, QWidget *parent) {
    auto *table = new QTableWidget(parent);
    table->setColumnCount(headers.size());
    table->setHorizontalHeaderLabels(headers);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setAlternatingRowColors(true);
    table->setShowGrid(false);
    table->setWordWrap(false);
    table->setTextElideMode(Qt::ElideRight);
    table->verticalHeader()->setVisible(false);
    table->verticalHeader()->setDefaultSectionSize(26);
    table->horizontalHeader()->setHighlightSections(false);
    table->horizontalHeader()->setFixedHeight(28);
    table->horizontalHeader()->setStretchLastSection(true);
    table->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    return table;
}

QTableWidgetItem *roItem(const QString &text) {
    auto *it = new QTableWidgetItem(text);
    it->setFlags(it->flags() & ~Qt::ItemIsEditable);
    return it;
}

QString formatEpochTime(acq::SystemClock::time_point tp) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        tp.time_since_epoch())
                        .count();
    if (ms <= 0) return QStringLiteral("—");
    return QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("HH:mm:ss"));
}

} // namespace

// ===========================================================================
// SourceControlPanel
// ===========================================================================

SourceControlPanel::SourceControlPanel(acq::AcquisitionRuntime *runtime,
                                       QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);

    auto *body = new QWidget;
    body->setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(body);
    layout->setContentsMargins(12, 10, 12, 10);
    layout->setSpacing(8);

    layout->addWidget(buildPanelHeader(
        QStringLiteral("射线源与光路组合"),
        QStringLiteral("唯一活动源探组合与出束安全控制"),
        &led_, &identityBadge_, body));

    // Card 1: Active Pair Switcher & Emergency X-Ray Off
    auto *pairCard = new QFrame(body);
    pairCard->setObjectName(QStringLiteral("PanelCard"));
    auto *pairLayout = new QVBoxLayout(pairCard);
    pairLayout->setContentsMargins(10, 8, 10, 8);
    pairLayout->setSpacing(6);

    activePairLabel_ = new QLabel(pairCard);
    activePairLabel_->setObjectName(QStringLiteral("PanelValue"));
    interlockLabel_ = new QLabel(pairCard);
    interlockLabel_->setObjectName(QStringLiteral("PanelSubtitle"));

    auto *switchRow = new QHBoxLayout;
    pairCombo_ = new QComboBox(pairCard);
    pairCombo_->setObjectName(QStringLiteral("PairSelectCombo"));
    pairCombo_->addItem(QStringLiteral("P300_AREA (300kV + 4343HE)"),
                        static_cast<int>(acq::PairId::P300_AREA));
    pairCombo_->addItem(QStringLiteral("P300_LINE (300kV + 线阵)"),
                        static_cast<int>(acq::PairId::P300_LINE));
    pairCombo_->addItem(QStringLiteral("P600_AREA (600kV + 4343HE)"),
                        static_cast<int>(acq::PairId::P600_AREA));
    pairCombo_->addItem(QStringLiteral("P600_LINE (600kV + 线阵)"),
                        static_cast<int>(acq::PairId::P600_LINE));
    auto *switchBtn = new QPushButton(QStringLiteral("切换组合"), pairCard);
    switchBtn->setProperty("variant", QStringLiteral("secondary"));
    switchRow->addWidget(pairCombo_, 1);
    switchRow->addWidget(switchBtn);

    pairLayout->addWidget(activePairLabel_);
    pairLayout->addWidget(interlockLabel_);
    pairLayout->addLayout(switchRow);
    layout->addWidget(pairCard);

    // Card 2: Source Parameters & Telemetry
    auto *srcCard = new QFrame(body);
    srcCard->setObjectName(QStringLiteral("PanelCard"));
    auto *form = new QFormLayout(srcCard);
    form->setContentsMargins(10, 8, 10, 8);
    form->setSpacing(6);

    viewSourceCombo_ = new QComboBox(srcCard);
    viewSourceCombo_->addItem(QStringLiteral("S300 · 300kV 微焦点 (X-COM)"),
                              static_cast<int>(acq::SourceId::S300));
    viewSourceCombo_->addItem(QStringLiteral("S600 · 600kV 高能双焦点"),
                              static_cast<int>(acq::SourceId::S600));
    form->addRow(QStringLiteral("查看源"), viewSourceCombo_);

    kvSpin_ = new QDoubleSpinBox(srcCard);
    kvSpin_->setRange(20.0, 600.0);
    kvSpin_->setSuffix(QStringLiteral(" kV"));
    kvSpin_->setValue(120.0);
    form->addRow(QStringLiteral("设定电压"), kvSpin_);

    uaSpin_ = new QDoubleSpinBox(srcCard);
    uaSpin_->setRange(5.0, 5000.0);
    uaSpin_->setSuffix(QStringLiteral(" µA"));
    uaSpin_->setValue(150.0);
    form->addRow(QStringLiteral("设定电流"), uaSpin_);

    focusCombo_ = new QComboBox(srcCard);
    focusCombo_->addItem(QStringLiteral("小焦点 (Small)"),
                         static_cast<int>(acq::FocalSpot::Small));
    focusCombo_->addItem(QStringLiteral("大焦点 (Large)"),
                         static_cast<int>(acq::FocalSpot::Large));
    form->addRow(QStringLiteral("焦点档位"), focusCombo_);

    actualKvUaLabel_ = new QLabel(QStringLiteral("0.0 kV / 0.0 µA"), srcCard);
    actualKvUaLabel_->setObjectName(QStringLiteral("PanelValue"));
    form->addRow(QStringLiteral("实测回读"), actualKvUaLabel_);

    xrayStateLabel_ = new QLabel(QStringLiteral("已关束"), srcCard);
    xrayStateLabel_->setObjectName(QStringLiteral("PanelValue"));
    form->addRow(QStringLiteral("出束/就绪"), xrayStateLabel_);

    qualityLabel_ = new QLabel(QStringLiteral("Fresh"), srcCard);
    qualityLabel_->setObjectName(QStringLiteral("PanelValue"));
    form->addRow(QStringLiteral("状态质量"), qualityLabel_);

    flashoverLabel_ = new QLabel(QStringLiteral("0 次 · 未锁定"), srcCard);
    flashoverLabel_->setObjectName(QStringLiteral("PanelValue"));
    form->addRow(QStringLiteral("闪络监控"), flashoverLabel_);

    auto *btnRow1 = new QHBoxLayout;
    applyParamBtn_ = new QPushButton(QStringLiteral("应用参数"), srcCard);
    warmupBtn_ = new QPushButton(QStringLiteral("预热/准备"), srcCard);
    warmupBtn_->setProperty("variant", QStringLiteral("secondary"));
    btnRow1->addWidget(applyParamBtn_);
    btnRow1->addWidget(warmupBtn_);
    form->addRow(btnRow1);

    auto *btnRow2 = new QHBoxLayout;
    xrayOffBtn_ = new QPushButton(QStringLiteral("立即关束"), srcCard);
    xrayOffBtn_->setProperty("variant", QStringLiteral("primary"));
    FaultResetBtn_ = new QPushButton(QStringLiteral("故障复位"), srcCard);
    FaultResetBtn_->setProperty("variant", QStringLiteral("secondary"));
    btnRow2->addWidget(xrayOffBtn_);
    btnRow2->addWidget(FaultResetBtn_);
    form->addRow(btnRow2);

    layout->addWidget(srcCard);
    layout->addStretch(1);
    outer->addWidget(wrapScrollableBody(body, this));

    connect(switchBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto target = static_cast<acq::PairId>(pairCombo_->currentData().toInt());
        if (onRequestPairSwitch) {
            onRequestPairSwitch(target);
        } else {
            const auto res = runtime_->devices().requestSwitchPair(target, false);
            if (onStatusFeedback) {
                onStatusFeedback(
                    res.ok() ? QStringLiteral("已切换活动组合至 %1")
                                   .arg(QString::fromLatin1(acq::toString(target)))
                             : QString::fromStdString(res.error.message),
                    !res.ok());
            }
        }
        refreshFromRuntime();
    });

    connect(viewSourceCombo_, &QComboBox::currentIndexChanged, this,
            [this](int) { refreshFromRuntime(); });

    connect(applyParamBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto sid = static_cast<acq::SourceId>(viewSourceCombo_->currentData().toInt());
        auto res = runtime_->devices().setSourceParameters(
            sid, kvSpin_->value(), uaSpin_->value());
        if (res.ok() && sid == acq::SourceId::S600) {
            res = runtime_->devices().selectS600Focus(
                static_cast<acq::FocalSpot>(focusCombo_->currentData().toInt()));
        }
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("源参数已下发并校验")
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(warmupBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto sid = static_cast<acq::SourceId>(viewSourceCombo_->currentData().toInt());
        const auto res = runtime_->devices().runSourceMaintenance(
            sid, acq::SourceMaintenanceKind::StartUp);
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("射线源 StartUp 预热准备完成")
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(xrayOffBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto res = runtime_->devices().manualXRayOffAll();
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("双射线源已确认安全关束")
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(FaultResetBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto res = runtime_->devices().resetDeviceFaultsAndRecover();
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("硬件故障已复位并通过安全复核")
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    refreshFromRuntime();
}

void SourceControlPanel::refreshFromRuntime() {
    if (!runtime_) return;
    const auto activePair = runtime_->devices().activePair();
    const auto sysState = runtime_->devices().systemState();
    const auto sid =
        static_cast<acq::SourceId>(viewSourceCombo_->currentData().toInt());
    auto *src = runtime_->devices().source(sid);
    if (!src) return;
    const auto snap = src->snapshot();
    const auto safeSnap = runtime_->devices().safetyMonitor()->snapshot();

    setTextIfChanged(
        activePairLabel_,
        QStringLiteral("已生效组合：%1 · 系统：%2")
            .arg(QString::fromLatin1(acq::toString(activePair)),
                 QString::fromLatin1(acq::toString(sysState))));
    setTextIfChanged(
        interlockLabel_,
        safeSnap.allClear()
            ? QStringLiteral("联锁通过（门禁闭锁 · 急停释放 · 冷却正常）")
            : QStringLiteral("联锁阻断：%1")
                  .arg(QString::fromStdString(safeSnap.lastError.message)));

    setTextIfChanged(identityBadge_,
                     snap.identity.simulated ? QStringLiteral("模拟设备")
                                             : QStringLiteral("实机连接"));

    const bool xrayOn = snap.xrayActualOn.value_or(false);
    const QString ledState =
        (sysState == acq::SystemState::FaultLocked || !snap.lastError.ok())
            ? QStringLiteral("fault")
            : (xrayOn ? QStringLiteral("demo") : QStringLiteral("ready"));
    if (led_->property("status").toString() != ledState) {
        led_->setProperty("status", ledState);
        repolishWidget(led_);
    }

    setTextIfChanged(
        actualKvUaLabel_,
        QStringLiteral("%1 kV / %2 µA (%3)")
            .arg(snap.actualKv, 0, 'f', 1)
            .arg(snap.actualMicroAmp, 0, 'f', 1)
            .arg(QString::fromLatin1(acq::toString(snap.actualFocus))));

    const QString onStr = !snap.xrayActualOn.has_value()
                              ? QStringLiteral("关束反馈未知")
                              : (*snap.xrayActualOn ? QStringLiteral("出束中")
                                                     : QStringLiteral("已关束"));
    setTextIfChanged(
        xrayStateLabel_,
        QStringLiteral("%1 · XrayReady=%2")
            .arg(onStr, snap.xrayReady ? QStringLiteral("TRUE")
                                       : QStringLiteral("FALSE")));
    setTextIfChanged(qualityLabel_, QString::fromLatin1(acq::toString(snap.quality)));
    setTextIfChanged(
        flashoverLabel_,
        QStringLiteral("%1 次 · %2")
            .arg(snap.flashoverCount)
            .arg(snap.isLockingXray ? QStringLiteral("锁定出束")
                                    : QStringLiteral("正常")));

    const bool isActiveSrc = (acq::pairSource(activePair) == sid);
    const bool idle = (sysState == acq::SystemState::Idle);
    setEnabledIfChanged(focusCombo_, sid == acq::SourceId::S600 && isActiveSrc && idle);
    setToolTipIfChanged(
        focusCombo_,
        sid == acq::SourceId::S600
            ? QStringLiteral("选择 S600 大小焦点（仅空闲且已关束时可改）")
            : QStringLiteral("S300 微焦点源无大小焦点档位切换"));
    setEnabledIfChanged(applyParamBtn_, isActiveSrc && idle);
    setEnabledIfChanged(warmupBtn_, isActiveSrc && idle);
}

// ===========================================================================
// DetectorAuxPanel
// ===========================================================================

DetectorAuxPanel::DetectorAuxPanel(acq::AcquisitionRuntime *runtime,
                                   QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);

    auto *body = new QWidget;
    body->setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(body);
    layout->setContentsMargins(12, 10, 12, 10);
    layout->setSpacing(8);

    layout->addWidget(buildPanelHeader(
        QStringLiteral("探测器与射束辅助机构"),
        QStringLiteral("D4343 面阵 / DLINE 线阵 · 钨门与滤波片"),
        &led_, &identityBadge_, body));

    auto *detCard = new QFrame(body);
    detCard->setObjectName(QStringLiteral("PanelCard"));
    auto *detForm = new QFormLayout(detCard);
    detForm->setContentsMargins(10, 8, 10, 8);
    detForm->setSpacing(6);

    detNameLabel_ = new QLabel(detCard);
    detNameLabel_->setObjectName(QStringLiteral("PanelValue"));
    detModeLabel_ = new QLabel(detCard);
    detModeLabel_->setObjectName(QStringLiteral("PanelValue"));
    detCountsLabel_ = new QLabel(detCard);
    detCountsLabel_->setObjectName(QStringLiteral("PanelValue"));
    detCalLabel_ = new QLabel(detCard);
    detCalLabel_->setObjectName(QStringLiteral("PanelValue"));

    detForm->addRow(QStringLiteral("活动探测器"), detNameLabel_);
    detForm->addRow(QStringLiteral("模式/速率"), detModeLabel_);
    detForm->addRow(QStringLiteral("接收/丢弃"), detCountsLabel_);
    detForm->addRow(QStringLiteral("内部校准"), detCalLabel_);
    layout->addWidget(detCard);

    // Auxiliary: COL600 & FILTER300
    auto *auxCard = new QFrame(body);
    auxCard->setObjectName(QStringLiteral("PanelCard"));
    auto *auxForm = new QFormLayout(auxCard);
    auxForm->setContentsMargins(10, 8, 10, 8);
    auxForm->setSpacing(6);

    colHorizSpin_ = new QDoubleSpinBox(auxCard);
    colHorizSpin_->setRange(0.0, 430.0);
    colHorizSpin_->setSuffix(QStringLiteral(" mm"));
    colHorizSpin_->setValue(100.0);
    colVertSpin_ = new QDoubleSpinBox(auxCard);
    colVertSpin_->setRange(0.0, 430.0);
    colVertSpin_->setSuffix(QStringLiteral(" mm"));
    colVertSpin_->setValue(100.0);
    colActualLabel_ = new QLabel(auxCard);
    colActualLabel_->setObjectName(QStringLiteral("PanelValue"));
    colApplyBtn_ = new QPushButton(QStringLiteral("设置 COL600 钨门开口"), auxCard);
    colApplyBtn_->setProperty("variant", QStringLiteral("secondary"));

    auxForm->addRow(QStringLiteral("钨门水平"), colHorizSpin_);
    auxForm->addRow(QStringLiteral("钨门垂直"), colVertSpin_);
    auxForm->addRow(QStringLiteral("钨门实测"), colActualLabel_);
    auxForm->addRow(colApplyBtn_);

    filterCombo_ = new QComboBox(auxCard);
    filterCombo_->addItem(QStringLiteral("档位 0 · 空档"), 0);
    filterCombo_->addItem(QStringLiteral("档位 1 · Al 1.0mm"), 1);
    filterCombo_->addItem(QStringLiteral("档位 2 · Cu 0.5mm"), 2);
    filterCombo_->addItem(QStringLiteral("档位 3 · Cu 1.5mm"), 3);
    filterCombo_->setCurrentIndex(1);
    filterActualLabel_ = new QLabel(auxCard);
    filterActualLabel_->setObjectName(QStringLiteral("PanelValue"));
    filterApplyBtn_ = new QPushButton(QStringLiteral("切换 FILTER300 滤波档"), auxCard);
    filterApplyBtn_->setProperty("variant", QStringLiteral("secondary"));

    auxForm->addRow(QStringLiteral("滤波档位"), filterCombo_);
    auxForm->addRow(QStringLiteral("滤波实测"), filterActualLabel_);
    auxForm->addRow(filterApplyBtn_);

    layout->addWidget(auxCard);
    layout->addStretch(1);
    outer->addWidget(wrapScrollableBody(body, this));

    connect(colApplyBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto res = runtime_->devices().setCollimatorAperture(
            colHorizSpin_->value(), colVertSpin_->value());
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("COL600 钨门开口已到位")
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(filterApplyBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto res = runtime_->devices().selectS300FilterSlot(
            filterCombo_->currentData().toInt());
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("FILTER300 滤波档位切换完成")
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    refreshFromRuntime();
}

void DetectorAuxPanel::refreshFromRuntime() {
    if (!runtime_) return;
    const auto activePair = runtime_->devices().activePair();
    const bool idle = (runtime_->devices().systemState() == acq::SystemState::Idle);
    auto *det = runtime_->devices().activeDetector();
    if (!det) return;
    const auto ds = det->snapshot();
    const auto cs = runtime_->devices().collimator()->snapshot();
    const auto fs = runtime_->devices().filterChanger()->snapshot();

    setTextIfChanged(identityBadge_,
                     ds.identity.simulated ? QStringLiteral("模拟设备")
                                           : QStringLiteral("实机连接"));
    setTextIfChanged(
        detNameLabel_,
        QStringLiteral("%1 (%2)")
            .arg(QString::fromStdString(ds.identity.logicalId),
                 QString::fromStdString(ds.identity.serialNumber)));
    setTextIfChanged(
        detModeLabel_,
        QStringLiteral("Mode %1 · %2 Hz · Epoch %3")
            .arg(ds.activeConfig.modeId)
            .arg(ds.activeConfig.rateHz, 0, 'f', 1)
            .arg(ds.acquisitionEpoch));
    setTextIfChanged(
        detCountsLabel_,
        QStringLiteral("收 %1 / 丢 %2 / 队 %3")
            .arg(ds.receivedCount)
            .arg(ds.droppedCount)
            .arg(ds.queuedItems));
    setTextIfChanged(detCalLabel_,
                     ds.internalCalibrationAvailable
                         ? QStringLiteral("可用 · 已绑定")
                         : QStringLiteral("不可用"));

    setTextIfChanged(
        colActualLabel_,
        cs.quality == acq::DataQuality::Fresh
            ? QStringLiteral("H %1 × V %2 mm (%3)")
                  .arg(cs.actualHorizontalMm, 0, 'f', 1)
                  .arg(cs.actualVerticalMm, 0, 'f', 1)
                  .arg(cs.inPosition ? QStringLiteral("到位") : QStringLiteral("未到位"))
            : QStringLiteral("未知"));
    setTextIfChanged(
        filterActualLabel_,
        fs.quality == acq::DataQuality::Fresh
            ? QStringLiteral("档位 %1 (%2)")
                  .arg(fs.actualSlot)
                  .arg(fs.inPosition ? QStringLiteral("到位") : QStringLiteral("忙/异常"))
            : QStringLiteral("未知"));

    const bool isS600 = (acq::pairSource(activePair) == acq::SourceId::S600);
    setEnabledIfChanged(colHorizSpin_, isS600 && idle);
    setEnabledIfChanged(colVertSpin_, isS600 && idle);
    setEnabledIfChanged(colApplyBtn_, isS600 && idle);
    setToolTipIfChanged(
        colApplyBtn_,
        isS600 ? QStringLiteral("调节 600kV 射束准直钨门开口")
               : QStringLiteral("当前为 S300 组合，COL600 仅适用于 S600"));

    setEnabledIfChanged(filterCombo_, !isS600 && idle);
    setEnabledIfChanged(filterApplyBtn_, !isS600 && idle);
    setToolTipIfChanged(
        filterApplyBtn_,
        !isS600 ? QStringLiteral("切换 300kV 离散滤波片档位")
                : QStringLiteral("当前为 S600 组合，FILTER300 仅适用于 S300"));
}

// ===========================================================================
// MotionControlPanel (7 Logical Axes + Press/Release/FocusOut Safe Jog)
// ===========================================================================

MotionControlPanel::MotionControlPanel(acq::AcquisitionRuntime *runtime,
                                       QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 10, 12, 10);
    layout->setSpacing(8);

    layout->addWidget(buildPanelHeader(
        QStringLiteral("七轴运动控制"),
        QStringLiteral("TR/TX/TY/DX/DY/DZ/SZ 共用机构防碰撞定位"),
        &led_, &identityBadge_, this));

    axesTable_ = createStandardTable(
        {QStringLiteral("逻辑轴"), QStringLiteral("实测位置"),
         QStringLiteral("状态")},
        this);
    axesTable_->setRowCount(static_cast<int>(acq::kAllAxes.size()));
    const QStringList names = {
        QStringLiteral("TR 转台旋转"), QStringLiteral("TX 转台左右"),
        QStringLiteral("TY 转台前后"), QStringLiteral("DX 探测器左右"),
        QStringLiteral("DY 探测器前后"), QStringLiteral("DZ 探测器升降"),
        QStringLiteral("SZ 射线源升降")};
    for (int r = 0; r < names.size(); ++r) {
        axesTable_->setItem(r, 0, roItem(names[r]));
        axesTable_->setItem(r, 1, roItem(QStringLiteral("0.00")));
        axesTable_->setItem(r, 2, roItem(QStringLiteral("未连接")));
    }
    axesTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    axesTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    axesTable_->setMinimumHeight(150);
    layout->addWidget(axesTable_, 1);

    auto *ctrlCard = new QFrame(this);
    ctrlCard->setObjectName(QStringLiteral("PanelCard"));
    auto *grid = new QGridLayout(ctrlCard);
    grid->setContentsMargins(8, 6, 8, 6);
    grid->setSpacing(6);

    axisCombo_ = new QComboBox(ctrlCard);
    for (int i = 0; i < names.size(); ++i) {
        axisCombo_->addItem(names[i], static_cast<int>(acq::kAllAxes[static_cast<std::size_t>(i)]));
    }
    targetSpin_ = new QDoubleSpinBox(ctrlCard);
    targetSpin_->setRange(-720.0, 1400.0);
    targetSpin_->setDecimals(2);
    speedSpin_ = new QDoubleSpinBox(ctrlCard);
    speedSpin_->setRange(1.0, 90.0);
    speedSpin_->setValue(20.0);
    speedSpin_->setSuffix(QStringLiteral(" /s"));

    auto *moveBtn = new QPushButton(QStringLiteral("定位"), ctrlCard);
    auto *homeBtn = new QPushButton(QStringLiteral("回零"), ctrlCard);
    homeBtn->setProperty("variant", QStringLiteral("secondary"));
    jogNegBtn_ = new QPushButton(QStringLiteral("点动 -"), ctrlCard);
    jogNegBtn_->setProperty("variant", QStringLiteral("secondary"));
    jogPosBtn_ = new QPushButton(QStringLiteral("点动 +"), ctrlCard);
    jogPosBtn_->setProperty("variant", QStringLiteral("secondary"));
    auto *stopBtn = new QPushButton(QStringLiteral("停止全部轴"), ctrlCard);
    stopBtn->setProperty("variant", QStringLiteral("primary"));

    jogNegBtn_->installEventFilter(this);
    jogPosBtn_->installEventFilter(this);

    grid->addWidget(axisCombo_, 0, 0, 1, 2);
    grid->addWidget(targetSpin_, 0, 2);
    grid->addWidget(speedSpin_, 0, 3);
    grid->addWidget(moveBtn, 1, 0);
    grid->addWidget(homeBtn, 1, 1);
    grid->addWidget(jogNegBtn_, 1, 2);
    grid->addWidget(jogPosBtn_, 1, 3);
    grid->addWidget(stopBtn, 2, 0, 1, 4);
    layout->addWidget(ctrlCard);

    connect(moveBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        const auto res = runtime_->devices().moveAxisAbsolute(
            ax, targetSpin_->value(), speedSpin_->value());
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("轴 %1 已到位")
                               .arg(QString::fromLatin1(acq::toString(ax)))
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(homeBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        const auto res = runtime_->devices().homeAxis(ax);
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("轴 %1 回零完成")
                               .arg(QString::fromLatin1(acq::toString(ax)))
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(jogNegBtn_, &QPushButton::pressed, this, [this]() {
        if (!runtime_) return;
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        (void)runtime_->devices().jogAxisStart(ax, -1, speedSpin_->value());
        refreshFromRuntime();
    });
    connect(jogNegBtn_, &QPushButton::released, this, [this]() {
        if (!runtime_) return;
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        (void)runtime_->devices().jogAxisStop(ax);
        refreshFromRuntime();
    });
    connect(jogPosBtn_, &QPushButton::pressed, this, [this]() {
        if (!runtime_) return;
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        (void)runtime_->devices().jogAxisStart(ax, +1, speedSpin_->value());
        refreshFromRuntime();
    });
    connect(jogPosBtn_, &QPushButton::released, this, [this]() {
        if (!runtime_) return;
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        (void)runtime_->devices().jogAxisStop(ax);
        refreshFromRuntime();
    });
    connect(stopBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        (void)runtime_->devices().stopAllMotion();
        if (onStatusFeedback) onStatusFeedback(QStringLiteral("已下发全轴停止请求"), false);
        refreshFromRuntime();
    });

    refreshFromRuntime();
}

bool MotionControlPanel::eventFilter(QObject *watched, QEvent *event) {
    // Section 11: Losing focus while holding Jog MUST trigger immediate stop!
    if ((watched == jogNegBtn_ || watched == jogPosBtn_) &&
        event->type() == QEvent::FocusOut && runtime_) {
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        (void)runtime_->devices().jogAxisStop(ax);
    }
    return QWidget::eventFilter(watched, event);
}

void MotionControlPanel::refreshFromRuntime() {
    if (!runtime_ || !runtime_->devices().motion()) return;
    const auto ms = runtime_->devices().motion()->snapshot();
    setTextIfChanged(identityBadge_,
                     ms.identity.simulated ? QStringLiteral("模拟七轴")
                                           : QStringLiteral("实机控制"));
    for (std::size_t i = 0; i < acq::kAllAxes.size(); ++i) {
        const auto &st = ms.axes[i];
        const QString unit = (st.id == acq::AxisId::TR) ? QStringLiteral("°")
                                                        : QStringLiteral(" mm");
        const QString posText =
            !st.configured
                ? QStringLiteral("—")
                : (st.id == acq::AxisId::TR
                       ? QStringLiteral("%1° (显示 %2°)")
                             .arg(st.position, 0, 'f', 2)
                             .arg(st.displayAngleDeg, 0, 'f', 1)
                       : QStringLiteral("%1%2").arg(st.position, 0, 'f', 2).arg(unit));
        const QString stateText =
            !st.configured
                ? QStringLiteral("未配置")
                : st.faulted
                      ? QStringLiteral("故障")
                      : st.moving
                            ? QStringLiteral("运动中")
                            : (st.homed ? QStringLiteral("已回零·就绪")
                                        : QStringLiteral("未回零"));
        setCellTextIfChanged(axesTable_, static_cast<int>(i), 1, posText);
        setCellTextIfChanged(axesTable_, static_cast<int>(i), 2, stateText);
    }
}

// ===========================================================================
// ScanRecipePanel
// ===========================================================================

ScanRecipePanel::ScanRecipePanel(acq::AcquisitionRuntime *runtime,
                                 QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);

    auto *body = new QWidget;
    body->setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(body);
    layout->setContentsMargins(12, 10, 12, 10);
    layout->setSpacing(8);

    layout->addWidget(buildPanelHeader(
        QStringLiteral("DR / CT 采集配方"),
        QStringLiteral("预检阻碍诊断、参数冻结与扫描执行"),
        &led_, &stateBadge_, body));

    auto *card = new QFrame(body);
    card->setObjectName(QStringLiteral("PanelCard"));
    auto *form = new QFormLayout(card);
    form->setContentsMargins(10, 8, 10, 8);
    form->setSpacing(6);

    kindCombo_ = new QComboBox(card);
    kindCombo_->addItem(QStringLiteral("面阵实时预览 (Preview)"),
                        static_cast<int>(acq::ScanKind::AreaPreview));
    kindCombo_->addItem(QStringLiteral("面阵 DR 拍片 (Area DR)"),
                        static_cast<int>(acq::ScanKind::AreaDR));
    kindCombo_->addItem(QStringLiteral("SZ/DZ 线阵 DR (Line DR)"),
                        static_cast<int>(acq::ScanKind::LineDR));
    kindCombo_->addItem(QStringLiteral("面阵步进 CT (Step CT)"),
                        static_cast<int>(acq::ScanKind::AreaStepCT));
    kindCombo_->addItem(QStringLiteral("面阵连续飞拍 CT (Cont. CT)"),
                        static_cast<int>(acq::ScanKind::AreaContinuousCT));
    kindCombo_->addItem(QStringLiteral("线阵分层 CT (Line CT)"),
                        static_cast<int>(acq::ScanKind::LineCT));
    kindCombo_->setCurrentIndex(1);

    kvSpin_ = new QDoubleSpinBox(card);
    kvSpin_->setRange(20.0, 600.0);
    kvSpin_->setValue(120.0);
    kvSpin_->setSuffix(QStringLiteral(" kV"));
    uaSpin_ = new QDoubleSpinBox(card);
    uaSpin_->setRange(5.0, 5000.0);
    uaSpin_->setValue(150.0);
    uaSpin_->setSuffix(QStringLiteral(" µA"));

    countSpin_ = new QSpinBox(card);
    countSpin_->setRange(1, 3600);
    countSpin_->setValue(8);
    avgSpin_ = new QSpinBox(card);
    avgSpin_->setRange(1, 64);
    avgSpin_->setValue(2);
    spanSpin_ = new QDoubleSpinBox(card);
    spanSpin_->setRange(10.0, 720.0);
    spanSpin_->setValue(360.0);
    spanSpin_->setSuffix(QStringLiteral("°"));
    discardSpin_ = new QSpinBox(card);
    discardSpin_->setRange(0, 16);
    discardSpin_->setValue(0);

    form->addRow(QStringLiteral("采集流程"), kindCombo_);
    form->addRow(QStringLiteral("配方电压"), kvSpin_);
    form->addRow(QStringLiteral("配方电流"), uaSpin_);
    form->addRow(QStringLiteral("帧数/投影数"), countSpin_);
    form->addRow(QStringLiteral("多帧平均"), avgSpin_);
    form->addRow(QStringLiteral("旋转角度"), spanSpin_);
    form->addRow(QStringLiteral("残影丢帧"), discardSpin_);
    layout->addWidget(card);

    preflightLabel_ = new QLabel(body);
    preflightLabel_->setObjectName(QStringLiteral("PanelNote"));
    preflightLabel_->setWordWrap(true);
    layout->addWidget(preflightLabel_);

    auto *row1 = new QHBoxLayout;
    startBtn_ = new QPushButton(QStringLiteral("启动采集"), body);
    startBtn_->setProperty("variant", QStringLiteral("primary"));
    stopBtn_ = new QPushButton(QStringLiteral("停止/中止"), body);
    stopBtn_->setProperty("variant", QStringLiteral("secondary"));
    row1->addWidget(startBtn_);
    row1->addWidget(stopBtn_);
    layout->addLayout(row1);

    auto *row2 = new QHBoxLayout;
    pauseBtn_ = new QPushButton(QStringLiteral("边界暂停"), body);
    pauseBtn_->setProperty("variant", QStringLiteral("secondary"));
    resumeBtn_ = new QPushButton(QStringLiteral("复核继续"), body);
    resumeBtn_->setProperty("variant", QStringLiteral("secondary"));
    row2->addWidget(pauseBtn_);
    row2->addWidget(resumeBtn_);
    layout->addLayout(row2);

    layout->addStretch(1);
    outer->addWidget(wrapScrollableBody(body, this));

    auto markDirtyAndRefresh = [this]() {
        preflightDirty_ = true;
        refreshFromRuntime();
    };
    connect(kindCombo_, &QComboBox::currentIndexChanged, this,
            [markDirtyAndRefresh](int) { markDirtyAndRefresh(); });
    connect(kvSpin_, &QDoubleSpinBox::valueChanged, this,
            [markDirtyAndRefresh](double) { markDirtyAndRefresh(); });
    connect(uaSpin_, &QDoubleSpinBox::valueChanged, this,
            [markDirtyAndRefresh](double) { markDirtyAndRefresh(); });
    connect(countSpin_, &QSpinBox::valueChanged, this,
            [markDirtyAndRefresh](int) { markDirtyAndRefresh(); });
    connect(avgSpin_, &QSpinBox::valueChanged, this,
            [markDirtyAndRefresh](int) { markDirtyAndRefresh(); });
    connect(spanSpin_, &QDoubleSpinBox::valueChanged, this,
            [markDirtyAndRefresh](double) { markDirtyAndRefresh(); });
    connect(discardSpin_, &QSpinBox::valueChanged, this,
            [markDirtyAndRefresh](int) { markDirtyAndRefresh(); });

    connect(startBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        std::string runId;
        const auto res = runtime_->acquisition().startRun(buildRecipeFromUi(), &runId);
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("已启动采集任务 %1")
                               .arg(QString::fromStdString(runId))
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(pauseBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto res = runtime_->acquisition().requestPause();
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("已请求在安全投影/层结束边界暂停")
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(resumeBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto res = runtime_->acquisition().requestResume();
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("安全预检通过，已恢复采集")
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(stopBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        (void)runtime_->acquisition().requestStopOrAbort("操作员手动停止");
        if (onStatusFeedback) onStatusFeedback(QStringLiteral("正在安全停止并收束数据…"), false);
        refreshFromRuntime();
    });

    refreshFromRuntime();
}

acq::ScanRecipe ScanRecipePanel::buildRecipeFromUi() const {
    acq::ScanRecipe r;
    if (runtime_) {
        r.pair = runtime_->devices().activePair();
        const auto prof = runtime_->catalog().pairProfile(r.pair);
        r.focalSpot = prof.focalSpot;
        r.filterSlot = prof.filterSlot;
        r.collimatorHorizMm = prof.collimatorHorizMm;
        r.collimatorVertMm = prof.collimatorVertMm;
        r.rateHz = prof.defaultRateHz;
    }
    r.kind = static_cast<acq::ScanKind>(kindCombo_->currentData().toInt());
    r.name = kindCombo_->currentText().toStdString();
    r.tubeKv = kvSpin_->value();
    r.tubeMicroAmp = uaSpin_->value();
    r.frameCount = static_cast<std::uint32_t>(countSpin_->value());
    r.projectionCount = static_cast<std::uint32_t>(countSpin_->value());
    r.averageFrames = static_cast<std::uint32_t>(avgSpin_->value());
    r.scanSpanDeg = spanSpin_->value();
    r.discardFrames = static_cast<std::uint32_t>(discardSpin_->value());
    r.lineTrajectory.validSzStartMm = 10.0;
    r.lineTrajectory.validSzEndMm = 10.0 + countSpin_->value() * 0.5;
    r.lineTrajectory.szStartMm = 8.0;
    r.lineTrajectory.szEndMm = r.lineTrajectory.validSzEndMm + 2.0;
    r.lineTrajectory.dzStartMm = r.lineTrajectory.szStartMm;
    r.lineTrajectory.dzEndMm = r.lineTrajectory.szEndMm;
    r.lineTrajectory.triggerPitchMm = 0.5;
    return r;
}

void ScanRecipePanel::refreshFromRuntime() {
    if (!runtime_) return;
    const bool running = runtime_->acquisition().isRunningOrPaused();
    const auto activeSum = runtime_->acquisition().activeRunSummary();
    setTextIfChanged(
        stateBadge_,
        activeSum.has_value()
            ? QString::fromLatin1(acq::toString(activeSum->state))
            : QStringLiteral("空闲"));

    if (running) {
        lastPreflightPassed_ = false;
        preflightDirty_ = true;
        const QString progressText =
            activeSum.has_value()
                ? QStringLiteral("采集中 · 配方已冻结 · 进度 %1 / %2")
                      .arg(activeSum->counts.persistedSamples)
                      .arg(activeSum->counts.plannedSamples)
                : QStringLiteral("采集中 · 配方已冻结");
        setTextIfChanged(preflightLabel_, progressText);
    } else {
        const auto activePair = runtime_->devices().activePair();
        const auto sysState = runtime_->devices().systemState();
        const auto pairGen = runtime_->devices().pairGeneration();
        const QString key = QStringLiteral("%1|%2|%3|%4|%5|%6|%7|%8|%9|%10")
                                .arg(static_cast<int>(activePair))
                                .arg(static_cast<int>(sysState))
                                .arg(pairGen)
                                .arg(kindCombo_->currentIndex())
                                .arg(kvSpin_->value(), 0, 'f', 2)
                                .arg(uaSpin_->value(), 0, 'f', 2)
                                .arg(countSpin_->value())
                                .arg(avgSpin_->value())
                                .arg(spanSpin_->value(), 0, 'f', 2)
                                .arg(discardSpin_->value());
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        // Re-validate immediately when inputs/device state change, or at most once per 1.5s for background interlock drift
        if (preflightDirty_ || key != lastPreflightKey_ ||
            (nowMs - lastPreflightCheckMs_) >= 1500) {
            lastPreflightKey_ = key;
            lastPreflightCheckMs_ = nowMs;
            preflightDirty_ = false;
            const auto pre =
                runtime_->acquisition().validateRecipe(buildRecipeFromUi(), false);
            lastPreflightPassed_ = pre.passed;
            const double mb =
                static_cast<double>(pre.estimatedBytes) / (1024.0 * 1024.0);
            if (pre.passed) {
                setTextIfChanged(
                    preflightLabel_,
                    QStringLiteral("预检通过 · 预计采样 %1 · 数据量约 %2 MB")
                        .arg(pre.estimatedSamples)
                        .arg(mb, 0, 'f', 2));
            } else {
                QStringList reasons;
                for (const auto &s : pre.blockingReasons)
                    reasons << QString::fromStdString(s);
                setTextIfChanged(
                    preflightLabel_,
                    QStringLiteral("启动阻碍：%1")
                        .arg(reasons.join(QStringLiteral("；"))));
            }
        }
    }

    setEnabledIfChanged(startBtn_, !running && lastPreflightPassed_);
    setEnabledIfChanged(stopBtn_, running);
    setEnabledIfChanged(pauseBtn_, running && activeSum.has_value() &&
                                       activeSum->state == acq::RunState::Running);
    setEnabledIfChanged(resumeBtn_, running && activeSum.has_value() &&
                                        activeSum->state == acq::RunState::Paused);
}

// ===========================================================================
// AlarmPanel (Section 11: Acknowledge != Hardware Reset!)
// ===========================================================================

AlarmPanel::AlarmPanel(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 6, 10, 8);
    layout->setSpacing(6);

    auto *topRow = new QHBoxLayout;
    countLabel_ = new QLabel(QStringLiteral("当前活动告警：0"), this);
    countLabel_->setObjectName(QStringLiteral("PanelSubtitle"));
    auto *ackBtn = new QPushButton(QStringLiteral("确认已读"), this);
    ackBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *resetBtn = new QPushButton(QStringLiteral("硬件故障复位"), this);
    resetBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *clearHistBtn = new QPushButton(QStringLiteral("清理已解除历史"), this);
    clearHistBtn->setProperty("variant", QStringLiteral("secondary"));
    clearHistBtn->setToolTip(QStringLiteral("仅清理已解除的历史告警，绝不清除仍存在的设备故障（T23）"));

    topRow->addWidget(countLabel_);
    topRow->addStretch(1);
    topRow->addWidget(ackBtn);
    topRow->addWidget(resetBtn);
    topRow->addWidget(clearHistBtn);
    layout->addLayout(topRow);

    table_ = createStandardTable(
        {QStringLiteral("ID"), QStringLiteral("时间"), QStringLiteral("级别"),
         QStringLiteral("设备"), QStringLiteral("次数"), QStringLiteral("状态"),
         QStringLiteral("告警详情")},
        this);
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    table_->horizontalHeader()->setStretchLastSection(true);
    table_->setColumnWidth(0, 56);
    table_->setColumnWidth(1, 76);
    table_->setColumnWidth(2, 60);
    table_->setColumnWidth(3, 84);
    table_->setColumnWidth(4, 52);
    table_->setColumnWidth(5, 118);
    layout->addWidget(table_, 1);

    connect(ackBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const int row = table_->currentRow();
        if (row < 0) return;
        const auto id = table_->item(row, 0)->text().toULongLong();
        runtime_->alarms().acknowledgeAlarm(id, "Operator");
        refreshFromRuntime();
    });

    connect(resetBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto res = runtime_->devices().resetDeviceFaultsAndRecover();
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QStringLiteral("硬件故障已复位")
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(clearHistBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runtime_->alarms().clearInactiveHistory();
        refreshFromRuntime();
    });

    refreshFromRuntime();
}

void AlarmPanel::refreshFromRuntime() {
    if (!runtime_) return;
    const auto list = runtime_->alarms().alarms();
    const auto activeCnt = runtime_->alarms().activeAlarmCount();
    setTextIfChanged(
        countLabel_,
        QStringLiteral("当前活动告警：%1 · 历史总计：%2")
            .arg(activeCnt)
            .arg(list.size()));

    const int n = static_cast<int>(list.size());
    if (table_->rowCount() != n) {
        table_->setRowCount(n);
    }
    for (int i = 0; i < n; ++i) {
        const auto &a = list[list.size() - 1 - static_cast<std::size_t>(i)];
        const QString sev = a.severity == acq::AlarmSeverity::Critical
                                ? QStringLiteral("严重")
                                : a.severity == acq::AlarmSeverity::Error
                                      ? QStringLiteral("错误")
                                      : a.severity == acq::AlarmSeverity::Warning
                                            ? QStringLiteral("警告")
                                            : QStringLiteral("信息");
        const QString state =
            QStringLiteral("%1 · %2")
                .arg(a.active ? QStringLiteral("当前存在") : QStringLiteral("已解除"),
                     a.acknowledged ? QStringLiteral("已确认") : QStringLiteral("未确认"));
        setCellTextIfChanged(table_, i, 0, QString::number(a.alarmId));
        setCellTextIfChanged(table_, i, 1, formatEpochTime(a.lastSeen));
        setCellTextIfChanged(table_, i, 2, sev);
        setCellTextIfChanged(table_, i, 3, QString::fromStdString(a.deviceId));
        setCellTextIfChanged(table_, i, 4, QString::number(a.occurrences));
        setCellTextIfChanged(table_, i, 5, state);
        setCellTextIfChanged(table_, i, 6, QString::fromStdString(a.message));
    }
}

// ===========================================================================
// TaskQueuePanel (Live Run Execution & History — No Static DEMO Rows!)
// ===========================================================================

TaskQueuePanel::TaskQueuePanel(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 6, 10, 8);
    layout->setSpacing(6);

    summaryLabel_ = new QLabel(
        QStringLiteral("实时采集任务记录 · 显示活动 Run 与已落盘历史任务"), this);
    summaryLabel_->setObjectName(QStringLiteral("PanelSubtitle"));
    layout->addWidget(summaryLabel_);

    table_ = createStandardTable(
        {QStringLiteral("Run ID"), QStringLiteral("组合"),
         QStringLiteral("流程"), QStringLiteral("状态"),
         QStringLiteral("已保存 / 计划"), QStringLiteral("路径 / 终止原因")},
        this);
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    table_->horizontalHeader()->setStretchLastSection(true);
    table_->setColumnWidth(0, 170);
    table_->setColumnWidth(1, 96);
    table_->setColumnWidth(2, 126);
    table_->setColumnWidth(3, 86);
    table_->setColumnWidth(4, 96);
    layout->addWidget(table_, 1);

    refreshFromRuntime();
}

void TaskQueuePanel::refreshFromRuntime() {
    if (!runtime_) return;
    std::vector<acq::RunSummary> rows;
    if (const auto active = runtime_->acquisition().activeRunSummary()) {
        rows.push_back(*active);
    }
    const auto hist = runtime_->acquisition().runHistory();
    rows.reserve(rows.size() + hist.size());
    for (auto it = hist.rbegin(); it != hist.rend(); ++it) {
        rows.push_back(*it);
    }

    setTextIfChanged(
        summaryLabel_,
        rows.empty()
            ? QStringLiteral("暂无采集任务记录 · 可在右侧「DR / CT 采集配方」面板启动模拟或实机任务")
            : QStringLiteral("采集任务总数：%1 · 项目目录：%2")
                  .arg(rows.size())
                  .arg(QString::fromStdWString(
                      runtime_->acquisition().defaultProjectRoot().wstring())));

    const int n = static_cast<int>(rows.size());
    if (table_->rowCount() != n) {
        table_->setRowCount(n);
    }
    for (int i = 0; i < n; ++i) {
        const auto &r = rows[static_cast<std::size_t>(i)];
        setCellTextIfChanged(table_, i, 0, QString::fromStdString(r.runId));
        setCellTextIfChanged(table_, i, 1, QString::fromLatin1(acq::toString(r.pair)));
        setCellTextIfChanged(table_, i, 2, QString::fromLatin1(acq::toString(r.kind)));
        setCellTextIfChanged(table_, i, 3, QString::fromLatin1(acq::toString(r.state)));
        setCellTextIfChanged(
            table_, i, 4,
            QStringLiteral("%1 / %2")
                .arg(r.counts.persistedSamples)
                .arg(r.counts.plannedSamples));
        const QString tail =
            r.terminationReason.empty()
                ? QString::fromStdWString(r.runDirectory.wstring())
                : QStringLiteral("%1 · %2")
                      .arg(QString::fromStdString(r.terminationReason),
                           QString::fromStdWString(r.runDirectory.wstring()));
        setCellTextIfChanged(table_, i, 5, tail);
    }
}

} // namespace ct
