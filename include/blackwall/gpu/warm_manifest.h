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
