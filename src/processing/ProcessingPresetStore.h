#pragma once

#include "processing/ImageFilterFramework.h"

#include <QJsonObject>
#include <QString>

#include <vector>

namespace ct::proc {

// Layer 1: Named parameter preset bound to a single algorithm ID.
struct AlgorithmPreset {
    QString id;
    QString name;
    QString algorithmId;
    FilterParameterMap params;
    bool builtIn = false;
};

// Optional display mapping step applied at the end of a multi-step recipe.
struct RecipeDisplayOptions {
    bool applyDisplay = false;
    bool autoWindowLevel = true;
    double lowPercentile = 0.005;
    double highPercentile = 0.995;
    double windowCenter = 32768.0;
    double windowWidth = 65536.0;
    double gamma = 1.0;
    bool invert = false;
};

struct ProcessingRecipeStep {
    QString algorithmId;
    QString displayName;
    FilterParameterMap params;
    bool enabled = true;
};

// Layer 2: Ordered multi-step processing pipeline preset (versioned JSON).
struct ProcessingRecipePreset {
    QString id;
    QString name;
    QString description;
    std::vector<ProcessingRecipeStep> steps;
    RecipeDisplayOptions display;
    bool builtIn = false;
};

struct RecipeExecutionResult {
    bool ok = false;
    bool canceled = false;
    cv::Mat outputMat;
    QImage outputImage;
    double elapsedMs = 0.0;
    double sigmaBefore = 0.0;
    double sigmaAfter = 0.0;
    int stepsExecuted = 0;
    QString recipeName;
    QString summary;
    QString errorMessage;
    RecipeDisplayOptions display;
};

// Dual-layer persistent preset & recipe store (formatVersion = 1, QSaveFile atomic
// write, corrupt-input rejection preserving active state). No QWidget dependency.
class ProcessingPresetStore final {
public:
    static ProcessingPresetStore &instance();

    explicit ProcessingPresetStore(QString filePath = {});

    QString storagePath() const { return filePath_; }
    void setStoragePath(const QString &path);

    // Load/save full preset catalog. On corrupt JSON or unsupported formatVersion,
    // returns false with error message and leaves in-memory presets intact!
    bool load(QString *error = nullptr);
    bool save(QString *error = nullptr) const;

    // Layer 1: Single-algorithm presets (built-ins + user presets)
    std::vector<AlgorithmPreset> algorithmPresets(const QString &algorithmId) const;
    std::vector<AlgorithmPreset> allAlgorithmPresets() const;
    bool saveAlgorithmPreset(const AlgorithmPreset &preset, QString *error = nullptr);
    bool deleteAlgorithmPreset(const QString &presetId, QString *error = nullptr);

    // Layer 2: Multi-step processing recipes (built-ins + user recipes)
    std::vector<ProcessingRecipePreset> allRecipes() const;
    bool findRecipe(const QString &recipeId, ProcessingRecipePreset *out) const;
    bool saveRecipe(const ProcessingRecipePreset &recipe, QString *error = nullptr);
    bool deleteRecipe(const QString &recipeId, QString *error = nullptr);

    // Single-recipe portable JSON import/export
    bool exportRecipeToFile(const ProcessingRecipePreset &recipe,
                            const QString &path,
                            QString *error = nullptr) const;
    bool importRecipeFromFile(const QString &path,
                              ProcessingRecipePreset *outRecipe,
                              QString *error = nullptr);

    // Execute an ordered recipe sequentially on a single image
    static RecipeExecutionResult executeRecipe(
        const cv::Mat &input,
        const ProcessingRecipePreset &recipe,
        const FilterExecutionContext &ctx = {});

    // JSON serialization helpers (versioned formatVersion = 1)
    static QJsonObject recipeToJson(const ProcessingRecipePreset &recipe);
    static bool recipeFromJson(const QJsonObject &obj,
                               ProcessingRecipePreset *out,
                               QString *error = nullptr);

private:
    void populateBuiltIns();
    static QString defaultStoragePath();

    QString filePath_;
    std::vector<AlgorithmPreset> builtInAlgoPresets_;
    std::vector<AlgorithmPreset> userAlgoPresets_;
    std::vector<ProcessingRecipePreset> builtInRecipes_;
    std::vector<ProcessingRecipePreset> userRecipes_;
};

} // namespace ct::proc
