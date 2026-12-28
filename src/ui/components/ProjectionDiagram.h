#pragma once

#include <QWidget>

namespace ct::ui {
// A schematic only. Never displays detector data, measurements or device state.
class ProjectionDiagram final : public QWidget {
public:
    enum class View { Acquisition, Reconstruction };
    explicit ProjectionDiagram(View view, QWidget *parent=nullptr);
    void setView(View view);
protected:
    void paintEvent(QPaintEvent *) override;
private:
    View view_;
};
} // namespace ct::ui
