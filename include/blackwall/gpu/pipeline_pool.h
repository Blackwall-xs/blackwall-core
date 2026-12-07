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

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::gpu {

// The bounded wait, in milliseconds, and the two switches that reach the shim
// through the environment. The shim is a DLL with its own copy of this library,
// so the runner publishes these before any title or shim is loaded.
inline constexpr std::string_view kPipelineWaitEnvVar = "BLACKWALL_PIPELINE_WAIT_MS";
inline constexpr std::string_view kPipelineWorkersEnvVar = "BLACKWALL_PIPELINE_WORKERS";
inline constexpr std::string_view kPipelineBookEnvVar = "BLACKWALL_PIPELINE_BOOK";
inline constexpr std::string_view kPipelineWarmupEnvVar = "BLACKWALL_PIPELINE_WARMUP";

// The wait a run gets without asking: zero, which leaves every compile on the
// caller's thread and is what every run did before this component existed.
inline constexpr uint32_t kDefaultPipelineWaitMs = 0;
// The workers a pool starts with when the run does not say.
inline constexpr uint32_t kDefaultPipelineWorkers = 2;
// The number of workers past which the pool stops growing. A pool wider than
// this costs more in driver contention than it saves in wall time.
inline constexpr uint32_t kMaxPipelineWorkers = 16;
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

// Only a plain decimal number is a wait; anything else leaves the default.
uint32_t PipelineWaitMsFromValue(const char* value);
// The worker count a published value names, clamped to [1, kMaxPipelineWorkers].
uint32_t PipelineWorkersFromValue(const char* value);
// The directory a book switch names, or an empty string. The switch's value is
// the directory itself, not a flag: a run that wants a book says where.
std::string PipelineBookFromValue(const char* value);

// What an `Await` decided.
enum class PipelineWait : uint8_t {
    kReady,     // the compile finished; the state can be used
    kTimedOut,  // the wait ran out; the caller compiles it itself
    kBad,       // the state is remembered as bad; do not wait for it
    kSkipped,   // no compile is tracked under this key
};

struct PipelineAwaitResult {
    PipelineWait outcome = PipelineWait::kSkipped;
    // True when this key had already used its one wait, so this call did not
    // wait at all.
    bool waited_before = false;
    // How long this call waited, in microseconds.
    uint64_t waited_us = 0;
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
};

// One worker pool over pipeline compiles.
//
// The compile a caller submits is its own: no buffer, description or device is
// interpreted here. A compile returns `Status`, and a failed one is recorded
// against its key. `Submit` never blocks on a worker and never runs the compile
// on the calling thread.
class PipelineWorkerPool {
public:
    using Compile = std::function<Status()>;

    explicit PipelineWorkerPool(uint32_t workers = kDefaultPipelineWorkers,
                                uint32_t wait_ms = kDefaultPipelineWaitMs,
                                uint64_t slow_micros = kDefaultSlowPipelineMicros,
                                uint32_t bad_strikes = kDefaultBadPipelineStrikes);
    ~PipelineWorkerPool();

    PipelineWorkerPool(const PipelineWorkerPool&) = delete;
    PipelineWorkerPool& operator=(const PipelineWorkerPool&) = delete;

    // Starts a compile for `key`. False when the key is already queued or
    // finished, or is remembered as bad (nothing is started for it).
    bool Submit(uint64_t key, Compile compile);

    // Waits for `key`, at most once and at most `wait_ms`. The first call for a
    // key waits; a later call returns the state it sees without waiting.
    PipelineAwaitResult Await(uint64_t key);

    // Runs `compile` on the calling thread, unless `key` is remembered as bad
    // (a StatusCode::Unsupported refusal then, without running anything).
    Status CompileNow(uint64_t key, const Compile& compile);

    bool IsBad(uint64_t key) const;
    bool IsSlow(uint64_t key) const;
    // True when this pool already built `key`: it is queued nowhere and its
    // compile finished successfully.
    bool IsDone(uint64_t key) const;
    // Records a strike against `key` without a compile, which is what a caller
    // that gave up on a state outside the pool does.
    void MarkBad(uint64_t key);

    // Waits for every queued and running compile.
    void Drain();

    PipelinePoolStats Stats() const;

    std::vector<uint64_t> BadKeys() const;
    std::vector<uint64_t> SlowKeys() const;

    // The journal survives the process, so a bad state stays bad on the next
    // boot instead of stalling it a second time. `Load` replaces what the pool
    // remembers; `Save` writes what it holds now.
    bool SaveJournal(const std::string& path) const;
    bool LoadJournal(const std::string& path);

    uint32_t wait_ms() const noexcept { return wait_ms_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    uint32_t wait_ms_ = kDefaultPipelineWaitMs;
};

// One line of a pipeline book: the state a run built, named by what decides it
// and not by the handles the session happened to use, so a later run recognises
// it. `key` is the same digest the pipeline library names the state by.
struct PipelineBookEntry {
    uint64_t key = 0;
    // "graphics" or "compute".
    std::string kind;
    uint64_t vs_digest = 0;
    uint64_t ps_digest = 0;
    uint64_t root_signature_digest = 0;
    uint64_t shader_bytes = 0;
    uint32_t rtv_format = 0;
    uint32_t sample_count = 1;
    // The console shader blobs the state was built from, beside the book. A
    // shader with no recorded blob has an empty name and is not warmed.
    std::string vs_blob;
    std::string ps_blob;
};

std::string PipelineBookShaderBlobName(uint64_t digest);
bool AppendPipelineBook(const std::string& path, const PipelineBookEntry& entry);
std::vector<PipelineBookEntry> ReadPipelineBook(const std::string& path);

// Keeps the entries whose key belongs to shard `index` of `process_count`, so
// several processes cover the book once and never the same state twice.
std::vector<PipelineBookEntry> WarmupShard(const std::vector<PipelineBookEntry>& entries,
                                           uint32_t index, uint32_t process_count);

struct WarmupReport {
    uint64_t entries = 0;      // entries in the shard, duplicates included
    uint64_t unique = 0;
    uint64_t warmed = 0;
    uint64_t failed = 0;
    uint64_t skipped_bad = 0;
    uint64_t slow = 0;
    uint64_t elapsed_us = 0;
};

// Runs one shard through `pool`: every entry is submitted, bad entries are
// skipped before the compile is called, a failure is recorded against its key,
// and the report says what happened. `compile` is nil in a dry run, where the
// report is the plan alone.
WarmupReport WarmPipelineShard(const std::vector<PipelineBookEntry>& shard,
                               PipelineWorkerPool& pool,
                               const std::function<Status(const PipelineBookEntry&)>& compile);

}  // namespace blackwall::gpu
