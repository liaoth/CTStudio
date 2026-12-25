#pragma once

// Hardware capability probing & dynamic VRAM/RAM/CPU scheduler for helical CT.
// Widget-free (Qt6::Core only).

#include "processing/helical/HelicalTypes.h"

namespace ct::helical {

// Probes live CUDA GPUs, system RAM, and logical CPU cores.
HardwareCaps probeHardwareCaps();

// Computes optimal dynamic schedule for given reconstruction volume & detector size.
HardwareSchedule computeHardwareSchedule(const HardwareCaps &caps,
                                         const HelicalGeometryParams &geom,
                                         const HelicalRoiBox &roi,
                                         HardwareProfile profile,
                                         const HardwareOverrides &overrides = {});

} // namespace ct::helical
