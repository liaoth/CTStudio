#pragma once

#include "diagnostics/DiagnosticRegistry.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <filesystem>
#include <vector>

namespace ct::acq {
class AlarmAuditService;
}

namespace ct::diag {

struct CrashConfig {
    std::filesystem::path dumpDirectory;
    QString appVersion;
    int maxRetainedDumps = 10;
};

struct DiagnosticBundleOptions {
    std::filesystem::path outputZipPath;
    std::filesystem::path logDirectory;
    std::filesystem::path crashDumpDirectory;
    QString appVersion;
    QString extraSettingsSummary;
    QString systemStateJson;
    const acq::AlarmAuditService *alarmAudit = nullptr;
    bool includeRegisteredProviders = true;
    std::vector<DiagnosticAttachment> extraAttachments;
};

struct DiagnosticBundleResult {
    bool ok = false;
    QString error;
    QStringList includedEntries;
};

// Installs the process-wide unhandled exception handler (Windows Minidump)
// and prunes old .dmp files beyond maxRetainedDumps.
void installCrashHandler(const CrashConfig &config);

// Returns the configured crash dump directory (or empty if not installed).
std::filesystem::path crashDumpDirectory();

// Lists recent .dmp filenames (sorted newest-first) in dir.
QStringList recentCrashDumps(const std::filesystem::path &dir, int maxCount = 5);

// Exports a redacted offline diagnostic .zip archive containing:
//   - system-info.json
//   - alarms-and-audit.json (when alarmAudit is provided)
//   - registered DiagnosticRegistry provider snapshots (e.g. settings-snapshot.json,
//     runtime-state.json, storage-health.json, plugins-inventory.json)
//   - logs/CTStudio.log*.txt (sensitive tokens & home paths redacted)
//   - crashes/manifest.json + up to 5 latest crashes/*.dmp
// Strictly excludes raw CT images, users.json, password hashes, and credentials.
DiagnosticBundleResult exportDiagnosticBundle(const DiagnosticBundleOptions &opts);

// Reads and lists entries in a ZIP archive (and optionally inflates one entry for verification).
bool inspectZipArchive(const std::filesystem::path &zipPath,
                       QStringList *entryNames,
                       const QString &extractEntry = {},
                       QByteArray *extractedBytes = nullptr,
                       QString *error = nullptr);

} // namespace ct::diag
