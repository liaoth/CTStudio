#include "ui/components/StatusPanels.h"
#include "ui/components/StatusPanelsInternal.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFrame>
#include <QGridLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMetaObject>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>

namespace ct {

MotionControlPanel::MotionControlPanel(acq::AcquisitionRuntime *runtime,
                                       QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    ui::bindStandardLayout(layout);

    layout->addWidget(ui::buildPanelHeader(
        QCoreApplication::translate("CtStudio", "Motion Control"),
        QString(),
        &led_, &identityBadge_, this));

    axesTable_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "Axis"),
         QCoreApplication::translate("CtStudio", "Actual Pos"),
         QCoreApplication::translate("CtStudio", "State")},
        this);
    axesTable_->setRowCount(static_cast<int>(acq::kAllAxes.size()));
    const QStringList names = {
        QCoreApplication::translate("CtStudio", "TR Rotary Stage"),
        QCoreApplication::translate("CtStudio", "TX Stage L/R"),
        QCoreApplication::translate("CtStudio", "TY Stage F/B"),
        QCoreApplication::translate("CtStudio", "DX Detector L/R"),
        QCoreApplication::translate("CtStudio", "DY Detector F/B"),
        QCoreApplication::translate("CtStudio", "DZ Detector Z"),
        QCoreApplication::translate("CtStudio", "SZ Source Z")};
    for (int r = 0; r < names.size(); ++r) {
        axesTable_->setItem(r, 0, detail::panels::roItem(names[r]));
        axesTable_->setItem(r, 1, detail::panels::roItem(QStringLiteral("0.00")));
        axesTable_->setItem(r, 2, detail::panels::roItem(QCoreApplication::translate("CtStudio", "Disconnected")));
    }
    axesTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    axesTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    axesTable_->setMinimumHeight(150);
    layout->addWidget(axesTable_, 1);

    auto *ctrlCard = new QFrame(this);
    ctrlCard->setObjectName(QStringLiteral("PanelCard"));
    auto *grid = new QGridLayout(ctrlCard);
    ui::bindStandardLayout(grid, false);

    axisCombo_ = new QComboBox(ctrlCard);
    detail::panels::configureFlexibleCombo(axisCombo_);
    for (int i = 0; i < names.size(); ++i) {
        axisCombo_->addItem(names[i], static_cast<int>(acq::kAllAxes[static_cast<std::size_t>(i)]));
    }
    targetSpin_ = new QDoubleSpinBox(ctrlCard);
    targetSpin_->setRange(-720.0, 1400.0);
    targetSpin_->setDecimals(2);
    speedSpin_ = new QDoubleSpinBox(ctrlCard);
    speedSpin_->setRange(1.0, 90.0);
    speedSpin_->setDecimals(1);
    speedSpin_->setValue(20.0);
    auto syncAxisUnits = [this]() {
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        const bool isRot = (ax == acq::AxisId::TR);
        targetSpin_->setSuffix(isRot ? QStringLiteral(" °") : QStringLiteral(" mm"));
        speedSpin_->setSuffix(isRot ? QStringLiteral(" °/s") : QStringLiteral(" mm/s"));
    };
    syncAxisUnits();
    connect(axisCombo_, &QComboBox::currentIndexChanged, this, [syncAxisUnits](int) {
        syncAxisUnits();
    });

    moveBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Move"), ctrlCard);
    homeBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Home"), ctrlCard);
    homeBtn_->setProperty("variant", QStringLiteral("secondary"));
    jogNegBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Jog -"), ctrlCard);
    jogNegBtn_->setProperty("variant", QStringLiteral("secondary"));
    jogPosBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Jog +"), ctrlCard);
    jogPosBtn_->setProperty("variant", QStringLiteral("secondary"));
    stopBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Stop All Axes"), ctrlCard);
    ui::styleStopButton(stopBtn_);

    jogNegBtn_->installEventFilter(this);
    jogPosBtn_->installEventFilter(this);
    installEventFilter(this);

    grid->addWidget(axisCombo_, 0, 0, 1, 4);
    grid->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Target"), ctrlCard), 1, 0);
    grid->addWidget(targetSpin_, 1, 1);
    grid->addWidget(new QLabel(QCoreApplication::translate("CtStudio", "Speed"), ctrlCard), 1, 2);
    grid->addWidget(speedSpin_, 1, 3);
    grid->addWidget(moveBtn_, 2, 0);
    grid->addWidget(homeBtn_, 2, 1);
    grid->addWidget(jogNegBtn_, 2, 2);
    grid->addWidget(jogPosBtn_, 2, 3);
    grid->addWidget(stopBtn_, 3, 0, 1, 4);
    layout->addWidget(ctrlCard);

    connect(moveBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        const double targetPos = targetSpin_->value();
        const double speed = speedSpin_->value();
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Moving axis %1...").arg(QString::fromLatin1(acq::toString(ax))),
            [rt = runtime_, ax, targetPos, speed]() {
                return rt->devices().moveAxisAbsolute(ax, targetPos, speed);
            },
            QCoreApplication::translate("CtStudio", "Axis %1 reached target").arg(QString::fromLatin1(acq::toString(ax))));
    });

    connect(homeBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Homing axis %1...").arg(QString::fromLatin1(acq::toString(ax))),
            [rt = runtime_, ax]() { return rt->devices().homeAxis(ax); },
            QCoreApplication::translate("CtStudio", "Axis %1 homing completed").arg(QString::fromLatin1(acq::toString(ax))));
    });

    auto startJog = [this](int dir) {
        if (!runtime_) return;
        if (runtime_->devices().systemState() != acq::SystemState::Idle) return;
        const auto ax = static_cast<acq::AxisId>(axisCombo_->currentData().toInt());
        const double speed = speedSpin_->value();
        activeJogAxis_ = ax;
        runAsyncOp(
            QString(),
            [rt = runtime_, ax, dir, speed]() {
                return rt->devices().jogAxisStart(ax, dir, speed);
            },
            QString());
    };
    connect(jogNegBtn_, &QPushButton::pressed, this, [startJog]() { startJog(-1); });
    connect(jogNegBtn_, &QPushButton::released, this, [this]() {
        stopActiveJog();
        refreshFromRuntime();
    });
    connect(jogPosBtn_, &QPushButton::pressed, this, [startJog]() { startJog(+1); });
    connect(jogPosBtn_, &QPushButton::released, this, [this]() {
        stopActiveJog();
        refreshFromRuntime();
    });
    connect(stopBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        stopActiveJog();
        if (stopInFlight_.exchange(true, std::memory_order_acq_rel)) return;
        if (stopWorker_.joinable()) {
            stopWorker_.join();
        }
        auto alive = alive_;
        acq::AcquisitionRuntime *rt = runtime_;
        stopWorker_ = std::thread([this, alive, rt]() {
            const auto res = rt->devices().stopAllMotion();
            stopInFlight_.store(false, std::memory_order_release);
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [this, alive, res]() {
                        if (!alive->load(std::memory_order_acquire)) return;
                        if (onStatusFeedback) {
                            onStatusFeedback(
                                res.ok() ? QCoreApplication::translate("CtStudio", "Stop-all-axes request issued")
                                         : QString::fromStdString(res.error.message),
                                !res.ok());
                        }
                        refreshFromRuntime();
                    },
                    Qt::QueuedConnection);
            }
        });
    });

    refreshFromRuntime();
}

MotionControlPanel::~MotionControlPanel() {
    detachRuntime();
}

void MotionControlPanel::detachRuntime() {
    alive_->store(false, std::memory_order_release);
    stopActiveJog();
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
    if (stopWorker_.joinable()) {
        stopWorker_.join();
    }
    runtime_ = nullptr;
}

void MotionControlPanel::runAsyncOp(const QString &busyMessage,
                                    std::function<acq::CommandResult()> work,
                                    const QString &successMessage) {
    if (!runtime_) return;
    if (opInFlight_.exchange(true, std::memory_order_acq_rel)) {
        if (onStatusFeedback && !busyMessage.isEmpty()) {
            onStatusFeedback(QCoreApplication::translate("CtStudio", "A motion command is already executing, please wait..."), true);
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
                    if (onStatusFeedback && (!res.ok() || !successMessage.isEmpty())) {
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

void MotionControlPanel::stopActiveJog() {
    if (!runtime_ || !activeJogAxis_.has_value()) return;
    const auto ax = *activeJogAxis_;
    activeJogAxis_.reset();
    (void)runtime_->devices().jogAxisStop(ax);
}

bool MotionControlPanel::eventFilter(QObject *watched, QEvent *event) {
    if (activeJogAxis_.has_value() && runtime_) {
        const auto t = event->type();
        if ((watched == jogNegBtn_ || watched == jogPosBtn_) &&
            (t == QEvent::FocusOut || t == QEvent::Hide ||
             (t == QEvent::EnabledChange && !static_cast<QWidget *>(watched)->isEnabled()))) {
            stopActiveJog();
        } else if (watched == this &&
                   (t == QEvent::Hide || t == QEvent::WindowDeactivate ||
                    (t == QEvent::EnabledChange && !isEnabled()))) {
            stopActiveJog();
        }
    }
    return QWidget::eventFilter(watched, event);
}

void MotionControlPanel::refreshFromRuntime() {
    if (!runtime_ || !runtime_->devices().motion()) return;
    const auto ms = runtime_->devices().motion()->snapshot();
    const bool idle = (runtime_->devices().systemState() == acq::SystemState::Idle) &&
                      !opInFlight_.load(std::memory_order_acquire);
    const bool canControl = (runtime_->devices().currentRole() != acq::UserRole::Operator);
    if ((!idle || !canControl) && activeJogAxis_.has_value()) {
        stopActiveJog();
    }
    ui::setEnabledIfChanged(moveBtn_, canControl && idle);
    ui::setEnabledIfChanged(homeBtn_, canControl && idle);
    ui::setEnabledIfChanged(jogNegBtn_, canControl && idle);
    ui::setEnabledIfChanged(jogPosBtn_, canControl && idle);
    ui::setEnabledIfChanged(stopBtn_, true);
    ui::setTextIfChanged(identityBadge_,
                         ms.identity.simulated ? QCoreApplication::translate("CtStudio", "Sim 7-Axis")
                                               : QCoreApplication::translate("CtStudio", "Hardware Control"));
    for (std::size_t i = 0; i < acq::kAllAxes.size(); ++i) {
        const auto &st = ms.axes[i];
        const QString unit = (st.id == acq::AxisId::TR) ? QStringLiteral("°")
                                                        : QStringLiteral(" mm");
        const QString posText =
            !st.configured
                ? QStringLiteral("—")
                : (st.id == acq::AxisId::TR
                       ? QCoreApplication::translate("CtStudio", "%1° (disp %2°)")
                             .arg(st.position, 0, 'f', 2)
                             .arg(st.displayAngleDeg, 0, 'f', 1)
                       : QStringLiteral("%1%2").arg(st.position, 0, 'f', 2).arg(unit));
        const QString stateText =
            !st.configured
                ? QCoreApplication::translate("CtStudio", "Unconfigured")
                : st.faulted
                      ? QCoreApplication::translate("CtStudio", "Fault")
                      : st.moving
                            ? QCoreApplication::translate("CtStudio", "Moving")
                            : (st.homed ? QCoreApplication::translate("CtStudio", "Homed · Ready")
                                        : QCoreApplication::translate("CtStudio", "Not Homed"));
        ui::setCellTextIfChanged(axesTable_, static_cast<int>(i), 1, posText);
        ui::setCellTextIfChanged(axesTable_, static_cast<int>(i), 2, stateText);
    }
}

} // namespace ct
