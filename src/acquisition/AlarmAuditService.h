#pragma once

#include "DomainTypes.h"

#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace ct::acq {

// Section 11 & REQ-13: Unified Alarm & Audit Service.
// Enforces strict separation between Alarm Acknowledgement ("read") and
// Hardware Fault Reset ("device feedback cleared"), and provides redacted
// diagnostic export without leaking user paths, credentials, or raw images.
class AlarmAuditService final {
public:
    AlarmAuditService();
    ~AlarmAuditService();

    std::uint64_t raiseAlarm(AlarmSeverity severity,
                             const std::string &deviceId,
                             const std::string &runId,
                             std::uint64_t commandId,
                             int sourceCode,
                             const std::string &message);

    // Acknowledge marks the alarm as read; does NOT clear active hardware fault!
    bool acknowledgeAlarm(std::uint64_t alarmId, const std::string &actor);

    // Called ONLY after actual hardware snapshot confirms fault condition cleared.
    // When maxAlarmSeq is provided, alarms raised or re-triggered after maxAlarmSeq stay active.
    void markDeviceFaultCleared(const std::string &deviceId,
                                std::uint64_t maxAlarmSeq = (std::numeric_limits<std::uint64_t>::max)());
    std::uint64_t currentAlarmSeq() const;

    // Clears inactive historical entries ONLY; active alarms remain untouched (T23).
    void clearInactiveHistory();

    std::vector<AlarmRecord> alarms() const;
    std::size_t activeAlarmCount() const;

    void setActiveActor(const std::string &userId, UserRole role);
    std::string activeActorUserId() const;

    void recordAudit(UserRole role,
                     const std::string &category,
                     const std::string &deviceId,
                     const std::string &runId,
                     std::uint64_t commandId,
                     const std::string &action,
                     const std::string &details,
                     bool succeeded = true);

    std::vector<AuditRecord> auditTrail() const;

    // Redacts user profile directories and credential tokens; excludes raw images (T24).
    std::string exportRedactedDiagnosticsJson(
        const std::string &extraSummaryJson = "{}") const;
    bool writeRedactedDiagnosticsFile(const std::filesystem::path &targetPath,
                                      const std::string &extraSummaryJson = "{}",
                                      std::string *error = nullptr) const;

    static std::string redactSensitiveText(const std::string &input);

    using LogSink = std::function<void(AlarmSeverity severity,
                                       const std::string &category,
                                       const std::string &message)>;
    void setLogSink(LogSink sink);

    void setChangeCallback(std::function<void()> cb);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
