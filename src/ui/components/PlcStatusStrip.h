#pragma once
#include "acquisition/DomainTypes.h"
#include <QWidget>

class QLabel;
namespace ct {
class PlcStatusStrip final : public QWidget {
public:
    explicit PlcStatusStrip(bool compact=false,QWidget *parent=nullptr);
    void setSnapshot(const acq::PlcMotionSafetySnapshot &snapshot);
private:
    bool compact_;
    QLabel *door_;
    QLabel *emergency_;
    QLabel *interlock_;
};
}
