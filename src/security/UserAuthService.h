#pragma once

#include "../acquisition/DomainTypes.h"

#include <QByteArray>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ct::security {

enum class Permission {
    ViewImages,
    RunApprovedRecipe,
    BasicMeasure,
    EditHardwareParams,
    RunCalibration,
    EditRecipes,
    AdvancedImageProcessing,
    ManagePlugins,
    ManageSecurityPolicy,
    ManageUsers,
    ExportAuditLogs
};

inline const char *permissionName(Permission perm) noexcept {
    switch (perm) {
    case Permission::ViewImages: return "ViewImages";
    case Permission::RunApprovedRecipe: return "RunApprovedRecipe";
    case Permission::BasicMeasure: return "BasicMeasure";
    case Permission::EditHardwareParams: return "EditHardwareParams";
    case Permission::RunCalibration: return "RunCalibration";
    case Permission::EditRecipes: return "EditRecipes";
    case Permission::AdvancedImageProcessing: return "AdvancedImageProcessing";
    case Permission::ManagePlugins: return "ManagePlugins";
    case Permission::ManageSecurityPolicy: return "ManageSecurityPolicy";
    case Permission::ManageUsers: return "ManageUsers";
    case Permission::ExportAuditLogs: return "ExportAuditLogs";
    }
    return "Unknown";
}

struct UserAccountInfo {
    std::string userId;
    std::string displayName;
    acq::UserRole role = acq::UserRole::Operator;
    bool enabled = true;
    bool mustChangePassword = false;
    int failedAttempts = 0;
    std::int64_t lockedUntilEpochMs = 0;
};

struct SecurityPolicy {
    int maxFailedAttempts = 5;
    int lockoutSeconds = 300;
    int idleTimeoutSeconds = 900; // 0 disables automatic idle lock
};

struct AuthResult {
    bool ok = false;
    bool mustChangePassword = false;
    bool lockedOut = false;
    int remainingLockSeconds = 0;
    std::string errorMessage;
};

// Widget-free RBAC authentication, PBKDF2-SHA256 credential store, lockout,
// idle session locking, and admin account management service.
class UserAuthService final {
public:
    explicit UserAuthService(std::filesystem::path storePath = {},
                             std::function<std::int64_t()> clockMsFn = {},
                             int kdfIterations = 100000);
    ~UserAuthService();

    static bool roleHasPermission(acq::UserRole role, Permission perm) noexcept;
    static QByteArray pbkdf2Sha256(const QByteArray &password,
                                   const QByteArray &salt,
                                   int iterations = 100000,
                                   int derivedBytes = 32);

    // Session & authentication
    AuthResult authenticate(const std::string &userId, const std::string &password);
    AuthResult unlockSession(const std::string &password);
    AuthResult changePassword(const std::string &userId,
                              const std::string &oldPassword,
                              const std::string &newPassword);
    void cancelPendingPasswordChange();
    std::string pendingPasswordChangeUserId() const;
    void requireEngineeringAccounts();
    void logout();
    void lockSession();
    // Apply operator-configured default startup role (Operator / Engineer / Admin)
    // once at application launch while preserving manual lock & idle timeout policies.
    bool applyStartupDefaultRole(acq::UserRole role, std::string *error = nullptr);
    void notifyActivity();
    bool checkIdleTimeout();

    bool isStoreAvailable() const;
    std::string storeError() const;
    std::string provisionRecoveryKey(std::string *error = nullptr);
    bool resetCorruptedStoreForRecovery(const std::string &reason,
                                        const std::string &recoveryKey,
                                        std::string *error = nullptr);
    void setRecoveryAuditWriteFailureForTest(bool fail);

    std::string currentUserId() const;
    acq::UserRole currentRole() const;
    bool isLocked() const;
    bool mustChangePassword() const;
    bool hasPermission(Permission perm) const;

    // Security policy (mutations require ManageSecurityPolicy)
    SecurityPolicy securityPolicy() const;
    bool setSecurityPolicy(const SecurityPolicy &policy, std::string *error = nullptr);

    // User directory (mutations require ManageUsers)
    std::vector<UserAccountInfo> users() const;
    bool createUser(const std::string &userId,
                    const std::string &displayName,
                    const std::string &initialPassword,
                    acq::UserRole role,
                    bool mustChangePassword = true,
                    std::string *error = nullptr);
    bool setUserRole(const std::string &userId,
                     acq::UserRole role,
                     std::string *error = nullptr);
    bool setUserEnabled(const std::string &userId,
                        bool enabled,
                        std::string *error = nullptr);
    bool resetUserPassword(const std::string &userId,
                           const std::string &newPassword,
                           bool mustChangeOnLogin = true,
                           std::string *error = nullptr);
    bool deleteUser(const std::string &userId, std::string *error = nullptr);

    std::filesystem::path storePath() const;
    void setSessionChangeCallback(std::function<void()> cb);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::security
