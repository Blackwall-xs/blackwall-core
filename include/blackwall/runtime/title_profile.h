// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "blackwall/core/config.h"
#include "blackwall/core/status.h"

namespace blackwall {

// Issue #588: the title profile schema version. The file carries an optional
// integer `version` key. Version 1 is current; version 0 is the legacy
// unversioned file (and the explicit `"version": 0`) and stays accepted.
// Both accepted versions are validated against the version 1 key set, so an
// older accepted file takes the same key precedence as a version 1 file:
// explicit CLI flag > process environment > profile key > default. Any other
// version is refused with the version and the accepted range named.
inline constexpr int kTitleProfileMinVersion = 0;
inline constexpr int kTitleProfileVersion = 1;

// Issue #860: the title profile document tag. A profile file carries the
// integer `version` key instead of the shared `schema` string member, so the
// tag names the version 1 document shape in docs/SCHEMAS.md section 10 and the
// schema drift test: `version` 1 is this tag, `version` 0 (explicit or absent)
// is the legacy unversioned shape accepted under the same key set. The tag is
// never written to a profile file and is not a profile key.
inline constexpr char kTitleProfileSchema[] = "blackwall.title-profile/1";

// Safe per-title runtime knobs loaded from an external, user-supplied
// `profiles/<title_id>.json` file. blackwall-core carries no bundled profiles
// and no title names: every field is optional and absent means "use the
// default". CLI flags and environment variables take precedence over profile
// values, which take precedence over compiled-in defaults.
struct TitleProfile {
    // The schema version the loaded file declared: kTitleProfileVersion when
    // the file carries `"version": 1`, and kTitleProfileMinVersion for a
    // legacy unversioned file or an explicit `"version": 0`.
    int schema_version = kTitleProfileMinVersion;
    std::optional<bool> prefer_warp;           // BLACKWALL_PREFER_WARP
    std::optional<std::string> gpu_backend;    // BLACKWALL_GPU_BACKEND
    std::optional<std::string> shader_override_dir;  // BLACKWALL_SHADER_OVERRIDE_DIR
    // Issue #1155: the warm cache and pipeline book directory. Resolves the
    // directory the shims read from BLACKWALL_PIPELINE_BOOK; the caller's
    // environment value wins, then this key, then the run directory.
    std::optional<std::string> cache_dir;  // BLACKWALL_PIPELINE_BOOK
    std::optional<bool> skip_bink;             // BLACKWALL_SKIP_BINK
    std::optional<int32_t> frame_rate;         // BLACKWALL_FCAP (frames/sec, 0 = uncapped)
    std::optional<bool> hdr10;                 // BLACKWALL_HDR10
    std::optional<bool> present_vsync;         // BLACKWALL_PRESENT_VSYNC
    std::optional<std::string> guest_cpu_topology;  // BLACKWALL_GUEST_CPU_TOPOLOGY
    // The four boot-mode keys. Precedence for each is explicit CLI override >
    // process environment > profile key > interactive default.
    std::optional<bool> in_process;            // BLACKWALL_IN_PROCESS
    std::optional<bool> import_routing;        // BLACKWALL_IMPORT_ROUTING
    std::optional<bool> tls_slot0_redirect;    // BLACKWALL_TLS_SLOT0_REDIRECT
    std::optional<bool> headless;              // BLACKWALL_HEADLESS
    // Issue #621: the package drive letter and whether a letter that cannot be
    // mapped refuses the boot instead of picking a free one.
    std::optional<char> package_drive;         // BLACKWALL_PACKAGE_DRIVE
    std::optional<bool> require_drive;         // --require-drive
    // Issue #588: the safe-mode key. Precedence for the resolved value is
    // explicit CLI override > BLACKWALL_SAFE_MODE > this key > off.
    std::optional<bool> safe_mode;             // BLACKWALL_SAFE_MODE
    // Issues #750 and #940: the class B switches, in docs/ENV_SWITCHES.md
    // runner table order: the console-parity keys of #750 and the switches
    // landed after them that #940 binds. Each key is optional, defaults to
    // off, and publishes to its environment switch only when the environment
    // does not already set it. Precedence for each is explicit CLI flag >
    // existing environment value > profile key > off. Safe mode wins over a
    // key that arms a switch in the safe-mode disabled set: the runner
    // publishes 0 to that switch after the profile is published. The two
    // count switches (capture_frames, hud) publish 1 or 0: true arms the
    // switch at its smallest count, and the environment switch keeps a larger
    // count and its own precedence.
    std::optional<bool> capture_frames;          // BLACKWALL_CAPTURE_FRAMES
    std::optional<bool> d3d12x_extended_slots;   // BLACKWALL_D3D12X_EXTENDED_SLOTS
    std::optional<bool> d3d12x_format_parity;    // BLACKWALL_D3D12X_FORMAT_PARITY
    std::optional<bool> d3d12x_translate;        // BLACKWALL_D3D12X_TRANSLATE
    std::optional<bool> deferred_cmd_lists;      // BLACKWALL_DEFERRED_CMD_LISTS
    std::optional<bool> deferred_release_queue;  // BLACKWALL_DEFERRED_RELEASE_QUEUE
    std::optional<bool> descriptor_mirror;       // BLACKWALL_DESCRIPTOR_MIRROR
    std::optional<bool> frame_log_gpu_us;        // BLACKWALL_FRAME_LOG_GPU_US
    std::optional<bool> gpu_state_shadow;        // BLACKWALL_GPU_STATE_SHADOW
    std::optional<bool> hud;                     // BLACKWALL_HUD
    std::optional<bool> input_device_slots;      // BLACKWALL_INPUT_DEVICE_SLOTS
    std::optional<bool> memory_wait_watcher;     // BLACKWALL_MEMORY_WAIT_WATCHER
    std::optional<bool> mip_residency_guard;     // BLACKWALL_MIP_RESIDENCY_GUARD
    std::optional<bool> net_host_sockets;        // BLACKWALL_NET_HOST_SOCKETS
    std::optional<bool> pipeline_faulted_list;   // BLACKWALL_PIPELINE_FAULTED_LIST
    std::optional<bool> pso_evict;               // BLACKWALL_PSO_EVICT
    std::optional<bool> residency_priority_policy;  // BLACKWALL_RESIDENCY_PRIORITY_POLICY
    std::optional<bool> shader_heap_ceiling;     // BLACKWALL_SHADER_HEAP_CEILING
    std::optional<bool> spill_arena;             // BLACKWALL_SPILL_ARENA
    std::optional<bool> split_submissions;       // BLACKWALL_SPLIT_SUBMISSIONS
    std::optional<bool> thread_placement;        // BLACKWALL_THREAD_PLACEMENT
    std::optional<bool> trim_spare_heap;         // BLACKWALL_TRIM_SPARE_HEAP
    std::optional<bool> vram_slabs;              // BLACKWALL_VRAM_SLABS
    std::optional<bool> xmem_filebacked;         // BLACKWALL_XMEM_FILEBACKED
    std::optional<bool> xmem_open_heap;          // BLACKWALL_XMEM_OPEN_HEAP
    std::optional<bool> xmem_veh_watch;          // BLACKWALL_XMEM_VEH_WATCH
};

// Issues #750 and #940: one class B profile key beside the environment switch
// it publishes to. The profile key is the switch name without the BLACKWALL_
// prefix, lowercased; the list follows the docs/ENV_SWITCHES.md runner table
// order. The drift test in tests/test_title_profile.cpp fails when a runner
// switch with a boolean exact-1 reader has neither a binding here nor an
// explicit exemption.
struct ClassBProfileKey {
    const char* profile_key;
    const char* env_switch;
};

const std::vector<ClassBProfileKey>& ClassBProfileKeys();

// Issue #750: resolves one class B switch with the documented precedence:
// explicit CLI override > existing BLACKWALL_* environment value > title
// profile key > default. The environment spellings are 1/on/true/yes and
// 0/off/false/no, case-insensitive; an empty or unrecognised value falls
// through to the next source.
bool ResolveClassBSwitch(const std::optional<bool>& explicit_value,
                         const std::optional<bool>& profile_value,
                         const char* env_name, bool default_value);

// Parses a profile file at `path`. Missing file is not an error (the profile
// is optional); malformed JSON is. The schema is versioned: the `version` key
// accepts kTitleProfileMinVersion (legacy, also the value when the key is
// absent) through kTitleProfileVersion, an unknown version is refused naming
// it, an unknown key is refused naming the key, and a duplicate key is refused.
Status LoadTitleProfile(const std::string& path, TitleProfile& out);

// Issue #860: parses one profile JSON document through the one profile parser
// (the parser LoadTitleProfile uses), so an offline validation and a boot read
// the same key set and refusals. `schema_version` (optional) receives the
// accepted schema version on success.
Status ParseTitleProfileJson(std::string_view json, TitleProfile& out,
                             int* schema_version);

// Issue #860: validates one profile file for the offline `blackwall profile
// validate` verb. The file is read and parsed through the one parser. Unlike
// LoadTitleProfile, a file that cannot be opened is refused by name, because
// the verb states whether a profile is valid before a launcher saves it.
// `schema_version` (optional) receives the accepted schema version on success.
Status ValidateTitleProfileFile(const std::string& path, int* schema_version);

// Issue #860: the `blackwall profile validate <path>` CLI handler. `argv[0]`
// is the `profile` command word. Prints one result line (stdout when valid,
// stderr with the parser reason when refused, stderr with the usage on a
// usage error) and returns 0 valid, 1 refused, 2 usage error. It calls the one
// parser, never boots and never reads a package.
int RunProfileValidateCli(int argc, char** argv, std::string* out, std::string* err);

// Issue #777: the same load, and `loaded` is set to true only when a profile
// file was opened and parsed; a missing file leaves the profile untouched and
// answers Ok with `loaded` false.
Status LoadTitleProfile(const std::string& path, TitleProfile& out, bool* loaded);

// Resolves `profiles/<title_id>.json` under the user config/data dir
// (%LOCALAPPDATA%\Blackwall\profiles on Windows, ~/.config/blackwall/profiles
// elsewhere) and loads it. Missing file is not an error.
Status LoadTitleProfileForTitleId(const std::string& title_id, TitleProfile& out);

// Issue #777: the same default lookup, and `loaded` is set to true only when a
// profile file was opened and parsed. The lookup path itself is never
// returned, so a caller that prints a resolved plan prints no user path.
Status LoadTitleProfileForTitleId(const std::string& title_id, TitleProfile& out,
                                  bool* loaded);

// Publishes any profile field that is not already set in the process
// environment, so CLI flags and existing environment variables keep
// precedence over profile values. Called before the CLI's own set_env calls
// so the CLI still wins. A class B key publishes "1" or "0" to its switch
// (issue #750).
void PublishProfileEnvironment(const TitleProfile& profile) noexcept;

// Issue #1155: resolves the warm cache and pipeline book directory with the
// documented precedence: an existing non-empty BLACKWALL_PIPELINE_BOOK value
// wins, then the profile cache_dir key, then the run directory, else empty.
std::string ResolveWarmCacheDirectory(const TitleProfile& profile,
                                      const std::string& run_dir);

// Issue #1155: publishes the resolved warm cache directory to
// BLACKWALL_PIPELINE_BOOK only when the caller set no value and a directory
// resolved. Answers true when it wrote the switch.
bool PublishWarmCacheDirectory(const TitleProfile& profile,
                               const std::string& run_dir) noexcept;

// Resolves the four boot-mode switches with the documented precedence:
// explicit EmulatorConfig override > existing BLACKWALL_* environment value >
// title profile key > interactive default. The environment spellings are
// 1/on/true/yes and 0/off/false/no, case-insensitive; an empty or unrecognised
// value falls through to the next source.
BootModeSettings ResolveBootModeSettings(const EmulatorConfig& config,
                                         const TitleProfile& profile);

}  // namespace blackwall
