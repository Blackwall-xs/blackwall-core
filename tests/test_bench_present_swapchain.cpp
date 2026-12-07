// M2: the ladder's present path, end to end under the D3D12 debug layer.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// `--present-swapchain` blits every ladder frame onto a DXGI back buffer before
// it presents. What goes wrong on that path is not a wrong number but a removed
// device: a frame that writes the buffer the session is still presenting, or
// that copies from a target in the wrong resource state, removes the device, and
// from then on the frames keep retiring fence values while every readback fails.
// So this test runs frames across resolution changes and across repeated
// Initialize/Shutdown cycles on both the hardware adapter and WARP, drains the
// debug layer after every frame, and asks the device itself whether it is still
// there.
#include "../src/bench/gpu_workload.h"
#include "sx_check.h"

#include <windows.h>

#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <string>

namespace {

using blackwall::bench::Resolution;
using blackwall::bench::detail::GpuBenchWorkload;
using blackwall::bench::detail::GpuDeviceDiagnostics;
using blackwall::bench::detail::GpuFrameKind;
using blackwall::bench::detail::GpuFrameResult;

// The rungs this test walks. Each one changes the internal target, so the blit,
// the upscale and the readback all change with it.
constexpr Resolution kRungs[] = {{640, 360}, {960, 540}, {1280, 720}};
constexpr Resolution kOutput{1920, 1080};
// Enough frames that a back buffer is written for its second and third turn: the
// write a chain that held one buffer could not survive, and the second present
// that would find the device already gone.
constexpr uint64_t kFramesPerRung = 12;

// The exception code the Graphics Tools debug layer raises as a continuable
// exception. It uses its own control flow rather than an HRESULT for this, and an
// unhandled one terminates the process even though nothing was denied.
constexpr DWORD kDebugLayerContinuable = 0x87D;

uint32_t g_continued_debug_layer_exceptions = 0;

LONG CALLBACK ContinueDebugLayerException(EXCEPTION_POINTERS* info) {
    if (info == nullptr || info->ExceptionRecord == nullptr ||
        info->ExceptionRecord->ExceptionCode != kDebugLayerContinuable) {
        // Everything the layer raises as a real fault is left to the process, so
        // a check that fails is a check that fails.
        return EXCEPTION_CONTINUE_SEARCH;
    }
    ++g_continued_debug_layer_exceptions;
    return EXCEPTION_CONTINUE_EXECUTION;
}

// The one place this test continues a debug layer exception: the layer raises one
// while it tears down a swap chain that has presented, on some Windows and driver
// combinations, and releasing the chain is not optional here. The handler is
// installed for that call only, so an exception anywhere else in the test is still
// a failure, and how often it was needed is in the test's own summary line.
class DebugLayerTeardownScope {
public:
    DebugLayerTeardownScope() : handler_(AddVectoredExceptionHandler(1, &ContinueDebugLayerException)) {}
    ~DebugLayerTeardownScope() {
        if (handler_ != nullptr) {
            RemoveVectoredExceptionHandler(handler_);
        }
    }

    DebugLayerTeardownScope(const DebugLayerTeardownScope&) = delete;
    DebugLayerTeardownScope& operator=(const DebugLayerTeardownScope&) = delete;

private:
    void* handler_ = nullptr;
};

// The debug layer can only be turned on before the first device of the process
// is created, and a host without the Graphics Tools feature has no layer at all.
bool EnableDebugLayer() {
    ID3D12Debug* debug = nullptr;
    if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) || debug == nullptr) {
        return false;
    }
    debug->EnableDebugLayer();
    debug->Release();
    return true;
}

// A chain a session without a display will not give the run is reported, and the
// frames present through their queue submits instead. Any other reason the
// present path is not the swap chain is a defect this test exists to catch.
bool TheSessionRefusedAChain(const std::string& fallback) {
    return fallback.find("the session refused a swap chain") != std::string::npos ||
           fallback.find("no window could be created") != std::string::npos ||
           fallback.find("no window class could be registered") != std::string::npos;
}

// What one workload cycle observed, so the caller can tell the two adapters
// apart.
struct CycleOutcome {
    bool presented_through_swapchain = false;
    std::string adapter;
};

// Runs one Initialize/frames/Shutdown cycle: `kFramesPerRung` frames of one rung,
// every frame checked, with the debug layer drained after each of them.
CycleOutcome RunOneCycle(const Resolution& internal, bool prefer_warp) {
    CycleOutcome outcome;
    GpuBenchWorkload gpu;
    const blackwall::Status started = gpu.Initialize(GpuFrameKind::RenderInternalUpscale, 0,
                                                     internal, kOutput, true, prefer_warp);
    SX_REQUIRE(started.ok());
    SX_REQUIRE(gpu.IsInitialized());
    SX_REQUIRE(!gpu.AdapterDescription().empty());
    outcome.adapter = gpu.AdapterDescription();
    outcome.presented_through_swapchain = gpu.PresentPath() == "swapchain";

    if (outcome.presented_through_swapchain) {
        SX_REQUIRE(gpu.Fallback().empty());
    } else {
        // The honest fallback, not a silent replacement: the session's refusal is
        // named and the frames still execute through the queue submits.
        SX_REQUIRE(TheSessionRefusedAChain(gpu.Fallback()));
    }

    for (uint64_t index = 0; index < kFramesPerRung; ++index) {
        GpuFrameResult frame{};
        const blackwall::Status status = gpu.ExecuteFrame(index, frame);
        SX_REQUIRE(status.ok());
        SX_REQUIRE(frame.executed);
        SX_REQUIRE(frame.verified);
        SX_REQUIRE(frame.checksum != 0);
        SX_REQUIRE(frame.fence_value > 0);
        // One draw for the internal pass and one for the upscale.
        SX_REQUIRE(frame.draws == 2);
        SX_REQUIRE(frame.pixels_rendered ==
                   static_cast<uint64_t>(internal.width) * internal.height);
        SX_REQUIRE(frame.pixels_upscaled ==
                   static_cast<uint64_t>(kOutput.width) * kOutput.height);

        const GpuDeviceDiagnostics diagnostics = gpu.Diagnostics();
        for (const std::string& message : diagnostics.messages) {
            std::fprintf(stderr, "test_bench_present_swapchain: debug layer: %s\n",
                         message.c_str());
        }
        // A device that went away is the failure this test is named after, and it
        // does not show in the frame's own numbers: its fences keep counting.
        SX_REQUIRE(diagnostics.device_removed_reason == 0);
        SX_REQUIRE(diagnostics.debug_corruptions == 0);
        SX_REQUIRE(diagnostics.debug_errors == 0);
        if (outcome.presented_through_swapchain) {
            // Every buffer the chain holds is tracked, so a frame can write the
            // one the session handed back and not only the first.
            SX_REQUIRE(diagnostics.swap_buffers >= 2);
        }
    }

    // The frames' own presents are behind them now: a chain that was dropped
    // mid-run records why and stops presenting, which a run that presents through
    // a chain for all of its frames does not do.
    const GpuDeviceDiagnostics final_state = gpu.Diagnostics();
    SX_REQUIRE(final_state.device_removed_reason == 0);
    SX_REQUIRE(final_state.debug_errors == 0);
    SX_REQUIRE(final_state.debug_corruptions == 0);
    if (outcome.presented_through_swapchain) {
        SX_REQUIRE(gpu.PresentPath() == "swapchain");
        SX_REQUIRE(gpu.Fallback().empty());
        SX_REQUIRE(final_state.swap_buffers == 2);
    }

    // The cycle ends the way a ladder rung ends, and the next cycle creates its
    // own device, window and chain over the same class name.
    {
        DebugLayerTeardownScope teardown;
        gpu.Shutdown();
    }
    SX_REQUIRE(!gpu.IsInitialized());
    return outcome;
}

}  // namespace

int main() {
    const bool debug_layer = EnableDebugLayer();
    if (!debug_layer) {
        std::printf("test_bench_present_swapchain: no debug layer on this host, "
                    "nothing drained from ID3D12InfoQueue\n");
    }

    uint32_t hardware_cycles = 0;
    uint32_t hardware_presented = 0;
    uint32_t warp_cycles = 0;
    uint32_t warp_presented = 0;
    std::string hardware_adapter;
    std::string warp_adapter;

    for (int pass = 0; pass < 2; ++pass) {
        // The hardware adapter first, then the software rasterizer, which is the
        // pair a ladder report carries.
        const bool prefer_warp = pass == 1;
        for (const Resolution& internal : kRungs) {
            // Twice per rung: a ladder runs one Initialize/Shutdown per rung over
            // the same window class, and the second cycle is what would reuse a
            // class or a back buffer the first one left behind.
            for (int repeat = 0; repeat < 2; ++repeat) {
                const CycleOutcome outcome = RunOneCycle(internal, prefer_warp);
                if (prefer_warp) {
                    ++warp_cycles;
                    warp_presented += outcome.presented_through_swapchain ? 1u : 0u;
                    warp_adapter = outcome.adapter;
                } else {
                    ++hardware_cycles;
                    hardware_presented += outcome.presented_through_swapchain ? 1u : 0u;
                    hardware_adapter = outcome.adapter;
                }
            }
        }
    }

    // A session either offers every cycle of an adapter a chain or offers none of
    // them one; a split answer is a chain created and then dropped mid-run.
    SX_REQUIRE(hardware_presented == 0 || hardware_presented == hardware_cycles);
    SX_REQUIRE(warp_presented == 0 || warp_presented == warp_cycles);

    std::printf("test_bench_present_swapchain: %u/%u hardware cycles (%s) and %u/%u warp cycles "
                "(%s) presented through a swap chain, %llu frames each, debug layer %s, %u "
                "continuable layer exceptions\n",
                hardware_presented, hardware_cycles,
                hardware_adapter.empty() ? "no adapter" : hardware_adapter.c_str(),
                warp_presented, warp_cycles,
                warp_adapter.empty() ? "no adapter" : warp_adapter.c_str(),
                static_cast<unsigned long long>(kFramesPerRung), debug_layer ? "on" : "absent",
                g_continued_debug_layer_exceptions);
    std::printf("test_bench_present_swapchain: OK\n");
    return 0;
}
