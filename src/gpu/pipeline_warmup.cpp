// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/pipeline_warmup.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <vector>

#include "blackwall/gpu/shader_ir.h"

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

}  // namespace

WarmupSummary WarmPipelineBook(const WarmupOptions& options) {
    WarmupSummary summary;
    const std::filesystem::path directory(options.book_directory);
    PipelineWorkerPool pool(options.workers, options.wait_ms);
    // The journal a previous run wrote is loaded first, so a state it already
    // found bad is skipped before this process pays to find out again.
    pool.LoadJournal(
        (directory / std::string(kPipelineJournalFileName)).string());
    const std::vector<PipelineBookEntry> book =
        ReadPipelineBook((directory / std::string(kPipelineBookFileName)).string());
    const uint32_t shard_count = options.shard_count == 0 ? 1u : options.shard_count;
    const std::vector<PipelineBookEntry> shard =
        WarmupShard(book, options.shard_index, shard_count);

    std::atomic<uint64_t> skipped_no_blob{0};
    std::atomic<uint64_t> shaders{0};
    std::atomic<uint64_t> bytes{0};
    const std::function<Status(const PipelineBookEntry&)> compile =
        [&directory, &skipped_no_blob, &shaders, &bytes](
            const PipelineBookEntry& entry) -> Status {
        if (entry.vs_blob.empty() && entry.ps_blob.empty()) {
            // A lift record names a module the book does not carry the bytes of;
            // there is nothing to translate for it here.
            skipped_no_blob.fetch_add(1, std::memory_order_relaxed);
            return Status::Ok();
        }
        const std::string* blobs[2] = {&entry.vs_blob, &entry.ps_blob};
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
        }
        return Status::Ok();
    };

    summary.report = WarmPipelineShard(shard, pool, options.dry_run ? nullptr : compile);
    summary.skipped_no_blob = skipped_no_blob.load(std::memory_order_relaxed);
    summary.shaders_translated = shaders.load(std::memory_order_relaxed);
    summary.translated_bytes = bytes.load(std::memory_order_relaxed);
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
    return summary;
}

}  // namespace blackwall::gpu
