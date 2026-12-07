#include "UserAuthService.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QStandardPaths>
#include <QString>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>

namespace ct::security {
namespace {

constexpr int kFormatVersion = 1;
constexpr int kMinIterations = 1000;
constexpr int kSaltBytes = 16;
constexpr int kDerivedBytes = 32;

std::int64_t systemClockNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string roleToJson(acq::UserRole role) {
    switch (role) {
    case acq::UserRole::Operator: return "Operator";
    case acq::UserRole::MaintenanceEngineer: return "Engineer";
    case acq::UserRole::Admin: return "Admin";
    }
    return "Operator";
}

acq::UserRole roleFromJson(const QString &s) {
    if (s == QStringLiteral("Admin")) return acq::UserRole::Admin;
    if (s == QStringLiteral("Engineer") || s == QStringLiteral("MaintenanceEngineer")) {
        return acq::UserRole::MaintenanceEngineer;
    }
    return acq::UserRole::Operator;
}

bool constantTimeEquals(const QByteArray &a, const QByteArray &b) {
    if (a.size() != b.size() || a.isEmpty()) return false;
    unsigned char diff = 0;
    for (qsizetype i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

QByteArray generateSalt() {
    QByteArray salt(kSaltBytes, Qt::Uninitialized);
    auto *rng = QRandomGenerator::system();
    for (int i = 0; i < kSaltBytes; i += 4) {
        const quint32 word = rng->generate();
        const int chunk = std::min(4, kSaltBytes - i);
        std::memcpy(salt.data() + i, &word, static_cast<std::size_t>(chunk));
    }
    return salt;
}

struct StoredAccount {
    std::string userId;
    std::string displayName;
    acq::UserRole role = acq::UserRole::Operator;
    bool enabled = true;
    bool mustChangePassword = false;
    int iterations = 100000;
    QByteArray salt;
    QByteArray hash;
    int failedAttempts = 0;
    std::int64_t lockedUntilEpochMs = 0;

    UserAccountInfo toPublic() const {
        UserAccountInfo info;
        info.userId = userId;
        info.displayName = displayName;
        info.role = role;
        info.enabled = enabled;
        info.mustChangePassword = mustChangePassword;
        info.failedAttempts = failedAttempts;
        info.lockedUntilEpochMs = lockedUntilEpochMs;
        return info;
    }
};

std::filesystem::path defaultStoreLocation() {
    QString base = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (base.isEmpty()) {
        base = QDir::tempPath() + QStringLiteral("/CTStudio");
    }
    return std::filesystem::path(
               (base + QStringLiteral("/security/users.json")).toStdWString());
}

} // namespace

struct UserAuthService::Impl {
    std::filesystem::path storePath;
    std::function<std::int64_t()> clockMsFn;
    int kdfIterations = 100000;

    mutable std::mutex mutex;
    bool loaded = false;
    SecurityPolicy policy;
    std::vector<StoredAccount> accounts;

    std::string sessionUserId = "operator";
    acq::UserRole sessionRole = acq::UserRole::Operator;
    bool sessionLocked = false;
    bool sessionMustChange = false;
    std::int64_t lastActivityMs = 0;
    std::function<void()> onChange;

    std::int64_t nowMs() const {
        return clockMsFn ? clockMsFn() : systemClockNowMs();
    }

    StoredAccount *findMutable(const std::string &id) {
        for (auto &acc : accounts) {
            if (acc.userId == id) return &acc;
        }
        return nullptr;
    }

    const StoredAccount *findConst(const std::string &id) const {
        for (const auto &acc : accounts) {
            if (acc.userId == id) return &acc;
        }
        return nullptr;
    }

    int countActiveAdmins(const std::string &excludingId = {}) const {
        int count = 0;
        for (const auto &acc : accounts) {
            if (acc.userId == excludingId) continue;
            if (acc.enabled && acc.role == acq::UserRole::Admin) ++count;
        }
        return count;
    }

    bool currentHasPermissionLocked(Permission perm) const {
        if (sessionLocked) return false;
        return UserAuthService::roleHasPermission(sessionRole, perm);
    }

    bool saveLocked(std::string *error = nullptr) const {
        if (storePath.empty()) return true;
        const QString qPath = QString::fromStdWString(storePath.wstring());
        const QFileInfo fi(qPath);
        QDir().mkpath(fi.absolutePath());

        QJsonObject root;
        root.insert(QStringLiteral("formatVersion"), kFormatVersion);

        QJsonObject polObj;
        polObj.insert(QStringLiteral("maxFailedAttempts"), policy.maxFailedAttempts);
        polObj.insert(QStringLiteral("lockoutSeconds"), policy.lockoutSeconds);
        polObj.insert(QStringLiteral("idleTimeoutSeconds"), policy.idleTimeoutSeconds);
        root.insert(QStringLiteral("policy"), polObj);

        QJsonArray arr;
        for (const auto &acc : accounts) {
            QJsonObject u;
            u.insert(QStringLiteral("userId"), QString::fromStdString(acc.userId));
            u.insert(QStringLiteral("displayName"), QString::fromStdString(acc.displayName));
            u.insert(QStringLiteral("role"), QString::fromStdString(roleToJson(acc.role)));
            u.insert(QStringLiteral("enabled"), acc.enabled);
            u.insert(QStringLiteral("mustChangePassword"), acc.mustChangePassword);
            u.insert(QStringLiteral("iterations"), acc.iterations);
            u.insert(QStringLiteral("saltHex"), QString::fromLatin1(acc.salt.toHex()));
            u.insert(QStringLiteral("hashHex"), QString::fromLatin1(acc.hash.toHex()));
            u.insert(QStringLiteral("failedAttempts"), acc.failedAttempts);
            u.insert(QStringLiteral("lockedUntilEpochMs"), static_cast<qint64>(acc.lockedUntilEpochMs));
            arr.append(u);
        }
        root.insert(QStringLiteral("users"), arr);

        const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
        QSaveFile out(qPath);
        if (!out.open(QIODevice::WriteOnly | QIODevice::Text) ||
            out.write(payload) != payload.size() || !out.commit()) {
            if (error) *error = out.errorString().toStdString();
            return false;
        }
        return true;
    }

    void seedDefaultsLocked() {
        accounts.clear();
        auto makeDefault = [this](const std::string &id, const std::string &display,
                                  acq::UserRole role, const char *pw, bool mustChange) {
            StoredAccount acc;
            acc.userId = id;
            acc.displayName = display;
            acc.role = role;
            acc.enabled = true;
            acc.mustChangePassword = mustChange;
            acc.iterations = kdfIterations;
            acc.salt = generateSalt();
            acc.hash = UserAuthService::pbkdf2Sha256(QByteArray(pw), acc.salt, acc.iterations);
            accounts.push_back(std::move(acc));
        };
        makeDefault("operator", "操作员", acq::UserRole::Operator, "operator", false);
        makeDefault("engineer", "工程师", acq::UserRole::MaintenanceEngineer, "engineer", false);
        makeDefault("admin", "系统管理员", acq::UserRole::Admin, "admin", true);
    }

    void ensureLoadedLocked() {
        if (loaded) return;
        loaded = true;
        if (lastActivityMs == 0) lastActivityMs = nowMs();

        if (!storePath.empty()) {
            QFile f(QString::fromStdWString(storePath.wstring()));
            if (f.exists() && f.open(QIODevice::ReadOnly)) {
                QJsonParseError err{};
                const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
                if (err.error == QJsonParseError::NoError && doc.isObject()) {
                    const QJsonObject root = doc.object();
                    if (root.value(QStringLiteral("formatVersion")).toInt(-1) == kFormatVersion) {
                        const QJsonObject pol = root.value(QStringLiteral("policy")).toObject();
                        policy.maxFailedAttempts = std::clamp(
                            pol.value(QStringLiteral("maxFailedAttempts")).toInt(5), 1, 50);
                        policy.lockoutSeconds = std::clamp(
                            pol.value(QStringLiteral("lockoutSeconds")).toInt(300), 1, 86400);
                        policy.idleTimeoutSeconds = std::clamp(
                            pol.value(QStringLiteral("idleTimeoutSeconds")).toInt(900), 0, 86400);

                        const QJsonArray arr = root.value(QStringLiteral("users")).toArray();
                        accounts.clear();
                        for (const auto &v : arr) {
                            const QJsonObject u = v.toObject();
                            const QString id = u.value(QStringLiteral("userId")).toString().trimmed();
                            if (id.isEmpty()) continue;
                            StoredAccount acc;
                            acc.userId = id.toStdString();
                            acc.displayName = u.value(QStringLiteral("displayName")).toString(id).toStdString();
                            acc.role = roleFromJson(u.value(QStringLiteral("role")).toString());
                            acc.enabled = u.value(QStringLiteral("enabled")).toBool(true);
                            acc.mustChangePassword = u.value(QStringLiteral("mustChangePassword")).toBool(false);
                            acc.iterations = std::max(
                                kMinIterations,
                                u.value(QStringLiteral("iterations")).toInt(kdfIterations));
                            acc.salt = QByteArray::fromHex(
                                u.value(QStringLiteral("saltHex")).toString().toLatin1());
                            acc.hash = QByteArray::fromHex(
                                u.value(QStringLiteral("hashHex")).toString().toLatin1());
                            acc.failedAttempts = std::max(0, u.value(QStringLiteral("failedAttempts")).toInt(0));
                            acc.lockedUntilEpochMs = static_cast<std::int64_t>(
                                u.value(QStringLiteral("lockedUntilEpochMs")).toDouble(0.0));
                            if (acc.salt.isEmpty() || acc.hash.isEmpty()) continue;
                            accounts.push_back(std::move(acc));
                        }
                        if (countActiveAdmins() > 0) {
                            return;
                        }
                    }
                }
            }
        }
        seedDefaultsLocked();
        (void)saveLocked();
    }
};

UserAuthService::UserAuthService(std::filesystem::path storePath,
                                 std::function<std::int64_t()> clockMsFn,
                                 int kdfIterations)
    : impl_(std::make_unique<Impl>()) {
    impl_->storePath = storePath.empty() ? defaultStoreLocation() : std::move(storePath);
    impl_->clockMsFn = std::move(clockMsFn);
    impl_->kdfIterations = std::max(kMinIterations, kdfIterations);
}

UserAuthService::~UserAuthService() = default;

bool UserAuthService::roleHasPermission(acq::UserRole role, Permission perm) noexcept {
    switch (role) {
    case acq::UserRole::Operator:
        return perm == Permission::ViewImages ||
               perm == Permission::RunApprovedRecipe ||
               perm == Permission::BasicMeasure;
    case acq::UserRole::MaintenanceEngineer:
        return roleHasPermission(acq::UserRole::Operator, perm) ||
               perm == Permission::EditHardwareParams ||
               perm == Permission::RunCalibration ||
               perm == Permission::EditRecipes ||
               perm == Permission::AdvancedImageProcessing;
    case acq::UserRole::Admin:
        return true;
    }
    return false;
}

QByteArray UserAuthService::pbkdf2Sha256(const QByteArray &password,
                                         const QByteArray &salt,
                                         int iterations,
                                         int derivedBytes) {
    const int iters = std::max(1, iterations);
    const int dkLen = std::max(1, derivedBytes);
    constexpr int kHashLen = 32; // SHA-256
    const int blocks = (dkLen + kHashLen - 1) / kHashLen;

    QMessageAuthenticationCode mac(QCryptographicHash::Sha256, password);
    QByteArray output;
    output.reserve(blocks * kHashLen);

    for (int blockIdx = 1; blockIdx <= blocks; ++blockIdx) {
        QByteArray blockInput = salt;
        const unsigned char be[4] = {
            static_cast<unsigned char>((blockIdx >> 24) & 0xFF),
            static_cast<unsigned char>((blockIdx >> 16) & 0xFF),
            static_cast<unsigned char>((blockIdx >> 8) & 0xFF),
            static_cast<unsigned char>(blockIdx & 0xFF),
        };
        blockInput.append(reinterpret_cast<const char *>(be), 4);

        mac.reset();
        mac.addData(blockInput);
        QByteArray u = mac.result();
        QByteArray t = u;

        for (int i = 1; i < iters; ++i) {
            mac.reset();
            mac.addData(u);
            u = mac.result();
            for (int k = 0; k < kHashLen; ++k) {
                t[k] = static_cast<char>(static_cast<unsigned char>(t[k]) ^
                                         static_cast<unsigned char>(u[k]));
            }
        }
        output.append(t);
    }
    output.truncate(dkLen);
    return output;
}

AuthResult UserAuthService::authenticate(const std::string &userId,
                                         const std::string &password) {
    AuthResult result;
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->ensureLoadedLocked();
        const std::int64_t now = impl_->nowMs();
        auto *acc = impl_->findMutable(userId);
        if (!acc) {
            result.errorMessage = "用户名或密码错误";
            return result;
        }
        if (!acc->enabled) {
            result.errorMessage = "该账号已被管理员禁用";
            return result;
        }
        if (acc->lockedUntilEpochMs > now) {
            const int remSec = static_cast<int>((acc->lockedUntilEpochMs - now + 999) / 1000);
            result.lockedOut = true;
            result.remainingLockSeconds = std::max(1, remSec);
            result.errorMessage = "连续密码错误次数过多，账号已锁定";
            return result;
        }

        const QByteArray candidate = pbkdf2Sha256(
            QByteArray(password.data(), static_cast<qsizetype>(password.size())),
            acc->salt, acc->iterations, kDerivedBytes);
        if (!constantTimeEquals(candidate, acc->hash)) {
            ++acc->failedAttempts;
            if (acc->failedAttempts >= impl_->policy.maxFailedAttempts) {
                acc->lockedUntilEpochMs =
                    now + static_cast<std::int64_t>(impl_->policy.lockoutSeconds) * 1000;
                result.lockedOut = true;
                result.remainingLockSeconds = impl_->policy.lockoutSeconds;
                result.errorMessage = "密码错误次数超限，账号已临时锁定";
            } else {
                result.errorMessage = "用户名或密码错误";
            }
            (void)impl_->saveLocked();
            return result;
        }

        acc->failedAttempts = 0;
        acc->lockedUntilEpochMs = 0;
        impl_->sessionUserId = acc->userId;
        impl_->sessionRole = acc->role;
        impl_->sessionLocked = false;
        impl_->sessionMustChange = acc->mustChangePassword;
        impl_->lastActivityMs = now;
        (void)impl_->saveLocked();

        result.ok = true;
        result.mustChangePassword = acc->mustChangePassword;
        cb = impl_->onChange;
    }
    if (cb) cb();
    return result;
}

AuthResult UserAuthService::unlockSession(const std::string &password) {
    const std::string userId = currentUserId();
    return authenticate(userId, password);
}

AuthResult UserAuthService::changePassword(const std::string &userId,
                                           const std::string &oldPassword,
                                           const std::string &newPassword) {
    AuthResult result;
    if (newPassword.size() < 6) {
        result.errorMessage = "新密码长度不能少于 6 个字符";
        return result;
    }
    if (newPassword == oldPassword) {
        result.errorMessage = "新密码不能与原密码相同";
        return result;
    }
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->ensureLoadedLocked();
        auto *acc = impl_->findMutable(userId);
        if (!acc || !acc->enabled) {
            result.errorMessage = "目标账号不存在或已禁用";
            return result;
        }
        const QByteArray oldDerived = pbkdf2Sha256(
            QByteArray(oldPassword.data(), static_cast<qsizetype>(oldPassword.size())),
            acc->salt, acc->iterations, kDerivedBytes);
        if (!constantTimeEquals(oldDerived, acc->hash)) {
            result.errorMessage = "原密码验证失败";
            return result;
        }
        acc->salt = generateSalt();
        acc->iterations = impl_->kdfIterations;
        acc->hash = pbkdf2Sha256(
            QByteArray(newPassword.data(), static_cast<qsizetype>(newPassword.size())),
            acc->salt, acc->iterations, kDerivedBytes);
        acc->mustChangePassword = false;
        acc->failedAttempts = 0;
        acc->lockedUntilEpochMs = 0;
        if (impl_->sessionUserId == acc->userId) {
            impl_->sessionMustChange = false;
        }
        std::string saveErr;
        if (!impl_->saveLocked(&saveErr)) {
            result.errorMessage = "保存密码失败：" + saveErr;
            return result;
        }
        result.ok = true;
        cb = impl_->onChange;
    }
    if (cb) cb();
    return result;
}

void UserAuthService::logout() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->sessionUserId = "operator";
        impl_->sessionRole = acq::UserRole::Operator;
        impl_->sessionLocked = false;
        impl_->sessionMustChange = false;
        impl_->lastActivityMs = impl_->nowMs();
        cb = impl_->onChange;
    }
    if (cb) cb();
}

void UserAuthService::lockSession() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->sessionLocked) return;
        impl_->sessionLocked = true;
        cb = impl_->onChange;
    }
    if (cb) cb();
}

void UserAuthService::notifyActivity() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->sessionLocked) {
        impl_->lastActivityMs = impl_->nowMs();
    }
}

bool UserAuthService::checkIdleTimeout() {
    std::function<void()> cb;
    bool lockedNow = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->sessionLocked || impl_->policy.idleTimeoutSeconds <= 0) {
            return impl_->sessionLocked;
        }
        if (impl_->lastActivityMs == 0) {
            impl_->lastActivityMs = impl_->nowMs();
            return false;
        }
        const std::int64_t elapsedMs = impl_->nowMs() - impl_->lastActivityMs;
        const std::int64_t limitMs =
            static_cast<std::int64_t>(impl_->policy.idleTimeoutSeconds) * 1000;
        if (elapsedMs >= limitMs) {
            impl_->sessionLocked = true;
            lockedNow = true;
            cb = impl_->onChange;
        }
    }
    if (cb) cb();
    return lockedNow;
}

std::string UserAuthService::currentUserId() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->sessionUserId;
}

acq::UserRole UserAuthService::currentRole() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->sessionRole;
}

bool UserAuthService::isLocked() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->sessionLocked;
}

bool UserAuthService::mustChangePassword() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->sessionMustChange;
}

bool UserAuthService::hasPermission(Permission perm) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->currentHasPermissionLocked(perm);
}

SecurityPolicy UserAuthService::securityPolicy() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    return impl_->policy;
}

bool UserAuthService::setSecurityPolicy(const SecurityPolicy &policy, std::string *error) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    if (!impl_->currentHasPermissionLocked(Permission::ManageSecurityPolicy)) {
        if (error) *error = "权限不足：仅管理员可修改安全策略";
        return false;
    }
    SecurityPolicy clean = policy;
    clean.maxFailedAttempts = std::clamp(clean.maxFailedAttempts, 1, 50);
    clean.lockoutSeconds = std::clamp(clean.lockoutSeconds, 1, 86400);
    clean.idleTimeoutSeconds = std::clamp(clean.idleTimeoutSeconds, 0, 86400);
    impl_->policy = clean;
    return impl_->saveLocked(error);
}

std::vector<UserAccountInfo> UserAuthService::users() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    std::vector<UserAccountInfo> out;
    out.reserve(impl_->accounts.size());
    for (const auto &acc : impl_->accounts) {
        out.push_back(acc.toPublic());
    }
    return out;
}

bool UserAuthService::createUser(const std::string &userId,
                                 const std::string &displayName,
                                 const std::string &initialPassword,
                                 acq::UserRole role,
                                 bool mustChangePassword,
                                 std::string *error) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    if (!impl_->currentHasPermissionLocked(Permission::ManageUsers)) {
        if (error) *error = "权限不足：仅管理员可新建账号";
        return false;
    }
    const QString trimmed = QString::fromStdString(userId).trimmed();
    if (trimmed.isEmpty() || trimmed.contains(QLatin1Char(' '))) {
        if (error) *error = "用户名不能为空且不能包含空格";
        return false;
    }
    if (initialPassword.size() < 6) {
        if (error) *error = "初始密码长度不能少于 6 个字符";
        return false;
    }
    const std::string cleanId = trimmed.toStdString();
    if (impl_->findConst(cleanId) != nullptr) {
        if (error) *error = "用户名已存在";
        return false;
    }

    StoredAccount acc;
    acc.userId = cleanId;
    acc.displayName = displayName.empty() ? cleanId : displayName;
    acc.role = role;
    acc.enabled = true;
    acc.mustChangePassword = mustChangePassword;
    acc.iterations = impl_->kdfIterations;
    acc.salt = generateSalt();
    acc.hash = pbkdf2Sha256(
        QByteArray(initialPassword.data(), static_cast<qsizetype>(initialPassword.size())),
        acc.salt, acc.iterations, kDerivedBytes);
    impl_->accounts.push_back(std::move(acc));
    return impl_->saveLocked(error);
}

bool UserAuthService::setUserRole(const std::string &userId,
                                  acq::UserRole role,
                                  std::string *error) {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->ensureLoadedLocked();
        if (!impl_->currentHasPermissionLocked(Permission::ManageUsers)) {
            if (error) *error = "权限不足：仅管理员可修改账号角色";
            return false;
        }
        auto *acc = impl_->findMutable(userId);
        if (!acc) {
            if (error) *error = "账号不存在";
            return false;
        }
        if (acc->role == acq::UserRole::Admin && role != acq::UserRole::Admin &&
            impl_->countActiveAdmins(acc->userId) == 0) {
            if (error) *error = "不能降级系统中最后一个有效管理员";
            return false;
        }
        acc->role = role;
        if (impl_->sessionUserId == acc->userId) {
            impl_->sessionRole = role;
            cb = impl_->onChange;
        }
        if (!impl_->saveLocked(error)) return false;
    }
    if (cb) cb();
    return true;
}

bool UserAuthService::setUserEnabled(const std::string &userId,
                                     bool enabled,
                                     std::string *error) {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->ensureLoadedLocked();
        if (!impl_->currentHasPermissionLocked(Permission::ManageUsers)) {
            if (error) *error = "权限不足：仅管理员可启停账号";
            return false;
        }
        auto *acc = impl_->findMutable(userId);
        if (!acc) {
            if (error) *error = "账号不存在";
            return false;
        }
        if (!enabled && acc->role == acq::UserRole::Admin &&
            impl_->countActiveAdmins(acc->userId) == 0) {
            if (error) *error = "不能禁用系统中最后一个有效管理员";
            return false;
        }
        acc->enabled = enabled;
        if (enabled) {
            acc->failedAttempts = 0;
            acc->lockedUntilEpochMs = 0;
        }
        if (!enabled && impl_->sessionUserId == acc->userId) {
            impl_->sessionUserId = "operator";
            impl_->sessionRole = acq::UserRole::Operator;
            impl_->sessionLocked = false;
            impl_->sessionMustChange = false;
            cb = impl_->onChange;
        }
        if (!impl_->saveLocked(error)) return false;
    }
    if (cb) cb();
    return true;
}

bool UserAuthService::resetUserPassword(const std::string &userId,
                                        const std::string &newPassword,
                                        bool mustChangeOnLogin,
                                        std::string *error) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    if (!impl_->currentHasPermissionLocked(Permission::ManageUsers)) {
        if (error) *error = "权限不足：仅管理员可重置密码";
        return false;
    }
    if (newPassword.size() < 6) {
        if (error) *error = "重置密码长度不能少于 6 个字符";
        return false;
    }
    auto *acc = impl_->findMutable(userId);
    if (!acc) {
        if (error) *error = "账号不存在";
        return false;
    }
    acc->salt = generateSalt();
    acc->iterations = impl_->kdfIterations;
    acc->hash = pbkdf2Sha256(
        QByteArray(newPassword.data(), static_cast<qsizetype>(newPassword.size())),
        acc->salt, acc->iterations, kDerivedBytes);
    acc->mustChangePassword = mustChangeOnLogin;
    acc->failedAttempts = 0;
    acc->lockedUntilEpochMs = 0;
    return impl_->saveLocked(error);
}

bool UserAuthService::deleteUser(const std::string &userId, std::string *error) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    if (!impl_->currentHasPermissionLocked(Permission::ManageUsers)) {
        if (error) *error = "权限不足：仅管理员可删除账号";
        return false;
    }
    const auto *acc = impl_->findConst(userId);
    if (!acc) {
        if (error) *error = "账号不存在";
        return false;
    }
    if (acc->userId == impl_->sessionUserId) {
        if (error) *error = "不能删除当前已登录账号";
        return false;
    }
    if (acc->role == acq::UserRole::Admin && impl_->countActiveAdmins(acc->userId) == 0) {
        if (error) *error = "不能删除系统中最后一个有效管理员";
        return false;
    }
    impl_->accounts.erase(
        std::remove_if(impl_->accounts.begin(), impl_->accounts.end(),
                       [&](const StoredAccount &a) { return a.userId == userId; }),
        impl_->accounts.end());
    return impl_->saveLocked(error);
}

std::filesystem::path UserAuthService::storePath() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->storePath;
}

void UserAuthService::setSessionChangeCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onChange = std::move(cb);
}

} // namespace ct::security
