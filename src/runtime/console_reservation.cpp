// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/console_reservation.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall::runtime {
namespace {

size_t RowIndex(ConsoleReservationPurpose purpose) {
    return static_cast<size_t>(purpose);
}

const char* OutcomeTag(ConsoleReservationOutcome outcome) noexcept {
    return ConsoleReservationOutcomeName(outcome);
}

std::string FormatBase(uint64_t base) {
    char digits[24];
    std::snprintf(digits, sizeof(digits), "0x%016llx",
                  static_cast<unsigned long long>(base));
    return digits;
}

std::string RangeLine(const ConsoleReservationRow& row, ConsoleReservationOutcome outcome,
                      uint64_t base, const std::string& reason) {
    char head[192];
    std::snprintf(head, sizeof(head),
                  "[Blackwall][console] range=%s base=%s bytes=%llu outcome=%s",
                  row.name, FormatBase(base).c_str(),
                  static_cast<unsigned long long>(row.bytes), OutcomeTag(outcome));
    std::string line(head);
    if (!reason.empty()) {
        line += " reason=\"";
        line += reason;
        line += "\"";
    }
    line += " purpose=\"";
    line += row.description;
    line += "\"";
    return line;
}

std::string SummaryLine(const std::array<ConsoleReservationEntry, kConsoleReservationRowCount>& rows,
                        size_t reserved, size_t refused) {
    std::string line = "[Blackwall][console] reservation reserved=" + std::to_string(reserved) +
                       " refused=" + std::to_string(refused) + " ranges=";
    for (size_t i = 0; i < rows.size(); ++i) {
        if (i != 0) line += ",";
        line += rows[i].row->name;
        line += ":";
        line += OutcomeTag(rows[i].outcome);
    }
    return line;
}

bool BelowLimit(uint64_t base, uint64_t bytes) {
    if (base == 0 || bytes == 0) return false;
    if (base >= kLow4gCushionLimitBytes) return false;
    return bytes <= kLow4gCushionLimitBytes - base;
}

// --- Host address-space backend ---------------------------------------------
//
// The title image range is a plain MEM_RESERVE at its fixed base with no
// commit charge and no page touched. The low-4 GiB row is the process cushion
// of #526 through its own shared state, so the device-time ensure and the
// no-room release keep seeing one cushion per process.
#if defined(_WIN32)
void* HostReserveRange(uint64_t base, uint64_t bytes, bool below_4g) {
    if (bytes == 0) return nullptr;
    if (base != 0) {
        if (below_4g && !BelowLimit(base, bytes)) return nullptr;
        if (base >= kConsoleAddressSpaceCeilingBytes ||
            bytes > kConsoleAddressSpaceCeilingBytes - base) {
            return nullptr;
        }
        return ::VirtualAlloc(reinterpret_cast<void*>(static_cast<uintptr_t>(base)),
                              static_cast<SIZE_T>(bytes), MEM_RESERVE, PAGE_NOACCESS);
    }
    if (below_4g) {
        if (bytes != kLow4gCushionDefaultBytes) return nullptr;
        if (!EnsureLow4gCushionBeforeDevice()) return nullptr;
        return ProcessLow4gCushionBase();
    }
    return ::VirtualAlloc(nullptr, static_cast<SIZE_T>(bytes), MEM_RESERVE, PAGE_NOACCESS);
}

bool HostReleaseRange(uint64_t base, uint64_t bytes, bool below_4g) {
    (void)bytes;
    if (below_4g) return ReleaseProcessLow4gCushion();
    if (base == 0) return false;
    return ::VirtualFree(reinterpret_cast<void*>(static_cast<uintptr_t>(base)), 0,
                         MEM_RELEASE) != 0;
}
#else
void* HostReserveRange(uint64_t, uint64_t, bool) { return nullptr; }
bool HostReleaseRange(uint64_t, uint64_t, bool) { return false; }
#endif

void HostLogLine(const std::string& line) {
    std::fprintf(stderr, "%s\n", line.c_str());
    std::fflush(stderr);
}

std::string EnvironmentValue(const char* name) {
#if defined(_MSC_VER)
    char* value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) return {};
    std::string text(value);
    std::free(value);
    return text;
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

// Mirrors the boot resolver's accepted spellings for BLACKWALL_IN_PROCESS.
bool ParseEnvironmentModeBool(const char* text, bool& out) {
    if (text == nullptr || *text == '\0') return false;
    std::string lower(text);
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (lower == "1" || lower == "true" || lower == "on" || lower == "yes") {
        out = true;
        return true;
    }
    if (lower == "0" || lower == "false" || lower == "off" || lower == "no") {
        out = false;
        return true;
    }
    return false;
}

}  // namespace

const char* ConsoleReservationOutcomeName(ConsoleReservationOutcome outcome) noexcept {
    switch (outcome) {
        case ConsoleReservationOutcome::Pending:
            return "pending";
        case ConsoleReservationOutcome::Reserved:
            return "reserved";
        case ConsoleReservationOutcome::Refused:
            return "refused";
        case ConsoleReservationOutcome::Released:
            return "released";
    }
    return "unknown";
}

ConsoleReservationTable::ConsoleReservationTable(ConsoleReservationBackend backend)
    : backend_(std::move(backend)) {
    for (size_t i = 0; i < entries_.size(); ++i) {
        entries_[i].row = &kConsoleReservationRows[i];
    }
}

size_t ConsoleReservationTable::ReserveAll() {
    bool any_attempted = false;
    for (size_t i = 0; i < entries_.size(); ++i) {
        ConsoleReservationEntry& entry = entries_[i];
        if (entry.attempted) continue;
        entry.attempted = true;
        any_attempted = true;
        ++reserve_attempts_;
        const ConsoleReservationRow& row = *entry.row;
        uint64_t base = 0;
        bool answered = false;
        if (backend_.reserve) {
            void* answer = backend_.reserve(row.requested_base, row.bytes, row.below_4g);
            answered = answer != nullptr;
            base = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(answer));
        }
        if (!answered) {
            entry.outcome = ConsoleReservationOutcome::Refused;
            entry.reason = "reserve failed";
            if (backend_.log) backend_.log(RangeLine(row, entry.outcome, row.requested_base,
                                                     entry.reason));
            continue;
        }
        // One refusal path per row: a wrong answer is handed back unless the
        // answer is the range that was asked for.
        std::string refusal;
        if (row.requested_base != 0 && base != row.requested_base) {
            refusal = "allocator answered another base";
        } else if (row.below_4g && !BelowLimit(base, row.bytes)) {
            refusal = "outside the low 4 GiB limit";
        } else if (base >= kConsoleAddressSpaceCeilingBytes ||
                   row.bytes > kConsoleAddressSpaceCeilingBytes - base) {
            refusal = "outside the console address space";
        }
        if (!refusal.empty()) {
            if (backend_.release) backend_.release(base, row.bytes, row.below_4g);
            entry.outcome = ConsoleReservationOutcome::Refused;
            entry.reason = refusal;
            if (backend_.log) backend_.log(RangeLine(row, entry.outcome, row.requested_base,
                                                     entry.reason));
            continue;
        }
        entry.outcome = ConsoleReservationOutcome::Reserved;
        entry.reserved_base = base;
        entry.reason.clear();
        if (backend_.log) backend_.log(RangeLine(row, entry.outcome, base, entry.reason));
    }

    if (!any_attempted) return reserved_count();
    size_t reserved = 0;
    size_t refused = 0;
    for (const ConsoleReservationEntry& entry : entries_) {
        if (entry.outcome == ConsoleReservationOutcome::Reserved) ++reserved;
        if (entry.outcome == ConsoleReservationOutcome::Refused) ++refused;
    }
    summary_line_ = SummaryLine(entries_, reserved, refused);
    if (backend_.log) backend_.log(summary_line_);
    return reserved;
}

bool ConsoleReservationTable::Release(ConsoleReservationPurpose purpose) {
    if (RowIndex(purpose) >= entries_.size()) return false;
    ConsoleReservationEntry& entry = entries_[RowIndex(purpose)];
    if (entry.outcome != ConsoleReservationOutcome::Reserved) return false;
    const ConsoleReservationRow& row = *entry.row;
    bool released = false;
    if (backend_.release) {
        ++release_calls_;
        released = backend_.release(entry.reserved_base, row.bytes, row.below_4g);
    }
    if (released) {
        entry.outcome = ConsoleReservationOutcome::Released;
        entry.reserved_base = 0;
    }
    return released;
}

size_t ConsoleReservationTable::ReleaseAll() {
    size_t released = 0;
    for (const ConsoleReservationEntry& entry : entries_) {
        if (entry.outcome != ConsoleReservationOutcome::Reserved) continue;
        if (Release(entry.row->purpose)) ++released;
    }
    return released;
}

void ConsoleReservationTable::NoteReleasedByGuest(ConsoleReservationPurpose purpose) {
    if (RowIndex(purpose) >= entries_.size()) return;
    ConsoleReservationEntry& entry = entries_[RowIndex(purpose)];
    if (entry.outcome != ConsoleReservationOutcome::Reserved) return;
    entry.outcome = ConsoleReservationOutcome::Released;
    entry.reserved_base = 0;
}

const ConsoleReservationEntry& ConsoleReservationTable::entry(
    ConsoleReservationPurpose purpose) const {
    return entries_[RowIndex(purpose)];
}

size_t ConsoleReservationTable::reserved_count() const noexcept {
    size_t count = 0;
    for (const ConsoleReservationEntry& entry : entries_) {
        if (entry.outcome == ConsoleReservationOutcome::Reserved) ++count;
    }
    return count;
}

size_t ConsoleReservationTable::refused_count() const noexcept {
    size_t count = 0;
    for (const ConsoleReservationEntry& entry : entries_) {
        if (entry.outcome == ConsoleReservationOutcome::Refused) ++count;
    }
    return count;
}

bool ConsoleReservationSwitchIsOn(const char* value) {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

bool ConsoleReservationEntrySelected(bool switch_on, bool in_process) {
    return switch_on && in_process;
}

bool EntrySelectsInProcess(bool explicit_in_process, bool explicit_child,
                           std::string_view mode, const char* env_value) {
    if (explicit_child) return false;
    if (explicit_in_process) return true;
    if (mode == "child" || mode == "child-process") return false;
    if (mode == "interactive") return true;
    bool parsed = false;
    if (ParseEnvironmentModeBool(env_value, parsed)) return parsed;
    return true;
}

bool EntrySelectsInProcessFromEnvironment(bool explicit_in_process, bool explicit_child,
                                          std::string_view mode) {
    const std::string value = EnvironmentValue("BLACKWALL_IN_PROCESS");
    return EntrySelectsInProcess(explicit_in_process, explicit_child, mode, value.c_str());
}

size_t ReserveConsoleRangesForEntry(ConsoleReservationTable& table, bool switch_on,
                                    bool in_process) {
    if (!ConsoleReservationEntrySelected(switch_on, in_process)) return 0;
    return table.ReserveAll();
}

#if defined(_WIN32)
ConsoleReservationTable& ProcessConsoleReservation() {
    static ConsoleReservationTable table(ConsoleReservationBackend{
        HostReserveRange, HostReleaseRange, HostLogLine});
    return table;
}

size_t ReserveConsoleRangesAtEntry(bool in_process, bool safe_mode) {
    const std::string value = EnvironmentValue(std::string(kConsoleReservationEnvVar).c_str());
    return ReserveConsoleRangesForEntry(ProcessConsoleReservation(),
                                        ConsoleReservationSwitchIsOn(value.c_str()) && !safe_mode,
                                        in_process);
}

size_t ReserveConsoleRangesAtEntry(bool in_process) {
    return ReserveConsoleRangesAtEntry(in_process, false);
}
#else
ConsoleReservationTable& ProcessConsoleReservation() {
    static ConsoleReservationTable table(ConsoleReservationBackend{
        HostReserveRange, HostReleaseRange, HostLogLine});
    return table;
}

size_t ReserveConsoleRangesAtEntry(bool, bool) { return 0; }
size_t ReserveConsoleRangesAtEntry(bool) { return 0; }
#endif

bool ReleaseConsoleRange(ConsoleReservationPurpose purpose) {
    return ProcessConsoleReservation().Release(purpose);
}

void NoteConsoleRangeReleased(ConsoleReservationPurpose purpose) {
    ProcessConsoleReservation().NoteReleasedByGuest(purpose);
}

size_t ReleaseAllConsoleRanges() { return ProcessConsoleReservation().ReleaseAll(); }

}  // namespace blackwall::runtime
