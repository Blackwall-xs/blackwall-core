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
static_assert((WS_POPUP & WS_CAPTION) == 0);
static_assert(WS_POPUP == static_cast<DWORD>(0x80000000u));
static_assert(WS_VISIBLE == static_cast<DWORD>(0x10000000u));
static_assert(WS_CAPTION == static_cast<DWORD>(0x00C00000u));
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

void TestBorderlessFullscreenKeptOnMonitor() {
    // WS_POPUP 1920x1080 at (0,0) covering a 1920x1080 screen (taskbar below)
    // must not shrink: borderless requests inside the monitor stay untouched.
    const WindowRect work{0, 0, 1920, 1040};
    const WindowRect monitor{0, 0, 1920, 1080};
    const WindowPlacement popup =
        FitWindowToWorkArea(0, 0, 1920, 1080, work, 0, 0, monitor, /*borderless=*/true);
    SX_REQUIRE(!popup.adjusted);
    SX_REQUIRE(popup.x == 0);
    SX_REQUIRE(popup.y == 0);
    SX_REQUIRE(popup.width == 1920);
    SX_REQUIRE(popup.height == 1080);

    // The same request on the work area of a smaller monitor still stays.
    const WindowPlacement fit_exact =
        FitWindowToWorkArea(0, 0, 1920, 1040, work, 0, 0, monitor, true);
    SX_REQUIRE(!fit_exact.adjusted);
    SX_REQUIRE(fit_exact.width == 1920);
    SX_REQUIRE(fit_exact.height == 1040);

    // A captioned request of the same fullscreen size is not protected: it
    // clamps to 85% of the work area and centers there.
    const WindowPlacement captioned =
        FitWindowToWorkArea(0, 0, 1920, 1080, work, 0, 0, monitor, false);
    SX_REQUIRE(captioned.adjusted);
    SX_REQUIRE(captioned.width == 1571);
    SX_REQUIRE(captioned.height == 884);
    SX_REQUIRE(captioned.x == (1920 - captioned.width) / 2);
    SX_REQUIRE(captioned.y == (1040 - captioned.height) / 2);
}

void TestCaptionedFitKeepsRequestedSize() {
    // Captioned windows that already fit inside the work area keep their
    // requested size; only oversized requests are clamped to 85%.
    const WindowRect work{0, 0, 1920, 1040};
    const WindowRect monitor{0, 0, 1920, 1080};
    const WindowPlacement fits = FitWindowToWorkArea(160, 70, 1600, 900, work, 0, 0,
                                                     monitor, false);
    SX_REQUIRE(!fits.adjusted);
    SX_REQUIRE(fits.x == 160);
    SX_REQUIRE(fits.y == 70);
    SX_REQUIRE(fits.width == 1600);
    SX_REQUIRE(fits.height == 900);

    // Even the full work-area size itself is allowed when it fits.
    const WindowPlacement full = FitWindowToWorkArea(0, 0, 1920, 1040, work, 0, 0,
                                                     monitor, false);
    SX_REQUIRE(!full.adjusted);

    // The same client size framed with an OVERLAPPEDWINDOW border would not
    // fit, so it clamps to the 85% budget.
    const int frame_w = 16;
    const int frame_h = 39;
    const WindowPlacement framed = FitWindowToWorkArea(0, 0, 1920, 1040, work, frame_w,
                                                       frame_h, monitor, false);
    SX_REQUIRE(framed.adjusted);
    SX_REQUIRE(framed.width + frame_w <= (1920 * 85) / 100);
    SX_REQUIRE(framed.height + frame_h <= (1040 * 85) / 100);
    SX_REQUIRE(framed.x == (1920 - (framed.width + frame_w)) / 2);
    SX_REQUIRE(framed.y == (1040 - (framed.height + frame_h)) / 2);
}

void TestOversizedBorderlessStillClamps() {
    // The borderless protection only covers requests that fit the monitor; a
    // borderless window larger than its monitor still shrinks to 85%.
    const WindowRect work{0, 0, 1920, 1040};
    const WindowRect monitor{0, 0, 1920, 1080};
    const WindowPlacement big = FitWindowToWorkArea(0, 0, 3840, 2160, work, 0, 0,
                                                    monitor, true);
    SX_REQUIRE(big.adjusted);
    SX_REQUIRE(big.width <= (1920 * 85) / 100);
    SX_REQUIRE(big.height == 884);

    // A request that hangs partly off the monitor is not contained either.
    const WindowPlacement off = FitWindowToWorkArea(100, 0, 1920, 1080, work, 0, 0,
                                                    monitor, true);
    SX_REQUIRE(off.adjusted);
    SX_REQUIRE(off.width == 1571);
    SX_REQUIRE(off.height == 884);
    SX_REQUIRE(off.x == (1920 - off.width) / 2);
}

void TestBorderlessWithoutMonitorInfoFallsBackToWork() {
    // No monitor bounds available (monitor query failed): the borderless
    // protection is skipped and the request is judged against the work area.
    const WindowRect work{0, 0, 1920, 1040};
    const WindowRect no_monitor{};
    const WindowPlacement p = FitWindowToWorkArea(0, 0, 1920, 1080, work, 0, 0,
                                                  no_monitor, true);
    SX_REQUIRE(p.adjusted);
    SX_REQUIRE(p.width == 1571);
    SX_REQUIRE(p.height == 884);
    SX_REQUIRE(p.x == (1920 - p.width) / 2);
    SX_REQUIRE(p.y == (1040 - p.height) / 2);
}

void TestBorderlessSecondMonitorPlacement() {
    // Multi-monitor hosts: a borderless window placed on the secondary
    // monitor stays untouched there instead of being pulled to the primary.
    const WindowRect monitor{1920, 0, 3840, 1080};
    const WindowRect work{1920, 0, 3840, 1040};
    const WindowPlacement kept = FitWindowToWorkArea(1920, 0, 1920, 1040, work, 0, 0,
                                                     monitor, true);
    SX_REQUIRE(!kept.adjusted);
    SX_REQUIRE(kept.x == 1920);
    SX_REQUIRE(kept.y == 0);
    SX_REQUIRE(kept.width == 1920);
    SX_REQUIRE(kept.height == 1040);

    // The same request judged against only the primary monitor is not
    // contained there, so it is brought back onto the primary work area at
    // its unshrunk size (1920x1040 still fits the primary).
    const WindowRect prim_monitor{0, 0, 1920, 1080};
    const WindowRect prim_work{0, 0, 1920, 1040};
    const WindowPlacement moved = FitWindowToWorkArea(1920, 0, 1920, 1040, prim_work,
                                                      0, 0, prim_monitor, true);
    SX_REQUIRE(moved.adjusted);
    SX_REQUIRE(moved.x == 0);
    SX_REQUIRE(moved.y == 0);
    SX_REQUIRE(moved.width == 1920);
    SX_REQUIRE(moved.height == 1040);
}

void TestHeadlessOwnedPopupStyle() {
    // Owned popups keep their WS_POPUP bits and lose only WS_VISIBLE when
    // headless. The caller runs AdjustTopLevelWindowStyle before the
    // owned/child early return, so owned top-level windows stay hidden too.
    constexpr uint32_t kWaPopup = 0x80000000u;
    constexpr uint32_t kWaCaption = 0x00C00000u;
    constexpr uint32_t kWaVisible = 0x10000000u;
    SX_REQUIRE(AdjustTopLevelWindowStyle(kWaPopup | kWaVisible, true, kWaVisible) ==
               kWaPopup);
    SX_REQUIRE(AdjustTopLevelWindowStyle(kWaPopup | kWaVisible, false, kWaVisible) ==
               (kWaPopup | kWaVisible));
    // Captioned owned windows behave the same: caption kept, visibility gone.
    SX_REQUIRE(AdjustTopLevelWindowStyle(kWaPopup | kWaCaption | kWaVisible, true,
                                         kWaVisible) == (kWaPopup | kWaCaption));
    SX_REQUIRE(AdjustTopLevelWindowStyle(kWaCaption | kWaVisible, true, kWaVisible) ==
               kWaCaption);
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
    TestBorderlessFullscreenKeptOnMonitor();
    TestCaptionedFitKeepsRequestedSize();
    TestOversizedBorderlessStillClamps();
    TestBorderlessWithoutMonitorInfoFallsBackToWork();
    TestBorderlessSecondMonitorPlacement();
    TestHeadlessOwnedPopupStyle();
    TestHeadlessHelpers();
    return 0;
}
