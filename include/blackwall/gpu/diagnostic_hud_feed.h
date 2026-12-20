// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #625: the diagnostic HUD feed.
//
// The HUD of diagnostic_hud.h formats lines and lays out a coverage image, but
// nothing in the runtime called it: a bring-up run had only the periodic
// [STATS] line. This feed is the glue. The present path hands it one frame at
// frame end with the counters the shim already keeps, and while BLACKWALL_HUD
// arms it the feed updates the HUD, prints the HUD lines to stderr on frame 0
// and every Nth frame after it and, when BLACKWALL_HUD_IMAGE names a path,
// writes the printed frame's coverage image there as a binary PGM (P5). Off by
// default (class B): with the switch unset the present path is one cached
// branch and pays for no counter sample, no formatting and no file work.

#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "blackwall/gpu/diagnostic_hud.h"

namespace blackwall::gpu {

// The two switches: BLACKWALL_HUD arms the feed and states its frame cadence,
// BLACKWALL_HUD_IMAGE names the file the coverage image is written to.
inline constexpr char kDiagnosticHudSwitchName[] = "BLACKWALL_HUD";
inline constexpr char kDiagnosticHudImageSwitchName[] = "BLACKWALL_HUD_IMAGE";

// The switches as the environment states them right now.
struct DiagnosticHudSwitch {
    // BLACKWALL_HUD: a plain positive decimal N prints the HUD lines on frame 0
    // and every Nth frame after it (1 prints every frame); unset, empty, zero,
    // non-decimal or above 0xFFFFFFFF is off.
    uint32_t every_frames = 0;
    // BLACKWALL_HUD_IMAGE: the file each printed frame's coverage image is
    // written to; unset or empty leaves the image off.
    std::string image_path;
};
DiagnosticHudSwitch ReadDiagnosticHudSwitch();

// The counters the present path has at frame end. The feed adds the frame
// index, the present count and the frame period from its own sequence.
struct DiagnosticHudFrameCounters {
    uint64_t draws = 0;
    uint64_t pso_created = 0;
    uint64_t pso_refused = 0;
    uint64_t pso_fallbacks = 0;
    uint64_t shader_translations = 0;
    uint64_t shader_fallbacks = 0;
    uint64_t pipeline_failures = 0;
    uint64_t unsupported_opcodes = 0;
    uint64_t vram_used_bytes = 0;
    uint64_t vram_budget_bytes = 0;
    uint32_t vram_pressure_percent = 0;
    float audio_buffer_health_percent = 0.0f;
    const char* input = nullptr;
};

// The HUD state the in-process synchronisation point reads. The shim publishes
// it through BlackwallGetDiagnosticHudStats and BlackwallGetDiagnosticHudLines.
struct DiagnosticHudSnapshot {
    bool armed = false;
    uint32_t every_frames = 0;
    uint64_t frames_seen = 0;
    uint64_t frames_logged = 0;
    uint64_t images_written = 0;
    uint32_t last_frame_index = 0;
    uint32_t last_pso_created = 0;
    uint32_t last_pso_refused = 0;
    // The measured work of the feed per offered frame, in microseconds: the
    // microsecond counters in which the per-frame cost of the HUD is reported.
    uint64_t last_cost_us = 0;
    uint64_t max_cost_us = 0;
    uint64_t total_cost_us = 0;
    // The HUD lines of the last offered frame, whether or not that frame was
    // printed.
    std::vector<std::string> last_lines;
};

class DiagnosticHudFeed {
public:
    struct Config {
        uint32_t every_frames = 0;
        std::string image_path;
        // Where the HUD lines go; nullptr leaves the feed silent.
        std::FILE* out = nullptr;
        // Reads both switches and stderr as the output.
        static Config FromEnvironment();
    };

    DiagnosticHudFeed();
    explicit DiagnosticHudFeed(const Config& config);

    // The process-wide feed the D3D12.X shim's present path notes frames on.
    static DiagnosticHudFeed& Process();

    // True while the switch arms the HUD. One relaxed load, so the switch-off
    // present path pays one branch and nothing else.
    bool armed() const noexcept { return armed_.load(std::memory_order_relaxed); }
    const Config& config() const noexcept { return config_; }

    // One presented frame: `frame_period_us` is the interval since the previous
    // presented frame (0 on the first). Does nothing while off.
    void NoteFrame(uint64_t frame_period_us, const DiagnosticHudFrameCounters& counters);

    // A consistent copy of the feed's state, safe to read from any thread.
    DiagnosticHudSnapshot Snapshot() const;

    // Re-reads the environment through Config::FromEnvironment and clears the
    // counters. Test-only, through BlackwallResetDiagnosticHudForTest.
    void ResetForTest();

private:
    mutable std::mutex mutex_;
    Config config_;
    std::atomic<bool> armed_{false};
    DiagnosticHud hud_;
    uint64_t frames_seen_ = 0;
    uint64_t frames_logged_ = 0;
    uint64_t images_written_ = 0;
    uint32_t last_frame_index_ = 0;
    uint32_t last_pso_created_ = 0;
    uint32_t last_pso_refused_ = 0;
    uint64_t last_cost_us_ = 0;
    uint64_t max_cost_us_ = 0;
    uint64_t total_cost_us_ = 0;
    std::vector<std::string> last_lines_;
};

// Writes a HUD coverage image to `path` as a binary PGM (P5): the magic, the
// width and height and the maximum value 255, then one coverage byte per pixel
// row-major. Returns false when the image is empty or the file cannot be
// written. Exposed so the device-free test can check the image bytes.
bool WriteHudCoveragePgm(const HudImage& image, const std::string& path);

}  // namespace blackwall::gpu
