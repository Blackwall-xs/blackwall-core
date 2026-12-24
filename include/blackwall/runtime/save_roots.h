// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Durable per-user save and persistent local storage roots (issue #623).
//
// Save containers and the persistent local storage (PLS) area used to live
// under the temp folder, keyed only by the title configuration id, and the PLS
// space query answered fixed constants. This module owns the root layout, the
// one-time copy-on-open migration from the legacy temp location and the bounded
// filesystem space figures the shim reports.
//
// Layout:
//   saves (default): %LOCALAPPDATA%\Blackwall\saves\<user-id>\<configuration-id>
//   pls   (default): %LOCALAPPDATA%\Blackwall\pls\<user-id>
//   saves (BLACKWALL_SAVE_ROOT set): <root>\<configuration-id>
//   pls   (BLACKWALL_SAVE_ROOT set): <root>\pls
//
// The user id is the signed-in user's XUID formatted as 16 lowercase hex
// digits. The legacy trees are %TEMP%\blackwall_saves\<configuration-id> and
// %TEMP%\blackwall_pls. Migration only copies, never deletes the legacy tree,
// and leaves a marker file beside the destination (<destination>.blackwall-migrated)
// so a second open copies nothing and the title-visible folder stays clean.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace blackwall {

inline constexpr uint64_t kDefaultSaveUserXuid = 0x00090000005CA001ull;
inline constexpr uint64_t kDefaultSaveQuotaBytes = 256ull * 1024ull * 1024ull;

// Staging files an interrupted save update leaves behind. They are not blobs,
// are never enumerated and never count against the quota or the PLS figures.
inline constexpr const char* kSaveStagingMarker = ".bwsave-tmp";
// Suffix of the one-time migration marker, written beside the destination root.
inline constexpr const char* kSaveMigrationMarkerSuffix = ".blackwall-migrated";

// Upper bound on directory entries one space measurement walks. A tree larger
// than this is reported as a failure rather than as a partial total.
inline constexpr size_t kSaveWalkEntryCap = 65536;

// 16 lowercase hex digits of the user's id.
std::string SaveUserKey(uint64_t xuid);

// Same character policy the save shim has always applied to a configuration id
// or container name: [A-Za-z0-9_.-] kept, anything else becomes '_', and an
// empty result becomes "default".
std::string SanitizeSaveName(const std::string& raw);

// True for a name the save shim reserves as metadata: a staging file.
bool IsSaveMetadataName(const std::string& name);

// Environment roots as the shims read them.
// `EnvSaveRoot` is empty when BLACKWALL_SAVE_ROOT is unset or empty.
std::filesystem::path EnvSaveRoot();
std::filesystem::path LocalAppDataRoot();
std::filesystem::path TempRoot();

// Root of one provider's save containers. When `env_root` is non-empty the old
// layout is kept: <env_root>/<configuration-id>. Otherwise the default per-user
// root is answered.
std::filesystem::path ResolveSaveRoot(const std::string& configuration_id, uint64_t xuid,
                                      const std::filesystem::path& env_root);

// Root of the persistent local storage area. When `env_root` is non-empty the
// old layout is kept: <env_root>/pls.
std::filesystem::path ResolvePlsRoot(uint64_t xuid, const std::filesystem::path& env_root);

// Legacy temp roots the migration copies from.
std::filesystem::path ResolveLegacySaveRoot(const std::string& configuration_id);
std::filesystem::path ResolveLegacyPlsRoot();

enum class MigrationOutcome {
    kNoLegacyTree,       // nothing to copy; no marker written
    kAlreadyMigrated,    // marker present; nothing copied
    kCopied,             // legacy tree copied and marker written
    kFailed,             // a copy or the marker could not be written
};

// Copies `legacy` into `destination` once. Regular files only, missing
// destination files only, metadata names skipped, the legacy tree left
// untouched. The marker file is written only when the pass completed, so a
// failed pass retries on the next open.
MigrationOutcome MigrateLegacyRootOnce(const std::filesystem::path& legacy,
                                       const std::filesystem::path& destination);

// Sums the regular file bytes under `dir`, skipping metadata names. A symlink
// is not followed: its contents are skipped and the walk continues. Reparse
// points are not checked beyond the symlink status. Returns false when the
// walk fails or visits more than `max_entries` entries; never returns a
// partial total.
bool MeasureDirectoryBytesBounded(const std::filesystem::path& dir, uint64_t* out_bytes,
                                  size_t max_entries = kSaveWalkEntryCap);

// Figures of the host volume that backs `path`.
struct VolumeSpace {
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;           // total free bytes on the volume
    uint64_t available_free_bytes = 0; // free bytes available to the caller
};

// Returns false when the host refuses the query.
bool QueryVolumeSpace(const std::filesystem::path& path, VolumeSpace* out);

struct SaveSpaceFigures {
    uint64_t used_bytes = 0;
    uint64_t quota_bytes = 0;
    // min(quota_bytes - used_bytes, host volume available free bytes), clamped
    // at zero. The volume bound applies when volume_known is true.
    uint64_t remaining_bytes = 0;
    bool volume_bounded = false;
};

// Computes the remaining save quota from the filesystem. `available_free_bytes`
// is the host figure recorded when the provider opened (cached per open);
// `volume_known` false leaves the answer on the configured quota alone.
bool ComputeSaveSpace(const std::filesystem::path& root_dir, uint64_t quota_bytes,
                      uint64_t available_free_bytes, bool volume_known,
                      SaveSpaceFigures* out);

struct PlsSpaceFigures {
    uint64_t used_bytes = 0;
    uint64_t available_free_bytes = 0;
    uint64_t total_free_bytes = 0;
    uint64_t total_bytes = 0;
};

// Measures the PLS folder and the host volume that backs it.
bool ComputePlsSpace(const std::filesystem::path& pls_root, PlsSpaceFigures* out);

// Issue #1151: Win32 file write redirection into the per-user save root.
//
// The switch BLACKWALL_WIN32_WRITE_SAVE_ROOT (exact `1`) arms the redirection;
// any other value or unset leaves every open unchanged and moves no counter.
// With the switch on, a title write open (an access mask with a write bit, or
// a disposition that creates or overwrites) whose translated host path falls
// under the published package root BLACKWALL_PACKAGE_ROOT is redirected to the
// per-user save root of the configured user (BLACKWALL_USER_XUID, the default
// signed-in user when unset) under the configuration id BLACKWALL_TITLE_ID
// (sanitized, `win32` when unset). The redirected path keeps the tail below the
// package root. A read of an existing save is not a write open and keeps the
// current translation. A write path under the package root is refused (open
// unchanged, io_refused counted) when its tail is malformed or when the save
// destination directory cannot be created.
enum class Win32WriteRoute {
    kUnchanged,   // switch off, or the path is not a write open under the package root
    kRedirected,  // open the redirected path instead
    kRefused,     // a title write under the package root that was not redirected
};

// Decides one Win32 write open. `host_path` is the translated host path of the
// title's open. On kRedirected, `out_path` receives the host path under the
// per-user save root and `out_name` the `/`-separated path below that root.
Win32WriteRoute RouteWin32WriteOpen(const std::wstring& host_path, uint64_t xuid,
                                    const std::string& configuration_id,
                                    std::wstring* out_path, std::string* out_name);

// True for an access mask that includes a write or append bit.
bool Win32AccessWrites(uint32_t access);

// True for a creation disposition that creates or overwrites (CREATE_NEW,
// CREATE_ALWAYS, OPEN_ALWAYS, TRUNCATE_EXISTING).
bool Win32DispositionWrites(uint32_t disposition);

// The configured save user id: BLACKWALL_USER_XUID (plain decimal or 0x hex)
// when set and non-zero, else kDefaultSaveUserXuid.
uint64_t ConfiguredSaveUserXuid();

// The configuration id for the Win32 write save root: the sanitized
// BLACKWALL_TITLE_ID value, or `win32` when unset or empty.
std::string Win32WriteConfigurationId();

}  // namespace blackwall