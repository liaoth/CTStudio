#include "ui/components/StatusPanels.h"
#include "ui/components/StatusPanelsInternal.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMetaObject>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QVBoxLayout>

namespace ct {

SourceControlPanel::SourceControlPanel(acq::AcquisitionRuntime *runtime,
                                       QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);

    auto *body = new QWidget;
    body->setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(body);
    ui::bindStandardLayout(layout);

    layout->addWidget(ui::buildPanelHeader(
        QStringLiteral("射线源控制"),
        QString(),
        &led_, &identityBadge_, body));

    auto *pairCard = new QFrame(body);
    pairCard->setObjectName(QStringLiteral("PanelCard"));
    auto *pairLayout = new QVBoxLayout(pairCard);
    ui::bindStandardLayout(pairLayout, false);

    activePairLabel_ = new QLabel(pairCard);
    activePairLabel_->setObjectName(QStringLiteral("PanelValue"));
    interlockLabel_ = new QLabel(pairCard);
    interlockLabel_->setObjectName(QStringLiteral("PanelSubtitle"));

    auto *switchRow = new QHBoxLayout;
    pairCombo_ = new QComboBox(pairCard);
    pairCombo_->setObjectName(QStringLiteral("PairSelectCombo"));
    detail::panels::configureFlexibleCombo(pairCombo_);
    pairCombo_->addItem(QStringLiteral("300kV 面阵 (4343HE)"),
                        static_cast<int>(acq::PairId::P300_AREA));
    pairCombo_->addItem(QStringLiteral("300kV 线阵"),
                        static_cast<int>(acq::PairId::P300_LINE));
    pairCombo_->addItem(QStringLiteral("600kV 面阵 (4343HE)"),
                        static_cast<int>(acq::PairId::P600_AREA));
    pairCombo_->addItem(QStringLiteral("600kV 线阵"),
                        static_cast<int>(acq::PairId::P600_LINE));
    switchBtn_ = new QPushButton(QStringLiteral("切换组合"), pairCard);
    switchBtn_->setProperty("variant", QStringLiteral("secondary"));
    switchRow->addWidget(pairCombo_, 1);
    switchRow->addWidget(switchBtn_);

    pairLayout->addWidget(activePairLabel_);
    pairLayout->addWidget(interlockLabel_);
    pairLayout->addLayout(switchRow);
    layout->addWidget(pairCard);

    auto *srcCard = new QFrame(body);
    srcCard->setObjectName(QStringLiteral("PanelCard"));
    auto *form = new QFormLayout(srcCard);
    ui::bindStandardLayout(form, false);

    viewSourceCombo_ = new QComboBox(srcCard);
    detail::panels::configureFlexibleCombo(viewSourceCombo_);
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
    detail::panels::configureFlexibleCombo(focusCombo_);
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

    qualityLabel_ = new QLabel(QStringLiteral("在线"), srcCard);
    qualityLabel_->setObjectName(QStringLiteral("PanelValue"));
    form->addRow(QStringLiteral("通信状态"), qualityLabel_);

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
    ui::styleStopButton(xrayOffBtn_);
    FaultResetBtn_ = new QPushButton(QStringLiteral("故障复位"), srcCard);
    FaultResetBtn_->setProperty("variant", QStringLiteral("secondary"));
    btnRow2->addWidget(xrayOffBtn_);
    btnRow2->addWidget(FaultResetBtn_);
    form->addRow(btnRow2);

    layout->addWidget(srcCard);
    layout->addStretch(1);
    auto *srcScroll = ui::wrapScrollableBody(body, this);
    srcScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    outer->addWidget(srcScroll);

    connect(switchBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto target = static_cast<acq::PairId>(pairCombo_->currentData().toInt());
        if (onRequestPairSwitch) {
            onRequestPairSwitch(target);
            refreshFromRuntime();
        } else {
            runAsyncOp(
                QStringLiteral("正在安全停止设备并切换组合至 %1…")
                    .arg(QString::fromLatin1(acq::toString(target))),
                [rt = runtime_, target]() {
                    return rt->devices().requestSwitchPair(target, false);
                },
                QStringLiteral("已切换活动组合至 %1")
                    .arg(QString::fromLatin1(acq::toString(target))));
        }
    });

    connect(viewSourceCombo_, &QComboBox::currentIndexChanged, this,
            [this](int) { refreshFromRuntime(); });

    connect(applyParamBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto sid = static_cast<acq::SourceId>(viewSourceCombo_->currentData().toInt());
        const double kv = kvSpin_->value();
        const double ua = uaSpin_->value();
        const auto spot = static_cast<acq::FocalSpot>(focusCombo_->currentData().toInt());
        runAsyncOp(
            QStringLiteral("正在下发并校验射线源参数…"),
            [rt = runtime_, sid, kv, ua, spot]() {
                auto res = rt->devices().setSourceParameters(sid, kv, ua);
                if (res.ok() && sid == acq::SourceId::S600) {
                    res = rt->devices().selectS600Focus(spot);
                }
                return res;
            },
            QStringLiteral("源参数已下发并校验"));
    });

    connect(warmupBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto sid = static_cast<acq::SourceId>(viewSourceCombo_->currentData().toInt());
        runAsyncOp(
            QStringLiteral("正在执行射线源 StartUp 预热准备（可随时点击“立即关束”或按 F12 中止）…"),
            [rt = runtime_, sid]() {
                return rt->devices().runSourceMaintenance(
                    sid, acq::SourceMaintenanceKind::StartUp);
            },
            QStringLiteral("射线源 StartUp 预热准备完成"),
            true);
    });

    connect(xrayOffBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        (void)runtime_->acquisition().requestStopOrAbort("SourceControlPanel manual X-Ray OFF");
        if (emergencyInFlight_.exchange(true)) return;
        if (emergencyWorker_.joinable()) {
            emergencyWorker_.join();
        }
        auto alive = alive_;
        acq::AcquisitionRuntime *rt = runtime_;
        emergencyWorker_ = std::thread([this, alive, rt]() {
            const auto res = rt->devices().manualXRayOffAll();
            emergencyInFlight_.store(false, std::memory_order_release);
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [this, alive, res]() {
                        if (!alive->load(std::memory_order_acquire)) return;
                        if (onStatusFeedback) {
                            onStatusFeedback(
                                res.ok() ? QStringLiteral("双射线源已确认安全关束")
                                         : QString::fromStdString(res.error.message),
                                !res.ok());
                        }
                        refreshFromRuntime();
                    },
                    Qt::QueuedConnection);
            }
        });
    });

    connect(FaultResetBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runAsyncOp(
            QStringLiteral("正在执行硬件故障复位与安全复核…"),
            [rt = runtime_]() { return rt->devices().resetDeviceFaultsAndRecover(); },
            QStringLiteral("硬件故障已复位并通过安全复核"));
    });

    refreshFromRuntime();
}

SourceControlPanel::~SourceControlPanel() {
    alive_->store(false, std::memory_order_release);
    if (maintInFlight_.load(std::memory_order_acquire) && runtime_) {
        (void)runtime_->devices().manualXRayOffAll();
    }
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    if (emergencyWorker_.joinable()) {
        emergencyWorker_.join();
    }
}

void SourceControlPanel::runAsyncOp(const QString &busyMessage,
                                    std::function<acq::CommandResult()> work,
                                    const QString &successMessage,
                                    bool isMaintenance) {
    if (!runtime_) return;
    if (opInFlight_.exchange(true, std::memory_order_acq_rel)) {
        if (onStatusFeedback) {
            onStatusFeedback(QStringLiteral("当前已有射线源操作正在执行，请稍候…"), true);
        }
        return;
    }
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    if (isMaintenance) maintInFlight_.store(true, std::memory_order_release);
    if (onStatusFeedback && !busyMessage.isEmpty()) {
        onStatusFeedback(busyMessage, false);
    }
    refreshFromRuntime();

    auto alive = alive_;
    opWorker_ = std::thread([this, alive, work = std::move(work), successMessage, isMaintenance]() {
        const auto res = work();
        if (isMaintenance) maintInFlight_.store(false, std::memory_order_release);
        opInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res, successMessage]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (onStatusFeedback) {
                        onStatusFeedback(
                            res.ok() ? successMessage : QString::fromStdString(res.error.message),
                            !res.ok());
                    }
                    refreshFromRuntime();
                },
                Qt::QueuedConnection);
        }
    });
}

void SourceControlPanel::refreshFromRuntime() {
    if (!runtime_) return;
    const auto activePair = runtime_->devices().activePair();
    const auto sysState = runtime_->devices().systemState();
    const auto gate = runtime_->devices().evaluateRuntimeSafetyGate();

    ui::setTextIfChanged(
        activePairLabel_,
        QStringLiteral("当前组合：%1 · %2")
            .arg(detail::panels::friendlyPairName(activePair),
                 detail::panels::friendlySystemState(sysState)));
    ui::setTextIfChanged(
        interlockLabel_,
        gate.ok() ? QStringLiteral("安全联锁正常（门禁 / 急停 / 冷却）")
                  : QStringLiteral("联锁阻断：%1").arg(QString::fromStdString(gate.message)));
    if (!pairCombo_->hasFocus()) {
        const int idx = pairCombo_->findData(static_cast<int>(activePair));
        if (idx >= 0 && pairCombo_->currentIndex() != idx) {
            QSignalBlocker blocker(pairCombo_);
            pairCombo_->setCurrentIndex(idx);
        }
    }

    const auto sid = static_cast<acq::SourceId>(viewSourceCombo_->currentData().toInt());
    auto *src = runtime_->devices().source(sid);
    if (!src) return;
    const auto snap = src->snapshot();

    ui::setTextIfChanged(
        identityBadge_,
        snap.identity.simulated ? QStringLiteral("模拟") : QStringLiteral("实机"));
    ui::setToolTipIfChanged(
        identityBadge_,
        QStringLiteral("射线源 %1 · 序列号 %2")
            .arg(QString::fromStdString(snap.identity.logicalId),
                 QString::fromStdString(snap.identity.serialNumber)));

    QString ledState = QStringLiteral("ready");
    if (sysState == acq::SystemState::FaultLocked || !gate.ok() || snap.isLockingXray) {
        ledState = QStringLiteral("fault");
    } else if (snap.xrayActualOn.value_or(false) || snap.identity.simulated) {
        ledState = QStringLiteral("demo");
    }
    if (led_->property("status").toString() != ledState) {
        led_->setProperty("status", ledState);
        ui::repolishWidget(led_);
    }

    ui::setTextIfChanged(
        actualKvUaLabel_,
        QStringLiteral("%1 kV / %2 µA · %3")
            .arg(snap.actualKv, 0, 'f', 1)
            .arg(snap.actualMicroAmp, 0, 'f', 1)
            .arg(detail::panels::friendlyFocus(snap.actualFocus)));

    const QString onStr = !snap.xrayActualOn.has_value()
                              ? QStringLiteral("状态未知")
                              : (*snap.xrayActualOn ? QStringLiteral("出束中")
                                                     : QStringLiteral("已关束"));
    ui::setTextIfChanged(
        xrayStateLabel_,
        QStringLiteral("%1 · %2")
            .arg(onStr, snap.xrayReady ? QStringLiteral("允许出束")
                                       : QStringLiteral("未就绪")));
    ui::setTextIfChanged(qualityLabel_, detail::panels::friendlyQuality(snap.quality));
    ui::setTextIfChanged(
        flashoverLabel_,
        QStringLiteral("%1 次 · %2")
            .arg(snap.flashoverCount)
            .arg(snap.isLockingXray ? QStringLiteral("锁定出束")
                                    : QStringLiteral("正常")));

    const bool isActiveSrc = (acq::pairSource(activePair) == sid);
    const bool idle = (sysState == acq::SystemState::Idle);
    const bool canControl = (runtime_->devices().currentRole() != acq::UserRole::Operator);
    const bool opBusy = opInFlight_.load(std::memory_order_acquire);
    ui::setEnabledIfChanged(focusCombo_, canControl && sid == acq::SourceId::S600 && isActiveSrc && idle && !opBusy);
    ui::setToolTipIfChanged(
        focusCombo_,
        !canControl ? QStringLiteral("当前账号为操作员，禁止修改射线源参数")
                    : (sid == acq::SourceId::S600
                           ? QStringLiteral("选择 S600 大小焦点（仅空闲且已关束时可改）")
                           : QStringLiteral("S300 微焦点源无大小焦点档位切换")));
    ui::setEnabledIfChanged(applyParamBtn_, canControl && isActiveSrc && idle && !opBusy);
    ui::setEnabledIfChanged(warmupBtn_, canControl && isActiveSrc && idle && !opBusy);
    ui::setEnabledIfChanged(FaultResetBtn_, !opBusy);
    ui::setEnabledIfChanged(switchBtn_, canControl && !opBusy && sysState != acq::SystemState::Switching);
    ui::setEnabledIfChanged(xrayOffBtn_, true);
}

} // namespace ct
