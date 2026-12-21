#include "ui/components/StatusPanels.h"
#include "ui/components/StatusPanelsInternal.h"
#include "ui/components/PlcStatusStrip.h"

#include <QAction>
#include <QButtonGroup>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QGridLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMetaObject>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QToolButton>
#include <QVBoxLayout>
#include <cmath>
#include <algorithm>

namespace ct {
namespace {
int rowOf(acq::AxisId axis) {
    for (std::size_t i = 0; i < acq::kManualAxes.size(); ++i)
        if (acq::kManualAxes[i] == axis) return static_cast<int>(i);
    return 0;
}
QString unknownText() { return QCoreApplication::translate("CtStudio", "未知"); }
}

MotionControlPanel::MotionControlPanel(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(8, 6, 8, 6);
    outer->setSpacing(4);
    const bool real = runtime_ && !runtime_->devices().motion()->snapshot().identity.simulated;
    axisSpeeds_.fill(real ? 0.5 : 20.0);
    axisDeltas_.fill(QStringLiteral("1"));

    // Top row: PLC identity badge + Details/Home overflow menu (NO connect/disconnect button here!)
    auto *headerRow = new QHBoxLayout;
    headerRow->setContentsMargins(0, 0, 0, 0);
    headerRow->setSpacing(6);
    identityBadge_ = new QLabel(this);
    identityBadge_->setObjectName(QStringLiteral("PanelBadge"));
    headerRow->addWidget(identityBadge_);
    headerRow->addStretch(1);
    auto *more = new QToolButton(this);
    more->setObjectName(QStringLiteral("MotionMoreButton"));
    more->setText(QCoreApplication::translate("CtStudio", "更多"));
    more->setPopupMode(QToolButton::InstantPopup);
    auto *menu = new QMenu(more);
    more->setMenu(menu);
    homeAction_ = menu->addAction(QCoreApplication::translate("CtStudio", "Home"));
    auto *showDetails = menu->addAction(QCoreApplication::translate("CtStudio", "轴与连接详情"));
    showDetails->setCheckable(true);
    headerRow->addWidget(more);
    outer->addLayout(headerRow);

    // PLC safety capsules: Door · E-Stop · Interlock
    plcStatus_ = new PlcStatusStrip(true, this);
    outer->addWidget(plcStatus_);

    // Exposed quick actions: CT Init · SZ/DZ Sync · Fault Reset (moved out of "More" menu)
    auto *quickRow = new QHBoxLayout;
    quickRow->setContentsMargins(0, 0, 0, 0);
    quickRow->setSpacing(4);
    ctInitBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "CT 初始化"), this);
    ctInitBtn_->setObjectName(QStringLiteral("MotionCtInitButton"));
    ctInitBtn_->setProperty("variant", QStringLiteral("primary"));
    ctInitBtn_->setToolTip(QCoreApplication::translate("CtStudio", "四轴并发定位至 CT 初始位（DZ=-863.31, SZ=-862.01, TX=-201.53, DX=-341.04，速度 10 mm/s）"));
    couplingBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "SZ/DZ 同步"), this);
    couplingBtn_->setObjectName(QStringLiteral("MotionSzDzSyncButton"));
    couplingBtn_->setProperty("variant", QStringLiteral("secondary"));
    resetFaultBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "故障复位"), this);
    resetFaultBtn_->setObjectName(QStringLiteral("MotionResetFaultButton"));
    resetFaultBtn_->setProperty("variant", QStringLiteral("secondary"));
    quickRow->addWidget(ctInitBtn_, 1);
    quickRow->addWidget(couplingBtn_, 1);
    quickRow->addWidget(resetFaultBtn_);
    outer->addLayout(quickRow);

    // Axes table: 轴 | 位置 | 单字彩色状态 | 单字彩色限位 (only table scrolls vertically — no nested double scrollbars)
    axesTable_ = ui::createStandardTable({
        QCoreApplication::translate("CtStudio", "轴"),
        QCoreApplication::translate("CtStudio", "位置"),
        QCoreApplication::translate("CtStudio", "状态"),
        QCoreApplication::translate("CtStudio", "限位")
    }, this);
    axesTable_->setObjectName(QStringLiteral("MotionAxesTable"));
    axesTable_->setRowCount(real ? 10 : 7);
    axesTable_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    axesTable_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    axesTable_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    for (int row = 0; row < axesTable_->rowCount(); ++row) {
        axesTable_->setItem(row, 0, detail::panels::roItem(
            QString::fromLatin1(acq::toString(acq::kManualAxes[static_cast<std::size_t>(row)]))));
        for (int col = 1; col < 4; ++col) {
            axesTable_->setItem(row, col, detail::panels::roItem(QStringLiteral("—")));
        }
    }
    axesTable_->horizontalHeader()->setMinimumSectionSize(32);
    axesTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    axesTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    axesTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    axesTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    auto tableMetrics = [this] {
        const auto m = theme::metrics();
        axesTable_->setMinimumHeight(m.tableRowHeight * 2);
    };
    tableMetrics();
    connect(&theme::Events::instance(), &theme::Events::changed, this, tableMetrics);
    outer->addWidget(axesTable_, 1);

    // Selected axis + Mode segmented bar
    auto *modeHeader = new QHBoxLayout;
    modeHeader->setContentsMargins(0, 0, 0, 0);
    modeHeader->setSpacing(6);
    selectedAxisLabel_ = new QLabel(this);
    selectedAxisLabel_->setObjectName(QStringLiteral("PanelTitle"));
    selectedAxisLabel_->setMinimumWidth(34);
    modeHeader->addWidget(selectedAxisLabel_);
    auto *group = new QButtonGroup(this);
    group->setExclusive(true);
    const QString modeTexts[] = {
        QCoreApplication::translate("CtStudio", "绝对"),
        QCoreApplication::translate("CtStudio", "相对"),
        QCoreApplication::translate("CtStudio", "点动")
    };
    const char *modeNames[] = {"MotionModeAbsolute", "MotionModeRelative", "MotionModeJog"};
    for (int i = 0; i < 3; ++i) {
        auto *button = new QToolButton(this);
        modeButtons_[static_cast<std::size_t>(i)] = button;
        button->setText(modeTexts[i]);
        button->setObjectName(QString::fromLatin1(modeNames[i]));
        button->setProperty("motionModeSelector", true);
        button->setCheckable(true);
        button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        group->addButton(button, i);
        modeHeader->addWidget(button, 1);
        connect(button, &QToolButton::clicked, this, [this, i] { setMotionMode(i); });
    }
    modeButtons_[0]->setChecked(true);
    outer->addLayout(modeHeader);

    // Side-by-side Target & Speed inputs (unit integrated inline in label to avoid orphan suffix)
    auto *inputGrid = new QGridLayout;
    inputGrid->setContentsMargins(0, 0, 0, 0);
    inputGrid->setHorizontalSpacing(8);
    inputGrid->setVerticalSpacing(2);

    inputLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "目标 (mm)"), this);
    inputLabel_->setObjectName(QStringLiteral("PanelField"));

    auto *speedLbl = new QLabel(QCoreApplication::translate("CtStudio", "速度"), this);
    speedLbl->setObjectName(QStringLiteral("PanelField"));

    valueEdit_ = new QLineEdit(this);
    valueEdit_->setObjectName(QStringLiteral("MotionTargetInput"));
    valueEdit_->setInputMethodHints(Qt::ImhFormattedNumbersOnly);
    valueEdit_->setMinimumWidth(0);

    speedSpin_ = new QDoubleSpinBox(this);
    speedSpin_->setObjectName(QStringLiteral("MotionSpeedSpin"));
    speedSpin_->setRange(0.01, 25.0);
    speedSpin_->setDecimals(2);
    speedSpin_->setSingleStep(0.1);
    speedSpin_->setValue(axisSpeeds_[0]);
    speedSpin_->setMinimumWidth(0);

    inputGrid->addWidget(inputLabel_, 0, 0);
    inputGrid->addWidget(speedLbl, 0, 1);
    inputGrid->addWidget(valueEdit_, 1, 0);
    inputGrid->addWidget(speedSpin_, 1, 1);
    inputGrid->setColumnStretch(0, 1);
    inputGrid->setColumnStretch(1, 1);
    outer->addLayout(inputGrid);

    // Execution button row (Abs/Rel) vs Jog button row
    valueRow_ = new QWidget(this);
    valueRow_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    auto *valueLayout = new QHBoxLayout(valueRow_);
    valueLayout->setContentsMargins(0, 0, 0, 0);
    moveBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "定位"), valueRow_);
    moveBtn_->setObjectName(QStringLiteral("MotionExecuteButton"));
    moveBtn_->setProperty("variant", QStringLiteral("primary"));
    valueLayout->addWidget(moveBtn_, 1);
    outer->addWidget(valueRow_);

    jogRow_ = new QWidget(this);
    jogRow_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    auto *jogLayout = new QHBoxLayout(jogRow_);
    jogLayout->setContentsMargins(0, 0, 0, 0);
    jogLayout->setSpacing(6);
    jogNegBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "负向 −"), jogRow_);
    jogNegBtn_->setObjectName(QStringLiteral("MotionJogNegative"));
    jogPosBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "正向 +"), jogRow_);
    jogPosBtn_->setObjectName(QStringLiteral("MotionJogPositive"));
    for (auto *button : {jogNegBtn_, jogPosBtn_}) {
        button->setProperty("variant", QStringLiteral("secondary"));
        button->setAutoRepeat(false);
        button->installEventFilter(this);
        jogLayout->addWidget(button, 1);
    }
    outer->addWidget(jogRow_);

    motionDetail_ = new QLabel(this);
    motionDetail_->setObjectName(QStringLiteral("PanelSubtitle"));
    motionDetail_->setWordWrap(true);
    motionDetail_->setTextFormat(Qt::PlainText);
    motionDetail_->setVisible(false);
    outer->addWidget(motionDetail_);

    detailsLabel_ = new QLabel(this);
    detailsLabel_->setObjectName(QStringLiteral("MotionAxisDetails"));
    detailsLabel_->setTextFormat(Qt::PlainText);
    detailsLabel_->setWordWrap(true);
    detailsLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    detailsLabel_->setVisible(false);
    outer->addWidget(detailsLabel_);

    // Pinned stop footer
    auto *footer = new QHBoxLayout;
    footer->setContentsMargins(0, 0, 0, 0);
    footer->setSpacing(6);
    axisStopBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "停止"), this);
    axisStopBtn_->setObjectName(QStringLiteral("MotionStopSelected"));
    stopBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "全部停止"), this);
    stopBtn_->setObjectName(QStringLiteral("MotionStopAll"));
    ui::styleStopButton(axisStopBtn_);
    ui::styleStopButton(stopBtn_);
    footer->addWidget(axisStopBtn_, 1);
    footer->addWidget(stopBtn_, 1);
    outer->addLayout(footer);

    connect(axesTable_, &QTableWidget::currentCellChanged, this, [this](int row, int, int, int) { selectMotionAxis(row); });
    connect(speedSpin_, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this](double value) {
        if (!loadingInputs_) axisSpeeds_[static_cast<std::size_t>(rowOf(selectedAxis_))] = value;
    });
    connect(valueEdit_, &QLineEdit::textEdited, this, [this] {
        lastOperationError_.clear();
        saveMotionInputs();
        refreshFromRuntime();
    });
    connect(showDetails, &QAction::toggled, detailsLabel_, &QLabel::setVisible);

    connect(ctInitBtn_, &QPushButton::clicked, this, [this] {
        if (!runtime_) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "正在并发初始化 CT 四轴（DZ/SZ/TX/DX @ 10 mm/s）..."),
            [rt = runtime_] { return rt->devices().initializeCtPosition(); },
            QCoreApplication::translate("CtStudio", "CT 四轴初始化定位完成"));
    });
    connect(couplingBtn_, &QPushButton::clicked, this, [this] {
        if (!runtime_) return;
        const auto state=runtime_->devices().motion()->snapshot();
        if(state.connectionEpoch!=connectionEpoch_ ||
           state.szDzCouplingOwned!=couplingBtn_->property("owned").toBool() ||
           state.szDzConfirmationRequired!=couplingBtn_->property("confirmExisting").toBool()) {
            refreshFromRuntime();
            return;
        }
        if(state.szDzConfirmationRequired) {
            const auto choice=QMessageBox::question(this,
                QCoreApplication::translate("CtStudio","Confirm SZ/DZ"),
                QCoreApplication::translate("CtStudio","The PLC reports SZ/DZ engaged. Have all other controllers released control? This only authorizes local control and does not write GearStart."),
                QMessageBox::Yes|QMessageBox::No,QMessageBox::No);
            if(choice!=QMessageBox::Yes || !state.connectionEpoch)return;
            runAsyncOp({},[rt=runtime_,epoch=state.connectionEpoch]{
                return rt->devices().setManualSzDzCoupling(true,epoch);
            },QCoreApplication::translate("CtStudio","Existing SZ/DZ coupling confirmed"));
            return;
        }
        const bool enabled = !state.szDzCouplingOwned;
        runAsyncOp(
            enabled ? QCoreApplication::translate("CtStudio", "正在建立 SZ/DZ 1:1 同步...")
                    : QCoreApplication::translate("CtStudio", "正在解除 SZ/DZ 同步..."),
            [rt = runtime_, enabled] { return rt->devices().setManualSzDzCoupling(enabled); },
            enabled ? QCoreApplication::translate("CtStudio", "SZ/DZ 同步已建立")
                    : QCoreApplication::translate("CtStudio", "SZ/DZ 同步已解除"));
    });
    connect(resetFaultBtn_, &QPushButton::clicked, this, [this] {
        if (!runtime_) return;
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "正在执行运动公共故障复位..."),
            [rt = runtime_] { return rt->devices().resetMotionFaults(); },
            QCoreApplication::translate("CtStudio", "运动故障复位完成"));
    });
    connect(moveBtn_, &QPushButton::clicked, this, [this] {
        if (!runtime_) return;
        double value = 0;
        if (!motionInput(value)) return;
        const auto axis = selectedAxis_;
        const double speed = speedSpin_->value();
        const int mode = motionMode_;
        runAsyncOp({}, [rt = runtime_, axis, value, speed, mode] {
            if (mode == 1) return rt->devices().moveAxisRelative(axis, value, speed);
            return axis == acq::AxisId::TR ? rt->devices().moveTrModulo(value, speed)
                                           : rt->devices().moveAxisAbsolute(axis, value, speed);
        }, {});
    });
    auto startJog = [this](int direction) {
        if (!runtime_ || activeJogAxis_ || opInFlight_.load() || stopInFlight_.load()) return;
        const auto axis = selectedAxis_;
        const double speed = speedSpin_->value();
        activeJogAxis_ = axis;
        jogIntent_ = std::make_shared<std::atomic<bool>>(true);
        auto intent = jogIntent_;
        runAsyncOp({}, [rt = runtime_, axis, direction, speed, intent] {
            return rt->devices().jogAxisStart(axis, direction, speed, [intent] { return !intent->load(); });
        }, {});
    };
    connect(jogNegBtn_, &QPushButton::pressed, this, [startJog] { startJog(-1); });
    connect(jogPosBtn_, &QPushButton::pressed, this, [startJog] { startJog(1); });
    for (auto *button : {jogNegBtn_, jogPosBtn_})
        connect(button, &QPushButton::released, this, [this] { stopActiveJog(); refreshFromRuntime(); });
    connect(axisStopBtn_, &QPushButton::clicked, this, [this] {
        if (!activeJogAxis_) activeJogAxis_ = selectedAxis_;
        stopActiveJog();
    });
    connect(stopBtn_, &QPushButton::clicked, this, [this] {
        if (!runtime_ || stopInFlight_.exchange(true)) return;
        releaseLocalControls();
        if (stopWorker_.joinable()) stopWorker_.join();
        auto alive = alive_;
        auto *rt = runtime_;
        stopWorker_ = std::thread([this, alive, rt] {
            if (rt->acquisition().isRunningOrPaused())
                rt->acquisition().requestStopOrAbort("Motion panel stop all");
            const auto result = rt->devices().stopAllMotion();
            stopInFlight_.store(false);
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(app, [this, alive, result] {
                    if (!alive->load()) return;
                    if (onStatusFeedback) onStatusFeedback(QString::fromStdString(result.error.message), !result.ok());
                    refreshFromRuntime();
                }, Qt::QueuedConnection);
            }
        });
    });
    connect(homeAction_, &QAction::triggered, this, [this] {
        if (runtime_) {
            const auto axis = selectedAxis_;
            runAsyncOp({}, [rt = runtime_, axis] { return rt->devices().homeAxis(axis); }, {});
        }
    });
    installEventFilter(this);
    axesTable_->selectRow(0);
    loadMotionInputs();
    refreshFromRuntime();
}

void MotionControlPanel::saveMotionInputs() {
    if (loadingInputs_) return;
    const auto row = static_cast<std::size_t>(rowOf(selectedAxis_));
    axisSpeeds_[row] = speedSpin_->value();
    if (motionMode_ == 0) axisTargets_[row] = valueEdit_->text();
    else if (motionMode_ == 1) axisDeltas_[row] = valueEdit_->text();
}

void MotionControlPanel::loadMotionInputs() {
    loadingInputs_ = true;
    const auto row = static_cast<std::size_t>(rowOf(selectedAxis_));
    if (runtime_) {
        const auto cfg = runtime_->devices().motion()->axisConfig(selectedAxis_);
        const double cap = (selectedAxis_ == acq::AxisId::TG) ? 20.0 : (selectedAxis_ == acq::AxisId::TR ? 40.0 : 25.0);
        speedSpin_->setMaximum(std::min(cfg.maxVelocity, cap));
    }
    speedSpin_->setValue(axisSpeeds_[row]);
    const bool angular = acq::isAngularAxis(selectedAxis_);
    speedSpin_->setSuffix(angular ? QStringLiteral(" °/s") : QStringLiteral(" mm/s"));
    const QString unitStr = angular ? QStringLiteral("°") : QStringLiteral("mm");
    valueEdit_->setText(motionMode_ == 1 ? axisDeltas_[row] : axisTargets_[row]);
    inputLabel_->setText(motionMode_ == 1
                             ? QCoreApplication::translate("CtStudio", "距离 (%1)").arg(unitStr)
                             : QCoreApplication::translate("CtStudio", "目标 (%1)").arg(unitStr));
    valueRow_->setVisible(motionMode_ != 2);
    jogRow_->setVisible(motionMode_ == 2);
    loadingInputs_ = false;
}

void MotionControlPanel::selectMotionAxis(int row) {
    if (row < 0 || row >= axesTable_->rowCount()) return;
    if (activeJogAxis_ || opInFlight_.load() || stopInFlight_.load()) {
        const QSignalBlocker block(axesTable_);
        axesTable_->selectRow(rowOf(selectedAxis_));
        return;
    }
    saveMotionInputs();
    lastOperationError_.clear();
    selectedAxis_ = acq::kManualAxes[static_cast<std::size_t>(row)];
    loadMotionInputs();
    refreshFromRuntime();
}

void MotionControlPanel::setMotionMode(int mode) {
    if (mode < 0 || mode > 2) return;
    if (activeJogAxis_ || opInFlight_.load() || stopInFlight_.load()) {
        modeButtons_[static_cast<std::size_t>(motionMode_)]->setChecked(true);
        return;
    }
    saveMotionInputs();
    lastOperationError_.clear();
    motionMode_ = mode;
    loadMotionInputs();
    refreshFromRuntime();
}

bool MotionControlPanel::motionInput(double &value) const {
    bool ok = false;
    value = valueEdit_->text().trimmed().toDouble(&ok);
    if (!ok || !std::isfinite(value)) return false;
    if (motionMode_ == 0 && selectedAxis_ == acq::AxisId::TR) return value >= 0 && value <= 360;
    return true;
}

void MotionControlPanel::releaseLocalControls() {
    if (jogIntent_) jogIntent_->store(false);
    jogIntent_.reset();
    activeJogAxis_.reset();
    for (auto *button : findChildren<QAbstractButton *>()) {
        const QSignalBlocker block(button);
        button->setDown(false);
    }
}

MotionControlPanel::~MotionControlPanel() {
    detachRuntime();
}

void MotionControlPanel::detachRuntime() {
    alive_->store(false, std::memory_order_release);
    stopActiveJog();
    if (opWorker_.joinable()) opWorker_.join();
    if (stopWorker_.joinable()) stopWorker_.join();
    runtime_ = nullptr;
}

void MotionControlPanel::runAsyncOp(const QString &busyMessage,
                                    std::function<acq::CommandResult()> work,
                                    const QString &successMessage) {
    if (!runtime_ || opInFlight_.exchange(true)) return;
    lastOperationError_.clear();
    if (opWorker_.joinable()) opWorker_.join();
    if (onStatusFeedback && !busyMessage.isEmpty()) onStatusFeedback(busyMessage, false);
    refreshFromRuntime();
    auto alive = alive_;
    opWorker_ = std::thread([this, alive, work = std::move(work), successMessage] {
        const auto result = work();
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(app, [this, alive, result, successMessage] {
                if (!alive->load()) return;
                opInFlight_.store(false);
                lastOperationError_ = QString::fromStdString(result.error.message);
                if (!result.ok()) releaseLocalControls();
                if (onStatusFeedback && (!result.ok() || !successMessage.isEmpty()))
                    onStatusFeedback(result.ok() ? successMessage : QString::fromStdString(result.error.message), !result.ok());
                refreshFromRuntime();
            }, Qt::QueuedConnection);
        }
    });
}

void MotionControlPanel::stopActiveJog() {
    if (!runtime_ || !activeJogAxis_) return;
    const auto axis = *activeJogAxis_;
    releaseLocalControls();
    const auto s = runtime_->devices().motion()->snapshot();
    if (s.connection != acq::ConnectionState::Connected || s.connectionEpoch != connectionEpoch_ || stopInFlight_.exchange(true)) return;
    if (stopWorker_.joinable()) stopWorker_.join();
    auto alive = alive_;
    auto *rt = runtime_;
    stopWorker_ = std::thread([this, alive, rt, axis] {
        const auto result = rt->devices().jogAxisStop(axis);
        stopInFlight_.store(false);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(app, [this, alive, result] {
                if (!alive->load()) return;
                if (onStatusFeedback && !result.ok()) onStatusFeedback(QString::fromStdString(result.error.message), true);
                refreshFromRuntime();
            }, Qt::QueuedConnection);
        }
    });
}

bool MotionControlPanel::eventFilter(QObject *watched, QEvent *event) {
    if (activeJogAxis_ && (event->type() == QEvent::Hide || event->type() == QEvent::WindowDeactivate ||
        ((watched == jogNegBtn_ || watched == jogPosBtn_) && (event->type() == QEvent::FocusOut || event->type() == QEvent::EnabledChange))))
        stopActiveJog();
    return QWidget::eventFilter(watched, event);
}

void MotionControlPanel::refreshFromRuntime() {
    if (!runtime_ || !runtime_->devices().motion()) return;
    const auto s = runtime_->devices().motion()->snapshot();
    const bool connected = s.connection == acq::ConnectionState::Connected;
    if ((motionWasConnected_ && !connected) || connectionEpoch_ != s.connectionEpoch || (!connected && activeJogAxis_))
        releaseLocalControls();
    motionWasConnected_ = connected;
    connectionEpoch_ = s.connectionEpoch;
    const int desiredRows = s.identity.simulated ? 7 : 10;
    if (axesTable_->rowCount() != desiredRows) {
        axesTable_->setRowCount(desiredRows);
        for (int row = 0; row < desiredRows; ++row) {
            if (!axesTable_->item(row, 0)) {
                axesTable_->setItem(row, 0, detail::panels::roItem(
                    QString::fromLatin1(acq::toString(acq::kManualAxes[static_cast<std::size_t>(row)]))));
            }
            for (int col = 1; col < 4; ++col) {
                if (!axesTable_->item(row, col)) {
                    axesTable_->setItem(row, col, detail::panels::roItem(QStringLiteral("—")));
                }
            }
        }
    }
    const bool linked = s.szDzCouplingOwned || s.szDzCoupled;
    axesTable_->setEnabled(!linked);
    if (linked && selectedAxis_ != acq::AxisId::SZ) {
        saveMotionInputs();
        selectedAxis_ = acq::AxisId::SZ;
        const QSignalBlocker block(axesTable_);
        axesTable_->selectRow(rowOf(selectedAxis_));
        loadMotionInputs();
    }
    const auto *a = s.axis(selectedAxis_);
    if (!a) return;
    const auto cfg = runtime_->devices().motion()->axisConfig(selectedAxis_);
    const bool fresh = a->configured && a->quality == acq::DataQuality::Fresh;
    const bool manualPermitted = runtime_->devices().canManualMotionOperate();
    const bool idle = manualPermitted && !opInFlight_.load() && !stopInFlight_.load() && !activeJogAxis_;
    const bool engineer = runtime_->devices().currentRole() != acq::UserRole::Operator && !runtime_->devices().isSessionLocked();
    const bool safety = s.identity.simulated || s.plcSafety.motionAllowed();
    const bool linkedAllowed = !linked || (selectedAxis_ != acq::AxisId::DZ &&
        (selectedAxis_ != acq::AxisId::SZ ||
         (s.szDzCouplingOwned && s.szDzCoupled && s.szDzCouplingAvailable)));
    const bool canMove = linkedAllowed && fresh && a->ready && (s.identity.simulated || s.controlEnabled) && idle && engineer && safety;
    if (activeJogAxis_ && (!engineer || !manualPermitted)) stopActiveJog();

    const auto row = static_cast<std::size_t>(rowOf(selectedAxis_));
    if (axisTargets_[row].isEmpty() && fresh) {
        axisTargets_[row] = QString::number(selectedAxis_ == acq::AxisId::TR ? a->displayAngleDeg : a->position, 'f', 3);
        if (motionMode_ == 0) {
            const QSignalBlocker block(valueEdit_);
            valueEdit_->setText(axisTargets_[row]);
        }
    }
    selectedAxisLabel_->setText(QString::fromLatin1(acq::toString(selectedAxis_)));
    {
        const QSignalBlocker block(speedSpin_);
        const double cap = (selectedAxis_ == acq::AxisId::TG) ? 20.0 : (selectedAxis_ == acq::AxisId::TR ? 40.0 : 25.0);
        speedSpin_->setMaximum(std::min(cfg.maxVelocity, cap));
    }
    speedSpin_->setEnabled(idle);
    valueEdit_->setEnabled(idle && motionMode_ != 2);
    for (auto *button : modeButtons_) button->setEnabled(idle);
    double value = 0;
    const bool valid = motionInput(value);
    moveBtn_->setEnabled(canMove && valid && (motionMode_ == 1 || selectedAxis_ == acq::AxisId::TR || a->homed));
    valueEdit_->setToolTip(valid ? QString() : QCoreApplication::translate("CtStudio", "请输入有限数值；TR 绝对目标范围为 0–360°。"));
    if (!activeJogAxis_) {
        jogNegBtn_->setEnabled(canMove);
        jogPosBtn_->setEnabled(canMove);
    }
    axisStopBtn_->setEnabled(!stopInFlight_.load());
    stopBtn_->setEnabled(!stopInFlight_.load());

    identityBadge_->setText(
        s.identity.simulated ? QCoreApplication::translate("CtStudio", "模拟")
                             : (connected
                                    ? ((s.monitoringDegraded || s.quality != acq::DataQuality::Fresh)
                                           ? QCoreApplication::translate("CtStudio", "读取延迟")
                                           : QCoreApplication::translate("CtStudio", "PLC 在线"))
                                    : ((s.reconnectPending || s.connection == acq::ConnectionState::Connecting)
                                           ? QCoreApplication::translate("CtStudio", "正在重连")
                                           : QCoreApplication::translate("CtStudio", "PLC 离线"))));
    identityBadge_->setToolTip(QString::fromStdString(s.connectionDetail));
    if (s.plcSafety.configured) {
        plcStatus_->setSnapshot(s.plcSafety);
    } else if (s.identity.simulated) {
        acq::PlcMotionSafetySnapshot simPlc;
        simPlc.configured = true;
        const auto safeSnap = runtime_->devices().safetyMonitor()
                                  ? runtime_->devices().safetyMonitor()->snapshot()
                                  : acq::InterlockSnapshot{};
        const auto nowTp = acq::SteadyClock::now();
        const auto q = acq::DataQuality::Fresh;
        simPlc.doorClosed = {safeSnap.doorClosedAndLocked, q, nowTp, "SIM.DoorClosed", {}};
        simPlc.emergencyStopReleased = {safeSnap.emergencyStopReleased, q, nowTp, "SIM.EStopReleased", {}};
        simPlc.interlockReady = {safeSnap.allClear(), q, nowTp, "SIM.InterlockReady", {}};
        simPlc.doorKeyPermit = {safeSnap.dualSourceHardwareInterlockOk, q, nowTp, "SIM.DoorKeyPermit", {}};
        simPlc.emergencyLimitReleased = {true, q, nowTp, "SIM.EmergencyLimitReleased", {}};
        plcStatus_->setSnapshot(simPlc);
    } else {
        plcStatus_->setSnapshot(s.plcSafety);
    }

    const bool canCtrlWrite = s.identity.simulated || s.controlEnabled;
    ctInitBtn_->setEnabled(engineer && idle && connected && canCtrlWrite && safety);
    resetFaultBtn_->setEnabled(engineer && idle && connected && canCtrlWrite && safety);
    couplingBtn_->setVisible(s.supportsManualSzDzCoupling);
    const auto trSync=[](const char *key){return QCoreApplication::translate("CtStudio",key);};
    QString block;
    if(!connected) block=trSync("Motion PLC disconnected");
    else if(runtime_->devices().isSessionLocked()) block=trSync("Unlock the session first");
    else if(!engineer) block=trSync("Engineer or administrator required");
    else if(!canCtrlWrite) block=trSync("Motion PLC is read-only");
    else if(s.quality!=acq::DataQuality::Fresh || s.monitoringDegraded) block=trSync("PLC feedback is not current");
    else if(!safety) {
        if(!s.plcSafety.doorClosed.normal()) block=trSync("Door closure not confirmed");
        else if(!s.plcSafety.doorKeyPermit.normal()) block=trSync("Key permit not confirmed");
        else if(!s.plcSafety.emergencyStopReleased.normal()) block=trSync("Emergency stop release not confirmed");
        else if(!s.plcSafety.emergencyLimitReleased.normal()) block=trSync("Emergency limit release not confirmed");
        else block=trSync("PLC interlock not confirmed");
    } else if(runtime_->devices().systemState()==acq::SystemState::FaultLocked) block=trSync("System fault locked");
    else if(!idle) block=trSync("Motion controls in use");
    else if(!s.szDzCouplingOwned && !s.szDzConfirmationRequired &&
            (!s.szDzCouplingAvailable || s.szDzCoupled))
        block=s.szDzCouplingBlockReason.empty()?trSync("Check SZ and DZ feedback"):
              QString::fromStdString(s.szDzCouplingBlockReason);
    couplingBtn_->setProperty("owned",s.szDzCouplingOwned);
    couplingBtn_->setProperty("confirmExisting",s.szDzConfirmationRequired);
    couplingBtn_->setEnabled(s.supportsManualSzDzCoupling && block.isEmpty());
    couplingBtn_->setText(s.szDzConfirmationRequired ? trSync("Confirm SZ/DZ") :
                          s.szDzCouplingOwned ? trSync("解除同步") : trSync("SZ/DZ 同步"));
    couplingBtn_->setToolTip(!block.isEmpty()?block:QString::fromStdString(s.szDzCouplingBlockReason));
    homeAction_->setVisible(a->supportsHome);
    homeAction_->setEnabled(!linked && engineer && idle && fresh && safety);

    const QString issue = s.commandStateUnknown
                              ? QCoreApplication::translate("CtStudio", "旧命令结果未知，请核实实际轴状态。")
                              : !lastOperationError_.isEmpty() ? lastOperationError_
                              : s.supportsManualSzDzCoupling && connected && !opInFlight_.load() &&
                                !activeJogAxis_ && !stopInFlight_.load() && !block.isEmpty()
                                ? trSync("SZ/DZ: %1").arg(block) : QString();
    motionDetail_->setText(issue);
    motionDetail_->setVisible(!issue.isEmpty());

    const auto &tokens = theme::tokens();
    for (int i = 0; i < axesTable_->rowCount(); ++i) {
        const auto *axis = s.axis(acq::kManualAxes[static_cast<std::size_t>(i)]);
        if (!axis) continue;
        const bool known = axis->configured && axis->quality == acq::DataQuality::Fresh;
        const QString position = !known
                                     ? QStringLiteral("—")
                                     : QStringLiteral("%1%2")
                                           .arg(axis->id == acq::AxisId::TR ? axis->displayAngleDeg : axis->position, 0, 'f', 2)
                                           .arg(acq::isAngularAxis(axis->id) ? QStringLiteral("°") : QStringLiteral(" mm"));
        ui::setCellTextIfChanged(axesTable_, i, 1, position);

        // Single colored state word: 运动 / 故障 / 就绪 / 未就绪 / 离线
        QString stateText;
        QColor stateColor = tokens.disabledText;
        if (!known) {
            stateText = QCoreApplication::translate("CtStudio", "离线");
            stateColor = tokens.disabledText;
        } else if (axis->faulted) {
            stateText = QCoreApplication::translate("CtStudio", "故障");
            stateColor = tokens.danger;
        } else if (axis->moving) {
            stateText = QCoreApplication::translate("CtStudio", "运动");
            stateColor = tokens.accent;
        } else if (axis->ready) {
            stateText = QCoreApplication::translate("CtStudio", "就绪");
            stateColor = tokens.ready;
        } else {
            stateText = QCoreApplication::translate("CtStudio", "未就绪");
            stateColor = tokens.warning;
        }
        ui::setCellTextIfChanged(axesTable_, i, 2, stateText);
        axesTable_->item(i, 2)->setForeground(stateColor);

        // Single colored limit word: 正常 / +限位 / -限位 / ±限位 / —
        const bool posLim = known && (axis->positiveSoftLimit.value_or(false) ||
                                      axis->positiveHardLimit.value_or(false) ||
                                      (axis->positiveDirectionAllowed && !*axis->positiveDirectionAllowed));
        const bool negLim = known && (axis->negativeSoftLimit.value_or(false) ||
                                      axis->negativeHardLimit.value_or(false) ||
                                      (axis->negativeDirectionAllowed && !*axis->negativeDirectionAllowed));
        QString limText;
        QColor limColor = tokens.disabledText;
        if (!known) {
            limText = QStringLiteral("—");
            limColor = tokens.disabledText;
        } else if (posLim && negLim) {
            limText = QCoreApplication::translate("CtStudio", "±限位");
            limColor = tokens.danger;
        } else if (posLim) {
            limText = QCoreApplication::translate("CtStudio", "+限位");
            limColor = tokens.danger;
        } else if (negLim) {
            limText = QCoreApplication::translate("CtStudio", "-限位");
            limColor = tokens.danger;
        } else {
            limText = QCoreApplication::translate("CtStudio", "正常");
            limColor = tokens.ready;
        }
        ui::setCellTextIfChanged(axesTable_, i, 3, limText);
        axesTable_->item(i, 3)->setForeground(limColor);

        const auto age = axis->updatedAt == acq::SteadyClock::time_point{}
                             ? -1
                             : std::chrono::duration_cast<std::chrono::milliseconds>(
                                   acq::SteadyClock::now() - axis->updatedAt)
                                   .count();
        QString info = QCoreApplication::translate("CtStudio", "累计坐标: %1\n回零: %2\n质量: %3 · %4 ms\n故障码: %5\n%6")
                           .arg(axis->position, 0, 'f', 4)
                           .arg(known ? (axis->homed ? QCoreApplication::translate("CtStudio", "已回零")
                                                     : QCoreApplication::translate("CtStudio", "未回零"))
                                      : unknownText())
                           .arg(QString::fromLatin1(acq::toString(axis->quality)))
                           .arg(age)
                           .arg(QString::fromStdString(axis->faultCode), QString::fromStdString(axis->statusDetail));
        auto feedback = [known](const std::optional<bool> &v) {
            return !known ? unknownText()
                          : (!v ? QCoreApplication::translate("CtStudio", "未提供")
                                : (*v ? QCoreApplication::translate("CtStudio", "是")
                                      : QCoreApplication::translate("CtStudio", "否")));
        };
        info += QCoreApplication::translate("CtStudio", "\n软限位 − / +: %1 / %2\n硬限位 − / +: %3 / %4\n方向许可 − / +: %5 / %6")
                    .arg(feedback(axis->negativeSoftLimit), feedback(axis->positiveSoftLimit),
                         feedback(axis->negativeHardLimit), feedback(axis->positiveHardLimit),
                         feedback(axis->negativeDirectionAllowed), feedback(axis->positiveDirectionAllowed));
        for (int col = 0; col < 4; ++col) axesTable_->item(i, col)->setToolTip(info);
        if (axis->id == selectedAxis_) {
            detailsLabel_->setText(
                info + QCoreApplication::translate("CtStudio", "\n读取耗时: %1 ms\n连接代次: %2\n%3")
                           .arg(s.lastReadLatencyMs)
                           .arg(s.connectionEpoch)
                           .arg(QString::fromStdString(s.lastError.message + "\n" + s.szDzCouplingBlockReason)));
        }
    }
}

} // namespace ct
