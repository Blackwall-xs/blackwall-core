// Issue #646 - the console address space reservation table reserved at process
// entry on an in-process boot. Every check here runs over an injectable
// allocator, so the ordering, the refusal path, the release path and the log
// lines are proven without a host layout.
#include "sx_check.h"

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/runtime/console_reservation.h"

using blackwall::kGuestBase;
using blackwall::kGuestLimit;
using blackwall::runtime::ConsoleReservationBackend;
using blackwall::runtime::ConsoleReservationEntry;
using blackwall::runtime::ConsoleReservationOutcome;
using blackwall::runtime::ConsoleReservationPurpose;
using blackwall::runtime::ConsoleReservationTable;
using blackwall::runtime::ConsoleReservationSwitchIsOn;
using blackwall::runtime::ConsoleReservationEntrySelected;
using blackwall::runtime::EntrySelectsInProcess;
using blackwall::runtime::kConsoleReservationRows;
using blackwall::runtime::ReleaseConsoleRange;
using blackwall::runtime::ReserveConsoleRangesAtEntry;
using blackwall::runtime::ReserveConsoleRangesForEntry;

namespace {

bool Contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

size_t IndexOf(const std::vector<std::string>& events, const char* event) {
    for (size_t i = 0; i < events.size(); ++i) {
        if (events[i] == event) return i;
    }
    return events.size();
}

// One injectable allocator standing in for the host address space. It records
// every reserve and release as an ordered event, and the test appends the
// first window and device requests to the same trace.
struct FakeAllocator {
    std::vector<std::string> events;
    std::vector<std::string> lines;
    void* title_answer = reinterpret_cast<void*>(static_cast<uintptr_t>(kGuestBase));
    void* cushion_answer = reinterpret_cast<void*>(static_cast<uintptr_t>(0x20000000ull));
    bool release_ok = true;
    int reserve_calls = 0;
    int release_calls = 0;
    uint64_t last_requested_base = 0;
    uint64_t last_bytes = 0;
    bool last_below_4g = false;
    uint64_t last_released = 0;
    bool last_released_below_4g = false;

    ConsoleReservationBackend Backend() {
        ConsoleReservationBackend backend;
        backend.reserve = [this](uint64_t base, uint64_t bytes, bool below_4g) -> void* {
            ++reserve_calls;
            last_requested_base = base;
            last_bytes = bytes;
            last_below_4g = below_4g;
            events.push_back(below_4g ? "reserve:low4g-cushion" : "reserve:title-image");
            return below_4g ? cushion_answer : title_answer;
        };
        backend.release = [this](uint64_t base, uint64_t bytes, bool below_4g) -> bool {
            (void)bytes;
            ++release_calls;
            last_released = base;
            last_released_below_4g = below_4g;
            events.push_back(below_4g ? "release:low4g-cushion" : "release:title-image");
            return release_ok;
        };
        backend.log = [this](const std::string& line) { lines.push_back(line); };
        return backend;
    }
};

void TestSwitchAndEntrySelection() {
    SX_REQUIRE(!ConsoleReservationSwitchIsOn(nullptr));
    SX_REQUIRE(!ConsoleReservationSwitchIsOn(""));
    SX_REQUIRE(!ConsoleReservationSwitchIsOn("0"));
    SX_REQUIRE(!ConsoleReservationSwitchIsOn("off"));
    SX_REQUIRE(!ConsoleReservationSwitchIsOn("true"));
    SX_REQUIRE(!ConsoleReservationSwitchIsOn("on"));
    SX_REQUIRE(!ConsoleReservationSwitchIsOn(" 1"));
    SX_REQUIRE(!ConsoleReservationSwitchIsOn("11"));
    SX_REQUIRE(ConsoleReservationSwitchIsOn("1"));

    // Reserved only with the switch armed and the path in-process.
    SX_REQUIRE(ConsoleReservationEntrySelected(true, true));
    SX_REQUIRE(!ConsoleReservationEntrySelected(false, true));
    SX_REQUIRE(!ConsoleReservationEntrySelected(true, false));
    SX_REQUIRE(!ConsoleReservationEntrySelected(false, false));

    // Entry-side resolution of the in-process flag, matching the boot
    // resolver's precedence: explicit flag, then --mode, then environment,
    // then the interactive default (in-process).
    SX_REQUIRE(EntrySelectsInProcess(true, false, "", "0"));
    SX_REQUIRE(EntrySelectsInProcess(true, false, "child", nullptr));
    SX_REQUIRE(!EntrySelectsInProcess(false, true, "interactive", "1"));
    SX_REQUIRE(!EntrySelectsInProcess(false, true, "", nullptr));
    SX_REQUIRE(!EntrySelectsInProcess(false, false, "child", "1"));
    SX_REQUIRE(!EntrySelectsInProcess(false, false, "child-process", nullptr));
    SX_REQUIRE(EntrySelectsInProcess(false, false, "interactive", "0"));
    SX_REQUIRE(!EntrySelectsInProcess(false, false, "", "0"));
    SX_REQUIRE(!EntrySelectsInProcess(false, false, "", "off"));
    SX_REQUIRE(!EntrySelectsInProcess(false, false, "", "false"));
    SX_REQUIRE(EntrySelectsInProcess(false, false, "", "on"));
    SX_REQUIRE(EntrySelectsInProcess(false, false, "", ""));
    SX_REQUIRE(EntrySelectsInProcess(false, false, "", nullptr));
    SX_REQUIRE(EntrySelectsInProcess(false, false, "", "not-a-bool"));

    // A child-process run reserves nothing in the parent, even with the switch
    // armed: no allocator call and no log line.
    {
        FakeAllocator allocator;
        ConsoleReservationTable table(allocator.Backend());
        SX_REQUIRE(ReserveConsoleRangesForEntry(table, true, false) == 0);
        SX_REQUIRE(allocator.reserve_calls == 0);
        SX_REQUIRE(allocator.lines.empty());
        SX_REQUIRE(table.reserve_attempts() == 0);
    }
    // A switch-off in-process run also leaves every path unchanged.
    {
        FakeAllocator allocator;
        ConsoleReservationTable table(allocator.Backend());
        SX_REQUIRE(ReserveConsoleRangesForEntry(table, false, true) == 0);
        SX_REQUIRE(allocator.reserve_calls == 0);
        SX_REQUIRE(allocator.lines.empty());
    }

    // The default process table is unarmed: releasing a range reserves and
    // releases nothing, and the process entry step with the switch unset
    // reserves nothing either.
    const ConsoleReservationEntry& title = blackwall::runtime::ProcessConsoleReservation().entry(
        ConsoleReservationPurpose::TitleImage);
    SX_REQUIRE(title.outcome == ConsoleReservationOutcome::Pending);
    SX_REQUIRE(!ReleaseConsoleRange(ConsoleReservationPurpose::TitleImage));
    SX_REQUIRE(ReserveConsoleRangesAtEntry(false) == 0);
}

void TestReservationOrderBeforeWindowAndDevice() {
    FakeAllocator allocator;
    ConsoleReservationTable table(allocator.Backend());
    const uint64_t title_bytes =
        static_cast<uint64_t>(kGuestLimit - kGuestBase);
    SX_REQUIRE(static_cast<uint64_t>(kConsoleReservationRows[0].bytes) == title_bytes);

    // The entry step reserves every row before anything else in the process
    // asks for a window or a device. The first such requests are appended to
    // the same ordered trace.
    const size_t reserved = ReserveConsoleRangesForEntry(table, true, true);
    allocator.events.push_back("window-request");
    allocator.events.push_back("device-request");

    SX_REQUIRE(reserved == 2);
    SX_REQUIRE(allocator.reserve_calls == 2);
    SX_REQUIRE(allocator.release_calls == 0);
    // Rows reserve in table order: the title image range first, then the
    // low-4 GiB cushion.
    SX_REQUIRE(IndexOf(allocator.events, "reserve:title-image") == 0);
    SX_REQUIRE(IndexOf(allocator.events, "reserve:low4g-cushion") == 1);
    SX_REQUIRE(IndexOf(allocator.events, "reserve:low4g-cushion") <
               IndexOf(allocator.events, "window-request"));
    SX_REQUIRE(IndexOf(allocator.events, "reserve:low4g-cushion") <
               IndexOf(allocator.events, "device-request"));
    SX_REQUIRE(IndexOf(allocator.events, "window-request") <
               IndexOf(allocator.events, "device-request"));

    // The allocator was asked for the fixed title image window and for a
    // below-4-GiB cushion of the default size.
    SX_REQUIRE(table.entry(ConsoleReservationPurpose::TitleImage).outcome ==
               ConsoleReservationOutcome::Reserved);
    SX_REQUIRE(table.entry(ConsoleReservationPurpose::TitleImage).reserved_base ==
               static_cast<uint64_t>(kGuestBase));
    SX_REQUIRE(table.entry(ConsoleReservationPurpose::TitleImage).row->bytes == title_bytes);
    SX_REQUIRE(table.entry(ConsoleReservationPurpose::Low4gCushion).outcome ==
               ConsoleReservationOutcome::Reserved);
    SX_REQUIRE(table.entry(ConsoleReservationPurpose::Low4gCushion).reserved_base == 0x20000000ull);
    SX_REQUIRE(table.reserved_count() == 2);
    SX_REQUIRE(table.refused_count() == 0);
    SX_REQUIRE(table.reserve_attempts() == 2);

    // One outcome line per range plus one summary line naming every range and
    // its result.
    SX_REQUIRE(allocator.lines.size() == 3);
    SX_REQUIRE(Contains(allocator.lines[0], "[Blackwall][console] range=title-image"));
    SX_REQUIRE(Contains(allocator.lines[0], "base=0x0000000140000000"));
    SX_REQUIRE(Contains(allocator.lines[0], "bytes=134217728"));
    SX_REQUIRE(Contains(allocator.lines[0], "outcome=reserved"));
    SX_REQUIRE(Contains(allocator.lines[1], "[Blackwall][console] range=low4g-cushion"));
    SX_REQUIRE(Contains(allocator.lines[1], "base=0x0000000020000000"));
    SX_REQUIRE(Contains(allocator.lines[1], "bytes=536870912"));
    SX_REQUIRE(Contains(allocator.lines[1], "outcome=reserved"));
    SX_REQUIRE(Contains(allocator.lines[2], "[Blackwall][console] reservation reserved=2 refused=0"));
    SX_REQUIRE(Contains(allocator.lines[2], "ranges=title-image:reserved,low4g-cushion:reserved"));
    SX_REQUIRE(table.summary_line() == allocator.lines[2]);

    // Reserving again leaves the held ranges and the log alone.
    SX_REQUIRE(table.ReserveAll() == 2);
    SX_REQUIRE(allocator.reserve_calls == 2);
    SX_REQUIRE(allocator.lines.size() == 3);
}

void TestRefusedRangeIsLoggedAndDoesNotAbort() {
    // A range the allocator cannot reserve records its reason, writes its one
    // refusal line and lets the rows after it run.
    {
        FakeAllocator allocator;
        allocator.title_answer = nullptr;
        ConsoleReservationTable table(allocator.Backend());
        SX_REQUIRE(table.ReserveAll() == 1);
        SX_REQUIRE(allocator.reserve_calls == 2);
        const ConsoleReservationEntry& title =
            table.entry(ConsoleReservationPurpose::TitleImage);
        SX_REQUIRE(title.outcome == ConsoleReservationOutcome::Refused);
        SX_REQUIRE(!title.reason.empty());
        SX_REQUIRE(title.reserved_base == 0);
        SX_REQUIRE(Contains(title.reason, "reserve failed"));
        SX_REQUIRE(table.entry(ConsoleReservationPurpose::Low4gCushion).outcome ==
                   ConsoleReservationOutcome::Reserved);
        SX_REQUIRE(table.refused_count() == 1);
        SX_REQUIRE(allocator.lines.size() == 3);
        SX_REQUIRE(Contains(allocator.lines[0], "range=title-image"));
        SX_REQUIRE(Contains(allocator.lines[0], "outcome=refused"));
        SX_REQUIRE(Contains(allocator.lines[0], "reason=\"reserve failed\""));
        SX_REQUIRE(Contains(allocator.lines[2], "reservation reserved=1 refused=1"));
        SX_REQUIRE(Contains(allocator.lines[2], "ranges=title-image:refused,low4g-cushion:reserved"));
        // A refused row is not attempted again, and nothing was reserved for it.
        SX_REQUIRE(table.ReserveAll() == 1);
        SX_REQUIRE(allocator.reserve_calls == 2);
    }

    // A fixed-base request answered at another address is handed back and
    // refused, with its own reason.
    {
        FakeAllocator allocator;
        allocator.title_answer = reinterpret_cast<void*>(static_cast<uintptr_t>(0x150000000ull));
        ConsoleReservationTable table(allocator.Backend());
        SX_REQUIRE(table.ReserveAll() == 1);
        const ConsoleReservationEntry& title =
            table.entry(ConsoleReservationPurpose::TitleImage);
        SX_REQUIRE(title.outcome == ConsoleReservationOutcome::Refused);
        SX_REQUIRE(Contains(title.reason, "allocator answered another base"));
        SX_REQUIRE(allocator.release_calls == 1);
        SX_REQUIRE(allocator.last_released == 0x150000000ull);
        SX_REQUIRE(!allocator.last_released_below_4g);
    }

    // An answer outside the low-4-GiB bound is handed back and refused too.
    {
        FakeAllocator allocator;
        allocator.cushion_answer = reinterpret_cast<void*>(static_cast<uintptr_t>(0x100000000ull));
        ConsoleReservationTable table(allocator.Backend());
        SX_REQUIRE(table.ReserveAll() == 1);
        const ConsoleReservationEntry& cushion =
            table.entry(ConsoleReservationPurpose::Low4gCushion);
        SX_REQUIRE(cushion.outcome == ConsoleReservationOutcome::Refused);
        SX_REQUIRE(Contains(cushion.reason, "outside the low 4 GiB limit"));
        SX_REQUIRE(allocator.release_calls == 1);
        SX_REQUIRE(allocator.last_released == 0x100000000ull);
        SX_REQUIRE(allocator.last_released_below_4g);
        SX_REQUIRE(table.entry(ConsoleReservationPurpose::TitleImage).outcome ==
                   ConsoleReservationOutcome::Reserved);
    }
}

void TestReleaseWhenGuestAllocationCommitsAndIdempotent() {
    FakeAllocator allocator;
    ConsoleReservationTable table(allocator.Backend());
    SX_REQUIRE(table.ReserveAll() == 2);

    // The loader commits the guest image at its preferred base: the title
    // image range is given back right before, once.
    SX_REQUIRE(table.Release(ConsoleReservationPurpose::TitleImage));
    SX_REQUIRE(allocator.release_calls == 1);
    SX_REQUIRE(allocator.last_released == static_cast<uint64_t>(kGuestBase));
    SX_REQUIRE(!allocator.last_released_below_4g);
    SX_REQUIRE(table.entry(ConsoleReservationPurpose::TitleImage).outcome ==
               ConsoleReservationOutcome::Released);
    SX_REQUIRE(table.entry(ConsoleReservationPurpose::TitleImage).reserved_base == 0);
    SX_REQUIRE(table.reserved_count() == 1);

    // The release path is idempotent: a second release answers false and does
    // not call the allocator again.
    SX_REQUIRE(!table.Release(ConsoleReservationPurpose::TitleImage));
    SX_REQUIRE(allocator.release_calls == 1);
    SX_REQUIRE(table.reserved_count() == 1);

    // The remaining cushion row releases once; then ReleaseAll is a no-op.
    SX_REQUIRE(table.ReleaseAll() == 1);
    SX_REQUIRE(allocator.release_calls == 2);
    SX_REQUIRE(allocator.last_released == 0x20000000ull);
    SX_REQUIRE(allocator.last_released_below_4g);
    SX_REQUIRE(table.entry(ConsoleReservationPurpose::Low4gCushion).outcome ==
               ConsoleReservationOutcome::Released);
    SX_REQUIRE(table.reserved_count() == 0);
    SX_REQUIRE(table.ReleaseAll() == 0);
    SX_REQUIRE(allocator.release_calls == 2);

    // A pending row is never handed to the allocator on release.
    {
        FakeAllocator never_reserved;
        ConsoleReservationTable fresh(never_reserved.Backend());
        SX_REQUIRE(!fresh.Release(ConsoleReservationPurpose::TitleImage));
        SX_REQUIRE(never_reserved.release_calls == 0);
    }

    // A failed allocator release keeps the range held, so a later call can try
    // again.
    {
        FakeAllocator failing;
        failing.release_ok = false;
        ConsoleReservationTable stuck(failing.Backend());
        SX_REQUIRE(stuck.ReserveAll() == 2);
        SX_REQUIRE(!stuck.Release(ConsoleReservationPurpose::TitleImage));
        SX_REQUIRE(failing.release_calls == 1);
        SX_REQUIRE(stuck.entry(ConsoleReservationPurpose::TitleImage).outcome ==
                   ConsoleReservationOutcome::Reserved);
        SX_REQUIRE(stuck.entry(ConsoleReservationPurpose::TitleImage).reserved_base ==
                   static_cast<uint64_t>(kGuestBase));
        SX_REQUIRE(stuck.reserved_count() == 2);
    }

    // The guest no-room path of #526 releases the cushion outside the table:
    // the table notes it without a second allocator call, and the later table
    // release answers false.
    {
        FakeAllocator guest;
        ConsoleReservationTable noted(guest.Backend());
        SX_REQUIRE(noted.ReserveAll() == 2);
        noted.NoteReleasedByGuest(ConsoleReservationPurpose::Low4gCushion);
        SX_REQUIRE(noted.entry(ConsoleReservationPurpose::Low4gCushion).outcome ==
                   ConsoleReservationOutcome::Released);
        SX_REQUIRE(noted.reserved_count() == 1);
        SX_REQUIRE(!noted.Release(ConsoleReservationPurpose::Low4gCushion));
        SX_REQUIRE(guest.release_calls == 0);
        // Once the remaining range is released, a note changes nothing; and a
        // note on a range that was never reserved changes nothing either.
        SX_REQUIRE(noted.Release(ConsoleReservationPurpose::TitleImage));
        SX_REQUIRE(guest.release_calls == 1);
        noted.NoteReleasedByGuest(ConsoleReservationPurpose::TitleImage);
        SX_REQUIRE(noted.entry(ConsoleReservationPurpose::TitleImage).outcome ==
                   ConsoleReservationOutcome::Released);
        SX_REQUIRE(noted.reserved_count() == 0);
        FakeAllocator never;
        ConsoleReservationTable pending(never.Backend());
        pending.NoteReleasedByGuest(ConsoleReservationPurpose::Low4gCushion);
        SX_REQUIRE(pending.entry(ConsoleReservationPurpose::Low4gCushion).outcome ==
                   ConsoleReservationOutcome::Pending);
        SX_REQUIRE(never.release_calls == 0);
    }
}

}  // namespace

int main() {
    TestSwitchAndEntrySelection();
    TestReservationOrderBeforeWindowAndDevice();
    TestRefusedRangeIsLoggedAndDoesNotAbort();
    TestReleaseWhenGuestAllocationCommitsAndIdempotent();
    std::printf("test_console_reservation_order: all checks passed\n");
    return 0;
}
