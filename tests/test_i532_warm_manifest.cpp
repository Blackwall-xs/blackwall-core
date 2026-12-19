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
//    single-hash line of the same key answers as it did.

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
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/warm_manifest.h"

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

}  // namespace

int main() {
    TheManifestListsOnlyBlackwallArtifacts();
    TheManifestCoversComputeBookEntries();
    VerifyReportsMismatchAndMissingWithoutDeleting();
    TheOwnershipGuardRefusesAForeignEntry();
    ADamagedManifestTrustsNothing();
    TheWarmStartSummaryLineCarriesTheFourCounters();
    TheManifestKeyInTheHotSetResolvesTheRecordedPipeline();
    TheEnvClassificationStaysInSyncWithTheSwitchList();
    std::cout << "[test_i532_warm_manifest] all checks passed\n";
    return 0;
}
