// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The render-path wiring of the GPU state shadow and the resolve transition
// table (issue #345's decision layer, wired by issue #443).
//
// `gpu_state_shadow.h` decides; this layer is what a command list asks before
// it makes a host call. One `ListStateShadow` belongs to one command list and
// answers three questions the render paths ask:
//
//  * A state write the host would take (`SetPipelineState`, a root signature,
//    the viewport and scissor, the blend factor, the stencil reference, the
//    index and vertex buffers): is the host state already the value the write
//    names? `NeedsStateWrite` records the write in the state shadow and
//    answers false when the value is the one already held, so the caller skips
//    the host call. A group the caller invalidates (a reset, a clear state, a
//    bundle, a state object) is dirty again, so the next identical write is
//    emitted.
//
//  * A surface use the list only observes (`NoteUse`: a resource transition, a
//    draw into a bound target): it feeds the compression model without
//    deciding a host call, so the explicit resolves and clears that follow are
//    answered from a state the list has actually seen.
//
//  * A decompress resolve or a clear the host would record unconditionally:
//    `NeedsResolve` and `PlanClear` apply the fast-clear/compression transition
//    table and answer whether the call is still needed.
//
// The wiring is off by default and opt-in: the environment variable
// `BLACKWALL_GPU_STATE_SHADOW` turns it on only when its value is exactly "1",
// and it is read fresh on every consultation, so a run without it takes every
// host call it took before and keeps no shadow. A switch that flips while a
// list is being recorded forgets the shadow rather than trusting a partial
// record, and the counters stay cumulative so a measurement can span resets.
//
// Two limits are deliberate and reported rather than hidden:
//
//  * The shadow is per command list. It does not track compression state
//    across lists, across a queue submission or across a resource reused at
//    the same address; `ReleaseSurface` is how a caller that releases a
//    resource tells the list its record is gone.
//  * `NeedsResolve` keeps the host resolve for a surface this list has no
//    record of yet, because the host surface may already carry metadata from
//    a recording this list never saw. Once the use has been noted the next
//    consultation is answered from the table.
//
// Nothing here names a title, a capture or a guest offset.

#include <cstddef>
#include <cstdint>

#include "blackwall/gpu/barrier_scope.h"
#include "blackwall/gpu/gpu_state_shadow.h"

namespace blackwall::gpu::state {

// The variable that arms the wiring. Read fresh on every consultation.
inline constexpr const char* kWiringSwitchEnvVar = "BLACKWALL_GPU_STATE_SHADOW";

// Whether an environment value arms the wiring. Opt-in: only the exact string
// "1" does. Absent, empty, "0", "true", "on", " 1" and anything else leave the
// render paths as they were.
bool StateShadowSwitchIsOn(const char* value) noexcept;

// The same question against `BLACKWALL_GPU_STATE_SHADOW`, read fresh on every
// call so a test can flip it in its own process.
bool StateShadowWiringEnabled() noexcept;

// The one key the render paths build for a shadowable surface: the resource
// proxy's serial, the whole-resource subresource word and the plane the
// resource description names. The table models single-subresource textures
// only, so a clear, a bound-target note, a transition note and a decompress
// resolve of the same texture must land on the same entry. A key split by
// subresource or plane would let a clear and a draw record a state the resolve
// cannot see, and a required decompress resolve would be skipped.
inline barriers::BarrierKey SurfaceKey(uint64_t resource_serial,
                                       barriers::Plane plane) noexcept {
    return barriers::BarrierKey{
        reinterpret_cast<const void*>(static_cast<uintptr_t>(resource_serial)),
        barriers::kAllSubresources, plane};
}

// The host calls the wiring decided about since the list was made. An emitted
// count is a host call the caller makes, a skipped count is one the shadow
// answered as redundant. With the switch off every call is emitted, so a run
// with the switch off and a run with it on compare on the same counters.
struct WiringCounts {
    uint64_t state_writes_emitted = 0;
    uint64_t state_writes_skipped = 0;
    uint64_t resolves_emitted = 0;
    uint64_t resolves_skipped = 0;
    uint64_t clears_emitted = 0;
    uint64_t clears_skipped = 0;

    uint64_t Emitted() const noexcept {
        return state_writes_emitted + resolves_emitted + clears_emitted;
    }
    uint64_t Skipped() const noexcept {
        return state_writes_skipped + resolves_skipped + clears_skipped;
    }
};

// The shadow of one command list, consulted by its render paths.
class ListStateShadow {
public:
    ListStateShadow() = default;

    // The list was reset: nothing it recorded before reaches the host any
    // more. The counters are kept, because a measurement spans resets.
    void Reset() noexcept;

    // The host state of `groups` changed outside the shadow (a clear state, a
    // bundle, a state object, a path of the runner's own), so the next write
    // of a group is a change whatever value it carries.
    void Invalidate(StateGroup groups) noexcept;

    // A state write the caller is about to hand the host through `group` and
    // `slot`. Answers true when the host call must be made: always when the
    // switch is off or the write changed the value, false when the shadow
    // already holds it.
    bool NeedsStateWrite(StateGroup group, uint32_t slot, uint64_t value) noexcept;

    // A resolve the caller would record for a read of `surface` by `consumer`.
    // Answers true when the host resolve must be made: when the switch is off,
    // when the surface is not tracked yet, or when the transition table asks
    // for a resolve. A second read of a surface the first read already
    // resolved answers false.
    bool NeedsResolve(const barriers::BarrierKey& surface,
                      SurfaceConsumer consumer) noexcept;

    // A clear of `surface`. `plan.redundant` is true only when the host call
    // can be skipped: a full clear with the value the surface is already
    // fast-cleared to on a surface whose fast-clear path is supported, with
    // nothing having used the surface since. With the switch off the plan is
    // never redundant.
    SurfaceClearPlan PlanClear(const barriers::BarrierKey& surface, uint32_t clear_tag,
                               bool full_surface, bool fast_clear_supported) noexcept;

    // Notes a use of `surface` the list records no host call for (a resource
    // transition into a consumer's state, a draw into a bound target). Does
    // nothing when the switch is off.
    void NoteUse(const barriers::BarrierKey& surface, SurfaceConsumer consumer) noexcept;

    // The resource behind `surface` is gone: a new resource at the same
    // address starts uncompressed, so the old state and clear tag must not
    // survive the reuse.
    void ReleaseSurface(const barriers::BarrierKey& surface) noexcept;

    const GpuStateShadow& state() const noexcept { return state_; }
    const SurfaceResolveShadow& surfaces() const noexcept { return surfaces_; }
    const WiringCounts& counts() const noexcept { return counts_; }

private:
    // Reads the switch; on a switch edge forgets both shadows and returns the
    // answer.
    bool Sync() noexcept;

    GpuStateShadow state_;
    SurfaceResolveShadow surfaces_;
    WiringCounts counts_{};
    bool enabled_ = false;
};

// A digest of the values of one state write, for a write whose payload is more
// than one word (a viewport, a descriptor table entry, a clear colour). FNV-1a
// over the bytes, folded with a domain tag so two shapes that happen to share
// bytes do not share a digest.
uint64_t StateWriteDigest(uint64_t domain, const void* data, size_t size,
                          uint64_t salt) noexcept;

}  // namespace blackwall::gpu::state
