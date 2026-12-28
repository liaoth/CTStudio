#include "AcquisitionServiceInternal.h"
#include "ContinuousTrajectory.h"

namespace ct::acq {

std::filesystem::path AcquisitionService::Impl::approvedCatalogPathLocked() const {
    if (defaultRoot.empty()) return {};
    return defaultRoot / L"approved_recipes.json";
}

bool AcquisitionService::Impl::writeApprovedCatalogToDiskLocked(const std::map<std::string, ScanRecipe> &recipesMap,
                                      std::string *errOut) const {
    const auto catPath = approvedCatalogPathLocked();
    if (catPath.empty()) return true;
    if (injectCatalogWriteFail.load(std::memory_order_acquire)) {
        if (errOut) *errOut = "已注入配方目录写入失败故障";
        return false;
    }
    const QString qPath = QString::fromStdWString(catPath.wstring());
    const QFileInfo fi(qPath);
    if (!QDir().mkpath(fi.absolutePath())) {
        if (errOut) *errOut = "无法创建已批准配方目录路径";
        return false;
    }
    QJsonArray arr;
    for (const auto &kv : recipesMap) {
        arr.append(recipeToJson(kv.second));
    }
    QJsonObject root{
        {QStringLiteral("formatVersion"), 1},
        {QStringLiteral("recipes"), arr}};
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    QSaveFile out(qPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Text) ||
        out.write(payload) != payload.size() || !out.commit()) {
        if (errOut) *errOut = out.errorString().toStdString();
        return false;
    }
    return true;
}

void AcquisitionService::Impl::buildDefaultApprovedMapLocked(std::map<std::string, ScanRecipe> *outMap) const {
    outMap->clear();
    auto addDefault = [this, outMap](PairId pair, ScanKind kind, const char *displayName) {
        const auto prof = catalog.pairProfile(pair);
        ScanRecipe r;
        r.recipeId = canonicalApprovedId(pair, kind);
        r.recipeVersion = 1;
        r.approvedBy = "system";
        r.name = displayName;
        r.pair = pair;
        r.kind = kind;
        r.focalSpot = prof.focalSpot;
        r.filterSlot = prof.filterSlot;
        r.collimatorHorizMm = prof.collimatorHorizMm;
        r.collimatorVertMm = prof.collimatorVertMm;
        r.rateHz = prof.defaultRateHz;
        r.tubeKv = 120.0;
        r.tubeMicroAmp = 150.0;
        r.frameCount = 8;
        r.projectionCount = 8;
        r.averageFrames = 2;
        r.scanSpanDeg = 360.0;
        r.discardFrames = 0;
        r.lineTrajectory.validSzStartMm = 10.0;
        r.lineTrajectory.validSzEndMm = 14.0;
        r.lineTrajectory.szStartMm = 8.0;
        r.lineTrajectory.szEndMm = 16.0;
        r.lineTrajectory.dzStartMm = 8.0;
        r.lineTrajectory.dzEndMm = 16.0;
        r.lineTrajectory.triggerPitchMm = 0.5;
        outMap->insert_or_assign(r.recipeId, std::move(r));
    };
    for (const auto pair : {PairId::P300_AREA, PairId::P600_AREA}) {
        addDefault(pair, ScanKind::AreaPreview, "Standard Area Preview");
        addDefault(pair, ScanKind::AreaDR, "Standard Area DR");
        addDefault(pair, ScanKind::AreaStepCT, "Standard Area Step CT");
        addDefault(pair, ScanKind::AreaContinuousCT, "Standard Area Cont. CT");
    }
    for (const auto pair : {PairId::P300_LINE, PairId::P600_LINE}) {
        addDefault(pair, ScanKind::LineDR, "Standard Line DR");
        addDefault(pair, ScanKind::LineCT, "Standard Line CT");
    }
}

void AcquisitionService::Impl::loadOrInitializeApprovedRecipesLocked() {
    const auto catPath = approvedCatalogPathLocked();
    if (catPath.empty()) {
        buildDefaultApprovedMapLocked(&approvedById);
        approvedCatalogUnavailable = false;
        approvedCatalogError.clear();
        return;
    }

    std::error_code ec;
    const bool exists = std::filesystem::exists(catPath, ec);
    if (ec) {
        approvedById.clear();
        approvedCatalogUnavailable = true;
        approvedCatalogError = "无法访问已批准配方目录：" + ec.message();
        alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                           "loadApprovedCatalog", approvedCatalogError, false);
        return;
    }

    std::error_code dbEc;
    const bool existingDbFile =
        !defaultRoot.empty() && std::filesystem::exists(defaultRoot / L"ctstudio.db", dbEc);
    const bool dbOpenFailed =
        !recipeRepo.isOpen() && (existingDbFile || !recipeRepoOpenError.empty() || static_cast<bool>(dbEc));

    if (!exists) {
        if (dbOpenFailed) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError =
                "现有配方数据库无法打开或版本不兼容，禁止初始化默认审批目录：" +
                (recipeRepoOpenError.empty() ? dbEc.message() : recipeRepoOpenError);
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "loadApprovedCatalogSqlite", approvedCatalogError, false);
            return;
        }
        std::map<std::string, ScanRecipe> defaults;
        if (recipeRepo.isOpen()) {
            std::string dbErr;
            if (!recipeRepo.loadLatestApprovedRecipes(&defaults, &dbErr)) {
                approvedById.clear();
                approvedCatalogUnavailable = true;
                approvedCatalogError = "SQLite 已批准配方库损坏或读取失败：" + dbErr;
                alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                                   "loadApprovedCatalogSqlite", approvedCatalogError, false);
                return;
            }
        }
        if (defaults.empty()) {
            buildDefaultApprovedMapLocked(&defaults);
        }
        std::string saveErr;
        if (!writeApprovedCatalogToDiskLocked(defaults, &saveErr)) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError = "初始化已批准配方目录失败：" + saveErr;
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "initApprovedCatalog", approvedCatalogError, false);
            return;
        }
        if (recipeRepo.isOpen()) {
            std::string syncErr;
            if (!recipeRepo.syncApprovedBatch(defaults, &syncErr)) {
                approvedById.clear();
                approvedCatalogUnavailable = true;
                approvedCatalogError = "同步默认已批准配方至 SQLite 失败：" + syncErr;
                alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                                   "syncApprovedCatalogSqlite", approvedCatalogError, false);
                return;
            }
        }
        approvedById = std::move(defaults);
        approvedCatalogUnavailable = false;
        approvedCatalogError.clear();
        return;
    }

    QFile f(QString::fromStdWString(catPath.wstring()));
    if (!f.open(QIODevice::ReadOnly)) {
        approvedById.clear();
        approvedCatalogUnavailable = true;
        approvedCatalogError = "已批准配方目录不可读：" + f.errorString().toStdString();
        alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                           "loadApprovedCatalog", approvedCatalogError, false);
        return;
    }

    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        approvedById.clear();
        approvedCatalogUnavailable = true;
        approvedCatalogError = "已批准配方目录 JSON 解析损坏：" + parseErr.errorString().toStdString();
        alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                           "loadApprovedCatalog", approvedCatalogError, false);
        return;
    }

    const QJsonObject root = doc.object();
    const auto fmtVal = root.value(QStringLiteral("formatVersion"));
    if (!fmtVal.isDouble() || fmtVal.toDouble() != 1.0 ||
        !root.value(QStringLiteral("recipes")).isArray()) {
        approvedById.clear();
        approvedCatalogUnavailable = true;
        approvedCatalogError = "已批准配方目录版本或结构无效";
        alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                           "loadApprovedCatalog", approvedCatalogError, false);
        return;
    }

    std::map<std::string, ScanRecipe> parsed;
    const QJsonArray arr = root.value(QStringLiteral("recipes")).toArray();
    for (const auto &elem : arr) {
        if (!elem.isObject()) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError = "已批准配方目录包含损坏条目";
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "loadApprovedCatalog", approvedCatalogError, false);
            return;
        }
        ScanRecipe r;
        std::string entryErr;
        if (!recipeFromJson(elem.toObject(), &r, &entryErr)) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError = entryErr;
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "loadApprovedCatalog", approvedCatalogError, false);
            return;
        }
        if (parsed.find(r.recipeId) != parsed.end()) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError = "已批准配方目录包含重复 recipeId：" + r.recipeId;
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "loadApprovedCatalog", approvedCatalogError, false);
            return;
        }
        parsed.insert_or_assign(r.recipeId, std::move(r));
    }

    // Verify consistency against SQLite BEFORE publishing approvedById (Fail-Closed on any conflict!)
    if (dbOpenFailed) {
        approvedById.clear();
        approvedCatalogUnavailable = true;
        approvedCatalogError =
            "现有配方数据库无法打开或版本不兼容，无法核验已批准配方一致性：" +
            (recipeRepoOpenError.empty() ? dbEc.message() : recipeRepoOpenError);
        alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                           "verifyApprovedCatalogSqlite", approvedCatalogError, false);
        return;
    }
    if (recipeRepo.isOpen()) {
        std::map<std::string, ScanRecipe> dbLatest;
        std::string dbErr;
        if (!recipeRepo.loadLatestApprovedRecipes(&dbLatest, &dbErr)) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError = "SQLite 已批准配方库损坏或读取失败：" + dbErr;
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "verifyApprovedCatalogSqlite", approvedCatalogError, false);
            return;
        }
        for (const auto &[id, jsonRec] : parsed) {
            const auto it = dbLatest.find(id);
            if (it == dbLatest.end()) continue;
            if (jsonRec.recipeVersion < it->second.recipeVersion) {
                approvedById.clear();
                approvedCatalogUnavailable = true;
                approvedCatalogError =
                    "已批准配方版本冲突（" + id + "）：JSON 为 v" +
                    std::to_string(jsonRec.recipeVersion) + "，低于 SQLite 已记录最新版本 v" +
                    std::to_string(it->second.recipeVersion);
                alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", id, 0,
                                   "verifyApprovedCatalogSqlite", approvedCatalogError, false);
                return;
            }
            if (jsonRec.recipeVersion == it->second.recipeVersion &&
                !recipeParametersMatch(jsonRec, it->second)) {
                approvedById.clear();
                approvedCatalogUnavailable = true;
                approvedCatalogError =
                    "已批准配方同版本参数冲突（" + id + " v" +
                    std::to_string(jsonRec.recipeVersion) +
                    "）：approved_recipes.json 与 SQLite 记录不一致";
                alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", id, 0,
                                   "verifyApprovedCatalogSqlite", approvedCatalogError, false);
                return;
            }
        }
        std::string syncErr;
        if (!recipeRepo.syncApprovedBatch(parsed, &syncErr)) {
            approvedById.clear();
            approvedCatalogUnavailable = true;
            approvedCatalogError = "同步已批准配方至 SQLite 失败（存在版本或数据冲突）：" + syncErr;
            alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                               "syncApprovedCatalogSqlite", approvedCatalogError, false);
            return;
        }
    }
    approvedById = std::move(parsed);
    approvedCatalogUnavailable = false;
    approvedCatalogError.clear();
    alarms.recordAudit(UserRole::Admin, "RecipeCatalog", "AcquisitionService", {}, 0,
                       "loadApprovedCatalog",
                       "Loaded " + std::to_string(approvedById.size()) + " approved recipes",
                       true);
}

PreFlightReport AcquisitionService::validateRecipe(const ScanRecipe &recipe,
                                                   bool forceDiskCheck) const {
    PreFlightReport rep;
    rep.estimatedSamples = calcPlannedSamples(recipe);

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->approvedCatalogUnavailable) {
            rep.blockingReasons.push_back(
                "已批准配方目录损坏或不可用：" + impl_->approvedCatalogError);
        }
    }
    if (impl_->devices.isSessionLocked()) {
        rep.blockingReasons.push_back(
            "当前高权限会话已锁定，禁止启动采集或修改配方，请先解锁或切换账号");
    }
    if (impl_->devices.currentRole() == UserRole::Operator &&
        !isApprovedRecipeExactMatch(recipe)) {
        rep.blockingReasons.push_back(
            "权限不足：操作员仅可执行未篡改且版本受控的已批准采集配方");
    }
    if (impl_->devices.systemState() != SystemState::Idle) {
        rep.blockingReasons.push_back("系统当前非 Idle 空闲状态（可能正在采集、切换或处于 FaultLocked）");
    }
    if (recipe.pair != impl_->devices.activePair()) {
        rep.blockingReasons.push_back("配方目标组合与当前已生效活动组合不一致，请先执行组合切换");
    }
    const bool linePair = isLinePair(recipe.pair);
    const bool lineScan = (recipe.kind == ScanKind::LineDR || recipe.kind == ScanKind::LineCT);
    if (linePair != lineScan) {
        rep.blockingReasons.push_back("扫描流程类型（面阵/线阵）与所选源探组合不匹配");
    }
    if (const auto patErr = validateScanPatternSupport(recipe); !patErr.ok()) {
        rep.blockingReasons.push_back(patErr.message);
    }

    const auto gateErr = impl_->devices.evaluateRuntimeSafetyGate();
    if (!gateErr.ok()) {
        rep.blockingReasons.push_back("安全联锁未通过：" + gateErr.message);
    }

    auto *src = impl_->devices.source(pairSource(recipe.pair));
    auto *det = impl_->devices.detector(pairDetector(recipe.pair));
    std::optional<SourceSnapshot> srcSnap;
    std::optional<DetectorSnapshot> detSnap;

    if (src) srcSnap = src->snapshot();
    if (!srcSnap.has_value() || srcSnap->connection != ConnectionState::Connected ||
        srcSnap->quality != DataQuality::Fresh) {
        rep.blockingReasons.push_back("活动射线源未连接或状态质量非 Fresh");
    } else if (srcSnap->isLockingXray) {
        rep.blockingReasons.push_back("活动射线源处于闪络锁定（IsLockingXray）");
    }

    int pxW = 256;
    int pxH = 256;
    if (det) detSnap = det->snapshot();
    if (!detSnap.has_value() || detSnap->connection != ConnectionState::Connected ||
        detSnap->quality != DataQuality::Fresh) {
        rep.blockingReasons.push_back("活动探测器未连接或状态质量非 Fresh");
    } else {
        for (const auto &m : detSnap->capabilities.modes) {
            if (m.modeId == recipe.detectorModeId) {
                if ((recipe.kind == ScanKind::AreaStepCT || recipe.freeRunningTiming) && !m.continuousSupported)
                    rep.blockingReasons.push_back("当前探测器模式不支持连续图像流");
                pxW = m.width > 0 ? m.width : m.channels;
                pxH = m.height > 0 ? m.height : 1;
                break;
            }
        }
    }
    if (recipe.areaRoi.enabled) {
        const bool detFresh = detSnap.has_value() &&
                              detSnap->connection == ConnectionState::Connected &&
                              detSnap->quality == DataQuality::Fresh;
        int effW = pxW;
        int effH = pxH;
        if (detFresh && det != nullptr) {
            if (const auto resolved = det->resolveImageMap(pxW, pxH); resolved.has_value()) {
                effW = resolved->w;
                effH = resolved->h;
            }
        }
        if (lineScan) {
            rep.blockingReasons.push_back("面阵 ROI 裁剪仅适用于面阵扫描配方");
        } else if (!recipe.areaRoi.isValid()) {
            rep.blockingReasons.push_back("面阵 ROI 参数无效（x/y 须 ≥ 0 且宽高须 > 0）");
        } else if (detFresh && !recipe.areaRoi.fitsIn(effW, effH)) {
            rep.blockingReasons.push_back("面阵 ROI 超出当前所选探测器模式的有效像素尺寸");
        } else {
            pxW = recipe.areaRoi.width;
            pxH = recipe.areaRoi.height;
        }
    }
    rep.estimatedBytes =
        rep.estimatedSamples * static_cast<std::uint64_t>(pxW) *
        static_cast<std::uint64_t>(pxH) * sizeof(std::uint16_t);

    if (srcSnap.has_value() && !srcSnap->identity.simulated) {
        const auto safeSnap = impl_->devices.safetyMonitor()
                                  ? impl_->devices.safetyMonitor()->snapshot()
                                  : InterlockSnapshot{};
        const bool realSafetyOk = safeSnap.connection == ConnectionState::Connected &&
                                  !safeSnap.identity.simulated &&
                                  safeSnap.identity.hardwareConfirmed;
        const bool tubeInterlockOptInOk =
            srcSnap->allowTubeInterlockWithoutSafetyIo &&
            srcSnap->tubeHardwareInterlockReady();
        if (!srcSnap->identity.hardwareConfirmed || (!realSafetyOk && !tubeInterlockOptInOk)) {
            rep.blockingReasons.push_back(
                srcSnap->allowTubeInterlockWithoutSafetyIo
                    ? "射线源本体硬件联锁/真空/冷却/状态未满足出束条件，禁止启动出束采集（R01-TubeInterlock）"
                    : "混合实机模式仅允许只读遥测与通信调试：安全联锁未接实机确认，禁止向真实射线源启动出束采集（R01）");
        }
    }

    if (srcSnap.has_value() && detSnap.has_value()) {
        const auto cs = impl_->devices.collimator()
                            ? impl_->devices.collimator()->snapshot()
                            : CollimatorSnapshot{};
        const auto fs = impl_->devices.filterChanger()
                            ? impl_->devices.filterChanger()->snapshot()
                            : FilterSnapshot{};
        const auto hwMatch =
            impl_->checkRecipeHardwareMatch(recipe, *srcSnap, cs, fs);
        if (!hwMatch.ok()) {
            rep.blockingReasons.push_back(hwMatch.message);
        }
        const bool isRealPair = !srcSnap->identity.simulated || !detSnap->identity.simulated;
        const bool isPreviewOnly = (recipe.kind == ScanKind::AreaPreview && !recipe.savePreviewData);
        const bool isFormalCt =
            (recipe.kind == ScanKind::AreaStepCT || recipe.kind == ScanKind::AreaContinuousCT ||
             recipe.kind == ScanKind::LineCT);
        const auto compat = impl_->catalog.verifyCompatibility(
            recipe.pair, srcSnap->identity.serialNumber, detSnap->identity.serialNumber,
            recipe.detectorModeId, srcSnap->actualFocus, fs.actualSlot,
            cs.actualHorizontalMm, cs.actualVerticalMm, recipe.tubeKv,
            isRealPair);
        if (!compat.ok()) {
            const bool warnOnlyForPreviewOrDr =
                (isPreviewOnly && compat.operation == "SyntheticCalibrationBlocked") ||
                ((isPreviewOnly || recipe.kind == ScanKind::AreaDR) &&
                 isRealPair && compat.operation == "CalibrationMode");
            if (warnOnlyForPreviewOrDr) {
                rep.warnings.push_back("校准提示：" + compat.message);
            } else {
                rep.blockingReasons.push_back("几何与校准兼容性阻断：" + compat.message);
            }
        }
        if (pairSource(recipe.pair) == SourceId::S300 &&
            impl_->devices.filterChanger() != nullptr &&
            fs.connection == ConnectionState::Connected &&
            fs.quality == DataQuality::Fresh) {
            if (fs.actualSlot <= 0) {
                rep.warnings.push_back(
                    "滤波片当前位于两档之间（非 1–15 标定档位），请确认滤片位置");
            } else {
                const auto prof = impl_->catalog.pairProfile(recipe.pair);
                const auto cal = impl_->catalog.calibration(recipe.pair, prof.calibrationVersion);
                if (cal.has_value() && cal->filterSlot > 0 && cal->filterSlot != fs.actualSlot) {
                    if (isRealPair && isFormalCt) {
                        rep.blockingReasons.push_back(
                            "正式 CT 校准阻断：当前滤波片档位（#" + std::to_string(fs.actualSlot) +
                            "）与已标定档位（#" + std::to_string(cal->filterSlot) +
                            "）不一致，请先切换滤波片或重新完成增益校正（N3）");
                    } else {
                        rep.warnings.push_back(
                            "当前滤波片档位（#" + std::to_string(fs.actualSlot) +
                            "）与上次参考校准档位（#" + std::to_string(cal->filterSlot) +
                            "）不同，建议必要时在探测器面板复校");
                    }
                }
                if (recipe.filterSlot > 0 && recipe.filterSlot != fs.actualSlot) {
                    rep.warnings.push_back(
                        "配方预设滤波片（#" + std::to_string(recipe.filterSlot) +
                        "）与当前实际档位（#" + std::to_string(fs.actualSlot) +
                        "）不同，将按当前实际档位采集");
                }
            }
        }
        if (recipe.pair == PairId::P600_AREA &&
            (recipe.kind == ScanKind::AreaStepCT || recipe.kind == ScanKind::AreaContinuousCT) &&
            impl_->devices.motion() && !impl_->devices.motion()->snapshot().identity.simulated) {
            rep.blockingReasons.push_back(
                "实机 P600 面阵 CT 尚未完成专属 TY/DY 零点几何标定，当前不可用（N1）");
        }
    }

    // Motion checks for recipes that require motion OR optional pre-scan positioning (Section 8.1)
    const bool hasPrePositioning =
        recipe.prePositioning.enabled && !recipe.prePositioning.axisTargets.empty();
    if (requiresMotion(recipe)) {
        auto *mot = impl_->devices.motion();
        std::optional<MotionSnapshot> motSnap;
        if (mot) motSnap = mot->snapshot();
        if (!motSnap.has_value() || motSnap->connection != ConnectionState::Connected) {
            rep.blockingReasons.push_back("运动控制器未连接");
        } else {
            const auto &ms = *motSnap;
            if (recipe.freeRunningTiming && srcSnap && detSnap) {
                if (const auto e=validateFlightDevices(recipe,ms,*srcSnap,*detSnap,impl_->flightCalibrations); !e.ok())
                    rep.blockingReasons.push_back(e.message);
            }
            if (const auto e = validateAreaTrajectory(recipe,ms,*mot,
                    srcSnap ? &*srcSnap : nullptr,detSnap ? &*detSnap : nullptr); !e.ok())
                rep.blockingReasons.push_back(e.message);
            if ((ms.szDzCoupled || ms.szDzCouplingOwned) && recipe.kind != ScanKind::AreaStepCT &&
                !recipe.freeRunningTiming)
                rep.blockingReasons.push_back("自动扫描前请解除 SZ/DZ 手动同步");
            if (hasPrePositioning) {
                for (const auto &target : recipe.prePositioning.axisTargets) {
                    if (!std::isfinite(target.targetPos) || !std::isfinite(target.speed) ||
                        target.speed < 0.01) {
                        rep.blockingReasons.push_back(
                            std::string("前置定位目标参数无效（") + toString(target.axis) + "）");
                        continue;
                    }
                    const auto *st = ms.axis(target.axis);
                    if (!st || !st->configured || !st->enabled || !st->homed || st->faulted) {
                        rep.blockingReasons.push_back(
                            std::string("前置定位轴未使能、未回零或存在故障（") +
                            toString(target.axis) + "）");
                    }
                }
            }
            if (recipe.kind == ScanKind::AreaStepCT || recipe.kind == ScanKind::AreaContinuousCT ||
                recipe.kind == ScanKind::LineCT) {
                if (!std::isfinite(recipe.continuousAngularVelDegPerSec) ||
                    recipe.continuousAngularVelDegPerSec < 0.01 ||
                    (recipe.rotationDirection != 1 && recipe.rotationDirection != -1))
                    rep.blockingReasons.push_back("转台速度或方向无效");
            }
            if (recipe.kind == ScanKind::LineDR || recipe.kind == ScanKind::LineCT) {
                for (const auto ax : {AxisId::SZ, AxisId::DZ}) {
                    const auto *st = ms.axis(ax);
                    if (!st || !st->configured || !st->enabled || !st->homed || st->faulted)
                        rep.blockingReasons.push_back(std::string(toString(ax)) +
                                                      " 轴未使能、未回零或存在故障");
                }
            }
            if (recipe.kind == ScanKind::AreaStepCT || recipe.kind == ScanKind::AreaContinuousCT ||
                recipe.kind == ScanKind::LineCT) {
                const auto *tr = ms.axis(AxisId::TR);
                if (!tr || !tr->configured || !tr->enabled || !tr->homed || tr->faulted) {
                    rep.blockingReasons.push_back("TR 转台轴未使能、未回零或存在故障");
                }
            }
            if (recipe.kind == ScanKind::AreaContinuousCT && !recipe.freeRunningTiming &&
                !ms.supportsHardwareEncoderTrigger) {
                rep.blockingReasons.push_back("运动控制器不支持连续 CT 所需的硬件编码器比较触发");
            }
        }
    }

    // Disk space check (strict on startRun / explicit validation; cached for UI polling)
    const auto outRoot =
        recipe.projectRoot.empty() ? impl_->defaultRoot : recipe.projectRoot;
    if (outRoot.empty()) {
        rep.blockingReasons.push_back("输出项目目录为空");
    } else {
        constexpr auto kDiskCacheTtl = std::chrono::seconds(5);
        const auto now = SteadyClock::now();
        bool useCache = false;
        bool diskOk = false;
        std::uint64_t availBytes = 0;
        std::string diskErr;
        if (!forceDiskCheck) {
            std::lock_guard<std::mutex> lk(impl_->diskCacheMutex);
            if (impl_->cachedDiskAt != SteadyClock::time_point{} &&
                impl_->cachedDiskRoot == outRoot &&
                (now - impl_->cachedDiskAt) < kDiskCacheTtl) {
                useCache = true;
                diskOk = impl_->cachedDiskWritable;
                availBytes = impl_->cachedDiskAvailable;
                diskErr = impl_->cachedDiskError;
            }
        }
        if (!useCache) {
            std::error_code ec;
            std::filesystem::create_directories(outRoot, ec);
            if (ec) {
                diskOk = false;
                diskErr = ec.message();
            } else {
                const auto sp = std::filesystem::space(outRoot, ec);
                if (ec) {
                    diskOk = false;
                    diskErr = "无法查询剩余磁盘空间：" + ec.message();
                } else {
                    diskOk = true;
                    availBytes = sp.available;
                }
            }
            std::lock_guard<std::mutex> lk(impl_->diskCacheMutex);
            impl_->cachedDiskRoot = outRoot;
            impl_->cachedDiskAt = now;
            impl_->cachedDiskWritable = diskOk;
            impl_->cachedDiskAvailable = availBytes;
            impl_->cachedDiskError = diskErr;
        }
        if (!diskOk) {
            rep.blockingReasons.push_back("输出目录不可创建/不可写：" + diskErr);
        } else if (availBytes < rep.estimatedBytes + 16ULL * 1024ULL * 1024ULL) {
            rep.blockingReasons.push_back("磁盘可用剩余空间低于预计采集数据量及安全余量");
        }
    }

    rep.passed = rep.blockingReasons.empty();
    return rep;
}

std::vector<ScanRecipe> AcquisitionService::approvedRecipes(
    std::optional<PairId> pairFilter) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->approvedCatalogUnavailable) return {};
    std::vector<ScanRecipe> out;
    for (const auto &kv : impl_->approvedById) {
        if (!pairFilter.has_value() || kv.second.pair == *pairFilter) {
            out.push_back(kv.second);
        }
    }
    return out;
}

std::optional<ScanRecipe> AcquisitionService::approvedRecipe(
    const std::string &recipeId) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->approvedCatalogUnavailable) return std::nullopt;
    const auto it = impl_->approvedById.find(recipeId);
    if (it == impl_->approvedById.end()) return std::nullopt;
    return it->second;
}

std::optional<ScanRecipe> AcquisitionService::defaultApprovedRecipe(
    PairId pair, ScanKind kind) const {
    return approvedRecipe(canonicalApprovedId(pair, kind));
}

bool AcquisitionService::stepBeamHoldAvailable(const ScanRecipe &r) const {
    if (r.kind != ScanKind::AreaStepCT) return false;
    auto &devices = impl_->devices;
    auto *mot = devices.motion();
    auto *src = devices.source(pairSource(r.pair));
    auto *det = devices.detector(pairDetector(r.pair));
    if (!mot || !src || !det) return false;
    const auto motion = mot->snapshot();
    if (simulatedStepHold(r,motion,src->snapshot(),det->snapshot())) return true;
    if (r.scanPattern != CtScanPattern::StandardCircular || motion.szDzCoupled ||
        motion.szDzCouplingOwned || motion.szDzConfirmationRequired) return false;
    const auto approved = defaultApprovedRecipe(r.pair,r.kind);
    return approved && approved->scanPattern == r.scanPattern && approved->keepXRayOnBetweenSteps;
}

bool AcquisitionService::isApprovedCatalogAvailable() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return !impl_->approvedCatalogUnavailable;
}

std::string AcquisitionService::approvedCatalogError() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->approvedCatalogError;
}

void AcquisitionService::setApprovedCatalogWriteFailureForTest(bool fail) {
    impl_->injectCatalogWriteFail.store(fail, std::memory_order_release);
}

CommandResult AcquisitionService::approveRecipe(const ScanRecipe &recipe,
                                              ScanRecipe *outApproved) {
    const auto cmdId = impl_->devices.nextCommandId();
    const bool locked = impl_->devices.isSessionLocked();
    const UserRole role = impl_->devices.currentRole();
    if (locked || role == UserRole::Operator) {
        impl_->alarms.recordAudit(
            role, "RBAC", "AcquisitionService", {}, cmdId, "approveRecipe",
            locked ? "权限拒绝：高权限会话已锁定，无法批准配方"
                   : "权限拒绝：操作员无权审批或修订采集配方",
            false);
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::PermissionDenied, "AcquisitionService",
                            "approveRecipe",
                            locked ? "会话已锁定：请先解锁后再审批配方"
                                   : "权限不足：仅工程师或管理员可审批采集配方"),
            cmdId);
    }
    if (recipe.recipeId.empty() || recipe.tubeKv <= 0.0 || recipe.tubeMicroAmp <= 0.0 ||
        recipe.rateHz <= 0.0) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "AcquisitionService",
                            "approveRecipe", "配方 ID、管压/管流或采集帧率参数无效"),
            cmdId);
    }
    const bool linePair = isLinePair(recipe.pair);
    const bool lineScan = (recipe.kind == ScanKind::LineDR || recipe.kind == ScanKind::LineCT);
    if (linePair != lineScan) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "AcquisitionService",
                            "approveRecipe", "配方扫描类型与源探组合不匹配"),
            cmdId);
    }

    ScanRecipe stored = recipe;
    stored.approvedBy = impl_->devices.currentUserId();
    if (stored.approvedBy.empty()) stored.approvedBy = "engineer";
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->approvedCatalogUnavailable) {
            impl_->alarms.recordAudit(
                role, "RecipeApprove", "AcquisitionService", recipe.recipeId, cmdId,
                "approveRecipe",
                "拒绝审批：已批准配方目录损坏或不可用（" + impl_->approvedCatalogError + "）",
                false);
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Storage, "AcquisitionService",
                                "approveRecipe",
                                "已批准配方目录不可用：" + impl_->approvedCatalogError),
                cmdId);
        }
        auto stagedMap = impl_->approvedById;
        const auto it = stagedMap.find(stored.recipeId);
        const std::uint32_t prevVer = (it != stagedMap.end()) ? it->second.recipeVersion : 0;
        stored.recipeVersion = std::max<std::uint32_t>(prevVer + 1, std::max<std::uint32_t>(1, recipe.recipeVersion));
        if (stored.name.empty()) stored.name = stored.recipeId;
        ScanRecipe roundTrip;
        std::string valErr;
        if (!recipeFromJson(recipeToJson(stored), &roundTrip, &valErr)) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::InvalidArgument, "AcquisitionService",
                                "approveRecipe", valErr),
                cmdId);
        }
        stagedMap.insert_or_assign(stored.recipeId, stored);

        std::string saveErr;
        if (!impl_->writeApprovedCatalogToDiskLocked(stagedMap, &saveErr)) {
            impl_->alarms.recordAudit(
                role, "RecipeApprove", "AcquisitionService", stored.recipeId, cmdId,
                "approveRecipe", "审批持久化失败并已回滚：" + saveErr, false);
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Storage, "AcquisitionService",
                                "approveRecipe", "保存已批准配方目录失败：" + saveErr),
                cmdId);
        }
        if (impl_->recipeRepo.isOpen()) {
            std::string dbErr;
            if (!impl_->recipeRepo.recordApprovedVersion(stored, &dbErr)) {
                std::string rollbackErr;
                (void)impl_->writeApprovedCatalogToDiskLocked(impl_->approvedById, &rollbackErr);
                impl_->alarms.recordAudit(
                    role, "RecipeApprove", "AcquisitionService", stored.recipeId, cmdId,
                    "approveRecipe", "写入 SQLite 审批版本失败并已回滚：" + dbErr, false);
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::Storage, "AcquisitionService",
                                    "approveRecipe",
                                    "保存已批准配方至 SQLite 失败：" + dbErr),
                    cmdId);
            }
        }
        impl_->approvedById = std::move(stagedMap);
    }
    if (outApproved) *outApproved = stored;
    impl_->alarms.recordAudit(
        role, "RecipeApprove", "AcquisitionService", stored.recipeId, cmdId,
        "approveRecipe",
        stored.recipeId + " v" + std::to_string(stored.recipeVersion) +
            " by " + stored.approvedBy +
            " (" + std::to_string(static_cast<int>(stored.tubeKv)) + "kV/" +
            std::to_string(static_cast<int>(stored.tubeMicroAmp)) + "uA)",
        true);
    return CommandResult::success(cmdId);
}

bool AcquisitionService::isApprovedRecipeExactMatch(const ScanRecipe &candidate) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->approvedCatalogUnavailable) return false;
    const auto it = impl_->approvedById.find(candidate.recipeId);
    if (it == impl_->approvedById.end()) return false;
    return recipeParametersMatch(candidate, it->second);
}

RecipeRepository &AcquisitionService::recipeRepository() { return impl_->recipeRepo; }
const RecipeRepository &AcquisitionService::recipeRepository() const { return impl_->recipeRepo; }
RunIndexStore &AcquisitionService::runIndexStore() { return impl_->runIndex; }
const RunIndexStore &AcquisitionService::runIndexStore() const { return impl_->runIndex; }

} // namespace ct::acq
