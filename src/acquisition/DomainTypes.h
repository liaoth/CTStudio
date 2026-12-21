#pragma once

// Compatibility umbrella header aggregating the acquisition domain sub-headers.
// New code should prefer including only the focused domain header it needs:
//   - AcquisitionErrors.h : IDs, errors, commands, leases, state machines, roles
//   - DeviceTypes.h       : source & detector capabilities and snapshots
//   - MotionTypes.h       : motion axes, PLC safety, collimator, filter, interlock
//   - SampleFrameTypes.h  : ImageFrame, LineBlock, timing, and sample association
//   - ScanRecipeTypes.h   : geometry, calibration, pair profile, ScanRecipe, RunSummary
//   - AuditTypes.h        : AlarmRecord and AuditRecord

#include "AcquisitionErrors.h"
#include "AuditTypes.h"
#include "DeviceTypes.h"
#include "MotionTypes.h"
#include "SampleFrameTypes.h"
#include "ScanRecipeTypes.h"
