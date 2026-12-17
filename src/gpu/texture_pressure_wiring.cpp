// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/texture_pressure_wiring.h"

#include "blackwall/gpu/fence_wait.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <utility>

namespace blackwall::gpu::pressure {

namespace {

constexpr uint32_t kShedLogLineCap = 32;

}  // namespace

bool TexturePressureSwitchIsOn(const char* value) noexcept {
    // Opt-in: the one exact value "1" arms the wiring. Everything else,
    // including a value that only starts with a 1 or carries spaces, leaves the
    // texture paths unchanged.
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool TexturePressureWiringEnabled() noexcept {
    // Read on every call rather than cached: a test that flips the variable in
    // its own process must see the flip.
#if defined(_MSC_VER)
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, kWiringSwitchEnvVar) != 0) {
        value = nullptr;
    }
    const bool enabled = TexturePressureSwitchIsOn(value);
    std::free(value);
    return enabled;
#else
    return TexturePressureSwitchIsOn(std::getenv(kWiringSwitchEnvVar));
#endif
}

TexturePressureWiring::TexturePressureWiring(const DetileArenaConfig& arenas,
                                             const VramPressureConfig& ladder,
                                             const StreamPagerConfig& pager)
    : arena_config_(arenas),
      ladder_config_(ladder),
      pager_config_(pager),
      pool_(arenas),
      ladder_(ladder),
      pager_(pager) {}

bool TexturePressureWiring::SyncLocked() noexcept {
    const bool enabled = TexturePressureWiringEnabled();
    if (enabled != enabled_.load(std::memory_order_acquire)) {
        // The switch flipped. What the wiring holds describes only the part of
        // the run it watched, so it is forgotten rather than trusted: every
        // arena leaves (its host buffer is reported through TakeDroppedArenas),
        // pending updates are aborted, the stream pager starts empty and the
        // ladder starts over. The counters keep counting.
        ResetLocked();
        enabled_.store(enabled, std::memory_order_release);
    }
    return enabled;
}

bool TexturePressureWiring::ObserveSwitch() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return SyncLocked();
}

TexturePressureWiring::ArenaRecord* TexturePressureWiring::FindArenaLocked(uint64_t id) {
    for (ArenaRecord& record : arenas_) {
        if (record.id == id) {
            return &record;
        }
    }
    return nullptr;
}

void TexturePressureWiring::ResetLocked() {
    for (auto& entry : updates_) {
        if (entry.second.update.Pending()) {
            entry.second.update.Abort(TextureUpdateFailure::kRefused);
            counts_.updates_aborted += 1;
        }
    }
    updates_.clear();
    for (const ArenaRecord& record : arenas_) {
        dropped_.push_back(record.id);
    }
    arenas_.clear();
    pool_ = DetileScratchArenaPool(arena_config_);
    ladder_ = VramPressureLadder(ladder_config_);
    pager_ = TextureStreamPager(pager_config_);
    level_ = VramPressureLevel::kNone;
    available_vram_bytes_ = kNoBudgetAvailableBytes;
    last_compaction_ = MipDedupStore::CompactionSliceResult{};
}

void TexturePressureWiring::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    ResetLocked();
}

// ---------------------------------------------------------------------------
// The VRAM budget path and the detile scratch arenas
// ---------------------------------------------------------------------------

void TexturePressureWiring::TrimIdleArenasLocked(uint64_t now_ms) {
    const uint32_t trimmed = pool_.TrimIdle(now_ms);
    if (trimmed == 0) {
        return;
    }
    const uint64_t delay = pool_.Config().idle_trim_ms;
    std::vector<uint64_t> gone;
    gone.reserve(trimmed);
    for (const ArenaRecord& record : arenas_) {
        if (record.in_use) {
            continue;
        }
        if (now_ms >= record.idle_since_ms && now_ms - record.idle_since_ms >= delay) {
            gone.push_back(record.id);
        }
    }
    for (const uint64_t id : gone) {
        arenas_.erase(std::remove_if(arenas_.begin(), arenas_.end(),
                                     [id](const ArenaRecord& record) { return record.id == id; }),
                      arenas_.end());
        ladder_.RemoveSpareHeap(id);
        dropped_.push_back(id);
        counts_.arenas_trimmed_idle += 1;
    }
}

void TexturePressureWiring::ReleasePressureSpareLocked(uint64_t now_ms) {
    std::vector<uint64_t> released;
    const uint64_t bytes = ladder_.ReleaseIdleSpareHeaps(now_ms, &released);
    if (released.empty()) {
        // The pressure has not held long enough yet.
        return;
    }
    // The ladder releases every idle spare heap once pressure has lasted its
    // idle release delay. The newest idle arena's stamp is the instant all of
    // them are trimmable at, so one pool trim drops exactly the released set.
    uint64_t latest_idle = 0;
    for (const uint64_t id : released) {
        const ArenaRecord* record = nullptr;
        for (const ArenaRecord& candidate : arenas_) {
            if (candidate.id == id) {
                record = &candidate;
                break;
            }
        }
        if (record != nullptr && record->idle_since_ms > latest_idle) {
            latest_idle = record->idle_since_ms;
        }
    }
    (void)pool_.TrimIdle(latest_idle + arena_config_.idle_trim_ms);
    for (const uint64_t id : released) {
        const auto it = std::remove_if(arenas_.begin(), arenas_.end(),
                                       [id](const ArenaRecord& record) { return record.id == id; });
        if (it == arenas_.end()) {
            continue;
        }
        arenas_.erase(it, arenas_.end());
        dropped_.push_back(id);
        counts_.arenas_trimmed_pressure += 1;
    }
    counts_.pressure_releases += 1;
    counts_.pressure_released_bytes += bytes;
}

void TexturePressureWiring::CompactKeptMipsLocked() {
    if (mip_store_ == nullptr) {
        return;
    }
    MipDedupStore::CompactionSlice slice;
    slice.max_entries = kMipCompactionMaxEntries;
    // Under elevated pressure the kept mips are compacted down to half their
    // cap; at high or critical pressure the slice evicts down to nothing. One
    // slice is bounded, so a single sample never stalls on the whole store.
    slice.target_bytes =
        level_ == VramPressureLevel::kElevated ? mip_store_->CapBytes() / 2 : 0;
    const MipDedupStore::CompactionSliceResult result = mip_store_->CompactSlice(slice);
    last_compaction_ = result;
    counts_.compaction_slices += 1;
    counts_.compaction_entries += result.entries_removed;
    counts_.compaction_bytes += result.bytes_removed;
}

VramPressureLevel TexturePressureWiring::SampleVramBudget(uint64_t used_bytes,
                                                          uint64_t budget_bytes,
                                                          uint64_t now_ms) {
    VramPressureLevel sampled = VramPressureLevel::kNone;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!SyncLocked()) {
            return VramPressureLevel::kNone;
        }
        counts_.budget_samples += 1;
        level_ = ladder_.Update(used_bytes, budget_bytes, now_ms);
        if (budget_bytes == 0) {
            available_vram_bytes_ = kNoBudgetAvailableBytes;
        } else {
            available_vram_bytes_ = budget_bytes > used_bytes ? budget_bytes - used_bytes : 0;
        }
        sampled = level_;
        if (!ResidencyHeartbeatEnabled()) {
            if (ladder_.UnderPressure()) {
                // Under pressure the pool's own idle trim is held back: the
                // arenas are the ladder's spare heaps and leave together once
                // pressure has lasted the ladder's ~1 s rule.
                ReleasePressureSpareLocked(now_ms);
            } else {
                TrimIdleArenasLocked(now_ms);
            }
            if (static_cast<uint8_t>(level_) >=
                static_cast<uint8_t>(VramPressureLevel::kElevated)) {
                CompactKeptMipsLocked();
            }
            return sampled;
        }
    }
    // Heartbeat path: the lock is dropped before the shed decision and the
    // compaction run, so a release callback can reenter the wiring.
    (void)PollResidencyShed(now_ms);
    return sampled;
}

TexturePressureWiring::ResidencyShedDecision TexturePressureWiring::PollResidencyShed(
    uint64_t now_ms) {
    ResidencyShedDecision decision;
    struct Snapshot {
        bool due = false;
        bool under_pressure = false;
        VramPressureLevel level = VramPressureLevel::kNone;
        uint64_t idle_trim_ms = 0;
        uint64_t arena_bytes = 0;
        std::vector<ArenaRecord> arenas;
        MipDedupStore* store = nullptr;
    };
    Snapshot snap;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!SyncLocked() || !ResidencyHeartbeatEnabled()) {
            return decision;
        }
        snap.due = ladder_.TimeToShed(now_ms);
        snap.under_pressure = ladder_.UnderPressure();
        snap.level = level_;
        snap.idle_trim_ms = arena_config_.idle_trim_ms;
        snap.arena_bytes = arena_config_.arena_bytes;
        snap.arenas = arenas_;
        snap.store = mip_store_;
    }
    decision.due = snap.due;
    decision.level = snap.level;
    std::vector<uint64_t> planned;
    if (snap.due) {
        for (const ArenaRecord& record : snap.arenas) {
            if (!record.in_use) planned.push_back(record.id);
        }
    } else if (!snap.under_pressure) {
        for (const ArenaRecord& record : snap.arenas) {
            if (!record.in_use && now_ms >= record.idle_since_ms &&
                now_ms - record.idle_since_ms >= snap.idle_trim_ms) {
                planned.push_back(record.id);
            }
        }
    }
    decision.idle_arenas = static_cast<uint32_t>(planned.size());
    decision.released_arena_bytes =
        static_cast<uint64_t>(planned.size()) * snap.arena_bytes;

    MipDedupStore::CompactionSliceResult compaction{};
    bool compacted = false;
    if (snap.store != nullptr &&
        static_cast<uint8_t>(snap.level) >= static_cast<uint8_t>(VramPressureLevel::kElevated)) {
        // Decided and run outside the residency lock: CompactSlice invokes
        // the store's release callback and must never hold this lock.
        MipDedupStore::CompactionSlice slice;
        slice.max_entries = kMipCompactionMaxEntries;
        slice.target_bytes =
            snap.level == VramPressureLevel::kElevated ? snap.store->CapBytes() / 2 : 0;
        compaction = snap.store->CompactSlice(slice);
        compacted = compaction.ran;
        decision.compacted_entries = static_cast<uint32_t>(compaction.entries_removed);
        decision.compacted_bytes = compaction.bytes_removed;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!SyncLocked()) {
            return decision;
        }
        if (snap.due) {
            ReleasePressureSpareLocked(now_ms);
        } else if (!snap.under_pressure) {
            TrimIdleArenasLocked(now_ms);
        }
        if (compacted) {
            last_compaction_ = compaction;
            counts_.compaction_slices += 1;
            counts_.compaction_entries += compaction.entries_removed;
            counts_.compaction_bytes += compaction.bytes_removed;
        }
        decision.shed = decision.idle_arenas != 0 || compacted;
        if (decision.due || decision.shed) {
            counts_.heartbeat_sheds += 1;
        } else {
            counts_.heartbeat_sheds_skipped += 1;
        }
    }
    if (decision.due || decision.shed) {
        static std::atomic<uint32_t> emitted{0};
        if (emitted.fetch_add(1, std::memory_order_relaxed) < kShedLogLineCap) {
            char line[192] = {};
            std::snprintf(line, sizeof(line),
                          "shed due=%d level=%s arenas=%u bytes=%llu mip_entries=%u mip_bytes=%llu",
                          decision.due ? 1 : 0, VramPressureLevelName(decision.level),
                          decision.idle_arenas,
                          static_cast<unsigned long long>(decision.released_arena_bytes),
                          decision.compacted_entries,
                          static_cast<unsigned long long>(decision.compacted_bytes));
            std::fprintf(stderr, "[Blackwall][residency] %s\n", line);
        }
    }
    return decision;
}

TexturePressureWiring::DetileBatchPlan TexturePressureWiring::PlanDetileBatch(
    uint64_t total_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    DetileBatchPlan plan;
    if (!SyncLocked()) {
        return plan;
    }
    counts_.batches_planned += 1;
    plan.active = true;
    DetileWaveRequest request;
    request.bytes = total_bytes;
    request.available_vram_bytes = available_vram_bytes_;
    request.pressure = level_;
    const DetileWavePlan wave = PlanDetileWave(arena_config_, request);
    plan.admitted = wave.admitted;
    plan.arena_bytes = wave.arena_bytes;
    plan.arenas_per_wave = wave.arenas_per_wave;
    plan.waves = wave.waves;
    plan.level = level_;
    if (wave.admitted) {
        counts_.waves_planned += wave.waves;
    } else {
        counts_.batches_refused += 1;
    }
    return plan;
}

void TexturePressureWiring::LeaseWaveArenas(uint32_t count, uint32_t wave_cap, uint64_t now_ms,
                                            std::vector<ArenaLease>& granted) {
    granted.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        DetileArenaLease lease;
        const DetileArenaOutcome outcome =
            pool_.Acquire(arena_config_.arena_bytes, wave_cap, now_ms, lease);
        if (outcome != DetileArenaOutcome::kAcquired) {
            break;
        }
        ArenaRecord* record = FindArenaLocked(lease.id);
        bool opened = false;
        if (record == nullptr) {
            arenas_.push_back(ArenaRecord{lease.id, true, false, now_ms});
            ladder_.RegisterSpareHeap(lease.id, arena_config_.arena_bytes);
            opened = true;
            counts_.arenas_opened += 1;
        } else {
            record->in_use = true;
            counts_.arenas_reused += 1;
        }
        ladder_.MarkHeapInUse(lease.id);
        counts_.arenas_leased += 1;
        granted.push_back(ArenaLease{lease.id, opened});
    }
}

bool TexturePressureWiring::ReleaseArenaLocked(uint64_t id, uint64_t now_ms) {
    ArenaRecord* record = FindArenaLocked(id);
    if (record == nullptr || record->retired) {
        return false;
    }
    if (!pool_.Release(id, now_ms)) {
        return false;
    }
    record->in_use = false;
    record->idle_since_ms = now_ms;
    ladder_.MarkHeapIdle(id);
    counts_.arenas_released += 1;
    return true;
}

void TexturePressureWiring::ReleaseArena(uint64_t id, uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return;
    }
    (void)ReleaseArenaLocked(id, now_ms);
}

bool TexturePressureWiring::CompleteWaveArena(uint64_t id, uint64_t now_ms,
                                              bool wave_complete) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return false;
    }
    if (wave_complete) {
        return ReleaseArenaLocked(id, now_ms);
    }
    ArenaRecord* record = FindArenaLocked(id);
    if (record == nullptr || record->retired) {
        return false;
    }
    // The wave did not confirm GPU completion: the arena stays leased and is
    // never returned to the pool, so no later wave can rewrite its host
    // buffer while the GPU may still be reading it.
    record->retired = true;
    counts_.arenas_retired += 1;
    return false;
}

void TexturePressureWiring::NoteWaveFailed() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return;
    }
    counts_.waves_failed += 1;
}

void TexturePressureWiring::TakeDroppedArenas(std::vector<uint64_t>& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    out.insert(out.end(), dropped_.begin(), dropped_.end());
    dropped_.clear();
}

uint64_t TexturePressureWiring::ArenaPoolBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pool_.LiveBytes();
}

uint64_t TexturePressureWiring::IdleArenaBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled_.load(std::memory_order_acquire)) {
        return 0;
    }
    uint64_t idle = 0;
    for (const ArenaRecord& record : arenas_) {
        if (!record.in_use && !record.retired) {
            idle += 1;
        }
    }
    return idle * arena_config_.arena_bytes;
}

uint64_t TexturePressureWiring::TrimArenasForCommitValve(uint64_t max_bytes, uint64_t now_ms) {
    if (max_bytes == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return 0;
    }
    const uint64_t arena_bytes = arena_config_.arena_bytes;
    if (arena_bytes == 0) {
        return 0;
    }
    // The idle delay is the normal rule; a commit-valve trim makes every idle
    // arena eligible now, which is the same rule evaluated `idle_trim_ms` later.
    const uint64_t delay = arena_config_.idle_trim_ms;
    const uint64_t forced_now =
        now_ms > std::numeric_limits<uint64_t>::max() - delay
            ? std::numeric_limits<uint64_t>::max()
            : now_ms + delay;
    std::vector<const ArenaRecord*> eligible;
    for (const ArenaRecord& record : arenas_) {
        if (!record.in_use && !record.retired && forced_now >= record.idle_since_ms &&
            forced_now - record.idle_since_ms >= delay) {
            eligible.push_back(&record);
        }
    }
    if (eligible.empty()) {
        return 0;
    }
    std::sort(eligible.begin(), eligible.end(),
              [](const ArenaRecord* left, const ArenaRecord* right) {
                  if (left->idle_since_ms != right->idle_since_ms) {
                      return left->idle_since_ms < right->idle_since_ms;
                  }
                  return left->id < right->id;
              });
    // Whole arenas are dropped, so a partial byte request rounds up to the
    // first arena count that gives at least `max_bytes` back.
    uint64_t needed_arenas = (max_bytes - 1) / arena_bytes + 1;
    if (needed_arenas > eligible.size()) {
        needed_arenas = eligible.size();
    }
    if (needed_arenas == 0) {
        return 0;
    }
    const uint32_t requested =
        needed_arenas > std::numeric_limits<uint32_t>::max()
            ? std::numeric_limits<uint32_t>::max()
            : static_cast<uint32_t>(needed_arenas);
    const uint32_t trimmed = pool_.TrimIdle(forced_now, requested);
    if (trimmed == 0) {
        return 0;
    }
    std::vector<uint64_t> selected;
    selected.reserve(trimmed);
    for (uint32_t i = 0; i < trimmed && i < eligible.size(); ++i) {
        selected.push_back(eligible[i]->id);
    }
    uint64_t freed = 0;
    for (const uint64_t id : selected) {
        arenas_.erase(std::remove_if(arenas_.begin(), arenas_.end(),
                                     [id](const ArenaRecord& record) { return record.id == id; }),
                      arenas_.end());
        ladder_.RemoveSpareHeap(id);
        dropped_.push_back(id);
        counts_.arenas_trimmed_idle += 1;
        freed += arena_bytes;
    }
    return freed;
}

// ---------------------------------------------------------------------------
// The in-place texture update guard
// ---------------------------------------------------------------------------

uint64_t TexturePressureWiring::NextUpdateGeneration() {
    std::lock_guard<std::mutex> lock(mutex_);
    update_generation_ += 1;
    return update_generation_;
}

bool TexturePressureWiring::EnsureUpdateSlotLocked(uint64_t texture_id) {
    if (updates_.find(texture_id) != updates_.end()) {
        return true;
    }
    if (updates_.size() < kMaxTrackedTextures) {
        return true;
    }
    // The table is bounded: the oldest guard that has no update pending is
    // dropped. A table whose every guard is pending refuses the new one, which
    // leaves the caller on the copy path it took before the wiring existed.
    auto oldest = updates_.end();
    for (auto it = updates_.begin(); it != updates_.end(); ++it) {
        if (it->second.update.Pending()) {
            continue;
        }
        if (oldest == updates_.end() || it->second.touched < oldest->second.touched) {
            oldest = it;
        }
    }
    if (oldest == updates_.end()) {
        return false;
    }
    updates_.erase(oldest);
    return true;
}

bool TexturePressureWiring::BeginTextureUpdate(uint64_t texture_id, uint32_t mip,
                                               uint32_t slices, uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return false;
    }
    if (texture_id == 0 || slices == 0 || generation == 0) {
        return false;
    }
    if (!EnsureUpdateSlotLocked(texture_id)) {
        return false;
    }
    TrackedUpdate& tracked = updates_[texture_id];
    if (!tracked.update.Begin(texture_id, mip, slices, generation, nullptr, 0)) {
        return false;
    }
    tracked.touched = ++touch_clock_;
    counts_.updates_begun += 1;
    return true;
}

bool TexturePressureWiring::NoteTextureSliceRead(uint64_t texture_id, uint32_t slice) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return false;
    }
    const auto it = updates_.find(texture_id);
    if (it == updates_.end()) {
        return false;
    }
    return it->second.update.NoteSliceRead(slice);
}

TextureUpdateFailure TexturePressureWiring::CommitTextureUpdate(uint64_t texture_id,
                                                                bool out_of_memory) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return TextureUpdateFailure::kNone;
    }
    const auto it = updates_.find(texture_id);
    if (it == updates_.end()) {
        return TextureUpdateFailure::kNone;
    }
    InPlaceTextureUpdate& guard = it->second.update;
    it->second.touched = ++touch_clock_;
    if (guard.Commit(out_of_memory)) {
        counts_.updates_committed += 1;
        return TextureUpdateFailure::kNone;
    }
    const TextureUpdateFailure failure = guard.State().last_failure;
    if (failure == TextureUpdateFailure::kOutOfMemory) {
        counts_.updates_failed_oom += 1;
    } else if (failure == TextureUpdateFailure::kIncompleteSlices) {
        counts_.updates_failed_incomplete += 1;
    }
    if (guard.State().fallback_visible) {
        counts_.updates_fallback_retained += 1;
    }
    return failure;
}

TextureUpdateFailure TexturePressureWiring::AbortTextureUpdate(uint64_t texture_id,
                                                               TextureUpdateFailure reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return TextureUpdateFailure::kNone;
    }
    const auto it = updates_.find(texture_id);
    if (it == updates_.end() || !it->second.update.Pending()) {
        return TextureUpdateFailure::kNone;
    }
    it->second.update.Abort(reason);
    it->second.touched = ++touch_clock_;
    counts_.updates_aborted += 1;
    if (it->second.update.State().fallback_visible) {
        counts_.updates_fallback_retained += 1;
    }
    return it->second.update.State().last_failure;
}

void TexturePressureWiring::ForgetTexture(uint64_t texture_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return;
    }
    const auto it = updates_.find(texture_id);
    if (it != updates_.end()) {
        if (it->second.update.Pending()) {
            it->second.update.Abort(TextureUpdateFailure::kRefused);
            counts_.updates_aborted += 1;
        }
        updates_.erase(it);
    }
    (void)pager_.Release(texture_id);
}

// ---------------------------------------------------------------------------
// The texture stream pager
// ---------------------------------------------------------------------------

StreamPageOutcome TexturePressureWiring::RequestStreamPage(uint64_t id, uint64_t bytes,
                                                           uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return StreamPageOutcome::kServedFresh;
    }
    const StreamPageOutcome outcome = pager_.Request(id, bytes, now_ms);
    counts_.stream_requests += 1;
    switch (outcome) {
        case StreamPageOutcome::kServedWarm: counts_.stream_warm_hits += 1; break;
        case StreamPageOutcome::kServedFresh: counts_.stream_fresh += 1; break;
        case StreamPageOutcome::kRefusedYield: counts_.stream_refused += 1; break;
        case StreamPageOutcome::kDeferredYield: counts_.stream_deferred += 1; break;
        case StreamPageOutcome::kTooLarge: counts_.stream_too_large += 1; break;
        default: break;
    }
    return outcome;
}

void TexturePressureWiring::ReleaseStreamPage(uint64_t id, uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked()) {
        return;
    }
    (void)pager_.Release(id);
    const uint64_t refusals_before = pager_.GetStats().warm_cap_refusals;
    (void)pager_.ReturnToWarmPool(id, bytes);
    counts_.stream_idle_cap_refusals += pager_.GetStats().warm_cap_refusals - refusals_before;
}

// ---------------------------------------------------------------------------
// The mip dedup copy-out and compaction
// ---------------------------------------------------------------------------

void TexturePressureWiring::BindMipDedupStore(MipDedupStore* store) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    mip_store_ = store;
}

bool TexturePressureWiring::LookupKeptMip(const MipContentKey& key, MipDedupEntry& out) {
    return LookupKeptMip(key, out, MipDedupStore::RetainedCopyFn{});
}

bool TexturePressureWiring::LookupKeptMip(
    const MipContentKey& key, MipDedupEntry& out,
    const MipDedupStore::RetainedCopyFn& copy_retained) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!SyncLocked() || mip_store_ == nullptr) {
        return false;
    }
    counts_.mip_lookups += 1;
    MipDedupEntry copy{};
    if (!mip_store_->LookupCopyAnd(key, copy, copy_retained)) {
        return false;
    }
    out = copy;
    counts_.mip_hits += 1;
    return true;
}

// ---------------------------------------------------------------------------
// State and counters
// ---------------------------------------------------------------------------

WiringCounts TexturePressureWiring::GetCounts() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return counts_;
}

VramPressureLevel TexturePressureWiring::Level() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return level_;
}

bool TexturePressureWiring::UnderPressure() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ladder_.UnderPressure();
}

uint64_t TexturePressureWiring::AvailableVramBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return available_vram_bytes_;
}

MipDedupStore::CompactionSliceResult TexturePressureWiring::LastCompaction() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_compaction_;
}

}  // namespace blackwall::gpu::pressure
