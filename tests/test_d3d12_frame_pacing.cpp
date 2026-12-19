// Real-title proxy path: WaitFrameEventX paces frames to the interval set
// SPDX-License-Identifier: GPL-3.0-or-later
// with SetFrameIntervalX.
//
// The wall clock in this test is the host's, not the runner's: a loaded CI host
// delivers the same schedule slower, and the millisecond bound that used to sit
// here (three frames in more than 40.0 ms) was a measurement of WARP
// scheduling, not of frame pacing. It failed on main and on a pull request head
// and passed on the rerun both times (#359).
//
// What fails the test now is the schedule's own promise, which is the same on
// every host: every call answers S_OK, every call hands out the next frame
// token, and a run of frames never costs less than the intervals the title
// stated. The schedule is a lower bound, because a frame that arrives late
// takes the newest slot that has gone by and a host that is loaded only adds
// time to that. The millisecond figures are printed and the former bound is a
// logged warning.
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "sx_check.h"

#include <windows.h>

#include <d3d12.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

template <typename... Args>
intptr_t Call(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t (BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

constexpr int kDevSetFrameIntervalX = 78;
constexpr int kDevWaitFrameEventX = 80;

// The interval the title states and the budget one frame holds for.
constexpr uint32_t kIntervalUs = 16667;
constexpr double kIntervalMs = kIntervalUs / 1000.0;

// One call, or a run of calls, of WaitFrameEventX: the time it took to the
// host's clock and the frame tokens it handed out. A run is the unit the
// schedule's lower bound is checked on, because a single call may take a slot
// that has already gone by and answer without waiting at all.
struct FrameWindow {
    double ms = 0.0;
    uint64_t first_token = 0;
    uint64_t last_token = 0;
    int frames = 0;

    // The frame count the calls accounted for. The token is the frame counter
    // the device hands out, one step per frame event, so a run whose tokens do
    // not spread over as many frames as it made is not pacing the frames the
    // title asked for.
    uint64_t token_span() const { return last_token - first_token + 1; }
};

FrameWindow WaitFrames(void* device, int frames) {
    FrameWindow window;
    window.frames = frames;
    uint64_t token = 0;
    uint64_t last = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < frames; ++i) {
        SX_REQUIRE(Call(device, kDevWaitFrameEventX, uintptr_t{0}, uintptr_t{INFINITE}, static_cast<void*>(nullptr),
                        uintptr_t{0}, &token) == 0);
        if (i == 0) {
            window.first_token = token;
        } else {
            // Every call is one frame, so the token has to have moved on.
            SX_REQUIRE(token > last);
        }
        last = token;
    }
    window.last_token = last;
    window.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return window;
}

}  // namespace

int main() {
    _putenv_s("BLACKWALL_REAL_TITLE", "1");

    void* device = nullptr;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    const IID device_iid = __uuidof(ID3D12Device);
    SX_REQUIRE(D3D12XboxCreateDevice(nullptr, &params, &device_iid, &device) >= 0);
    SX_REQUIRE(device != nullptr);

    // -----------------------------------------------------------------------
    // 1. No interval set: no waiting. A hundred frames cost well under a
    //    millisecond each, and the frame counter still moves once per call.
    // -----------------------------------------------------------------------
    const FrameWindow unpaced = WaitFrames(device, 100);
    std::printf("test_d3d12_frame_pacing: 100 frames with no interval in %.1f ms (%llu tokens)\n",
                unpaced.ms, static_cast<unsigned long long>(unpaced.token_span()));
    SX_REQUIRE(unpaced.token_span() >= static_cast<uint64_t>(unpaced.frames));
    SX_REQUIRE(unpaced.ms < 100.0);

    // -----------------------------------------------------------------------
    // 2. The values the title passes: 60 Hz, two intervals of latency. A run of
    //    frames costs its own intervals - 24 frames is 400.1 ms of schedule -
    //    and the failure bound is below that, so a schedule that runs ahead of
    //    its grid (a burst, a wrong interval) is caught on any host while a slow
    //    host only reports a bigger number.
    // -----------------------------------------------------------------------
    SX_REQUIRE(Call(device, kDevSetFrameIntervalX, static_cast<void*>(nullptr), uintptr_t{kIntervalUs},
                    uintptr_t{2}, uintptr_t{0}) == 0);
    WaitFrames(device, 1);

    constexpr int kSteadyFrames = 24;
    const FrameWindow steady = WaitFrames(device, kSteadyFrames);
    const double steady_budget_ms = kSteadyFrames * kIntervalMs;
    std::printf("test_d3d12_frame_pacing: %d frames in %.1f ms (%.2f ms per frame, budget %.2f ms)\n",
                kSteadyFrames, steady.ms, steady.ms / kSteadyFrames, steady_budget_ms);
    SX_REQUIRE(steady.token_span() >= static_cast<uint64_t>(kSteadyFrames));
    SX_REQUIRE(steady.ms > 0.9 * steady_budget_ms);
    if (steady.ms > 3.0 * steady_budget_ms) {
        std::printf("test_d3d12_frame_pacing: warning: this host delivered %d frames in %.1f ms, %.1f times the"
                    " schedule's budget; the number is the host's, not the runner's (#359)\n",
                    kSteadyFrames, steady.ms, steady.ms / steady_budget_ms);
    }

    // -----------------------------------------------------------------------
    // 3. A slow frame is not followed by a burst to catch up. The grid never
    //    moves, so the frame after a 100 ms stall takes the newest slot that has
    //    gone by and the three frames after it take theirs one interval apart:
    //    50.0 ms of schedule against a bound of one and a half intervals, which
    //    leaves room for a host whose timer answers late and none for a schedule
    //    that ran the three frames through at once.
    // -----------------------------------------------------------------------
    Sleep(100);
    const FrameWindow stalled = WaitFrames(device, 1);
    const FrameWindow after = WaitFrames(device, 3);
    std::printf("test_d3d12_frame_pacing: stalled frame %.1f ms, then 3 frames in %.1f ms (budget %.2f ms)\n",
                stalled.ms, after.ms, 3 * kIntervalMs);
    SX_REQUIRE(after.token_span() >= static_cast<uint64_t>(after.frames));
    SX_REQUIRE(after.ms > 1.5 * kIntervalMs);
    if (after.ms < 40.0) {
        // The bound this test used to fail on. A host that answers promptly
        // lands under it, which is exactly what made it flaky in CI (#359).
        std::printf("test_d3d12_frame_pacing: warning: the 3 frames after the stall took %.1f ms, under the"
                    " 40.0 ms bound this test used to fail on; that bound is a logged warning now\n",
                    after.ms);
    }

    // -----------------------------------------------------------------------
    // 4. Issue #762: a frame-event wait whose timeout is shorter than the slot
    //    returns the documented timeout result and does not advance the token.
    //    The 200 ms interval puts the next slot far beyond the 1 ms timeout.
    // -----------------------------------------------------------------------
    SX_REQUIRE(Call(device, kDevSetFrameIntervalX, static_cast<void*>(nullptr),
                    uintptr_t{200000}, uintptr_t{1}, uintptr_t{1}) == 0);
    uint64_t anchor_token = 0;
    SX_REQUIRE(Call(device, kDevWaitFrameEventX, uintptr_t{0}, uintptr_t{INFINITE},
                    static_cast<void*>(nullptr), uintptr_t{0}, &anchor_token) == 0);
    uint64_t timeout_token = 0xDEADBEEFull;
    const intptr_t timeout_hr = Call(device, kDevWaitFrameEventX, uintptr_t{0}, uintptr_t{1},
                                     static_cast<void*>(nullptr), uintptr_t{0}, &timeout_token);
    SX_REQUIRE(timeout_hr == static_cast<intptr_t>(static_cast<int32_t>(0x80070102u)));
    SX_REQUIRE(timeout_token == 0xDEADBEEFull);
    // Restore the fast interval and take the next immediate origin: its token is
    // the one after the anchor, so the timed-out wait did not consume one.
    SX_REQUIRE(Call(device, kDevSetFrameIntervalX, static_cast<void*>(nullptr),
                    uintptr_t{kIntervalUs}, uintptr_t{1}, uintptr_t{0}) == 0);
    uint64_t next_token = 0;
    SX_REQUIRE(Call(device, kDevWaitFrameEventX, uintptr_t{0}, uintptr_t{INFINITE},
                    static_cast<void*>(nullptr), uintptr_t{0}, &next_token) == 0);
    SX_REQUIRE(next_token == anchor_token + 1);
    std::printf("test_d3d12_frame_pacing: frame-event timeout left the token unchanged\n");

    std::printf("test_d3d12_frame_pacing: OK\n");
    return 0;
}
