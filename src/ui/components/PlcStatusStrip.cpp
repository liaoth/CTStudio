#include "PlcStatusStrip.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/ThemeManager.h"
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QPalette>

namespace ct {
PlcStatusStrip::PlcStatusStrip(bool compact,QWidget *parent):QWidget(parent),compact_(compact) {
    setObjectName(QStringLiteral("PlcStatusStrip"));
    auto *row=new QHBoxLayout(this);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(6);
    door_=new QLabel(this);emergency_=new QLabel(this);interlock_=new QLabel(this);
    door_->setObjectName(QStringLiteral("PlcDoorStatus"));
    emergency_->setObjectName(QStringLiteral("PlcEmergencyStopStatus"));
    interlock_->setObjectName(QStringLiteral("PlcInterlockStatus"));
    for(auto *label:{door_,emergency_,interlock_}) {
        label->setProperty("plcCapsule", true);
        label->setAlignment(Qt::AlignCenter);
        label->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        row->addWidget(label, 1);
    }
    setVisible(false);
}
void PlcStatusStrip::setSnapshot(const acq::PlcMotionSafetySnapshot &s) {
    setVisible(s.configured);
    if(!s.configured) return;
    const auto &t=theme::tokens();
    auto update=[&](QLabel *label,const acq::PlcSignalState &v,const QString &name,const QString &normal,const QString &abnormal) {
        const bool known=v.fresh();const bool good=known && *v.value;
        const QString text=name+QStringLiteral(": ")+(known?(good?normal:abnormal):QCoreApplication::translate("CtStudio", "未知"));
        ui::setTextIfChanged(label,text);
        const QString kind=known?(good?QStringLiteral("normal"):QStringLiteral("abnormal")):QStringLiteral("unknown");
        if(label->property("plcState").toString()!=kind) {label->setProperty("plcState",kind);ui::repolishWidget(label);}
        auto palette=label->palette();const auto color=known?(good?t.ready:t.danger):t.disabledText;
        if(palette.color(QPalette::WindowText)!=color) {palette.setColor(QPalette::WindowText,color);label->setPalette(palette);}
        const auto age=v.updatedAt==acq::SteadyClock::time_point{}?-1:
            std::chrono::duration_cast<std::chrono::milliseconds>(acq::SteadyClock::now()-v.updatedAt).count();
        ui::setToolTipIfChanged(label,QCoreApplication::translate("CtStudio", "PLC: %1\n更新时间距今: %2 ms\n质量: %3\n%4")
            .arg(QString::fromStdString(v.node)).arg(age).arg(known?QStringLiteral("Good"):QCoreApplication::translate("CtStudio", "未知／过期"),QString::fromStdString(v.error)));
    };
    update(door_,s.doorClosed,compact_?QCoreApplication::translate("CtStudio", "门"):QCoreApplication::translate("CtStudio", "防护门"),QCoreApplication::translate("CtStudio", "关闭"),QCoreApplication::translate("CtStudio", "未关闭"));
    update(emergency_,s.emergencyStopReleased,QCoreApplication::translate("CtStudio", "急停"),QCoreApplication::translate("CtStudio", "释放"),compact_?QCoreApplication::translate("CtStudio", "触发"):QCoreApplication::translate("CtStudio", "触发／回路断开"));
    update(interlock_,s.interlockReady,QCoreApplication::translate("CtStudio", "联锁"),QCoreApplication::translate("CtStudio", "满足"),QCoreApplication::translate("CtStudio", "未满足"));
    const QString detail=QCoreApplication::translate("CtStudio", "\n钥匙许可: %1\n紧急限位回路: %2\n仅表示本 PLC 已确认的门／急停／联锁反馈，不代表冷却等其他安全项已通过。")
        .arg(s.doorKeyPermit.fresh()?(*s.doorKeyPermit.value?QCoreApplication::translate("CtStudio", "满足"):QCoreApplication::translate("CtStudio", "未满足")):QCoreApplication::translate("CtStudio", "未知"),
             s.emergencyLimitReleased.fresh()?(*s.emergencyLimitReleased.value?QCoreApplication::translate("CtStudio", "正常"):QCoreApplication::translate("CtStudio", "断开")):QCoreApplication::translate("CtStudio", "未知"));
    interlock_->setToolTip(interlock_->toolTip()+detail);
}
}
