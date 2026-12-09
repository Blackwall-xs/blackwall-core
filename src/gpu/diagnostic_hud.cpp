// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/diagnostic_hud.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace blackwall {
namespace {

// A 5x7 bitmap font, one byte per row, bit 4 the leftmost column. The HUD prints
// uppercase only, which is what this table carries together with digits and the
// punctuation the readout uses; anything else is drawn as '?'.
struct Glyph {
    char character;
    uint8_t rows[kHudGlyphHeight];
};

constexpr Glyph kFont[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
    {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
    {',', {0x00, 0x00, 0x00, 0x00, 0x0C, 0x04, 0x08}},
    {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}},
    {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}},
    {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
    {'+', {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}},
    {'#', {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A}},
    {'=', {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00}},
    {'(', {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}},
    {')', {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08}},
    {'[', {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E}},
    {']', {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E}},
    {'<', {0x01, 0x02, 0x04, 0x08, 0x04, 0x02, 0x01}},
    {'>', {0x10, 0x08, 0x04, 0x02, 0x04, 0x08, 0x10}},
    {'*', {0x00, 0x0A, 0x04, 0x1F, 0x04, 0x0A, 0x00}},
    {'?', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04}},
};

const uint8_t* GlyphRows(char character) {
    if (character >= 'a' && character <= 'z') character = static_cast<char>(character - 'a' + 'A');
    for (const Glyph& glyph : kFont) {
        if (glyph.character == character) return glyph.rows;
    }
    for (const Glyph& glyph : kFont) {
        if (glyph.character == '?') return glyph.rows;
    }
    return nullptr;
}

std::string Format(const char* format, ...) {
    char buffer[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    std::string text(buffer);
    for (char& c : text) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return text;
}

}  // namespace

std::vector<std::string> DiagnosticHud::FormatLines(const HudStats& stats) {
    std::vector<std::string> lines;

    lines.push_back(Format(
        "F%u %.1fMS %.1fFPS", stats.frame_index, static_cast<double>(stats.frame_ms),
        static_cast<double>(stats.fps)));

    if (stats.draw_calls != 0 || stats.presents != 0) {
        lines.push_back(Format("DRAWS %u PRESENTS %u", stats.draw_calls, stats.presents));
    }
    if (stats.shader_translations != 0 || stats.shader_fallbacks != 0 || stats.pipeline_failures != 0) {
        lines.push_back(Format(
            "SHADERS %u FALLBACKS %u FAILED %u", stats.shader_translations, stats.shader_fallbacks,
            stats.pipeline_failures));
    }
    if (stats.threads_placed != 0) {
        lines.push_back(Format(
            "CPU %uT %uP %uCCD", stats.threads_placed, stats.p_core_threads, stats.ccds_used));
    }
    if (stats.input != nullptr && stats.input[0] != '\0') {
        lines.push_back(Format("IN %s", stats.input));
    }
    return lines;
}

void DiagnosticHud::Update(const HudStats& stats) {
    if (!enabled_) return;
    stats_ = stats;
    lines_ = FormatLines(stats_);
    updated_ = true;
}

HudImage DiagnosticHud::Render() const {
    HudImage image;
    if (!enabled_ || !updated_ || lines_.empty()) return image;

    const uint32_t scale = std::max<uint32_t>(1, style_.scale);
    const uint32_t padding = style_.padding;

    size_t columns = 0;
    for (const std::string& line : lines_) {
        size_t length = line.size();
        if (style_.max_columns != 0) length = std::min<size_t>(length, style_.max_columns);
        columns = std::max(columns, length);
    }
    if (columns == 0) return image;

    const uint32_t line_rows = kHudGlyphHeight + style_.line_gap;
    const uint32_t text_width = static_cast<uint32_t>(columns) * kHudGlyphAdvance - 1;
    const uint32_t text_height =
        static_cast<uint32_t>(lines_.size()) * line_rows - style_.line_gap;

    image.width = (text_width + 2 * padding) * scale;
    image.height = (text_height + 2 * padding) * scale;
    image.stride = image.width;
    image.coverage.assign(static_cast<size_t>(image.width) * image.height, 0);

    const uint8_t lit = style_.foreground;
    const auto plot = [&](uint32_t x, uint32_t y) {
        // Every pixel is checked rather than trusted: a long line clipped by
        // the caller must never write outside the buffer.
        if (x >= image.width || y >= image.height) return;
        image.coverage[static_cast<size_t>(y) * image.stride + x] = lit;
    };

    for (size_t line_index = 0; line_index < lines_.size(); ++line_index) {
        const std::string& line = lines_[line_index];
        size_t length = line.size();
        if (style_.max_columns != 0) length = std::min<size_t>(length, style_.max_columns);
        for (size_t column = 0; column < length; ++column) {
            const uint8_t* rows = GlyphRows(line[column]);
            if (rows == nullptr) continue;
            for (uint32_t row = 0; row < kHudGlyphHeight; ++row) {
                for (uint32_t bit = 0; bit < kHudGlyphWidth; ++bit) {
                    if (((rows[row] >> (kHudGlyphWidth - 1 - bit)) & 1u) == 0) continue;
                    const uint32_t glyph_x =
                        padding + static_cast<uint32_t>(column) * kHudGlyphAdvance + bit;
                    const uint32_t glyph_y =
                        padding + static_cast<uint32_t>(line_index) * line_rows + row;
                    for (uint32_t dy = 0; dy < scale; ++dy) {
                        for (uint32_t dx = 0; dx < scale; ++dx) {
                            plot(glyph_x * scale + dx, glyph_y * scale + dy);
                        }
                    }
                }
            }
        }
    }
    return image;
}

}  // namespace blackwall
