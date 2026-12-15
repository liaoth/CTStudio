#pragma once

#include "BatchPreviewWidgets.h"
#include "BatchStudio.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHash>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QProgressBar>
#include <QPushButton>
#include <QSet>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTabWidget>
#include <QTimer>
#include <cstdint>
#include <initializer_list>
#include <memory>

namespace ct {
class ImageWindow;

namespace detail {

class BatchStudioDialog final : public QDialog {
  public:
    QLineEdit *fileFilterEdit = new QLineEdit;
    QListWidget *files = new QListWidget, *steps = new QListWidget;
    QStackedWidget *previewStack = nullptr;
    ImageWindow *previewWin = nullptr;
    ScaledRgbPreviewWidget *rgbPreviewWidget = nullptr;
    MiniHistogramWidget *histWidget = new MiniHistogramWidget;
    QTabWidget *tabs = new QTabWidget;
    QComboBox *ext = new QComboBox, *type = new QComboBox, *mapping = new QComboBox, *backend = new QComboBox,
              *combine = new QComboBox, *rawType = new QComboBox, *filters = new QComboBox,
              *view = new QComboBox, *oobMode = new QComboBox;
    QSpinBox *x = nullptr, *y = nullptr, *w = nullptr, *h = nullptr, *z0 = nullptr, *z1 = nullptr,
             *rw = nullptr, *rh = nullptr, *offset = nullptr, *threads = nullptr, *memBudgetSpin = nullptr,
             *quality = nullptr, *groupSize = nullptr, *window = nullptr, *cols = nullptr;
    QLineEdit *dest = new QLineEdit, *prefix = new QLineEdit, *suffix = new QLineEdit, *rule = new QLineEdit,
              *weights = new QLineEdit, *spacing = new QLineEdit(QStringLiteral("1, 1, 1")),
              *low = new QLineEdit(QStringLiteral("0")), *high = new QLineEdit(QStringLiteral("65535"));
    QCheckBox *after = nullptr, *split = nullptr, *big = nullptr, *rawBig = nullptr, *manual = nullptr, *relative = nullptr;
    QCheckBox *forceRawCheck = nullptr, *createJobFolderCheck = nullptr, *preserveDirCheck = nullptr,
              *addSeqNumCheck = nullptr, *deidentifyCheck = nullptr, *strictVerifyCheck = nullptr,
              *verifyPixelsCheck = nullptr;

    // Registration / Stitching / HDR full batch controls
    QGroupBox *regBox = nullptr, *stitchBox = nullptr, *hdrBox = nullptr;
    QLineEdit *regFixedEdit = new QLineEdit;
    QComboBox *regTransformCombo = new QComboBox, *regMetricCombo = new QComboBox, *regOutputCombo = new QComboBox;
    QSpinBox *regItersSpin = nullptr, *regLevelsSpin = nullptr;
    QComboBox *stitch = new QComboBox, *stitchBlendCombo = new QComboBox;
    QDoubleSpinBox *stitchOverlapSpin = nullptr;
    QCheckBox *stitchGainCheck = nullptr, *stitchManualCheck = nullptr;
    QSpinBox *stitchStepXSpin = nullptr, *stitchStepYSpin = nullptr;
    QComboBox *hdrModeCombo = new QComboBox, *hdrToneCombo = new QComboBox;
    QDoubleSpinBox *hdrDarkSpin = nullptr, *hdrSatSpin = nullptr, *hdrGammaSpin = nullptr;

    QLabel *info = new QLabel, *status = new QLabel, *count = new QLabel, *convStatsLabel = new QLabel, *resourceLabel = new QLabel;
    QProgressBar *progress = new QProgressBar;
    QPushButton *start = nullptr, *pause = nullptr, *stop = nullptr, *retry = nullptr, *retryFailed = nullptr,
                *folder = nullptr, *openResultBtn = nullptr, *failDetailsBtn = nullptr, *roiDrawBtn = nullptr;
    std::shared_ptr<proc::BatchControl> control;
    BatchTaskHooks hooks_;
    int activeShellTaskId_ = 0;
    QElapsedTimer clock, stageClock;
    int phase = 0;
    QTimer refresh, previewDebounce;
    int version = 0, scan = 0;
    QHash<QString, QRect> groupRegions;
    proc::BatchJobReport last;
    proc::BatchProcessingPlan previous;
    QSize reference;
    QSet<QString> existing;
    std::uint64_t roiMeasurementId_ = 0;
    bool syncingRoi_ = false;
    bool telemetryInFlight_ = false;
    int detectGen_ = 0;

    explicit BatchStudioDialog(QWidget *parent);
    ~BatchStudioDialog() override;

    // Shared UI helpers
    QFormLayout *page(QString title);
    static QSpinBox *spin(int value = 0, int min = 0, int max = 1000000);
    static QHBoxLayout *line(std::initializer_list<QWidget *> items);
    template <class Fn>
    QPushButton *button(QString text, Fn fn) {
        auto *b = new QPushButton(text);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, std::move(fn));
        return b;
    }

    // Tabs & Plan synchronization (BatchStudioTabs.cpp)
    void buildParameterTabs();
    void updateCombinePanels();
    void types();
    void parameters();
    proc::BatchProcessingPlan plan(bool collect = true) const;
    void applyPlanToUi(const proc::BatchProcessingPlan &p, bool replaceInputs = true);

    // Core shell, file list, preview, ROI & execution (BatchStudio.cpp)
    QString itemPath(const QListWidgetItem *item) const;
    QString currentFilePath() const;
    void updateCountLabel();
    void applyFileFilter(const QString &filterText);
    void updateResourceTelemetry();
    void setRegion(QRect r);
    QRect region() const;
    void syncRoiToPreviewWindow();
    void syncRoiFromPreviewWindow();
    void addStep(const proc::ProcessingRecipeStep &s);
    QStringList previewGroupPaths() const;
    void schedulePreview();
    void updatePreview();
    void analyzeConversion();
    void checkOutOfBoundsFiles();
    void runSmartDetectRaw(const QString &explicitSample = {});
    void showFailureDetailsDialog();
    void append(const QStringList &items, const QHash<QString, QString> &groups = {});
    void clear();
    void load(bool recover = false);
    QString firstWrittenOutputPath() const;
    void run(proc::BatchProcessingPlan p);

    void setTaskHooks(BatchTaskHooks hooks) { hooks_ = std::move(hooks); }
    void adopt(QRect r) { setRegion(r); }
    void openWithPlan(int tabIndex, const proc::BatchProcessingPlan &preset);
    void openTab(int index, const QStringList &inputs);

  protected:
    void dragEnterEvent(QDragEnterEvent *e) override;
    void dropEvent(QDropEvent *e) override;
};

} // namespace detail
} // namespace ct
