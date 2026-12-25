#pragma once

#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalTypes.h"
#include "ui/dialogs/BatchStudio.h"
#include "ui/dialogs/HelicalReconPreviewWidgets.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>

#include <atomic>
#include <memory>
#include <vector>

namespace ct {
class ImageCanvas;

namespace detail {

class HelicalReconStudioDialog final : public QDialog {
    Q_OBJECT
public:
    explicit HelicalReconStudioDialog(QWidget *parent = nullptr);
    ~HelicalReconStudioDialog() override;

    void setTaskHooks(BatchTaskHooks hooks) { hooks_ = std::move(hooks); }
    void loadDirectory(const QString &dirPath);

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    // Parameter tabs & synchronization (HelicalReconStudioParams.cpp)
    void buildParameterTabs();
    helical::HelicalGeometryParams readParamsFromUi() const;
    void applyParamsToUi(const helical::HelicalGeometryParams &p);
    helical::HelicalRoiBox readRoiFromUi() const;
    void applyRoiToUi(const helical::HelicalRoiBox &roi);
    helical::HelicalExportOptions readExportOptsFromUi() const;
    helical::HardwareProfile readHardwareProfile() const;
    helical::HardwareOverrides readHardwareOverrides() const;
    void refreshScheduleSummary();
    void updateAirModeControlStates();
    void syncRoiToCanvases();
    void syncPreviewZUi(double zMm);

    // Core UI & async workflows (HelicalReconStudio.cpp)
    void buildWorkspaceAndFooter();
    void setBusyState(bool busy, const QString &badgeText);
    void updateStatusTelemetry(const helical::ReconProgress &prog);
    void onBrowseInputDir();
    void onBrowseOutputDir();
    void onBrowseAirFile();
    void onLoadAndBuildScouts();
    void onRunAutoCor();
    void onPreviewSingleSlice();
    void onOpenSliceInMainWindow();
    void onStartBatchExport();
    void onCancelActiveWork();
    void updateSliceOverlayRoi();
    void showCorCandidateInCanvas(int index, bool preserveZoom);
    void setCorStripExpanded(bool expanded);

    // Header & left tabs
    QLabel *statusLed_ = nullptr;
    QLabel *statusBadge_ = nullptr;
    QTabWidget *paramTabs_ = nullptr;

    // Tab 1: Data & Geometry
    QLineEdit *inputDirEdit_ = nullptr;
    QLabel *datasetSummaryLabel_ = nullptr;
    QDoubleSpinBox *sodSpin_ = nullptr;
    QDoubleSpinBox *sddSpin_ = nullptr;
    QDoubleSpinBox *pixelSizeSpin_ = nullptr;
    QDoubleSpinBox *voxelSizeSpin_ = nullptr;
    QDoubleSpinBox *pitchSpin_ = nullptr;
    QDoubleSpinBox *turnsSpin_ = nullptr;
    QSpinBox *projsPerTurnSpin_ = nullptr;
    QSpinBox *totalFramesSpin_ = nullptr;
    QSpinBox *detRowsSpin_ = nullptr;
    QSpinBox *detColsSpin_ = nullptr;
    QComboBox *rotDirCombo_ = nullptr;
    QComboBox *helicalDirCombo_ = nullptr;
    QCheckBox *vFlipCheck_ = nullptr;
    QSpinBox *rebinRowsSpin_ = nullptr;
    QDoubleSpinBox *tdSmoothSpin_ = nullptr;
    QSpinBox *rawHeaderBytesSpin_ = nullptr;
    QCheckBox *rawBigEndianCheck_ = nullptr;

    // Tab 2: Air & COR
    QComboBox *airModeCombo_ = nullptr;
    QSpinBox *airStartSpin_ = nullptr;
    QSpinBox *airEndSpin_ = nullptr;
    QLineEdit *airFileEdit_ = nullptr;
    QPushButton *airBrowseBtn_ = nullptr;
    QDoubleSpinBox *airFixedSpin_ = nullptr;
    QCheckBox *airDriftCheck_ = nullptr;
    QSpinBox *airBorderSpin_ = nullptr;
    QLabel *airSummaryLabel_ = nullptr;

    QDoubleSpinBox *corSpin_ = nullptr;
    QCheckBox *corUseProjInitCheck_ = nullptr;
    QDoubleSpinBox *corCoarseHalfSpin_ = nullptr;
    QDoubleSpinBox *corCoarseStepSpin_ = nullptr;
    QDoubleSpinBox *corFineHalfSpin_ = nullptr;
    QDoubleSpinBox *corFineStepSpin_ = nullptr;
    QComboBox *corBinCombo_ = nullptr;
    QLabel *corResultLabel_ = nullptr;

    // Tab 3: ROI & Export
    QDoubleSpinBox *xMinSpin_ = nullptr;
    QDoubleSpinBox *xMaxSpin_ = nullptr;
    QDoubleSpinBox *yMinSpin_ = nullptr;
    QDoubleSpinBox *yMaxSpin_ = nullptr;
    QDoubleSpinBox *zMinSpin_ = nullptr;
    QDoubleSpinBox *zMaxSpin_ = nullptr;
    QLabel *volumeDimsLabel_ = nullptr;
    QDoubleSpinBox *previewZSpin_ = nullptr;
    QSlider *previewZSlider_ = nullptr;

    QLineEdit *outputDirEdit_ = nullptr;
    QLineEdit *filePrefixEdit_ = nullptr;
    QComboBox *bitDepthCombo_ = nullptr;
    QCheckBox *autoWindowCheck_ = nullptr;
    QDoubleSpinBox *floatMinSpin_ = nullptr;
    QDoubleSpinBox *floatMaxSpin_ = nullptr;
    QCheckBox *skipExistingCheck_ = nullptr;
    QCheckBox *writeMetaCheck_ = nullptr;

    // Tab 4: Hardware Scheduling
    QLabel *hwDetectedLabel_ = nullptr;
    QComboBox *hwProfileCombo_ = nullptr;
    QCheckBox *overrideSlabCheck_ = nullptr;
    QSpinBox *slabNzSpin_ = nullptr;
    QCheckBox *overrideReaderCheck_ = nullptr;
    QSpinBox *readerThreadsSpin_ = nullptr;
    QCheckBox *overrideWriterCheck_ = nullptr;
    QSpinBox *writerThreadsSpin_ = nullptr;
    QCheckBox *overrideCpuCheck_ = nullptr;
    QSpinBox *cpuThreadsSpin_ = nullptr;
    QLabel *hwScheduleSummaryLabel_ = nullptr;

    // Center workspace
    QTabWidget *viewTabs_ = nullptr;
    QComboBox *scoutOverlayCombo_ = nullptr;
    OrthogonalRoiCanvas *front0Canvas_ = nullptr;
    OrthogonalRoiCanvas *side90Canvas_ = nullptr;
    ImageCanvas *sliceCanvas_ = nullptr;
    QLabel *sliceInfoLabel_ = nullptr;
    QWidget *corStripPanel_ = nullptr;
    QPushButton *toggleCorStripBtn_ = nullptr;
    CorCandidateStripWidget *corStrip_ = nullptr;
    bool corStripExpanded_ = true;

    // Footer actions & progress
    QPushButton *loadBtn_ = nullptr;
    QPushButton *autoCorBtn_ = nullptr;
    QPushButton *previewBtn_ = nullptr;
    QPushButton *openMainBtn_ = nullptr;
    QPushButton *exportBtn_ = nullptr;
    QPushButton *stopBtn_ = nullptr;
    QProgressBar *progressBar_ = nullptr;
    QLabel *telemetryLabel_ = nullptr;

    // Runtime state
    helical::HardwareCaps hwCaps_;
    helical::DatasetScanInfo scanInfo_;
    helical::AirFieldCache airCache_;
    helical::OrthogonalScoutResult lastScouts_;
    std::vector<helical::CorCandidate> lastCorCandidates_;
    double lastCorZMm_ = 0.0;
    helical::ReconSliceResult lastSlice_;
    QString lastPreviewTempPath_;

    BatchTaskHooks hooks_;
    int activeShellTaskId_ = 0;
    std::shared_ptr<std::atomic<bool>> cancelFlag_;
    bool busy_ = false;
    bool syncingUi_ = false;
};

} // namespace detail
} // namespace ct
