#pragma once

#include "processing/ImageFilterFramework.h"
#include "processing/MetrologyFramework.h"

#include <QDialog>
#include <QHash>
#include <QPointer>

#include <functional>
#include <memory>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTableWidget;

namespace ct {

class ImageWindow;

// On-demand floating parameter window for ANY registered IImageFilterAlgorithm!
// Dynamically builds parameter widgets directly from algorithm->parameterSchema(),
// so future algorithms require ZERO UI boilerplate changes.
class FilterParameterDialog final : public QDialog {
    Q_OBJECT
public:
    explicit FilterParameterDialog(std::function<ImageWindow *()> activeWindowGetter,
                                   QWidget *parent = nullptr);

    void openForAlgorithm(const QString &algorithmId);
    void syncActiveWindow();

    std::function<void(const QString &, bool)> onStatusFeedback;

private:
    void rebuildParameterForm();
    void rebuildPresetCombo();
    void applyParameterValues(const proc::FilterParameterMap &params);
    proc::FilterParameterMap collectParameters() const;
    void runCurrentAlgorithm();
    void runOfflineMultiFrameFiles();
    void syncButtons();

    std::function<ImageWindow *()> activeWindowGetter_;
    std::shared_ptr<proc::IImageFilterAlgorithm> currentAlgo_;
    QHash<QString, proc::FilterParameterMap> savedParamsByAlgo_;

    QLabel *titleLabel_ = nullptr;
    QLabel *descLabel_ = nullptr;
    QLabel *targetWindowLabel_ = nullptr;
    QComboBox *presetCombo_ = nullptr;
    QPushButton *savePresetBtn_ = nullptr;
    QPushButton *deletePresetBtn_ = nullptr;
    QPushButton *resetDefaultBtn_ = nullptr;
    QWidget *formContainer_ = nullptr;
    QFormLayout *paramForm_ = nullptr;
    QHash<QString, QWidget *> paramWidgets_;

    QCheckBox *applyOnRawCheck_ = nullptr;
    QWidget *temporalBox_ = nullptr;
    QCheckBox *liveRecursiveCheck_ = nullptr;
    QPushButton *resetLiveBtn_ = nullptr;
    QPushButton *offlineStackBtn_ = nullptr;

    QProgressBar *progressBar_ = nullptr;
    QLabel *resultLabel_ = nullptr;
    QPushButton *applyBtn_ = nullptr;
    QPushButton *cancelBtn_ = nullptr;
    QPushButton *compareBtn_ = nullptr;
    QPushButton *resetRawBtn_ = nullptr;
    QPushButton *undoBtn_ = nullptr;
    QPushButton *redoBtn_ = nullptr;
};

// On-demand floating window for Auto-Edge Caliper & Physical mm/px Calibration
class MetrologySettingsDialog final : public QDialog {
    Q_OBJECT
public:
    explicit MetrologySettingsDialog(std::function<ImageWindow *()> activeWindowGetter,
                                     QWidget *parent = nullptr);

    void syncFromActiveWindow();

    std::function<void(const QString &, bool)> onStatusFeedback;

private:
    void applyOptionsToActiveWindow();
    void calibrateFromSelectedLine();

    std::function<ImageWindow *()> activeWindowGetter_;
    QLabel *targetWindowLabel_ = nullptr;
    QCheckBox *autoEdgeCheck_ = nullptr;
    QComboBox *modeCombo_ = nullptr;
    QSpinBox *bandWidthSpin_ = nullptr;
    QDoubleSpinBox *smoothSigmaSpin_ = nullptr;
    QComboBox *polarityCombo_ = nullptr;
    QDoubleSpinBox *threshSpin_ = nullptr;
    QDoubleSpinBox *pixelSpacingSpin_ = nullptr;
    QDoubleSpinBox *knownLengthMmSpin_ = nullptr;
    QPushButton *calibrateLineBtn_ = nullptr;
};

// On-demand floating window for per-window Measurement Table & CSV Export
class MeasurementListDialog final : public QDialog {
    Q_OBJECT
public:
    explicit MeasurementListDialog(std::function<ImageWindow *()> activeWindowGetter,
                                   QWidget *parent = nullptr);

    void refreshTable();

    std::function<void(const QString &, bool)> onStatusFeedback;

private:
    std::function<ImageWindow *()> activeWindowGetter_;
    QLabel *targetWindowLabel_ = nullptr;
    QTableWidget *table_ = nullptr;
    QPushButton *cnrRefBtn_ = nullptr;
    QPushButton *deleteBtn_ = nullptr;
    QPushButton *clearBtn_ = nullptr;
    QPushButton *exportBtn_ = nullptr;
};

} // namespace ct
