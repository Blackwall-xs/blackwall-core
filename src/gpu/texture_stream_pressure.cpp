// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/texture_stream_pressure.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace blackwall::gpu {

namespace {

// used / budget >= permille / 1000, exact where the products fit and scaled in
// long double otherwise, so a huge budget cannot overflow the comparison.
bool RatioAtLeastPermille(uint64_t used, uint64_t budget, uint32_t permille) noexcept {
    if (budget == 0) {
        return false;
    }
    if (used >= budget) {
        return true;
    }
    if (budget <= std::numeric_limits<uint64_t>::max() / 1000ull) {
        return used * 1000ull >= budget * static_cast<uint64_t>(permille);
    }
    return static_cast<long double>(used) / static_cast<long double>(budget) >=
           static_cast<long double>(permille) / 1000.0L;
}

}  // namespace

const char* VramPressureLevelName(VramPressureLevel level) noexcept {
    switch (level) {
        case VramPressureLevel::kNone: return "none";
        case VramPressureLevel::kElevated: return "elevated";
        case VramPressureLevel::kHigh: return "high";
        case VramPressureLevel::kCritical: return "critical";
    }
    return "none";
}

VramPressureLevel ClassifyVramPressure(uint64_t used_bytes, uint64_t budget_bytes,
                                       const VramPressureThresholds& thresholds) noexcept {
    if (budget_bytes == 0) {
        return VramPressureLevel::kNone;
    }
    if (used_bytes >= budget_bytes ||
        RatioAtLeastPermille(used_bytes, budget_bytes, thresholds.critical_permille)) {
        return VramPressureLevel::kCritical;
    }
    if (RatioAtLeastPermille(used_bytes, budget_bytes, thresholds.high_permille)) {
        return VramPressureLevel::kHigh;
    }
    if (RatioAtLeastPermille(used_bytes, budget_bytes, thresholds.elevated_permille)) {
        return VramPressureLevel::kElevated;
    }
    return VramPressureLevel::kNone;
}

// ---------------------------------------------------------------------------
// Detile scratch arenas
// ---------------------------------------------------------------------------

uint64_t DetileScratchBytesForBlocks(uint32_t width_texels, uint32_t height_texels,
                                     uint32_t block_bytes) noexcept {
    if (width_texels == 0 || height_texels == 0 || block_bytes == 0) {
        return 0;
    }
    const uint64_t blocks_x = (static_cast<uint64_t>(width_texels) + 3ull) / 4ull;
    const uint64_t blocks_y = (static_cast<uint64_t>(height_texels) + 3ull) / 4ull;
    if (blocks_x > std::numeric_limits<uint64_t>::max() / blocks_y) {
        return 0;
    }
    const uint64_t blocks = blocks_x * blocks_y;
    if (blocks > std::numeric_limits<uint64_t>::max() / block_bytes) {
        return 0;
    }
    return blocks * block_bytes;
}

uint64_t DetileScratchBytesForBc7(uint32_t width_texels, uint32_t height_texels) noexcept {
    return DetileScratchBytesForBlocks(width_texels, height_texels, 16u);
}

uint32_t DetileBurstArenaCap(const DetileArenaConfig& config, uint64_t available_vram_bytes,
                             VramPressureLevel pressure) noexcept {
    if (config.arena_bytes == 0 || config.max_burst_arenas == 0 ||
        available_vram_bytes == 0 || pressure == VramPressureLevel::kCritical) {
        return 0;
    }
    uint32_t cap = config.max_burst_arenas;
    // A burst may use at most 1 / vram_divisor of the available VRAM.
    const uint64_t divisor = config.vram_divisor == 0 ? 1u : config.vram_divisor;
    if (config.arena_bytes <= std::numeric_limits<uint64_t>::max() / divisor) {
        const uint64_t vram_cap = available_vram_bytes / (config.arena_bytes * divisor);
        if (vram_cap < cap) {
            cap = static_cast<uint32_t>(vram_cap);
        }
    }
    if (cap == 0) {
        return 0;
    }
    if (pressure == VramPressureLevel::kElevated) {
        return (cap + 1u) / 2u;
    }
    if (pressure == VramPressureLevel::kHigh) {
        return 1u;
    }
    return cap;
}

DetileWavePlan PlanDetileWave(const DetileArenaConfig& config,
                              const DetileWaveRequest& request) noexcept {
    DetileWavePlan plan;
    plan.arena_bytes = config.arena_bytes;
    if (config.arena_bytes == 0 || request.bytes == 0) {
        return plan;
    }
    const uint64_t needed = request.bytes / config.arena_bytes +
                            (request.bytes % config.arena_bytes != 0 ? 1ull : 0ull);
    if (needed > std::numeric_limits<uint32_t>::max()) {
        return plan;
    }
    plan.arenas_needed = static_cast<uint32_t>(needed);
    const uint32_t burst_cap =
        DetileBurstArenaCap(config, request.available_vram_bytes, request.pressure);
    plan.burst_cap_bytes = static_cast<uint64_t>(burst_cap) * config.arena_bytes;
    uint32_t per_wave = std::min(plan.arenas_needed, burst_cap);
    per_wave = std::min(per_wave, config.max_arenas);
    if (per_wave == 0) {
        return plan;
    }
    plan.arenas_per_wave = per_wave;
    plan.waves = (plan.arenas_needed + per_wave - 1u) / per_wave;
    plan.admitted = true;
    return plan;
}

const char* DetileArenaOutcomeName(DetileArenaOutcome outcome) noexcept {
    switch (outcome) {
        case DetileArenaOutcome::kAcquired: return "acquired";
        case DetileArenaOutcome::kThrottled: return "throttled";
        case DetileArenaOutcome::kOversize: return "oversize";
        case DetileArenaOutcome::kCeiling: return "ceiling";
        case DetileArenaOutcome::kInvalid: return "invalid";
    }
    return "invalid";
}

DetileScratchArenaPool::DetileScratchArenaPool(DetileArenaConfig config) : config_(config) {}

uint32_t DetileScratchArenaPool::InUseCount() const noexcept {
    uint32_t count = 0;
    for (const Arena& arena : arenas_) {
        if (arena.in_use) {
            ++count;
        }
    }
    return count;
}

uint32_t DetileScratchArenaPool::IdleCount() const noexcept {
    return ArenaCount() - InUseCount();
}

uint64_t DetileScratchArenaPool::LiveBytes() const noexcept {
    return static_cast<uint64_t>(arenas_.size()) * config_.arena_bytes;
}

uint64_t DetileScratchArenaPool::IdleBytes() const noexcept {
    return static_cast<uint64_t>(IdleCount()) * config_.arena_bytes;
}

DetileArenaOutcome DetileScratchArenaPool::Acquire(uint64_t bytes, uint32_t wave_cap,
                                                   uint64_t now_ms, DetileArenaLease& out) {
    out = DetileArenaLease{};
    if (bytes == 0 || config_.arena_bytes == 0) {
        return DetileArenaOutcome::kInvalid;
    }
    if (bytes > config_.arena_bytes) {
        stats_.refused_oversize += 1;
        return DetileArenaOutcome::kOversize;
    }
    if (wave_cap == 0 || InUseCount() >= wave_cap) {
        stats_.refused_throttled += 1;
        return DetileArenaOutcome::kThrottled;
    }
    // Reuse an idle arena first: an arena already pooled costs no new VRAM.
    for (Arena& arena : arenas_) {
        if (!arena.in_use) {
            arena.in_use = true;
            arena.idle_since_ms = now_ms;
            out.id = arena.id;
            out.bytes = bytes;
            out.arena_bytes = config_.arena_bytes;
            stats_.acquired += 1;
            stats_.reused += 1;
            return DetileArenaOutcome::kAcquired;
        }
    }
    if (arenas_.size() >= config_.max_arenas) {
        stats_.refused_ceiling += 1;
        return DetileArenaOutcome::kCeiling;
    }
    Arena arena;
    arena.id = next_id_++;
    arena.in_use = true;
    arena.idle_since_ms = now_ms;
    arenas_.push_back(arena);
    out.id = arena.id;
    out.bytes = bytes;
    out.arena_bytes = config_.arena_bytes;
    stats_.acquired += 1;
    return DetileArenaOutcome::kAcquired;
}

bool DetileScratchArenaPool::Release(uint64_t id, uint64_t now_ms) {
    for (Arena& arena : arenas_) {
        if (arena.id == id && arena.in_use) {
            arena.in_use = false;
            arena.idle_since_ms = now_ms;
            stats_.released += 1;
            return true;
        }
    }
    return false;
}

uint32_t DetileScratchArenaPool::TrimIdle(uint64_t now_ms, uint32_t max_arenas) {
    const uint64_t delay = config_.idle_trim_ms;
    std::vector<size_t> eligible;
    for (size_t i = 0; i < arenas_.size(); ++i) {
        const Arena& arena = arenas_[i];
        if (arena.in_use) {
            continue;
        }
        if (now_ms < arena.idle_since_ms || now_ms - arena.idle_since_ms < delay) {
            continue;
        }
        eligible.push_back(i);
    }
    std::sort(eligible.begin(), eligible.end(), [this](size_t left, size_t right) {
        if (arenas_[left].idle_since_ms != arenas_[right].idle_since_ms) {
            return arenas_[left].idle_since_ms < arenas_[right].idle_since_ms;
        }
        return arenas_[left].id < arenas_[right].id;
    });
    if (max_arenas != 0 && eligible.size() > max_arenas) {
        eligible.resize(max_arenas);
    }
    if (eligible.empty()) {
        return 0;
    }
    std::vector<uint64_t> ids;
    ids.reserve(eligible.size());
    for (const size_t index : eligible) {
        ids.push_back(arenas_[index].id);
    }
    const size_t before = arenas_.size();
    arenas_.erase(
        std::remove_if(arenas_.begin(), arenas_.end(),
                       [&ids](const Arena& arena) {
                           return std::find(ids.begin(), ids.end(), arena.id) != ids.end();
                       }),
        arenas_.end());
    const uint64_t trimmed = static_cast<uint64_t>(before - arenas_.size());
    stats_.trimmed_arenas += trimmed;
    stats_.trimmed_bytes += trimmed * config_.arena_bytes;
    return static_cast<uint32_t>(trimmed);
}

// ---------------------------------------------------------------------------
// The 4-level pressure ladder
// ---------------------------------------------------------------------------

VramPressureLadder::VramPressureLadder(VramPressureConfig config) : config_(config) {}

VramPressureLevel VramPressureLadder::Update(uint64_t used_bytes, uint64_t budget_bytes,
                                             uint64_t now_ms) {
    stats_.samples += 1;
    const VramPressureLevel level =
        ClassifyVramPressure(used_bytes, budget_bytes, config_.thresholds);
    if (level != level_) {
        stats_.level_changes += 1;
        level_ = level;
    }
    const bool pressured = static_cast<uint8_t>(level_) >=
                           static_cast<uint8_t>(config_.release_level);
    if (pressured) {
        if (!pressure_active_) {
            pressure_active_ = true;
            pressure_since_ms_ = now_ms;
            stats_.pressure_episodes += 1;
        }
    } else {
        pressure_active_ = false;
        pressure_since_ms_ = 0;
    }
    return level_;
}

bool VramPressureLadder::TimeToShed(uint64_t now_ms) const noexcept {
    if (!pressure_active_ || now_ms < pressure_since_ms_) {
        return false;
    }
    return now_ms - pressure_since_ms_ >= config_.idle_release_ms;
}

bool VramPressureLadder::RegisterSpareHeap(uint64_t id, uint64_t bytes) {
    if (id == 0 || bytes == 0) {
        return false;
    }
    for (Heap& heap : heaps_) {
        if (heap.id == id) {
            return false;
        }
    }
    Heap heap;
    heap.id = id;
    heap.bytes = bytes;
    heap.in_use = false;
    heaps_.push_back(heap);
    return true;
}

bool VramPressureLadder::MarkHeapInUse(uint64_t id) {
    for (Heap& heap : heaps_) {
        if (heap.id == id) {
            heap.in_use = true;
            return true;
        }
    }
    return false;
}

bool VramPressureLadder::MarkHeapIdle(uint64_t id) {
    for (Heap& heap : heaps_) {
        if (heap.id == id) {
            heap.in_use = false;
            return true;
        }
    }
    return false;
}

bool VramPressureLadder::RemoveSpareHeap(uint64_t id) {
    const auto it = std::find_if(heaps_.begin(), heaps_.end(),
                                 [id](const Heap& heap) { return heap.id == id; });
    if (it == heaps_.end()) {
        return false;
    }
    heaps_.erase(it);
    return true;
}

uint64_t VramPressureLadder::SpareHeapBytes() const noexcept {
    uint64_t total = 0;
    for (const Heap& heap : heaps_) {
        total += heap.bytes;
    }
    return total;
}

uint64_t VramPressureLadder::IdleSpareHeapBytes() const noexcept {
    uint64_t total = 0;
    for (const Heap& heap : heaps_) {
        if (!heap.in_use) {
            total += heap.bytes;
        }
    }
    return total;
}

uint64_t VramPressureLadder::ReleaseIdleSpareHeaps(uint64_t now_ms,
                                                   std::vector<uint64_t>* released_ids) {
    if (!pressure_active_ || now_ms < pressure_since_ms_ ||
        now_ms - pressure_since_ms_ < config_.idle_release_ms) {
        stats_.deferred += 1;
        return 0;
    }
    uint64_t released_bytes = 0;
    std::vector<Heap> kept;
    kept.reserve(heaps_.size());
    for (const Heap& heap : heaps_) {
        if (heap.in_use) {
            kept.push_back(heap);
            stats_.kept_in_use += 1;
            continue;
        }
        released_bytes += heap.bytes;
        stats_.releases += 1;
        if (released_ids != nullptr) {
            released_ids->push_back(heap.id);
        }
    }
    stats_.released_bytes += released_bytes;
    heaps_ = std::move(kept);
    return released_bytes;
}

// ---------------------------------------------------------------------------
// In-place texture update guard
// ---------------------------------------------------------------------------

const char* TextureUpdateFailureName(TextureUpdateFailure failure) noexcept {
    switch (failure) {
        case TextureUpdateFailure::kNone: return "none";
        case TextureUpdateFailure::kOutOfMemory: return "out_of_memory";
        case TextureUpdateFailure::kIncompleteSlices: return "incomplete_slices";
        case TextureUpdateFailure::kRefused: return "refused";
    }
    return "none";
}

bool InPlaceTextureUpdate::Begin(uint64_t texture_id, uint32_t mip, uint32_t slices,
                                 uint64_t generation, const uint8_t* payload,
                                 size_t payload_bytes) {
    if (texture_id == 0 || slices == 0 || state_.pending ||
        (payload == nullptr && payload_bytes != 0)) {
        return false;
    }
    state_.texture_id = texture_id;
    state_.mip = mip;
    state_.slices_expected = slices;
    state_.slices_read = 0;
    state_.candidate_generation = generation;
    state_.pending = true;
    state_.fallback_visible = false;
    state_.last_failure = TextureUpdateFailure::kNone;
    candidate_payload_.clear();
    if (payload_bytes != 0) {
        // Only add to the null pointer when there is a range to read.
        candidate_payload_.assign(payload, payload + payload_bytes);
    }
    slice_read_.assign(slices, false);
    stats_.begun += 1;
    return true;
}

bool InPlaceTextureUpdate::NoteSliceRead(uint32_t slice) {
    if (!state_.pending || slice >= state_.slices_expected) {
        return false;
    }
    if (slice_read_[slice]) {
        return true;
    }
    slice_read_[slice] = true;
    state_.slices_read += 1;
    return true;
}

void InPlaceTextureUpdate::Fail(TextureUpdateFailure failure) {
    const bool had_visible = state_.visible_generation != 0 || !visible_payload_.empty();
    state_.pending = false;
    state_.candidate_generation = 0;
    // The flag means a previous complete texture stayed visible, so it is only
    // true when there was one to keep.
    state_.fallback_visible = had_visible;
    state_.last_failure = failure;
    candidate_payload_.clear();
    switch (failure) {
        case TextureUpdateFailure::kOutOfMemory: stats_.failed_oom += 1; break;
        case TextureUpdateFailure::kIncompleteSlices: stats_.failed_incomplete += 1; break;
        default: break;
    }
    if (had_visible) {
        stats_.fallback_retained += 1;
    }
}

bool InPlaceTextureUpdate::Commit(bool out_of_memory) {
    if (!state_.pending) {
        return false;
    }
    if (out_of_memory) {
        Fail(TextureUpdateFailure::kOutOfMemory);
        return false;
    }
    if (state_.slices_read != state_.slices_expected) {
        Fail(TextureUpdateFailure::kIncompleteSlices);
        return false;
    }
    state_.visible_generation = state_.candidate_generation;
    state_.candidate_generation = 0;
    state_.pending = false;
    state_.fallback_visible = false;
    state_.last_failure = TextureUpdateFailure::kNone;
    visible_payload_ = std::move(candidate_payload_);
    candidate_payload_.clear();
    slice_read_.clear();
    stats_.committed += 1;
    return true;
}

bool InPlaceTextureUpdate::Abort(TextureUpdateFailure reason) {
    if (!state_.pending) {
        return false;
    }
    stats_.aborted += 1;
    Fail(reason == TextureUpdateFailure::kNone ? TextureUpdateFailure::kIncompleteSlices : reason);
    return true;
}

// ---------------------------------------------------------------------------
// Texture stream pager
// ---------------------------------------------------------------------------

const char* StreamPageOutcomeName(StreamPageOutcome outcome) noexcept {
    switch (outcome) {
        case StreamPageOutcome::kServedWarm: return "served_warm";
        case StreamPageOutcome::kServedFresh: return "served_fresh";
        case StreamPageOutcome::kDeferredYield: return "deferred_yield";
        case StreamPageOutcome::kRefusedYield: return "refused_yield";
        case StreamPageOutcome::kTooLarge: return "too_large";
        case StreamPageOutcome::kInvalid: return "invalid";
    }
    return "invalid";
}

TextureStreamPager::TextureStreamPager(StreamPagerConfig config) : config_(config) {}

void TextureStreamPager::TrimWarmPool() {
    // The warm pool is a LIFO stack: the most recent page sits at the back and
    // eviction takes from the front, the least recently used end.
    while (!warm_.empty() &&
           (warm_.size() > config_.warm_pool_max_entries ||
            warm_bytes_ > config_.warm_pool_max_bytes)) {
        warm_bytes_ -= warm_.front().bytes;
        warm_.erase(warm_.begin());
        stats_.warm_evictions += 1;
    }
}

StreamPageOutcome TextureStreamPager::Request(uint64_t id, uint64_t bytes, uint64_t now_ms) {
    stats_.requests += 1;
    if (Yielding(now_ms)) {
        stats_.deferred += 1;
        return StreamPageOutcome::kDeferredYield;
    }
    if (id == 0 || bytes == 0) {
        stats_.invalid += 1;
        return StreamPageOutcome::kInvalid;
    }
    if (bytes > config_.budget_bytes) {
        stats_.too_large += 1;
        return StreamPageOutcome::kTooLarge;
    }
    // Warm pages are looked up from the top of the LIFO stack down, so the
    // most recently returned page is the first one tried.
    for (size_t i = warm_.size(); i > 0; --i) {
        const WarmPage& page = warm_[i - 1];
        if (page.id != id) {
            continue;
        }
        if (live_bytes_ + page.bytes > config_.budget_bytes) {
            stats_.refused += 1;
            stats_.yields += 1;
            yield_until_ms_ = now_ms + config_.refusal_yield_ms;
            return StreamPageOutcome::kRefusedYield;
        }
        const uint64_t warm_page_bytes = page.bytes;
        warm_.erase(warm_.begin() + static_cast<std::ptrdiff_t>(i - 1));
        warm_bytes_ -= warm_page_bytes;
        live_.push_back(LivePage{id, warm_page_bytes});
        live_bytes_ += warm_page_bytes;
        stats_.warm_hits += 1;
        return StreamPageOutcome::kServedWarm;
    }
    for (const LivePage& page : live_) {
        if (page.id == id) {
            stats_.fresh += 1;
            return StreamPageOutcome::kServedFresh;
        }
    }
    if (live_bytes_ + bytes > config_.budget_bytes) {
        stats_.refused += 1;
        stats_.yields += 1;
        yield_until_ms_ = now_ms + config_.refusal_yield_ms;
        return StreamPageOutcome::kRefusedYield;
    }
    live_.push_back(LivePage{id, bytes});
    live_bytes_ += bytes;
    stats_.fresh += 1;
    return StreamPageOutcome::kServedFresh;
}

bool TextureStreamPager::ReturnToWarmPool(uint64_t id, uint64_t bytes) {
    if (id == 0 || bytes == 0 || config_.warm_pool_max_entries == 0 ||
        config_.warm_pool_max_bytes == 0) {
        return false;
    }
    if (config_.warm_page_max_bytes != 0 && bytes > config_.warm_page_max_bytes) {
        // Per-object idle cap: one page larger than the cap is not pooled.
        stats_.warm_cap_refusals += 1;
        return false;
    }
    // A live page is not released yet. Pooling it as well would put the same id
    // in both sets and charge its bytes to the budget a second time when the
    // warm entry is served.
    for (const LivePage& page : live_) {
        if (page.id == id) {
            return false;
        }
    }
    for (size_t i = 0; i < warm_.size(); ++i) {
        if (warm_[i].id == id) {
            warm_bytes_ -= warm_[i].bytes;
            warm_.erase(warm_.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    warm_.push_back(WarmPage{id, bytes});
    warm_bytes_ += bytes;
    stats_.warm_pushes += 1;
    TrimWarmPool();
    return true;
}

uint64_t TextureStreamPager::Release(uint64_t id) {
    for (size_t i = 0; i < live_.size(); ++i) {
        if (live_[i].id == id) {
            const uint64_t bytes = live_[i].bytes;
            live_.erase(live_.begin() + static_cast<std::ptrdiff_t>(i));
            live_bytes_ -= bytes;
            return bytes;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Streamed mip-residency pressure report (issue #764)
// ---------------------------------------------------------------------------

std::string FormatMipResidencyPressureReport(const MipResidencyPressureReport& report) {
    std::string line = "active=";
    line += report.active ? "1" : "0";
    line += " level=";
    line += VramPressureLevelName(report.level);
    line += " promotions=" + std::to_string(report.promotions);
    line += " demotions=" + std::to_string(report.demotions);
    line += " oom_refusals=" + std::to_string(report.out_of_memory_refusals);
    return line;
}

}  // namespace blackwall::gpu
