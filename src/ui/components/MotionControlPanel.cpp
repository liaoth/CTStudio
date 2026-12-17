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
    for(std::size_t i=0;i<acq::kManualAxes.size();++i) if(acq::kManualAxes[i]==axis) return static_cast<int>(i);
    return 0;
}
QString unknownText() {return QCoreApplication::translate("CtStudio","未知");}
}

MotionControlPanel::MotionControlPanel(acq::AcquisitionRuntime *runtime,QWidget *parent)
    :QWidget(parent),runtime_(runtime) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *outer=new QVBoxLayout(this);ui::bindStandardLayout(outer);
    const bool real=runtime_ && !runtime_->devices().motion()->snapshot().identity.simulated;
    axisSpeeds_.fill(real?0.5:20.0);axisDeltas_.fill(QStringLiteral("1"));

    auto *toolbar=new QHBoxLayout;ui::bindStandardLayout(toolbar,false);
    identityBadge_=new QLabel(this);identityBadge_->setObjectName(QStringLiteral("PanelBadge"));
    toolbar->addWidget(identityBadge_);toolbar->addStretch();
    motionConnectBtn_=new QPushButton(QCoreApplication::translate("CtStudio","连接"),this);
    motionConnectBtn_->setObjectName(QStringLiteral("MotionConnectButton"));toolbar->addWidget(motionConnectBtn_);
    auto *more=new QToolButton(this);more->setObjectName(QStringLiteral("MotionMoreButton"));
    more->setText(QCoreApplication::translate("CtStudio","更多"));more->setPopupMode(QToolButton::InstantPopup);
    auto *menu=new QMenu(more);more->setMenu(menu);toolbar->addWidget(more);outer->addLayout(toolbar);
    resetAction_=menu->addAction(QCoreApplication::translate("CtStudio","公共故障复位"));
    couplingAction_=menu->addAction(QCoreApplication::translate("CtStudio","SZ/DZ 1:1 同步"));couplingAction_->setObjectName(QStringLiteral("SzDzCouplingAction"));
    homeAction_=menu->addAction(QCoreApplication::translate("CtStudio","Home"));
    menu->addSeparator();auto *showDetails=menu->addAction(QCoreApplication::translate("CtStudio","轴与连接详情"));showDetails->setCheckable(true);
    plcStatus_=new PlcStatusStrip(true,this);outer->addWidget(plcStatus_);

    auto *body=new QWidget(this);auto *bodyLayout=new QVBoxLayout(body);ui::bindStandardLayout(bodyLayout,false);
    bodyLayout->setSizeConstraint(QLayout::SetMinimumSize);
    axesTable_=ui::createStandardTable({QCoreApplication::translate("CtStudio","Axis"),QCoreApplication::translate("CtStudio","Actual Pos"),
        QCoreApplication::translate("CtStudio","状态"),QCoreApplication::translate("CtStudio","限位 − / +")},body);
    axesTable_->setObjectName(QStringLiteral("MotionAxesTable"));axesTable_->setRowCount(real?10:7);
    axesTable_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    for(int row=0;row<axesTable_->rowCount();++row) {
        axesTable_->setItem(row,0,detail::panels::roItem(QString::fromLatin1(acq::toString(acq::kManualAxes[static_cast<std::size_t>(row)]))));
        for(int col=1;col<4;++col) axesTable_->setItem(row,col,detail::panels::roItem(QStringLiteral("—")));
    }
    axesTable_->horizontalHeader()->setSectionResizeMode(0,QHeaderView::ResizeToContents);
    axesTable_->horizontalHeader()->setSectionResizeMode(1,QHeaderView::ResizeToContents);
    axesTable_->horizontalHeader()->setSectionResizeMode(2,QHeaderView::Stretch);
    axesTable_->horizontalHeader()->setSectionResizeMode(3,QHeaderView::ResizeToContents);
    auto tableMetrics=[this]{const auto m=theme::metrics();axesTable_->setMinimumHeight(m.tableRowHeight*3+m.controlHeight);};
    tableMetrics();connect(&theme::Events::instance(),&theme::Events::changed,this,tableMetrics);
    bodyLayout->addWidget(axesTable_,1);

    auto *form=new QGridLayout;ui::bindStandardLayout(form,false);
    selectedAxisLabel_=new QLabel(body);selectedAxisLabel_->setObjectName(QStringLiteral("PanelTitle"));
    form->addWidget(selectedAxisLabel_,0,0);
    form->addWidget(new QLabel(QCoreApplication::translate("CtStudio","Speed"),body),0,1);
    speedSpin_=new QDoubleSpinBox(body);speedSpin_->setObjectName(QStringLiteral("MotionSpeedSpin"));
    speedSpin_->setRange(0.01,25);speedSpin_->setDecimals(2);speedSpin_->setSingleStep(0.01);speedSpin_->setValue(axisSpeeds_[0]);
    form->addWidget(speedSpin_,0,2);form->setColumnStretch(2,1);
    auto *modes=new QHBoxLayout;ui::bindStandardLayout(modes,false);auto *group=new QButtonGroup(this);group->setExclusive(true);
    const QString modeTexts[]={QCoreApplication::translate("CtStudio","绝对"),QCoreApplication::translate("CtStudio","相对"),QCoreApplication::translate("CtStudio","点动")};
    const char *modeNames[]={"MotionModeAbsolute","MotionModeRelative","MotionModeJog"};
    for(int i=0;i<3;++i) {auto *button=new QToolButton(body);modeButtons_[i]=button;button->setText(modeTexts[i]);button->setObjectName(QString::fromLatin1(modeNames[i]));
        button->setProperty("motionModeSelector",true);button->setCheckable(true);button->setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Fixed);group->addButton(button,i);modes->addWidget(button);
        connect(button,&QToolButton::clicked,this,[this,i]{setMotionMode(i);});}
    modeButtons_[0]->setChecked(true);form->addLayout(modes,1,0,1,3);bodyLayout->addLayout(form);

    valueRow_=new QWidget(body);valueRow_->setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Fixed);auto *valueLayout=new QHBoxLayout(valueRow_);ui::bindStandardLayout(valueLayout,false);
    inputLabel_=new QLabel(valueRow_);valueEdit_=new QLineEdit(valueRow_);valueEdit_->setObjectName(QStringLiteral("MotionTargetInput"));
    valueEdit_->setInputMethodHints(Qt::ImhFormattedNumbersOnly);inputUnit_=new QLabel(valueRow_);
    moveBtn_=new QPushButton(QCoreApplication::translate("CtStudio","定位"),valueRow_);moveBtn_->setObjectName(QStringLiteral("MotionExecuteButton"));
    valueLayout->addWidget(inputLabel_);valueLayout->addWidget(valueEdit_,1);valueLayout->addWidget(inputUnit_);valueLayout->addWidget(moveBtn_);bodyLayout->addWidget(valueRow_);
    jogRow_=new QWidget(body);jogRow_->setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Fixed);auto *jogLayout=new QHBoxLayout(jogRow_);ui::bindStandardLayout(jogLayout,false);
    jogNegBtn_=new QPushButton(QCoreApplication::translate("CtStudio","负向 −"),jogRow_);jogNegBtn_->setObjectName(QStringLiteral("MotionJogNegative"));
    jogPosBtn_=new QPushButton(QCoreApplication::translate("CtStudio","正向 +"),jogRow_);jogPosBtn_->setObjectName(QStringLiteral("MotionJogPositive"));
    for(auto *button:{jogNegBtn_,jogPosBtn_}) {button->setProperty("variant",QStringLiteral("secondary"));button->setAutoRepeat(false);button->installEventFilter(this);jogLayout->addWidget(button,1);}
    bodyLayout->addWidget(jogRow_);
    motionDetail_=new QLabel(body);motionDetail_->setObjectName(QStringLiteral("PanelSubtitle"));motionDetail_->setWordWrap(true);motionDetail_->setTextFormat(Qt::PlainText);bodyLayout->addWidget(motionDetail_);
    detailsLabel_=new QLabel(body);detailsLabel_->setObjectName(QStringLiteral("MotionAxisDetails"));detailsLabel_->setTextFormat(Qt::PlainText);detailsLabel_->setWordWrap(true);
    detailsLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);detailsLabel_->setVisible(false);bodyLayout->addWidget(detailsLabel_);
    auto *scroll=ui::wrapScrollableBody(body,this);scroll->setObjectName(QStringLiteral("MotionScrollableBody"));outer->addWidget(scroll,1);
    auto *footer=new QHBoxLayout;ui::bindStandardLayout(footer,false);
    axisStopBtn_=new QPushButton(QCoreApplication::translate("CtStudio","停止"),this);axisStopBtn_->setObjectName(QStringLiteral("MotionStopSelected"));
    stopBtn_=new QPushButton(QCoreApplication::translate("CtStudio","全部停止"),this);stopBtn_->setObjectName(QStringLiteral("MotionStopAll"));
    ui::styleStopButton(axisStopBtn_);ui::styleStopButton(stopBtn_);footer->addWidget(axisStopBtn_,1);footer->addWidget(stopBtn_,1);outer->addLayout(footer);

    connect(axesTable_,&QTableWidget::currentCellChanged,this,[this](int row,int,int,int){selectMotionAxis(row);});
    connect(speedSpin_,qOverload<double>(&QDoubleSpinBox::valueChanged),this,[this](double value){if(!loadingInputs_) axisSpeeds_[static_cast<std::size_t>(rowOf(selectedAxis_))]=value;});
    connect(valueEdit_,&QLineEdit::textEdited,this,[this]{lastOperationError_.clear();saveMotionInputs();refreshFromRuntime();});
    connect(showDetails,&QAction::toggled,detailsLabel_,&QLabel::setVisible);
    connect(motionConnectBtn_,&QPushButton::clicked,this,[this]{if(!runtime_) return;
        const auto s=runtime_->devices().motion()->snapshot();const bool disconnect=s.connection==acq::ConnectionState::Connected || s.connection==acq::ConnectionState::Connecting || s.reconnectPending;
        runAsyncOp({},[rt=runtime_,disconnect]{return disconnect?rt->devices().disconnectMotionOnly():rt->devices().connectMotionOnly();},{});});
    connect(moveBtn_,&QPushButton::clicked,this,[this]{if(!runtime_) return;double value=0;if(!motionInput(value)) return;
        const auto axis=selectedAxis_;const double speed=speedSpin_->value();const int mode=motionMode_;
        runAsyncOp({},[rt=runtime_,axis,value,speed,mode]{if(mode==1) return rt->devices().moveAxisRelative(axis,value,speed);
            return axis==acq::AxisId::TR?rt->devices().moveTrModulo(value,speed):rt->devices().moveAxisAbsolute(axis,value,speed);},{});});
    auto startJog=[this](int direction){if(!runtime_ || activeJogAxis_ || opInFlight_.load() || stopInFlight_.load()) return;
        const auto axis=selectedAxis_;const double speed=speedSpin_->value();activeJogAxis_=axis;
        jogIntent_=std::make_shared<std::atomic<bool>>(true);auto intent=jogIntent_;
        runAsyncOp({},[rt=runtime_,axis,direction,speed,intent]{return rt->devices().jogAxisStart(axis,direction,speed,[intent]{return !intent->load();});},{});};
    connect(jogNegBtn_,&QPushButton::pressed,this,[startJog]{startJog(-1);});connect(jogPosBtn_,&QPushButton::pressed,this,[startJog]{startJog(1);});
    for(auto *button:{jogNegBtn_,jogPosBtn_}) connect(button,&QPushButton::released,this,[this]{stopActiveJog();refreshFromRuntime();});
    connect(axisStopBtn_,&QPushButton::clicked,this,[this]{if(!activeJogAxis_) activeJogAxis_=selectedAxis_;stopActiveJog();});
    connect(stopBtn_,&QPushButton::clicked,this,[this]{if(!runtime_ || stopInFlight_.exchange(true)) return;
        releaseLocalControls();if(stopWorker_.joinable()) stopWorker_.join();auto alive=alive_;auto *rt=runtime_;
        stopWorker_=std::thread([this,alive,rt]{const auto result=rt->devices().stopAllMotion();stopInFlight_.store(false);
            if(auto *app=QCoreApplication::instance()) QMetaObject::invokeMethod(app,[this,alive,result]{if(!alive->load()) return;
                if(onStatusFeedback) onStatusFeedback(QString::fromStdString(result.error.message),!result.ok());refreshFromRuntime();},Qt::QueuedConnection);});});
    connect(resetAction_,&QAction::triggered,this,[this]{if(runtime_) runAsyncOp({},[rt=runtime_]{return rt->devices().resetMotionFaults();},{});});
    connect(couplingAction_,&QAction::triggered,this,[this]{if(!runtime_) return;const bool enabled=!runtime_->devices().motion()->snapshot().szDzCouplingOwned;
        runAsyncOp({},[rt=runtime_,enabled]{return rt->devices().setManualSzDzCoupling(enabled);},{});});
    connect(homeAction_,&QAction::triggered,this,[this]{if(runtime_) {const auto axis=selectedAxis_;runAsyncOp({},[rt=runtime_,axis]{return rt->devices().homeAxis(axis);},{});}});
    installEventFilter(this);axesTable_->selectRow(0);loadMotionInputs();refreshFromRuntime();
}

void MotionControlPanel::saveMotionInputs() {
    if(loadingInputs_) return;const auto row=static_cast<std::size_t>(rowOf(selectedAxis_));axisSpeeds_[row]=speedSpin_->value();
    if(motionMode_==0) axisTargets_[row]=valueEdit_->text();else if(motionMode_==1) axisDeltas_[row]=valueEdit_->text();
}
void MotionControlPanel::loadMotionInputs() {
    loadingInputs_=true;const auto row=static_cast<std::size_t>(rowOf(selectedAxis_));
    if(runtime_) {const auto cfg=runtime_->devices().motion()->axisConfig(selectedAxis_);speedSpin_->setMaximum(std::min(cfg.maxVelocity,acq::isAngularAxis(selectedAxis_) && selectedAxis_!=acq::AxisId::TR?0.5:25.0));}
    speedSpin_->setValue(axisSpeeds_[row]);const bool angular=acq::isAngularAxis(selectedAxis_);
    speedSpin_->setSuffix(angular?QStringLiteral(" °/s"):QStringLiteral(" mm/s"));inputUnit_->setText(angular?QStringLiteral("°"):QStringLiteral("mm"));
    valueEdit_->setText(motionMode_==1?axisDeltas_[row]:axisTargets_[row]);
    inputLabel_->setText(motionMode_==1?QCoreApplication::translate("CtStudio","距离"):QCoreApplication::translate("CtStudio","目标"));
    valueRow_->setVisible(motionMode_!=2);jogRow_->setVisible(motionMode_==2);loadingInputs_=false;
}
void MotionControlPanel::selectMotionAxis(int row) {
    if(row<0 || row>=axesTable_->rowCount()) return;
    if(activeJogAxis_ || opInFlight_.load() || stopInFlight_.load()) {const QSignalBlocker block(axesTable_);axesTable_->selectRow(rowOf(selectedAxis_));return;}
    saveMotionInputs();lastOperationError_.clear();selectedAxis_=acq::kManualAxes[static_cast<std::size_t>(row)];loadMotionInputs();refreshFromRuntime();
}
void MotionControlPanel::setMotionMode(int mode) {
    if(mode<0 || mode>2) return;
    if(activeJogAxis_ || opInFlight_.load() || stopInFlight_.load()) {modeButtons_[static_cast<std::size_t>(motionMode_)]->setChecked(true);return;}
    saveMotionInputs();lastOperationError_.clear();motionMode_=mode;loadMotionInputs();refreshFromRuntime();
}
bool MotionControlPanel::motionInput(double &value) const {
    bool ok=false;value=valueEdit_->text().trimmed().toDouble(&ok);if(!ok || !std::isfinite(value)) return false;
    if(motionMode_==0 && selectedAxis_==acq::AxisId::TR) return value>=0 && value<=360;
    return true;
}
void MotionControlPanel::releaseLocalControls() {
    if(jogIntent_) jogIntent_->store(false);jogIntent_.reset();
    activeJogAxis_.reset();
    for(auto *button:findChildren<QAbstractButton *>()) {const QSignalBlocker block(button);button->setDown(false);}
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
void MotionControlPanel::runAsyncOp(const QString &busyMessage,std::function<acq::CommandResult()> work,const QString &successMessage) {
    if(!runtime_ || opInFlight_.exchange(true)) return;
    lastOperationError_.clear();
    if(opWorker_.joinable()) opWorker_.join();if(onStatusFeedback && !busyMessage.isEmpty()) onStatusFeedback(busyMessage,false);
    refreshFromRuntime();auto alive=alive_;
    opWorker_=std::thread([this,alive,work=std::move(work),successMessage]{const auto result=work();
        if(auto *app=QCoreApplication::instance()) QMetaObject::invokeMethod(app,[this,alive,result,successMessage]{if(!alive->load()) return;
            opInFlight_.store(false);
            lastOperationError_=QString::fromStdString(result.error.message);if(!result.ok()) releaseLocalControls();
            if(onStatusFeedback && (!result.ok() || !successMessage.isEmpty())) onStatusFeedback(result.ok()?successMessage:QString::fromStdString(result.error.message),!result.ok());
            refreshFromRuntime();},Qt::QueuedConnection);});
}
void MotionControlPanel::stopActiveJog() {
    if(!runtime_ || !activeJogAxis_) return;const auto axis=*activeJogAxis_;releaseLocalControls();
    const auto s=runtime_->devices().motion()->snapshot();
    if(s.connection!=acq::ConnectionState::Connected || s.connectionEpoch!=connectionEpoch_ || stopInFlight_.exchange(true)) return;
    if(stopWorker_.joinable()) stopWorker_.join();auto alive=alive_;auto *rt=runtime_;
    stopWorker_=std::thread([this,alive,rt,axis]{const auto result=rt->devices().jogAxisStop(axis);stopInFlight_.store(false);
        if(auto *app=QCoreApplication::instance()) QMetaObject::invokeMethod(app,[this,alive,result]{if(!alive->load()) return;
            if(onStatusFeedback && !result.ok()) onStatusFeedback(QString::fromStdString(result.error.message),true);refreshFromRuntime();},Qt::QueuedConnection);});
}
bool MotionControlPanel::eventFilter(QObject *watched,QEvent *event) {
    if(activeJogAxis_ && (event->type()==QEvent::Hide || event->type()==QEvent::WindowDeactivate ||
        ((watched==jogNegBtn_ || watched==jogPosBtn_) && event->type()==QEvent::FocusOut))) stopActiveJog();
    return QWidget::eventFilter(watched,event);
}

void MotionControlPanel::refreshFromRuntime() {
    if(!runtime_ || !runtime_->devices().motion()) return;const auto s=runtime_->devices().motion()->snapshot();
    const bool connected=s.connection==acq::ConnectionState::Connected;
    if((motionWasConnected_ && !connected) || connectionEpoch_!=s.connectionEpoch || (!connected && activeJogAxis_)) releaseLocalControls();
    motionWasConnected_=connected;
    connectionEpoch_=s.connectionEpoch;const auto *a=s.axis(selectedAxis_);if(!a) return;
    const auto cfg=runtime_->devices().motion()->axisConfig(selectedAxis_);const bool fresh=a->configured && a->quality==acq::DataQuality::Fresh;
    const bool idle=runtime_->devices().systemState()==acq::SystemState::Idle && !opInFlight_.load() && !stopInFlight_.load() && !activeJogAxis_;
    const bool engineer=runtime_->devices().currentRole()!=acq::UserRole::Operator && !runtime_->devices().isSessionLocked();
    const bool safety=s.identity.simulated || s.plcSafety.motionAllowed();const bool canMove=fresh && a->ready && s.controlEnabled && idle && engineer && safety;
    if(activeJogAxis_ && (!engineer || runtime_->devices().systemState()!=acq::SystemState::Idle)) stopActiveJog();
    const auto row=static_cast<std::size_t>(rowOf(selectedAxis_));
    if(axisTargets_[row].isEmpty() && fresh) {axisTargets_[row]=QString::number(selectedAxis_==acq::AxisId::TR?a->displayAngleDeg:a->position,'f',3);if(motionMode_==0) {const QSignalBlocker block(valueEdit_);valueEdit_->setText(axisTargets_[row]);}}
    selectedAxisLabel_->setText(QString::fromLatin1(acq::toString(selectedAxis_)));
    {const QSignalBlocker block(speedSpin_);speedSpin_->setMaximum(std::min(cfg.maxVelocity,acq::isAngularAxis(selectedAxis_) && selectedAxis_!=acq::AxisId::TR?0.5:25.0));}
    speedSpin_->setEnabled(idle);valueEdit_->setEnabled(idle);for(auto *button:modeButtons_) button->setEnabled(idle);
    double value=0;const bool valid=motionInput(value);
    moveBtn_->setEnabled(canMove && valid && (motionMode_==1 || selectedAxis_==acq::AxisId::TR || a->homed));
    valueEdit_->setToolTip(valid?QString():QCoreApplication::translate("CtStudio","请输入有限数值；TR 绝对目标范围为 0–360°。"));
    if(!activeJogAxis_) {jogNegBtn_->setEnabled(canMove);jogPosBtn_->setEnabled(canMove);}
    axisStopBtn_->setEnabled(!stopInFlight_.load());stopBtn_->setEnabled(!stopInFlight_.load());
    const bool link=s.connection==acq::ConnectionState::Connected || s.connection==acq::ConnectionState::Connecting || s.reconnectPending;
    motionConnectBtn_->setText(link?QCoreApplication::translate("CtStudio","断开"):QCoreApplication::translate("CtStudio","连接"));motionConnectBtn_->setEnabled(!opInFlight_.load());
    identityBadge_->setText(s.identity.simulated?QCoreApplication::translate("CtStudio","模拟"):s.connection==acq::ConnectionState::Connected?
        (s.monitoringDegraded || s.quality!=acq::DataQuality::Fresh?QCoreApplication::translate("CtStudio","读取延迟"):QCoreApplication::translate("CtStudio","PLC 在线")):
        s.reconnectPending || s.connection==acq::ConnectionState::Connecting?QCoreApplication::translate("CtStudio","正在重连"):QCoreApplication::translate("CtStudio","PLC 离线"));
    identityBadge_->setToolTip(QString::fromStdString(s.connectionDetail));plcStatus_->setSnapshot(s.plcSafety);
    resetAction_->setEnabled(engineer && idle && s.controlEnabled && safety && s.connection==acq::ConnectionState::Connected);
    couplingAction_->setVisible(s.supportsManualSzDzCoupling);couplingAction_->setEnabled(engineer && idle && s.controlEnabled && safety && (s.szDzCouplingOwned || s.szDzCouplingAvailable));
    couplingAction_->setText(s.szDzCouplingOwned?QCoreApplication::translate("CtStudio","解除 SZ/DZ 同步"):QCoreApplication::translate("CtStudio","SZ/DZ 1:1 同步"));couplingAction_->setToolTip(QString::fromStdString(s.szDzCouplingBlockReason));
    homeAction_->setVisible(a->supportsHome);homeAction_->setEnabled(engineer && idle && fresh && safety);
    const QString issue=s.commandStateUnknown?QCoreApplication::translate("CtStudio","旧命令结果未知，请核实实际轴状态。"):lastOperationError_;
    motionDetail_->setText(issue);motionDetail_->setVisible(!issue.isEmpty());
    const auto &tokens=theme::tokens();
    for(int i=0;i<axesTable_->rowCount();++i) {
        const auto *axis=s.axis(acq::kManualAxes[static_cast<std::size_t>(i)]);if(!axis) continue;
        const bool known=axis->configured && axis->quality==acq::DataQuality::Fresh;
        const QString position=!known?QStringLiteral("—"):QStringLiteral("%1%2").arg(axis->id==acq::AxisId::TR?axis->displayAngleDeg:axis->position,0,'f',2).arg(acq::isAngularAxis(axis->id)?QStringLiteral("°"):QStringLiteral(" mm"));
        ui::setCellTextIfChanged(axesTable_,i,1,position);
        QStringList states;if(known) {states<<(axis->ready?QCoreApplication::translate("CtStudio","就绪"):QCoreApplication::translate("CtStudio","未就绪"));
            states<<(axis->moving?QCoreApplication::translate("CtStudio","运动中"):axis->stopConfirmed?QCoreApplication::translate("CtStudio","静止"):QCoreApplication::translate("CtStudio","停止未知"));
            if(axis->faulted) states<<QCoreApplication::translate("CtStudio","故障");}
        ui::setCellTextIfChanged(axesTable_,i,2,known?states.join(QStringLiteral(" / ")):unknownText());
        auto limit=[&](bool positive) {if(!known) return unknownText();const auto soft=positive?axis->positiveSoftLimit:axis->negativeSoftLimit,hard=positive?axis->positiveHardLimit:axis->negativeHardLimit,allowed=positive?axis->positiveDirectionAllowed:axis->negativeDirectionAllowed;
            return soft.value_or(false)||hard.value_or(false)||(allowed && !*allowed)?QCoreApplication::translate("CtStudio","受限"):!soft||!hard?QCoreApplication::translate("CtStudio","未提供"):QCoreApplication::translate("CtStudio","正常");};
        ui::setCellTextIfChanged(axesTable_,i,3,QStringLiteral("− %1 / + %2").arg(limit(false),limit(true)));
        const bool limited=axis->positiveSoftLimit.value_or(false)||axis->negativeSoftLimit.value_or(false)||axis->positiveHardLimit.value_or(false)||axis->negativeHardLimit.value_or(false)||!axis->positiveDirectionAllowed.value_or(true)||!axis->negativeDirectionAllowed.value_or(true);
        axesTable_->item(i,2)->setForeground(!known?tokens.disabledText:axis->faulted?tokens.danger:axis->moving?tokens.accent:tokens.text);
        axesTable_->item(i,3)->setForeground(!known?tokens.disabledText:limited?tokens.danger:tokens.secondaryText);
        const auto age=axis->updatedAt==acq::SteadyClock::time_point{}?-1:std::chrono::duration_cast<std::chrono::milliseconds>(acq::SteadyClock::now()-axis->updatedAt).count();
        QString info=QCoreApplication::translate("CtStudio","累计坐标: %1\n回零: %2\n质量: %3 · %4 ms\n故障码: %5\n%6")
            .arg(axis->position,0,'f',4).arg(known?(axis->homed?QCoreApplication::translate("CtStudio","已回零"):QCoreApplication::translate("CtStudio","未回零")):unknownText())
            .arg(QString::fromLatin1(acq::toString(axis->quality))).arg(age).arg(QString::fromStdString(axis->faultCode),QString::fromStdString(axis->statusDetail));
        auto feedback=[known](const std::optional<bool> &v){return !known?unknownText():!v?QCoreApplication::translate("CtStudio","未提供"):*v?QCoreApplication::translate("CtStudio","是"):QCoreApplication::translate("CtStudio","否");};
        info+=QCoreApplication::translate("CtStudio","\n软限位 − / +: %1 / %2\n硬限位 − / +: %3 / %4\n方向许可 − / +: %5 / %6")
            .arg(feedback(axis->negativeSoftLimit),feedback(axis->positiveSoftLimit),feedback(axis->negativeHardLimit),feedback(axis->positiveHardLimit),feedback(axis->negativeDirectionAllowed),feedback(axis->positiveDirectionAllowed));
        for(int col=0;col<4;++col) axesTable_->item(i,col)->setToolTip(info);
        if(axis->id==selectedAxis_) detailsLabel_->setText(info+QCoreApplication::translate("CtStudio","\n读取耗时: %1 ms\n连接代次: %2\n%3")
            .arg(s.lastReadLatencyMs).arg(s.connectionEpoch).arg(QString::fromStdString(s.lastError.message+"\n"+s.szDzCouplingBlockReason)));
    }
}
} // namespace ct
