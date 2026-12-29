// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/coherence.h"

#include "blackwall/core/memory_hotspots.h"
#include "blackwall/gpu/xg_layout.h"
#include "blackwall/kernel/xmemory.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#endif

// The bidirectional UAV diff runs its inner loop over AVX2 when the host has
// it. MSVC exposes the intrinsics without `/arch:AVX2`, which is what makes the
// runtime check below the only thing that decides; the other compilers are
// taken at their word, so a build that did not ask for AVX2 uses the scalar
// walk.
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#  define BLACKWALL_AVX2_INTRINSICS 1
#  include <immintrin.h>
#  include <intrin.h>
#elif (defined(__x86_64__) || defined(__i386__)) && defined(__AVX2__)
#  define BLACKWALL_AVX2_INTRINSICS 1
#  include <immintrin.h>
#endif

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace blackwall::gpu {
namespace {

constexpr size_t kPageSize = 4096;

#if defined(_WIN32)
// The host's `MEM_WRITE_WATCH`: the pages of the region are watched, and
// the writes of a thread that goes through them are told.
constexpr DWORD kMemWriteWatch = 0x00200000;
constexpr DWORD kMemReserve = 0x00002000;
constexpr DWORD kMemCommit = 0x00001000;
constexpr DWORD kWriteWatchFlagReset = 0x01;
#endif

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
    void* memory = nullptr;
    {
        MemoryStallTimer timer(MemoryStallKind::Map);
        memory = VirtualAlloc(nullptr, size, kMemReserve | kMemCommit | kMemWriteWatch,
                              PAGE_READWRITE);
    }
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
    // Reading the watch resets it: the writes after this call are the ones
    // the next one reports.
    return ReadRanges(true, out);
}

Status WriteWatch::PeekDirtyRanges(std::vector<DirtyRange>& out) {
    // The same answer without the reset: the caller that only asks whether
    // anything is pending keeps the writes for the next real take (F71).
    return ReadRanges(false, out);
}

Status WriteWatch::ReadRanges(bool reset, std::vector<DirtyRange>& out) {
    out.clear();
#if defined(_WIN32)
    if (!base_ || size_ == 0) {
        return Status::Error(StatusCode::NotFound, "There is no watched memory");
    }
    const size_t pages = (size_ + kPageSize - 1) / kPageSize;
    // Issue #1018: reuse the page array and the coalescing buffer across reads
    // instead of allocating both on every take or peek.
    std::vector<void*>& addresses = read_addresses_;
    addresses.assign(pages, nullptr);
    ULONG_PTR count = static_cast<ULONG_PTR>(pages);
    DWORD granularity = 0;
    // With the reset the watch is rearmed by the same read, which is what
    // makes the take race-free: a write that lands while the caller copies is
    // already owned by the next take. Without it the caller only asks what is
    // pending, and the writes stay for the take.
    const ULONG flags = reset ? WRITE_WATCH_FLAG_RESET : 0u;
    UINT watch_result = 0;
    {
        MemoryStallTimer timer(MemoryStallKind::WriteWatch);
        watch_result = GetWriteWatch(flags, base_, size_, addresses.data(), &count,
                                     &granularity);
    }
    if (watch_result != 0) {
        return Status::Error(StatusCode::InvalidArgument, "The watch could not be read");
    }
    if (count == 0) {
        return Status::Ok();
    }
    // Issue #425: the host's MEM_WRITE_WATCH answer is the dirty-page volume
    // of this region since the last reset. A peek leaves the watch armed, so
    // it is not recorded twice.
    if (reset) {
        MemoryHotspotProfiler::Instance().RecordDirtyPages(
            reinterpret_cast<uintptr_t>(base_), static_cast<uint64_t>(count),
            static_cast<uint64_t>(count) * kPageSize);
    }
    // The pages are the units the host reports; a range of the region is
    // the pages that were written, joined where they follow each other.
    uint64_t first = 0;
    uint64_t last = 0;
    bool open = false;
    // F55: 8 MiB gap coalescing (ask_ahead) for GetWriteWatch dirty-page queries.
    // Merge adjacent dirty-page watch ranges within an 8 MiB gap into single ranges.
    constexpr uint64_t kAskAheadGap = 8ull * 1024ull * 1024ull;
    for (ULONG i = 0; i < count; ++i) {
        const auto* address = static_cast<const uint8_t*>(addresses[i]);
        const uint64_t offset = static_cast<uint64_t>(address - static_cast<const uint8_t*>(base_));
        if (open && offset == last) {
            last = offset + granularity;
            continue;
        }
        if (open && offset <= last + kAskAheadGap) {
            // Gap is within 8 MiB: merge into current range.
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
    // F55: Final coalescing pass to merge any remaining adjacent ranges within 8 MiB.
    if (out.size() > 1) {
        coalesced_scratch_.clear();
        coalesced_scratch_.reserve(out.size());
        coalesced_scratch_.push_back(out[0]);
        for (size_t i = 1; i < out.size(); ++i) {
            DirtyRange& last_range = coalesced_scratch_.back();
            const DirtyRange& curr = out[i];
            if (curr.offset <= last_range.offset + last_range.size + kAskAheadGap) {
                last_range.size = curr.offset + curr.size - last_range.offset;
            } else {
                coalesced_scratch_.push_back(curr);
            }
        }
        out.assign(coalesced_scratch_.begin(), coalesced_scratch_.end());
    }
    return Status::Ok();
#else
    (void)reset;
    (void)out;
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
    // The caller holds the entry's shard mutex: the watch strips the address
    // space into 64 MiB shards (F80), and an entry lives in the one its own
    // address names.
    for (auto& entry : entries_[WriteWatchShardOf(guest_va)]) {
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
    const size_t shard = WriteWatchShardOf(guest_va);
    TimedMutexLock lock(mutex_[shard], MemoryStallKind::LockWait);
    if (Entry* existing = Find(guest_va)) {
        if (out_handle) {
            *out_handle = existing->handle;
        }
        return Status::Ok();
    }
    auto entry = std::make_unique<Entry>();
    entry->guest_va = guest_va;
    entry->size = size;
    entry->handle = next_handle_.fetch_add(1, std::memory_order_relaxed);
    entry->journal = std::make_unique<ShardedWriteWatchJournal>(size);
    entry->watch = std::make_unique<WriteWatch>();
    auto st = entry->watch->Allocate(static_cast<size_t>(size));
    if (!st.ok()) {
        return st;
    }
    Entry* raw = entry.get();
    entries_[shard].push_back(std::move(entry));
    if (out_handle) {
        *out_handle = raw->handle;
    }
    return Status::Ok();
}

Status ShadowBuffers::TakeDirtyRanges(uint64_t guest_va, std::vector<DirtyRange>& out) {
    out.clear();
    const size_t shard = WriteWatchShardOf(guest_va);
    TimedMutexLock lock(mutex_[shard], MemoryStallKind::LockWait);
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
    // uploaded, joined where they follow each other. The marked half comes
    // from the F80 journal, striped and counted per super-chunk.
    std::vector<DirtyRange> marked;
    auto journal_st = entry->journal->Take(marked);
    if (!journal_st.ok()) {
        return journal_st;
    }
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
    uint64_t upload_bytes = 0;
    for (const DirtyRange& range : out) {
        upload_bytes += range.size;
    }
    if (upload_bytes != 0) {
        MemoryHotspotProfiler::Instance().RecordUploadBytes(upload_bytes);
    }
    return Status::Ok();
}

Status ShadowBuffers::MarkDirty(uint64_t guest_va, uint64_t offset, uint64_t size) {
    const size_t shard = WriteWatchShardOf(guest_va);
    TimedMutexLock lock(mutex_[shard], MemoryStallKind::LockWait);
    Entry* entry = Find(guest_va);
    if (!entry) {
        return Status::Error(StatusCode::NotFound, "There is no shadow of that memory");
    }
    if (size == 0 || offset >= entry->size) {
        // A range that names no byte of the shadow is not a write to it.
        return Status::Ok();
    }
    const uint64_t bytes = std::min<uint64_t>(size, entry->size - offset);
    return entry->journal->Mark(offset, bytes);
}

Status ShadowBuffers::ReadBack(uint64_t guest_va, uint64_t offset, uint64_t size, void* dst) {
    const size_t shard = WriteWatchShardOf(guest_va);
    TimedMutexLock lock(mutex_[shard], MemoryStallKind::LockWait);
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
    MemoryHotspotProfiler::Instance().RecordReadbackBytes(size);
    return Status::Ok();
}

void ShadowBuffers::Forget(uint64_t guest_va) {
    auto& entries = entries_[WriteWatchShardOf(guest_va)];
    std::lock_guard<std::mutex> lock(mutex_[WriteWatchShardOf(guest_va)]);
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&](const std::unique_ptr<Entry>& entry) {
                                     return entry->guest_va == guest_va;
                                 }),
                  entries.end());
}

void ShadowBuffers::Clear() {
    for (size_t shard = 0; shard < kWatchShardCount; ++shard) {
        std::lock_guard<std::mutex> lock(mutex_[shard]);
        entries_[shard].clear();
    }
}

size_t ShadowBuffers::Count() const {
    size_t count = 0;
    for (size_t shard = 0; shard < kWatchShardCount; ++shard) {
        std::lock_guard<std::mutex> lock(mutex_[shard]);
        count += entries_[shard].size();
    }
    return count;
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
// The opt-in shared-memory spill guard (issue #754)
// ---------------------------------------------------------------------------

namespace {

uint64_t SpillGuardEffectiveTrigger(const SharedMemorySpillGuardConfig& config) noexcept {
    if (config.card_budget_bytes == 0) {
        return 0;
    }
    if (config.hold_trigger_bytes == 0 ||
        config.hold_trigger_bytes > config.card_budget_bytes) {
        return config.card_budget_bytes;
    }
    return config.hold_trigger_bytes;
}

uint64_t SpillGuardEffectiveRelease(const SharedMemorySpillGuardConfig& config) noexcept {
    const uint64_t trigger = SpillGuardEffectiveTrigger(config);
    if (trigger == 0) {
        return 0;
    }
    if (config.release_mark_bytes == 0) {
        const uint64_t scaled =
            (trigger / 1000ull) * kSharedMemorySpillReleasePermille +
            ((trigger % 1000ull) * kSharedMemorySpillReleasePermille) / 1000ull;
        return std::min(trigger, std::max<uint64_t>(1, scaled));
    }
    return std::min(config.release_mark_bytes, trigger);
}

}  // namespace

const char* SharedMemorySpillDecisionName(SharedMemorySpillDecision decision) noexcept {
    switch (decision) {
        case SharedMemorySpillDecision::kAllow: return "allow";
        case SharedMemorySpillDecision::kHold: return "hold";
        case SharedMemorySpillDecision::kRefuse: return "refuse";
    }
    return "refuse";
}

bool SharedMemorySpillGuardSwitchIsOn(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

SharedMemorySpillGuard::SharedMemorySpillGuard(SharedMemorySpillGuardConfig config)
    : config_(config) {}

void SharedMemorySpillGuard::Configure(const SharedMemorySpillGuardConfig& config) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config;
    if (!config_.enabled) {
        holding_ = false;
        held_bytes_ = 0;
        return;
    }
    (void)MaybeReleaseLocked();
}

SharedMemorySpillGuardConfig SharedMemorySpillGuard::GetConfig() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

bool SharedMemorySpillGuard::MaybeReleaseLocked() {
    if (!holding_) {
        return false;
    }
    if (local_usage_bytes_ >= SpillGuardEffectiveRelease(config_)) {
        return false;
    }
    holding_ = false;
    held_bytes_ = 0;
    stats_.releases += 1;
    return true;
}

void SharedMemorySpillGuard::SetLocalUsage(uint64_t usage_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    local_usage_bytes_ = usage_bytes;
    if (config_.enabled) {
        (void)MaybeReleaseLocked();
    }
}

uint64_t SharedMemorySpillGuard::LocalUsage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return local_usage_bytes_;
}

SharedMemorySpillDecision SharedMemorySpillGuard::ConsultNewCommit(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!config_.enabled) {
        return SharedMemorySpillDecision::kAllow;
    }
    if (config_.card_budget_bytes == 0 || bytes == 0) {
        stats_.refusals += 1;
        return SharedMemorySpillDecision::kRefuse;
    }
    if (holding_) {
        if (MaybeReleaseLocked()) {
            // The held allocation has been released; this new allocation is
            // judged on its own reading now.
        } else {
            stats_.refusals += 1;
            return SharedMemorySpillDecision::kRefuse;
        }
    }
    const uint64_t trigger = SpillGuardEffectiveTrigger(config_);
    if (local_usage_bytes_ >= trigger) {
        holding_ = true;
        held_bytes_ = bytes;
        stats_.holds += 1;
        const uint64_t max = std::numeric_limits<uint64_t>::max();
        stats_.bytes_held = bytes > max - stats_.bytes_held ? max : stats_.bytes_held + bytes;
        return SharedMemorySpillDecision::kHold;
    }
    return SharedMemorySpillDecision::kAllow;
}

bool SharedMemorySpillGuard::ReleaseIfBelowMark() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!config_.enabled) {
        return false;
    }
    return MaybeReleaseLocked();
}

bool SharedMemorySpillGuard::Holding() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return holding_;
}

uint64_t SharedMemorySpillGuard::HeldBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return holding_ ? held_bytes_ : 0;
}

uint64_t SharedMemorySpillGuard::EffectiveHoldTriggerBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return SpillGuardEffectiveTrigger(config_);
}

uint64_t SharedMemorySpillGuard::EffectiveReleaseMarkBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return SpillGuardEffectiveRelease(config_);
}

SharedMemorySpillGuardStats SharedMemorySpillGuard::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void SharedMemorySpillGuard::ResetCounters() {
    std::lock_guard<std::mutex> lock(mutex_);
    stats_ = SharedMemorySpillGuardStats{};
}

std::string FormatSharedMemorySpillGuardStats(const SharedMemorySpillGuardStats& stats) {
    char line[224] = {};
    std::snprintf(line, sizeof(line),
                  "spillguard_holds=%llu spillguard_refusals=%llu "
                  "spillguard_bytes_held=%llu spillguard_releases=%llu",
                  static_cast<unsigned long long>(stats.holds),
                  static_cast<unsigned long long>(stats.refusals),
                  static_cast<unsigned long long>(stats.bytes_held),
                  static_cast<unsigned long long>(stats.releases));
    return std::string(line);
}

// ---------------------------------------------------------------------------
// Pooled VRAM slabs (stage F38)
// ---------------------------------------------------------------------------

uint32_t VramSlabClassFor(uint64_t bytes) noexcept {
    if (bytes == 0 || bytes > kVramSlabMaxBlockBytes) {
        return kVramSlabClassCount;
    }
    uint32_t size_class = 0;
    uint64_t block = kVramSlabMinBlockBytes;
    while (block < bytes) {
        block <<= 1;
        size_class += 1;
    }
    return size_class < kVramSlabClassCount ? size_class : kVramSlabClassCount;
}

uint64_t VramSlabBlockBytes(uint32_t size_class) noexcept {
    if (size_class >= kVramSlabClassCount) {
        return 0;
    }
    return kVramSlabMinBlockBytes << size_class;
}

VramSlabPool::VramSlabPool(uint64_t max_bytes) : max_bytes_(max_bytes) {}

uint32_t VramSlabPool::BlocksPerSlab(uint32_t size_class) const {
    const uint64_t block = VramSlabBlockBytes(size_class);
    if (block == 0 || block > kVramSlabBytes) {
        return 0;
    }
    return static_cast<uint32_t>(kVramSlabBytes / block);
}

VramSlabPool::Slab* VramSlabPool::FindSlab(uint32_t index) {
    if (index >= slabs_.size()) {
        return nullptr;
    }
    Slab& slab = slabs_[index];
    return slab.trimmed ? nullptr : &slab;
}

const VramSlabPool::Slab* VramSlabPool::FindSlab(uint32_t index) const {
    if (index >= slabs_.size()) {
        return nullptr;
    }
    const Slab& slab = slabs_[index];
    return slab.trimmed ? nullptr : &slab;
}

uint32_t VramSlabPool::NewSlab(uint32_t size_class) {
    Slab slab;
    slab.size_class = size_class;
    slab.block_bytes = VramSlabBlockBytes(size_class);
    slab.block_count = BlocksPerSlab(size_class);
    slab.free_count = slab.block_count;
    slab.free.assign(slab.block_count, true);
    slab.used.assign(slab.block_count, false);
    slabs_.push_back(std::move(slab));
    const uint32_t slab_index = static_cast<uint32_t>(slabs_.size() - 1);
    // Blocks are pushed high-index first, so the lowest index is handed out
    // first: nothing depends on the order, it just keeps a small live set at the
    // start of the slab when a trace is read.
    for (uint32_t block_index = slabs_.back().block_count; block_index > 0; --block_index) {
        free_blocks_[size_class].push_back(FreeBlock{slab_index, block_index - 1});
    }
    const uint64_t slab_bytes =
        static_cast<uint64_t>(slabs_.back().block_count) * slabs_.back().block_bytes;
    stats_.slabs += 1;
    stats_.committed_bytes += slab_bytes;
    return slab_index;
}

Status VramSlabPool::Allocate(uint64_t bytes, VramSlabBlock& out) {
    out = VramSlabBlock{};
    if (bytes == 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.refusals += 1;
        return Status::Error(StatusCode::InvalidArgument, "vram slab: a zero-byte request");
    }
    const uint32_t size_class = VramSlabClassFor(bytes);
    if (size_class >= kVramSlabClassCount) {
        // Not pooled. A caller that needs this much takes a committed resource
        // of its own, which is exactly what the pool spares it for the sizes it
        // does serve.
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.refusals += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "vram slab: the request is larger than the largest class");
    }
    const uint64_t block_bytes = VramSlabBlockBytes(size_class);
    std::lock_guard<std::mutex> lock(mutex_);
    if (free_blocks_[size_class].empty()) {
        // A new slab is a new committed resource, so the budget is checked
        // before one is made and not after.
        const uint64_t slab_bytes =
            static_cast<uint64_t>(BlocksPerSlab(size_class)) * block_bytes;
        if (max_bytes_ != 0 && stats_.committed_bytes + slab_bytes > max_bytes_) {
            stats_.refusals += 1;
            return Status::Error(StatusCode::OutOfMemory,
                                 "vram slab: the pool's byte budget is spent");
        }
        if (spill_guard_ != nullptr) {
            const SharedMemorySpillDecision decision =
                spill_guard_->ConsultNewCommit(slab_bytes);
            if (decision == SharedMemorySpillDecision::kHold) {
                stats_.refusals += 1;
                return Status::Error(
                    StatusCode::OutOfMemory,
                    "vram slab: the shared-memory spill guard holds the new committed slab");
            }
            if (decision == SharedMemorySpillDecision::kRefuse) {
                stats_.refusals += 1;
                return Status::Error(
                    StatusCode::OutOfMemory,
                    "vram slab: the shared-memory spill guard refused the new committed slab");
            }
        }
        NewSlab(size_class);
    }
    if (free_blocks_[size_class].empty()) {
        stats_.refusals += 1;
        return Status::Error(StatusCode::OutOfMemory, "vram slab: no free block in the class");
    }
    const FreeBlock free = free_blocks_[size_class].back();
    free_blocks_[size_class].pop_back();
    Slab* slab = FindSlab(free.slab);
    if (!slab || slab->size_class != size_class || free.index >= slab->block_count) {
        stats_.refusals += 1;
        return Status::Error(StatusCode::DeviceError, "vram slab: the free list named a dead block");
    }
    const bool reused = slab->used[free.index];
    slab->used[free.index] = true;
    slab->free[free.index] = false;
    slab->free_count -= 1;
    blocks_in_use_[size_class] += 1;
    bytes_in_use_[size_class] += block_bytes;

    out.valid = true;
    out.size_class = size_class;
    out.slab = free.slab;
    out.index = free.index;
    out.offset = static_cast<uint64_t>(free.index) * block_bytes;
    out.bytes = block_bytes;

    stats_.blocks_in_use += 1;
    stats_.bytes_in_use += block_bytes;
    stats_.peak_bytes_in_use = std::max(stats_.peak_bytes_in_use, stats_.bytes_in_use);
    stats_.allocations += 1;
    if (reused) {
        stats_.reuses += 1;
    }
    if (bytes < block_bytes) {
        stats_.wasted_bytes += block_bytes - bytes;
    }
    return Status::Ok();
}

Status VramSlabPool::Release(const VramSlabBlock& block) {
    if (!block.valid || block.size_class >= kVramSlabClassCount) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.refusals += 1;
        return Status::Error(StatusCode::InvalidArgument, "vram slab: not a block of this pool");
    }
    const uint64_t block_bytes = VramSlabBlockBytes(block.size_class);
    std::lock_guard<std::mutex> lock(mutex_);
    Slab* slab = FindSlab(block.slab);
    if (!slab || slab->size_class != block.size_class || block.index >= slab->block_count ||
        block.bytes != block_bytes || block.offset != static_cast<uint64_t>(block.index) * block_bytes) {
        stats_.refusals += 1;
        return Status::Error(StatusCode::InvalidArgument, "vram slab: not a block of this pool");
    }
    if (slab->free[block.index]) {
        // A block handed back twice would be handed out twice, so the second
        // release is refused and the accounting does not move.
        stats_.refusals += 1;
        return Status::Error(StatusCode::InvalidArgument, "vram slab: the block is already free");
    }
    slab->free[block.index] = true;
    slab->free_count += 1;
    free_blocks_[block.size_class].push_back(FreeBlock{block.slab, block.index});
    blocks_in_use_[block.size_class] -= 1;
    bytes_in_use_[block.size_class] -= block_bytes;
    stats_.blocks_in_use -= 1;
    stats_.bytes_in_use -= block_bytes;
    return Status::Ok();
}

uint64_t VramSlabPool::Trim() {
    std::lock_guard<std::mutex> lock(mutex_);
    return TrimLocked(std::numeric_limits<uint64_t>::max());
}

uint64_t VramSlabPool::TrimBounded(uint64_t max_bytes) {
    if (max_bytes == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return TrimLocked(max_bytes);
}

uint64_t VramSlabPool::TrimLocked(uint64_t max_bytes) {
    uint64_t freed = 0;
    for (Slab& slab : slabs_) {
        if (slab.trimmed || slab.free_count != slab.block_count) {
            continue;
        }
        const uint64_t bytes = static_cast<uint64_t>(slab.block_count) * slab.block_bytes;
        if (bytes > max_bytes - freed) {
            continue;
        }
        slab.trimmed = true;
        stats_.committed_bytes -= bytes;
        stats_.slabs -= 1;
        stats_.trimmed_slabs += 1;
        freed += bytes;
    }
    // A trimmed slab's blocks are no longer a slab's to hand out, so the free
    // list is rebuilt from the slabs that survived. The list is a stack of
    // interchangeable blocks, so dropping the dead entries keeps the rest in the
    // order they were pushed.
    for (uint32_t size_class = 0; size_class < kVramSlabClassCount; ++size_class) {
        auto& list = free_blocks_[size_class];
        list.erase(std::remove_if(list.begin(), list.end(),
                                  [this](const FreeBlock& entry) {
                                      const Slab* slab = FindSlab(entry.slab);
                                      return slab == nullptr || !slab->free[entry.index];
                                  }),
                   list.end());
    }
    return freed;
}

uint64_t VramSlabPool::SpareBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t spare = 0;
    for (const Slab& slab : slabs_) {
        if (slab.trimmed || slab.free_count != slab.block_count) {
            continue;
        }
        spare += static_cast<uint64_t>(slab.block_count) * slab.block_bytes;
    }
    return spare;
}

bool VramSlabPool::IsSlabTrimmed(uint32_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= slabs_.size()) {
        return false;
    }
    return slabs_[index].trimmed;
}

void VramSlabPool::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    slabs_.clear();
    for (uint32_t size_class = 0; size_class < kVramSlabClassCount; ++size_class) {
        free_blocks_[size_class].clear();
        blocks_in_use_[size_class] = 0;
        bytes_in_use_[size_class] = 0;
    }
    stats_ = VramSlabPoolStats{};
}

uint64_t VramSlabPool::max_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return max_bytes_;
}

void VramSlabPool::set_max_bytes(uint64_t max_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    max_bytes_ = max_bytes;
}

VramSlabPoolStats VramSlabPool::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void VramSlabPool::SetSpillGuard(SharedMemorySpillGuard* guard) {
    std::lock_guard<std::mutex> lock(mutex_);
    spill_guard_ = guard;
}

SharedMemorySpillGuard* VramSlabPool::GetSpillGuard() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return spill_guard_;
}

size_t VramSlabPool::SlabSlots() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slabs_.size();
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
        // Issue #1018: words[5] is the upper half of the 64-bit size read
        // above, not a format word; out.format stays the decoder's default.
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

namespace {

std::atomic<uint64_t> g_console_sampler_decoded{0};
std::atomic<uint64_t> g_console_sampler_fallback{0};

}  // namespace

ConsoleSamplerSlotCounters GetConsoleSamplerSlotCounters() {
    ConsoleSamplerSlotCounters counters;
    counters.decoded = g_console_sampler_decoded.load(std::memory_order_relaxed);
    counters.fallback = g_console_sampler_fallback.load(std::memory_order_relaxed);
    return counters;
}

void ResetConsoleSamplerSlotCounters() {
    g_console_sampler_decoded.store(0, std::memory_order_relaxed);
    g_console_sampler_fallback.store(0, std::memory_order_relaxed);
}

void AddConsoleSamplerSlotDecoded() {
    g_console_sampler_decoded.fetch_add(1, std::memory_order_relaxed);
}

void AddConsoleSamplerSlotFallback() {
    g_console_sampler_fallback.fetch_add(1, std::memory_order_relaxed);
}

bool ConsoleSamplerBlockValid(const uint32_t words[27]) {
    if (!words) {
        return false;
    }
    // Filter words (magnification, minification, mip): the four console values.
    if (words[1] > 3u || words[2] > 3u || words[3] > 3u) return false;
    // Reduction mode: plain, minimum or maximum.
    if (words[5] > 2u) return false;
    // Address U, V, W: the console default (0) to mirror once (5).
    for (size_t i = 6u; i <= 8u; ++i) {
        if (words[i] > 5u) return false;
    }
    // Comparison function: 0 to 8 (never is the plain sampler).
    return words[16] <= 8u;
}

HostSamplerDesc ConsoleLinearWrapSampler() {
    HostSamplerDesc desc;
    desc.filter = 0x15u;  // D3D12_FILTER_MIN_MAG_MIP_LINEAR
    desc.address_u = 1u;  // D3D12_TEXTURE_ADDRESS_MODE_WRAP
    desc.address_v = 1u;
    desc.address_w = 1u;
    desc.max_anisotropy = 1u;
    desc.comparison_func = 8u;  // D3D12_COMPARISON_FUNC_NEVER
    desc.min_lod = 0.0f;
    desc.max_lod = 3.402823466e+38f;  // D3D12_FLOAT32_MAX
    return desc;
}

ConsoleSamplerSlotPlan PlanConsoleSamplerSlot(const uint32_t* words,
                                               uint64_t readable_bytes,
                                               bool aniso_point_mip) {
    ConsoleSamplerSlotPlan plan;
    plan.desc = ConsoleLinearWrapSampler();
    if (words == nullptr || readable_bytes < kConsoleSamplerBlockBytes) {
        return plan;
    }
    // Copy exactly the 27 dwords the guard confirmed, never past them.
    uint32_t block[27] = {};
    std::memcpy(block, words, sizeof(block));
    if (!ConsoleSamplerBlockValid(block)) {
        return plan;
    }
    HostSamplerDesc decoded{};
    if (!DecodeConsoleSampler(block, aniso_point_mip, decoded).ok()) {
        return plan;
    }
    plan.desc = decoded;
    plan.decoded = true;
    return plan;
}

uint32_t StaticBorderColorOfHostSampler(const HostSamplerDesc& desc) {
    const float r = desc.border_color[0];
    const float g = desc.border_color[1];
    const float b = desc.border_color[2];
    const float a = desc.border_color[3];
    if (r == r && g == g && b == b && r >= 0.5f && g >= 0.5f && b >= 0.5f) {
        return 2u;  // D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE
    }
    if (a == a && a < 0.5f) {
        return 0u;  // D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK
    }
    return 1u;  // D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK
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
    // Issue #1018: the starting element is computed in 64 bits before it is
    // clamped to the 32-bit field, so a range past 4 GiB cannot wrap back to a
    // small element index and look representable.
    const uint64_t first_element_wide =
        static_cast<uint64_t>(first_element) + aligned_offset / element_bytes;
    const uint64_t first_element_base = static_cast<uint64_t>(first_element) * element_bytes;
    const bool byte_offset_overflow = aligned_offset > UINT64_MAX - first_element_base;
    out.byte_offset = byte_offset_overflow ? std::numeric_limits<uint64_t>::max()
                                            : first_element_base + aligned_offset;
    out.byte_size = static_cast<uint64_t>(element.num_elements) * element_bytes;
    out.first_element = first_element_wide > 0xFFFFFFFFull
                            ? 0xFFFFFFFFu
                            : static_cast<uint32_t>(first_element_wide);
    out.num_elements = static_cast<uint32_t>(out.byte_size / element_bytes);
    // An adapter that creates byte-offset views is given the range in bytes,
    // which is exact whatever the stride is and however far into the buffer the
    // view starts. A start past the 64-bit address space has no form at all.
    if (byte_offset_views_supported && !byte_offset_overflow) {
        out.byte_offset_views = true;
        return Status::Ok();
    }
    // The element form holds a 32-bit element index and, therefore, a view of at
    // most 4 GiB. A range past that has no element form: it is replaced by a
    // null SRV rather than handed to a driver that removes the device for it.
    const bool past_end =
        out.byte_offset > kMaxElementBufferViewBytes ||
        out.byte_size > kMaxElementBufferViewBytes - out.byte_offset;
    if (byte_offset_overflow || first_element_wide > 0xFFFFFFFFull || past_end ||
        out.byte_offset > static_cast<uint64_t>(0xFFFFFFFFu) * element_bytes) {
        out.sanitized = true;
        out.byte_offset = 0;
        out.byte_size = 0;
        out.first_element = 0;
        out.num_elements = 0;
    }
    return Status::Ok();
}

Status PlanConsoleAddressSrv(
    const void* record,
    size_t record_bytes,
    const ConsoleAddressRange* ranges,
    size_t range_count,
    HostAddressSrvPlan& out) {
    out = HostAddressSrvPlan{};
    if (!record || record_bytes != kConsoleAddressViewBytes) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A console address view record is 64 bytes");
    }
    const auto* raw = static_cast<const uint8_t*>(record);
    uint32_t format = 0;
    uint32_t dimension = 0;
    uint32_t stride = 0;
    uint32_t reserved = 0;
    uint64_t size = 0;
    uint64_t address = 0;
    std::memcpy(&format, raw + 0x00, 4);
    std::memcpy(&dimension, raw + 0x04, 4);
    std::memcpy(&stride, raw + 0x08, 4);
    std::memcpy(&reserved, raw + 0x0C, 4);
    std::memcpy(&size, raw + 0x10, 8);
    std::memcpy(&address, raw + 0x28, 8);
    out.address = address;
    // The record's shape is part of the contract: an unknown dimension or a
    // reserved word that is not zero is not a record this tree can read.
    if (dimension > 2u || reserved != 0u) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A console address view record states a known dimension");
    }
    out.view_dimension = dimension;
    out.raw = dimension == 2u;
    uint64_t element_bytes = 4;
    if (dimension == 2u) {
        // A raw buffer is R32_TYPELESS with no stride, as the console
        // descriptor writer spells it.
        out.format = kConsoleAddressSrvFormatR32Typeless;
        out.structure_stride = 0;
        element_bytes = 4;
    } else if (dimension == 1u) {
        if (stride == 0 || (stride % 4u) != 0u || stride > 2048u) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "A structured address view stride is a multiple of four below 2048");
        }
        out.format = 0;  // DXGI_FORMAT_UNKNOWN
        out.structure_stride = stride;
        element_bytes = stride;
    } else {
        if (format == 0u) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "A typed address view names a format");
        }
        out.format = format;
        out.structure_stride = 0;
        element_bytes = xg::FormatBytesPerElement(format);
        if (element_bytes == 0) element_bytes = 4;
    }
    // Address zero names no memory, and so does an address no range holds.
    if (address == 0 || ranges == nullptr || range_count == 0) {
        out.outcome = ConsoleAddressSrvOutcome::kUnbacked;
        return Status::Ok();
    }
    // Resolve against every range: a host-backed range wins, and among equals
    // the smallest one wins, so a sub-range carving is preferred over a parent
    // covering the same bytes. A page pool without host backing is still a
    // range, but it cannot become a host view.
    bool found = false;
    size_t best_index = kNoConsoleAddressRange;
    uint64_t best_size = 0;
    for (size_t i = 0; i < range_count; ++i) {
        const ConsoleAddressRange& range = ranges[i];
        if (range.base == 0 || range.size == 0 || address < range.base) continue;
        const uint64_t offset = address - range.base;
        if (offset >= range.size) continue;
        if (!range.host_backed) continue;
        if (!found || range.size < best_size) {
            found = true;
            best_index = i;
            best_size = range.size;
        }
    }
    if (!found) {
        out.outcome = ConsoleAddressSrvOutcome::kUnbacked;
        return Status::Ok();
    }
    const ConsoleAddressRange& range = ranges[best_index];
    const uint64_t offset = address - range.base;
    const uint64_t remaining = range.size - offset;
    uint64_t view_bytes = size == 0 ? remaining : (size < remaining ? size : remaining);
    const uint64_t aligned_offset = offset - (offset % element_bytes);
    const uint64_t first_element = aligned_offset / element_bytes;
    const uint64_t num_elements = view_bytes / element_bytes;
    if (first_element > 0xFFFFFFFFull) {
        out.outcome = ConsoleAddressSrvOutcome::kUnbacked;
        return Status::Ok();
    }
    out.outcome = ConsoleAddressSrvOutcome::kCreated;
    out.range_index = best_index;
    out.range_offset = offset;
    out.size_in_bytes = view_bytes;
    out.first_element = static_cast<uint32_t>(first_element);
    out.num_elements =
        static_cast<uint32_t>(num_elements > 0xFFFFFFFFull ? 0xFFFFFFFFull : num_elements);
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
// Issue #1077: indirect argument record zeroing at list close
// ---------------------------------------------------------------------------

bool ZeroIndirectAtCloseEnabled() noexcept {
    const char* value = std::getenv(kZeroIndirectAtCloseEnvVar);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

Status PlanIndirectCloseZero(
    uint32_t kind,
    uint32_t stride,
    uint32_t commands,
    uint32_t effective_count,
    const IndirectArgumentDesc* descs,
    size_t desc_count,
    IndirectCloseZeroPlan& out) {
    out = IndirectCloseZeroPlan{};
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
                             "A call that may run no command holds no record to zero");
    }
    if (!descs || desc_count == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A command signature names its arguments");
    }
    // A count past the call's own maximum runs nothing extra, so it is bounded
    // here the same way the count clamp bounds it.
    const uint32_t bounded = effective_count > commands ? commands : effective_count;

    IndirectCloseZeroPlan plan;
    plan.ok = true;
    plan.effective_count = bounded;
    plan.commands = commands;
    plan.stride = stride;
    plan.first_unused = bounded;
    plan.zeroed_records = commands - bounded;

    // The walk over the signature's arguments in order, the same walk
    // `PlanIndirectClamp` takes: the count words of an argument sit where the
    // signature puts them, and a word that is not a count is never touched.
    uint64_t cursor = 0;
    bool saw_command = false;
    const auto add_word = [&](uint32_t offset_dwords) -> Status {
        if (plan.word_count >= kIndirectClampSiteCount) {
            return Status::Error(
                StatusCode::InvalidArgument,
                "A record holds more count words than the close zeroing pass serves");
        }
        plan.word_offsets_dwords[plan.word_count] = offset_dwords;
        ++plan.word_count;
        return Status::Ok();
    };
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
        switch (desc.type) {
            case IndirectArgument::kDraw:
                if (kind != 0u) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "A draw record stands in a dispatch signature");
                }
                saw_command = true;
                if (auto st = add_word(at + 0u); !st.ok()) return st;
                if (auto st = add_word(at + 1u); !st.ok()) return st;
                break;
            case IndirectArgument::kDrawIndexed:
                if (kind != 0u) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "An indexed draw stands in a dispatch signature");
                }
                saw_command = true;
                if (auto st = add_word(at + 0u); !st.ok()) return st;
                if (auto st = add_word(at + 1u); !st.ok()) return st;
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
                    if (auto st = add_word(at + k); !st.ok()) return st;
                }
                break;
            default:
                // A buffer view, a descriptor or a block of constants: no count
                // of the record's own, so nothing here is zeroed.
                break;
        }
        cursor += bytes;
    }
    if (!saw_command) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A command signature runs a draw or a dispatch");
    }
    plan.zeroed_words = static_cast<uint64_t>(plan.zeroed_records) * plan.word_count;
    out = plan;
    return Status::Ok();
}

Status ApplyIndirectCloseZero(const IndirectCloseZeroPlan& plan, uint8_t* records,
                              uint64_t records_bytes) {
    if (!plan.ok) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A close zeroing pass needs a planned call");
    }
    if (plan.zeroed_records == 0) {
        return Status::Ok();
    }
    if (records == nullptr) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A close zeroing pass needs the argument records");
    }
    if (plan.stride == 0 || plan.word_count == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A close zeroing plan names a stride and its count words");
    }
    const uint64_t end_record = static_cast<uint64_t>(plan.first_unused) +
                                static_cast<uint64_t>(plan.zeroed_records);
    const uint64_t needed = end_record * static_cast<uint64_t>(plan.stride);
    if (end_record != 0 && needed / end_record != plan.stride) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The records a close zeroing plan names do not fit 64 bits");
    }
    if (needed > records_bytes) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The argument buffer does not hold the records the plan names");
    }
    for (uint32_t r = plan.first_unused; r < plan.first_unused + plan.zeroed_records; ++r) {
        uint8_t* record = records + static_cast<size_t>(r) * static_cast<size_t>(plan.stride);
        for (uint32_t w = 0; w < plan.word_count; ++w) {
            const uint32_t offset = plan.word_offsets_dwords[w] * 4u;
            if (offset + 4u > plan.stride) {
                return Status::Error(StatusCode::InvalidArgument,
                                     "A count word stands past the stride of its record");
            }
            std::memset(record + offset, 0, 4u);
        }
    }
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// Issue #1077: bounded descriptor-write pre-copy ahead of use (bufahead)
// ---------------------------------------------------------------------------

bool BufaheadPrecopyEnabled() noexcept {
    const char* value = std::getenv(kBufaheadPrecopyEnvVar);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

BufaheadPrecopyQueue::BufaheadPrecopyQueue(BufaheadPrecopyBudget budget) : budget_(budget) {}

Status BufaheadPrecopyQueue::Enqueue(uint32_t slot, uint32_t bytes, uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (bytes == 0 || bytes > budget_.max_item_bytes) {
        stats_.refused_invalid += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "a pre-copy entry needs bytes within the per-item cap");
    }
    if (queue_.size() >= budget_.max_queue_items ||
        bytes > budget_.max_queue_bytes - queued_bytes_) {
        stats_.refused_full += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "the pre-copy queue is at its item or byte cap");
    }
    queue_.push_back(BufaheadPrecopyEntry{slot, bytes, generation});
    queued_bytes_ += bytes;
    stats_.enqueued += 1;
    stats_.enqueued_bytes += bytes;
    if (queue_.size() > stats_.peak_items) stats_.peak_items = queue_.size();
    if (queued_bytes_ > stats_.peak_bytes) stats_.peak_bytes = queued_bytes_;
    return Status::Ok();
}

void BufaheadPrecopyQueue::BeginFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    frame_drained_items_ = 0;
    frame_drained_bytes_ = 0;
    stats_.frames += 1;
}

namespace {

// The shared drain both the frame drain and the idle drain use: at most
// `item_budget` entries and at most the frame's remaining byte budget, oldest
// entry first. An entry that would pass the byte budget stays queued.
std::size_t DrainBufaheadLocked(BufaheadPrecopyQueue::Stats& stats,
                                const BufaheadPrecopyBudget& budget,
                                std::deque<BufaheadPrecopyEntry>& queue, uint64_t& queued_bytes,
                                uint32_t& frame_items, uint64_t& frame_bytes,
                                uint32_t item_budget,
                                std::vector<BufaheadPrecopyEntry>& out) {
    out.clear();
    const uint32_t item_cap = item_budget < budget.items_per_frame ? item_budget : budget.items_per_frame;
    while (!queue.empty() && frame_items < item_cap) {
        const BufaheadPrecopyEntry& head = queue.front();
        if (frame_bytes >= budget.bytes_per_frame) break;
        if (head.bytes > budget.bytes_per_frame - frame_bytes) break;
        frame_bytes += head.bytes;
        frame_items += 1;
        queue.pop_front();
        queued_bytes -= head.bytes;
        stats.drained += 1;
        stats.drained_bytes += head.bytes;
        out.push_back(head);
    }
    return out.size();
}

}  // namespace

size_t BufaheadPrecopyQueue::DrainFrame(std::vector<BufaheadPrecopyEntry>& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    return DrainBufaheadLocked(stats_, budget_, queue_, queued_bytes_, frame_drained_items_,
                               frame_drained_bytes_, budget_.items_per_frame, out);
}

size_t BufaheadPrecopyQueue::DrainIdle(std::vector<BufaheadPrecopyEntry>& out, uint32_t idle_items) {
    std::lock_guard<std::mutex> lock(mutex_);
    return DrainBufaheadLocked(stats_, budget_, queue_, queued_bytes_, frame_drained_items_,
                               frame_drained_bytes_, idle_items, out);
}

size_t BufaheadPrecopyQueue::pending_items() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

uint64_t BufaheadPrecopyQueue::pending_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queued_bytes_;
}

uint32_t BufaheadPrecopyQueue::frame_drained_items() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return frame_drained_items_;
}

uint64_t BufaheadPrecopyQueue::frame_drained_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return frame_drained_bytes_;
}

BufaheadPrecopyQueue::Stats BufaheadPrecopyQueue::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void BufaheadPrecopyQueue::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
    queued_bytes_ = 0;
    frame_drained_items_ = 0;
    frame_drained_bytes_ = 0;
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
// Counted upload bytes and the mid-read give-back (issue #1206)
// ---------------------------------------------------------------------------

namespace {

// The process-wide give-back totals. Relaxed increments: the totals are
// counters read for the stats line and never guard a decision.
std::atomic<uint64_t> g_upload_bytes_returned{0};
std::atomic<uint64_t> g_upload_release_returns{0};

void AddUploadByteGiveBackTotals(uint64_t bytes_returned) {
    g_upload_bytes_returned.fetch_add(bytes_returned, std::memory_order_relaxed);
    g_upload_release_returns.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

UploadByteGiveBackTotals SampleUploadByteGiveBackTotals() {
    UploadByteGiveBackTotals totals;
    totals.upload_bytes_returned = g_upload_bytes_returned.load(std::memory_order_relaxed);
    totals.upload_release_returns = g_upload_release_returns.load(std::memory_order_relaxed);
    return totals;
}

CountedUploadRecord* CountedUploadStore::Find(uint64_t texture_id) {
    auto it = records_.find(texture_id);
    return it == records_.end() ? nullptr : &it->second;
}

const CountedUploadRecord* CountedUploadStore::Find(uint64_t texture_id) const {
    auto it = records_.find(texture_id);
    return it == records_.end() ? nullptr : &it->second;
}

CountedUploadRecord& CountedUploadStore::GetOrCreate(uint64_t texture_id) {
    return records_[texture_id];
}

UploadByteGiveBack::UploadByteGiveBack(CountedUploadStore& store) : store_(store) {}

void UploadByteGiveBack::Charge(uint64_t texture_id, uint64_t bytes) {
    if (bytes == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    CountedUploadRecord& record = store_.GetOrCreate(texture_id);
    if (record.released) {
        // The id was released and is now charged again: it names a new
        // resource, so the record starts over.
        record = CountedUploadRecord{};
    }
    record.counted_bytes += bytes;
    queue_bytes_ += bytes;
    if (queue_bytes_ > peak_queue_bytes_) {
        peak_queue_bytes_ = queue_bytes_;
    }
    ++stats_.charges;
    stats_.charged_bytes += bytes;
}

void UploadByteGiveBack::BeginRead(uint64_t texture_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    CountedUploadRecord& record = store_.GetOrCreate(texture_id);
    ++record.reads_in_flight;
    ++stats_.reads_begun;
}

uint64_t UploadByteGiveBack::CompleteRead(uint64_t texture_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    CountedUploadRecord* record = store_.Find(texture_id);
    if (record == nullptr || record->reads_in_flight == 0) {
        return 0;
    }
    --record->reads_in_flight;
    ++stats_.reads_completed;
    if (record->reads_in_flight != 0) {
        // Another read of the texture is still in flight: the counted bytes
        // stay on the queue for it.
        return 0;
    }
    // The last read of the texture completed: its counted bytes were consumed
    // by the read and leave the queue. This is a drain, never a give-back.
    const uint64_t drained = std::min(record->counted_bytes, queue_bytes_);
    record->counted_bytes -= drained;
    queue_bytes_ -= drained;
    stats_.drained_bytes += drained;
    return drained;
}

uint64_t UploadByteGiveBack::Release(uint64_t texture_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    CountedUploadRecord* record = store_.Find(texture_id);
    if (record == nullptr) {
        ++stats_.unknown_releases;
        return 0;
    }
    if (record->released) {
        // A record is released once: a double release gives nothing back.
        ++stats_.double_releases;
        return 0;
    }
    record->released = true;
    if (record->reads_in_flight == 0) {
        // No read in flight, so there is nothing to give back: whatever the
        // record still counted leaves the queue as a drain.
        const uint64_t drained = std::min(record->counted_bytes, queue_bytes_);
        record->counted_bytes -= drained;
        queue_bytes_ -= drained;
        stats_.drained_bytes += drained;
        return 0;
    }
    // Mid-read release: the remaining counted bytes go back to the queue,
    // clamped so the queue never goes negative.
    uint64_t give_back = record->counted_bytes;
    if (give_back > queue_bytes_) {
        stats_.clamped_bytes += give_back - queue_bytes_;
        ++stats_.clamped_returns;
        give_back = queue_bytes_;
    }
    record->counted_bytes -= give_back;
    queue_bytes_ -= give_back;
    stats_.returned_bytes += give_back;
    ++stats_.release_returns;
    AddUploadByteGiveBackTotals(give_back);
    return give_back;
}

void UploadByteGiveBack::RollFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_bytes_ = 0;
}

UploadByteGiveBack::Stats UploadByteGiveBack::GetStats() const {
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
        case TexturePoolOutcome::DuplicateId: return "duplicate-id";
        case TexturePoolOutcome::Held: return "held";
        case TexturePoolOutcome::GuardRefused: return "guard-refused";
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

// ---------------------------------------------------------------------------
// The COPY queue feeding (stage F47)
// ---------------------------------------------------------------------------

Status PlanCopyQueueFeeding(
    uint64_t resource_size,
    const std::vector<ShadowUploadRange>& ranges,
    const CopyQueueFeedOptions& options,
    CopyQueueFeedPlan& out) {
    out = CopyQueueFeedPlan{};
    if (resource_size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A shadowed resource has a size");
    }
    if (options.staging_slot_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A staging slot holds at least one byte");
    }
    if (options.slots == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The copy queue needs at least one staging slot");
    }

    // The ranges are the plan a submission already made, so they are kept in
    // their own order and only clipped to the resource. A range that starts
    // inside the one before it is folded into it, because the same byte staged
    // twice is a copy the queue does not need.
    std::vector<ShadowUploadRange> clipped;
    for (const ShadowUploadRange& range : ranges) {
        if (range.size == 0 || range.offset >= resource_size) {
            continue;
        }
        ShadowUploadRange piece{range.offset,
                                std::min(range.size, resource_size - range.offset)};
        if (!clipped.empty()) {
            ShadowUploadRange& last = clipped.back();
            const uint64_t last_end = last.offset + last.size;
            if (piece.offset <= last_end) {
                const uint64_t end = piece.offset + piece.size;
                if (end > last_end) {
                    last.size = end - last.offset;
                }
                continue;
            }
        }
        clipped.push_back(piece);
    }
    if (clipped.empty()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The ranges name no byte of the resource");
    }

    const size_t max_copies = options.max_copies_per_pass;
    CopyQueuePass pass;
    auto begin_pass = [&]() {
        pass = CopyQueuePass{};
        pass.index = static_cast<uint32_t>(out.passes.size());
        pass.staging_slot = pass.index % options.slots;
        pass.fence_value = options.fence_base + pass.index + 1;
    };
    auto flush_pass = [&]() {
        if (pass.copies.empty()) {
            return;
        }
        out.bytes += pass.bytes;
        out.passes.push_back(std::move(pass));
        begin_pass();
    };

    begin_pass();
    for (const ShadowUploadRange& range : clipped) {
        uint64_t offset = range.offset;
        uint64_t remaining = range.size;
        while (remaining > 0) {
            const bool full = pass.bytes == options.staging_slot_bytes;
            const bool too_many = max_copies != 0 && pass.copies.size() >= max_copies;
            if (full || too_many) {
                flush_pass();
            }
            const uint64_t piece =
                std::min<uint64_t>(remaining, options.staging_slot_bytes - pass.bytes);
            CopyQueueCopy copy;
            copy.range.offset = offset;
            copy.range.size = piece;
            copy.staging_offset = pass.bytes;
            pass.copies.push_back(copy);
            pass.bytes += piece;
            pass.staging_bytes += piece;
            offset += piece;
            remaining -= piece;
        }
    }
    flush_pass();

    if (out.passes.empty()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The ranges name no byte of the resource");
    }
    out.fence_first = out.passes.front().fence_value;
    out.fence_last = out.passes.back().fence_value;
    out.fence_values = out.passes.size();
    out.slots_used = static_cast<uint32_t>(
        std::min<size_t>(options.slots, out.passes.size()));
    return Status::Ok();
}

CopyQueueFeeder::CopyQueueFeeder(uint64_t staging_slot_bytes, uint32_t slots)
    : staging_slot_bytes_(staging_slot_bytes) {
    slot_fences_.assign(slots == 0 ? 1u : slots, 0);
}

bool CopyQueueFeeder::AcquireSlot(uint64_t bytes,
                                  uint32_t& out_slot,
                                  uint64_t& out_fence_value) {
    out_slot = 0;
    out_fence_value = 0;
    if (bytes == 0 || bytes > staging_slot_bytes_) {
        return false;
    }
    for (size_t i = 0; i < slot_fences_.size(); ++i) {
        if (slot_fences_[i] != 0) {
            continue;
        }
        out_slot = static_cast<uint32_t>(i);
        out_fence_value = next_fence_value_++;
        slot_fences_[i] = out_fence_value;
        ++stats_.slots_acquired;
        stats_.bytes_staged += bytes;
        const uint32_t in_flight = slots_in_flight();
        if (in_flight > stats_.max_in_flight) {
            stats_.max_in_flight = in_flight;
        }
        return true;
    }
    return false;
}

void CopyQueueFeeder::CompleteThrough(uint64_t fence_value) {
    if (fence_value > completed_fence_) {
        completed_fence_ = fence_value;
    }
    for (uint64_t& slot : slot_fences_) {
        if (slot != 0 && slot <= completed_fence_) {
            slot = 0;
            ++stats_.slots_released;
        }
    }
}

void CopyQueueFeeder::ReportStall() {
    ++stats_.stalls;
    stalled_ = true;
}

void CopyQueueFeeder::ReportStallEnded() {
    if (stalled_) {
        stalled_ = false;
        ++stats_.stall_waits;
    }
}

void CopyQueueFeeder::Grow(uint32_t slots) {
    if (slots == 0) {
        return;
    }
    slot_fences_.insert(slot_fences_.end(), slots, 0);
    stats_.grown_slots += slots;
}

uint32_t CopyQueueFeeder::slots_in_flight() const {
    uint32_t busy = 0;
    for (uint64_t slot : slot_fences_) {
        if (slot != 0) {
            ++busy;
        }
    }
    return busy;
}

uint32_t CopyQueueFeeder::slots_free() const {
    return static_cast<uint32_t>(slot_fences_.size()) - slots_in_flight();
}

CopyQueueFeeder::Stats CopyQueueFeeder::GetStats() const {
    return stats_;
}

// ---------------------------------------------------------------------------
// The bidirectional byte-run diff (stage F47)
// ---------------------------------------------------------------------------

namespace {

constexpr uint8_t kDiffWriteback = 1u << 0;
constexpr uint8_t kDiffUpload = 1u << 1;
constexpr uint8_t kDiffConflict = 1u << 2;

void FillDiffFlags(const uint8_t* snapshot,
                   const uint8_t* cpu_copy,
                   const uint8_t* gpu_copy,
                   uint64_t bytes,
                   uint8_t* flags) {
    for (uint64_t i = 0; i < bytes; ++i) {
        const uint8_t before = snapshot[i];
        const uint8_t cpu = cpu_copy[i];
        const uint8_t gpu = gpu_copy[i];
        if (gpu != before) {
            if (cpu == before) {
                flags[i] = kDiffWriteback;
            } else if (cpu != gpu) {
                // Both sides moved the byte and to different values. Neither
                // copy is the authored one, so it is named and left alone.
                flags[i] = kDiffConflict;
            }
            continue;
        }
        if (cpu != before) {
            flags[i] = kDiffUpload;
        }
    }
}

#if defined(BLACKWALL_AVX2_INTRINSICS)
void FillDiffFlagsAvx2(const uint8_t* snapshot,
                       const uint8_t* cpu_copy,
                       const uint8_t* gpu_copy,
                       uint64_t bytes,
                       uint8_t* flags) {
    uint64_t i = 0;
    for (; i + 32 <= bytes; i += 32) {
        const __m256i before =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(snapshot + i));
        const __m256i cpu = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cpu_copy + i));
        const __m256i gpu = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(gpu_copy + i));
        const uint32_t gpu_unchanged = static_cast<uint32_t>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(gpu, before)));
        const uint32_t cpu_unchanged = static_cast<uint32_t>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(cpu, before)));
        const uint32_t gpu_equals_cpu =
            static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(gpu, cpu)));
        for (uint32_t b = 0; b < 32; ++b) {
            const uint32_t bit = 1u << b;
            const bool gpu_same = (gpu_unchanged & bit) != 0;
            const bool cpu_same = (cpu_unchanged & bit) != 0;
            if (!gpu_same) {
                if (cpu_same) {
                    flags[i + b] = kDiffWriteback;
                } else if ((gpu_equals_cpu & bit) == 0) {
                    flags[i + b] = kDiffConflict;
                }
                continue;
            }
            if (!cpu_same) {
                flags[i + b] = kDiffUpload;
            }
        }
    }
    FillDiffFlags(snapshot + i, cpu_copy + i, gpu_copy + i, bytes - i, flags + i);
}
#endif  // BLACKWALL_AVX2_INTRINSICS

// The runs of the bytes whose flags carry `mask`, joined where the untouched gap
// between two of them is no wider than `coalesce_bytes`.
void AppendFlagRuns(const std::vector<uint8_t>& flags,
                    uint8_t mask,
                    uint64_t coalesce_bytes,
                    std::vector<ByteRun>& out) {
    out.clear();
    bool open = false;
    uint64_t start = 0;
    uint64_t last = 0;
    for (uint64_t i = 0; i < flags.size(); ++i) {
        if ((flags[i] & mask) == 0) {
            continue;
        }
        if (!open) {
            start = i;
            last = i;
            open = true;
            continue;
        }
        if (i - last - 1 <= coalesce_bytes) {
            last = i;
            continue;
        }
        out.push_back(ByteRun{start, last + 1 - start});
        start = i;
        last = i;
    }
    if (open) {
        out.push_back(ByteRun{start, last + 1 - start});
    }
}

Status DiffWith(const void* snapshot,
                const void* cpu_copy,
                const void* gpu_copy,
                uint64_t bytes,
                uint64_t coalesce_bytes,
                bool vectorized,
                UavReadbackDiff& out) {
    out = UavReadbackDiff{};
    if (bytes == 0) {
        return Status::Ok();
    }
    if (!snapshot || !cpu_copy || !gpu_copy) {
        return Status::Error(StatusCode::InvalidArgument, "A diff compares three copies of the bytes");
    }
    std::vector<uint8_t> flags(static_cast<size_t>(bytes), 0);
#if defined(BLACKWALL_AVX2_INTRINSICS)
    if (vectorized) {
        FillDiffFlagsAvx2(static_cast<const uint8_t*>(snapshot), static_cast<const uint8_t*>(cpu_copy),
                          static_cast<const uint8_t*>(gpu_copy), bytes, flags.data());
        out.vectorized = true;
    } else
#endif
    {
        FillDiffFlags(static_cast<const uint8_t*>(snapshot), static_cast<const uint8_t*>(cpu_copy),
                      static_cast<const uint8_t*>(gpu_copy), bytes, flags.data());
    }
    AppendFlagRuns(flags, kDiffWriteback, coalesce_bytes, out.writeback_runs);
    AppendFlagRuns(flags, kDiffUpload, coalesce_bytes, out.upload_runs);
    AppendFlagRuns(flags, kDiffConflict, coalesce_bytes, out.conflict_runs);
    for (const ByteRun& run : out.writeback_runs) {
        out.writeback_bytes += run.size;
    }
    for (const ByteRun& run : out.upload_runs) {
        out.upload_bytes += run.size;
    }
    for (const ByteRun& run : out.conflict_runs) {
        out.conflict_bytes += run.size;
    }
    out.compared_bytes = bytes;
    return Status::Ok();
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
    std::lock_guard<std::mutex> lock(mutex_);
    return AllocateLocked(request, out);
}

TexturePoolOutcome TexturePoolAllocator::AllocateLocked(const TexturePoolRequest& request,
                                                        TexturePoolAllocation& out) {
    out = TexturePoolAllocation{};
    if (request.size == 0) {
        ++stats_.refused_invalid;
        return TexturePoolOutcome::Invalid;
    }
    // An id names one placement. A second one with the same id would make `Free`
    // ambiguous and leave the first placement's bytes held with no way to name
    // them, so it is refused before the pool is touched.
    if (ContainsLocked(request.id)) {
        ++stats_.refused_duplicate;
        return TexturePoolOutcome::DuplicateId;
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
        if (block.bytes == 0) continue;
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

    size_t active_blocks = 0;
    size_t free_slot = pool.blocks.size();
    for (size_t i = 0; i < pool.blocks.size(); ++i) {
        if (pool.blocks[i].bytes == 0) {
            if (free_slot == pool.blocks.size()) free_slot = i;
        } else {
            ++active_blocks;
        }
    }
    if (config_.max_blocks_per_pool != 0 && active_blocks >= config_.max_blocks_per_pool) {
        ++stats_.refused_ceiling;
        return TexturePoolOutcome::OutOfMemory;
    }

    if (spill_guard_ != nullptr) {
        const SharedMemorySpillDecision decision =
            spill_guard_->ConsultNewCommit(block_bytes);
        if (decision == SharedMemorySpillDecision::kHold) {
            return TexturePoolOutcome::Held;
        }
        if (decision == SharedMemorySpillDecision::kRefuse) {
            return TexturePoolOutcome::GuardRefused;
        }
    }

    Block fresh;
    fresh.bytes = block_bytes;
    Extent whole;
    whole.offset = 0;
    whole.size = block_bytes;
    fresh.free.push_back(whole);
    const bool reused_slot = free_slot < pool.blocks.size();
    uint32_t new_block_index = 0;
    if (reused_slot) {
        pool.blocks[free_slot] = std::move(fresh);
        new_block_index = static_cast<uint32_t>(free_slot);
    } else {
        pool.blocks.push_back(std::move(fresh));
        new_block_index = static_cast<uint32_t>(pool.blocks.size() - 1);
    }

    if (!PlaceInBlock(pool.blocks[new_block_index], reserved, alignment, offset)) {
        // A resource that fits an empty block always places at offset zero, so
        // reaching here is a defect in the bound above.
        if (reused_slot) {
            pool.blocks[free_slot] = Block{};
        } else {
            pool.blocks.pop_back();
        }
        ++stats_.refused_invalid;
        return TexturePoolOutcome::Invalid;
    }
    ++stats_.blocks_opened;

    Live live;
    live.id = request.id;
    live.pool = pool_class;
    live.block = new_block_index;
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
    bool released = false;
    UploadByteGiveBack* ledger = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        uint64_t freed = 0;
        released = FreeLocked(id, freed);
        ledger = upload_ledger_;
    }
    // The ledger is called with the pool lock dropped, so a give-back never
    // runs inside the pool's critical section.
    if (released && ledger != nullptr) {
        ledger->Release(id);
    }
    return released;
}

bool TexturePoolAllocator::FreeLocked(uint64_t id, uint64_t& out_bytes) {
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
        out_bytes = it->size;
        live_.erase(it);
        ++stats_.frees;
        return true;
    }
    out_bytes = 0;
    return false;
}

uint64_t TexturePoolAllocator::Evict(const blackwall::VramBudgetPlan& plan,
                                     TexturePoolTrimStats* trimmed) {
    std::vector<uint64_t> released_ids;
    uint64_t freed = 0;
    UploadByteGiveBack* ledger = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const blackwall::VramEvictedReservation& evicted : plan.evicted) {
            uint64_t bytes = 0;
            if (FreeLocked(evicted.id, bytes)) {
                freed += bytes;
                released_ids.push_back(evicted.id);
            }
        }
        const TexturePoolTrimStats released = TrimLocked();
        if (trimmed != nullptr) {
            *trimmed = released;
        }
        ledger = upload_ledger_;
    }
    // Issue #1206: every texture the eviction released is handed to the
    // counted upload byte ledger once the pool lock is dropped.
    if (ledger != nullptr) {
        for (const uint64_t id : released_ids) {
            ledger->Release(id);
        }
    }
    return freed;
}

TexturePoolTrimStats TexturePoolAllocator::Trim() {
    std::lock_guard<std::mutex> lock(mutex_);
    return TrimLocked();
}

TexturePoolTrimStats TexturePoolAllocator::TrimLocked() {
    TexturePoolTrimStats released;
    for (size_t pool_index = 0; pool_index < static_cast<size_t>(TexturePoolClass::Count);
         ++pool_index) {
        Pool& pool = pools_[pool_index];
        // Issue #1018: a live placement's block index is part of the
        // allocation handed to the caller, so a released block becomes an
        // empty slot of the same index rather than shifting later blocks down.
        for (Block& block : pool.blocks) {
            if (block.bytes == 0 || !block.idle()) {
                continue;
            }
            ++released.blocks_released;
            released.bytes_released += block.bytes;
            ++stats_.blocks_trimmed;
            stats_.trimmed_bytes += block.bytes;
            block = Block{};
        }
    }
    return released;
}

void TexturePoolAllocator::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (Pool& pool : pools_) {
        pool = Pool{};
    }
    live_.clear();
}

bool TexturePoolAllocator::ContainsLocked(uint64_t id) const {
    for (const Live& live : live_) {
        if (live.id == id) {
            return true;
        }
    }
    return false;
}

bool TexturePoolAllocator::Contains(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ContainsLocked(id);
}

size_t TexturePoolAllocator::AllocationCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return live_.size();
}

TexturePoolAllocator::PoolUsage TexturePoolAllocator::Usage(TexturePoolClass pool) const {
    std::lock_guard<std::mutex> lock(mutex_);
    PoolUsage usage;
    const Pool& state = pools_[PoolIndex(pool)];
    usage.blocks = 0;
    usage.block_bytes = 0;
    for (const Block& block : state.blocks) {
        if (block.bytes == 0) continue;
        ++usage.blocks;
        usage.block_bytes += block.bytes;
    }
    usage.used_bytes = state.used_bytes;
    usage.peak_used_bytes = state.peak_used_bytes;
    usage.padding_bytes = state.padding_bytes;
    return usage;
}

uint64_t TexturePoolAllocator::IdleBlockBytes(TexturePoolClass pool) const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t bytes = 0;
    for (const Block& block : pools_[PoolIndex(pool)].blocks) {
        if (block.bytes != 0 && block.idle()) {
            bytes += block.bytes;
        }
    }
    return bytes;
}

uint64_t TexturePoolAllocator::IdleBlockBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t bytes = 0;
    for (const Pool& pool : pools_) {
        for (const Block& block : pool.blocks) {
            if (block.bytes != 0 && block.idle()) {
                bytes += block.bytes;
            }
        }
    }
    return bytes;
}

uint64_t TexturePoolAllocator::UsedBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t used = 0;
    for (const Pool& pool : pools_) {
        used += pool.used_bytes;
    }
    return used;
}

uint64_t TexturePoolAllocator::BlockBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t bytes = 0;
    for (const Pool& pool : pools_) {
        for (const Block& block : pool.blocks) {
            bytes += block.bytes;
        }
    }
    return bytes;
}

TexturePoolAllocator::Stats TexturePoolAllocator::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void TexturePoolAllocator::SetSpillGuard(SharedMemorySpillGuard* guard) {
    std::lock_guard<std::mutex> lock(mutex_);
    spill_guard_ = guard;
}

SharedMemorySpillGuard* TexturePoolAllocator::GetSpillGuard() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return spill_guard_;
}

void TexturePoolAllocator::SetUploadByteLedger(UploadByteGiveBack* ledger) {
    std::lock_guard<std::mutex> lock(mutex_);
    upload_ledger_ = ledger;
}

UploadByteGiveBack* TexturePoolAllocator::GetUploadByteLedger() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return upload_ledger_;
}

bool UavDiffVectorizedPathAvailable() noexcept {
#if defined(BLACKWALL_AVX2_INTRINSICS)
#  if defined(_MSC_VER)
    static const bool available = []() {
        int info[4] = {0, 0, 0, 0};
        __cpuid(info, 0);
        if (info[0] < 7) {
            return false;
        }
        __cpuid(info, 1);
        const bool osxsave = (info[2] & (1 << 27)) != 0;
        const bool avx = (info[2] & (1 << 28)) != 0;
        if (!osxsave || !avx) {
            return false;
        }
        // The wide registers are only saved by the system when the OS sets both
        // halves of XCR0, which is the one thing a CPUID bit does not say.
        if ((_xgetbv(0) & 0x6u) != 0x6u) {
            return false;
        }
        __cpuidex(info, 7, 0);
        return (info[1] & (1 << 5)) != 0;
    }();
    return available;
#  else
    return true;
#  endif
#else
    return false;
#endif
}

const char* UavDiffPathName() noexcept {
    return UavDiffVectorizedPathAvailable() ? "avx2" : "scalar";
}

Status DiffUavReadback(const void* snapshot,
                       const void* cpu_copy,
                       const void* gpu_copy,
                       uint64_t bytes,
                       uint64_t coalesce_bytes,
                       bool use_vector,
                       UavReadbackDiff& out) {
    return DiffWith(snapshot, cpu_copy, gpu_copy, bytes, coalesce_bytes,
                    use_vector && UavDiffVectorizedPathAvailable(), out);
}

Status DiffUavReadbackScalar(const void* snapshot,
                             const void* cpu_copy,
                             const void* gpu_copy,
                             uint64_t bytes,
                             uint64_t coalesce_bytes,
                             UavReadbackDiff& out) {
    return DiffWith(snapshot, cpu_copy, gpu_copy, bytes, coalesce_bytes, false, out);
}

Status CopyByteRuns(void* dst, const void* src, uint64_t bytes,
                    const std::vector<ByteRun>& runs) {
    if (bytes == 0 || runs.empty()) {
        return Status::Ok();
    }
    if (!dst || !src) {
        return Status::Error(StatusCode::InvalidArgument, "A byte-run copy needs both copies");
    }
    for (const ByteRun& run : runs) {
        if (run.size == 0) {
            continue;
        }
        if (run.offset >= bytes) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "A byte-run copy starts past the buffer");
        }
        const uint64_t size = std::min<uint64_t>(run.size, bytes - run.offset);
        std::memcpy(static_cast<uint8_t*>(dst) + run.offset,
                    static_cast<const uint8_t*>(src) + run.offset, static_cast<size_t>(size));
    }
    return Status::Ok();
}

Status UavReadbackSnapshot::Capture(const void* bytes, uint64_t size) {
    bytes_.clear();
    if (size == 0) {
        return Status::Ok();
    }
    if (!bytes) {
        return Status::Error(StatusCode::InvalidArgument, "A snapshot copies the bytes it is given");
    }
    if (size > static_cast<uint64_t>((std::numeric_limits<size_t>::max)())) {
        return Status::Error(StatusCode::OutOfMemory, "The snapshot is larger than this host addresses");
    }
    bytes_.assign(static_cast<const uint8_t*>(bytes),
                  static_cast<const uint8_t*>(bytes) + static_cast<size_t>(size));
    return Status::Ok();
}

void UavReadbackSnapshot::Reset() {
    bytes_.clear();
}

Status UavReadbackSnapshot::Diff(const void* cpu_copy,
                                 const void* gpu_copy,
                                 uint64_t coalesce_bytes,
                                 bool use_vector,
                                 UavReadbackDiff& out) const {
    out = UavReadbackDiff{};
    if (bytes_.empty()) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A readback diff needs a snapshot taken before the submission");
    }
    return DiffUavReadback(bytes_.data(), cpu_copy, gpu_copy, bytes_.size(), coalesce_bytes,
                           use_vector, out);
}

bool GpuUploadBackingEnabled() {
    // Read on every ask rather than cached: a test that flips the switch in its
    // own process must see the flip, and a getenv in a decision taken a few
    // times a frame is not the path's cost.
    const char* v = std::getenv("BLACKWALL_GPU_UPLOAD");
    return !(v && v[0] == '0' && v[1] == '\0');
}

GpuUploadBackingDecision DecideGpuUploadBacking(bool probed, bool supported, bool enabled,
                                                uint64_t bytes) {
    if (!enabled) {
        return GpuUploadBackingDecision::kDisabledByEnv;
    }
    if (!probed || !supported) {
        return GpuUploadBackingDecision::kUnsupported;
    }
    if (bytes == 0 || bytes > kGpuUploadMaxBufferBytes) {
        return GpuUploadBackingDecision::kRefused;
    }
    return GpuUploadBackingDecision::kUse;
}

bool GpuUploadSuballocSlabsEnabled() noexcept {
    const char* value = std::getenv(kGpuUploadSuballocSlabsEnvVar);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool StandingCopySlabsEnabled() noexcept {
    const char* value = std::getenv(kStandingCopySlabsEnvVar);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

const char* GpuUploadSmallBufferRouteName(GpuUploadSmallBufferRoute route) noexcept {
    switch (route) {
        case GpuUploadSmallBufferRoute::kSuballocSlab:
            return "suballoc-slab";
        case GpuUploadSmallBufferRoute::kStandaloneCommit:
            return "standalone-commit";
        case GpuUploadSmallBufferRoute::kSwitchOff:
            return "switch-off";
    }
    return "unknown";
}

GpuUploadSmallBufferRoute PlanGpuUploadSmallBuffer(bool probed, bool supported, bool enabled,
                                                   bool suballoc_enabled, uint64_t bytes) {
    // The class B switch comes first: with it off the caller keeps its existing
    // path whatever the host answers.
    if (!suballoc_enabled) {
        return GpuUploadSmallBufferRoute::kSwitchOff;
    }
    if (bytes == 0 || bytes > kGpuUploadSmallBufferMaxBytes) {
        return GpuUploadSmallBufferRoute::kStandaloneCommit;
    }
    if (DecideGpuUploadBacking(probed, supported, enabled, bytes) !=
        GpuUploadBackingDecision::kUse) {
        return GpuUploadSmallBufferRoute::kStandaloneCommit;
    }
    return GpuUploadSmallBufferRoute::kSuballocSlab;
}

// ---------------------------------------------------------------------------
// The hierarchical two-level write watch (stage F80)
// ---------------------------------------------------------------------------

uint32_t WriteWatchShardOf(uint64_t offset) noexcept {
    return static_cast<uint32_t>((offset / kWatchShardBytes) % kWatchShardCount);
}

uint32_t WriteWatchSuperChunkOf(uint64_t offset) noexcept {
    return static_cast<uint32_t>(offset / kWatchSuperChunkBytes);
}

namespace {

// Joins ranges that touch or overlap, in place. The ranges must arrive in
// order of offset; the answer keeps that order and holds every byte exactly
// once. A gap between two ranges is kept, however small: the journal answers
// what was marked, and a caller that wants a larger copy gap coalesces at
// its own plan the way PlanShadowUpload does.
void JoinTouchingRanges(std::vector<DirtyRange>& ranges) {
    if (ranges.size() < 2) {
        return;
    }
    std::vector<DirtyRange> joined;
    joined.reserve(ranges.size());
    for (const DirtyRange& range : ranges) {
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
    ranges.swap(joined);
}

}  // namespace

ShardedWriteWatchJournal::ShardedWriteWatchJournal(uint64_t region_bytes)
    : region_bytes_(region_bytes),
      super_chunk_count_(region_bytes == 0
                             ? 0
                             : static_cast<uint32_t>((region_bytes + kWatchSuperChunkBytes - 1) /
                                                     kWatchSuperChunkBytes)) {
    if (super_chunk_count_ != 0) {
        super_chunk_writes_.reset(new std::atomic<uint64_t>[super_chunk_count_]);
        for (uint32_t super_chunk = 0; super_chunk < super_chunk_count_; ++super_chunk) {
            super_chunk_writes_[super_chunk].store(0, std::memory_order_relaxed);
        }
    }
    last_seen_.assign(super_chunk_count_, 0);
}

void ShardedWriteWatchJournal::MarkLocked(Shard& shard, const DirtyRange& range) {
    auto& ranges = shard.ranges;
    // The shard's ranges are kept in order of offset and joined where they
    // touch, so the mark is merged with its neighbours as it goes in and a
    // take never has to join twice.
    auto it = std::lower_bound(ranges.begin(), ranges.end(), range.offset,
                               [](const DirtyRange& a, uint64_t offset) {
                                   return a.offset < offset;
                               });
    uint64_t start = range.offset;
    uint64_t end = range.offset + range.size;
    if (it != ranges.begin()) {
        auto previous = std::prev(it);
        if (previous->offset + previous->size >= start) {
            start = previous->offset;
            end = std::max<uint64_t>(end, previous->offset + previous->size);
            it = ranges.erase(previous);
        }
    }
    while (it != ranges.end() && it->offset <= end) {
        end = std::max<uint64_t>(end, it->offset + it->size);
        it = ranges.erase(it);
    }
    ranges.insert(it, DirtyRange{start, end - start});
}

Status ShardedWriteWatchJournal::Mark(uint64_t offset, uint64_t bytes) {
    if (region_bytes_ == 0) {
        return Status::Error(StatusCode::InvalidArgument, "The journal watches no bytes");
    }
    if (bytes == 0 || offset >= region_bytes_) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A mark needs a byte of the region it names");
    }
    const uint64_t end = std::min<uint64_t>(offset + bytes, region_bytes_);
    const DirtyRange clipped{offset, end - offset};
    Shard& shard = shards_[WriteWatchShardOf(offset)];
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        MarkLocked(shard, clipped);
    }
    // The second level: every super-chunk the mark covers is bumped by the
    // 64 KiB pages the mark touched in it. The counters are monotonic and
    // never reset, so a write that lands after a snapshot is a counter past
    // that snapshot for good - a pass cannot miss it, whenever it asks next.
    uint64_t pages = 0;
    {
        const uint64_t page = kWatchConsolePageBytes;
        const uint64_t first_super = offset / kWatchSuperChunkBytes;
        const uint64_t last_super = (end - 1) / kWatchSuperChunkBytes;
        for (uint64_t super_chunk = first_super; super_chunk <= last_super; ++super_chunk) {
            const uint64_t chunk_start = super_chunk * kWatchSuperChunkBytes;
            const uint64_t chunk_end = chunk_start + kWatchSuperChunkBytes;
            const uint64_t from = std::max<uint64_t>(offset, chunk_start);
            const uint64_t to = std::min<uint64_t>(end, chunk_end);
            const uint64_t chunk_pages = (to - from + page - 1) / page;
            pages += chunk_pages;
            super_chunk_writes_[super_chunk].fetch_add(chunk_pages, std::memory_order_relaxed);
        }
    }
    marks_.fetch_add(1, std::memory_order_relaxed);
    bytes_marked_.fetch_add(clipped.size, std::memory_order_relaxed);
    pages_counted_.fetch_add(pages, std::memory_order_relaxed);
    return Status::Ok();
}

void ShardedWriteWatchJournal::SpliceLocked(size_t shard_index, std::vector<DirtyRange>& out,
                                            uint32_t& shards_with_ranges) {
    Shard& shard = shards_[shard_index];
    std::lock_guard<std::mutex> lock(shard.mutex);
    if (shard.ranges.empty()) {
        return;
    }
    ++shards_with_ranges;
    out.insert(out.end(), shard.ranges.begin(), shard.ranges.end());
    shard.ranges.clear();
}

Status ShardedWriteWatchJournal::Take(std::vector<DirtyRange>& out) {
    out.clear();
    std::vector<DirtyRange> spliced;
    uint32_t shards_with_ranges = 0;
    for (size_t index = 0; index < shards_.size(); ++index) {
        SpliceLocked(index, spliced, shards_with_ranges);
    }
    // A shard's ranges are not contiguous in the region - the striping is
    // modulo the shard count - so the join runs once over all of them, in
    // order of offset.
    std::sort(spliced.begin(), spliced.end(),
              [](const DirtyRange& a, const DirtyRange& b) { return a.offset < b.offset; });
    JoinTouchingRanges(spliced);
    out.swap(spliced);
    takes_.fetch_add(1, std::memory_order_relaxed);
    ranges_taken_.fetch_add(out.size(), std::memory_order_relaxed);
    shards_with_ranges_.store(shards_with_ranges, std::memory_order_relaxed);
    // The snapshot the next PlanColdSkip is read against.
    std::lock_guard<std::mutex> lock(take_mutex_);
    for (uint32_t super_chunk = 0; super_chunk < super_chunk_count_; ++super_chunk) {
        last_seen_[super_chunk] = super_chunk_writes_[super_chunk].load(std::memory_order_relaxed);
    }
    return Status::Ok();
}

Status ShardedWriteWatchJournal::Peek(std::vector<DirtyRange>& out) {
    // The same answer, nothing drained: the marks stay for the take that
    // uploads them (the F71 peek, applied to the journal).
    out.clear();
    std::vector<DirtyRange> spliced;
    uint32_t shards_with_ranges = 0;
    for (size_t index = 0; index < shards_.size(); ++index) {
        Shard& shard = shards_[index];
        std::lock_guard<std::mutex> lock(shard.mutex);
        if (shard.ranges.empty()) {
            continue;
        }
        ++shards_with_ranges;
        spliced.insert(spliced.end(), shard.ranges.begin(), shard.ranges.end());
    }
    std::sort(spliced.begin(), spliced.end(),
              [](const DirtyRange& a, const DirtyRange& b) { return a.offset < b.offset; });
    JoinTouchingRanges(spliced);
    out.swap(spliced);
    shards_with_ranges_.store(shards_with_ranges, std::memory_order_relaxed);
    return Status::Ok();
}

ShardedWriteWatchJournal::ColdSkip ShardedWriteWatchJournal::PlanColdSkip() {
    ColdSkip plan;
    plan.total = super_chunk_count_;
    plan.scan.reserve(super_chunk_count_);
    std::lock_guard<std::mutex> lock(take_mutex_);
    for (uint32_t super_chunk = 0; super_chunk < super_chunk_count_; ++super_chunk) {
        const uint64_t writes = super_chunk_writes_[super_chunk].load(std::memory_order_relaxed);
        if (writes == last_seen_[super_chunk]) {
            // Cold since the last take: one atomic load said so, and the
            // pass walks nothing of the 2 MiB the super-chunk holds.
            ++plan.skipped;
            continue;
        }
        plan.scan.push_back(super_chunk);
    }
    cold_scanned_.fetch_add(plan.scan.size(), std::memory_order_relaxed);
    cold_skipped_.fetch_add(plan.skipped, std::memory_order_relaxed);
    return plan;
}

uint64_t ShardedWriteWatchJournal::SuperChunkWrites(uint32_t super_chunk) const {
    if (super_chunk >= super_chunk_count_) {
        return 0;
    }
    return super_chunk_writes_[super_chunk].load(std::memory_order_relaxed);
}

size_t ShardedWriteWatchJournal::ShardRangeCount(uint32_t shard) const {
    if (shard >= shards_.size()) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(shards_[shard].mutex);
    return shards_[shard].ranges.size();
}

ShardedWriteWatchJournal::Stats ShardedWriteWatchJournal::GetStats() const {
    Stats stats;
    stats.marks = marks_.load(std::memory_order_relaxed);
    stats.bytes_marked = bytes_marked_.load(std::memory_order_relaxed);
    stats.takes = takes_.load(std::memory_order_relaxed);
    stats.ranges_taken = ranges_taken_.load(std::memory_order_relaxed);
    stats.pages_counted = pages_counted_.load(std::memory_order_relaxed);
    stats.cold_scanned = cold_scanned_.load(std::memory_order_relaxed);
    stats.cold_skipped = cold_skipped_.load(std::memory_order_relaxed);
    stats.shards_with_ranges = shards_with_ranges_.load(std::memory_order_relaxed);
    return stats;
}

// ---------------------------------------------------------------------------
// Issue #998: generation-tagged immutable range tracking
// ---------------------------------------------------------------------------

bool ImmutableRangeTrackingEnabled() noexcept {
    const char* value = std::getenv(kImmutableRangeTrackingEnvVar);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

ImmutableRangeTracker::ImmutableRangeTracker(uint64_t region_bytes)
    : region_bytes_(region_bytes) {}

void ImmutableRangeTracker::Configure(uint64_t region_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    region_bytes_ = region_bytes;
    generation_ = 1;
    ranges_.clear();
    stats_ = Stats{};
}

uint64_t ImmutableRangeTracker::region_bytes() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return region_bytes_;
}

uint64_t ImmutableRangeTracker::generation() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return generation_;
}

Status ImmutableRangeTracker::Finalize(uint64_t offset, uint64_t size,
                                       uint64_t* out_generation) {
    if (out_generation) *out_generation = 0;
    std::lock_guard<std::mutex> lock(mutex_);
    if (region_bytes_ == 0 || size == 0 || offset >= region_bytes_) {
        return Status::Error(StatusCode::InvalidArgument,
                             "immutable range names no byte of the region");
    }
    const uint64_t bytes = std::min<uint64_t>(size, region_bytes_ - offset);
    const uint64_t end = offset + bytes;
    uint64_t merged_start = offset;
    uint64_t merged_end = end;
    std::vector<ImmutableRangeSpan> kept;
    kept.reserve(ranges_.size() + 1);
    for (const ImmutableRangeSpan& range : ranges_) {
        const uint64_t range_end = range.offset + range.size;
        if (range_end < merged_start || range.offset > merged_end) {
            kept.push_back(range);
            continue;
        }
        merged_start = std::min(merged_start, range.offset);
        merged_end = std::max(merged_end, range_end);
    }
    kept.push_back(ImmutableRangeSpan{merged_start, merged_end - merged_start, generation_});
    std::sort(kept.begin(), kept.end(),
              [](const ImmutableRangeSpan& a, const ImmutableRangeSpan& b) {
                  return a.offset < b.offset;
              });
    ranges_ = std::move(kept);
    stats_.finalize_calls += 1;
    stats_.finalized_bytes += bytes;
    if (out_generation) *out_generation = generation_;
    return Status::Ok();
}

bool ImmutableRangeTracker::Invalidate(uint64_t offset, uint64_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (region_bytes_ == 0 || size == 0 || offset >= region_bytes_) {
        return false;
    }
    const uint64_t end = offset + std::min<uint64_t>(size, region_bytes_ - offset);
    generation_ += 1;
    stats_.invalidations += 1;
    bool invalidated_any = false;
    std::vector<ImmutableRangeSpan> kept;
    kept.reserve(ranges_.size() + 1);
    for (const ImmutableRangeSpan& range : ranges_) {
        const uint64_t range_end = range.offset + range.size;
        if (range_end <= offset || range.offset >= end) {
            kept.push_back(range);
            continue;
        }
        invalidated_any = true;
        if (range.offset < offset) {
            kept.push_back(ImmutableRangeSpan{range.offset, offset - range.offset,
                                              range.generation});
        }
        if (range_end > end) {
            kept.push_back(ImmutableRangeSpan{end, range_end - end, range.generation});
        }
    }
    ranges_ = std::move(kept);
    return invalidated_any;
}

bool ImmutableRangeTracker::InvalidateAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    generation_ += 1;
    stats_.invalidations += 1;
    const bool had_ranges = !ranges_.empty();
    ranges_.clear();
    return had_ranges;
}

bool ImmutableRangeTracker::IsImmutableLocked(uint64_t offset, uint64_t size) const {
    if (region_bytes_ == 0 || size == 0 || offset >= region_bytes_) {
        return false;
    }
    const uint64_t end = offset + std::min<uint64_t>(size, region_bytes_ - offset);
    uint64_t cursor = offset;
    for (const ImmutableRangeSpan& range : ranges_) {
        const uint64_t range_end = range.offset + range.size;
        if (range_end <= cursor) continue;
        if (range.offset > cursor) return false;
        cursor = std::min(end, range_end);
        if (cursor >= end) return true;
    }
    return cursor >= end;
}

bool ImmutableRangeTracker::IsImmutable(uint64_t offset, uint64_t size) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return IsImmutableLocked(offset, size);
}

bool ImmutableRangeTracker::RangeGeneration(uint64_t offset, uint64_t size,
                                            uint64_t* out_generation) const {
    if (out_generation) *out_generation = 0;
    std::lock_guard<std::mutex> lock(mutex_);
    if (region_bytes_ == 0 || size == 0 || offset >= region_bytes_) {
        return false;
    }
    const uint64_t end = offset + std::min<uint64_t>(size, region_bytes_ - offset);
    for (const ImmutableRangeSpan& range : ranges_) {
        const uint64_t range_end = range.offset + range.size;
        if (range.offset <= offset && range_end >= end) {
            if (out_generation) *out_generation = range.generation;
            return true;
        }
    }
    return false;
}

bool ImmutableRangeTracker::ShouldQueryWriteWatch(uint64_t offset, uint64_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (IsImmutableLocked(offset, size)) {
        stats_.skipped_queries += 1;
        return false;
    }
    return true;
}

Status ImmutableRangeTracker::FilterDirtyRanges(const std::vector<DirtyRange>& dirty,
                                                std::vector<DirtyRange>& out) {
    out.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const DirtyRange& range : dirty) {
        if (range.size == 0) continue;
        uint64_t start = range.offset;
        uint64_t bytes = range.size;
        if (region_bytes_ != 0) {
            if (start >= region_bytes_) continue;
            bytes = std::min<uint64_t>(bytes, region_bytes_ - start);
        }
        const uint64_t end = start + bytes;
        uint64_t cursor = start;
        uint64_t emitted = 0;
        for (const ImmutableRangeSpan& immutable : ranges_) {
            const uint64_t immutable_end = immutable.offset + immutable.size;
            if (immutable_end <= cursor) continue;
            if (immutable.offset >= end) break;
            if (immutable.offset > cursor) {
                const uint64_t piece_end = std::min(end, immutable.offset);
                out.push_back(DirtyRange{cursor, piece_end - cursor});
                emitted += piece_end - cursor;
            }
            if (immutable_end > cursor) cursor = immutable_end;
            if (cursor >= end) break;
        }
        if (cursor < end) {
            out.push_back(DirtyRange{cursor, end - cursor});
            emitted += end - cursor;
        }
        if (emitted < bytes) {
            stats_.filtered_ranges += 1;
            stats_.filtered_bytes += bytes - emitted;
        }
    }
    std::sort(out.begin(), out.end(),
              [](const DirtyRange& a, const DirtyRange& b) { return a.offset < b.offset; });
    return Status::Ok();
}

std::vector<ImmutableRangeSpan> ImmutableRangeTracker::Ranges() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ranges_;
}

ImmutableRangeTracker::Stats ImmutableRangeTracker::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void ImmutableRangeTracker::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    ranges_.clear();
    generation_ = 1;
    stats_ = Stats{};
}

// ---------------------------------------------------------------------------
// Issue #998: list-close transient constant fills
// ---------------------------------------------------------------------------

bool ListCloseTransientConstEnabled() noexcept {
    const char* value = std::getenv(kListCloseTransientConstEnvVar);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

Status ListCloseTransientConstantFills::Enqueue(uint32_t slot, uint32_t dest_dword_offset,
                                                uint64_t destination, const void* source,
                                                uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (source == nullptr || bytes == 0) {
        stats_.refused += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "transient constant fill needs bytes and a source");
    }
    pending_.push_back(TransientConstantFillRequest{slot, dest_dword_offset, destination,
                                                    source, bytes});
    stats_.enqueued += 1;
    return Status::Ok();
}

Status ListCloseTransientConstantFills::Commit(std::vector<StagedTransientConstantFill>& out) {
    out.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.closes += 1;
    if (pending_.empty()) {
        copies_.clear();
        staging_.clear();
        return Status::Ok();
    }
    uint64_t total = 0;
    for (const TransientConstantFillRequest& request : pending_) {
        if (request.bytes > std::numeric_limits<uint64_t>::max() - total) {
            stats_.refused += 1;
            return Status::Error(StatusCode::InvalidArgument,
                                 "transient constant fill batch overflows staging");
        }
        total += request.bytes;
    }
    if (total > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        stats_.refused += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "transient constant fill batch is too large to stage");
    }
    std::vector<uint8_t> staged(static_cast<size_t>(total));
    std::vector<StagedTransientConstantFill> copies;
    copies.reserve(pending_.size());
    uint64_t offset = 0;
    for (const TransientConstantFillRequest& request : pending_) {
        std::memcpy(staged.data() + static_cast<size_t>(offset), request.source,
                    static_cast<size_t>(request.bytes));
        copies.push_back(StagedTransientConstantFill{request.slot, request.dest_dword_offset,
                                                     request.destination, offset,
                                                     request.bytes});
        offset += request.bytes;
        stats_.committed_fills += 1;
    }
    stats_.committed_bytes += total;
    pending_.clear();
    copies_.swap(copies);
    staging_.swap(staged);
    out = copies_;
    return Status::Ok();
}

const void* ListCloseTransientConstantFills::staged_data() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return staging_.empty() ? nullptr : staging_.data();
}

uint64_t ListCloseTransientConstantFills::staged_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<uint64_t>(staging_.size());
}

size_t ListCloseTransientConstantFills::pending_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_.size();
}

bool ListCloseTransientConstantFills::empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_.empty() && staging_.empty();
}

void ListCloseTransientConstantFills::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.clear();
    copies_.clear();
    staging_.clear();
}

ListCloseTransientConstantFills::Stats ListCloseTransientConstantFills::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

// ---------------------------------------------------------------------------
// Issue #765: the small shadow and streamed range wiring behind one switch
// ---------------------------------------------------------------------------

namespace {

constexpr const char* kShadowSlabAllocatorEnvVar = "BLACKWALL_SHADOW_SLAB_ALLOCATOR";

bool ShadowSlabSwitchIsOn(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

}  // namespace

bool ShadowSlabAllocatorEnabled() noexcept {
    // Read fresh on every decision rather than cached, so a test that flips
    // the variable in its own process sees the flip.
#if defined(_MSC_VER)
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, kShadowSlabAllocatorEnvVar) != 0) {
        value = nullptr;
    }
    const bool enabled = ShadowSlabSwitchIsOn(value);
    std::free(value);
    return enabled;
#else
    return ShadowSlabSwitchIsOn(std::getenv(kShadowSlabAllocatorEnvVar));
#endif
}

ShadowSlabWiring::ShadowSlabWiring(std::size_t slab_bytes, std::size_t alignment)
    : allocator_(slab_bytes, alignment) {}

bool ShadowSlabWiring::Allocate(std::size_t bytes, std::size_t alignment,
                                SlabAllocation& out) {
    out = SlabAllocation{};
    if (bytes == 0 || bytes > kShadowSlabStagingMaxBytes) {
        ++fallbacks_;
        return false;
    }
    SlabAllocation allocation;
    const Status status = allocator_.Allocate(bytes, alignment, &allocation);
    if (!status.ok()) {
        ++fallbacks_;
        return false;
    }
    if (allocation.kind != AllocationKind::SlabAllocation) {
        // The retention cap turned the request into a standalone commit: the
        // caller keeps its per-buffer path, so give the standalone record back
        // and count the fallback.
        (void)allocator_.Free(allocation);
        ++fallbacks_;
        return false;
    }
    ++carves_;
    out = allocation;
    return true;
}

bool ShadowSlabWiring::Free(const SlabAllocation& alloc) {
    return allocator_.Free(alloc).ok();
}

std::size_t ShadowSlabWiring::RetireUnusedSlabs() {
    return allocator_.RetireUnusedSlabs();
}

bool ShadowSlabWiring::HasSlab(std::int64_t slab_id) const {
    return allocator_.HasSlab(slab_id);
}

ShadowSlabWiringStats ShadowSlabWiring::Stats() const noexcept {
    const SlabAllocatorStats allocator = allocator_.Stats();
    ShadowSlabWiringStats stats;
    stats.slabs = allocator.slab_count;
    stats.slab_bytes = allocator.kept_slab_bytes;
    stats.live_bytes = allocator.live_slab_bytes;
    stats.carves = carves_;
    stats.fallbacks = fallbacks_;
    return stats;
}

StreamedRangeWiring::StreamedRangeWiring(StreamedBufferPoolConfig config) {
    auto create = std::move(config.create_slab);
    auto destroy = std::move(config.destroy_slab);
    config.create_slab = [this, create = std::move(create)](
                             uint64_t slab_id, StreamedBufferSlabHandle& out) {
        const bool ok = create && create(slab_id, out);
        if (ok) {
            slabs_.fetch_add(1, std::memory_order_relaxed);
            slab_bytes_.fetch_add(out.size_bytes, std::memory_order_relaxed);
            slab_creates_.fetch_add(1, std::memory_order_relaxed);
        }
        return ok;
    };
    config.destroy_slab = [this, destroy = std::move(destroy)](
                              const StreamedBufferSlabHandle& handle) {
        if (destroy) {
            destroy(handle);
        }
        slab_releases_.fetch_add(1, std::memory_order_relaxed);
        slab_bytes_.fetch_sub(handle.size_bytes, std::memory_order_relaxed);
        slabs_.fetch_sub(1, std::memory_order_relaxed);
    };
    pool_ = std::make_unique<StreamedBufferRangePool>(std::move(config));
}

StreamedRangeWiring::~StreamedRangeWiring() = default;

Status StreamedRangeWiring::Allocate(uint64_t bytes, uint64_t alignment,
                                     StreamedBufferRange& out) {
    const Status status = pool_->Allocate(bytes, alignment, out);
    if (status.ok()) {
        carves_.fetch_add(1, std::memory_order_relaxed);
    } else {
        fallbacks_.fetch_add(1, std::memory_order_relaxed);
    }
    return status;
}

Status StreamedRangeWiring::Free(const StreamedBufferRange& range, uint64_t fence_value) {
    return pool_->Free(range, fence_value);
}

void StreamedRangeWiring::RetireCompleted(uint64_t completed_fence) {
    pool_->RetireCompleted(completed_fence);
}

StreamedRangeWiringStats StreamedRangeWiring::Stats() const {
    StreamedRangeWiringStats stats;
    stats.slabs = slabs_.load(std::memory_order_relaxed);
    stats.slab_bytes = slab_bytes_.load(std::memory_order_relaxed);
    stats.carves = carves_.load(std::memory_order_relaxed);
    stats.fallbacks = fallbacks_.load(std::memory_order_relaxed);
    stats.slab_creates = slab_creates_.load(std::memory_order_relaxed);
    stats.slab_releases = slab_releases_.load(std::memory_order_relaxed);
    return stats;
}

// ---------------------------------------------------------------------------
// The async spill-back promotion (stage F80)
// ---------------------------------------------------------------------------

void SpillBackPromoter::NoteSpilled(uint64_t id, uint64_t bytes, bool read_only) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = candidates_.find(id);
    if (it != candidates_.end()) {
        it->second.bytes = bytes;
        it->second.read_only = read_only;
        it->second.spilled = true;
        return;
    }
    Candidate candidate;
    candidate.bytes = bytes;
    candidate.read_only = read_only;
    candidate.spilled = true;
    candidate.seq = next_seq_++;
    candidates_.emplace(id, candidate);
    stats_.registered += 1;
}

void SpillBackPromoter::NoteResident(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (candidates_.erase(id) != 0) {
        stats_.resident += 1;
    }
}

void SpillBackPromoter::Forget(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    candidates_.erase(id);
}

SpillBackPlan SpillBackPromoter::Plan(uint64_t budget_bytes) {
    SpillBackPlan plan;
    std::vector<std::pair<uint64_t, const Candidate*>> spilled;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        spilled.reserve(candidates_.size());
        for (const auto& [id, candidate] : candidates_) {
            if (candidate.spilled) {
                spilled.emplace_back(id, &candidate);
            }
        }
        std::sort(spilled.begin(), spilled.end(),
                  [](const auto& a, const auto& b) { return a.second->seq < b.second->seq; });
    }
    bool budget_open = true;
    for (const auto& [id, candidate] : spilled) {
        if (!candidate->read_only) {
            // A write may land in these bytes while the promotion runs, so
            // moving them back would need the writeback the pass exists to
            // avoid. They stay spilled and are counted apart.
            stats_.dirty_skipped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (!budget_open || plan.bytes + candidate->bytes > budget_bytes) {
            // Oldest first, and no reordering to squeeze a later one in: the
            // first candidate the budget cannot hold defers itself and every
            // candidate behind it, and the next frame's pass starts here.
            budget_open = false;
            ++plan.deferred;
            continue;
        }
        plan.ids.push_back(id);
        plan.bytes += candidate->bytes;
    }
    stats_.promoted.fetch_add(plan.ids.size(), std::memory_order_relaxed);
    stats_.promoted_bytes.fetch_add(plan.bytes, std::memory_order_relaxed);
    stats_.deferred.fetch_add(plan.deferred, std::memory_order_relaxed);
    stats_.passes.fetch_add(1, std::memory_order_relaxed);
    return plan;
}

SpillBackPromoter::Stats SpillBackPromoter::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Stats stats;
    stats.registered = stats_.registered.load(std::memory_order_relaxed);
    stats.resident = stats_.resident.load(std::memory_order_relaxed);
    stats.promoted = stats_.promoted.load(std::memory_order_relaxed);
    stats.promoted_bytes = stats_.promoted_bytes.load(std::memory_order_relaxed);
    stats.deferred = stats_.deferred.load(std::memory_order_relaxed);
    stats.dirty_skipped = stats_.dirty_skipped.load(std::memory_order_relaxed);
    stats.passes = stats_.passes.load(std::memory_order_relaxed);
    return stats;
}

// ---------------------------------------------------------------------------
// The fence-delayed off-lock release (stage F80)
// ---------------------------------------------------------------------------

void DeferredReleaseQueue::Retire(uint64_t id, uint64_t current_fence_value, uint64_t flights) {
    const uint64_t release_fence =
        current_fence_value + flights + kDeferredReleaseFenceDelay;
    std::lock_guard<std::mutex> lock(mutex_);
    for (Pending& pending : pending_) {
        if (pending.id == id) {
            // Still pending: the later of the two fences is the one that has
            // to pass before the resource goes.
            pending.release_fence = std::max<uint64_t>(pending.release_fence, release_fence);
            return;
        }
    }
    pending_.push_back(Pending{id, release_fence, next_seq_++});
    stats_.retired += 1;
    stats_.pending_peak = std::max<size_t>(stats_.pending_peak, pending_.size());
}

std::vector<uint64_t> DeferredReleaseQueue::Poll(uint64_t completed_fence_value) {
    std::vector<uint64_t> ready;
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Pending> kept;
    kept.reserve(pending_.size());
    for (const Pending& pending : pending_) {
        if (pending.release_fence <= completed_fence_value) {
            ready.push_back(pending.id);
        } else {
            kept.push_back(pending);
        }
    }
    pending_.swap(kept);
    stats_.released += ready.size();
    return ready;
}

size_t DeferredReleaseQueue::PendingCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_.size();
}

DeferredReleaseStats DeferredReleaseQueue::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

// ---------------------------------------------------------------------------
// The deferred release wiring (issue #581)
// ---------------------------------------------------------------------------

bool DeferredReleaseSwitchIsOn(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool DeferredReleaseQueueEnabled() noexcept {
    // Read fresh on every decision rather than cached, so a test that flips
    // the variable in its own process sees the flip.
#if defined(_MSC_VER)
    char* value = nullptr;
    size_t value_bytes = 0;
    if (_dupenv_s(&value, &value_bytes, kDeferredReleaseQueueEnvVar) != 0) {
        value = nullptr;
    }
    const bool enabled = DeferredReleaseSwitchIsOn(value);
    std::free(value);
    return enabled;
#else
    return DeferredReleaseSwitchIsOn(std::getenv(kDeferredReleaseQueueEnvVar));
#endif
}

uint64_t DeferredReleaseWiring::Retire(DestroyAction destroy, uint64_t current_fence_value,
                                      uint64_t flights) {
    if (!destroy) return 0;
    const uint64_t id = next_id_.fetch_add(1, std::memory_order_relaxed);
    {
        // The action is in the table before the queue can name the id, so a
        // concurrent poll that finds the id ready always finds its action.
        std::lock_guard<std::mutex> lock(actions_mutex_);
        actions_[id] = std::move(destroy);
    }
    queue_.Retire(id, current_fence_value, flights);
    return id;
}

size_t DeferredReleaseWiring::RunActions(const std::vector<uint64_t>& ids) {
    if (ids.empty()) return 0;
    std::vector<DestroyAction> run;
    run.reserve(ids.size());
    {
        // The actions leave the table under the lock and run after it is
        // dropped: a destroy may retire another resource without meeting a
        // lock this object holds.
        std::lock_guard<std::mutex> lock(actions_mutex_);
        for (const uint64_t id : ids) {
            auto it = actions_.find(id);
            if (it == actions_.end()) continue;
            run.push_back(std::move(it->second));
            actions_.erase(it);
        }
    }
    for (DestroyAction& action : run) {
        if (action) action();
    }
    return run.size();
}

size_t DeferredReleaseWiring::Poll(uint64_t completed_fence_value, bool under_submission_lock) {
    // Nothing runs while the caller holds the submission lock: the ids stay in
    // the queue and a later poll outside the lock releases them.
    if (under_submission_lock) return 0;
    return RunActions(queue_.Poll(completed_fence_value));
}

size_t DeferredReleaseWiring::DrainAll(bool under_submission_lock) {
    if (under_submission_lock) return 0;
    // Issue #1018: a destroy action may retire another resource, so keep
    // polling until no cascading action is left to run.
    size_t total = 0;
    for (;;) {
        const size_t ran = RunActions(queue_.Poll(std::numeric_limits<uint64_t>::max()));
        total += ran;
        if (ran == 0) break;
    }
    return total;
}

size_t DeferredReleaseWiring::PendingCount() const {
    return queue_.PendingCount();
}

DeferredReleaseStats DeferredReleaseWiring::GetStats() const {
    return queue_.GetStats();
}

std::string FormatDeferredReleaseStats(const DeferredReleaseStats& stats) {
    char line[160];
    std::snprintf(line, sizeof(line),
                  "defrel_queued=%llu defrel_released=%llu defrel_peak_pending=%llu",
                  static_cast<unsigned long long>(stats.retired),
                  static_cast<unsigned long long>(stats.released),
                  static_cast<unsigned long long>(stats.pending_peak));
    return line;
}

// ---------------------------------------------------------------------------
// The commit-headroom valve and long-session memory smoother (issue #580)
// ---------------------------------------------------------------------------

namespace {

// The part of `ceiling` that `permille` names, in bytes, without overflowing a
// 64-bit product: the ceiling rounded down to its permille share.
uint64_t ScaledCeiling(uint64_t ceiling, uint32_t permille) {
    return (ceiling / 1000ull) * permille + ((ceiling % 1000ull) * permille) / 1000ull;
}

uint32_t CategoryRank(CommitValveCategory category) noexcept {
    return static_cast<uint32_t>(category);
}

}  // namespace

const char* CommitValveStateName(CommitValveState state) noexcept {
    switch (state) {
        case CommitValveState::kBelowThreshold: return "below-threshold";
        case CommitValveState::kApproaching: return "approaching";
        case CommitValveState::kAtLimit: return "at-limit";
        case CommitValveState::kOverLimit: return "over-limit";
    }
    return "unknown";
}

const char* CommitValveCategoryName(CommitValveCategory category) noexcept {
    switch (category) {
        case CommitValveCategory::kCache: return "cache";
        case CommitValveCategory::kStaging: return "staging";
        case CommitValveCategory::kSpillableShadow: return "spillable-shadow";
    }
    return "unknown";
}

bool CommitThrottleDue(int64_t last_run_us, int64_t now_us, int64_t interval_us) noexcept {
    if (interval_us <= 0) {
        return true;
    }
    if (last_run_us == kCommitThrottleNeverRunUs) {
        return true;
    }
    if (now_us < last_run_us) {
        return true;
    }
    // Unsigned subtraction cannot overflow; both timestamps order now >= last.
    const uint64_t elapsed = static_cast<uint64_t>(now_us) - static_cast<uint64_t>(last_run_us);
    return elapsed >= static_cast<uint64_t>(interval_us);
}

bool CommitValveSwitchIsOn(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

uint64_t CommitValveCeilingFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') {
        return 0;
    }
    uint64_t ceiling = 0;
    for (const char* digit = value; *digit != '\0'; ++digit) {
        if (*digit < '0' || *digit > '9') {
            return 0;
        }
        const uint64_t part = static_cast<uint64_t>(*digit - '0');
        if (ceiling > (std::numeric_limits<uint64_t>::max() - part) / 10ull) {
            return 0;
        }
        ceiling = ceiling * 10ull + part;
    }
    // Zero is not a ceiling: it would make every byte over the limit.
    return ceiling == 0 ? 0 : ceiling;
}

uint64_t HostCommitLimitBytes() {
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) {
        return static_cast<uint64_t>(status.ullTotalPageFile);
    }
#endif
    // A host that cannot answer the limit has no ceiling the valve can trust.
    return 0;
}

uint64_t ProcessCommittedBytes() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                             sizeof(counters)) != 0) {
        return static_cast<uint64_t>(counters.PagefileUsage);
    }
#endif
    return 0;
}

CommitValvePlan PlanCommitValve(uint64_t commit_bytes, const CommitValveConfig& config,
                                const std::vector<CommitValveCandidate>& candidates) {
    CommitValvePlan plan;
    const uint64_t ceiling = config.ceiling_bytes;
    if (ceiling == 0) {
        // No configured ceiling: the valve refuses rather than guesses, and the
        // refusal is visible in the counters.
        plan.refused = true;
        return plan;
    }

    if (commit_bytes > ceiling) {
        plan.state = CommitValveState::kOverLimit;
    } else if (commit_bytes == ceiling) {
        plan.state = CommitValveState::kAtLimit;
    } else if (commit_bytes >= ScaledCeiling(ceiling, config.approach_permille)) {
        plan.state = CommitValveState::kApproaching;
    } else {
        plan.state = CommitValveState::kBelowThreshold;
    }

    if (plan.state == CommitValveState::kBelowThreshold) {
        return plan;
    }

    const uint64_t low_water = ScaledCeiling(ceiling, config.low_water_permille);
    plan.target_trim_bytes = commit_bytes > low_water ? commit_bytes - low_water : 0;
    if (plan.target_trim_bytes == 0) {
        return plan;
    }

    // The eligible categories grow with the state: approaching trims caches,
    // at the limit adds staging buffers, and only over the limit may spillable
    // shadows go too.
    uint32_t max_rank = CategoryRank(CommitValveCategory::kCache);
    if (plan.state == CommitValveState::kOverLimit) {
        max_rank = CategoryRank(CommitValveCategory::kSpillableShadow);
    } else if (plan.state == CommitValveState::kAtLimit) {
        max_rank = CategoryRank(CommitValveCategory::kStaging);
    }

    // One bounded step per non-emergency consult keeps a trim from being a
    // hitch; the emergency pass over the ceiling ignores the cap.
    uint64_t budget = plan.target_trim_bytes;
    if (plan.state != CommitValveState::kOverLimit && config.max_trim_bytes_per_pass != 0 &&
        budget > config.max_trim_bytes_per_pass) {
        budget = config.max_trim_bytes_per_pass;
    }

    std::vector<CommitValveCandidate> ordered;
    ordered.reserve(candidates.size());
    for (const CommitValveCandidate& candidate : candidates) {
        if (candidate.bytes == 0 || CategoryRank(candidate.category) > max_rank) {
            continue;
        }
        ordered.push_back(candidate);
    }
    std::sort(ordered.begin(), ordered.end(),
              [](const CommitValveCandidate& left, const CommitValveCandidate& right) {
                  const uint32_t left_rank = CategoryRank(left.category);
                  const uint32_t right_rank = CategoryRank(right.category);
                  if (left_rank != right_rank) return left_rank < right_rank;
                  if (left.last_used_ms != right.last_used_ms) {
                      return left.last_used_ms < right.last_used_ms;
                  }
                  return left.id < right.id;
              });

    uint64_t remaining = budget;
    for (const CommitValveCandidate& candidate : ordered) {
        if (remaining == 0) {
            break;
        }
        uint64_t take = candidate.bytes;
        if (candidate.partial_allowed && take > remaining) {
            take = remaining;
        }
        if (take == 0) {
            continue;
        }
        CommitValveCandidate victim = candidate;
        victim.bytes = take;
        plan.victims.push_back(victim);
        plan.planned_trim_bytes += take;
        if (take >= remaining) {
            remaining = 0;
        } else {
            remaining -= take;
        }
    }

    plan.deferred = plan.planned_trim_bytes < plan.target_trim_bytes;
    plan.deferred_bytes = plan.deferred ? plan.target_trim_bytes - plan.planned_trim_bytes : 0;
    return plan;
}

std::string FormatCommitValveTrimLine(const CommitValvePlan& plan, uint64_t commit_bytes,
                                      uint64_t ceiling_bytes) {
    uint64_t cache_victims = 0;
    uint64_t staging_victims = 0;
    uint64_t shadow_victims = 0;
    for (const CommitValveCandidate& victim : plan.victims) {
        switch (victim.category) {
            case CommitValveCategory::kCache: cache_victims += 1; break;
            case CommitValveCategory::kStaging: staging_victims += 1; break;
            case CommitValveCategory::kSpillableShadow: shadow_victims += 1; break;
        }
    }
    char line[320] = {};
    std::snprintf(line, sizeof(line),
                  "trim state=%s target=%llu planned=%llu deferred=%llu cache_victims=%llu "
                  "staging_victims=%llu shadow_victims=%llu commit=%llu ceiling=%llu",
                  CommitValveStateName(plan.state),
                  static_cast<unsigned long long>(plan.target_trim_bytes),
                  static_cast<unsigned long long>(plan.planned_trim_bytes),
                  static_cast<unsigned long long>(plan.deferred_bytes),
                  static_cast<unsigned long long>(cache_victims),
                  static_cast<unsigned long long>(staging_victims),
                  static_cast<unsigned long long>(shadow_victims),
                  static_cast<unsigned long long>(commit_bytes),
                  static_cast<unsigned long long>(ceiling_bytes));
    return std::string(line);
}

CommitValve::CommitValve(const CommitValveConfig& config) : config_(config) {}

void CommitValve::Configure(const CommitValveConfig& config) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config;
}

CommitValveConfig CommitValve::GetConfig() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

void CommitValve::SetLogSink(LogSink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    sink_ = std::move(sink);
}

CommitValvePlan CommitValve::Consult(uint64_t commit_bytes,
                                     const std::vector<CommitValveCandidate>& candidates) {
    std::string line;
    LogSink sink;
    CommitValvePlan plan;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.checks += 1;
        plan = PlanCommitValve(commit_bytes, config_, candidates);
        if (plan.refused) {
            stats_.refusals += 1;
        }
        if (!plan.victims.empty()) {
            stats_.trims += 1;
            stats_.victims_trimmed += plan.victims.size();
            stats_.trimmed_bytes += plan.planned_trim_bytes;
            line = FormatCommitValveTrimLine(plan, commit_bytes, config_.ceiling_bytes);
        }
        if (plan.deferred) {
            stats_.deferred_trims += 1;
            stats_.deferred_bytes += plan.deferred_bytes;
        }
        sink = sink_;
    }
    // The line is emitted outside the lock so a sink may call back into the
    // valve or block on its own I/O without holding anything.
    if (!line.empty()) {
        if (sink) {
            sink(line);
        } else {
            std::fprintf(stderr, "[Blackwall][commit-valve] %s\n", line.c_str());
        }
    }
    return plan;
}

CommitValveStats CommitValve::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}


// ---------------------------------------------------------------------------
// Memory budget metrics and generic VRAM-band budgets (issue #582)
// ---------------------------------------------------------------------------

const char* VramBandName(VramBand band) noexcept {
    switch (band) {
        case VramBand::kUnder4GiB: return "under-4gib";
        case VramBand::k4To6GiB: return "4to6gib";
        case VramBand::k6To10GiB: return "6to10gib";
        case VramBand::k10To16GiB: return "10to16gib";
        case VramBand::k16GiBPlus: return "16gib-plus";
    }
    return "under-4gib";
}

VramBand ClassifyVramBand(uint64_t dedicated_vram_bytes) noexcept {
    if (dedicated_vram_bytes >= kMemoryBudgetBand16GiB) {
        return VramBand::k16GiBPlus;
    }
    if (dedicated_vram_bytes >= kMemoryBudgetBand10GiB) {
        return VramBand::k10To16GiB;
    }
    if (dedicated_vram_bytes >= kMemoryBudgetBand6GiB) {
        return VramBand::k6To10GiB;
    }
    if (dedicated_vram_bytes >= kMemoryBudgetBand4GiB) {
        return VramBand::k4To6GiB;
    }
    return VramBand::kUnder4GiB;
}

const char* MemoryBudgetStatusName(MemoryBudgetStatus status) noexcept {
    switch (status) {
        case MemoryBudgetStatus::kPass: return "pass";
        case MemoryBudgetStatus::kWarn: return "warn";
        case MemoryBudgetStatus::kFail: return "fail";
    }
    return "fail";
}

MemoryBudgetPolicy MemoryBudgetPolicyForBand(VramBand band) noexcept {
    MemoryBudgetPolicy policy;
    policy.band = band;
    policy.warn_permille = kMemoryBudgetWarnPermille;
    switch (band) {
        case VramBand::kUnder4GiB:
            policy.limits = {2ull * kMemoryBudgetGiB, 3ull * kMemoryBudgetGiB,
                             1ull * kMemoryBudgetGiB};
            break;
        case VramBand::k4To6GiB:
            policy.limits = {3ull * kMemoryBudgetGiB, 4ull * kMemoryBudgetGiB,
                             2ull * kMemoryBudgetGiB};
            break;
        case VramBand::k6To10GiB:
            policy.limits = {4ull * kMemoryBudgetGiB, 6ull * kMemoryBudgetGiB,
                             4ull * kMemoryBudgetGiB};
            break;
        case VramBand::k10To16GiB:
            policy.limits = {6ull * kMemoryBudgetGiB, 8ull * kMemoryBudgetGiB,
                             8ull * kMemoryBudgetGiB};
            break;
        case VramBand::k16GiBPlus:
            policy.limits = {8ull * kMemoryBudgetGiB, 12ull * kMemoryBudgetGiB,
                             12ull * kMemoryBudgetGiB};
            break;
    }
    return policy;
}

MemoryBudgetPolicy MemoryBudgetPolicyForDevice(uint64_t dedicated_vram_bytes) noexcept {
    return MemoryBudgetPolicyForBand(ClassifyVramBand(dedicated_vram_bytes));
}

MemoryBudgetStatus ClassifyMemoryBudget(uint64_t used_bytes, uint64_t limit_bytes,
                                        uint32_t warn_permille) noexcept {
    if (limit_bytes == 0) {
        return used_bytes == 0 ? MemoryBudgetStatus::kPass : MemoryBudgetStatus::kFail;
    }
    if (warn_permille > 1000) {
        warn_permille = 1000;
    }
    // Integer arithmetic that cannot overflow the product of two 64-bit values:
    // the whole part and the remainder are scaled separately.
    const uint64_t warn_limit = (limit_bytes / 1000ull) * warn_permille +
                                ((limit_bytes % 1000ull) * warn_permille) / 1000ull;
    if (used_bytes > limit_bytes) {
        return MemoryBudgetStatus::kFail;
    }
    if (used_bytes > warn_limit) {
        return MemoryBudgetStatus::kWarn;
    }
    return MemoryBudgetStatus::kPass;
}

MemoryBudgetMeasurement EvaluateMemoryBudget(const MemoryBudgetUsage& usage,
                                             const MemoryBudgetPolicy& policy) noexcept {
    MemoryBudgetMeasurement measurement;
    measurement.band = policy.band;
    measurement.limits = policy.limits;
    measurement.rss_bytes = std::max(usage.rss_bytes, usage.peak_rss_bytes);
    measurement.commit_bytes = std::max(usage.commit_bytes, usage.peak_commit_bytes);
    measurement.tracked_gpu_bytes =
        std::max(usage.tracked_gpu_bytes, usage.peak_tracked_gpu_bytes);
    measurement.rss =
        ClassifyMemoryBudget(measurement.rss_bytes, policy.limits.rss_bytes, policy.warn_permille);
    measurement.commit = ClassifyMemoryBudget(measurement.commit_bytes, policy.limits.commit_bytes,
                                              policy.warn_permille);
    measurement.gpu = ClassifyMemoryBudget(measurement.tracked_gpu_bytes, policy.limits.gpu_bytes,
                                           policy.warn_permille);
    measurement.overall = std::max({measurement.rss, measurement.commit, measurement.gpu});
    return measurement;
}

// ---------------------------------------------------------------------------
// Issue #1078: dynamic 4-class VRAM budgeter
// ---------------------------------------------------------------------------

bool VramDynamicBudgetFromValue(const char* value) {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

namespace {

void SplitVramClassCaps(uint64_t total, uint64_t caps[kVramBudgetClassCount]) noexcept {
    const uint64_t eighth = total / 8ull;
    const uint64_t remainder = total % 8ull;
    caps[static_cast<size_t>(VramBudgetClass::kCache)] = eighth;
    caps[static_cast<size_t>(VramBudgetClass::kPlaceable)] = total / 4ull;
    caps[static_cast<size_t>(VramBudgetClass::kTitleDemand)] =
        eighth * 3ull + (remainder * 3ull) / 8ull;
    caps[static_cast<size_t>(VramBudgetClass::kRequired)] =
        total - caps[static_cast<size_t>(VramBudgetClass::kCache)] -
        caps[static_cast<size_t>(VramBudgetClass::kPlaceable)] -
        caps[static_cast<size_t>(VramBudgetClass::kTitleDemand)];
}

}  // namespace

VramClassBudgetPolicy VramClassBudgetPolicyForBand(VramBand band) noexcept {
    VramClassBudgetPolicy policy;
    policy.band = band;
    policy.total_bytes = MemoryBudgetPolicyForBand(band).limits.gpu_bytes;
    policy.margin_permille = blackwall::kVramBudgetDefaultMarginPermille;
    SplitVramClassCaps(policy.total_bytes, policy.class_cap_bytes);
    return policy;
}

VramClassBudgetPolicy VramClassBudgetPolicyForDevice(uint64_t dedicated_vram_bytes) noexcept {
    return VramClassBudgetPolicyForBand(ClassifyVramBand(dedicated_vram_bytes));
}

DynamicVramBudgeter::DynamicVramBudgeter() : tracker_() {
    Configure(VramClassBudgetPolicyForBand(VramBand::kUnder4GiB));
}

DynamicVramBudgeter::DynamicVramBudgeter(const VramClassBudgetPolicy& policy,
                                         blackwall::VramBudgetOptions options)
    : tracker_(options) {
    Configure(policy, options);
}

blackwall::VramBudgetOptions DynamicVramBudgeter::EffectiveOptionsLocked() const {
    blackwall::VramBudgetOptions effective = options_;
    if (policy_.total_bytes != 0) {
        effective.hard_ceiling_bytes = policy_.total_bytes;
    }
    return effective;
}

void DynamicVramBudgeter::Configure(const VramClassBudgetPolicy& policy,
                                   blackwall::VramBudgetOptions options) {
    std::lock_guard<std::mutex> lock(mutex_);
    policy_ = policy;
    options_ = options;
    if (policy_.margin_permille != 0 && options_.margin_permille ==
                                          blackwall::kVramBudgetDefaultMarginPermille) {
        // The band policy carries the default margin; an explicit option wins.
        options_.margin_permille = policy_.margin_permille;
    }
    tracker_.Configure(last_info_, EffectiveOptionsLocked());
}

void DynamicVramBudgeter::ConfigureForBand(VramBand band,
                                           blackwall::VramBudgetOptions options) {
    Configure(VramClassBudgetPolicyForBand(band), options);
}

void DynamicVramBudgeter::ConfigureForDevice(uint64_t dedicated_vram_bytes,
                                            blackwall::VramBudgetOptions options) {
    Configure(VramClassBudgetPolicyForDevice(dedicated_vram_bytes), options);
}

VramClassBudgetPolicy DynamicVramBudgeter::Policy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return policy_;
}

blackwall::VramBudgetOptions DynamicVramBudgeter::Options() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return EffectiveOptionsLocked();
}

void DynamicVramBudgeter::FillSnapshotLocked(uint64_t frame) {
    cached_.frame = frame;
    cached_.valid = true;
    cached_.band = policy_.band;
    cached_.limit_bytes = tracker_.LimitBytes();
    cached_.used_bytes = 0;
    cached_.required_bytes = 0;
    cached_.evictable_bytes = 0;
    for (size_t i = 0; i < kVramBudgetClassCount; ++i) {
        cached_.used_by_class[i] =
            tracker_.UsedBytes(static_cast<VramBudgetClass>(i));
        cached_.used_bytes += cached_.used_by_class[i];
    }
    cached_.required_bytes =
        cached_.used_by_class[static_cast<size_t>(VramBudgetClass::kRequired)];
    cached_.evictable_bytes = cached_.used_bytes - cached_.required_bytes;
    cached_.over_budget_bytes =
        cached_.used_bytes > cached_.limit_bytes
            ? cached_.used_bytes - cached_.limit_bytes
            : 0ull;
    SplitVramClassCaps(cached_.limit_bytes, cached_.cap_by_class);
}

VramDynamicBudgetSnapshot DynamicVramBudgeter::BeginFrame(
    uint64_t frame_index, const blackwall::VramBudgetInfo& info) {
    std::lock_guard<std::mutex> lock(mutex_);
    last_info_ = info;
    tracker_.Configure(info, EffectiveOptionsLocked());
    FillSnapshotLocked(frame_index);
    return cached_;
}

VramDynamicBudgetSnapshot DynamicVramBudgeter::Query() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ++query_count_;
    return cached_;
}

blackwall::VramBudgetPlan DynamicVramBudgeter::Plan(VramBudgetClass cls,
                                                   uint64_t bytes) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tracker_.Plan(cls, bytes);
}

blackwall::VramBudgetPlan DynamicVramBudgeter::Reserve(VramBudgetClass cls, uint64_t id,
                                                      uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    blackwall::VramBudgetPlan plan = tracker_.Reserve(cls, id, bytes);
    if (cached_.valid) FillSnapshotLocked(cached_.frame);
    return plan;
}

bool DynamicVramBudgeter::Release(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool released = tracker_.Release(id);
    if (released && cached_.valid) FillSnapshotLocked(cached_.frame);
    return released;
}

blackwall::VramBudgetPlan DynamicVramBudgeter::PlanReclaim(
    VramBudgetClass highest_evictable) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tracker_.PlanReclaim(highest_evictable);
}

blackwall::VramBudgetPlan DynamicVramBudgeter::Reclaim(
    VramBudgetClass highest_evictable) {
    std::lock_guard<std::mutex> lock(mutex_);
    blackwall::VramBudgetPlan plan = tracker_.Reclaim(highest_evictable);
    if (cached_.valid) FillSnapshotLocked(cached_.frame);
    return plan;
}

uint64_t DynamicVramBudgeter::UsedBytes(VramBudgetClass cls) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tracker_.UsedBytes(cls);
}

uint64_t DynamicVramBudgeter::UsedBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tracker_.UsedBytes();
}

uint64_t DynamicVramBudgeter::LimitBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tracker_.LimitBytes();
}

size_t DynamicVramBudgeter::ReservationCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tracker_.ReservationCount();
}

uint64_t DynamicVramBudgeter::QueryCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return query_count_;
}

// ---------------------------------------------------------------------------
// The spare-heap trimmer (issue #752)
// ---------------------------------------------------------------------------

const char* SpareHeapPoolName(SpareHeapPool pool) noexcept {
    switch (pool) {
        case SpareHeapPool::kVramSlabs: return "vram-slabs";
        case SpareHeapPool::kTextureBlocks: return "texture-blocks";
        case SpareHeapPool::kShadowSlabs: return "shadow-slabs";
        case SpareHeapPool::kConstantBuffers: return "constant-buffers";
    }
    return "vram-slabs";
}

bool SpareHeapTrimSwitchIsOn(const char* value) noexcept {
    if (!value) return false;
    return value[0] == '1' && value[1] == '\0';
}

uint64_t SpareHeapTrimCardTargetBytes(uint64_t dedicated_vram_bytes) noexcept {
    const MemoryBudgetPolicy policy = MemoryBudgetPolicyForDevice(dedicated_vram_bytes);
    const uint64_t limit = policy.limits.gpu_bytes;
    const uint64_t permille = policy.warn_permille;
    // The same integer form ClassifyMemoryBudget uses for its warn threshold,
    // so the target and the warn status are the same figure.
    return (limit / 1000ull) * permille + ((limit % 1000ull) * permille) / 1000ull;
}

const char* SpareHeapTrimGateName(SpareHeapTrimGate gate) noexcept {
    switch (gate) {
        case SpareHeapTrimGate::kRan: return "ran";
        case SpareHeapTrimGate::kDisabled: return "disabled";
        case SpareHeapTrimGate::kInterval: return "interval";
        case SpareHeapTrimGate::kBelowTarget: return "below-target";
    }
    return "disabled";
}

std::string FormatSpareHeapTrimLine(const SpareHeapTrimResult& result,
                                    const SpareHeapTrimStats& stats, uint64_t usage_bytes,
                                    uint64_t card_target_bytes) {
    const auto u = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    const auto per_pool = [&result](SpareHeapPool pool) {
        return static_cast<unsigned long long>(
            result.bytes_returned[static_cast<size_t>(pool)]);
    };
    char line[400];
    std::snprintf(
        line, sizeof(line),
        "gate=%s usage=%llu target=%llu vram=%llu texture=%llu shadow=%llu cbv=%llu "
        "total=%llu trimmed=%llu active=%llu passes=%llu skipped=%llu "
        "skipped_target=%llu skipped_interval=%llu skipped_off=%llu",
        SpareHeapTrimGateName(result.gate), u(usage_bytes), u(card_target_bytes),
        per_pool(SpareHeapPool::kVramSlabs), per_pool(SpareHeapPool::kTextureBlocks),
        per_pool(SpareHeapPool::kShadowSlabs), per_pool(SpareHeapPool::kConstantBuffers),
        u(result.bytes_total), u(result.pools_trimmed), u(result.pools_skipped_active),
        u(stats.passes), u(stats.passes_skipped), u(stats.skipped_below_target),
        u(stats.skipped_interval), u(stats.skipped_disabled));
    return std::string(line);
}

SpareHeapTrimmer::SpareHeapTrimmer(const SpareHeapTrimConfig& config) : config_(config) {}

void SpareHeapTrimmer::Configure(const SpareHeapTrimConfig& config) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config;
}

SpareHeapTrimConfig SpareHeapTrimmer::GetConfig() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

void SpareHeapTrimmer::SetLogSink(LogSink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    sink_ = std::move(sink);
}

void SpareHeapTrimmer::NotePoolTouched(SpareHeapPool pool, uint64_t now_ms) {
    const size_t index = static_cast<size_t>(pool);
    if (index >= kSpareHeapPoolCount) return;
    std::lock_guard<std::mutex> lock(mutex_);
    last_touched_ms_[index] = now_ms;
    pool_touched_[index] = true;
}

SpareHeapTrimResult SpareHeapTrimmer::Tick(uint64_t now_ms, uint64_t usage_bytes,
                                           const std::vector<SpareHeapPoolProbe>& pools) {
    SpareHeapTrimResult result;
    std::string line;
    LogSink sink;
    // Issue #1063: snapshot the probes under the trimmer's mutex and call
    // their callbacks after the lock is released. A probe that reads back
    // into the trimmer (or blocks on another pool lock) must not deadlock
    // against Tick, and the mutex only guards the trimmer's own state.
    struct SelectedProbe {
        size_t index = 0;
        SpareHeapPoolProbe probe;
    };
    std::vector<SelectedProbe> selected;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.ticks += 1;
        if (!config_.enabled) {
            result.gate = SpareHeapTrimGate::kDisabled;
        } else if (has_ticked_ && now_ms >= last_tick_ms_ &&
                   now_ms - last_tick_ms_ < config_.tick_interval_ms) {
            result.gate = SpareHeapTrimGate::kInterval;
        } else {
            // The interval gate opened, so this tick sets the cadence whether
            // or not the card is at its target.
            has_ticked_ = true;
            last_tick_ms_ = now_ms;
            if (config_.card_target_bytes == 0 || usage_bytes < config_.card_target_bytes) {
                result.gate = SpareHeapTrimGate::kBelowTarget;
            } else {
                result.gate = SpareHeapTrimGate::kRan;
                result.ran = true;
                stats_.passes += 1;
                for (const SpareHeapPoolProbe& probe : pools) {
                    const size_t index = static_cast<size_t>(probe.pool);
                    if (index >= kSpareHeapPoolCount) continue;
                    const bool idle =
                        !pool_touched_[index] ||
                        (now_ms >= last_touched_ms_[index] &&
                         now_ms - last_touched_ms_[index] >= config_.idle_age_ms);
                    if (!idle) {
                        result.pools_skipped_active += 1;
                        stats_.pools_skipped_active += 1;
                        continue;
                    }
                    selected.push_back(SelectedProbe{index, probe});
                }
            }
        }
        switch (result.gate) {
            case SpareHeapTrimGate::kDisabled:
                stats_.skipped_disabled += 1;
                stats_.passes_skipped += 1;
                break;
            case SpareHeapTrimGate::kInterval:
                stats_.skipped_interval += 1;
                stats_.passes_skipped += 1;
                break;
            case SpareHeapTrimGate::kBelowTarget:
                stats_.skipped_below_target += 1;
                stats_.passes_skipped += 1;
                break;
            case SpareHeapTrimGate::kRan:
                break;
        }
    }
    for (SelectedProbe& entry : selected) {
        const SpareHeapPoolProbe& probe = entry.probe;
        const uint64_t spare =
            probe.spare_reading ? probe.spare_reading() : probe.spare_bytes;
        if (spare == 0 || !probe.trim) continue;
        const uint64_t returned = probe.trim();
        result.bytes_returned[entry.index] += returned;
        result.bytes_total += returned;
        result.pools_trimmed += 1;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t index = 0; index < kSpareHeapPoolCount; ++index) {
            stats_.bytes_returned[index] += result.bytes_returned[index];
        }
        stats_.bytes_total += result.bytes_total;
        stats_.pools_trimmed += result.pools_trimmed;
        if (result.gate == SpareHeapTrimGate::kRan &&
            (result.bytes_total != 0 || result.pools_skipped_active != 0)) {
            line = FormatSpareHeapTrimLine(result, stats_, usage_bytes,
                                           config_.card_target_bytes);
        }
        sink = sink_;
    }
    // The line is emitted outside the lock so a sink may call back into the
    // trimmer or block on its own I/O without holding anything.
    if (!line.empty()) {
        if (sink) {
            sink(line);
        } else {
            std::fprintf(stderr, "[Blackwall][spare-trim] %s\n", line.c_str());
        }
    }
    return result;
}

SpareHeapTrimStats SpareHeapTrimmer::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

}  // namespace blackwall::gpu
