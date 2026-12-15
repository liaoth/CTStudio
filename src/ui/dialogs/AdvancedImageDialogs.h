#pragma once

#include "processing/BatchProcessing.h"
#include "processing/CalibrationAlgorithms.h"
#include "processing/FrequencyAndMultiImage.h"
#include "processing/ItkAlgorithms.h"
#include "processing/ProcessingPresetStore.h"

#include <QPointer>
#include <QVector>
#include <QWidget>

#include <atomic>
#include <functional>
#include <thread>
#include <vector>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QHideEvent;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QSpinBox;
class QTabWidget;
class QTableWidget;

namespace ct {

class ImageWindow;
class FftSpectrumWidget;

// Helper struct representing an open ImageWindow for multi-image dialogs
struct OpenWindowEntry {
    QString id;
    QString title;
    ImageWindow *window = nullptr;
};

using ActiveWindowGetter = std::function<ImageWindow *()>;
using OpenWindowsGetter = std::function<std::vector<OpenWindowEntry>()>;
using CreateResultWindowCallback = std::function<void(const QImage &, const QString &, const QString &)>;

// ============================================================================
// 1. CalibrationDialog (Dark / Flat / Defect Map / Multi-Frame Avg / Live Soft Calib)
// ============================================================================
class CalibrationDialog final : public QWidget {
    Q_OBJECT
public:
    explicit CalibrationDialog(ActiveWindowGetter activeWindowGetter,
                               OpenWindowsGetter openWindowsGetter,
                               CreateResultWindowCallback createWindowCb,
                               QWidget *parent = nullptr);
    ~CalibrationDialog() override;

    void syncActiveWindow();
    void selectTab(int index); // 0=Dark/Flat, 1=Defect BPM, 2=Multi-Frame Avg & Live

    std::function<void(const QString &, bool)> onStatusFeedback;
    std::function<quint64(const QString &, int, std::function<void()>)> onTaskBegin;
    std::function<void(quint64, int, const QString &)> onTaskUpdate;
    std::function<void(quint64)> onTaskFinish;

protected:
    void hideEvent(QHideEvent *event) override;

private:
    void clearOverlayWindow();
    void refreshMapSummary();
    void loadOrBuildDark(bool fromActiveWindow);
    void loadOrBuildFlat(bool fromActiveWindow);
    void exportMasterMap(bool isFlat);
    void runOfflineCalibration(bool dark, bool flat, bool defect);
    void runDefectAutoDetect();
    void updateDefectOverlayOnCanvas();
    void runOfflineFrameAverage(bool fromOpenWindows);
    void pushLiveOptionsToActiveWindow();

    ActiveWindowGetter activeWindowGetter_;
    OpenWindowsGetter openWindowsGetter_;
    CreateResultWindowCallback createWindowCb_;
    std::uint64_t calibInstanceId_ = 0;
    QVector<quint64> activeCalibTaskIds_;
    QPointer<ImageWindow> overlayWindow_;

    QTabWidget *tabs_ = nullptr;
    QLabel *targetWindowLabel_ = nullptr;
    QLabel *darkInfoLabel_ = nullptr;
    QLabel *flatInfoLabel_ = nullptr;
    QLabel *defectInfoLabel_ = nullptr;
    QLabel *statusLabel_ = nullptr;

    QComboBox *refSynthModeCombo_ = nullptr;
    QDoubleSpinBox *targetMeanSpin_ = nullptr;

    // Defect BPM controls
    QCheckBox *detDeadCheck_ = nullptr;
    QCheckBox *detHotCheck_ = nullptr;
    QCheckBox *detLocalCheck_ = nullptr;
    QCheckBox *detLinesCheck_ = nullptr;
    QDoubleSpinBox *detSigmaSpin_ = nullptr;
    QCheckBox *previewOverlayCheck_ = nullptr;
    QComboBox *repairModeCombo_ = nullptr;

    // Multi-frame avg & live preview controls
    QComboBox *avgModeCombo_ = nullptr;
    QCheckBox *avgOpenNewWinCheck_ = nullptr;
    QCheckBox *liveDarkCheck_ = nullptr;
    QCheckBox *liveFlatCheck_ = nullptr;
    QCheckBox *liveDefectCheck_ = nullptr;
    QCheckBox *liveSlideAvgCheck_ = nullptr;
    QSpinBox *liveSlideWinSpin_ = nullptr;
};

// ============================================================================
// 2. FftFilterDialog (Interactive 2D Spectrum + Click-to-Add Symmetric Notch)
// ============================================================================
class FftFilterDialog final : public QWidget {
    Q_OBJECT
public:
    explicit FftFilterDialog(ActiveWindowGetter activeWindowGetter,
                             QWidget *parent = nullptr);

    void syncActiveWindow();

    std::function<void(const QString &, bool)> onStatusFeedback;
    std::function<quint64(const QString &, int, std::function<void()>)> onTaskBegin;
    std::function<void(quint64, int, const QString &)> onTaskUpdate;
    std::function<void(quint64)> onTaskFinish;

private:
    void recomputeSpectrumPreview();
    proc::FftFilterOptions collectOptions() const;
    void runFftFilter();
    void syncButtons();

    ActiveWindowGetter activeWindowGetter_;
    QString lastSpectrumSourceKey_;
    std::uint64_t fftReqGen_ = 0;

    QLabel *targetWindowLabel_ = nullptr;
    FftSpectrumWidget *spectrumWidget_ = nullptr;
    QLabel *notchSummaryLabel_ = nullptr;
    QComboBox *typeCombo_ = nullptr;
    QComboBox *profileCombo_ = nullptr;
    QDoubleSpinBox *d0Spin_ = nullptr;
    QDoubleSpinBox *d1Spin_ = nullptr;
    QSpinBox *orderSpin_ = nullptr;
    QDoubleSpinBox *notchRadiusSpin_ = nullptr;
    QCheckBox *preserveDcCheck_ = nullptr;
    QCheckBox *logScaleCheck_ = nullptr;
    QCheckBox *applyOnRawCheck_ = nullptr;
    QLabel *resultLabel_ = nullptr;
    QPushButton *applyBtn_ = nullptr;
    QPushButton *cancelBtn_ = nullptr;
    QPushButton *compareBtn_ = nullptr;
    QPushButton *undoBtn_ = nullptr;
    QPushButton *redoBtn_ = nullptr;
};

// ============================================================================
// 3. PresetRecipeDialog (Multi-Step Linear Processing Recipes + Batch Apply)
// ============================================================================
class PresetRecipeDialog final : public QWidget {
    Q_OBJECT
public:
    explicit PresetRecipeDialog(ActiveWindowGetter activeWindowGetter,
                                QWidget *parent = nullptr);
    ~PresetRecipeDialog() override;

    void syncActiveWindow();

    std::function<void(const QString &, bool)> onStatusFeedback;
    std::function<quint64(const QString &, int, std::function<void()>)> onTaskBegin;
    std::function<void(quint64, int, const QString &)> onTaskUpdate;
    std::function<void(quint64)> onTaskFinish;

private:
    void reloadRecipeList(const QString &selectId = {});
    void loadRecipeIntoEditor(const proc::ProcessingRecipePreset &recipe);
    proc::ProcessingRecipePreset collectRecipeFromEditor() const;
    void refreshStepsTable();
    void editSelectedStepParams();
    void applyCurrentRecipeToActiveWindow();
    void batchApplyCurrentRecipe();

    ActiveWindowGetter activeWindowGetter_;
    proc::ProcessingRecipePreset editingRecipe_;

    QLabel *targetWindowLabel_ = nullptr;
    QListWidget *recipeList_ = nullptr;
    QLineEdit *nameEdit_ = nullptr;
    QLineEdit *descEdit_ = nullptr;
    QTableWidget *stepsTable_ = nullptr;
    QComboBox *addAlgoCombo_ = nullptr;

    QCheckBox *applyDisplayCheck_ = nullptr;
    QCheckBox *autoWlCheck_ = nullptr;
    QDoubleSpinBox *gammaSpin_ = nullptr;
    QCheckBox *invertCheck_ = nullptr;

    QCheckBox *applyOnRawCheck_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    std::uint64_t batchJobId_ = 0;
    quint64 batchTaskId_ = 0;
    QPushButton *deleteRecipeBtn_ = nullptr;
    QPushButton *runBtn_ = nullptr;
};

// ============================================================================
// 4. MultiImageStudioDialog (ITK Registration + OpenCV/16-bit Stitching + HDR)
// ============================================================================
class MultiImageStudioDialog final : public QWidget {
    Q_OBJECT
public:
    explicit MultiImageStudioDialog(ActiveWindowGetter activeWindowGetter,
                                    OpenWindowsGetter openWindowsGetter,
                                    CreateResultWindowCallback createWindowCb,
                                    QWidget *parent = nullptr);
    ~MultiImageStudioDialog() override;

    void syncOpenWindows();
    void selectTab(int index); // 0=ITK Registration, 1=Stitching, 2=HDR Fusion

    std::function<void(const QString &, bool)> onStatusFeedback;
    std::function<quint64(const QString &, int, std::function<void()>)> onTaskBegin;
    std::function<void(quint64, int, const QString &)> onTaskUpdate;
    std::function<void(quint64)> onTaskFinish;
    std::function<void(const proc::BatchProcessingPlan &)> onSendToBatchRequested;

private:
    struct InputItem {
        QString label;
        bool isFile = false;
        QString filePath;
        QString windowId;
    };

    cv::Mat resolveInputMat(const InputItem &item, QString *error) const;
    void addInputsFromOpenWindows(QListWidget *list, std::vector<InputItem> &store);
    void addInputsFromFiles(QListWidget *list, std::vector<InputItem> &store);
    void refreshInputListWidget(QListWidget *list, const std::vector<InputItem> &store);

    void runRegistration();
    void updateRegComparisonPreview();
    void commitRegOutputToWindow(bool openNew);
    void runStitching();
    void runHdrFusion();
    void stopWorker();

    ActiveWindowGetter activeWindowGetter_;
    OpenWindowsGetter openWindowsGetter_;
    CreateResultWindowCallback createWindowCb_;

    std::uint64_t studioInstanceId_ = 0;
    std::uint64_t activeJobId_ = 0;
    quint64 activeTaskId_ = 0;

    QTabWidget *tabs_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QPushButton *cancelBtn_ = nullptr;

    // Tab 0: ITK Registration
    QComboBox *regFixedCombo_ = nullptr;
    QComboBox *regMovingCombo_ = nullptr;
    QLineEdit *regFixedFileEdit_ = nullptr;
    QLineEdit *regMovingFileEdit_ = nullptr;
    QComboBox *regTransformCombo_ = nullptr;
    QComboBox *regMetricCombo_ = nullptr;
    QSpinBox *regItersSpin_ = nullptr;
    QSpinBox *regLevelsSpin_ = nullptr;
    QComboBox *regCompareCombo_ = nullptr;
    QLabel *regPreviewLabel_ = nullptr;
    QPushButton *regRunBtn_ = nullptr;
    QPushButton *regOpenNewBtn_ = nullptr;
    QPushButton *regApplyActiveBtn_ = nullptr;
    cv::Mat lastRegFixed_;
    cv::Mat lastRegAligned_;
    QString lastRegSummary_;

    // Tab 1: Stitching
    std::vector<InputItem> stitchItems_;
    QListWidget *stitchList_ = nullptr;
    QComboBox *stitchModeCombo_ = nullptr;
    QComboBox *stitchBlendCombo_ = nullptr;
    QSpinBox *stitchGridColsSpin_ = nullptr;
    QDoubleSpinBox *stitchOverlapSpin_ = nullptr;
    QCheckBox *stitchGainCheck_ = nullptr;
    QCheckBox *stitchManualCheck_ = nullptr;
    QDoubleSpinBox *stitchStepXSpin_ = nullptr;
    QDoubleSpinBox *stitchStepYSpin_ = nullptr;
    QPushButton *stitchRunBtn_ = nullptr;

    // Tab 2: HDR Fusion
    std::vector<InputItem> hdrItems_;
    QListWidget *hdrList_ = nullptr;
    QComboBox *hdrModeCombo_ = nullptr;
    QComboBox *hdrToneCombo_ = nullptr;
    QDoubleSpinBox *hdrDarkSpin_ = nullptr;
    QDoubleSpinBox *hdrSatSpin_ = nullptr;
    QDoubleSpinBox *hdrGammaSpin_ = nullptr;
    QPushButton *hdrRunBtn_ = nullptr;
};

} // namespace ct
