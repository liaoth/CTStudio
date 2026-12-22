#pragma once

// Widget-free standard diagnostic snapshot providers for CTStudio offline
// diagnostic bundles (settings-snapshot.json, runtime-state.json,
// storage-health.json, plugins-inventory.json).

#include "diagnostics/DiagnosticRegistry.h"

#include <vector>

namespace ct::acq {
class AcquisitionRuntime;
}

namespace ct::plugins {
class PluginManager;
}

namespace ct::diag {

struct StandardDiagnosticProvidersGuard final {
    std::vector<ScopedDiagnosticProvider> guards;
};

// Registers the 4 standard CTStudio diagnostic providers (settings, runtime,
// storage, plugins) with RAII cleanup when the returned guard is destroyed.
StandardDiagnosticProvidersGuard registerStandardDiagnosticProviders(
    acq::AcquisitionRuntime *runtime,
    plugins::PluginManager *plugins = nullptr);

// Pure builders exposed for direct inspection and deterministic unit tests.
DiagnosticAttachment buildSettingsSnapshotAttachment();
DiagnosticAttachment buildRuntimeStateAttachment(acq::AcquisitionRuntime *runtime);
DiagnosticAttachment buildStorageHealthAttachment(acq::AcquisitionRuntime *runtime);
DiagnosticAttachment buildPluginsInventoryAttachment(plugins::PluginManager *plugins);
DiagnosticAttachment buildGpuCudaInfoAttachment();
DiagnosticAttachment buildBatchSummaryAttachment();

} // namespace ct::diag
