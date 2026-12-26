#include "processing/recon/LeapReconBackend.h"
#include "processing/recon/LeapReconInternal.h"

#include "Logging.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalProjectionCache.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconScheduler.h"

#include <QDir>
#include <QFileInfo>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <new>
#include <vector>

// Include LEAP headers AFTER Qt/STL headers so LEAP math macros cannot collide with Qt templates.
#include "ring_removal.h"
#include "tomographic_models.h"

namespace ct::recon {
namespace detail {

constexpr double kPi = 3.14159265358979323846;

int mapFilterKernelToRampId(FdkFilterKernel kernel) {
    switch (kernel) {
        case FdkFilterKernel::RamLak: return -1;
        case FdkFilterKernel::SheppLogan: return 2;
        case FdkFilterKernel::Cosine: return 1;
        case FdkFilterKernel::Hamming: return -1; // Apodized in frequency domain after ramp prep
        case FdkFilterKernel::Hann: return -1;    // Apodized in frequency domain after ramp prep
    }
    return -1;
}

int mapProjectorModel(ProjectorModel model) {
    switch (model) {
        case ProjectorModel::SeparableFootprint: return parameters::SEPARABLE_FOOTPRINT;
        case ProjectorModel::VoxelDriven: return parameters::VOXEL_DRIVEN;
    }
    return parameters::SEPARABLE_FOOTPRINT;
}

bool configureLeapConeBeam(tomographicModels &tm,
                           const ReconGeometry &geom,
                           int subNumRows,
                           double subCenterRow,
                           int nx,
                           int ny,
                           int nz,
                           double voxW,
                           double voxH,
                           double offsetX,
                           double offsetY,
                           double offsetZ,
                           bool useGpu,
                           int gpuId,
                           QString *error) {
    tm.reset();
    tm.set_log_error();

    const std::vector<double> anglesD = geom.effectiveAnglesDeg();
    if (anglesD.size() < 2) {
        if (error) *error = QStringLiteral("CBCT geometry requires at least 2 projection angles");
        return false;
    }

    // Validate explicit Parker short-scan request if ForceOn
    if (geom.shortScanMode == ShortScanMode::ForceOn && !geom.offsetScan) {
        const double spanDeg = geom.effectiveAngularSpanDeg();
        const double detHalfMm = 0.5 * static_cast<double>(geom.detCols) * geom.pixelWidthMm;
        const double fullFanDeg = 2.0 * std::atan(detHalfMm / std::max(1.0, geom.sddMm)) * 180.0 / kPi;
        if (spanDeg + 1.0 < 180.0 + fullFanDeg * 0.5) {
            if (error) {
                *error = QStringLiteral("Short-scan angular span (%1 deg) is too small for Parker reconstruction")
                             .arg(spanDeg, 0, 'f', 1);
            }
            return false;
        }
    }

    std::vector<float> phis(anglesD.size());
    for (std::size_t i = 0; i < anglesD.size(); ++i) {
        phis[i] = static_cast<float>(anglesD[i]);
    }

    const int numAngles = static_cast<int>(phis.size());
    if (!tm.set_conebeam(numAngles,
                         subNumRows,
                         geom.detCols,
                         static_cast<float>(geom.pixelHeightMm),
                         static_cast<float>(geom.pixelWidthMm),
                         static_cast<float>(subCenterRow),
                         static_cast<float>(geom.uCorPx),
                         phis.data(),
                         static_cast<float>(geom.sodMm),
                         static_cast<float>(geom.sddMm),
                         0.0f,
                         static_cast<float>(geom.detectorTiltDeg),
                         0.0f,
                         0.0f)) {
        if (error) *error = QStringLiteral("LEAP set_conebeam failed for current CBCT parameters");
        return false;
    }

    tm.set_flatDetector();
    tm.set_volumeDimensionOrder(parameters::ZYX);
    if (!tm.set_volume(nx,
                       ny,
                       nz,
                       static_cast<float>(voxW),
                       static_cast<float>(voxH),
                       static_cast<float>(offsetX),
                       static_cast<float>(offsetY),
                       static_cast<float>(offsetZ))) {
        if (error) *error = QStringLiteral("LEAP set_volume failed (%1x%2x%3)").arg(nx).arg(ny).arg(nz);
        return false;
    }

    tm.set_projector(mapProjectorModel(geom.projectorModel));
    tm.set_rampID(mapFilterKernelToRampId(geom.filterKernel));
    // Half-Fan offset-scan smooth weighting + symmetric zero-padding is handled deterministically
    // in executeLeapFbpConfigured() so GPU and CPU match identically for both left and right shifts.
    tm.params.set_offsetScan(false);

    if (useGpu) {
        tm.set_GPU(gpuId);
    } else {
        tm.set_GPU(-1);
    }
    return true;
}

bool executeLeapFbpConfigured(tomographicModels &tm,
                              const ReconGeometry &geom,
                              float *projBuf,
                              float *volBuf,
                              bool useGpu,
                              QString *error) {
    float *activeProj = projBuf;
    std::vector<float> paddedProj;
    if (geom.offsetScan && geom.effectiveAngularSpanDeg() >= 359.0) {
        int newCols = 0;
        double newCenterCol = geom.uCorPx;
        if (prepareOffsetScanPaddedSlab(projBuf, tm.get_numAngles(), tm.get_numRows(), tm.get_numCols(),
                                        geom, &paddedProj, &newCols, &newCenterCol)) {
            tm.params.numCols = newCols;
            tm.params.centerCol = static_cast<float>(newCenterCol);
            tm.params.set_offsetScan(false);
            activeProj = paddedProj.data();
        }
    }
    if (geom.filterKernel == FdkFilterKernel::Hamming || geom.filterKernel == FdkFilterKernel::Hann) {
        applyApodizationWindowToSlab(activeProj, tm.get_numAngles(), tm.get_numRows(), tm.get_numCols(),
                                     geom.filterKernel);
    }
    const bool ok = useGpu ? tm.doFBP(activeProj, volBuf, /*data_on_cpu=*/true)
                           : tm.FBP_cpu(activeProj, volBuf);
    if (!ok && error) {
        *error = QStringLiteral("LEAP FBP execution failed");
    }
    return ok;
}

SliceWindowStats computeSliceWindowStats(const std::vector<float> &pix) {
    SliceWindowStats st;
    if (pix.empty()) return st;

    float lo = 0.0f;
    float hi = 0.0f;
    bool hasFinite = false;
    std::vector<float> sample;
    const std::size_t step = std::max<std::size_t>(1, pix.size() / 262144);
    sample.reserve(pix.size() / step + 1);
    for (std::size_t i = 0; i < pix.size(); ++i) {
        const float v = pix[i];
        if (!std::isfinite(v)) continue;
        if (!hasFinite) {
            lo = hi = v;
            hasFinite = true;
        } else {
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        if (i % step == 0) sample.push_back(v);
    }
    if (!hasFinite || sample.empty()) return st;

    std::sort(sample.begin(), sample.end());
    const std::size_t n = sample.size();
    const auto pct = [&](double q) -> float {
        const std::size_t idx = std::min<std::size_t>(n - 1, static_cast<std::size_t>(q * static_cast<double>(n - 1)));
        return sample[idx];
    };
    st.minVal = lo;
    st.maxVal = hi;
    st.p001Val = pct(0.001);
    st.p01Val = pct(0.01);
    st.p995Val = pct(0.995);
    st.p9995Val = pct(0.9995);
    return st;
}

void computeSliceStats(const std::vector<float> &pix, float *mn, float *mx, float *p01, float *p995) {
    const SliceWindowStats st = computeSliceWindowStats(pix);
    *mn = st.minVal;
    *mx = st.maxVal;
    *p01 = st.p01Val;
    *p995 = st.p995Val;
}

void computeAntiClipping16BitWindow(const std::vector<SliceWindowStats> &probes,
                                    float *outFloatMin,
                                    float *outFloatMax) {
    if (probes.empty()) {
        if (outFloatMin) *outFloatMin = 0.0f;
        if (outFloatMax) *outFloatMax = 0.25f;
        return;
    }
    float gMax = probes[0].maxVal;
    float gP995 = probes[0].p995Val;
    float gP9995 = probes[0].p9995Val;
    for (std::size_t i = 1; i < probes.size(); ++i) {
        gMax = std::max(gMax, probes[i].maxVal);
        gP995 = std::max(gP995, probes[i].p995Val);
        gP9995 = std::max(gP9995, probes[i].p9995Val);
    }

    // Industrial CT 16-bit export maps air (mu <= 0) cleanly to 0 so negative filtering undershoot
    // and air noise do not create a washed-out gray background or dark-moat edge halo.
    const float fMin = 0.0f;

    // Preserve true dense-material peaks across all probed Z slices (preventing 65535 clipping)
    // while capping extreme single-pixel reconstruction corner spikes.
    const float spikeCap = std::max({gP9995 * 2.5f, gP995 * 4.0f, 0.05f});
    const float cappedMax = std::min(gMax * 1.12f, spikeCap);
    const float robustPeak = std::max({gP9995 * 1.25f, cappedMax, gP995 * 1.35f});
    const float fMax = std::max(fMin + 1e-4f, robustPeak);

    if (outFloatMin) *outFloatMin = fMin;
    if (outFloatMax) *outFloatMax = fMax;
}

bool resolveLeapUseGpu(bool forceCpu, HardwareProfile profile, const HardwareCaps &caps, int *gpuIdOut) {
    if (gpuIdOut) *gpuIdOut = -1;
#ifdef CT_LEAP_CUDA
    if (forceCpu || profile == HardwareProfile::CpuOnly || caps.gpus.empty()) {
        return false;
    }
    int bestId = caps.gpus.front().deviceId;
    std::uint64_t bestFree = caps.gpus.front().freeVramBytes;
    for (const auto &g : caps.gpus) {
        if (g.freeVramBytes > bestFree) {
            bestFree = g.freeVramBytes;
            bestId = g.deviceId;
        }
    }
    if (gpuIdOut) *gpuIdOut = bestId;
    return true;
#else
    Q_UNUSED(forceCpu);
    Q_UNUSED(profile);
    Q_UNUSED(caps);
    return false;
#endif
}

} // namespace detail

bool runLeapFastRingRemovalBridge(float *projBlock,
                                  int numViews,
                                  int slabRows,
                                  int detCols,
                                  double strength,
                                  int iterations,
                                  QString *error) {
    if (!projBlock || numViews <= 1 || slabRows <= 0 || detCols < 4) return true;
    const float beta = static_cast<float>(std::clamp(strength, 0.05, 1.0) * 500.0);
    const int nIter = std::clamp(iterations, 5, 60);
    ringRemoval rr;
    if (!rr.execute(projBlock, numViews, slabRows, detCols, 0.01f, beta, nIter, 0.08f, 1)) {
        if (error) *error = QStringLiteral("LEAP ringRemoval::execute failed");
        return false;
    }
    return true;
}

LeapReconBackend::LeapReconBackend(bool forceCpu) : forceCpu_(forceCpu) {}

BackendCapabilities LeapReconBackend::capabilities() const {
    BackendCapabilities c;
#ifdef CT_LEAP_CUDA
    const bool gpuAvail = !forceCpu_;
#else
    const bool gpuAvail = false;
#endif
    c.backendKind = gpuAvail ? ReconBackendKind::LeapCuda : ReconBackendKind::LeapCpu;
    c.name = gpuAvail ? QStringLiteral("LLNL/LEAP (CUDA + CPU)") : QStringLiteral("LLNL/LEAP (CPU/OpenMP)");
    c.supportsConeBeam = true;
    c.supportsHelical = false; // Phase 1 keeps Native Katsevich for Helical; LEAP helical reserved
    c.supportsFanBeam = false;
    c.supportsLaminography = false;
    c.supportsGpu = gpuAvail;
    c.supportsCpu = true;
    c.supportsForwardProject = true;
    c.supportsIterative = false;
    c.engineVersion = QStringLiteral(LEAP_VERSION);
    return c;
}

OrthogonalScoutResult LeapReconBackend::buildOrthogonalScouts(
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    const std::atomic<bool> *cancelFlag) const {
    if (geom.modality != ReconModality::ConeBeam) {
        OrthogonalScoutResult r;
        r.errorText = QStringLiteral("Unavailable: LEAP Phase 1 supports Cone-Beam (CBCT) modality only.");
        return r;
    }
    return buildCbctOrthogonalScouts(info, geom, darkField, airField, cancelFlag);
}

ForwardProjectResult LeapReconBackend::forwardProjectVolume(
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &volumeZyx,
    HardwareProfile profile,
    const std::atomic<bool> *cancelFlag) const {
    ForwardProjectResult out;
    const auto t0 = std::chrono::steady_clock::now();
    if (geom.modality != ReconModality::ConeBeam) {
        out.errorText = QStringLiteral("Unavailable: LEAP forward projection currently enabled for Cone-Beam only.");
        return out;
    }
    if (cancelFlag && cancelFlag->load()) {
        out.errorText = QStringLiteral("Canceled");
        return out;
    }

    const int nx = roi.nx(geom.voxelWidthMm);
    const int ny = roi.ny(geom.voxelWidthMm);
    const int nz = roi.nz(geom.voxelHeightMm);
    const std::size_t expectedVox =
        static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny) * static_cast<std::size_t>(nz);
    if (nx <= 0 || ny <= 0 || nz <= 0 || volumeZyx.size() != expectedVox) {
        out.errorText = QStringLiteral("Volume buffer size mismatch: expected %1 (%2x%3x%4), got %5")
                            .arg(expectedVox).arg(nx).arg(ny).arg(nz).arg(volumeZyx.size());
        return out;
    }

    const HardwareCaps caps = probeUnifiedHardwareCaps();
    int gpuId = -1;
    const bool useGpu = detail::resolveLeapUseGpu(forceCpu_, profile, caps, &gpuId);

    try {
        tomographicModels tm;
        if (!detail::configureLeapConeBeam(tm, geom, geom.detRows, geom.vCenterPx,
                                           nx, ny, nz, geom.voxelWidthMm, geom.voxelHeightMm,
                                           roi.centerXMm(), roi.centerYMm(), roi.centerZMm(),
                                           useGpu, gpuId, &out.errorText)) {
            return out;
        }
        const int numAngles = tm.get_numAngles();
        out.numAngles = numAngles;
        out.detRows = geom.detRows;
        out.detCols = geom.detCols;
        out.projections.assign(
            static_cast<std::size_t>(numAngles) * static_cast<std::size_t>(geom.detRows) *
                static_cast<std::size_t>(geom.detCols),
            0.0f);

        std::vector<float> volCopy = volumeZyx;
        // Note: upstream LEAP tomographicModels::project_multiGPU() omits a `whichGPU < 0`
        // guard in CUDA builds; invoking `projectors::project(..., true)` directly when
        // `!useGpu` dispatches cleanly to CPUproject_SF_* without patching upstream LEAP.
        bool ok = false;
        if (useGpu) {
            ok = tm.project(out.projections.data(), volCopy.data(), /*data_on_cpu=*/true);
        } else {
            projectors cpuProj;
            ok = cpuProj.project(out.projections.data(), volCopy.data(), &tm.params,
                                 /*data_on_cpu=*/true);
        }
        if (!ok) {
            out.errorText = QStringLiteral("LEAP forward projection failed");
            return out;
        }
        out.ok = true;
        out.backendUsed = useGpu ? QStringLiteral("LEAP CUDA (GPU%1)").arg(gpuId) : QStringLiteral("LEAP CPU");
        out.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    } catch (const std::bad_alloc &) {
        out.errorText = QStringLiteral("Out of host memory during LEAP forward projection");
    }
    return out;
}

bool LeapReconBackend::reconstructVolumeFromProjections(
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &projections,
    HardwareProfile profile,
    std::vector<float> *outVolumeZyx,
    QString *backendUsedOut,
    QString *error) const {
    if (!outVolumeZyx) return false;
    if (geom.modality != ReconModality::ConeBeam) {
        if (error) *error = QStringLiteral("Unavailable: LEAP Phase 1 supports Cone-Beam (CBCT) only.");
        return false;
    }
    if (!validateArtifactPipelineOptions(geom.artifacts, error)) return false;

    const int nx = roi.nx(geom.voxelWidthMm);
    const int ny = roi.ny(geom.voxelWidthMm);
    const int nz = roi.nz(geom.voxelHeightMm);
    const int numAngles = static_cast<int>(geom.effectiveAnglesDeg().size());
    const std::size_t expectedProj = static_cast<std::size_t>(numAngles) *
                                     static_cast<std::size_t>(geom.detRows) *
                                     static_cast<std::size_t>(geom.detCols);
    if (projections.size() != expectedProj) {
        if (error) {
            *error = QStringLiteral("Projection buffer size mismatch: expected %1, got %2")
                         .arg(expectedProj).arg(projections.size());
        }
        return false;
    }

    const HardwareCaps caps = probeUnifiedHardwareCaps();
    int gpuId = -1;
    const bool useGpu = detail::resolveLeapUseGpu(forceCpu_, profile, caps, &gpuId);

    try {
        std::vector<float> workProj = projections;
        if (!applyRingRemovalToSlab(workProj.data(), numAngles, geom.detRows, geom.detCols,
                                    geom.artifacts.ring, error)) {
            return false;
        }
        if (!applyBeamHardeningToSlab(workProj.data(), numAngles, geom.detRows, geom.detCols,
                                      geom.artifacts.bhc, error)) {
            return false;
        }

        tomographicModels tm;
        if (!detail::configureLeapConeBeam(tm, geom, geom.detRows, geom.vCenterPx,
                                           nx, ny, nz, geom.voxelWidthMm, geom.voxelHeightMm,
                                           roi.centerXMm(), roi.centerYMm(), roi.centerZMm(),
                                           useGpu, gpuId, error)) {
            return false;
        }

        outVolumeZyx->assign(
            static_cast<std::size_t>(nz) * static_cast<std::size_t>(ny) * static_cast<std::size_t>(nx), 0.0f);
        if (!detail::executeLeapFbpConfigured(tm, geom, workProj.data(), outVolumeZyx->data(), useGpu, error)) {
            return false;
        }
        if (backendUsedOut) {
            *backendUsedOut = useGpu ? QStringLiteral("LEAP CUDA (GPU%1)").arg(gpuId) : QStringLiteral("LEAP CPU");
        }
        return true;
    } catch (const std::bad_alloc &) {
        if (error) *error = QStringLiteral("Out of host memory during LEAP CBCT reconstruction");
        return false;
    }
}

ReconSliceResult LeapReconBackend::reconstructSliceFromProjections(
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &projections,
    double zMm,
    HardwareProfile profile,
    const std::atomic<bool> *cancelFlag) const {
    ReconSliceResult res;
    res.zMm = zMm;
    res.uCorPx = geom.uCorPx;
    const auto t0 = std::chrono::steady_clock::now();
    if (cancelFlag && cancelFlag->load()) {
        res.errorText = QStringLiteral("Canceled");
        return res;
    }
    ReconRoiBox singleRoi = roi;
    singleRoi.zMinMm = zMm - 0.5 * geom.voxelHeightMm;
    singleRoi.zMaxMm = zMm + 0.5 * geom.voxelHeightMm;
    std::vector<float> vol;
    if (!reconstructVolumeFromProjections(geom, singleRoi, projections, profile, &vol,
                                          &res.backendUsed, &res.errorText)) {
        return res;
    }
    res.width = singleRoi.nx(geom.voxelWidthMm);
    res.height = singleRoi.ny(geom.voxelWidthMm);
    const std::size_t sliceCount = static_cast<std::size_t>(res.width) * static_cast<std::size_t>(res.height);
    if (vol.size() < sliceCount) {
        res.errorText = QStringLiteral("Unexpected slice buffer size");
        return res;
    }
    res.pixels.assign(vol.begin(), vol.begin() + static_cast<std::ptrdiff_t>(sliceCount));
    detail::computeSliceStats(res.pixels, &res.minVal, &res.maxVal, &res.p01Val, &res.p995Val);
    res.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    res.ok = true;
    return res;
}

ReconSliceResult LeapReconBackend::reconstructSingleSlice(
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    double zMm,
    HardwareProfile profile,
    const std::atomic<bool> *cancelFlag,
    const ProgressCallback &progressCb) const {
    ReconSliceResult res;
    res.zMm = zMm;
    res.uCorPx = geom.uCorPx;
    const auto t0 = std::chrono::steady_clock::now();

    if (geom.modality != ReconModality::ConeBeam) {
        res.errorText = QStringLiteral("Unavailable: LEAP Phase 1 supports Cone-Beam (CBCT) modality only.");
        return res;
    }
    if (!info.valid || info.framePaths.isEmpty()) {
        res.errorText = QStringLiteral("Invalid CBCT dataset");
        return res;
    }
    if (!validateDarkFlatFields(geom, darkField, airField, &res.errorText) ||
        !validateArtifactPipelineOptions(geom.artifacts, &res.errorText)) {
        return res;
    }

    const int nx = roi.nx(geom.voxelWidthMm);
    const int ny = roi.ny(geom.voxelWidthMm);
    const int numAngles = std::min(geom.totalFrames, static_cast<int>(info.framePaths.size()));
    ReconGeometry effGeom = geom;
    effGeom.totalFrames = numAngles;
    if (static_cast<int>(effGeom.anglesDeg.size()) > numAngles) {
        effGeom.anglesDeg.resize(static_cast<std::size_t>(numAngles));
    }
    const HardwareCaps caps = probeUnifiedHardwareCaps();
    int gpuId = -1;
    const bool useGpu = detail::resolveLeapUseGpu(forceCpu_, profile, caps, &gpuId);

    try {
        // Determine exact detector row range needed for this single Z slice using LEAP geometry.
        tomographicModels probeTm;
        if (!detail::configureLeapConeBeam(probeTm, effGeom, effGeom.detRows, effGeom.vCenterPx,
                                           nx, ny, 1, effGeom.voxelWidthMm, effGeom.voxelHeightMm,
                                           roi.centerXMm(), roi.centerYMm(), zMm,
                                           useGpu, gpuId, &res.errorText)) {
            return res;
        }
        probeTm.params.set_offsetScan(effGeom.offsetScan);
        int rowsNeeded[2] = {0, effGeom.detRows - 1};
        if (probeTm.params.rowRangeNeededForBackprojection(0, 0, rowsNeeded)) {
            rowsNeeded[0] = std::clamp(rowsNeeded[0] - 4, 0, effGeom.detRows - 1);
            rowsNeeded[1] = std::clamp(rowsNeeded[1] + 4, rowsNeeded[0], effGeom.detRows - 1);
        }
        const int subRows = rowsNeeded[1] - rowsNeeded[0] + 1;
        const double subCenterRow = effGeom.vCenterPx - static_cast<double>(rowsNeeded[0]);

        std::vector<int> indices(static_cast<std::size_t>(numAngles));
        for (int i = 0; i < numAngles; ++i) indices[static_cast<std::size_t>(i)] = i;

        const auto sched = computeUnifiedHardwareSchedule(caps, effGeom, roi, profile);
        const int winSize = std::max(2, sched.prefetchQueueDepth);
        const int readers = std::clamp(sched.ioReaderThreads, 1, winSize);
        helical::ParallelProjectionStream stream(
            info.toHelicalScanInfo(), effGeom.toHelicalParams(), indices,
            /*binFactor=*/1, profile, /*populateCache=*/false,
            cancelFlag, /*forceExactFloat32Cache=*/true,
            sched.batchProjCacheBudgetBytes, readers, winSize);

        std::vector<float> projSlab(
            static_cast<std::size_t>(numAngles) * static_cast<std::size_t>(subRows) *
                static_cast<std::size_t>(effGeom.detCols),
            0.0f);
        const std::size_t viewStride =
            static_cast<std::size_t>(subRows) * static_cast<std::size_t>(effGeom.detCols);
        const float *darkPtr = darkField.empty() ? nullptr : darkField.data();

        for (int i = 0; i < numAngles; ++i) {
            if (cancelFlag && cancelFlag->load()) {
                res.errorText = QStringLiteral("Canceled");
                return res;
            }
            std::shared_ptr<const std::vector<float>> fp;
            QString ioErr;
            if (!stream.next(static_cast<std::size_t>(i), &fp, &ioErr) || !fp) {
                res.errorText = ioErr.isEmpty() ? QStringLiteral("Failed to load projection %1").arg(i) : ioErr;
                return res;
            }
            convertRawFrameToAttenuationSlab(fp->data(), darkPtr, airField.data(),
                                             effGeom.detRows, effGeom.detCols, rowsNeeded[0], rowsNeeded[1],
                                             effGeom.verticalFlip, effGeom.darkFlat.perViewAirDriftNorm,
                                             effGeom.darkFlat.airBorderWidthPx,
                                             projSlab.data() + static_cast<std::size_t>(i) * viewStride);
            if (progressCb && (i % 64 == 0 || i + 1 == numAngles)) {
                ReconProgress p;
                p.currentView = i + 1;
                p.slabViews = numAngles;
                p.stageText = QStringLiteral("Loading CBCT views (%1/%2)").arg(i + 1).arg(numAngles);
                progressCb(p);
            }
        }

        if (!applyRingRemovalToSlab(projSlab.data(), numAngles, subRows, effGeom.detCols,
                                    effGeom.artifacts.ring, &res.errorText) ||
            !applyBeamHardeningToSlab(projSlab.data(), numAngles, subRows, effGeom.detCols,
                                      effGeom.artifacts.bhc, &res.errorText)) {
            return res;
        }

        tomographicModels tm;
        if (!detail::configureLeapConeBeam(tm, effGeom, subRows, subCenterRow,
                                           nx, ny, 1, effGeom.voxelWidthMm, effGeom.voxelHeightMm,
                                           roi.centerXMm(), roi.centerYMm(), zMm,
                                           useGpu, gpuId, &res.errorText)) {
            return res;
        }

        res.pixels.assign(static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny), 0.0f);
        if (!detail::executeLeapFbpConfigured(tm, effGeom, projSlab.data(), res.pixels.data(), useGpu, &res.errorText)) {
            return res;
        }

        res.width = nx;
        res.height = ny;
        detail::computeSliceStats(res.pixels, &res.minVal, &res.maxVal, &res.p01Val, &res.p995Val);
        res.backendUsed = useGpu ? QStringLiteral("LEAP CUDA (GPU%1)").arg(gpuId) : QStringLiteral("LEAP CPU");
        res.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        res.ok = true;
    } catch (const std::bad_alloc &) {
        res.errorText = QStringLiteral("Out of host memory during single-slice CBCT reconstruction");
    }
    return res;
}

} // namespace ct::recon
