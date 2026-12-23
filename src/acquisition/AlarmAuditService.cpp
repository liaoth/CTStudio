#include "AlarmAuditService.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QString>

#include <algorithm>
#include <ctime>
#include <mutex>

namespace ct::acq {
namespace {

QString isoTimestamp(SystemClock::time_point tp) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        tp.time_since_epoch())
                        .count();
    return QString::number(ms);
}

const char *severityName(AlarmSeverity s) noexcept {
    switch (s) {
    case AlarmSeverity::Info: return "Info";
    case AlarmSeverity::Warning: return "Warning";
    case AlarmSeverity::Error: return "Error";
    case AlarmSeverity::Critical: return "Critical";
    }
    return "Warning";
}

} // namespace

struct AlarmAuditService::Impl {
    mutable std::mutex mutex;
    std::uint64_t nextAlarmId = 0;
    std::uint64_t alarmChangeSeq = 0;
    std::uint64_t nextAuditSeq = 0;
    std::string activeUserId = "operator";
    UserRole activeRole = UserRole::Operator;
    std::vector<AlarmRecord> alarms;
    std::vector<std::uint64_t> alarmLastSeq;
    std::vector<AuditRecord> audits;
    std::function<void()> onChange;
    AlarmAuditService::LogSink logSink;
};

AlarmAuditService::AlarmAuditService()
    : impl_(std::make_unique<Impl>()) {}

AlarmAuditService::~AlarmAuditService() = default;

std::uint64_t AlarmAuditService::raiseAlarm(AlarmSeverity severity,
                                            const std::string &deviceId,
                                            const std::string &runId,
                                            std::uint64_t commandId,
                                            int sourceCode,
                                            const std::string &message) {
    std::function<void()> cb;
    std::uint64_t id = 0;
    AlarmAuditService::LogSink sink;
    bool isNew = false;
    std::uint64_t occurrences = 1;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto now = SystemClock::now();
        // Aggregate repeated active alarms from the same device + sourceCode + message
        for (std::size_t idx = 0; idx < impl_->alarms.size(); ++idx) {
            auto &existing = impl_->alarms[idx];
            if (existing.active && existing.deviceId == deviceId &&
                existing.sourceCode == sourceCode && existing.message == message) {
                ++existing.occurrences;
                occurrences = existing.occurrences;
                existing.lastSeen = now;
                existing.commandId = commandId;
                if (!runId.empty()) existing.runId = runId;
                impl_->alarmLastSeq[idx] = ++impl_->alarmChangeSeq;
                id = existing.alarmId;
                cb = impl_->onChange;
                sink = impl_->logSink;
                break;
            }
        }
        if (id == 0) {
            AlarmRecord rec;
            rec.alarmId = ++impl_->nextAlarmId;
            rec.severity = severity;
            rec.deviceId = deviceId;
            rec.runId = runId;
            rec.commandId = commandId;
            rec.sourceCode = sourceCode;
            rec.message = message;
            rec.firstSeen = now;
            rec.lastSeen = now;
            rec.occurrences = 1;
            rec.active = true;
            rec.acknowledged = false;
            id = rec.alarmId;
            isNew = true;
            impl_->alarms.push_back(std::move(rec));
            impl_->alarmLastSeq.push_back(++impl_->alarmChangeSeq);
            cb = impl_->onChange;
            sink = impl_->logSink;
        }
    }
    if (sink && (isNew || occurrences == 5 || occurrences % 25 == 0)) {
        sink(severity, "alarm",
             "[" + (deviceId.empty() ? std::string("SYSTEM") : deviceId) +
                 (sourceCode != 0 ? (" #" + std::to_string(sourceCode)) : std::string{}) +
                 (occurrences > 1 ? (" x" + std::to_string(occurrences)) : std::string{}) +
                 "] " + redactSensitiveText(message));
    }
    if (cb) cb();
    return id;
}

bool AlarmAuditService::acknowledgeAlarm(std::uint64_t alarmId,
                                         const std::string &actor) {
    std::function<void()> cb;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (auto &a : impl_->alarms) {
            if (a.alarmId == alarmId) {
                a.acknowledged = true;
                a.acknowledgedBy = actor.empty() ? "Operator" : actor;
                a.acknowledgedAt = SystemClock::now();
                // IMPORTANT (Section 11 / T23): Acknowledge only marks "read";
                // it NEVER clears `a.active` while hardware fault persists!
                found = true;
                cb = impl_->onChange;
                break;
            }
        }
    }
    if (cb) cb();
    return found;
}

void AlarmAuditService::markDeviceFaultCleared(const std::string &deviceId,
                                               std::uint64_t maxAlarmSeq) {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        bool changed = false;
        for (std::size_t idx = 0; idx < impl_->alarms.size(); ++idx) {
            auto &a = impl_->alarms[idx];
            if (a.active && a.deviceId == deviceId && impl_->alarmLastSeq[idx] <= maxAlarmSeq) {
                a.active = false;
                changed = true;
            }
        }
        if (changed) cb = impl_->onChange;
    }
    if (cb) cb();
}

std::uint64_t AlarmAuditService::currentAlarmSeq() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->alarmChangeSeq;
}

void AlarmAuditService::clearInactiveHistory() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto before = impl_->alarms.size();
        std::vector<AlarmRecord> keptAlarms;
        std::vector<std::uint64_t> keptSeqs;
        keptAlarms.reserve(before);
        keptSeqs.reserve(before);
        for (std::size_t idx = 0; idx < before; ++idx) {
            if (impl_->alarms[idx].active) {
                keptAlarms.push_back(std::move(impl_->alarms[idx]));
                keptSeqs.push_back(impl_->alarmLastSeq[idx]);
            }
        }
        impl_->alarms = std::move(keptAlarms);
        impl_->alarmLastSeq = std::move(keptSeqs);
        if (impl_->alarms.size() != before) cb = impl_->onChange;
    }
    if (cb) cb();
}

std::vector<AlarmRecord> AlarmAuditService::alarms() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->alarms;
}

std::size_t AlarmAuditService::activeAlarmCount() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return static_cast<std::size_t>(std::count_if(
        impl_->alarms.begin(), impl_->alarms.end(),
        [](const AlarmRecord &a) { return a.active; }));
}

void AlarmAuditService::setActiveActor(const std::string &userId, UserRole role) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->activeUserId = userId.empty() ? "operator" : userId;
    impl_->activeRole = role;
}

std::string AlarmAuditService::activeActorUserId() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->activeUserId;
}

void AlarmAuditService::recordAudit(UserRole role,
                                    const std::string &category,
                                    const std::string &deviceId,
                                    const std::string &runId,
                                    std::uint64_t commandId,
                                    const std::string &action,
                                    const std::string &details,
                                    bool succeeded) {
    std::function<void()> cb;
    AlarmAuditService::LogSink sink;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        AuditRecord rec;
        rec.sequence = ++impl_->nextAuditSeq;
        rec.timestamp = SystemClock::now();
        rec.actorUserId = (role == impl_->activeRole && !impl_->activeUserId.empty())
                              ? impl_->activeUserId
                              : std::string(toString(role));
        rec.actorRole = toString(role);
        rec.category = category;
        rec.deviceId = deviceId;
        rec.runId = runId;
        rec.commandId = commandId;
        rec.action = action;
        rec.details = details;
        rec.succeeded = succeeded;
        impl_->audits.push_back(std::move(rec));
        if (impl_->audits.size() > 5000) {
            impl_->audits.erase(impl_->audits.begin(),
                                impl_->audits.begin() + 1000);
        }
        cb = impl_->onChange;
        sink = impl_->logSink;
    }
    if (sink) {
        sink(succeeded ? AlarmSeverity::Info : AlarmSeverity::Warning, "audit",
             "[" + category + "/" + deviceId + "] " + action +
                 (succeeded ? " OK: " : " FAILED: ") + redactSensitiveText(details));
    }
    if (cb) cb();
}

std::vector<AuditRecord> AlarmAuditService::auditTrail() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->audits;
}

namespace {
QString redactMessage(QString s) {
    const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    if (!home.isEmpty()) {
        s.replace(home, QStringLiteral("<USER_HOME>"), Qt::CaseInsensitive);
        QString nativeHome = home;
        nativeHome.replace(QLatin1Char('/'), QLatin1Char('\\'));
        s.replace(nativeHome, QStringLiteral("<USER_HOME>"), Qt::CaseInsensitive);
    }
    // Redact generic Windows/Unix user home patterns
    static const QRegularExpression winUserRe(
        QStringLiteral(R"(([A-Za-z]:[\\/]+Users[\\/]+)[^\\/\s"]+)"),
        QRegularExpression::CaseInsensitiveOption);
    s.replace(winUserRe, QStringLiteral("\\1<USER>"));

    // Logs may contain headers and inline JSON fragments as well as plain assignments.
    static const QRegularExpression bearer(
        QStringLiteral(R"(\b(Bearer|Basic)\s+[^\s,"';]+)"), QRegularExpression::CaseInsensitiveOption);
    s.replace(bearer, QStringLiteral("\\1 <REDACTED>"));
    // Exclude the complete word "spin", retaining PIN suffixes even on all-lowercase keys.
    static const QRegularExpression assignment(
        QStringLiteral(R"rx(((?:password(?:[_-]?hash)?|passwd|(?<!\bs)pin|secret|token|api[_-]?key|credential|private[_-]?key|authorization)["']?\s*[:=]\s*)(?:"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|[^\s,"';]+))rx"),
        QRegularExpression::CaseInsensitiveOption);
    s.replace(assignment, QStringLiteral("\\1<REDACTED>"));
    return s;
}

QJsonValue redactValue(const QJsonValue &value) {
    if (value.isObject()) {
        static const QRegularExpression sensitive(
            QStringLiteral(R"((?:password(?:hash)?|passwd|pin|secret|token|apikey|credential|privatekey|authorization)$)"));
        auto object = value.toObject();
        for (auto it = object.begin(); it != object.end(); ++it) {
            auto key = it.key().toLower();
            const bool isSpin = key == QStringLiteral("spin");
            key.remove('_').remove('-').remove(' ');
            it.value() = (!isSpin && sensitive.match(key).hasMatch())
                ? QJsonValue(QStringLiteral("<REDACTED>")) : redactValue(it.value());
        }
        return object;
    }
    if (value.isArray()) {
        QJsonArray array;
        for (const auto &item : value.toArray()) array.append(redactValue(item));
        return array;
    }
    if (value.isString()) return redactMessage(value.toString());
    return value;
}
} // namespace

std::string AlarmAuditService::redactSensitiveText(const std::string &input) {
    const auto data = QByteArray::fromRawData(input.data(), qsizetype(input.size()));
    const auto trimmed = data.trimmed();
    if (trimmed.startsWith('{') || trimmed.startsWith('[')) {
        const auto doc = QJsonDocument::fromJson(data);
        if (!doc.isNull()) {
            const auto value = redactValue(doc.isObject() ? QJsonValue(doc.object()) : QJsonValue(doc.array()));
            const auto clean = value.isObject() ? QJsonDocument(value.toObject()) : QJsonDocument(value.toArray());
            return clean.toJson(QJsonDocument::Compact).toStdString();
        }
    }
    return redactMessage(QString::fromUtf8(data)).toStdString();
}

std::string AlarmAuditService::exportRedactedDiagnosticsJson(
    const std::string &extraSummaryJson) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    QJsonObject root;
    root.insert(QStringLiteral("formatVersion"), 1);
    root.insert(QStringLiteral("includesRawImages"), false);
    root.insert(QStringLiteral("redacted"), true);

    QJsonArray alarmArr;
    for (const auto &a : impl_->alarms) {
        QJsonObject obj;
        obj.insert(QStringLiteral("alarmId"), static_cast<qint64>(a.alarmId));
        obj.insert(QStringLiteral("severity"), QString::fromLatin1(severityName(a.severity)));
        obj.insert(QStringLiteral("deviceId"), QString::fromStdString(a.deviceId));
        obj.insert(QStringLiteral("runId"), QString::fromStdString(a.runId));
        obj.insert(QStringLiteral("commandId"), static_cast<qint64>(a.commandId));
        obj.insert(QStringLiteral("sourceCode"), a.sourceCode);
        obj.insert(QStringLiteral("message"),
                   QString::fromStdString(redactSensitiveText(a.message)));
        obj.insert(QStringLiteral("occurrences"), static_cast<qint64>(a.occurrences));
        obj.insert(QStringLiteral("active"), a.active);
        obj.insert(QStringLiteral("acknowledged"), a.acknowledged);
        obj.insert(QStringLiteral("firstSeenEpochMs"), isoTimestamp(a.firstSeen));
        obj.insert(QStringLiteral("lastSeenEpochMs"), isoTimestamp(a.lastSeen));
        alarmArr.append(obj);
    }
    root.insert(QStringLiteral("alarms"), alarmArr);

    QJsonArray auditArr;
    for (const auto &e : impl_->audits) {
        QJsonObject obj;
        obj.insert(QStringLiteral("sequence"), static_cast<qint64>(e.sequence));
        obj.insert(QStringLiteral("timestampEpochMs"), isoTimestamp(e.timestamp));
        obj.insert(QStringLiteral("actorUserId"), QString::fromStdString(e.actorUserId));
        obj.insert(QStringLiteral("actorRole"), QString::fromStdString(e.actorRole));
        obj.insert(QStringLiteral("category"), QString::fromStdString(e.category));
        obj.insert(QStringLiteral("deviceId"), QString::fromStdString(e.deviceId));
        obj.insert(QStringLiteral("runId"), QString::fromStdString(e.runId));
        obj.insert(QStringLiteral("commandId"), static_cast<qint64>(e.commandId));
        obj.insert(QStringLiteral("action"), QString::fromStdString(e.action));
        obj.insert(QStringLiteral("details"),
                   QString::fromStdString(redactSensitiveText(e.details)));
        obj.insert(QStringLiteral("succeeded"), e.succeeded);
        auditArr.append(obj);
    }
    root.insert(QStringLiteral("auditTrail"), auditArr);

    if (!extraSummaryJson.empty()) {
        const auto doc = QJsonDocument::fromJson(QByteArray::fromStdString(
            redactSensitiveText(extraSummaryJson)));
        if (doc.isObject()) {
            root.insert(QStringLiteral("systemSummary"), doc.object());
        }
    }
    return QJsonDocument(root).toJson(QJsonDocument::Indented).toStdString();
}

bool AlarmAuditService::writeRedactedDiagnosticsFile(
    const std::filesystem::path &targetPath,
    const std::string &extraSummaryJson,
    std::string *error) const {
    const std::string payload = exportRedactedDiagnosticsJson(extraSummaryJson);
    QSaveFile file(QString::fromStdWString(targetPath.wstring()));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text) ||
        file.write(payload.data(), static_cast<qint64>(payload.size())) < 0 ||
        !file.commit()) {
        if (error) *error = file.errorString().toStdString();
        return false;
    }
    return true;
}

void AlarmAuditService::setLogSink(LogSink sink) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->logSink = std::move(sink);
}

void AlarmAuditService::setChangeCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onChange = std::move(cb);
}

} // namespace ct::acq
