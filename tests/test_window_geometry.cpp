// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Unit tests for the pure window clamp/centering geometry helper and headless
// visibility decisions shared by the guest user32 overrides and d3d12_xs
// PresentWindowThread.

#include "blackwall/runtime/window_geometry.h"
#include "sx_check.h"

#include <climits>
#include <cmath>

#if defined(_WIN32)
#  include <windows.h>
static_assert(blackwall::runtime::kWindowDefaultCoord == CW_USEDEFAULT);
static_assert(blackwall::runtime::kShowHide == SW_HIDE);
static_assert(blackwall::runtime::kShowMinimize == SW_MINIMIZE);
static_assert(blackwall::runtime::kShowMinNoActive == SW_SHOWMINNOACTIVE);
static_assert(blackwall::runtime::kShowForceMinimize == SW_FORCEMINIMIZE);
#endif

namespace {

using blackwall::runtime::AdjustTopLevelWindowStyle;
using blackwall::runtime::FitWindowToWorkArea;
using blackwall::runtime::IsHeadlessEnvValue;
using blackwall::runtime::kShowForceMinimize;
using blackwall::runtime::kShowHide;
using blackwall::runtime::kShowMinimize;
using blackwall::runtime::kShowMinNoActive;
using blackwall::runtime::kWindowDefaultCoord;
using blackwall::runtime::ShouldSuppressWindowShow;
using blackwall::runtime::WindowPlacement;
using blackwall::runtime::WindowRect;

void TestAlreadyFitsAndInBounds() {
    const WindowRect work{0, 0, 1920, 1040};
    const WindowPlacement p = FitWindowToWorkArea(100, 80, 1280, 720, work);
    SX_REQUIRE(!p.adjusted);
    SX_REQUIRE(p.x == 100);
    SX_REQUIRE(p.y == 80);
    SX_REQUIRE(p.width == 1280);
    SX_REQUIRE(p.height == 720);
}

void TestDefaultOriginCentersInsideWorkArea() {
    const WindowRect work{0, 0, 1920, 1040};
    const WindowPlacement p =
        FitWindowToWorkArea(kWindowDefaultCoord, kWindowDefaultCoord, 1280, 720, work);
    SX_REQUIRE(p.adjusted);
    SX_REQUIRE(p.width == 1280);
    SX_REQUIRE(p.height == 720);
    SX_REQUIRE(p.x == (1920 - 1280) / 2);
    SX_REQUIRE(p.y == (1040 - 720) / 2);
}

void TestClamp4kTo1080pPreservesAspect() {
    // Reproduces the reported 3840x2160 window on a 1920x1040 desktop work area.
    const WindowRect work{0, 0, 1920, 1040};
    const WindowPlacement p = FitWindowToWorkArea(0, 0, 3840, 2160, work);
    SX_REQUIRE(p.adjusted);
    SX_REQUIRE(p.width <= (1920 * 85) / 100);
    SX_REQUIRE(p.height <= (1040 * 85) / 100);
    SX_REQUIRE(p.height == 884);
    const double src_ratio = 3840.0 / 2160.0;
    const double dst_ratio = static_cast<double>(p.width) / static_cast<double>(p.height);
    SX_REQUIRE(std::fabs(src_ratio - dst_ratio) < 0.01);
    SX_REQUIRE(p.x == (1920 - p.width) / 2);
    SX_REQUIRE(p.y == (1040 - p.height) / 2);
}

void TestClampWiderOnly() {
    const WindowRect work{0, 0, 1000, 1000};
    const WindowPlacement p = FitWindowToWorkArea(0, 0, 2000, 500, work);
    SX_REQUIRE(p.adjusted);
    SX_REQUIRE(p.width == 850);
    SX_REQUIRE(p.height == 212);
    SX_REQUIRE(p.x == (1000 - p.width) / 2);
    SX_REQUIRE(p.y == (1000 - p.height) / 2);
}

void TestClampTallerOnly() {
    const WindowRect work{0, 0, 1000, 1000};
    const WindowPlacement p = FitWindowToWorkArea(0, 0, 500, 2000, work);
    SX_REQUIRE(p.adjusted);
    SX_REQUIRE(p.width == 212);
    SX_REQUIRE(p.height == 850);
    SX_REQUIRE(p.x == (1000 - p.width) / 2);
    SX_REQUIRE(p.y == (1000 - p.height) / 2);
}

void TestWithWindowFrame() {
    const WindowRect work{0, 0, 1920, 1040};
    const int frame_w = 16;
    const int frame_h = 39;
    // 1280x720 client fits with frame and centers outer rect.
    const WindowPlacement fit =
        FitWindowToWorkArea(kWindowDefaultCoord, kWindowDefaultCoord, 1280, 720, work,
                            frame_w, frame_h);
    SX_REQUIRE(fit.adjusted);
    SX_REQUIRE(fit.width == 1280);
    SX_REQUIRE(fit.height == 720);
    SX_REQUIRE(fit.x == (1920 - (1280 + frame_w)) / 2);
    SX_REQUIRE(fit.y == (1040 - (720 + frame_h)) / 2);

    // 3840x2160 client clamps so outer size stays within 85% of the work area.
    const WindowPlacement big =
        FitWindowToWorkArea(kWindowDefaultCoord, kWindowDefaultCoord, 3840, 2160, work,
                            frame_w, frame_h);
    SX_REQUIRE(big.adjusted);
    SX_REQUIRE(big.width + frame_w <= (1920 * 85) / 100);
    SX_REQUIRE(big.height + frame_h <= (1040 * 85) / 100);
    SX_REQUIRE(big.x == (1920 - (big.width + frame_w)) / 2);
    SX_REQUIRE(big.y == (1040 - (big.height + frame_h)) / 2);
}

void TestNonZeroWorkAreaOriginAndOutOfBounds() {
    // Secondary monitor or taskbar at left/top.
    const WindowRect work{1920, 40, 3840, 1080};
    const WindowPlacement p = FitWindowToWorkArea(0, 0, 1280, 720, work);
    SX_REQUIRE(p.adjusted);
    SX_REQUIRE(p.width == 1280);
    SX_REQUIRE(p.height == 720);
    SX_REQUIRE(p.x == 1920 + (1920 - 1280) / 2);
    SX_REQUIRE(p.y == 40 + (1040 - 720) / 2);

    // Partially off right edge re-centers into work area.
    const WindowPlacement right = FitWindowToWorkArea(3000, 100, 1280, 720, work);
    SX_REQUIRE(right.adjusted);
    SX_REQUIRE(right.x == 1920 + (1920 - 1280) / 2);
    SX_REQUIRE(right.y == 40 + (1040 - 720) / 2);
}

void TestEdgeCases() {
    const WindowRect work{0, 0, 1920, 1040};
    // Zero/negative/default dimensions are left untouched.
    SX_REQUIRE(!FitWindowToWorkArea(10, 20, 0, 720, work).adjusted);
    SX_REQUIRE(!FitWindowToWorkArea(10, 20, 1280, 0, work).adjusted);
    SX_REQUIRE(!FitWindowToWorkArea(10, 20, -100, 720, work).adjusted);
    SX_REQUIRE(!FitWindowToWorkArea(10, 20, kWindowDefaultCoord, 720, work).adjusted);
    SX_REQUIRE(!FitWindowToWorkArea(10, 20, 1280, kWindowDefaultCoord, work).adjusted);

    // Empty or inverted work area is ignored.
    const WindowRect empty{100, 100, 100, 500};
    SX_REQUIRE(!FitWindowToWorkArea(0, 0, 3840, 2160, empty).adjusted);
    const WindowRect inverted{500, 500, 100, 100};
    SX_REQUIRE(!FitWindowToWorkArea(0, 0, 3840, 2160, inverted).adjusted);

    // Tiny work area keeps output positive and inside work area bounds.
    const WindowRect tiny{0, 0, 300, 200};
    const WindowPlacement tp = FitWindowToWorkArea(0, 0, 3840, 2160, tiny);
    SX_REQUIRE(tp.adjusted);
    SX_REQUIRE(tp.width > 0 && tp.width <= 300);
    SX_REQUIRE(tp.height > 0 && tp.height <= 200);
    SX_REQUIRE(tp.x >= 0 && tp.y >= 0);

    // Huge x coordinate does not overflow when checking right/bottom edges.
    const WindowPlacement huge_x = FitWindowToWorkArea(INT_MAX - 10, 100, 1280, 720, work);
    SX_REQUIRE(huge_x.adjusted);
    SX_REQUIRE(huge_x.x == (1920 - 1280) / 2);

    // Extreme aspect ratio remains positive and bounded.
    const WindowPlacement wide = FitWindowToWorkArea(0, 0, 4000, 100, work);
    SX_REQUIRE(wide.adjusted);
    SX_REQUIRE(wide.width == 1632);
    SX_REQUIRE(wide.height >= 1 && wide.height <= 100);
}

void TestHeadlessHelpers() {
    SX_REQUIRE(!IsHeadlessEnvValue(nullptr));
    SX_REQUIRE(!IsHeadlessEnvValue(""));
    SX_REQUIRE(!IsHeadlessEnvValue("0"));
    SX_REQUIRE(!IsHeadlessEnvValue("false"));
    SX_REQUIRE(!IsHeadlessEnvValue("off"));
    SX_REQUIRE(!IsHeadlessEnvValue("no"));
    SX_REQUIRE(!IsHeadlessEnvValue("maybe"));
    SX_REQUIRE(IsHeadlessEnvValue("1"));
    SX_REQUIRE(IsHeadlessEnvValue("true"));
    SX_REQUIRE(IsHeadlessEnvValue("TRUE"));
    SX_REQUIRE(IsHeadlessEnvValue("On"));
    SX_REQUIRE(IsHeadlessEnvValue("yEs"));

    constexpr uint32_t kWsVisible = 0x10000000u;
    constexpr uint32_t kWsOverlappedWindow = 0x00CF0000u;
    SX_REQUIRE(AdjustTopLevelWindowStyle(kWsOverlappedWindow | kWsVisible, true, kWsVisible) ==
               kWsOverlappedWindow);
    SX_REQUIRE(AdjustTopLevelWindowStyle(kWsOverlappedWindow | kWsVisible, false, kWsVisible) ==
               (kWsOverlappedWindow | kWsVisible));

    // Interactive mode and null windows are never suppressed.
    SX_REQUIRE(!ShouldSuppressWindowShow(false, true, 5 /* SW_SHOW */));
    SX_REQUIRE(!ShouldSuppressWindowShow(true, false, 5 /* SW_SHOW */));
    // Hide and minimize commands pass through even when headless.
    SX_REQUIRE(!ShouldSuppressWindowShow(true, true, kShowHide));
    SX_REQUIRE(!ShouldSuppressWindowShow(true, true, kShowMinimize));
    SX_REQUIRE(!ShouldSuppressWindowShow(true, true, kShowMinNoActive));
    SX_REQUIRE(!ShouldSuppressWindowShow(true, true, kShowForceMinimize));
    // Show / restore / maximize commands are suppressed when headless.
    SX_REQUIRE(ShouldSuppressWindowShow(true, true, 1 /* SW_SHOWNORMAL */));
    SX_REQUIRE(ShouldSuppressWindowShow(true, true, 3 /* SW_SHOWMAXIMIZED */));
    SX_REQUIRE(ShouldSuppressWindowShow(true, true, 5 /* SW_SHOW */));
    SX_REQUIRE(ShouldSuppressWindowShow(true, true, 9 /* SW_RESTORE */));
    SX_REQUIRE(ShouldSuppressWindowShow(true, true, 10 /* SW_SHOWDEFAULT */));
}

}  // namespace

int main() {
    TestAlreadyFitsAndInBounds();
    TestDefaultOriginCentersInsideWorkArea();
    TestClamp4kTo1080pPreservesAspect();
    TestClampWiderOnly();
    TestClampTallerOnly();
    TestWithWindowFrame();
    TestNonZeroWorkAreaOriginAndOutOfBounds();
    TestEdgeCases();
    TestHeadlessHelpers();
    return 0;
}
