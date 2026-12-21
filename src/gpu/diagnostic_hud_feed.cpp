// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #625: the diagnostic HUD feed. One presented frame in, one HUD update
// out while BLACKWALL_HUD arms it; off by default.

#include "blackwall/gpu/diagnostic_hud_feed.h"

#include <chrono>
#include <cstdlib>
#include <fstream>

namespace blackwall::gpu {
namespace {

uint32_t ClampU32(uint64_t value) {
    return value > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(value);
}

}  // namespace

DiagnosticHudSwitch ReadDiagnosticHudSwitch() {
    DiagnosticHudSwitch sw;
    const char* hud = std::getenv(kDiagnosticHudSwitchName);
    if (hud != nullptr && hud[0] != '\0') {
        bool digits = true;
        for (const char* p = hud; *p != '\0'; ++p) {
            if (*p < '0' || *p > '9') {
                digits = false;
                break;
            }
        }
        if (digits) {
            char* end = nullptr;
            const unsigned long long parsed = std::strtoull(hud, &end, 10);
            if (end != hud && *end == '\0' && parsed > 0 && parsed <= 0xFFFFFFFFull) {
                sw.every_frames = static_cast<uint32_t>(parsed);
            }
        }
    }
    const char* image = std::getenv(kDiagnosticHudImageSwitchName);
    if (image != nullptr) sw.image_path = image;
    return sw;
}

DiagnosticHudFeed::Config DiagnosticHudFeed::Config::FromEnvironment() {
    const DiagnosticHudSwitch sw = ReadDiagnosticHudSwitch();
    Config config;
    config.every_frames = sw.every_frames;
    config.image_path = sw.image_path;
    config.out = stderr;
    return config;
}

DiagnosticHudFeed::DiagnosticHudFeed() : DiagnosticHudFeed(Config{}) {}

DiagnosticHudFeed::DiagnosticHudFeed(const Config& config) : config_(config) {
    armed_.store(config_.every_frames != 0, std::memory_order_relaxed);
    hud_.SetEnabled(true);
}

DiagnosticHudFeed& DiagnosticHudFeed::Process() {
    static DiagnosticHudFeed* feed =
        new DiagnosticHudFeed(DiagnosticHudFeed::Config::FromEnvironment());
    return *feed;
}

void DiagnosticHudFeed::NoteFrame(uint64_t frame_period_us,
                                  const DiagnosticHudFrameCounters& counters) {
    if (!armed()) return;
    const auto start = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    if (config_.every_frames == 0) return;

    const uint64_t index = frames_seen_;
    HudStats stats;
    stats.frame_index = static_cast<uint32_t>(index);
    stats.frame_ms = static_cast<float>(static_cast<double>(frame_period_us) / 1000.0);
    stats.fps = frame_period_us != 0
                    ? static_cast<float>(1000000.0 / static_cast<double>(frame_period_us))
                    : 0.0f;
    stats.draw_calls = ClampU32(counters.draws);
    stats.presents = ClampU32(index + 1);
    stats.shader_translations = ClampU32(counters.shader_translations);
    stats.shader_fallbacks = ClampU32(counters.shader_fallbacks);
    stats.pipeline_failures = ClampU32(counters.pipeline_failures);
    stats.pso_created = ClampU32(counters.pso_created);
    stats.pso_refusals = ClampU32(counters.pso_refused);
    stats.pso_fallbacks = ClampU32(counters.pso_fallbacks);
    stats.unsupported_opcodes = ClampU32(counters.unsupported_opcodes);
    stats.vram_used_bytes = counters.vram_used_bytes;
    stats.vram_budget_bytes = counters.vram_budget_bytes;
    stats.vram_pressure_percent = counters.vram_pressure_percent;
    stats.audio_buffer_health_percent = counters.audio_buffer_health_percent;
    stats.input = counters.input;

    hud_.Update(stats);
    last_lines_ = hud_.lines();
    last_frame_index_ = stats.frame_index;
    last_pso_created_ = stats.pso_created;
    last_pso_refused_ = stats.pso_refusals;
    ++frames_seen_;

    const bool print_frame = (index % config_.every_frames) == 0;
    if (print_frame) {
        ++frames_logged_;
        if (config_.out != nullptr) {
            for (const std::string& line : last_lines_) {
                std::fprintf(config_.out, "%s\n", line.c_str());
            }
        }
        if (!config_.image_path.empty()) {
            const HudImage image = hud_.Render();
            if (WriteHudCoveragePgm(image, config_.image_path)) ++images_written_;
        }
    }

    const auto end = std::chrono::steady_clock::now();
    const uint64_t cost_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
    last_cost_us_ = cost_us;
    total_cost_us_ += cost_us;
    if (cost_us > max_cost_us_) max_cost_us_ = cost_us;

    if (print_frame && config_.out != nullptr) {
        std::fprintf(config_.out, "[Blackwall][hud] frame=%llu lines=%zu cost_us=%llu\n",
                     static_cast<unsigned long long>(index), last_lines_.size(),
                     static_cast<unsigned long long>(cost_us));
        std::fflush(config_.out);
    }
}

DiagnosticHudSnapshot DiagnosticHudFeed::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    DiagnosticHudSnapshot snapshot;
    snapshot.armed = armed();
    snapshot.every_frames = config_.every_frames;
    snapshot.frames_seen = frames_seen_;
    snapshot.frames_logged = frames_logged_;
    snapshot.images_written = images_written_;
    snapshot.last_frame_index = last_frame_index_;
    snapshot.last_pso_created = last_pso_created_;
    snapshot.last_pso_refused = last_pso_refused_;
    snapshot.last_cost_us = last_cost_us_;
    snapshot.max_cost_us = max_cost_us_;
    snapshot.total_cost_us = total_cost_us_;
    snapshot.last_lines = last_lines_;
    return snapshot;
}

void DiagnosticHudFeed::ResetForTest() {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = Config::FromEnvironment();
    armed_.store(config_.every_frames != 0, std::memory_order_relaxed);
    hud_ = DiagnosticHud();
    hud_.SetEnabled(true);
    frames_seen_ = 0;
    frames_logged_ = 0;
    images_written_ = 0;
    last_frame_index_ = 0;
    last_pso_created_ = 0;
    last_pso_refused_ = 0;
    last_cost_us_ = 0;
    max_cost_us_ = 0;
    total_cost_us_ = 0;
    last_lines_.clear();
}

bool WriteHudCoveragePgm(const HudImage& image, const std::string& path) {
    if (image.empty() || path.empty()) return false;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "P5\n" << image.width << " " << image.height << "\n255\n";
    for (uint32_t y = 0; y < image.height; ++y) {
        const char* row = reinterpret_cast<const char*>(
            image.coverage.data() + static_cast<size_t>(y) * image.stride);
        out.write(row, static_cast<std::streamsize>(image.width));
    }
    out.flush();
    return out.good();
}

}  // namespace blackwall::gpu
