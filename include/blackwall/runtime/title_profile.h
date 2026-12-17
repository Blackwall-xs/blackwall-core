// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string>

#include "blackwall/core/status.h"

namespace blackwall {

// Safe per-title runtime knobs loaded from an external, user-supplied
// `profiles/<title_id>.json` file. blackwall-core carries no bundled profiles
// and no title names: every field is optional and absent means "use the
// default". CLI flags and environment variables take precedence over profile
// values, which take precedence over compiled-in defaults.
struct TitleProfile {
    std::optional<bool> prefer_warp;           // BLACKWALL_PREFER_WARP
    std::optional<std::string> gpu_backend;    // BLACKWALL_GPU_BACKEND
    std::optional<std::string> shader_override_dir;  // BLACKWALL_SHADER_OVERRIDE_DIR
    std::optional<bool> skip_bink;             // BLACKWALL_SKIP_BINK
    std::optional<int32_t> frame_rate;         // BLACKWALL_FCAP (frames/sec, 0 = uncapped)
    std::optional<bool> hdr10;                 // BLACKWALL_HDR10
    std::optional<bool> present_vsync;         // BLACKWALL_PRESENT_VSYNC
    std::optional<std::string> guest_cpu_topology;  // BLACKWALL_GUEST_CPU_TOPOLOGY
};

// Parses a profile file at `path`. Missing file is not an error (the profile
// is optional); malformed JSON is. Unknown keys are ignored so the file can
// carry future knobs without breaking older runners.
Status LoadTitleProfile(const std::string& path, TitleProfile& out);

// Resolves `profiles/<title_id>.json` under the user config/data dir
// (%LOCALAPPDATA%\Blackwall\profiles on Windows, ~/.config/blackwall/profiles
// elsewhere) and loads it. Missing file is not an error.
Status LoadTitleProfileForTitleId(const std::string& title_id, TitleProfile& out);

// Publishes any profile field that is not already set in the process
// environment, so CLI flags and existing environment variables keep
// precedence over profile values. Called before the CLI's own set_env calls
// so the CLI still wins.
void PublishProfileEnvironment(const TitleProfile& profile) noexcept;

}  // namespace blackwall
