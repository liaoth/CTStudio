#include "AppSettings.h"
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
    kindCombo_->setCurrentIndex(defaults.scanFlow);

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
    countSpin_->setValue(defaults.samples);
    avgSpin_ = new QSpinBox(card);
    avgSpin_->setRange(1, 64);
    avgSpin_->setValue(defaults.averageFrames);
    spanSpin_ = new QDoubleSpinBox(card);
    spanSpin_->setRange(10.0, 720.0);
    spanSpin_->setValue(360.0);
    spanSpin_->setSuffix(QStringLiteral("°"));
    discardSpin_ = new QSpinBox(card);
    discardSpin_->setRange(0, 16);
    discardSpin_->setValue(defaults.discardFrames);

    partName_=new QLineEdit(card);
    partName_->setMaxLength(50);
    form->addRow(QCoreApplication::translate("CtStudio","Workpiece"),partName_);
    form->addRow(QCoreApplication::translate("CtStudio", "Scan Flow"), kindCombo_);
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
    form->addRow(QCoreApplication::translate("CtStudio","TR start"),trStart_);
    form->addRow(QCoreApplication::translate("CtStudio", "Rotation Span"), spanSpin_);
    form->addRow(QCoreApplication::translate("CtStudio","TR speed"),trSpeed_);
    form->addRow(QCoreApplication::translate("CtStudio","Direction"),direction_);
    form->addRow(QCoreApplication::translate("CtStudio", "Discard Frames"), discardSpin_);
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
    auto showRecipeFields = [this, form]() {
        const auto kind = static_cast<acq::ScanKind>(kindCombo_->currentData().toInt());
        const bool step = kind == acq::ScanKind::AreaStepCT;
        form->setRowVisible(avgSpin_, step || kind == acq::ScanKind::AreaDR);
        form->setRowVisible(spanSpin_, step || kind == acq::ScanKind::AreaContinuousCT ||
                                        kind == acq::ScanKind::LineCT);
        const bool ct=step || kind==acq::ScanKind::AreaContinuousCT || kind==acq::ScanKind::LineCT;
        form->setRowVisible(trStart_,ct);
        form->setRowVisible(trSpeed_,ct);
        form->setRowVisible(direction_,ct);
        form->setRowVisible(discardSpin_, step);
    };
    connect(kindCombo_, &QComboBox::currentIndexChanged, this, showRecipeFields);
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
        out.part=partName_->text().trimmed();
        const auto recipe=buildRecipeFromUi();
        const auto res = recipe.kind==acq::ScanKind::AreaPreview && !recipe.savePreviewData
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
    const QSignalBlocker bKv(kvSpin_), bUa(uaSpin_), bKind(kindCombo_), bCount(countSpin_),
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
            const auto pre =
                runtime_->acquisition().validateRecipe(buildRecipeFromUi(), false);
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
                    reasons << QString::fromStdString(s);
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
// AlarmPanel (Section 11: Acknowledge != Hardware Reset!)
// ===========================================================================

AlarmPanel::AlarmPanel(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    ui::bindStandardLayout(layout);

    auto *topRow = new QHBoxLayout;
    countLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Active Alarms: %1").arg(0), this);
    countLabel_->setObjectName(QStringLiteral("PanelSubtitle"));
    auto *ackBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Acknowledge"), this);
    ackBtn->setProperty("variant", QStringLiteral("secondary"));
    resetBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Reset Fault"), this);
    resetBtn_->setProperty("variant", QStringLiteral("secondary"));
    auto *clearHistBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Clear Cleared History"), this);
    clearHistBtn->setProperty("variant", QStringLiteral("secondary"));
    clearHistBtn->setToolTip(QCoreApplication::translate("CtStudio", "Clears resolved alarm history only; active hardware faults remain latched (T23)"));

    topRow->addWidget(countLabel_);
    topRow->addStretch(1);
    topRow->addWidget(ackBtn);
    topRow->addWidget(resetBtn_);
    topRow->addWidget(clearHistBtn);
    layout->addLayout(topRow);

    table_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "ID"),
         QCoreApplication::translate("CtStudio", "Time"),
         QCoreApplication::translate("CtStudio", "Severity"),
         QCoreApplication::translate("CtStudio", "Device"),
         QCoreApplication::translate("CtStudio", "Count"),
         QCoreApplication::translate("CtStudio", "Status"),
         QCoreApplication::translate("CtStudio", "Alarm Details")},
        this);
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    table_->horizontalHeader()->setStretchLastSection(true);
    detail::panels::bindScaledTableColumns(table_, {56, 76, 60, 84, 52, 118}, this);
    layout->addWidget(table_, 1);

    connect(ackBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        const int row = table_->currentRow();
        if (row < 0) return;
        const auto id = table_->item(row, 0)->text().toULongLong();
        runtime_->alarms().acknowledgeAlarm(id, runtime_->devices().currentUserId());
        refreshFromRuntime();
    });

    connect(resetBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        if (opInFlight_.exchange(true, std::memory_order_acq_rel)) return;
        if (opWorker_.joinable()) {
            opWorker_.join();
        }
        ui::setEnabledIfChanged(resetBtn_, false);
        auto alive = alive_;
        acq::AcquisitionRuntime *rt = runtime_;
        opWorker_ = std::thread([this, alive, rt]() {
            const auto res = rt->devices().resetDeviceFaultsAndRecover();
            opInFlight_.store(false, std::memory_order_release);
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [this, alive, res]() {
                        if (!alive->load(std::memory_order_acquire)) return;
                        ui::setEnabledIfChanged(resetBtn_, true);
                        if (onStatusFeedback) {
                            onStatusFeedback(
                                res.ok() ? QCoreApplication::translate("CtStudio", "Hardware fault reset completed")
                                         : QString::fromStdString(res.error.message),
                                !res.ok());
                        }
                        refreshFromRuntime();
                    },
                    Qt::QueuedConnection);
            }
        });
    });

    connect(clearHistBtn, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runtime_->alarms().clearInactiveHistory();
        refreshFromRuntime();
    });

    refreshFromRuntime();
}

AlarmPanel::~AlarmPanel() {
    alive_->store(false, std::memory_order_release);
    if (opWorker_.joinable()) {
        opWorker_.join();
    }
}

void AlarmPanel::refreshFromRuntime() {
    if (!runtime_) return;
    const auto list = runtime_->alarms().alarms();
    const auto activeCnt = runtime_->alarms().activeAlarmCount();
    ui::setTextIfChanged(
        countLabel_,
        QCoreApplication::translate("CtStudio", "Active Alarms: %1 · Total History: %2")
            .arg(activeCnt)
            .arg(list.size()));

    const int n = static_cast<int>(list.size());
    if (table_->rowCount() != n) {
        table_->setRowCount(n);
    }
    for (int i = 0; i < n; ++i) {
        const auto &a = list[list.size() - 1 - static_cast<std::size_t>(i)];
        const QString sev = a.severity == acq::AlarmSeverity::Critical
                                ? QCoreApplication::translate("CtStudio", "Critical")
                                : a.severity == acq::AlarmSeverity::Error
                                      ? QCoreApplication::translate("CtStudio", "Error")
                                      : a.severity == acq::AlarmSeverity::Warning
                                            ? QCoreApplication::translate("CtStudio", "Warning")
                                            : QCoreApplication::translate("CtStudio", "Info");
        const QString state =
            QStringLiteral("%1 · %2")
                .arg(a.active ? QCoreApplication::translate("CtStudio", "Active")
                              : QCoreApplication::translate("CtStudio", "Cleared"),
                     a.acknowledged ? QCoreApplication::translate("CtStudio", "Acknowledged")
                                    : QCoreApplication::translate("CtStudio", "Unacknowledged"));
        ui::setCellTextIfChanged(table_, i, 0, QString::number(a.alarmId));
        ui::setCellTextIfChanged(table_, i, 1, detail::panels::formatEpochTime(a.lastSeen));
        ui::setCellTextIfChanged(table_, i, 2, sev);
        ui::setCellTextIfChanged(table_, i, 3, QString::fromStdString(a.deviceId));
        ui::setCellTextIfChanged(table_, i, 4, QString::number(a.occurrences));
        ui::setCellTextIfChanged(table_, i, 5, state);
        ui::setCellTextIfChanged(table_, i, 6, QString::fromStdString(a.message));
    }
}

// ===========================================================================
// TaskQueuePanel (Live Run Execution & History — No Static DEMO Rows!)
// ===========================================================================

TaskQueuePanel::TaskQueuePanel(acq::AcquisitionRuntime *runtime, QWidget *parent)
    : QWidget(parent), runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    ui::bindStandardLayout(layout);

    summaryLabel_ = new QLabel(QCoreApplication::translate("CtStudio", "Acquisition History"), this);
    summaryLabel_->setObjectName(QStringLiteral("PanelSubtitle"));
    auto *actions=new QHBoxLayout;
    actions->addWidget(summaryLabel_,1);
    auto *open=new QPushButton(QCoreApplication::translate("CtStudio","Open capture folder"),this);
    auto *recover=new QPushButton(QCoreApplication::translate("CtStudio","Retry export"),this);
    actions->addWidget(open);
    actions->addWidget(recover);
    layout->addLayout(actions);
    connect(open,&QPushButton::clicked,this,[this] {
        const auto *item=table_->item(table_->currentRow(),5);
        const auto path=item?item->data(Qt::UserRole).toString():QString();
        auto out=AppSettings::instance().captureOptions();
        if(!path.isEmpty() && QDir(path).exists()) QDesktopServices::openUrl(QUrl::fromLocalFile(path));
        else if(out.prepare()) QDesktopServices::openUrl(QUrl::fromLocalFile(out.root));
    });
    connect(recover,&QPushButton::clicked,this,[this,recover] {
        const auto out=AppSettings::instance().captureOptions();
        const auto folder=QFileDialog::getExistingDirectory(this,
            QCoreApplication::translate("CtStudio","Choose interrupted export folder"),out.root);
        if(folder.isEmpty()) return;
        recover->setEnabled(false);
        QThreadPool::globalInstance()->start([out,folder,button=QPointer<QPushButton>(recover)]{
            QString dest,error;
            try { error=acq::recoverCapture(folder,out,dest); }
            catch(...) {error=QCoreApplication::translate("CtStudio","Export failed");}
            QMetaObject::invokeMethod(QCoreApplication::instance(),[button,dest,error] {
                if(!button) return;
                button->setEnabled(true);
                if(!error.isEmpty()) QMessageBox::warning(button,button->text(),error);
                else QDesktopServices::openUrl(QUrl::fromLocalFile(dest));
            },Qt::QueuedConnection);
        });
    });

    table_ = ui::createStandardTable(
        {QCoreApplication::translate("CtStudio", "Run ID"),
         QCoreApplication::translate("CtStudio", "Pair"),
         QCoreApplication::translate("CtStudio", "Flow"),
         QCoreApplication::translate("CtStudio", "Status"),
         QCoreApplication::translate("CtStudio", "Saved / Planned"),
         QCoreApplication::translate("CtStudio", "Path / Termination Reason")},
        this);
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    table_->horizontalHeader()->setStretchLastSection(true);
    detail::panels::bindScaledTableColumns(table_, {170, 96, 126, 86, 112}, this);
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

    ui::setTextIfChanged(
        summaryLabel_,
        rows.empty()
            ? QCoreApplication::translate("CtStudio", "No acquisition runs")
            : QCoreApplication::translate("CtStudio", "%1 acquisition run(s)").arg(rows.size()));
    ui::setToolTipIfChanged(
        summaryLabel_,
        QString::fromStdWString(runtime_->acquisition().defaultProjectRoot().wstring()));

    const int n = static_cast<int>(rows.size());
    if (table_->rowCount() != n) {
        table_->setRowCount(n);
    }
    for (int i = 0; i < n; ++i) {
        const auto &r = rows[static_cast<std::size_t>(i)];
        ui::setCellTextIfChanged(table_, i, 0, QString::fromStdString(r.runId));
        ui::setCellTextIfChanged(table_, i, 1, detail::panels::friendlyPairName(r.pair));
        ui::setCellTextIfChanged(table_, i, 2, detail::panels::friendlyScanKind(r.kind));
        ui::setCellTextIfChanged(table_, i, 3, detail::panels::friendlyRunState(r.state));
        ui::setCellTextIfChanged(
            table_, i, 4,
            r.kind == acq::ScanKind::AreaPreview && !r.counts.plannedSamples
                ? QCoreApplication::translate("CtStudio", "Live preview · %1 frames").arg(r.counts.receivedSamples)
                : QStringLiteral("%1 / %2")
                .arg(r.counts.persistedSamples)
                .arg(r.counts.plannedSamples));
        const QString tail =
            r.terminationReason.empty()
                ? QString::fromStdWString(r.runDirectory.wstring())
                : QStringLiteral("%1 · %2")
                      .arg(QString::fromStdString(r.terminationReason),
                           QString::fromStdWString(r.runDirectory.wstring()));
        ui::setCellTextIfChanged(table_, i, 5, tail);
        if(auto *item=table_->item(i,5))
            item->setData(Qt::UserRole,QString::fromStdWString(r.runDirectory.wstring()));
    }
}

} // namespace ct
