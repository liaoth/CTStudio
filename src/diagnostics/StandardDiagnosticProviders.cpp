#include "diagnostics/StandardDiagnosticProviders.h"

#include "AppSettings.h"
#include "acquisition/AcquisitionRuntime.h"
#include "plugins/PluginManager.h"
#include "processing/BatchProcessing.h"
#include "processing/helical/HelicalEngine.h"
#include "processing/recon/ReconRouter.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStorageInfo>

#include <filesystem>

namespace ct::diag {
namespace {

QString connectionStateStr(acq::ConnectionState c) {
    switch (c) {
    case acq::ConnectionState::Disconnected: return QStringLiteral("Disconnected");
    case acq::ConnectionState::Connecting: return QStringLiteral("Connecting");
    case acq::ConnectionState::Connected: return QStringLiteral("Connected");
    case acq::ConnectionState::Faulted: return QStringLiteral("Faulted");
    }
    return QStringLiteral("Unknown");
}

void attachLastError(QJsonObject &obj, const acq::ErrorInfo &err) {
    if (err.ok()) return;
    obj.insert(QStringLiteral("lastErrorCategory"), QString::fromLatin1(acq::toString(err.category)));
    obj.insert(QStringLiteral("lastErrorCode"), err.nativeCode);
    obj.insert(QStringLiteral("lastErrorMessage"), QString::fromStdString(err.message));
}

QJsonObject toJsonSource(const acq::IXRaySource *src) {
    QJsonObject obj;
    if (!src) {
        obj.insert(QStringLiteral("present"), false);
        return obj;
    }
    const auto s = src->snapshot();
    obj.insert(QStringLiteral("present"), true);
    obj.insert(QStringLiteral("connection"), connectionStateStr(s.connection));
    obj.insert(QStringLiteral("quality"), QString::fromLatin1(acq::toString(s.quality)));
    obj.insert(QStringLiteral("simulated"), s.identity.simulated);
    obj.insert(QStringLiteral("hardwareConfirmed"), s.identity.hardwareConfirmed);
    obj.insert(QStringLiteral("tubeState"), QString::fromLatin1(acq::toString(s.tubeState)));
    obj.insert(QStringLiteral("demandKv"), s.demandKv);
    obj.insert(QStringLiteral("actualKv"), s.actualKv);
    obj.insert(QStringLiteral("demandMicroAmp"), s.demandMicroAmp);
    obj.insert(QStringLiteral("actualMicroAmp"), s.actualMicroAmp);
    obj.insert(QStringLiteral("xrayCommandedOn"), s.xrayCommandedOn);
    if (s.xrayActualOn.has_value()) {
        obj.insert(QStringLiteral("xrayActualOn"), *s.xrayActualOn);
    } else {
        obj.insert(QStringLiteral("xrayActualOn"), QJsonValue::Null);
    }
    obj.insert(QStringLiteral("xrayReady"), s.xrayReady);
    obj.insert(QStringLiteral("sourceInterlockOk"), s.sourceInterlockOk);
    obj.insert(QStringLiteral("vacuumOk"), s.vacuumOk);
    obj.insert(QStringLiteral("isLockingXray"), s.isLockingXray);
    obj.insert(QStringLiteral("flashoverCount"), static_cast<qint64>(s.flashoverCount));
    attachLastError(obj, s.lastError);
    return obj;
}

QJsonObject toJsonDetector(const acq::IDetector *det) {
    QJsonObject obj;
    if (!det) {
        obj.insert(QStringLiteral("present"), false);
        return obj;
    }
    const auto s = det->snapshot();
    obj.insert(QStringLiteral("present"), true);
    obj.insert(QStringLiteral("connection"), connectionStateStr(s.connection));
    obj.insert(QStringLiteral("quality"), QString::fromLatin1(acq::toString(s.quality)));
    obj.insert(QStringLiteral("simulated"), s.identity.simulated);
    obj.insert(QStringLiteral("hardwareConfirmed"), s.identity.hardwareConfirmed);
    obj.insert(QStringLiteral("acquiring"), s.acquiring);
    obj.insert(QStringLiteral("calibrating"), s.calibrating);
    obj.insert(QStringLiteral("selectedModeId"), s.selectedModeId);
    obj.insert(QStringLiteral("rateHz"), s.activeConfig.rateHz);
    obj.insert(QStringLiteral("receivedCount"), static_cast<qint64>(s.receivedCount));
    obj.insert(QStringLiteral("deliveredCount"), static_cast<qint64>(s.deliveredCount));
    obj.insert(QStringLiteral("droppedCount"), static_cast<qint64>(s.droppedCount));
    obj.insert(QStringLiteral("queuedItems"), static_cast<qint64>(s.queuedItems));
    obj.insert(QStringLiteral("temperatureCelsius"), s.temperatureCelsius);
    QJsonObject corr;
    corr.insert(QStringLiteral("offset"), s.correctionState.hardwareOffset);
    corr.insert(QStringLiteral("gain"), s.correctionState.hardwareGain);
    corr.insert(QStringLiteral("defect"), s.correctionState.hardwareDefect);
    obj.insert(QStringLiteral("corrections"), corr);
    attachLastError(obj, s.lastError);
    return obj;
}

QJsonObject toJsonMotion(const acq::IMotionController *motion) {
    QJsonObject obj;
    if (!motion) {
        obj.insert(QStringLiteral("present"), false);
        return obj;
    }
    const auto s = motion->snapshot();
    obj.insert(QStringLiteral("present"), true);
    obj.insert(QStringLiteral("connection"), connectionStateStr(s.connection));
    obj.insert(QStringLiteral("quality"), QString::fromLatin1(acq::toString(s.quality)));
    obj.insert(QStringLiteral("simulated"), s.identity.simulated);
    obj.insert(QStringLiteral("controlEnabled"), s.controlEnabled);
    obj.insert(QStringLiteral("monitoringDegraded"), s.monitoringDegraded);
    obj.insert(QStringLiteral("reconnectPending"), s.reconnectPending);
    obj.insert(QStringLiteral("reconnectAttempts"), static_cast<qint64>(s.reconnectAttempts));
    obj.insert(QStringLiteral("readTimeoutCount"), static_cast<qint64>(s.readTimeoutCount));
    obj.insert(QStringLiteral("lastReadLatencyMs"), static_cast<qint64>(s.lastReadLatencyMs));
    obj.insert(QStringLiteral("szDzCoupled"), s.szDzCoupled);
    obj.insert(QStringLiteral("plcSafetyConfigured"), s.plcSafety.configured);
    obj.insert(QStringLiteral("plcMotionAllowed"), s.plcSafety.motionAllowed());
    QJsonArray axesArr;
    for (const auto &ax : s.axes) {
        if (!ax.configured) continue;
        QJsonObject axObj;
        axObj.insert(QStringLiteral("id"), QString::fromLatin1(acq::toString(ax.id)));
        axObj.insert(QStringLiteral("enabled"), ax.enabled);
        axObj.insert(QStringLiteral("homed"), ax.homed);
        axObj.insert(QStringLiteral("moving"), ax.moving);
        axObj.insert(QStringLiteral("faulted"), ax.faulted);
        axObj.insert(QStringLiteral("position"), ax.position);
        axesArr.append(axObj);
    }
    obj.insert(QStringLiteral("axes"), axesArr);
    attachLastError(obj, s.lastError);
    return obj;
}

QJsonObject toJsonSafety(const acq::ISafetyMonitor *safety) {
    QJsonObject obj;
    if (!safety) {
        obj.insert(QStringLiteral("present"), false);
        return obj;
    }
    const auto s = safety->snapshot();
    obj.insert(QStringLiteral("present"), true);
    obj.insert(QStringLiteral("connection"), connectionStateStr(s.connection));
    obj.insert(QStringLiteral("quality"), QString::fromLatin1(acq::toString(s.quality)));
    obj.insert(QStringLiteral("allClear"), s.allClear());
    obj.insert(QStringLiteral("doorClosedAndLocked"), s.doorClosedAndLocked);
    obj.insert(QStringLiteral("emergencyStopReleased"), s.emergencyStopReleased);
    obj.insert(QStringLiteral("coolingOk"), s.coolingOk);
    obj.insert(QStringLiteral("warningLampHealthy"), s.warningLampHealthy);
    obj.insert(QStringLiteral("dualSourceHardwareInterlockOk"), s.dualSourceHardwareInterlockOk);
    attachLastError(obj, s.lastError);
    return obj;
}

} // namespace

DiagnosticAttachment buildSettingsSnapshotAttachment() {
    const auto &s = AppSettings::instance();
    const auto ap = s.appearanceSettings();
    const auto ws = s.workspaceSettings();
    const auto fi = s.fileAndImageSettings();
    const auto pr = s.processingSettings();
    const auto me = s.metrologySettings();

    QJsonObject appearance;
    appearance.insert(QStringLiteral("themeMode"), static_cast<int>(ap.themeMode));
    appearance.insert(QStringLiteral("fontScale"), ap.fontScale);
    appearance.insert(QStringLiteral("interfaceDensity"), ap.interfaceDensity);
    appearance.insert(QStringLiteral("highContrast"), ap.highContrast);
    appearance.insert(QStringLiteral("language"), ap.language);
    appearance.insert(QStringLiteral("reducedMotion"), ap.reducedMotion);

    QJsonObject workspace;
    workspace.insert(QStringLiteral("restoreLayoutOnStartup"), ws.restoreLayoutOnStartup);
    workspace.insert(QStringLiteral("autoSaveLayoutOnClose"), ws.autoSaveLayoutOnClose);
    workspace.insert(QStringLiteral("maximizeOnStartup"), ws.maximizeOnStartup);
    workspace.insert(QStringLiteral("closeAction"), static_cast<int>(ws.closeAction));
    workspace.insert(QStringLiteral("fileExplorerSingleClickOpen"), ws.fileExplorerSingleClickOpen);
    workspace.insert(QStringLiteral("notificationsEnabled"), ws.notificationsEnabled);
    workspace.insert(QStringLiteral("logRetentionDays"), ws.logRetentionDays);
    workspace.insert(QStringLiteral("minimumLogLevel"), ws.minimumLogLevel);
    workspace.insert(QStringLiteral("defaultStartupRole"), s.defaultStartupRole());

    QJsonObject fileAndImage;
    fileAndImage.insert(QStringLiteral("lastImageDirectory"), fi.lastImageDirectory);
    fileAndImage.insert(QStringLiteral("exportDirectory"), fi.exportDirectory);
    fileAndImage.insert(QStringLiteral("calibrationDirectory"), fi.calibrationDirectory);
    fileAndImage.insert(QStringLiteral("exportFormat"), fi.exportFormat);
    fileAndImage.insert(QStringLiteral("exportContent"), fi.exportContent);
    fileAndImage.insert(QStringLiteral("fitNewImageWindow"), fi.fitNewImageWindow);
    fileAndImage.insert(QStringLiteral("showPixelProbe"), fi.showPixelProbe);
    fileAndImage.insert(QStringLiteral("showFullImageStatus"), fi.showFullImageStatus);
    fileAndImage.insert(QStringLiteral("frameAverageMode"), fi.frameAverageMode);

    QJsonObject processing;
    processing.insert(QStringLiteral("defaultApplyOnRaw"), pr.defaultApplyOnRaw);
    processing.insert(QStringLiteral("autoWlLowPercent"), pr.autoWlLowPercent);
    processing.insert(QStringLiteral("autoWlHighPercent"), pr.autoWlHighPercent);
    processing.insert(QStringLiteral("defaultGamma"), pr.defaultGamma);
    processing.insert(QStringLiteral("histogramBins"), pr.histogramBins);
    processing.insert(QStringLiteral("filterLivePreview"), pr.filterLivePreview);
    processing.insert(QStringLiteral("fftLogScaleDefault"), pr.fftLogScaleDefault);
    processing.insert(QStringLiteral("multiImageAlignMode"), pr.multiImageAlignMode);

    QJsonObject metrology;
    metrology.insert(QStringLiteral("defaultPixelSpacingMm"), me.defaultPixelSpacingMm);
    metrology.insert(QStringLiteral("edgeDetectEnabled"), me.edgeDetectEnabled);
    metrology.insert(QStringLiteral("edgeDetectMode"), me.edgeDetectMode);
    metrology.insert(QStringLiteral("measurementUnit"), me.measurementUnit);
    metrology.insert(QStringLiteral("measurementDecimals"), me.measurementDecimals);
    metrology.insert(QStringLiteral("crosshairEnabledByDefault"), me.crosshairEnabledByDefault);

    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 1);
    root.insert(QStringLiteral("appearance"), appearance);
    root.insert(QStringLiteral("workspace"), workspace);
    root.insert(QStringLiteral("fileAndImage"), fileAndImage);
    root.insert(QStringLiteral("processing"), processing);
    root.insert(QStringLiteral("metrology"), metrology);
    root.insert(QStringLiteral("disabledPluginIds"), QJsonArray::fromStringList(s.disabledPluginIds()));

    return {QStringLiteral("settings-snapshot.json"),
            QJsonDocument(root).toJson(QJsonDocument::Indented),
            true};
}

DiagnosticAttachment buildRuntimeStateAttachment(acq::AcquisitionRuntime *runtime) {
    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 1);
    if (!runtime) {
        root.insert(QStringLiteral("available"), false);
        return {QStringLiteral("runtime-state.json"),
                QJsonDocument(root).toJson(QJsonDocument::Indented),
                true};
    }
    const auto &dm = runtime->devices();
    root.insert(QStringLiteral("available"), true);
    root.insert(QStringLiteral("activePair"), QString::fromLatin1(acq::toString(dm.activePair())));
    root.insert(QStringLiteral("systemState"), QString::fromLatin1(acq::toString(dm.systemState())));
    root.insert(QStringLiteral("sessionLocked"), dm.isSessionLocked());
    root.insert(QStringLiteral("currentRole"), QString::fromLatin1(acq::toString(dm.currentRole())));
    if (const auto pending = dm.pendingSwitchTarget(); pending.has_value()) {
        root.insert(QStringLiteral("pendingSwitchTarget"),
                    QString::fromLatin1(acq::toString(*pending)));
    }
    if (const auto lease = dm.activeLease(); lease.has_value()) {
        QJsonObject leaseObj;
        leaseObj.insert(QStringLiteral("ownerId"), QString::fromStdString(lease->ownerId));
        leaseObj.insert(QStringLiteral("leaseId"), static_cast<qint64>(lease->leaseId));
        root.insert(QStringLiteral("activeLease"), leaseObj);
    }

    QJsonObject sources;
    sources.insert(QStringLiteral("S300"), toJsonSource(dm.source(acq::SourceId::S300)));
    sources.insert(QStringLiteral("S600"), toJsonSource(dm.source(acq::SourceId::S600)));
    root.insert(QStringLiteral("sources"), sources);

    QJsonObject detectors;
    detectors.insert(QStringLiteral("D4343"), toJsonDetector(dm.detector(acq::DetectorId::D4343)));
    detectors.insert(QStringLiteral("DLINE"), toJsonDetector(dm.detector(acq::DetectorId::DLINE)));
    root.insert(QStringLiteral("detectors"), detectors);

    root.insert(QStringLiteral("motion"), toJsonMotion(dm.motion()));
    root.insert(QStringLiteral("safety"), toJsonSafety(dm.safetyMonitor()));

    const auto &acqSvc = runtime->acquisition();
    root.insert(QStringLiteral("acquisitionRunningOrPaused"), acqSvc.isRunningOrPaused());
    root.insert(QStringLiteral("runHistoryCount"), static_cast<qint64>(acqSvc.runHistory().size()));
    if (const auto active = acqSvc.activeRunSummary(); active.has_value()) {
        QJsonObject runObj;
        runObj.insert(QStringLiteral("runId"), QString::fromStdString(active->runId));
        runObj.insert(QStringLiteral("state"), QString::fromLatin1(acq::toString(active->state)));
        runObj.insert(QStringLiteral("receivedSamples"), static_cast<qint64>(active->counts.receivedSamples));
        runObj.insert(QStringLiteral("persistedSamples"), static_cast<qint64>(active->counts.persistedSamples));
        root.insert(QStringLiteral("activeRun"), runObj);
    }

    return {QStringLiteral("runtime-state.json"),
            QJsonDocument(root).toJson(QJsonDocument::Indented),
            true};
}

DiagnosticAttachment buildStorageHealthAttachment(acq::AcquisitionRuntime *runtime) {
    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 1);
    if (!runtime) {
        root.insert(QStringLiteral("available"), false);
        return {QStringLiteral("storage-health.json"),
                QJsonDocument(root).toJson(QJsonDocument::Indented),
                true};
    }
    const auto &acqSvc = runtime->acquisition();
    const auto projectRoot = acqSvc.defaultProjectRoot();
    const QString rootStr = QString::fromStdWString(projectRoot.wstring());
    root.insert(QStringLiteral("available"), true);
    root.insert(QStringLiteral("projectRoot"), rootStr);

    const auto &repo = acqSvc.recipeRepository();
    const auto &runIndex = acqSvc.runIndexStore();
    const auto dbPath = repo.databasePath();
    const QString dbPathStr = QString::fromStdWString(dbPath.wstring());
    root.insert(QStringLiteral("databasePath"), dbPathStr);
    root.insert(QStringLiteral("recipeRepositoryOpen"), repo.isOpen());
    root.insert(QStringLiteral("runIndexStoreOpen"), runIndex.isOpen());
    root.insert(QStringLiteral("approvedCatalogAvailable"), acqSvc.isApprovedCatalogAvailable());
    if (!acqSvc.approvedCatalogError().empty()) {
        root.insert(QStringLiteral("approvedCatalogError"),
                    QString::fromStdString(acqSvc.approvedCatalogError()));
    }

    if (!dbPathStr.isEmpty()) {
        const QFileInfo dbFi(dbPathStr);
        root.insert(QStringLiteral("databaseExists"), dbFi.exists());
        root.insert(QStringLiteral("databaseBytes"), dbFi.exists() ? dbFi.size() : qint64(0));
        const QFileInfo walFi(dbPathStr + QStringLiteral("-wal"));
        root.insert(QStringLiteral("walBytes"), walFi.exists() ? walFi.size() : qint64(0));
    }

    root.insert(QStringLiteral("recipeTemplateCount"),
                static_cast<qint64>(repo.isOpen() ? repo.listTemplates().size() : 0));
    root.insert(QStringLiteral("approvedRecipeCount"),
                static_cast<qint64>(acqSvc.approvedRecipes().size()));
    bool queueOk = false;
    const auto queueItems = repo.isOpen() ? repo.listScanQueue(std::nullopt, &queueOk) : std::vector<acq::ScanQueueItem>{};
    root.insert(QStringLiteral("scanQueueQueryOk"), queueOk);
    root.insert(QStringLiteral("scanQueueCount"), static_cast<qint64>(queueItems.size()));
    root.insert(QStringLiteral("runIndexCount"),
                static_cast<qint64>(runIndex.isOpen() ? runIndex.queryRuns().size() : 0));

    if (!rootStr.isEmpty()) {
        QStorageInfo storage(rootStr);
        if (storage.isValid()) {
            root.insert(QStringLiteral("diskAvailableBytes"), storage.bytesAvailable());
            root.insert(QStringLiteral("diskTotalBytes"), storage.bytesTotal());
        }
    }

    return {QStringLiteral("storage-health.json"),
            QJsonDocument(root).toJson(QJsonDocument::Indented),
            true};
}

DiagnosticAttachment buildPluginsInventoryAttachment(plugins::PluginManager *plugins) {
    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 1);
    if (!plugins) {
        root.insert(QStringLiteral("available"), false);
        return {QStringLiteral("plugins-inventory.json"),
                QJsonDocument(root).toJson(QJsonDocument::Indented),
                true};
    }
    root.insert(QStringLiteral("available"), true);
    root.insert(QStringLiteral("restartRequired"), plugins->restartRequired());

    const auto cfg = plugins->lastConfig();
    QJsonArray dirs;
    for (const auto &d : cfg.directories) {
        dirs.append(QString::fromStdWString(d.wstring()));
    }
    root.insert(QStringLiteral("scannedDirectories"), dirs);
    root.insert(QStringLiteral("enforceAllowlist"), cfg.enforceAllowlist);
    root.insert(QStringLiteral("requireSha256"), cfg.requireSha256);

    QJsonArray list;
    for (const auto &rec : plugins->records()) {
        QJsonObject item;
        item.insert(QStringLiteral("id"), rec.id);
        item.insert(QStringLiteral("name"), rec.name);
        item.insert(QStringLiteral("version"), rec.version);
        item.insert(QStringLiteral("vendor"), rec.vendor);
        item.insert(QStringLiteral("kind"), rec.kind);
        item.insert(QStringLiteral("abi"), QStringLiteral("%1.%2").arg(rec.abiMajor).arg(rec.abiMinor));
        item.insert(QStringLiteral("state"), plugins::pluginStateLabel(rec.state));
        item.insert(QStringLiteral("loaded"), rec.loaded);
        item.insert(QStringLiteral("disabledInSettings"), rec.disabledInSettings);
        if (!rec.message.isEmpty()) {
            item.insert(QStringLiteral("message"), rec.message);
        }
        list.append(item);
    }
    root.insert(QStringLiteral("plugins"), list);

    return {QStringLiteral("plugins-inventory.json"),
            QJsonDocument(root).toJson(QJsonDocument::Indented),
            true};
}

DiagnosticAttachment buildGpuCudaInfoAttachment() {
    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 1);
    const auto cuda = proc::BatchProcessingEngine::queryCudaDevice();
    QJsonObject cudaObj;
    cudaObj.insert(QStringLiteral("available"), cuda.available);
    cudaObj.insert(QStringLiteral("deviceName"), cuda.name);
    cudaObj.insert(QStringLiteral("computeCapability"),
                   QStringLiteral("%1.%2").arg(cuda.computeMajor).arg(cuda.computeMinor));
    cudaObj.insert(QStringLiteral("totalVramBytes"), static_cast<qint64>(cuda.totalVramBytes));
    cudaObj.insert(QStringLiteral("freeVramBytes"), static_cast<qint64>(cuda.freeVramBytes));
    cudaObj.insert(QStringLiteral("budgetVramBytes"), static_cast<qint64>(cuda.budgetVramBytes));
    root.insert(QStringLiteral("cuda"), cudaObj);
    return {QStringLiteral("gpu-cuda-info.json"),
            QJsonDocument(root).toJson(QJsonDocument::Indented),
            true};
}

DiagnosticAttachment buildBatchSummaryAttachment() {
    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 1);
    const auto last = proc::BatchProcessingEngine::lastJobDiagnosticSummary();
    root.insert(QStringLiteral("hasRun"), last.hasRun);
    if (last.hasRun) {
        root.insert(QStringLiteral("inputCount"), last.inputCount);
        root.insert(QStringLiteral("written"), last.written);
        root.insert(QStringLiteral("failed"), last.failed);
        root.insert(QStringLiteral("skipped"), last.skipped);
        root.insert(QStringLiteral("canceled"), last.canceled);
        root.insert(QStringLiteral("elapsedMs"), last.elapsedMs);
        root.insert(QStringLiteral("backendMode"), last.backendMode);
        root.insert(QStringLiteral("combineMode"), last.combineMode);
        root.insert(QStringLiteral("outputExtension"), last.outputExtension);
        root.insert(QStringLiteral("finishedAtUtc"), last.finishedAtUtc);
        if (!last.errorSummary.isEmpty()) {
            root.insert(QStringLiteral("errorSummary"), last.errorSummary);
        }
    }
    return {QStringLiteral("batch-summary.json"),
            QJsonDocument(root).toJson(QJsonDocument::Indented),
            true};
}

StandardDiagnosticProvidersGuard registerStandardDiagnosticProviders(
    acq::AcquisitionRuntime *runtime,
    plugins::PluginManager *plugins) {
    StandardDiagnosticProvidersGuard guard;
    guard.guards.emplace_back(
        QStringLiteral("settings"),
        []() { return std::vector<DiagnosticAttachment>{buildSettingsSnapshotAttachment()}; });
    guard.guards.emplace_back(
        QStringLiteral("gpu"),
        []() { return std::vector<DiagnosticAttachment>{buildGpuCudaInfoAttachment()}; });
    guard.guards.emplace_back(
        QStringLiteral("batch"),
        []() { return std::vector<DiagnosticAttachment>{buildBatchSummaryAttachment()}; });
    helical::registerHelicalDiagnosticProvider();
    recon::registerReconDiagnosticProvider();
    if (runtime) {
        guard.guards.emplace_back(
            QStringLiteral("runtime"),
            [runtime]() { return std::vector<DiagnosticAttachment>{buildRuntimeStateAttachment(runtime)}; });
        guard.guards.emplace_back(
            QStringLiteral("storage"),
            [runtime]() { return std::vector<DiagnosticAttachment>{buildStorageHealthAttachment(runtime)}; });
    }
    if (plugins) {
        guard.guards.emplace_back(
            QStringLiteral("plugins"),
            [plugins]() { return std::vector<DiagnosticAttachment>{buildPluginsInventoryAttachment(plugins)}; });
    }
    return guard;
}

} // namespace ct::diag
