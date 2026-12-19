// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #423: a lightweight impact counter for the calls that keep a boot from
// running cleanly: stubbed DLL exports and unimplemented or refused `d3d12_xs`
// COM vtable slots. The gate is the `BLACKWALL_IMPACT_STATS` environment
// variable, read once; a run without it pays one cached bool test per call and
// records nothing.
//
// With the gate on, each distinct site keeps an atomic call count, the caller
// RVA of its last hit, the key arguments that came with that hit and the
// sequence number of its most recent call. A bounded ring holds the most recent
// calls as they arrived. The summary is ranked by frequency and by recency and
// is written at process exit, or appended to the crash report when a run dies.
//
// Nothing here names a title, a package, a capture or a guest offset: a key is
// built by the caller from the export or the interface and slot it names.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace blackwall {

// What a counted site is.
enum class ImpactKind : uint8_t {
    StubExport = 0,        // a stubbed DLL export
    ComSlotNotImpl = 1,    // a COM vtable slot answered E_NOTIMPL
    ComSlotInvalidArg = 2, // a COM vtable slot refused with E_INVALIDARG
};

// Short stable label for a kind, as the summary prints it.
const char* ImpactKindLabel(ImpactKind kind) noexcept;

// One aggregated counter, copied out of the atomics as a value.
struct ImpactEntry {
    ImpactKind kind = ImpactKind::StubExport;
    std::string name;
    uint64_t calls = 0;
    uint64_t last_caller_rva = 0;
    bool last_caller_in_guest = false;
    uint64_t last_args[4] = {0, 0, 0, 0};
    uint64_t first_sequence = 0;
    uint64_t last_sequence = 0;
};

// One call kept in the recent-call ring.
struct ImpactCallRecord {
    uint64_t sequence = 0;
    ImpactKind kind = ImpactKind::StubExport;
    std::string name;
    uint64_t caller_rva = 0;
    bool caller_in_guest = false;
    uint64_t args[4] = {0, 0, 0, 0};
};

// A bounded, mutex-guarded table of counters with atomic fields and a bounded
// ring of the most recent calls. The table is capped at kMaxEntries distinct
// sites; a call that does not fit is still kept in the ring and counted as
// dropped in the summary header so a cap never hides traffic silently.
class ImpactCounter {
public:
    static constexpr size_t kMaxEntries = 256;
    static constexpr size_t kRecentCapacity = 128;
    static constexpr size_t kDefaultSummaryRows = 20;

    ImpactCounter() = default;
    ~ImpactCounter() = default;
    ImpactCounter(const ImpactCounter&) = delete;
    ImpactCounter& operator=(const ImpactCounter&) = delete;

    // Counts one call of the site `(kind, name)`. `caller_rva` is already
    // normalized (see CallerRvaFromAddress). `args` may be null; at most the
    // first four words are kept as the site's key arguments.
    void Record(ImpactKind kind, const std::string& name, uintptr_t caller_rva,
                bool caller_in_guest, const uint64_t* args, size_t arg_count);

    // Cold reads: each takes the table lock and copies the atomics to values.
    std::vector<ImpactEntry> Snapshot() const;
    // Highest call count first; ties broken by the most recent hit.
    std::vector<ImpactEntry> RankedByFrequency() const;
    // Most recent hit first; ties broken by call count.
    std::vector<ImpactEntry> RankedByRecency() const;
    // Recent-call ring, newest first.
    std::vector<ImpactCallRecord> RecentCalls() const;

    // The ranked summary as text. Empty when nothing was recorded. The format
    // is stable and line-oriented; max_rows caps each ranking separately.
    std::string FormatSummary(size_t max_rows = kDefaultSummaryRows) const;
    // The same summary without waiting for the table lock. A crash report is
    // formatted by the thread that has already faulted, and that thread may
    // hold the lock inside Record; when the lock is held elsewhere the returned
    // text is a single note line instead of a summary. Used only by the
    // crash-report path; tests and the exit path use FormatSummary.
    std::string FormatSummaryNonBlocking(size_t max_rows = kDefaultSummaryRows) const;
    // Issue #774: the same text written into a fixed buffer with no heap
    // allocation, for the crash report's fixed formatting path. Never waits for
    // the table lock: when it is held the single note line stands in. Bounded
    // per name to 95 characters, writes nothing and returns 0 when nothing was
    // recorded, and is not reentrant (static scratch).
    size_t FormatSummaryNonBlockingFixed(size_t max_rows, char* out, size_t capacity) const;

    void Reset();
    uint64_t TotalCalls() const;
    size_t EntryCount() const;
    uint64_t DroppedCalls() const;

private:
    struct Slot {
        ImpactKind kind = ImpactKind::StubExport;
        std::string name;
        std::atomic<uint64_t> calls{0};
        std::atomic<uint64_t> last_caller_rva{0};
        std::atomic<uint8_t> last_caller_in_guest{0};
        std::atomic<uint64_t> last_args[4] = {};
        std::atomic<uint64_t> first_sequence{0};
        std::atomic<uint64_t> last_sequence{0};
    };

    static std::string IndexKey(ImpactKind kind, const std::string& name);

    // Callers hold mutex_.
    std::vector<ImpactEntry> SnapshotLocked() const;
    std::string FormatSummaryLocked(size_t max_rows) const;

    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<Slot>> entries_;
    std::unordered_map<std::string, size_t> index_;
    std::vector<ImpactCallRecord> recent_;
    size_t recent_head_ = 0;
    uint64_t next_sequence_ = 1;
    uint64_t total_calls_ = 0;
    uint64_t dropped_calls_ = 0;

    friend struct ImpactCounterTestAccess;
};

// True only when BLACKWALL_IMPACT_STATS is set to "1". The value is read once
// per process.
bool ImpactStatsEnabled();

// Turns a raw caller address into the RVA the summary prints. An address in
// the guest window subtracts kGuestBase and sets `out_in_guest`; an address in
// the host's main module subtracts its load base; anything else is kept as it
// is. `out_in_guest` may be null.
uintptr_t CallerRvaFromAddress(uintptr_t address, bool* out_in_guest = nullptr);

// The process-wide counter the stubs, the shim and the crash report share.
ImpactCounter& GlobalImpactCounter();

// Records one call into the global counter when the gate is on. `caller_address`
// is the raw caller address (for example the return address the shim captured);
// it is normalized here. Installs the exit summary on first use. No-op when the
// gate is off.
void RecordImpact(ImpactKind kind, const std::string& name, uintptr_t caller_address,
                  const uint64_t* args, size_t arg_count);

// Ranked summary of the global counter; empty when nothing was recorded. Takes
// the table lock, so it is for unit tests and the exit path.
std::string FormatGlobalImpactSummary(size_t max_rows = ImpactCounter::kDefaultSummaryRows);

// Ranked summary of the global counter for the crash-report path. Never waits
// for the table lock: when the faulting thread holds it, the result is a single
// note line saying the summary is unavailable.
std::string FormatGlobalImpactSummaryNonBlocking(
    size_t max_rows = ImpactCounter::kDefaultSummaryRows);

// Issue #774: the allocation-free form of FormatGlobalImpactSummaryNonBlocking,
// for the crash report's fixed path. Returns the bytes written (NUL-terminated).
size_t FormatGlobalImpactSummaryNonBlockingFixed(char* out, size_t capacity,
                                                 size_t max_rows);

// Writes the global summary to stderr when it is not empty.
void EmitGlobalImpactSummary();

}  // namespace blackwall
