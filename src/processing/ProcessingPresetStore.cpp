#include "processing/ProcessingPresetStore.h"
#include "processing/CvQtBridge.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>

#include <algorithm>
#include <chrono>

namespace ct::proc {
namespace {

constexpr int kPresetFormatVersion = 1;

QJsonObject mapToJson(const FilterParameterMap &map) {
    return QJsonObject::fromVariantMap(map);
}

FilterParameterMap jsonToMap(const QJsonObject &obj) {
    return obj.toVariantMap();
}

QJsonObject displayToJson(const RecipeDisplayOptions &d) {
    QJsonObject o;
    o.insert(QStringLiteral("applyDisplay"), d.applyDisplay);
    o.insert(QStringLiteral("autoWindowLevel"), d.autoWindowLevel);
    o.insert(QStringLiteral("lowPercentile"), d.lowPercentile);
    o.insert(QStringLiteral("highPercentile"), d.highPercentile);
    o.insert(QStringLiteral("windowCenter"), d.windowCenter);
    o.insert(QStringLiteral("windowWidth"), d.windowWidth);
    o.insert(QStringLiteral("gamma"), d.gamma);
    o.insert(QStringLiteral("invert"), d.invert);
    return o;
}

RecipeDisplayOptions displayFromJson(const QJsonObject &o) {
    RecipeDisplayOptions d;
    d.applyDisplay = o.value(QStringLiteral("applyDisplay")).toBool(false);
    d.autoWindowLevel = o.value(QStringLiteral("autoWindowLevel")).toBool(true);
    d.lowPercentile = std::clamp(o.value(QStringLiteral("lowPercentile")).toDouble(0.005), 0.0, 0.25);
    d.highPercentile = std::clamp(o.value(QStringLiteral("highPercentile")).toDouble(0.995), 0.75, 1.0);
    d.windowCenter = o.value(QStringLiteral("windowCenter")).toDouble(32768.0);
    d.windowWidth = std::max(1.0, o.value(QStringLiteral("windowWidth")).toDouble(65536.0));
    d.gamma = std::clamp(o.value(QStringLiteral("gamma")).toDouble(1.0), 0.05, 10.0);
    d.invert = o.value(QStringLiteral("invert")).toBool(false);
    return d;
}

bool writePresetPayloadAtomic(const QString &filePath,
                              const std::vector<AlgorithmPreset> &algos,
                              const std::vector<ProcessingRecipePreset> &recipes,
                              QString *error) {
    if (error) error->clear();
    const QFileInfo fi(filePath);
    if (!QDir().mkpath(fi.absolutePath())) {
        if (error) *error = QStringLiteral("无法创建预设目录：%1").arg(fi.absolutePath());
        return false;
    }

    QJsonObject root;
    root.insert(QStringLiteral("formatVersion"), kPresetFormatVersion);

    QJsonArray algoArr;
    for (const auto &p : algos) {
        QJsonObject o;
        o.insert(QStringLiteral("id"), p.id);
        o.insert(QStringLiteral("name"), p.name);
        o.insert(QStringLiteral("algorithmId"), p.algorithmId);
        o.insert(QStringLiteral("params"), mapToJson(p.params));
        algoArr.append(o);
    }
    root.insert(QStringLiteral("algorithmPresets"), algoArr);

    QJsonArray recArr;
    for (const auto &r : recipes) {
        recArr.append(ProcessingPresetStore::recipeToJson(r));
    }
    root.insert(QStringLiteral("recipes"), recArr);

    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    QSaveFile out(filePath);
    if (!out.open(QIODevice::WriteOnly) ||
        out.write(payload) != payload.size() ||
        !out.commit()) {
        if (error) *error = QStringLiteral("保存预设失败：%1").arg(out.errorString());
        return false;
    }
    return true;
}

} // namespace

QString ProcessingPresetStore::defaultStoragePath() {
    QString base = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if (base.isEmpty()) base = QDir::tempPath();
    return QDir(base).filePath(QStringLiteral("processing-presets.json"));
}

ProcessingPresetStore &ProcessingPresetStore::instance() {
    static ProcessingPresetStore store;
    return store;
}

ProcessingPresetStore::ProcessingPresetStore(QString filePath)
    : filePath_(filePath.isEmpty() ? defaultStoragePath() : std::move(filePath)) {
    populateBuiltIns();
    QString err;
    (void)load(&err);
}

void ProcessingPresetStore::setStoragePath(const QString &path) {
    filePath_ = path.isEmpty() ? defaultStoragePath() : path;
}

void ProcessingPresetStore::populateBuiltIns() {
    builtInAlgoPresets_.clear();
    builtInRecipes_.clear();

    // Built-in single-algorithm industrial presets
    builtInAlgoPresets_.push_back({
        QStringLiteral("builtin.gaussian.light"),
        QStringLiteral("轻微平滑 (σ=1.0)"),
        QStringLiteral("denoise.gaussian"),
        {{QStringLiteral("sigma"), 1.0}},
        true});
    builtInAlgoPresets_.push_back({
        QStringLiteral("builtin.gaussian.strong"),
        QStringLiteral("强平滑 (σ=3.0)"),
        QStringLiteral("denoise.gaussian"),
        {{QStringLiteral("sigma"), 3.0}},
        true});
    builtInAlgoPresets_.push_back({
        QStringLiteral("builtin.bilateral.casting"),
        QStringLiteral("铸件保边降噪"),
        QStringLiteral("denoise.bilateral"),
        {{QStringLiteral("diameter"), 9},
         {QStringLiteral("sigmaSpace"), 3.5},
         {QStringLiteral("sigmaColorNorm"), 0.06}},
        true});
    builtInAlgoPresets_.push_back({
        QStringLiteral("builtin.clahe.weld"),
        QStringLiteral("焊缝气孔局部增强"),
        QStringLiteral("enhance.clahe"),
        {{QStringLiteral("clipLimit"), 3.0},
         {QStringLiteral("tileGrid"), 8},
         {QStringLiteral("blend"), 0.85}},
        true});
    builtInAlgoPresets_.push_back({
        QStringLiteral("builtin.usm.crisp"),
        QStringLiteral("边缘清晰锐化"),
        QStringLiteral("enhance.usm"),
        {{QStringLiteral("sigma"), 1.8},
         {QStringLiteral("amount"), 1.2},
         {QStringLiteral("thresholdNorm"), 0.01}},
        true});
    builtInAlgoPresets_.push_back({
        QStringLiteral("builtin.multiband.musica"),
        QStringLiteral("工业 DR 多尺度细节增强"),
        QStringLiteral("enhance.multiband"),
        {{QStringLiteral("levels"), 5},
         {QStringLiteral("coarseGain"), 0.75},
         {QStringLiteral("midGain"), 1.35},
         {QStringLiteral("fineGain"), 1.60},
         {QStringLiteral("noiseFloorNorm"), 0.008}},
        true});
    builtInAlgoPresets_.push_back({
        QStringLiteral("builtin.deconv.focal"),
        QStringLiteral("焦点模糊 Richardson-Lucy 复原"),
        QStringLiteral("restore.deconv"),
        {{QStringLiteral("method"), QStringLiteral("rl")},
         {QStringLiteral("psfKind"), QStringLiteral("gaussian")},
         {QStringLiteral("psfSigma"), 1.6},
         {QStringLiteral("rlIterations"), 12}},
        true});

    // Built-in multi-step linear industrial DR/CT recipes
    {
        ProcessingRecipePreset r;
        r.id = QStringLiteral("builtin.recipe.casting_inspect");
        r.name = QStringLiteral("铸件气孔/疏松增强配方");
        r.description = QStringLiteral("双边保边降噪 → 多频带细节增强 → 轻度 USM 锐化 + 百分位自动窗");
        r.builtIn = true;
        r.steps = {
            {QStringLiteral("denoise.bilateral"), QStringLiteral("双边滤波"),
             {{QStringLiteral("diameter"), 9},
              {QStringLiteral("sigmaSpace"), 3.0},
              {QStringLiteral("sigmaColorNorm"), 0.06}},
             true},
            {QStringLiteral("enhance.multiband"), QStringLiteral("多频带增强"),
             {{QStringLiteral("levels"), 5},
              {QStringLiteral("coarseGain"), 0.80},
              {QStringLiteral("midGain"), 1.35},
              {QStringLiteral("fineGain"), 1.50},
              {QStringLiteral("noiseFloorNorm"), 0.008}},
             true},
            {QStringLiteral("enhance.usm"), QStringLiteral("USM 锐化"),
             {{QStringLiteral("sigma"), 1.4},
              {QStringLiteral("amount"), 0.75},
              {QStringLiteral("thresholdNorm"), 0.012}},
             true}
        };
        r.display.applyDisplay = true;
        r.display.autoWindowLevel = true;
        r.display.lowPercentile = 0.005;
        r.display.highPercentile = 0.995;
        builtInRecipes_.push_back(std::move(r));
    }
    {
        ProcessingRecipePreset r;
        r.id = QStringLiteral("builtin.recipe.weld_clahe");
        r.name = QStringLiteral("焊缝细微裂纹检出配方");
        r.description = QStringLiteral("导向保边降噪 → CLAHE 局部对比增强 → USM 边缘锐化");
        r.builtIn = true;
        r.steps = {
            {QStringLiteral("denoise.guided"), QStringLiteral("导向滤波"),
             {{QStringLiteral("radius"), 4}, {QStringLiteral("eps"), 0.003}}, true},
            {QStringLiteral("enhance.clahe"), QStringLiteral("CLAHE 增强"),
             {{QStringLiteral("clipLimit"), 2.8},
              {QStringLiteral("tileGrid"), 8},
              {QStringLiteral("blend"), 0.80}},
             true},
            {QStringLiteral("enhance.usm"), QStringLiteral("USM 锐化"),
             {{QStringLiteral("sigma"), 1.2},
              {QStringLiteral("amount"), 1.1},
              {QStringLiteral("thresholdNorm"), 0.01}},
             true}
        };
        r.display.applyDisplay = true;
        r.display.autoWindowLevel = true;
        builtInRecipes_.push_back(std::move(r));
    }
    {
        ProcessingRecipePreset r;
        r.id = QStringLiteral("builtin.recipe.low_dose_clean");
        r.name = QStringLiteral("低剂量高噪平滑与散射抑制");
        r.description = QStringLiteral("轻度散射校正 → 小波降噪 → 同态照度均衡");
        r.builtIn = true;
        r.steps = {
            {QStringLiteral("calib.scatter"), QStringLiteral("散射校正"),
             {{QStringLiteral("scatterFraction"), 0.15},
              {QStringLiteral("sigmaPx"), 35.0},
              {QStringLiteral("autoDarkBaseline"), false}},
             true},
            {QStringLiteral("denoise.wavelet"), QStringLiteral("小波降噪"),
             {{QStringLiteral("family"), QStringLiteral("db4")},
              {QStringLiteral("levels"), 3},
              {QStringLiteral("thresholdMode"), QStringLiteral("soft")},
              {QStringLiteral("thresholdScale"), 1.0}},
             true},
            {QStringLiteral("enhance.homomorphic"), QStringLiteral("同态滤波"),
             {{QStringLiteral("gammaLow"), 0.75},
              {QStringLiteral("gammaHigh"), 1.35},
              {QStringLiteral("cutoffNorm"), 0.08},
              {QStringLiteral("sharpness"), 1.0}},
             true}
        };
        builtInRecipes_.push_back(std::move(r));
    }
}

QJsonObject ProcessingPresetStore::recipeToJson(const ProcessingRecipePreset &recipe) {
    QJsonObject o;
    o.insert(QStringLiteral("formatVersion"), kPresetFormatVersion);
    o.insert(QStringLiteral("id"), recipe.id);
    o.insert(QStringLiteral("name"), recipe.name);
    o.insert(QStringLiteral("description"), recipe.description);
    QJsonArray stepsArr;
    for (const auto &s : recipe.steps) {
        QJsonObject so;
        so.insert(QStringLiteral("algorithmId"), s.algorithmId);
        so.insert(QStringLiteral("displayName"), s.displayName);
        so.insert(QStringLiteral("enabled"), s.enabled);
        so.insert(QStringLiteral("params"), mapToJson(s.params));
        stepsArr.append(so);
    }
    o.insert(QStringLiteral("steps"), stepsArr);
    o.insert(QStringLiteral("display"), displayToJson(recipe.display));
    return o;
}

bool ProcessingPresetStore::recipeFromJson(const QJsonObject &obj,
                                           ProcessingRecipePreset *out,
                                           QString *error) {
    if (!out) return false;
    if (obj.contains(QStringLiteral("formatVersion"))) {
        const int ver = obj.value(QStringLiteral("formatVersion")).toInt(-1);
        if (ver != kPresetFormatVersion) {
            if (error) {
                *error = QStringLiteral("不支持的配方格式版本：%1（期望 %2）")
                             .arg(ver)
                             .arg(kPresetFormatVersion);
            }
            return false;
        }
    }
    const QString name = obj.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        if (error) *error = QStringLiteral("配方缺少名称字段");
        return false;
    }
    if (!obj.value(QStringLiteral("steps")).isArray()) {
        if (error) *error = QStringLiteral("配方缺少 steps 数组");
        return false;
    }
    ProcessingRecipePreset parsed;
    parsed.id = obj.value(QStringLiteral("id")).toString().trimmed();
    if (parsed.id.isEmpty()) {
        parsed.id = QStringLiteral("user.recipe.") +
                    QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    parsed.name = name;
    parsed.description = obj.value(QStringLiteral("description")).toString();
    parsed.builtIn = false;
    for (const auto &sv : obj.value(QStringLiteral("steps")).toArray()) {
        if (!sv.isObject()) continue;
        const auto so = sv.toObject();
        ProcessingRecipeStep st;
        st.algorithmId = so.value(QStringLiteral("algorithmId")).toString().trimmed();
        if (st.algorithmId.isEmpty()) continue;
        st.displayName = so.value(QStringLiteral("displayName")).toString(st.algorithmId);
        st.enabled = so.value(QStringLiteral("enabled")).toBool(true);
        st.params = jsonToMap(so.value(QStringLiteral("params")).toObject());
        parsed.steps.push_back(std::move(st));
    }
    parsed.display = displayFromJson(obj.value(QStringLiteral("display")).toObject());
    *out = std::move(parsed);
    return true;
}

bool ProcessingPresetStore::load(QString *error) {
    if (error) error->clear();
    QFile file(filePath_);
    if (!file.exists()) {
        return true; // Fresh environment: built-ins active, no user file yet
    }
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (error) *error = QStringLiteral("无法读取预设文件：%1").arg(file.errorString());
        return false;
    }
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error) {
            *error = QStringLiteral("预设文件 JSON 已损坏（%1），已保留当前预设状态")
                         .arg(pe.errorString());
        }
        return false;
    }
    const QJsonObject root = doc.object();
    const int ver = root.value(QStringLiteral("formatVersion")).toInt(-1);
    if (ver != kPresetFormatVersion) {
        if (error) {
            *error = QStringLiteral("未知预设文件版本 %1，已拒绝加载并保留原预设")
                         .arg(ver);
        }
        return false;
    }

    std::vector<AlgorithmPreset> parsedAlgos;
    const auto algoArr = root.value(QStringLiteral("algorithmPresets")).toArray();
    for (const auto &v : algoArr) {
        if (!v.isObject()) continue;
        const auto o = v.toObject();
        AlgorithmPreset p;
        p.id = o.value(QStringLiteral("id")).toString().trimmed();
        p.name = o.value(QStringLiteral("name")).toString().trimmed();
        p.algorithmId = o.value(QStringLiteral("algorithmId")).toString().trimmed();
        p.params = jsonToMap(o.value(QStringLiteral("params")).toObject());
        p.builtIn = false;
        if (!p.id.isEmpty() && !p.name.isEmpty() && !p.algorithmId.isEmpty()) {
            parsedAlgos.push_back(std::move(p));
        }
    }

    std::vector<ProcessingRecipePreset> parsedRecipes;
    const auto recArr = root.value(QStringLiteral("recipes")).toArray();
    for (const auto &v : recArr) {
        if (!v.isObject()) continue;
        ProcessingRecipePreset r;
        if (recipeFromJson(v.toObject(), &r, nullptr)) {
            parsedRecipes.push_back(std::move(r));
        }
    }

    // Atomic swap only after full validation succeeds
    userAlgoPresets_ = std::move(parsedAlgos);
    userRecipes_ = std::move(parsedRecipes);
    return true;
}

bool ProcessingPresetStore::save(QString *error) const {
    return writePresetPayloadAtomic(filePath_, userAlgoPresets_, userRecipes_, error);
}

std::vector<AlgorithmPreset> ProcessingPresetStore::algorithmPresets(
    const QString &algorithmId) const {
    std::vector<AlgorithmPreset> result;
    for (const auto &p : builtInAlgoPresets_) {
        if (p.algorithmId == algorithmId) result.push_back(p);
    }
    for (const auto &p : userAlgoPresets_) {
        if (p.algorithmId == algorithmId) result.push_back(p);
    }
    return result;
}

std::vector<AlgorithmPreset> ProcessingPresetStore::allAlgorithmPresets() const {
    std::vector<AlgorithmPreset> result = builtInAlgoPresets_;
    result.insert(result.end(), userAlgoPresets_.begin(), userAlgoPresets_.end());
    return result;
}

bool ProcessingPresetStore::saveAlgorithmPreset(const AlgorithmPreset &preset,
                                                QString *error) {
    if (preset.name.trimmed().isEmpty() || preset.algorithmId.trimmed().isEmpty()) {
        if (error) *error = QStringLiteral("预设名称与算法 ID 不能为空");
        return false;
    }
    AlgorithmPreset copy = preset;
    copy.builtIn = false;
    if (copy.id.isEmpty() || copy.id.startsWith(QStringLiteral("builtin."))) {
        copy.id = QStringLiteral("user.algo.") +
                  QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    // R10: Stage candidate copy and commit to disk atomically BEFORE mutating in-memory state!
    auto candidate = userAlgoPresets_;
    bool updated = false;
    for (auto &existing : candidate) {
        if (existing.id == copy.id ||
            (existing.algorithmId == copy.algorithmId &&
             existing.name == copy.name)) {
            existing = copy;
            updated = true;
            break;
        }
    }
    if (!updated) candidate.push_back(std::move(copy));
    if (!writePresetPayloadAtomic(filePath_, candidate, userRecipes_, error)) {
        return false;
    }
    userAlgoPresets_ = std::move(candidate);
    return true;
}

bool ProcessingPresetStore::deleteAlgorithmPreset(const QString &presetId,
                                                  QString *error) {
    auto candidate = userAlgoPresets_;
    const auto it = std::remove_if(
        candidate.begin(), candidate.end(),
        [&](const AlgorithmPreset &p) { return p.id == presetId; });
    if (it == candidate.end()) {
        if (error) *error = QStringLiteral("内置预设不可删除或未找到指定预设");
        return false;
    }
    candidate.erase(it, candidate.end());
    if (!writePresetPayloadAtomic(filePath_, candidate, userRecipes_, error)) {
        return false;
    }
    userAlgoPresets_ = std::move(candidate);
    return true;
}

std::vector<ProcessingRecipePreset> ProcessingPresetStore::allRecipes() const {
    std::vector<ProcessingRecipePreset> result = builtInRecipes_;
    result.insert(result.end(), userRecipes_.begin(), userRecipes_.end());
    return result;
}

bool ProcessingPresetStore::findRecipe(const QString &recipeId,
                                       ProcessingRecipePreset *out) const {
    for (const auto &r : builtInRecipes_) {
        if (r.id == recipeId) {
            if (out) *out = r;
            return true;
        }
    }
    for (const auto &r : userRecipes_) {
        if (r.id == recipeId) {
            if (out) *out = r;
            return true;
        }
    }
    return false;
}

bool ProcessingPresetStore::saveRecipe(const ProcessingRecipePreset &recipe,
                                       QString *error) {
    if (recipe.name.trimmed().isEmpty()) {
        if (error) *error = QStringLiteral("配方名称不能为空");
        return false;
    }
    ProcessingRecipePreset copy = recipe;
    copy.builtIn = false;
    if (copy.id.isEmpty() || copy.id.startsWith(QStringLiteral("builtin."))) {
        copy.id = QStringLiteral("user.recipe.") +
                  QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    // R10: Stage candidate copy and commit to disk atomically BEFORE mutating in-memory state!
    auto candidate = userRecipes_;
    bool updated = false;
    for (auto &existing : candidate) {
        if (existing.id == copy.id || existing.name == copy.name) {
            existing = copy;
            updated = true;
            break;
        }
    }
    if (!updated) candidate.push_back(std::move(copy));
    if (!writePresetPayloadAtomic(filePath_, userAlgoPresets_, candidate, error)) {
        return false;
    }
    userRecipes_ = std::move(candidate);
    return true;
}

bool ProcessingPresetStore::deleteRecipe(const QString &recipeId, QString *error) {
    auto candidate = userRecipes_;
    const auto it = std::remove_if(
        candidate.begin(), candidate.end(),
        [&](const ProcessingRecipePreset &r) { return r.id == recipeId; });
    if (it == candidate.end()) {
        if (error) *error = QStringLiteral("内置配方不可删除或未找到指定配方");
        return false;
    }
    candidate.erase(it, candidate.end());
    if (!writePresetPayloadAtomic(filePath_, userAlgoPresets_, candidate, error)) {
        return false;
    }
    userRecipes_ = std::move(candidate);
    return true;
}

bool ProcessingPresetStore::exportRecipeToFile(const ProcessingRecipePreset &recipe,
                                               const QString &path,
                                               QString *error) const {
    const QByteArray payload = QJsonDocument(recipeToJson(recipe)).toJson(QJsonDocument::Indented);
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly) ||
        out.write(payload) != payload.size() ||
        !out.commit()) {
        if (error) *error = QStringLiteral("导出配方失败：%1").arg(out.errorString());
        return false;
    }
    return true;
}

bool ProcessingPresetStore::importRecipeFromFile(const QString &path,
                                                 ProcessingRecipePreset *outRecipe,
                                                 QString *error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (error) *error = QStringLiteral("无法打开配方文件：%1").arg(file.errorString());
        return false;
    }
    QJsonParseError pe{};
    const auto doc = QJsonDocument::fromJson(file.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error) *error = QStringLiteral("配方 JSON 解析失败：%1").arg(pe.errorString());
        return false;
    }
    ProcessingRecipePreset parsed;
    if (!recipeFromJson(doc.object(), &parsed, error)) return false;
    if (!saveRecipe(parsed, error)) return false;
    if (outRecipe) *outRecipe = parsed;
    return true;
}

RecipeExecutionResult ProcessingPresetStore::executeRecipe(
    const cv::Mat &input,
    const ProcessingRecipePreset &recipe,
    const FilterExecutionContext &ctx) {
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    RecipeExecutionResult res;
    res.recipeName = recipe.name;
    res.display = recipe.display;
    if (input.empty()) {
        res.errorMessage = QStringLiteral("输入图像为空");
        return res;
    }
    res.sigmaBefore = estimateNoiseSigma(input);

    std::vector<const ProcessingRecipeStep *> activeSteps;
    for (const auto &s : recipe.steps) {
        if (s.enabled) activeSteps.push_back(&s);
    }

    const int totalSteps = static_cast<int>(activeSteps.size());
    auto &reg = ImageFilterRegistry::instance();
    cv::Mat current = input; // Zero-copy view until first mutating step or copy boundary

    for (int i = 0; i < totalSteps; ++i) {
        if (ctx.isCanceled()) {
            res.canceled = true;
            res.errorMessage = QStringLiteral("配方执行已取消");
            return res;
        }
        const auto *step = activeSteps[static_cast<std::size_t>(i)];
        auto algo = reg.find(step->algorithmId);
        if (!algo) {
            res.errorMessage =
                QStringLiteral("配方步骤 #%1 找不到算法：%2").arg(i + 1).arg(step->algorithmId);
            return res;
        }

        FilterExecutionContext subCtx;
        subCtx.cancel = ctx.cancel;
        subCtx.skipQImageCopy = true; // Pass cv::Mat directly between steps without QImage round-trips!
        subCtx.onProgress = [&ctx, i, totalSteps](int subPct) {
            const int overall =
                (i * 100 + std::clamp(subPct, 0, 100)) / std::max(1, totalSteps);
            ctx.reportProgress(overall);
        };

        // Isolate non-read-only algorithms on the input boundary
        const cv::Mat stepInput = (i == 0 && !algo->isInputReadOnly()) ? current.clone() : current;
        const auto stepRes = algo->execute(stepInput, step->params, subCtx);
        if (stepRes.canceled) {
            res.canceled = true;
            res.errorMessage = QStringLiteral("配方执行已取消");
            return res;
        }
        if (!stepRes.ok || stepRes.outputMat.empty()) {
            res.errorMessage =
                QStringLiteral("配方步骤 #%1 (%2) 执行失败：%3")
                    .arg(i + 1)
                    .arg(algo->displayName(), stepRes.errorMessage);
            return res;
        }
        current = stepRes.outputMat;
        ++res.stepsExecuted;
    }

    if (totalSteps == 0) {
        current = input.clone();
    }

    res.elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    res.sigmaAfter = estimateNoiseSigma(current);
    res.outputMat = std::move(current);
    if (!ctx.skipQImageCopy) {
        res.outputImage = cvMatToQImageCopy(res.outputMat);
    }
    res.ok = !res.outputMat.empty();
    res.summary = QStringLiteral("配方「%1」(%2 步) · %3 ms · σ: %4 → %5")
                      .arg(recipe.name)
                      .arg(res.stepsExecuted)
                      .arg(res.elapsedMs, 0, 'f', 1)
                      .arg(res.sigmaBefore, 0, 'f', 1)
                      .arg(res.sigmaAfter, 0, 'f', 1);
    ctx.reportProgress(100);
    return res;
}

} // namespace ct::proc
