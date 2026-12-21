#pragma once

#include "AcquisitionErrors.h"

#include <cstdint>
#include <string>

namespace ct::acq {

// ---------------------------------------------------------------------------
// Section 11: Alarm & Audit Records
// ---------------------------------------------------------------------------

enum class AlarmSeverity { Info, Warning, Error, Critical };

struct AlarmRecord {
    std::uint64_t alarmId = 0;
    AlarmSeverity severity = AlarmSeverity::Warning;
    std::string deviceId;
    std::string runId;
    std::uint64_t commandId = 0;
    int sourceCode = 0;
    std::string message;
    SystemClock::time_point firstSeen{};
    SystemClock::time_point lastSeen{};
    std::uint32_t occurrences = 1;
    bool active = true;
    bool acknowledged = false;
    std::string acknowledgedBy;
    SystemClock::time_point acknowledgedAt{};
};

struct AuditRecord {
    std::uint64_t sequence = 0;
    SystemClock::time_point timestamp{};
    std::string actorUserId;
    std::string actorRole;
    std::string category;
    std::string deviceId;
    std::string runId;
    std::uint64_t commandId = 0;
    std::string action;
    std::string details;
    bool succeeded = true;
};

} // namespace ct::acq
