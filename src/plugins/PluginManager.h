#pragma once

// Widget-free CTStudio pure-C-ABI plugin host manager.
// Scans plugin manifests, verifies ABI compatibility, x64 architecture,
// optional allowlist & SHA-256 checksums, enforces RBAC Admin-only enable/disable,
// and bridges loaded plugins into ImageFilterRegistry and DeviceManager.

#include <QString>
#include <QStringList>

#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>

namespace ct::acq {
class AlarmAuditService;
class DeviceManager;
}

namespace ct::security {
class UserAuthService;
}

namespace ct::plugins {

enum class PluginState {
    Loaded = 0,
    DisabledByAdmin,
    BlockedByAllowlist,
    RejectedSignature,
    RejectedAbiMismatch,
    LoadFailed,
    Faulted
};

QString pluginStateLabel(PluginState state);

struct PluginRecord {
    QString id;
    QString name;
    QString version;
    QString vendor;
    QString kind; // "algorithm" or "detector"
    QString description;
    QString manifestPath;
    QString libraryPath;
    QString expectedSha256;
    QString actualSha256;
    int abiMajor = 0;
    int abiMinor = 0;
    PluginState state = PluginState::LoadFailed;
    bool loaded = false;
    bool disabledInSettings = false;
    QString message;
};

struct PluginHostConfig {
    std::vector<std::filesystem::path> directories;
    QStringList disabledIds;
    bool enforceAllowlist = false;
    QStringList allowedIds;
    bool requireSha256 = false;
};

class PluginManager final {
public:
    static PluginManager &instance();

    PluginManager();
    ~PluginManager();

    PluginManager(const PluginManager &) = delete;
    PluginManager &operator=(const PluginManager &) = delete;

    void scanAndLoad(const PluginHostConfig &config,
                     ct::acq::DeviceManager *devices = nullptr,
                     ct::acq::AlarmAuditService *alarms = nullptr);
    void unloadAll(ct::acq::DeviceManager *devices = nullptr);

    std::vector<PluginRecord> records() const;
    PluginRecord record(const QString &pluginId) const;
    PluginHostConfig lastConfig() const;

    // RBAC-gated enable/disable mutation (Admin only: Permission::ManagePlugins).
    // Persists AppSettings::disabledPluginIds() and sets restartRequired() = true.
    bool setPluginEnabled(const QString &pluginId,
                          bool enabled,
                          ct::security::UserAuthService *auth,
                          ct::acq::AlarmAuditService *alarms = nullptr,
                          QString *error = nullptr);

    bool restartRequired() const noexcept { return restartRequired_; }
    void clearRestartRequired() noexcept { restartRequired_ = false; }

    void markPluginFaulted(const QString &pluginId, const QString &reason);

private:
    struct LoadedModule;

    mutable std::mutex mutex_;
    std::vector<PluginRecord> records_;
    std::vector<std::unique_ptr<LoadedModule>> modules_;
    PluginHostConfig lastConfig_;
    ct::acq::DeviceManager *boundDevices_ = nullptr;
    ct::acq::AlarmAuditService *boundAlarms_ = nullptr;
    bool restartRequired_ = false;
};

} // namespace ct::plugins
