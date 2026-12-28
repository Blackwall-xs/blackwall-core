// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Pure, host-independent helpers for fitting top-level runner and guest
// windows inside the desktop work area and suppressing visibility in headless
// mode. Kept header-only with no Win32 include so both the loader, the
// d3d12_xs shim, and device-free unit tests share the exact same logic.

#include <algorithm>
#include <cstdint>

namespace blackwall::runtime {

// Matches Win32 CW_USEDEFAULT ((int)0x80000000).
inline constexpr int kWindowDefaultCoord = static_cast<int>(0x80000000u);

// Maximum fraction of the desktop work area used when clamping an oversized
// top-level window.
inline constexpr int kWindowWorkAreaPercent = 85;

// Soft minimum client/window floor used when computing the clamp budget on
// normal desktop work areas.
inline constexpr int kWindowMinWidth = 320;
inline constexpr int kWindowMinHeight = 180;

// Matches Win32 SW_* commands that hide or minimize without showing a window.
inline constexpr int kShowHide = 0;
inline constexpr int kShowMinimize = 6;
inline constexpr int kShowMinNoActive = 7;
inline constexpr int kShowForceMinimize = 11;

struct WindowRect {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
};

struct WindowPlacement {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    bool adjusted = false;
};

// Matches the truthy environment-variable tokens used for BLACKWALL_HEADLESS
// ("1", "true", "on", "yes", ASCII case-insensitive).
inline bool IsHeadlessEnvValue(const char* value) noexcept {
    if (value == nullptr || *value == '\0') {
        return false;
    }
    auto eq_ignore_case = [](const char* a, const char* b) noexcept {
        while (*a != '\0' && *b != '\0') {
            char ca = *a;
            if (ca >= 'A' && ca <= 'Z') {
                ca = static_cast<char>(ca + ('a' - 'A'));
            }
            if (ca != *b) {
                return false;
            }
            ++a;
            ++b;
        }
        return *a == '\0' && *b == '\0';
    };
    return eq_ignore_case(value, "1") || eq_ignore_case(value, "true") ||
           eq_ignore_case(value, "on") || eq_ignore_case(value, "yes");
}

// Strips `ws_visible` from a top-level window style when running headless.
inline uint32_t AdjustTopLevelWindowStyle(uint32_t style, bool headless,
                                          uint32_t ws_visible) noexcept {
    return headless ? (style & ~ws_visible) : style;
}

// True when a ShowWindow call should be suppressed in headless mode.
// Hide and minimize commands still pass through so a window can be tucked away.
inline bool ShouldSuppressWindowShow(bool headless, bool has_window, int cmd_show) noexcept {
    if (!headless || !has_window) {
        return false;
    }
    return cmd_show != kShowHide && cmd_show != kShowMinimize &&
           cmd_show != kShowForceMinimize && cmd_show != kShowMinNoActive;
}

inline bool IsValidWindowRect(const WindowRect& rect) noexcept {
    return rect.right > rect.left && rect.bottom > rect.top;
}

// True when the outer rect of a window request placed at (x, y) with the given
// outer dimensions lies entirely inside `outer`. int64 math so extreme
// positions cannot overflow.
inline bool WindowRectInside(int x, int y, int64_t outer_w, int64_t outer_h,
                             const WindowRect& outer) noexcept {
    return x >= outer.left && y >= outer.top &&
           static_cast<int64_t>(x) + outer_w <= static_cast<int64_t>(outer.right) &&
           static_cast<int64_t>(y) + outer_h <= static_cast<int64_t>(outer.bottom);
}

// Fits a top-level window request to a monitor with these rules, pinned by
// tests/test_window_geometry.cpp:
//  1. A borderless (no caption) request whose outer rect already lies entirely
//     inside `monitor` is returned untouched: fullscreen-style WS_POPUP windows
//     keep covering their screen even when they exceed the 85% budget. Pass a
//     default-constructed `monitor` (or borderless=false) when no monitor info
//     is available and the protection is then skipped.
//  2. A request whose outer rect fits inside `work` keeps its requested size;
//     the 85% budget applies only to oversized requests.
//  3. Everything else (oversized or outside `work`, or a kWindowDefaultCoord
//     origin) shrinks to kWindowWorkAreaPercent of `work`, preserving aspect
//     ratio, and centers the outer window inside `work`.
//
// The 85% budget is computed against `work`, minus optional non-client frame
// dimensions `frame_w`/`frame_h`.
// Pass frame_w=0, frame_h=0 when `width`/`height` are already outer window
// dimensions; pass the border delta from AdjustWindowRect when `width`/`height`
// are desired client dimensions.
inline WindowPlacement FitWindowToWorkArea(int x, int y, int width, int height,
                                           const WindowRect& work, int frame_w = 0,
                                           int frame_h = 0,
                                           const WindowRect& monitor = {},
                                           bool borderless = false) noexcept {
    WindowPlacement out{x, y, width, height, false};
    if (width <= 0 || height <= 0 || width == kWindowDefaultCoord ||
        height == kWindowDefaultCoord) {
        return out;
    }
    const int64_t safe_frame_w = frame_w > 0 ? static_cast<int64_t>(frame_w) : 0;
    const int64_t safe_frame_h = frame_h > 0 ? static_cast<int64_t>(frame_h) : 0;
    const int64_t req_outer_w = static_cast<int64_t>(width) + safe_frame_w;
    const int64_t req_outer_h = static_cast<int64_t>(height) + safe_frame_h;

    // Rule 1: fullscreen-style borderless requests already inside the target
    // monitor stay untouched, even when they exceed the 85% budget.
    if (borderless && x != kWindowDefaultCoord && y != kWindowDefaultCoord &&
        IsValidWindowRect(monitor) &&
        WindowRectInside(x, y, req_outer_w, req_outer_h, monitor)) {
        return out;
    }

    const int64_t work_w =
        static_cast<int64_t>(work.right) - static_cast<int64_t>(work.left);
    const int64_t work_h =
        static_cast<int64_t>(work.bottom) - static_cast<int64_t>(work.top);
    if (work_w <= 0 || work_h <= 0) {
        return out;
    }

    const int64_t avail_w = std::max<int64_t>(1, work_w - safe_frame_w);
    const int64_t avail_h = std::max<int64_t>(1, work_h - safe_frame_h);

    const int64_t min_w = std::min<int64_t>(kWindowMinWidth, avail_w);
    const int64_t min_h = std::min<int64_t>(kWindowMinHeight, avail_h);
    const int64_t budget_w = (work_w * kWindowWorkAreaPercent) / 100 - safe_frame_w;
    const int64_t budget_h = (work_h * kWindowWorkAreaPercent) / 100 - safe_frame_h;
    const int64_t max_w = std::max<int64_t>(min_w, budget_w);
    const int64_t max_h = std::max<int64_t>(min_h, budget_h);

    // Rule 2 and 3: only requests that do not fit inside `work` at all are
    // clamped to the 85% budget; fitting in-bounds requests keep their size.
    const bool oversized = req_outer_w > work_w || req_outer_h > work_h;
    int64_t fit_w = width;
    int64_t fit_h = height;
    bool adjusted = false;
    if (oversized) {
        const double sx = static_cast<double>(max_w) / static_cast<double>(fit_w);
        const double sy = static_cast<double>(max_h) / static_cast<double>(fit_h);
        const double scale = sx < sy ? sx : sy;
        fit_w = std::clamp<int64_t>(static_cast<int64_t>(static_cast<double>(fit_w) * scale), 1,
                                    max_w);
        fit_h = std::clamp<int64_t>(static_cast<int64_t>(static_cast<double>(fit_h) * scale), 1,
                                    max_h);
        adjusted = true;
    }

    const int64_t outer_w = fit_w + safe_frame_w;
    const int64_t outer_h = fit_h + safe_frame_h;
    const int64_t pos_x = x;
    const int64_t pos_y = y;
    const bool out_of_bounds = adjusted || x == kWindowDefaultCoord || y == kWindowDefaultCoord ||
                               pos_x < work.left || pos_y < work.top ||
                               pos_x + outer_w > work.right || pos_y + outer_h > work.bottom;
    if (out_of_bounds) {
        const int64_t offset_x = std::max<int64_t>(0, (work_w - outer_w) / 2);
        const int64_t offset_y = std::max<int64_t>(0, (work_h - outer_h) / 2);
        out.x = static_cast<int>(static_cast<int64_t>(work.left) + offset_x);
        out.y = static_cast<int>(static_cast<int64_t>(work.top) + offset_y);
        adjusted = true;
    }
    out.width = static_cast<int>(fit_w);
    out.height = static_cast<int>(fit_h);
    out.adjusted = adjusted;
    return out;
}

}  // namespace blackwall::runtime
