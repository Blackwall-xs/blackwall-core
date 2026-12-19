// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #423: the stub and COM slot impact counter.
//
// Pure logic: no boot, no device and no guest image. The test drives the counter
// directly, checks the aggregation across repeated hits, the two rankings, the
// summary text, the bounded entry table and recent-call ring, the caller RVA
// normalization, the hand-off into the crash report and the crash path's
// non-blocking read while another thread holds the counter's lock.

#include "blackwall/runtime/impact_counter.h"

#include "blackwall/runtime/crash_report.h"
#include "sx_check.h"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace blackwall {

// Test-only access to the table lock, so the test can hold it on another thread:
// that is the state a faulting thread leaves behind when it dies inside Record.
struct ImpactCounterTestAccess {
    static std::mutex& Mutex(ImpactCounter& counter) { return counter.mutex_; }
};

}  // namespace blackwall

namespace {

using blackwall::CallerRvaFromAddress;
using blackwall::FormatGlobalImpactSummary;
using blackwall::GlobalImpactCounter;
using blackwall::ImpactCallRecord;
using blackwall::ImpactCounter;
using blackwall::ImpactEntry;
using blackwall::ImpactKind;

void TestAggregation() {
    ImpactCounter counter;
    const uint64_t call_one[4] = {0x11, 0x22, 0x33, 0x44};
    const uint64_t call_two[4] = {0x99, 0x88, 0x77, 0x66};

    counter.Record(ImpactKind::StubExport, "mod.dll!ExportA", 0x100, true, call_one, 4);
    counter.Record(ImpactKind::StubExport, "mod.dll!ExportA", 0x200, true, call_two, 4);
    counter.Record(ImpactKind::StubExport, "mod.dll!ExportA", 0x300, false, call_two, 2);
    counter.Record(ImpactKind::ComSlotNotImpl, "Device::vtable[81]", 0x400, true, call_one, 3);
    counter.Record(ImpactKind::ComSlotNotImpl, "Device::vtable[81]", 0x500, true, nullptr, 0);
    counter.Record(ImpactKind::ComSlotInvalidArg, "Device::vtable[86]", 0x600, true, call_two, 4);

    SX_REQUIRE(counter.EntryCount() == 3);
    SX_REQUIRE(counter.TotalCalls() == 6);
    SX_REQUIRE(counter.DroppedCalls() == 0);

    const std::vector<ImpactEntry> snapshot = counter.Snapshot();
    SX_REQUIRE(snapshot.size() == 3);
    const ImpactEntry* export_a = nullptr;
    const ImpactEntry* slot_81 = nullptr;
    const ImpactEntry* slot_86 = nullptr;
    for (const ImpactEntry& entry : snapshot) {
        if (entry.name == "mod.dll!ExportA") export_a = &entry;
        if (entry.name == "Device::vtable[81]") slot_81 = &entry;
        if (entry.name == "Device::vtable[86]") slot_86 = &entry;
    }
    SX_REQUIRE(export_a != nullptr);
    SX_REQUIRE(slot_81 != nullptr);
    SX_REQUIRE(slot_86 != nullptr);

    // Three hits on the first site: count 3, first sequence 1, last sequence 3,
    // and the caller RVA and arguments of the last hit only.
    SX_REQUIRE(export_a->kind == ImpactKind::StubExport);
    SX_REQUIRE(export_a->calls == 3);
    SX_REQUIRE(export_a->first_sequence == 1);
    SX_REQUIRE(export_a->last_sequence == 3);
    SX_REQUIRE(export_a->last_caller_rva == 0x300);
    SX_REQUIRE(!export_a->last_caller_in_guest);
    SX_REQUIRE(export_a->last_args[0] == 0x99);
    SX_REQUIRE(export_a->last_args[1] == 0x88);
    SX_REQUIRE(export_a->last_args[2] == 0);
    SX_REQUIRE(export_a->last_args[3] == 0);

    // The second site's last hit passed no arguments, so the key args are zero.
    SX_REQUIRE(slot_81->kind == ImpactKind::ComSlotNotImpl);
    SX_REQUIRE(slot_81->calls == 2);
    SX_REQUIRE(slot_81->last_caller_rva == 0x500);
    SX_REQUIRE(slot_81->last_caller_in_guest);
    SX_REQUIRE(slot_81->last_args[0] == 0);
    SX_REQUIRE(slot_81->last_args[3] == 0);

    SX_REQUIRE(slot_86->kind == ImpactKind::ComSlotInvalidArg);
    SX_REQUIRE(slot_86->calls == 1);
    SX_REQUIRE(slot_86->last_caller_rva == 0x600);
    SX_REQUIRE(slot_86->last_args[3] == 0x66);
}

void TestRanking() {
    ImpactCounter counter;
    // Export A: twice, last at sequence 4.
    counter.Record(ImpactKind::StubExport, "a.dll!A", 0x10, true, nullptr, 0);
    counter.Record(ImpactKind::StubExport, "b.dll!B", 0x20, true, nullptr, 0);
    counter.Record(ImpactKind::StubExport, "a.dll!A", 0x11, true, nullptr, 0);
    counter.Record(ImpactKind::StubExport, "b.dll!B", 0x21, true, nullptr, 0);
    counter.Record(ImpactKind::StubExport, "b.dll!B", 0x22, true, nullptr, 0);
    counter.Record(ImpactKind::StubExport, "b.dll!B", 0x23, true, nullptr, 0);
    counter.Record(ImpactKind::StubExport, "b.dll!B", 0x24, true, nullptr, 0);
    counter.Record(ImpactKind::ComSlotNotImpl, "c::vtable[3]", 0x30, true, nullptr, 0);
    counter.Record(ImpactKind::ComSlotNotImpl, "c::vtable[3]", 0x31, true, nullptr, 0);

    const std::vector<ImpactEntry> by_frequency = counter.RankedByFrequency();
    SX_REQUIRE(by_frequency.size() == 3);
    SX_REQUIRE(by_frequency[0].name == "b.dll!B");
    SX_REQUIRE(by_frequency[0].calls == 5);
    // Two sites with two calls each: the more recently hit one ranks first.
    SX_REQUIRE(by_frequency[1].name == "c::vtable[3]");
    SX_REQUIRE(by_frequency[2].name == "a.dll!A");

    const std::vector<ImpactEntry> by_recency = counter.RankedByRecency();
    SX_REQUIRE(by_recency.size() == 3);
    SX_REQUIRE(by_recency[0].name == "c::vtable[3]");
    SX_REQUIRE(by_recency[0].last_sequence == 9);
    SX_REQUIRE(by_recency[1].name == "b.dll!B");
    SX_REQUIRE(by_recency[2].name == "a.dll!A");
}

void TestSummaryText() {
    ImpactCounter counter;
    SX_REQUIRE(counter.FormatSummary().empty());

    const uint64_t args[4] = {0x1, 0x2, 0x0, 0x0};
    counter.Record(ImpactKind::ComSlotNotImpl, "Device::vtable[81]", 0x1234, true, args, 2);
    counter.Record(ImpactKind::ComSlotNotImpl, "Device::vtable[81]", 0x1234, true, args, 2);
    counter.Record(ImpactKind::StubExport, "mod.dll!ExportA", 0x2000, false, args, 2);

    const std::string summary = counter.FormatSummary();
    SX_REQUIRE(summary.find("[Blackwall][impact] 3 call(s) across 2 site(s), 0 dropped") !=
               std::string::npos);
    SX_REQUIRE(summary.find("ranked by frequency:") != std::string::npos);
    SX_REQUIRE(summary.find("ranked by recency:") != std::string::npos);
    SX_REQUIRE(summary.find("#1 count=2 kind=com-slot-e_notimpl") != std::string::npos);
    SX_REQUIRE(summary.find("last_caller_rva=0x1234 (guest)") != std::string::npos);
    SX_REQUIRE(summary.find("last_args=0x1 0x2 0x0 0x0") != std::string::npos);
    SX_REQUIRE(summary.find("name=Device::vtable[81]") != std::string::npos);
    SX_REQUIRE(summary.find("kind=stub") != std::string::npos);
    SX_REQUIRE(summary.find("last_caller_rva=0x2000 (host)") != std::string::npos);

    // max_rows caps each ranking separately.
    const std::string capped = counter.FormatSummary(1);
    SX_REQUIRE(capped.find("#1 count=2") != std::string::npos);
    SX_REQUIRE(capped.find("[Blackwall][impact]   #2") == std::string::npos);

    // Issue #774: the fixed-buffer form the crash report uses carries the same
    // text byte for byte, and answers 0 and an empty buffer when nothing was
    // recorded.
    char fixed[4096] = {};
    const size_t fixed_length = counter.FormatSummaryNonBlockingFixed(20, fixed, sizeof(fixed));
    SX_REQUIRE(std::string(fixed) == summary);
    SX_REQUIRE(fixed_length == summary.size());
    const size_t capped_length = counter.FormatSummaryNonBlockingFixed(1, fixed, sizeof(fixed));
    SX_REQUIRE(std::string(fixed) == capped);
    SX_REQUIRE(capped_length == capped.size());
    ImpactCounter empty;
    char untouched[16] = {};
    SX_REQUIRE(empty.FormatSummaryNonBlockingFixed(8, untouched, sizeof(untouched)) == 0u);
    SX_REQUIRE(untouched[0] == '\0');
}

void TestBoundedTableAndRing() {
    ImpactCounter counter;
    for (size_t i = 0; i < ImpactCounter::kMaxEntries + 5; ++i) {
        const std::string name = "mod.dll!Export" + std::to_string(i);
        counter.Record(ImpactKind::StubExport, name, 0x100 + i, true, nullptr, 0);
    }
    SX_REQUIRE(counter.EntryCount() == ImpactCounter::kMaxEntries);
    SX_REQUIRE(counter.TotalCalls() == ImpactCounter::kMaxEntries + 5);
    SX_REQUIRE(counter.DroppedCalls() == 5);
    // The header counts the per-site calls and names the dropped ones apart,
    // with the total every recorded call adds up to.
    SX_REQUIRE(counter.FormatSummary().find("[Blackwall][impact] " +
                                                std::to_string(ImpactCounter::kMaxEntries) +
                                                " call(s) across " +
                                                std::to_string(ImpactCounter::kMaxEntries) +
                                                " site(s), 5 dropped (total " +
                                                std::to_string(ImpactCounter::kMaxEntries + 5) +
                                                ")") != std::string::npos);

    const std::vector<ImpactCallRecord> recent = counter.RecentCalls();
    SX_REQUIRE(recent.size() == ImpactCounter::kRecentCapacity);
    SX_REQUIRE(recent.front().sequence == ImpactCounter::kMaxEntries + 5);
    SX_REQUIRE(recent.front().name == "mod.dll!Export" + std::to_string(ImpactCounter::kMaxEntries + 4));
    SX_REQUIRE(recent.back().sequence ==
               ImpactCounter::kMaxEntries + 5 - ImpactCounter::kRecentCapacity + 1);

    counter.Reset();
    SX_REQUIRE(counter.EntryCount() == 0);
    SX_REQUIRE(counter.TotalCalls() == 0);
    SX_REQUIRE(counter.DroppedCalls() == 0);
    SX_REQUIRE(counter.RecentCalls().empty());
    SX_REQUIRE(counter.FormatSummary().empty());
}

void TestConcurrentAggregation() {
    ImpactCounter counter;
    constexpr int kThreads = 4;
    constexpr int kCallsPerThread = 500;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&counter, t]() {
            for (int i = 0; i < kCallsPerThread; ++i) {
                const uint64_t args[3] = {static_cast<uint64_t>(t), static_cast<uint64_t>(i), 0};
                counter.Record(ImpactKind::StubExport, "mod.dll!Shared", 0x1000, true, args, 3);
            }
        });
    }
    for (std::thread& thread : threads) thread.join();

    SX_REQUIRE(counter.EntryCount() == 1);
    SX_REQUIRE(counter.TotalCalls() == kThreads * kCallsPerThread);
    const std::vector<ImpactEntry> snapshot = counter.Snapshot();
    SX_REQUIRE(snapshot.size() == 1);
    SX_REQUIRE(snapshot[0].calls == kThreads * kCallsPerThread);
    SX_REQUIRE(snapshot[0].last_sequence == kThreads * kCallsPerThread);
    SX_REQUIRE(counter.RecentCalls().size() == ImpactCounter::kRecentCapacity);
}

void TestCallerRvaNormalization() {
    // A synthetic guest address: only the window boundaries come from the
    // crash report's shared constants, never a title's own offset.
    constexpr uintptr_t kSyntheticGuestRva = 0x1234;
    bool in_guest = false;
    SX_REQUIRE(CallerRvaFromAddress(blackwall::kGuestBase + kSyntheticGuestRva, &in_guest) ==
               kSyntheticGuestRva);
    SX_REQUIRE(in_guest);

    in_guest = true;
    SX_REQUIRE(CallerRvaFromAddress(0, &in_guest) == 0);
    SX_REQUIRE(!in_guest);

    // A low address outside the guest window is kept as it is.
    SX_REQUIRE(CallerRvaFromAddress(0x40, &in_guest) == 0x40);
    SX_REQUIRE(!in_guest);
}

// Holds a counter's table lock on its own thread until the guard is destroyed.
class HeldCounterLock {
public:
    explicit HeldCounterLock(ImpactCounter& counter)
        : mutex_(blackwall::ImpactCounterTestAccess::Mutex(counter)) {
        thread_ = std::thread([this]() {
            mutex_.lock();
            locked_.store(true, std::memory_order_release);
            while (!release_.load(std::memory_order_acquire)) std::this_thread::yield();
            mutex_.unlock();
        });
        while (!locked_.load(std::memory_order_acquire)) std::this_thread::yield();
    }

    ~HeldCounterLock() {
        release_.store(true, std::memory_order_release);
        thread_.join();
    }

    HeldCounterLock(const HeldCounterLock&) = delete;
    HeldCounterLock& operator=(const HeldCounterLock&) = delete;

private:
    std::mutex& mutex_;
    std::atomic<bool> locked_{false};
    std::atomic<bool> release_{false};
    std::thread thread_;
};

void TestCrashPathNeverBlocksOnTheCounterLock() {
    ImpactCounter local;
    local.Record(ImpactKind::StubExport, "mod.dll!ExportLocked", 0x40, true, nullptr, 0);
    {
        HeldCounterLock held(local);
        const std::string note = local.FormatSummaryNonBlocking(8);
        SX_REQUIRE(note.find("[Blackwall][impact]") != std::string::npos);
        SX_REQUIRE(note.find("lock was held by the faulting thread") != std::string::npos);
        SX_REQUIRE(note.find("mod.dll!ExportLocked") == std::string::npos);
        // Issue #774: the fixed form gives the same single note line.
        char fixed_note[512] = {};
        const size_t fixed_length =
            local.FormatSummaryNonBlockingFixed(8, fixed_note, sizeof(fixed_note));
        SX_REQUIRE(std::string(fixed_note) == note);
        SX_REQUIRE(fixed_length == note.size());
    }
    // Once the lock is free the non-blocking read returns the full summary, so
    // the note only shows up while the lock is actually held elsewhere.
    SX_REQUIRE(local.FormatSummaryNonBlocking(8).find("mod.dll!ExportLocked") !=
               std::string::npos);

    // The crash report uses the non-blocking read: with the global counter's
    // lock held on another thread it still formats, the note stands in for the
    // impact block and the rest of the report is intact.
    ImpactCounter& global = GlobalImpactCounter();
    global.Reset();
    global.Record(ImpactKind::StubExport, "mod.dll!ExportCrashLocked", 0x3210, true, nullptr, 0);
    {
        HeldCounterLock held(global);
        const std::string crash = blackwall::FormatCrashReport("impact counter lock test", nullptr);
        SX_REQUIRE(crash.find("impact counter lock test") != std::string::npos);
        SX_REQUIRE(crash.find("[Blackwall][impact]") != std::string::npos);
        SX_REQUIRE(crash.find("lock was held by the faulting thread") != std::string::npos);
        SX_REQUIRE(crash.find("mod.dll!ExportCrashLocked") == std::string::npos);
    }
    // With the lock free again the crash report carries the row.
    SX_REQUIRE(blackwall::FormatCrashReport("impact counter lock test", nullptr)
                   .find("mod.dll!ExportCrashLocked") != std::string::npos);
    // The blocking read still works for the exit path and unit tests.
    SX_REQUIRE(FormatGlobalImpactSummary(8).find("mod.dll!ExportCrashLocked") != std::string::npos);
    global.Reset();
}

void TestCrashReportHandOff() {
    ImpactCounter& global = GlobalImpactCounter();
    global.Reset();
    const uint64_t args[4] = {0x7, 0x8, 0x0, 0x0};
    global.Record(ImpactKind::StubExport, "mod.dll!ExportCrash", 0x3210, true, args, 2);
    SX_REQUIRE(FormatGlobalImpactSummary().find("mod.dll!ExportCrash") != std::string::npos);
    const std::string crash = blackwall::FormatCrashReport("impact counter test", nullptr);
    SX_REQUIRE(crash.find("[Blackwall][impact]") != std::string::npos);
    SX_REQUIRE(crash.find("mod.dll!ExportCrash") != std::string::npos);
    SX_REQUIRE(crash.find("last_caller_rva=0x3210 (guest)") != std::string::npos);
    global.Reset();
    // With nothing counted the crash report carries no impact block.
    SX_REQUIRE(blackwall::FormatCrashReport("impact counter test", nullptr)
                   .find("[Blackwall][impact]") == std::string::npos);
}

}  // namespace

int main() {
    TestAggregation();
    TestRanking();
    TestSummaryText();
    TestBoundedTableAndRing();
    TestConcurrentAggregation();
    TestCallerRvaNormalization();
    TestCrashPathNeverBlocksOnTheCounterLock();
    TestCrashReportHandOff();
    return 0;
}
