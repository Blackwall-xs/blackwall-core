// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #584 - warm cache coverage report.
//
// What is checked here:
//  * a directory with no manifest reports zero coverage, not a failure;
//  * a fully valid cache (every blob present and digest-clean) reports
//    recorded_states == hit_count, miss_count == 0, corrupt_count == 0 and
//    coverage_pct == 100;
//  * a partially valid cache reports misses for missing blobs, corrupt counts
//    for digest-broken blobs, and coverage_pct below 100;
//  * corrupt and missing artifact names are deduplicated in
//    missing_or_corrupt;
//  * the JSON form carries the schema, all counters and the name list;
//  * issue #654: the drawn hot set coverage over the checked-in fixture cache
//    matches its hand-computed floor (4 drawn, 3 covered, 75%), a corrupt blob
//    and a missing blob lower the drawn coverage, a hash absent from the
//    manifest counts as uncovered, duplicates collapse, a zero hash is not a
//    state, the uncovered list is bounded and ascending, a damaged or absent
//    manifest leaves every drawn state uncovered, records are judged by their
//    best status, and the hot set reader counts unparsed lines without
//    believing them;
//  * issue #852: a hot set line carrying the additive `manifest <16 hex>`
//    column beside the draw-time digest is matched on either identity, a state
//    whose two keys differ raises the key-mismatch count instead of reporting
//    the state absent, the JSON carries the count, and single-hash lines keep
//    answering as before with zero mismatches.

#include "sx_check.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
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

private:
    std::filesystem::path dir_;
};

bool WriteBytes(const std::string& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

std::string ShaderBlobName(uint64_t key) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "shader-%016llx.bin",
                  static_cast<unsigned long long>(key));
    return std::string(text);
}

// A cache holding two pipelines, each backed by one shader blob, plus a foreign
// file that must be ignored.
std::string MakeValidCache(const TempDirectory& dir) {
    const std::string root = dir.path();
    const std::string vs_a = ShaderBlobName(0x1111ull);
    const std::string vs_b = ShaderBlobName(0x2222ull);
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / vs_a).string(), "vs-a-bytes"));
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / vs_b).string(), "vs-b-bytes-1234"));
    PipelineBookEntry entry_a;
    entry_a.key = 0x1111ull;
    entry_a.kind = "graphics";
    entry_a.vs_digest = 0x1111ull ^ 0xA1ull;
    entry_a.ps_digest = 0x1111ull ^ 0xB2ull;
    entry_a.root_signature_digest = 0x1111ull ^ 0xC3ull;
    entry_a.shader_bytes = 64u;
    entry_a.rtv_format = 28u;
    entry_a.sample_count = 1u;
    entry_a.vs_blob = vs_a;
    entry_a.ps_blob.clear();
    SX_REQUIRE(AppendPipelineBook(
        (std::filesystem::path(root) / std::string(kPipelineBookFileName)).string(), entry_a));
    PipelineBookEntry entry_b = entry_a;
    entry_b.key = 0x2222ull;
    entry_b.vs_digest = 0x2222ull ^ 0xA1ull;
    entry_b.ps_digest = 0x2222ull ^ 0xB2ull;
    entry_b.root_signature_digest = 0x2222ull ^ 0xC3ull;
    entry_b.vs_blob = vs_b;
    SX_REQUIRE(AppendPipelineBook(
        (std::filesystem::path(root) / std::string(kPipelineBookFileName)).string(), entry_b));
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / "notes.txt").string(), "keep me"));
    return root;
}

void NoManifestReportsZeroCoverage() {
    TempDirectory temp("bw-coverage-no-manifest");
    const WarmCacheCoverageReport report = ComputeWarmCacheCoverage(temp.path());
    SX_REQUIRE(!report.schema.empty());
    SX_REQUIRE(report.schema == "blackwall.warm-cache-coverage/1");
    SX_REQUIRE(report.recorded_states == 0u);
    SX_REQUIRE(report.hit_count == 0u);
    SX_REQUIRE(report.miss_count == 0u);
    SX_REQUIRE(report.corrupt_count == 0u);
    SX_REQUIRE(report.blob_bytes == 0u);
    SX_REQUIRE(report.coverage_pct == 0.0);
    SX_REQUIRE(report.missing_or_corrupt.empty());
}

void FullCoverageReportsHundredPercent() {
    TempDirectory temp("bw-coverage-full");
    const std::string root = MakeValidCache(temp);
    SX_REQUIRE(BuildWarmManifest(root).ok);
    const WarmCacheCoverageReport report = ComputeWarmCacheCoverage(root);
    SX_REQUIRE(report.recorded_states == 2u);
    SX_REQUIRE(report.hit_count == 2u);
    SX_REQUIRE(report.miss_count == 0u);
    SX_REQUIRE(report.corrupt_count == 0u);
    SX_REQUIRE(report.blob_bytes > 0u);
    SX_REQUIRE(report.coverage_pct == 100.0);
    SX_REQUIRE(report.missing_or_corrupt.empty());
}

void PartialCoverageCountsMissAndCorrupt() {
    TempDirectory temp("bw-coverage-partial");
    const std::string root = MakeValidCache(temp);
    SX_REQUIRE(BuildWarmManifest(root).ok);
    // Corrupt blob A and remove blob B.
    const std::filesystem::path vs_a =
        std::filesystem::path(root) / ShaderBlobName(0x1111ull);
    SX_REQUIRE(WriteBytes(vs_a.string(), "corrupted bytes"));
    const std::filesystem::path vs_b =
        std::filesystem::path(root) / ShaderBlobName(0x2222ull);
    SX_REQUIRE(std::filesystem::remove(vs_b));

    const WarmCacheCoverageReport report = ComputeWarmCacheCoverage(root);
    SX_REQUIRE(report.recorded_states == 2u);
    SX_REQUIRE(report.hit_count == 0u);
    SX_REQUIRE(report.miss_count == 1u);
    SX_REQUIRE(report.corrupt_count == 1u);
    SX_REQUIRE(report.coverage_pct == 0.0);
    // Each corrupted/missing blob named once, deduplicated.
    SX_REQUIRE(report.missing_or_corrupt.size() == 2u);
    SX_REQUIRE(std::set<std::string>(report.missing_or_corrupt.begin(),
                                     report.missing_or_corrupt.end()).size() ==
               report.missing_or_corrupt.size());
}

void EmptyCoverage() {
    TempDirectory temp("bw-coverage-empty");
    const std::string root = temp.path();
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / "notes.txt").string(), "nothing"));
    // Build a manifest with no artifacts and no pipelines.
    SX_REQUIRE(BuildWarmManifest(root).ok);
    const WarmCacheCoverageReport report = ComputeWarmCacheCoverage(root);
    SX_REQUIRE(report.recorded_states == 0u);
    SX_REQUIRE(report.hit_count == 0u);
    SX_REQUIRE(report.miss_count == 0u);
    SX_REQUIRE(report.corrupt_count == 0u);
    SX_REQUIRE(report.coverage_pct == 0.0);
}

void JsonFormCarriesSchemaAndCounters() {
    TempDirectory temp("bw-coverage-json");
    const std::string root = MakeValidCache(temp);
    SX_REQUIRE(BuildWarmManifest(root).ok);
    const WarmCacheCoverageReport report = ComputeWarmCacheCoverage(root);
    const std::string json = FormatWarmCacheCoverageJson(report);
    SX_REQUIRE(json.find("\"schema\": \"blackwall.warm-cache-coverage/1\"") != std::string::npos);
    SX_REQUIRE(json.find("\"recorded_states\": 2") != std::string::npos);
    SX_REQUIRE(json.find("\"hit_count\": 2") != std::string::npos);
    SX_REQUIRE(json.find("\"miss_count\": 0") != std::string::npos);
    SX_REQUIRE(json.find("\"corrupt_count\": 0") != std::string::npos);
    SX_REQUIRE(json.find("\"missing_or_corrupt\": []") != std::string::npos);
    // coverage_pct must be a valid JSON number with a decimal point and no
    // trailing dot: "100.0", never "100." or "0.".
    SX_REQUIRE(json.find("\"coverage_pct\": 100.0") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Issue #654 - drawn hot set coverage against the fixture cache
// ---------------------------------------------------------------------------

std::string ReadText(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::string();
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

std::filesystem::path FixtureDirectory() {
    return std::filesystem::path(BLACKWALL_SOURCE_DIR) / "tests" / "fixtures" /
           "warm-cache";
}

// Materialises the checked-in fixture cache into `dir`: the blob table becomes
// the shader blob files the manifest names, and the manifest and hot set are
// copied beside them. The blobs are text in the fixture and only take their
// .bin names here, so no binary file is tracked.
void MaterializeFixture(const TempDirectory& temp) {
    const std::filesystem::path root(temp.path());
    const std::filesystem::path fixture = FixtureDirectory();
    const std::string blobs = ReadText(fixture / "blobs.txt");
    SX_REQUIRE(!blobs.empty());
    size_t start = 0;
    while (start < blobs.size()) {
        const size_t newline = blobs.find('\n', start);
        std::string line = newline == std::string::npos ? blobs.substr(start)
                                                        : blobs.substr(start, newline - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            const size_t space = line.find(' ');
            SX_REQUIRE(space != std::string::npos);
            const std::string name = line.substr(0, space);
            const std::string content = line.substr(space + 1);
            SX_REQUIRE(WriteBytes((root / name).string(), content));
        }
        if (newline == std::string::npos) break;
        start = newline + 1;
    }
    SX_REQUIRE(WriteBytes((root / std::string(kWarmManifestFileName)).string(),
                          ReadText(fixture / "warm-manifest.txt")));
    SX_REQUIRE(WriteBytes((root / std::string(kDrawnPipelinesFileName)).string(),
                          ReadText(fixture / "drawn-pipelines.txt")));
}

void FixtureCacheMatchesManifestAndHotsetFloor() {
    TempDirectory temp("bw-hotset-fixture");
    MaterializeFixture(temp);
    const std::string root = temp.path();
    const WarmManifestVerify verify = VerifyWarmManifest(root);
    SX_REQUIRE(verify.present);
    SX_REQUIRE(!verify.damaged);
    SX_REQUIRE(verify.expected == 8u);  // 4 artifacts + 4 pipelines
    SX_REQUIRE(verify.loaded == 8u);
    SX_REQUIRE(verify.mismatched == 0u);
    SX_REQUIRE(verify.skipped == 0u);

    const WarmCacheCoverageReport coverage = ComputeWarmCacheCoverage(root);
    SX_REQUIRE(coverage.recorded_states == 4u);
    SX_REQUIRE(coverage.hit_count == 4u);
    SX_REQUIRE(coverage.miss_count == 0u);
    SX_REQUIRE(coverage.corrupt_count == 0u);
    SX_REQUIRE(coverage.coverage_pct == 100.0);
    SX_REQUIRE(coverage.states.size() == 4u);
    std::set<uint64_t> keys;
    for (const WarmCacheStateCoverage& state : coverage.states) {
        SX_REQUIRE(state.status == WarmCacheStateStatus::kHit);
        keys.insert(state.key);
    }
    SX_REQUIRE(keys.size() == 4u);
    SX_REQUIRE(keys.count(0xa001ull) == 1u);
    SX_REQUIRE(keys.count(0xa004ull) == 1u);

    std::vector<HotsetEntry> hotset;
    uint64_t unparsed = 99;
    SX_REQUIRE(LoadDrawnHotsetFile(
        (std::filesystem::path(root) / std::string(kDrawnPipelinesFileName)).string(),
        &hotset, &unparsed));
    SX_REQUIRE(unparsed == 0u);
    SX_REQUIRE(hotset.size() == 4u);
    bool dropped_seen = false;
    for (const HotsetEntry& entry : hotset) {
        if (entry.hash == 0xa003ull) {
            SX_REQUIRE(entry.dropped_once);
            dropped_seen = true;
        } else {
            SX_REQUIRE(!entry.dropped_once);
        }
    }
    SX_REQUIRE(dropped_seen);

    // The CI floor: a regression in manifest parsing moves these numbers.
    const HotsetCoverageReport hotset_coverage = ComputeHotsetCoverage(coverage, hotset);
    SX_REQUIRE(hotset_coverage.drawn_states == 4u);
    SX_REQUIRE(hotset_coverage.covered_drawn_states == 3u);
    SX_REQUIRE(hotset_coverage.uncovered_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.absent_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.corrupt_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.missing_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.key_mismatch_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.coverage_pct == 75.0);
    SX_REQUIRE(hotset_coverage.uncovered_hashes.size() == 1u);
    SX_REQUIRE(hotset_coverage.uncovered_hashes[0] == 0xb001ull);

    const std::string standalone = FormatHotsetCoverageJson(hotset_coverage);
    SX_REQUIRE(standalone.find("\"schema\": \"blackwall.warm-cache-hotset-coverage/1\"") !=
               std::string::npos);
    SX_REQUIRE(standalone.find("\"drawn_states\": 4") != std::string::npos);
    SX_REQUIRE(standalone.find("\"covered_drawn_states\": 3") != std::string::npos);
    SX_REQUIRE(standalone.find("\"uncovered_drawn_states\": 1") != std::string::npos);
    SX_REQUIRE(standalone.find("\"key_mismatch_drawn_states\": 0") != std::string::npos);
    SX_REQUIRE(standalone.find("\"coverage_pct\": 75.0") != std::string::npos);
    SX_REQUIRE(standalone.find("\"000000000000b001\"") != std::string::npos);

    const std::string plain = FormatWarmCacheCoverageJson(coverage);
    SX_REQUIRE(plain.find("hotset_coverage") == std::string::npos);
    const std::string extended = FormatWarmCacheCoverageJson(coverage, &hotset_coverage);
    SX_REQUIRE(extended.find("\"schema\": \"blackwall.warm-cache-coverage/1\"") !=
               std::string::npos);
    SX_REQUIRE(extended.find("\"hotset_coverage\": {") != std::string::npos);
    SX_REQUIRE(extended.find("\"schema\": \"blackwall.warm-cache-hotset-coverage/1\"") !=
               std::string::npos);
    SX_REQUIRE(extended.find("\"coverage_pct\": 75.0") != std::string::npos);
}

void CorruptBlobLowersDrawnCoverage() {
    TempDirectory temp("bw-hotset-corrupt");
    MaterializeFixture(temp);
    const std::string root = temp.path();
    SX_REQUIRE(WriteBytes((std::filesystem::path(root) / ShaderBlobName(0xa001ull)).string(),
                          "corrupted bytes"));
    const WarmCacheCoverageReport coverage = ComputeWarmCacheCoverage(root);
    SX_REQUIRE(coverage.recorded_states == 4u);
    SX_REQUIRE(coverage.hit_count == 3u);
    SX_REQUIRE(coverage.corrupt_count == 1u);
    SX_REQUIRE(coverage.coverage_pct == 75.0);
    bool corrupt_state_seen = false;
    for (const WarmCacheStateCoverage& state : coverage.states) {
        if (state.key == 0xa001ull) {
            SX_REQUIRE(state.status == WarmCacheStateStatus::kCorrupt);
            corrupt_state_seen = true;
        }
    }
    SX_REQUIRE(corrupt_state_seen);

    std::vector<HotsetEntry> hotset;
    SX_REQUIRE(LoadDrawnHotsetFile(
        (std::filesystem::path(root) / std::string(kDrawnPipelinesFileName)).string(),
        &hotset, nullptr));
    const HotsetCoverageReport hotset_coverage = ComputeHotsetCoverage(coverage, hotset);
    SX_REQUIRE(hotset_coverage.drawn_states == 4u);
    SX_REQUIRE(hotset_coverage.covered_drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.uncovered_drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.corrupt_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.absent_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.missing_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.coverage_pct == 50.0);
    SX_REQUIRE(hotset_coverage.uncovered_hashes.size() == 2u);
    SX_REQUIRE(hotset_coverage.uncovered_hashes[0] == 0xa001ull);
    SX_REQUIRE(hotset_coverage.uncovered_hashes[1] == 0xb001ull);
}

void MissingBlobLowersDrawnCoverage() {
    TempDirectory temp("bw-hotset-missing");
    MaterializeFixture(temp);
    const std::string root = temp.path();
    SX_REQUIRE(std::filesystem::remove(
        std::filesystem::path(root) / ShaderBlobName(0xa002ull)));
    const WarmCacheCoverageReport coverage = ComputeWarmCacheCoverage(root);
    SX_REQUIRE(coverage.recorded_states == 4u);
    SX_REQUIRE(coverage.hit_count == 3u);
    SX_REQUIRE(coverage.miss_count == 1u);
    for (const WarmCacheStateCoverage& state : coverage.states) {
        if (state.key == 0xa002ull) SX_REQUIRE(state.status == WarmCacheStateStatus::kMiss);
    }
    std::vector<HotsetEntry> hotset;
    SX_REQUIRE(LoadDrawnHotsetFile(
        (std::filesystem::path(root) / std::string(kDrawnPipelinesFileName)).string(),
        &hotset, nullptr));
    const HotsetCoverageReport hotset_coverage = ComputeHotsetCoverage(coverage, hotset);
    SX_REQUIRE(hotset_coverage.drawn_states == 4u);
    SX_REQUIRE(hotset_coverage.covered_drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.uncovered_drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.missing_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.absent_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.coverage_pct == 50.0);
    SX_REQUIRE(hotset_coverage.uncovered_hashes.size() == 2u);
    SX_REQUIRE(hotset_coverage.uncovered_hashes[0] == 0xa002ull);
    SX_REQUIRE(hotset_coverage.uncovered_hashes[1] == 0xb001ull);
}

void AbsentHashAndDuplicatesCountAsUncoveredOnce() {
    WarmCacheCoverageReport report;
    report.recorded_states = 1u;
    report.hit_count = 1u;
    report.states.push_back(WarmCacheStateCoverage{0x1111ull, WarmCacheStateStatus::kHit});
    const std::vector<HotsetEntry> hotset = {
        HotsetEntry{0x1111ull, false}, HotsetEntry{0x2222ull, false},
        HotsetEntry{0x2222ull, true},  HotsetEntry{0x0ull, false}};
    const HotsetCoverageReport hotset_coverage = ComputeHotsetCoverage(report, hotset);
    SX_REQUIRE(hotset_coverage.drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.covered_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.uncovered_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.absent_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.coverage_pct == 50.0);
    SX_REQUIRE(hotset_coverage.uncovered_hashes.size() == 1u);
    SX_REQUIRE(hotset_coverage.uncovered_hashes[0] == 0x2222ull);

    const HotsetCoverageReport empty = ComputeHotsetCoverage(report, {});
    SX_REQUIRE(empty.drawn_states == 0u);
    SX_REQUIRE(empty.covered_drawn_states == 0u);
    SX_REQUIRE(empty.uncovered_drawn_states == 0u);
    SX_REQUIRE(empty.coverage_pct == 0.0);
    SX_REQUIRE(empty.uncovered_hashes.empty());
}

void AbsentManifestLeavesDrawnUncovered() {
    TempDirectory temp("bw-hotset-no-manifest");
    const WarmCacheCoverageReport coverage = ComputeWarmCacheCoverage(temp.path());
    const std::vector<HotsetEntry> hotset = {HotsetEntry{0x1111ull, false},
                                             HotsetEntry{0x2222ull, false}};
    const HotsetCoverageReport hotset_coverage = ComputeHotsetCoverage(coverage, hotset);
    SX_REQUIRE(hotset_coverage.drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.covered_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.uncovered_drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.absent_drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.coverage_pct == 0.0);
    SX_REQUIRE(hotset_coverage.uncovered_hashes.size() == 2u);
}

void UncoveredHashListIsBounded() {
    WarmCacheCoverageReport report;
    std::vector<HotsetEntry> hotset;
    for (uint64_t hash = 0; hash < 72u; ++hash) {
        hotset.push_back(HotsetEntry{hash == 0 ? 0xdeadull : hash, false});
    }
    // 0xdead (57005) sorts after 1..71, so the lowest 64 are 1..64.
    hotset.push_back(HotsetEntry{0x0ull, false});
    const HotsetCoverageReport bounded = ComputeHotsetCoverage(report, hotset);
    SX_REQUIRE(bounded.drawn_states == 72u);
    SX_REQUIRE(bounded.covered_drawn_states == 0u);
    SX_REQUIRE(bounded.uncovered_drawn_states == 72u);
    SX_REQUIRE(bounded.absent_drawn_states == 72u);
    SX_REQUIRE(bounded.coverage_pct == 0.0);
    SX_REQUIRE(bounded.uncovered_hashes.size() == kMaxHotsetUncoveredHashes);
    SX_REQUIRE(bounded.uncovered_hashes.front() == 1u);
    SX_REQUIRE(bounded.uncovered_hashes.back() == 64u);
    for (size_t i = 1; i < bounded.uncovered_hashes.size(); ++i) {
        SX_REQUIRE(bounded.uncovered_hashes[i - 1] < bounded.uncovered_hashes[i]);
    }
}

void DuplicateRecordsAreJudgedByBestStatus() {
    WarmCacheCoverageReport report;
    report.recorded_states = 5u;
    report.states.push_back(WarmCacheStateCoverage{0x10ull, WarmCacheStateStatus::kMiss});
    report.states.push_back(WarmCacheStateCoverage{0x10ull, WarmCacheStateStatus::kCorrupt});
    report.states.push_back(WarmCacheStateCoverage{0x20ull, WarmCacheStateStatus::kCorrupt});
    report.states.push_back(WarmCacheStateCoverage{0x20ull, WarmCacheStateStatus::kHit});
    report.states.push_back(WarmCacheStateCoverage{0x30ull, WarmCacheStateStatus::kHit});
    const std::vector<HotsetEntry> hotset = {HotsetEntry{0x10ull, false},
                                             HotsetEntry{0x20ull, false},
                                             HotsetEntry{0x30ull, false}};
    const HotsetCoverageReport hotset_coverage = ComputeHotsetCoverage(report, hotset);
    SX_REQUIRE(hotset_coverage.drawn_states == 3u);
    SX_REQUIRE(hotset_coverage.covered_drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.uncovered_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.corrupt_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.missing_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.absent_drawn_states == 0u);
    SX_REQUIRE(std::fabs(hotset_coverage.coverage_pct - 66.6666666667) < 1e-6);
    SX_REQUIRE(hotset_coverage.uncovered_hashes.size() == 1u);
    SX_REQUIRE(hotset_coverage.uncovered_hashes[0] == 0x10ull);
}

// Issue #746: a compute pipeline state recorded in the pipeline book is covered
// by the warm manifest and by the drawn hot set, one entry per distinct state.
void ComputeStateIsCoveredByTheManifestAndTheHotSet() {
    TempDirectory temp("bw-coverage-compute");
    const std::string root = temp.path();
    const std::vector<uint8_t> shader_a = {'c', 's', '-', 'b', 'y', 't', 'e', 's'};
    const std::vector<uint8_t> shader_b = {'c', 's', '-', 'b', 'y', 't', 'e', 's', '2'};
    const uint64_t digest_a = blackwall::HashShaderBytes(shader_a.data(), shader_a.size());
    const uint64_t digest_b = blackwall::HashShaderBytes(shader_b.data(), shader_b.size());
    SX_REQUIRE(RecordComputePipelineBookEntry(root, 0xc001ull, shader_a, digest_a, 512u, 0xfeedull));
    // The same state recorded again is not appended twice.
    SX_REQUIRE(
        !RecordComputePipelineBookEntry(root, 0xc001ull, shader_a, digest_a, 512u, 0xfeedull));
    SX_REQUIRE(RecordComputePipelineBookEntry(root, 0xc002ull, shader_b, digest_b, 768u, 0xfeedull));
    SX_REQUIRE(
        !RecordComputePipelineBookEntry(root, 0xc001ull, shader_a, digest_a, 512u, 0xfeedull));

    const std::string book_path =
        (std::filesystem::path(root) / std::string(kPipelineBookFileName)).string();
    const std::vector<PipelineBookEntry> book = ReadPipelineBook(book_path);
    SX_REQUIRE(book.size() == 2u);
    for (const PipelineBookEntry& entry : book) {
        SX_REQUIRE(entry.kind == "compute");
        SX_REQUIRE(entry.vs_blob.empty() && entry.ps_blob.empty());
        SX_REQUIRE(!entry.cs_blob.empty());
        SX_REQUIRE(entry.cs_digest != 0u);
        SX_REQUIRE(entry.root_signature_digest == 0xfeedull);
        SX_REQUIRE(std::filesystem::exists(std::filesystem::path(root) / entry.cs_blob));
    }
    SX_REQUIRE(book[0].key == 0xc001ull && book[0].shader_bytes == 512u);
    SX_REQUIRE(book[1].key == 0xc002ull && book[1].shader_bytes == 768u);

    SX_REQUIRE(BuildWarmManifest(root).ok);
    const WarmCacheCoverageReport coverage = ComputeWarmCacheCoverage(root);
    SX_REQUIRE(coverage.recorded_states == 2u);
    SX_REQUIRE(coverage.hit_count == 2u);
    SX_REQUIRE(coverage.miss_count == 0u);
    SX_REQUIRE(coverage.coverage_pct == 100.0);

    // A dispatch bind's digest in the drawn hot set is counted against the
    // compute state's manifest record.
    DrawnPsoHotset hotset;
    hotset.RecordComputeDispatch(0xc001ull, 0xc001ull);
    SX_REQUIRE(hotset.DrainIntoHotset().size() == 1u);
    SX_REQUIRE(hotset.IsHot(0xc001ull));
    SX_REQUIRE(hotset.ManifestKey(0xc001ull) == 0xc001ull);
    const std::vector<HotsetEntry> drawn = {HotsetEntry{0xc001ull, false, 0xc001ull}};
    const HotsetCoverageReport hotset_coverage = ComputeHotsetCoverage(coverage, drawn);
    SX_REQUIRE(hotset_coverage.drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.covered_drawn_states == 1u);
    SX_REQUIRE(hotset_coverage.uncovered_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.coverage_pct == 100.0);

    // A compute state whose blob is gone is a miss in both coverages.
    SX_REQUIRE(std::filesystem::remove(std::filesystem::path(root) / book[1].cs_blob));
    const WarmCacheCoverageReport missed = ComputeWarmCacheCoverage(root);
    SX_REQUIRE(missed.recorded_states == 2u);
    SX_REQUIRE(missed.hit_count == 1u);
    SX_REQUIRE(missed.miss_count == 1u);
    const std::vector<HotsetEntry> drawn_missing = {HotsetEntry{0xc002ull, false}};
    const HotsetCoverageReport missing_coverage = ComputeHotsetCoverage(missed, drawn_missing);
    SX_REQUIRE(missing_coverage.missing_drawn_states == 1u);
    SX_REQUIRE(missing_coverage.covered_drawn_states == 0u);
}

// Issue #746: a graphics book line is the line it always was, with no compute
// members, so an older reader keeps reading every graphics entry.
void GraphicsBookLineCarriesNoComputeSlot() {
    TempDirectory temp("bw-coverage-graphics-line");
    const std::string path =
        (std::filesystem::path(temp.path()) / std::string(kPipelineBookFileName)).string();
    PipelineBookEntry entry;
    entry.key = 0x6a11ull;
    entry.kind = "graphics";
    entry.vs_digest = 0x51ull;
    entry.ps_digest = 0x52ull;
    entry.vs_blob = ShaderBlobName(0x51ull);
    entry.ps_blob = ShaderBlobName(0x52ull);
    SX_REQUIRE(AppendPipelineBook(path, entry));
    std::ifstream in(path, std::ios::binary);
    const std::string line((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    SX_REQUIRE(line.find("\"kind\":\"graphics\"") != std::string::npos);
    SX_REQUIRE(line.find("\",\"cs\":") == std::string::npos);
    SX_REQUIRE(line.find("cs_blob") == std::string::npos);
    const std::vector<PipelineBookEntry> book = ReadPipelineBook(path);
    SX_REQUIRE(book.size() == 1u);
    SX_REQUIRE(book[0].cs_digest == 0u && book[0].cs_blob.empty());
}

void HotsetFileReaderCountsUnparsedLines() {
    TempDirectory temp("bw-hotset-reader");
    const std::string path =
        (std::filesystem::path(temp.path()) / "drawn-pipelines.txt").string();
    SX_REQUIRE(!LoadDrawnHotsetFile(path, nullptr, nullptr));
    SX_REQUIRE(WriteBytes(path,
                          "# comment\n"
                          "\n"
                          "0000000000001234\n"
                          "0000000000005678 dropped\n"
                          "0000000000009abc manifest 0000000000001234\n"
                          "000000000000def0 dropped manifest 0000000000001234\n"
                          "0000000000001234\n"
                          "not-a-hash\n"
                          "0000000000000000\n"
                          "0000000000007777 manifest 0000000000000000\n"
                          "0000000000007777 manifest\n"
                          "0000000000007777 extra\n"));
    std::vector<HotsetEntry> entries;
    uint64_t unparsed = 0;
    SX_REQUIRE(LoadDrawnHotsetFile(path, &entries, &unparsed));
    SX_REQUIRE(entries.size() == 4u);
    SX_REQUIRE(entries[0].hash == 0x1234ull);
    SX_REQUIRE(!entries[0].dropped_once);
    SX_REQUIRE(entries[0].manifest_key == 0u);
    SX_REQUIRE(entries[1].hash == 0x5678ull);
    SX_REQUIRE(entries[1].dropped_once);
    SX_REQUIRE(entries[1].manifest_key == 0u);
    SX_REQUIRE(entries[2].hash == 0x9abcull);
    SX_REQUIRE(!entries[2].dropped_once);
    SX_REQUIRE(entries[2].manifest_key == 0x1234ull);
    SX_REQUIRE(entries[3].hash == 0xdef0ull);
    SX_REQUIRE(entries[3].dropped_once);
    SX_REQUIRE(entries[3].manifest_key == 0x1234ull);
    SX_REQUIRE(unparsed == 5u);
    SX_REQUIRE(!LoadDrawnHotsetFile(std::string(), &entries, &unparsed));
}

// ---------------------------------------------------------------------------
// Issue #852 - manifest pipeline key beside the draw-time digest
// ---------------------------------------------------------------------------

void MismatchFixtureMatchesOnManifestKeyAndCountsMismatch() {
    TempDirectory temp("bw-hotset-mismatch-fixture");
    MaterializeFixture(temp);
    const std::filesystem::path root(temp.path());
    SX_REQUIRE(WriteBytes((root / std::string(kDrawnPipelinesFileName)).string(),
                          ReadText(FixtureDirectory() / "drawn-pipelines-mismatch.txt")));

    std::vector<HotsetEntry> hotset;
    uint64_t unparsed = 99;
    SX_REQUIRE(LoadDrawnHotsetFile(
        (root / std::string(kDrawnPipelinesFileName)).string(), &hotset, &unparsed));
    SX_REQUIRE(unparsed == 0u);
    SX_REQUIRE(hotset.size() == 3u);
    SX_REQUIRE(hotset[0].hash == 0xc001ull);
    SX_REQUIRE(!hotset[0].dropped_once);
    SX_REQUIRE(hotset[0].manifest_key == 0xa001ull);
    SX_REQUIRE(hotset[1].hash == 0xc002ull);
    SX_REQUIRE(hotset[1].dropped_once);
    SX_REQUIRE(hotset[1].manifest_key == 0xa002ull);
    SX_REQUIRE(hotset[2].hash == 0xa003ull);
    SX_REQUIRE(hotset[2].manifest_key == 0u);

    const WarmCacheCoverageReport coverage = ComputeWarmCacheCoverage(root.string());
    SX_REQUIRE(coverage.recorded_states == 4u);
    SX_REQUIRE(coverage.hit_count == 4u);
    const HotsetCoverageReport hotset_coverage = ComputeHotsetCoverage(coverage, hotset);
    // Every drawn state is covered: two only through their manifest key (their
    // draw-time digest is absent from the manifest) and one by its own hash.
    SX_REQUIRE(hotset_coverage.drawn_states == 3u);
    SX_REQUIRE(hotset_coverage.covered_drawn_states == 3u);
    SX_REQUIRE(hotset_coverage.uncovered_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.absent_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.corrupt_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.missing_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.key_mismatch_drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.coverage_pct == 100.0);
    SX_REQUIRE(hotset_coverage.uncovered_hashes.empty());

    const std::string json = FormatHotsetCoverageJson(hotset_coverage);
    SX_REQUIRE(json.find("\"key_mismatch_drawn_states\": 2") != std::string::npos);
    const std::string extended = FormatWarmCacheCoverageJson(coverage, &hotset_coverage);
    SX_REQUIRE(extended.find("\"key_mismatch_drawn_states\": 2") != std::string::npos);
}

void KeyMismatchMatchesOnEitherIdentity() {
    WarmCacheCoverageReport report;
    report.recorded_states = 3u;
    report.states.push_back(WarmCacheStateCoverage{0x1111ull, WarmCacheStateStatus::kHit});
    report.states.push_back(WarmCacheStateCoverage{0x2222ull, WarmCacheStateStatus::kCorrupt});
    report.states.push_back(WarmCacheStateCoverage{0x3333ull, WarmCacheStateStatus::kHit});
    const std::vector<HotsetEntry> hotset = {
        // Manifest key is a hit, the draw-time digest is absent: covered.
        HotsetEntry{0x9001ull, false, 0x3333ull},
        // The draw-time digest is a hit, the manifest key is absent: covered.
        HotsetEntry{0x1111ull, false, 0x9002ull},
        // Corrupt draw-time record, hit manifest record: judged by the best.
        HotsetEntry{0x2222ull, false, 0x3333ull},
        // Equal keys are one identity and not a mismatch.
        HotsetEntry{0x3333ull, false, 0x3333ull},
        // Neither identity is a record: absent, and still a mismatch.
        HotsetEntry{0x9003ull, false, 0x9004ull},
        // An old single-hash line: absent, and not a mismatch.
        HotsetEntry{0x4444ull, false},
    };
    const HotsetCoverageReport hotset_coverage = ComputeHotsetCoverage(report, hotset);
    SX_REQUIRE(hotset_coverage.drawn_states == 6u);
    SX_REQUIRE(hotset_coverage.covered_drawn_states == 4u);
    SX_REQUIRE(hotset_coverage.uncovered_drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.absent_drawn_states == 2u);
    SX_REQUIRE(hotset_coverage.corrupt_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.missing_drawn_states == 0u);
    SX_REQUIRE(hotset_coverage.key_mismatch_drawn_states == 4u);
    SX_REQUIRE(std::fabs(hotset_coverage.coverage_pct - 66.6666666667) < 1e-6);
    SX_REQUIRE(hotset_coverage.uncovered_hashes.size() == 2u);
    SX_REQUIRE(hotset_coverage.uncovered_hashes[0] == 0x4444ull);
    SX_REQUIRE(hotset_coverage.uncovered_hashes[1] == 0x9003ull);
}

}  // namespace

int main() {
    NoManifestReportsZeroCoverage();
    FullCoverageReportsHundredPercent();
    PartialCoverageCountsMissAndCorrupt();
    EmptyCoverage();
    JsonFormCarriesSchemaAndCounters();
    FixtureCacheMatchesManifestAndHotsetFloor();
    CorruptBlobLowersDrawnCoverage();
    MissingBlobLowersDrawnCoverage();
    AbsentHashAndDuplicatesCountAsUncoveredOnce();
    AbsentManifestLeavesDrawnUncovered();
    UncoveredHashListIsBounded();
    DuplicateRecordsAreJudgedByBestStatus();
    ComputeStateIsCoveredByTheManifestAndTheHotSet();
    GraphicsBookLineCarriesNoComputeSlot();
    HotsetFileReaderCountsUnparsedLines();
    MismatchFixtureMatchesOnManifestKeyAndCountsMismatch();
    KeyMismatchMatchesOnEitherIdentity();
    std::cout << "[test_warm_cache_coverage] all checks passed\n";
    return 0;
}
