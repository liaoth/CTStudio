#pragma once

#include "AcquisitionDatabase.h"
#include "AlarmAuditService.h"
#include "CalibrationCatalog.h"
#include "DeviceManager.h"
#include "RunStore.h"
#include "CaptureOutput.h"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ct::acq {

class AutoExposureSession;

struct PreviewImagePacket {
    std::string runId;
    PairId pair = PairId::P300_AREA;
    ScanKind kind = ScanKind::AreaDR;
    std::uint64_t epoch = 0;
    std::uint64_t sampleSequence = 0;
    int width = 0;
    int height = 0;
    int validBits = 16;
    double positionOrAngle = 0.0;
    bool valid = true;
    std::string caption;
    std::shared_ptr<const std::vector<std::uint16_t>> pixels;
    DetectorImageMap imageMap;
    std::shared_ptr<const std::vector<std::uint16_t>> previewSource;
};

struct PreFlightReport {
    bool passed = false;
    std::uint64_t estimatedSamples = 0;
    std::uint64_t estimatedBytes = 0;
    std::vector<std::string> blockingReasons;
    std::vector<std::string> warnings;
};

// Section 5.1, 6.2 & 8: Unified Acquisition Service, Recipe Compiler,
// ScanExecutor (Area DR / SZ-DZ Line DR / Area Step CT / Area Continuous CT /
// Line CT & Multi-Slice), and Decoupled Preview/Storage Pipeline.
class AcquisitionService final {
public:
    AcquisitionService(DeviceManager &devices,
                       CalibrationCatalog &catalog,
                       AlarmAuditService &alarms,
                       std::filesystem::path defaultProjectRoot,
                       std::vector<FlightCalibration> profiles = {});
    void configureFreeRunning(ScanRecipe &) const;
    ~AcquisitionService();

    PreFlightReport validateRecipe(const ScanRecipe &recipe,
                                   bool forceDiskCheck = true) const;

    // Immutable, version-controlled approved recipe catalog (Operator may ONLY run these).
    std::vector<ScanRecipe> approvedRecipes(std::optional<PairId> pairFilter = std::nullopt) const;
    std::optional<ScanRecipe> approvedRecipe(const std::string &recipeId) const;
    std::optional<ScanRecipe> defaultApprovedRecipe(PairId pair, ScanKind kind) const;
    CommandResult approveRecipe(const ScanRecipe &recipe, ScanRecipe *outApproved = nullptr);
    bool isApprovedRecipeExactMatch(const ScanRecipe &candidate) const;
    // Derive the exposure policy for a new editable recipe. Never rewrite a saved recipe.
    bool stepBeamHoldAvailable(const ScanRecipe &) const;
    bool isApprovedCatalogAvailable() const;
    std::string approvedCatalogError() const;
    void setApprovedCatalogWriteFailureForTest(bool fail);

    // Starts execution asynchronously on dedicated ScanExecutor worker thread.
    // Continuous, non-persistent area preview. Never inferred from a legacy recipe.
    PreviewWriter &previewWriter();
    CommandResult startSavedRun(const ScanRecipe &, const CaptureOptions &, std::string *outRunId = nullptr);
    CommandResult startLivePreview(const ScanRecipe &recipe, std::string *outRunId = nullptr);
    CommandResult startRun(const ScanRecipe &recipe, std::string *outRunId = nullptr);

    // Synchronous convenience helper for deterministic tests & CLI workflows.
    RunSummary waitForCurrentRun(std::chrono::milliseconds timeout =
                                     std::chrono::milliseconds(30000));
    RunSummary waitForRun(const std::string &runId,
                          std::chrono::milliseconds timeout =
                              std::chrono::milliseconds(30000));

    // Pause is ONLY allowed at safe boundaries in AreaStepCT and multi-slice LineCT (Section 7.1).
    CommandResult requestPause();
    CommandResult requestResume();
    CommandResult requestStopOrAbort(const std::string &reason = "Operator requested stop");

    bool isRunningOrPaused() const;
    std::optional<RunSummary> activeRunSummary() const;
    std::vector<RunSummary> runHistory() const;

    // Coalesced, non-blocking preview pull for 15-30 Hz UI timer (never blocks formal storage!).
    std::optional<PreviewImagePacket> takeLatestPreview();
    void submitExternalPreview(PreviewImagePacket packet);

    void setDefaultProjectRoot(std::filesystem::path root);
    std::filesystem::path defaultProjectRoot() const;

    void setRunStoreWriteFailureForTest(bool fail);
    void setSimulatedOffAckDelayForTest(std::chrono::milliseconds delay);
    void setBeforeBeamOnSubmitHookForTest(std::function<void()> hook);
    void setBeforeRunFinalizeHookForTest(std::function<void()> hook);
    void setBeforeLeaseAcquireHookForTest(std::function<void()> hook);
    void setBeforeRunIndexWriteHookForTest(std::function<void()> hook);
    void setBeforeRootSwitchCommitHookForTest(std::function<void()> hook);
    void setStateChangedCallback(std::function<void()> cb);
    AutoExposureSession &autoExposure();
    RecipeRepository &recipeRepository();
    const RecipeRepository &recipeRepository() const;
    RunIndexStore &runIndexStore();
    const RunIndexStore &runIndexStore() const;

private:
    CommandResult startRunImpl(const ScanRecipe &, std::string *, bool live, CaptureOptions output = {});
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
