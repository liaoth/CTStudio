#include "processing/recon/ReconRouter.h"

#include "diagnostics/DiagnosticRegistry.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalEngine.h"
#include "processing/recon/LeapReconBackend.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconBatchQueue.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconScheduler.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <mutex>

namespace ct::recon {
namespace {

class NativeHelicalBackend final : public IReconBackend {
public:
    explicit NativeHelicalBackend(bool forceCpu) : forceCpu_(forceCpu) {}

    BackendCapabilities capabilities() const override {
        BackendCapabilities c;
#ifdef CT_HELICAL_CUDA
        const bool gpu = !forceCpu_;
#else
        const bool gpu = false;
#endif
        c.backendKind = gpu ? ReconBackendKind::NativeKatsevichCuda : ReconBackendKind::NativeKatsevichCpu;
        c.name = gpu ? QStringLiteral("Native Katsevich (CUDA + CPU)") : QStringLiteral("Native Katsevich (CPU)");
        c.supportsHelical = true;
        c.supportsGpu = gpu;
        c.supportsCpu = true;
        c.engineVersion = QStringLiteral("Katsevich-1.0");
        return c;
    }

    OrthogonalScoutResult buildOrthogonalScouts(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const std::vector<float> & /*darkField*/,
        const std::vector<float> &airField,
        const std::atomic<bool> *cancelFlag) const override {
        return helical::buildOrthogonalHelicalScouts(
            info.toHelicalScanInfo(), geom.toHelicalParams(), airField, cancelFlag);
    }

    CorSearchResult calibrateCor(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> & /*darkField*/,
        const std::vector<float> &airField,
        const CorSearchOptions &opts,
        HardwareProfile profile,
        const std::atomic<bool> *cancelFlag,
        const ProgressCallback &progressCb) const override {
        const HardwareProfile eff = forceCpu_ ? HardwareProfile::CpuOnly : profile;
        return helical::calibrateCorTwoStage(
            info.toHelicalScanInfo(), geom.toHelicalParams(), roi.toHelicalRoi(),
            airField, opts, eff, cancelFlag, progressCb);
    }

    ReconSliceResult reconstructSingleSlice(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> & /*darkField*/,
        const std::vector<float> &airField,
        double zMm,
        HardwareProfile profile,
        const std::atomic<bool> *cancelFlag,
        const ProgressCallback &progressCb) const override {
        const HardwareProfile eff = forceCpu_ ? HardwareProfile::CpuOnly : profile;
        return helical::reconstructSingleSlice(
            info.toHelicalScanInfo(), geom.toHelicalParams(), roi.toHelicalRoi(),
            airField, zMm, eff, cancelFlag, progressCb);
    }

    ReconBatchResult reconstructVolumeBatch(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> & /*darkField*/,
        const std::vector<float> &airField,
        const ReconExportOptions &exportOpts,
        HardwareProfile profile,
        const HardwareOverrides &overrides,
        const std::atomic<bool> *cancelFlag,
        const ProgressCallback &progressCb) const override {
        QString artErr;
        if (!validateArtifactPipelineOptions(geom.artifacts, &artErr)) {
            ReconBatchResult r;
            r.errorText = artErr;
            return r;
        }
        const HardwareProfile eff = forceCpu_ ? HardwareProfile::CpuOnly : profile;
        return helical::reconstructVolumeBatch(
            info.toHelicalScanInfo(), geom.toHelicalParams(), roi.toHelicalRoi(),
            airField, exportOpts.toHelicalExport(), eff, overrides, cancelFlag, progressCb);
    }

    ForwardProjectResult forwardProjectVolume(
        const ReconGeometry & /*geom*/,
        const ReconRoiBox & /*roi*/,
        const std::vector<float> & /*volumeZyx*/,
        HardwareProfile /*profile*/,
        const std::atomic<bool> * /*cancelFlag*/) const override {
        ForwardProjectResult out;
        out.errorText = QStringLiteral("Unavailable: Native Katsevich backend does not implement forward projection.");
        return out;
    }

private:
    bool forceCpu_ = false;
};

class UnavailableModalityBackend final : public IReconBackend {
public:
    explicit UnavailableModalityBackend(QString reason) : reason_(std::move(reason)) {}

    BackendCapabilities capabilities() const override {
        BackendCapabilities c;
        c.name = QStringLiteral("Unavailable");
        return c;
    }

    OrthogonalScoutResult buildOrthogonalScouts(
        const ReconDatasetInfo &, const ReconGeometry &, const std::vector<float> &,
        const std::vector<float> &, const std::atomic<bool> *) const override {
        OrthogonalScoutResult r;
        r.errorText = reason_;
        return r;
    }

    CorSearchResult calibrateCor(
        const ReconDatasetInfo &, const ReconGeometry &, const ReconRoiBox &,
        const std::vector<float> &, const std::vector<float> &, const CorSearchOptions &,
        HardwareProfile, const std::atomic<bool> *, const ProgressCallback &) const override {
        CorSearchResult r;
        r.errorText = reason_;
        return r;
    }

    ReconSliceResult reconstructSingleSlice(
        const ReconDatasetInfo &, const ReconGeometry &, const ReconRoiBox &,
        const std::vector<float> &, const std::vector<float> &, double,
        HardwareProfile, const std::atomic<bool> *, const ProgressCallback &) const override {
        ReconSliceResult r;
        r.errorText = reason_;
        return r;
    }

    ReconBatchResult reconstructVolumeBatch(
        const ReconDatasetInfo &, const ReconGeometry &, const ReconRoiBox &,
        const std::vector<float> &, const std::vector<float> &, const ReconExportOptions &,
        HardwareProfile, const HardwareOverrides &, const std::atomic<bool> *,
        const ProgressCallback &) const override {
        ReconBatchResult r;
        r.errorText = reason_;
        return r;
    }

    ForwardProjectResult forwardProjectVolume(
        const ReconGeometry &, const ReconRoiBox &, const std::vector<float> &,
        HardwareProfile, const std::atomic<bool> *) const override {
        ForwardProjectResult r;
        r.errorText = reason_;
        return r;
    }

private:
    QString reason_;
};

} // namespace

std::unique_ptr<IReconBackend> createReconBackend(ReconModality modality, ReconBackendKind preferred) {
    if (modality == ReconModality::FanBeam) {
        return std::make_unique<UnavailableModalityBackend>(
            QStringLiteral("Unavailable: Fan-Beam (2D) reconstruction modality is reserved for Phase 2."));
    }
    if (modality == ReconModality::Laminography) {
        return std::make_unique<UnavailableModalityBackend>(
            QStringLiteral("Unavailable: Laminography (CL / Modular-Beam) modality is reserved for Phase 2."));
    }

    if (modality == ReconModality::ConeBeam) {
        if (preferred == ReconBackendKind::NativeKatsevichCuda || preferred == ReconBackendKind::NativeKatsevichCpu) {
            return std::make_unique<UnavailableModalityBackend>(
                QStringLiteral("Unavailable: Native Katsevich backend does not support circular Cone-Beam (CBCT); select Auto or LEAP."));
        }
#ifndef CT_LEAP_CUDA
        if (preferred == ReconBackendKind::LeapCuda) {
            return std::make_unique<UnavailableModalityBackend>(
                QStringLiteral("Unavailable: LEAP CUDA backend is not compiled in this CPU-only build."));
        }
#endif
        const bool forceCpu = (preferred == ReconBackendKind::LeapCpu);
        return std::make_unique<LeapReconBackend>(forceCpu);
    }

    // Helical modality: default preserves Native exact Katsevich engine (zero regression).
    if (preferred == ReconBackendKind::LeapCuda || preferred == ReconBackendKind::LeapCpu) {
        return std::make_unique<UnavailableModalityBackend>(
            QStringLiteral("Unavailable: LEAP helical reconstruction channel is reserved for Phase 2; use Native Katsevich."));
    }
#ifndef CT_HELICAL_CUDA
    if (preferred == ReconBackendKind::NativeKatsevichCuda) {
        return std::make_unique<UnavailableModalityBackend>(
            QStringLiteral("Unavailable: Native Katsevich CUDA backend is not compiled in this CPU-only build."));
    }
#endif
    const bool forceCpu = (preferred == ReconBackendKind::NativeKatsevichCpu);
    return std::make_unique<NativeHelicalBackend>(forceCpu);
}

QString modalityDisplayCode(ReconModality modality) {
    switch (modality) {
        case ReconModality::ConeBeam: return QStringLiteral("ConeBeam");
        case ReconModality::Helical: return QStringLiteral("Helical");
        case ReconModality::FanBeam: return QStringLiteral("FanBeam");
        case ReconModality::Laminography: return QStringLiteral("Laminography");
    }
    return QStringLiteral("Unknown");
}

QString backendDisplayCode(ReconBackendKind backend) {
    switch (backend) {
        case ReconBackendKind::Auto: return QStringLiteral("Auto");
        case ReconBackendKind::LeapCuda: return QStringLiteral("LeapCuda");
        case ReconBackendKind::LeapCpu: return QStringLiteral("LeapCpu");
        case ReconBackendKind::NativeKatsevichCuda: return QStringLiteral("NativeKatsevichCuda");
        case ReconBackendKind::NativeKatsevichCpu: return QStringLiteral("NativeKatsevichCpu");
    }
    return QStringLiteral("Auto");
}

void registerReconDiagnosticProvider() {
    static std::once_flag once;
    std::call_once(once, []() {
        diag::DiagnosticRegistry::instance().registerProvider(
            QStringLiteral("ct-recon-unified"),
            []() -> std::vector<diag::DiagnosticAttachment> {
                QJsonObject root;
                root.insert(QStringLiteral("schemaVersion"), 1);
                const auto caps = probeUnifiedHardwareCaps();
                const LeapReconBackend leap;
                const auto leapCaps = leap.capabilities();
                root.insert(QStringLiteral("leapAvailable"), true);
                root.insert(QStringLiteral("leapVersion"), leapCaps.engineVersion);
                root.insert(QStringLiteral("leapCudaCompiled"), leapCaps.supportsGpu);
                root.insert(QStringLiteral("logicalCpuCores"), caps.logicalCpuCores);
                root.insert(QStringLiteral("totalRamBytes"), static_cast<qint64>(caps.totalRamBytes));
                root.insert(QStringLiteral("freeRamBytes"), static_cast<qint64>(caps.freeRamBytes));
                QJsonArray gpus;
                for (const auto &g : caps.gpus) {
                    QJsonObject go;
                    go.insert(QStringLiteral("deviceId"), g.deviceId);
                    go.insert(QStringLiteral("name"), g.name);
                    go.insert(QStringLiteral("computeCapability"),
                              QStringLiteral("%1.%2").arg(g.ccMajor).arg(g.ccMinor));
                    go.insert(QStringLiteral("totalVramBytes"), static_cast<qint64>(g.totalVramBytes));
                    go.insert(QStringLiteral("freeVramBytes"), static_cast<qint64>(g.freeVramBytes));
                    gpus.append(go);
                }
                root.insert(QStringLiteral("gpus"), gpus);
                QJsonObject mods;
                mods.insert(QStringLiteral("ConeBeam"), QStringLiteral("LEAP (Phase 1 Enabled)"));
                mods.insert(QStringLiteral("Helical"), QStringLiteral("Native Katsevich (Enabled)"));
                mods.insert(QStringLiteral("FanBeam"), QStringLiteral("Unavailable (Phase 2 Reserved)"));
                mods.insert(QStringLiteral("Laminography"), QStringLiteral("Unavailable (Phase 2 Reserved)"));
                root.insert(QStringLiteral("modalities"), mods);
                const QJsonObject batchSnap = lastBatchQueueDiagnosticSnapshot();
                if (!batchSnap.isEmpty()) {
                    root.insert(QStringLiteral("lastBatchQueue"), batchSnap);
                }
                return {{QStringLiteral("ct-recon-unified.json"),
                         QJsonDocument(root).toJson(QJsonDocument::Indented),
                         true}};
            });
    });
}

} // namespace ct::recon
