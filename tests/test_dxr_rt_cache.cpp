// Blackwall - experimental Xbox Series X|S (Scarlett / Gen 9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F67 and i405: the static BLAS rehydrate deduplication, the scratch buffer
// pooling, the per-generation structure lifetimes, the live structure index
// and the scoped barrier plans of the hardware DXR builder.
//
// The cache, the pool, the generation store and the barrier plans are logic
// first (`src/shims/xbox_bvh_builder_rt_cache.h` and
// `src/shims/xbox_bvh_builder_lifetimes.h`), so the first half of this test
// drives them with fakes and no device at all: a cache hit answers a repeated
// hash, a changed hash invalidates, a pool buffer comes back only after the
// fence passes the value it was released at or the caller-list generation
// bound, a bigger request is served by a bigger buffer or a bigger idle one,
// and the idle trim destroys only what a new build could already be handed. A
// generation is published only once its fence has signalled, a rebuild retires
// the generation it replaces without ever overwriting it, a batch publishes
// every staged generation in one pass, the live cache answers a repeated
// lookup without touching the index, and every barrier plan is scoped and in
// order.
//
// The second half drives the shim's own build entry against a live device,
// where it has DXR (skipped, not failed, on a device without it, the way D4's
// round trip is): an identical static build is answered from the cache and
// records nothing, a geometry change invalidates the entry and rebuilds, an
// update build is never deduplicated, the scratch a rebuild borrows is the
// buffer the previous build gave back to the pool, every rebuild publishes a
// fresh generation, a batched build publishes its whole batch in one pass and
// a copy writes a fresh generation of the destination. With the unbuilt
// structure policy armed, a top level built in the same batch as the bottom
// level its instance names is kept and counted as built, while a top level
// naming a structure nothing built is dropped and counted.

#define _CRT_SECURE_NO_WARNINGS

#include "sx_check.h"
#include "skip_report.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "blackwall/gpu/fence_wait.h"
#include "blackwall/gpu/rdna2_cfg.h"
#include "blackwall/gpu/rdna2_ir.h"
#include "blackwall/gpu/rdna2_dxil_opt.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rt_bvh.h"
#include "xbox_bvh_builder_lifetimes.h"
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

// i405: the fake resource generations and the structure index.
struct FakeAs {
    uint64_t id = 0;
    uint64_t bytes = 0;
};

struct GenerationHarness {
    std::vector<FakeAs*> created;
    std::vector<uint64_t> destroyed;
    uint64_t next_id = 1;
    bvh_rt::StructureGenerations<FakeAs> store;

    GenerationHarness() {
        store.Configure([this](FakeAs* resource) {
            if (resource == nullptr) return;
            destroyed.push_back(resource->id);
            delete resource;
        });
    }

    FakeAs* Make(uint64_t bytes) {
        FakeAs* resource = new FakeAs{next_id++, bytes};
        created.push_back(resource);
        return resource;
    }

    size_t Alive() const { return created.size() - destroyed.size(); }
};

void RunGenerationChecks() {
    using Store = bvh_rt::StructureGenerations<FakeAs>;
    Store::Generation found;

    // 1. Fence gating: a staged generation shadows the published one for Find
    //    but not for FindLive, and nothing publishes before its fence signals.
    {
        bvh_rt::ResetRtDiagnostics();
        GenerationHarness h;
        FakeAs* first = h.Make(256);
        h.store.BeginCall();
        h.store.Stage(0x1000, first, 256, false);
        SX_REQUIRE(h.store.Find(0x1000, &found));
        SX_REQUIRE(found.result == first);
        SX_REQUIRE(!found.published);
        SX_REQUIRE(!h.store.FindLive(0x1000, &found));
        SX_REQUIRE(h.store.live_count() == 0u);
        SX_REQUIRE(h.store.staged_count() == 1u);
        SX_REQUIRE(h.store.PublishFenced(4, 3) == 0u);  // fence behind the build
        SX_REQUIRE(h.store.live_count() == 0u);
        SX_REQUIRE(h.store.staged_count() == 1u);
        SX_REQUIRE(h.store.PublishFenced(4, 4) == 1u);
        SX_REQUIRE(h.store.live_count() == 1u);
        SX_REQUIRE(h.store.staged_count() == 0u);
        SX_REQUIRE(h.store.FindLive(0x1000, &found));
        SX_REQUIRE(found.result == first);
        SX_REQUIRE(found.published && found.built);
        SX_REQUIRE(found.fence_value == 4u);
        bvh_rt::RtDiagnostics diagnostics = bvh_rt::RtDiagnosticsSnapshot();
        SX_REQUIRE(diagnostics.structure_generations_staged == 1u);
        SX_REQUIRE(diagnostics.structure_generations_published == 1u);
        SX_REQUIRE(diagnostics.structure_publication_batches == 1u);
        SX_REQUIRE(diagnostics.structure_generations_retired == 0u);
        SX_REQUIRE(h.Alive() == 1u);

        // 2. A rebuild is a fresh generation, published only at its own fence,
        //    and the published one is never overwritten: it stays live and
        //    intact until the rebuild replaces it, then is retired and, with
        //    the fence passed, destroyed once.
        FakeAs* second = h.Make(512);
        const uint64_t first_id = first->id;
        h.store.BeginCall();
        h.store.Stage(0x1000, second, 512, false);
        SX_REQUIRE(h.store.FindLive(0x1000, &found));
        SX_REQUIRE(found.result == first);
        SX_REQUIRE(h.store.PublishFenced(7, 6) == 0u);
        SX_REQUIRE(h.store.FindLive(0x1000, &found));
        SX_REQUIRE(found.result == first);
        SX_REQUIRE(h.store.Find(0x1000, &found));
        SX_REQUIRE(found.result == second);
        SX_REQUIRE(h.store.PublishFenced(7, 7) == 1u);
        SX_REQUIRE(h.store.FindLive(0x1000, &found));
        SX_REQUIRE(found.result == second);
        SX_REQUIRE(h.Alive() == 1u);
        SX_REQUIRE(h.destroyed.size() == 1u);
        SX_REQUIRE(h.destroyed[0] == first_id);
        SX_REQUIRE(h.store.retired_count() == 0u);
        diagnostics = bvh_rt::RtDiagnosticsSnapshot();
        SX_REQUIRE(diagnostics.structure_generations_published == 2u);
        SX_REQUIRE(diagnostics.structure_generations_retired == 1u);
        SX_REQUIRE(diagnostics.structure_generations_released == 1u);
        std::printf("[test_dxr_rt_cache] generations: fence-gated publish, immutable "
                    "rebuild, retired once\n");
    }

    // 3. A caller-list publication replaces the live generation at once (the
    //    same list has to see the new address) and holds the one it replaced
    //    for kDeferredGenerations complete further recording calls, destroying
    //    it at BeginCall of the recording call after them.
    {
        bvh_rt::ResetRtDiagnostics();
        GenerationHarness h;
        h.store.BeginCall();
        FakeAs* first = h.Make(64);
        h.store.Stage(0xA000, first, 64, true);
        SX_REQUIRE(h.store.PublishDeferred() == 1u);
        for (uint64_t i = 0; i < bvh_rt::kDeferredGenerations; ++i) h.store.BeginCall();
        FakeAs* second = h.Make(64);
        h.store.Stage(0xA000, second, 64, true);
        SX_REQUIRE(h.store.PublishDeferred() == 1u);  // retires the first here
        SX_REQUIRE(h.store.FindLive(0xA000, &found));
        SX_REQUIRE(found.result == second);
        SX_REQUIRE(h.Alive() == 2u);  // the replaced generation is held
        for (uint64_t i = 0; i < bvh_rt::kDeferredGenerations - 1; ++i) h.store.BeginCall();
        SX_REQUIRE(h.Alive() == 2u);
        h.store.BeginCall();  // the 16th further call: still held
        SX_REQUIRE(h.Alive() == 2u);
        SX_REQUIRE(bvh_rt::RtDiagnosticsSnapshot().structure_generations_released == 0u);
        h.store.BeginCall();  // the 17th further call: released at its BeginCall
        SX_REQUIRE(h.Alive() == 1u);
        SX_REQUIRE(bvh_rt::RtDiagnosticsSnapshot().structure_generations_released == 1u);
        std::printf("[test_dxr_rt_cache] generations: a caller-list replacement waits out "
                    "the deferred bound\n");
    }

    // 4. Batched publication: generations staged together become live together,
    //    and two generations of one address in a batch leave only the later.
    {
        bvh_rt::ResetRtDiagnostics();
        GenerationHarness h;
        h.store.BeginCall();
        h.store.Stage(0x100, h.Make(10), 10, false);
        h.store.Stage(0x200, h.Make(20), 20, false);
        h.store.Stage(0x300, h.Make(30), 30, false);
        SX_REQUIRE(h.store.staged_count() == 3u);
        SX_REQUIRE(h.store.live_count() == 0u);
        SX_REQUIRE(h.store.PublishFenced(9, 9) == 3u);
        SX_REQUIRE(h.store.live_count() == 3u);
        FakeAs* later = h.Make(11);
        h.store.Stage(0x100, h.Make(10), 10, false);
        h.store.Stage(0x100, later, 11, false);
        SX_REQUIRE(h.store.PublishFenced(10, 10) == 2u);
        SX_REQUIRE(h.store.FindLive(0x100, &found));
        SX_REQUIRE(found.result == later);
        SX_REQUIRE(h.Alive() == 3u);
        SX_REQUIRE(h.store.live_count() == 3u);
        const bvh_rt::RtDiagnostics diagnostics = bvh_rt::RtDiagnosticsSnapshot();
        SX_REQUIRE(diagnostics.structure_generations_published == 5u);
        SX_REQUIRE(diagnostics.structure_publication_batches == 2u);
        std::printf("[test_dxr_rt_cache] generations: a batch publishes in one pass\n");
    }

    // 5. A failed submission abandons its staged generation and leaves the
    //    published one live.
    {
        GenerationHarness h;
        h.store.BeginCall();
        FakeAs* first = h.Make(8);
        h.store.Stage(0x400, first, 8, false);
        SX_REQUIRE(h.store.PublishFenced(1, 1) == 1u);
        FakeAs* doomed = h.Make(8);
        const uint64_t doomed_id = doomed->id;
        h.store.Stage(0x400, doomed, 8, false);
        h.store.AbandonStaged();
        SX_REQUIRE(h.store.staged_count() == 0u);
        SX_REQUIRE(h.Alive() == 1u);
        SX_REQUIRE(h.destroyed.size() == 1u);
        SX_REQUIRE(h.destroyed[0] == doomed_id);
        SX_REQUIRE(h.store.FindLive(0x400, &found));
        SX_REQUIRE(found.result == first);
        std::printf("[test_dxr_rt_cache] generations: a failed submission abandons its "
                    "staged generation\n");
    }

    // 6. Discard retires the generation: an own-queue one is released once its
    //    fence has passed, a caller-list one after the deferred bound.
    {
        GenerationHarness h;
        h.store.BeginCall();
        h.store.Stage(0x500, h.Make(16), 16, false);
        SX_REQUIRE(h.store.PublishFenced(3, 3) == 1u);
        SX_REQUIRE(!h.store.Discard(0x999, 3));
        SX_REQUIRE(h.store.Discard(0x500, 3));
        SX_REQUIRE(h.Alive() == 0u);
        SX_REQUIRE(h.store.live_count() == 0u);
        SX_REQUIRE(!h.store.Discard(0x500, 3));
        h.store.Stage(0x600, h.Make(32), 32, true);
        SX_REQUIRE(h.store.PublishDeferred() == 1u);
        SX_REQUIRE(h.store.Discard(0x600, 100));
        SX_REQUIRE(h.Alive() == 1u);
        for (uint64_t i = 0; i < bvh_rt::kDeferredGenerations; ++i) h.store.BeginCall();
        SX_REQUIRE(h.Alive() == 1u);  // still held after 16 complete further calls
        h.store.BeginCall();
        SX_REQUIRE(h.Alive() == 0u);
        std::printf("[test_dxr_rt_cache] generations: discard is release-gated\n");
    }

    // 7. The live cache: a repeated lookup is a cache hit, a miss probes the
    //    index once, and an address that maps to the same slot replaces the
    //    cached entry.
    {
        GenerationHarness h;
        h.store.BeginCall();
        for (uint64_t i = 0; i < bvh_rt::kStructureCacheEntries; ++i) {
            h.store.Stage(0x100000ull + i * 0x10ull, h.Make(8), 8, false);
        }
        const uint64_t collide_va = 0x100000ull + (bvh_rt::kStructureCacheEntries << 4);
        SX_REQUIRE(Store::CacheSlotFor(0x100000ull) == Store::CacheSlotFor(collide_va));
        h.store.Stage(collide_va, h.Make(8), 8, false);
        SX_REQUIRE(h.store.PublishFenced(2, 2) == bvh_rt::kStructureCacheEntries + 1u);
        bvh_rt::ResetRtDiagnostics();
        SX_REQUIRE(h.store.FindLive(0x100000ull, &found));      // collide fills the slot
        SX_REQUIRE(h.store.FindLive(0x100000ull, &found));      // cache hit
        SX_REQUIRE(h.store.FindLive(collide_va, &found));       // miss, then fills
        SX_REQUIRE(h.store.FindLive(collide_va, &found));       // cache hit
        const bvh_rt::RtDiagnostics diagnostics = bvh_rt::RtDiagnosticsSnapshot();
        SX_REQUIRE(diagnostics.structure_index_probes == 2u);
        SX_REQUIRE(diagnostics.structure_index_cache_hits == 2u);
        std::printf("[test_dxr_rt_cache] index: single probe per miss, cache hits on repeat\n");
    }
}

// i405: the barrier plans of the decode, build, copy and serialize phases.
void RunBarrierPlanChecks() {
    using bvh_rt::BarrierPhase;
    using bvh_rt::BarrierTarget;
    using bvh_rt::PlannedBarrier;

    // Decode of a source already in the read state: the decoded buffer gets a
    // scoped UAV barrier after the dispatches, then its transition to the
    // state a structure build reads.
    const bvh_rt::BarrierPlan plain =
        bvh_rt::PlanBarriers(BarrierPhase::kGeometryDecode, false, 0);
    SX_REQUIRE(bvh_rt::PlanIsScoped(plain));
    SX_REQUIRE(plain.barriers.size() == 2u);
    SX_REQUIRE(plain.barriers[0].uav);
    SX_REQUIRE(plain.barriers[0].target == BarrierTarget::kDecodedGeometry);
    SX_REQUIRE(plain.barriers[0].after_commands);
    SX_REQUIRE(!plain.barriers[1].uav);
    SX_REQUIRE(plain.barriers[1].target == BarrierTarget::kDecodedGeometry);
    SX_REQUIRE(plain.barriers[1].state_before == bvh_rt::states::kUnorderedAccess);
    SX_REQUIRE(plain.barriers[1].state_after == bvh_rt::states::kNonPixelShaderResource);
    SX_REQUIRE(plain.barriers[1].after_commands);

    // Decode of a source found in another state: the read transition comes
    // before the dispatches and the source is put back after the decoded
    // buffer's barrier and transition.
    const bvh_rt::BarrierPlan moved =
        bvh_rt::PlanBarriers(BarrierPhase::kGeometryDecode, true, bvh_rt::states::kCommon);
    SX_REQUIRE(bvh_rt::PlanIsScoped(moved));
    SX_REQUIRE(moved.barriers.size() == 4u);
    SX_REQUIRE(!moved.barriers[0].uav);
    SX_REQUIRE(moved.barriers[0].target == BarrierTarget::kGeometrySource);
    SX_REQUIRE(!moved.barriers[0].after_commands);
    SX_REQUIRE(moved.barriers[0].state_before == bvh_rt::states::kCommon);
    SX_REQUIRE(moved.barriers[0].state_after == bvh_rt::states::kNonPixelShaderResource);
    SX_REQUIRE(moved.barriers[1].uav);
    SX_REQUIRE(moved.barriers[1].target == BarrierTarget::kDecodedGeometry);
    SX_REQUIRE(moved.barriers[1].after_commands);
    SX_REQUIRE(moved.barriers[2].uav == false);
    SX_REQUIRE(moved.barriers[2].target == BarrierTarget::kDecodedGeometry);
    SX_REQUIRE(moved.barriers[3].target == BarrierTarget::kGeometrySource);
    SX_REQUIRE(moved.barriers[3].after_commands);
    SX_REQUIRE(moved.barriers[3].state_before == bvh_rt::states::kNonPixelShaderResource);
    SX_REQUIRE(moved.barriers[3].state_after == bvh_rt::states::kCommon);

    // Every write of a structure ends with one scoped UAV barrier on it, after
    // its commands; a serialize ends with one scoped UAV barrier on the blob.
    const BarrierPhase structure_phases[] = {BarrierPhase::kAccelerationBuild,
                                             BarrierPhase::kAccelerationCopy,
                                             BarrierPhase::kAccelerationDeserialize};
    for (const BarrierPhase phase : structure_phases) {
        const bvh_rt::BarrierPlan plan = bvh_rt::PlanBarriers(phase);
        SX_REQUIRE(bvh_rt::PlanIsScoped(plan));
        SX_REQUIRE(plan.barriers.size() == 1u);
        SX_REQUIRE(plan.barriers[0].uav);
        SX_REQUIRE(plan.barriers[0].after_commands);
        SX_REQUIRE(plan.barriers[0].target == BarrierTarget::kStructureDestination);
    }
    const bvh_rt::BarrierPlan serialize =
        bvh_rt::PlanBarriers(BarrierPhase::kAccelerationSerialize);
    SX_REQUIRE(bvh_rt::PlanIsScoped(serialize));
    SX_REQUIRE(serialize.barriers.size() == 1u);
    SX_REQUIRE(serialize.barriers[0].uav);
    SX_REQUIRE(serialize.barriers[0].target == BarrierTarget::kSerializedBlob);
    SX_REQUIRE(serialize.barriers[0].after_commands);

    // A plan with a no-op transition or a UAV barrier before its write is
    // refused, so an unscoped or out-of-order barrier cannot be emitted.
    bvh_rt::BarrierPlan noop;
    PlannedBarrier same{};
    same.uav = false;
    same.state_before = 5;
    same.state_after = 5;
    noop.barriers.push_back(same);
    SX_REQUIRE(!bvh_rt::PlanIsScoped(noop));
    bvh_rt::BarrierPlan early;
    PlannedBarrier uav{};
    uav.uav = true;
    uav.after_commands = false;
    early.barriers.push_back(uav);
    SX_REQUIRE(!bvh_rt::PlanIsScoped(early));
    std::printf("[test_dxr_rt_cache] barriers: decode, build, copy and serialize plans are "
                "scoped and ordered\n");
}

// Issue #995: the RT traversal site checker is device-free and refuses a
// malformed site with a named reason.  This keeps the RT cache test compiling
// against the analyzer and pins that a synthetic 32-bit inline BVH loop with a
// structure view load derives one valid site, while a site whose listed
// structure-memory reads were dropped is refused as unlisted.
void RunTraversalSiteChecks() {
    using namespace blackwall::rdna2;
    std::vector<uint8_t> code;
    auto push = [&](uint32_t w) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
    };
    auto smem = [&](uint32_t op, uint32_t sdata, uint32_t sbase, uint32_t offset) {
        push((0x3Du << 26) | (op << 18) | (sdata << 6) | (sbase >> 1));
        push(offset | (0x7Fu << 25));
    };
    push((0x17Du << 23) | (0u << 16) | (0x003u << 8) | 128u);  // s_mov_b32 s0, 0
    smem(0x003u, 16u, 6u, 0u);                                 // s_load_dwordx8 s[16:23]
    push((0x3Fu << 25) | (8u << 17) | (0x001u << 9) | 128u);    // v_mov_b32 v8, 0
    push((0x3Fu << 25) | (16u << 17) | (0x001u << 9) | 193u);   // v_mov_b32 v16, -1
    const size_t header_word = code.size() / 4u;
    push((0x2u << 30) | (0x002u << 23) | (0u << 16) | (128u << 8) | 0u);  // s_add_i32
    push((0x17Eu << 23) | (0x00Au << 16) | (128u << 8) | 0u);            // s_cmp_lt_u32
    const size_t leave_word = code.size() / 4u;
    push(0u);  // s_cbranch_scc0 exit
    push((0x3Cu << 26) | (0x66u << 18) | (0xFu << 8) | 1u);  // image_bvh_intersect_ray
    push((4u << 16) | (4u << 8) | 8u);
    const size_t repeat_word = code.size() / 4u;
    push(0u);  // s_branch header
    const size_t exit_word = code.size() / 4u;
    push((0x3Fu << 25) | (0u << 17) | (0x001u << 9) | 129u);  // v_mov_b32 v0, 1
    push((0x17Fu << 23) | (1u << 16));                        // s_endpgm
    auto bind = [&](size_t at, size_t target, uint32_t op) {
        const int64_t delta = static_cast<int64_t>(target) -
                              static_cast<int64_t>(at) - 1;
        const uint32_t w = (0x17Fu << 23) | (op << 16) |
                           (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) code[at * 4u + static_cast<size_t>(i)] =
            static_cast<uint8_t>((w >> (8 * i)) & 0xFFu);
    };
    bind(leave_word, exit_word, 0x004u);
    bind(repeat_word, header_word, 0x002u);

    IrProgram ir;
    SX_REQUIRE(BuildSsaIr(code.data(), code.size(), false, 32, ir, 32).ok());
    ControlFlow flow;
    SX_REQUIRE(AnalyzeControlFlow(ir, flow).ok());
    std::vector<RtTraversalSite> sites;
    SX_REQUIRE(DeriveRtTraversalSites(ir, flow, sites).ok());
    SX_REQUIRE(sites.size() == 1u);
    SX_REQUIRE(sites[0].in_loop);
    SX_REQUIRE(sites[0].ray_parameter_registers.size() == 11u);
    SX_REQUIRE(sites[0].ray_flags.has_value() && *sites[0].ray_flags == 0u);
    SX_REQUIRE(sites[0].ray_mask.has_value() && *sites[0].ray_mask == 0xFFFFFFFFu);
    SX_REQUIRE(sites[0].structure_loads.size() == 1u);
    std::string detail;
    SX_REQUIRE(CheckRtTraversalSite(ir, flow, sites[0], &detail) ==
               RtTraversalRefusal::kNone);
    RtTraversalSite bad = sites[0];
    bad.structure_memory_reads.clear();
    SX_REQUIRE(CheckRtTraversalSite(ir, flow, bad, &detail) ==
               RtTraversalRefusal::kUnlistedStructureRead);
    SX_REQUIRE(detail.find("unlisted-structure-read") != std::string::npos);
    std::printf("[test_dxr_rt_cache] traversal site: derived and checked, unlisted "
                "structure read refused\n");
}

// Issue #1008: the software-lowered RayNodes fallback selects when the host
// RayQuery is unavailable or the class B switch disables it, sanitizes a null
// TLAS to an empty miss, and lowers a lifted inline BVH traversal to raw buffer
// box/triangle node reads accepted by dxil.dll with no ray query intrinsic.
void RunRayNodesChecks() {
    using namespace blackwall::gpu;
    SX_REQUIRE(!BvhSoftwareRayNodesEnabled(nullptr));
    SX_REQUIRE(!BvhSoftwareRayNodesEnabled(""));
    SX_REQUIRE(!BvhSoftwareRayNodesEnabled("0"));
    SX_REQUIRE(!BvhSoftwareRayNodesEnabled("true"));
    SX_REQUIRE(BvhSoftwareRayNodesEnabled("1"));
    SX_REQUIRE(RayNodes::Resolve(true, false) == RayNodes::Mode::kHardwareRayQuery);
    SX_REQUIRE(RayNodes::Resolve(false, false) == RayNodes::Lowered);
    SX_REQUIRE(RayNodes::Resolve(true, true) == RayNodes::Lowered);
    SX_REQUIRE(RayNodes::UsesSoftwareLowering(false, false));
    SX_REQUIRE(!RayNodes::UsesSoftwareLowering(true, false));
    SX_REQUIRE(std::string(RayNodes::ModeName(RayNodes::Lowered)) == "lowered");
    SX_REQUIRE(RayNodes::SanitizeNodeCount(0u, 8u) == 0u);
    SX_REQUIRE(RayNodes::SanitizeNodeCount(0x1000u, 0u) == 0u);
    SX_REQUIRE(RayNodes::SanitizeNodeCount(0x1000u, RayNodes::kMaxNodes + 1u) == 0u);
    SX_REQUIRE(RayNodes::SanitizeNodeCount(0x1000u, 8u) == 8u);

    std::vector<uint8_t> code;
    auto push = [&](uint32_t w) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
    };
    auto smem = [&](uint32_t op, uint32_t sdata, uint32_t sbase, uint32_t offset) {
        push((0x3Du << 26) | (op << 18) | (sdata << 6) | (sbase >> 1));
        push(offset | (0x7Fu << 25));
    };
    push((0x17Du << 23) | (0u << 16) | (0x003u << 8) | 128u);  // s_mov_b32 s0, 0
    smem(0x003u, 16u, 6u, 0u);                                 // s_load_dwordx8 s[16:23]
    push((0x3Fu << 25) | (8u << 17) | (0x001u << 9) | 128u);    // v_mov_b32 v8, 0
    push((0x3Fu << 25) | (16u << 17) | (0x001u << 9) | 193u);   // v_mov_b32 v16, -1
    const size_t header_word = code.size() / 4u;
    push((0x2u << 30) | (0x002u << 23) | (0u << 16) | (128u << 8) | 0u);  // s_add_i32
    push((0x17Eu << 23) | (0x00Au << 16) | (128u << 8) | 0u);            // s_cmp_lt_u32
    const size_t leave_word = code.size() / 4u;
    push(0u);  // s_cbranch_scc0 exit
    push((0x3Cu << 26) | (0x66u << 18) | (0xFu << 8) | 1u);  // image_bvh_intersect_ray
    push((4u << 16) | (4u << 8) | 8u);
    const size_t repeat_word = code.size() / 4u;
    push(0u);  // s_branch header
    const size_t exit_word = code.size() / 4u;
    push((0x3Fu << 25) | (0u << 17) | (0x001u << 9) | 129u);  // v_mov_b32 v0, 1
    push((0x17Fu << 23) | (1u << 16));                        // s_endpgm
    auto bind = [&](size_t at, size_t target, uint32_t op) {
        const int64_t delta = static_cast<int64_t>(target) -
                              static_cast<int64_t>(at) - 1;
        const uint32_t w = (0x17Fu << 23) | (op << 16) |
                           (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) code[at * 4u + static_cast<size_t>(i)] =
            static_cast<uint8_t>((w >> (8 * i)) & 0xFFu);
    };
    bind(leave_word, exit_word, 0x004u);
    bind(repeat_word, header_word, 0x002u);

    blackwall::rdna2::NativeProgram program{};
    program.stage = blackwall::rdna2::HwStage::Cs;
    program.threads = {32u, 1u, 1u};
    program.wave64 = false;
    program.vgprs = 32;
    program.sgprs = 32;
    program.code = code;

    blackwall::rdna2::LiftOptions options{};
    options.optimize = false;
    options.host_ray_query_available = false;
    std::vector<uint8_t> dxbc;
    blackwall::rdna2::LiftReport report{};
    const blackwall::Status st =
        blackwall::rdna2::LiftRdna2ToDxil(program, dxbc, options, &report);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(report.ray_nodes_lowered == 1u);
    SX_REQUIRE(report.ray_query_traversals == 0u);
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (vr.available) {
        if (!vr.passed) {
            std::printf("[test_dxr_rt_cache] software RayNodes rejected: %s\n",
                        vr.error.c_str());
        }
        SX_REQUIRE(vr.passed);
    }
    std::printf("[test_dxr_rt_cache] RayNodes: software-lowered BVH traversal uses raw "
                "buffer node reads and sanitizes a null TLAS\n");

    // Issue #1059: the software walk's exit contract.  `RayNodes::SoftwareWalk`
    // is the host reference rule the lifted DXIL repeats, so these cases pin
    // the empty-TLAS bypass (no node word read, miss reported) and the
    // post-iteration exit values (a hit on the final node, and on a single-node
    // TLAS, is kept).
    const RayNodes::WalkResult empty_walk = RayNodes::SoftwareWalk(
        0u, nullptr, nullptr, 1e6f, nullptr, 0u);
    SX_REQUIRE(empty_walk.status == 0u);
    SX_REQUIRE(empty_walk.node_dwords_read == 0u);
    SX_REQUIRE(empty_walk.out_of_bounds_reads == 0u);
    std::printf("[test_dxr_rt_cache] RayNodes: empty TLAS returns a miss with no node "
                "read\n");

    const uint32_t kHeaderWords = RayNodes::kHeaderBytes / 4u;
    const uint32_t kNodeWords = RayNodes::kNodeStrideBytes / 4u;
    auto put_f32 = [](std::vector<uint32_t>& words, uint32_t at, float f) {
        uint32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        words[at] = bits;
    };
    auto make_tlas = [&](uint32_t nodes) {
        std::vector<uint32_t> words(kHeaderWords + nodes * kNodeWords, 0u);
        words[0] = nodes;
        return words;
    };
    auto put_triangle_node = [&](std::vector<uint32_t>& words, uint32_t node,
                                 const float bmin[3], const float bmax[3],
                                 const float v0[3], const float v1[3],
                                 const float v2[3]) {
        const uint32_t base = kHeaderWords + node * kNodeWords;
        for (uint32_t i = 0; i < 3u; ++i) {
            put_f32(words, base + i, bmin[i]);
            put_f32(words, base + 3u + i, bmax[i]);
        }
        words[base + 6u] = 1u;  // kind word: triangle
        for (uint32_t i = 0; i < 3u; ++i) {
            put_f32(words, base + 8u + i, v0[i]);
            put_f32(words, base + 11u + i, v1[i]);
            put_f32(words, base + 14u + i, v2[i]);
        }
    };
    // A ray down +z from (0.5, 0.5, 0).  The hit triangle sits at z = 2 and
    // covers that point with barycentrics u = 0.125, v = 0.25.
    const float origin[3] = {0.5f, 0.5f, 0.0f};
    const float dir[3] = {0.0f, 0.0f, 1.0f};
    const float ray_tmax = 1e6f;
    const float hit_bmin[3] = {0.0f, 0.0f, 1.5f};
    const float hit_bmax[3] = {4.0f, 2.0f, 2.5f};
    const float hit_v0[3] = {0.0f, 0.0f, 2.0f};
    const float hit_v1[3] = {4.0f, 0.0f, 2.0f};
    const float hit_v2[3] = {0.0f, 2.0f, 2.0f};
    // A node the ray never reaches: its box starts past the ray origin on x.
    const float miss_bmin[3] = {10.0f, 10.0f, 10.0f};
    const float miss_bmax[3] = {12.0f, 12.0f, 12.0f};
    const float miss_v0[3] = {10.0f, 10.0f, 10.0f};
    const float miss_v1[3] = {12.0f, 10.0f, 10.0f};
    const float miss_v2[3] = {10.0f, 12.0f, 10.0f};
    auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };

    // 1) Empty TLAS: the sanitized zero count reports a miss and reads no node
    //    word, even when a node table follows the header.
    {
        const std::vector<uint32_t> tlas = make_tlas(1u);
        SX_REQUIRE(RayNodes::SanitizeNodeCount(0u, 1u) == 0u);
        const RayNodes::WalkResult walk = RayNodes::SoftwareWalk(
            0u, origin, dir, ray_tmax, tlas.data(),
            static_cast<uint32_t>(tlas.size()));
        SX_REQUIRE(walk.status == 0u);
        SX_REQUIRE(walk.best == ray_tmax);
        SX_REQUIRE(walk.bary_u == 0.0f);
        SX_REQUIRE(walk.bary_v == 0.0f);
        SX_REQUIRE(walk.node_dwords_read == 0u);
        SX_REQUIRE(walk.out_of_bounds_reads == 0u);
    }

    // 2) Single-node TLAS hit: status, best and both barycentrics come out.
    {
        std::vector<uint32_t> tlas = make_tlas(1u);
        put_triangle_node(tlas, 0u, hit_bmin, hit_bmax, hit_v0, hit_v1, hit_v2);
        const RayNodes::WalkResult walk = RayNodes::SoftwareWalk(
            1u, origin, dir, ray_tmax, tlas.data(),
            static_cast<uint32_t>(tlas.size()));
        SX_REQUIRE(walk.status == 1u);
        SX_REQUIRE(near(walk.best, 2.0f));
        SX_REQUIRE(near(walk.bary_u, 0.125f));
        SX_REQUIRE(near(walk.bary_v, 0.25f));
        SX_REQUIRE(walk.out_of_bounds_reads == 0u);
        // A single-node TLAS the ray misses stays a miss with the ray tmax.
        std::vector<uint32_t> miss_tlas = make_tlas(1u);
        put_triangle_node(miss_tlas, 0u, miss_bmin, miss_bmax, miss_v0, miss_v1,
                          miss_v2);
        const RayNodes::WalkResult miss = RayNodes::SoftwareWalk(
            1u, origin, dir, ray_tmax, miss_tlas.data(),
            static_cast<uint32_t>(miss_tlas.size()));
        SX_REQUIRE(miss.status == 0u);
        SX_REQUIRE(miss.best == ray_tmax);
    }

    // 3) Multi-node TLAS: a hit on the final node is reported, not lost on the
    //    way out.  This is the case the pre-iteration exit wiring dropped.
    {
        std::vector<uint32_t> tlas = make_tlas(3u);
        put_triangle_node(tlas, 0u, miss_bmin, miss_bmax, miss_v0, miss_v1, miss_v2);
        put_triangle_node(tlas, 1u, miss_bmin, miss_bmax, miss_v0, miss_v1, miss_v2);
        put_triangle_node(tlas, 2u, hit_bmin, hit_bmax, hit_v0, hit_v1, hit_v2);
        const RayNodes::WalkResult walk = RayNodes::SoftwareWalk(
            3u, origin, dir, ray_tmax, tlas.data(),
            static_cast<uint32_t>(tlas.size()));
        SX_REQUIRE(walk.status == 1u);
        SX_REQUIRE(near(walk.best, 2.0f));
        SX_REQUIRE(near(walk.bary_u, 0.125f));
        SX_REQUIRE(near(walk.bary_v, 0.25f));
        SX_REQUIRE(walk.out_of_bounds_reads == 0u);
    }

    // 4) Multi-node TLAS: an earlier hit survives trailing miss nodes, and a
    //    farther hit on the final node does not replace a nearer one.
    {
        std::vector<uint32_t> tlas = make_tlas(3u);
        put_triangle_node(tlas, 0u, hit_bmin, hit_bmax, hit_v0, hit_v1, hit_v2);
        put_triangle_node(tlas, 1u, miss_bmin, miss_bmax, miss_v0, miss_v1, miss_v2);
        put_triangle_node(tlas, 2u, miss_bmin, miss_bmax, miss_v0, miss_v1, miss_v2);
        const RayNodes::WalkResult first = RayNodes::SoftwareWalk(
            3u, origin, dir, ray_tmax, tlas.data(),
            static_cast<uint32_t>(tlas.size()));
        SX_REQUIRE(first.status == 1u);
        SX_REQUIRE(near(first.best, 2.0f));
        SX_REQUIRE(near(first.bary_u, 0.125f));
        SX_REQUIRE(near(first.bary_v, 0.25f));

        // The nearer hit is on node 0, the farther triangle at z = 4 on node 2.
        const float far_bmin[3] = {0.0f, 0.0f, 3.5f};
        const float far_bmax[3] = {4.0f, 2.0f, 4.5f};
        const float far_v0[3] = {0.0f, 0.0f, 4.0f};
        const float far_v1[3] = {4.0f, 0.0f, 4.0f};
        const float far_v2[3] = {0.0f, 2.0f, 4.0f};
        std::vector<uint32_t> nearer = make_tlas(3u);
        put_triangle_node(nearer, 0u, hit_bmin, hit_bmax, hit_v0, hit_v1, hit_v2);
        put_triangle_node(nearer, 1u, miss_bmin, miss_bmax, miss_v0, miss_v1,
                          miss_v2);
        put_triangle_node(nearer, 2u, far_bmin, far_bmax, far_v0, far_v1, far_v2);
        const RayNodes::WalkResult kept = RayNodes::SoftwareWalk(
            3u, origin, dir, ray_tmax, nearer.data(),
            static_cast<uint32_t>(nearer.size()));
        SX_REQUIRE(kept.status == 1u);
        SX_REQUIRE(near(kept.best, 2.0f));
        SX_REQUIRE(near(kept.bary_u, 0.125f));
        SX_REQUIRE(near(kept.bary_v, 0.25f));
    }
    std::printf("[test_dxr_rt_cache] RayNodes: empty bypass, single-node hit and "
                "final-node hit exit values\n");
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
extern "C" void BwXboxBvhBuildBatchedX(void* self, void* cmd_list, uint32_t num_descs,
                                       const void* descs);
extern "C" void BwXboxBvhCopyAs(void* self, void* cmd_list, uint64_t dest_va, uint64_t src_va,
                                uint32_t mode);
extern "C" int32_t BwXboxBvhSerializeX(void* self, uint64_t structure_va, void* blob,
                                       uint64_t blob_size, uint64_t* out_size);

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

// Issue #965: a completion event left signaled by an earlier arming must not
// be read as this wait's completion. The wait answers Signalled only once the
// fence has actually reached the awaited value.
struct FenceWaitThreadState {
    ID3D12Device5* device = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    // Signaled once the worker thread has started, so the test never polls for
    // thread startup with a wall-clock delay.
    HANDLE started_event = nullptr;
    blackwall::gpu::FenceWaitReport report{};
    uint64_t completed_at_return = 0;
    std::atomic<bool> started{false};
};

DWORD WINAPI FenceWaitThreadProc(void* param) {
    auto* state = static_cast<FenceWaitThreadState*>(param);
    state->started.store(true);
    SetEvent(state->started_event);
    state->report = blackwall::gpu::WaitGpuFenceSliced(state->device, state->fence, 1u,
                                                      state->event);
    state->completed_at_return = state->fence->GetCompletedValue();
    return 0;
}

void RunFenceWaitEventChecks(ID3D12Device5* device) {
    ID3D12Fence* fence = nullptr;
    SX_REQUIRE(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    SX_REQUIRE(fence != nullptr);
    HANDLE event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    SX_REQUIRE(event != nullptr);

    // A stale signal: the event is already signaled before the wait arms it
    // for value 1, while the fence still reads 0.
    SetEvent(event);
    FenceWaitThreadState state;
    state.device = device;
    state.fence = fence;
    state.event = event;
    state.started_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SX_REQUIRE(state.started_event != nullptr);
    HANDLE worker = CreateThread(nullptr, 0, &FenceWaitThreadProc, &state, 0, nullptr);
    SX_REQUIRE(worker != nullptr);
    SX_REQUIRE(WaitForSingleObject(state.started_event, 5000) == WAIT_OBJECT_0);
    SX_REQUIRE(state.started.load());
    // The wait resets the stale signal before it arms the completion event.
    // Wait for that reset to happen instead of guessing how long arming takes,
    // then signal the fence while the worker is blocked on the event.
    const ULONGLONG arm_deadline_ms = GetTickCount64() + 10000;
    while (WaitForSingleObject(event, 0) == WAIT_OBJECT_0 &&
           GetTickCount64() < arm_deadline_ms) {
        Sleep(0);
    }
    SX_REQUIRE(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    SX_REQUIRE(fence->Signal(1u) == S_OK);
    const DWORD joined = WaitForSingleObject(worker, 15000);
    CloseHandle(worker);
    SX_REQUIRE(joined == WAIT_OBJECT_0);
    SX_REQUIRE(state.report.outcome == blackwall::gpu::FenceWaitOutcome::Signalled);
    SX_REQUIRE(state.completed_at_return >= 1u);

    CloseHandle(state.started_event);
    CloseHandle(event);
    fence->Release();
    std::printf("[test_dxr_rt_cache] fence wait: a stale completion signal did not "
                "report completion before the fence reached the awaited value\n");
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
    // 7. i405: every recorded build published a fresh generation, and each
    //    rebuild of an address replaced the previous generation and released it
    //    once the waited-on fence had passed.
    SX_REQUIRE(after_second_address.structure_generations_staged == 5u);
    SX_REQUIRE(after_second_address.structure_generations_published == 5u);
    SX_REQUIRE(after_second_address.structure_publication_batches == 5u);
    SX_REQUIRE(after_second_address.structure_generations_retired == 3u);
    SX_REQUIRE(after_second_address.structure_generations_released == 3u);

    std::printf(
        "[test_dxr_rt_cache] shim: hit skipped the rebuild, the change rebuilt, the "
        "update never deduplicated, the scratch was borrowed back (%llu builds, "
        "%llu hits, %llu creates, %llu reuses, %llu generations, %llu retired)\n",
        static_cast<unsigned long long>(after_second_address.blas_builds_recorded),
        static_cast<unsigned long long>(after_second_address.blas_dedup_hits +
                                        after_second_address.blas_dedup_invalidations),
        static_cast<unsigned long long>(after_second_address.scratch_pool_creates),
        static_cast<unsigned long long>(after_second_address.scratch_pool_reuses),
        static_cast<unsigned long long>(after_second_address.structure_generations_published),
        static_cast<unsigned long long>(after_second_address.structure_generations_retired));
}

// i405: a batched build publishes its whole batch in one pass, and a copy writes
// a fresh generation of the destination and retires the one it replaces.
void RunShimBatchAndCopyChecks(ID3D12Device5* device) {
    bvh_gpu::HostDeviceOverride() = device;
    struct Vertex {
        float x, y, z;
    };
    std::vector<Vertex> vertices = {{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}};
    D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
    geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geometry.Triangles.VertexFormat = static_cast<DXGI_FORMAT>(kConsoleFormatR32G32B32Float);
    geometry.Triangles.VertexCount = static_cast<UINT>(vertices.size());
    geometry.Triangles.IndexFormat = DXGI_FORMAT_UNKNOWN;
    geometry.Triangles.VertexBuffer.StartAddress = reinterpret_cast<uint64_t>(vertices.data());
    geometry.Triangles.VertexBuffer.StrideInBytes = sizeof(Vertex);

    ShimBuildDesc builds[2]{};
    for (uint32_t i = 0; i < 2u; ++i) {
        builds[i].dest_va = 0x5F672000ull + static_cast<uint64_t>(i) * 0x1000ull;
        builds[i].inputs.kind = 1u;  // BOTTOM_LEVEL
        builds[i].inputs.flags = 0u;
        builds[i].inputs.num_descs = 1u;
        builds[i].inputs.descs_layout = 0u;  // ARRAY
        builds[i].inputs.descs = reinterpret_cast<uint64_t>(&geometry);
    }
    ShimObject self{};
    self.device = device;

    const bvh_rt::RtDiagnostics before_batch = bvh_rt::RtDiagnosticsSnapshot();
    BwXboxBvhBuildBatchedX(&self, nullptr, 2u, builds);
    SX_REQUIRE(!Removed(device));
    const bvh_rt::RtDiagnostics after_batch = bvh_rt::RtDiagnosticsSnapshot();
    SX_REQUIRE(after_batch.structure_generations_staged - before_batch.structure_generations_staged ==
               2u);
    SX_REQUIRE(
        after_batch.structure_generations_published - before_batch.structure_generations_published ==
        2u);
    SX_REQUIRE(after_batch.structure_publication_batches - before_batch.structure_publication_batches ==
               1u);
    SX_REQUIRE(after_batch.blas_builds_recorded - before_batch.blas_builds_recorded == 2u);

    const bvh_rt::RtDiagnostics before_copy = bvh_rt::RtDiagnosticsSnapshot();
    BwXboxBvhCopyAs(&self, nullptr, builds[0].dest_va, builds[1].dest_va, 0u);  // clone
    SX_REQUIRE(!Removed(device));
    const bvh_rt::RtDiagnostics after_copy = bvh_rt::RtDiagnosticsSnapshot();
    SX_REQUIRE(after_copy.structure_generations_published - before_copy.structure_generations_published ==
               1u);
    SX_REQUIRE(after_copy.structure_generations_retired - before_copy.structure_generations_retired ==
               1u);
    SX_REQUIRE(after_copy.structure_generations_released - before_copy.structure_generations_released ==
               1u);
    SX_REQUIRE(after_copy.structure_publication_batches - before_copy.structure_publication_batches ==
               1u);
    // Issue #751: with the policy armed, a top level whose instance names a
    // bottom level built earlier in the same batch is a valid build: the
    // bottom level's generation is staged but its build generation is only
    // recorded when the batch answers, after the top level's instance check.
    // The same-batch build must not be dropped or counted, and the top level
    // must exist afterwards; a top level naming a structure nothing built is
    // still dropped and counted.
    const char* previous_policy = std::getenv("BLACKWALL_RT_UNBUILT_POLICY");
    const std::string saved_policy = previous_policy ? previous_policy : "";
    _putenv_s("BLACKWALL_RT_UNBUILT_POLICY", "drop");
    blackwall::ResetRtUnbuiltPolicyState();
    {
        constexpr uint64_t kSameBatchBlas = 0x5F674000ull;
        constexpr uint64_t kSameBatchTlas = 0x5F675000ull;
        constexpr uint64_t kUnbuiltTlas = 0x5F676000ull;
        constexpr uint64_t kNeverBuilt = 0x5F67F000ull;
        D3D12_RAYTRACING_INSTANCE_DESC instance{};
        instance.InstanceID = 0u;
        instance.InstanceMask = 0xFFu;
        instance.AccelerationStructure = kSameBatchBlas;
        instance.Transform[0][0] = 1.0f;
        instance.Transform[1][1] = 1.0f;
        instance.Transform[2][2] = 1.0f;

        ShimBuildDesc same_batch[2]{};
        same_batch[0].dest_va = kSameBatchBlas;
        same_batch[0].inputs.kind = 1u;  // BOTTOM_LEVEL
        same_batch[0].inputs.num_descs = 1u;
        same_batch[0].inputs.descs = reinterpret_cast<uint64_t>(&geometry);
        same_batch[1].dest_va = kSameBatchTlas;
        same_batch[1].inputs.kind = 0u;  // TOP_LEVEL
        same_batch[1].inputs.num_descs = 1u;
        same_batch[1].inputs.descs = reinterpret_cast<uint64_t>(&instance);
        BwXboxBvhBuildBatchedX(&self, nullptr, 2u, same_batch);
        SX_REQUIRE(!Removed(device));
        const blackwall::RtUnbuiltCounters same_batch_counters =
            blackwall::RtUnbuiltPolicyCounters();
        SX_REQUIRE(same_batch_counters.drops == 0u);
        SX_REQUIRE(same_batch_counters.clears == 0u);
        SX_REQUIRE(same_batch_counters.builds_seen == 2u);
        uint64_t tlas_bytes = 0;
        SX_REQUIRE(BwXboxBvhSerializeX(&self, kSameBatchTlas, nullptr, 0u, &tlas_bytes) == 0);
        SX_REQUIRE(tlas_bytes > 0u);
        SX_REQUIRE(blackwall::RtBuildGeneration(kSameBatchBlas) != 0u);
        SX_REQUIRE(blackwall::RtBuildGeneration(kSameBatchTlas) != 0u);

        // The armed policy still drops a top level whose instance names a
        // structure nothing built, and counts it.
        D3D12_RAYTRACING_INSTANCE_DESC unbuilt_instance = instance;
        unbuilt_instance.AccelerationStructure = kNeverBuilt;
        ShimBuildDesc unbuilt_tlas{};
        unbuilt_tlas.dest_va = kUnbuiltTlas;
        unbuilt_tlas.inputs.kind = 0u;  // TOP_LEVEL
        unbuilt_tlas.inputs.num_descs = 1u;
        unbuilt_tlas.inputs.descs = reinterpret_cast<uint64_t>(&unbuilt_instance);
        BwXboxBvhBuildBatchedX(&self, nullptr, 1u, &unbuilt_tlas);
        SX_REQUIRE(!Removed(device));
        const blackwall::RtUnbuiltCounters unbuilt_counters =
            blackwall::RtUnbuiltPolicyCounters();
        SX_REQUIRE(unbuilt_counters.drops == 1u);
        SX_REQUIRE(unbuilt_counters.clears == 1u);
        SX_REQUIRE(unbuilt_counters.builds_seen == 2u);
        uint64_t unbuilt_bytes = 0;
        SX_REQUIRE(BwXboxBvhSerializeX(&self, kUnbuiltTlas, nullptr, 0u, &unbuilt_bytes) != 0);
        std::printf("[test_dxr_rt_cache] shim: same-batch BLAS+TLAS kept under drop "
                    "(drops=%llu builds_seen=%llu)\n",
                    static_cast<unsigned long long>(same_batch_counters.drops),
                    static_cast<unsigned long long>(same_batch_counters.builds_seen));
    }
    blackwall::ResetRtUnbuiltPolicyState();
    _putenv_s("BLACKWALL_RT_UNBUILT_POLICY", saved_policy.c_str());

    std::printf("[test_dxr_rt_cache] shim: batch published 2 generations in one pass, copy "
                "wrote a fresh generation\n");
    bvh_gpu::HostDeviceOverride() = nullptr;
}

}  // namespace

int main() {
    // The logic, no device.
    RunCacheChecks();
    RunPoolChecks();
    RunGenerationChecks();
    RunBarrierPlanChecks();
    RunTraversalSiteChecks();
    RunRayNodesChecks();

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
        RunFenceWaitEventChecks(device);
        RunShimDedupChecks(device);
        RunShimBatchAndCopyChecks(device);
    } else {
        blackwall::test::ReportSkippedPart("test_dxr_rt_cache", "live-dxr",
                                           "the device reports no DXR");
        blackwall::test::ReportSkipSummary("test_dxr_rt_cache", 6u, 1u);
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
    RunGenerationChecks();
    RunBarrierPlanChecks();
    blackwall::test::ReportSkippedPart("test_dxr_rt_cache", "live-dxr", "not a Windows host");
    blackwall::test::ReportSkipSummary("test_dxr_rt_cache", 4u, 1u);
    std::printf("[test_dxr_rt_cache] PASSED (logic only, non-Windows)\n");
    return 0;
}

#endif
