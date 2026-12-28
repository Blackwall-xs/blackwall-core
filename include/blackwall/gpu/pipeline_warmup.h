// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F9 - the offline warm-up of a recorded pipeline book.
//
// A run that was asked for a pipeline book leaves one line per state it built
// beside the console shader blobs the state was built from. `warm-pipeline-cache`
// reads that book, cuts it into shards so several processes can cover it at
// once, and translates the shaders of its own shard through the same worker
// pool a title's pipelines are built through. A bad state is skipped, and the
// journal the run wrote beside the cache is carried in and written back, so a
// state that cannot build is not attempted again on every warm-up.
//
// What this does not do is build the host pipelines: an ID3D12PipelineLibrary is
// the live device's object, and this program has no device and no title. The
// library half of the cache is filled by the run that owns the device (stage
// C3), which is why the warm-up's job is to make that run's shader work cheap.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/warm_manifest.h"

namespace blackwall::gpu {

struct WarmupOptions {
    // Where the book, its shader blobs and its journal live.
    std::string book_directory;
    // F29: where the per-PSO driver blobs of the same run live. A warm-up given
    // this directory and a scope keeps the blobs this machine's adapter and driver
    // wrote and deletes the ones another driver or another card left behind, which
    // is what a driver update would otherwise accumulate. Empty means the
    // directory is left alone.
    std::string pso_blob_directory;
    PsoBlobScope pso_blob_scope{};
    // Issue #525: zero asks the machine for a RAM-bounded worker plan capped by
    // the compile job cap; an explicit count is bounded by the same RAM band
    // and job cap.
    uint32_t workers = 0;
    // The bounded wait a compile gets before it is built on the caller's thread.
    // Zero is allowed here: the warm-up has no frame to protect.
    uint32_t wait_ms = kDefaultPipelineWaitMs;
    // Issue #525: the card and host figures the warm-start preload ceiling
    // reads. All zero (the default) leaves the ceiling unknown and stops
    // nothing; a caller with a device fills the card fields from DXGI and the
    // RAM floors from the host's memory status.
    PreloadMemoryFacts preload_memory{};
    // The shard this process covers, of how many.
    uint32_t shard_index = 0;
    uint32_t shard_count = 1;
    // A dry run plans the shard and translates nothing.
    bool dry_run = false;
    // When non-empty, `prepare-shaders` writes FormatWarmCacheCoverageJson
    // of the verified manifest coverage to this path beside the manifest.
    std::string coverage_json_path;
    // Issue #654: names a drawn hot set path explicitly. Empty means
    // `prepare-shaders` looks for drawn-pipelines.txt in the book directory
    // and measures the hot set coverage only when that file is present.
    std::string hotset_path;
    // Issue #1229: clears the refusal journal beside the book before the
    // warm-up reads it, so states a previous translator identity refused are
    // retried. With it false (the default) the journal is read as it stands.
    bool reset_refusal_journal = false;
};

struct WarmupSummary {
    WarmupReport report;
    // Entries whose blob was not recorded, so there was nothing to translate.
    uint64_t skipped_no_blob = 0;
    // The shaders translated, and the bytes they produced.
    uint64_t shaders_translated = 0;
    uint64_t translated_bytes = 0;
    // Issue #564: how many of the shaders translated named at least one
    // unlowered RDNA2 form, so a warm-up reports them beside the counters it
    // already carries instead of leaving a partial lowering silent. The forms
    // themselves are logged by the translation, one line per program.
    uint64_t shaders_with_unsupported_opcodes = 0;
    // F29: the per-PSO blob files the warm-up kept and pruned, so a run reports
    // what a driver update did to the cache rather than silently rewriting it.
    uint64_t pso_blobs_pruned = 0;
    // Issue #532: the warm manifest verify taken before this warm start, and
    // whether a whole-book warm-up wrote a fresh manifest afterwards.
    WarmManifestVerify manifest{};
    bool manifest_written = false;
    // Issue #584: the coverage of the warm cache this warm start verified.
    WarmCacheCoverageReport coverage{};
    // Issue #1229: refusal records the warm-up journal holds after the run,
    // and states it skipped because the journal already named them.
    uint64_t refusal_records = 0;
    uint64_t refused_previously = 0;
};

// Runs one shard of the book in `options.book_directory`. A directory with no
// book is not an error: the summary reports no entries, which is what a first
// run before any book was recorded looks like.
WarmupSummary WarmPipelineBook(const WarmupOptions& options);

// Issue #576: starts the in-run preload of the recorded pipeline book. Reads
// the book in `book_directory` (`pipeline-book.jsonl`), builds the warm-start
// preload ceiling from the published card-tenths and RAM-floor switches and
// `memory_facts`, reads the bad set of `known_bad` without writing to it, and
// submits the states the ceiling admits to the run's own preload pool (of
// `workers` threads) through `PlanPipelinePreload` and `PipelinePreloadRun::Start`.
// It never waits for a worker and never compiles anything itself: `compile` is
// the caller's sink and runs on the preload pool's workers. A directory with no
// book is an empty run and not an error. The returned run is never null.
std::shared_ptr<PipelinePreloadRun> StartPipelineBookPreload(
    const std::string& book_directory,
    const PipelineWorkerPool& known_bad,
    const std::function<Status(const PipelineBookEntry&)>& compile,
    const PreloadMemoryFacts& memory_facts,
    uint32_t workers = kDefaultPipelineWorkers);

// Issue #1107: what the in-run preload sinks do for one admitted state.
// `compile` lifts the recorded shaders into the device cache, the sink the
// preload has always taken. `build_host_pso`, when set, is called after a
// successful `compile` for an admitted entry whose full description is present
// (a compute entry since issue #1107, a graphics entry with its recorded state
// shape since issue #1149) and whose book header matched this host; it returns
// Ok only when it built the host PSO at device creation from a matching
// translation certificate. An empty `build_host_pso` keeps every state
// lift-only.
struct PipelinePreloadSink {
    std::function<Status(const PipelineBookEntry&)> compile;
    std::function<Status(const PipelineBookEntry&)> build_host_pso;
};

// Issue #1107: reads the pipeline book header in `book_directory` and compares
// it with `host_identity`. A book with no header line answers `kUnchecked`
// (an older book, lifted as before); a header whose adapter, driver and
// lifting ABI all match answers `kMatched`; any difference answers `kMismatch`.
PipelinePreloadIdentity EvaluatePipelineBookIdentity(
    const std::string& book_directory, const PipelineBookHostIdentity& host_identity);

// Issue #1107: the host-identity-aware preload. Reads the book and its header,
// evaluates the identity outcome, admits entries only when the header matches
// or is absent, and builds host PSOs only when it matched and the entry
// carries its full description. The run never waits for a worker and is never
// null.
std::shared_ptr<PipelinePreloadRun> StartPipelineBookPreload(
    const std::string& book_directory,
    const PipelineWorkerPool& known_bad,
    const PipelinePreloadSink& sink,
    const PreloadMemoryFacts& memory_facts,
    const PipelineBookHostIdentity& host_identity,
    uint32_t workers = kDefaultPipelineWorkers);

}  // namespace blackwall::gpu
