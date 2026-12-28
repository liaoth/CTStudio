#pragma once
#include "AppSettingsTypes.h"
#include <QDialog>

namespace ct::ui {
class WorkstationSettingsPage final : public QDialog {
public:
    WorkstationSettingsPage(const WorkstationSettings &current,QWidget *parent);
    WorkstationSettings selection() const { return settings_; }
private:
    WorkstationSettings settings_;
};
}
