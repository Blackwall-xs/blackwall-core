// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Lightweight diagnostic HUD.
//
// A title that misbehaves on the runner gives the person in front of the screen
// nothing to read: the frame is drawn, the counters that explain it are in a log
// nobody is tailing. This overlay turns the counters the runner already keeps -
// frame time, present pacing, shader translation outcomes, where the threads
// landed, which host input device answered - into a few lines of text over the
// frame.
//
// The HUD is a CPU-only layer on purpose. It formats the lines, lays them out on
// a 5x7 bitmap font and produces an 8-bit coverage image the present path can
// upload as an R8 texture and composite. That keeps it off the guest's own draw
// path, makes it cost the same on any backend (D3D12 today, Vulkan next) and
// lets a unit test check the result without a GPU or a window.
//
// Coverage is one byte per pixel: 255 where a glyph pixel is lit, 0 elsewhere.
// A compositor alpha-blends `foreground` with `background_alpha` underneath, so
// the text stays readable over both a dark and a bright frame.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace blackwall {

// The numbers a HUD line can carry. Everything is optional: a caller fills what
// it has and the lines adapt, so a frame with no GPU counters does not print
// zeros it never measured.
struct HudStats {
    float frame_ms = 0.0f;
    float fps = 0.0f;
    uint32_t frame_index = 0;
    uint32_t draw_calls = 0;
    uint32_t presents = 0;

    // Shader and pipeline outcomes: the two counters that explain a hitch.
    uint32_t shader_translations = 0;
    uint32_t shader_fallbacks = 0;
    uint32_t pipeline_failures = 0;

    // Video memory the run holds against the budget it was given, in bytes.
    // Both zero when the backend reported neither.
    uint64_t vram_used_bytes = 0;
    uint64_t vram_budget_bytes = 0;

    // VRAM pressure level, 0-100 percent (0 = none, 100 = critical). Zero when
    // the backend reported no pressure.
    uint32_t vram_pressure_percent = 0;

    // Pipeline state warm-up: how many of the book's pipelines were translated
    // before the first present. Zero total means warm-up did not run.
    uint32_t pso_warmup_done = 0;
    uint32_t pso_warmup_total = 0;

    // Pipeline states the runner created since process start (issue #625).
    // Additive: zero leaves the line off the overlay, so a caller that does not
    // count states keeps the lines it had.
    uint32_t pso_created = 0;

    // PSO refusals and fallbacks this frame: states the runner would not build
    // or had to lift a different way.
    uint32_t pso_refusals = 0;
    uint32_t pso_fallbacks = 0;

    // Shader translations that named an unlowered RDNA2 form since process
    // start (issue #625). Additive: zero leaves the line off the overlay.
    uint32_t unsupported_opcodes = 0;

    // Where the runner's own threads landed (see blackwall/core/thread_placement.h).
    uint32_t threads_placed = 0;
    uint32_t p_core_threads = 0;
    uint32_t ccds_used = 0;

    // PIX3 top-5 slowest GPU passes this frame, longest first, in milliseconds.
    struct GpuPassTiming {
        std::string name;
        double duration_ms = 0.0;
    };
    std::vector<GpuPassTiming> gpu_passes;

    // Audio buffer health, 0-100 percent (100 = healthy, 0 = starving). Zero
    // when the audio guardrails reported nothing.
    float audio_buffer_health_percent = 0.0f;

    // Which host device answered the last input poll, as text: "XINPUT",
    // "HID DS5", "KBM", "NONE".
    const char* input = nullptr;
};

struct HudStyle {
    // Blank coverage pixels around the text, in glyph pixels.
    uint32_t padding = 2;
    // Blank rows between lines.
    uint32_t line_gap = 2;
    // Integer magnification of every glyph pixel (1 = the 5x7 font as it is).
    uint32_t scale = 1;
    // Clip every line to this many columns (0 = no limit).
    uint32_t max_columns = 0;
    // How opaque the coverage is where a glyph pixel is lit.
    uint8_t foreground = 255;
    // The alpha a compositor puts under the text.
    float background_alpha = 0.55f;
};

// A rendered HUD: one coverage byte per pixel, row-major, `stride` bytes per row.
struct HudImage {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> coverage;

    bool empty() const noexcept { return width == 0 || height == 0; }
    uint8_t At(uint32_t x, uint32_t y) const noexcept {
        return coverage.empty() ? 0u : coverage[static_cast<size_t>(y) * stride + x];
    }
};

// The glyph box, in pixels, before `scale`.
inline constexpr uint32_t kHudGlyphWidth = 5;
inline constexpr uint32_t kHudGlyphHeight = 7;
// One blank column between glyphs, which is what makes the text readable.
inline constexpr uint32_t kHudGlyphAdvance = kHudGlyphWidth + 1;

class DiagnosticHud {
public:
    DiagnosticHud() = default;

    void SetEnabled(bool enabled) noexcept { enabled_ = enabled; }
    bool enabled() const noexcept { return enabled_; }
    // The key a title binds to the overlay: one call, one toggle.
    bool Toggle() noexcept {
        enabled_ = !enabled_;
        return enabled_;
    }

    void SetStyle(const HudStyle& style) noexcept { style_ = style; }
    const HudStyle& style() const noexcept { return style_; }

    // Takes a snapshot of the counters. Does nothing while the HUD is off, so a
    // disabled overlay costs one branch per frame.
    void Update(const HudStats& stats);

    // The lines the last Update produced.
    const std::vector<std::string>& lines() const noexcept { return lines_; }

    // Lays the last Update out and returns the coverage image. An empty image
    // when the HUD is off or nothing was updated.
    HudImage Render() const;

    // The lines the HUD builds for a snapshot, without touching this object.
    // Exposed so a test (or a log) can check the formatting on its own.
    static std::vector<std::string> FormatLines(const HudStats& stats);

private:
    bool enabled_ = true;
    HudStyle style_{};
    HudStats stats_{};
    std::vector<std::string> lines_;
    bool updated_ = false;
};

// A software blit of a rendered HUD into an 8-bit-per-channel colour target,
// for a present path that uploads a CPU-side texture rather than drawing a
// quad. A pixel where no glyph is lit is left untouched; a lit pixel is the
// foreground blended over the background by that pixel's coverage.
struct HudBlitOptions {
    uint32_t x = 0;
    uint32_t y = 0;
    // Channels are (red, green, blue, alpha) whatever order the target uses.
    uint8_t foreground[4] = {255, 255, 255, 255};
    uint8_t background[4] = {0, 0, 0, 0};
    // Write the bytes in blue, green, red, alpha order instead.
    bool bgra = false;
};

// Blits `image` into `target` (`target_width * target_height * 4` bytes), its
// top-left corner at (options.x, options.y), clipped to the target. False when
// the image is empty, the target is null, or a dimension is zero.
bool BlitHud(const HudImage& image, uint8_t* target, uint32_t target_width,
             uint32_t target_height, const HudBlitOptions& options);

}  // namespace blackwall
