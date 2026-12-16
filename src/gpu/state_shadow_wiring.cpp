// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/state_shadow_wiring.h"

#include <cstddef>
#include <cstdlib>

namespace blackwall::gpu::state {

bool StateShadowSwitchIsOn(const char* value) noexcept {
    // Opt-in: the one exact value "1" arms the wiring. Everything else,
    // including a value that only starts with a 1 or carries spaces, leaves the
    // render paths unchanged.
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool StateShadowWiringEnabled() noexcept {
    // Read on every call rather than cached: a test that flips the variable in
    // its own process must see the flip, and one environment read per
    // consultation is not the switched-off path's cost to hide.
#if defined(_MSC_VER)
    // `_dupenv_s` is the spelling this translation unit's /W4 answers; the
    // buffer it hands back is the caller's to free.
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, kWiringSwitchEnvVar) != 0) {
        value = nullptr;
    }
    const bool enabled = StateShadowSwitchIsOn(value);
    std::free(value);
    return enabled;
#else
    return StateShadowSwitchIsOn(std::getenv(kWiringSwitchEnvVar));
#endif
}

uint64_t StateWriteDigest(uint64_t domain, const void* data, size_t size,
                          uint64_t salt) noexcept {
    constexpr uint64_t kSeed = 1469598103934665603ull;
    constexpr uint64_t kPrime = 1099511628211ull;
    uint64_t h = kSeed;
    h ^= domain;
    h *= kPrime;
    h ^= salt;
    h *= kPrime;
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        h ^= bytes[i];
        h *= kPrime;
    }
    return h;
}

void ListStateShadow::Reset() noexcept {
    state_.Reset();
    surfaces_.Reset();
}

void ListStateShadow::Invalidate(StateGroup groups) noexcept {
    state_.Invalidate(groups);
}

bool ListStateShadow::Sync() noexcept {
    const bool enabled = StateShadowWiringEnabled();
    if (enabled != enabled_) {
        // The switch flipped while this list was being recorded. What the
        // shadow holds describes only the part of the recording it watched, so
        // it is forgotten rather than trusted: the next write is a change, a
        // known surface is an untracked one, and the counters keep counting.
        state_.Reset();
        surfaces_.Reset();
        enabled_ = enabled;
    }
    return enabled;
}

bool ListStateShadow::NeedsStateWrite(StateGroup group, uint32_t slot,
                                      uint64_t value) noexcept {
    if (!Sync()) {
        counts_.state_writes_emitted += 1;
        return true;
    }
    const StateWriteVerdict verdict = state_.Write(group, slot, value);
    if (verdict == StateWriteVerdict::Unchanged) {
        counts_.state_writes_skipped += 1;
        return false;
    }
    counts_.state_writes_emitted += 1;
    return true;
}

bool ListStateShadow::NeedsResolve(const barriers::BarrierKey& surface,
                                   SurfaceConsumer consumer) noexcept {
    if (!Sync() || !surface.valid()) {
        counts_.resolves_emitted += 1;
        return true;
    }
    SurfaceCompression held = kUncompressed;
    const bool tracked = surfaces_.StateOf(surface, &held);
    const ResolveOp op = surfaces_.OnUse(surface, consumer);
    if (!tracked) {
        // The list has no record of this surface yet, and the host surface may
        // carry metadata from a recording this list never saw. The host resolve
        // is kept; the use above is noted, so a later consultation is answered
        // from the table.
        counts_.resolves_emitted += 1;
        return true;
    }
    if (op == ResolveOp::None) {
        counts_.resolves_skipped += 1;
        return false;
    }
    counts_.resolves_emitted += 1;
    return true;
}

SurfaceClearPlan ListStateShadow::PlanClear(const barriers::BarrierKey& surface,
                                            uint32_t clear_tag, bool full_surface,
                                            bool fast_clear_supported) noexcept {
    if (!Sync() || !surface.valid()) {
        counts_.clears_emitted += 1;
        // The layer's own plan for a surface with no metadata yet: never
        // redundant, so the caller keeps the host clear it always recorded.
        return PlanSurfaceClear(kUncompressed, full_surface, fast_clear_supported, false);
    }
    const SurfaceClearPlan plan =
        surfaces_.OnClear(surface, clear_tag, full_surface, fast_clear_supported);
    if (plan.redundant) {
        counts_.clears_skipped += 1;
    } else {
        counts_.clears_emitted += 1;
    }
    return plan;
}

void ListStateShadow::NoteUse(const barriers::BarrierKey& surface,
                              SurfaceConsumer consumer) noexcept {
    if (!Sync() || !surface.valid()) return;
    (void)surfaces_.OnUse(surface, consumer);
}

void ListStateShadow::ReleaseSurface(const barriers::BarrierKey& surface) noexcept {
    if (!Sync() || !surface.valid()) return;
    surfaces_.Release(surface);
}

}  // namespace blackwall::gpu::state
