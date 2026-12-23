// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F21: the present schedule as a title meets it. The unit half
// (`test_present_pacing`) drives the schedule with an injected clock and no
// device; this one drives the same schedule through the guest COM path - a WARP
// device, a queue, a frame texture and `PresentX` - and reads the telemetry the
// ABI hands out. Two clocks are compared: the runner's high-resolution timer
// (`BLACKWALL_PRESENT_VSYNC=0`) and the display's own vblank, when this host's
// output answers `IDXGIOutput::WaitForVBlank` at all.
//
// The pacing counters are the host's, not the schedule's, and this file used to
// fail on them (SoftwareWaits >= kFrames - 1, MissedFrames == 0, and an exact
// hold count of 5 in the origin+present window). A frame that arrives after its
// slot is not held - it takes the newest slot that has gone by - and a frame a
// whole slot late is counted as a missed slot instead, so a loaded host reads
// fewer holds and more misses than a quiet one. That is #365, the same class as
// #359: the assertions here are now the schedule's promise, which is the same on
// every host - no more holds than frames the schedule introduced, no more slots
// spent than the clock actually covered, and a run that costs at least the
// intervals the title asked for. The old bounds are logged warnings, and the
// figures they were drawn from are printed.

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/runtime/frame_log.h"
#include "skip_report.h"
#include "sx_check.h"

#include <windows.h>

#include <d3d12.h>

#include <process.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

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

// Issue #922: a fresh WARP process with the frame-log GPU-time switch armed.
// It presents twelve frames through the queue path so the live shim timestamp
// pair records and resolves real queue ticks; the parent reads the log after
// the process closes it.
int RunFrameGpuLiveChild(const char* path) {
    _putenv_s("BLACKWALL_REAL_TITLE", "1");
    _putenv_s("BLACKWALL_PRESENT_VSYNC", "0");
    _putenv_s("BLACKWALL_FRAME_LOG", "1");
    _putenv_s("BLACKWALL_FRAME_LOG_PATH", path);
    _putenv_s("BLACKWALL_FRAME_LOG_GPU_US", "1");

    void* device = nullptr;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    const IID device_iid = __uuidof(ID3D12Device);
    if (D3D12XboxCreateDevice(nullptr, &params, &device_iid, &device) < 0 || device == nullptr) {
        return 1;
    }
    void* queue = nullptr;
    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (Call(device, kDevCreateCommandQueue, &qdesc, static_cast<void*>(nullptr), &queue) != 0 ||
        queue == nullptr) {
        return 2;
    }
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
    if (Call(device, kDevCreateCommittedResource, &heap, uintptr_t{0}, &texture_desc,
             static_cast<uintptr_t>(D3D12_RESOURCE_STATE_COMMON), static_cast<void*>(nullptr),
             static_cast<void*>(nullptr), &frame) != 0 ||
        frame == nullptr) {
        return 3;
    }
    uint64_t plane[8] = {};
    plane[1] = 1;
    plane[2] = reinterpret_cast<uint64_t>(frame);
    if (Call(device, kDevSetFrameIntervalX, static_cast<void*>(nullptr), uintptr_t{10000},
             uintptr_t{1}, uintptr_t{0}) != 0) {
        return 4;
    }
    for (int frame_index = 0; frame_index < 12; ++frame_index) {
        if (Call(queue, kQueuePresentX, uintptr_t{1}, plane, static_cast<void*>(nullptr)) != 0) {
            return 5;
        }
    }
    Call(queue, kRelease);
    Call(device, kRelease);
    return 0;
}

// Issue #922: the live shim GPU timestamp tick source over a WARP queue, the
// [STATS] outcome field text, and the GPU block the frame log writes.
void TestLiveFrameGpuTickSource() {
    char field[96] = {};
    FormatFrameGpuTickStatsFields(field, sizeof(field), 3, 4);
    SX_REQUIRE(std::string(field) == "framegpu_ok=3 framegpu_refused=4 ");

    const std::string path = "test_d3d12_present_pacing_frame_gpu.log";
    std::remove(path.c_str());
    char self_path[MAX_PATH] = {};
    SX_REQUIRE(GetModuleFileNameA(nullptr, self_path, MAX_PATH) > 0);
    const char* child_argv[] = {self_path, "--frame-gpu-live-child", path.c_str(), nullptr};
    const int rc = static_cast<int>(_spawnv(_P_WAIT, self_path, child_argv));
    if (rc != 0) {
        std::fprintf(stderr, "[test_d3d12_present_pacing] frame gpu child exited %d\n", rc);
    }
    SX_REQUIRE(rc == 0);
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    SX_REQUIRE(!text.empty());
    std::vector<blackwall::FrameLogSample> samples;
    blackwall::FrameLogSessionSummary summary{};
    std::string error;
    SX_REQUIRE(blackwall::ParseFrameLogText(text, &samples, &summary, &error));
    SX_REQUIRE(samples.size() == 12);
    size_t with_gpu = 0;
    for (const blackwall::FrameLogSample& sample : samples) {
        if (sample.gpu_us.has_value()) {
            ++with_gpu;
            SX_REQUIRE(*sample.gpu_us > 0);
        }
    }
    SX_REQUIRE(with_gpu >= 1);
    SX_REQUIRE(summary.present);
    SX_REQUIRE(summary.period.gpu_frames == with_gpu);
    SX_REQUIRE(text.find("gpu_frames=") != std::string::npos);
    std::printf("[test_d3d12_present_pacing] live frame gpu ticks: %zu of %zu records carry gpu_us,"
                " session gpu_frames=%llu\n",
                with_gpu, samples.size(),
                static_cast<unsigned long long>(summary.period.gpu_frames));
    std::remove(path.c_str());
}

}  // namespace

int main(int argc, char** argv) {
    unsigned g_skipped_parts = 0;
    if (argc >= 3 && std::strcmp(argv[1], "--frame-gpu-live-child") == 0) {
        return RunFrameGpuLiveChild(argv[2]);
    }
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

    // What the schedule promises, and only that (#365, the shape #359 set).
    //
    // `SoftwareWaits >= kFrames - 1` and `MissedFrames == 0` stood here, on the
    // reading that every frame but the origin is held and nothing is skipped.
    // Both are the host's numbers: this host reads 7 holds and 0 misses on a
    // quiet run and 1 hold with 45 misses on the same window under load, and the
    // reported flake read 6. The claims below hold on every host:
    //   - the timer never holds more frames than the schedule introduced, which
    //     is what a slot taken twice, or a hold counted twice, looks like;
    //   - the run costs the intervals it scheduled, because the grid never
    //     moves and a late frame takes a slot that has already gone by;
    //   - the slots the telemetry says went by were actually spent, because a
    //     slot only goes by once the clock has passed it;
    //   - at least one pacing counter is live, so nothing held or accounted for
    //     the frames at all.
    const uint64_t planned_slots = static_cast<uint64_t>(kFrames - 1);
    SX_REQUIRE(timer_stats.SoftwareWaits <= planned_slots);
    // Seven intervals is 116.7 ms; the schedule is a lower bound, and it is
    // allowed to be slower than its own slots because the presents have work.
    SX_REQUIRE(timer_elapsed >= 7 * 16667 - 2000);
    SX_REQUIRE(timer_elapsed + 2000 >=
               static_cast<int64_t>(planned_slots + timer_stats.MissedFrames) * 16667);
    SX_REQUIRE(timer_stats.SoftwareWaits + timer_stats.LateFrames + timer_stats.MissedFrames > 0);
    if (timer_stats.SoftwareWaits < planned_slots || timer_stats.MissedFrames != 0) {
        // The bound this test used to fail on. Under load it reads one hold and
        // tens of misses on this host, which is the host, not the schedule.
        std::printf("[test_d3d12_present_pacing] warning: the timer held %llu of the %llu frames"
                    " after the origin and %llu slots went by; the former bounds were holds >= %llu"
                    " and misses == 0 (#365)\n",
                    static_cast<unsigned long long>(timer_stats.SoftwareWaits),
                    static_cast<unsigned long long>(planned_slots),
                    static_cast<unsigned long long>(timer_stats.MissedFrames),
                    static_cast<unsigned long long>(planned_slots));
    }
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
                " timer waits=%llu, missed=%llu, late=%llu, failures=%llu, hardware=%u\n",
                static_cast<long long>(vblank_elapsed),
                static_cast<unsigned long long>(vblank_stats.VblankWaits),
                static_cast<unsigned long long>(vblank_stats.SoftwareWaits),
                static_cast<unsigned long long>(vblank_stats.MissedFrames),
                static_cast<unsigned long long>(vblank_stats.LateFrames),
                static_cast<unsigned long long>(vblank_stats.VblankFailures),
                vblank_stats.HardwareVblank);
    SX_REQUIRE(vblank_stats.FramesPresented == 4);
    // Each frame is held by at most one clock, never by both, and the schedule's
    // origin takes its slot without waiting for one: at most four holds over four
    // frames, on any host. The old floor of three holds is the host's number, so
    // it is a warning here (#365).
    SX_REQUIRE(paced <= 4);
    SX_REQUIRE(paced + vblank_stats.LateFrames + vblank_stats.MissedFrames > 0);
    if (paced < 3) {
        std::printf("[test_d3d12_present_pacing] warning: %llu of 4 frames were held and %llu"
                    " slots went by; the former bound was 3 holds on this window (#365)\n",
                    static_cast<unsigned long long>(paced),
                    static_cast<unsigned long long>(vblank_stats.MissedFrames));
    }
    if (vblank_stats.HardwareVblank != 0) {
        SX_REQUIRE(vblank_stats.VblankWaits == 4);
        SX_REQUIRE(vblank_stats.SoftwareWaits == 0);
        SX_REQUIRE(vblank_stats.PacingHeldBy == 2u);  // PacingPath::HardwareVblank
        // The grid re-anchors to the vblank each frame on this path, so what the
        // schedule owes for a missed slot is the clock it took to skip it: a slot
        // can only go by if the present work before the next frame ran past it,
        // which costs a whole interval of real time. What it does not owe is a
        // zero. Work longer than one interval skips a slot on any host, and what
        // holds these frames is the display's cadence, not the interval the title
        // stated, so no lower wall-clock bound belongs here either. One miss, one
        // interval is the same re-anchor argument #359 asserts, and it cannot
        // flake slow (#365, F1).
        SX_REQUIRE(vblank_elapsed + 2000 >=
                   static_cast<int64_t>(vblank_stats.MissedFrames) * 16667);
        if (vblank_stats.MissedFrames != 0) {
            std::printf("[test_d3d12_present_pacing] warning: %llu slots went by on the vblank"
                        " path; the former bound was misses == 0 (#365)\n",
                        static_cast<unsigned long long>(vblank_stats.MissedFrames));
        }
        std::printf("[test_d3d12_present_pacing] hardware VSync held the frames\n");
    } else {
        SX_REQUIRE(vblank_stats.VblankWaits == 0);
        SX_REQUIRE(vblank_stats.PacingHeldBy == 1u);
        // The same promise as window 1, on the timer path: four frames cost the
        // three intervals they scheduled, and the slots the telemetry says went
        // by were spent.
        SX_REQUIRE(vblank_elapsed >= 3 * 16667 - 2000);
        SX_REQUIRE(vblank_elapsed + 2000 >=
                   static_cast<int64_t>(3 + vblank_stats.MissedFrames) * 16667);
        blackwall::test::ReportSkippedPart("test_d3d12_present_pacing", "vblank-path",
                                           "this host's output answers no WaitForVBlank, so the "
                                           "timer held the frames");
        ++g_skipped_parts;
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
    // Five intervals, not ten: the frame origin's slot is the present's slot. A
    // schedule that paced the origin and the present separately would hold about
    // ten, which the ceiling on the holds catches on any host, where the old
    // exact count of five and the wall-clock ceiling below only caught it on a
    // quiet one (#365).
    const uint64_t loop_holds = loop_stats.SoftwareWaits + loop_stats.VblankWaits;
    SX_REQUIRE(loop_holds <= 5);
    SX_REQUIRE(loop_holds + loop_stats.LateFrames + loop_stats.MissedFrames > 0);
    SX_REQUIRE(loop_elapsed >= 5 * 16667 - 2000);
    if (loop_holds != 5) {
        std::printf("[test_d3d12_present_pacing] warning: %llu of the 5 slots after the origin"
                    " were held and %llu slots went by; the former bound was exactly 5 holds (#365)\n",
                    static_cast<unsigned long long>(loop_holds),
                    static_cast<unsigned long long>(loop_stats.MissedFrames));
    }
    if (loop_elapsed >= 10 * 16667) {
        // The wall clock is the host's once the presents take longer than their
        // own slots; the ceiling above is what carries the double-pacing case.
        std::printf("[test_d3d12_present_pacing] warning: 6 frames cost %.1f ms, over the 10"
                    " intervals this window used to fail on; the hold count is what bounds it now (#365)\n",
                    static_cast<double>(loop_elapsed) / 1000.0);
    }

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
    // The elapsed figure is the host's work and nothing else: an unpaced present
    // takes as long as the driver and the GPU take. The three counter assertions
    // above are what says no clock paced these frames, and a ceiling on this wall
    // clock is a host number whatever value it takes (398 740 us measured under
    // eight busy loops here, over what a 16-interval bound allows), so it is a
    // warning and never a failure (#365, F2).
    if (free_elapsed >= 200000) {
        std::printf("[test_d3d12_present_pacing] warning: 16 unpaced frames cost %.1f ms, over the"
                    " 200 ms bound this window used to fail on; the counters above bound the"
                    " window, not this clock (#365)\n",
                    static_cast<double>(free_elapsed) / 1000.0);
    }

    // -----------------------------------------------------------------------
    // 5. Issue #834: the maximum-frames cap counts presented frames and raises
    //    one stop request on the Nth. Without a runner (BLACKWALL_IN_PROCESS
    //    unset) the request stays a counter and a log line, so this process
    //    survives and reads them back through the exported cap stats; the
    //    runner's own clean wind-down is covered by test_boot_report.
    // -----------------------------------------------------------------------
    SetEnv("BLACKWALL_IN_PROCESS", "");
    SetEnv("BLACKWALL_MAX_FRAMES", "3");
    BlackwallResetFrameCapForTest();
    D3D12XBOX_FRAME_CAP_STATS cap_start{};
    SX_REQUIRE(D3D12XboxGetFrameCapStats(&cap_start) == 0);
    SX_REQUIRE(cap_start.MaxFrames == 3u);
    SX_REQUIRE(cap_start.FramesPresented == 0);
    SX_REQUIRE(cap_start.MaxFramesStops == 0);
    SX_REQUIRE(present());
    SX_REQUIRE(present());
    D3D12XBOX_FRAME_CAP_STATS cap_two{};
    SX_REQUIRE(D3D12XboxGetFrameCapStats(&cap_two) == 0);
    SX_REQUIRE(cap_two.FramesPresented == 2u);
    SX_REQUIRE(cap_two.MaxFramesStops == 0);
    SX_REQUIRE(present());  // Nth = 3: the cap stop request is raised once.
    SX_REQUIRE(present());
    SX_REQUIRE(present());
    D3D12XBOX_FRAME_CAP_STATS cap_done{};
    SX_REQUIRE(D3D12XboxGetFrameCapStats(&cap_done) == 0);
    SX_REQUIRE(cap_done.MaxFrames == 3u);
    SX_REQUIRE(cap_done.FramesPresented == 5u);
    SX_REQUIRE(cap_done.MaxFramesStops == 1u);
    std::printf("[test_d3d12_present_pacing] frame cap: limit=%u presented=%llu stops=%llu\n",
                cap_done.MaxFrames,
                static_cast<unsigned long long>(cap_done.FramesPresented),
                static_cast<unsigned long long>(cap_done.MaxFramesStops));

    // Zero, non-decimal and unset keep every cap counter at zero and the
    // present path unchanged.
    SetEnv("BLACKWALL_MAX_FRAMES", "0");
    BlackwallResetFrameCapForTest();
    SX_REQUIRE(present());
    D3D12XBOX_FRAME_CAP_STATS cap_zero{};
    SX_REQUIRE(D3D12XboxGetFrameCapStats(&cap_zero) == 0);
    SX_REQUIRE(cap_zero.MaxFrames == 0u);
    SX_REQUIRE(cap_zero.FramesPresented == 0u);
    SX_REQUIRE(cap_zero.MaxFramesStops == 0u);
    SetEnv("BLACKWALL_MAX_FRAMES", "not-a-number");
    BlackwallResetFrameCapForTest();
    SX_REQUIRE(present());
    SX_REQUIRE(D3D12XboxGetFrameCapStats(&cap_zero) == 0);
    SX_REQUIRE(cap_zero.MaxFrames == 0u);
    SX_REQUIRE(cap_zero.FramesPresented == 0u);
    SX_REQUIRE(cap_zero.MaxFramesStops == 0u);
    SetEnv("BLACKWALL_MAX_FRAMES", "");
    BlackwallResetFrameCapForTest();

    // Issue #1017: a PresentX early exit closes the pacing frame as refused
    // instead of leaving the frame slot open.
    SetEnv("BLACKWALL_PRESENT_VSYNC", "0");
    SX_REQUIRE(D3D12XboxResetPresentPacingStats() == 0);
    D3D12XBOX_PRESENT_PARAMETERS early_params{};
    early_params.Token = 1;
    SX_REQUIRE(D3D12XboxPresentXParams(0xDEADBEEFull, &early_params) == -2);
    const D3D12XBOX_PRESENT_PACING_STATS early_stats = PacingStats();
    SX_REQUIRE(early_stats.FramesPresented == 0u);
    SX_REQUIRE(early_stats.FramesRefused == 1u);

    // The queue goes away with its window and its swap chain.
    SX_REQUIRE(Call(queue, kRelease) == 0);

    // Issue #922: the live GPU timestamp tick source on a WARP queue, in a
    // fresh child process so the class B switch is read once there.
    TestLiveFrameGpuTickSource();

    if (g_skipped_parts != 0) {
        blackwall::test::ReportSkipSummary("test_d3d12_present_pacing", 5u, g_skipped_parts);
    }
    std::printf("[test_d3d12_present_pacing] OK\n");
    return 0;
}
