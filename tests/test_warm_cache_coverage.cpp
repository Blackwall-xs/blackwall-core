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
//  * the JSON form carries the schema, all counters and the name list.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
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

}  // namespace

int main() {
    NoManifestReportsZeroCoverage();
    FullCoverageReportsHundredPercent();
    PartialCoverageCountsMissAndCorrupt();
    EmptyCoverage();
    JsonFormCarriesSchemaAndCounters();
    std::cout << "[test_warm_cache_coverage] all checks passed\n";
    return 0;
}
