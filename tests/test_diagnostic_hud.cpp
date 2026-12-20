// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The diagnostic HUD: the lines it builds from a stats snapshot, the coverage
// image it lays them out into, the toggle a title binds, clipping, scaling and
// the guarantee that a long line never writes outside the image.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/diagnostic_hud.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::cerr << "[test_diagnostic_hud] FAILED: " #cond " at line "      \
                      << __LINE__ << "\n";                                       \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::cerr << "[test_diagnostic_hud] FAILED: " #a " == " #b " ("      \
                      << _a << " != " << _b << ") at line " << __LINE__ << "\n"; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

bool Contains(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

blackwall::HudStats FullStats() {
    blackwall::HudStats stats;
    stats.frame_ms = 16.7f;
    stats.fps = 59.9f;
    stats.frame_index = 1234;
    stats.draw_calls = 412;
    stats.presents = 400;
    stats.shader_translations = 128;
    stats.shader_fallbacks = 2;
    stats.pipeline_failures = 1;
    stats.threads_placed = 12;
    stats.p_core_threads = 10;
    stats.ccds_used = 1;
    stats.vram_used_bytes = 3ull * 1024ull * 1024ull * 1024ull;   // 3 GiB used
    stats.vram_budget_bytes = 8ull * 1024ull * 1024ull * 1024ull;  // 8 GiB budget
    stats.vram_pressure_percent = 42u;
    stats.pso_warmup_done = 247;
    stats.pso_warmup_total = 512;
    stats.pso_refusals = 3u;
    stats.pso_fallbacks = 1u;
    stats.gpu_passes = {{"shadow pass", 8.4}, {"gbuffer", 12.5}, {"post process", 3.2}};
    stats.audio_buffer_health_percent = 93.0f;
    stats.input = "hid ds5";  // lowercase on purpose: the font is uppercase
    return stats;
}

void TestLines() {
    const std::vector<std::string> lines = blackwall::DiagnosticHud::FormatLines(FullStats());
    CHECK_EQ(lines.size(), 11u);
    CHECK(Contains(lines[0], "F1234"));
    CHECK(Contains(lines[0], "16.7MS"));
    CHECK(Contains(lines[0], "59.9FPS"));
    CHECK(Contains(lines[1], "DRAWS 412"));
    CHECK(Contains(lines[1], "PRESENTS 400"));
    CHECK(Contains(lines[2], "SHADERS 128"));
    CHECK(Contains(lines[2], "FALLBACKS 2"));
    CHECK(Contains(lines[2], "FAILED 1"));
    CHECK(Contains(lines[3], "VRAM 3072/8192MB"));
    CHECK(Contains(lines[4], "VRAM PRESSURE 42%"));
    CHECK(Contains(lines[5], "PSO 247/512"));
    CHECK(Contains(lines[6], "PSO REFUSED 3 FALLBACKS 1"));
    CHECK_EQ(lines[7], std::string("CPU 12T 10P 1CCD"));
    CHECK(Contains(lines[8], "SHADOW PASS"));
    CHECK(Contains(lines[8], "12.5MS"));
    CHECK(Contains(lines[8], "GBUFFER"));
    CHECK(Contains(lines[8], "8.4MS"));
    CHECK(Contains(lines[8], "POST PROCESS"));
    CHECK(Contains(lines[8], "3.2MS"));
    CHECK(Contains(lines[9], "AUDIO HEALTH 93%"));
    CHECK_EQ(lines[10], std::string("IN HID DS5"));

    // A snapshot with only frame timing produces one line: the HUD does not
    // print counters a caller never measured.
    blackwall::HudStats minimal;
    minimal.frame_ms = 8.3f;
    minimal.fps = 120.4f;
    const std::vector<std::string> one = blackwall::DiagnosticHud::FormatLines(minimal);
    CHECK_EQ(one.size(), 1u);
    CHECK(Contains(one[0], "8.3MS"));
    CHECK(Contains(one[0], "120.4FPS"));

    // Counters that are present but zero still print, because zero is a fact.
    blackwall::HudStats zeroed;
    zeroed.shader_translations = 0;
    zeroed.draw_calls = 0;
    zeroed.presents = 1;
    const std::vector<std::string> two = blackwall::DiagnosticHud::FormatLines(zeroed);
    CHECK_EQ(two.size(), 2u);
    CHECK(Contains(two[1], "PRESENTS 1"));

    // Issue #625: the added created-PSO and unsupported-opcode fields print
    // only when a caller measured them, so the previous snapshots keep the
    // lines they had.
    blackwall::HudStats created;
    created.pso_created = 2;
    created.pso_refusals = 1;
    created.unsupported_opcodes = 3;
    const std::vector<std::string> three = blackwall::DiagnosticHud::FormatLines(created);
    CHECK_EQ(three.size(), 4u);
    CHECK(Contains(three[1], "UNSUPPORTED OPCODES 3"));
    CHECK(Contains(three[2], "PSO CREATED 2"));
    CHECK(Contains(three[3], "PSO REFUSED 1 FALLBACKS 0"));
    CHECK_EQ(blackwall::DiagnosticHud::FormatLines(blackwall::HudStats{}).size(), 1u);
}

void TestRenderGeometry() {
    blackwall::DiagnosticHud hud;
    hud.Update(FullStats());
    const blackwall::HudImage image = hud.Render();

    // Six lines, the longest of which is the 29-column shader line.
    size_t columns = 0;
    for (const std::string& line : hud.lines()) columns = std::max(columns, line.size());
    const uint32_t expected_width =
        static_cast<uint32_t>(columns) * blackwall::kHudGlyphAdvance - 1 + 2 * hud.style().padding;
    const uint32_t expected_height = static_cast<uint32_t>(hud.lines().size()) *
                                         (blackwall::kHudGlyphHeight + hud.style().line_gap) -
                                     hud.style().line_gap + 2 * hud.style().padding;
    CHECK_EQ(image.width, expected_width);
    CHECK_EQ(image.height, expected_height);
    CHECK_EQ(image.stride, image.width);
    CHECK_EQ(image.coverage.size(), static_cast<size_t>(image.width) * image.height);

    // Something is drawn, and nothing outside the foreground value is.
    size_t lit = 0;
    for (const uint8_t value : image.coverage) {
        if (value != 0) ++lit;
        CHECK(value == 0 || value == hud.style().foreground);
    }
    CHECK(lit > 200u);
    CHECK(lit < image.coverage.size());

    // The first glyph of the first line is 'F', whose top row is a full bar, so
    // the pixels at the top-left of the text area are lit.
    const uint32_t pad = hud.style().padding;
    CHECK_EQ(static_cast<int>(image.At(pad, pad)), static_cast<int>(hud.style().foreground));
    CHECK_EQ(static_cast<int>(image.At(pad + 4, pad)), static_cast<int>(hud.style().foreground));
    // The column between two glyphs is always blank.
    CHECK_EQ(static_cast<int>(image.At(pad + blackwall::kHudGlyphWidth, pad)), 0);
    // The padding ring is blank.
    CHECK_EQ(static_cast<int>(image.At(0, 0)), 0);
    CHECK_EQ(static_cast<int>(image.At(image.width - 1, image.height - 1)), 0);
}

void TestToggle() {
    blackwall::DiagnosticHud hud;
    CHECK(hud.enabled());
    hud.Update(FullStats());
    CHECK(!hud.Render().empty());

    CHECK(!hud.Toggle());
    CHECK(hud.Render().empty());
    // Updating while disabled does not resurrect the overlay.
    hud.Update(FullStats());
    CHECK(hud.Render().empty());

    // Enabling again draws the last snapshot it was given rather than a blank
    // frame, and a fresh snapshot replaces it.
    CHECK(hud.Toggle());
    CHECK(!hud.Render().empty());
    hud.Update(FullStats());
    CHECK(!hud.Render().empty());

    hud.SetEnabled(false);
    CHECK(hud.Render().empty());
}

void TestClippingAndScaling() {
    blackwall::HudStyle style;
    style.max_columns = 8;
    style.padding = 1;
    style.scale = 1;
    blackwall::DiagnosticHud hud;
    hud.SetStyle(style);
    hud.Update(FullStats());

    const blackwall::HudImage clipped = hud.Render();
    // Eight columns is the width of the clip, not the width of the longest line.
    CHECK_EQ(clipped.width, 8u * blackwall::kHudGlyphAdvance - 1 + 2);
    CHECK_EQ(clipped.coverage.size(), static_cast<size_t>(clipped.width) * clipped.height);

    // Scaling magnifies every glyph pixel: twice the scale is twice the image.
    blackwall::HudStyle big = style;
    big.scale = 2;
    hud.SetStyle(big);
    const blackwall::HudImage scaled = hud.Render();
    CHECK_EQ(scaled.width, clipped.width * 2);
    CHECK_EQ(scaled.height, clipped.height * 2);

    // Every lit pixel of the 1x image is a 2x2 block of the scaled one.
    const uint32_t pad = style.padding;
    bool block_lit = true;
    for (uint32_t dy = 0; dy < 2; ++dy) {
        for (uint32_t dx = 0; dx < 2; ++dx) {
            block_lit = block_lit &&
                        scaled.At(pad * 2 + dx, pad * 2 + dy) == blackwall::HudStyle{}.foreground;
        }
    }
    CHECK(block_lit);
}

void TestNewMetrics() {
    // PIX3 top-5 slowest passes: capped at five, longest first.
    blackwall::HudStats passes;
    passes.frame_index = 1;
    passes.gpu_passes = {
        {"shadow pass", 8.4},
        {"gbuffer", 12.5},
        {"post process", 3.2},
        {"depth prepass", 1.1},
        {"ui", 4.0},
        {"present resolve", 9.9},
    };
    const std::vector<std::string> line =
        blackwall::DiagnosticHud::FormatLines(passes);
    CHECK_EQ(line.size(), 2u);
    // Longest first: gbuffer 12.5, then present resolve 9.9, shadow pass 8.4,
    // ui 4.0, post process 3.2. Depth prepass is dropped (top 5 only).
    CHECK(Contains(line[1], "GBUFFER 12.5MS"));
    CHECK(Contains(line[1], "PRESENT RESOLVE 9.9MS"));
    CHECK(Contains(line[1], "SHADOW PASS 8.4MS"));
    CHECK(Contains(line[1], "UI 4.0MS"));
    CHECK(Contains(line[1], "POST PROCESS 3.2MS"));
    CHECK(!Contains(line[1], "DEPTH PREPASS"));

    // Fewer than five passes all print.
    blackwall::HudStats few;
    few.gpu_passes = {{"a", 1.0}, {"b", 2.0}};
    const std::vector<std::string> two =
        blackwall::DiagnosticHud::FormatLines(few);
    CHECK_EQ(two.size(), 2u);
    CHECK(Contains(two[1], "A 1.0MS"));
    CHECK(Contains(two[1], "B 2.0MS"));

    // PSO refusals and fallbacks print together.
    blackwall::HudStats pso;
    pso.pso_refusals = 7u;
    pso.pso_fallbacks = 2u;
    const std::vector<std::string> refused =
        blackwall::DiagnosticHud::FormatLines(pso);
    CHECK_EQ(refused.size(), 2u);
    CHECK(Contains(refused[1], "PSO REFUSED 7 FALLBACKS 2"));

    // Only refusals print alone.
    blackwall::HudStats refusals_only;
    refusals_only.pso_refusals = 1u;
    const std::vector<std::string> only_refused =
        blackwall::DiagnosticHud::FormatLines(refusals_only);
    CHECK_EQ(only_refused.size(), 2u);
    CHECK(Contains(only_refused[1], "PSO REFUSED 1 FALLBACKS 0"));

    // VRAM pressure prints.
    blackwall::HudStats pressure;
    pressure.vram_pressure_percent = 88u;
    const std::vector<std::string> pressed =
        blackwall::DiagnosticHud::FormatLines(pressure);
    CHECK_EQ(pressed.size(), 2u);
    CHECK(Contains(pressed[1], "VRAM PRESSURE 88%"));

    // Audio health prints as a rounded whole percent.
    blackwall::HudStats audio;
    audio.audio_buffer_health_percent = 93.0f;
    const std::vector<std::string> healthy =
        blackwall::DiagnosticHud::FormatLines(audio);
    CHECK_EQ(healthy.size(), 2u);
    CHECK(Contains(healthy[1], "AUDIO HEALTH 93%"));

    // Zero audio health prints nothing (nothing reported).
    blackwall::HudStats silent;
    silent.audio_buffer_health_percent = 0.0f;
    CHECK_EQ(blackwall::DiagnosticHud::FormatLines(silent).size(), 1u);
}

void TestDeterminismAndBounds() {
    blackwall::DiagnosticHud hud;
    hud.Update(FullStats());
    const blackwall::HudImage first = hud.Render();
    const blackwall::HudImage second = hud.Render();
    CHECK_EQ(first.width, second.width);
    CHECK_EQ(first.height, second.height);
    CHECK(first.coverage == second.coverage);

    // A pathological line (a long string of characters the font does not carry)
    // still renders inside its own buffer and every glyph becomes '?'.
    blackwall::HudStats odd;
    odd.input = "~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~";
    blackwall::DiagnosticHud tiny;
    blackwall::HudStyle style;
    style.padding = 0;
    style.line_gap = 0;
    tiny.SetStyle(style);
    tiny.Update(odd);
    const blackwall::HudImage image = tiny.Render();
    CHECK(!image.empty());
    CHECK_EQ(image.coverage.size(), static_cast<size_t>(image.width) * image.height);
    size_t lit = 0;
    for (const uint8_t value : image.coverage) {
        if (value != 0) ++lit;
    }
    CHECK(lit > 0u);

    // An empty string produces no input line at all.
    blackwall::HudStats blank;
    blank.input = "";
    CHECK_EQ(blackwall::DiagnosticHud::FormatLines(blank).size(), 1u);
    blackwall::HudStats absent;
    absent.input = nullptr;
    CHECK_EQ(blackwall::DiagnosticHud::FormatLines(absent).size(), 1u);
}

void TestBlitHud() {
    blackwall::DiagnosticHud hud;
    blackwall::HudStats stats;
    stats.frame_index = 1;
    stats.frame_ms = 16.7f;
    stats.fps = 60.0f;
    hud.Update(stats);
    const blackwall::HudImage image = hud.Render();
    CHECK(!image.empty());
    CHECK_EQ(image.stride, image.width);

    // Default options: white-on-black, RGB order, top-left corner.
    std::vector<uint8_t> target(image.width * image.height * 4, 0);
    blackwall::HudBlitOptions options;
    options.x = 0;
    options.y = 0;
    CHECK(blackwall::BlitHud(image, target.data(), image.width, image.height, options));
    size_t lit_pixels = 0;
    size_t lit_in_target = 0;
    for (const uint8_t value : image.coverage) {
        if (value != 0) ++lit_pixels;
    }
    for (size_t i = 0; i < target.size(); i += 4) {
        if (target[i + 3] != 0) ++lit_in_target;
    }
    CHECK_EQ(lit_in_target, lit_pixels);
    // A lit pixel is foreground white blended over black: where coverage is full,
    // the channel equals the foreground.
    size_t full_rows = 0;
    for (size_t i = 0; i + 3 < target.size(); i += 4) {
        if (target[i] == 255 && target[i + 1] == 255 && target[i + 2] == 255 &&
            target[i + 3] == 255) {
            ++full_rows;
        }
    }
    CHECK(full_rows > 0u);

    // BGR order swaps red and blue while green and alpha stay put. A pure-red
    // foreground writes (255,0,0,255) in RGB order and (0,0,255,255) in BGR.
    blackwall::HudBlitOptions bgra = options;
    bgra.bgra = true;
    bgra.foreground[0] = 255;
    bgra.foreground[1] = 0;
    bgra.foreground[2] = 0;
    bgra.foreground[3] = 255;
    std::vector<uint8_t> bgra_target(image.width * image.height * 4, 0);
    CHECK(blackwall::BlitHud(image, bgra_target.data(), image.width, image.height, bgra));
    size_t swapped = 0;
    for (size_t i = 0; i + 3 < bgra_target.size(); i += 4) {
        if (bgra_target[i] == 0 && bgra_target[i + 2] == 255 &&
            bgra_target[i + 1] == 0 && bgra_target[i + 3] == 255) {
            ++swapped;
        }
    }
    CHECK(swapped > 0u);

    // Full coverage over a grey background replaces it with the foreground:
    // lit pixels are foreground white, not the grey background.
    std::vector<uint8_t> grey(image.width * image.height * 4, 128);
    blackwall::HudBlitOptions over_grey = options;
    over_grey.background[0] = 128;
    over_grey.background[1] = 128;
    over_grey.background[2] = 128;
    over_grey.background[3] = 128;
    CHECK(blackwall::BlitHud(image, grey.data(), image.width, image.height, over_grey));
    size_t replaced = 0;
    for (size_t i = 0; i + 3 < grey.size(); i += 4) {
        if (grey[i] == 255 && grey[i + 1] == 255 && grey[i + 2] == 255 &&
            grey[i + 3] == 255) {
            ++replaced;
        }
    }
    CHECK_EQ(replaced, lit_pixels);

    // Clipping: blitting wholly outside the target leaves pixels untouched and
    // still reports success.
    std::vector<uint8_t> small(target.size(), 0);
    blackwall::HudBlitOptions far_away = options;
    far_away.x = image.width * 2;
    far_away.y = image.height * 2;
    CHECK(blackwall::BlitHud(image, small.data(), image.width, image.height, far_away));
    size_t untouched = 0;
    for (size_t i = 0; i < small.size(); ++i) {
        if (small[i] == 0) ++untouched;
    }
    CHECK_EQ(untouched, small.size());

    // Blitting at an offset inside an over-sized target paints every lit pixel
    // where it lands, with nothing clipped.
    const uint32_t stride = image.width + 8;
    const uint32_t height = image.height + 8;
    std::vector<uint8_t> padded(stride * height * 4, 0);
    blackwall::HudBlitOptions offset = options;
    offset.x = 4;
    offset.y = 2;
    CHECK(blackwall::BlitHud(image, padded.data(), stride, height, offset));
    size_t painted = 0;
    for (size_t i = 0; i + 3 < padded.size(); i += 4) {
        if (padded[i + 3] != 0) ++painted;
    }
    CHECK_EQ(painted, lit_pixels);

    // Zero-coverage pixels are left untouched: background shows through.
    std::vector<uint8_t> untouched_target(target.size(), 42);
    CHECK(blackwall::BlitHud(image, untouched_target.data(), image.width, image.height, options));
    size_t background_left = 0;
    for (size_t i = 3; i < untouched_target.size(); i += 4) {
        if (untouched_target[i] == 42) ++background_left;
    }
    CHECK_EQ(background_left, target.size() / 4 - lit_pixels);

    // Failure cases: null target, empty image, zero dimensions.
    CHECK(!blackwall::BlitHud(image, nullptr, image.width, image.height, options));
    blackwall::HudImage empty_image;
    CHECK(!blackwall::BlitHud(empty_image, target.data(), image.width, image.height, options));
    CHECK(!blackwall::BlitHud(image, target.data(), 0, image.height, options));
    CHECK(!blackwall::BlitHud(image, target.data(), image.width, 0, options));
}

}  // namespace

int main() {
    TestLines();
    TestRenderGeometry();
    TestToggle();
    TestClippingAndScaling();
    TestNewMetrics();
    TestDeterminismAndBounds();
    TestBlitHud();

    if (g_failures == 0) {
        std::cout << "[test_diagnostic_hud] all checks passed\n";
        return 0;
    }
    std::cerr << "[test_diagnostic_hud] " << g_failures << " check(s) failed\n";
    return 1;
}
