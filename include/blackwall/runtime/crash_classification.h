// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Issue #758: one ordered rule table that classifies crash evidence.
//
// docs/LAUNCHER_REQUIREMENTS.md CRASH-5 asks for a first-match rule table over
// the collected evidence classes and codes, each match carrying a confidence
// label. The input is the evidence the runner already records: the parsed
// `blackwall.crash-evidence/1` record, the boot report fields and the
// device-lost state. No member names a title, a package, a store or a guest
// address, and the table has no per-title row.
//
// The table is documented in docs/CRASH_EVIDENCE.md. The order there is the
// order here: the first matching row wins, so an input that fits two rows
// answers the earlier one. Issue #1106 keeps every matched class in an additive
// `events` list while the primary alias still answers that first row.

namespace blackwall::runtime {

// The evidence class a rule row names. `None` is the answer when no row
// matched: the input carried no crash evidence at all.
enum class CrashClass : uint8_t {
    None = 0,
    DeviceRemoved,    // device removed, hung, reset or driver internal error
    OutOfMemory,      // out-of-memory code, or the commit valve at its ceiling
    AccessViolation,  // access violation exception
    HangOrWatchdog,   // frame-stall watchdog exit or bounded-boot timeout
    NoBoot,           // the boot did not reach the guest
    CleanExit,        // the boot ran to its end with nothing to report
    OtherFault,       // a crash that matches none of the named classes
};

// The class name used in the JSON and Markdown: "device-removed",
// "out-of-memory", "access-violation", "hang-or-watchdog", "no-boot",
// "clean-exit", "other-fault" or "none".
const char* CrashClassName(CrashClass crash_class) noexcept;

// How strongly the matching evidence supports the class.
enum class CrashConfidence : uint8_t { High = 0, Medium, Low };

// "high", "medium" or "low".
const char* CrashConfidenceName(CrashConfidence confidence) noexcept;

// Everything one classification reads. Every field is a name or a code the
// runner already records; none names a title or a guest address.
struct CrashClassificationInput {
    // From the parsed `blackwall.crash-evidence/1` record.
    bool record_present = false;
    std::string record_phase;           // "guest" or "unhandled"
    std::string record_address_class;   // "guest", "host-module" or "unknown"
    std::string record_exception_code;  // as recorded, e.g. "0xc0000005"

    // From the boot report fields.
    // "clean", "guest-fault", "host-fault", "guest-exit-nonzero", "timeout",
    // "boot-error" or "stall"; empty when the boot left no exit class.
    std::string boot_exit_class;
    // BootFaultClassName: "access-violation", "illegal-instruction",
    // "breakpoint", "stack-overflow", "fast-fail", "other" or "none".
    std::string fault_class;
    uint32_t fault_code = 0;  // exception or fault code, 0 when none
    uint32_t exit_code = 0;   // the boot's own exit code, 0 when clean or unstarted
    // "commit-limit" (the commit valve at or over its ceiling) or
    // "commit-headroom" (the commit-headroom shed); empty when the run named none.
    std::string memory_class;

    // Issue #954: the diagnose run read an unclean-end marker from
    // BLACKWALL_UNCLEAN_END_DIR on the previous boot. When true the previous
    // boot did not leave cleanly, and `unclean_previous_boot_id` is that
    // marker's boot id when it parsed.
    bool unclean_previous_end = false;
    std::string unclean_previous_boot_id;

    // Device-lost state.
    bool device_lost = false;
    // "removed", "hung", "reset", "driver-internal-error", "unknown", "none"
    // or empty.
    std::string device_lost_reason;
};

// One matched event: the class, its confidence label, the evidence that
// matched and the 1-based row number in the documented table.
struct CrashClassificationEvent {
    size_t row = 0;  // 1-based row number in docs/CRASH_EVIDENCE.md
    CrashClass crash_class = CrashClass::None;
    CrashConfidence confidence = CrashConfidence::Low;
    std::string evidence;  // one line naming the matched evidence and its value
};

// One classification: the legacy first-match members plus the ordered events
// list. `crash_class`, `confidence` and `evidence` are the alias of the first
// event, byte-identical to the pre-#1106 first-match answer.
struct CrashClassification {
    bool matched = false;
    CrashClass crash_class = CrashClass::None;
    CrashConfidence confidence = CrashConfidence::Low;
    std::string evidence;  // one line naming the matched evidence and its value
    // Issue #1106: every distinct class that matched, in table order, with the
    // first matching row for that class. Empty when `matched` is false.
    std::vector<CrashClassificationEvent> events;
};

// One row of the ordered table, for tests and documentation checks.
struct CrashRuleRow {
    CrashClass crash_class;
    CrashConfidence confidence;
    const char* rule;
};

// The ordered table, first row first; `count` receives the row count.
const CrashRuleRow* CrashRuleTable(size_t* count) noexcept;

// Classifies one run's crash evidence. Pure: reads the input value only, no
// file, device or title. The legacy members answer the first matching row in
// the documented order; `events` lists every distinct matched class in table
// order, one event per class, with the fallback rows (unclean end, clean exit,
// catch-all other-fault) emitted only when no specific row matched.
CrashClassification ClassifyCrashEvidence(const CrashClassificationInput& input);

}  // namespace blackwall::runtime
