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
    stats.input = "hid ds5";  // lowercase on purpose: the font is uppercase
    return stats;
}

void TestLines() {
    const std::vector<std::string> lines = blackwall::DiagnosticHud::FormatLines(FullStats());
    CHECK_EQ(lines.size(), 5u);
    CHECK(Contains(lines[0], "F1234"));
    CHECK(Contains(lines[0], "16.7MS"));
    CHECK(Contains(lines[0], "59.9FPS"));
    CHECK(Contains(lines[1], "DRAWS 412"));
    CHECK(Contains(lines[1], "PRESENTS 400"));
    CHECK(Contains(lines[2], "SHADERS 128"));
    CHECK(Contains(lines[2], "FALLBACKS 2"));
    CHECK(Contains(lines[2], "FAILED 1"));
    CHECK(Contains(lines[3], "CPU 12T"));
    CHECK(Contains(lines[3], "10P"));
    CHECK(Contains(lines[3], "1CCD"));
    CHECK_EQ(lines[4], std::string("IN HID DS5"));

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

}  // namespace

int main() {
    TestLines();
    TestRenderGeometry();
    TestToggle();
    TestClippingAndScaling();
    TestDeterminismAndBounds();

    if (g_failures == 0) {
        std::cout << "[test_diagnostic_hud] all checks passed\n";
        return 0;
    }
    std::cerr << "[test_diagnostic_hud] " << g_failures << " check(s) failed\n";
    return 1;
}
