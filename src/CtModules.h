#pragma once

#include "ui/components/ImageCanvas.h"
#include "ui/dialogs/UnsavedDocumentsDialog.h"

#include <workbench/WorkbenchShell.h>

#include <QHash>
#include <QKeySequence>
#include <QPointer>

#include <atomic>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

class QAction;
class QLockFile;
class QTimer;

namespace ct {

namespace acq {
class AcquisitionRuntime;
}

class ImageWindow;
struct BatchTaskHooks;
class FileExplorerPanel;
class FilterParameterDialog;
class MetrologySettingsDialog;
class MeasurementListDialog;
class WindowLevelHistogramDialog;
class LineProfileDialog;
class CalibrationDialog;
class FftFilterDialog;
class PresetRecipeDialog;
class MultiImageStudioDialog;
class SourceControlPanel;
class DetectorAuxPanel;
class MotionControlPanel;
class ScanRecipePanel;
class AutoExposureDialog;
class Varex4343Dialog;
class XRayWorXDialog;
class DeviceManagementPage;
class AlarmPanel;
class TaskQueuePanel;
class LogPanel;
class SafetyStatusBanner;

class ImageModule final : public workbench::IWorkbenchModule {
public:
    explicit ImageModule(workbench::WorkbenchShell &shell);
    ~ImageModule() override;
    QString moduleId() const override;
    void registerWith(workbench::WorkbenchContext &context) override;
    bool registered() const { return registered_; }
    QString newImage();
    bool openFile(const QString &path);
    bool openRawFile(const QString &path);
    bool openRawOrCustomSmart(const QString &path, bool asyncFromExplorer = false);
    bool openSample(int index, QString *createdId = nullptr);
    ImageWindow *activeImage() const;
    void openDemoImages();

    // On-demand floating tool windows & dockable system File Explorer
    void openFilterDialog(const QString &algorithmId);
    void openMetrologySettingsDialog();
    void openMeasurementListDialog();
    void openWindowLevelHistogramDialog();
    void openLineProfileDialog();
    void openCalibrationDialog(int tabIndex = 0);
    void openFftFilterDialog();
    void openPresetRecipeDialog();
    void openMultiImageStudioDialog(int tabIndex = 0);
    QString openInMemoryResultImage(const QImage &image, const QString &title,
                                    const QString &meta = QString());
    ImageWindow *createFrozenSnapshotFromLive(ImageWindow *liveWindow);
    bool hasDirtyDocuments() const;
    void discardTransientMemoryDocumentsForExit();
    struct DocumentExitSnapshotToken {
        QString documentId;
        std::uint64_t instanceId = 0;
        std::uint64_t contentVersion = 0;
        std::uint64_t workingBufferId = 0;
        bool dirty = false;
        bool liveStream = false;
        bool operator==(const DocumentExitSnapshotToken &) const = default;
    };
    std::vector<DocumentExitSnapshotToken> captureDocumentExitSnapshotTokens() const;
    void requestApplicationExitPrecheck(std::function<void(bool proceed)> finish);
    static QString unsavedPromptSummaryForReason(workbench::DocumentCloseReason reason);

    // Test hooks for deterministic automated close/save verification without modal dialogs
    std::function<UnsavedPromptResult(const std::vector<UnsavedDocumentEntry> &,
                                      workbench::DocumentCloseReason)> onUnsavedPromptOverride;
    std::function<void(ImageWindow *,
                       std::function<void(bool saved, bool canceled, const QString &error)>)>
        onSaveDocumentOverride;
    bool reconstructionEnabled=true;
    std::function<void()> onQuitRequested;

    FilterParameterDialog *filterDialog() const;
    MetrologySettingsDialog *metrologyDialog() const;
    MeasurementListDialog *measureListDialog() const;
    WindowLevelHistogramDialog *windowLevelDialog() const;
    LineProfileDialog *lineProfileDialog() const;
    CalibrationDialog *calibrationDialog() const;
    FftFilterDialog *fftDialog() const;
    PresetRecipeDialog *presetRecipeDialog() const;
    MultiImageStudioDialog *multiImageDialog() const;
    FileExplorerPanel *fileExplorer() const;
    void syncActiveImageUi();

private:
    QString nextId();
    BatchTaskHooks makeBatchTaskHooks();
    std::optional<std::pair<double, double>> computeSequenceRange(ImageWindow *target) const;
    void saveWorkingImageWithStatus(ImageWindow *image);
    void closeOtherImages(const QString &keepId);
    void buildImageRibbon(workbench::WorkbenchContext &context);
    void runDocumentCloseGuard(const workbench::DocumentCloseRequest &request,
                               std::function<void(bool proceed)> finish);
    void setActiveToolMode(ImageCanvas::ToolMode mode);
    void ensureToolPanelsRegistered(workbench::WorkbenchContext &context);
    QAction *registerAction(workbench::WorkbenchContext &context,
                            const QString &id, const QString &text,
                            const QString &icon, const QKeySequence &shortcut,
                            const workbench::CommandPlacement &placement,
                            const std::function<void()> &callback,
                            bool titleAction = false);
    workbench::WorkbenchShell &shell_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    int nextSequence_ = 0;
    int nextSnapshotSequence_ = 0;
    bool registered_ = true;

    quint64 explorerVersion_ = 0;
    QHash<QString, io::LoadedCtImage> decoded_;
    QHash<QString, io::RawImportOptions> recentRawByDir_;
    QPointer<FileExplorerPanel> fileExplorer_;
    QPointer<FilterParameterDialog> filterDialog_;
    QPointer<MetrologySettingsDialog> metrologyDialog_;
    QPointer<MeasurementListDialog> measureListDialog_;
    QPointer<WindowLevelHistogramDialog> windowLevelDialog_;
    QPointer<LineProfileDialog> lineProfileDialog_;
    QPointer<CalibrationDialog> calibrationDialog_;
    QPointer<FftFilterDialog> fftDialog_;
    QPointer<PresetRecipeDialog> presetRecipeDialog_;
    QPointer<MultiImageStudioDialog> multiImageDialog_;
    QHash<QString, std::function<void()>> toolInitializers_;
    ImageCanvas::ToolMode activeToolMode_ = ImageCanvas::ToolMode::Pan;

    QPointer<QAction> undoAction_;
    QPointer<QAction> redoAction_;
    QPointer<QAction> advUndoAction_;
    QPointer<QAction> advRedoAction_;
    QPointer<QAction> measureUndoAction_;
    QPointer<QAction> measureRedoAction_;
    QPointer<QAction> compareRawAction_;
    QPointer<QAction> advCompareRawAction_;
    QHash<int, QPointer<QAction>> toolActions_;
    QHash<QString, QPointer<ImageWindow>> trackedImages_;
};

class DeviceModule final : public workbench::IWorkbenchModule {
public:
    explicit DeviceModule(workbench::WorkbenchShell &shell,
                          acq::AcquisitionRuntime *runtime = nullptr);
    ~DeviceModule() override;

    QString moduleId() const override;
    void registerWith(workbench::WorkbenchContext &context) override;
    bool registered() const { return registered_; }
    acq::AcquisitionRuntime *runtime() const { return runtime_; }
    void refreshPanelsAndLiveStream(workbench::WorkbenchContext *context = nullptr,
                                    bool forceDevicePanels = false);
    void prepareForShutdown();
    SafetyStatusBanner *safetyBanner() const;
    void openVarex4343Dialog(int tabIndex = 0);
    Varex4343Dialog *varex4343Dialog() const;
    void triggerStartupD4343AutoConnect();
    void openXRayWorXDialog(int tabIndex = 0);
    XRayWorXDialog *xrayWorxDialog() const;
    void openDeviceManagementPage(int tabIndex = 0);
    DeviceManagementPage *deviceManagementPage() const;
    void triggerStartupS300AutoConnect();
    void triggerStartupMotionAutoConnect();
    bool tryAcquireHardwareInstanceLock(const QString &lockFilePath = QString());
    bool triggerStartupAutoConnectAll(const QString &lockFilePath = QString());

private:
    void triggerAsyncBeamOff();
    void triggerAsyncFaultReset();
    void triggerAsyncCtInit();
    void updateDeviceStatusPills();
    void openAccountLoginDialog();
    void lockAuthSession();
    workbench::WorkbenchShell &shell_;
    std::unique_ptr<acq::AcquisitionRuntime> ownedRuntime_;
    acq::AcquisitionRuntime *runtime_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    bool registered_ = true;
    std::atomic<bool> switchingInFlight_{false};
    std::atomic<bool> beamOffInFlight_{false};
    std::atomic<bool> faultResetInFlight_{false};
    std::atomic<bool> startupConnectInFlight_{false};
    std::atomic<bool> startupS300InFlight_{false};
    std::atomic<bool> startupMotionInFlight_{false};
    std::atomic<bool> ctInitInFlight_{false};
    std::atomic<bool> uiRefreshPending_{false};
    std::thread switchWorker_;
    std::thread beamOffWorker_;
    std::thread faultResetWorker_;
    std::thread startupConnectWorker_;
    std::thread startupS300Worker_;
    std::thread startupMotionWorker_;
    std::thread ctInitWorker_;
    std::unique_ptr<QLockFile> hardwareInstanceLock_;
    QPointer<QTimer> pollTimer_;
    QPointer<QObject> userActivityFilter_;
    int telemetryDivider_ = 0;
    quint64 activeScanTaskId_ = 0;
    QPointer<SafetyStatusBanner> safetyBanner_;
    QPointer<SourceControlPanel> source_;
    QPointer<DetectorAuxPanel> detector_;
    QPointer<MotionControlPanel> motion_;
    QPointer<ScanRecipePanel> scan_;
    QPointer<AutoExposureDialog> aeos_;
    QPointer<Varex4343Dialog> varex4343_;
    QPointer<XRayWorXDialog> xrayWorx_;
    QPointer<DeviceManagementPage> deviceMgmt_;
};

class LogModule final : public workbench::IWorkbenchModule {
public:
    explicit LogModule(workbench::WorkbenchShell &shell,
                       acq::AcquisitionRuntime *runtime = nullptr);
    ~LogModule() override;
    QString moduleId() const override;
    void registerWith(workbench::WorkbenchContext &context) override;
    bool registered() const { return registered_; }

private:
    workbench::WorkbenchShell &shell_;
    acq::AcquisitionRuntime *runtime_ = nullptr;
    bool registered_ = true;
    QPointer<QTimer> pollTimer_;
    QPointer<LogPanel> log_;
    QPointer<AlarmPanel> alarms_;
    QPointer<TaskQueuePanel> tasks_;
    QPointer<QWidget> saveQueue_;
};

class SettingsModule final : public workbench::IWorkbenchModule {
public:
    explicit SettingsModule(workbench::WorkbenchShell &shell,
                            acq::AcquisitionRuntime *runtime = nullptr);
    QString moduleId() const override;
    void registerWith(workbench::WorkbenchContext &context) override;
    bool registered() const { return registered_; }

private:
    workbench::WorkbenchShell &shell_;
    acq::AcquisitionRuntime *runtime_ = nullptr;
    bool registered_ = true;
};

void applySavedShortcuts(workbench::CommandRegistry &registry);

int snapshotWorkspace(workbench::WorkbenchShell &,ImageModule &,DeviceModule &,
                      acq::AcquisitionRuntime &,const QString &directory);

} // namespace ct
