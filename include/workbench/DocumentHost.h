#pragma once

#include <QPointer>
#include <QWidget>
#include "Export.h"

class QToolButton;
class QResizeEvent;
namespace ads { class CDockManager; class CDockWidget; }

namespace workbench {

// An inner ADS manager separated from the outer tool-panel manager.
class WORKBENCH_WIDGETS_API DocumentHost : public QWidget {
    Q_OBJECT
public:
    explicit DocumentHost(ads::CDockManager *manager = nullptr,
                          QWidget *parent = nullptr);
    ads::CDockManager *dockManager() const { return manager_; }
    QToolButton *addButton() const { return addButton_; }
    void setEmptyPlaceholderWidget(QWidget *widget);
    QWidget *emptyPlaceholderWidget() const { return placeholder_.data(); }
    void updateEmptyState();
protected:
    void resizeEvent(QResizeEvent *event) override;
private:
    ads::CDockManager *manager_ = nullptr;
    QToolButton *addButton_ = nullptr;
    QPointer<QWidget> placeholder_;
};

WORKBENCH_WIDGETS_API void sanitizeDocumentHostArea(
    ads::CDockManager *toolManager, ads::CDockWidget *hostDock);

} // namespace workbench
