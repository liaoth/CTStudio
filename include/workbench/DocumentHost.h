#pragma once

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
    void updateEmptyState();
protected:
    void resizeEvent(QResizeEvent *event) override;
private:
    ads::CDockManager *manager_ = nullptr;
    QToolButton *addButton_ = nullptr;
};

WORKBENCH_WIDGETS_API void sanitizeDocumentHostArea(
    ads::CDockManager *toolManager, ads::CDockWidget *hostDock);

} // namespace workbench
