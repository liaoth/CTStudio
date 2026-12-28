#include "AppSettings.h"
#include "AreaCtFields.h"
#include "i18n/TranslatorLoader.h"
#include "ui/components/StatusPanels.h"
#include "ui/components/StatusPanelsInternal.h"

#include <QComboBox>
#include <QLineEdit>
#include <QDesktopServices>
#include <QFileDialog>
#include <QThreadPool>
#include <QPointer>
#include <QMessageBox>
#include <QUrl>
#include <QCoreApplication>
#include <QDateTime>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMetaObject>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>
#include <cmath>

namespace ct {

// ===========================================================================
// ScanRecipePanel (Area DR / Line DR / Step CT / Continuous CT / Line CT)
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
    layout->setContentsMargins(6, 4, 6, 4);
    layout->setSpacing(4);

    layout->addWidget(ui::buildPanelHeader(
        QCoreApplication::translate("CtStudio", "Scan Recipe"),
        QString(),
        &led_, &stateBadge_, body));

    auto *card = new QFrame(body);
    card->setObjectName(QStringLiteral("PanelCard"));
    auto *form = new QFormLayout(card);
    form->setContentsMargins(8, 6, 8, 6);
    form->setHorizontalSpacing(8);
    form->setVerticalSpacing(4);

    kindCombo_ = new QComboBox(card);
    kindCombo_->setObjectName("ScanFlow");
    detail::panels::configureFlexibleCombo(kindCombo_);
    kindCombo_->addItem(QCoreApplication::translate("CtStudio", "Fixed-frame Preview"),
                        static_cast<int>(acq::ScanKind::AreaPreview));
    kindCombo_->addItem(QCoreApplication::translate("CtStudio", "Area DR Exposure (Area DR)"),
                        static_cast<int>(acq::ScanKind::AreaDR));
    kindCombo_->addItem(QCoreApplication::translate("CtStudio", "SZ/DZ Line DR (Line DR)"),
                        static_cast<int>(acq::ScanKind::LineDR));
    kindCombo_->addItem(QCoreApplication::translate("CtStudio", "Area Step CT (Step CT)"),
                        static_cast<int>(acq::ScanKind::AreaStepCT));
    kindCombo_->addItem(QCoreApplication::translate("CtStudio", "Area Continuous CT (Cont. CT)"),
                        static_cast<int>(acq::ScanKind::AreaContinuousCT));
    kindCombo_->addItem(QCoreApplication::translate("CtStudio", "Line Tomography CT (Line CT)"),
                        static_cast<int>(acq::ScanKind::LineCT));
    const auto defaults = AppSettings::instance().acquisitionDefaults();
    kindCombo_->setCurrentIndex(QCoreApplication::instance()->property("stationSimulation").toBool()
        ? kindCombo_->findData(static_cast<int>(acq::ScanKind::AreaStepCT)) : defaults.scanFlow);

    kvSpin_ = new QDoubleSpinBox(card);
    kvSpin_->setRange(20.0, 600.0);
    kvSpin_->setValue(120.0);
    kvSpin_->setSuffix(QStringLiteral(" kV"));
    uaSpin_ = new QDoubleSpinBox(card);
    uaSpin_->setRange(5.0, 5000.0);
    uaSpin_->setValue(150.0);
    uaSpin_->setSuffix(QStringLiteral(" µA"));

    countSpin_ = new QSpinBox(card);
    countSpin_->setObjectName("ScanSampleCount");
    countSpin_->setRange(1, 36000);
    countSpin_->setValue(defaults.samples);
    avgSpin_ = new QSpinBox(card);
    avgSpin_->setRange(1, 64);
    avgSpin_->setValue(defaults.averageFrames);
    spanSpin_ = new QDoubleSpinBox(card);
    spanSpin_->setRange(10.0, 36000.0);
    spanSpin_->setValue(360.0);
    spanSpin_->setSuffix(QStringLiteral("°"));
    discardSpin_ = new QSpinBox(card);
    discardSpin_->setRange(0, 16);
    discardSpin_->setValue(defaults.discardFrames);

    partName_=new QLineEdit(card);
    partName_->setMaxLength(50);
    form->addRow(QCoreApplication::translate("CtStudio","Workpiece"),partName_);
    form->addRow(QCoreApplication::translate("CtStudio", "Scan Flow"), kindCombo_);
    syncCombo_ = new QComboBox(card);
    syncCombo_->setObjectName("ContinuousSync");
    detail::panels::configureFlexibleCombo(syncCombo_);
    syncCombo_->addItem(i18n::tr("Free-running · 10° lead-in"),int(acq::TriggerMode::FreeRunning));
    syncCombo_->addItem(i18n::tr("Hardware encoder"),int(acq::TriggerMode::ExternalHardware));
    form->addRow(i18n::tr("CT synchronization"),syncCombo_);
    flightInfo_=new QLabel(card);
    flightInfo_->setWordWrap(true);
    flightInfo_->setObjectName("PanelNote");
    form->addRow(flightInfo_);
    areaFields_ = new AreaCtFields(card);
    form->addRow(areaFields_);
    // Use the widest label in both forms, including hidden rows, to keep the
    // editors aligned as the selected trajectory changes.
    auto *subForm = qobject_cast<QFormLayout *>(areaFields_->layout());
    const auto alignLabels = [form,subForm] {
        QList<QWidget *> labels;
        int width = 0;
        for (auto *layout : {form,subForm}) {
            for (int row=0;row<layout->rowCount();++row) {
                auto *item = layout->itemAt(row,QFormLayout::LabelRole);
                if (!item || !item->widget()) continue;
                labels << item->widget();
                width = std::max(width,item->widget()->sizeHint().width());
            }
        }
        for (auto *label : labels) label->setMinimumWidth(width);
    };
    auto *exposureTitle=new QLabel(i18n::tr("Exposure and sampling"),card);
    exposureTitle->setObjectName("CtInspectorHeading");
    form->addRow(exposureTitle);
    form->addRow(QCoreApplication::translate("CtStudio", "Tube Voltage"), kvSpin_);
    form->addRow(QCoreApplication::translate("CtStudio", "Tube Current"), uaSpin_);
    form->addRow(QCoreApplication::translate("CtStudio", "Frames / Projections"), countSpin_);
    form->addRow(QCoreApplication::translate("CtStudio", "Frame Averaging"), avgSpin_);
    trStart_=new QDoubleSpinBox(card);
    trStart_->setRange(0,360);
    trStart_->setSuffix("°");
    trSpeed_=new QDoubleSpinBox(card);
    trSpeed_->setRange(0.01,40);
    trSpeed_->setValue(10);
    trSpeed_->setSuffix(" °/s");
    direction_=new QComboBox(card);
    direction_->addItem("TR +",1);
    direction_->addItem("TR −",-1);
    auto *rotationTitle=new QLabel(i18n::tr("Turntable motion"),card);
    rotationTitle->setObjectName("CtInspectorHeading");
    form->addRow(rotationTitle);
    form->addRow(QCoreApplication::translate("CtStudio","TR start"),trStart_);
    form->addRow(QCoreApplication::translate("CtStudio", "Rotation Span"), spanSpin_);
    form->addRow(QCoreApplication::translate("CtStudio","TR speed"),trSpeed_);
    form->addRow(QCoreApplication::translate("CtStudio","Direction"),direction_);
    form->addRow(QCoreApplication::translate("CtStudio", "Discard Frames"), discardSpin_);
    alignLabels();
    layout->addWidget(card);

    geometryLabel_=new QLabel(body);
    geometryLabel_->setWordWrap(true);
    layout->addWidget(geometryLabel_);
    preflightLabel_ = new QLabel(body);
    preflightLabel_->setObjectName(QStringLiteral("PanelNote"));
    preflightLabel_->setWordWrap(true);
    layout->addWidget(preflightLabel_);
    layout->addStretch(1);

    auto *scroll = ui::wrapScrollableBody(body, this);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    outer->addWidget(scroll, 1);

    outer->addWidget(ui::createDividerLine(this));
    auto *footer = new QWidget(this);
    footer->setObjectName(QStringLiteral("StatusPanel"));
    auto *footerLayout = new QVBoxLayout(footer);
    footerLayout->setContentsMargins(6, 4, 6, 4);
    footerLayout->setSpacing(4);

    auto *captureRow=new QHBoxLayout;
    snapshotBtn_=new QPushButton(QCoreApplication::translate("CtStudio","Save frame"),footer);
    recordBtn_=new QPushButton(QCoreApplication::translate("CtStudio","Record"),footer);
    recordLabel_=new QLabel(footer);
    recordLabel_->setWordWrap(true);
    captureRow->addWidget(snapshotBtn_);
    captureRow->addWidget(recordBtn_);
    footerLayout->addLayout(captureRow);
    footerLayout->addWidget(recordLabel_);
    auto capture=[this](bool single) {
        if(!runtime_) return;
        auto &writer=runtime_->acquisition().previewWriter();
        if(!single && writer.status().recording) writer.stop();
        else if(!writer.start(AppSettings::instance().captureOptions(),single) && onStatusFeedback)
            onStatusFeedback(QCoreApplication::translate("CtStudio","No frame available or writer busy"),true);
        refreshFromRuntime();
    };
    connect(snapshotBtn_,&QPushButton::clicked,this,[capture]{capture(true);});
    connect(recordBtn_,&QPushButton::clicked,this,[capture]{capture(false);});
    auto *row1 = new QHBoxLayout;
    startBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Run Recipe"), footer);
    startBtn_->setObjectName("StartRecipe");
    startBtn_->setProperty("variant", QStringLiteral("primary"));
    stopBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Stop / Abort"), footer);
    ui::styleStopButton(stopBtn_);
    row1->addWidget(startBtn_);
    row1->addWidget(stopBtn_);
    footerLayout->addLayout(row1);

    auto *row2 = new QHBoxLayout;
    pauseBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Boundary Pause"), footer);
    pauseBtn_->setProperty("variant", QStringLiteral("secondary"));
    resumeBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Verify / Resume"), footer);
    resumeBtn_->setProperty("variant", QStringLiteral("secondary"));
    row2->addWidget(pauseBtn_);
    row2->addWidget(resumeBtn_);
    auto showRecipeFields = [this, form, rotationTitle]() {
        const auto kind = static_cast<acq::ScanKind>(kindCombo_->currentData().toInt());
        const bool step = kind == acq::ScanKind::AreaStepCT;
        const bool flight=freeRunningSelected();
        form->setRowVisible(syncCombo_,kind==acq::ScanKind::AreaContinuousCT);
        form->setRowVisible(flightInfo_,step || flight);
        form->setRowVisible(areaFields_,step || flight);
        form->setRowVisible(avgSpin_, step || kind == acq::ScanKind::AreaDR);
        form->setRowVisible(spanSpin_, step || kind == acq::ScanKind::AreaContinuousCT ||
                                        kind == acq::ScanKind::LineCT);
        const bool ct=step || kind==acq::ScanKind::AreaContinuousCT || kind==acq::ScanKind::LineCT;
        form->setRowVisible(rotationTitle,ct);
        form->setRowVisible(trStart_,ct);
        form->setRowVisible(trSpeed_,ct && !flight);
        form->setRowVisible(direction_,ct);
        form->setRowVisible(discardSpin_, step);
    };
    connect(kindCombo_, &QComboBox::currentIndexChanged, this, showRecipeFields);
    connect(syncCombo_, &QComboBox::currentIndexChanged, this, showRecipeFields);
    showRecipeFields();
    footerLayout->addLayout(row2);
    outer->addWidget(footer);

    auto markDirtyAndRefresh = [this]() {
        if (exposureProfile_ &&
            (kindCombo_->currentData().toInt() != static_cast<int>(acq::ScanKind::AreaStepCT) ||
             avgSpin_->value() != exposureProfile_->averageFrames ||
             countSpin_->value() != exposureProfile_->projectionCount ||
             std::abs(spanSpin_->value() - exposureProfile_->scanSpanDeg) > 1e-6 ||
             discardSpin_->value() != exposureProfile_->discardFrames || !exposureCandidate_ ||
             std::abs(kvSpin_->value() - exposureCandidate_->voltageKv) > 1e-6 ||
             std::abs(uaSpin_->value() - exposureCandidate_->currentMicroAmp) > 1e-6)) {
            exposureProfile_.reset();
            exposureCandidate_.reset();
            const QSignalBlocker avgBlock(avgSpin_), discardBlock(discardSpin_);
            avgSpin_->setMaximum(64);
            discardSpin_->setMaximum(16);
            preflightLabel_->setToolTip(QCoreApplication::translate("CtStudio",
                "Acquisition conditions changed; run exposure optimization again."));
        }
        preflightDirty_ = true;
        refreshFromRuntime();
    };
    areaFields_->changed=markDirtyAndRefresh;
    connect(syncCombo_, &QComboBox::currentIndexChanged, this, markDirtyAndRefresh);
    connect(trStart_, &QDoubleSpinBox::valueChanged, this, markDirtyAndRefresh);
    connect(trSpeed_, &QDoubleSpinBox::valueChanged, this, markDirtyAndRefresh);
    connect(direction_, &QComboBox::currentIndexChanged, this, markDirtyAndRefresh);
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
        auto out=AppSettings::instance().captureOptions();
        out.retainStepCache = QCoreApplication::instance()->property("retainStationCache").toBool() ||
                              QCoreApplication::arguments().contains(QStringLiteral("--ct-cache"));
        out.part=partName_->text().trimmed();
        const auto recipe=buildRecipeFromUi();
        if ((recipe.kind == acq::ScanKind::AreaStepCT || recipe.freeRunningTiming) &&
            !areaFields_->confirm(recipe, runtime_->d4343())) return;
        if (!runtime_ || runtime_->devices().isSessionLocked() ||
            runtime_->devices().activePair() != recipe.pair) return;
        const bool projectOnly = recipe.freeRunningTiming.has_value() ||
                                 (recipe.kind==acq::ScanKind::AreaPreview && !recipe.savePreviewData);
        const auto res = projectOnly
            ? runtime_->acquisition().startRun(recipe,&runId)
            : runtime_->acquisition().startSavedRun(recipe,out,&runId);
        if (onStatusFeedback) {
            onStatusFeedback(
                res.ok() ? QCoreApplication::translate("CtStudio", "Started acquisition run %1")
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
                res.ok() ? QCoreApplication::translate("CtStudio", "Requested pause at safe projection/slice boundary")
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
                res.ok() ? QCoreApplication::translate("CtStudio", "Safety preflight passed; acquisition resumed")
                         : QString::fromStdString(res.error.message),
                !res.ok());
        }
        refreshFromRuntime();
    });

    connect(stopBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        (void)runtime_->acquisition().requestStopOrAbort(
            QCoreApplication::translate("CtStudio", "Operator manual stop").toStdString());
        if (onStatusFeedback) {
            onStatusFeedback(QCoreApplication::translate("CtStudio", "Safely stopping and draining acquisition data..."), false);
        }
        refreshFromRuntime();
    });

    refreshFromRuntime();
}

void ScanRecipePanel::setExposureParameters(const acq::aeos::Profile &profile,
                                           const acq::aeos::Candidate &candidate) {
    if (!runtime_ || runtime_->devices().isSessionLocked() ||
        runtime_->devices().currentRole() == acq::UserRole::Operator) return;
    exposureProfile_.reset();
    exposureCandidate_.reset();
    const QSignalBlocker bKv(kvSpin_), bUa(uaSpin_), bCount(countSpin_),
        bSpan(spanSpin_), bAvg(avgSpin_), bDiscard(discardSpin_);
    kvSpin_->setValue(candidate.voltageKv);
    uaSpin_->setValue(candidate.currentMicroAmp);
    kindCombo_->setCurrentIndex(kindCombo_->findData(static_cast<int>(acq::ScanKind::AreaStepCT)));
    countSpin_->setValue(profile.projectionCount);
    spanSpin_->setValue(profile.scanSpanDeg);
    avgSpin_->setMaximum(1024);
    avgSpin_->setValue(profile.averageFrames);
    discardSpin_->setMaximum(1024);
    discardSpin_->setValue(profile.discardFrames);
    exposureProfile_ = profile;
    exposureCandidate_ = candidate;
    preflightDirty_ = true;
    preflightLabel_->setToolTip(QCoreApplication::translate("CtStudio",
        "AEOS %1 v%2: step CT %3 projections / %4 degrees; %5 Hz / mode %6 / average %7 frames.")
        .arg(profile.id, profile.version).arg(profile.projectionCount).arg(profile.scanSpanDeg)
        .arg(profile.rateHz).arg(profile.detectorModeId).arg(profile.averageFrames));
    refreshFromRuntime();
}

void ScanRecipePanel::rememberPreview(const acq::PreviewImagePacket &packet) {
    if (runtime_ && packet.valid && packet.kind == acq::ScanKind::AreaPreview)
        areaFields_->remember(packet,runtime_->d4343().snapshot());
}

bool ScanRecipePanel::freeRunningSelected() const {
    return kindCombo_->currentData().toInt()==int(acq::ScanKind::AreaContinuousCT) &&
           syncCombo_->currentData().toInt()==int(acq::TriggerMode::FreeRunning);
}

acq::ScanRecipe ScanRecipePanel::buildRecipeFromUi(bool live) const {
    const auto selectedKind = live ? acq::ScanKind::AreaPreview : static_cast<acq::ScanKind>(kindCombo_->currentData().toInt());
    if (runtime_) {
        const bool canEdit =
            !runtime_->devices().isSessionLocked() &&
            runtime_->devices().currentRole() != acq::UserRole::Operator;
        if (!canEdit) {
            if (const auto approved = runtime_->acquisition().defaultApprovedRecipe(
                    runtime_->devices().activePair(), selectedKind)) {
                return *approved;
            }
        }
    }
    acq::ScanRecipe r;
    if (runtime_) {
        r.pair = runtime_->devices().activePair();
        const auto prof = runtime_->catalog().pairProfile(r.pair);
        r.focalSpot = prof.focalSpot;
        r.filterSlot = prof.filterSlot;
        if (acq::pairSource(r.pair) == acq::SourceId::S300 &&
            runtime_->devices().filterChanger()) {
            const auto fs = runtime_->devices().filterChanger()->snapshot();
            if (fs.connection == acq::ConnectionState::Connected &&
                fs.quality == acq::DataQuality::Fresh) {
                r.filterSlot = fs.actualSlot;
            }
        }
        r.collimatorHorizMm = prof.collimatorHorizMm;
        r.collimatorVertMm = prof.collimatorVertMm;
        r.rateHz = prof.defaultRateHz;
        if (acq::pairDetector(r.pair) == acq::DetectorId::D4343) {
            const auto ds = runtime_->d4343().snapshot();
            if (ds.connection == acq::ConnectionState::Connected) {
                r.detectorModeId = ds.selectedModeId;
                if (ds.activeConfig.rateHz > 0.0) {
                    r.rateHz = ds.activeConfig.rateHz;
                }
                for (const auto &m : ds.capabilities.modes) {
                    if (m.modeId == r.detectorModeId) {
                        if (m.maxRateHz > 0.0 && r.rateHz > m.maxRateHz) {
                            r.rateHz = m.maxRateHz;
                        }
                        if (m.minRateHz > 0.0 && r.rateHz < m.minRateHz) {
                            r.rateHz = m.minRateHz;
                        }
                        break;
                    }
                }
            }
        }
    }
    r.kind = selectedKind;
    r.name = kindCombo_->currentText().toStdString();
    r.tubeKv = kvSpin_->value();
    r.tubeMicroAmp = uaSpin_->value();
    r.frameCount = static_cast<std::uint32_t>(countSpin_->value());
    r.projectionCount = static_cast<std::uint32_t>(countSpin_->value());
    r.averageFrames = static_cast<std::uint32_t>(avgSpin_->value());
    r.scanSpanDeg = spanSpin_->value();
    r.startAngleDeg=trStart_->value();
    r.rotationDirection=direction_->currentData().toInt();
    r.continuousAngularVelDegPerSec=trSpeed_->value();
    r.discardFrames = static_cast<std::uint32_t>(discardSpin_->value());
    r.framesPerProjection = r.averageFrames;
    if (live && runtime_) {
        r.name = "Live Preview";
        r.frameCount = 0;
        r.averageFrames = r.framesPerProjection = 1;
        r.discardFrames = 0;
        if (auto *src = runtime_->devices().activeSource()) {
            const auto snap = src->snapshot();
            r.tubeKv = snap.demandKv;
            r.tubeMicroAmp = snap.demandMicroAmp;
        }
    } else if (exposureProfile_ && exposureProfile_->pair == r.pair) {
        r.rateHz = exposureProfile_->rateHz;
        r.detectorModeId = exposureProfile_->detectorModeId;
        r.focalSpot = exposureProfile_->focalSpot;
        r.filterSlot = exposureProfile_->filterSlot;
    }
    if (selectedKind == acq::ScanKind::AreaContinuousCT) {
        if (freeRunningSelected() && runtime_) runtime_->acquisition().configureFreeRunning(r);
        else r.trigger=acq::TriggerMode::ExternalHardware;
    }
    if (selectedKind==acq::ScanKind::AreaStepCT || r.freeRunningTiming) areaFields_->apply(r);
    if (runtime_ && selectedKind == acq::ScanKind::AreaStepCT)
        r.keepXRayOnBetweenSteps = runtime_->acquisition().stepBeamHoldAvailable(r);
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
    const bool locked = runtime_->devices().isSessionLocked();
    const auto role = runtime_->devices().currentRole();
    const bool canEditRecipe = !running && !locked && (role != acq::UserRole::Operator);
    if (exposureProfile_ && (locked || role == acq::UserRole::Operator ||
        exposureProfile_->pair != runtime_->devices().activePair())) {
        exposureProfile_.reset();
        exposureCandidate_.reset();
        const QSignalBlocker avgBlock(avgSpin_), discardBlock(discardSpin_);
        avgSpin_->setMaximum(64);
        discardSpin_->setMaximum(16);
        preflightLabel_->setToolTip(QCoreApplication::translate("CtStudio",
            "Acquisition conditions changed; run exposure optimization again."));
    }

    ui::setEnabledIfChanged(kindCombo_, !running && !locked);
    ui::setEnabledIfChanged(kvSpin_, canEditRecipe);
    ui::setEnabledIfChanged(uaSpin_, canEditRecipe);
    ui::setEnabledIfChanged(countSpin_, canEditRecipe);
    ui::setEnabledIfChanged(avgSpin_, canEditRecipe);
    ui::setEnabledIfChanged(spanSpin_, canEditRecipe);
    areaFields_->setEnabled(canEditRecipe);
    syncCombo_->setEnabled(canEditRecipe);
    if (freeRunningSelected()) {
        const auto plan=buildRecipeFromUi();
        const auto motion=runtime_->devices().motion()->snapshot();
        const bool simulated=motion.identity.simulated;
        auto info=(simulated ? i18n::tr("Simulation · %1 Hz · TR %2°/s. Estimated poses only.")
                             : i18n::tr("OPC UA · %1 Hz · TR %2°/s. Real motion and X-rays. Project cache only."))
            .arg(plan.rateHz,0,'g',6).arg(plan.continuousAngularVelDegPerSec,0,'g',6);
        if (!simulated && plan.freeRunningTiming && plan.freeRunningTiming->latencyNs<0)
            info+=i18n::tr(" Detector timing calibration missing.");
        const auto speedLimit=runtime_->devices().motion()->axisConfig(acq::AxisId::TR).maxVelocity;
        if (speedLimit>0 && plan.continuousAngularVelDegPerSec>speedLimit)
            info+=i18n::tr(" TR speed limit requires at least %1 projections.")
                .arg(std::ceil(plan.scanSpanDeg*plan.rateHz/speedLimit),0,'f',0);
        ui::setTextIfChanged(flightInfo_,info);
    }
    trSpeed_->setEnabled(canEditRecipe);
    trStart_->setEnabled(canEditRecipe);
    direction_->setEnabled(canEditRecipe);
    partName_->setEnabled(!running && !locked);
    const auto motion=runtime_->devices().motion()->snapshot();
    const auto geo=acq::ScanGeometry::from(motion,runtime_->d4343().snapshot());
    geometryLabel_->setVisible(runtime_->devices().activePair()==acq::PairId::P300_AREA);
    geometryLabel_->setText(geo.valid()?QStringLiteral("SOD %1 mm · SDD %2 mm\n%3× · %4 µm/px")
        .arg(geo.sod,0,'f',4).arg(geo.sdd,0,'f',4).arg(geo.sdd/geo.sod,0,'f',3)
        .arg(1000*geo.pitchX*geo.sod/geo.sdd,0,'f',2):QStringLiteral("SOD —   SDD —"));
    ui::setEnabledIfChanged(discardSpin_, canEditRecipe);

    if (!running && (locked || role == acq::UserRole::Operator)) {
        const auto selectedKind = static_cast<acq::ScanKind>(kindCombo_->currentData().toInt());
        if (const auto approved = runtime_->acquisition().defaultApprovedRecipe(
                runtime_->devices().activePair(), selectedKind)) {
            const QSignalBlocker bKv(kvSpin_), bUa(uaSpin_), bCnt(countSpin_),
                bAvg(avgSpin_), bSpan(spanSpin_), bDisc(discardSpin_);
            kvSpin_->setValue(approved->tubeKv);
            uaSpin_->setValue(approved->tubeMicroAmp);
            countSpin_->setValue(static_cast<int>(approved->frameCount));
            avgSpin_->setValue(static_cast<int>(approved->averageFrames));
            spanSpin_->setValue(approved->scanSpanDeg);
            trSpeed_->setValue(approved->continuousAngularVelDegPerSec);
            trStart_->setValue(approved->startAngleDeg);
            direction_->setCurrentIndex(approved->rotationDirection<0?1:0);
            discardSpin_->setValue(static_cast<int>(approved->discardFrames));
        }
    }

    const auto activeSum = runtime_->acquisition().activeRunSummary();
    const bool live=running && activeSum && activeSum->kind==acq::ScanKind::AreaPreview && !activeSum->counts.plannedSamples;
    const auto rec=runtime_->acquisition().previewWriter().status();
    recordBtn_->setVisible(live);
    snapshotBtn_->setVisible(live);
    snapshotBtn_->setEnabled(!rec.recording && !locked);
    recordBtn_->setEnabled(!locked || rec.recording);
    recordBtn_->setText(rec.recording?QCoreApplication::translate("CtStudio","Stop recording"):
        QCoreApplication::translate("CtStudio","Record"));
    recordLabel_->setVisible((live && rec.saved) || rec.recording || !rec.error.isEmpty());
    recordLabel_->setText(!rec.error.isEmpty()?rec.error:QStringLiteral("%1%2 · %3 MB")
        .arg(rec.recording?"● REC ":"").arg(rec.saved).arg(rec.bytes/1048576.,0,'f',1));
    recordLabel_->setToolTip(rec.directory);
    ui::setTextIfChanged(
        stateBadge_,
        activeSum.has_value()
            ? detail::panels::friendlyRunState(activeSum->state)
            : QCoreApplication::translate("CtStudio", "Idle"));

    if (running) {
        lastPreflightPassed_ = false;
        preflightDirty_ = true;
        const QString progressText =
            activeSum && activeSum->counts.plannedSamples == 0
                ? QCoreApplication::translate("CtStudio", "Live preview · %1 frames").arg(activeSum->counts.receivedSamples)
                : activeSum.has_value()
                ? QCoreApplication::translate("CtStudio", "Acquiring · %1 / %2")
                      .arg(activeSum->counts.receivedSamples)
                      .arg(activeSum->counts.plannedSamples)
                : QCoreApplication::translate("CtStudio", "Acquiring");
        ui::setTextIfChanged(preflightLabel_, progressText);
    } else {
        const auto activePair = runtime_->devices().activePair();
        const auto sysState = runtime_->devices().systemState();
        const auto pairGen = runtime_->devices().pairGeneration();
        int liveFilterSlot = -1;
        if (auto *flt = runtime_->devices().filterChanger()) {
            const auto fs = flt->snapshot();
            if (fs.connection == acq::ConnectionState::Connected &&
                fs.quality == acq::DataQuality::Fresh) {
                liveFilterSlot = fs.actualSlot;
            }
        }
        const auto profNow = runtime_->catalog().pairProfile(activePair);
        const auto calNow = runtime_->catalog().calibration(activePair, profNow.calibrationVersion);
        const int calFilterSlot = calNow ? calNow->filterSlot : -1;
        const QString key = QStringLiteral("%1|%2|%3|%4|%5|%6|%7|%8|%9|%10|%11|%12|%13|%14")
                                .arg(static_cast<int>(activePair))
                                .arg(static_cast<int>(sysState))
                                .arg(pairGen)
                                .arg(static_cast<int>(role))
                                .arg(locked ? 1 : 0)
                                .arg(kindCombo_->currentIndex())
                                .arg(kvSpin_->value(), 0, 'f', 2)
                                .arg(uaSpin_->value(), 0, 'f', 2)
                                .arg(countSpin_->value())
                                .arg(avgSpin_->value())
                                .arg(spanSpin_->value(), 0, 'f', 2)
                                .arg(discardSpin_->value())
                                .arg(liveFilterSlot)
                                .arg(calFilterSlot);
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        if (preflightDirty_ || key != lastPreflightKey_ ||
            (nowMs - lastPreflightCheckMs_) >= 1500) {
            lastPreflightKey_ = key;
            lastPreflightCheckMs_ = nowMs;
            preflightDirty_ = false;
            const auto plan = buildRecipeFromUi();
            if (plan.kind == acq::ScanKind::AreaStepCT) {
                ui::setTextIfChanged(flightInfo_,plan.keepXRayOnBetweenSteps
                    ? i18n::tr("Detector free-running · Beam stays on during indexing")
                    : i18n::tr("Detector free-running · Beam off during indexing"));
            }
            const auto pre = runtime_->acquisition().validateRecipe(plan,false);
            lastPreflightPassed_ = pre.passed;
            const double mb =
                static_cast<double>(pre.estimatedBytes) / (1024.0 * 1024.0);
            if (pre.passed) {
                QString msg =
                    QCoreApplication::translate("CtStudio", "Preflight OK · Est. %1 samples · ~%2 MB")
                        .arg(pre.estimatedSamples)
                        .arg(mb, 0, 'f', 2);
                if (!pre.warnings.empty()) {
                    QStringList warns;
                    for (const auto &w : pre.warnings) warns << QString::fromStdString(w);
                    msg += QStringLiteral(" · ") + warns.join(QCoreApplication::translate("CtStudio", "; "));
                }
                ui::setTextIfChanged(preflightLabel_, msg);
            } else {
                QStringList reasons;
                for (const auto &s : pre.blockingReasons)
                    reasons << i18n::trDynamic(QString::fromStdString(s));
                reasons.removeDuplicates();
                ui::setTextIfChanged(
                    preflightLabel_,
                    QCoreApplication::translate("CtStudio", "Blocked: %1")
                        .arg(reasons.join(QCoreApplication::translate("CtStudio", "; "))));
            }
        }
    }

    ui::setEnabledIfChanged(startBtn_, !running && lastPreflightPassed_);
    ui::setEnabledIfChanged(stopBtn_, running);
    const bool pausable = running && activeSum && (activeSum->kind == acq::ScanKind::AreaStepCT ||
                                                    activeSum->kind == acq::ScanKind::LineCT);
    pauseBtn_->setVisible(pausable && activeSum->state != acq::RunState::Paused);
    resumeBtn_->setVisible(pausable && activeSum->state == acq::RunState::Paused);
    ui::setEnabledIfChanged(pauseBtn_, running && activeSum.has_value() &&
                                           activeSum->state == acq::RunState::Running);
    ui::setEnabledIfChanged(resumeBtn_, running && activeSum.has_value() &&
                                            activeSum->state == acq::RunState::Paused);
}

// ===========================================================================
} // namespace ct
