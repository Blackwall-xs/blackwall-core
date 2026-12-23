// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/descriptor_mirror.h"

#include "blackwall/gpu/rdna2_native.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace blackwall::gpu {

namespace {

// Issue #1063: a slot's fence token only ever moves forward. A preempted
// marker holding an older token must not overwrite a newer token another
// thread already published for the same slot.
void StoreSlotFenceMax(std::atomic<uint64_t>& target, uint64_t token) noexcept {
    uint64_t current = target.load(std::memory_order_acquire);
    while (current < token &&
           !target.compare_exchange_weak(current, token, std::memory_order_acq_rel,
                                         std::memory_order_acquire)) {
    }
}

}  // namespace
namespace {

constexpr uint32_t kBitsPerWord = 64u;

// The shard a console slot belongs to. A plain multiplicative mix, so a title's
// descriptors spread over the shards instead of running into one; nothing here
// is a hash a title can predict or needs to.
uint32_t ShardIndex(uint32_t slot, uint32_t shard_count) noexcept {
    uint32_t h = slot * 2654435761u;
    h ^= h >> 16;
    return shard_count == 0 ? 0 : h % shard_count;
}

uint32_t TrailingZeroes(uint64_t value) noexcept {
#if defined(_MSC_VER)
    unsigned long index = 0;
    _BitScanForward64(&index, value);
    return static_cast<uint32_t>(index);
#else
    return static_cast<uint32_t>(__builtin_ctzll(value));
#endif
}

}  // namespace

namespace {

// Issue #531: one reading of a published limit value, shared by
// `HostDescriptorLimitFromValue` and the probe's `from_environment` answer so
// the two cannot call one string differently. True only for a non-empty run of
// decimal digits that is neither zero nor past 32 bits; anything else leaves
// the default in place, exactly as an absent value does.
bool ParseDescriptorLimit(const char* value, uint32_t& out) noexcept {
    if (value == nullptr || value[0] == '\0') return false;
    uint64_t parsed = 0;
    for (const char* p = value; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
        parsed = parsed * 10u + static_cast<uint64_t>(*p - '0');
        if (parsed > 0xFFFFFFFFull) return false;
    }
    if (parsed == 0) return false;
    out = static_cast<uint32_t>(parsed);
    return true;
}

}  // namespace

bool DescriptorMirrorSwitchIsOn(const char* value) {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

uint32_t HostDescriptorLimitFromValue(const char* value) {
    uint32_t limit = 0;
    return ParseDescriptorLimit(value, limit) ? limit : kDefaultHostDescriptorLimit;
}

namespace {

// Issue #531: the process probe. It is resolved once, before the first
// pipeline is translated, and every consumer reads the same recorded answer.
std::mutex g_view_heap_probe_mutex;
DescriptorViewHeapLimit g_view_heap_probe;
bool g_view_heap_probed = false;

DescriptorViewHeapLimit ResolveFromEnvironment() {
    const std::string name(kDescriptorHostLimitEnvVar);
#if defined(_MSC_VER)
    // `_dupenv_s` is the spelling this translation unit's /W4 answers; the
    // buffer it hands back is the caller's to free.
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, name.c_str()) != 0) value = nullptr;
    const DescriptorViewHeapLimit resolved = ResolveDescriptorViewHeapLimit(value);
    std::free(value);
    return resolved;
#else
    return ResolveDescriptorViewHeapLimit(std::getenv(name.c_str()));
#endif
}

void LogViewHeapLimit(const DescriptorViewHeapLimit& resolved) {
    const std::string line = DescriptorViewHeapLimitLine(resolved);
    std::fprintf(stderr, "%s\n", line.c_str());
    std::fflush(stderr);
}

}  // namespace

uint32_t EffectiveHostDescriptorLimit(const char* value) noexcept {
    const uint32_t published = HostDescriptorLimitFromValue(value);
    return published < kMinHostDescriptorPool ? kMinHostDescriptorPool : published;
}

DescriptorViewHeapLimit ResolveDescriptorViewHeapLimit(const char* published) noexcept {
    DescriptorViewHeapLimit resolved;
    resolved.limit = EffectiveHostDescriptorLimit(published);
    resolved.null_slot = DescriptorNullSlotOf(resolved.limit);
    uint32_t unused = 0;
    resolved.from_environment = ParseDescriptorLimit(published, unused);
    return resolved;
}

ConsoleDescriptorHeapPlan PlanConsoleDescriptorHeap(uint32_t console_descriptors,
                                                    bool shader_visible,
                                                    bool view_or_sampler_heap,
                                                    bool mirror_armed,
                                                    uint32_t effective_limit,
                                                    uint32_t adapter_ceiling) noexcept {
    ConsoleDescriptorHeapPlan plan;
    const uint32_t limit = effective_limit < kMinHostDescriptorPool
                               ? kMinHostDescriptorPool
                               : effective_limit;
    // Only a shader-visible CBV/SRV/UAV or sampler heap is ever named by a root
    // table, so only those two kinds are mirrored or held to the limit ceiling.
    if (view_or_sampler_heap) {
        plan.limit_ceiling = shader_visible && console_descriptors > limit;
        plan.switch_mirror = mirror_armed && console_descriptors > limit;
        plan.adapter_ceiling = adapter_ceiling != 0u && console_descriptors > adapter_ceiling;
        plan.mirrored = plan.limit_ceiling || plan.switch_mirror || plan.adapter_ceiling;
    }
    if (plan.mirrored) {
        // Issue #1017: the adapter ceiling also bounds the host heap. A plan
        // whose adapter ceiling is below the effective limit builds at that
        // ceiling, never wider than the driver accepts.
        const uint32_t host_limit =
            adapter_ceiling != 0u && adapter_ceiling < limit ? adapter_ceiling : limit;
        plan.host_descriptors = host_limit;
        plan.null_slot = DescriptorNullSlotOf(host_limit);
        // Issue #583: the top of the heap is the typed null bank, kept out of
        // the pool: the mirror may hand out only the slots before it, never a
        // slot the clamp redirects to.
        plan.null_bank_slots = kDescriptorNullBankSlots;
        plan.null_first_slot = DescriptorFirstNullSlot(host_limit);
        plan.pool_slots = plan.null_first_slot;
    } else {
        plan.host_descriptors = console_descriptors;
    }
    return plan;
}

std::string DescriptorViewHeapLimitLine(const DescriptorViewHeapLimit& resolved) {
    std::string line("[Blackwall][view-heap] host_limit=");
    line += std::to_string(resolved.limit);
    line += " null_slot=";
    line += std::to_string(resolved.null_slot);
    line += resolved.from_environment ? " source=env" : " source=default";
    return line;
}

DescriptorViewHeapLimit ProbedDescriptorViewHeapLimit() {
    DescriptorViewHeapLimit resolved;
    bool log_line = false;
    {
        std::lock_guard<std::mutex> lock(g_view_heap_probe_mutex);
        if (!g_view_heap_probed) {
            g_view_heap_probe = ResolveFromEnvironment();
            g_view_heap_probed = true;
            log_line = true;
        }
        resolved = g_view_heap_probe;
    }
    // The log is written with the probe mutex released: a blocked stderr must
    // not hold up every lift thread that is waiting on the recorded answer.
    if (log_line) LogViewHeapLimit(resolved);
    return resolved;
}

DescriptorViewHeapLimit ReprobeDescriptorViewHeapLimit() {
    DescriptorViewHeapLimit resolved;
    {
        std::lock_guard<std::mutex> lock(g_view_heap_probe_mutex);
        g_view_heap_probe = ResolveFromEnvironment();
        g_view_heap_probed = true;
        resolved = g_view_heap_probe;
    }
    LogViewHeapLimit(resolved);
    return resolved;
}

DescriptorUavKind DescriptorUavKindOfSlotKind(DescriptorSlotKind kind) noexcept {
    switch (kind) {
        case DescriptorSlotKind::UnorderedAccessFloat:
            return DescriptorUavKind::Float;
        case DescriptorSlotKind::UnorderedAccessUint:
            return DescriptorUavKind::Uint;
        case DescriptorSlotKind::UnorderedAccessRaw:
            return DescriptorUavKind::RawBuffer;
        default:
            return DescriptorUavKind::None;
    }
}

DescriptorSlotKind DescriptorSlotKindOfUavKind(DescriptorUavKind kind) noexcept {
    switch (kind) {
        case DescriptorUavKind::Float:
            return DescriptorSlotKind::UnorderedAccessFloat;
        case DescriptorUavKind::Uint:
            return DescriptorSlotKind::UnorderedAccessUint;
        case DescriptorUavKind::RawBuffer:
            return DescriptorSlotKind::UnorderedAccessRaw;
        default:
            return DescriptorSlotKind::Unknown;
    }
}

uint32_t DescriptorNullSlotOrdinal(DescriptorSlotKind kind) noexcept {
    switch (kind) {
        case DescriptorSlotKind::ShaderResource:
            return 1u;
        case DescriptorSlotKind::UnorderedAccessFloat:
            return 2u;
        case DescriptorSlotKind::UnorderedAccessUint:
            return 3u;
        case DescriptorSlotKind::UnorderedAccessRaw:
            return 4u;
        default:
            // The generic/CBV slot and the sampler slot share the top of the
            // heap, and an unknown kind falls back to it.
            return 0u;
    }
}

uint32_t DescriptorFirstNullSlot(uint32_t limit) noexcept {
    return limit > kDescriptorNullBankSlots ? limit - kDescriptorNullBankSlots : 0u;
}

uint32_t DescriptorNullSlotForKind(uint32_t limit, DescriptorSlotKind kind) noexcept {
    if (limit == 0u) return 0u;
    const uint32_t ordinal = DescriptorNullSlotOrdinal(kind);
    const uint32_t top = DescriptorNullSlotOf(limit);
    return top > ordinal ? top - ordinal : 0u;
}

uint32_t ClampViewIndexToNullSlot(uint32_t index, uint32_t limit) noexcept {
    // Issue #583: the slots inside the null bank are reserved, so an index
    // there is out of range for the pool and selects the generic null slot.
    return index < DescriptorFirstNullSlot(limit) ? index : DescriptorNullSlotOf(limit);
}

uint32_t ClampViewIndexToTypedNullSlot(uint32_t index, uint32_t limit,
                                       DescriptorSlotKind kind) noexcept {
    return index < DescriptorFirstNullSlot(limit)
               ? index
               : DescriptorNullSlotForKind(limit, kind);
}

DescriptorSlotKind DescriptorSlotKindForAccess(const DescriptorAccessShape& shape) noexcept {
    switch (shape.resource_class) {
        case 0u:  // SRV
            return DescriptorSlotKind::ShaderResource;
        case 2u:  // CBV
            return DescriptorSlotKind::ConstantBuffer;
        case 3u:  // sampler
            return DescriptorSlotKind::Sampler;
        case 1u: {  // UAV: the class alone does not say float, uint or raw
            if (!shape.has_metadata) return DescriptorSlotKind::Unknown;
            const uint32_t dxil_kind = shape.dxil_kind;
            if (dxil_kind == static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kRawBuffer) ||
                dxil_kind ==
                    static_cast<uint32_t>(blackwall::rdna2::ResourceKind::kStructuredBuffer) ||
                shape.stride != 0u) {
                return DescriptorSlotKind::UnorderedAccessRaw;
            }
            const uint32_t element = shape.element_type;
            if (element == static_cast<uint32_t>(blackwall::rdna2::ComponentType::kF32) ||
                element == static_cast<uint32_t>(blackwall::rdna2::ComponentType::kF16)) {
                return DescriptorSlotKind::UnorderedAccessFloat;
            }
            if (element == static_cast<uint32_t>(blackwall::rdna2::ComponentType::kU32) ||
                element == static_cast<uint32_t>(blackwall::rdna2::ComponentType::kI32) ||
                element == static_cast<uint32_t>(blackwall::rdna2::ComponentType::kU16) ||
                element == static_cast<uint32_t>(blackwall::rdna2::ComponentType::kI16)) {
                return DescriptorSlotKind::UnorderedAccessUint;
            }
            return DescriptorSlotKind::Unknown;
        }
        default:
            return DescriptorSlotKind::Unknown;
    }
}
// ---------------------------------------------------------------------------
// DescriptorStagingRing
// ---------------------------------------------------------------------------

void DescriptorStagingRing::Resize(uint32_t capacity) {
    capacity_ = capacity;
    cursor_ = 0;
}

DescriptorStagingRing::Run DescriptorStagingRing::Allocate(uint32_t count) {
    Run run;
    if (capacity_ == 0) return run;
    if (count > capacity_) count = capacity_;
    if (count == 0) return run;
    run.first_slot = cursor_;
    run.count = count;
    const uint32_t tail = capacity_ - cursor_;
    if (count > tail) {
        // The tail cannot hold the whole run, so it wraps to the front. The
        // cursor lands at the number of slots the front now holds.
        run.wrapped = true;
        cursor_ = count - tail;
        wraps_.fetch_add(1, std::memory_order_relaxed);
    } else {
        cursor_ = (cursor_ + count) % capacity_;
    }
    allocations_.fetch_add(1, std::memory_order_relaxed);
    return run;
}


void DescriptorDirtyBitset::Resize(uint32_t slots) {
    const uint32_t words = (slots + kBitsPerWord - 1u) / kBitsPerWord;
    auto grown = std::make_unique<std::atomic<uint64_t>[]>(words == 0 ? 1u : words);
    for (uint32_t i = 0; i < (words == 0 ? 1u : words); ++i) {
        grown[i].store(0, std::memory_order_relaxed);
    }
    // Marks of slots the new size still covers are carried over. A bit past the
    // new end is never read, because both the mark and the test bounds-check the
    // slot.
    const uint32_t carried = words < word_count_ ? words : word_count_;
    for (uint32_t i = 0; i < carried; ++i) {
        grown[i].store(words_ ? words_[i].load(std::memory_order_relaxed) : 0,
                       std::memory_order_relaxed);
    }
    words_ = std::move(grown);
    slots_ = slots;
    word_count_ = words;
}

void DescriptorDirtyBitset::Mark(uint32_t slot) noexcept {
    if (slot >= slots_ || word_count_ == 0) return;
    const uint32_t word = slot / kBitsPerWord;
    const uint64_t bit = 1ull << (slot % kBitsPerWord);
    words_[word].fetch_or(bit, std::memory_order_acq_rel);
    marks_.fetch_add(1, std::memory_order_relaxed);
}

bool DescriptorDirtyBitset::IsMarked(uint32_t slot) const noexcept {
    if (slot >= slots_ || word_count_ == 0) return false;
    const uint32_t word = slot / kBitsPerWord;
    const uint64_t bit = 1ull << (slot % kBitsPerWord);
    return (words_[word].load(std::memory_order_acquire) & bit) != 0;
}

void DescriptorDirtyBitset::Clear(uint32_t slot) noexcept {
    if (slot >= slots_ || word_count_ == 0) return;
    const uint32_t word = slot / kBitsPerWord;
    const uint64_t bit = 1ull << (slot % kBitsPerWord);
    words_[word].fetch_and(~bit, std::memory_order_acq_rel);
}

std::vector<uint32_t> DescriptorDirtyBitset::DrainSlots() {
    std::vector<uint32_t> slots;
    for (uint32_t word = 0; word < word_count_; ++word) {
        uint64_t remaining = words_[word].exchange(0, std::memory_order_acq_rel);
        while (remaining != 0) {
            const uint32_t bit = TrailingZeroes(remaining);
            remaining &= remaining - 1u;
            const uint32_t slot = word * kBitsPerWord + bit;
            if (slot < slots_) slots.push_back(slot);
        }
    }
    return slots;
}

// ---------------------------------------------------------------------------
// DescriptorMirror
// ---------------------------------------------------------------------------

DescriptorMirror::DescriptorMirror(uint32_t console_slots, uint32_t host_slots,
                                   uint32_t shard_count, bool twin_slots)
    : console_slots_(console_slots), host_slots_(host_slots) {
    shard_count_ = shard_count == 0 ? 1u : std::min(shard_count, 4096u);
    // Issue #647: a twin pool splits its host slots into a read half and a
    // write half at one fixed offset, so the twin of read slot `i` is
    // `i + twin_offset_` in the same pool. A pool of fewer than two slots cannot
    // form a pair and stays untwinned.
    twin_offset_ = (twin_slots && host_slots_ >= 2u) ? host_slots_ / 2u : 0u;
    const uint32_t pairs = pair_slots();

    mapping_ = std::make_unique<std::atomic<uint32_t>[]>(console_slots_ == 0 ? 1u : console_slots_);
    for (uint32_t i = 0; i < console_slots_; ++i) {
        mapping_[i].store(0, std::memory_order_relaxed);
    }
    owner_ = std::make_unique<std::atomic<uint32_t>[]>(host_slots_ == 0 ? 1u : host_slots_);
    pins_ = std::make_unique<std::atomic<uint32_t>[]>(host_slots_ == 0 ? 1u : host_slots_);
    slot_resource_ =
        std::make_unique<std::atomic<uint64_t>[]>(host_slots_ == 0 ? 1u : host_slots_);
    slot_kind_ =
        std::make_unique<std::atomic<uint8_t>[]>(host_slots_ == 0 ? 1u : host_slots_);
    slot_second_chance_ =
        std::make_unique<std::atomic<uint8_t>[]>(host_slots_ == 0 ? 1u : host_slots_);
    slot_fence_ =
        std::make_unique<std::atomic<uint64_t>[]>(host_slots_ == 0 ? 1u : host_slots_);
    // Issue #1063: the allocation sequence each host slot currently carries,
    // compared with a MarkAllInFlight batch's sequence limit when recycling.
    slot_alloc_seq_ =
        std::make_unique<std::atomic<uint64_t>[]>(host_slots_ == 0 ? 1u : host_slots_);
    // Issue #647: the pair side arrays exist only with twins on, indexed by the
    // read slot of a pair (0 .. twin_offset_ - 1). With twins off no slot is
    // ever synced, so the three arrays are not allocated at all and an unarmed
    // mirror pays no memory for this feature.
    if (twin_offset_ != 0) {
        slot_generation_ = std::make_unique<std::atomic<uint64_t>[]>(twin_offset_);
        slot_synced_ = std::make_unique<std::atomic<uint64_t>[]>(twin_offset_);
        slot_epoch_ = std::make_unique<std::atomic<uint64_t>[]>(twin_offset_);
        for (uint32_t i = 0; i < twin_offset_; ++i) {
            slot_generation_[i].store(0, std::memory_order_relaxed);
            slot_synced_[i].store(0, std::memory_order_relaxed);
            slot_epoch_[i].store(0, std::memory_order_relaxed);
        }
    }
    for (uint32_t i = 0; i < host_slots_; ++i) {
        owner_[i].store(0, std::memory_order_relaxed);
        pins_[i].store(0, std::memory_order_relaxed);
        slot_resource_[i].store(kNoKeptDescriptorResource, std::memory_order_relaxed);
        slot_kind_[i].store(static_cast<uint8_t>(DescriptorSlotKind::Unknown),
                            std::memory_order_relaxed);
        slot_second_chance_[i].store(0, std::memory_order_relaxed);
        slot_fence_[i].store(0, std::memory_order_relaxed);
        slot_alloc_seq_[i].store(0, std::memory_order_relaxed);
    }

    dirty_.Resize(console_slots_);

    // Issue #1017: a pool with fewer pairs than shards clamps the shard count
    // to the pair count so hashes distribute across the pairs that exist, and
    // a pool with no pairs still owns one empty shard so no lookup can index
    // `shards_.size() - 1u` on an empty vector.
    if (pairs < shard_count_) shard_count_ = pairs;
    const uint32_t shard_total = shard_count_ == 0u ? 1u : shard_count_;
    const uint32_t per_shard =
        pairs == 0u ? 0u : (pairs + shard_count_ - 1u) / shard_count_;
    uint32_t first = 0;
    for (uint32_t s = 0; s < shard_total; ++s) {
        auto shard = std::make_unique<Shard>();
        shard->first = first;
        shard->count = pairs == 0u ? 0u : std::min(per_shard, pairs - first);
        shard->used_words = (shard->count + kBitsPerWord - 1u) / kBitsPerWord;
        shard->used = std::make_unique<std::atomic<uint64_t>[]>(
            shard->used_words == 0 ? 1u : shard->used_words);
        for (uint32_t i = 0; i < shard->used_words; ++i) {
            shard->used[i].store(0, std::memory_order_relaxed);
        }
        shard->free_slots = shard->count;
        first += shard->count;
        shards_.push_back(std::move(shard));
        if (pairs != 0u && first >= pairs) break;
    }
}

DescriptorMirror::Shard& DescriptorMirror::ShardForConsole(uint32_t console_slot) noexcept {
    const uint32_t index = ShardIndex(console_slot, shard_count_);
    return *shards_[index < shards_.size() ? index : shards_.size() - 1u];
}

const DescriptorMirror::Shard& DescriptorMirror::ShardForConsole(
    uint32_t console_slot) const noexcept {
    const uint32_t index = ShardIndex(console_slot, shard_count_);
    return *shards_[index < shards_.size() ? index : shards_.size() - 1u];
}

bool DescriptorMirror::IsUsed(const Shard& shard, uint32_t index) const noexcept {
    if (index >= shard.count) return false;
    return (shard.used[index / kBitsPerWord].load(std::memory_order_relaxed) &
            (1ull << (index % kBitsPerWord))) != 0;
}

void DescriptorMirror::SetUsed(Shard& shard, uint32_t index, bool used) noexcept {
    if (index >= shard.count) return;
    const uint64_t bit = 1ull << (index % kBitsPerWord);
    if (used) {
        shard.used[index / kBitsPerWord].fetch_or(bit, std::memory_order_relaxed);
    } else {
        shard.used[index / kBitsPerWord].fetch_and(~bit, std::memory_order_relaxed);
    }
}

uint32_t DescriptorMirror::NextShardCursor(const Shard& shard) const noexcept {
    return shard.count == 0 ? 0 : shard.cursor % shard.count;
}

DescriptorMirror::Shard* DescriptorMirror::ShardForHostSlot(uint32_t host_slot) noexcept {
    for (const auto& shard : shards_) {
        if (host_slot >= shard->first && host_slot - shard->first < shard->count) {
            return shard.get();
        }
    }
    return nullptr;
}

void DescriptorMirror::NoteSlotTaken(const Shard& shard, uint32_t host_slot) {
    (void)shard;
    if (host_slot < host_slots_) {
        const uint64_t alloc_seq =
            next_alloc_seq_.fetch_add(1, std::memory_order_acq_rel) + 1u;
        slot_alloc_seq_[host_slot].store(alloc_seq, std::memory_order_release);
    }
    const uint64_t now = in_use_.fetch_add(1, std::memory_order_relaxed) + 1u;
    uint64_t peak = peak_in_use_.load(std::memory_order_relaxed);
    while (now > peak &&
           !peak_in_use_.compare_exchange_weak(peak, now, std::memory_order_relaxed)) {
    }
}

void DescriptorMirror::NoteSlotAskedAgain(uint32_t host_slot) noexcept {
    if (host_slot >= host_slots_) return;
    if ((slot_second_chance_[host_slot].load(std::memory_order_relaxed) &
         kSecondChanceAskedAgain) != 0) {
        return;
    }
    slot_second_chance_[host_slot].fetch_or(kSecondChanceAskedAgain, std::memory_order_acq_rel);
}

uint32_t DescriptorMirror::EvictSlotLocked(Shard& shard, uint32_t index,
                                           uint32_t console_slot) {
    const uint32_t host_slot = shard.first + index;
    const uint8_t state = slot_second_chance_[host_slot].load(std::memory_order_acquire);
    ReleaseLocked(shard, host_slot, true);
    SetUsed(shard, index, true);
    --shard.free_slots;
    shard.cursor = index + 1u;
    owner_[host_slot].store(console_slot + 1u, std::memory_order_release);
    NoteSlotTaken(shard, host_slot);
    slot_second_chance_[host_slot].store(0, std::memory_order_release);
    evictions_.fetch_add(1, std::memory_order_relaxed);
    if ((state & kSecondChancePromoted) != 0) {
        re_evictions_.fetch_add(1, std::memory_order_relaxed);
    }
    return host_slot;
}

uint32_t DescriptorMirror::AllocateLocked(Shard& shard, uint32_t console_slot,
                                           bool* evicted) {
    if (evicted != nullptr) *evicted = false;
    if (shard.count == 0) return kInvalidDescriptorSlot;
    // A free host slot first. The scan starts where the previous one stopped so
    // a repeated allocation does not walk the same filled prefix every time.
    const uint32_t start = NextShardCursor(shard);
    for (uint32_t step = 0; step < shard.count; ++step) {
        const uint32_t index = (start + step) % shard.count;
        if (IsUsed(shard, index)) continue;
        const uint32_t host_slot = shard.first + index;
        SetUsed(shard, index, true);
        --shard.free_slots;
        shard.cursor = index + 1u;
        owner_[host_slot].store(console_slot + 1u, std::memory_order_release);
        slot_second_chance_[host_slot].store(0, std::memory_order_release);
        NoteSlotTaken(shard, host_slot);
        return host_slot;
    }
    // Issue #773: the first eviction pass gives every unpinned, recyclable
    // candidate that was asked for again one second chance. Its asked-again
    // mark is consumed, the promoted record is set, the shard cursor moves past
    // it (the shard tail) and the scan continues. A candidate with no ask is
    // evicted now; a pinned or still in-flight slot is skipped as before.
    uint32_t promotions = 0;
    for (uint32_t step = 0; step < shard.count; ++step) {
        const uint32_t index = (start + step) % shard.count;
        if (!IsUsed(shard, index)) continue;
        const uint32_t host_slot = shard.first + index;
        if (pins_[host_slot].load(std::memory_order_acquire) != 0) continue;
        if (!IsSlotSafeToRecycle(host_slot)) {
            delayed_recycles_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if ((slot_second_chance_[host_slot].load(std::memory_order_acquire) &
             kSecondChanceAskedAgain) != 0) {
            slot_second_chance_[host_slot].fetch_and(
                static_cast<uint8_t>(~kSecondChanceAskedAgain), std::memory_order_acq_rel);
            slot_second_chance_[host_slot].fetch_or(kSecondChancePromoted,
                                                    std::memory_order_acq_rel);
            second_chance_promotions_.fetch_add(1, std::memory_order_relaxed);
            ++promotions;
            shard.cursor = index + 1u;
            continue;
        }
        if (evicted != nullptr) *evicted = true;
        return EvictSlotLocked(shard, index, console_slot);
    }
    // Issue #773: every recyclable candidate spent its second chance in this
    // pass, so a second pass over the shard with no intervening write finds
    // their asked-again mark clear and evicts the first one it reaches, counted
    // as a re-eviction. In-flight slots were counted once above, not again.
    if (promotions != 0) {
        for (uint32_t step = 0; step < shard.count; ++step) {
            const uint32_t index = (start + step) % shard.count;
            if (!IsUsed(shard, index)) continue;
            const uint32_t host_slot = shard.first + index;
            if (pins_[host_slot].load(std::memory_order_acquire) != 0) continue;
            if (!IsSlotSafeToRecycle(host_slot)) continue;
            if (evicted != nullptr) *evicted = true;
            return EvictSlotLocked(shard, index, console_slot);
        }
    }
    exhaustions_.fetch_add(1, std::memory_order_relaxed);
    return kInvalidDescriptorSlot;
}

void DescriptorMirror::ReleaseLocked(Shard& shard, uint32_t host_slot, bool clear) {
    if (host_slot < shard.first || host_slot >= shard.first + shard.count) return;
    const uint32_t index = host_slot - shard.first;
    if (!IsUsed(shard, index)) return;
    // The resource this slot named is handed back to the caller to release, and
    // the slot starts a new life with no token, no kind and no fence. Issue
    // #583: the kind the slot held travels with the clear the caller owes, and
    // the side table entry itself is cleared so a stale kind is never read
    // back from a recycled slot.
    NoteResourceReleased(host_slot);
    const DescriptorSlotKind previous_kind = static_cast<DescriptorSlotKind>(
        slot_kind_[host_slot].load(std::memory_order_acquire));
    if (previous_kind != DescriptorSlotKind::Unknown) {
        slot_kind_[host_slot].store(static_cast<uint8_t>(DescriptorSlotKind::Unknown),
                                    std::memory_order_release);
        kind_clears_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #773: a recycled host slot starts its new life with no second-chance
    // state, so the next owner is evicted on its first pass unless re-asked.
    slot_second_chance_[host_slot].store(0, std::memory_order_release);
    if (slot_fence_[host_slot].exchange(0, std::memory_order_acq_rel) != 0) {
        slots_retired_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #647: a recycled pair starts a new life unsynced, so the first write
    // into its new console slot is generation 1 and the next sync copies it.
    // The life epoch is bumped first, so a sync pass or a copy built for the
    // previous life can tell the pair no longer belongs to it.
    if (twin_offset_ != 0 && host_slot < twin_offset_) {
        slot_epoch_[host_slot].fetch_add(1, std::memory_order_acq_rel);
        slot_generation_[host_slot].store(0, std::memory_order_release);
        slot_synced_[host_slot].store(0, std::memory_order_release);
    }
    const uint32_t owner = owner_[host_slot].exchange(0, std::memory_order_acq_rel);
    if (owner != 0) {
        const uint32_t console_slot = owner - 1u;
        if (console_slot < console_slots_) {
            uint32_t expected = host_slot + 1u;
            mapping_[console_slot].compare_exchange_strong(expected, 0,
                                                           std::memory_order_acq_rel);
        }
    }
    pins_[host_slot].store(0, std::memory_order_release);
    SetUsed(shard, index, false);
    ++shard.free_slots;
    in_use_.fetch_sub(1, std::memory_order_relaxed);
    if (clear) {
        std::lock_guard<std::mutex> lock(clear_mutex_);
        DescriptorSlotClear owed;
        owed.host_slot = host_slot;
        owed.kind = previous_kind;
        clears_.push_back(owed);
    }
}

DescriptorMirror::WriteTarget DescriptorMirror::BeginWrite(uint32_t console_slot) {
    WriteTarget target;
    if (console_slot >= console_slots_ || shards_.empty()) {
        exhaustions_.fetch_add(1, std::memory_order_relaxed);
        return target;
    }
    // The lock-free path: a resident slot is answered by one load. Issue #647:
    // the answer is the pair's write twin, never its read slot, so a write
    // cannot land on the read view a submitted list still names.
    const uint32_t resident = mapping_[console_slot].load(std::memory_order_acquire);
    if (resident != 0) {
        const uint32_t read_slot = resident - 1u;
        // Issue #773: a resident slot asked for again earns one second chance on
        // the next eviction pass that reaches it.
        NoteSlotAskedAgain(read_slot);
        target.host_slot = TwinOfHostSlot(read_slot);
        target.read_slot = read_slot;
        target.resident = true;
        writes_.fetch_add(1, std::memory_order_relaxed);
        return target;
    }
    Shard& shard = ShardForConsole(console_slot);
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        // Another thread may have given the slot a host slot while this one
        // waited for the shard.
        const uint32_t again = mapping_[console_slot].load(std::memory_order_acquire);
        if (again != 0) {
            const uint32_t read_slot = again - 1u;
            NoteSlotAskedAgain(read_slot);
            target.host_slot = TwinOfHostSlot(read_slot);
            target.read_slot = read_slot;
            target.resident = true;
            writes_.fetch_add(1, std::memory_order_relaxed);
            return target;
        }
        bool evicted = false;
        const uint32_t host_slot = AllocateLocked(shard, console_slot, &evicted);
        if (host_slot == kInvalidDescriptorSlot) {
            return target;  // exhaustions_ already counted
        }
        mapping_[console_slot].store(host_slot + 1u, std::memory_order_release);
        target.read_slot = host_slot;
        target.host_slot = TwinOfHostSlot(host_slot);
        // Issue #1017: recycled reports this allocation's own eviction, not
        // whether an earlier eviction's clear is still waiting in the list.
        target.recycled = evicted;
    }
    writes_.fetch_add(1, std::memory_order_relaxed);
    return target;
}

void DescriptorMirror::CommitWrite(uint32_t console_slot) {
    if (console_slot >= console_slots_) return;
    const uint32_t mapped = mapping_[console_slot].load(std::memory_order_acquire);
    if (mapped == 0) return;
    // Issue #647: a committed write bumps the pair's generation, which is the
    // value the execute-time sync compares against the generation last synced
    // into the read view.
    const uint32_t read_slot = mapped - 1u;
    if (twin_offset_ != 0 && read_slot < twin_offset_) {
        slot_generation_[read_slot].fetch_add(1, std::memory_order_acq_rel);
    }
    dirty_.Mark(console_slot);
    marks_.fetch_add(1, std::memory_order_relaxed);
}

uint32_t DescriptorMirror::TwinOfHostSlot(uint32_t host_slot) const noexcept {
    if (host_slot >= host_slots_) return host_slot;
    if (twin_offset_ == 0 || host_slot >= twin_offset_) return host_slot;
    return host_slot + twin_offset_;
}

uint32_t DescriptorMirror::ReadSlotOf(uint32_t console_slot) const noexcept {
    if (console_slot >= console_slots_) return kInvalidDescriptorSlot;
    const uint32_t mapped = mapping_[console_slot].load(std::memory_order_acquire);
    if (mapped == 0) return kInvalidDescriptorSlot;
    const uint32_t read_slot = mapped - 1u;
    return read_slot < pair_slots() ? read_slot : kInvalidDescriptorSlot;
}

uint32_t DescriptorMirror::TwinSlot(uint32_t console_slot) const noexcept {
    const uint32_t read_slot = ReadSlotOf(console_slot);
    if (read_slot == kInvalidDescriptorSlot) return kInvalidDescriptorSlot;
    return TwinOfHostSlot(read_slot);
}

DescriptorGpuHandleTranslation DescriptorMirror::TranslateGpuHandleSlot(
    uint32_t slot) const noexcept {
    DescriptorGpuHandleTranslation translation;
    translation.host_slot = slot;
    // With twins off every host slot is its own read slot, so the handle the
    // title computed already names the slot a list reads and no counter moves.
    if (twin_offset_ == 0) return translation;
    // A lower-half slot is a read slot already: answer it as it came.
    if (slot < twin_offset_) return translation;
    // An upper-half slot is a write twin only when it lies inside the twin half
    // and its pair holds a resident console slot. Anything else - a slot past
    // the pool, a stray slot in an odd pool, or a twin whose pair was never
    // resident or has been recycled - cannot be mapped.
    const bool in_twin_half = slot < host_slots_ && slot - twin_offset_ < twin_offset_;
    const uint32_t read_slot = in_twin_half ? slot - twin_offset_ : kInvalidDescriptorSlot;
    const bool resident =
        read_slot != kInvalidDescriptorSlot &&
        owner_[read_slot].load(std::memory_order_acquire) != 0;
    if (!resident) {
        translation.untranslatable = true;
        gpu_handles_untranslated_.fetch_add(1, std::memory_order_relaxed);
        return translation;
    }
    translation.host_slot = read_slot;
    translation.translated = true;
    gpu_handles_translated_.fetch_add(1, std::memory_order_relaxed);
    return translation;
}

uint64_t DescriptorMirror::SlotGeneration(uint32_t console_slot) const noexcept {
    if (twin_offset_ == 0) return 0;
    const uint32_t read_slot = ReadSlotOf(console_slot);
    if (read_slot == kInvalidDescriptorSlot) return 0;
    return slot_generation_[read_slot].load(std::memory_order_acquire);
}

uint64_t DescriptorMirror::LastSyncedGeneration(uint32_t console_slot) const noexcept {
    if (twin_offset_ == 0) return 0;
    const uint32_t read_slot = ReadSlotOf(console_slot);
    if (read_slot == kInvalidDescriptorSlot) return 0;
    return slot_synced_[read_slot].load(std::memory_order_acquire);
}

bool DescriptorMirror::SlotStale(uint32_t console_slot) const noexcept {
    if (twin_offset_ == 0) return false;
    const uint32_t read_slot = ReadSlotOf(console_slot);
    if (read_slot == kInvalidDescriptorSlot) return false;
    const uint64_t generation = slot_generation_[read_slot].load(std::memory_order_acquire);
    return generation != 0 &&
           generation != slot_synced_[read_slot].load(std::memory_order_acquire);
}

uint32_t DescriptorMirror::MarkResourceStale(uint64_t resource_token) {
    if (resource_token == kNoKeptDescriptorResource) return 0;
    // With twins off a write lands in the slot a list names, so a release has
    // nothing to re-sync and the switch-off path does no work here.
    if (twin_offset_ == 0) return 0;
    // Nothing resident names a resource, so there is nothing a destroy could
    // make stale: answer at once instead of walking the pool.
    if (token_slots_.load(std::memory_order_acquire) == 0) return 0;
    const uint32_t pairs = pair_slots();
    uint32_t marked = 0;
    for (uint32_t read_slot = 0; read_slot < pairs; ++read_slot) {
        if (slot_resource_[read_slot].load(std::memory_order_acquire) != resource_token) {
            continue;
        }
        // Issue #1017: the slot's generation and dirty mark are updated under
        // the shard that owns the read slot, the same lock a recycle runs
        // under, and the token is re-read there so a slot recycled since the
        // unlocked scan is not marked for its previous owner.
        Shard* slot_shard = ShardForHostSlot(read_slot);
        if (slot_shard == nullptr) continue;
        std::lock_guard<std::mutex> lock(slot_shard->mutex);
        if (slot_resource_[read_slot].load(std::memory_order_acquire) != resource_token) {
            continue;
        }
        // A destroy makes the slot stale by bumping its generation and marking
        // it dirty, so the next sync compares it changed and copies it again.
        slot_generation_[read_slot].fetch_add(1, std::memory_order_acq_rel);
        const uint32_t owner = owner_[read_slot].load(std::memory_order_acquire);
        if (owner != 0 && owner - 1u < console_slots_) dirty_.Mark(owner - 1u);
        ++marked;
    }
    if (marked != 0) stale_marks_.fetch_add(marked, std::memory_order_relaxed);
    return marked;
}

bool DescriptorMirror::TryBeginSync() {
    if (sync_mutex_.try_lock()) return true;
    refused_double_sync_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void DescriptorMirror::EndSync() { sync_mutex_.unlock(); }

DescriptorMirrorSyncPass DescriptorMirror::SyncBeforeExecute() {
    DescriptorMirrorSyncPass pass;
    // With twins off a write lands in the slot a list names, so there is no
    // read view to refresh: answer at once without draining, counting or
    // touching the gate, so the switch-off path does no new work.
    if (twin_offset_ == 0) return pass;
    if (!TryBeginSync()) {
        pass.refused = true;
        return pass;
    }
    // One sync at a time: the gate is released on every exit from here.
    struct SyncGateRelease {
        DescriptorMirror* mirror;
        ~SyncGateRelease() { mirror->EndSync(); }
    } release{this};
    // Drain the dirty bitset once. A write that lands during the drain is in
    // this drain or the next one, never in neither.
    const std::vector<uint32_t> drained = dirty_.DrainSlots();
    pass.drained = static_cast<uint32_t>(drained.size());
    for (uint32_t console_slot : drained) {
        if (console_slot >= console_slots_) continue;
        // Test seam: a test can recycle the pair here, between the unlocked
        // drain and the shard-locked re-read below, to pin that a pair that
        // changed life is never given a synced mark from its previous life.
        if (sync_hook_) sync_hook_(console_slot);
        // Take the owning shard's mutex (lock order: sync gate, then shard) so
        // the mapping, the generation, the life epoch and the synced mark are
        // read and written as one step with respect to ReleaseLocked, which
        // recycles a pair under this same mutex. A recycle that lands before
        // the lock is seen by the re-read; one that wants to run after it
        // waits until the mark is stored, and then resets the pair for its new
        // owner.
        Shard& shard = ShardForConsole(console_slot);
        std::lock_guard<std::mutex> lock(shard.mutex);
        const uint32_t read_slot = ReadSlotOf(console_slot);
        if (read_slot == kInvalidDescriptorSlot) continue;
        const uint64_t generation = slot_generation_[read_slot].load(std::memory_order_acquire);
        if (generation == 0) continue;
        // The write-watch compare: a slot already synced at this generation is
        // not copied again, so the pass carries only the slots that changed.
        if (generation == slot_synced_[read_slot].load(std::memory_order_acquire)) continue;
        DescriptorMirrorSync entry;
        entry.console_slot = console_slot;
        entry.read_slot = read_slot;
        entry.twin_slot = TwinOfHostSlot(read_slot);
        entry.generation = generation;
        entry.life = slot_epoch_[read_slot].load(std::memory_order_acquire);
        pass.slots.push_back(entry);
        slot_synced_[read_slot].store(generation, std::memory_order_release);
    }
    if (!pass.slots.empty()) {
        synced_slots_.fetch_add(pass.slots.size(), std::memory_order_relaxed);
    }
    return pass;
}

bool DescriptorMirror::CopySyncedSlot(const DescriptorMirrorSync& entry,
                                      DescriptorMirrorCopyFn copy, void* context) {
    if (copy == nullptr || twin_offset_ == 0) return false;
    if (entry.console_slot >= console_slots_) return false;
    if (entry.read_slot == kInvalidDescriptorSlot || entry.read_slot >= twin_offset_) return false;
    if (entry.read_slot == entry.twin_slot) return false;
    // The copy runs with the shard's mutex held, the same mutex a recycle runs
    // under, so the pair cannot change life or owner between the re-check and
    // the end of the copy.
    Shard& shard = ShardForConsole(entry.console_slot);
    std::lock_guard<std::mutex> lock(shard.mutex);
    if (ReadSlotOf(entry.console_slot) != entry.read_slot) return false;
    if (slot_epoch_[entry.read_slot].load(std::memory_order_acquire) != entry.life) return false;
    if (slot_generation_[entry.read_slot].load(std::memory_order_acquire) != entry.generation) {
        return false;
    }
    if (slot_synced_[entry.read_slot].load(std::memory_order_acquire) != entry.generation) {
        return false;
    }
    copy(context, entry);
    return true;
}

bool DescriptorMirror::EnsureWindow(uint32_t base, uint32_t count, uint32_t& host_base) {
    host_base = kInvalidDescriptorSlot;
    if (count == 0 || base >= console_slots_ || count > console_slots_ - base) return false;
    if (shards_.empty()) return false;
    Shard& shard = ShardForConsole(base);
    if (count > shard.count) {
        windows_refused_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Host slots a window slot was resident in are released after the window's
    // shard lock is dropped, so no second shard lock is ever nested inside the
    // first one.
    struct StrayMove {
        uint32_t console_slot = kInvalidDescriptorSlot;
        uint32_t previous_host_slot = kInvalidDescriptorSlot;
        uint32_t host_slot = kInvalidDescriptorSlot;
    };
    std::vector<StrayMove> strays;
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        // A window is made resident as a run. Refuse when a slot of it is
        // pinned by another window: moving a pinned slot would take a
        // descriptor table out from under the binding that pinned it.
        for (uint32_t offset = 0; offset < count; ++offset) {
            const uint32_t mapped = mapping_[base + offset].load(std::memory_order_acquire);
            if (mapped == 0) continue;
            if (pins_[mapped - 1u].load(std::memory_order_acquire) != 0) {
                windows_refused_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        // Free anything in the way that nobody has pinned, so the window can be
        // placed wherever a run exists rather than only where it first did.
        int32_t free_needed = static_cast<int32_t>(count);
        for (uint32_t index = 0; index < shard.count; ++index) {
            if (!IsUsed(shard, index)) --free_needed;
        }
        for (uint32_t index = 0; index < shard.count && free_needed > 0; ++index) {
            if (!IsUsed(shard, index)) continue;
            const uint32_t host_slot = shard.first + index;
            if (pins_[host_slot].load(std::memory_order_acquire) != 0) continue;
            // Issue #1017: an in-flight slot is not evicted for a window either.
            if (!IsSlotSafeToRecycle(host_slot)) {
                delayed_recycles_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            ReleaseLocked(shard, host_slot, true);
            --free_needed;
        }
        if (free_needed > 0) {
            windows_refused_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // The first run of `count` free slots in this shard.
        uint32_t run_start = kInvalidDescriptorSlot;
        uint32_t run_length = 0;
        for (uint32_t index = 0; index < shard.count; ++index) {
            if (IsUsed(shard, index)) {
                run_length = 0;
                continue;
            }
            if (run_length == 0) run_start = index;
            ++run_length;
            if (run_length == count) {
                run_start = index + 1u - count;
                break;
            }
        }
        if (run_start == kInvalidDescriptorSlot || run_length < count) {
            windows_refused_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const uint32_t first_host = shard.first + run_start;
        for (uint32_t offset = 0; offset < count; ++offset) {
            const uint32_t console_slot = base + offset;
            const uint32_t host_slot = first_host + offset;
            const uint32_t previous =
                mapping_[console_slot].exchange(host_slot + 1u, std::memory_order_acq_rel);
            if (previous != 0 && previous - 1u != host_slot) {
                strays.push_back(StrayMove{console_slot, previous - 1u, host_slot});
            }
            const bool was_used = IsUsed(shard, host_slot - shard.first);
            SetUsed(shard, host_slot - shard.first, true);
            if (!was_used) --shard.free_slots;
            owner_[host_slot].store(console_slot + 1u, std::memory_order_release);
            // Issue #583: a slot that was free holds no descriptor and records
            // Unknown; a moved slot's metadata is carried below under the
            // previous slot's shard lock.
            if (previous != host_slot + 1u && previous == 0) {
                slot_kind_[host_slot].store(
                    static_cast<uint8_t>(DescriptorSlotKind::Unknown),
                    std::memory_order_release);
            }
            // Issue #773: a window occupant starts with no second-chance state.
            slot_second_chance_[host_slot].store(0, std::memory_order_release);
            pins_[host_slot].fetch_add(1, std::memory_order_acq_rel);
            if (previous != host_slot + 1u) NoteSlotTaken(shard, host_slot);
        }
        shard.cursor = run_start + count;
        windows_pinned_.fetch_add(1, std::memory_order_relaxed);
        host_base = first_host;
    }
    for (const StrayMove& stray : strays) {
        // Issue #1017: the previous host slot is owned by the shard its range
        // falls in, not the shard the console slot hashes to. Its kind and
        // pair generations are read with that shard's mutex held, the one
        // ReleaseLocked and recycle run under.
        Shard* stray_shard = ShardForHostSlot(stray.previous_host_slot);
        DescriptorSlotKind carried = DescriptorSlotKind::Unknown;
        uint64_t carried_generation = 0;
        uint64_t carried_synced = 0;
        bool carry_twin = false;
        if (stray_shard != nullptr) {
            std::lock_guard<std::mutex> lock(stray_shard->mutex);
            carried = SlotKindForHostSlot(stray.previous_host_slot);
            // Issue #938: a twinned pair's write generation and synced mark
            // travel with the console slot when the window is ensured or moved
            // to another read slot, so the moved pair keeps whether its read
            // view is ahead, behind or level with its write twin.
            if (twin_offset_ != 0 && stray.previous_host_slot < twin_offset_ &&
                stray.host_slot < twin_offset_) {
                carried_generation =
                    slot_generation_[stray.previous_host_slot].load(std::memory_order_acquire);
                carried_synced =
                    slot_synced_[stray.previous_host_slot].load(std::memory_order_acquire);
                carry_twin = true;
            }
            ReleaseLocked(*stray_shard, stray.previous_host_slot, true);
        }
        std::lock_guard<std::mutex> lock(shard.mutex);
        if (mapping_[stray.console_slot].load(std::memory_order_acquire) !=
            stray.host_slot + 1u) {
            continue;
        }
        slot_kind_[stray.host_slot].store(static_cast<uint8_t>(carried),
                                          std::memory_order_release);
        if (carry_twin) {
            slot_generation_[stray.host_slot].store(carried_generation,
                                                    std::memory_order_release);
            slot_synced_[stray.host_slot].store(carried_synced,
                                                std::memory_order_release);
        }
    }
    return true;
}

void DescriptorMirror::ReleaseWindow(uint32_t base, uint32_t count) {
    if (count == 0 || base >= console_slots_ || count > console_slots_ - base) return;
    for (uint32_t offset = 0; offset < count; ++offset) {
        const uint32_t mapped = mapping_[base + offset].load(std::memory_order_acquire);
        if (mapped == 0) continue;
        uint32_t current = pins_[mapped - 1u].load(std::memory_order_acquire);
        while (current != 0 &&
               !pins_[mapped - 1u].compare_exchange_weak(current, current - 1u,
                                                         std::memory_order_acq_rel)) {
        }
    }
}

uint32_t DescriptorMirror::HostSlot(uint32_t console_slot) const noexcept {
    if (console_slot >= console_slots_) return kInvalidDescriptorSlot;
    const uint32_t mapped = mapping_[console_slot].load(std::memory_order_acquire);
    return mapped == 0 ? kInvalidDescriptorSlot : mapped - 1u;
}

std::vector<DescriptorSlotClear> DescriptorMirror::TakeSlotClears() {
    std::vector<DescriptorSlotClear> out;
    {
        std::lock_guard<std::mutex> lock(clear_mutex_);
        out.swap(clears_);
    }
    clears_reported_.fetch_add(out.size(), std::memory_order_relaxed);
    return out;
}

std::vector<uint32_t> DescriptorMirror::TakeClears() {
    std::vector<DescriptorSlotClear> owed = TakeSlotClears();
    std::vector<uint32_t> out;
    out.reserve(owed.size());
    for (const DescriptorSlotClear& clear : owed) out.push_back(clear.host_slot);
    return out;
}

void DescriptorMirror::NoteBinding(uint32_t console_slot, uint64_t resource_token,
                                   DescriptorUavKind null_kind) {
    if (console_slot >= console_slots_) return;
    const uint32_t mapped = mapping_[console_slot].load(std::memory_order_acquire);
    if (mapped == 0) return;
    const uint32_t host_slot = mapped - 1u;
    if (host_slot >= host_slots_) return;
    const uint64_t previous =
        slot_resource_[host_slot].exchange(resource_token, std::memory_order_acq_rel);
    // Issue #647: keep the count of resident slots that hold a token, so a
    // resource destroy with nothing to mark does not walk the pool. With twins
    // off no destroy can mark anything, so the untwinned path keeps no count.
    if (twin_offset_ != 0) {
        if (previous == kNoKeptDescriptorResource && resource_token != kNoKeptDescriptorResource) {
            token_slots_.fetch_add(1, std::memory_order_relaxed);
        } else if (previous != kNoKeptDescriptorResource &&
                   resource_token == kNoKeptDescriptorResource) {
            token_slots_.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    if (previous != kNoKeptDescriptorResource && previous != resource_token) {
        std::lock_guard<std::mutex> lock(released_mutex_);
        released_resources_.push_back(previous);
        resources_released_.fetch_add(1, std::memory_order_relaxed);
    }
    if (null_kind != DescriptorUavKind::None) {
        // Issue #583: a NoteSlotKind call for the same write already recorded
        // the kind, so the UAV form is written and counted only when it
        // changes; one write records one kind update.
        const DescriptorSlotKind kind = DescriptorSlotKindOfUavKind(null_kind);
        const DescriptorSlotKind current = static_cast<DescriptorSlotKind>(
            slot_kind_[host_slot].load(std::memory_order_acquire));
        if (current != kind) {
            slot_kind_[host_slot].store(static_cast<uint8_t>(kind),
                                        std::memory_order_release);
            kind_updates_.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        // A None clears a stale UAV type; a CBV, SRV or sampler kind recorded
        // by NoteSlotKind is wider than the F56 form and stays.
        const DescriptorSlotKind current = static_cast<DescriptorSlotKind>(
            slot_kind_[host_slot].load(std::memory_order_acquire));
        if (DescriptorUavKindOfSlotKind(current) != DescriptorUavKind::None) {
            slot_kind_[host_slot].store(static_cast<uint8_t>(DescriptorSlotKind::Unknown),
                                        std::memory_order_release);
            kind_updates_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (resource_token != kNoKeptDescriptorResource && previous != resource_token) {
        resources_retained_.fetch_add(1, std::memory_order_relaxed);
    }
}

void DescriptorMirror::NoteSlotKind(uint32_t console_slot, DescriptorSlotKind kind) {
    if (console_slot >= console_slots_) return;
    const uint32_t mapped = mapping_[console_slot].load(std::memory_order_acquire);
    if (mapped == 0) return;
    const uint32_t host_slot = mapped - 1u;
    if (host_slot >= host_slots_) return;
    slot_kind_[host_slot].store(static_cast<uint8_t>(kind), std::memory_order_release);
    kind_updates_.fetch_add(1, std::memory_order_relaxed);
}

DescriptorSlotKind DescriptorMirror::SlotKindForHostSlot(uint32_t host_slot) const noexcept {
    if (host_slot >= host_slots_) return DescriptorSlotKind::Unknown;
    return static_cast<DescriptorSlotKind>(
        slot_kind_[host_slot].load(std::memory_order_acquire));
}

DescriptorSlotKind DescriptorMirror::SlotKind(uint32_t console_slot) const noexcept {
    if (console_slot >= console_slots_) return DescriptorSlotKind::Unknown;
    const uint32_t mapped = mapping_[console_slot].load(std::memory_order_acquire);
    if (mapped == 0) return DescriptorSlotKind::Unknown;
    return SlotKindForHostSlot(mapped - 1u);
}

void DescriptorMirror::NoteSlotKindCopied(uint32_t source_console_slot,
                                          uint32_t dest_console_slot) {
    const DescriptorSlotKind kind = SlotKind(source_console_slot);
    NoteSlotKind(dest_console_slot, kind);
}

uint64_t DescriptorMirror::ResourceToken(uint32_t console_slot) const noexcept {
    if (console_slot >= console_slots_) return kNoKeptDescriptorResource;
    const uint32_t mapped = mapping_[console_slot].load(std::memory_order_acquire);
    if (mapped == 0) return kNoKeptDescriptorResource;
    const uint32_t host_slot = mapped - 1u;
    if (host_slot >= host_slots_) return kNoKeptDescriptorResource;
    return slot_resource_[host_slot].load(std::memory_order_acquire);
}

DescriptorUavKind DescriptorMirror::NullKindForHostSlot(uint32_t host_slot) const noexcept {
    return DescriptorUavKindOfSlotKind(SlotKindForHostSlot(host_slot));
}

DescriptorUavKind DescriptorMirror::NullKind(uint32_t console_slot) const noexcept {
    if (console_slot >= console_slots_) return DescriptorUavKind::None;
    const uint32_t mapped = mapping_[console_slot].load(std::memory_order_acquire);
    if (mapped == 0) return DescriptorUavKind::None;
    return NullKindForHostSlot(mapped - 1u);
}

std::vector<uint64_t> DescriptorMirror::TakeReleasedResources() {
    std::vector<uint64_t> out;
    {
        std::lock_guard<std::mutex> lock(released_mutex_);
        out.assign(released_resources_.begin(), released_resources_.end());
        released_resources_.clear();
    }
    return out;
}

std::vector<uint64_t> DescriptorMirror::DrainReleasedResources(uint32_t budget) {
    std::vector<uint64_t> out;
    if (budget == 0) return out;
    {
        std::lock_guard<std::mutex> lock(released_mutex_);
        const size_t take = (std::min)(static_cast<size_t>(budget), released_resources_.size());
        if (take == 0) return out;
        out.reserve(take);
        // Issue #1017: pop from the deque front so each drained token is O(1)
        // instead of shifting the whole release list a vector erase would.
        for (size_t i = 0; i < take; ++i) {
            out.push_back(released_resources_.front());
            released_resources_.pop_front();
        }
    }
    released_drained_.fetch_add(out.size(), std::memory_order_relaxed);
    return out;
}

std::vector<uint64_t> DescriptorMirror::TakeAllResourceTokens() {
    std::vector<uint64_t> out;
    for (uint32_t i = 0; i < host_slots_; ++i) {
        const uint64_t token = slot_resource_[i].exchange(
            kNoKeptDescriptorResource, std::memory_order_acq_rel);
        if (token != kNoKeptDescriptorResource) {
            out.push_back(token);
            if (twin_offset_ != 0) token_slots_.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    if (!out.empty()) resources_released_.fetch_add(out.size(), std::memory_order_relaxed);
    return out;
}

void DescriptorMirror::MarkAllInFlight(uint64_t fence_value, uint64_t queue_id) {
    if (fence_value == 0) return;
    uint64_t token = 0;
    {
        std::lock_guard<std::mutex> lock(fence_mutex_);
        token = ++next_fence_token_;
        const auto completed = queue_completed_.find(queue_id);
        if (completed == queue_completed_.end() || fence_value > completed->second) {
            PendingFence pending;
            pending.queue_id = queue_id;
            pending.fence_value = fence_value;
            pending.covers_all_used = true;
            pending.alloc_seq_limit = next_alloc_seq_.load(std::memory_order_acquire);
            pending.host_slot = kInvalidDescriptorSlot;
            pending_fences_[token] = pending;
        }
    }
    // Each shard is locked in turn and released before the next one is taken, so
    // this never nests two shard locks. The slots that are not resident are
    // skipped: a free slot has nothing the GPU can name.
    for (const auto& shard : shards_) {
        std::lock_guard<std::mutex> lock(shard->mutex);
        for (uint32_t i = 0; i < shard->count; ++i) {
            if (!IsUsed(*shard, i)) continue;
            StoreSlotFenceMax(slot_fence_[shard->first + i], token);
        }
    }
}

void DescriptorMirror::MarkSlotInFlight(uint32_t console_slot, uint64_t fence_value,
                                        uint64_t queue_id) {
    if (console_slot >= console_slots_ || fence_value == 0) return;
    const uint32_t mapped = mapping_[console_slot].load(std::memory_order_acquire);
    if (mapped == 0) return;
    const uint32_t host_slot = mapped - 1u;
    if (host_slot >= host_slots_) return;
    std::lock_guard<std::mutex> lock(fence_mutex_);
    const uint64_t token = ++next_fence_token_;
    const auto completed = queue_completed_.find(queue_id);
    if (completed == queue_completed_.end() || fence_value > completed->second) {
        PendingFence pending;
        pending.queue_id = queue_id;
        pending.fence_value = fence_value;
        pending.covers_all_used = false;
        pending.alloc_seq_limit = 0;
        pending.host_slot = host_slot;
        pending_fences_[token] = pending;
    }
    // Issue #1063: update the slot under fence_mutex_ so a thread preempted
    // before this store cannot publish an older token over a newer one.
    StoreSlotFenceMax(slot_fence_[host_slot], token);
}

void DescriptorMirror::AdvanceFence(uint64_t completed_value, uint64_t queue_id) {
    if (completed_value != 0) {
        std::lock_guard<std::mutex> lock(fence_mutex_);
        auto completed = queue_completed_.find(queue_id);
        if (completed == queue_completed_.end() || completed_value > completed->second) {
            queue_completed_[queue_id] = completed_value;
            const uint64_t reached = completed_value;
            for (auto it = pending_fences_.begin(); it != pending_fences_.end();) {
                if (it->second.queue_id == queue_id && it->second.fence_value <= reached) {
                    it = pending_fences_.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    uint64_t current = completed_fence_.load(std::memory_order_acquire);
    while (current < completed_value &&
           !completed_fence_.compare_exchange_weak(current, completed_value,
                                                   std::memory_order_acq_rel)) {
    }
}

bool DescriptorMirror::SlotBlockedByPendingLocked(uint32_t host_slot) const noexcept {
    if (host_slot >= host_slots_) return false;
    const uint64_t alloc_seq = slot_alloc_seq_[host_slot].load(std::memory_order_acquire);
    for (const auto& entry : pending_fences_) {
        const PendingFence& pending = entry.second;
        if (pending.covers_all_used) {
            // The batch named every host slot resident when it was issued.
            if (alloc_seq <= pending.alloc_seq_limit) return true;
        } else if (pending.host_slot == host_slot) {
            return true;
        }
    }
    return false;
}

uint32_t DescriptorMirror::pending_retirements() const noexcept {
    std::lock_guard<std::mutex> lock(fence_mutex_);
    if (pending_fences_.empty()) return 0;
    uint32_t pending = 0;
    for (uint32_t i = 0; i < host_slots_; ++i) {
        const uint64_t token = slot_fence_[i].load(std::memory_order_acquire);
        if (token != 0 && SlotBlockedByPendingLocked(i)) ++pending;
    }
    return pending;
}

bool DescriptorMirror::IsSlotSafeToRecycle(uint32_t host_slot) const noexcept {
    if (host_slot >= host_slots_) return false;
    const uint64_t token = slot_fence_[host_slot].load(std::memory_order_acquire);
    if (token == 0) return true;
    std::lock_guard<std::mutex> lock(fence_mutex_);
    if (pending_fences_.empty()) return true;
    // Issue #1063: only the pending fences that actually named this host slot
    // block it. Another queue's older pending batch covers only slots whose
    // allocation sequence it saw, so a newer slot on a fast queue recycles
    // without waiting behind a slow copy or compute queue.
    return !SlotBlockedByPendingLocked(host_slot);
}

void DescriptorMirror::NoteResourceReleased(uint32_t host_slot) {
    if (host_slot >= host_slots_) return;
    const uint64_t token = slot_resource_[host_slot].exchange(
        kNoKeptDescriptorResource, std::memory_order_acq_rel);
    if (token == kNoKeptDescriptorResource) return;
    if (twin_offset_ != 0) token_slots_.fetch_sub(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(released_mutex_);
    released_resources_.push_back(token);
    resources_released_.fetch_add(1, std::memory_order_relaxed);
}

DescriptorMirrorStats DescriptorMirror::Stats() const {
    DescriptorMirrorStats stats;
    stats.writes = writes_.load(std::memory_order_relaxed);
    stats.marks = marks_.load(std::memory_order_relaxed);
    stats.evictions = evictions_.load(std::memory_order_relaxed);
    stats.second_chance_promotions =
        second_chance_promotions_.load(std::memory_order_relaxed);
    stats.re_evictions = re_evictions_.load(std::memory_order_relaxed);
    stats.clears = clears_reported_.load(std::memory_order_relaxed);
    stats.pool_exhaustions = exhaustions_.load(std::memory_order_relaxed);
    stats.windows_pinned = windows_pinned_.load(std::memory_order_relaxed);
    stats.windows_refused = windows_refused_.load(std::memory_order_relaxed);
    stats.peak_host_slots = peak_in_use_.load(std::memory_order_relaxed);
    stats.host_slots_in_use = in_use_.load(std::memory_order_relaxed);
    stats.resources_retained = resources_retained_.load(std::memory_order_relaxed);
    stats.resources_released = resources_released_.load(std::memory_order_relaxed);
    stats.slots_retired = slots_retired_.load(std::memory_order_relaxed);
    stats.delayed_recycles = delayed_recycles_.load(std::memory_order_relaxed);
    stats.kind_updates = kind_updates_.load(std::memory_order_relaxed);
    stats.kind_clears = kind_clears_.load(std::memory_order_relaxed);
    stats.synced_slots = synced_slots_.load(std::memory_order_relaxed);
    stats.refused_double_sync = refused_double_sync_.load(std::memory_order_relaxed);
    stats.stale_marks = stale_marks_.load(std::memory_order_relaxed);
    stats.gpu_handles_translated = gpu_handles_translated_.load(std::memory_order_relaxed);
    stats.gpu_handles_untranslated =
        gpu_handles_untranslated_.load(std::memory_order_relaxed);
    stats.released_drained = released_drained_.load(std::memory_order_relaxed);
    return stats;
}

}  // namespace blackwall::gpu
