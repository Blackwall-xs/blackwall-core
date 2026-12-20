// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #686 - `MipResidencyGuard`: the in-place mip-residency guard for
// streamed textures. Device-free and portable: no graphics adapter, no WARP,
// no `dxil.dll`, no host API behind it.
//
// Issue #764 - the streamed texture residency wiring of that guard behind the
// off-by-default switch BLACKWALL_MIP_RESIDENCY_GUARD: one guard per tracked
// streamed texture, promotion and demotion routed through it with a host
// allocator hook, and the promotions, demotions and out-of-memory refusals
// counted for the shim stats and the pressure report.
//
// The test is not a tautology. The guard is driven through an injected
// allocator and release hook that record every call in order with its exact
// handles, and every check reads values the guard produced (the hook event
// sequence, the resident range, the handles and bytes of every resident mip,
// the generation and the statistics). A guard that swapped the chain before
// every allocation succeeded, released the previous chain during a failed
// promotion or leaked a staged allocation fails the checks; the successful
// promotion paths show the same checks responding to a committed swap. The
// wiring checks drive the same hook through StreamedMipResidency: switch off,
// promotion, no-op, growth, an injected allocator failure on a promotion with
// the previous resident chain kept and the refusal counted, demotion under
// pressure, malformed requests and forget.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>

#include "sx_check.h"

#include "blackwall/gpu/mip_residency_guard.h"
#include "blackwall/gpu/texture_stream_pressure.h"

namespace {

using blackwall::StatusCode;
using blackwall::Status;
using blackwall::gpu::MipAllocationRequest;
using blackwall::gpu::MipAllocationResult;
using blackwall::gpu::MipLevelAllocation;
using blackwall::gpu::MipRange;
using blackwall::gpu::MipResidencyGuard;
using blackwall::gpu::MipResidencySnapshot;
using blackwall::gpu::MipResidencyCounters;
using blackwall::gpu::MipResidencyDecision;
using blackwall::gpu::MipResidencyOutcome;
using blackwall::gpu::MipResidencyPressureReport;
using blackwall::gpu::StreamedMipResidency;

enum class EventKind { kAllocate, kRelease };

struct Event {
    EventKind kind = EventKind::kAllocate;
    uint64_t texture_id = 0;
    uint32_t mip = 0;
    uint64_t bytes = 0;
    uint64_t resource_id = 0;
    uint64_t view_id = 0;
    bool ok = true;
};

// A guard bound to a recording allocator and release hook. Handles are unique
// across every call, so a release that names a handle from the wrong
// generation or the wrong chain is visible in the log.
struct Rig {
    MipResidencyGuard guard;
    std::vector<Event> events;
    uint64_t next_handle = 1;
    int alloc_calls = 0;
    // 0-based allocator call index that answers not ok, or -1 to never fail.
    int fail_on_alloc = -1;
    // 0-based allocator call index that answers ok with a zero resource, or -1.
    int zero_on_alloc = -1;

    Rig() {
        guard.SetAllocator(
            [this](const MipAllocationRequest& request) {
                Event event;
                event.kind = EventKind::kAllocate;
                event.texture_id = request.texture_id;
                event.mip = request.mip;
                event.bytes = request.bytes;
                const int index = alloc_calls++;
                MipAllocationResult result;
                if (index == fail_on_alloc) {
                    event.ok = false;
                    events.push_back(event);
                    return result;
                }
                event.resource_id = next_handle++;
                event.view_id = next_handle++;
                if (index == zero_on_alloc) {
                    event.resource_id = 0;
                }
                events.push_back(event);
                result.ok = true;
                result.resource_id = event.resource_id;
                result.view_id = event.view_id;
                return result;
            },
            [this](uint64_t texture_id, const MipLevelAllocation& allocation) {
                Event event;
                event.kind = EventKind::kRelease;
                event.texture_id = texture_id;
                event.mip = allocation.mip;
                event.bytes = allocation.bytes;
                event.resource_id = allocation.resource_id;
                event.view_id = allocation.view_id;
                events.push_back(event);
            });
    }

    size_t Count(EventKind kind) const {
        size_t count = 0;
        for (const Event& event : events) {
            if (event.kind == kind) {
                ++count;
            }
        }
        return count;
    }

    bool AnyReleaseOf(uint64_t resource_id) const {
        for (const Event& event : events) {
            if (event.kind == EventKind::kRelease && event.resource_id == resource_id) {
                return true;
            }
        }
        return false;
    }
};

MipResidencySnapshot SnapshotOf(const MipResidencyGuard& guard, uint64_t texture_id) {
    MipResidencySnapshot snapshot;
    const Status status = guard.Snapshot(texture_id, &snapshot);
    SX_REQUIRE(status.ok());
    return snapshot;
}

void RequireSameSnapshot(const MipResidencySnapshot& a, const MipResidencySnapshot& b) {
    SX_REQUIRE(a.texture_id == b.texture_id);
    SX_REQUIRE(a.mip_levels == b.mip_levels);
    SX_REQUIRE(a.min_mip == b.min_mip);
    SX_REQUIRE(a.mip_count == b.mip_count);
    SX_REQUIRE(a.generation == b.generation);
    SX_REQUIRE(a.resident.size() == b.resident.size());
    for (size_t i = 0; i < a.resident.size(); ++i) {
        SX_REQUIRE(a.resident[i].mip == b.resident[i].mip);
        SX_REQUIRE(a.resident[i].bytes == b.resident[i].bytes);
        SX_REQUIRE(a.resident[i].resource_id == b.resident[i].resource_id);
        SX_REQUIRE(a.resident[i].view_id == b.resident[i].view_id);
    }
}

const std::vector<uint64_t> kSixMipBytes = {65536, 16384, 4096, 1024, 256, 64};

// Tracking rejects malformed footprints and duplicate ids, and a fresh texture
// starts with an empty resident range.
void TestTrackTextureValidation() {
    MipResidencyGuard guard;
    SX_REQUIRE(guard.TrackTexture(0, {1024, 256}).code == StatusCode::InvalidArgument);
    SX_REQUIRE(guard.TrackTexture(1, {}).code == StatusCode::InvalidArgument);
    SX_REQUIRE(guard.TrackTexture(1, std::vector<uint64_t>(65, 4)).code ==
               StatusCode::InvalidArgument);
    SX_REQUIRE(guard.TrackTexture(1, {1024, 0, 64}).code == StatusCode::InvalidArgument);
    SX_REQUIRE(guard.TextureCount() == 0);

    SX_REQUIRE(guard.TrackTexture(1, {4096, 1024, 256, 64}).ok());
    SX_REQUIRE(guard.TextureCount() == 1);
    SX_REQUIRE(guard.TrackTexture(1, {4096, 1024}).code == StatusCode::InvalidArgument);

    const MipResidencySnapshot snapshot = SnapshotOf(guard, 1);
    SX_REQUIRE(snapshot.texture_id == 1);
    SX_REQUIRE(snapshot.mip_levels == 4);
    SX_REQUIRE(snapshot.min_mip == 0);
    SX_REQUIRE(snapshot.mip_count == 0);
    SX_REQUIRE(snapshot.generation == 0);
    SX_REQUIRE(snapshot.resident.empty());

    MipResidencySnapshot missing;
    SX_REQUIRE(guard.Snapshot(999, &missing).code == StatusCode::NotFound);
    SX_REQUIRE(guard.Snapshot(1, nullptr).code == StatusCode::InvalidArgument);
    SX_REQUIRE(guard.UntrackTexture(999).code == StatusCode::NotFound);
    // Five refused TrackTexture calls plus the refused UntrackTexture call.
    SX_REQUIRE(guard.GetStats().invalid_requests == 6);
}

// Normal promotion and demotion transitions: allocation order, swap order,
// retained handles, generations and counters.
void TestPromotionAndDemotionTransitions() {
    Rig rig;
    SX_REQUIRE(rig.guard.TrackTexture(7, kSixMipBytes).ok());

    // First promotion from an empty residency: mips 0..3 are allocated in
    // ascending order and nothing is released.
    SX_REQUIRE(rig.guard.Promote(7, MipRange{0, 4}).ok());
    SX_REQUIRE(rig.events.size() == 4);
    for (uint32_t mip = 0; mip < 4; ++mip) {
        const Event& event = rig.events[mip];
        SX_REQUIRE(event.kind == EventKind::kAllocate);
        SX_REQUIRE(event.texture_id == 7);
        SX_REQUIRE(event.mip == mip);
        SX_REQUIRE(event.bytes == kSixMipBytes[mip]);
        SX_REQUIRE(event.ok);
    }
    const MipResidencySnapshot chain_a = SnapshotOf(rig.guard, 7);
    SX_REQUIRE(chain_a.min_mip == 0);
    SX_REQUIRE(chain_a.mip_count == 4);
    SX_REQUIRE(chain_a.generation == 1);
    SX_REQUIRE(chain_a.resident.size() == 4);
    for (uint32_t mip = 0; mip < 4; ++mip) {
        SX_REQUIRE(chain_a.resident[mip].mip == mip);
        SX_REQUIRE(chain_a.resident[mip].bytes == kSixMipBytes[mip]);
        SX_REQUIRE(chain_a.resident[mip].resource_id == rig.events[mip].resource_id);
        SX_REQUIRE(chain_a.resident[mip].view_id == rig.events[mip].view_id);
    }

    // Promote to six mips: all six allocations come first, then the four
    // previous chain entries are released with their old handles.
    rig.events.clear();
    SX_REQUIRE(rig.guard.Promote(7, MipRange{0, 6}).ok());
    SX_REQUIRE(rig.events.size() == 10);
    for (uint32_t i = 0; i < 6; ++i) {
        SX_REQUIRE(rig.events[i].kind == EventKind::kAllocate);
        SX_REQUIRE(rig.events[i].mip == i);
    }
    for (uint32_t i = 0; i < 4; ++i) {
        const Event& event = rig.events[6 + i];
        SX_REQUIRE(event.kind == EventKind::kRelease);
        SX_REQUIRE(event.mip == chain_a.resident[i].mip);
        SX_REQUIRE(event.resource_id == chain_a.resident[i].resource_id);
        SX_REQUIRE(event.view_id == chain_a.resident[i].view_id);
    }
    const MipResidencySnapshot chain_b = SnapshotOf(rig.guard, 7);
    SX_REQUIRE(chain_b.min_mip == 0);
    SX_REQUIRE(chain_b.mip_count == 6);
    SX_REQUIRE(chain_b.generation == 2);
    SX_REQUIRE(chain_b.resident.size() == 6);
    for (uint32_t mip = 0; mip < 6; ++mip) {
        SX_REQUIRE(chain_b.resident[mip].mip == mip);
        SX_REQUIRE(chain_b.resident[mip].bytes == kSixMipBytes[mip]);
        SX_REQUIRE(chain_b.resident[mip].resource_id == rig.events[mip].resource_id);
        SX_REQUIRE(chain_b.resident[mip].view_id == rig.events[mip].view_id);
        if (mip < 4) {
            SX_REQUIRE(chain_b.resident[mip].resource_id !=
                       chain_a.resident[mip].resource_id);
        }
    }

    // Demote to mips 1..4: mips 0 and 5 are released, the retained mips keep
    // their handles and bytes, and no allocation is made.
    rig.events.clear();
    SX_REQUIRE(rig.guard.Demote(7, MipRange{1, 4}).ok());
    SX_REQUIRE(rig.Count(EventKind::kAllocate) == 0);
    SX_REQUIRE(rig.events.size() == 2);
    SX_REQUIRE(rig.events[0].kind == EventKind::kRelease);
    SX_REQUIRE(rig.events[0].mip == 0);
    SX_REQUIRE(rig.events[0].resource_id == chain_b.resident[0].resource_id);
    SX_REQUIRE(rig.events[1].kind == EventKind::kRelease);
    SX_REQUIRE(rig.events[1].mip == 5);
    SX_REQUIRE(rig.events[1].resource_id == chain_b.resident[5].resource_id);
    const MipResidencySnapshot demoted = SnapshotOf(rig.guard, 7);
    SX_REQUIRE(demoted.min_mip == 1);
    SX_REQUIRE(demoted.mip_count == 4);
    SX_REQUIRE(demoted.generation == 3);
    SX_REQUIRE(demoted.resident.size() == 4);
    for (uint32_t i = 0; i < 4; ++i) {
        SX_REQUIRE(demoted.resident[i].mip == 1 + i);
        SX_REQUIRE(demoted.resident[i].bytes == chain_b.resident[1 + i].bytes);
        SX_REQUIRE(demoted.resident[i].resource_id ==
                   chain_b.resident[1 + i].resource_id);
        SX_REQUIRE(demoted.resident[i].view_id == chain_b.resident[1 + i].view_id);
    }

    // The same range again is a counted no-op with no hook call.
    rig.events.clear();
    SX_REQUIRE(rig.guard.Demote(7, MipRange{1, 4}).ok());
    SX_REQUIRE(rig.events.empty());
    RequireSameSnapshot(demoted, SnapshotOf(rig.guard, 7));
    SX_REQUIRE(rig.guard.GetStats().no_op_requests == 1);

    // The wrong verb is refused: Promote cannot shrink, Demote cannot add;
    // the range already resident is a no-op for Promote too.
    rig.events.clear();
    SX_REQUIRE(rig.guard.Promote(7, MipRange{2, 2}).code == StatusCode::InvalidArgument);
    SX_REQUIRE(rig.guard.Demote(7, MipRange{0, 4}).code == StatusCode::InvalidArgument);
    SX_REQUIRE(rig.guard.Promote(7, MipRange{1, 4}).ok());
    SX_REQUIRE(rig.events.empty());
    RequireSameSnapshot(demoted, SnapshotOf(rig.guard, 7));

    // A second demotion trims both ends and keeps the middle handles.
    rig.events.clear();
    SX_REQUIRE(rig.guard.Demote(7, MipRange{2, 2}).ok());
    SX_REQUIRE(rig.Count(EventKind::kAllocate) == 0);
    SX_REQUIRE(rig.events.size() == 2);
    SX_REQUIRE(rig.events[0].mip == 1);
    SX_REQUIRE(rig.events[0].resource_id == chain_b.resident[1].resource_id);
    SX_REQUIRE(rig.events[1].mip == 4);
    SX_REQUIRE(rig.events[1].resource_id == chain_b.resident[4].resource_id);
    const MipResidencySnapshot narrowed = SnapshotOf(rig.guard, 7);
    SX_REQUIRE(narrowed.min_mip == 2);
    SX_REQUIRE(narrowed.mip_count == 2);
    SX_REQUIRE(narrowed.generation == 4);
    SX_REQUIRE(narrowed.resident.size() == 2);
    SX_REQUIRE(narrowed.resident[0].mip == 2);
    SX_REQUIRE(narrowed.resident[0].resource_id == chain_b.resident[2].resource_id);
    SX_REQUIRE(narrowed.resident[1].mip == 3);
    SX_REQUIRE(narrowed.resident[1].resource_id == chain_b.resident[3].resource_id);

    const blackwall::gpu::MipResidencyStats stats = rig.guard.GetStats();
    SX_REQUIRE(stats.promotions == 2);
    SX_REQUIRE(stats.demotions == 2);
    SX_REQUIRE(stats.no_op_requests == 2);
    SX_REQUIRE(stats.allocations == 10);
    SX_REQUIRE(stats.allocation_failures == 0);
    SX_REQUIRE(stats.rollbacks == 0);
    SX_REQUIRE(stats.rolled_back_allocations == 0);
    SX_REQUIRE(stats.released_mips == 8);
    SX_REQUIRE(stats.invalid_requests == 2);
}

// A simulated VRAM OOM in the middle of a promotion keeps the previous chain
// intact, releases only the staged allocation and leaves the previous chain
// usable for later transitions.
void TestPromotionOomKeepsPreviousChain() {
    Rig rig;
    SX_REQUIRE(rig.guard.TrackTexture(11, kSixMipBytes).ok());
    SX_REQUIRE(rig.guard.Promote(11, MipRange{0, 3}).ok());
    const MipResidencySnapshot chain_a = SnapshotOf(rig.guard, 11);
    SX_REQUIRE(rig.alloc_calls == 3);

    // Fail on the second allocation of the promotion (mip 1): mip 0 is staged
    // and must be rolled back, and the previous chain must not be touched.
    rig.events.clear();
    rig.fail_on_alloc = rig.alloc_calls + 1;
    const Status oom = rig.guard.Promote(11, MipRange{0, 5});
    SX_REQUIRE(oom.code == StatusCode::OutOfMemory);
    SX_REQUIRE(rig.events.size() == 3);
    SX_REQUIRE(rig.events[0].kind == EventKind::kAllocate);
    SX_REQUIRE(rig.events[0].mip == 0);
    SX_REQUIRE(rig.events[0].ok);
    SX_REQUIRE(rig.events[1].kind == EventKind::kAllocate);
    SX_REQUIRE(rig.events[1].mip == 1);
    SX_REQUIRE(!rig.events[1].ok);
    SX_REQUIRE(rig.events[2].kind == EventKind::kRelease);
    SX_REQUIRE(rig.events[2].mip == 0);
    SX_REQUIRE(rig.events[2].resource_id == rig.events[0].resource_id);
    SX_REQUIRE(rig.events[2].view_id == rig.events[0].view_id);
    // The staged handles differ from every active handle, and no active
    // handle was released.
    for (const MipLevelAllocation& allocation : chain_a.resident) {
        SX_REQUIRE(rig.events[2].resource_id != allocation.resource_id);
        SX_REQUIRE(!rig.AnyReleaseOf(allocation.resource_id));
    }
    RequireSameSnapshot(chain_a, SnapshotOf(rig.guard, 11));
    blackwall::gpu::MipResidencyStats stats = rig.guard.GetStats();
    SX_REQUIRE(stats.promotions == 1);
    SX_REQUIRE(stats.allocations == 4);
    SX_REQUIRE(stats.allocation_failures == 1);
    SX_REQUIRE(stats.rollbacks == 1);
    SX_REQUIRE(stats.rolled_back_allocations == 1);
    SX_REQUIRE(stats.released_mips == 0);

    // Failure on the first allocation stages nothing and releases nothing.
    rig.events.clear();
    rig.fail_on_alloc = rig.alloc_calls;
    SX_REQUIRE(rig.guard.Promote(11, MipRange{0, 5}).code == StatusCode::OutOfMemory);
    SX_REQUIRE(rig.events.size() == 1);
    SX_REQUIRE(rig.events[0].kind == EventKind::kAllocate);
    SX_REQUIRE(rig.events[0].mip == 0);
    SX_REQUIRE(!rig.events[0].ok);
    SX_REQUIRE(rig.Count(EventKind::kRelease) == 0);
    RequireSameSnapshot(chain_a, SnapshotOf(rig.guard, 11));
    stats = rig.guard.GetStats();
    SX_REQUIRE(stats.allocation_failures == 2);
    SX_REQUIRE(stats.rollbacks == 2);
    SX_REQUIRE(stats.rolled_back_allocations == 1);
    SX_REQUIRE(stats.allocations == 4);

    // A malformed answer (ok with a zero handle) also rolls back.
    rig.events.clear();
    rig.fail_on_alloc = -1;
    rig.zero_on_alloc = rig.alloc_calls + 1;
    SX_REQUIRE(rig.guard.Promote(11, MipRange{0, 5}).code == StatusCode::InvalidArgument);
    SX_REQUIRE(rig.events.size() == 3);
    SX_REQUIRE(rig.events[0].kind == EventKind::kAllocate);
    SX_REQUIRE(rig.events[0].ok);
    SX_REQUIRE(rig.events[1].kind == EventKind::kAllocate);
    SX_REQUIRE(rig.events[1].mip == 1);
    SX_REQUIRE(rig.events[1].resource_id == 0);
    SX_REQUIRE(rig.events[2].kind == EventKind::kRelease);
    SX_REQUIRE(rig.events[2].mip == 0);
    SX_REQUIRE(rig.events[2].resource_id == rig.events[0].resource_id);
    RequireSameSnapshot(chain_a, SnapshotOf(rig.guard, 11));
    stats = rig.guard.GetStats();
    SX_REQUIRE(stats.allocation_failures == 3);
    SX_REQUIRE(stats.rollbacks == 3);
    SX_REQUIRE(stats.rolled_back_allocations == 2);
    SX_REQUIRE(stats.allocations == 5);

    // The previous chain is still owned and usable: demote it, then promote
    // it again with a healthy allocator.
    rig.events.clear();
    rig.zero_on_alloc = -1;
    SX_REQUIRE(rig.guard.Demote(11, MipRange{1, 2}).ok());
    SX_REQUIRE(rig.events.size() == 1);
    SX_REQUIRE(rig.events[0].kind == EventKind::kRelease);
    SX_REQUIRE(rig.events[0].mip == 0);
    SX_REQUIRE(rig.events[0].resource_id == chain_a.resident[0].resource_id);
    const MipResidencySnapshot retained = SnapshotOf(rig.guard, 11);
    SX_REQUIRE(retained.min_mip == 1);
    SX_REQUIRE(retained.mip_count == 2);
    SX_REQUIRE(retained.generation == 2);
    SX_REQUIRE(retained.resident.size() == 2);
    SX_REQUIRE(retained.resident[0].resource_id == chain_a.resident[1].resource_id);
    SX_REQUIRE(retained.resident[1].resource_id == chain_a.resident[2].resource_id);

    rig.events.clear();
    SX_REQUIRE(rig.guard.Promote(11, MipRange{0, 4}).ok());
    SX_REQUIRE(rig.events.size() == 6);
    for (uint32_t i = 0; i < 4; ++i) {
        SX_REQUIRE(rig.events[i].kind == EventKind::kAllocate);
        SX_REQUIRE(rig.events[i].mip == i);
    }
    SX_REQUIRE(rig.events[4].kind == EventKind::kRelease);
    SX_REQUIRE(rig.events[4].resource_id == chain_a.resident[1].resource_id);
    SX_REQUIRE(rig.events[5].kind == EventKind::kRelease);
    SX_REQUIRE(rig.events[5].resource_id == chain_a.resident[2].resource_id);
    const MipResidencySnapshot promoted = SnapshotOf(rig.guard, 11);
    SX_REQUIRE(promoted.min_mip == 0);
    SX_REQUIRE(promoted.mip_count == 4);
    SX_REQUIRE(promoted.generation == 3);
    SX_REQUIRE(promoted.resident.size() == 4);
    for (uint32_t mip = 0; mip < 4; ++mip) {
        SX_REQUIRE(promoted.resident[mip].resource_id == rig.events[mip].resource_id);
    }

    // A failed first promotion on a texture with no resident chain leaves the
    // texture with no resident mips and generation 0.
    SX_REQUIRE(rig.guard.TrackTexture(12, {4096, 1024, 256, 64}).ok());
    rig.events.clear();
    rig.fail_on_alloc = rig.alloc_calls;
    SX_REQUIRE(rig.guard.Promote(12, MipRange{0, 2}).code == StatusCode::OutOfMemory);
    SX_REQUIRE(rig.events.size() == 1);
    SX_REQUIRE(!rig.events[0].ok);
    const MipResidencySnapshot empty = SnapshotOf(rig.guard, 12);
    SX_REQUIRE(empty.mip_levels == 4);
    SX_REQUIRE(empty.min_mip == 0);
    SX_REQUIRE(empty.mip_count == 0);
    SX_REQUIRE(empty.generation == 0);
    SX_REQUIRE(empty.resident.empty());
    rig.fail_on_alloc = -1;
    SX_REQUIRE(rig.guard.Promote(12, MipRange{0, 2}).ok());
    const MipResidencySnapshot recovered = SnapshotOf(rig.guard, 12);
    SX_REQUIRE(recovered.min_mip == 0);
    SX_REQUIRE(recovered.mip_count == 2);
    SX_REQUIRE(recovered.generation == 1);
    SX_REQUIRE(recovered.resident.size() == 2);
}

// Out-of-bounds and malformed parameters are refused cleanly with no state
// change and no hook call.
void TestInvalidRangeAndOutOfBounds() {
    Rig rig;
    SX_REQUIRE(rig.guard.TrackTexture(20, {4096, 1024, 256, 64}).ok());
    const MipResidencySnapshot initial = SnapshotOf(rig.guard, 20);

    const auto expect_refused = [&rig](StatusCode expected,
                                       const std::function<Status()>& call) {
        const uint64_t before = rig.guard.GetStats().invalid_requests;
        const Status status = call();
        SX_REQUIRE(status.code == expected);
        SX_REQUIRE(rig.guard.GetStats().invalid_requests == before + 1);
    };

    const uint64_t max_u32 = 0xFFFFFFFFull;
    // Zero mip count.
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.Promote(20, MipRange{0, 0}); });
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.Demote(20, MipRange{0, 0}); });
    // Start at or past the texture's mip levels.
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.Promote(20, MipRange{4, 1}); });
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.Promote(20, MipRange{static_cast<uint32_t>(max_u32), 1}); });
    // End past the texture's mip levels, including overflow attempts.
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.Promote(20, MipRange{3, 2}); });
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.Promote(20, MipRange{0, 5}); });
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.Promote(20, MipRange{3, static_cast<uint32_t>(max_u32)}); });
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.Demote(20, MipRange{2, 3}); });
    // Demote on a texture with no resident chain.
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.Demote(20, MipRange{0, 2}); });
    // Unknown textures.
    expect_refused(StatusCode::NotFound,
                   [&] { return rig.guard.Promote(999, MipRange{0, 2}); });
    expect_refused(StatusCode::NotFound,
                   [&] { return rig.guard.Demote(999, MipRange{0, 2}); });
    expect_refused(StatusCode::NotFound, [&] { return rig.guard.UntrackTexture(999); });
    // Dead track requests.
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.TrackTexture(0, {1024, 256}); });
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.TrackTexture(21, {}); });
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.TrackTexture(21, std::vector<uint64_t>(33, 4)); });
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.TrackTexture(21, {1024, 0, 64}); });
    expect_refused(StatusCode::InvalidArgument,
                   [&] { return rig.guard.TrackTexture(20, {4096, 1024}); });

    SX_REQUIRE(rig.events.empty());
    SX_REQUIRE(rig.guard.TextureCount() == 1);
    RequireSameSnapshot(initial, SnapshotOf(rig.guard, 20));
    const blackwall::gpu::MipResidencyStats stats = rig.guard.GetStats();
    SX_REQUIRE(stats.promotions == 0);
    SX_REQUIRE(stats.demotions == 0);
    SX_REQUIRE(stats.allocations == 0);
    SX_REQUIRE(stats.released_mips == 0);

    MipResidencySnapshot missing;
    SX_REQUIRE(rig.guard.Snapshot(999, &missing).code == StatusCode::NotFound);
    SX_REQUIRE(rig.guard.Snapshot(20, nullptr).code == StatusCode::InvalidArgument);

    // A promotion with no allocator hook bound fails closed.
    MipResidencyGuard unbound;
    SX_REQUIRE(unbound.TrackTexture(30, {4096, 1024}).ok());
    SX_REQUIRE(unbound.Promote(30, MipRange{0, 2}).code == StatusCode::InvalidArgument);
    SX_REQUIRE(SnapshotOf(unbound, 30).resident.empty());
    SX_REQUIRE(unbound.GetStats().invalid_requests == 1);

    // Unbinding the hooks after a promotion makes demotion and untrack of a
    // resident chain fail closed instead of leaking it.
    SX_REQUIRE(rig.guard.Promote(20, MipRange{0, 2}).ok());
    const MipResidencySnapshot resident = SnapshotOf(rig.guard, 20);
    rig.guard.SetAllocator(nullptr, nullptr);
    SX_REQUIRE(rig.guard.Demote(20, MipRange{1, 1}).code == StatusCode::InvalidArgument);
    SX_REQUIRE(rig.guard.UntrackTexture(20).code == StatusCode::InvalidArgument);
    RequireSameSnapshot(resident, SnapshotOf(rig.guard, 20));
}

// Untracking releases every resident mip with its active handle, and an empty
// texture untracks with no hook call.
void TestUntrackReleasesResidentChain() {
    Rig rig;
    SX_REQUIRE(rig.guard.TrackTexture(40, kSixMipBytes).ok());
    SX_REQUIRE(rig.guard.Promote(40, MipRange{0, 3}).ok());
    const MipResidencySnapshot chain = SnapshotOf(rig.guard, 40);
    rig.events.clear();

    SX_REQUIRE(rig.guard.UntrackTexture(40).ok());
    SX_REQUIRE(rig.events.size() == 3);
    for (uint32_t mip = 0; mip < 3; ++mip) {
        SX_REQUIRE(rig.events[mip].kind == EventKind::kRelease);
        SX_REQUIRE(rig.events[mip].mip == mip);
        SX_REQUIRE(rig.events[mip].resource_id == chain.resident[mip].resource_id);
        SX_REQUIRE(rig.events[mip].view_id == chain.resident[mip].view_id);
    }
    SX_REQUIRE(rig.guard.TextureCount() == 0);
    MipResidencySnapshot missing;
    SX_REQUIRE(rig.guard.Snapshot(40, &missing).code == StatusCode::NotFound);
    SX_REQUIRE(rig.guard.GetStats().released_mips == 3);

    rig.events.clear();
    SX_REQUIRE(rig.guard.TrackTexture(41, {1024, 256}).ok());
    SX_REQUIRE(rig.guard.UntrackTexture(41).ok());
    SX_REQUIRE(rig.events.empty());
    SX_REQUIRE(rig.guard.GetStats().released_mips == 3);
}

// ---------------------------------------------------------------------------
// Issue #764: the streamed texture residency wiring
// ---------------------------------------------------------------------------

void SetMipSwitch(const char* value) {
#if defined(_MSC_VER)
    _putenv_s(blackwall::gpu::kMipResidencyGuardEnvVar, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(blackwall::gpu::kMipResidencyGuardEnvVar);
    } else {
        setenv(blackwall::gpu::kMipResidencyGuardEnvVar, value, 1);
    }
#endif
}

// The host allocator hook the wiring binds for a test: every successful
// allocation takes unique handles, and an absolute call index can inject an
// allocator refusal or a malformed zero-handle answer.
struct HostRig {
    std::vector<MipAllocationRequest> requests;
    std::vector<uint64_t> granted_resources;
    std::vector<MipLevelAllocation> releases;
    uint64_t next_handle = 1;
    int alloc_calls = 0;
    int fail_on_alloc = -1;
    int zero_on_alloc = -1;

    void Bind(StreamedMipResidency& residency) {
        residency.SetHostAllocator(
            [this](const MipAllocationRequest& request) {
                requests.push_back(request);
                const int index = alloc_calls++;
                MipAllocationResult result;
                if (index == fail_on_alloc) {
                    return result;  // ok false: a host allocation failure
                }
                result.ok = true;
                result.resource_id = next_handle++;
                result.view_id = index == zero_on_alloc ? 0 : next_handle++;
                if (result.view_id != 0) {
                    granted_resources.push_back(result.resource_id);
                }
                return result;
            },
            [this](uint64_t, const MipLevelAllocation& allocation) {
                releases.push_back(allocation);
            });
    }

    bool ReleasedSince(size_t from, uint64_t resource_id) const {
        for (size_t i = from; i < releases.size(); ++i) {
            if (releases[i].resource_id == resource_id) {
                return true;
            }
        }
        return false;
    }
};

void TestResidencySwitchAndOffPath() {
    SX_REQUIRE(!blackwall::gpu::MipResidencyGuardSwitchIsOn(nullptr));
    SX_REQUIRE(!blackwall::gpu::MipResidencyGuardSwitchIsOn(""));
    SX_REQUIRE(blackwall::gpu::MipResidencyGuardSwitchIsOn("1"));
    SX_REQUIRE(!blackwall::gpu::MipResidencyGuardSwitchIsOn("0"));
    SX_REQUIRE(!blackwall::gpu::MipResidencyGuardSwitchIsOn("true"));
    SX_REQUIRE(!blackwall::gpu::MipResidencyGuardSwitchIsOn("on"));
    SX_REQUIRE(!blackwall::gpu::MipResidencyGuardSwitchIsOn(" 1"));
    SX_REQUIRE(!blackwall::gpu::MipResidencyGuardSwitchIsOn("1 "));
    SX_REQUIRE(!blackwall::gpu::MipResidencyGuardSwitchIsOn("11"));

    SetMipSwitch(nullptr);
    SX_REQUIRE(!blackwall::gpu::MipResidencyGuardEnabled());
    SetMipSwitch("0");
    SX_REQUIRE(!blackwall::gpu::MipResidencyGuardEnabled());
    SetMipSwitch("1");
    SX_REQUIRE(blackwall::gpu::MipResidencyGuardEnabled());

    // Switch off: every residency request answers kDisabled, nothing is
    // tracked, no host hook is called and every counter stays at zero.
    SetMipSwitch(nullptr);
    StreamedMipResidency residency;
    HostRig rig;
    rig.Bind(residency);
    SX_REQUIRE(!residency.ObserveSwitch());
    SX_REQUIRE(!residency.Enabled());
    const MipResidencyDecision off =
        residency.RequestResidency(100, kSixMipBytes, {0, 1}, false);
    SX_REQUIRE(off.outcome == MipResidencyOutcome::kDisabled);
    SX_REQUIRE(off.resident.mip_count == 0);
    SX_REQUIRE(!off.promoted && !off.demoted);
    SX_REQUIRE(residency.TrackedTextureCount() == 0);
    SX_REQUIRE(rig.requests.empty());
    SX_REQUIRE(rig.releases.empty());
    MipResidencyCounters counters = residency.GetCounters();
    SX_REQUIRE(counters.promotions == 0);
    SX_REQUIRE(counters.demotions == 0);
    SX_REQUIRE(counters.oom_refusals == 0);
    SX_REQUIRE(counters.invalid_refusals == 0);
    SX_REQUIRE(!residency.ForgetTexture(100));
    blackwall::gpu::MipRange range{};
    SX_REQUIRE(!residency.ResidentRange(100, &range));

    // Switching on arms the same object; switching off releases what it
    // tracked and leaves the residency path unchanged again.
    SetMipSwitch("1");
    SX_REQUIRE(residency.ObserveSwitch());
    const MipResidencyDecision on =
        residency.RequestResidency(100, kSixMipBytes, {0, 1}, false);
    SX_REQUIRE(on.outcome == MipResidencyOutcome::kAdmitted);
    SX_REQUIRE(on.promoted);
    SX_REQUIRE(residency.TrackedTextureCount() == 1);
    SX_REQUIRE(rig.requests.size() == 2);
    SX_REQUIRE(rig.granted_resources.size() == 2);
    SetMipSwitch(nullptr);
    SX_REQUIRE(!residency.ObserveSwitch());
    SX_REQUIRE(residency.TrackedTextureCount() == 0);
    SX_REQUIRE(rig.releases.size() == 2);
    SX_REQUIRE(rig.releases[0].mip == 0);
    SX_REQUIRE(rig.releases[0].resource_id == rig.granted_resources[0]);
    SX_REQUIRE(rig.releases[1].mip == 1);
    SX_REQUIRE(rig.releases[1].resource_id == rig.granted_resources[1]);
    counters = residency.GetCounters();
    SX_REQUIRE(counters.promotions == 1);  // the counters stay cumulative
    SX_REQUIRE(!residency.ResidentRange(100, &range));
    SetMipSwitch(nullptr);
}

void TestResidencyPromotionAndInjectedOom() {
    SetMipSwitch("1");
    StreamedMipResidency residency;
    HostRig rig;
    rig.Bind(residency);
    SX_REQUIRE(residency.ObserveSwitch());

    // First promotion: mips 0..2 are staged through the host allocator hook.
    MipResidencyDecision d =
        residency.RequestResidency(300, kSixMipBytes, {0, 1, 2}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kAdmitted);
    SX_REQUIRE(d.promoted && !d.demoted);
    SX_REQUIRE(d.resident.min_mip == 0 && d.resident.mip_count == 3);
    SX_REQUIRE(rig.requests.size() == 3);
    for (uint32_t mip = 0; mip < 3; ++mip) {
        SX_REQUIRE(rig.requests[mip].texture_id == 300);
        SX_REQUIRE(rig.requests[mip].mip == mip);
        SX_REQUIRE(rig.requests[mip].mip_levels == 6);
        SX_REQUIRE(rig.requests[mip].bytes == kSixMipBytes[mip]);
    }
    SX_REQUIRE(rig.releases.empty());
    SX_REQUIRE(residency.GetCounters().promotions == 1);

    // A write inside the resident range is an un-counted no-op with no hook
    // call and no new allocation.
    d = residency.RequestResidency(300, kSixMipBytes, {1}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kAdmitted);
    SX_REQUIRE(!d.promoted && !d.demoted);
    SX_REQUIRE(d.resident.min_mip == 0 && d.resident.mip_count == 3);
    SX_REQUIRE(rig.requests.size() == 3);
    SX_REQUIRE(rig.releases.empty());
    SX_REQUIRE(residency.GetCounters().promotions == 1);

    // Growth to mips 0..4: the whole target chain is staged, then the previous
    // three resident mips are released with their own handles after the swap.
    const uint64_t chain_a[3] = {rig.granted_resources[0], rig.granted_resources[1],
                                 rig.granted_resources[2]};
    d = residency.RequestResidency(300, kSixMipBytes, {3, 4}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kAdmitted);
    SX_REQUIRE(d.promoted);
    SX_REQUIRE(d.resident.min_mip == 0 && d.resident.mip_count == 5);
    SX_REQUIRE(rig.requests.size() == 8);
    SX_REQUIRE(rig.releases.size() == 3);
    for (uint32_t mip = 0; mip < 3; ++mip) {
        SX_REQUIRE(rig.releases[mip].mip == mip);
        SX_REQUIRE(rig.releases[mip].resource_id == chain_a[mip]);
        SX_REQUIRE(rig.releases[mip].bytes == kSixMipBytes[mip]);
    }
    SX_REQUIRE(residency.GetCounters().promotions == 2);
    const uint64_t chain_b[5] = {rig.granted_resources[3], rig.granted_resources[4],
                                 rig.granted_resources[5], rig.granted_resources[6],
                                 rig.granted_resources[7]};

    // Injected allocator failure on the third allocation of the promotion to
    // mips 0..5: the two staged allocations are rolled back, the previous five
    // resident mips keep their range, handles, bytes and generation, and the
    // refusal is counted as an out-of-memory refusal.
    rig.fail_on_alloc = rig.alloc_calls + 2;
    const size_t requests_before = rig.requests.size();
    const size_t releases_before = rig.releases.size();
    d = residency.RequestResidency(300, kSixMipBytes, {5}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kRefusedOutOfMemory);
    SX_REQUIRE(!d.promoted && !d.demoted);
    SX_REQUIRE(d.resident.min_mip == 0 && d.resident.mip_count == 5);
    SX_REQUIRE(rig.requests.size() == requests_before + 3);
    SX_REQUIRE(rig.requests[requests_before].mip == 0);
    SX_REQUIRE(rig.requests[requests_before + 1].mip == 1);
    SX_REQUIRE(rig.requests[requests_before + 2].mip == 2);
    SX_REQUIRE(rig.releases.size() == releases_before + 2);
    SX_REQUIRE(rig.releases[releases_before].mip == 1);
    SX_REQUIRE(rig.releases[releases_before + 1].mip == 0);
    SX_REQUIRE(rig.releases[releases_before].resource_id == rig.granted_resources[9]);
    SX_REQUIRE(rig.releases[releases_before + 1].resource_id == rig.granted_resources[8]);
    for (uint32_t mip = 0; mip < 5; ++mip) {
        SX_REQUIRE(!rig.ReleasedSince(releases_before, chain_b[mip]));
    }
    MipResidencyCounters counters = residency.GetCounters();
    SX_REQUIRE(counters.promotions == 2);
    SX_REQUIRE(counters.demotions == 0);
    SX_REQUIRE(counters.oom_refusals == 1);
    blackwall::gpu::MipRange range{};
    SX_REQUIRE(residency.ResidentRange(300, &range));
    SX_REQUIRE(range.min_mip == 0 && range.mip_count == 5);

    // The retained chain is still owned and usable: the same write with a
    // healthy allocator promotes to mips 0..5 and releases the old chain.
    rig.fail_on_alloc = -1;
    const size_t allocs_before = rig.requests.size();
    const size_t releases_before_retry = rig.releases.size();
    d = residency.RequestResidency(300, kSixMipBytes, {5}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kAdmitted);
    SX_REQUIRE(d.promoted);
    SX_REQUIRE(d.resident.min_mip == 0 && d.resident.mip_count == 6);
    SX_REQUIRE(rig.requests.size() == allocs_before + 6);
    SX_REQUIRE(rig.releases.size() == releases_before_retry + 5);
    for (uint32_t mip = 0; mip < 5; ++mip) {
        SX_REQUIRE(rig.releases[releases_before_retry + mip].resource_id == chain_b[mip]);
    }
    counters = residency.GetCounters();
    SX_REQUIRE(counters.promotions == 3);
    SX_REQUIRE(counters.oom_refusals == 1);
    SetMipSwitch(nullptr);
}

void TestResidencyDemotionAndPressureReport() {
    SetMipSwitch("1");
    StreamedMipResidency residency;
    HostRig rig;
    rig.Bind(residency);
    SX_REQUIRE(residency.ObserveSwitch());

    MipResidencyDecision d = residency.RequestResidency(400, kSixMipBytes, {0, 1, 2, 3}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kAdmitted);
    SX_REQUIRE(d.resident.min_mip == 0 && d.resident.mip_count == 4);
    const uint64_t chain[4] = {rig.granted_resources[0], rig.granted_resources[1],
                               rig.granted_resources[2], rig.granted_resources[3]};
    const size_t requests_before = rig.requests.size();
    const size_t releases_before = rig.releases.size();

    // Under pressure (allow_demote) a write to mip 2 demotes the chain to that
    // mip: mips 0, 1 and 3 are released with their active handles, mip 2 keeps
    // its handle, and the demotion allocates nothing.
    d = residency.RequestResidency(400, kSixMipBytes, {2}, true);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kAdmitted);
    SX_REQUIRE(d.demoted && !d.promoted);
    SX_REQUIRE(d.resident.min_mip == 2 && d.resident.mip_count == 1);
    SX_REQUIRE(rig.requests.size() == requests_before);
    SX_REQUIRE(rig.releases.size() == releases_before + 3);
    SX_REQUIRE(rig.releases[releases_before].mip == 0);
    SX_REQUIRE(rig.releases[releases_before].resource_id == chain[0]);
    SX_REQUIRE(rig.releases[releases_before + 1].mip == 1);
    SX_REQUIRE(rig.releases[releases_before + 1].resource_id == chain[1]);
    SX_REQUIRE(rig.releases[releases_before + 2].mip == 3);
    SX_REQUIRE(rig.releases[releases_before + 2].resource_id == chain[3]);
    SX_REQUIRE(!rig.ReleasedSince(releases_before, chain[2]));
    SX_REQUIRE(residency.GetCounters().demotions == 1);

    // Without allow_demote a write that adds mips promotes from the retained
    // chain instead of narrowing it.
    d = residency.RequestResidency(400, kSixMipBytes, {0, 1}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kAdmitted);
    SX_REQUIRE(d.promoted && !d.demoted);
    SX_REQUIRE(d.resident.min_mip == 0 && d.resident.mip_count == 3);
    SX_REQUIRE(rig.requests.size() == requests_before + 3);
    SX_REQUIRE(residency.GetCounters().promotions == 2);
    SX_REQUIRE(residency.GetCounters().demotions == 1);
    SX_REQUIRE(residency.GetCounters().oom_refusals == 0);

    // The pressure report carries the promotions, demotions and out-of-memory
    // refusals the wiring counted.
    MipResidencyPressureReport report;
    report.active = true;
    report.level = blackwall::gpu::VramPressureLevel::kHigh;
    report.promotions = residency.GetCounters().promotions;
    report.demotions = residency.GetCounters().demotions;
    report.out_of_memory_refusals = residency.GetCounters().oom_refusals;
    SX_REQUIRE(blackwall::gpu::FormatMipResidencyPressureReport(report) ==
               "active=1 level=high promotions=2 demotions=1 oom_refusals=0");
    MipResidencyPressureReport idle;
    SX_REQUIRE(blackwall::gpu::FormatMipResidencyPressureReport(idle) ==
               "active=0 level=none promotions=0 demotions=0 oom_refusals=0");
    SetMipSwitch(nullptr);
}

void TestResidencyInvalidRefusalsAndForget() {
    SetMipSwitch("1");
    StreamedMipResidency residency;
    HostRig rig;
    rig.Bind(residency);
    SX_REQUIRE(residency.ObserveSwitch());

    // Malformed requests are refused with no hook call and nothing tracked.
    SX_REQUIRE(residency.RequestResidency(0, kSixMipBytes, {0}, false).outcome ==
               MipResidencyOutcome::kRefusedInvalid);
    SX_REQUIRE(residency.RequestResidency(500, {}, {0}, false).outcome ==
               MipResidencyOutcome::kRefusedInvalid);
    SX_REQUIRE(residency.RequestResidency(500, kSixMipBytes, {}, false).outcome ==
               MipResidencyOutcome::kRefusedInvalid);
    SX_REQUIRE(residency.RequestResidency(500, kSixMipBytes, {6}, false).outcome ==
               MipResidencyOutcome::kRefusedInvalid);
    SX_REQUIRE(residency.RequestResidency(500, {1024, 0, 64}, {0}, false).outcome ==
               MipResidencyOutcome::kRefusedInvalid);
    SX_REQUIRE(rig.requests.empty());
    SX_REQUIRE(residency.TrackedTextureCount() == 0);
    SX_REQUIRE(residency.GetCounters().invalid_refusals == 5);
    SX_REQUIRE(residency.GetCounters().promotions == 0);

    // Track and promote; a changed footprint for the tracked texture is refused
    // and the resident chain stays whole.
    MipResidencyDecision d = residency.RequestResidency(500, kSixMipBytes, {0, 1}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kAdmitted);
    SX_REQUIRE(d.resident.min_mip == 0 && d.resident.mip_count == 2);
    const size_t requests_before = rig.requests.size();
    d = residency.RequestResidency(500, {1024, 512, 256, 128, 64, 32}, {2}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kRefusedInvalid);
    SX_REQUIRE(rig.requests.size() == requests_before);
    SX_REQUIRE(residency.GetCounters().invalid_refusals == 6);
    blackwall::gpu::MipRange range{};
    SX_REQUIRE(residency.ResidentRange(500, &range));
    SX_REQUIRE(range.min_mip == 0 && range.mip_count == 2);

    // A malformed host answer (ok with a zero view handle) fails the promotion
    // closed: the staged allocation is rolled back and nothing stays resident.
    rig.zero_on_alloc = rig.alloc_calls + 1;
    const size_t releases_before = rig.releases.size();
    d = residency.RequestResidency(600, kSixMipBytes, {0, 1}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kRefusedInvalid);
    SX_REQUIRE(d.resident.mip_count == 0);
    SX_REQUIRE(rig.releases.size() == releases_before + 1);
    SX_REQUIRE(residency.GetCounters().invalid_refusals == 7);
    rig.zero_on_alloc = -1;

    // Unbinding the host hooks makes a later promotion fail closed too.
    residency.SetHostAllocator(nullptr, nullptr);
    d = residency.RequestResidency(501, kSixMipBytes, {0}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kRefusedInvalid);
    SX_REQUIRE(residency.ResidentRange(501, &range));
    SX_REQUIRE(range.mip_count == 0);

    // Forgetting a texture releases its resident chain through the hook; a
    // later request tracks it fresh.
    rig.Bind(residency);
    SX_REQUIRE(residency.ForgetTexture(500));
    SX_REQUIRE(residency.TrackedTextureCount() == 2);  // 501 and 600, no resident
    SX_REQUIRE(!residency.ResidentRange(500, &range));
    SX_REQUIRE(!residency.ForgetTexture(999));
    const size_t promotions_before = residency.GetCounters().promotions;
    d = residency.RequestResidency(500, kSixMipBytes, {0}, false);
    SX_REQUIRE(d.outcome == MipResidencyOutcome::kAdmitted);
    SX_REQUIRE(d.promoted);
    SX_REQUIRE(d.resident.min_mip == 0 && d.resident.mip_count == 1);
    SX_REQUIRE(residency.GetCounters().promotions == promotions_before + 1);
    SX_REQUIRE(residency.TrackedTextureCount() == 3);
    SetMipSwitch(nullptr);
}

}  // namespace

int main() {
    TestTrackTextureValidation();
    TestPromotionAndDemotionTransitions();
    TestPromotionOomKeepsPreviousChain();
    TestInvalidRangeAndOutOfBounds();
    TestUntrackReleasesResidentChain();
    TestResidencySwitchAndOffPath();
    TestResidencyPromotionAndInjectedOom();
    TestResidencyDemotionAndPressureReport();
    TestResidencyInvalidRefusalsAndForget();

    std::printf("[mip-residency] all checks passed\n");
    return 0;
}
