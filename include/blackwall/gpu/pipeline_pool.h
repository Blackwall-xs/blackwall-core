// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F9 - pipelines are compiled on a worker pool, and a wait for one is bounded.
//
// A title that streams creates pipelines in batches of hundreds. Compiling each
// one on the title's own thread turns that batch into a frame-time hitch, and
// compiling it twice because a warm-up already had it is a second hitch for
// nothing. The pool here is the middle: a compile is submitted to a worker, the
// title's thread waits for it once and only for as long as the run allows
// (`BLACKWALL_PIPELINE_WAIT_MS`), and a compile that is not done by then is
// built on the calling thread instead of being waited for again. Every later
// request for the same state skips the wait.
//
// A state that fails to compile is remembered as bad, across runs, in a small
// journal file. A bad state is never waited for again: it is reported at once
// and the caller compiles (or refuses) it on its own thread. A state whose
// compile took longer than a threshold is remembered as slow, so a run can say
// which pipelines are responsible for the hitches it still sees.
//
// The pipeline book is the record a run leaves behind for the offline warm-up:
// one line per state the run built, naming the state and the shader bytes it
// was built from. `warm-pipeline-cache` reads it, cuts it into shards, and
// translates the shaders it names in several worker processes at once, so a
// later boot finds them in the cache instead of paying for them in a frame.
//
// Nothing here reads a title, and no value in this header comes from one.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/pipeline_startup_limits.h"
#include "blackwall/gpu/pso_seh_guard.h"

namespace blackwall::gpu {

// The bounded wait, in milliseconds, and the switches that reach the shim
// through the environment. The shim is a DLL with its own copy of this library,
// so the runner publishes these before any title or shim is loaded.
inline constexpr std::string_view kPipelineWaitEnvVar = "BLACKWALL_PIPELINE_WAIT_MS";
inline constexpr std::string_view kPipelineWorkersEnvVar = "BLACKWALL_PIPELINE_WORKERS";
inline constexpr std::string_view kPipelineBookEnvVar = "BLACKWALL_PIPELINE_BOOK";
// Issue #576: the in-run preload switch. Exact "1" arms the preload of the
// recorded pipeline book at device creation; unset, empty or any other value
// leaves device creation unchanged.
inline constexpr std::string_view kPipelineWarmupEnvVar = "BLACKWALL_PIPELINE_WARMUP";

// The switch reader: true only for the exact spelling "1".
bool PipelineWarmupFromValue(const char* value);
// Issue #642: the shader-family pre-request switch. Exact "1" arms the
// pre-request of a pipeline's recorded shader siblings on the pool; unset,
// empty, "0" or any other spelling leaves every submission unchanged.
inline constexpr std::string_view kPipelineFamilyPrefetchEnvVar =
    "BLACKWALL_PIPELINE_FAMILY_PREFETCH";
// The most sibling pipeline keys one shader family keeps and pre-requests. A
// key past the cap is dropped and counted, never queued.
inline constexpr uint32_t kMaxShaderFamilySiblings = 64;
// True only for the exact spelling "1"; anything else leaves the pre-request
// off.
bool PipelineFamilyPrefetchFromValue(const char* value);

// Issue #593: the per-frame compile wait budget and the free-memory gate for
// large compiles. All three switches are class B and off by default: unset,
// empty, zero or an unparsable value leaves every wait and compile the call it
// was. The frame budget bounds how long one frame's pooled waits may park in
// total; the memory gate refuses a compile at or above the size class while
// the host's free memory is below the reserve, and names the reason.
inline constexpr std::string_view kPipelineFrameBudgetEnvVar =
    "BLACKWALL_PIPELINE_FRAME_BUDGET_MS";
inline constexpr std::string_view kPipelineMemoryReserveEnvVar =
    "BLACKWALL_PIPELINE_MEMORY_RESERVE_MB";
inline constexpr std::string_view kPipelineLargeCompileEnvVar =
    "BLACKWALL_PIPELINE_LARGE_COMPILE_KB";
// Ceilings of the plain-decimal switches: a larger value is capped.
inline constexpr uint32_t kMaxPipelineFrameBudgetMs = 60000;
inline constexpr uint32_t kMaxPipelineMemoryReserveMb = 1048576;
inline constexpr uint32_t kMaxPipelineLargeCompileKb = 1048576;
// The size class a compile must reach to be gated when the run names no class:
// 1 MiB of shader bytecode.
inline constexpr uint64_t kDefaultLargeCompileBytes = 1024ull * 1024ull;

// The wait a run gets without asking: five seconds. The pool is armed by
// default (i378), so graphics-state creation runs on the pool's workers and not
// on the calling thread. `kPipelineWaitEnvVar` set to `0` restores the old
// behaviour whole: every compile is the caller's own, exactly as every run did
// before this component existed.
inline constexpr uint32_t kDefaultPipelineWaitMs = 5000;
// The workers a pool starts with when the machine's sizing cannot be read and
// the run said nothing (see `SizePipelinePoolForMachine`).
inline constexpr uint32_t kDefaultPipelineWorkers = 2;
// The number of workers past which the pool stops growing, however wide the
// machine is. A pool wider than this costs more in driver contention than it
// saves in wall time, and the RAM band below never asks for more.
inline constexpr uint32_t kMaxPipelineWorkers = 24;
// A compile that took at least this long is remembered as slow.
inline constexpr uint64_t kDefaultSlowPipelineMicros = 2000;
// The strikes a state's compile may take before it is remembered as bad.
inline constexpr uint32_t kDefaultBadPipelineStrikes = 1;
// The journal file the bad and slow records are kept in, inside the directory
// the run names.
inline constexpr std::string_view kPipelineJournalFileName = "pipeline-journal.txt";
// The book file one run appends its records to, inside the book directory.
inline constexpr std::string_view kPipelineBookFileName = "pipeline-book.jsonl";
// The file name prefix of a recorded shader blob, followed by its hexadecimal
// digest and ".bin".
inline constexpr std::string_view kPipelineShaderPrefix = "shader-";

// Issue #575: the compute compiler containment switch. Exact "1" arms the
// containment: a compute pipeline compile that the guard catches as a driver
// compiler fault is answered with the named refusal BW_PSO_SEH_E_COMPILE_FAULT
// instead of E_FAIL, records the compute shape beside the faulting module and
// state digest, and the device records the failed state as refused so a later
// request for the same state is answered with the same refusal without calling
// the driver again. Any other value or unset leaves every compile the call it
// was before.
inline constexpr std::string_view kComputeFaultContainmentEnvVar =
    "BLACKWALL_COMPUTE_FAULT_CONTAINMENT";

// True only for the exact spelling "1"; anything else leaves containment off.
bool ComputeFaultContainmentFromValue(const char* value);

// How many refused compute states one device remembers.
inline constexpr uint32_t kDefaultPsoRefusalCap = 64;

// Issue #575: one refused compute state. The fields are the guard's own fault
// record plus the key the pipeline cache names the state by, so a diagnostic
// line or a test can read back the module, its RVA, the state and shader
// digests and the compute shape that faulted.
struct PsoRefusalRecord {
    uint64_t key = 0;
    uint64_t state_digest = 0;
    uint64_t shader_hash = 0;
    uint64_t fault_address = 0;
    uint64_t module_base = 0;
    uint64_t module_rva = 0;
    uint32_t fault_code = 0;
    uint32_t compute_shape = 0;
    char what[BW_PSO_SEH_WHAT_CHARS] = {};
    char module[BW_PSO_SEH_MODULE_CHARS] = {};
};

// Builds the refusal record from the guard's fault.
PsoRefusalRecord MakePsoRefusalRecord(uint64_t key, const BwPsoCompileFault& fault);

struct PsoRefusalTableStats {
    uint64_t recorded = 0;  // new keys inserted
    uint64_t hits = 0;      // lookups answered refused
    uint64_t evicted = 0;   // oldest keys dropped to make room at the cap
};

// Issue #575: the bounded per-device table of compute states the driver
// compiler faulted on. The table holds at most `cap` records in insertion order
// (oldest first), evicts the oldest at the cap and is safe to share between
// threads. A hit is what keeps a title that re-requests a faulted state from
// driving the driver compiler in a tight loop.
class PsoRefusalTable {
public:
    explicit PsoRefusalTable(uint32_t cap = kDefaultPsoRefusalCap);

    bool Record(uint64_t key, const PsoRefusalRecord& record);
    bool Find(uint64_t key, PsoRefusalRecord* out = nullptr) const;
    uint32_t size() const;
    uint32_t cap() const noexcept { return cap_; }
    PsoRefusalTableStats Stats() const;
    void Reset();

private:
    mutable std::mutex mutex_;
    std::vector<PsoRefusalRecord> entries_;
    uint32_t cap_ = kDefaultPsoRefusalCap;
    mutable PsoRefusalTableStats stats_{};
};

// Issue #753: the faulted-pipeline store. A key whose compile is contained as a
// fault is remembered across runs in a small fixed-size list beside the warm
// manifest, stamped with the warm cache identity digest (WarmCacheIdentity, in
// warm_manifest.h). The list is loaded at pool construction and answered as bad,
// so a later run refuses the key without a compile, and a changed identity drops
// the list. The whole store is behind BLACKWALL_PIPELINE_FAULTED_LIST (exact
// "1", off by default until measured).
inline constexpr std::string_view kPipelineFaultedListEnvVar = "BLACKWALL_PIPELINE_FAULTED_LIST";
inline constexpr std::string_view kPipelineFaultedListFileName = "pipeline-faulted.txt";
inline constexpr uint32_t kMaxFaultedPipelineKeys = 256;

// True only for the exact spelling "1"; anything else leaves the store off.
bool PipelineFaultedListArmedFromValue(const char* value);

struct PipelineFaultedListStats {
    uint64_t loaded = 0;          // keys read from a valid list under the current identity
    uint64_t skipped = 0;         // list files refused (torn, truncated, bad checksum, over-cap, other identity)
    uint64_t written = 0;         // atomic replaces that succeeded
    uint64_t evicted = 0;         // oldest keys dropped to make room at the cap
    uint64_t write_failures = 0;  // atomic replaces that failed
};

// One faulted-pipeline list on disk: at most `cap` keys in insertion order,
// oldest first, stamped with an identity digest, with a key count, a key byte
// length and an FNV-1a checksum. Load refuses a file whose header, key count,
// key length, checksum or identity does not hold, counting it as skipped and
// loading nothing; Add appends a new key, evicts the oldest at the cap and
// replaces the file atomically, counting the write. The store takes no lock of
// its own: a caller sharing it across threads serialises its own access.
class FaultedPipelineStore {
public:
    FaultedPipelineStore() = default;
    FaultedPipelineStore(std::string path, uint64_t identity,
                         uint32_t cap = kMaxFaultedPipelineKeys);

    // Reads the file at path(). False when absent, refused or another identity;
    // stats().loaded or stats().skipped records which. Replaces the in-memory
    // list either way.
    bool Load();
    // Appends key when it is not already present (evicting the oldest at the
    // cap) and writes the file atomically. False when there is no path, the key
    // is already present or the write failed.
    bool Add(uint64_t key);
    // Writes the current list atomically.
    bool Save();

    bool Contains(uint64_t key) const;
    std::vector<uint64_t> Keys() const;
    PipelineFaultedListStats Stats() const noexcept { return stats_; }
    const std::string& path() const noexcept { return path_; }
    uint64_t identity() const noexcept { return identity_; }
    uint32_t cap() const noexcept { return cap_; }
    bool armed() const noexcept { return !path_.empty(); }

private:
    std::string path_;
    uint64_t identity_ = 0;
    uint32_t cap_ = kMaxFaultedPipelineKeys;
    std::vector<uint64_t> keys_;
    PipelineFaultedListStats stats_;
};

// Issue #1229: the refusal journal. A state whose preload lift or translation
// fails is not remembered today, so every warm preload retries it and spends
// first-frame budget on a cost that cannot succeed until the translator
// changes. The journal is an additive record beside the warm book and the
// manifest, keyed on the translator identity digest and the state digest, and
// carrying the failure class, a bounded reason string that holds only names,
// counts and codes, and the number of times that state was refused. A preload
// entry that matches a record for the same translator identity is skipped and
// counted in `refused_previously` instead of retried; a changed translator
// identity makes the old records stale and the state is retried. The journal
// is a versioned text document with a header, a count and byte length, the
// base-16 record lines and an FNV-1a checksum, the same shape as the faulted
// list, so a torn, truncated or over-cap file is refused and counted.
inline constexpr std::string_view kPipelineRefusalJournalFileName = "pipeline-refusals.txt";
inline constexpr uint32_t kMaxPipelineRefusalRecords = 256;
inline constexpr uint32_t kMaxPipelineRefusalReasonChars = 96;

enum class PipelineRefusalClass : uint8_t {
    kNone = 0,
    kLiftFailed = 1,   // the translator refused the shader
    kMissingBlob = 2,  // the recorded shader blob is absent or unreadable
    kOther = 3,
};

// "none", "lift_failed", "missing_blob" or "other".
const char* PipelineRefusalClassName(PipelineRefusalClass refusal_class) noexcept;
// The failure class a failed status names: IoError is a missing blob, every
// other failure is a lift failure of the translator.
PipelineRefusalClass PipelineRefusalClassFromCode(StatusCode code) noexcept;
// True when `reason` holds at most kMaxPipelineRefusalReasonChars characters
// and every character is one of the bounded reason set (letters, digits and
// the separators '_', '-', '.', ':' and '='), so a reason can carry names,
// counts and codes but no path, message text or title string.
bool IsSafePipelineRefusalReason(std::string_view reason) noexcept;
// Replaces every character outside the bounded reason set and truncates to the
// maximum length; an empty reason becomes "unspecified".
std::string SanitizePipelineRefusalReason(std::string_view reason);
// The bounded reason for a failed status: the failure class name and the
// status code name, never the status message text.
std::string PipelineRefusalReasonFromStatus(const Status& status);

struct PipelineRefusalRecord {
    uint64_t translator_identity = 0;
    uint64_t state_digest = 0;
    PipelineRefusalClass failure_class = PipelineRefusalClass::kNone;
    std::string reason;
    uint32_t count = 0;
};

struct PipelineRefusalJournalStats {
    uint64_t loaded = 0;          // records read from a valid journal under this identity
    uint64_t stale = 0;           // records of another translator identity ignored on load
    uint64_t skipped = 0;         // journal files refused (torn, truncated, bad checksum, over-cap)
    uint64_t written = 0;         // atomic replaces that succeeded
    uint64_t evicted = 0;         // oldest records dropped to make room at the cap
    uint64_t write_failures = 0;  // atomic replaces that failed
};

// One refusal journal on disk: at most `cap` records in insertion order,
// oldest first, each keyed on translator identity and state digest. Load reads
// the file and keeps only the records whose translator identity equals this
// journal's; a record of another identity is stale and counted, and a file
// whose header, count, record lines or checksum do not hold is refused and
// counted. Record increments the count of an existing matching record or
// appends a new one (evicting the oldest at the cap) and writes the file
// atomically. Reset clears the records and removes the file. The journal is
// safe to share between threads.
class PipelineRefusalJournal {
public:
    PipelineRefusalJournal() = default;
    PipelineRefusalJournal(std::string path, uint64_t translator_identity,
                           uint32_t cap = kMaxPipelineRefusalRecords);

    bool Load();
    bool Save();
    bool Record(uint64_t state_digest, PipelineRefusalClass failure_class,
                std::string_view reason);
    bool Reset();

    bool Find(uint64_t state_digest, PipelineRefusalRecord* out = nullptr) const;
    std::vector<PipelineRefusalRecord> Records() const;
    PipelineRefusalJournalStats Stats() const;
    const std::string& path() const noexcept { return path_; }
    uint64_t translator_identity() const noexcept { return translator_identity_; }
    uint32_t cap() const noexcept { return cap_; }
    bool armed() const noexcept { return !path_.empty(); }

private:
    mutable std::mutex mutex_;
    std::string path_;
    uint64_t translator_identity_ = 0;
    uint32_t cap_ = kMaxPipelineRefusalRecords;
    std::vector<PipelineRefusalRecord> records_;
    PipelineRefusalJournalStats stats_;
};

// Issue #1229: clears the refusal journal beside the book in `directory`.
// True when the file was removed or was not present; false when no directory
// was named or the removal failed.
bool ResetPipelineRefusalJournal(const std::string& directory);

// ---------------------------------------------------------------------------
// i378: the pool width the machine decides
// ---------------------------------------------------------------------------
//
// A compile holds roughly 400-600 MB of driver working set while it runs, so a
// pool wider than the machine can carry turns a background compile burst into
// pagefile thrash. The steady width is three quarters of the logical
// processors, clamped to [2, kMaxPipelineWorkers]; the physical RAM then caps
// it: below 16 GiB four workers, below 24 six, below 32 eight, below 64
// sixteen, otherwise twenty-four. A machine whose numbers cannot be read falls
// to the smallest safe pool.

struct PipelinePoolSizing {
    uint32_t logical_processors = 0;
    uint64_t physical_ram_bytes = 0;
    uint32_t steady_workers = 0;   // three quarters of the cores, clamped
    uint32_t ram_cap_workers = 0;  // what the RAM band allows
    uint32_t workers = 0;          // the smaller of the two
    // The ceiling of the RAM band that set the cap, in GiB: 16, 24, 32 or 64.
    // Zero in the top band, where the RAM caps nothing and the cores decide.
    uint32_t ram_band_gib = 0;
};

// The pure part of the sizing, so the bands and the clamp are testable without
// a machine behind them. Zero cores or unreadable RAM falls to the smallest
// pool: two workers, capped by the under-16 GiB band.
PipelinePoolSizing SizePipelinePoolForMachine(uint32_t logical_processors,
                                              uint64_t physical_ram_bytes);

// The machine's own numbers.
struct PipelinePoolMachine {
    uint32_t logical_processors = 0;  // the core topology's logical processors
    uint64_t physical_ram_bytes = 0;  // GlobalMemoryStatusEx; zero when unreadable
};

// Reads them from the host: the logical processors `QueryHostTopology`
// reports and the physical RAM `GlobalMemoryStatusEx` answers.
PipelinePoolMachine QueryPipelinePoolMachine();

// ---------------------------------------------------------------------------
// Issue #1204: the low-RAM host class
// ---------------------------------------------------------------------------
//
// A host with little physical RAM needs a shorter idle release window, the
// spare-heap trimmer armed without asking, and a ceiling on the pipeline state
// bytes the book preload may hold. The class is keyed on the measured host
// physical RAM and derives all three limits; the switch is class B and accepts
// auto, on or off (default auto). With off, or on a host that is not low RAM,
// every derived limit keeps today's constants.

inline constexpr std::string_view kHostMemoryClassEnvVar = "BLACKWALL_HOST_MEMORY_CLASS";
// A host whose measured physical RAM is below 24 GiB is the low-RAM class. A
// 16 GiB host reports a little under 16 GiB, and 24 GiB is the next band the
// pool's RAM sizing uses. Zero (unreadable) stays the standard class.
inline constexpr uint64_t kHostMemoryLowRamThresholdBytes =
    24ull * 1024ull * 1024ull * 1024ull;
// Today's idle release window: the spare-heap trimmer's idle age, in seconds.
inline constexpr uint32_t kDefaultHostIdleReleaseSeconds = 5;
// The low-RAM class shortens the idle release window to two seconds.
inline constexpr uint32_t kLowRamHostIdleReleaseSeconds = 2;
// Today's held pipeline state byte ceiling is absent (zero, no class ceiling);
// the low-RAM class holds at most 512 MiB of the pipeline book's shader-bytes
// proxy.
inline constexpr uint64_t kDefaultHeldPipelineStateCeilingBytes = 0;
inline constexpr uint64_t kLowRamHeldPipelineStateCeilingBytes =
    512ull * 1024ull * 1024ull;

enum class HostMemoryClass : uint8_t { kStandard = 0, kLowRam = 1 };
// "standard" or "low-ram".
const char* HostMemoryClassName(HostMemoryClass host_class) noexcept;

enum class HostMemoryClassMode : uint8_t { kAuto = 0, kOn = 1, kOff = 2 };
// "auto", "on" or "off".
const char* HostMemoryClassModeName(HostMemoryClassMode mode) noexcept;
// auto, on or off, case-insensitive; unset, empty or any other value is auto.
HostMemoryClassMode HostMemoryClassModeFromValue(const char* value);
// The class the measured RAM describes: low RAM below the threshold.
HostMemoryClass ClassifyHostMemoryClass(uint64_t physical_ram_bytes) noexcept;

// The derived limits of one run.
struct HostMemoryClassLimits {
    HostMemoryClassMode mode = HostMemoryClassMode::kAuto;
    HostMemoryClass host_class = HostMemoryClass::kStandard;
    bool armed = false;  // the low-RAM class is applied
    uint32_t idle_release_seconds = kDefaultHostIdleReleaseSeconds;
    bool spare_heap_trim_arms = false;
    uint64_t held_pipeline_state_ceiling_bytes = kDefaultHeldPipelineStateCeilingBytes;
};

// Pure: on and off ignore the host and derive the low-RAM or today's limits;
// auto derives today's limits on a standard host and the tightened limits on a
// low-RAM one. Off on any host is today's constants.
HostMemoryClassLimits DeriveHostMemoryClassLimits(HostMemoryClassMode mode,
                                                  uint64_t physical_ram_bytes) noexcept;
// The same derivation from the switch text, read fresh.
HostMemoryClassLimits ResolveHostMemoryClassLimits(const char* switch_value,
                                                   uint64_t physical_ram_bytes);
// The host's physical RAM from GlobalMemoryStatusEx on Windows, zero elsewhere.
uint64_t QueryHostPhysicalRamBytes() noexcept;
// Reads the switch and the host RAM for this process and logs one
// `[Blackwall][host-memory]` line the first time it resolves.
HostMemoryClassLimits ResolveHostMemoryClassForProcess();
// One line naming the class and the derived limits.
std::string FormatHostMemoryClassLine(const HostMemoryClassLimits& limits);

// The worker count a run gets: an explicit, non-empty `override_value` (the
// text of `kPipelineWorkersEnvVar`) wins over the machine, with the clamps
// `PipelineWorkersFromValue` applies; an unreadable override falls to
// `kDefaultPipelineWorkers`; everything else is the machine's sizing.
uint32_t ResolvePipelineWorkers(const char* override_value, uint32_t logical_processors,
                                uint64_t physical_ram_bytes);

// Only a plain decimal number is a wait; anything else leaves the default.
uint32_t PipelineWaitMsFromValue(const char* value);

// Issue #593: the frame wait budget in milliseconds, 0 for off. A plain
// decimal above zero is capped at kMaxPipelineFrameBudgetMs; unset, empty, zero
// or an unparsable value keeps the gate off (zero).
uint32_t PipelineFrameBudgetMsFromValue(const char* value);
// The free-memory reserve in MiB, 0 for off; a plain decimal above zero is
// capped at kMaxPipelineMemoryReserveMb, and anything else keeps the gate off.
uint32_t PipelineMemoryReserveMbFromValue(const char* value);
// The large-compile size class in KiB. A plain decimal above zero is capped at
// kMaxPipelineLargeCompileKb; unset, empty, zero or an unparsable value keeps
// kDefaultLargeCompileBytes.
uint64_t PipelineLargeCompileBytesFromValue(const char* value);

// Issue #616: true on a thread the pool's worker loop is running, false on every
// other thread. A compile submitted from a worker and one submitted from the
// title's own thread are named apart by it in the stall log line.
bool OnPipelineWorkerThread() noexcept;
// The worker count a published value names, clamped to [1, kMaxPipelineWorkers].
uint32_t PipelineWorkersFromValue(const char* value);

// ---------------------------------------------------------------------------
// Issue #525: the in-flight driver compile job cap and the warm-up worker plan
// ---------------------------------------------------------------------------
//
// A driver compiler fault is more likely when several compiles run at once, so
// in-flight driver compile jobs are bounded to a single-digit cap (eight by
// default, `BLACKWALL_PIPELINE_COMPILE_JOBS` overrides it between 1 and 8).
// The gate below is the one process-wide bound: the shim holds a slot around
// the driver's CreateGraphicsPipelineState and CreateComputePipelineState calls,
// whether they run on a worker or on the caller's thread.

// The cap a published value names: a plain decimal between 1 and 8; anything
// else, zero included, keeps kDefaultCompileJobCap; a larger number is capped.
uint32_t CompileJobCapFromValue(const char* value);

class PipelineCompileJobGate {
public:
    explicit PipelineCompileJobGate(uint32_t cap = kDefaultCompileJobCap);
    PipelineCompileJobGate(const PipelineCompileJobGate&) = delete;
    PipelineCompileJobGate& operator=(const PipelineCompileJobGate&) = delete;

    // Blocks until one of the `cap()` slots is free, then takes it. A caller
    // that must release even when a structured exception unwinds through it
    // (the shim's guarded compile passes non-access-violation exceptions on)
    // calls Acquire/Release directly inside a `__finally`, because a C++
    // destructor-held slot does not run during SEH unwinding under /EHsc.
    //
    // Every holder owns one index in [0, cap()) whether or not it was told
    // which: Acquire takes a free index the way AcquireSlot does and Release
    // hands that index back, so the numbered flags, `in_flight_` and the cap
    // always agree and no index is ever held by two holders. Holding acquire
    // and release pairs is the caller's contract.
    void Acquire();
    void Release();

    // Issue #616: the same acquire, answering which of the cap's slots in
    // [0, cap()) the caller now holds, and the matching release by index. A
    // numbered holder counts against the same cap as an unnumbered one, and its
    // index stays its own until `ReleaseSlot` hands it back, so a refusal can
    // name the slot a parked compile still held. `ReleaseSlot` of an index that
    // is not held does nothing, which makes a second release harmless.
    uint32_t AcquireSlot();
    void ReleaseSlot(uint32_t slot);

    uint32_t cap() const noexcept { return cap_; }
    uint32_t in_flight();
    uint32_t peak();
    uint64_t acquisitions();
    uint64_t contended();

    // Issue #1109: lock-free mirrors of `in_flight_` and `acquisitions_` for a
    // reader on a device-removal path, which must neither wait on this gate's
    // mutex nor allocate. They are relaxed reads of an atomic written under
    // the same lock that guards the counters.
    uint32_t in_flight_fast() const noexcept {
        return in_flight_fast_.load(std::memory_order_relaxed);
    }
    uint64_t acquisitions_fast() const noexcept {
        return acquisitions_fast_.load(std::memory_order_relaxed);
    }

private:
    // Called with `mutex_` held. Takes the lowest free index, which always
    // exists while every holder owns one flag.
    uint32_t TakeFreeSlotLocked();

    std::mutex mutex_;
    std::condition_variable slots_cv_;
    uint32_t cap_ = kDefaultCompileJobCap;
    uint32_t in_flight_ = 0;
    uint32_t peak_ = 0;
    uint64_t acquisitions_ = 0;
    uint64_t contended_ = 0;
    std::atomic<uint32_t> in_flight_fast_{0};
    std::atomic<uint64_t> acquisitions_fast_{0};
    // One flag per slot, grown on the first acquire. Every holder of a slot,
    // numbered or not, owns exactly one true flag.
    std::vector<bool> slot_used_;
    // The indices the unnumbered Acquire holds, most recent last, so Release
    // clears the flag its own Acquire set.
    std::vector<uint32_t> unnamed_slots_;
};

// The worker plan of one warm-up burst. The request (0 means the machine's own
// sizing) is bounded by the machine's RAM band and by the compile job cap, so a
// wide host or an explicit count cannot ask for more workers than the memory
// bands and the driver compiler cap allow.
struct WarmupWorkerPlan {
    uint32_t requested = 0;
    uint32_t machine_workers = 0;
    uint32_t ram_cap_workers = 0;
    uint32_t job_cap = kDefaultCompileJobCap;
    uint32_t workers = 0;
};

WarmupWorkerPlan PlanWarmupWorkers(uint32_t requested_workers, uint32_t logical_processors,
                                   uint64_t physical_ram_bytes, uint32_t job_cap);
// The directory a book switch names, or an empty string. The switch's value is
// the directory itself, not a flag: a run that wants a book says where.
std::string PipelineBookFromValue(const char* value);

// Issue #839: how often a wait polls its supplied device-removed predicate,
// in milliseconds. The wait stays bounded by the caller's own wait: a poll
// never starts past the deadline, and with no predicate supplied the wait is
// the single bounded wait it was, with no poll at all. Zero is read as this
// default so a poll interval of zero cannot spin.
inline constexpr uint32_t kDefaultPipelineDevicePollMs = 25;

// The device-removed predicate a wait carries. It answers true when the device
// that runs the compile is gone. The wait path asks it outside the pool's lock,
// at most once per poll interval, and only while a thread is waiting on a
// compile that has not finished. A predicate that throws is read as false.
using PipelineDeviceRemovedPredicate = std::function<bool()>;

// What an `Await` decided.
enum class PipelineWait : uint8_t {
    kReady,       // the compile finished; the state can be used
    kTimedOut,    // the wait ran out; the caller compiles it itself
    kBad,         // the state is remembered as bad; do not wait for it
    kSkipped,     // no compile is tracked under this key
    kDeviceLost,  // Issue #839: the device was removed while this call waited
    kDeferred,    // Issue #593: the frame wait budget ran out; use it next frame
};

struct PipelineAwaitResult {
    PipelineWait outcome = PipelineWait::kSkipped;
    // True when this key had already used its one wait, so this call did not
    // wait at all.
    bool waited_before = false;
    // How long this call waited, in microseconds.
    uint64_t waited_us = 0;
};

// Issue #838: what a failed pipeline compile is attributed to. A pipeline fault
// is charged to the key being compiled; a device loss is not the pipeline's
// fault, records no strike and writes nothing to the faulted store.
enum class PipelineCompileFailure : uint8_t {
    kNone = 0,       // the compile succeeded
    kPipelineFault,  // the driver refused or faulted the pipeline being compiled
    kDeviceLost,     // the device running the compile was removed
};

// The device-lost query one compile carries. It is asked once, only after the
// compile fails, and answers true when the device that ran it is gone. An empty
// query makes every failure a pipeline fault, which is the behaviour before
// issue #838.
using PipelineDeviceLostQuery = std::function<bool()>;

// Classifies one compile result from its status and the query: a successful
// compile is kNone and never asks the query, a failed compile whose query
// answers true is kDeviceLost, and every other failure is kPipelineFault. A
// query that throws is read as false. Pure, so the decision is testable without
// a pool or a device.
PipelineCompileFailure ClassifyPipelineCompileFailure(const Status& status,
                                                      const PipelineDeviceLostQuery& device_lost);

// ---------------------------------------------------------------------------
// Issue #593: the per-frame compile wait budget and the free-memory gate
// ---------------------------------------------------------------------------
//
// A burst of pipeline compiles at the critical moment can hold a frame past its
// budget, and a large compile can pressure host memory while it runs. The gate
// below turns both into explicit policy: a per-frame wait budget that defers a
// still-compiling state to a later frame once the frame has parked long enough,
// and a free-memory gate that refuses a compile at or above a size class while
// the host's free memory is below a reserve. Both are off by default: with the
// limits at zero the gate answers as if it were absent and every wait and
// compile is the call it was.

// Why the gate deferred or refused a compile.
enum class CompileGateReason : uint8_t {
    kNone = 0,
    kWaitBudget = 1,     // the frame's compile wait budget is spent
    kMemoryReserve = 2,  // free memory below the reserve for a large compile
};
// "none", "wait-budget" or "memory-reserve".
const char* CompileGateReasonName(CompileGateReason reason) noexcept;

// The pure memory gate: a compile below the size class passes, a reserve of
// zero turns the gate off, an unknown free figure (zero) never refuses, and a
// compile at or above the size class whose free memory is below the reserve is
// refused as kMemoryReserve. A size class of zero is read as the default.
CompileGateReason EvaluateCompileMemoryGate(uint64_t compile_bytes,
                                            uint64_t free_memory_bytes,
                                            uint64_t large_compile_bytes,
                                            uint64_t memory_reserve_bytes) noexcept;

struct PipelineFrameGateLimits {
    uint32_t frame_budget_ms = 0;               // 0 = the wait budget is off
    uint64_t memory_reserve_bytes = 0;          // 0 = the memory gate is off
    uint64_t large_compile_bytes = kDefaultLargeCompileBytes;
};

struct PipelineFrameGateStats {
    uint64_t frames = 0;         // frame boundaries BeginFrame saw
    uint64_t waits = 0;          // pooled waits the budget admitted
    uint64_t wait_micros = 0;    // total time those waits spent parked
    uint64_t deferrals = 0;      // still-compiling states deferred to a later frame
    uint64_t gate_checks = 0;    // compiles asked of the memory gate
    uint64_t gate_passes = 0;    // compiles the memory gate admitted
    uint64_t gate_refusals = 0;  // large compiles the memory gate refused
};

// The free-memory figure the gate compares against the reserve, in bytes. Zero
// means unknown and never refuses a compile. A query that throws is read as
// zero.
using PipelineFreeMemoryQuery = std::function<uint64_t()>;
// The host's free physical memory, from GlobalMemoryStatusEx on Windows and
// zero (unknown) elsewhere.
uint64_t QueryHostPipelineFreeMemoryBytes();

// The gate one run's frame path shares. Thread-safe: the pool may ask from
// several waiting threads while the title's thread submits compiles. The
// limits are fixed at construction; only the frame state and the counters move.
class PipelineFrameGate {
public:
    explicit PipelineFrameGate(PipelineFrameGateLimits limits = {},
                               PipelineFreeMemoryQuery free_memory = {});
    PipelineFrameGate(const PipelineFrameGate&) = delete;
    PipelineFrameGate& operator=(const PipelineFrameGate&) = delete;

    // Starts a new frame: the spent wait clears and the deferral list is empty
    // again. Counters are cumulative for the run.
    void BeginFrame();

    // The memory gate for one compile, against the gate's own free-memory query
    // or a figure the caller measured. Records the check and its outcome and
    // answers kNone when the compile may go ahead, kMemoryReserve when refused.
    // The query runs outside the gate's lock. Both are called by AdmitCompile.
    CompileGateReason AdmitCompile(uint64_t compile_bytes);
    CompileGateReason AdmitCompileWithFreeMemory(uint64_t compile_bytes,
                                                 uint64_t free_memory_bytes);

    bool wait_budget_armed() const noexcept { return budget_us_ != 0; }
    bool memory_gate_armed() const noexcept { return memory_reserve_bytes_ != 0; }
    uint64_t frame_budget_us() const noexcept { return budget_us_; }
    uint64_t memory_reserve_bytes() const noexcept { return memory_reserve_bytes_; }
    uint64_t large_compile_bytes() const noexcept { return large_compile_bytes_; }

    // What the current frame's wait budget has left, in microseconds: zero once
    // the budget is spent, the full frame budget after BeginFrame, and the
    // whole range while the budget is off.
    uint64_t RemainingWaitBudgetMicros() const;
    uint64_t waited_this_frame_us() const;

    // Records one admitted wait: its duration comes off the frame's budget and
    // agrees with the stats.
    void NoteWait(uint64_t waited_us);
    // Records one still-compiling state deferred by the budget, in deferral
    // order.
    void NoteDeferral(uint64_t key);

    // The keys deferred since the last BeginFrame, in the order they deferred.
    std::vector<uint64_t> DeferredKeys() const;
    PipelineFrameGateStats Stats() const;

private:
    uint64_t budget_us_ = 0;
    uint64_t memory_reserve_bytes_ = 0;
    uint64_t large_compile_bytes_ = kDefaultLargeCompileBytes;
    PipelineFreeMemoryQuery free_memory_;
    mutable std::mutex mutex_;
    uint64_t waited_this_frame_us_ = 0;
    std::vector<uint64_t> deferred_keys_;
    PipelineFrameGateStats stats_;
};

// ---------------------------------------------------------------------------
// Issue #932: the deferred builds of a pooled compile
// ---------------------------------------------------------------------------
//
// A state the frame wait budget deferred is answered pending, and its build
// stays with the worker pool. The submitter's holder of the result is kept
// here under the pipeline key until the frame that answers ready takes it
// back, so a retry waits on the key's own worker build instead of compiling
// the state inline on the calling thread. The store is bounded: past `cap`
// keys the oldest key is dropped (its holder is released) and a later retry
// falls back to the compile-inline path it had before. Thread-safe.

inline constexpr uint32_t kDefaultDeferredBuildsCap = 32;

class PipelineDeferredBuilds {
public:
    explicit PipelineDeferredBuilds(uint32_t cap = kDefaultDeferredBuildsCap);
    PipelineDeferredBuilds(const PipelineDeferredBuilds&) = delete;
    PipelineDeferredBuilds& operator=(const PipelineDeferredBuilds&) = delete;

    // The holder kept for `key`, or an empty pointer when none is kept. Does
    // not remove it.
    std::shared_ptr<void> Find(uint64_t key) const;
    // Keeps `holder` under `key`, replacing a previous holder of that key. A
    // new key at the cap evicts the oldest kept key first.
    void Keep(uint64_t key, std::shared_ptr<void> holder);
    // Removes and returns the holder kept for `key`; empty when none is kept.
    std::shared_ptr<void> Take(uint64_t key);
    // Drops the holder kept for `key`, if any.
    void Forget(uint64_t key);

    uint32_t cap() const noexcept { return cap_; }
    uint32_t size() const;
    uint64_t kept() const;
    uint64_t taken() const;
    uint64_t evicted() const;

private:
    uint32_t cap_;
    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, std::shared_ptr<void>> holders_;
    std::deque<uint64_t> order_;
    uint64_t kept_ = 0;
    uint64_t taken_ = 0;
    uint64_t evicted_ = 0;
};

// Issue #932: what one pooled graphics compile does with its deferred-build
// holder once the frame-budget await has answered. The shim's compile path
// decides through `DecideDeferredBuild` and acts on the verdict, so the
// adopt/keep policy is testable without a device.
enum class DeferredBuildAction : uint8_t {
    // The holder carries the state the worker built: hand it to the caller and
    // take the holder out of the store.
    kTakeReady,
    // The holder's worker compile failed: forget the holder and report its hr.
    kFailBad,
    // The device was removed while waiting: forget the holder and report it.
    kFailDeviceLost,
    // This call's fresh holder was accepted by the pool: keep it and answer
    // pending, so the next retry adopts it.
    kKeepAndPending,
    // Keep nothing and answer pending: an adopted retry whose worker still runs,
    // or a fresh holder the pool refused (the key still belongs to an earlier
    // job, whose result lands in a holder the cap already evicted).
    kPending,
    // Nothing this call can take: compile on the calling thread.
    kCompileInline,
};

// Issue #932: the adopt/keep verdict for one awaited compile. `result_ready`
// names a holder whose worker compile already delivered its state,
// `deferred_retry` names a call that adopted a kept holder, and `submitted`
// names a call whose own fresh background compile the pool accepted. Only a
// fresh holder this call submitted is ever kept. Keeping a holder the pool
// refused would leave the key adopting a holder no worker fills, answering
// pending forever; a retry of such a key falls through to the inline compile.
inline DeferredBuildAction DecideDeferredBuild(PipelineWait outcome, bool result_ready,
                                               bool deferred_retry, bool submitted) {
    if (outcome == PipelineWait::kReady && result_ready) {
        return DeferredBuildAction::kTakeReady;
    }
    if (outcome == PipelineWait::kBad) return DeferredBuildAction::kFailBad;
    if (outcome == PipelineWait::kDeviceLost) return DeferredBuildAction::kFailDeviceLost;
    if (outcome == PipelineWait::kDeferred) {
        if (!deferred_retry && submitted) return DeferredBuildAction::kKeepAndPending;
        return DeferredBuildAction::kPending;
    }
    // A ready answer with no result this call can own, a spent key's pending
    // answer, a skip or a timeout: an adopted retry waits on the key again and
    // a fresh call compiles inline, the documented fallback.
    return deferred_retry ? DeferredBuildAction::kPending : DeferredBuildAction::kCompileInline;
}

// ---------------------------------------------------------------------------
// Issue #997: cull-chain PSO protection and multi-frame compile grace
// ---------------------------------------------------------------------------
//
// Two class B protections for the frame path. Dropping a depth-pyramid or
// occlusion-cull state corrupts visibility for the whole frame, so a state
// tagged with either culling role is marked non-droppable: the residency,
// warm-up and preload policies never name it for eviction or skip it while
// protection is armed. And a non-lasting graphics draw whose compile is still on
// its worker is held for a bounded frame or millisecond grace window instead of
// being dropped on first sight, so a worker that finishes inside the window
// promotes the draw and one that does not expires back to the existing fallback.
// Both are off by default; with the switches off every drop and skip decision is
// the one it was.

// The culling step one pipeline state belongs to.
enum class PsoChainRole : uint8_t {
    kNone = 0,
    kDepthPyramid = 1,
    kOcclusionCull = 2,
};

// "none", "depth-pyramid" or "occlusion-cull".
const char* PsoChainRoleName(PsoChainRole role) noexcept;
// True for either culling role: the state belongs to the cull chain.
bool IsCullChainRole(PsoChainRole role) noexcept;
// The class B switch: exact "1" arms cull-chain protection.
inline constexpr std::string_view kPsoCullChainProtectEnvVar =
    "BLACKWALL_PSO_CULL_CHAIN_PROTECT";
bool PsoCullChainProtectFromValue(const char* value);
// The pure drop policy: with protection off every state keeps the drop policy it
// had, and with it armed a cull-chain state may never be dropped or skipped.
bool PsoDropAllowed(PsoChainRole role, bool protection_armed) noexcept;

// The two compile-grace switches, both class B and off by default: unset, empty,
// zero or an unparsable value leaves a non-lasting draw dropped on first sight.
inline constexpr std::string_view kPipelineCompileGraceFramesEnvVar =
    "BLACKWALL_PIPELINE_COMPILE_GRACE_FRAMES";
inline constexpr std::string_view kPipelineCompileGraceMsEnvVar =
    "BLACKWALL_PIPELINE_COMPILE_GRACE_MS";
// Ceilings of the two plain-decimal switches: a larger value is capped.
inline constexpr uint32_t kMaxPipelineCompileGraceFrames = 120;
inline constexpr uint32_t kMaxPipelineCompileGraceMs = 60000;
// How many held draws the grace keeps at once; a further hold past the cap drops
// the oldest one and counts it expired.
inline constexpr uint32_t kDefaultCompileGraceHolds = 64;
uint32_t PipelineCompileGraceFramesFromValue(const char* value);
uint32_t PipelineCompileGraceMsFromValue(const char* value);

// What the compile grace decided for one non-lasting draw.
enum class CompileGraceOutcome : uint8_t {
    kOff = 0,        // the grace is off: the draw drops as it did before
    kProtected = 1,  // a cull-chain draw is never dropped
    kHeld = 2,       // the draw is held for a later frame inside the window
    kPromoted = 3,   // the compile finished inside the window: draw with it
    kExpired = 4,    // the window ran out: fall back to the drop as before
};
// "off", "protected", "held", "promoted" or "expired".
const char* CompileGraceOutcomeName(CompileGraceOutcome outcome) noexcept;

struct CompileGraceLimits {
    uint32_t max_frames = 0;  // 0 = the frame bound is off
    uint32_t grace_ms = 0;    // 0 = the millisecond bound is off
};

struct CompileGraceStats {
    uint64_t held = 0;             // draws held for a later frame
    uint64_t promoted = 0;         // held draws the compile finished for
    uint64_t expired = 0;          // held draws the window gave up on
    uint64_t protected_holds = 0;  // cull-chain draws protection refused to drop
    uint64_t evicted = 0;          // holds dropped because the hold cap was full
    uint64_t active = 0;           // draws held right now
};

// The bounded multi-frame compile grace for non-lasting graphics draws.
// Thread-safe. A caller that finds a draw's compile still on its worker asks
// Hold: the draw is held while the frame and millisecond window is open, and a
// Promote when the compile finishes inside the window answers kPromoted. One
// that outlives the window expires on the next BeginFrame, Poll, Hold or Promote
// and falls back to the drop policy the caller had before. With both limits zero
// the grace is off: an untagged draw answers kOff and no counter moves, except
// that a cull-chain draw under armed protection answers kProtected and is
// counted.
class PipelineCompileGrace {
public:
    PipelineCompileGrace(CompileGraceLimits limits = {},
                         bool cull_chain_protection_armed = false,
                         uint64_t max_holds = kDefaultCompileGraceHolds);
    PipelineCompileGrace(const PipelineCompileGrace&) = delete;
    PipelineCompileGrace& operator=(const PipelineCompileGrace&) = delete;

    bool armed() const noexcept { return limits_.max_frames != 0 || limits_.grace_ms != 0; }
    CompileGraceLimits limits() const noexcept { return limits_; }
    bool cull_chain_protection_armed() const noexcept { return cull_chain_protection_armed_; }
    uint64_t max_holds() const noexcept { return max_holds_; }

    // Starts a new frame at `now_ms` and expires every hold whose frame or
    // millisecond bound has run out, in hold order. Answers those keys.
    std::vector<uint64_t> BeginFrame(uint64_t now_ms);

    // One non-lasting draw whose compile is not ready yet. A cull-chain draw
    // under armed protection is never dropped and answers kProtected (counted as
    // a protected hold). A draw already held inside its window answers kHeld
    // without moving a counter; one whose window has run out expires and answers
    // kExpired. With the grace off an untagged draw answers kOff.
    CompileGraceOutcome Hold(uint64_t key, PsoChainRole role, uint64_t now_ms);

    // The compile for `key` finished: a held draw inside its window is promoted
    // and answers kPromoted, and the hold is dropped. A held draw past its window
    // expires and answers kExpired instead. A cull-chain draw answers kProtected;
    // any other key answers kOff.
    CompileGraceOutcome Promote(uint64_t key, PsoChainRole role);

    // Re-reads one held draw against the clock: kExpired once its window has run
    // out (the hold is dropped and counted), kHeld while it is open, kOff when
    // the key is not held.
    CompileGraceOutcome Poll(uint64_t key, uint64_t now_ms);

    // Whether `key` is held right now; moving no counter and expiring nothing.
    bool IsHeld(uint64_t key) const;
    std::vector<uint64_t> HeldKeys() const;
    uint64_t frame() const;
    CompileGraceStats Stats() const;
    void Clear();

private:
    struct HeldDraw {
        uint64_t frame = 0;
        uint64_t since_ms = 0;
    };

    bool WindowExpired(const HeldDraw& hold, uint64_t frame, uint64_t now_ms) const noexcept;
    // Called with the lock held.
    void EraseLocked(uint64_t key);

    CompileGraceLimits limits_{};
    bool cull_chain_protection_armed_ = false;
    uint64_t max_holds_ = kDefaultCompileGraceHolds;
    mutable std::mutex mutex_;
    uint64_t frame_ = 0;
    std::unordered_map<uint64_t, HeldDraw> holds_;
    std::deque<uint64_t> order_;
    mutable CompileGraceStats stats_{};
};

struct PipelinePoolStats {
    uint64_t submitted = 0;
    uint64_t compiled = 0;   // finished on a worker
    uint64_t failed = 0;     // finished on a worker and failed
    uint64_t skipped_bad = 0;  // submitted but refused because the key is bad
    uint64_t awaits = 0;
    uint64_t waits = 0;      // awaits that actually waited
    uint64_t timeouts = 0;
    uint64_t build_micros = 0;  // total compile time on the workers
    uint64_t slow_marks = 0;
    uint64_t bad_marks = 0;
    // Issue #753: the faulted-pipeline store counters (see FaultedPipelineStore).
    uint64_t faulted_loaded = 0;
    uint64_t faulted_skipped = 0;
    uint64_t faulted_written = 0;
    // Issue #838: compile failure attribution. `pipeline_faults` counts failed
    // compiles charged to the pipeline key; `device_lost_failures` counts failed
    // compiles attributed to a lost device (no strike, no faulted store write);
    // `device_lost_excluded` counts the keys excluded for the rest of this run by
    // device loss only, each left for the next run's single retry;
    // `device_lost_skips` counts submissions and caller compiles refused because
    // the key is excluded by device loss.
    uint64_t pipeline_faults = 0;
    uint64_t device_lost_failures = 0;
    uint64_t device_lost_excluded = 0;
    uint64_t device_lost_skips = 0;
    // Issue #839: the device-removed wait wake. `removal_wakes` counts awaits
    // answered with the device-removed status (the waiters a removal woke or
    // answered), and `poll_iterations` counts the device-removed predicate polls
    // the wait path ran. Neither moves when no thread waits on a compile or no
    // predicate was supplied.
    uint64_t removal_wakes = 0;
    uint64_t poll_iterations = 0;
    // Issue #593: `wait_micros` is the total time every await spent parked, in
    // microseconds, and `deferred` counts the awaits the frame wait budget
    // answered kDeferred. Both stay zero when no wait parks and no gate is used.
    uint64_t wait_micros = 0;
    uint64_t deferred = 0;
    // Issue #642: the shader-family pre-request counters. `family_hits` counts
    // first submissions that found a recorded shader family; `family_queued`
    // counts sibling compiles the pool accepted; `family_queue_refused` counts
    // sibling keys the pool declined to queue (already queued or finished, bad
    // in the journal, excluded by device loss, or a factory naming no compile);
    // `family_cap_spilled` counts keys dropped when their family already held
    // the 64-entry cap.
    uint64_t family_hits = 0;
    uint64_t family_queued = 0;
    uint64_t family_queue_refused = 0;
    uint64_t family_cap_spilled = 0;
    // Issue #1173: `pipeline_compile_throws` counts the pooled compiles that
    // faulted (the access-violation class the guard contains) or threw a C++
    // exception. Each one answers its parked waiters with the bad status and
    // marks its key bad at once; a clean compile never moves the counter.
    uint64_t pipeline_compile_throws = 0;
};

// Issue #642: one pipeline key and the shader identity whose family it belongs
// to. The identity is a shader digest the book and the shim both know (the
// vertex shader's console digest for a graphics state); zero names no family
// and is never indexed.
struct PipelineFamilyKey {
    uint64_t pipeline_key = 0;
    uint64_t shader_identity = 0;
    friend bool operator==(const PipelineFamilyKey&, const PipelineFamilyKey&) = default;
};

struct PipelineBookEntry;

// Issue #642: the bounded family index. Every pipeline key a run has seen, in
// the recorded pipeline book and in the live pipeline record, is filed under
// its shader identity so another state sharing the shader can be found on the
// first submission. A family holds at most `cap()` keys; a further key is
// dropped and counted in `cap_spilled()`. Safe to call from several threads.
class PipelineFamilyIndex {
public:
    explicit PipelineFamilyIndex(uint32_t max_siblings = kMaxShaderFamilySiblings);

    // Records one key. False when the key or identity is zero, the key is
    // already recorded or the family is at its cap; the cap case sets
    // `*spilled` when a pointer is given and increments `cap_spilled()`.
    bool Record(const PipelineFamilyKey& key, bool* spilled = nullptr);
    // Records the graphics entries of a pipeline book under their vertex
    // shader digest. Answers how many keys were added.
    uint64_t RecordBook(const std::vector<PipelineBookEntry>& book);

    // The bounded sibling lookup: up to `cap()` keys of the family other than
    // `exclude_key`, in record order.
    std::vector<uint64_t> Siblings(uint64_t shader_identity, uint64_t exclude_key) const;
    // The shader identity recorded for `pipeline_key`, or zero when unknown.
    uint64_t ShaderOf(uint64_t pipeline_key) const;
    size_t FamilySize(uint64_t shader_identity) const;
    size_t family_count() const;
    size_t pipeline_count() const;
    uint64_t cap_spilled() const;
    uint32_t cap() const noexcept { return max_siblings_; }
    void Clear();

private:
    uint32_t max_siblings_ = kMaxShaderFamilySiblings;
    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, std::vector<uint64_t>> families_;
    std::unordered_map<uint64_t, uint64_t> shader_of_;
    uint64_t cap_spilled_ = 0;
};

// ---------------------------------------------------------------------------
// Issue #996: constant-specialized PSO twins with runtime assumption guards
// ---------------------------------------------------------------------------
//
// A shader often branches on root constants or constant-buffer words that stay
// fixed across many draws. A specialized twin is a second compiled PSO kept
// beside the generic state under a recorded set of constant assumptions. The
// guard below keeps the recorded assumptions and the values observed on a
// command list in one plain value type, validates every assumption before a
// draw or dispatch, and selects the twin only when all of them still hold. A
// single mismatched assumption selects the generic PSO instead and is counted
// as a fallback, so the switch cannot change what a frame draws.
//
// The whole path is class B behind BLACKWALL_PIPELINE_CONST_SPECIALIZATION
// (exact "1"); with the switch off no twin is compiled, registered or selected
// and every counter stays zero. Nothing here names a title or a binding.

inline constexpr std::string_view kPipelineConstSpecializationEnvVar =
    "BLACKWALL_PIPELINE_CONST_SPECIALIZATION";
// How many assumption words one specialized twin records.
inline constexpr uint32_t kMaxConstantTwinAssumptions = 32;
// How many twins one generic PSO keeps when the caller permits more than one.
inline constexpr uint32_t kDefaultMaxConstantTwinsPerPso = 1;

// True only for the exact spelling "1"; anything else leaves the twins off.
bool PipelineConstSpecializationFromValue(const char* value);

// Where one assumed constant word comes from.
enum class PsoConstantSource : uint8_t {
    kRootConstant = 0,    // a 32-bit root constant at `slot`, `offset` dwords in
    kConstantBuffer = 1,  // a dword read from the constant buffer at `slot`
};

// One recorded constant assumption: the value the twin was compiled under.
struct PsoConstantAssumption {
    PsoConstantSource source = PsoConstantSource::kRootConstant;
    uint32_t slot = 0;
    uint32_t offset = 0;
    uint32_t value = 0;

    friend bool operator==(const PsoConstantAssumption&, const PsoConstantAssumption&) = default;
};

// Orders assumptions by source, slot and dword offset. Used by the snapshot and
// by normalization, so the same set always hashes to the same twin key.
bool PsoConstantAssumptionLess(const PsoConstantAssumption& lhs,
                               const PsoConstantAssumption& rhs) noexcept;

// Sorts and deduplicates assumptions; false when two entries name the same word
// with different values (a contradictory record is never a valid twin).
bool NormalizePsoConstantAssumptions(std::vector<PsoConstantAssumption>* assumptions);

// Stable 64-bit digest of a normalized assumption set.
uint64_t PsoConstantAssumptionDigest(const std::vector<PsoConstantAssumption>& assumptions);

// The key of one specialized twin: the generic state's key folded with the
// assumption digest. Two assumption sets that differ by one bit give two keys.
uint64_t PsoConstantTwinKey(uint64_t generic_key,
                            const std::vector<PsoConstantAssumption>& assumptions);

// The values observed for the constant words a command list has bound. The
// snapshot is a sorted set keyed by (source, slot, offset); setting a word twice
// keeps the latest value. Safe to copy and query without a lock.
class PsoConstantSnapshot {
public:
    void Clear();
    void Set(PsoConstantSource source, uint32_t slot, uint32_t offset, uint32_t value);
    void SetRange(PsoConstantSource source, uint32_t slot, uint32_t offset,
                  const uint32_t* values, size_t count);

    bool Read(PsoConstantSource source, uint32_t slot, uint32_t offset, uint32_t* out) const;
    bool Empty() const noexcept { return values_.empty(); }
    size_t size() const noexcept { return values_.size(); }

    // True when every assumption holds in this snapshot. On a mismatch, fills
    // `first_mismatch` with the first assumption whose word is absent or differs.
    bool Matches(const std::vector<PsoConstantAssumption>& assumptions,
                 PsoConstantAssumption* first_mismatch = nullptr) const;

    const std::vector<PsoConstantAssumption>& Values() const noexcept { return values_; }
    // The observed words as an assumption set, in normalized order, capped at
    // `max_count` (zero keeps every word).
    std::vector<PsoConstantAssumption> Assumptions(size_t max_count = 0) const;

private:
    std::vector<PsoConstantAssumption> values_;
};

// What one selection decided.
enum class ConstantTwinSelection : uint8_t {
    kDisabled = 0,      // the switch is off: bind the generic PSO, count nothing
    kNoTwin = 1,        // no twin is registered for this state
    kTwinHit = 2,       // every assumption held: bind the specialized twin
    kTwinFallback = 3,  // an assumption mismatched: bind the generic PSO
};

// "disabled", "no-twin", "twin-hit" or "twin-fallback".
const char* ConstantTwinSelectionName(ConstantTwinSelection selection) noexcept;

struct ConstantTwinDecision {
    ConstantTwinSelection outcome = ConstantTwinSelection::kDisabled;
    uintptr_t pso = 0;  // the handle the caller binds
    uint64_t twin_key = 0;
    bool has_mismatch = false;
    PsoConstantAssumption mismatch{};
};

struct ConstantTwinStats {
    uint64_t twins = 0;             // twins registered
    uint64_t hits = 0;              // selections that bound the twin
    uint64_t fallbacks = 0;         // selections that fell back to the generic state
    uint64_t no_twin = 0;           // selections with no twin registered
    uint64_t compiles = 0;          // specialized compiles requested
    uint64_t compile_failures = 0;  // specialized compiles that refused or built nothing
    uint64_t capacity_refused = 0;  // twins refused because the per-state cap was full
};

// The specialized twins beside one generic pipeline state.
//
// `EnsureTwin` plans a twin from the observed constants, computes its key and
// invokes the caller's compiler once for that key, registering what it built.
// `Select` validates the recorded assumptions against a fresh snapshot on every
// draw or dispatch: all hold selects the twin and counts a hit, any mismatch
// selects the generic handle and counts a fallback. Thread-safe.
class PsoConstantTwinSet {
public:
    // Builds one specialized twin for `twin_key` under `assumptions`. Answers
    // true and a non-zero handle when a twin was built.
    using TwinCompiler = std::function<bool(uint64_t twin_key,
                                            const std::vector<PsoConstantAssumption>& assumptions,
                                            uintptr_t* out_twin)>;

    explicit PsoConstantTwinSet(uint64_t generic_key = 0,
                                uint32_t max_twins = kDefaultMaxConstantTwinsPerPso,
                                uint32_t max_assumptions = kMaxConstantTwinAssumptions);

    uint64_t generic_key() const noexcept { return generic_key_; }
    uint32_t max_twins() const noexcept { return max_twins_; }
    uint32_t max_assumptions() const noexcept { return max_assumptions_; }

    // Records an already-built specialized twin under its assumptions. Replaces
    // an existing twin with the same key. False when the assumptions are empty,
    // contradictory or the per-state cap is full.
    bool Register(std::vector<PsoConstantAssumption> assumptions, uintptr_t twin_pso,
                  uint64_t* out_twin_key = nullptr);

    // Plans assumptions from `current` and compiles a twin when none is
    // registered for that key yet. A compile that refuses or returns no handle
    // is counted and changes no registered twin.
    bool EnsureTwin(const PsoConstantSnapshot& current, const TwinCompiler& compile,
                    uint64_t* out_twin_key = nullptr);

    // Validates the recorded assumptions against `current` and answers the
    // handle to bind. With `armed` false the generic handle is answered and no
    // counter moves.
    ConstantTwinDecision Select(uintptr_t generic_pso, const PsoConstantSnapshot& current,
                                bool armed = true) const;

    bool FindTwin(uint64_t twin_key, uintptr_t* out_pso = nullptr,
                  std::vector<PsoConstantAssumption>* out_assumptions = nullptr) const;
    size_t size() const;
    ConstantTwinStats Stats() const;
    void Clear();

private:
    struct TwinEntry {
        uint64_t key = 0;
        uintptr_t pso = 0;
        std::vector<PsoConstantAssumption> assumptions;
    };

    uint64_t generic_key_ = 0;
    uint32_t max_twins_ = kDefaultMaxConstantTwinsPerPso;
    uint32_t max_assumptions_ = kMaxConstantTwinAssumptions;
    mutable std::mutex mutex_;
    std::vector<TwinEntry> entries_;
    mutable ConstantTwinStats stats_{};
};

// One worker pool over pipeline compiles.
//
// The compile a caller submits is its own: no buffer, description or device is
// interpreted here. A compile returns `Status`, and a failed one is recorded
// against its key unless the compile's device-lost query names the failure as a
// lost device. `Submit` never blocks on a worker and never runs the compile on
// the calling thread.
class PipelineWorkerPool {
public:
    using Compile = std::function<Status()>;
    // Issue #642: builds the compile a pre-requested sibling gets from its
    // pipeline key. An empty factory or an empty returned compile refuses that
    // sibling without queueing it.
    using FamilyCompileFactory = std::function<Compile(uint64_t)>;

    // Issue #753: when BLACKWALL_PIPELINE_FAULTED_LIST is exact "1" and a cache
    // directory is known (the faulted_directory argument when non-empty,
    // otherwise the BLACKWALL_PIPELINE_BOOK directory), the pool loads
    // pipeline-faulted.txt from that directory at construction, stamped with
    // WarmCacheIdentity() unless faulted_identity is non-zero. Every loaded key
    // joins the bad set before the first compile; every key that becomes bad
    // afterwards is appended and the file replaced atomically.
    // Issue #576: `faulted_store_enabled = false` keeps the pool away from the
    // persistent faulted store entirely (no load, no append). The preload runs
    // its own pool this way so a failed preload lift is never written into the
    // list the frame's pools share.
    explicit PipelineWorkerPool(uint32_t workers = kDefaultPipelineWorkers,
                                uint32_t wait_ms = kDefaultPipelineWaitMs,
                                uint64_t slow_micros = kDefaultSlowPipelineMicros,
                                uint32_t bad_strikes = kDefaultBadPipelineStrikes,
                                const std::string& faulted_directory = std::string(),
                                uint64_t faulted_identity = 0,
                                bool faulted_store_enabled = true);
    ~PipelineWorkerPool();

    PipelineWorkerPool(const PipelineWorkerPool&) = delete;
    PipelineWorkerPool& operator=(const PipelineWorkerPool&) = delete;

    // Starts a compile for `key`. False when the key is already queued or
    // finished, is remembered as bad, was excluded for this run by device loss,
    // or names no compile at all (nothing is started for it). `device_lost` is
    // asked only when the compile fails; empty means every failure is a
    // pipeline fault.
    //
    // Issue #1173: the queued compile runs under the structured-exception guard
    // the driver call uses, and a throw from inside it is caught there. Either
    // one is counted in `pipeline_compile_throws`, marks `key` bad at once and
    // answers every parked waiter with the bad status, so a gate waiting on a
    // state whose callback faulted is released instead of staying parked.
    bool Submit(uint64_t key, Compile compile, PipelineDeviceLostQuery device_lost = {});

    // Issue #642: the shader-family pre-request. RecordFamily files a pipeline
    // key under its shader identity (from the book or the live record);
    // RecordFamilyBook files every graphics entry of a book under its vertex
    // shader digest. With the pre-request armed, SubmitWithFamily behaves as
    // Submit for `key` and, when this is the first accepted submission of its
    // shader family, looks up the recorded siblings (at most 64) and queues
    // each one the pool still needs, with the compile `sibling_compile(sibling_key)`
    // answers. No wait is added or changed: every sibling is an ordinary job on
    // the same workers, queued under a salted job key of its own so the
    // sibling's manifest pipeline key stays free for its own pooled compile.
    // `family_key`, when non-zero, names the family record
    // for a caller whose pool key differs from its manifest pipeline key. With
    // the pre-request off, SubmitWithFamily is Submit and moves no family counter.
    bool RecordFamily(const PipelineFamilyKey& key);
    uint64_t RecordFamilyBook(const std::vector<PipelineBookEntry>& book);
    void SetFamilyPrefetchArmed(bool armed);
    bool FamilyPrefetchArmed() const;
    bool SubmitWithFamily(uint64_t key, Compile compile,
                          const FamilyCompileFactory& sibling_compile,
                          PipelineDeviceLostQuery device_lost = {}, uint64_t family_key = 0);

    // Waits for `key`, at most once and at most `wait_ms`. The first call for a
    // key waits; a later call returns the state it sees without waiting.
    //
    // Issue #839: while this call waits, it polls `device_removed` at most once
    // per `poll_ms` (zero keeps `kDefaultPipelineDevicePollMs`) and answers
    // `PipelineWait::kDeviceLost` as soon as the predicate answers true. Every
    // waiter parked on the pool at that moment is woken with the same status. A
    // clean compile that finishes first answers `kReady` exactly as it did, an
    // empty predicate runs no poll, and a wait for a key with no compile in
    // flight runs none either. The removal is not latched for later waits: an
    // await that starts after the wake is a fresh wait on its own predicate.
    PipelineAwaitResult Await(uint64_t key, PipelineDeviceRemovedPredicate device_removed = {},
                              uint32_t poll_ms = kDefaultPipelineDevicePollMs);

    // Issue #593: Await under the gate's per-frame wait budget. With no budget
    // armed this is Await exactly. With it armed, a key that is still compiling
    // and whose frame budget is already spent is answered kDeferred without
    // waiting; a wait the frame budget cuts short is answered kDeferred too, and
    // the key keeps its one wait for a later frame (BeginFrame refreshes the
    // budget). Each deferral is recorded in the gate in the order it happened
    // and counted on the pool and the gate.
    PipelineAwaitResult AwaitInFrame(uint64_t key, PipelineFrameGate& gate,
                                     PipelineDeviceRemovedPredicate device_removed = {},
                                     uint32_t poll_ms = kDefaultPipelineDevicePollMs);

    // Issue #593: Submit behind the gate's free-memory gate. `compile_bytes` is
    // the caller's measured size for the compile; a large compile while free
    // memory is below the reserve starts nothing, answers false and is counted
    // as a refusal on the gate. With the gate off this is Submit.
    bool SubmitInFrame(uint64_t key, uint64_t compile_bytes, Compile compile,
                       PipelineFrameGate& gate, PipelineDeviceLostQuery device_lost = {});

    // Runs `compile` on the calling thread, unless `key` is remembered as bad
    // (a StatusCode::Unsupported refusal then, without running anything) or was
    // excluded for this run by device loss (the failed compile's own status,
    // without running anything).
    Status CompileNow(uint64_t key, const Compile& compile,
                      PipelineDeviceLostQuery device_lost = {});

    bool IsBad(uint64_t key) const;
    bool IsSlow(uint64_t key) const;
    // Issue #838: true when this run excluded `key` after its compile failed by
    // device loss. The key is not bad and nothing was written to the faulted
    // store, so the next run retries it once.
    bool IsDeviceLostExcluded(uint64_t key) const;
    // True when this pool already built `key`: it is queued nowhere and its
    // compile finished successfully.
    bool IsDone(uint64_t key) const;
    // Records a strike against `key` without a compile, which is what a caller
    // that gave up on a state outside the pool does.
    void MarkBad(uint64_t key);

    // Issue #997: the cull-chain protection set. Tagging a key files its culling
    // role; with protection armed a cull-chain key is never dropped or skipped by
    // the pool's warm-up, preload and bad-key policies. With protection off, or
    // for an untagged key, every policy answers as it did before.
    void SetCullChainProtectionArmed(bool armed);
    bool cull_chain_protection_armed() const;
    bool TagCullChainRole(uint64_t key, PsoChainRole role);
    PsoChainRole CullChainRoleOf(uint64_t key) const;
    bool IsCullChainProtected(uint64_t key) const;

    // Waits for every queued and running compile.
    void Drain();

    PipelinePoolStats Stats() const;

    std::vector<uint64_t> BadKeys() const;
    std::vector<uint64_t> SlowKeys() const;
    std::vector<uint64_t> DeviceLostExcludedKeys() const;

    // The journal survives the process, so a bad state stays bad on the next
    // boot instead of stalling it a second time. `Load` adds the journal's
    // records to what the pool already remembers (a faulted list loaded at
    // construction survives it); `Save` writes what it holds now.
    bool SaveJournal(const std::string& path) const;
    bool LoadJournal(const std::string& path);

    // Issue #753: the faulted-pipeline store counters for this pool.
    PipelineFaultedListStats FaultedListStats() const;

    uint32_t wait_ms() const noexcept { return wait_ms_; }

private:
    PipelineAwaitResult AwaitGated(uint64_t key, PipelineDeviceRemovedPredicate device_removed,
                                   uint32_t poll_ms, PipelineFrameGate* gate);

    struct Impl;
    std::unique_ptr<Impl> impl_;
    uint32_t wait_ms_ = kDefaultPipelineWaitMs;
};

// Issue #1173: the test hooks for the pooled compile fault boundary. Arming the
// throw hook makes the next pooled compile raise a C++ exception from inside
// the guarded callback body instead of running the compile, and arming the
// fault hook makes it raise the access-violation class the guard contains. Both
// arms are one-shot, both are read by the workers of every pool, and a normal
// run never arms either one.
void ArmPooledCompileThrowForTest();
void ArmPooledCompileFaultForTest();

// Issue #1107: the lifting ABI version this build lifts under. It is the core
// lowering version of the translator identity the lift cache keys entries by,
// so a book whose states were lifted under another ABI is not trusted to build
// host PSOs for this build.
uint32_t PipelineBookCurrentLiftAbiVersion() noexcept;

// The 64-bit FNV-1a digest of an adapter description string, so a book header
// can name the adapter without storing its text.
uint64_t PipelineBookAdapterDescriptionHash(std::string_view description) noexcept;

// Issue #1107: the host identity a pipeline book header records. The book a
// run leaves behind belongs to the adapter, the driver build and the lifting
// ABI that produced it, so a later run on another host refuses its entries
// instead of trusting a state built for different hardware and a different
// translator.
struct PipelineBookHostIdentity {
    uint64_t adapter_description_hash = 0;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint64_t driver_version = 0;
    uint32_t lift_abi_version = PipelineBookCurrentLiftAbiVersion();

    friend bool operator==(const PipelineBookHostIdentity&,
                           const PipelineBookHostIdentity&) = default;
    bool Known() const noexcept {
        return adapter_description_hash != 0 || vendor_id != 0 || device_id != 0 ||
               driver_version != 0;
    }
};

struct PipelineBookHeader {
    PipelineBookHostIdentity identity{};

    friend bool operator==(const PipelineBookHeader&, const PipelineBookHeader&) = default;
};

// The additive header line of a pipeline book: one JSON object carrying the
// host identity above. It has no "key" member, so an older reader that reads
// entries by their key skips the line and keeps parsing every line it knew.
std::string PipelineBookHeaderLine(const PipelineBookHeader& header);
// Appends one header line to the book at `path`. Additive: existing entry
// lines stay where they are.
bool AppendPipelineBookHeader(const std::string& path, const PipelineBookHeader& header);
// Leaves the book carrying `header`: does nothing when its last header line
// already names the same identity, otherwise appends one header line.
bool EnsurePipelineBookHeader(const std::string& path, const PipelineBookHeader& header);
// Reads the last valid header line of the book at `path`. False when the book
// is absent or carries no header line (an older book).
bool ReadPipelineBookHeader(const std::string& path, PipelineBookHeader* out_header);

// The file name prefix of a recorded root-signature blob, followed by its
// hexadecimal digest and ".bin".
inline constexpr std::string_view kPipelineRootSignaturePrefix = "rs-";
std::string PipelineBookRootSignatureBlobName(uint64_t digest);

// Issue #1149: the 64-bit FNV-1a digest of a graphics state description block,
// given as the sequence of 32-bit words the description flattens to. The book
// writer hashes each block (blend, rasterizer, depth-stencil, input layout)
// with this and the host build rebuilds the block and checks its digest
// against the record, so a state whose description the builder cannot
// reproduce stays lift-only.
uint64_t PipelineBookStateShapeDigest(const uint32_t* words, size_t count) noexcept;

// Issue #1197: the additive text form of one recorded state-shape block, eight
// lower-case hex digits per 32-bit word in order, and its parser. The book and
// the warm manifest both use it so the recorded blend, rasterizer,
// depth-stencil and input-layout blocks round-trip to the host build.
std::string PipelineBookEncodeStateWords(const std::vector<uint32_t>& words);
bool PipelineBookDecodeStateWords(std::string_view text, std::vector<uint32_t>* out);

// One line of a pipeline book: the state a run built, named by what decides it
// and not by the handles the session happened to use, so a later run recognises
// it. `key` is the same digest the pipeline library names the state by.
struct PipelineBookEntry {
    uint64_t key = 0;
    // "graphics" or "compute".
    std::string kind;
    uint64_t vs_digest = 0;
    uint64_t ps_digest = 0;
    // Issue #746: a compute state records its one translated shader blob in
    // the compute slot, written as the additive "cs" and "cs_blob" members of
    // the book line. A graphics record leaves both zero and empty and its line
    // is unchanged, so an older reader keeps reading every graphics entry.
    uint64_t cs_digest = 0;
    uint64_t root_signature_digest = 0;
    uint64_t shader_bytes = 0;
    uint32_t rtv_format = 0;
    uint32_t sample_count = 1;
    // The console shader blobs the state was built from, beside the book. A
    // shader with no recorded blob has an empty name and is not warmed.
    std::string vs_blob;
    std::string ps_blob;
    std::string cs_blob;
    // Issue #1107: the state shape that decides a graphics PSO, additive and
    // written only when present, so an older graphics line is byte for byte
    // the line earlier readers already read. The three state hashes are
    // digests of the description blocks (blend, rasterizer, depth-stencil);
    // `topology` is the primitive topology type and `sample_mask` the sample
    // mask. `rtv_format` above is the render-target format and `dsv_format`
    // the depth-stencil format.
    uint32_t topology = 0;
    uint64_t blend_state_hash = 0;
    uint64_t rasterizer_state_hash = 0;
    uint64_t depth_stencil_state_hash = 0;
    uint64_t input_layout_hash = 0;
    uint32_t sample_mask = 0;
    uint32_t dsv_format = 0;
    // Issue #1197: the recorded description blocks themselves, flattened to
    // 32-bit words in the order PipelineBookStateShapeDigest hashes them, so
    // the preload host build reconstructs a non-canonical blend, rasterizer,
    // depth-stencil or input layout instead of refusing it. Empty on an older
    // entry, which the builder reads as the canonical handle-path block.
    std::vector<uint32_t> blend_words;
    std::vector<uint32_t> rasterizer_words;
    std::vector<uint32_t> depth_stencil_words;
    std::vector<uint32_t> input_layout_words;
    // Issue #1107: the translation certificate the state's shader lift was
    // produced under, additive and written only when present. A host compute
    // PSO is built at device creation only for a compute entry whose recorded
    // certificate still matches the translation this build produces.
    uint64_t lift_options_digest = 0;
    uint64_t shader_ir_digest = 0;
    // Issue #1107: the serialized root-signature blob beside the book, written
    // as rs-<digest>.bin, so a compute host PSO can be built before the title
    // creates its own signature. Empty on an older line.
    std::string rs_blob;

    // Issue #1107: true when the entry carries any of the additive graphics
    // state-shape fields.
    bool HasStateShape() const noexcept {
        return topology != 0 || blend_state_hash != 0 || rasterizer_state_hash != 0 ||
               depth_stencil_state_hash != 0 || input_layout_hash != 0 || sample_mask != 0 ||
               dsv_format != 0 || !blend_words.empty() || !rasterizer_words.empty() ||
               !depth_stencil_words.empty() || !input_layout_words.empty();
    }
    // True when the entry carries the translation certificate of its lift.
    bool HasLiftCertificate() const noexcept {
        return lift_options_digest != 0 || shader_ir_digest != 0;
    }
    // True when the entry is a compute state with the full description the
    // preload sink needs to build a host compute PSO: its recorded compute
    // shader blob, its root signature contract and blob, its shader bytes and
    // its translation certificate.
    bool HasComputeHostPsoDescription() const noexcept {
        return kind == "compute" && cs_digest != 0 && !cs_blob.empty() && !rs_blob.empty() &&
               root_signature_digest != 0 && shader_bytes != 0 && HasLiftCertificate();
    }
    // Issue #1149: true when the entry is a graphics state with the full
    // description the preload sink needs to build a host graphics PSO: its
    // recorded vertex shader blob (and pixel shader blob when the entry names
    // a pixel shader), its state shape, its root signature contract and blob,
    // its shader bytes, its render-target format and its translation
    // certificate. An entry without any of these stays lift-only.
    bool HasGraphicsHostPsoDescription() const noexcept {
        const bool graphics_kind = kind.empty() || kind == "graphics";
        const bool pixel_ok = ps_digest == 0 || !ps_blob.empty();
        return graphics_kind && vs_digest != 0 && !vs_blob.empty() && pixel_ok &&
               !rs_blob.empty() && root_signature_digest != 0 && shader_bytes != 0 &&
               rtv_format != 0 && HasStateShape() && HasLiftCertificate();
    }
};

std::string PipelineBookShaderBlobName(uint64_t digest);
bool AppendPipelineBook(const std::string& path, const PipelineBookEntry& entry);
std::vector<PipelineBookEntry> ReadPipelineBook(const std::string& path);

// Issue #746: records one built compute state in the book at `book_directory`
// with its one console shader blob written beside it: creates the directory,
// writes the blob as shader-<digest>.bin, and appends one `kind: compute`
// entry whose shader sits in the compute slot. One entry is written per
// distinct state digest per directory in this process, so a state built again
// is not appended twice. `shader_digest` is the digest `HashShaderBytes`
// answers for `console_shader`, the identity the book-to-blob check verifies
// it against. Returns true when an entry was appended, false when the
// directory is empty or unusable, the digest or shader is empty, the state was
// already recorded, or a write failed.
bool RecordComputePipelineBookEntry(const std::string& book_directory, uint64_t digest,
                                    const std::vector<uint8_t>& console_shader,
                                    uint64_t shader_digest, uint64_t shader_bytes,
                                    uint64_t root_signature_digest,
                                    const std::vector<uint8_t>& root_signature = {},
                                    const PipelineBookHostIdentity* host_identity = nullptr,
                                    uint64_t lift_options_digest = 0,
                                    uint64_t shader_ir_digest = 0);

// Keeps the entries whose key belongs to shard `index` of `process_count`, so
// several processes cover the book once and never the same state twice.
std::vector<PipelineBookEntry> WarmupShard(const std::vector<PipelineBookEntry>& entries,
                                           uint32_t index, uint32_t process_count);

// ---------------------------------------------------------------------------
// Issue #525: the warm-start preload ceiling
// ---------------------------------------------------------------------------
//
// A warm start preloads what a previous run recorded, and the list grows with
// every session. Keeping all of it would take the card room the world's own
// copies are placed in, so preloading stops at six tenths of the card memory
// budget and leaves the rest for on-demand loading. The card figure charged is
// the book's `shader_bytes` proxy (console shader byte length), not a measured
// driver PSO footprint. Two RAM headroom floors guard the same decision, with
// the bytes already admitted by the run charged against both: below the free
// physical or commit headroom floor no more is preloaded whatever the card says.
// An unknown figure (zero) never stops a preload. The ceiling is one per process:
// in a sharded warm-up each process applies its own six tenths.

enum class PreloadStopReason : uint8_t {
    kNone = 0,
    kCardBudget = 1,
    kRamHeadroom = 2,
    kCommitHeadroom = 3,
    // Issue #932: the compile gate's free-memory admission refused a preload
    // compile at or above the large-compile class while free memory was below
    // the reserve. The refused state loads on demand.
    kMemoryReserve = 4,
};

// "none", "card-budget", "ram-headroom", "commit-headroom" or
// "memory-reserve".
const char* PreloadStopReasonName(PreloadStopReason reason) noexcept;

// Issue #1107: what a preload verified about the book header before admitting
// any entry. `kUnchecked` is a book with no header line (an older book): its
// entries are admitted for lifting as before and no host PSO is built.
// `kMatched` is a header that names this host: its entries are admitted and a
// compute entry whose full description and certificate are present may build
// a host compute PSO at device creation. `kMismatch` is a header that names
// another adapter, driver or lifting ABI: every entry is refused and counted
// in `identity_refused`.
enum class PipelinePreloadIdentity : uint8_t {
    kUnchecked = 0,
    kMatched = 1,
    kMismatch = 2,
};

// "unchecked", "matched" or "mismatch".
const char* PipelinePreloadIdentityName(PipelinePreloadIdentity identity) noexcept;

struct PreloadCeilingLimits {
    uint32_t card_tenths = kDefaultPreloadCardTenths;
    uint64_t ram_floor_bytes = kDefaultPreloadRamFloorMb * kPreloadBytesPerMiB;
    // Issue #1204: the low-RAM host class ceiling on the bytes the book holds.
    // Zero keeps today's behaviour and applies no class ceiling.
    uint64_t held_state_ceiling_bytes = kDefaultHeldPipelineStateCeilingBytes;
};

// The raw values of the two ceiling switches, parsed.
uint32_t PreloadCardTenthsFromValue(const char* value);
uint64_t PreloadRamFloorBytesFromValue(const char* value);

// What the card and the host answer when a preload is about to start. Zero
// means unknown and never stops a preload.
struct PreloadMemoryFacts {
    uint64_t card_budget_bytes = 0;
    uint64_t card_used_bytes = 0;
    uint64_t free_physical_ram_bytes = 0;
    uint64_t commit_headroom_bytes = 0;
};

// The host's free physical memory and commit headroom, for a caller that has
// no device handle. The card fields stay zero, so only the RAM floors apply.
PreloadMemoryFacts QueryHostPreloadMemoryFacts();

// One warm-start preload ceiling. `Admit` is called once per preloaded state,
// with its byte cost; the first refusal latches the reason and every later
// state counts as deferred to on-demand loading.
class WarmStartPreloadCeiling {
public:
    WarmStartPreloadCeiling(PreloadCeilingLimits limits, PreloadMemoryFacts facts);

    bool Admit(uint64_t bytes);

    PreloadStopReason stop_reason() const noexcept { return stop_; }
    uint64_t card_limit_bytes() const noexcept { return card_limit_; }
    uint64_t card_used_bytes() const noexcept { return card_used_base_ + admitted_bytes_; }
    uint64_t admitted_bytes() const noexcept { return admitted_bytes_; }
    uint64_t admitted_count() const noexcept { return admitted_count_; }
    uint64_t deferred_bytes() const noexcept { return deferred_bytes_; }
    uint64_t deferred_count() const noexcept { return deferred_count_; }
    // Issue #1204: states the class ceiling refused and the bytes they held.
    uint64_t held_state_refused() const noexcept { return held_state_refused_; }
    uint64_t held_state_refused_bytes() const noexcept { return held_state_refused_bytes_; }
    uint64_t held_state_ceiling_bytes() const noexcept {
        return limits_.held_state_ceiling_bytes;
    }

    // One line naming the ceiling, what was kept and what was left to load on
    // demand.
    std::string Describe() const;

private:
    PreloadCeilingLimits limits_;
    PreloadMemoryFacts facts_;
    uint64_t card_limit_ = 0;
    uint64_t card_used_base_ = 0;
    uint64_t admitted_bytes_ = 0;
    uint64_t admitted_count_ = 0;
    uint64_t deferred_bytes_ = 0;
    uint64_t deferred_count_ = 0;
    uint64_t held_state_refused_ = 0;
    uint64_t held_state_refused_bytes_ = 0;
    PreloadStopReason stop_ = PreloadStopReason::kNone;
};

struct WarmupReport {
    uint64_t entries = 0;      // entries in the shard, duplicates included
    uint64_t unique = 0;
    uint64_t warmed = 0;
    uint64_t failed = 0;
    uint64_t skipped_bad = 0;
    uint64_t slow = 0;
    uint64_t elapsed_us = 0;
    // Issue #525: entries the preload ceiling left for on-demand loading.
    uint64_t deferred_by_ceiling = 0;
    uint64_t deferred_bytes = 0;
    // Issue #932: entries the compile gate's free-memory admission refused
    // before the ceiling charged them or anything was submitted. They load on
    // demand and are not failures; the named stop is `memory-reserve`.
    uint64_t refused_by_memory_gate = 0;
    // Issue #1229: entries the refusal journal already names for this
    // translator identity, skipped before the compile is called. They are
    // counted as not warmed, never as failures.
    uint64_t refused_previously = 0;
    PreloadStopReason preload_stop = PreloadStopReason::kNone;
};

// Runs one shard through `pool`: every entry is submitted, bad entries are
// skipped before the compile is called, a failure is recorded against its key,
// and the report says what happened. `compile` is nil in a dry run, where the
// report is the plan alone. With a non-null `ceiling`, each entry is admitted
// against it first; a latched stop (card budget, RAM or commit headroom)
// refuses the remaining entries as deferred to on-demand loading, while a
// refusal of the low-RAM host class held-state ceiling defers only that state
// and the loop keeps scanning. Issue #932: with a non-null
// `frame_gate` whose memory gate is armed, each entry is admitted through the
// gate's free-memory admission (`AdmitCompile`) before the ceiling charges it;
// a refused entry is counted in `refused_by_memory_gate` and left for on-demand
// loading, and the report's stop is `memory-reserve` when the ceiling stopped
// nothing. With the gate off this is the call it was.
WarmupReport WarmPipelineShard(const std::vector<PipelineBookEntry>& shard,
                               PipelineWorkerPool& pool,
                               const std::function<Status(const PipelineBookEntry&)>& compile,
                               WarmStartPreloadCeiling* ceiling = nullptr,
                               PipelineFrameGate* frame_gate = nullptr,
                               PipelineRefusalJournal* refusals = nullptr);

// ---------------------------------------------------------------------------
// Issue #576: the in-run preload of recorded pipeline states at device creation
// ---------------------------------------------------------------------------
//
// The pipeline book a previous run left names the states it built and the
// console shader blobs they came from. A title boot that creates thousands of
// pipeline states otherwise pays for their lifting on the frame critical path.
// The preload plans the recorded states, admits them through the same
// warm-start preload ceiling the offline warm-up uses, and submits each
// admitted state to a preload worker pool of its own so the lifting runs on
// workers instead of the title's thread. The device's lifted-DXIL cache is
// where the preload leaves the module, so the frame's creation of the same
// state is answered from the cache and the lift is not paid a second time.
//
// The preload has its own key space: its pool is separate from every pool the
// frame compiles on, and the pool the caller passes is read for its bad set
// only. A preload that succeeds or fails can therefore neither answer a
// frame's pooled compile, push it onto the title thread, nor mark a frame key
// bad or append it to the faulted store. Each run lifts into the cache its
// caller names, so a second device (or guest device) fills its own cache
// instead of counting another device's work as its own.
//
// Nothing here reads a title. The switch and its book directory are the
// caller's: with the switch off the caller never calls in, so device creation
// is the one it was.

// What the planner decided about one recorded state.
enum class PreloadEntryOutcome : uint8_t {
    kAdmitted = 0,   // admitted by the ceiling and handed to the worker pool
    kDeferred = 1,   // the preload ceiling stopped the preload at this state
    kRefused = 2,    // remembered bad, no recorded blob, pool refusal or failed compile
    kCancelled = 3,  // the cancellation request stopped the preload before it
};

// The counters one preload reports. `entries` and `unique` describe the book,
// `admitted` is what the ceiling let through and `submitted` is what the pool
// accepted; `preloaded`, `deferred`, `refused` and `cancelled` are the outcome
// of every unique state and add up to `unique` once the workers are done.
struct PipelinePreloadStats {
    uint64_t entries = 0;
    uint64_t unique = 0;
    uint64_t admitted = 0;
    uint64_t submitted = 0;
    uint64_t preloaded = 0;
    uint64_t deferred = 0;
    uint64_t refused = 0;
    uint64_t cancelled = 0;
    uint64_t admitted_bytes = 0;
    // Issue #932: states the plan refused because the compile gate's
    // free-memory admission refused their compile size; included in `refused`.
    uint64_t refused_by_memory_gate = 0;
    // Issue #1229: states the refusal journal already names for this
    // translator identity; included in `refused`.
    uint64_t refused_previously = 0;
    // Issue #1107: states the plan refused because the book header names
    // another host; included in `refused`. Zero when the book has no header.
    uint64_t identity_refused = 0;
    // Issue #1107: compute states (and, since issue #1149, graphics states)
    // whose host PSO the preload sink built at device creation, after the
    // header matched this host and the entry's recorded translation
    // certificate matched.
    uint64_t host_pso_built = 0;
    // Issue #1149: host PSO builds the preload sink attempted for an admitted
    // entry with a full description but refused (certificate or shape did not
    // match, or the driver refused the compile). Not part of `refused`, which
    // counts states the plan did not admit: a state whose host build was
    // refused was still lifted.
    uint64_t host_pso_refused = 0;
    // Issue #1197: admitted entries under a matching header whose recorded
    // host description was partial (a graphics or compute entry missing a
    // required description member), so no host build was attempted and the
    // state stayed lift-only. Kept apart from `host_pso_refused`, which counts
    // build attempts the sink refused, and from `refused`, which counts states
    // the plan did not admit.
    uint64_t host_pso_partial_refused = 0;
    PreloadStopReason stop = PreloadStopReason::kNone;
};

// One plan over a book: the counts and the states the ceiling admitted.
struct PipelinePreloadPlan {
    PipelinePreloadStats stats;
    std::vector<PipelineBookEntry> admitted;
};

// Plans `book` against `known_bad` (read only) and `ceiling` and runs no
// compile. A duplicate key is planned once; a key `known_bad` already
// remembers as bad is refused; an entry that names no recorded blob is
// refused; `cancelled` is polled before every state and stops the plan when
// it answers true, with each remaining state counted cancelled; and every
// remaining state is admitted through `ceiling`, where a latched stop defers
// that state and every later one to on-demand loading, and a refusal of the
// low-RAM host class held-state ceiling defers only that state. No state is
// skipped because another pool or another device already built it: every
// device lifts into its own cache. Issue #932: with a non-null `frame_gate`
// whose memory gate is armed, each remaining state is first admitted through
// the gate's free-memory admission (`AdmitCompile`) with its recorded
// `shader_bytes`; a refused state is counted in `refused` and
// `refused_by_memory_gate` and left for on-demand loading, and the plan's stop
// is `memory-reserve` when the ceiling stopped nothing. With the gate off the
// plan is the call it was.
// Issue #1107: `identity` is what the caller verified about the book header
// before admitting any entry. With `PipelinePreloadIdentity::kMismatch` every
// unique state is refused before any other policy and counted in `refused` and
// `identity_refused`; with the default `kUnchecked` the plan is the call it
// was.
PipelinePreloadPlan PlanPipelinePreload(const std::vector<PipelineBookEntry>& book,
                                        const PipelineWorkerPool& known_bad,
                                        WarmStartPreloadCeiling* ceiling,
                                        const std::function<bool()>& cancelled = {},
                                        PipelineFrameGate* frame_gate = nullptr,
                                        PipelinePreloadIdentity identity =
                                            PipelinePreloadIdentity::kUnchecked,
                                        const PipelineRefusalJournal* refusals = nullptr);

// One in-run preload: the plan, the submission of its admitted states to the
// pool's workers, and the live counters. `Start` never waits for a worker, so
// device creation returns while the lifts run; a caller that wants the outcome
// waits on the pool (`Drain`) or polls `Stats()`. The counters are safe to read
// from any thread while the workers run.
class PipelinePreloadRun {
public:
    PipelinePreloadRun() = default;

    // Plans `book` against `known_bad` (read only) and submits each admitted
    // state to a preload pool this run owns, separate from every frame pool and
    // with the faulted store disabled. `compile` runs on a worker thread, once
    // per submitted key; a failed compile is refused and remembered by the
    // preload pool only, never by `known_bad` and never in the faulted store.
    // `compile` must outlive the submitted work. The run owns the pool, so
    // destroying the run waits for every submitted lift.
    // Issue #1107: with `identity` matched and a non-empty `build_host_pso`,
    // an admitted compute entry whose full description is present is handed to
    // `build_host_pso` after its lift succeeds, on the same worker. That sink
    // returns Ok only when it built the host compute PSO (the recorded
    // translation certificate matched), and the run counts it in
    // `host_pso_built`. Issue #1149 extends the same path to a graphics entry
    // whose HasGraphicsHostPsoDescription() holds; an attempt that returns a
    // failure is counted in `host_pso_refused`. With no build sink, or
    // `identity` not matched, every state is lift-only as before.
    static std::shared_ptr<PipelinePreloadRun> Start(
        const std::vector<PipelineBookEntry>& book,
        const PipelineWorkerPool& known_bad,
        const std::function<Status(const PipelineBookEntry&)>& compile,
        WarmStartPreloadCeiling* ceiling = nullptr,
        const std::function<bool()>& cancelled = {},
        uint32_t workers = kDefaultPipelineWorkers,
        PipelineFrameGate* frame_gate = nullptr,
        PipelinePreloadIdentity identity = PipelinePreloadIdentity::kUnchecked,
        const std::function<Status(const PipelineBookEntry&)>& build_host_pso = {},
        std::shared_ptr<PipelineRefusalJournal> refusals = {});

    // Stops the plan at the next state it has not admitted yet; the plan is
    // built synchronously inside Start, so after Start returns this latches the
    // request without stopping any submitted lift. States already submitted
    // stay with the pool; nothing is taken back.
    void Cancel();
    bool cancelled() const;

    // The plan and submission counts plus the live completion counts.
    PipelinePreloadStats Stats() const;

    // Waits for every lift this run submitted. Every device that owns a run
    // waits on it before tearing down the lift cache the sink writes into.
    void Wait();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// F29: the per-PSO driver blob cache
// ---------------------------------------------------------------------------
//
// A title that streams builds 60k-85k pipeline states, and the driver's record of
// one of them - the compiled program it hands back from `GetCachedBlob` - is a few
// kilobytes to a few hundred kilobytes each. Held in one pipeline library, that is
// a multi-gigabyte blob that has to be rewritten whole on every save, so the cache
// here stores one state per file instead: a state is written by the run that built
// it, replaced atomically, and answered to a later run of the same state without
// the library being loaded, parsed or rewritten.
//
// A blob belongs to the adapter and the driver that made it, and the driver
// refuses one from another adapter or another driver build, so the file is named
// by a key that folds the state's own digest with that identity and the header
// repeats it. A file whose header does not match is deleted rather than handed to
// a driver that would refuse it, which is what makes a driver update cost a
// recompile instead of a failed boot.

// Arms the per-PSO blob cache: with it off, no file is read or written and every
// creation path is what it was.
inline constexpr std::string_view kPsoBlobCacheEnvVar = "BLACKWALL_PSO_BLOB_CACHE";
// Issue #577: the asynchronous blob writer switch. Exact "1" queues every store
// to a bounded writer thread with a pending-bytes cap, so a blob store returns
// without writing the file on the caller's thread; unset, empty or any other
// value keeps the store the inline write it was.
inline constexpr std::string_view kPsoBlobAsyncEnvVar = "BLACKWALL_PSO_BLOB_ASYNC";
// Issue #577: the read-ahead prefetch switch. Exact "1" arms the bounded
// read-ahead of the recorded per-state blobs from the warm manifest; unset,
// empty or any other value reads nothing ahead and Load is what it was.
inline constexpr std::string_view kPsoBlobPrefetchEnvVar = "BLACKWALL_PSO_BLOB_PREFETCH";
// Issue #577: the default pending-bytes cap of the asynchronous writer queue
// (64 MiB, header and payload of every queued store).
inline constexpr uint64_t kDefaultPsoBlobPendingBytes = 64ull * 1024ull * 1024ull;
// Issue #577: the default byte budget of the read-ahead prefetch (16 MiB of
// recorded blob file bytes).
inline constexpr uint64_t kDefaultPsoBlobPrefetchBytes = 16ull * 1024ull * 1024ull;
// Issue #577: how long an end-of-run or device-teardown flush waits for the
// writer queue to drain before it reports what is still pending.
inline constexpr int kPsoBlobFlushBoundMs = 2000;
// Arms the eviction of cold graphics states from host memory. Issue #1196: an
// unset value is armed on an interactive boot and stays off otherwise; an
// explicit off spelling (0, off, false, no) always turns it off, and any other
// non-empty value arms it, which is what the switch did before.
inline constexpr std::string_view kPsoEvictEnvVar = "BLACKWALL_PSO_EVICT";
// How many graphics states a device keeps resident before its cold ones are
// candidates for eviction. Issue #1196: the documented ceiling an unset value
// resolves on an interactive boot is kDefaultPsoResidentGraphics (4096).
inline constexpr std::string_view kPsoResidentEnvVar = "BLACKWALL_PSO_RESIDENT_MAX";
// The file name prefix of one state's blob, followed by its hexadecimal key and
// ".bin".
inline constexpr std::string_view kPsoBlobPrefix = "psoblob-";
// The largest single state blob a file may carry. A driver blob past this is
// refused before anything is sized from it.
inline constexpr uint64_t kPsoBlobMaxBytes = 64ull * 1024ull * 1024ull;
// The graphics states a device keeps resident when the run does not say.
inline constexpr uint32_t kDefaultPsoResidentGraphics = 4096;
// How many sweeps a state may go undrawn before it counts as cold.
inline constexpr uint32_t kDefaultPsoColdSweeps = 2;

// What a blob was made by: the adapter and the driver build. Both are digests of
// their own, because neither is a value the host hands over as one number.
struct PsoBlobScope {
    uint64_t adapter_luid = 0;
    uint64_t driver_version = 0;

    friend bool operator==(const PsoBlobScope&, const PsoBlobScope&) = default;
    bool Known() const { return adapter_luid != 0 || driver_version != 0; }
};

// Issue #577: the switch reader of both blob options: true only for the exact
// spelling "1".
bool PsoBlobSwitchFromValue(const char* value);

// The key one state's blob is filed under: its own digest folded with the scope.
uint64_t PsoBlobKey(uint64_t state_digest, const PsoBlobScope& scope);
// The file name of that key, inside the cache directory.
std::string PsoBlobFileName(uint64_t key);

// A digest of a file's identity on disk - its size and the two timestamps the
// filesystem keeps for it - which is what the blob cache uses for the driver's
// build when no call reports one directly. Zero when the file cannot be read.
uint64_t PsoDriverFileIdentity(const std::string& path);

// The resident-state ceiling a published value names, clamped to
// [1, 1'000'000]. Anything else is the default.
uint32_t PsoResidentCeilingFromValue(const char* value);

// Issue #1196: the eviction switch resolved for one boot. Unset or empty
// resolves `interactive_boot`; an explicit off spelling (0, off, false, no) is
// always off; any other value arms eviction, as the switch was read before.
bool PsoEvictionSwitchFromValue(const char* value, bool interactive_boot);

struct PsoBlobCacheStats {
    uint64_t stores = 0;         // blobs written
    uint64_t store_failures = 0;  // blobs that could not be written
    uint64_t loads = 0;          // blobs read back and validated
    uint64_t misses = 0;         // keys with no file
    uint64_t rejected = 0;       // files refused by their header and deleted
    uint64_t pruned = 0;         // files deleted because they belong to another scope
    uint64_t bytes_written = 0;
    uint64_t bytes_read = 0;
    // Issue #577: the asynchronous writer and the read-ahead prefetch. `pending`
    // and `pending_bytes` are the stores queued for the writer or being written
    // at this moment, `dropped` the stores the pending-bytes cap refused, and
    // `prefetch_hits`, `prefetch_misses` and `prefetched_bytes` the loads the
    // read-ahead buffer answered, the loads it did not hold while it was armed,
    // and the blob payload bytes it read ahead and validated. `prefetch_refused`
    // counts recorded entries the read-ahead refused (size, digest or header
    // version check).
    uint64_t pending = 0;
    uint64_t pending_bytes = 0;
    uint64_t dropped = 0;
    uint64_t prefetch_hits = 0;
    uint64_t prefetch_misses = 0;
    uint64_t prefetched_bytes = 0;
    uint64_t prefetch_refused = 0;
};

// Issue #577: what a bounded flush of the writer queue left behind. `complete` is
// true when the queue was empty at return; `pending` and `pending_bytes` are what
// was still queued or being written when the bound expired, and `dropped` is the
// cumulative count of stores the pending-bytes cap refused.
struct PsoBlobFlushResult {
    uint64_t pending = 0;
    uint64_t pending_bytes = 0;
    uint64_t dropped = 0;
    bool complete = false;
};

// One directory of per-state driver blobs.
//
// The cache is safe to call from several threads: a store takes the directory
// under one lock, writes a temporary file and replaces the target in one call, so
// a reader sees the previous file or the new one and never a torn one. Every
// method is a no-op that answers false while no directory is set.
//
// Issue #577: two optional paths sit behind switches, both off by default. With
// `EnableAsyncWriter` a store is queued to one writer thread under a pending-bytes
// cap and `FlushPending` drains the queue within a bound at end of run or device
// teardown; a store the cap cannot hold is dropped and counted, never waited on.
// With `EnablePrefetch`, `PrefetchFromWarmManifest` reads the recorded per-state
// blobs of the directory's warm manifest ahead of the loads, bounded by bytes and
// checked against the manifest and the file's own header version, and `Load`
// answers from that buffer before it touches the disk. With both off the cache is
// the inline one it was.
class PsoBlobCache {
public:
    PsoBlobCache() = default;
    explicit PsoBlobCache(std::string directory);
    ~PsoBlobCache();
    PsoBlobCache(const PsoBlobCache&) = delete;
    PsoBlobCache& operator=(const PsoBlobCache&) = delete;

    // The directory the blobs live in. Setting it starts a new cache: the scope and
    // the counters of the previous directory do not carry over, anything still
    // queued for the writer is dropped, and the read-ahead buffer is emptied.
    void SetDirectory(std::string directory);
    const std::string& directory() const { return directory_; }

    // The adapter and driver the cache answers for. A load for another scope is a
    // miss, and `PruneToScope` deletes what belongs to any other.
    void SetScope(const PsoBlobScope& scope);
    const PsoBlobScope& scope() const { return scope_; }

    // Writes one state's blob, replacing any file the key already has. False when
    // there is no directory, the bytes are empty or past `kPsoBlobMaxBytes`, or the
    // file could not be written. With the asynchronous writer armed the blob is
    // queued instead and true means the queue accepted it; a store past the
    // pending-bytes cap is dropped, counted and answers false without waiting.
    bool Store(uint64_t state_digest, const void* blob, size_t size);
    // Reads and validates one state's blob for this scope. A file that does not
    // validate is deleted and counted as rejected, so the next run starts clean.
    // With the read-ahead prefetch armed a buffered blob answers first.
    bool Load(uint64_t state_digest, std::vector<uint8_t>& out);
    // Deletes every file in the directory that belongs to another scope, or that
    // does not validate at all. Answers how many files went.
    uint64_t PruneToScope();

    // Issue #577: arms the asynchronous writer with a pending-bytes cap. Zero
    // keeps the default cap (`kDefaultPsoBlobPendingBytes`). Calling it again
    // replaces the cap; the writer thread starts on the first queued store.
    void EnableAsyncWriter(uint64_t pending_cap_bytes = kDefaultPsoBlobPendingBytes);
    bool async_writer_enabled() const;
    // Waits at most `bound_ms` for the writer queue to drain and answers what is
    // left: the pending count and bytes, the cumulative dropped count and whether
    // the queue was empty at return. A cache with no writer never waits.
    PsoBlobFlushResult FlushPending(int bound_ms = kPsoBlobFlushBoundMs);

    // Issue #577: arms the bounded read-ahead prefetch. Zero keeps the default
    // byte budget (`kDefaultPsoBlobPrefetchBytes`).
    void EnablePrefetch(uint64_t max_bytes = kDefaultPsoBlobPrefetchBytes);
    bool prefetch_enabled() const;
    // Issue #577: reads the per-state blob entries the directory's warm manifest
    // records into the read-ahead buffer, in manifest order, bounded by the armed
    // byte budget. Each entry is checked against the manifest's recorded size and
    // digest and against its own blob header version, header checksum, key and
    // current scope; a corrupt or mismatched entry is refused, counted and held
    // out of the buffer. Answers how many entries were read ahead. No-op when the
    // prefetch is not armed or no directory is set.
    uint64_t PrefetchFromWarmManifest();

    PsoBlobCacheStats Stats() const;

private:
    struct QueuedStore {
        uint64_t generation = 0;
        // Issue #1016: the order this store was queued in, so the writer only
        // retires the pending-write entry it flushed and not a later store of
        // the same key that is still waiting in the queue.
        uint64_t sequence = 0;
        std::string directory;
        PsoBlobScope scope{};
        uint64_t state_digest = 0;
        uint64_t bytes = 0;
        std::vector<uint8_t> blob;
    };

    struct PendingWrite {
        uint64_t sequence = 0;
        std::vector<uint8_t> bytes;
    };

    std::string PathOf(uint64_t key) const;
    void WriterLoop();

    mutable std::mutex mutex_;
    std::string directory_;
    PsoBlobScope scope_{};
    PsoBlobCacheStats stats_{};

    // Issue #577: the asynchronous writer.
    std::thread writer_;
    std::condition_variable writer_cv_;
    std::condition_variable drained_cv_;
    std::deque<QueuedStore> queue_;
    bool writer_stop_ = false;
    bool async_enabled_ = false;
    uint64_t pending_cap_bytes_ = kDefaultPsoBlobPendingBytes;
    // Bumped by SetDirectory, so a write that finishes for the directory the
    // cache just left does not touch the fresh counters.
    uint64_t generation_ = 0;

    // Issue #577: the read-ahead prefetch buffer, keyed by the blob key.
    bool prefetch_enabled_ = false;
    uint64_t prefetch_max_bytes_ = kDefaultPsoBlobPrefetchBytes;
    std::unordered_map<uint64_t, std::vector<uint8_t>> prefetched_;
    // Issue #1016: the blobs queued for the asynchronous writer, keyed by the
    // blob key, kept until the writer has flushed or dropped them. A Load of a
    // key the writer has not written yet answers from here with the bytes the
    // writer will write, so a Store followed immediately by a Load never misses
    // on a key whose file is not on disk yet.
    std::unordered_map<uint64_t, PendingWrite> pending_writes_;
    uint64_t next_store_sequence_ = 0;
};

// ---------------------------------------------------------------------------
// Issue #1078: sharded PSO packfiles and translation certificates (class B)
// ---------------------------------------------------------------------------
//
// A run that streams builds tens of thousands of PSOs, and one file per state
// means one open/stat per state on both the store and the load paths. The
// sharded packfile keeps the driver blobs in a fixed set of append-only shard
// files instead: one sequential scan builds an in-memory index at open time,
// a store appends one record to its shard, and a load seeks to the indexed
// record and reads only its payload.
//
// Every record carries a translation certificate that binds the lift options
// digest (LiftOptionsDigest) and the shader IR identity the blob was built
// from. A record whose certificate does not match the one the caller expects is
// stale: it is refused, counted and marked dead for the next compaction, never
// handed to a driver as a hit.
//
// The switch is exact "1" and off by default; with it unset no shard file is
// created or read and the per-state file cache path is the one it was.

inline constexpr std::string_view kPsoPackfileShardedEnvVar =
    "BLACKWALL_PSO_PACKFILE_SHARDED";
// The default number of shard files one packfile directory owns.
inline constexpr uint32_t kPsoPackfileShardCount = 16;
// The file name prefix of one shard, followed by its sixteen hex digits and
// ".bin".
inline constexpr std::string_view kPsoPackfilePrefix = "psopack-";
// The largest single PSO payload a packfile record may carry.
inline constexpr uint64_t kPsoPackfileMaxEntryBytes = kPsoBlobMaxBytes;

// True only for the exact spelling "1"; anything else leaves the packfile
// path off.
bool PsoPackfileShardedFromValue(const char* value);

// What a packfile record was translated under. Both fields come from the
// translation that produced the blob: the options digest is the lifter's
// LiftOptionsDigest and the shader IR digest is the program identity the lift
// read. Two certificates match only when both fields agree.
struct PsoTranslationCertificate {
    uint64_t lift_options_digest = 0;
    uint64_t shader_ir_digest = 0;

    friend bool operator==(const PsoTranslationCertificate&,
                           const PsoTranslationCertificate&) = default;
    bool Matches(const PsoTranslationCertificate& other) const noexcept {
        return lift_options_digest == other.lift_options_digest &&
               shader_ir_digest == other.shader_ir_digest;
    }
};

struct PsoPackfileStats {
    uint64_t shards = 0;               // shard files scanned or opened
    uint64_t entries_indexed = 0;      // valid records found at open
    uint64_t appends = 0;              // records appended
    uint64_t append_failures = 0;      // appends that could not be written
    uint64_t lookups = 0;              // lookups asked
    uint64_t hits = 0;                 // lookups answered from a live record
    uint64_t misses = 0;               // lookups with no live record
    uint64_t certificate_mismatches = 0;  // records refused by their certificate
    uint64_t stale_rejected = 0;       // records refused by certificate, scope or payload
    uint64_t corrupt_entries = 0;      // malformed records or tails found at open or read
    uint64_t compaction_runs = 0;      // compactions that rewrote a shard
    uint64_t compacted_entries = 0;    // dead or corrupt records dropped by compaction
    uint64_t reclaimed_bytes = 0;      // shard bytes compaction gave back
    uint64_t bytes_appended = 0;       // header and payload bytes appended
};

// One directory of sharded append-only PSO packfiles. Thread-safe: every entry
// point serialises on the store's own lock. A directory is scanned once when
// SetDirectory is called; later appends and lookups use the in-memory index and
// the shard's open stream, so no per-PSO stat or open is made.
class ShardedPsoPackfile {
public:
    ShardedPsoPackfile();
    explicit ShardedPsoPackfile(std::string directory,
                               uint32_t shard_count = kPsoPackfileShardCount);
    ~ShardedPsoPackfile();
    ShardedPsoPackfile(const ShardedPsoPackfile&) = delete;
    ShardedPsoPackfile& operator=(const ShardedPsoPackfile&) = delete;

    // Points the store at `directory` with `shard_count` shards (zero keeps the
    // default), scanning every existing shard once into the index. A missing
    // directory is created. Setting a new directory drops the previous index.
    void SetDirectory(std::string directory,
                      uint32_t shard_count = kPsoPackfileShardCount);
    const std::string& directory() const noexcept;
    uint32_t shard_count() const noexcept;
    static std::string ShardFileName(uint32_t shard_index);

    // The adapter and driver scope records are appended and looked up under.
    void SetScope(const PsoBlobScope& scope);
    const PsoBlobScope& scope() const noexcept;

    // Appends one record for `state_digest` under the current scope and
    // certificate. A previous live record of the same key stays in the shard
    // until the next compaction and is no longer indexed. False when there is
    // no directory, the payload is empty or past kPsoPackfileMaxEntryBytes, or
    // the append could not be written.
    bool Append(uint64_t state_digest, const PsoTranslationCertificate& certificate,
                const void* blob, size_t size);

    // Looks up one record. A record whose certificate differs is refused and
    // counted as a mismatch, and marked dead for compaction; a record whose
    // payload checksum fails is refused and counted as stale. On a hit `out`
    // carries exactly the stored payload bytes.
    bool Lookup(uint64_t state_digest, const PsoTranslationCertificate& certificate,
                std::vector<uint8_t>& out);

    // Rewrites every shard that holds a dead, superseded or corrupt record with
    // only its live records, preserving append order, and answers how many
    // records were dropped. Shards with nothing to drop are left untouched.
    uint64_t Compact();

    // Live records currently indexed.
    size_t EntryCount() const;
    std::vector<uint64_t> Keys() const;
    PsoPackfileStats Stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// F29: which pipeline states are resident in host memory
// ---------------------------------------------------------------------------
//
// The states a title builds are not the states it draws with: a run that streams
// creates tens of thousands of variants and draws with the few hundred the frame
// asks for. Every state the device keeps is driver host memory that never comes
// back until the device goes, so a graphics state whose blob has been written to
// disk can be dropped and rebuilt from that blob on the frame that needs it again.
// A compute state is never dropped: a dispatch is recorded between the state's
// creation and its use, and the cost of rebuilding one is not bounded the way a
// draw's is.

enum class PsoKind : uint8_t { kGraphics, kCompute };

struct PsoResidencyStats {
    uint64_t tracked = 0;         // states ever registered
    uint64_t drawn = 0;           // marks of a state being bound or drawn with
    uint64_t sweeps = 0;
    uint64_t candidates = 0;      // cold states a sweep named, all sweeps
    uint64_t evicted = 0;
    uint64_t retained_compute = 0;  // compute states a sweep refused to name
    uint64_t retained_hot = 0;      // graphics states a sweep refused to name
    uint64_t dropped_once = 0;      // states remembered as released at least once
    // Issue #997: cull-chain states a sweep, a hot-set release or a shed refused
    // to name while protection is armed.
    uint64_t retained_cull_chain = 0;
    uint64_t resident_graphics = 0;
    uint64_t resident_compute = 0;
};

// The residency of one device's pipeline states, keyed the same way the device's
// own cache is.
class PsoResidencyTracker {
public:
    explicit PsoResidencyTracker(uint64_t max_resident_graphics = kDefaultPsoResidentGraphics,
                                 uint32_t cold_after_sweeps = kDefaultPsoColdSweeps,
                                 uint32_t max_idle_graphics = 0);

    // Issue #997: `role` tags a cull-chain state (depth-pyramid or
    // occlusion-cull); an untagged state keeps the plain default. With cull-chain
    // protection armed a cull-chain state is never named by ColdGraphics,
    // TakeUndrawnGraphics or GraphicsToShed and MarkEvicted refuses to release it.
    void Track(uint64_t key, PsoKind kind, PsoChainRole role = PsoChainRole::kNone);
    void SetCullChainProtectionArmed(bool armed);
    bool cull_chain_protection_armed() const;
    // Files `role` for a tracked state (or remembers it for the next Track) and
    // answers false only when `role` is not a culling role.
    bool SetChainRole(uint64_t key, PsoChainRole role);
    PsoChainRole ChainRoleOf(uint64_t key) const;
    bool IsCullChainProtected(uint64_t key) const;
    // Records that the state was bound or drawn with. A state that was never
    // tracked is ignored, so a creation path that skipped tracking cannot be
    // resurrected by a draw.
    void MarkDrawn(uint64_t key);
    bool IsResident(uint64_t key) const;
    bool KindOf(uint64_t key, PsoKind* out) const;

    // Names the graphics states that are cold now: at most
    // `resident_graphics - ceiling` of them, oldest first, and none that was drawn
    // with in the last `cold_after_sweeps` sweeps. Compute states are never named.
    std::vector<uint64_t> ColdGraphics();
    // Issue #1224: the same cold selection against a caller-supplied resident
    // graphics target, capped at `max_evictions` states. Used by the COM
    // cache-record sweep, whose target is its own named value rather than the
    // handle-path tracker ceiling. The tracker ceiling stays unchanged.
    std::vector<uint64_t> ColdGraphicsToward(uint64_t target_resident,
                                             uint64_t max_evictions);
    // Drops a state the caller has already persisted and released.
    void MarkEvicted(uint64_t key);

    // F57 (issue #204): the hot-set release. Clears every state's drawn-since-flush
    // mark and answers the resident graphics states that drew with none of the
    // window that just closed: the ones a flush releases as soon as their per-PSO
    // blob is written, rather than after several cold sweeps. Compute states are
    // never named, and a state remembered as dropped once is spared here - the
    // routine release never takes it a second time, so a one-shot draw that
    // repeats is not dropped again; only the OOM shed may take it.
    std::vector<uint64_t> TakeUndrawnGraphics();

    // F57: the graphics states an OOM shed takes, oldest draw first, at most
    // `max_keys` of them: the states the last flush window did not draw with,
    // then the dropped-once ones the routine release spares, then the drawn
    // ones. Compute states are never named. A shed is not a sweep and moves no
    // window; the caller decides when the room has been reclaimed.
    std::vector<uint64_t> GraphicsToShed(size_t max_keys);

    // F57: true when this state was released at least once. A state that was
    // dropped and is made again keeps the mark, which is what the release and
    // the shed read.
    bool WasDroppedOnce(uint64_t key) const;

    uint64_t resident_graphics() const;
    // Idle (undrawn since the window opened) graphics states, and whether an
    // optional per-object idle ceiling is exceeded. Zero ceiling keeps the
    // previous uncapped behaviour.
    uint64_t idle_graphics() const;
    bool IdleOverCap() const;
    // The number of graphics states the tracker lets stay resident, which is what a
    // caller compares its own count against to decide that a sweep is due.
    uint64_t ceiling_graphics() const { return max_resident_graphics_; }
    PsoResidencyStats Stats() const;

private:
    struct Entry {
        PsoKind kind = PsoKind::kGraphics;
        uint64_t last_drawn_sweep = 0;
        uint64_t use_count = 0;
        bool resident = true;
        // F57: whether a draw of this state landed in the flush window that is
        // still open. False is the honest default for a state just registered:
        // a state that is made and never drawn is the first one a release takes.
        bool drawn_since_flush = false;
        // Issue #997: the culling role the state was tagged with.
        PsoChainRole chain_role = PsoChainRole::kNone;
    };

    // Called with `mutex_` held: whether `key` is a cull-chain state under armed
    // protection.
    bool ProtectedLocked(uint64_t key) const;
    // Called with `mutex_` held: opens a sweep window and names at most
    // `target_resident` above `resident_graphics` cold graphics states, capped
    // at `max_evictions`.
    std::vector<uint64_t> ColdGraphicsLocked(uint64_t target_resident,
                                             uint64_t max_evictions);

    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, Entry> entries_;
    std::unordered_map<uint64_t, PsoChainRole> pending_roles_;
    bool cull_chain_protection_armed_ = false;
    // F57: the states released at least once. The mark outlives the release -
    // a re-created state is still marked - and is what spares a one-shot draw
    // from the routine release after its second life begins.
    std::unordered_set<uint64_t> dropped_once_;
    uint64_t max_resident_graphics_ = kDefaultPsoResidentGraphics;
    uint32_t cold_after_sweeps_ = kDefaultPsoColdSweeps;
    uint32_t max_idle_graphics_ = 0;
    uint64_t sweep_ = 0;
    uint64_t resident_graphics_ = 0;
    uint64_t resident_compute_ = 0;
    PsoResidencyStats stats_{};
};

struct PsoEvictionOutcome {
    uint64_t considered = 0;     // cold states the sweep named
    uint64_t persisted = 0;      // blobs written before the state was dropped
    uint64_t persist_failed = 0;  // states kept because their blob was not written
    uint64_t evicted = 0;        // states the caller dropped
};

// Persist then evict, one state at a time: a state whose blob could not be written
// stays resident, because dropping it would lose the compile it holds. `evict` is
// the caller's own release of the state and is only called after `persist`
// answered true.
PsoEvictionOutcome PersistThenEvict(PsoResidencyTracker& tracker,
                                    const std::vector<uint64_t>& cold,
                                    const std::function<bool(uint64_t)>& persist,
                                    const std::function<void(uint64_t)>& evict);

// Issue #1219: the created-state ceiling on the COM cache-record path. A plain
// positive decimal is the most states the record admits in one run; unset,
// empty, non-decimal or zero leaves the ceiling off. The class B control is
// read per call, the same way BLACKWALL_PSO_EVICT is read.
inline constexpr std::string_view kPsoCreatedCeilingEnvVar =
    "BLACKWALL_PIPELINE_CREATED_CEILING";
uint64_t PsoCreatedCeilingFromValue(const char* value);

// Issue #1224: the named per-sweep resident target of the COM cache-record
// sweep. A plain positive decimal is an explicit positive number of resident
// graphics states to keep; "A/B" is a fraction of the current resident graphics
// count (the target is the ceiling of resident * A / B). Unset, empty, zero or
// any invalid spelling leaves the target unarmed and the sweep on the existing
// residency ceiling. The class B control is read per call.
inline constexpr std::string_view kPipelineComSweepTargetEnvVar =
    "BLACKWALL_PIPELINE_COM_SWEEP_TARGET";
// The most states one COM cache-record sweep may evict.
inline constexpr uint64_t kComSweepMaxEvictions = 512;
// The largest explicit count or fraction term the switch accepts.
inline constexpr uint64_t kMaxComSweepTargetValue = 1000000;

struct ComSweepTargetSpec {
    enum class Kind : uint8_t { kDefault = 0, kCount = 1, kFraction = 2 };
    Kind kind = Kind::kDefault;
    uint64_t count = 0;       // kCount: resident graphics the sweep aims to keep
    uint64_t numerator = 0;   // kFraction: resident share to keep
    uint64_t denominator = 0; // kFraction: share denominator
    bool armed() const noexcept { return kind != Kind::kDefault; }
};
// Parses the switch text; anything but a positive decimal or "A/B" with both
// terms positive, A <= B and each term at most kMaxComSweepTargetValue is the
// unarmed default.
ComSweepTargetSpec ComSweepTargetFromValue(const char* value);
// The resident graphics count the target names for `resident_graphics`. The
// unarmed spec answers the caller's own ceiling passed in by Sweep; a fraction
// rounds up so a non-empty resident set never targets zero.
uint64_t ComSweepTargetResident(const ComSweepTargetSpec& spec,
                                uint64_t resident_graphics) noexcept;
// Issue #1225: the cache-desc record call ceiling, separate from the
// created-state ceiling. A plain positive decimal is the most cache-desc record
// calls the path answers in one run, counted in record calls including reuse
// hits; unset, empty, non-decimal or zero leaves the ceiling off. The class B
// control is read per call, the same way the created-state ceiling is read.
inline constexpr std::string_view kPsoRecordCallCeilingEnvVar =
    "BLACKWALL_PIPELINE_RECORD_CALL_CEILING";
uint64_t PsoRecordCallCeilingFromValue(const char* value);

// Issue #1221: the pre-translation key of a graphics state on the COM
// cache-record path. The caller supplies the raw console-stage digests and the
// description's output fields, so the key is known before any shader stage is
// translated or any proxy is allocated. The stage order is VS, PS, GS, HS, DS;
// a stage the description does not name is zero. The key is device-free and a
// test can drive it without a device.
struct ComGraphicsCacheKeyInputs {
    uint64_t stage_digests[5] = {};  // raw console-stage digests, VS PS GS HS DS
    uint32_t render_target_count = 0;
    uint32_t rtv_formats[8] = {};
    uint32_t dsv_format = 0;
    uint32_t sample_count = 0;
    uint64_t root_signature_digest = 0;
};
uint64_t ComGraphicsCacheRecordKey(const ComGraphicsCacheKeyInputs& inputs);

// Issue #1235: the pre-translation key of one pipeline-cache description record
// on the COM path. Issue #1241: the reuse identity folds the root signature
// digest, the raw stage-slot code digests and the fixed-function shape, the
// same stable fields the #1221 pre-translation key names. The two leading
// structure blocks, the copied metadata and the record size word at +0x118 are
// not part of it: the console cache walker rewrites them between repeated
// requests for one record, and folding them made every early admission miss in
// round 55H and 55I. The caller hands over the digests before any block is
// translated or any host description is built, so a repeated record finds the
// state its first request created and returns the held proxy without
// translating or allocating. The key is device-free and a test can drive it
// without a device.
inline constexpr uint32_t kComCacheDescMaxBlocks = 9;
struct ComCacheDescKeyInputs {
    uint64_t root_signature_digest = 0;
    uint32_t block_count = 0;  // stage-slot blocks only, the lead blocks excluded
    uint64_t code_digests[kComCacheDescMaxBlocks] = {};
    uint64_t code_sizes[kComCacheDescMaxBlocks] = {};
    // Issue #1261: the decoded state inputs the host state is actually built
    // from. The raw leading structure blocks and copied metadata vary between
    // repeated requests for one record, so the key folds their decoded shapes
    // instead: the full fixed-function state (blend, rasterizer, depth-stencil,
    // topology, sample and render-target shape), the vertex input signature
    // (input layout and lift contract) and each stage block's decoded metadata
    // (root layout, used tables and stage signature). Two records whose decoded
    // states differ never share a key.
    uint64_t fixed_function_digest = 0;
    uint64_t input_signature_digest = 0;
    uint64_t stage_metadata_digests[kComCacheDescMaxBlocks] = {};
    uint32_t render_target_count = 0;
    uint32_t rtv_formats[8] = {};
    uint32_t dsv_format = 0;
    uint32_t sample_count = 0;
};
uint64_t ComCacheDescRecordKey(const ComCacheDescKeyInputs& inputs);

// Issue #1198: the handle-path graphics state key. A handle-path cache entry
// used to be named by the two translated shader hashes, the root signature
// handle, the colour format and the sample count alone, so two states with the
// same shaders and target layout but different blend, rasterizer or
// depth-stencil state shared one host PSO. `HandleGraphicsFixedFunctionKey`
// carries the complete fixed-function shape and
// `HandleGraphicsFixedFunctionDigest` folds it; the three state hashes are the
// same digests the pipeline book records for the blend, rasterizer and
// depth-stencil blocks. `HandleGraphicsPsoKey` mixes that digest with both
// shader hashes, the colour format, the sample count and the root signature
// digest, and both the in-memory cache and the blob store are keyed by it. The
// key is device-free and a test can drive it without a device.
struct HandleGraphicsFixedFunctionKey {
    uint32_t primitive_topology_type = 3;  // D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE
    uint32_t sample_mask = 0xFFFFFFFFu;
    uint32_t render_target_count = 1;
    uint32_t rtv_formats[8] = {28u, 0, 0, 0, 0, 0, 0, 0};
    uint32_t dsv_format = 0;
    uint32_t sample_count = 1;
    uint64_t blend_state_hash = 0;
    uint64_t rasterizer_state_hash = 0;
    uint64_t depth_stencil_state_hash = 0;
};
uint64_t HandleGraphicsFixedFunctionDigest(const HandleGraphicsFixedFunctionKey& key);
uint64_t HandleGraphicsPsoKey(uint64_t vs_translated_hash, uint64_t ps_translated_hash,
                              uint32_t rtv_format, uint32_t sample_count,
                              uint64_t root_signature_digest,
                              uint64_t fixed_function_digest);

// Issue #1235: how one pipeline-cache description record's answer counts. A
// record answered from the held COM cache-record proxy created no state and no
// proxy, so it is counted as a reuse and never as a created cache-desc state;
// a record the creation path built counts as created and, when the built state
// is depth-only, as one created depth-only state; a refusal counts as refused
// only. The shim applies this rule to every record answer and a device-free
// test drives it.
struct CacheDescRecordCounts {
    bool created = false;     // counts as a created cache-desc state
    bool depth_only = false;  // counts as a created depth-only state
    bool reused = false;      // answered from the held COM cache-record proxy
    bool refused = false;     // the record was refused or the state build failed
};
CacheDescRecordCounts ClassifyCacheDescRecordAnswer(bool succeeded, bool com_reuse_hit,
                                                    bool depth_only_shape);

// Issue #1219: the device-free residency and creation record for the COM
// cache-record path. The handle path kept its states in the device `pso_cache`
// and tracked them, while the COM cache-record path only handed each state to
// the title and forgot it: no sweep, no residency mark and no created-state
// ceiling. The record tracks every admitted key through the shared
// PsoResidencyTracker, answers a repeated key from the held set without a new
// creation, refuses a new key once the created-state ceiling is reached, and
// sweeps the cold states through a caller-supplied persist and evict pair. The
// caller keeps the host objects; this type only counts and decides, so a test
// can drive it without a device.
struct ComCacheRecordStats {
    uint64_t created = 0;          // creations admitted since the record was made
    uint64_t reused = 0;           // requests answered from the held set
    uint64_t ceiling_refused = 0;  // new creations refused by the created ceiling
    uint64_t swept = 0;            // held states a sweep released
    uint64_t persist_failed = 0;   // states a sweep kept because persist answered false
    uint64_t resident = 0;         // states the record holds now
    // Issue #1224: the outcome of the last sweep, reported on this existing
    // statistics surface. Resident counts are resident graphics before and
    // after the sweep; evicted and refused are that sweep's own outcome.
    uint64_t sweep_resident_before = 0;
    uint64_t sweep_resident_after = 0;
    uint64_t sweep_evicted = 0;
    uint64_t sweep_refused = 0;
    uint64_t sweep_target = 0;
    // Issue #1225: cache-desc record calls answered (reuse hits and creations
    // alike) and new records refused by the record call ceiling.
    uint64_t record_calls = 0;
    uint64_t record_ceiling_refused = 0;
};

class ComPsoCacheRecord {
public:
    enum class Decision { kCreate, kReuse, kRefused };

    explicit ComPsoCacheRecord(uint64_t resident_ceiling = kDefaultPsoResidentGraphics,
                               uint64_t created_ceiling = 0,
                               uint32_t cold_after_sweeps = kDefaultPsoColdSweeps,
                               ComSweepTargetSpec sweep_target = {});

    // Sets the created-state ceiling; zero turns it off.
    void SetCreatedCeiling(uint64_t ceiling);
    uint64_t created_ceiling() const;

    // Issue #1224: sets the per-sweep resident target; an unarmed spec leaves
    // the sweep on the residency ceiling.
    void SetSweepTarget(ComSweepTargetSpec target);
    ComSweepTargetSpec sweep_target() const;
    // Issue #1225: sets the cache-desc record call ceiling; zero turns it off.
    void SetRecordCeiling(uint64_t ceiling);
    uint64_t record_ceiling() const;
    uint64_t record_calls() const;

    // Decides one creation request for `key`. A key the record holds is a reuse
    // and never counts against the ceilings. When `record_call` is true the
    // request is a cache-desc record call: it is counted in the record calls
    // (reuse hits and creations alike), and at the non-zero record call ceiling
    // a new record is refused before the created-state ceiling is asked, with
    // `refused_by_record_ceiling` set when the caller passes it. A reuse hit is
    // still answered at the record call ceiling. A new key is refused (and
    // counted) when a non-zero created ceiling is already reached; otherwise
    // the key is tracked as resident and counted as one creation.
    Decision Admit(uint64_t key, PsoKind kind = PsoKind::kGraphics,
                   PsoChainRole role = PsoChainRole::kNone,
                   bool record_call = false,
                   bool* refused_by_record_ceiling = nullptr);
    // Takes back an admitted creation whose host state could not be built, so a
    // failed compile does not spend the ceiling or stay resident.
    void Rollback(uint64_t key);
    bool Holds(uint64_t key) const;
    bool IsResident(uint64_t key) const;
    void MarkDrawn(uint64_t key);

    uint64_t created() const;
    bool CeilingReached() const;
    // True when the shim should sweep: the resident graphics count is over the
    // residency ceiling, or over the named per-sweep target when one is armed,
    // or the creation cadence (every 64 creations) is due. Below the target the
    // trigger is unchanged.
    bool ShouldSweep() const;

    // Releases the cold graphics states: `persist` is asked first for each key
    // and a false answer keeps the state held; `evict` releases the caller's
    // host object and is only called after `persist` answered true. Both
    // callbacks run without the record's lock and must not call back into the
    // record. Issue #1224: when a target is armed the sweep names the oldest
    // undrawn states above the target, capped at kComSweepMaxEvictions, and
    // records resident before and after, evictions and refusals on Stats().
    PsoEvictionOutcome Sweep(const std::function<bool(uint64_t)>& persist,
                             const std::function<void(uint64_t)>& evict);

    ComCacheRecordStats Stats() const;
    const PsoResidencyTracker& residency() const { return residency_; }

private:
    mutable std::mutex mutex_;
    PsoResidencyTracker residency_;
    uint64_t created_ = 0;
    uint64_t created_ceiling_ = 0;
    uint64_t reused_ = 0;
    uint64_t ceiling_refused_ = 0;
    uint64_t swept_ = 0;
    uint64_t persist_failed_ = 0;
    ComSweepTargetSpec sweep_target_;
    uint64_t last_sweep_resident_before_ = 0;
    uint64_t last_sweep_resident_after_ = 0;
    uint64_t last_sweep_evicted_ = 0;
    uint64_t last_sweep_refused_ = 0;
    uint64_t last_sweep_target_ = 0;
    uint64_t record_ceiling_ = 0;
    uint64_t record_calls_ = 0;
    uint64_t record_ceiling_refused_ = 0;
    std::unordered_set<uint64_t> held_;
};

// ---------------------------------------------------------------------------
// Issue #1122: answering a compile from the removal latch
// ---------------------------------------------------------------------------
//
// Once a device's removal latch is set, every guarded graphics and compute
// compile that follows is answered from the stored removal reason instead of
// calling the host driver on a dead device. The first failing call still goes
// through removal detection and latches the reason itself. `removed` and
// `stored_reason` are the latch as the shim's compile entry points read it, and
// `compile_port` is whatever would call the host: with the latch set it is
// never called. The device-free test drives this helper with a stub port to
// prove no host call happens after the latch.

struct CompileLatchAnswer {
    int32_t hr = 0;           // the compile result the caller hands back
    bool from_latch = false;  // true when the latch answered and the port was not called
};

template <typename CompilePort>
inline CompileLatchAnswer CompileThroughRemovalLatch(bool removed, int32_t stored_reason,
                                                     CompilePort&& compile_port) {
    CompileLatchAnswer answer;
    if (removed && stored_reason != 0) {
        answer.hr = stored_reason;
        answer.from_latch = true;
        return answer;
    }
    answer.hr = static_cast<int32_t>(compile_port());
    return answer;
}

}  // namespace blackwall::gpu
