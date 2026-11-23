#pragma once

#include <QObject>
#include <QPointer>

class QWidget;
namespace ads { class CDockAreaWidget; class CDockManager; class CDockWidget; }

namespace ct {

// A paint-only frame shared by the outer tool docks and inner image docks.
// It never participates in ADS layout or mouse hit testing.
class DockFocusFrame final : public QObject {
    Q_OBJECT
public:
    DockFocusFrame(ads::CDockManager *outer, ads::CDockManager *inner,
                   QObject *parent = nullptr);
    ~DockFocusFrame() override;
    void focusArea(ads::CDockAreaWidget *area);
    ads::CDockAreaWidget *activeArea() const;
    void setIgnoredArea(ads::CDockAreaWidget *area);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    bool belongsToWorkspace(ads::CDockAreaWidget *area) const;
    void refreshFrame();
    void updateFrameGeometry();
    QPointer<ads::CDockManager> outer_;
    QPointer<ads::CDockManager> inner_;
    QPointer<ads::CDockAreaWidget> ignoredArea_;
    QPointer<ads::CDockAreaWidget> area_;
    QPointer<QWidget> frame_;
};

} // namespace ct
