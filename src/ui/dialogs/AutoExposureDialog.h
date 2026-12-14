#pragma once
#include "acquisition/AutoExposure.h"
#include <QDialog>
#include <functional>
class QCloseEvent;
class QComboBox;
class QDoubleSpinBox;
class QSpinBox;
class QCheckBox;
class QPushButton;
class QLabel;
class QProgressBar;
class QTableWidget;
class QPlainTextEdit;
class QTabWidget;
namespace ct {
namespace acq {class AcquisitionRuntime;}
class ImageCanvas;
class AutoExposureDialog final : public QDialog {
public:
    explicit AutoExposureDialog(acq::AcquisitionRuntime *,QWidget *parent=nullptr);
    void refreshFromRuntime();
    std::function<void(const acq::aeos::Profile &,const acq::aeos::Candidate &)> onParametersApplied;
protected:
    void closeEvent(QCloseEvent *) override;
private:
    void profiles();
    void prepare(bool append=false);
    void commitRegions();
    void drawRegions();
    void feedback(const acq::CommandResult &);
    acq::AcquisitionRuntime *runtime_;
    QComboBox *mode_,*profile_,*search_,*position_;
    QDoubleSpinBox *voltage_,*angle_;
    QSpinBox *budget_;
    QCheckBox *stationary_,*unchanged_;
    QPushButton *prepare_,*start_,*air_,*object_,*commit_,*move_,*append_,*verify_,*apply_,*import_,*refreeze_;
    QLabel *status_,*summary_,*regionInfo_,*profileInfo_;
    QLabel *environmentBadge_=nullptr;
    QProgressBar *progress_;
    QTableWidget *metrics_;
    QPlainTextEdit *report_;
    QTabWidget *tabs_;
    ImageCanvas *canvas_;
    acq::aeos::Regions draft_;
    std::uint64_t revision_=~std::uint64_t{0},epoch_=0;
    int selecting_=0;
    std::uint64_t pairGeneration_=0;
    int environment_=-1;
    int accessState_=-1;
    bool pendingApply_=false;
    bool roiDirty_=true;
};
}
