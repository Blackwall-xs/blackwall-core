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

#include "blackwall/gpu/drawn_pso_hotset.h"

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
// shader blob, a per-state driver blob, a sharded packfile shard or a lifted
// DXIL entry.
bool IsBlackwallWarmArtifactName(std::string_view name);
// True for an artifact name or one of Blackwall's own cache bookkeeping files
// (the book, the journal, the faulted-pipeline list and the manifest).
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

// One recorded pipeline state's own validity, the judgement the coverage
// counts are made from. `key` is the manifest's pipeline key, the same
// identity a drawn hot set records.
enum class WarmCacheStateStatus : uint8_t {
    kHit,      // every named blob is present and valid and the pipeline digest holds
    kMiss,     // at least one named blob is missing from the cache
    kCorrupt,  // otherwise: a blob failed its check or the pipeline digest differs
};

struct WarmCacheStateCoverage {
    uint64_t key = 0;
    WarmCacheStateStatus status = WarmCacheStateStatus::kMiss;
};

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
    // Issue #654: one entry per pipeline record, in manifest order, carrying
    // the per-state validity that hit_count, miss_count and corrupt_count are
    // counted from. Duplicate keys keep each record's own line.
    std::vector<WarmCacheStateCoverage> states;
};

// Walks `directory`'s warm manifest and returns its coverage. A missing,
// unreadable or damaged manifest yields a zeroed report rather than failing;
// missing and corrupt blobs are counted and named, never fatal.
WarmCacheCoverageReport ComputeWarmCacheCoverage(const std::string& directory);

struct HotsetCoverageReport;

// Renders `report` as one pretty-printed JSON document, one member per line,
// suitable for embedding in a title report or writing beside the cache. When
// `hotset_coverage` is non-null the document carries one extra member,
// `hotset_coverage`, an additive extension of the same schema; its absence
// means no hot set was measured.
std::string FormatWarmCacheCoverageJson(const WarmCacheCoverageReport& report,
                                        const HotsetCoverageReport* hotset_coverage = nullptr);

// ---------------------------------------------------------------------------
// Issue #654 - drawn hot set coverage
// ---------------------------------------------------------------------------

// The bounded uncovered-hash list keeps at most this many hashes, the lowest
// ones first, so a large hot set cannot grow the report without limit.
inline constexpr size_t kMaxHotsetUncoveredHashes = 64;

// The report answers the warm-start question the manifest coverage alone cannot:
// are the states the last run actually drew with backed by valid blobs? Every
// drawn state is looked up against the per-state validity `report` already
// computed, on either identity the hot set line carries: the draw-time state
// digest and the manifest pipeline key (issue #852). A state matched on
// neither identity is absent from the manifest, and one whose two keys differ
// raises the key-mismatch count. The schema is
// `blackwall.warm-cache-hotset-coverage/1`.
struct HotsetCoverageReport {
    static constexpr std::string_view kSchema =
        "blackwall.warm-cache-hotset-coverage/1";
    std::string schema = std::string(kSchema);
    // Distinct non-zero hashes in the hot set. Duplicate lines count once and a
    // zero hash is not a state.
    uint64_t drawn_states = 0;
    // Drawn states backed by a recorded state whose validity is a hit.
    uint64_t covered_drawn_states = 0;
    // drawn_states - covered_drawn_states.
    uint64_t uncovered_drawn_states = 0;
    // The uncovered drawn states split by why they are uncovered: the hash is
    // absent from the manifest, the recorded state is corrupt, or the recorded
    // state is missing a blob. A hash with several manifest records is judged
    // by its best record (hit over corrupt over miss).
    uint64_t absent_drawn_states = 0;
    uint64_t corrupt_drawn_states = 0;
    uint64_t missing_drawn_states = 0;
    // Issue #852: drawn states whose line carried both a draw-time digest and
    // a manifest pipeline key and the two differ. The state is still judged on
    // both identities, so a state the draw-time digest alone would have
    // reported absent is covered when its manifest pipeline key is a hit.
    uint64_t key_mismatch_drawn_states = 0;
    // covered_drawn_states / drawn_states as a percentage, zero when no state
    // was drawn.
    double coverage_pct = 0.0;
    // Up to kMaxHotsetUncoveredHashes uncovered hashes, ascending.
    std::vector<uint64_t> uncovered_hashes;
};

// Pure: walks `hotset` against the per-state validity in `report` and answers
// the drawn coverage, matching each drawn state on its draw-time digest or on
// its manifest pipeline key. The hot set is a record, not a contract:
// duplicate hashes collapse and a zero hash is ignored.
HotsetCoverageReport ComputeHotsetCoverage(const WarmCacheCoverageReport& report,
                                           const std::vector<HotsetEntry>& hotset);

// Renders the hot set coverage as one pretty-printed JSON document under its
// own schema. uncovered_hashes entries are sixteen lower-case hex digits.
std::string FormatHotsetCoverageJson(const HotsetCoverageReport& report);

// ---------------------------------------------------------------------------
// Issue #577 - bounded read-ahead plan for the recorded per-state blobs
// ---------------------------------------------------------------------------
//
// The read-ahead prefetch of the per-state blob cache takes its work list from
// the warm manifest: the `b psoblob` lines, in manifest order, bounded by a byte
// budget (the recorded file sizes) and an optional entry count. Nothing is read
// here; the plan only names what the cache may read ahead. A missing or damaged
// manifest selects nothing and says so, never failing.

// One recorded per-state blob entry of a warm manifest.
struct WarmPsoBlobRecord {
    std::string name;    // psoblob-<16 hex>.bin
    uint64_t key = 0;    // the identity parsed from the name
    uint64_t size = 0;   // the recorded file size in bytes
    uint64_t digest = 0; // the recorded content digest
};

struct WarmPsoBlobPrefetchPlan {
    bool manifest_present = false;
    // The header, trailer or body digest did not hold: nothing is selected.
    bool manifest_damaged = false;
    // `b psoblob` entries the manifest lists.
    uint64_t listed = 0;
    // Entries selected for read-ahead, and their recorded total bytes.
    uint64_t selected = 0;
    uint64_t selected_bytes = 0;
    // Listed entries left out because the byte budget or the entry bound filled.
    uint64_t left_out = 0;
    std::vector<WarmPsoBlobRecord> entries;
};

// Reads `directory`'s warm manifest and selects its per-state blob entries in
// manifest order: each entry is taken while the running recorded size stays
// within `max_bytes` and, when `max_entries` is non-zero, fewer than
// `max_entries` entries are already selected. `max_bytes` zero selects nothing.
WarmPsoBlobPrefetchPlan PlanWarmPsoBlobPrefetch(const std::string& directory,
                                                uint64_t max_bytes,
                                                uint64_t max_entries = 0);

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

// ---------------------------------------------------------------------------
// Issue #753 - the warm cache identity and the faulted-pipeline list beside it
// ---------------------------------------------------------------------------
//
// The warm cache identity is one digest over the fixed identity format string
// and the name and current environment value of every cache-affecting switch
// in WarmEnvSwitchClassifications, in table order. A run whose cache-affecting
// switches read the same values has the same digest; any change produces
// another digest. The faulted-pipeline list lives beside the warm manifest and
// the pipeline book and is dropped when its recorded identity differs.
uint64_t WarmCacheIdentity();
// The faulted-pipeline list path inside `directory`, or empty when the
// directory is empty.
std::string WarmCacheFaultedListPath(const std::string& directory);
// Issue #1229: the refusal journal path inside `directory`, or empty when the
// directory is empty. The journal is an additive bookkeeping file beside the
// warm book and manifest; a directory without one reads as it did before.
std::string WarmCacheRefusalJournalPath(const std::string& directory);

// ---------------------------------------------------------------------------
// Issue #841 - the synthetic shader blob set the Stage 4 bench drives
// ---------------------------------------------------------------------------
//
// The bench's shader and PSO cache counters are measured over a fixed set of
// synthetic shader blobs, never a title's bytes and never a binary file: the
// same four generic blob identities and short contents as the checked-in
// warm-cache fixture table (tests/fixtures/warm-cache/blobs.txt), carried here
// so the bench binary does not depend on the test tree. Every blob is a name,
// a 64-bit identity parsed from that name and a small byte string.
struct SyntheticShaderBlob {
    uint64_t key = 0;
    std::string name;
    std::string bytes;
};

// The fixed four-blob set, in ascending key order.
const std::vector<SyntheticShaderBlob>& SyntheticShaderBlobSet();

}  // namespace blackwall::gpu
