#include "EmptyWorkspaceGuideWidget.h"
#include "ProjectionDiagram.h"
#include "UiPrimitives.h"
#include "i18n/TranslatorLoader.h"
#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"
#include <workbench/CommandRegistry.h>
#include <workbench/WorkbenchShell.h>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QVBoxLayout>
#include <algorithm>

namespace ct {
namespace {
QPushButton *actionButton(QWidget *parent,const QString &name,const QString &text,const QString &icon) {
    auto *btn=new QPushButton(text,parent);
    btn->setObjectName(name);
    btn->setAutoDefault(false);
    btn->setAccessibleName(text);
    btn->setToolTip(text);
    btn->setProperty("variant","secondary");
    btn->setSizePolicy(QSizePolicy::Preferred,QSizePolicy::Fixed);
    IconManager::instance().bind(btn,icon,theme::metrics().groupGap);
    return btn;
}
}

EmptyWorkspaceGuideWidget::EmptyWorkspaceGuideWidget(workbench::WorkbenchShell &shell,
        std::weak_ptr<bool> alive,QWidget *parent):QWidget(parent) {
    setObjectName("EmptyWorkspaceGuide");
    setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Ignored);
    const auto m=theme::metrics();
    auto *root=new QVBoxLayout(this);
    root->setContentsMargins(0,0,0,0);
    root->setSpacing(0);
    auto makeBar=[&] {
        auto *bar=new QHBoxLayout;
        bar->setContentsMargins(m.formGap,m.formGap/2,m.formGap,m.formGap/2);
        bar->setSpacing(m.formGap/2);
        root->addLayout(bar);
        return bar;
    };
    tasks_=makeBar();
    title_=new QLabel(this);
    title_->setObjectName("PanelTitle");
    title_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    tasks_->addWidget(title_,1);

    diagram_=new ui::ProjectionDiagram(ui::ProjectionDiagram::View::Acquisition,this);
    root->addWidget(diagram_,1);
    images_=makeBar();
    hint_=new QLabel(this);
    hint_->setObjectName("PanelNote");
    hint_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    images_->addWidget(hint_,1);
    QPointer<workbench::WorkbenchShell> target(&shell);
    const auto imageAction=[&](const char *name,const QString &text,const char *icon,const QString &id) {
        auto *btn=actionButton(this,name,text,icon);
        images_->addWidget(btn);
        connect(btn,&QPushButton::clicked,this,[target,alive,id]{
            const auto guard=alive.lock();
            if (guard && *guard && target) target->commands().execute(id);
        });
    };
    imageAction("EmptyGuideOpenBtn",i18n::tr("Open Image"),"open","ct.image.open");
    imageAction("EmptyGuideRawBtn",i18n::tr("Import RAW"),"document_table","ct.image.open_raw");
    imageAction("EmptyGuideDemoBtn",i18n::tr("Open Samples"),"image","ct.image.demo");
    setIntroduction(i18n::tr("CTStudio Workspace"),i18n::tr("Drop images here to open them"));
}

void EmptyWorkspaceGuideWidget::setIntroduction(const QString &title,const QString &hint,bool reconstruction) {
    title_->setToolTip(title);
    hint_->setToolTip(hint);
    diagram_->setView(reconstruction?ui::ProjectionDiagram::View::Reconstruction:ui::ProjectionDiagram::View::Acquisition);
    updateResponsiveLayout();
}
QPushButton *EmptyWorkspaceGuideWidget::addShortcut(const QString &text,const QString &icon,const QString &name) {
    auto *btn=actionButton(this,name,text,icon);
    if (tasks_->count()==1) ui::setPropertyIfChanged(btn,"variant","primary");
    tasks_->addWidget(btn);
    updateResponsiveLayout();
    return btn;
}
void EmptyWorkspaceGuideWidget::resizeEvent(QResizeEvent *ev) {
    QWidget::resizeEvent(ev);
    updateResponsiveLayout();
}
bool EmptyWorkspaceGuideWidget::event(QEvent *ev) {
    const auto handled=QWidget::event(ev);
    if (ev->type()==QEvent::Show || ev->type()==QEvent::StyleChange || ev->type()==QEvent::FontChange)
        updateResponsiveLayout();
    return handled;
}
void EmptyWorkspaceGuideWidget::updateResponsiveLayout() {
    if (updating_ || !hint_) return;
    QScopedValueRollback guard(updating_,true);
    for (auto *row:{tasks_,images_}) {
        auto *label=static_cast<QLabel *>(row->itemAt(0)->widget());
        const auto m=theme::metrics();
        const int count=row->count()-1;
        const int gap=m.formGap/2;
        int room=width()-2*m.formGap;
        int needed=0;
        for (int i=1;i<row->count();++i) {
            auto *b=static_cast<QPushButton *>(row->itemAt(i)->widget());
            needed+=b->fontMetrics().horizontalAdvance(b->accessibleName())+b->iconSize().width()+
                    m.controlHeight+gap;
        }
        const bool iconsOnly=needed>room;
        const int pad=iconsOnly?gap:m.formGap;
        row->setContentsMargins(pad,gap,pad,gap);
        room=width()-2*pad;
        // Icon width follows available space, not the scaled text control height.
        const int iconWidth=count?std::min(m.controlHeight+m.formGap,room/count-gap):0;
        for (int i=1;i<row->count();++i) {
            auto *b=static_cast<QPushButton *>(row->itemAt(i)->widget());
            b->setMinimumWidth(iconsOnly?std::max(b->iconSize().width()+gap,iconWidth):0);
            b->setSizePolicy(iconsOnly?QSizePolicy::Ignored:QSizePolicy::Preferred,QSizePolicy::Fixed);
            ui::setTextIfChanged(b,iconsOnly?QString():b->accessibleName());
            room-=b->sizeHint().width()+row->spacing();
        }
        const auto text=label->toolTip();
        ui::setTextIfChanged(label,!iconsOnly && label->fontMetrics().horizontalAdvance(text)<=room?text:QString());
        label->setVisible(!label->text().isEmpty());
    }
}
} // namespace ct
