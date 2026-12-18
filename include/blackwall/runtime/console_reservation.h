// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #646: reserve the console address space ranges at process entry, before
// any window, device or pipe exists, on an in-process boot. The default boot
// path maps the title in-process (#563), so the window class, the CRT heaps, the
// pipe and the driver allocations share one address space with the console
// layout. The low-4 GiB cushion of #526 holds one range; this module turns the
// layout into a small table (range, purpose, outcome) and reserves every row at
// entry, so a later allocation cannot take a range the layout needs.
//
// Each range is released when the guest allocation it was held for commits: the
// title image range when the loader commits the image at its preferred base,
// the low-4 GiB cushion on the host no-room path of #526. Each refused range
// logs its reason and never aborts the boot, and a release path is idempotent.
// A child-process run reserves nothing in the parent, because the guest mapping
// lives in its own process.
//
// Behind BLACKWALL_CONSOLE_RESERVATION: exact "1" arms it, any other value or
// unset leaves every path of the run unchanged.

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "blackwall/runtime/crash_report.h"
#include "blackwall/runtime/low4g_cushion.h"

namespace blackwall::runtime {

inline constexpr std::string_view kConsoleReservationEnvVar = "BLACKWALL_CONSOLE_RESERVATION";

// The console address space has a known ceiling of 1 TiB. Every range of the
// table sits below it; the figure bounds the table and is not a clone constant.
inline constexpr uint64_t kConsoleAddressSpaceCeilingBytes = 1ull << 40;

// The guest title image window [kGuestBase, kGuestLimit) the runner maps the
// title in, which is the first console layout range reserved at entry.
inline constexpr uint64_t kConsoleTitleImageRangeBytes =
    static_cast<uint64_t>(kGuestLimit - kGuestBase);

enum class ConsoleReservationPurpose : uint8_t {
    TitleImage = 0,
    Low4gCushion = 1,
    Count = 2,
};

enum class ConsoleReservationOutcome : uint8_t {
    Pending,
    Reserved,
    Refused,
    Released,
};

const char* ConsoleReservationOutcomeName(ConsoleReservationOutcome outcome) noexcept;

// One row of the console reservation table. A requested base of zero lets the
// allocator choose inside the row's bound; below_4g bounds the answer under
// kLow4gCushionLimitBytes.
struct ConsoleReservationRow {
    ConsoleReservationPurpose purpose;
    const char* name;
    const char* description;
    uint64_t requested_base;
    uint64_t bytes;
    bool below_4g;
};

inline constexpr ConsoleReservationRow kConsoleReservationRows[] = {
    {ConsoleReservationPurpose::TitleImage, "title-image", "guest title image window",
     static_cast<uint64_t>(kGuestBase), kConsoleTitleImageRangeBytes, false},
    {ConsoleReservationPurpose::Low4gCushion, "low4g-cushion", "low-4 GiB cushion", 0,
     kLow4gCushionDefaultBytes, true},
};

inline constexpr size_t kConsoleReservationRowCount =
    sizeof(kConsoleReservationRows) / sizeof(kConsoleReservationRows[0]);

static_assert(static_cast<size_t>(ConsoleReservationPurpose::Count) ==
                  kConsoleReservationRowCount,
              "the reservation table needs one row per purpose");
static_assert(kConsoleTitleImageRangeBytes > 0 &&
                  static_cast<uint64_t>(kGuestBase) + kConsoleTitleImageRangeBytes ==
                      static_cast<uint64_t>(kGuestLimit),
              "the title image range is the guest window");
static_assert(static_cast<uint64_t>(kGuestLimit) <= kConsoleAddressSpaceCeilingBytes,
              "every console layout range sits below the console ceiling");
static_assert(kLow4gCushionDefaultBytes < kLow4gCushionLimitBytes,
              "the cushion row is a below-4-GiB range");

// Injectable allocator for the reservation table. The reserve takes the fixed
// base (0 lets the allocator choose), the size and the below-4-GiB bound and
// answers the base it reserved, or null when it refused. The release returns
// true only when it gave the range back; the log takes one complete line.
struct ConsoleReservationBackend {
    using ReserveFn = std::function<void*(uint64_t base, uint64_t bytes, bool below_4g)>;
    using ReleaseFn = std::function<bool(uint64_t base, uint64_t bytes, bool below_4g)>;
    using LogFn = std::function<void(const std::string& line)>;

    ReserveFn reserve;
    ReleaseFn release;
    LogFn log;
};

struct ConsoleReservationEntry {
    const ConsoleReservationRow* row = nullptr;
    ConsoleReservationOutcome outcome = ConsoleReservationOutcome::Pending;
    uint64_t reserved_base = 0;
    std::string reason;
    bool attempted = false;
};

// One console reservation table over an injected allocator, so the ordering,
// the refusal path, the release path and the log lines are proven without a
// host layout. Ownership of a reserved base is exclusive: not copyable or
// movable.
class ConsoleReservationTable {
 public:
    explicit ConsoleReservationTable(ConsoleReservationBackend backend);
    ConsoleReservationTable(const ConsoleReservationTable&) = delete;
    ConsoleReservationTable& operator=(const ConsoleReservationTable&) = delete;
    ConsoleReservationTable(ConsoleReservationTable&&) = delete;
    ConsoleReservationTable& operator=(ConsoleReservationTable&&) = delete;

    // Reserves every Pending row once, in table order, and writes one outcome
    // line per attempted row plus one summary line naming every range and its
    // result. A refused row records its reason and is skipped; it never stops
    // the rows after it. A repeated call after every row was attempted reserves
    // nothing and writes no line. Returns the number of ranges held.
    size_t ReserveAll();

    // Releases one held range. Idempotent: true only when this call gave a held
    // range back, so a second release answers false and calls the allocator
    // once. A pending, refused or already released row changes nothing.
    bool Release(ConsoleReservationPurpose purpose);

    // Releases every held range. Returns the number released by this call.
    size_t ReleaseAll();

    // Records that a guest path gave the range back outside this table (the
    // low-4 GiB cushion no-room release of #526). No allocator call, no line.
    void NoteReleasedByGuest(ConsoleReservationPurpose purpose);

    const ConsoleReservationEntry& entry(ConsoleReservationPurpose purpose) const;
    size_t reserved_count() const noexcept;
    size_t refused_count() const noexcept;
    uint64_t reserve_attempts() const noexcept { return reserve_attempts_; }
    uint64_t release_calls() const noexcept { return release_calls_; }
    const std::string& summary_line() const noexcept { return summary_line_; }

 private:
    ConsoleReservationBackend backend_;
    std::array<ConsoleReservationEntry, kConsoleReservationRowCount> entries_;
    std::string summary_line_;
    uint64_t reserve_attempts_ = 0;
    uint64_t release_calls_ = 0;
};

// Exact "1" arms the console reservation; absent, empty or any other value
// leaves it off.
bool ConsoleReservationSwitchIsOn(const char* value);

// The entry step reserves only when the switch is on and the boot path is
// in-process. A child-process boot maps the guest in its own process, so the
// parent reserves nothing.
bool ConsoleReservationEntrySelected(bool switch_on, bool in_process);

// Pure: what the entry step can know about the boot path before the boot parser
// and the title profile run. explicit_in_process is --in-process; explicit_child
// is --child-process or --no-in-process; mode is the --mode value ("interactive",
// "child", "child-process", empty when absent); env_value is BLACKWALL_IN_PROCESS.
// Precedence matches the boot resolver: explicit flag, then --mode, then the
// environment, then the interactive default (in-process).
bool EntrySelectsInProcess(bool explicit_in_process, bool explicit_child,
                           std::string_view mode, const char* env_value);

// The same decision over the process environment's BLACKWALL_IN_PROCESS value.
bool EntrySelectsInProcessFromEnvironment(bool explicit_in_process, bool explicit_child,
                                          std::string_view mode);

// Reserve on an explicit table when the entry step is selected; zero when the
// switch is off or the path is not in-process. Pure over the table.
size_t ReserveConsoleRangesForEntry(ConsoleReservationTable& table, bool switch_on,
                                    bool in_process);

// Process-level table and entry step (called from main). On a host without
// Win32 address-space management the entry step reserves nothing and writes no
// line. The entry step reads BLACKWALL_CONSOLE_RESERVATION and the process
// table, and returns the number of ranges reserved. The two-argument form also
// takes the safe-mode answer the entry step resolved from the CLI flags and
// BLACKWALL_SAFE_MODE: with safe mode on it reserves nothing, even when an
// inherited BLACKWALL_CONSOLE_RESERVATION is exactly "1".
ConsoleReservationTable& ProcessConsoleReservation();
size_t ReserveConsoleRangesAtEntry(bool in_process);
size_t ReserveConsoleRangesAtEntry(bool in_process, bool safe_mode);

// Release one process range when the guest allocation for it commits, and the
// matching note for a release a guest path performed. Both are idempotent.
bool ReleaseConsoleRange(ConsoleReservationPurpose purpose);
void NoteConsoleRangeReleased(ConsoleReservationPurpose purpose);
size_t ReleaseAllConsoleRanges();

}  // namespace blackwall::runtime
