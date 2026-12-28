// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #532 - the warm pipeline manifest with verify mode, the offline shader
// preparation path and the cache classification of the runner switches.
//
// What is checked here:
//  * the manifest is built only from files Blackwall itself wrote: the book's
//    shader blobs, the per-state driver blobs and the lifted cache entries;
//    a foreign file in the directory is never listed and an unowned blob name
//    in a book record skips that record;
//  * verify reports a corrupted artifact as mismatched and a removed artifact
//    as skipped, leaves every file (owned and foreign) untouched, and refuses
//    an entry naming a file Blackwall does not own even when its digest would
//    match;
//  * a manifest whose body digest does not hold is damaged and no entry in it
//    is trusted;
//  * one warm-start summary line carries the expected, loaded, mismatched and
//    skipped counters, and a warm-up refreshes the manifest it just verified;
//  * the cache classification of every runner switch matches the runner switch
//    table in docs/ENV_SWITCHES.md, with no missing, extra or duplicate name;
//  * issue #852: a hot set line whose manifest column names a recorded pipeline
//    key is covered from that key, raises the key-mismatch count, and an old
//    single-hash line of the same key answers as it did;
//  * issue #577: the asynchronous blob writer (queue order, pending-bytes cap,
//    bounded flush and its counters), the bounded read-ahead prefetch (byte
//    budget, hits, misses, prefetched bytes and refusal of a corrupt entry)
//    and the warm manifest read-ahead plan;
//  * issue #1234: every runtime-only switch in the classification list is
//    pinned to the unset warm cache identity digest, a cache-affecting
//    look-alike key moves it, and a switch name missing from the settings
//    catalogue fails naming the offending key.

// std::getenv reads the switch values this test restores; MSVC marks it
// deprecated without this, and the warnings-as-errors policy turns that into
// an error.
#define _CRT_SECURE_NO_WARNINGS

#include "sx_check.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#define BLACKWALL_TEST_GETPID _getpid
#else
#include <unistd.h>
#define BLACKWALL_TEST_GETPID getpid
#endif

#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/pipeline_warmup.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/warm_manifest.h"
#include "blackwall/runtime/settings_catalog.h"

using namespace blackwall;
using namespace blackwall::gpu;

namespace {

class TempDirectory {
public:
    explicit TempDirectory(const char* name) {
        static int counter = 0;
        std::filesystem::path base(BLACKWALL_BINARY_DIR);
        dir_ = base / (std::string(name) + "-" + std::to_string(BLACKWALL_TEST_GETPID()) + "-" +
                       std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        std::filesystem::create_directories(dir_, ec);
    }
    ~TempDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
    std::string path() const { return dir_.string(); }
    std::string child(const std::string& name) const { return (dir_ / name).string(); }

private:
    std::filesystem::path dir_;
};

bool WriteBytes(const std::string& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

std::string ReadText(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::string();
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void WritePipeline(const std::string& directory, uint64_t key, const std::string& kind,
                   const std::string& vs_blob, const std::string& ps_blob) {
    PipelineBookEntry entry;
    entry.key = key;
    entry.kind = kind;
    entry.vs_digest = key ^ 0xA1ull;
    entry.ps_digest = key ^ 0xB2ull;
    entry.root_signature_digest = key ^ 0xC3ull;
    entry.shader_bytes = 64u;
    entry.rtv_format = 28u;
    entry.sample_count = 1u;
    entry.vs_blob = vs_blob;
    entry.ps_blob = ps_blob;
    SX_REQUIRE(AppendPipelineBook(
        (std::filesystem::path(directory) / std::string(kPipelineBookFileName)).string(), entry));
}

void WriteManifestWithBody(const std::string& directory, const std::string& body) {
    std::string text;
    text += kWarmManifestHeader;
    text.push_back('\n');
    text += body;
    const uint64_t digest = WarmManifestBodyDigest(body);
    char trailer[32] = {};
    std::snprintf(trailer, sizeof(trailer), "# end %016llx",
                  static_cast<unsigned long long>(digest));
    text += trailer;
    text.push_back('\n');
    SX_REQUIRE(WriteBytes((std::filesystem::path(directory) / std::string(kWarmManifestFileName))
                              .string(),
                          text));
}

// A directory holding one pipeline with both shader blobs, one driver blob, one
// lift entry, a pipeline with no recorded blob and a foreign file.
std::string MakePopulatedCache(const TempDirectory& dir) {
    const std::string root = dir.path();
    const std::string vs_blob = PipelineBookShaderBlobName(0x1111ull);
    const std::string ps_blob = PipelineBookShaderBlobName(0x2222ull);
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / vs_blob).string(), "vs-bytes"));
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / ps_blob).string(), "ps-bytes-12"));
    WritePipeline(root, 0x1111ull, "graphics", vs_blob, ps_blob);
    WritePipeline(root, 0x3333ull, "shader", "", "");
    WritePipeline(root, 0x4444ull, "graphics", "foreign.txt", "");
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / "notes.txt").string(), "keep me"));
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / PsoBlobFileName(0x5555ull)).string(),
                          "driver-blob"));
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / "0123456789abcdef.dxilcache").string(),
                          "lifted-entry"));
    return root;
}

void TheManifestListsOnlyBlackwallArtifacts() {
    TempDirectory temp("bw-warm-manifest-populated");
    const std::string root = MakePopulatedCache(temp);
    const WarmManifestBuildResult built = BuildWarmManifest(root);
    SX_REQUIRE(built.ok);
    SX_REQUIRE(built.pipelines == 2u);  // the blob-backed one and the blob-less one
    SX_REQUIRE(built.artifacts == 4u);  // two shader blobs, one driver blob, one lift entry
    SX_REQUIRE(built.skipped_entries == 1u);  // the record naming foreign.txt
    SX_REQUIRE(built.ignored_foreign == 1u);  // notes.txt

    const std::string manifest = ReadText(
        (std::filesystem::path(root) / std::string(kWarmManifestFileName)).string());
    SX_REQUIRE(manifest.rfind(std::string(kWarmManifestHeader), 0) == 0);
    SX_REQUIRE(manifest.find("shader-") != std::string::npos);
    SX_REQUIRE(manifest.find("psoblob-") != std::string::npos);
    SX_REQUIRE(manifest.find(".dxilcache") != std::string::npos);
    SX_REQUIRE(manifest.find("notes.txt") == std::string::npos);
    SX_REQUIRE(manifest.find("foreign.txt") == std::string::npos);

    const WarmManifestVerify verify = VerifyWarmManifest(root);
    SX_REQUIRE(verify.present);
    SX_REQUIRE(!verify.damaged);
    SX_REQUIRE(verify.expected == 6u);
    SX_REQUIRE(verify.loaded == 6u);
    SX_REQUIRE(verify.mismatched == 0u);
    SX_REQUIRE(verify.skipped == 0u);
}

// Issue #746: a compute book entry's one shader blob in the compute slot is a
// manifest artifact and its pipeline record verifies; a compute record naming
// an unowned blob is skipped like any other.
void TheManifestCoversComputeBookEntries() {
    TempDirectory temp("bw-warm-manifest-compute");
    const std::string root = temp.path();
    const std::vector<uint8_t> shader = {'c', 'o', 'm', 'p', 'u', 't', 'e'};
    SX_REQUIRE(RecordComputePipelineBookEntry(
        root, 0x8100ull, shader, blackwall::HashShaderBytes(shader.data(), shader.size()), 256u, 0x77ull));
    SX_REQUIRE(BuildWarmManifest(root).ok);
    const std::string manifest = ReadText(
        (std::filesystem::path(root) / std::string(kWarmManifestFileName)).string());
    SX_REQUIRE(manifest.find(" compute ") != std::string::npos);
    SX_REQUIRE(manifest.find("shader-") != std::string::npos);
    const WarmManifestVerify verify = VerifyWarmManifest(root);
    SX_REQUIRE(verify.present);
    SX_REQUIRE(!verify.damaged);
    SX_REQUIRE(verify.expected == 2u);  // the shader blob and the pipeline record
    SX_REQUIRE(verify.loaded == 2u);
    SX_REQUIRE(verify.mismatched == 0u);
    SX_REQUIRE(verify.skipped == 0u);

    // A compute record naming a blob Blackwall does not own is skipped.
    PipelineBookEntry foreign;
    foreign.key = 0x8200ull;
    foreign.kind = "compute";
    foreign.cs_blob = "foreign.txt";
    SX_REQUIRE(AppendPipelineBook(
        (std::filesystem::path(root) / std::string(kPipelineBookFileName)).string(), foreign));
    const WarmManifestBuildResult rebuilt = BuildWarmManifest(root);
    SX_REQUIRE(rebuilt.ok);
    SX_REQUIRE(rebuilt.pipelines == 1u);
    SX_REQUIRE(rebuilt.skipped_entries == 1u);
}

void VerifyReportsMismatchAndMissingWithoutDeleting() {
    TempDirectory temp("bw-warm-manifest-verify");
    const std::string root = MakePopulatedCache(temp);
    SX_REQUIRE(BuildWarmManifest(root).ok);
    const std::filesystem::path vs_path = std::filesystem::path(root) /
                                          PipelineBookShaderBlobName(0x1111ull);
    const std::filesystem::path lift_path =
        std::filesystem::path(root) / "0123456789abcdef.dxilcache";
    const std::filesystem::path foreign_path = std::filesystem::path(root) / "notes.txt";
    // Corrupt one owned artifact and remove another.
    SX_REQUIRE(WriteBytes(vs_path.string(), "changed bytes"));
    SX_REQUIRE(std::filesystem::remove(lift_path));

    const WarmManifestVerify verify = VerifyWarmManifest(root);
    SX_REQUIRE(verify.present);
    SX_REQUIRE(!verify.damaged);
    SX_REQUIRE(verify.expected == 6u);
    SX_REQUIRE(verify.mismatched == 1u);
    SX_REQUIRE(verify.skipped == 1u);
    SX_REQUIRE(verify.loaded == 4u);

    // Verify deletes nothing: the changed file, the foreign file and the
    // manifest are still there, and the foreign file still has its bytes.
    SX_REQUIRE(std::filesystem::exists(vs_path));
    SX_REQUIRE(!std::filesystem::exists(lift_path));
    SX_REQUIRE(std::filesystem::exists(foreign_path));
    SX_REQUIRE(ReadText(foreign_path.string()) == "keep me");
    SX_REQUIRE(std::filesystem::exists(
        std::filesystem::path(root) / std::string(kWarmManifestFileName)));
}

void TheOwnershipGuardRefusesAForeignEntry() {
    TempDirectory temp("bw-warm-manifest-ownership");
    const std::string root = MakePopulatedCache(temp);
    SX_REQUIRE(BuildWarmManifest(root).ok);
    const std::string foreign = "unowned-secret-bytes";
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / "notes.txt").string(), foreign));

    // A manifest entry naming a file Blackwall does not own, with a digest that
    // matches its bytes: verify must refuse it by its name alone and touch
    // nothing.
    char digest_hex[32] = {};
    std::snprintf(digest_hex, sizeof(digest_hex), "%016llx",
                  static_cast<unsigned long long>(
                      WarmManifestDigest64(foreign.data(), foreign.size())));
    const std::string body = "b shader 00000000000000aa " + std::string(digest_hex) + " " +
                             std::to_string(foreign.size()) + " notes.txt\n";
    WriteManifestWithBody(root, body);

    const WarmManifestVerify verify = VerifyWarmManifest(root);
    SX_REQUIRE(verify.present);
    SX_REQUIRE(!verify.damaged);
    SX_REQUIRE(verify.expected == 1u);
    SX_REQUIRE(verify.mismatched == 1u);
    SX_REQUIRE(verify.loaded == 0u);
    SX_REQUIRE(std::filesystem::exists((std::filesystem::path(root) / "notes.txt")));
    SX_REQUIRE(ReadText((std::filesystem::path(root) / "notes.txt").string()) == foreign);
}

void ADamagedManifestTrustsNothing() {
    TempDirectory temp("bw-warm-manifest-damaged");
    const std::string root = MakePopulatedCache(temp);
    SX_REQUIRE(BuildWarmManifest(root).ok);
    const std::filesystem::path manifest_path =
        std::filesystem::path(root) / std::string(kWarmManifestFileName);
    std::string text = ReadText(manifest_path.string());
    const size_t line_end = text.find('\n');
    SX_REQUIRE(line_end != std::string::npos);
    // Flip one hex digit of the first body line without updating the trailer.
    const size_t body_start = line_end + 1;
    SX_REQUIRE(body_start + 16 < text.size());
    text[body_start + 2] = text[body_start + 2] == '0' ? '1' : '0';
    SX_REQUIRE(WriteBytes(manifest_path.string(), text));

    const WarmManifestVerify verify = VerifyWarmManifest(root);
    SX_REQUIRE(verify.present);
    SX_REQUIRE(verify.damaged);
    SX_REQUIRE(verify.expected == 0u);
    SX_REQUIRE(verify.loaded == 0u);
    SX_REQUIRE(verify.mismatched == 0u);
    SX_REQUIRE(verify.skipped == 0u);
    // Damage is reported, nothing is deleted.
    SX_REQUIRE(std::filesystem::exists(manifest_path));
    SX_REQUIRE(std::filesystem::exists(
        std::filesystem::path(root) / PipelineBookShaderBlobName(0x1111ull)));
}

// Issue #852: the manifest pipeline key is what the manifest's p record is
// keyed by, so a hot set line carrying it is covered even when its draw-time
// digest is not in the manifest, while a single-hash line answers as before.
void TheManifestKeyInTheHotSetResolvesTheRecordedPipeline() {
    TempDirectory temp("bw-warm-manifest-hotset-key");
    const std::string root = temp.path();
    const std::string vs_blob = PipelineBookShaderBlobName(0x1111ull);
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / vs_blob).string(), "vs-bytes"));
    WritePipeline(root, 0x7777ull, "graphics", vs_blob, "");
    SX_REQUIRE(BuildWarmManifest(root).ok);
    const WarmCacheCoverageReport coverage = ComputeWarmCacheCoverage(root);
    SX_REQUIRE(coverage.recorded_states == 1u);
    SX_REQUIRE(coverage.hit_count == 1u);

    const std::string path =
        (std::filesystem::path(root) / std::string(kDrawnPipelinesFileName)).string();
    SX_REQUIRE(WriteBytes(path, "00000000deadbeef manifest 0000000000007777\n"));
    std::vector<HotsetEntry> hotset;
    uint64_t unparsed = 99;
    SX_REQUIRE(LoadDrawnHotsetFile(path, &hotset, &unparsed));
    SX_REQUIRE(unparsed == 0u);
    SX_REQUIRE(hotset.size() == 1u);
    SX_REQUIRE(hotset[0].hash == 0xdeadbeefull);
    SX_REQUIRE(hotset[0].manifest_key == 0x7777ull);
    const HotsetCoverageReport covered = ComputeHotsetCoverage(coverage, hotset);
    SX_REQUIRE(covered.drawn_states == 1u);
    SX_REQUIRE(covered.covered_drawn_states == 1u);
    SX_REQUIRE(covered.uncovered_drawn_states == 0u);
    SX_REQUIRE(covered.absent_drawn_states == 0u);
    SX_REQUIRE(covered.key_mismatch_drawn_states == 1u);
    SX_REQUIRE(covered.coverage_pct == 100.0);

    // The old single-hash line: the recorded pipeline key as the hash alone is
    // still covered and raises no mismatch.
    SX_REQUIRE(WriteBytes(path, "0000000000007777\n"));
    SX_REQUIRE(LoadDrawnHotsetFile(path, &hotset, &unparsed));
    SX_REQUIRE(unparsed == 0u);
    SX_REQUIRE(hotset.size() == 1u);
    SX_REQUIRE(hotset[0].manifest_key == 0u);
    const HotsetCoverageReport single = ComputeHotsetCoverage(coverage, hotset);
    SX_REQUIRE(single.drawn_states == 1u);
    SX_REQUIRE(single.covered_drawn_states == 1u);
    SX_REQUIRE(single.key_mismatch_drawn_states == 0u);
    SX_REQUIRE(single.coverage_pct == 100.0);
}

void TheWarmStartSummaryLineCarriesTheFourCounters() {
    WarmManifestVerify sample;
    sample.present = true;
    sample.expected = 9u;
    sample.loaded = 5u;
    sample.mismatched = 2u;
    sample.skipped = 2u;
    const std::string line = DescribeWarmStartManifestLine(sample);
    SX_REQUIRE(line.find("expected=9") != std::string::npos);
    SX_REQUIRE(line.find("loaded=5") != std::string::npos);
    SX_REQUIRE(line.find("mismatched=2") != std::string::npos);
    SX_REQUIRE(line.find("skipped=2") != std::string::npos);

    // A whole-book warm-up logs the summary, then writes the manifest over the
    // cache it holds now; the next warm start verifies it.
    TempDirectory temp("bw-warm-manifest-warmstart");
    const std::string root = temp.path();
    WritePipeline(root, 0x7100ull, "shader", "", "");
    WritePipeline(root, 0x7101ull, "shader", "", "");
    WarmupOptions options;
    options.book_directory = root;
    options.workers = 1;
    const WarmupSummary first = WarmPipelineBook(options);
    SX_REQUIRE(!first.manifest.present);
    SX_REQUIRE(first.manifest.expected == 0u);
    SX_REQUIRE(first.manifest_written);
    const WarmupSummary second = WarmPipelineBook(options);
    SX_REQUIRE(second.manifest.present);
    SX_REQUIRE(!second.manifest.damaged);
    SX_REQUIRE(second.manifest.expected == 2u);
    SX_REQUIRE(second.manifest.loaded == 2u);
    SX_REQUIRE(second.manifest.mismatched == 0u);
    SX_REQUIRE(second.manifest.skipped == 0u);
}

// ---------------------------------------------------------------------------
// Issue #577 - the asynchronous blob writer and the read-ahead prefetch
// ---------------------------------------------------------------------------

std::vector<uint8_t> PsoBlobBytes(size_t size, uint8_t seed) {
    std::vector<uint8_t> blob(size);
    for (size_t i = 0; i < size; ++i) {
        blob[i] = static_cast<uint8_t>(seed + i * 13u);
    }
    return blob;
}

std::string BlobPath(const std::string& directory, uint64_t digest, const PsoBlobScope& scope) {
    return (std::filesystem::path(directory) /
            PsoBlobFileName(PsoBlobKey(digest, scope)))
        .string();
}

std::string PsoBlobManifestLine(uint64_t identity, uint64_t digest, uint64_t size) {
    char line[160] = {};
    std::snprintf(line, sizeof(line),
                  "b psoblob %016llx %016llx %llu psoblob-%016llx.bin\n",
                  static_cast<unsigned long long>(identity),
                  static_cast<unsigned long long>(digest),
                  static_cast<unsigned long long>(size),
                  static_cast<unsigned long long>(identity));
    return line;
}

void TheBlobSwitchesRequireTheExactOneSpelling() {
    SX_REQUIRE(PsoBlobSwitchFromValue("1"));
    SX_REQUIRE(!PsoBlobSwitchFromValue(nullptr));
    SX_REQUIRE(!PsoBlobSwitchFromValue(""));
    SX_REQUIRE(!PsoBlobSwitchFromValue("0"));
    SX_REQUIRE(!PsoBlobSwitchFromValue("true"));
    SX_REQUIRE(!PsoBlobSwitchFromValue("on"));
    SX_REQUIRE(!PsoBlobSwitchFromValue("10"));
    SX_REQUIRE(!PsoBlobSwitchFromValue(" 1"));
}

void TheBlobWriterQueuesOrdersAndFlushes() {
    TempDirectory temp("bw-pso-blob-writer");
    const std::string directory = temp.path();
    const PsoBlobScope scope{0x1122334455667788ull, 0xAABBCCDD00112233ull};
    const uint64_t digests[4] = {0x101ull, 0x202ull, 0x303ull, 0x404ull};
    std::vector<std::vector<uint8_t>> blobs;
    for (size_t i = 0; i < 4; ++i) {
        blobs.push_back(PsoBlobBytes(300 + i * 111, static_cast<uint8_t>(7 + i)));
    }
    // The same state queued twice: the queue is FIFO, so the later store is the
    // last write and its bytes are the file the reader finds.
    const std::vector<uint8_t> later = PsoBlobBytes(777, 99);
    {
        PsoBlobCache cache(directory);
        cache.SetScope(scope);
        SX_REQUIRE(!cache.async_writer_enabled());
        cache.EnableAsyncWriter(1ull << 20);
        SX_REQUIRE(cache.async_writer_enabled());
        for (size_t i = 0; i < 4; ++i) {
            SX_REQUIRE(cache.Store(digests[i], blobs[i].data(), blobs[i].size()));
        }
        SX_REQUIRE(cache.Store(digests[1], later.data(), later.size()));
        const PsoBlobFlushResult flush = cache.FlushPending(5000);
        SX_REQUIRE(flush.complete);
        SX_REQUIRE(flush.pending == 0u);
        SX_REQUIRE(flush.pending_bytes == 0u);
        SX_REQUIRE(flush.dropped == 0u);
        const PsoBlobCacheStats stats = cache.Stats();
        SX_REQUIRE(stats.stores == 5u);
        SX_REQUIRE(stats.store_failures == 0u);
        SX_REQUIRE(stats.pending == 0u);
        SX_REQUIRE(stats.pending_bytes == 0u);
        SX_REQUIRE(stats.dropped == 0u);
        uint64_t payload_total = later.size();
        for (const std::vector<uint8_t>& blob : blobs) payload_total += blob.size();
        SX_REQUIRE(stats.bytes_written > payload_total);
    }
    // A fresh inline cache reads every stored file back byte for byte.
    {
        PsoBlobCache reader(directory);
        reader.SetScope(scope);
        for (size_t i = 0; i < 4; ++i) {
            std::vector<uint8_t> loaded;
            SX_REQUIRE(reader.Load(digests[i], loaded));
            SX_REQUIRE(loaded == (i == 1 ? later : blobs[i]));
        }
    }
}

// Issue #1016: an asynchronous store keeps its bytes in memory until the writer
// flushes them, so a load that arrives before the file exists answers with the
// bytes the writer will write instead of missing on disk after the read-ahead
// copy of that key was erased.
void TheBlobStoreAnswersAnImmediateLoad() {
    TempDirectory temp("bw-pso-blob-pending");
    const std::string directory = temp.path();
    const PsoBlobScope scope{0x0A0B0C0D0E0F1011ull, 0x1110F0E0D0C0B0A0ull};
    const uint64_t first_digest = 0x2100ull;
    const uint64_t last_digest = 0x2100ull + 31u;
    {
        PsoBlobCache cache(directory);
        cache.SetScope(scope);
        cache.EnableAsyncWriter(1ull << 20);
        // A batch of stores queued at once: the writer is FIFO, so the last
        // key's file is not on disk when the load below asks for it.
        for (uint64_t i = 0; i < 32; ++i) {
            const std::vector<uint8_t> queued = PsoBlobBytes(1024, static_cast<uint8_t>(i));
            SX_REQUIRE(cache.Store(first_digest + i, queued.data(), queued.size()));
        }
        std::vector<uint8_t> loaded;
        SX_REQUIRE(cache.Load(last_digest, loaded));
        SX_REQUIRE(loaded == PsoBlobBytes(1024, 31));
        // A second store of the same digest replaces the pending bytes: an
        // immediate load answers with the newer blob, and the writer finishing
        // the earlier queued store does not retire the newer pending entry.
        const std::vector<uint8_t> newer = PsoBlobBytes(512, 99);
        SX_REQUIRE(cache.Store(last_digest, newer.data(), newer.size()));
        std::vector<uint8_t> updated;
        SX_REQUIRE(cache.Load(last_digest, updated));
        SX_REQUIRE(updated == newer);
        // The flush writes the same bytes, and a later load still agrees.
        SX_REQUIRE(cache.FlushPending(5000).complete);
        std::vector<uint8_t> reread;
        SX_REQUIRE(cache.Load(last_digest, reread));
        SX_REQUIRE(reread == newer);
        const PsoBlobCacheStats stats = cache.Stats();
        SX_REQUIRE(stats.loads == 3u);
        SX_REQUIRE(stats.misses == 0u);
        SX_REQUIRE(stats.store_failures == 0u);
        SX_REQUIRE(stats.pending == 0u);
    }
    // A fresh inline cache reads the flushed file back byte for byte.
    {
        PsoBlobCache reader(directory);
        reader.SetScope(scope);
        std::vector<uint8_t> loaded;
        SX_REQUIRE(reader.Load(last_digest, loaded));
        SX_REQUIRE(loaded == PsoBlobBytes(512, 99));
    }
}

void TheBlobWriterCapDropsWithoutStalling() {
    TempDirectory temp("bw-pso-blob-cap");
    const std::string directory = temp.path();
    const PsoBlobScope scope{0x0102030405060708ull, 0x1020304050607080ull};
    const std::vector<uint8_t> blob = PsoBlobBytes(256, 5);
    {
        PsoBlobCache cache(directory);
        cache.SetScope(scope);
        // A cap below the header plus any payload: every store is dropped and
        // counted, answers false and never waits on the writer.
        cache.EnableAsyncWriter(64);
        SX_REQUIRE(!cache.Store(0x51ull, blob.data(), blob.size()));
        PsoBlobCacheStats stats = cache.Stats();
        SX_REQUIRE(stats.dropped == 1u);
        SX_REQUIRE(stats.pending == 0u);
        SX_REQUIRE(stats.pending_bytes == 0u);
        SX_REQUIRE(stats.stores == 0u);
        SX_REQUIRE(!std::filesystem::exists(BlobPath(directory, 0x51ull, scope)));
        const PsoBlobFlushResult bound = cache.FlushPending(0);
        SX_REQUIRE(bound.complete);
        SX_REQUIRE(bound.pending == 0u);
        SX_REQUIRE(bound.pending_bytes == 0u);
        SX_REQUIRE(bound.dropped == 1u);
        // Zero restores the default 64 MiB cap: the same store is then taken.
        cache.EnableAsyncWriter(0);
        SX_REQUIRE(cache.Store(0x51ull, blob.data(), blob.size()));
        const PsoBlobFlushResult flushed = cache.FlushPending(5000);
        SX_REQUIRE(flushed.complete);
        SX_REQUIRE(flushed.pending == 0u);
        SX_REQUIRE(flushed.dropped == 1u);
        SX_REQUIRE(cache.Stats().stores == 1u);
        std::vector<uint8_t> loaded;
        SX_REQUIRE(cache.Load(0x51ull, loaded));
        SX_REQUIRE(loaded == blob);
    }
    // A cache with no writer never waits and reports nothing pending.
    {
        PsoBlobCache inline_cache(directory);
        inline_cache.SetScope(scope);
        const PsoBlobFlushResult none = inline_cache.FlushPending(0);
        SX_REQUIRE(none.complete);
        SX_REQUIRE(none.pending == 0u);
        SX_REQUIRE(none.pending_bytes == 0u);
        SX_REQUIRE(none.dropped == 0u);
    }
}

void TheBlobPrefetchReadsAheadAndCounts() {
    TempDirectory temp("bw-pso-blob-prefetch");
    const std::string directory = temp.path();
    const PsoBlobScope scope{0x1111222233334444ull, 0x5555666677778888ull};
    const uint64_t digests[3] = {0x61ull, 0x62ull, 0x63ull};
    const size_t sizes[3] = {500, 900, 1300};
    std::vector<std::vector<uint8_t>> blobs;
    {
        PsoBlobCache writer(directory);
        writer.SetScope(scope);
        for (size_t i = 0; i < 3; ++i) {
            blobs.push_back(PsoBlobBytes(sizes[i], static_cast<uint8_t>(20 + i)));
            SX_REQUIRE(writer.Store(digests[i], blobs[i].data(), blobs[i].size()));
        }
    }
    SX_REQUIRE(BuildWarmManifest(directory).ok);
    {
        PsoBlobCache cache(directory);
        cache.SetScope(scope);
        SX_REQUIRE(!cache.prefetch_enabled());
        cache.EnablePrefetch(1ull << 20);
        SX_REQUIRE(cache.prefetch_enabled());
        SX_REQUIRE(cache.PrefetchFromWarmManifest() == 3u);
        PsoBlobCacheStats stats = cache.Stats();
        SX_REQUIRE(stats.prefetched_bytes == uint64_t{500 + 900 + 1300});
        SX_REQUIRE(stats.prefetch_refused == 0u);
        SX_REQUIRE(stats.prefetch_hits == 0u);
        SX_REQUIRE(stats.prefetch_misses == 0u);
        // Remove every blob file: a buffered load answers without the disk.
        for (size_t i = 0; i < 3; ++i) {
            SX_REQUIRE(std::filesystem::remove(BlobPath(directory, digests[i], scope)));
        }
        for (size_t i = 0; i < 3; ++i) {
            std::vector<uint8_t> loaded;
            SX_REQUIRE(cache.Load(digests[i], loaded));
            SX_REQUIRE(loaded == blobs[i]);
        }
        stats = cache.Stats();
        SX_REQUIRE(stats.prefetch_hits == 3u);
        SX_REQUIRE(stats.prefetch_misses == 0u);
        SX_REQUIRE(stats.loads == 3u);
        SX_REQUIRE(stats.misses == 0u);
        SX_REQUIRE(stats.bytes_read > uint64_t{500 + 900 + 1300});
        // A state the buffer does not hold is a prefetch miss and falls to disk.
        std::vector<uint8_t> absent;
        SX_REQUIRE(!cache.Load(0x999ull, absent));
        stats = cache.Stats();
        SX_REQUIRE(stats.prefetch_misses == 1u);
        SX_REQUIRE(stats.misses == 1u);
        SX_REQUIRE(stats.prefetch_hits == 3u);
    }
}

void TheBlobPrefetchRespectsItsByteBudget() {
    TempDirectory temp("bw-pso-blob-prefetch-budget");
    const std::string directory = temp.path();
    const PsoBlobScope scope{0x0F0E0D0C0B0A0908ull, 0x0706050403020100ull};
    const uint64_t digests[2] = {0x71ull, 0x72ull};
    std::vector<std::vector<uint8_t>> blobs;
    {
        PsoBlobCache writer(directory);
        writer.SetScope(scope);
        for (size_t i = 0; i < 2; ++i) {
            blobs.push_back(PsoBlobBytes(600, static_cast<uint8_t>(30 + i)));
            SX_REQUIRE(writer.Store(digests[i], blobs[i].data(), blobs[i].size()));
        }
    }
    SX_REQUIRE(BuildWarmManifest(directory).ok);
    // A budget of exactly one recorded file takes one entry; the second is left
    // out and a load of it misses the buffer and reads its own file.
    const uint64_t one_file = static_cast<uint64_t>(
        std::filesystem::file_size(BlobPath(directory, digests[0], scope)));
    {
        PsoBlobCache cache(directory);
        cache.SetScope(scope);
        cache.EnablePrefetch(one_file);
        SX_REQUIRE(cache.PrefetchFromWarmManifest() == 1u);
        PsoBlobCacheStats stats = cache.Stats();
        SX_REQUIRE(stats.prefetched_bytes == 600u);
        SX_REQUIRE(stats.prefetch_refused == 0u);
        for (size_t i = 0; i < 2; ++i) {
            std::vector<uint8_t> loaded;
            SX_REQUIRE(cache.Load(digests[i], loaded));
            SX_REQUIRE(loaded == blobs[i]);
        }
        stats = cache.Stats();
        SX_REQUIRE(stats.prefetch_hits == 1u);
        SX_REQUIRE(stats.prefetch_misses == 1u);
        SX_REQUIRE(stats.loads == 2u);
        SX_REQUIRE(stats.rejected == 0u);
    }
}

void TheBlobPrefetchRefusesCorruptEntries() {
    TempDirectory temp("bw-pso-blob-prefetch-corrupt");
    const std::string directory = temp.path();
    const PsoBlobScope scope{0xABCDEF0123456789ull, 0x98876543210FEDCBull};
    const uint64_t good_digest = 0x81ull;
    const uint64_t bad_digest = 0x82ull;
    const std::vector<uint8_t> good = PsoBlobBytes(400, 41);
    const std::vector<uint8_t> bad = PsoBlobBytes(600, 42);
    {
        PsoBlobCache writer(directory);
        writer.SetScope(scope);
        SX_REQUIRE(writer.Store(good_digest, good.data(), good.size()));
        SX_REQUIRE(writer.Store(bad_digest, bad.data(), bad.size()));
    }
    SX_REQUIRE(BuildWarmManifest(directory).ok);
    // Flip one payload byte after the manifest recorded the file: the manifest's
    // digest no longer holds for that entry.
    const std::string bad_path = BlobPath(directory, bad_digest, scope);
    std::vector<uint8_t> corrupt = PsoBlobBytes(1, 0);
    {
        std::ifstream in(bad_path, std::ios::binary);
        corrupt.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    SX_REQUIRE(corrupt.size() > 10u);
    corrupt[corrupt.size() - 1] ^= 0xFFu;
    SX_REQUIRE(WriteBytes(bad_path, std::string(corrupt.begin(), corrupt.end())));
    {
        PsoBlobCache cache(directory);
        cache.SetScope(scope);
        cache.EnablePrefetch(1ull << 20);
        SX_REQUIRE(cache.PrefetchFromWarmManifest() == 1u);
        PsoBlobCacheStats stats = cache.Stats();
        SX_REQUIRE(stats.prefetch_refused == 1u);
        SX_REQUIRE(stats.prefetched_bytes == good.size());
        SX_REQUIRE(stats.prefetch_hits == 0u);
        std::vector<uint8_t> loaded;
        SX_REQUIRE(cache.Load(good_digest, loaded));
        SX_REQUIRE(loaded == good);
        SX_REQUIRE(cache.Stats().prefetch_hits == 1u);
    }
    // Rebuild the manifest over the corrupted bytes: the manifest digest now
    // holds, but the blob header's own payload checksum refuses the entry.
    SX_REQUIRE(BuildWarmManifest(directory).ok);
    {
        PsoBlobCache cache(directory);
        cache.SetScope(scope);
        cache.EnablePrefetch(1ull << 20);
        SX_REQUIRE(cache.PrefetchFromWarmManifest() == 1u);
        SX_REQUIRE(cache.Stats().prefetch_refused == 1u);
        std::vector<uint8_t> loaded;
        SX_REQUIRE(!cache.Load(bad_digest, loaded));
        const PsoBlobCacheStats stats = cache.Stats();
        SX_REQUIRE(stats.prefetch_misses == 1u);
        SX_REQUIRE(stats.prefetch_refused == 1u);
        SX_REQUIRE(stats.rejected == 1u);
    }
    // A file whose recorded size no longer matches is refused by the size check.
    TempDirectory truncated("bw-pso-blob-prefetch-truncated");
    const std::string short_dir = truncated.path();
    {
        PsoBlobCache writer(short_dir);
        writer.SetScope(scope);
        SX_REQUIRE(writer.Store(good_digest, good.data(), good.size()));
    }
    SX_REQUIRE(BuildWarmManifest(short_dir).ok);
    const std::string short_path = BlobPath(short_dir, good_digest, scope);
    std::error_code ec;
    const uint64_t full = std::filesystem::file_size(short_path, ec);
    SX_REQUIRE(!ec);
    std::filesystem::resize_file(short_path, full / 2, ec);
    SX_REQUIRE(!ec);
    {
        PsoBlobCache cache(short_dir);
        cache.SetScope(scope);
        cache.EnablePrefetch(1ull << 20);
        SX_REQUIRE(cache.PrefetchFromWarmManifest() == 0u);
        const PsoBlobCacheStats stats = cache.Stats();
        SX_REQUIRE(stats.prefetch_refused == 1u);
        SX_REQUIRE(stats.prefetched_bytes == 0u);
    }
}

void TheBlobStoreInvalidatesABufferedEntry() {
    TempDirectory temp("bw-pso-blob-prefetch-invalidate");
    const std::string directory = temp.path();
    const PsoBlobScope scope{0x123456789ABCDEF0ull, 0x0FEDCBA987654321ull};
    const uint64_t digest = 0x91ull;
    const std::vector<uint8_t> first = PsoBlobBytes(300, 51);
    const std::vector<uint8_t> second = PsoBlobBytes(450, 52);
    {
        PsoBlobCache writer(directory);
        writer.SetScope(scope);
        SX_REQUIRE(writer.Store(digest, first.data(), first.size()));
    }
    SX_REQUIRE(BuildWarmManifest(directory).ok);
    {
        PsoBlobCache cache(directory);
        cache.SetScope(scope);
        cache.EnablePrefetch(1ull << 20);
        cache.EnableAsyncWriter(1ull << 20);
        SX_REQUIRE(cache.PrefetchFromWarmManifest() == 1u);
        // A new store of the same state invalidates the buffered copy, so the
        // next load answers with the bytes the writer wrote, not the old blob.
        SX_REQUIRE(cache.Store(digest, second.data(), second.size()));
        SX_REQUIRE(cache.FlushPending(5000).complete);
        std::vector<uint8_t> loaded;
        SX_REQUIRE(cache.Load(digest, loaded));
        SX_REQUIRE(loaded == second);
        SX_REQUIRE(cache.Stats().prefetch_hits == 0u);
        SX_REQUIRE(cache.Stats().prefetch_misses == 1u);
    }
}

void TheWarmBlobPlanIsBoundedAndOrdered() {
    TempDirectory temp("bw-warm-blob-plan");
    const std::string directory = temp.path();
    {
        const WarmPsoBlobPrefetchPlan missing = PlanWarmPsoBlobPrefetch(directory, 1000);
        SX_REQUIRE(!missing.manifest_present);
        SX_REQUIRE(!missing.manifest_damaged);
        SX_REQUIRE(missing.selected == 0u);
    }
    std::string body;
    body += PsoBlobManifestLine(0x11ull, 0xA1ull, 100);
    body += PsoBlobManifestLine(0x22ull, 0xA2ull, 200);
    body += PsoBlobManifestLine(0x33ull, 0xA3ull, 300);
    WriteManifestWithBody(directory, body);
    WarmPsoBlobPrefetchPlan plan = PlanWarmPsoBlobPrefetch(directory, 1000);
    SX_REQUIRE(plan.manifest_present);
    SX_REQUIRE(!plan.manifest_damaged);
    SX_REQUIRE(plan.listed == 3u);
    SX_REQUIRE(plan.selected == 3u);
    SX_REQUIRE(plan.selected_bytes == 600u);
    SX_REQUIRE(plan.left_out == 0u);
    SX_REQUIRE(plan.entries.size() == 3u);
    SX_REQUIRE(plan.entries[0].key == 0x11ull);
    SX_REQUIRE(plan.entries[1].key == 0x22ull);
    SX_REQUIRE(plan.entries[2].key == 0x33ull);
    SX_REQUIRE(plan.entries[0].name == PsoBlobFileName(0x11ull));
    SX_REQUIRE(plan.entries[1].size == 200u);
    SX_REQUIRE(plan.entries[2].digest == 0xA3ull);
    // The byte budget stops the selection at the entries whose recorded sizes
    // fit, in manifest order.
    plan = PlanWarmPsoBlobPrefetch(directory, 300);
    SX_REQUIRE(plan.selected == 2u);
    SX_REQUIRE(plan.selected_bytes == 300u);
    SX_REQUIRE(plan.left_out == 1u);
    SX_REQUIRE(plan.entries.size() == 2u);
    SX_REQUIRE(plan.entries[0].key == 0x11ull);
    SX_REQUIRE(plan.entries[1].key == 0x22ull);
    plan = PlanWarmPsoBlobPrefetch(directory, 250);
    SX_REQUIRE(plan.selected == 1u);
    SX_REQUIRE(plan.selected_bytes == 100u);
    SX_REQUIRE(plan.left_out == 2u);
    // An entry count bound and a zero budget.
    plan = PlanWarmPsoBlobPrefetch(directory, 1000, 2);
    SX_REQUIRE(plan.selected == 2u);
    SX_REQUIRE(plan.left_out == 1u);
    plan = PlanWarmPsoBlobPrefetch(directory, 0);
    SX_REQUIRE(plan.selected == 0u);
    SX_REQUIRE(plan.left_out == 3u);
    // A line naming a file that is not an owned psoblob name for its identity,
    // a name of another identity and another kind are all ignored.
    std::string bad_body;
    bad_body += "b psoblob 0000000000000011 00000000000000a1 100 foreign.bin\n";
    bad_body += "b psoblob 0000000000000011 00000000000000a1 100 ";
    bad_body += PsoBlobFileName(0x22ull) + "\n";
    bad_body += "b shader 0000000000000011 00000000000000a1 100 shader-0000000000000011.bin\n";
    WriteManifestWithBody(directory, bad_body);
    plan = PlanWarmPsoBlobPrefetch(directory, 1000);
    SX_REQUIRE(plan.manifest_present);
    SX_REQUIRE(!plan.manifest_damaged);
    SX_REQUIRE(plan.listed == 0u);
    SX_REQUIRE(plan.selected == 0u);
    SX_REQUIRE(plan.left_out == 0u);
    // A damaged manifest selects nothing.
    WriteManifestWithBody(directory, body);
    const std::string manifest_path =
        (std::filesystem::path(directory) / std::string(kWarmManifestFileName)).string();
    std::string text = ReadText(manifest_path);
    const size_t line_end = text.find('\n');
    SX_REQUIRE(line_end != std::string::npos);
    text[line_end + 3] = text[line_end + 3] == '0' ? '1' : '0';
    SX_REQUIRE(WriteBytes(manifest_path, text));
    plan = PlanWarmPsoBlobPrefetch(directory, 1000);
    SX_REQUIRE(plan.manifest_present);
    SX_REQUIRE(plan.manifest_damaged);
    SX_REQUIRE(plan.selected == 0u);
}

void TheShardedPackfileAppendsLooksUpAndCompacts() {
    TempDirectory temp("i1078-packfile");
    const PsoBlobScope scope{0x1122334455667788ull, 0x99AABBCCDDEEFF00ull};
    const PsoTranslationCertificate cert_a{0xAAAA1111ull, 0xBBBB2222ull};
    const PsoTranslationCertificate cert_b{0xCCCC3333ull, 0xDDDD4444ull};
    const std::string alpha = "alpha-payload";
    const std::string bravo = "bravo-payload";
    const std::string alpha2 = "alpha2-payload";
    const std::string charlie = "charlie-payload";

    SX_REQUIRE(PsoPackfileShardedFromValue("1"));
    SX_REQUIRE(!PsoPackfileShardedFromValue(nullptr));
    SX_REQUIRE(!PsoPackfileShardedFromValue(""));
    SX_REQUIRE(!PsoPackfileShardedFromValue("0"));
    SX_REQUIRE(!PsoPackfileShardedFromValue("on"));
    SX_REQUIRE(IsBlackwallWarmArtifactName(ShardedPsoPackfile::ShardFileName(0)));
    SX_REQUIRE(IsBlackwallWarmArtifactName(ShardedPsoPackfile::ShardFileName(15)));

    {
        ShardedPsoPackfile pack;
        pack.SetDirectory(temp.path(), 4);
        pack.SetScope(scope);
        SX_REQUIRE(pack.shard_count() == 4u);
        SX_REQUIRE(pack.EntryCount() == 0u);

        SX_REQUIRE(pack.Append(0xD1ull, cert_a, alpha.data(), alpha.size()));
        SX_REQUIRE(pack.Append(0xD2ull, cert_a, bravo.data(), bravo.size()));
        std::vector<uint8_t> out;
        SX_REQUIRE(pack.Lookup(0xD1ull, cert_a, out));
        SX_REQUIRE(std::string(out.begin(), out.end()) == alpha);
        SX_REQUIRE(pack.Lookup(0xD2ull, cert_a, out));
        SX_REQUIRE(std::string(out.begin(), out.end()) == bravo);

        // A mismatched translation certificate is refused and counted as stale.
        SX_REQUIRE(!pack.Lookup(0xD1ull, cert_b, out));
        SX_REQUIRE(pack.Stats().certificate_mismatches == 1u);
        SX_REQUIRE(pack.Stats().stale_rejected == 1u);

        // Appending the same state replaces the indexed record; the old record
        // stays in the shard until compaction.
        SX_REQUIRE(pack.Append(0xD1ull, cert_a, alpha2.data(), alpha2.size()));
        SX_REQUIRE(pack.Append(0xD3ull, cert_b, charlie.data(), charlie.size()));
        SX_REQUIRE(pack.EntryCount() == 3u);
        SX_REQUIRE(pack.Lookup(0xD1ull, cert_a, out));
        SX_REQUIRE(std::string(out.begin(), out.end()) == alpha2);
        SX_REQUIRE(pack.Lookup(0xD3ull, cert_b, out));
        SX_REQUIRE(std::string(out.begin(), out.end()) == charlie);
        SX_REQUIRE(!pack.Lookup(0xD3ull, cert_a, out));
        SX_REQUIRE(pack.Stats().certificate_mismatches == 2u);

        // Compaction drops the superseded and certificate-stale records.
        const uint64_t removed = pack.Compact();
        SX_REQUIRE(removed == 2u);
        SX_REQUIRE(pack.Stats().compaction_runs >= 1u);
        SX_REQUIRE(pack.Stats().compacted_entries == 2u);
        SX_REQUIRE(pack.Stats().reclaimed_bytes > 0u);
        SX_REQUIRE(pack.EntryCount() == 2u);
    }

    // Reopening scans the shards once and serves the live records through the
    // in-memory index; a stale certificate is still refused.
    {
        ShardedPsoPackfile reopened(temp.path(), 4);
        reopened.SetScope(scope);
        SX_REQUIRE(reopened.EntryCount() == 2u);
        std::vector<uint8_t> out;
        SX_REQUIRE(reopened.Lookup(0xD1ull, cert_a, out));
        SX_REQUIRE(std::string(out.begin(), out.end()) == alpha2);
        SX_REQUIRE(reopened.Lookup(0xD2ull, cert_a, out));
        SX_REQUIRE(std::string(out.begin(), out.end()) == bravo);
        SX_REQUIRE(!reopened.Lookup(0xD2ull, cert_b, out));
        SX_REQUIRE(reopened.Stats().certificate_mismatches == 1u);
        const uint64_t removed = reopened.Compact();
        SX_REQUIRE(removed == 1u);
        SX_REQUIRE(reopened.EntryCount() == 1u);
        SX_REQUIRE(!reopened.Lookup(0xD2ull, cert_a, out));
    }

    // The warm manifest owns the packfile shard names and hashes them as
    // artifacts beside the per-state blobs.
    {
        const WarmManifestBuildResult built = BuildWarmManifest(temp.path());
        SX_REQUIRE(built.ok);
        const std::string manifest = ReadText(built.path);
        SX_REQUIRE(manifest.find("b psopack ") != std::string::npos);
        SX_REQUIRE(manifest.find("psopack-") != std::string::npos);
    }
}

std::vector<std::string> ReadRunnerSwitchNames() {
    const std::filesystem::path path =
        std::filesystem::path(BLACKWALL_SOURCE_DIR) / "docs" / "ENV_SWITCHES.md";
    const std::string text = ReadText(path.string());
    SX_REQUIRE(!text.empty());
    const std::string runner_marker = "## Runner switches";
    const std::string test_marker = "## Test and synthetic-title switches";
    const size_t runner_at = text.find(runner_marker);
    const size_t test_at = text.find(test_marker);
    SX_REQUIRE(runner_at != std::string::npos);
    SX_REQUIRE(test_at != std::string::npos && test_at > runner_at);
    const std::string section = text.substr(runner_at, test_at - runner_at);
    std::vector<std::string> names;
    size_t start = 0;
    while (start < section.size()) {
        const size_t newline = section.find('\n', start);
        const std::string line = newline == std::string::npos
                                     ? section.substr(start)
                                     : section.substr(start, newline - start);
        if (line.rfind("| `BLACKWALL_", 0) == 0) {
            const size_t open = line.find('`');
            const size_t close = line.find('`', open + 1);
            SX_REQUIRE(open != std::string::npos && close != std::string::npos);
            names.push_back(line.substr(open + 1, close - open - 1));
        }
        if (newline == std::string::npos) break;
        start = newline + 1;
    }
    return names;
}

void TheEnvClassificationStaysInSyncWithTheSwitchList() {
    const std::vector<std::string> doc_names = ReadRunnerSwitchNames();
    SX_REQUIRE(doc_names.size() > 50u);
    const std::vector<WarmEnvSwitchClass>& classes = WarmEnvSwitchClassifications();
    SX_REQUIRE(classes.size() == doc_names.size());

    std::set<std::string> doc_set(doc_names.begin(), doc_names.end());
    std::set<std::string> class_set;
    size_t cache_affecting = 0;
    for (const WarmEnvSwitchClass& entry : classes) {
        SX_REQUIRE(entry.name != nullptr);
        SX_REQUIRE(entry.name[0] != '\0');
        SX_REQUIRE(class_set.insert(entry.name).second);  // no duplicates
        if (entry.cache_class == WarmEnvCacheClass::kCacheAffecting) ++cache_affecting;
    }
    SX_REQUIRE(cache_affecting > 0u);
    SX_REQUIRE(cache_affecting < classes.size());
    SX_REQUIRE(class_set == doc_set);
    // Every row in the doc carries exactly one classification and the reverse.
    for (const std::string& name : doc_names) {
        SX_REQUIRE(class_set.count(name) == 1u);
    }

    SX_REQUIRE(IsCacheAffectingEnvSwitch("BLACKWALL_HOST_WAVE"));
    SX_REQUIRE(IsCacheAffectingEnvSwitch("BLACKWALL_RDNA2_CLASS"));
    SX_REQUIRE(IsCacheAffectingEnvSwitch("BLACKWALL_PIXEL_LANE"));
    SX_REQUIRE(IsCacheAffectingEnvSwitch("BLACKWALL_SHADER_OVERRIDE_DIR"));
    SX_REQUIRE(!IsCacheAffectingEnvSwitch("BLACKWALL_FRAME_LOG"));
    SX_REQUIRE(!IsCacheAffectingEnvSwitch("BLACKWALL_PIPELINE_WORKERS"));
    SX_REQUIRE(!IsCacheAffectingEnvSwitch("BLACKWALL_NOT_A_SWITCH"));
    SX_REQUIRE(!IsCacheAffectingEnvSwitch(""));
}

void SetEnvSwitch(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value != nullptr ? value : "");
#else
    if (value != nullptr) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

// Saves one switch's value and restores it when the scope ends, so a test that
// sets a switch leaves the process environment as it found it.
struct SavedEnvSwitch {
    std::string name;
    bool had = false;
    std::string value;

    explicit SavedEnvSwitch(const char* env_name) : name(env_name) {
        const char* current = std::getenv(env_name);
        if (current != nullptr) {
            had = true;
            value = current;
        }
    }
    ~SavedEnvSwitch() { Restore(); }
    SavedEnvSwitch(const SavedEnvSwitch&) = delete;
    SavedEnvSwitch& operator=(const SavedEnvSwitch&) = delete;

    void Restore() {
        if (had) {
            SetEnvSwitch(name.c_str(), value.c_str());
        } else {
            SetEnvSwitch(name.c_str(), nullptr);
        }
    }
};

// Returns the first classification name that no settings catalogue row carries,
// or an empty string when every entry is catalogued. An entry whose name is
// misspelled or missing fails the warm manifest pin naming that key.
std::string FindUncataloguedSwitch(const std::vector<WarmEnvSwitchClass>& classes,
                                   const std::vector<blackwall::SettingsCatalogRow>& catalog) {
    std::set<std::string> catalogued;
    for (const blackwall::SettingsCatalogRow& row : catalog) {
        catalogued.insert(row.name);
    }
    for (const WarmEnvSwitchClass& entry : classes) {
        if (entry.name == nullptr) return "<null>";
        if (catalogued.count(entry.name) == 0u) return entry.name;
    }
    return {};
}

// Issue #1234: pin every runtime-only switch in the classification list to the
// unchanged warm cache identity digest. Set to a representative value it must
// read the same identity as unset; a look-alike cache-affecting key must move
// it; and a switch name the settings catalogue does not carry fails naming the
// offending key.
void EveryRuntimeOnlySwitchHoldsTheIdentityDigest() {
    const std::vector<WarmEnvSwitchClass>& classes = WarmEnvSwitchClassifications();
    const std::vector<blackwall::SettingsCatalogRow>& catalog =
        blackwall::SettingsCatalog::Rows();

    // A switch name misspelled or missing from the settings catalogue fails
    // naming the offending key.
    const std::string uncatalogued = FindUncataloguedSwitch(classes, catalog);
    if (!uncatalogued.empty()) {
        std::fprintf(stderr,
                     "warm manifest: switch missing from the settings catalogue: %s\n",
                     uncatalogued.c_str());
        std::fflush(stderr);
    }
    SX_REQUIRE(uncatalogued.empty());
    {
        std::vector<WarmEnvSwitchClass> misspelled = classes;
        misspelled.push_back(
            {"BLACKWALL_WARM_MANIFEST_MISSPELLED_SWITCH", WarmEnvCacheClass::kRuntimeOnly});
        SX_REQUIRE(FindUncataloguedSwitch(misspelled, catalog) ==
                   "BLACKWALL_WARM_MANIFEST_MISSPELLED_SWITCH");
    }

    const uint64_t base = WarmCacheIdentity();
    size_t runtime_only = 0;
    for (const WarmEnvSwitchClass& entry : classes) {
        if (entry.cache_class != WarmEnvCacheClass::kRuntimeOnly) continue;
        ++runtime_only;
        SavedEnvSwitch saved(entry.name);
        SetEnvSwitch(entry.name, "1");
        SX_REQUIRE(WarmCacheIdentity() == base);
        SetEnvSwitch(entry.name, "representative-value");
        SX_REQUIRE(WarmCacheIdentity() == base);
        saved.Restore();
        SX_REQUIRE(WarmCacheIdentity() == base);
    }
    SX_REQUIRE(runtime_only > 0u);
    SX_REQUIRE(runtime_only < classes.size());

    // A look-alike cache-affecting key set to a representative value moves the
    // identity away from its unset digest, while a near-miss spelling that is
    // no catalogued classification leaves it unchanged.
    const WarmEnvSwitchClass* cache_affecting = nullptr;
    for (const WarmEnvSwitchClass& entry : classes) {
        if (entry.cache_class == WarmEnvCacheClass::kCacheAffecting) {
            cache_affecting = &entry;
            break;
        }
    }
    SX_REQUIRE(cache_affecting != nullptr);
    {
        SavedEnvSwitch saved(cache_affecting->name);
        SetEnvSwitch(cache_affecting->name, nullptr);
        const uint64_t unset = WarmCacheIdentity();
        SetEnvSwitch(cache_affecting->name, "1");
        SX_REQUIRE(WarmCacheIdentity() != unset);
    }
    {
        const std::string near_miss = std::string(cache_affecting->name) + "_X";
        SavedEnvSwitch saved(near_miss.c_str());
        SetEnvSwitch(near_miss.c_str(), "1");
        SX_REQUIRE(!IsCacheAffectingEnvSwitch(near_miss));
        SX_REQUIRE(WarmCacheIdentity() == base);
    }
    SX_REQUIRE(WarmCacheIdentity() == base);
}

// Issue #1107: the pipeline book header line and the additive state-shape,
// root-signature and translation-certificate entry members round-trip, and an
// older book line without them still parses with the fields at their defaults.
void TheBookHeaderAndStateShapeRoundTrip() {
    TempDirectory temp("bw-book-header-shape");
    const std::string root = temp.path();
    const std::string book_path =
        (std::filesystem::path(root) / std::string(kPipelineBookFileName)).string();

    // An older line, exactly the shape earlier builds wrote.
    const std::string old_line =
        "{\"v\":1,\"key\":\"0000000000001234\",\"kind\":\"graphics\","
        "\"vs\":\"0000000000000a01\",\"ps\":\"0000000000000a02\","
        "\"rs\":\"0000000000000a03\",\"bytes\":96,\"rtv\":28,\"samples\":1,"
        "\"vs_blob\":\"shader-0000000000000a01.bin\",\"ps_blob\":\"\"}\n";
    SX_REQUIRE(WriteBytes(book_path, old_line));

    PipelineBookHostIdentity host;
    host.adapter_description_hash = 0x1111222233334444ull;
    host.vendor_id = 0x1002u;
    host.device_id = 0x73bfu;
    host.driver_version = 0x5555666677778888ull;
    SX_REQUIRE(host.lift_abi_version == PipelineBookCurrentLiftAbiVersion());
    SX_REQUIRE(host.lift_abi_version != 0u);
    const PipelineBookHeader header{host};
    SX_REQUIRE(AppendPipelineBookHeader(book_path, header));
    PipelineBookHeader read_header;
    SX_REQUIRE(ReadPipelineBookHeader(book_path, &read_header));
    SX_REQUIRE(read_header == header);
    // A second ask for the same identity appends nothing.
    SX_REQUIRE(EnsurePipelineBookHeader(book_path, header));
    const std::string text = ReadText(book_path);
    const size_t first = text.find("\"kind\":\"header\"");
    SX_REQUIRE(first != std::string::npos);
    SX_REQUIRE(text.find("\"kind\":\"header\"", first + 1) == std::string::npos);

    PipelineBookEntry extended;
    extended.key = 0x1234567890abcdefull;
    extended.kind = "graphics";
    extended.vs_digest = 0x101ull;
    extended.ps_digest = 0x202ull;
    extended.root_signature_digest = 0x303ull;
    extended.shader_bytes = 4096u;
    extended.rtv_format = 10u;
    extended.sample_count = 4u;
    extended.vs_blob = PipelineBookShaderBlobName(extended.vs_digest);
    extended.topology = 4u;
    extended.blend_state_hash = 0xaaaa1111bbbb2222ull;
    extended.rasterizer_state_hash = 0xcccc3333dddd4444ull;
    extended.depth_stencil_state_hash = 0xeeee5555ffff6666ull;
    extended.input_layout_hash = 0x1234123412341234ull;
    extended.sample_mask = 0xfu;
    extended.dsv_format = 45u;
    extended.lift_options_digest = 0x777788889999aaaaull;
    extended.shader_ir_digest = 0xbbbbccccddddeeeeull;
    extended.rs_blob = PipelineBookRootSignatureBlobName(extended.root_signature_digest);
    // Issue #1197: the recorded state-shape block words round-trip too.
    extended.blend_words = {0u, 1u, 0xfeedfaceu};
    extended.rasterizer_words = {2u, 3u, 4u};
    extended.depth_stencil_words = {5u, 6u};
    extended.input_layout_words = {1u, 'P', 'O', 'S', 0u};
    SX_REQUIRE(extended.HasStateShape());
    SX_REQUIRE(extended.HasLiftCertificate());
    SX_REQUIRE(AppendPipelineBook(book_path, extended));

    const std::vector<PipelineBookEntry> entries = ReadPipelineBook(book_path);
    SX_REQUIRE(entries.size() == 2u);
    // The older line parses with the additive members at their defaults.
    SX_REQUIRE(entries[0].key == 0x1234ull);
    SX_REQUIRE(entries[0].kind == "graphics");
    SX_REQUIRE(entries[0].shader_bytes == 96u);
    SX_REQUIRE(entries[0].rtv_format == 28u);
    SX_REQUIRE(entries[0].topology == 0u);
    SX_REQUIRE(entries[0].blend_state_hash == 0u);
    SX_REQUIRE(entries[0].input_layout_hash == 0u);
    SX_REQUIRE(entries[0].sample_mask == 0u);
    SX_REQUIRE(entries[0].dsv_format == 0u);
    SX_REQUIRE(entries[0].rs_blob.empty());
    SX_REQUIRE(!entries[0].HasStateShape());
    SX_REQUIRE(!entries[0].HasLiftCertificate());
    // The extended line round-trips every additive member.
    const PipelineBookEntry& back = entries[1];
    SX_REQUIRE(back.key == extended.key);
    SX_REQUIRE(back.kind == extended.kind);
    SX_REQUIRE(back.root_signature_digest == extended.root_signature_digest);
    SX_REQUIRE(back.shader_bytes == extended.shader_bytes);
    SX_REQUIRE(back.rtv_format == extended.rtv_format);
    SX_REQUIRE(back.sample_count == extended.sample_count);
    SX_REQUIRE(back.topology == extended.topology);
    SX_REQUIRE(back.blend_state_hash == extended.blend_state_hash);
    SX_REQUIRE(back.rasterizer_state_hash == extended.rasterizer_state_hash);
    SX_REQUIRE(back.depth_stencil_state_hash == extended.depth_stencil_state_hash);
    SX_REQUIRE(back.input_layout_hash == extended.input_layout_hash);
    SX_REQUIRE(back.sample_mask == extended.sample_mask);
    SX_REQUIRE(back.dsv_format == extended.dsv_format);
    SX_REQUIRE(back.lift_options_digest == extended.lift_options_digest);
    SX_REQUIRE(back.shader_ir_digest == extended.shader_ir_digest);
    SX_REQUIRE(back.rs_blob == extended.rs_blob);
    SX_REQUIRE(back.blend_words == extended.blend_words);
    SX_REQUIRE(back.rasterizer_words == extended.rasterizer_words);
    SX_REQUIRE(back.depth_stencil_words == extended.depth_stencil_words);
    SX_REQUIRE(back.input_layout_words == extended.input_layout_words);
    SX_REQUIRE(back.HasStateShape());
    SX_REQUIRE(back.HasLiftCertificate());
    SX_REQUIRE(!back.HasComputeHostPsoDescription());
}

// Issue #1107: a recorded compute state writes its root-signature blob beside
// the book, the book carries the host header line, and the warm manifest lists
// the root-signature blob as an artifact and verifies its extended pipeline
// record.
void TheManifestCoversTheRootSignatureBlobAndHeader() {
    TempDirectory temp("bw-book-rs-blob");
    const std::string root = temp.path();
    const std::vector<uint8_t> shader = {'c', 'o', 'm', 'p', 'u', 't', 'e', '2'};
    const std::vector<uint8_t> root_sig = {0x44, 0x58, 0x42, 0x43, 1, 2, 3, 4, 5};
    const uint64_t rs_digest = blackwall::HashShaderBytes(root_sig.data(), root_sig.size());
    PipelineBookHostIdentity host;
    host.adapter_description_hash = 0x9999aaaabbbbccccull;
    host.vendor_id = 0x10deu;
    host.device_id = 0x2684u;
    host.driver_version = 0xddddeeeeffff0000ull;
    SX_REQUIRE(RecordComputePipelineBookEntry(
        root, 0x9300ull, shader,
        blackwall::HashShaderBytes(shader.data(), shader.size()), 512u, rs_digest, root_sig,
        &host, 0x1111ull, 0x2222ull));
    PipelineBookHeader header;
    SX_REQUIRE(ReadPipelineBookHeader(
        (std::filesystem::path(root) / std::string(kPipelineBookFileName)).string(), &header));
    SX_REQUIRE(header.identity == host);
    const std::vector<PipelineBookEntry> entries =
        ReadPipelineBook((std::filesystem::path(root) / std::string(kPipelineBookFileName))
                             .string());
    SX_REQUIRE(entries.size() == 1u);
    SX_REQUIRE(entries[0].rs_blob == PipelineBookRootSignatureBlobName(rs_digest));
    SX_REQUIRE(entries[0].lift_options_digest == 0x1111ull);
    SX_REQUIRE(entries[0].shader_ir_digest == 0x2222ull);
    SX_REQUIRE(entries[0].HasComputeHostPsoDescription());
    SX_REQUIRE(std::filesystem::exists(std::filesystem::path(root) / entries[0].rs_blob));
    SX_REQUIRE(ReadText((std::filesystem::path(root) / entries[0].rs_blob).string()) ==
               std::string(reinterpret_cast<const char*>(root_sig.data()), root_sig.size()));

    const WarmManifestBuildResult built = BuildWarmManifest(root);
    SX_REQUIRE(built.ok);
    const std::string manifest = ReadText(built.path);
    SX_REQUIRE(manifest.find("b rsblob ") != std::string::npos);
    SX_REQUIRE(manifest.find(entries[0].rs_blob) != std::string::npos);
    const WarmManifestVerify verify = VerifyWarmManifest(root);
    SX_REQUIRE(verify.present);
    SX_REQUIRE(!verify.damaged);
    SX_REQUIRE(verify.mismatched == 0u);
    SX_REQUIRE(verify.skipped == 0u);
    SX_REQUIRE(verify.expected == 3u);  // shader blob, root-signature blob, pipeline record
    SX_REQUIRE(verify.loaded == 3u);

    // A changed root-signature blob no longer verifies as that artifact.
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / entries[0].rs_blob).string(),
                          "tampered root signature"));
    const WarmManifestVerify changed = VerifyWarmManifest(root);
    SX_REQUIRE(changed.present);
    SX_REQUIRE(!changed.damaged);
    SX_REQUIRE(changed.mismatched == 1u);
    SX_REQUIRE(changed.loaded == 2u);
}

// Issue #1149: a graphics entry carries every field the host graphics PSO build
// needs, the state-shape digest is stable over the same 32-bit words, and an
// entry missing any required field stays lift-only.
void TheGraphicsHostPsoDescriptionNeedsEveryField() {
    PipelineBookEntry entry;
    entry.key = 0x1149ull;
    entry.kind = "graphics";
    entry.vs_digest = 0x101ull;
    entry.vs_blob = PipelineBookShaderBlobName(entry.vs_digest);
    entry.ps_digest = 0x202ull;
    entry.ps_blob = PipelineBookShaderBlobName(entry.ps_digest);
    entry.root_signature_digest = 0x303ull;
    entry.rs_blob = PipelineBookRootSignatureBlobName(entry.root_signature_digest);
    entry.shader_bytes = 4096u;
    entry.rtv_format = 28u;
    entry.sample_count = 1u;
    entry.topology = 3u;
    entry.sample_mask = 0xffffffffu;
    entry.blend_state_hash = 0x11ull;
    entry.rasterizer_state_hash = 0x22ull;
    entry.depth_stencil_state_hash = 0x33ull;
    entry.input_layout_hash = 0x44ull;
    entry.dsv_format = 45u;
    entry.lift_options_digest = 0x55ull;
    entry.shader_ir_digest = 0x66ull;
    SX_REQUIRE(entry.HasGraphicsHostPsoDescription());
    SX_REQUIRE(!entry.HasComputeHostPsoDescription());

    SX_REQUIRE(PipelineBookStateShapeDigest(nullptr, 0) == 1469598103934665603ull);
    const uint32_t words[] = {1u, 2u, 3u};
    const uint64_t digest = PipelineBookStateShapeDigest(words, 3u);
    SX_REQUIRE(digest == PipelineBookStateShapeDigest(words, 3u));
    const uint32_t other_words[] = {1u, 2u, 4u};
    SX_REQUIRE(PipelineBookStateShapeDigest(other_words, 3u) != digest);
    // Issue #1197: the block words encode to eight hex digits each and decode
    // back in order; a malformed text is refused.
    {
        const std::vector<uint32_t> block = {0u, 1u, 0xfeedfaceu};
        const std::string encoded = PipelineBookEncodeStateWords(block);
        SX_REQUIRE(encoded == "0000000000000001feedface");
        std::vector<uint32_t> decoded;
        SX_REQUIRE(PipelineBookDecodeStateWords(encoded, &decoded));
        SX_REQUIRE(decoded == block);
        SX_REQUIRE(PipelineBookEncodeStateWords({}).empty());
        std::vector<uint32_t> ignored;
        SX_REQUIRE(!PipelineBookDecodeStateWords("0000000", &ignored));
        SX_REQUIRE(!PipelineBookDecodeStateWords("0000000z", &ignored));
    }

    {
        PipelineBookEntry depth_only = entry;
        depth_only.ps_digest = 0;
        depth_only.ps_blob.clear();
        SX_REQUIRE(depth_only.HasGraphicsHostPsoDescription());
    }
    {
        PipelineBookEntry e = entry;
        e.kind = "compute";
        SX_REQUIRE(!e.HasGraphicsHostPsoDescription());
    }
    {
        PipelineBookEntry e = entry;
        e.vs_blob.clear();
        SX_REQUIRE(!e.HasGraphicsHostPsoDescription());
    }
    {
        PipelineBookEntry e = entry;
        e.ps_blob.clear();
        SX_REQUIRE(!e.HasGraphicsHostPsoDescription());
    }
    {
        PipelineBookEntry e = entry;
        e.rs_blob.clear();
        SX_REQUIRE(!e.HasGraphicsHostPsoDescription());
    }
    {
        PipelineBookEntry e = entry;
        e.rtv_format = 0;
        SX_REQUIRE(!e.HasGraphicsHostPsoDescription());
    }
    {
        PipelineBookEntry e = entry;
        e.topology = 0;
        e.sample_mask = 0;
        e.blend_state_hash = 0;
        e.rasterizer_state_hash = 0;
        e.depth_stencil_state_hash = 0;
        e.input_layout_hash = 0;
        e.dsv_format = 0;
        SX_REQUIRE(!e.HasStateShape());
        SX_REQUIRE(!e.HasGraphicsHostPsoDescription());
    }
    {
        PipelineBookEntry e = entry;
        e.lift_options_digest = 0;
        e.shader_ir_digest = 0;
        SX_REQUIRE(!e.HasGraphicsHostPsoDescription());
    }
    {
        PipelineBookEntry e = entry;
        e.shader_bytes = 0;
        SX_REQUIRE(!e.HasGraphicsHostPsoDescription());
    }
    {
        PipelineBookEntry e = entry;
        e.root_signature_digest = 0;
        SX_REQUIRE(!e.HasGraphicsHostPsoDescription());
    }
}

// Issue #1229: the refusal journal round trip, the bounded reason text, the
// stale-identity and mismatched-digest rules, and the explicit reset.
void TheRefusalJournalRoundTripsAndBoundsItsReason() {
    TempDirectory temp("bw-refusal-journal");
    const std::string path = WarmCacheRefusalJournalPath(temp.path());
    SX_REQUIRE(path == temp.child(std::string(kPipelineRefusalJournalFileName)));
    const uint64_t translator = 0x1229aaaa00000001ull;
    const uint64_t state = 0x12290000000000a1ull;
    const uint64_t other_state = 0x12290000000000a2ull;
    {
        PipelineRefusalJournal journal(path, translator);
        SX_REQUIRE(journal.armed());
        SX_REQUIRE(!journal.Load());  // absent is not a refused file
        SX_REQUIRE(journal.Stats().skipped == 0u);
        SX_REQUIRE(!journal.Find(state));
        // A reason built from a failing status carries only the failure class
        // name and the status code name, never the message text.
        const Status failed = Status::Error(StatusCode::ShaderError,
                                            "could not read a path under a user folder");
        const std::string reason = PipelineRefusalReasonFromStatus(failed);
        SX_REQUIRE(reason == "lift_failed:ShaderError");
        SX_REQUIRE(IsSafePipelineRefusalReason(reason));
        SX_REQUIRE(std::string(PipelineRefusalClassName(PipelineRefusalClass::kLiftFailed)) ==
                   "lift_failed");
        SX_REQUIRE(std::string(PipelineRefusalClassName(PipelineRefusalClass::kMissingBlob)) ==
                   "missing_blob");
        SX_REQUIRE(PipelineRefusalClassFromCode(StatusCode::IoError) ==
                   PipelineRefusalClass::kMissingBlob);
        SX_REQUIRE(PipelineRefusalClassFromCode(StatusCode::OutOfMemory) ==
                   PipelineRefusalClass::kLiftFailed);
        SX_REQUIRE(PipelineRefusalReasonFromStatus(Status::Error(StatusCode::IoError, "x")) ==
                   "missing_blob:IoError");
        // Recording the same state twice increments its count and writes one
        // record, not two.
        SX_REQUIRE(journal.Record(state, PipelineRefusalClass::kLiftFailed, reason));
        SX_REQUIRE(journal.Record(state, PipelineRefusalClass::kLiftFailed, reason));
        const std::vector<PipelineRefusalRecord> records = journal.Records();
        SX_REQUIRE(records.size() == 1u);
        SX_REQUIRE(records[0].translator_identity == translator);
        SX_REQUIRE(records[0].state_digest == state);
        SX_REQUIRE(records[0].failure_class == PipelineRefusalClass::kLiftFailed);
        SX_REQUIRE(records[0].count == 2u);
        SX_REQUIRE(IsSafePipelineRefusalReason(records[0].reason));
        SX_REQUIRE(journal.Find(state));
        PipelineRefusalRecord found;
        SX_REQUIRE(journal.Find(state, &found));
        SX_REQUIRE(found.count == 2u);
        SX_REQUIRE(!journal.Find(other_state));

        // The sanitizer replaces every character outside the bounded set and
        // truncates at the cap, so no separator or message text survives.
        const std::string dirty = SanitizePipelineRefusalReason(
            "folder/sub/secret title.pak failed to lift");
        SX_REQUIRE(IsSafePipelineRefusalReason(dirty));
        SX_REQUIRE(dirty.find('/') == std::string::npos);
        SX_REQUIRE(dirty.find(' ') == std::string::npos);
        SX_REQUIRE(dirty.size() <= kMaxPipelineRefusalReasonChars);
        SX_REQUIRE(SanitizePipelineRefusalReason("") == "unspecified");
        const std::string too_long(kMaxPipelineRefusalReasonChars + 64u, 'a');
        SX_REQUIRE(SanitizePipelineRefusalReason(too_long).size() ==
                   kMaxPipelineRefusalReasonChars);
        SX_REQUIRE(!IsSafePipelineRefusalReason(too_long));
    }
    const std::string text = ReadText(path);
    SX_REQUIRE(text.rfind("# Blackwall pipeline refusal journal v1", 0) == 0u);
    SX_REQUIRE(text.find("user folder") == std::string::npos);
    {
        PipelineRefusalJournal restored(path, translator);
        SX_REQUIRE(restored.Load());
        SX_REQUIRE(restored.Records().size() == 1u);
        SX_REQUIRE(restored.Find(state));
        SX_REQUIRE(restored.Stats().loaded == 1u);
        SX_REQUIRE(restored.Records()[0].count == 2u);
    }
    // A changed translator identity makes the old record stale: nothing loads
    // and the state is retried.
    {
        PipelineRefusalJournal changed(path, translator ^ 0x446ull);
        SX_REQUIRE(changed.Load());
        SX_REQUIRE(changed.Stats().stale == 1u);
        SX_REQUIRE(changed.Records().empty());
        SX_REQUIRE(!changed.Find(state));
    }
    // A torn or foreign journal is refused and counted; nothing is loaded.
    SX_REQUIRE(WriteBytes(path, "not a refusal journal\n"));
    {
        PipelineRefusalJournal refused(path, translator);
        SX_REQUIRE(!refused.Load());
        SX_REQUIRE(refused.Stats().skipped == 1u);
        SX_REQUIRE(refused.Records().empty());
    }
    // The explicit reset clears the records and removes the file.
    {
        PipelineRefusalJournal journal(path, translator);
        SX_REQUIRE(journal.Record(state, PipelineRefusalClass::kOther, "other:OutOfMemory"));
        SX_REQUIRE(std::filesystem::exists(path));
        SX_REQUIRE(journal.Reset());
        SX_REQUIRE(!std::filesystem::exists(path));
        SX_REQUIRE(journal.Records().empty());
    }
    // The directory reset helper clears the same file and accepts an absent
    // journal as already clear.
    {
        PipelineRefusalJournal journal(path, translator);
        SX_REQUIRE(journal.Record(state, PipelineRefusalClass::kOther, "other:OutOfMemory"));
        SX_REQUIRE(ResetPipelineRefusalJournal(temp.path()));
        SX_REQUIRE(!std::filesystem::exists(path));
        SX_REQUIRE(ResetPipelineRefusalJournal(temp.path()));
        SX_REQUIRE(!ResetPipelineRefusalJournal(std::string()));
    }
}

// Issue #1229: the warm preload loop records a state that fails to lift,
// skips it on the next run under the same translator identity, and retries it
// when the journal is cleared. The manifest verifier still accepts a book with
// or without refusal records.
void TheWarmupRecordsAndSkipsRefusedStates() {
    TempDirectory temp("bw-warmup-refusal");
    const std::string root = temp.path();
    // The entry names a shader blob that is absent beside the book, so the
    // warm-up translation fails and writes one refusal record.
    WritePipeline(root, 0x1229ull, "graphics", PipelineBookShaderBlobName(0x1229ull), "");
    const std::string journal_path = WarmCacheRefusalJournalPath(root);
    SX_REQUIRE(!std::filesystem::exists(journal_path));

    WarmupOptions options;
    options.book_directory = root;
    options.workers = 1;
    const WarmupSummary first = WarmPipelineBook(options);
    SX_REQUIRE(first.report.unique == 1u);
    SX_REQUIRE(first.report.failed == 1u);
    SX_REQUIRE(first.report.refused_previously == 0u);
    SX_REQUIRE(first.refusal_records == 1u);
    SX_REQUIRE(std::filesystem::exists(journal_path));
    {
        PipelineRefusalJournal journal(journal_path,
                                       blackwall::rdna2::CurrentTranslatorIdentity().digest);
        SX_REQUIRE(journal.Load());
        SX_REQUIRE(journal.Records().size() == 1u);
        SX_REQUIRE(journal.Records()[0].state_digest == 0x1229ull);
        SX_REQUIRE(journal.Records()[0].failure_class == PipelineRefusalClass::kMissingBlob);
        SX_REQUIRE(journal.Records()[0].count == 1u);
        SX_REQUIRE(IsSafePipelineRefusalReason(journal.Records()[0].reason));
    }

    // A second warm-up under the same translator identity skips the state and
    // counts it refused-previously instead of translating it again.
    const WarmupSummary second = WarmPipelineBook(options);
    SX_REQUIRE(second.report.unique == 1u);
    SX_REQUIRE(second.report.refused_previously == 1u);
    SX_REQUIRE(second.report.warmed == 0u);
    SX_REQUIRE(second.report.failed == 0u);

    // The explicit reset option clears the refusal journal so the state is
    // retried (the pool's own bad-key journal is cleared too, so the compile
    // reaches the translator again).
    options.reset_refusal_journal = true;
    SX_REQUIRE(std::filesystem::remove(temp.child(std::string(kPipelineJournalFileName))));
    const WarmupSummary cleared = WarmPipelineBook(options);
    SX_REQUIRE(cleared.report.refused_previously == 0u);
    SX_REQUIRE(cleared.report.failed == 1u);
    SX_REQUIRE(cleared.refusal_records == 1u);
    SX_REQUIRE(std::filesystem::exists(journal_path));  // retried and refused again

    // The refusal journal beside the book is a Blackwall bookkeeping file: the
    // manifest builder never counts it as foreign and verify still passes.
    SX_REQUIRE(IsBlackwallWarmFileName(kPipelineRefusalJournalFileName));
    const WarmManifestBuildResult built = BuildWarmManifest(root);
    SX_REQUIRE(built.ok);
    SX_REQUIRE(built.ignored_foreign == 0u);
    const WarmManifestVerify verify = VerifyWarmManifest(root);
    SX_REQUIRE(verify.present);
    SX_REQUIRE(!verify.damaged);
    SX_REQUIRE(verify.mismatched == 0u);

    // A book with no refusal records still builds and verifies as before.
    TempDirectory clean("bw-warmup-refusal-clean");
    WritePipeline(clean.path(), 0x1230ull, "graphics", "", "");
    SX_REQUIRE(!std::filesystem::exists(WarmCacheRefusalJournalPath(clean.path())));
    const WarmManifestBuildResult clean_built = BuildWarmManifest(clean.path());
    SX_REQUIRE(clean_built.ok);
    const WarmManifestVerify clean_verify = VerifyWarmManifest(clean.path());
    SX_REQUIRE(clean_verify.present);
    SX_REQUIRE(!clean_verify.damaged);
    SX_REQUIRE(clean_verify.mismatched == 0u);
}

// Issue #1197: the warm manifest carries the recorded state-shape block words
// in its extended pipeline record and verifies the record unchanged.
void TheManifestCarriesTheStateShapeBlockWords() {
    TempDirectory temp("bw-manifest-shape-words");
    const std::string root = temp.path();
    const std::string book_path =
        (std::filesystem::path(root) / std::string(kPipelineBookFileName)).string();
    const std::vector<uint8_t> vs_bytes = {'g', 'v', 's', '1'};
    const uint64_t vs_digest = blackwall::HashShaderBytes(vs_bytes.data(), vs_bytes.size());
    const std::vector<uint8_t> rs_bytes = {0x44, 0x58, 0x42, 0x43, 1, 2, 3, 4};
    const uint64_t rs_digest = blackwall::HashShaderBytes(rs_bytes.data(), rs_bytes.size());
    PipelineBookEntry entry;
    entry.key = 0x1197ull;
    entry.kind = "graphics";
    entry.vs_digest = vs_digest;
    entry.vs_blob = PipelineBookShaderBlobName(vs_digest);
    entry.root_signature_digest = rs_digest;
    entry.rs_blob = PipelineBookRootSignatureBlobName(rs_digest);
    entry.shader_bytes = 64u;
    entry.rtv_format = 28u;
    entry.sample_count = 1u;
    entry.topology = 3u;
    entry.sample_mask = 0xffffffffu;
    entry.dsv_format = 45u;
    entry.blend_words = {0u, 1u, 0xfeedfaceu};
    entry.blend_state_hash = PipelineBookStateShapeDigest(
        entry.blend_words.data(), entry.blend_words.size());
    entry.rasterizer_words = {2u, 3u};
    entry.rasterizer_state_hash = PipelineBookStateShapeDigest(
        entry.rasterizer_words.data(), entry.rasterizer_words.size());
    entry.depth_stencil_words = {4u};
    entry.depth_stencil_state_hash = PipelineBookStateShapeDigest(
        entry.depth_stencil_words.data(), entry.depth_stencil_words.size());
    entry.input_layout_words = {0u};
    entry.input_layout_hash = PipelineBookStateShapeDigest(
        entry.input_layout_words.data(), entry.input_layout_words.size());
    entry.lift_options_digest = 0x55ull;
    entry.shader_ir_digest = 0x66ull;
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / entry.vs_blob).string(),
                          std::string(vs_bytes.begin(), vs_bytes.end())));
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / entry.rs_blob).string(),
                          std::string(rs_bytes.begin(), rs_bytes.end())));
    SX_REQUIRE(AppendPipelineBook(book_path, entry));
    const WarmManifestBuildResult built = BuildWarmManifest(root);
    SX_REQUIRE(built.ok);
    const std::string manifest = ReadText(built.path);
    SX_REQUIRE(manifest.find(PipelineBookEncodeStateWords(entry.blend_words)) !=
               std::string::npos);
    SX_REQUIRE(manifest.find(PipelineBookEncodeStateWords(entry.input_layout_words)) !=
               std::string::npos);
    const WarmManifestVerify verify = VerifyWarmManifest(root);
    SX_REQUIRE(verify.present);
    SX_REQUIRE(!verify.damaged);
    SX_REQUIRE(verify.mismatched == 0u);
    SX_REQUIRE(verify.skipped == 0u);
}

}  // namespace

int main() {
    TheManifestListsOnlyBlackwallArtifacts();
    TheManifestCoversComputeBookEntries();
    TheBookHeaderAndStateShapeRoundTrip();
    TheManifestCoversTheRootSignatureBlobAndHeader();
    TheGraphicsHostPsoDescriptionNeedsEveryField();
    TheManifestCarriesTheStateShapeBlockWords();
    TheRefusalJournalRoundTripsAndBoundsItsReason();
    TheWarmupRecordsAndSkipsRefusedStates();
    VerifyReportsMismatchAndMissingWithoutDeleting();
    TheOwnershipGuardRefusesAForeignEntry();
    ADamagedManifestTrustsNothing();
    TheWarmStartSummaryLineCarriesTheFourCounters();
    TheManifestKeyInTheHotSetResolvesTheRecordedPipeline();
    TheEnvClassificationStaysInSyncWithTheSwitchList();
    EveryRuntimeOnlySwitchHoldsTheIdentityDigest();
    TheShardedPackfileAppendsLooksUpAndCompacts();
    TheBlobSwitchesRequireTheExactOneSpelling();
    TheBlobWriterQueuesOrdersAndFlushes();
    TheBlobStoreAnswersAnImmediateLoad();
    TheBlobWriterCapDropsWithoutStalling();
    TheBlobPrefetchReadsAheadAndCounts();
    TheBlobPrefetchRespectsItsByteBudget();
    TheBlobPrefetchRefusesCorruptEntries();
    TheBlobStoreInvalidatesABufferedEntry();
    TheWarmBlobPlanIsBoundedAndOrdered();
    std::cout << "[test_i532_warm_manifest] all checks passed\n";
    return 0;
}
