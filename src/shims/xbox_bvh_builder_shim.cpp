#define BLACKWALL_BUILDING_XBOX_BVH 1
#include "blackwall/gpu/d3d12_xs_abi.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "blackwall/gpu/rt_bvh.h"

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
    return 0;
}

int32_t XboxBvhBuildTlas(const uint64_t* blas_handles,
                         uint32_t blas_count,
                         uint64_t* out_tlas_handle) {
    if (!blas_handles || blas_count == 0 || !out_tlas_handle) {
        return -1;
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
        return 0;
    }
    return -2;
}

// ===========================================================================
// Retail MSVC x64 mangled XboxBvhBuilder C++ ABI (12 exports via .def)
// Object layout in XboxBvhBuilder.dll is 24 bytes (3 pointers).
// ===========================================================================
struct XboxBvhObject {
    void* device;
    uint64_t flags;
    uint64_t reserved;
};

struct XboxBuildInputsAbi {
    uint32_t type;    // 0 = TLAS, 1 = BLAS
    uint32_t flags;
    uint32_t num_descs;
    uint32_t descs_layout;
    uint64_t ptr_or_va;
};

struct XboxPrebuildInfoAbi {
    uint64_t result_data_max_size_in_bytes;
    uint64_t scratch_data_size_in_bytes;
    uint64_t update_scratch_data_size_in_bytes;
};

void* BwXboxBvhCtor(XboxBvhObject* self, void* device, bool rehydrate_only) {
    if (self) {
        self->device = device;
        self->flags = rehydrate_only ? 1ull : 0ull;
        self->reserved = 0;
    }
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
    XboxBvhObject* /*self*/,
    const XboxBuildInputsAbi* inputs,
    const void* /*stream_desc*/,
    XboxPrebuildInfoAbi* out_info) {
    if (!out_info) return;
    const uint64_t n = (inputs && inputs->num_descs > 0) ? inputs->num_descs : 1u;
    const uint32_t flags = inputs ? inputs->flags : 0u;
    out_info->result_data_max_size_in_bytes = AlignUp(n * 512ull + 4096ull, 256ull);
    out_info->scratch_data_size_in_bytes = AlignUp(n * 256ull + 4096ull, 256ull);
    out_info->update_scratch_data_size_in_bytes =
        (flags & D3D12XBOX_AS_BUILD_FLAG_ALLOW_UPDATE) ? AlignUp(n * 128ull + 2048ull, 256ull) : 0ull;
}

void BwXboxBvhBuildSingle(
    XboxBvhObject* /*self*/,
    void* /*cmd_list*/,
    const void* /*desc*/,
    uint32_t /*num_postbuild*/,
    const void* /*postbuild*/) {}

void BwXboxBvhBuildBatched2X(
    XboxBvhObject* /*self*/,
    void* /*cmd_list*/,
    uint32_t /*num_descs*/,
    const void* /*descs*/) {}

void BwXboxBvhCopyAs(
    XboxBvhObject* /*self*/,
    void* /*cmd_list*/,
    uint64_t /*dest_va*/,
    uint64_t /*src_va*/,
    uint32_t /*mode*/) {}

int32_t BwXboxBvhRehydrateBatched2X(
    XboxBvhObject* /*self*/,
    void* /*cmd_list*/,
    uint32_t /*num_descs*/,
    const void* /*descs*/,
    const uint64_t* /*src_vas*/) {
    return 0;  // S_OK
}

int32_t BwXboxBvhRehydrateBatchedX(
    XboxBvhObject* /*self*/,
    void* /*cmd_list*/,
    uint32_t /*num_descs*/,
    const void* /*descs*/) {
    return 0;  // S_OK
}

int32_t BwXboxBvhRehydrateX(
    XboxBvhObject* /*self*/,
    void* /*device*/,
    const void* /*desc*/) {
    return 0;  // S_OK
}

int32_t BwXboxBvhValidateRehydrate(
    XboxBvhObject* /*self*/,
    const void* /*desc*/) {
    return 0;  // S_OK
}

void BwXboxBvhCpuValidateResultX(
    XboxBvhObject* /*self*/,
    void* /*cmd_list*/,
    const void* /*desc*/) {}

}  // extern "C"
