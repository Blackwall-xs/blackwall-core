// Blackwall - experimental Xbox Series X|S (Scarlett / Gen 9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F67: the static BLAS rehydrate deduplication and the scratch buffer pooling
// of the hardware DXR builder.
//
// The cache and the pool are logic first (`src/shims/xbox_bvh_builder_rt_cache.h`),
// so the first half of this test drives them with fakes and no device at all:
// a cache hit answers a repeated hash, a changed hash invalidates, a pool
// buffer comes back only after the fence passes the value it was released at
// or the caller-list generation bound, a bigger request is served by a bigger
// buffer or a bigger idle one, and the idle trim destroys only what a new
// build could already be handed.
//
// The second half drives the shim's own build entry against a live device,
// where it has DXR (skipped, not failed, on a device without it, the way D4's
// round trip is): an identical static build is answered from the cache and
// records nothing, a geometry change invalidates the entry and rebuilds, an
// update build is never deduplicated, and the scratch a rebuild borrows is
// the buffer the previous build gave back to the pool.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "xbox_bvh_builder_rt_cache.h"

namespace bvh_rt = blackwall::bvh::rt;

namespace {

struct FakeResource {
    uint64_t id = 0;
    uint64_t bytes = 0;
};

// The pool's creation, destruction and fence, all fakes: the factory hands
// out counted objects, the destroyer counts what was given back, and the
// fence reads a value the test moves.
struct PoolHarness {
    bvh_rt::ScratchPool<FakeResource> pool;
    std::vector<FakeResource*> created;
    std::vector<uint64_t> destroyed;
    uint64_t next_id = 1;
    uint64_t completed_fence = 0;

    PoolHarness() {
        pool.Configure(
            [this](bvh_rt::PoolUse, uint64_t bytes) {
                FakeResource* resource = new FakeResource{next_id++, bytes};
                created.push_back(resource);
                return resource;
            },
            [this](FakeResource* resource) {
                if (resource == nullptr) return;
                destroyed.push_back(resource->id);
                delete resource;
            },
            [this]() { return completed_fence; });
    }

    size_t Alive() const { return created.size() - destroyed.size(); }
};

void RunCacheChecks() {
    bvh_rt::ResetRtDiagnostics();
    bvh_rt::StaticBlasCache cache;
    SX_REQUIRE(cache.Look(0x1000, 7) == bvh_rt::StaticBlasCache::Look::kMiss);
    cache.Store(0x1000, 7);
    SX_REQUIRE(cache.Look(0x1000, 7) == bvh_rt::StaticBlasCache::Look::kHit);
    SX_REQUIRE(cache.Look(0x1000, 8) == bvh_rt::StaticBlasCache::Look::kInvalidated);
    cache.Forget(0x1000);
    SX_REQUIRE(cache.Look(0x1000, 7) == bvh_rt::StaticBlasCache::Look::kMiss);
    const bvh_rt::RtDiagnostics diagnostics = bvh_rt::RtDiagnosticsSnapshot();
    SX_REQUIRE(diagnostics.blas_dedup_misses == 2);
    SX_REQUIRE(diagnostics.blas_dedup_hits == 1);
    SX_REQUIRE(diagnostics.blas_dedup_invalidations == 1);
    std::printf("[test_dxr_rt_cache] cache: hit, invalidated on change, forgotten\n");
}

void RunPoolChecks() {
    // A fenced release is handed out again as soon as the fence passes the
    // value it was released at, and not before.
    {
        bvh_rt::ResetRtDiagnostics();
        PoolHarness harness;
        harness.pool.BeginCall();
        const auto first = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 1024);
        SX_REQUIRE(first.resource != nullptr);
        SX_REQUIRE(first.bytes == 1024);
        // A second build of the same size while the first lease is still out:
        // the pool cannot hand the busy buffer again, so it creates another.
        const auto second = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 1024);
        SX_REQUIRE(second.resource != first.resource);
        bvh_rt::RtDiagnostics diagnostics = bvh_rt::RtDiagnosticsSnapshot();
        SX_REQUIRE(diagnostics.scratch_pool_creates == 2);
        SX_REQUIRE(diagnostics.scratch_pool_acquires == 2);
        SX_REQUIRE(diagnostics.scratch_pool_high_water == 2);
        harness.pool.Release(first, true, 5);
        harness.completed_fence = 4;  // the fence is still behind the release
        const auto third = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 1024);
        SX_REQUIRE(third.resource != first.resource);
        SX_REQUIRE(third.resource != second.resource);
        harness.pool.Release(third, true, 6);
        harness.completed_fence = 6;
        const auto fourth = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 1024);
        SX_REQUIRE(fourth.resource == first.resource ||
                   fourth.resource == second.resource);
        harness.pool.Release(fourth, true, 6);
        diagnostics = bvh_rt::RtDiagnosticsSnapshot();
        SX_REQUIRE(diagnostics.scratch_pool_creates == 3);
        SX_REQUIRE(diagnostics.scratch_pool_acquires == 4);
        SX_REQUIRE(diagnostics.scratch_pool_reuses == 1);
        SX_REQUIRE(diagnostics.scratch_pool_high_water == 2);
        SX_REQUIRE(harness.Alive() == 3);
        std::printf("[test_dxr_rt_cache] pool: fenced reuse behind the fence refused, "
                    "after it served\n");
    }
    // An unfenced release - a caller-list recording's - is not handed out
    // again before the generation bound, however ready the fence looks.
    {
        PoolHarness harness;
        harness.completed_fence = 1ull << 60;  // everything fenced would pass
        harness.pool.BeginCall();
        const auto first = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 512);
        harness.pool.Release(first, false, 0);
        const auto second = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 512);
        SX_REQUIRE(second.resource != first.resource);
        harness.pool.Release(second, false, 0);
        for (uint64_t i = 0; i < bvh_rt::kDeferredGenerations; ++i) {
            harness.pool.BeginCall();
        }
        const auto third = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 512);
        SX_REQUIRE(third.resource == first.resource || third.resource == second.resource);
        harness.pool.Release(third, false, 0);
        std::printf("[test_dxr_rt_cache] pool: a caller-list buffer waits out the "
                    "generations\n");
    }
    // A smaller request is served by the bigger idle buffer; a bigger one
    // than anything idle gets a buffer of its own.
    {
        PoolHarness harness;
        harness.completed_fence = 100;
        harness.pool.BeginCall();
        const auto big = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 4096);
        harness.pool.Release(big, true, 100);
        const auto small = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 1024);
        SX_REQUIRE(small.resource == big.resource);
        SX_REQUIRE(small.bytes == 4096);
        harness.pool.Release(small, true, 100);
        const auto huge = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 8192);
        SX_REQUIRE(huge.resource != big.resource);
        SX_REQUIRE(huge.bytes == 8192);
        harness.pool.Release(huge, true, 100);
        std::printf("[test_dxr_rt_cache] pool: sizes fit into what is idle\n");
    }
    // A use does not borrow another use's buffer: the scratch of a build and
    // an upload the host writes are made in different heaps and states.
    {
        PoolHarness harness;
        harness.completed_fence = 100;
        harness.pool.BeginCall();
        const auto scratch = harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 1024);
        harness.pool.Release(scratch, true, 100);
        const auto upload = harness.pool.Acquire(bvh_rt::PoolUse::kUploadRead, 1024);
        SX_REQUIRE(upload.resource != scratch.resource);
        harness.pool.Release(upload, true, 100);
        std::printf("[test_dxr_rt_cache] pool: uses do not share buffers\n");
    }
    // The idle trim keeps at most the cap, and destroys only what a new build
    // could already be handed.
    {
        bvh_rt::ResetRtDiagnostics();
        PoolHarness harness;
        harness.completed_fence = 100;
        for (uint32_t i = 0; i < 12; ++i) {
            harness.pool.BeginCall();
            const auto lease =
                harness.pool.Acquire(bvh_rt::PoolUse::kBuildScratch, 256ull * (i + 1));
            SX_REQUIRE(lease.resource != nullptr);
            harness.pool.Release(lease, true, 100);
        }
        SX_REQUIRE(harness.created.size() == 12);
        SX_REQUIRE(harness.destroyed.size() == 12 - bvh_rt::kMaxIdleBuffers);
        SX_REQUIRE(harness.Alive() == bvh_rt::kMaxIdleBuffers);
        const bvh_rt::RtDiagnostics diagnostics = bvh_rt::RtDiagnosticsSnapshot();
        SX_REQUIRE(diagnostics.scratch_pool_creates == 12);
        SX_REQUIRE(diagnostics.scratch_pool_high_water == 1);
        std::printf("[test_dxr_rt_cache] pool: the idle trim holds the cap\n");
    }
}

}  // namespace

#if defined(_WIN32)

#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>

#include "xbox_bvh_builder_gpu.h"

namespace bvh_gpu = blackwall::bvh::gpu;

// The console builder's single-structure entry, defined in the shim this test
// builds in.
extern "C" void BwXboxBvhBuildSingle(void* self, void* cmd_list, const void* desc,
                                     uint32_t num_postbuild, const void* postbuild);

namespace {

// The console's build descriptor and builder object: the layouts the shim
// declares (0x30 and 0x18 bytes).
struct ShimBuildInputs {
    uint32_t kind;  // 0 = TOP_LEVEL, 1 = BOTTOM_LEVEL
    uint32_t flags;
    uint32_t num_descs;
    uint32_t descs_layout;
    uint64_t descs;
};
struct ShimBuildDesc {
    uint64_t dest_va;
    ShimBuildInputs inputs;
    uint64_t source_va;
    uint64_t scratch_va;
};
struct ShimObject {
    void* device;
    uint64_t flags;
    uint64_t reserved;
};
static_assert(sizeof(ShimBuildInputs) == 0x18, "the console's build inputs");
static_assert(sizeof(ShimBuildDesc) == 0x30, "the console's build descriptor");
static_assert(sizeof(ShimObject) == 0x18, "the console's builder object");

constexpr uint32_t kConsoleFormatR32G32B32Float = 1u;

bool Removed(ID3D12Device5* device) {
    return FAILED(device->GetDeviceRemovedReason());
}

// A device, hardware or WARP. The software adapter is how this runs on a host
// without a DXR device and in a CI image: BLACKWALL_DXR_WARP=1 picks it.
ID3D12Device5* CreateDevice(bool warp) {
    IUnknown* adapter = nullptr;
    IDXGIFactory4* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory != nullptr) {
        IDXGIAdapter1* found = nullptr;
        if (warp) {
            factory->EnumWarpAdapter(IID_PPV_ARGS(&found));
        } else if (FAILED(factory->EnumAdapters1(0, &found))) {
            found = nullptr;
        }
        adapter = found;
    }
    ID3D12Device5* device = nullptr;
    const HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0,
                                         __uuidof(ID3D12Device5),
                                         reinterpret_cast<void**>(&device));
    if (adapter != nullptr) {
        adapter->Release();
    }
    if (factory != nullptr) {
        factory->Release();
    }
    return SUCCEEDED(hr) ? device : nullptr;
}

// The shim path of F67, where the device has DXR: the same static build is
// answered from the cache, a geometry change rebuilds, an update build never
// deduplicates, and the scratch of a rebuild is the buffer the last build
// gave back.
void RunShimDedupChecks(ID3D12Device5* device) {
    bvh_gpu::HostDeviceOverride() = device;

    // The geometry is bytes the CPU can read (the heap), so the hash knows
    // the content and the dedup cache may answer for it.
    struct Vertex {
        float x, y, z;
    };
    std::vector<Vertex> vertices = {{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}};

    D3D12_RAYTRACING_GEOMETRY_DESC geometry_desc{};
    geometry_desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geometry_desc.Triangles.VertexFormat =
        static_cast<DXGI_FORMAT>(kConsoleFormatR32G32B32Float);
    geometry_desc.Triangles.VertexCount = static_cast<UINT>(vertices.size());
    geometry_desc.Triangles.IndexFormat = DXGI_FORMAT_UNKNOWN;
    geometry_desc.Triangles.VertexBuffer.StartAddress =
        reinterpret_cast<uint64_t>(vertices.data());
    geometry_desc.Triangles.VertexBuffer.StrideInBytes = sizeof(Vertex);

    ShimBuildDesc build{};
    build.dest_va = 0x5F670000ull;
    build.inputs.kind = 1u;  // BOTTOM_LEVEL
    build.inputs.flags = 0u;
    build.inputs.num_descs = 1u;
    build.inputs.descs_layout = 0u;  // ARRAY
    build.inputs.descs = reinterpret_cast<uint64_t>(&geometry_desc);

    ShimObject self{};
    self.device = device;

    bvh_rt::ResetRtDiagnostics();

    // 1. The first build: recorded, and its scratch created.
    BwXboxBvhBuildSingle(&self, nullptr, &build, 0u, nullptr);
    SX_REQUIRE(!Removed(device));
    const bvh_rt::RtDiagnostics after_first = bvh_rt::RtDiagnosticsSnapshot();
    SX_REQUIRE(after_first.blas_builds_recorded == 1);
    SX_REQUIRE(after_first.blas_dedup_misses == 1);
    SX_REQUIRE(after_first.blas_dedup_hits == 0);
    SX_REQUIRE(after_first.scratch_pool_creates == 1);
    SX_REQUIRE(after_first.scratch_pool_acquires == 1);
    SX_REQUIRE(after_first.scratch_pool_high_water == 1);

    // 2. The same static build again: answered from the cache. Nothing is
    //    recorded and nothing is borrowed.
    BwXboxBvhBuildSingle(&self, nullptr, &build, 0u, nullptr);
    SX_REQUIRE(!Removed(device));
    const bvh_rt::RtDiagnostics after_hit = bvh_rt::RtDiagnosticsSnapshot();
    SX_REQUIRE(after_hit.blas_dedup_hits == 1);
    SX_REQUIRE(after_hit.blas_builds_recorded == 1);
    SX_REQUIRE(after_hit.scratch_pool_acquires == 1);

    // 3. The geometry changes: the entry is invalidated and the rebuild runs,
    //    borrowing the scratch the first build gave back instead of creating
    //    another buffer.
    vertices[2].y = 2.0f;
    BwXboxBvhBuildSingle(&self, nullptr, &build, 0u, nullptr);
    SX_REQUIRE(!Removed(device));
    const bvh_rt::RtDiagnostics after_change = bvh_rt::RtDiagnosticsSnapshot();
    SX_REQUIRE(after_change.blas_dedup_invalidations == 1);
    SX_REQUIRE(after_change.blas_builds_recorded == 2);
    SX_REQUIRE(after_change.scratch_pool_creates == 1);
    SX_REQUIRE(after_change.scratch_pool_reuses == 1);

    // 4. A build that may be updated later is never deduplicated, even with
    //    byte-identical geometry, and it erases the entry the address held.
    build.inputs.flags = 0x1u;  // the console's ALLOW_UPDATE
    BwXboxBvhBuildSingle(&self, nullptr, &build, 0u, nullptr);
    SX_REQUIRE(!Removed(device));
    const bvh_rt::RtDiagnostics after_updatable = bvh_rt::RtDiagnosticsSnapshot();
    SX_REQUIRE(after_updatable.blas_builds_recorded == 3);
    SX_REQUIRE(after_updatable.blas_dedup_hits == 1);

    // 5. The static build again, after the updatable one: the entry is gone,
    //    so the build is recorded again rather than answered from a cache
    //    that cannot vouch for what the update left.
    build.inputs.flags = 0u;
    BwXboxBvhBuildSingle(&self, nullptr, &build, 0u, nullptr);
    SX_REQUIRE(!Removed(device));
    const bvh_rt::RtDiagnostics after_forgotten = bvh_rt::RtDiagnosticsSnapshot();
    SX_REQUIRE(after_forgotten.blas_builds_recorded == 4);
    SX_REQUIRE(after_forgotten.blas_dedup_misses == 2);
    SX_REQUIRE(after_forgotten.blas_dedup_hits == 1);

    // 6. The same content at another address is its own build: the cache is
    //    per address, so the second address records and borrows the pool's
    //    buffer again.
    build.dest_va = 0x5F671000ull;
    BwXboxBvhBuildSingle(&self, nullptr, &build, 0u, nullptr);
    SX_REQUIRE(!Removed(device));
    const bvh_rt::RtDiagnostics after_second_address = bvh_rt::RtDiagnosticsSnapshot();
    SX_REQUIRE(after_second_address.blas_builds_recorded == 5);
    SX_REQUIRE(after_second_address.blas_dedup_misses == 3);
    SX_REQUIRE(after_second_address.scratch_pool_reuses >= 2);
    SX_REQUIRE(after_second_address.scratch_pool_high_water == 1);

    std::printf(
        "[test_dxr_rt_cache] shim: hit skipped the rebuild, the change rebuilt, the "
        "update never deduplicated, the scratch was borrowed back (%llu builds, "
        "%llu hits, %llu creates, %llu reuses)\n",
        static_cast<unsigned long long>(after_second_address.blas_builds_recorded),
        static_cast<unsigned long long>(after_second_address.blas_dedup_hits +
                                        after_second_address.blas_dedup_invalidations),
        static_cast<unsigned long long>(after_second_address.scratch_pool_creates),
        static_cast<unsigned long long>(after_second_address.scratch_pool_reuses));
}

}  // namespace

int main() {
    // The logic, no device.
    RunCacheChecks();
    RunPoolChecks();

#if defined(_WIN32)
    char warp_flag[8] = {};
    const bool want_warp =
        GetEnvironmentVariableA("BLACKWALL_DXR_WARP", warp_flag, sizeof(warp_flag)) > 0 &&
        warp_flag[0] == '1';
    ID3D12Device5* device = want_warp ? nullptr : CreateDevice(false);
    const bool hardware = device != nullptr;
    if (device == nullptr) {
        device = CreateDevice(true);
    }
    SX_REQUIRE(device != nullptr);
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
    const bool queried =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options,
                                              sizeof(options)));
    const bool has_dxr = queried && options.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0;
    std::printf("[test_dxr_rt_cache] %s device, DXR tier %u\n", hardware ? "hardware" : "warp",
                queried ? static_cast<unsigned>(options.RaytracingTier) : 0u);
    if (has_dxr) {
        RunShimDedupChecks(device);
    } else {
        std::printf("[test_dxr_rt_cache] SKIP the shim dedup: the device reports no DXR\n");
    }
    device->Release();
#endif

    std::printf("[test_dxr_rt_cache] PASSED\n");
    return 0;
}

#else

int main() {
    RunCacheChecks();
    RunPoolChecks();
    std::printf("[test_dxr_rt_cache] PASSED (logic only, non-Windows)\n");
    return 0;
}

#endif
