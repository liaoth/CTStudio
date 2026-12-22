#pragma once

// Widget-free pluggable diagnostic snapshot registry and redaction/sanitization
// helpers for offline diagnostic bundle export (docs/contracts/logging_diagnostics_contract.md).

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <functional>
#include <mutex>
#include <vector>

namespace ct::diag {

struct DiagnosticAttachment {
    QString entryName;
    QByteArray content;
    bool textRedaction = true; // false rejects the attachment. Binary providers are not permitted.
};

using DiagnosticProviderFn = std::function<std::vector<DiagnosticAttachment>()>;

// Redacts credentials, tokens, hashes, and local user-home directory paths.
QString redactSensitiveText(const QString &input);

// Validates and normalizes a ZIP entry path for diagnostic bundles.
// Rejects empty paths, absolute/drive paths, ".." traversal, reserved paths,
// users.json, and raw image extensions. Returns empty QString if rejected.
QString sanitizeDiagnosticEntryName(const QString &rawName);

// Thread-safe process-wide registry allowing decoupled modules/subsystems to
// contribute redacted diagnostic snapshots without coupling to SettingsDialog.
class DiagnosticRegistry final {
public:
    static DiagnosticRegistry &instance();

    void registerProvider(const QString &providerId, DiagnosticProviderFn provider);
    void unregisterProvider(const QString &providerId);
    QStringList registeredProviderIds() const;

    // Invokes all registered providers outside the internal lock with exception
    // isolation. Errors are appended to providerErrors (if non-null).
    std::vector<DiagnosticAttachment> collectAll(QStringList *providerErrors = nullptr) const;

private:
    DiagnosticRegistry() = default;

    struct ProviderEntry {
        QString id;
        DiagnosticProviderFn fn;
    };

    mutable std::mutex mutex_;
    std::vector<ProviderEntry> providers_;
};

// RAII move-only guard that unregisters a diagnostic provider on destruction.
class ScopedDiagnosticProvider final {
public:
    ScopedDiagnosticProvider() = default;
    ScopedDiagnosticProvider(QString providerId, DiagnosticProviderFn provider);
    ~ScopedDiagnosticProvider();

    ScopedDiagnosticProvider(const ScopedDiagnosticProvider &) = delete;
    ScopedDiagnosticProvider &operator=(const ScopedDiagnosticProvider &) = delete;

    ScopedDiagnosticProvider(ScopedDiagnosticProvider &&other) noexcept;
    ScopedDiagnosticProvider &operator=(ScopedDiagnosticProvider &&other) noexcept;

    void reset();
    bool active() const noexcept { return !providerId_.isEmpty(); }

private:
    QString providerId_;
};

} // namespace ct::diag
