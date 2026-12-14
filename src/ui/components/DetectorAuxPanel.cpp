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
        QCoreApplication::translate("CtStudio", "Detector & Auxiliaries"),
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

    detForm->addRow(QCoreApplication::translate("CtStudio", "Active Detector"), detNameLabel_);
    detForm->addRow(QCoreApplication::translate("CtStudio", "Mode / Rate"), detModeLabel_);
    detForm->addRow(QCoreApplication::translate("CtStudio", "Recv / Drop"), detCountsLabel_);
    detForm->addRow(QCoreApplication::translate("CtStudio", "Internal Calib"), detCalLabel_);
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
    colApplyBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Set COL600 Aperture"), auxCard);
    colApplyBtn_->setProperty("variant", QStringLiteral("secondary"));

    auxForm->addRow(QCoreApplication::translate("CtStudio", "Collimator H"), colHorizSpin_);
    auxForm->addRow(QCoreApplication::translate("CtStudio", "Collimator V"), colVertSpin_);
    auxForm->addRow(QCoreApplication::translate("CtStudio", "Collimator Readback"), colActualLabel_);
    auxForm->addRow(colApplyBtn_);

    filterCombo_ = new QComboBox(auxCard);
    detail::panels::configureFlexibleCombo(filterCombo_);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 0 · Empty"), 0);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 1 · Al 1.0mm"), 1);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 2 · Cu 0.5mm"), 2);
    filterCombo_->addItem(QCoreApplication::translate("CtStudio", "Slot 3 · Cu 1.5mm"), 3);
    filterCombo_->setCurrentIndex(1);
    filterActualLabel_ = new QLabel(auxCard);
    filterActualLabel_->setObjectName(QStringLiteral("PanelValue"));
    filterApplyBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Switch FILTER300 Slot"), auxCard);
    filterApplyBtn_->setProperty("variant", QStringLiteral("secondary"));

    auxForm->addRow(QCoreApplication::translate("CtStudio", "Filter Slot"), filterCombo_);
    auxForm->addRow(QCoreApplication::translate("CtStudio", "Filter Readback"), filterActualLabel_);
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
            QCoreApplication::translate("CtStudio", "Adjusting COL600 collimator aperture..."),
            [rt = runtime_, h, v]() { return rt->devices().setCollimatorAperture(h, v); },
            QCoreApplication::translate("CtStudio", "COL600 collimator aperture in position"));
    });

    connect(filterApplyBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const int slot = filterCombo_->currentData().toInt();
        runAsyncOp(
            QCoreApplication::translate("CtStudio", "Switching FILTER300 filter slot..."),
            [rt = runtime_, slot]() { return rt->devices().selectS300FilterSlot(slot); },
            QCoreApplication::translate("CtStudio", "FILTER300 filter slot switched"));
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
            onStatusFeedback(QCoreApplication::translate("CtStudio", "An auxiliary command is already executing, please wait..."), true);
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
        ds.identity.simulated ? QCoreApplication::translate("CtStudio", "Simulated")
                                : QCoreApplication::translate("CtStudio", "Hardware"));
    ui::setTextIfChanged(
        detNameLabel_,
        QStringLiteral("%1 (%2)")
            .arg(QString::fromStdString(ds.identity.logicalId),
                 QString::fromStdString(ds.identity.serialNumber)));
    ui::setTextIfChanged(
        detModeLabel_,
        QCoreApplication::translate("CtStudio", "Mode %1 · %2 Hz · %3")
            .arg(ds.activeConfig.modeId)
            .arg(ds.activeConfig.rateHz, 0, 'f', 1)
            .arg(detail::panels::friendlyQuality(ds.quality)));
    ui::setTextIfChanged(
        detCountsLabel_,
        QCoreApplication::translate("CtStudio", "R %1 / D %2 / Q %3")
            .arg(ds.receivedCount)
            .arg(ds.droppedCount)
            .arg(ds.queuedItems));
    ui::setTextIfChanged(
        detCalLabel_,
        ds.internalCalibrationAvailable
            ? QCoreApplication::translate("CtStudio", "Available · Bound")
            : QCoreApplication::translate("CtStudio", "Unavailable"));

    auto *col = runtime_->devices().collimator();
    const auto cs = col ? col->snapshot() : acq::CollimatorSnapshot{};
    ui::setTextIfChanged(
        colActualLabel_,
        cs.quality == acq::DataQuality::Fresh
            ? QStringLiteral("H %1 × V %2 mm (%3)")
                  .arg(cs.actualHorizontalMm, 0, 'f', 1)
                  .arg(cs.actualVerticalMm, 0, 'f', 1)
                  .arg(cs.inPosition ? QCoreApplication::translate("CtStudio", "In Pos")
                                     : QCoreApplication::translate("CtStudio", "Moving"))
            : QCoreApplication::translate("CtStudio", "Unknown"));

    auto *flt = runtime_->devices().filterChanger();
    const auto fs = flt ? flt->snapshot() : acq::FilterSnapshot{};
    ui::setTextIfChanged(
        filterActualLabel_,
        fs.quality == acq::DataQuality::Fresh
            ? QCoreApplication::translate("CtStudio", "Slot %1 (%2)")
                  .arg(fs.actualSlot)
                  .arg(fs.inPosition ? QCoreApplication::translate("CtStudio", "In Pos")
                                     : QCoreApplication::translate("CtStudio", "Busy/Fault"))
            : QCoreApplication::translate("CtStudio", "Unknown"));

    const bool isS600 = (acq::pairSource(activePair) == acq::SourceId::S600);
    const bool canControl = (runtime_->devices().currentRole() != acq::UserRole::Operator);
    ui::setEnabledIfChanged(colHorizSpin_, canControl && isS600 && idle);
    ui::setEnabledIfChanged(colVertSpin_, canControl && isS600 && idle);
    ui::setEnabledIfChanged(colApplyBtn_, canControl && isS600 && idle);
    ui::setToolTipIfChanged(
        colApplyBtn_,
        !canControl ? QCoreApplication::translate("CtStudio", "Operators cannot adjust collimator (requires Engineer or Admin)")
                    : (isS600 ? QCoreApplication::translate("CtStudio", "Adjust 600kV X-ray beam collimator tungsten blade aperture")
                              : QCoreApplication::translate("CtStudio", "Current pair is S300; COL600 applies only to S600")));

    ui::setEnabledIfChanged(filterCombo_, canControl && !isS600 && idle);
    ui::setEnabledIfChanged(filterApplyBtn_, canControl && !isS600 && idle);
    ui::setToolTipIfChanged(
        filterApplyBtn_,
        !canControl ? QCoreApplication::translate("CtStudio", "Operators cannot switch filters (requires Engineer or Admin)")
                    : (!isS600 ? QCoreApplication::translate("CtStudio", "Switch 300kV discrete filter slot")
                               : QCoreApplication::translate("CtStudio", "Current pair is S600; FILTER300 applies only to S300")));
}

} // namespace ct
