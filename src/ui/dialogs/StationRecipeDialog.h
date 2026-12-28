#pragma once
#include <QDialog>
#include <QJsonObject>

namespace ct::ui {
class StationRecipeDialog final : public QDialog {
public:
    StationRecipeDialog(const QJsonObject &binding,QWidget *parent);
    bool recompute() const { return recompute_; }
    QJsonObject params() const { return result_; }
private:
    bool recompute_=false;
    QJsonObject result_;
};
}
