// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_D3D12_XS 1
#include "blackwall/gpu/d3d12_xs_abi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include "blackwall/gpu/xg_layout.h"
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <condition_variable>
#include <queue>
#include <thread>

#include "blackwall/gpu/async_submit.h"
#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/gpu/d3d12_core_probe.h"
#include "blackwall/gpu/dirty_diff.h"
#include "blackwall/gpu/d3d12x_out_of_line.h"
#include "blackwall/gpu/d3d12x_translate.h"
#include "blackwall/gpu/d3d12x_pso_store.h"
#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/descriptor_mirror.h"
#include "blackwall/gpu/dred_forensics.h"
#include "blackwall/gpu/commit_headroom.h"
#include "blackwall/gpu/drawn_pso_hotset.h"
#include "blackwall/gpu/mip_dedup.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/pass_profiler.h"
#include "blackwall/gpu/pix3_events.h"
#include "blackwall/gpu/present_pacing.h"
#include "blackwall/gpu/pso_seh_guard.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rt_bvh.h"
#include "blackwall/gpu/shader_fallback_learn.h"
#include "blackwall/gpu/shader_heap.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/submission_split.h"
#include "blackwall/gpu/vulkan_backend.h"
#include "blackwall/gpu/vulkan_present.h"
#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/kernel/xmem_section_promotion.h"
#include "blackwall/runtime/tdr_diagnostics.h"

// The GPU clamping pass of stage D3: the arguments a title's compute shader
// writes are bounded by a dispatch of our own, because the CPU cannot map the
// heap they live in.
#include "d3d12_indirect_gpu.h"

#if defined(_WIN32)
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define BLACKWALL_RETURN_ADDRESS() _ReturnAddress()
#else
#define BLACKWALL_RETURN_ADDRESS() __builtin_return_address(0)
#endif

// The console-to-PC decisions of docs/D3D12X_TRANSLATION.md, by short name.
namespace d3d12x = blackwall::gpu::d3d12x;

namespace {
// Each thread gets its own ring for each heap type, eliminating mutex contention
// on OMSetRenderTargets across 8+ recording threads. The D3D12 command list
// copies the RTV/DSV descriptors it is given when it records them, so the
// staging ring only needs to survive until the next Submit.
static thread_local blackwall::gpu::DescriptorStagingRing* g_thread_rtv_ring = nullptr;
static thread_local blackwall::gpu::DescriptorStagingRing* g_thread_dsv_ring = nullptr;
static thread_local std::unique_ptr<ID3D12DescriptorHeap> g_thread_rtv_heap;
static thread_local std::unique_ptr<ID3D12DescriptorHeap> g_thread_dsv_heap;
static thread_local D3D12_CPU_DESCRIPTOR_HANDLE g_thread_rtv_start = {};
static thread_local D3D12_CPU_DESCRIPTOR_HANDLE g_thread_dsv_start = {};

static blackwall::gpu::DescriptorStagingRing& GetThreadRTVRing(uint32_t capacity, ID3D12Device* device) {
    if (!g_thread_rtv_ring) {
        g_thread_rtv_ring = new blackwall::gpu::DescriptorStagingRing(capacity);
    }
    if (!g_thread_rtv_heap && device) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        desc.NumDescriptors = capacity;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        ID3D12DescriptorHeap* heap = nullptr;
        if (SUCCEEDED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)))) {
            g_thread_rtv_heap.reset(heap);
            g_thread_rtv_start = heap->GetCPUDescriptorHandleForHeapStart();
        }
    }
    return *g_thread_rtv_ring;
}

static blackwall::gpu::DescriptorStagingRing& GetThreadDSVRing(uint32_t capacity, ID3D12Device* device) {
    if (!g_thread_dsv_ring) {
        g_thread_dsv_ring = new blackwall::gpu::DescriptorStagingRing(capacity);
    }
    if (!g_thread_dsv_heap && device) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        desc.NumDescriptors = capacity;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        ID3D12DescriptorHeap* heap = nullptr;
        if (SUCCEEDED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)))) {
            g_thread_dsv_heap.reset(heap);
            g_thread_dsv_start = heap->GetCPUDescriptorHandleForHeapStart();
        }
    }
    return *g_thread_dsv_ring;
}

#if defined(_WIN32)
HMODULE GetSystemD3D12Module() {
    static HMODULE mod = []() -> HMODULE {
        wchar_t sys_dir[MAX_PATH] = {};
        if (GetSystemDirectoryW(sys_dir, MAX_PATH) == 0) return nullptr;
        std::wstring path = std::wstring(sys_dir) + L"\\d3d12.dll";
        return LoadLibraryW(path.c_str());
    }();
    return mod;
}

HRESULT CallSystemD3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** ppv) {
    HMODULE m = GetSystemD3D12Module();
    if (!m) return E_FAIL;
    using Fn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    auto fn = reinterpret_cast<Fn>(GetProcAddress(m, "D3D12CreateDevice"));
    return fn ? fn(adapter, fl, riid, ppv) : E_FAIL;
}

HRESULT CallSystemD3D12GetDebugInterface(REFIID riid, void** ppv) {
    HMODULE m = GetSystemD3D12Module();
    if (!m) return E_FAIL;
    using Fn = HRESULT(WINAPI*)(REFIID, void**);
    auto fn = reinterpret_cast<Fn>(GetProcAddress(m, "D3D12GetDebugInterface"));
    return fn ? fn(riid, ppv) : E_FAIL;
}

HRESULT CallSystemD3D12SerializeRootSignature(
    const D3D12_ROOT_SIGNATURE_DESC* desc,
    D3D_ROOT_SIGNATURE_VERSION ver,
    ID3DBlob** blob,
    ID3DBlob** err) {
    HMODULE m = GetSystemD3D12Module();
    if (!m) return E_FAIL;
    using Fn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    auto fn = reinterpret_cast<Fn>(GetProcAddress(m, "D3D12SerializeRootSignature"));
    return fn ? fn(desc, ver, blob, err) : E_FAIL;
}

HRESULT CallSystemD3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc,
    ID3DBlob** blob,
    ID3DBlob** err) {
    HMODULE m = GetSystemD3D12Module();
    if (!m) return E_FAIL;
    using Fn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    auto fn = reinterpret_cast<Fn>(GetProcAddress(m, "D3D12SerializeVersionedRootSignature"));
    return fn ? fn(desc, blob, err) : E_FAIL;
}

HRESULT CallSystemD3D12CreateRootSignatureDeserializer(
    LPCVOID src,
    SIZE_T size,
    REFIID riid,
    void** ppv) {
    HMODULE m = GetSystemD3D12Module();
    if (!m) return E_FAIL;
    using Fn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
    auto fn = reinterpret_cast<Fn>(GetProcAddress(m, "D3D12CreateRootSignatureDeserializer"));
    return fn ? fn(src, size, riid, ppv) : E_FAIL;
}
#endif

uint32_t IntervalToHz(uint32_t interval) {
    switch (interval) {
        case D3D12XBOX_FRAME_INTERVAL_120_HZ: return 120;
        case D3D12XBOX_FRAME_INTERVAL_60_HZ:  return 60;
        case D3D12XBOX_FRAME_INTERVAL_30_HZ:  return 30;
        case D3D12XBOX_FRAME_INTERVAL_24_HZ:  return 24;
        default: return 60;
    }
}

uint64_t AlignUp(uint64_t v, uint64_t align) {
    return (v + align - 1) & ~(align - 1);
}

struct AccelerationStructureEntry {
    uint32_t type = D3D12XBOX_AS_TYPE_BOTTOM_LEVEL;
    uint32_t flags = 0;
    bool is_hw_dxr = false;
    std::vector<blackwall::RtTriangle> triangles;
    blackwall::BvhAccelerationStructure bvh;
#if defined(_WIN32)
    ID3D12Resource* dxr_as_buffer = nullptr;
    ID3D12Resource* dxr_scratch_buffer = nullptr;
    ID3D12Resource* dxr_input_buffer = nullptr;
    ~AccelerationStructureEntry() {
        if (dxr_as_buffer) dxr_as_buffer->Release();
        if (dxr_scratch_buffer) dxr_scratch_buffer->Release();
        if (dxr_input_buffer) dxr_input_buffer->Release();
    }
#endif
};

// What one console root parameter has been bound to, and how a draw or a
// dispatch published it. A table is a window of a shader-visible heap, so the
// host GPU handle it resolves to is remembered together with the heap's write
// generation: a heap that was written since is re-resolved before the next
// draw or dispatch instead of being drawn with a stale handle.
struct RootParameterBinding {
    bool bound = false;
    uint64_t heap_handle = 0;
    uint32_t base_descriptor = 0;
    uint32_t num_descriptors = 0;
    uint64_t heap_generation = 0;
    uint64_t table_gpu_handle = 0;
    // F9: true when this table pinned its window of a mirrored heap, so a later
    // binding of the same parameter has a run to release.
    bool window_pinned = false;
    uint64_t gpu_address = 0;
    std::vector<uint32_t> constants;
    uint32_t constants_set = 0;
    uint32_t constants_offset = 0;
    uint32_t applied_count = 0;
    uint32_t stale_resyncs = 0;
};

struct RootSignatureEntry {
    D3D12XBOX_ROOT_SIGNATURE_DESC desc{};
    int32_t constants_param_idx = -1;
    int32_t uav0_param_idx = -1;
    // Issue #96: the host parameter that carries the spill arena, or -1 when this
    // signature has none.  It is the parameter after the UAVs the console's
    // signature names, and it is only added when the console names at most one
    // UAV - the lift's arena is register 1, so a signature that already reaches
    // register 1 has no room for it and the arena is not bound.
    int32_t spill_param_idx = -1;
    // The digest of the serialized host signature the entry was built from. It is
    // what a pipeline library entry is named by (stage C3), so two runs that
    // build the same signature reach the same library entry while nothing about
    // the handle the signature is known by in this session does.
    uint64_t blob_digest = 0;
    // Set when the signature came from D3D12XboxCreateBindlessRootSignature: the
    // console's own slot order is kept, so `remap[i]` is the host slot of the
    // console's parameter `i`, and `bindings[i]` is what it is bound to.
    bool bindless = false;
    std::vector<D3D12XBOX_ROOT_PARAMETER_REMAP> remap;
    std::vector<RootParameterBinding> bindings;
#if defined(_WIN32)
    ID3D12RootSignature* native = nullptr;
    ~RootSignatureEntry() {
        if (native) native->Release();
    }
#endif
};

struct DescriptorHeapEntry {
    D3D12XBOX_DESCRIPTOR_HEAP_DESC desc{};
    // The stride between two descriptors of this heap, as the host reports
    // it. It is queried once, when the heap is made, because the console's
    // own heap carries no descriptor size and every write needs it.
    uint32_t increment = 0;
    // Bumped by every write into this heap (a console descriptor, a sampler,
    // or a staged table). A root table binding remembers it, so a draw or a
    // dispatch can tell that the window it is about to name moved.
    uint64_t write_generation = 0;
    // F9: the mirror a console heap larger than the host's view limit is served
    // through. Null on every heap that does not need one, and null on every heap
    // of a run that did not arm the mirror, which is why every use below is
    // behind a check.
    std::unique_ptr<blackwall::gpu::DescriptorMirror> mirror;
#if defined(_WIN32)
    ID3D12DescriptorHeap* native = nullptr;
    ~DescriptorHeapEntry() {
        if (native) native->Release();
    }
#endif
};

struct PipelineStateEntry {
    bool is_compute = false;
    bool is_raytracing = false;
    // Issue #96: the shader this state was built from spills registers, so the
    // dispatch that runs it needs the spill arena bound at UAV register 1.
    bool uses_spill_arena = false;
    uint64_t root_sig_handle = 0;
    uint32_t rtv_format = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
    uint64_t pso_key = 0;
    uint32_t max_payload_bytes = 0;
    uint32_t max_attribute_bytes = 0;
    uint32_t max_recursion_depth = 0;
#if defined(_WIN32)
    ID3D12PipelineState* native = nullptr;
    ID3D12StateObject* native_state_object = nullptr;
    ~PipelineStateEntry() {
        if (native_state_object) native_state_object->Release();
        if (native) native->Release();
    }
#endif
};

// The pipeline library object (stage C3). It is declared here because the device
// holds one, and defined below beside the cache it stands in front of.
struct XboxD3D12PipelineLibraryProxy;

// ---------------------------------------------------------------------------
// Stage CORE-E3: vtable slot telemetry and the software command-breadcrumb ring
// ---------------------------------------------------------------------------
//
// A console slot the host has no method for is answered by a safe stub. Every
// such probe is counted here, per interface and per slot, so a run can report
// exactly which extended slots a title touched and how often. The counters are
// process wide: a probe belongs to the interface object it landed on, and a
// harness asks about all of them at once.
struct VtableSlotTelemetry {
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> last_sequence{0};
};

using VtableSlotTelemetryTable =
    std::array<std::array<VtableSlotTelemetry, D3D12XBOX_VTABLE_SLOT_LIMIT>,
               D3D12XBOX_VTABLE_INTERFACE_COUNT>;

VtableSlotTelemetryTable g_vtable_slot_telemetry{};
std::atomic<uint64_t> g_vtable_probe_sequence{1};

// Counts one unimplemented-slot probe. `interface_kind` is a
// `D3D12XBOX_VTABLE_INTERFACE_KIND` and `slot` the vtable index the call landed
// on; a value outside the table is dropped rather than written out of bounds.
void RecordVtableProbe(uint32_t interface_kind, uint32_t slot) {
    if (interface_kind >= D3D12XBOX_VTABLE_INTERFACE_COUNT ||
        slot >= D3D12XBOX_VTABLE_SLOT_LIMIT) {
        return;
    }
    const uint64_t sequence = g_vtable_probe_sequence.fetch_add(1, std::memory_order_relaxed);
    VtableSlotTelemetry& entry = g_vtable_slot_telemetry[interface_kind][slot];
    entry.calls.fetch_add(1, std::memory_order_relaxed);
    entry.last_sequence.store(sequence, std::memory_order_relaxed);
}

// One command the runner recorded, in the shape the ABI hands out. It is kept
// beside the public struct so the ring can carry the counters a report needs
// without them leaking into the ABI.
struct CommandBreadcrumbRecord {
    uint64_t sequence = 0;
    uint32_t kind = 0;
    uint32_t command_list_id = 0;
    uint64_t pipeline_state_handle = 0;
    uint64_t root_signature_handle = 0;
    uint32_t argument_count = 0;
    uint32_t reserved = 0;
};

// What a device's TDR diagnostics hold: the removal reason, the DRED capture and
// the breadcrumb ring. It is one object per device (the handle-based device and
// the guest COM device each own one) so a second device's removal cannot be
// mistaken for the first one's.
struct TdrTracker {
    mutable std::mutex mutex;
    std::array<CommandBreadcrumbRecord, D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY> ring{};
    uint64_t next_sequence = 1;
    uint64_t recorded = 0;
    uint64_t ring_write = 0;
    uint64_t submissions = 0;
    uint64_t last_submit_sequence = 0;
    uint32_t next_command_list_id = 1;
    uint32_t removed = 0;
    int32_t removed_reason = 0;
    uint32_t dred_supported = 0;
    uint32_t dred_auto_breadcrumbs = 0;
    uint32_t dred_page_fault = 0;
    uint32_t dred_nodes = 0;
    int32_t dred_last_completed = -1;
    uint64_t dred_page_fault_address = 0;
    // Stage F49: the DRED capture as a value. It is filled only once the device is
    // removed, because that is when the runtime fills its own structures in, and it
    // is what the formatted report and the learned-fallback table both read.
    blackwall::gpu::DredForensics dred;
    // Stage F49: the pixel shader each graphics pipeline state was built from, by
    // the console container's own hash. A removal names a state, and the state
    // names the shader, which is the entry the next boot lifts differently. The
    // map is this process's, because a state handle means nothing across runs.
    std::unordered_map<uint64_t, uint64_t> pixel_shader_of_pso;
    // How many removals this run turned into a learned entry.
    uint32_t learned_recorded = 0;

    // Stage F49: which pixel shader a state was built from, recorded where the
    // state is made so a removal that stops in it can name the shader.
    void RecordPixelShader(uint64_t pso, uint64_t shader_hash) {
        if (pso == 0 || shader_hash == 0) return;
        std::lock_guard<std::mutex> lock(mutex);
        if (pixel_shader_of_pso.size() >= 4096) pixel_shader_of_pso.clear();
        pixel_shader_of_pso[pso] = shader_hash;
    }

    // The hash of the pixel shader behind the newest command that bound or drew
    // with a state this device built, or 0 when the ring names none. The ring is
    // the record of what the GPU was last asked to run, so its newest matching
    // entry is the shader a stall is blamed on.
    uint64_t LastPixelShaderHash() const {
        std::lock_guard<std::mutex> lock(mutex);
        const uint64_t held = recorded < ring.size() ? recorded : ring.size();
        for (uint64_t age = 0; age < held; ++age) {
            const uint64_t index = (ring_write + ring.size() - 1 - age) % ring.size();
            const CommandBreadcrumbRecord& record = ring[index];
            if (record.kind != D3D12XBOX_COMMAND_KIND_DRAW_INSTANCED &&
                record.kind != D3D12XBOX_COMMAND_KIND_DRAW_INDEXED_INSTANCED &&
                record.kind != D3D12XBOX_COMMAND_KIND_SET_PIPELINE_STATE &&
                record.kind != D3D12XBOX_COMMAND_KIND_DISPATCH) {
                continue;
            }
            auto it = pixel_shader_of_pso.find(record.pipeline_state_handle);
            if (it != pixel_shader_of_pso.end()) return it->second;
        }
        return 0;
    }

    // The id a command list carries in its breadcrumbs. A list made through the
    // guest COM path asks for one when it is created; the harness path records
    // id 0 because its lists never leave the call they are made in.
    uint32_t NewCommandListId() {
        std::lock_guard<std::mutex> lock(mutex);
        return next_command_list_id++;
    }

    // Appends a command to the ring, keeping the newest
    // `D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY` entries.
    void Record(uint32_t kind, uint32_t command_list_id, uint64_t pso, uint64_t root_sig,
                uint32_t argument_count) {
        std::lock_guard<std::mutex> lock(mutex);
        CommandBreadcrumbRecord& slot = ring[ring_write];
        slot.sequence = next_sequence++;
        slot.kind = kind;
        slot.command_list_id = command_list_id;
        slot.pipeline_state_handle = pso;
        slot.root_signature_handle = root_sig;
        slot.argument_count = argument_count;
        slot.reserved = 0;
        ring_write = (ring_write + 1) % ring.size();
        ++recorded;
    }

    // A submission is the point after which the ring is what a removed device was
    // last asked to run, so it is counted and its position is kept.
    uint64_t RecordSubmit() {
        std::lock_guard<std::mutex> lock(mutex);
        ++submissions;
        last_submit_sequence = next_sequence++;
        return last_submit_sequence;
    }

    void MarkRemoved(int32_t reason) {
        std::lock_guard<std::mutex> lock(mutex);
        if (removed == 0) {
            removed = 1;
            removed_reason = reason;
        }
    }

    // The ring, oldest first, copied out in the ring's own order. The return
    // value is how many entries the ring holds, which can be more than
    // `capacity`, so a caller can size its buffer with one call.
    uint32_t Snapshot(CommandBreadcrumbRecord* out, uint32_t capacity) const {
        std::lock_guard<std::mutex> lock(mutex);
        const uint64_t held = recorded < ring.size() ? recorded : ring.size();
        const uint32_t count = static_cast<uint32_t>(held);
        if (!out || capacity == 0) return count;
        const uint32_t copied = capacity < count ? capacity : count;
        const uint64_t oldest = (ring_write + ring.size() - held) % ring.size();
        for (uint32_t i = 0; i < copied; ++i) {
            out[i] = ring[(oldest + i) % ring.size()];
        }
        return count;
    }

    // Clears what a run recorded, keeping the host device and its removal state.
    void ResetCounters() {
        std::lock_guard<std::mutex> lock(mutex);
        ring = {};
        next_sequence = 1;
        recorded = 0;
        ring_write = 0;
        submissions = 0;
        last_submit_sequence = 0;
        dred_nodes = 0;
        dred_last_completed = -1;
        dred_page_fault_address = 0;
        dred = blackwall::gpu::DredForensics{};
        pixel_shader_of_pso.clear();
        learned_recorded = 0;
    }
};

// What a device's diagnostics hold when the host offers DRED.
//
// The DRED settings object is read by the host at device-creation time, so it has
// to be set before the device is made: auto-breadcrumbs and page-fault reporting
// are both forced on there, and every device this runner creates records the
// diagnostics they produce. `ID3D12DeviceRemovedExtendedData` is then asked for
// its output only once the device has been removed, because that is when the
// host fills it in.
//
// Stage F49 arms one more switch when the run asks for it. The Settings1 object
// carries `SetBreadcrumbContextEnablement`, which makes the runtime remember the
// debug name of what each recorded command was for; that costs memory and a little
// time on every submission, so it is off unless `BLACKWALL_DRED=1` names the deep
// capture. The base capture stage CORE-E3 turned on is left exactly as it was.
struct DredSettingsApplied {
    uint32_t settings = 0;
    uint32_t settings1 = 0;
    uint32_t auto_breadcrumbs = 0;
    uint32_t page_fault = 0;
    uint32_t breadcrumb_context = 0;
};

// F49: a removal teaches the learned-fallback table, which is defined with the
// device map further down this file.
void LearnFromTdrRemoval(TdrTracker& tdr);

#if defined(_WIN32)
// The debug name the runtime recorded for an object, from whichever of the two
// forms it filled in: the ASCII one is what a runtime writes when the application
// named the object, and the wide one is read only when it is all there is.
std::string NarrowObjectName(const char* narrow, const wchar_t* wide) {
    if (narrow != nullptr && narrow[0] != '\0') return std::string(narrow);
    if (wide == nullptr || wide[0] == L'\0') return std::string();
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) return std::string();
    std::string out(static_cast<size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), bytes, nullptr, nullptr);
    return out;
}

DredSettingsApplied EnableDredSettings() {
    DredSettingsApplied applied;
    ID3D12DeviceRemovedExtendedDataSettings* settings = nullptr;
    if (FAILED(CallSystemD3D12GetDebugInterface(
            __uuidof(ID3D12DeviceRemovedExtendedDataSettings),
            reinterpret_cast<void**>(&settings))) ||
        !settings) {
        return applied;
    }
    applied.settings = 1;
    settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    applied.auto_breadcrumbs = 1;
    applied.page_fault = 1;
    ID3D12DeviceRemovedExtendedDataSettings1* settings1 = nullptr;
    if (SUCCEEDED(settings->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedDataSettings1),
                                          reinterpret_cast<void**>(&settings1))) &&
        settings1 != nullptr) {
        applied.settings1 = 1;
        if (blackwall::gpu::DredEnabled()) {
            settings1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            applied.breadcrumb_context = 1;
        }
        settings1->Release();
    }
    settings->Release();
    return applied;
}

// Asks the device whether it carries the DRED interface at all, so a report can
// say that the capture is unavailable rather than that it found nothing.
void ProbeDredSupport(ID3D12Device* device, TdrTracker& tdr) {
    if (!device) return;
    ID3D12DeviceRemovedExtendedData* dred = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData),
                                      reinterpret_cast<void**>(&dred))) ||
        !dred) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(tdr.mutex);
        tdr.dred_supported = 1;
    }
    dred->Release();
}

// F49: one node of either breadth-first list, flattened into the value the report
// and the learned table read. `Node1` is `D3D12_AUTO_BREADCRUMB_NODE1`, whose extra
// fields are the breadcrumb contexts; the base node answers none of them, so the
// same walk reads both.
template <typename Node>
void CaptureBreadcrumbNode(const Node* node, blackwall::gpu::DredForensics& forensics) {
    blackwall::gpu::DredBreadcrumbNode captured;
    captured.command_list_name = NarrowObjectName(node->pCommandListDebugNameA,
                                                  node->pCommandListDebugNameW);
    captured.command_queue_name = NarrowObjectName(node->pCommandQueueDebugNameA,
                                                   node->pCommandQueueDebugNameW);
    for (UINT i = 0; i < node->BreadcrumbCount && node->pCommandHistory != nullptr; ++i) {
        captured.command_history.push_back(static_cast<uint32_t>(node->pCommandHistory[i]));
    }
    if (node->pLastBreadcrumbValue != nullptr && node->BreadcrumbCount > 0) {
        const uint32_t completed = *node->pLastBreadcrumbValue;
        // `0xFFFFFFFF` is the runtime saying it did not record how far the GPU got.
        if (completed != 0xFFFFFFFFu) captured.last_completed = static_cast<int32_t>(completed);
    }
    captured.contexts.assign(captured.command_history.size(), std::string());
    if constexpr (std::is_same_v<Node, D3D12_AUTO_BREADCRUMB_NODE1>) {
        for (UINT c = 0; c < node->BreadcrumbContextsCount; ++c) {
            const D3D12_DRED_BREADCRUMB_CONTEXT& context = node->pBreadcrumbContexts[c];
            if (context.BreadcrumbIndex < captured.contexts.size()) {
                captured.contexts[context.BreadcrumbIndex] =
                    NarrowObjectName(nullptr, context.pContextString);
            }
        }
    }
    forensics.breadcrumbs.push_back(std::move(captured));
}

// F49: one allocation list. The live and the recently freed list are walked by the
// same reader, which is what lets a use-after-free be told from an out-of-bounds
// write: the diagnostics name both the allocations that were there and the ones
// that had just gone.
template <typename Node>
void CaptureAllocationList(const Node* head, std::vector<blackwall::gpu::DredAllocation>& out) {
    uint32_t count = 0;
    for (const Node* node = head; node != nullptr && count < 64; node = node->pNext, ++count) {
        blackwall::gpu::DredAllocation allocation;
        allocation.object_name = NarrowObjectName(node->ObjectNameA, node->ObjectNameW);
        allocation.allocation_type = static_cast<uint32_t>(node->AllocationType);
        out.push_back(std::move(allocation));
    }
}

// Reads DRED's own auto-breadcrumb and page-fault output. It is called after the
// host reports the device removed, and never before: on a healthy device the
// output structures are not filled in. The `1` interfaces are asked for first
// because they carry the breadcrumb contexts the deep capture records; a host that
// only has the base interface is read through its own structures.
void CaptureDredOutput(ID3D12Device* device, TdrTracker& tdr) {
    if (!device) return;
    blackwall::gpu::DredForensics forensics;
    {
        std::lock_guard<std::mutex> lock(tdr.mutex);
        forensics.settings = tdr.dred.settings;
        forensics.settings1 = tdr.dred.settings1;
        forensics.breadcrumb_context = tdr.dred.breadcrumb_context;
    }
    int32_t last_completed = -1;
    uint64_t page_fault_address = 0;
    bool captured = false;

    ID3D12DeviceRemovedExtendedData1* dred1 = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData1),
                                          reinterpret_cast<void**>(&dred1))) &&
        dred1 != nullptr) {
        captured = true;
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs{};
        if (SUCCEEDED(dred1->GetAutoBreadcrumbsOutput1(&breadcrumbs))) {
            uint32_t nodes = 0;
            for (const D3D12_AUTO_BREADCRUMB_NODE1* node = breadcrumbs.pHeadAutoBreadcrumbNode;
                 node != nullptr && nodes < 64; node = node->pNext, ++nodes) {
                CaptureBreadcrumbNode(node, forensics);
            }
        }
        D3D12_DRED_PAGE_FAULT_OUTPUT1 page_fault{};
        if (SUCCEEDED(dred1->GetPageFaultAllocationOutput1(&page_fault))) {
            forensics.page_fault_allocations = true;
            page_fault_address = static_cast<uint64_t>(page_fault.PageFaultVA);
            CaptureAllocationList(page_fault.pHeadExistingAllocationNode,
                                  forensics.existing_allocations);
            CaptureAllocationList(page_fault.pHeadRecentFreedAllocationNode,
                                  forensics.recently_freed_allocations);
        }
        dred1->Release();
    } else {
        ID3D12DeviceRemovedExtendedData* dred = nullptr;
        if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData),
                                             reinterpret_cast<void**>(&dred))) &&
            dred != nullptr) {
            captured = true;
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs{};
            if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&breadcrumbs))) {
                uint32_t nodes = 0;
                for (const D3D12_AUTO_BREADCRUMB_NODE* node = breadcrumbs.pHeadAutoBreadcrumbNode;
                     node != nullptr && nodes < 64; node = node->pNext, ++nodes) {
                    CaptureBreadcrumbNode(node, forensics);
                }
            }
            D3D12_DRED_PAGE_FAULT_OUTPUT page_fault{};
            if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&page_fault))) {
                forensics.page_fault_allocations = true;
                page_fault_address = static_cast<uint64_t>(page_fault.PageFaultVA);
                CaptureAllocationList(page_fault.pHeadExistingAllocationNode,
                                      forensics.existing_allocations);
                CaptureAllocationList(page_fault.pHeadRecentFreedAllocationNode,
                                      forensics.recently_freed_allocations);
            }
            dred->Release();
        }
    }
    if (!captured) return;
    // The state the runtime saw the device in (hung, fault, page fault) is only on
    // the second interface.
    ID3D12DeviceRemovedExtendedData2* dred2 = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData2),
                                          reinterpret_cast<void**>(&dred2))) &&
        dred2 != nullptr) {
        forensics.device_state = static_cast<uint32_t>(dred2->GetDeviceState());
        dred2->Release();
    }
    forensics.page_fault_va = page_fault_address;
    for (const blackwall::gpu::DredBreadcrumbNode& node : forensics.breadcrumbs) {
        if (node.last_completed > last_completed) last_completed = node.last_completed;
    }
    {
        std::lock_guard<std::mutex> lock(tdr.mutex);
        tdr.dred_supported = 1;
        tdr.dred_nodes = static_cast<uint32_t>(forensics.breadcrumbs.size());
        tdr.dred_last_completed = last_completed;
        tdr.dred_page_fault_address = page_fault_address;
        tdr.dred = forensics;
    }
    // F49: the evidence is what a learned fallback is made of, so the capture ends
    // by turning it into one entry.
    LearnFromTdrRemoval(tdr);
}
#endif  // defined(_WIN32)

// Issue #96: the per-draw spill arena the RDNA2 lifter's `scratch_*` accesses
// read and write.  A lift gives those accesses a UAV of their own, at register 1
// of the UAV class, and prints nothing else about it: the runtime has to
// allocate the buffer and bind it at that register, which this switch arms.  It
// is a class B change, so it is off unless the run asks for it, and every run
// that leaves it off binds exactly what it bound before.
bool SpillArenaEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_SPILL_ARENA");
        return v && v[0] == '1';
    }();
    return enabled;
}

// The bytes one spill arena holds.  The console's scratch space is per thread and
// small, and the arena is shared by every thread of a dispatch, so 1 MiB covers a
// full group of 1024 threads with a page each; a run that spills more states it
// with `BLACKWALL_SPILL_ARENA_BYTES`.
uint64_t SpillArenaBytes() {
    static const uint64_t bytes = []() -> uint64_t {
        const char* v = std::getenv("BLACKWALL_SPILL_ARENA_BYTES");
        if (v != nullptr && v[0] != 0) {
            const long long parsed = std::atoll(v);
            if (parsed >= 4096) return static_cast<uint64_t>(parsed);
        }
        return 1ull << 20;
    }();
    return bytes;
}

// How many dispatches had the arena bound for them, and how many ran a shader
// that spills with no arena to bind it to.
std::atomic<uint64_t> g_spill_arena_bound{0};
std::atomic<uint64_t> g_spill_arena_unbound{0};

// F29: the number of graphics states a device keeps resident in host memory
// before its cold ones become candidates for eviction, read once from the
// environment. A run that says nothing keeps the default.
uint32_t ShimPsoResidentCeiling();

struct D3D12XsDeviceState {
    std::unique_ptr<blackwall::D3D12Backend> backend;
    std::unique_ptr<blackwall::VulkanBackend> vk_backend;
    // Stage F53: the live present path on the Vulkan backend. The presenter
    // holds objects of `vk_backend`, so it is declared after it and is
    // destroyed before it.
    std::unique_ptr<blackwall::gpu::present::BringUpPresenter> vulkan_presenter;
    uint32_t vulkan_present_width = 0;
    uint32_t vulkan_present_height = 0;
    // Stage CORE-E3: this device's removal state and breadcrumb ring.
    TdrTracker tdr;
    bool use_vulkan = false;
    uint64_t next_frame_token = 1;
    uint64_t last_issued_token = 0;
    uint64_t last_presented_token = 0;
    uint64_t presented_frame_count = 0;
    uint32_t frame_interval = D3D12XBOX_FRAME_INTERVAL_60_HZ;
    uint32_t frame_interval_flags = 0;
    bool suspended = false;
    std::chrono::steady_clock::time_point last_present_time = std::chrono::steady_clock::now();
    uint64_t last_frame_duration_us = 16667;
    uint64_t next_as_handle = 0xA5000001ull;
    std::unordered_map<uint64_t, std::unique_ptr<AccelerationStructureEntry>> accel_structs;

    uint64_t next_root_sig_handle = 0x21000001ull;
    uint64_t next_heap_handle = 0x22000001ull;
    uint64_t next_pso_handle = 0x23000001ull;
    // F27: whether this device creates byte-offset buffer views, asked once and
    // remembered, because it decides how every console buffer SRV is written.
    // -1 is "not asked yet".
    std::atomic<int32_t> byte_offset_views{-1};
    std::unordered_map<uint64_t, std::unique_ptr<RootSignatureEntry>> root_signatures;
    std::unordered_map<uint64_t, std::unique_ptr<DescriptorHeapEntry>> descriptor_heaps;
    std::unordered_map<uint64_t, std::unique_ptr<PipelineStateEntry>> psos;
    uint64_t pso_cache_hits = 0;
    uint64_t pso_cache_misses = 0;
    // F29: the stable digest of each cached state, so a sweep can name a state by
    // the digest both the blob cache and the residency tracker use and find the
    // device's own cache entry for it. A state the device holds without an entry
    // here (one a COM device built) is never a candidate for a sweep.
    std::unordered_map<uint64_t, uint64_t> pso_cache_key_of_digest;
    // F29: the digests this device has already written a blob for, so a sweep that
    // runs after the compile does not write the same file a second time.
    std::unordered_set<uint64_t> pso_blob_written;
    // C3: the library the device looks in before it compiles a pipeline, and the
    // directory its cache files live in. The library is held by one reference of
    // the device's own, so a caller that drops its handle does not take the
    // device's warm-up away with it.
    XboxD3D12PipelineLibraryProxy* active_library = nullptr;
    std::string pipeline_cache_directory;
    uint64_t library_pso_hits = 0;
    uint64_t library_pso_stores = 0;
    uint64_t library_cache_writes = 0;
    uint64_t library_cache_loads = 0;
    uint64_t library_cache_fallbacks = 0;
    // F29: one file per pipeline state, keyed by the state's own digest and the
    // adapter and driver build that made it, so a state a run built is answered by
    // its own blob on a later run instead of by a compile. The residency tracker
    // says which of those states the device still holds in host memory, so a
    // graphics state whose blob is on disk can be dropped and rebuilt from it.
    blackwall::gpu::PsoBlobCache pso_blobs;
    blackwall::gpu::PsoResidencyTracker pso_residency{ShimPsoResidentCeiling(),
                                                      blackwall::gpu::kDefaultPsoColdSweeps};
    bool pso_blob_scope_set = false;
    uint64_t pso_blob_stores = 0;
    uint64_t pso_blob_loads = 0;
    uint64_t pso_blob_misses = 0;
    uint64_t pso_blob_persist_failures = 0;
    uint64_t pso_cold_evictions = 0;
    // F57: how many hashes the hot drawn-PSO record drained into the hot set,
    // and how many states a hot-set release or a headroom shed released.
    uint64_t pso_hotset_drains = 0;
    uint64_t pso_hotset_releases = 0;
    uint64_t pso_compiler_faults = 0;
    // How many states this device has created, so a sweep runs every so often
    // rather than on every state a streamed run builds.
    uint64_t pso_created = 0;
    // What the bindless binding path did, so a run can report whether a draw or
    // a dispatch really applied a console root signature (stage C2).
    D3D12XBOX_ROOT_BINDING_STATS root_binding_stats{};
    // The host resources the runner has registered, by the range of GPU
    // addresses each one owns. A console descriptor names an address rather
    // than a resource, and the host cannot build a shader resource or
    // unordered access view from an address alone, so a descriptor that names
    // one is resolved against this table before the view is built.
    struct ResourceRange {
        uint64_t gpu_address = 0;
        uint64_t size = 0;
        void* resource = nullptr;  // an ID3D12Resource the caller owns
    };
    std::vector<ResourceRange> resource_ranges;
#if defined(_WIN32)
    std::unordered_map<uint64_t, ID3D12PipelineState*> pso_cache;
    // Issue #96: the buffer the lifted `scratch_*` accesses read and write.  One
    // per device, made under the lock on the first dispatch that needs it and
    // kept in UNORDERED_ACCESS, because a spill's bytes belong to the draw that
    // wrote them and not to the buffer.
    ID3D12Resource* spill_arena = nullptr;
    uint64_t spill_arena_bytes = 0;

    // The arena, made if it is not there yet.  Called with the device lock held.
    bool EnsureSpillArena(ID3D12Device* native_dev) {
        if (spill_arena) return true;
        if (!native_dev) return false;
        const uint64_t bytes = SpillArenaBytes();
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ID3D12Resource* made = nullptr;
        if (FAILED(native_dev->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&made))) ||
            !made) {
            return false;
        }
        spill_arena = made;
        spill_arena_bytes = bytes;
        return true;
    }

    // Defined below the pipeline library object, which its release needs the
    // whole of.
    ~D3D12XsDeviceState();
#endif
};

std::mutex g_mutex;
uint64_t g_next_handle = 0x12000001ull;
std::unordered_map<uint64_t, std::unique_ptr<D3D12XsDeviceState>> g_devices;
std::atomic<uint32_t> g_process_debug_flags{0};

// ---------------------------------------------------------------------------
// F49: the learned pixel-shader fallback
//
// The table is one file per machine, because the evidence in it is about the
// driver on this machine and not about the title, so it is one table per process
// rather than one per device. It is loaded the first time a translation asks for
// it and replaced, never edited in place, when a removal teaches it something: a
// lift that is already running keeps the table it started with, and a reader never
// sees a half-written vector.
// ---------------------------------------------------------------------------
std::mutex g_learned_mutex;
std::shared_ptr<const blackwall::gpu::LearnedShaderFallback> g_learned;
bool g_learned_loaded = false;

// Where this run learns. `BLACKWALL_LEARNED_FALLBACK` names a file a test can put
// in its own directory; otherwise the table lives under the user's local
// application data.
const std::string& LearnedFallbackPath() {
    static const std::string path = blackwall::gpu::LearnedShaderFallback::DefaultPath();
    return path;
}

std::shared_ptr<const blackwall::gpu::LearnedShaderFallback> LearnedFallbackTable() {
    std::lock_guard<std::mutex> lock(g_learned_mutex);
    if (!g_learned_loaded) {
        g_learned_loaded = true;
        // A file an earlier run wrote is honoured whether or not this run asked for
        // the deep capture: `BLACKWALL_DRED` names the capture, not the fallback the
        // capture already earned. Only recording a new entry is gated on it.
        auto table = std::make_shared<blackwall::gpu::LearnedShaderFallback>();
        table->Load(LearnedFallbackPath());
        g_learned = table;
    }
    return g_learned;
}

// F49: the tracker of a device handle, or null when the device is gone. A caller
// that already holds `g_mutex` reaches the state it looked up instead of calling
// this, because the mutex is not recursive.
TdrTracker* TdrOfDeviceHandle(uint64_t device_handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) return nullptr;
    return &it->second->tdr;
}

// Turns a removal into one learned entry. The shader is named by the newest
// command the breadcrumb ring recorded that used a state built from a pixel
// shader, and the reason is whatever the capture blamed the removal on. A removal
// that names no shader learns nothing, which is the honest answer when the ring
// holds no draw.
void LearnFromTdrRemoval(TdrTracker& tdr) {
    const uint64_t shader_hash = tdr.LastPixelShaderHash();
    if (shader_hash == 0) return;
    if (!blackwall::gpu::DredEnabled()) return;
    int32_t removal_reason = 0;
    uint64_t page_fault_va = 0;
    uint32_t stalled_op = 0;
    bool stalled_op_known = false;
    {
        std::lock_guard<std::mutex> lock(tdr.mutex);
        removal_reason = tdr.removed_reason;
        page_fault_va = tdr.dred.page_fault_va;
        const blackwall::gpu::DredBreadcrumbNode* stalled = tdr.dred.StalledNode();
        if (stalled != nullptr && stalled->last_completed >= 0 &&
            static_cast<size_t>(stalled->last_completed) < stalled->command_history.size()) {
            stalled_op = stalled->command_history[static_cast<size_t>(stalled->last_completed)];
            stalled_op_known = true;
        }
    }
    const blackwall::gpu::ShaderStallReason reason =
        blackwall::gpu::StallReasonOfRemoval(removal_reason, page_fault_va, stalled_op,
                                            stalled_op_known);
    std::lock_guard<std::mutex> lock(g_learned_mutex);
    const auto current = g_learned ? g_learned
                                   : std::make_shared<blackwall::gpu::LearnedShaderFallback>();
    auto updated = std::make_shared<blackwall::gpu::LearnedShaderFallback>(*current);
    if (!updated->Record(shader_hash, reason)) return;
    updated->Save(LearnedFallbackPath());
    g_learned = updated;
    g_learned_loaded = true;
    std::lock_guard<std::mutex> tracker_lock(tdr.mutex);
    ++tdr.learned_recorded;
}

bool TraceEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_TRACE");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    return enabled;
}

bool RealTitleMode() {
    const char* v = std::getenv("BLACKWALL_REAL_TITLE");
    return v && v[0] != '\0' && v[0] != '0';
}

bool PreferWarpFromEnv(bool fallback) {
    const char* v = std::getenv("BLACKWALL_PREFER_WARP");
    if (!v || v[0] == '\0') {
        return fallback;
    }
    return v[0] != '0';
}

// ---------------------------------------------------------------------------
// F21: the frame schedule behind PresentX
//
// The runner has one present target, so it has one schedule. `SetFrameIntervalX`
// states the interval the title wants, and `PresentX` (or `WaitFrameEventX`)
// holds each frame to its slot: the display's own vblank when the swap chain's
// output answers `IDXGIOutput::WaitForVBlank`, the runner's high-resolution timer
// when it does not. The schedule and its telemetry are the `PresentPacer` of
// src/gpu/present_pacing.cpp, which a test drives with an injected clock and no
// device; what lives here is the host clock, the host timer, the output and the
// counters the ABI hands out.
// ---------------------------------------------------------------------------
struct PresentPacingState {
    std::mutex mutex;
    blackwall::gpu::PresentPacer pacer;
    // Which half of a frame the schedule is in: `WaitFrameEventX` takes the slot
    // and `PresentX` closes it, so a title that waits for the frame origin and
    // then presents is paced once, not twice.
    bool slot_open = false;
    // What the title asked for, and whether it asked at all.
    uint32_t title_interval_us = 0;
    uint32_t title_period = 1;
    bool title_stated = false;
    // What the pacer was last configured with, so a title that restates the same
    // interval every frame does not restart the counters.
    bool applied = false;
    uint32_t applied_interval_us = 0;
    uint32_t applied_period = 0;
    uint32_t applied_refresh_hz = 0;
    bool applied_hardware_vblank = false;
#if defined(_WIN32)
    // The output the swap chain presents to. Every output ever attached is kept
    // alive for the life of the process: a vblank wait can be in flight on the
    // presenting thread while another thread re-attaches, and the count of
    // outputs a run makes is the count of swap chains a title makes.
    std::atomic<IDXGIOutput*> output{nullptr};
    uint32_t refresh_hz = 0;
#endif
};

PresentPacingState& PresentPacing() {
    static PresentPacingState state;
    return state;
}

// `--fcap N` (the `BLACKWALL_FCAP` the runner publishes) states a frame rate to
// hold instead of the title's own: a positive N is that rate, `0` turns pacing
// off, and the runner's default `-1` leaves the title's interval alone.
constexpr int64_t kFcapUnstated = -1;
int64_t FcapIntervalUs() {
    static const int64_t value = []() -> int64_t {
        const char* v = std::getenv("BLACKWALL_FCAP");
        if (!v || v[0] == '\0') return kFcapUnstated;
        char* end = nullptr;
        const long hz = std::strtol(v, &end, 10);
        if (end == v || hz < 0) return kFcapUnstated;
        if (hz == 0) return 0;
        return 1000000 / static_cast<int64_t>(hz);
    }();
    return value;
}

// Hardware VSync is what holds a frame by default, which is what the console's
// output does when nothing asks otherwise. `BLACKWALL_PRESENT_VSYNC=0` holds the
// frame on the timer instead, which is what a run with no display, or one that
// wants frame times independent of the desktop's compositor, asks for. The switch
// is read when a schedule is configured rather than once per process, so a run
// can compare the two clocks without being restarted.
bool PresentVsyncEnabled() {
    const char* v = std::getenv("BLACKWALL_PRESENT_VSYNC");
    return !(v && v[0] == '0');
}

#if defined(_WIN32)
// The present schedule's clock: the same high-resolution counter the frame
// statistics use, in microseconds.
int64_t PresentPacingClockUs() {
    static const int64_t freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    if (freq <= 0) return 0;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return (now.QuadPart * 1000000) / freq;
}

// The runner's own wait: a high-resolution waitable timer, so a frame is held to
// its slot to the millisecond instead of to the host's 15.6 ms tick.
void PresentPacingTimerWait(int64_t deadline_us) {
    static const HANDLE timer = [] {
        HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* high resolution */, TIMER_ALL_ACCESS);
        return t ? t : CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }();
    const int64_t remaining = deadline_us - PresentPacingClockUs();
    if (remaining <= 0) return;
    if (timer) {
        LARGE_INTEGER due{};
        due.QuadPart = -(remaining * 10);  // 100 ns units, relative
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer, INFINITE);
            return;
        }
    }
    Sleep(static_cast<DWORD>((remaining + 999) / 1000));
}

bool PresentPacingVblankWait() {
    IDXGIOutput* output = PresentPacing().output.load(std::memory_order_acquire);
    if (!output) return false;
    return SUCCEEDED(output->WaitForVBlank());
}
#endif

// Applies what the title (or `--fcap`) asked for to the pacer. The caller holds
// the state's mutex. The pacer is reconfigured only when a number it was
// configured with changes, because configuring it clears the counters a run
// reports.
void PresentPacingApplyLocked(PresentPacingState& state) {
    int64_t interval_us = state.title_stated ? static_cast<int64_t>(state.title_interval_us) : 0;
    const int64_t fcap = FcapIntervalUs();
    if (fcap != kFcapUnstated) interval_us = fcap;
    if (interval_us < 0) interval_us = 0;
    if (interval_us > 1000000) interval_us = 0;

#if defined(_WIN32)
    const bool hardware_vblank = PresentVsyncEnabled() && state.output.load(std::memory_order_acquire) != nullptr;
#else
    const bool hardware_vblank = false;
#endif
    const uint32_t period = state.title_period == 0 ? 1u : state.title_period;

    const uint32_t refresh_hz =
#if defined(_WIN32)
        state.refresh_hz;
#else
        0u;
#endif
    if (state.applied && state.applied_interval_us == static_cast<uint32_t>(interval_us) &&
        state.applied_period == period && state.applied_refresh_hz == refresh_hz &&
        state.applied_hardware_vblank == hardware_vblank) {
        return;
    }

    if (!state.applied) {
        // Installed once: the clock, the timer and the vblank wait outlive every
        // configuration, because a reconfiguration is a change of numbers, not of
        // the host they are measured on.
#if defined(_WIN32)
        state.pacer.SetClock(&PresentPacingClockUs);
        state.pacer.SetTimerWait(&PresentPacingTimerWait);
        state.pacer.SetVblankWait(&PresentPacingVblankWait);
#endif
    }
    blackwall::gpu::PacingConfig config{};
    config.interval_us = static_cast<uint32_t>(interval_us);
    config.max_latency_intervals = period;
    config.refresh_hz = refresh_hz;
    config.hardware_vblank = hardware_vblank;
    state.pacer.Configure(config);
    state.applied = true;
    state.applied_interval_us = config.interval_us;
    state.applied_period = period;
    state.applied_refresh_hz = refresh_hz;
    state.applied_hardware_vblank = hardware_vblank;
}

void PresentPacingSetInterval(uint32_t interval_us, uint32_t period) {
    PresentPacingState& state = PresentPacing();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] pacing interval set to " << interval_us
                  << " us (period " << period << ", fcap " << FcapIntervalUs() << ")"
                  << "\n";
    }
    state.title_interval_us = interval_us <= 1000000 ? interval_us : 0;
    state.title_period = period == 0 ? 1u : period;
    state.title_stated = true;
    PresentPacingApplyLocked(state);
}

#if defined(_WIN32)
// Names the output the swap chain presents to, which is what makes hardware VSync
// possible at all: an output that answers `IDXGIOutput::WaitForVBlank` is the
// display's own clock, and its refresh rate is the interval a title that never
// called `SetFrameIntervalX` is held to.
void PresentPacingAttachSwapChain(IDXGISwapChain* swap_chain) {
    if (!swap_chain) return;
    // The chain's own output first: that is the display the frame lands on. A
    // window on a desktop DXGI cannot place (a session with no attached monitor,
    // which is what a CI run and a remote desktop both are) answers no containing
    // output, and the adapter's first output is the next best statement of which
    // display's vblank the frame is held to.
    IDXGIOutput* output = nullptr;
    if (FAILED(swap_chain->GetContainingOutput(&output)) || !output) {
        output = nullptr;
        IDXGIFactory1* factory = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) &&
            factory) {
            IDXGIAdapter1* adapter = nullptr;
            if (SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && adapter) {
                if (FAILED(adapter->EnumOutputs(0, &output))) output = nullptr;
                adapter->Release();
            }
            factory->Release();
        }
    }
    if (!output) {
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] the host names no output, so frames are held by the "
                         "runner's timer\n";
        }
        return;
    }

    uint32_t refresh_hz = 0;
    DXGI_SWAP_CHAIN_DESC desc{};
    if (SUCCEEDED(swap_chain->GetDesc(&desc)) && desc.BufferDesc.RefreshRate.Numerator != 0 &&
        desc.BufferDesc.RefreshRate.Denominator != 0) {
        refresh_hz = desc.BufferDesc.RefreshRate.Numerator / desc.BufferDesc.RefreshRate.Denominator;
    }
    if (refresh_hz == 0) {
        // A flip-model swap chain leaves the desc's rate at 0/1: the output's own
        // closest mode is the display's rate.
        DXGI_MODE_DESC closest{};
        if (SUCCEEDED(output->FindClosestMatchingMode(&desc.BufferDesc, &closest, nullptr)) &&
            closest.RefreshRate.Numerator != 0 && closest.RefreshRate.Denominator != 0) {
            refresh_hz = closest.RefreshRate.Numerator / closest.RefreshRate.Denominator;
        }
    }

    PresentPacingState& state = PresentPacing();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.output.load(std::memory_order_acquire) != output) {
        // The output is kept alive for the process, as the pacer may be waiting on
        // it on the presenting thread (see the state's comment).
        output->AddRef();
        state.output.store(output, std::memory_order_release);
    }
    state.refresh_hz = refresh_hz;
    PresentPacingApplyLocked(state);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] present output attached (refresh=" << refresh_hz
                  << " Hz, hardware VSync " << (state.applied_hardware_vblank ? "on" : "off") << ")\n";
    }
}
#endif

// Waits for the frame origin: one slot per call, because a title that asks for
// two frame origins in a row is asking for two frames. Blocks for as long as the
// schedule says, which is why no other lock is held across it.
void PresentPacingWaitFrameOrigin() {
    PresentPacingState& state = PresentPacing();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.applied) PresentPacingApplyLocked(state);
    state.pacer.BeginFrame();
    state.slot_open = true;
}

// Takes the present's slot, unless the frame already has one: a title that waited
// for the frame origin took it there, and its present closes that one instead of
// waiting for a second.
void PresentPacingPresentBegin() {
    PresentPacingState& state = PresentPacing();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.applied) PresentPacingApplyLocked(state);
    if (state.slot_open) return;
    state.pacer.BeginFrame();
    state.slot_open = true;
}

// Closes the frame's slot and records the frame against it.
void PresentPacingEndFrame(bool presented) {
    PresentPacingState& state = PresentPacing();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.slot_open) return;
    state.pacer.EndFrame(presented);
    state.slot_open = false;
}

// The console-to-PC translation layer is a class B change: off unless a run
// asks for it (docs/D3D12X_TRANSLATION.md, section 8). With the switch off,
// every call site that consults it computes exactly what it computed before.
bool D3d12xTranslateEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_D3D12X_TRANSLATE");
        return v && v[0] == '1';
    }();
    return enabled;
}

// F8: the console's extended device and command-list slots (a derived pipeline
// state, the inline upload ring, the sample-mask override, rectangle lists and
// the bottom-of-pipe writes and waits). Class B as well: with the switch off
// each of those slots is the `E_NOTIMPL` stub it was before, and no pipeline
// state keeps the description a derived state would be rebuilt from.

bool ExtendedSlotsEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_D3D12X_EXTENDED_SLOTS");
        return v && v[0] == '1';
    }();
    return enabled;
}

// F71: the cross-dimension SRV translation and the console render-target
// stand-in formats. A class B change like the slots above: with the switch off
// the shim hands the host the view dimension and the format the console named,
// exactly as it did before this stage, and the translation rules are exercised
// by their own tests and by a run that asks for them.
bool D3D12XFormatParityEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_D3D12X_FORMAT_PARITY");
        return v && v[0] == '1';
    }();
    return enabled;
}

// N7: the shader-heap ceiling in front of the graphics pipeline compile. A class
// B change, so it is off unless the run asks for it. The runner publishes the
// switch in the process environment (`--shader-heap-ceiling`), because this DLL
// carries its own copy of the core library and never sees the runner's
// `EmulatorConfig`; with the switch off no byte is counted, nothing is admitted
// and every compile below is the single driver call it was before.
bool ShaderHeapCeilingArmed() {
    static const bool armed = []() {
        const std::string name(blackwall::gpu::kShaderHeapCeilingEnvVar);
        return blackwall::gpu::ShaderHeapCeilingSwitchIsOn(std::getenv(name.c_str()));
    }();
    return armed;
}

// ---------------------------------------------------------------------------
// F8: the bottom of the pipe
// ---------------------------------------------------------------------------
//
// `WriteValueImmediate` writes a value into GPU memory and `WaitOnAddress` waits
// for one, both at the bottom of the pipe. The host has neither command. What it
// has is a copy from a staging buffer on the queue that submits - which runs
// after everything the submission carries - and a queue wait on a fence, which
// runs before it. So a write becomes a staged copy recorded on the submitting
// queue after the title's lists, and a wait becomes a queue wait on the fence
// that copy armed. Nothing is split, nothing is stalled on the CPU, and the
// ordering is the ordering the console gives.
#if defined(_WIN32)
struct XboxD3D12ResourceProxy;

// The largest value a bottom-of-pipe write carries, and so the room one staging
// buffer has to give each write. A write is one 32- or 64-bit word.
constexpr uint64_t kBottomOfPipeWordBytes = 8;
// How many words one staging buffer holds before another is made. A title that
// writes more than this in one submission gets a second buffer rather than a
// silent drop.
constexpr uint64_t kBottomOfPipeStagingWords = 4096;
// How many GPU addresses the runner will hold a bottom-of-pipe target for. A
// title that hands out more is not a title this stage serves, and the registry
// says so rather than growing without a bound.
constexpr size_t kBottomOfPipeRangeLimit = 4096;

// A GPU address the runner handed out, and the resource it names. The entry is
// made when the title learns the address (GetGPUVirtualAddress) and gone when
// the resource is released, so a write can never resolve to a resource the title
// no longer owns.
struct BottomOfPipeRange {
    XboxD3D12ResourceProxy* owner = nullptr;
    uint64_t address = 0;
    uint64_t size = 0;
};

std::mutex g_bop_ranges_mutex;
std::vector<BottomOfPipeRange> g_bop_ranges;

bool ResolveBottomOfPipeAddress(uint64_t address, XboxD3D12ResourceProxy** owner, uint64_t* offset);

// The fences a queued write is ordered behind. A wait recorded on another queue
// resolves one of these by id, which is why the table exists at all.
struct BottomOfPipeFenceEntry {
    uint64_t id = 0;
    ID3D12Fence* fence = nullptr;
};
std::mutex g_bop_fence_mutex;
std::vector<BottomOfPipeFenceEntry> g_bop_fence_table;
uint64_t g_bop_next_fence_id = 1;
// The values the runner has queued a write for, guarded by the same lock.
d3d12x::BottomOfPipeFences g_bop_fences;

uint64_t PublishBottomOfPipeFence(ID3D12Fence* fence) {
    std::lock_guard<std::mutex> lock(g_bop_fence_mutex);
    BottomOfPipeFenceEntry entry;
    entry.id = g_bop_next_fence_id++;
    entry.fence = fence;
    g_bop_fence_table.push_back(entry);
    return entry.id;
}

void WithdrawBottomOfPipeFence(uint64_t id) {
    std::lock_guard<std::mutex> lock(g_bop_fence_mutex);
    for (size_t i = 0; i < g_bop_fence_table.size(); ++i) {
        if (g_bop_fence_table[i].id == id) {
            g_bop_fence_table.erase(g_bop_fence_table.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }
}

// The host fence behind one id, with a reference held for the caller.
ID3D12Fence* BottomOfPipeFenceById(uint64_t id) {
    std::lock_guard<std::mutex> lock(g_bop_fence_mutex);
    for (const auto& entry : g_bop_fence_table) {
        if (entry.id == id && entry.fence) {
            entry.fence->AddRef();
            return entry.fence;
        }
    }
    return nullptr;
}

// One queue's staging for the writes it applies: the words themselves, the small
// list that copies them out, and the fence that says when those copies have run.
// The buffer, allocator and fence are the queue's and live as long as it does.
struct BottomOfPipeContext {
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Resource* staging = nullptr;
    void* mapped = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t fence_id = 0;
    uint64_t value = 0;
    bool recorded = false;
    // The words already handed out of this staging buffer. A value that no
    // longer fits goes into a second buffer.
    uint64_t words_used = 0;
};

void ReleaseBottomOfPipeContext(BottomOfPipeContext* ctx);

#endif  // _WIN32

// The ceiling this module's pipelines are measured against: one budget for the
// process, at the limit the runner published and the header's floor and headroom,
// built on first use so a run with the switch off never constructs it.
blackwall::gpu::ShaderHeap& ShimShaderHeap() {
    static blackwall::gpu::ShaderHeap heap([]() {
        blackwall::gpu::ShaderHeapCeiling ceiling;
        const std::string limit_name(blackwall::gpu::kShaderHeapLimitEnvVar);
        ceiling.limit_bytes =
            blackwall::gpu::ShaderHeapLimitFromValue(std::getenv(limit_name.c_str()));
        return ceiling;
    }());
    return heap;
}

// F9: the console descriptor heap mirror. A class B change, so it is off unless
// the run asks for it; with it off no heap is pooled, no slot is tracked and
// every write is the host write it was before.
bool DescriptorMirrorArmed() {
    static const bool armed = []() {
        const std::string name(blackwall::gpu::kDescriptorMirrorEnvVar);
        return blackwall::gpu::DescriptorMirrorSwitchIsOn(std::getenv(name.c_str()));
    }();
    return armed;
}

// The host's own ceiling on a shader-visible heap, read once. A run that knows
// the adapter's limit publishes it; a run that does not gets the Tier 3 number
// the mirror is built around.
uint32_t ShimHostDescriptorLimit() {
    static const uint32_t limit = []() {
        const std::string name(blackwall::gpu::kDescriptorHostLimitEnvVar);
        const uint32_t published =
            blackwall::gpu::HostDescriptorLimitFromValue(std::getenv(name.c_str()));
        return published < blackwall::gpu::kMinHostDescriptorPool
                   ? blackwall::gpu::kMinHostDescriptorPool
                   : published;
    }();
    return limit;
}

// F65: the largest descriptor count a heap creation on this host adapter may
// name, from the adapter the backend probed. An Intel Xe-HPG or Xe2 driver
// fails a shader-visible heap of 2,000,000 slots where every other vendor's
// accepts one, so on those boards the creation is clamped and the console's
// own slot count is served through the mirror, exactly as heaps above the
// mirror's own limit already are. A host that was never probed names no
// ceiling and clamps nothing.
uint32_t ShimDescriptorHeapCeiling() {
    static const uint32_t ceiling = []() {
        if (!blackwall::HasProbedD3D12Capabilities()) return 0u;
        return blackwall::D3D12DescriptorHeapCeiling(blackwall::LastProbedD3D12Capabilities());
    }();
    return ceiling;
}

// Whether a console heap is larger than the host heap it can be given. Only a
// shader-visible CBV/SRV/UAV or sampler heap is ever named by a root table, so
// only those two are pooled; a render-target or depth heap keeps its size.
bool HeapNeedsMirror(const D3D12XBOX_DESCRIPTOR_HEAP_DESC& desc) {
    if (!DescriptorMirrorArmed()) return false;
    if (desc.NumDescriptors <= ShimHostDescriptorLimit()) return false;
    return desc.Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
           desc.Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER;
}

#if defined(_WIN32)
// F27: whether a heap the COM device slot is asked for is one the mirror serves.
// It is the handle path's rule - armed, shader-visible views or samplers, and
// more slots than the host pool has - over the description the COM slot takes,
// so the two paths pool exactly the same heaps.
bool MirrorComDescriptorHeap(bool armed, const D3D12_DESCRIPTOR_HEAP_DESC& desc) {
    if (!armed) return false;
    if (desc.NumDescriptors <= ShimHostDescriptorLimit()) return false;
    return desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
           desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
}
#endif

// The bytes a graphics pipeline state asks the driver for: the stages it names.
// A stage that is not set carries no bytecode, so the sum is over the stages the
// description actually has.
#if defined(_WIN32)
std::uint64_t GraphicsShaderBytecodeBytes(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
    std::uint64_t bytes = 0;
    const D3D12_SHADER_BYTECODE* stages[] = {&desc.VS, &desc.PS, &desc.DS, &desc.HS, &desc.GS};
    for (const D3D12_SHADER_BYTECODE* stage : stages) {
        if (stage->pShaderBytecode != nullptr) {
            bytes += static_cast<std::uint64_t>(stage->BytecodeLength);
        }
    }
    return bytes;
}
#endif

// ---------------------------------------------------------------------------
// Xbox ID3D12Device / IDXGIDevice / IDXGIAdapter / ID3D12CommandQueue COM
// vtable proxies for real Scarlett binaries.
// Never hands back raw host PC COM pointers to guest code; translates only
// verified guest vtable slots and logs any unimplemented slot calls.
// ---------------------------------------------------------------------------
using ComVtableFn = intptr_t (BLACKWALL_GDK_CALLBACK*)(void*, uintptr_t, uintptr_t, uintptr_t);

struct ProxyGuid {
    uint32_t d1;
    uint16_t d2;
    uint16_t d3;
    uint8_t d4[8];
};

bool ProxyGuidEquals(uintptr_t riid, const ProxyGuid& g) {
    return riid != 0 && std::memcmp(reinterpret_cast<const void*>(riid), &g, sizeof(ProxyGuid)) == 0;
}

// Standard DXGI / D3D12 IIDs verified from target disassembly
constexpr ProxyGuid kIidIDXGIDevice = {
    0x54EC77FAu, 0x1377u, 0x44E6u, {0x8C, 0x32, 0x88, 0xFD, 0x5F, 0x44, 0xC8, 0x4C}};
constexpr ProxyGuid kIidIDXGIAdapter = {
    0x2411E7E1u, 0x12ACu, 0x4CCFu, {0xBD, 0x14, 0x97, 0x98, 0xE8, 0x53, 0x4D, 0xC0}};
constexpr ProxyGuid kIidIDXGIAdapter1 = {
    0x29038F61u, 0x3839u, 0x4626u, {0x91, 0xFD, 0x08, 0x68, 0x79, 0x01, 0x1A, 0x05}};
constexpr ProxyGuid kIidIDXGIDevice1 = {
    0x77DB970Fu, 0x6276u, 0x48BAu, {0xBA, 0x28, 0x07, 0x01, 0x43, 0xB4, 0x39, 0x2C}};

// ---------------------------------------------------------------------------
// F27: the Agility SDK's byte-offset buffer views
// ---------------------------------------------------------------------------
//
// A host buffer SRV is stated in elements, and its `FirstElement` and
// `NumElements` are 32-bit, so a console view whose byte range runs past 4 GiB
// has no element form at all. Asking the host for one anyway is not a failed
// call: the driver removes the device, far from the descriptor the title wrote.
// The Agility SDK answers this with a view dimension that states the range in
// bytes and a method that reports a refusal instead of removing the device:
//
//   * `D3D12_FEATURE_D3D12_OPTIONS22` (asked for by value, so a runtime whose
//     `D3D12_FEATURE` stops before it answers `E_INVALIDARG`) states
//     `CreateByteOffsetViewsSupported`, the driver's answer;
//   * `ID3D12Device15::TryCreateShaderResourceView` writes the view. That
//     interface is `ID3D12Device14`'s own 82 slots plus its two
//     trim-notification callbacks, so the method is vtable slot 84; the
//     interface is asked for by its IID and released again, so nothing here
//     keeps a device alive.
constexpr GUID kGuidID3D12Device15 = {
    0x76CFF76Fu, 0x1E9Bu, 0x4450u, {0x8C, 0xDC, 0x34, 0xF1, 0xAF, 0x78, 0x8E, 0x5B}};
constexpr uintptr_t kDevice15TryCreateShaderResourceViewSlot = 84;

// `D3D12_BUFFER_SRV_BYTE_OFFSET`, the union member a view of the byte-offset
// dimension carries: two 64-bit fields, then the stride and the flags. It is the
// same 24 bytes as the element form it overlays, so the host's own description
// takes it as it stands.
struct BufferSrvByteOffset {
    uint64_t offset;
    uint64_t size;
    uint32_t structure_byte_stride;
    uint32_t flags;
};
static_assert(sizeof(BufferSrvByteOffset) == sizeof(D3D12_BUFFER_SRV),
              "a byte-offset buffer SRV overlays the element one");
constexpr uint32_t kSrvDimensionBufferByteOffset = 12;

// Whether the device creates byte-offset buffer views, asked once per device and
// remembered on it: the answer is a property of the adapter and the runtime, not
// of a call. -1 is "not asked yet".
bool DeviceCreatesByteOffsetViews(std::atomic<int32_t>& cached, ID3D12Device* device) {
    const int32_t known = cached.load(std::memory_order_acquire);
    if (known >= 0) return known != 0;
    blackwall::D3D12CoreCapabilities caps{};
    const bool supported =
        device != nullptr && blackwall::ProbeD3D12Device(device, caps).ok() &&
        caps.create_byte_offset_views_supported;
    cached.store(supported ? 1 : 0, std::memory_order_release);
    return supported;
}

#if defined(_WIN32)
// Writes `plan` as a byte-offset buffer SRV through the device's own
// `ID3D12Device15`. False when the interface is not there or the driver refused
// the view, which is the caller's cue to fall back to the element form.
bool TryCreateByteOffsetBufferSrv(ID3D12Device* device, ID3D12Resource* resource,
                                  const blackwall::gpu::HostBufferSrvPlan& plan,
                                  uint32_t format, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    if (device == nullptr) return false;
    // The interface is named by its IID alone: a build of this tree against an
    // SDK that declares ID3D12Device15 still hands the same 84th slot, and one
    // that does not declare it would not compile against the name.
    void* device15 = nullptr;
    if (FAILED(device->QueryInterface(kGuidID3D12Device15, &device15)) ||
        device15 == nullptr) {
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = static_cast<DXGI_FORMAT>(format);
    desc.ViewDimension = static_cast<D3D12_SRV_DIMENSION>(kSrvDimensionBufferByteOffset);
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    BufferSrvByteOffset range{plan.byte_offset, plan.byte_size, plan.structure_stride, 0u};
    std::memcpy(&desc.Buffer, &range, sizeof(range));
    void** vtable = *reinterpret_cast<void***>(device15);
    using TryCreateSrvFn = HRESULT(STDMETHODCALLTYPE*)(void*, ID3D12Resource*,
                                                       const D3D12_SHADER_RESOURCE_VIEW_DESC*,
                                                       D3D12_CPU_DESCRIPTOR_HANDLE);
    const auto* slot = vtable != nullptr ? vtable[kDevice15TryCreateShaderResourceViewSlot]
                                         : nullptr;
    HRESULT hr = E_NOINTERFACE;
    if (slot != nullptr) {
        hr = reinterpret_cast<TryCreateSrvFn>(slot)(device15, resource, &desc, handle);
    }
    static_cast<IUnknown*>(device15)->Release();
    return SUCCEEDED(hr);
}

// The sanitized view a range with no host form becomes: a null buffer SRV, which
// a shader reads as zeros. It is written instead of a view the driver would
// remove the device for, so the frame that names it costs one wrong read rather
// than the device.
void WriteNullBufferSrv(ID3D12Device* device, uint32_t format, uint32_t structure_stride,
                        D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    if (device == nullptr) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (structure_stride != 0) {
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.Buffer.StructureByteStride = structure_stride;
    } else {
        desc.Format = static_cast<DXGI_FORMAT>(format) == DXGI_FORMAT_R32_TYPELESS
                          ? DXGI_FORMAT_R32_UINT
                          : static_cast<DXGI_FORMAT>(format);
    }
    desc.Buffer.FirstElement = 0;
    desc.Buffer.NumElements = 0;
    device->CreateShaderResourceView(nullptr, &desc, handle);
}
#endif  // _WIN32

// A title gets its output from IDXGIAdapter::EnumOutputs only to hand it to
// SetFrameIntervalX, so the output is an identity with a reference count.
struct XboxDXGIOutputProxy {
    const ComVtableFn* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
};

intptr_t BLACKWALL_GDK_CALLBACK OutputProxyQueryInterface(void* self, uintptr_t, uintptr_t ppv, uintptr_t) {
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    static_cast<XboxDXGIOutputProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK OutputProxyAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxDXGIOutputProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

intptr_t BLACKWALL_GDK_CALLBACK OutputProxyRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxDXGIOutputProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) delete obj;
    return static_cast<intptr_t>(rem);
}

template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK OutputProxyTracedSlot(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxIDXGIOutput::vtable[" << Slot
                  << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
                  << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}

template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeOutputProxyVtable(std::index_sequence<Is...>) {
    return {
        &OutputProxyQueryInterface,
        &OutputProxyAddRef,
        &OutputProxyRelease,
        &OutputProxyTracedSlot<static_cast<int>(Is + 3)>...,
    };
}

const auto kXboxDXGIOutputProxyVtbl = MakeOutputProxyVtable(std::make_index_sequence<21>{});

struct XboxDXGIAdapterProxy {
    const ComVtableFn* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
#if defined(_WIN32)
    IDXGIAdapter1* pc_adapter = nullptr;
#endif
};

intptr_t BLACKWALL_GDK_CALLBACK AdapterProxyQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<XboxDXGIAdapterProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    if (TraceEnabled() && riid) {
        const auto* g = reinterpret_cast<const uint32_t*>(riid);
        std::cerr << "[Blackwall][d3d12_xs] XboxIDXGIAdapter::QueryInterface("
                  << std::hex << g[0] << "-" << g[1] << "-" << g[2] << "-" << g[3] << std::dec << ")\n";
    }
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK AdapterProxyAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxDXGIAdapterProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

intptr_t BLACKWALL_GDK_CALLBACK AdapterProxyRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxDXGIAdapterProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
#if defined(_WIN32)
        if (obj->pc_adapter) obj->pc_adapter->Release();
#endif
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}

intptr_t BLACKWALL_GDK_CALLBACK AdapterProxyGetDesc(void* self, uintptr_t pDesc, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxDXGIAdapterProxy*>(self);
    if (!pDesc) return static_cast<intptr_t>(E_INVALIDARG);
    if (obj->pc_adapter) {
        return static_cast<intptr_t>(obj->pc_adapter->GetDesc(reinterpret_cast<DXGI_ADAPTER_DESC*>(pDesc)));
    }
#endif
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}

intptr_t BLACKWALL_GDK_CALLBACK AdapterProxyGetDesc1(void* self, uintptr_t pDesc, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxDXGIAdapterProxy*>(self);
    if (!pDesc) return static_cast<intptr_t>(E_INVALIDARG);
    if (obj->pc_adapter) {
        return static_cast<intptr_t>(obj->pc_adapter->GetDesc1(reinterpret_cast<DXGI_ADAPTER_DESC1*>(pDesc)));
    }
#endif
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}

// IDXGIAdapter::EnumOutputs (+0x38), observed at 0x1404f5290 in a title: one output.
intptr_t BLACKWALL_GDK_CALLBACK AdapterProxyEnumOutputs(void* /*self*/, uintptr_t index, uintptr_t ppOutput, uintptr_t) {
    auto** out = reinterpret_cast<void**>(ppOutput);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    *out = nullptr;
    if (static_cast<uint32_t>(index) != 0) return static_cast<intptr_t>(static_cast<int32_t>(0x887A0002u));
    auto* output = new XboxDXGIOutputProxy();
    output->lpVtbl = kXboxDXGIOutputProxyVtbl.data();
    *out = output;
    return 0;
}

template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK AdapterProxyTracedSlot(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxIDXGIAdapter::vtable[" << Slot
                  << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
                  << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}

template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeAdapterProxyVtable(std::index_sequence<Is...>) {
    return {
        &AdapterProxyQueryInterface,
        &AdapterProxyAddRef,
        &AdapterProxyRelease,
        &AdapterProxyTracedSlot<static_cast<int>(Is + 3)>...,
    };
}

std::array<ComVtableFn, 24> BuildAdapterProxyVtable() {
    auto vtbl = MakeAdapterProxyVtable(std::make_index_sequence<21>{});
    vtbl[7] = &AdapterProxyEnumOutputs;
    vtbl[8] = &AdapterProxyGetDesc;
    vtbl[10] = &AdapterProxyGetDesc1;
    return vtbl;
}

const auto kXboxDXGIAdapterProxyVtbl = BuildAdapterProxyVtable();

// The marker a heap proxy carries, so the inspection export below can tell one
// of the shim's heaps from a pointer it was not handed.
constexpr uint32_t kDescHeapProxyMagic = 0x48454150u;  // 'HEAP'

struct XboxD3D12DescriptorHeapProxy {
    const ComVtableFn* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
    uint32_t magic = kDescHeapProxyMagic;
    // The console device the heap was made on, so `GetDevice` answers with the
    // proxy the title made it through rather than with a host device its own
    // slots do not understand.
    void* owner_device = nullptr;
#if defined(_WIN32)
    ID3D12DescriptorHeap* pc_heap = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC orig_desc{};
    // The host's own stride between two descriptors, read when the heap was
    // made: a console heap carries no descriptor size.
    uint32_t increment = 0;
    // How many descriptors the host heap has. It is `orig_desc.NumDescriptors`
    // unless the heap is mirrored, in which case it is the pool's size.
    uint32_t host_descriptors = 0;
    // The host heap's own CPU start, which is where a descriptor is actually
    // written, and the base a title is handed. The two are the same for a heap
    // the host made whole; a mirrored heap is handed a base of its own, because
    // its console slots run past the end of the host heap and a handle the title
    // computed there has to name a console slot, not host memory.
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_start{};
    D3D12_CPU_DESCRIPTOR_HANDLE virtual_start{};
    // F27: the mirror a console heap larger than the host's view limit is served
    // through. It is null on a heap the host made whole, which is every heap of a
    // run that did not arm the mirror.
    std::unique_ptr<blackwall::gpu::DescriptorMirror> mirror;
    // The host device behind the heap, so a recycled slot can be cleared with a
    // null view before it is written again.
    ID3D12Device* native_device = nullptr;
#endif
};

#if defined(_WIN32)
// F27: the mirrored COM heaps of this run, which is what turns a descriptor
// handle a title computed from a heap's own CPU start into the host slot the
// mirror placed it at. Only a mirrored heap is in here, so a run that never
// crosses the host's limit never looks at the list; the mirror itself takes no
// lock at all on a slot that is already resident, and one of its 64 shard locks
// only when a slot has to be placed.
std::mutex g_mirrored_heaps_mutex;
std::vector<XboxD3D12DescriptorHeapProxy*> g_mirrored_heaps;
// How many mirrored heaps the run has. The write path reads it before it takes
// the registry's lock, so a title with no pooled heap pays one atomic load per
// descriptor rather than a lock.
std::atomic<uint32_t> g_mirrored_heap_count{0};
// F44: the bulk descriptor copies that were staged one descriptor at a time and
// those that were refused, so a run can say the staging path was really taken
// and a refused copy is not a silent no-op.
std::atomic<uint64_t> g_descriptor_copy_staged{0};
std::atomic<uint64_t> g_descriptor_copy_refusals{0};

// The next base a mirrored heap hands out. A descriptor handle is an opaque
// SIZE_T a title only does arithmetic on, so a mirrored heap's base lives in an
// address range no adapter's descriptors occupy and its slots are the console's
// own indices. Each heap reserves room for every slot it has, so two heaps never
// overlap.
std::atomic<uint64_t> g_next_virtual_descriptor_base{0x40000000ull};

D3D12_CPU_DESCRIPTOR_HANDLE AllocateVirtualDescriptorBase(uint32_t console_slots,
                                                          uint32_t increment) {
    const uint64_t span =
        (static_cast<uint64_t>(console_slots) + 1u) * (increment == 0 ? 32u : increment);
    D3D12_CPU_DESCRIPTOR_HANDLE base{};
    base.ptr = static_cast<SIZE_T>(
        g_next_virtual_descriptor_base.fetch_add(span, std::memory_order_relaxed));
    return base;
}

void RegisterMirroredHeap(XboxD3D12DescriptorHeapProxy* heap) {
    std::lock_guard<std::mutex> lock(g_mirrored_heaps_mutex);
    g_mirrored_heaps.push_back(heap);
    g_mirrored_heap_count.fetch_add(1, std::memory_order_release);
}

void UnregisterMirroredHeap(XboxD3D12DescriptorHeapProxy* heap) {
    std::lock_guard<std::mutex> lock(g_mirrored_heaps_mutex);
    for (auto it = g_mirrored_heaps.begin(); it != g_mirrored_heaps.end(); ++it) {
        if (*it == heap) {
            g_mirrored_heaps.erase(it);
            g_mirrored_heap_count.fetch_sub(1, std::memory_order_release);
            return;
        }
    }
}

// The mirrored heap a CPU descriptor handle names, and how far into the console
// heap the handle is. A handle outside every mirrored heap is not one of theirs
// and the caller leaves it alone.
bool FindMirroredHeapForHandle(D3D12_CPU_DESCRIPTOR_HANDLE handle,
                               XboxD3D12DescriptorHeapProxy*& out_heap,
                               uint32_t& out_console_slot) {
    std::lock_guard<std::mutex> lock(g_mirrored_heaps_mutex);
    for (XboxD3D12DescriptorHeapProxy* heap : g_mirrored_heaps) {
        if (heap == nullptr || heap->mirror == nullptr || heap->increment == 0) continue;
        const uint64_t start = heap->virtual_start.ptr;
        const uint64_t end =
            start + static_cast<uint64_t>(heap->orig_desc.NumDescriptors) * heap->increment;
        if (handle.ptr < start || handle.ptr >= end) continue;
        const uint64_t index = (handle.ptr - start) / heap->increment;
        if (index >= heap->orig_desc.NumDescriptors) continue;
        out_heap = heap;
        out_console_slot = static_cast<uint32_t>(index);
        return true;
    }
    return false;
}

// The host slots a mirrored heap recycled, cleared before anything new is
// written into them: a recycled descriptor must not keep a view of a resource
// that may already be gone. The slot about to be written is skipped, because the
// write that follows replaces it whole.
void ClearRecycledHeapSlots(XboxD3D12DescriptorHeapProxy& heap, uint32_t except_slot) {
    if (!heap.mirror || !heap.pc_heap || !heap.native_device) return;
    const std::vector<uint32_t> clears = heap.mirror->TakeClears();
    for (uint32_t host_slot : clears) {
        if (host_slot == except_slot) continue;
        D3D12_CPU_DESCRIPTOR_HANDLE target = heap.cpu_start;
        target.ptr += static_cast<SIZE_T>(host_slot) * heap.increment;
        if (heap.orig_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            D3D12_SAMPLER_DESC d{};
            d.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            d.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            d.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            d.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            d.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            d.MaxLOD = 0.0f;
            heap.native_device->CreateSampler(&d, target);
        } else {
            D3D12_CONSTANT_BUFFER_VIEW_DESC d{};
            heap.native_device->CreateConstantBufferView(&d, target);
        }
    }
}

// F44: the spans the bulk-copy plan is made over, which are the mirrored heaps
// of this run as the title sees them: the handle base it was handed, the bytes
// that base spans and the console's own stride. A heap the host made whole is
// not in here - its handles are host memory and the plan copies them whole.
std::vector<blackwall::gpu::d3d12x::DescriptorHeapSpan> MirroredDescriptorSpans() {
    std::vector<blackwall::gpu::d3d12x::DescriptorHeapSpan> spans;
    if (g_mirrored_heap_count.load(std::memory_order_acquire) == 0) return spans;
    std::lock_guard<std::mutex> lock(g_mirrored_heaps_mutex);
    spans.reserve(g_mirrored_heaps.size());
    for (XboxD3D12DescriptorHeapProxy* heap : g_mirrored_heaps) {
        if (heap == nullptr || heap->mirror == nullptr || heap->increment == 0) continue;
        blackwall::gpu::d3d12x::DescriptorHeapSpan span;
        span.base = heap->virtual_start.ptr;
        span.size = static_cast<std::uint64_t>(heap->orig_desc.NumDescriptors) * heap->increment;
        span.console_increment = heap->increment;
        span.mirrored = true;
        spans.push_back(span);
    }
    return spans;
}

// F27: the host slot a console descriptor handle must be written at. False when
// the pool had no unpinned slot to give, which is the only case the write is
// refused in: a mirrored heap never writes over a window a binding still names.
bool TranslateMirroredDescriptorHandle(D3D12_CPU_DESCRIPTOR_HANDLE& handle) {
    if (g_mirrored_heap_count.load(std::memory_order_acquire) == 0) return true;
    XboxD3D12DescriptorHeapProxy* heap = nullptr;
    uint32_t console_slot = 0;
    if (!FindMirroredHeapForHandle(handle, heap, console_slot)) return true;
    const auto target = heap->mirror->BeginWrite(console_slot);
    if (target.host_slot == blackwall::gpu::kInvalidDescriptorSlot) {
        return false;
    }
    handle.ptr = heap->cpu_start.ptr +
                 static_cast<SIZE_T>(target.host_slot) * heap->increment;
    ClearRecycledHeapSlots(*heap, target.host_slot);
    return true;
}
#endif  // _WIN32

intptr_t BLACKWALL_GDK_CALLBACK DescHeapProxyQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<XboxD3D12DescriptorHeapProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK DescHeapProxyAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxD3D12DescriptorHeapProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

intptr_t BLACKWALL_GDK_CALLBACK DescHeapProxyRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12DescriptorHeapProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
#if defined(_WIN32)
        // The heap leaves the mirrored list before its mirror goes with it, so no
        // descriptor write can find a mirror that is about to stop existing.
        UnregisterMirroredHeap(obj);
        if (obj->pc_heap) obj->pc_heap->Release();
#endif
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}

// F27: `ID3D12DeviceChild::GetDevice`, which the console heap proxy did not
// answer at all. The console's heap hands back the device it was made on - the
// title's own proxy - so a title that asks the heap for its device and calls a
// device slot on the answer reaches a proxy, not a host device whose descriptors
// its handle arithmetic does not describe.
intptr_t BLACKWALL_GDK_CALLBACK DescHeapProxyGetDevice(void* self, uintptr_t /*riid*/, uintptr_t ppv,
                                                      uintptr_t) {
    auto* obj = static_cast<XboxD3D12DescriptorHeapProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    if (!obj->owner_device) return static_cast<intptr_t>(0x80004005u);  // E_FAIL
    // The reference the caller is handed is the proxy's own, so it is counted the
    // way every other slot of the proxy counts one.
    auto** device_vtable = *reinterpret_cast<void***>(obj->owner_device);
    using AddRefFn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, uintptr_t, uintptr_t, uintptr_t);
    reinterpret_cast<AddRefFn>(device_vtable[1])(obj->owner_device, 0, 0, 0);
    *out = obj->owner_device;
    return 0;
}

// F27: `ID3D12DescriptorHeap::GetDesc`, which was another slot that answered
// E_NOTIMPL. The description a heap answers is the console's own - the count the
// title asked for - and never the host heap's, which is smaller when the heap is
// mirrored. A title that reads its own heap back therefore sees the heap it
// made, which is what its slot arithmetic is written against.
intptr_t BLACKWALL_GDK_CALLBACK DescHeapProxyGetDesc(void* self, uintptr_t pDesc, uintptr_t,
                                                     uintptr_t) {
    auto* obj = static_cast<XboxD3D12DescriptorHeapProxy*>(self);
    if (!pDesc) return static_cast<intptr_t>(E_INVALIDARG);
    *reinterpret_cast<D3D12_DESCRIPTOR_HEAP_DESC*>(pDesc) = obj->orig_desc;
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK DescHeapProxySetName(void* self, uintptr_t name_ptr, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DescriptorHeapProxy*>(self);
    if (obj->pc_heap && name_ptr) {
        return static_cast<intptr_t>(obj->pc_heap->SetName(reinterpret_cast<LPCWSTR>(name_ptr)));
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK DescHeapProxyGetCPUStart(void* self, uintptr_t, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DescriptorHeapProxy*>(self);
    if (obj && obj->pc_heap) {
        // A mirrored heap is handed its own base: the title's slot arithmetic
        // names console slots, and the write path turns each one into the host
        // slot the mirror placed it at.
        if (obj->mirror) return static_cast<intptr_t>(obj->virtual_start.ptr);
        const D3D12_CPU_DESCRIPTOR_HANDLE h = obj->pc_heap->GetCPUDescriptorHandleForHeapStart();
        return static_cast<intptr_t>(h.ptr);
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK DescHeapProxyGetGPUStart(void* self, uintptr_t a1, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DescriptorHeapProxy*>(self);
    if (obj && obj->pc_heap) {
        const D3D12_GPU_DESCRIPTOR_HANDLE h = obj->pc_heap->GetGPUDescriptorHandleForHeapStart();
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] DescHeap::GetGPUStart(self=" << self
                      << ", a1=0x" << std::hex << a1 << ", h=0x" << h.ptr << std::dec << ")\n";
        }
        return static_cast<intptr_t>(h.ptr);
    }
#endif
    return 0;
}

template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK DescHeapProxyTracedSlot(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12DescriptorHeap::vtable[" << Slot
                  << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
                  << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}

template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeDescHeapProxyVtable(std::index_sequence<Is...>) {
    return {
        &DescHeapProxyQueryInterface,
        &DescHeapProxyAddRef,
        &DescHeapProxyRelease,
        &DescHeapProxyTracedSlot<static_cast<int>(Is + 3)>...,
    };
}

std::array<ComVtableFn, 16> BuildDescHeapProxyVtable() {
    auto vtbl = MakeDescHeapProxyVtable(std::make_index_sequence<13>{});
    vtbl[6] = &DescHeapProxySetName;      // +0x30
    vtbl[7] = &DescHeapProxyGetDevice;    // +0x38 (ID3D12DeviceChild)
    vtbl[8] = &DescHeapProxyGetDesc;      // +0x40 (ID3D12DescriptorHeap)
    vtbl[9] = &DescHeapProxyGetCPUStart;  // +0x48 (verified in ConceptDestruction.exe: returns SIZE_T in RAX)
    vtbl[10] = &DescHeapProxyGetGPUStart; // +0x50
    return vtbl;
}

const auto kXboxD3D12DescriptorHeapProxyVtbl = BuildDescHeapProxyVtable();

struct XboxD3D12FenceProxy {
    const ComVtableFn* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
#if defined(_WIN32)
    ID3D12Fence* pc_fence = nullptr;
#endif
};

intptr_t BLACKWALL_GDK_CALLBACK FenceProxyQueryInterface(void* self, uintptr_t /*riid*/, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<XboxD3D12FenceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK FenceProxyAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxD3D12FenceProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}
intptr_t BLACKWALL_GDK_CALLBACK FenceProxyRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12FenceProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
#if defined(_WIN32)
        if (obj->pc_fence) obj->pc_fence->Release();
#endif
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}
intptr_t BLACKWALL_GDK_CALLBACK FenceProxySetName(void* self, uintptr_t name_ptr, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12FenceProxy*>(self);
    if (obj->pc_fence && name_ptr) return static_cast<intptr_t>(obj->pc_fence->SetName(reinterpret_cast<LPCWSTR>(name_ptr)));
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK FenceProxyGetCompletedValue(void* self, uintptr_t, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12FenceProxy*>(self);
    if (obj->pc_fence) return static_cast<intptr_t>(obj->pc_fence->GetCompletedValue());
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK FenceProxySetEventOnCompletion(void* self, uintptr_t val, uintptr_t hEvent, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12FenceProxy*>(self);
    if (obj->pc_fence) return static_cast<intptr_t>(obj->pc_fence->SetEventOnCompletion(val, reinterpret_cast<HANDLE>(hEvent)));
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK FenceProxySignal(void* self, uintptr_t val, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12FenceProxy*>(self);
    if (obj->pc_fence) return static_cast<intptr_t>(obj->pc_fence->Signal(val));
#endif
    return 0;
}
template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK FenceProxyTracedSlot(void*, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Fence::vtable[" << Slot
                  << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
                  << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}
template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeFenceProxyVtable(std::index_sequence<Is...>) {
    return {&FenceProxyQueryInterface, &FenceProxyAddRef, &FenceProxyRelease, &FenceProxyTracedSlot<static_cast<int>(Is + 3)>...};
}
std::array<ComVtableFn, 16> BuildFenceProxyVtable() {
    auto vtbl = MakeFenceProxyVtable(std::make_index_sequence<13>{});
    vtbl[6] = &FenceProxySetName;
    vtbl[8] = &FenceProxyGetCompletedValue;
    vtbl[9] = &FenceProxySetEventOnCompletion;
    vtbl[10] = &FenceProxySignal;
    return vtbl;
}
const auto kXboxFenceProxyVtbl = BuildFenceProxyVtable();

struct XboxD3D12CommandAllocatorProxy {
    const ComVtableFn* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
#if defined(_WIN32)
    ID3D12CommandAllocator* pc_alloc = nullptr;
#endif
};
intptr_t BLACKWALL_GDK_CALLBACK AllocProxyQueryInterface(void* self, uintptr_t, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<XboxD3D12CommandAllocatorProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK AllocProxyAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxD3D12CommandAllocatorProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}
intptr_t BLACKWALL_GDK_CALLBACK AllocProxyRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12CommandAllocatorProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
#if defined(_WIN32)
        if (obj->pc_alloc) obj->pc_alloc->Release();
#endif
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}
intptr_t BLACKWALL_GDK_CALLBACK AllocProxySetName(void* self, uintptr_t name_ptr, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandAllocatorProxy*>(self);
    if (obj->pc_alloc && name_ptr) return static_cast<intptr_t>(obj->pc_alloc->SetName(reinterpret_cast<LPCWSTR>(name_ptr)));
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK AllocProxyReset(void* self, uintptr_t, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandAllocatorProxy*>(self);
    if (obj->pc_alloc) return static_cast<intptr_t>(obj->pc_alloc->Reset());
#endif
    return 0;
}
template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK AllocProxyTracedSlot(void*, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12CommandAllocator::vtable[" << Slot
                  << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
                  << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}
template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeAllocProxyVtable(std::index_sequence<Is...>) {
    return {&AllocProxyQueryInterface, &AllocProxyAddRef, &AllocProxyRelease, &AllocProxyTracedSlot<static_cast<int>(Is + 3)>...};
}
std::array<ComVtableFn, 16> BuildAllocProxyVtable() {
    auto vtbl = MakeAllocProxyVtable(std::make_index_sequence<13>{});
    vtbl[6] = &AllocProxySetName;
    vtbl[8] = &AllocProxyReset;
    return vtbl;
}
const auto kXboxCommandAllocatorProxyVtbl = BuildAllocProxyVtable();

// Generic simple proxy for RootSignature / PipelineState / QueryHeap / CommandSignature
#if defined(_WIN32)
// F8: a graphics state kept so that a later call can rebuild it. The host copies
// a program when a state is created, but a rebuild hands it the bytes again, so
// the state cannot keep pointers into memory the title owns: each stage's
// bytecode is copied and the description points at the copies.
struct KeptGraphicsState {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    std::array<std::vector<uint8_t>, 5> stages;

    void Keep(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& source) {
        desc = source;
        // The five program stages a graphics description names.
        D3D12_SHADER_BYTECODE* targets[5] = {&desc.VS, &desc.PS, &desc.DS, &desc.HS, &desc.GS};
        for (size_t i = 0; i < 5; ++i) {
            const D3D12_SHADER_BYTECODE stage = *targets[i];
            stages[i].clear();
            if (stage.pShaderBytecode && stage.BytecodeLength != 0) {
                const auto* bytes = static_cast<const uint8_t*>(stage.pShaderBytecode);
                stages[i].assign(bytes, bytes + stage.BytecodeLength);
                targets[i]->pShaderBytecode = stages[i].data();
                targets[i]->BytecodeLength = stages[i].size();
            } else {
                targets[i]->pShaderBytecode = nullptr;
                targets[i]->BytecodeLength = 0;
            }
        }
    }

    bool has_geometry_shader() const { return desc.GS.BytecodeLength != 0; }
    bool has_pixel_shader() const { return desc.PS.BytecodeLength != 0; }
};
#endif

struct XboxD3D12SimpleObjectProxy {
    const ComVtableFn* lpVtbl;
    // Xbox d3d12_xs inline fast-paths (e.g. SetPipelineState) read header bytes at
    // +0x10..+0x2F on PSO objects before checking the command-list fast-path buffer.
    uint8_t xbox_inline_header[0x80] = {};
    std::atomic<uint32_t> ref_count{1};
#if defined(_WIN32)
    ID3D12Object* pc_obj = nullptr;
#endif
    const char* kind = "Object";
    // F46, issue #176: the digest of the root-signature blob this proxy wraps,
    // taken when the signature was created.  It is the contract a lift on the
    // COM path is keyed by, so a module lifted under one root layout is never
    // answered for another.  Zero on every object that is not a root
    // signature.
    uint64_t root_sig_blob_digest = 0;
    // F29: the stable digest of the state, and the handle of the handle-based device
    // that built it. Both are zero on an object that is not a pipeline state and on
    // a state built by a COM device this shim does not track, which is then never a
    // candidate for a sweep. A bind of the state marks it, which is what keeps a
    // state the title draws with resident.
    uint64_t pso_cache_digest = 0;
    uint64_t owner_device_handle = 0;
    // A command signature's indirect arguments (Tier 3, Track 3): the bytes
    // of one record and what the record runs, so that the command list can
    // bound the arguments before the host reads them.
    bool has_indirect = false;
    uint32_t indirect_stride = 0;
    uint32_t indirect_kind = 0;  // 0 = a draw, 1 = a dispatch, 2 = a mesh dispatch
    // The arguments that make up one record, in the order the signature names
    // them. The GPU clamping pass walks these to learn which words of a record
    // are counts, so that a record carrying more than one argument keeps the
    // words that are not counts exactly as the title wrote them. A signature
    // naming more than this is forwarded unclamped rather than bounded in part.
    static constexpr uint32_t kMaxIndirectArgs = 8;
    uint32_t indirect_arg_count = 0;
    uint32_t indirect_arg_type[kMaxIndirectArgs] = {};
    uint32_t indirect_arg_dwords[kMaxIndirectArgs] = {};
    // Set on the root signature object D3D12XboxGetBindlessRootSignatureObject
    // hands out: the handle-based device and the console signature it stands
    // for. A guest command list that is given this object publishes the
    // bindings recorded on that signature at its next draw or dispatch, which
    // is what makes the console binding model reach a guest list at all. Both
    // are zero on every other object, so an ordinary root signature clears the
    // list's binding instead of publishing one.
    uint64_t bindless_device_handle = 0;
    uint64_t bindless_root_sig_handle = 0;
    // N7: the shader bytes this object holds against the ceiling, 0 when the
    // switch was off at the compile that made it. Handing them back when the
    // last reference goes is what lets a title that rebuilds pipelines keep
    // building them.
    std::uint64_t shader_heap_bytes = 0;
    // F71: the id the device's retained-description store answered this
    // state's creation with, 0 when the state was built while the extended-
    // slot switch was off or is not a graphics state. The derived-state entry
    // point reads the retained description through it.
    std::uint32_t retained_pso_id = 0;
#if defined(_WIN32)
    // F8: the graphics state this one was built from, kept only while the
    // extended-slot switch is on. A derived state and a masked variant of this
    // state are rebuilt from it, because the host has neither call. The pointer
    // is shared because a rebuild reads it while the title may already be
    // releasing the state it came from.
    std::shared_ptr<KeptGraphicsState> graphics_state;
    // F8: the masked variants of this state, one per mask the title has set
    // while it was bound. A variant carries the mask in the pipeline state and
    // is the same state in every other respect.
    std::vector<std::pair<uint32_t, ID3D12PipelineState*>> mask_variants;
#endif
};
intptr_t BLACKWALL_GDK_CALLBACK SimpleObjQueryInterface(void* self, uintptr_t, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<XboxD3D12SimpleObjectProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK SimpleObjAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxD3D12SimpleObjectProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}
intptr_t BLACKWALL_GDK_CALLBACK SimpleObjRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12SimpleObjectProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
#if defined(_WIN32)
        // F8: the masked variants of this state go with it. They are empty for
        // every object that is not a pipeline state and for every state built
        // while the extended-slot switch was off.
        for (auto& variant : obj->mask_variants) {
            if (variant.second) variant.second->Release();
        }
        obj->mask_variants.clear();
        if (obj->pc_obj) obj->pc_obj->Release();
#endif
        // N7: the pipeline's shader bytes go back to the ceiling with it. This is
        // 0 for every object built while the switch was off.
        if (obj->shader_heap_bytes != 0) {
            ShimShaderHeap().Release(obj->shader_heap_bytes);
        }
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}
intptr_t BLACKWALL_GDK_CALLBACK SimpleObjSetName(void* self, uintptr_t name_ptr, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12SimpleObjectProxy*>(self);
    if (obj->pc_obj && name_ptr) return static_cast<intptr_t>(obj->pc_obj->SetName(reinterpret_cast<LPCWSTR>(name_ptr)));
#endif
    return 0;
}
template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK SimpleObjTracedSlot(void* self, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (TraceEnabled()) {
        auto* obj = static_cast<XboxD3D12SimpleObjectProxy*>(self);
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12" << obj->kind << "::vtable[" << Slot
                  << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
                  << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}
template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeSimpleObjVtable(std::index_sequence<Is...>) {
    return {&SimpleObjQueryInterface, &SimpleObjAddRef, &SimpleObjRelease, &SimpleObjTracedSlot<static_cast<int>(Is + 3)>...};
}
std::array<ComVtableFn, 16> BuildSimpleObjVtable() {
    auto vtbl = MakeSimpleObjVtable(std::make_index_sequence<13>{});
    vtbl[6] = &SimpleObjSetName;
    return vtbl;
}
const auto kXboxSimpleObjProxyVtbl = BuildSimpleObjVtable();

// ---------------------------------------------------------------------------
// C3: the pipeline library and the PSO disk cache
// ---------------------------------------------------------------------------
//
// A pipeline library is the driver's serialized record of the pipeline states a
// title built. Handed back to the driver on a later run, a state the library
// holds is returned instead of compiled, and the compile hitch that a second
// boot would otherwise pay for a title's whole pipeline set is not paid.
//
// The library here is a COM object carrying ID3D12PipelineLibrary's own slot
// order, so a title calls it the way it always calls one. Every method forwards
// to the host's library; what this file adds is the cache behind it: the entry a
// pipeline is looked up by, the file the library is written to, and the
// validation that file has to pass before the host is given any of it.

// The eight software bytes of the cache file, so a file of another format is
// refused by its first eight bytes alone.
constexpr uint8_t kPsoCacheMagic[8] = {'B', 'W', 'L', 'P', 'S', 'O', 'L', '1'};
// The cache file's own format version. A file carrying another one is refused
// rather than parsed.
constexpr uint32_t kPsoCacheFormatVersion = 1;
// The largest serialized library one file may carry. A length word past this is
// refused before anything is sized from it.
constexpr uint64_t kPsoCacheMaxBlobBytes = 256ull * 1024ull * 1024ull;

// The cache file, in the order it sits on disk: this header, then exactly
// `blob_bytes` of serialized library. Every field is validated before the blob is
// passed to D3D12.
struct PsoCacheFileHeader {
    uint8_t magic[8];
    uint32_t format_version;
    uint32_t header_bytes;
    // The LUID of the adapter that wrote the blob. The driver refuses a blob
    // from another adapter itself, but the file is refused here first so the
    // failure is a clean rebuild instead of an error from the driver.
    uint64_t adapter_luid;
    uint64_t blob_bytes;
    uint64_t blob_checksum;
    uint64_t header_checksum;
};
static_assert(sizeof(PsoCacheFileHeader) == 48, "the PSO cache header is a fixed 48 bytes");

// The COM object. Its vtable is ID3D12PipelineLibrary's slot order, as d3d12.h
// declares it: three from IUnknown, four more from ID3D12Object, GetDevice from
// ID3D12DeviceChild, and then StorePipeline, LoadGraphicsPipeline,
// LoadComputePipeline, GetSerializedSize and Serialize.
struct XboxD3D12PipelineLibraryProxy {
    const void* lpVtbl = nullptr;
    std::atomic<uint32_t> ref_count{1};
    // How many states the library was given, so a caller can see that a cache it
    // stored is not empty.
    std::atomic<uint64_t> stored_pipelines{0};
    // The serialized blob the library was made from, when it was made from one.
    // The host keeps the memory it was handed rather than copying it - a
    // marshalled call into the library reads it again when the library is
    // serialized - so the bytes have to live exactly as long as the library does.
    // Handing it a buffer that has gone out of scope is a use-after-free the
    // first time the cache is written back.
    std::vector<uint8_t> blob;
#if defined(_WIN32)
    ID3D12PipelineLibrary* native = nullptr;
    // The host device the library was made on, which is what GetDevice answers.
    ID3D12Device* device = nullptr;
    ~XboxD3D12PipelineLibraryProxy() {
        if (native) native->Release();
        if (device) device->Release();
    }
#endif
};

// F9: the pipeline journal is written back when the device goes away. The
// definition is below, beside the pool it belongs to.
void SavePipelineJournalFor(const std::string& directory);

// The device's own teardown, written here because it drops the library object
// above and holds the host device reference that object carries.
#if defined(_WIN32)
D3D12XsDeviceState::~D3D12XsDeviceState() {
    // F9: the bad and slow pipeline records outlive the device, so the next run
    // starts knowing which states are not worth waiting for.
    if (!pipeline_cache_directory.empty()) {
        SavePipelineJournalFor(pipeline_cache_directory);
    }
    if (active_library) {
        if (active_library->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1u) {
            delete active_library;
        }
        active_library = nullptr;
    }
    if (spill_arena) {
        spill_arena->Release();
        spill_arena = nullptr;
    }
    for (auto& kv : pso_cache) {
        if (kv.second) kv.second->Release();
    }
    pso_cache.clear();
    psos.clear();
    descriptor_heaps.clear();
    root_signatures.clear();
}
#endif

// A 64-bit digest of a byte range, the checksum the cache files are validated
// with. The arithmetic is FNV-1a, which is what the lifted-shader cache uses, so
// one rule covers both caches.
uint64_t CacheDigest(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = 1469598103934665603ull;
    if (bytes == nullptr) return h;
    for (size_t i = 0; i < size; ++i) {
        h ^= bytes[i];
        h *= 1099511628211ull;
    }
    return h;
}

// Folds one value into a digest.
uint64_t CacheFold(uint64_t h, uint64_t value) {
    h ^= value;
    h *= 1099511628211ull;
    return h;
}

// The name a pipeline is stored in the library under, as the wide string the
// D3D12 API takes. It is derived only from what the state is, so a state built
// by a later run reaches the entry an earlier run stored.
std::wstring PipelineLibraryName(uint64_t digest) {
    wchar_t text[32] = {};
    std::swprintf(text, sizeof(text) / sizeof(text[0]), L"bw-%016llx",
                  static_cast<unsigned long long>(digest));
    return std::wstring(text);
}

// The checksum of a serialized library, with the file header's own checksum field
// taken as zero so a flipped bit anywhere in the header is caught.
uint64_t PsoCacheHeaderChecksum(const PsoCacheFileHeader& header) {
    PsoCacheFileHeader copy = header;
    copy.header_checksum = 0;
    return CacheDigest(&copy, sizeof(copy));
}

// A replace a crash cannot leave half done: the bytes go to a temporary file in
// the same directory and the entry is replaced under one call, so a reader sees
// the previous file or the new one and never a torn one.
bool ReplaceCacheFile(const std::string& temp_path, const std::string& final_path) {
#if defined(_WIN32)
    const std::filesystem::path temp_fs(temp_path);
    const std::filesystem::path final_fs(final_path);
    return MoveFileExW(temp_fs.wstring().c_str(), final_fs.wstring().c_str(),
                       MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return std::rename(temp_path.c_str(), final_path.c_str()) == 0;
#endif
}

// A per-process counter, so two saves of the same file from two threads cannot
// pick the same temporary name.
std::atomic<uint64_t> g_pso_cache_temp_counter{0};

// The path a named cache file lives at. A name is never taken as a path: a
// separator or a parent directory in it is removed, so a title cannot write the
// cache outside the directory it was given.
std::string PsoCachePath(const std::string& directory, const std::string& name) {
    std::string safe;
    safe.reserve(name.size());
    for (char c : name) {
        if (c == '/' || c == '\\' || c == ':' || c == 0) continue;
        safe.push_back(c);
    }
    if (safe.empty()) safe = "pipeline";
    return (std::filesystem::path(directory) / (safe + ".psocache")).string();
}

// ---------------------------------------------------------------------------
// F9: the pipeline worker pool, its journal and its pipeline book
// ---------------------------------------------------------------------------
//
// The heavy driver call that builds a pipeline state is submitted to a pool and
// waited for once, for at most `BLACKWALL_PIPELINE_WAIT_MS`. A compile the wait
// does not cover is built on the calling thread instead of being waited for a
// second time, so the bound is the run's decision and not a title's stall. A
// state that fails is remembered as bad in a journal beside the pipeline cache,
// and a state that took longer than the threshold is remembered as slow, so a
// later run neither waits for a bad state nor is surprised by a slow one.

uint32_t ShimPipelineWaitMs() {
    static const uint32_t wait_ms = []() {
        const std::string name(blackwall::gpu::kPipelineWaitEnvVar);
        return blackwall::gpu::PipelineWaitMsFromValue(std::getenv(name.c_str()));
    }();
    return wait_ms;
}

uint32_t ShimPipelineWorkers() {
    static const uint32_t workers = []() {
        const std::string name(blackwall::gpu::kPipelineWorkersEnvVar);
        return blackwall::gpu::PipelineWorkersFromValue(std::getenv(name.c_str()));
    }();
    return workers;
}

// The pool is armed by a non-zero wait: with none, every compile is the caller's
// own and the pool is never consulted.
bool PipelinePoolArmed() { return ShimPipelineWaitMs() > 0; }

blackwall::gpu::PipelineWorkerPool& ShimPipelinePool() {
    static blackwall::gpu::PipelineWorkerPool pool(
        ShimPipelineWorkers(), ShimPipelineWaitMs(),
        blackwall::gpu::kDefaultSlowPipelineMicros, blackwall::gpu::kDefaultBadPipelineStrikes);
    return pool;
}

// The directory a run asked its pipeline book to be written to, or empty.
std::string ShimPipelineBookDirectory() {
    static const std::string directory = []() {
        const std::string name(blackwall::gpu::kPipelineBookEnvVar);
        return blackwall::gpu::PipelineBookFromValue(std::getenv(name.c_str()));
    }();
    return directory;
}

// Loads the journal a directory holds, once per directory. A run that names no
// pipeline cache directory has no journal to load and is not an error.
void LoadPipelineJournalFor(const std::string& directory) {
    if (directory.empty()) return;
    static std::mutex mutex;
    static std::unordered_map<std::string, bool> loaded;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (loaded[directory]) return;
        loaded[directory] = true;
    }
    const auto path = std::filesystem::path(directory) /
                      std::string(blackwall::gpu::kPipelineJournalFileName);
    ShimPipelinePool().LoadJournal(path.string());
}

void SavePipelineJournalFor(const std::string& directory) {
    if (directory.empty() || !PipelinePoolArmed()) return;
    const auto path = std::filesystem::path(directory) /
                      std::string(blackwall::gpu::kPipelineJournalFileName);
    ShimPipelinePool().SaveJournal(path.string());
}

#if defined(_WIN32)
// ---------------------------------------------------------------------------
// F29: the compiler fault guard
// ---------------------------------------------------------------------------
//
// A driver compiler that faults on one state would take the whole run down with
// it, and a title that streams 60k-85k states has many chances to meet one. The
// guard in blackwall/gpu/pso_seh_guard.h catches the fault, records the module and
// RVA it happened at beside the state and shader digests, and answers E_FAIL - the
// same answer a driver that refuses a state gives - so the caller carries on.
//
// The two bodies below are plain C on purpose: they own nothing, which is what
// makes the guard's `__try` legal in a translation unit built with /EHsc. The
// description and the out pointer stay in the caller's structure, so no C++ object
// ever lives across the guarded call.

struct GraphicsCompileCall {
    ID3D12Device* device = nullptr;
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc = nullptr;
    ID3D12PipelineState** out = nullptr;
    HRESULT hr = E_FAIL;
};

struct ComputeCompileCall {
    ID3D12Device* device = nullptr;
    const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc = nullptr;
    ID3D12PipelineState** out = nullptr;
    HRESULT hr = E_FAIL;
};

extern "C" long BW_PSO_SEH_CALL GraphicsCompileBody(void* context) {
    auto* call = static_cast<GraphicsCompileCall*>(context);
    call->hr = call->device->CreateGraphicsPipelineState(
        call->desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(call->out));
    return static_cast<long>(call->hr);
}

extern "C" long BW_PSO_SEH_CALL ComputeCompileBody(void* context) {
    auto* call = static_cast<ComputeCompileCall*>(context);
    call->hr = call->device->CreateComputePipelineState(
        call->desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(call->out));
    return static_cast<long>(call->hr);
}

// How many driver compiles this process caught as a fault instead of being ended by
// one. The per-device counter beside it is what the cache statistics report.
std::atomic<uint64_t> g_pso_compiler_faults{0};

// One graphics compile, under the guard. A fault is counted and answered with
// E_FAIL, and nothing is handed back: the driver built no state.
HRESULT GuardedCreateGraphicsPipeline(ID3D12Device* device,
                                      const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
                                      ID3D12PipelineState** out, uint64_t state_digest,
                                      uint64_t shader_hash) {
    if (out == nullptr) return E_INVALIDARG;
    GraphicsCompileCall call;
    call.device = device;
    call.desc = &desc;
    call.out = out;
    BwPsoCompileFault fault{};
    const long guarded = BwPsoGuardedCompile(&GraphicsCompileBody, &call,
                                             "CreateGraphicsPipelineState", state_digest,
                                             shader_hash, &fault);
    if (fault.handled != 0) {
        g_pso_compiler_faults.fetch_add(1, std::memory_order_relaxed);
        *out = nullptr;
        return E_FAIL;
    }
    return static_cast<HRESULT>(guarded);
}

// One compute compile, under the same guard.
HRESULT GuardedCreateComputePipeline(ID3D12Device* device,
                                     const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
                                     ID3D12PipelineState** out, uint64_t state_digest,
                                     uint64_t shader_hash) {
    if (out == nullptr) return E_INVALIDARG;
    ComputeCompileCall call;
    call.device = device;
    call.desc = &desc;
    call.out = out;
    BwPsoCompileFault fault{};
    const long guarded = BwPsoGuardedCompile(&ComputeCompileBody, &call,
                                             "CreateComputePipelineState", state_digest,
                                             shader_hash, &fault);
    if (fault.handled != 0) {
        g_pso_compiler_faults.fetch_add(1, std::memory_order_relaxed);
        *out = nullptr;
        return E_FAIL;
    }
    return static_cast<HRESULT>(guarded);
}

// The description of one graphics state, as a key the pool can track. The same
// state gives the same key within a session, and two states that share a root
// signature and both modules are the same state.
uint64_t GraphicsPipelineKey(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
    uint64_t h = 1469598103934665603ull;
    const auto fold_stage = [&h](const D3D12_SHADER_BYTECODE& stage) {
        h = CacheFold(h, stage.BytecodeLength);
        if (stage.pShaderBytecode && stage.BytecodeLength != 0) {
            h = CacheFold(h, CacheDigest(stage.pShaderBytecode, stage.BytecodeLength));
        }
    };
    fold_stage(desc.VS);
    fold_stage(desc.PS);
    fold_stage(desc.DS);
    fold_stage(desc.HS);
    fold_stage(desc.GS);
    h = CacheFold(h, desc.NumRenderTargets);
    for (UINT i = 0; i < desc.NumRenderTargets && i < 8; ++i) {
        h = CacheFold(h, static_cast<uint64_t>(desc.RTVFormats[i]));
    }
    h = CacheFold(h, static_cast<uint64_t>(desc.DSVFormat));
    h = CacheFold(h, desc.SampleDesc.Count);
    h = CacheFold(h, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(desc.pRootSignature)));
    return h;
}

// What a background compile reads: its own copy of the description, of both
// modules and of the root signature, so the caller may return before the worker
// is done with them. The result is handed over under the state's own lock, and a
// result nobody took is released with it.
struct DeferredGraphicsPipeline {
    std::mutex mutex;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
    ID3D12PipelineState* result = nullptr;
    HRESULT hr = E_FAIL;
    ~DeferredGraphicsPipeline() {
        if (result) {
            result->Release();
            result = nullptr;
        }
    }
};

// The pool's answer to one graphics compile: the state it built when the wait
// covered it, and the calling thread's own compile when it did not. A failed
// compile leaves `*out` null and returns the driver's error.
HRESULT CompileGraphicsPipelineWithPool(ID3D12Device* native_dev,
                                        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
                                        uint64_t key, ID3D12PipelineState** out) {
    if (!native_dev || !out) return E_INVALIDARG;
    *out = nullptr;
    const auto stage = [](const D3D12_SHADER_BYTECODE& bytecode) {
        if (bytecode.pShaderBytecode == nullptr || bytecode.BytecodeLength == 0) {
            return std::vector<uint8_t>();
        }
        const auto* first = static_cast<const uint8_t*>(bytecode.pShaderBytecode);
        return std::vector<uint8_t>(first, first + bytecode.BytecodeLength);
    };
    auto deferred = std::make_shared<DeferredGraphicsPipeline>();
    deferred->desc = desc;
    deferred->vs = stage(desc.VS);
    deferred->ps = stage(desc.PS);
    deferred->desc.VS = {deferred->vs.data(), deferred->vs.size()};
    deferred->desc.PS = {deferred->ps.data(), deferred->ps.size()};
    std::shared_ptr<ID3D12RootSignature> root_ref;
    if (desc.pRootSignature) {
        desc.pRootSignature->AddRef();
        root_ref = std::shared_ptr<ID3D12RootSignature>(
            desc.pRootSignature,
            [](ID3D12RootSignature* root) {
                if (root) root->Release();
            });
    }
    ShimPipelinePool().Submit(key, [native_dev, deferred, root_ref, key]() -> blackwall::Status {
        ID3D12PipelineState* built = nullptr;
        // F29: the worker's compile is guarded like the caller's, because a driver
        // compiler fault on a worker thread ends the process just as surely.
        const HRESULT hr = GuardedCreateGraphicsPipeline(native_dev, deferred->desc, &built, key, 0);
        {
            std::lock_guard<std::mutex> lock(deferred->mutex);
            deferred->hr = hr;
            deferred->result = built;
        }
        if (FAILED(hr) || built == nullptr) {
            return blackwall::Status::Error(blackwall::StatusCode::DeviceError,
                                            "background CreateGraphicsPipelineState failed");
        }
        return blackwall::Status::Ok();
    });
    const blackwall::gpu::PipelineAwaitResult awaited = ShimPipelinePool().Await(key);
    {
        std::lock_guard<std::mutex> lock(deferred->mutex);
        // A ready answer only belongs to this call when this call's compile is
        // the one that produced it. A key the pool already held answers ready
        // with nothing here, and that build is not this call's to take.
        if (awaited.outcome == blackwall::gpu::PipelineWait::kReady &&
            deferred->result != nullptr) {
            *out = deferred->result;
            deferred->result = nullptr;
            return deferred->hr;
        }
    }
    if (awaited.outcome == blackwall::gpu::PipelineWait::kBad) {
        return E_FAIL;
    }
    // The wait did not cover the compile: build it here rather than wait again, and
    // under the same guard the worker's own compile took.
    return GuardedCreateGraphicsPipeline(native_dev, desc, out, key, 0);
}
#endif

// Records one built state in the pipeline book, with the console shader blobs it
// was built from beside it, so the offline warm-up can translate them without
// the title. A run that named no book writes nothing.
void RecordGraphicsPipelineInBook(
    const std::string& book_directory, uint64_t digest, const std::vector<uint8_t>& vs_raw,
    const std::vector<uint8_t>& ps_raw, const blackwall::ShaderTranslationResult& vs_tr,
    const blackwall::ShaderTranslationResult& ps_tr, uint32_t rtv_format,
    uint32_t sample_count, uint64_t root_signature_digest) {
    if (book_directory.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(book_directory, ec);
    if (!std::filesystem::is_directory(book_directory, ec)) return;
    const auto write_blob = [&book_directory](const std::vector<uint8_t>& bytes, uint64_t hash) {
        const std::string name = blackwall::gpu::PipelineBookShaderBlobName(hash);
        const auto path = std::filesystem::path(book_directory) / name;
        std::error_code exists_ec;
        if (!std::filesystem::exists(path, exists_ec)) {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (out) {
                out.write(reinterpret_cast<const char*>(bytes.data()),
                          static_cast<std::streamsize>(bytes.size()));
            }
        }
        return name;
    };
    blackwall::gpu::PipelineBookEntry entry;
    entry.key = digest;
    entry.kind = "graphics";
    entry.vs_digest = blackwall::HashShaderBytes(vs_raw.data(), vs_raw.size());
    entry.ps_digest = blackwall::HashShaderBytes(ps_raw.data(), ps_raw.size());
    entry.root_signature_digest = root_signature_digest;
    entry.shader_bytes =
        static_cast<uint64_t>(vs_tr.pc_bytecode.size() + ps_tr.pc_bytecode.size());
    entry.rtv_format = rtv_format;
    entry.sample_count = sample_count;
    entry.vs_blob = write_blob(vs_raw, entry.vs_digest);
    entry.ps_blob = write_blob(ps_raw, entry.ps_digest);
    blackwall::gpu::AppendPipelineBook(
        (std::filesystem::path(book_directory) /
         std::string(blackwall::gpu::kPipelineBookFileName)).string(),
        entry);
}

// The low 64 bits of the adapter's LUID, which is what a cache file records.
// It is answered from the host device rather than from the console's own LUID so
// the check compares the adapter the driver would use.
#if defined(_WIN32)
uint64_t AdapterLuidDigest(ID3D12Device* device) {
    if (!device) return 0;
    const LUID luid = device->GetAdapterLuid();
    return (static_cast<uint64_t>(static_cast<uint32_t>(luid.HighPart)) << 32) |
           static_cast<uint64_t>(luid.LowPart);
}

// ---------------------------------------------------------------------------
// F29: the per-PSO driver blob cache and the residency of the states it holds
// ---------------------------------------------------------------------------
//
// A title that streams builds tens of thousands of pipeline states, and the
// driver's own record of one state - the bytes `ID3D12PipelineState::GetCachedBlob`
// answers - is a few kilobytes to a few hundred kilobytes each. In one pipeline
// library that is a multi-gigabyte file that has to be rewritten whole on every
// save. Here each state is its own file: written once by the run that compiled it,
// replaced atomically, and handed back to a later run through the description's
// `CachedPSO` field, so the driver skips the compile.
//
// A blob belongs to the adapter and the driver build that made it, because that is
// what the driver will accept it for. The scope below is what a file is keyed and
// validated by; a file from another scope is deleted rather than handed to a driver
// that would refuse it.

// Whether the per-state blob cache is armed. It is on unless the run turns it off,
// because a title that named a cache directory has already asked for the disk work
// the library cache does.
bool PsoBlobCacheArmed() {
    static const bool armed = []() {
        const std::string name(blackwall::gpu::kPsoBlobCacheEnvVar);
        const char* value = std::getenv(name.c_str());
        if (value == nullptr || value[0] == '\0') return true;
        return !(value[0] == '0' && value[1] == '\0');
    }();
    return armed;
}

// Whether cold graphics states are released from host memory. It is off unless the
// run asks for it: releasing a state changes what a later creation costs, so it is
// a decision the run makes and not one a shim makes for it.
bool PsoEvictionArmed() {
    // Read on each call rather than remembered, so a run that turns the switch on or
    // off between devices is obeyed, and so a test can drive a sweep without having
    // to order itself against every other test in the process.
    const std::string name(blackwall::gpu::kPsoEvictEnvVar);
    const char* value = std::getenv(name.c_str());
    return value != nullptr && value[0] != '\0' && !(value[0] == '0' && value[1] == '\0');
}

uint32_t ShimPsoResidentCeiling() {
    // Read when a device is made rather than remembered for the process, so a run
    // that names a ceiling before creating a device is obeyed.
    const std::string name(blackwall::gpu::kPsoResidentEnvVar);
    return blackwall::gpu::PsoResidentCeilingFromValue(std::getenv(name.c_str()));
}

// ---------------------------------------------------------------------------
// F57 (issue #204): the hot drawn-PSO record, and the commit-headroom guard
// ---------------------------------------------------------------------------
//
// The draw path produces, for free, the one fact the residency of tens of
// thousands of states turns on: which states a run actually draws with. The
// record here takes it on the hottest path there is - two atomic stores, no
// lock - and a flush turns it into the hot set, the set the release reads.

// The lock-free record of the states the draw path marks. One process serves
// one console GPU, so one record serves every device of the run.
blackwall::gpu::DrawnPsoHotset& ShimDrawnHotset() {
    static blackwall::gpu::DrawnPsoHotset hotset;
    return hotset;
}

// The directory the hot-set file lives in, or an empty string: a run that
// names no directory records nothing and writes no file.
const std::string& ShimDrawnHotsetDirectory() {
    static const std::string directory = []() {
        const std::string name(blackwall::gpu::kDrawnHotsetDirEnvVar);
        return blackwall::gpu::DrawnHotsetDirFromValue(std::getenv(name.c_str()));
    }();
    return directory;
}

// The hot set a previous run wrote is read once, before the first flush, so
// the states that run drew with are in the set this run keeps and spares from
// its first release.
void EnsureDrawnHotsetLoaded() {
    static const bool loaded = []() {
        const std::string& directory = ShimDrawnHotsetDirectory();
        if (directory.empty()) return true;
        ShimDrawnHotset().Load(
            (std::filesystem::path(directory) /
             std::string(blackwall::gpu::kDrawnPipelinesFileName)).string());
        return true;
    }();
    (void)loaded;
}

// The commit-headroom guard, with the floor the run named and the default
// query behind it. Armed or not is read per call, in the way the eviction
// switch is, so a run can turn the guard on for one device and not another.
blackwall::gpu::CommitHeadroomGuard& ShimCommitHeadroomGuard() {
    static blackwall::gpu::CommitHeadroomGuard guard([]() {
        const std::string name(blackwall::gpu::kCommitHeadroomFloorEnvVar);
        return blackwall::gpu::CommitHeadroomFloorFromValue(std::getenv(name.c_str()));
    }());
    return guard;
}

bool CommitHeadroomGuardArmed() {
    const std::string name(blackwall::gpu::kCommitHeadroomGuardEnvVar);
    return blackwall::gpu::CommitHeadroomGuardSwitchIsOn(std::getenv(name.c_str()));
}

// The driver build a blob belongs to. No D3D12 call reports it, so the identity is
// the runtime module's own file identity: a driver update replaces the module and
// the size and timestamps of the file follow it. A module the process cannot read
// answers zero, which leaves the blob keyed by the adapter alone.
uint64_t ShimDriverBuildIdentity() {
    static const uint64_t identity = []() -> uint64_t {
        const wchar_t* candidates[2] = {L"d3d12core.dll", L"d3d12.dll"};
        for (const wchar_t* name : candidates) {
            HMODULE module = GetModuleHandleW(name);
            if (module == nullptr) continue;
            wchar_t path[MAX_PATH] = {};
            if (GetModuleFileNameW(module, path, static_cast<DWORD>(MAX_PATH)) == 0) continue;
            char narrow[MAX_PATH * 2] = {};
            if (WideCharToMultiByte(CP_UTF8, 0, path, -1, narrow, sizeof(narrow), nullptr, nullptr) <=
                0) {
                continue;
            }
            const uint64_t digest = blackwall::gpu::PsoDriverFileIdentity(std::string(narrow));
            if (digest != 0) return digest;
        }
        return 0;
    }();
    return identity;
}

// The adapter and driver build one device's blobs belong to.
blackwall::gpu::PsoBlobScope PsoScopeOf(ID3D12Device* device) {
    blackwall::gpu::PsoBlobScope scope;
    if (device == nullptr) return scope;
    scope.adapter_luid = AdapterLuidDigest(device);
    scope.driver_version = ShimDriverBuildIdentity();
    return scope;
}

// Points the device's per-state cache at the directory the title named, once. The
// scope is refreshed every call, because the adapter is answered by the device and
// the driver identity by the module on disk. Called with the device lock held.
void EnsurePsoBlobCache(D3D12XsDeviceState& dev, ID3D12Device* device) {
    if (!PsoBlobCacheArmed() || dev.pipeline_cache_directory.empty()) return;
    const blackwall::gpu::PsoBlobScope scope = PsoScopeOf(device);
    if (dev.pso_blob_scope_set) {
        dev.pso_blobs.SetScope(scope);
        return;
    }
    dev.pso_blobs.SetDirectory(dev.pipeline_cache_directory);
    dev.pso_blobs.SetScope(scope);
    dev.pso_blob_scope_set = true;
}

// A driver that hands out no cached blob directly still serializes one state
// through a one-state library, which is the other documented way to get the bytes.
bool StoreBlobThroughLibrary(D3D12XsDeviceState& dev, ID3D12Device* device, uint64_t state_digest,
                             ID3D12PipelineState* pso) {
    if (device == nullptr || pso == nullptr) return false;
    ID3D12Device1* device1 = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device1))) || device1 == nullptr) return false;
    ID3D12PipelineLibrary* library = nullptr;
    const HRESULT created =
        device1->CreatePipelineLibrary(nullptr, 0, __uuidof(ID3D12PipelineLibrary),
                                       reinterpret_cast<void**>(&library));
    device1->Release();
    if (FAILED(created) || library == nullptr) return false;
    bool stored = false;
    const std::wstring name = PipelineLibraryName(state_digest);
    if (SUCCEEDED(library->StorePipeline(name.c_str(), pso))) {
        const SIZE_T bytes = library->GetSerializedSize();
        if (bytes != 0 && bytes <= blackwall::gpu::kPsoBlobMaxBytes) {
            std::vector<uint8_t> blob(static_cast<size_t>(bytes));
            if (SUCCEEDED(library->Serialize(blob.data(), blob.size()))) {
                stored = dev.pso_blobs.Store(state_digest, blob.data(), blob.size());
            }
        }
    }
    library->Release();
    return stored;
}

// Writes the blob of one state, keyed by the state's stable digest. Called with the
// device lock held.
bool PersistPsoBlob(D3D12XsDeviceState& dev, ID3D12Device* device, uint64_t state_digest,
                    ID3D12PipelineState* pso) {
    if (pso == nullptr || !PsoBlobCacheArmed()) return false;
    // The file this device already wrote for this state is the one a later run
    // reads; writing it again would only cost a write per sweep.
    if (dev.pso_blob_written.find(state_digest) != dev.pso_blob_written.end()) return true;
    EnsurePsoBlobCache(dev, device);
    if (dev.pso_blobs.directory().empty()) return false;
    bool stored = false;
    ID3DBlob* cached = nullptr;
    if (SUCCEEDED(pso->GetCachedBlob(&cached)) && cached != nullptr) {
        stored = dev.pso_blobs.Store(state_digest, cached->GetBufferPointer(),
                                     static_cast<size_t>(cached->GetBufferSize()));
        cached->Release();
    }
    if (!stored) stored = StoreBlobThroughLibrary(dev, device, state_digest, pso);
    if (stored) {
        dev.pso_blob_written.insert(state_digest);
        ++dev.pso_blob_stores;
    } else {
        ++dev.pso_blob_persist_failures;
    }
    return stored;
}

// The blob an earlier run stored for this state, if this scope has one. The bytes
// become the description's `CachedPSO`, which is the driver's own stated way to hand
// a compiled state back to it. Called with the device lock held.
bool LoadPsoBlob(D3D12XsDeviceState& dev, ID3D12Device* device, uint64_t state_digest,
                 std::vector<uint8_t>& out) {
    if (!PsoBlobCacheArmed()) return false;
    EnsurePsoBlobCache(dev, device);
    if (dev.pso_blobs.directory().empty()) return false;
    if (!dev.pso_blobs.Load(state_digest, out)) {
        ++dev.pso_blob_misses;
        return false;
    }
    ++dev.pso_blob_loads;
    return true;
}

// The host device behind a handle-based device, or null when the run is on the
// Vulkan backend.
ID3D12Device* NativeDeviceOf(D3D12XsDeviceState& dev) {
    return dev.backend ? static_cast<ID3D12Device*>(dev.backend->NativeDevice()) : nullptr;
}

// Releases the device's own reference on one cached state and forgets it, so the
// next creation of that state is answered by its blob rather than by the driver's
// copy still being resident. `digest` is the state's stable digest, which is what
// the residency tracker and the blob cache name it by. Called with the device lock
// held.
void ReleaseCachedPso(D3D12XsDeviceState& dev, uint64_t digest) {
    auto by_digest = dev.pso_cache_key_of_digest.find(digest);
    if (by_digest == dev.pso_cache_key_of_digest.end()) return;
    auto cached = dev.pso_cache.find(by_digest->second);
    if (cached != dev.pso_cache.end()) {
        if (cached->second) cached->second->Release();
        dev.pso_cache.erase(cached);
    }
    dev.pso_cache_key_of_digest.erase(by_digest);
}

// Registers a state the device now holds, so a later sweep can decide whether the
// frame still draws with it. Called with the device lock held.
void TrackPsoResidency(D3D12XsDeviceState& dev, uint64_t digest, bool compute) {
    dev.pso_residency.Track(digest, compute ? blackwall::gpu::PsoKind::kCompute
                                            : blackwall::gpu::PsoKind::kGraphics);
}

// Persist then release, the one path a sweep, a hot-set release and a headroom
// shed all take: each state's blob is written before the state is dropped, and
// a state whose blob could not be written stays resident, because dropping it
// would lose the compile it holds. Called with the device lock held.
blackwall::gpu::PsoEvictionOutcome PersistAndReleaseCached(
    D3D12XsDeviceState& dev, const std::vector<uint64_t>& keys) {
    ID3D12Device* native_device = NativeDeviceOf(dev);
    return blackwall::gpu::PersistThenEvict(
        dev.pso_residency, keys,
        [&dev, native_device](uint64_t digest) {
            auto by_digest = dev.pso_cache_key_of_digest.find(digest);
            if (by_digest == dev.pso_cache_key_of_digest.end()) return false;
            auto cached = dev.pso_cache.find(by_digest->second);
            if (cached == dev.pso_cache.end() || cached->second == nullptr) return false;
            return PersistPsoBlob(dev, native_device, digest, cached->second);
        },
        [&dev](uint64_t digest) { ReleaseCachedPso(dev, digest); });
}

// One sweep of the device's residency: the cold graphics states are persisted and
// only then released. A compute state is never named, so a dispatch never waits for
// a recompile, and a graphics state whose blob could not be written stays resident
// because releasing it would lose the compile it holds. Called with the device lock
// held.
void SweepPsoResidency(D3D12XsDeviceState& dev) {
    if (!PsoEvictionArmed()) return;
    if (dev.pso_cache.empty()) return;
    const std::vector<uint64_t> cold = dev.pso_residency.ColdGraphics();
    if (cold.empty()) return;
    const blackwall::gpu::PsoEvictionOutcome outcome = PersistAndReleaseCached(dev, cold);
    dev.pso_cold_evictions += outcome.evicted;
    dev.pso_blob_persist_failures += outcome.persist_failed;
    if (TraceEnabled() && outcome.considered != 0) {
        std::cerr << "[Blackwall][d3d12_xs] F29 sweep: " << outcome.considered
                  << " cold state(s), " << outcome.evicted << " released, "
                  << outcome.persist_failed << " kept because their blob was not written; "
                  << dev.pso_residency.resident_graphics() << " graphics state(s) resident\n";
    }
}

// The frames between two hot-set flushes. A flush walks the state table, so it
// rides the present, which is the one point in the frame nothing else needs.
constexpr uint64_t kHotsetFlushFrames = 128;

// F57: one flush of the hot drawn-PSO record. The ring is drained into the hot
// set, the graphics states the hot set does not name are released (each one's
// driver blob written to disk first), and the file is written last, so the
// `dropped` marks of the states released in this flush are in it. A state whose
// blob could not be written stays resident, and a state remembered as dropped
// once is spared: a one-shot draw that repeats is not dropped again by the
// routine release. Called with the device lock held.
void FlushDrawnPsoHotset(D3D12XsDeviceState& dev) {
    const std::string& directory = ShimDrawnHotsetDirectory();
    if (directory.empty()) return;
    EnsureDrawnHotsetLoaded();
    dev.pso_hotset_drains += ShimDrawnHotset().DrainIntoHotset().size();
    if (PsoEvictionArmed() && !dev.pso_cache.empty()) {
        const std::vector<uint64_t> undrawn = dev.pso_residency.TakeUndrawnGraphics();
        if (!undrawn.empty()) {
            const blackwall::gpu::PsoEvictionOutcome outcome =
                PersistAndReleaseCached(dev, undrawn);
            for (const uint64_t digest : undrawn) {
                // A state still resident is one whose blob could not be
                // written; the record marks only the ones that really went.
                if (!dev.pso_residency.IsResident(digest)) {
                    ShimDrawnHotset().MarkDropped(digest);
                }
            }
            dev.pso_hotset_releases += outcome.evicted;
            dev.pso_blob_persist_failures += outcome.persist_failed;
            if (TraceEnabled() && outcome.evicted != 0) {
                std::cerr << "[Blackwall][d3d12_xs] F57 hot-set release: " << undrawn.size()
                          << " undrawn state(s), " << outcome.evicted << " released, "
                          << outcome.persist_failed << " kept because their blob was not written; "
                          << dev.pso_residency.resident_graphics()
                          << " graphics state(s) resident\n";
            }
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    ShimDrawnHotset().Save(
        (std::filesystem::path(directory) /
         std::string(blackwall::gpu::kDrawnPipelinesFileName)).string());
}

// F57: the commit-headroom shed. When the guard is armed and the commit
// headroom has fallen below its floor, the cold resident graphics states are
// shed - the same persist-then-release a flush takes, over the keys the
// tracker names oldest draw first, at most 64 of them per check. The question
// is throttled to one per quarter second, because the query is a system call
// and the answer does not change between two creations microseconds apart; a
// tie is harmless, it spends one extra query. Called with the device lock held.
void ShedForCommitHeadroom(D3D12XsDeviceState& dev) {
    if (!CommitHeadroomGuardArmed()) return;
    static std::atomic<int64_t> last_check_us{std::numeric_limits<int64_t>::min()};
    const int64_t now_us = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const int64_t last = last_check_us.load(std::memory_order_relaxed);
    if (now_us - last < 250000) return;
    last_check_us.store(now_us, std::memory_order_relaxed);
    if (!ShimCommitHeadroomGuard().BelowFloor()) return;
    const std::vector<uint64_t> shed = dev.pso_residency.GraphicsToShed(64);
    if (shed.empty()) return;
    const blackwall::gpu::PsoEvictionOutcome outcome = PersistAndReleaseCached(dev, shed);
    dev.pso_hotset_releases += outcome.evicted;
    dev.pso_blob_persist_failures += outcome.persist_failed;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] F57 commit-headroom shed: "
                  << ShimCommitHeadroomGuard().AvailableBytes() << " bytes available, "
                  << outcome.evicted << " state(s) released; "
                  << dev.pso_residency.resident_graphics() << " graphics state(s) resident\n";
    }
}

// Marks one state of a device as bound or drawn with, which is what keeps a state a
// title uses out of a sweep. A key this shim never tracked is ignored.
void MarkPsoDrawn(uint64_t device_handle, uint64_t key) {
    // F57: the hot path's record lands before any lock is taken: two atomic
    // stores are the whole cost of knowing what the run drew with, and the
    // marks the tracker keeps under its own lock are the flusher's business.
    if (key != 0 && !ShimDrawnHotsetDirectory().empty()) {
        ShimDrawnHotset().RecordDrawn(key);
    }
    if (device_handle == 0 || key == 0) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) return;
    it->second->pso_residency.MarkDrawn(key);
}
#endif

// The vtable slot type. Four payload words is what the widest method here takes
// (`LoadGraphicsPipeline`: the name, the description, the interface id and the
// out pointer), and a method that takes fewer ignores the rest, which is how a
// COM vtable of one shape serves methods of several.
using PipelineLibraryFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

intptr_t BLACKWALL_GDK_CALLBACK PipelineLibraryQueryInterface(
    void* self, uintptr_t /*riid*/, uintptr_t ppv, uintptr_t, uintptr_t) {
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);  // E_POINTER
    auto* object = static_cast<XboxD3D12PipelineLibraryProxy*>(self);
    object->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK PipelineLibraryAddRef(void* self, uintptr_t, uintptr_t, uintptr_t,
                                                     uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxD3D12PipelineLibraryProxy*>(self)->ref_count.fetch_add(
            1, std::memory_order_relaxed) +
        1);
}

intptr_t BLACKWALL_GDK_CALLBACK PipelineLibraryRelease(void* self, uintptr_t, uintptr_t, uintptr_t,
                                                      uintptr_t) {
    auto* object = static_cast<XboxD3D12PipelineLibraryProxy*>(self);
    const uint32_t remaining =
        object->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1u;
    if (remaining == 0u) delete object;
    return static_cast<intptr_t>(remaining);
}

// The private-data slots and SetName are the object's, not the library's: they
// are answered here rather than forwarded, because only SetName has a meaning the
// host can serve.
intptr_t BLACKWALL_GDK_CALLBACK PipelineLibraryPrivateData(void*, uintptr_t, uintptr_t, uintptr_t,
                                                         uintptr_t) {
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));  // E_NOTIMPL
}

intptr_t BLACKWALL_GDK_CALLBACK PipelineLibrarySetName(void* self, uintptr_t name, uintptr_t,
                                                      uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* object = static_cast<XboxD3D12PipelineLibraryProxy*>(self);
    if (object->native && name) {
        return static_cast<intptr_t>(object->native->SetName(reinterpret_cast<LPCWSTR>(name)));
    }
#else
    (void)self;
    (void)name;
#endif
    return 0;
}

// GetDevice is the interface query ID3D12DeviceChild declares, not a bare
// pointer, so it forwards to the host library and lets it answer the interface
// the caller named.
intptr_t BLACKWALL_GDK_CALLBACK PipelineLibraryGetDevice(void* self, uintptr_t riid, uintptr_t ppv,
                                                        uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* object = static_cast<XboxD3D12PipelineLibraryProxy*>(self);
    if (!object->native || !riid || !ppv) {
        return static_cast<intptr_t>(static_cast<int32_t>(0x80070057u));  // E_INVALIDARG
    }
    return static_cast<intptr_t>(object->native->GetDevice(
        *reinterpret_cast<const IID*>(riid), reinterpret_cast<void**>(ppv)));
#else
    (void)self;
    (void)riid;
    (void)ppv;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK PipelineLibrarySerialize(void* self, uintptr_t dst, uintptr_t size,
                                                        uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* object = static_cast<XboxD3D12PipelineLibraryProxy*>(self);
    if (!object->native) return static_cast<intptr_t>(static_cast<int32_t>(0x80004003u));
    return static_cast<intptr_t>(object->native->Serialize(reinterpret_cast<void*>(dst),
                                                          static_cast<SIZE_T>(size)));
#else
    (void)self;
    (void)dst;
    (void)size;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK PipelineLibraryGetSerializedSize(void* self, uintptr_t, uintptr_t,
                                                                uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* object = static_cast<XboxD3D12PipelineLibraryProxy*>(self);
    if (!object->native) return 0;
    return static_cast<intptr_t>(object->native->GetSerializedSize());
#else
    (void)self;
    return 0;
#endif
}

#if defined(_WIN32)
// A description a guest hands to the library carries the objects the console
// APIs handed it: the root signature is the runner's own wrapper, so the host is
// given the signature behind it instead of the wrapper.
ID3D12RootSignature* UnwrapRootSignature(ID3D12RootSignature* guest) {
    if (!guest) return nullptr;
    auto* object = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(guest);
    if (object->lpVtbl == kXboxSimpleObjProxyVtbl.data() && object->pc_obj) {
        return reinterpret_cast<ID3D12RootSignature*>(object->pc_obj);
    }
    return guest;
}
#endif

intptr_t BLACKWALL_GDK_CALLBACK PipelineLibraryStorePipeline(void* self, uintptr_t name,
                                                            uintptr_t pipeline, uintptr_t,
                                                            uintptr_t) {
#if defined(_WIN32)
    auto* object = static_cast<XboxD3D12PipelineLibraryProxy*>(self);
    if (!object->native || !name || !pipeline) {
        return static_cast<intptr_t>(static_cast<int32_t>(0x80070057u));  // E_INVALIDARG
    }
    auto* host_pso = reinterpret_cast<ID3D12PipelineState*>(pipeline);
    // A guest hands the wrapper a device proxy made; the host library takes the
    // state behind it. Only the object's first word - the vtable pointer every
    // COM object begins with - is read before the object is known to be ours, so
    // a host state that is not a wrapper is never read past its own head.
    auto* wrapper = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(host_pso);
    if (wrapper->lpVtbl == kXboxSimpleObjProxyVtbl.data() && wrapper->pc_obj) {
        host_pso = static_cast<ID3D12PipelineState*>(wrapper->pc_obj);
    }
    const HRESULT hr = object->native->StorePipeline(reinterpret_cast<LPCWSTR>(name), host_pso);
    if (SUCCEEDED(hr)) object->stored_pipelines.fetch_add(1, std::memory_order_relaxed);
    return static_cast<intptr_t>(hr);
#else
    (void)self;
    (void)name;
    (void)pipeline;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK PipelineLibraryLoadGraphicsPipeline(void* self, uintptr_t name,
                                                                  uintptr_t desc, uintptr_t riid,
                                                                  uintptr_t out) {
#if defined(_WIN32)
    auto* object = static_cast<XboxD3D12PipelineLibraryProxy*>(self);
    auto* description = reinterpret_cast<const D3D12_GRAPHICS_PIPELINE_STATE_DESC*>(desc);
    if (!object->native || !name || !description || !riid || !out) {
        return static_cast<intptr_t>(static_cast<int32_t>(0x80070057u));
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC host_desc = *description;
    host_desc.pRootSignature = UnwrapRootSignature(
        const_cast<ID3D12RootSignature*>(host_desc.pRootSignature));
    return static_cast<intptr_t>(object->native->LoadGraphicsPipeline(
        reinterpret_cast<LPCWSTR>(name), &host_desc, *reinterpret_cast<const IID*>(riid),
        reinterpret_cast<void**>(out)));
#else
    (void)self;
    (void)name;
    (void)desc;
    (void)riid;
    (void)out;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK PipelineLibraryLoadComputePipeline(void* self, uintptr_t name,
                                                                 uintptr_t desc, uintptr_t riid,
                                                                 uintptr_t out) {
#if defined(_WIN32)
    auto* object = static_cast<XboxD3D12PipelineLibraryProxy*>(self);
    auto* description = reinterpret_cast<const D3D12_COMPUTE_PIPELINE_STATE_DESC*>(desc);
    if (!object->native || !name || !description || !riid || !out) {
        return static_cast<intptr_t>(static_cast<int32_t>(0x80070057u));
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC host_desc = *description;
    host_desc.pRootSignature = UnwrapRootSignature(
        const_cast<ID3D12RootSignature*>(host_desc.pRootSignature));
    return static_cast<intptr_t>(object->native->LoadComputePipeline(
        reinterpret_cast<LPCWSTR>(name), &host_desc, *reinterpret_cast<const IID*>(riid),
        reinterpret_cast<void**>(out)));
#else
    (void)self;
    (void)name;
    (void)desc;
    (void)riid;
    (void)out;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

std::array<PipelineLibraryFn, 13> BuildPipelineLibraryVtable() {
    std::array<PipelineLibraryFn, 13> vtbl{};
    for (auto& slot : vtbl) slot = &PipelineLibraryPrivateData;
    vtbl[0] = &PipelineLibraryQueryInterface;
    vtbl[1] = &PipelineLibraryAddRef;
    vtbl[2] = &PipelineLibraryRelease;
    vtbl[6] = &PipelineLibrarySetName;
    vtbl[7] = &PipelineLibraryGetDevice;
    vtbl[8] = &PipelineLibraryStorePipeline;
    vtbl[9] = &PipelineLibraryLoadGraphicsPipeline;
    vtbl[10] = &PipelineLibraryLoadComputePipeline;
    vtbl[11] = &PipelineLibraryGetSerializedSize;
    vtbl[12] = &PipelineLibrarySerialize;
    return vtbl;
}

const std::array<PipelineLibraryFn, 13> kXboxPipelineLibraryVtbl = BuildPipelineLibraryVtable();

// Guest-facing heap. Stage F30 gives it a real host heap: the proxy records
// what the title asked for, makes the host's `ID3D12Heap` at that description
// (or opens one over memory the runner already owns, where the XMem policy
// says that rung is available), and records the byte range of every resource
// placed in it. Two placed resources that name overlapping offsets therefore
// alias, which is what the console's transient resources are built on.
struct XboxD3D12HeapProxy {
    const ComVtableFn* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
#if defined(_WIN32)
    D3D12_HEAP_DESC desc{};
    // The host heap the title's description became. Made when the title creates
    // the heap, so a placement is one host call and not a committed allocation
    // of its own; null when the host refused the description, in which case a
    // placed resource falls back to a committed one of its own.
    ID3D12Heap* pc_heap = nullptr;
    // F30: the byte ranges of the resources placed in this heap. A placement
    // that overlaps one of these saves the bytes they share, and the ranges are
    // what tells a transient reuse from a resource running past the heap.
    std::mutex placements_mutex;
    std::vector<blackwall::gpu::HeapPlacement> placements;
    // F71: whether this heap's host bytes were opened over a promoted section
    // (`OpenExistingHeapFromFileMapping`) rather than over the identity pages
    // directly. The promoted section's handle lives in the promoter until the
    // heap goes, and the heap's release swaps nothing back: the identity views
    // and the heap are the same pages from the promotion on.
    bool promoted_section = false;
    // The memory the host heap was opened over, when it was opened instead of
    // made, so the range can be given back with the heap. Zero for a heap the
    // host allocated itself.
    void* xmem_range = nullptr;
    uint64_t xmem_range_bytes = 0;
    // Whether this heap's host bytes came from the runner's own page store
    // (`ID3D12Device3::OpenExistingHeapFromAddress`), which is the rung 3 of
    // ADR 0004 rather than a host allocation.
    bool opened_from_xmem = false;
    // The tiles of 64 KiB the pool holds, which is what a mapping's heap range
    // is held to.
    uint32_t tile_count = 0;
    // The device that made this heap, referenced for as long as the heap lives
    // so the host heap can be made even if the title dropped its own reference.
    void* owner_device = nullptr;
#endif
};
const ProxyGuid kIidID3D12Heap = {0x6b3b2502u, 0x6e51u, 0x45b3u, {0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3}};
const ProxyGuid kIidIUnknownForHeap = {0x00000000u, 0x0000u, 0x0000u, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

intptr_t BLACKWALL_GDK_CALLBACK HeapQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(static_cast<int32_t>(0x80004003u));
    *out = nullptr;
    if (!riid) return static_cast<intptr_t>(static_cast<int32_t>(0x80004003u));
    if (!ProxyGuidEquals(riid, kIidID3D12Heap) && !ProxyGuidEquals(riid, kIidIUnknownForHeap)) {
        return static_cast<intptr_t>(static_cast<int32_t>(0x80004002u));
    }
    static_cast<XboxD3D12HeapProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK HeapAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxD3D12HeapProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}
intptr_t BLACKWALL_GDK_CALLBACK HeapRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12HeapProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
#if defined(_WIN32)
        if (obj->pc_heap) obj->pc_heap->Release();
        // F30: the heap's bytes come out of the shared page registry when the
        // heap goes, and a range the runner opened the heap over is given back
        // to the mapping engine only after the heap that stood on it is gone.
        if (obj->opened_from_xmem && obj->xmem_range != nullptr) {
            blackwall::SharedXMemPageRegistry().Unregister(
                reinterpret_cast<uint64_t>(obj->xmem_range));
            // F71: the promoted section's handle goes with the heap, before
            // the pages the heap shares are given back to the mapping engine.
            if (obj->promoted_section) {
                blackwall::XMemSectionPromoter::Instance().Release(
                    reinterpret_cast<uint64_t>(obj->xmem_range));
            }
            blackwall::XMemRuntime& runtime = blackwall::SharedXMemRuntime();
            runtime.Allocator().Release(obj->xmem_range,
                                        static_cast<size_t>(obj->xmem_range_bytes));
        } else if (obj->pc_heap) {
            blackwall::SharedXMemPageRegistry().Unregister(
                reinterpret_cast<uint64_t>(obj->pc_heap));
        }
        // The reference taken in ProxyCreateHeap, through the proxy's own
        // vtable because the device is the title's object and not a host one.
        if (obj->owner_device) {
            (*static_cast<const ComVtableFn* const*>(obj->owner_device))[2](obj->owner_device, 0, 0, 0);
        }
#endif
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}
template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK HeapTracedSlot(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Heap::vtable[" << Slot << "](a1=0x" << std::hex << a1
                  << ", a2=0x" << a2 << ", a3=0x" << a3 << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}
template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeHeapVtable(std::index_sequence<Is...>) {
    return {&HeapQueryInterface, &HeapAddRef, &HeapRelease, &HeapTracedSlot<static_cast<int>(Is + 3)>...};
}
const auto kXboxHeapProxyVtbl = MakeHeapVtable(std::make_index_sequence<13>{});

struct GuestTextureMemory;
struct GuestBufferShadow;
struct GuestTiledResource;
struct XboxD3D12ResourceProxy {
    const ComVtableFn* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
#if defined(_WIN32)
    ID3D12Resource* pc_res = nullptr;
    std::atomic<uint32_t> tracked_state{0};
    DXGI_FORMAT guest_format = DXGI_FORMAT_UNKNOWN;
    bool promoted_typeless = false;
    // The swizzle mode the texture's console memory is laid out in. The console
    // picks it from the resource (see `xg::SuggestSwizzleMode`) and the runner
    // records that answer here when the resource is created, so the detile and
    // the retile address the memory in the mode the title's own copy used.
    uint32_t guest_swizzle_mode = XG_SWIZZLE_MODE_4KB_S;
    GuestTextureMemory* guest_memory = nullptr;
    // Whether the CPU can map this resource's memory. A buffer on a DEFAULT heap
    // is written by command lists alone, and asking the host to map it is an
    // error the debug layer reports rather than an answer, so the heap type is
    // recorded here when the resource is created. The indirect argument clamping
    // reads it to decide whether a record set can be bounded where it lies.
    bool cpu_mappable = true;
    // The CPU's copy of a buffer resource's bytes, for a buffer both sides
    // touch (see AttachBufferShadow). Null for every other resource.
    GuestBufferShadow* buffer_shadow = nullptr;
    // F30: the description facts a Map() on a DEFAULT buffer needs to keep its
    // CPU copy going, and the bytes a buffer holds. A DEFAULT buffer on a heap
    // the CPU cannot map is shadowed on the Map call, because that is the only
    // call that says the title intends to touch it from the CPU.
    D3D12_HEAP_TYPE guest_heap_type = D3D12_HEAP_TYPE_DEFAULT;
    // F63: the resource was made on a D3D12_HEAP_TYPE_GPU_UPLOAD heap, so the
    // bytes the CPU writes into its shadow reach the GPU's own copy of them
    // through the persistent mapping, and no staging copy is recorded. The
    // Map path treats the resource like a DEFAULT one: the title writes its
    // watched copy, and the flush carries the dirty bytes into the mapping.
    bool gpu_upload_backed = false;
    uint32_t guest_resource_flags = 0;
    uint64_t guest_bytes = 0;
    // The tiles of a reserved resource (see AttachTiledResource). Null for
    // a resource whose tiles are all backed, which is every resource that is not
    // reserved.
    GuestTiledResource* tiled = nullptr;
    // F71: the resource's console render-target format was replaced by the
    // desktop stand-in at creation (`PlanRenderTargetResourceFormat`), so a
    // view naming the console format is rewritten to the stand-in's.
    bool rt_format_standin = false;
#endif
    void* device = nullptr;  // the XboxD3D12DeviceProxy that created it, referenced
};
#if defined(_WIN32)
// Textures the title fills through the address returned by
// GetGPUVirtualAddress. On the console that address is the texture's own
// memory, and titles copy cooked texel data (console layout) straight into it.
// Here it is a write-watched guest buffer that is converted to rows and
// uploaded into the host texture whenever the title has written to it.
struct GuestTextureMemory {
    void* base = nullptr;
    size_t size = 0;
    XG_RESOURCE_LAYOUT layout{};
    // The memory is watched: the pages the title wrote are known, so that
    // only those are copied to the host's texture.
    std::unique_ptr<blackwall::gpu::WriteWatch> watch;
    // F71: an upload that is building its staging copy outside the placement
    // mutex pins the memory, so a release that lands mid-copy cannot delete
    // the layout and the watched bytes the copy is still reading.
    std::atomic<uint32_t> pin_count{0};
    std::atomic<bool> released{false};
};

void PinGuestTextureMemory(GuestTextureMemory* mem) {
    if (mem) {
        mem->pin_count.fetch_add(1, std::memory_order_acq_rel);
    }
}

// Drops one pin. The last pin of a memory the title has already released
// deletes it, whichever order the two land in: the release records itself
// before it looks at the count, and the unpin looks at the record after its
// own decrement.
void UnpinGuestTextureMemory(GuestTextureMemory* mem) {
    if (!mem) return;
    if (mem->pin_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        if (mem->released.load(std::memory_order_acquire)) {
            delete mem;
        }
    }
}
std::mutex g_guest_textures_mutex;
std::vector<XboxD3D12ResourceProxy*> g_guest_textures;
// F71: when the first write of the pending interval was seen, per texture, so
// the debounce can tell a fresh write from one it has been waiting out. Zero
// is no pending interval. Guarded by the same mutex as the texture list, and
// an entry dies with the texture it names.
std::unordered_map<XboxD3D12ResourceProxy*, uint64_t> g_texture_pending_since;
std::atomic<uint64_t> g_upload_textures{0};
std::atomic<uint64_t> g_upload_bytes{0};
// What the detile path carried, so a run can tell a write that was uploaded from
// one that was not, and a subresource box from a whole subresource.
std::atomic<uint64_t> g_texture_batches{0};
std::atomic<uint64_t> g_texture_subresources{0};
std::atomic<uint64_t> g_texture_rows{0};
std::atomic<uint64_t> g_texture_tiles{0};
std::atomic<uint64_t> g_texture_partial_subresources{0};
std::atomic<uint64_t> g_texture_readbacks{0};
std::atomic<uint64_t> g_texture_readback_subresources{0};
std::atomic<uint64_t> g_guest_texture_bytes{0};

// The console detiles a texture's memory into the host's texture before a
// submission reads it. Turning that off leaves the host texture holding whatever
// it held before, which is what a run uses to show the copy is what makes the
// detiled bytes reach a shader.
bool TextureDetilingEnabled() {
    const char* v = std::getenv("BLACKWALL_TEXTURE_DETILE");
    return !(v && v[0] == '0' && v[1] == '\0');
}

// The host's copies of the guest's memory, keyed by the guest's address.
blackwall::gpu::ShadowBuffers g_shadows;

// True when the guest layout describes the same rows as the host texture's
// subresources. Rules out planar formats and element sizes the layout code
// does not know, whose conversion would not fit the host footprints.
bool GuestLayoutMatchesHost(ID3D12Resource* res, const D3D12_RESOURCE_DESC& d, const XG_RESOURCE_LAYOUT& layout) {
    ID3D12Device* device = nullptr;
    if (FAILED(res->GetDevice(IID_PPV_ARGS(&device))) || !device) return false;
    D3D12_FEATURE_DATA_FORMAT_INFO info = {};
    info.Format = d.Format;
    bool ok = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info))) &&
              info.PlaneCount == 1;
    const UINT subresources = static_cast<UINT>(d.MipLevels) * d.DepthOrArraySize;
    std::vector<UINT> rows(subresources);
    std::vector<UINT64> row_bytes(subresources);
    if (ok) {
        device->GetCopyableFootprints(&d, 0, subresources, 0, nullptr, rows.data(), row_bytes.data(), nullptr);
        const XG_PLANE_LAYOUT& plane = layout.Plane[0];
        for (UINT s = 0; ok && s < subresources; ++s) {
            const XG_MIPLEVEL_LAYOUT& ml = plane.MipLayout[s % d.MipLevels];
            ok = rows[s] == ml.HeightElements &&
                 row_bytes[s] == static_cast<UINT64>(ml.WidthElements) * plane.BytesPerElement;
        }
    }
    device->Release();
    return ok;
}

void* EnsureGuestTextureMemory(XboxD3D12ResourceProxy* obj) {
    std::lock_guard<std::mutex> lock(g_guest_textures_mutex);
    if (obj->guest_memory) return obj->guest_memory->base;
    const D3D12_RESOURCE_DESC d = obj->pc_res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count > 1 ||
        (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) {
        return nullptr;
    }
    // A reserved resource has no memory of its own to hand out, and its tiles
    // are backed by a pool rather than by a copy of the console's layout.
    if (obj->tiled) {
        return nullptr;
    }
    XG_TEXTURE2D_DESC xd{};
    xd.Width = static_cast<uint32_t>(d.Width);
    xd.Height = d.Height;
    xd.MipLevels = d.MipLevels;
    xd.ArraySize = d.DepthOrArraySize;
    xd.Format = static_cast<uint32_t>(obj->guest_format != DXGI_FORMAT_UNKNOWN ? obj->guest_format : d.Format);
    xd.SampleDesc.Count = 1;
    xd.BindFlags = 0x8;
    xd.SwizzleMode = obj->guest_swizzle_mode;
    auto mem = std::make_unique<GuestTextureMemory>();
    blackwall::gpu::xg::ComputeTexture2DLayout(xd, &mem->layout);
    if (!blackwall::gpu::xg::IsAddressable(mem->layout) || mem->layout.SizeBytes == 0 ||
        !GuestLayoutMatchesHost(obj->pc_res, d, mem->layout)) {
        return nullptr;
    }
    mem->size = static_cast<size_t>(mem->layout.SizeBytes);
    mem->watch = std::make_unique<blackwall::gpu::WriteWatch>();
    if (!mem->watch->Allocate(mem->size).ok()) {
        mem->watch.reset();
        return nullptr;
    }
    mem->base = mem->watch->base();
    if (TraceEnabled()) {
        std::ostringstream os;
        os << "[Blackwall][d3d12_xs] texture " << d.Width << "x" << d.Height << " mips=" << d.MipLevels
           << " fmt=" << xd.Format << " swizzle=" << xd.SwizzleMode << ": guest memory " << mem->base
           << " size=0x" << std::hex << mem->size << "\n";
        std::cerr << os.str();
    }
    obj->guest_memory = mem.release();
    g_guest_textures.push_back(obj);
    g_guest_texture_bytes.fetch_add(static_cast<uint64_t>(obj->guest_memory->size),
                                   std::memory_order_relaxed);
    return obj->guest_memory->base;
}

void ReleaseGuestTextureMemory(XboxD3D12ResourceProxy* obj) {
    std::lock_guard<std::mutex> lock(g_guest_textures_mutex);
    if (!obj->guest_memory) return;
    g_guest_textures.erase(std::remove(g_guest_textures.begin(), g_guest_textures.end(), obj),
                           g_guest_textures.end());
    g_texture_pending_since.erase(obj);
    g_guest_texture_bytes.fetch_sub(static_cast<uint64_t>(obj->guest_memory->size),
                                   std::memory_order_relaxed);
    GuestTextureMemory* mem = obj->guest_memory;
    obj->guest_memory = nullptr;
    mem->released.store(true, std::memory_order_release);
    // A pinned memory outlives this call: the last unpin deletes it.
    if (mem->pin_count.load(std::memory_order_acquire) == 0) {
        delete mem;
    }
}

struct GuestTextureUpload {
    XboxD3D12ResourceProxy* tex = nullptr;
    // F71: the memory the upload pinned while its staging copy is built
    // outside the placement mutex, released with the batch.
    GuestTextureMemory* pinned_memory = nullptr;
    // The subresources the title wrote, with the box of rows and the 4 KB tiles
    // the write reached inside each (see `xg::DirtySubresources`). A subresource
    // nothing was written to is not here at all, and a subresource written only
    // at its end is copied as the rows that were written.
    std::vector<blackwall::gpu::xg::DirtySubresource> dirty;
    D3D12_RESOURCE_DESC desc{};
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fps;
    uint64_t offset = 0;
    uint64_t size = 0;
};

// F10: the buffers a texture pre-upload is still reading. The copies run on the
// queue in the order the title submitted them, so nothing has to wait for them;
// what does have to wait is the staging buffer's own release, because freeing
// memory a command list is still reading is what the host refuses. They are kept
// here and released on the first call that finds their fence signalled.
struct PendingTextureUpload {
    ID3D12Resource* upload = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
};
std::mutex g_pending_uploads_mutex;
std::vector<PendingTextureUpload> g_pending_uploads;
std::atomic<uint64_t> g_uploads_deferred{0};

// Releases every deferred batch whose copies have run. A batch whose fence has not
// been reached stays where it is: the GPU is still reading its staging buffer.
void ReleaseCompletedTextureUploads() {
    std::vector<PendingTextureUpload> done;
    {
        std::lock_guard<std::mutex> lock(g_pending_uploads_mutex);
        if (g_pending_uploads.empty()) {
            return;
        }
        std::vector<PendingTextureUpload> waiting;
        for (const PendingTextureUpload& entry : g_pending_uploads) {
            if (entry.fence && entry.fence->GetCompletedValue() >= 1) {
                done.push_back(entry);
            } else {
                waiting.push_back(entry);
            }
        }
        g_pending_uploads = std::move(waiting);
    }
    for (const PendingTextureUpload& entry : done) {
        if (entry.fence) entry.fence->Release();
        if (entry.list) entry.list->Release();
        if (entry.alloc) entry.alloc->Release();
        if (entry.upload) entry.upload->Release();
    }
}

// Uploads all dirty textures in one command list and one fence wait. The
// per-texture version used to allocate, submit and block once per texture,
// which turned a handful of streamed textures into a long CPU stall.
//
// F77: with the dedup store on (`BLACKWALL_KEPT_MIPS=1`), a dirty subresource
// the title wrote whole is hashed from its linear rows before it is staged. A
// hash that names a kept mip whose bytes still compare equal is served from
// the kept staging copy - the CPU detile and the fresh staging bytes are
// skipped, and the GPU copies the kept mip's footprint into the subresource
// instead. A miss stages as before and, after the batch went to the queue,
// its staging rows join the store. The store's LRU cap and its budget charge
// are the store's own (see `mip_dedup.h`).
struct KeptMipBatch {
    ID3D12Resource* buffer = nullptr;  // one reference for the batch's kept set
    void* mapped = nullptr;            // the batch buffer's persistent mapping
};

// One kept staging range. Every kept mip of a batch shares the batch's buffer
// and its mapping; the last kept mip to leave unmaps and releases it.
struct KeptMip {
    std::shared_ptr<KeptMipBatch> batch;
    uint64_t offset = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
};

blackwall::gpu::MipDedupStore& TextureMipDedupStore() {
    // The store is not copyable or movable (it holds a mutex), so it is built
    // on the heap once and never freed: a static that lives as long as the
    // module does.
    static blackwall::gpu::MipDedupStore* store = [] {
        auto* s = new blackwall::gpu::MipDedupStore;
        blackwall::gpu::MipDedupStore::Options options;
        options.cap_bytes =
            blackwall::gpu::MipDedupCapFromValue(std::getenv("BLACKWALL_KEPT_MIPS_MB"));
        s->Configure(options, nullptr, [](const blackwall::gpu::MipDedupEntry& entry) {
            // The store holds the only shared_ptr; the batch's buffer and its
            // mapping die with the last kept mip of the batch.
            delete static_cast<KeptMip*>(entry.retained);
        });
        return s;
    }();
    return *store;
}

bool TextureMipDedupEnabled() {
    static const bool on =
        blackwall::gpu::MipDedupSwitchIsOn(std::getenv("BLACKWALL_KEPT_MIPS"));
    return on;
}

std::atomic<uint64_t> g_mip_dedup_hits{0};
std::atomic<uint64_t> g_mip_dedup_inserts{0};
std::atomic<uint64_t> g_mip_dedup_kept_bytes{0};

// Hashes one whole-subresource write and answers its key, or false when the
// rows cannot be linearized. The rows are hashed from the staging shape the
// upload would build, so the key and the kept bytes match what a miss stages.
bool HashWholeSubresource(const GuestTextureMemory& mem, const blackwall::gpu::xg::DirtySubresource& d,
                          const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, uint32_t dxgi_format,
                          std::vector<uint8_t>& scratch, blackwall::gpu::MipContentKey* out) {
    const uint32_t mip_rows = mem.layout.Plane[0].MipLayout[d.mip].HeightElements;
    if (d.first_row != 0 || d.row_count != mip_rows || mip_rows == 0) {
        return false;  // only a whole subresource deduplicates
    }
    const uint32_t row_bytes =
        mem.layout.Plane[0].MipLayout[d.mip].WidthElements *
        blackwall::gpu::xg::FormatBytesPerElement(dxgi_format);
    if (row_bytes == 0) {
        return false;
    }
    const size_t needed = static_cast<size_t>(mip_rows) * fp.Footprint.RowPitch;
    if (scratch.size() < needed) {
        scratch.resize(needed);
    }
    if (!blackwall::gpu::xg::CopyRowsFromSubresource(mem.layout, mem.base, d.mip, d.slice, 0,
                                                     mip_rows, scratch.data(),
                                                     fp.Footprint.RowPitch)) {
        return false;
    }
    out->hash = blackwall::gpu::MipContentHash(scratch.data(), mip_rows, fp.Footprint.RowPitch,
                                               row_bytes);
    out->width = fp.Footprint.Width;
    out->height = fp.Footprint.Height;
    out->slice = d.slice;
    out->format = dxgi_format;
    out->row_count = mip_rows;
    out->row_pitch = fp.Footprint.RowPitch;
    out->row_bytes = row_bytes;
    return true;
}

void UploadGuestTextureBatch(ID3D12CommandQueue* queue,
                             std::vector<GuestTextureUpload>& uploads) {
    if (uploads.empty()) return;
    ID3D12Device* device = nullptr;
    if (FAILED(uploads.front().tex->pc_res->GetDevice(IID_PPV_ARGS(&device))) || !device) return;

    uint64_t total = 0;
    for (GuestTextureUpload& u : uploads) {
        u.desc = u.tex->pc_res->GetDesc();
        const UINT subresources = static_cast<UINT>(u.desc.MipLevels) * u.desc.DepthOrArraySize;
        u.fps.resize(subresources);
        u.offset = AlignUp(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        device->GetCopyableFootprints(&u.desc, 0, subresources, 0, u.fps.data(), nullptr, nullptr,
                                      &u.size);
        total = u.offset + u.size;
    }
    if (total == 0) {
        device->Release();
        return;
    }
    g_upload_bytes.fetch_add(total, std::memory_order_relaxed);
    g_upload_textures.fetch_add(uploads.size(), std::memory_order_relaxed);
    g_texture_batches.fetch_add(1, std::memory_order_relaxed);
    for (const GuestTextureUpload& u : uploads) {
        uint32_t subresource_rows = 0;
        uint32_t whole_subresource_rows = 0;
        for (const auto& d : u.dirty) {
            g_texture_subresources.fetch_add(1, std::memory_order_relaxed);
            g_texture_rows.fetch_add(d.row_count, std::memory_order_relaxed);
            g_texture_tiles.fetch_add(d.tile_count, std::memory_order_relaxed);
            subresource_rows += d.row_count;
            whole_subresource_rows +=
                u.pinned_memory->layout.Plane[0].MipLayout[d.mip].HeightElements;
        }
        if (subresource_rows < whole_subresource_rows) {
            g_texture_partial_subresources.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // F77: the dedup decisions, taken before anything is staged. A dirty
    // subresource the title wrote whole is hashed from the linear rows it
    // would stage; a hash that names a kept mip whose bytes still compare
    // equal is served from that mip instead. Everything else stages as before
    // and its rows join the store after the batch goes out.
    struct KeepCandidate {
        size_t upload = 0;
        size_t dirty = 0;
        blackwall::gpu::MipContentKey key;
        uint64_t bytes = 0;
    };
    // One kept staging range a hit is served from: the batch (buffer and
    // mapping), the range's offset in it and its placed footprint.
    struct KeptMipRef {
        std::shared_ptr<KeptMipBatch> batch;
        uint64_t offset = 0;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    };
    std::vector<KeepCandidate> keeps;
    // Per upload, the dirty indices served from a kept mip and the kept range
    // each one is served from. The shared_ptr holds the batch alive over the
    // copy even if the store evicts the entry in between.
    std::vector<std::vector<std::pair<size_t, KeptMipRef>>> dedup_hits(uploads.size());
    thread_local std::vector<uint8_t> dedup_scratch;
    if (TextureMipDedupEnabled()) {
        blackwall::gpu::MipDedupStore& store = TextureMipDedupStore();
        for (size_t ui = 0; ui < uploads.size(); ++ui) {
            const GuestTextureUpload& u = uploads[ui];
            const GuestTextureMemory& mem = *u.pinned_memory;
            for (size_t di = 0; di < u.dirty.size(); ++di) {
                const blackwall::gpu::xg::DirtySubresource& d = u.dirty[di];
                const UINT s = d.mip + static_cast<UINT>(d.slice) * u.desc.MipLevels;
                blackwall::gpu::MipContentKey key;
                if (!HashWholeSubresource(mem, d, u.fps[s], u.desc.Format, dedup_scratch, &key)) {
                    continue;
                }
                const blackwall::gpu::MipDedupEntry* hit = store.Lookup(key);
                if (hit != nullptr) {
                    const KeptMip* kept = static_cast<const KeptMip*>(hit->retained);
                    KeptMipRef ref;
                    ref.batch = kept->batch;
                    ref.offset = kept->offset;
                    ref.footprint = kept->footprint;
                    if (blackwall::gpu::MipRowsMatch(
                            dedup_scratch.data(), key.row_count, key.row_pitch, key.row_bytes,
                            static_cast<const uint8_t*>(ref.batch->mapped) + ref.offset,
                            ref.footprint.Footprint.RowPitch)) {
                        dedup_hits[ui].push_back({di, std::move(ref)});
                        g_mip_dedup_hits.fetch_add(1, std::memory_order_relaxed);
                        g_mip_dedup_kept_bytes.fetch_add(
                            static_cast<uint64_t>(key.row_count) * key.row_pitch,
                            std::memory_order_relaxed);
                        continue;
                    }
                    // The hash matched and the bytes did not: a collision.
                    // Stage the fresh rows and keep nothing under this key.
                }
                KeepCandidate cand;
                cand.upload = ui;
                cand.dirty = di;
                cand.key = key;
                cand.bytes = static_cast<uint64_t>(key.row_count) * key.row_pitch;
                keeps.push_back(cand);
            }
        }
    }

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* upload = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    void* mapped = nullptr;
    const bool ready =
        SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&upload))) &&
        SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&alloc))) &&
        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                            IID_PPV_ARGS(&list))) &&
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
        SUCCEEDED(upload->Map(0, nullptr, &mapped));

    // Whatever the last batches left behind is released before this one allocates
    // more, so a streamed frame's staging buffers do not pile up.
    ReleaseCompletedTextureUploads();

    if (ready) {
        // F71: the detile runs in parallel, outside the placement mutex (the
        // caller released it before this call), over the subresources the
        // title wrote. Each dirty subresource's rows land in its own staging
        // range, so the walk orders nothing and shares nothing.
        for (size_t ui = 0; ui < uploads.size(); ++ui) {
            const GuestTextureUpload& u = uploads[ui];
            const GuestTextureMemory& mem = *u.pinned_memory;
            const std::vector<std::pair<size_t, KeptMipRef>>& hit = dedup_hits[ui];
            std::vector<blackwall::gpu::xg::DirtyCopyRequest> items;
            items.reserve(u.dirty.size());
            for (size_t di = 0; di < u.dirty.size(); ++di) {
                // F77: a subresource served from a kept mip stages nothing.
                bool from_kept = false;
                for (const auto& [hit_di, ref] : hit) {
                    (void)ref;
                    if (hit_di == di) {
                        from_kept = true;
                        break;
                    }
                }
                if (from_kept) {
                    continue;
                }
                const auto& d = u.dirty[di];
                const UINT s = d.mip + static_cast<UINT>(d.slice) * u.desc.MipLevels;
                blackwall::gpu::xg::DirtyCopyRequest item;
                item.mip = d.mip;
                item.slice = d.slice;
                item.first_row = d.first_row;
                item.row_count = d.row_count;
                item.dst = static_cast<uint8_t*>(mapped) + u.offset + u.fps[s].Offset;
                item.dst_row_pitch = u.fps[s].Footprint.RowPitch;
                items.push_back(item);
            }
            blackwall::gpu::xg::CopyRowsFromSubresourcesParallel(mem.layout, mem.base,
                                                                items.data(), items.size());
        }
        upload->Unmap(0, nullptr);

        // F77: the misses that staged join the store now, so a later batch
        // carrying the same bytes is served from here. The batch's buffer and
        // its mapping live as long as any kept mip of the batch does.
        if (!keeps.empty() && ready) {
            auto batch = std::shared_ptr<KeptMipBatch>(new KeptMipBatch,
                                                       [](KeptMipBatch* b) {
                                                           if (b->mapped != nullptr) {
                                                               b->buffer->Unmap(0, nullptr);
                                                           }
                                                           if (b->buffer != nullptr) {
                                                               b->buffer->Release();
                                                           }
                                                           delete b;
                                                       });
            batch->buffer = upload;
            batch->buffer->AddRef();
            if (SUCCEEDED(batch->buffer->Map(0, nullptr, &batch->mapped))) {
                blackwall::gpu::MipDedupStore& store = TextureMipDedupStore();
                for (const KeepCandidate& cand : keeps) {
                    const GuestTextureUpload& u = uploads[cand.upload];
                    const blackwall::gpu::xg::DirtySubresource& d = u.dirty[cand.dirty];
                    const UINT s = d.mip + static_cast<UINT>(d.slice) * u.desc.MipLevels;
                    KeptMip* kept = new KeptMip;
                    kept->batch = batch;
                    kept->offset = u.offset + u.fps[s].Offset;
                    kept->footprint = u.fps[s];
                    kept->footprint.Offset = kept->offset;
                    if (!store.Insert(cand.key, kept, cand.bytes)) {
                        // Refused (cap, budget) or kept by another thread in
                        // the meantime: nothing was taken, so nothing leaks.
                        delete kept;
                        continue;
                    }
                    g_mip_dedup_inserts.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                batch->buffer->Release();
            }
        }

        for (size_t ui = 0; ui < uploads.size(); ++ui) {
            const GuestTextureUpload& u = uploads[ui];
            const auto state =
                static_cast<D3D12_RESOURCE_STATES>(u.tex->tracked_state.load(std::memory_order_relaxed));
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = u.tex->pc_res;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = state;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            if (state != D3D12_RESOURCE_STATE_COPY_DEST) list->ResourceBarrier(1, &b);
            for (size_t di = 0; di < u.dirty.size(); ++di) {
                const auto& d = u.dirty[di];
                const UINT s = d.mip + static_cast<UINT>(d.slice) * u.desc.MipLevels;
                D3D12_TEXTURE_COPY_LOCATION dst = {};
                dst.pResource = u.tex->pc_res;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.SubresourceIndex = s;
                // F77: a subresource served from a kept mip copies the kept
                // staging footprint whole, no box and no fresh staging bytes.
                const KeptMipRef* kept_ref = nullptr;
                for (const auto& [hit_di, ref] : dedup_hits[ui]) {
                    if (hit_di == di) {
                        kept_ref = &ref;
                        break;
                    }
                }
                if (kept_ref != nullptr) {
                    D3D12_TEXTURE_COPY_LOCATION src = {};
                    src.pResource = kept_ref->batch->buffer;
                    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    src.PlacedFootprint = kept_ref->footprint;
                    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                    continue;
                }
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = u.fps[s];
                fp.Offset += u.offset;
                D3D12_TEXTURE_COPY_LOCATION src = {};
                src.pResource = upload;
                src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint = fp;
                // The box names the rows of the subresource the title wrote, so
                // a write to the end of a slice cannot overwrite the rows above
                // it with the console memory's older bytes. The layout counts a
                // block-compressed texture in 4x4 blocks while a copy box is in
                // texels, so the box comes from the layout's own element rows
                // scaled to the texels they cover; an element row passed
                // straight through would name a quarter of the rows the write
                // does and land the copy four rows too high per row.
                blackwall::gpu::xg::TexelBox texel_box;
                if (!blackwall::gpu::xg::ElementRowsTexelBox(
                        u.pinned_memory->layout, d.mip, d.first_row, d.row_count,
                        static_cast<uint32_t>(u.desc.Format), &texel_box)) {
                    continue;
                }
                D3D12_BOX box = {};
                box.left = texel_box.left;
                box.top = texel_box.top;
                box.front = texel_box.front;
                box.right = texel_box.right;
                box.bottom = texel_box.bottom;
                box.back = texel_box.back;
                list->CopyTextureRegion(&dst, texel_box.left, texel_box.top, texel_box.front, &src,
                                        &box);
            }
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            if (state != D3D12_RESOURCE_STATE_COPY_DEST) list->ResourceBarrier(1, &b);
        }

        if (SUCCEEDED(list->Close())) {
            ID3D12CommandList* lists[] = {list};
            queue->ExecuteCommandLists(1, lists);
            if (SUCCEEDED(queue->Signal(fence, 1))) {
                if (blackwall::gpu::AsyncSubmitEnabled()) {
                    // F10: the copies are on the queue ahead of the title's own
                    // submission, which is all the ordering they need, so the title
                    // thread does not wait for the GPU to finish them. The staging
                    // buffer is released by the next batch that finds the fence
                    // signalled.
                    std::lock_guard<std::mutex> lock(g_pending_uploads_mutex);
                    g_pending_uploads.push_back(PendingTextureUpload{upload, alloc, list, fence});
                    g_uploads_deferred.fetch_add(1, std::memory_order_relaxed);
                    upload = nullptr;
                    alloc = nullptr;
                    list = nullptr;
                    fence = nullptr;
                } else {
                    // A null event makes the wait return when the value is reached.
                    fence->SetEventOnCompletion(1, nullptr);
                }
            }
        }
    }

    if (fence) fence->Release();
    if (list) list->Release();
    if (alloc) alloc->Release();
    if (upload) upload->Release();
    device->Release();
}

// The debounce the run configured, in milliseconds:
//
//   BLACKWALL_TEXTURE_UPLOAD_DEBOUNCE_MS=<n>   streamed writes wait that long
//                                              before their texture uploads;
//                                              0 uploads every flush.
//
// The default is 0: every flush uploads what is dirty, which is the behaviour
// this path always had and what the bring-up tests hold it to. A run that
// wants the streamed-write debounce the stage decided on (~250 ms) sets the
// variable; a CPU-written video frame - one interval of writes that covers
// most of the texture's rows - uploads at once whatever the clock says. The
// decision itself is `d3d12x::PlanTextureUploadTiming`.
uint64_t TextureUploadDebounceNs() {
    static const uint64_t ns = []() {
        const char* v = std::getenv("BLACKWALL_TEXTURE_UPLOAD_DEBOUNCE_MS");
        if (!v || v[0] == 0) {
            return 0ull;
        }
        const long ms = std::strtol(v, nullptr, 10);
        if (ms <= 0) {
            return 0ull;
        }
        return static_cast<uint64_t>(ms) * 1000000ull;
    }();
    return ns;
}

uint64_t SteadyNowNs() {
    return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
}

// The share of a texture's rows the pending writes reach, the input the
// debounce reads to tell a video frame's one whole write from a stream's
// piecewise ones. Computed from a peek, so the dirty state is never consumed
// by a flush that decides to wait.
double PendingDirtyRowFraction(const GuestTextureMemory& mem, const D3D12_RESOURCE_DESC& d,
                               const std::vector<blackwall::gpu::DirtyRange>& peek) {
    uint64_t dirty_rows = 0;
    std::vector<blackwall::gpu::xg::DirtySubresource> dirty;
    std::vector<blackwall::gpu::xg::DirtySubresource> seen;
    for (const blackwall::gpu::DirtyRange& range : peek) {
        dirty.clear();
        if (!blackwall::gpu::xg::DirtySubresources(mem.layout, d.MipLevels, d.DepthOrArraySize,
                                                  range.offset, range.size, dirty)) {
            continue;
        }
        seen.insert(seen.end(), dirty.begin(), dirty.end());
    }
    // Two ranges can name the same subresource; the share is counted once over
    // the merged row boxes, the way the take path merges them, so overlapping
    // ranges cannot inflate the fraction and trigger an early upload.
    std::sort(seen.begin(), seen.end(), [](const auto& a, const auto& b) {
        return a.mip != b.mip ? a.mip < b.mip : a.slice < b.slice;
    });
    size_t write = 0;
    for (size_t read = 0; read < seen.size(); ++read) {
        if (write != 0 && seen[write - 1].mip == seen[read].mip &&
            seen[write - 1].slice == seen[read].slice) {
            auto& last = seen[write - 1];
            const uint32_t last_end = last.first_row + last.row_count;
            const uint32_t this_end = seen[read].first_row + seen[read].row_count;
            last.first_row = std::min(last.first_row, seen[read].first_row);
            last.row_count = std::max(last_end, this_end) - last.first_row;
        } else {
            seen[write++] = seen[read];
        }
    }
    seen.resize(write);
    for (const auto& entry : seen) {
        dirty_rows += entry.row_count;
    }
    uint64_t whole_rows = 0;
    const XG_PLANE_LAYOUT& plane = mem.layout.Plane[0];
    for (uint32_t mip = 0; mip < d.MipLevels; ++mip) {
        if (mip < std::size(plane.MipLayout)) {
            whole_rows += static_cast<uint64_t>(plane.MipLayout[mip].HeightElements) *
                          d.DepthOrArraySize;
        }
    }
    if (whole_rows == 0) {
        return 0.0;
    }
    return static_cast<double>(dirty_rows) / static_cast<double>(whole_rows);
}

// Uploads every guest-memory texture the title has written to since the last call.
void FlushGuestTextureWrites(ID3D12CommandQueue* queue) {
    if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    const bool detile = TextureDetilingEnabled();
    // F71: the placement mutex is held only while the dirty state is read and
    // the batch described; the detile itself runs outside it, on the staging
    // copy the batch builds.
    std::vector<GuestTextureUpload> uploads;
    {
        std::lock_guard<std::mutex> lock(g_guest_textures_mutex);
        if (g_guest_textures.empty()) return;
        const uint64_t now_ns = SteadyNowNs();
        const uint64_t debounce_ns = TextureUploadDebounceNs();
        std::vector<blackwall::gpu::DirtyRange> peek;
        std::vector<blackwall::gpu::DirtyRange> ranges;
        std::vector<blackwall::gpu::xg::DirtySubresource> dirty;
        for (XboxD3D12ResourceProxy* tex : g_guest_textures) {
            GuestTextureMemory& mem = *tex->guest_memory;
            if (!mem.watch) {
                continue;
            }
            // A run turns the detile off to show that it is the copy, and not
            // the host texture's own creation, that puts the console's bytes
            // in front of a shader. The watch is still consumed, so the pages
            // are not reported twice.
            if (!detile) {
                std::vector<blackwall::gpu::DirtyRange> discard;
                mem.watch->TakeDirtyRanges(discard);
                g_texture_pending_since.erase(tex);
                continue;
            }
            // Peek before anything is consumed: a texture the debounce is
            // still waiting out keeps its dirty state whole, and the take
            // below sees every write of the interval it finally uploads.
            peek.clear();
            if (!mem.watch->PeekDirtyRanges(peek).ok() || peek.empty()) {
                g_texture_pending_since.erase(tex);
                continue;
            }
            uint64_t& pending_since = g_texture_pending_since[tex];
            if (pending_since == 0) {
                pending_since = now_ns;
            }
            const D3D12_RESOURCE_DESC d = tex->pc_res->GetDesc();
            blackwall::gpu::d3d12x::TextureUploadTimingRequest timing_request;
            timing_request.pending_ns = now_ns - pending_since;
            timing_request.dirty_row_fraction = PendingDirtyRowFraction(mem, d, peek);
            timing_request.debounce_ns = debounce_ns;
            if (blackwall::gpu::d3d12x::PlanTextureUploadTiming(timing_request) !=
                blackwall::gpu::d3d12x::TextureUploadTiming::UploadNow) {
                continue;
            }
            // The take resets the watch and re-arms it atomically with the
            // read, so a write that lands while the staging copy is built is
            // already owned by the next take and is never missed.
            ranges.clear();
            if (!mem.watch->TakeDirtyRanges(ranges).ok() || ranges.empty()) {
                g_texture_pending_since[tex] = 0;
                continue;
            }
            g_texture_pending_since[tex] = 0;
            // Only the subresources, and inside them only the rows, the title
            // wrote to: the bytes the range does not reach may hold data that
            // arrived through command-list copies, so copying them would put
            // the console memory's older bytes over the host texture's newer
            // ones.
            dirty.clear();
            for (const blackwall::gpu::DirtyRange& range : ranges) {
                if (!blackwall::gpu::xg::DirtySubresources(mem.layout, d.MipLevels,
                                                          d.DepthOrArraySize,
                                                          range.offset, range.size, dirty)) {
                    dirty.clear();
                    break;
                }
            }
            if (dirty.empty()) continue;
            // Two ranges of the same texture can name the same subresource;
            // the copy is planned per subresource, so the wider row box wins.
            std::sort(dirty.begin(), dirty.end(), [](const auto& a, const auto& b) {
                return a.mip != b.mip ? a.mip < b.mip : a.slice < b.slice;
            });
            std::vector<blackwall::gpu::xg::DirtySubresource> merged;
            merged.reserve(dirty.size());
            for (const auto& entry : dirty) {
                if (!merged.empty() && merged.back().mip == entry.mip &&
                    merged.back().slice == entry.slice) {
                    auto& last = merged.back();
                    const uint32_t last_end = last.first_row + last.row_count;
                    const uint32_t this_end = entry.first_row + entry.row_count;
                    const uint32_t new_first = std::min(last.first_row, entry.first_row);
                    const uint32_t new_end = std::max(last_end, this_end);
                    const uint64_t tile_first = std::min(last.first_tile, entry.first_tile);
                    const uint64_t tile_end =
                        std::max(last.first_tile + last.tile_count,
                                 entry.first_tile + entry.tile_count);
                    last.first_row = new_first;
                    last.row_count = new_end - new_first;
                    last.first_tile = tile_first;
                    last.tile_count = tile_end - tile_first;
                    continue;
                }
                merged.push_back(entry);
            }
            GuestTextureUpload u;
            u.tex = tex;
            u.dirty = std::move(merged);
            u.pinned_memory = &mem;
            PinGuestTextureMemory(&mem);
            uploads.push_back(std::move(u));
        }
    }
    // The pins guard the memory against a release that lands mid-batch, and
    // are dropped however this call leaves.
    struct PinsGuard {
        std::vector<GuestTextureUpload>* uploads;
        ~PinsGuard() {
            for (GuestTextureUpload& u : *uploads) {
                UnpinGuestTextureMemory(u.pinned_memory);
                u.pinned_memory = nullptr;
            }
        }
    } pins_guard{&uploads};
    UploadGuestTextureBatch(queue, uploads);
    if (TraceEnabled() && !uploads.empty()) {
        std::cerr << "[Blackwall][d3d12_xs] uploaded " << uploads.size()
                  << " guest texture(s) in one batch\n";
    }
}
#endif

#if defined(_WIN32)
// ---------------------------------------------------------------------------
// Reserved (sparsely backed) resources and their tile mappings (D2)
// ---------------------------------------------------------------------------
// A reserved resource is created with no memory behind it: the title maps its
// tiles onto tiles of a tile pool, and a tile nothing is mapped to reads as
// zeroes and refuses a write. The host keeps that mapping for the resource, so
// what the runner keeps is the bookkeeping that says which tile of a resource is
// backed and by which tile of the pool. That is what turns a range naming a tile
// the pool does not have into a refusal here, next to the title's call, instead
// of a device-removed error a frame later.

std::atomic<uint64_t> g_tile_mappings{0};
std::atomic<uint64_t> g_tile_mapping_refusals{0};
std::atomic<uint64_t> g_tiles_mapped{0};
std::atomic<uint64_t> g_tiles_unmapped{0};
std::atomic<uint64_t> g_tile_copies{0};
std::atomic<uint64_t> g_tile_copy_refusals{0};
std::mutex g_tiled_mutex;
size_t g_tiled_resources = 0;

struct GuestTiledResource {
    // The tiles of each subresource, in the shape the device reports for them.
    std::vector<blackwall::gpu::xg::SubresourceTiling> tiling;
    // One entry per tile of the resource, in the resource's own tile order: zero
    // for a tile nothing is backed by, otherwise the pool tile plus one, so that
    // a pool tile of zero is still a mapped tile.
    std::vector<uint32_t> mapping;
    uint32_t mapped = 0;
};

// What one region of a mapping call does to the tiles it names.
enum class TileAction : uint32_t {
    kMap = 0,    // each tile is backed by the next tile of the pool
    kUnmap = 1,  // the tiles are backed by nothing
    kKeep = 2,   // the tiles keep the mapping they have
};

struct TileMappedRegion {
    blackwall::gpu::xg::TileRegion region;
    TileAction action = TileAction::kMap;
    uint64_t pool_tile = 0;  // the first pool tile, for `kMap`
    uint32_t step = 1;       // 1 for a run of pool tiles, 0 for one reused tile
};

// The host's tiling of a resource, read from the device that owns it. A tile is
// the device's own unit, so the mapping a title declares is a statement about
// these tiles and not about the console layout's 4 KB blocks.
bool ReadResourceTiling(ID3D12Resource* res,
                        std::vector<blackwall::gpu::xg::SubresourceTiling>& out) {
    out.clear();
    if (!res) return false;
    ID3D12Device* device = nullptr;
    if (FAILED(res->GetDevice(IID_PPV_ARGS(&device))) || !device) return false;
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    UINT subresources = static_cast<UINT>(d.MipLevels) * d.DepthOrArraySize;
    if (subresources == 0) {
        device->Release();
        return false;
    }
    UINT total_tiles = 0;
    D3D12_PACKED_MIP_INFO packed = {};
    std::vector<D3D12_SUBRESOURCE_TILING> tilings(subresources);
    device->GetResourceTiling(res, &total_tiles, &packed, nullptr, &subresources, 0, tilings.data());
    device->Release();
    if (subresources == 0) return false;
    out.resize(subresources);
    for (UINT i = 0; i < subresources; ++i) {
        out[i].tiles_wide = std::max<uint32_t>(1, tilings[i].WidthInTiles);
        out[i].tiles_high = std::max<uint32_t>(1, tilings[i].HeightInTiles);
        // A subresource in the packed mip tail reports no tile of its own, which
        // is what makes a region naming it a refusal rather than a guess.
        out[i].tiles = tilings[i].WidthInTiles * tilings[i].HeightInTiles *
                       std::max<uint32_t>(1, tilings[i].DepthInTiles);
    }
    return true;
}

void ReleaseTiledResource(XboxD3D12ResourceProxy* obj) {
    if (!obj || !obj->tiled) return;
    std::lock_guard<std::mutex> lock(g_tiled_mutex);
    delete obj->tiled;
    obj->tiled = nullptr;
    if (g_tiled_resources != 0) --g_tiled_resources;
}

// Registers a reserved resource's tile mapping when the title creates it. A
// resource whose tiling the device does not report is left untracked: the host
// still refuses a bad mapping, the runner just cannot say so first.
void AttachTiledResource(XboxD3D12ResourceProxy* obj) {
    if (!obj || !obj->pc_res) return;
    auto info = std::make_unique<GuestTiledResource>();
    if (!ReadResourceTiling(obj->pc_res, info->tiling)) return;
    uint64_t total = 0;
    for (const auto& t : info->tiling) total += t.tiles;
    if (total == 0 || total > 0xFFFFFFFFull) return;
    info->mapping.assign(static_cast<size_t>(total), 0);
    std::lock_guard<std::mutex> lock(g_tiled_mutex);
    obj->tiled = info.release();
    ++g_tiled_resources;
}

// Applies a mapping call's regions to the resource's bookkeeping, so the tiles a
// title backed are the tiles this runner believes are backed. Nothing is changed
// unless every region is inside the resource, so a refused plan leaves the
// mapping exactly as it was.
bool ApplyTileMapping(GuestTiledResource* tiled,
                      const std::vector<TileMappedRegion>& regions) {
    if (!tiled) return false;
    for (const auto& entry : regions) {
        const auto& region = entry.region;
        if (static_cast<uint64_t>(region.first_tile) + region.tile_count >
            tiled->mapping.size()) {
            return false;
        }
        if (entry.action == TileAction::kMap && entry.step != 0 && region.tile_count > 1) {
            const uint64_t last = entry.pool_tile + static_cast<uint64_t>(entry.step) * (region.tile_count - 1);
            if (last + 1 > 0xFFFFFFFFull) return false;
        }
    }
    for (const auto& entry : regions) {
        const auto& region = entry.region;
        for (uint32_t t = 0; t < region.tile_count; ++t) {
            uint32_t& slot = tiled->mapping[region.first_tile + t];
            uint32_t next = 0;
            if (entry.action == TileAction::kMap) {
                const uint64_t pool = entry.pool_tile + static_cast<uint64_t>(entry.step) * t;
                next = static_cast<uint32_t>(pool + 1);
            } else if (entry.action == TileAction::kKeep) {
                continue;
            }
            // The counters describe what each applied mapping declared, so a
            // title that maps the same tile twice counts twice: the bookkeeping
            // says what the mapping is now, and the counters say what was asked
            // for.
            if (next != 0) {
                if (slot == 0) ++tiled->mapped;
                g_tiles_mapped.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (slot != 0 && tiled->mapped != 0) --tiled->mapped;
                g_tiles_unmapped.fetch_add(1, std::memory_order_relaxed);
            }
            slot = next;
        }
    }
    return true;
}
#endif  // _WIN32

#if defined(_WIN32)
// ---------------------------------------------------------------------------
// The CPU's copy of a buffer resource's memory (D1)
// ---------------------------------------------------------------------------
// The console's memory is one: what the title writes on the CPU is what a
// shader reads. A host buffer on a heap the CPU cannot map has no such address,
// so the runner keeps the CPU's copy of it, watches the pages the title writes
// into that copy, and copies only those to the resource before the next
// submission. A buffer a shader may write is the case where both sides touch
// the same bytes, so that is the case the copy is kept for; everything else is
// either CPU-visible already or the title's own upload.
//
// A GPU write is not reported by the host's page watch (a watched page reports
// the writes of a thread that goes through it, and a GPU write is not one), so
// the other direction is explicit: a readback copies the resource's bytes into
// a readback buffer on a private queue, waits on that queue's fence, and only
// then answers.

// The most of one buffer the runner will shadow, and the most it will shadow at
// once when the device answers no memory budget. A shadow is a second copy of
// the bytes, so an unbounded rule would double a title's memory rather than
// serve it; a buffer past either ceiling is left to the title and counted.
//
// F30 raised both: a per-buffer shadow is no longer staged in one host buffer of
// the resource's size (it is staged in chunks, see PlanChunkedShadowStaging), so
// the old 8 MiB per-buffer / 64 MiB total ceilings no longer describe what a
// shadow costs. The total is now the device's own DXGI budget where one is
// answered, and the constants below are the per-buffer bound and the fallback.
constexpr uint64_t kMaxShadowBufferBytes = 512ull << 20;
constexpr uint64_t kMaxShadowTotalBytes = 2ull << 30;

// Two dirty ranges a 4 KiB page apart are copied as one: a copy that spans a few
// untouched bytes costs less than a second copy command, and the watch reports
// whole pages in the first place.
constexpr uint64_t kShadowCoalesceBytes = blackwall::gpu::kShadowCoalesceBytes;

// The copies one submission may record for one buffer. The plan grows its gap
// rather than drop a range, so this bounds the command count only.
constexpr size_t kMaxShadowRangesPerSubmit =
    static_cast<size_t>(blackwall::gpu::kMaxShadowRangesPerSubmit);

std::atomic<uint64_t> g_shadow_bytes{0};
std::atomic<uint64_t> g_shadow_uploads{0};
std::atomic<uint64_t> g_shadow_ranges{0};
std::atomic<uint64_t> g_shadow_upload_bytes{0};
std::atomic<uint64_t> g_shadow_skips{0};
std::atomic<uint64_t> g_shadow_refusals{0};
std::atomic<uint64_t> g_shadow_readbacks{0};
std::atomic<uint64_t> g_shadow_readback_bytes{0};
// F63: the buffers the GPU_UPLOAD backing took, the ones the host refused and
// the flushes that wrote their dirty bytes straight into the mapped resource
// instead of through a staging buffer and a copy command.
std::atomic<uint64_t> g_gpu_upload_buffers{0};
std::atomic<uint64_t> g_gpu_upload_fallbacks{0};
std::atomic<uint64_t> g_gpu_upload_flushes{0};
std::atomic<uint64_t> g_gpu_upload_flush_bytes{0};
std::atomic<uint64_t> g_gpu_upload_flush_ranges{0};
std::mutex g_buffer_shadows_mutex;
std::unordered_map<uint64_t, XboxD3D12ResourceProxy*> g_buffer_shadows;

// A title or a harness can turn the per-submission copy off to tell its cost
// from its effect; the shadow of a previously created buffer is then simply
// never copied, which is what the runner did before this stage.
bool BufferShadowsEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_SHADOW_BUFFERS");
        return !(v && v[0] == '0' && v[1] == '\0');
    }();
    return enabled;
}

// F10: whether a writeback is decided by what the command lists bound where a
// shader may write, instead of copying the whole resource back every time. A run
// turns it off to compare the two paths; `BLACKWALL_UAV_WRITEBACK=0` does that.
bool UavWritebackEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_UAV_WRITEBACK");
        return !(v && v[0] == '0' && v[1] == '\0');
    }();
    return enabled;
}

// F10: whether the pages a shadow's resource changed are found by a compute pass
// instead of by copying the whole resource back. It needs a shadow of a size a
// dispatch is worth running for (see `blackwall::gpu::kDirtyDiffMinBytes`), and is
// off unless a run asks for it with `BLACKWALL_GPU_DIFF=1`.
bool GpuDirtyDiffEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_GPU_DIFF");
        if (!v || v[0] == '\0') {
            return false;
        }
        return !(v[0] == '0' && v[1] == '\0');
    }();
    return enabled;
}

// The resources the command lists bound where a shader may write, and what the
// writebacks that asked about them did. The tracker is the console's own memory
// model: a buffer nothing was pointed at cannot hold a GPU write the CPU is
// missing, so its writeback is elided.
blackwall::gpu::UavWriteTracker g_uav_writes;
std::atomic<uint64_t> g_writeback_bytes{0};
std::atomic<uint64_t> g_writeback_ranges{0};
std::atomic<uint64_t> g_writeback_elided{0};
std::atomic<uint64_t> g_writeback_elided_bytes{0};
std::atomic<uint64_t> g_gpu_diff_passes{0};
std::atomic<uint64_t> g_gpu_diff_bytes{0};
// The microseconds a writeback spent on the title's thread, so a run can read its
// cost with the writeback elided and with the diff pass doing the comparison, from
// the same `[STATS]` line that already carries the texture flush.
std::atomic<uint64_t> g_writeback_us{0};
// The descriptor tables the title has bound since the run started. A table names
// the resources a shader writes through it only inside a heap the runner holds a
// mirror of, so a run that has bound one is not one the elision can be trusted
// for: every shadow is then written back whole.
std::atomic<uint64_t> g_uav_tables_bound{0};


// ---------------------------------------------------------------------------
// F38: the pooled slab small GPU buffers come out of
// ---------------------------------------------------------------------------
// A shadow's staging buffer is a committed upload resource of its own, and so is
// the packed buffer a readback stages through - one committed resource per
// buffer, however small the buffer is. Those are the transient small allocations
// the pool exists for: one committed slab is carved into blocks, and a block is
// the staging a submission copies through. The pool is off by default because it
// changes nothing a title can observe until a run says so; `BLACKWALL_VRAM_SLABS`
// is that statement.
bool VramSlabsEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_VRAM_SLABS");
        if (!v || v[0] == 0) {
            return false;
        }
        return !(v[0] == '0' && v[1] == 0);
    }();
    return enabled;
}

struct PooledStagingSlab {
    ID3D12Resource* resource = nullptr;
    void* mapped = nullptr;
    uint64_t bytes = 0;
};

struct VramSlabArena {
    std::mutex mutex;
    blackwall::gpu::VramSlabPool pool;
    // One committed upload resource per slab slot the pool made. The slot index a
    // block names is stable for the pool's life, so this vector is indexed by it.
    std::vector<PooledStagingSlab> slabs;

};

// Deliberately never destroyed: a slab's ID3D12Resource belongs to a device the
// title made, and the device is gone by the time a static object's destructor
// would run. Releasing it then is a use of a destroyed device, which the debug
// layer reports as the run ending in a fail-fast rather than as a leak.
VramSlabArena& SharedVramSlabs() {
    static VramSlabArena* arena = new VramSlabArena();
    return *arena;
}

// Makes the committed upload resource a slab slot stands for, and answers false
// when the host refused it. The slab is the pool's own four mebibytes, mapped
// once, and a block of it is an offset into this resource.
bool EnsureVramSlabLocked(ID3D12Device* device, size_t slot) {
    while (SharedVramSlabs().slabs.size() <= slot) {
        PooledStagingSlab slab;
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = blackwall::gpu::kVramSlabBytes;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(&slab.resource)))) {
            return false;
        }
        D3D12_RANGE no_read = {0, 0};
        if (FAILED(slab.resource->Map(0, &no_read, &slab.mapped)) || !slab.mapped) {
            slab.resource->Release();
            return false;
        }
        slab.bytes = blackwall::gpu::kVramSlabBytes;
        SharedVramSlabs().slabs.push_back(slab);
    }
    return true;
}

// The staging bytes a shadow copies through, and the pool block they are. A
// buffer that fits the pool takes a block and copies through the slab; the
// staging a shadow needs past the largest class is the committed resource it
// always was.
struct PooledStaging {
    ID3D12Resource* resource = nullptr;
    uint64_t offset = 0;
    blackwall::gpu::VramSlabBlock block;
};

struct GuestBufferShadow {
    // The CPU's copy of the resource's bytes, watched page by page.
    blackwall::gpu::WriteWatch watch;
    XboxD3D12ResourceProxy* owner = nullptr;
    // The device the resource lives on; the resource holds it, so it outlives
    // this record and needs no reference of its own.
    ID3D12Device* device = nullptr;
    uint64_t guest_va = 0;
    uint64_t size = 0;
    // The staging buffer a submission copies from, and the fence that says when
    // the GPU has finished reading it. F30: the staging buffer is bounded by
    // `blackwall::gpu::kShadowStagingChunkBytes` whatever the shadow's size is,
    // and a submission that has more to copy than that stages it in passes.
    ID3D12Resource* upload = nullptr;
    uint64_t upload_bytes = 0;
    // F38: the pool block this shadow's staging is, when it came from the pool.
    // `upload_offset` is where the staging begins inside the slab resource.
    bool upload_pooled = false;
    uint64_t upload_offset = 0;
    blackwall::gpu::VramSlabBlock upload_block;
    ID3D12Fence* upload_fence = nullptr;
    UINT64 upload_value = 0;
    // F30: when the title last touched the buffer, which is what orders the
    // eviction: the shadow dropped for room is the least recently used one.
    uint64_t last_used = 0;
    // The buffer a readback lands in, on its own copy queue.
    ID3D12Resource* readback = nullptr;
    ID3D12CommandQueue* readback_queue = nullptr;
    ID3D12CommandAllocator* readback_alloc = nullptr;
    ID3D12GraphicsCommandList* readback_list = nullptr;
    ID3D12Fence* readback_fence = nullptr;
    UINT64 readback_value = 0;
    // The readback list has been closed once, so it can be reset.
    bool readback_recorded = false;
    // F10: the pass that finds the pages a shader changed, built on the first
    // writeback that needs it and kept for the life of the shadow. Its snapshot is
    // the resource's bytes as of the last pass, so a pass reports exactly the
    // pages that changed after it.
    std::unique_ptr<blackwall::gpu::GpuPageDiffer> differ;
    // F38: whether this shadow's guest address range is in the process-wide
    // 40-bit GPU address directory, so it is dropped exactly once.
    bool in_gpu_va_directory = false;
    // F55: snapshot of CPU copy for async relay diff during readback.
    blackwall::gpu::UavReadbackSnapshot relay_snapshot;
    // F55: whether the relay snapshot is valid for the current frame.
    bool relay_snapshot_valid = false;
    // F63: the resource is on a GPU_UPLOAD heap and `gpu_map` is its persistent
    // mapping, held for the shadow's life. The flush writes the dirty bytes
    // straight into it and records no copy; the staging buffer, its fence and
    // the chunked passes the DEFAULT path needs do not exist for this shadow.
    bool gpu_upload = false;
    void* gpu_map = nullptr;
};
// ---------------------------------------------------------------------------
// F38: the 40-bit GPU address directory the shim keeps for its shadows
// ---------------------------------------------------------------------------
// A raw GPU address a command buffer carries names bytes, not a resource, and
// the runner has to find the CPU's copy of those bytes. `ShadowBuffers` answers
// that by scanning the shadows it holds, which is linear in the buffers a title
// has; the directory answers it from the address's own page index. Both are
// registered: the scan is what a title with one buffer pays, and the directory is
// what a title with thousands pays. The directory stores the host address of the
// copy page, because that is what the shim already holds for a shadow.
blackwall::XMemGpuVaPageDirectory g_gpu_va_directory;

// The shadow whose copy begins at a page the directory answers with. A copy's
// bytes start at the shadow's own watch allocation, so the page handle is the
// host address of that allocation and one probe names the shadow that owns it -
// which is what turns a raw address into the buffer it falls in without a scan.
// The map is guarded by `g_buffer_shadows_mutex`, the lock a shadow's whole
// lifecycle already runs under: two locks would mean an order, and the release
// path reaches this one from inside the other. The two helpers below are called
// with that lock held, which is why they take none of their own.
std::unordered_map<uint64_t, GuestBufferShadow*> g_gpu_va_owners;
// F55: Async relay context for GPU-to-CPU UAV readbacks.
struct AsyncRelayContext {
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    std::queue<std::function<void()>> work_queue;
    std::atomic<bool> running{true};
    AsyncRelayContext() {
        thread = std::thread([this]() {
            while (running.load()) {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    cv.wait(lock, [this] { return !work_queue.empty() || !running.load(); });
                    if (!running.load() && work_queue.empty()) break;
                    if (work_queue.empty()) continue;
                    task = std::move(work_queue.front());
                    work_queue.pop();
                }
                if (task) task();
            }
        });
    }
    ~AsyncRelayContext() {
        running.store(false);
        cv.notify_all();
        if (thread.joinable()) thread.join();
    }
    void Enqueue(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            work_queue.push(std::move(task));
        }
        cv.notify_one();
    }
};

std::unique_ptr<AsyncRelayContext> g_async_relay;

void EnsureAsyncRelay() {
    if (!g_async_relay) {
        g_async_relay = std::make_unique<AsyncRelayContext>();
    }
}

// The directory's page handle for a host address: the address of the 64 KiB page
// the bytes live in, which is what `Resolve` hands back for a run.
blackwall::XMemCopyPage CopyPageOf(const void* host_address) {
    return static_cast<blackwall::XMemCopyPage>(reinterpret_cast<uintptr_t>(host_address)) >>
           blackwall::kXMemGpuVaPageShift;
}

// Registers a shadow's guest address range in the directory under its host copy.
// A range the directory refuses (one that leaves the 40-bit space, which a
// shadow's own size can put it on the edge of) is left out and the shadow relies
// on the scan, exactly as it did before this stage.
void RegisterShadowInGpuVaDirectory(GuestBufferShadow* shadow) {
    if (!shadow || shadow->guest_va == 0 || shadow->size == 0 || !shadow->watch.base()) {
        return;
    }
    const auto status = g_gpu_va_directory.Map(
        shadow->guest_va, shadow->size, CopyPageOf(shadow->watch.base()));
    if (!status.ok()) {
        return;
    }
    g_gpu_va_owners[CopyPageOf(shadow->watch.base())] = shadow;
    shadow->in_gpu_va_directory = true;
}

void ForgetShadowInGpuVaDirectory(GuestBufferShadow* shadow) {
    if (!shadow || !shadow->in_gpu_va_directory) {
        return;
    }
    g_gpu_va_directory.Unmap(shadow->guest_va, shadow->size);
    auto it = g_gpu_va_owners.find(CopyPageOf(shadow->watch.base()));
    if (it != g_gpu_va_owners.end() && it->second == shadow) {
        g_gpu_va_owners.erase(it);
    }
    shadow->in_gpu_va_directory = false;
}

// ---------------------------------------------------------------------------
// F76: the GPU fault-logging UAV (u253) and the speculative page preparation
// ---------------------------------------------------------------------------
//
// The directory (t254) answers the raw addresses something already mapped. A
// translated shader that dereferences a raw 64-bit GPU pointer through a page
// nothing mapped would end the frame at the host's own page fault, so the
// console's runtime reserves u253 beside t254: the shader writes the faulting
// virtual page address into it, and the host reads it back once a frame, maps
// what it learned into the directory and counts what happened.
//
// Until a shader path emits raw 64-bit dereferences of its own, the writes the
// shim makes into u253 stand in for the shader's: the pre-dispatch speculative
// scan names the addresses a dispatch or a draw would dereference, and a
// candidate nothing holds is recorded as the fault that access would take.
// The whole stage is class B behind `BLACKWALL_GPUVA_FAULTS` (off by default):
// with the switch off the directory, the shadows and every binding behave
// exactly as they did before it.
blackwall::XMemGpuVaFaultBuffer g_gpu_va_faults;
std::atomic<uint64_t> g_gpuva_frames_drained{0};
std::atomic<uint64_t> g_gpuva_backfill_mapped{0};
std::atomic<uint64_t> g_gpuva_backfill_unresolved{0};
std::atomic<uint64_t> g_gpuva_backfill_hits{0};
std::atomic<uint64_t> g_gpuva_spec_candidates{0};
std::atomic<uint64_t> g_gpuva_spec_hits{0};
std::atomic<uint64_t> g_gpuva_spec_preps{0};
std::atomic<uint64_t> g_gpuva_spec_faults{0};

bool GpuVaFaultsEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_GPUVA_FAULTS");
        return v && v[0] == '1';
    }();
    return enabled;
}

// The owner of a raw address, as the copy page its bytes live in. Called with
// `g_buffer_shadows_mutex` held, like the two F38 helpers above: the scan is
// the fallback the directory's own answer leaves for a shadow whose range the
// directory refused, and the page of the copy the faulting address names is
// the shadow's first frame moved by the pages between them.
blackwall::XMemCopyPage GpuVaOwnerCopyPageLocked(uint64_t va) {
    for (const auto& entry : g_buffer_shadows) {
        XboxD3D12ResourceProxy* owner = entry.second;
        GuestBufferShadow* shadow = owner ? owner->buffer_shadow : nullptr;
        if (!shadow || shadow->guest_va == 0 || !shadow->watch.base()) {
            continue;
        }
        if (va < shadow->guest_va || va >= shadow->guest_va + shadow->size) {
            continue;
        }
        uint64_t fault_page = 0;
        uint64_t base_page = 0;
        if (!blackwall::XMemGpuVaPageDirectory::PageIndexOf(va, fault_page) ||
            !blackwall::XMemGpuVaPageDirectory::PageIndexOf(shadow->guest_va, base_page)) {
            continue;
        }
        return CopyPageOf(shadow->watch.base()) + (fault_page - base_page);
    }
    return blackwall::kXMemInvalidCopyPage;
}

// One candidate address, decided: the portable rule asks the directory first,
// maps the page from the owner when it can, and reports what happened. A
// candidate nothing holds is the fault the translated shader would take, and
// that is what goes into u253.
void SpeculativelyPrepareGpuVaCandidate(uint64_t va) {
    blackwall::XMemGpuVaCopyPageResolver resolver = [](uint64_t address) {
        std::lock_guard<std::mutex> lock(g_buffer_shadows_mutex);
        return GpuVaOwnerCopyPageLocked(address);
    };
    const blackwall::XMemGpuVaPrep prep =
        blackwall::SpeculativelyPrepareGpuVaPage(g_gpu_va_directory, va, resolver);
    switch (prep) {
        case blackwall::XMemGpuVaPrep::AlreadyMapped:
            g_gpuva_spec_hits.fetch_add(1, std::memory_order_relaxed);
            break;
        case blackwall::XMemGpuVaPrep::Mapped:
            g_gpuva_spec_preps.fetch_add(1, std::memory_order_relaxed);
            break;
        case blackwall::XMemGpuVaPrep::Unowned:
            g_gpuva_spec_faults.fetch_add(1, std::memory_order_relaxed);
            g_gpu_va_faults.Record(va);
            break;
        case blackwall::XMemGpuVaPrep::NotGpuVa:
            break;
    }
}

// The per-frame half: the fault buffer is read back, every page it names is
// mapped back into the directory from the shadow that owns it, and the counts
// are logged for bring-up - the first frame that faults and every thousandth
// after it, so a run shows the diagnosis without printing one line per frame.
void DrainGpuVaFaultsForFrame() {
    if (!GpuVaFaultsEnabled()) {
        return;
    }
    blackwall::XMemGpuVaCopyPageResolver resolver = [](uint64_t address) {
        std::lock_guard<std::mutex> lock(g_buffer_shadows_mutex);
        return GpuVaOwnerCopyPageLocked(address);
    };
    const blackwall::XMemGpuVaBackfillReport report =
        blackwall::BackfillGpuVaFaultPages(g_gpu_va_directory, g_gpu_va_faults, resolver);
    if (report.pages == 0) {
        return;
    }
    g_gpuva_frames_drained.fetch_add(1, std::memory_order_relaxed);
    g_gpuva_backfill_hits.fetch_add(report.already_mapped, std::memory_order_relaxed);
    g_gpuva_backfill_mapped.fetch_add(report.mapped, std::memory_order_relaxed);
    g_gpuva_backfill_unresolved.fetch_add(report.unresolved, std::memory_order_relaxed);
    static std::atomic<uint64_t> logged{0};
    const uint64_t n = logged.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 1000) == 0 || TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] gpu va fault buffer (u253): frame " << n << " drained "
                  << report.pages << " pages, " << report.already_mapped << " already mapped, "
                  << report.mapped << " backfilled, " << report.unresolved << " unresolved\n";
    }
}

// ---------------------------------------------------------------------------
// F30: the shadow pool's budget, its eviction order and the non-UAV buffers
// ---------------------------------------------------------------------------
// A shadow is a second copy of a title's bytes, so the pool may only hold what
// the device can spare. Before this stage the pool's size was the constant
// `kMaxShadowTotalBytes` and a buffer past it was refused outright; now the
// pool is held to a share of the device's own DXGI budget
// (`blackwall::gpu::DecideShadowResidency`) and the least recently used shadow
// is dropped to make room for a new one.

std::atomic<uint64_t> g_shadow_clock{0};
std::atomic<uint64_t> g_shadow_evictions{0};
std::atomic<uint64_t> g_shadow_evicted_bytes{0};

// Whether a buffer is one the CPU's copy is kept for because no shader may
// write it. A buffer a shader may write is shadowed when it is created (the D1
// rule); a DEFAULT buffer no shader writes is shadowed the first time the title
// maps it, because that is when the CPU's view of it is first needed.
bool NonUavShadow(const D3D12_RESOURCE_DESC& desc) {
    return (static_cast<uint32_t>(desc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0u;
}

// Whether a buffer's shadow is one the CPU asked for by mapping it. The rule is
// the same for both: a buffer on a heap the CPU cannot map, whose bytes the CPU
// touches, keeps a copy.
bool ShadowDefaultBuffer(const D3D12_RESOURCE_DESC& desc) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc.Width != 0;
}

// The device's own memory budget, cached because a shadow is admitted many times
// a frame and the query costs a call into DXGI. Zero means the device did not
// answer one, and the pool then falls back to its own constant ceiling.
uint64_t QueryShadowBudgetBytes(ID3D12Device* device) {
    static std::mutex cache_mutex;
    static std::unordered_map<ID3D12Device*, uint64_t> cache;
    if (!device) {
        return 0;
    }
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        auto it = cache.find(device);
        if (it != cache.end()) {
            return it->second;
        }
    }
    uint64_t budget = 0;
    IDXGIDevice* dxgi_device = nullptr;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) && dxgi_device) {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgi_device->GetAdapter(&adapter)) && adapter) {
            IDXGIAdapter3* adapter3 = nullptr;
            if (SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&adapter3))) && adapter3) {
                DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(
                        0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                    budget = static_cast<uint64_t>(info.Budget);
                }
                adapter3->Release();
            }
            adapter->Release();
        }
        dxgi_device->Release();
    }
    std::lock_guard<std::mutex> lock(cache_mutex);
    cache[device] = budget;
    return budget;
}

// Drops one shadow. The caller holds `g_buffer_shadows_mutex`, so this is the
// body of ReleaseBufferShadow and the step the pool's eviction takes.
void ReleaseBufferShadowLocked(XboxD3D12ResourceProxy* obj);

// The least recently used shadow other than `keep`, or null when there is none.
XboxD3D12ResourceProxy* OldestShadowLocked(XboxD3D12ResourceProxy* keep) {
    XboxD3D12ResourceProxy* oldest = nullptr;
    uint64_t oldest_used = 0;
    for (const auto& entry : g_buffer_shadows) {
        XboxD3D12ResourceProxy* owner = entry.second;
        GuestBufferShadow* shadow = owner ? owner->buffer_shadow : nullptr;
        if (!owner || !shadow || owner == keep) {
            continue;
        }
        if (!oldest || shadow->last_used < oldest_used) {
            oldest = owner;
            oldest_used = shadow->last_used;
        }
    }
    return oldest;
}

// ---------------------------------------------------------------------------
// F63: the GPU_UPLOAD backing for shadowed buffers
// ---------------------------------------------------------------------------
// A host whose D3D12 serves a `D3D12_HEAP_TYPE_GPU_UPLOAD` resource - CPU-
// visible VRAM over Resizable BAR on a discrete board, plain L0 on an
// integrated one - can hold a shadowed buffer's resource in memory the CPU
// writes directly. The resource is then the last stop of the upload: the flush
// writes the dirty bytes into the persistent mapping, and no staging buffer,
// staging fence, chunked pass or copy command is recorded. The device's own
// answer decides, the run opts out with `BLACKWALL_GPU_UPLOAD=0`, and a host
// that refuses the resource at creation time falls back to the DEFAULT heap it
// would have had, which is the path every earlier stage took.

// Whether the device answers D3D12_OPTIONS16::GPUUploadHeapSupported. Asked
// once per device and cached, the way the shadow budget is: the query is not
// free and the answer does not change under a live device.
bool DeviceGpuUploadHeapSupported(ID3D12Device* device) {
    static std::mutex cache_mutex;
    static std::unordered_map<ID3D12Device*, bool> cache;
    if (!device) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        auto it = cache.find(device);
        if (it != cache.end()) {
            return it->second;
        }
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 options16 = {};
    const bool supported =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &options16,
                                              sizeof(options16))) &&
        options16.GPUUploadHeapSupported;
    std::lock_guard<std::mutex> lock(cache_mutex);
    cache[device] = supported;
    return supported;
}

// The heap properties a buffer the title just asked for is created with. The
// caller hands over the request after its own sanitization, so `sanitized` is
// the heap the resource would have had; the answer is that heap, or the GPU
// upload heap when the buffer takes the backing. `switched` says which, so the
// caller can fall back to `sanitized` when the host refuses.
//
// The rules, in the order they are checked:
//  * the request is a buffer on a DEFAULT heap. Textures stay where they were;
//    a UPLOAD or READBACK request has its own semantics the backing would
//    change rather than shortcut;
//  * the run has not opted out with `BLACKWALL_GPU_UPLOAD=0`, the device
//    answered the OPTIONS16 question and answered yes;
//  * the buffer is one the runner shadows for the CPU-to-GPU direction only:
//    a buffer a shader may write keeps its DEFAULT heap, because its writeback
//    reads the resource back while the CPU may be writing it, which the
//    staging path keeps ordered and a direct map would not. The same rule
//    keeps the flags a GPU_UPLOAD heap cannot serve - simultaneous access -
//    out of the path.
//  * the size fits `kGpuUploadMaxBufferBytes`, the ceiling a shadow is held to
//    anyway.
D3D12_HEAP_PROPERTIES BufferCreationHeap(ID3D12Device* device,
                                         const D3D12_HEAP_PROPERTIES& sanitized,
                                         const D3D12_RESOURCE_DESC& desc,
                                         bool& switched) {
    switched = false;
    if (!device || desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        sanitized.Type != D3D12_HEAP_TYPE_DEFAULT) {
        return sanitized;
    }
    if ((static_cast<uint32_t>(desc.Flags) &
         (D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
          D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) != 0u) {
        return sanitized;
    }
    if (blackwall::gpu::DecideGpuUploadBacking(
            /*probed=*/true, DeviceGpuUploadHeapSupported(device),
            blackwall::gpu::GpuUploadBackingEnabled(),
            static_cast<uint64_t>(desc.Width)) !=
        blackwall::gpu::GpuUploadBackingDecision::kUse) {
        return sanitized;
    }
    D3D12_HEAP_PROPERTIES gpu_upload = sanitized;
    gpu_upload.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
    switched = true;
    return gpu_upload;
}

// Registers the CPU's copy of a buffer the title just created, when the buffer
// is one both sides touch and it fits under the runner's ceilings. A buffer that
// is refused is left exactly as it was: no Map, no copy, nothing to clean up.
// `force` is the Map path's rule: the CPU is about to write the buffer, so the
// copy is made whatever a shader may do with it. A buffer that is not forced is
// shadowed only when a shader may write it, which is the D1 rule.
void AttachBufferShadow(XboxD3D12ResourceProxy* obj,
                        ID3D12Device* device,
                        D3D12_HEAP_TYPE heap_type,
                        const D3D12_RESOURCE_DESC& desc,
                        bool force = false) {
    if (!obj || !obj->pc_res || !device || !BufferShadowsEnabled()) {
        return;
    }
    if (!ShadowDefaultBuffer(desc)) {
        return;
    }
    // A heap the CPU can map is already one memory: the title writes the bytes
    // the GPU reads, so a second copy would only be a copy of itself. The one
    // exception is the GPU_UPLOAD backing: the resource there is CPU-visible
    // VRAM, but the title's writes still land in the watched copy the Map path
    // hands out, and the shadow is what carries them into the mapping.
    if (heap_type != D3D12_HEAP_TYPE_DEFAULT && heap_type != D3D12_HEAP_TYPE_GPU_UPLOAD) {
        return;
    }
    // A buffer no shader writes is shadowed on the Map call, not here: nothing
    // else says the CPU intends to touch it.
    if (!force && NonUavShadow(desc)) {
        return;
    }
    const uint64_t va = static_cast<uint64_t>(obj->pc_res->GetGPUVirtualAddress());
    const uint64_t size = static_cast<uint64_t>(desc.Width);
    if (va == 0 || size == 0) {
        return;
    }
    if (size > kMaxShadowBufferBytes) {
        g_shadow_refusals.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::lock_guard<std::mutex> lock(g_buffer_shadows_mutex);
    if (g_buffer_shadows.find(va) != g_buffer_shadows.end()) {
        return;
    }
    // F30: the pool is held to a share of the device's budget, and the least
    // recently used shadows make room for the one being admitted.
    const uint64_t budget = QueryShadowBudgetBytes(device);
    blackwall::gpu::ShadowResidencyDecision decision = blackwall::gpu::DecideShadowResidency(
        budget, g_shadow_bytes.load(std::memory_order_relaxed), size, kMaxShadowTotalBytes);
    while (decision.admit && decision.evict_bytes != 0) {
        XboxD3D12ResourceProxy* victim = OldestShadowLocked(obj);
        if (!victim) {
            break;
        }
        ReleaseBufferShadowLocked(victim);
        decision = blackwall::gpu::DecideShadowResidency(
            budget, g_shadow_bytes.load(std::memory_order_relaxed), size, kMaxShadowTotalBytes);
    }
    if (!decision.admit) {
        g_shadow_refusals.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto shadow = std::make_unique<GuestBufferShadow>();
    if (!shadow->watch.Allocate(static_cast<size_t>(size)).ok()) {
        g_shadow_refusals.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // F63: a GPU_UPLOAD-backed resource is mapped once, here, and the mapping
    // is held for the shadow's life the way an upload buffer's is. A host that
    // refuses the map leaves the shadow refused too: without the mapping there
    // is nothing the flush could write into, and the resource would then sit
    // in VRAM with a copy nothing carries into it.
    if (obj->gpu_upload_backed) {
        const D3D12_RANGE no_read{0, 0};
        void* gpu_map = nullptr;
        if (FAILED(obj->pc_res->Map(0, &no_read, &gpu_map)) || !gpu_map) {
            g_shadow_refusals.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        shadow->gpu_upload = true;
        shadow->gpu_map = gpu_map;
    }
    shadow->owner = obj;
    shadow->device = device;
    shadow->guest_va = va;
    shadow->size = size;
    shadow->last_used = g_shadow_clock.fetch_add(1, std::memory_order_relaxed) + 1;
    obj->buffer_shadow = shadow.release();
    g_buffer_shadows[va] = obj;
    // F38: the shadow's guest range is now one the directory can answer for, so a
    // raw address in it resolves without the scan.
    RegisterShadowInGpuVaDirectory(obj->buffer_shadow);
    // F10: a fresh shadow has nothing a shader wrote before it existed.
    g_uav_writes.Forget(va);
    g_shadow_bytes.fetch_add(size, std::memory_order_relaxed);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] shadow of buffer va=0x" << std::hex << va << std::dec
                  << " size=" << size << " non_uav=" << (NonUavShadow(desc) ? "yes" : "no")
                  << " budget=" << budget << "\n";
    }
}

// F30: the copy a mapped DEFAULT buffer needs, made on the Map call. A buffer
// that already has one keeps it; a buffer the pool refuses answers false, and
// Map then reports the refusal instead of handing out a pointer nothing copies.
bool EnsureBufferShadow(XboxD3D12ResourceProxy* obj) {
    if (!obj) {
        return false;
    }
    if (obj->buffer_shadow) {
        obj->buffer_shadow->last_used = g_shadow_clock.fetch_add(1, std::memory_order_relaxed) + 1;
        return true;
    }
    if (!obj->pc_res || (obj->cpu_mappable && !obj->gpu_upload_backed)) {
        return false;
    }
    ID3D12Device* device = nullptr;
    if (FAILED(obj->pc_res->GetDevice(IID_PPV_ARGS(&device))) || !device) {
        return false;
    }
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = obj->guest_bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(obj->guest_resource_flags);
    AttachBufferShadow(obj, device, obj->guest_heap_type, desc, /*force=*/true);
    device->Release();
    return obj->buffer_shadow != nullptr;
}

// Drops one shadow's copies. The caller holds `g_buffer_shadows_mutex`, which is
// what lets the pool's eviction call it while it walks the same map.
void ReleaseBufferShadowLocked(XboxD3D12ResourceProxy* obj) {
    if (!obj || !obj->buffer_shadow) {
        return;
    }
    GuestBufferShadow* shadow = obj->buffer_shadow;
    obj->buffer_shadow = nullptr;
    if (!shadow) {
        return;
    }
    g_buffer_shadows.erase(shadow->guest_va);
    // F38: the directory's entry goes with the shadow, so a later shadow of the
    // same address records itself rather than finding a copy that is gone.
    ForgetShadowInGpuVaDirectory(shadow);
    // F10: the bindings reported for the resource go with it, so a buffer created
    // at the same address later does not inherit a writeback nobody asked for.
    g_uav_writes.Forget(shadow->guest_va);
    // F63: the persistent mapping goes with the shadow. The resource outlives
    // it and the GPU keeps reading whatever state its memory is in, which is
    // what an unmap does not change; the map was the CPU's window onto it, and
    // that window closes here.
    if (shadow->gpu_upload && shadow->owner && shadow->owner->pc_res) {
        const D3D12_RANGE no_write{0, 0};
        shadow->owner->pc_res->Unmap(0, &no_write);
    }
    shadow->gpu_upload = false;
    shadow->gpu_map = nullptr;
    // F38: a pooled block goes back to the pool rather than the slab resource
    // being released - the slab is shared with other shadows and outlives them.
    if (shadow->upload_pooled) {
        {
            std::lock_guard<std::mutex> lock(SharedVramSlabs().mutex);
            SharedVramSlabs().pool.Release(shadow->upload_block);
        }
        shadow->upload = nullptr;
        shadow->upload_pooled = false;
        shadow->upload_block = blackwall::gpu::VramSlabBlock{};
        shadow->upload_offset = 0;
    }
    if (shadow->upload) shadow->upload->Release();
    if (shadow->upload_fence) shadow->upload_fence->Release();
    if (shadow->readback) shadow->readback->Release();
    if (shadow->readback_list) shadow->readback_list->Release();
    if (shadow->readback_alloc) shadow->readback_alloc->Release();
    if (shadow->readback_queue) shadow->readback_queue->Release();
    if (shadow->readback_fence) shadow->readback_fence->Release();
    g_shadow_bytes.fetch_sub(shadow->size, std::memory_order_relaxed);
    delete shadow;
}

// The resource is gone, so the copies kept for it go with it.
void ReleaseBufferShadow(XboxD3D12ResourceProxy* obj) {
    if (!obj || !obj->buffer_shadow) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_buffer_shadows_mutex);
    ReleaseBufferShadowLocked(obj);
}

// F10: `va` is an address a command list is about to bind where a shader may
// write, and a shadow holds the buffer it falls in. A root descriptor names an
// address and no size, so the binding says only that the bytes may have changed:
// the writeback copies the resource back whole, and the diff pass is what narrows
// it to the pages that actually changed.
void NoteUavBindingAddress(uint64_t va) {
    if (!UavWritebackEnabled() || va == 0) {
        return;
    }
    // F38: the directory answers which page of which copy the address names in one
    // probe, and the page names the shadow that owns the copy. An address the
    // directory has no page for is not one any registered shadow covers, so the
    // scan below is the fallback for a title whose shadow was not registered (one
    // whose range does not fit the 40-bit space) rather than the rule.
    blackwall::XMemGpuVaPage page;
    const bool mapped = g_gpu_va_directory.Lookup(va, page) == blackwall::XMemGpuVaLookup::Mapped;
    std::lock_guard<std::mutex> lock(g_buffer_shadows_mutex);
    if (mapped) {
        auto it = g_gpu_va_owners.find(page.copy_page);
        if (it != g_gpu_va_owners.end() && it->second) {
            g_uav_writes.NoteBinding(it->second->guest_va);
            return;
        }
    }
    for (const auto& entry : g_buffer_shadows) {
        XboxD3D12ResourceProxy* owner = entry.second;
        GuestBufferShadow* shadow = owner ? owner->buffer_shadow : nullptr;
        if (!shadow) {
            continue;
        }
        if (va >= shadow->guest_va && va < shadow->guest_va + shadow->size) {
            g_uav_writes.NoteBinding(shadow->guest_va);
            return;
        }
    }
}

// Makes the staging buffer a shadow copies through. F30: it is bounded to
// `blackwall::gpu::kShadowStagingChunkBytes`, whatever the shadow's size is, so a
// large shadow costs a bounded upload buffer and its copies are staged in passes
// rather than in one allocation of the resource's size.
bool EnsureShadowStaging(GuestBufferShadow* shadow, ID3D12Device* device) {
    if (!shadow || !device) {
        return false;
    }
    if (shadow->upload) {
        return true;
    }
    const uint64_t staging =
        std::min<uint64_t>(shadow->size, blackwall::gpu::kShadowStagingChunkBytes);
    if (staging == 0) {
        return false;
    }
    // F38: a staging need that fits a pooled class is a block of a shared slab
    // rather than a committed resource of its own. A title with many small
    // buffers then pays for the slabs its peak use of each class needs, not one
    // resource per buffer.
    if (VramSlabsEnabled() && staging <= blackwall::gpu::kVramSlabMaxBlockBytes) {
        std::lock_guard<std::mutex> lock(SharedVramSlabs().mutex);
        blackwall::gpu::VramSlabBlock block;
        if (SharedVramSlabs().pool.Allocate(staging, block).ok() &&
            EnsureVramSlabLocked(device, block.slab)) {
            shadow->upload = SharedVramSlabs().slabs[block.slab].resource;
            shadow->upload_pooled = true;
            shadow->upload_block = block;
            shadow->upload_offset = block.offset;
            shadow->upload_bytes = staging;
            return true;
        }
        // A pool that refused the request leaves the shadow to the committed path
        // below, which is the same resource it would have had before this stage.
        if (block.valid) {
            SharedVramSlabs().pool.Release(block);
        }
    }
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = staging;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(&shadow->upload)))) {
        return false;
    }
    shadow->upload_bytes = staging;
    return true;
}

// Waits for the copies recorded last time to have read the staging buffer: the
// GPU may still be reading the bytes a new pass is about to write.
bool WaitShadowStaging(GuestBufferShadow* shadow, ID3D12Device* device) {
    if (!shadow || !device) {
        return false;
    }
    if (!shadow->upload_fence &&
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                  IID_PPV_ARGS(&shadow->upload_fence)))) {
        return false;
    }
    // A null event makes the wait return when the value is reached, and a
    // removed device completes its fences rather than hanging here.
    if (shadow->upload_value != 0 &&
        shadow->upload_fence->GetCompletedValue() < shadow->upload_value) {
        shadow->upload_fence->SetEventOnCompletion(shadow->upload_value, nullptr);
    }
    return true;
}

// Copies one staging pass into the shadow's own staging buffer, and answers with
// it. The staging extents of the pass do not overlap because
// `PlanChunkedShadowStaging` decides that, so one Map carries them all.
ID3D12Resource* StageShadowCopies(GuestBufferShadow* shadow, ID3D12Device* device,
                                  const std::vector<blackwall::gpu::ShadowStageCopy>& copies) {
    if (!shadow || !device || copies.empty()) {
        return nullptr;
    }
    if (!EnsureShadowStaging(shadow, device) || !WaitShadowStaging(shadow, device)) {
        return nullptr;
    }
    void* mapped = nullptr;
    if (FAILED(shadow->upload->Map(0, nullptr, &mapped)) || !mapped) {
        return nullptr;
    }
    uint64_t first = 0;
    uint64_t last = 0;
    bool any = false;
    for (const auto& copy : copies) {
        // The staging extent is the block the shadow was given, and the copy has
        // to fit inside the bytes the resource actually holds: a pooled block is
        // inside one four-mebibyte slab, and a committed staging buffer is
        // exactly its own size.
        const bool out_of_staging =
            shadow->upload_pooled
                ? shadow->upload_offset + copy.staging_offset + copy.range.size >
                      blackwall::gpu::kVramSlabBytes
                : copy.staging_offset + copy.range.size > shadow->upload_bytes;
        if (out_of_staging || copy.range.offset + copy.range.size > shadow->size) {
            shadow->upload->Unmap(0, nullptr);
            return nullptr;
        }
        std::memcpy(static_cast<uint8_t*>(mapped) + shadow->upload_offset + copy.staging_offset,
                    static_cast<const uint8_t*>(shadow->watch.base()) + copy.range.offset,
                    static_cast<size_t>(copy.range.size));
        if (!any) {
            first = shadow->upload_offset + copy.staging_offset;
            any = true;
        }
        last = std::max<uint64_t>(last,
                                  shadow->upload_offset + copy.staging_offset + copy.range.size);
    }
    const D3D12_RANGE written{static_cast<SIZE_T>(first), static_cast<SIZE_T>(last)};
    shadow->upload->Unmap(0, &written);
    return shadow->upload;
}

// Stages `ranges` into a temporary upload buffer packed to exactly the bytes they
// carry, and answers with it and the copies that read it. A readback is an
// explicit, waited call rather than a per-frame one, so it takes a buffer of its
// own instead of the shadow's bounded per-submission staging; the caller releases
// it once the list that reads it has run.
ID3D12Resource* StageShadowPacked(GuestBufferShadow* shadow, ID3D12Device* device,
                                  const std::vector<blackwall::gpu::ShadowUploadRange>& ranges,
                                  std::vector<blackwall::gpu::ShadowStageCopy>& copies) {
    copies.clear();
    if (!shadow || !device || ranges.empty()) {
        return nullptr;
    }
    uint64_t total = 0;
    for (const auto& range : ranges) {
        if (range.size == 0 || range.offset >= shadow->size ||
            range.size > shadow->size - range.offset) {
            continue;
        }
        blackwall::gpu::ShadowStageCopy copy;
        copy.range = range;
        copy.staging_offset = total;
        copy.batch = 0;
        total += range.size;
        copies.push_back(copy);
    }
    if (copies.empty() || total == 0) {
        return nullptr;
    }
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* staging = nullptr;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(&staging))) ||
        !staging) {
        copies.clear();
        return nullptr;
    }
    void* mapped = nullptr;
    if (FAILED(staging->Map(0, nullptr, &mapped)) || !mapped) {
        staging->Release();
        copies.clear();
        return nullptr;
    }
    for (const auto& copy : copies) {
        std::memcpy(static_cast<uint8_t*>(mapped) + copy.staging_offset,
                    static_cast<const uint8_t*>(shadow->watch.base()) + copy.range.offset,
                    static_cast<size_t>(copy.range.size));
    }
    const D3D12_RANGE written{0, static_cast<SIZE_T>(total)};
    staging->Unmap(0, &written);
    return staging;
}

// One queue's allocator, list and fence for the buffer-shadow copies. They are
// kept for the life of the queue: the copies a submission records are still
// running when the next submission arrives, so an allocator created per
// submission would be destroyed with its lists outstanding, which is what the
// debug layer reports.
struct ShadowFlushContext {
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
    // The list has been closed once, so it can be reset.
    bool recorded = false;
};
// F55: COPY-queue feeder context for async shadow staging.
struct CopyQueueFeederContext {
    ID3D12CommandQueue* copy_queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    std::unique_ptr<blackwall::gpu::CopyQueueFeeder> feeder;
    uint64_t value = 0;
    bool recorded = false;
};


// F55: Drops a COPY-queue feeder context, waiting for the copies it recorded to finish.
void ReleaseCopyQueueFeederContext(CopyQueueFeederContext* ctx) {
    if (!ctx) {
        return;
    }
    if (ctx->fence && ctx->value != 0 && ctx->fence->GetCompletedValue() < ctx->value) {
        ctx->fence->SetEventOnCompletion(ctx->value, nullptr);
    }
    if (ctx->list) ctx->list->Release();
    if (ctx->alloc) ctx->alloc->Release();
    if (ctx->fence) ctx->fence->Release();
    if (ctx->copy_queue) ctx->copy_queue->Release();
    delete ctx;
}

// Drops a queue's flush context, waiting for the copies it recorded to finish so
// the allocator is not destroyed under them.
void ReleaseShadowFlush(ShadowFlushContext* ctx) {
    if (!ctx) {
        return;
    }
    // A null event makes the wait return when the value is reached, and a
    // removed device completes its fences rather than hanging here.
    if (ctx->fence && ctx->value != 0 && ctx->fence->GetCompletedValue() < ctx->value) {
        ctx->fence->SetEventOnCompletion(ctx->value, nullptr);
    }
    if (ctx->list) ctx->list->Release();
    if (ctx->alloc) ctx->alloc->Release();
    if (ctx->fence) ctx->fence->Release();
    delete ctx;
}

// Copies the pages the title wrote into each shadowed buffer to the host's
// resource, on the queue the title is about to submit on, so every copy runs
// before its command lists. A buffer nothing was written to records no copy at
// all, which is what keeps an unmodified buffer off the upload path.
// F55: Copies the pages the title wrote into each shadowed buffer to the host's
// resource on a dedicated COPY queue, using CopyQueueFeeder for fence-handoff
// before graphics/compute consumption.
void FlushBufferShadows(ID3D12CommandQueue* queue, ShadowFlushContext*& slot,
                        CopyQueueFeederContext*& copy_slot) {
    // The COPY-queue feeder the F55 stage added is not driven here: the copies a
    // submission needs still go on the queue the title is about to submit on, so
    // their bytes are in the resource before its command lists run. The feeder is
    // left to the callers that pass a context, and the parameter is unused until a
    // stage drives it end to end.
    (void)copy_slot;
    if (!queue || !BufferShadowsEnabled()) {
        return;
    }
    // D1 copies on the queue the title is about to submit on, and only a DIRECT
    // queue is one: a title that dispatches on a dedicated COMPUTE queue gets no
    // copy, so what the CPU wrote does not reach that queue's dispatch. That is
    // the scope this stage was written to, not a property of the console.
    if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_buffer_shadows_mutex);
    if (g_buffer_shadows.empty()) {
        return;
    }
    ID3D12Device* device = nullptr;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) {
        return;
    }
    struct Job {
        GuestBufferShadow* shadow = nullptr;
        // The copies this submission records, split into the passes the shadow's
        // bounded staging buffer can carry (F30).
        std::vector<blackwall::gpu::ShadowStageCopy> copies;
        uint32_t batches = 0;
    };
    std::vector<Job> jobs;
    std::vector<blackwall::gpu::DirtyRange> dirty;
    std::vector<blackwall::gpu::ShadowUploadRange> plan;
    uint32_t total_batches = 0;
    for (auto& entry : g_buffer_shadows) {
        XboxD3D12ResourceProxy* owner = entry.second;
        GuestBufferShadow* shadow = owner ? owner->buffer_shadow : nullptr;
        // A resource of another device cannot be copied on this queue.
        if (!shadow || shadow->device != device) {
            continue;
        }
        if (!shadow->watch.TakeDirtyRanges(dirty).ok() || dirty.empty()) {
            g_shadow_skips.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (!blackwall::gpu::PlanShadowUpload(shadow->size, dirty, kShadowCoalesceBytes,
                                              kMaxShadowRangesPerSubmit, plan)
                 .ok() ||
            plan.empty()) {
            g_shadow_skips.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        // F63: a GPU_UPLOAD-backed shadow's resource is CPU-visible VRAM the
        // shadow holds a persistent mapping of, so the planned ranges are
        // written straight into it. No staging buffer, no fence wait, no chunk
        // pass and no copy command is recorded: the bytes are in the resource
        // before the title's command lists run on this queue, which is the
        // ordering the staging path arranged with its copies.
        if (shadow->gpu_upload && shadow->gpu_map) {
            uint64_t written = 0;
            for (const auto& range : plan) {
                std::memcpy(static_cast<uint8_t*>(shadow->gpu_map) + range.offset,
                            static_cast<const uint8_t*>(shadow->watch.base()) + range.offset,
                            static_cast<size_t>(range.size));
                written += range.size;
            }
            g_gpu_upload_flushes.fetch_add(1, std::memory_order_relaxed);
            g_gpu_upload_flush_bytes.fetch_add(written, std::memory_order_relaxed);
            g_gpu_upload_flush_ranges.fetch_add(plan.size(), std::memory_order_relaxed);
            if (TraceEnabled()) {
                std::ostringstream os;
                os << "[Blackwall][d3d12_xs] gpu_upload flush va=0x" << std::hex
                   << shadow->guest_va << std::dec << " ranges=" << plan.size()
                   << " bytes=" << written << "\n";
                std::cerr << os.str();
            }
            continue;
        }
        const uint64_t staging =
            std::min<uint64_t>(shadow->size, blackwall::gpu::kShadowStagingChunkBytes);
        std::vector<blackwall::gpu::ShadowStageCopy> copies;
        if (!blackwall::gpu::PlanChunkedShadowStaging(shadow->size, plan, staging, copies).ok() ||
            copies.empty()) {
            g_shadow_skips.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        Job job;
        job.shadow = shadow;
        job.copies = std::move(copies);
        for (const auto& copy : job.copies) {
            job.batches = std::max(job.batches, copy.batch + 1);
        }
        total_batches = std::max(total_batches, job.batches);
        jobs.push_back(std::move(job));
    }
    if (jobs.empty()) {
        device->Release();
        return;
    }
    // The watch has already reported (and reset) the pages above, so a failure
    // from here on cannot put them back: it would lose the writes to this
    // submission. Every step below is a reset or a copy on the device that just
    // answered, so the case is a device that has been removed, where the frame is
    // over.

    if (!slot) {
        slot = new ShadowFlushContext();
    }
    ShadowFlushContext* ctx = slot;
    bool ready = true;
    if (!ctx->alloc) {
        ready = SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        IID_PPV_ARGS(&ctx->alloc)));
    }
    if (ready && !ctx->list) {
        ready = SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                    ctx->alloc, nullptr,
                                                    IID_PPV_ARGS(&ctx->list)));
    }
    if (ready && !ctx->fence) {
        ready = SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                              IID_PPV_ARGS(&ctx->fence)));
    }
    // The copies of the previous submission have to have run before the list
    // that recorded them may be reset. That submission is normally a frame old,
    // so the wait costs the frame it is in nothing.
    if (ready && ctx->value != 0 && ctx->fence->GetCompletedValue() < ctx->value) {
        ctx->fence->SetEventOnCompletion(ctx->value, nullptr);
    }
    // A list is only reset once it has been closed: a fresh one is still
    // recording, and the debug layer refuses a reset of that.
    if (ready && ctx->recorded) {
        ready = SUCCEEDED(ctx->alloc->Reset()) &&
                SUCCEEDED(ctx->list->Reset(ctx->alloc, nullptr));
    }
    ID3D12GraphicsCommandList* list = ctx->list;
    // What the copy commands actually carry, counted as they are recorded so the
    // counters describe the submission and not the plan it was built from.
    uint64_t recorded_bytes = 0;
    uint64_t recorded_ranges = 0;

    // Closes and runs the pass the list holds, and signals both the queue's fence
    // and each shadow's own staging fence.
    auto run_pass = [&]() -> bool {
        if (FAILED(list->Close())) {
            return false;
        }
        ctx->recorded = true;
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        // The fence says when the copies have run, which is when the next flush
        // may reset the list that recorded them.
        ctx->value += 1;
        if (FAILED(queue->Signal(ctx->fence, ctx->value))) {
            ctx->value -= 1;
            return false;
        }
        for (Job& job : jobs) {
            GuestBufferShadow* shadow = job.shadow;
            if (!shadow->upload_fence) {
                continue;
            }
            const UINT64 previous = shadow->upload_value;
            shadow->upload_value += 1;
            if (FAILED(queue->Signal(shadow->upload_fence, shadow->upload_value))) {
                // The value was never reached, so the wait below must not be
                // lowered past it: the staging bytes stay reserved.
                shadow->upload_value = previous;
            }
        }
        return true;
    };

    bool ran_any = false;
    for (uint32_t batch = 0; ready && batch < total_batches; ++batch) {
        if (batch != 0) {
            // The pass before this one has to have read the staging buffer
            // before this pass writes it again, and the list it recorded on has
            // to be finished before it may be reset.
            if (ctx->value != 0 && ctx->fence->GetCompletedValue() < ctx->value) {
                ctx->fence->SetEventOnCompletion(ctx->value, nullptr);
            }
            if (FAILED(ctx->alloc->Reset()) || FAILED(list->Reset(ctx->alloc, nullptr))) {
                ready = false;
                break;
            }
        }
        bool any = false;
        for (Job& job : jobs) {
            std::vector<blackwall::gpu::ShadowStageCopy> copies;
            for (const auto& copy : job.copies) {
                if (copy.batch == batch) {
                    copies.push_back(copy);
                }
            }
            if (copies.empty()) {
                continue;
            }
            GuestBufferShadow* shadow = job.shadow;
            if (!StageShadowCopies(shadow, device, copies)) {
                continue;
            }
            any = true;
            shadow->last_used = g_shadow_clock.fetch_add(1, std::memory_order_relaxed) + 1;

            const auto recorded = static_cast<D3D12_RESOURCE_STATES>(
                shadow->owner->tracked_state.load(std::memory_order_relaxed));
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = shadow->owner->pc_res;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = recorded;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            if (recorded != D3D12_RESOURCE_STATE_COPY_DEST) {
                list->ResourceBarrier(1, &b);
            }
            for (const auto& copy : copies) {
                list->CopyBufferRegion(shadow->owner->pc_res, copy.range.offset,
                                       shadow->upload,
                                       shadow->upload_offset + copy.staging_offset,
                                       copy.range.size);
                recorded_bytes += copy.range.size;
                recorded_ranges += 1;
            }
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            if (recorded != D3D12_RESOURCE_STATE_COPY_DEST) {
                list->ResourceBarrier(1, &b);
            }
        }
        if (!any) {
            continue;
        }
        ran_any = true;
        if (!run_pass()) {
            ready = false;
            break;
        }
    }

    if (ready && ran_any) {
        g_shadow_uploads.fetch_add(1, std::memory_order_relaxed);
        g_shadow_upload_bytes.fetch_add(recorded_bytes, std::memory_order_relaxed);
        g_shadow_ranges.fetch_add(recorded_ranges, std::memory_order_relaxed);
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] buffer shadows: " << jobs.size()
                      << " buffer(s) copied before submit in " << total_batches << " pass(es)\n";
        }
    }
    device->Release();
}
#endif  // _WIN32

intptr_t BLACKWALL_GDK_CALLBACK ResProxyQueryInterface(void* self, uintptr_t, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK ResProxyAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxD3D12ResourceProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}
#if defined(_WIN32)
// F8: the GPU addresses the runner has handed out (see the bottom-of-the-pipe
// block below the command list vtables, where the registry is defined).
void RecordBottomOfPipeRange(XboxD3D12ResourceProxy* owner);
void ForgetBottomOfPipeRange(XboxD3D12ResourceProxy* owner);
#endif

intptr_t BLACKWALL_GDK_CALLBACK ResProxyRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
#if defined(_WIN32)
        ReleaseBufferShadow(obj);
        ReleaseGuestTextureMemory(obj);
        ReleaseTiledResource(obj);
        // F8: the address this resource carried is no longer one the runner can
        // resolve, so a bottom-of-pipe write to it is refused from here on.
        ForgetBottomOfPipeRange(obj);
        if (obj->pc_res) obj->pc_res->Release();
#endif
        if (obj->device) (*static_cast<const ComVtableFn* const*>(obj->device))[2](obj->device, 0, 0, 0);
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}
// ID3D12DeviceChild::GetDevice (+0x38), observed at 0x14052510b in a title.
intptr_t BLACKWALL_GDK_CALLBACK ResProxyGetDevice(void* self, uintptr_t /*riid*/, uintptr_t ppDevice, uintptr_t) {
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppDevice);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    *out = nullptr;
    if (!obj->device) return static_cast<intptr_t>(static_cast<int32_t>(0x80004005u));
    (*static_cast<const ComVtableFn* const*>(obj->device))[1](obj->device, 0, 0, 0);
    *out = obj->device;
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK ResProxySetName(void* self, uintptr_t name_ptr, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    if (obj->pc_res && name_ptr) return static_cast<intptr_t>(obj->pc_res->SetName(reinterpret_cast<LPCWSTR>(name_ptr)));
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK ResProxyMap(void* self, uintptr_t subres, uintptr_t pReadRange, uintptr_t ppData) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    // The console's memory is one, so a shadowed buffer is mapped through its
    // CPU copy: what the title writes there is what the next submission copies
    // to the resource, and the host resource itself stays on the device's heap.
    if (obj->buffer_shadow) {
        auto** out = reinterpret_cast<void**>(ppData);
        if (!out) return static_cast<intptr_t>(E_INVALIDARG);
        obj->buffer_shadow->last_used =
            g_shadow_clock.fetch_add(1, std::memory_order_relaxed) + 1;
        *out = obj->buffer_shadow->watch.base();
        return 0;
    }
    // F30: a DEFAULT buffer the title maps is one the CPU and the GPU both
    // touch, so its copy is made here when no shader writes it. A buffer the
    // pool refuses reports the refusal rather than a pointer nothing copies.
    // F63: a GPU_UPLOAD-backed buffer takes the same road - the CPU's copy is
    // the watched one, and the flush carries its dirty bytes into the mapping -
    // so the fact that the host could map the resource directly is not one the
    // title can observe.
    if ((!obj->cpu_mappable || obj->gpu_upload_backed) && obj->guest_bytes != 0) {
        if (!EnsureBufferShadow(obj)) {
            return static_cast<intptr_t>(E_FAIL);
        }
        auto** out = reinterpret_cast<void**>(ppData);
        if (!out) return static_cast<intptr_t>(E_INVALIDARG);
        *out = obj->buffer_shadow->watch.base();
        return 0;
    }
    if (obj->pc_res) {
        return static_cast<intptr_t>(obj->pc_res->Map(
            static_cast<UINT>(subres),
            reinterpret_cast<const D3D12_RANGE*>(pReadRange),
            reinterpret_cast<void**>(ppData)));
    }
#endif
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}
intptr_t BLACKWALL_GDK_CALLBACK ResProxyUnmap(void* self, uintptr_t subres, uintptr_t pWrittenRange, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    // The watch already holds what was written, and Unmap's range would only
    // repeat it, so a shadowed buffer has nothing to unmap.
    if (obj->buffer_shadow) {
        return 0;
    }
    if (obj->pc_res) {
        obj->pc_res->Unmap(static_cast<UINT>(subres), reinterpret_cast<const D3D12_RANGE*>(pWrittenRange));
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK ResProxyGetDesc(void* self, uintptr_t sret_ptr, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    if (obj->pc_res && sret_ptr) {
        *reinterpret_cast<D3D12_RESOURCE_DESC*>(sret_ptr) = obj->pc_res->GetDesc();
    }
#endif
    return static_cast<intptr_t>(sret_ptr);
}
intptr_t BLACKWALL_GDK_CALLBACK ResProxyGetGPUVirtualAddress(void* self, uintptr_t, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    if (obj->pc_res) {
        const auto va = obj->pc_res->GetGPUVirtualAddress();
        if (va != 0) {
            // F8: this is where a title learns the address it may later name in
            // a bottom-of-pipe write, so it is also where the address is
            // recorded against the resource it belongs to.
            if (ExtendedSlotsEnabled()) RecordBottomOfPipeRange(obj);
            return static_cast<intptr_t>(va);
        }
        // Host textures have no address; hand out guest memory the title can fill.
        return reinterpret_cast<intptr_t>(EnsureGuestTextureMemory(obj));
    }
#endif
    return 0;
}
// ID3D12Resource::WriteToSubresource. The console writes a placed texture's
// texels through the CPU address the title knows; the host resource behind the
// proxy is the one the bytes belong to, so the write is issued on it. The
// console's own layout is not applied: a host texture is written in the
// footprint the host gave it (docs/D3D12X_TRANSLATION.md, section 6).
intptr_t BLACKWALL_GDK_CALLBACK ResProxyWriteToSubresource(
    void* self, uintptr_t dst_subresource, uintptr_t pDstBox, uintptr_t pSrcData,
    uintptr_t srcRowPitch, uintptr_t srcDepthPitch) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    if (!obj || !obj->pc_res) return static_cast<intptr_t>(E_INVALIDARG);
    const HRESULT hr = obj->pc_res->WriteToSubresource(
        static_cast<UINT>(dst_subresource),
        reinterpret_cast<const D3D12_BOX*>(pDstBox),
        reinterpret_cast<const void*>(pSrcData),
        static_cast<UINT>(srcRowPitch), static_cast<UINT>(srcDepthPitch));
    return static_cast<intptr_t>(hr);
#else
    (void)dst_subresource; (void)pDstBox; (void)pSrcData; (void)srcRowPitch; (void)srcDepthPitch;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12Resource::ReadFromSubresource. The read half of the above: a title that
// cooked its own texel data into console memory reads it back the same way.
intptr_t BLACKWALL_GDK_CALLBACK ResProxyReadFromSubresource(
    void* self, uintptr_t pDstData, uintptr_t dstRowPitch, uintptr_t dstDepthPitch,
    uintptr_t srcSubresource, uintptr_t pSrcBox) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    if (!obj || !obj->pc_res) return static_cast<intptr_t>(E_INVALIDARG);
    const HRESULT hr = obj->pc_res->ReadFromSubresource(
        reinterpret_cast<void*>(pDstData),
        static_cast<UINT>(dstRowPitch), static_cast<UINT>(dstDepthPitch),
        static_cast<UINT>(srcSubresource),
        reinterpret_cast<const D3D12_BOX*>(pSrcBox));
    return static_cast<intptr_t>(hr);
#else
    (void)pDstData; (void)dstRowPitch; (void)dstDepthPitch; (void)srcSubresource; (void)pSrcBox;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12Resource::GetHeapProperties. The heap a resource lives on is the host's
// answer for the committed (or placed) resource behind the proxy, which is what
// the title is told - the console heap the title asked for is recorded on the
// proxy, never invented here. The one answer the proxy does rewrite is the
// F63 backing: a buffer the runner put on a GPU_UPLOAD heap reports the
// DEFAULT heap the title asked for, because the backing is the runner's own
// placement decision and not a fact of the console's memory model.
intptr_t BLACKWALL_GDK_CALLBACK ResProxyGetHeapProperties(
    void* self, uintptr_t pHeapProperties, uintptr_t pHeapFlags, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(self);
    if (!obj || !obj->pc_res || !pHeapProperties) return static_cast<intptr_t>(E_INVALIDARG);
    obj->pc_res->GetHeapProperties(reinterpret_cast<D3D12_HEAP_PROPERTIES*>(pHeapProperties),
                                   reinterpret_cast<D3D12_HEAP_FLAGS*>(pHeapFlags));
    if (obj->gpu_upload_backed) {
        auto* props = reinterpret_cast<D3D12_HEAP_PROPERTIES*>(pHeapProperties);
        props->Type = D3D12_HEAP_TYPE_DEFAULT;
        props->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        props->MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    }
    return 0;
#else
    (void)pHeapProperties; (void)pHeapFlags;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK ResProxyTracedSlot(void*, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Resource::vtable[" << Slot
                  << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
                  << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}
template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeResProxyVtable(std::index_sequence<Is...>) {
    return {&ResProxyQueryInterface, &ResProxyAddRef, &ResProxyRelease, &ResProxyTracedSlot<static_cast<int>(Is + 3)>...};
}
std::array<ComVtableFn, 24> BuildResProxyVtable() {
    auto vtbl = MakeResProxyVtable(std::make_index_sequence<21>{});
    vtbl[6] = &ResProxySetName;
    vtbl[7] = &ResProxyGetDevice;
    vtbl[8] = &ResProxyMap;
    vtbl[9] = &ResProxyUnmap;
    vtbl[10] = &ResProxyGetDesc;
    vtbl[11] = &ResProxyGetGPUVirtualAddress;
    // The subresource read/write pair and the heap query sit where the host's
    // own ID3D12Resource puts them, right past the GPU address.
    vtbl[12] = reinterpret_cast<ComVtableFn>(&ResProxyWriteToSubresource);
    vtbl[13] = reinterpret_cast<ComVtableFn>(&ResProxyReadFromSubresource);
    vtbl[14] = reinterpret_cast<ComVtableFn>(&ResProxyGetHeapProperties);
    return vtbl;
}
const auto kXboxResourceProxyVtbl = BuildResProxyVtable();

// One root argument a guest recorded on a command list, kept so that a pass of
// the runner's own - which binds a root signature and a pipeline state of its
// own - can be followed by the title's state being put back. D3D12 has no way to
// read a root argument back, so the value is remembered when it is set.
struct ComputeRootArgument {
    uint32_t slot = 0;
    uint32_t kind = 0;  // 0 = 32-bit constants, 1 = table, 2 = CBV, 3 = SRV, 4 = UAV
    uint64_t value = 0;
    // The dwords of a 32-bit-constant argument, grown to the highest offset the
    // guest wrote. Empty for every other kind.
    std::vector<uint32_t> constants;
};

#if defined(_WIN32)
struct XboxD3D12DeviceProxy;
#endif

struct XboxD3D12GraphicsCommandListProxy {
    const ComVtableFn* lpVtbl;
    // F43: the out-of-line command-list header. A console list carries the packet
    // buffer its inline fast paths write into: a cursor at +0x18, an end pointer
    // at +0x30, and the bytes between them (the region also holds cached state a
    // fast path reads, such as the +0x540/+0x550 pipeline state). This list only
    // ever records through its COM vtable, so the buffer is held out of line: the
    // cursor has reached the end pointer, neither pointer names a buffer, and
    // every other byte of the header stays zero. A fast path that asks for room
    // gets none and falls through to the vtable slot. The offsets are the
    // contract in `blackwall/gpu/d3d12x_out_of_line.h`, asserted below.
    uint8_t inline_header_lead[blackwall::gpu::d3d12x::kCmdListPutOffset -
                               blackwall::gpu::d3d12x::kCmdListInlineFirst] = {};
    const uint8_t* put = nullptr;
    uint8_t inline_header_middle[blackwall::gpu::d3d12x::kCmdListLimitOffset -
                                blackwall::gpu::d3d12x::kCmdListPutOffset - sizeof(void*)] = {};
    const uint8_t* limit = nullptr;
    uint8_t inline_header_tail[blackwall::gpu::d3d12x::kCmdListInlineEnd -
                               blackwall::gpu::d3d12x::kCmdListLimitOffset - sizeof(void*)] = {};
    std::atomic<uint32_t> ref_count{1};
#if defined(_WIN32)
    ID3D12GraphicsCommandList* pc_list = nullptr;
    ID3D12Device* pc_device = nullptr;
    ID3D12Resource* scratch_buf = nullptr;
    uint64_t scratch_size = 0;
    std::vector<ID3D12Resource*> retired_scratch;
    // The scratch the GPU indirect argument clamping pass writes (stage D3). A
    // record set that only the GPU can write is copied here, its counts are
    // bounded by a dispatch, and the clamped copy is what `ExecuteIndirect` is
    // given. A buffer this one replaced is kept rather than freed: a pass
    // recorded earlier in this list may still be reading it, so it is released
    // when the list is reset - which the host only allows once its execution has
    // completed - or when the list itself is released.
    blackwall::indirect::gpu::Scratch indirect_scratch;
    std::vector<ID3D12Resource*> retired_indirect_scratch;
    // The device this list was made from. The indirect clamping pass is per
    // device - its root signature and pipeline state belong to it - so the list
    // only borrows it, and holds no reference: whatever made the list keeps the
    // device in existence for as long as the list is used.
    void* owner_device_proxy = nullptr;
    // Stage CORE-E3: where this list's breadcrumbs go, and the id it carries in
    // them. The tracker belongs to the device the list was made from and
    // outlives it; a list the harness makes outside that path records nothing.
    TdrTracker* owner_tdr = nullptr;
    uint32_t command_list_id = 0;
    // Stage F78: the queue kind this list records into, set at creation. A COPY
    // or bundle list records no host queries, so its passes stay untimed.
    blackwall::gpu::passes::QueueKind pix3_queue_kind = blackwall::gpu::passes::QueueKind::Direct;
    // The state and signature the guest last bound, as the values it passed, so a
    // draw's breadcrumb names them without reading the host objects.
    uint64_t last_pso_token = 0;
    uint64_t last_root_signature_token = 0;
    // What the guest last bound for compute: the root signature, the pipeline
    // state and the root arguments. A clamping pass binds a signature and a
    // state of its own and then hands the record to `ExecuteIndirect`, which
    // runs under whatever is bound, so the title's own bindings are put back
    // from here. References are held, because the guest may release its own
    // while this list is still recording.
    ID3D12RootSignature* compute_root_sig = nullptr;
    ID3D12PipelineState* last_pso = nullptr;
    std::vector<ComputeRootArgument> compute_root_args;
    // F76: the same record for the graphics side, so a draw's speculative page
    // preparation scans what the guest bound for it too. Nothing reads it back
    // and nothing is put back from it - the restore is the compute pass's own
    // need - so this is the addresses alone, kept as the guest sets them.
    std::vector<ComputeRootArgument> graphics_root_args;
    // The descriptor tables a guest has published on this list. A console list
    // may set a table before it sets the root signature that owns the slot, and
    // the host forgets the binding when the signature is set, so the draw or the
    // dispatch that needs the binding publishes it again from here. One entry
    // per (slot, compute-or-graphics): a table re-bound in place replaces it.
    struct PendingRootTable {
        UINT slot = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE handle{};
        bool compute = false;
    };
    std::vector<PendingRootTable> pending_tables;
    // The bindless signature the guest set on this list, as the (device,
    // signature) handles its root signature object carries. The host keeps one
    // graphics and one compute signature, so the list tracks them apart.
    uint64_t bindless_graphics_device = 0;
    uint64_t bindless_graphics_rs = 0;
    uint64_t bindless_compute_device = 0;
    uint64_t bindless_compute_rs = 0;
    // F8: the sample mask the guest set with OMSetSampleMaskX, and whether one
    // is pending. The host keeps the mask in the pipeline state, so it is bound
    // with a masked variant of the state the title selects.
    bool has_pending_sample_mask = false;
    uint32_t pending_sample_mask = 0;
    // F8: the console's own list topology, when it is one the host has no
    // assembler for (a rectangle or quad list). It is kept rather than recorded,
    // because the host topology depends on the state the draw runs under.
    bool has_console_topology = false;
    uint32_t console_topology = 0;
    // F8: the bottom-of-pipe writes and waits the guest recorded on this list.
    // They are ordered around the submission the list belongs to, not around
    // the recording, because a list has no queue of its own.
    std::vector<d3d12x::BottomOfPipeCommand> bottom_of_pipe;
    // F28: whether the guest recorded a GPU WaitForValue on this list. The queue
    // splits the submission at this list, so the wait is honoured before the
    // list's own commands rather than before the whole submission.
    bool splits_on_wait = false;
#endif
};

// F43: the header a title's inline command path reads is the one this struct
// spells out. A field added or reordered ahead of them breaks the out-of-line
// guarantee silently, so the check lives here, at the definition.
static_assert(offsetof(XboxD3D12GraphicsCommandListProxy, lpVtbl) ==
              blackwall::gpu::d3d12x::kProxyVtableOffset);
static_assert(offsetof(XboxD3D12GraphicsCommandListProxy, put) ==
              blackwall::gpu::d3d12x::kCmdListPutOffset);
static_assert(offsetof(XboxD3D12GraphicsCommandListProxy, limit) ==
              blackwall::gpu::d3d12x::kCmdListLimitOffset);
static_assert(offsetof(XboxD3D12GraphicsCommandListProxy, ref_count) ==
              blackwall::gpu::d3d12x::kCmdListInlineEnd);

#if defined(_WIN32)
// Publishes the bindings of the bindless signature the guest set on `obj`,
// immediately before the draw or the dispatch that reads them. Defined with the
// binding machinery itself, further down the file.
static uint32_t ApplyGuestRootBindings(XboxD3D12GraphicsCommandListProxy* obj, bool compute);
#endif

#if defined(_WIN32)
static void RecordPendingRootTable(XboxD3D12GraphicsCommandListProxy* obj,
                                   UINT slot,
                                   D3D12_GPU_DESCRIPTOR_HANDLE handle,
                                   bool compute) {
    // A host root signature holds at most 64 parameters, because each one costs
    // at least one of its 64 DWORDs. A slot past them names a parameter no
    // signature has, so it is not kept: the record stays bounded by the table a
    // guest can actually bind instead of growing with every slot it names.
    if (slot >= D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT) {
        return;
    }
    for (auto& t : obj->pending_tables) {
        if (t.slot == slot && t.compute == compute) {
            t.handle = handle;
            return;
        }
    }
    obj->pending_tables.push_back(XboxD3D12GraphicsCommandListProxy::PendingRootTable{slot, handle, compute});
}

// A raw table a guest list re-published, and one dropped because the list's
// descriptor heap set changed under it. They are process wide rather than per
// device: a guest command list is made by a device proxy and is not tied to a
// handle-based device, so there is no device state to keep them in.
std::atomic<uint64_t> g_guest_tables_republished{0};
std::atomic<uint64_t> g_guest_tables_dropped{0};
// Publishes the tables the guest bound, immediately before the draw or the
// dispatch that reads them. A table the guest set before its root signature is
// therefore still bound when the shader indexes it.
// ---------------------------------------------------------------------------
// The compute state a guest recorded, kept so a pass of the runner's own can be
// followed by the title's state being put back (stage D3)
// ---------------------------------------------------------------------------
//
// The GPU indirect argument clamping pass binds a root signature and a pipeline
// state of its own, because the dispatch it records is its own program. The
// record it then hands to `ExecuteIndirect` runs under whatever is bound at that
// moment, so the title's own signature, state and root arguments have to be back
// in place before the call. D3D12 offers no way to read a root argument back, so
// each one is remembered here as the guest sets it.

static ComputeRootArgument& TrackedRootArgument(XboxD3D12GraphicsCommandListProxy* obj,
                                                UINT slot, bool compute) {
    std::vector<ComputeRootArgument>& args = compute ? obj->compute_root_args : obj->graphics_root_args;
    for (auto& arg : args) {
        if (arg.slot == slot) return arg;
    }
    ComputeRootArgument fresh{};
    fresh.slot = slot;
    args.push_back(std::move(fresh));
    return args.back();
}

// A 32-bit-constant argument, written at `dest_offset` dwords into the parameter.
static void TrackRootConstants(XboxD3D12GraphicsCommandListProxy* obj, UINT slot,
                               UINT dest_offset, const uint32_t* values, UINT count,
                               bool compute) {
    if (!values || count == 0) return;
    // A host root signature holds at most 64 dwords of root constants, so the
    // record stops there rather than growing with whatever a guest names.
    if (dest_offset >= D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT) return;
    const UINT room = D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT - dest_offset;
    if (count > room) count = room;
    ComputeRootArgument& arg = TrackedRootArgument(obj, slot, compute);
    arg.kind = 0;
    arg.value = 0;
    if (arg.constants.size() < dest_offset + count) {
        arg.constants.resize(dest_offset + count, 0u);
    }
    for (UINT i = 0; i < count; ++i) arg.constants[dest_offset + i] = values[i];
}

// Puts back what the guest bound for compute, after a pass of the runner's own
// replaced it. Nothing is done for a list that has no recorded state, which is
// a list whose guest never bound anything for compute.
static void RestoreComputeRootState(XboxD3D12GraphicsCommandListProxy* obj) {
    if (!obj || !obj->pc_list) return;
    if (obj->compute_root_sig) obj->pc_list->SetComputeRootSignature(obj->compute_root_sig);
    if (obj->last_pso) obj->pc_list->SetPipelineState(obj->last_pso);
    for (const ComputeRootArgument& arg : obj->compute_root_args) {
        switch (arg.kind) {
            case 0:
                if (!arg.constants.empty()) {
                    obj->pc_list->SetComputeRoot32BitConstants(
                        arg.slot, static_cast<UINT>(arg.constants.size()), arg.constants.data(),
                        0u);
                }
                break;
            case 1:
                obj->pc_list->SetComputeRootDescriptorTable(
                    arg.slot, D3D12_GPU_DESCRIPTOR_HANDLE{arg.value});
                break;
            case 2:
                obj->pc_list->SetComputeRootConstantBufferView(arg.slot, arg.value);
                break;
            case 3:
                obj->pc_list->SetComputeRootShaderResourceView(arg.slot, arg.value);
                break;
            case 4:
                obj->pc_list->SetComputeRootUnorderedAccessView(arg.slot, arg.value);
                break;
            default:
                break;
        }
    }
}

// Drops the recorded compute state, releasing the references it held. A list is
// reset to the state it was created in, which has no signature and no state.
static void ForgetComputeRootState(XboxD3D12GraphicsCommandListProxy* obj) {
    if (obj->compute_root_sig) {
        obj->compute_root_sig->Release();
        obj->compute_root_sig = nullptr;
    }
    if (obj->last_pso) {
        obj->last_pso->Release();
        obj->last_pso = nullptr;
    }
    obj->compute_root_args.clear();
}

// Publishes the tables the guest bound, immediately before the draw or the
// dispatch that reads them. A table the guest set before its root signature is
// therefore still bound when the shader indexes it.
static void FlushPendingRootTables(XboxD3D12GraphicsCommandListProxy* obj) {
    if (!obj->pc_list || obj->pending_tables.empty()) {
        return;
    }
    for (const auto& t : obj->pending_tables) {
        if (t.compute) {
            obj->pc_list->SetComputeRootDescriptorTable(t.slot, t.handle);
        } else {
            obj->pc_list->SetGraphicsRootDescriptorTable(t.slot, t.handle);
        }
        g_guest_tables_republished.fetch_add(1, std::memory_order_relaxed);
    }
}
#endif
#if defined(_WIN32)
// Stage CORE-E3: whether the host device behind a command list or queue has been
// removed. `GetDeviceRemovedReason()` is safe to call at any point and answers
// `S_OK` until it has, so it is asked here rather than trusted from a flag that
// could be stale. A removed device is recorded on the tracker before the caller
// drops the call, which is what keeps a queued draw or dispatch from reaching a
// removed device and faulting.
inline bool DeviceRemovedFor(ID3D12Device* device, TdrTracker* tdr) {
    if (!device) return true;
    const HRESULT reason = device->GetDeviceRemovedReason();
    if (reason != S_OK) {
        if (tdr) tdr->MarkRemoved(static_cast<int32_t>(reason));
        return true;
    }
    return false;
}
#endif

intptr_t BLACKWALL_GDK_CALLBACK CmdListQueryInterface(void* self, uintptr_t, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxD3D12GraphicsCommandListProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
#if defined(_WIN32)
        if (obj->scratch_buf) obj->scratch_buf->Release();
        for (auto* r : obj->retired_scratch) {
            if (r) r->Release();
        }
        if (obj->indirect_scratch.resource) obj->indirect_scratch.resource->Release();
        for (auto* r : obj->retired_indirect_scratch) {
            if (r) r->Release();
        }
        ForgetComputeRootState(obj);
        if (obj->pc_list) obj->pc_list->Release();
#endif
        // Stage F78: the list's pass journal goes with it.
        blackwall::gpu::passes::GpuPassProfiler::Global().DropJournal(obj);
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetName(void* self, uintptr_t name_ptr, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list && name_ptr) return static_cast<intptr_t>(obj->pc_list->SetName(reinterpret_cast<LPCWSTR>(name_ptr)));
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListGetType(void* self, uintptr_t, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) return static_cast<intptr_t>(obj->pc_list->GetType());
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListClose(void* self, uintptr_t, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        const HRESULT hr = obj->pc_list->Close();
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] CmdList::Close(self=" << self << ") -> 0x"
                      << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
        }
        return static_cast<intptr_t>(hr);
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListReset(void* self, uintptr_t pAlloc, uintptr_t pPso, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj->pc_list || !pAlloc) return static_cast<intptr_t>(E_INVALIDARG);
    auto* alloc_proxy = reinterpret_cast<XboxD3D12CommandAllocatorProxy*>(pAlloc);
    ID3D12PipelineState* pc_pso = nullptr;
    if (pPso) {
        auto* pso_proxy = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pPso);
        pc_pso = reinterpret_cast<ID3D12PipelineState*>(pso_proxy->pc_obj);
    }
    obj->pending_tables.clear();
    // A reset list has no root signature at all, so the bindless signature the
    // guest set on it is forgotten here too and not published at the first draw
    // of the next recording.
    obj->bindless_graphics_device = 0;
    obj->bindless_graphics_rs = 0;
    obj->bindless_compute_device = 0;
    obj->bindless_compute_rs = 0;
    // The list's previous recording has completed: the host only allows a list to
    // be reset once its execution has finished, so the indirect scratch buffers
    // an earlier pass replaced cannot still be read. The one in use is kept, as
    // it is reused by the next recording.
    for (auto* retired : obj->retired_indirect_scratch) {
        if (retired) retired->Release();
    }
    obj->retired_indirect_scratch.clear();
    // A reset list is back in the state it was created in: it has no root
    // signature and no pipeline state, so what was recorded for them goes too.
    ForgetComputeRootState(obj);
    // F76: the graphics side's own record goes with the reset, for the same
    // reason the compute one does.
    obj->graphics_root_args.clear();
    const HRESULT hr = obj->pc_list->Reset(alloc_proxy->pc_alloc, pc_pso);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::Reset(self=" << self << ", alloc=" << alloc_proxy
                  << ", pso=" << reinterpret_cast<void*>(pPso) << ") -> 0x"
                  << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    return static_cast<intptr_t>(hr);
#else
    return 0;
#endif
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetDescriptorHeaps(void* self, uintptr_t num, uintptr_t ppHeaps, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj->pc_list || !ppHeaps || num == 0) return 0;
    // The tables a guest recorded name a handle inside the heap set that was
    // current when it recorded them. The set is being replaced here, so those
    // handles no longer name a descriptor of any heap the list has: they are
    // dropped instead of being re-published at the next draw, which would name
    // a descriptor outside every heap the host holds. The bindless path is
    // unaffected, because a table it publishes is resolved from its own heap
    // and never from the list's set.
    if (!obj->pending_tables.empty()) {
        g_guest_tables_dropped.fetch_add(obj->pending_tables.size(), std::memory_order_relaxed);
        obj->pending_tables.clear();
    }
    auto** guest_heaps = reinterpret_cast<XboxD3D12DescriptorHeapProxy**>(ppHeaps);
    std::vector<ID3D12DescriptorHeap*> pc_heaps;
    pc_heaps.reserve(num);
    for (uintptr_t i = 0; i < num; ++i) {
        if (guest_heaps[i] && guest_heaps[i]->pc_heap) pc_heaps.push_back(guest_heaps[i]->pc_heap);
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::SetDescriptorHeaps(self=" << self
                  << ", num=" << num << ", pc_count=" << pc_heaps.size() << ")\n";
    }
    if (!pc_heaps.empty()) {
        obj->pc_list->SetDescriptorHeaps(static_cast<UINT>(pc_heaps.size()), pc_heaps.data());
    }
#endif
    return 0;
}
D3D12_RESOURCE_STATES SanitizePcResourceState(D3D12_RESOURCE_STATES state, D3D12_RESOURCE_DIMENSION dim) {
    uint32_t s = static_cast<uint32_t>(state);
    // A title built against SDK version 0x20004 keeps its display target in state 0x100000
    // between frames (created in it, back to it before PresentX). The host has no such state;
    // its equivalent is PRESENT, which is 0.
    s &= ~0x100000u;
    if (dim != D3D12_RESOURCE_DIMENSION_BUFFER) {
        // Buffer-only states are invalid on textures in PC D3D12 (Xbox passes 0x8c3 on textures).
        s &= ~(static_cast<uint32_t>(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) |
               static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDEX_BUFFER) |
               static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) |
               static_cast<uint32_t>(D3D12_RESOURCE_STATE_STREAM_OUT));
    }
    return static_cast<D3D12_RESOURCE_STATES>(s);
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListResourceBarrier(void* self, uintptr_t num, uintptr_t pBarriers, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj->pc_list || !pBarriers || num == 0) return 0;
    const auto* in = reinterpret_cast<const D3D12_RESOURCE_BARRIER*>(pBarriers);
    std::vector<D3D12_RESOURCE_BARRIER> translated;
    // The count is the title's, so the reservation is bounded by a constant: a
    // count that is wrong should cost a walk over what it names, not an
    // allocation large enough to fail before the first barrier is looked at.
    // The vector still grows to whatever the loop really pushes.
    translated.reserve(std::min<size_t>(static_cast<size_t>(num), 64));
    for (size_t i = 0; i < static_cast<size_t>(num); ++i) {
        D3D12_RESOURCE_BARRIER b = in[i];
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] CmdList::ResourceBarrier(self=" << self
                      << ", i=" << i << "/" << num << ", type=" << b.Type << ", flags=0x"
                      << std::hex << b.Flags;
            if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                std::cerr << ", res=" << b.Transition.pResource << ", sub=" << b.Transition.Subresource
                          << ", before=0x" << b.Transition.StateBefore << ", after=0x" << b.Transition.StateAfter;
            }
            std::cerr << std::dec << ")\n";
        }
        if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b.Transition.pResource) {
            auto* res_proxy = reinterpret_cast<XboxD3D12ResourceProxy*>(b.Transition.pResource);
            auto* pc_res = res_proxy->pc_res;
            if (!pc_res) continue;
            b.Transition.pResource = pc_res;
            const auto dim = pc_res->GetDesc().Dimension;
            b.Transition.StateBefore = SanitizePcResourceState(b.Transition.StateBefore, dim);
            b.Transition.StateAfter = SanitizePcResourceState(b.Transition.StateAfter, dim);
            res_proxy->tracked_state.store(static_cast<uint32_t>(b.Transition.StateAfter), std::memory_order_relaxed);
            if (b.Transition.StateBefore == b.Transition.StateAfter) continue;
            translated.push_back(b);
        } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            if (b.UAV.pResource) {
                b.UAV.pResource = reinterpret_cast<XboxD3D12ResourceProxy*>(b.UAV.pResource)->pc_res;
                if (!b.UAV.pResource) continue;
            }
            translated.push_back(b);
        } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            if (b.Aliasing.pResourceBefore) b.Aliasing.pResourceBefore = reinterpret_cast<XboxD3D12ResourceProxy*>(b.Aliasing.pResourceBefore)->pc_res;
            if (b.Aliasing.pResourceAfter) b.Aliasing.pResourceAfter = reinterpret_cast<XboxD3D12ResourceProxy*>(b.Aliasing.pResourceAfter)->pc_res;
            translated.push_back(b);
        }
    }
    if (!translated.empty()) {
        obj->pc_list->ResourceBarrier(static_cast<UINT>(translated.size()), translated.data());
    }
#endif
    return 0;
}
// ExecuteIndirect (Tier 3, Track 3): the arguments of an indirect draw or
// dispatch run through a clamping pass before the host reads them.  Two paths
// serve it, and which one runs is what the buffer's own heap decides.
//
//  * A record set the CPU can read (the console's own case: the title's
//    arguments are in memory both sides see, which the host holds in an
//    upload-heap buffer) is bounded where it lies.  The records are mapped,
//    bounded by `blackwall::gpu::ClampIndirectArguments` - the counts of a draw,
//    the three groups of a dispatch - and written back in place.
//  * A record set a compute shader wrote lives in a heap the CPU cannot map.
//    Mapping it is exactly what the host refuses, so the bounds are applied by
//    a dispatch of the runner's own (`d3d12_indirect_gpu.h`): the record set is
//    copied into a DEFAULT-heap scratch, the dispatch rewrites only the words
//    the plan names, and the clamped copy is what `ExecuteIndirect` is handed.
//    The title's own buffer is put back in the state it was found in, so a
//    buffer it keeps using is not left somewhere it did not record.
std::atomic<uint64_t> g_indirect_clamped{0};
// The GPU path's own counters: the calls it clamped, the dispatches and records
// they carried, the count buffers it bounded, the calls it could not bound at
// all, and the passes that could not be recorded.
std::atomic<uint64_t> g_indirect_gpu_clamped{0};
std::atomic<uint64_t> g_indirect_gpu_dispatches{0};
std::atomic<uint64_t> g_indirect_gpu_records{0};
std::atomic<uint64_t> g_indirect_count_clamped{0};
std::atomic<uint64_t> g_indirect_forwarded{0};
// Calls refused outright, because the arguments they name do not fit the buffers
// they came from: a count word outside its count buffer is a call the host would
// refuse at record time anyway, and one the pass would have to read from outside
// the buffer to bound.
std::atomic<uint64_t> g_indirect_refused{0};
std::atomic<uint64_t> g_indirect_gpu_failures{0};

// The command signature's arguments, as the plan of one clamping pass reads
// them.  A signature naming more arguments than the proxy kept is one the pass
// does not serve, and the caller forwards it.
bool IndirectArgumentDescs(
    const XboxD3D12SimpleObjectProxy* sig,
    std::vector<blackwall::gpu::IndirectArgumentDesc>& out) {
    out.clear();
    if (!sig || sig->indirect_arg_count == 0) return false;
    out.reserve(sig->indirect_arg_count);
    for (uint32_t i = 0; i < sig->indirect_arg_count; ++i) {
        blackwall::gpu::IndirectArgumentDesc desc;
        desc.type = static_cast<blackwall::gpu::IndirectArgument>(sig->indirect_arg_type[i]);
        desc.constant_dwords = sig->indirect_arg_dwords[i];
        out.push_back(desc);
    }
    return true;
}

// The GPU clamping pass of the device a command list was made from. Defined with
// the device proxy itself, further down the file, because the pass belongs to the
// device object and not to a table of its own.
blackwall::indirect::gpu::Clamper* IndirectClamperOf(void* device_proxy);

// True when the heap the resource lives on is one the CPU cannot map: a
// DEFAULT-heap buffer, whose bytes only a command list writes. A record set
// there is the one a compute shader filled, and the one whose counts nothing
// has bounded yet. Asking the host to map it would be an error it reports rather
// than an answer, so the heap type the resource recorded at creation is what is
// read here.
bool IsGpuOnlyBuffer(const XboxD3D12ResourceProxy* resource) {
    return resource != nullptr && !resource->cpu_mappable;
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListExecuteIndirect(
    void* self,
    uintptr_t pCommandSignature,
    uintptr_t maxCount,
    uintptr_t pArgumentBuffer,
    uintptr_t argumentBufferOffset,
    uintptr_t pCountBuffer,
    uintptr_t countBufferOffset) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj || !obj->pc_list || !pCommandSignature || !pArgumentBuffer) return 0;
    if (obj->owner_tdr) {
        obj->owner_tdr->Record(D3D12XBOX_COMMAND_KIND_EXECUTE_INDIRECT, obj->command_list_id,
                               obj->last_pso_token, obj->last_root_signature_token,
                               static_cast<uint32_t>(maxCount));
    }
    if (DeviceRemovedFor(obj->pc_device, obj->owner_tdr)) return 0;
    auto* sig = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pCommandSignature);
    auto* arg = reinterpret_cast<XboxD3D12ResourceProxy*>(pArgumentBuffer);
    ID3D12CommandSignature* pc_sig = reinterpret_cast<ID3D12CommandSignature*>(sig->pc_obj);
    ID3D12Resource* pc_args = arg->pc_res;
    ID3D12Resource* pc_counts = nullptr;
    XboxD3D12ResourceProxy* counts_proxy = nullptr;
    if (pCountBuffer) {
        counts_proxy = reinterpret_cast<XboxD3D12ResourceProxy*>(pCountBuffer);
        pc_counts = counts_proxy->pc_res;
    }
    if (!pc_sig || !pc_args) return 0;

    // What the call is handed after the clamping: the title's own buffer by
    // default, or the runner's clamped copy of it.
    ID3D12Resource* indirect_args = pc_args;
    uint64_t indirect_arg_offset = argumentBufferOffset;
    ID3D12Resource* indirect_counts = pc_counts;
    uint64_t indirect_count_offset = countBufferOffset;
    const char* clamp_route = "forwarded";

    const bool describable = sig->has_indirect && sig->indirect_stride != 0 && maxCount != 0 &&
                             maxCount <= 0x10000u &&
                             pc_args->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    const uint64_t total_bytes =
        describable ? static_cast<uint64_t>(maxCount) * sig->indirect_stride : 0ull;
    const bool fits_buffer = describable && argumentBufferOffset <= pc_args->GetDesc().Width &&
                             total_bytes <= pc_args->GetDesc().Width - argumentBufferOffset;

    // The count word is one dword read at `countBufferOffset`, so the count buffer
    // has to hold it whole and on a dword boundary before the pass copies it. The
    // difference is taken the overflow-safe way round, so an offset past the end of
    // the buffer is caught as a refusal rather than turned into a copy the debug
    // layer reports as corruption, which is the failure a layer against device
    // removal must not add.
    const bool count_fits =
        pc_counts == nullptr ||
        (pc_counts->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
         (countBufferOffset & 3ull) == 0ull && countBufferOffset <= pc_counts->GetDesc().Width &&
         4ull <= pc_counts->GetDesc().Width - countBufferOffset);

    // A count word the count buffer does not hold is refused rather than recorded.
    // The pass would have to copy it from outside the buffer to bound it, and the
    // host refuses the call at record time anyway, which fails the command list's
    // close - so the call is dropped here, where the reason can be traced, and the
    // decision is counted.
    if (!count_fits) {
        g_indirect_refused.fetch_add(1, std::memory_order_relaxed);
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] CmdList::ExecuteIndirect(self=" << self
                      << ", count=" << maxCount << ", args+" << argumentBufferOffset
                      << ", clamp=refused (a " << pc_counts->GetDesc().Width
                      << "-byte count buffer does not hold the count word at +"
                      << countBufferOffset << "))\n";
        }
        return 0;
    }

    bool clamped = false;
    if (fits_buffer && !IsGpuOnlyBuffer(arg)) {
        // The CPU's own copy: the records are bounded where they lie.
        void* mapped = nullptr;
        const D3D12_RANGE read_range{static_cast<SIZE_T>(argumentBufferOffset),
                                     static_cast<SIZE_T>(argumentBufferOffset + total_bytes)};
        if (SUCCEEDED(pc_args->Map(0, &read_range, &mapped)) && mapped) {
            auto* args = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mapped) +
                                                     argumentBufferOffset);
            const D3D12_RESOURCE_DESC desc = pc_args->GetDesc();
            uint64_t buffer_sizes[1] = {desc.Width};
            const blackwall::Status st = blackwall::gpu::ClampIndirectArguments(
                sig->indirect_kind, sig->indirect_stride, static_cast<uint32_t>(maxCount), args,
                buffer_sizes, 1);
            pc_args->Unmap(0, &read_range);
            if (st.ok()) {
                clamped = true;
                clamp_route = "in place";
                g_indirect_clamped.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    // The GPU path.  A record set the host will not map is the one a compute
    // shader filled, and the one whose counts nothing has bounded yet.
    bool gpu_clamped = false;
    if (!clamped && fits_buffer && IsGpuOnlyBuffer(arg)) {
        do {
            std::vector<blackwall::gpu::IndirectArgumentDesc> descs;
            if (!IndirectArgumentDescs(sig, descs)) break;
            // The bounds of a draw's counts are the ones the CPU path applies:
            // the bytes of the record set are the most any read of it could
            // reach.  A dispatch's groups are held to the host's own ceiling,
            // which is the limit that turns an out-of-range dispatch into a
            // removal of the device.
            blackwall::gpu::IndirectClampLimits limits{};
            limits.max_vertex_count = static_cast<uint32_t>((std::min)(
                static_cast<uint64_t>(0xFFFFFFFFu), total_bytes / 4ull));
            limits.max_index_count = limits.max_vertex_count;
            limits.max_instance_count = 0u;  // the host has no ceiling of its own
            limits.max_group_count = blackwall::gpu::kIndirectClampMaxGroups;
            blackwall::gpu::IndirectClampPlan plan{};
            const blackwall::Status st = blackwall::gpu::PlanIndirectClamp(
                sig->indirect_kind, sig->indirect_stride, static_cast<uint32_t>(maxCount),
                descs.data(), descs.size(), limits, plan);
            if (!st.ok()) break;
            if (plan.site_count == 0) break;  // nothing this pass would bound

            blackwall::indirect::gpu::Clamper* clamper = IndirectClamperOf(obj->owner_device_proxy);
            if (!clamper) break;

            blackwall::indirect::gpu::ClampRequest request;
            request.arguments = pc_args;
            request.argument_offset = argumentBufferOffset;
            request.argument_state = static_cast<D3D12_RESOURCE_STATES>(
                arg->tracked_state.load(std::memory_order_relaxed));
            // The count buffer is bounded whenever the call reads one, because
            // the command count is what decides how many of these records run: a
            // count of GPU-written commands past `MaxCommandCount` is the same
            // out-of-range read the arguments themselves would be.
            if (pc_counts != nullptr) {
                request.count = pc_counts;
                request.count_offset = countBufferOffset;
                request.count_state = static_cast<D3D12_RESOURCE_STATES>(
                    counts_proxy->tracked_state.load(std::memory_order_relaxed));
                request.count_limit = static_cast<uint32_t>(maxCount);
            }

            ID3D12Resource* replaced = nullptr;
            blackwall::indirect::gpu::PassStats stats{};
            std::string error;
            if (!clamper->Clamp(obj->pc_list, request, plan, &obj->indirect_scratch, &replaced,
                                &stats, &error)) {
                g_indirect_gpu_failures.fetch_add(1, std::memory_order_relaxed);
                if (TraceEnabled()) {
                    std::cerr << "[Blackwall][d3d12_xs] the GPU indirect clamp pass failed: "
                              << error << "\n";
                }
                break;
            }
            // A scratch the pass replaced is kept until the list is reset: a
            // pass recorded earlier may still be reading it.
            if (replaced) obj->retired_indirect_scratch.push_back(replaced);

            indirect_args = obj->indirect_scratch.resource;
            indirect_arg_offset = 0;
            if (pc_counts != nullptr) {
                indirect_counts = obj->indirect_scratch.resource;
                indirect_count_offset =
                    blackwall::indirect::gpu::CountScratchOffset(plan);
                g_indirect_count_clamped.fetch_add(1, std::memory_order_relaxed);
            }
            g_indirect_gpu_clamped.fetch_add(1, std::memory_order_relaxed);
            g_indirect_gpu_dispatches.fetch_add(stats.dispatches, std::memory_order_relaxed);
            g_indirect_gpu_records.fetch_add(stats.records, std::memory_order_relaxed);
            gpu_clamped = true;
            clamp_route = "on the GPU";
        } while (false);
    }
    if (!clamped && !gpu_clamped) {
        g_indirect_forwarded.fetch_add(1, std::memory_order_relaxed);
    }

    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::ExecuteIndirect(self=" << self
                  << ", count=" << maxCount << ", args+" << argumentBufferOffset
                  << ", clamp=" << clamp_route << ")\n";
    }
    // Which root signature an indirect record reads is what the command
    // signature says it runs: a dispatch record publishes the compute side, a
    // draw or a mesh record the graphics side.  The clamping pass above binds a
    // signature and a pipeline state of its own, so the title's compute state is
    // put back first, then the title's bindings are published, and the record
    // reads what the title recorded.
    if (gpu_clamped) RestoreComputeRootState(obj);
    ApplyGuestRootBindings(obj, sig->has_indirect && sig->indirect_kind == 1u);
    FlushPendingRootTables(obj);
    obj->pc_list->ExecuteIndirect(
        pc_sig, static_cast<UINT>(maxCount), indirect_args, indirect_arg_offset, indirect_counts,
        indirect_count_offset);
#else
    (void)self;
    (void)pCommandSignature;
    (void)maxCount;
    (void)pArgumentBuffer;
    (void)argumentBufferOffset;
    (void)pCountBuffer;
    (void)countBufferOffset;
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListCopyBufferRegion(
    void* self, uintptr_t pDstBuf, uintptr_t dstOffset, uintptr_t pSrcBuf, uintptr_t srcOffset, uintptr_t numBytes) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj || !obj->pc_list || !pDstBuf || !pSrcBuf) return 0;
    auto* dst = reinterpret_cast<XboxD3D12ResourceProxy*>(pDstBuf)->pc_res;
    auto* src = reinterpret_cast<XboxD3D12ResourceProxy*>(pSrcBuf)->pc_res;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::CopyBufferRegion(self=" << self
                  << ", dst=" << reinterpret_cast<void*>(pDstBuf) << "+" << dstOffset
                  << ", src=" << reinterpret_cast<void*>(pSrcBuf) << "+" << srcOffset
                  << ", bytes=" << numBytes << ")\n";
    }
    if (dst && src) {
        obj->pc_list->CopyBufferRegion(dst, dstOffset, src, srcOffset, numBytes);
    }
#endif
    return 0;
}
std::atomic<uint64_t> g_copy_texture_count{0};

intptr_t BLACKWALL_GDK_CALLBACK CmdListCopyTextureRegion(
    void* self, uintptr_t pDst, uintptr_t dstX, uintptr_t dstY, uintptr_t dstZ, uintptr_t pSrc, uintptr_t pSrcBox) {
    g_copy_texture_count.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj || !obj->pc_list || !pDst || !pSrc) return 0;
    D3D12_TEXTURE_COPY_LOCATION dst = *reinterpret_cast<const D3D12_TEXTURE_COPY_LOCATION*>(pDst);
    D3D12_TEXTURE_COPY_LOCATION src = *reinterpret_cast<const D3D12_TEXTURE_COPY_LOCATION*>(pSrc);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::CopyTextureRegion(self=" << self
                  << ", dstRes=" << dst.pResource << "(type=" << dst.Type << ",sub=" << dst.SubresourceIndex
                  << "), xyz=(" << static_cast<UINT>(dstX) << "," << static_cast<UINT>(dstY) << "," << static_cast<UINT>(dstZ)
                  << "), srcRes=" << src.pResource << "(type=" << src.Type;
        if (src.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
            const auto& fp = src.PlacedFootprint;
            std::cerr << ",off=" << fp.Offset << ",fmt=" << fp.Footprint.Format
                      << ",w=" << fp.Footprint.Width << ",h=" << fp.Footprint.Height
                      << ",d=" << fp.Footprint.Depth << ",pitch=" << fp.Footprint.RowPitch;
        } else {
            std::cerr << ",sub=" << src.SubresourceIndex;
        }
        std::cerr << "), box=" << reinterpret_cast<void*>(pSrcBox) << ")\n";
    }
    if (dst.pResource) dst.pResource = reinterpret_cast<XboxD3D12ResourceProxy*>(dst.pResource)->pc_res;
    if (src.pResource) src.pResource = reinterpret_cast<XboxD3D12ResourceProxy*>(src.pResource)->pc_res;
    if (dst.pResource && src.pResource) {
        if (src.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT &&
            (src.PlacedFootprint.Offset & 511ULL) != 0 && obj->pc_device) {
            const auto& fp = src.PlacedFootprint;
            const uint32_t fmt = static_cast<uint32_t>(fp.Footprint.Format);
            const bool is_bc = (fmt >= 70u && fmt <= 84u) || (fmt >= 94u && fmt <= 99u);
            const uint64_t rows = is_bc ? ((static_cast<uint64_t>(fp.Footprint.Height) + 3ULL) / 4ULL)
                                        : static_cast<uint64_t>(fp.Footprint.Height);
            const uint64_t depth = std::max<uint64_t>(1ULL, fp.Footprint.Depth);
            uint64_t copy_bytes = rows * depth * static_cast<uint64_t>(fp.Footprint.RowPitch);
            const D3D12_RESOURCE_DESC src_desc = src.pResource->GetDesc();
            if (fp.Offset < src_desc.Width) {
                copy_bytes = std::min<uint64_t>(copy_bytes, src_desc.Width - fp.Offset);
            }
            if (copy_bytes > obj->scratch_size) {
                const uint64_t alloc_size = std::max<uint64_t>(65536ULL, (copy_bytes + 65535ULL) & ~65535ULL);
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = alloc_size;
                bd.Height = 1;
                bd.DepthOrArraySize = 1;
                bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                ID3D12Resource* new_buf = nullptr;
                if (SUCCEEDED(obj->pc_device->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                        nullptr, IID_PPV_ARGS(&new_buf))) && new_buf) {
                    if (obj->scratch_buf) obj->retired_scratch.push_back(obj->scratch_buf);
                    obj->scratch_buf = new_buf;
                    obj->scratch_size = alloc_size;
                }
            }
            if (obj->scratch_buf && copy_bytes > 0 && copy_bytes <= obj->scratch_size) {
                obj->pc_list->CopyBufferRegion(obj->scratch_buf, 0, src.pResource, fp.Offset, copy_bytes);
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = obj->scratch_buf;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                obj->pc_list->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION aligned_src = src;
                aligned_src.pResource = obj->scratch_buf;
                aligned_src.PlacedFootprint.Offset = 0;
                obj->pc_list->CopyTextureRegion(
                    &dst, static_cast<UINT>(dstX), static_cast<UINT>(dstY), static_cast<UINT>(dstZ),
                    &aligned_src, reinterpret_cast<const D3D12_BOX*>(pSrcBox));
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                obj->pc_list->ResourceBarrier(1, &b);
                return 0;
            }
        }
        obj->pc_list->CopyTextureRegion(
            &dst, static_cast<UINT>(dstX), static_cast<UINT>(dstY), static_cast<UINT>(dstZ),
            &src, reinterpret_cast<const D3D12_BOX*>(pSrcBox));
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListClearState(void* self, uintptr_t pPso, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        ID3D12PipelineState* pc_pso = nullptr;
        if (pPso) {
            auto* pso = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pPso);
            pc_pso = reinterpret_cast<ID3D12PipelineState*>(pso->pc_obj);
        }
        obj->pc_list->ClearState(pc_pso);
    }
#endif
    return 0;
}
std::atomic<uint64_t> g_draw_instanced_count{0};
std::atomic<uint64_t> g_draw_indexed_count{0};
std::atomic<uint64_t> g_dispatch_count{0};
std::atomic<uint64_t> g_clear_rtv_count{0};
std::atomic<uint64_t> g_om_set_rt_count{0};
std::atomic<uint64_t> g_set_pso_count{0};
std::atomic<uint64_t> g_set_grs_count{0};
std::atomic<uint64_t> g_set_gdt_count{0};
std::atomic<uint64_t> g_set_vb_count{0};
std::atomic<uint64_t> g_set_ib_count{0};
std::atomic<uint64_t> g_set_vp_count{0};
std::atomic<uint64_t> g_submit_count{0};
std::atomic<uint64_t> g_flush_count{0};
std::atomic<uint64_t> g_flush_us{0};
std::atomic<uint64_t> g_frame_epoch{0};
std::atomic<uint64_t> g_flushed_epoch{~0ull};

bool StatsEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_STATS");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    return enabled;
}

void MaybePrintStats(uint64_t frame) {
    if (!StatsEnabled() || frame == 0) return;
    static LARGE_INTEGER last_time{};
    static uint64_t last_frame = 0;
    static uint64_t last_draw = 0, last_dispatch = 0, last_pso = 0, last_grs = 0,
                    last_gdt = 0, last_copy = 0, last_submit = 0, last_flush = 0,
                    last_flush_us = 0, last_bytes = 0, last_wb_us = 0, last_wb_bytes = 0,
                    last_elided = 0, last_diff = 0, last_dedup_hits = 0;
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    if (last_time.QuadPart != 0) {
        const double seconds = static_cast<double>(now.QuadPart - last_time.QuadPart) /
                               static_cast<double>(freq.QuadPart);
        if (seconds < 1.0) return;
        const uint64_t frames = frame - last_frame;
        const double f = frames ? static_cast<double>(frames) : 1.0;
        const uint64_t draw = g_draw_instanced_count.load() + g_draw_indexed_count.load();
        const uint64_t dispatch = g_dispatch_count.load();
        const uint64_t pso = g_set_pso_count.load();
        const uint64_t grs = g_set_grs_count.load();
        const uint64_t gdt = g_set_gdt_count.load();
        const uint64_t copy = g_copy_texture_count.load();
        const uint64_t submit = g_submit_count.load();
        const uint64_t flush = g_flush_count.load();
        const uint64_t flush_us = g_flush_us.load();
        const uint64_t bytes = g_upload_bytes.load();
        // F77: the mip uploads the dedup store served from a kept mip.
        const uint64_t dedup_hits = g_mip_dedup_hits.load();
        // F10: what the writebacks cost the title's thread, how many bytes they
        // copied, how many of them the writeback elided and how many the GPU diff
        // decided.
        const uint64_t wb_us = g_writeback_us.load();
        const uint64_t wb_bytes = g_writeback_bytes.load();
        const uint64_t elided = g_writeback_elided.load();
        const uint64_t diff = g_gpu_diff_passes.load();
        std::fprintf(stderr,
                     "[STATS] fps=%.1f draws/f=%.1f disp/f=%.1f pso/f=%.1f grs/f=%.1f "
                     "gdt/f=%.1f copytex/f=%.1f submit/f=%.1f flush/f=%.2f "
                     "flush_ms/f=%.2f uploadMB/f=%.2f wback_ms/f=%.3f wbackKB/f=%.1f "
                     "elided/f=%.2f diff/f=%.2f dedup/f=%.2f\n",
                     frames / seconds, (draw - last_draw) / f, (dispatch - last_dispatch) / f,
                     (pso - last_pso) / f, (grs - last_grs) / f, (gdt - last_gdt) / f,
                     (copy - last_copy) / f, (submit - last_submit) / f,
                     (flush - last_flush) / f, (flush_us - last_flush_us) / 1000.0 / f,
                     (bytes - last_bytes) / 1048576.0 / f,
                     (wb_us - last_wb_us) / 1000.0 / f,
                     (wb_bytes - last_wb_bytes) / 1024.0 / f, (elided - last_elided) / f,
                     (diff - last_diff) / f, (dedup_hits - last_dedup_hits) / f);
        std::fflush(stderr);
        last_draw = draw; last_dispatch = dispatch; last_pso = pso; last_grs = grs;
        last_gdt = gdt; last_copy = copy; last_submit = submit; last_flush = flush;
        last_flush_us = flush_us; last_bytes = bytes;
        last_wb_us = wb_us; last_wb_bytes = wb_bytes; last_elided = elided; last_diff = diff;
        last_dedup_hits = dedup_hits;
        last_frame = frame;
        last_time = now;
        return;
    }
    last_time = now;
    last_frame = frame;
    last_draw = g_draw_instanced_count.load() + g_draw_indexed_count.load();
    last_dispatch = g_dispatch_count.load();
    last_pso = g_set_pso_count.load();
    last_grs = g_set_grs_count.load();
    last_gdt = g_set_gdt_count.load();
    last_copy = g_copy_texture_count.load();
    last_submit = g_submit_count.load();
    last_flush = g_flush_count.load();
    last_flush_us = g_flush_us.load();
    last_bytes = g_upload_bytes.load();
    last_wb_us = g_writeback_us.load();
    last_wb_bytes = g_writeback_bytes.load();
    last_elided = g_writeback_elided.load();
    last_diff = g_gpu_diff_passes.load();
    last_dedup_hits = g_mip_dedup_hits.load();
}

#if defined(_WIN32)
// F8: the console's own primitive topologies. The shared enumeration ends at
// triangle strip; a rectangle list and a quad list are the console's, and the
// values here are provisional: they are what this build assumes until a title's
// own call settles them, which is why nothing else in this file depends on them.
constexpr uint32_t kConsoleTopologyRectangleList = 16u;
constexpr uint32_t kConsoleTopologyQuadList = 17u;

// The console's bottom-of-pipe word: the width of the value a write carries or a
// wait waits for.
constexpr uint32_t kConsoleWord32 = 0u;
constexpr uint32_t kConsoleWord64 = 1u;
constexpr uint32_t kConsoleWordTimestamp = 2u;

std::atomic<uint64_t> g_sample_mask_binds{0};
std::atomic<uint64_t> g_rect_list_draws{0};
std::atomic<uint64_t> g_rect_list_refusals{0};
std::atomic<uint64_t> g_sample_mask_refusals{0};

bool ConsoleTopologyOf(uint32_t value, d3d12x::ConsolePrimitiveTopology* out) {
    if (value == kConsoleTopologyRectangleList) {
        *out = d3d12x::ConsolePrimitiveTopology::RectangleList;
        return true;
    }
    if (value == kConsoleTopologyQuadList) {
        *out = d3d12x::ConsolePrimitiveTopology::QuadList;
        return true;
    }
    return false;
}

// The state the draw runs under, as the guest selected it, so that the shim can
// read what the host pipeline state does not say: whether it brings a geometry
// shader of its own and what its sample count is.
XboxD3D12SimpleObjectProxy* GuestPipelineStateOf(XboxD3D12GraphicsCommandListProxy* obj) {
    if (!obj || obj->last_pso_token == 0) return nullptr;
    auto* pso = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(obj->last_pso_token);
    if (!pso || !pso->graphics_state) return nullptr;
    return pso;
}

// The masked variant of a state, made on first use and kept on the state. A
// title that toggles between a few masks therefore makes a few pipeline states
// rather than one per draw, and the host keeps the mask where it has a field for
// it: in the pipeline state itself.
ID3D12PipelineState* MaskedVariantOf(XboxD3D12SimpleObjectProxy* pso, uint32_t mask) {
    for (const auto& variant : pso->mask_variants) {
        if (variant.first == mask) return variant.second;
    }
    if (!pso->graphics_state || !pso->pc_obj) return nullptr;
    auto* child = static_cast<ID3D12DeviceChild*>(pso->pc_obj);
    ID3D12Device* device = nullptr;
    if (FAILED(child->GetDevice(IID_PPV_ARGS(&device))) || !device) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = pso->graphics_state->desc;
    // The kept description holds the title's root signature object, which the
    // host cannot be given; the same translation the creation path does applies.
    desc.pRootSignature = UnwrapRootSignature(desc.pRootSignature);
    desc.SampleMask = mask;
    ID3D12PipelineState* variant = nullptr;
    const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&variant));
    device->Release();
    if (FAILED(hr) || !variant) return nullptr;
    // The description points into `graphics_state`, which the state keeps alive;
    // the variant holds no description of its own, so nothing else is kept.
    pso->mask_variants.emplace_back(mask, variant);
    return variant;
}

// F76: pre-dispatch speculative page preparation. Every raw address the guest
// bound for this draw or dispatch - the root views and the 64-bit values inside
// the 40-bit space the root constants carry - is a page the translated shader
// may dereference first, and the first dereference of a page nothing mapped is
// the fault the runner exists to prevent. Each candidate is prepared before the
// dispatch goes out: a page the directory already answers costs one probe, a
// page an owner holds is mapped ahead of the first fault, and a page nothing
// holds is recorded into u253 so the frame's readback reports it.
void SpeculativelyPrepareGpuVaPages(XboxD3D12GraphicsCommandListProxy* obj, bool compute) {
    if (!obj || !GpuVaFaultsEnabled()) {
        return;
    }
    const std::vector<ComputeRootArgument>& args =
        compute ? obj->compute_root_args : obj->graphics_root_args;
    for (const ComputeRootArgument& arg : args) {
        if (arg.kind == 2 || arg.kind == 3 || arg.kind == 4) {
            // A root view bound at address zero is a null binding and names no
            // page; the constants path below skips its zero pairs for the same
            // reason, so the candidate count stays honest about what was
            // scanned.
            if (arg.value != 0) {
                g_gpuva_spec_candidates.fetch_add(1, std::memory_order_relaxed);
                SpeculativelyPrepareGpuVaCandidate(arg.value);
            }
            continue;
        }
        if (arg.kind != 0) {
            continue;
        }
        // A root constant pair is a 64-bit pointer candidate when the pair
        // names an address inside the 40-bit space: the console's pointers are
        // 64-bit in the raw-address path, and a low dword with a zero high one
        // is a small offset that names no page alone. Most pairs are data, and
        // those fall out at the first probe; the ones that survive are the
        // candidates worth one probe each.
        for (size_t i = 0; i + 1 < arg.constants.size(); i += 2) {
            const uint64_t candidate =
                static_cast<uint64_t>(arg.constants[i]) |
                (static_cast<uint64_t>(arg.constants[i + 1]) << 32);
            if (candidate == 0 || candidate >= blackwall::kXMemGpuVaSpaceBytes) {
                continue;
            }
            g_gpuva_spec_candidates.fetch_add(1, std::memory_order_relaxed);
            SpeculativelyPrepareGpuVaCandidate(candidate);
        }
    }
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListDrawInstanced(
    void* self, uintptr_t vCount, uintptr_t iCount, uintptr_t startV, uintptr_t startI) {
    g_draw_instanced_count.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->owner_tdr) {
        obj->owner_tdr->Record(D3D12XBOX_COMMAND_KIND_DRAW_INSTANCED, obj->command_list_id,
                               obj->last_pso_token, obj->last_root_signature_token,
                               static_cast<uint32_t>(vCount));
    }
    if (DeviceRemovedFor(obj->pc_device, obj->owner_tdr)) return 0;
    if (obj->pc_list) {
        ApplyGuestRootBindings(obj, /*compute=*/false);
        FlushPendingRootTables(obj);
        SpeculativelyPrepareGpuVaPages(obj, /*compute=*/false);
        // F8: a rectangle or quad list is issued as the host topology that
        // assembles the same four vertices, which is a triangle strip. A draw the
        // substitution cannot serve is dropped and counted rather than recorded
        // with a topology the state was not written for.
        if (ExtendedSlotsEnabled() && obj->has_console_topology) {
            d3d12x::RectListDraw rect_draw;
            if (ConsoleTopologyOf(obj->console_topology, &rect_draw.topology)) {
                rect_draw.vertex_count = vCount;
                rect_draw.instance_count = iCount;
                if (auto* pso = GuestPipelineStateOf(obj)) {
                    rect_draw.pipeline_has_geometry_shader = pso->graphics_state->has_geometry_shader();
                }
                const d3d12x::RectListPlan plan = d3d12x::PlanRectListDraw(rect_draw);
                if (plan.action == d3d12x::RectListAction::Refuse) {
                    g_rect_list_refusals.fetch_add(1, std::memory_order_relaxed);
                    std::cerr << "[Blackwall][d3d12_xs] rectangle list: " << plan.diagnostic << "\n";
                    return 0;
                }
                if (plan.action == d3d12x::RectListAction::SubstituteStrip) {
                    obj->pc_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                    g_rect_list_draws.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        obj->pc_list->DrawInstanced(static_cast<UINT>(vCount), static_cast<UINT>(iCount),
                                    static_cast<UINT>(startV), static_cast<UINT>(startI));
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListDrawIndexedInstanced(
    void* self, uintptr_t idxCount, uintptr_t instCount, uintptr_t startIdx,
    uintptr_t baseVertex, uintptr_t startInst) {
    const uint64_t n = g_draw_indexed_count.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->owner_tdr) {
        obj->owner_tdr->Record(D3D12XBOX_COMMAND_KIND_DRAW_INDEXED_INSTANCED, obj->command_list_id,
                               obj->last_pso_token, obj->last_root_signature_token,
                               static_cast<uint32_t>(idxCount));
    }
    if (TraceEnabled() && n <= 5) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::DrawIndexedInstanced(#" << n
                  << ", self=" << self << ", idx=" << idxCount << ", inst=" << instCount
                  << ", startIdx=" << startIdx << ", baseV=" << static_cast<int64_t>(baseVertex)
                  << ", startI=" << startInst
                  << ", pso_cnt=" << g_set_pso_count.load(std::memory_order_relaxed)
                  << ", grs_cnt=" << g_set_grs_count.load(std::memory_order_relaxed)
                  << ", gdt_cnt=" << g_set_gdt_count.load(std::memory_order_relaxed)
                  << ", vb_cnt=" << g_set_vb_count.load(std::memory_order_relaxed)
                  << ", ib_cnt=" << g_set_ib_count.load(std::memory_order_relaxed)
                  << ", vp_cnt=" << g_set_vp_count.load(std::memory_order_relaxed) << ")\n";
        // Whether an inline fast path wrote into the list's own header. The
        // header is the region ahead of the proxy's state, so it is walked from
        // its first byte to the end pointer's own slot: a non-zero word there is
        // a packet that should have been a vtable call (F43).
        const auto* qw = reinterpret_cast<const uint64_t*>(obj->inline_header_lead);
        constexpr size_t kHeaderWords =
            (d3d12x::kCmdListInlineEnd - d3d12x::kCmdListInlineFirst) / sizeof(uint64_t);
        for (size_t i = 0; i < kHeaderWords; ++i) {
            if (qw[i] != 0) {
                std::cerr << "  [inline_header +0x" << std::hex
                          << (d3d12x::kCmdListInlineFirst + i * sizeof(uint64_t)) << "] = 0x"
                          << qw[i] << std::dec << "\n";
            }
        }
    }
    if (obj->pc_list) {
        ApplyGuestRootBindings(obj, /*compute=*/false);
        FlushPendingRootTables(obj);
        SpeculativelyPrepareGpuVaPages(obj, /*compute=*/false);
        // F8: an indexed rectangle list names four indices per rectangle, which
        // is the same substitution an indexed draw of the console's own
        // topology takes.
        if (ExtendedSlotsEnabled() && obj->has_console_topology) {
            d3d12x::RectListDraw rect_draw;
            if (ConsoleTopologyOf(obj->console_topology, &rect_draw.topology)) {
                rect_draw.vertex_count = idxCount;
                rect_draw.instance_count = instCount;
                if (auto* pso = GuestPipelineStateOf(obj)) {
                    rect_draw.pipeline_has_geometry_shader = pso->graphics_state->has_geometry_shader();
                }
                const d3d12x::RectListPlan plan = d3d12x::PlanRectListDraw(rect_draw);
                if (plan.action == d3d12x::RectListAction::Refuse) {
                    g_rect_list_refusals.fetch_add(1, std::memory_order_relaxed);
                    std::cerr << "[Blackwall][d3d12_xs] rectangle list: " << plan.diagnostic << "\n";
                    return 0;
                }
                if (plan.action == d3d12x::RectListAction::SubstituteStrip) {
                    obj->pc_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                    g_rect_list_draws.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        obj->pc_list->DrawIndexedInstanced(static_cast<UINT>(idxCount), static_cast<UINT>(instCount),
                                           static_cast<UINT>(startIdx), static_cast<INT>(baseVertex),
                                           static_cast<UINT>(startInst));
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListDispatch(void* self, uintptr_t x, uintptr_t y, uintptr_t z) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->owner_tdr) {
        obj->owner_tdr->Record(D3D12XBOX_COMMAND_KIND_DISPATCH, obj->command_list_id,
                               obj->last_pso_token, obj->last_root_signature_token,
                               static_cast<uint32_t>(x));
    }
    if (DeviceRemovedFor(obj->pc_device, obj->owner_tdr)) return 0;
    if (obj->pc_list) {
        ApplyGuestRootBindings(obj, /*compute=*/true);
        FlushPendingRootTables(obj);
        SpeculativelyPrepareGpuVaPages(obj, /*compute=*/true);
        obj->pc_list->Dispatch(static_cast<UINT>(x), static_cast<UINT>(y), static_cast<UINT>(z));
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListCopyResource(void* self, uintptr_t pDst, uintptr_t pSrc, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list && pDst && pSrc) {
        auto* dst = reinterpret_cast<XboxD3D12ResourceProxy*>(pDst);
        auto* src = reinterpret_cast<XboxD3D12ResourceProxy*>(pSrc);
        if (dst->pc_res && src->pc_res) {
            obj->pc_list->CopyResource(dst->pc_res, src->pc_res);
        }
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListIASetPrimitiveTopology(void* self, uintptr_t topo, uintptr_t, uintptr_t) {
    static std::atomic<uint64_t> topo_cnt{0};
    const uint64_t n = topo_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (TraceEnabled() && n <= 8) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::IASetPrimitiveTopology(#" << n
                  << ", self=" << self << ", topo=" << topo << ")\n";
    }
    if (obj->pc_list) {
        // F8: a rectangle or quad list has no host assembler. The console's value
        // is kept rather than recorded, because the topology the host is given
        // depends on the state the draw runs under, which is known at the draw.
        d3d12x::ConsolePrimitiveTopology console_topology{};
        if (ExtendedSlotsEnabled() && ConsoleTopologyOf(static_cast<uint32_t>(topo), &console_topology)) {
            obj->has_console_topology = true;
            obj->console_topology = static_cast<uint32_t>(topo);
            return 0;
        }
        obj->has_console_topology = false;
        obj->pc_list->IASetPrimitiveTopology(static_cast<D3D12_PRIMITIVE_TOPOLOGY>(topo));
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListRSSetViewports(void* self, uintptr_t num, uintptr_t pViewports, uintptr_t) {
    const uint64_t n = g_set_vp_count.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list && pViewports && num > 0) {
        auto* vp = reinterpret_cast<const D3D12_VIEWPORT*>(pViewports);
        if (TraceEnabled() && n <= 4) {
            std::cerr << "[Blackwall][d3d12_xs] CmdList::RSSetViewports(#" << n
                      << ", num=" << num << ", vp0=(" << vp[0].TopLeftX << "," << vp[0].TopLeftY
                      << "," << vp[0].Width << "x" << vp[0].Height
                      << ", z=" << vp[0].MinDepth << ".." << vp[0].MaxDepth << "))\n";
        }
        obj->pc_list->RSSetViewports(static_cast<UINT>(num), vp);
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListRSSetScissorRects(void* self, uintptr_t num, uintptr_t pRects, uintptr_t) {
    static std::atomic<uint64_t> sc_cnt{0};
    const uint64_t n = sc_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list && pRects && num > 0) {
        auto* r = reinterpret_cast<const D3D12_RECT*>(pRects);
        if (TraceEnabled() && n <= 4) {
            std::cerr << "[Blackwall][d3d12_xs] CmdList::RSSetScissorRects(#" << n
                      << ", num=" << num << ", r0=(" << r[0].left << "," << r[0].top
                      << "," << r[0].right << "," << r[0].bottom << "))\n";
        }
        obj->pc_list->RSSetScissorRects(static_cast<UINT>(num), r);
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListOMSetBlendFactor(void* self, uintptr_t pFactor, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        obj->pc_list->OMSetBlendFactor(reinterpret_cast<const FLOAT*>(pFactor));
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListOMSetStencilRef(void* self, uintptr_t stencilRef, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        obj->pc_list->OMSetStencilRef(static_cast<UINT>(stencilRef));
    }
#endif
    return 0;
}
#endif  // _WIN32

intptr_t BLACKWALL_GDK_CALLBACK CmdListSetPipelineState(void* self, uintptr_t pPso, uintptr_t, uintptr_t) {
    g_set_pso_count.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    obj->last_pso_token = static_cast<uint64_t>(pPso);
    if (obj->owner_tdr) {
        obj->owner_tdr->Record(D3D12XBOX_COMMAND_KIND_SET_PIPELINE_STATE, obj->command_list_id,
                               static_cast<uint64_t>(pPso), obj->last_root_signature_token, 0);
    }
    if (DeviceRemovedFor(obj->pc_device, obj->owner_tdr)) return 0;
    if (obj->pc_list && pPso) {
        auto* pso = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pPso);
        if (pso->pc_obj) {
            auto* host_pso = reinterpret_cast<ID3D12PipelineState*>(pso->pc_obj);
            // F8: a sample mask the guest set on this list is carried by a
            // variant of the state the guest selected, because the host keeps the
            // output-merger mask in the pipeline state and has no setter for it.
            if (ExtendedSlotsEnabled() && obj->has_pending_sample_mask && pso->graphics_state) {
                d3d12x::SampleMaskRequest request;
                request.mask = obj->pending_sample_mask;
                const D3D12_GRAPHICS_PIPELINE_STATE_DESC& kept = pso->graphics_state->desc;
                request.sample_count = kept.SampleDesc.Count == 0 ? 1u : kept.SampleDesc.Count;
                request.pixel_shader_present = pso->graphics_state->has_pixel_shader();
                const d3d12x::SampleMaskPlan plan = d3d12x::PlanSampleMaskOverride(request);
                if (plan.action == d3d12x::SampleMaskAction::BindVariant) {
                    if (ID3D12PipelineState* variant = MaskedVariantOf(pso, plan.mask)) {
                        host_pso = variant;
                        g_sample_mask_binds.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        g_sample_mask_refusals.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (plan.action == d3d12x::SampleMaskAction::Drop) {
                    // Said once per state and mask, because a per-draw flood
                    // would hide the first sign of a gap.
                    static std::mutex refused_mutex;
                    static std::vector<std::pair<uintptr_t, uint32_t>> refused;
                    bool first = false;
                    {
                        std::lock_guard<std::mutex> lock(refused_mutex);
                        const auto key = std::make_pair(pPso, plan.mask);
                        if (std::find(refused.begin(), refused.end(), key) == refused.end() &&
                            refused.size() < 64) {
                            refused.push_back(key);
                            first = true;
                        }
                    }
                    if (first) {
                        g_sample_mask_refusals.fetch_add(1, std::memory_order_relaxed);
                        std::cerr << "[Blackwall][d3d12_xs] OMSetSampleMaskX: " << plan.diagnostic
                                  << "\n";
                    }
                }
            }
            obj->pc_list->SetPipelineState(host_pso);
            // F29: binding a state is this shim's evidence that a frame draws with
            // it, and a state the frame draws with is never a cold one. The marks
            // are what a sweep consults, so a state that was built once and never
            // bound is the first to go.
            if (pso->pso_cache_digest != 0 && pso->owner_device_handle != 0) {
                MarkPsoDrawn(pso->owner_device_handle, pso->pso_cache_digest);
            }
            // Remembered so the GPU indirect clamping pass, which binds a state
            // of its own, can put the title's back before `ExecuteIndirect`.
            host_pso->AddRef();
            if (obj->last_pso) obj->last_pso->Release();
            obj->last_pso = host_pso;
        }
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetComputeRootSignature(void* self, uintptr_t pRs, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    obj->last_root_signature_token = static_cast<uint64_t>(pRs);
    if (obj->owner_tdr) {
        obj->owner_tdr->Record(D3D12XBOX_COMMAND_KIND_SET_COMPUTE_ROOT_SIGNATURE,
                               obj->command_list_id, obj->last_pso_token,
                               static_cast<uint64_t>(pRs), 0);
    }
    if (DeviceRemovedFor(obj->pc_device, obj->owner_tdr)) return 0;
    if (obj->pc_list) {
        ID3D12RootSignature* pc_rs = nullptr;
        if (pRs) {
            auto* rs = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pRs);
            pc_rs = reinterpret_cast<ID3D12RootSignature*>(rs->pc_obj);
            obj->bindless_compute_device = rs->bindless_device_handle;
            obj->bindless_compute_rs = rs->bindless_root_sig_handle;
        } else {
            obj->bindless_compute_device = 0;
            obj->bindless_compute_rs = 0;
        }
        obj->pc_list->SetComputeRootSignature(pc_rs);
        // The root arguments of the previous signature do not survive a new
        // one, so what was recorded for them is dropped here.
        if (pc_rs) pc_rs->AddRef();
        if (obj->compute_root_sig) obj->compute_root_sig->Release();
        obj->compute_root_sig = pc_rs;
        obj->compute_root_args.clear();
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetGraphicsRootSignature(void* self, uintptr_t pRs, uintptr_t, uintptr_t) {
    g_set_grs_count.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    obj->last_root_signature_token = static_cast<uint64_t>(pRs);
    if (obj->owner_tdr) {
        obj->owner_tdr->Record(D3D12XBOX_COMMAND_KIND_SET_GRAPHICS_ROOT_SIGNATURE,
                               obj->command_list_id, obj->last_pso_token,
                               static_cast<uint64_t>(pRs), 0);
    }
    if (DeviceRemovedFor(obj->pc_device, obj->owner_tdr)) return 0;
    if (obj->pc_list) {
        ID3D12RootSignature* pc_rs = nullptr;
        if (pRs) {
            auto* rs = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pRs);
            pc_rs = reinterpret_cast<ID3D12RootSignature*>(rs->pc_obj);
            obj->bindless_graphics_device = rs->bindless_device_handle;
            obj->bindless_graphics_rs = rs->bindless_root_sig_handle;
        } else {
            obj->bindless_graphics_device = 0;
            obj->bindless_graphics_rs = 0;
        }
        obj->pc_list->SetGraphicsRootSignature(pc_rs);
        // The root arguments of the previous signature do not survive a new
        // one, so what was recorded for them is dropped here (F76: the
        // speculative page preparation reads exactly this record).
        obj->graphics_root_args.clear();
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetComputeRootDescriptorTable(
    void* self, uintptr_t rootParamIdx, uintptr_t baseDesc, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        D3D12_GPU_DESCRIPTOR_HANDLE h{static_cast<UINT64>(baseDesc)};
        RecordPendingRootTable(obj, static_cast<UINT>(rootParamIdx), h, /*compute=*/true);
        // F10: a table names the resources a shader writes only inside a heap the
        // runner mirrors, so a run that binds one is not one the writeback elision
        // can be trusted for: every shadow then comes back whole.
        if (UavWritebackEnabled()) {
            g_uav_tables_bound.fetch_add(1, std::memory_order_relaxed);
        }
        obj->pc_list->SetComputeRootDescriptorTable(static_cast<UINT>(rootParamIdx), h);
        ComputeRootArgument& arg = TrackedRootArgument(obj, static_cast<UINT>(rootParamIdx), /*compute=*/true);
        arg.kind = 1;
        arg.value = static_cast<UINT64>(baseDesc);
        arg.constants.clear();
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetGraphicsRootDescriptorTable(
    void* self, uintptr_t rootParamIdx, uintptr_t baseDesc, uintptr_t) {
    const uint64_t n = g_set_gdt_count.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (TraceEnabled() && n <= 8) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::SetGraphicsRootDescTable(#" << n
                  << ", param=" << rootParamIdx << ", gpu=0x" << std::hex << baseDesc << std::dec << ")\n";
    }
    if (obj->pc_list) {
        D3D12_GPU_DESCRIPTOR_HANDLE h{static_cast<UINT64>(baseDesc)};
        RecordPendingRootTable(obj, static_cast<UINT>(rootParamIdx), h, /*compute=*/false);
        // F10: see the compute table above.
        if (UavWritebackEnabled()) {
            g_uav_tables_bound.fetch_add(1, std::memory_order_relaxed);
        }
        obj->pc_list->SetGraphicsRootDescriptorTable(static_cast<UINT>(rootParamIdx), h);
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetComputeRoot32BitConstant(
    void* self, uintptr_t rootParamIdx, uintptr_t srcData, uintptr_t destOffset) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        obj->pc_list->SetComputeRoot32BitConstant(
            static_cast<UINT>(rootParamIdx), static_cast<UINT>(srcData), static_cast<UINT>(destOffset));
        const uint32_t value = static_cast<uint32_t>(srcData);
        TrackRootConstants(obj, static_cast<UINT>(rootParamIdx), static_cast<UINT>(destOffset),
                           &value, 1u, /*compute=*/true);
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetGraphicsRoot32BitConstant(
    void* self, uintptr_t rootParamIdx, uintptr_t srcData, uintptr_t destOffset) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        obj->pc_list->SetGraphicsRoot32BitConstant(
            static_cast<UINT>(rootParamIdx), static_cast<UINT>(srcData), static_cast<UINT>(destOffset));
        // F76: the graphics side's record, so a draw's speculative page
        // preparation scans the constants the guest wrote for it too.
        const uint32_t value = static_cast<uint32_t>(srcData);
        TrackRootConstants(obj, static_cast<UINT>(rootParamIdx), static_cast<UINT>(destOffset),
                           &value, 1u, /*compute=*/false);
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetComputeRoot32BitConstants(
    void* self, uintptr_t rootParamIdx, uintptr_t numVals, uintptr_t pSrcData, uintptr_t destOffset) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list && pSrcData) {
        obj->pc_list->SetComputeRoot32BitConstants(
            static_cast<UINT>(rootParamIdx), static_cast<UINT>(numVals),
            reinterpret_cast<const void*>(pSrcData), static_cast<UINT>(destOffset));
        TrackRootConstants(obj, static_cast<UINT>(rootParamIdx), static_cast<UINT>(destOffset),
                           reinterpret_cast<const uint32_t*>(pSrcData),
                           static_cast<UINT>(numVals), /*compute=*/true);
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetGraphicsRoot32BitConstants(
    void* self, uintptr_t rootParamIdx, uintptr_t numVals, uintptr_t pSrcData, uintptr_t destOffset) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list && pSrcData) {
        obj->pc_list->SetGraphicsRoot32BitConstants(
            static_cast<UINT>(rootParamIdx), static_cast<UINT>(numVals),
            reinterpret_cast<const void*>(pSrcData), static_cast<UINT>(destOffset));
        TrackRootConstants(obj, static_cast<UINT>(rootParamIdx), static_cast<UINT>(destOffset),
                           reinterpret_cast<const uint32_t*>(pSrcData),
                           static_cast<UINT>(numVals), /*compute=*/false);
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetComputeRootCBV(void* self, uintptr_t idx, uintptr_t loc, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        obj->pc_list->SetComputeRootConstantBufferView(static_cast<UINT>(idx), static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(loc));
        ComputeRootArgument& arg = TrackedRootArgument(obj, static_cast<UINT>(idx), /*compute=*/true);
        arg.kind = 2;
        arg.value = static_cast<uint64_t>(loc);
        arg.constants.clear();
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetGraphicsRootCBV(void* self, uintptr_t idx, uintptr_t loc, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        obj->pc_list->SetGraphicsRootConstantBufferView(static_cast<UINT>(idx), static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(loc));
        ComputeRootArgument& arg = TrackedRootArgument(obj, static_cast<UINT>(idx), /*compute=*/false);
        arg.kind = 2;
        arg.value = static_cast<uint64_t>(loc);
        arg.constants.clear();
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetComputeRootSRV(void* self, uintptr_t idx, uintptr_t loc, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        obj->pc_list->SetComputeRootShaderResourceView(static_cast<UINT>(idx), static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(loc));
        ComputeRootArgument& arg = TrackedRootArgument(obj, static_cast<UINT>(idx), /*compute=*/true);
        arg.kind = 3;
        arg.value = static_cast<uint64_t>(loc);
        arg.constants.clear();
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetGraphicsRootSRV(void* self, uintptr_t idx, uintptr_t loc, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        obj->pc_list->SetGraphicsRootShaderResourceView(static_cast<UINT>(idx), static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(loc));
        ComputeRootArgument& arg = TrackedRootArgument(obj, static_cast<UINT>(idx), /*compute=*/false);
        arg.kind = 3;
        arg.value = static_cast<uint64_t>(loc);
        arg.constants.clear();
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetComputeRootUAV(void* self, uintptr_t idx, uintptr_t loc, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        // F10: the buffer this root descriptor names may be written by the shader,
        // so the shadow it belongs to has a writeback waiting.
        NoteUavBindingAddress(static_cast<uint64_t>(loc));
        obj->pc_list->SetComputeRootUnorderedAccessView(static_cast<UINT>(idx), static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(loc));
        ComputeRootArgument& arg = TrackedRootArgument(obj, static_cast<UINT>(idx), /*compute=*/true);
        arg.kind = 4;
        arg.value = static_cast<uint64_t>(loc);
        arg.constants.clear();
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetGraphicsRootUAV(void* self, uintptr_t idx, uintptr_t loc, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    // F10: a render target a shader may write through a UAV is a write the
    // writeback has to see, the same as a compute one.
    NoteUavBindingAddress(static_cast<uint64_t>(loc));
    if (obj->pc_list) {
        obj->pc_list->SetGraphicsRootUnorderedAccessView(static_cast<UINT>(idx), static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(loc));
        ComputeRootArgument& arg = TrackedRootArgument(obj, static_cast<UINT>(idx), /*compute=*/false);
        arg.kind = 4;
        arg.value = static_cast<uint64_t>(loc);
        arg.constants.clear();
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListIASetIndexBuffer(void* self, uintptr_t pView, uintptr_t, uintptr_t) {
    const uint64_t n = g_set_ib_count.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (TraceEnabled() && n <= 4 && pView) {
        auto* ib = reinterpret_cast<const D3D12_INDEX_BUFFER_VIEW*>(pView);
        std::cerr << "[Blackwall][d3d12_xs] CmdList::IASetIndexBuffer(#" << n
                  << ", loc=0x" << std::hex << ib->BufferLocation << std::dec
                  << ", size=" << ib->SizeInBytes << ", fmt=" << ib->Format << ")\n";
    }
    if (obj->pc_list) {
        obj->pc_list->IASetIndexBuffer(reinterpret_cast<const D3D12_INDEX_BUFFER_VIEW*>(pView));
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListIASetVertexBuffers(
    void* self, uintptr_t startSlot, uintptr_t numViews, uintptr_t pViews) {
    const uint64_t n = g_set_vb_count.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (TraceEnabled() && n <= 4 && pViews && numViews > 0) {
        auto* vb = reinterpret_cast<const D3D12_VERTEX_BUFFER_VIEW*>(pViews);
        std::cerr << "[Blackwall][d3d12_xs] CmdList::IASetVertexBuffers(#" << n
                  << ", start=" << startSlot << ", num=" << numViews
                  << ", vb0=(loc=0x" << std::hex << vb[0].BufferLocation << std::dec
                  << ", size=" << vb[0].SizeInBytes << ", stride=" << vb[0].StrideInBytes << "))\n";
    }
    if (obj->pc_list) {
        obj->pc_list->IASetVertexBuffers(
            static_cast<UINT>(startSlot), static_cast<UINT>(numViews),
            reinterpret_cast<const D3D12_VERTEX_BUFFER_VIEW*>(pViews));
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListOMSetRenderTargets(
    void* self, uintptr_t numRTVs, uintptr_t pRTVs, uintptr_t singleHandle, uintptr_t pDSV) {
    const uint64_t n = g_om_set_rt_count.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (TraceEnabled() && n <= 6) {
        uintptr_t rtv0 = (pRTVs && numRTVs > 0) ? reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE*>(pRTVs)[0].ptr : 0;
        uintptr_t dsv0 = pDSV ? reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE*>(pDSV)->ptr : 0;
        std::cerr << "[Blackwall][d3d12_xs] CmdList::OMSetRenderTargets(#" << n
                  << ", num=" << numRTVs << ", rtv0=0x" << std::hex << rtv0
                  << ", single=" << singleHandle << ", dsv=0x" << dsv0 << std::dec << ")\n";
    }
    if (obj->pc_list && obj->pc_device) {
        // F56: use thread-local CPU-only RTV/DSV staging heaps to eliminate mutex
        // contention on OMSetRenderTargets across 8+ recording threads. The command
        // list copies the descriptors when it records them, so the staging heaps only
        // need to survive until the next Submit.
        const D3D12_CPU_DESCRIPTOR_HANDLE* src_rtvs = numRTVs > 0 ? reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE*>(pRTVs) : nullptr;
        const D3D12_CPU_DESCRIPTOR_HANDLE* src_dsv = pDSV ? reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE*>(pDSV) : nullptr;

        D3D12_CPU_DESCRIPTOR_HANDLE* dst_rtvs = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE dst_dsv = {};
        bool dsv_staged = false;

        if (src_rtvs) {
            auto& rtv_ring = GetThreadRTVRing(512, obj->pc_device);
            const uint32_t capacity = rtv_ring.capacity();
            if (capacity > 0) {
                auto run = rtv_ring.Allocate(static_cast<uint32_t>(numRTVs));
                // Stage only a run that served every target: a run the ring could
                // not serve in full would hand the list fewer targets than the
                // title asked for, so the originals go through untouched instead.
                if (run.count == static_cast<uint32_t>(numRTVs)) {
                    dst_rtvs = new D3D12_CPU_DESCRIPTOR_HANDLE[run.count];
                    const SIZE_T increment =
                        obj->pc_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                    for (uint32_t i = 0; i < run.count; ++i) {
                        // A run that wrapped is two stretches of the ring, so each
                        // handle is placed by its own slot index, not by a base
                        // plus i that would run past the heap's end.
                        const uint32_t slot = (run.first_slot + i) % capacity;
                        dst_rtvs[i] = g_thread_rtv_start;
                        dst_rtvs[i].ptr += static_cast<SIZE_T>(slot) * increment;
                        obj->pc_device->CopyDescriptorsSimple(1, dst_rtvs[i], src_rtvs[i], D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                    }
                }
            }
        }
        if (src_dsv) {
            auto& dsv_ring = GetThreadDSVRing(128, obj->pc_device);
            if (dsv_ring.capacity() > 0) {
                auto run = dsv_ring.Allocate(1);
                if (run.count == 1) {
                    dst_dsv = g_thread_dsv_start;
                    dst_dsv.ptr += static_cast<SIZE_T>(run.first_slot) * obj->pc_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
                    obj->pc_device->CopyDescriptorsSimple(1, dst_dsv, *src_dsv, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
                    dsv_staged = true;
                }
            }
        }

        obj->pc_list->OMSetRenderTargets(
            static_cast<UINT>(numRTVs),
            dst_rtvs ? dst_rtvs : src_rtvs,
            static_cast<BOOL>(singleHandle != 0),
            src_dsv ? (dsv_staged ? &dst_dsv : src_dsv) : nullptr);

        delete[] dst_rtvs;
    }
#endif
    return 0;
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListClearDepthStencilView(
    void* self, uintptr_t dsv, uintptr_t flags, uintptr_t depthBits, uintptr_t stencil,
    uintptr_t numRects, uintptr_t pRects) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        D3D12_CPU_DESCRIPTOR_HANDLE h{static_cast<SIZE_T>(dsv)};
        // Note: on Win64 ABI float arg3 is passed in XMM3; use ClearDepthStencilView with
        // depth=1.0f fallback unless we capture XMM3 in a typed signature below.
        (void)depthBits;
        obj->pc_list->ClearDepthStencilView(
            h, static_cast<D3D12_CLEAR_FLAGS>(flags), 1.0f, static_cast<UINT8>(stencil),
            static_cast<UINT>(numRects), reinterpret_cast<const D3D12_RECT*>(pRects));
    }
#endif
    return 0;
}
void BLACKWALL_GDK_CALLBACK CmdListClearDepthStencilViewTyped(
    void* self, uintptr_t dsv, uint32_t flags, float depth, uint8_t stencil,
    uint32_t numRects, const void* pRects) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj->pc_list) {
        D3D12_CPU_DESCRIPTOR_HANDLE h{static_cast<SIZE_T>(dsv)};
        obj->pc_list->ClearDepthStencilView(
            h, static_cast<D3D12_CLEAR_FLAGS>(flags), depth, stencil,
            static_cast<UINT>(numRects), reinterpret_cast<const D3D12_RECT*>(pRects));
    }
#endif
}
void BLACKWALL_GDK_CALLBACK CmdListClearRenderTargetViewTyped(
    void* self, uintptr_t rtv, const float* colorRgba, uint32_t numRects, const void* pRects) {
    const uint64_t n = g_clear_rtv_count.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (TraceEnabled() && n <= 5 && colorRgba) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::ClearRTV(#" << n
                  << ", rtv=0x" << std::hex << rtv << std::dec
                  << ", rgba=(" << colorRgba[0] << "," << colorRgba[1] << "," << colorRgba[2] << "," << colorRgba[3]
                  << "), rects=" << numRects << ")\n";
    }
    if (obj->pc_list && colorRgba) {
        D3D12_CPU_DESCRIPTOR_HANDLE h{static_cast<SIZE_T>(rtv)};
        obj->pc_list->ClearRenderTargetView(
            h, colorRgba, static_cast<UINT>(numRects), reinterpret_cast<const D3D12_RECT*>(pRects));
    }
#endif
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListNoop(void*, uintptr_t, uintptr_t, uintptr_t) { return 0; }

// Stage F78: the PIX3 markers a title writes on a command list. The payload is
// decoded into the pass name it carries and, with `BLACKWALL_PIX3_EVENTS=1`,
// journalled into the pass breadcrumb ring a crash report carries; with
// `BLACKWALL_PIX3_TIMING=1` a BeginEvent brackets a pass with two timestamp
// queries recorded into the host list and the queue resolves them at the
// submission. Both switches are off by default (class B), so a title that
// labels its passes sees nothing change. A payload the decoder cannot explain
// is dropped, never shown as a name.
intptr_t Pix3ListMarker(void* self, uintptr_t metadata, uintptr_t data, uintptr_t size,
                        blackwall::gpu::pix3::EventKind kind) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj == nullptr) return 0;
    // Both switches off is the no-op the slots were before this stage: no
    // decode, no journal, no cost beyond the two cached switch reads.
    const bool events = blackwall::gpu::pix3::EventsEnabled();
    const bool timing = blackwall::gpu::pix3::TimingEnabled();
    if (!events && !timing) return 0;
    blackwall::gpu::pix3::DecodedEvent decoded;
    const bool decoded_ok = blackwall::gpu::pix3::Decode(
        static_cast<uint32_t>(metadata), reinterpret_cast<const void*>(data),
        static_cast<size_t>(size), kind, &decoded);
    if (!decoded_ok && kind != blackwall::gpu::pix3::EventKind::End) {
        // An EndEvent carries no payload of its own; anything else the decoder
        // cannot explain is dropped, never shown as a name.
        return 0;
    }
    if (decoded_ok && events) {
        // The breadcrumb journal is the events switch's answer alone; the
        // timing switch brackets passes whether or not the names are
        // journalled, so either switch works on its own.
        blackwall::gpu::pix3::AppendPassBreadcrumb(
            blackwall::gpu::passes::QueueKindName(obj->pix3_queue_kind), decoded.name);
    }
    if (!timing) return 0;
    auto& profiler = blackwall::gpu::passes::GpuPassProfiler::Global();
    const bool takes_queries =
        obj->pc_list != nullptr &&
        (obj->pix3_queue_kind == blackwall::gpu::passes::QueueKind::Direct ||
         obj->pix3_queue_kind == blackwall::gpu::passes::QueueKind::Compute);
    if (kind == blackwall::gpu::pix3::EventKind::Begin) {
        const blackwall::gpu::passes::SlotPair pair =
            profiler.BeginTimedPass(obj->pc_device, decoded.name, takes_queries);
        auto* journal = profiler.JournalFor(obj);
        if (journal == nullptr) return 0;
        if (pair.begin == blackwall::gpu::passes::kNoQuerySlot) {
            // Untimed by allocation: the pass keeps its name in the breakdown.
            journal->BeginPassWithSlots(decoded.name, blackwall::gpu::passes::SlotPair{});
            return 0;
        }
        auto* heap = static_cast<ID3D12QueryHeap*>(profiler.QueryHeapFor(obj->pc_device));
        if (heap != nullptr) {
            obj->pc_list->EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, pair.begin);
        }
        journal->BeginPassWithSlots(decoded.name, pair);
    } else if (kind == blackwall::gpu::pix3::EventKind::End) {
        auto* journal = profiler.JournalFor(obj);
        if (journal == nullptr) return 0;
        const auto closed = journal->ClosePass();
        if (closed && closed->begin_slot != blackwall::gpu::passes::kNoQuerySlot) {
            auto* heap = static_cast<ID3D12QueryHeap*>(profiler.QueryHeapFor(obj->pc_device));
            if (heap != nullptr) {
                obj->pc_list->EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, closed->end_slot);
            }
        }
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListSetMarker(void* self, uintptr_t metadata, uintptr_t data,
                                                 uintptr_t size) {
    return Pix3ListMarker(self, metadata, data, size, blackwall::gpu::pix3::EventKind::Marker);
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListBeginEvent(void* self, uintptr_t metadata, uintptr_t data,
                                                  uintptr_t size) {
    return Pix3ListMarker(self, metadata, data, size, blackwall::gpu::pix3::EventKind::Begin);
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListEndEvent(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return Pix3ListMarker(self, 0, 0, 0, blackwall::gpu::pix3::EventKind::End);
}
intptr_t BLACKWALL_GDK_CALLBACK CmdListFlushPipelineX(void* self, uintptr_t flags, uintptr_t address, uintptr_t value) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::FlushPipelineX(self=" << self << ", flags=0x" << std::hex
                  << flags << ", addr=0x" << address << ", val=0x" << value << std::dec << ")\n";
    }
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (obj && obj->pc_list) {
        D3D12_RESOURCE_BARRIER uav_barrier{};
        uav_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav_barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uav_barrier.UAV.pResource = nullptr;
        obj->pc_list->ResourceBarrier(1, &uav_barrier);
    }
#endif
    return 0;
}
// F8: OMSetSampleMaskX. The host keeps the output-merger mask in the pipeline
// state, so the mask a guest sets here is bound with a masked variant of the
// state at the next SetPipelineState. Nothing is recorded on the host list.
intptr_t BLACKWALL_GDK_CALLBACK CmdListOMSetSampleMaskX(void* self, uintptr_t mask, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj) return 0;
    obj->has_pending_sample_mask = true;
    obj->pending_sample_mask = static_cast<uint32_t>(mask);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::OMSetSampleMaskX(mask=0x" << std::hex
                  << obj->pending_sample_mask << std::dec << ")\n";
    }
#endif
    return 0;
}

// F8: WriteValueImmediate. The value is recorded on the list and applied on the
// queue that submits it, after everything that submission recorded, which is
// where the console's bottom-of-pipe write runs.
intptr_t BLACKWALL_GDK_CALLBACK CmdListWriteValueImmediate(
    void* self, uintptr_t address, uintptr_t value, uintptr_t word) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj || !ExtendedSlotsEnabled()) return static_cast<intptr_t>(E_NOTIMPL);
    d3d12x::BottomOfPipeCommand command;
    switch (static_cast<uint32_t>(word)) {
        case kConsoleWord64:
            command.op = d3d12x::BottomOfPipeOp::Write64;
            break;
        case kConsoleWordTimestamp:
            command.op = d3d12x::BottomOfPipeOp::Timestamp;
            break;
        default:
            command.op = d3d12x::BottomOfPipeOp::Write32;
            break;
    }
    command.address = address;
    command.value = value;
    XboxD3D12ResourceProxy* owner = nullptr;
    uint64_t offset = 0;
    command.address_resolves = ResolveBottomOfPipeAddress(address, &owner, &offset);
    obj->bottom_of_pipe.push_back(command);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::WriteValueImmediate("
                  << d3d12x::BottomOfPipeOpName(command.op) << ", addr=0x" << std::hex << address
                  << ", val=0x" << value << std::dec
                  << ", resolves=" << command.address_resolves << ")\n";
    }
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// F8: WaitOnAddress. A wait is ordered on the submitting queue, before the lists
// it arrived with, and is honoured only for a value a queued write armed.
intptr_t BLACKWALL_GDK_CALLBACK CmdListWaitOnAddress(
    void* self, uintptr_t address, uintptr_t value, uintptr_t word) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj || !ExtendedSlotsEnabled()) return static_cast<intptr_t>(E_NOTIMPL);
    d3d12x::BottomOfPipeCommand command;
    command.op = static_cast<uint32_t>(word) == kConsoleWord64 ? d3d12x::BottomOfPipeOp::Wait64
                                                              : d3d12x::BottomOfPipeOp::Wait32;
    command.address = address;
    command.value = value;
    XboxD3D12ResourceProxy* owner = nullptr;
    uint64_t offset = 0;
    command.address_resolves = ResolveBottomOfPipeAddress(address, &owner, &offset);
    obj->bottom_of_pipe.push_back(command);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::WaitOnAddress("
                  << d3d12x::BottomOfPipeOpName(command.op) << ", addr=0x" << std::hex << address
                  << ", val=0x" << value << std::dec
                  << ", resolves=" << command.address_resolves << ")\n";
    }
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK CmdListTracedSlot(void*, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    // Stage CORE-E3: an extended command-list slot, counted and answered
    // `E_NOTIMPL`.
    RecordVtableProbe(D3D12XBOX_VTABLE_INTERFACE_GRAPHICS_COMMAND_LIST, static_cast<uint32_t>(Slot));
    if (TraceEnabled()) {
        std::ostringstream line;
        line << "[Blackwall][d3d12_xs] XboxID3D12GraphicsCommandList::vtable[" << Slot
             << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
             << ", caller=0x" << reinterpret_cast<uintptr_t>(BLACKWALL_RETURN_ADDRESS())
             << std::dec << ") -> E_NOTIMPL";
#if defined(_WIN32)
        // Unknown slot: show what a pointer argument refers to, to help identify it.
        MEMORY_BASIC_INFORMATION mbi = {};
        if (a1 > 0x10000 && VirtualQuery(reinterpret_cast<void*>(a1), &mbi, sizeof(mbi)) &&
            mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
            a1 + 0x80 <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
            line << " [a1:" << std::hex;
            for (int i = 0; i < 16; ++i) {
                uint64_t q = 0;
                std::memcpy(&q, reinterpret_cast<const void*>(a1 + i * 8), 8);
                line << ' ' << q;
            }
            line << std::dec << ']';
        }
#endif
        line << "\n";
        std::cerr << line.str();
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}
template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeCmdListVtable(std::index_sequence<Is...>) {
    return {&CmdListQueryInterface, &CmdListAddRef, &CmdListRelease, &CmdListTracedSlot<static_cast<int>(Is + 3)>...};
}
// ID3D12GraphicsCommandList::CopyTiles. The tiles the region names are copied
// from a buffer that has to hold a 64 KiB tile for each of them, so a region and
// a buffer offset that do not fit together are refused rather than handed to the
// driver, which reports them far from the title code that asked.
intptr_t BLACKWALL_GDK_CALLBACK CmdListCopyTiles(
    void* self, uintptr_t pTiledResource, uintptr_t pStart, uintptr_t pSize, uintptr_t pBuffer,
    uintptr_t buffer_offset, uintptr_t flags) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* tiled_res = reinterpret_cast<XboxD3D12ResourceProxy*>(pTiledResource);
    auto* buffer = reinterpret_cast<XboxD3D12ResourceProxy*>(pBuffer);
    if (!obj || !obj->pc_list || !tiled_res || !tiled_res->pc_res || !buffer || !buffer->pc_res) {
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    const auto* start = reinterpret_cast<const D3D12_TILED_RESOURCE_COORDINATE*>(pStart);
    const auto* size = reinterpret_cast<const D3D12_TILE_REGION_SIZE*>(pSize);
    if (!start || !size) return static_cast<intptr_t>(E_INVALIDARG);
    if (tiled_res->tiled) {
        blackwall::gpu::xg::TileCoordinate coordinate;
        coordinate.x = start->X;
        coordinate.y = start->Y;
        coordinate.z = start->Z;
        coordinate.subresource = start->Subresource;
        blackwall::gpu::xg::TileRegionSize region;
        region.use_box = size->UseBox != 0;
        region.num_tiles = size->NumTiles;
        region.width = size->Width;
        region.height = size->Height;
        region.depth = size->Depth;
        blackwall::gpu::xg::TileRegion resolved;
        if (!blackwall::gpu::xg::ResolveTileRegion(tiled_res->tiled->tiling.data(),
                                                   static_cast<uint32_t>(
                                                       tiled_res->tiled->tiling.size()),
                                                   coordinate, region, &resolved)) {
            g_tile_copy_refusals.fetch_add(1, std::memory_order_relaxed);
            return static_cast<intptr_t>(E_INVALIDARG);
        }
        // A tile is the device's own 64 KiB of the buffer the copy reads.
        const uint64_t bytes = static_cast<uint64_t>(resolved.tile_count) * 65536ull;
        const uint64_t offset = static_cast<uint64_t>(buffer_offset);
        const uint64_t buffer_bytes = buffer->pc_res->GetDesc().Width;
        if (offset > buffer_bytes || bytes > buffer_bytes - offset) {
            g_tile_copy_refusals.fetch_add(1, std::memory_order_relaxed);
            return static_cast<intptr_t>(E_INVALIDARG);
        }
    }
    obj->pc_list->CopyTiles(
        tiled_res->pc_res, start, size, buffer->pc_res, static_cast<UINT64>(buffer_offset),
        static_cast<D3D12_TILE_COPY_FLAGS>(flags));
    g_tile_copies.fetch_add(1, std::memory_order_relaxed);
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ---------------------------------------------------------------------------
// F28: the COM command-list slots a console title reaches that the shared
// prefix did not wire. Each one is a thin forwarder: the console argument list
// is the host's own for these methods, and the only translation is a guest
// resource, heap or state object behind a proxy becoming the host object it
// wraps. A host interface the adapter does not offer answers E_NOTIMPL instead
// of forwarding to a null pointer.
// ---------------------------------------------------------------------------
#if defined(_WIN32)
// The host interface a console command list is asked for. A later-interface
// method (DXR, mesh, shading rate, enhanced barriers) exists only when the host
// exposes that interface, so a missing one is a refusal rather than a crash.
template <typename T>
T* HostListInterface(ID3D12GraphicsCommandList* list) {
    if (!list) return nullptr;
    T* out = nullptr;
    if (FAILED(list->QueryInterface(__uuidof(T), reinterpret_cast<void**>(&out)))) return nullptr;
    return out;
}

// The host resource a console resource handle names. A handle the shim did not
// make is passed through, so a caller holding a real host resource still works.
ID3D12Resource* HostResourceOf(uintptr_t handle) {
    if (handle == 0) return nullptr;
    auto* proxy = reinterpret_cast<XboxD3D12ResourceProxy*>(handle);
    if (proxy->lpVtbl != kXboxResourceProxyVtbl.data()) return reinterpret_cast<ID3D12Resource*>(handle);
    return proxy->pc_res;
}

ID3D12QueryHeap* HostQueryHeapOf(uintptr_t handle) {
    if (handle == 0) return nullptr;
    auto* proxy = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(handle);
    if (proxy->lpVtbl != kXboxSimpleObjProxyVtbl.data()) return reinterpret_cast<ID3D12QueryHeap*>(handle);
    return reinterpret_cast<ID3D12QueryHeap*>(proxy->pc_obj);
}
#endif

// ID3D12GraphicsCommandList::ResolveSubresource.
intptr_t BLACKWALL_GDK_CALLBACK CmdListResolveSubresource(
    void* self, uintptr_t pDst, uintptr_t dstSubresource, uintptr_t pSrc,
    uintptr_t srcSubresource, uintptr_t format, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    ID3D12Resource* dst = HostResourceOf(pDst);
    ID3D12Resource* src = HostResourceOf(pSrc);
    if (!obj || !obj->pc_list || !dst || !src) return static_cast<intptr_t>(E_INVALIDARG);
    obj->pc_list->ResolveSubresource(dst, static_cast<UINT>(dstSubresource), src,
                                    static_cast<UINT>(srcSubresource),
                                    static_cast<DXGI_FORMAT>(format));
    return 0;
#else
    (void)self; (void)pDst; (void)dstSubresource; (void)pSrc; (void)srcSubresource; (void)format;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12GraphicsCommandList::ExecuteBundle. A bundle is recorded on a list made
// of the bundle allocator type; the host executes it into the parent list, which
// is what the console call does.
intptr_t BLACKWALL_GDK_CALLBACK CmdListExecuteBundle(void* self, uintptr_t pList, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* bundle = reinterpret_cast<XboxD3D12GraphicsCommandListProxy*>(pList);
    if (!obj || !obj->pc_list || !bundle || !bundle->pc_list) {
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    obj->pc_list->ExecuteBundle(bundle->pc_list);
    return 0;
#else
    (void)self; (void)pList;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// The query pair and the resolve: a console query heap is a host query heap
// behind a proxy, so only the handle is translated.
intptr_t BLACKWALL_GDK_CALLBACK CmdListBeginQuery(
    void* self, uintptr_t pHeap, uintptr_t type, uintptr_t index, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    ID3D12QueryHeap* heap = HostQueryHeapOf(pHeap);
    if (!obj || !obj->pc_list || !heap) return static_cast<intptr_t>(E_INVALIDARG);
    obj->pc_list->BeginQuery(heap, static_cast<D3D12_QUERY_TYPE>(type), static_cast<UINT>(index));
    return 0;
#else
    (void)self; (void)pHeap; (void)type; (void)index;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListEndQuery(
    void* self, uintptr_t pHeap, uintptr_t type, uintptr_t index, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    ID3D12QueryHeap* heap = HostQueryHeapOf(pHeap);
    if (!obj || !obj->pc_list || !heap) return static_cast<intptr_t>(E_INVALIDARG);
    obj->pc_list->EndQuery(heap, static_cast<D3D12_QUERY_TYPE>(type),
                           static_cast<UINT>(index));
    return 0;
#else
    (void)self; (void)pHeap; (void)type; (void)index;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListResolveQueryData(
    void* self, uintptr_t pHeap, uintptr_t type, uintptr_t start, uintptr_t count,
    uintptr_t pDst, uintptr_t alignedOffset) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    ID3D12QueryHeap* heap = HostQueryHeapOf(pHeap);
    ID3D12Resource* dst = HostResourceOf(pDst);
    if (!obj || !obj->pc_list || !heap || !dst) return static_cast<intptr_t>(E_INVALIDARG);
    obj->pc_list->ResolveQueryData(heap, static_cast<D3D12_QUERY_TYPE>(type),
                                  static_cast<UINT>(start), static_cast<UINT>(count), dst,
                                  static_cast<UINT64>(alignedOffset));
    return 0;
#else
    (void)self; (void)pHeap; (void)type; (void)start; (void)count; (void)pDst; (void)alignedOffset;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12GraphicsCommandList::SetPredication.
intptr_t BLACKWALL_GDK_CALLBACK CmdListSetPredication(
    void* self, uintptr_t pBuffer, uintptr_t offset, uintptr_t operation, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj || !obj->pc_list) return static_cast<intptr_t>(E_INVALIDARG);
    obj->pc_list->SetPredication(HostResourceOf(pBuffer), static_cast<UINT64>(offset),
                                 static_cast<D3D12_PREDICATION_OP>(operation));
    return 0;
#else
    (void)self; (void)pBuffer; (void)offset; (void)operation;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// The two unordered-access clears and DiscardResource.
intptr_t BLACKWALL_GDK_CALLBACK CmdListClearUnorderedAccessViewUint(
    void* self, uintptr_t viewGpu, uintptr_t viewCpu, uintptr_t pRes, uintptr_t pValues,
    uintptr_t numRects, uintptr_t pRects) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    gpu.ptr = static_cast<UINT64>(viewGpu);
    cpu.ptr = static_cast<SIZE_T>(viewCpu);
    if (!obj || !obj->pc_list || !pValues) return static_cast<intptr_t>(E_INVALIDARG);
    obj->pc_list->ClearUnorderedAccessViewUint(
        gpu, cpu, HostResourceOf(pRes), reinterpret_cast<const UINT*>(pValues),
        static_cast<UINT>(numRects), reinterpret_cast<const D3D12_RECT*>(pRects));
    return 0;
#else
    (void)self; (void)viewGpu; (void)viewCpu; (void)pRes; (void)pValues; (void)numRects; (void)pRects;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListClearUnorderedAccessViewFloat(
    void* self, uintptr_t viewGpu, uintptr_t viewCpu, uintptr_t pRes, uintptr_t pValues,
    uintptr_t numRects, uintptr_t pRects) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    gpu.ptr = static_cast<UINT64>(viewGpu);
    cpu.ptr = static_cast<SIZE_T>(viewCpu);
    if (!obj || !obj->pc_list || !pValues) return static_cast<intptr_t>(E_INVALIDARG);
    obj->pc_list->ClearUnorderedAccessViewFloat(
        gpu, cpu, HostResourceOf(pRes), reinterpret_cast<const FLOAT*>(pValues),
        static_cast<UINT>(numRects), reinterpret_cast<const D3D12_RECT*>(pRects));
    return 0;
#else
    (void)self; (void)viewGpu; (void)viewCpu; (void)pRes; (void)pValues; (void)numRects; (void)pRects;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListDiscardResource(
    void* self, uintptr_t pRes, uintptr_t pRegion, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    ID3D12Resource* res = HostResourceOf(pRes);
    if (!obj || !obj->pc_list || !res) return static_cast<intptr_t>(E_INVALIDARG);
    obj->pc_list->DiscardResource(res, reinterpret_cast<const D3D12_DISCARD_REGION*>(pRegion));
    return 0;
#else
    (void)self; (void)pRes; (void)pRegion;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// A render pass is one host render pass: the console's description is the
// host's, and every render target and depth view is a host descriptor handle.
intptr_t BLACKWALL_GDK_CALLBACK CmdListBeginRenderPass(
    void* self, uintptr_t numRts, uintptr_t pRtDescs, uintptr_t pDsDesc, uintptr_t rtFlags) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList4>(obj ? obj->pc_list : nullptr);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    if (numRts != 0 && !pRtDescs) {
        list->Release();
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    list->BeginRenderPass(
        static_cast<UINT>(numRts),
        reinterpret_cast<const D3D12_RENDER_PASS_RENDER_TARGET_DESC*>(pRtDescs),
        reinterpret_cast<const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*>(pDsDesc),
        static_cast<D3D12_RENDER_PASS_FLAGS>(rtFlags));
    list->Release();
    return 0;
#else
    (void)self; (void)numRts; (void)pRtDescs; (void)pDsDesc; (void)rtFlags;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListEndRenderPass(void* self, uintptr_t, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList4>(obj ? obj->pc_list : nullptr);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    list->EndRenderPass();
    list->Release();
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// OMSetDepthBounds takes two floats. The proxy is declared with the float
// parameters the caller passes in XMM registers, because a uintptr_t signature
// would read the integer registers and see nothing.
intptr_t BLACKWALL_GDK_CALLBACK CmdListOMSetDepthBounds(
    void* self, float min_bound, float max_bound, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList1>(obj ? obj->pc_list : nullptr);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    list->OMSetDepthBounds(min_bound, max_bound);
    list->Release();
    return 0;
#else
    (void)self; (void)min_bound; (void)max_bound;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListResolveSubresourceRegion(
    void* self, uintptr_t pDst, uintptr_t dstSub, uintptr_t dstX, uintptr_t dstY,
    uintptr_t pSrc, uintptr_t srcSub, uintptr_t pSrcRect, uintptr_t format, uintptr_t mode) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList1>(obj ? obj->pc_list : nullptr);
    ID3D12Resource* dst = HostResourceOf(pDst);
    ID3D12Resource* src = HostResourceOf(pSrc);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    if (!dst || !src) {
        list->Release();
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    list->ResolveSubresourceRegion(dst, static_cast<UINT>(dstSub), static_cast<UINT>(dstX),
                                  static_cast<UINT>(dstY), src, static_cast<UINT>(srcSub),
                                  reinterpret_cast<D3D12_RECT*>(pSrcRect),
                                  static_cast<DXGI_FORMAT>(format),
                                  static_cast<D3D12_RESOLVE_MODE>(mode));
    list->Release();
    return 0;
#else
    (void)self; (void)pDst; (void)dstSub; (void)dstX; (void)dstY; (void)pSrc; (void)srcSub;
    (void)pSrcRect; (void)format; (void)mode;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// The DXR command-list group. Every address in a build description is already a
// host GPU virtual address, because the resources it names are host resources,
// so the description is forwarded unchanged once the list is known to expose
// ID3D12GraphicsCommandList4.
intptr_t BLACKWALL_GDK_CALLBACK CmdListBuildRaytracingAccelerationStructure(
    void* self, uintptr_t pDesc, uintptr_t numPostbuild, uintptr_t pPostbuild) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList4>(obj ? obj->pc_list : nullptr);
    if (!list || !pDesc) {
        if (list) list->Release();
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    list->BuildRaytracingAccelerationStructure(
        reinterpret_cast<const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*>(pDesc),
        static_cast<UINT>(numPostbuild),
        reinterpret_cast<const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*>(
            pPostbuild));
    list->Release();
    return 0;
#else
    (void)self; (void)pDesc; (void)numPostbuild; (void)pPostbuild;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListEmitRaytracingAccelerationStructurePostbuildInfo(
    void* self, uintptr_t pDesc, uintptr_t num, uintptr_t pSrc) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList4>(obj ? obj->pc_list : nullptr);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    if (pDesc == 0) {
        list->Release();
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    list->EmitRaytracingAccelerationStructurePostbuildInfo(
        reinterpret_cast<const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*>(pDesc),
        static_cast<UINT>(num), reinterpret_cast<const D3D12_GPU_VIRTUAL_ADDRESS*>(pSrc));
    list->Release();
    return 0;
#else
    (void)self; (void)pDesc; (void)num; (void)pSrc;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListCopyRaytracingAccelerationStructure(
    void* self, uintptr_t dst, uintptr_t src, uintptr_t mode, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList4>(obj ? obj->pc_list : nullptr);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    if (dst == 0 || src == 0) {
        list->Release();
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    list->CopyRaytracingAccelerationStructure(
        static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(dst),
        static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(src),
        static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE>(mode));
    list->Release();
    return 0;
#else
    (void)self; (void)dst; (void)src; (void)mode;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListSetPipelineState1(
    void* self, uintptr_t pStateObject, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList4>(obj ? obj->pc_list : nullptr);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    if (pStateObject == 0) {
        list->Release();
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    auto* state = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pStateObject);
    ID3D12StateObject* host = nullptr;
    if (state && state->lpVtbl == kXboxSimpleObjProxyVtbl.data()) {
        host = reinterpret_cast<ID3D12StateObject*>(state->pc_obj);
    } else {
        host = reinterpret_cast<ID3D12StateObject*>(pStateObject);
    }
    list->SetPipelineState1(host);
    list->Release();
    return 0;
#else
    (void)self; (void)pStateObject;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListDispatchRays(
    void* self, uintptr_t pDesc, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList4>(obj ? obj->pc_list : nullptr);
    if (!list || !pDesc) {
        if (list) list->Release();
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    list->DispatchRays(reinterpret_cast<const D3D12_DISPATCH_RAYS_DESC*>(pDesc));
    list->Release();
    return 0;
#else
    (void)self; (void)pDesc;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListRSSetShadingRate(
    void* self, uintptr_t base, uintptr_t pCombiners, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList5>(obj ? obj->pc_list : nullptr);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    list->RSSetShadingRate(static_cast<D3D12_SHADING_RATE>(base),
                           reinterpret_cast<const D3D12_SHADING_RATE_COMBINER*>(pCombiners));
    list->Release();
    return 0;
#else
    (void)self; (void)base; (void)pCombiners;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK CmdListRSSetShadingRateImage(
    void* self, uintptr_t pImage, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList5>(obj ? obj->pc_list : nullptr);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    list->RSSetShadingRateImage(HostResourceOf(pImage));
    list->Release();
    return 0;
#else
    (void)self; (void)pImage;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12GraphicsCommandList6::DispatchMesh. The groups are the console's own
// three counts, and a host without mesh-shader support answers E_NOTIMPL rather
// than issuing a dispatch the adapter cannot run.
intptr_t BLACKWALL_GDK_CALLBACK CmdListDispatchMesh(
    void* self, uintptr_t x, uintptr_t y, uintptr_t z, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList6>(obj ? obj->pc_list : nullptr);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    list->DispatchMesh(static_cast<UINT>(x), static_cast<UINT>(y), static_cast<UINT>(z));
    list->Release();
    return 0;
#else
    (void)self; (void)x; (void)y; (void)z;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12GraphicsCommandList7::Barrier. The enhanced barrier groups are the
// host's own shape, so only the resources inside them are translated: a console
// texture or buffer barrier names a proxy, and the host barrier must name the
// resource behind it.
intptr_t BLACKWALL_GDK_CALLBACK CmdListEnhancedBarrier(
    void* self, uintptr_t numGroups, uintptr_t pGroups, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    auto* list = HostListInterface<ID3D12GraphicsCommandList7>(obj ? obj->pc_list : nullptr);
    if (!list) return static_cast<intptr_t>(E_NOTIMPL);
    const auto* groups = reinterpret_cast<const D3D12_BARRIER_GROUP*>(pGroups);
    if (!groups || numGroups == 0) {
        list->Release();
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    std::vector<D3D12_BARRIER_GROUP> translated(numGroups);
    std::vector<std::vector<D3D12_TEXTURE_BARRIER>> textures(numGroups);
    std::vector<std::vector<D3D12_BUFFER_BARRIER>> buffers(numGroups);
    for (uintptr_t g = 0; g < numGroups; ++g) {
        translated[g] = groups[g];
        if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[g].pTextureBarriers) {
            textures[g].assign(groups[g].pTextureBarriers,
                               groups[g].pTextureBarriers + groups[g].NumBarriers);
            for (D3D12_TEXTURE_BARRIER& barrier : textures[g]) {
                barrier.pResource = HostResourceOf(
                    reinterpret_cast<uintptr_t>(barrier.pResource));
            }
            translated[g].pTextureBarriers = textures[g].data();
        } else if (groups[g].Type == D3D12_BARRIER_TYPE_BUFFER && groups[g].pBufferBarriers) {
            buffers[g].assign(groups[g].pBufferBarriers,
                              groups[g].pBufferBarriers + groups[g].NumBarriers);
            for (D3D12_BUFFER_BARRIER& barrier : buffers[g]) {
                barrier.pResource = HostResourceOf(
                    reinterpret_cast<uintptr_t>(barrier.pResource));
            }
            translated[g].pBufferBarriers = buffers[g].data();
        }
    }
    list->Barrier(static_cast<UINT>(numGroups), translated.data());
    list->Release();
    return 0;
#else
    (void)self; (void)numGroups; (void)pGroups;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// The console's GPU WaitForValue. It is the same bottom-of-pipe wait the
// WaitOnAddress slot records, with the addition that a list carrying one is
// marked for splitting: the queue submits the lists before it, honours the
// wait, and only then submits this list's own commands.
intptr_t BLACKWALL_GDK_CALLBACK CmdListWaitForValue(
    void* self, uintptr_t address, uintptr_t value, uintptr_t word) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12GraphicsCommandListProxy*>(self);
    if (!obj) return static_cast<intptr_t>(E_INVALIDARG);
    d3d12x::BottomOfPipeCommand command;
    command.op = static_cast<uint32_t>(word) == kConsoleWord64 ? d3d12x::BottomOfPipeOp::Wait64
                                                              : d3d12x::BottomOfPipeOp::Wait32;
    command.address = address;
    command.value = value;
    XboxD3D12ResourceProxy* owner = nullptr;
    uint64_t offset = 0;
    command.address_resolves = ResolveBottomOfPipeAddress(address, &owner, &offset);
    obj->bottom_of_pipe.push_back(command);
    obj->splits_on_wait = true;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CmdList::WaitForValue("
                  << d3d12x::BottomOfPipeOpName(command.op) << ", addr=0x" << std::hex << address
                  << ", val=0x" << value << std::dec << ", splits=1)\n";
    }
    return 0;
#else
    (void)self; (void)address; (void)value; (void)word;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

std::array<ComVtableFn, 96> BuildCmdListVtable() {
    auto vtbl = MakeCmdListVtable(std::make_index_sequence<93>{});
    vtbl[6] = &CmdListSetName;
    vtbl[8] = &CmdListGetType;
    vtbl[9] = &CmdListClose;
    vtbl[10] = &CmdListReset;
    vtbl[11] = &CmdListClearState;
    vtbl[12] = reinterpret_cast<ComVtableFn>(&CmdListDrawInstanced);
    vtbl[13] = reinterpret_cast<ComVtableFn>(&CmdListDrawIndexedInstanced);
    vtbl[14] = &CmdListDispatch;
    vtbl[15] = reinterpret_cast<ComVtableFn>(&CmdListCopyBufferRegion);
    vtbl[16] = reinterpret_cast<ComVtableFn>(&CmdListCopyTextureRegion);
    // Slot 83 (+0x298) is CopyTextureRegionX: the argument list of slot 16
    // plus copy flags (0 at every observed call). Titles upload textures
    // with it.
    vtbl[83] = reinterpret_cast<ComVtableFn>(&CmdListCopyTextureRegion);
    vtbl[17] = &CmdListCopyResource;
    // The console's list carries the host's own order a fixed distance on, so
    // CopyTiles, six slots past CopyResource, sits at 18.
    vtbl[18] = reinterpret_cast<ComVtableFn>(&CmdListCopyTiles);
    // F28: the host-order slots the shared prefix left as stubs, 19 through 31.
    vtbl[19] = reinterpret_cast<ComVtableFn>(&CmdListResolveSubresource);
    vtbl[27] = reinterpret_cast<ComVtableFn>(&CmdListExecuteBundle);
    vtbl[28] = reinterpret_cast<ComVtableFn>(&CmdListBeginQuery);
    vtbl[29] = reinterpret_cast<ComVtableFn>(&CmdListEndQuery);
    vtbl[30] = reinterpret_cast<ComVtableFn>(&CmdListResolveQueryData);
    vtbl[31] = reinterpret_cast<ComVtableFn>(&CmdListSetPredication);
    vtbl[20] = &CmdListIASetPrimitiveTopology;
    vtbl[21] = &CmdListRSSetViewports;
    vtbl[22] = &CmdListRSSetScissorRects;
    vtbl[23] = &CmdListOMSetBlendFactor;
    vtbl[24] = &CmdListOMSetStencilRef;
    vtbl[25] = &CmdListSetPipelineState;
    vtbl[26] = &CmdListResourceBarrier;
    // The console's list puts every method the PC orders at 28 or later four
    // slots further on, which the map below follows.
    vtbl[32] = &CmdListSetDescriptorHeaps;
    vtbl[33] = &CmdListSetComputeRootSignature;
    vtbl[34] = &CmdListSetGraphicsRootSignature;
    vtbl[35] = &CmdListSetComputeRootDescriptorTable;
    vtbl[36] = &CmdListSetGraphicsRootDescriptorTable;
    vtbl[37] = &CmdListSetComputeRoot32BitConstant;
    vtbl[38] = &CmdListSetGraphicsRoot32BitConstant;
    vtbl[39] = reinterpret_cast<ComVtableFn>(&CmdListSetComputeRoot32BitConstants);
    vtbl[40] = reinterpret_cast<ComVtableFn>(&CmdListSetGraphicsRoot32BitConstants);
    vtbl[41] = &CmdListSetComputeRootCBV;
    vtbl[42] = &CmdListSetGraphicsRootCBV;
    vtbl[43] = &CmdListSetComputeRootSRV;
    vtbl[44] = &CmdListSetGraphicsRootSRV;
    vtbl[45] = &CmdListSetComputeRootUAV;
    vtbl[46] = &CmdListSetGraphicsRootUAV;
    vtbl[47] = &CmdListIASetIndexBuffer;
    vtbl[48] = &CmdListIASetVertexBuffers;
    vtbl[50] = reinterpret_cast<ComVtableFn>(&CmdListOMSetRenderTargets);
    vtbl[51] = reinterpret_cast<ComVtableFn>(&CmdListClearDepthStencilViewTyped);
    vtbl[52] = reinterpret_cast<ComVtableFn>(&CmdListClearRenderTargetViewTyped);
    // F28: the clears, the discard and the render pass, in the host's order.
    vtbl[53] = reinterpret_cast<ComVtableFn>(&CmdListClearUnorderedAccessViewUint);
    vtbl[54] = reinterpret_cast<ComVtableFn>(&CmdListClearUnorderedAccessViewFloat);
    vtbl[55] = reinterpret_cast<ComVtableFn>(&CmdListDiscardResource);
    vtbl[56] = reinterpret_cast<ComVtableFn>(&CmdListBeginRenderPass);
    vtbl[57] = reinterpret_cast<ComVtableFn>(&CmdListEndRenderPass);
    // PC slot 56 (ExecuteIndirect) sits four slots later on the console's
    // list, past SetMarker/BeginEvent/EndEvent of the PC slot 57..59 order.
    vtbl[60] = reinterpret_cast<ComVtableFn>(&CmdListExecuteIndirect);
    vtbl[61] = reinterpret_cast<ComVtableFn>(&CmdListSetMarker);
    vtbl[62] = reinterpret_cast<ComVtableFn>(&CmdListBeginEvent);
    vtbl[63] = reinterpret_cast<ComVtableFn>(&CmdListEndEvent);
    vtbl[67] = &CmdListFlushPipelineX;
    // F8: the console's own list methods, past the shared prefix. A rectangle
    // list and a quad list are topologies, not slots, and are handled at
    // IASetPrimitiveTopology and at the draw.
    vtbl[84] = &CmdListOMSetSampleMaskX;
    vtbl[85] = reinterpret_cast<ComVtableFn>(&CmdListWriteValueImmediate);
    vtbl[86] = reinterpret_cast<ComVtableFn>(&CmdListWaitOnAddress);
    // F28: the later-interface group. Slots 65 onward are free in this table,
    // so each method keeps its host-order position offset by the two console
    // markers the table already carries, and the last two slots Close the set.
    vtbl[65] = reinterpret_cast<ComVtableFn>(&CmdListOMSetDepthBounds);
    vtbl[66] = reinterpret_cast<ComVtableFn>(&CmdListResolveSubresourceRegion);
    vtbl[71] = reinterpret_cast<ComVtableFn>(&CmdListBuildRaytracingAccelerationStructure);
    vtbl[72] = reinterpret_cast<ComVtableFn>(
        &CmdListEmitRaytracingAccelerationStructurePostbuildInfo);
    vtbl[73] = reinterpret_cast<ComVtableFn>(&CmdListCopyRaytracingAccelerationStructure);
    vtbl[74] = reinterpret_cast<ComVtableFn>(&CmdListSetPipelineState1);
    vtbl[75] = reinterpret_cast<ComVtableFn>(&CmdListDispatchRays);
    vtbl[76] = reinterpret_cast<ComVtableFn>(&CmdListRSSetShadingRate);
    vtbl[77] = reinterpret_cast<ComVtableFn>(&CmdListRSSetShadingRateImage);
    vtbl[78] = reinterpret_cast<ComVtableFn>(&CmdListDispatchMesh);
    vtbl[79] = reinterpret_cast<ComVtableFn>(&CmdListEnhancedBarrier);
    vtbl[87] = reinterpret_cast<ComVtableFn>(&CmdListWaitForValue);
    return vtbl;
}
const auto kXboxCmdListProxyVtbl = BuildCmdListVtable();
// A later SDK (D3D12XboxCreateDevice version 0x20004) added two methods at
// slots 59 and 60, so each method after them sits two slots further on:
// CopyTextureRegionX is slot 85. Checked against the method names in the
// debug driver each SDK's titles ship with.
std::array<ComVtableFn, 96> BuildCmdListVtableV4() {
    const auto older = BuildCmdListVtable();
    const auto unnamed = MakeCmdListVtable(std::make_index_sequence<93>{});
    auto vtbl = older;
    for (size_t slot = 59; slot < vtbl.size(); ++slot) {
        const bool named = slot >= 61 && older[slot - 2] != unnamed[slot - 2];
        vtbl[slot] = named ? older[slot - 2] : unnamed[slot];
    }
    return vtbl;
}
const auto kXboxCmdListProxyVtblV4 = BuildCmdListVtableV4();
std::array<ComVtableFn, 96> BuildDmaCmdListVtable() {
    auto vtbl = MakeCmdListVtable(std::make_index_sequence<93>{});
    vtbl[6] = &CmdListSetName;
    vtbl[8] = &CmdListGetType;
    vtbl[9] = &CmdListClose;
    vtbl[10] = &CmdListReset;
    vtbl[11] = reinterpret_cast<ComVtableFn>(&CmdListCopyBufferRegion);   // +0x58
    vtbl[12] = reinterpret_cast<ComVtableFn>(&CmdListCopyTextureRegion);  // +0x60
    vtbl[15] = &CmdListResourceBarrier;                                   // +0x78
    return vtbl;
}
const auto kXboxDmaCmdListProxyVtbl = BuildDmaCmdListVtable();


struct PresentComposePipeline;

struct XboxD3D12CommandQueueProxy {
    const ComVtableFn* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
    // Stage CORE-E3: the tracker of the device the queue was made from, so a
    // submission is recorded where its commands were.
    TdrTracker* owner_tdr = nullptr;
#if defined(_WIN32)
    ID3D12CommandQueue* pc_queue = nullptr;
    ID3D12Device* pc_device = nullptr;
    HWND present_hwnd = nullptr;
    HANDLE present_window_thread = nullptr;
    HANDLE present_window_ready = nullptr;
    IDXGISwapChain3* swapchain = nullptr;
    ID3D12CommandAllocator* present_alloc = nullptr;
    ID3D12GraphicsCommandList* present_list = nullptr;
    ID3D12Fence* present_fence = nullptr;
    HANDLE present_event = nullptr;
    uint64_t present_fence_val = 0;
    // F56: per-queue fence value for delayed slot recycling. Each submission
    // increments this and calls MarkAllInFlight on all mirrored heaps. The
    // device's completion point is advanced via AdvanceFence.
    uint64_t submission_fence_value = 0;
    ID3D12Fence* fence = nullptr;
    HANDLE fence_event = nullptr;
    // The allocator, list and fence the buffer-shadow copies are recorded into,
    // one set per queue and kept for its life (see ShadowFlushContext).
    ShadowFlushContext* shadow_flush = nullptr;
    // F55: COPY-queue feeder for async shadow staging.
    CopyQueueFeederContext* copy_feeder = nullptr;
    // F8: the staging this queue applies the console's bottom-of-pipe writes
    // with, made on the first write that reaches this queue.
    BottomOfPipeContext* bottom_of_pipe = nullptr;
    UINT swap_w = 0;
    UINT swap_h = 0;
    DXGI_FORMAT swap_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    bool present_init_attempted = false;
    // F35: the chain presents in HDR10 (PQ over Rec.2020) when the title asked
    // for it and the back buffer is 10-bit.
    bool swap_hdr10 = false;
    // The composition of the console's HUD layers over the frame, built on the
    // first present that carries more than one plane.
    PresentComposePipeline* compose = nullptr;
    ID3D12DescriptorHeap* present_rtv_heap = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE present_rtv_handle = {};
#endif
};

#if defined(_WIN32)
void StopPresentWindow(XboxD3D12CommandQueueProxy* obj);
#endif

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    if (TraceEnabled() && riid) {
        const auto* g = reinterpret_cast<const uint32_t*>(riid);
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12CommandQueue::QueryInterface("
                  << std::hex << g[0] << "-" << g[1] << "-" << g[2] << "-" << g[3] << std::dec << ")\n";
    }
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxD3D12CommandQueueProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
#if defined(_WIN32)
        if (obj->present_event) CloseHandle(obj->present_event);
        ReleaseShadowFlush(obj->shadow_flush);
        obj->shadow_flush = nullptr;
        ReleaseCopyQueueFeederContext(obj->copy_feeder);
        obj->copy_feeder = nullptr;
        ReleaseBottomOfPipeContext(obj->bottom_of_pipe);
        obj->bottom_of_pipe = nullptr;
        if (obj->present_fence) obj->present_fence->Release();
        if (obj->present_list) obj->present_list->Release();
        if (obj->present_alloc) obj->present_alloc->Release();
        if (obj->swapchain) obj->swapchain->Release();
        StopPresentWindow(obj);
        if (obj->pc_device) obj->pc_device->Release();
        if (obj->pc_queue) obj->pc_queue->Release();
#endif
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxySetName(void* self, uintptr_t name_ptr, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    if (obj->pc_queue && name_ptr) {
        return static_cast<intptr_t>(obj->pc_queue->SetName(reinterpret_cast<LPCWSTR>(name_ptr)));
    }
#endif
    return 0;
}

#if defined(_WIN32)
// ---------------------------------------------------------------------------
// F8: applying the bottom of the pipe
// ---------------------------------------------------------------------------

std::atomic<uint64_t> g_bop_write_batches{0};
std::atomic<uint64_t> g_bop_words_written{0};
std::atomic<uint64_t> g_bop_waits_ordered{0};
std::atomic<uint64_t> g_bop_refusals{0};
// F28: how many times a GPU WaitForValue split a submission at a list boundary.
std::atomic<uint64_t> g_list_splits{0};
// F81: how many batches the dependency-closed splitter cut into groups, how
// many groups those batches became, and how many boundaries the closure rule
// refused. Off by default, so all three count only a run that asked for the
// splitting with `BLACKWALL_SPLIT_SUBMISSIONS=1`.
std::atomic<uint64_t> g_split_batches{0};
std::atomic<uint64_t> g_split_groups{0};
std::atomic<uint64_t> g_split_boundaries_refused{0};

void RecordBottomOfPipeRange(XboxD3D12ResourceProxy* owner) {
    if (!owner || !owner->pc_res) return;
    const uint64_t address = owner->pc_res->GetGPUVirtualAddress();
    const uint64_t size = owner->pc_res->GetDesc().Width;
    if (address == 0 || size == 0) return;
    std::lock_guard<std::mutex> lock(g_bop_ranges_mutex);
    for (auto& range : g_bop_ranges) {
        if (range.address == address) {
            range.owner = owner;
            range.size = size;
            return;
        }
    }
    if (g_bop_ranges.size() >= kBottomOfPipeRangeLimit) {
        // The registry is full, so the address is not recorded and a write to it
        // is refused rather than resolved against another resource.
        return;
    }
    BottomOfPipeRange range;
    range.owner = owner;
    range.address = address;
    range.size = size;
    g_bop_ranges.push_back(range);
}

void ForgetBottomOfPipeRange(XboxD3D12ResourceProxy* owner) {
    if (!owner) return;
    // The entry is cleared rather than kept: a resolver that handed back a proxy
    // the title has released would write into a resource that is gone. The
    // address stays, so a later resource placed there records itself again.
    std::lock_guard<std::mutex> lock(g_bop_ranges_mutex);
    for (auto& range : g_bop_ranges) {
        if (range.owner == owner) range.owner = nullptr;
    }
}

bool ResolveBottomOfPipeAddress(uint64_t address, XboxD3D12ResourceProxy** owner, uint64_t* offset) {
    std::lock_guard<std::mutex> lock(g_bop_ranges_mutex);
    for (const auto& range : g_bop_ranges) {
        if (!range.owner) continue;
        if (address < range.address) continue;
        const uint64_t delta = address - range.address;
        if (delta >= range.size) continue;
        *owner = range.owner;
        *offset = delta;
        return true;
    }
    return false;
}

void ReleaseBottomOfPipeContext(BottomOfPipeContext* ctx) {
    if (!ctx) return;
    // A copy the context recorded still runs under its own fence, so the fence
    // is waited on before the allocator goes.
    if (ctx->fence && ctx->value != 0 && ctx->fence->GetCompletedValue() < ctx->value) {
        ctx->fence->SetEventOnCompletion(ctx->value, nullptr);
    }
    if (ctx->fence_id != 0) WithdrawBottomOfPipeFence(ctx->fence_id);
    if (ctx->staging) {
        if (ctx->mapped) ctx->staging->Unmap(0, nullptr);
        ctx->staging->Release();
    }
    if (ctx->list) ctx->list->Release();
    if (ctx->alloc) ctx->alloc->Release();
    if (ctx->fence) ctx->fence->Release();
    delete ctx;
}

// Orders the waits a submission carries before the submission itself. A wait is
// a queue wait on the fence the writing queue armed, so the GPU honours it before
// the first command of the lists and the CPU never stalls.
void ApplyBottomOfPipeWaits(XboxD3D12CommandQueueProxy* obj,
                            const std::vector<d3d12x::BottomOfPipeCommand>& waits) {
    for (const auto& wait : waits) {
        d3d12x::BottomOfPipeFence armed;
        {
            std::lock_guard<std::mutex> lock(g_bop_fence_mutex);
            if (!g_bop_fences.Lookup(wait.address, wait.value, &armed)) {
                g_bop_refusals.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }
        ID3D12Fence* fence = BottomOfPipeFenceById(armed.id);
        if (!fence) {
            g_bop_refusals.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const HRESULT hr = obj->pc_queue->Wait(fence, armed.value);
        fence->Release();
        if (SUCCEEDED(hr)) g_bop_waits_ordered.fetch_add(1, std::memory_order_relaxed);
    }
}

// Applies the writes a submission carries, after everything that submission
// recorded. Each value is staged into a mapped upload buffer and copied into the
// resource its address names, on the queue that submitted, which is the same
// ordering the console's bottom-of-pipe write has. The queue's fence is signalled
// after the copies, and that is the fence a later wait on those values waits for.
void ApplyBottomOfPipeWrites(XboxD3D12CommandQueueProxy* obj,
                             const std::vector<d3d12x::BottomOfPipeCommand>& writes) {
    if (writes.empty() || !obj || !obj->pc_queue || !obj->pc_device) return;
    if (!obj->bottom_of_pipe) obj->bottom_of_pipe = new BottomOfPipeContext();
    BottomOfPipeContext* ctx = obj->bottom_of_pipe;
    if (!ctx->alloc) {
        if (FAILED(obj->pc_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                         IID_PPV_ARGS(&ctx->alloc)))) {
            return;
        }
    }
    if (!ctx->list) {
        if (FAILED(obj->pc_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ctx->alloc,
                                                     nullptr, IID_PPV_ARGS(&ctx->list)))) {
            return;
        }
    }
    if (!ctx->fence) {
        if (FAILED(obj->pc_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ctx->fence)))) {
            return;
        }
        ctx->fence_id = PublishBottomOfPipeFence(ctx->fence);
    }
    if (!ctx->staging) {
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kBottomOfPipeWordBytes * kBottomOfPipeStagingWords;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(obj->pc_device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(&ctx->staging)))) {
            return;
        }
        D3D12_RANGE no_read = {0, 0};
        if (FAILED(ctx->staging->Map(0, &no_read, &ctx->mapped)) || !ctx->mapped) return;
    }
    // The copies of the previous batch have to have run before the list that
    // recorded them may be reset.
    if (ctx->value != 0 && ctx->fence->GetCompletedValue() < ctx->value) {
        ctx->fence->SetEventOnCompletion(ctx->value, nullptr);
    }
    if (ctx->recorded) {
        if (FAILED(ctx->alloc->Reset()) || FAILED(ctx->list->Reset(ctx->alloc, nullptr))) return;
    }
    // A word is handed out of the staging buffer in the order the writes were
    // recorded, and a buffer that has run out is restarted once its copies have
    // run - which the wait above has already ensured.
    if (ctx->words_used + writes.size() > kBottomOfPipeStagingWords) ctx->words_used = 0;
    if (ctx->words_used + writes.size() > kBottomOfPipeStagingWords) return;
    auto* words = static_cast<uint8_t*>(ctx->mapped) + ctx->words_used * kBottomOfPipeWordBytes;
    std::vector<d3d12x::BottomOfPipeCommand> applied;
    applied.reserve(writes.size());
    for (const auto& write : writes) {
        XboxD3D12ResourceProxy* owner = nullptr;
        uint64_t offset = 0;
        if (!ResolveBottomOfPipeAddress(write.address, &owner, &offset) || !owner || !owner->pc_res) {
            g_bop_refusals.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (write.op == d3d12x::BottomOfPipeOp::Timestamp) {
            // A timestamp is the GPU clock at this point of the pipe, which the
            // console writes into the same memory. The host has no query on a
            // copy, so the value the write carries is what lands, and the
            // missing clock is reported rather than filled in.
            g_bop_refusals.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const uint64_t bytes = write.op == d3d12x::BottomOfPipeOp::Write32 ? 4u : 8u;
        std::memcpy(words + ctx->words_used * kBottomOfPipeWordBytes, &write.value, bytes);
        const auto recorded = static_cast<D3D12_RESOURCE_STATES>(
            owner->tracked_state.load(std::memory_order_relaxed));
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = owner->pc_res;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = recorded;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        const bool transition = recorded != D3D12_RESOURCE_STATE_COPY_DEST;
        if (transition) ctx->list->ResourceBarrier(1, &barrier);
        ctx->list->CopyBufferRegion(
            owner->pc_res, offset, ctx->staging,
            ctx->words_used * kBottomOfPipeWordBytes, bytes);
        if (transition) {
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            ctx->list->ResourceBarrier(1, &barrier);
        }
        applied.push_back(write);
        ctx->words_used += 1;
    }
    if (applied.empty()) {
        ctx->recorded = true;
        return;
    }
    if (FAILED(ctx->list->Close())) return;
    ctx->recorded = true;
    ID3D12CommandList* lists[] = {ctx->list};
    obj->pc_queue->ExecuteCommandLists(1, lists);
    ctx->value += 1;
    if (FAILED(obj->pc_queue->Signal(ctx->fence, ctx->value))) {
        ctx->value -= 1;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_bop_fence_mutex);
        for (const auto& write : applied) {
            g_bop_fences.Arm(write.address, write.value,
                             d3d12x::BottomOfPipeFence{ctx->fence_id, ctx->value});
        }
    }
    g_bop_write_batches.fetch_add(1, std::memory_order_relaxed);
    g_bop_words_written.fetch_add(applied.size(), std::memory_order_relaxed);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] bottom of pipe: " << applied.size()
                  << " value(s) written after the submission (q=" << obj->pc_queue << ")\n";
    }
}
#endif  // _WIN32

template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK QueueProxyTracedSlot(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    // Stage CORE-E3: an extended queue slot, counted and answered `E_NOTIMPL`.
    RecordVtableProbe(D3D12XBOX_VTABLE_INTERFACE_COMMAND_QUEUE, static_cast<uint32_t>(Slot));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12CommandQueue::vtable[" << Slot
                  << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
                  << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}

template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeQueueProxyVtable(std::index_sequence<Is...>) {
    return {
        &QueueProxyQueryInterface,
        &QueueProxyAddRef,
        &QueueProxyRelease,
        &QueueProxyTracedSlot<static_cast<int>(Is + 3)>...,
    };
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyExecuteCommandLists(
    void* self, uintptr_t num, uintptr_t ppLists, uintptr_t extra0) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    if (D3d12xTranslateEnabled()) {
        // The console submission variant leaves one extra word after the array;
        // reading it by role is what keeps this file free of raw offsets. The
        // submission itself is unchanged: the word is logged, not acted on
        // (docs/D3D12X_TRANSLATION.md, section 4).
        d3d12x::Submission submission;
        submission.list_count = num;
        submission.has_extra_words = extra0 != 0;
        submission.extra_word_0 = static_cast<uint32_t>(extra0);
        const d3d12x::PcSubmission translated_submission =
            d3d12x::TranslateExecuteCommandLists(submission);
        if (translated_submission.extra_words_logged) {
            static std::atomic<uint64_t> extra_word_events{0};
            const uint64_t event = extra_word_events.fetch_add(1, std::memory_order_relaxed) + 1;
            if (event <= 5 || (event % 1000) == 0) {
                std::cerr << "[Blackwall][d3d12_xs] ExecuteCommandListsX: console extra word 0x"
                          << std::hex << submission.extra_word_0 << std::dec << " (event " << event
                          << ")\n";
            }
        }
    }
    if (!obj->pc_queue || !ppLists || num == 0) return 0;
    // Stage CORE-E3: a submission that would reach a removed device is dropped
    // and recorded where the removal is read. The commands it carried stay in the
    // ring, which is the record of what the device was last asked to run.
    if (DeviceRemovedFor(obj->pc_device, obj->owner_tdr)) return 0;
    if (obj->owner_tdr) obj->owner_tdr->RecordSubmit();
    auto** guest_lists = reinterpret_cast<XboxD3D12GraphicsCommandListProxy**>(ppLists);
    // Stage F78: the closed pass intervals the submitted lists bracketed are
    // adopted once this submission is on the queue, and the queue's timestamp
    // queries are resolved into the per-pass breakdown. Off unless
    // `BLACKWALL_PIX3_TIMING=1`.
    std::vector<blackwall::gpu::passes::PassInterval> pix3_intervals;
    const bool pix3_timing = blackwall::gpu::pix3::TimingEnabled();
    if (pix3_timing) {
        auto& profiler = blackwall::gpu::passes::GpuPassProfiler::Global();
        for (uintptr_t i = 0; i < num; ++i) {
            if (!guest_lists[i]) continue;
            if (auto* journal = profiler.JournalFor(guest_lists[i])) {
                auto closed = journal->TakeClosed();
                pix3_intervals.insert(pix3_intervals.end(), closed.begin(), closed.end());
            }
        }
    }
    // F81: the dependency-closed plan for this batch, built from the records
    // the lists still carry (the F8 pass below clears them as it plans). The
    // whole path is behind `BLACKWALL_SPLIT_SUBMISSIONS`, off by default: a
    // run that does not ask for it computes nothing here and submits exactly
    // as before, one ExecuteCommandLists for the whole batch.
    blackwall::gpu::SubmissionSplitPlan split_plan;
    const bool split_submissions = blackwall::gpu::SubmissionSplitEnabled();
    if (split_submissions) {
        std::vector<blackwall::gpu::SplitListInfo> split_infos(static_cast<size_t>(num));
        for (uintptr_t i = 0; i < num; ++i) {
            auto* guest = guest_lists[i];
            if (!guest) continue;
            auto& info = split_infos[static_cast<size_t>(i)];
            info.splits_on_wait = guest->splits_on_wait;
            for (const auto& command : guest->bottom_of_pipe) {
                if (command.address == 0) continue;
                if (command.op == d3d12x::BottomOfPipeOp::Wait32 ||
                    command.op == d3d12x::BottomOfPipeOp::Wait64) {
                    info.wait_addresses.push_back(command.address);
                } else {
                    info.write_addresses.push_back(command.address);
                }
            }
        }
        split_plan = blackwall::gpu::PlanSubmissionGroups(split_infos);
        g_split_boundaries_refused.fetch_add(split_plan.refused_boundaries,
                                             std::memory_order_relaxed);
        if (split_plan.split()) {
            g_split_batches.fetch_add(1, std::memory_order_relaxed);
            g_split_groups.fetch_add(split_plan.groups.size() - 1, std::memory_order_relaxed);
            if (TraceEnabled()) {
                std::cerr << "[Blackwall][d3d12_xs] Queue::ExecuteCommandLists split into "
                          << split_plan.groups.size() << " group(s) of";
                for (const auto& group : split_plan.groups) {
                    std::cerr << " [" << group.begin << "," << group.end << ")";
                }
                std::cerr << " (refused boundaries " << split_plan.refused_boundaries << ")\n";
            }
        }
    }
    const bool split_active = split_plan.split();
    auto split_boundary_at = [&split_plan](uintptr_t index) {
        for (size_t group = 1; group < split_plan.groups.size(); ++group) {
            if (split_plan.groups[group].begin == index) return true;
        }
        return false;
    };
    // F8/F28: what the submitted lists recorded for the bottom of the pipe. A
    // wait recorded by `WaitOnAddress` is ordered on this queue before the
    // submission; a wait recorded by the console's `WaitForValue` splits the
    // submission instead, so the lists ahead of it run first, the wait is
    // honoured, and only then does the waiting list's own work run. The writes
    // are applied after every segment, which is the bottom of the pipe.
    std::vector<d3d12x::BottomOfPipePlan> list_plans;
    std::vector<d3d12x::BottomOfPipeCommand> bottom_writes;
    std::vector<d3d12x::BottomOfPipeCommand> unsplit_waits;
    bool any_split = false;
    if (ExtendedSlotsEnabled()) {
        list_plans.resize(static_cast<size_t>(num));
        for (uintptr_t i = 0; i < num; ++i) {
            if (!guest_lists[i]) continue;
            if (!guest_lists[i]->bottom_of_pipe.empty()) {
                {
                    std::lock_guard<std::mutex> lock(g_bop_fence_mutex);
                    list_plans[i] = d3d12x::PlanBottomOfPipe(guest_lists[i]->bottom_of_pipe,
                                                           g_bop_fences);
                }
                if (TraceEnabled()) {
                    for (const auto& note : list_plans[i].notes) {
                        std::cerr << "[Blackwall][d3d12_xs] bottom of pipe: " << note << "\n";
                    }
                }
                g_bop_refusals.fetch_add(list_plans[i].refused, std::memory_order_relaxed);
                bottom_writes.insert(bottom_writes.end(), list_plans[i].writes.begin(),
                                     list_plans[i].writes.end());
                if (!list_plans[i].waits.empty()) {
                    if (guest_lists[i]->splits_on_wait) {
                        any_split = true;
                    } else {
                        unsplit_waits.insert(unsplit_waits.end(), list_plans[i].waits.begin(),
                                             list_plans[i].waits.end());
                    }
                }
                guest_lists[i]->bottom_of_pipe.clear();
            }
            guest_lists[i]->splits_on_wait = false;
        }
        if (!unsplit_waits.empty()) ApplyBottomOfPipeWaits(obj, unsplit_waits);
    }

    // The flushes that belong to the frame, not to a segment: they run once,
    // before the first list of the submission is executed.
    auto prepare_gpu_side = [&obj]() {
        const uint64_t epoch = g_frame_epoch.load(std::memory_order_relaxed);
        if (epoch == 0 || g_flushed_epoch.load(std::memory_order_relaxed) != epoch) {
            LARGE_INTEGER freq{}, start{}, end{};
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&start);
            FlushGuestTextureWrites(obj->pc_queue);
            QueryPerformanceCounter(&end);
            g_flush_us.fetch_add(static_cast<uint64_t>(
                                     (end.QuadPart - start.QuadPart) * 1000000ll / freq.QuadPart),
                                 std::memory_order_relaxed);
            g_flush_count.fetch_add(1, std::memory_order_relaxed);
            g_flushed_epoch.store(epoch, std::memory_order_relaxed);
        }
        // The pages the title wrote into a shadowed buffer since its last
        // submission are copied to the resource here, on this queue, so the
        // copies below run before the lists that read them.
        FlushBufferShadows(obj->pc_queue, obj->shadow_flush, obj->copy_feeder);
    };

    auto execute_segment = [&obj, &self](std::vector<ID3D12CommandList*>& segment) {
        if (segment.empty()) return;
        g_submit_count.fetch_add(1, std::memory_order_relaxed);
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] Queue::ExecuteCommandLists(q=" << self
                      << ", count=" << segment.size() << ")\n";
        }
        obj->pc_queue->ExecuteCommandLists(static_cast<UINT>(segment.size()), segment.data());
        segment.clear();
    };

    std::vector<ID3D12CommandList*> pc_lists;  // the current segment
    pc_lists.reserve(std::min<size_t>(static_cast<size_t>(num), 64));
    bool prepared = false;
    // F81: with the splitter active, the writes a segment's lists recorded are
    // applied at that segment's bottom of pipe instead of at the end of the
    // whole batch. Each group is its own submission on the same queue, so the
    // writes land where the console's bottom-of-pipe write of that submission
    // lands, still ahead of every later group's work. With the splitter off
    // this vector stays empty and the single end-of-batch application below
    // runs exactly as it did.
    std::vector<d3d12x::BottomOfPipeCommand> segment_writes;
    auto flush_segment_writes = [&obj, &segment_writes]() {
        if (segment_writes.empty()) return;
        ApplyBottomOfPipeWrites(obj, segment_writes);
        segment_writes.clear();
    };
    for (uintptr_t i = 0; i < num; ++i) {
        XboxD3D12GraphicsCommandListProxy* guest = guest_lists[i];
        if (!guest || !guest->pc_list) continue;
        const bool splits_here =
            any_split && ExtendedSlotsEnabled() &&
            !list_plans[i].waits.empty();
        if (splits_here || split_boundary_at(i)) {
            // Everything ahead of this list is submitted first, then the wait
            // it named is honoured on this queue (F28), then its own commands
            // are recorded after the wait; a splitter boundary (F81) closes
            // the segment the same way, without a wait of its own.
            if (!prepared) {
                prepare_gpu_side();
                prepared = true;
            }
            execute_segment(pc_lists);
            flush_segment_writes();
            if (splits_here) {
                ApplyBottomOfPipeWaits(obj, list_plans[i].waits);
                g_list_splits.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (!prepared) {
            prepare_gpu_side();
            prepared = true;
        }
        pc_lists.push_back(guest->pc_list);
        if (split_active && ExtendedSlotsEnabled() && i < list_plans.size()) {
            segment_writes.insert(segment_writes.end(), list_plans[i].writes.begin(),
                                  list_plans[i].writes.end());
        }
    }
    execute_segment(pc_lists);
    flush_segment_writes();

    // The end-of-batch application is the splitter-off path: with the
    // splitter on, every segment already flushed its own writes above.
    if (!split_active && ExtendedSlotsEnabled() && !bottom_writes.empty()) {
        ApplyBottomOfPipeWrites(obj, bottom_writes);
    }
    // F56: mark all mirrored heaps as in-flight with this submission's fence value,
    // so slots are not recycled until the GPU completes this submission.
    if (obj->fence) {
        obj->submission_fence_value += 1;
        std::lock_guard<std::mutex> lock(g_mirrored_heaps_mutex);
        for (XboxD3D12DescriptorHeapProxy* heap : g_mirrored_heaps) {
            if (heap && heap->mirror) {
                heap->mirror->MarkAllInFlight(obj->submission_fence_value);
            }
        }
        obj->pc_queue->Signal(obj->fence, obj->submission_fence_value);
    }
    // Advance the device's completion point for delayed slot recycling.
    if (obj->fence) {
        const uint64_t completed = obj->fence->GetCompletedValue();
        std::lock_guard<std::mutex> lock(g_mirrored_heaps_mutex);
        for (XboxD3D12DescriptorHeapProxy* heap : g_mirrored_heaps) {
            if (heap && heap->mirror) {
                heap->mirror->AdvanceFence(completed);
            }
        }
    }
    if (pix3_timing && !pix3_intervals.empty()) {
        // The resolve list executes after the submitted commands on the same
        // queue, so every bracket query the lists recorded has run by then.
        D3D12_COMMAND_LIST_TYPE queue_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (obj->pc_queue != nullptr) queue_type = obj->pc_queue->GetDesc().Type;
        blackwall::gpu::passes::QueueKind queue_kind = blackwall::gpu::passes::QueueKind::Direct;
        if (queue_type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            queue_kind = blackwall::gpu::passes::QueueKind::Compute;
        } else if (queue_type == D3D12_COMMAND_LIST_TYPE_COPY) {
            queue_kind = blackwall::gpu::passes::QueueKind::Copy;
        }
        UINT64 frequency = 0;
        if (obj->pc_queue != nullptr) obj->pc_queue->GetTimestampFrequency(&frequency);
        blackwall::gpu::passes::GpuPassProfiler::Global().AdoptAndResolve(
            obj->pc_device, obj->pc_queue, queue_kind, frequency, std::move(pix3_intervals));
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyNoop(void*, uintptr_t, uintptr_t, uintptr_t) { return 0; }

// Stage F78: the PIX3 markers a title writes on a command queue. A queue-level
// marker names the queue's own work; there is no command list here to record a
// timestamp query into, so a queue event is decoded and journalled by name and
// never bracketed.
intptr_t Pix3QueueMarker(void* self, uintptr_t metadata, uintptr_t data, uintptr_t size,
                         blackwall::gpu::pix3::EventKind kind) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    if (obj == nullptr) return 0;
    if (!blackwall::gpu::pix3::EventsEnabled()) return 0;
    blackwall::gpu::pix3::DecodedEvent decoded;
    if (!blackwall::gpu::pix3::Decode(static_cast<uint32_t>(metadata),
                                      reinterpret_cast<const void*>(data),
                                      static_cast<size_t>(size), kind, &decoded)) {
        return 0;
    }
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (obj->pc_queue != nullptr) type = obj->pc_queue->GetDesc().Type;
    blackwall::gpu::passes::QueueKind queue_kind = blackwall::gpu::passes::QueueKind::Direct;
    if (type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        queue_kind = blackwall::gpu::passes::QueueKind::Compute;
    } else if (type == D3D12_COMMAND_LIST_TYPE_COPY) {
        queue_kind = blackwall::gpu::passes::QueueKind::Copy;
    }
    blackwall::gpu::pix3::AppendPassBreadcrumb(
        blackwall::gpu::passes::QueueKindName(queue_kind), decoded.name);
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxySetMarker(void* self, uintptr_t metadata, uintptr_t data,
                                                    uintptr_t size) {
    return Pix3QueueMarker(self, metadata, data, size, blackwall::gpu::pix3::EventKind::Marker);
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyBeginEvent(void* self, uintptr_t metadata, uintptr_t data,
                                                     uintptr_t size) {
    return Pix3QueueMarker(self, metadata, data, size, blackwall::gpu::pix3::EventKind::Begin);
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyEndEvent(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return Pix3QueueMarker(self, 0, 0, 0, blackwall::gpu::pix3::EventKind::End);
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxySignal(void* self, uintptr_t pFence, uintptr_t val, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    if (!obj->pc_queue || !pFence) return static_cast<intptr_t>(E_INVALIDARG);
    if (DeviceRemovedFor(obj->pc_device, obj->owner_tdr)) {
        return static_cast<intptr_t>(static_cast<int32_t>(0x887A0005u));  // DXGI_ERROR_DEVICE_REMOVED
    }
    auto* f = reinterpret_cast<XboxD3D12FenceProxy*>(pFence);
    if (!f->pc_fence) return static_cast<intptr_t>(E_INVALIDARG);
    return static_cast<intptr_t>(obj->pc_queue->Signal(f->pc_fence, val));
#else
    return 0;
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyWait(void* self, uintptr_t pFence, uintptr_t val, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    if (!obj->pc_queue || !pFence) return static_cast<intptr_t>(E_INVALIDARG);
    if (DeviceRemovedFor(obj->pc_device, obj->owner_tdr)) {
        return static_cast<intptr_t>(static_cast<int32_t>(0x887A0005u));  // DXGI_ERROR_DEVICE_REMOVED
    }
    auto* f = reinterpret_cast<XboxD3D12FenceProxy*>(pFence);
    if (!f->pc_fence) return static_cast<intptr_t>(E_INVALIDARG);
    return static_cast<intptr_t>(obj->pc_queue->Wait(f->pc_fence, val));
#else
    return 0;
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyGetTimestampFrequency(
    void* self, uintptr_t pFreq, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    if (!obj->pc_queue || !pFreq) return static_cast<intptr_t>(E_INVALIDARG);
    const HRESULT hr = obj->pc_queue->GetTimestampFrequency(reinterpret_cast<UINT64*>(pFreq));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12CommandQueue::GetTimestampFrequency() -> 0x"
                  << std::hex << static_cast<uint32_t>(hr) << std::dec
                  << " (freq=" << *reinterpret_cast<UINT64*>(pFreq) << ")\n";
    }
    return static_cast<intptr_t>(hr);
#else
    return 0;
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyGetClockCalibration(
    void* self, uintptr_t pGpu, uintptr_t pCpu, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    if (!obj->pc_queue || !pGpu || !pCpu) return static_cast<intptr_t>(E_INVALIDARG);
    return static_cast<intptr_t>(obj->pc_queue->GetClockCalibration(
        reinterpret_cast<UINT64*>(pGpu), reinterpret_cast<UINT64*>(pCpu)));
#else
    return 0;
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyGetDesc(void* self, uintptr_t sret_ptr, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    if (obj->pc_queue && sret_ptr) {
        *reinterpret_cast<D3D12_COMMAND_QUEUE_DESC*>(sret_ptr) = obj->pc_queue->GetDesc();
    }
#endif
    return static_cast<intptr_t>(sret_ptr);
}

#if defined(_WIN32)
constexpr UINT kMsgDestroyPresentWindow = WM_APP + 1;

// Borderless fullscreen on the window's monitor; the swap chain stretches.
void ToggleFullscreen(HWND hwnd) {
    static WINDOWPLACEMENT restore = {sizeof(restore)};
    const LONG_PTR style = GetWindowLongPtrA(hwnd, GWL_STYLE);
    if (style & WS_OVERLAPPEDWINDOW) {
        MONITORINFO mi = {sizeof(mi)};
        if (!GetWindowPlacement(hwnd, &restore) ||
            !GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
            return;
        }
        SetWindowLongPtrA(hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        SetWindowLongPtrA(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(hwnd, &restore);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
}

LRESULT CALLBACK BlackwallPresentWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && (lp & (1 << 29))) {  // Alt+Enter
            if (!(lp & (1 << 30))) ToggleFullscreen(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        return 0;  // the title owns the lifetime of the output
    case kMsgDestroyPresentWindow:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_SYSCOMMAND:
        // Alt and F10 would put the window into menu mode and take the
        // keyboard. Alt+Space, the system menu, is left alone.
        if ((wp & 0xFFF0) == SC_KEYMENU && lp != ' ') return 0;
        break;
    default:
        break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

// The window has its own thread. DefWindowProc runs modal loops (system menu,
// moving or sizing the window) that do not return until the user is done; on
// the thread that calls PresentX that would stop the title's submissions, and
// a title treats a fence that does not advance as a lost device.
DWORD WINAPI PresentWindowThread(void* param) {
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(param);
    // Keep this module loaded for as long as the thread runs its code.
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                       reinterpret_cast<LPCSTR>(&BlackwallPresentWndProc), &self);

    const char* cls_name = "BlackwallPresentWindowClass";
    WNDCLASSEXA wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = BlackwallPresentWndProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = cls_name;
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    RegisterClassExA(&wc);

    RECT rc{0, 0, 1280, 720};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    const HWND hwnd = CreateWindowExA(
        0, cls_name, "Blackwall - Xbox Series X|S",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd) {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    }
    obj->present_hwnd = hwnd;
    SetEvent(obj->present_window_ready);  // obj is not used past this point

    if (hwnd) {
        MSG msg = {};
        while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }
    if (self) FreeLibraryAndExitThread(self, 0);
    return 0;
}

void StartPresentWindow(XboxD3D12CommandQueueProxy* obj) {
    obj->present_window_ready = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (!obj->present_window_ready) return;
    obj->present_window_thread = CreateThread(nullptr, 0, &PresentWindowThread, obj, 0, nullptr);
    if (obj->present_window_thread) WaitForSingleObject(obj->present_window_ready, INFINITE);
}

void StopPresentWindow(XboxD3D12CommandQueueProxy* obj) {
    if (obj->present_window_thread) {
        if (obj->present_hwnd) PostMessageA(obj->present_hwnd, kMsgDestroyPresentWindow, 0, 0);
        // The thread no longer touches obj; do not hang a Release on it.
        WaitForSingleObject(obj->present_window_thread, 5000);
        CloseHandle(obj->present_window_thread);
        obj->present_window_thread = nullptr;
    }
    if (obj->present_window_ready) {
        CloseHandle(obj->present_window_ready);
        obj->present_window_ready = nullptr;
    }
    obj->present_hwnd = nullptr;
}

DXGI_FORMAT NormalizeSwapChainFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

void DumpResourceToBmp(
    XboxD3D12CommandQueueProxy* obj,
    ID3D12Resource* src_res,
    D3D12_RESOURCE_STATES cur_state,
    const std::string& path) {
    if (!obj || !obj->pc_device || !obj->pc_queue || !obj->present_alloc || !obj->present_list || !src_res) return;
    D3D12_RESOURCE_DESC desc = src_res->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width == 0 || desc.Height == 0) return;
    if (desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT num_rows = 0;
    UINT64 row_size = 0;
    UINT64 total_bytes = 0;
    obj->pc_device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &num_rows, &row_size, &total_bytes);
    if (total_bytes == 0 || fp.Footprint.RowPitch == 0) return;

    D3D12_HEAP_PROPERTIES rb_heap = {};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rb_desc = {};
    rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_desc.Width = total_bytes;
    rb_desc.Height = 1;
    rb_desc.DepthOrArraySize = 1;
    rb_desc.MipLevels = 1;
    rb_desc.SampleDesc.Count = 1;
    rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* rb = nullptr;
    if (FAILED(obj->pc_device->CreateCommittedResource(
            &rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rb))) || !rb) {
        std::cerr << "[Blackwall][d3d12_xs] frame dump: readback buffer creation failed (" << path << ")" << std::endl;
        return;
    }

    obj->present_alloc->Reset();
    obj->present_list->Reset(obj->present_alloc, nullptr);

    if (cur_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = src_res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = cur_state;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        obj->present_list->ResourceBarrier(1, &b);
    }

    D3D12_TEXTURE_COPY_LOCATION dst_loc = {};
    dst_loc.pResource = rb;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_loc.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src_loc = {};
    src_loc.pResource = src_res;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src_loc.SubresourceIndex = 0;
    obj->present_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

    if (cur_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = src_res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = cur_state;
        obj->present_list->ResourceBarrier(1, &b);
    }

    if (SUCCEEDED(obj->present_list->Close())) {
        ID3D12CommandList* lists[] = {obj->present_list};
        obj->pc_queue->ExecuteCommandLists(1, lists);
        const uint64_t val = ++obj->present_fence_val;
        obj->pc_queue->Signal(obj->present_fence, val);
        if (obj->present_fence->GetCompletedValue() < val) {
            obj->present_fence->SetEventOnCompletion(val, obj->present_event);
            WaitForSingleObject(obj->present_event, 5000);
        }

        void* mapped = nullptr;
        D3D12_RANGE range{0, static_cast<SIZE_T>(total_bytes)};
        if (SUCCEEDED(rb->Map(0, &range, &mapped)) && mapped) {
            const uint32_t w = static_cast<uint32_t>(desc.Width);
            const uint32_t h = desc.Height;
            const uint32_t bmp_stride = ((w * 3u + 3u) & ~3u);
            const uint32_t pixel_bytes = bmp_stride * h;
            const uint32_t file_size = 54u + pixel_bytes;

            uint8_t hdr[54] = {};
            hdr[0] = 'B';
            hdr[1] = 'M';
            std::memcpy(hdr + 2, &file_size, 4);
            const uint32_t off = 54u;
            std::memcpy(hdr + 10, &off, 4);
            const uint32_t dib = 40u;
            std::memcpy(hdr + 14, &dib, 4);
            std::memcpy(hdr + 18, &w, 4);
            std::memcpy(hdr + 22, &h, 4);
            const uint16_t planes = 1u;
            const uint16_t bpp = 24u;
            std::memcpy(hdr + 26, &planes, 2);
            std::memcpy(hdr + 28, &bpp, 2);
            std::memcpy(hdr + 34, &pixel_bytes, 4);

            const bool is_bgra = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                  desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                                  desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS);
            std::ofstream out(path, std::ios::binary);
            if (!out) {
                std::cerr << "[Blackwall][d3d12_xs] frame dump: cannot open " << path << std::endl;
            }
            if (out) {
                out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
                std::vector<uint8_t> row_buf(bmp_stride, 0);
                const auto* base = static_cast<const uint8_t*>(mapped);
                uint64_t non_black = 0;
                for (uint32_t y = 0; y < h; ++y) {
                    const uint32_t src_y = h - 1u - y;
                    const uint8_t* srow = base + static_cast<size_t>(src_y) * fp.Footprint.RowPitch;
                    for (uint32_t x = 0; x < w; ++x) {
                        const uint8_t c0 = srow[x * 4 + 0];
                        const uint8_t c1 = srow[x * 4 + 1];
                        const uint8_t c2 = srow[x * 4 + 2];
                        const uint8_t r = is_bgra ? c2 : c0;
                        const uint8_t g = c1;
                        const uint8_t b = is_bgra ? c0 : c2;
                        row_buf[x * 3 + 0] = b;
                        row_buf[x * 3 + 1] = g;
                        row_buf[x * 3 + 2] = r;
                        if (r || g || b) ++non_black;
                    }
                    out.write(reinterpret_cast<const char*>(row_buf.data()), static_cast<std::streamsize>(bmp_stride));
                }
                std::cerr << "[Blackwall][d3d12_xs] Dumped frame to " << path
                          << " (" << w << "x" << h << ", fmt=" << desc.Format
                          << ", non_black_pixels=" << non_black << "/" << (static_cast<uint64_t>(w) * h) << ")\n";
            }
            D3D12_RANGE empty_range{0, 0};
            rb->Unmap(0, &empty_range);
        }
    }
    rb->Release();
}

// ---------------------------------------------------------------------------
// F35: present composition (the console's HUD layers), plane scaling and HDR10
// ---------------------------------------------------------------------------
//
// The console's display controller composites a frame and the HUD layers a title
// hands it in one PresentX call. On this host the frame is a copy into the back
// buffer and each layer after it is a textured quad drawn over that copy, sampled
// with a bilinear filter so a layer that is not its destination's own size is
// scaled instead of sitting in one corner. A layer the composition cannot use (a
// resource that is not a 2D texture, a device that will not build the pipeline)
// is skipped with one diagnostic and the frame still goes out: the composition is
// never a reason to drop a present.
//
// HDR10 is the same chain with a stated colour space: a 10-bit back buffer the
// presenter asked to send as HDR is presented in PQ over Rec.2020, everything else
// stays in the sRGB space the desktop composites in.
bool Hdr10Requested() {
    const char* on = std::getenv("BLACKWALL_HDR10");
    return on != nullptr && on[0] != '\0' && on[0] != '0';
}

struct PresentComposePipeline {
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* srv_heap = nullptr;
    UINT srv_stride = 0;
    bool ready = false;
};

const char* kPresentComposeHlsl = R"(
cbuffer Quad : register(b0) {
    // The destination rectangle in NDC: x0, y0, x1, y1.
    float4 rect;
    // The layer's own opacity, so a HUD plane can be faded by the title.
    float alpha;
    float3 pad;
};
Texture2D<float4> Layer : register(t0);
SamplerState LayerSampler : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    // Two triangles covering the destination rectangle.
    float2 corners[6] = {
        float2(0, 0), float2(1, 0), float2(0, 1),
        float2(1, 0), float2(1, 1), float2(0, 1)
    };
    float2 c = corners[id];
    VSOut o;
    o.pos = float4(lerp(rect.xy, rect.zw, c), 0.0, 1.0);
    o.uv = c;
    return o;
}

float4 PSMain(VSOut i) : SV_Target {
    float4 c = Layer.Sample(LayerSampler, i.uv);
    return float4(c.rgb, c.a * alpha);
}
)";

bool BuildPresentComposePipeline(ID3D12Device* device, PresentComposePipeline& pipeline) {
    if (pipeline.ready) return true;
    if (!device) return false;

    ID3DBlob* vs_blob = nullptr;
    ID3DBlob* ps_blob = nullptr;
    ID3DBlob* error = nullptr;
    struct Target {
        const char* entry;
        const char* profile;
        ID3DBlob** out;
    };
    const Target targets[2] = {{"VSMain", "vs_5_0", &vs_blob}, {"PSMain", "ps_5_0", &ps_blob}};
    for (const Target& target : targets) {
        if (FAILED(D3DCompile(kPresentComposeHlsl, std::strlen(kPresentComposeHlsl),
                              "present_compose.hlsl", nullptr, nullptr, target.entry, target.profile,
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, target.out, &error))) {
            if (error) error->Release();
            if (vs_blob) vs_blob->Release();
            return false;
        }
        if (error) {
            error->Release();
            error = nullptr;
        }
    }

    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 1;
    srv_range.BaseShaderRegister = 0;
    srv_range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = 8;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srv_range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ShaderRegister = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 2;
    rs_desc.pParameters = params;
    rs_desc.NumStaticSamplers = 1;
    rs_desc.pStaticSamplers = &sampler;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                    D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                    D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

    ID3DBlob* signature = nullptr;
    bool ok = false;
    if (SUCCEEDED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error)) &&
        signature != nullptr) {
        if (SUCCEEDED(device->CreateRootSignature(0, signature->GetBufferPointer(),
                                                  signature->GetBufferSize(),
                                                  __uuidof(ID3D12RootSignature),
                                                  reinterpret_cast<void**>(&pipeline.root))) &&
            pipeline.root != nullptr) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
            pso_desc.pRootSignature = pipeline.root;
            pso_desc.VS = {vs_blob->GetBufferPointer(), vs_blob->GetBufferSize()};
            pso_desc.PS = {ps_blob->GetBufferPointer(), ps_blob->GetBufferSize()};
            pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pso_desc.RasterizerState.DepthClipEnable = TRUE;
            pso_desc.BlendState.RenderTarget[0].BlendEnable = TRUE;
            pso_desc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
            pso_desc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            pso_desc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
            pso_desc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
            pso_desc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            pso_desc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
            pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pso_desc.SampleMask = UINT_MAX;
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pso_desc.NumRenderTargets = 1;
            pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            pso_desc.SampleDesc.Count = 1;
            ok = SUCCEEDED(device->CreateGraphicsPipelineState(
                     &pso_desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pipeline.pso))) &&
                 pipeline.pso != nullptr;
        }
        signature->Release();
    }
    if (error) error->Release();
    vs_blob->Release();
    ps_blob->Release();

    // A shader-visible heap with one SRV per layer the composition can draw.
    if (ok) {
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap_desc.NumDescriptors = static_cast<UINT>(d3d12x::kMaxPresentPlanes);
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ok = SUCCEEDED(device->CreateDescriptorHeap(&heap_desc, __uuidof(ID3D12DescriptorHeap),
                                                    reinterpret_cast<void**>(&pipeline.srv_heap))) &&
             pipeline.srv_heap != nullptr;
        pipeline.srv_stride =
            device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    pipeline.ready = ok;
    return ok;
}

// One layer of a composed present, already resolved to its host resource.
struct ComposeLayer {
    ID3D12Resource* resource = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    d3d12x::Rect destination;
    bool overlay = false;
};

// The destination rectangle of a layer in normalised device coordinates, and the
// scale factors a layer that is not its destination's size is sampled with.
bool PresentScale(const d3d12x::Rect& destination, uint32_t back_buffer_width,
                  uint32_t back_buffer_height, uint32_t source_width, uint32_t source_height,
                  float out_rect_ndc[4], float* out_scale_x, float* out_scale_y) {
    if (out_rect_ndc == nullptr || back_buffer_width == 0 || back_buffer_height == 0) return false;
    if (destination.empty()) return false;
    const float w = static_cast<float>(back_buffer_width);
    const float h = static_cast<float>(back_buffer_height);
    out_rect_ndc[0] = static_cast<float>(destination.left) / w * 2.0f - 1.0f;
    out_rect_ndc[1] = 1.0f - static_cast<float>(destination.top) / h * 2.0f;
    out_rect_ndc[2] = static_cast<float>(destination.right) / w * 2.0f - 1.0f;
    out_rect_ndc[3] = 1.0f - static_cast<float>(destination.bottom) / h * 2.0f;
    if (out_scale_x) {
        *out_scale_x = static_cast<float>(destination.width()) /
                       static_cast<float>(source_width != 0 ? source_width : destination.width());
    }
    if (out_scale_y) {
        *out_scale_y = static_cast<float>(destination.height()) /
                       static_cast<float>(source_height != 0 ? source_height : destination.height());
    }
    return true;
}

// Composes the layers after the frame onto the back buffer. The back buffer is in
// COPY_DEST when this is called and is in COPY_DEST when it returns, so the
// caller's own barriers still apply around it.
bool ComposePresentPlanes(XboxD3D12CommandQueueProxy* obj, ID3D12Resource* back_buffer,
                          const std::vector<ComposeLayer>& layers,
                          const d3d12x::PresentCompositionPlan& plan, bool* out_used_pipeline) {
    if (out_used_pipeline) *out_used_pipeline = false;
    if (!obj || !obj->present_list || !obj->pc_device || !back_buffer) return false;
    std::vector<const ComposeLayer*> overlays;
    for (const ComposeLayer& layer : layers) {
        if (layer.overlay && layer.resource != nullptr) overlays.push_back(&layer);
    }
    if (overlays.empty()) return false;
    if (overlays.size() > d3d12x::kMaxPresentPlanes - 1) overlays.resize(d3d12x::kMaxPresentPlanes - 1);

    if (obj->compose == nullptr) obj->compose = new PresentComposePipeline();
    if (!BuildPresentComposePipeline(obj->pc_device, *obj->compose)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::cerr << "[Blackwall][d3d12_xs] the present composition pipeline could not be built; "
                         "the HUD layers are not composed\n";
        }
        return false;
    }

    // An RTV for the back buffer, made once per queue.
    if (!obj->present_rtv_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{};
        rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtv_desc.NumDescriptors = 1;
        if (FAILED(obj->pc_device->CreateDescriptorHeap(&rtv_desc, __uuidof(ID3D12DescriptorHeap),
                                                        reinterpret_cast<void**>(&obj->present_rtv_heap))) ||
            !obj->present_rtv_heap) {
            return false;
        }
        obj->present_rtv_handle = obj->present_rtv_heap->GetCPUDescriptorHandleForHeapStart();
    }

    ID3D12GraphicsCommandList* list = obj->present_list;
    const D3D12_RESOURCE_DESC bb_desc = back_buffer->GetDesc();

    D3D12_RESOURCE_BARRIER to_rt{};
    to_rt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_rt.Transition.pResource = back_buffer;
    to_rt.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_rt.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_rt.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    list->ResourceBarrier(1, &to_rt);

    obj->pc_device->CreateRenderTargetView(back_buffer, nullptr, obj->present_rtv_handle);
    list->OMSetRenderTargets(1, &obj->present_rtv_handle, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(bb_desc.Width),
                            static_cast<float>(bb_desc.Height), 0.0f, 1.0f};
    D3D12_RECT scissor{0, 0, static_cast<LONG>(bb_desc.Width), static_cast<LONG>(bb_desc.Height)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    ID3D12DescriptorHeap* heaps[] = {obj->compose->srv_heap};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(obj->compose->root);
    list->SetPipelineState(obj->compose->pso);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    std::vector<const ComposeLayer*> transitioned;
    UINT slot = 0;
    bool drew = false;
    for (const ComposeLayer* layer : overlays) {
        const D3D12_RESOURCE_DESC layer_desc = layer->resource->GetDesc();
        if (layer_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) continue;
        float rect_ndc[4] = {};
        if (!PresentScale(layer->destination, static_cast<uint32_t>(bb_desc.Width),
                          static_cast<uint32_t>(bb_desc.Height), static_cast<uint32_t>(layer_desc.Width),
                          layer_desc.Height, rect_ndc, nullptr, nullptr)) {
            continue;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = layer_desc.Format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE handle = obj->compose->srv_heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(slot) * obj->compose->srv_stride;
        obj->pc_device->CreateShaderResourceView(layer->resource, &srv, handle);

        if (layer->state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
            D3D12_RESOURCE_BARRIER in{};
            in.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            in.Transition.pResource = layer->resource;
            in.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            in.Transition.StateBefore = layer->state;
            in.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            list->ResourceBarrier(1, &in);
            transitioned.push_back(layer);
        }
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = obj->compose->srv_heap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += static_cast<UINT64>(slot) * obj->compose->srv_stride;
        float constants[8] = {rect_ndc[0], rect_ndc[1], rect_ndc[2], rect_ndc[3], 1.0f, 0.0f, 0.0f, 0.0f};
        list->SetGraphicsRoot32BitConstants(0, 8, constants, 0);
        list->SetGraphicsRootDescriptorTable(1, gpu);
        list->DrawInstanced(6, 1, 0, 0);
        drew = true;
        ++slot;
        if (slot == d3d12x::kMaxPresentPlanes) break;
    }

    for (const ComposeLayer* layer : transitioned) {
        D3D12_RESOURCE_BARRIER out{};
        out.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        out.Transition.pResource = layer->resource;
        out.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        out.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        out.Transition.StateAfter = layer->state;
        list->ResourceBarrier(1, &out);
    }

    D3D12_RESOURCE_BARRIER to_copy{};
    to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy.Transition.pResource = back_buffer;
    to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(1, &to_copy);

    if (out_used_pipeline) *out_used_pipeline = drew;
    if (TraceEnabled() && drew) {
        static std::atomic<uint64_t> composed{0};
        const uint64_t k = composed.fetch_add(1, std::memory_order_relaxed) + 1;
        if (k <= 4 || (k % 60) == 0) {
            std::cerr << "[Blackwall][d3d12_xs] PresentX composed " << slot << " plane(s), scaled="
                      << (plan.scaled ? 1 : 0) << ", hdr10=" << (plan.hdr10 ? 1 : 0) << "\n";
        }
    }
    return drew;
}

void EnsurePresentSwapChain(XboxD3D12CommandQueueProxy* obj, UINT w, UINT h, DXGI_FORMAT src_fmt) {
    if (!obj || obj->present_init_attempted || !obj->pc_device || !obj->pc_queue) return;
    obj->present_init_attempted = true;

    StartPresentWindow(obj);
    if (!obj->present_hwnd) return;

    IDXGIFactory4* factory = nullptr;
    if (FAILED(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory))) || !factory) {
        return;
    }

    obj->swap_w = (w > 0) ? w : 1920;
    obj->swap_h = (h > 0) ? h : 1080;
    obj->swap_fmt = NormalizeSwapChainFormat(src_fmt);

    DXGI_SWAP_CHAIN_DESC1 sc_desc = {};
    sc_desc.Width = obj->swap_w;
    sc_desc.Height = obj->swap_h;
    sc_desc.Format = obj->swap_fmt;
    sc_desc.SampleDesc.Count = 1;
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.BufferCount = 3;
    sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc_desc.Scaling = DXGI_SCALING_STRETCH;
    // F35: a 10-bit back buffer the presenter asked to send as HDR is created in
    // the HDR10 colour space (PQ over Rec.2020), which the chain below is also
    // told with SetColorSpace1.
    obj->swap_hdr10 = Hdr10Requested() && obj->swap_fmt == DXGI_FORMAT_R10G10B10A2_UNORM;

    IDXGISwapChain1* sc1 = nullptr;
    HRESULT hr = factory->CreateSwapChainForHwnd(
        obj->pc_queue, obj->present_hwnd, &sc_desc, nullptr, nullptr, &sc1);
    // DXGI's own Alt+Enter switch leaves every Present failing.
    factory->MakeWindowAssociation(obj->present_hwnd, DXGI_MWA_NO_ALT_ENTER);
    factory->Release();
    if (FAILED(hr) || !sc1) {
        std::cerr << "[Blackwall][d3d12_xs] CreateSwapChainForHwnd failed hr=0x"
                  << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
        return;
    }
    sc1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&obj->swapchain));
    sc1->Release();
    if (obj->swap_hdr10 && obj->swapchain != nullptr) {
        const HRESULT cs_hr =
            obj->swapchain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        if (FAILED(cs_hr)) {
            // The chain keeps the space it was created with; the frame is still
            // presented, in the sRGB space the desktop composites in.
            obj->swap_hdr10 = false;
            std::cerr << "[Blackwall][d3d12_xs] SetColorSpace1(HDR10) failed hr=0x" << std::hex
                      << static_cast<uint32_t>(cs_hr) << std::dec << "; presenting in sRGB\n";
        }
    }

    // F21: the chain's own output is the display's clock. Naming it here is what
    // makes hardware VSync possible: until an output answers WaitForVBlank, a
    // frame is held by the runner's timer instead.
    PresentPacingAttachSwapChain(static_cast<IDXGISwapChain*>(obj->swapchain));

    obj->pc_device->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
        reinterpret_cast<void**>(&obj->present_alloc));
    if (obj->present_alloc) {
        obj->pc_device->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, obj->present_alloc, nullptr,
            __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&obj->present_list));
        if (obj->present_list) obj->present_list->Close();
    }
    obj->pc_device->CreateFence(
        0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&obj->present_fence));
    obj->present_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    std::cerr << "[Blackwall][d3d12_xs] SwapChain created (" << obj->swap_w << "x" << obj->swap_h
              << ", fmt=" << obj->swap_fmt << ", sc=" << obj->swapchain << ")\n";
}
#endif

intptr_t BLACKWALL_GDK_CALLBACK QueueProxyPresentX(
    void* self, uintptr_t planeCount, uintptr_t pPlaneParams, uintptr_t pPresentParams) {
    static std::atomic<uint64_t> present_count{0};
    const uint64_t n = present_count.fetch_add(1, std::memory_order_relaxed) + 1;
    g_frame_epoch.fetch_add(1, std::memory_order_relaxed);
    // F76: the frame's fault readback. The GPU side of a frame's translated
    // shaders has had its whole run by present, so the pages it faulted on are
    // known and the next frame's dispatches resolve them.
    DrainGpuVaFaultsForFrame();
    // F21: the frame's slot. A title that waited for the frame origin through
    // WaitFrameEventX already took it there; a title that presents straight from
    // its own loop takes it here, before the copy is recorded, so the latency the
    // telemetry reports is the work between the slot and the flip.
    PresentPacingPresentBegin();
    // A present that had no swap chain to present to (a headless run) is still a
    // frame the runner took; one the host refused is not.
    bool presented = true;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    // The console plane block begins with the frame token, then the resource
    // count, then the resource array (docs/D3D12X_TRANSLATION.md, section 5).
    // Reading it by role is what keeps this file free of raw offsets.
    d3d12x::PresentPlane plane;
    // F35: the console composes its HUD layers in the same call as the frame, so
    // the plane block is read for every plane it names. The first plane's block is
    // the token, the resource count and the resources; the layers after it are
    // read at the stride this shim documents (token, resource count, resource,
    // destination rectangle packed as two 32-bit pairs).
    std::vector<d3d12x::PresentPlane> plane_blocks;
    std::vector<ComposeLayer> compose_layers;
    XboxD3D12ResourceProxy* src_proxy = nullptr;
    if (D3d12xTranslateEnabled()) {
        if (pPlaneParams && planeCount > 0) {
            const auto* qwords = reinterpret_cast<const uint64_t*>(pPlaneParams);
            plane.token = qwords[0];
            plane.resource_count = static_cast<uint32_t>(qwords[1]);
            plane.first_resource = reinterpret_cast<const void*>(qwords[2]);
        }
        if (plane.resource_count > 0 && plane.first_resource != nullptr) {
            auto* cand = reinterpret_cast<XboxD3D12ResourceProxy*>(const_cast<void*>(plane.first_resource));
            if (cand->lpVtbl == kXboxResourceProxyVtbl.data()) {
                src_proxy = cand;
            } else {
                auto* deref = *reinterpret_cast<XboxD3D12ResourceProxy* const*>(plane.first_resource);
                if (deref && deref->lpVtbl == kXboxResourceProxyVtbl.data()) {
                    src_proxy = deref;
                }
            }
        }
    } else if (pPlaneParams && planeCount > 0) {
        const auto* qwords = reinterpret_cast<const uint64_t*>(pPlaneParams);
        if (qwords[1] > 0 && qwords[2] != 0) {
            auto* cand = reinterpret_cast<XboxD3D12ResourceProxy*>(qwords[2]);
            if (cand->lpVtbl == kXboxResourceProxyVtbl.data()) {
                src_proxy = cand;
            } else {
                auto* deref = *reinterpret_cast<XboxD3D12ResourceProxy* const*>(qwords[2]);
                if (deref && deref->lpVtbl == kXboxResourceProxyVtbl.data()) {
                    src_proxy = deref;
                }
            }
        }
    }

    if (src_proxy && src_proxy->pc_res && obj && obj->pc_device && obj->pc_queue) {
        const D3D12_RESOURCE_DESC sdesc = src_proxy->pc_res->GetDesc();
        EnsurePresentSwapChain(obj, static_cast<UINT>(sdesc.Width), sdesc.Height, sdesc.Format);

        // The layers after the frame: each is read from its own block and resolved
        // through the D3D12 shim's resource proxies the same way the frame is.
        if (planeCount > 1 && pPlaneParams) {
            const auto* qwords = reinterpret_cast<const uint64_t*>(pPlaneParams);
            const uintptr_t limit = std::min<uintptr_t>(planeCount, d3d12x::kMaxPresentPlanes);
            for (uintptr_t i = 0; i < limit; ++i) {
                const uint64_t* block = qwords + i * 4u;
                d3d12x::PresentPlane extra;
                extra.token = block[0];
                extra.resource_count = static_cast<uint32_t>(block[1]);
                extra.first_resource = reinterpret_cast<const void*>(block[2]);
                const uint32_t rect_words[2] = {static_cast<uint32_t>(block[3] & 0xFFFFFFFFull),
                                                static_cast<uint32_t>(block[3] >> 32)};
                extra.has_destination_rect = true;
                extra.destination_rect.left = static_cast<int32_t>(rect_words[0] & 0xFFFFu);
                extra.destination_rect.top = static_cast<int32_t>(rect_words[0] >> 16);
                extra.destination_rect.right = static_cast<int32_t>(rect_words[1] & 0xFFFFu);
                extra.destination_rect.bottom = static_cast<int32_t>(rect_words[1] >> 16);
                if (extra.first_resource != nullptr) {
                    auto* layer_proxy = reinterpret_cast<XboxD3D12ResourceProxy*>(
                        const_cast<void*>(extra.first_resource));
                    if (layer_proxy->lpVtbl != kXboxResourceProxyVtbl.data()) {
                        auto* deref = *reinterpret_cast<XboxD3D12ResourceProxy* const*>(
                            extra.first_resource);
                        layer_proxy = deref;
                    }
                    if (layer_proxy != nullptr && layer_proxy->pc_res != nullptr) {
                        const D3D12_RESOURCE_DESC layer_desc = layer_proxy->pc_res->GetDesc();
                        extra.source_width = static_cast<uint32_t>(layer_desc.Width);
                        extra.source_height = layer_desc.Height;
                        ComposeLayer layer;
                        layer.resource = layer_proxy->pc_res;
                        layer.state = static_cast<D3D12_RESOURCE_STATES>(
                            layer_proxy->tracked_state.load(std::memory_order_relaxed));
                        layer.destination = extra.destination_rect;
                        layer.overlay = i != 0;
                        compose_layers.push_back(layer);
                    }
                }
                plane_blocks.push_back(extra);
            }
        }

        const auto cur_state = static_cast<D3D12_RESOURCE_STATES>(
            src_proxy->tracked_state.load(std::memory_order_relaxed));

        if (D3d12xTranslateEnabled()) {
            // The plan says whether the copy below is the right copy, and its
            // diagnostics are what a mismatched frame looks like in the log.
            d3d12x::ConsolePresent console_present;
            console_present.plane_count = plane.resource_count > 0 ? 1 : 0;
            console_present.planes = plane.resource_count > 0 ? &plane : nullptr;

            d3d12x::PresentTarget present_target;
            present_target.swap_chain_ready = obj->swapchain != nullptr;
            present_target.flip_model = true;  // EnsurePresentSwapChain asks for FLIP_DISCARD
            present_target.back_buffer_width = obj->swap_w;
            present_target.back_buffer_height = obj->swap_h;
            present_target.back_buffer_format = static_cast<uint32_t>(obj->swap_fmt);
            present_target.source_in_present_state = cur_state == D3D12_RESOURCE_STATE_PRESENT;
            present_target.source_width = static_cast<uint32_t>(sdesc.Width);
            present_target.source_height = sdesc.Height;
            present_target.source_format = static_cast<uint32_t>(sdesc.Format);

            const d3d12x::PcPresentPlan present_plan =
                d3d12x::PlanPresent(console_present, present_target);
            if (TraceEnabled()) {
                for (const std::string& note : present_plan.diagnostics) {
                    std::cerr << "[Blackwall][d3d12_xs] PresentX(#" << n << "): " << note << "\n";
                }
            }
        }

        if (obj->swapchain && obj->present_alloc && obj->present_list && obj->present_fence && obj->present_event) {
            const UINT bb_idx = obj->swapchain->GetCurrentBackBufferIndex();
            ID3D12Resource* bb = nullptr;
            if (SUCCEEDED(obj->swapchain->GetBuffer(bb_idx, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&bb))) && bb) {
                if (obj->present_fence->GetCompletedValue() < obj->present_fence_val) {
                    obj->present_fence->SetEventOnCompletion(obj->present_fence_val, obj->present_event);
                    WaitForSingleObject(obj->present_event, 2000);
                }
                obj->present_alloc->Reset();
                obj->present_list->Reset(obj->present_alloc, nullptr);

                D3D12_RESOURCE_BARRIER pre[2] = {};
                UINT pre_n = 0;
                if (cur_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                    pre[pre_n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    pre[pre_n].Transition.pResource = src_proxy->pc_res;
                    pre[pre_n].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    pre[pre_n].Transition.StateBefore = cur_state;
                    pre[pre_n].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    ++pre_n;
                }
                pre[pre_n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                pre[pre_n].Transition.pResource = bb;
                pre[pre_n].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                pre[pre_n].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                pre[pre_n].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                ++pre_n;
                obj->present_list->ResourceBarrier(pre_n, pre);

                obj->present_list->CopyResource(bb, src_proxy->pc_res);

                // F35: the HUD layers the console's display controller would
                // composite are drawn over the frame here, on the same list and
                // before the frame is presented.
                if (!compose_layers.empty()) {
                    d3d12x::ConsolePresent console_planes;
                    console_planes.plane_count = plane_blocks.size();
                    console_planes.planes = plane_blocks.data();
                    d3d12x::PresentPlane frame_plane = plane;
                    frame_plane.source_width = static_cast<uint32_t>(sdesc.Width);
                    frame_plane.source_height = sdesc.Height;
                    std::vector<d3d12x::PresentPlane> all_planes;
                    all_planes.push_back(frame_plane);
                    for (const d3d12x::PresentPlane& extra : plane_blocks) all_planes.push_back(extra);
                    console_planes.plane_count = all_planes.size();
                    console_planes.planes = all_planes.data();

                    d3d12x::PresentTarget compose_target;
                    compose_target.swap_chain_ready = obj->swapchain != nullptr;
                    compose_target.flip_model = true;
                    compose_target.back_buffer_width = obj->swap_w;
                    compose_target.back_buffer_height = obj->swap_h;
                    compose_target.back_buffer_format = static_cast<uint32_t>(obj->swap_fmt);
                    compose_target.source_width = static_cast<uint32_t>(sdesc.Width);
                    compose_target.source_height = sdesc.Height;
                    compose_target.source_format = static_cast<uint32_t>(sdesc.Format);
                    const d3d12x::PresentCompositionPlan composition =
                        d3d12x::PlanPresentComposition(console_planes, compose_target,
                                                       Hdr10Requested());
                    if (TraceEnabled()) {
                        for (const std::string& note : composition.diagnostics) {
                            std::cerr << "[Blackwall][d3d12_xs] PresentX(#" << n
                                      << ") composition: " << note << "\n";
                        }
                    }
                    bool used_pipeline = false;
                    ComposePresentPlanes(obj, bb, compose_layers, composition, &used_pipeline);
                }

                D3D12_RESOURCE_BARRIER post[2] = {};
                UINT post_n = 0;
                if (cur_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                    post[post_n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    post[post_n].Transition.pResource = src_proxy->pc_res;
                    post[post_n].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    post[post_n].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    post[post_n].Transition.StateAfter = cur_state;
                    ++post_n;
                }
                post[post_n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                post[post_n].Transition.pResource = bb;
                post[post_n].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                post[post_n].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                post[post_n].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                ++post_n;
                obj->present_list->ResourceBarrier(post_n, post);

                if (SUCCEEDED(obj->present_list->Close())) {
                    ID3D12CommandList* lists[] = {obj->present_list};
                    obj->pc_queue->ExecuteCommandLists(1, lists);
                    const HRESULT present_hr = obj->swapchain->Present(0, 0);
                    if (present_hr != S_OK) {
                        // A present the output did not take is counted as a frame
                        // the host refused, which is what separates a run with a
                        // lost window from one that is simply slow.
                        presented = false;
                        // The game keeps running when the output is lost, so say so.
                        static std::atomic<uint64_t> not_ok{0};
                        const uint64_t k = not_ok.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (k == 1 || (k % 1000) == 0) {
                            std::cerr << "[Blackwall][d3d12_xs] Present returned 0x" << std::hex
                                      << static_cast<uint32_t>(present_hr) << std::dec << " (frame " << n << ", "
                                      << k << " so far)\n";
                        }
                    }
                    const uint64_t val = ++obj->present_fence_val;
                    obj->pc_queue->Signal(obj->present_fence, val);
                }
                bb->Release();
            }
        }

        if (const char* dump_path = std::getenv("BLACKWALL_DUMP_FRAME"); dump_path && dump_path[0] != '\0') {
            // Frames to dump: BLACKWALL_DUMP_FRAME_AT="5,30,90" (the default).
            static const std::vector<uint64_t> dump_frames = [] {
                std::vector<uint64_t> frames;
                const char* at = std::getenv("BLACKWALL_DUMP_FRAME_AT");
                std::istringstream list(at && at[0] ? at : "5,30,90");
                for (std::string item; std::getline(list, item, ',');) {
                    char* end = nullptr;
                    const unsigned long long v = std::strtoull(item.c_str(), &end, 10);
                    if (end != item.c_str()) frames.push_back(v);
                }
                return frames;
            }();
            if (std::find(dump_frames.begin(), dump_frames.end(), static_cast<uint64_t>(n)) != dump_frames.end()) {
                DumpResourceToBmp(obj, src_proxy->pc_res, cur_state, std::string(dump_path) + "_" + std::to_string(n) + ".bmp");
            }
        }
    }
#endif
    if (TraceEnabled() && (n <= 10 || (n % 60) == 0)) {
        std::cerr << "[Blackwall][d3d12_xs] Queue::PresentX(#" << n
                  << ", q=" << self << ", src=" << src_proxy
                  << ", planes=" << planeCount
                  << ", draws=" << g_draw_instanced_count.load(std::memory_order_relaxed)
                  << "/" << g_draw_indexed_count.load(std::memory_order_relaxed)
                  << ", clears=" << g_clear_rtv_count.load(std::memory_order_relaxed)
                  << ", setRT=" << g_om_set_rt_count.load(std::memory_order_relaxed)
                  << ") -> S_OK\n";
    }
    PresentPacingEndFrame(presented);
    MaybePrintStats(n);
    return 0;
}

#if defined(_WIN32)
// The host heap a title's heap becomes when it is used as a tile pool, made on
// the first mapping rather than when the title created a heap it may never map.
// Defined below the device proxy, whose host device the pool is created on.
ID3D12Heap* EnsureTilePoolHeap(XboxD3D12HeapProxy* heap);
#endif

// ID3D12CommandQueue::UpdateTileMappings. The regions and ranges are the title's
// own; what this adds is the check that each names tiles the resource has and
// tiles the pool holds, and the bookkeeping of which tiles are backed.
intptr_t BLACKWALL_GDK_CALLBACK QueueProxyUpdateTileMappings(
    void* self, uintptr_t pResource, uintptr_t numRegions, uintptr_t pStartCoords,
    uintptr_t pRegionSizes, uintptr_t pHeap, uintptr_t numRanges, uintptr_t pRangeFlags,
    uintptr_t pHeapRangeStartOffsets, uintptr_t pRangeTileCounts, uintptr_t flags) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    auto* res = reinterpret_cast<XboxD3D12ResourceProxy*>(pResource);
    auto* heap = reinterpret_cast<XboxD3D12HeapProxy*>(pHeap);
    if (!obj || !obj->pc_queue || !res || !res->pc_res) return static_cast<intptr_t>(E_INVALIDARG);
    const UINT regions = static_cast<UINT>(numRegions);
    const UINT ranges = static_cast<UINT>(numRanges);
    const auto* starts = reinterpret_cast<const D3D12_TILED_RESOURCE_COORDINATE*>(pStartCoords);
    const auto* sizes = reinterpret_cast<const D3D12_TILE_REGION_SIZE*>(pRegionSizes);
    const auto* range_flags = reinterpret_cast<const D3D12_TILE_RANGE_FLAGS*>(pRangeFlags);
    const auto* range_starts = reinterpret_cast<const UINT*>(pHeapRangeStartOffsets);
    const auto* range_counts = reinterpret_cast<const UINT*>(pRangeTileCounts);
    if (regions != 0 && (!starts || !sizes)) return static_cast<intptr_t>(E_INVALIDARG);
    if (ranges != 0 && !range_counts) return static_cast<intptr_t>(E_INVALIDARG);
    if (regions == 0) {
        // A mapping that names no region has nothing to map, and the host refuses
        // a region count of zero: the call is answered here so it never reaches a
        // debug layer that would store the refusal as an error.
        g_tile_mapping_refusals.fetch_add(1, std::memory_order_relaxed);
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] Queue::UpdateTileMappings refused: no region "
                         "is named\n";
        }
        return static_cast<intptr_t>(E_INVALIDARG);
    }

    // The plan is built from the title's own numbers and refused whole: a range
    // this code cannot follow would leave the bookkeeping saying one thing and
    // the host another.
    bool tracked = res->tiled != nullptr;
    // A region or a range the resource or the pool cannot serve is refused whole
    // and never reaches the host. A resource the runner does not track is
    // forwarded as the title stated it, and the host answers for it.
    bool invalid = false;
    std::vector<TileMappedRegion> plan;
    uint64_t region_tiles = 0;
    for (UINT i = 0; tracked && i < regions; ++i) {
        blackwall::gpu::xg::TileCoordinate start;
        start.x = starts[i].X;
        start.y = starts[i].Y;
        start.z = starts[i].Z;
        start.subresource = starts[i].Subresource;
        blackwall::gpu::xg::TileRegionSize size;
        size.use_box = sizes[i].UseBox != 0;
        size.num_tiles = sizes[i].NumTiles;
        size.width = sizes[i].Width;
        size.height = sizes[i].Height;
        size.depth = sizes[i].Depth;
        TileMappedRegion entry;
        if (!blackwall::gpu::xg::ResolveTileRegion(res->tiled->tiling.data(),
                                                   static_cast<uint32_t>(res->tiled->tiling.size()),
                                                   start, size, &entry.region)) {
            invalid = true;
            tracked = false;
            break;
        }
        plan.push_back(entry);
        region_tiles += entry.region.tile_count;
    }

    // The ranges back the regions in order, so the pool tile of a range is where
    // the previous one stopped unless the title named a pool tile itself.
    uint64_t range_tiles = 0;
    uint64_t pool_cursor = 0;
    const uint64_t pool_tiles = heap ? heap->tile_count : 0;
    for (UINT i = 0; tracked && i < ranges; ++i) {
        const UINT count = range_counts[i];
        if (count == 0) continue;
        const auto f = range_flags ? range_flags[i] : D3D12_TILE_RANGE_FLAG_NONE;
        if (f & D3D12_TILE_RANGE_FLAG_NULL) {
            // Backed by nothing: the tiles read as zeroes and refuse a write.
        } else if (f & D3D12_TILE_RANGE_FLAG_SKIP) {
            // Left exactly as they are.
        } else {
            const uint64_t first = range_starts ? range_starts[i] : pool_cursor;
            const bool reuse = (f & D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE) != 0;
            if (first >= pool_tiles || first + (reuse ? 1 : count) > pool_tiles) {
                invalid = true;
                tracked = false;
                break;
            }
            pool_cursor = first + count;
        }
        range_tiles += count;
    }
    if (tracked && ranges == 0) {
        // No range unmaps everything the regions name.
        for (auto& entry : plan) entry.action = TileAction::kUnmap;
    } else if (tracked) {
        if (range_tiles != region_tiles) {
            // The ranges have to back exactly the tiles the regions name.
            invalid = true;
            tracked = false;
        } else {
            // Walk the regions and the ranges together.
            size_t region = 0;
            uint64_t used = 0;
            pool_cursor = 0;
            for (UINT i = 0; i < ranges; ++i) {
                const UINT count = range_counts[i];
                if (count == 0) continue;
                const auto f = range_flags ? range_flags[i] : D3D12_TILE_RANGE_FLAG_NONE;
                const bool reuse = (f & D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE) != 0;
                const uint64_t first = range_starts ? range_starts[i] : pool_cursor;
                pool_cursor = first + count;
                uint64_t left = count;
                while (left > 0 && region < plan.size()) {
                    auto& entry = plan[region];
                    const uint64_t remaining =
                        entry.region.tile_count > used ? entry.region.tile_count - used : 0;
                    const uint64_t take = std::min<uint64_t>(left, remaining);
                    TileAction action = TileAction::kMap;
                    if (f & D3D12_TILE_RANGE_FLAG_NULL) action = TileAction::kUnmap;
                    if (f & D3D12_TILE_RANGE_FLAG_SKIP) action = TileAction::kKeep;
                    if (used == 0) {
                        entry.action = action;
                        entry.pool_tile = first + (reuse ? 0 : (count - left));
                        entry.step = reuse ? 0 : 1;
                    } else if (entry.action != action) {
                        // A range that splits a region and disagrees with the
                        // half already planned is not followed.
                        invalid = true;
                        tracked = false;
                        break;
                    }
                    used += take;
                    left -= take;
                    if (used == entry.region.tile_count) {
                        ++region;
                        used = 0;
                    }
                }
            }
        }
    }

    if (invalid) {
        g_tile_mapping_refusals.fetch_add(1, std::memory_order_relaxed);
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] Queue::UpdateTileMappings refused: the region or "
                         "the range names a tile the resource or the pool does not have\n";
        }
        return static_cast<intptr_t>(E_INVALIDARG);
    }

    // A mapping with no ranges is the title taking the backing away from every
    // tile the regions name. A null heap with NumRanges == 0 is not a shape the
    // host accepts - its debug layer reports the call as invalid and leaves the
    // mapping alone - so the same unmap is stated the way the host does take it:
    // one range of the NULL flag covering the tiles the regions name. Both the
    // host's mapping and the bookkeeping then say the tiles are unbacked.
    ID3D12Heap* host_heap = nullptr;
    UINT host_ranges = ranges;
    const D3D12_TILE_RANGE_FLAGS* host_flags = range_flags;
    const UINT* host_starts = range_starts;
    const UINT* host_counts = range_counts;
    D3D12_TILE_RANGE_FLAGS unmap_flag = D3D12_TILE_RANGE_FLAG_NULL;
    UINT unmap_count = 0;
    bool host_call = true;
    if (ranges == 0) {
        // The unbacked tiles are the ones the regions resolve to, so a resource
        // whose tiles this runner did not resolve cannot be unmapped this way.
        if (!tracked || region_tiles == 0 || region_tiles > 0xFFFFFFFFull) {
            host_call = false;
        } else {
            unmap_count = static_cast<UINT>(region_tiles);
            host_ranges = 1;
            host_flags = &unmap_flag;
            host_starts = nullptr;
            host_counts = &unmap_count;
        }
    } else {
        host_heap = EnsureTilePoolHeap(heap);
        host_call = host_heap != nullptr;
    }
    if (host_call) {
        std::vector<D3D12_TILED_RESOURCE_COORDINATE> host_regions(regions);
        std::vector<D3D12_TILE_REGION_SIZE> host_sizes(regions);
        for (UINT i = 0; i < regions; ++i) {
            host_regions[i] = starts[i];
            host_sizes[i] = sizes[i];
        }
        obj->pc_queue->UpdateTileMappings(
            res->pc_res, regions, host_regions.data(), host_sizes.data(), host_heap, host_ranges,
            host_flags, host_starts, host_counts,
            static_cast<D3D12_TILE_MAPPING_FLAGS>(flags));
        g_tile_mappings.fetch_add(1, std::memory_order_relaxed);
        if (tracked && res->tiled) {
            std::lock_guard<std::mutex> lock(g_tiled_mutex);
            if (!ApplyTileMapping(res->tiled, plan)) {
                g_tile_mapping_refusals.fetch_add(1, std::memory_order_relaxed);
            }
        }
    } else {
        g_tile_mapping_refusals.fetch_add(1, std::memory_order_relaxed);
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] Queue::UpdateTileMappings(res=" << res << ", regions="
                  << regions << ", ranges=" << ranges << ", tiles=" << region_tiles
                  << ", tracked=" << (tracked ? 1 : 0) << ")\n";
    }
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12CommandQueue::CopyTileMappings. Both ends are ranges of tiles, so the
// pair is forwarded once the two resources are the host's own.
intptr_t BLACKWALL_GDK_CALLBACK QueueProxyCopyTileMappings(
    void* self, uintptr_t pDstResource, uintptr_t pDstStart, uintptr_t pSrcResource,
    uintptr_t pSrcStart, uintptr_t pSrcSize, uintptr_t flags) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12CommandQueueProxy*>(self);
    auto* dst = reinterpret_cast<XboxD3D12ResourceProxy*>(pDstResource);
    auto* src = reinterpret_cast<XboxD3D12ResourceProxy*>(pSrcResource);
    if (!obj || !obj->pc_queue || !dst || !dst->pc_res || !src || !src->pc_res) {
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    obj->pc_queue->CopyTileMappings(
        dst->pc_res, reinterpret_cast<const D3D12_TILED_RESOURCE_COORDINATE*>(pDstStart),
        src->pc_res, reinterpret_cast<const D3D12_TILED_RESOURCE_COORDINATE*>(pSrcStart),
        reinterpret_cast<const D3D12_TILE_REGION_SIZE*>(pSrcSize),
        static_cast<D3D12_TILE_MAPPING_FLAGS>(flags));
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

std::array<ComVtableFn, 64> BuildQueueProxyVtable() {
    auto vtbl = MakeQueueProxyVtable(std::make_index_sequence<61>{});
    vtbl[6] = &QueueProxySetName;
    // The console's queue names the two tile methods ahead of the submission, as
    // the host's table does: they sit three slots past the host's own index.
    vtbl[8] = reinterpret_cast<ComVtableFn>(&QueueProxyUpdateTileMappings);
    vtbl[9] = reinterpret_cast<ComVtableFn>(&QueueProxyCopyTileMappings);
    vtbl[10] = &QueueProxyExecuteCommandLists;
    vtbl[11] = reinterpret_cast<ComVtableFn>(&QueueProxySetMarker);
    vtbl[12] = reinterpret_cast<ComVtableFn>(&QueueProxyBeginEvent);
    vtbl[13] = reinterpret_cast<ComVtableFn>(&QueueProxyEndEvent);
    vtbl[14] = &QueueProxySignal;
    vtbl[15] = &QueueProxyWait;
    vtbl[16] = &QueueProxyGetTimestampFrequency;
    vtbl[17] = &QueueProxyGetClockCalibration;
    vtbl[18] = &QueueProxyGetDesc;
    vtbl[30] = &QueueProxyPresentX;
    return vtbl;
}

const auto kXboxCommandQueueProxyVtbl = BuildQueueProxyVtable();

// Titles built against a later SDK (D3D12XboxCreateDevice version 0x20004,
// against 0x20001 for the table above) find two more methods ahead of
// Signal. Only the slots a title was seen calling have a name here.
std::array<ComVtableFn, 64> BuildQueueProxyVtableV4() {
    auto vtbl = MakeQueueProxyVtable(std::make_index_sequence<61>{});
    vtbl[6] = &QueueProxySetName;
    vtbl[8] = reinterpret_cast<ComVtableFn>(&QueueProxyUpdateTileMappings);
    vtbl[9] = reinterpret_cast<ComVtableFn>(&QueueProxyCopyTileMappings);
    vtbl[10] = &QueueProxyExecuteCommandLists;
    // F28: the two methods the later SDK inserted ahead of Signal move every
    // method after them two slots on, so the shared pair and the timestamp
    // group that used to sit at 11..18 are wired at 13..20 here.
    vtbl[13] = reinterpret_cast<ComVtableFn>(&QueueProxySetMarker);
    vtbl[14] = reinterpret_cast<ComVtableFn>(&QueueProxyBeginEvent);
    vtbl[15] = reinterpret_cast<ComVtableFn>(&QueueProxyEndEvent);
    vtbl[16] = &QueueProxySignal;    // +0x80, observed at 0x1404f6166
    vtbl[17] = &QueueProxyWait;
    vtbl[18] = &QueueProxyGetTimestampFrequency;
    vtbl[19] = &QueueProxyGetClockCalibration;
    vtbl[20] = &QueueProxyGetDesc;
    vtbl[32] = &QueueProxyPresentX;  // +0x100, observed at 0x1404f60d3
    return vtbl;
}

const auto kXboxCommandQueueProxyVtblV4 = BuildQueueProxyVtableV4();

#if defined(_WIN32)
// F8: the slabs `AllocateUploadMemory` hands slices out of. A console title
// allocates from an upload ring it owns and writes the slice from the CPU; the
// host equivalent is a committed upload heap the runner maps once, and a slice is
// an offset into it. A slab with no room for a request is left behind and another
// is made, so an allocation never fails because of the order the title asked in.
constexpr uint64_t kUploadSlabBytes = 8ull * 1024ull * 1024ull;
constexpr size_t kUploadSlabLimit = 64;

struct UploadSlab {
    ID3D12Resource* resource = nullptr;
    void* mapped = nullptr;
    uint64_t size = 0;
    uint64_t used = 0;
};

struct UploadSlabSet {
    std::vector<UploadSlab> slabs;
    std::mutex mutex;

    ~UploadSlabSet() {
        for (auto& slab : slabs) {
            if (slab.resource) {
                if (slab.mapped) slab.resource->Unmap(0, nullptr);
                slab.resource->Release();
            }
        }
        slabs.clear();
    }

    bool NewSlab(ID3D12Device* device, uint64_t bytes) {
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        UploadSlab slab;
        slab.size = bytes;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(&slab.resource)))) {
            return false;
        }
        D3D12_RANGE no_read = {0, 0};
        if (FAILED(slab.resource->Map(0, &no_read, &slab.mapped)) || !slab.mapped) {
            slab.resource->Release();
            return false;
        }
        slabs.push_back(slab);
        return true;
    }
};

// The slice a console upload allocation answers with: the bytes the CPU writes
// and the address the GPU reads them from.
struct ConsoleUploadSlice {
    void* cpu = nullptr;
    uint64_t gpu_address = 0;
};
#endif

struct XboxD3D12DeviceProxy {
    const ComVtableFn* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
    uint32_t sdk_version = 0;
    // F43: the out-of-line switch, set for every device this shim hands a title.
    // A console command list asks its device whether commands may be written into
    // the list's own packet buffer; a device that answers no leaves the COM method
    // as the only way a command can be recorded. The layout is the contract in
    // `blackwall/gpu/d3d12x_out_of_line.h`, asserted below.
    uint8_t out_of_line = blackwall::gpu::d3d12x::kOutOfLineHeaderState.out_of_line ? 1 : 0;
    // F28: whether the console's SuspendX has closed the device. A suspended
    // device keeps its objects and refuses the console's own present path.
    std::atomic<bool> suspended{false};
    // Stage CORE-E3: this proxy's removal state and breadcrumb ring. A guest COM
    // device and the handle-based device over the same host device each keep
    // their own, so one device's removal is never reported as the other's.
    TdrTracker tdr;
#if defined(_WIN32)
    ID3D12Device* pc_device = nullptr;
    IDXGIAdapter1* pc_adapter = nullptr;
    // The GPU clamping pass of the indirect arguments (stage D3). Its root
    // signature and pipeline state belong to this device, so it lives and dies
    // with the device: a cache keyed by a bare device pointer would answer a new
    // device that happened to be allocated where a destroyed one stood with
    // pipelines that belong to the destroyed one. Built on the first call that
    // needs it, under the lock, so two threads of one title cannot build it
    // twice.
    std::mutex indirect_clamp_mutex;
    std::unique_ptr<blackwall::indirect::gpu::Clamper> indirect_clamper;
    blackwall::indirect::gpu::Clamper* IndirectClamper() {
        if (!pc_device) return nullptr;
        std::lock_guard<std::mutex> lock(indirect_clamp_mutex);
        if (!indirect_clamper) {
            indirect_clamper = std::make_unique<blackwall::indirect::gpu::Clamper>(pc_device);
        }
        return indirect_clamper.get();
    }

    // F8: the slabs the console's inline upload allocations are served from. Made
    // on the first allocation and dropped with the device.
    std::mutex upload_mutex;
    std::unique_ptr<UploadSlabSet> upload_slabs;

    UploadSlabSet* UploadMemory() {
        if (!pc_device) return nullptr;
        std::lock_guard<std::mutex> lock(upload_mutex);
        if (!upload_slabs) upload_slabs = std::make_unique<UploadSlabSet>();
        return upload_slabs.get();
    }

    // F22: the handle-based device this proxy was opened from, so the creation
    // path can ask the same pipeline library the handle path uses. 0 for a proxy
    // that was not opened from one, which then asks no library at all.
    uint64_t owner_device_handle = 0;

    // F27: whether this device creates byte-offset buffer views, asked once and
    // remembered, because it decides how every buffer SRV is written. -1 is "not
    // asked yet".
    std::atomic<int32_t> byte_offset_views{-1};

    // F22: the device's own lifter cache. A COM pipeline state whose console
    // bytecode carries an RDNA2 program is lifted through it, so a program a
    // title names in two states - or a state it asks for twice - is lifted once
    // for the device. It is made on the first translation and kept in memory:
    // the module a state becomes is worth not lifting again, and a run that wants
    // it on disk answers through the pipeline library instead.
    std::mutex lift_cache_mutex;
    std::unique_ptr<blackwall::rdna2::LiftCache> lift_cache;

    blackwall::rdna2::LiftCache& LiftCacheRef() {
        std::lock_guard<std::mutex> lock(lift_cache_mutex);
        if (!lift_cache) lift_cache = std::make_unique<blackwall::rdna2::LiftCache>();
        return *lift_cache;
    }

    // F71: the retained descriptions and deduplicated shader blobs the
    // derived-state entry point rebuilds from. The store grows with the
    // states the device builds and dies with it; the retention happens on
    // every graphics state this device creates while the extended-slot switch
    // is on, which is the only way a derived state can be answered from a
    // description the title may have freed.
    blackwall::gpu::d3d12x::GraphicsPsoStore pso_store;
#endif
};

// F43: the out-of-line byte sits where the layout contract says it does.
static_assert(offsetof(XboxD3D12DeviceProxy, out_of_line) ==
              blackwall::gpu::d3d12x::kDeviceOutOfLineOffset);

#if defined(_WIN32)
blackwall::indirect::gpu::Clamper* IndirectClamperOf(void* device_proxy) {
    auto* device = static_cast<XboxD3D12DeviceProxy*>(device_proxy);
    return device ? device->IndirectClamper() : nullptr;
}

// ---------------------------------------------------------------------------
// F30: real host heaps, XMem-backed placement and the counters behind them
// ---------------------------------------------------------------------------
// A title's `CreateHeap` used to be a description the runner kept and never
// asked the host for, so every placed resource got a committed allocation of
// its own and two placements at one offset could not alias. The functions here
// make the host heap the description names, record what is placed where, and
// report the aliasing the host's own placed resources carry.

std::atomic<uint64_t> g_heap_count{0};
std::atomic<uint64_t> g_host_heap_count{0};
std::atomic<uint64_t> g_host_heap_bytes{0};
std::atomic<uint64_t> g_opened_heap_count{0};
// F71: heaps opened over a promoted section, zero-copy through
// `OpenExistingHeapFromFileMapping`.
std::atomic<uint64_t> g_promoted_heap_count{0};
std::atomic<uint64_t> g_promotion_refusals{0};
// F71: the cross-dimension SRV translation and its refusals, so a run can see
// the views the console named that the desktop would have removed the device
// over.
std::atomic<uint64_t> g_srv_translations{0};
std::atomic<uint64_t> g_srv_translation_refusals{0};
// The render-target stand-ins: console-only render-target formats the resource
// creation replaced.
std::atomic<uint64_t> g_rt_format_standins{0};
std::atomic<uint64_t> g_placed_resource_count{0};
std::atomic<uint64_t> g_placed_fallback_count{0};
std::atomic<uint64_t> g_aliased_placement_count{0};
std::atomic<uint64_t> g_aliased_bytes{0};
std::atomic<uint64_t> g_heap_refusals{0};

// A run states with this switch that the resources it places carry
// D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER, which is the P6 clause of the runner's
// rung-3 predicate. A heap description does not carry the resource's flags, so
// the rung can only be chosen when the run says so; without the switch the host
// makes the heap the ordinary way.
bool XMemOpenedHeapsEnabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("BLACKWALL_XMEM_OPEN_HEAP");
        if (!v || v[0] == 0) {
            return false;
        }
        return !(v[0] == '0' && v[1] == 0);
    }();
    return enabled;
}

// Opens a heap over memory from the runner's own page store, which is rung 3 of
// ADR 0004: the identity pages are the heap's bytes, so a resource placed there
// needs no second copy. The range is reserved and committed through the shared
// XMem runtime and registered in the shared page registry, so the pages the heap
// covers are the pages the memory layer reports.
//
// `*out_range` is the reservation, which HeapRelease gives back; null with the
// reason counted when the host or the policy would not serve it.
ID3D12Heap* TryOpenHostHeapFromXMemRange(ID3D12Device* device, uint64_t size, void** out_range,
                                         uint64_t* out_range_bytes, bool* out_promoted = nullptr) {
    *out_range = nullptr;
    *out_range_bytes = 0;
    if (!device || size == 0 || !XMemOpenedHeapsEnabled()) {
        return nullptr;
    }
    ID3D12Device3* device3 = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device3))) || !device3) {
        return nullptr;
    }
    // F38: named as the type it is rather than `auto`, because the pages this
    // range is reserved from are the runtime's own page store and the
    // reservation has to be the one the rest of the memory layer sees.
    blackwall::XMemRuntime& runtime = blackwall::SharedXMemRuntime();
    const uint64_t aligned = (size + blackwall::kXMemClusterBytes - 1) /
                             blackwall::kXMemClusterBytes * blackwall::kXMemClusterBytes;
    void* range = nullptr;
    if (!runtime.Allocator()
             .Reserve(nullptr, static_cast<size_t>(aligned), blackwall::XMemPageSize::Page2MB, &range)
             .ok() ||
        !range) {
        device3->Release();
        return nullptr;
    }
    if (!runtime.Allocator()
             .Commit(range, static_cast<size_t>(aligned), blackwall::XMemPageSize::Page2MB)
             .ok()) {
        runtime.Allocator().Release(range, static_cast<size_t>(aligned));
        device3->Release();
        return nullptr;
    }
    // The range is its own whole allocation, committed, one protection, a buffer,
    // and the run stated the resource flag the predicate asks for.
    blackwall::XMemRangeDescriptor descriptor;
    descriptor.base = reinterpret_cast<uint64_t>(range);
    descriptor.size = aligned;
    descriptor.allocation_base = descriptor.base;
    descriptor.allocation_size = aligned;
    descriptor.range_class = blackwall::XMemRangeClass::R1GpuReadOnce;
    descriptor.shape = blackwall::XMemRangeShape::Buffer;
    descriptor.committed = true;
    descriptor.one_protection = true;
    descriptor.cross_adapter_flag = true;
    std::string reason;
    ID3D12Heap* heap = nullptr;
    if (blackwall::SelectXMemRung(descriptor, runtime.Adapter(), reason) !=
        blackwall::XMemRung::OpenedHeap) {
        runtime.Allocator().Release(range, static_cast<size_t>(aligned));
        device3->Release();
        return nullptr;
    }
    // F71: the promotion path first. The span's pages are promoted into a
    // dedicated section and the heap is opened over that section, so the
    // identity views and the heap are the same pages and no sync between
    // them exists to get wrong. Anything that refuses - the plan, the
    // promotion itself, the heap open - rolls the span back whole and the
    // ordinary `OpenExistingHeapFromAddress` open runs exactly as before.
    if (blackwall::XMemSectionPromotionEnabled()) {
        std::vector<blackwall::XMemVirtualAllocator::XMemSpanPage> span_pages;
        if (runtime.Allocator()
                .DescribeSpan(reinterpret_cast<uintptr_t>(range),
                              static_cast<size_t>(aligned), span_pages)
                .ok() &&
            !span_pages.empty()) {
            blackwall::XMemPromotionRequest request;
            request.pages.reserve(span_pages.size());
            for (const blackwall::XMemVirtualAllocator::XMemSpanPage& span_page : span_pages) {
                blackwall::XMemPromotionPage page;
                page.va = span_page.va;
                page.pfn = span_page.pfn;
                request.pages.push_back(page);
            }
            blackwall::XMemPromotionHost host;
            host.remap_identity = [&runtime](blackwall::XMemPfn pfn, void* va) {
                return runtime.RemapIdentityPage(pfn, va);
            };
            void* section = nullptr;
            if (blackwall::XMemSectionPromoter::Instance().Promote(request, host, &section).ok() &&
                section) {
                const HRESULT promoted_hr = device3->OpenExistingHeapFromFileMapping(
                    static_cast<HANDLE>(section), IID_PPV_ARGS(&heap));
                if (SUCCEEDED(promoted_hr) && heap) {
                    g_promoted_heap_count.fetch_add(1, std::memory_order_relaxed);
                } else {
                    // The heap open refused the section: the promotion is
                    // undone and the direct open below runs as before.
                    if (!blackwall::XMemSectionPromoter::Instance()
                             .Unpromote(reinterpret_cast<uint64_t>(range), host)
                             .ok()) {
                        // An undo that fails leaves the pages backed by the
                        // section, which is still a coherent state - the
                        // identity views and the section hold the same bytes
                        // - but the heap open below may then refuse. Count it.
                        g_promotion_refusals.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            } else {
                g_promotion_refusals.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            g_promotion_refusals.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!heap) {
        const HRESULT hr = device3->OpenExistingHeapFromAddress(range, IID_PPV_ARGS(&heap));
        if (FAILED(hr) || !heap) {
            device3->Release();
            runtime.Allocator().Release(range, static_cast<size_t>(aligned));
            return nullptr;
        }
    }
    device3->Release();
    blackwall::SharedXMemPageRegistry().Register(reinterpret_cast<uint64_t>(range), aligned,
                                                 blackwall::kXMemPageRegistryKindGpuHeap, true);
    if (heap && blackwall::XMemSectionPromoter::Instance().IsPromoted(
                    reinterpret_cast<uint64_t>(range))) {
        // The caller learns the heap stands on a promoted section, so its
        // release closes the section with it.
        if (out_promoted) {
            *out_promoted = true;
        }
    }
    *out_range = range;
    *out_range_bytes = aligned;
    return heap;
}

// F55: Creates host heaps from PlanAliasPoolPacking plans and marks pass-lifetime
// alias pools as GPU-owned (skipping CPU shadow copy-back/refresh ping-pong).
ID3D12Heap* CreateHostHeapFromAliasPoolPlan(ID3D12Device* device,
                                            const blackwall::XMemAliasPoolPlan& plan,
                                            const blackwall::XMemAliasPoolOptions& options,
                                            void** out_range,
                                            uint64_t* out_range_bytes) {
    if (!device || plan.heaps == 0) {
        return nullptr;
    }
    ID3D12Device3* device3 = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device3))) || !device3) {
        return nullptr;
    }
    // Reserve the total heap bytes needed for all heaps in the plan.
    const uint64_t total_heap_bytes = plan.heaps * options.heap_bytes;
    const uint64_t aligned = (total_heap_bytes + blackwall::kXMemClusterBytes - 1) /
                             blackwall::kXMemClusterBytes * blackwall::kXMemClusterBytes;
    blackwall::XMemRuntime& runtime = blackwall::SharedXMemRuntime();
    void* range = nullptr;
    if (!runtime.Allocator()
             .Reserve(nullptr, static_cast<size_t>(aligned), blackwall::XMemPageSize::Page2MB, &range)
             .ok() ||
        !range) {
        device3->Release();
        return nullptr;
    }
    if (!runtime.Allocator()
             .Commit(range, static_cast<size_t>(aligned), blackwall::XMemPageSize::Page2MB)
             .ok()) {
        runtime.Allocator().Release(range, static_cast<size_t>(aligned));
        device3->Release();
        return nullptr;
    }
    blackwall::XMemRangeDescriptor descriptor;
    descriptor.base = reinterpret_cast<uint64_t>(range);
    descriptor.size = aligned;
    descriptor.allocation_base = descriptor.base;
    descriptor.allocation_size = aligned;
    descriptor.range_class = blackwall::XMemRangeClass::R1GpuReadOnce;
    descriptor.shape = blackwall::XMemRangeShape::Buffer;
    descriptor.committed = true;
    descriptor.one_protection = true;
    descriptor.cross_adapter_flag = true;
    std::string reason;
    if (blackwall::SelectXMemRung(descriptor, runtime.Adapter(), reason) !=
        blackwall::XMemRung::OpenedHeap) {
        runtime.Allocator().Release(range, static_cast<size_t>(aligned));
        device3->Release();
        return nullptr;
    }
    ID3D12Heap* heap = nullptr;
    const HRESULT hr = device3->OpenExistingHeapFromAddress(range, IID_PPV_ARGS(&heap));
    device3->Release();
    if (FAILED(hr) || !heap) {
        runtime.Allocator().Release(range, static_cast<size_t>(aligned));
        return nullptr;
    }
    // Register the entire range in the page registry.
    blackwall::SharedXMemPageRegistry().Register(reinterpret_cast<uint64_t>(range), aligned,
                                                 blackwall::kXMemPageRegistryKindGpuHeap, true);
    // Mark each placement as GPU-owned by recording its offset in the shared heap.
    // This skips CPU shadow copy-back/refresh ping-pong for pass-lifetime alias pools.
    for (const auto& placement : plan.placements) {
        // The placement's heap_offset and size define the GPU-owned region.
        // We register it with a special flag so the shadow system knows to skip CPU copy-back.
        blackwall::SharedXMemPageRegistry().Register(
            reinterpret_cast<uint64_t>(range) + placement.heap_offset,
            placement.size,
            blackwall::kXMemPageRegistryKindGpuHeap | 0x80000000,  // GPU-owned flag
            true);
    }
    *out_range = range;
    *out_range_bytes = aligned;
    return heap;
}
// Makes the host heap a title's description asks for, and registers its bytes.
//
// The console's heap properties and flags are not all host ones: a CUSTOM heap
// becomes the host's DEFAULT heap, and a description the host refuses is retried
// without its category flags, which a placed resource states for itself anyway.
// A description the host still refuses leaves `pc_heap` null, and the heap is
// then only a description - exactly what every heap was before this stage.
HRESULT CreateHostHeapForDesc(XboxD3D12DeviceProxy* owner, XboxD3D12HeapProxy* heap) {
    if (!owner || !owner->pc_device || !heap) return E_INVALIDARG;
    D3D12_HEAP_DESC desc = heap->desc;
    desc.Flags = static_cast<D3D12_HEAP_FLAGS>(static_cast<uint32_t>(desc.Flags) & 0x3FFFu);
    if (desc.Properties.Type == D3D12_HEAP_TYPE_CUSTOM) {
        desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        desc.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        desc.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    }
    bool promoted = false;
    heap->pc_heap = TryOpenHostHeapFromXMemRange(
        owner->pc_device, desc.SizeInBytes, &heap->xmem_range, &heap->xmem_range_bytes, &promoted);
    heap->promoted_section = promoted;
    if (heap->pc_heap) {
        heap->opened_from_xmem = true;
        g_opened_heap_count.fetch_add(1, std::memory_order_relaxed);
    }
    HRESULT hr = heap->pc_heap ? S_OK
                               : owner->pc_device->CreateHeap(&desc, IID_PPV_ARGS(&heap->pc_heap));
    if (FAILED(hr) && desc.Flags != D3D12_HEAP_FLAG_NONE) {
        // The category flags are the first thing a host refuses; without them the
        // heap is just the byte range the placements are held to.
        desc.Flags = D3D12_HEAP_FLAG_NONE;
        hr = owner->pc_device->CreateHeap(&desc, IID_PPV_ARGS(&heap->pc_heap));
    }
    if (FAILED(hr) || !heap->pc_heap) {
        heap->pc_heap = nullptr;
        g_heap_refusals.fetch_add(1, std::memory_order_relaxed);
        return FAILED(hr) ? hr : E_FAIL;
    }
    g_host_heap_count.fetch_add(1, std::memory_order_relaxed);
    g_host_heap_bytes.fetch_add(desc.SizeInBytes, std::memory_order_relaxed);
    blackwall::SharedXMemPageRegistry().Register(reinterpret_cast<uint64_t>(heap->pc_heap),
                                                 desc.SizeInBytes,
                                                 blackwall::kXMemPageRegistryKindGpuHeap, true);
    return S_OK;
}

// The description a placed resource's host call takes, with the same
// normalizations the committed path applies: Xbox-only resource flags out, the
// flags a UPLOAD/READBACK heap refuses out, and the initial state sanitized for
// the resource's dimension.
D3D12_RESOURCE_DESC SanitizePlacedResourceDesc(const D3D12_RESOURCE_DESC& in,
                                               D3D12_HEAP_TYPE heap_type,
                                               D3D12_RESOURCE_STATES* inout_state) {
    D3D12_RESOURCE_DESC desc = in;
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<uint32_t>(desc.Flags) & 0x3Fu);
    if (heap_type == D3D12_HEAP_TYPE_UPLOAD || heap_type == D3D12_HEAP_TYPE_READBACK) {
        desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<uint32_t>(desc.Flags) &
            ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    }
    if ((static_cast<uint32_t>(desc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0u) {
        desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<uint32_t>(desc.Flags) & ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    }
    // F71: the render-target stand-in, applied on the placed path with the
    // same rule the committed path runs: a render target the console names in
    // R9G9B9E5 is created as the desktop stand-in. Class B: the rewrite runs
    // only when the run asked for the format parity switch.
    if (D3D12XFormatParityEnabled() &&
        (static_cast<uint32_t>(desc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
        std::string standin_note;
        const DXGI_FORMAT standin = static_cast<DXGI_FORMAT>(
            blackwall::gpu::d3d12x::PlanRenderTargetResourceFormat(static_cast<uint32_t>(desc.Format),
                                                                  standin_note));
        if (standin != desc.Format) {
            desc.Format = standin;
        }
    }
    if (inout_state) {
        *inout_state = SanitizePcResourceState(*inout_state, desc.Dimension);
    }
    return desc;
}

// Builds the guest proxy around a host resource the device just made, whichever
// call made it - a committed resource or a resource placed in a heap - so both
// creation paths produce objects a title cannot tell apart. `desc` is the
// description the host was given, and `orig_flags` the flags the title wrote.
XboxD3D12ResourceProxy* BuildResourceProxy(XboxD3D12DeviceProxy* obj, ID3D12Resource* pc_res,
                                          const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT orig_fmt,
                                          D3D12_HEAP_TYPE heap_type,
                                          D3D12_RESOURCE_STATES pc_state, bool promoted_typeless,
                                          uint32_t orig_flags) {
    auto* proxy = new XboxD3D12ResourceProxy();
    proxy->lpVtbl = kXboxResourceProxyVtbl.data();
    proxy->device = obj;
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    proxy->pc_res = pc_res;
    proxy->tracked_state.store(static_cast<uint32_t>(pc_state), std::memory_order_relaxed);
    proxy->cpu_mappable = heap_type != D3D12_HEAP_TYPE_DEFAULT;
    proxy->guest_format = orig_fmt;
    proxy->promoted_typeless = promoted_typeless;
    proxy->guest_heap_type = heap_type;
    // F63: a resource the host took on a GPU_UPLOAD heap keeps that fact, so
    // the Map path and the flush know its shadow writes into the mapped
    // resource rather than through staging.
    proxy->gpu_upload_backed = heap_type == D3D12_HEAP_TYPE_GPU_UPLOAD;
    proxy->guest_resource_flags = orig_flags;
    proxy->guest_bytes = desc.Width;
    // F71: a resource the console named in R9G9B9E5 and the host got as the
    // R11G11B10 stand-in carries that fact, so the RTV path rewrites the
    // console format a view names instead of handing the host a cast it
    // refuses.
    proxy->rt_format_standin =
        orig_fmt == static_cast<DXGI_FORMAT>(blackwall::gpu::d3d12x::kFormatR9G9B9E5SharedExp) &&
        desc.Format == static_cast<DXGI_FORMAT>(blackwall::gpu::d3d12x::kFormatR11G11B10Float);
    // The mode the console would lay this texture's memory out in, for the
    // dimensions and flags the title created it with.
    proxy->guest_swizzle_mode = blackwall::gpu::xg::SuggestSwizzleMode(
        static_cast<uint32_t>(desc.Dimension),
        static_cast<uint32_t>(orig_fmt != DXGI_FORMAT_UNKNOWN ? orig_fmt : desc.Format),
        desc.Width > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(desc.Width),
        desc.Height, desc.DepthOrArraySize,
        std::max<uint32_t>(1, desc.SampleDesc.Count),
        (orig_flags & static_cast<uint32_t>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0,
        (orig_flags & static_cast<uint32_t>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) != 0);
    // A buffer both sides touch gets the CPU's copy of its bytes here, so the
    // copy exists for exactly as long as the resource does. F30: a buffer the
    // CPU maps later is shadowed on the Map call, which is why the description
    // and heap type are kept on the proxy.
    AttachBufferShadow(proxy, obj->pc_device, heap_type, desc);
    return proxy;
}

ID3D12Heap* EnsureTilePoolHeap(XboxD3D12HeapProxy* heap) {
    if (!heap) return nullptr;
    if (heap->pc_heap) return heap->pc_heap;
    auto* owner = static_cast<XboxD3D12DeviceProxy*>(heap->owner_device);
    if (!owner || !owner->pc_device) return nullptr;
    // A tile pool is a heap of buffers, which is what the host takes a mapping
    // from.
    D3D12_HEAP_DESC desc = heap->desc;
    desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    if (desc.Properties.Type == D3D12_HEAP_TYPE_CUSTOM) {
        desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        desc.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        desc.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    }
    ID3D12Heap* host_heap = nullptr;
    if (FAILED(owner->pc_device->CreateHeap(&desc, IID_PPV_ARGS(&host_heap))) || !host_heap) {
        return nullptr;
    }
    heap->pc_heap = host_heap;
    return host_heap;
}
#endif

struct XboxDXGIDeviceProxy {
    const ComVtableFn* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
    XboxD3D12DeviceProxy* parent_device = nullptr;
};

intptr_t BLACKWALL_GDK_CALLBACK DxgiDevProxyQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<XboxDXGIDeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    if (TraceEnabled() && riid) {
        const auto* g = reinterpret_cast<const uint32_t*>(riid);
        std::cerr << "[Blackwall][d3d12_xs] XboxIDXGIDevice::QueryInterface("
                  << std::hex << g[0] << "-" << g[1] << "-" << g[2] << "-" << g[3] << std::dec << ")\n";
    }
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK DxgiDevProxyAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxDXGIDeviceProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

intptr_t BLACKWALL_GDK_CALLBACK DxgiDevProxyRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxDXGIDeviceProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
        if (obj->parent_device) {
            obj->parent_device->lpVtbl[2](obj->parent_device, 0, 0, 0);
        }
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}

XboxDXGIAdapterProxy* NewAdapterProxy(const XboxDXGIDeviceProxy* obj) {
    auto* adapter_proxy = new XboxDXGIAdapterProxy();
    adapter_proxy->lpVtbl = kXboxDXGIAdapterProxyVtbl.data();
#if defined(_WIN32)
    if (obj->parent_device && obj->parent_device->pc_adapter) {
        adapter_proxy->pc_adapter = obj->parent_device->pc_adapter;
        adapter_proxy->pc_adapter->AddRef();
    }
#endif
    return adapter_proxy;
}

intptr_t BLACKWALL_GDK_CALLBACK DxgiDevProxyGetParent(void* self, uintptr_t riid, uintptr_t ppParent, uintptr_t) {
    auto* obj = static_cast<XboxDXGIDeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppParent);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    *out = nullptr;
    if (TraceEnabled() && riid) {
        const auto* g = reinterpret_cast<const uint32_t*>(riid);
        std::cerr << "[Blackwall][d3d12_xs] XboxIDXGIDevice::GetParent("
                  << std::hex << g[0] << "-" << g[1] << "-" << g[2] << "-" << g[3] << std::dec << ") -> S_OK\n";
    }
    *out = NewAdapterProxy(obj);
    return 0;  // S_OK
}

// IDXGIDevice::GetAdapter (+0x38), observed at 0x1404f5274 in a title.
intptr_t BLACKWALL_GDK_CALLBACK DxgiDevProxyGetAdapter(void* self, uintptr_t ppAdapter, uintptr_t, uintptr_t) {
    auto** out = reinterpret_cast<void**>(ppAdapter);
    if (!out) return static_cast<intptr_t>(0x80004003u);
    *out = NewAdapterProxy(static_cast<XboxDXGIDeviceProxy*>(self));
    return 0;
}

template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK DxgiDevProxyTracedSlot(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxIDXGIDevice::vtable[" << Slot
                  << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
                  << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
}

template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeDxgiDevProxyVtable(std::index_sequence<Is...>) {
    return {
        &DxgiDevProxyQueryInterface,
        &DxgiDevProxyAddRef,
        &DxgiDevProxyRelease,
        &DxgiDevProxyTracedSlot<static_cast<int>(Is + 3)>...,
    };
}

std::array<ComVtableFn, 24> BuildDxgiDevProxyVtable() {
    auto vtbl = MakeDxgiDevProxyVtable(std::make_index_sequence<21>{});
    vtbl[6] = &DxgiDevProxyGetParent;  // IDXGIObject::GetParent (+0x30)
    vtbl[7] = &DxgiDevProxyGetAdapter;
    return vtbl;
}

const auto kXboxDXGIDeviceProxyVtbl = BuildDxgiDevProxyVtable();

intptr_t BLACKWALL_GDK_CALLBACK ProxyQueryInterface(void* self, uintptr_t riid, uintptr_t ppv, uintptr_t) {
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppv);
    if (!out) return static_cast<intptr_t>(0x80004003u);  // E_POINTER
    if (TraceEnabled() && riid) {
        const auto* g = reinterpret_cast<const uint32_t*>(riid);
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::QueryInterface("
                  << std::hex << g[0] << "-" << g[1] << "-" << g[2] << "-" << g[3] << std::dec << ")\n";
    }
    if (ProxyGuidEquals(riid, kIidIDXGIDevice) || ProxyGuidEquals(riid, kIidIDXGIDevice1)) {
        auto* dxgi = new XboxDXGIDeviceProxy();
        dxgi->lpVtbl = kXboxDXGIDeviceProxyVtbl.data();
        dxgi->parent_device = obj;
        obj->ref_count.fetch_add(1, std::memory_order_relaxed);
        *out = dxgi;
        return 0;  // S_OK
    }
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return 0;  // S_OK
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyAddRef(void* self, uintptr_t, uintptr_t, uintptr_t) {
    return static_cast<intptr_t>(
        static_cast<XboxD3D12DeviceProxy*>(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1);
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyRelease(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
#if defined(_WIN32)
        if (obj->pc_device) obj->pc_device->Release();
        if (obj->pc_adapter) obj->pc_adapter->Release();
        // Stage F78: the device's query heap, readback buffer and resolve list
        // go with the last proxy over it.
        blackwall::gpu::passes::GpuPassProfiler::Global().DetachDevice(obj->pc_device);
#endif
        delete obj;
    }
    return static_cast<intptr_t>(rem);
}

intptr_t BLACKWALL_GDK_CALLBACK ProxySetName(void* self, uintptr_t name_ptr, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj->pc_device && name_ptr) {
        return static_cast<intptr_t>(obj->pc_device->SetName(reinterpret_cast<LPCWSTR>(name_ptr)));
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyGetNodeCount(void* self, uintptr_t, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj->pc_device) {
        return static_cast<intptr_t>(obj->pc_device->GetNodeCount());
    }
#endif
    return 1;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateCommandQueue(void* self, uintptr_t pDesc, uintptr_t riid, uintptr_t ppQueue) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppQueue);
    if (!pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    const auto* desc = reinterpret_cast<const D3D12_COMMAND_QUEUE_DESC*>(pDesc);
    D3D12_COMMAND_QUEUE_DESC pc_desc = *desc;
    if (pc_desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        pc_desc.Type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
        pc_desc.Type != D3D12_COMMAND_LIST_TYPE_COPY) {
        pc_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    pc_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    pc_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    pc_desc.NodeMask = 0;
    ID3D12CommandQueue* pc_q = nullptr;
    const HRESULT hr = obj->pc_device->CreateCommandQueue(
        &pc_desc, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&pc_q));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateCommandQueue(type="
                  << static_cast<int>(desc->Type) << ", riid=" << std::hex << riid
                  << ") -> 0x" << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_q) return static_cast<intptr_t>(hr);
    auto* q_proxy = new XboxD3D12CommandQueueProxy();
    q_proxy->lpVtbl = obj->sdk_version >= 0x20004u ? kXboxCommandQueueProxyVtblV4.data()
                                                   : kXboxCommandQueueProxyVtbl.data();
    q_proxy->pc_queue = pc_q;
    q_proxy->pc_device = obj->pc_device;
    q_proxy->owner_tdr = &obj->tdr;
    if (q_proxy->pc_device) q_proxy->pc_device->AddRef();
    // F56: create a fence for delayed slot recycling and GPU synchronization.
    if (SUCCEEDED(obj->pc_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&q_proxy->fence)))) {
        q_proxy->fence_event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    }
    *out = q_proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateCommandQueueX(void* self, uintptr_t pDesc, uintptr_t riid, uintptr_t ppQueue) {
    if (TraceEnabled()) {
        const uint32_t raw_type = pDesc ? *reinterpret_cast<const uint32_t*>(pDesc) : 0;
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::vtable[48]/+0x180(raw_type=0x"
                  << std::hex << raw_type << std::dec << ")\n";
    }
    return ProxyCreateCommandQueue(self, pDesc, riid, ppQueue);
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCheckFeatureSupport(
    void* self, uintptr_t feature_raw, uintptr_t data_ptr, uintptr_t data_size_raw) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (!obj || !obj->pc_device || !data_ptr) return static_cast<intptr_t>(E_INVALIDARG);
    const auto feature = static_cast<D3D12_FEATURE>(feature_raw);
    const auto data_size = static_cast<UINT>(data_size_raw);
    HRESULT hr = obj->pc_device->CheckFeatureSupport(
        feature, reinterpret_cast<void*>(data_ptr), data_size);
    if (FAILED(hr) && feature == D3D12_FEATURE_D3D12_OPTIONS &&
        data_size != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS)) {
        // Xbox D3D12_FEATURE_DATA_D3D12_OPTIONS may differ slightly in trailing size from PC.
        D3D12_FEATURE_DATA_D3D12_OPTIONS pc_opts{};
        hr = obj->pc_device->CheckFeatureSupport(feature, &pc_opts, sizeof(pc_opts));
        if (SUCCEEDED(hr)) {
            std::memset(reinterpret_cast<void*>(data_ptr), 0, data_size);
            const size_t copy_bytes =
                data_size < sizeof(pc_opts) ? data_size : sizeof(pc_opts);
            std::memcpy(reinterpret_cast<void*>(data_ptr), &pc_opts, copy_bytes);
        }
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CheckFeatureSupport(feature="
                  << static_cast<uint32_t>(feature) << ", size=0x" << std::hex << data_size
                  << ") -> 0x" << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    return static_cast<intptr_t>(hr);
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateDescriptorHeap(
    void* self, uintptr_t pDesc, uintptr_t /*riid*/, uintptr_t ppvHeap) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppvHeap);
    if (!obj || !obj->pc_device || !pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    const auto* guest_desc = reinterpret_cast<const D3D12_DESCRIPTOR_HEAP_DESC*>(pDesc);
    D3D12_DESCRIPTOR_HEAP_DESC pc_desc = *guest_desc;
    if (static_cast<uint32_t>(pc_desc.Type) >= 4) {
        pc_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    }
    if (pc_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
        pc_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        pc_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    }
    // F27: a console heap larger than the host's view limit is made at the limit
    // and served through a DescriptorMirror, so the host is never asked for a heap
    // it cannot make and the console's own slot count stays what the title asked.
    // It is the mirror stage F9 already gave the handle-based heaps, with the same
    // striped locking: a write of a resident slot takes no lock, a first write
    // takes one of the mirror's 64 shard locks, and two threads writing different
    // shards never wait for each other.
    const bool mirror_armed = MirrorComDescriptorHeap(DescriptorMirrorArmed(), *guest_desc);
    // F65: an adapter whose driver fails a 2,000,000-slot heap is clamped to
    // the ceiling and served through the mirror even when a run did not arm
    // it, because a clamped heap with no mirror would take the title's writes
    // past the host heap's end. Only the two shader-visible kinds are ever
    // named by a root table, so only those two are clamped; a render-target
    // or depth heap keeps the size the title asked for.
    const uint32_t arc_ceiling = ShimDescriptorHeapCeiling();
    const bool arc_clamped =
        arc_ceiling != 0 && guest_desc->NumDescriptors > arc_ceiling &&
        (guest_desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
         guest_desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    const bool mirrored = mirror_armed || arc_clamped;
    const uint32_t host_descriptors =
        mirrored ? ShimHostDescriptorLimit() : guest_desc->NumDescriptors;
    D3D12_DESCRIPTOR_HEAP_DESC host_desc = pc_desc;
    host_desc.NumDescriptors = host_descriptors;
    ID3D12DescriptorHeap* pc_heap = nullptr;
    const HRESULT hr = obj->pc_device->CreateDescriptorHeap(&host_desc, IID_PPV_ARGS(&pc_heap));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateDescriptorHeap(type="
                  << static_cast<uint32_t>(guest_desc->Type)
                  << ", num=" << guest_desc->NumDescriptors
                  << ", host_num=" << host_descriptors
                  << ", mirrored=" << (mirrored ? 1 : 0)
                  << ", flags=0x" << std::hex << static_cast<uint32_t>(guest_desc->Flags)
                  << ") -> 0x" << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_heap) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12DescriptorHeapProxy();
    proxy->lpVtbl = kXboxD3D12DescriptorHeapProxyVtbl.data();
    proxy->pc_heap = pc_heap;
    proxy->orig_desc = *guest_desc;
    proxy->owner_device = self;
    proxy->native_device = obj->pc_device;
    proxy->increment = obj->pc_device->GetDescriptorHandleIncrementSize(host_desc.Type);
    proxy->host_descriptors = host_descriptors;
    proxy->cpu_start = pc_heap->GetCPUDescriptorHandleForHeapStart();
    proxy->virtual_start = proxy->cpu_start;
    if (mirrored) {
        proxy->virtual_start =
            AllocateVirtualDescriptorBase(guest_desc->NumDescriptors, proxy->increment);
        // The pool is the host heap the mirror was made over; the console keeps
        // every slot it asked for and the mirror decides where each one lives.
        proxy->mirror = std::make_unique<blackwall::gpu::DescriptorMirror>(
            guest_desc->NumDescriptors, host_descriptors);
        RegisterMirroredHeap(proxy);
    }
    *out = proxy;
    return 0;  // S_OK
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif


}

intptr_t BLACKWALL_GDK_CALLBACK ProxyGetDescriptorHandleIncrementSize(
    void* self, uintptr_t heap_type_raw, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (!obj || !obj->pc_device) return 32;
    auto pc_type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(heap_type_raw);
    if (heap_type_raw >= 4) {
        pc_type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    }
    const UINT inc = obj->pc_device->GetDescriptorHandleIncrementSize(pc_type);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::GetDescriptorHandleIncrementSize(type="
                  << static_cast<uint32_t>(heap_type_raw) << ") -> " << inc << "\n";
    }
    return static_cast<intptr_t>(inc);
#else
    return 32;
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxySlot69XboxSetting(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::vtable[69]/+0x228(id=0x"
                  << std::hex << a1 << ", val=0x" << a2 << std::dec << ") -> S_OK\n";
    }
    return 0;  // S_OK
}

template <int Slot>
intptr_t BLACKWALL_GDK_CALLBACK ProxyTracedSlot(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    // Stage CORE-E3: an extended slot the host has no method for. It is counted
    // before the trace line so the count is right whether or not tracing is on,
    // and it answers `E_NOTIMPL` rather than forwarding anything to the host.
    RecordVtableProbe(D3D12XBOX_VTABLE_INTERFACE_DEVICE, static_cast<uint32_t>(Slot));
    if (TraceEnabled()) {
        uintptr_t norm_ret = 0;
#if defined(_WIN32)
        const auto ret = reinterpret_cast<uintptr_t>(BLACKWALL_RETURN_ADDRESS());
        const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        if (ret >= base && ret < base + 0x20000000u) {
            norm_ret = 0x140000000ull + (ret - base);
        }
#endif
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::vtable[" << Slot
                  << "](a1=0x" << std::hex << a1 << ", a2=0x" << a2 << ", a3=0x" << a3
                  << ", ret=0x" << norm_ret
                  << std::dec << ") -> E_NOTIMPL\n";
    }
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));  // E_NOTIMPL
}

template <size_t... Is>
constexpr std::array<ComVtableFn, sizeof...(Is) + 3> MakeProxyVtable(std::index_sequence<Is...>) {
    return {
        &ProxyQueryInterface,
        &ProxyAddRef,
        &ProxyRelease,
        &ProxyTracedSlot<static_cast<int>(Is + 3)>...,
    };
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateCommandAllocator(
    void* self, uintptr_t type_raw, uintptr_t /*riid*/, uintptr_t ppAlloc) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppAlloc);
    if (!obj || !obj->pc_device || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    auto type = static_cast<D3D12_COMMAND_LIST_TYPE>(type_raw);
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        type != D3D12_COMMAND_LIST_TYPE_BUNDLE &&
        type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
        type != D3D12_COMMAND_LIST_TYPE_COPY) {
        type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    ID3D12CommandAllocator* pc_alloc = nullptr;
    const HRESULT hr = obj->pc_device->CreateCommandAllocator(type, IID_PPV_ARGS(&pc_alloc));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateCommandAllocator(type="
                  << static_cast<uint32_t>(type_raw) << ") -> 0x"
                  << std::hex << static_cast<uint32_t>(hr) << ", pc_alloc=" << pc_alloc;
        if (FAILED(hr)) {
            std::cerr << ", removed_reason=0x"
                      << static_cast<uint32_t>(obj->pc_device->GetDeviceRemovedReason());
        }
        std::cerr << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_alloc) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12CommandAllocatorProxy();
    proxy->lpVtbl = kXboxCommandAllocatorProxyVtbl.data();
    proxy->pc_alloc = pc_alloc;
    *out = proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ---------------------------------------------------------------------------
// F22: the console stages a COM pipeline state names
// ---------------------------------------------------------------------------
//
// The console's own ID3D12Device::CreateGraphicsPipelineState and
// CreateComputePipelineState are handed the title's shader bytecode as it is:
// DXBC whose DXIL part can carry an XDAT table of native RDNA2 programs. The host
// cannot take that module, so every stage a description names is translated
// before the host is asked to build the state - lifted out of the table when the
// container carries one, and passed through when the container is one the host can
// already take. A translation is answered by the device's lift cache, so a program
// two states share is lifted once, and by the library the device carries, so a
// state an earlier run stored is not compiled again.

#if defined(_WIN32)
// Drops one reference on a library, deleting it when that was the last one. The
// device's own release sits further down beside the cache it belongs to; this is
// the same count, reachable from the creation paths above it.
void DropLibraryReference(XboxD3D12PipelineLibraryProxy* library) {
    if (library == nullptr) return;
    if (library->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1u) delete library;
}

// The library attached to the handle device this COM proxy came from, with one
// reference taken for the caller. Null when the device has none, which is every
// run that never attached one.
XboxD3D12PipelineLibraryProxy* ActivePipelineLibraryOf(XboxD3D12DeviceProxy* proxy) {
    if (proxy == nullptr || proxy->owner_device_handle == 0) return nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(proxy->owner_device_handle);
    if (it == g_devices.end()) return nullptr;
    XboxD3D12PipelineLibraryProxy* library = it->second->active_library;
    if (library != nullptr) library->ref_count.fetch_add(1, std::memory_order_relaxed);
    return library;
}

// The reference one creation path takes on the library, dropped on every return
// the path has.
struct LibraryReference {
    XboxD3D12PipelineLibraryProxy* library = nullptr;
    LibraryReference() = default;
    LibraryReference(const LibraryReference&) = delete;
    LibraryReference& operator=(const LibraryReference&) = delete;
    ~LibraryReference() { DropLibraryReference(library); }
};

// One stage's console bytecode, translated for the host. `translated` owns the
// module the description is then pointed at, so it has to outlive the call.
blackwall::Status TranslateComShaderStage(XboxD3D12DeviceProxy* device, const void* bytes,
                                          size_t size,
                                          blackwall::ShaderTranslationResult& translated,
                                          uint64_t contract_digest) {
    translated = blackwall::ShaderTranslationResult{};
    if (device == nullptr || bytes == nullptr || size == 0) return blackwall::Status::Ok();
    const auto* begin = static_cast<const uint8_t*>(bytes);
    const std::vector<uint8_t> console(begin, begin + size);
    // A lift is signed against the root layout its state runs under. The console's
    // COM description names that signature by object rather than by its bytes;
    // the digest of the blob the signature was created from (F46) is what the
    // lift's cache keys carry, so a module lifted under one layout is never
    // answered for another. The library below still validates the description it
    // is handed. Zero for a state that names no signature.
    //
    // F49: the learned-fallback table is handed over, so a pixel shader an earlier
    // removal blamed is lifted with the quad-helper fallback this time. The table is
    // held for the whole call, so a record made on another thread cannot free it
    // underneath the lift.
    const auto learned = LearnedFallbackTable();
    return blackwall::TranslateXboxShaderToPc(console, translated, &device->LiftCacheRef(),
                                              contract_digest, learned.get());
}

// The digest a graphics state's library entry is named by: every module the state
// names and the description's own colour and sample fields. The library validates
// a description against what it holds, so a name two states happen to share costs
// a refused load and a compile, never a state that is not the one that was asked
// for.
uint64_t ComGraphicsLibraryDigest(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
                                  const blackwall::ShaderTranslationResult& vs,
                                  const blackwall::ShaderTranslationResult& ps,
                                  const blackwall::ShaderTranslationResult& gs,
                                  const blackwall::ShaderTranslationResult& hs,
                                  const blackwall::ShaderTranslationResult& ds) {
    uint64_t digest = 0x9E3779B97F4A7C15ull;
    for (const blackwall::ShaderTranslationResult* stage : {&vs, &ps, &gs, &hs, &ds}) {
        digest = CacheFold(digest, stage->translated_hash);
    }
    digest = CacheFold(digest, desc.NumRenderTargets);
    for (UINT i = 0; i < desc.NumRenderTargets && i < 8; ++i) {
        digest = CacheFold(digest, static_cast<uint64_t>(desc.RTVFormats[i]));
    }
    digest = CacheFold(digest, static_cast<uint64_t>(desc.DSVFormat));
    digest = CacheFold(digest, desc.SampleDesc.Count);
    return digest;
}
#endif

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateGraphicsPipelineState(
    void* self, uintptr_t pDesc, uintptr_t /*riid*/, uintptr_t ppPso) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppPso);
    if (!obj || !obj->pc_device || !pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = *reinterpret_cast<const D3D12_GRAPHICS_PIPELINE_STATE_DESC*>(pDesc);
    // F8: the description as the title passed it, before the root signature is
    // translated, because that is the description a derived state has to be
    // rebuilt from. Kept only while the extended-slot switch is on, so a run
    // with it off keeps the description of a pipeline state no longer than it
    // did before.
    std::shared_ptr<KeptGraphicsState> kept_state;
    if (ExtendedSlotsEnabled()) {
        kept_state = std::make_shared<KeptGraphicsState>();
        kept_state->Keep(desc);
    }
    // F46, issue #176: the digest of the blob the state's root signature was
    // created from, taken before the pointer is remapped to the host object,
    // is the contract the stages' lifts are keyed by.
    const uint64_t root_sig_contract =
        desc.pRootSignature
            ? reinterpret_cast<XboxD3D12SimpleObjectProxy*>(desc.pRootSignature)
                  ->root_sig_blob_digest
            : 0;
    if (desc.pRootSignature) {
        desc.pRootSignature = reinterpret_cast<ID3D12RootSignature*>(
            reinterpret_cast<XboxD3D12SimpleObjectProxy*>(desc.pRootSignature)->pc_obj);
    }
    // F22: every stage the description names is translated before the host is
    // asked to build the state, and the description is pointed at the modules the
    // translation emitted.
    blackwall::ShaderTranslationResult vs_tr{};
    blackwall::ShaderTranslationResult ps_tr{};
    blackwall::ShaderTranslationResult gs_tr{};
    blackwall::ShaderTranslationResult hs_tr{};
    blackwall::ShaderTranslationResult ds_tr{};
    // F49: the pixel shader this state is built from, by the console container's own
    // hash, read before the description is pointed at the translated modules. It is
    // what a removal that stops in this state names in the learned-fallback table.
    const uint64_t pixel_shader_hash =
        desc.PS.pShaderBytecode != nullptr && desc.PS.BytecodeLength != 0
            ? blackwall::HashShaderBytes(
                  static_cast<const uint8_t*>(desc.PS.pShaderBytecode), desc.PS.BytecodeLength)
            : 0;
    struct StageTranslation {
        D3D12_SHADER_BYTECODE* slot;
        blackwall::ShaderTranslationResult* translated;
        const char* name;
    };
    const StageTranslation stages[5] = {
        {&desc.VS, &vs_tr, "VS"}, {&desc.PS, &ps_tr, "PS"}, {&desc.GS, &gs_tr, "GS"},
        {&desc.HS, &hs_tr, "HS"}, {&desc.DS, &ds_tr, "DS"},
    };
    for (const StageTranslation& stage : stages) {
        if (stage.slot->pShaderBytecode == nullptr || stage.slot->BytecodeLength == 0) continue;
        const blackwall::Status translated = TranslateComShaderStage(
            obj, stage.slot->pShaderBytecode, stage.slot->BytecodeLength,
            *stage.translated, root_sig_contract);
        if (!translated.ok()) {
            std::cerr << "[Blackwall][d3d12_xs] CreateGraphicsPipelineState: the " << stage.name
                      << " stage was refused: " << translated.message << "\n";
            return static_cast<intptr_t>(E_INVALIDARG);
        }
        stage.slot->pShaderBytecode = stage.translated->pc_bytecode.data();
        stage.slot->BytecodeLength = stage.translated->pc_bytecode.size();
    }

    ID3D12PipelineState* pc_pso = nullptr;
    HRESULT hr = E_FAIL;
    // F22: the library the device carries is asked before the driver is asked to
    // compile, and what it does not hold is stored in it after the compile, the
    // way the handle-based creation path does.
    LibraryReference library;
    library.library = ActivePipelineLibraryOf(obj);
    // F29: the digest names the state in both caches - the library the device
    // carries and the per-state blob on disk - so it is computed once.
    const uint64_t state_digest =
        ComGraphicsLibraryDigest(desc, vs_tr, ps_tr, gs_tr, hs_tr, ds_tr);
    const std::wstring library_name = PipelineLibraryName(state_digest);
    bool answered_by_library = false;
    if (library.library != nullptr && library.library->native != nullptr) {
        ID3D12PipelineState* from_library = nullptr;
        if (SUCCEEDED(library.library->native->LoadGraphicsPipeline(
                library_name.c_str(), &desc, __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(&from_library))) &&
            from_library != nullptr) {
            pc_pso = from_library;
            hr = S_OK;
            answered_by_library = true;
        }
    }
    // F29: before the driver is asked to compile, the blob an earlier run stored
    // for this state is looked for. It goes into the description's `CachedPSO`, the
    // field the API has for handing a compiled state back, so a warm run does not
    // pay for the compile again. The vector owns the bytes, so it outlives every
    // call below that reads them.
    std::vector<uint8_t> cached_blob;
    if (!answered_by_library && obj->owner_device_handle != 0) {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_devices.find(obj->owner_device_handle);
        if (it != g_devices.end()) {
            LoadPsoBlob(*it->second, obj->pc_device, state_digest, cached_blob);
        }
    }
    if (!cached_blob.empty()) {
        desc.CachedPSO.pCachedBlob = cached_blob.data();
        desc.CachedPSO.CachedBlobSizeInBytes = cached_blob.size();
    }
    // The state's blob is written once the driver has built it, so the next run of
    // this state is answered from the disk instead of by the compiler.
    const auto persist_blob = [&obj, &state_digest, &answered_by_library, &pc_pso, &cached_blob]() {
        // A state whose blob was already handed to the driver is not written again:
        // the file on disk is the one it was read from, so rewriting it would only
        // cost a write on every boot.
        if (answered_by_library || pc_pso == nullptr || !cached_blob.empty()) return;
        if (obj->owner_device_handle == 0) return;
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_devices.find(obj->owner_device_handle);
        if (it != g_devices.end()) {
            PersistPsoBlob(*it->second, obj->pc_device, state_digest, pc_pso);
        }
    };
    // F9: with a wait configured, the compile goes to the pool and is waited for
    // once. With no wait, this is the one driver call it was before.
    if (answered_by_library) {
        // The library answered the state: nothing was compiled.
    } else if (PipelinePoolArmed() && !ShaderHeapCeilingArmed()) {
        hr = CompileGraphicsPipelineWithPool(obj->pc_device, desc, GraphicsPipelineKey(desc),
                                             &pc_pso);
        if (FAILED(hr) || !pc_pso) return static_cast<intptr_t>(hr != S_OK ? hr : E_FAIL);
        if (library.library != nullptr && library.library->native != nullptr) {
            library.library->native->StorePipeline(library_name.c_str(), pc_pso);
        }
        persist_blob();
        auto* pooled = new XboxD3D12SimpleObjectProxy();
        pooled->lpVtbl = kXboxSimpleObjProxyVtbl.data();
        pooled->pc_obj = pc_pso;
        pooled->kind = "PipelineState";
        // F29: what a bind of this state marks, and which device's residency it
        // belongs to.
        pooled->pso_cache_digest = state_digest;
        pooled->owner_device_handle = obj->owner_device_handle;
        *out = pooled;
        if (TdrTracker* tracker = TdrOfDeviceHandle(obj->owner_device_handle)) {
            tracker->RecordPixelShader(reinterpret_cast<uint64_t>(pooled), pixel_shader_hash);
        }
        return 0;
    }
    // N7: with the switch off this is one driver call and nothing else, exactly
    // as before. With it on, the ceiling is checked first: CompileShader refuses
    // before the driver is reached, and the refusal is reported to the title as
    // E_OUTOFMEMORY with the ceiling's line on stderr, rather than as a device
    // that stopped answering.
    std::uint64_t shader_bytes = 0;
    if (answered_by_library) {
        // Nothing to compile and nothing to hold against the ceiling.
    } else if (ShaderHeapCeilingArmed()) {
        shader_bytes = GraphicsShaderBytecodeBytes(desc);
        const blackwall::Status compiled = blackwall::gpu::CompileShader(
            ShimShaderHeap(), shader_bytes,
            [&](std::uint64_t /*bytecode_bytes*/) -> blackwall::Status {
                hr = GuardedCreateGraphicsPipeline(obj->pc_device, desc, &pc_pso, state_digest, 0);
                if (FAILED(hr) || !pc_pso) {
                    // The driver built nothing, so the ceiling takes the
                    // reservation back inside CompileShader and this answers with
                    // the driver's own failure, not with a refusal.
                    return blackwall::Status::Error(blackwall::StatusCode::DeviceError,
                                                    "CreateGraphicsPipelineState failed");
                }
                return blackwall::Status::Ok();
            });
        if (!compiled.ok()) {
            std::cerr << "[Blackwall][d3d12_xs] " << compiled.message << "\n";
            return static_cast<intptr_t>(
                compiled.code == blackwall::StatusCode::ShaderError ? E_OUTOFMEMORY : hr);
        }
    } else {
        hr = GuardedCreateGraphicsPipeline(obj->pc_device, desc, &pc_pso, state_digest, 0);
    }
    if (pc_pso != nullptr && !answered_by_library && library.library != nullptr &&
        library.library->native != nullptr) {
        library.library->native->StorePipeline(library_name.c_str(), pc_pso);
    }
    persist_blob();
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateGraphicsPipelineState("
                  << "vs=" << desc.VS.BytecodeLength << ", ps=" << desc.PS.BytecodeLength
                  << ", rtvs=" << desc.NumRenderTargets << ", rtv0=" << desc.RTVFormats[0]
                  << ", dsv=" << desc.DSVFormat << ", depth=" << desc.DepthStencilState.DepthEnable
                  << ", cull=" << desc.RasterizerState.CullMode
                  << ", topo=" << desc.PrimitiveTopologyType
                  << ", blend0=" << desc.BlendState.RenderTarget[0].BlendEnable
                  << ") -> 0x"
                  << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_pso) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12SimpleObjectProxy();
    proxy->lpVtbl = kXboxSimpleObjProxyVtbl.data();
    proxy->pc_obj = pc_pso;
    proxy->kind = "PipelineState";
    // F29: what a bind of this state marks, and which device's residency it
    // belongs to.
    proxy->pso_cache_digest = state_digest;
    proxy->owner_device_handle = obj->owner_device_handle;
    // N7: the bytes this pipeline holds against the ceiling. 0 while the switch
    // is off, and 0 as well when the description names no shader stages.
    proxy->shader_heap_bytes = shader_bytes;
    // F8: what a derived state or a masked variant of this one is rebuilt from.
    proxy->graphics_state = std::move(kept_state);
    // F71: the description and its shader blobs are retained here, so the
    // derived-state entry point can rebuild from a description the title may
    // already have freed. Identical descriptions and identical blobs retain
    // once: the store deduplicates both.
    if (proxy->graphics_state && ExtendedSlotsEnabled()) {
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& retained_desc = proxy->graphics_state->desc;
        std::vector<std::pair<const void*, size_t>> blobs;
        blobs.reserve(blackwall::gpu::d3d12x::kGraphicsShaderStageCount);
        blobs.emplace_back(retained_desc.VS.pShaderBytecode, retained_desc.VS.BytecodeLength);
        blobs.emplace_back(retained_desc.PS.pShaderBytecode, retained_desc.PS.BytecodeLength);
        blobs.emplace_back(retained_desc.GS.pShaderBytecode, retained_desc.GS.BytecodeLength);
        blobs.emplace_back(retained_desc.HS.pShaderBytecode, retained_desc.HS.BytecodeLength);
        blobs.emplace_back(retained_desc.DS.pShaderBytecode, retained_desc.DS.BytecodeLength);
        obj->pso_store.Retain(&retained_desc, sizeof(retained_desc), blobs,
                              &proxy->retained_pso_id);
    }
    *out = proxy;
    if (TdrTracker* tracker = TdrOfDeviceHandle(obj->owner_device_handle)) {
        tracker->RecordPixelShader(reinterpret_cast<uint64_t>(proxy), pixel_shader_hash);
    }
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// F8: CreateDerivedPipelineState. The console builds a state from one already
// built, replacing the parts the title names. The host has no derived state, so
// the base's own description - kept when the base was made - is rebuilt with the
// overrides applied. A call that overrides nothing but the console's depth
// acceleration hint hands the base object back instead of making a second state
// that would be identical in every field the host can see.
//
// The override block is read by role: what it replaces, whether it is enabled,
// and the word it carries. The count is the title's, so it is bounded before
// anything is read through it.
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateDerivedPipelineState(
    void* self, uintptr_t pBase, uintptr_t pOverrides, uintptr_t overrideCount, uintptr_t ppPso) {
#if defined(_WIN32)
    static constexpr uint32_t kOverrideSampleMask = 1u;
    struct Override {
        uint32_t kind;
        uint32_t enabled;
        uint64_t value;
    };
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppPso);
    if (!obj || !obj->pc_device || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    if (!ExtendedSlotsEnabled()) {
        RecordVtableProbe(D3D12XBOX_VTABLE_INTERFACE_DEVICE, 81u);
        return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
    }
    auto* base = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pBase);
    Override overrides[64] = {};
    uintptr_t records = 0;
    if (pOverrides && overrideCount != 0) {
        records = std::min<uintptr_t>(overrideCount, 64);
        std::memcpy(overrides, reinterpret_cast<const void*>(pOverrides), records * sizeof(Override));
    }
    uint32_t enabled_overrides = 0;
    for (uintptr_t i = 0; i < records; ++i) {
        if (overrides[i].enabled != 0) enabled_overrides += 1;
    }
    d3d12x::DerivedPipelineRequest request;
    request.has_base = base != nullptr;
    request.base_description_kept = base != nullptr && base->graphics_state != nullptr;
    request.overridden_states = enabled_overrides;
    const d3d12x::DerivedPipelinePlan plan = d3d12x::PlanDerivedPipelineState(request);
    if (plan.depth_acceleration_ignored && TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] CreateDerivedPipelineState: the console's depth "
                     "acceleration hint has no host field and is not applied\n";
    }
    if (plan.action == d3d12x::DerivedPipelineAction::Refuse) {
        std::cerr << "[Blackwall][d3d12_xs] CreateDerivedPipelineState: " << plan.diagnostic << "\n";
        return static_cast<intptr_t>(request.has_base ? E_NOTIMPL : E_INVALIDARG);
    }
    if (plan.action == d3d12x::DerivedPipelineAction::ReuseBase) {
        // The base object is the state the title asked for.
        base->ref_count.fetch_add(1, std::memory_order_relaxed);
        *out = reinterpret_cast<void*>(pBase);
        return 0;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = base->graphics_state->desc;
    for (uintptr_t i = 0; i < records; ++i) {
        if (overrides[i].enabled == 0) continue;
        if (overrides[i].kind == kOverrideSampleMask) {
            // The one override the PC pipeline state has a field for.
            desc.SampleMask = static_cast<UINT>(overrides[i].value);
            continue;
        }
        // A state this build does not know is reported rather than guessed at: a
        // made-up field would change the state the title asked for.
        std::cerr << "[Blackwall][d3d12_xs] CreateDerivedPipelineState: override kind "
                  << overrides[i].kind << " has no host equivalent and is not applied\n";
    }
    return ProxyCreateGraphicsPipelineState(self, reinterpret_cast<uintptr_t>(&desc), 0, ppPso);
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// F71: CreateDerivedGraphicsPipelineStateX. The console's derived state built
// through the retained-description store: the base state's description and its
// shader blobs were retained at the base's own creation, so this rebuilds the
// state from the retained clone - whatever the title did to the base object
// since - and reuses the shader blobs the deduplication already holds. A call
// that overrides nothing but the console's depth-acceleration hint hands the
// base back, exactly as the older slot does; the difference is where the
// description comes from, and that the derived state's own description is
// retained too, so derived states can derive from derived states.
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateDerivedGraphicsPipelineStateX(
    void* self, uintptr_t pBase, uintptr_t pOverrides, uintptr_t overrideCount, uintptr_t ppPso) {
#if defined(_WIN32)
    static constexpr uint32_t kOverrideSampleMask = 1u;
    struct Override {
        uint32_t kind;
        uint32_t enabled;
        uint64_t value;
    };
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppPso);
    if (!obj || !obj->pc_device || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    if (!ExtendedSlotsEnabled()) {
        RecordVtableProbe(D3D12XBOX_VTABLE_INTERFACE_DEVICE, 86u);
        return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
    }
    auto* base = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pBase);
    Override overrides[64] = {};
    uintptr_t records = 0;
    if (pOverrides && overrideCount != 0) {
        records = std::min<uintptr_t>(overrideCount, 64);
        std::memcpy(overrides, reinterpret_cast<const void*>(pOverrides), records * sizeof(Override));
    }
    uint32_t enabled_overrides = 0;
    for (uintptr_t i = 0; i < records; ++i) {
        if (overrides[i].enabled != 0) enabled_overrides += 1;
    }
    d3d12x::DerivedPsoRequest request;
    request.has_base = base != nullptr;
    request.base_retained_id = base != nullptr ? base->retained_pso_id : 0u;
    request.overridden_states = enabled_overrides;
    request.requests_depth_acceleration = false;
    const d3d12x::DerivedPsoPlan plan = d3d12x::PlanDerivedGraphicsPipelineStateX(request);
    if (plan.action == d3d12x::DerivedPsoAction::Refuse) {
        std::cerr << "[Blackwall][d3d12_xs] CreateDerivedGraphicsPipelineStateX: "
                  << plan.diagnostic << "\n";
        return static_cast<intptr_t>(request.has_base ? E_NOTIMPL : E_INVALIDARG);
    }
    if (plan.action == d3d12x::DerivedPsoAction::ReuseBase) {
        // The base object is the state the title asked for.
        base->ref_count.fetch_add(1, std::memory_order_relaxed);
        *out = reinterpret_cast<void*>(pBase);
        return 0;
    }
    if (!base->graphics_state) {
        // The retained id said the description is in the store; the shared
        // pointer the rebuild reads is gone with a base that released early.
        std::cerr << "[Blackwall][d3d12_xs] CreateDerivedGraphicsPipelineStateX: the base "
                     "state's kept description is gone\n";
        return static_cast<intptr_t>(E_NOTIMPL);
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = base->graphics_state->desc;
    for (uintptr_t i = 0; i < records; ++i) {
        if (overrides[i].enabled == 0) continue;
        if (overrides[i].kind == kOverrideSampleMask) {
            desc.SampleMask = static_cast<UINT>(overrides[i].value);
            continue;
        }
        std::cerr << "[Blackwall][d3d12_xs] CreateDerivedGraphicsPipelineStateX: override kind "
                  << overrides[i].kind << " has no host equivalent and is not applied\n";
    }
    return ProxyCreateGraphicsPipelineState(self, reinterpret_cast<uintptr_t>(&desc), 0, ppPso);
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// F8: CreatePipelineStateX. The console's own creation entry point: its
// description begins with the shared graphics description, and what follows it is
// console state (the depth-acceleration hint) that no host pipeline state has a
// field for. The shared part is what the host is asked to build.
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreatePipelineStateX(
    void* self, uintptr_t pDesc, uintptr_t riid, uintptr_t ppPso) {
#if defined(_WIN32)
    if (!ExtendedSlotsEnabled()) {
        RecordVtableProbe(D3D12XBOX_VTABLE_INTERFACE_DEVICE, 82u);
        return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreatePipelineStateX: the console "
                     "state after the shared description is not applied\n";
    }
    return ProxyCreateGraphicsPipelineState(self, pDesc, riid, ppPso);
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// F8: AllocateUploadMemory. The console hands the title a slice of its upload
// ring: a CPU pointer and the GPU address of the same bytes. The host side is a
// committed upload heap the runner maps once per slab, and the slice is an offset
// into it that is aligned to what the host places views at.
intptr_t BLACKWALL_GDK_CALLBACK ProxyAllocateUploadMemory(
    void* self, uintptr_t bytes, uintptr_t alignment, uintptr_t pOut) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto* out = reinterpret_cast<ConsoleUploadSlice*>(pOut);
    if (!obj || !obj->pc_device || !out) return static_cast<intptr_t>(E_INVALIDARG);
    out->cpu = nullptr;
    out->gpu_address = 0;
    if (!ExtendedSlotsEnabled()) {
        RecordVtableProbe(D3D12XBOX_VTABLE_INTERFACE_DEVICE, 83u);
        return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
    }
    UploadSlabSet* slabs = obj->UploadMemory();
    if (!slabs) return static_cast<intptr_t>(E_FAIL);
    std::lock_guard<std::mutex> lock(slabs->mutex);
    UploadSlab* current = slabs->slabs.empty() ? nullptr : &slabs->slabs.back();
    d3d12x::UploadMemoryRequest request;
    request.bytes = bytes;
    request.alignment = alignment;
    request.has_slice = current != nullptr && current->used < current->size;
    request.remaining_bytes = current ? current->size - current->used : 0;
    const d3d12x::UploadMemoryPlan plan = d3d12x::PlanUploadMemory(request);
    if (!plan.ok) {
        std::cerr << "[Blackwall][d3d12_xs] AllocateUploadMemory: " << plan.diagnostic << "\n";
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    const uint64_t needed =
        (static_cast<uint64_t>(bytes) + plan.alignment - 1) / plan.alignment * plan.alignment;
    uint64_t offset = 0;
    if (current && plan.reuse_slice) {
        offset = (current->used + plan.alignment - 1) / plan.alignment * plan.alignment;
        if (offset + needed > current->size) current = nullptr;
    } else {
        current = nullptr;
    }
    if (!current) {
        if (slabs->slabs.size() >= kUploadSlabLimit) {
            std::cerr << "[Blackwall][d3d12_xs] AllocateUploadMemory: the runner has given out "
                         "every upload slab it keeps\n";
            return static_cast<intptr_t>(E_OUTOFMEMORY);
        }
        if (!slabs->NewSlab(obj->pc_device, std::max<uint64_t>(kUploadSlabBytes, plan.size))) {
            return static_cast<intptr_t>(E_OUTOFMEMORY);
        }
        current = &slabs->slabs.back();
        offset = 0;
    }
    out->cpu = static_cast<uint8_t*>(current->mapped) + offset;
    out->gpu_address = current->resource->GetGPUVirtualAddress() + offset;
    current->used = offset + needed;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] AllocateUploadMemory(bytes=" << bytes
                  << ", align=" << plan.alignment << ") -> off=" << offset << ", gpu=0x"
                  << std::hex << out->gpu_address << std::dec << "\n";
    }
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateComputePipelineState(
    void* self, uintptr_t pDesc, uintptr_t /*riid*/, uintptr_t ppPso) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppPso);
    if (!obj || !obj->pc_device || !pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = *reinterpret_cast<const D3D12_COMPUTE_PIPELINE_STATE_DESC*>(pDesc);
    // F46, issue #176: the digest of the blob the state's root signature was
    // created from, taken before the pointer is remapped to the host object,
    // is the contract the compute lift is keyed by.
    const uint64_t root_sig_contract =
        desc.pRootSignature
            ? reinterpret_cast<XboxD3D12SimpleObjectProxy*>(desc.pRootSignature)
                  ->root_sig_blob_digest
            : 0;
    if (desc.pRootSignature) {
        desc.pRootSignature = reinterpret_cast<ID3D12RootSignature*>(
            reinterpret_cast<XboxD3D12SimpleObjectProxy*>(desc.pRootSignature)->pc_obj);
    }
    // F22: the console's compute program is translated for the host - lifted out
    // of its XDAT table when the container carries one - before the state is
    // built, and the description is pointed at the module the translation emitted.
    blackwall::ShaderTranslationResult cs_tr{};
    if (desc.CS.pShaderBytecode != nullptr && desc.CS.BytecodeLength != 0) {
        const blackwall::Status translated = TranslateComShaderStage(
            obj, desc.CS.pShaderBytecode, desc.CS.BytecodeLength, cs_tr,
            root_sig_contract);
        if (!translated.ok()) {
            std::cerr << "[Blackwall][d3d12_xs] CreateComputePipelineState: the CS stage was "
                         "refused: " << translated.message << "\n";
            return static_cast<intptr_t>(E_INVALIDARG);
        }
        desc.CS.pShaderBytecode = cs_tr.pc_bytecode.data();
        desc.CS.BytecodeLength = cs_tr.pc_bytecode.size();
    }
    ID3D12PipelineState* pc_pso = nullptr;
    // F22: the library the device carries answers first, exactly as it does for a
    // graphics state.
    LibraryReference library;
    library.library = ActivePipelineLibraryOf(obj);
    // F29: the state's stable digest, which names it in both caches.
    const uint64_t state_digest = CacheFold(cs_tr.translated_hash, 0xC0DE0001ull);
    const std::wstring library_name = PipelineLibraryName(state_digest);
    bool answered_by_library = false;
    if (library.library != nullptr && library.library->native != nullptr) {
        ID3D12PipelineState* from_library = nullptr;
        if (SUCCEEDED(library.library->native->LoadComputePipeline(
                library_name.c_str(), &desc, __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(&from_library))) &&
            from_library != nullptr) {
            pc_pso = from_library;
            answered_by_library = true;
        }
    }
    // F29: the blob a previous run of this dispatch stored, handed to the driver so
    // it does not compile the state a second time.
    std::vector<uint8_t> cached_blob;
    if (pc_pso == nullptr && obj->owner_device_handle != 0) {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_devices.find(obj->owner_device_handle);
        if (it != g_devices.end()) {
            LoadPsoBlob(*it->second, obj->pc_device, state_digest, cached_blob);
        }
    }
    if (!cached_blob.empty()) {
        desc.CachedPSO.pCachedBlob = cached_blob.data();
        desc.CachedPSO.CachedBlobSizeInBytes = cached_blob.size();
    }
    const HRESULT hr =
        pc_pso != nullptr
            ? S_OK
            : GuardedCreateComputePipeline(obj->pc_device, desc, &pc_pso, state_digest, cs_tr.translated_hash);
    if (pc_pso != nullptr && !answered_by_library && cached_blob.empty() &&
        obj->owner_device_handle != 0) {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_devices.find(obj->owner_device_handle);
        if (it != g_devices.end()) {
            PersistPsoBlob(*it->second, obj->pc_device, state_digest, pc_pso);
        }
    }
    if (pc_pso != nullptr && !answered_by_library && library.library != nullptr &&
        library.library->native != nullptr) {
        library.library->native->StorePipeline(library_name.c_str(), pc_pso);
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateComputePipelineState() -> 0x"
                  << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_pso) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12SimpleObjectProxy();
    proxy->lpVtbl = kXboxSimpleObjProxyVtbl.data();
    proxy->pc_obj = pc_pso;
    proxy->kind = "PipelineState";
    // F29: a compute state is marked when a dispatch binds it, but the tracker
    // never names one for eviction, so this is telemetry rather than a candidate.
    proxy->pso_cache_digest = state_digest;
    proxy->owner_device_handle = obj->owner_device_handle;
    *out = proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateCommandList(
    void* self, uintptr_t nodeMask, uintptr_t type_raw, uintptr_t pAlloc,
    uintptr_t pInitialState, uintptr_t /*riid*/, uintptr_t ppList) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppList);
    if (!obj || !obj->pc_device || !pAlloc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    auto type = static_cast<D3D12_COMMAND_LIST_TYPE>(type_raw);
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        type != D3D12_COMMAND_LIST_TYPE_BUNDLE &&
        type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
        type != D3D12_COMMAND_LIST_TYPE_COPY) {
        type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    auto* alloc_proxy = reinterpret_cast<XboxD3D12CommandAllocatorProxy*>(pAlloc);
    ID3D12PipelineState* pc_pso = nullptr;
    if (pInitialState) {
        pc_pso = reinterpret_cast<ID3D12PipelineState*>(
            reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pInitialState)->pc_obj);
    }
    ID3D12GraphicsCommandList* pc_list = nullptr;
    const HRESULT hr = obj->pc_device->CreateCommandList(
        static_cast<UINT>(nodeMask), type, alloc_proxy->pc_alloc, pc_pso, IID_PPV_ARGS(&pc_list));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateCommandList(type="
                  << static_cast<uint32_t>(type_raw) << ") -> 0x"
                  << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_list) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12GraphicsCommandListProxy();
    proxy->lpVtbl = (obj->sdk_version >= 0x20004u ? kXboxCmdListProxyVtblV4 : kXboxCmdListProxyVtbl).data();
    proxy->pc_list = pc_list;
    proxy->pc_device = obj->pc_device;
    proxy->owner_device_proxy = obj;
    // Stage CORE-E3: the list records its commands into the device's ring under
    // an id of its own.
    proxy->owner_tdr = &obj->tdr;
    proxy->command_list_id = obj->tdr.NewCommandListId();
    // Stage F78: the queue kind the list records into, for the PIX3 markers.
    if (type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        proxy->pix3_queue_kind = blackwall::gpu::passes::QueueKind::Compute;
    } else if (type == D3D12_COMMAND_LIST_TYPE_COPY) {
        proxy->pix3_queue_kind = blackwall::gpu::passes::QueueKind::Copy;
    } else if (type == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        proxy->pix3_queue_kind = blackwall::gpu::passes::QueueKind::Unknown;
    }
    *out = proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateRootSignature(
    void* self, uintptr_t nodeMask, uintptr_t pBlob, uintptr_t blobLen,
    uintptr_t /*riid*/, uintptr_t ppRootSig) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppRootSig);
    if (!obj || !obj->pc_device || !pBlob || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    ID3D12RootSignature* pc_rs = nullptr;
    const HRESULT hr = obj->pc_device->CreateRootSignature(
        static_cast<UINT>(nodeMask), reinterpret_cast<const void*>(pBlob),
        static_cast<SIZE_T>(blobLen), IID_PPV_ARGS(&pc_rs));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateRootSignature(len="
                  << blobLen << ") -> 0x" << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_rs) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12SimpleObjectProxy();
    proxy->lpVtbl = kXboxSimpleObjProxyVtbl.data();
    proxy->pc_obj = pc_rs;
    proxy->kind = "RootSignature";
    // F46, issue #176: the digest of the blob the signature was created from
    // is the contract digest a lift under this signature is keyed by.
    proxy->root_sig_blob_digest = blackwall::HashShaderBytes(
        reinterpret_cast<const uint8_t*>(pBlob), static_cast<size_t>(blobLen));
    *out = proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateConstantBufferView(
    void* self, uintptr_t pDesc, uintptr_t destDesc, uintptr_t) {
    static std::atomic<uint64_t> cbv_cnt{0};
    const uint64_t n = cbv_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj && obj->pc_device) {
        auto* d = reinterpret_cast<const D3D12_CONSTANT_BUFFER_VIEW_DESC*>(pDesc);
        if (TraceEnabled() && n <= 8) {
            std::cerr << "[Blackwall][d3d12_xs] Device::CreateCBV(#" << n
                      << ", loc=0x" << std::hex << (d ? d->BufferLocation : 0) << std::dec
                      << ", size=" << (d ? d->SizeInBytes : 0)
                      << ", dst=0x" << std::hex << destDesc << std::dec << ")\n";
        }
        D3D12_CPU_DESCRIPTOR_HANDLE h{destDesc};
        // F27: a handle into a mirrored heap names a console slot, and the write
        // goes to the host slot the mirror gave it.
        if (TranslateMirroredDescriptorHandle(h)) {
            obj->pc_device->CreateConstantBufferView(d, h);
        }
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateShaderResourceView(
    void* self, uintptr_t pResource, uintptr_t pDesc, uintptr_t destDesc) {
    static std::atomic<uint64_t> srv_cnt{0};
    const uint64_t n = srv_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj && obj->pc_device) {
        auto* res_proxy = pResource ? reinterpret_cast<XboxD3D12ResourceProxy*>(pResource) : nullptr;
        ID3D12Resource* pc_res = res_proxy ? res_proxy->pc_res : nullptr;
        auto* d = reinterpret_cast<const D3D12_SHADER_RESOURCE_VIEW_DESC*>(pDesc);
        D3D12_SHADER_RESOURCE_VIEW_DESC synth_desc = {};
        if (!d && res_proxy && res_proxy->promoted_typeless && res_proxy->guest_format != DXGI_FORMAT_UNKNOWN) {
            synth_desc.Format = res_proxy->guest_format;
            synth_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            synth_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            synth_desc.Texture2D.MipLevels = ~0u;
            d = &synth_desc;
        }
        if (TraceEnabled() && n <= 8) {
            std::cerr << "[Blackwall][d3d12_xs] Device::CreateSRV(#" << n
                      << ", res=0x" << std::hex << pResource << std::dec
                      << ", fmt=" << (d ? static_cast<int>(d->Format) : -1)
                      << ", dim=" << (d ? static_cast<int>(d->ViewDimension) : -1)
                      << ", dst=0x" << std::hex << destDesc << std::dec << ")\n";
        }
        D3D12_CPU_DESCRIPTOR_HANDLE h{destDesc};
        if (!TranslateMirroredDescriptorHandle(h)) {
            return 0;  // the pool had no slot to give; the write is refused
        }
        // F27: a guest buffer view whose byte range runs past 4 GiB has no element
        // form, so on a device that does not create byte-offset views it is
        // written as a null SRV rather than as a view the driver removes the
        // device for. The guest wrote the numbers itself, so the range is taken
        // from its own description.
        if (d != nullptr && d->ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
            !DeviceCreatesByteOffsetViews(obj->byte_offset_views, obj->pc_device)) {
            const uint32_t stride = d->Buffer.StructureByteStride;
            const uint64_t element_bytes = stride == 0 ? 4u : stride;
            const uint64_t byte_offset =
                static_cast<uint64_t>(d->Buffer.FirstElement) * element_bytes;
            const uint64_t byte_size = static_cast<uint64_t>(d->Buffer.NumElements) * element_bytes;
            if (byte_offset + byte_size > blackwall::gpu::kMaxElementBufferViewBytes) {
                WriteNullBufferSrv(obj->pc_device, static_cast<uint32_t>(d->Format), stride, h);
                return 0;
            }
        }
        // F71: the cross-dimension and console-format rules decide before the
        // host is asked, because the view the console named is what a device
        // removal is made of on the desktop. Class B: only under the format
        // parity switch; with it off the descriptor is forwarded untouched.
        D3D12_SHADER_RESOURCE_VIEW_DESC out_desc;
        const D3D12_SHADER_RESOURCE_VIEW_DESC* out = d;
        if (D3D12XFormatParityEnabled() && d != nullptr && pc_res != nullptr) {
            // The stand-in rewrite first: a resource the console named in
            // R9G9B9E5 was created as the R11G11B10 stand-in, and the host
            // accepts no view that casts across the two formats, so the view
            // names the stand-in before any other rule reads it. The plan
            // below reads the descriptor this rewrite produced, not the one
            // the title wrote.
            if (res_proxy && res_proxy->rt_format_standin &&
                d->Format ==
                    static_cast<DXGI_FORMAT>(blackwall::gpu::d3d12x::kFormatR9G9B9E5SharedExp)) {
                out_desc = *d;
                out_desc.Format =
                    static_cast<DXGI_FORMAT>(blackwall::gpu::d3d12x::kFormatR11G11B10Float);
                out = &out_desc;
                g_rt_format_standins.fetch_add(1, std::memory_order_relaxed);
            }
            blackwall::gpu::d3d12x::SrvTranslationRequest request;
            const D3D12_RESOURCE_DESC res_desc = pc_res->GetDesc();
            request.resource_dimension =
                static_cast<blackwall::gpu::d3d12x::ResourceDimension>(res_desc.Dimension);
            request.resource_format = static_cast<uint32_t>(res_desc.Format);
            request.resource_depth_or_array_size = res_desc.DepthOrArraySize;
            request.view_dimension =
                static_cast<blackwall::gpu::d3d12x::SrvDimension>(out->ViewDimension);
            request.view_format = static_cast<uint32_t>(out->Format);
            request.view_plane_slice =
                out->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY
                    ? out->Texture2DArray.PlaneSlice
                    : (out->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D
                           ? out->Texture2D.PlaneSlice
                           : 0u);
            if (out->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D) {
                // D3D12_TEX3D_SRV carries a mip range, not a mip slice; the
                // mip the console named is the most detailed one the 3D view
                // takes.
                request.view_mip_slice = out->Texture3D.MostDetailedMip;
            } else if (out->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
                request.view_mip_slice = out->Texture2D.MostDetailedMip;
            } else if (out->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
                request.view_mip_slice = out->Texture2DArray.MostDetailedMip;
            } else if (out->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D) {
                request.view_mip_slice = out->Texture1D.MostDetailedMip;
            }
            if (out->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
                request.view_array_slice = out->Texture2DArray.FirstArraySlice;
                request.view_array_size = out->Texture2DArray.ArraySize;
            }
            // The mapping the view already carries is decoded back into its
            // four codes, so the plan can pin one component without losing
            // what the title named.
            for (int comp = 0; comp < 4; ++comp) {
                request.component_mapping[comp] =
                    static_cast<blackwall::gpu::d3d12x::SrvComponentMapping>(
                        (out->Shader4ComponentMapping >> (3u * comp)) & 0x7u);
            }
            const blackwall::gpu::d3d12x::SrvTranslationPlan plan =
                blackwall::gpu::d3d12x::PlanSrvTranslation(request);
            if (plan.action == blackwall::gpu::d3d12x::SrvTranslationAction::Refuse) {
                // The view the console named has no host equivalent; creating
                // it is the first step of a device removal, so nothing is
                // written and the refusal is counted.
                g_srv_translation_refusals.fetch_add(1, std::memory_order_relaxed);
                if (TraceEnabled()) {
                    std::cerr << "[Blackwall][d3d12_xs] Device::CreateSRV(#" << n
                              << ") refused: " << plan.note << "\n";
                }
                return 0;
            }
            if (plan.action == blackwall::gpu::d3d12x::SrvTranslationAction::Translate) {
                out_desc = *out;
                out_desc.ViewDimension = static_cast<D3D12_SRV_DIMENSION>(plan.view_dimension);
                out_desc.Format = static_cast<DXGI_FORMAT>(plan.view_format);
                out_desc.Shader4ComponentMapping = blackwall::gpu::d3d12x::EncodeSrvComponentMapping(
                    plan.component_mapping);
                if (plan.view_dimension == blackwall::gpu::d3d12x::SrvDimension::Texture3D) {
                    // The host's 3D SRV names a mip range only: the W span
                    // the plan computed has no field on this descriptor, so
                    // the slice selection it carried is a documented gap (the
                    // shader reads the whole W extent of the mip it named).
                    out_desc.Texture3D.MostDetailedMip = plan.mip_slice;
                    out_desc.Texture3D.MipLevels = 1;
                } else if (plan.view_dimension == blackwall::gpu::d3d12x::SrvDimension::Texture2D &&
                           out->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D) {
                    // The 1D form's fields overlay only on the 2D form's mip
                    // fields, and its bytes hold no plane slice: the 2D view
                    // is written whole rather than inheriting whatever the
                    // 1D union's other members held.
                    out_desc.Texture2D.MostDetailedMip = out->Texture1D.MostDetailedMip;
                    out_desc.Texture2D.MipLevels = out->Texture1D.MipLevels;
                    out_desc.Texture2D.PlaneSlice = 0;
                }
                out = &out_desc;
                g_srv_translations.fetch_add(1, std::memory_order_relaxed);
                if (TraceEnabled()) {
                    std::cerr << "[Blackwall][d3d12_xs] Device::CreateSRV(#" << n
                              << ") translated: " << plan.note << "\n";
                }
            }
        }
        obj->pc_device->CreateShaderResourceView(pc_res, out, h);
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateUnorderedAccessView(
    void* self, uintptr_t pResource, uintptr_t pCounter, uintptr_t pDesc, uintptr_t destDesc) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj && obj->pc_device) {
        ID3D12Resource* pc_res = pResource ? reinterpret_cast<XboxD3D12ResourceProxy*>(pResource)->pc_res : nullptr;
        ID3D12Resource* pc_cnt = pCounter ? reinterpret_cast<XboxD3D12ResourceProxy*>(pCounter)->pc_res : nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE h{destDesc};
        if (!TranslateMirroredDescriptorHandle(h)) {
            return 0;
        }
        obj->pc_device->CreateUnorderedAccessView(
            pc_res, pc_cnt, reinterpret_cast<const D3D12_UNORDERED_ACCESS_VIEW_DESC*>(pDesc), h);
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateRenderTargetView(
    void* self, uintptr_t pResource, uintptr_t pDesc, uintptr_t destDesc) {
    static std::atomic<uint64_t> rtv_cnt{0};
    const uint64_t n = rtv_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj && obj->pc_device) {
        auto* res_proxy = pResource ? reinterpret_cast<XboxD3D12ResourceProxy*>(pResource) : nullptr;
        ID3D12Resource* pc_res = res_proxy ? res_proxy->pc_res : nullptr;
        auto* d = reinterpret_cast<const D3D12_RENDER_TARGET_VIEW_DESC*>(pDesc);
        D3D12_RENDER_TARGET_VIEW_DESC synth_desc = {};
        if (!d && res_proxy && res_proxy->promoted_typeless && res_proxy->guest_format != DXGI_FORMAT_UNKNOWN) {
            synth_desc.Format = res_proxy->guest_format;
            synth_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            d = &synth_desc;
        }
        // F71: a view of a stand-in resource names the console format; the
        // host is given the stand-in's, which is the format the resource was
        // created with and the only cast it accepts.
        D3D12_RENDER_TARGET_VIEW_DESC standin_desc = {};
        if (res_proxy && res_proxy->rt_format_standin && d &&
            d->Format == static_cast<DXGI_FORMAT>(blackwall::gpu::d3d12x::kFormatR9G9B9E5SharedExp)) {
            standin_desc = *d;
            standin_desc.Format =
                static_cast<DXGI_FORMAT>(blackwall::gpu::d3d12x::kFormatR11G11B10Float);
            d = &standin_desc;
            g_rt_format_standins.fetch_add(1, std::memory_order_relaxed);
        }
        if (TraceEnabled() && n <= 12) {
            std::cerr << "[Blackwall][d3d12_xs] Device::CreateRTV(#" << n
                      << ", res=0x" << std::hex << pResource << std::dec
                      << ", fmt=" << (d ? static_cast<int>(d->Format) : -1)
                      << ", dim=" << (d ? static_cast<int>(d->ViewDimension) : -1)
                      << ", dst=0x" << std::hex << destDesc << std::dec << ")\n";
        }
        D3D12_CPU_DESCRIPTOR_HANDLE h{destDesc};
        obj->pc_device->CreateRenderTargetView(pc_res, d, h);
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateDepthStencilView(
    void* self, uintptr_t pResource, uintptr_t pDesc, uintptr_t destDesc) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj && obj->pc_device) {
        ID3D12Resource* pc_res = pResource ? reinterpret_cast<XboxD3D12ResourceProxy*>(pResource)->pc_res : nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE h{destDesc};
        obj->pc_device->CreateDepthStencilView(
            pc_res, reinterpret_cast<const D3D12_DEPTH_STENCIL_VIEW_DESC*>(pDesc), h);
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateSampler(
    void* self, uintptr_t pDesc, uintptr_t destDesc, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj && obj->pc_device && pDesc) {
        D3D12_CPU_DESCRIPTOR_HANDLE h{destDesc};
        if (!TranslateMirroredDescriptorHandle(h)) {
            return 0;
        }
        obj->pc_device->CreateSampler(reinterpret_cast<const D3D12_SAMPLER_DESC*>(pDesc), h);
    }
#endif
    return 0;
}

// F44: performs one planned bulk copy on the host. A segment with host memory at
// both ends is one host copy; a segment with a mirrored end is placed by the
// mirror descriptor by descriptor, because that heap's host slots are not the
// console's order - and the mirror clears a recycled host slot before that copy
// writes it. Returns false when a descriptor could not be placed, which refuses
// the rest of the call rather than writing from a handle the host never owned.
bool ApplyBulkCopyPlan(ID3D12Device* device, const blackwall::gpu::d3d12x::BulkCopyPlan& plan,
                       const D3D12_CPU_DESCRIPTOR_HANDLE* dst_starts,
                       const D3D12_CPU_DESCRIPTOR_HANDLE* src_starts,
                       const std::vector<blackwall::gpu::d3d12x::DescriptorHeapSpan>& spans) {
    if (!device || !plan.ok()) return false;
    const auto pc_type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(plan.host_type);
    const UINT heap_increment = device->GetDescriptorHandleIncrementSize(pc_type);
    for (const blackwall::gpu::d3d12x::CopySegment& segment : plan.segments) {
        // A mirrored end is walked with that heap's own stride, which is what the
        // title's handle arithmetic used; an end of host memory is walked with
        // the host's stride for this heap type.
        const UINT dst_increment =
            segment.dst_span == blackwall::gpu::d3d12x::kInvalidSpan
                ? heap_increment
                : spans[segment.dst_span].console_increment;
        const UINT src_increment =
            segment.src_span == blackwall::gpu::d3d12x::kInvalidSpan
                ? heap_increment
                : spans[segment.src_span].console_increment;
        D3D12_CPU_DESCRIPTOR_HANDLE dst = dst_starts[segment.dst_run];
        D3D12_CPU_DESCRIPTOR_HANDLE src = src_starts[segment.src_run];
        dst.ptr += static_cast<SIZE_T>(segment.dst_offset) * dst_increment;
        src.ptr += static_cast<SIZE_T>(segment.src_offset) * src_increment;
        if (!segment.staged()) {
            device->CopyDescriptorsSimple(static_cast<UINT>(segment.count), dst, src, pc_type);
            continue;
        }
        for (std::uint64_t k = 0; k < segment.count; ++k) {
            D3D12_CPU_DESCRIPTOR_HANDLE one_dst = dst;
            one_dst.ptr += static_cast<SIZE_T>(k) * dst_increment;
            D3D12_CPU_DESCRIPTOR_HANDLE one_src = src;
            one_src.ptr += static_cast<SIZE_T>(k) * src_increment;
            if (!TranslateMirroredDescriptorHandle(one_dst) ||
                !TranslateMirroredDescriptorHandle(one_src)) {
                g_descriptor_copy_refusals.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            device->CopyDescriptorsSimple(1, one_dst, one_src, pc_type);
        }
        g_descriptor_copy_staged.fetch_add(segment.count, std::memory_order_relaxed);
    }
    return true;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCopyDescriptors(
    void* self, uintptr_t numDstRanges, uintptr_t pDstStarts, uintptr_t pDstSizes,
    uintptr_t numSrcRanges, uintptr_t pSrcStarts, uintptr_t pSrcSizes, uintptr_t type_raw) {
    static std::atomic<uint64_t> cd_cnt{0};
    const uint64_t n = cd_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj && obj->pc_device) {
        // F44: every run is resolved before any of it is copied, so a call the
        // plan cannot account for is refused whole instead of half-translated.
        const auto* dst_starts =
            reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE*>(pDstStarts);
        const auto* dst_sizes = reinterpret_cast<const UINT*>(pDstSizes);
        const auto* src_starts =
            reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE*>(pSrcStarts);
        const auto* src_sizes = reinterpret_cast<const UINT*>(pSrcSizes);
        // A null start array names no run, and a null size array names one
        // descriptor per run, which is what D3D12 reads it as. Neither is
        // dereferenced before it is known to be there.
        if ((numDstRanges != 0 && dst_starts == nullptr) ||
            (numSrcRanges != 0 && src_starts == nullptr)) {
            g_descriptor_copy_refusals.fetch_add(1, std::memory_order_relaxed);
            if (TraceEnabled() && n <= 8) {
                std::cerr << "[Blackwall][d3d12_xs] Device::CopyDescriptors(#" << n
                          << ") refused: a range list has no starts\n";
            }
            return 0;
        }
        std::vector<std::uint64_t> dst_addresses(static_cast<size_t>(numDstRanges));
        std::vector<std::uint64_t> src_addresses(static_cast<size_t>(numSrcRanges));
        std::vector<std::uint32_t> dst_counts(static_cast<size_t>(numDstRanges));
        std::vector<std::uint32_t> src_counts(static_cast<size_t>(numSrcRanges));
        for (size_t i = 0; i < dst_addresses.size(); ++i) {
            dst_addresses[i] = dst_starts[i].ptr;
            dst_counts[i] = dst_sizes ? dst_sizes[i] : 1u;
        }
        for (size_t i = 0; i < src_addresses.size(); ++i) {
            src_addresses[i] = src_starts[i].ptr;
            src_counts[i] = src_sizes ? src_sizes[i] : 1u;
        }
        const std::vector<blackwall::gpu::d3d12x::DescriptorHeapSpan> spans =
            MirroredDescriptorSpans();
        const blackwall::gpu::d3d12x::BulkCopyPlan plan =
            blackwall::gpu::d3d12x::PlanBulkDescriptorCopy(
                static_cast<std::uint32_t>(numDstRanges), dst_addresses.data(),
                dst_counts.data(), static_cast<std::uint32_t>(numSrcRanges),
                src_addresses.data(), src_counts.data(), static_cast<std::uint32_t>(type_raw),
                spans);
        if (!plan.ok()) {
            g_descriptor_copy_refusals.fetch_add(1, std::memory_order_relaxed);
            if (TraceEnabled() && n <= 8) {
                std::cerr << "[Blackwall][d3d12_xs] Device::CopyDescriptors(#" << n
                          << ") refused: " << plan.diagnostic << "\n";
            }
            return 0;
        }
        if (TraceEnabled() && n <= 8) {
            std::cerr << "[Blackwall][d3d12_xs] Device::CopyDescriptors(#" << n
                      << ", dstRanges=" << numDstRanges << ", srcRanges=" << numSrcRanges
                      << ", type=" << plan.host_type
                      << ", staged=" << (plan.needs_staging ? 1 : 0) << ")\n";
        }
        ApplyBulkCopyPlan(obj->pc_device, plan, dst_starts, src_starts, spans);
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCopyDescriptorsSimple(
    void* self, uintptr_t numDescs, uintptr_t destStart, uintptr_t srcStart, uintptr_t type_raw) {
    static std::atomic<uint64_t> cds_cnt{0};
    const uint64_t n = cds_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj && obj->pc_device) {
        // F44: one run, so the same plan answers it. It is staged descriptor by
        // descriptor when either end names a mirrored heap, whose host slots are
        // not the console's order.
        const std::vector<blackwall::gpu::d3d12x::DescriptorHeapSpan> spans =
            MirroredDescriptorSpans();
        const std::uint64_t dst_address = destStart;
        const std::uint64_t src_address = srcStart;
        const std::uint32_t count = static_cast<std::uint32_t>(numDescs);
        const blackwall::gpu::d3d12x::BulkCopyPlan plan =
            blackwall::gpu::d3d12x::PlanBulkDescriptorCopy(
                1, &dst_address, &count, 1, &src_address, &count,
                static_cast<std::uint32_t>(type_raw), spans);
        if (!plan.ok()) {
            g_descriptor_copy_refusals.fetch_add(1, std::memory_order_relaxed);
            if (TraceEnabled() && n <= 12) {
                std::cerr << "[Blackwall][d3d12_xs] Device::CopyDescriptorsSimple(#" << n
                          << ") refused: " << plan.diagnostic << "\n";
            }
            return 0;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE dst{destStart};
        const D3D12_CPU_DESCRIPTOR_HANDLE src{srcStart};
        if (TraceEnabled() && n <= 12) {
            std::cerr << "[Blackwall][d3d12_xs] Device::CopyDescriptorsSimple(#" << n
                      << ", num=" << numDescs << ", dst=0x" << std::hex << destStart
                      << ", src=0x" << srcStart << std::dec
                      << ", type=" << plan.host_type
                      << ", staged=" << (plan.needs_staging ? 1 : 0) << ")\n";
        }
        ApplyBulkCopyPlan(obj->pc_device, plan, &dst, &src, spans);
    }
#endif
    return 0;
}

extern const std::array<ComVtableFn, 128> kXboxDeviceProxyVtbl;

intptr_t BLACKWALL_GDK_CALLBACK ProxyGetResourceAllocationInfo(
    void* arg0, uintptr_t arg1, uintptr_t visibleMask, uintptr_t numDescs, uintptr_t pDescs) {
#if defined(_WIN32)
    XboxD3D12DeviceProxy* obj = nullptr;
    uintptr_t sret_ptr = 0;
    if (arg0 && *reinterpret_cast<const void* const*>(arg0) == kXboxDeviceProxyVtbl.data()) {
        obj = static_cast<XboxD3D12DeviceProxy*>(arg0);
        sret_ptr = arg1;
    } else if (arg1 && *reinterpret_cast<const void* const*>(arg1) == kXboxDeviceProxyVtbl.data()) {
        obj = reinterpret_cast<XboxD3D12DeviceProxy*>(arg1);
        sret_ptr = reinterpret_cast<uintptr_t>(arg0);
    }
    if (obj && obj->pc_device && sret_ptr && pDescs && numDescs > 0 && numDescs <= 256) {
        std::vector<D3D12_RESOURCE_DESC> descs(static_cast<size_t>(numDescs));
        const auto* src = reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDescs);
        for (size_t i = 0; i < descs.size(); ++i) {
            descs[i] = src[i];
            descs[i].Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<uint32_t>(descs[i].Flags) & 0x3Fu);
            if ((descs[i].Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                !(descs[i].Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
                descs[i].Flags = static_cast<D3D12_RESOURCE_FLAGS>(
                    descs[i].Flags & ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
            }
        }
        *reinterpret_cast<D3D12_RESOURCE_ALLOCATION_INFO*>(sret_ptr) =
            obj->pc_device->GetResourceAllocationInfo(
                static_cast<UINT>(visibleMask), static_cast<UINT>(descs.size()), descs.data());
    }
    return static_cast<intptr_t>(sret_ptr);
#else
    return static_cast<intptr_t>(arg1);
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyGetCustomHeapProperties(
    void* arg0, uintptr_t arg1, uintptr_t nodeMask, uintptr_t heapType) {
#if defined(_WIN32)
    XboxD3D12DeviceProxy* obj = nullptr;
    uintptr_t sret_ptr = 0;
    if (arg0 && *reinterpret_cast<const void* const*>(arg0) == kXboxDeviceProxyVtbl.data()) {
        obj = static_cast<XboxD3D12DeviceProxy*>(arg0);
        sret_ptr = arg1;
    } else if (arg1 && *reinterpret_cast<const void* const*>(arg1) == kXboxDeviceProxyVtbl.data()) {
        obj = reinterpret_cast<XboxD3D12DeviceProxy*>(arg1);
        sret_ptr = reinterpret_cast<uintptr_t>(arg0);
    }
    if (obj && obj->pc_device && sret_ptr) {
        *reinterpret_cast<D3D12_HEAP_PROPERTIES*>(sret_ptr) =
            obj->pc_device->GetCustomHeapProperties(
                static_cast<UINT>(nodeMask), static_cast<D3D12_HEAP_TYPE>(heapType));
    }
    return static_cast<intptr_t>(sret_ptr);
#else
    return static_cast<intptr_t>(arg1);
#endif
}

// ID3D12Device::CreateHeap. The title passes IID_ID3D12Heap as riid.
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateHeap(void* self, uintptr_t pDesc, uintptr_t riid, uintptr_t ppvHeap) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppvHeap);
    if (!obj || !pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    if (riid && !ProxyGuidEquals(riid, kIidID3D12Heap)) return static_cast<intptr_t>(E_NOINTERFACE);
    // Stage CORE-E3: a heap that holds no byte can back no resource and can serve
    // no tile, so it is refused here with the reason a title can act on rather
    // than left to fail at the first placement or mapping.
    if (reinterpret_cast<const D3D12_HEAP_DESC*>(pDesc)->SizeInBytes == 0) {
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateHeap(size=0) -> "
                         "E_INVALIDARG (a heap with no bytes backs nothing)\n";
        }
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    auto* proxy = new (std::nothrow) XboxD3D12HeapProxy();
    if (!proxy) return static_cast<intptr_t>(E_OUTOFMEMORY);
    proxy->lpVtbl = kXboxHeapProxyVtbl.data();
    proxy->desc = *reinterpret_cast<const D3D12_HEAP_DESC*>(pDesc);
    // A tile pool is 64 KiB tiles of a heap, so the count of tiles the pool holds
    // is what a mapping's heap range is checked against.
    proxy->tile_count = static_cast<uint32_t>(
        std::min<uint64_t>(proxy->desc.SizeInBytes / 65536ull, 0xFFFFFFFFull));
    proxy->owner_device = obj;
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    // F30: the host heap the description names is made here, so a resource
    // placed in this heap is one host call and two placements at one offset
    // alias. A description the host refuses leaves the proxy without a host
    // heap, and a placement then falls back to a committed resource of its own.
    const HRESULT heap_hr = CreateHostHeapForDesc(obj, proxy);
    g_heap_count.fetch_add(1, std::memory_order_relaxed);
    if (TraceEnabled()) {
        const auto& d = proxy->desc;
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateHeap(size=0x" << std::hex << d.SizeInBytes
                  << ", type=" << std::dec << static_cast<uint32_t>(d.Properties.Type) << "/"
                  << static_cast<uint32_t>(d.Properties.CPUPageProperty) << "/"
                  << static_cast<uint32_t>(d.Properties.MemoryPoolPreference) << ", align=0x" << std::hex
                  << d.Alignment << ", flags=0x" << static_cast<uint32_t>(d.Flags) << std::dec << ") -> S_OK (proxy="
                  << proxy << ", host_heap=" << proxy->pc_heap << ", opened="
                  << (proxy->opened_from_xmem ? "yes" : "no") << ", hr=0x" << std::hex
                  << static_cast<uint32_t>(heap_hr) << std::dec << ")\n";
    }
    *out = proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateCommittedResource(
    void* self, uintptr_t pHeapProps, uintptr_t heapFlags, uintptr_t pDesc,
    uintptr_t initialState, uintptr_t pClearVal, uintptr_t /*riid*/, uintptr_t ppvRes) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppvRes);
    if (!obj || !obj->pc_device || !pHeapProps || !pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    D3D12_HEAP_PROPERTIES hp = *reinterpret_cast<const D3D12_HEAP_PROPERTIES*>(pHeapProps);
    const D3D12_HEAP_PROPERTIES orig_hp = hp;
    if (hp.Type == D3D12_HEAP_TYPE_CUSTOM) {
        hp.Type = (hp.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE)
                      ? D3D12_HEAP_TYPE_UPLOAD
                      : (hp.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK
                             ? D3D12_HEAP_TYPE_READBACK
                             : D3D12_HEAP_TYPE_DEFAULT);
        hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    }
    D3D12_RESOURCE_DESC desc = *reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc);
    const auto orig_flags = static_cast<uint32_t>(desc.Flags);
    // Strip Xbox-only resource and heap flags not valid on PC D3D12.
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(orig_flags & 0x3Fu);
    if (hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE_READBACK) {
        // PC D3D12 forbids ALLOW_RENDER_TARGET / ALLOW_DEPTH_STENCIL / ALLOW_UNORDERED_ACCESS on UPLOAD/READBACK heaps.
        desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<uint32_t>(desc.Flags) & ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                  D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    }
    if ((static_cast<uint32_t>(desc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0u) {
        // PC D3D12 forbids DENY_SHADER_RESOURCE without ALLOW_DEPTH_STENCIL (Xbox permits it on buffers/textures).
        desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<uint32_t>(desc.Flags) & ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    }
    D3D12_RESOURCE_STATES pc_state = SanitizePcResourceState(
        static_cast<D3D12_RESOURCE_STATES>(static_cast<uint32_t>(initialState)), desc.Dimension);
    if (hp.Type == D3D12_HEAP_TYPE_UPLOAD) {
        pc_state = D3D12_RESOURCE_STATE_GENERIC_READ;
    } else if (hp.Type == D3D12_HEAP_TYPE_READBACK) {
        pc_state = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    const DXGI_FORMAT orig_fmt = desc.Format;
    bool promoted_typeless = false;
    const bool is_display_or_rt =
        ((heapFlags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) != 0) ||
        ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0);
    // F71: the console renders to R9G9B9E5 and the desktop refuses an RTV on
    // it, so a render target in that format is created as the stand-in and
    // every view of it names the stand-in (the RTV path rewrites the console
    // format the view carries). The precision move is named where it happens.
    if (D3D12XFormatParityEnabled() &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
        std::string standin_note;
        const DXGI_FORMAT standin = static_cast<DXGI_FORMAT>(
            blackwall::gpu::d3d12x::PlanRenderTargetResourceFormat(
                static_cast<uint32_t>(desc.Format), standin_note));
        if (standin != desc.Format) {
            desc.Format = standin;
            promoted_typeless = false;
            g_rt_format_standins.fetch_add(1, std::memory_order_relaxed);
            if (TraceEnabled()) {
                std::cerr << "[Blackwall][d3d12_xs] CreateCommittedResource: " << standin_note
                          << "\n";
            }
        }
    }
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        hp.Type == D3D12_HEAP_TYPE_DEFAULT && !is_display_or_rt) {
        switch (desc.Format) {
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
                promoted_typeless = true;
                break;
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                desc.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
                promoted_typeless = true;
                break;
            case DXGI_FORMAT_BC1_UNORM:
            case DXGI_FORMAT_BC1_UNORM_SRGB:
                desc.Format = DXGI_FORMAT_BC1_TYPELESS;
                promoted_typeless = true;
                break;
            case DXGI_FORMAT_BC2_UNORM:
            case DXGI_FORMAT_BC2_UNORM_SRGB:
                desc.Format = DXGI_FORMAT_BC2_TYPELESS;
                promoted_typeless = true;
                break;
            case DXGI_FORMAT_BC3_UNORM:
            case DXGI_FORMAT_BC3_UNORM_SRGB:
                desc.Format = DXGI_FORMAT_BC3_TYPELESS;
                promoted_typeless = true;
                break;
            case DXGI_FORMAT_BC7_UNORM:
            case DXGI_FORMAT_BC7_UNORM_SRGB:
                desc.Format = DXGI_FORMAT_BC7_TYPELESS;
                promoted_typeless = true;
                break;
            default:
                break;
        }
    }
    const D3D12_CLEAR_VALUE* pc_clear_val = promoted_typeless
        ? nullptr
        : reinterpret_cast<const D3D12_CLEAR_VALUE*>(pClearVal);
    const auto pc_heap_flags = static_cast<D3D12_HEAP_FLAGS>(heapFlags & 0x3FFFu);
    // F63: an eligible buffer goes on a GPU_UPLOAD heap, which puts its bytes
    // in CPU-visible VRAM and lets the shadow's flush write them straight into
    // the resource. A host that refuses the heap gets the DEFAULT one back,
    // which is the resource this call always made before this stage.
    bool gpu_upload_switched = false;
    const D3D12_HEAP_PROPERTIES create_hp =
        BufferCreationHeap(obj->pc_device, hp, desc, gpu_upload_switched);
    ID3D12Resource* pc_res = nullptr;
    HRESULT hr = obj->pc_device->CreateCommittedResource(
        &create_hp, pc_heap_flags, &desc, pc_state,
        pc_clear_val, IID_PPV_ARGS(&pc_res));
    if (gpu_upload_switched) {
        if (FAILED(hr)) {
            g_gpu_upload_fallbacks.fetch_add(1, std::memory_order_relaxed);
            gpu_upload_switched = false;
            hr = obj->pc_device->CreateCommittedResource(
                &hp, pc_heap_flags, &desc, pc_state, pc_clear_val, IID_PPV_ARGS(&pc_res));
        } else {
            g_gpu_upload_buffers.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateCommittedResource(dim="
                  << static_cast<uint32_t>(desc.Dimension) << ", w=" << desc.Width
                  << ", h=" << desc.Height << ", hp=" << static_cast<uint32_t>(orig_hp.Type)
                  << "/" << static_cast<uint32_t>(orig_hp.CPUPageProperty)
                  << "/" << static_cast<uint32_t>(orig_hp.MemoryPoolPreference)
                  << ", hflags=0x" << std::hex << heapFlags
                  << ", rflags=0x" << orig_flags
                  << ", state=0x" << initialState
                  << ", align=0x" << desc.Alignment
                  << ", layout=" << std::dec << static_cast<uint32_t>(desc.Layout)
                  << ", fmt=" << static_cast<uint32_t>(orig_fmt)
                  << "->" << static_cast<uint32_t>(desc.Format)
                  << ") -> 0x" << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_res) return static_cast<intptr_t>(hr);
    XboxD3D12ResourceProxy* proxy =
        BuildResourceProxy(obj, pc_res, desc, orig_fmt,
                           gpu_upload_switched ? D3D12_HEAP_TYPE_GPU_UPLOAD : hp.Type,
                           pc_state, promoted_typeless,
                           static_cast<uint32_t>(orig_flags));
    *out = proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12Device::CreatePlacedResource. `pHeap` is a heap proxy from CreateHeap,
// and the resource is placed in the host heap at the offset the title names, so
// two resources placed at one offset really do share their bytes - which is what
// the console's transient resources are built on and what saves the memory.
//
// A placement the host refuses (a description the host heap cannot hold, an
// offset past the heap, an alignment the adapter does not accept) falls back to
// a committed resource of the title's own, so a title's mistake costs a fallback
// and not a lost resource. Both paths build the same guest proxy.
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreatePlacedResource(
    void* self, uintptr_t pHeap, uintptr_t heapOffset, uintptr_t pDesc,
    uintptr_t initialState, uintptr_t pClearVal, uintptr_t riid, uintptr_t ppvRes) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto* heap = reinterpret_cast<XboxD3D12HeapProxy*>(pHeap);
    auto** out = reinterpret_cast<void**>(ppvRes);
    if (out) *out = nullptr;
    if (!obj || !obj->pc_device || !heap || heap->lpVtbl != kXboxHeapProxyVtbl.data() || !pDesc ||
        !out) {
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    const D3D12_RESOURCE_DESC title_desc = *reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc);
    const uint32_t title_flags = static_cast<uint32_t>(title_desc.Flags);
    const DXGI_FORMAT title_format = title_desc.Format;
    D3D12_RESOURCE_STATES state = static_cast<D3D12_RESOURCE_STATES>(static_cast<uint32_t>(initialState));
    D3D12_RESOURCE_DESC desc = SanitizePlacedResourceDesc(
        title_desc, heap->desc.Properties.Type, &state);
    const D3D12_CLEAR_VALUE* clear_value = reinterpret_cast<const D3D12_CLEAR_VALUE*>(pClearVal);

    // The host's own alignment and footprint for this description: the plan below
    // is held to what the adapter says a placement of it costs, not to a constant.
    const D3D12_RESOURCE_ALLOCATION_INFO info =
        obj->pc_device->GetResourceAllocationInfo(0, 1, &desc);
    const uint64_t alignment = info.Alignment != 0 ? info.Alignment : 65536ull;
    const uint64_t placement_bytes = info.SizeInBytes != 0 ? info.SizeInBytes : desc.Width;

    bool record_placement = false;
    bool aliased = false;
    uint64_t aliased_bytes = 0;
    if (heap->pc_heap && placement_bytes != 0) {
        blackwall::gpu::HeapPlacementPlan plan;
        {
            std::lock_guard<std::mutex> lock(heap->placements_mutex);
            plan = blackwall::gpu::PlanHeapPlacement(heap->desc.SizeInBytes, alignment, heapOffset,
                                                     placement_bytes, heap->placements);
        }
        if (plan.outcome == blackwall::gpu::HeapPlacementOutcome::Placed ||
            plan.outcome == blackwall::gpu::HeapPlacementOutcome::Aliased) {
            ID3D12Resource* placed = nullptr;
            const HRESULT placed_hr = obj->pc_device->CreatePlacedResource(
                heap->pc_heap, heapOffset, &desc, state, clear_value, IID_PPV_ARGS(&placed));
            if (SUCCEEDED(placed_hr) && placed) {
                XboxD3D12ResourceProxy* proxy = BuildResourceProxy(
                    obj, placed, desc, title_format, heap->desc.Properties.Type, state, false,
                    title_flags);
                {
                    std::lock_guard<std::mutex> lock(heap->placements_mutex);
                    heap->placements.push_back(
                        blackwall::gpu::HeapPlacement{heapOffset, placement_bytes});
                }
                record_placement = true;
                aliased = plan.outcome == blackwall::gpu::HeapPlacementOutcome::Aliased;
                aliased_bytes = plan.aliased_bytes;
                g_placed_resource_count.fetch_add(1, std::memory_order_relaxed);
                if (aliased) {
                    g_aliased_placement_count.fetch_add(1, std::memory_order_relaxed);
                    g_aliased_bytes.fetch_add(aliased_bytes, std::memory_order_relaxed);
                }
                if (TraceEnabled()) {
                    std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreatePlacedResource(heap="
                              << heap << ", offset=0x" << std::hex << heapOffset << ", bytes=0x"
                              << placement_bytes << std::dec << ") -> S_OK ("
                              << blackwall::gpu::HeapPlacementOutcomeName(plan.outcome)
                              << ", aliased_bytes=" << aliased_bytes << ")\n";
                }
                *out = proxy;
                return 0;
            }
        }
    }

    // The placement was not one the host could make. The title still gets its
    // resource, on memory of its own, and the fallback is counted.
    g_placed_fallback_count.fetch_add(1, std::memory_order_relaxed);
    // The category restrictions describe the heap, not a committed resource.
    const uint32_t category_flags = D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES |
                                    D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES;
    const uintptr_t heap_flags = static_cast<uint32_t>(heap->desc.Flags) & ~category_flags;
    const intptr_t hr = ProxyCreateCommittedResource(
        self, reinterpret_cast<uintptr_t>(&heap->desc.Properties), heap_flags, pDesc, initialState,
        pClearVal, riid, ppvRes);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreatePlacedResource(heap=" << heap
                  << ", offset=0x" << std::hex << heapOffset << std::dec
                  << ") -> committed fallback 0x" << std::hex << static_cast<uint32_t>(hr)
                  << std::dec << " (recorded=" << (record_placement ? "yes" : "no") << ")\n";
    }
    return hr;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateFence(
    void* self, uintptr_t initialValue, uintptr_t flags, uintptr_t /*riid*/, uintptr_t ppFence) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppFence);
    if (!obj || !obj->pc_device || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    ID3D12Fence* pc_fence = nullptr;
    const HRESULT hr = obj->pc_device->CreateFence(
        initialValue, static_cast<D3D12_FENCE_FLAGS>(flags), IID_PPV_ARGS(&pc_fence));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateFence(init="
                  << initialValue << ", flags=0x" << std::hex << flags << ") -> 0x"
                  << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_fence) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12FenceProxy();
    proxy->lpVtbl = kXboxFenceProxyVtbl.data();
    proxy->pc_fence = pc_fence;
    *out = proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyGetDeviceRemovedReason(void* self, uintptr_t, uintptr_t, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj && obj->pc_device) return static_cast<intptr_t>(obj->pc_device->GetDeviceRemovedReason());
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyGetCopyableFootprints(
    void* self, uintptr_t pDesc, uintptr_t firstSub, uintptr_t numSub, uintptr_t baseOffset,
    uintptr_t pLayouts, uintptr_t pNumRows, uintptr_t pRowSizes, uintptr_t pTotalBytes) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (obj && obj->pc_device && pDesc) {
        obj->pc_device->GetCopyableFootprints(
            reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc),
            static_cast<UINT>(firstSub), static_cast<UINT>(numSub), baseOffset,
            reinterpret_cast<D3D12_PLACED_SUBRESOURCE_FOOTPRINT*>(pLayouts),
            reinterpret_cast<UINT*>(pNumRows),
            reinterpret_cast<UINT64*>(pRowSizes),
            reinterpret_cast<UINT64*>(pTotalBytes));
    }
#endif
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateQueryHeap(
    void* self, uintptr_t pDesc, uintptr_t /*riid*/, uintptr_t ppvHeap) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppvHeap);
    if (!obj || !obj->pc_device || !pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    ID3D12QueryHeap* pc_qh = nullptr;
    const HRESULT hr = obj->pc_device->CreateQueryHeap(
        reinterpret_cast<const D3D12_QUERY_HEAP_DESC*>(pDesc), IID_PPV_ARGS(&pc_qh));
    if (FAILED(hr) || !pc_qh) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12SimpleObjectProxy();
    proxy->lpVtbl = kXboxSimpleObjProxyVtbl.data();
    proxy->pc_obj = pc_qh;
    proxy->kind = "QueryHeap";
    *out = proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateCommandSignature(
    void* self, uintptr_t pDesc, uintptr_t pRootSig, uintptr_t /*riid*/, uintptr_t ppvSig) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppvSig);
    if (!obj || !obj->pc_device || !pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    ID3D12RootSignature* pc_rs = pRootSig
        ? reinterpret_cast<ID3D12RootSignature*>(reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pRootSig)->pc_obj)
        : nullptr;
    ID3D12CommandSignature* pc_sig = nullptr;
    const HRESULT hr = obj->pc_device->CreateCommandSignature(
        reinterpret_cast<const D3D12_COMMAND_SIGNATURE_DESC*>(pDesc), pc_rs, IID_PPV_ARGS(&pc_sig));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateCommandSignature() -> 0x"
                  << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_sig) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12SimpleObjectProxy();
    proxy->lpVtbl = kXboxSimpleObjProxyVtbl.data();
    proxy->pc_obj = pc_sig;
    proxy->kind = "CommandSignature";
    // The record's size and what it runs, for the indirect clamping.
    const auto* desc = reinterpret_cast<const D3D12_COMMAND_SIGNATURE_DESC*>(pDesc);
    if (desc && desc->ByteStride != 0 && desc->NumArgumentDescs > 0 && desc->pArgumentDescs) {
        proxy->indirect_stride = desc->ByteStride;
        proxy->indirect_kind = 1u;
        for (UINT i = 0; i < desc->NumArgumentDescs; ++i) {
            const auto type = desc->pArgumentDescs[i].Type;
            if (type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW ||
                type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) {
                proxy->indirect_kind = 0u;
                break;
            }
            if (type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) {
                proxy->indirect_kind = 2u;
            }
        }
        // The arguments themselves, in the order the signature names them, so
        // that the GPU clamping pass knows where a record's counts sit and what
        // the words around them are. A signature the proxy cannot keep whole -
        // more arguments than it has room for, or an argument kind the pass has no
        // rule for - records no arguments at all, so the command list reads it as
        // one the GPU pass does not serve and forwards the call exactly as the
        // title recorded it. The walk is never left half done, which is what keeps
        // a partial list from being clamped as if it were the whole signature.
        blackwall::gpu::IndirectArgumentDesc recorded_args
            [XboxD3D12SimpleObjectProxy::kMaxIndirectArgs]{};
        uint32_t recorded_count = 0;
        if (blackwall::indirect::gpu::RecordSignatureArguments(
                desc->pArgumentDescs, desc->NumArgumentDescs, recorded_args,
                XboxD3D12SimpleObjectProxy::kMaxIndirectArgs, &recorded_count)) {
            for (uint32_t i = 0; i < recorded_count; ++i) {
                proxy->indirect_arg_type[i] = static_cast<uint32_t>(recorded_args[i].type);
                proxy->indirect_arg_dwords[i] = recorded_args[i].constant_dwords;
            }
            proxy->indirect_arg_count = recorded_count;
        }
        proxy->has_indirect = true;
    }
    *out = proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// Provisional Xbox device slot 68 (+0x220), observed at 0x1405383b0 with a stack struct ptr; return value ignored.
intptr_t BLACKWALL_GDK_CALLBACK ProxySlot68XboxInfo(
    void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::vtable[68](a1=0x" << std::hex << a1
                  << ", a2=0x" << a2 << ", a3=0x" << a3 << std::dec << ") -> S_OK (provisional)\n";
    }
    return 0;
}

// Verified Xbox device slot 73 (+0x248) from 0x140094a4c..0x140094a88:
// CreateCommandListX(const D3D12XBOX_COMMAND_LIST_DESC* pDesc, ID3D12CommandAllocator* pAlloc,
//                    ID3D12PipelineState* pInitialState, REFIID riid, void** ppCommandList)
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateCommandListX(
    void* self, uintptr_t pDesc, uintptr_t pAlloc, uintptr_t pInitialState,
    uintptr_t /*riid*/, uintptr_t ppList) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppList);
    if (!obj || !obj->pc_device || !pDesc || !pAlloc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    const uint32_t type_raw = *reinterpret_cast<const uint32_t*>(pDesc);
    auto type = static_cast<D3D12_COMMAND_LIST_TYPE>(type_raw);
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        type != D3D12_COMMAND_LIST_TYPE_BUNDLE &&
        type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
        type != D3D12_COMMAND_LIST_TYPE_COPY) {
        type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    auto* alloc_proxy = reinterpret_cast<XboxD3D12CommandAllocatorProxy*>(pAlloc);
    ID3D12PipelineState* pc_pso = nullptr;
    if (pInitialState) {
        pc_pso = reinterpret_cast<ID3D12PipelineState*>(
            reinterpret_cast<XboxD3D12SimpleObjectProxy*>(pInitialState)->pc_obj);
    }
    ID3D12GraphicsCommandList* pc_list = nullptr;
    const HRESULT hr = obj->pc_device->CreateCommandList(
        0u, type, alloc_proxy->pc_alloc, pc_pso, IID_PPV_ARGS(&pc_list));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateCommandListX(type="
                  << type_raw << ") -> 0x" << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_list) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12GraphicsCommandListProxy();
    proxy->lpVtbl = (type_raw == 16u) ? kXboxDmaCmdListProxyVtbl.data()
                                      : (obj->sdk_version >= 0x20004u ? kXboxCmdListProxyVtblV4 : kXboxCmdListProxyVtbl).data();
    proxy->pc_list = pc_list;
    proxy->pc_device = obj->pc_device;
    proxy->owner_device_proxy = obj;
    // Stage CORE-E3: the console's own list entry point records into the same
    // device ring, under an id of its own.
    proxy->owner_tdr = &obj->tdr;
    proxy->command_list_id = obj->tdr.NewCommandListId();
    // Stage F78: the queue kind the list records into, for the PIX3 markers.
    if (type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        proxy->pix3_queue_kind = blackwall::gpu::passes::QueueKind::Compute;
    } else if (type == D3D12_COMMAND_LIST_TYPE_COPY) {
        proxy->pix3_queue_kind = blackwall::gpu::passes::QueueKind::Copy;
    } else if (type == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        proxy->pix3_queue_kind = blackwall::gpu::passes::QueueKind::Unknown;
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateCommandListX(type="
                  << type_raw << ") -> 0x0 (proxy=" << proxy << ", alloc=" << alloc_proxy << ")\n";
    }
    *out = proxy;
    return 0;
#else
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// Observed Xbox device slot 78 (+0x270) at 0x14052f501: SetFrameIntervalX(pOutput, intervalUs=0x411b, period=2, flags=0).
std::atomic<uint32_t> g_frame_interval_us{0};

intptr_t BLACKWALL_GDK_CALLBACK ProxySetFrameIntervalX(
    void* /*self*/, uintptr_t pOutput, uintptr_t intervalUs, uintptr_t period) {
    // The period is the allowed latency in intervals, not a rate divisor.
    const uint32_t interval_us = intervalUs <= 1000000 ? static_cast<uint32_t>(intervalUs) : 0;
    g_frame_interval_us.store(interval_us, std::memory_order_relaxed);
    // F21: the interval is the frame schedule, whether the display's vblank or the
    // runner's timer ends up holding the frame.
    PresentPacingSetInterval(interval_us, static_cast<uint32_t>(period));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::SetFrameIntervalX(out=0x" << std::hex << pOutput
                  << ", interval_us=" << std::dec << intervalUs << ", period=" << period << ") -> S_OK\n";
    }
    return 0;
}

// Observed Xbox device slot 79 (+0x278) at 0x14052f51e: ScheduleFrameEventX(eventType, offset, pEvent, flags).
intptr_t BLACKWALL_GDK_CALLBACK ProxyScheduleFrameEventX(
    void* /*self*/, uintptr_t eventType, uintptr_t offset, uintptr_t pEvent) {
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::ScheduleFrameEventX(type=" << eventType
                  << ", offset=" << offset << ", event=0x" << std::hex << pEvent << std::dec << ") -> S_OK\n";
    }
    return 0;
}

// Observed Xbox device slot 80 (+0x280) at 0x14008ced6:
//   WaitFrameEventX(eventType=0, timeoutMs=INFINITE, pEvent=NULL, flags=0, pToken=&out_u64)
std::atomic<uint64_t> g_frame_pipeline_token{1};

// Blocks until this frame's slot: one interval after the frame before it, held by
// the display's vblank when the swap chain's output answers one and by the
// runner's timer when it does not. The slot is the presenting thread's, so
// PresentX closes it rather than taking a second one.
void WaitForFrameOrigin() { PresentPacingWaitFrameOrigin(); }

intptr_t BLACKWALL_GDK_CALLBACK ProxyMakeResident(
    void* /*self*/, uintptr_t /*numObjects*/, uintptr_t /*ppObjects*/, uintptr_t /*a3*/) {
    return 0;  // S_OK (all guest/host resources stay resident in unified memory)
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyEvict(
    void* /*self*/, uintptr_t /*numObjects*/, uintptr_t /*ppObjects*/, uintptr_t /*a3*/) {
    return 0;  // S_OK
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyGetAdapterLuid(
    void* arg0, uintptr_t arg1, uintptr_t /*a2*/, uintptr_t /*a3*/) {
#if defined(_WIN32)
    XboxD3D12DeviceProxy* obj = nullptr;
    uintptr_t sret_ptr = 0;
    if (arg0 && *reinterpret_cast<const void* const*>(arg0) == kXboxDeviceProxyVtbl.data()) {
        obj = static_cast<XboxD3D12DeviceProxy*>(arg0);
        sret_ptr = arg1;
    } else if (arg1 && *reinterpret_cast<const void* const*>(arg1) == kXboxDeviceProxyVtbl.data()) {
        obj = reinterpret_cast<XboxD3D12DeviceProxy*>(arg1);
        sret_ptr = reinterpret_cast<uintptr_t>(arg0);
    }
    if (obj && obj->pc_device && sret_ptr) {
        *reinterpret_cast<LUID*>(sret_ptr) = obj->pc_device->GetAdapterLuid();
    }
    return static_cast<intptr_t>(sret_ptr);
#else
    return static_cast<intptr_t>(arg1);
#endif
}

// A shared front end for both the device's own CreatePipelineLibrary slot and the
// handle-based entry point: one place creates the host library, wraps it, and
// decides when a blob has to be refused. A blob the driver will not take (another
// driver version, another adapter, a truncated or corrupt file) is replaced by an
// empty library rather than failing the call, so a title's boot is never stopped
// by a cache file its driver no longer understands.
#if defined(_WIN32)
HRESULT CreateHostPipelineLibrary(ID3D12Device* native_device, std::vector<uint8_t>& blob,
                                  ID3D12PipelineLibrary** out_library, bool* out_rebuilt) {
    if (out_rebuilt) *out_rebuilt = false;
    if (!native_device || !out_library) return E_INVALIDARG;
    *out_library = nullptr;
    ID3D12Device1* device1 = nullptr;
    if (FAILED(native_device->QueryInterface(IID_PPV_ARGS(&device1))) || !device1) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    ID3D12PipelineLibrary* library = nullptr;
    HRESULT hr = device1->CreatePipelineLibrary(
        blob.empty() ? nullptr : blob.data(), static_cast<SIZE_T>(blob.size()),
        __uuidof(ID3D12PipelineLibrary), reinterpret_cast<void**>(&library));
    if (FAILED(hr) && !blob.empty()) {
        // A blob the driver will not take is not fatal: the device rebuilds its
        // cache from empty and the run carries on. This is the documented
        // fallback for D3D12_ERROR_DRIVER_VERSION_MISMATCH and
        // D3D12_ERROR_ADAPTER_NOT_FOUND, and it covers a corrupt file the same way
        // rather than turning a stale cache into a failed boot.
        if (TraceEnabled()) {
            std::cerr << "[Blackwall][d3d12_xs] CreatePipelineLibrary(blob=" << blob.size()
                      << " bytes) -> 0x" << std::hex << static_cast<uint32_t>(hr) << std::dec
                      << ", rebuilding an empty library\n";
        }
        library = nullptr;
        // The refused bytes are released with the vector, because the library
        // this makes holds no pointer to them.
        blob.clear();
        blob.shrink_to_fit();
        hr = device1->CreatePipelineLibrary(nullptr, 0, __uuidof(ID3D12PipelineLibrary),
                                            reinterpret_cast<void**>(&library));
        if (SUCCEEDED(hr) && out_rebuilt) *out_rebuilt = true;
    }
    device1->Release();
    if (FAILED(hr) || !library) return hr;
    *out_library = library;
    return S_OK;
}

// Takes the bytes the host library was made from, which have to outlive it.
XboxD3D12PipelineLibraryProxy* WrapHostPipelineLibrary(ID3D12PipelineLibrary* library,
                                                       ID3D12Device* native_device,
                                                       std::vector<uint8_t>&& blob) {
    if (!library) return nullptr;
    auto* proxy = new XboxD3D12PipelineLibraryProxy();
    proxy->lpVtbl = kXboxPipelineLibraryVtbl.data();
    proxy->native = library;
    proxy->device = native_device;
    proxy->blob = std::move(blob);
    if (native_device) native_device->AddRef();
    return proxy;
}
#endif

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreatePipelineLibrary(
    void* self, uintptr_t pLibraryBlob, uintptr_t BlobLength, uintptr_t ppLibrary) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppLibrary);
    if (!obj || !obj->pc_device || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    // An untrusted length is refused before any memory is named by it: a blob of
    // no bytes means an empty library, a blob with no pointer is refused, and one
    // past the cache's ceiling never reaches the driver.
    if (BlobLength != 0 && (!pLibraryBlob || BlobLength > kPsoCacheMaxBlobBytes)) {
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    // The bytes are copied into the library object's own storage before the host
    // is given them, because the host keeps the memory rather than copying it.
    std::vector<uint8_t> blob;
    if (BlobLength != 0) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(pLibraryBlob);
        blob.assign(bytes, bytes + BlobLength);
    }
    ID3D12PipelineLibrary* library = nullptr;
    const HRESULT hr = CreateHostPipelineLibrary(obj->pc_device, blob, &library, nullptr);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreatePipelineLibrary(blob="
                  << BlobLength << ") -> 0x" << std::hex << static_cast<uint32_t>(hr)
                  << std::dec << "\n";
    }
    if (FAILED(hr) || !library) return static_cast<intptr_t>(hr);
    *out = WrapHostPipelineLibrary(library, obj->pc_device, std::move(blob));
    return 0;
#else
    (void)self;
    (void)pLibraryBlob;
    (void)BlobLength;
    (void)ppLibrary;
    return static_cast<intptr_t>(static_cast<int32_t>(0x887A0004u));  // DXGI_ERROR_UNSUPPORTED
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateReservedResource(
    void* self, uintptr_t pDesc, uintptr_t initialState, uintptr_t pClearVal,
    uintptr_t /*riid*/, uintptr_t ppResource) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppResource);
    if (!obj || !obj->pc_device || !pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    D3D12_RESOURCE_DESC desc = *reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc);
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<uint32_t>(desc.Flags) & 0x3Fu);
    // A reserved texture's contents arrive through tile copies, so the host takes
    // it with the 64 KB swizzle undefined; the console's own layout has no host
    // equivalent to hand it. A buffer keeps the row-major layout it was given.
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    }
    ID3D12Resource* pc_res = nullptr;
    const HRESULT hr = obj->pc_device->CreateReservedResource(
        &desc, static_cast<D3D12_RESOURCE_STATES>(initialState),
        reinterpret_cast<const D3D12_CLEAR_VALUE*>(pClearVal),
        IID_PPV_ARGS(&pc_res));
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::CreateReservedResource(w="
                  << desc.Width << ", h=" << desc.Height << ", mips=" << desc.MipLevels
                  << ", fmt=" << static_cast<uint32_t>(desc.Format)
                  << ", flags=0x" << std::hex << static_cast<uint32_t>(desc.Flags)
                  << ", state=0x" << static_cast<uint32_t>(initialState) << ") -> 0x"
                  << static_cast<uint32_t>(hr) << std::dec << "\n";
    }
    if (FAILED(hr) || !pc_res) return static_cast<intptr_t>(hr);
    // A reserved resource is the title's own object, with a tile mapping that is
    // tracked, so the tiles it backs are known before the host is asked to map
    // one it does not have.
    auto* proxy = new XboxD3D12ResourceProxy();
    proxy->lpVtbl = kXboxResourceProxyVtbl.data();
    proxy->device = obj;
    obj->ref_count.fetch_add(1, std::memory_order_relaxed);
    proxy->pc_res = pc_res;
    proxy->tracked_state.store(static_cast<uint32_t>(initialState), std::memory_order_relaxed);
    proxy->guest_format = desc.Format;
    // A reserved resource is backed by tiles from a heap the CPU cannot map.
    proxy->cpu_mappable = false;
    AttachTiledResource(proxy);
    *out = proxy;
    return 0;
#else
    (void)self; (void)pDesc; (void)initialState; (void)pClearVal; (void)ppResource;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxySetStablePowerState(
    void* /*self*/, uintptr_t /*enable*/, uintptr_t /*a2*/, uintptr_t /*a3*/) {
    return 0;  // S_OK
}

intptr_t BLACKWALL_GDK_CALLBACK ProxySetResidencyPriority(
    void* /*self*/, uintptr_t /*numObjects*/, uintptr_t /*ppObjects*/, uintptr_t /*pPriorities*/) {
    return 0;  // S_OK
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyWaitFrameEventX(
    void* /*self*/, uintptr_t eventType, uintptr_t timeoutMs, uintptr_t pEvent,
    uintptr_t flags, uintptr_t pToken) {
    if (eventType == 0) WaitForFrameOrigin();
    uint64_t tok = g_frame_pipeline_token.fetch_add(1, std::memory_order_relaxed);
    if (pToken) {
        *reinterpret_cast<uint64_t*>(pToken) = tok;
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::WaitFrameEventX(type=" << eventType
                  << ", timeout=0x" << std::hex << timeoutMs << ", event=0x" << pEvent
                  << ", flags=0x" << flags << std::dec << ") -> S_OK (tok=" << tok << ")\n";
    }
    return 0;
}

// ---------------------------------------------------------------------------
// F28: the device COM slots past the shared prefix that commercial Gen9 titles
// reach. Every host interface is asked for by name at the call, so a host that
// does not expose it answers E_NOTIMPL instead of forwarding to a null pointer.
// ---------------------------------------------------------------------------
#if defined(_WIN32)
template <typename T>
T* HostDeviceInterface(ID3D12Device* device) {
    if (!device) return nullptr;
    T* out = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(T), reinterpret_cast<void**>(&out)))) return nullptr;
    return out;
}

D3D12_RESOURCE_DESC ResourceDescFromDesc1(const D3D12_RESOURCE_DESC1& src) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = src.Dimension;
    desc.Alignment = src.Alignment;
    desc.Width = src.Width;
    desc.Height = src.Height;
    desc.DepthOrArraySize = src.DepthOrArraySize;
    desc.MipLevels = src.MipLevels;
    desc.Format = src.Format;
    desc.SampleDesc = src.SampleDesc;
    desc.Layout = src.Layout;
    desc.Flags = src.Flags;
    return desc;
}

// The console's flags and heap type, mapped to what the host accepts. The same
// rules the committed-resource path applies, kept in one place so a resource
// created through a versioned slot is the same object as one created through
// the base slot.
void SanitizeCommittedResourceRequest(D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS* heap_flags,
                                      D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES* state) {
    if (heap->Type == D3D12_HEAP_TYPE_CUSTOM) {
        heap->Type = (heap->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE)
                         ? D3D12_HEAP_TYPE_UPLOAD
                         : (heap->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK
                                ? D3D12_HEAP_TYPE_READBACK
                                : D3D12_HEAP_TYPE_DEFAULT);
        heap->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        heap->MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    }
    desc->Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<uint32_t>(desc->Flags) & 0x3Fu);
    if (heap->Type == D3D12_HEAP_TYPE_UPLOAD || heap->Type == D3D12_HEAP_TYPE_READBACK) {
        desc->Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<uint32_t>(desc->Flags) & ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                  D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    }
    if ((static_cast<uint32_t>(desc->Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0u) {
        desc->Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<uint32_t>(desc->Flags) & ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    }
    *state = SanitizePcResourceState(*state, desc->Dimension);
    if (heap->Type == D3D12_HEAP_TYPE_UPLOAD) {
        *state = D3D12_RESOURCE_STATE_GENERIC_READ;
    } else if (heap->Type == D3D12_HEAP_TYPE_READBACK) {
        *state = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    *heap_flags = static_cast<D3D12_HEAP_FLAGS>(static_cast<uint32_t>(*heap_flags) & 0x3FFFu);
}

ID3D12ProtectedResourceSession* HostProtectedSession(uintptr_t session) {
    if (session == 0) return nullptr;
    auto* proxy = reinterpret_cast<XboxD3D12SimpleObjectProxy*>(session);
    if (proxy->lpVtbl == kXboxSimpleObjProxyVtbl.data()) {
        return reinterpret_cast<ID3D12ProtectedResourceSession*>(proxy->pc_obj);
    }
    return reinterpret_cast<ID3D12ProtectedResourceSession*>(session);
}
#endif

// ID3D12Device::GetResourceTiling. The tile count, the packed-mip description
// and the subresource tilings are the host's answer for the resource behind the
// proxy, because the proxy is the host resource.
intptr_t BLACKWALL_GDK_CALLBACK ProxyGetResourceTiling(
    void* self, uintptr_t pResource, uintptr_t pTotalTileCount, uintptr_t pPackedMipInfo,
    uintptr_t pTileShape, uintptr_t pNumSubresourceTilings, uintptr_t firstSubresourceTilingToGet,
    uintptr_t pSubresourceTilings, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (!obj || !obj->pc_device || !pResource) return static_cast<intptr_t>(E_INVALIDARG);
    auto* res = reinterpret_cast<XboxD3D12ResourceProxy*>(pResource);
    if (!res->pc_res) return static_cast<intptr_t>(E_INVALIDARG);
    obj->pc_device->GetResourceTiling(
        res->pc_res, reinterpret_cast<UINT*>(pTotalTileCount),
        reinterpret_cast<D3D12_PACKED_MIP_INFO*>(pPackedMipInfo),
        reinterpret_cast<D3D12_TILE_SHAPE*>(pTileShape),
        reinterpret_cast<UINT*>(pNumSubresourceTilings),
        static_cast<UINT>(firstSubresourceTilingToGet),
        reinterpret_cast<D3D12_SUBRESOURCE_TILING*>(pSubresourceTilings));
    return 0;
#else
    (void)self; (void)pResource; (void)pTotalTileCount; (void)pPackedMipInfo;
    (void)pTileShape; (void)pNumSubresourceTilings;
    (void)firstSubresourceTilingToGet; (void)pSubresourceTilings;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12Device2::CreatePipelineState. The console hands the tagged stream the
// API defines (Mesh, amplification and DXIL library subobjects included); the
// host device is given the same stream and the state it builds is wrapped in the
// same proxy the graphics and compute paths use. The stream's shader blobs are
// forwarded as the title recorded them: lifting a stream's stages is the mesh
// and library path's own work, not this slot's.
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreatePipelineState(
    void* self, uintptr_t pDesc, uintptr_t riid, uintptr_t ppPso) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppPso);
    if (!obj || !obj->pc_device || !pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    auto* desc = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_DESC*>(pDesc);
    if (desc->pPipelineStateSubobjectStream == nullptr || desc->SizeInBytes == 0) {
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    auto* device2 = HostDeviceInterface<ID3D12Device2>(obj->pc_device);
    if (!device2) return static_cast<intptr_t>(E_NOTIMPL);
    ID3D12PipelineState* pc_pso = nullptr;
    const IID& iid = riid ? *reinterpret_cast<const IID*>(riid) : __uuidof(ID3D12PipelineState);
    const HRESULT hr = device2->CreatePipelineState(desc, iid, reinterpret_cast<void**>(&pc_pso));
    device2->Release();
    if (FAILED(hr) || !pc_pso) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12SimpleObjectProxy();
    proxy->lpVtbl = kXboxSimpleObjProxyVtbl.data();
    proxy->pc_obj = pc_pso;
    proxy->kind = "PipelineState";
    proxy->owner_device_handle = obj->owner_device_handle;
    *out = proxy;
    return 0;
#else
    (void)self; (void)pDesc; (void)riid; (void)ppPso;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12Device4::CreateCommittedResource1.
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateCommittedResource1(
    void* self, uintptr_t pHeapProps, uintptr_t heapFlags, uintptr_t pDesc, uintptr_t initialState,
    uintptr_t pClearVal, uintptr_t pSession, uintptr_t riid, uintptr_t ppvRes) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppvRes);
    if (!obj || !obj->pc_device || !pHeapProps || !pDesc || !out) {
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    *out = nullptr;
    auto* device4 = HostDeviceInterface<ID3D12Device4>(obj->pc_device);
    if (!device4) return static_cast<intptr_t>(E_NOTIMPL);
    D3D12_HEAP_PROPERTIES heap = *reinterpret_cast<const D3D12_HEAP_PROPERTIES*>(pHeapProps);
    D3D12_HEAP_FLAGS flags = static_cast<D3D12_HEAP_FLAGS>(static_cast<uint32_t>(heapFlags));
    const D3D12_RESOURCE_DESC title_desc = *reinterpret_cast<const D3D12_RESOURCE_DESC*>(pDesc);
    D3D12_RESOURCE_DESC desc = title_desc;
    D3D12_RESOURCE_STATES state = static_cast<D3D12_RESOURCE_STATES>(static_cast<uint32_t>(initialState));
    SanitizeCommittedResourceRequest(&heap, &flags, &desc, &state);
    // F63: the same GPU_UPLOAD switch the committed path makes, with the same
    // fallback to the heap the request named when the host refuses.
    bool gpu_upload_switched = false;
    const D3D12_HEAP_PROPERTIES create_heap =
        BufferCreationHeap(obj->pc_device, heap, desc, gpu_upload_switched);
    ID3D12Resource* pc_res = nullptr;
    const IID& iid = riid ? *reinterpret_cast<const IID*>(riid) : __uuidof(ID3D12Resource);
    HRESULT hr = device4->CreateCommittedResource1(
        &create_heap, flags, &desc, state, reinterpret_cast<const D3D12_CLEAR_VALUE*>(pClearVal),
        HostProtectedSession(pSession), iid, reinterpret_cast<void**>(&pc_res));
    if (gpu_upload_switched) {
        if (FAILED(hr)) {
            g_gpu_upload_fallbacks.fetch_add(1, std::memory_order_relaxed);
            gpu_upload_switched = false;
            hr = device4->CreateCommittedResource1(
                &heap, flags, &desc, state,
                reinterpret_cast<const D3D12_CLEAR_VALUE*>(pClearVal),
                HostProtectedSession(pSession), iid, reinterpret_cast<void**>(&pc_res));
        } else {
            g_gpu_upload_buffers.fetch_add(1, std::memory_order_relaxed);
        }
    }
    device4->Release();
    if (FAILED(hr) || !pc_res) return static_cast<intptr_t>(hr);
    *out = BuildResourceProxy(obj, pc_res, desc, title_desc.Format,
                              gpu_upload_switched ? D3D12_HEAP_TYPE_GPU_UPLOAD : heap.Type,
                              state, false,
                              static_cast<uint32_t>(title_desc.Flags));
    return 0;
#else
    (void)self; (void)pHeapProps; (void)heapFlags; (void)pDesc; (void)initialState; (void)pClearVal;
    (void)pSession; (void)riid; (void)ppvRes;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12Device8::CreateCommittedResource2. The description is a DESC1, whose
// extra fields (the sampler feedback mip region and the layout) the host takes
// as they are.
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateCommittedResource2(
    void* self, uintptr_t pHeapProps, uintptr_t heapFlags, uintptr_t pDesc, uintptr_t initialState,
    uintptr_t pClearVal, uintptr_t pSession, uintptr_t riid, uintptr_t ppvRes) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppvRes);
    if (!obj || !obj->pc_device || !pHeapProps || !pDesc || !out) {
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    *out = nullptr;
    auto* device8 = HostDeviceInterface<ID3D12Device8>(obj->pc_device);
    if (!device8) return static_cast<intptr_t>(E_NOTIMPL);
    D3D12_HEAP_PROPERTIES heap = *reinterpret_cast<const D3D12_HEAP_PROPERTIES*>(pHeapProps);
    D3D12_HEAP_FLAGS flags = static_cast<D3D12_HEAP_FLAGS>(static_cast<uint32_t>(heapFlags));
    D3D12_RESOURCE_DESC1 title_desc = *reinterpret_cast<const D3D12_RESOURCE_DESC1*>(pDesc);
    const DXGI_FORMAT title_format = title_desc.Format;
    D3D12_RESOURCE_DESC desc = ResourceDescFromDesc1(title_desc);
    D3D12_RESOURCE_STATES state = static_cast<D3D12_RESOURCE_STATES>(static_cast<uint32_t>(initialState));
    SanitizeCommittedResourceRequest(&heap, &flags, &desc, &state);
    title_desc.Flags = desc.Flags;
    // F63: the same GPU_UPLOAD switch the committed path makes, with the same
    // fallback to the heap the request named when the host refuses.
    bool gpu_upload_switched = false;
    const D3D12_HEAP_PROPERTIES create_heap =
        BufferCreationHeap(obj->pc_device, heap, desc, gpu_upload_switched);
    ID3D12Resource* pc_res = nullptr;
    const IID& iid = riid ? *reinterpret_cast<const IID*>(riid) : __uuidof(ID3D12Resource);
    HRESULT hr = device8->CreateCommittedResource2(
        &create_heap, flags, &title_desc, state, reinterpret_cast<const D3D12_CLEAR_VALUE*>(pClearVal),
        HostProtectedSession(pSession), iid, reinterpret_cast<void**>(&pc_res));
    if (gpu_upload_switched) {
        if (FAILED(hr)) {
            g_gpu_upload_fallbacks.fetch_add(1, std::memory_order_relaxed);
            gpu_upload_switched = false;
            hr = device8->CreateCommittedResource2(
                &heap, flags, &title_desc, state,
                reinterpret_cast<const D3D12_CLEAR_VALUE*>(pClearVal),
                HostProtectedSession(pSession), iid, reinterpret_cast<void**>(&pc_res));
        } else {
            g_gpu_upload_buffers.fetch_add(1, std::memory_order_relaxed);
        }
    }
    device8->Release();
    if (FAILED(hr) || !pc_res) return static_cast<intptr_t>(hr);
    *out = BuildResourceProxy(obj, pc_res, desc, title_format,
                              gpu_upload_switched ? D3D12_HEAP_TYPE_GPU_UPLOAD : heap.Type,
                              state, false,
                              static_cast<uint32_t>(desc.Flags));
    return 0;
#else
    (void)self; (void)pHeapProps; (void)heapFlags; (void)pDesc; (void)initialState; (void)pClearVal;
    (void)pSession; (void)riid; (void)ppvRes;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12Device8::CreatePlacedResource1 and ID3D12Device10::CreatePlacedResource2.
// The heap is a console heap proxy, and the placement uses the same sanitised
// description the base slot builds.
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreatePlacedResource1(
    void* self, uintptr_t pHeap, uintptr_t heapOffset, uintptr_t pDesc, uintptr_t initialState,
    uintptr_t pClearVal, uintptr_t riid, uintptr_t ppvRes) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppvRes);
    auto* heap = reinterpret_cast<XboxD3D12HeapProxy*>(pHeap);
    if (!obj || !obj->pc_device || !heap || !heap->pc_heap || !pDesc || !out) {
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    *out = nullptr;
    auto* device8 = HostDeviceInterface<ID3D12Device8>(obj->pc_device);
    if (!device8) return static_cast<intptr_t>(E_NOTIMPL);
    const D3D12_RESOURCE_DESC1 title_desc = *reinterpret_cast<const D3D12_RESOURCE_DESC1*>(pDesc);
    D3D12_RESOURCE_DESC desc = ResourceDescFromDesc1(title_desc);
    const DXGI_FORMAT title_format = title_desc.Format;
    D3D12_RESOURCE_STATES state = static_cast<D3D12_RESOURCE_STATES>(static_cast<uint32_t>(initialState));
    D3D12_HEAP_PROPERTIES heap_props = heap->desc.Properties;
    D3D12_HEAP_FLAGS heap_flags = heap->desc.Flags;
    SanitizeCommittedResourceRequest(&heap_props, &heap_flags, &desc, &state);
    ID3D12Resource* pc_res = nullptr;
    const IID& iid = riid ? *reinterpret_cast<const IID*>(riid) : __uuidof(ID3D12Resource);
    const HRESULT hr = device8->CreatePlacedResource1(
        heap->pc_heap, static_cast<UINT64>(heapOffset), &title_desc, state,
        reinterpret_cast<const D3D12_CLEAR_VALUE*>(pClearVal), iid,
        reinterpret_cast<void**>(&pc_res));
    device8->Release();
    if (FAILED(hr) || !pc_res) return static_cast<intptr_t>(hr);
    *out = BuildResourceProxy(obj, pc_res, desc, title_format, heap_props.Type, state, false,
                              static_cast<uint32_t>(desc.Flags));
    return 0;
#else
    (void)self; (void)pHeap; (void)heapOffset; (void)pDesc; (void)initialState; (void)pClearVal;
    (void)riid; (void)ppvRes;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyCreatePlacedResource2(
    void* self, uintptr_t pHeap, uintptr_t heapOffset, uintptr_t pDesc, uintptr_t layout,
    uintptr_t pClearVal, uintptr_t numCastableFormats, uintptr_t pCastableFormats,
    uintptr_t riid, uintptr_t ppvRes) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppvRes);
    auto* heap = reinterpret_cast<XboxD3D12HeapProxy*>(pHeap);
    if (!obj || !obj->pc_device || !heap || !heap->pc_heap || !pDesc || !out) {
        return static_cast<intptr_t>(E_INVALIDARG);
    }
    *out = nullptr;
    auto* device10 = HostDeviceInterface<ID3D12Device10>(obj->pc_device);
    if (!device10) return static_cast<intptr_t>(E_NOTIMPL);
    const D3D12_RESOURCE_DESC1 title_desc = *reinterpret_cast<const D3D12_RESOURCE_DESC1*>(pDesc);
    D3D12_RESOURCE_DESC desc = ResourceDescFromDesc1(title_desc);
    const DXGI_FORMAT title_format = title_desc.Format;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    D3D12_HEAP_PROPERTIES heap_props = heap->desc.Properties;
    D3D12_HEAP_FLAGS heap_flags = heap->desc.Flags;
    SanitizeCommittedResourceRequest(&heap_props, &heap_flags, &desc, &state);
    ID3D12Resource* pc_res = nullptr;
    const IID& iid = riid ? *reinterpret_cast<const IID*>(riid) : __uuidof(ID3D12Resource);
    const HRESULT hr = device10->CreatePlacedResource2(
        heap->pc_heap, static_cast<UINT64>(heapOffset), &title_desc,
        static_cast<D3D12_BARRIER_LAYOUT>(layout),
        reinterpret_cast<const D3D12_CLEAR_VALUE*>(pClearVal),
        static_cast<UINT32>(numCastableFormats),
        reinterpret_cast<const DXGI_FORMAT*>(pCastableFormats), iid,
        reinterpret_cast<void**>(&pc_res));
    device10->Release();
    if (FAILED(hr) || !pc_res) return static_cast<intptr_t>(hr);
    *out = BuildResourceProxy(obj, pc_res, desc, title_format, heap_props.Type, state, false,
                              static_cast<uint32_t>(desc.Flags));
    return 0;
#else
    (void)self; (void)pHeap; (void)heapOffset; (void)pDesc; (void)layout; (void)pClearVal;
    (void)numCastableFormats; (void)pCastableFormats; (void)riid; (void)ppvRes;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12Device8::GetResourceAllocationInfo2. The struct is returned by value,
// so the hidden return pointer is the first argument the host passes and `self`
// is the second, exactly as a member function's own ABI arranges it.
D3D12_RESOURCE_ALLOCATION_INFO BLACKWALL_GDK_CALLBACK ProxyGetResourceAllocationInfo2(
    void* self, uintptr_t visibleMask, uintptr_t numResourceDescs, uintptr_t pResourceDescs,
    uintptr_t pResourceAllocationInfo1) {
    D3D12_RESOURCE_ALLOCATION_INFO info{};
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto* device8 = HostDeviceInterface<ID3D12Device8>(obj ? obj->pc_device : nullptr);
    if (device8) {
        info = device8->GetResourceAllocationInfo2(
            static_cast<UINT>(visibleMask), static_cast<UINT>(numResourceDescs),
            reinterpret_cast<const D3D12_RESOURCE_DESC1*>(pResourceDescs),
            reinterpret_cast<D3D12_RESOURCE_ALLOCATION_INFO1*>(pResourceAllocationInfo1));
        device8->Release();
    }
#else
    (void)self; (void)visibleMask; (void)numResourceDescs; (void)pResourceDescs;
    (void)pResourceAllocationInfo1;
#endif
    return info;
}

// ID3D12Device5::CreateStateObject.
intptr_t BLACKWALL_GDK_CALLBACK ProxyCreateStateObject(
    void* self, uintptr_t pDesc, uintptr_t riid, uintptr_t ppvState) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    auto** out = reinterpret_cast<void**>(ppvState);
    if (!obj || !obj->pc_device || !pDesc || !out) return static_cast<intptr_t>(E_INVALIDARG);
    *out = nullptr;
    auto* device5 = HostDeviceInterface<ID3D12Device5>(obj->pc_device);
    if (!device5) return static_cast<intptr_t>(E_NOTIMPL);
    ID3D12StateObject* state = nullptr;
    const IID& iid = riid ? *reinterpret_cast<const IID*>(riid) : __uuidof(ID3D12StateObject);
    const HRESULT hr = device5->CreateStateObject(
        reinterpret_cast<const D3D12_STATE_OBJECT_DESC*>(pDesc), iid,
        reinterpret_cast<void**>(&state));
    device5->Release();
    if (FAILED(hr) || !state) return static_cast<intptr_t>(hr);
    auto* proxy = new XboxD3D12SimpleObjectProxy();
    proxy->lpVtbl = kXboxSimpleObjProxyVtbl.data();
    proxy->pc_obj = state;
    proxy->kind = "StateObject";
    *out = proxy;
    return 0;
#else
    (void)self; (void)pDesc; (void)riid; (void)ppvState;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// ID3D12Device5::GetRaytracingAccelerationStructurePrebuildInfo.
intptr_t BLACKWALL_GDK_CALLBACK ProxyGetRaytracingAccelerationStructurePrebuildInfo(
    void* self, uintptr_t pInputs, uintptr_t pInfo, uintptr_t) {
#if defined(_WIN32)
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (!obj || !obj->pc_device || !pInputs || !pInfo) return static_cast<intptr_t>(E_INVALIDARG);
    auto* device5 = HostDeviceInterface<ID3D12Device5>(obj->pc_device);
    if (!device5) return static_cast<intptr_t>(E_NOTIMPL);
    device5->GetRaytracingAccelerationStructurePrebuildInfo(
        reinterpret_cast<const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS*>(pInputs),
        reinterpret_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO*>(pInfo));
    device5->Release();
    return 0;
#else
    (void)self; (void)pInputs; (void)pInfo;
    return static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
#endif
}

// The console's device SuspendX/ResumeX. Suspending a device holds the frame
// schedule shut - a present while suspended is refused, which is what the
// exported entry points already do - and resuming opens it again.
intptr_t BLACKWALL_GDK_CALLBACK ProxySuspendX(
    void* self, uintptr_t flags, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (!obj) return static_cast<intptr_t>(E_INVALIDARG);
    obj->suspended.store(true, std::memory_order_relaxed);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::SuspendX(flags=0x" << std::hex << flags
                  << std::dec << ") -> S_OK\n";
    }
    return 0;
}

intptr_t BLACKWALL_GDK_CALLBACK ProxyResumeX(void* self, uintptr_t, uintptr_t, uintptr_t) {
    auto* obj = static_cast<XboxD3D12DeviceProxy*>(self);
    if (!obj) return static_cast<intptr_t>(E_INVALIDARG);
    obj->suspended.store(false, std::memory_order_relaxed);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] XboxID3D12Device::ResumeX() -> S_OK\n";
    }
    return 0;
}

std::array<ComVtableFn, 128> BuildXboxDeviceProxyVtable() {
    auto vtbl = MakeProxyVtable(std::make_index_sequence<125>{});
    vtbl[6] = &ProxySetName;                                                           // +0x30
    vtbl[7] = &ProxyGetNodeCount;                                                      // +0x38
    vtbl[8] = &ProxyCreateCommandQueue;                                                // +0x40
    vtbl[9] = &ProxyCreateCommandAllocator;                                            // +0x48
    vtbl[10] = &ProxyCreateGraphicsPipelineState;                                      // +0x50
    vtbl[11] = &ProxyCreateComputePipelineState;                                       // +0x58
    vtbl[12] = reinterpret_cast<ComVtableFn>(&ProxyCreateCommandList);                 // +0x60
    vtbl[13] = &ProxyCheckFeatureSupport;                                              // +0x68
    vtbl[14] = &ProxyCreateDescriptorHeap;                                             // +0x70
    vtbl[15] = &ProxyGetDescriptorHandleIncrementSize;                                 // +0x78
    vtbl[16] = reinterpret_cast<ComVtableFn>(&ProxyCreateRootSignature);               // +0x80
    vtbl[17] = &ProxyCreateConstantBufferView;                                         // +0x88
    vtbl[18] = &ProxyCreateShaderResourceView;                                         // +0x90
    vtbl[19] = reinterpret_cast<ComVtableFn>(&ProxyCreateUnorderedAccessView);         // +0x98
    vtbl[20] = &ProxyCreateRenderTargetView;                                           // +0xa0
    vtbl[21] = &ProxyCreateDepthStencilView;                                           // +0xa8
    vtbl[22] = &ProxyCreateSampler;                                                    // +0xb0
    vtbl[23] = reinterpret_cast<ComVtableFn>(&ProxyCopyDescriptors);                   // +0xb8
    vtbl[24] = reinterpret_cast<ComVtableFn>(&ProxyCopyDescriptorsSimple);             // +0xc0
    vtbl[25] = reinterpret_cast<ComVtableFn>(&ProxyGetResourceAllocationInfo);         // +0xc8
    vtbl[26] = &ProxyGetCustomHeapProperties;                                          // +0xd0
    vtbl[27] = reinterpret_cast<ComVtableFn>(&ProxyCreateCommittedResource);           // +0xd8
    vtbl[28] = &ProxyCreateHeap;                                                       // +0xe0
    vtbl[29] = reinterpret_cast<ComVtableFn>(&ProxyCreatePlacedResource);              // +0xe8
    vtbl[30] = reinterpret_cast<ComVtableFn>(&ProxyCreateReservedResource);            // +0xf0
    vtbl[34] = &ProxyMakeResident;                                                     // +0x110
    vtbl[35] = &ProxyEvict;                                                            // +0x118
    vtbl[36] = reinterpret_cast<ComVtableFn>(&ProxyCreateFence);                       // +0x120
    vtbl[37] = &ProxyGetDeviceRemovedReason;                                           // +0x128
    vtbl[38] = reinterpret_cast<ComVtableFn>(&ProxyGetCopyableFootprints);             // +0x130
    vtbl[39] = &ProxyCreateQueryHeap;                                                  // +0x138
    vtbl[40] = &ProxySetStablePowerState;                                              // +0x140
    vtbl[41] = reinterpret_cast<ComVtableFn>(&ProxyCreateCommandSignature);            // +0x148
    vtbl[43] = &ProxyGetAdapterLuid;                                                   // +0x158
    vtbl[44] = reinterpret_cast<ComVtableFn>(&ProxyCreatePipelineLibrary);             // +0x160
    vtbl[45] = &ProxySetResidencyPriority;                                             // +0x168
    vtbl[42] = reinterpret_cast<ComVtableFn>(&ProxyGetResourceTiling);                 // +0x150
    vtbl[47] = reinterpret_cast<ComVtableFn>(&ProxyCreatePipelineState);               // +0x178
    vtbl[48] = &ProxyCreateCommandQueueX;                                              // +0x180
    vtbl[68] = &ProxySlot68XboxInfo;                                                   // +0x220
    vtbl[69] = &ProxySlot69XboxSetting;                                                // +0x228
    vtbl[73] = reinterpret_cast<ComVtableFn>(&ProxyCreateCommandListX);                // +0x248
    vtbl[78] = &ProxySetFrameIntervalX;                                                // +0x270
    vtbl[79] = &ProxyScheduleFrameEventX;                                              // +0x278
    vtbl[80] = reinterpret_cast<ComVtableFn>(&ProxyWaitFrameEventX);                   // +0x280
    // F8: the console's own device methods, past the shared prefix. Each answers
    // `E_NOTIMPL` while the extended-slot switch is off, which is what the stub
    // they replace answered.
    vtbl[81] = reinterpret_cast<ComVtableFn>(&ProxyCreateDerivedPipelineState);
    vtbl[82] = reinterpret_cast<ComVtableFn>(&ProxyCreatePipelineStateX);
    vtbl[83] = reinterpret_cast<ComVtableFn>(&ProxyAllocateUploadMemory);
    // F28: the versioned D3D12 slots a commercial title reaches. Those whose
    // host-order position is already taken by a console extension (68 and 69)
    // move to the free positions after 69, which is why the group is 70..72.
    vtbl[53] = reinterpret_cast<ComVtableFn>(&ProxyCreateCommittedResource1);
    vtbl[61] = reinterpret_cast<ComVtableFn>(&ProxyCreateStateObject);
    vtbl[62] = reinterpret_cast<ComVtableFn>(&ProxyGetRaytracingAccelerationStructurePrebuildInfo);
    vtbl[67] = reinterpret_cast<ComVtableFn>(&ProxyGetResourceAllocationInfo2);
    vtbl[70] = reinterpret_cast<ComVtableFn>(&ProxyCreateCommittedResource2);
    vtbl[71] = reinterpret_cast<ComVtableFn>(&ProxyCreatePlacedResource1);
    vtbl[72] = reinterpret_cast<ComVtableFn>(&ProxyCreatePlacedResource2);
    vtbl[84] = reinterpret_cast<ComVtableFn>(&ProxySuspendX);
    vtbl[85] = reinterpret_cast<ComVtableFn>(&ProxyResumeX);
    // F71: the derived state built from the retained description store.
    vtbl[86] = reinterpret_cast<ComVtableFn>(&ProxyCreateDerivedGraphicsPipelineStateX);
    return vtbl;
}

const std::array<ComVtableFn, 128> kXboxDeviceProxyVtbl = BuildXboxDeviceProxyVtable();

}  // namespace

extern "C" {

// ---------------------------------------------------------------------------
// Verified Xbox Series X|S d3d12_xs.dll entry points
// ---------------------------------------------------------------------------
void BLACKWALL_GDK_CALLBACK D3D12XboxSetProcessDebugFlags(uint32_t flags) {
    g_process_debug_flags.store(flags, std::memory_order_relaxed);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] D3D12XboxSetProcessDebugFlags(0x"
                  << std::hex << flags << std::dec << ")\n";
    }
}

uint32_t BLACKWALL_GDK_CALLBACK D3D12XboxGetProcessDebugFlags(void) {
    return g_process_debug_flags.load(std::memory_order_relaxed);
}

int32_t BLACKWALL_GDK_CALLBACK D3D12XboxCreateDevice(
    void* pAdapter,
    const D3D12XBOX_CREATE_DEVICE_PARAMETERS* pParameters,
    const void* riid,
    void** ppvDevice) {
#if defined(_WIN32)
    if (!riid || !ppvDevice) {
        return static_cast<int32_t>(E_INVALIDARG);
    }
    *ppvDevice = nullptr;

    if (TraceEnabled()) {
        const auto* g = reinterpret_cast<const uint32_t*>(riid);
        std::cerr << "[Blackwall][d3d12_xs] D3D12XboxCreateDevice(adapter=" << pAdapter
                  << ", params=" << pParameters
                  << ", riid=" << std::hex << g[0] << "-" << g[1] << "-" << g[2] << "-" << g[3]
                  << std::dec << ")\n";
    }

    const uint32_t dbg_flags =
        (pParameters ? pParameters->ProcessDebugFlags : 0u) |
        g_process_debug_flags.load(std::memory_order_relaxed);
    bool prefer_warp =
        PreferWarpFromEnv(pParameters ? (pParameters->PreferWarp != 0) : true);
    bool debug_layer = (dbg_flags & D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG) != 0;
    if (D3d12xTranslateEnabled()) {
        // The console creation block is read by role and translated: the host
        // has no queue ring and no scratch memory, so those sizes are recorded,
        // never applied (docs/D3D12X_TRANSLATION.md, section 3).
        d3d12x::ConsoleDeviceRequest creation;
        creation.version = pParameters ? pParameters->Version : 0;
        creation.process_debug_flags = dbg_flags;
        creation.graphics_queue_ring_bytes =
            pParameters ? pParameters->GraphicsCommandQueueRingSizeBytes : 0u;
        creation.graphics_scratch_bytes =
            pParameters ? pParameters->GraphicsScratchMemorySizeBytes : 0u;
        creation.compute_scratch_bytes =
            pParameters ? pParameters->ComputeScratchMemorySizeBytes : 0u;
        creation.prefer_warp = pParameters ? (pParameters->PreferWarp != 0) : true;
        const d3d12x::PcDevicePlan creation_plan = d3d12x::TranslateDeviceCreation(creation);
        prefer_warp = PreferWarpFromEnv(creation_plan.prefer_warp_adapter);
        debug_layer = creation_plan.enable_debug_layer;
        if (TraceEnabled()) {
            for (const std::string& note : creation_plan.notes) {
                std::cerr << "[Blackwall][d3d12_xs] D3D12XboxCreateDevice: " << note << "\n";
            }
        }
    }

    const char* env_d3d_debug = std::getenv("BLACKWALL_D3D12_DEBUG");
    const bool force_debug_layer = env_d3d_debug && env_d3d_debug[0] == '1';
    if ((debug_layer && !RealTitleMode()) || force_debug_layer) {
        ID3D12Debug* dbg = nullptr;
        if (SUCCEEDED(CallSystemD3D12GetDebugInterface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(&dbg))) && dbg) {
            dbg->EnableDebugLayer();
            dbg->Release();
        }
    }

    // F70 (#216): GPU-Based Validation behind `BLACKWALL_GBV=1`, off by
    // default, because it makes the driver shadow every descriptor access
    // and a title would never ask for that. The torture harness and the
    // validation matrix ask for it; a host without the debug layer at all
    // (no Graphics Tools) leaves it off, and the switch stays a no-op there.
    const char* env_gbv = std::getenv("BLACKWALL_GBV");
    if (env_gbv && env_gbv[0] == '1') {
        ID3D12Debug1* dbg1 = nullptr;
        if (SUCCEEDED(CallSystemD3D12GetDebugInterface(__uuidof(ID3D12Debug1), reinterpret_cast<void**>(&dbg1))) && dbg1) {
            dbg1->SetEnableGPUBasedValidation(TRUE);
            dbg1->Release();
        }
    }

    // Stage CORE-E3: DRED is configured before any device is made, because the
    // host reads the settings object at creation time. Auto-breadcrumbs and page
    // fault reporting are forced on when the host exposes the settings object;
    // a host without it leaves the capture unavailable and says so. Stage F49 adds
    // the breadcrumb context behind `BLACKWALL_DRED=1`.
    const DredSettingsApplied dred = EnableDredSettings();

    IDXGIFactory4* factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory) {
        return static_cast<int32_t>(hr);
    }

    IDXGIAdapter1* adapter = nullptr;
    if (prefer_warp) {
        hr = factory->EnumWarpAdapter(__uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter));
    } else {
        if (pAdapter) {
            adapter = static_cast<IDXGIAdapter1*>(pAdapter);
            adapter->AddRef();
            DXGI_ADAPTER_DESC1 requested{};
            if (SUCCEEDED(adapter->GetDesc1(&requested)) &&
                (requested.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
                adapter->Release();
                adapter = nullptr;
            }
        }
        if (!adapter) {
            IDXGIFactory6* factory6 = nullptr;
            if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory6),
                                                  reinterpret_cast<void**>(&factory6))) &&
                factory6) {
                factory6->EnumAdapterByGpuPreference(
                    0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter1),
                    reinterpret_cast<void**>(&adapter));
                factory6->Release();
            }
        }
        if (!adapter) {
            hr = factory->EnumAdapters1(0, &adapter);
        }
        if (FAILED(hr) || !adapter) {
            hr = factory->EnumWarpAdapter(__uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter));
        }
    }

    {
        DXGI_ADAPTER_DESC1 chosen{};
        if (adapter && SUCCEEDED(adapter->GetDesc1(&chosen))) {
            std::fprintf(stderr, "[Blackwall][d3d12] Adapter: %ls%s\n", chosen.Description,
                         (chosen.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? " (WARP/software)"
                                                                     : " (hardware)");
            std::fflush(stderr);
        } else {
            std::fprintf(stderr, "[Blackwall][d3d12] Adapter: none\n");
            std::fflush(stderr);
        }
    }

    if (RealTitleMode()) {
        // Real Scarlett guest binary: NEVER hand back a raw PC ID3D12Device* vtable.
        ID3D12Device* pc_dev = nullptr;
        hr = CallSystemD3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device),
                                         reinterpret_cast<void**>(&pc_dev));
        if (FAILED(hr)) {
            hr = CallSystemD3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device),
                                             reinterpret_cast<void**>(&pc_dev));
        }
        factory->Release();
        if (FAILED(hr) || !pc_dev) {
            if (adapter) adapter->Release();
            return static_cast<intptr_t>(hr);
        }
        auto* proxy = new XboxD3D12DeviceProxy();
        proxy->lpVtbl = kXboxDeviceProxyVtbl.data();
        proxy->sdk_version = pParameters ? pParameters->Version : 0;
        proxy->pc_device = pc_dev;
        proxy->pc_adapter = adapter;  // transfers ownership
        // Stage F78: the per-queue timestamp profiler holds one query heap per
        // host device; this is where the device joins it.
        blackwall::gpu::passes::GpuPassProfiler::Global().AttachDevice(pc_dev, pc_dev);
        proxy->tdr.dred_auto_breadcrumbs = dred.auto_breadcrumbs;
        proxy->tdr.dred_page_fault = dred.page_fault;
        proxy->tdr.dred.settings = dred.settings != 0;
        proxy->tdr.dred.settings1 = dred.settings1 != 0;
        proxy->tdr.dred.breadcrumb_context = dred.breadcrumb_context != 0;
        ProbeDredSupport(pc_dev, proxy->tdr);
        *ppvDevice = proxy;
        return S_OK;
    }

    const IID target_iid = *reinterpret_cast<const IID*>(riid);
    hr = CallSystemD3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, target_iid, ppvDevice);
    if (FAILED(hr)) {
        hr = CallSystemD3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, target_iid, ppvDevice);
    }

    if (adapter) adapter->Release();
    factory->Release();
    return static_cast<int32_t>(hr);
#else
    (void)pAdapter;
    (void)pParameters;
    (void)riid;
    (void)ppvDevice;
    return XGR_E_FAIL;
#endif
}

int32_t BLACKWALL_GDK_CALLBACK D3D12XsCreateDevice(
    void* pAdapter,
    uint32_t minimumFeatureLevel,
    const void* riid,
    void** ppDevice) {
#if defined(_WIN32)
    if (!riid || !ppDevice) {
        return static_cast<int32_t>(E_INVALIDARG);
    }
    const IID target_iid = *reinterpret_cast<const IID*>(riid);
    return static_cast<int32_t>(CallSystemD3D12CreateDevice(
        static_cast<IUnknown*>(pAdapter),
        static_cast<D3D_FEATURE_LEVEL>(minimumFeatureLevel),
        target_iid,
        ppDevice));
#else
    (void)pAdapter; (void)minimumFeatureLevel; (void)riid; (void)ppDevice;
    return XGR_E_FAIL;
#endif
}

int32_t BLACKWALL_GDK_CALLBACK D3D12XsGetDebugInterface(const void* riid, void** ppvDebug) {
#if defined(_WIN32)
    if (!riid || !ppvDebug) {
        return static_cast<int32_t>(E_INVALIDARG);
    }
    const IID target_iid = *reinterpret_cast<const IID*>(riid);
    return static_cast<int32_t>(CallSystemD3D12GetDebugInterface(target_iid, ppvDebug));
#else
    (void)riid; (void)ppvDebug;
    return XGR_E_FAIL;
#endif
}

int32_t BLACKWALL_GDK_CALLBACK D3D12XsSerializeRootSignature(
    const void* pRootSignature,
    uint32_t version,
    void** ppBlob,
    void** ppErrorBlob) {
#if defined(_WIN32)
    if (!pRootSignature || !ppBlob) {
        return static_cast<int32_t>(E_INVALIDARG);
    }
    return static_cast<int32_t>(CallSystemD3D12SerializeRootSignature(
        static_cast<const D3D12_ROOT_SIGNATURE_DESC*>(pRootSignature),
        static_cast<D3D_ROOT_SIGNATURE_VERSION>(version),
        reinterpret_cast<ID3DBlob**>(ppBlob),
        reinterpret_cast<ID3DBlob**>(ppErrorBlob)));
#else
    (void)pRootSignature; (void)version; (void)ppBlob; (void)ppErrorBlob;
    return XGR_E_FAIL;
#endif
}

int32_t BLACKWALL_GDK_CALLBACK D3D12XsSerializeVersionedRootSignature(
    const void* pRootSignature,
    void** ppBlob,
    void** ppErrorBlob) {
#if defined(_WIN32)
    if (!pRootSignature || !ppBlob) {
        return static_cast<int32_t>(E_INVALIDARG);
    }
    return static_cast<int32_t>(CallSystemD3D12SerializeVersionedRootSignature(
        static_cast<const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*>(pRootSignature),
        reinterpret_cast<ID3DBlob**>(ppBlob),
        reinterpret_cast<ID3DBlob**>(ppErrorBlob)));
#else
    (void)pRootSignature; (void)ppBlob; (void)ppErrorBlob;
    return XGR_E_FAIL;
#endif
}

int32_t BLACKWALL_GDK_CALLBACK D3D12XsCreateRootSignatureDeserializer(
    const void* pSrcData,
    size_t srcDataSizeInBytes,
    const void* pRootSignatureDeserializerInterface,
    void** ppRootSignatureDeserializer) {
#if defined(_WIN32)
    if (!pSrcData || !pRootSignatureDeserializerInterface || !ppRootSignatureDeserializer) {
        return static_cast<int32_t>(E_INVALIDARG);
    }
    const IID target_iid = *reinterpret_cast<const IID*>(pRootSignatureDeserializerInterface);
    return static_cast<int32_t>(CallSystemD3D12CreateRootSignatureDeserializer(
        pSrcData,
        srcDataSizeInBytes,
        target_iid,
        ppRootSignatureDeserializer));
#else
    (void)pSrcData; (void)srcDataSizeInBytes;
    (void)pRootSignatureDeserializerInterface; (void)ppRootSignatureDeserializer;
    return XGR_E_FAIL;
#endif
}

int32_t BLACKWALL_GDK_CALLBACK D3D12XsEnableExperimentalFeatures(
    uint32_t numFeatures,
    const void* pIIDs,
    void* pConfigurationStructs,
    uint32_t* pConfigurationStructSizes) {
#if defined(_WIN32)
    HRESULT hr = D3D12EnableExperimentalFeatures(
        numFeatures,
        static_cast<const IID*>(pIIDs),
        pConfigurationStructs,
        pConfigurationStructSizes);
    // On headless WARP/CI without developer mode, swallow E_NOINTERFACE gracefully.
    if (hr == E_NOINTERFACE) {
        return S_OK;
    }
    return static_cast<int32_t>(hr);
#else
    (void)numFeatures; (void)pIIDs; (void)pConfigurationStructs; (void)pConfigurationStructSizes;
    return XGR_S_OK;
#endif
}

// The host's `ID3D12Device5` behind the title's device, so that a helper of
// the title's (the console's `XboxBvhBuilder`) builds its acceleration
// structures on the same device the title's own commands run on.  The
// reference is counted; the caller releases it.
extern "C" BLACKWALL_D3D12_API void* BlackwallGetNativeDevice5(void* xbox_device) {
#if defined(_WIN32)
    if (!xbox_device || reinterpret_cast<uintptr_t>(xbox_device) < 0x10000) {
        return nullptr;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(xbox_device, &mbi, sizeof(mbi)) != sizeof(mbi) ||
        mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
        (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                        PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0) {
        return nullptr;
    }
    const auto offset = reinterpret_cast<uintptr_t>(xbox_device) -
                        reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    if (offset > mbi.RegionSize ||
        mbi.RegionSize - offset < sizeof(XboxD3D12DeviceProxy)) {
        return nullptr;
    }
    auto* proxy = static_cast<XboxD3D12DeviceProxy*>(xbox_device);
    if (proxy->lpVtbl != kXboxDeviceProxyVtbl.data() || !proxy->pc_device) {
        return nullptr;
    }
    void* device = nullptr;
    if (SUCCEEDED(proxy->pc_device->QueryInterface(__uuidof(ID3D12Device5), &device))) {
        return device;
    }
    return nullptr;
#else
    (void)xbox_device;
    return nullptr;
#endif
}

// The host's `ID3D12GraphicsCommandList` behind the title's list, so a helper of
// the title's (the console's `XboxBvhBuilder`) records its work onto the list the
// title's own frame already submits instead of a queue of its own. The reference
// is counted; the caller releases it.
extern "C" BLACKWALL_D3D12_API void* BlackwallGetNativeCommandList(void* xbox_list) {
#if defined(_WIN32)
    if (!xbox_list || reinterpret_cast<uintptr_t>(xbox_list) < 0x10000) {
        return nullptr;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(xbox_list, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
        return nullptr;
    }
    const auto offset = reinterpret_cast<uintptr_t>(xbox_list) -
                        reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    if (offset > mbi.RegionSize || mbi.RegionSize - offset < sizeof(XboxD3D12GraphicsCommandListProxy)) {
        return nullptr;
    }
    auto* proxy = static_cast<XboxD3D12GraphicsCommandListProxy*>(xbox_list);
    if (proxy->pc_list == nullptr) {
        return nullptr;
    }
    void* list = nullptr;
    if (SUCCEEDED(proxy->pc_list->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), &list))) {
        return list;
    }
    return nullptr;
#else
    (void)xbox_list;
    return nullptr;
#endif
}

// ---------------------------------------------------------------------------
// Blackwall synthetic handle-based device, frame pipeline & DXR test helpers
// ---------------------------------------------------------------------------
int32_t D3D12XboxCreateSyntheticDevice(const D3D12XBOX_CREATE_DEVICE_PARAMETERS* params,
                                       uint64_t* out_device_handle) {
    if (!out_device_handle) {
        return -1;
    }
    const bool prefer_warp = PreferWarpFromEnv(params ? (params->PreferWarp != 0) : true);
    const bool debug_layer = params ? (params->ProcessDebugFlags != 0) : false;

    const char* gpu_env = std::getenv("BLACKWALL_GPU_BACKEND");
    const bool want_vulkan =
#if !defined(_WIN32)
        true;
    (void)gpu_env;
#else
        (gpu_env && (std::strcmp(gpu_env, "vulkan") == 0 || std::strcmp(gpu_env, "vkd3d") == 0));
#endif

    auto state = std::make_unique<D3D12XsDeviceState>();
    // Stage CORE-E3: the DRED settings are read by the host when it makes the
    // device, so they are set before the backend creates one. Stage F49 records
    // which of the two settings interfaces answered, because the report says
    // whether the deep capture was even available.
    const DredSettingsApplied dred = EnableDredSettings();
    state->tdr.dred_auto_breadcrumbs = dred.auto_breadcrumbs;
    state->tdr.dred_page_fault = dred.page_fault;
    state->tdr.dred.settings = dred.settings != 0;
    state->tdr.dred.settings1 = dred.settings1 != 0;
    state->tdr.dred.breadcrumb_context = dred.breadcrumb_context != 0;
    if (want_vulkan) {
        state->vk_backend = std::make_unique<blackwall::VulkanBackend>();
        auto vst = state->vk_backend->Initialize();
        if (!vst.ok()) {
            return static_cast<int32_t>(vst.code);
        }
        state->use_vulkan = true;
    } else {
        state->backend = std::make_unique<blackwall::D3D12Backend>();
        auto st = state->backend->Initialize(prefer_warp, debug_layer);
        if (!st.ok()) {
            return static_cast<int32_t>(st.code);
        }
        ProbeDredSupport(static_cast<ID3D12Device*>(state->backend->NativeDevice()), state->tdr);
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    const uint64_t handle = g_next_handle++;
    g_devices[handle] = std::move(state);
    *out_device_handle = handle;
    return 0;
}

int32_t D3D12XboxDestroyDevice(uint64_t device_handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    // F57: the run is leaving, so the hot set is flushed once more: the file
    // carries everything the last frames drew with, and the states released on
    // the way out carry their `dropped` marks.
    FlushDrawnPsoHotset(*it->second);
    g_devices.erase(it);
    return 0;
}

int32_t D3D12XboxGetNativeDevice(uint64_t device_handle, void** out_id3d12_device) {
    if (!out_id3d12_device) {
        return -1;
    }
    *out_id3d12_device = nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    if (!it->second->backend) {
        return -3;
    }
    void* dev = it->second->backend->NativeDevice();
    if (!dev) {
        return -3;
    }
#if defined(_WIN32)
    static_cast<ID3D12Device*>(dev)->AddRef();
#endif
    *out_id3d12_device = dev;
    return 0;
}

int32_t D3D12XboxQueryCapabilities(uint64_t device_handle, D3D12XBOX_CAPABILITIES* out_caps) {
    if (!out_caps) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    const auto& info = it->second->backend->AdapterInfo();
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->RaytracingTier = info.raytracing_tier;
    out_caps->IsWarpAdapter = info.is_warp ? 1u : 0u;
    out_caps->MaxRenderWidth = 3840;
    out_caps->MaxRenderHeight = 2160;
    std::strncpy(out_caps->AdapterName, info.description.c_str(), sizeof(out_caps->AdapterName) - 1);
    return 0;
}

int32_t D3D12XboxQueryRaytracingCapabilities(uint64_t device_handle,
                                             D3D12XBOX_RAYTRACING_CAPABILITIES* out_rt_caps) {
    if (!out_rt_caps) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    std::memset(out_rt_caps, 0, sizeof(*out_rt_caps));
    if (it->second->use_vulkan && it->second->vk_backend) {
        const auto& vinfo = it->second->vk_backend->AdapterInfo();
        out_rt_caps->HardwareRaytracingTier = vinfo.supports_ray_tracing_pipeline ? 11u : 0u;
        out_rt_caps->ActiveBackend = vinfo.supports_ray_tracing_pipeline
            ? D3D12XBOX_RT_BACKEND_HARDWARE_DXR
            : D3D12XBOX_RT_BACKEND_SOFTWARE_BVH;
        out_rt_caps->SupportsInlineRaytracing = vinfo.supports_ray_query ? 1u : 0u;
        out_rt_caps->MaxRecursionDepth = 31;
        std::strncpy(out_rt_caps->AdapterName, vinfo.description.c_str(), sizeof(out_rt_caps->AdapterName) - 1);
        return 0;
    }
    const auto& info = it->second->backend->AdapterInfo();
    out_rt_caps->HardwareRaytracingTier = info.raytracing_tier;
    out_rt_caps->ActiveBackend = (info.raytracing_tier >= 10)
        ? D3D12XBOX_RT_BACKEND_HARDWARE_DXR
        : D3D12XBOX_RT_BACKEND_SOFTWARE_BVH;
    out_rt_caps->SupportsInlineRaytracing = (info.raytracing_tier >= 11) ? 1u : 0u;
    out_rt_caps->MaxRecursionDepth = 31;
    std::strncpy(out_rt_caps->AdapterName, info.description.c_str(), sizeof(out_rt_caps->AdapterName) - 1);
    return 0;
}

int32_t D3D12XboxQueryBackendInfo(uint64_t device_handle, D3D12XBOX_BACKEND_INFO* out_info) {
    if (!out_info) {
        return -1;
    }
    std::memset(out_info, 0, sizeof(*out_info));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    if (!dev.vk_backend) {
        auto probe = std::make_unique<blackwall::VulkanBackend>();
        if (probe->Initialize().ok()) {
            dev.vk_backend = std::move(probe);
        }
    }
    if (dev.vk_backend && dev.vk_backend->IsInitialized()) {
        const auto& vinfo = dev.vk_backend->AdapterInfo();
        out_info->VulkanAvailable = 1u;
        out_info->Vkd3dProtonAvailable = vinfo.vkd3d_proton_available ? 1u : 0u;
        out_info->VulkanApiVersion = (vinfo.api_version_major << 22) |
                                     (vinfo.api_version_minor << 12) |
                                     vinfo.api_version_patch;
        out_info->SupportsRayTracingPipeline = vinfo.supports_ray_tracing_pipeline ? 1u : 0u;
        out_info->SupportsRayQuery = vinfo.supports_ray_query ? 1u : 0u;
        if (dev.use_vulkan) {
            out_info->ActiveBackend = vinfo.vkd3d_proton_available
                ? D3D12XBOX_GPU_BACKEND_VKD3D_PROTON
                : D3D12XBOX_GPU_BACKEND_VULKAN;
            std::strncpy(out_info->AdapterName, vinfo.description.c_str(), sizeof(out_info->AdapterName) - 1);
            return 0;
        }
    }
    if (dev.backend) {
        out_info->ActiveBackend = D3D12XBOX_GPU_BACKEND_D3D12;
        std::strncpy(out_info->AdapterName, dev.backend->AdapterInfo().description.c_str(),
                     sizeof(out_info->AdapterName) - 1);
    }
    return 0;
}

int32_t D3D12XboxExecuteVulkanBufferCopy(uint64_t device_handle, uint32_t byte_size) {
    if (byte_size == 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    if (!dev.vk_backend) {
        auto vk = std::make_unique<blackwall::VulkanBackend>();
        auto st = vk->Initialize();
        if (!st.ok()) {
            return static_cast<int32_t>(st.code);
        }
        dev.vk_backend = std::move(vk);
    }
    auto st = dev.vk_backend->VerifyBufferRoundTrip(byte_size);
    return st.ok() ? 0 : static_cast<int32_t>(st.code);
}

// Stage F53: one D3D12.X frame presented on the Vulkan backend, which is the
// present path a synthetic bring-up title takes with --vulkan. The frame's
// console calls are recorded by the presenter, translated by the bridge and
// recorded onto the swap chain image the present acquired, so what this proves
// is the whole path and not a buffer round trip beside it.
int32_t D3D12XboxPresentVulkanFrame(uint64_t device_handle,
                                    void* window,
                                    uint32_t width,
                                    uint32_t height,
                                    uint64_t* out_pixel_hash,
                                    uint32_t* out_translated_commands) {
    if (out_pixel_hash) *out_pixel_hash = 0;
    if (out_translated_commands) *out_translated_commands = 0;
    if (width == 0 || height == 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    if (!dev.use_vulkan || !dev.vk_backend) {
        // A device on the D3D12 backend has no Vulkan present. The call says
        // which device it was given instead of reporting a frame that went
        // nowhere.
        return -3;
    }
#if !defined(_WIN32)
    // The swap chain needs the platform's surface extension, which this build
    // does not carry, so the answer is the same "no present target" a D3D12
    // device gives.
    (void)window;
    return -3;
#else
    if (!dev.vk_backend->SupportsPresentation()) {
        return -3;
    }
    if (!dev.vulkan_presenter || dev.vulkan_present_width != width ||
        dev.vulkan_present_height != height) {
        auto presenter = std::make_unique<blackwall::gpu::present::BringUpPresenter>();
        blackwall::gpu::present::BringUpFrameDesc desc;
        desc.width = width;
        desc.height = height;
        auto st = presenter->Initialize(*dev.vk_backend, desc, window);
        if (!st.ok()) {
            return static_cast<int32_t>(st.code);
        }
        dev.vulkan_presenter = std::move(presenter);
        dev.vulkan_present_width = width;
        dev.vulkan_present_height = height;
    }
    auto st = dev.vulkan_presenter->Present(*dev.vk_backend, out_pixel_hash,
                                            out_translated_commands);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }
    // The frame statistics a title reads see this present, exactly as they see
    // the one `PresentX` records.
    dev.last_presented_token = dev.next_frame_token++;
    dev.last_present_time = std::chrono::steady_clock::now();
    dev.presented_frame_count++;
    // F57: the hot set is flushed every so many presents, so the file a later
    // run reads never trails the frame by more than the window.
    if (dev.presented_frame_count % kHotsetFlushFrames == 0) FlushDrawnPsoHotset(dev);
    return 0;
#endif
}

int32_t D3D12XboxSetFrameIntervalX(uint64_t device_handle, uint32_t interval, uint32_t flags) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    it->second->frame_interval = interval;
    it->second->frame_interval_flags = flags;
    // F21: the interval is the schedule PresentX holds each frame to, whichever
    // clock ends up holding it. Frame statistics and the pacing share it.
    PresentPacingSetInterval(interval, 1u);
    return 0;
}

int32_t D3D12XboxScheduleFrameEventX(uint64_t device_handle,
                                     uint32_t frame_event,
                                     uint64_t offset_us,
                                     void* event_handle) {
    (void)frame_event;
    (void)offset_us;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
#if defined(_WIN32)
    if (event_handle) {
        SetEvent(static_cast<HANDLE>(event_handle));
    }
#else
    (void)event_handle;
#endif
    return 0;
}

int32_t D3D12XboxWaitFrameEventX(uint64_t device_handle, uint64_t* out_frame_token) {
    return D3D12XboxWaitFrameEventXEx(device_handle, D3D12XBOX_FRAME_EVENT_ORIGIN, 0, out_frame_token);
}

int32_t D3D12XboxWaitFrameEventXEx(uint64_t device_handle,
                                   uint32_t frame_event,
                                   uint32_t timeout_ms,
                                   D3D12XBOX_FRAME_PIPELINE_TOKEN* out_frame_token) {
    (void)frame_event;
    (void)timeout_ms;
    if (!out_frame_token) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    const uint64_t tok = it->second->next_frame_token++;
    it->second->last_issued_token = tok;
    *out_frame_token = tok;
    return 0;
}

int32_t D3D12XboxRenderTestTriangle(uint64_t device_handle,
                                    uint32_t width,
                                    uint32_t height,
                                    const char* optional_ppm_path,
                                    uint64_t* out_pixel_hash) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    blackwall::FrameBufferRgba8 fb;
    auto st = it->second->backend->RenderTestTriangle(width, height, fb);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }
    if (optional_ppm_path && *optional_ppm_path) {
        fb.WritePpm(optional_ppm_path);
    }
    if (out_pixel_hash) {
        *out_pixel_hash = fb.ComputeFnv1aHash();
    }
    return 0;
}

int32_t D3D12XboxPresentX(uint64_t device_handle, const D3D12XBOX_PRESENT_PLANE_PARAMETERS* plane) {
    if (!plane) {
        return -1;
    }
    D3D12XBOX_PRESENT_PARAMETERS params{};
    params.Token = plane->Token;
    params.PlaneCount = 1;
    params.Flags = D3D12XBOX_PRESENT_FLAG_NONE;
    params.Planes = plane;
    params.CommandQueue = nullptr;
    return D3D12XboxPresentXParams(device_handle, &params);
}

int32_t D3D12XboxPresentXParams(uint64_t device_handle, const D3D12XBOX_PRESENT_PARAMETERS* params) {
    if (!params) {
        return -1;
    }
    // F21: the slot is taken before the device table's lock, because holding that
    // lock across a vblank wait would stop every other call on every device. A
    // title that waited for the frame origin already took it.
    PresentPacingPresentBegin();
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        PresentPacingEndFrame(false);
        return -2;
    }
    auto& dev = *it->second;
    if (dev.suspended) {
        PresentPacingEndFrame(false);
        return -4;
    }

#if defined(_WIN32)
    if (params->CommandQueue) {
        auto* queue = static_cast<ID3D12CommandQueue*>(params->CommandQueue);
        // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
        if (native_dev) {
            ID3D12Fence* fence = nullptr;
            if (SUCCEEDED(native_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                                  reinterpret_cast<void**>(&fence))) && fence) {
                HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (ev) {
                    if (SUCCEEDED(queue->Signal(fence, 1))) {
                        if (fence->GetCompletedValue() < 1) {
                            fence->SetEventOnCompletion(1, ev);
                            WaitForSingleObject(ev, 5000);
                        }
                    }
                    CloseHandle(ev);
                }
                fence->Release();
            }
        }
    }
#endif

    const auto now = std::chrono::steady_clock::now();
    const auto elapsed_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now - dev.last_present_time).count());
    dev.last_frame_duration_us = std::max<uint64_t>(1, elapsed_us);
    dev.last_present_time = now;
    dev.last_presented_token = params->Token;
    dev.presented_frame_count++;
    // F57: the hot set is flushed every so many presents, so the file a later
    // run reads never trails the frame by more than the window.
    if (dev.presented_frame_count % kHotsetFlushFrames == 0) FlushDrawnPsoHotset(dev);
    PresentPacingEndFrame(true);
    return 0;
}

// F21: the numbers the present schedule reports. One schedule serves the process,
// because the console has one present target, so the call takes no device the way
// the per-device frame statistics do.
int32_t D3D12XboxGetPresentPacingStats(D3D12XBOX_PRESENT_PACING_STATS* out_stats) {
    if (!out_stats) return -1;
    std::memset(out_stats, 0, sizeof(*out_stats));
    PresentPacingState& state = PresentPacing();
    std::lock_guard<std::mutex> lock(state.mutex);
    const blackwall::gpu::PacingTelemetry telemetry = state.pacer.Snapshot();
    out_stats->FramesPresented = telemetry.frames_presented;
    out_stats->FramesRefused = telemetry.frames_refused;
    out_stats->VblankWaits = telemetry.vblank_waits;
    out_stats->VblankFailures = telemetry.vblank_failures;
    out_stats->SoftwareWaits = telemetry.software_waits;
    out_stats->MissedFrames = telemetry.missed_frames;
    out_stats->LateFrames = telemetry.late_frames;
    out_stats->LastPresentLatencyUs = telemetry.present_latency_us_last;
    out_stats->MaxPresentLatencyUs = telemetry.present_latency_us_max;
    out_stats->AveragePresentLatencyUs = blackwall::gpu::AveragePresentLatencyUs(telemetry);
    out_stats->PacingBudgetUs = telemetry.pacing_budget_us;
    out_stats->RefreshHz = telemetry.refresh_hz;
    out_stats->HardwareVblank = telemetry.hardware_vblank ? 1u : 0u;
    out_stats->PacingHeldBy = static_cast<uint32_t>(telemetry.last_path);
    return 0;
}

int32_t D3D12XboxResetPresentPacingStats(void) {
    PresentPacingState& state = PresentPacing();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.pacer.Reset();
    return 0;
}

int32_t D3D12XboxGetFrameStatisticsX(uint64_t device_handle,
                                     D3D12XBOX_FRAME_STATISTICS* out_stats) {
    if (!out_stats) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    const auto& dev = *it->second;
    out_stats->PresentedFrameCount = dev.presented_frame_count;
    out_stats->LastPresentedToken = dev.last_presented_token;
    out_stats->LastIssuedToken = dev.last_issued_token;
    out_stats->IntervalHz = IntervalToHz(dev.frame_interval);
    out_stats->Suspended = dev.suspended ? 1u : 0u;
    out_stats->LastFrameDurationUs = dev.last_frame_duration_us;
    return 0;
}

int32_t D3D12XboxSuspendX(uint64_t device_handle, uint32_t flags) {
    (void)flags;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    it->second->suspended = true;
    return 0;
}

int32_t D3D12XboxResumeX(uint64_t device_handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    it->second->suspended = false;
    return 0;
}

int32_t D3D12XboxGetResourceAllocationInfo(uint64_t device_handle,
                                           uint64_t width,
                                           uint32_t height,
                                           uint32_t dxgi_format,
                                           uint64_t* out_size_bytes,
                                           uint64_t* out_alignment) {
    if (!out_size_bytes || !out_alignment || width == 0 || height == 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
#if defined(_WIN32)
    auto* dev = static_cast<ID3D12Device*>(it->second->backend->NativeDevice());
    if (dev) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Alignment = 0;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = static_cast<DXGI_FORMAT>(dxgi_format);
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        const D3D12_RESOURCE_ALLOCATION_INFO info = dev->GetResourceAllocationInfo(0, 1, &desc);
        *out_size_bytes = info.SizeInBytes;
        *out_alignment = info.Alignment;
        return 0;
    }
#endif
    (void)dxgi_format;
    *out_alignment = 65536;
    *out_size_bytes = AlignUp(width * static_cast<uint64_t>(height) * 4, 65536);
    return 0;
}

int32_t D3D12XboxGetRaytracingAccelerationStructurePrebuildInfo(
    uint64_t device_handle,
    const D3D12XBOX_RT_AS_INPUTS* inputs,
    D3D12XBOX_RT_AS_PREBUILD_INFO* out_info) {
    if (!inputs || !out_info) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }

#if defined(_WIN32)
    const auto& adapter = it->second->backend->AdapterInfo();
    auto* dev5 = static_cast<ID3D12Device5*>(it->second->backend->NativeDevice5());
    if (dev5 && adapter.raytracing_tier >= 10) {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS dxr_inputs{};
        dxr_inputs.Type = (inputs->Type == D3D12XBOX_AS_TYPE_TOP_LEVEL)
            ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL
            : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        dxr_inputs.Flags = static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS>(inputs->Flags);
        dxr_inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

        D3D12_RAYTRACING_GEOMETRY_DESC geom{};
        if (inputs->Type == D3D12XBOX_AS_TYPE_BOTTOM_LEVEL) {
            geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geom.Triangles.VertexCount = inputs->NumDescs * 3;
            dxr_inputs.NumDescs = 1;
            dxr_inputs.pGeometryDescs = &geom;
        } else {
            dxr_inputs.NumDescs = inputs->NumDescs;
        }

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
        dev5->GetRaytracingAccelerationStructurePrebuildInfo(&dxr_inputs, &info);
        out_info->ResultDataMaxSizeInBytes = info.ResultDataMaxSizeInBytes;
        out_info->ScratchDataSizeInBytes = info.ScratchDataSizeInBytes;
        out_info->UpdateScratchDataSizeInBytes = info.UpdateScratchDataSizeInBytes;
        // Hosts that update in place (current WARP) report 0 here. Keep the size
        // non-zero when updates were requested so the guest can allocate the buffer.
        if ((inputs->Flags & D3D12XBOX_AS_BUILD_FLAG_ALLOW_UPDATE) &&
            out_info->UpdateScratchDataSizeInBytes == 0) {
            out_info->UpdateScratchDataSizeInBytes = 256;
        }
        return 0;
    }
#endif

    // Deterministic Software BVH prebuild sizing (256-byte aligned like DXR)
    const uint64_t n = std::max<uint64_t>(1, inputs->NumDescs);
    const uint64_t node_bytes = (2 * n) * 64;
    const uint64_t prim_bytes = n * sizeof(SCARLETT_BVH_TRIANGLE);
    out_info->ResultDataMaxSizeInBytes = AlignUp(node_bytes + prim_bytes + 256, 256);
    out_info->ScratchDataSizeInBytes = AlignUp(n * 128 + 256, 256);
    out_info->UpdateScratchDataSizeInBytes =
        (inputs->Flags & D3D12XBOX_AS_BUILD_FLAG_ALLOW_UPDATE)
            ? AlignUp(n * 64 + 256, 256)
            : 0;
    return 0;
}

int32_t D3D12XboxBuildRaytracingAccelerationStructure(
    uint64_t device_handle,
    const D3D12XBOX_RT_AS_BUILD_DESC* desc,
    uint64_t* out_as_handle) {
    if (!desc || !out_as_handle || desc->Inputs.NumDescs == 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto entry = std::make_unique<AccelerationStructureEntry>();
    entry->type = desc->Inputs.Type;
    entry->flags = desc->Inputs.Flags;

    if (desc->Inputs.Type == D3D12XBOX_AS_TYPE_BOTTOM_LEVEL) {
        if (!desc->Triangles) {
            return -1;
        }
        entry->triangles.reserve(desc->Inputs.NumDescs);
        for (uint32_t i = 0; i < desc->Inputs.NumDescs; ++i) {
            const auto& src = desc->Triangles[i];
            blackwall::RtTriangle tri{};
            tri.v0 = {src.v0[0], src.v0[1], src.v0[2]};
            tri.v1 = {src.v1[0], src.v1[1], src.v1[2]};
            tri.v2 = {src.v2[0], src.v2[1], src.v2[2]};
            tri.color = {src.color[0], src.color[1], src.color[2]};
            tri.reflectivity = src.reflectivity;
            entry->triangles.push_back(tri);
        }
        auto st = entry->bvh.Build(entry->triangles);
        if (!st.ok()) {
            return static_cast<int32_t>(st.code);
        }
    } else if (desc->Inputs.Type == D3D12XBOX_AS_TYPE_TOP_LEVEL) {
        if (!desc->BlasHandles) {
            return -1;
        }
        std::vector<blackwall::RtTriangle> combined;
        for (uint32_t i = 0; i < desc->Inputs.NumDescs; ++i) {
            auto bit = dev.accel_structs.find(desc->BlasHandles[i]);
            if (bit == dev.accel_structs.end() ||
                bit->second->type != D3D12XBOX_AS_TYPE_BOTTOM_LEVEL) {
                return -2;
            }
            combined.insert(combined.end(),
                            bit->second->triangles.begin(),
                            bit->second->triangles.end());
        }
        entry->triangles = combined;
        auto st = entry->bvh.Build(entry->triangles);
        if (!st.ok()) {
            return static_cast<int32_t>(st.code);
        }
    } else {
        return -1;
    }

#if defined(_WIN32)
    // If the host adapter supports Hardware DXR (Tier 1.0/1.1), also build a native
    // D3D12 BLAS/TLAS via ID3D12Device5 + ID3D12GraphicsCommandList4.
    if (dev.backend && dev.backend->AdapterInfo().raytracing_tier >= 10 &&
        dev.backend->NativeDevice5()) {
        auto* dev5 = static_cast<ID3D12Device5*>(dev.backend->NativeDevice5());
        D3D12_COMMAND_QUEUE_DESC qdesc{};
        qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* queue = nullptr;
        if (FAILED(dev5->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue)))) {
            queue = nullptr;
        }
        if (queue) {

        auto make_buf = [&](UINT64 bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS rflags,
                            D3D12_RESOURCE_STATES init_state, ID3D12Resource** out_res) -> bool {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = heap;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = bytes > 0 ? bytes : 256;
            rd.Height = 1;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            rd.Flags = rflags;
            return SUCCEEDED(dev5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, init_state, nullptr,
                                                           IID_PPV_ARGS(out_res)));
        };

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS dxr_inputs{};
        dxr_inputs.Flags = static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS>(desc->Inputs.Flags);
        dxr_inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        D3D12_RAYTRACING_GEOMETRY_DESC geom{};
        bool inputs_ready = false;

        if (desc->Inputs.Type == D3D12XBOX_AS_TYPE_BOTTOM_LEVEL) {
            const UINT64 vb_bytes = static_cast<UINT64>(entry->triangles.size()) * 3u * sizeof(float) * 3u;
            if (make_buf(vb_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_GENERIC_READ, &entry->dxr_input_buffer)) {
                void* mapped = nullptr;
                if (SUCCEEDED(entry->dxr_input_buffer->Map(0, nullptr, &mapped)) && mapped) {
                    auto* dst = static_cast<float*>(mapped);
                    for (const auto& t : entry->triangles) {
                        *dst++ = t.v0.x; *dst++ = t.v0.y; *dst++ = t.v0.z;
                        *dst++ = t.v1.x; *dst++ = t.v1.y; *dst++ = t.v1.z;
                        *dst++ = t.v2.x; *dst++ = t.v2.y; *dst++ = t.v2.z;
                    }
                    entry->dxr_input_buffer->Unmap(0, nullptr);
                    geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                    geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
                    geom.Triangles.VertexBuffer.StartAddress = entry->dxr_input_buffer->GetGPUVirtualAddress();
                    geom.Triangles.VertexBuffer.StrideInBytes = 3u * sizeof(float);
                    geom.Triangles.VertexCount = static_cast<UINT>(entry->triangles.size() * 3u);
                    geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                    dxr_inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
                    dxr_inputs.NumDescs = 1;
                    dxr_inputs.pGeometryDescs = &geom;
                    inputs_ready = true;
                }
            }
        } else {
            bool all_hw = true;
            for (uint32_t i = 0; i < desc->Inputs.NumDescs; ++i) {
                auto bit = dev.accel_structs.find(desc->BlasHandles[i]);
                if (bit == dev.accel_structs.end() || !bit->second->dxr_as_buffer) {
                    all_hw = false;
                    break;
                }
            }
            if (all_hw) {
                const UINT64 inst_bytes = static_cast<UINT64>(desc->Inputs.NumDescs) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
                if (make_buf(inst_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                             D3D12_RESOURCE_STATE_GENERIC_READ, &entry->dxr_input_buffer)) {
                    void* mapped = nullptr;
                    if (SUCCEEDED(entry->dxr_input_buffer->Map(0, nullptr, &mapped)) && mapped) {
                        auto* insts = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(mapped);
                        std::memset(insts, 0, static_cast<size_t>(inst_bytes));
                        for (uint32_t i = 0; i < desc->Inputs.NumDescs; ++i) {
                            insts[i].Transform[0][0] = 1.0f;
                            insts[i].Transform[1][1] = 1.0f;
                            insts[i].Transform[2][2] = 1.0f;
                            insts[i].InstanceID = i;
                            insts[i].InstanceMask = 0xFF;
                            insts[i].AccelerationStructure =
                                dev.accel_structs[desc->BlasHandles[i]]->dxr_as_buffer->GetGPUVirtualAddress();
                        }
                        entry->dxr_input_buffer->Unmap(0, nullptr);
                        dxr_inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
                        dxr_inputs.NumDescs = desc->Inputs.NumDescs;
                        dxr_inputs.InstanceDescs = entry->dxr_input_buffer->GetGPUVirtualAddress();
                        inputs_ready = true;
                    }
                }
            }
        }

        if (inputs_ready) {
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
            dev5->GetRaytracingAccelerationStructurePrebuildInfo(&dxr_inputs, &prebuild);
            if (prebuild.ResultDataMaxSizeInBytes > 0 &&
                make_buf(prebuild.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &entry->dxr_as_buffer) &&
                make_buf(prebuild.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &entry->dxr_scratch_buffer)) {
                ID3D12CommandAllocator* ca = nullptr;
                ID3D12GraphicsCommandList4* cl4 = nullptr;
                ID3D12Fence* fence = nullptr;
                if (SUCCEEDED(dev5->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca))) &&
                    SUCCEEDED(dev5->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr,
                                                      IID_PPV_ARGS(&cl4))) &&
                    SUCCEEDED(dev5->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
                    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc{};
                    build_desc.DestAccelerationStructureData = entry->dxr_as_buffer->GetGPUVirtualAddress();
                    build_desc.Inputs = dxr_inputs;
                    build_desc.ScratchAccelerationStructureData = entry->dxr_scratch_buffer->GetGPUVirtualAddress();
                    cl4->BuildRaytracingAccelerationStructure(&build_desc, 0, nullptr);
                    D3D12_RESOURCE_BARRIER uav_b{};
                    uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uav_b.UAV.pResource = entry->dxr_as_buffer;
                    cl4->ResourceBarrier(1, &uav_b);
                    if (SUCCEEDED(cl4->Close())) {
                        ID3D12CommandList* lists[] = {cl4};
                        queue->ExecuteCommandLists(1, lists);
                        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        if (ev) {
                            queue->Signal(fence, 1);
                            if (fence->GetCompletedValue() < 1) {
                                fence->SetEventOnCompletion(1, ev);
                                WaitForSingleObject(ev, 5000);
                            }
                            CloseHandle(ev);
                            entry->is_hw_dxr = true;
                        }
                    }
                }
                if (fence) fence->Release();
                if (cl4) cl4->Release();
                if (ca) ca->Release();
            }
        }
        if (!entry->is_hw_dxr) {
            if (entry->dxr_as_buffer) { entry->dxr_as_buffer->Release(); entry->dxr_as_buffer = nullptr; }
            if (entry->dxr_scratch_buffer) { entry->dxr_scratch_buffer->Release(); entry->dxr_scratch_buffer = nullptr; }
            if (entry->dxr_input_buffer) { entry->dxr_input_buffer->Release(); entry->dxr_input_buffer = nullptr; }
        }
        }
        if (queue) queue->Release();
    }
#endif

    const uint64_t handle = dev.next_as_handle++;
    dev.accel_structs[handle] = std::move(entry);
    *out_as_handle = handle;
    return 0;
}

int32_t D3D12XboxDestroyRaytracingAccelerationStructure(uint64_t device_handle, uint64_t as_handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    return it->second->accel_structs.erase(as_handle) > 0 ? 0 : -2;
}

// ---------------------------------------------------------------------------
// The host's copy of the guest's memory (the console's shadow)
// ---------------------------------------------------------------------------

int32_t D3D12XboxAcquireShadow(uint64_t guest_va, uint64_t size, uint32_t* out_handle) {
    if (!out_handle) {
        return -1;
    }
    *out_handle = 0;
    auto st = g_shadows.Acquire(guest_va, size, out_handle);
    return st.ok() ? 0 : -1;
}

int32_t D3D12XboxTakeShadowDirtyRanges(uint64_t guest_va,
                                       uint64_t* out_ranges,
                                       uint32_t max_ranges,
                                       uint32_t* out_count) {
    if (!out_count) {
        return -1;
    }
    *out_count = 0;
    std::vector<blackwall::gpu::DirtyRange> ranges;
    auto st = g_shadows.TakeDirtyRanges(guest_va, ranges);
    if (!st.ok()) {
        return -2;
    }
    for (const auto& range : ranges) {
        if (*out_count >= max_ranges) {
            break;
        }
        if (out_ranges) {
            out_ranges[*out_count * 2] = range.offset;
            out_ranges[*out_count * 2 + 1] = range.size;
        }
        ++(*out_count);
    }
    return 0;
}

int32_t SyncBufferShadowFromGpu(uint64_t guest_va, uint64_t offset, uint64_t size) {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock(g_buffer_shadows_mutex);
    auto it = g_buffer_shadows.find(guest_va);
    if (it == g_buffer_shadows.end() || !it->second || !it->second->buffer_shadow) {
        return -2;  // not a buffer the runner shadows; the caller may try its own
    }
    GuestBufferShadow* shadow = it->second->buffer_shadow;
    blackwall::gpu::ShadowUploadRange wanted;
    if (!blackwall::gpu::PlanShadowReadBack(shadow->size, offset, size, wanted).ok()) {
        return -1;
    }
    ID3D12Device* device = shadow->device;
    if (!shadow->owner || !shadow->owner->pc_res || !device) {
        return -3;
    }

    D3D12_HEAP_PROPERTIES rb_heap = {};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rb_desc = {};
    rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_desc.Width = shadow->size;
    rb_desc.Height = 1;
    rb_desc.DepthOrArraySize = 1;
    rb_desc.MipLevels = 1;
    rb_desc.SampleDesc.Count = 1;
    rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (!shadow->readback &&
        FAILED(device->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&shadow->readback)))) {
        return -3;
    }
    if (!shadow->readback_queue) {
        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&shadow->readback_queue)))) {
            return -3;
        }
    }
    if (!shadow->readback_alloc &&
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&shadow->readback_alloc)))) {
        return -3;
    }
    if (!shadow->readback_list &&
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                         shadow->readback_alloc, nullptr,
                                         IID_PPV_ARGS(&shadow->readback_list)))) {
        return -3;
    }
    if (!shadow->readback_fence &&
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                  IID_PPV_ARGS(&shadow->readback_fence)))) {
        return -3;
    }

    // The writes the title made since the last submission go out first, through
    // the same staging path a submission uses.
    std::vector<blackwall::gpu::DirtyRange> dirty;
    std::vector<blackwall::gpu::ShadowUploadRange> pending;
    // F30: a readback is explicit and waited, so it stages its bytes through a
    // buffer packed to exactly what it carries instead of the shadow's bounded
    // per-submission staging.
    std::vector<blackwall::gpu::ShadowStageCopy> staging_copies;
    ID3D12Resource* staging_upload = nullptr;
    shadow->watch.TakeDirtyRanges(dirty);
    if (!dirty.empty() &&
        blackwall::gpu::PlanShadowUpload(shadow->size, dirty, kShadowCoalesceBytes,
                                         kMaxShadowRangesPerSubmit, pending)
            .ok() &&
        !pending.empty()) {
        // F63: a GPU_UPLOAD-backed shadow's pending writes go straight into the
        // persistent mapping - the same write the flush makes - and nothing is
        // staged or copied on the queue. The writeback below reads the resource
        // after these writes, which are CPU stores that finished before the
        // list that reads them was even recorded.
        if (shadow->gpu_upload && shadow->gpu_map) {
            uint64_t written = 0;
            for (const auto& range : pending) {
                std::memcpy(static_cast<uint8_t*>(shadow->gpu_map) + range.offset,
                            static_cast<const uint8_t*>(shadow->watch.base()) + range.offset,
                            static_cast<size_t>(range.size));
                written += range.size;
            }
            g_gpu_upload_flushes.fetch_add(1, std::memory_order_relaxed);
            g_gpu_upload_flush_bytes.fetch_add(written, std::memory_order_relaxed);
            g_gpu_upload_flush_ranges.fetch_add(pending.size(), std::memory_order_relaxed);
        } else {
            staging_upload = StageShadowPacked(shadow, device, pending, staging_copies);
        }
    }
    const bool staged = staging_upload != nullptr;

    // F10: what comes back is what a shader may have written, and not the whole
    // resource. A buffer nothing was bound to where a shader may write holds no
    // GPU write the CPU is missing, so the copy back is elided and the CPU's own
    // copy is what the title reads. A buffer that was bound comes back over the
    // bytes the bindings named, and over the range that was asked for, which is
    // the range the caller is about to read.
    std::vector<blackwall::gpu::ShadowUploadRange> writebacks;
    if (UavWritebackEnabled() && g_uav_tables_bound.load(std::memory_order_relaxed) == 0) {
        blackwall::gpu::WritebackPlan plan = g_uav_writes.PlanWriteback(
            guest_va, shadow->size, kShadowCoalesceBytes, kMaxShadowRangesPerSubmit);
        if (!plan.writes_back()) {
            g_writeback_elided.fetch_add(1, std::memory_order_relaxed);
            g_writeback_elided_bytes.fetch_add(shadow->size, std::memory_order_relaxed);
            if (TraceEnabled()) {
                std::cerr << "[Blackwall][d3d12_xs] writeback of va=0x" << std::hex << guest_va
                          << std::dec << " elided: no shader was bound to it\n";
            }
            // Both sides hold the same bytes: the bytes the CPU wrote are the
            // bytes the GPU was given, and nothing the GPU wrote is waiting.
            std::vector<blackwall::gpu::DirtyRange> swept;
            shadow->watch.TakeDirtyRanges(swept);
            return 0;
        }
        if (plan.decision == blackwall::gpu::WritebackDecision::kFullResource &&
            GpuDirtyDiffEnabled() && shadow->size >= blackwall::gpu::kDirtyDiffMinBytes) {
            // The bindings named no range, so what a shader changed is found by
            // comparing the resource with the snapshot the pass keeps. A failure
            // leaves the plan as it was, which copies the whole resource back: the
            // pass makes the writeback smaller, never wrong.
            blackwall::gpu::DirtyDiffPlan diff_plan;
            if (blackwall::gpu::PlanDirtyDiff(shadow->size,
                                              blackwall::gpu::kDirtyDiffPageBytes,
                                              blackwall::gpu::kDirtyDiffMinBytes,
                                              blackwall::gpu::kDirtyDiffMaxReportPages,
                                              diff_plan)
                    .ok() &&
                diff_plan.use_gpu) {
                if (!shadow->differ) {
                    shadow->differ = std::make_unique<blackwall::gpu::GpuPageDiffer>();
                    if (!shadow->differ->Initialize(device, shadow->size,
                                                    blackwall::gpu::kDirtyDiffPageBytes)
                             .ok() ||
                        !shadow->differ
                             ->SnapshotFrom(shadow->readback_queue, shadow->watch.base(),
                                            shadow->size)
                             .ok()) {
                        shadow->differ.reset();
                    }
                }
                std::vector<blackwall::gpu::DirtyRange> changed;
                if (shadow->differ &&
                    shadow->differ
                        ->Diff(shadow->readback_queue, shadow->owner->pc_res,
                               static_cast<D3D12_RESOURCE_STATES>(
                                   shadow->owner->tracked_state.load(std::memory_order_relaxed)),
                               changed)
                        .ok() &&
                    !changed.empty()) {
                    g_gpu_diff_passes.fetch_add(1, std::memory_order_relaxed);
                    uint64_t changed_bytes = 0;
                    for (const auto& range : changed) {
                        changed_bytes += range.size;
                        blackwall::gpu::DirtyRange tracked{range.offset, range.size};
                        g_uav_writes.NoteRanges(guest_va, {tracked});
                    }
                    g_gpu_diff_bytes.fetch_add(changed_bytes, std::memory_order_relaxed);
                    plan = g_uav_writes.PlanWriteback(guest_va, shadow->size,
                                                      kShadowCoalesceBytes,
                                                      kMaxShadowRangesPerSubmit);
                }
            }
        }
        if (plan.writes_back()) {
            writebacks = plan.ranges;
        }
    }
    if (writebacks.empty()) {
        writebacks.push_back(wanted);
    } else {
        // The range the caller asked for is read below, so it is part of what comes
        // back however narrow the tracked ranges were.
        writebacks.push_back(wanted);
    }
    // In order, without overlaps: a page named by both a tracked range and the
    // asked range is copied once.
    std::sort(writebacks.begin(), writebacks.end(),
              [](const blackwall::gpu::ShadowUploadRange& a,
                 const blackwall::gpu::ShadowUploadRange& b) { return a.offset < b.offset; });
    {
        std::vector<blackwall::gpu::ShadowUploadRange> merged;
        for (const auto& range : writebacks) {
            if (range.size == 0 || range.offset >= shadow->size) {
                continue;
            }
            blackwall::gpu::ShadowUploadRange clipped = range;
            if (clipped.size > shadow->size - clipped.offset) {
                clipped.size = shadow->size - clipped.offset;
            }
            if (!merged.empty() && clipped.offset <= merged.back().offset + merged.back().size) {
                const uint64_t end = clipped.offset + clipped.size;
                if (end > merged.back().offset + merged.back().size) {
                    merged.back().size = end - merged.back().offset;
                }
                continue;
            }
            merged.push_back(clipped);
        }
        writebacks = std::move(merged);
    }
    if (writebacks.empty()) {
        return -1;
    }

    ID3D12GraphicsCommandList* list = shadow->readback_list;
    // A list is only reset once it has been closed: a fresh one is still
    // recording, and the debug layer refuses a reset of that.
    if (shadow->readback_recorded &&
        (FAILED(shadow->readback_alloc->Reset()) ||
         FAILED(list->Reset(shadow->readback_alloc, nullptr)))) {
        return -3;
    }
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = shadow->owner->pc_res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    const auto recorded = static_cast<D3D12_RESOURCE_STATES>(
        shadow->owner->tracked_state.load(std::memory_order_relaxed));
    b.Transition.StateBefore = recorded;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    if (staged && recorded != D3D12_RESOURCE_STATE_COPY_DEST) {
        list->ResourceBarrier(1, &b);
    }
    uint64_t staged_bytes = 0;
    if (staged) {
        for (const auto& copy : staging_copies) {
            list->CopyBufferRegion(shadow->owner->pc_res, copy.range.offset, staging_upload,
                                   copy.staging_offset, copy.range.size);
            staged_bytes += copy.range.size;
        }
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        g_shadow_ranges.fetch_add(staging_copies.size(), std::memory_order_relaxed);
    }
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (b.Transition.StateBefore != b.Transition.StateAfter) {
        list->ResourceBarrier(1, &b);
    }
    // Each range lands at its own offset in the readback buffer, which is the same
    // offset it holds in the resource and in the CPU's copy, so a range named twice
    // cannot hand back bytes nothing wrote.
    uint64_t readback_end = 0;
    for (const auto& range : writebacks) {
        list->CopyBufferRegion(shadow->readback, range.offset, shadow->owner->pc_res,
                               range.offset, range.size);
        const uint64_t end = range.offset + range.size;
        if (end > readback_end) {
            readback_end = end;
        }
    }
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = recorded;
    if (b.Transition.StateBefore != b.Transition.StateAfter) {
        list->ResourceBarrier(1, &b);
    }
    ID3D12Resource* readback = shadow->readback;
    ID3D12Fence* fence = shadow->readback_fence;
    ID3D12CommandQueue* queue = shadow->readback_queue;
    if (FAILED(list->Close())) {
        if (staging_upload) staging_upload->Release();
        return -3;
    }
    shadow->readback_recorded = true;
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    shadow->readback_value += 1;
    const UINT64 value = shadow->readback_value;
    if (FAILED(queue->Signal(fence, value))) {
        if (staging_upload) staging_upload->Release();
        return -3;
    }
    // The staging bytes went out on this queue too, but its fence is not
    // signalled for them: `upload_fence` is the title queue's, and a value from
    // a second queue would let a later wait return while the title queue is
    // still reading the same staging bytes. The wait below covers the staging
    // copy instead, because the copy is recorded ahead of the signal.
    fence->SetEventOnCompletion(value, nullptr);

    // The copies above are the only readers of the packed staging buffer, and the
    // wait just covered them.
    if (staging_upload) {
        staging_upload->Release();
        staging_upload = nullptr;
    }

    void* mapped = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(readback_end)};
    if (FAILED(readback->Map(0, &read_range, &mapped)) || !mapped) {
        return -3;
    }
    uint64_t written_back = 0;
    for (const auto& range : writebacks) {
        std::memcpy(static_cast<uint8_t*>(shadow->watch.base()) + range.offset,
                    static_cast<const uint8_t*>(mapped) + range.offset,
                    static_cast<size_t>(range.size));
        written_back += range.size;
    }
    const D3D12_RANGE no_write{0, 0};
    readback->Unmap(0, &no_write);
    // Both sides hold the same bytes now, so the pages the watch still holds are
    // not a write the GPU is missing.
    std::vector<blackwall::gpu::DirtyRange> stale;
    shadow->watch.TakeDirtyRanges(stale);
    // The bindings this writeback answered are spent: the next one starts from
    // nothing again.
    g_uav_writes.Consume(guest_va);
    g_shadow_readbacks.fetch_add(1, std::memory_order_relaxed);
    g_shadow_readback_bytes.fetch_add(written_back, std::memory_order_relaxed);
    g_writeback_bytes.fetch_add(written_back, std::memory_order_relaxed);
    g_writeback_ranges.fetch_add(writebacks.size(), std::memory_order_relaxed);
    // The readback path stages through the same upload path, so its bytes are
    // counted there too; only the copies the readbacks make are left out.
    g_shadow_upload_bytes.fetch_add(staged_bytes, std::memory_order_relaxed);
    return 0;
#else
    (void)guest_va;
    (void)offset;
    (void)size;
    // No resource is shadowed where the host cannot watch a page, so the caller
    // falls through to the memory the shim was asked to shadow itself.
    return -2;
#endif
}

int32_t D3D12XboxReadBackShadow(uint64_t guest_va, uint64_t offset, uint64_t size, void* dst) {
    // A buffer the runner shadows answers with what the GPU wrote into it, so
    // the copy back runs before the bytes are handed out. What that costs the
    // title's thread is measured here, which is the number a run compares with the
    // writeback elided and with the diff pass doing the comparison.
#if defined(_WIN32)
    LARGE_INTEGER wb_freq{}, wb_start{};
    QueryPerformanceFrequency(&wb_freq);
    QueryPerformanceCounter(&wb_start);
#endif
    const int32_t synced = SyncBufferShadowFromGpu(guest_va, offset, size);
#if defined(_WIN32)
    LARGE_INTEGER wb_end{};
    QueryPerformanceCounter(&wb_end);
    if (wb_freq.QuadPart > 0) {
        g_writeback_us.fetch_add(static_cast<uint64_t>((wb_end.QuadPart - wb_start.QuadPart) *
                                                       1000000ll / wb_freq.QuadPart),
                                 std::memory_order_relaxed);
    }
#endif
    if (synced == 0) {
        std::lock_guard<std::mutex> lock(g_buffer_shadows_mutex);
        auto it = g_buffer_shadows.find(guest_va);
        if (it == g_buffer_shadows.end() || !it->second || !it->second->buffer_shadow) {
            return -1;
        }
        GuestBufferShadow* shadow = it->second->buffer_shadow;
        blackwall::gpu::ShadowUploadRange range;
        if (!blackwall::gpu::PlanShadowReadBack(shadow->size, offset, size, range).ok() || !dst) {
            return -1;
        }
        std::memcpy(dst, static_cast<const uint8_t*>(shadow->watch.base()) + range.offset,
                    static_cast<size_t>(range.size));
        return 0;
    }
    if (synced != -2) {
        return -1;  // the buffer is shadowed, and the read itself was refused
    }
    auto st = g_shadows.ReadBack(guest_va, offset, size, dst);
    return st.ok() ? 0 : -1;
}

int32_t D3D12XboxGetShadowSyncStats(D3D12XBOX_SHADOW_SYNC_STATS* out_stats) {
    if (!out_stats) {
        return -1;
    }
    std::memset(out_stats, 0, sizeof(*out_stats));
    {
        std::lock_guard<std::mutex> lock(g_buffer_shadows_mutex);
        out_stats->ShadowBuffers = static_cast<uint64_t>(g_buffer_shadows.size());
    }
    out_stats->ShadowBytes = g_shadow_bytes.load(std::memory_order_relaxed);
    out_stats->Uploads = g_shadow_uploads.load(std::memory_order_relaxed);
    out_stats->UploadRanges = g_shadow_ranges.load(std::memory_order_relaxed);
    out_stats->UploadBytes = g_shadow_upload_bytes.load(std::memory_order_relaxed);
    out_stats->SkippedBuffers = g_shadow_skips.load(std::memory_order_relaxed);
    out_stats->RefusedBuffers = g_shadow_refusals.load(std::memory_order_relaxed);
    out_stats->ReadBacks = g_shadow_readbacks.load(std::memory_order_relaxed);
    out_stats->ReadBackBytes = g_shadow_readback_bytes.load(std::memory_order_relaxed);
    out_stats->WritebackBytes = g_writeback_bytes.load(std::memory_order_relaxed);
    out_stats->WritebackRanges = g_writeback_ranges.load(std::memory_order_relaxed);
    out_stats->ElidedWritebacks = g_writeback_elided.load(std::memory_order_relaxed);
    out_stats->ElidedBytes = g_writeback_elided_bytes.load(std::memory_order_relaxed);
    out_stats->GpuDiffPasses = g_gpu_diff_passes.load(std::memory_order_relaxed);
    out_stats->GpuDiffBytes = g_gpu_diff_bytes.load(std::memory_order_relaxed);
    out_stats->GpuUploadBuffers = g_gpu_upload_buffers.load(std::memory_order_relaxed);
    out_stats->GpuUploadFallbacks = g_gpu_upload_fallbacks.load(std::memory_order_relaxed);
    out_stats->GpuUploadFlushes = g_gpu_upload_flushes.load(std::memory_order_relaxed);
    out_stats->GpuUploadFlushRanges = g_gpu_upload_flush_ranges.load(std::memory_order_relaxed);
    out_stats->GpuUploadFlushBytes = g_gpu_upload_flush_bytes.load(std::memory_order_relaxed);
    return 0;
}

// F30: the host heaps, the placements in them and the shared page registry.
int32_t D3D12XboxGetHeapPlacementStats(D3D12XBOX_HEAP_PLACEMENT_STATS* out_stats) {
    if (!out_stats) {
        return -1;
    }
    std::memset(out_stats, 0, sizeof(*out_stats));
    out_stats->Heaps = g_heap_count.load(std::memory_order_relaxed);
    out_stats->HostHeaps = g_host_heap_count.load(std::memory_order_relaxed);
    out_stats->HostHeapBytes = g_host_heap_bytes.load(std::memory_order_relaxed);
    out_stats->OpenedHeaps = g_opened_heap_count.load(std::memory_order_relaxed);
    out_stats->RefusedHeaps = g_heap_refusals.load(std::memory_order_relaxed);
    out_stats->PlacedResources = g_placed_resource_count.load(std::memory_order_relaxed);
    out_stats->CommittedFallbacks = g_placed_fallback_count.load(std::memory_order_relaxed);
    out_stats->AliasedPlacements = g_aliased_placement_count.load(std::memory_order_relaxed);
    out_stats->AliasedBytes = g_aliased_bytes.load(std::memory_order_relaxed);
    const blackwall::XMemPageRegistrySnapshot registry =
        blackwall::SharedXMemPageRegistry().Snapshot();
    out_stats->XMemRanges = registry.ranges;
    out_stats->XMemHeaps = registry.heap_ranges;
    out_stats->XMemBytes = registry.bytes;
    out_stats->XMemPages = registry.pages;
#if defined(_WIN32)
    // F38: the pool's own counters and the address directory's. Both are read
    // under their own locks, so a run that reports while a frame is in flight
    // gets one consistent answer per structure and not a torn one.
    VramSlabArena& arena = SharedVramSlabs();
    {
        std::lock_guard<std::mutex> lock(arena.mutex);
        const blackwall::gpu::VramSlabPoolStats pool = arena.pool.GetStats();
        out_stats->VramSlabs = pool.slabs;
        out_stats->VramSlabBytes = pool.committed_bytes;
        out_stats->VramSlabBlocks = pool.blocks_in_use;
        out_stats->VramSlabUsableBytes = pool.bytes_in_use;
        out_stats->VramSlabReuses = pool.reuses;
        out_stats->VramSlabRefusals = pool.refusals;
    }
    const blackwall::XMemGpuVaDirectoryStats directory = g_gpu_va_directory.GetStats();
    out_stats->GpuVaPages = directory.pages;
    out_stats->GpuVaDirectories = directory.directories;
    out_stats->GpuVaLookups = directory.mapped + directory.unmapped + directory.out_of_space;
    // F76: the fault buffer (u253) and the speculative page preparation. The
    // buffer's own counters come from its stats, so a frame that reports while
    // a record lands gets one consistent answer; the speculative and backfill
    // counts are the atomics the dispatch and present paths bump.
    const blackwall::XMemGpuVaFaultStats faults = g_gpu_va_faults.GetStats();
    out_stats->GpuVaFaultsRecorded = faults.recorded;
    out_stats->GpuVaFaultsPending = faults.pages - faults.drained;
    out_stats->GpuVaFaultsDrained = faults.drained;
    out_stats->GpuVaSpecCandidates = g_gpuva_spec_candidates.load(std::memory_order_relaxed);
    out_stats->GpuVaSpecHits = g_gpuva_spec_hits.load(std::memory_order_relaxed);
    out_stats->GpuVaSpecPreps = g_gpuva_spec_preps.load(std::memory_order_relaxed);
    out_stats->GpuVaBackfills = g_gpuva_backfill_mapped.load(std::memory_order_relaxed);
    out_stats->GpuVaFaultsUnresolved = g_gpuva_backfill_unresolved.load(std::memory_order_relaxed);
#endif
    return 0;
}

int32_t D3D12XboxAdvanceFrameBoundary(void) {
#if defined(_WIN32)
    g_frame_epoch.fetch_add(1, std::memory_order_relaxed);
    // F76: a headless run's frame boundary is a present the swap chain never
    // saw, so the fault readback runs here too.
    DrainGpuVaFaultsForFrame();
#endif
    return 0;
}

// The mode a texture's console memory is built in. Setting it after that memory
// exists would leave the title's bytes addressed in one mode and the runner's
// copy in another, so a texture that already has memory refuses the change
// instead of mixing the two.
int32_t D3D12XboxSetTextureSwizzleMode(void* resource, uint32_t xg_swizzle_mode) {
#if defined(_WIN32)
    if (!resource) return -1;
    auto* obj = static_cast<XboxD3D12ResourceProxy*>(resource);
    const uint32_t format = static_cast<uint32_t>(obj->guest_format);
    if (!blackwall::gpu::xg::IsSwizzleModeAddressed(xg_swizzle_mode, format)) {
        return -1;  // a mode this runner cannot address, or one with no pattern here
    }
    std::lock_guard<std::mutex> lock(g_guest_textures_mutex);
    if (obj->guest_memory) return -1;
    obj->guest_swizzle_mode = xg_swizzle_mode;
    return 0;
#else
    (void)resource;
    (void)xg_swizzle_mode;
    return -1;
#endif
}

int32_t D3D12XboxGetTextureSwizzleMode(void* resource, uint32_t* out_swizzle_mode) {
#if defined(_WIN32)
    if (!resource || !out_swizzle_mode) return -1;
    std::lock_guard<std::mutex> lock(g_guest_textures_mutex);
    *out_swizzle_mode = static_cast<XboxD3D12ResourceProxy*>(resource)->guest_swizzle_mode;
    return 0;
#else
    (void)resource;
    (void)out_swizzle_mode;
    return -1;
#endif
}

int32_t D3D12XboxGetTiledTextureStats(D3D12XBOX_TILED_TEXTURE_STATS* out_stats) {
    if (!out_stats) {
        return -1;
    }
    std::memset(out_stats, 0, sizeof(*out_stats));
#if defined(_WIN32)
    {
        std::lock_guard<std::mutex> lock(g_guest_textures_mutex);
        out_stats->GuestTextures = static_cast<uint64_t>(g_guest_textures.size());
    }
    out_stats->GuestTextureBytes = g_guest_texture_bytes.load(std::memory_order_relaxed);
    out_stats->TextureUploads = g_texture_batches.load(std::memory_order_relaxed);
    out_stats->UploadedTextures = g_upload_textures.load(std::memory_order_relaxed);
    out_stats->UploadedSubresources = g_texture_subresources.load(std::memory_order_relaxed);
    out_stats->UploadedRows = g_texture_rows.load(std::memory_order_relaxed);
    out_stats->UploadedTiles = g_texture_tiles.load(std::memory_order_relaxed);
    out_stats->UploadedBytes = g_upload_bytes.load(std::memory_order_relaxed);
    out_stats->PartialSubresources = g_texture_partial_subresources.load(std::memory_order_relaxed);
    out_stats->TextureReadBacks = g_texture_readbacks.load(std::memory_order_relaxed);
    out_stats->ReadBackSubresources = g_texture_readback_subresources.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_tiled_mutex);
        out_stats->ReservedResources = static_cast<uint64_t>(g_tiled_resources);
    }
    out_stats->TileMappings = g_tile_mappings.load(std::memory_order_relaxed);
    out_stats->TileMappingRefusals = g_tile_mapping_refusals.load(std::memory_order_relaxed);
    out_stats->TilesMapped = g_tiles_mapped.load(std::memory_order_relaxed);
    out_stats->TilesUnmapped = g_tiles_unmapped.load(std::memory_order_relaxed);
    out_stats->TileCopies = g_tile_copies.load(std::memory_order_relaxed);
    out_stats->TileCopyRefusals = g_tile_copy_refusals.load(std::memory_order_relaxed);
#endif
    return 0;
}

int32_t D3D12XboxReadBackTexture(uint64_t guest_va, uint32_t mip, uint32_t slice, void* out_rows,
                                 uint32_t row_pitch) {
#if defined(_WIN32)
    if (guest_va == 0 || !out_rows) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_guest_textures_mutex);
    XboxD3D12ResourceProxy* tex = nullptr;
    for (XboxD3D12ResourceProxy* candidate : g_guest_textures) {
        if (!candidate || !candidate->guest_memory) continue;
        if (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(candidate->guest_memory->base)) ==
            guest_va) {
            tex = candidate;
            break;
        }
    }
    if (!tex) {
        // No copy of the console's layout is kept for this texture, so there is
        // nowhere to retile into and nothing that could be handed out.
        return -1;
    }
    ID3D12Device* device = nullptr;
    if (FAILED(tex->pc_res->GetDevice(IID_PPV_ARGS(&device))) || !device) {
        return -1;
    }
    GuestTextureMemory& mem = *tex->guest_memory;
    const D3D12_RESOURCE_DESC d = tex->pc_res->GetDesc();
    if (mip >= d.MipLevels || slice >= d.DepthOrArraySize) {
        device->Release();
        return -1;
    }
    const UINT subresource = mip + slice * d.MipLevels;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT num_rows = 0;
    UINT64 row_bytes = 0;
    UINT64 total = 0;
    device->GetCopyableFootprints(&d, subresource, 1, 0, &fp, &num_rows, &row_bytes, &total);
    // Both counts are in the layout's own elements, which are 4x4 blocks for a
    // block-compressed texture and texels otherwise, so the copy below needs no
    // scaling: the whole subresource is copied with no box and then retiled one
    // element row at a time. `GuestLayoutMatchesHost` is what makes the host's
    // block rows and the layout's the same count, so a block-compressed texture
    // that reaches here is copied in full rather than a quarter of it.
    const uint32_t rows = std::min<uint32_t>(num_rows, mem.layout.Plane[0].MipLayout[mip].HeightElements);
    if (total == 0 || rows == 0) {
        device->Release();
        return -1;
    }

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* readback = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    const bool ready =
        SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  IID_PPV_ARGS(&readback))) &&
        SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(&alloc))) &&
        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                           IID_PPV_ARGS(&list))) &&
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));

    if (TraceEnabled()) {
        std::cerr << "[Blackwall][d3d12_xs] ReadBackTexture(va=0x" << std::hex << guest_va
                  << std::dec << ", mip=" << mip << ", slice=" << slice << ", rows=" << rows
                  << ", bytes=" << total << ", ready=" << (ready ? 1 : 0) << ")\n";
    }
    bool mapped_ok = false;
    if (ready) {
        // The state the title's own barrier recorded, so the texture is not
        // transitioned from a state it is not in.
        const auto state =
            static_cast<D3D12_RESOURCE_STATES>(tex->tracked_state.load(std::memory_order_relaxed));
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = tex->pc_res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = state;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        const bool transition = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
        if (transition) list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = tex->pc_res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = subresource;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        if (transition) {
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list->ResourceBarrier(1, &b);
        }
        if (SUCCEEDED(list->Close())) {
            // The list is a DIRECT one (a copy queue takes no barrier, and the
            // texture has to be transitioned), so it runs on a DIRECT queue of
            // its own, which keeps the copy off the queue the title submits on.
            ID3D12CommandQueue* queue = nullptr;
            D3D12_COMMAND_QUEUE_DESC qd = {};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) && queue) {
                ID3D12CommandList* lists[] = {list};
                queue->ExecuteCommandLists(1, lists);
                if (SUCCEEDED(queue->Signal(fence, 1))) {
                    // A null event makes the wait return when the value is
                    // reached, and a removed device completes its fences.
                    fence->SetEventOnCompletion(1, nullptr);
                }
                void* mapped = nullptr;
                const D3D12_RANGE read_range{0, static_cast<SIZE_T>(total)};
                const HRESULT map_hr = readback->Map(0, &read_range, &mapped);
                mapped_ok = SUCCEEDED(map_hr) && mapped != nullptr;
                if (TraceEnabled()) {
                    std::cerr << "[Blackwall][d3d12_xs] ReadBackTexture map=0x" << std::hex
                              << static_cast<uint32_t>(map_hr) << std::dec << "\n";
                }
                if (mapped_ok) {
                    // The host's rows are retiled into the console's layout, in
                    // the same copy of the memory the title writes into, so that
                    // a CPU read through that address sees what the GPU wrote.
                    blackwall::gpu::xg::CopyRowsIntoSubresource(
                        mem.layout, mem.base, mip, slice, 0, rows,
                        static_cast<const uint8_t*>(mapped) + fp.Offset,
                        fp.Footprint.RowPitch);
                    const D3D12_RANGE no_write{0, 0};
                    readback->Unmap(0, &no_write);
                    // Both sides hold the same bytes now, so the pages the watch
                    // still reports are not a write the GPU is missing.
                    std::vector<blackwall::gpu::DirtyRange> stale;
                    mem.watch->TakeDirtyRanges(stale);
                    g_texture_readbacks.fetch_add(1, std::memory_order_relaxed);
                    g_texture_readback_subresources.fetch_add(1, std::memory_order_relaxed);
                }
                queue->Release();
            }
        }
    }
    if (fence) fence->Release();
    if (list) list->Release();
    if (alloc) alloc->Release();
    if (readback) readback->Release();
    device->Release();
    if (!ready || !mapped_ok) {
        return -1;
    }
    // The rows are handed out in the console's own order, which is the order a
    // CPU read of the same bytes would see.
    return blackwall::gpu::xg::CopyRowsFromSubresource(mem.layout, mem.base, mip, slice, 0, rows,
                                                      out_rows, row_pitch)
               ? 0
               : -1;
#else
    (void)guest_va;
    (void)mip;
    (void)slice;
    (void)out_rows;
    (void)row_pitch;
    return -1;
#endif
}

int32_t D3D12XboxClampIndirectArguments(uint32_t kind,
                                        uint32_t stride,
                                        uint32_t count,
                                        uint32_t* args,
                                        const uint64_t* buffer_sizes,
                                        uint32_t buffer_count) {
    auto st = blackwall::gpu::ClampIndirectArguments(
        kind, stride, count, args, buffer_sizes, buffer_count);
    return st.ok() ? 0 : -1;
}

int32_t D3D12XboxGetSpillArenaStats(D3D12XBOX_SPILL_ARENA_STATS* out_stats) {
    if (!out_stats) return -1;
    out_stats->Bound = g_spill_arena_bound.load(std::memory_order_relaxed);
    out_stats->Unbound = g_spill_arena_unbound.load(std::memory_order_relaxed);
    uint64_t bytes = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& kv : g_devices) {
            if (kv.second && kv.second->spill_arena_bytes != 0) {
                bytes = kv.second->spill_arena_bytes;
                break;
            }
        }
    }
    out_stats->ArenaBytes = bytes;
    return 0;
}

int32_t D3D12XboxGetIndirectClampStats(D3D12XBOX_INDIRECT_CLAMP_STATS* out_stats) {
    if (!out_stats) return -1;
    out_stats->CpuClamped = g_indirect_clamped.load(std::memory_order_relaxed);
    out_stats->GpuClamped = g_indirect_gpu_clamped.load(std::memory_order_relaxed);
    out_stats->GpuDispatches = g_indirect_gpu_dispatches.load(std::memory_order_relaxed);
    out_stats->GpuRecords = g_indirect_gpu_records.load(std::memory_order_relaxed);
    out_stats->CountClamped = g_indirect_count_clamped.load(std::memory_order_relaxed);
    out_stats->Forwarded = g_indirect_forwarded.load(std::memory_order_relaxed);
    out_stats->Refused = g_indirect_refused.load(std::memory_order_relaxed);
    out_stats->GpuFailures = g_indirect_gpu_failures.load(std::memory_order_relaxed);
    return 0;
}

// ---------------------------------------------------------------------------
// Milestone 6: Shader Inspection, Root Signatures, Descriptor Heaps & PSOs
// ---------------------------------------------------------------------------
int32_t D3D12XboxInspectShader(
    const D3D12XBOX_SHADER_BYTECODE* shader,
    D3D12XBOX_SHADER_INSPECTION* out_info) {
    if (!shader || !shader->Bytecode || shader->BytecodeLength == 0 || !out_info) {
        return -1;
    }
    std::memset(out_info, 0, sizeof(*out_info));
    const auto* bytes = static_cast<const uint8_t*>(shader->Bytecode);
    std::vector<uint8_t> buf(bytes, bytes + shader->BytecodeLength);
    blackwall::ShaderModuleInfo info{};
    auto st = blackwall::InspectShaderContainer(buf, info);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }
    out_info->ContainerKind = static_cast<uint32_t>(info.kind);
    out_info->Stage = static_cast<uint32_t>(info.stage);
    out_info->ShaderModelMajor = info.shader_model_major;
    out_info->ShaderModelMinor = info.shader_model_minor;
    out_info->ChunkCount = info.chunk_count;
    out_info->InputParamCount = info.input_param_count;
    out_info->OutputParamCount = info.output_param_count;
    out_info->HasRaytracingExports = info.has_raytracing_exports ? 1u : 0u;
    out_info->HasEmbeddedRootSignature = info.has_embedded_root_signature ? 1u : 0u;
    out_info->HasXboxPrivateChunks = info.has_xbox_private_chunks ? 1u : 0u;
    out_info->ContentHash = info.content_hash;
    return 0;
}

int32_t D3D12XboxCreateRootSignature(
    uint64_t device_handle,
    const D3D12XBOX_ROOT_SIGNATURE_DESC* desc,
    uint64_t* out_root_sig_handle) {
    if (!desc || !out_root_sig_handle) {
        return -1;
    }
    *out_root_sig_handle = 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto entry = std::make_unique<RootSignatureEntry>();
    entry->desc = *desc;

#if defined(_WIN32)
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev) {
        return -3;
    }
    std::vector<D3D12_ROOT_PARAMETER> params;
    if (desc->NumRootConstants32Bit > 0) {
        entry->constants_param_idx = static_cast<int32_t>(params.size());
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p.Constants.ShaderRegister = 0;
        p.Constants.RegisterSpace = 0;
        p.Constants.Num32BitValues = desc->NumRootConstants32Bit;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }
    for (uint32_t i = 0; i < desc->NumCbvs; ++i) {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p.Descriptor.ShaderRegister = (desc->NumRootConstants32Bit > 0 ? 1u : 0u) + i;
        p.Descriptor.RegisterSpace = 0;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }
    for (uint32_t i = 0; i < desc->NumSrvs; ++i) {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p.Descriptor.ShaderRegister = i;
        p.Descriptor.RegisterSpace = 0;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }
    for (uint32_t i = 0; i < desc->NumUavs; ++i) {
        if (i == 0) {
            entry->uav0_param_idx = static_cast<int32_t>(params.size());
        }
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p.Descriptor.ShaderRegister = i;
        p.Descriptor.RegisterSpace = 0;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }
    // Issue #96: the spill arena, as a root UAV of its own at register 1.  The
    // lift gives the lifted `scratch_*` accesses that register, so a signature
    // that stops below it has no parameter for them; one that already reaches
    // register 1 is the title's own UAV and nothing is added.
    if (SpillArenaEnabled() && desc->NumUavs <= 1u) {
        entry->spill_param_idx = static_cast<int32_t>(params.size());
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p.Descriptor.ShaderRegister = 1u;
        p.Descriptor.RegisterSpace = 0;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = static_cast<UINT>(params.size());
    rs_desc.pParameters = params.empty() ? nullptr : params.data();
    rs_desc.NumStaticSamplers = 0;
    rs_desc.pStaticSamplers = nullptr;
    rs_desc.Flags = desc->Flags
        ? static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(desc->Flags)
        : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ID3DBlob* sig_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    HRESULT hr = CallSystemD3D12SerializeRootSignature(
        &rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &err_blob);
    if (err_blob) err_blob->Release();
    if (FAILED(hr) || !sig_blob) {
        if (sig_blob) sig_blob->Release();
        return static_cast<int32_t>(hr);
    }

    hr = native_dev->CreateRootSignature(
        0,
        sig_blob->GetBufferPointer(),
        sig_blob->GetBufferSize(),
        __uuidof(ID3D12RootSignature),
        reinterpret_cast<void**>(&entry->native));
    // The digest of the signature the host was given, which names the pipeline
    // library entries built against it (stage C3). It follows the serialized
    // bytes, so it is the same in every run that builds the same signature and
    // says nothing about the handle this session knows the signature by.
    entry->blob_digest = CacheDigest(sig_blob->GetBufferPointer(), sig_blob->GetBufferSize());
    sig_blob->Release();
    if (FAILED(hr) || !entry->native) {
        return static_cast<int32_t>(hr);
    }
#endif

    const uint64_t handle = dev.next_root_sig_handle++;
    dev.root_signatures[handle] = std::move(entry);
    *out_root_sig_handle = handle;
    return 0;
}

int32_t D3D12XboxDestroyRootSignature(uint64_t device_handle, uint64_t root_sig_handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    return it->second->root_signatures.erase(root_sig_handle) > 0 ? 0 : -2;
}

// ---------------------------------------------------------------------------
// C2: bindless descriptor tables and root signature remapping
// ---------------------------------------------------------------------------
//
// A console root signature is not written the way a host one is: a bindless
// table is a window of the shader-visible heap that the title indexes into
// freely, and its root parameters name the console's registers directly. The
// host wants a descriptor table over a fixed register range and a GPU handle
// published at draw time.
//
// So a console signature is remapped once, when it is made (the plan below
// keeps the console's slot order, so a title's
// `SetGraphicsRootDescriptorTable(n, ...)` reaches the parameter it named), and
// its parameters are bound as the title binds them. Nothing is published on the
// host until a draw or a dispatch actually needs it, and a heap that was
// written since a table was bound is resolved again before that draw or
// dispatch runs.

// The DWORDs one host root parameter costs against the host's documented
// 64-DWORD root signature budget: one per 32-bit constant, one per descriptor
// table, and two per root descriptor.
static uint32_t RootParameterCost(uint32_t kind, uint32_t num_32bit_values) {
    switch (kind) {
        case D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS:
            return num_32bit_values;
        case D3D12XBOX_ROOT_PARAMETER_KIND_TABLE:
            return 1u;
        default:
            return 2u;
    }
}

// The register class a parameter binds into, and the register window it covers,
// so that two parameters of one signature cannot claim the same register. A
// bindless table claims the registers its entry count spans, because that is
// the range the host table is declared over.
static bool RootParameterRegisterWindow(const D3D12XBOX_ROOT_PARAMETER_DESC& p,
                                        uint32_t& out_class,
                                        uint32_t& out_begin,
                                        uint32_t& out_end) {
    uint32_t span = 1u;
    switch (p.Kind) {
        case D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS:
            out_class = 0u;  // the b registers
            break;
        case D3D12XBOX_ROOT_PARAMETER_KIND_CBV:
            out_class = 1u;
            break;
        case D3D12XBOX_ROOT_PARAMETER_KIND_SRV:
            out_class = 2u;
            break;
        case D3D12XBOX_ROOT_PARAMETER_KIND_UAV:
            out_class = 3u;
            break;
        case D3D12XBOX_ROOT_PARAMETER_KIND_TABLE:
            switch (p.RangeType) {
                case D3D12XBOX_DESCRIPTOR_RANGE_CBV: out_class = 1u; break;
                case D3D12XBOX_DESCRIPTOR_RANGE_SRV: out_class = 2u; break;
                case D3D12XBOX_DESCRIPTOR_RANGE_UAV: out_class = 3u; break;
                case D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER: out_class = 4u; break;
                default: return false;
            }
            span = p.NumDescriptors;
            break;
        default:
            return false;
    }
    if (span == 0u || p.ShaderRegister > 0xFFFFFFFFu - span) {
        return false;
    }
    out_begin = p.ShaderRegister;
    out_end = p.ShaderRegister + span;
    return true;
}

int32_t D3D12XboxPlanBindlessRootSignature(
    const D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC* desc,
    D3D12XBOX_ROOT_PARAMETER_REMAP* remaps,
    uint32_t capacity,
    D3D12XBOX_ROOT_SIGNATURE_PLAN* out_plan,
    uint32_t* out_bad_parameter) {
    if (out_bad_parameter) {
        *out_bad_parameter = 0xFFFFFFFFu;
    }
    if (!desc || !out_plan || !desc->Parameters) {
        return -1;
    }
    if (desc->NumParameters == 0 || desc->NumParameters > D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT) {
        return -1;
    }
    // The per-parameter remap is optional (a caller that only wants the totals
    // and the refusals passes none), but a caller that asks for it gets all of
    // it or none.
    if (remaps != nullptr) {
        if (capacity < desc->NumParameters) {
            return -1;
        }
    } else if (capacity != 0) {
        return -1;
    }

    D3D12XBOX_ROOT_SIGNATURE_PLAN plan{};
    plan.NumParameters = desc->NumParameters;
    plan.FirstUavRootDescriptor = 0xFFFFFFFFu;

    // A parameter the host cannot take names itself: every refusal below
    // reports its index, so a title's own signature can be pointed at.
    const auto fail = [&](uint32_t index) {
        if (out_bad_parameter) {
            *out_bad_parameter = index;
        }
        return -1;
    };

    uint32_t total_cost = 0;
    for (uint32_t i = 0; i < desc->NumParameters; ++i) {
        const D3D12XBOX_ROOT_PARAMETER_DESC& p = desc->Parameters[i];
        if (p.Flags != 0u) {
            return fail(i);
        }
        // The host's own shader visibilities end at mesh shaders; a value past
        // them is not one the host will take.
        if (p.Visibility > 7u) {
            return fail(i);
        }

        D3D12XBOX_ROOT_PARAMETER_REMAP r{};
        r.HostSlot = i;  // the console's parameter order is the host's slot order
        r.Kind = p.Kind;
        r.ShaderRegister = p.ShaderRegister;
        r.RegisterSpace = p.RegisterSpace;

        switch (p.Kind) {
            case D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS:
                if (p.Num32BitValues == 0u || p.Num32BitValues > D3D12XBOX_ROOT_CONSTANTS_MAX) {
                    return fail(i);
                }
                r.HostType = static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS);
                r.NumDescriptors = p.Num32BitValues;
                plan.Total32BitValues += p.Num32BitValues;
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_CBV:
            case D3D12XBOX_ROOT_PARAMETER_KIND_SRV:
            case D3D12XBOX_ROOT_PARAMETER_KIND_UAV:
                r.HostType = p.Kind == D3D12XBOX_ROOT_PARAMETER_KIND_CBV
                                 ? static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_CBV)
                                 : (p.Kind == D3D12XBOX_ROOT_PARAMETER_KIND_SRV
                                        ? static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_SRV)
                                        : static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_UAV));
                r.NumDescriptors = 1u;
                plan.NumRootDescriptors += 1u;
                if (p.Kind == D3D12XBOX_ROOT_PARAMETER_KIND_UAV &&
                    plan.FirstUavRootDescriptor == 0xFFFFFFFFu) {
                    plan.FirstUavRootDescriptor = i;
                }
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_TABLE:
                if (p.NumDescriptors == 0u) {
                    return fail(i);
                }
                if (p.RangeType > D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER) {
                    return fail(i);
                }
                if (p.BaseDescriptor > 0xFFFFFFFFu - p.NumDescriptors) {
                    return fail(i);
                }
                // A sampler table comes from the sampler heap and a CBV/SRV/UAV
                // table from the view heap: the host's two heaps hold
                // descriptors of different sizes, so a table cannot be resolved
                // from the wrong one.
                if ((p.RangeType == D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER) !=
                    (p.HeapType == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
                    return fail(i);
                }
                if (p.HeapType != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                    p.HeapType != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                    return fail(i);
                }
                r.HostType = static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE);
                r.RangeType = p.RangeType;
                r.HeapType = p.HeapType;
                r.BaseDescriptor = p.BaseDescriptor;
                r.NumDescriptors = p.NumDescriptors;
                plan.NumTables += 1u;
                if (p.HeapType == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                    plan.NumTablesFromSamplerHeap += 1u;
                } else {
                    plan.NumTablesFromViewHeap += 1u;
                }
                break;
            default:
                return fail(i);
        }

        uint32_t cls = 0u;
        uint32_t begin = 0u;
        uint32_t end = 0u;
        if (!RootParameterRegisterWindow(p, cls, begin, end)) {
            return fail(i);
        }
        r.Cost = RootParameterCost(p.Kind, p.Num32BitValues);
        total_cost += r.Cost;
        if (total_cost > D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT) {
            return fail(i);
        }
        if (remaps != nullptr) {
            remaps[i] = r;
        }
    }

    // Two parameters of the same kind and space whose register windows overlap
    // cannot both be bound: the host would read the second over the first.
    for (uint32_t i = 0; i < desc->NumParameters; ++i) {
        uint32_t class_i = 0u;
        uint32_t begin_i = 0u;
        uint32_t end_i = 0u;
        if (!RootParameterRegisterWindow(desc->Parameters[i], class_i, begin_i, end_i)) {
            return fail(i);
        }
        for (uint32_t j = i + 1u; j < desc->NumParameters; ++j) {
            uint32_t class_j = 0u;
            uint32_t begin_j = 0u;
            uint32_t end_j = 0u;
            if (!RootParameterRegisterWindow(desc->Parameters[j], class_j, begin_j, end_j)) {
                return fail(j);
            }
            if (class_i != class_j ||
                desc->Parameters[i].RegisterSpace != desc->Parameters[j].RegisterSpace) {
                continue;
            }
            if (begin_i < end_j && begin_j < end_i) {
                return fail(j);
            }
        }
    }

    plan.Cost = total_cost;
    *out_plan = plan;
    return 0;
}

int32_t D3D12XboxCreateBindlessRootSignature(
    uint64_t device_handle,
    const D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC* desc,
    uint64_t* out_root_sig_handle) {
    if (!desc || !out_root_sig_handle) {
        return -1;
    }
    *out_root_sig_handle = 0;

    // The console's own count is untrusted, so it is bounded here, before any
    // array is sized from it: a count past the host's 64-DWORD root signature
    // budget names a signature the host could not take anyway, and sizing a
    // vector from it would ask the process for that many remaps. The plan below
    // applies the same limit, but only after this allocation has happened.
    if (desc->NumParameters == 0u ||
        desc->NumParameters > D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT) {
        return -1;
    }

    // The plan is a decision over plain values, so it is made before the device
    // is held and before any host signature is built from it.
    std::vector<D3D12XBOX_ROOT_PARAMETER_REMAP> remaps(desc->NumParameters);
    D3D12XBOX_ROOT_SIGNATURE_PLAN plan{};
    if (D3D12XboxPlanBindlessRootSignature(desc, remaps.data(),
                                           static_cast<uint32_t>(remaps.size()), &plan,
                                           nullptr) != 0) {
        return -1;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto entry = std::make_unique<RootSignatureEntry>();

#if defined(_WIN32)
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev) {
        return -3;
    }
    // One range per table, reserved up front: the root parameters point into
    // this array, so it must not grow while they are being filled.
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
    ranges.reserve(plan.NumTables);
    std::vector<D3D12_ROOT_PARAMETER> params(desc->NumParameters);
    for (uint32_t i = 0; i < desc->NumParameters; ++i) {
        const D3D12XBOX_ROOT_PARAMETER_DESC& p = desc->Parameters[i];
        const D3D12XBOX_ROOT_PARAMETER_REMAP& r = remaps[i];
        D3D12_ROOT_PARAMETER cp{};
        cp.ParameterType = static_cast<D3D12_ROOT_PARAMETER_TYPE>(r.HostType);
        cp.ShaderVisibility = p.Visibility == 0u
                                  ? D3D12_SHADER_VISIBILITY_ALL
                                  : static_cast<D3D12_SHADER_VISIBILITY>(p.Visibility);
        switch (p.Kind) {
            case D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS:
                cp.Constants.ShaderRegister = p.ShaderRegister;
                cp.Constants.RegisterSpace = p.RegisterSpace;
                cp.Constants.Num32BitValues = p.Num32BitValues;
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_CBV:
            case D3D12XBOX_ROOT_PARAMETER_KIND_SRV:
            case D3D12XBOX_ROOT_PARAMETER_KIND_UAV:
                cp.Descriptor.ShaderRegister = p.ShaderRegister;
                cp.Descriptor.RegisterSpace = p.RegisterSpace;
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_TABLE: {
                D3D12_DESCRIPTOR_RANGE range{};
                range.RangeType = p.RangeType == D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER
                                      ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER
                                      : (p.RangeType == D3D12XBOX_DESCRIPTOR_RANGE_CBV
                                             ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
                                             : (p.RangeType == D3D12XBOX_DESCRIPTOR_RANGE_SRV
                                                    ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV
                                                    : D3D12_DESCRIPTOR_RANGE_TYPE_UAV));
                // The console's table is a window of the heap that the title
                // indexes by entry; the host's range is that many registers of
                // the same kind, starting at the register the console named.
                range.NumDescriptors = p.NumDescriptors;
                range.BaseShaderRegister = p.ShaderRegister;
                range.RegisterSpace = p.RegisterSpace;
                range.OffsetInDescriptorsFromTableStart = 0;
                ranges.push_back(range);
                cp.DescriptorTable.NumDescriptorRanges = 1;
                cp.DescriptorTable.pDescriptorRanges = &ranges.back();
                break;
            }
            default:
                return -1;
        }
        params[i] = cp;
    }

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = static_cast<UINT>(params.size());
    rs_desc.pParameters = params.empty() ? nullptr : params.data();
    rs_desc.NumStaticSamplers = 0;
    rs_desc.pStaticSamplers = nullptr;
    rs_desc.Flags = desc->Flags
                        ? static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(desc->Flags)
                        : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ID3DBlob* sig_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    HRESULT hr = CallSystemD3D12SerializeRootSignature(
        &rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &err_blob);
    if (err_blob) err_blob->Release();
    if (FAILED(hr) || !sig_blob) {
        if (sig_blob) sig_blob->Release();
        return static_cast<int32_t>(hr);
    }
    hr = native_dev->CreateRootSignature(
        0,
        sig_blob->GetBufferPointer(),
        sig_blob->GetBufferSize(),
        __uuidof(ID3D12RootSignature),
        reinterpret_cast<void**>(&entry->native));
    // The digest of the signature the host was given, which names the pipeline
    // library entries built against it (stage C3).
    entry->blob_digest = CacheDigest(sig_blob->GetBufferPointer(), sig_blob->GetBufferSize());
    sig_blob->Release();
    if (FAILED(hr) || !entry->native) {
        return static_cast<int32_t>(hr);
    }
#endif

    entry->bindless = true;
    entry->remap = remaps;
    entry->bindings.resize(remaps.size());
    entry->uav0_param_idx = plan.FirstUavRootDescriptor == 0xFFFFFFFFu
                                ? -1
                                : static_cast<int32_t>(plan.FirstUavRootDescriptor);

    const uint64_t handle = dev.next_root_sig_handle++;
    dev.root_signatures[handle] = std::move(entry);
    *out_root_sig_handle = handle;
    return 0;
}

// The host GPU handle of the first entry of a shader-visible heap, or false
// when the heap cannot be named by a shader at all.
static bool ResolveHeapGpuStart(const DescriptorHeapEntry& heap, uint64_t& out) {
#if defined(_WIN32)
    if (!heap.native) {
        return false;
    }
    if (heap.desc.ShaderVisible == 0u ||
        (heap.desc.Type != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
         heap.desc.Type != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
        return false;
    }
    out = heap.native->GetGPUDescriptorHandleForHeapStart().ptr;
    return true;
#else
    (void)heap;
    (void)out;
    return false;
#endif
}

// F9: releases the heap window a table binding pinned. The heap the binding
// named is looked up again, because a binding can outlive the heap it was made
// against and a release of a run nobody holds would move a live one.
static void ReleaseBindingWindow(D3D12XsDeviceState& dev, RootParameterBinding& binding) {
#if defined(_WIN32)
    if (!binding.window_pinned) return;
    binding.window_pinned = false;
    auto it = dev.descriptor_heaps.find(binding.heap_handle);
    if (it == dev.descriptor_heaps.end() || !it->second->mirror) return;
    DescriptorHeapEntry& heap = *it->second;
    heap.mirror->ReleaseWindow(binding.base_descriptor, binding.num_descriptors);
    // F44: the slots the released window named are no longer pinned, so the
    // mirror may hand them to another console slot. The clears it owes for the
    // host slots it recycled are written here, at the moment the table stops
    // naming them, instead of waiting for an unrelated descriptor write to
    // drain them: a recycled slot must not keep a view of a resource that may
    // already be gone.
    ID3D12Device* native_dev = NativeDeviceOf(dev);
    if (!heap.native || !native_dev) return;
    const D3D12_CPU_DESCRIPTOR_HANDLE start = heap.native->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t host_slot : heap.mirror->TakeClears()) {
        D3D12_CPU_DESCRIPTOR_HANDLE target = start;
        target.ptr += static_cast<SIZE_T>(host_slot) * heap.increment;
        if (static_cast<uint32_t>(heap.desc.Type) == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            D3D12_SAMPLER_DESC d{};
            d.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            d.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            d.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            d.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            d.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            d.MaxLOD = 0.0f;
            native_dev->CreateSampler(&d, target);
        } else {
            D3D12_CONSTANT_BUFFER_VIEW_DESC d{};
            native_dev->CreateConstantBufferView(&d, target);
        }
    }
#else
    (void)dev;
    (void)binding;
#endif
}

int32_t D3D12XboxSetRootTable(uint64_t device_handle,
                              uint64_t root_sig_handle,
                              uint32_t root_param_index,
                              uint64_t heap_handle,
                              uint32_t base_descriptor,
                              uint32_t num_descriptors) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto rs_it = dev.root_signatures.find(root_sig_handle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }
    RootSignatureEntry& rs = *rs_it->second;
    if (!rs.bindless || root_param_index >= rs.remap.size()) {
        return -1;
    }
    const D3D12XBOX_ROOT_PARAMETER_REMAP& r = rs.remap[root_param_index];
    if (r.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_TABLE) {
        dev.root_binding_stats.TablesRefused += 1;
        return -1;
    }
    if (num_descriptors == 0u || num_descriptors != r.NumDescriptors) {
        // The register range the signature declares is fixed, so a window of a
        // different size is a different table and cannot use this parameter.
        dev.root_binding_stats.TablesRefused += 1;
        return -1;
    }
    auto heap_it = dev.descriptor_heaps.find(heap_handle);
    if (heap_it == dev.descriptor_heaps.end()) {
        return -2;
    }
    DescriptorHeapEntry& heap = *heap_it->second;
    if (heap.desc.Type != r.HeapType || heap.desc.ShaderVisible == 0u) {
        dev.root_binding_stats.TablesRefused += 1;
        return -1;
    }
    if (base_descriptor >= heap.desc.NumDescriptors ||
        num_descriptors > heap.desc.NumDescriptors - base_descriptor) {
        dev.root_binding_stats.TablesRefused += 1;
        return -1;
    }
    uint64_t gpu_start = 0;
    if (!ResolveHeapGpuStart(heap, gpu_start)) {
        dev.root_binding_stats.TablesRefused += 1;
        return -1;
    }

    // F9: the window is the run a mirrored heap has to place and pin, so the
    // table names the host run the pool gave it and not its console index. A
    // window that cannot be placed - the pool has no free run, or a slot of it
    // is pinned by another table - is refused as a table, not drawn wrong.
    uint32_t host_base_descriptor = base_descriptor;
    if (heap.mirror) {
        RootParameterBinding& previous = rs.bindings[root_param_index];
        if (previous.bound) ReleaseBindingWindow(dev, previous);
        if (!heap.mirror->EnsureWindow(base_descriptor, num_descriptors, host_base_descriptor)) {
            dev.root_binding_stats.TablesRefused += 1;
            return -1;
        }
    }

    RootParameterBinding& b = rs.bindings[root_param_index];
    b.bound = true;
    b.heap_handle = heap_handle;
    b.base_descriptor = base_descriptor;
    b.num_descriptors = num_descriptors;
    b.heap_generation = heap.write_generation;
    b.window_pinned = heap.mirror != nullptr;
    b.table_gpu_handle =
        gpu_start + static_cast<uint64_t>(host_base_descriptor) * heap.increment;
    dev.root_binding_stats.TablesBound += 1;
    return 0;
}

int32_t D3D12XboxSetRootConstants(uint64_t device_handle,
                                  uint64_t root_sig_handle,
                                  uint32_t root_param_index,
                                  const uint32_t* values,
                                  uint32_t count,
                                  uint32_t dest_offset) {
    if (!values || count == 0u) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto rs_it = dev.root_signatures.find(root_sig_handle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }
    RootSignatureEntry& rs = *rs_it->second;
    if (!rs.bindless || root_param_index >= rs.remap.size()) {
        return -1;
    }
    const D3D12XBOX_ROOT_PARAMETER_REMAP& r = rs.remap[root_param_index];
    if (r.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS) {
        return -1;
    }
    const uint32_t total = r.NumDescriptors;  // the parameter's 32-bit value count
    if (dest_offset >= total || count > total - dest_offset) {
        return -1;
    }
    RootParameterBinding& b = rs.bindings[root_param_index];
    b.constants.resize(total, 0u);
    for (uint32_t i = 0; i < count; ++i) {
        b.constants[dest_offset + i] = values[i];
    }
    b.bound = true;
    b.constants_set = (std::max)(b.constants_set, dest_offset + count);
    dev.root_binding_stats.ConstantsBound += 1;
    return 0;
}

int32_t D3D12XboxSetRootDescriptor(uint64_t device_handle,
                                   uint64_t root_sig_handle,
                                   uint32_t root_param_index,
                                   uint64_t gpu_address) {
    if (gpu_address == 0u) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto rs_it = dev.root_signatures.find(root_sig_handle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }
    RootSignatureEntry& rs = *rs_it->second;
    if (!rs.bindless || root_param_index >= rs.remap.size()) {
        return -1;
    }
    const D3D12XBOX_ROOT_PARAMETER_REMAP& r = rs.remap[root_param_index];
    if (r.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_CBV &&
        r.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_SRV &&
        r.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_UAV) {
        return -1;
    }
    RootParameterBinding& b = rs.bindings[root_param_index];
    b.bound = true;
    b.gpu_address = gpu_address;
    dev.root_binding_stats.RootDescriptorsBound += 1;
    return 0;
}

// Publishes the recorded bindings on `cmd`, which is what the console does when
// its command list reaches a draw or a dispatch. A table whose heap moved since
// it was bound is resolved again here, so a stale window never reaches the
// driver. Returns how many parameters were published.
static uint32_t ApplyRootBindings(D3D12XsDeviceState& dev,
                                  RootSignatureEntry& rs,
                                  ID3D12GraphicsCommandList* cmd,
                                  bool compute) {
#if defined(_WIN32)
    if (!rs.bindless || !cmd) {
        return 0;
    }
    uint32_t published = 0u;
    // A shader-visible table is read out of the heap the command list has set,
    // not out of the handle alone, so the heaps the bound tables come from are
    // set here first. One heap of each kind is all the host accepts.
    {
        ID3D12DescriptorHeap* heaps[2] = {nullptr, nullptr};
        UINT heap_count = 0u;
        for (size_t i = 0; i < rs.remap.size(); ++i) {
            if (rs.remap[i].Kind != D3D12XBOX_ROOT_PARAMETER_KIND_TABLE ||
                !rs.bindings[i].bound) {
                continue;
            }
            auto heap_it = dev.descriptor_heaps.find(rs.bindings[i].heap_handle);
            if (heap_it == dev.descriptor_heaps.end() || !heap_it->second->native) {
                continue;
            }
            ID3D12DescriptorHeap* const native = heap_it->second->native;
            const uint32_t slot = heap_it->second->desc.Type ==
                                          D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER
                                      ? 1u
                                      : 0u;
            if (heaps[slot] == nullptr) {
                heaps[slot] = native;
                heap_count += 1u;
            }
        }
        if (heap_count > 0u) {
            if (heaps[0] == nullptr) {
                heaps[0] = heaps[1];
            }
            cmd->SetDescriptorHeaps(heap_count, heaps);
        }
    }
    for (size_t i = 0; i < rs.remap.size(); ++i) {
        const D3D12XBOX_ROOT_PARAMETER_REMAP& r = rs.remap[i];
        RootParameterBinding& b = rs.bindings[i];
        if (!b.bound) {
            continue;
        }
        const UINT slot = static_cast<UINT>(r.HostSlot);
        switch (r.Kind) {
            case D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS:
                if (b.constants_set == 0u || b.constants.empty()) {
                    continue;
                }
                if (compute) {
                    cmd->SetComputeRoot32BitConstants(slot, b.constants_set, b.constants.data(), 0);
                } else {
                    cmd->SetGraphicsRoot32BitConstants(slot, b.constants_set, b.constants.data(), 0);
                }
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_CBV:
                if (compute) {
                    cmd->SetComputeRootConstantBufferView(slot, b.gpu_address);
                } else {
                    cmd->SetGraphicsRootConstantBufferView(slot, b.gpu_address);
                }
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_SRV:
                if (compute) {
                    cmd->SetComputeRootShaderResourceView(slot, b.gpu_address);
                } else {
                    cmd->SetGraphicsRootShaderResourceView(slot, b.gpu_address);
                }
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_UAV:
                // F10: the same binding through the console's own root signature
                // description, which a title can build without the host's slots.
                NoteUavBindingAddress(b.gpu_address);
                if (compute) {
                    cmd->SetComputeRootUnorderedAccessView(slot, b.gpu_address);
                } else {
                    cmd->SetGraphicsRootUnorderedAccessView(slot, b.gpu_address);
                }
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_TABLE: {
                auto heap_it = dev.descriptor_heaps.find(b.heap_handle);
                if (heap_it == dev.descriptor_heaps.end() || !heap_it->second->native) {
                    continue;  // the heap is gone; there is no window to name
                }
                DescriptorHeapEntry& heap = *heap_it->second;
                if (b.heap_generation != heap.write_generation) {
                    uint64_t gpu_start = 0;
                    if (!ResolveHeapGpuStart(heap, gpu_start)) {
                        continue;
                    }
                    // F9: a mirrored window is wherever the pool placed it, so
                    // the run it is named by is read back rather than assumed
                    // to start at the console index.
                    uint32_t host_base_descriptor = b.base_descriptor;
                    if (heap.mirror) {
                        const uint32_t mapped = heap.mirror->HostSlot(b.base_descriptor);
                        if (mapped == blackwall::gpu::kInvalidDescriptorSlot) {
                            continue;  // the run is gone; the table cannot be named
                        }
                        host_base_descriptor = mapped;
                    }
                    b.table_gpu_handle =
                        gpu_start + static_cast<uint64_t>(host_base_descriptor) * heap.increment;
                    b.heap_generation = heap.write_generation;
                    b.stale_resyncs += 1u;
                    dev.root_binding_stats.TablesResynced += 1;
                }
                const D3D12_GPU_DESCRIPTOR_HANDLE h{b.table_gpu_handle};
                if (compute) {
                    cmd->SetComputeRootDescriptorTable(slot, h);
                } else {
                    cmd->SetGraphicsRootDescriptorTable(slot, h);
                }
                break;
            }
            default:
                continue;
        }
        b.applied_count += 1u;
        published += 1u;
    }
    if (compute) {
        dev.root_binding_stats.DispatchesApplied += 1;
    } else {
        dev.root_binding_stats.DrawsApplied += 1;
    }
    return published;
#else
    (void)dev;
    (void)rs;
    (void)cmd;
    (void)compute;
    return 0;
#endif
}

int32_t D3D12XboxGetRootBindingInfo(uint64_t device_handle,
                                    uint64_t root_sig_handle,
                                    uint32_t root_param_index,
                                    D3D12XBOX_ROOT_BINDING_INFO* out_info) {
    if (!out_info) {
        return -1;
    }
    std::memset(out_info, 0, sizeof(*out_info));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    auto rs_it = dev_it->second->root_signatures.find(root_sig_handle);
    if (rs_it == dev_it->second->root_signatures.end()) {
        return -2;
    }
    RootSignatureEntry& rs = *rs_it->second;
    if (!rs.bindless || root_param_index >= rs.remap.size()) {
        return -1;
    }
    const D3D12XBOX_ROOT_PARAMETER_REMAP& r = rs.remap[root_param_index];
    const RootParameterBinding& b = rs.bindings[root_param_index];
    out_info->Kind = r.Kind;
    out_info->Bound = b.bound ? 1u : 0u;
    out_info->AppliedCount = b.applied_count;
    out_info->StaleResyncs = b.stale_resyncs;
    out_info->HeapHandle = b.heap_handle;
    out_info->BaseDescriptor = b.base_descriptor;
    out_info->NumDescriptors = b.num_descriptors;
    out_info->TableGpuHandle = b.table_gpu_handle;
    out_info->GpuAddress = b.gpu_address;
    out_info->Num32BitValues = b.constants_set;
    return 0;
}

int32_t D3D12XboxGetRootBindingStats(uint64_t device_handle,
                                     D3D12XBOX_ROOT_BINDING_STATS* out_stats) {
    if (!out_stats) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    *out_stats = it->second->root_binding_stats;
    // The guest command-list counters are process wide (see their comment by
    // the pending-table record), so they are read from there rather than from
    // the device state.
    out_stats->GuestTablesRepublished =
        g_guest_tables_republished.load(std::memory_order_relaxed);
    out_stats->GuestTablesDropped = g_guest_tables_dropped.load(std::memory_order_relaxed);
    return 0;
}

int32_t D3D12XboxGetBindlessRootSignatureObject(uint64_t device_handle,
                                               uint64_t root_sig_handle,
                                               void** out_root_signature) {
    if (!out_root_signature) {
        return -1;
    }
    *out_root_signature = nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    auto rs_it = dev_it->second->root_signatures.find(root_sig_handle);
    if (rs_it == dev_it->second->root_signatures.end()) {
        return -2;
    }
#if defined(_WIN32)
    RootSignatureEntry& rs = *rs_it->second;
    if (!rs.native) {
        return -3;
    }
    // The object stands for the host signature the console one was remapped
    // into, and carries the two handles it came from. A guest list that is
    // given it publishes what was recorded on the signature at its next draw or
    // dispatch, which is the only way the console binding model reaches a guest
    // command list.
    auto* proxy = new XboxD3D12SimpleObjectProxy();
    proxy->lpVtbl = kXboxSimpleObjProxyVtbl.data();
    rs.native->AddRef();
    proxy->pc_obj = rs.native;
    proxy->kind = "RootSignature";
    proxy->bindless_device_handle = device_handle;
    proxy->bindless_root_sig_handle = root_sig_handle;
    *out_root_signature = proxy;
    return 0;
#else
    return -3;
#endif
}

int32_t D3D12XboxCreateGuestDevice(uint64_t device_handle, void** out_guest_device) {
    if (!out_guest_device) {
        return -1;
    }
    *out_guest_device = nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
#if defined(_WIN32)
    if (!it->second->backend) {
        return -3;
    }
    auto* native = static_cast<ID3D12Device*>(it->second->backend->NativeDevice());
    if (!native) {
        return -3;
    }
    // A title-facing device proxy over the handle-based device's own host
    // device, so a harness drives the COM command-list path a real title calls
    // against the same device the handle APIs describe.
    auto* proxy = new XboxD3D12DeviceProxy();
    proxy->lpVtbl = kXboxDeviceProxyVtbl.data();
    proxy->sdk_version = 0x20004u;
    native->AddRef();
    proxy->pc_device = native;
    proxy->pc_adapter = nullptr;
    // Stage F78: the per-queue timestamp profiler holds one query heap per
    // host device; this is where the handle path's device joins it.
    blackwall::gpu::passes::GpuPassProfiler::Global().AttachDevice(native, native);
    // F22: the COM creation path answers from the pipeline library this handle
    // device carries, so the proxy remembers which device it was opened from.
    proxy->owner_device_handle = device_handle;
    *out_guest_device = proxy;
    return 0;
#else
    return -3;
#endif
}

int32_t D3D12XboxGetGuestDescriptorHeapMirrorStats(
    void* guest_heap,
    D3D12XBOX_DESCRIPTOR_MIRROR_STATS* out_stats) {
    if (!guest_heap || !out_stats) {
        return -1;
    }
    *out_stats = D3D12XBOX_DESCRIPTOR_MIRROR_STATS{};
    // The pointer is only read as the shim's own heap proxy once its marker says
    // that is what it is.
    const auto* candidate = static_cast<const XboxD3D12DescriptorHeapProxy*>(guest_heap);
    if (candidate->magic != kDescHeapProxyMagic) {
        return -1;
    }
#if defined(_WIN32)
    auto* heap = const_cast<XboxD3D12DescriptorHeapProxy*>(
        static_cast<const XboxD3D12DescriptorHeapProxy*>(guest_heap));
    out_stats->ConsoleSlots = heap->orig_desc.NumDescriptors;
    out_stats->HostSlots = heap->host_descriptors;
    if (!heap->mirror) {
        return 0;
    }
    out_stats->Mirrored = 1;
    const blackwall::gpu::DescriptorMirrorStats counters = heap->mirror->Stats();
    out_stats->Writes = counters.writes;
    out_stats->Marks = counters.marks;
    out_stats->Evictions = counters.evictions;
    out_stats->PoolExhaustions = counters.pool_exhaustions;
    out_stats->Clears = counters.clears;
    out_stats->WindowsPinned = counters.windows_pinned;
    out_stats->WindowsRefused = counters.windows_refused;
    out_stats->PeakHostSlots = counters.peak_host_slots;
    out_stats->HostSlotsInUse = counters.host_slots_in_use;
    return 0;
#else
    return -3;
#endif
}

int32_t D3D12XboxCreateDescriptorHeap(
    uint64_t device_handle,
    const D3D12XBOX_DESCRIPTOR_HEAP_DESC* desc,
    uint64_t* out_heap_handle) {
    if (!desc || desc->NumDescriptors == 0 || !out_heap_handle) {
        return -1;
    }
    *out_heap_handle = 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto entry = std::make_unique<DescriptorHeapEntry>();
    entry->desc = *desc;

#if defined(_WIN32)
    if (!dev.use_vulkan && dev.backend) {
        // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
        if (!native_dev) {
            return -3;
        }
        D3D12_DESCRIPTOR_HEAP_DESC hdesc{};
        hdesc.Type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(desc->Type);
        // F9: a console heap above the host's own limit is made at the limit and
        // served through a mirror, so the host is never asked for a heap it
        // cannot make and the console's slot count stays what the title asked.
        // F65: the same service for an Arc adapter whose driver fails the heap
        // at the count the title asked for, mirror armed or not.
        const uint32_t arc_ceiling = ShimDescriptorHeapCeiling();
        const bool arc_clamped =
            arc_ceiling != 0 && desc->NumDescriptors > arc_ceiling &&
            (desc->Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
             desc->Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        const bool mirrored = HeapNeedsMirror(*desc) || arc_clamped;
        const uint32_t host_descriptors =
            mirrored ? ShimHostDescriptorLimit() : desc->NumDescriptors;
        hdesc.NumDescriptors = host_descriptors;
        hdesc.Flags = (desc->ShaderVisible &&
                       (desc->Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
                        desc->Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER))
                          ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
                          : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        hdesc.NodeMask = 0;
        HRESULT hr = native_dev->CreateDescriptorHeap(
            &hdesc, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&entry->native));
        if (FAILED(hr) || !entry->native) {
            return static_cast<int32_t>(hr);
        }
        // The stride between two descriptors is the host's, never the console's:
        // the console's own heap carries no descriptor size. It is read here,
        // while the device is held anyway, so that a console-layout write into
        // the heap needs no second lookup and no second lock.
        const auto inc_type = desc->Type <= 3u
                                  ? static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(desc->Type)
                                  : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        entry->increment = native_dev->GetDescriptorHandleIncrementSize(inc_type);
        if (mirrored) {
            entry->mirror = std::make_unique<blackwall::gpu::DescriptorMirror>(
                desc->NumDescriptors, host_descriptors);
        }
    }
#endif
    if (entry->increment == 0) {
        // 32 is what the host reports for a 64-bit build; a heap on the
        // Vulkan backend has no host descriptor stride at all yet.
        entry->increment = 32;
    }

    const uint64_t handle = dev.next_heap_handle++;
    dev.descriptor_heaps[handle] = std::move(entry);
    *out_heap_handle = handle;
    return 0;
}

int32_t D3D12XboxDestroyDescriptorHeap(uint64_t device_handle, uint64_t heap_handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    return it->second->descriptor_heaps.erase(heap_handle) > 0 ? 0 : -2;
}

uint32_t D3D12XboxGetDescriptorHandleIncrementSize(uint64_t device_handle, uint32_t heap_type) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return 0;
    }
#if defined(_WIN32)
    auto* native_dev = static_cast<ID3D12Device*>(it->second->backend->NativeDevice());
    if (native_dev) {
        return native_dev->GetDescriptorHandleIncrementSize(
            static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(heap_type));
    }
#endif
    (void)heap_type;
    return 32;
}

// ---------------------------------------------------------------------------
// Console-layout descriptors and samplers
// ---------------------------------------------------------------------------
//
// A title writes descriptors of its own 32- or 64-byte layout into a heap
// rather than through the host's view descriptions. Everything below is where
// that layout is read: the bytes are decoded, held to the host's view limits,
// and written to the host heap at the index the title names. A descriptor the
// host cannot take is refused here, with the failing field, rather than
// handed to the driver.

// The console writes a descriptor in a 32- or a 64-byte slot and in no other
// size, so a size that is neither is not a descriptor this runner can read.
static bool IsConsoleDescriptorSize(uint64_t bytes) {
    return bytes == 32 || bytes == 64;
}

// Whether the console's dimension is a raw buffer view, which the host spells
// with an element stride of zero and an element type of R32_TYPELESS. The
// console's buffer, structured-buffer and raw-buffer dimensions are all a
// buffer view on the host; the element stride and the format are what tell
// them apart.
static bool IsRawBufferDimension(uint32_t view_dimension) {
    return view_dimension == D3D12XBOX_CONSOLE_VIEW_RAW_BUFFER;
}

int32_t D3D12XboxInspectConsoleDescriptor(
    const void* raw_descriptor,
    uint64_t raw_bytes,
    D3D12XBOX_CONSOLE_DESCRIPTOR_INFO* out_info) {
    if (!raw_descriptor || !out_info || !IsConsoleDescriptorSize(raw_bytes)) {
        return -1;
    }
    blackwall::gpu::ConsoleDescriptor decoded{};
    const auto st = blackwall::gpu::DecodeConsoleDescriptor(
        raw_descriptor, static_cast<size_t>(raw_bytes), decoded);
    if (!st.ok()) {
        return -1;
    }
    out_info->Kind = static_cast<uint32_t>(decoded.kind);
    out_info->WordCount = decoded.word_count;
    out_info->Address = decoded.address;
    out_info->SizeInBytes = decoded.size;
    out_info->Format = decoded.format;
    out_info->Flags = decoded.flags;
    return 0;
}

int32_t D3D12XboxInspectConsoleSampler(
    const uint32_t words[27],
    int32_t aniso_point_mip,
    D3D12XBOX_CONSOLE_SAMPLER_INFO* out_info) {
    if (!words || !out_info) {
        return -1;
    }
    blackwall::gpu::HostSamplerDesc decoded{};
    const auto st = blackwall::gpu::DecodeConsoleSampler(words, aniso_point_mip != 0, decoded);
    if (!st.ok()) {
        return -1;
    }
    out_info->Filter = decoded.filter;
    out_info->AddressU = decoded.address_u;
    out_info->AddressV = decoded.address_v;
    out_info->AddressW = decoded.address_w;
    out_info->MipLodBias = decoded.mip_lod_bias;
    out_info->MaxAnisotropy = decoded.max_anisotropy;
    out_info->ComparisonFunc = decoded.comparison_func;
    for (uint32_t i = 0; i < 4u; ++i) {
        out_info->BorderColor[i] = decoded.border_color[i];
    }
    out_info->MinLod = decoded.min_lod;
    out_info->MaxLod = decoded.max_lod;
    return 0;
}

// What a console view write needs from the caller: the host format resolved
// for the resource the descriptor names (0 for a typeless buffer view), the
// dimension of the view, the structure stride of a structured buffer view, and
// how many bytes the resource can hold (0 when the caller does not know).
struct ConsoleViewInputs {
    uint32_t dxgi_format = 0;
    uint32_t view_dimension = 0;
    uint32_t element_stride = 0;
    uint64_t resource_size_in_bytes = 0;
};

// The host view a decoded console descriptor becomes. A sampler is not a view,
// so it has no plan here at all.
struct ConsoleViewPlan {
    blackwall::gpu::HostBufferView buffer{};
    blackwall::gpu::HostConstantBufferView cbv{};
};

// Holds a decoded console descriptor to the host's own rules: the element
// arithmetic of a buffer view and the placement limits of a constant buffer
// view are decisions over plain values (`coherence.cpp`), so a whole table of
// descriptors can be checked here before any of it reaches a heap.
static bool PlanConsoleView(const blackwall::gpu::ConsoleDescriptor& decoded,
                            const ConsoleViewInputs& in,
                            ConsoleViewPlan& out) {
    switch (decoded.kind) {
        case blackwall::gpu::ConsoleDescriptorKind::kConstantBuffer:
            return blackwall::gpu::TranslateConsoleConstantBufferView(
                       decoded, in.resource_size_in_bytes, out.cbv)
                .ok();
        case blackwall::gpu::ConsoleDescriptorKind::kShaderResource:
        case blackwall::gpu::ConsoleDescriptorKind::kUnorderedAccess:
            return blackwall::gpu::TranslateConsoleBufferView(decoded, in.element_stride, out.buffer)
                .ok();
        default:
            return false;
    }
}

// The resource that owns `address`, and how many bytes from its start the
// address is. A descriptor names an address, so this is what turns one into the
// resource the host needs to build a view; a range the runner does not know is
// not one the host can build a view from.
static bool LookupResourceRange(D3D12XsDeviceState& dev,
                                uint64_t address,
                                void*& out_resource,
                                uint64_t& out_offset) {
    for (const auto& range : dev.resource_ranges) {
        if (range.resource == nullptr || range.size == 0) {
            continue;
        }
        if (address < range.gpu_address) {
            continue;
        }
        const uint64_t offset = address - range.gpu_address;
        if (offset >= range.size) {
            continue;
        }
        out_resource = range.resource;
        out_offset = offset;
        return true;
    }
    return false;
}

#if defined(_WIN32)
// F9: the host slots the mirror recycled, cleared before anything new is written
// into them. A recycled descriptor must not keep a view of a resource that may
// already be gone, so it is replaced with a null one: a constant-buffer view of
// no bytes for a view heap, and a point sampler for a sampler heap. The slot the
// caller is about to write is skipped, because the write that follows replaces
// it whole.
static void ClearRecycledDescriptorSlots(ID3D12Device* native_dev,
                                         DescriptorHeapEntry& heap,
                                         uint32_t except_slot) {
    if (!heap.mirror || !heap.native || !native_dev) return;
    const std::vector<uint32_t> clears = heap.mirror->TakeClears();
    if (clears.empty()) return;
    const D3D12_CPU_DESCRIPTOR_HANDLE start = heap.native->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t host_slot : clears) {
        if (host_slot == except_slot) continue;
        D3D12_CPU_DESCRIPTOR_HANDLE handle = start;
        handle.ptr += static_cast<SIZE_T>(host_slot) * heap.increment;
        if (heap.desc.Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            D3D12_SAMPLER_DESC d{};
            d.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            d.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            d.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            d.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            d.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            d.MaxLOD = 0.0f;
            native_dev->CreateSampler(&d, handle);
        } else {
            const auto null_kind = heap.mirror->NullKindForHostSlot(host_slot);
            switch (null_kind) {
                case blackwall::gpu::DescriptorUavKind::Float: {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
                    d.Format = DXGI_FORMAT_R32_FLOAT;
                    d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    d.Buffer.FirstElement = 0;
                    d.Buffer.NumElements = 0;
                    d.Buffer.StructureByteStride = 0;
                    d.Buffer.CounterOffsetInBytes = 0;
                    native_dev->CreateUnorderedAccessView(nullptr, nullptr, &d, handle);
                    break;
                }
                case blackwall::gpu::DescriptorUavKind::Uint: {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
                    d.Format = DXGI_FORMAT_R32_UINT;
                    d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    d.Buffer.FirstElement = 0;
                    d.Buffer.NumElements = 0;
                    d.Buffer.StructureByteStride = 0;
                    d.Buffer.CounterOffsetInBytes = 0;
                    native_dev->CreateUnorderedAccessView(nullptr, nullptr, &d, handle);
                    break;
                }
                case blackwall::gpu::DescriptorUavKind::RawBuffer: {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
                    d.Format = DXGI_FORMAT_R32_TYPELESS;
                    d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    d.Buffer.FirstElement = 0;
                    d.Buffer.NumElements = 0;
                    d.Buffer.StructureByteStride = 0;
                    d.Buffer.CounterOffsetInBytes = 0;
                    native_dev->CreateUnorderedAccessView(nullptr, nullptr, &d, handle);
                    break;
                }
                default: {
                    D3D12_CONSTANT_BUFFER_VIEW_DESC d{};
                    d.BufferLocation = 0;
                    d.SizeInBytes = 0;
                    native_dev->CreateConstantBufferView(&d, handle);
                    break;
                }
            }
        }
    }
}
#endif

// Writes one console view into `heap` at `entry`. `inputs` and `plan` are what
// the caller already held the descriptor to (PlanConsoleView), so a value the
// host would refuse cannot reach it from here. `resource` is the host resource
// the descriptor's address resolves to, and `resource_offset` is how far into it
// the descriptor starts; a view of a buffer is placed by that offset, which is
// what makes a table entry read the bytes it names. A successful write moves the
// heap's generation, which is what a root table binding watches.
static int32_t WritePlannedConsoleView(D3D12XsDeviceState& dev,
                                       DescriptorHeapEntry& heap,
                                       uint32_t entry,
                                       const blackwall::gpu::ConsoleDescriptor& decoded,
                                       const ConsoleViewInputs& inputs,
                                       const ConsoleViewPlan& plan,
                                       void* resource = nullptr,
                                       uint64_t resource_offset = 0) {
#if defined(_WIN32)
    if (dev.use_vulkan || !heap.native) {
        // The Vulkan backend has no D3D12 view to write; its descriptor path is
        // a later stage, and a silent success here would hide that.
        return -3;
    }
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev) {
        return -3;
    }
    // F9: a mirrored heap places the console slot wherever the pool has room
    // for it, so the slot the view is written at is the mirror's answer and not
    // the console index. A heap without a mirror keeps the direct index.
    uint32_t host_entry = entry;
    if (heap.mirror) {
        const auto target = heap.mirror->BeginWrite(entry);
        if (target.host_slot == blackwall::gpu::kInvalidDescriptorSlot) {
            // The pool had no unpinned slot to recycle: the write is refused
            // rather than written over a window a binding still names.
            return -4;
        }
        host_entry = target.host_slot;
        // Whatever the pool recycled is cleared before this slot is written, so
        // no recycled descriptor keeps a view of a resource that may be gone.
        ClearRecycledDescriptorSlots(native_dev, heap, host_entry);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE handle = heap.native->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(host_entry) * heap.increment;
    auto* const view_resource = static_cast<ID3D12Resource*>(resource);

    switch (decoded.kind) {
        case blackwall::gpu::ConsoleDescriptorKind::kConstantBuffer: {
            D3D12_CONSTANT_BUFFER_VIEW_DESC d{};
            d.BufferLocation = plan.cbv.buffer_location;
            d.SizeInBytes = plan.cbv.size_in_bytes;
            native_dev->CreateConstantBufferView(&d, handle);
            break;
        }
        case blackwall::gpu::ConsoleDescriptorKind::kShaderResource: {
            // F27: the range in bytes, which is what decides whether the host has
            // a form for this view at all. `PlanConsoleBufferSrv` answers the
            // byte-offset dimension on an adapter that creates one, the element
            // form on an adapter that does not, and a sanitized null SRV for a
            // range with no host form - the >4 GiB view whose element form would
            // remove the device.
            const DXGI_FORMAT format = IsRawBufferDimension(inputs.view_dimension)
                                           ? DXGI_FORMAT_R32_TYPELESS
                                           : static_cast<DXGI_FORMAT>(inputs.dxgi_format);
            const bool byte_offset_views =
                DeviceCreatesByteOffsetViews(dev.byte_offset_views, native_dev);
            blackwall::gpu::HostBufferSrvPlan srv{};
            if (!blackwall::gpu::PlanConsoleBufferSrv(
                     decoded, inputs.element_stride, plan.buffer.first_element,
                     resource != nullptr ? resource_offset : 0u, byte_offset_views, srv)
                     .ok()) {
                return -1;
            }
            if (srv.sanitized) {
                // The frame reads zeros where the range is, rather than the run
                // losing the device to a view no adapter form can state.
                WriteNullBufferSrv(native_dev, static_cast<uint32_t>(format),
                                   srv.structure_stride, handle);
                break;
            }
            if (srv.byte_offset_views &&
                TryCreateByteOffsetBufferSrv(native_dev, view_resource, srv,
                                             static_cast<uint32_t>(format), handle)) {
                break;
            }
            // The element form, which is also the fallback for a device whose
            // `ID3D12Device15` refused the byte-offset view.
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = format;
            d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Buffer.FirstElement = srv.first_element;
            d.Buffer.NumElements = srv.num_elements;
            d.Buffer.StructureByteStride = srv.structure_stride;
            native_dev->CreateShaderResourceView(view_resource, &d, handle);
            break;
        }
        case blackwall::gpu::ConsoleDescriptorKind::kUnorderedAccess: {
            const uint32_t element_bytes =
                plan.buffer.structure_stride != 0u ? plan.buffer.structure_stride : 4u;
            const uint64_t shift = resource != nullptr ? resource_offset / element_bytes : 0u;
            D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
            d.Format = IsRawBufferDimension(inputs.view_dimension)
                           ? DXGI_FORMAT_R32_TYPELESS
                           : static_cast<DXGI_FORMAT>(inputs.dxgi_format);
            d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            d.Buffer.FirstElement = plan.buffer.first_element + static_cast<uint32_t>(shift);
            d.Buffer.NumElements = plan.buffer.num_elements;
            d.Buffer.StructureByteStride = plan.buffer.structure_stride;
            d.Buffer.CounterOffsetInBytes = 0;
            native_dev->CreateUnorderedAccessView(view_resource, nullptr, &d, handle);
            break;
        }
        default:
            return -1;
    }
    if (heap.mirror) {
        heap.mirror->CommitWrite(entry);
        // F56: record the resource and null kind for retention and typed clearing.
        uint64_t resource_token = blackwall::gpu::kNoKeptDescriptorResource;
        blackwall::gpu::DescriptorUavKind null_kind = blackwall::gpu::DescriptorUavKind::None;
        if (decoded.kind == blackwall::gpu::ConsoleDescriptorKind::kUnorderedAccess) {
            resource_token = resource ? reinterpret_cast<uint64_t>(resource) : blackwall::gpu::kNoKeptDescriptorResource;
            if (IsRawBufferDimension(inputs.view_dimension)) {
                null_kind = blackwall::gpu::DescriptorUavKind::RawBuffer;
            } else {
                DXGI_FORMAT fmt = static_cast<DXGI_FORMAT>(inputs.dxgi_format);
                // Heuristic: float formats vs uint formats.
                if (fmt == DXGI_FORMAT_R32_FLOAT || fmt == DXGI_FORMAT_R32G32_FLOAT ||
                    fmt == DXGI_FORMAT_R32G32B32_FLOAT || fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ||
                    fmt == DXGI_FORMAT_R16_FLOAT || fmt == DXGI_FORMAT_R16G16_FLOAT ||
                    fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                    null_kind = blackwall::gpu::DescriptorUavKind::Float;
                } else {
                    null_kind = blackwall::gpu::DescriptorUavKind::Uint;
                }
            }
        } else if (decoded.kind == blackwall::gpu::ConsoleDescriptorKind::kShaderResource) {
            // SRV slots are cleared as CBV/SRV (None kind).
            null_kind = blackwall::gpu::DescriptorUavKind::None;
        } else {
            null_kind = blackwall::gpu::DescriptorUavKind::None;
        }
        heap.mirror->NoteBinding(entry, resource_token, null_kind);
    }
    heap.write_generation += 1;
    return 0;
#else
    (void)dev;
    (void)heap;
    (void)entry;
    (void)decoded;
    (void)inputs;
    (void)plan;
    (void)resource;
    (void)resource_offset;
    return -3;  // no host view to write without D3D12
#endif
}

int32_t D3D12XboxWriteConsoleDescriptor(
    uint64_t device_handle,
    uint64_t heap_handle,
    uint32_t descriptor_index,
    const void* raw_descriptor,
    uint64_t raw_bytes,
    uint32_t dxgi_format,
    uint32_t view_dimension,
    uint32_t element_stride,
    uint64_t resource_size_in_bytes) {
    if (!raw_descriptor || !IsConsoleDescriptorSize(raw_bytes)) {
        return -1;
    }
    if (view_dimension > D3D12XBOX_CONSOLE_VIEW_RAW_BUFFER) {
        return -1;
    }
    blackwall::gpu::ConsoleDescriptor decoded{};
    if (!blackwall::gpu::DecodeConsoleDescriptor(
              raw_descriptor, static_cast<size_t>(raw_bytes), decoded)
             .ok()) {
        return -1;
    }
    if (decoded.kind == blackwall::gpu::ConsoleDescriptorKind::kSampler) {
        // A sampler is not a view; the caller wants
        // D3D12XboxWriteConsoleSampler for it.
        return -1;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto heap_it = dev.descriptor_heaps.find(heap_handle);
    if (heap_it == dev.descriptor_heaps.end()) {
        return -2;
    }
    DescriptorHeapEntry& heap = *heap_it->second;
    if (descriptor_index >= heap.desc.NumDescriptors) {
        return -1;  // the index is past the heap the title made
    }
    // A sampler heap holds samplers and a view heap holds views: a write that
    // crosses them is the title's bug, and the host would corrupt the heap.
    if (heap.desc.Type != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        return -1;
    }

    const ConsoleViewInputs inputs{dxgi_format, view_dimension, element_stride,
                                  resource_size_in_bytes};
    ConsoleViewPlan plan{};
    if (!PlanConsoleView(decoded, inputs, plan)) {
        return -1;
    }
    return WritePlannedConsoleView(dev, heap, descriptor_index, decoded, inputs, plan);
}

int32_t D3D12XboxRegisterResourceRange(uint64_t device_handle,
                                       void* resource,
                                       uint64_t gpu_address,
                                       uint64_t size_in_bytes) {
    if (!resource || gpu_address == 0u || size_in_bytes == 0u) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& ranges = it->second->resource_ranges;
    for (auto& range : ranges) {
        if (range.resource == resource) {
            range.gpu_address = gpu_address;
            range.size = size_in_bytes;
            return 0;
        }
    }
    ranges.push_back(D3D12XsDeviceState::ResourceRange{gpu_address, size_in_bytes, resource});
    return 0;
}

int32_t D3D12XboxUnregisterResourceRange(uint64_t device_handle, void* resource) {
    if (!resource) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& ranges = it->second->resource_ranges;
    for (size_t i = 0; i < ranges.size(); ++i) {
        if (ranges[i].resource == resource) {
            ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(i));
            return 0;
        }
    }
    return -2;
}

int32_t D3D12XboxStageConsoleDescriptorTable(
    uint64_t device_handle,
    uint64_t heap_handle,
    uint32_t base_descriptor,
    const void* raw,
    uint64_t raw_bytes,
    uint32_t descriptor_bytes,
    uint32_t dxgi_format,
    uint32_t view_dimension,
    uint32_t element_stride,
    uint64_t resource_size_in_bytes,
    uint32_t* out_staged) {
    if (!raw || !out_staged || !IsConsoleDescriptorSize(descriptor_bytes) ||
        raw_bytes < descriptor_bytes) {
        return -1;
    }
    if (view_dimension > D3D12XBOX_CONSOLE_VIEW_RAW_BUFFER) {
        return -1;
    }
    // Every entry of the table shares the heap's slot size, so a byte count that
    // is not a whole number of descriptors is a table the title did not finish
    // writing and is refused rather than truncated.
    if (raw_bytes % descriptor_bytes != 0) {
        return -1;
    }
    const uint64_t count64 = raw_bytes / descriptor_bytes;
    if (count64 == 0 || count64 > 0xFFFFFFFFull) {
        return -1;
    }
    const uint32_t count = static_cast<uint32_t>(count64);

    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto heap_it = dev.descriptor_heaps.find(heap_handle);
    if (heap_it == dev.descriptor_heaps.end()) {
        return -2;
    }
    DescriptorHeapEntry& heap = *heap_it->second;
    if (heap.desc.Type != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        return -1;
    }
    if (base_descriptor >= heap.desc.NumDescriptors ||
        count > heap.desc.NumDescriptors - base_descriptor) {
        return -1;  // the table does not fit the heap it names
    }

    const ConsoleViewInputs inputs{dxgi_format, view_dimension, element_stride,
                                  resource_size_in_bytes};
    // First pass: decode and hold every entry to the host's rules. A table that
    // contains one descriptor the host cannot take writes none of them, so a
    // half-staged window is never left behind a heap.
    std::vector<blackwall::gpu::ConsoleDescriptor> decoded(count);
    std::vector<ConsoleViewPlan> plans(count);
    std::vector<void*> resources(count, nullptr);
    std::vector<uint64_t> offsets(count, 0);
    const auto* base = static_cast<const uint8_t*>(raw);
    for (uint32_t i = 0; i < count; ++i) {
        if (!blackwall::gpu::DecodeConsoleDescriptor(
                 base + static_cast<size_t>(i) * descriptor_bytes,
                 static_cast<size_t>(descriptor_bytes), decoded[i])
                 .ok()) {
            return -1;
        }
        if (!PlanConsoleView(decoded[i], inputs, plans[i])) {
            return -1;
        }
        if (decoded[i].kind == blackwall::gpu::ConsoleDescriptorKind::kConstantBuffer) {
            // A constant buffer view is placed by its address alone, so it
            // needs no resource.
            continue;
        }
        // A shader resource or unordered access view of a buffer is built from
        // the resource the address belongs to, so an address the runner does
        // not know is a table entry the host cannot read and is refused with
        // the rest of the table.
        const uint32_t element_bytes =
            inputs.element_stride != 0u ? inputs.element_stride : 4u;
        if (!LookupResourceRange(dev, decoded[i].address, resources[i], offsets[i]) ||
            offsets[i] % element_bytes != 0u) {
            return -1;
        }
    }

    // Second pass: the same write a single console descriptor takes, so a
    // staged table entry and a directly written one are the same descriptor.
    for (uint32_t i = 0; i < count; ++i) {
        const int32_t rc = WritePlannedConsoleView(dev, heap, base_descriptor + i, decoded[i],
                                                   inputs, plans[i], resources[i], offsets[i]);
        if (rc != 0) {
            return rc;
        }
    }
    dev.root_binding_stats.DescriptorsStaged += count;
    *out_staged = count;
    return 0;
}

int32_t D3D12XboxWriteConsoleSampler(
    uint64_t device_handle,
    uint64_t heap_handle,
    uint32_t descriptor_index,
    const uint32_t words[27],
    int32_t aniso_point_mip) {
    if (!words) {
        return -1;
    }
    blackwall::gpu::HostSamplerDesc decoded{};
    if (!blackwall::gpu::DecodeConsoleSampler(words, aniso_point_mip != 0, decoded).ok()) {
        return -1;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto heap_it = dev.descriptor_heaps.find(heap_handle);
    if (heap_it == dev.descriptor_heaps.end()) {
        return -2;
    }
    DescriptorHeapEntry& heap = *heap_it->second;
    if (descriptor_index >= heap.desc.NumDescriptors) {
        return -1;
    }
    // A sampler belongs in the sampler heap and nowhere else: the host's
    // sampler descriptors are a different size from its view descriptors, so
    // writing one into the other heap would corrupt both.
    if (heap.desc.Type != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        return -1;
    }

#if defined(_WIN32)
    if (dev.use_vulkan || !heap.native) {
        return -3;
    }
    uint32_t host_entry = descriptor_index;
    if (heap.mirror) {
        const auto target = heap.mirror->BeginWrite(descriptor_index);
        if (target.host_slot == blackwall::gpu::kInvalidDescriptorSlot) {
            return -4;
        }
        host_entry = target.host_slot;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE handle = heap.native->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(host_entry) * heap.increment;

    D3D12_SAMPLER_DESC d{};
    d.Filter = static_cast<D3D12_FILTER>(decoded.filter);
    d.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(decoded.address_u);
    d.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(decoded.address_v);
    d.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(decoded.address_w);
    d.MipLODBias = decoded.mip_lod_bias;
    d.MaxAnisotropy = decoded.max_anisotropy;
    d.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(decoded.comparison_func);
    for (uint32_t i = 0; i < 4u; ++i) {
        d.BorderColor[i] = decoded.border_color[i];
    }
    d.MinLOD = decoded.min_lod;
    d.MaxLOD = decoded.max_lod;
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev) {
        return -3;
    }
    if (heap.mirror) ClearRecycledDescriptorSlots(native_dev, heap, host_entry);
    native_dev->CreateSampler(&d, handle);
    if (heap.mirror) heap.mirror->CommitWrite(descriptor_index);
    // A sampler table bound from this heap is re-resolved before the next draw.
    heap.write_generation += 1;
    return 0;
#else
    (void)aniso_point_mip;
    return -3;
#endif
}

int32_t D3D12XboxCreateGraphicsPipelineState(
    uint64_t device_handle,
    const D3D12XBOX_GRAPHICS_PSO_DESC* desc,
    uint64_t* out_pso_handle) {
    if (!desc || !out_pso_handle || !desc->VS.Bytecode || desc->VS.BytecodeLength == 0 ||
        !desc->PS.Bytecode || desc->PS.BytecodeLength == 0) {
        return -1;
    }
    *out_pso_handle = 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto rs_it = dev.root_signatures.find(desc->RootSignatureHandle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }

    std::vector<uint8_t> vs_in(
        static_cast<const uint8_t*>(desc->VS.Bytecode),
        static_cast<const uint8_t*>(desc->VS.Bytecode) + desc->VS.BytecodeLength);
    std::vector<uint8_t> ps_in(
        static_cast<const uint8_t*>(desc->PS.Bytecode),
        static_cast<const uint8_t*>(desc->PS.Bytecode) + desc->PS.BytecodeLength);

    blackwall::ShaderTranslationResult vs_tr{};
    blackwall::ShaderTranslationResult ps_tr{};
    // F49: the pixel shader this state is built from, by the console container's own
    // hash, and the learned-fallback table its lift is answered from.
    const uint64_t pixel_shader_hash = blackwall::HashShaderBytes(ps_in.data(), ps_in.size());
    const auto learned = LearnedFallbackTable();
    if (auto st = blackwall::TranslateXboxShaderToPc(vs_in, vs_tr); !st.ok()) {
        return static_cast<int32_t>(st.code);
    }
    if (auto st = blackwall::TranslateXboxShaderToPc(ps_in, ps_tr, nullptr, 0, learned.get());
        !st.ok()) {
        return static_cast<int32_t>(st.code);
    }

    const uint32_t rtv_fmt = desc->RtvFormat ? desc->RtvFormat : 28u;  // DXGI_FORMAT_R8G8B8A8_UNORM
    const uint64_t pso_key = vs_tr.translated_hash ^ (ps_tr.translated_hash * 1315423911ull) ^
                             (desc->RootSignatureHandle << 1) ^ static_cast<uint64_t>(rtv_fmt);

    auto entry = std::make_unique<PipelineStateEntry>();
    entry->is_compute = false;
    entry->root_sig_handle = desc->RootSignatureHandle;
    entry->rtv_format = rtv_fmt;
    entry->pso_key = pso_key;
    entry->uses_spill_arena = vs_tr.uses_spill_arena || ps_tr.uses_spill_arena;

#if defined(_WIN32)
    auto cache_it = dev.pso_cache.find(pso_key);
    if (cache_it != dev.pso_cache.end() && cache_it->second) {
        ++dev.pso_cache_hits;
        entry->native = cache_it->second;
        entry->native->AddRef();
    } else {
        // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
        if (!native_dev || !rs_it->second->native) {
            return -3;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = rs_it->second->native;
        pso_desc.VS = {vs_tr.pc_bytecode.data(), vs_tr.pc_bytecode.size()};
        pso_desc.PS = {ps_tr.pc_bytecode.data(), ps_tr.pc_bytecode.size()};
        pso_desc.BlendState.AlphaToCoverageEnable = FALSE;
        pso_desc.BlendState.IndependentBlendEnable = FALSE;
        pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso_desc.SampleMask = UINT_MAX;
        pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso_desc.RasterizerState.DepthClipEnable = TRUE;
        pso_desc.DepthStencilState.DepthEnable = FALSE;
        pso_desc.DepthStencilState.StencilEnable = FALSE;
        pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso_desc.NumRenderTargets = 1;
        pso_desc.RTVFormats[0] = static_cast<DXGI_FORMAT>(rtv_fmt);
        pso_desc.SampleDesc.Count = desc->SampleCount ? desc->SampleCount : 1u;

        // C3: the attached library is asked before the driver is asked to compile,
        // and what it does not hold is compiled and stored. The name follows only
        // what the state is - both translated modules, the colour format, the
        // sample count and the serialized root signature - so a state an earlier
        // run stored is found again, while the handles this session happens to use
        // play no part in it.
        uint64_t library_digest = CacheFold(vs_tr.translated_hash, ps_tr.translated_hash);
        library_digest = CacheFold(library_digest, rtv_fmt);
        library_digest = CacheFold(library_digest, pso_desc.SampleDesc.Count);
        library_digest = CacheFold(library_digest, rs_it->second->blob_digest);
        const std::wstring library_name = PipelineLibraryName(library_digest);
        // Stage CORE-E3 (the PR #73 nit): whether the library answered this state.
        // A state it already holds is not stored again, because a store of a state
        // the library just answered neither changes what it holds nor is the miss
        // the store count is there to describe.
        bool answered_by_library = false;
        if (dev.active_library && dev.active_library->native) {
            ID3D12PipelineState* from_library = nullptr;
            const HRESULT loaded = dev.active_library->native->LoadGraphicsPipeline(
                library_name.c_str(), &pso_desc, __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(&from_library));
            if (SUCCEEDED(loaded) && from_library) {
                ++dev.library_pso_hits;
                entry->native = from_library;
                answered_by_library = true;
            }
        }

        // A miss is a pipeline that had to be compiled, so the count follows what
        // the library did and not what the in-memory table did.
        if (!entry->native) ++dev.pso_cache_misses;
        // F29: what the library did not hold may still be on disk as this state's
        // own blob. It is handed to the driver through the description's
        // `CachedPSO`, the field the API has for a compiled state, and the vector
        // owns those bytes for as long as the description reads them.
        std::vector<uint8_t> cached_blob;
        if (!entry->native) {
            LoadPsoBlob(dev, native_dev, library_digest, cached_blob);
        }
        if (!cached_blob.empty()) {
            pso_desc.CachedPSO.pCachedBlob = cached_blob.data();
            pso_desc.CachedPSO.CachedBlobSizeInBytes = cached_blob.size();
        }
        HRESULT hr = E_FAIL;
        const auto build = [&](std::uint64_t /*bytecode_bytes*/) -> blackwall::Status {
            // F29: the one driver compile, under the fault guard.
            hr = GuardedCreateGraphicsPipeline(native_dev, pso_desc, &entry->native, library_digest,
                                               vs_tr.translated_hash ^ ps_tr.translated_hash);
            if (FAILED(hr) || !entry->native) {
                return blackwall::Status::Error(blackwall::StatusCode::DeviceError,
                                                "CreateGraphicsPipelineState failed");
            }
            return blackwall::Status::Ok();
        };
        // N7: the second graphics pipeline entry point goes through the same
        // ceiling, so a cache miss that would cross it is refused before the
        // driver is asked. A cache hit above adds no bytes and is not measured,
        // and the pipeline this builds is cached for the device's life, so in this
        // path the bytes are held rather than handed back.
        if (entry->native) {
            // The library answered it: nothing was compiled, so there are no bytes
            // to hold against the ceiling.
        } else if (PipelinePoolArmed() && !ShaderHeapCeilingArmed()) {
            // F9: the compile goes to the pool and is waited for once, for at
            // most the configured time; one the wait did not cover is built here
            // rather than waited for again. The N7 ceiling is not combined with
            // this path, because a compile that may be refused has to be the
            // caller's own.
            LoadPipelineJournalFor(dev.pipeline_cache_directory);
            hr = CompileGraphicsPipelineWithPool(native_dev, pso_desc, library_digest,
                                                 &entry->native);
            if (FAILED(hr) || !entry->native) {
                entry->native = nullptr;
                return static_cast<int32_t>(hr != S_OK ? hr : E_FAIL);
            }
        } else if (ShaderHeapCeilingArmed()) {
            const std::uint64_t shader_bytes =
                static_cast<std::uint64_t>(vs_tr.pc_bytecode.size() + ps_tr.pc_bytecode.size());
            const blackwall::Status compiled =
                blackwall::gpu::CompileShader(ShimShaderHeap(), shader_bytes, build);
            if (!compiled.ok()) {
                std::cerr << "[Blackwall][d3d12_xs] " << compiled.message << "\n";
                return compiled.code == blackwall::StatusCode::ShaderError
                           ? static_cast<int32_t>(E_OUTOFMEMORY)
                           : static_cast<int32_t>(hr);
            }
        } else {
            const blackwall::Status built = build(0);
            if (!built.ok()) {
                return static_cast<int32_t>(hr);
            }
        }
        // What the library did not hold is stored in it, so the next run finds it.
        // A state the library answered is not stored again: the hit already says it
        // holds the state, and storing it a second time would count as a store for
        // a pipeline that was never compiled.
        if (!answered_by_library && dev.active_library && dev.active_library->native) {
            if (SUCCEEDED(dev.active_library->native->StorePipeline(library_name.c_str(),
                                                                    entry->native))) {
                ++dev.library_pso_stores;
            }
        }
        // F9: the state is recorded in the run's pipeline book, with the console
        // shader blobs it was built from, so the offline warm-up can translate
        // them without this title.
        RecordGraphicsPipelineInBook(ShimPipelineBookDirectory(), library_digest, vs_in, ps_in,
                                     vs_tr, ps_tr, rtv_fmt, pso_desc.SampleDesc.Count,
                                     rs_it->second->blob_digest);
        // F29: a state this run compiled has its blob written for the next run, and
        // is tracked as resident so a later sweep can tell a state the frame draws
        // with from one it never touches.
        if (!answered_by_library && cached_blob.empty()) {
            PersistPsoBlob(dev, native_dev, library_digest, entry->native);
        }
        entry->native->AddRef();
        dev.pso_cache[pso_key] = entry->native;
        dev.pso_cache_key_of_digest[library_digest] = pso_key;
        TrackPsoResidency(dev, library_digest, /*compute=*/false);
    }
#endif

    const uint64_t handle = dev.next_pso_handle++;
    dev.psos[handle] = std::move(entry);
    *out_pso_handle = handle;
    // F49: the state names the pixel shader it was built from, so a removal that
    // stops in a draw with this state can learn that shader. This path holds
    // `g_mutex`, so the device state it already has is used directly.
    dev.tdr.RecordPixelShader(handle, pixel_shader_hash);
    // F29: a run that streams meets a sweep every so often rather than on every
    // state it builds, so walking the table stays off the frame.
    if (PsoEvictionArmed()) {
        ++dev.pso_created;
        // A sweep is due when the device holds more graphics states than its ceiling,
        // and otherwise only every so often, so a run that stays under it never pays
        // for a walk of the table.
        if (dev.pso_created % 64u == 0u ||
            dev.pso_residency.resident_graphics() > dev.pso_residency.ceiling_graphics()) {
            SweepPsoResidency(dev);
        }
    }
    // F57: the commit-headroom guard rides the same cadence, so a run that is
    // committing states faster than it sheds them learns it here, while there
    // is still something cold to give back.
    ShedForCommitHeadroom(dev);
    return 0;
}

int32_t D3D12XboxCreateComputePipelineState(
    uint64_t device_handle,
    const D3D12XBOX_COMPUTE_PSO_DESC* desc,
    uint64_t* out_pso_handle) {
    if (!desc || !out_pso_handle || !desc->CS.Bytecode || desc->CS.BytecodeLength == 0) {
        return -1;
    }
    *out_pso_handle = 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto rs_it = dev.root_signatures.find(desc->RootSignatureHandle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }

    std::vector<uint8_t> cs_in(
        static_cast<const uint8_t*>(desc->CS.Bytecode),
        static_cast<const uint8_t*>(desc->CS.Bytecode) + desc->CS.BytecodeLength);
    blackwall::ShaderTranslationResult cs_tr{};
    if (auto st = blackwall::TranslateXboxShaderToPc(cs_in, cs_tr); !st.ok()) {
        return static_cast<int32_t>(st.code);
    }

    const uint64_t pso_key = cs_tr.translated_hash ^ (desc->RootSignatureHandle << 3) ^ 0xC0DE0001ull;
    auto entry = std::make_unique<PipelineStateEntry>();
    entry->is_compute = true;
    entry->root_sig_handle = desc->RootSignatureHandle;
    entry->pso_key = pso_key;
    entry->uses_spill_arena = cs_tr.uses_spill_arena;
    // Issue #96: the arena of a spill-using device is made when the state that
    // reads it is made, so the buffer a dispatch writes is never created in the
    // middle of a submission.
    if (entry->uses_spill_arena) {
        if (auto* arena_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice())) {
            dev.EnsureSpillArena(arena_dev);
        }
    }

#if defined(_WIN32)
    auto cache_it = dev.pso_cache.find(pso_key);
    if (cache_it != dev.pso_cache.end() && cache_it->second) {
        ++dev.pso_cache_hits;
        entry->native = cache_it->second;
        entry->native->AddRef();
    } else {
        // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
        if (!native_dev || !rs_it->second->native) {
            return -3;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = rs_it->second->native;
        pso_desc.CS = {cs_tr.pc_bytecode.data(), cs_tr.pc_bytecode.size()};
        // C3: the attached library is asked first, and what it does not hold is
        // compiled and stored. The name follows the translated module and the
        // serialized root signature only, so it is the same in a later run.
        const uint64_t library_digest =
            CacheFold(CacheFold(cs_tr.translated_hash, 0xC0DE0001ull),
                      rs_it->second->blob_digest);
        const std::wstring library_name = PipelineLibraryName(library_digest);
        if (dev.active_library && dev.active_library->native) {
            ID3D12PipelineState* from_library = nullptr;
            const HRESULT loaded = dev.active_library->native->LoadComputePipeline(
                library_name.c_str(), &pso_desc, __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(&from_library));
            if (SUCCEEDED(loaded) && from_library) {
                ++dev.library_pso_hits;
                entry->native = from_library;
            }
        }
        if (!entry->native) ++dev.pso_cache_misses;
        // F29: a compute state has its own blob too, so a dispatch the title runs
        // on every boot is answered without a compile. A compute state is never
        // evicted, so its blob is written but the state stays resident.
        std::vector<uint8_t> cached_blob;
        if (!entry->native) {
            LoadPsoBlob(dev, native_dev, library_digest, cached_blob);
        }
        if (!cached_blob.empty()) {
            pso_desc.CachedPSO.pCachedBlob = cached_blob.data();
            pso_desc.CachedPSO.CachedBlobSizeInBytes = cached_blob.size();
        }
        if (!entry->native) {
            const HRESULT hr = GuardedCreateComputePipeline(
                native_dev, pso_desc, &entry->native, library_digest, cs_tr.translated_hash);
            if (FAILED(hr) || !entry->native) {
                return static_cast<int32_t>(hr);
            }
            if (dev.active_library && dev.active_library->native) {
                if (SUCCEEDED(dev.active_library->native->StorePipeline(library_name.c_str(),
                                                                       entry->native))) {
                    ++dev.library_pso_stores;
                }
            }
            if (cached_blob.empty()) {
                PersistPsoBlob(dev, native_dev, library_digest, entry->native);
            }
        }
        entry->native->AddRef();
        dev.pso_cache[pso_key] = entry->native;
        dev.pso_cache_key_of_digest[library_digest] = pso_key;
        TrackPsoResidency(dev, library_digest, /*compute=*/true);
        // F57: warm-up compiles states in batches before the first frame, which
        // is where a run commits the most, so the commit-headroom guard checks
        // here too: the shed happens while there is still something cold to
        // give back, not after a creation has already failed.
        ShedForCommitHeadroom(dev);
    }
#endif

    const uint64_t handle = dev.next_pso_handle++;
    dev.psos[handle] = std::move(entry);
    *out_pso_handle = handle;
    return 0;
}

int32_t D3D12XboxDestroyPipelineState(uint64_t device_handle, uint64_t pso_handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    return it->second->psos.erase(pso_handle) > 0 ? 0 : -2;
}

int32_t D3D12XboxDispatchCompute(
    uint64_t device_handle,
    uint64_t pso_handle,
    uint32_t group_x,
    uint32_t group_y,
    uint32_t group_z,
    const uint32_t* root_constants,
    uint32_t root_constant_count,
    void* out_uav_data,
    uint32_t uav_byte_size) {
    if (group_x == 0 || group_y == 0 || group_z == 0 || !out_uav_data || uav_byte_size == 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto pso_it = dev.psos.find(pso_handle);
    if (pso_it == dev.psos.end() || !pso_it->second->is_compute) {
        return -2;
    }
    auto rs_it = dev.root_signatures.find(pso_it->second->root_sig_handle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }

#if defined(_WIN32)
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev || !pso_it->second->native || !rs_it->second->native) {
        return -3;
    }

    // Stage CORE-E3: a device the host has removed is not asked to run anything,
    // and the reason it gave is what the call answers with. The commands are
    // recorded before the check so the ring names what the device was last asked
    // to do even when the answer is a refusal.
    dev.tdr.Record(D3D12XBOX_COMMAND_KIND_SET_PIPELINE_STATE, 0, pso_handle,
                   pso_it->second->root_sig_handle, 0);
    dev.tdr.Record(D3D12XBOX_COMMAND_KIND_DISPATCH, 0, pso_handle,
                   pso_it->second->root_sig_handle, group_x);
    const HRESULT pre_submit_reason = native_dev->GetDeviceRemovedReason();
    if (pre_submit_reason != S_OK) {
        dev.tdr.MarkRemoved(static_cast<int32_t>(pre_submit_reason));
        return static_cast<int32_t>(pre_submit_reason);
    }

    // Issue #96: the arena is made before this dispatch records anything, so a
    // resource the submission reads is never created under the open list.
    const bool wants_arena = pso_it->second->uses_spill_arena &&
                             rs_it->second->spill_param_idx >= 0;
    const bool have_arena = wants_arena && dev.EnsureSpillArena(native_dev);
    // A state that spills has to have somewhere to spill. Its own accesses name
    // UAV register 1, so a submission that leaves that register unbound is a
    // fault on the GPU rather than a failing call: the dispatch is refused
    // instead, and counted, so the title hears about it.
    if (pso_it->second->uses_spill_arena && !have_arena) {
        g_spill_arena_unbound.fetch_add(1, std::memory_order_relaxed);
        return -5;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cmd = nullptr;
    ID3D12Resource* uav_buf = nullptr;
    ID3D12Resource* rb_buf = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE ev = nullptr;

    auto cleanup = [&]() {
        if (ev) CloseHandle(ev);
        if (fence) fence->Release();
        if (rb_buf) rb_buf->Release();
        if (uav_buf) uav_buf->Release();
        if (cmd) cmd->Release();
        if (alloc) alloc->Release();
        if (queue) queue->Release();
    };

    const uint64_t aligned_bytes = AlignUp(uav_byte_size, 256);

    HRESULT hr = native_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    hr = native_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    hr = native_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso_it->second->native, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cmd));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_HEAP_PROPERTIES def_heap{};
    def_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC uav_desc{};
    uav_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    uav_desc.Width = aligned_bytes;
    uav_desc.Height = 1;
    uav_desc.DepthOrArraySize = 1;
    uav_desc.MipLevels = 1;
    uav_desc.Format = DXGI_FORMAT_UNKNOWN;
    uav_desc.SampleDesc.Count = 1;
    uav_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    uav_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    hr = native_dev->CreateCommittedResource(
        &def_heap, D3D12_HEAP_FLAG_NONE, &uav_desc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
        __uuidof(ID3D12Resource), reinterpret_cast<void**>(&uav_buf));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_HEAP_PROPERTIES rb_heap{};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rb_desc = uav_desc;
    rb_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    hr = native_dev->CreateCommittedResource(
        &rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rb_buf));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    cmd->SetComputeRootSignature(rs_it->second->native);
    if (rs_it->second->bindless) {
        // The console's own root parameters, bound as the title bound them and
        // published here, immediately before the dispatch: a table whose heap
        // moved since it was bound is resolved again at this point and not
        // earlier.
        ApplyRootBindings(dev, *rs_it->second, cmd, /*compute=*/true);
    } else if (rs_it->second->constants_param_idx >= 0 && root_constants &&
               root_constant_count > 0) {
        const uint32_t n =
            (std::min)(root_constant_count, rs_it->second->desc.NumRootConstants32Bit);
        cmd->SetComputeRoot32BitConstants(
            static_cast<UINT>(rs_it->second->constants_param_idx), n, root_constants, 0);
    }
    if (rs_it->second->uav0_param_idx >= 0) {
        cmd->SetComputeRootUnorderedAccessView(
            static_cast<UINT>(rs_it->second->uav0_param_idx), uav_buf->GetGPUVirtualAddress());
    }
    // Issue #96: a program that spills registers reads and writes the arena at
    // UAV register 1, so it is bound right before the dispatch that needs it -
    // and a program that spills with nowhere to put its spills is counted rather
    // than run against a register that was never bound.
    if (pso_it->second->uses_spill_arena) {
        cmd->SetComputeRootUnorderedAccessView(
            static_cast<UINT>(rs_it->second->spill_param_idx),
            dev.spill_arena->GetGPUVirtualAddress());
        g_spill_arena_bound.fetch_add(1, std::memory_order_relaxed);
    }
    cmd->Dispatch(group_x, group_y, group_z);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = uav_buf;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmd->ResourceBarrier(1, &barrier);
    cmd->CopyBufferRegion(rb_buf, 0, uav_buf, 0, uav_byte_size);

    hr = cmd->Close();
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    ID3D12CommandList* lists[] = {cmd};
    dev.tdr.RecordSubmit();
    queue->ExecuteCommandLists(1, lists);

    hr = native_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!ev) { cleanup(); return -4; }
    hr = queue->Signal(fence, 1);
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 5000);
    }
    // Stage CORE-E3: the submission is only read back if the device survived it.
    const HRESULT post_submit_reason = native_dev->GetDeviceRemovedReason();
    if (post_submit_reason != S_OK) {
        dev.tdr.MarkRemoved(static_cast<int32_t>(post_submit_reason));
        cleanup();
        return static_cast<int32_t>(post_submit_reason);
    }

    void* mapped = nullptr;
    D3D12_RANGE range{0, uav_byte_size};
    hr = rb_buf->Map(0, &range, &mapped);
    if (FAILED(hr) || !mapped) { cleanup(); return static_cast<int32_t>(hr); }
    std::memcpy(out_uav_data, mapped, uav_byte_size);
    D3D12_RANGE empty_range{0, 0};
    rb_buf->Unmap(0, &empty_range);

    cleanup();
    return 0;
#else
    (void)root_constants;
    (void)root_constant_count;
    return -3;
#endif
}

int32_t D3D12XboxRenderWithPipelineState(
    uint64_t device_handle,
    uint64_t pso_handle,
    uint32_t width,
    uint32_t height,
    uint32_t vertex_count,
    const char* optional_ppm_path,
    uint64_t* out_pixel_hash) {
    if (width == 0 || height == 0 || vertex_count == 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto pso_it = dev.psos.find(pso_handle);
    if (pso_it == dev.psos.end() || pso_it->second->is_compute) {
        return -2;
    }
    auto rs_it = dev.root_signatures.find(pso_it->second->root_sig_handle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }

#if defined(_WIN32)
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev || !pso_it->second->native || !rs_it->second->native) {
        return -3;
    }

    // Stage CORE-E3: the frame's commands are recorded in the ring, and the same
    // set is recorded when the device has been removed so the report names what
    // it was last asked to draw.
    dev.tdr.Record(D3D12XBOX_COMMAND_KIND_SET_PIPELINE_STATE, 0, pso_handle,
                   pso_it->second->root_sig_handle, 0);
    dev.tdr.Record(D3D12XBOX_COMMAND_KIND_DRAW_INSTANCED, 0, pso_handle,
                   pso_it->second->root_sig_handle, vertex_count);
    const HRESULT pre_submit_reason = native_dev->GetDeviceRemovedReason();
    if (pre_submit_reason != S_OK) {
        dev.tdr.MarkRemoved(static_cast<int32_t>(pre_submit_reason));
        return static_cast<int32_t>(pre_submit_reason);
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cmd = nullptr;
    ID3D12DescriptorHeap* rtv_heap = nullptr;
    ID3D12Resource* rt = nullptr;
    ID3D12Resource* rb = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE ev = nullptr;

    auto cleanup = [&]() {
        if (ev) CloseHandle(ev);
        if (fence) fence->Release();
        if (rb) rb->Release();
        if (rt) rt->Release();
        if (rtv_heap) rtv_heap->Release();
        if (cmd) cmd->Release();
        if (alloc) alloc->Release();
        if (queue) queue->Release();
    };

    HRESULT hr = native_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    hr = native_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    hr = native_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso_it->second->native, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cmd));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    hr = native_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&rtv_heap));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_HEAP_PROPERTIES def_heap{};
    def_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rt_desc{};
    rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rt_desc.Width = width;
    rt_desc.Height = height;
    rt_desc.DepthOrArraySize = 1;
    rt_desc.MipLevels = 1;
    rt_desc.Format = static_cast<DXGI_FORMAT>(pso_it->second->rtv_format);
    rt_desc.SampleDesc.Count = 1;
    rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_CLEAR_VALUE cv{};
    cv.Format = rt_desc.Format;
    cv.Color[0] = 0.05f;
    cv.Color[1] = 0.07f;
    cv.Color[2] = 0.11f;
    cv.Color[3] = 1.0f;

    hr = native_dev->CreateCommittedResource(
        &def_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
        D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
        __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rt));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    native_dev->CreateRenderTargetView(rt, nullptr, rtv_handle);

    const uint64_t row_pitch = AlignUp(static_cast<uint64_t>(width) * 4ull, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    const uint64_t rb_size = row_pitch * height;
    D3D12_HEAP_PROPERTIES rb_heap{};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rb_desc{};
    rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_desc.Width = rb_size;
    rb_desc.Height = 1;
    rb_desc.DepthOrArraySize = 1;
    rb_desc.MipLevels = 1;
    rb_desc.Format = DXGI_FORMAT_UNKNOWN;
    rb_desc.SampleDesc.Count = 1;
    rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    hr = native_dev->CreateCommittedResource(
        &rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rb));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    cmd->SetGraphicsRootSignature(rs_it->second->native);
    // A console root signature is published right before the draw, which is
    // where the console publishes it too.
    ApplyRootBindings(dev, *rs_it->second, cmd, /*compute=*/false);
    cmd->RSSetViewports(1, &vp);
    cmd->RSSetScissorRects(1, &sc);
    cmd->OMSetRenderTargets(1, &rtv_handle, FALSE, nullptr);
    cmd->ClearRenderTargetView(rtv_handle, cv.Color, 0, nullptr);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->DrawInstanced(vertex_count, 1, 0, 0);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = rt;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmd->ResourceBarrier(1, &barrier);

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = rt_desc.Format;
    dst.PlacedFootprint.Footprint.Width = width;
    dst.PlacedFootprint.Footprint.Height = height;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(row_pitch);

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = rt;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

    hr = cmd->Close();
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    ID3D12CommandList* lists[] = {cmd};
    dev.tdr.RecordSubmit();
    queue->ExecuteCommandLists(1, lists);

    hr = native_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!ev) { cleanup(); return -4; }
    queue->Signal(fence, 1);
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 5000);
    }
    // Stage CORE-E3: the frame is only read back if the device survived it.
    const HRESULT post_submit_reason = native_dev->GetDeviceRemovedReason();
    if (post_submit_reason != S_OK) {
        dev.tdr.MarkRemoved(static_cast<int32_t>(post_submit_reason));
        cleanup();
        return static_cast<int32_t>(post_submit_reason);
    }

    void* mapped = nullptr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(rb_size)};
    hr = rb->Map(0, &range, &mapped);
    if (FAILED(hr) || !mapped) { cleanup(); return static_cast<int32_t>(hr); }

    blackwall::FrameBufferRgba8 frame{};
    frame.width = width;
    frame.height = height;
    frame.pixels.resize(static_cast<size_t>(width) * height * 4ull);
    const auto* src_bytes = static_cast<const uint8_t*>(mapped);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(frame.pixels.data() + static_cast<size_t>(y) * width * 4ull,
                    src_bytes + static_cast<size_t>(y) * row_pitch,
                    static_cast<size_t>(width) * 4ull);
    }
    D3D12_RANGE empty_range{0, 0};
    rb->Unmap(0, &empty_range);

    if (out_pixel_hash) {
        *out_pixel_hash = frame.ComputeFnv1aHash();
    }
    if (optional_ppm_path && optional_ppm_path[0] != '\0') {
        auto st = frame.WritePpm(optional_ppm_path);
        if (!st.ok()) {
            cleanup();
            return static_cast<int32_t>(st.code);
        }
    }
    cleanup();
    return 0;
#else
    (void)optional_ppm_path;
    (void)out_pixel_hash;
    return -3;
#endif
}

int32_t D3D12XboxCreateRaytracingPipelineState(
    uint64_t device_handle,
    const D3D12XBOX_RAYTRACING_PSO_DESC* desc,
    uint64_t* out_pso_handle) {
    if (!desc || !out_pso_handle || !desc->DxilLibrary.Bytecode ||
        desc->DxilLibrary.BytecodeLength == 0) {
        return -1;
    }
    *out_pso_handle = 0;

    const auto* bytes = static_cast<const uint8_t*>(desc->DxilLibrary.Bytecode);
    std::vector<uint8_t> raw(bytes, bytes + desc->DxilLibrary.BytecodeLength);
    blackwall::ShaderTranslationResult translated{};
    auto st = blackwall::TranslateXboxShaderToPc(raw, translated);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }
    if (translated.source_info.kind != blackwall::ShaderContainerKind::Dxil) {
        return static_cast<int32_t>(blackwall::StatusCode::ShaderError);
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    if (desc->GlobalRootSignatureHandle != 0 &&
        dev.root_signatures.find(desc->GlobalRootSignatureHandle) == dev.root_signatures.end()) {
        return -2;
    }

    auto entry = std::make_unique<PipelineStateEntry>();
    entry->is_raytracing = true;
    entry->root_sig_handle = desc->GlobalRootSignatureHandle;
    entry->pso_key = translated.translated_hash ^
                     (static_cast<uint64_t>(desc->MaxPayloadSizeInBytes) << 32) ^
                     desc->MaxTraceRecursionDepth;
    entry->max_payload_bytes = desc->MaxPayloadSizeInBytes;
    entry->max_attribute_bytes = desc->MaxAttributeSizeInBytes;
    entry->max_recursion_depth = desc->MaxTraceRecursionDepth;
#if defined(_WIN32)
    // When Hardware DXR (Tier >= 1.0) is available, attempt to create a native
    // ID3D12StateObject; fall back to software DXR backing on synthetic libs.
    if (dev.backend && dev.backend->AdapterInfo().raytracing_tier >= 10 &&
        dev.backend->NativeDevice5()) {
        auto* dev5 = static_cast<ID3D12Device5*>(dev.backend->NativeDevice5());

        D3D12_DXIL_LIBRARY_DESC lib_desc{};
        lib_desc.DXILLibrary.pShaderBytecode = translated.pc_bytecode.data();
        lib_desc.DXILLibrary.BytecodeLength = translated.pc_bytecode.size();
        lib_desc.NumExports = 0;
        lib_desc.pExports = nullptr;

        D3D12_RAYTRACING_SHADER_CONFIG shader_cfg{};
        shader_cfg.MaxPayloadSizeInBytes = desc->MaxPayloadSizeInBytes;
        shader_cfg.MaxAttributeSizeInBytes = desc->MaxAttributeSizeInBytes;

        D3D12_RAYTRACING_PIPELINE_CONFIG pipe_cfg{};
        pipe_cfg.MaxTraceRecursionDepth = desc->MaxTraceRecursionDepth;

        D3D12_STATE_SUBOBJECT subobjects[4]{};
        UINT subobject_count = 0;

        subobjects[subobject_count].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
        subobjects[subobject_count].pDesc = &lib_desc;
        ++subobject_count;

        subobjects[subobject_count].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;
        subobjects[subobject_count].pDesc = &shader_cfg;
        ++subobject_count;

        subobjects[subobject_count].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;
        subobjects[subobject_count].pDesc = &pipe_cfg;
        ++subobject_count;

        D3D12_GLOBAL_ROOT_SIGNATURE global_rs{};
        if (desc->GlobalRootSignatureHandle != 0) {
            auto rs_it = dev.root_signatures.find(desc->GlobalRootSignatureHandle);
            if (rs_it != dev.root_signatures.end() && rs_it->second->native) {
                global_rs.pGlobalRootSignature = rs_it->second->native;
                subobjects[subobject_count].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;
                subobjects[subobject_count].pDesc = &global_rs;
                ++subobject_count;
            }
        }

        D3D12_STATE_OBJECT_DESC so_desc{};
        so_desc.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
        so_desc.NumSubobjects = subobject_count;
        so_desc.pSubobjects = subobjects;

        ID3D12StateObject* native_so = nullptr;
        if (SUCCEEDED(dev5->CreateStateObject(&so_desc, __uuidof(ID3D12StateObject),
                                              reinterpret_cast<void**>(&native_so)))) {
            entry->native_state_object = native_so;
        }
    }
#endif
    ++dev.pso_cache_misses;
    const uint64_t h = dev.next_pso_handle++;
    dev.psos.emplace(h, std::move(entry));
    *out_pso_handle = h;
    return 0;
}

int32_t D3D12XboxGetShaderIdentifier(
    uint64_t device_handle,
    uint64_t rtpso_handle,
    const char* export_name,
    void* out_identifier_32bytes) {
    if (!export_name || export_name[0] == '\0' || !out_identifier_32bytes) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    const auto& dev = *dev_it->second;
    auto pso_it = dev.psos.find(rtpso_handle);
    if (pso_it == dev.psos.end() || !pso_it->second->is_raytracing) {
        return -2;
    }
    const auto& rtpso = *pso_it->second;

#if defined(_WIN32)
    if (rtpso.native_state_object) {
        ID3D12StateObjectProperties* props = nullptr;
        if (SUCCEEDED(rtpso.native_state_object->QueryInterface(
                __uuidof(ID3D12StateObjectProperties), reinterpret_cast<void**>(&props))) &&
            props) {
            const int wlen = MultiByteToWideChar(CP_UTF8, 0, export_name, -1, nullptr, 0);
            if (wlen > 0) {
                std::wstring wname(static_cast<size_t>(wlen), L'\0');
                MultiByteToWideChar(CP_UTF8, 0, export_name, -1, wname.data(), wlen);
                const void* id = props->GetShaderIdentifier(wname.c_str());
                if (id) {
                    std::memcpy(out_identifier_32bytes, id, 32);
                    props->Release();
                    return 0;
                }
            }
            props->Release();
            return -4;
        }
    }
#endif

    // Deterministic synthetic 32-byte shader identifier for software DXR fallback.
    uint64_t h = 0xCBF29CE484222325ull ^ rtpso.pso_key;
    for (const char* p = export_name; *p != '\0'; ++p) {
        h ^= static_cast<uint8_t>(*p);
        h *= 0x100000001B3ull;
    }
    auto* out = static_cast<uint8_t*>(out_identifier_32bytes);
    for (size_t i = 0; i < 4; ++i) {
        const uint64_t mixed = h ^ (0x9E3779B97F4A7C15ull * (i + 1));
        std::memcpy(out + i * 8, &mixed, 8);
    }
    return 0;
}

int32_t D3D12XboxDispatchRays(
    uint64_t device_handle,
    const D3D12XBOX_DISPATCH_RAYS_DESC* desc,
    const char* optional_ppm_path,
    D3D12XBOX_DISPATCH_RAYS_RESULT* out_result) {
    if (!desc || desc->Width == 0 || desc->Height == 0) {
        return -1;
    }
    const uint32_t depth = desc->Depth == 0 ? 1u : desc->Depth;

    // Validate D3D12 SBT alignment rules when GPU virtual addresses are supplied.
    if (desc->RayGenerationShaderRecord.StartAddress != 0) {
        if ((desc->RayGenerationShaderRecord.StartAddress % 32ull) != 0 ||
            desc->RayGenerationShaderRecord.SizeInBytes < 32ull) {
            return -1;
        }
    }
    const D3D12XBOX_SHADER_RECORD_RANGE tables[3] = {
        desc->MissShaderTable,
        desc->HitGroupTable,
        desc->CallableShaderTable,
    };
    for (const auto& tbl : tables) {
        if (tbl.StartAddress != 0 && (tbl.StartAddress % 64ull) != 0) {
            return -1;
        }
        if (tbl.StrideInBytes != 0 && (tbl.StrideInBytes % 32ull) != 0) {
            return -1;
        }
    }

    if (out_result) {
        std::memset(out_result, 0, sizeof(*out_result));
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto pso_it = dev.psos.find(desc->RaytracingPsoHandle);
    if (pso_it == dev.psos.end() || !pso_it->second->is_raytracing) {
        return -2;
    }
    auto as_it = dev.accel_structs.find(desc->TlasHandle);
    if (as_it == dev.accel_structs.end()) {
        return -2;
    }
    const auto& rtpso = *pso_it->second;
    const auto& tlas = *as_it->second;

#if defined(_WIN32)
    // Hardware DXR path when native RTPSO, native TLAS, and GPU SBT are all present.
    if (dev.backend && dev.backend->AdapterInfo().raytracing_tier >= 10 &&
        dev.backend->NativeDevice5() && rtpso.native_state_object &&
        tlas.dxr_as_buffer && desc->RayGenerationShaderRecord.StartAddress != 0) {
        auto* dev5 = static_cast<ID3D12Device5*>(dev.backend->NativeDevice5());
        D3D12_COMMAND_QUEUE_DESC qdesc{};
        qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* queue = nullptr;
        ID3D12CommandAllocator* alloc = nullptr;
        ID3D12GraphicsCommandList* raw_cl = nullptr;
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        ID3D12Fence* fence = nullptr;
        HANDLE ev = nullptr;
        auto cleanup_dxr = [&]() {
            if (ev) CloseHandle(ev);
            if (fence) fence->Release();
            if (cl4) cl4->Release();
            if (raw_cl) raw_cl->Release();
            if (alloc) alloc->Release();
            if (queue) queue->Release();
        };
        HRESULT hr = dev5->CreateCommandQueue(&qdesc, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
        if (SUCCEEDED(hr) && queue) {
            hr = dev5->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                              reinterpret_cast<void**>(&alloc));
        }
        if (SUCCEEDED(hr) && alloc) {
            hr = dev5->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                         __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&raw_cl));
        }
        if (SUCCEEDED(hr) && raw_cl) {
            hr = raw_cl->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4));
        }
        if (SUCCEEDED(hr) && cl4) {
            if (rtpso.root_sig_handle != 0) {
                auto rs_it = dev.root_signatures.find(rtpso.root_sig_handle);
                if (rs_it != dev.root_signatures.end() && rs_it->second->native) {
                    cl4->SetComputeRootSignature(rs_it->second->native);
                }
            }
            cl4->SetPipelineState1(rtpso.native_state_object);

            D3D12_DISPATCH_RAYS_DESC dxr_desc{};
            dxr_desc.RayGenerationShaderRecord.StartAddress = desc->RayGenerationShaderRecord.StartAddress;
            dxr_desc.RayGenerationShaderRecord.SizeInBytes = desc->RayGenerationShaderRecord.SizeInBytes;
            dxr_desc.MissShaderTable.StartAddress = desc->MissShaderTable.StartAddress;
            dxr_desc.MissShaderTable.SizeInBytes = desc->MissShaderTable.SizeInBytes;
            dxr_desc.MissShaderTable.StrideInBytes = desc->MissShaderTable.StrideInBytes;
            dxr_desc.HitGroupTable.StartAddress = desc->HitGroupTable.StartAddress;
            dxr_desc.HitGroupTable.SizeInBytes = desc->HitGroupTable.SizeInBytes;
            dxr_desc.HitGroupTable.StrideInBytes = desc->HitGroupTable.StrideInBytes;
            dxr_desc.CallableShaderTable.StartAddress = desc->CallableShaderTable.StartAddress;
            dxr_desc.CallableShaderTable.SizeInBytes = desc->CallableShaderTable.SizeInBytes;
            dxr_desc.CallableShaderTable.StrideInBytes = desc->CallableShaderTable.StrideInBytes;
            dxr_desc.Width = desc->Width;
            dxr_desc.Height = desc->Height;
            dxr_desc.Depth = depth;
            cl4->DispatchRays(&dxr_desc);

            hr = cl4->Close();
            if (SUCCEEDED(hr)) {
                ID3D12CommandList* lists[] = {cl4};
                queue->ExecuteCommandLists(1, lists);
                hr = dev5->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                       reinterpret_cast<void**>(&fence));
                if (SUCCEEDED(hr) && fence) {
                    ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
                    if (ev) {
                        queue->Signal(fence, 1);
                        if (fence->GetCompletedValue() < 1) {
                            fence->SetEventOnCompletion(1, ev);
                            WaitForSingleObject(ev, 5000);
                        }
                    }
                }
                cleanup_dxr();
                if (out_result) {
                    out_result->UsedHardwareDxr = 1;
                    out_result->FrameHash = rtpso.pso_key ^
                                            (static_cast<uint64_t>(desc->Width) << 16) ^
                                            desc->Height;
                }
                return 0;
            }
        }
        cleanup_dxr();
    }
#endif

    // Software BVH fallback path (WARP / non-DXR adapters / synthetic SBT).
    blackwall::RtDispatchParams rt_params{};
    rt_params.width = desc->Width;
    rt_params.height = desc->Height;
    rt_params.max_bounces = desc->MaxBounces > 0 ? desc->MaxBounces : 2u;

    blackwall::FrameBufferRgba8 frame{};
    auto st = tlas.bvh.RenderScene(rt_params, frame, nullptr);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }
    if (optional_ppm_path && optional_ppm_path[0] != '\0') {
        auto wst = frame.WritePpm(optional_ppm_path);
        if (!wst.ok()) {
            return static_cast<int32_t>(wst.code);
        }
    }
    if (out_result) {
        out_result->UsedHardwareDxr = 0;
        out_result->FrameHash = frame.ComputeFnv1aHash();
    }
    return 0;
}

int32_t D3D12XboxTraceRayInline(
    uint64_t device_handle,
    uint64_t tlas_handle,
    const SCARLETT_RAY_DESC* ray,
    uint32_t ray_flags,
    uint32_t instance_inclusion_mask,
    SCARLETT_RAY_HIT* out_hit) {
    if (!ray || !out_hit) {
        return -1;
    }
    std::memset(out_hit, 0, sizeof(*out_hit));
    if (instance_inclusion_mask == 0u) {
        return 0;
    }
    (void)ray_flags;

    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return -2;
    }
    auto as_it = dev_it->second->accel_structs.find(tlas_handle);
    if (as_it == dev_it->second->accel_structs.end()) {
        return -2;
    }

    blackwall::RtRay rt_ray{};
    rt_ray.origin = {ray->Origin[0], ray->Origin[1], ray->Origin[2]};
    rt_ray.direction = {ray->Direction[0], ray->Direction[1], ray->Direction[2]};
    rt_ray.t_min = ray->TMin;
    rt_ray.t_max = ray->TMax;
    blackwall::RtHit hit{};
    if (as_it->second->bvh.TraceRay(rt_ray, hit)) {
        out_hit->Hit = 1;
        out_hit->T = hit.t;
        out_hit->TriangleIndex = hit.triangle_index;
        out_hit->Normal[0] = hit.normal.x;
        out_hit->Normal[1] = hit.normal.y;
        out_hit->Normal[2] = hit.normal.z;
    }
    return 0;
}

int32_t D3D12XboxGetPipelineCacheStats(
    uint64_t device_handle,
    D3D12XBOX_PIPELINE_CACHE_STATS* out_stats) {
    if (!out_stats) {
        return -1;
    }
    std::memset(out_stats, 0, sizeof(*out_stats));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    const auto& dev = *it->second;
    out_stats->CacheHits = dev.pso_cache_hits;
    out_stats->CacheMisses = dev.pso_cache_misses;
    out_stats->LiveRootSignatures = static_cast<uint32_t>(dev.root_signatures.size());
    out_stats->LiveDescriptorHeaps = static_cast<uint32_t>(dev.descriptor_heaps.size());
    for (const auto& kv : dev.psos) {
        if (kv.second->is_raytracing) {
            ++out_stats->LiveRaytracingPsos;
        } else if (kv.second->is_compute) {
            ++out_stats->LiveComputePsos;
        } else {
            ++out_stats->LiveGraphicsPsos;
        }
    }
    out_stats->LibraryPsoHits = dev.library_pso_hits;
    out_stats->LibraryPsoStores = dev.library_pso_stores;
    out_stats->LibraryCacheWrites = dev.library_cache_writes;
    out_stats->LibraryCacheLoads = dev.library_cache_loads;
    out_stats->LibraryCacheFallbacks = dev.library_cache_fallbacks;
    // F29: the per-state blob cache and the residency of what the device holds.
    out_stats->PsoBlobStores = dev.pso_blob_stores;
    out_stats->PsoBlobLoads = dev.pso_blob_loads;
    out_stats->PsoBlobMisses = dev.pso_blob_misses;
    out_stats->PsoBlobPersistFailures = dev.pso_blob_persist_failures;
    out_stats->PsoColdEvictions = dev.pso_cold_evictions;
    out_stats->PsoHostResidentGraphics = dev.pso_residency.resident_graphics();
    out_stats->PsoCompilerFaults = g_pso_compiler_faults.load(std::memory_order_relaxed);
    return 0;
}

// ---------------------------------------------------------------------------
// C3: the pipeline library and the PSO disk cache
// ---------------------------------------------------------------------------

namespace {

// What one library holds, and what the device did with the cache around it.
void FillPipelineLibraryInfo(const D3D12XsDeviceState& dev,
                             const XboxD3D12PipelineLibraryProxy* library,
                             D3D12XBOX_PIPELINE_LIBRARY_INFO& out_info) {
    out_info.PsoHits = dev.library_pso_hits;
    out_info.PsoStores = dev.library_pso_stores;
    out_info.CacheWrites = dev.library_cache_writes;
    out_info.CacheLoads = dev.library_cache_loads;
    out_info.CacheFallbacks = dev.library_cache_fallbacks;
#if defined(_WIN32)
    if (library && library->native) {
        out_info.SerializedSize = static_cast<uint64_t>(library->native->GetSerializedSize());
        out_info.StoredPipelines = library->stored_pipelines.load(std::memory_order_relaxed);
    }
#else
    (void)library;
#endif
}

// Writes a whole buffer under a temporary name and replaces the target with it in
// one call, so a crash during the write leaves the previous file or none.
bool WriteFileAtomically(const std::string& final_path, const void* head, size_t head_bytes,
                         const void* payload, size_t payload_bytes) {
    const std::string temp_path =
        final_path + ".tmp" +
        std::to_string(g_pso_cache_temp_counter.fetch_add(1, std::memory_order_relaxed));
    std::FILE* file = std::fopen(temp_path.c_str(), "wb");
    if (!file) return false;
    bool ok = head_bytes == 0 || std::fwrite(head, 1, head_bytes, file) == head_bytes;
    if (ok && payload_bytes != 0) {
        ok = std::fwrite(payload, 1, payload_bytes, file) == payload_bytes;
    }
    if (std::fflush(file) != 0) ok = false;
    if (std::fclose(file) != 0) ok = false;
    if (!ok || !ReplaceCacheFile(temp_path, final_path)) {
        std::error_code ec;
        std::filesystem::remove(temp_path, ec);
        return false;
    }
    return true;
}

// Reads a cache file and validates all of it before the blob is handed to the
// driver: the magic, the format version, the header's own size and checksum, the
// adapter, the length against the ceiling and against the file's real size, and
// the payload's checksum.
bool ReadCacheFile(const std::string& path, uint64_t adapter_luid, std::vector<uint8_t>& out_blob) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    PsoCacheFileHeader header{};
    const size_t head_read = std::fread(&header, 1, sizeof(header), file);
    bool ok = head_read == sizeof(header);
    ok = ok && std::memcmp(header.magic, kPsoCacheMagic, sizeof(kPsoCacheMagic)) == 0;
    ok = ok && header.format_version == kPsoCacheFormatVersion;
    ok = ok && header.header_bytes == sizeof(PsoCacheFileHeader);
    ok = ok && header.header_checksum == PsoCacheHeaderChecksum(header);
    ok = ok && header.adapter_luid == adapter_luid;
    ok = ok && header.blob_bytes <= kPsoCacheMaxBlobBytes;
    if (ok) {
        std::error_code ec;
        const auto file_bytes = std::filesystem::file_size(path, ec);
        ok = !ec && static_cast<uint64_t>(file_bytes) ==
                         static_cast<uint64_t>(sizeof(PsoCacheFileHeader)) + header.blob_bytes;
    }
    if (!ok) {
        std::fclose(file);
        return false;
    }
    std::vector<uint8_t> blob(static_cast<size_t>(header.blob_bytes));
    const size_t got = blob.empty() ? 0 : std::fread(blob.data(), 1, blob.size(), file);
    std::fclose(file);
    if (got != blob.size()) return false;
    if (CacheDigest(blob.data(), blob.size()) != header.blob_checksum) return false;
    out_blob = std::move(blob);
    return true;
}

// Drops the device's reference on a library, without touching one the caller
// still holds.
void ReleaseLibraryReference(XboxD3D12PipelineLibraryProxy* library) {
    DropLibraryReference(library);
}

}  // namespace

int32_t D3D12XboxCreatePipelineLibrary(
    uint64_t device_handle,
    const void* library_blob,
    uint64_t blob_size,
    void** out_library,
    D3D12XBOX_PIPELINE_LIBRARY_INFO* out_info) {
    if (!out_library) {
        return -1;
    }
    *out_library = nullptr;
    if (out_info) std::memset(out_info, 0, sizeof(*out_info));
    if (blob_size != 0 && !library_blob) {
        return -1;
    }
    if (blob_size > kPsoCacheMaxBlobBytes) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
#if defined(_WIN32)
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend ? dev.backend->NativeDevice() : nullptr);
    if (!native_dev) {
        return -3;
    }
    // The library keeps the bytes it was made from, so they are copied into the
    // object that owns the library rather than handed over from the caller's
    // buffer.
    std::vector<uint8_t> blob;
    if (blob_size != 0) {
        const auto* bytes = static_cast<const uint8_t*>(library_blob);
        blob.assign(bytes, bytes + blob_size);
    }
    ID3D12PipelineLibrary* host_library = nullptr;
    bool rebuilt = false;
    const HRESULT hr = CreateHostPipelineLibrary(native_dev, blob, &host_library, &rebuilt);
    if (FAILED(hr) || !host_library) {
        return static_cast<int32_t>(hr);
    }
    auto* proxy = WrapHostPipelineLibrary(host_library, native_dev, std::move(blob));
    if (!proxy) {
        host_library->Release();
        return -3;
    }
    if (rebuilt) ++dev.library_cache_fallbacks;
    if (out_info) {
        FillPipelineLibraryInfo(dev, proxy, *out_info);
        out_info->RebuiltFromScratch = rebuilt ? 1u : 0u;
    }
    *out_library = proxy;
    return 0;
#else
    (void)dev;
    (void)library_blob;
    return static_cast<int32_t>(static_cast<int32_t>(0x887A0004u));  // DXGI_ERROR_UNSUPPORTED
#endif
}

int32_t D3D12XboxSetActivePipelineLibrary(
    uint64_t device_handle,
    void* library) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto* incoming = static_cast<XboxD3D12PipelineLibraryProxy*>(library);
    if (incoming) {
        // The vtable is checked before the object is believed, so a pointer that
        // is not one of ours is refused instead of stored.
        if (incoming->lpVtbl != kXboxPipelineLibraryVtbl.data()) {
            return -1;
        }
        incoming->ref_count.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseLibraryReference(dev.active_library);
    dev.active_library = incoming;
    return 0;
}

int32_t D3D12XboxGetActivePipelineLibrary(
    uint64_t device_handle,
    void** out_library) {
    if (!out_library) {
        return -1;
    }
    *out_library = nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto* library = it->second->active_library;
    if (library) library->ref_count.fetch_add(1, std::memory_order_relaxed);
    *out_library = library;
    return 0;
}

int32_t D3D12XboxDestroyPipelineLibrary(
    uint64_t device_handle,
    void* library) {
    if (!library) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto* proxy = static_cast<XboxD3D12PipelineLibraryProxy*>(library);
    if (proxy->lpVtbl != kXboxPipelineLibraryVtbl.data()) {
        return -1;
    }
    ReleaseLibraryReference(proxy);
    return 0;
}

int32_t D3D12XboxSerializePipelineLibrary(
    uint64_t device_handle,
    void* library,
    void* out_blob,
    uint64_t buffer_size,
    uint64_t* out_size) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto* proxy = static_cast<XboxD3D12PipelineLibraryProxy*>(library);
    if (!proxy || proxy->lpVtbl != kXboxPipelineLibraryVtbl.data()) {
        return -1;
    }
#if defined(_WIN32)
    if (!proxy->native) {
        return -1;
    }
    const SIZE_T needed = proxy->native->GetSerializedSize();
    if (out_size) *out_size = static_cast<uint64_t>(needed);
    if (needed == 0 || needed > kPsoCacheMaxBlobBytes) {
        return needed == 0 ? 0 : -1;
    }
    if (!out_blob) {
        return 0;
    }
    if (buffer_size < needed) {
        return -1;
    }
    const HRESULT hr = proxy->native->Serialize(out_blob, needed);
    return FAILED(hr) ? static_cast<int32_t>(hr) : 0;
#else
    (void)out_blob;
    (void)buffer_size;
    if (out_size) *out_size = 0;
    return static_cast<int32_t>(static_cast<int32_t>(0x887A0004u));
#endif
}

int32_t D3D12XboxSetPipelineCacheDirectory(
    uint64_t device_handle,
    const char* directory) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    dev.pipeline_cache_directory = directory ? directory : "";
    // F29: the per-state blobs live in the directory the title named, so a device
    // that is pointed somewhere else starts a new cache rather than counting the
    // files of the directory it left behind.
    dev.pso_blobs.SetDirectory(dev.pipeline_cache_directory);
    dev.pso_blob_scope_set = false;
    return 0;
}

int32_t D3D12XboxGetPipelineCacheDirectory(
    uint64_t device_handle,
    char* out_directory,
    uint32_t buffer_size) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    const std::string& directory = it->second->pipeline_cache_directory;
    const uint32_t needed = static_cast<uint32_t>(directory.size()) + 1u;
    if (out_directory && buffer_size >= needed) {
        std::memcpy(out_directory, directory.c_str(), needed);
    }
    return static_cast<int32_t>(needed);
}

int32_t D3D12XboxSavePipelineCache(
    uint64_t device_handle,
    void* library,
    const char* name,
    uint64_t* out_bytes_written) {
    if (out_bytes_written) *out_bytes_written = 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto* proxy = static_cast<XboxD3D12PipelineLibraryProxy*>(library);
    if (!proxy || proxy->lpVtbl != kXboxPipelineLibraryVtbl.data()) {
        return -1;
    }
    if (dev.pipeline_cache_directory.empty()) {
        return -3;
    }
#if defined(_WIN32)
    if (!proxy->native) {
        return -1;
    }
    const SIZE_T blob_bytes = proxy->native->GetSerializedSize();
    if (blob_bytes == 0 || blob_bytes > kPsoCacheMaxBlobBytes) {
        return -4;
    }
    std::vector<uint8_t> blob(static_cast<size_t>(blob_bytes));
    const HRESULT hr = proxy->native->Serialize(blob.data(), blob.size());
    if (FAILED(hr)) {
        return static_cast<int32_t>(hr);
    }
    std::error_code ec;
    std::filesystem::create_directories(dev.pipeline_cache_directory, ec);
    if (!std::filesystem::is_directory(dev.pipeline_cache_directory, ec)) {
        return -5;
    }
    PsoCacheFileHeader header{};
    std::memcpy(header.magic, kPsoCacheMagic, sizeof(kPsoCacheMagic));
    header.format_version = kPsoCacheFormatVersion;
    header.header_bytes = static_cast<uint32_t>(sizeof(PsoCacheFileHeader));
    header.adapter_luid = AdapterLuidDigest(proxy->device);
    header.blob_bytes = blob.size();
    header.blob_checksum = CacheDigest(blob.data(), blob.size());
    header.header_checksum = 0;
    header.header_checksum = PsoCacheHeaderChecksum(header);
    const std::string path = PsoCachePath(dev.pipeline_cache_directory, name ? name : "pipeline");
    if (!WriteFileAtomically(path, &header, sizeof(header), blob.data(), blob.size())) {
        return -6;
    }
    ++dev.library_cache_writes;
    if (out_bytes_written) {
        *out_bytes_written = static_cast<uint64_t>(sizeof(header) + blob.size());
    }
    return 0;
#else
    (void)name;
    return static_cast<int32_t>(static_cast<int32_t>(0x887A0004u));
#endif
}

int32_t D3D12XboxLoadPipelineCache(
    uint64_t device_handle,
    const char* name,
    void** out_library,
    D3D12XBOX_PIPELINE_LIBRARY_INFO* out_info) {
    if (!out_library) {
        return -1;
    }
    *out_library = nullptr;
    if (out_info) std::memset(out_info, 0, sizeof(*out_info));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) {
        return -2;
    }
    auto& dev = *it->second;
    if (dev.pipeline_cache_directory.empty()) {
        return -3;
    }
#if defined(_WIN32)
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend ? dev.backend->NativeDevice() : nullptr);
    if (!native_dev) {
        return -3;
    }
    const std::string path = PsoCachePath(dev.pipeline_cache_directory, name ? name : "pipeline");
    std::vector<uint8_t> blob;
    // A file that does not validate is not handed to the driver at all: the run
    // starts from an empty library and rebuilds the cache, which is what the
    // fallback counter and RebuiltFromScratch report.
    const bool read_ok = ReadCacheFile(path, AdapterLuidDigest(native_dev), blob);
    ID3D12PipelineLibrary* host_library = nullptr;
    bool rebuilt = false;
    HRESULT hr = S_OK;
    if (read_ok && !blob.empty()) {
        hr = CreateHostPipelineLibrary(native_dev, blob, &host_library, &rebuilt);
        if (FAILED(hr) || !host_library || rebuilt) {
            // The driver refused a blob whose header held. The empty library
            // CreateHostPipelineLibrary made in its place is the answer.
            ++dev.library_cache_fallbacks;
            if (!host_library) {
                std::vector<uint8_t> none;
                hr = CreateHostPipelineLibrary(native_dev, none, &host_library, nullptr);
            }
        }
    } else {
        // Either there is no file yet or it does not hold. A missing file is the
        // ordinary first run and is not a fallback; a file that is there and does
        // not validate is.
        std::error_code ec;
        if (std::filesystem::exists(path, ec)) ++dev.library_cache_fallbacks;
        std::vector<uint8_t> none;
        hr = CreateHostPipelineLibrary(native_dev, none, &host_library, nullptr);
        rebuilt = true;
    }
    if (FAILED(hr) || !host_library) {
        return static_cast<int32_t>(hr);
    }
    // The bytes move into the object that owns the library, so they live exactly
    // as long as the library does.
    auto* proxy = WrapHostPipelineLibrary(host_library, native_dev, std::move(blob));
    if (!proxy) {
        host_library->Release();
        return -3;
    }
    if (read_ok && !rebuilt) ++dev.library_cache_loads;
    if (out_info) {
        FillPipelineLibraryInfo(dev, proxy, *out_info);
        out_info->RebuiltFromScratch = rebuilt ? 1u : 0u;
    }
    *out_library = proxy;
    return 0;
#else
    (void)name;
    return static_cast<int32_t>(static_cast<int32_t>(0x887A0004u));
#endif
}

}  // extern "C"

// ---------------------------------------------------------------------------
// Stage CORE-E3: the vtable slot telemetry and the TDR diagnostics exports
// ---------------------------------------------------------------------------
extern "C" {

int32_t D3D12XboxGetVtableSlotTelemetry(D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY* out_entries,
                                        uint32_t capacity, uint32_t* out_count) {
    uint32_t total = 0;
    for (uint32_t kind = 0; kind < D3D12XBOX_VTABLE_INTERFACE_COUNT; ++kind) {
        for (uint32_t slot = 0; slot < D3D12XBOX_VTABLE_SLOT_LIMIT; ++slot) {
            const uint64_t calls =
                g_vtable_slot_telemetry[kind][slot].calls.load(std::memory_order_relaxed);
            if (calls == 0) continue;
            if (out_entries && total < capacity) {
                D3D12XBOX_VTABLE_SLOT_TELEMETRY_ENTRY& entry = out_entries[total];
                entry.InterfaceKind = kind;
                entry.Slot = slot;
                entry.CallCount = calls;
                entry.LastSequence =
                    g_vtable_slot_telemetry[kind][slot].last_sequence.load(std::memory_order_relaxed);
            }
            ++total;
        }
    }
    if (out_count) *out_count = total;
    return 0;
}

int32_t D3D12XboxResetVtableSlotTelemetry(void) {
    for (uint32_t kind = 0; kind < D3D12XBOX_VTABLE_INTERFACE_COUNT; ++kind) {
        for (uint32_t slot = 0; slot < D3D12XBOX_VTABLE_SLOT_LIMIT; ++slot) {
            g_vtable_slot_telemetry[kind][slot].calls.store(0, std::memory_order_relaxed);
            g_vtable_slot_telemetry[kind][slot].last_sequence.store(0, std::memory_order_relaxed);
        }
    }
    g_vtable_probe_sequence.store(1, std::memory_order_relaxed);
    return 0;
}

namespace {

// Copies a tracker's counters into the C-facing diagnostics. The ring is asked
// for its own snapshot by the caller, so this only fills what is not the ring.
void FillTdrCounters(TdrTracker& tdr, D3D12XBOX_TDR_DIAGNOSTICS* out) {
    std::lock_guard<std::mutex> lock(tdr.mutex);
    out->DredSupported = tdr.dred_supported;
    out->DredAutoBreadcrumbsEnabled = tdr.dred_auto_breadcrumbs;
    out->DredPageFaultReportingEnabled = tdr.dred_page_fault;
    out->DredAutoBreadcrumbNodes = tdr.dred_nodes;
    out->DredGpuCompletedCommands = tdr.dred_last_completed;
    out->DredPageFaultAddress = tdr.dred_page_fault_address;
    out->DredBreadcrumbContextEnabled = tdr.dred.breadcrumb_context ? 1u : 0u;
    out->DredDeviceState = tdr.dred.device_state;
    out->DredPageFaultLiveAllocations =
        static_cast<uint32_t>(tdr.dred.existing_allocations.size());
    out->DredPageFaultFreedAllocations =
        static_cast<uint32_t>(tdr.dred.recently_freed_allocations.size());
    out->LearnedPixelShadersRecorded = tdr.learned_recorded;
    out->BreadcrumbsRecorded = tdr.recorded;
    out->BreadcrumbRingCount = tdr.recorded < tdr.ring.size() ? tdr.recorded : tdr.ring.size();
    out->Submissions = tdr.submissions;
    out->LastSubmitSequence = tdr.last_submit_sequence;
    if (tdr.recorded != 0) {
        const uint64_t last = (tdr.ring_write + tdr.ring.size() - 1) % tdr.ring.size();
        const CommandBreadcrumbRecord& record = tdr.ring[last];
        out->LastCommandSequence = record.sequence;
        out->LastCommandKind = record.kind;
        out->LastCommandListId = record.command_list_id;
        out->LastPipelineStateHandle = record.pipeline_state_handle;
        out->LastRootSignatureHandle = record.root_signature_handle;
    }
}

}  // namespace

int32_t D3D12XboxGetTdrDiagnostics(uint64_t device_handle,
                                   D3D12XBOX_TDR_DIAGNOSTICS* out_diagnostics) {
    if (!out_diagnostics) return -1;
    *out_diagnostics = D3D12XBOX_TDR_DIAGNOSTICS{};
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) return -2;
    TdrTracker& tdr = it->second->tdr;
#if defined(_WIN32)
    ID3D12Device* native_device = nullptr;
    if (it->second->backend) {
        native_device = static_cast<ID3D12Device*>(it->second->backend->NativeDevice());
    }
    if (native_device) {
        const int32_t reason = static_cast<int32_t>(native_device->GetDeviceRemovedReason());
        out_diagnostics->DeviceRemovedReason = reason;
        out_diagnostics->DeviceRemoved = reason == 0 ? 0u : 1u;
        if (reason != 0) {
            // The host's own state is the authority, so the tracker is brought in
            // line with it before DRED's output is read.
            tdr.MarkRemoved(reason);
            CaptureDredOutput(native_device, tdr);
        }
    }
#else
    {
        std::lock_guard<std::mutex> tracker_lock(tdr.mutex);
        if (tdr.removed != 0) {
            out_diagnostics->DeviceRemoved = 1;
            out_diagnostics->DeviceRemovedReason = tdr.removed_reason;
        }
    }
#endif
    FillTdrCounters(tdr, out_diagnostics);
    return 0;
}

int32_t D3D12XboxGetCommandBreadcrumbs(uint64_t device_handle,
                                       D3D12XBOX_COMMAND_BREADCRUMB* out_breadcrumbs,
                                       uint32_t capacity, uint32_t* out_count) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) return -2;
    TdrTracker& tdr = it->second->tdr;
    std::array<CommandBreadcrumbRecord, D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY> records{};
    const uint32_t count = tdr.Snapshot(records.data(), static_cast<uint32_t>(records.size()));
    if (out_breadcrumbs && capacity != 0) {
        const uint32_t copied = capacity < count ? capacity : count;
        for (uint32_t i = 0; i < copied; ++i) {
            D3D12XBOX_COMMAND_BREADCRUMB& crumb = out_breadcrumbs[i];
            crumb.Sequence = records[i].sequence;
            crumb.Kind = records[i].kind;
            crumb.CommandListId = records[i].command_list_id;
            crumb.PipelineStateHandle = records[i].pipeline_state_handle;
            crumb.RootSignatureHandle = records[i].root_signature_handle;
            crumb.ArgumentCount = records[i].argument_count;
            crumb.Reserved = records[i].reserved;
        }
    }
    if (out_count) *out_count = count;
    return 0;
}

int32_t D3D12XboxFormatTdrDiagnostics(uint64_t device_handle, char* out_text,
                                      uint32_t buffer_size) {
    D3D12XBOX_TDR_DIAGNOSTICS diagnostics{};
    const int32_t diagnostics_status = D3D12XboxGetTdrDiagnostics(device_handle, &diagnostics);
    if (diagnostics_status != 0) return diagnostics_status;
    std::array<D3D12XBOX_COMMAND_BREADCRUMB, D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY> breadcrumbs{};
    uint32_t breadcrumb_count = 0;
    D3D12XboxGetCommandBreadcrumbs(device_handle, breadcrumbs.data(),
                                   static_cast<uint32_t>(breadcrumbs.size()), &breadcrumb_count);
    // F49: the DRED capture goes into the block when there is one, so the text a
    // crash report carries is the same evidence the counters name.
    blackwall::gpu::DredForensics forensics;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_devices.find(device_handle);
        if (it != g_devices.end()) {
            std::lock_guard<std::mutex> tracker_lock(it->second->tdr.mutex);
            forensics = it->second->tdr.dred;
        }
    }
    if (const auto learned = LearnedFallbackTable()) {
        diagnostics.LearnedPixelShaderEntries = learned->Count();
    }
    const std::string text = blackwall::runtime::FormatTdrSnapshot(
        diagnostics, breadcrumbs.data(), breadcrumb_count, &forensics);
    if (out_text && buffer_size != 0) {
        const size_t copied = text.size() < buffer_size - 1u ? text.size() : buffer_size - 1u;
        std::memcpy(out_text, text.data(), copied);
        out_text[copied] = '\0';
    }
    return static_cast<int32_t>(text.size());
}

int32_t D3D12XboxResetTdrDiagnostics(uint64_t device_handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_devices.find(device_handle);
    if (it == g_devices.end()) return -2;
    it->second->tdr.ResetCounters();
    return 0;
}

}  // extern "C"

// Publishes the bindless signature a guest set on this command list, from the
// list's own draw and dispatch paths. The bindings live on the signature, under
// the device that owns it, so they are resolved here rather than kept on the
// list: a table re-bound through the console API between two draws is published
// as it stands at the draw that reads it. Nothing is published when the list was
// never given a bindless signature object, and nothing is published onto a list
// of another host device, whose heaps are not this signature's heaps.
namespace {
#if defined(_WIN32)
static uint32_t ApplyGuestRootBindings(XboxD3D12GraphicsCommandListProxy* obj, bool compute) {
    if (!obj->pc_list) {
        return 0;
    }
    const uint64_t device_handle =
        compute ? obj->bindless_compute_device : obj->bindless_graphics_device;
    const uint64_t rs_handle = compute ? obj->bindless_compute_rs : obj->bindless_graphics_rs;
    if (device_handle == 0u || rs_handle == 0u) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = g_devices.find(device_handle);
    if (dev_it == g_devices.end()) {
        return 0;
    }
    auto& dev = *dev_it->second;
    auto rs_it = dev.root_signatures.find(rs_handle);
    if (rs_it == dev.root_signatures.end()) {
        return 0;
    }
    if (!dev.backend || !obj->pc_device ||
        static_cast<ID3D12Device*>(dev.backend->NativeDevice()) != obj->pc_device) {
        return 0;
    }
    return ApplyRootBindings(dev, *rs_it->second, obj->pc_list, compute);
}
#endif
}  // namespace
