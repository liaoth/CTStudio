#pragma once

#include "processing/recon/ReconBatchQueue.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconTypes.h"
#include "ui/dialogs/BatchStudio.h"
#include "ui/dialogs/HelicalReconPreviewWidgets.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QWidget>

#include <atomic>
#include <memory>
#include <vector>

class QBoxLayout;
class QSplitter;

namespace ct {
class ImageCanvas;

namespace detail {

class HelicalReconStudioDialog final : public QWidget {
    Q_OBJECT
public:
    explicit HelicalReconStudioDialog(QWidget *parent = nullptr);
    ~HelicalReconStudioDialog() override;

    void setTaskHooks(BatchTaskHooks hooks) { hooks_ = std::move(hooks); }
    void loadDirectory(const QString &dirPath);
    void setModality(recon::ReconModality modality);
    bool isBusy() const noexcept { return busy_; }
    void stopAndCleanup();

    // Direct studio parameter & batch-queue accessors (also exercised by UI regression tests)
    recon::ReconGeometry readGeometryFromUi() const;
    void applyGeometryToUi(const recon::ReconGeometry &g);
    recon::ReconRoiBox readRoiFromUi() const;
    void applyRoiToUi(const recon::ReconRoiBox &roi);
    void setBatchQueueItems(std::vector<recon::BatchQueueItem> items, int editingRow = -1) {
        batchQueueItems_ = std::move(items);
        editingBatchRow_ = editingRow;
        refreshBatchQueueTable();
        if (batchQueueTable_ && editingRow >= 0 && editingRow < static_cast<int>(batchQueueItems_.size())) {
            batchQueueTable_->selectRow(editingRow);
        }
    }
    const std::vector<recon::BatchQueueItem> &batchQueueItems() const noexcept { return batchQueueItems_; }
    void saveConfigToBatchRow() { onBatchSaveConfigToRow(); }
    void applyGeometryToAllBatchRows() { onBatchApplyGeometryToAll(); }
    void loadBatchRowForEditingInUi(int row) { loadBatchItemForEditing(row); }
    void startBatchQueueToRootInUi(const QString &outRoot, bool retryFailedOnly = false) {
        if (batchOutputModeCombo_) {
            const int idx = batchOutputModeCombo_->findData(static_cast<int>(recon::BatchQueueOutputMode::UnifiedRoot));
            if (idx >= 0) batchOutputModeCombo_->setCurrentIndex(idx);
        }
        if (batchOutputRootEdit_) batchOutputRootEdit_->setText(outRoot);
        startBatchQueueExecution(retryFailedOnly);
    }
    void selectBatchRow(int row) {
        if (batchQueueTable_ && row >= 0 && row < batchQueueTable_->rowCount()) batchQueueTable_->selectRow(row);
    }
    void removeSelectedBatchRow() { onBatchRemoveSelected(); }
    void clearBatchQueue() { onBatchClearAll(); }
    void setCenterPolicyInUi(recon::ReconCenterPolicy policy) {
        if (!centerPolicyCombo_) return;
        const int idx = centerPolicyCombo_->findData(static_cast<int>(policy));
        if (idx >= 0) centerPolicyCombo_->setCurrentIndex(idx);
    }
    recon::ReconCenterPolicy centerPolicyInUi() const {
        return centerPolicyCombo_
                   ? static_cast<recon::ReconCenterPolicy>(centerPolicyCombo_->currentData().toInt())
                   : recon::ReconCenterPolicy::AutoCalibrate;
    }
    bool isAutoCorButtonEnabled() const { return autoCorBtn_ && autoCorBtn_->isEnabled(); }
    bool isCenterEditLocked() const {
        const bool spinsLocked = (!corSpin_ || !corSpin_->isEnabled()) && (!vCenterSpin_ || !vCenterSpin_->isEnabled());
        bool nudgesLocked = !corNudgeBtns_.empty();
        for (const QPushButton *b : corNudgeBtns_) {
            if (b && b->isEnabled()) nudgesLocked = false;
        }
        return spinsLocked && nudgesLocked;
    }
    QString centerSourceTextInUi() const { return centerSourceLabel_ ? centerSourceLabel_->text() : QString(); }
    QString corResultTextInUi() const { return corResultLabel_ ? corResultLabel_->text() : QString(); }
    QSize centerSourceLabelSizeInUi() const { return centerSourceLabel_ ? centerSourceLabel_->size() : QSize(); }
    QSize corResultLabelSizeInUi() const { return corResultLabel_ ? corResultLabel_->size() : QSize(); }
    bool isCenterSourceVisibleInUi() const { return centerSourceLabel_ && centerSourceLabel_->isVisible(); }
    bool isCorResultVisibleInUi() const { return corResultLabel_ && corResultLabel_->isVisible(); }
    bool isExportButtonEnabled() const { return exportBtn_ && exportBtn_->isEnabled(); }
    bool isPreviewButtonEnabled() const { return previewBtn_ && previewBtn_->isEnabled(); }
    bool isOpenInMainWindowEnabled() const { return openMainBtn_ && openMainBtn_->isEnabled(); }
    bool isHardwareGeomLockedInUi() const { return sodSpin_ && !sodSpin_->isEnabled() && vFlipCheck_ && !vFlipCheck_->isEnabled(); }
    bool hasScoutCanvasImageInUi() const {
        return (front0Canvas_ && front0Canvas_->hasScout()) || (side90Canvas_ && side90Canvas_->hasScout());
    }
    bool hasSliceCanvasImageInUi() const;
    QImage frontScoutRenderedImageInUi() const { return front0Canvas_ ? front0Canvas_->renderedCompositeImage() : QImage(); }
    QImage sideScoutRenderedImageInUi() const { return side90Canvas_ ? side90Canvas_->renderedCompositeImage() : QImage(); }
    QString loadedV1RunIdInUi() const { return scanInfo_.valid ? scanInfo_.sessionV1RunId : QString(); }
    QString loadedV1Sha256InUi() const { return scanInfo_.valid ? scanInfo_.sessionV1Sha256 : QString(); }
    QString inputDirTextInUi() const { return inputDirEdit_ ? inputDirEdit_->text() : QString(); }
    QString statusBadgeTextInUi() const { return statusBadge_ ? statusBadge_->text() : QString(); }
    QString telemetryTextInUi() const { return telemetryLabel_ ? telemetryLabel_->text() : QString(); }
    bool isStudioBusy() const noexcept { return busy_; }
    void selectParamTabInUi(int idx) { if (paramTabs_ && idx >= 0 && idx < paramTabs_->count()) paramTabs_->setCurrentIndex(idx); }
    void selectViewTabInUi(int idx) { if (viewTabs_ && idx >= 0 && idx < viewTabs_->count()) viewTabs_->setCurrentIndex(idx); }
    void setVoxelSizeInUi(double v) { if (voxelSizeSpin_) voxelSizeSpin_->setValue(v); }
    void setUCorInUi(double u) { if (corSpin_) corSpin_->setValue(u); }
    void setVCenterInUi(double v) { if (vCenterSpin_) vCenterSpin_->setValue(v); }
    void setPreviewZInUi(double zMm) { syncPreviewZUi(zMm); }
    void setRoiBoxInUi(const recon::ReconRoiBox &roi) { applyRoiToUi(roi); }
    bool isDatasetLoadedInUi() const noexcept { return scanInfo_.valid; }
    void triggerAutoCorInUi() { onRunAutoCor(); }
    void triggerPreviewSliceInUi() { onPreviewSingleSlice(); }
    QSize lastPreviewSliceSizeInUi() const { return lastSlice_.ok ? QSize(lastSlice_.width, lastSlice_.height) : QSize(); }
    std::vector<float> lastPreviewSlicePixelsInUi() const { return lastSlice_.ok ? lastSlice_.pixels : std::vector<float>{}; }
    QString lastPreviewBackendUsedInUi() const { return lastSlice_.ok ? lastSlice_.backendUsed : QString(); }
    QString sliceInfoTextInUi() const { return sliceInfoLabel_ ? sliceInfoLabel_->text() : QString(); }
    void setRingControlsInUi(bool enabled, recon::RingRemovalMethod method, double strength = 0.65, int radiusPx = 5) {
        if (ringEnableCheck_) ringEnableCheck_->setChecked(enabled);
        if (ringMethodCombo_) {
            const int idx = ringMethodCombo_->findData(static_cast<int>(method));
            if (idx >= 0) ringMethodCombo_->setCurrentIndex(idx);
        }
        if (ringStrengthSpin_) ringStrengthSpin_->setValue(strength);
        if (ringRadiusSpin_) ringRadiusSpin_->setValue(radiusPx);
    }
    void setBhcEnabledInUi(bool enabled) { if (bhcEnableCheck_) bhcEnableCheck_->setChecked(enabled); }
    void setBhcMethodInUi(recon::BeamHardeningMethod m) {
        if (!bhcMethodCombo_) return;
        const int idx = bhcMethodCombo_->findData(static_cast<int>(m));
        if (idx >= 0) bhcMethodCombo_->setCurrentIndex(idx);
    }
    void setBhcPresetInUi(recon::BhcMaterialPreset p) {
        if (!bhcPresetCombo_) return;
        const int idx = bhcPresetCombo_->findData(static_cast<int>(p));
        if (idx >= 0) bhcPresetCombo_->setCurrentIndex(idx);
    }
    void setBhcStrengthInUi(double pct) { if (bhcStrengthSpin_) bhcStrengthSpin_->setValue(pct); }
    void setBhcPolyCoeffsInUi(double c0, double c1, double c2) {
        if (bhcC0Spin_) bhcC0Spin_->setValue(c0);
        if (bhcC1Spin_) bhcC1Spin_->setValue(c1);
        if (bhcC2Spin_) bhcC2Spin_->setValue(c2);
    }
    void setExportBitDepthInUi(recon::OutputBitDepth bd) {
        if (!bitDepthCombo_) return;
        const int idx = bitDepthCombo_->findData(static_cast<int>(bd));
        if (idx >= 0) bitDepthCombo_->setCurrentIndex(idx);
    }
    void setAutoWindowInUi(bool on) { if (autoWindowCheck_) autoWindowCheck_->setChecked(on); }
    void startStudioExportToDir(const QString &outDir) {
        if (outputDirEdit_) outputDirEdit_->setText(outDir);
        onStartBatchExport();
    }

protected:
    void closeEvent(QCloseEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
    void applyResponsiveLayout(int currentWidth);
    // Parameter tabs & synchronization (HelicalReconStudioParams.cpp + ReconStudioCbctParams.cpp + ReconStudioArtifactsTab.cpp)
    void buildParameterTabs();
    QWidget *buildModalityBar();
    void buildCbctGeometrySection(QFormLayout *fGeom);
    void buildFanClGeometrySections(QFormLayout *fGeom);
    void buildDarkFieldSection(QFormLayout *fCor);
    void buildArtifactsTab();
    void readFanClGeometryFromUi(recon::ReconGeometry *g) const;
    void applyFanClGeometryToUi(const recon::ReconGeometry &g);
    void readArtifactsFromUi(recon::ArtifactPipelineOptions *art) const;
    void applyArtifactsToUi(const recon::ArtifactPipelineOptions &art);
    void updateModalityControlStates();
    void updateDarkModeControlStates();
    void updateArtifactControlStates();
    void onBrowseDarkFile();
    void onBrowseAnglesCsv();
    void onBrowseSinogramFile();
    void onBrowseModularPosesCsv();
    void onRunAutoBhc();

    recon::ReconExportOptions readExportOptsFromUi() const;
    recon::ReconModality readModalityFromUi() const;
    recon::ReconBackendKind readBackendFromUi() const;
    recon::HardwareProfile readHardwareProfile() const;
    recon::HardwareOverrides readHardwareOverrides() const;
    void refreshScheduleSummary();
    void updateRawSizeValidation();
    void updateAirModeControlStates();
    void updateV1ArchiveFieldLocks();
    void updateCenterPolicyUi();
    bool isLoadedInputMatchingCurrentDir() const;
    void clearPreviewAndCorState();
    void clearLoadedDatasetState(const QString &reasonSummary);
    void syncRoiToCanvases();
    void syncPreviewZUi(double zMm);

    // Core UI & async workflows (HelicalReconStudio.cpp + HelicalReconStudioActions.cpp)
    void buildWorkspaceAndFooter();
    void setBusyState(bool busy, const QString &badgeText);
    void updateStatusTelemetry(const recon::ReconProgress &prog);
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

    // Automated multi-scan batch queue tab (ReconStudioBatchQueue.cpp)
    void buildBatchQueueTab();
    void addScanDirectoriesToBatchQueue(const QStringList &dirs);
    void refreshBatchQueueTable();
    void updateBatchQueueRow(int row);
    void updateBatchQueueControls();
    void onBatchAddScanDir();
    void onBatchScanParentDir();
    void onBatchBrowseOutputRoot();
    void onBatchMoveUp();
    void onBatchMoveDown();
    void onBatchRemoveSelected();
    void onBatchClearAll();
    void onBatchOpenSelectedOutput();
    void onBatchLoadSelectedInStudio();
    void loadBatchItemForEditing(int row);
    void onBatchSaveConfigToRow();
    void onBatchApplyGeometryToAll();
    void startBatchQueueExecution(bool retryFailedOnly);

    // Header, modality switcher & left tabs
    QSplitter *mainSplitter_ = nullptr;
    QSplitter *rightSplitter_ = nullptr;
    QBoxLayout *footerButtonsLayout_ = nullptr;
    QLabel *scoutHintLabel_ = nullptr;
    bool compactLayout_ = false;
    QLabel *statusLed_ = nullptr;
    QLabel *statusBadge_ = nullptr;
    QComboBox *modalityCombo_ = nullptr;
    QComboBox *backendCombo_ = nullptr;
    QLabel *modalityNoticeLabel_ = nullptr;
    QTabWidget *paramTabs_ = nullptr;

    // Tab 1: Data & Geometry
    QLineEdit *inputDirEdit_ = nullptr;
    QLabel *datasetSummaryLabel_ = nullptr;
    QDoubleSpinBox *sodSpin_ = nullptr;
    QDoubleSpinBox *sddSpin_ = nullptr;
    QDoubleSpinBox *pixelSizeSpin_ = nullptr;
    QDoubleSpinBox *voxelSizeSpin_ = nullptr;
    QSpinBox *totalFramesSpin_ = nullptr;
    QSpinBox *detRowsSpin_ = nullptr;
    QSpinBox *detColsSpin_ = nullptr;
    QComboBox *rotDirCombo_ = nullptr;
    QCheckBox *vFlipCheck_ = nullptr;
    QSpinBox *rawHeaderBytesSpin_ = nullptr;
    QComboBox *rawPixelTypeCombo_ = nullptr;
    QCheckBox *rawBigEndianCheck_ = nullptr;
    QCheckBox *rawForceBinaryCheck_ = nullptr;
    QLabel *rawSizeValidationLabel_ = nullptr;

    // Modality-specific geometry containers
    QWidget *helicalGeomPanel_ = nullptr;
    QDoubleSpinBox *pitchSpin_ = nullptr;
    QDoubleSpinBox *turnsSpin_ = nullptr;
    QSpinBox *projsPerTurnSpin_ = nullptr;
    QComboBox *helicalDirCombo_ = nullptr;
    QSpinBox *rebinRowsSpin_ = nullptr;
    QDoubleSpinBox *tdSmoothSpin_ = nullptr;

    QWidget *cbctGeomPanel_ = nullptr;
    QDoubleSpinBox *vCenterSpin_ = nullptr;
    QDoubleSpinBox *detTiltSpin_ = nullptr;
    QDoubleSpinBox *startAngleSpin_ = nullptr;
    QDoubleSpinBox *angularSpanSpin_ = nullptr;
    QLineEdit *anglesCsvEdit_ = nullptr;
    QPushButton *anglesCsvBrowseBtn_ = nullptr;
    QComboBox *shortScanCombo_ = nullptr;
    QCheckBox *offsetScanCheck_ = nullptr;
    QComboBox *filterKernelCombo_ = nullptr;
    QComboBox *projectorModelCombo_ = nullptr;

    QWidget *fanGeomPanel_ = nullptr;
    QComboBox *fanDetectorTypeCombo_ = nullptr;
    QComboBox *fanInputLayoutCombo_ = nullptr;
    QPushButton *fanOpenSinogramBtn_ = nullptr;

    QWidget *clGeomPanel_ = nullptr;
    QComboBox *clTrajectoryCombo_ = nullptr;
    QDoubleSpinBox *clTiltSpin_ = nullptr;
    QComboBox *clAlgorithmCombo_ = nullptr;
    QSpinBox *clIterationsSpin_ = nullptr;
    QDoubleSpinBox *clTvSpin_ = nullptr;
    QLineEdit *clPosesCsvEdit_ = nullptr;
    QPushButton *clPosesCsvBrowseBtn_ = nullptr;

    // Tab 2: Dark / Air / COR
    QComboBox *darkModeCombo_ = nullptr;
    QLineEdit *darkFileEdit_ = nullptr;
    QPushButton *darkBrowseBtn_ = nullptr;
    QDoubleSpinBox *darkFixedSpin_ = nullptr;

    QComboBox *airModeCombo_ = nullptr;
    QSpinBox *airStartSpin_ = nullptr;
    QSpinBox *airEndSpin_ = nullptr;
    QLineEdit *airFileEdit_ = nullptr;
    QPushButton *airBrowseBtn_ = nullptr;
    QDoubleSpinBox *airFixedSpin_ = nullptr;
    QCheckBox *airDriftCheck_ = nullptr;
    QSpinBox *airBorderSpin_ = nullptr;
    QLabel *airSummaryLabel_ = nullptr;

    QComboBox *centerPolicyCombo_ = nullptr;
    QLabel *centerSourceLabel_ = nullptr;
    QDoubleSpinBox *corSpin_ = nullptr;
    std::vector<QPushButton *> corNudgeBtns_;
    QCheckBox *corUseProjInitCheck_ = nullptr;
    QDoubleSpinBox *corCoarseHalfSpin_ = nullptr;
    QDoubleSpinBox *corCoarseStepSpin_ = nullptr;
    QDoubleSpinBox *corFineHalfSpin_ = nullptr;
    QDoubleSpinBox *corFineStepSpin_ = nullptr;
    QComboBox *corBinCombo_ = nullptr;
    QLabel *corResultLabel_ = nullptr;

    // Tab 3: Artifact Correction (RAR / BHC / MAR reserved)
    QCheckBox *ringEnableCheck_ = nullptr;
    QComboBox *ringMethodCombo_ = nullptr;
    QDoubleSpinBox *ringStrengthSpin_ = nullptr;
    QSpinBox *ringRadiusSpin_ = nullptr;

    QCheckBox *bhcEnableCheck_ = nullptr;
    QComboBox *bhcMethodCombo_ = nullptr;
    QComboBox *bhcPresetCombo_ = nullptr;
    QSlider *bhcStrengthSlider_ = nullptr;
    QDoubleSpinBox *bhcStrengthSpin_ = nullptr;
    QPushButton *bhcAutoEstimateBtn_ = nullptr;
    QLabel *bhcHintLabel_ = nullptr;
    QWidget *bhcDualPanel_ = nullptr;
    QCheckBox *bhcDualAutoThreshCheck_ = nullptr;
    QDoubleSpinBox *bhcDualThreshSpin_ = nullptr;
    QSpinBox *bhcDualIterSpin_ = nullptr;
    QPushButton *bhcAdvancedToggleBtn_ = nullptr;
    QWidget *bhcAdvancedPanel_ = nullptr;
    QDoubleSpinBox *bhcC0Spin_ = nullptr;
    QDoubleSpinBox *bhcC1Spin_ = nullptr;
    QDoubleSpinBox *bhcC2Spin_ = nullptr;

    QCheckBox *marEnableCheck_ = nullptr;
    QComboBox *marMethodCombo_ = nullptr;
    QCheckBox *marAutoThreshCheck_ = nullptr;
    QDoubleSpinBox *marThresholdSpin_ = nullptr;
    QSlider *marStrengthSlider_ = nullptr;
    QDoubleSpinBox *marStrengthSpin_ = nullptr;
    QSpinBox *marDilationSpin_ = nullptr;
    QLabel *artifactNoticeLabel_ = nullptr;

    // Tab 4: ROI & Export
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

    // Tab 5: Hardware Scheduling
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

    // Batch Queue tab controls
    QTableWidget *batchQueueTable_ = nullptr;
    QPushButton *batchAddDirBtn_ = nullptr;
    QPushButton *batchScanParentBtn_ = nullptr;
    QPushButton *batchMoveUpBtn_ = nullptr;
    QPushButton *batchMoveDownBtn_ = nullptr;
    QPushButton *batchRemoveBtn_ = nullptr;
    QPushButton *batchClearBtn_ = nullptr;
    QComboBox *batchOutputModeCombo_ = nullptr;
    QLineEdit *batchOutputRootEdit_ = nullptr;
    QPushButton *batchOutputRootBrowseBtn_ = nullptr;
    QDoubleSpinBox *batchExpandZSpin_ = nullptr;
    QCheckBox *batchFallbackCorCheck_ = nullptr;
    QPushButton *batchStartBtn_ = nullptr;
    QPushButton *batchRetryFailedBtn_ = nullptr;
    QPushButton *batchOpenOutBtn_ = nullptr;
    QPushButton *batchLoadSelectedBtn_ = nullptr;
    QPushButton *batchSaveEditingBtn_ = nullptr;
    QPushButton *batchApplyParamsAllBtn_ = nullptr;
    QLabel *batchEditingLabel_ = nullptr;
    QLabel *batchSummaryLabel_ = nullptr;
    std::vector<recon::BatchQueueItem> batchQueueItems_;
    recon::BatchQueueOutputMode lastBatchOutMode_ = recon::BatchQueueOutputMode::UnifiedRoot;
    QString lastBatchOutRoot_;
    bool syncingBatchTable_ = false;
    int editingBatchRow_ = -1;
    bool keepUiParamsOnNextLoad_ = false;
    bool pendingBatchEditApply_ = false;
    double editingLoadedCorPx_ = 0.0;
    recon::ReconRoiBox editingLoadedRoi_;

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
    recon::HardwareCaps hwCaps_;
    recon::ReconDatasetInfo scanInfo_;
    QString scanInputRootDir_;
    recon::DarkFlatCache darkFlatCache_;
    std::vector<double> loadedAnglesDeg_;
    std::vector<recon::ModularViewPose> loadedModularPoses_;
    recon::ReconGeometry baseGeometry_;
    recon::OrthogonalScoutResult lastScouts_;
    std::vector<recon::CorCandidate> lastCorCandidates_;
    double lastCorZMm_ = 0.0;
    recon::ReconSliceResult lastSlice_;
    QString lastPreviewTempPath_;

    BatchTaskHooks hooks_;
    int activeShellTaskId_ = 0;
    std::shared_ptr<std::atomic<bool>> cancelFlag_;
    std::shared_ptr<std::atomic<bool>> dialogAlive_ = std::make_shared<std::atomic<bool>>(true);
    bool busy_ = false;
    bool syncingUi_ = false;
    quint64 loadGeneration_ = 0;
};

} // namespace detail
} // namespace ct
