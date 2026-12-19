// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #406 - GPU texture detile scratch arenas, the 4-level VRAM pressure
// ladder and the texture stream pager.
//
// Every decision here is a plain value computation over sizes, timestamps and
// budget figures, so the whole layer is testable without a device. Nothing here
// names a title, a package, a capture or a guest offset.
//
//  * The detile scratch arena pool hands out 16 MiB staging arenas, the size a
//    4096x4096 BC7 mip needs (16 bytes per 4x4 block, 1024 x 1024 blocks). A
//    wave is planned against a VRAM-aware burst cap; arenas no wave uses stay
//    pooled and are trimmed once they have been idle for the configured delay.
//  * The 4-level VRAM pressure ladder classifies budget use into none, elevated,
//    high and critical, and releases idle spare heaps once budget pressure has
//    held for about a second.
//  * The stream pager serves a bounded LIFO warm pool first, refuses a request
//    the budget cannot hold, and yields for a configured interval before trying
//    that request again.
//  * The in-place texture update guard keeps the previous complete texture
//    visible when an update fails on OOM or on incomplete slice reads.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace blackwall::gpu {

// ---------------------------------------------------------------------------
// 1. VRAM pressure levels
// ---------------------------------------------------------------------------

// Four levels, from no pressure to a budget that cannot take another texture.
// The detile burst cap, the spare heap release and the stream pager all read
// the same four values.
enum class VramPressureLevel : uint8_t {
    kNone = 0,
    kElevated = 1,
    kHigh = 2,
    kCritical = 3,
};

const char* VramPressureLevelName(VramPressureLevel level) noexcept;

// Budget utilisation thresholds, in tenths of a percent. The defaults put
// elevated at 75% used (25% free), high at 87.5% used (12.5% free) and
// critical at 95% used (5% free).
struct VramPressureThresholds {
    uint32_t elevated_permille = 750;
    uint32_t high_permille = 875;
    uint32_t critical_permille = 950;
};

// The level for `used_bytes` of a `budget_bytes` budget. A zero budget means
// no bound is known and answers kNone; a use at or over the budget answers
// kCritical. The comparison is exact at the thresholds.
VramPressureLevel ClassifyVramPressure(
    uint64_t used_bytes,
    uint64_t budget_bytes,
    const VramPressureThresholds& thresholds = {}) noexcept;

// ---------------------------------------------------------------------------
// 2. Detile scratch arenas
// ---------------------------------------------------------------------------

// One arena holds the whole top mip of a 4096x4096 BC7 texture.
inline constexpr uint64_t kDetileArenaBytes = 16ull * 1024ull * 1024ull;

// The bytes a block-compressed footprint needs, rounded to whole 4x4 blocks.
// `block_bytes` is the format's block size, 16 for BC7.
uint64_t DetileScratchBytesForBlocks(uint32_t width_texels, uint32_t height_texels,
                                     uint32_t block_bytes) noexcept;
uint64_t DetileScratchBytesForBc7(uint32_t width_texels, uint32_t height_texels) noexcept;

struct DetileArenaConfig {
    uint64_t arena_bytes = kDetileArenaBytes;
    // The arenas the pool may keep at once, idle ones included.
    uint32_t max_arenas = 8;
    // The arenas one wave may hold at kNone pressure.
    uint32_t max_burst_arenas = 4;
    // A burst may use at most 1 / vram_divisor of the available VRAM.
    uint32_t vram_divisor = 16;
    // An idle arena is trimmed once it has been unused this long.
    uint64_t idle_trim_ms = 500;
};

// The arenas one wave may hold at once: the lower of max_burst_arenas and the
// VRAM share, halved at kElevated pressure, held to one at kHigh and refused
// at kCritical.
uint32_t DetileBurstArenaCap(const DetileArenaConfig& config, uint64_t available_vram_bytes,
                             VramPressureLevel pressure) noexcept;

struct DetileWaveRequest {
    uint64_t bytes = 0;
    uint64_t available_vram_bytes = 0;
    VramPressureLevel pressure = VramPressureLevel::kNone;
};

struct DetileWavePlan {
    bool admitted = false;
    uint64_t arena_bytes = 0;
    uint64_t burst_cap_bytes = 0;
    uint32_t arenas_needed = 0;
    uint32_t arenas_per_wave = 0;
    uint32_t waves = 0;
};

// Plans one upload wave: how many 16 MiB arenas the wave needs, how many it may
// hold at once, and how many serial waves that splits it into. A wave that
// cannot hold even one arena is not admitted.
DetileWavePlan PlanDetileWave(const DetileArenaConfig& config,
                              const DetileWaveRequest& request) noexcept;

struct DetileArenaLease {
    uint64_t id = 0;
    uint64_t bytes = 0;
    uint64_t arena_bytes = 0;
};

enum class DetileArenaOutcome : uint8_t {
    kAcquired = 0,
    kThrottled = 1,  // the wave cap is reached, or the cap is zero
    kOversize = 2,   // the request does not fit one arena
    kCeiling = 3,    // the pool's own arena ceiling is reached
    kInvalid = 4,
};

const char* DetileArenaOutcomeName(DetileArenaOutcome outcome) noexcept;

// The detile scratch arena pool. It owns the arena bookkeeping only; the
// caller maps one upload buffer per arena and trims what the pool answers.
class DetileScratchArenaPool {
public:
    explicit DetileScratchArenaPool(DetileArenaConfig config = {});

    // Takes an idle arena or opens one, never past `wave_cap` arenas live at
    // once and never past the pool ceiling. `none_after` for an arena is the
    // caller's clock, in milliseconds.
    DetileArenaOutcome Acquire(uint64_t bytes, uint32_t wave_cap, uint64_t now_ms,
                               DetileArenaLease& out);

    // Returns an arena to the idle set, stamped with `now_ms`.
    bool Release(uint64_t id, uint64_t now_ms);

    // Drops arenas that have been idle at least `idle_trim_ms` by `now_ms` and
    // answers how many left. At most `max_arenas` leave, least recently idle
    // first with the id as the tie-break; a zero `max_arenas` drops every
    // eligible arena.
    uint32_t TrimIdle(uint64_t now_ms, uint32_t max_arenas = 0);

    const DetileArenaConfig& Config() const noexcept { return config_; }
    uint32_t ArenaCount() const noexcept { return static_cast<uint32_t>(arenas_.size()); }
    uint32_t InUseCount() const noexcept;
    uint32_t IdleCount() const noexcept;
    uint64_t LiveBytes() const noexcept;
    uint64_t IdleBytes() const noexcept;

    struct Stats {
        uint64_t acquired = 0;
        uint64_t reused = 0;
        uint64_t released = 0;
        uint64_t trimmed_arenas = 0;
        uint64_t trimmed_bytes = 0;
        uint64_t refused_throttled = 0;
        uint64_t refused_oversize = 0;
        uint64_t refused_ceiling = 0;
    };
    Stats GetStats() const noexcept { return stats_; }

private:
    struct Arena {
        uint64_t id = 0;
        bool in_use = false;
        uint64_t idle_since_ms = 0;
    };

    DetileArenaConfig config_{};
    std::vector<Arena> arenas_;
    uint64_t next_id_ = 1;
    Stats stats_{};
};

// ---------------------------------------------------------------------------
// 3. The 4-level pressure ladder and the idle spare heap release
// ---------------------------------------------------------------------------

struct VramPressureConfig {
    VramPressureThresholds thresholds{};
    // The lowest level that counts as budget pressure for the spare release.
    VramPressureLevel release_level = VramPressureLevel::kElevated;
    // How long pressure at or above release_level must hold before idle spare
    // heaps are released. About one second.
    uint64_t idle_release_ms = 1000;
};

// Tracks budget pressure over time and the idle spare heaps a caller holds.
// The pressure timer runs while the sampled level is at or above release_level
// and resets the moment it drops below. Once the timer has run idle_release_ms,
// ReleaseIdleSpareHeaps gives back every spare heap that is not in use. The
// gate is how long the pressure has held, not how long a heap has itself been
// idle: a heap that is idle when sustained pressure reaches idle_release_ms is
// released on that call.
class VramPressureLadder {
public:
    explicit VramPressureLadder(VramPressureConfig config = {});

    // Samples one used/budget pair at `now_ms` and answers the level.
    VramPressureLevel Update(uint64_t used_bytes, uint64_t budget_bytes, uint64_t now_ms);

    // Adds an idle spare heap (an empty placed pool block, for example).
    bool RegisterSpareHeap(uint64_t id, uint64_t bytes);
    bool MarkHeapInUse(uint64_t id);
    bool MarkHeapIdle(uint64_t id);
    bool RemoveSpareHeap(uint64_t id);

    // Releases the idle spare heaps when the pressure has held long enough.
    // Answers the bytes released and appends the released ids when a list is
    // given. Heaps marked in use stay where they are.
    uint64_t ReleaseIdleSpareHeaps(uint64_t now_ms, std::vector<uint64_t>* released_ids = nullptr);

    const VramPressureConfig& Config() const noexcept { return config_; }
    VramPressureLevel Level() const noexcept { return level_; }
    bool UnderPressure() const noexcept { return pressure_active_; }
    // The heartbeat time-to-shed signal: true once pressure has held for the
    // configured idle release delay at `now_ms`.
    bool TimeToShed(uint64_t now_ms) const noexcept;
    uint64_t PressureSinceMs() const noexcept { return pressure_active_ ? pressure_since_ms_ : 0; }
    uint32_t SpareHeapCount() const noexcept { return static_cast<uint32_t>(heaps_.size()); }
    uint64_t SpareHeapBytes() const noexcept;
    uint64_t IdleSpareHeapBytes() const noexcept;

    struct Stats {
        uint64_t samples = 0;
        uint64_t level_changes = 0;
        uint64_t pressure_episodes = 0;
        uint64_t releases = 0;
        uint64_t released_bytes = 0;
        uint64_t deferred = 0;
        uint64_t kept_in_use = 0;
    };
    Stats GetStats() const noexcept { return stats_; }

private:
    struct Heap {
        uint64_t id = 0;
        uint64_t bytes = 0;
        bool in_use = false;
    };

    VramPressureConfig config_{};
    VramPressureLevel level_ = VramPressureLevel::kNone;
    bool pressure_active_ = false;
    uint64_t pressure_since_ms_ = 0;
    std::vector<Heap> heaps_;
    Stats stats_{};
};

// ---------------------------------------------------------------------------
// 4. In-place texture update guard (previous complete texture retention)
// ---------------------------------------------------------------------------

enum class TextureUpdateFailure : uint8_t {
    kNone = 0,
    kOutOfMemory = 1,
    kIncompleteSlices = 2,
    kRefused = 3,
};

const char* TextureUpdateFailureName(TextureUpdateFailure failure) noexcept;

struct TextureUpdateState {
    uint64_t texture_id = 0;
    uint32_t mip = 0;
    uint32_t slices_expected = 0;
    uint32_t slices_read = 0;
    uint64_t visible_generation = 0;
    uint64_t candidate_generation = 0;
    bool pending = false;
    // True after a failed update that had a previous complete texture to keep:
    // the previous complete texture stays visible.
    bool fallback_visible = false;
    TextureUpdateFailure last_failure = TextureUpdateFailure::kNone;
};

// One texture's in-place update. A candidate update stages new bytes for a mip
// or a detail level while the previous complete generation remains the visible
// one. Only Commit with every slice read and no OOM makes the candidate
// visible; any failure keeps the previous generation and its bytes whole.
class InPlaceTextureUpdate {
public:
    // Starts a candidate update. Answers false when a slice count is zero or
    // an update is already pending. An empty payload is allowed: null with a
    // zero byte count stages no bytes.
    bool Begin(uint64_t texture_id, uint32_t mip, uint32_t slices, uint64_t generation,
               const uint8_t* payload, size_t payload_bytes);

    // Marks one slice read complete. Each slice counts once; out of range
    // answers false.
    bool NoteSliceRead(uint32_t slice);

    // Commits the candidate when every slice was read and `out_of_memory` is
    // false. On failure the previous visible generation and bytes stay.
    bool Commit(bool out_of_memory);

    // Ends the pending update without committing; the previous complete
    // texture remains visible.
    bool Abort(TextureUpdateFailure reason);

    const TextureUpdateState& State() const noexcept { return state_; }
    bool Pending() const noexcept { return state_.pending; }
    uint64_t VisibleGeneration() const noexcept { return state_.visible_generation; }
    const std::vector<uint8_t>& VisiblePayload() const noexcept { return visible_payload_; }
    const std::vector<uint8_t>& CandidatePayload() const noexcept { return candidate_payload_; }

    struct Stats {
        uint64_t begun = 0;
        uint64_t committed = 0;
        uint64_t failed_oom = 0;
        uint64_t failed_incomplete = 0;
        uint64_t aborted = 0;
        uint64_t fallback_retained = 0;
    };
    Stats GetStats() const noexcept { return stats_; }

private:
    void Fail(TextureUpdateFailure failure);

    TextureUpdateState state_{};
    std::vector<uint8_t> visible_payload_;
    std::vector<uint8_t> candidate_payload_;
    std::vector<bool> slice_read_;
    Stats stats_{};
};

// ---------------------------------------------------------------------------
// 5. Texture stream pager: bounded LIFO warm pool and refusal yield
// ---------------------------------------------------------------------------

struct StreamPagerConfig {
    // The bytes the live streamed pages may hold together.
    uint64_t budget_bytes = 128ull * 1024ull * 1024ull;
    // The warm pool holds recently released pages for a warm reuse. It is a
    // LIFO stack with the most recent page at the back.
    uint32_t warm_pool_max_entries = 8;
    uint64_t warm_pool_max_bytes = 64ull * 1024ull * 1024ull;
    // Idle byte cap for one residency object (one warm page). Zero keeps the
    // pool's own entry and byte caps only, so the default is unchanged.
    uint64_t warm_page_max_bytes = 0;
    // After a budget refusal the pager yields this long before trying again.
    uint64_t refusal_yield_ms = 16;
};

struct WarmPage {
    uint64_t id = 0;
    uint64_t bytes = 0;
};

enum class StreamPageOutcome : uint8_t {
    kServedWarm = 0,
    kServedFresh = 1,
    kDeferredYield = 2,  // still inside the yield interval after a refusal
    kRefusedYield = 3,   // refused now; the yield interval starts
    kTooLarge = 4,       // bigger than the whole budget, never served
    kInvalid = 5,
};

const char* StreamPageOutcomeName(StreamPageOutcome outcome) noexcept;

// The stream pager. A request for a page still in the LIFO warm pool is served
// from there without touching the budget; otherwise the page is charged to the
// budget. A request the budget cannot hold is refused and starts a yield
// interval, during which requests are deferred instead of retried in a spin.
class TextureStreamPager {
public:
    explicit TextureStreamPager(StreamPagerConfig config = {});

    StreamPageOutcome Request(uint64_t id, uint64_t bytes, uint64_t now_ms);

    // Returns a released page to the bounded LIFO warm pool. Answers false and
    // pools nothing when the page is invalid, the warm pool is disabled, or the
    // id is still live: a live page must be released first, so pushing it would
    // keep it in both sets and charge the budget twice on a later warm hit.
    // The warm pool and the live set never hold the same id.
    bool ReturnToWarmPool(uint64_t id, uint64_t bytes);

    // Drops a live page and answers the bytes the budget got back.
    uint64_t Release(uint64_t id);

    bool Yielding(uint64_t now_ms) const noexcept {
        return yield_until_ms_ != 0 && now_ms < yield_until_ms_;
    }
    uint64_t YieldUntilMs() const noexcept { return yield_until_ms_; }

    const StreamPagerConfig& Config() const noexcept { return config_; }
    uint64_t LiveBytes() const noexcept { return live_bytes_; }
    size_t LiveCount() const noexcept { return live_.size(); }
    size_t WarmCount() const noexcept { return warm_.size(); }
    uint64_t WarmBytes() const noexcept { return warm_bytes_; }
    const std::vector<WarmPage>& WarmEntries() const noexcept { return warm_; }

    struct Stats {
        uint64_t requests = 0;
        uint64_t warm_hits = 0;
        uint64_t fresh = 0;
        uint64_t refused = 0;
        uint64_t deferred = 0;
        uint64_t yields = 0;
        uint64_t too_large = 0;
        uint64_t invalid = 0;
        uint64_t warm_pushes = 0;
        uint64_t warm_evictions = 0;
        uint64_t warm_cap_refusals = 0;
    };
    Stats GetStats() const noexcept { return stats_; }

private:
    struct LivePage {
        uint64_t id = 0;
        uint64_t bytes = 0;
    };

    void TrimWarmPool();

    StreamPagerConfig config_{};
    std::vector<LivePage> live_;
    uint64_t live_bytes_ = 0;
    std::vector<WarmPage> warm_;
    uint64_t warm_bytes_ = 0;
    uint64_t yield_until_ms_ = 0;
    Stats stats_{};
};

// ---------------------------------------------------------------------------
// 6. Streamed mip-residency pressure report (issue #764)
// ---------------------------------------------------------------------------

// The mip-residency counters the streamed texture path keeps, together with
// the pressure level last sampled. The shim fills it from its residency wiring
// and prints it on the pressure report line.
struct MipResidencyPressureReport {
    bool active = false;
    VramPressureLevel level = VramPressureLevel::kNone;
    uint64_t promotions = 0;
    uint64_t demotions = 0;
    uint64_t out_of_memory_refusals = 0;
};

// One line: `active=<0|1> level=<none|elevated|high|critical> promotions=<n>
// demotions=<n> oom_refusals=<n>`. Device-free and deterministic.
std::string FormatMipResidencyPressureReport(const MipResidencyPressureReport& report);

}  // namespace blackwall::gpu
