// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// The periodic all-thread stack sampler for bring-up forensics.
//
// Where the bring-up watchdog answers "is something deadlocked", the sampler
// answers "what is every thread doing over time". It is the tool for a boot
// whose worker threads appear but never start their loops: sampled every few
// seconds, the stacks name the spawn sites that ran, the loop bodies that
// never ran, and the wait every idle worker parks in.
//
// Opt-in by environment (BLACKWALL_THREAD_SAMPLE_MS), passive otherwise, and
// read-only: the walk suspends each thread for one CONTEXT and resumes it, the
// same capture the watchdog and the crash report already do.

namespace blackwall::runtime {

/// The sample interval in milliseconds taken from BLACKWALL_THREAD_SAMPLE_MS
/// (0 when the variable is absent, empty, or not a positive number).
unsigned ThreadSampleIntervalMs();

/// Starts the sampler when the environment asks for it. Returns true when the
/// sampler thread is running afterwards. Calling it again while it runs
/// returns true without starting a second thread.
bool StartThreadSampler();

/// Stops the sampler and joins its thread. Safe to call when it never started.
void StopThreadSampler();

/// True between a successful StartThreadSampler and StopThreadSampler.
bool ThreadSamplerRunning();

/// Formats one sample (the header line plus one line per thread) into `out`.
/// Exposed for the test: the same text the background thread writes to stderr.
/// Returns the bytes written, and `thread_count` the threads walked.
size_t FormatThreadSample(char* out, size_t cap, unsigned* thread_count);

// ---------------------------------------------------------------------------
// Issue #1010: the shared-memory wait-holder attribution probe
// ---------------------------------------------------------------------------
//
// A stack sample names where a blocked thread sits, not who owns what it is
// waiting on. This probe answers the second half: every synchronization wait
// records one edge (waiter thread, wait kind, the contended object, and the
// current holder thread with the holder's RVA) into a fixed ring that lives in
// a named shared-memory region, so a diagnostic reader in the same process or
// another one can attribute each blocked waiter to its active holder without
// allocating and without taking a lock.
//
// The whole probe sits behind the class B switch BLACKWALL_WAIT_HOLDER_PROBE
// (exact 1, off by default). With the switch off RecordWaitEdge is one
// relaxed atomic load and a return: no wait-holder ring region is mapped, no
// edge recorded. The arming state is shared across the modules of the process
// (blackwall.exe and every shim DLL), so arming in one arms all of them.

/// The kind of synchronization wait one edge records.
enum class WaitEdgeKind : uint32_t {
    kMutex = 0,    // a mutex or critical section acquisition
    kCondvar = 1,  // a condition-variable wait
    kFence = 2,    // a GPU or submission fence wait
    kLimiter = 3,  // a limiter, budget or admission gate wait
    kIo = 4,       // a blocking file or pipe I/O wait
};
inline constexpr uint32_t kWaitEdgeKindCount = 5;

/// One ring slot: a synchronization wait edge linking a blocked waiter to the
/// current holder of the object it waits on.
struct WaitEdge {
    uint64_t sequence = 0;   // 1-based publish order of this edge
    uint32_t waiter_tid = 0;
    uint32_t holder_tid = 0;
    uint32_t kind = 0;       // a WaitEdgeKind value
    uint32_t held = 0;       // 1 when a holder was attributed, 0 otherwise
    uint64_t lock_id = 0;    // opaque contended-object token
    uint64_t waiter_rva = 0; // wait call site, base-relative
    uint64_t holder_rva = 0; // holder's active frame, base-relative
    uint64_t waited_us = 0;  // wait duration in microseconds, when known
};

/// A blocked waiter resolved to its current holder.
struct WaitHolderAttribution {
    uint64_t sequence = 0;
    uint32_t waiter_tid = 0;
    uint32_t holder_tid = 0;
    WaitEdgeKind kind = WaitEdgeKind::kMutex;
    uint64_t lock_id = 0;
    uint64_t waiter_rva = 0;
    uint64_t holder_rva = 0;
    uint64_t waited_us = 0;
};

/// Slots the process-wide shared ring holds.
inline constexpr uint32_t kDefaultWaitHolderRingSlots = 64;

/// The name of a wait kind as one lowercase word ("mutex", "condvar",
/// "fence", "limiter", "io"), or "unknown" outside the enumeration.
const char* WaitEdgeKindName(WaitEdgeKind kind);

/// Parses a wait kind word (case-sensitive, the names above). Answers false
/// and leaves `out` untouched when the word names no kind.
bool ParseWaitEdgeKind(const std::string& name, WaitEdgeKind* out);

/// A fixed ring of wait edges mapped in a named shared-memory region. The
/// region carries a small header (magic, version, slot count, published head
/// and rotated-out count) followed by `slots` WaitEdge rows; a second Open of
/// the same name maps the same bytes, so a reader attaches without copying.
/// Writes and reads allocate nothing.
class WaitHolderRing {
public:
    // The shared region's own header layout, defined in the .cpp. Public only
    // so the layout checks in the implementation can name it.
    struct Header;

    WaitHolderRing() = default;
    ~WaitHolderRing();
    WaitHolderRing(const WaitHolderRing&) = delete;
    WaitHolderRing& operator=(const WaitHolderRing&) = delete;

    /// Maps (or creates) the named shared region with `slots` edge rows.
    /// Answers false when the name is empty or too long, when the slot count
    /// is outside [2, 4096], or when the platform mapping fails; a region
    /// another writer created with a different slot count or version is
    /// refused rather than reused.
    bool Open(const std::string& shared_name, uint32_t slots);
    void Close();

    bool valid() const { return region_ != nullptr; }
    const std::string& shared_name() const { return name_; }
    uint32_t slots() const;

    /// Records one wait edge in the next ring slot and publishes it. Allocates
    /// nothing and takes no lock. `holder_tid` of 0 records an unattributed
    /// wait (`held` stays 0); any holder_thread records `held` 1 with its RVA.
    void Record(WaitEdgeKind kind, uint32_t waiter_tid, uint64_t lock_id,
                uint32_t holder_tid, uint64_t holder_rva, uint64_t waiter_rva,
                uint64_t waited_us);

    /// Copies the ring's edges oldest first into `out`, at most `cap` rows and
    /// at most `slots` rows, answering the rows copied.
    size_t Snapshot(WaitEdge* out, size_t cap) const;

    /// Resolves a blocked waiter to its active holder: the newest edge of that
    /// waiter that named one. Answers false when the waiter has no attributed
    /// edge in the ring.
    bool Attribute(uint32_t waiter_tid, WaitHolderAttribution* out) const;

    /// Collects the distinct blocked waiters whose newest attributed edge
    /// names `holder_tid`, busy waiters included, at most `cap` rows. Answers
    /// the rows written.
    size_t WaitersOf(uint32_t holder_tid, WaitHolderAttribution* out, size_t cap) const;

    /// The total edges published into the ring, and the number of edges that
    /// rotated out of the ring before being read.
    uint64_t Recorded() const;
    uint64_t Dropped() const;

private:
    Header* header_ = nullptr;
    WaitEdge* edges_ = nullptr;
    void* region_ = nullptr;
    size_t region_bytes_ = 0;
#if defined(_WIN32)
    void* mapping_ = nullptr;
#endif
    std::string name_;
};

/// True when BLACKWALL_WAIT_HOLDER_PROBE is exactly "1". Read once per process.
bool WaitHolderProbeEnabled();

/// Arms or disarms the process-wide probe explicitly, for a test or a caller
/// that already resolved the switch. Internal callers read the environment
/// through WaitHolderProbeEnabled once and keep the flag in step here.
void SetWaitHolderProbeArmed(bool armed);

/// The process-wide shared ring: the ring named "blackwall-wait-holder-<pid>",
/// mapped on first use while the switch is on. An invalid ring when the switch
/// is off or the mapping failed.
WaitHolderRing& SharedWaitHolderRing();

/// The zero-overhead record entry point: with the probe off this is one
/// relaxed atomic load and a return; with it on the edge lands in the
/// process-wide shared ring.
void RecordWaitEdge(WaitEdgeKind kind, uint32_t waiter_tid, uint64_t lock_id,
                    uint32_t holder_tid, uint64_t holder_rva, uint64_t waiter_rva,
                    uint64_t waited_us);

/// The process id the shared ring's default name carries.
uint32_t WaitHolderProcessId();

}  // namespace blackwall::runtime
