// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F21: the present schedule as a title meets it. The unit half
// (`test_present_pacing`) drives the schedule with an injected clock and no
// device; this one drives the same schedule through the guest COM path - a WARP
// device, a queue, a frame texture and `PresentX` - and reads the telemetry the
// ABI hands out. Two clocks are compared: the runner's high-resolution timer
// (`BLACKWALL_PRESENT_VSYNC=0`) and the display's own vblank, when this host's
// output answers `IDXGIOutput::WaitForVBlank` at all.

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "sx_check.h"

#include <windows.h>

#include <d3d12.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

template <typename... Args>
intptr_t Call(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

constexpr int kRelease = 2;
constexpr int kDevCreateCommandQueue = 8;
constexpr int kDevCreateCommittedResource = 27;
constexpr int kDevSetFrameIntervalX = 78;
constexpr int kDevWaitFrameEventX = 80;
constexpr int kQueuePresentX = 30;

int64_t NowUs() {
    static const int64_t freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return (now.QuadPart * 1000000) / freq;
}

void SetEnv(const char* name, const char* value) {
    _putenv_s(name, value);
}

D3D12XBOX_PRESENT_PACING_STATS PacingStats() {
    D3D12XBOX_PRESENT_PACING_STATS stats{};
    SX_REQUIRE(D3D12XboxGetPresentPacingStats(&stats) == 0);
    return stats;
}

}  // namespace

int main() {
    _putenv_s("BLACKWALL_REAL_TITLE", "1");

    // The device, a queue and the frame texture a title presents: the first
    // PresentX makes the swap chain, which is what names the output the schedule
    // can hand a frame to.
    void* device = nullptr;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    const IID device_iid = __uuidof(ID3D12Device);
    SX_REQUIRE(D3D12XboxCreateDevice(nullptr, &params, &device_iid, &device) >= 0);
    SX_REQUIRE(device != nullptr);

    void* queue = nullptr;
    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    SX_REQUIRE(Call(device, kDevCreateCommandQueue, &qdesc, static_cast<void*>(nullptr), &queue) == 0);
    SX_REQUIRE(queue != nullptr);

    D3D12_RESOURCE_DESC texture_desc = {};
    texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture_desc.Width = 256;
    texture_desc.Height = 144;
    texture_desc.DepthOrArraySize = 1;
    texture_desc.MipLevels = 1;
    texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture_desc.SampleDesc.Count = 1;
    texture_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    void* frame = nullptr;
    SX_REQUIRE(Call(device, kDevCreateCommittedResource, &heap, uintptr_t{0}, &texture_desc,
                    static_cast<uintptr_t>(D3D12_RESOURCE_STATE_COMMON), static_cast<void*>(nullptr),
                    static_cast<void*>(nullptr), &frame) == 0);
    SX_REQUIRE(frame != nullptr);

    // The plane block as the title passes it: the second quadword is a count, the
    // third the resource to show.
    uint64_t plane[8] = {};
    plane[1] = 1;
    plane[2] = reinterpret_cast<uint64_t>(frame);

    auto present = [&] {
        return Call(queue, kQueuePresentX, uintptr_t{1}, plane, static_cast<void*>(nullptr)) == 0;
    };
    auto set_interval = [&](uint32_t interval_us) {
        return Call(device, kDevSetFrameIntervalX, static_cast<void*>(nullptr),
                    static_cast<uintptr_t>(interval_us), uintptr_t{1}, uintptr_t{0}) == 0;
    };

    // -----------------------------------------------------------------------
    // 1. The runner's own timer holds the frame: eight presents take seven
    //    intervals, and the telemetry says so.
    // -----------------------------------------------------------------------
    // The first present is the one that makes the window and the swap chain, so
    // it is spent before anything is measured: what is timed here is the
    // schedule, not the cost of standing the output up.
    SetEnv("BLACKWALL_PRESENT_VSYNC", "0");
    SX_REQUIRE(set_interval(16667));
    SX_REQUIRE(present());
    SX_REQUIRE(D3D12XboxResetPresentPacingStats() == 0);

    constexpr int kFrames = 8;
    const int64_t timer_start = NowUs();
    for (int i = 0; i < kFrames; ++i) SX_REQUIRE(present());
    const int64_t timer_elapsed = NowUs() - timer_start;

    const D3D12XBOX_PRESENT_PACING_STATS timer_stats = PacingStats();
    std::printf("[test_d3d12_present_pacing] timer: %lld us over %d frames, waits=%llu,"
                " missed=%llu, late=%llu, avg latency=%llu us, budget=%u us, refresh=%u Hz\n",
                static_cast<long long>(timer_elapsed), kFrames,
                static_cast<unsigned long long>(timer_stats.SoftwareWaits),
                static_cast<unsigned long long>(timer_stats.MissedFrames),
                static_cast<unsigned long long>(timer_stats.LateFrames),
                static_cast<unsigned long long>(timer_stats.AveragePresentLatencyUs),
                timer_stats.PacingBudgetUs, timer_stats.RefreshHz);

    SX_REQUIRE(timer_stats.FramesPresented == static_cast<uint64_t>(kFrames));
    SX_REQUIRE(timer_stats.FramesRefused == 0);
    SX_REQUIRE(timer_stats.PacingBudgetUs == 16667u);
    SX_REQUIRE(timer_stats.HardwareVblank == 0);
    SX_REQUIRE(timer_stats.VblankWaits == 0);
    SX_REQUIRE(timer_stats.PacingHeldBy == 1u);  // PacingPath::SoftwareTimer
    // Every frame but the schedule's origin was held to a slot.
    SX_REQUIRE(timer_stats.SoftwareWaits >= static_cast<uint64_t>(kFrames - 1));
    SX_REQUIRE(timer_stats.MissedFrames == 0);
    // Seven intervals is 116.7 ms; the schedule is a lower bound, and it is
    // allowed to be slower than its own slots because the presents have work.
    SX_REQUIRE(timer_elapsed >= 7 * 16667 - 2000);
    SX_REQUIRE(timer_stats.MaxPresentLatencyUs >= timer_stats.LastPresentLatencyUs);
    SX_REQUIRE(timer_stats.AveragePresentLatencyUs <= timer_stats.MaxPresentLatencyUs);

    // -----------------------------------------------------------------------
    // 2. The display's vblank, when the swap chain's output answers one. The
    //    interval is restated so the schedule is configured again with the
    //    switch that has just been turned back on.
    // -----------------------------------------------------------------------
    SetEnv("BLACKWALL_PRESENT_VSYNC", "1");
    SX_REQUIRE(set_interval(16667));
    SX_REQUIRE(D3D12XboxResetPresentPacingStats() == 0);

    const int64_t vblank_start = NowUs();
    for (int i = 0; i < 4; ++i) SX_REQUIRE(present());
    const int64_t vblank_elapsed = NowUs() - vblank_start;
    const D3D12XBOX_PRESENT_PACING_STATS vblank_stats = PacingStats();

    const uint64_t paced = vblank_stats.VblankWaits + vblank_stats.SoftwareWaits;
    std::printf("[test_d3d12_present_pacing] vsync: %lld us over 4 frames, vblank waits=%llu,"
                " timer waits=%llu, failures=%llu, hardware=%u\n",
                static_cast<long long>(vblank_elapsed),
                static_cast<unsigned long long>(vblank_stats.VblankWaits),
                static_cast<unsigned long long>(vblank_stats.SoftwareWaits),
                static_cast<unsigned long long>(vblank_stats.VblankFailures),
                vblank_stats.HardwareVblank);
    SX_REQUIRE(vblank_stats.FramesPresented == 4);
    SX_REQUIRE(vblank_stats.MissedFrames == 0);
    // Each frame is held by exactly one clock, never by both, and the schedule's
    // origin takes its slot without waiting for one.
    SX_REQUIRE(paced >= 3 && paced <= 4);
    if (vblank_stats.HardwareVblank != 0) {
        SX_REQUIRE(vblank_stats.VblankWaits == 4);
        SX_REQUIRE(vblank_stats.SoftwareWaits == 0);
        SX_REQUIRE(vblank_stats.PacingHeldBy == 2u);  // PacingPath::HardwareVblank
        std::printf("[test_d3d12_present_pacing] hardware VSync held the frames\n");
    } else {
        SX_REQUIRE(vblank_stats.VblankWaits == 0);
        SX_REQUIRE(vblank_stats.SoftwareWaits >= 3);
        SX_REQUIRE(vblank_stats.PacingHeldBy == 1u);
        std::printf("[test_d3d12_present_pacing] [SKIP] this host's output answers no "
                    "WaitForVBlank, so the timer held the frames\n");
    }

    // -----------------------------------------------------------------------
    // 3. A title that waits for the frame origin and then presents is paced once:
    //    the slot WaitFrameEventX took is the one PresentX closes.
    // -----------------------------------------------------------------------
    SetEnv("BLACKWALL_PRESENT_VSYNC", "0");
    SX_REQUIRE(set_interval(16667));
    SX_REQUIRE(D3D12XboxResetPresentPacingStats() == 0);
    const int64_t loop_start = NowUs();
    uint64_t token = 0;
    for (int i = 0; i < 6; ++i) {
        SX_REQUIRE(Call(device, kDevWaitFrameEventX, uintptr_t{0}, uintptr_t{INFINITE},
                        static_cast<void*>(nullptr), uintptr_t{0}, &token) == 0);
        SX_REQUIRE(present());
    }
    const int64_t loop_elapsed = NowUs() - loop_start;
    const D3D12XBOX_PRESENT_PACING_STATS loop_stats = PacingStats();
    std::printf("[test_d3d12_present_pacing] origin+present: %lld us over 6 frames, waits=%llu\n",
                static_cast<long long>(loop_elapsed),
                static_cast<unsigned long long>(loop_stats.SoftwareWaits + loop_stats.VblankWaits));
    SX_REQUIRE(loop_stats.FramesPresented == 6);
    SX_REQUIRE(loop_stats.SoftwareWaits + loop_stats.VblankWaits == 5);
    // Five intervals, not ten: the frame origin's slot is the present's slot.
    SX_REQUIRE(loop_elapsed >= 5 * 16667 - 2000);
    SX_REQUIRE(loop_elapsed < 10 * 16667);

    // -----------------------------------------------------------------------
    // 4. No interval is no pace: a title that asks for none is presented at once.
    // -----------------------------------------------------------------------
    SX_REQUIRE(set_interval(0));
    SX_REQUIRE(D3D12XboxResetPresentPacingStats() == 0);
    const int64_t free_start = NowUs();
    for (int i = 0; i < 16; ++i) SX_REQUIRE(present());
    const int64_t free_elapsed = NowUs() - free_start;
    const D3D12XBOX_PRESENT_PACING_STATS free_stats = PacingStats();
    std::printf("[test_d3d12_present_pacing] unpaced: %lld us over 16 frames, budget=%u us\n",
                static_cast<long long>(free_elapsed), free_stats.PacingBudgetUs);
    SX_REQUIRE(free_stats.PacingBudgetUs == 0u);
    SX_REQUIRE(free_stats.FramesPresented == 16);
    SX_REQUIRE(free_stats.SoftwareWaits == 0);
    SX_REQUIRE(free_elapsed < 200000);

    // The queue goes away with its window and its swap chain.
    SX_REQUIRE(Call(queue, kRelease) == 0);

    std::printf("[test_d3d12_present_pacing] OK\n");
    return 0;
}
