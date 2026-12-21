#pragma once

#include <QWidget>

#include <memory>

class QBoxLayout;
class QFrame;
class QHBoxLayout;
class QLabel;
class QPushButton;
class QScrollArea;
class QToolButton;
class QVBoxLayout;

namespace workbench {
class WorkbenchShell;
}

namespace ct {

// Responsive empty-workspace welcome guide mounted inside WorkbenchShell when
// no image documents are open.
class EmptyWorkspaceGuideWidget final : public QWidget {
public:
    EmptyWorkspaceGuideWidget(workbench::WorkbenchShell &shell,
                              std::weak_ptr<bool> weakAlive,
                              QWidget *parent = nullptr);

protected:
    void resizeEvent(QResizeEvent *event) override;
    bool event(QEvent *ev) override;
    bool eventFilter(QObject *watched, QEvent *ev) override;

private:
    void updateResponsiveLayout();

    QScrollArea *scroll_ = nullptr;
    QVBoxLayout *outerLay_ = nullptr;
    QHBoxLayout *centerRow_ = nullptr;
    QFrame *box_ = nullptr;
    QVBoxLayout *boxLay_ = nullptr;
    QToolButton *heroIcon_ = nullptr;
    QLabel *guideTitle_ = nullptr;
    QLabel *guideHint_ = nullptr;
    QBoxLayout *btnLayout_ = nullptr;
    QPushButton *openBtn_ = nullptr;
    QPushButton *rawBtn_ = nullptr;
    QPushButton *demoBtn_ = nullptr;
    bool updating_ = false;
};

} // namespace ct
