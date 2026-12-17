// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #532 - the warm pipeline manifest and its verify mode.
//
// A run that records a pipeline book leaves a set of cache files beside it:
// the console shader blobs the shim wrote (`shader-<hex>.bin`), the per-state
// driver blobs the PSO cache wrote (`psoblob-<hex>.bin`) and the lifted DXIL
// entries the lift cache wrote (`<hex>.dxilcache`). The manifest is a single
// versioned text file that lists each of those artifacts by Blackwall's own
// identity and a content digest, and each pipeline the book records by its
// identity and a digest over the record and the artifacts it names.
//
// The manifest is built only from names Blackwall itself writes. A file in
// the cache directory that does not carry one of those names is left alone:
// it is never listed, never hashed into an entry and never removed. Verify
// checks every entry and reports missing or mismatched items; it deletes
// nothing, owned or not. A manifest whose header or body digest does not
// hold is damaged and nothing in it is trusted.
//
// The digest is a 64-bit FNV-1a content digest, the same shape the rest of
// the cache uses. It detects truncation, edits and stale cache files; it is
// not a signature and makes no security claim.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace blackwall::gpu {

// The manifest file name and the version line it opens with.
inline constexpr std::string_view kWarmManifestFileName = "warm-manifest.txt";
inline constexpr std::string_view kWarmManifestHeader = "# Blackwall warm pipeline manifest v1";

// FNV-1a 64-bit over `size` bytes. A null pointer with a zero size is the
// empty digest.
uint64_t WarmManifestDigest64(const void* data, size_t size);
// The digest over a manifest body exactly as it sits between the header and
// the `# end <digest>` trailer.
uint64_t WarmManifestBodyDigest(std::string_view body);

// True only for a cache artifact name Blackwall itself writes: a console
// shader blob, a per-state driver blob or a lifted DXIL entry.
bool IsBlackwallWarmArtifactName(std::string_view name);
// True for an artifact name or one of Blackwall's own cache bookkeeping files
// (the book, the journal and the manifest).
bool IsBlackwallWarmFileName(std::string_view name);

struct WarmManifestBuildResult {
    bool ok = false;
    // Pipeline records and artifact records written to the manifest.
    uint64_t pipelines = 0;
    uint64_t artifacts = 0;
    // Foreign files in the directory that were ignored, and book entries that
    // named a blob the manifest will not cover (unowned or absent).
    uint64_t ignored_foreign = 0;
    uint64_t skipped_entries = 0;
    std::string path;
};

// Builds (or rebuilds) the manifest for `directory` and writes it atomically.
// Only files in the directory, and only names Blackwall itself writes, are
// considered. A missing or non-directory path is a failed build.
WarmManifestBuildResult BuildWarmManifest(const std::string& directory);

// What verifying one manifest found. For a manifest that is present and not
// damaged, `expected == loaded + mismatched + skipped`.
struct WarmManifestVerify {
    bool present = false;
    // The header, the trailer or the body digest did not hold: no entry was
    // trusted and `expected` stays zero.
    bool damaged = false;
    uint64_t expected = 0;    // entries the manifest lists
    uint64_t loaded = 0;      // entries whose file and digest hold
    uint64_t mismatched = 0;  // entries whose content differs, or an unowned name
    uint64_t skipped = 0;     // entries whose file is missing
};

// Checks every entry of `directory`'s manifest. Never deletes or rewrites any
// file, and never opens a file whose name is not a Blackwall cache artifact.
WarmManifestVerify VerifyWarmManifest(const std::string& directory);

// The one warm-start summary line (below) and the strict prepare summary.
std::string DescribeWarmManifestVerify(const WarmManifestVerify& summary);
std::string DescribeWarmStartManifestLine(const WarmManifestVerify& summary);

// ---------------------------------------------------------------------------
// Issue #584 - warm cache coverage report
// ---------------------------------------------------------------------------
//
// The coverage of one warm cache directory: how many of the pipeline states the
// manifest records are backed by cache blobs that are present and valid, how
// many are missing, how many are corrupt, and the total bytes of the valid
// blobs. It is produced from `VerifyWarmManifest` plus a second pass over the
// manifest's own entries, so a missing or corrupt blob is counted and reported
// but never aborts the computation. The schema is `blackwall.warm-cache-coverage/1`.

struct WarmCacheCoverageReport {
    // The schema this report is written under, emitted by
    // FormatWarmCacheCoverageJson.
    static constexpr std::string_view kSchema = "blackwall.warm-cache-coverage/1";
    std::string schema = std::string(kSchema);
    // Pipeline records the manifest lists (the recorded states).
    uint64_t recorded_states = 0;
    // States whose named blobs are all present and valid.
    uint64_t hit_count = 0;
    // States with at least one named blob missing from the cache.
    uint64_t miss_count = 0;
    // States with at least one named blob present but failing its digest,
    // size, identity or kind check (and no missing blob).
    uint64_t corrupt_count = 0;
    // Total bytes of the artifacts that passed their digest check.
    uint64_t blob_bytes = 0;
    // hit_count / recorded_states as a percentage, zero when nothing was
    // recorded.
    double coverage_pct = 0.0;
    // The artifact names that are missing or corrupt, deduplicated.
    std::vector<std::string> missing_or_corrupt;
};

// Walks `directory`'s warm manifest and returns its coverage. A missing,
// unreadable or damaged manifest yields a zeroed report rather than failing;
// missing and corrupt blobs are counted and named, never fatal.
WarmCacheCoverageReport ComputeWarmCacheCoverage(const std::string& directory);

// Renders `report` as one pretty-printed JSON document, one member per line,
// suitable for embedding in a title report or writing beside the cache.
std::string FormatWarmCacheCoverageJson(const WarmCacheCoverageReport& report);

// ---------------------------------------------------------------------------
// Cache relevance of every runner switch
// ---------------------------------------------------------------------------
//
// Every `BLACKWALL_*` switch in the runner switch table of docs/ENV_SWITCHES.md
// is classified once here. A cache-affecting switch changes the identity or
// the cached bytes of a pipeline or shader (it selects the backend, the device
// class facts, a translator option folded into the lift key, or an override or
// fallback source). A runtime-only switch changes logging, pacing, memory
// policy or a path, and leaves the cache identity unchanged.
enum class WarmEnvCacheClass : uint8_t {
    kRuntimeOnly,
    kCacheAffecting,
};

struct WarmEnvSwitchClass {
    const char* name;
    WarmEnvCacheClass cache_class;
};

// The classification list, in the order docs/ENV_SWITCHES.md lists the
// switches. tests/test_i532_warm_manifest keeps it in sync with that table.
const std::vector<WarmEnvSwitchClass>& WarmEnvSwitchClassifications();
bool IsCacheAffectingEnvSwitch(std::string_view name);

}  // namespace blackwall::gpu
