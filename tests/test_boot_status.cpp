// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1237: the pre-first-frame window status formatting and switch.
// Device-free: the timer and window attach are Windows-only and are not
// exercised here; the title and line formatters and the process-wide phase are.

#include "blackwall/runtime/boot_status.h"
#include "sx_check.h"

#include <cstdlib>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

#if defined(_WIN32)
HWND FindBootOverlayWindow() {
    return FindWindowExA(nullptr, nullptr, "BlackwallBootStatusOverlay", nullptr);
}

template <typename Predicate>
bool WaitUntil(DWORD timeout_ms, Predicate predicate) {
    for (DWORD waited = 0; waited <= timeout_ms; waited += 20) {
        if (predicate()) return true;
        Sleep(20);
    }
    return predicate();
}

HWND CreateVisibleTargetWindow(const char* class_name) {
    WNDCLASSEXA wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = class_name;
    const ATOM atom = RegisterClassExA(&wc);
    SX_REQUIRE(atom != 0);
    const HWND hwnd = CreateWindowExA(0, class_name, blackwall::runtime::kBootStatusBaseTitle,
                                      WS_POPUP | WS_VISIBLE, 0, 0, 320, 200, nullptr, nullptr,
                                      wc.hInstance, nullptr);
    SX_REQUIRE(hwnd != nullptr);
    return hwnd;
}
#endif

void TestTitleAfterFirstFrame() {
    blackwall::runtime::BootStatusSnapshot snapshot;
    snapshot.phase = blackwall::runtime::BootStatusPhase::Guest;
    snapshot.first_frame_presented = true;
    snapshot.pipelines_created = 99;
    snapshot.removal_reason = static_cast<int32_t>(0x887A0005u);
    SX_REQUIRE(blackwall::runtime::FormatBootStatusTitle(snapshot) ==
               blackwall::runtime::kBootStatusBaseTitle);
    SX_REQUIRE(blackwall::runtime::FormatBootStatusLine(snapshot).empty());
}

void TestTitleBeforeFirstFrame() {
    blackwall::runtime::BootStatusSnapshot snapshot;
    snapshot.phase = blackwall::runtime::BootStatusPhase::Guest;
    snapshot.pipelines_created = 12;
    snapshot.pipelines_refused = 1;
    snapshot.com_reused = 3;
    snapshot.com_swept = 0;
    const std::string title = blackwall::runtime::FormatBootStatusTitle(snapshot);
    SX_REQUIRE(title ==
               "Blackwall - Xbox Series X|S - guest | pipeline created/refused 12/1 | "
               "com reuse/sweep 3/0");
    SX_REQUIRE(blackwall::runtime::FormatBootStatusLine(snapshot) ==
               "guest | pipeline created/refused 12/1 | com reuse/sweep 3/0");
}

void TestRemovalReasonIsShown() {
    blackwall::runtime::BootStatusSnapshot snapshot;
    snapshot.phase = blackwall::runtime::BootStatusPhase::Prepare;
    snapshot.pipelines_created = 5;
    snapshot.pipelines_refused = 2;
    snapshot.com_reused = 4;
    snapshot.com_swept = 1;
    snapshot.removal_reason = static_cast<int32_t>(0x887A0005u);
    const std::string line = blackwall::runtime::FormatBootStatusLine(snapshot);
    SX_REQUIRE(line ==
               "prepare | pipeline created/refused 5/2 | com reuse/sweep 4/1 | "
               "removed 0x887A0005");
}

void TestPhaseNames() {
    SX_REQUIRE(std::string(blackwall::runtime::BootStatusPhaseName(
                   blackwall::runtime::BootStatusPhase::Boot)) == "boot");
    SX_REQUIRE(std::string(blackwall::runtime::BootStatusPhaseName(
                   blackwall::runtime::BootStatusPhase::Inspect)) == "inspect");
    SX_REQUIRE(std::string(blackwall::runtime::BootStatusPhaseName(
                   blackwall::runtime::BootStatusPhase::Prepare)) == "prepare");
    SX_REQUIRE(std::string(blackwall::runtime::BootStatusPhaseName(
                   blackwall::runtime::BootStatusPhase::Map)) == "map");
    SX_REQUIRE(std::string(blackwall::runtime::BootStatusPhaseName(
                   blackwall::runtime::BootStatusPhase::Guest)) == "guest");
    SX_REQUIRE(std::string(blackwall::runtime::BootStatusPhaseName(
                   blackwall::runtime::BootStatusPhase::Spawn)) == "spawn");
    SX_REQUIRE(std::string(blackwall::runtime::BootStatusPhaseName(
                   blackwall::runtime::BootStatusPhase::Wait)) == "wait");
    SX_REQUIRE(blackwall::runtime::BootStatusPhaseFromName("guest") ==
               blackwall::runtime::BootStatusPhase::Guest);
    SX_REQUIRE(blackwall::runtime::BootStatusPhaseFromName("nonsense") ==
               blackwall::runtime::BootStatusPhase::Boot);
    SX_REQUIRE(blackwall::runtime::BootStatusPhaseFromName(nullptr) ==
               blackwall::runtime::BootStatusPhase::Boot);
}

void TestProcessPhase() {
    blackwall::runtime::SetBootStatusPhase(blackwall::runtime::BootStatusPhase::Map);
    SX_REQUIRE(blackwall::runtime::CurrentBootStatusPhase() ==
               blackwall::runtime::BootStatusPhase::Map);
    blackwall::runtime::SetBootStatusPhase(blackwall::runtime::BootStatusPhase::Guest);
    SX_REQUIRE(blackwall::runtime::CurrentBootStatusPhase() ==
               blackwall::runtime::BootStatusPhase::Guest);
}

void TestSwitch() {
#if defined(_WIN32)
    _putenv_s("BLACKWALL_BOOT_STATUS", "");
    SX_REQUIRE(blackwall::runtime::BootStatusEnabled());
    _putenv_s("BLACKWALL_BOOT_STATUS", "1");
    SX_REQUIRE(blackwall::runtime::BootStatusEnabled());
    _putenv_s("BLACKWALL_BOOT_STATUS", "0");
    SX_REQUIRE(!blackwall::runtime::BootStatusEnabled());
    _putenv_s("BLACKWALL_BOOT_STATUS", "");
#else
    unsetenv("BLACKWALL_BOOT_STATUS");
    SX_REQUIRE(blackwall::runtime::BootStatusEnabled());
    setenv("BLACKWALL_BOOT_STATUS", "1", 1);
    SX_REQUIRE(blackwall::runtime::BootStatusEnabled());
    setenv("BLACKWALL_BOOT_STATUS", "0", 1);
    SX_REQUIRE(!blackwall::runtime::BootStatusEnabled());
    unsetenv("BLACKWALL_BOOT_STATUS");
#endif
}

void TestOverlayStatusWindow() {
#if defined(_WIN32)
    // Issue #1247: AttachBootStatusToWindow starts a runtime-owned topmost
    // overlay that covers the screen with the black status surface, carries
    // the live status title and destroys itself once the target window goes
    // away, instead of relying on a guest-window subclass that may not paint.
    _putenv_s("BLACKWALL_BOOT_STATUS", "");
    _putenv_s("BLACKWALL_HEADLESS", "");
    blackwall::runtime::SetBootStatusPhase(blackwall::runtime::BootStatusPhase::Boot);
    SX_REQUIRE(FindBootOverlayWindow() == nullptr);
    const char* class_name = "BlackwallBootStatusOverlayTarget";
    const HWND target = CreateVisibleTargetWindow(class_name);
    blackwall::runtime::AttachBootStatusToWindow(target);
    HWND overlay = nullptr;
    SX_REQUIRE(WaitUntil(3000, [&]() {
        overlay = FindBootOverlayWindow();
        return overlay != nullptr && IsWindowVisible(overlay);
    }));
    SX_REQUIRE((GetWindowLongPtrA(overlay, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
    SX_REQUIRE(WaitUntil(3000, [&]() {
        char title[256] = {};
        if (GetWindowTextA(overlay, title, static_cast<int>(sizeof(title))) <= 0) return false;
        return std::string(title).rfind(
                   "Blackwall - Xbox Series X|S - boot | pipeline created/refused ", 0) == 0;
    }));
    RECT overlay_rect = {};
    SX_REQUIRE(GetWindowRect(overlay, &overlay_rect));
    SX_REQUIRE(overlay_rect.right - overlay_rect.left == GetSystemMetrics(SM_CXSCREEN));
    SX_REQUIRE(overlay_rect.bottom - overlay_rect.top == GetSystemMetrics(SM_CYSCREEN));
    SX_REQUIRE(DestroyWindow(target) != 0);
    SX_REQUIRE(WaitUntil(3000, []() { return FindBootOverlayWindow() == nullptr; }));
    UnregisterClassA(class_name, GetModuleHandleA(nullptr));
#endif
}

void TestHeadlessSuppressesOverlay() {
#if defined(_WIN32)
    // Issue #1247 and #1274: a headless run has no visible window, so the
    // overlay is never created and the status surface stays inactive.
    _putenv_s("BLACKWALL_BOOT_STATUS", "");
    _putenv_s("BLACKWALL_HEADLESS", "1");
    SX_REQUIRE(!blackwall::runtime::BootStatusSurfaceActive());
    SX_REQUIRE(blackwall::runtime::CurrentBootStatusTitle() ==
               blackwall::runtime::kBootStatusBaseTitle);
    const char* class_name = "BlackwallBootStatusHeadlessTarget";
    const HWND target = CreateVisibleTargetWindow(class_name);
    blackwall::runtime::AttachBootStatusToWindow(target);
    Sleep(250);
    SX_REQUIRE(FindBootOverlayWindow() == nullptr);
    SX_REQUIRE(DestroyWindow(target) != 0);
    UnregisterClassA(class_name, GetModuleHandleA(nullptr));
    _putenv_s("BLACKWALL_HEADLESS", "");
    SX_REQUIRE(blackwall::runtime::BootStatusSurfaceActive());
#endif
}

void TestSwitchOffSuppressesOverlay() {
#if defined(_WIN32)
    // Exact 0 keeps the boot status off: no overlay window is created.
    _putenv_s("BLACKWALL_HEADLESS", "");
    _putenv_s("BLACKWALL_BOOT_STATUS", "0");
    SX_REQUIRE(!blackwall::runtime::BootStatusSurfaceActive());
    const char* class_name = "BlackwallBootStatusSwitchOffTarget";
    const HWND target = CreateVisibleTargetWindow(class_name);
    blackwall::runtime::AttachBootStatusToWindow(target);
    Sleep(250);
    SX_REQUIRE(FindBootOverlayWindow() == nullptr);
    SX_REQUIRE(DestroyWindow(target) != 0);
    UnregisterClassA(class_name, GetModuleHandleA(nullptr));
    _putenv_s("BLACKWALL_BOOT_STATUS", "");
#endif
}

void TestSurfacePaint() {
#if defined(_WIN32)
    // Issue #1245: the present window paints this surface directly in its own
    // window procedure, so verify the exact paint path turns a white surface
    // black and draws the logo and status line, and that exact 0 turns it off.
    _putenv_s("BLACKWALL_BOOT_STATUS", "");
    _putenv_s("BLACKWALL_HEADLESS", "");
    blackwall::runtime::SetBootStatusPhase(blackwall::runtime::BootStatusPhase::Guest);
    SX_REQUIRE(blackwall::runtime::BootStatusSurfaceActive());
    const std::string title = blackwall::runtime::CurrentBootStatusTitle();
    SX_REQUIRE(title.rfind("Blackwall - Xbox Series X|S - guest | pipeline created/refused ", 0) == 0);

    HDC screen = GetDC(nullptr);
    SX_REQUIRE(screen != nullptr);
    HDC memory = CreateCompatibleDC(screen);
    SX_REQUIRE(memory != nullptr);
    HBITMAP bitmap = CreateCompatibleBitmap(screen, 320, 200);
    SX_REQUIRE(bitmap != nullptr);
    const HGDIOBJ old_bitmap = SelectObject(memory, bitmap);
    RECT all = {0, 0, 320, 200};
    HBRUSH white = CreateSolidBrush(RGB(255, 255, 255));
    FillRect(memory, &all, white);
    DeleteObject(white);
    SX_REQUIRE(blackwall::runtime::PaintBootStatusSurface(memory, 320, 200));
    SX_REQUIRE(GetPixel(memory, 4, 4) == RGB(0, 0, 0));
    int non_black = 0;
    for (int y = 0; y < 200; y += 4) {
        for (int x = 0; x < 320; x += 4) {
            const COLORREF pixel = GetPixel(memory, x, y);
            if (pixel != RGB(0, 0, 0) && pixel != CLR_INVALID) ++non_black;
        }
    }
    SX_REQUIRE(non_black > 0);

    _putenv_s("BLACKWALL_BOOT_STATUS", "0");
    SX_REQUIRE(!blackwall::runtime::BootStatusSurfaceActive());
    SX_REQUIRE(!blackwall::runtime::PaintBootStatusSurface(memory, 320, 200));
    _putenv_s("BLACKWALL_BOOT_STATUS", "");
    SX_REQUIRE(blackwall::runtime::BootStatusSurfaceActive());

    SelectObject(memory, old_bitmap);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
#endif
}

}  // namespace

int main() {
#if defined(_WIN32)
    _putenv_s("BLACKWALL_HEADLESS", "");
    _putenv_s("BLACKWALL_BOOT_STATUS", "");
#endif
    TestTitleAfterFirstFrame();
    TestTitleBeforeFirstFrame();
    TestRemovalReasonIsShown();
    TestPhaseNames();
    TestProcessPhase();
    TestSwitch();
    TestOverlayStatusWindow();
    TestHeadlessSuppressesOverlay();
    TestSwitchOffSuppressesOverlay();
    TestSurfacePaint();
    return 0;
}
