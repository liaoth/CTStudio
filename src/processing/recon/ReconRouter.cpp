#include "processing/recon/ReconRouter.h"

#include "diagnostics/DiagnosticRegistry.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalEngine.h"
#include "processing/recon/LeapReconBackend.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconBatchQueue.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconPhase2Helpers.h"
#include "processing/recon/ReconScheduler.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <mutex>

namespace ct::recon {
namespace {

// Folds fixed-pattern detector stripe residual into an effective flat-field so Helical GPU and CPU
// achieve exact projection-domain stripe median RAR with zero per-frame overhead.
std::vector<float> buildHelicalStripeAdjustedAirField(const ReconDatasetInfo &info,
                                                      const ReconGeometry &geom,
                                                      const std::vector<float> &airField,
                                                      const std::atomic<bool> *cancelFlag) {
    if (!geom.artifacts.ring.enabled ||
        geom.artifacts.ring.method != RingRemovalMethod::ProjectionStripeMedian ||
        info.framePaths.isEmpty() || airField.empty()) {
        return airField;
    }
    const int rows = geom.detRows;
    const int cols = geom.detCols;
    if (rows <= 0 || cols < 5 || airField.size() != static_cast<std::size_t>(rows) * cols) {
        return airField;
    }
    const int nFrames = static_cast<int>(info.framePaths.size());
    const int sampleCount = std::min(nFrames, 24);
    std::vector<double> meanAtt(static_cast<std::size_t>(rows) * cols, 0.0);
    const auto hInfo = info.toHelicalScanInfo();
    const auto hParams = geom.toHelicalParams();
    int used = 0;
    std::vector<float> raw;
    for (int s = 0; s < sampleCount; ++s) {
        if (cancelFlag && cancelFlag->load()) return airField;
        const int idx = (sampleCount > 1) ? (s * (nFrames - 1) / (sampleCount - 1)) : 0;
        if (!helical::loadProjectionFloat32(hInfo, hParams, idx, &raw, nullptr) ||
            raw.size() != airField.size()) {
            continue;
        }
        for (std::size_t i = 0; i < raw.size(); ++i) {
            const double ratio = std::clamp(static_cast<double>(raw[i]) / std::max(1.0, static_cast<double>(airField[i])),
                                            1e-4, 2.0);
            meanAtt[i] += -std::log(ratio);
        }
        ++used;
    }
    if (used < 2) return airField;
    const double invU = 1.0 / static_cast<double>(used);
    for (double &v : meanAtt) v *= invU;

    const int halfW = std::clamp(geom.artifacts.ring.radiusPx / 2, 1, std::max(1, cols / 4));
    const double alpha = std::clamp(geom.artifacts.ring.strength, 0.0, 1.0);
    std::vector<float> effAir = airField;
    std::vector<double> win;
    win.reserve(static_cast<std::size_t>(2 * halfW + 1));
    for (int r = 0; r < rows; ++r) {
        const std::size_t off = static_cast<std::size_t>(r) * cols;
        for (int c = 0; c < cols; ++c) {
            win.clear();
            const int c0 = std::max(0, c - halfW);
            const int c1 = std::min(cols - 1, c + halfW);
            for (int k = c0; k <= c1; ++k) win.push_back(meanAtt[off + k]);
            const std::size_t mid = win.size() / 2;
            std::nth_element(win.begin(), win.begin() + static_cast<std::ptrdiff_t>(mid), win.end());
            const double delta = std::clamp(alpha * (meanAtt[off + c] - win[mid]), -0.35, 0.35);
            effAir[off + c] = static_cast<float>(std::max(1.0, static_cast<double>(airField[off + c]) * std::exp(-delta)));
        }
    }
    return effAir;
}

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
        QString artErr;
        if (!validateArtifactPipelineOptionsForModality(ReconModality::Helical, geom.artifacts, &artErr)) {
            ReconSliceResult r;
            r.errorText = artErr;
            return r;
        }
        ReconGeometry effG = geom;
        resolveEffectiveBhcPolyCoeffs(effG.artifacts.bhc, effG.artifacts.bhc.polyCoeffs);
        const std::vector<float> effAir = buildHelicalStripeAdjustedAirField(info, effG, airField, cancelFlag);
        const HardwareProfile eff = forceCpu_ ? HardwareProfile::CpuOnly : profile;
        return helical::reconstructSingleSlice(
            info.toHelicalScanInfo(), effG.toHelicalParams(), roi.toHelicalRoi(),
            effAir, zMm, eff, cancelFlag, progressCb);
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
        if (!validateArtifactPipelineOptionsForModality(ReconModality::Helical, geom.artifacts, &artErr)) {
            ReconBatchResult r;
            r.errorText = artErr;
            return r;
        }
        ReconGeometry effG = geom;
        resolveEffectiveBhcPolyCoeffs(effG.artifacts.bhc, effG.artifacts.bhc.polyCoeffs);
        const std::vector<float> effAir = buildHelicalStripeAdjustedAirField(info, effG, airField, cancelFlag);
        const HardwareProfile eff = forceCpu_ ? HardwareProfile::CpuOnly : profile;
        helical::HelicalGeometryParams hParams = effG.toHelicalParams();
        if (!hParams.bhcEnabled) {
            double legacyCoeffs[3] = {1.0, 0.0, 0.0};
            resolveLegacyDisabledBhcPolyCoeffs(geom.artifacts.bhc, legacyCoeffs);
            if (std::abs(legacyCoeffs[0] - hParams.bhcPolyCoeffs[0]) > 1e-9 ||
                std::abs(legacyCoeffs[1] - hParams.bhcPolyCoeffs[1]) > 1e-9 ||
                std::abs(legacyCoeffs[2] - hParams.bhcPolyCoeffs[2]) > 1e-9) {
                hParams.hasLegacyDisabledBhcPolyCoeffs = true;
                for (int i = 0; i < 3; ++i) hParams.legacyDisabledBhcPolyCoeffs[i] = legacyCoeffs[i];
            }
        }
        return helical::reconstructVolumeBatch(
            info.toHelicalScanInfo(), hParams, roi.toHelicalRoi(),
            effAir, exportOpts.toHelicalExport(), eff, overrides, cancelFlag, progressCb);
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
    if (modality == ReconModality::ConeBeam ||
        modality == ReconModality::FanBeam ||
        modality == ReconModality::Laminography) {
        if (preferred == ReconBackendKind::NativeKatsevichCuda || preferred == ReconBackendKind::NativeKatsevichCpu) {
            return std::make_unique<UnavailableModalityBackend>(
                QStringLiteral("Unavailable: Native Katsevich backend supports Helical only; select Auto or LEAP for CBCT/Fan/CL."));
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
            QStringLiteral("Unavailable: LEAP helical reconstruction channel is not enabled; use Native Katsevich."));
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

AutoBhcEstimateResult estimateAutoBhcStrength(const ReconDatasetInfo &info,
                                              const ReconGeometry &geom,
                                              const ReconRoiBox &roi,
                                              const std::vector<float> &darkField,
                                              const std::vector<float> &airField,
                                              double zMm,
                                              HardwareProfile profile,
                                              ReconBackendKind preferred,
                                              const std::atomic<bool> *cancelFlag) {
    AutoBhcEstimateResult res;
    if (geom.modality != ReconModality::Helical) {
        const bool forceCpu = (preferred == ReconBackendKind::LeapCpu);
        LeapReconBackend leap(forceCpu);
        if (!leap.estimateAutoBhcStrength(info, geom, roi, darkField, airField, zMm, profile,
                                          &res.bestStrengthPct, res.polyCoeffs,
                                          &res.cuppingBefore, &res.cuppingAfter, cancelFlag, &res.errorText)) {
            return res;
        }
    } else {
        auto be = createReconBackend(ReconModality::Helical, preferred);
        ReconGeometry baseG = geom;
        baseG.artifacts.bhc.enabled = false;
        baseG.artifacts.mar.enabled = false;
        const auto baseSl = be->reconstructSingleSlice(info, baseG, roi, darkField, airField, zMm, profile, cancelFlag, nullptr);
        if (!baseSl.ok) {
            res.errorText = baseSl.errorText;
            return res;
        }
        res.cuppingBefore = evaluateSliceCuppingMetric(baseSl.pixels, baseSl.width, baseSl.height);
        double bestS = 0.0;
        double bestCup = res.cuppingBefore;
        for (double s : {15.0, 30.0, 45.0, 60.0, 75.0, 90.0}) {
            if (cancelFlag && cancelFlag->load()) {
                res.errorText = QStringLiteral("Canceled");
                return res;
            }
            ReconGeometry g = baseG;
            g.artifacts.bhc.enabled = true;
            g.artifacts.bhc.method = BeamHardeningMethod::SingleMaterialPoly;
            g.artifacts.bhc.preset = BhcMaterialPreset::None;
            g.artifacts.bhc.strengthPct = s;
            bhcStrengthToPolyCoeffs(s, g.artifacts.bhc.polyCoeffs);
            const auto sl = be->reconstructSingleSlice(info, g, roi, darkField, airField, zMm, profile, cancelFlag, nullptr);
            if (!sl.ok) continue;
            const double cup = evaluateSliceCuppingMetric(sl.pixels, sl.width, sl.height);
            if (cup < bestCup) {
                bestCup = cup;
                bestS = s;
            }
        }
        res.bestStrengthPct = bestS;
        bhcStrengthToPolyCoeffs(bestS, res.polyCoeffs);
        res.cuppingAfter = bestCup;
    }
    res.ok = true;
    res.summary = QStringLiteral("Auto-BHC: %1% (cupping %2% -> %3%)")
                      .arg(res.bestStrengthPct, 0, 'f', 0)
                      .arg(res.cuppingBefore * 100.0, 0, 'f', 1)
                      .arg(res.cuppingAfter * 100.0, 0, 'f', 1);
    return res;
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
                mods.insert(QStringLiteral("ConeBeam"), QStringLiteral("LEAP (Enabled)"));
                mods.insert(QStringLiteral("Helical"), QStringLiteral("Native Katsevich (Enabled)"));
                mods.insert(QStringLiteral("FanBeam"), QStringLiteral("LEAP (Phase 2 Enabled)"));
                mods.insert(QStringLiteral("Laminography"), QStringLiteral("LEAP FBP-CL / OS-SART+TV (Phase 2 Enabled)"));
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
