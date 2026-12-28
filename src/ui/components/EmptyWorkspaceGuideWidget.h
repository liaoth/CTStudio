#pragma once

#include <QWidget>
#include <memory>

class QLabel;
class QPushButton;
class QHBoxLayout;
namespace workbench { class WorkbenchShell; }
namespace ct::ui { class ProjectionDiagram; }

namespace ct {
class EmptyWorkspaceGuideWidget final : public QWidget {
public:
    EmptyWorkspaceGuideWidget(workbench::WorkbenchShell &,std::weak_ptr<bool>,QWidget *parent=nullptr);
    void setIntroduction(const QString &title,const QString &hint,bool reconstruction=false);
    QPushButton *addShortcut(const QString &text,const QString &icon,const QString &name);
protected:
    void resizeEvent(QResizeEvent *event) override;
    bool event(QEvent *ev) override;
private:
    void updateResponsiveLayout();
    QLabel *title_=nullptr,*hint_=nullptr;
    ui::ProjectionDiagram *diagram_=nullptr;
    QHBoxLayout *tasks_=nullptr,*images_=nullptr;
    bool updating_=false;
};
} // namespace ct
