#pragma once

#include "ScanRecipeTypes.h"

#include <QJsonObject>

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ct::acq {

// Canonical JSON serialization & strict parameter comparison for ScanRecipe.
// Shared across RecipeRepository (SQLite), approved_recipes.json, AcquisitionService,
// and RunStore (self-contained runs/<runId>/recipe.json).
QJsonObject recipeToJson(const ScanRecipe &recipe, bool includeFormatVersion = false);
bool recipeFromJson(const QJsonObject &obj,
                    ScanRecipe *out,
                    std::string *errOut = nullptr,
                    bool requireApprovedFields = true);
bool recipeParametersMatch(const ScanRecipe &cand, const ScanRecipe &ref);
std::string canonicalApprovedId(PairId pair, ScanKind kind);

// Thread-safe WAL-mode SQLite database (<projectRoot>/ctstudio.db) backing
// RecipeRepository (templates, immutable approved versions, scan queues) and
// RunIndexStore (fast indexed scan history while keeping runs/<runId>/ self-contained).
// Strictly widget-free (Qt6::Core + Qt6::Sql only).
class RecipeRepository final {
public:
    RecipeRepository() = default;
    explicit RecipeRepository(std::filesystem::path projectRoot);

    bool open(const std::filesystem::path &projectRoot, std::string *errOut = nullptr);
    void close();
    bool isOpen() const noexcept;
    std::filesystem::path databasePath() const;

    // Recipe templates (editable working recipes)
    bool saveTemplate(const RecipeTemplateRecord &record, std::string *errOut = nullptr);
    bool deleteTemplate(const std::string &templateId, std::string *errOut = nullptr);
    std::optional<RecipeTemplateRecord> findTemplate(const std::string &templateId) const;
    std::vector<RecipeTemplateRecord> listTemplates(
        std::optional<PairId> pairFilter = std::nullopt,
        const std::string &categoryFilter = {}) const;

    // Immutable approved recipe versions (every approval inserts a new version row)
    bool recordApprovedVersion(const ScanRecipe &approved, std::string *errOut = nullptr);
    bool syncApprovedBatch(const std::map<std::string, ScanRecipe> &latestById,
                           std::string *errOut = nullptr);
    bool loadLatestApprovedRecipes(std::map<std::string, ScanRecipe> *out,
                                   std::string *errOut = nullptr) const;
    std::vector<ScanRecipe> listApprovedVersions(const std::string &recipeId,
                                                 bool *okOut = nullptr,
                                                 std::string *errOut = nullptr) const;

    // Multi-station / multi-step acquisition queue
    bool enqueueScanItem(const ScanQueueItem &item, std::string *errOut = nullptr);
    bool updateScanQueueStatus(const std::string &queueId,
                               ScanQueueItemStatus status,
                               const std::string &runId = {},
                               std::string *errOut = nullptr);
    bool removeScanQueueItem(const std::string &queueId, std::string *errOut = nullptr);
    std::vector<ScanQueueItem> listScanQueue(
        std::optional<ScanQueueItemStatus> statusFilter = std::nullopt,
        bool *okOut = nullptr,
        std::string *errOut = nullptr) const;

private:
    bool ensureSchemaLocked(std::string *errOut);

    mutable std::mutex mutex_;
    std::filesystem::path dbPath_;
    bool open_ = false;
};

class RunIndexStore final {
public:
    RunIndexStore() = default;
    explicit RunIndexStore(std::filesystem::path projectRoot);

    bool open(const std::filesystem::path &projectRoot, std::string *errOut = nullptr);
    void close();
    bool isOpen() const noexcept;
    std::filesystem::path databasePath() const;

    bool upsertRun(const RunSummary &summary, std::string *errOut = nullptr);
    bool upsertRuns(const std::vector<RunSummary> &summaries, std::string *errOut = nullptr);
    std::optional<RunSummary> findRun(const std::string &runId) const;
    std::vector<RunSummary> queryRuns(const RunIndexFilter &filter = {}) const;

private:
    bool ensureSchemaLocked(std::string *errOut);

    mutable std::mutex mutex_;
    std::filesystem::path dbPath_;
    bool open_ = false;
};

} // namespace ct::acq
