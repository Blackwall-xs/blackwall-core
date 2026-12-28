// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// std::getenv is the switch reader the rest of the tree uses; MSVC marks it
// deprecated without this, which this file's warning policy turns into an error.
#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/gpu/pipeline_warmup.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "blackwall/gpu/device_class.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/warm_manifest.h"

namespace blackwall::gpu {
namespace {

bool ReadBlob(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    in.seekg(0, std::ios::beg);
    if (size < 0) return false;
    out.resize(static_cast<size_t>(size));
    if (size > 0) {
        in.read(reinterpret_cast<char*>(out.data()), size);
    }
    return in.good() || in.eof();
}

// Issue #932: the compile gate the offline warm-up and the in-run preload
// share with the frame path. The three class B switches are read the way the
// shim reads them, and the gate's free-memory query is the host's free
// physical memory, so the gate refuses a compile at or above the large-compile
// class while free memory is below the reserve. With all three unset or zero
// both limits stay zero, the gate answers as if it were absent, and the
// warm-up and the preload are the calls they were.
PipelineFrameGate MakePreloadCompileGate() {
    PipelineFrameGateLimits limits;
    const std::string budget_name(kPipelineFrameBudgetEnvVar);
    const std::string reserve_name(kPipelineMemoryReserveEnvVar);
    const std::string large_name(kPipelineLargeCompileEnvVar);
    limits.frame_budget_ms = PipelineFrameBudgetMsFromValue(std::getenv(budget_name.c_str()));
    limits.memory_reserve_bytes =
        static_cast<uint64_t>(PipelineMemoryReserveMbFromValue(std::getenv(reserve_name.c_str()))) *
        kPreloadBytesPerMiB;
    limits.large_compile_bytes =
        PipelineLargeCompileBytesFromValue(std::getenv(large_name.c_str()));
    return PipelineFrameGate(limits, QueryHostPipelineFreeMemoryBytes);
}

}  // namespace

namespace {

std::shared_ptr<PipelinePreloadRun> StartPreloadRunWithIdentity(
    const std::string& book_directory,
    const PipelineWorkerPool& known_bad,
    const std::function<Status(const PipelineBookEntry&)>& compile,
    const std::function<Status(const PipelineBookEntry&)>& build_host_pso,
    PipelinePreloadIdentity identity,
    const PreloadMemoryFacts& memory_facts,
    uint32_t workers) {
    // Issue #576: the in-run preload reads the same ceiling switches the
    // offline warm-up does, so a boot and an offline warm-up stop at the same
    // place on the same machine.
    const std::string tenths_name(kPreloadCardTenthsEnvVar);
    const std::string floor_name(kPreloadRamFloorEnvVar);
    PreloadCeilingLimits limits;
    limits.card_tenths = PreloadCardTenthsFromValue(std::getenv(tenths_name.c_str()));
    limits.ram_floor_bytes = PreloadRamFloorBytesFromValue(std::getenv(floor_name.c_str()));
    // Issue #1204: the low-RAM host class caps the state the book may hold.
    const HostMemoryClassLimits host_memory = ResolveHostMemoryClassForProcess();
    limits.held_state_ceiling_bytes = host_memory.held_pipeline_state_ceiling_bytes;
    WarmStartPreloadCeiling ceiling(limits, memory_facts);
    // Issue #932: the in-run preload's plan admits each state through the
    // compile gate's free-memory admission as well, with the same three class B
    // switches the frame path reads. With them off the gate is inert and the
    // plan is the one it was.
    PipelineFrameGate frame_gate = MakePreloadCompileGate();
    const std::filesystem::path directory(book_directory);
    const std::vector<PipelineBookEntry> book =
        ReadPipelineBook((directory / std::string(kPipelineBookFileName)).string());
    // Issue #1229: the refusal journal beside the book is read under this
    // build's translator identity. A record of another identity is stale and
    // ignored, so the state is retried; a matching state is skipped by the
    // plan and counted as refused-previously. The run keeps the journal alive
    // while its workers record any new refusal.
    auto refusals = std::make_shared<PipelineRefusalJournal>(
        WarmCacheRefusalJournalPath(book_directory),
        blackwall::rdna2::CurrentTranslatorIdentity().digest);
    refusals->Load();
    return PipelinePreloadRun::Start(book, known_bad, compile, &ceiling, {}, workers,
                                     &frame_gate, identity, build_host_pso, refusals);
}

}  // namespace

PipelinePreloadIdentity EvaluatePipelineBookIdentity(
    const std::string& book_directory, const PipelineBookHostIdentity& host_identity) {
    const std::filesystem::path directory(book_directory);
    PipelineBookHeader header;
    if (!ReadPipelineBookHeader((directory / std::string(kPipelineBookFileName)).string(),
                                &header)) {
        return PipelinePreloadIdentity::kUnchecked;
    }
    return header.identity == host_identity ? PipelinePreloadIdentity::kMatched
                                            : PipelinePreloadIdentity::kMismatch;
}

std::shared_ptr<PipelinePreloadRun> StartPipelineBookPreload(
    const std::string& book_directory,
    const PipelineWorkerPool& known_bad,
    const PipelinePreloadSink& sink,
    const PreloadMemoryFacts& memory_facts,
    const PipelineBookHostIdentity& host_identity,
    uint32_t workers) {
    // Issue #1107: the book header decides admission. A book with no header is
    // an older book and is lifted as before; a header that matches this host
    // admits its entries and lets the sink build compute host PSOs; a header
    // that names another adapter, driver or lifting ABI refuses every entry.
    const PipelinePreloadIdentity identity =
        EvaluatePipelineBookIdentity(book_directory, host_identity);
    return StartPreloadRunWithIdentity(book_directory, known_bad, sink.compile,
                                       sink.build_host_pso, identity, memory_facts, workers);
}

std::shared_ptr<PipelinePreloadRun> StartPipelineBookPreload(
    const std::string& book_directory,
    const PipelineWorkerPool& known_bad,
    const std::function<Status(const PipelineBookEntry&)>& compile,
    const PreloadMemoryFacts& memory_facts,
    uint32_t workers) {
    // The identity-unaware overload keeps the pre-issue #1107 behaviour: every
    // entry is admitted for lifting and no host PSO is built.
    return StartPreloadRunWithIdentity(book_directory, known_bad, compile, {},
                                       PipelinePreloadIdentity::kUnchecked, memory_facts,
                                       workers);
}

WarmupSummary WarmPipelineBook(const WarmupOptions& options) {
    WarmupSummary summary;
    const std::filesystem::path directory(options.book_directory);
    // Issue #530: the offline warm-up translates for the device class of the
    // adapter it prepares for. With no device in this process the vendor and
    // the conservative RDNA 2 class come from DXGI's high-performance adapter
    // and the maximum wave lanes stay unknown, so the lifted modules carry the
    // same class tag the run folds into its lift key. A process that already
    // resolved its facts at device creation keeps them.
    blackwall::gpu::ResolveHostDeviceFactsForWarmup();
    // Issue #525: the startup warm-up burst gets a RAM-bounded worker plan,
    // capped by the in-flight compile job cap. A machine whose numbers cannot be
    // read falls to the smallest safe band, as the pool's own sizing does.
    const std::string job_cap_name(kCompileJobCapEnvVar);
    const uint32_t job_cap = CompileJobCapFromValue(std::getenv(job_cap_name.c_str()));
    const PipelinePoolMachine machine = QueryPipelinePoolMachine();
    const WarmupWorkerPlan plan = PlanWarmupWorkers(options.workers, machine.logical_processors,
                                                    machine.physical_ram_bytes, job_cap);
    std::fprintf(stderr,
                 "[Blackwall][warmup] compile-job plan: workers=%u requested=%u machine=%u "
                 "ram_cap=%u job_cap=%u\n",
                 plan.workers, plan.requested, plan.machine_workers, plan.ram_cap_workers,
                 plan.job_cap);
    // Issue #525: the warm-start preload ceiling. Six tenths of the card memory
    // budget, with the RAM and commit headroom floors kept; the rest of the
    // book loads on demand.
    const std::string tenths_name(kPreloadCardTenthsEnvVar);
    const std::string floor_name(kPreloadRamFloorEnvVar);
    PreloadCeilingLimits limits;
    limits.card_tenths = PreloadCardTenthsFromValue(std::getenv(tenths_name.c_str()));
    limits.ram_floor_bytes = PreloadRamFloorBytesFromValue(std::getenv(floor_name.c_str()));
    // Issue #1204: the low-RAM host class caps the state the book may hold.
    const HostMemoryClassLimits host_memory = ResolveHostMemoryClassForProcess();
    limits.held_state_ceiling_bytes = host_memory.held_pipeline_state_ceiling_bytes;
    WarmStartPreloadCeiling ceiling(limits, options.preload_memory);
    std::fprintf(stderr, "[Blackwall][warmup] warm-start preload ceiling: %s\n",
                 ceiling.Describe().c_str());
    std::fflush(stderr);
    // Issue #932: the offline warm-up submits through the compile gate's
    // free-memory admission with the same three class B switches as the frame
    // path. All unset or zero leaves the gate inert and the warm-up unchanged.
    PipelineFrameGate frame_gate = MakePreloadCompileGate();
    if (frame_gate.memory_gate_armed()) {
        std::fprintf(stderr,
                     "[Blackwall][warmup] compile gate: memory-reserve=%llu MiB "
                     "large-compile=%llu KiB\n",
                     static_cast<unsigned long long>(frame_gate.memory_reserve_bytes() /
                                                     kPreloadBytesPerMiB),
                     static_cast<unsigned long long>(frame_gate.large_compile_bytes() / 1024ull));
        std::fflush(stderr);
    }
    // Issue #532: one summary line per warm start, taken before anything is
    // translated, so a stale entry is reported instead of trusted. Verify reads
    // and hashes the cache and deletes nothing.
    summary.manifest = VerifyWarmManifest(options.book_directory);
    std::fprintf(stderr, "[Blackwall][warmup] %s\n",
                 DescribeWarmStartManifestLine(summary.manifest).c_str());
    std::fflush(stderr);
    // Issue #753: the faulted list sits beside the warm manifest in the book
    // directory this warm-up was given, so the pool loads it at construction.
    PipelineWorkerPool pool(plan.workers, options.wait_ms, kDefaultSlowPipelineMicros,
                            kDefaultBadPipelineStrikes, options.book_directory);
    // The journal a previous run wrote is loaded first, so a state it already
    // found bad is skipped before this process pays to find out again.
    pool.LoadJournal(
        (directory / std::string(kPipelineJournalFileName)).string());
    const std::vector<PipelineBookEntry> book =
        ReadPipelineBook((directory / std::string(kPipelineBookFileName)).string());
    // Issue #1229: the refusal journal beside the book remembers states this
    // translator identity failed to lift or translate. The explicit reset
    // option clears the records so every state is retried; otherwise the
    // matching records skip those states before the compile is called.
    auto refusals = std::make_shared<PipelineRefusalJournal>(
        WarmCacheRefusalJournalPath(options.book_directory),
        blackwall::rdna2::CurrentTranslatorIdentity().digest);
    if (options.reset_refusal_journal) {
        refusals->Reset();
    } else {
        refusals->Load();
    }
    const uint32_t shard_count = options.shard_count == 0 ? 1u : options.shard_count;
    const std::vector<PipelineBookEntry> shard =
        WarmupShard(book, options.shard_index, shard_count);

    std::atomic<uint64_t> skipped_no_blob{0};
    std::atomic<uint64_t> shaders{0};
    std::atomic<uint64_t> bytes{0};
    // Issue #564: the shaders whose translation named an unlowered RDNA2 form,
    // counted here so the warm-up reports them beside the other totals.
    std::atomic<uint64_t> unsupported{0};
    const std::function<Status(const PipelineBookEntry&)> compile =
        [&directory, &skipped_no_blob, &shaders, &bytes, &unsupported](
            const PipelineBookEntry& entry) -> Status {
        if (entry.vs_blob.empty() && entry.ps_blob.empty() && entry.cs_blob.empty()) {
            // A lift record names a module the book does not carry the bytes of;
            // there is nothing to translate for it here.
            skipped_no_blob.fetch_add(1, std::memory_order_relaxed);
            return Status::Ok();
        }
        // Issue #746: a compute entry records its one translated shader blob in
        // the compute slot (cs_blob); a graphics entry records a vertex and a
        // pixel blob. Every recorded slot the entry carries is translated.
        const std::string* blobs[3] = {&entry.vs_blob, &entry.ps_blob, &entry.cs_blob};
        for (const std::string* blob : blobs) {
            if (blob->empty()) continue;
            std::vector<uint8_t> console;
            if (!ReadBlob(directory / *blob, console)) {
                return Status::Error(StatusCode::IoError, "recorded shader blob is missing");
            }
            ShaderTranslationResult translated{};
            const Status status = TranslateXboxShaderToPc(console, translated);
            if (!status.ok()) return status;
            shaders.fetch_add(1, std::memory_order_relaxed);
            bytes.fetch_add(translated.pc_bytecode.size(), std::memory_order_relaxed);
            if (!translated.unsupported_opcodes.empty()) {
                unsupported.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return Status::Ok();
    };

    summary.report = WarmPipelineShard(shard, pool, options.dry_run ? nullptr : compile, &ceiling,
                                       &frame_gate, refusals.get());
    summary.refused_previously = summary.report.refused_previously;
    summary.refusal_records = static_cast<uint64_t>(refusals->Records().size());
    // The final ceiling line: what the ceiling actually admitted, deferred and
    // stopped on, so a caller that embeds the warm-up sees the outcome and not
    // only the plan printed before any admission.
    std::fprintf(stderr, "[Blackwall][warmup] warm-start preload ceiling: %s\n",
                 ceiling.Describe().c_str());
    std::fflush(stderr);
    summary.skipped_no_blob = skipped_no_blob.load(std::memory_order_relaxed);
    summary.shaders_translated = shaders.load(std::memory_order_relaxed);
    summary.translated_bytes = bytes.load(std::memory_order_relaxed);
    summary.shaders_with_unsupported_opcodes = unsupported.load(std::memory_order_relaxed);
    if (summary.shaders_with_unsupported_opcodes != 0u) {
        std::fprintf(stderr,
                     "[Blackwall][warmup] unsupported opcodes: %llu of %llu shaders used an "
                     "unlowered RDNA2 form\n",
                     static_cast<unsigned long long>(summary.shaders_with_unsupported_opcodes),
                     static_cast<unsigned long long>(summary.shaders_translated));
        std::fflush(stderr);
    }
    // F29: the shader work a driver update invalidates is not the only cache the
    // warm-up can keep clean. The per-PSO driver blobs beside the book belong to
    // one adapter and one driver build; the ones another build wrote are deleted
    // here, before a title's first frame has to discover them one at a time.
    if (!options.pso_blob_directory.empty()) {
        PsoBlobCache blobs(options.pso_blob_directory);
        blobs.SetScope(options.pso_blob_scope);
        summary.pso_blobs_pruned = blobs.PruneToScope();
    }
    // What this warm-up learned about states that cannot build is written back,
    // so the next warm-up and the next title run start from it.
    pool.SaveJournal((directory / std::string(kPipelineJournalFileName)).string());
    // Issue #532: a whole-book warm-up refreshes the manifest over what the
    // cache holds now, so the next warm start verifies a current index. A sharded
    // run leaves it to the caller because several processes share the directory.
    if (!options.dry_run && options.shard_count <= 1) {
        summary.manifest_written = BuildWarmManifest(options.book_directory).ok;
    }
    // Issue #584: report the warm-cache coverage the verified manifest covers.
    // A missing or corrupt blob is counted and named but never aborts.
    summary.coverage = ComputeWarmCacheCoverage(options.book_directory);
    return summary;
}

}  // namespace blackwall::gpu
