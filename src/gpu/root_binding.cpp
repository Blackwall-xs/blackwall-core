// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/root_binding.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <limits>

#include "blackwall/gpu/rdna2_lifter.h"

namespace blackwall::gpu::rootbinding {

namespace {

constexpr uint64_t kUnboundedEnd = std::numeric_limits<uint64_t>::max();

// The half-open end of `[offset, offset + size)`. A size of zero names the rest
// of the resource and is unbounded; an end that would wrap is unbounded too.
uint64_t RangeEnd(uint64_t offset, uint64_t size) {
    if (size == 0) return kUnboundedEnd;
    if (offset > kUnboundedEnd - size) return kUnboundedEnd;
    return offset + size;
}

// Two half-open ranges overlap when each starts before the other ends, so two
// ranges that touch at one boundary do not overlap.
bool RangeOverlaps(uint64_t a_offset, uint64_t a_size, uint64_t b_offset, uint64_t b_size) {
    const uint64_t a_end = RangeEnd(a_offset, a_size);
    const uint64_t b_end = RangeEnd(b_offset, b_size);
    return a_offset < b_end && b_offset < a_end;
}

uint64_t FoldDigest(uint64_t h, uint64_t value) {
    h ^= value;
    h *= kDigestPrime;
    return h;
}

bool RegisterTaken(const PromotionPlan& plan, const ReflectedBinding& binding) {
    for (const PromotedRootDescriptor& d : plan.promoted) {
        if (d.cls == binding.cls && d.space == binding.space &&
            d.shader_register == binding.base_register) {
            return true;
        }
    }
    return false;
}

ReflectedViewShape ShapeFromDxilKind(uint32_t dxil_kind) {
    switch (static_cast<blackwall::rdna2::ResourceKind>(dxil_kind)) {
        case blackwall::rdna2::ResourceKind::kCbuffer:
            return ReflectedViewShape::kConstantBuffer;
        case blackwall::rdna2::ResourceKind::kRawBuffer:
            return ReflectedViewShape::kRawBuffer;
        case blackwall::rdna2::ResourceKind::kStructuredBuffer:
            return ReflectedViewShape::kStructuredBuffer;
        case blackwall::rdna2::ResourceKind::kTypedBuffer:
            return ReflectedViewShape::kTypedBuffer;
        case blackwall::rdna2::ResourceKind::kTexture1D:
        case blackwall::rdna2::ResourceKind::kTexture2D:
        case blackwall::rdna2::ResourceKind::kTexture2DMS:
        case blackwall::rdna2::ResourceKind::kTexture3D:
        case blackwall::rdna2::ResourceKind::kTextureCube:
        case blackwall::rdna2::ResourceKind::kTexture1DArray:
        case blackwall::rdna2::ResourceKind::kTexture2DArray:
        case blackwall::rdna2::ResourceKind::kTexture2DMSArray:
        case blackwall::rdna2::ResourceKind::kTextureCubeArray:
        case blackwall::rdna2::ResourceKind::kTbuffer:
            return ReflectedViewShape::kTexture;
        case blackwall::rdna2::ResourceKind::kRtAccelStruct:
            return ReflectedViewShape::kOther;
        case blackwall::rdna2::ResourceKind::kUnknown:
        case blackwall::rdna2::ResourceKind::kSampler:
            return ReflectedViewShape::kUnknown;
    }
    return ReflectedViewShape::kUnknown;
}

bool ViewSupportsRootDescriptor(const ReflectedBinding& binding) {
    if (binding.cls != ReflectedClass::kSrv && binding.cls != ReflectedClass::kUav) return true;
    return binding.view_shape == ReflectedViewShape::kRawBuffer ||
           binding.view_shape == ReflectedViewShape::kStructuredBuffer;
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. Promotion of reflected bindings into root descriptors
// ---------------------------------------------------------------------------

const char* ReflectedClassName(ReflectedClass cls) noexcept {
    switch (cls) {
        case ReflectedClass::kCbv: return "cbv";
        case ReflectedClass::kSrv: return "srv";
        case ReflectedClass::kUav: return "uav";
        case ReflectedClass::kSampler: return "sampler";
    }
    return "unknown";
}

const char* PromotionVerdictName(PromotionVerdict verdict) noexcept {
    switch (verdict) {
        case PromotionVerdict::kPromoted: return "promoted";
        case PromotionVerdict::kAlreadyRoot: return "already-root";
        case PromotionVerdict::kDisabled: return "disabled";
        case PromotionVerdict::kSampler: return "sampler";
        case PromotionVerdict::kRangeNotSingle: return "range-not-single";
        case PromotionVerdict::kDynamicIndex: return "dynamic-index";
        case PromotionVerdict::kUnknownRange: return "unknown-range";
        case PromotionVerdict::kDuplicateRegister: return "duplicate-register";
        case PromotionVerdict::kPromotionLimit: return "promotion-limit";
        case PromotionVerdict::kCostBudget: return "cost-budget";
        case PromotionVerdict::kViewNotBuffer: return "view-not-buffer";
    }
    return "unknown";
}

PromotionPlan PlanRootBindingPromotion(const ReflectedBinding* bindings, size_t count,
                                       const PromotionOptions& options) {
    PromotionPlan plan;
    plan.policy_digest = RootBindingPolicyDigest(options);
    if (bindings == nullptr) count = 0;
    plan.decisions.reserve(count);

    for (size_t i = 0; i < count; ++i) {
        const ReflectedBinding& binding = bindings[i];
        PromotionVerdict verdict = PromotionVerdict::kPromoted;
        uint32_t slot = 0;

        if (!options.enabled) {
            verdict = PromotionVerdict::kDisabled;
        } else if (binding.already_root) {
            verdict = PromotionVerdict::kAlreadyRoot;
        } else if (binding.cls == ReflectedClass::kSampler) {
            verdict = PromotionVerdict::kSampler;
        } else if (!ViewSupportsRootDescriptor(binding)) {
            verdict = PromotionVerdict::kViewNotBuffer;
        } else if (binding.count != 1) {
            verdict = PromotionVerdict::kRangeNotSingle;
        } else if (binding.dynamic_index) {
            verdict = PromotionVerdict::kDynamicIndex;
        } else if (binding.byte_size == 0) {
            verdict = PromotionVerdict::kUnknownRange;
        } else if (RegisterTaken(plan, binding)) {
            verdict = PromotionVerdict::kDuplicateRegister;
        } else if (options.max_promotions != 0 &&
                   static_cast<uint32_t>(plan.promoted.size()) >= options.max_promotions) {
            verdict = PromotionVerdict::kPromotionLimit;
        } else {
            const bool slot_ok =
                options.first_root_parameter < kRootSignatureParameterLimit &&
                plan.promoted.size() <
                    static_cast<size_t>(kRootSignatureParameterLimit - options.first_root_parameter);
            const uint32_t cost = static_cast<uint32_t>(plan.promoted.size()) *
                                  kRootDescriptorCostDwords;
            const bool budget_ok =
                options.reserved_cost_dwords <= kRootSignatureCostLimitDwords &&
                cost <= kRootSignatureCostLimitDwords - options.reserved_cost_dwords &&
                kRootDescriptorCostDwords <=
                    kRootSignatureCostLimitDwords - options.reserved_cost_dwords - cost;
            if (!slot_ok || !budget_ok) {
                verdict = PromotionVerdict::kCostBudget;
            } else {
                slot = options.first_root_parameter +
                       static_cast<uint32_t>(plan.promoted.size());
            }
        }

        if (verdict == PromotionVerdict::kPromoted) {
            PromotedRootDescriptor descriptor;
            descriptor.binding_index = static_cast<uint32_t>(i);
            descriptor.root_parameter = slot;
            descriptor.cls = binding.cls;
            descriptor.space = binding.space;
            descriptor.shader_register = binding.base_register;
            descriptor.visibility =
                binding.visibility != 0 ? binding.visibility : options.default_visibility;
            descriptor.byte_size = binding.byte_size;
            plan.promoted.push_back(descriptor);
        }
        plan.decisions.push_back(BindingDecision{static_cast<uint32_t>(i), verdict});
    }

    plan.cost_dwords = static_cast<uint32_t>(plan.promoted.size()) * kRootDescriptorCostDwords;
    plan.total_cost_dwords =
        options.reserved_cost_dwords > std::numeric_limits<uint32_t>::max() - plan.cost_dwords
            ? std::numeric_limits<uint32_t>::max()
            : options.reserved_cost_dwords + plan.cost_dwords;
    plan.plan_digest = FoldRootBindingPlanDigest(plan.policy_digest, plan);
    return plan;
}

PromotionPlan PlanRootBindingPromotion(const std::vector<ReflectedBinding>& bindings,
                                       const PromotionOptions& options) {
    return PlanRootBindingPromotion(bindings.empty() ? nullptr : bindings.data(), bindings.size(),
                                    options);
}

std::vector<ReflectedBinding> ReflectedBindingsFromLift(
    const blackwall::rdna2::NativeProgram& program,
    const blackwall::rdna2::ResourceBindings& bindings) {
    std::vector<ReflectedBinding> out;
    out.reserve(bindings.bindings.size());
    for (size_t i = 0; i < bindings.bindings.size(); ++i) {
        const blackwall::rdna2::ResourceBinding& binding = bindings.bindings[i];
        ReflectedBinding reflected;
        switch (binding.cls) {
            case blackwall::rdna2::ResourceClass::kCbv:
                reflected.cls = ReflectedClass::kCbv;
                break;
            case blackwall::rdna2::ResourceClass::kSrv:
                reflected.cls = ReflectedClass::kSrv;
                break;
            case blackwall::rdna2::ResourceClass::kUav:
                reflected.cls = ReflectedClass::kUav;
                break;
            case blackwall::rdna2::ResourceClass::kSampler:
                continue;  // a sampler has no root descriptor form to promote
        }
        reflected.space = binding.space;
        reflected.base_register = binding.lower_bound;
        reflected.count = binding.range;
        const uint32_t slot = binding.root_slot >= 0
                                  ? static_cast<uint32_t>(binding.root_slot)
                                  : kNoRootParameter;
        reflected.root_slot = slot;
        // The lift declares every binding visible to the whole stage.
        reflected.visibility = 0;
        // The lift states a constant buffer's size in bytes; an SRV or UAV
        // range is left for the caller to size from the resource it names.
        if (reflected.cls == ReflectedClass::kCbv) reflected.byte_size = binding.cbv_size;
        reflected.view_shape = ShapeFromDxilKind(binding.dxil_kind);
        reflected.element_type = binding.element_type;
        reflected.components = binding.components;
        reflected.stride = binding.stride;
        // A console root descriptor is already bound directly by the shim, so
        // promoting it again would add a second host root parameter for the
        // same view. Only a descriptor-table root is a candidate.
        if (slot != kNoRootParameter) {
            for (const blackwall::rdna2::RootLayoutEntry& entry : program.layout) {
                if (static_cast<uint32_t>(entry.root_slot) != slot) continue;
                const blackwall::rdna2::RootKind root_kind =
                    static_cast<blackwall::rdna2::RootKind>(entry.root_type);
                reflected.already_root =
                    root_kind == blackwall::rdna2::RootKind::kCbv ||
                    root_kind == blackwall::rdna2::RootKind::kSrv ||
                    root_kind == blackwall::rdna2::RootKind::kUav;
                break;
            }
        }
        for (const blackwall::rdna2::DescriptorUse& use : bindings.uses) {
            if (use.binding != static_cast<uint32_t>(i)) continue;
            if (use.dynamic_index) {
                reflected.dynamic_index = true;
                break;
            }
        }
        out.push_back(reflected);
    }
    return out;
}

bool RootBindingPromotionSwitchIsOn(const char* value) {
    return !(value != nullptr && value[0] == '0' && value[1] == '\0');
}

bool RootBindingPromotionEnabled() {
    // Read on every call rather than cached: a test that flips the variable in
    // its own process must see the flip, and one environment read per promotion
    // decision is not the path's cost.
#if defined(_MSC_VER)
    // `_dupenv_s` is the spelling this translation unit's /W4 answers; the
    // buffer it hands back is the caller's to free.
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, "BLACKWALL_ROOT_BINDING_PROMOTION") != 0) {
        value = nullptr;
    }
    const bool enabled = RootBindingPromotionSwitchIsOn(value);
    std::free(value);
    return enabled;
#else
    return RootBindingPromotionSwitchIsOn(std::getenv("BLACKWALL_ROOT_BINDING_PROMOTION"));
#endif
}

PromotionOptions DefaultPromotionOptions() {
    PromotionOptions options;
    options.enabled = RootBindingPromotionEnabled();
    return options;
}

uint64_t RootBindingPolicyDigest(const PromotionOptions& options) {
    uint64_t h = kDigestSeed;
    h = FoldDigest(h, 0x524F4F54ull);  // domain tag, four ASCII bytes
    h = FoldDigest(h, options.enabled ? 1u : 0u);
    h = FoldDigest(h, options.reserved_cost_dwords);
    h = FoldDigest(h, options.max_promotions);
    h = FoldDigest(h, options.first_root_parameter);
    h = FoldDigest(h, options.default_visibility);
    return h;
}

uint64_t FoldRootBindingPlanDigest(uint64_t state_digest, const PromotionPlan& plan) {
    uint64_t h = FoldDigest(state_digest, 0x524F4C41ull);  // domain tag, four ASCII bytes
    h = FoldDigest(h, static_cast<uint64_t>(plan.promoted.size()));
    for (const PromotedRootDescriptor& descriptor : plan.promoted) {
        h = FoldDigest(h, descriptor.root_parameter);
        h = FoldDigest(h, static_cast<uint64_t>(descriptor.cls));
        h = FoldDigest(h, descriptor.space);
        h = FoldDigest(h, descriptor.shader_register);
        h = FoldDigest(h, descriptor.visibility);
        h = FoldDigest(h, descriptor.byte_size);
    }
    return h;
}

// ---------------------------------------------------------------------------
// 2. Same-list pending writes: exact range-aware overlap
// ---------------------------------------------------------------------------

void PendingWriteRanges::NoteWrite(uint64_t resource, uint64_t offset, uint64_t size) {
    stats_.writes += 1;
    sequence_ += 1;
    const uint64_t seq = sequence_;
    uint64_t low = offset;
    uint64_t end = RangeEnd(offset, size);
    bool joined = false;

    // Join with every pending write of the same resource that overlaps or
    // touches the new range. A join can widen the range onto an entry an
    // earlier pass skipped, so the walk repeats until nothing more joins.
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < writes_.size();) {
            const Write& pending = writes_[i];
            if (pending.resource != resource) {
                ++i;
                continue;
            }
            const uint64_t pending_end = RangeEnd(pending.offset, pending.size);
            if (low <= pending_end && pending.offset <= end) {
                low = std::min(low, pending.offset);
                end = std::max(end, pending_end);
                writes_.erase(writes_.begin() + static_cast<std::ptrdiff_t>(i));
                changed = true;
                joined = true;
            } else {
                ++i;
            }
        }
    }
    if (joined) stats_.coalesced += 1;

    if (writes_.size() >= kPendingWriteCapacity) {
        // The table has no room for another distinct range. The tracker turns
        // conservative and answers every query as stale until it is reset,
        // which costs a rebind and never a stale read.
        overflowed_ = true;
        stats_.overflows += 1;
        return;
    }
    const uint64_t merged_size = end == kUnboundedEnd ? 0 : end - low;
    writes_.push_back(Write{resource, low, merged_size, seq});
}

void PendingWriteRanges::NoteSync(uint64_t resource, uint64_t offset, uint64_t size) {
    const uint64_t end = RangeEnd(offset, size);
    size_t kept = 0;
    bool dropped = false;
    for (size_t i = 0; i < writes_.size(); ++i) {
        const Write& pending = writes_[i];
        if (pending.resource == resource) {
            const uint64_t pending_end = RangeEnd(pending.offset, pending.size);
            if (pending.offset >= offset && pending_end <= end) {
                dropped = true;
                continue;
            }
        }
        writes_[kept++] = pending;
    }
    writes_.resize(kept);
    if (dropped) {
        stats_.syncs += 1;
        sync_epoch_ += 1;
    }
}

void PendingWriteRanges::NoteSyncAll(uint64_t resource) {
    NoteSync(resource, 0, 0);
}

bool PendingWriteRanges::Overlaps(uint64_t resource, uint64_t offset, uint64_t size) const {
    return OverlapsAfter(resource, offset, size, 0);
}

bool PendingWriteRanges::OverlapsAfter(uint64_t resource, uint64_t offset, uint64_t size,
                                       uint64_t since_sequence) const {
    if (overflowed_) return true;
    const uint64_t end = RangeEnd(offset, size);
    for (const Write& pending : writes_) {
        if (pending.resource != resource) continue;
        if (pending.seq <= since_sequence) continue;
        const uint64_t pending_end = RangeEnd(pending.offset, pending.size);
        if (offset < pending_end && pending.offset < end) return true;
    }
    return false;
}

void PendingWriteRanges::Reset() {
    writes_.clear();
    overflowed_ = false;
    stats_ = Stats{};
    // `sequence_` and `sync_epoch_` are left alone: a binding cached against
    // an earlier sequence or epoch must not look newer than a write or sync
    // recorded after this reset.
}

// ---------------------------------------------------------------------------
// 2b. The cached promoted bindings of one list
// ---------------------------------------------------------------------------

PromotedBindingCache::Entry* PromotedBindingCache::Find(uint32_t key) {
    for (Entry& entry : entries_) {
        if (entry.key == key) return &entry;
    }
    return nullptr;
}

const PromotedBindingCache::Entry* PromotedBindingCache::Find(uint32_t key) const {
    for (const Entry& entry : entries_) {
        if (entry.key == key) return &entry;
    }
    return nullptr;
}

void PromotedBindingCache::Record(uint32_t key, const BindingRange& range,
                                  const PendingWriteRanges& pending,
                                  uint64_t snapshot_generation, uint64_t gpu_address) {
    if (Entry* existing = Find(key)) {
        existing->range = range;
        existing->pending_sequence = pending.sequence();
        existing->snapshot_generation = snapshot_generation;
        existing->sync_epoch = pending.sync_epoch();
        existing->gpu_address = gpu_address;
        stats_.recorded += 1;
        return;
    }
    if (entries_.size() >= kCapacity) {
        // Drop the oldest. A dropped binding is a miss the caller answers by
        // rebinding, never a stale hit.
        entries_.erase(entries_.begin());
        stats_.evictions += 1;
    }
    Entry entry;
    entry.key = key;
    entry.range = range;
    entry.pending_sequence = pending.sequence();
    entry.snapshot_generation = snapshot_generation;
    entry.sync_epoch = pending.sync_epoch();
    entry.gpu_address = gpu_address;
    entries_.push_back(entry);
    stats_.recorded += 1;
}

bool PromotedBindingCache::Usable(uint32_t key, const PendingWriteRanges& pending,
                                  uint64_t current_generation) const {
    const Entry* entry = Find(key);
    if (entry == nullptr) {
        stats_.misses += 1;
        return false;
    }
    if (entry->snapshot_generation != current_generation) {
        stats_.invalidated_snapshot += 1;
        stats_.misses += 1;
        return false;
    }
    if (entry->sync_epoch != pending.sync_epoch()) {
        stats_.invalidated_sync += 1;
        stats_.misses += 1;
        return false;
    }
    if (pending.OverlapsAfter(entry->range.resource, entry->range.offset, entry->range.size,
                              entry->pending_sequence)) {
        stats_.invalidated_overlap += 1;
        stats_.misses += 1;
        return false;
    }
    stats_.hits += 1;
    return true;
}

bool PromotedBindingCache::Lookup(uint32_t key, uint64_t* out_gpu_address) const {
    const Entry* entry = Find(key);
    if (entry == nullptr) return false;
    if (out_gpu_address != nullptr) *out_gpu_address = entry->gpu_address;
    return true;
}

uint32_t PromotedBindingCache::InvalidateOverlapping(uint64_t resource, uint64_t offset,
                                                     uint64_t size) {
    uint32_t dropped = 0;
    size_t kept = 0;
    for (size_t i = 0; i < entries_.size(); ++i) {
        const Entry& entry = entries_[i];
        if (entry.range.resource == resource &&
            RangeOverlaps(entry.range.offset, entry.range.size, offset, size)) {
            dropped += 1;
            continue;
        }
        entries_[kept++] = entry;
    }
    entries_.resize(kept);
    stats_.invalidated_overlap += dropped;
    return dropped;
}

uint32_t PromotedBindingCache::InvalidateStale(uint64_t current_generation) {
    uint32_t dropped = 0;
    size_t kept = 0;
    for (size_t i = 0; i < entries_.size(); ++i) {
        const Entry& entry = entries_[i];
        if (entry.snapshot_generation != current_generation) {
            dropped += 1;
            continue;
        }
        entries_[kept++] = entry;
    }
    entries_.resize(kept);
    stats_.invalidated_snapshot += dropped;
    return dropped;
}

void PromotedBindingCache::Forget(uint32_t key) {
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].key != key) continue;
        entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
        return;
    }
}

void PromotedBindingCache::Reset() {
    entries_.clear();
    stats_ = Stats{};
}

// ---------------------------------------------------------------------------
// 3. Bounded cross-list constant buffer pool
// ---------------------------------------------------------------------------

const char* QueueTypeName(QueueType type) noexcept {
    switch (type) {
        case QueueType::kDirect: return "direct";
        case QueueType::kCompute: return "compute";
        case QueueType::kCopy: return "copy";
        case QueueType::Count: break;
    }
    return "unknown";
}

uint32_t ConstantBufferSizeClassFor(uint64_t bytes) noexcept {
    if (bytes == 0 || bytes > kConstantBufferMaxBlockBytes) return kConstantBufferSizeClasses;
    uint32_t size_class = 0;
    uint64_t block = kConstantBufferMinBlockBytes;
    while (block < bytes) {
        block <<= 1;
        ++size_class;
    }
    return size_class;
}

uint64_t ConstantBufferClassBytes(uint32_t size_class) noexcept {
    if (size_class >= kConstantBufferSizeClasses) return 0;
    return kConstantBufferMinBlockBytes << size_class;
}

const char* ConstantBufferPoolOutcomeName(ConstantBufferPoolOutcome outcome) noexcept {
    switch (outcome) {
        case ConstantBufferPoolOutcome::kAcquired: return "acquired";
        case ConstantBufferPoolOutcome::kReused: return "reused";
        case ConstantBufferPoolOutcome::kInvalid: return "invalid";
        case ConstantBufferPoolOutcome::kCapRefused: return "cap-refused";
    }
    return "unknown";
}

ConstantBufferPool::ConstantBufferPool(ConstantBufferPoolConfig config) : config_(config) {}

size_t ConstantBufferPool::QueueIndex(QueueType queue) noexcept {
    return static_cast<size_t>(queue);
}

uint64_t ConstantBufferPool::DropOldestCachedLocked(QueueType queue) {
    std::vector<CachedBlock>& list = cached_[QueueIndex(queue)];
    if (list.empty()) return 0;
    size_t pick = 0;
    for (size_t i = 1; i < list.size(); ++i) {
        if (list[i].last_use < list[pick].last_use) pick = i;
    }
    const uint64_t bytes = list[pick].bytes;
    list.erase(list.begin() + static_cast<std::ptrdiff_t>(pick));
    cached_bytes_ -= bytes;
    return bytes;
}

bool ConstantBufferPool::EvictOneLocked() {
    bool found = false;
    uint64_t best_stamp = 0;
    QueueType best_queue = QueueType::kDirect;
    for (uint32_t q = 0; q < static_cast<uint32_t>(QueueType::Count); ++q) {
        for (const CachedBlock& block : cached_[q]) {
            if (!found || block.last_use < best_stamp) {
                found = true;
                best_stamp = block.last_use;
                best_queue = static_cast<QueueType>(q);
            }
        }
    }
    if (!found) return false;
    DropOldestCachedLocked(best_queue);
    stats_.evictions += 1;
    return true;
}

ConstantBufferPoolOutcome ConstantBufferPool::Acquire(uint64_t bytes, QueueType queue,
                                                      uint64_t list_tag,
                                                      ConstantBufferBlock& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    out = ConstantBufferBlock{};
    if (static_cast<uint32_t>(queue) >= static_cast<uint32_t>(QueueType::Count)) {
        stats_.refusals += 1;
        return ConstantBufferPoolOutcome::kInvalid;
    }
    const uint32_t size_class = ConstantBufferSizeClassFor(bytes);
    if (size_class == kConstantBufferSizeClasses) {
        stats_.refusals += 1;
        return ConstantBufferPoolOutcome::kInvalid;
    }
    const uint64_t block_bytes = ConstantBufferClassBytes(size_class);

    // A cached block of the same queue type and size class serves the request
    // without spending any of the cap. The most recently released block is the
    // one taken, so the least recently used block is the one eviction finds.
    std::vector<CachedBlock>& list = cached_[QueueIndex(queue)];
    size_t pick = list.size();
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].size_class != size_class) continue;
        if (pick == list.size() || list[i].last_use > list[pick].last_use) pick = i;
    }
    if (pick < list.size()) {
        const CachedBlock block = list[pick];
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(pick));
        cached_bytes_ -= block.bytes;

        LiveBlock live;
        live.id = block.id;
        live.queue = queue;
        live.size_class = size_class;
        live.bytes = block_bytes;
        live.requested_bytes = bytes;
        live.last_list = list_tag;
        live.last_use = ++clock_;
        live_.push_back(live);
        live_bytes_ += block_bytes;
        stats_.acquires += 1;
        stats_.reuses += 1;
        if (block.last_list != list_tag) stats_.cross_list_reuses += 1;
        if (live_bytes_ + cached_bytes_ > peak_bytes_) {
            peak_bytes_ = live_bytes_ + cached_bytes_;
        }
        out.id = block.id;
        out.queue = queue;
        out.size_class = size_class;
        out.bytes = block_bytes;
        out.requested_bytes = bytes;
        return ConstantBufferPoolOutcome::kReused;
    }

    // A fresh block: make room by evicting cached blocks, least recently used
    // first across every queue type. A live block is never evicted, so a
    // request the live blocks leave no room for is refused.
    if (block_bytes > config_.cap_bytes) {
        stats_.refusals += 1;
        return ConstantBufferPoolOutcome::kCapRefused;
    }
    while (live_bytes_ + cached_bytes_ > config_.cap_bytes - block_bytes) {
        if (!EvictOneLocked()) {
            stats_.refusals += 1;
            return ConstantBufferPoolOutcome::kCapRefused;
        }
    }

    LiveBlock live;
    live.id = next_id_++;
    live.queue = queue;
    live.size_class = size_class;
    live.bytes = block_bytes;
    live.requested_bytes = bytes;
    live.last_list = list_tag;
    live.last_use = ++clock_;
    live_.push_back(live);
    live_bytes_ += block_bytes;
    stats_.acquires += 1;
    if (live_bytes_ + cached_bytes_ > peak_bytes_) {
        peak_bytes_ = live_bytes_ + cached_bytes_;
    }
    out.id = live.id;
    out.queue = queue;
    out.size_class = size_class;
    out.bytes = block_bytes;
    out.requested_bytes = bytes;
    return ConstantBufferPoolOutcome::kAcquired;
}

bool ConstantBufferPool::Release(uint32_t id, uint64_t list_tag) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t index = live_.size();
    for (size_t i = 0; i < live_.size(); ++i) {
        if (live_[i].id == id) {
            index = i;
            break;
        }
    }
    if (index == live_.size()) return false;
    const LiveBlock live = live_[index];
    live_.erase(live_.begin() + static_cast<std::ptrdiff_t>(index));
    live_bytes_ -= live.bytes;

    CachedBlock cached;
    cached.id = live.id;
    cached.size_class = live.size_class;
    cached.bytes = live.bytes;
    cached.last_use = ++clock_;
    cached.last_list = list_tag;
    const size_t queue_index = QueueIndex(live.queue);
    cached_[queue_index].push_back(cached);
    cached_bytes_ += live.bytes;
    stats_.releases += 1;

    // A queue type's reusable list is bounded too: when the bound is reached the
    // oldest cached block of that type is dropped rather than growing the list.
    while (config_.max_cached_blocks_per_queue != 0 &&
           static_cast<uint32_t>(cached_[queue_index].size()) >
               config_.max_cached_blocks_per_queue) {
        DropOldestCachedLocked(live.queue);
        stats_.evictions += 1;
    }
    return true;
}

uint64_t ConstantBufferPool::Trim() {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t bytes = 0;
    for (uint32_t q = 0; q < static_cast<uint32_t>(QueueType::Count); ++q) {
        for (const CachedBlock& block : cached_[q]) {
            bytes += block.bytes;
            stats_.trimmed_blocks += 1;
        }
        cached_[q].clear();
    }
    cached_bytes_ = 0;
    stats_.trimmed_bytes += bytes;
    return bytes;
}

uint64_t ConstantBufferPool::TrimQueue(QueueType queue) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (static_cast<uint32_t>(queue) >= static_cast<uint32_t>(QueueType::Count)) return 0;
    std::vector<CachedBlock>& list = cached_[QueueIndex(queue)];
    uint64_t bytes = 0;
    for (const CachedBlock& block : list) {
        bytes += block.bytes;
        stats_.trimmed_blocks += 1;
    }
    list.clear();
    cached_bytes_ -= bytes;
    stats_.trimmed_bytes += bytes;
    return bytes;
}

void ConstantBufferPool::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    live_.clear();
    for (uint32_t q = 0; q < static_cast<uint32_t>(QueueType::Count); ++q) cached_[q].clear();
    live_bytes_ = 0;
    cached_bytes_ = 0;
    peak_bytes_ = 0;
    next_id_ = 1;
    clock_ = 0;
    stats_ = ConstantBufferPoolStats{};
}

ConstantBufferPoolStats ConstantBufferPool::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ConstantBufferPoolStats stats = stats_;
    stats.live_blocks = live_.size();
    stats.live_bytes = live_bytes_;
    stats.cached_blocks = 0;
    for (uint32_t q = 0; q < static_cast<uint32_t>(QueueType::Count); ++q) {
        stats.cached_blocks += cached_[q].size();
    }
    stats.cached_bytes = cached_bytes_;
    stats.peak_bytes = peak_bytes_;
    return stats;
}

uint64_t ConstantBufferPool::live_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return live_bytes_;
}

uint64_t ConstantBufferPool::cached_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cached_bytes_;
}

uint64_t ConstantBufferPool::total_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return live_bytes_ + cached_bytes_;
}

uint32_t ConstantBufferPool::CachedBlocks(QueueType queue, uint32_t size_class) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (static_cast<uint32_t>(queue) >= static_cast<uint32_t>(QueueType::Count)) return 0;
    uint32_t count = 0;
    for (const CachedBlock& block : cached_[QueueIndex(queue)]) {
        if (block.size_class == size_class) count += 1;
    }
    return count;
}

uint32_t ConstantBufferPool::CachedBlocks(QueueType queue) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (static_cast<uint32_t>(queue) >= static_cast<uint32_t>(QueueType::Count)) return 0;
    return static_cast<uint32_t>(cached_[QueueIndex(queue)].size());
}

}  // namespace blackwall::gpu::rootbinding
