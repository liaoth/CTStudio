#include "AppSettings.h"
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
        .arg(c->verified?QStringLiteral("（已复核）"):QStringLiteral("（待复核，禁止应用）")):QStringLiteral("未确定");
}
QString proofText(Proof p) {
    if(p==Proof::ExhaustiveOnConfiguredGrid) return QStringLiteral("档案离散网格内已覆盖");
    if(p==Proof::LowestVerified) return QStringLiteral("最低已验证；覆盖有限");
    return QStringLiteral("证据未建立");
}
}
AutoExposureDialog::AutoExposureDialog(acq::AcquisitionRuntime *rt,QWidget *parent):QDialog(parent),runtime_(rt) {
    setWindowTitle(QStringLiteral("AEOS 曝光寻优"));setObjectName("AutoExposureDialog");
    setWindowFlag(Qt::WindowMinMaxButtonsHint,true);
    auto *root=new QVBoxLayout(this);ui::bindStandardLayout(root);
    root->addWidget(ui::buildPanelHeader(QStringLiteral("曝光寻优"),QStringLiteral("质量约束优先 · 最低已验证管功率 · 最低有效电压单独报告"),nullptr,&environmentBadge_,this));
    if(!runtime_) {
        environmentBadge_->setText(QStringLiteral("运行环境不可用"));
        return;
    }
    auto *split=new QSplitter(this);root->addWidget(split,1);
    auto *settings=new QWidget(split);auto *left=new QVBoxLayout(settings);ui::bindStandardLayout(left);
    auto *form=new QFormLayout;ui::bindStandardLayout(form,false);form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::WrapAllRows);
    mode_=new QComboBox;mode_->setObjectName("aeosMode");mode_->addItems({QStringLiteral("半自动 · 人工定位与框选"),QStringLiteral("自动 · 系统采样与识别")});
    mode_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    profile_=new QComboBox;profile_->setObjectName("aeosProfile");profile_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    search_=new QComboBox;search_->addItems({QStringLiteral("快速搜索"),QStringLiteral("完整搜索（离散网格）")});
    voltage_=new QDoubleSpinBox;voltage_->setRange(1,1000);voltage_->setValue(200);voltage_->setSuffix(" kV");
    budget_=new QSpinBox;budget_->setRange(1,86400);budget_->setValue(180);budget_->setSuffix(QStringLiteral(" 秒"));
    form->addRow(QStringLiteral("模式"),mode_);form->addRow(QStringLiteral("工艺档案"),profile_);form->addRow(QStringLiteral("搜索"),search_);
    form->addRow(QStringLiteral("初始电压"),voltage_);form->addRow(QStringLiteral("搜索预算"),budget_);left->addLayout(form);
    profileInfo_=new QLabel;profileInfo_->setWordWrap(true);left->addWidget(profileInfo_);
    import_=new QPushButton(QStringLiteral("导入工艺档案…"));left->addWidget(import_);
    prepare_=new QPushButton(QStringLiteral("准备参考帧"));prepare_->setObjectName("aeosPrepare");left->addWidget(prepare_);
    left->addWidget(ui::createDividerLine());
    auto *angleForm=new QFormLayout;ui::bindStandardLayout(angleForm,false);
    angleForm->setRowWrapPolicy(QFormLayout::WrapAllRows);
    angle_=new QDoubleSpinBox;angle_->setRange(-36000,36000);angle_->setDecimals(3);angle_->setSuffix(QStringLiteral(" °"));
    angleForm->addRow(QStringLiteral("人工目标角度"),angle_);left->addLayout(angleForm);
    move_=new QPushButton(QStringLiteral("关束定位后\n重新取帧"));left->addWidget(move_);
    refreeze_=new QPushButton(QStringLiteral("当前位置重新取帧"));left->addWidget(refreeze_);
    stationary_=new QCheckBox(QStringLiteral("已固定工件和机构"));left->addWidget(stationary_);
    auto *roiRow=new QHBoxLayout;ui::bindStandardLayout(roiRow,false);
    air_=new QPushButton(QStringLiteral("空气 B"));object_=new QPushButton(QStringLiteral("工件 O"));air_->setToolTip(QStringLiteral("在图中框选无遮挡空气背景"));object_->setToolTip(QStringLiteral("在图中框选最难穿透工件区域"));roiRow->addWidget(air_);roiRow->addWidget(object_);left->addLayout(roiRow);
    regionInfo_=new QLabel(QStringLiteral("在冻结原始帧中框选，避开边缘和坏点。"));regionInfo_->setWordWrap(true);left->addWidget(regionInfo_);
    commit_=new QPushButton(QStringLiteral("确认两个 ROI"));commit_->setObjectName("aeosCommitRegions");left->addWidget(commit_);
    left->addWidget(ui::createDividerLine());
    position_=new QComboBox;position_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);left->addWidget(position_);
    append_=new QPushButton(QStringLiteral("追加验证位置"));verify_=new QPushButton(QStringLiteral("复核所选位置\n（已人工定位）"));left->addWidget(append_);left->addWidget(verify_);
    unchanged_=new QCheckBox(QStringLiteral("确认工件、几何与\n配置未改变"));left->addWidget(unchanged_);
    apply_=new QPushButton(QStringLiteral("应用曝光与\n步进 CT 配置"));apply_->setObjectName("aeosApply");left->addWidget(apply_);left->addStretch();
    auto *scroll=ui::wrapScrollableBody(settings,split);split->addWidget(scroll);
    tabs_=new QTabWidget(split);split->addWidget(tabs_);split->setStretchFactor(0,0);split->setStretchFactor(1,1);
    auto *preview=new QWidget;auto *pv=new QVBoxLayout(preview);ui::bindStandardLayout(pv);
    auto *hint=new QLabel(QStringLiteral("冻结参考投影 · 矩形坐标绑定原始像素；滚轮缩放，平移与窗宽窗位不改变测量数据"));hint->setWordWrap(true);pv->addWidget(hint);
    auto *viewTools=new QHBoxLayout;ui::bindStandardLayout(viewTools,false);
    auto *pan=new QPushButton(QStringLiteral("平移"));auto *window=new QPushButton(QStringLiteral("自动窗宽窗位"));viewTools->addWidget(pan);viewTools->addWidget(window);viewTools->addStretch();pv->addLayout(viewTools);
    canvas_=new ImageCanvas;canvas_->setObjectName("aeosCanvas");canvas_->setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Expanding);pv->addWidget(canvas_,1);
    tabs_->addTab(preview,QStringLiteral("准备与选区"));
    auto *result=new QWidget;auto *rv=new QVBoxLayout(result);ui::bindStandardLayout(rv);
    summary_=new QLabel(QStringLiteral("结果尚未建立。模拟档案仅用于软件验证。"));summary_->setWordWrap(true);summary_->setTextInteractionFlags(Qt::TextSelectableByMouse);rv->addWidget(summary_);
    metrics_=ui::createStandardTable({QStringLiteral("位置"),"kV","μA",QStringLiteral("透射率 / 下界"),QStringLiteral("CT SNR 下界*"),QStringLiteral("CT CNR 下界*"),QStringLiteral("对比度下界*"),QStringLiteral("分辨率上界 μm*"),QStringLiteral("实测结论")},result);
    metrics_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);rv->addWidget(metrics_,1);
    auto *modelHint=new QLabel(QStringLiteral("* 来自独立重建验证的工艺模型。空气—工件投影对比不作为缺陷 CNR；透射率与饱和由原始投影实测。"));modelHint->setWordWrap(true);rv->addWidget(modelHint);
    tabs_->addTab(result,QStringLiteral("质量与结果"));
    auto *reportPage=new QWidget;auto *rl=new QVBoxLayout(reportPage);ui::bindStandardLayout(rl);report_=new QPlainTextEdit;report_->setReadOnly(true);rl->addWidget(report_,1);
    auto *open=new QPushButton(QStringLiteral("打开证据目录"));rl->addWidget(open);tabs_->addTab(reportPage,QStringLiteral("报告与覆盖"));
    status_=new QLabel(QStringLiteral("请选择工艺档案并准备。"));status_->setWordWrap(true);status_->setObjectName("aeosStatus");root->addWidget(status_);
    progress_=new QProgressBar;progress_->setRange(0,100);root->addWidget(progress_);
    auto *bottom=new QHBoxLayout;ui::bindStandardLayout(bottom,false);bottom->addStretch();start_=new QPushButton(QStringLiteral("开始联合寻优"));start_->setObjectName("aeosStart");
    auto *cancel=new QPushButton(QStringLiteral("取消 / 安全停止"));ui::styleStopButton(cancel);auto *close=new QPushButton(QStringLiteral("关闭"));bottom->addWidget(start_);bottom->addWidget(cancel);bottom->addWidget(close);root->addLayout(bottom);
    connect(prepare_,&QPushButton::clicked,this,[this]{prepare();});connect(append_,&QPushButton::clicked,this,[this]{prepare(true);});
    connect(refreeze_,&QPushButton::clicked,this,[this]{feedback(runtime_->acquisition().autoExposure().refreshPreparation());});
    connect(move_,&QPushButton::clicked,this,[this]{feedback(runtime_->acquisition().autoExposure().movePreparation(angle_->value()));});
    air_->setObjectName("aeosAir");object_->setObjectName("aeosObject");stationary_->setObjectName("aeosStationary");
    connect(air_,&QPushButton::clicked,this,[this]{roiDirty_=true;start_->setEnabled(false);selecting_=1;canvas_->setToolMode(ImageCanvas::ToolMode::Rectangle);regionInfo_->setText(QStringLiteral("请框选无遮挡空气区 B。"));});
    connect(object_,&QPushButton::clicked,this,[this]{roiDirty_=true;start_->setEnabled(false);selecting_=2;canvas_->setToolMode(ImageCanvas::ToolMode::Rectangle);regionInfo_->setText(QStringLiteral("请框选包含最难穿透局部的工件区 O。"));});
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
        const auto file=QFileDialog::getOpenFileName(this,QStringLiteral("导入工艺档案"),{},"AEOS JSON (*.json)");if(file.isEmpty())return;
        QString id;const auto r=runtime_->catalog().importAutoExposureProfile(file,&id);feedback(r);if(r.ok()){profiles();profile_->setCurrentIndex(profile_->findData(id));}
    });
    connect(profile_,&QComboBox::currentIndexChanged,this,[this]{
        const auto p=runtime_->catalog().autoExposureProfile(profile_->currentData().toString());
        profileInfo_->setText(p?QStringLiteral("%1 · v%2\n固定 %3 Hz / 平均 %4 帧 / 滤片 %5\n步进 CT：%6 投影 / %7°\n有效至 %8")
            .arg(p->simulationOnly?QStringLiteral("模拟档案，不能用于真机"):QStringLiteral("实机标定档案"),p->version)
            .arg(p->rateHz).arg(p->averageFrames).arg(p->filterSlot).arg(p->projectionCount).arg(p->scanSpanDeg).arg(p->expiresUtc.left(10)):QStringLiteral("当前组合无可用档案"));
        profileInfo_->setToolTip(p?QStringLiteral("步进 CT：%1 投影 / %2°\n几何：%3\n重建协议：%4\n验证证据：%5").arg(p->projectionCount).arg(p->scanSpanDeg).arg(p->geometryVersion,p->reconstructionProtocol,p->validationEvidence):QString{});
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
    for(const auto &[rect,name]:{std::pair{draft_.air,QStringLiteral("空气 B")},std::pair{draft_.object,QStringLiteral("工件 O")}}) {
        if(rect.width<=0||rect.height<=0)continue;proc::MeasurementItem m;m.id=canvas_->allocateMeasurementId();m.kind=proc::MeasurementKind::Rectangle;m.label=name;
        m.points={QPointF(rect.x,rect.y),QPointF(rect.x+rect.width,rect.y+rect.height)};items.push_back(m);
    }
    canvas_->setMeasurementsDirect(std::move(items));regionInfo_->setText(QStringLiteral("B: (%1,%2) %3×%4；O: (%5,%6) %7×%8 px\n修改后须重新确认 ROI。").arg(draft_.air.x).arg(draft_.air.y).arg(draft_.air.width).arg(draft_.air.height).arg(draft_.object.x).arg(draft_.object.y).arg(draft_.object.width).arg(draft_.object.height));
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
        environmentBadge_->setText(!connected ? QStringLiteral("设备未连接") :
            src.identity.simulated ? QStringLiteral("模拟") : QStringLiteral("实机 / 待工艺验收"));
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
        status_->setText(QStringLiteral("仅已解锁的工程师或管理员可进行曝光寻优；停止操作始终可用。"));
    }
    if(s.referenceFrame&&s.referenceFrame->identity.acquisitionEpoch!=epoch_){
        const auto &f=*s.referenceFrame;epoch_=f.identity.acquisitionEpoch;roiDirty_=true;draft_={};draft_.frameEpoch=epoch_;
        // Semi-automatic users must explicitly draw both rectangles; auto-detection is not implicit approval.
        if(!semi&&s.suggestedRegions)draft_=*s.suggestedRegions;
        canvas_->updateLiveMono16Frame(f.width,f.height,f.pixels->data(),f.validBits);canvas_->autoWindowLevelMinMax();drawRegions();stationary_->setChecked(false);
    }
    const auto selection=position_->currentData();position_->clear();for(const auto &p:s.positions)position_->addItem(p.id+QStringLiteral(" · ")+(p.actualAngleDeg?QString::number(*p.actualAngleDeg,'f',3)+QStringLiteral("°"):QStringLiteral("用户确认位置，角度未测量"))+(p.verified?QStringLiteral(" · 已验证"):QStringLiteral(" · 待验证")),p.id);
    const int at=position_->findData(selection);if(at>=0)position_->setCurrentIndex(at);
    summary_->setText(QStringLiteral("%1\n推荐低功率组合：%2\n功率证明：%3\n最低有效电压：%4\n电压证明：%5\n覆盖 %6 个位置，已搜索 %7 个电压。\n%8")
        .arg(s.result.simulationOnly?QStringLiteral("模拟数据 / 仅软件验证"):QStringLiteral("实机数据 / 工艺档案约束"),candidateText(s.result.recommended),proofText(s.result.powerProof),candidateText(s.result.minimumVoltage),proofText(s.result.voltageProof))
        .arg(s.positions.size()).arg(s.result.searchedVoltages.size()).arg(s.result.scope));
    const auto &measurements=s.result.measurements;metrics_->setRowCount(static_cast<int>(measurements.size()));int row=0;
    for(const auto &m:measurements){const auto &v=m.metrics;const QStringList cells{m.positionId,QString::number(v.voltageKv),QString::number(v.currentMicroAmp),QString::number(v.minTransmission,'f',4)+" / "+QString::number(v.minTransmissionLower,'f',4),QString::number(v.predictedCtSnrLower,'f',2),QString::number(v.predictedCtCnrLower,'f',2),QString::number(v.predictedContrastLower,'f',4),QString::number(v.resolutionUmUpper,'f',1),v.qualityPassed?QStringLiteral("合格"):v.reason};for(int col=0;col<cells.size();++col)ui::setCellTextIfChanged(metrics_,row,col,cells[col]);++row;}
    report_->setPlainText(QString::fromUtf8(QJsonDocument(resultJson(s.result)).toJson(QJsonDocument::Indented)));
    if(pendingApply_&&!s.working){pendingApply_=false;if(s.state==State::Completed&&s.parametersApplied&&s.result.recommended&&onParametersApplied){
        const auto p=runtime_->catalog().autoExposureProfile(s.result.profileId);
        if(p&&p->digest==s.result.profileDigest)onParametersApplied(*p,*s.result.recommended);
        else{apply_->setEnabled(false);status_->setText(QStringLiteral("工艺档案已变化，未同步采集配方；请重新寻优。"));}
    }}
}
void AutoExposureDialog::closeEvent(QCloseEvent *e){if(runtime_ && runtime_->acquisition().autoExposure().active()){runtime_->acquisition().autoExposure().cancel(QStringLiteral("用户关闭寻优窗口"));status_->setText(QStringLiteral("正在安全停止，请等待确认后关闭。"));e->ignore();return;}QDialog::closeEvent(e);}
}
