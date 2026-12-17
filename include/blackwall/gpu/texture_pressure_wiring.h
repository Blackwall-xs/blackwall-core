// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The texture streaming / detile wiring of the GPU texture pressure decision
// layer (issue #406's layer, wired by issue #451).
//
// `texture_stream_pressure.h` and `mip_dedup.h` decide; this layer is what the
// texture flush, the detile staging and the shadow budget path consult. The
// wiring is off by default and opt-in: the environment variable
// `BLACKWALL_TEXTURE_STREAM_PRESSURE` turns it on only when its value is
// exactly "1", and it is read fresh on every consultation. With the switch off
// every call answers the way the shim worked before the wiring existed: no
// arena is pooled, no guard state is kept, no stream page is charged and no
// compaction runs.
//
// What the wiring holds and what the caller asks it:
//
//  * The detile scratch arenas. A detile batch is planned against the last
//    VRAM budget sample (VRAM-aware burst cap, wave batching) and stages into
//    16 MiB arenas leased from the arena pool. Every arena that leaves the pool
//    (idle trim, pressure release or reset) is reported through
//    TakeDroppedArenas so the caller frees the host buffer that stood for it.
//  * The VRAM pressure ladder, sampled on the budget path with used and budget
//    bytes and a millisecond clock. The pooled arenas are the ladder's spare
//    heaps: while pressure is held the pool's own idle trim is held back and
//    the ladder releases every idle arena once pressure has lasted its ~1 s
//    rule, so a run under pressure does not trim and reopen arenas while the
//    pressure lasts. With no pressure held the pool's idle trim releases an
//    arena that has been idle past its own delay.
//  * The in-place texture update guard. One update covers one texture's dirty
//    subresources; the caller copies the candidate into the host texture only
//    through Commit, and a failed commit (out of memory or an incomplete
//    slice) leaves the previous complete texture as the visible one so the
//    caller skips that texture's copies.
//  * The texture stream pager. A streamed texture's staging page is requested
//    before the flush consumes its dirty ranges, so a refusal yield defers the
//    upload with its dirty state whole, and a released page joins the bounded
//    LIFO warm pool.
//  * The mip dedup store. Lookups take the store's locked copy-out
//    (`MipDedupStore::LookupCopy`) so the hit fields are the caller's own once
//    the lock drops, and one bounded compaction slice of the kept mips is
//    driven from the budget sample while pressure is elevated or worse.
//
// Every method takes the wiring's own mutex, so several title threads may
// flush and sample at once. The counters are cumulative across resets, so one
// measurement can span them. Nothing here names a title, a capture or a guest
// offset.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "blackwall/gpu/mip_dedup.h"
#include "blackwall/gpu/texture_stream_pressure.h"

namespace blackwall::gpu::pressure {

// The variable that arms the wiring. Read fresh on every consultation.
inline constexpr const char* kWiringSwitchEnvVar = "BLACKWALL_TEXTURE_STREAM_PRESSURE";

// The available VRAM a burst cap is planned against when the device answers no
// budget of its own (a software adapter, for example): 1 GiB, which admits the
// full burst of four 16 MiB arenas at no pressure under the default 1/16 share.
inline constexpr uint64_t kNoBudgetAvailableBytes = 1ull << 30;

// The most kept-mip entries one bounded compaction slice evicts, and the most
// in-place update guards the wiring tracks before it evicts the oldest idle one.
inline constexpr size_t kMipCompactionMaxEntries = 4;
inline constexpr size_t kMaxTrackedTextures = 256;

// Whether an environment value arms the wiring. Opt-in: only the exact string
// "1" does. Absent, empty, "0", "true", "on", " 1", "11" and anything else
// leave the texture paths as they were.
bool TexturePressureSwitchIsOn(const char* value) noexcept;

// The same question against `BLACKWALL_TEXTURE_STREAM_PRESSURE`, read fresh on
// every call so a test can flip it in its own process.
bool TexturePressureWiringEnabled() noexcept;

// What the wiring decided since it was made. An arena opened count is a host
// buffer the caller had to commit, and an arena reuse count is one it did not;
// the guard and pager counts are the calls the guard refused or deferred, and
// the dedup counts are the lookups answered through the locked copy-out.
struct WiringCounts {
    // Detile scratch arenas.
    uint64_t batches_planned = 0;
    uint64_t batches_refused = 0;
    uint64_t waves_planned = 0;
    uint64_t arenas_leased = 0;
    uint64_t arenas_opened = 0;
    uint64_t arenas_reused = 0;
    uint64_t arenas_released = 0;
    uint64_t arenas_trimmed_idle = 0;
    uint64_t arenas_trimmed_pressure = 0;
    // Leased arenas retired instead of returned because their wave could not
    // confirm GPU completion, and the waves that failed that way.
    uint64_t arenas_retired = 0;
    uint64_t waves_failed = 0;
    // The VRAM pressure ladder.
    uint64_t budget_samples = 0;
    uint64_t pressure_releases = 0;
    uint64_t pressure_released_bytes = 0;
    // Heartbeat-gated out-of-lock shed decisions.
    uint64_t heartbeat_sheds = 0;
    uint64_t heartbeat_sheds_skipped = 0;
    uint64_t stream_idle_cap_refusals = 0;
    // The in-place texture update guard.
    uint64_t updates_begun = 0;
    uint64_t updates_committed = 0;
    uint64_t updates_failed_oom = 0;
    uint64_t updates_failed_incomplete = 0;
    uint64_t updates_aborted = 0;
    uint64_t updates_fallback_retained = 0;
    // The stream pager.
    uint64_t stream_requests = 0;
    uint64_t stream_warm_hits = 0;
    uint64_t stream_fresh = 0;
    uint64_t stream_refused = 0;
    uint64_t stream_deferred = 0;
    uint64_t stream_too_large = 0;
    // The mip dedup store.
    uint64_t mip_lookups = 0;
    uint64_t mip_hits = 0;
    uint64_t compaction_slices = 0;
    uint64_t compaction_entries = 0;
    uint64_t compaction_bytes = 0;
};

class TexturePressureWiring {
public:
    explicit TexturePressureWiring(const DetileArenaConfig& arenas = {},
                                   const VramPressureConfig& ladder = {},
                                   const StreamPagerConfig& pager = {});

    // Reads the switch fresh. A switch edge resets every piece of run state
    // (see Reset), so a run that flips the variable never keeps a partial
    // record from the other side of the edge. Answers whether the wiring is on.
    bool ObserveSwitch() noexcept;
    bool Enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }

    // ---- the VRAM budget path and the detile scratch arenas ----

    // One used/budget sample at `now_ms`. Updates the ladder, releases the idle
    // spare arenas once pressure has lasted the ladder's idle release delay,
    // and trims arenas idle past the pool's idle trim delay when no pressure is
    // held. A bound kept-mip store gets one bounded compaction slice when the
    // sampled level is elevated or worse. Off: kNone and no state is touched.
    // With the heartbeat switch armed the shed decision and mip compaction run
    // after the residency lock drops, from `PollResidencyShed`.
    VramPressureLevel SampleVramBudget(uint64_t used_bytes, uint64_t budget_bytes,
                                       uint64_t now_ms);

    struct ResidencyShedDecision {
        bool due = false;
        bool shed = false;
        VramPressureLevel level = VramPressureLevel::kNone;
        uint32_t idle_arenas = 0;
        uint64_t released_arena_bytes = 0;
        uint32_t compacted_entries = 0;
        uint64_t compacted_bytes = 0;
    };
    // The heartbeat time-to-shed path: snapshots the ladder and arena state
    // under the lock, decides and compacts outside it, then applies the arena
    // trim in one short critical section. Off: nothing is done.
    ResidencyShedDecision PollResidencyShed(uint64_t now_ms);

    struct DetileBatchPlan {
        bool active = false;
        bool admitted = false;
        uint64_t arena_bytes = 0;
        uint32_t arenas_per_wave = 0;
        uint32_t waves = 0;
        VramPressureLevel level = VramPressureLevel::kNone;
    };

    // Plans one detile batch of `total_bytes` from the last budget sample. Off:
    // `active` and `admitted` are false and the caller takes the staging path
    // it took before the wiring existed.
    DetileBatchPlan PlanDetileBatch(uint64_t total_bytes);

    struct ArenaLease {
        uint64_t id = 0;
        // The pool opened this arena now, so the caller has no host buffer for
        // it yet and has to commit one before staging into it.
        bool opened = false;
    };

    // Leases up to `count` arenas for one wave, with at most `wave_cap` arenas
    // in use at once. `granted` receives what the pool gave; fewer than `count`
    // means the pool answered throttled or at its own ceiling. Off: nothing is
    // granted.
    void LeaseWaveArenas(uint32_t count, uint32_t wave_cap, uint64_t now_ms,
                         std::vector<ArenaLease>& granted);

    // Returns one arena to the pool, stamped idle at `now_ms`.
    void ReleaseArena(uint64_t id, uint64_t now_ms);

    // Completes one arena of a submitted wave. A wave that closed, signalled
    // and reached its fence returns its arenas to the pool (`wave_complete`
    // true); a wave that did not stays out of the pool and its arena is
    // retired for the rest of the run, because the GPU may still be reading
    // it. Answers whether the arena went back to the pool.
    bool CompleteWaveArena(uint64_t id, uint64_t now_ms, bool wave_complete);

    // Records one wave whose command list could not confirm completion.
    void NoteWaveFailed();

    // Every arena that has left the pool since the last call (an idle trim, a
    // pressure release or a reset), appended to `out`. The caller frees the
    // host buffer that stood for each of them.
    void TakeDroppedArenas(std::vector<uint64_t>& out);

    // Bytes the pool holds live right now, idle arenas included.
    uint64_t ArenaPoolBytes() const;

    // ---- the commit-headroom valve (issue #580) ----

    // Bytes the pool holds in idle detile arenas right now, the staging buffers
    // the commit valve may trim. Zero while the wiring is off.
    uint64_t IdleArenaBytes() const;

    // Frees idle arenas until at least `max_bytes` is given back, or none is
    // left, and answers the bytes actually freed. Arenas are chosen least
    // recently idle first, with the id as the tie-break, and each is freed
    // whole, so the answer can exceed `max_bytes` by less than one arena. Every
    // arena that leaves is reported through TakeDroppedArenas as usual, so the
    // caller releases its host buffer. Zero while the wiring is off or nothing
    // is idle.
    uint64_t TrimArenasForCommitValve(uint64_t max_bytes, uint64_t now_ms);

    // The arena configuration the pool was built with (16 MiB arenas, the
    // burst caps and the idle trim delay). Immutable for the wiring's life.
    const DetileArenaConfig& ArenaConfig() const noexcept { return arena_config_; }

    // ---- the in-place texture update guard ----

    uint64_t NextUpdateGeneration();

    // Starts the guard for one texture's in-place update. `slices` is the
    // number of dirty subresources the update carries. Off, an invalid call,
    // or a guard already pending for the texture: false, and the caller copies
    // the way it did before the wiring existed.
    bool BeginTextureUpdate(uint64_t texture_id, uint32_t mip, uint32_t slices,
                            uint64_t generation);

    // Marks one slice staged and ready to copy. False when no update is pending
    // for the texture or the slice is out of range.
    bool NoteTextureSliceRead(uint64_t texture_id, uint32_t slice);

    // Commits the update. kNone: the new bytes may become visible and the
    // caller records its copies. kOutOfMemory or kIncompleteSlices: the
    // previous complete texture stays the visible one and the caller records
    // no copy for it.
    TextureUpdateFailure CommitTextureUpdate(uint64_t texture_id, bool out_of_memory);

    // Ends the pending update without committing. The previous complete
    // texture stays visible; kNone answers when nothing was pending.
    TextureUpdateFailure AbortTextureUpdate(uint64_t texture_id, TextureUpdateFailure reason);

    // The texture is gone (its resource was released): a pending update is
    // aborted, its guard state is forgotten and a live stream page it holds is
    // dropped.
    void ForgetTexture(uint64_t texture_id);

    // ---- the texture stream pager ----

    // Requests one streamed texture's staging page. Off: kServedFresh with no
    // bookkeeping. kRefusedYield and kDeferredYield ask the caller to keep the
    // dirty state and retry after the yield interval.
    StreamPageOutcome RequestStreamPage(uint64_t id, uint64_t bytes, uint64_t now_ms);

    // Drops the page from the live set and offers it to the bounded LIFO warm
    // pool.
    void ReleaseStreamPage(uint64_t id, uint64_t bytes);

    // ---- the mip dedup copy-out and compaction ----

    // Binds the kept-mip store the budget sample compacts, or null to unbind.
    void BindMipDedupStore(MipDedupStore* store) noexcept;

    // One lookup through the store's locked copy-out: the hit fields land in
    // `out` while the shared lock is held, so they stay the caller's own after
    // the lock drops. Off or unbound: false and `out` untouched.
    bool LookupKeptMip(const MipContentKey& key, MipDedupEntry& out);

    // The same lookup, and `copy_retained` is called with the copied hit while
    // the store's shared lock is still held, so a caller can copy the payload
    // the store-owned `retained` handle points at before an eviction can
    // release it. The callback must not call back into the store or the
    // wiring.
    bool LookupKeptMip(const MipContentKey& key, MipDedupEntry& out,
                       const MipDedupStore::RetainedCopyFn& copy_retained);

    // ---- state and counters ----

    // Forgets every piece of run state: every arena leaves the pool (reported
    // through TakeDroppedArenas), every pending update is aborted, the pager's
    // live and warm sets are cleared and the ladder starts over. The counters
    // are kept, because a measurement spans resets.
    void Reset();

    WiringCounts GetCounts() const;
    VramPressureLevel Level() const;
    bool UnderPressure() const;
    uint64_t AvailableVramBytes() const;
    MipDedupStore::CompactionSliceResult LastCompaction() const;

private:
    struct ArenaRecord {
        uint64_t id = 0;
        bool in_use = false;
        bool retired = false;
        uint64_t idle_since_ms = 0;
    };

    bool SyncLocked() noexcept;
    void ResetLocked();
    ArenaRecord* FindArenaLocked(uint64_t id);
    bool ReleaseArenaLocked(uint64_t id, uint64_t now_ms);
    bool EnsureUpdateSlotLocked(uint64_t texture_id);
    void TrimIdleArenasLocked(uint64_t now_ms);
    void ReleasePressureSpareLocked(uint64_t now_ms);
    void CompactKeptMipsLocked();

    DetileArenaConfig arena_config_{};
    VramPressureConfig ladder_config_{};
    StreamPagerConfig pager_config_{};

    mutable std::mutex mutex_;
    std::atomic<bool> enabled_{false};

    DetileScratchArenaPool pool_;
    VramPressureLadder ladder_;
    TextureStreamPager pager_;
    MipDedupStore* mip_store_ = nullptr;

    std::vector<ArenaRecord> arenas_;
    std::vector<uint64_t> dropped_;

    struct TrackedUpdate {
        InPlaceTextureUpdate update;
        uint64_t touched = 0;
    };
    std::unordered_map<uint64_t, TrackedUpdate> updates_;
    uint64_t touch_clock_ = 0;
    uint64_t update_generation_ = 0;

    VramPressureLevel level_ = VramPressureLevel::kNone;
    uint64_t available_vram_bytes_ = kNoBudgetAvailableBytes;
    MipDedupStore::CompactionSliceResult last_compaction_{};

    WiringCounts counts_{};
};

}  // namespace blackwall::gpu::pressure
