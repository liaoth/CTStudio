#pragma once

// Unified CT reconstruction router (CBCT / FanBeam / Laminography -> LLNL/LEAP GPU/CPU,
// Helical -> Native Katsevich), Auto-BHC optimizer, and diagnostic provider registration.
// Widget-free (Qt6::Core / Qt6::Gui only).

#include "processing/recon/ReconTypes.h"

#include <atomic>
#include <memory>
#include <vector>

namespace ct::recon {

struct AutoBhcEstimateResult {
    bool ok = false;
    double bestStrengthPct = 0.0;
    double polyCoeffs[3] = {1.0, 0.0, 0.0};
    double cuppingBefore = 0.0;
    double cuppingAfter = 0.0;
    QString summary;
    QString errorText;
};

// Resolves and returns the concrete IReconBackend for the given modality & backend preference.
std::unique_ptr<IReconBackend> createReconBackend(ReconModality modality,
                                                  ReconBackendKind preferred = ReconBackendKind::Auto);

// Evaluates radial cupping across candidate BHC strengths at `zMm` and returns the optimal
// 0..100% strength & monotonic polynomial coefficients (works across CBCT, Fan, CL, and Helical).
AutoBhcEstimateResult estimateAutoBhcStrength(const ReconDatasetInfo &info,
                                              const ReconGeometry &geom,
                                              const ReconRoiBox &roi,
                                              const std::vector<float> &darkField,
                                              const std::vector<float> &airField,
                                              double zMm,
                                              HardwareProfile profile,
                                              ReconBackendKind preferred = ReconBackendKind::Auto,
                                              const std::atomic<bool> *cancelFlag = nullptr);

// Returns human-readable name for a modality / backend.
QString modalityDisplayCode(ReconModality modality);
QString backendDisplayCode(ReconBackendKind backend);

// Registers the unified CT reconstruction diagnostic provider (LEAP version, GPU/CPU capability,
// supported modalities) into ct::diag::DiagnosticRegistry.
void registerReconDiagnosticProvider();

} // namespace ct::recon
