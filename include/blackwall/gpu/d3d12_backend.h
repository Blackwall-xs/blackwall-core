// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/gpu/adapter_selection.h"

namespace blackwall {

struct XMemHeapPlan;

namespace rdna2 {
class LiftCache;
}

struct D3D12AdapterInfo {
    std::string description;
    bool is_warp = false;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint32_t raytracing_tier = 0;  // Matches D3D12_RAYTRACING_TIER (0, 10=1.0, 11=1.1)
    bool supports_device5 = false;
    bool supports_device13 = false;       // ID3D12Device13: OpenExistingHeapFromAddress1
    bool is_uma = false;                  // D3D12_FEATURE_DATA_ARCHITECTURE.UMA
    uint64_t dedicated_video_memory = 0;  // DXGI_ADAPTER_DESC1.DedicatedVideoMemory
    uint64_t shared_system_memory = 0;    // DXGI_ADAPTER_DESC1.SharedSystemMemory
    // What the device answered when it was created, from `d3d12_core_probe.h`:
    // the shader model, the resource binding tier and the wave the device runs.
    // Zero when the probe did not answer.
    uint32_t shader_model = 0;             // D3D12_SHADER_MODEL: 0x66 is 6.6
    uint32_t resource_binding_tier = 0;    // D3D12_RESOURCE_BINDING_TIER
    uint32_t wave_lane_min = 0;
    uint32_t wave_lane_max = 0;
};

struct FrameBufferRgba8 {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels;  // RGBA8, row-major, 4 bytes per pixel

    uint64_t ComputeFnv1aHash() const noexcept;
    Status WritePpm(const std::string& file_path) const;
};

class D3D12Backend {
public:
    D3D12Backend();
    ~D3D12Backend();

    D3D12Backend(const D3D12Backend&) = delete;
    D3D12Backend& operator=(const D3D12Backend&) = delete;

    Status Initialize(bool prefer_warp = true, bool enable_debug_layer = false);
    void Shutdown();
    bool IsInitialized() const noexcept;

    const D3D12AdapterInfo& AdapterInfo() const noexcept { return adapter_info_; }

    // Stage F68, armed only when BLACKWALL_SMART_ADAPTER turned the stage on:
    // the console profile the adapter's dedicated video memory tuned to, and
    // whether the low-VRAM OOM guards armed beside it. The plan is the default
    // Series S one when the stage is off, so a caller that reads it without
    // the switch reads a statement about nothing rather than a stale one.
    const blackwall::gpu::ConsoleProfilePlan& ProfilePlan() const noexcept {
        return profile_plan_;
    }
    bool LowVramGuardArmed() const noexcept { return low_vram_guard_armed_; }
    const blackwall::gpu::OomGuardOptions& LowVramGuardOptionsValue() const noexcept {
        return low_vram_guard_options_;
    }
    void* NativeDevice() const noexcept;
    void* NativeDevice5() const noexcept;

    // Issue #585: the device's own lifted-DXIL cache. The backend owns the
    // cache, binds it to an opaque device token, and retires every entry in
    // Shutdown() (which the destructor also runs) with the count kept in
    // RetiredLiftEntriesOnTeardown(). The cache stores no pointer to the
    // device, so device teardown leaves no dangling reference.
    //
    // Single-threaded contract: the lazy creation on first use is not locked
    // (unlike the D3D12.X shim's cache accessor, which holds its own mutex).
    // Call LiftCache() from one thread, or create the cache before any worker
    // thread can reach it; the cache it returns is itself thread safe.
    // Issue #642: a background family pre-request holds the cache through this
    // shared pointer, so the cache outlives a device destroyed under it.
    rdna2::LiftCache& LiftCache();
    std::shared_ptr<rdna2::LiftCache> LiftCacheShared();
    const rdna2::LiftCache* LiftCacheIfCreated() const noexcept;
    uint64_t RetiredLiftEntriesOnTeardown() const noexcept { return retired_lift_entries_; }

    // Compiles HLSL shaders via D3DCompile, renders an RGB triangle on D3D12, and reads back RGBA8.
    Status RenderTestTriangle(uint32_t width, uint32_t height, FrameBufferRgba8& out_frame);

    // Creates one heap with the properties the XMem heap plan selects for this
    // adapter class, then releases it. Proves the per-adapter selection is a
    // real D3D12 heap and not only a table.
    Status ValidateXMemHeapPlan(const XMemHeapPlan& plan, uint64_t size, std::string& out_detail);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::shared_ptr<rdna2::LiftCache> lift_cache_;
    uint64_t lift_device_token_ = 0;
    uint64_t retired_lift_entries_ = 0;
    D3D12AdapterInfo adapter_info_{};
    blackwall::gpu::ConsoleProfilePlan profile_plan_{};
    bool low_vram_guard_armed_ = false;
    blackwall::gpu::OomGuardOptions low_vram_guard_options_{};
};

// Rung 3 of ADR 0004: a D3D12 heap opened over memory the runner already owns.
//
// No copy: the GPU reads the pages the CPU wrote. The range must be committed
// and 64 KiB aligned, and on a discrete card the pages stay in system memory,
// so the GPU reads them over PCIe. Microsoft calls the opened heap a
// system-memory, cross-adapter, diagnostic-grade heap; this class says nothing
// else about it and no log line may call it console memory.
//
// Every other host reports NotImplemented, which the range policy turns into a
// visible refusal rather than a silent copy.
class XMemOpenedHeap {
public:
    XMemOpenedHeap();
    ~XMemOpenedHeap();

    XMemOpenedHeap(const XMemOpenedHeap&) = delete;
    XMemOpenedHeap& operator=(const XMemOpenedHeap&) = delete;

    // `device` is an ID3D12Device* handed over as void* so d3d12.h stays out of
    // this header. Opens the heap and keeps it until Reset() or the destructor.
    Status Open(void* device, void* address, uint64_t size);
    void Reset();
    bool IsOpen() const noexcept { return heap_ != nullptr; }
    const std::string& Detail() const noexcept { return detail_; }
    // The opened heap as an ID3D12Heap*, handed over as void* for the same
    // reason the device is. Null until Open() succeeds. A caller that places a
    // resource on it needs it, and it stays owned here.
    void* NativeHeap() const noexcept { return heap_; }

private:
    void* heap_ = nullptr;
    std::string detail_;
};

}  // namespace blackwall
