#pragma once

// Dual-engine reconstruction router (CBCT -> LLNL/LEAP GPU/CPU, Helical -> Native Katsevich,
// FanBeam / Laminography -> explicit Unavailable) and diagnostic provider registration.
// Widget-free (Qt6::Core / Qt6::Gui only).

#include "processing/recon/ReconTypes.h"

#include <memory>

namespace ct::recon {

// Resolves and returns the concrete IReconBackend for the given modality & backend preference.
// Unsupported modalities (FanBeam, Laminography) return a backend whose calls explicitly fail
// with Unavailable (never silently falling back to fake success).
std::unique_ptr<IReconBackend> createReconBackend(ReconModality modality,
                                                  ReconBackendKind preferred = ReconBackendKind::Auto);

// Returns human-readable name for a modality / backend.
QString modalityDisplayCode(ReconModality modality);
QString backendDisplayCode(ReconBackendKind backend);

// Registers the unified CT reconstruction diagnostic provider (LEAP version, GPU/CPU capability,
// supported modalities) into ct::diag::DiagnosticRegistry.
void registerReconDiagnosticProvider();

} // namespace ct::recon
