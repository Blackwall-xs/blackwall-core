// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/crash_classification.h"

#include <cctype>
#include <cstdio>
#include <utility>

namespace blackwall::runtime {
namespace {

constexpr uint32_t kDxgiDeviceRemoved = 0x887A0005u;
constexpr uint32_t kDxgiDeviceHung = 0x887A0006u;
constexpr uint32_t kDxgiDeviceReset = 0x887A0007u;
constexpr uint32_t kDxgiDriverInternalError = 0x887A0020u;
constexpr uint32_t kStatusNoMemory = 0xC0000017u;
constexpr uint32_t kStatusCommitmentLimit = 0xC000012Du;
constexpr uint32_t kEOutOfMemory = 0x8007000Eu;
constexpr uint32_t kStatusAccessViolation = 0xC0000005u;

using Matcher = bool (*)(const CrashClassificationInput&, std::string*);

std::string Hex32(uint32_t value) {
    char text[16] = {};
    std::snprintf(text, sizeof(text), "0x%08x", value);
    return text;
}

bool IsDeviceLostCode(uint32_t code) noexcept {
    return code == kDxgiDeviceRemoved || code == kDxgiDeviceHung || code == kDxgiDeviceReset ||
           code == kDxgiDriverInternalError;
}

bool IsOutOfMemoryCode(uint32_t code) noexcept {
    return code == kStatusNoMemory || code == kStatusCommitmentLimit || code == kEOutOfMemory;
}

bool IsAccessViolationCode(uint32_t code) noexcept {
    return code == kStatusAccessViolation;
}

bool IsKnownRemovalReason(const std::string& reason) {
    return reason == "removed" || reason == "hung" || reason == "reset" ||
           reason == "driver-internal-error";
}

// The record's exception code text as a number: "0x" hex or plain decimal. A
// value that is neither reads as 0, so a crafted record cannot be mistaken for
// a code.
uint32_t ParseCodeText(const std::string& text) {
    size_t begin = 0;
    while (begin < text.size() &&
           std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    size_t end = text.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    const std::string trimmed = text.substr(begin, end - begin);
    if (trimmed.empty()) return 0;
    int base = 10;
    size_t digits = 0;
    if (trimmed.size() > 2 && trimmed[0] == '0' && (trimmed[1] == 'x' || trimmed[1] == 'X')) {
        base = 16;
        digits = 2;
    }
    uint64_t value = 0;
    for (size_t i = digits; i < trimmed.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(trimmed[i]);
        int digit = -1;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (base == 16 && c >= 'a' && c <= 'f') {
            digit = 10 + (c - 'a');
        } else if (base == 16 && c >= 'A' && c <= 'F') {
            digit = 10 + (c - 'A');
        }
        if (digit < 0) return 0;
        value = value * static_cast<uint64_t>(base) + static_cast<uint64_t>(digit);
        if (value > 0xFFFFFFFFull) return 0;
    }
    if (trimmed.size() == digits) return 0;
    return static_cast<uint32_t>(value);
}

// The three codes an input can carry, in the order a match names them: the
// boot report's fault code, the boot's exit code and the crash evidence
// record's exception code. Zero means absent.
uint32_t RecordCode(const CrashClassificationInput& input) {
    return ParseCodeText(input.record_exception_code);
}

bool FindCode(const CrashClassificationInput& input, bool (*predicate)(uint32_t),
              uint32_t* code) {
    const uint32_t codes[] = {input.fault_code, input.exit_code, RecordCode(input)};
    for (uint32_t candidate : codes) {
        if (candidate != 0 && predicate(candidate)) {
            *code = candidate;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// The ordered rule table. The first row that matches wins.
// ---------------------------------------------------------------------------

bool MatchDeviceLostHigh(const CrashClassificationInput& input, std::string* evidence) {
    uint32_t code = 0;
    if (FindCode(input, IsDeviceLostCode, &code)) {
        *evidence = "device-lost code " + Hex32(code);
        return true;
    }
    if (input.device_lost && IsKnownRemovalReason(input.device_lost_reason)) {
        *evidence = "device-lost flag (reason " + input.device_lost_reason + ")";
        return true;
    }
    return false;
}

bool MatchDeviceLostMedium(const CrashClassificationInput& input, std::string* evidence) {
    if (input.device_lost) {
        const std::string reason =
            input.device_lost_reason.empty() ? std::string("none") : input.device_lost_reason;
        *evidence = "device-lost flag (reason " + reason + ")";
        return true;
    }
    if (IsKnownRemovalReason(input.device_lost_reason)) {
        *evidence = "device-lost reason " + input.device_lost_reason + " without the flag";
        return true;
    }
    return false;
}

bool MatchDeviceLostLow(const CrashClassificationInput& input, std::string* evidence) {
    if (input.device_lost_reason == "unknown") {
        *evidence = "device-lost reason unknown";
        return true;
    }
    return false;
}

bool MatchOutOfMemoryHigh(const CrashClassificationInput& input, std::string* evidence) {
    uint32_t code = 0;
    if (FindCode(input, IsOutOfMemoryCode, &code)) {
        *evidence = "code " + Hex32(code);
        return true;
    }
    if (input.memory_class == "commit-limit") {
        *evidence = "memory class commit-limit";
        return true;
    }
    return false;
}

bool MatchOutOfMemoryMedium(const CrashClassificationInput& input, std::string* evidence) {
    if (input.memory_class == "commit-headroom") {
        *evidence = "memory class commit-headroom";
        return true;
    }
    return false;
}

bool MatchAccessViolationHigh(const CrashClassificationInput& input, std::string* evidence) {
    uint32_t code = 0;
    if (FindCode(input, IsAccessViolationCode, &code)) {
        *evidence = "code " + Hex32(code);
        return true;
    }
    return false;
}

bool MatchAccessViolationMedium(const CrashClassificationInput& input, std::string* evidence) {
    if (input.fault_class == "access-violation") {
        *evidence = "fault class access-violation";
        return true;
    }
    return false;
}

bool MatchWatchdogStall(const CrashClassificationInput& input, std::string* evidence) {
    if (input.boot_exit_class == "stall") {
        *evidence = "boot class stall";
        return true;
    }
    return false;
}

bool MatchBootTimeout(const CrashClassificationInput& input, std::string* evidence) {
    if (input.boot_exit_class == "timeout") {
        *evidence = "boot class timeout";
        return true;
    }
    return false;
}

bool MatchNoBoot(const CrashClassificationInput& input, std::string* evidence) {
    if (input.boot_exit_class == "boot-error") {
        *evidence = "boot class boot-error";
        return true;
    }
    return false;
}

bool MatchUncleanEnd(const CrashClassificationInput& input, std::string* evidence) {
    if (input.unclean_previous_end) {
        if (input.unclean_previous_boot_id.empty()) {
            *evidence = "unclean previous end marker (boot unset)";
        } else {
            *evidence = "unclean previous end marker (boot " + input.unclean_previous_boot_id + ")";
        }
        return true;
    }
    return false;
}

bool MatchCleanExit(const CrashClassificationInput& input, std::string* evidence) {
    if (input.boot_exit_class != "clean") return false;
    if (input.record_present || input.fault_code != 0 || input.exit_code != 0 ||
        RecordCode(input) != 0 || input.device_lost || !input.memory_class.empty()) {
        return false;
    }
    if (!input.fault_class.empty() && input.fault_class != "none") return false;
    *evidence = "boot class clean";
    return true;
}

bool MatchOtherFault(const CrashClassificationInput& input, std::string* evidence) {
    if (!input.boot_exit_class.empty() && input.boot_exit_class != "clean") {
        *evidence = "boot class " + input.boot_exit_class;
        return true;
    }
    if (!input.fault_class.empty() && input.fault_class != "none") {
        *evidence = "fault class " + input.fault_class;
        return true;
    }
    const uint32_t code = input.fault_code != 0
                              ? input.fault_code
                              : (input.exit_code != 0 ? input.exit_code : RecordCode(input));
    if (code != 0) {
        *evidence = "code " + Hex32(code);
        return true;
    }
    if (input.record_present) {
        const std::string phase =
            input.record_phase.empty() ? std::string("unknown") : input.record_phase;
        *evidence = "record phase " + phase;
        return true;
    }
    return false;
}

constexpr CrashRuleRow kRows[] = {
    {CrashClass::DeviceRemoved, CrashConfidence::High,
     "device-lost flag with a known reason, or a DXGI removal code"},
    {CrashClass::DeviceRemoved, CrashConfidence::Medium,
     "device-lost flag with any other reason, or a removal reason without the flag"},
    {CrashClass::DeviceRemoved, CrashConfidence::Low,
     "device-lost reason unknown without the flag"},
    {CrashClass::OutOfMemory, CrashConfidence::High,
     "out-of-memory code (0xC0000017, 0xC000012D, 0x8007000E), or memory class commit-limit"},
    {CrashClass::OutOfMemory, CrashConfidence::Medium, "memory class commit-headroom"},
    {CrashClass::AccessViolation, CrashConfidence::High, "exception code 0xC0000005"},
    {CrashClass::AccessViolation, CrashConfidence::Medium,
     "fault class access-violation without the code"},
    {CrashClass::HangOrWatchdog, CrashConfidence::High, "boot exit class stall"},
    {CrashClass::HangOrWatchdog, CrashConfidence::Medium, "boot exit class timeout"},
    {CrashClass::NoBoot, CrashConfidence::High, "boot exit class boot-error"},
    {CrashClass::OtherFault, CrashConfidence::Low,
     "unclean previous end marker without a more specific fault"},
    {CrashClass::CleanExit, CrashConfidence::High,
     "boot exit class clean with no record, fault, code, device loss or memory class"},
    {CrashClass::OtherFault, CrashConfidence::Low,
     "any other crash evidence: record, fault code, fault class or non-clean exit class"},
};

constexpr Matcher kMatchers[] = {
    &MatchDeviceLostHigh,   &MatchDeviceLostMedium, &MatchDeviceLostLow,
    &MatchOutOfMemoryHigh,  &MatchOutOfMemoryMedium,
    &MatchAccessViolationHigh, &MatchAccessViolationMedium,
    &MatchWatchdogStall,    &MatchBootTimeout,      &MatchNoBoot,
    &MatchUncleanEnd,       &MatchCleanExit,        &MatchOtherFault,
};

// Rows 1..10 name a specific class. Rows 11..13 are the fallbacks (unclean
// previous end, clean exit, catch-all other fault) and only answer when no
// specific row matched, so a catch-all never rides beside a named fault.
constexpr size_t kSpecificRowCount = 10;

static_assert(sizeof(kRows) / sizeof(kRows[0]) == sizeof(kMatchers) / sizeof(kMatchers[0]),
              "every rule row needs one matcher");
static_assert(kSpecificRowCount <= sizeof(kRows) / sizeof(kRows[0]),
              "the specific row count exceeds the rule table");

}  // namespace

const char* CrashClassName(CrashClass crash_class) noexcept {
    switch (crash_class) {
        case CrashClass::DeviceRemoved: return "device-removed";
        case CrashClass::OutOfMemory: return "out-of-memory";
        case CrashClass::AccessViolation: return "access-violation";
        case CrashClass::HangOrWatchdog: return "hang-or-watchdog";
        case CrashClass::NoBoot: return "no-boot";
        case CrashClass::CleanExit: return "clean-exit";
        case CrashClass::OtherFault: return "other-fault";
        case CrashClass::None: break;
    }
    return "none";
}

const char* CrashConfidenceName(CrashConfidence confidence) noexcept {
    switch (confidence) {
        case CrashConfidence::High: return "high";
        case CrashConfidence::Medium: return "medium";
        case CrashConfidence::Low: return "low";
    }
    return "low";
}

const CrashRuleRow* CrashRuleTable(size_t* count) noexcept {
    if (count != nullptr) *count = sizeof(kRows) / sizeof(kRows[0]);
    return kRows;
}

CrashClassification ClassifyCrashEvidence(const CrashClassificationInput& input) {
    const size_t count = sizeof(kRows) / sizeof(kRows[0]);
    CrashClassification result;

    // Collect every distinct class a specific row matched, keeping the first
    // (highest-ranked) matching row for each class and the table order.
    bool seen[8] = {};
    for (size_t i = 0; i < kSpecificRowCount; ++i) {
        std::string evidence;
        if (!kMatchers[i](input, &evidence)) continue;
        const CrashClass crash_class = kRows[i].crash_class;
        const size_t class_index = static_cast<size_t>(crash_class);
        if (class_index < 8) {
            if (seen[class_index]) continue;
            seen[class_index] = true;
        }
        CrashClassificationEvent event;
        event.row = i + 1;
        event.crash_class = crash_class;
        event.confidence = kRows[i].confidence;
        event.evidence = std::move(evidence);
        result.events.push_back(std::move(event));
    }

    // No specific row matched: the first matching fallback row is the only
    // event, so the primary alias stays the documented first-match answer.
    if (result.events.empty()) {
        for (size_t i = kSpecificRowCount; i < count; ++i) {
            std::string evidence;
            if (!kMatchers[i](input, &evidence)) continue;
            CrashClassificationEvent event;
            event.row = i + 1;
            event.crash_class = kRows[i].crash_class;
            event.confidence = kRows[i].confidence;
            event.evidence = std::move(evidence);
            result.events.push_back(std::move(event));
            break;
        }
    }

    if (result.events.empty()) {
        result.matched = false;
        result.crash_class = CrashClass::None;
        result.confidence = CrashConfidence::Low;
        result.evidence = "no crash evidence";
        return result;
    }

    result.matched = true;
    result.crash_class = result.events.front().crash_class;
    result.confidence = result.events.front().confidence;
    result.evidence = result.events.front().evidence;
    return result;
}

}  // namespace blackwall::runtime
