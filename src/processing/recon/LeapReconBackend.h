#pragma once

// LLNL/LEAP (MIT) CBCT reconstruction adapter implementing IReconBackend.
// Strictly hides all LEAP headers inside LeapReconBackend.cpp / LeapCorCalibrator.cpp.
// Widget-free (Qt6::Core / Qt6::Gui only).

#include "processing/recon/ReconTypes.h"

namespace ct::recon {

class LeapReconBackend final : public IReconBackend {
public:
    explicit LeapReconBackend(bool forceCpu = false);
    ~LeapReconBackend() override = default;

    BackendCapabilities capabilities() const override;

    OrthogonalScoutResult buildOrthogonalScouts(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const std::vector<float> &darkField,
        const std::vector<float> &airField,
        const std::atomic<bool> *cancelFlag = nullptr) const override;

    CorSearchResult calibrateCor(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &darkField,
        const std::vector<float> &airField,
        const CorSearchOptions &opts,
        HardwareProfile profile,
        const std::atomic<bool> *cancelFlag = nullptr,
        const ProgressCallback &progressCb = nullptr) const override;

    ReconSliceResult reconstructSingleSlice(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &darkField,
        const std::vector<float> &airField,
        double zMm,
        HardwareProfile profile,
        const std::atomic<bool> *cancelFlag = nullptr,
        const ProgressCallback &progressCb = nullptr) const override;

    ReconBatchResult reconstructVolumeBatch(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &darkField,
        const std::vector<float> &airField,
        const ReconExportOptions &exportOpts,
        HardwareProfile profile,
        const HardwareOverrides &overrides = {},
        const std::atomic<bool> *cancelFlag = nullptr,
        const ProgressCallback &progressCb = nullptr) const override;

    ForwardProjectResult forwardProjectVolume(
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &volumeZyx,
        HardwareProfile profile,
        const std::atomic<bool> *cancelFlag = nullptr) const override;

    // Direct in-memory CBCT FDK reconstruction from pre-computed line-integral projections
    // [numAngles * detRows * detCols]. Useful for closed-loop phantom tests and Phase 2 MAR/iBHC.
    ReconSliceResult reconstructSliceFromProjections(
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &projections,
        double zMm,
        HardwareProfile profile,
        const std::atomic<bool> *cancelFlag = nullptr) const;

    bool reconstructVolumeFromProjections(
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &projections,
        HardwareProfile profile,
        std::vector<float> *outVolumeZyx,
        QString *backendUsedOut = nullptr,
        QString *error = nullptr) const;

    // Fast in-memory Auto-BHC optimizer: loads the target Z slab once, sweeps cupping strengths
    // 0..95%, and returns the optimal strengthPct and polynomial coefficients.
    bool estimateAutoBhcStrength(
        const ReconDatasetInfo &info,
        const ReconGeometry &geom,
        const ReconRoiBox &roi,
        const std::vector<float> &darkField,
        const std::vector<float> &airField,
        double zMm,
        HardwareProfile profile,
        double *bestStrengthPctOut,
        double outPolyCoeffs[3],
        double *cuppingBeforeOut,
        double *cuppingAfterOut,
        const std::atomic<bool> *cancelFlag = nullptr,
        QString *error = nullptr) const;

private:
    bool forceCpu_ = false;
};

} // namespace ct::recon
