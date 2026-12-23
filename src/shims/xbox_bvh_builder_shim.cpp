// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_XBOX_BVH 1
#include "blackwall/gpu/d3d12_xs_abi.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "blackwall/gpu/fence_wait.h"
#include "blackwall/gpu/rt_bvh.h"
#include "blackwall/runtime/low4g_cushion.h"
#include "xbox_bvh_builder_gpu.h"
#include "xbox_bvh_builder_lifetimes.h"
#include "xbox_bvh_builder_rt_cache.h"

namespace bvh_rt = blackwall::bvh::rt;

#if defined(_WIN32)
#  include <d3d12.h>
#  include <dxgi1_6.h>
#endif

namespace {

uint64_t AlignUp(uint64_t v, uint64_t align) {
    return (v + align - 1) & ~(align - 1);
}

struct BlasEntry {
    std::vector<blackwall::RtTriangle> triangles;
    uint32_t build_flags = 0;
    blackwall::BvhAccelerationStructure bvh;
};

struct TlasEntry {
    blackwall::BvhAccelerationStructure bvh;
};

std::mutex g_bvh_mutex;
uint64_t g_next_bvh_handle = 0xB7000001ull;
std::unordered_map<uint64_t, BlasEntry> g_blas_map;
std::unordered_map<uint64_t, std::unique_ptr<TlasEntry>> g_tlas_map;

std::vector<blackwall::RtTriangle> ConvertTriangles(const SCARLETT_BVH_TRIANGLE* tris, uint32_t count) {
    std::vector<blackwall::RtTriangle> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& src = tris[i];
        blackwall::RtTriangle tri{};
        tri.v0 = {src.v0[0], src.v0[1], src.v0[2]};
        tri.v1 = {src.v1[0], src.v1[1], src.v1[2]};
        tri.v2 = {src.v2[0], src.v2[1], src.v2[2]};
        tri.color = {src.color[0], src.color[1], src.color[2]};
        tri.reflectivity = src.reflectivity;
        out.push_back(tri);
    }
    return out;
}

}  // namespace

extern "C" {

int32_t XboxBvhGetPrebuildInfo(uint32_t triangle_count,
                               uint32_t build_flags,
                               D3D12XBOX_RT_AS_PREBUILD_INFO* out_info) {
    if (!out_info || triangle_count == 0) {
        return -1;
    }
    const uint64_t n = triangle_count;
    out_info->ResultDataMaxSizeInBytes = AlignUp(n * 192 + 256, 256);
    out_info->ScratchDataSizeInBytes = AlignUp(n * 128 + 256, 256);
    out_info->UpdateScratchDataSizeInBytes =
        (build_flags & D3D12XBOX_AS_BUILD_FLAG_ALLOW_UPDATE) ? AlignUp(n * 64 + 256, 256) : 0;
    return 0;
}

int32_t XboxBvhBuildBlas(const SCARLETT_BVH_BUILD_DESC* desc, uint64_t* out_blas_handle) {
    if (!desc || !desc->Triangles || desc->TriangleCount == 0 || !out_blas_handle) {
        return -1;
    }
    BlasEntry entry;
    entry.build_flags = desc->BuildFlags;
    entry.triangles = ConvertTriangles(desc->Triangles, desc->TriangleCount);
    auto st = entry.bvh.Build(entry.triangles);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }

    std::lock_guard<std::mutex> lock(g_bvh_mutex);
    const uint64_t handle = g_next_bvh_handle++;
    g_blas_map[handle] = std::move(entry);
    // i751: a bottom level build records a build generation for its handle,
    // which a top level build or a dispatch naming it later consults.
    blackwall::RecordRtBuildGeneration(handle);
    *out_blas_handle = handle;
    return 0;
}

int32_t XboxBvhUpdateBlas(uint64_t blas_handle, const SCARLETT_BVH_BUILD_DESC* desc) {
    if (!desc || !desc->Triangles || desc->TriangleCount == 0) {
        return -1;
    }
    auto new_tris = ConvertTriangles(desc->Triangles, desc->TriangleCount);
    blackwall::BvhAccelerationStructure rebuilt;
    auto st = rebuilt.Build(new_tris);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }

    std::lock_guard<std::mutex> lock(g_bvh_mutex);
    auto it = g_blas_map.find(blas_handle);
    if (it == g_blas_map.end()) {
        return -2;
    }
    it->second.triangles = std::move(new_tris);
    it->second.bvh = std::move(rebuilt);
    blackwall::RecordRtBuildGeneration(blas_handle);
    return 0;
}

int32_t XboxBvhBuildTlas(const uint64_t* blas_handles,
                         uint32_t blas_count,
                         uint64_t* out_tlas_handle) {
    if (!blas_handles || blas_count == 0 || !out_tlas_handle) {
        return -1;
    }
    // i751: with the policy armed, a top level build that names a bottom level
    // nothing has built is dropped: no host build runs and the output handle is
    // cleared to the empty root.
    const blackwall::RtUnbuiltPolicy rt_policy = blackwall::ResolveRtUnbuiltPolicyFromEnvironment();
    if (rt_policy.mode == blackwall::RtUnbuiltPolicyMode::kDrop) {
        for (uint32_t i = 0; i < blas_count; ++i) {
            const uint64_t blas = blas_handles[i];
            const bool unbuilt = blas == 0 || blackwall::RtBuildGeneration(blas) == 0;
            if (unbuilt &&
                blackwall::ConsultRtUnbuiltPolicy(blas, true, rt_policy,
                                                  "XboxBvhBuildTlas")
                    .drop) {
                *out_tlas_handle = 0;
                return 0;
            }
        }
    }

    std::vector<blackwall::RtTriangle> combined;
    {
        std::lock_guard<std::mutex> lock(g_bvh_mutex);
        for (uint32_t i = 0; i < blas_count; ++i) {
            auto it = g_blas_map.find(blas_handles[i]);
            if (it == g_blas_map.end()) {
                return -2;
            }
            combined.insert(combined.end(),
                            it->second.triangles.begin(),
                            it->second.triangles.end());
        }
    }

    auto tlas = std::make_unique<TlasEntry>();
    auto st = tlas->bvh.Build(combined);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }

    std::lock_guard<std::mutex> lock(g_bvh_mutex);
    const uint64_t handle = g_next_bvh_handle++;
    g_tlas_map[handle] = std::move(tlas);
    blackwall::RecordRtBuildGeneration(handle);
    *out_tlas_handle = handle;
    return 0;
}

int32_t XboxBvhGetStats(uint64_t handle, SCARLETT_BVH_STATS* out_stats) {
    if (!out_stats) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_bvh_mutex);
    const blackwall::BvhAccelerationStructure* bvh = nullptr;
    if (auto it = g_tlas_map.find(handle); it != g_tlas_map.end()) {
        bvh = &it->second->bvh;
    } else if (auto bit = g_blas_map.find(handle); bit != g_blas_map.end()) {
        bvh = &bit->second.bvh;
    }
    if (!bvh) {
        return -2;
    }
    const auto bounds = bvh->RootBounds();
    out_stats->NodeCount = bvh->NodeCount();
    out_stats->TriangleCount = bvh->TriangleCount();
    out_stats->BoundsMin[0] = bounds.min.x;
    out_stats->BoundsMin[1] = bounds.min.y;
    out_stats->BoundsMin[2] = bounds.min.z;
    out_stats->BoundsMax[0] = bounds.max.x;
    out_stats->BoundsMax[1] = bounds.max.y;
    out_stats->BoundsMax[2] = bounds.max.z;
    return 0;
}

int32_t XboxBvhTraceSingleRay(uint64_t tlas_handle,
                              const SCARLETT_RAY_DESC* ray,
                              SCARLETT_RAY_HIT* out_hit) {
    if (!ray || !out_hit) {
        return -1;
    }
    std::memset(out_hit, 0, sizeof(*out_hit));
    std::lock_guard<std::mutex> lock(g_bvh_mutex);
    // i751: with the policy armed, a trace naming a structure with no build
    // generation is dropped: the hit stays cleared (a miss on the empty valid
    // root) and no traversal runs.
    const blackwall::RtUnbuiltPolicy rt_policy = blackwall::ResolveRtUnbuiltPolicyFromEnvironment();
    if (rt_policy.mode == blackwall::RtUnbuiltPolicyMode::kDrop &&
        blackwall::ConsultRtUnbuiltPolicy(tlas_handle, false, rt_policy,
                                          "XboxBvhTraceSingleRay")
            .drop) {
        std::memset(out_hit, 0, sizeof(*out_hit));
        return 0;
    }
    auto it = g_tlas_map.find(tlas_handle);
    if (it == g_tlas_map.end()) {
        return -2;
    }

    blackwall::RtRay r{};
    r.origin = {ray->Origin[0], ray->Origin[1], ray->Origin[2]};
    r.direction = {ray->Direction[0], ray->Direction[1], ray->Direction[2]};
    r.t_min = ray->TMin;
    r.t_max = ray->TMax;

    blackwall::RtHit hit{};
    if (it->second->bvh.TraceRay(r, hit, nullptr)) {
        out_hit->Hit = 1;
        out_hit->TriangleIndex = hit.triangle_index;
        out_hit->T = hit.t;
        out_hit->Normal[0] = hit.normal.x;
        out_hit->Normal[1] = hit.normal.y;
        out_hit->Normal[2] = hit.normal.z;
    }
    return 0;
}

int32_t XboxBvhDispatchRays(uint64_t tlas_handle,
                            const SCARLETT_RT_DISPATCH_DESC* desc,
                            const char* optional_ppm_path,
                            uint64_t* out_frame_hash) {
    if (!desc) {
        return -1;
    }

    std::lock_guard<std::mutex> lock(g_bvh_mutex);
    // i751: with the policy armed, a dispatch naming a structure with no build
    // generation is dropped: the frame hash output is cleared, no image file is
    // written and the scene is not rendered.
    const blackwall::RtUnbuiltPolicy rt_policy = blackwall::ResolveRtUnbuiltPolicyFromEnvironment();
    if (rt_policy.mode == blackwall::RtUnbuiltPolicyMode::kDrop &&
        blackwall::ConsultRtUnbuiltPolicy(tlas_handle, false, rt_policy,
                                          "XboxBvhDispatchRays")
            .drop) {
        if (out_frame_hash) {
            *out_frame_hash = 0;
        }
        return 0;
    }
    auto it = g_tlas_map.find(tlas_handle);
    if (it == g_tlas_map.end()) {
        return -2;
    }

    blackwall::RtDispatchParams params{};
    params.width = desc->Width;
    params.height = desc->Height;
    params.camera_pos = {desc->CameraPos[0], desc->CameraPos[1], desc->CameraPos[2]};
    params.camera_look_at = {desc->CameraLookAt[0], desc->CameraLookAt[1], desc->CameraLookAt[2]};
    params.light_pos = {desc->LightPos[0], desc->LightPos[1], desc->LightPos[2]};
    params.max_bounces = desc->MaxBounces;

    blackwall::FrameBufferRgba8 fb;
    auto st = it->second->bvh.RenderScene(params, fb, nullptr);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }
    if (optional_ppm_path && *optional_ppm_path) {
        fb.WritePpm(optional_ppm_path);
    }
    if (out_frame_hash) {
        *out_frame_hash = fb.ComputeFnv1aHash();
    }
    return 0;
}

int32_t XboxBvhDestroy(uint64_t handle) {
    std::lock_guard<std::mutex> lock(g_bvh_mutex);
    if (g_blas_map.erase(handle) > 0 || g_tlas_map.erase(handle) > 0) {
        blackwall::ForgetRtBuildGeneration(handle);
        return 0;
    }
    return -2;
}

}  // extern "C"

// ===========================================================================
// Hardware DXR: the console's acceleration structures, built on the host.
//
// The console's builder takes the geometry in the title's own buffers (at
// the title's virtual addresses) and writes the structures into the title's
// own memory.  The host has neither: the title's memory is not a D3D12
// resource and its addresses are not the host's GPU addresses.  So the
// builder keeps the structures itself (a host resource per guest address),
// copies the geometry into upload buffers of its own - clamping the indices
// to the vertex count and scrubbing the NaNs out of the positions, as the
// console's own `clamp_ib` and `copy_vb` passes do - and remaps the
// addresses in the instance descs of a top-level structure from the
// title's to the host's.
//
// The batched and the single builds, the rehydration of a structure the
// title's own passes wrote, the copies between the guest's memory and the
// host's structures, and the CPU `clamp_ib` / `copy_vb` passes are here.
//
// The two passes have a GPU form as well (`xbox_bvh_builder_gpu.h`, stage D4
// in `docs/AAA_READINESS.md`): a geometry the title keeps in a heap the CPU
// cannot read, which the host may not map, is clamped and scrubbed by compute
// dispatches into DEFAULT-heap copies instead. The shim decides which form a
// geometry needs by asking whether its bytes can be read here at all.
// ===========================================================================

namespace {

// The console's descriptors.  Their layouts are the PC's: the console's
// `D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC` and the PC's have
// the same size (0x30) and the same fields.
struct XbBuildInputs {
    uint32_t kind;          // 0 = TOP_LEVEL, 1 = BOTTOM_LEVEL
    uint32_t flags;
    uint32_t num_descs;
    uint32_t descs_layout;  // 0 = ARRAY, 1 = ARRAY_OF_POINTERS
    uint64_t descs;         // the instances or the geometry descs
};

struct XbBuildDesc {
    uint64_t dest_va;
    XbBuildInputs inputs;
    uint64_t source_va;
    uint64_t scratch_va;
};

struct XbPostbuildDesc {
    uint64_t dest_buffer;
    uint32_t info_type;
    uint32_t pad;
};

struct XbBatchedBuildDesc2 {
    XbBuildDesc desc;
    uint32_t num_postbuild_info_descs;
    uint32_t pad;
    const XbPostbuildDesc* postbuild_info_descs;
    uint64_t stream_desc[2];
};

static_assert(sizeof(XbBuildInputs) == 0x18, "the console's build inputs");
static_assert(sizeof(XbBuildDesc) == 0x30, "the console's build descriptor");
static_assert(sizeof(XbPostbuildDesc) == 0x10, "the console's postbuild descriptor");
static_assert(sizeof(XbBatchedBuildDesc2) == 0x50, "the console's batched descriptor");

#if defined(_WIN32)
// The host device of the D3D12 shim, so the structures the builder builds
// are the ones the title's own shaders reach.
using GetNativeDevice5Fn = ID3D12Device5* (*)(void*);

ID3D12Device5* HostDeviceFromShim(void* xbox_device) {
    HMODULE shim = GetModuleHandleA("d3d12_xs.dll");
    if (!shim) {
        return nullptr;
    }
    auto fn = reinterpret_cast<GetNativeDevice5Fn>(
        GetProcAddress(shim, "BlackwallGetNativeDevice5"));
    return fn ? fn(xbox_device) : nullptr;
}

// The host command list behind the title's: the builds are recorded on the list
// the title's own frame submits, so the GPU sees them in the order the title
// wrote them and the builder never stalls a frame waiting for its own queue.
using GetNativeListFn = ID3D12GraphicsCommandList4* (*)(void*);

ID3D12GraphicsCommandList4* HostCommandListFromShim(void* xbox_list) {
    if (xbox_list == nullptr) {
        return nullptr;
    }
    HMODULE shim = GetModuleHandleA("d3d12_xs.dll");
    if (!shim) {
        return nullptr;
    }
    auto fn = reinterpret_cast<GetNativeListFn>(
        GetProcAddress(shim, "BlackwallGetNativeCommandList"));
    return fn ? fn(xbox_list) : nullptr;
}

// A structure the builder keeps for the title is one generation of
// `bvh_rt::StructureGenerations`: its result buffer is written once, when the
// build or copy is recorded, and never overwritten in place. A rebuild stages
// a fresh generation and the index releases the generation it replaces once
// the gate that retired it passes; the scratch of a build is borrowed from the
// context's pool instead (F67), so no structure keeps one of its own.
// The upload buffer of a geometry, with the bytes the host reads.
struct GeometryUpload {
    ID3D12Resource* vertex = nullptr;
    ID3D12Resource* index = nullptr;
    uint64_t vertex_size = 0;
    uint64_t index_size = 0;
    // The width of the indices in `index`, which is not always the width the
    // title described: the GPU clamp writes four-byte indices for a two-byte
    // source, and the build has to read the buffer in that width.
    DXGI_FORMAT index_format = DXGI_FORMAT_UNKNOWN;
    // How many compute dispatches served the geometry, when the GPU form was
    // the one that served it.
    uint32_t gpu_passes = 0;

    ~GeometryUpload() {
        if (vertex) vertex->Release();
        if (index) index->Release();
    }
};

// A submission on the builder's own queue is waited on with the sliced,
// bounded fence wait (F81), which names a TDR or a hang instead of silently
// proceeding past one. Nothing a title supplies goes through this queue any
// more (see ExecuteOnCallerCommandList); it is what the readback and copy
// operations the builder itself performs are waited on with.

// A buffer of the host's, declared here so the context can configure its
// scratch pool ahead of the definition below.
ID3D12Resource* MakeBuffer(ID3D12Device5* device, uint64_t bytes, D3D12_HEAP_TYPE heap,
                           D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags);

// The transient GPU resources a recording on a caller's list read. The title
// executes that list in its own frame, so the runner cannot know when the queue is
// done with them: each build call's resources are held for a fixed number of
// further calls instead of being released the moment the recording returns.
constexpr size_t kDeferredGenerations = 16;

class DxrContext {
public:
    ~DxrContext() {
        for (auto& generation : deferred_) {
            for (ID3D12Resource* resource : generation) resource->Release();
        }
        deferred_.clear();
        generations_.Reset();
        if (fence_event_) CloseHandle(fence_event_);
        if (fence_) fence_->Release();
        if (list_) list_->Release();
        if (allocator_) allocator_->Release();
        if (queue_) queue_->Release();
        if (own_device_) device_->Release();
    }

    // The host device and the command list the builds go through.
    bool Ensure(void* xbox_device) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (device_) {
            return true;
        }
        ID3D12Device5* device = HostDeviceFromShim(xbox_device);
        if (device) {
            // The reference the shim's query gave us; the context keeps it.
            device_ = device;
            own_device_ = false;
        } else if (auto* pinned = blackwall::bvh::gpu::HostDeviceOverride()) {
            // A process that drives the builder itself pinned the device its own
            // resources live on: a resource of one device cannot be read by a
            // command list of another, so the pinned device wins over one of our own.
            device_ = pinned;
            own_device_ = false;
        } else {
            // The title's own device is the proxy of the D3D12 shim, which is
            // not one the host can use: make one of our own.
            // Issue #526: hold the low-4 GiB cushion before this host device.
            blackwall::runtime::EnsureLow4gCushionBeforeDevice();
            ID3D12Device5* made = nullptr;
            if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device5),
                                         reinterpret_cast<void**>(&made))) ||
                !made) {
                return false;
            }
            device_ = made;
            own_device_ = true;
        }
        D3D12_COMMAND_QUEUE_DESC qdesc{};
        qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device_->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue_))) ||
            FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   IID_PPV_ARGS(&allocator_))) ||
            FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_,
                                               nullptr, __uuidof(ID3D12GraphicsCommandList4),
                                               reinterpret_cast<void**>(&list_))) ||
            FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
            return false;
        }
        fence_event_ = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        if (fence_event_ == nullptr) {
            return false;
        }
        // F67: the pool's buffers are made on the device the structures are
        // built on, and the fence it asks is the one Submit waits on.
        scratch_pool_.Configure(
            [this](bvh_rt::PoolUse use, uint64_t bytes) -> ID3D12Resource* {
                if (use == bvh_rt::PoolUse::kUploadRead) {
                    return MakeBuffer(device_, bytes, D3D12_HEAP_TYPE_UPLOAD,
                                      D3D12_RESOURCE_STATE_GENERIC_READ,
                                      D3D12_RESOURCE_FLAG_NONE);
                }
                return MakeBuffer(device_, bytes, D3D12_HEAP_TYPE_DEFAULT,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            },
            [](ID3D12Resource* resource) {
                if (resource) resource->Release();
            },
            [this]() -> uint64_t { return fence_ ? fence_->GetCompletedValue() : 0; });
        // i405: the structure generations own the result resources they hold
        // and release a replaced generation once the gate that retired it has
        // passed.
        generations_.Configure([](ID3D12Resource* resource) {
            if (resource) resource->Release();
        });
        return true;
    }

    ID3D12Device5* device() const { return device_; }
    ID3D12GraphicsCommandList4* list() const { return list_; }
    bvh_rt::StructureGenerations<ID3D12Resource>& generations() { return generations_; }
    bvh_rt::StaticBlasCache& dedup() { return dedup_; }
    bvh_rt::ScratchPool<ID3D12Resource>& scratch_pool() { return scratch_pool_; }
    // The fence value the last Submit waited for. A lease released after it
    // is fenced: the queue is done with the buffer, and the pool may hand it
    // to the next build at once.
    uint64_t last_fence_value() const { return fence_value_; }
    // The value the queue's fence has reached now.
    uint64_t fence_completed() const {
        return fence_ ? fence_->GetCompletedValue() : 0;
    }

    // Runs the command list and waits for it.
    bool Submit() {
        if (!list_ || FAILED(list_->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = {list_};
        queue_->ExecuteCommandLists(1, lists);
        const uint64_t value = ++fence_value_;
        if (FAILED(queue_->Signal(fence_, value))) {
            return false;
        }
        // A removed device reads the all-ones completed value, which is not
        // completion: the build is not done and must not be handed back.
        const blackwall::gpu::FenceCompletedState completed =
            blackwall::gpu::ClassifyFenceCompletedValue(fence_->GetCompletedValue(), value);
        if (completed == blackwall::gpu::FenceCompletedState::Invalid) {
            return false;
        }
        if (completed == blackwall::gpu::FenceCompletedState::Pending) {
            // F81: sliced and bounded, with the device's removal reason
            // polled every slice. A timeout or a removal fails the build
            // here instead of handing the title an acceleration structure
            // the GPU never finished. The wait owns the completion event's
            // arming, and arms it exactly once.
            const blackwall::gpu::FenceWaitReport report =
                blackwall::gpu::WaitGpuFenceSliced(device_, fence_, value, fence_event_);
            if (report.outcome != blackwall::gpu::FenceWaitOutcome::Signalled) {
                return false;
            }
        }
        allocator_->Reset();
        list_->Reset(allocator_, nullptr);
        return true;
    }

    // The list a build is recorded onto. When the title supplies its own, every
    // command of the build is recorded there and the builder's own queue is never
    // submitted: the title's frame owns the submission, so nothing stalls waiting
    // for a fence this side of the call.
    void ExecuteOnCallerCommandList(ID3D12GraphicsCommandList4* caller_list) {
        std::lock_guard<std::mutex> lock(mutex_);
        caller_list_ = caller_list;
    }

    // The list the recording goes to: the title's when it gave one, the builder's
    // own otherwise.
    ID3D12GraphicsCommandList4* record_list() const { return caller_list_ ? caller_list_ : list_; }

    // Set for the duration of a call that carries the title's own list.
    bool recording_for_caller() const { return caller_list_ != nullptr; }

    // Keeps the resources a caller-list recording read alive for a bounded number
    // of further calls.
    void RetainForCallerList(std::vector<ID3D12Resource*>&& resources) {
        if (resources.empty()) return;
        deferred_.push_back(std::move(resources));
        while (deferred_.size() > kDeferredGenerations) {
            for (ID3D12Resource* resource : deferred_.front()) resource->Release();
            deferred_.pop_front();
        }
    }

private:
    std::mutex mutex_;
    ID3D12Device5* device_ = nullptr;
    bool own_device_ = false;
    ID3D12CommandQueue* queue_ = nullptr;
    ID3D12CommandAllocator* allocator_ = nullptr;
    ID3D12GraphicsCommandList4* list_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    HANDLE fence_event_ = nullptr;
    uint64_t fence_value_ = 0;
    ID3D12GraphicsCommandList4* caller_list_ = nullptr;
    std::deque<std::vector<ID3D12Resource*>> deferred_;
    bvh_rt::StructureGenerations<ID3D12Resource> generations_;
    bvh_rt::StaticBlasCache dedup_;
    bvh_rt::ScratchPool<ID3D12Resource> scratch_pool_;
};

DxrContext& Ctx() {
    // Intentionally leaked process-lifetime singleton: releasing D3D12 COM
    // objects inside DLL_PROCESS_DETACH deadlocks on the Windows loader lock.
    static DxrContext* ctx = new DxrContext();
    return *ctx;
}

// The host's format of a console vertex format.
DXGI_FORMAT HostVertexFormat(uint32_t console_format) {
    switch (console_format) {
        case 1:   // R32G32B32_FLOAT
        case 2:   // R32G32B32A32_FLOAT
        case 5:   // R16G16B16A16_FLOAT
        case 16:  // the title's quant24 positions
            return DXGI_FORMAT_R32G32B32_FLOAT;
        case 15:  // R32G32_FLOAT
            return DXGI_FORMAT_R32G32_FLOAT;
        case 71:  // R10G10B10A2_UNORM
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 87:  // R8G8B8A8_UNORM
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 88:  // R8G8B8A8_UNORM_SRGB
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 91:  // R8G8B8A8_SNORM
            return DXGI_FORMAT_R8G8B8A8_SNORM;
        case 10:  // R16G16B16A16_FLOAT
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:
            return DXGI_FORMAT_R32G32B32_FLOAT;
    }
}

DXGI_FORMAT HostIndexFormat(uint32_t console_format) {
    switch (console_format) {
        case 0: return DXGI_FORMAT_UNKNOWN;
        case 39:
        case 42: return DXGI_FORMAT_R32_UINT;
        case 53:  // the title's meshlet-compressed indices
        case 57: return DXGI_FORMAT_R16_UINT;
        default: return static_cast<DXGI_FORMAT>(console_format);
    }
}

// The bytes a vertex of `format` takes.
uint32_t VertexBytes(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R32G32B32_FLOAT: return 12;
        case DXGI_FORMAT_R32G32_FLOAT: return 8;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return 4;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_SNORM: return 4;
        default: return 12;
    }
}

// The bits of a float, for the magnitude comparison the sanitizers share.
uint32_t Bits(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// Whether the bytes at `addr` may be read.
bool Readable(uint64_t addr, uint64_t len) {
    if (addr == 0 || len == 0) {
        return false;
    }
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &info, sizeof(info)) == 0) {
        return false;
    }
    if (info.State != MEM_COMMIT) {
        return false;
    }
    if ((info.Protect & 0xFF) == PAGE_NOACCESS || (info.Protect & PAGE_GUARD) != 0) {
        return false;
    }
    const uint64_t base = reinterpret_cast<uint64_t>(info.BaseAddress);
    const uint64_t end = base + info.RegionSize;
    return addr + len <= end;
}

// A buffer of the host's for the copies.
ID3D12Resource* MakeBuffer(ID3D12Device5* device, uint64_t bytes, D3D12_HEAP_TYPE heap,
                            D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
    if (bytes == 0) {
        return nullptr;
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    ID3D12Resource* out = nullptr;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                              IID_PPV_ARGS(&out))) ||
        !out) {
        return nullptr;
    }
    return out;
}

// The GPU passes of the console builder's sanitization live in their own
// header; the alias keeps the calls below short.
namespace bvh_gpu = blackwall::bvh::gpu;

// A failure of the GPU side, in the debugger's trace. The console's builder
// ABI answers with a status and nothing else, so the reason a dispatch could
// not be recorded (an HRESULT, a dxil.dll rejection, a geometry no pass can
// serve) has nowhere else to go than here.
void Trace(const char* what, const std::string& why) {
    std::string line = "[XboxBvhBuilder] ";
    line += what;
    line += ": ";
    line += why;
    line += "\n";
    OutputDebugStringA(line.c_str());
}

// The pipelines those passes dispatch, built once for each device the
// structures are built on and reused by every geometry of it. The cache is
// keyed by the device and guarded, because a title may build on more than one
// device and from more than one thread: the root signature, the pipeline
// states and the resources a dispatch commits all belong to the device that
// made them, so a second device must never see the first one's. Intentionally
// leaked like the context above, because releasing D3D12 objects from a DLL's
// detach deadlocks on the Windows loader lock.
bvh_gpu::Sanitizer* SanitizerFor(ID3D12Device5* device) {
    static std::mutex mutex;
    static std::unordered_map<ID3D12Device5*, bvh_gpu::Sanitizer*> sanitizers;
    if (device == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = sanitizers.find(device);
    if (it != sanitizers.end()) {
        return it->second;
    }
    auto* made = new bvh_gpu::Sanitizer(device);
    sanitizers.emplace(device, made);
    return made;
}

// What the sanitization needs to know about a geometry's buffer besides the
// address: whether the title keeps it where only the GPU can read it, and the
// resource's view of it when it does.
bool ResolveGeometry(uint64_t address, uint64_t bytes, bvh_gpu::GeometryEntry* out) {
    return bvh_gpu::Geometry().Find(address, bytes, out);
}

// The index buffer of the geometry, with every index clamped to the vertex
// count (the console's `clamp_ib`): an index past the end would make the
// hardware read past the vertex buffer.
//
// A geometry the CPU can read is clamped here. One the title keeps on the GPU
// is not read by the host at all: the clamp is a dispatch that writes the
// clamped indices into a DEFAULT-heap buffer of its own
// (`bvh_gpu::Sanitizer`), always as four-byte indices, so what the caller gets
// back is described by `out->index_format` and not by the width of the source.
bool ClampIndices(ID3D12Device5* device,
                  ID3D12GraphicsCommandList4* list,
                  const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& tris,
                  uint32_t vertex_count,
                  GeometryUpload* out) {
    const DXGI_FORMAT format = tris.IndexFormat;
    const uint32_t index_bytes =
        (format == DXGI_FORMAT_R32_UINT) ? 4u : (format == DXGI_FORMAT_R16_UINT ? 2u : 0u);
    if (index_bytes == 0 || tris.IndexCount == 0) {
        return true;  // a geometry without indices has nothing to clamp
    }
    const uint64_t bytes = static_cast<uint64_t>(tris.IndexCount) * index_bytes;
    const uint64_t source = tris.IndexBuffer;
    if (!Readable(source, bytes)) {
        bvh_gpu::GeometryEntry entry;
        if (list == nullptr || !ResolveGeometry(source, bytes, &entry)) {
            Trace("clamp_ib", "the index buffer is not readable and no resource is recorded for "
                               "its address");
            return false;
        }
        bvh_gpu::Sanitizer* sanitizer = SanitizerFor(device);
        if (sanitizer == nullptr) {
            Trace("clamp_ib", "no device to dispatch on");
            return false;
        }
        bvh_gpu::PassStats stats;
        std::string why;
        const bvh_gpu::BufferView result = sanitizer->ClampIndices(
            list, entry.view(),
            index_bytes == 2u ? bvh_gpu::IndexWidth::kU16 : bvh_gpu::IndexWidth::kU32,
            tris.IndexCount, vertex_count, &stats, &why);
        if (!result.valid() || !stats.executed) {
            Trace("clamp_ib", why.empty() ? sanitizer->last_error() : why);
            return false;
        }
        out->index = result.resource;
        out->index_size = result.size;
        out->gpu_passes += stats.dispatches;
        // The dispatch writes one dword per index, whatever the source held, so
        // the build has to be told to read the widened buffer as four-byte
        // indices instead of the two-byte ones the title described.
        out->index_format = DXGI_FORMAT_R32_UINT;
        return true;
    }
    std::vector<uint8_t> copy(static_cast<size_t>(bytes));
    std::memcpy(copy.data(), reinterpret_cast<const void*>(source), static_cast<size_t>(bytes));
    const uint32_t limit = vertex_count ? vertex_count - 1u : 0u;
    if (index_bytes == 2u) {
        uint16_t* values = reinterpret_cast<uint16_t*>(copy.data());
        for (uint32_t i = 0; i < tris.IndexCount; ++i) {
            if (values[i] > limit) {
                values[i] = static_cast<uint16_t>(limit);
            }
        }
    } else {
        uint32_t* values = reinterpret_cast<uint32_t*>(copy.data());
        for (uint32_t i = 0; i < tris.IndexCount; ++i) {
            if (values[i] > limit) {
                values[i] = limit;
            }
        }
    }
    out->index = MakeBuffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD,
                             D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
    if (!out->index) {
        return false;
    }
    void* mapped = nullptr;
    if (FAILED(out->index->Map(0, nullptr, &mapped)) || !mapped) {
        return false;
    }
    std::memcpy(mapped, copy.data(), static_cast<size_t>(bytes));
    out->index->Unmap(0, nullptr);
    out->index_size = bytes;
    // The CPU clamp keeps the width the title described.
    out->index_format = format;
    return true;
}

// The vertex buffer of the geometry, with the NaNs and the infinities of the
// positions scrubbed out (the console's `copy_vb`): the hardware rejects a
// structure whose positions are not finite.
//
// As with the indices, a geometry the CPU can read is scrubbed here and one
// the title keeps on the GPU is scrubbed by a dispatch into a DEFAULT-heap
// copy of its own, with nothing mapped on the CPU side.
bool CopyVertices(ID3D12Device5* device,
                  ID3D12GraphicsCommandList4* list,
                  const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& tris,
                  uint32_t vertex_count,
                  GeometryUpload* out) {
    const DXGI_FORMAT format = tris.VertexFormat;
    const uint32_t stride = static_cast<uint32_t>(tris.VertexBuffer.StrideInBytes);
    if (vertex_count == 0 || stride == 0) {
        return true;
    }
    const uint64_t bytes = static_cast<uint64_t>(vertex_count) * stride;
    const uint64_t source = tris.VertexBuffer.StartAddress;
    // Only the float formats carry a position the hardware reads as one.
    const uint32_t position_bytes = VertexBytes(format);
    if (!Readable(source, bytes)) {
        bvh_gpu::GeometryEntry entry;
        if (list == nullptr || !ResolveGeometry(source, bytes, &entry)) {
            Trace("copy_vb", "the vertex buffer is not readable and no resource is recorded for "
                              "its address");
            return false;
        }
        bvh_gpu::Sanitizer* sanitizer = SanitizerFor(device);
        if (sanitizer == nullptr) {
            Trace("copy_vb", "no device to dispatch on");
            return false;
        }
        const uint32_t position_words =
            (position_bytes == 12u || position_bytes == 8u) ? position_bytes / 4u : 0u;
        bvh_gpu::PassStats stats;
        std::string why;
        const bvh_gpu::BufferView result = sanitizer->CopyVertices(
            list, entry.view(), stride, vertex_count, position_words, &stats, &why);
        if (!result.valid() || !stats.executed) {
            Trace("copy_vb", why.empty() ? sanitizer->last_error() : why);
            return false;
        }
        out->vertex = result.resource;
        out->vertex_size = result.size;
        out->gpu_passes += stats.dispatches;
        return true;
    }
    std::vector<uint8_t> copy(static_cast<size_t>(bytes));
    std::memcpy(copy.data(), reinterpret_cast<const void*>(source), static_cast<size_t>(bytes));
    if (position_bytes == 12u || position_bytes == 8u) {
        const uint32_t components = position_bytes / 4u;
        float* values = reinterpret_cast<float*>(copy.data());
        for (uint32_t v = 0; v < vertex_count; ++v) {
            float* position = values + static_cast<size_t>(v) * (stride / 4u);
            for (uint32_t c = 0; c < components; ++c) {
                const float value = position[c];
                // A NaN, an infinity, or a finite magnitude past the console's
                // largest position is not a position. The GPU program uses the
                // same `bvh_gpu::kLargestPositionBits` threshold, so both
                // sanitizers scrub exactly the same components.
                const uint32_t magnitude = Bits(value) & 0x7FFFFFFFu;
                if (magnitude > bvh_gpu::kLargestPositionBits) {
                    position[c] = 0.0f;
                }
            }
        }
    }
    out->vertex = MakeBuffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD,
                              D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
    if (!out->vertex) {
        return false;
    }
    void* mapped = nullptr;
    if (FAILED(out->vertex->Map(0, nullptr, &mapped)) || !mapped) {
        return false;
    }
    std::memcpy(mapped, copy.data(), static_cast<size_t>(bytes));
    out->vertex->Unmap(0, nullptr);
    out->vertex_size = bytes;
    return true;
}

// FNV-1a, the hash the builder's content identity uses.
constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

uint64_t HashBytes(uint64_t hash, const void* data, uint64_t bytes) {
    const auto* first = static_cast<const uint8_t*>(data);
    for (uint64_t i = 0; i < bytes; ++i) {
        hash ^= first[i];
        hash *= kFnvPrime;
    }
    return hash;
}

uint64_t HashValue(uint64_t hash, uint64_t value) {
    return HashBytes(hash, &value, sizeof(value));
}

// The content identity of a static bottom-level build (F67): the console's
// geometry descriptors field by field, plus the bytes of every position,
// index and transform buffer the CPU can read. A geometry the CPU cannot read
// (the GPU passes serve it) or content past the cap leaves `content_known`
// false, and the build is not deduplicated: a hit the host cannot prove could
// skip a rebuild the structure needs. The buffer addresses themselves are not
// hashed - a title that reallocates its static geometry with identical bytes
// still hits; what the bytes are decides, not where they are. The hash is
// read per build, so a static structure rebuilt every frame pays a CPU read
// of its geometry instead of the GPU build, which is the trade F67 makes.
constexpr uint64_t kMaxHashBytes = 256ull * 1024 * 1024;

uint64_t StaticBlasHash(const XbBuildDesc& desc, bool* content_known) {
    uint64_t hash = kFnvOffsetBasis;
    bool known = true;
    uint64_t content_bytes = 0;
    hash = HashValue(hash, desc.inputs.kind);
    hash = HashValue(hash, desc.inputs.flags);
    hash = HashValue(hash, desc.inputs.num_descs);
    const auto* geometries =
        reinterpret_cast<const D3D12_RAYTRACING_GEOMETRY_DESC*>(desc.inputs.descs);
    if (!Readable(desc.inputs.descs, static_cast<uint64_t>(desc.inputs.num_descs) *
                                          sizeof(D3D12_RAYTRACING_GEOMETRY_DESC))) {
        known = false;
    }
    for (uint32_t i = 0; known && i < desc.inputs.num_descs; ++i) {
        const D3D12_RAYTRACING_GEOMETRY_DESC& geometry = geometries[i];
        hash = HashValue(hash, geometry.Type);
        hash = HashValue(hash, geometry.Flags);
        if (geometry.Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
            // A procedural primitive's AABBs live where the host cannot read
            // them, so the content is not known here.
            known = false;
            break;
        }
        const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& triangles = geometry.Triangles;
        hash = HashValue(hash, triangles.VertexFormat);
        hash = HashValue(hash, triangles.IndexFormat);
        hash = HashValue(hash, triangles.VertexCount);
        hash = HashValue(hash, triangles.IndexCount);
        hash = HashValue(hash, triangles.VertexBuffer.StrideInBytes);
        hash = HashValue(hash, triangles.Transform3x4);
        const uint32_t vertex_stride =
            triangles.VertexBuffer.StrideInBytes != 0
                ? static_cast<uint32_t>(triangles.VertexBuffer.StrideInBytes)
                : VertexBytes(HostVertexFormat(triangles.VertexFormat));
        const DXGI_FORMAT host_index_format = HostIndexFormat(triangles.IndexFormat);
        const uint64_t index_bytes =
            host_index_format == DXGI_FORMAT_UNKNOWN
                ? 0
                : static_cast<uint64_t>(triangles.IndexCount) *
                      ((host_index_format == DXGI_FORMAT_R32_UINT) ? 4u : 2u);
        const uint64_t vertex_bytes =
            static_cast<uint64_t>(triangles.VertexCount) * vertex_stride;
        struct ContentRange {
            uint64_t start;
            uint64_t bytes;
        };
        const ContentRange ranges[] = {
            {triangles.VertexBuffer.StartAddress, vertex_bytes},
            {triangles.IndexBuffer, index_bytes},
            // The transform and the index buffer are plain addresses: the
            // transform is the 48 bytes of the console's 3x4 matrix of
            // floats, and the indices are `index_bytes` of them.
            {triangles.Transform3x4, triangles.Transform3x4 != 0 ? 48ull : 0ull},
        };
        for (const ContentRange& range : ranges) {
            if (range.start == 0 || range.bytes == 0) {
                continue;
            }
            if (!Readable(range.start, range.bytes)) {
                known = false;
                break;
            }
            hash = HashBytes(hash, reinterpret_cast<const void*>(range.start), range.bytes);
            content_bytes += range.bytes;
        }
    }
    if (content_bytes > kMaxHashBytes) {
        known = false;
    }
    *content_known = known;
    return hash;
}

// The console's update bits: a build that updates in place, or that a later
// update may build on, is not deduplicated, because its result depends on the
// content the source structure holds.
constexpr uint32_t kConsoleAllowUpdate = 0x1u;
constexpr uint32_t kConsolePerformUpdate = 0x20u;

// Whether this build is one the dedup cache may answer: a static bottom-level
// build, not an update and not the validation rebuild. A rehydrate without a
// source structure is a plain build, and one with a source is an update.
bool Dedupable(const XbBuildDesc& desc, bool rehydrate, bool allow_dedup) {
    return allow_dedup && desc.inputs.kind == 1 &&
           (desc.inputs.flags & (kConsoleAllowUpdate | kConsolePerformUpdate)) == 0u &&
           !(rehydrate && desc.source_va != 0);
}

// Gives a recording's scratch leases back to the pool. A recording the
// builder submitted and waited on releases its buffers fenced: the fence says
// the queue is done, and the next build borrows them at once. A recording on
// the caller's list is released unfenced, and the pool's generation bound
// decides when its buffers are handed out again.
void ReleaseLeases(DxrContext& ctx,
                   std::vector<bvh_rt::ScratchLease<ID3D12Resource>>* leases, bool fenced,
                   uint64_t fence_value) {
    for (bvh_rt::ScratchLease<ID3D12Resource>& lease : *leases) {
        ctx.scratch_pool().Release(lease, fenced, fence_value);
    }
    leases->clear();
}

// The host's build flags of the console's.
D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS HostBuildFlags(uint32_t flags) {
    // The PC's bits: ALLOW_UPDATE 0x1, ALLOW_COMPACTION 0x2, PREFER_FAST_TRACE
    // 0x4, PREFER_FAST_BUILD 0x8, MINIMIZE_MEMORY 0x10, PERFORM_UPDATE 0x20.
    uint32_t f = flags & 0x3Fu;
    // The console's ALLOW_COMPACTION is 0x10 (its own numbering).
    if ((flags & 0x10u) != 0u) {
        f |= static_cast<uint32_t>(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION);
    }
    // D3D12 forbids both PREFER_FAST_TRACE and PREFER_FAST_BUILD together.
    if ((f & 0x4u) != 0u && (f & 0x8u) != 0u) {
        f &= ~0x8u;
    }
    return static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS>(f);
}

// Records one structure of the title's on the context's command list. It does
// not submit: a batch of builds shares one submission, and the single entries
// submit right behind the one structure they recorded.
//
// The buffers the recorded commands read (the uploaded geometry of a geometry
// the CPU could read, the instances of a top level) are pushed onto `keep_alive`
// instead of being released here: a command list that has not been submitted yet
// still reads them, and releasing one before the queue is done with it is what
// makes the device remove itself. The caller releases them once the submission
// it made has completed.
bool RecordOne(DxrContext& ctx, const XbBuildDesc& desc, bool rehydrate,
               std::vector<ID3D12Resource*>* keep_alive,
               std::vector<bvh_rt::ScratchLease<ID3D12Resource>>* leases, bool allow_dedup,
               bool* deduped) {
    ID3D12Device5* device = ctx.device();
    if (!device) {
        return false;
    }
    const bool is_tlas = (desc.inputs.kind == 0);
    if (is_tlas && desc.inputs.descs_layout != 0) {
        // The instances by pointer: the remap reads them in a row, and a
        // pointer read as an instance would be a garbage transform.
        return false;
    }
    if (deduped) *deduped = false;
    uint64_t content_hash = 0;
    bool content_known = false;
    if (Dedupable(desc, rehydrate, allow_dedup)) {
        content_hash = StaticBlasHash(desc, &content_known);
    }
    if (content_known) {
        // F67: a static bottom-level build the builder has already recorded
        // with byte-identical geometry is not recorded again. The structure
        // the address holds is the answer a rebuild would produce again, so
        // the recording, the geometry copies and the scratch all cost
        // nothing but the hash.
        bvh_rt::StructureGenerations<ID3D12Resource>::Generation existing;
        const bool reusable = ctx.generations().FindLive(desc.dest_va, &existing) &&
                              existing.result != nullptr && existing.built;
        const auto probe = ctx.dedup().Look(desc.dest_va, content_hash);
        if (probe == bvh_rt::StaticBlasCache::Look::kHit && reusable) {
            if (deduped) *deduped = true;
            return true;
        }
        if (probe == bvh_rt::StaticBlasCache::Look::kHit && !reusable) {
            // A hit with no structure behind it cannot be answered: the
            // stale entry is dropped and the build runs.
            ctx.dedup().Forget(desc.dest_va);
        }
    }
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type = is_tlas ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL
                          : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags = HostBuildFlags(desc.inputs.flags);
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

    GeometryUpload upload;
    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
    std::vector<uint8_t> instances;
    ID3D12Resource* instance_buffer = nullptr;

    if (is_tlas) {
        // The instances of the title, with the addresses of the structures
        // remapped from the title's to the host's.
        const uint64_t count = desc.inputs.num_descs;
        const uint64_t bytes = count * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
        if (count == 0 || !Readable(desc.inputs.descs, bytes)) {
            return false;
        }
        instances.resize(static_cast<size_t>(bytes));
        std::memcpy(instances.data(), reinterpret_cast<const void*>(desc.inputs.descs),
                    static_cast<size_t>(bytes));
        auto* values = reinterpret_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(instances.data());
        // i751: with the policy armed, an instance naming a structure no build
        // generation was recorded for is dropped and counted here, before the
        // host is handed a top level over an empty bottom level.
        const blackwall::RtUnbuiltPolicy rt_policy =
            blackwall::ResolveRtUnbuiltPolicyFromEnvironment();
        for (uint64_t i = 0; i < count; ++i) {
            const uint64_t guest = values[i].AccelerationStructure;
            // The newest generation of the instance's structure, including one
            // a batch earlier in this recording staged: a top level built after
            // a bottom level in the same batch has to point at its new address.
            bvh_rt::StructureGenerations<ID3D12Resource>::Generation target;
            const bool present =
                ctx.generations().Find(guest, &target) && target.result != nullptr;
            // A generation staged earlier in this batch (not published yet) is
            // a structure the batch built: its build generation is recorded
            // when the batch answers, after this loop, so the shared record
            // still reads 0 for it here. A published generation with a zero
            // record (an evicted entry) still reads as unbuilt and is dropped.
            const bool staged_here = present && !target.published;
            if (rt_policy.mode == blackwall::RtUnbuiltPolicyMode::kDrop &&
                blackwall::RtBuildGeneration(guest) == 0 && !staged_here) {
                if (blackwall::ConsultRtUnbuiltPolicy(guest, true, rt_policy,
                                                      "XboxBvhBuilder::Build")
                        .drop) {
                    return false;
                }
            }
            if (!present) {
                return false;
            }
            values[i].AccelerationStructure = target.result->GetGPUVirtualAddress();
        }
        instance_buffer = MakeBuffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD,
                                     D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
        if (!instance_buffer) {
            return false;
        }
        void* mapped = nullptr;
        if (FAILED(instance_buffer->Map(0, nullptr, &mapped)) || !mapped) {
            instance_buffer->Release();
            return false;
        }
        std::memcpy(mapped, instances.data(), static_cast<size_t>(bytes));
        instance_buffer->Unmap(0, nullptr);
        inputs.NumDescs = static_cast<UINT>(count);
        inputs.InstanceDescs = instance_buffer->GetGPUVirtualAddress();
    } else {
        // The geometry descs of the title: a rehydration's are the host's
        // own (`D3D12_RAYTRACING_GEOMETRY_DESC`), a build's the console's.
        const uint64_t count = desc.inputs.num_descs;
        if (count == 0) {
            return false;
        }
        geometries.resize(static_cast<size_t>(count));
        std::memcpy(geometries.data(), reinterpret_cast<const void*>(desc.inputs.descs),
                    static_cast<size_t>(count) * sizeof(D3D12_RAYTRACING_GEOMETRY_DESC));
        for (size_t i = 0; i < geometries.size(); ++i) {
            D3D12_RAYTRACING_GEOMETRY_DESC& geometry = geometries[i];
            if (geometry.Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
                continue;  // the host's procedural primitives are the title's own
            }
            D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC tris = geometry.Triangles;
            tris.VertexFormat = HostVertexFormat(static_cast<uint32_t>(tris.VertexFormat));
            tris.IndexFormat = HostIndexFormat(static_cast<uint32_t>(tris.IndexFormat));
            const uint32_t vertex_count =
                tris.IndexFormat == DXGI_FORMAT_UNKNOWN ? tris.VertexCount : 0u;
            // The vertex count of an indexed geometry is the largest index
            // plus one, which the clamped buffer holds.
            uint32_t count_vertices = vertex_count;
            if (tris.IndexFormat != DXGI_FORMAT_UNKNOWN && tris.IndexCount > 0) {
                const uint32_t index_bytes =
                    (tris.IndexFormat == DXGI_FORMAT_R32_UINT) ? 4u : 2u;
                const uint64_t bytes = static_cast<uint64_t>(tris.IndexCount) * index_bytes;
                if (!Readable(tris.IndexBuffer, bytes)) {
                    // An index buffer the host cannot read is one the title
                    // keeps on the GPU, so the largest index cannot be found
                    // here. The vertex count the geometry was recorded with is
                    // what the clamp holds its indices to. A geometry recorded
                    // without one is refused: clamping to a vertex count nobody
                    // recorded would rewrite every index into a degenerate
                    // list, and leaving the indices alone would build a
                    // structure over the title's unsanitized ones.
                    bvh_gpu::GeometryEntry entry;
                    if (!ResolveGeometry(tris.IndexBuffer, bytes, &entry)) {
                        const std::string why =
                            "the index buffer of a GPU-resident geometry is not recorded";
                        Trace("build", why);
                        bvh_gpu::RecordGeometry(0u, 0u, 0u, why);
                        return false;
                    }
                    if (entry.vertex_count == 0u) {
                        const std::string why =
                            "the GPU-resident geometry's vertex count is unknown, so its indices "
                            "cannot be clamped";
                        Trace("build", why);
                        bvh_gpu::RecordGeometry(0u, 0u, 0u, why);
                        return false;
                    }
                    count_vertices = entry.vertex_count;
                } else {
                    uint32_t largest = 0;
                    for (uint32_t k = 0; k < tris.IndexCount; ++k) {
                        uint32_t value = 0;
                        if (index_bytes == 4u) {
                            value = reinterpret_cast<const uint32_t*>(
                                reinterpret_cast<const void*>(tris.IndexBuffer))[k];
                        } else {
                            value = reinterpret_cast<const uint16_t*>(
                                reinterpret_cast<const void*>(tris.IndexBuffer))[k];
                        }
                        if (value > largest) {
                            largest = value;
                        }
                    }
                    // The host's geometry description carries no base vertex
                    // location, so the clamped buffer holds the indices as
                    // they are.
                    count_vertices = largest + 1u;
                }
            }
            // The geometry is copied and clamped on the command list the build
            // is recorded on, so a geometry the CPU cannot read is served by
            // the dispatches and a geometry it can read by the passes here.
            // The decode goes on the recording list itself: on the title's list
            // a dispatch recorded anywhere else would never be submitted with
            // the build that reads its output.
            ID3D12GraphicsCommandList4* decode_list = ctx.record_list();
            if (!CopyVertices(device, decode_list, tris, count_vertices, &upload)) {
                bvh_gpu::RecordGeometry(0u, count_vertices, upload.gpu_passes, "copy_vb failed");
                return false;
            }
            if (!ClampIndices(device, decode_list, tris, count_vertices, &upload)) {
                bvh_gpu::RecordGeometry(0u, count_vertices, upload.gpu_passes, "clamp_ib failed");
                return false;
            }
            if (upload.vertex) {
                tris.VertexBuffer.StartAddress = upload.vertex->GetGPUVirtualAddress();
                keep_alive->push_back(upload.vertex);
                upload.vertex = nullptr;
            }
            if (upload.index) {
                tris.IndexBuffer = upload.index->GetGPUVirtualAddress();
                // The buffer the clamp wrote is not always the width the title
                // described: a two-byte source comes back as four-byte indices,
                // and the build reads the structure from that width.
                if (upload.index_format != DXGI_FORMAT_UNKNOWN) {
                    tris.IndexFormat = upload.index_format;
                }
                keep_alive->push_back(upload.index);
                upload.index = nullptr;
            }
            geometry.Triangles = tris;
            bvh_gpu::RecordGeometry(static_cast<uint32_t>(tris.IndexFormat), count_vertices,
                                    upload.gpu_passes, std::string());
        }
        inputs.NumDescs = static_cast<UINT>(geometries.size());
        inputs.pGeometryDescs = geometries.data();
    }

    // The size of the structure and the scratch it needs.
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
    device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
    if (prebuild.ResultDataMaxSizeInBytes == 0) {
        if (instance_buffer) instance_buffer->Release();
        return false;
    }

    const uint64_t result_size = (prebuild.ResultDataMaxSizeInBytes + 255ull) & ~255ull;
    const uint64_t scratch_size = (prebuild.ScratchDataSizeInBytes + 255ull) & ~255ull;
    // i405: the build targets a fresh generation, never the published result
    // of the same address. One already published can still be read by GPU work
    // recorded before this build, so writing it in place would be a
    // use-after-free; the new generation is staged and published only after
    // its gate passes.
    ID3D12Resource* result = MakeBuffer(
        device, result_size, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!result) {
        if (instance_buffer) instance_buffer->Release();
        return false;
    }
    // The scratch is borrowed from the pool (F67): a build takes a buffer big
    // enough for the prebuild's answer instead of the structure keeping one
    // of its own, and the lease goes back once the submission has been
    // waited on, or after the caller-list bound when the title submits.
    bvh_rt::ScratchLease<ID3D12Resource> scratch =
        ctx.scratch_pool().Acquire(bvh_rt::PoolUse::kBuildScratch, scratch_size);
    if (scratch.resource == nullptr) {
        result->Release();
        if (instance_buffer) instance_buffer->Release();
        return false;
    }
    leases->push_back(scratch);

    ID3D12GraphicsCommandList4* record_list = ctx.record_list();
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
    build.DestAccelerationStructureData = result->GetGPUVirtualAddress();
    build.Inputs = inputs;
    build.ScratchAccelerationStructureData = scratch.resource->GetGPUVirtualAddress();
    if (rehydrate && desc.source_va != 0) {
        build.SourceAccelerationStructureData = desc.source_va;
    }
    record_list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
    // The build wrote the structure through a UAV: the scoped UAV barrier that
    // ends the phase is recorded from the lifetime layer's plan.
    {
        const bvh_rt::BarrierPlan barrier_plan =
            bvh_rt::PlanBarriers(bvh_rt::BarrierPhase::kAccelerationBuild);
        ID3D12Resource* const barrier_targets[static_cast<size_t>(
            bvh_rt::BarrierTarget::kCount)] = {nullptr, nullptr, result, nullptr};
        std::string barrier_error;
        if (!bvh_gpu::EmitPlannedBarriers(record_list, barrier_plan, true, barrier_targets,
                                          static_cast<size_t>(bvh_rt::BarrierTarget::kCount),
                                          &barrier_error)) {
            Trace("build", barrier_error);
            result->Release();
            if (instance_buffer) instance_buffer->Release();
            return false;
        }
    }
    // The generation owns the resource from here; the shim does not release
    // it. It is published once the submission's gate passes.
    ctx.generations().Stage(desc.dest_va, result, result_size,
                            ctx.recording_for_caller());
    if (instance_buffer) {
        keep_alive->push_back(instance_buffer);
    }
    // The build was recorded, so the diagnostics count it, and the cache
    // follows the structure: a build the cache hashed is stored, and one it
    // cannot vouch for (an update, a TLAS, geometry the CPU cannot read, a
    // validation rebuild) erases whatever the address held, so no hit can
    // ever rest on content the host did not just build from known bytes.
    bvh_rt::RecordRtDiagnostics({.blas_builds_recorded = 1});
    if (Dedupable(desc, rehydrate, allow_dedup) && content_known) {
        ctx.dedup().Store(desc.dest_va, content_hash);
    } else if (!is_tlas) {
        ctx.dedup().Forget(desc.dest_va);
    }
    return true;
}

// Records one structure of the title's.
//
// On the title's own command list the build is only recorded: the title submits
// that list in its frame, so there is nothing here to submit and nothing to wait
// for, and the buffers the recording read are held for a bounded number of calls
// instead of being released under a queue that has not run yet. Only a build the
// builder records on its own list (`caller_list == nullptr`, the shape the
// readback paths use) still submits and waits.
bool BuildOne(DxrContext& ctx, const XbBuildDesc& desc, bool rehydrate, bool allow_dedup) {
    ctx.scratch_pool().BeginCall();
    ctx.generations().BeginCall();
    std::vector<ID3D12Resource*> keep_alive;
    std::vector<bvh_rt::ScratchLease<ID3D12Resource>> leases;
    bool deduped = false;
    if (!RecordOne(ctx, desc, rehydrate, &keep_alive, &leases, allow_dedup, &deduped)) {
        // Nothing of this recording is published; a staged generation it left
        // behind is dropped and the published one stays live.
        ctx.generations().AbandonStaged();
        for (ID3D12Resource* resource : keep_alive) resource->Release();
        ReleaseLeases(ctx, &leases, false, 0);
        return false;
    }
    const bool for_caller = ctx.recording_for_caller();
    if (deduped) {
        // Nothing was recorded, so there is nothing to submit and nothing to
        // keep: the structure the address holds is the answer.
        for (ID3D12Resource* resource : keep_alive) resource->Release();
        ReleaseLeases(ctx, &leases, false, 0);
        blackwall::RecordRtBuildGeneration(desc.dest_va);
        return true;
    }
    const bool ok = for_caller ? true : ctx.Submit();
    if (ok) {
        // i751: one build generation for the structure address the build wrote.
        blackwall::RecordRtBuildGeneration(desc.dest_va);
    }
    if (for_caller) {
        // The title's frame submits the list; the builder never sees its fence,
        // so the whole recording publishes now and the generations it replaces
        // are held for the bounded caller-list retention.
        ctx.generations().PublishDeferred();
        ctx.RetainForCallerList(std::move(keep_alive));
        ReleaseLeases(ctx, &leases, false, 0);
    } else {
        // The queue is done with the buffers the recording read.
        for (ID3D12Resource* resource : keep_alive) {
            resource->Release();
        }
        // The submission was waited on, so its fence has signalled: the
        // generation is published with that fence and the one it replaces is
        // released, or the failed submission's staged generation is dropped.
        if (ok) {
            ctx.generations().PublishFenced(ctx.last_fence_value(), ctx.fence_completed());
        } else {
            ctx.generations().AbandonStaged();
        }
        // The scratch leases go back fenced and the next build borrows them
        // at once.
        ReleaseLeases(ctx, &leases, true, ctx.last_fence_value());
    }
    return ok;
}

// Records a whole batch of structures and submits them once.
//
// The console's builder hands a title's whole batch to one command list before
// it is submitted to the queue, and that is what a batched build is: the
// geometry dispatches of every structure and the structure builds themselves
// all land on one list, and the queue sees a single submission. A per-structure
// submission (`BuildOne`) is kept for the single entry points, where there is
// only one structure to record.
//
// A structure that cannot be recorded (geometry the CPU cannot read and no
// resource recorded for it, an instance list by pointer, a size the device
// reports as zero) is skipped and does not fail the rest of the batch, which is
// what the console's builder does with a batch that holds one bad entry.
bool BuildBatched(DxrContext& ctx, const XbBuildDesc* descs, uint32_t count, bool rehydrate,
                  bool allow_dedup) {
    if (descs == nullptr || count == 0) {
        return false;
    }
    ctx.scratch_pool().BeginCall();
    ctx.generations().BeginCall();
    std::vector<uint64_t> recorded;
    std::vector<uint64_t> answered;
    std::vector<ID3D12Resource*> keep_alive;
    std::vector<bvh_rt::ScratchLease<ID3D12Resource>> leases;
    uint32_t deduped_count = 0;
    recorded.reserve(count);
    answered.reserve(count);
    keep_alive.reserve(static_cast<size_t>(count) * 4u);
    for (uint32_t i = 0; i < count; ++i) {
        bool deduped = false;
        if (RecordOne(ctx, descs[i], rehydrate, &keep_alive, &leases, allow_dedup, &deduped)) {
            answered.push_back(descs[i].dest_va);
            if (deduped) {
                ++deduped_count;
            } else {
                recorded.push_back(descs[i].dest_va);
            }
        }
    }
    if (recorded.empty()) {
        ctx.generations().AbandonStaged();
        for (ID3D12Resource* resource : keep_alive) {
            resource->Release();
        }
        ReleaseLeases(ctx, &leases, false, 0);
        // A batch of nothing but cache hits was answered: nothing needed
        // recording, and that is a success, not a failure.
        for (const uint64_t dest_va : answered) {
            blackwall::RecordRtBuildGeneration(dest_va);
        }
        return deduped_count > 0;
    }
    const bool for_caller = ctx.recording_for_caller();
    const bool ok = for_caller ? true : ctx.Submit();
    if (for_caller) {
        // One publication for the whole batch: every staged generation becomes
        // live together and every one it replaces is held for the deferred
        // retention.
        ctx.generations().PublishDeferred();
        ctx.RetainForCallerList(std::move(keep_alive));
        ReleaseLeases(ctx, &leases, false, 0);
    } else {
        for (ID3D12Resource* resource : keep_alive) {
            resource->Release();
        }
        // Batched build publication: the batch's one submission has been waited
        // on, so its fence publishes every staged generation in one pass.
        if (ok) {
            ctx.generations().PublishFenced(ctx.last_fence_value(), ctx.fence_completed());
        } else {
            ctx.generations().AbandonStaged();
        }
        ReleaseLeases(ctx, &leases, true, ctx.last_fence_value());
    }
    if (ok) {
        // i751: one build generation for every structure address the batch
        // answered (a build the submission failed left unrecorded).
        for (const uint64_t dest_va : answered) {
            blackwall::RecordRtBuildGeneration(dest_va);
        }
    }
    return ok;
}

// Reads `bytes` of a DEFAULT-heap buffer that holds UAV work back to the host.
std::vector<uint8_t> ReadBack(DxrContext& ctx, ID3D12Resource* source, uint64_t bytes);

// The bytes a serialized structure takes, as the device reports it through the
// SERIALIZATION postbuild info. A structure that was not built has no size.
bool SerializedSize(DxrContext& ctx, ID3D12Resource* result, uint64_t* out_size) {
    ID3D12Device5* device = ctx.device();
    if (device == nullptr || result == nullptr || out_size == nullptr) {
        return false;
    }
    const uint64_t info_bytes =
        sizeof(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION_DESC);
    ID3D12Resource* info = MakeBuffer(device, (info_bytes + 255ull) & ~255ull,
                                       D3D12_HEAP_TYPE_DEFAULT,
                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (info == nullptr) {
        return false;
    }
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC desc{};
    desc.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION;
    desc.DestBuffer = info->GetGPUVirtualAddress();
    const UINT64 structure = result->GetGPUVirtualAddress();
    ctx.list()->EmitRaytracingAccelerationStructurePostbuildInfo(&desc, 1, &structure);
    const bool submitted = ctx.Submit();
    std::vector<uint8_t> bytes;
    uint64_t size = 0;
    if (submitted) {
        // The info was written as a UAV, so it is transitioned to a copy source
        // before it is read back.
        bytes = ReadBack(ctx, info, info_bytes);
        if (bytes.size() >= sizeof(size)) {
            std::memcpy(&size, bytes.data(), sizeof(size));
        }
    }
    info->Release();
    if (size == 0) {
        return false;
    }
    *out_size = size;
    return true;
}

// Reads `bytes` of a DEFAULT-heap buffer back to the host. The buffer is left in
// COPY_SOURCE, which is the state a readback leaves it in.
std::vector<uint8_t> ReadBack(DxrContext& ctx, ID3D12Resource* source, uint64_t bytes) {
    std::vector<uint8_t> out;
    ID3D12Device5* device = ctx.device();
    if (device == nullptr || source == nullptr || bytes == 0) {
        return out;
    }
    ID3D12Resource* readback =
        MakeBuffer(device, bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_FLAG_NONE);
    if (readback == nullptr) {
        return out;
    }
    D3D12_RESOURCE_BARRIER to_source{};
    to_source.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_source.Transition.pResource = source;
    to_source.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_source.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_source.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ctx.list()->ResourceBarrier(1, &to_source);
    ctx.list()->CopyBufferRegion(readback, 0, source, 0, bytes);
    if (ctx.Submit()) {
        void* mapped = nullptr;
        const D3D12_RANGE read_range{0, static_cast<SIZE_T>(bytes)};
        if (SUCCEEDED(readback->Map(0, &read_range, &mapped)) && mapped != nullptr) {
            const auto* first = static_cast<const uint8_t*>(mapped);
            out.assign(first, first + bytes);
            const D3D12_RANGE written{0, 0};
            readback->Unmap(0, &written);
        }
    }
    readback->Release();
    return out;
}

// Serializes a built structure into the caller's memory. The bytes are the
// console's serialized structure, which is what `SerializeRaytracingAccelerationStructureX`
// writes and `RehydrateRaytracingAccelerationStructureFromBlobX` reads back: the
// round trip a title takes over a save, and the one a rehydration is.
bool SerializeStructure(DxrContext& ctx, uint64_t guest_va, void* blob, uint64_t blob_size,
                        uint64_t* out_size) {
    ID3D12Device5* device = ctx.device();
    if (device == nullptr || out_size == nullptr) {
        return false;
    }
    bvh_rt::StructureGenerations<ID3D12Resource>::Generation live;
    if (!ctx.generations().FindLive(guest_va, &live) || live.result == nullptr ||
        !live.built) {
        return false;
    }
    uint64_t serialized_bytes = 0;
    if (!SerializedSize(ctx, live.result, &serialized_bytes)) {
        return false;
    }
    *out_size = serialized_bytes;
    if (blob == nullptr || blob_size < serialized_bytes) {
        // The size alone is an answer: a caller asks for it before it has a
        // buffer big enough to hold the bytes.
        return true;
    }
    // The serialized form is written as a UAV, into a buffer of the size the
    // structure itself takes.
    ID3D12Resource* serial = MakeBuffer(device, live.result_size, D3D12_HEAP_TYPE_DEFAULT,
                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (serial == nullptr) {
        return false;
    }
    ctx.list()->CopyRaytracingAccelerationStructure(
        serial->GetGPUVirtualAddress(), live.result->GetGPUVirtualAddress(),
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE);
    {
        const bvh_rt::BarrierPlan barrier_plan =
            bvh_rt::PlanBarriers(bvh_rt::BarrierPhase::kAccelerationSerialize);
        ID3D12Resource* const barrier_targets[static_cast<size_t>(
            bvh_rt::BarrierTarget::kCount)] = {nullptr, nullptr, nullptr, serial};
        std::string barrier_error;
        if (!bvh_gpu::EmitPlannedBarriers(ctx.list(), barrier_plan, true, barrier_targets,
                                          static_cast<size_t>(bvh_rt::BarrierTarget::kCount),
                                          &barrier_error)) {
            Trace("serialize", barrier_error);
            serial->Release();
            return false;
        }
    }
    const std::vector<uint8_t> bytes = ReadBack(ctx, serial, serialized_bytes);
    serial->Release();
    if (bytes.size() != serialized_bytes) {
        return false;
    }
    std::memcpy(blob, bytes.data(), static_cast<size_t>(serialized_bytes));
    return true;
}

// Rehydrates a structure from serialized bytes, which are uploaded and turned
// back into a structure with the device's own DESERIALIZE copy: the structure
// the bytes were written from answers again, without the geometry being built a
// second time.
bool RehydrateFromBlob(DxrContext& ctx, uint64_t guest_va, const void* blob, uint64_t blob_size,
                       uint64_t result_bytes) {
    ID3D12Device5* device = ctx.device();
    if (device == nullptr || blob == nullptr || blob_size == 0 || result_bytes == 0) {
        return false;
    }
    ctx.scratch_pool().BeginCall();
    ctx.generations().BeginCall();
    // F67: the same bytes rehydrated into a structure the builder already
    // holds built are skipped - the deserialize copy would produce the
    // content the structure has already. A different blob invalidates the
    // entry: the rebuild below stores the new content's hash when it lands.
    const uint64_t content_hash = HashBytes(kFnvOffsetBasis, blob, blob_size);
    bvh_rt::StructureGenerations<ID3D12Resource>::Generation existing;
    const bool reusable = ctx.generations().FindLive(guest_va, &existing) &&
                          existing.result != nullptr && existing.built;
    if (ctx.dedup().Look(guest_va, content_hash) == bvh_rt::StaticBlasCache::Look::kHit &&
        reusable) {
        return true;
    }
    bvh_rt::ScratchLease<ID3D12Resource> upload =
        ctx.scratch_pool().Acquire(bvh_rt::PoolUse::kUploadRead, blob_size);
    if (upload.resource == nullptr) {
        return false;
    }
    void* mapped = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(blob_size)};
    if (FAILED(upload.resource->Map(0, &read_range, &mapped)) || mapped == nullptr) {
        ctx.scratch_pool().Release(upload, false, 0);
        return false;
    }
    std::memcpy(mapped, blob, static_cast<size_t>(blob_size));
    const D3D12_RANGE not_written{0, 0};
    upload.resource->Unmap(0, &not_written);

    // i405: the deserialize writes a fresh generation, not the published
    // result the address already holds.
    const uint64_t size = (result_bytes + 255ull) & ~255ull;
    ID3D12Resource* result = MakeBuffer(
        device, size, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (result == nullptr) {
        ctx.scratch_pool().Release(upload, false, 0);
        return false;
    }
    ctx.list()->CopyRaytracingAccelerationStructure(
        result->GetGPUVirtualAddress(), upload.resource->GetGPUVirtualAddress(),
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_DESERIALIZE);
    {
        const bvh_rt::BarrierPlan barrier_plan =
            bvh_rt::PlanBarriers(bvh_rt::BarrierPhase::kAccelerationDeserialize);
        ID3D12Resource* const barrier_targets[static_cast<size_t>(
            bvh_rt::BarrierTarget::kCount)] = {nullptr, nullptr, result, nullptr};
        std::string barrier_error;
        if (!bvh_gpu::EmitPlannedBarriers(ctx.list(), barrier_plan, true, barrier_targets,
                                          static_cast<size_t>(bvh_rt::BarrierTarget::kCount),
                                          &barrier_error)) {
            Trace("rehydrate", barrier_error);
            result->Release();
            ctx.scratch_pool().Release(upload, false, 0);
            return false;
        }
    }
    ctx.generations().Stage(guest_va, result, size, false);
    const bool ok = ctx.Submit();
    if (ok) {
        ctx.generations().PublishFenced(ctx.last_fence_value(), ctx.fence_completed());
    } else {
        ctx.generations().AbandonStaged();
    }
    // The submission was waited on, so the upload buffer goes back fenced.
    ctx.scratch_pool().Release(upload, true, ctx.last_fence_value());
    if (ok) {
        bvh_rt::RecordRtDiagnostics({.blas_builds_recorded = 1});
        ctx.dedup().Store(guest_va, content_hash);
    } else {
        ctx.dedup().Forget(guest_va);
    }
    return ok;
}

// Drops a structure the builder kept for the title: the resources go with it,
// which is what the console's builder does when a title frees an address.
bool DiscardStructure(DxrContext& ctx, uint64_t guest_va) {
    // The generation is retired, not released under a queue that may still be
    // reading it: an own-queue build is released once its fence has passed,
    // a caller-list one after the deferred bound.
    if (!ctx.generations().Discard(guest_va, ctx.fence_completed())) {
        return false;
    }
    // The structure and its content are gone, so no cache entry of the
    // address survives the discard, and i751 forgets its build generation.
    ctx.dedup().Forget(guest_va);
    blackwall::ForgetRtBuildGeneration(guest_va);
    return true;
}

// The prebuild answer of the console's inputs.
bool PrebuildInfo(DxrContext& ctx, const XbBuildInputs& inputs_in, uint64_t* result_size,
                  uint64_t* scratch_size, uint64_t* update_scratch_size) {
    ID3D12Device5* device = ctx.device();
    if (!device) {
        return false;
    }
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type = (inputs_in.kind == 0)
                      ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL
                      : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags = HostBuildFlags(inputs_in.flags);
    inputs.NumDescs = inputs_in.num_descs;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.pGeometryDescs = reinterpret_cast<const D3D12_RAYTRACING_GEOMETRY_DESC*>(
        inputs_in.descs);
    if (inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL &&
        inputs.NumDescs > 0 && inputs.pGeometryDescs == nullptr) {
        const uint64_t per_desc = 4096ull;
        *result_size = (std::max)(4096ull, static_cast<uint64_t>(inputs.NumDescs) * per_desc);
        *scratch_size = (std::max)(4096ull, static_cast<uint64_t>(inputs.NumDescs) * per_desc);
        *update_scratch_size =
            (std::max)(2048ull, (static_cast<uint64_t>(inputs.NumDescs) * per_desc) / 2ull);
        return true;
    }
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
    device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
    *result_size = info.ResultDataMaxSizeInBytes;
    *scratch_size = info.ScratchDataSizeInBytes;
    *update_scratch_size = info.UpdateScratchDataSizeInBytes;
    return true;
}

}  // namespace

#endif  // _WIN32

extern "C" {
// ===========================================================================
// Retail MSVC x64 mangled XboxBvhBuilder C++ ABI (12 exports via .def)
// Object layout in XboxBvhBuilder.dll is 24 bytes (3 pointers).
// ===========================================================================
struct XboxBvhObject {
    void* device;
    uint64_t flags;
    uint64_t reserved;
};

struct XboxPrebuildInfoAbi {
    uint64_t result_data_max_size_in_bytes;
    uint64_t scratch_data_size_in_bytes;
    uint64_t update_scratch_data_size_in_bytes;
};

// Installs the title's own command list for the duration of one build call, so
// every build entry point that carries one records onto it. A null or unknown
// list leaves the builder's own list in place.
class CallerCommandListScope {
public:
    explicit CallerCommandListScope(void* guest_list)
#if defined(_WIN32)
        : list_(HostCommandListFromShim(guest_list)) {
        if (list_) Ctx().ExecuteOnCallerCommandList(list_);
    }
    ~CallerCommandListScope() {
        if (list_) Ctx().ExecuteOnCallerCommandList(nullptr);
        if (list_) list_->Release();
    }
    bool active() const { return list_ != nullptr; }

private:
    ID3D12GraphicsCommandList4* list_ = nullptr;
#else
        : list_(nullptr) {
        (void)guest_list;
    }
    ~CallerCommandListScope() = default;
    bool active() const { return false; }

private:
    void* list_ = nullptr;
#endif
};

void* BwXboxBvhCtor(XboxBvhObject* self, void* device, bool rehydrate_only) {
    if (self) {
        self->device = device;
        self->flags = rehydrate_only ? 1ull : 0ull;
        self->reserved = 0;
    }
#if defined(_WIN32)
    // The host device of the D3D12 shim, so the structures the builder
    // builds are the ones the title's shaders reach.
    Ctx().Ensure(device);
#endif
    return self;
}

void BwXboxBvhDtor(XboxBvhObject* self) {
    if (self) {
        std::memset(self, 0, sizeof(*self));
    }
}

void BwXboxBvhSet64BitMortonCodes(XboxBvhObject* self, bool enable) {
    if (self) {
        if (enable) {
            self->flags |= 2ull;
        } else {
            self->flags &= ~2ull;
        }
    }
}

void BwXboxBvhGetPrebuildInfoMangled(
    XboxBvhObject* self,
    const XbBuildInputs* inputs,
    const void* /*stream_desc*/,
    XboxPrebuildInfoAbi* out_info) {
    if (!out_info) return;
    out_info->result_data_max_size_in_bytes = 0;
    out_info->scratch_data_size_in_bytes = 0;
    out_info->update_scratch_data_size_in_bytes = 0;
#if defined(_WIN32)
    if (!self || !inputs) {
        return;
    }
    if (!Ctx().Ensure(self->device)) {
        return;
    }
    uint64_t result = 0;
    uint64_t scratch = 0;
    uint64_t update = 0;
    if (!PrebuildInfo(Ctx(), *inputs, &result, &scratch, &update)) {
        return;
    }
    out_info->result_data_max_size_in_bytes = result;
    out_info->scratch_data_size_in_bytes = scratch;
    out_info->update_scratch_data_size_in_bytes = update;
#else
    (void)self;
    (void)inputs;
#endif
}

void BwXboxBvhBuildSingle(
    XboxBvhObject* self,
    void* cmd_list,
    const void* desc,
    uint32_t /*num_postbuild*/,
    const void* /*postbuild*/) {
#if defined(_WIN32)
    if (!self || !desc) {
        return;
    }
    if (!Ctx().Ensure(self->device)) {
        return;
    }
    CallerCommandListScope caller_list(cmd_list);
    BuildOne(Ctx(), *reinterpret_cast<const XbBuildDesc*>(desc), false, true);
#else
    (void)self;
    (void)cmd_list;
    (void)desc;
#endif
}

void BwXboxBvhBuildBatched2X(
    XboxBvhObject* self,
    void* cmd_list,
    uint32_t num_descs,
    const void* descs) {
#if defined(_WIN32)
    if (!self || !descs || num_descs == 0) {
        return;
    }
    if (!Ctx().Ensure(self->device)) {
        return;
    }
    CallerCommandListScope caller_list(cmd_list);
    const auto* list = reinterpret_cast<const XbBatchedBuildDesc2*>(descs);
    // The batch is recorded on one command list and submitted once, so a title
    // that hands its whole frame's batch over pays for one submission and not
    // one per structure.
    std::vector<XbBuildDesc> batch;
    batch.reserve(num_descs);
    for (uint32_t i = 0; i < num_descs; ++i) {
        const XbBatchedBuildDesc2& entry = list[i];
        // A top level of instances by pointer is not built: the remap
        // reads the instances in a row, and a pointer read as an instance
        // would be a garbage transform.
        if (entry.desc.inputs.kind == 0 && entry.desc.inputs.descs_layout != 0) {
            continue;
        }
        batch.push_back(entry.desc);
    }
    if (batch.empty()) {
        return;
    }
    BuildBatched(Ctx(), batch.data(), static_cast<uint32_t>(batch.size()), false, true);
#else
    (void)self;
    (void)num_descs;
    (void)descs;
#endif
}

void BwXboxBvhBuildBatchedX(
    XboxBvhObject* self,
    void* cmd_list,
    uint32_t num_descs,
    const void* descs) {
#if defined(_WIN32)
    if (!self || !descs || num_descs == 0) {
        return;
    }
    if (!Ctx().Ensure(self->device)) {
        return;
    }
    CallerCommandListScope caller_list(cmd_list);
    // The descriptors are the host's own (a `D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC`
    // has the console's layout), and the whole batch is one submission.
    BuildBatched(Ctx(), reinterpret_cast<const XbBuildDesc*>(descs), num_descs, false, true);
#else
    (void)self;
    (void)num_descs;
    (void)descs;
#endif
}

int32_t BwXboxBvhSerializeX(
    XboxBvhObject* self,
    uint64_t structure_va,
    void* blob,
    uint64_t blob_size,
    uint64_t* out_size) {
    if (structure_va == 0 || !out_size) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    *out_size = 0;
#if defined(_WIN32)
    if (!self) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    if (!Ctx().Ensure(self->device)) {
        return static_cast<int32_t>(0x80004005u);  // E_FAIL
    }
    // A null buffer, or one smaller than the structure serializes to, asks for
    // the size and writes nothing.
    if (!SerializeStructure(Ctx(), structure_va, blob, blob_size, out_size)) {
        return static_cast<int32_t>(0x80004005u);  // E_FAIL
    }
#else
    (void)self;
    (void)blob;
    (void)blob_size;
#endif
    return 0;  // S_OK
}

int32_t BwXboxBvhRehydrateFromBlobX(
    XboxBvhObject* self,
    uint64_t dest_va,
    const void* blob,
    uint64_t blob_size,
    uint64_t result_bytes) {
    if (dest_va == 0 || blob == nullptr || blob_size == 0 || result_bytes == 0) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
#if defined(_WIN32)
    if (!self) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    if (!Ctx().Ensure(self->device)) {
        return static_cast<int32_t>(0x80004005u);  // E_FAIL
    }
    if (!RehydrateFromBlob(Ctx(), dest_va, blob, blob_size, result_bytes)) {
        return static_cast<int32_t>(0x80004005u);  // E_FAIL
    }
#else
    (void)self;
#endif
    return 0;  // S_OK
}

int32_t BwXboxBvhDiscardX(
    XboxBvhObject* self,
    uint64_t structure_va) {
    if (structure_va == 0) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
#if defined(_WIN32)
    if (!self) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    if (!Ctx().Ensure(self->device)) {
        return static_cast<int32_t>(0x80004005u);  // E_FAIL
    }
    if (!DiscardStructure(Ctx(), structure_va)) {
        // The address names no structure this builder kept.
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
#else
    (void)self;
#endif
    return 0;  // S_OK
}

void BwXboxBvhCopyAs(
    XboxBvhObject* self,
    void* cmd_list,
    uint64_t dest_va,
    uint64_t src_va,
    uint32_t mode) {
#if defined(_WIN32)
    if (!self || dest_va == 0 || src_va == 0) {
        return;
    }
    // Only a clone and a compaction are done by a copy; a verification
    // changes nothing.
    if (mode > 1u) {
        return;
    }
    if (!Ctx().Ensure(self->device)) {
        return;
    }
    // i751: with the policy armed, a copy whose source has no build generation
    // is dropped rather than handed the host driver as an empty source.
    const blackwall::RtUnbuiltPolicy rt_policy = blackwall::ResolveRtUnbuiltPolicyFromEnvironment();
    if (rt_policy.mode == blackwall::RtUnbuiltPolicyMode::kDrop &&
        blackwall::ConsultRtUnbuiltPolicy(src_va, true, rt_policy, "XboxBvhBuilder::Copy")
            .drop) {
        return;
    }
    DxrContext& ctx = Ctx();
    auto& generations = ctx.generations();
    generations.BeginCall();
    bvh_rt::StructureGenerations<ID3D12Resource>::Generation dst;
    bvh_rt::StructureGenerations<ID3D12Resource>::Generation src;
    if (!generations.FindLive(dest_va, &dst) || !generations.FindLive(src_va, &src) ||
        dst.result == nullptr || src.result == nullptr) {
        return;
    }
    // i405: the copy writes a fresh generation of the destination address, so
    // the generation it replaces stays intact for any GPU work that reads it.
    const uint64_t size = src.result_size > dst.result_size ? src.result_size : dst.result_size;
    ID3D12Resource* result = MakeBuffer(
        ctx.device(), size, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (result == nullptr) {
        return;
    }
    CallerCommandListScope caller_list(cmd_list);
    ID3D12GraphicsCommandList4* list = ctx.record_list();
    list->CopyRaytracingAccelerationStructure(
        result->GetGPUVirtualAddress(), src.result->GetGPUVirtualAddress(),
        static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE>(mode));
    // The copy wrote the destination through a UAV: the scoped UAV barrier on
    // that destination ends the phase. The old copy path recorded none.
    {
        const bvh_rt::BarrierPlan barrier_plan =
            bvh_rt::PlanBarriers(bvh_rt::BarrierPhase::kAccelerationCopy);
        ID3D12Resource* const barrier_targets[static_cast<size_t>(
            bvh_rt::BarrierTarget::kCount)] = {nullptr, nullptr, result, nullptr};
        std::string barrier_error;
        if (!bvh_gpu::EmitPlannedBarriers(list, barrier_plan, true, barrier_targets,
                                          static_cast<size_t>(bvh_rt::BarrierTarget::kCount),
                                          &barrier_error)) {
            Trace("copy", barrier_error);
            result->Release();
            return;
        }
    }
    generations.Stage(dest_va, result, size, caller_list.active());
    // The copy replaced the destination's content, which no cache entry of
    // the address vouches for any more.
    ctx.dedup().Forget(dest_va);
    if (caller_list.active()) {
        generations.PublishDeferred();
        blackwall::RecordRtBuildGeneration(dest_va);
    } else {
        const bool ok = ctx.Submit();
        if (ok) {
            generations.PublishFenced(ctx.last_fence_value(), ctx.fence_completed());
            blackwall::RecordRtBuildGeneration(dest_va);
        } else {
            generations.AbandonStaged();
        }
    }
#else
    (void)self;
    (void)cmd_list;
    (void)dest_va;
    (void)src_va;
    (void)mode;
#endif
}

int32_t BwXboxBvhRehydrateBatched2X(
    XboxBvhObject* self,
    void* cmd_list,
    uint32_t num_descs,
    const void* descs,
    const uint64_t* /*src_vas*/) {
    if (!self || (num_descs > 0 && !descs)) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    if (num_descs == 0) {
        return 0;  // S_OK
    }
#if defined(_WIN32)
    if (!Ctx().Ensure(self->device)) {
        return static_cast<int32_t>(0x80004005u);  // E_FAIL
    }
    const auto* list = reinterpret_cast<const XbBuildDesc*>(descs);
    // The whole batch of rehydrations is recorded once, on the title's list when
    // it supplied one and on the builder's own otherwise.
    CallerCommandListScope caller_list(cmd_list);
    BuildBatched(Ctx(), list, num_descs, true, true);
#else
    (void)cmd_list;
    (void)num_descs;
    (void)descs;
#endif
    return 0;  // S_OK
}

int32_t BwXboxBvhRehydrateBatchedX(
    XboxBvhObject* self,
    void* cmd_list,
    uint32_t num_descs,
    const void* descs) {
    return BwXboxBvhRehydrateBatched2X(self, cmd_list, num_descs, descs, nullptr);
}

int32_t BwXboxBvhRehydrateX(
    XboxBvhObject* self,
    void* device,
    const void* desc) {
    if (!desc) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    // The rehydration's own device: the builder takes the one of the title.
    XboxBvhObject local{};
    local.device = device ? device : (self ? self->device : nullptr);
#if defined(_WIN32)
    if (!Ctx().Ensure(local.device)) {
        return static_cast<int32_t>(0x80004005u);  // E_FAIL
    }
    BuildOne(Ctx(), *reinterpret_cast<const XbBuildDesc*>(desc), true, true);
#else
    (void)local;
#endif
    return 0;  // S_OK
}

int32_t BwXboxBvhValidateRehydrate(
    XboxBvhObject* /*self*/,
    const void* desc) {
    if (!desc) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    const auto& build = *reinterpret_cast<const XbBuildDesc*>(desc);
    // A rehydration needs its geometry: a bottom level without any is
    // nothing to rebuild.
    if (build.inputs.kind == 1 && build.inputs.num_descs == 0) {
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    if (build.inputs.kind == 0 && build.inputs.descs_layout != 0) {
        // The instances by pointer are not read in a row, so they cannot be
        // remapped.
        return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    }
    return 0;  // S_OK
}

void BwXboxBvhCpuValidateResultX(
    XboxBvhObject* self,
    void* cmd_list,
    const void* desc) {
#if defined(_WIN32)
    if (!self || !desc) {
        return;
    }
    if (!Ctx().Ensure(self->device)) {
        return;
    }
    CallerCommandListScope caller_list(cmd_list);
    // The structure is built again and the host checks it: a structure the
    // hardware rejects is caught here and not by the title's own use. The
    // dedup cache stays out of the way - this path exists to rebuild.
    BuildOne(Ctx(), *reinterpret_cast<const XbBuildDesc*>(desc), false, false);
#else
    (void)self;
    (void)desc;
#endif
}

}  // extern "C"
