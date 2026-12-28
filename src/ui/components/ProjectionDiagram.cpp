#include "ProjectionDiagram.h"
#include "ui/theme/ThemeManager.h"
#include "i18n/TranslatorLoader.h"

#include <QPainter>
#include <QPainterPath>
#include <algorithm>
#include <cmath>
#include <numbers>

namespace ct::ui {
namespace {
constexpr double pi = std::numbers::pi;
QColor tint(QColor c,int opacity) {
    c.setAlpha(opacity);
    return c;
}

// Drawing coordinates are in a design space with the rotation centre at (0,0).
struct Draft {
    QPainter &p;
    const theme::CanvasOverlayPalette &ink;
    QColor base;
    QColor blue=ink.caliperStroke;
    QColor edge=ink.measureDefault;
    QColor white=ink.hudText;

    void pen(QColor c,double w=1, Qt::PenStyle style=Qt::SolidLine) {
        p.setPen(QPen(c,w,style,Qt::RoundCap,Qt::RoundJoin));
    }
    void line(double x,double y,double u,double v) { p.drawLine(QLineF(x,y,u,v)); }
    void ring(double r,double z,double a=1) {
        pen(tint(edge,int(200*a)));
        p.drawEllipse(QPointF(0,z),r,r*.34);
    }
    void plate(double r,double y,double thick,double bore,int holes,QColor color) {
        const auto e=QRectF(-r,y-.34*r,2*r,.68*r);
        QPainterPath wall;
        wall.moveTo(-r,y);
        wall.arcTo(e,180,180);
        wall.lineTo(r,y+thick);
        wall.arcTo(e.translated(0,thick),0,-180);
        wall.closeSubpath();
        p.fillPath(wall,base);
        p.fillPath(wall,tint(color,44));
        p.setClipPath(wall);
        for(int i=-35;i<=35;++i) {
            const auto x=r*std::sin(i*pi/72);
            pen(tint(color,i%4?38:92),.65);
            line(x,y-r,x,y+thick+r);
        }
        p.setClipping(false);
        pen(tint(color,195),1.15);
        p.setBrush(Qt::NoBrush);
        p.drawPath(wall);
        QPainterPath top;
        top.addEllipse(e);
        top.addEllipse(QPointF(0,y),bore,.34*bore);
        for(int i=0;i<holes;++i) {
            const double t=2*pi*i/holes;
            top.addEllipse(QPointF(.82*r*std::cos(t),y+.82*.34*r*std::sin(t)),.067*r,.023*r);
        }
        p.fillPath(top,base);
        p.fillPath(top,tint(color,64));
        pen(tint(color,224),1.35);
        p.drawPath(top);
        pen(tint(white,112),.85);
        p.drawEllipse(QPointF(0,y),.954*r,.954*.34*r);
        if(holes) p.drawEllipse(QPointF(0,y),.716*r,.716*.34*r);
    }
    void part() {
        plate(90,40,14,27,12,blue);
        plate(61,21,24,27,0,edge);
        plate(53,-27,52,27,0,blue);
        plate(62,-34,9,27,0,edge);
        plate(89,-51,16,27,12,edge);
        plate(49,-65,14,27,0,white);
        plate(40,-73,9,27,0,edge);
        pen(tint(white,122),1,Qt::DashLine);
        line(0,-130,0,-73);
        line(0,80,0,127);
    }
    void acquisition() {
        const QPointF focus(-217,-19);
        QPolygonF panel{{176,-85},{268,-125},{268,81},{176,126}};
        pen(tint(blue,152));
        p.setBrush(tint(blue,22));
        p.drawPolygon(panel.translated(9,2));
        p.drawPolygon(panel);
        p.setClipRegion(QRegion(panel.toPolygon()));
        pen(tint(blue,65),.7);
        for(int i=0;i<=12;++i)line(176+i*8,-130,176+i*8,127);
        for(int i=-3;i<22;++i)line(176,i*12-85,268,i*12-128);
        p.setClipping(false);
        for(int i=0;i<4;++i) {
            pen(tint(edge,128),.95);
            p.setBrush(tint(blue,13));
            p.drawPolygon(QPolygonF{focus,panel[i],panel[(i+1)%4]});
        }
        pen(tint(white,95),1,Qt::DashLine);
        line(focus.x(),focus.y(),222,0);
        p.setBrush(Qt::NoBrush);
        ring(135,77,.32);
        ring(129,77,.19);
        plate(110,68,10,1,0,blue);
        part();
        pen(tint(white,175),1.25);
        p.setBrush(base);
        p.drawRect(QRectF(-298,-53,51,68));
        p.drawPolygon(QPolygonF{{-247,-45},{-217,-30},{-217,-8},{-247,7}});
        for(int i=0;i<5;++i)line(-289+i*7,-45,-289+i*7,7);
        p.setPen(Qt::NoPen);
        p.setBrush(ink.measureSelected);
        p.drawEllipse(focus,4.5,4.5);
        p.setBrush(Qt::NoBrush);
        pen(edge,1.8);
        p.drawArc(QRectF(-126,-47,252,94),185*16,151*16);
        line(115,19,102,20);
        line(115,19,113,31);
    }
    void reconstruction() {
        QPolygonF frame{{-143,-9},{-38,-57},{143,9},{38,57}};
        p.setBrush(Qt::NoBrush);
        for(auto v:frame) {
            pen(tint(blue,128),.9,Qt::DashLine);
            p.drawLine(v-QPointF(0,97),v+QPointF(0,97));
        }
        for (int i=-4;i<=4;++i) {
            pen(tint(blue,std::abs(i)==4?173:53),1);
            p.drawPolygon(frame.translated(0,i*24));
        }
        part();
        pen(tint(edge,215),1.45);
        p.setBrush(tint(edge,32));
        p.drawPolygon(frame);
        pen(tint(white,134),1,Qt::DashLine);
        line(143,9,185,9);
        line(185,-44,185,66);
        p.setBrush(Qt::NoBrush);
        for(int i=0;i<4;++i) {
            p.save();
            p.translate(205+i*13,8-i*4);
            p.shear(0,-.43);
            pen(tint(blue,i==3?205:104));
            p.setBrush(base);
            p.drawRect(QRectF(-38,-52,76,104));
            p.setBrush(tint(edge,68));
            p.drawEllipse(QPointF(),28,36);
            p.setBrush(base);
            p.drawEllipse(QPointF(),12,16);
            p.restore();
        }
        pen(tint(white,115),1,Qt::DashLine);
        line(-182,0,-143,-9);
        for(int i=0;i<6;++i) {
            p.save();
            p.translate(-249+i*9,-15+i*5);
            p.shear(0,.4);
            pen(tint(blue,95+i*20));
            p.setBrush(base);
            p.drawRect(QRectF(-39,-63,78,126));
            p.setBrush(tint(blue,50));
            p.drawRect(QRectF(-28,-38,56,10));
            p.drawRect(QRectF(-15,-28,30,56));
            p.drawRect(QRectF(-28,28,56,10));
            p.restore();
        }
    }
};
} // namespace

ProjectionDiagram::ProjectionDiagram(View view,QWidget *parent):QWidget(parent),view_(view) {
    setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Ignored);
    setObjectName("ProjectionDiagram");
    setView(view);
}
void ProjectionDiagram::setView(View view) {
    view_=view;
    setAccessibleName(view==View::Acquisition?i18n::tr("Scan geometry schematic"):i18n::tr("Reconstruction schematic"));
    update();
}
void ProjectionDiagram::paintEvent(QPaintEvent *) {
    QPainter p(this);
    const auto &ink=theme::visualPalette().overlay;
    const auto m=theme::metrics();
    const auto tokens=theme::tokens();
    const bool light=tokens.background.lightness()>tokens.text.lightness();
    const auto bg=light?tokens.background:tint(ink.hudBg,255);
    p.fillRect(rect(),bg);
    const int step=std::max(m.controlHeight,m.groupGap*2);
    p.setPen(tint(light?ink.hudHistBar:ink.caliperStroke,light?26:15));
    for(int x=width()/2%step;x<width();x+=step)p.drawLine(x,0,x,height());
    for(int y=height()/2%step;y<height();y+=step)p.drawLine(0,y,width(),y);
    const int margin=m.groupGap;
    const auto area=rect().adjusted(margin,margin,-margin,-margin);
    if (area.width()<=0 || area.height()<=0) return;
    p.setRenderHint(QPainter::Antialiasing);
    p.save();
    p.translate(rect().center());
    const auto s=std::min({width()/806.,height()/456.,1.6});
    p.scale(s,s);
    Draft draft{p,ink,bg};
    if(light) {
        draft.blue=ink.hudHistBar.darker(145);
        draft.edge=ink.caliperStroke.darker(175);
        draft.white=tokens.text;
    }
    if (view_==View::Acquisition) draft.acquisition();
    else draft.reconstruction();
    p.restore();
    if (height()<m.controlHeight*4) return;
    auto f=font();
    f.setPointSize(theme::tokens().secondaryPoint);
    p.setFont(f);
    p.setPen(light?tokens.secondaryText:ink.hudSubtleText);
    p.drawText(area,Qt::AlignTop|Qt::AlignLeft,p.fontMetrics().elidedText(accessibleName(),Qt::ElideRight,area.width()));
    const auto caption=view_==View::Acquisition ?
        i18n::tr("Source   /   Turntable   /   Detector") : i18n::tr("Projections   /   Volume   /   Slices");
    if(p.fontMetrics().horizontalAdvance(caption)<area.width())
        p.drawText(area,Qt::AlignBottom|Qt::AlignHCenter,caption);
}
} // namespace ct::ui
