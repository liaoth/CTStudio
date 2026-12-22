#include "CtAcquisitionTestHarness.h"

#include "acquisition/AcquisitionDatabase.h"
#include "acquisition/AutoExposureSession.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlQuery>

#include <cmath>

namespace {

using namespace ct::acq;
using namespace ct_acq_test;

TEST(CtAcquisition, Pr3_AreaScanRoiAppliedAcrossAllAreaWorkflowsAndUpdatesGeometry) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &acq = env.rt->acquisition();

    // 1. Out-of-bounds, invalid, and Line-scan ROI must be rejected in validateRecipe()
    {
        ScanRecipe invalidRoi;
        invalidRoi.pair = PairId::P300_AREA;
        invalidRoi.kind = ScanKind::AreaDR;
        invalidRoi.areaRoi = AreaScanRoi{true, -1, 0, 64, 64};
        EXPECT_FALSE(acq.validateRecipe(invalidRoi).passed);

        ScanRecipe oobRoi = invalidRoi;
        oobRoi.areaRoi = AreaScanRoi{true, 40, 30, 32, 24}; // Sim D4343 mode 0 is 64x48
        EXPECT_FALSE(acq.validateRecipe(oobRoi).passed);

        // P2-2: Unrotated 64x48 detector must NOT accept swapped 48x64 ROI before emission
        ScanRecipe swappedRoi = invalidRoi;
        swappedRoi.areaRoi = AreaScanRoi{true, 0, 0, 48, 64};
        EXPECT_FALSE(acq.validateRecipe(swappedRoi).passed);

        ScanRecipe lineRoi;
        lineRoi.pair = PairId::P300_LINE;
        lineRoi.kind = ScanKind::LineDR;
        lineRoi.areaRoi = AreaScanRoi{true, 0, 0, 32, 24};
        EXPECT_FALSE(acq.validateRecipe(lineRoi).passed);
    }

    // 2. Estimated bytes must reflect cropped ROI rather than full detector frame (64x48)
    ScanRecipe fullDr;
    fullDr.pair = PairId::P300_AREA;
    fullDr.kind = ScanKind::AreaDR;
    fullDr.frameCount = 2;
    fullDr.averageFrames = 2;
    const auto fullPre = acq.validateRecipe(fullDr);
    ASSERT_TRUE(fullPre.passed);

    ScanRecipe roiDr = fullDr;
    roiDr.name = "ROI Area DR";
    roiDr.areaRoi = AreaScanRoi{true, 8, 6, 36, 28}; // Asymmetric off-center ROI within 64x48
    const auto roiPre = acq.validateRecipe(roiDr);
    ASSERT_TRUE(roiPre.passed);
    EXPECT_LT(roiPre.estimatedBytes, fullPre.estimatedBytes);
    EXPECT_EQ(roiPre.estimatedBytes, 4ULL * 36ULL * 28ULL * sizeof(std::uint16_t));

    // 3. AreaPreview with ROI -> preview packet has cropped dimensions & valid imageMap
    {
        ScanRecipe prev;
        prev.pair = PairId::P300_AREA;
        prev.kind = ScanKind::AreaPreview;
        prev.frameCount = 2;
        prev.areaRoi = AreaScanRoi{true, 10, 4, 32, 24};
        ASSERT_TRUE(acq.startRun(prev).ok());
        const auto sum = acq.waitForCurrentRun();
        EXPECT_EQ(sum.state, RunState::Completed);
        const auto pkt = acq.takeLatestPreview();
        ASSERT_TRUE(pkt.has_value());
        EXPECT_EQ(pkt->width, 32);
        EXPECT_EQ(pkt->height, 24);
        EXPECT_EQ(pkt->pixels->size(), 32u * 24u);
        EXPECT_TRUE(pkt->imageMap.valid());
        EXPECT_EQ(pkt->imageMap.x, 10);
        EXPECT_EQ(pkt->imageMap.y, 4);
        EXPECT_EQ(pkt->imageMap.w, 32);
        EXPECT_EQ(pkt->imageMap.h, 24);
    }

    // 4. AreaDR with ROI -> persisted frames, averaged artifact & recipe.json carry ROI
    {
        ASSERT_TRUE(acq.startRun(roiDr).ok());
        const auto sum = acq.waitForCurrentRun();
        EXPECT_EQ(sum.state, RunState::Completed);
        const auto recipeJson = readJsonFile(sum.runDirectory / L"recipe.json");
        const auto roiObj = recipeJson.value(QStringLiteral("areaRoi")).toObject();
        EXPECT_TRUE(roiObj.value(QStringLiteral("enabled")).toBool());
        EXPECT_EQ(roiObj.value(QStringLiteral("x")).toInt(), 8);
        EXPECT_EQ(roiObj.value(QStringLiteral("y")).toInt(), 6);
        EXPECT_EQ(roiObj.value(QStringLiteral("width")).toInt(), 36);
        EXPECT_EQ(roiObj.value(QStringLiteral("height")).toInt(), 28);
        // P1-2: index/samples-000001.jsonl must carry updated compact strideBytes == roi.width * 2
        const std::string chunkMeta =
            readTextFile(sum.runDirectory / L"index" / L"samples-000001.jsonl");
        ASSERT_FALSE(chunkMeta.empty());
        const auto nlPos = chunkMeta.find('\n');
        const auto firstLine = (nlPos == std::string::npos) ? chunkMeta : chunkMeta.substr(0, nlPos);
        const auto frameJson = QJsonDocument::fromJson(QByteArray::fromStdString(firstLine)).object();
        EXPECT_EQ(frameJson.value(QStringLiteral("width")).toInt(), 36);
        EXPECT_EQ(frameJson.value(QStringLiteral("height")).toInt(), 28);
        EXPECT_EQ(frameJson.value(QStringLiteral("strideBytes")).toInt(), 36 * 2);

        const auto derivedMeta = readJsonFile(sum.runDirectory / L"derived" / L"averaged-dr.json");
        EXPECT_EQ(derivedMeta.value(QStringLiteral("width")).toInt(), 36);
        EXPECT_EQ(derivedMeta.value(QStringLiteral("height")).toInt(), 28);
    }

    // 5. AreaStepCT with asymmetric ROI + CaptureOptions export -> VG geometry reflects cropCenterOffsetMm!
    {
        CaptureOptions cap;
        cap.root = env.tempDir.path() + QStringLiteral("/capture_roi_ct");
        cap.ct = QStringLiteral("tif");
        cap.dr = QStringLiteral("tif");
        cap.part = QStringLiteral("RoiStepCt");
        ASSERT_TRUE(cap.prepare());

        ScanRecipe ct;
        ct.pair = PairId::P300_AREA;
        ct.kind = ScanKind::AreaStepCT;
        ct.name = "ROI Step CT";
        ct.projectionCount = 3;
        ct.framesPerProjection = 1;
        ct.scanSpanDeg = 180.0;
        ct.settleTimeMs = 1;
        ct.areaRoi = AreaScanRoi{true, 12, 6, 36, 30}; // Asymmetric off-center within 64x48
        ASSERT_TRUE(acq.startSavedRun(ct, cap).ok());
        const auto sum = acq.waitForCurrentRun();
        EXPECT_EQ(sum.state, RunState::Completed) << sum.terminationReason;
        ASSERT_TRUE(waitSaveIdle());

        const auto acqJson = readJsonFile(sum.runDirectory / L"Acquisition.json");
        EXPECT_EQ(acqJson.value(QStringLiteral("width")).toInt(), 36);
        EXPECT_EQ(acqJson.value(QStringLiteral("height")).toInt(), 30);
        const auto detImg = acqJson.value(QStringLiteral("detectorImage")).toObject();
        const auto roiArr = detImg.value(QStringLiteral("roi")).toArray();
        ASSERT_EQ(roiArr.size(), 4);
        EXPECT_EQ(roiArr[0].toInt(), 12);
        EXPECT_EQ(roiArr[1].toInt(), 6);
        EXPECT_EQ(roiArr[2].toInt(), 36);
        EXPECT_EQ(roiArr[3].toInt(), 30);

        const auto vgRoot = readJsonFile(sum.runDirectory / L"VG_Reconstruction.json");
        const auto vgJson = vgRoot.value(QStringLiteral("geometry")).toObject();
        const auto detPix = vgJson.value(QStringLiteral("detectorPixel")).toArray();
        ASSERT_EQ(detPix.size(), 2);
        EXPECT_EQ(detPix[0].toInt(), 36);
        EXPECT_EQ(detPix[1].toInt(), 30);
        const auto offsetArr = vgJson.value(QStringLiteral("detectorOffset")).toArray();
        ASSERT_EQ(offsetArr.size(), 2);
        // Asymmetric ROI shifts crop center away from detector principal point -> non-zero offset!
        EXPECT_GT(std::abs(offsetArr[0].toDouble()) + std::abs(offsetArr[1].toDouble()), 1e-4);
    }

    // 6. AreaContinuousCT with ROI -> cropped fly-scan projections succeed
    {
        ScanRecipe cont;
        cont.pair = PairId::P300_AREA;
        cont.kind = ScanKind::AreaContinuousCT;
        cont.name = "ROI Continuous CT";
        cont.projectionCount = 4;
        cont.scanSpanDeg = 90.0;
        cont.continuousAngularVelDegPerSec = 30.0;
        cont.areaRoi = AreaScanRoi{true, 4, 4, 40, 28};
        ASSERT_TRUE(acq.startRun(cont).ok());
        const auto sum = acq.waitForCurrentRun();
        EXPECT_EQ(sum.state, RunState::Completed) << sum.terminationReason;
        const auto pkt = acq.takeLatestPreview();
        ASSERT_TRUE(pkt.has_value());
        EXPECT_EQ(pkt->width, 40);
        EXPECT_EQ(pkt->height, 28);
    }
}

TEST(CtAcquisition, Pr3_PreScanPositioningMovesAxesBeforeGeometryFreezeAndRejectsInvalid) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &acq = env.rt->acquisition();

    // Invalid pre-positioning speed must be blocked in validateRecipe()
    {
        ScanRecipe bad;
        bad.pair = PairId::P300_AREA;
        bad.kind = ScanKind::AreaDR;
        bad.prePositioning.enabled = true;
        bad.prePositioning.axisTargets.push_back(PreScanAxisTarget{AxisId::TX, 15.0, 0.0});
        EXPECT_FALSE(acq.validateRecipe(bad).passed);
    }

    // Valid pre-positioning moves TX and TY before scan and freezes new SOD in geometry.json
    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaDR;
    r.name = "Multi-Station Positioned DR";
    r.frameCount = 2;
    r.averageFrames = 1;
    r.prePositioning.enabled = true;
    r.prePositioning.axisTargets = {
        PreScanAxisTarget{AxisId::TX, 25.0, 20.0},
        PreScanAxisTarget{AxisId::TY, 240.0, 20.0},
    };
    ASSERT_TRUE(acq.validateRecipe(r).passed);
    ASSERT_TRUE(acq.startRun(r).ok());
    const auto sum = acq.waitForCurrentRun();
    EXPECT_EQ(sum.state, RunState::Completed) << sum.terminationReason;

    const auto motSnap = env.rt->devices().motion()->snapshot();
    ASSERT_NE(motSnap.axis(AxisId::TX), nullptr);
    ASSERT_NE(motSnap.axis(AxisId::TY), nullptr);
    EXPECT_NEAR(motSnap.axis(AxisId::TX)->position, 25.0, 0.5);
    EXPECT_NEAR(motSnap.axis(AxisId::TY)->position, 240.0, 0.5);

    const auto geomJson = readJsonFile(sum.runDirectory / L"geometry.json");
    EXPECT_NEAR(geomJson.value(QStringLiteral("sodMm")).toDouble(), 240.0, 0.5);
}

TEST(CtAcquisition, Pr3_SqliteRecipeRepositoryAndRunIndexStorePersistence) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &acq = env.rt->acquisition();
    auto &repo = acq.recipeRepository();
    auto &idx = acq.runIndexStore();

    ASSERT_TRUE(repo.isOpen());
    ASSERT_TRUE(idx.isOpen());
    EXPECT_TRUE(std::filesystem::exists(repo.databasePath()));

    // 1. Template CRUD with layered AreaScanRoi, PreScanPositioning & CtScanPattern
    RecipeTemplateRecord tmpl;
    tmpl.templateId = "tmpl.pcb.offset_roi";
    tmpl.name = "PCB Offset ROI CT";
    tmpl.category = "PCB";
    tmpl.notes = "Strip air border and use offset detector";
    tmpl.recipe.recipeId = "recipe.pcb.offset_roi";
    tmpl.recipe.name = tmpl.name;
    tmpl.recipe.pair = PairId::P300_AREA;
    tmpl.recipe.kind = ScanKind::AreaStepCT;
    tmpl.recipe.scanPattern = CtScanPattern::OffsetDetector;
    tmpl.recipe.areaRoi = AreaScanRoi{true, 16, 32, 160, 128};
    tmpl.recipe.prePositioning.enabled = true;
    tmpl.recipe.prePositioning.axisTargets = {PreScanAxisTarget{AxisId::TX, 12.5, 10.0}};
    tmpl.recipe.templateCategory = tmpl.category;
    tmpl.recipe.notes = tmpl.notes;

    std::string err;
    ASSERT_TRUE(repo.saveTemplate(tmpl, &err)) << err;
    const auto loadedTmpl = repo.findTemplate(tmpl.templateId);
    ASSERT_TRUE(loadedTmpl.has_value());
    EXPECT_EQ(loadedTmpl->recipe.scanPattern, CtScanPattern::OffsetDetector);
    EXPECT_EQ(loadedTmpl->recipe.areaRoi, tmpl.recipe.areaRoi);
    EXPECT_TRUE(loadedTmpl->recipe.prePositioning.enabled);
    ASSERT_EQ(loadedTmpl->recipe.prePositioning.axisTargets.size(), 1u);
    EXPECT_DOUBLE_EQ(loadedTmpl->recipe.prePositioning.axisTargets[0].targetPos, 12.5);
    EXPECT_EQ(repo.listTemplates(PairId::P300_AREA, "PCB").size(), 1u);

    // 2. Immutable approved recipe version history (v1 -> v2 -> v3 all retained in SQLite!)
    ScanRecipe v1, v2, v3;
    ScanRecipe draft = tmpl.recipe;
    draft.recipeId = "approved.pcb.roi_history";
    draft.tubeKv = 110.0;
    ASSERT_TRUE(acq.approveRecipe(draft, &v1).ok());
    draft.tubeKv = 120.0;
    ASSERT_TRUE(acq.approveRecipe(draft, &v2).ok());
    draft.tubeKv = 130.0;
    ASSERT_TRUE(acq.approveRecipe(draft, &v3).ok());

    const auto versions = repo.listApprovedVersions("approved.pcb.roi_history");
    ASSERT_EQ(versions.size(), 3u);
    EXPECT_EQ(versions[0].recipeVersion, 1u);
    EXPECT_DOUBLE_EQ(versions[0].tubeKv, 110.0);
    EXPECT_EQ(versions[1].recipeVersion, 2u);
    EXPECT_DOUBLE_EQ(versions[1].tubeKv, 120.0);
    EXPECT_EQ(versions[2].recipeVersion, 3u);
    EXPECT_DOUBLE_EQ(versions[2].tubeKv, 130.0);

    // Approved versions are immutable: attempting to overwrite v2 with altered parameters must fail
    ScanRecipe tamperedV2 = v2;
    tamperedV2.tubeKv = 125.0;
    std::string immutErr;
    EXPECT_FALSE(repo.recordApprovedVersion(tamperedV2, &immutErr));
    EXPECT_FALSE(immutErr.empty());
    // Replaying identical historical v2 MUST be idempotent and MUST NOT downgrade latest from v3!
    EXPECT_TRUE(repo.recordApprovedVersion(v2, &immutErr)) << immutErr;
    {
        std::map<std::string, ScanRecipe> latest;
        ASSERT_TRUE(repo.loadLatestApprovedRecipes(&latest, &immutErr)) << immutErr;
        ASSERT_TRUE(latest.count("approved.pcb.roi_history") == 1u);
        EXPECT_EQ(latest["approved.pcb.roi_history"].recipeVersion, 3u);
        EXPECT_DOUBLE_EQ(latest["approved.pcb.roi_history"].tubeKv, 130.0);
    }
    // Out-of-order historical backfill (insert v2 into a repo that already holds v5) must keep v5 latest
    {
        ScanRecipe v5 = v3;
        v5.recipeId = "approved.pcb.out_of_order";
        v5.recipeVersion = 5;
        v5.tubeKv = 140.0;
        ScanRecipe v2Backfill = v2;
        v2Backfill.recipeId = "approved.pcb.out_of_order";
        v2Backfill.recipeVersion = 2;
        v2Backfill.tubeKv = 115.0;
        ASSERT_TRUE(repo.recordApprovedVersion(v5, &immutErr)) << immutErr;
        ASSERT_TRUE(repo.recordApprovedVersion(v2Backfill, &immutErr)) << immutErr;
        // Verify latest stays v5 across reopening DB and restoring when approved_recipes.json is missing
        RecipeRepository reopened(env.rt->acquisition().defaultProjectRoot());
        std::map<std::string, ScanRecipe> latest;
        ASSERT_TRUE(reopened.loadLatestApprovedRecipes(&latest, &immutErr)) << immutErr;
        ASSERT_TRUE(latest.count("approved.pcb.out_of_order") == 1u);
        EXPECT_EQ(latest["approved.pcb.out_of_order"].recipeVersion, 5u);
        EXPECT_DOUBLE_EQ(latest["approved.pcb.out_of_order"].tubeKv, 140.0);

        // Also delete approved_recipes.json and recreate AcquisitionRuntime to verify JSON recovery keeps v3 & v5
        const auto rootCopy = env.rt->acquisition().defaultProjectRoot();
        std::error_code rmEc;
        std::filesystem::remove(rootCopy / L"approved_recipes.json", rmEc);
        RuntimeOptions recOpts;
        recOpts.useRealHardware = false;
        recOpts.projectRoot = rootCopy;
        recOpts.simulatedMotionStepMs = 1;
        recOpts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime recoveredRt(recOpts);
        EXPECT_TRUE(recoveredRt.acquisition().isApprovedRecipeExactMatch(v3));
        EXPECT_FALSE(recoveredRt.acquisition().isApprovedRecipeExactMatch(v2));
        EXPECT_TRUE(recoveredRt.acquisition().isApprovedRecipeExactMatch(v5));
        EXPECT_FALSE(recoveredRt.acquisition().isApprovedRecipeExactMatch(v2Backfill));
    }

    // 3. Multi-station scan queue persistence
    ScanQueueItem q1;
    q1.queueId = "q-station-1";
    q1.position = 1;
    q1.stationLabel = "Station A";
    q1.recipe = v3;
    q1.status = ScanQueueItemStatus::Pending;
    ASSERT_TRUE(repo.enqueueScanItem(q1, &err)) << err;
    ASSERT_TRUE(repo.updateScanQueueStatus("q-station-1", ScanQueueItemStatus::Completed, "run-demo-1", &err)) << err;
    const auto doneItems = repo.listScanQueue(ScanQueueItemStatus::Completed);
    ASSERT_EQ(doneItems.size(), 1u);
    EXPECT_EQ(doneItems[0].runId, "run-demo-1");
    EXPECT_EQ(doneItems[0].stationLabel, "Station A");
    ASSERT_TRUE(repo.removeScanQueueItem("q-station-1", &err)) << err;
    EXPECT_TRUE(repo.listScanQueue().empty());

    // 4. Executed run is indexed in ctstudio.db AND runs/<runId>/ remains self-contained
    ScanRecipe runRecipe;
    runRecipe.recipeId = "approved.pcb.dr_index";
    runRecipe.name = "Indexed PCB DR";
    runRecipe.pair = PairId::P300_AREA;
    runRecipe.kind = ScanKind::AreaDR;
    runRecipe.frameCount = 2;
    runRecipe.averageFrames = 1;
    ASSERT_TRUE(acq.startRun(runRecipe).ok());
    const auto sum = acq.waitForCurrentRun();
    ASSERT_EQ(sum.state, RunState::Completed);

    const auto indexed = idx.findRun(sum.runId);
    ASSERT_TRUE(indexed.has_value());
    EXPECT_EQ(indexed->state, RunState::Completed);
    EXPECT_EQ(indexed->recipeName, "Indexed PCB DR");
    EXPECT_EQ(indexed->counts.persistedSamples, 2u);

    RunIndexFilter filter;
    filter.pair = PairId::P300_AREA;
    filter.kind = ScanKind::AreaDR;
    filter.state = RunState::Completed;
    filter.searchText = "Indexed PCB";
    const auto matches = idx.queryRuns(filter);
    ASSERT_GE(matches.size(), 1u);
    EXPECT_EQ(matches[0].runId, sum.runId);

    // Self-contained run directory check
    EXPECT_TRUE(std::filesystem::exists(sum.runDirectory / L"manifest.json"));
    EXPECT_TRUE(std::filesystem::exists(sum.runDirectory / L"recipe.json"));
    EXPECT_TRUE(std::filesystem::exists(sum.runDirectory / L"geometry.json"));
    EXPECT_TRUE(std::filesystem::exists(sum.runDirectory / L"data" / L"chunk-000001.bin"));

    ASSERT_TRUE(repo.deleteTemplate(tmpl.templateId, &err)) << err;
    EXPECT_FALSE(repo.findTemplate(tmpl.templateId).has_value());
}

TEST(CtAcquisition, Pr3Review_PreScanPositioningAbortStopsMotionAndPreservesEmergencyFault) {
    // 1. Operator abort during slow pre-scan positioning cancels moveAbsolute via isCanceled
    //    and verifies all axes stopped before returning Idle/Aborted.
    {
        TestEnv env(5, 2);
        env.homeRequiredAxes();
        auto &acq = env.rt->acquisition();

        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaDR;
        r.name = "Slow Pre-Pos Abort";
        r.frameCount = 2;
        r.averageFrames = 1;
        r.prePositioning.enabled = true;
        r.prePositioning.axisTargets = {
            PreScanAxisTarget{AxisId::TX, 150.0, 1.0}, // Long slow move (~150s at 1 mm/s, within [-300,300])
        };
        ASSERT_TRUE(acq.validateRecipe(r).passed);
        ASSERT_TRUE(acq.startRun(r).ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ASSERT_TRUE(acq.requestStopOrAbort("Operator canceled pre-positioning").ok());
        const auto sum = acq.waitForCurrentRun(std::chrono::milliseconds(5000));
        EXPECT_EQ(sum.state, RunState::Aborted) << sum.terminationReason;
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);
        EXPECT_TRUE(env.rt->devices().motion()->snapshot().allAxesStopped());
    }

    // 2. Emergency stop during pre-scan positioning must NEVER be downgraded to Aborted:
    //    must record RunState::Failed and keep FaultLocked with axes confirmed stopped.
    {
        TestEnv env(5, 2);
        env.homeRequiredAxes();
        auto &acq = env.rt->acquisition();

        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaDR;
        r.name = "Slow Pre-Pos E-Stop";
        r.frameCount = 2;
        r.averageFrames = 1;
        r.prePositioning.enabled = true;
        r.prePositioning.axisTargets = {
            PreScanAxisTarget{AxisId::TX, 150.0, 1.0},
        };
        ASSERT_TRUE(acq.validateRecipe(r).passed);
        ASSERT_TRUE(acq.startRun(r).ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ASSERT_TRUE(env.rt->devices().emergencyStopAll("E-Stop during pre-positioning").ok());
        const auto sum = acq.waitForCurrentRun(std::chrono::milliseconds(5000));
        EXPECT_EQ(sum.state, RunState::Failed) << sum.terminationReason;
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
        EXPECT_TRUE(env.rt->devices().motion()->snapshot().allAxesStopped());
    }
}

TEST(CtAcquisition, Pr3Review_CorruptSqliteApprovedCatalogFailsClosedAndRootSwitchBackfillsIndex) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"projA";
    const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"projB";

    std::string runIdA;
    {
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projA;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        ScanRecipe dr;
        dr.pair = PairId::P300_AREA;
        dr.kind = ScanKind::AreaDR;
        dr.name = "Part_100%_Literal";
        dr.frameCount = 1;
        dr.averageFrames = 1;
        ASSERT_TRUE(rt.acquisition().startRun(dr, &runIdA).ok());
        ASSERT_EQ(rt.acquisition().waitForCurrentRun().state, RunState::Completed);

        ScanRecipe dr2 = dr;
        dr2.name = "PartX100XYZLiteral";
        ASSERT_TRUE(rt.acquisition().startRun(dr2).ok());
        ASSERT_EQ(rt.acquisition().waitForCurrentRun().state, RunState::Completed);

        // P3: LIKE wildcard characters (% and _) must be matched literally
        RunIndexFilter litFilter;
        litFilter.searchText = "100%_Literal";
        const auto litMatches = rt.acquisition().runIndexStore().queryRuns(litFilter);
        ASSERT_EQ(litMatches.size(), 1u);
        EXPECT_EQ(litMatches[0].runId, runIdA);
    }

    // P1-3: Switching defaultProjectRoot via setDefaultProjectRoot() must backfill existing runs
    {
        // Delete projA's ctstudio.db so backfill from runs/<runId>/ is genuinely verified
        std::error_code ec;
        std::filesystem::remove(projA / L"ctstudio.db", ec);
        std::filesystem::remove(projA / L"ctstudio.db-wal", ec);
        std::filesystem::remove(projA / L"ctstudio.db-shm", ec);

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projB;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        rt.acquisition().setDefaultProjectRoot(projA);
        const auto backfilled = rt.acquisition().runIndexStore().findRun(runIdA);
        ASSERT_TRUE(backfilled.has_value());
        EXPECT_EQ(backfilled->recipeName, "Part_100%_Literal");
    }

    // P2-1: Missing approved_recipes.json + corrupted SQLite row MUST Fail-Closed
    // (must NOT silently skip corrupt rows or regenerate default approved recipes!)
    {
        const auto dbPath = projA / L"ctstudio.db";
        const auto jsonPath = projA / L"approved_recipes.json";
        std::error_code ec;
        std::filesystem::remove(jsonPath, ec);

        {
            const QString connName = QStringLiteral("pr3_corrupt_test_conn");
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
                db.setDatabaseName(QString::fromStdWString(dbPath.wstring()));
                ASSERT_TRUE(db.open());
                QSqlQuery q(db);
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "UPDATE approved_recipes SET recipe_json = '{corrupt_json' WHERE is_latest = 1")));
                db.close();
            }
            QSqlDatabase::removeDatabase(connName);
        }

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projA;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        ScanRecipe dr;
        dr.pair = PairId::P300_AREA;
        dr.kind = ScanKind::AreaDR;
        const auto rep = rt.acquisition().validateRecipe(dr);
        EXPECT_FALSE(rep.passed);
        EXPECT_FALSE(rt.acquisition().startRun(dr).ok());
        EXPECT_FALSE(rt.acquisition().approveRecipe(dr).ok());
        EXPECT_FALSE(std::filesystem::exists(jsonPath));
    }
}

TEST(CtAcquisition, Pr3Review2_UnsupportedScanPatternsSchemaVersionGuardAndCorruptQueueStatus) {
    // 1. Unimplemented scan patterns (Helical/MultiSegment/MultiExposure/OffsetDetector,
    //    or CustomAngles outside AreaStepCT) can be saved as templates, MUST be rejected
    //    with CapabilityUnsupported BEFORE lease/motion/beam/disk writes; StandardCircular
    //    and AreaStepCT+CustomAngles still succeed cleanly.
    {
        TestEnv env;
        env.homeRequiredAxes();
        auto &acq = env.rt->acquisition();
        auto &repo = acq.recipeRepository();
        const auto runsDir = acq.defaultProjectRoot() / L"runs";

        const double initialTx = env.rt->devices().motion()->snapshot().axis(AxisId::TX)->position;

        for (const auto pat : {CtScanPattern::Helical, CtScanPattern::MultiSegment,
                               CtScanPattern::MultiExposure, CtScanPattern::OffsetDetector}) {
            ScanRecipe r;
            r.pair = PairId::P300_AREA;
            r.kind = ScanKind::AreaStepCT;
            r.scanPattern = pat;
            r.projectionCount = 2;
            r.framesPerProjection = 1;
            r.prePositioning.enabled = true;
            r.prePositioning.axisTargets = {PreScanAxisTarget{AxisId::TX, initialTx + 15.0, 20.0}};

            // Templates may still be stored in RecipeRepository
            RecipeTemplateRecord tmpl;
            tmpl.templateId = std::string("tmpl.") + toString(pat);
            tmpl.name = std::string("Template ") + toString(pat);
            tmpl.recipe = r;
            std::string err;
            ASSERT_TRUE(repo.saveTemplate(tmpl, &err)) << err;

            // Pre-flight & startRun MUST reject with CapabilityUnsupported before any side effects
            const auto rep = acq.validateRecipe(r);
            EXPECT_FALSE(rep.passed) << toString(pat);
            const auto startRes = acq.startRun(r);
            EXPECT_FALSE(startRes.ok()) << toString(pat);
            EXPECT_EQ(startRes.error.category, ErrorCategory::CapabilityUnsupported) << toString(pat);
            EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);
            EXPECT_DOUBLE_EQ(env.rt->devices().motion()->snapshot().axis(AxisId::TX)->position,
                             initialTx);
            EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        }

        // CustomAngles on AreaContinuousCT is unsupported
        {
            ScanRecipe badCustom;
            badCustom.pair = PairId::P300_AREA;
            badCustom.kind = ScanKind::AreaContinuousCT;
            badCustom.scanPattern = CtScanPattern::CustomAngles;
            badCustom.explicitAnglesDeg = {0.0, 90.0};
            const auto res = acq.startRun(badCustom);
            EXPECT_FALSE(res.ok());
            EXPECT_EQ(res.error.category, ErrorCategory::CapabilityUnsupported);
        }
        // No runs were created for rejected patterns
        EXPECT_FALSE(std::filesystem::exists(runsDir) && !std::filesystem::is_empty(runsDir));

        // StandardCircular & AreaStepCT+CustomAngles still run cleanly
        {
            ScanRecipe customStep;
            customStep.pair = PairId::P300_AREA;
            customStep.kind = ScanKind::AreaStepCT;
            customStep.scanPattern = CtScanPattern::CustomAngles;
            customStep.explicitAnglesDeg = {0.0, 45.0};
            customStep.framesPerProjection = 1;
            customStep.discardFrames = 0;
            ASSERT_TRUE(acq.validateRecipe(customStep).passed);
            ASSERT_TRUE(acq.startRun(customStep).ok());
            EXPECT_EQ(acq.waitForCurrentRun().state, RunState::Completed);
        }
    }

    // 2. Future schema_version ('2') must be rejected by BOTH RecipeRepository and RunIndexStore
    //    WITHOUT modifying schema_version, tables, or sentinel data!
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto futureRoot = std::filesystem::path(tmp.path().toStdWString()) / L"future_proj";
        std::filesystem::create_directories(futureRoot);
        const auto dbPath = futureRoot / L"ctstudio.db";

        {
            const QString connName = QStringLiteral("pr3_future_schema_setup");
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
                db.setDatabaseName(QString::fromStdWString(dbPath.wstring()));
                ASSERT_TRUE(db.open());
                QSqlQuery q(db);
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "CREATE TABLE schema_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)")));
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "INSERT INTO schema_meta(key, value) VALUES ('schema_version', '2')")));
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "CREATE TABLE future_sentinel (id INTEGER PRIMARY KEY, payload TEXT NOT NULL)")));
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "INSERT INTO future_sentinel(id, payload) VALUES (42, 'keep-me-intact')")));
                db.close();
            }
            QSqlDatabase::removeDatabase(connName);
        }

        RecipeRepository repo;
        std::string repoErr;
        EXPECT_FALSE(repo.open(futureRoot, &repoErr));
        EXPECT_FALSE(repo.isOpen());
        EXPECT_FALSE(repoErr.empty());

        RunIndexStore idx;
        std::string idxErr;
        EXPECT_FALSE(idx.open(futureRoot, &idxErr));
        EXPECT_FALSE(idx.isOpen());
        EXPECT_FALSE(idxErr.empty());

        // Verify schema_version is STILL '2', sentinel intact, and no v1 tables were created!
        {
            const QString connName = QStringLiteral("pr3_future_schema_verify");
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
                db.setDatabaseName(QString::fromStdWString(dbPath.wstring()));
                ASSERT_TRUE(db.open());
                QSqlQuery q(db);
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "SELECT value FROM schema_meta WHERE key = 'schema_version'")));
                ASSERT_TRUE(q.next());
                EXPECT_EQ(q.value(0).toString().toStdString(), "2");

                ASSERT_TRUE(q.exec(QStringLiteral("SELECT payload FROM future_sentinel WHERE id = 42")));
                ASSERT_TRUE(q.next());
                EXPECT_EQ(q.value(0).toString().toStdString(), "keep-me-intact");

                ASSERT_TRUE(q.exec(QStringLiteral(
                    "SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = 'approved_recipes'")));
                ASSERT_TRUE(q.next());
                EXPECT_EQ(q.value(0).toInt(), 0);
                db.close();
            }
            QSqlDatabase::removeDatabase(connName);
        }
    }

    // 3. Unknown scan_queue_items.status MUST NOT silently map to Pending; both unfiltered
    //    and Pending-filtered queries must exclude it and identify the offending queueId.
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto qRoot = std::filesystem::path(tmp.path().toStdWString()) / L"queue_proj";
        RecipeRepository repo;
        std::string err;
        ASSERT_TRUE(repo.open(qRoot, &err)) << err;

        ScanQueueItem validItem;
        validItem.queueId = "q-good-1";
        validItem.position = 1;
        validItem.recipe.pair = PairId::P300_AREA;
        validItem.recipe.kind = ScanKind::AreaDR;
        validItem.status = ScanQueueItemStatus::Pending;
        ASSERT_TRUE(repo.enqueueScanItem(validItem, &err)) << err;

        // Inject a row with unknown future status directly into SQLite
        {
            const QString connName = QStringLiteral("pr3_bad_queue_status");
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
                db.setDatabaseName(QString::fromStdWString(repo.databasePath().wstring()));
                ASSERT_TRUE(db.open());
                QSqlQuery q(db);
                const QString validJson = QString::fromUtf8(
                    QJsonDocument(recipeToJson(validItem.recipe)).toJson(QJsonDocument::Compact));
                q.prepare(QStringLiteral(
                    "INSERT INTO scan_queue_items "
                    "(queue_id, position, station_label, recipe_id, recipe_version, recipe_json, status, run_id, created_at_ms, updated_at_ms) "
                    "VALUES ('q-corrupt-future', 2, 'Station X', 'r', 0, ?, 'FutureUnknownState', '', 1, 1)"));
                q.addBindValue(validJson);
                ASSERT_TRUE(q.exec());
                db.close();
            }
            QSqlDatabase::removeDatabase(connName);
        }

        // Unfiltered query must fail-closed, NOT return q-corrupt-future as Pending, and report queueId
        bool okAll = true;
        std::string errAll;
        const auto allItems = repo.listScanQueue(std::nullopt, &okAll, &errAll);
        EXPECT_FALSE(okAll);
        EXPECT_TRUE(allItems.empty());
        EXPECT_NE(errAll.find("q-corrupt-future"), std::string::npos) << errAll;

        // Pending-filtered query must NOT include q-corrupt-future
        bool okPending = false;
        std::string errPending;
        const auto pendingItems = repo.listScanQueue(ScanQueueItemStatus::Pending, &okPending, &errPending);
        EXPECT_TRUE(okPending) << errPending;
        ASSERT_EQ(pendingItems.size(), 1u);
        EXPECT_EQ(pendingItems[0].queueId, "q-good-1");
    }
}

TEST(CtAcquisition, Pr3Review3_CatalogConflictsUnreadableDbMidRunRootSwitchAndBackfillMetadata) {
    // 1. JSON vs SQLite conflict (same-version parameter conflict AND stale JSON v2 vs DB v3)
    //    MUST Fail-Closed, preserve both files untouched, block validateRecipe/approveRecipe/startRun
    //    without acquiring any lease!
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto root = std::filesystem::path(tmp.path().toStdWString()) / L"conflict_proj";

        ScanRecipe v2Stored, v3Stored;
        {
            RuntimeOptions opts;
            opts.useRealHardware = false;
            opts.projectRoot = root;
            opts.simulatedMotionStepMs = 1;
            opts.simulatedSourceSettleMs = 2;
            AcquisitionRuntime rt(opts);
            rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

            ScanRecipe draft;
            draft.recipeId = "approved.conflict.dr";
            draft.name = "Conflict DR";
            draft.pair = PairId::P300_AREA;
            draft.kind = ScanKind::AreaDR;
            draft.tubeKv = 110.0;
            ASSERT_TRUE(rt.acquisition().approveRecipe(draft).ok()); // v1
            draft.tubeKv = 115.0;
            ASSERT_TRUE(rt.acquisition().approveRecipe(draft, &v2Stored).ok()); // v2
            draft.tubeKv = 120.0;
            ASSERT_TRUE(rt.acquisition().approveRecipe(draft, &v3Stored).ok()); // v3
        }

        // Case 1a: Same version (v3), conflicting parameter (130 kV in JSON vs 120 kV in SQLite)
        {
            const auto jsonPath = root / L"approved_recipes.json";
            QFile rf(QString::fromStdWString(jsonPath.wstring()));
            ASSERT_TRUE(rf.open(QIODevice::ReadOnly));
            QJsonObject rootObj = QJsonDocument::fromJson(rf.readAll()).object();
            rf.close();

            QJsonArray arr = rootObj.value(QStringLiteral("recipes")).toArray();
            for (int i = 0; i < arr.size(); ++i) {
                QJsonObject o = arr[i].toObject();
                if (o.value(QStringLiteral("recipeId")).toString() == QStringLiteral("approved.conflict.dr")) {
                    o.insert(QStringLiteral("tubeKv"), 130.0);
                    arr[i] = o;
                }
            }
            rootObj.insert(QStringLiteral("recipes"), arr);
            const QByteArray conflictJsonBytes = QJsonDocument(rootObj).toJson(QJsonDocument::Indented);
            QFile wf(QString::fromStdWString(jsonPath.wstring()));
            ASSERT_TRUE(wf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            ASSERT_EQ(wf.write(conflictJsonBytes), conflictJsonBytes.size());
            wf.close();

            RuntimeOptions opts;
            opts.useRealHardware = false;
            opts.projectRoot = root;
            opts.simulatedMotionStepMs = 1;
            opts.simulatedSourceSettleMs = 2;
            AcquisitionRuntime rt(opts);
            rt.devices().setActiveUser("operator", UserRole::Operator, false);

            ScanRecipe tampered = v3Stored;
            tampered.tubeKv = 130.0;
            EXPECT_FALSE(rt.acquisition().isApprovedRecipeExactMatch(tampered));
            EXPECT_FALSE(rt.acquisition().isApprovedRecipeExactMatch(v3Stored));
            EXPECT_FALSE(rt.acquisition().validateRecipe(tampered).passed);
            EXPECT_FALSE(rt.acquisition().startRun(tampered).ok());
            EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

            rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
            EXPECT_FALSE(rt.acquisition().approveRecipe(tampered).ok());

            // Both JSON and SQLite originals remain preserved untouched
            QFile checkF(QString::fromStdWString(jsonPath.wstring()));
            ASSERT_TRUE(checkF.open(QIODevice::ReadOnly));
            EXPECT_EQ(checkF.readAll(), conflictJsonBytes);
            std::map<std::string, ScanRecipe> dbLatest;
            std::string err;
            ASSERT_TRUE(rt.acquisition().recipeRepository().loadLatestApprovedRecipes(&dbLatest, &err)) << err;
            EXPECT_DOUBLE_EQ(dbLatest["approved.conflict.dr"].tubeKv, 120.0);
        }

        // Case 1b: Stale JSON version (v2 in JSON vs v3 in SQLite)
        {
            const auto jsonPath = root / L"approved_recipes.json";
            QFile rf(QString::fromStdWString(jsonPath.wstring()));
            ASSERT_TRUE(rf.open(QIODevice::ReadOnly));
            QJsonObject rootObj = QJsonDocument::fromJson(rf.readAll()).object();
            rf.close();

            QJsonArray arr = rootObj.value(QStringLiteral("recipes")).toArray();
            for (int i = 0; i < arr.size(); ++i) {
                QJsonObject o = arr[i].toObject();
                if (o.value(QStringLiteral("recipeId")).toString() == QStringLiteral("approved.conflict.dr")) {
                    arr[i] = recipeToJson(v2Stored);
                }
            }
            rootObj.insert(QStringLiteral("recipes"), arr);
            QFile wf(QString::fromStdWString(jsonPath.wstring()));
            ASSERT_TRUE(wf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            wf.write(QJsonDocument(rootObj).toJson(QJsonDocument::Indented));
            wf.close();

            RuntimeOptions opts;
            opts.useRealHardware = false;
            opts.projectRoot = root;
            opts.simulatedMotionStepMs = 1;
            opts.simulatedSourceSettleMs = 2;
            AcquisitionRuntime rt(opts);
            rt.devices().setActiveUser("operator", UserRole::Operator, false);

            EXPECT_FALSE(rt.acquisition().isApprovedRecipeExactMatch(v2Stored));
            EXPECT_FALSE(rt.acquisition().validateRecipe(v2Stored).passed);
            EXPECT_FALSE(rt.acquisition().startRun(v2Stored).ok());
            EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
        }
    }

    // 2. Existing unreadable DB (future schema_version=2 AND corrupted DB bytes) + missing JSON:
    //    full AcquisitionRuntime MUST Fail-Closed, MUST NOT generate approved_recipes.json,
    //    MUST reject approveRecipe/startRun, and MUST leave existing DB untouched!
    for (const bool corruptBytes : {false, true}) {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto root = std::filesystem::path(tmp.path().toStdWString()) /
                          (corruptBytes ? L"corrupt_db_proj" : L"future_db_proj");
        std::filesystem::create_directories(root);
        const auto dbPath = root / L"ctstudio.db";
        const auto jsonPath = root / L"approved_recipes.json";

        if (corruptBytes) {
            QFile f(QString::fromStdWString(dbPath.wstring()));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("NOT A VALID SQLITE DATABASE FILE -- SENTINEL");
            f.close();
        } else {
            const QString connName = QStringLiteral("pr3_r3_future_rt_setup");
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
                db.setDatabaseName(QString::fromStdWString(dbPath.wstring()));
                ASSERT_TRUE(db.open());
                QSqlQuery q(db);
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "CREATE TABLE schema_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)")));
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "INSERT INTO schema_meta(key, value) VALUES ('schema_version', '2')")));
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "CREATE TABLE sentinel (k TEXT PRIMARY KEY, v TEXT NOT NULL)")));
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "INSERT INTO sentinel(k, v) VALUES ('keep', 'original')")));
                db.close();
            }
            QSqlDatabase::removeDatabase(connName);
        }

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = root;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        ScanRecipe dr;
        dr.pair = PairId::P300_AREA;
        dr.kind = ScanKind::AreaDR;
        EXPECT_FALSE(std::filesystem::exists(jsonPath));
        EXPECT_FALSE(rt.acquisition().validateRecipe(dr).passed);
        EXPECT_FALSE(rt.acquisition().startRun(dr).ok());
        EXPECT_FALSE(rt.acquisition().approveRecipe(dr).ok());

        if (corruptBytes) {
            QFile f(QString::fromStdWString(dbPath.wstring()));
            ASSERT_TRUE(f.open(QIODevice::ReadOnly));
            EXPECT_EQ(f.readAll(), QByteArray("NOT A VALID SQLITE DATABASE FILE -- SENTINEL"));
        } else {
            const QString connName = QStringLiteral("pr3_r3_future_rt_verify");
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
                db.setDatabaseName(QString::fromStdWString(dbPath.wstring()));
                ASSERT_TRUE(db.open());
                QSqlQuery q(db);
                ASSERT_TRUE(q.exec(QStringLiteral(
                    "SELECT value FROM schema_meta WHERE key = 'schema_version'")));
                ASSERT_TRUE(q.next());
                EXPECT_EQ(q.value(0).toString().toStdString(), "2");
                ASSERT_TRUE(q.exec(QStringLiteral("SELECT v FROM sentinel WHERE k = 'keep'")));
                ASSERT_TRUE(q.next());
                EXPECT_EQ(q.value(0).toString().toStdString(), "original");
                db.close();
            }
            QSqlDatabase::removeDatabase(connName);
        }
    }

    // 3. Mid-run project switch (barrier during A's scan -> switch to B -> finish A):
    //    A must ONLY be indexed in projA/ctstudio.db, NOT in projB/ctstudio.db or B's runHistory(),
    //    and ownership must remain exact across restarts on A and B.
    for (const bool abortMidRun : {false, true}) {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"projA";
        const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"projB";

        std::string runIdA;
        {
            RuntimeOptions opts;
            opts.useRealHardware = false;
            opts.projectRoot = projA;
            opts.simulatedMotionStepMs = 1;
            opts.simulatedSourceSettleMs = 2;
            AcquisitionRuntime rt(opts);
            rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

            std::promise<void> reachedBeamHook;
            std::promise<void> releaseBeamHook;
            auto releaseFut = releaseBeamHook.get_future().share();
            rt.acquisition().setBeforeBeamOnSubmitHookForTest([&]() {
                reachedBeamHook.set_value();
                releaseFut.wait();
            });

            ScanRecipe dr;
            dr.recipeId = "approved.projA.dr";
            dr.name = "ProjA Isolated DR";
            dr.pair = PairId::P300_AREA;
            dr.kind = ScanKind::AreaDR;
            dr.frameCount = 1;
            dr.averageFrames = 1;
            ASSERT_TRUE(rt.acquisition().startRun(dr, &runIdA).ok());
            ASSERT_EQ(reachedBeamHook.get_future().wait_for(std::chrono::seconds(5)),
                      std::future_status::ready);

            // Switch default project root to projB while projA's run is actively in-flight!
            rt.acquisition().setDefaultProjectRoot(projB);
            if (abortMidRun) {
                (void)rt.acquisition().requestStopOrAbort("Mid-run switch abort");
            }
            releaseBeamHook.set_value();
            const auto sum = rt.acquisition().waitForCurrentRun(std::chrono::seconds(5));
            EXPECT_EQ(sum.runId, runIdA);
            EXPECT_EQ(sum.state, abortMidRun ? RunState::Aborted : RunState::Completed);

            // B's in-memory runHistory() and B's ctstudio.db MUST NOT contain projA's run!
            for (const auto &h : rt.acquisition().runHistory()) {
                EXPECT_NE(h.runId, runIdA);
            }
            EXPECT_FALSE(rt.acquisition().runIndexStore().findRun(runIdA).has_value());
            // projA's ctstudio.db MUST contain projA's run!
            RunIndexStore idxA(projA);
            const auto recA = idxA.findRun(runIdA);
            ASSERT_TRUE(recA.has_value());
            EXPECT_EQ(recA->state, abortMidRun ? RunState::Aborted : RunState::Completed);
        }

        // Verify ownership after restart on A and B independently
        {
            RuntimeOptions optsA;
            optsA.useRealHardware = false;
            optsA.projectRoot = projA;
            AcquisitionRuntime rtA(optsA);
            EXPECT_TRUE(rtA.acquisition().runIndexStore().findRun(runIdA).has_value());

            RuntimeOptions optsB;
            optsB.useRealHardware = false;
            optsB.projectRoot = projB;
            AcquisitionRuntime rtB(optsB);
            EXPECT_FALSE(rtB.acquisition().runIndexStore().findRun(runIdA).has_value());
            EXPECT_TRUE(rtB.acquisition().runHistory().empty());
        }
    }

    // 4. Approved recipe (non-zero recipeVersion) metadata MUST survive:
    //    (a) restart keeping ctstudio.db, (b) switching project root, and (c) deleting DB & rebuilding!
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"meta_projA";
        const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"meta_projB";

        ScanRecipe approvedV2;
        std::string runId;
        {
            RuntimeOptions opts;
            opts.useRealHardware = false;
            opts.projectRoot = projA;
            opts.simulatedMotionStepMs = 1;
            opts.simulatedSourceSettleMs = 2;
            AcquisitionRuntime rt(opts);
            rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

            ScanRecipe draft;
            draft.recipeId = "approved.meta.dr";
            draft.name = "Metadata Preserved DR";
            draft.pair = PairId::P300_AREA;
            draft.kind = ScanKind::AreaDR;
            draft.frameCount = 1;
            draft.averageFrames = 1;
            ASSERT_TRUE(rt.acquisition().approveRecipe(draft).ok()); // v1
            draft.tubeKv = 125.0;
            ASSERT_TRUE(rt.acquisition().approveRecipe(draft, &approvedV2).ok()); // v2
            ASSERT_EQ(approvedV2.recipeVersion, 2u);

            ASSERT_TRUE(rt.acquisition().startRun(approvedV2, &runId).ok());
            ASSERT_EQ(rt.acquisition().waitForCurrentRun().state, RunState::Completed);
        }

        // (a) Restart keeping ctstudio.db
        {
            RuntimeOptions opts;
            opts.useRealHardware = false;
            opts.projectRoot = projA;
            AcquisitionRuntime rt(opts);
            const auto rec = rt.acquisition().runIndexStore().findRun(runId);
            ASSERT_TRUE(rec.has_value());
            EXPECT_EQ(rec->recipeId, "approved.meta.dr");
            EXPECT_EQ(rec->recipeVersion, 2u);

            // (b) Switch to projB and back to projA
            rt.acquisition().setDefaultProjectRoot(projB);
            rt.acquisition().setDefaultProjectRoot(projA);
            const auto recAfterSwitch = rt.acquisition().runIndexStore().findRun(runId);
            ASSERT_TRUE(recAfterSwitch.has_value());
            EXPECT_EQ(recAfterSwitch->recipeId, "approved.meta.dr");
            EXPECT_EQ(recAfterSwitch->recipeVersion, 2u);
        }

        // (c) Delete ctstudio.db and rebuild from self-contained runs/<runId>/recipe.json
        {
            std::error_code ec;
            std::filesystem::remove(projA / L"ctstudio.db", ec);
            std::filesystem::remove(projA / L"ctstudio.db-wal", ec);
            std::filesystem::remove(projA / L"ctstudio.db-shm", ec);

            RuntimeOptions opts;
            opts.useRealHardware = false;
            opts.projectRoot = projA;
            AcquisitionRuntime rt(opts);
            const auto rebuilt = rt.acquisition().runIndexStore().findRun(runId);
            ASSERT_TRUE(rebuilt.has_value());
            EXPECT_EQ(rebuilt->recipeId, "approved.meta.dr");
            EXPECT_EQ(rebuilt->recipeVersion, 2u);
        }
    }
}

TEST(CtAcquisition, Pr3Review4_AdmissionSwitchIndexToctouWaitAfterFinishAndActiveManifestProtection) {
    // 1. P1: Switching project root A -> B AFTER validateRecipe() and BEFORE acquireLease()
    //    must reject startRun cleanly (never use A's approval to authorize B or write to B!).
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"adm_projA";
        const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"adm_projB";

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projA;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        ScanRecipe onlyInA;
        onlyInA.recipeId = "approved.only_in_A";
        onlyInA.name = "Only In A";
        onlyInA.pair = PairId::P300_AREA;
        onlyInA.kind = ScanKind::AreaDR;
        onlyInA.frameCount = 1;
        onlyInA.averageFrames = 1;
        ScanRecipe approvedA;
        ASSERT_TRUE(rt.acquisition().approveRecipe(onlyInA, &approvedA).ok());

        // Switch to Operator who relies strictly on A's approval
        rt.devices().setActiveUser("operator", UserRole::Operator, false);

        std::promise<void> reachedPreLease;
        std::promise<void> releasePreLease;
        auto releaseFut = releasePreLease.get_future().share();
        rt.acquisition().setBeforeLeaseAcquireHookForTest([&]() {
            reachedPreLease.set_value();
            releaseFut.wait();
        });

        std::future<CommandResult> startFut = std::async(std::launch::async, [&]() {
            return rt.acquisition().startRun(approvedA);
        });
        ASSERT_EQ(reachedPreLease.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);

        // Switch to projB (which does NOT approve approved.only_in_A) before lease acquisition!
        rt.acquisition().setDefaultProjectRoot(projB);
        releasePreLease.set_value();

        const auto startRes = startFut.get();
        EXPECT_FALSE(startRes.ok());
        EXPECT_EQ(startRes.error.category, ErrorCategory::Busy);
        EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
        EXPECT_TRUE(rt.acquisition().runIndexStore().queryRuns().empty());
        EXPECT_TRUE(rt.acquisition().runHistory().empty());
        EXPECT_FALSE(std::filesystem::exists(projB / L"runs") &&
                     !std::filesystem::is_empty(projB / L"runs"));
    }

    // 2. P1: Switching A -> B right BEFORE SQLite run_index write (TOCTOU window) must still
    //    write BOTH completed and aborted records strictly into projA/ctstudio.db, never projB!
    for (const bool abortRun : {false, true}) {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"toctou_projA";
        const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"toctou_projB";

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projA;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        std::promise<void> reachedIndexHook;
        std::promise<void> releaseIndexHook;
        auto releaseFut = releaseIndexHook.get_future().share();
        rt.acquisition().setBeforeRunIndexWriteHookForTest([&]() {
            reachedIndexHook.set_value();
            releaseFut.wait();
        });

        ScanRecipe dr;
        dr.name = abortRun ? "TOCTOU Abort" : "TOCTOU Complete";
        dr.pair = PairId::P300_AREA;
        dr.kind = ScanKind::AreaDR;
        dr.frameCount = abortRun ? 20 : 1;
        dr.averageFrames = 1;
        std::string runIdA;
        ASSERT_TRUE(rt.acquisition().startRun(dr, &runIdA).ok());
        if (abortRun) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            (void)rt.acquisition().requestStopOrAbort("TOCTOU abort");
        }
        ASSERT_EQ(reachedIndexHook.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);

        // Retarget shared runIndex to projB right before SQL write!
        rt.acquisition().setDefaultProjectRoot(projB);
        releaseIndexHook.set_value();

        const auto sum = rt.acquisition().waitForRun(runIdA, std::chrono::seconds(5));
        EXPECT_EQ(sum.runId, runIdA);
        EXPECT_EQ(sum.state, abortRun ? RunState::Aborted : RunState::Completed);

        RunIndexStore idxA(projA);
        RunIndexStore idxB(projB);
        const auto recA = idxA.findRun(runIdA);
        ASSERT_TRUE(recA.has_value());
        EXPECT_EQ(recA->state, abortRun ? RunState::Aborted : RunState::Completed);
        EXPECT_FALSE(idxB.findRun(runIdA).has_value());
    }

    // 3. P2: Calling waitForCurrentRun() and waitForRun(runIdA) AFTER A already finished while
    //    switched to B must return A (both when B is empty AND when B already has prior history!).
    for (const bool bHasPriorHistory : {false, true}) {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"wait_projA";
        const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"wait_projB";

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projB;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        if (bHasPriorHistory) {
            ScanRecipe drB;
            drB.name = "Existing B Run";
            drB.pair = PairId::P300_AREA;
            drB.kind = ScanKind::AreaDR;
            drB.frameCount = 1;
            drB.averageFrames = 1;
            ASSERT_TRUE(rt.acquisition().startRun(drB).ok());
            ASSERT_EQ(rt.acquisition().waitForCurrentRun().state, RunState::Completed);
        }

        rt.acquisition().setDefaultProjectRoot(projA);

        std::promise<void> reachedBeam;
        std::promise<void> releaseBeam;
        auto releaseFut = releaseBeam.get_future().share();
        rt.acquisition().setBeforeBeamOnSubmitHookForTest([&]() {
            reachedBeam.set_value();
            releaseFut.wait();
        });

        ScanRecipe drA;
        drA.name = "Finished A Before Wait";
        drA.pair = PairId::P300_AREA;
        drA.kind = ScanKind::AreaDR;
        drA.frameCount = 1;
        drA.averageFrames = 1;
        std::string runIdA;
        ASSERT_TRUE(rt.acquisition().startRun(drA, &runIdA).ok());
        ASSERT_EQ(reachedBeam.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);

        // Switch to B, release A, and explicitly wait until currentRun is cleared BEFORE calling waitForCurrentRun()
        rt.acquisition().setDefaultProjectRoot(projB);
        releaseBeam.set_value();
        for (int i = 0; i < 200 && rt.acquisition().isRunningOrPaused(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ASSERT_FALSE(rt.acquisition().isRunningOrPaused());

        const auto waitedCur = rt.acquisition().waitForCurrentRun(std::chrono::seconds(2));
        EXPECT_EQ(waitedCur.runId, runIdA);
        EXPECT_EQ(waitedCur.state, RunState::Completed);

        const auto waitedById = rt.acquisition().waitForRun(runIdA, std::chrono::seconds(2));
        EXPECT_EQ(waitedById.runId, runIdA);
        EXPECT_EQ(waitedById.state, RunState::Completed);
    }

    // 4. P2: Same-root setDefaultProjectRoot(A) AND A -> B -> A while A's manifest is actively
    //    being written MUST NOT rewrite active A's manifest to Interrupted or duplicate history/index!
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"aba_projA";
        const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"aba_projB";

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projA;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        std::promise<void> reachedBeam;
        std::promise<void> releaseBeam;
        auto releaseFut = releaseBeam.get_future().share();
        rt.acquisition().setBeforeBeamOnSubmitHookForTest([&]() {
            reachedBeam.set_value();
            releaseFut.wait();
        });

        ScanRecipe drA;
        drA.name = "Active Manifest Protected DR";
        drA.pair = PairId::P300_AREA;
        drA.kind = ScanKind::AreaDR;
        drA.frameCount = 1;
        drA.averageFrames = 1;
        std::string runIdA;
        ASSERT_TRUE(rt.acquisition().startRun(drA, &runIdA).ok());
        ASSERT_EQ(reachedBeam.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);

        // manifest.json is already created and non-terminal at beforeBeamOnSubmitHook!
        const auto manifestPath = projA / L"runs" / runIdA / L"manifest.json";
        ASSERT_TRUE(std::filesystem::exists(manifestPath));

        // Repeat A, then A -> B -> A while A is still active
        rt.acquisition().setDefaultProjectRoot(projA);
        rt.acquisition().setDefaultProjectRoot(projB);
        rt.acquisition().setDefaultProjectRoot(projA);

        // Active manifest must NOT have been rewritten to Interrupted!
        const auto midManifest = readJsonFile(manifestPath);
        EXPECT_NE(midManifest.value(QStringLiteral("state")).toString(),
                  QStringLiteral("Interrupted"));

        releaseBeam.set_value();
        const auto sum = rt.acquisition().waitForRun(runIdA, std::chrono::seconds(5));
        EXPECT_EQ(sum.state, RunState::Completed);

        // Exactly ONE Completed entry in both runHistory() and projA/ctstudio.db!
        int histMatches = 0;
        for (const auto &h : rt.acquisition().runHistory()) {
            if (h.runId == runIdA) {
                ++histMatches;
                EXPECT_EQ(h.state, RunState::Completed);
            }
        }
        EXPECT_EQ(histMatches, 1);

        const auto idxRows = rt.acquisition().runIndexStore().queryRuns();
        int idxMatches = 0;
        for (const auto &r : idxRows) {
            if (r.runId == runIdA) {
                ++idxMatches;
                EXPECT_EQ(r.state, RunState::Completed);
            }
        }
        EXPECT_EQ(idxMatches, 1);
    }
}

TEST(CtAcquisition, Pr3Review5_EmptyRootCloseAeosPendingRootAndRecoveryOverlapMerge) {
    // 1. P1: Switching from project A -> empty root {} MUST close recipeRepo & runIndex
    //    so approving a new recipe ID in empty-root mode NEVER writes back to A's JSON or SQLite!
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"empty_projA";

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projA;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        ScanRecipe drA;
        drA.name = "ProjA Baseline";
        drA.pair = PairId::P300_AREA;
        drA.kind = ScanKind::AreaDR;
        drA.frameCount = 1;
        drA.averageFrames = 1;
        ASSERT_TRUE(rt.acquisition().startRun(drA).ok());
        ASSERT_EQ(rt.acquisition().waitForCurrentRun().state, RunState::Completed);
        ASSERT_TRUE(rt.acquisition().recipeRepository().isOpen());
        ASSERT_TRUE(rt.acquisition().runIndexStore().isOpen());

        const auto jsonPathA = projA / L"approved_recipes.json";
        QFile origJsonF(QString::fromStdWString(jsonPathA.wstring()));
        ASSERT_TRUE(origJsonF.open(QIODevice::ReadOnly));
        const QByteArray origJsonBytes = origJsonF.readAll();
        origJsonF.close();

        // Clear project root
        rt.acquisition().setDefaultProjectRoot({});
        EXPECT_FALSE(rt.acquisition().recipeRepository().isOpen());
        EXPECT_TRUE(rt.acquisition().recipeRepository().databasePath().empty());
        EXPECT_FALSE(rt.acquisition().runIndexStore().isOpen());
        EXPECT_TRUE(rt.acquisition().runIndexStore().databasePath().empty());
        EXPECT_TRUE(rt.acquisition().runIndexStore().queryRuns().empty());

        // Approve a new recipe ID while root is empty
        ScanRecipe emptyModeRecipe = drA;
        emptyModeRecipe.recipeId = "approved.empty_root_only";
        emptyModeRecipe.name = "Empty Root Only";
        ASSERT_TRUE(rt.acquisition().approveRecipe(emptyModeRecipe).ok());

        // Verify A's JSON and SQLite were completely untouched!
        QFile afterJsonF(QString::fromStdWString(jsonPathA.wstring()));
        ASSERT_TRUE(afterJsonF.open(QIODevice::ReadOnly));
        EXPECT_EQ(afterJsonF.readAll(), origJsonBytes);
        afterJsonF.close();

        RecipeRepository checkA(projA);
        std::map<std::string, ScanRecipe> latestA;
        std::string err;
        ASSERT_TRUE(checkA.loadLatestApprovedRecipes(&latestA, &err)) << err;
        EXPECT_EQ(latestA.count("approved.empty_root_only"), 0u);

        // Switching back to A loads cleanly without any JSON/SQLite conflict!
        rt.acquisition().setDefaultProjectRoot(projA);
        EXPECT_TRUE(rt.acquisition().recipeRepository().isOpen());
        EXPECT_TRUE(rt.acquisition().runIndexStore().isOpen());
        EXPECT_TRUE(rt.acquisition().validateRecipe(drA).passed);
        EXPECT_FALSE(rt.acquisition().isApprovedRecipeExactMatch(emptyModeRecipe));
    }

    // 2. P1: Switching defaultProjectRoot A -> B while AEOS is active in A preserves A for the
    //    active AEOS session, and applies pending root B for the next AEOS session cleanly!
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"aeos_projA";
        const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"aeos_projB";

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projA;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
        for (const auto ax : kAllAxes) {
            ASSERT_TRUE(rt.devices().homeAxis(ax).ok());
        }

        const auto profiles = rt.catalog().autoExposureProfiles(PairId::P300_AREA);
        ASSERT_FALSE(profiles.empty());
        aeos::Request req;
        req.profileId = profiles.front().id;
        req.mode = aeos::Mode::SemiAutomatic;
        req.search = aeos::Search::Quick;
        req.initialVoltageKv = 110.0;

        // Session 1 starts in A (prepare acquires AEOS lease & creates store in projA)
        ASSERT_TRUE(rt.acquisition().autoExposure().prepare(req, false).ok());
        for (int i = 0; i < 300; ++i) {
            const auto st = rt.acquisition().autoExposure().snapshot().state;
            if (st == aeos::State::NeedsRegions || st == aeos::State::Ready ||
                st == aeos::State::Fault || st == aeos::State::Unavailable) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        const auto snap1Mid = rt.acquisition().autoExposure().snapshot();
        ASSERT_TRUE(snap1Mid.state == aeos::State::NeedsRegions ||
                    snap1Mid.state == aeos::State::Ready)
            << snap1Mid.message.toStdString();

        // Switch project root to B while Session 1 still holds lease in A!
        rt.acquisition().setDefaultProjectRoot(projB);

        // Cancel/finish Session 1 -> its reportDirectory & evidenceRuns stay under projA!
        rt.acquisition().autoExposure().cancel(QStringLiteral("Finish session 1 in A"));
        ASSERT_TRUE(rt.acquisition().autoExposure().waitUntilStopped(std::chrono::seconds(5)));
        const auto snap1End = rt.acquisition().autoExposure().snapshot();
        const QString rootAStr = QDir::fromNativeSeparators(QString::fromStdWString(projA.wstring()));
        const QString rootBStr = QDir::fromNativeSeparators(QString::fromStdWString(projB.wstring()));
        ASSERT_FALSE(snap1End.result.evidenceRuns.empty());
        for (const auto &ev : snap1End.result.evidenceRuns) {
            EXPECT_TRUE(QDir::fromNativeSeparators(ev).startsWith(rootAStr, Qt::CaseInsensitive))
                << ev.toStdString();
        }
        EXPECT_TRUE(QDir::fromNativeSeparators(snap1End.result.reportDirectory)
                        .startsWith(rootAStr, Qt::CaseInsensitive))
            << snap1End.result.reportDirectory.toStdString();

        // Re-setting B (same directory) or immediately starting Session 2 MUST use projB!
        rt.acquisition().setDefaultProjectRoot(projB);
        ASSERT_TRUE(rt.acquisition().autoExposure().prepare(req, false).ok());
        for (int i = 0; i < 300; ++i) {
            const auto st = rt.acquisition().autoExposure().snapshot().state;
            if (st == aeos::State::NeedsRegions || st == aeos::State::Ready ||
                st == aeos::State::Fault || st == aeos::State::Unavailable) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        const auto snap2Mid = rt.acquisition().autoExposure().snapshot();
        ASSERT_TRUE(snap2Mid.state == aeos::State::NeedsRegions ||
                    snap2Mid.state == aeos::State::Ready)
            << snap2Mid.message.toStdString();
        rt.acquisition().autoExposure().cancel(QStringLiteral("Finish session 2 in B"));
        ASSERT_TRUE(rt.acquisition().autoExposure().waitUntilStopped(std::chrono::seconds(5)));
        const auto snap2End = rt.acquisition().autoExposure().snapshot();
        ASSERT_FALSE(snap2End.result.evidenceRuns.empty());
        for (const auto &ev : snap2End.result.evidenceRuns) {
            EXPECT_TRUE(QDir::fromNativeSeparators(ev).startsWith(rootBStr, Qt::CaseInsensitive))
                << ev.toStdString();
        }
        EXPECT_TRUE(QDir::fromNativeSeparators(snap2End.result.reportDirectory)
                        .startsWith(rootBStr, Qt::CaseInsensitive))
            << snap2End.result.reportDirectory.toStdString();
    }

    // 3. P2: A -> B -> A where run A finishes DURING inspectAndRecoverProject(projA, activeRunId)
    //    before setDefaultProjectRoot(projA) commits: A's runHistory() and A's SQLite index
    //    must each contain EXACTLY ONE Completed record for runIdA, and B has ZERO!
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"ovl_projA";
        const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"ovl_projB";

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projA;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        std::promise<void> reachedBeam;
        std::promise<void> releaseBeam;
        auto releaseBeamFut = releaseBeam.get_future().share();
        rt.acquisition().setBeforeBeamOnSubmitHookForTest([&]() {
            reachedBeam.set_value();
            releaseBeamFut.wait();
        });

        ScanRecipe drA;
        drA.name = "Overlap Merge DR";
        drA.pair = PairId::P300_AREA;
        drA.kind = ScanKind::AreaDR;
        drA.frameCount = 1;
        drA.averageFrames = 1;
        std::string runIdA;
        ASSERT_TRUE(rt.acquisition().startRun(drA, &runIdA).ok());
        ASSERT_EQ(reachedBeam.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);

        // Switch to B while A is paused
        rt.acquisition().setDefaultProjectRoot(projB);

        // Pause setDefaultProjectRoot(projA) right AFTER recovery scan & BEFORE commit
        std::promise<void> reachedSwitchCommit;
        std::promise<void> releaseSwitchCommit;
        auto releaseSwitchFut = releaseSwitchCommit.get_future().share();
        rt.acquisition().setBeforeRootSwitchCommitHookForTest([&]() {
            reachedSwitchCommit.set_value();
            releaseSwitchFut.wait();
        });

        std::future<void> switchBackFut = std::async(std::launch::async, [&]() {
            rt.acquisition().setDefaultProjectRoot(projA);
        });
        ASSERT_EQ(reachedSwitchCommit.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);

        // While setDefaultProjectRoot(projA) is paused post-recovery, let A finish & commit SQLite!
        releaseBeam.set_value();
        const auto finishedA = rt.acquisition().waitForRun(runIdA, std::chrono::seconds(5));
        ASSERT_EQ(finishedA.state, RunState::Completed);

        // Now let setDefaultProjectRoot(projA) commit!
        releaseSwitchCommit.set_value();
        switchBackFut.get();

        // A's runHistory() MUST include runIdA exactly once (Completed)
        int histCount = 0;
        for (const auto &h : rt.acquisition().runHistory()) {
            if (h.runId == runIdA) {
                ++histCount;
                EXPECT_EQ(h.state, RunState::Completed);
            }
        }
        EXPECT_EQ(histCount, 1);

        // A's SQLite index MUST have runIdA exactly once (Completed), and B has ZERO
        RunIndexStore idxA(projA);
        const auto recA = idxA.findRun(runIdA);
        ASSERT_TRUE(recA.has_value());
        EXPECT_EQ(recA->state, RunState::Completed);

        RunIndexStore idxB(projB);
        EXPECT_FALSE(idxB.findRun(runIdA).has_value());
    }
}

TEST(CtAcquisition, Pr3Review6_EStopResetOverlapSavedRunArchiveAndOverlappingAeosSwitch) {
    // 1. P1 (CI failure root cause): Watchdog E-Stop -> resetDeviceFaultsAndRecover() ->
    //    immediately inject unconfirmed X-Ray OFF -> manualXRayOffAll() MUST ALWAYS latch
    //    FaultLocked, block new leases until feedback confirms OFF, and recover only after!
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = std::filesystem::path(tmp.path().toStdWString()) / L"estop_race";
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        for (int iter = 0; iter < 15; ++iter) {
            rt.s300().injectUnauthorizedEmissionForTest(true);
            bool locked = false;
            for (int i = 0; i < 40; ++i) {
                if (rt.devices().systemState() == SystemState::FaultLocked) {
                    locked = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            ASSERT_TRUE(locked) << "iter=" << iter;
            rt.s300().injectUnauthorizedEmissionForTest(false);
            ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok()) << "iter=" << iter;
            ASSERT_EQ(rt.devices().systemState(), SystemState::Idle) << "iter=" << iter;

            rt.s300().injectUnconfirmedXRayOff(true);
            const auto offRes = rt.devices().manualXRayOffAll();
            EXPECT_FALSE(offRes.ok()) << "iter=" << iter;
            ASSERT_EQ(rt.devices().systemState(), SystemState::FaultLocked) << "iter=" << iter;

            // While unconfirmed, new leases and reset MUST both be refused!
            DeviceLease blockedLease{};
            EXPECT_FALSE(rt.devices()
                             .acquireLease("blocked", SystemState::Preparing, true, true, false,
                                           &blockedLease)
                             .ok())
                << "iter=" << iter;
            EXPECT_FALSE(rt.devices().resetDeviceFaultsAndRecover().ok()) << "iter=" << iter;
            EXPECT_EQ(rt.devices().systemState(), SystemState::FaultLocked) << "iter=" << iter;

            // Only after feedback confirms OFF may recovery succeed
            rt.s300().injectUnconfirmedXRayOff(false);
            ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok()) << "iter=" << iter;
            EXPECT_EQ(rt.devices().systemState(), SystemState::Idle) << "iter=" << iter;
        }
    }

    // 2. P1: startSavedRun (both Completed and export-Failed) -> A -> B -> A MUST NOT overwrite
    //    committed terminal state/directory/counts/reason in SQLite back to Finalizing!
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"saved_projA";
        const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"saved_projB";
        const auto outDir = std::filesystem::path(tmp.path().toStdWString()) / L"saved_exports";
        std::filesystem::create_directories(outDir);

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projA;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        // (a) Successful startSavedRun
        CaptureOptions capOk;
        capOk.root = QString::fromStdWString(outDir.wstring());
        capOk.part = QStringLiteral("SavedOkPart");
        capOk.dr = QStringLiteral("tif");
        ScanRecipe drOk;
        drOk.name = "Saved OK DR";
        drOk.pair = PairId::P300_AREA;
        drOk.kind = ScanKind::AreaDR;
        drOk.frameCount = 2;
        drOk.averageFrames = 1;
        std::string runIdOk;
        ASSERT_TRUE(rt.acquisition().startSavedRun(drOk, capOk, &runIdOk).ok());
        const auto doneOk = rt.acquisition().waitForRun(runIdOk, std::chrono::seconds(10));
        ASSERT_EQ(doneOk.state, RunState::Completed) << doneOk.terminationReason;

        // (b) Export-failed startSavedRun: block dest/Projections creation inside archive export
        //     so startSavedRun enters Finalizing and fails inside the async archive lambda!
        for (const auto ax : kAllAxes) {
            ASSERT_TRUE(rt.devices().homeAxis(ax).ok());
        }
        CaptureOptions capFail = capOk;
        capFail.part = QStringLiteral("SavedFailPart");
        capFail.ct = QStringLiteral("tif");
        ScanRecipe ctFail;
        ctFail.name = "Saved Fail CT";
        ctFail.pair = PairId::P300_AREA;
        ctFail.kind = ScanKind::AreaStepCT;
        ctFail.projectionCount = 1;
        ctFail.framesPerProjection = 1;
        ctFail.discardFrames = 0;
        rt.acquisition().setBeforeRunFinalizeHookForTest([&]() {
            for (const auto &entry : std::filesystem::recursive_directory_iterator(outDir)) {
                if (entry.is_directory() &&
                    entry.path().filename().string().find("SavedFailPart") != std::string::npos) {
                    QFile blocker(QString::fromStdWString((entry.path() / L"Projections").wstring()));
                    if (blocker.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                        blocker.write("block-projections-dir");
                        blocker.close();
                    }
                }
            }
        });
        std::string runIdFail;
        ASSERT_TRUE(rt.acquisition().startSavedRun(ctFail, capFail, &runIdFail).ok());
        const auto doneFail = rt.acquisition().waitForRun(runIdFail, std::chrono::seconds(10));
        rt.acquisition().setBeforeRunFinalizeHookForTest({});
        ASSERT_EQ(doneFail.state, RunState::Failed) << doneFail.terminationReason;

        // Switch A -> B -> A
        rt.acquisition().setDefaultProjectRoot(projB);
        rt.acquisition().setDefaultProjectRoot(projA);

        // Reopen independent RunIndexStore(projA) and verify BOTH persisted terminal records intact!
        RunIndexStore freshIdxA(projA);
        const auto recOk = freshIdxA.findRun(runIdOk);
        ASSERT_TRUE(recOk.has_value());
        EXPECT_EQ(recOk->state, RunState::Completed);
        EXPECT_EQ(recOk->runDirectory, doneOk.runDirectory);
        EXPECT_EQ(recOk->counts.persistedSamples, doneOk.counts.persistedSamples);
        EXPECT_EQ(recOk->terminationReason, doneOk.terminationReason);

        const auto recFail = freshIdxA.findRun(runIdFail);
        ASSERT_TRUE(recFail.has_value());
        EXPECT_EQ(recFail->state, RunState::Failed);
        EXPECT_EQ(recFail->terminationReason, doneFail.terminationReason);
    }

    // 3. P1: Overlapping setDefaultProjectRoot (T1 A->B paused before commit, T2 re-sets A,
    //    T1 commits B) MUST leave AEOS aligned with B for BOTH idle and active-lease AEOS!
    for (const bool activeAeosLease : {false, true}) {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        const auto projA = std::filesystem::path(tmp.path().toStdWString()) / L"ovl_aeos_A";
        const auto projB = std::filesystem::path(tmp.path().toStdWString()) / L"ovl_aeos_B";

        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projA;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
        for (const auto ax : kAllAxes) {
            ASSERT_TRUE(rt.devices().homeAxis(ax).ok());
        }

        const auto profiles = rt.catalog().autoExposureProfiles(PairId::P300_AREA);
        ASSERT_FALSE(profiles.empty());
        aeos::Request req;
        req.profileId = profiles.front().id;
        req.mode = aeos::Mode::SemiAutomatic;
        req.search = aeos::Search::Quick;
        req.initialVoltageKv = 110.0;

        auto waitAeosReady = [&]() {
            for (int i = 0; i < 300; ++i) {
                const auto st = rt.acquisition().autoExposure().snapshot().state;
                if (st == aeos::State::NeedsRegions || st == aeos::State::Ready ||
                    st == aeos::State::Fault || st == aeos::State::Unavailable) {
                    return st;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
            return rt.acquisition().autoExposure().snapshot().state;
        };

        const QString rootAStr = QDir::fromNativeSeparators(QString::fromStdWString(projA.wstring()));
        const QString rootBStr = QDir::fromNativeSeparators(QString::fromStdWString(projB.wstring()));

        if (activeAeosLease) {
            ASSERT_TRUE(rt.acquisition().autoExposure().prepare(req, false).ok());
            const auto st = waitAeosReady();
            ASSERT_TRUE(st == aeos::State::NeedsRegions || st == aeos::State::Ready);
        }

        std::promise<void> t1Paused;
        std::promise<void> releaseT1;
        auto releaseT1Fut = releaseT1.get_future().share();
        rt.acquisition().setBeforeRootSwitchCommitHookForTest([&]() {
            t1Paused.set_value();
            releaseT1Fut.wait();
        });

        std::future<void> t1 = std::async(std::launch::async, [&]() {
            rt.acquisition().setDefaultProjectRoot(projB);
        });
        ASSERT_EQ(t1Paused.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);

        // T2 re-sets A while T1 is paused before commit
        rt.acquisition().setDefaultProjectRoot(projA);

        // T1 resumes and commits B -> final defaultRoot is B, AEOS MUST also be B (or pending B)!
        releaseT1.set_value();
        t1.get();
        rt.acquisition().setBeforeRootSwitchCommitHookForTest({});
        ASSERT_EQ(rt.acquisition().defaultProjectRoot(), projB);

        if (activeAeosLease) {
            rt.acquisition().autoExposure().cancel(QStringLiteral("End active A session"));
            ASSERT_TRUE(rt.acquisition().autoExposure().waitUntilStopped(std::chrono::seconds(5)));
            const auto endA = rt.acquisition().autoExposure().snapshot();
            ASSERT_FALSE(endA.result.evidenceRuns.empty());
            EXPECT_TRUE(QDir::fromNativeSeparators(endA.result.reportDirectory)
                            .startsWith(rootAStr, Qt::CaseInsensitive))
                << endA.result.reportDirectory.toStdString();
        }

        // Next AEOS session MUST write evidenceRuns & reportDirectory strictly under projB!
        ASSERT_TRUE(rt.acquisition().autoExposure().prepare(req, false).ok());
        const auto st2 = waitAeosReady();
        ASSERT_TRUE(st2 == aeos::State::NeedsRegions || st2 == aeos::State::Ready);
        rt.acquisition().autoExposure().cancel(QStringLiteral("End B session"));
        ASSERT_TRUE(rt.acquisition().autoExposure().waitUntilStopped(std::chrono::seconds(5)));
        const auto endB = rt.acquisition().autoExposure().snapshot();
        ASSERT_FALSE(endB.result.evidenceRuns.empty());
        for (const auto &ev : endB.result.evidenceRuns) {
            EXPECT_TRUE(QDir::fromNativeSeparators(ev).startsWith(rootBStr, Qt::CaseInsensitive))
                << ev.toStdString();
        }
        EXPECT_TRUE(QDir::fromNativeSeparators(endB.result.reportDirectory)
                        .startsWith(rootBStr, Qt::CaseInsensitive))
            << endB.result.reportDirectory.toStdString();
    }
}

TEST(CtAcquisition, Pr3Review7_EStopWaitCoalescedEpochAndResetAlarmSeqProtection) {
    auto signalOnce = [](std::promise<void> &p, std::atomic<bool> &done) {
        if (!done.exchange(true, std::memory_order_acq_rel)) {
            p.set_value();
        }
    };

    // 1. P1: Deterministic barrier test fixing E-Stop A latched -> Reset snapshots (inFlight,
    //    faultEpoch) and signals pre-wait hook -> E-Stop B arrives and latches -> release A ->
    //    stale Reset MUST fail, system MUST stay FaultLocked & block new leases until a fresh
    //    explicit resetDeviceFaultsAndRecover() succeeds!
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = std::filesystem::path(tmp.path().toStdWString()) / L"estop_wait_b";
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        std::promise<void> aLatched;
        std::atomic<bool> aLatchedDone{false};
        std::promise<void> releaseA;
        std::atomic<bool> releaseADone{false};
        auto releaseAFut = releaseA.get_future().share();
        std::promise<void> resetSnapshotted;
        std::atomic<bool> resetSnapshottedDone{false};

        std::future<CommandResult> futA;
        std::future<CommandResult> futReset;
        std::future<CommandResult> futB;
        // Declared AFTER futures so reverse destruction order ALWAYS clears hooks & releases
        // barriers BEFORE any std::future destructor waits on worker threads!
        const auto cleanup = qScopeGuard([&]() {
            rt.devices().setEmergencyStopAfterLatchHookForTest({});
            rt.devices().setResetBeforeWaitHookForTest({});
            signalOnce(releaseA, releaseADone);
        });

        rt.devices().setEmergencyStopAfterLatchHookForTest([&]() {
            signalOnce(aLatched, aLatchedDone);
            (void)releaseAFut.wait_for(std::chrono::seconds(10));
        });
        rt.devices().setResetBeforeWaitHookForTest([&]() {
            signalOnce(resetSnapshotted, resetSnapshottedDone);
        });

        futA = std::async(std::launch::async, [&]() {
            return rt.devices().emergencyStopAll("Emergency A");
        });
        ASSERT_EQ(aLatched.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);
        ASSERT_EQ(rt.devices().systemState(), SystemState::FaultLocked);

        // Launch Reset while A is still in-flight; pre-wait hook deterministically confirms Reset
        // has ALREADY snapshotted A's (inFlight, faultEpoch) before E-Stop B is triggered!
        futReset = std::async(std::launch::async, [&]() {
            return rt.devices().resetDeviceFaultsAndRecover();
        });
        ASSERT_EQ(resetSnapshotted.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);

        // Now trigger E-Stop B while Reset is waiting on A!
        futB = std::async(std::launch::async, [&]() {
            return rt.devices().emergencyStopAll("Emergency B");
        });
        // Wait specifically until B's active "Emergency B" alarm is published
        auto hasEmergencyBAlarm = [&]() {
            for (const auto &a : rt.alarms().alarms()) {
                if (a.active && a.deviceId == "SYSTEM" &&
                    a.message.find("Emergency B") != std::string::npos) {
                    return true;
                }
            }
            return false;
        };
        for (int i = 0; i < 400 && !hasEmergencyBAlarm(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(hasEmergencyBAlarm());

        // Release A and collect results
        rt.devices().setEmergencyStopAfterLatchHookForTest({});
        rt.devices().setResetBeforeWaitHookForTest({});
        signalOnce(releaseA, releaseADone);
        (void)futA.get();
        (void)futB.get();
        const auto resetRes = futReset.get();

        // Stale Reset MUST fail even though hardware feedback is clean!
        EXPECT_FALSE(resetRes.ok());
        EXPECT_EQ(rt.devices().systemState(), SystemState::FaultLocked);
        DeviceLease blocked{};
        EXPECT_FALSE(rt.devices()
                         .acquireLease("blocked-after-B", SystemState::Preparing, true, true, false,
                                       &blocked)
                         .ok());

        // Only a fresh explicit reset AFTER B settles may recover to Idle
        ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());
        EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    }

    // 2. P1: Barrier test fixing Reset after hardware verification & before commit -> new E-Stop
    //    arrives (testing BOTH a new reason AND an identical repeated reason) -> Reset MUST fail,
    //    keep FaultLocked, and MUST NOT clear the new/re-triggered active SYSTEM alarm!
    for (const bool sameReason : {false, true}) {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = std::filesystem::path(tmp.path().toStdWString()) /
                           (sameReason ? L"reset_alarm_same" : L"reset_alarm_diff");
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        const std::string firstReason = "Repeated Safety Hazard";
        const std::string secondReason = sameReason ? firstReason : std::string("New Hazard Mid-Reset");

        ASSERT_TRUE(rt.devices().emergencyStopAll(firstReason).ok());
        ASSERT_EQ(rt.devices().systemState(), SystemState::FaultLocked);

        std::promise<void> resetBeforeCommit;
        std::atomic<bool> resetBeforeCommitDone{false};
        std::promise<void> releaseReset;
        std::atomic<bool> releaseResetDone{false};
        auto releaseResetFut = releaseReset.get_future().share();

        std::future<CommandResult> futReset;
        const auto cleanup = qScopeGuard([&]() {
            rt.devices().setResetBeforeCommitHookForTest({});
            signalOnce(releaseReset, releaseResetDone);
        });

        rt.devices().setResetBeforeCommitHookForTest([&]() {
            signalOnce(resetBeforeCommit, resetBeforeCommitDone);
            (void)releaseResetFut.wait_for(std::chrono::seconds(10));
        });

        futReset = std::async(std::launch::async, [&]() {
            return rt.devices().resetDeviceFaultsAndRecover();
        });
        ASSERT_EQ(resetBeforeCommit.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);

        // Trigger new/repeated E-Stop AFTER hardware checks passed and BEFORE Reset commits!
        ASSERT_TRUE(rt.devices().emergencyStopAll(secondReason).ok());
        rt.devices().setResetBeforeCommitHookForTest({});
        signalOnce(releaseReset, releaseResetDone);

        const auto resetRes = futReset.get();
        EXPECT_FALSE(resetRes.ok());
        EXPECT_EQ(rt.devices().systemState(), SystemState::FaultLocked);

        // The new / re-triggered SYSTEM Critical alarm MUST still be active!
        bool foundActive = false;
        for (const auto &a : rt.alarms().alarms()) {
            if (a.active && a.deviceId == "SYSTEM" &&
                a.message.find(secondReason) != std::string::npos) {
                foundActive = true;
                if (sameReason) {
                    EXPECT_GE(a.occurrences, 2u);
                }
            }
        }
        EXPECT_TRUE(foundActive) << "sameReason=" << sameReason;

        // Fresh reset clears it cleanly
        ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());
        EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
        EXPECT_EQ(rt.alarms().activeAlarmCount(), 0u);
    }
}

TEST(CtAcquisition, Pr3Review8_EmergencyStopIsolatesAlarmCallbackExceptionsWithoutBrokenPromise) {
    struct CopyArmedThrowHook {
        std::shared_ptr<std::atomic<bool>> throwOnCopy;
        std::shared_ptr<std::atomic<int>> invokedCount;
        CopyArmedThrowHook(std::shared_ptr<std::atomic<bool>> armed,
                           std::shared_ptr<std::atomic<int>> count)
            : throwOnCopy(std::move(armed)), invokedCount(std::move(count)) {}
        CopyArmedThrowHook(CopyArmedThrowHook &&) noexcept = default;
        CopyArmedThrowHook &operator=(CopyArmedThrowHook &&) noexcept = default;
        CopyArmedThrowHook(const CopyArmedThrowHook &other)
            : throwOnCopy(other.throwOnCopy), invokedCount(other.invokedCount) {
            if (throwOnCopy && throwOnCopy->load(std::memory_order_acquire)) {
                throw std::runtime_error("injected emergencyHook copy failure");
            }
        }
        CopyArmedThrowHook &operator=(const CopyArmedThrowHook &) = default;
        void operator()(const ErrorInfo &) const {
            if (invokedCount) {
                invokedCount->fetch_add(1, std::memory_order_acq_rel);
            }
        }
    };

    enum class ThrowTarget { LogSink, OnChange, EmergencyHook, HookCopyAfterRegister };
    for (const ThrowTarget target : {ThrowTarget::LogSink, ThrowTarget::OnChange,
                                     ThrowTarget::EmergencyHook,
                                     ThrowTarget::HookCopyAfterRegister}) {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = std::filesystem::path(tmp.path().toStdWString()) /
                           (target == ThrowTarget::LogSink
                                ? L"throw_sink"
                                : (target == ThrowTarget::OnChange
                                       ? L"throw_onchange"
                                       : (target == ThrowTarget::EmergencyHook
                                              ? L"throw_hook"
                                              : L"throw_hook_copy")));
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);
        rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

        // Turn S300 X-ray ON so we verify hardware stop dispatch actually cuts emission even when
        // an observer callback throws or has a copy-throwing functor during emergencyStopAllDetailed().
        const auto startupRes =
            rt.devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp);
        ASSERT_TRUE(startupRes.ok()) << startupRes.error.message;
        const auto paramRes = rt.devices().setSourceParameters(SourceId::S300, 100.0, 200.0);
        ASSERT_TRUE(paramRes.ok()) << paramRes.error.message;
        const auto onRes = rt.devices().manualSourceXRayOn(SourceId::S300);
        ASSERT_TRUE(onRes.ok()) << onRes.error.message;
        ASSERT_TRUE(rt.s300().snapshot().xrayActualOn.value_or(false));

        std::atomic<int> thrownCount{0};
        auto copyArmed = std::make_shared<std::atomic<bool>>(false);
        auto copyHookInvoked = std::make_shared<std::atomic<int>>(0);
        if (target == ThrowTarget::LogSink) {
            rt.alarms().setLogSink([&](AlarmSeverity, const std::string &, const std::string &) {
                if (thrownCount.fetch_add(1, std::memory_order_acq_rel) == 0) {
                    throw std::runtime_error("injected LogSink failure");
                }
            });
        } else if (target == ThrowTarget::OnChange) {
            rt.alarms().setChangeCallback([&]() {
                if (thrownCount.fetch_add(1, std::memory_order_acq_rel) == 0) {
                    throw std::runtime_error("injected onChange failure");
                }
            });
        } else if (target == ThrowTarget::EmergencyHook) {
            rt.devices().setEmergencyAbortHook([&](const ErrorInfo &) {
                if (thrownCount.fetch_add(1, std::memory_order_acq_rel) == 0) {
                    throw std::runtime_error("injected emergencyAbortHook failure");
                }
            });
        } else {
            rt.devices().setEmergencyAbortHook(CopyArmedThrowHook{copyArmed, copyHookInvoked});
            // Arm copy-throw AFTER registration; snapshotting an immutable shared_ptr must NOT copy
            // the wrapped callable or break activeEmergencyStopFuture!
            copyArmed->store(true, std::memory_order_release);
        }

        std::promise<void> leaderEntered;
        std::atomic<bool> leaderEnteredDone{false};
        std::promise<void> releaseLeader;
        std::atomic<bool> releaseLeaderDone{false};
        auto releaseLeaderFut = releaseLeader.get_future().share();
        std::future<EmergencyStopSummary> futLeader;
        std::future<EmergencyStopSummary> futCoalesced;
        const auto cleanup = qScopeGuard([&]() {
            rt.devices().setEmergencyStopAfterLatchHookForTest({});
            rt.alarms().setLogSink({});
            rt.alarms().setChangeCallback({});
            rt.devices().setEmergencyAbortHook({});
            if (!releaseLeaderDone.exchange(true, std::memory_order_acq_rel)) {
                releaseLeader.set_value();
            }
        });

        rt.devices().setEmergencyStopAfterLatchHookForTest([&]() {
            if (!leaderEnteredDone.exchange(true, std::memory_order_acq_rel)) {
                leaderEntered.set_value();
            }
            (void)releaseLeaderFut.wait_for(std::chrono::seconds(10));
        });

        futLeader = std::async(std::launch::async, [&]() {
            return rt.devices().emergencyStopAllDetailed("CallbackExceptionLeader");
        });
        ASSERT_EQ(leaderEntered.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);

        // Coalesce a second caller onto the active in-flight future; wait deterministically until
        // its alarm is recorded (proving it entered waitFuture path) before releasing leader.
        futCoalesced = std::async(std::launch::async, [&]() {
            return rt.devices().emergencyStopAllDetailed("CallbackExceptionCoalesced");
        });
        auto hasCoalescedAlarm = [&]() {
            for (const auto &a : rt.alarms().alarms()) {
                if (a.active && a.deviceId == "SYSTEM" &&
                    a.message.find("CallbackExceptionCoalesced") != std::string::npos) {
                    return true;
                }
            }
            return false;
        };
        for (int i = 0; i < 400 && !hasCoalescedAlarm(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(hasCoalescedAlarm());

        rt.devices().setEmergencyStopAfterLatchHookForTest({});
        if (!releaseLeaderDone.exchange(true, std::memory_order_acq_rel)) {
            releaseLeader.set_value();
        }

        EmergencyStopSummary leaderSummary;
        EmergencyStopSummary coalescedSummary;
        ASSERT_NO_THROW(leaderSummary = futLeader.get());
        ASSERT_NO_THROW(coalescedSummary = futCoalesced.get());

        if (target == ThrowTarget::HookCopyAfterRegister) {
            EXPECT_GE(copyHookInvoked->load(std::memory_order_acquire), 1);
        } else {
            EXPECT_GE(thrownCount.load(std::memory_order_acquire), 1);
        }
        EXPECT_TRUE(leaderSummary.overall.ok());
        EXPECT_TRUE(leaderSummary.beamOffResult.ok());
        EXPECT_TRUE(leaderSummary.motionStopResult.ok());
        EXPECT_TRUE(leaderSummary.detectorStopResult.ok());
        EXPECT_TRUE(coalescedSummary.overall.ok());
        EXPECT_EQ(rt.devices().systemState(), SystemState::FaultLocked);
        EXPECT_TRUE(rt.s300().snapshot().confirmedXRayOff());

        // Subsequent E-Stop and explicit recovery MUST work without broken_promise or stuck state.
        EmergencyStopSummary followUp;
        ASSERT_NO_THROW(followUp = rt.devices().emergencyStopAllDetailed("FollowUpEStop"));
        EXPECT_TRUE(followUp.overall.ok());
        ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());
        EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    }
}

} // namespace
