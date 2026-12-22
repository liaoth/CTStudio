#include "AppSettings.h"
#include "i18n/TranslatorLoader.h"
#include "AutoExposureDialog.h"
#include "acquisition/AcquisitionRuntime.h"
#include "acquisition/AutoExposureSession.h"
#include "ui/components/ImageCanvas.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/ThemeManager.h"
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDesktopServices>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QGuiApplication>
#include <QHeaderView>
#include <QJsonDocument>
#include <QLabel>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSpinBox>
#include <QSplitter>
#include <QTableWidget>
#include <QTabWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <cmath>

namespace ct {
using namespace acq::aeos;
namespace {
QString candidateText(const std::optional<Candidate> &c) {
    return c?QStringLiteral("%1 kV / %2 μA / %3 W%4").arg(c->voltageKv).arg(c->currentMicroAmp).arg(c->powerW,0,'f',2)
        .arg(c->verified?ct::i18n::tr(" (Verified)"):ct::i18n::tr(" (Unverified — apply blocked)")):ct::i18n::tr("Undetermined");
}
QString proofText(Proof p) {
    if(p==Proof::ExhaustiveOnConfiguredGrid) return ct::i18n::tr("Covered within profile discrete grid");
    if(p==Proof::LowestVerified) return ct::i18n::tr("Minimum verified; limited coverage");
    return ct::i18n::tr("Evidence not established");
}
}
AutoExposureDialog::AutoExposureDialog(acq::AcquisitionRuntime *rt,QWidget *parent):QDialog(parent),runtime_(rt) {
    setWindowTitle(ct::i18n::tr("AEOS Auto Exposure Optimization"));setObjectName("AutoExposureDialog");
    setWindowFlag(Qt::WindowMinMaxButtonsHint,true);
    auto *root=new QVBoxLayout(this);ui::bindStandardLayout(root);
    root->addWidget(ui::buildPanelHeader(ct::i18n::tr("Auto Exposure Optimization"),ct::i18n::tr("Quality-first · Lowest verified tube power · Lowest valid kV reported separately"),nullptr,&environmentBadge_,this));
    if(!runtime_) {
        environmentBadge_->setText(ct::i18n::tr("Runtime unavailable"));
        return;
    }
    auto *split=new QSplitter(this);root->addWidget(split,1);
    auto *settings=new QWidget(split);auto *left=new QVBoxLayout(settings);ui::bindStandardLayout(left);
    auto *form=new QFormLayout;ui::bindStandardLayout(form,false);form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::WrapAllRows);
    mode_=new QComboBox;mode_->setObjectName("aeosMode");mode_->addItems({ct::i18n::tr("Semi-automatic · Manual positioning & ROI selection"),ct::i18n::tr("Automatic · System sampling & detection")});
    mode_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    profile_=new QComboBox;profile_->setObjectName("aeosProfile");profile_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    search_=new QComboBox;search_->addItems({ct::i18n::tr("Quick search"),ct::i18n::tr("Complete search (discrete grid)")});
    voltage_=new QDoubleSpinBox;voltage_->setRange(1,1000);voltage_->setValue(200);voltage_->setSuffix(" kV");
    budget_=new QSpinBox;budget_->setRange(1,86400);budget_->setValue(180);budget_->setSuffix(ct::i18n::tr(" s"));
    form->addRow(ct::i18n::tr("Mode"),mode_);form->addRow(ct::i18n::tr("Process Profile"),profile_);form->addRow(ct::i18n::tr("Search"),search_);
    form->addRow(ct::i18n::tr("Initial kV"),voltage_);form->addRow(ct::i18n::tr("Search Budget"),budget_);left->addLayout(form);
    profileInfo_=new QLabel;profileInfo_->setWordWrap(true);left->addWidget(profileInfo_);
    import_=new QPushButton(ct::i18n::tr("Import Profile..."));left->addWidget(import_);
    prepare_=new QPushButton(ct::i18n::tr("Prepare Reference Frame"));prepare_->setObjectName("aeosPrepare");left->addWidget(prepare_);
    left->addWidget(ui::createDividerLine());
    auto *angleForm=new QFormLayout;ui::bindStandardLayout(angleForm,false);
    angleForm->setRowWrapPolicy(QFormLayout::WrapAllRows);
    angle_=new QDoubleSpinBox;angle_->setRange(-36000,36000);angle_->setDecimals(3);angle_->setSuffix(QStringLiteral(" °"));
    angleForm->addRow(ct::i18n::tr("Manual Target Angle"),angle_);left->addLayout(angleForm);
    move_=new QPushButton(ct::i18n::tr("Beam-Off Reposition\nand Recapture"));left->addWidget(move_);
    refreeze_=new QPushButton(ct::i18n::tr("Recapture at Current Position"));left->addWidget(refreeze_);
    stationary_=new QCheckBox(ct::i18n::tr("Specimen and stage secured"));left->addWidget(stationary_);
    auto *roiRow=new QHBoxLayout;ui::bindStandardLayout(roiRow,false);
    air_=new QPushButton(ct::i18n::tr("Air (B)"));object_=new QPushButton(ct::i18n::tr("Object (O)"));air_->setToolTip(ct::i18n::tr("Draw ROI over unobstructed air background"));object_->setToolTip(ct::i18n::tr("Draw ROI over thickest/hardest-to-penetrate specimen region"));roiRow->addWidget(air_);roiRow->addWidget(object_);left->addLayout(roiRow);
    regionInfo_=new QLabel(ct::i18n::tr("Select regions on the frozen raw frame, avoiding edges and bad pixels."));regionInfo_->setWordWrap(true);left->addWidget(regionInfo_);
    commit_=new QPushButton(ct::i18n::tr("Confirm Both ROIs"));commit_->setObjectName("aeosCommitRegions");left->addWidget(commit_);
    left->addWidget(ui::createDividerLine());
    position_=new QComboBox;position_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);left->addWidget(position_);
    append_=new QPushButton(ct::i18n::tr("Add Verification Position"));verify_=new QPushButton(ct::i18n::tr("Verify Selected Position\n(Manually Positioned)"));left->addWidget(append_);left->addWidget(verify_);
    unchanged_=new QCheckBox(ct::i18n::tr("Confirm specimen, geometry\nand setup unchanged"));left->addWidget(unchanged_);
    apply_=new QPushButton(ct::i18n::tr("Apply Exposure and\nStep CT Config"));apply_->setObjectName("aeosApply");left->addWidget(apply_);left->addStretch();
    auto *scroll=ui::wrapScrollableBody(settings,split);split->addWidget(scroll);
    tabs_=new QTabWidget(split);split->addWidget(tabs_);split->setStretchFactor(0,0);split->setStretchFactor(1,1);
    auto *preview=new QWidget;auto *pv=new QVBoxLayout(preview);ui::bindStandardLayout(pv);
    auto *hint=new QLabel(ct::i18n::tr("Frozen reference projection · ROI bound to raw pixels; wheel zoom, pan & W/L do not alter measurements"));hint->setWordWrap(true);pv->addWidget(hint);
    auto *viewTools=new QHBoxLayout;ui::bindStandardLayout(viewTools,false);
    auto *pan=new QPushButton(ct::i18n::tr("Pan"));auto *window=new QPushButton(ct::i18n::tr("Auto W/L"));viewTools->addWidget(pan);viewTools->addWidget(window);viewTools->addStretch();pv->addLayout(viewTools);
    canvas_=new ImageCanvas;canvas_->setObjectName("aeosCanvas");canvas_->setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Expanding);pv->addWidget(canvas_,1);
    tabs_->addTab(preview,ct::i18n::tr("Prepare and Regions"));
    auto *result=new QWidget;auto *rv=new QVBoxLayout(result);ui::bindStandardLayout(rv);
    summary_=new QLabel(ct::i18n::tr("No results yet. Simulated profiles are for software verification only."));summary_->setWordWrap(true);summary_->setTextInteractionFlags(Qt::TextSelectableByMouse);rv->addWidget(summary_);
    metrics_=ui::createStandardTable({ct::i18n::tr("Position"),"kV","μA",ct::i18n::tr("Transmission / Lower Bound"),ct::i18n::tr("CT SNR Bound*"),ct::i18n::tr("CT CNR Bound*"),ct::i18n::tr("Contrast Bound*"),ct::i18n::tr("Resolution Upper Bound μm*"),ct::i18n::tr("Measured Verdict")},result);
    metrics_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);rv->addWidget(metrics_,1);
    auto *modelHint=new QLabel(ct::i18n::tr("* Derived from an independently validated reconstruction process model. Air-object contrast is not defect CNR; transmission and saturation are measured on raw projections."));modelHint->setWordWrap(true);rv->addWidget(modelHint);
    tabs_->addTab(result,ct::i18n::tr("Quality and Results"));
    auto *reportPage=new QWidget;auto *rl=new QVBoxLayout(reportPage);ui::bindStandardLayout(rl);report_=new QPlainTextEdit;report_->setReadOnly(true);rl->addWidget(report_,1);
    auto *open=new QPushButton(ct::i18n::tr("Open Evidence Folder"));rl->addWidget(open);tabs_->addTab(reportPage,ct::i18n::tr("Report and Coverage"));
    status_=new QLabel(ct::i18n::tr("Select a process profile and prepare."));status_->setWordWrap(true);status_->setObjectName("aeosStatus");root->addWidget(status_);
    progress_=new QProgressBar;progress_->setRange(0,100);root->addWidget(progress_);
    auto *bottom=new QHBoxLayout;ui::bindStandardLayout(bottom,false);bottom->addStretch();start_=new QPushButton(ct::i18n::tr("Start Joint Optimization"));start_->setObjectName("aeosStart");
    auto *cancel=new QPushButton(ct::i18n::tr("Cancel / Safe Stop"));ui::styleStopButton(cancel);auto *close=new QPushButton(ct::i18n::tr("Close"));bottom->addWidget(start_);bottom->addWidget(cancel);bottom->addWidget(close);root->addLayout(bottom);
    connect(prepare_,&QPushButton::clicked,this,[this]{prepare();});connect(append_,&QPushButton::clicked,this,[this]{prepare(true);});
    connect(refreeze_,&QPushButton::clicked,this,[this]{feedback(runtime_->acquisition().autoExposure().refreshPreparation());});
    connect(move_,&QPushButton::clicked,this,[this]{feedback(runtime_->acquisition().autoExposure().movePreparation(angle_->value()));});
    air_->setObjectName("aeosAir");object_->setObjectName("aeosObject");stationary_->setObjectName("aeosStationary");
    connect(air_,&QPushButton::clicked,this,[this]{roiDirty_=true;start_->setEnabled(false);selecting_=1;canvas_->setToolMode(ImageCanvas::ToolMode::Rectangle);regionInfo_->setText(ct::i18n::tr("Please select an unobstructed air region B."));});
    connect(object_,&QPushButton::clicked,this,[this]{roiDirty_=true;start_->setEnabled(false);selecting_=2;canvas_->setToolMode(ImageCanvas::ToolMode::Rectangle);regionInfo_->setText(ct::i18n::tr("Please select an object region O containing the hardest-to-penetrate area."));});
    connect(stationary_,&QCheckBox::toggled,this,[this]{roiDirty_=true;start_->setEnabled(false);});
    connect(commit_,&QPushButton::clicked,this,[this]{commitRegions();});
    connect(start_,&QPushButton::clicked,this,[this]{feedback(runtime_->acquisition().autoExposure().start());});
    connect(cancel,&QPushButton::clicked,this,[this]{runtime_->acquisition().autoExposure().cancel();});connect(close,&QPushButton::clicked,this,&QWidget::close);
    connect(verify_,&QPushButton::clicked,this,[this]{feedback(runtime_->acquisition().autoExposure().verifyPosition(position_->currentData().toString(),stationary_->isChecked()));});
    connect(apply_,&QPushButton::clicked,this,[this]{const auto r=runtime_->acquisition().autoExposure().applyRecommendation(unchanged_->isChecked());pendingApply_=r.ok();feedback(r);});
    connect(pan,&QPushButton::clicked,this,[this]{selecting_=0;canvas_->setToolMode(ImageCanvas::ToolMode::Pan);});
    connect(window,&QPushButton::clicked,canvas_,[this]{canvas_->autoWindowLevelMinMax();});
    connect(open,&QPushButton::clicked,this,[this]{const auto dir=runtime_->acquisition().autoExposure().snapshot().result.reportDirectory;if(!dir.isEmpty())QDesktopServices::openUrl(QUrl::fromLocalFile(dir));});
    connect(import_,&QPushButton::clicked,this,[this]{
        const auto file=QFileDialog::getOpenFileName(this,ct::i18n::tr("Import Process Profile"),{},"AEOS JSON (*.json)");if(file.isEmpty())return;
        QString id;const auto r=runtime_->catalog().importAutoExposureProfile(file,&id);feedback(r);if(r.ok()){profiles();profile_->setCurrentIndex(profile_->findData(id));}
    });
    connect(profile_,&QComboBox::currentIndexChanged,this,[this]{
        const auto p=runtime_->catalog().autoExposureProfile(profile_->currentData().toString());
        profileInfo_->setText(p?ct::i18n::tr("%1 · v%2\nFixed %3 Hz / Avg %4 frames / Filter %5\nStep CT: %6 projections / %7°\nValid until %8")
            .arg(p->simulationOnly?ct::i18n::tr("Simulated profile — not for real hardware"):ct::i18n::tr("Real hardware calibrated profile"),p->version)
            .arg(p->rateHz).arg(p->averageFrames).arg(p->filterSlot).arg(p->projectionCount).arg(p->scanSpanDeg).arg(p->expiresUtc.left(10)):ct::i18n::tr("No profile available for active device pair"));
        profileInfo_->setToolTip(p?ct::i18n::tr("Step CT: %1 projections / %2°\nGeometry: %3\nReconstruction protocol: %4\nVerification evidence: %5").arg(p->projectionCount).arg(p->scanSpanDeg).arg(p->geometryVersion,p->reconstructionProtocol,p->validationEvidence):QString{});
    });
    canvas_->onMeasurementCommitted=[this](proc::MeasurementItem item){
        if(!selecting_||item.points.size()<2)return;
        const QRectF rect=QRectF(item.points.front(),item.points.back()).normalized();
        Rect r{static_cast<int>(std::floor(rect.x())),static_cast<int>(std::floor(rect.y())),static_cast<int>(std::ceil(rect.right()))-static_cast<int>(std::floor(rect.x())),static_cast<int>(std::ceil(rect.bottom()))-static_cast<int>(std::floor(rect.y()))};
        if(selecting_==1)draft_.air=r;else draft_.object=r;drawRegions();selecting_=0;canvas_->setToolMode(ImageCanvas::ToolMode::Pan);
    };
    canvas_->onFormatMeasurementCallout=[](const proc::MeasurementItem &item){return item.label;};
    canvas_->onMeasurementModified=[this](proc::MeasurementItem,proc::MeasurementItem){drawRegions();}; // edits require explicit reselect and commit
    const auto fitSettings=[settings,scroll]{settings->layout()->invalidate();settings->layout()->activate();scroll->setMinimumWidth(settings->minimumSizeHint().width()+scroll->verticalScrollBar()->sizeHint().width()+scroll->frameWidth()*2);};
    connect(&theme::Events::instance(),&theme::Events::changed,this,[form,angleForm,scroll,fitSettings]{form->setRowWrapPolicy(QFormLayout::WrapAllRows);angleForm->setRowWrapPolicy(QFormLayout::WrapAllRows);QTimer::singleShot(0,scroll,fitSettings);});
    const auto defaults = AppSettings::instance().acquisitionDefaults();
    mode_->setCurrentIndex(defaults.aeosMode);
    search_->setCurrentIndex(defaults.aeosSearch);
    budget_->setValue(defaults.aeosBudgetSeconds);
    refreshFromRuntime();
    fitSettings();
    const auto available=QGuiApplication::primaryScreen()->availableGeometry();resize(available.width()*4/5,available.height()*4/5);
}
void AutoExposureDialog::profiles() {
    if(!runtime_) return;
    const auto old=profile_->currentData();profile_->clear();for(const auto &p:runtime_->catalog().autoExposureProfiles(runtime_->devices().activePair()))profile_->addItem(p.id,p.id);
    int at=profile_->findData(old);
    if(at<0) {
        const auto key=QString::number(static_cast<int>(runtime_->devices().activePair()));
        at=profile_->findData(AppSettings::instance().acquisitionDefaults().aeosProfiles.value(key).toString());
    }
    if(at>=0)profile_->setCurrentIndex(at);
}
void AutoExposureDialog::feedback(const acq::CommandResult &r){if(!r.ok())status_->setText(QString::fromStdString(r.error.message));}
void AutoExposureDialog::prepare(bool append) {
    if(!runtime_) return;
    Request r;r.mode=mode_->currentIndex()?Mode::Automatic:Mode::SemiAutomatic;r.profileId=profile_->currentData().toString();r.initialVoltageKv=voltage_->value();
    r.search=search_->currentIndex()?Search::Complete:Search::Quick;r.budget=std::chrono::seconds(budget_->value());
    stationary_->setChecked(false);unchanged_->setChecked(false);feedback(runtime_->acquisition().autoExposure().prepare(r,append));
}
void AutoExposureDialog::commitRegions(){if(!runtime_) return;draft_.userConfirmedStationary=stationary_->isChecked();if(!draft_.version)draft_.version=1;const auto r=runtime_->acquisition().autoExposure().setRegions(draft_);roiDirty_=!r.ok();feedback(r);refreshFromRuntime();}
void AutoExposureDialog::drawRegions(){
    std::vector<proc::MeasurementItem> items;
    for(const auto &[rect,name]:{std::pair{draft_.air,ct::i18n::tr("Air (B)")},std::pair{draft_.object,ct::i18n::tr("Object (O)")}}) {
        if(rect.width<=0||rect.height<=0)continue;proc::MeasurementItem m;m.id=canvas_->allocateMeasurementId();m.kind=proc::MeasurementKind::Rectangle;m.label=name;
        m.points={QPointF(rect.x,rect.y),QPointF(rect.x+rect.width,rect.y+rect.height)};items.push_back(m);
    }
    canvas_->setMeasurementsDirect(std::move(items));regionInfo_->setText(ct::i18n::tr("B: (%1,%2) %3×%4; O: (%5,%6) %7×%8 px\nRe-confirm ROIs after any change.").arg(draft_.air.x).arg(draft_.air.y).arg(draft_.air.width).arg(draft_.air.height).arg(draft_.object.x).arg(draft_.object.y).arg(draft_.object.width).arg(draft_.object.height));
}
void AutoExposureDialog::refreshFromRuntime(){
    if(!runtime_) return;
    auto &devices=runtime_->devices();
    auto *source=devices.activeSource();
    auto *detector=devices.activeDetector();
    const auto src=source ? source->snapshot() : acq::SourceSnapshot{};
    const bool connected=source && detector && src.connection==acq::ConnectionState::Connected
        && detector->snapshot().connection==acq::ConnectionState::Connected;
    const auto generation=devices.pairGeneration();
    const int environment=!connected ? 0 : (src.identity.simulated ? 1 : 2);
    const bool changed=pairGeneration_!=generation || environment_!=environment;
    if(changed) {
        pairGeneration_=generation;
        environment_=environment;
        profiles();
        environmentBadge_->setText(!connected ? ct::i18n::tr("Device disconnected") :
            src.identity.simulated ? ct::i18n::tr("Simulated") : ct::i18n::tr("Real HW / Pending process qualification"));
        unchanged_->setChecked(false);
        stationary_->setChecked(false);
        pendingApply_=false;
    }
    const bool canControl = connected && !runtime_->devices().isSessionLocked() &&
        runtime_->devices().currentRole() != acq::UserRole::Operator;
    const auto s=runtime_->acquisition().autoExposure().snapshot();
    if(!changed && revision_==s.revision && accessState_ == static_cast<int>(canControl))return;
    revision_=s.revision;accessState_=static_cast<int>(canControl);
    if(s.request){const auto &r=*s.request;mode_->setCurrentIndex(r.mode==Mode::Automatic?1:0);search_->setCurrentIndex(r.search==Search::Complete?1:0);
        const int p=profile_->findData(r.profileId);if(p>=0)profile_->setCurrentIndex(p);voltage_->setValue(r.initialVoltageKv);budget_->setValue(static_cast<int>((r.budget.count()+999)/1000));}
    status_->setText(stateText(s.state)+QStringLiteral(" · ")+s.message);progress_->setValue(s.progress);

    const bool ready=!s.working&&s.state==State::Ready;const bool semi=mode_->currentIndex()==0;
    for(auto *w:std::initializer_list<QWidget *>{mode_,profile_,search_,voltage_,budget_,import_})w->setEnabled(!s.working&&!runtime_->acquisition().autoExposure().active());
    prepare_->setEnabled(!s.working);start_->setEnabled(ready&&(!semi||!roiDirty_));refreeze_->setEnabled(ready);move_->setEnabled(ready&&semi);angle_->setEnabled(ready&&semi);
    for(auto *w:std::initializer_list<QWidget *>{air_,object_,commit_})w->setEnabled(ready&&semi);
    stationary_->setEnabled(!s.working&&semi);canvas_->setEnabled(ready);append_->setEnabled(!s.working&&semi&&!s.positions.empty()&&s.state!=State::Ready);
    verify_->setEnabled(!s.working&&semi&&s.result.recommended.has_value());apply_->setEnabled(!s.working&&s.state==State::Completed&&s.result.recommended&&s.result.recommended->verified);
    if (!canControl) {
        for (auto *widget : std::initializer_list<QWidget *>{mode_, profile_, search_, voltage_,
             budget_, import_, prepare_, start_, refreeze_, move_, angle_, air_, object_, commit_,
             stationary_, canvas_, append_, verify_, apply_}) widget->setEnabled(false);
        status_->setText(ct::i18n::tr("Only an unlocked Engineer or Admin can run auto exposure optimization; Stop is always available."));
    }
    if(s.referenceFrame&&s.referenceFrame->identity.acquisitionEpoch!=epoch_){
        const auto &f=*s.referenceFrame;epoch_=f.identity.acquisitionEpoch;roiDirty_=true;draft_={};draft_.frameEpoch=epoch_;
        // Semi-automatic users must explicitly draw both rectangles; auto-detection is not implicit approval.
        if(!semi&&s.suggestedRegions)draft_=*s.suggestedRegions;
        canvas_->updateLiveMono16Frame(f.width,f.height,f.pixels->data(),f.validBits);canvas_->autoWindowLevelMinMax();drawRegions();stationary_->setChecked(false);
    }
    const auto selection=position_->currentData();position_->clear();for(const auto &p:s.positions)position_->addItem(p.id+QStringLiteral(" · ")+(p.actualAngleDeg?QString::number(*p.actualAngleDeg,'f',3)+QStringLiteral("°"):ct::i18n::tr("User-confirmed position (angle unmeasured)"))+(p.verified?ct::i18n::tr(" · Verified"):ct::i18n::tr(" · Pending verification")),p.id);
    const int at=position_->findData(selection);if(at>=0)position_->setCurrentIndex(at);
    summary_->setText(ct::i18n::tr("%1\nRecommended low-power pair: %2\nPower proof: %3\nLowest valid kV: %4\nVoltage proof: %5\nCovered %6 positions, searched %7 voltages.\n%8")
        .arg(s.result.simulationOnly?ct::i18n::tr("Simulated data / Software verification only"):ct::i18n::tr("Real hardware data / Constrained by process profile"),candidateText(s.result.recommended),proofText(s.result.powerProof),candidateText(s.result.minimumVoltage),proofText(s.result.voltageProof))
        .arg(s.positions.size()).arg(s.result.searchedVoltages.size()).arg(s.result.scope));
    const auto &measurements=s.result.measurements;metrics_->setRowCount(static_cast<int>(measurements.size()));int row=0;
    for(const auto &m:measurements){const auto &v=m.metrics;const QStringList cells{m.positionId,QString::number(v.voltageKv),QString::number(v.currentMicroAmp),QString::number(v.minTransmission,'f',4)+" / "+QString::number(v.minTransmissionLower,'f',4),QString::number(v.predictedCtSnrLower,'f',2),QString::number(v.predictedCtCnrLower,'f',2),QString::number(v.predictedContrastLower,'f',4),QString::number(v.resolutionUmUpper,'f',1),v.qualityPassed?ct::i18n::tr("Pass"):v.reason};for(int col=0;col<cells.size();++col)ui::setCellTextIfChanged(metrics_,row,col,cells[col]);++row;}
    report_->setPlainText(QString::fromUtf8(QJsonDocument(resultJson(s.result)).toJson(QJsonDocument::Indented)));
    if(pendingApply_&&!s.working){pendingApply_=false;if(s.state==State::Completed&&s.parametersApplied&&s.result.recommended&&onParametersApplied){
        const auto p=runtime_->catalog().autoExposureProfile(s.result.profileId);
        if(p&&p->digest==s.result.profileDigest)onParametersApplied(*p,*s.result.recommended);
        else{apply_->setEnabled(false);status_->setText(ct::i18n::tr("Process profile changed; scan recipe was not synced. Please re-run optimization."));}
    }}
}
void AutoExposureDialog::closeEvent(QCloseEvent *e){if(runtime_ && runtime_->acquisition().autoExposure().active()){runtime_->acquisition().autoExposure().cancel(ct::i18n::tr("User closed optimization window"));status_->setText(ct::i18n::tr("Stopping safely; please wait for confirmation before closing."));e->ignore();return;}QDialog::closeEvent(e);}
}
