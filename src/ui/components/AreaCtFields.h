#pragma once

#include "acquisition/AcquisitionService.h"
#include <QWidget>
#include <functional>

class QComboBox;
class QDoubleSpinBox;
class QPushButton;

namespace ct {
class AreaCtFields final : public QWidget {
public:
    explicit AreaCtFields(QWidget *parent);
    std::function<void()> changed;
    void apply(acq::ScanRecipe &recipe) const;
    bool confirm(const acq::ScanRecipe &recipe, const acq::IDetector &detector);
    void remember(const acq::PreviewImagePacket &packet, const acq::DetectorSnapshot &detector);

private:
    void review();
    void updateReviewText();
    QComboBox *trajectory_;
    QDoubleSpinBox *offset_, *pitch_, *speed_;
    QPushButton *review_;
    acq::PreviewImagePacket frame_;
    acq::AreaScanRoi roi_;
    int mode_ = -1;
    std::uint64_t revision_ = 0;
    bool reviewed_ = false;
};
} // namespace ct
