// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/coherence.h"

#include "blackwall/kernel/xmemory.h"

#include <algorithm>
#include <cstring>
#include <limits>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace blackwall::gpu {
namespace {

constexpr size_t kPageSize = 4096;

// The host's `MEM_WRITE_WATCH`: the pages of the region are watched, and
// the writes of a thread that goes through them are told.
constexpr DWORD kMemWriteWatch = 0x00200000;
constexpr DWORD kMemReserve = 0x00002000;
constexpr DWORD kMemCommit = 0x00001000;
constexpr DWORD kWriteWatchFlagReset = 0x01;

}  // namespace

// ---------------------------------------------------------------------------
// The write watch
// ---------------------------------------------------------------------------

WriteWatch::~WriteWatch() {
    Release();
}

bool WriteWatch::Supported() {
#if defined(_WIN32)
    return true;
#else
    return false;
#endif
}

Status WriteWatch::Allocate(size_t size) {
    Release();
#if defined(_WIN32)
    if (size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A watched region needs a size");
    }
    void* memory = VirtualAlloc(nullptr, size, kMemReserve | kMemCommit | kMemWriteWatch,
                                PAGE_READWRITE);
    if (!memory) {
        return Status::Error(StatusCode::OutOfMemory, "The watched memory could not be allocated");
    }
    base_ = memory;
    size_ = size;
    return Status::Ok();
#else
    (void)size;
    return Status::Error(StatusCode::NotImplemented, "Write watching needs Windows");
#endif
}

void WriteWatch::Release() {
#if defined(_WIN32)
    if (base_) {
        VirtualFree(base_, 0, MEM_RELEASE);
    }
#endif
    base_ = nullptr;
    size_ = 0;
}

Status WriteWatch::TakeDirtyRanges(std::vector<DirtyRange>& out) {
    out.clear();
#if defined(_WIN32)
    if (!base_ || size_ == 0) {
        return Status::Error(StatusCode::NotFound, "There is no watched memory");
    }
    const size_t pages = (size_ + kPageSize - 1) / kPageSize;
    std::vector<void*> addresses(pages, nullptr);
    ULONG_PTR count = static_cast<ULONG_PTR>(pages);
    DWORD granularity = 0;
    // Reading the watch resets it: the writes after this call are the ones
    // the next one reports.
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, base_, size_, addresses.data(), &count,
                      &granularity) != 0) {
        return Status::Error(StatusCode::InvalidArgument, "The watch could not be read");
    }
    if (count == 0) {
        return Status::Ok();
    }
    // The pages are the units the host reports; a range of the region is
    // the pages that were written, joined where they follow each other.
    uint64_t first = 0;
    uint64_t last = 0;
    bool open = false;
    for (ULONG i = 0; i < count; ++i) {
        const auto* address = static_cast<const uint8_t*>(addresses[i]);
        const uint64_t offset = static_cast<uint64_t>(address - static_cast<const uint8_t*>(base_));
        if (open && offset == last) {
            last = offset + granularity;
            continue;
        }
        if (open) {
            out.push_back(DirtyRange{first, last - first});
        }
        first = offset;
        last = offset + granularity;
        open = true;
    }
    if (open) {
        out.push_back(DirtyRange{first, last - first});
    }
    // A range past the end of the region is the end of it.
    for (DirtyRange& range : out) {
        if (range.offset + range.size > size_) {
            range.size = size_ > range.offset ? size_ - range.offset : 0;
        }
    }
    return Status::Ok();
#else
    return Status::Error(StatusCode::NotImplemented, "Write watching needs Windows");
#endif
}

// ---------------------------------------------------------------------------
// The shadow buffers
// ---------------------------------------------------------------------------

ShadowBuffers::~ShadowBuffers() {
    Clear();
}

ShadowBuffers::Entry* ShadowBuffers::Find(uint64_t guest_va) {
    for (auto& entry : entries_) {
        if (entry->guest_va == guest_va) {
            return entry.get();
        }
    }
    return nullptr;
}

Status ShadowBuffers::Acquire(uint64_t guest_va, uint64_t size, uint32_t* out_handle) {
    if (guest_va == 0 || size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A shadow needs an address and a size");
    }
    if (Entry* existing = Find(guest_va)) {
        if (out_handle) {
            *out_handle = existing->handle;
        }
        return Status::Ok();
    }
    auto entry = std::make_unique<Entry>();
    entry->guest_va = guest_va;
    entry->size = size;
    entry->handle = next_handle_++;
    entry->watch = std::make_unique<WriteWatch>();
    auto st = entry->watch->Allocate(static_cast<size_t>(size));
    if (!st.ok()) {
        return st;
    }
    Entry* raw = entry.get();
    entries_.push_back(std::move(entry));
    if (out_handle) {
        *out_handle = raw->handle;
    }
    return Status::Ok();
}

Status ShadowBuffers::TakeDirtyRanges(uint64_t guest_va, std::vector<DirtyRange>& out) {
    out.clear();
    Entry* entry = Find(guest_va);
    if (!entry) {
        return Status::Error(StatusCode::NotFound, "There is no shadow of that memory");
    }
    std::vector<DirtyRange> watched;
    auto st = entry->watch->TakeDirtyRanges(watched);
    if (!st.ok()) {
        return st;
    }
    // The shadow's own watch sees a block the host allocated; the pages the
    // memory layer reported are the ones its read-only watch saw on a view the
    // host could not watch at all. Both are the title's writes and both are
    // uploaded, joined where they follow each other.
    std::vector<DirtyRange> marked;
    marked.swap(entry->dirty);
    watched.insert(watched.end(), marked.begin(), marked.end());
    if (watched.size() > 1) {
        std::sort(watched.begin(), watched.end(),
                  [](const DirtyRange& a, const DirtyRange& b) { return a.offset < b.offset; });
        std::vector<DirtyRange> joined;
        joined.reserve(watched.size());
        for (const DirtyRange& range : watched) {
            if (!joined.empty()) {
                DirtyRange& last = joined.back();
                if (range.offset <= last.offset + last.size) {
                    const uint64_t end = std::max<uint64_t>(last.offset + last.size,
                                                            range.offset + range.size);
                    last.size = end - last.offset;
                    continue;
                }
            }
            joined.push_back(range);
        }
        joined.swap(watched);
    }
    out = watched;
    return Status::Ok();
}

Status ShadowBuffers::MarkDirty(uint64_t guest_va, uint64_t offset, uint64_t size) {
    Entry* entry = Find(guest_va);
    if (!entry) {
        return Status::Error(StatusCode::NotFound, "There is no shadow of that memory");
    }
    if (size == 0 || offset >= entry->size) {
        // A range that names no byte of the shadow is not a write to it.
        return Status::Ok();
    }
    const uint64_t bytes = std::min<uint64_t>(size, entry->size - offset);
    entry->dirty.push_back(DirtyRange{offset, bytes});
    return Status::Ok();
}

Status ShadowBuffers::ReadBack(uint64_t guest_va, uint64_t offset, uint64_t size, void* dst) {
    Entry* entry = Find(guest_va);
    if (!entry) {
        return Status::Error(StatusCode::NotFound, "There is no shadow of that memory");
    }
    if (!dst) {
        return Status::Error(StatusCode::InvalidArgument, "A read back needs a place");
    }
    if (offset + size > entry->size) {
        return Status::Error(StatusCode::InvalidArgument, "The read is past the shadow");
    }
    std::memcpy(dst, static_cast<const uint8_t*>(entry->watch->base()) + offset,
                static_cast<size_t>(size));
    return Status::Ok();
}

void ShadowBuffers::Forget(uint64_t guest_va) {
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                   [&](const std::unique_ptr<Entry>& entry) {
                                       return entry->guest_va == guest_va;
                                   }),
                    entries_.end());
}

void ShadowBuffers::Clear() {
    entries_.clear();
}

size_t ShadowBuffers::Count() const {
    return entries_.size();
}

// ---------------------------------------------------------------------------
// The ranges one submission or one readback copies
// ---------------------------------------------------------------------------

namespace {

// One pass over the dirty ranges at one coalescing gap: the ranges that hold no
// byte of the resource are dropped, the rest are clamped, put in order and
// joined where the gap between two is at most `gap`.
void CoalesceDirtyRanges(uint64_t resource_size,
                         const std::vector<DirtyRange>& dirty,
                         uint64_t gap,
                         std::vector<ShadowUploadRange>& out) {
    out.clear();
    std::vector<ShadowUploadRange> kept;
    kept.reserve(dirty.size());
    for (const DirtyRange& range : dirty) {
        if (range.size == 0) {
            continue;
        }
        if (range.offset >= resource_size) {
            continue;
        }
        ShadowUploadRange r{range.offset, range.size};
        if (r.size > resource_size - r.offset) {
            r.size = resource_size - r.offset;
        }
        kept.push_back(r);
    }
    std::sort(kept.begin(), kept.end(), [](const ShadowUploadRange& a, const ShadowUploadRange& b) {
        return a.offset < b.offset;
    });
    for (const ShadowUploadRange& r : kept) {
        if (!out.empty()) {
            ShadowUploadRange& last = out.back();
            // The comparison avoids adding to an end that may sit at the top of
            // the range's own size, which would wrap.
            const uint64_t last_end = last.offset + last.size;
            const bool touches = r.offset <= last_end;
            const bool near_enough = !touches && gap != 0 && (r.offset - last_end) <= gap;
            if (touches || near_enough) {
                const uint64_t end = r.offset + r.size;
                if (end > last_end) {
                    last.size = end - last.offset;
                }
                continue;
            }
        }
        out.push_back(r);
    }
}

}  // namespace

Status PlanShadowUpload(
    uint64_t resource_size,
    const std::vector<DirtyRange>& dirty,
    uint64_t coalesce_bytes,
    size_t max_ranges,
    std::vector<ShadowUploadRange>& out) {
    out.clear();
    if (resource_size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A shadowed resource has a size");
    }
    CoalesceDirtyRanges(resource_size, dirty, coalesce_bytes, out);
    if (max_ranges != 0 && out.size() > max_ranges) {
        // The gap grows until the plan fits. A range left out of the plan would
        // be a write the GPU never sees - the watch has already reported it and
        // reset - so the copy is made wider instead.
        uint64_t gap = coalesce_bytes;
        while (out.size() > max_ranges) {
            const uint64_t wider = gap == 0 ? 1 : (gap > resource_size / 2 ? resource_size : gap * 2);
            CoalesceDirtyRanges(resource_size, dirty, wider, out);
            if (wider == gap || wider >= resource_size) {
                break;
            }
            gap = wider;
        }
    }
    return Status::Ok();
}

Status PlanShadowReadBack(
    uint64_t resource_size,
    uint64_t offset,
    uint64_t size,
    ShadowUploadRange& out) {
    out = ShadowUploadRange{};
    if (resource_size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A shadowed resource has a size");
    }
    if (offset >= resource_size) {
        return Status::Error(StatusCode::InvalidArgument, "The readback starts past the resource");
    }
    uint64_t bytes = size == 0 ? resource_size - offset : size;
    if (bytes > resource_size - offset) {
        bytes = resource_size - offset;
    }
    if (bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "The readback names no byte");
    }
    out.offset = offset;
    out.size = bytes;
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// Chunked staging (stage F30)
// ---------------------------------------------------------------------------

Status PlanChunkedShadowStaging(
    uint64_t resource_size,
    const std::vector<ShadowUploadRange>& ranges,
    uint64_t staging_bytes,
    std::vector<ShadowStageCopy>& out) {
    out.clear();
    if (resource_size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A shadowed resource has a size");
    }
    if (staging_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Staging needs room for at least one byte");
    }
    if (ranges.empty()) {
        return Status::Error(StatusCode::InvalidArgument, "No range was planned to stage");
    }
    // The staging buffer is what the copies of one batch share, so a batch ends
    // when the next copy would run past its end. Every range is clipped to the
    // resource here as well, so a caller that asks for bytes the resource does
    // not have records no copy past its end.
    uint64_t staging_used = 0;
    uint32_t batch = 0;
    for (const ShadowUploadRange& range : ranges) {
        if (range.offset >= resource_size || range.size == 0) {
            continue;
        }
        uint64_t copy_offset = range.offset;
        uint64_t remaining = std::min<uint64_t>(range.size, resource_size - range.offset);
        while (remaining > 0) {
            if (staging_used == staging_bytes) {
                ++batch;
                staging_used = 0;
            }
            const uint64_t piece = std::min<uint64_t>(remaining, staging_bytes - staging_used);
            ShadowStageCopy copy;
            copy.range.offset = copy_offset;
            copy.range.size = piece;
            copy.staging_offset = staging_used;
            copy.batch = batch;
            out.push_back(copy);
            copy_offset += piece;
            remaining -= piece;
            staging_used += piece;
        }
    }
    if (out.empty()) {
        out.clear();
        return Status::Error(StatusCode::InvalidArgument, "The ranges name no byte of the resource");
    }
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// Shadow residency (stage F30)
// ---------------------------------------------------------------------------

ShadowResidencyDecision DecideShadowResidency(
    uint64_t budget_bytes,
    uint64_t used_bytes,
    uint64_t request_bytes,
    uint64_t hard_ceiling_bytes) {
    ShadowResidencyDecision decision;
    // A budget of zero is a device that did not answer one. The caller's own
    // ceiling is then the only bound, and it is applied to the request rather
    // than to the pool: an unknown budget is not a reason to evict.
    const uint64_t limit =
        budget_bytes == 0
            ? hard_ceiling_bytes
            : std::max<uint64_t>(1, budget_bytes * kShadowBudgetPermille / 1000);
    decision.pool_limit = limit;
    if (request_bytes == 0) {
        return decision;
    }
    if (limit != 0 && request_bytes > limit) {
        // Evicting every other shadow would still leave this one over the pool.
        return decision;
    }
    decision.admit = true;
    if (limit == 0) {
        return decision;
    }
    const uint64_t total = used_bytes + request_bytes;
    if (total > limit) {
        decision.evict_bytes = total - limit;
    }
    return decision;
}

// ---------------------------------------------------------------------------
// Heap placement (stage F30)
// ---------------------------------------------------------------------------

const char* HeapPlacementOutcomeName(HeapPlacementOutcome outcome) noexcept {
    switch (outcome) {
        case HeapPlacementOutcome::Placed: return "placed";
        case HeapPlacementOutcome::Aliased: return "aliased";
        case HeapPlacementOutcome::OutOfRange: return "out-of-range";
        case HeapPlacementOutcome::Misaligned: return "misaligned";
        case HeapPlacementOutcome::Refused: return "refused";
    }
    return "unknown";
}

HeapPlacementPlan PlanHeapPlacement(
    uint64_t heap_size,
    uint64_t alignment,
    uint64_t offset,
    uint64_t size,
    const std::vector<HeapPlacement>& existing) {
    HeapPlacementPlan plan;
    if (heap_size == 0 || size == 0) {
        return plan;
    }
    // A zero alignment is the host's own default, which is at least one byte;
    // any other alignment has to be a power of two, because the host rounds a
    // resource's placement up to it.
    if (alignment != 0 && (alignment & (alignment - 1)) != 0) {
        return plan;
    }
    const uint64_t step = alignment == 0 ? 1 : alignment;
    if (offset % step != 0) {
        plan.outcome = HeapPlacementOutcome::Misaligned;
        return plan;
    }
    if (offset > heap_size || size > heap_size - offset) {
        plan.outcome = HeapPlacementOutcome::OutOfRange;
        return plan;
    }
    const uint64_t end = offset + size;
    uint64_t aliased = 0;
    for (const HeapPlacement& other : existing) {
        if (other.size == 0 || other.offset >= heap_size) {
            continue;
        }
        const uint64_t other_end = other.size > heap_size - other.offset
                                       ? heap_size
                                       : other.offset + other.size;
        const uint64_t overlap_begin = std::max(offset, other.offset);
        const uint64_t overlap_end = std::min(end, other_end);
        if (overlap_end > overlap_begin) {
            aliased += overlap_end - overlap_begin;
        }
    }
    if (aliased != 0) {
        plan.outcome = HeapPlacementOutcome::Aliased;
        plan.aliased_bytes = aliased;
        return plan;
    }
    plan.outcome = HeapPlacementOutcome::Placed;
    return plan;
}

// ---------------------------------------------------------------------------
// The console's raw descriptors
// ---------------------------------------------------------------------------

Status DecodeConsoleDescriptor(const void* data, size_t bytes, ConsoleDescriptor& out) {
    if (!data || bytes < 8) {
        return Status::Error(StatusCode::InvalidArgument, "A console descriptor has a size");
    }
    const uint32_t count = std::min<uint32_t>(27u, static_cast<uint32_t>(bytes / 4));
    const auto* raw = static_cast<const uint8_t*>(data);
    out.words[0] = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t word = 0;
        std::memcpy(&word, raw + i * 4, 4);
        out.words[i] = word;
    }
    out.word_count = count;
    // The first word names the kind of the descriptor.
    switch (out.words[0] & 0x3u) {
        case 0: out.kind = ConsoleDescriptorKind::kSampler; break;
        case 1: out.kind = ConsoleDescriptorKind::kShaderResource; break;
        case 2: out.kind = ConsoleDescriptorKind::kUnorderedAccess; break;
        default: out.kind = ConsoleDescriptorKind::kConstantBuffer; break;
    }
    // The payload: the address and the size the descriptor names.  A
    // descriptor of 32 bytes has them in the first two words; one of 64
    // bytes has them in the words the console's own layout puts them in.
    if (out.kind != ConsoleDescriptorKind::kSampler) {
        if (bytes >= 24) {
            uint64_t address = 0;
            uint64_t size = 0;
            std::memcpy(&address, raw + 8, 8);
            std::memcpy(&size, raw + 16, 8);
            out.address = address;
            out.size = size;
        }
        if (count > 5) {
            out.format = out.words[5];
        }
        if (count > 6) {
            out.flags = out.words[6];
        }
    }
    return Status::Ok();
}

namespace {

// The LOD bound the host takes: a NaN is the fallback, an infinity is
// clamped.
float FiniteLod(float value, float fallback) {
    if (value != value) {
        return fallback;
    }
    const float limit = 3.402823466e+38f;
    return (std::min)((std::max)(value, -limit), limit);
}

}  // namespace

Status DecodeConsoleSampler(const uint32_t words[27], bool aniso_point_mip, HostSamplerDesc& out) {
    if (!words) {
        return Status::Error(StatusCode::InvalidArgument, "A sampler description has words");
    }
    const auto f = [&](size_t i) {
        float v = 0.0f;
        std::memcpy(&v, &words[i], sizeof(v));
        return v;
    };
    const uint32_t mag = words[1];
    const uint32_t min = words[2];
    const uint32_t mip = words[3];
    const uint32_t mode = words[5];
    const uint32_t address[3] = {words[6], words[7], words[8]};
    const float min_lod = FiniteLod(f(9), 0.0f);
    const float max_lod = FiniteLod(f(10), min_lod);
    const float bias = f(11);
    const uint32_t anisotropy = words[13];
    const uint32_t compare = words[16];

    const auto linear = [](uint32_t filter) { return static_cast<uint32_t>(filter == 1u || filter == 3u); };
    const bool aniso = mag >= 2u || min >= 2u;
    // The console compares when the instruction says so, with the sampler's
    // function; the host needs a comparison sampler for that.  A sampler
    // given a real test (less ... greater-or-equal) is one; never, always
    // and none are plain samplers.
    constexpr uint32_t kLess = 2;
    constexpr uint32_t kGreaterEqual = 7;
    const bool compares = compare >= kLess && compare <= kGreaterEqual;
    const uint32_t reduction = (mode == 1u) ? 2u : (mode == 2u ? 3u : static_cast<uint32_t>(compares));
    uint32_t filter = 0;
    if (aniso) {
        // Anisotropic with point mips where the host has it, as for the
        // static samplers; else with linear mips, the nearest.
        filter = 0x54u | static_cast<uint32_t>(mip == 2u || !aniso_point_mip);
    } else {
        filter = (linear(min) << 4) | (linear(mag) << 2) | static_cast<uint32_t>(mip == 2u);
    }
    out.filter = (reduction << 7) | filter;
    const auto address_mode = [](uint32_t mode) -> uint32_t {
        return (mode >= 1u && mode <= 5u) ? mode : 3u;  // the host's clamp
    };
    out.address_u = address_mode(address[0]);
    out.address_v = address_mode(address[1]);
    out.address_w = address_mode(address[2]);
    // A NaN bias is no bias; the host's bounds are narrow.
    const float bias_limit = 15.99609375f;
    out.mip_lod_bias = (bias != bias) ? 0.0f : (std::min)((std::max)(bias, -bias_limit), bias_limit);
    out.max_anisotropy = aniso ? (std::min)((std::max)(anisotropy, 1u), 16u) : 1u;
    out.comparison_func = (reduction == 1u) ? compare : 8u;  // never
    out.border_color[0] = f(17);
    out.border_color[1] = f(18);
    out.border_color[2] = f(19);
    out.border_color[3] = f(20);
    // Without a mip filter the console clamps sampling to `min_lod`.
    out.min_lod = min_lod;
    out.max_lod = (mip == 0u) ? min_lod : (std::max)(FiniteLod(f(10), min_lod), min_lod);
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// The host's views of the console's descriptors
// ---------------------------------------------------------------------------

namespace {

// The host's placement alignment for a constant buffer, and the most a
// constant buffer view may cover (D3D12's own limits).
constexpr uint64_t kConstantBufferAlignment = 256;
constexpr uint64_t kMaxConstantBufferBytes = 65536;

// The bytes one 32-bit value takes, which is the element of a typed view.
constexpr uint64_t kTypedElementBytes = 4;

}  // namespace

Status TranslateConsoleBufferView(
    const ConsoleDescriptor& in,
    uint32_t element_stride,
    HostBufferView& out) {
    out = HostBufferView{};
    if (in.kind == ConsoleDescriptorKind::kSampler) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A sampler has no buffer view");
    }
    // The host takes a structured buffer stride as a multiple of four and
    // below the 2048-byte ceiling its own limit sets.
    if (element_stride != 0 && ((element_stride % 4u) != 0u || element_stride > 2048u)) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A buffer view stride is a multiple of four below 2048");
    }
    if (in.address == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A buffer view names an address");
    }
    out.buffer_location = in.address;
    out.size_in_bytes = in.size;
    out.structure_stride = element_stride;
    const uint64_t element_bytes = element_stride == 0 ? kTypedElementBytes : element_stride;
    // A size that is not a whole number of elements cannot be a count, so
    // the tail is dropped rather than rounded up into the title's next
    // allocation.
    uint64_t elements = in.size / element_bytes;
    constexpr uint64_t kMaxElements = 0xFFFFFFFFull;
    if (elements > kMaxElements) {
        elements = kMaxElements;
    }
    out.num_elements = static_cast<uint32_t>(elements);
    out.size_in_bytes = elements * element_bytes;
    return Status::Ok();
}

Status PlanConsoleBufferSrv(
    const ConsoleDescriptor& in,
    uint32_t element_stride,
    uint32_t first_element,
    uint64_t resource_offset,
    bool byte_offset_views_supported,
    HostBufferSrvPlan& out) {
    out = HostBufferSrvPlan{};
    // The element arithmetic is the one a buffer view already has: the stride is
    // the host's, the address is the descriptor's and the element count is the
    // size the console named divided by the element it uses. A descriptor the
    // host cannot take at all is refused here rather than at the heap.
    HostBufferView element{};
    const Status translated = TranslateConsoleBufferView(in, element_stride, element);
    if (!translated.ok()) {
        return translated;
    }
    const uint64_t element_bytes = element_stride == 0 ? kTypedElementBytes : element_stride;
    out.structure_stride = element.structure_stride;
    // A descriptor that names a resource offset the element does not divide is
    // placed at the element that starts before it, which is what the element
    // form can state; the byte-offset form keeps the descriptor's own start.
    const uint64_t aligned_offset = resource_offset - (resource_offset % element_bytes);
    out.byte_offset = static_cast<uint64_t>(first_element) * element_bytes + aligned_offset;
    out.byte_size = static_cast<uint64_t>(element.num_elements) * element_bytes;
    out.first_element = first_element + static_cast<uint32_t>(aligned_offset / element_bytes);
    out.num_elements = static_cast<uint32_t>(out.byte_size / element_bytes);
    // An adapter that creates byte-offset views is given the range in bytes,
    // which is exact whatever the stride is and however far into the buffer the
    // view starts.
    if (byte_offset_views_supported) {
        out.byte_offset_views = true;
        return Status::Ok();
    }
    // The element form holds a 32-bit element index and, therefore, a view of at
    // most 4 GiB. A range past that has no element form: it is replaced by a
    // null SRV rather than handed to a driver that removes the device for it.
    if (out.byte_offset + out.byte_size > kMaxElementBufferViewBytes ||
        out.byte_offset > static_cast<uint64_t>(0xFFFFFFFFu) * element_bytes) {
        out.sanitized = true;
        out.byte_offset = 0;
        out.byte_size = 0;
        out.first_element = 0;
        out.num_elements = 0;
    }
    return Status::Ok();
}

Status TranslateConsoleConstantBufferView(
    const ConsoleDescriptor& in,
    uint64_t resource_size,
    HostConstantBufferView& out) {
    out = HostConstantBufferView{};
    if (in.kind == ConsoleDescriptorKind::kSampler) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A sampler has no constant buffer view");
    }
    if (in.address == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A constant buffer view names an address");
    }
    // A view the host cannot place is refused here rather than left to the
    // driver, which reports it far from the title code that caused it.
    if ((in.address % kConstantBufferAlignment) != 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A constant buffer view address is 256-byte aligned");
    }
    uint64_t size = in.size;
    // The view cannot be larger than the whole resource it names: the bytes
    // past its end are not readable, so the view stops there. A resource size
    // of zero is a resource the caller did not look up, and then the size the
    // console wrote is all there is to go on.
    if (resource_size != 0 && size > resource_size) {
        size = resource_size;
        out.clamped = true;
    }
    if (size > kMaxConstantBufferBytes) {
        size = kMaxConstantBufferBytes;
        out.clamped = true;
    }
    // The host rounds the size down: a view that covers half a placement
    // reads the placements the size actually reaches.
    const uint64_t rounded = size - (size % kConstantBufferAlignment);
    if (rounded != size) {
        out.clamped = true;
    }
    out.buffer_location = in.address;
    out.size_in_bytes = static_cast<uint32_t>(rounded);
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// The clamping of the indirect arguments
// ---------------------------------------------------------------------------

Status ClampIndirectArguments(
    uint32_t kind,
    uint32_t stride,
    uint32_t count,
    uint32_t* args,
    const uint64_t* buffer_sizes,
    size_t buffer_count) {
    if (!args || count == 0) {
        return Status::Error(StatusCode::InvalidArgument, "An indirect command needs arguments");
    }
    if (stride == 0 || (stride % 4u) != 0u) {
        return Status::Error(StatusCode::InvalidArgument, "An argument record has a size");
    }
    // The counts the console's arguments hold: the vertex count, the index
    // count, the instance count and the dispatch's three groups.
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t* record = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(args) +
                                                        static_cast<size_t>(i) * stride);
        if (kind == 0u) {
            // A draw: the vertex count (or the index count) and the
            // instance count.
            uint32_t* vertex = record;
            uint32_t* instance = record + 1;
            // The vertex buffer's size in vertices bounds the vertex count.
            if (buffer_count > 0 && buffer_sizes[0] > 0) {
                // The stride of the vertices is not known here; the count is
                // bounded by the buffer's bytes, which is the most the
                // hardware could read.
                if (*vertex > buffer_sizes[0] / 4u) {
                    *vertex = static_cast<uint32_t>(buffer_sizes[0] / 4u);
                }
            }
            if (*instance > 0xFFFFFFFFu) {
                *instance = 0xFFFFFFFFu;
            }
        } else {
            // A dispatch: the three groups.  The host's limits are 65535
            // groups in each dimension.
            for (uint32_t k = 0; k < 3u; ++k) {
                uint32_t* group = record + k;
                if (*group > 65535u) {
                    *group = 65535u;
                }
            }
        }
    }
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// The clamping of the indirect arguments the GPU writes
// ---------------------------------------------------------------------------

namespace {

// The bytes one argument of a signature takes at its place in the record,
// before the variable-width `kConstant` argument is counted. Zero is a kind the
// signature cannot name, which `PlanIndirectClamp` refuses.
uint32_t FixedArgumentBytes(IndirectArgument type) {
    switch (type) {
        case IndirectArgument::kDraw: return 16u;
        case IndirectArgument::kDrawIndexed: return 20u;
        case IndirectArgument::kDispatch: return 12u;
        case IndirectArgument::kDispatchMesh: return 12u;
        case IndirectArgument::kVertexBufferView: return 16u;
        case IndirectArgument::kIndexBufferView: return 4u;
        case IndirectArgument::kConstantBufferView: return 8u;
        case IndirectArgument::kShaderResourceView: return 8u;
        case IndirectArgument::kUnorderedAccessView: return 8u;
        case IndirectArgument::kConstant: return 0u;
    }
    return 0u;
}

}  // namespace

Status PlanIndirectClamp(
    uint32_t kind,
    uint32_t stride,
    uint32_t commands,
    const IndirectArgumentDesc* descs,
    size_t desc_count,
    const IndirectClampLimits& limits,
    IndirectClampPlan& out) {
    out = IndirectClampPlan{};
    if (kind > 2u) {
        return Status::Error(StatusCode::InvalidArgument,
                             "An indirect command is a draw, a dispatch or a mesh dispatch");
    }
    if (stride == 0 || (stride % 4u) != 0u) {
        return Status::Error(StatusCode::InvalidArgument,
                             "An argument record is a whole number of dwords");
    }
    if (commands == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A clamping pass needs at least one command");
    }
    if (!descs || desc_count == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A command signature names its arguments");
    }
    // The bytes the record set occupies. The product is taken in 64 bits so a
    // count near the top of the range cannot wrap it, and the caller compares it
    // with the buffer it named.
    const uint64_t argument_bytes = static_cast<uint64_t>(stride) * static_cast<uint64_t>(commands);
    if (argument_bytes / stride != commands) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The argument records do not fit a 64-bit size");
    }

    IndirectClampPlan plan;
    plan.kind = kind;
    plan.stride = stride;
    plan.commands = commands;
    plan.argument_bytes = argument_bytes;

    // The walk over the signature's arguments, in the signature's own order, so
    // every count sits where the title put it and nothing else is touched.
    uint64_t cursor = 0;
    bool saw_command = false;
    for (size_t i = 0; i < desc_count; ++i) {
        const IndirectArgumentDesc& desc = descs[i];
        uint64_t bytes = 0;
        if (desc.type == IndirectArgument::kConstant) {
            if (desc.constant_dwords == 0) {
                return Status::Error(StatusCode::InvalidArgument,
                                     "A constant argument carries at least one dword");
            }
            bytes = static_cast<uint64_t>(desc.constant_dwords) * 4ull;
        } else {
            bytes = FixedArgumentBytes(desc.type);
            if (bytes == 0) {
                return Status::Error(StatusCode::InvalidArgument,
                                     "A command signature names a known argument kind");
            }
        }
        if (cursor + bytes > stride) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "A signature's arguments run past the stride of its record");
        }
        const uint32_t at = static_cast<uint32_t>(cursor / 4ull);

        // The words of this argument that are counts, and what each of those is
        // held to. A bound of zero is no bound, so the word is left alone.
        const auto add_site = [&](uint32_t offset_dwords, uint32_t limit) -> Status {
            if (limit == 0) {
                // No bound: the word is one the title's shader owns entirely.
                return Status::Ok();
            }
            if (plan.site_count >= kIndirectClampSiteCount) {
                return Status::Error(
                    StatusCode::InvalidArgument,
                    "A record holds more clamped words than one pass serves");
            }
            plan.sites[plan.site_count].offset_dwords = offset_dwords;
            plan.sites[plan.site_count].limit = limit;
            ++plan.site_count;
            return Status::Ok();
        };
        switch (desc.type) {
            case IndirectArgument::kDraw:
                if (kind != 0u) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "A draw record stands in a dispatch signature");
                }
                saw_command = true;
                if (auto st = add_site(at + 0u, limits.max_vertex_count); !st.ok()) return st;
                if (auto st = add_site(at + 1u, limits.max_instance_count); !st.ok()) return st;
                break;
            case IndirectArgument::kDrawIndexed:
                if (kind != 0u) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "An indexed draw stands in a dispatch signature");
                }
                saw_command = true;
                if (auto st = add_site(at + 0u, limits.max_index_count); !st.ok()) return st;
                if (auto st = add_site(at + 1u, limits.max_instance_count); !st.ok()) return st;
                break;
            case IndirectArgument::kDispatch:
            case IndirectArgument::kDispatchMesh:
                if (kind == 0u) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "A dispatch record stands in a draw signature");
                }
                if ((desc.type == IndirectArgument::kDispatchMesh) != (kind == 2u)) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "A mesh signature and its record disagree");
                }
                saw_command = true;
                for (uint32_t k = 0; k < 3u; ++k) {
                    if (auto st = add_site(at + k, limits.max_group_count); !st.ok()) return st;
                }
                break;
            default:
                // A buffer view, a descriptor or a block of constants: no count
                // of the record's own, so nothing here is bounded.
                break;
        }
        cursor += bytes;
    }
    if (!saw_command) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A command signature runs a draw or a dispatch");
    }
    out = plan;
    return Status::Ok();
}

Status PlanIndirectCountClamp(uint32_t max_count, IndirectCountClampPlan& out) {
    out = IndirectCountClampPlan{};
    if (max_count == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A call that may run no command needs no count clamp");
    }
    out.limit = max_count;
    out.clamps = true;
    return Status::Ok();
}

IndirectClampDispatches PlanIndirectClampDispatches(uint32_t records) {
    IndirectClampDispatches plan{};
    if (records == 0) return plan;
    constexpr uint64_t kGroup = kIndirectClampThreadsPerGroup;
    constexpr uint64_t kLimit = kIndirectClampMaxGroups;
    const uint64_t groups = (static_cast<uint64_t>(records) + kGroup - 1ull) / kGroup;
    plan.dispatches = static_cast<uint32_t>((groups + kLimit - 1ull) / kLimit);
    plan.thread_groups = static_cast<uint32_t>((std::min)(groups, kLimit));
    plan.records_per_dispatch = plan.thread_groups * kIndirectClampThreadsPerGroup;
    return plan;
}

// ---------------------------------------------------------------------------
// The memory layer's changes, turned into shadows
// ---------------------------------------------------------------------------

namespace {

// The part of a physical region's dirty range that one of its views covers.
bool OverlapOfView(const uint64_t view_gpu_va, const uint64_t view_phys_offset,
                   const uint64_t view_size, const uint64_t dirty_offset, const uint64_t dirty_size,
                   uint64_t& out_gpu_va, uint64_t& out_offset, uint64_t& out_size) {
    if (dirty_size == 0 || view_size == 0) {
        return false;
    }
    const uint64_t view_end = view_phys_offset + view_size;
    const uint64_t dirty_end = dirty_offset + dirty_size;
    const uint64_t start = std::max(dirty_offset, view_phys_offset);
    const uint64_t end = std::min(dirty_end, view_end);
    if (start >= end) {
        return false;
    }
    out_gpu_va = view_gpu_va;
    out_offset = start - view_phys_offset;
    out_size = end - start;
    return true;
}

}  // namespace

XMemShadowSync::XMemShadowSync(ShadowBuffers& shadows) : shadows_(shadows) {}

XMemShadowSync::~XMemShadowSync() {
    Detach();
}

Status XMemShadowSync::Attach(UnifiedMemoryManager& memory) {
    if (memory_ && memory_ != &memory) {
        Detach();
    }
    memory_ = &memory;
    memory.SetChangeSink([this](const XMemChange& change) { OnChange(change); });
    return Status::Ok();
}

void XMemShadowSync::Detach() {
    if (memory_) {
        memory_->SetChangeSink(XMemChangeSink());
        memory_ = nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    views_.clear();
}

bool XMemShadowSync::attached() const {
    return memory_ != nullptr;
}

Status XMemShadowSync::Acquire(uint64_t guest_va, uint64_t size) {
    return shadows_.Acquire(guest_va, size, nullptr);
}

Status XMemShadowSync::TakeDirtyRanges(uint64_t guest_va, std::vector<DirtyRange>& out) {
    return shadows_.TakeDirtyRanges(guest_va, out);
}

XMemShadowSync::Stats XMemShadowSync::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void XMemShadowSync::OnChange(const XMemChange& change) {
    switch (change.kind) {
        case XMemChangeKind::Allocate: {
            if (change.gpu_va != 0 && change.size != 0) {
                (void)shadows_.Acquire(change.gpu_va, change.size, nullptr);
            }
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.allocations;
            return;
        }
        case XMemChangeKind::Free: {
            const bool had_shadow = change.gpu_va != 0;
            if (had_shadow) {
                shadows_.Forget(change.gpu_va);
            }
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.frees;
            if (had_shadow) {
                ++stats_.shadows_dropped;
            }
            return;
        }
        case XMemChangeKind::Map: {
            if (change.gpu_va != 0 && change.size != 0) {
                (void)shadows_.Acquire(change.gpu_va, change.size, nullptr);
            }
            std::lock_guard<std::mutex> lock(mutex_);
            views_[change.phys_id].push_back(View{change.gpu_va, change.phys_offset, change.size});
            ++stats_.mappings;
            return;
        }
        case XMemChangeKind::Unmap: {
            if (change.gpu_va != 0) {
                shadows_.Forget(change.gpu_va);
            }
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = views_.find(change.phys_id);
            if (it != views_.end()) {
                auto& list = it->second;
                list.erase(std::remove_if(list.begin(), list.end(),
                                          [&](const View& view) { return view.gpu_va == change.gpu_va; }),
                           list.end());
                if (list.empty()) {
                    views_.erase(it);
                }
            }
            ++stats_.unmappings;
            ++stats_.shadows_dropped;
            return;
        }
        case XMemChangeKind::Dirty: {
            if (!change.dirty || change.dirty->empty()) {
                return;
            }
            uint64_t bytes = 0;
            if (change.gpu_va != 0) {
                // A block the host allocated: its own address is the shadow's.
                for (const XMemByteRange& range : *change.dirty) {
                    if (shadows_.MarkDirty(change.gpu_va, range.offset, range.size).ok()) {
                        bytes += range.size;
                    }
                }
            } else {
                // A physical region: every view of it covers its own slice of
                // the dirty frame, and each gets the part of the range it
                // covers.
                std::vector<View> views;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    auto it = views_.find(change.phys_id);
                    if (it != views_.end()) {
                        views = it->second;
                    }
                }
                for (const View& view : views) {
                    for (const XMemByteRange& range : *change.dirty) {
                        uint64_t gpu_va = 0;
                        uint64_t offset = 0;
                        uint64_t size = 0;
                        if (!OverlapOfView(view.gpu_va, view.phys_offset, view.size, range.offset,
                                           range.size, gpu_va, offset, size)) {
                            continue;
                        }
                        if (shadows_.MarkDirty(gpu_va, offset, size).ok()) {
                            bytes += size;
                        }
                    }
                }
            }
            if (bytes == 0) {
                return;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.dirty_changes;
            stats_.dirty_bytes += bytes;
            return;
        }
        case XMemChangeKind::Count:
            return;
    }
}

// ---------------------------------------------------------------------------
// The GPU-side diffing of a shadow's pages
// ---------------------------------------------------------------------------

Status PlanDirtyDiff(
    uint64_t bytes,
    uint64_t page_bytes,
    uint64_t min_gpu_bytes,
    uint64_t max_report_pages,
    DirtyDiffPlan& out) {
    out = DirtyDiffPlan{};
    if (page_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A diff pass compares whole pages");
    }
    if (page_bytes > (std::numeric_limits<uint32_t>::max)() / 4u) {
        // A page is one dword per four bytes in the program's own arithmetic, so
        // a page past this cannot be walked by one thread of the pass.
        return Status::Error(StatusCode::InvalidArgument, "A page is too large to compare");
    }
    out.page_bytes = page_bytes;
    if (bytes == 0) {
        // Nothing to compare is not an error: a buffer of no bytes has no dirty
        // page, and the caller's walk over it finds nothing either.
        return Status::Ok();
    }
    out.pages = (bytes + page_bytes - 1) / page_bytes;
    out.tail_bytes = bytes - (out.pages - 1) * page_bytes;
    out.pages_per_group = kDirtyDiffThreadsPerGroup;
    out.groups = static_cast<uint32_t>((out.pages + out.pages_per_group - 1) / out.pages_per_group);
    // A dispatch runs one group per page group, so a buffer with more of them than
    // one dispatch may ask for is covered by several dispatches, the second
    // starting where the first stopped.
    out.dispatches = (out.groups + kDirtyDiffMaxGroups - 1) / kDirtyDiffMaxGroups;
    // Both copies are read once, and the report is one dword of count and one
    // dword per page.
    out.compare_bytes = bytes * 2;
    out.report_bytes = static_cast<uint64_t>(out.pages) * 4u + 4u;
    const bool fits = out.pages <= max_report_pages;
    out.use_gpu = fits && out.compare_bytes >= min_gpu_bytes;
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// The automatic writeback of what a shader wrote
// ---------------------------------------------------------------------------

void UavWriteTracker::NoteBinding(uint64_t guest_va,
                                 uint64_t offset,
                                 uint64_t size,
                                 bool range_known) {
    if (guest_va == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Entry& entry = entries_[guest_va];
    ++stats_.bindings;
    if (!range_known) {
        // A binding that names no range says only that the resource may have been
        // written anywhere, and that outranks every range known so far.
        entry.range_known = false;
        return;
    }
    // A range of zero bytes is the rest of the resource, which the binding does
    // not size: the resource's own size is what bounds it, so the range is left
    // unknown and the writeback copies the whole resource.
    if (size == 0) {
        entry.range_known = false;
        return;
    }
    ++stats_.ranged_bindings;
    entry.ranges.push_back(DirtyRange{offset, size});
}

void UavWriteTracker::NoteBinding(uint64_t guest_va) {
    // A root descriptor names an address and no size, so what it covers is the
    // rest of the resource: the whole of it comes back.
    NoteBinding(guest_va, 0, 0, false);
}

void UavWriteTracker::NoteRanges(uint64_t guest_va, const std::vector<DirtyRange>& ranges) {
    if (guest_va == 0 || ranges.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Entry& entry = entries_[guest_va];
    ++stats_.ranged_bindings;
    entry.ranges.insert(entry.ranges.end(), ranges.begin(), ranges.end());
}

WritebackPlan UavWriteTracker::PlanWriteback(uint64_t guest_va,
                                            uint64_t resource_size,
                                            uint64_t coalesce_bytes,
                                            size_t max_ranges) {
    WritebackPlan plan;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(guest_va);
    if (it == entries_.end() || resource_size == 0) {
        // Nothing was bound where a shader may write this resource, so the CPU's
        // copy holds everything the GPU was given: the writeback is elided.
        plan.decision = WritebackDecision::kElidedGpuOnly;
        ++stats_.elided_gpu_only;
        stats_.elided_bytes += resource_size;
        return plan;
    }
    const Entry& entry = it->second;
    if (!entry.range_known) {
        plan.decision = WritebackDecision::kFullResource;
        plan.ranges.push_back(ShadowUploadRange{0, resource_size});
        plan.bytes = resource_size;
        ++stats_.full_writebacks;
        stats_.full_bytes += resource_size;
        return plan;
    }
    if (entry.ranges.empty()) {
        // Bound, but every binding named a range of no bytes: nothing the CPU is
        // missing.
        plan.decision = WritebackDecision::kElidedGpuOnly;
        ++stats_.elided_gpu_only;
        stats_.elided_bytes += resource_size;
        return plan;
    }
    std::vector<ShadowUploadRange> ranges;
    CoalesceDirtyRanges(resource_size, entry.ranges, coalesce_bytes, ranges);
    if (max_ranges != 0 && ranges.size() > max_ranges) {
        // The same rule the upload plan is held to: widen the copy rather than
        // leave a byte out of it.
        uint64_t gap = coalesce_bytes;
        while (ranges.size() > max_ranges) {
            const uint64_t wider =
                gap == 0 ? 1 : (gap > resource_size / 2 ? resource_size : gap * 2);
            CoalesceDirtyRanges(resource_size, entry.ranges, wider, ranges);
            if (wider == gap || wider >= resource_size) {
                break;
            }
            gap = wider;
        }
    }
    if (ranges.empty()) {
        plan.decision = WritebackDecision::kElidedGpuOnly;
        ++stats_.elided_gpu_only;
        stats_.elided_bytes += resource_size;
        return plan;
    }
    plan.decision = WritebackDecision::kTrackedRanges;
    plan.ranges = std::move(ranges);
    for (const ShadowUploadRange& range : plan.ranges) {
        plan.bytes += range.size;
    }
    ++stats_.tracked_writebacks;
    stats_.tracked_bytes += plan.bytes;
    return plan;
}

void UavWriteTracker::Consume(uint64_t guest_va) {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.erase(guest_va);
}

void UavWriteTracker::Forget(uint64_t guest_va) {
    Consume(guest_va);
}

void UavWriteTracker::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

bool UavWriteTracker::bound(uint64_t guest_va) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.find(guest_va) != entries_.end();
}

UavWriteTracker::Stats UavWriteTracker::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

// ---------------------------------------------------------------------------
// The multi-pool VRAM texture allocator (stage F48)
// ---------------------------------------------------------------------------

const char* TexturePoolClassName(TexturePoolClass pool) noexcept {
    switch (pool) {
        case TexturePoolClass::kNonRenderTarget: return "non-rt";
        case TexturePoolClass::kRenderTargetDepth: return "rt-ds";
        case TexturePoolClass::kSmallTexture: return "small";
        case TexturePoolClass::Count: break;
    }
    return "small";
}

const char* TexturePoolOutcomeName(TexturePoolOutcome outcome) noexcept {
    switch (outcome) {
        case TexturePoolOutcome::Placed: return "placed";
        case TexturePoolOutcome::Invalid: return "invalid";
        case TexturePoolOutcome::OutOfMemory: return "out-of-memory";
    }
    return "invalid";
}

TexturePoolClass ClassifyTexturePool(uint64_t size,
                                     bool render_target,
                                     uint64_t small_max_texture_bytes) noexcept {
    // An RT/DS texture takes the render-target pool at any size: a small
    // resource cannot carry an RTV or a DSV on the host, so the 4 KiB placement
    // is not available to it.
    if (render_target) {
        return TexturePoolClass::kRenderTargetDepth;
    }
    if (size != 0 && small_max_texture_bytes != 0 && size <= small_max_texture_bytes) {
        return TexturePoolClass::kSmallTexture;
    }
    return TexturePoolClass::kNonRenderTarget;
}

blackwall::VramBudgetClass TexturePoolBudgetClassOf(TexturePoolClass pool) noexcept {
    // A small texture is opportunistic cache, a sampled texture is placeable, and
    // an RT/DS texture is what the frame is drawing with. None of the three is
    // required: the caller owns the required class for the resources a frame
    // cannot draw without.
    switch (pool) {
        case TexturePoolClass::kSmallTexture: return blackwall::VramBudgetClass::kCache;
        case TexturePoolClass::kNonRenderTarget: return blackwall::VramBudgetClass::kPlaceable;
        case TexturePoolClass::kRenderTargetDepth: return blackwall::VramBudgetClass::kTitleDemand;
        case TexturePoolClass::Count: break;
    }
    return blackwall::VramBudgetClass::kCache;
}

TexturePoolAllocator::TexturePoolAllocator(TexturePoolConfig config) : config_(config) {}

size_t TexturePoolAllocator::PoolIndex(TexturePoolClass pool) noexcept {
    const size_t index = static_cast<size_t>(pool);
    return index < static_cast<size_t>(TexturePoolClass::Count) ? index : 0u;
}

uint64_t TexturePoolAllocator::AlignmentOf(TexturePoolClass pool) const noexcept {
    switch (pool) {
        case TexturePoolClass::kRenderTargetDepth: return config_.rt_alignment;
        case TexturePoolClass::kSmallTexture: return config_.small_alignment;
        case TexturePoolClass::kNonRenderTarget:
        case TexturePoolClass::Count: break;
    }
    return config_.non_rt_alignment;
}

uint64_t TexturePoolAllocator::BlockBytesOf(TexturePoolClass pool) const noexcept {
    switch (pool) {
        case TexturePoolClass::kRenderTargetDepth: return config_.rt_block_bytes;
        case TexturePoolClass::kSmallTexture: return config_.small_block_bytes;
        case TexturePoolClass::kNonRenderTarget:
        case TexturePoolClass::Count: break;
    }
    return config_.non_rt_block_bytes;
}

namespace {

uint64_t AlignUp(uint64_t value, uint64_t alignment) {
    if (alignment <= 1) {
        return value;
    }
    const uint64_t mask = alignment - 1;
    return (value + mask) & ~mask;
}

}  // namespace

bool TexturePoolAllocator::PlaceInBlock(Block& block,
                                        uint64_t reserved,
                                        uint64_t alignment,
                                        uint64_t& out_offset) {
    // First fit: the lowest aligned offset at which the whole request fits in one
    // free extent. The extents are ascending, so the first one that fits is the
    // lowest offset.
    for (auto it = block.free.begin(); it != block.free.end(); ++it) {
        const uint64_t start = AlignUp(it->offset, alignment);
        if (start < it->offset) {
            continue;
        }
        const uint64_t end_of_extent = it->offset + it->size;
        if (start > end_of_extent || reserved > end_of_extent - start) {
            continue;
        }
        const uint64_t tail_offset = start + reserved;
        if (start > it->offset) {
            // Keep the bytes before the aligned start as free.
            it->size = start - it->offset;
            Extent tail;
            tail.offset = tail_offset;
            tail.size = end_of_extent - tail_offset;
            auto insert_at = it + 1;
            if (tail.size != 0) {
                block.free.insert(insert_at, tail);
            }
        } else if (tail_offset < end_of_extent) {
            it->offset = tail_offset;
            it->size = end_of_extent - tail_offset;
        } else {
            block.free.erase(it);
        }
        out_offset = start;
        return true;
    }
    return false;
}

void TexturePoolAllocator::ReturnExtent(Block& block, uint64_t offset, uint64_t size) {
    if (size == 0) {
        return;
    }
    // Insert in ascending order, then coalesce with the neighbours so the next
    // placement sees one extent and not two abutting ones.
    auto it = block.free.begin();
    while (it != block.free.end() && it->offset < offset) {
        ++it;
    }
    Extent extent;
    extent.offset = offset;
    extent.size = size;
    it = block.free.insert(it, extent);

    if (it != block.free.begin()) {
        auto previous = it - 1;
        if (previous->offset + previous->size == it->offset) {
            previous->size += it->size;
            it = block.free.erase(it);
            it = previous;
        }
    }
    auto next = it + 1;
    if (next != block.free.end() && it->offset + it->size == next->offset) {
        it->size += next->size;
        block.free.erase(next);
    }
}

TexturePoolOutcome TexturePoolAllocator::Allocate(const TexturePoolRequest& request,
                                                  TexturePoolAllocation& out) {
    out = TexturePoolAllocation{};
    if (request.size == 0) {
        ++stats_.refused_invalid;
        return TexturePoolOutcome::Invalid;
    }

    const TexturePoolClass pool_class =
        ClassifyTexturePool(request.size, request.render_target, config_.small_max_texture_bytes);
    const uint64_t alignment = AlignmentOf(pool_class);
    const uint64_t block_bytes = BlockBytesOf(pool_class);
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        // A placement alignment that is not a power of two cannot be met.
        ++stats_.refused_invalid;
        return TexturePoolOutcome::Invalid;
    }
    const uint64_t reserved = AlignUp(request.size, alignment);
    if (reserved == 0 || reserved > block_bytes) {
        // A texture larger than a fixed block has no block to sit in.
        ++stats_.refused_invalid;
        return TexturePoolOutcome::Invalid;
    }

    Pool& pool = pools_[PoolIndex(pool_class)];

    uint64_t offset = 0;
    for (Block& block : pool.blocks) {
        if (PlaceInBlock(block, reserved, alignment, offset)) {
            Live live;
            live.id = request.id;
            live.pool = pool_class;
            live.block = static_cast<uint32_t>(&block - pool.blocks.data());
            live.offset = offset;
            live.size = reserved;
            live_.push_back(live);

            pool.used_bytes += reserved;
            if (pool.used_bytes > pool.peak_used_bytes) {
                pool.peak_used_bytes = pool.used_bytes;
            }
            pool.padding_bytes += reserved - request.size;
            ++stats_.allocations;

            out.id = request.id;
            out.pool = pool_class;
            out.block = live.block;
            out.offset = offset;
            out.size = reserved;
            out.alignment = alignment;
            out.block_bytes = block_bytes;
            out.padding_bytes = reserved - request.size;
            return TexturePoolOutcome::Placed;
        }
    }

    if (config_.max_blocks_per_pool != 0 && pool.blocks.size() >= config_.max_blocks_per_pool) {
        ++stats_.refused_ceiling;
        return TexturePoolOutcome::OutOfMemory;
    }

    Block fresh;
    fresh.bytes = block_bytes;
    Extent whole;
    whole.offset = 0;
    whole.size = block_bytes;
    fresh.free.push_back(whole);
    pool.blocks.push_back(std::move(fresh));

    if (!PlaceInBlock(pool.blocks.back(), reserved, alignment, offset)) {
        // A resource that fits an empty block always places at offset zero, so
        // reaching here is a defect in the bound above.
        pool.blocks.pop_back();
        ++stats_.refused_invalid;
        return TexturePoolOutcome::Invalid;
    }
    ++stats_.blocks_opened;

    Live live;
    live.id = request.id;
    live.pool = pool_class;
    live.block = static_cast<uint32_t>(pool.blocks.size() - 1);
    live.offset = offset;
    live.size = reserved;
    live_.push_back(live);

    pool.used_bytes += reserved;
    if (pool.used_bytes > pool.peak_used_bytes) {
        pool.peak_used_bytes = pool.used_bytes;
    }
    pool.padding_bytes += reserved - request.size;
    ++stats_.allocations;

    out.id = request.id;
    out.pool = pool_class;
    out.block = live.block;
    out.offset = offset;
    out.size = reserved;
    out.alignment = alignment;
    out.block_bytes = block_bytes;
    out.padding_bytes = reserved - request.size;
    return TexturePoolOutcome::Placed;
}

bool TexturePoolAllocator::Free(uint64_t id) {
    for (auto it = live_.begin(); it != live_.end(); ++it) {
        if (it->id != id) {
            continue;
        }
        Pool& pool = pools_[PoolIndex(it->pool)];
        if (static_cast<size_t>(it->block) < pool.blocks.size()) {
            Block& block = pool.blocks[static_cast<size_t>(it->block)];
            ReturnExtent(block, it->offset, it->size);
            if (it->size <= pool.used_bytes) {
                pool.used_bytes -= it->size;
            } else {
                pool.used_bytes = 0;
            }
        }
        live_.erase(it);
        ++stats_.frees;
        return true;
    }
    return false;
}

void TexturePoolAllocator::Reset() {
    for (Pool& pool : pools_) {
        pool = Pool{};
    }
    live_.clear();
}

bool TexturePoolAllocator::Contains(uint64_t id) const {
    for (const Live& live : live_) {
        if (live.id == id) {
            return true;
        }
    }
    return false;
}

size_t TexturePoolAllocator::AllocationCount() const { return live_.size(); }

TexturePoolAllocator::PoolUsage TexturePoolAllocator::Usage(TexturePoolClass pool) const {
    PoolUsage usage;
    const Pool& state = pools_[PoolIndex(pool)];
    usage.blocks = static_cast<uint32_t>(state.blocks.size());
    usage.block_bytes = 0;
    for (const Block& block : state.blocks) {
        usage.block_bytes += block.bytes;
    }
    usage.used_bytes = state.used_bytes;
    usage.peak_used_bytes = state.peak_used_bytes;
    usage.padding_bytes = state.padding_bytes;
    return usage;
}

uint64_t TexturePoolAllocator::UsedBytes() const {
    uint64_t used = 0;
    for (const Pool& pool : pools_) {
        used += pool.used_bytes;
    }
    return used;
}

uint64_t TexturePoolAllocator::BlockBytes() const {
    uint64_t bytes = 0;
    for (const Pool& pool : pools_) {
        for (const Block& block : pool.blocks) {
            bytes += block.bytes;
        }
    }
    return bytes;
}

TexturePoolAllocator::Stats TexturePoolAllocator::GetStats() const { return stats_; }

}  // namespace blackwall::gpu
