#pragma once
#include <QWidget>
#include <memory>
namespace ct {
namespace acq {
class AcquisitionRuntime;
}
class DetectorImagePage final : public QWidget {
    struct Impl;
    std::unique_ptr<Impl> d;

  public:
    explicit DetectorImagePage(acq::AcquisitionRuntime *runtime);
    ~DetectorImagePage() override;
    bool apply();
    void reset();
    void refreshFromRuntime();
};
} // namespace ct
