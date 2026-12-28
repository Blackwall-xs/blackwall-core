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

void TestAttachSetsStatusTitle() {
#if defined(_WIN32)
    // Issue #1243: the host-owned present window goes through the same attach
    // as a guest window, so a host window subclassed this way gets the status
    // title on the next tick instead of the bare base title.
    _putenv_s("BLACKWALL_BOOT_STATUS", "");
    blackwall::runtime::SetBootStatusPhase(blackwall::runtime::BootStatusPhase::Boot);
    const char* class_name = "BlackwallBootStatusTestWindow";
    WNDCLASSEXA wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = class_name;
    const ATOM atom = RegisterClassExA(&wc);
    SX_REQUIRE(atom != 0);
    const HWND hwnd = CreateWindowExA(0, class_name, blackwall::runtime::kBootStatusBaseTitle,
                                      WS_POPUP, 0, 0, 320, 200, nullptr, nullptr,
                                      wc.hInstance, nullptr);
    SX_REQUIRE(hwnd != nullptr);
    blackwall::runtime::AttachBootStatusToWindow(hwnd);
    // The status timer id is private to the runtime; post the one-second tick
    // through the public timer message the subclass handles.
    SendMessageA(hwnd, WM_TIMER, 0xB007, 0);
    char title[256] = {};
    const int length = GetWindowTextA(hwnd, title, static_cast<int>(sizeof(title)));
    SX_REQUIRE(length > 0);
    const std::string text(title);
    SX_REQUIRE(text.rfind("Blackwall - Xbox Series X|S - boot | pipeline created/refused ", 0) == 0);
    SX_REQUIRE(DestroyWindow(hwnd) != 0);
    UnregisterClassA(class_name, wc.hInstance);
#endif
}

void TestSurfacePaint() {
#if defined(_WIN32)
    // Issue #1245: the present window paints this surface directly in its own
    // window procedure, so verify the exact paint path turns a white surface
    // black and draws the logo and status line, and that exact 0 turns it off.
    _putenv_s("BLACKWALL_BOOT_STATUS", "");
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
    TestTitleAfterFirstFrame();
    TestTitleBeforeFirstFrame();
    TestRemovalReasonIsShown();
    TestPhaseNames();
    TestProcessPhase();
    TestSwitch();
    TestAttachSetsStatusTitle();
    TestSurfacePaint();
    return 0;
}
