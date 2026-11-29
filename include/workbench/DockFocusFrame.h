#pragma once
#include "Export.h"
#include <QColor>
#include <QObject>
#include <QPointer>

#include <functional>

class QWidget;
namespace ads { class CDockAreaWidget; class CDockManager; class CDockWidget; }

namespace workbench {
class WORKBENCH_WIDGETS_API DockFocusFrame : public QObject {
    Q_OBJECT
public:
    DockFocusFrame(ads::CDockManager *outer, ads::CDockManager *inner,
                   QObject *parent = nullptr);
    ~DockFocusFrame() override;
    void focusArea(ads::CDockAreaWidget *area);
    ads::CDockAreaWidget *activeArea() const;
    void setIgnoredArea(ads::CDockAreaWidget *area);
    void setAccent(QColor color);
    void setRadii(qreal panelRadius, qreal tabRadius);
    QColor accent() const { return accent_; }
    qreal panelRadius() const { return panelRadius_; }
    qreal tabRadius() const { return tabRadius_; }

    std::function<void(ads::CDockAreaWidget *)> onAreaFocused;
protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
private:
    bool belongsToWorkspace(ads::CDockAreaWidget *area) const;
    void scheduleRefresh();
    void refreshFrame();
    void updateFrameGeometry();
    QPointer<ads::CDockManager> outer_;
    QPointer<ads::CDockManager> inner_;
    QPointer<ads::CDockAreaWidget> ignoredArea_;
    QPointer<ads::CDockAreaWidget> area_;
    QPointer<QWidget> frame_;
    QPointer<ads::CDockWidget> focusedDock_;
    bool refreshPending_ = false;
    QColor accent_ = QColor(QStringLiteral("#8b7cf6"));
    qreal panelRadius_ = 6;
    qreal tabRadius_ = 4;
};
}
