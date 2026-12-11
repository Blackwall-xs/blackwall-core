// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The instant D3D12 device-lost trap (F73, issue #219).
//
// What has to hold:
//   * the message match recognizes the removal phrasing D3D12 and DXGI use
//     and ignores everything else;
//   * a real OutputDebugString with a removal message, emitted on this
//     thread, reaches the callback in the same dispatch with the message and
//     a non-empty stack of the printing thread;
//   * a debug print that does not name a removal reaches nothing;
//   * install is idempotent, remove is clean, and the trap is opt-in.

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "blackwall/runtime/device_lost_trap.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr,                                            \
                         "[f73-device-lost] FAILED: %s at %s:%d\n", #cond,  \
                         __FILE__, __LINE__);                               \
            ++g_failures;                                                   \
        }                                                                    \
    } while (0)

volatile LONG g_hits = 0;
char g_last_message[512] = {};
uint32_t g_last_thread = 0;
unsigned g_last_frames = 0;

void TrapCallback(const char* message, uint32_t thread_id,
                            const blackwall::runtime::StackFrameRecord* frames,
                            unsigned frame_count, bool /*truncated*/,
                            void* /*user*/) {
    InterlockedIncrement(&g_hits);
    if (message) {
        std::snprintf(g_last_message, sizeof(g_last_message), "%s", message);
    }
    g_last_thread = thread_id;
    g_last_frames = frame_count;
    (void)frames;
}

}  // namespace

int main() {
    using blackwall::runtime::DeviceLostTrapInstalled;
    using blackwall::runtime::DeviceLostTrapWantedByEnvironment;
    using blackwall::runtime::InstallDeviceLostTrap;
    using blackwall::runtime::MessageNamesDeviceRemoval;
    using blackwall::runtime::RemoveDeviceLostTrap;
    using blackwall::runtime::StackFrameRecord;

    // The environment switch is read, not forced: the test does not set it,
    // so it answers whatever the harness left, and the trap itself is driven
    // directly below.
    (void)DeviceLostTrapWantedByEnvironment();

    // The match.
    CHECK(MessageNamesDeviceRemoval("D3D12: Removing Device.",
                                    std::strlen("D3D12: Removing Device.")));
    CHECK(MessageNamesDeviceRemoval(
        "dxgi: device removed, reason 0x887A0005",
        std::strlen("dxgi: device removed, reason 0x887A0005")));
    CHECK(MessageNamesDeviceRemoval("D3D12 device-lost (REMOVED)",
                                    std::strlen("D3D12 device-lost (REMOVED)")));
    CHECK(!MessageNamesDeviceRemoval("D3D12: shader compiled",
                                     std::strlen("D3D12: shader compiled")));
    CHECK(!MessageNamesDeviceRemoval("", 0));
    CHECK(!MessageNamesDeviceRemoval(nullptr, 5));

    // Install: a null callback is refused; a real one sticks; a second
    // install is refused rather than doubled.
    CHECK(!InstallDeviceLostTrap(nullptr, nullptr));
    CHECK(!DeviceLostTrapInstalled());
    CHECK(InstallDeviceLostTrap(&TrapCallback, nullptr));
    CHECK(DeviceLostTrapInstalled());
    CHECK(!InstallDeviceLostTrap(&TrapCallback, nullptr));

    // The trap must be silent for unrelated debug output.
    OutputDebugStringA("D3D12: shader compiled ok");
    Sleep(100);
    CHECK(g_hits == 0);

    // The real path: a removal message on this thread. The callback runs in
    // the same exception dispatch, on the printing thread, with its stack.
    OutputDebugStringA("D3D12: Removing Device. Next call will fail.");
    // The vectored handler is synchronous; by the time OutputDebugString
    // returned the callback has already run.
    CHECK(g_hits == 1);
    CHECK(g_last_frames > 0);
    CHECK(g_last_thread == GetCurrentThreadId());
    CHECK(std::strstr(g_last_message, "Removing Device") != nullptr);

    // A wide-string removal message takes the same path.
    OutputDebugStringW(L"D3D12: Removing Device. (wide)");
    CHECK(g_hits == 2);

    // Another unrelated print stays silent.
    OutputDebugStringA("all good here");
    CHECK(g_hits == 2);

    RemoveDeviceLostTrap();
    CHECK(!DeviceLostTrapInstalled());
    // After removal nothing fires.
    OutputDebugStringA("D3D12: Removing Device. (after remove)");
    CHECK(g_hits == 2);

    if (g_failures != 0) {
        std::fprintf(stderr, "[f73-device-lost] %d failure(s)\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "[f73-device-lost] ok\n");
    return 0;
}
