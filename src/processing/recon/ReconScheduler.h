#pragma once

// Widget-free unified hardware scheduling for both CBCT (LEAP) and Helical (Katsevich).
// Accounts for OutputBitDepth, LEAP projection/volume working buffers, write buffers,
// prefetch queues, and low-RAM memoryInsufficient fail-fast guards.

#include "processing/recon/ReconTypes.h"

namespace ct::recon {

HardwareCaps probeUnifiedHardwareCaps();

HardwareSchedule computeUnifiedHardwareSchedule(const HardwareCaps &caps,
                                                const ReconGeometry &geom,
                                                const ReconRoiBox &roi,
                                                HardwareProfile profile,
                                                const HardwareOverrides &overrides = {},
                                                OutputBitDepth bitDepth = OutputBitDepth::UInt16,
                                                ReconBackendKind requestedBackend = ReconBackendKind::Auto);

} // namespace ct::recon
