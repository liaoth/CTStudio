#include "diagnostics/DiagnosticRegistry.h"

#include "acquisition/AlarmAuditService.h"

#include <QDir>

#include <algorithm>
#include <array>
#include <exception>
#include <utility>

namespace ct::diag {
namespace {

bool isForbiddenFileName(const QString &lowerBaseName) {
    if (lowerBaseName == QStringLiteral("users.json") ||
        lowerBaseName.startsWith(QStringLiteral("users.json."))) {
        return true;
    }
    static constexpr std::array<const char *, 14> kRawExts = {
        ".tif", ".tiff", ".raw", ".dcm", ".nii", ".nii.gz", ".png", ".jpg",
        ".db", ".sqlite", ".wal", ".shm", ".db-wal", ".db-shm"
    };
    for (const char *ext : kRawExts) {
        if (lowerBaseName.endsWith(QLatin1String(ext))) {
            return true;
        }
    }
    return false;
}

} // namespace

QString redactSensitiveText(const QString &input) {
    if (input.isEmpty()) return input;
    const std::string redactedUtf8 =
        acq::AlarmAuditService::redactSensitiveText(input.toStdString());
    QString text = QString::fromUtf8(redactedUtf8.data(), static_cast<int>(redactedUtf8.size()));
    const QString home = QDir::homePath();
    if (!home.isEmpty()) {
        text.replace(home, QStringLiteral("<USER_HOME>"), Qt::CaseInsensitive);
        const QString nativeHome = QDir::toNativeSeparators(home);
        if (nativeHome != home) {
            text.replace(nativeHome, QStringLiteral("<USER_HOME>"), Qt::CaseInsensitive);
        }
        QString escapedHome = nativeHome;
        escapedHome.replace(QStringLiteral("\\"), QStringLiteral("\\\\"));
        if (escapedHome != nativeHome) {
            text.replace(escapedHome, QStringLiteral("<USER_HOME>"), Qt::CaseInsensitive);
        }
    }
    return text;
}

QString sanitizeDiagnosticEntryName(const QString &rawName) {
    QString cleaned = rawName.trimmed();
    cleaned.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (cleaned.isEmpty() || cleaned.startsWith(QLatin1Char('/')) ||
        cleaned.endsWith(QLatin1Char('/')) || cleaned.contains(QLatin1Char(':'))) {
        return {};
    }
    const QStringList segments = cleaned.split(QLatin1Char('/'), Qt::KeepEmptyParts);
    if (segments.isEmpty()) return {};
    for (const QString &seg : segments) {
        if (seg.isEmpty() || seg == QStringLiteral(".") || seg == QStringLiteral("..")) {
            return {};
        }
        for (const QChar ch : seg) {
            if (ch.unicode() < 0x20 || ch == QLatin1Char('\0')) {
                return {};
            }
        }
    }
    const QString lowerBase = segments.last().toLower();
    if (isForbiddenFileName(lowerBase)) {
        return {};
    }
    return segments.join(QLatin1Char('/'));
}

DiagnosticRegistry &DiagnosticRegistry::instance() {
    static DiagnosticRegistry inst;
    return inst;
}

void DiagnosticRegistry::registerProvider(const QString &providerId, DiagnosticProviderFn provider) {
    const QString id = providerId.trimmed();
    if (id.isEmpty() || !provider) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &entry : providers_) {
        if (entry.id == id) {
            entry.fn = std::move(provider);
            return;
        }
    }
    providers_.push_back({id, std::move(provider)});
}

void DiagnosticRegistry::unregisterProvider(const QString &providerId) {
    const QString id = providerId.trimmed();
    if (id.isEmpty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    providers_.erase(
        std::remove_if(providers_.begin(), providers_.end(),
                       [&id](const ProviderEntry &e) { return e.id == id; }),
        providers_.end());
}

QStringList DiagnosticRegistry::registeredProviderIds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    QStringList ids;
    ids.reserve(static_cast<int>(providers_.size()));
    for (const auto &entry : providers_) {
        ids.append(entry.id);
    }
    return ids;
}

std::vector<DiagnosticAttachment> DiagnosticRegistry::collectAll(QStringList *providerErrors) const {
    std::vector<ProviderEntry> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = providers_;
    }
    std::vector<DiagnosticAttachment> collected;
    for (const auto &entry : snapshot) {
        if (!entry.fn) continue;
        try {
            auto produced = entry.fn();
            for (auto &item : produced) {
                collected.push_back(std::move(item));
            }
        } catch (const std::exception &ex) {
            if (providerErrors) {
                providerErrors->append(
                    QStringLiteral("provider '%1' threw std::exception: %2")
                        .arg(entry.id, QString::fromUtf8(ex.what())));
            }
        } catch (...) {
            if (providerErrors) {
                providerErrors->append(
                    QStringLiteral("provider '%1' threw unknown exception").arg(entry.id));
            }
        }
    }
    return collected;
}

ScopedDiagnosticProvider::ScopedDiagnosticProvider(QString providerId, DiagnosticProviderFn provider)
    : providerId_(providerId.trimmed()) {
    if (!providerId_.isEmpty() && provider) {
        DiagnosticRegistry::instance().registerProvider(providerId_, std::move(provider));
    } else {
        providerId_.clear();
    }
}

ScopedDiagnosticProvider::~ScopedDiagnosticProvider() {
    reset();
}

ScopedDiagnosticProvider::ScopedDiagnosticProvider(ScopedDiagnosticProvider &&other) noexcept
    : providerId_(std::exchange(other.providerId_, QString{})) {}

ScopedDiagnosticProvider &ScopedDiagnosticProvider::operator=(ScopedDiagnosticProvider &&other) noexcept {
    if (this != &other) {
        reset();
        providerId_ = std::exchange(other.providerId_, QString{});
    }
    return *this;
}

void ScopedDiagnosticProvider::reset() {
    if (!providerId_.isEmpty()) {
        DiagnosticRegistry::instance().unregisterProvider(providerId_);
        providerId_.clear();
    }
}

} // namespace ct::diag
