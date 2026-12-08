#include "ui/components/StatusPanels.h"
#include "ui/components/StatusPanelsInternal.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QLabel>
#include <QMetaObject>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>

namespace ct {

DetectorAuxPanel::DetectorAuxPanel(acq::AcquisitionRuntime *runtime,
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
        QStringLiteral("探测器与辅机"),
        QString(),
        &led_, &identityBadge_, body));

    auto *detCard = new QFrame(body);
    detCard->setObjectName(QStringLiteral("PanelCard"));
    auto *detForm = new QFormLayout(detCard);
    ui::bindStandardLayout(detForm, false);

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

    auto *auxCard = new QFrame(body);
    auxCard->setObjectName(QStringLiteral("PanelCard"));
    auto *auxForm = new QFormLayout(auxCard);
    ui::bindStandardLayout(auxForm, false);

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
    detail::panels::configureFlexibleCombo(filterCombo_);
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
    auto *detScroll = ui::wrapScrollableBody(body, this);
    detScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    outer->addWidget(detScroll);

    connect(colApplyBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const double h = colHorizSpin_->value();
        const double v = colVertSpin_->value();
        runAsyncOp(
            QStringLiteral("正在调节 COL600 钨门开口…"),
            [rt = runtime_, h, v]() { return rt->devices().setCollimatorAperture(h, v); },
            QStringLiteral("COL600 钨门开口已到位"));
    });

    connect(filterApplyBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const int slot = filterCombo_->currentData().toInt();
        runAsyncOp(
            QStringLiteral("正在切换 FILTER300 滤波档位…"),
            [rt = runtime_, slot]() { return rt->devices().selectS300FilterSlot(slot); },
            QStringLiteral("FILTER300 滤波档位切换完成"));
    });

    refreshFromRuntime();
}

DetectorAuxPanel::~DetectorAuxPanel() {
    alive_->store(false, std::memory_order_release);
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
}

void DetectorAuxPanel::runAsyncOp(const QString &busyMessage,
                                  std::function<acq::CommandResult()> work,
                                  const QString &successMessage) {
    if (!runtime_) return;
    if (opInFlight_.exchange(true, std::memory_order_acq_rel)) {
        if (onStatusFeedback) {
            onStatusFeedback(QStringLiteral("当前已有辅机指令正在执行，请稍候…"), true);
        }
        return;
    }
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    if (onStatusFeedback && !busyMessage.isEmpty()) {
        onStatusFeedback(busyMessage, false);
    }
    refreshFromRuntime();

    auto alive = alive_;
    opWorker_ = std::thread([this, alive, work = std::move(work), successMessage]() {
        const auto res = work();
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

void DetectorAuxPanel::refreshFromRuntime() {
    if (!runtime_) return;
    const auto activePair = runtime_->devices().activePair();
    const bool idle = (runtime_->devices().systemState() == acq::SystemState::Idle) &&
                      !opInFlight_.load(std::memory_order_acquire);
    auto *det = runtime_->devices().activeDetector();
    if (!det) return;
    const auto ds = det->snapshot();

    ui::setTextIfChanged(
        identityBadge_,
        ds.identity.simulated ? QStringLiteral("模拟") : QStringLiteral("实机"));
    ui::setTextIfChanged(
        detNameLabel_,
        QStringLiteral("%1 (%2)")
            .arg(QString::fromStdString(ds.identity.logicalId),
                 QString::fromStdString(ds.identity.serialNumber)));
    ui::setTextIfChanged(
        detModeLabel_,
        QStringLiteral("模式 %1 · %2 Hz · %3")
            .arg(ds.activeConfig.modeId)
            .arg(ds.activeConfig.rateHz, 0, 'f', 1)
            .arg(detail::panels::friendlyQuality(ds.quality)));
    ui::setTextIfChanged(
        detCountsLabel_,
        QStringLiteral("收 %1 / 丢 %2 / 队 %3")
            .arg(ds.receivedCount)
            .arg(ds.droppedCount)
            .arg(ds.queuedItems));
    ui::setTextIfChanged(
        detCalLabel_,
        ds.internalCalibrationAvailable
            ? QStringLiteral("可用 · 已绑定")
            : QStringLiteral("不可用"));

    auto *col = runtime_->devices().collimator();
    const auto cs = col ? col->snapshot() : acq::CollimatorSnapshot{};
    ui::setTextIfChanged(
        colActualLabel_,
        cs.quality == acq::DataQuality::Fresh
            ? QStringLiteral("H %1 × V %2 mm (%3)")
                  .arg(cs.actualHorizontalMm, 0, 'f', 1)
                  .arg(cs.actualVerticalMm, 0, 'f', 1)
                  .arg(cs.inPosition ? QStringLiteral("到位") : QStringLiteral("未到位"))
            : QStringLiteral("未知"));

    auto *flt = runtime_->devices().filterChanger();
    const auto fs = flt ? flt->snapshot() : acq::FilterSnapshot{};
    ui::setTextIfChanged(
        filterActualLabel_,
        fs.quality == acq::DataQuality::Fresh
            ? QStringLiteral("档位 %1 (%2)")
                  .arg(fs.actualSlot)
                  .arg(fs.inPosition ? QStringLiteral("到位") : QStringLiteral("忙/异常"))
            : QStringLiteral("未知"));

    const bool isS600 = (acq::pairSource(activePair) == acq::SourceId::S600);
    const bool canControl = (runtime_->devices().currentRole() != acq::UserRole::Operator);
    ui::setEnabledIfChanged(colHorizSpin_, canControl && isS600 && idle);
    ui::setEnabledIfChanged(colVertSpin_, canControl && isS600 && idle);
    ui::setEnabledIfChanged(colApplyBtn_, canControl && isS600 && idle);
    ui::setToolTipIfChanged(
        colApplyBtn_,
        !canControl ? QStringLiteral("操作员无权调节准直器（需要工程师或管理员）")
                    : (isS600 ? QStringLiteral("调节 600kV 射束准直钨门开口")
                              : QStringLiteral("当前为 S300 组合，COL600 仅适用于 S600")));

    ui::setEnabledIfChanged(filterCombo_, canControl && !isS600 && idle);
    ui::setEnabledIfChanged(filterApplyBtn_, canControl && !isS600 && idle);
    ui::setToolTipIfChanged(
        filterApplyBtn_,
        !canControl ? QStringLiteral("操作员无权切换滤波片（需要工程师或管理员）")
                    : (!isS600 ? QStringLiteral("切换 300kV 离散滤波片档位")
                               : QStringLiteral("当前为 S600 组合，FILTER300 仅适用于 S300")));
}

} // namespace ct
