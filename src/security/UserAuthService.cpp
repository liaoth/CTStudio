#include "UserAuthService.h"
#include "OfflineAuthRecovery.h"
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
#include <map>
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
bool preflightAuditLogWritable(const std::filesystem::path &auditPath,
                               bool *existedBeforeOut,
                               std::string *error) {
    if (auditPath.empty()) {
        if (error) *error = "恢复审计日志路径为空";
        return false;
    }
    std::error_code ec;
    const bool existed = std::filesystem::exists(auditPath, ec);
    if (ec) {
        if (error) *error = "无法检查恢复审计日志路径：" + ec.message();
        return false;
    }
    if (existedBeforeOut) *existedBeforeOut = existed;
    if (existed && std::filesystem::is_directory(auditPath, ec)) {
        if (error) *error = "恢复审计日志路径是目录而非可写文件，已拒绝修改凭据库";
        return false;
    }
    const QString qAudit = QString::fromStdWString(auditPath.wstring());
    if (!QDir().mkpath(QFileInfo(qAudit).absolutePath())) {
        if (error) *error = "无法创建恢复审计日志目录，已拒绝修改凭据库";
        return false;
    }
    QFile f(qAudit);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text) ||
        !f.flush() || f.error() != QFileDevice::NoError) {
        if (error) {
            *error = "无法打开或写入恢复审计日志（已拒绝修改凭据库）：" +
                     f.errorString().toStdString();
        }
        return false;
    }
    return true;
}
bool appendRecoveryAuditEntry(const std::filesystem::path &auditPath,
                              std::int64_t timestampMs,
                              const std::string &mode,
                              const std::string &reason,
                              const std::string &backupPathStr,
                              bool injectFailure,
                              std::string *error) {
    if (injectFailure) {
        if (error) *error = "已注入恢复审计日志写入失败故障";
        return false;
    }
    if (auditPath.empty()) {
        if (error) *error = "恢复审计日志路径为空";
        return false;
    }
    std::error_code ec;
    if (std::filesystem::is_directory(auditPath, ec)) {
        if (error) *error = "恢复审计日志路径是目录而非文件";
        return false;
    }
    QJsonObject ev{
        {QStringLiteral("timestampEpochMs"), static_cast<qint64>(timestampMs)},
        {QStringLiteral("mode"), QString::fromStdString(mode)},
        {QStringLiteral("reason"), QString::fromStdString(reason)},
        {QStringLiteral("backupPath"), QString::fromStdString(backupPathStr)}};
    const QByteArray line = QJsonDocument(ev).toJson(QJsonDocument::Compact) + '\n';
    QFile f(QString::fromStdWString(auditPath.wstring()));
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text) ||
        f.write(line) != line.size() || !f.flush() ||
        f.error() != QFileDevice::NoError) {
        if (error) {
            *error = "写入并刷盘恢复审计日志失败：" + f.errorString().toStdString();
        }
        return false;
    }
    f.close();
    if (f.error() != QFileDevice::NoError) {
        if (error) {
            *error = "关闭恢复审计日志失败：" + f.errorString().toStdString();
        }
        return false;
    }
    return true;
}
} // namespace
struct UserAuthService::Impl {
    struct RuntimeLockoutState {
        int failedAttempts = 0;
        std::int64_t lockedUntilEpochMs = 0;
    };
    std::filesystem::path storePath;
    std::function<std::int64_t()> clockMsFn;
    int kdfIterations = 100000;
    mutable std::mutex mutex;
    bool loaded = false;
    bool storeUnavailable = false;
    std::string storeError;
    SecurityPolicy policy;
    std::vector<StoredAccount> accounts;
    // Monotonic runtime lockout state surviving failed disk writes & mutation rollbacks.
    std::map<std::string, RuntimeLockoutState> runtimeLockout;

    std::string sessionUserId = "operator";
    acq::UserRole sessionRole = acq::UserRole::Operator;
    // Keep legacy accounts on disk. A signed-out desktop has no device authority.
    void resetSessionLocked() {
        pendingPasswordChangeUserId.clear();
        sessionUserId = engineeringAccountsOnly ? "" : "operator";
        sessionRole = acq::UserRole::Operator;
        sessionLocked = engineeringAccountsOnly;
        sessionMustChange = false;
    }
    bool engineeringAccountsOnly = false;
    bool sessionLocked = false;
    bool sessionMustChange = false;
    std::string pendingPasswordChangeUserId;
    std::int64_t lastActivityMs = 0;
    std::function<void()> onChange;
    bool injectAuditWriteFail = false;

    std::filesystem::path recoveryVerifierPath() const {
        if (storePath.empty()) return {};
        return std::filesystem::path(storePath.wstring() + L".recovery.json");
    }

    std::filesystem::path recoveryAuditPath() const {
        if (storePath.empty()) return {};
        return std::filesystem::path(storePath.wstring() + L".recovery.audit.jsonl");
    }

    void mergeRuntimeLockoutInto(std::vector<StoredAccount> &vec,
                                 const std::string &skipUserId = {}) const {
        for (auto &acc : vec) {
            if (!skipUserId.empty() && acc.userId == skipUserId) continue;
            const auto it = runtimeLockout.find(acc.userId);
            if (it == runtimeLockout.end()) continue;
            acc.failedAttempts = std::max(acc.failedAttempts, it->second.failedAttempts);
            acc.lockedUntilEpochMs = std::max(acc.lockedUntilEpochMs, it->second.lockedUntilEpochMs);
        }
    }

    std::int64_t nowMs() const {
        return clockMsFn ? clockMsFn() : systemClockNowMs();
    }

    static StoredAccount *findIn(std::vector<StoredAccount> &vec, const std::string &id) {
        for (auto &acc : vec) {
            if (acc.userId == id) return &acc;
        }
        return nullptr;
    }

    static const StoredAccount *findConstIn(const std::vector<StoredAccount> &vec, const std::string &id) {
        for (const auto &acc : vec) {
            if (acc.userId == id) return &acc;
        }
        return nullptr;
    }

    StoredAccount *findMutable(const std::string &id) { return findIn(accounts, id); }
    const StoredAccount *findConst(const std::string &id) const { return findConstIn(accounts, id); }

    static int countActiveAdminsIn(const std::vector<StoredAccount> &vec,
                                   const std::string &excludingId = {}) {
        int count = 0;
        for (const auto &acc : vec) {
            if (acc.userId == excludingId) continue;
            if (acc.enabled && acc.role == acq::UserRole::Admin) ++count;
        }
        return count;
    }

    int countActiveAdmins(const std::string &excludingId = {}) const {
        return countActiveAdminsIn(accounts, excludingId);
    }

    bool currentHasPermissionLocked(Permission perm) const {
        if (storeUnavailable || sessionLocked || sessionMustChange) return false;
        return UserAuthService::roleHasPermission(sessionRole, perm);
    }

    bool writeStoreToDiskLocked(const SecurityPolicy &pol,
                                const std::vector<StoredAccount> &accs,
                                std::string *error = nullptr) const {
        if (storePath.empty()) return true;
        const QString qPath = QString::fromStdWString(storePath.wstring());
        const QFileInfo fi(qPath);
        if (!QDir().mkpath(fi.absolutePath())) {
            if (error) *error = "无法创建凭据目录";
            return false;
        }

        QJsonObject root;
        root.insert(QStringLiteral("formatVersion"), kFormatVersion);

        QJsonObject polObj;
        polObj.insert(QStringLiteral("maxFailedAttempts"), pol.maxFailedAttempts);
        polObj.insert(QStringLiteral("lockoutSeconds"), pol.lockoutSeconds);
        polObj.insert(QStringLiteral("idleTimeoutSeconds"), pol.idleTimeoutSeconds);
        root.insert(QStringLiteral("policy"), polObj);

        QJsonArray arr;
        for (const auto &acc : accs) {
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

    std::vector<StoredAccount> buildDefaultAccounts() const {
        std::vector<StoredAccount> out;
        auto makeDefault = [this, &out](const std::string &id, const std::string &display,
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
            out.push_back(std::move(acc));
        };
        makeDefault("operator", "操作员", acq::UserRole::Operator, "operator", false);
        makeDefault("engineer", "工程师", acq::UserRole::MaintenanceEngineer, "engineer", false);
        makeDefault("admin", "系统管理员", acq::UserRole::Admin, "admin", true);
        return out;
    }

    void ensureLoadedLocked() {
        if (loaded) return;
        loaded = true;
        if (lastActivityMs == 0) lastActivityMs = nowMs();

        if (storePath.empty()) {
            accounts = buildDefaultAccounts();
            storeUnavailable = false;
            storeError.clear();
            return;
        }

        std::error_code ec;
        const bool exists = std::filesystem::exists(storePath, ec);
        if (ec) {
            accounts.clear();
            storeUnavailable = true;
            storeError = "无法访问凭据库文件：" + ec.message();
            return;
        }

        if (!exists) {
            // Genuine fresh initialization: credential store does not exist yet.
            auto defaults = buildDefaultAccounts();
            std::string saveErr;
            if (!writeStoreToDiskLocked(policy, defaults, &saveErr)) {
                accounts.clear();
                storeUnavailable = true;
                storeError = "初始化凭据库失败：" + saveErr;
                return;
            }
            accounts = std::move(defaults);
            storeUnavailable = false;
            storeError.clear();
            return;
        }

        // Existing store must parse cleanly and retain an active Admin; NEVER overwrite corrupted stores!
        QFile f(QString::fromStdWString(storePath.wstring()));
        if (!f.open(QIODevice::ReadOnly)) {
            accounts.clear();
            storeUnavailable = true;
            storeError = "现有凭据库不可读：" + f.errorString().toStdString();
            return;
        }

        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) {
            accounts.clear();
            storeUnavailable = true;
            storeError = "现有凭据库 JSON 解析损坏：" + err.errorString().toStdString();
            return;
        }

        const QJsonObject root = doc.object();
        if (root.value(QStringLiteral("formatVersion")).toInt(-1) != kFormatVersion ||
            !root.value(QStringLiteral("users")).isArray()) {
            accounts.clear();
            storeUnavailable = true;
            storeError = "现有凭据库版本或结构无效";
            return;
        }

        SecurityPolicy parsedPolicy = policy;
        const QJsonObject pol = root.value(QStringLiteral("policy")).toObject();
        parsedPolicy.maxFailedAttempts = std::clamp(
            pol.value(QStringLiteral("maxFailedAttempts")).toInt(5), 1, 50);
        parsedPolicy.lockoutSeconds = std::clamp(
            pol.value(QStringLiteral("lockoutSeconds")).toInt(300), 1, 86400);
        parsedPolicy.idleTimeoutSeconds = std::clamp(
            pol.value(QStringLiteral("idleTimeoutSeconds")).toInt(900), 0, 86400);

        const QJsonArray arr = root.value(QStringLiteral("users")).toArray();
        std::vector<StoredAccount> parsedAccounts;
        for (const auto &v : arr) {
            if (!v.isObject()) {
                accounts.clear();
                storeUnavailable = true;
                storeError = "现有凭据库存在损坏的账号条目";
                return;
            }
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
            if (acc.salt.isEmpty() || acc.hash.isEmpty()) {
                accounts.clear();
                storeUnavailable = true;
                storeError = "现有凭据库账号盐值或哈希缺失";
                return;
            }
            parsedAccounts.push_back(std::move(acc));
        }
        if (countActiveAdminsIn(parsedAccounts) <= 0) {
            accounts.clear();
            storeUnavailable = true;
            storeError = "现有凭据库不包含有效管理员账号";
            return;
        }

        policy = parsedPolicy;
        accounts = std::move(parsedAccounts);
        storeUnavailable = false;
        storeError.clear();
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
        if (impl_->storeUnavailable) {
            result.errorMessage = "凭据库不可用：" + impl_->storeError;
            return result;
        }
        const std::int64_t now = impl_->nowMs();
        auto *acc = impl_->findMutable(userId);
        if (!acc || (impl_->engineeringAccountsOnly && acc->role == acq::UserRole::Operator)) {
            result.errorMessage = "用户名或密码错误";
            return result;
        }
        if (!acc->enabled) {
            result.errorMessage = "该账号已被管理员禁用";
            return result;
        }
        int effectiveFailed = acc->failedAttempts;
        std::int64_t effectiveLockedUntil = acc->lockedUntilEpochMs;
        if (const auto rlIt = impl_->runtimeLockout.find(userId);
            rlIt != impl_->runtimeLockout.end()) {
            effectiveFailed = std::max(effectiveFailed, rlIt->second.failedAttempts);
            effectiveLockedUntil = std::max(effectiveLockedUntil, rlIt->second.lockedUntilEpochMs);
            acc->failedAttempts = effectiveFailed;
            acc->lockedUntilEpochMs = effectiveLockedUntil;
        }
        if (effectiveLockedUntil > now) {
            const int remSec = static_cast<int>((effectiveLockedUntil - now + 999) / 1000);
            result.lockedOut = true;
            result.remainingLockSeconds = std::max(1, remSec);
            result.errorMessage = "连续密码错误次数过多，账号已锁定";
            return result;
        }

        const QByteArray candidate = pbkdf2Sha256(
            QByteArray(password.data(), static_cast<qsizetype>(password.size())),
            acc->salt, acc->iterations, kDerivedBytes);
        if (!constantTimeEquals(candidate, acc->hash)) {
            // Update monotonic runtime lockout & failure count unconditionally in memory
            // so disk write failures or transaction rollbacks NEVER disable account lockout.
            const int nextFailed = effectiveFailed + 1;
            std::int64_t nextLockedUntil = effectiveLockedUntil;
            if (nextFailed >= impl_->policy.maxFailedAttempts) {
                nextLockedUntil = std::max(
                    nextLockedUntil,
                    now + static_cast<std::int64_t>(impl_->policy.lockoutSeconds) * 1000);
                result.lockedOut = true;
                result.remainingLockSeconds = impl_->policy.lockoutSeconds;
                result.errorMessage = "密码错误次数超限，账号已临时锁定";
            } else {
                result.errorMessage = "用户名或密码错误";
            }
            acc->failedAttempts = nextFailed;
            acc->lockedUntilEpochMs = nextLockedUntil;
            impl_->runtimeLockout[userId] = Impl::RuntimeLockoutState{nextFailed, nextLockedUntil};
            (void)impl_->writeStoreToDiskLocked(impl_->policy, impl_->accounts);
            return result;
        }

        if (effectiveFailed != 0 || effectiveLockedUntil != 0) {
            impl_->runtimeLockout.erase(userId);
            acc->failedAttempts = 0;
            acc->lockedUntilEpochMs = 0;
            (void)impl_->writeStoreToDiskLocked(impl_->policy, impl_->accounts);
        }

        if (acc->mustChangePassword) {
            // Do NOT elevate sessionRole or clear sessionLocked before forced password change persists!
            impl_->pendingPasswordChangeUserId = acc->userId;
            result.ok = true;
            result.mustChangePassword = true;
            return result;
        }

        impl_->pendingPasswordChangeUserId.clear();
        impl_->sessionUserId = acc->userId;
        impl_->sessionRole = acc->role;
        impl_->sessionLocked = false;
        impl_->sessionMustChange = false;
        impl_->lastActivityMs = now;
        result.ok = true;
        result.mustChangePassword = false;
        cb = impl_->onChange;
    }
    if (cb) cb();
    return result;
}

AuthResult UserAuthService::unlockSession(const std::string &password) {
    const std::string userId = currentUserId();
    return authenticate(userId, password);
}

bool UserAuthService::applyStartupDefaultRole(acq::UserRole role, std::string *error) {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->ensureLoadedLocked();
        if (impl_->storeUnavailable) {
            if (error) *error = "凭据库不可用：" + impl_->storeError;
            return false;
        }
        if (role == acq::UserRole::Operator) {
            if (impl_->engineeringAccountsOnly) return false;
            impl_->resetSessionLocked();
            impl_->lastActivityMs = impl_->nowMs();
            cb = impl_->onChange;
        } else {
            const std::string preferredId =
                (role == acq::UserRole::Admin) ? "admin" : "engineer";
            auto *acc = impl_->findMutable(preferredId);
            if (!acc || !acc->enabled || acc->role != role) {
                acc = nullptr;
                for (auto &candidate : impl_->accounts) {
                    if (candidate.enabled && candidate.role == role) {
                        acc = &candidate;
                        break;
                    }
                }
            }
            if (!acc) {
                if (error) *error = "未找到可用的目标角色本地账号";
                return false;
            }
            impl_->pendingPasswordChangeUserId.clear();
            impl_->sessionUserId = acc->userId;
            impl_->sessionRole = acc->role;
            impl_->sessionLocked = false;
            impl_->sessionMustChange = false;
            impl_->lastActivityMs = impl_->nowMs();
            cb = impl_->onChange;
        }
    }
    if (cb) cb();
    return true;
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
        if (impl_->storeUnavailable) {
            result.errorMessage = "凭据库不可用：" + impl_->storeError;
            return result;
        }
        const bool isPendingSelf =
            (!impl_->pendingPasswordChangeUserId.empty() &&
             impl_->pendingPasswordChangeUserId == userId);
        const bool isActiveSelf =
            (!impl_->sessionLocked && !impl_->sessionMustChange &&
             impl_->sessionUserId == userId);
        const bool isAdmin = impl_->currentHasPermissionLocked(Permission::ManageUsers);
        if (!isPendingSelf && !isActiveSelf && !isAdmin) {
            result.errorMessage = "权限不足：当前会话无权修改该账号密码";
            return result;
        }

        auto stagedAccounts = impl_->accounts;
        auto *stagedAcc = Impl::findIn(stagedAccounts, userId);
        if (!stagedAcc || !stagedAcc->enabled) {
            result.errorMessage = "目标账号不存在或已禁用";
            return result;
        }
        const QByteArray oldDerived = pbkdf2Sha256(
            QByteArray(oldPassword.data(), static_cast<qsizetype>(oldPassword.size())),
            stagedAcc->salt, stagedAcc->iterations, kDerivedBytes);
        if (!constantTimeEquals(oldDerived, stagedAcc->hash)) {
            result.errorMessage = "原密码验证失败";
            return result;
        }
        stagedAcc->salt = generateSalt();
        stagedAcc->iterations = impl_->kdfIterations;
        stagedAcc->hash = pbkdf2Sha256(
            QByteArray(newPassword.data(), static_cast<qsizetype>(newPassword.size())),
            stagedAcc->salt, stagedAcc->iterations, kDerivedBytes);
        stagedAcc->mustChangePassword = false;
        stagedAcc->failedAttempts = 0;
        stagedAcc->lockedUntilEpochMs = 0;

        impl_->mergeRuntimeLockoutInto(stagedAccounts, stagedAcc->userId);

        std::string saveErr;
        if (!impl_->writeStoreToDiskLocked(impl_->policy, stagedAccounts, &saveErr)) {
            result.errorMessage = "保存密码失败：" + saveErr;
            return result;
        }

        const bool promotePending = isPendingSelf;
        const bool activeMatch = (impl_->sessionUserId == stagedAcc->userId);
        const auto targetRole = stagedAcc->role;
        const auto targetUser = stagedAcc->userId;
        impl_->runtimeLockout.erase(targetUser);
        impl_->accounts = std::move(stagedAccounts);
        if (promotePending || activeMatch) {
            impl_->pendingPasswordChangeUserId.clear();
            impl_->sessionUserId = targetUser;
            impl_->sessionRole = targetRole;
            impl_->sessionLocked = false;
            impl_->sessionMustChange = false;
            impl_->lastActivityMs = impl_->nowMs();
            cb = impl_->onChange;
        }
        result.ok = true;
    }
    if (cb) cb();
    return result;
}

void UserAuthService::cancelPendingPasswordChange() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->pendingPasswordChangeUserId.clear();
}

std::string UserAuthService::pendingPasswordChangeUserId() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->pendingPasswordChangeUserId;
}

void UserAuthService::requireEngineeringAccounts() {
    std::function<void()> cb;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->engineeringAccountsOnly) return;
        impl_->engineeringAccountsOnly = true;
        impl_->resetSessionLocked();
        cb = impl_->onChange;
    }
    if (cb) cb();
}

void UserAuthService::logout() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->resetSessionLocked();
        impl_->lastActivityMs = impl_->nowMs();
        cb = impl_->onChange;
    }
    if (cb) cb();
}

void UserAuthService::lockSession() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pendingPasswordChangeUserId.clear();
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
        // Edge-triggered: never repeatedly fire after already locked, and never lock lowest-privilege Operator.
        if (impl_->sessionLocked || impl_->policy.idleTimeoutSeconds <= 0 ||
            impl_->sessionRole == acq::UserRole::Operator) {
            return false;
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
    return impl_->sessionMustChange || !impl_->pendingPasswordChangeUserId.empty();
}

bool UserAuthService::isStoreAvailable() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    return !impl_->storeUnavailable;
}

std::string UserAuthService::storeError() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    return impl_->storeError;
}

std::string UserAuthService::provisionRecoveryKey(std::string *error) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    if (impl_->storeUnavailable) {
        if (error) *error = "凭据库已处于不可用状态，无法生成恢复密钥";
        return {};
    }
    if (!impl_->currentHasPermissionLocked(Permission::ManageUsers)) {
        if (error) *error = "权限不足：仅已解锁管理员可生成恢复密钥";
        return {};
    }
    const auto recPath = impl_->recoveryVerifierPath();
    if (recPath.empty()) {
        if (error) *error = "内存凭据库不支持离线恢复密钥预置";
        return {};
    }

    const QByteArray rawKey = generateSalt(); // 16 random bytes -> 32 hex chars
    const std::string keyString = "CTREC-" + rawKey.toHex().toUpper().toStdString();
    const QByteArray salt = generateSalt();
    const int iterations = impl_->kdfIterations;
    const QByteArray digest = pbkdf2Sha256(
        QByteArray(keyString.data(), static_cast<qsizetype>(keyString.size())),
        salt, iterations, kDerivedBytes);

    QJsonObject obj{
        {QStringLiteral("formatVersion"), 1},
        {QStringLiteral("iterations"), iterations},
        {QStringLiteral("saltHex"), QString::fromLatin1(salt.toHex())},
        {QStringLiteral("hashHex"), QString::fromLatin1(digest.toHex())},
        {QStringLiteral("provisionedBy"), QString::fromStdString(impl_->sessionUserId)},
        {QStringLiteral("provisionedAtEpochMs"), static_cast<qint64>(impl_->nowMs())}};
    const QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Indented);

    const QString qRecPath = QString::fromStdWString(recPath.wstring());
    const QFileInfo fi(qRecPath);
    if (!QDir().mkpath(fi.absolutePath())) {
        if (error) *error = "无法创建恢复密钥目录";
        return {};
    }
    QSaveFile out(qRecPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Text) ||
        out.write(payload) != payload.size() || !out.commit()) {
        if (error) *error = out.errorString().toStdString();
        return {};
    }
    return keyString;
}

bool UserAuthService::resetCorruptedStoreForRecovery(const std::string &reason,
                                                     const std::string &recoveryKey,
                                                     std::string *error) {
    const QString cleanReason = QString::fromStdString(reason).trimmed();
    if (cleanReason.isEmpty()) {
        if (error) *error = "必须提供恢复原因";
        return false;
    }
    const QString cleanKey = QString::fromStdString(recoveryKey).trimmed();
    if (cleanKey.isEmpty()) {
        if (error) *error = "必须提供有效的恢复授权密钥";
        return false;
    }
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->ensureLoadedLocked();
        if (!impl_->storeUnavailable) {
            if (error) *error = "凭据库当前处于健康状态，拒绝执行损坏恢复重置";
            return false;
        }
        const auto recPath = impl_->recoveryVerifierPath();
        if (recPath.empty()) {
            if (error) *error = "内存凭据库不支持恢复重置";
            return false;
        }
        QFile rf(QString::fromStdWString(recPath.wstring()));
        if (!rf.open(QIODevice::ReadOnly)) {
            if (error) *error = "未找到预置恢复密钥凭据（请使用离线维护恢复工具）";
            return false;
        }
        QJsonParseError pe{};
        const QJsonDocument rdoc = QJsonDocument::fromJson(rf.readAll(), &pe);
        if (pe.error != QJsonParseError::NoError || !rdoc.isObject()) {
            if (error) *error = "预置恢复密钥文件格式损坏";
            return false;
        }
        const QJsonObject robj = rdoc.object();
        if (robj.value(QStringLiteral("formatVersion")).toInt(-1) != 1) {
            if (error) *error = "预置恢复密钥文件版本无效";
            return false;
        }
        const int iters = robj.value(QStringLiteral("iterations")).toInt(0);
        const QByteArray salt = QByteArray::fromHex(
            robj.value(QStringLiteral("saltHex")).toString().toLatin1());
        const QByteArray expectedHash = QByteArray::fromHex(
            robj.value(QStringLiteral("hashHex")).toString().toLatin1());
        if (iters < kMinIterations || salt.isEmpty() || expectedHash.isEmpty()) {
            if (error) *error = "预置恢复密钥凭据参数损坏";
            return false;
        }
        const QByteArray candidateHash = pbkdf2Sha256(
            cleanKey.toUtf8(), salt, iters, static_cast<int>(expectedHash.size()));
        if (!constantTimeEquals(candidateHash, expectedHash)) {
            if (error) *error = "恢复授权密钥验证失败";
            return false;
        }

        const auto auditPath = impl_->recoveryAuditPath();
        bool auditExistedBefore = false;
        if (!preflightAuditLogWritable(auditPath, &auditExistedBefore, error)) {
            return false;
        }
        const std::int64_t recoveryTs = impl_->nowMs();
        std::string backupPathStr;
        if (!impl_->storePath.empty()) {
            std::error_code ec;
            if (std::filesystem::exists(impl_->storePath, ec)) {
                const QString qPath = QString::fromStdWString(impl_->storePath.wstring());
                const QString backupPath =
                    QStringLiteral("%1.corrupt.%2.bak").arg(qPath).arg(recoveryTs);
                QFile::remove(backupPath);
                if (!QFile::copy(qPath, backupPath)) {
                    if (!auditExistedBefore) std::filesystem::remove(auditPath, ec);
                    if (error) *error = "备份损坏凭据库失败";
                    return false;
                }
                backupPathStr = backupPath.toStdString();
            }
        }
        const SecurityPolicy freshPolicy{};
        auto defaults = impl_->buildDefaultAccounts();
        if (!impl_->writeStoreToDiskLocked(freshPolicy, defaults, error)) {
            std::error_code ec;
            if (!auditExistedBefore) std::filesystem::remove(auditPath, ec);
            return false;
        }
        std::string auditErr;
        if (!appendRecoveryAuditEntry(auditPath, recoveryTs, "authorized-recovery-key",
                                      cleanReason.toStdString(), backupPathStr,
                                      impl_->injectAuditWriteFail, &auditErr)) {
            const std::string diag =
                "部分恢复已写入默认凭据，但恢复审计日志写入失败（损坏原件备份：" +
                (backupPathStr.empty() ? std::string("<none>") : backupPathStr) +
                "）：" + auditErr;
            if (error) *error = diag;
            impl_->accounts.clear();
            impl_->runtimeLockout.clear();
            impl_->storeUnavailable = true;
            impl_->storeError = diag;
            return false;
        }
        impl_->policy = freshPolicy;
        impl_->accounts = std::move(defaults);
        impl_->runtimeLockout.clear();
        impl_->storeUnavailable = false;
        impl_->storeError.clear();
        impl_->resetSessionLocked();
        impl_->lastActivityMs = recoveryTs;
        cb = impl_->onChange;
    }
    if (cb) cb();
    return true;
}

void UserAuthService::setRecoveryAuditWriteFailureForTest(bool fail) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->injectAuditWriteFail = fail;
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
    if (impl_->storeUnavailable) {
        if (error) *error = "凭据库不可用：" + impl_->storeError;
        return false;
    }
    if (!impl_->currentHasPermissionLocked(Permission::ManageSecurityPolicy)) {
        if (error) *error = "权限不足：仅管理员可修改安全策略";
        return false;
    }
    SecurityPolicy clean = policy;
    clean.maxFailedAttempts = std::clamp(clean.maxFailedAttempts, 1, 50);
    clean.lockoutSeconds = std::clamp(clean.lockoutSeconds, 1, 86400);
    clean.idleTimeoutSeconds = std::clamp(clean.idleTimeoutSeconds, 0, 86400);
    auto stagedAccounts = impl_->accounts;
    impl_->mergeRuntimeLockoutInto(stagedAccounts);
    if (!impl_->writeStoreToDiskLocked(clean, stagedAccounts, error)) {
        return false;
    }
    impl_->policy = clean;
    impl_->accounts = std::move(stagedAccounts);
    return true;
}

std::vector<UserAccountInfo> UserAuthService::users() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    if (impl_->storeUnavailable) return {};
    std::vector<UserAccountInfo> out;
    out.reserve(impl_->accounts.size());
    for (const auto &acc : impl_->accounts) {
        if (impl_->engineeringAccountsOnly && acc.role == acq::UserRole::Operator) continue;
        UserAccountInfo info = acc.toPublic();
        if (const auto rlIt = impl_->runtimeLockout.find(acc.userId);
            rlIt != impl_->runtimeLockout.end()) {
            info.failedAttempts = std::max(info.failedAttempts, rlIt->second.failedAttempts);
            info.lockedUntilEpochMs = std::max(info.lockedUntilEpochMs, rlIt->second.lockedUntilEpochMs);
        }
        out.push_back(std::move(info));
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
    if (impl_->engineeringAccountsOnly && role == acq::UserRole::Operator) return false;
    if (impl_->storeUnavailable) {
        if (error) *error = "凭据库不可用：" + impl_->storeError;
        return false;
    }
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

    auto stagedAccounts = impl_->accounts;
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
    stagedAccounts.push_back(std::move(acc));
    impl_->mergeRuntimeLockoutInto(stagedAccounts);
    if (!impl_->writeStoreToDiskLocked(impl_->policy, stagedAccounts, error)) {
        return false;
    }
    impl_->accounts = std::move(stagedAccounts);
    return true;
}

bool UserAuthService::setUserRole(const std::string &userId,
                                  acq::UserRole role,
                                  std::string *error) {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->ensureLoadedLocked();
        if (impl_->engineeringAccountsOnly && role == acq::UserRole::Operator) return false;
        if (impl_->storeUnavailable) {
            if (error) *error = "凭据库不可用：" + impl_->storeError;
            return false;
        }
        if (!impl_->currentHasPermissionLocked(Permission::ManageUsers)) {
            if (error) *error = "权限不足：仅管理员可修改账号角色";
            return false;
        }
        auto stagedAccounts = impl_->accounts;
        auto *stagedAcc = Impl::findIn(stagedAccounts, userId);
        if (!stagedAcc) {
            if (error) *error = "账号不存在";
            return false;
        }
        if (stagedAcc->role == acq::UserRole::Admin && role != acq::UserRole::Admin &&
            Impl::countActiveAdminsIn(stagedAccounts, stagedAcc->userId) == 0) {
            if (error) *error = "不能降级系统中最后一个有效管理员";
            return false;
        }
        stagedAcc->role = role;
        impl_->mergeRuntimeLockoutInto(stagedAccounts);
        if (!impl_->writeStoreToDiskLocked(impl_->policy, stagedAccounts, error)) {
            return false;
        }
        impl_->accounts = std::move(stagedAccounts);
        if (impl_->sessionUserId == userId) {
            impl_->sessionRole = role;
            cb = impl_->onChange;
        }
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
        if (impl_->storeUnavailable) {
            if (error) *error = "凭据库不可用：" + impl_->storeError;
            return false;
        }
        if (!impl_->currentHasPermissionLocked(Permission::ManageUsers)) {
            if (error) *error = "权限不足：仅管理员可启停账号";
            return false;
        }
        auto stagedAccounts = impl_->accounts;
        auto *stagedAcc = Impl::findIn(stagedAccounts, userId);
        if (!stagedAcc) {
            if (error) *error = "账号不存在";
            return false;
        }
        if (!enabled && stagedAcc->role == acq::UserRole::Admin &&
            Impl::countActiveAdminsIn(stagedAccounts, stagedAcc->userId) == 0) {
            if (error) *error = "不能禁用系统中最后一个有效管理员";
            return false;
        }
        stagedAcc->enabled = enabled;
        if (enabled) {
            stagedAcc->failedAttempts = 0;
            stagedAcc->lockedUntilEpochMs = 0;
        }
        impl_->mergeRuntimeLockoutInto(stagedAccounts, enabled ? userId : std::string{});
        if (!impl_->writeStoreToDiskLocked(impl_->policy, stagedAccounts, error)) {
            return false;
        }
        if (enabled) {
            impl_->runtimeLockout.erase(userId);
        }
        impl_->accounts = std::move(stagedAccounts);
        if (!enabled && impl_->sessionUserId == userId) {
            impl_->resetSessionLocked();
            cb = impl_->onChange;
        }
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
    if (impl_->storeUnavailable) {
        if (error) *error = "凭据库不可用：" + impl_->storeError;
        return false;
    }
    if (!impl_->currentHasPermissionLocked(Permission::ManageUsers)) {
        if (error) *error = "权限不足：仅管理员可重置密码";
        return false;
    }
    if (newPassword.size() < 6) {
        if (error) *error = "重置密码长度不能少于 6 个字符";
        return false;
    }
    auto stagedAccounts = impl_->accounts;
    auto *stagedAcc = Impl::findIn(stagedAccounts, userId);
    if (!stagedAcc) {
        if (error) *error = "账号不存在";
        return false;
    }
    stagedAcc->salt = generateSalt();
    stagedAcc->iterations = impl_->kdfIterations;
    stagedAcc->hash = pbkdf2Sha256(
        QByteArray(newPassword.data(), static_cast<qsizetype>(newPassword.size())),
        stagedAcc->salt, stagedAcc->iterations, kDerivedBytes);
    stagedAcc->mustChangePassword = mustChangeOnLogin;
    stagedAcc->failedAttempts = 0;
    stagedAcc->lockedUntilEpochMs = 0;
    impl_->mergeRuntimeLockoutInto(stagedAccounts, userId);
    if (!impl_->writeStoreToDiskLocked(impl_->policy, stagedAccounts, error)) {
        return false;
    }
    impl_->runtimeLockout.erase(userId);
    impl_->accounts = std::move(stagedAccounts);
    return true;
}

bool UserAuthService::deleteUser(const std::string &userId, std::string *error) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensureLoadedLocked();
    if (impl_->storeUnavailable) {
        if (error) *error = "凭据库不可用：" + impl_->storeError;
        return false;
    }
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
    auto stagedAccounts = impl_->accounts;
    stagedAccounts.erase(
        std::remove_if(stagedAccounts.begin(), stagedAccounts.end(),
                       [&](const StoredAccount &a) { return a.userId == userId; }),
        stagedAccounts.end());
    impl_->mergeRuntimeLockoutInto(stagedAccounts);
    if (!impl_->writeStoreToDiskLocked(impl_->policy, stagedAccounts, error)) {
        return false;
    }
    impl_->runtimeLockout.erase(userId);
    impl_->accounts = std::move(stagedAccounts);
    return true;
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

namespace ct::security::offline {

bool recoverCorruptedStoreViaOfflineMaintenance(const std::filesystem::path &storePath,
                                                 const std::string &reason,
                                                 std::string *error) {
    if (storePath.empty()) {
        if (error) *error = "Credential store path must not be empty";
        return false;
    }
    const QString cleanReason = QString::fromStdString(reason).trimmed();
    if (cleanReason.isEmpty()) {
        if (error) *error = "Offline recovery requires a non-empty audit reason";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(storePath, ec) || ec) {
        if (error) *error = "Refusing offline recovery: target store file does not exist or cannot be stat'd";
        return false;
    }

    UserAuthService probe(storePath);
    if (probe.isStoreAvailable()) {
        if (error) *error = "Refusing offline recovery: credential store is healthy";
        return false;
    }

    const std::filesystem::path auditPath(storePath.wstring() + L".recovery.audit.jsonl");
    bool auditExistedBefore = false;
    if (!preflightAuditLogWritable(auditPath, &auditExistedBefore, error)) {
        return false;
    }

    const auto nowMs = systemClockNowMs();
    const QString qPath = QString::fromStdWString(storePath.wstring());
    const QString backupPath = QStringLiteral("%1.corrupt.%2.bak").arg(qPath).arg(nowMs);
    QFile::remove(backupPath);
    if (!QFile::copy(qPath, backupPath)) {
        if (!auditExistedBefore) std::filesystem::remove(auditPath, ec);
        if (error) *error = "Failed to back up corrupted credential store before offline recovery";
        return false;
    }
    const std::string backupPathStr = backupPath.toStdString();

    // Build & persist defaults via a temporary fresh Impl without invoking UI/session callbacks.
    std::vector<StoredAccount> defaults;
    auto makeDefault = [&defaults](const std::string &id, const std::string &display,
                                   acq::UserRole role, const char *pw, bool mustChange) {
        StoredAccount acc;
        acc.userId = id;
        acc.displayName = display;
        acc.role = role;
        acc.enabled = true;
        acc.mustChangePassword = mustChange;
        acc.iterations = 100000;
        acc.salt = generateSalt();
        acc.hash = UserAuthService::pbkdf2Sha256(QByteArray(pw), acc.salt, acc.iterations);
        defaults.push_back(std::move(acc));
    };
    makeDefault("operator", "操作员", acq::UserRole::Operator, "operator", false);
    makeDefault("engineer", "工程师", acq::UserRole::MaintenanceEngineer, "engineer", false);
    makeDefault("admin", "系统管理员", acq::UserRole::Admin, "admin", true);

    QJsonObject root;
    root.insert(QStringLiteral("formatVersion"), kFormatVersion);
    root.insert(QStringLiteral("policy"), QJsonObject{
        {QStringLiteral("maxFailedAttempts"), 5},
        {QStringLiteral("lockoutSeconds"), 300},
        {QStringLiteral("idleTimeoutSeconds"), 900}});
    QJsonArray arr;
    for (const auto &acc : defaults) {
        QJsonObject u;
        u.insert(QStringLiteral("userId"), QString::fromStdString(acc.userId));
        u.insert(QStringLiteral("displayName"), QString::fromStdString(acc.displayName));
        u.insert(QStringLiteral("role"), QString::fromStdString(roleToJson(acc.role)));
        u.insert(QStringLiteral("enabled"), acc.enabled);
        u.insert(QStringLiteral("mustChangePassword"), acc.mustChangePassword);
        u.insert(QStringLiteral("iterations"), acc.iterations);
        u.insert(QStringLiteral("saltHex"), QString::fromLatin1(acc.salt.toHex()));
        u.insert(QStringLiteral("hashHex"), QString::fromLatin1(acc.hash.toHex()));
        u.insert(QStringLiteral("failedAttempts"), 0);
        u.insert(QStringLiteral("lockedUntilEpochMs"), static_cast<qint64>(0));
        arr.append(u);
    }
    root.insert(QStringLiteral("users"), arr);

    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    QSaveFile out(qPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Text) ||
        out.write(payload) != payload.size() || !out.commit()) {
        if (!auditExistedBefore) std::filesystem::remove(auditPath, ec);
        if (error) *error = out.errorString().toStdString();
        return false;
    }

    std::string auditErr;
    if (!appendRecoveryAuditEntry(auditPath, nowMs, "offline-cli",
                                  cleanReason.toStdString(), backupPathStr,
                                  false, &auditErr)) {
        if (error) {
            *error = "Partial recovery committed credentials (corrupt backup: " +
                     backupPathStr + "), but recovery audit log write failed: " + auditErr;
        }
        return false;
    }
    return true;
}

} // namespace ct::security::offline
