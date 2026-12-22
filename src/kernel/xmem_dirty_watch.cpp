// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/kernel/xmem_dirty_watch.h"
#include "blackwall/core/memory_hotspots.h"
#include "blackwall/kernel/xmem_page_bits.h"
#include "blackwall/loader/console_insn.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace blackwall {

namespace {

// The ranges a guest allocator armed the watch for (issue #847), keyed by base
// and size. Portable bookkeeping: the table is the same on every host because
// it holds no host page and is never protected.
struct RegisteredRangeTable {
    std::mutex mutex;
    std::set<std::pair<uint64_t, uint64_t>> ranges;
};

RegisteredRangeTable& RegisteredRanges() {
    static RegisteredRangeTable table;
    return table;
}

#if defined(_WIN32)

// The granularity of the host's page protection, which is the granularity the
// fault reports: the console's 64 KiB frame is sixteen of these, so a caller
// asks for its own page size and the watch answers per protection page.
constexpr size_t kWatchPageBytes = 4096;

// F80: the watch is striped over 64 address shards of 64 MiB each, the same
// striping the GPU side's dirty journal uses. Every shard keeps its own mutex
// and its own journal of watched pages, so two threads writing two stripes
// apart take two locks and never meet, and the exception handler takes only
// the lock of the page it answers. The shard of a page is its address divided
// by 64 MiB, modulo the shard count.
constexpr uint32_t kWatchShardCount = 64;
constexpr uintptr_t kWatchShardBytes = 64ull * 1024ull * 1024ull;

struct WatchedPage {
    uint64_t token = 0;
    uint32_t index = 0;
    DWORD original_protection = PAGE_READWRITE;
    bool dirty = false;
    // Issue #1013: how many live Watch calls cover this page. Overlapping
    // watches share one entry and one read-only protection, and the page stays
    // watched until the last of them unwatches it.
    uint32_t watch_count = 1;
};

// One address shard: the lock, the journal of the watched pages whose first
// byte lies in the shard's own 64 MiB, and the sparse PageBits index of the
// pages written since the last take. The index is what makes a take proportional
// to the dirty pages instead of every watched page: the fault handler sets one
// bit, and TakeDirty walks only the set bits of the shard's radix table.
struct WatchShard {
    std::mutex mutex;
    std::map<uintptr_t, WatchedPage> pages;
    PageBits dirty;
};

std::array<WatchShard, kWatchShardCount>& WatchShards() {
    static std::array<WatchShard, kWatchShardCount> shards;
    return shards;
}

uint32_t ShardIndexOf(uintptr_t page) {
    return static_cast<uint32_t>((page / kWatchShardBytes) % kWatchShardCount);
}

// Issue #1014: the watch is linked into every module of the process, so its
// registered ranges and its telemetry counters live in one named mapping keyed
// by the process id. The watched page tables stay near their own module's
// exception handler; the control and counters are what every module reads.
constexpr uint32_t kSharedWatchMaxRanges = 4096;

struct SharedWatchRange {
    uint64_t base = 0;
    uint64_t size = 0;
    uint32_t occupied = 0;
    uint32_t reserved = 0;
};

struct SharedWatchBlock {
    volatile LONG lock;
    uint32_t registered_count;
    uint32_t reserved;
    SharedWatchRange ranges[kSharedWatchMaxRanges];
    volatile LONG64 faults;
    volatile LONG64 rejected_faults;
    volatile LONG64 page_failures;
    volatile LONG64 protected_ranges;
    volatile LONG64 watched_bytes;
    volatile LONG64 watched_pages;
    uint32_t shard_pages[kWatchShardCount];
};

SharedWatchBlock* SharedWatchBlockForProcess() {
    static SharedWatchBlock* block = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallXMemDirtyWatch-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedWatchBlock), name.c_str());
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedWatchBlock));
            if (view != nullptr) {
                block = static_cast<SharedWatchBlock*>(view);
            }
        }
    });
    static SharedWatchBlock local{};
    return block != nullptr ? block : &local;
}

void LockSharedWatch(SharedWatchBlock& block) {
    while (InterlockedCompareExchange(&block.lock, 1, 0) != 0) {
        YieldProcessor();
    }
}

void UnlockSharedWatch(SharedWatchBlock& block) { InterlockedExchange(&block.lock, 0); }

void AddWatchCounter(volatile LONG64* field, uint64_t delta) {
    InterlockedExchangeAdd64(field, static_cast<LONG64>(delta));
}

uint64_t LoadWatchCounter(volatile LONG64* field) {
    return static_cast<uint64_t>(InterlockedCompareExchange64(field, 0, 0));
}

void NoteWatchedPageAdded(uint32_t shard_index) {
    SharedWatchBlock& block = *SharedWatchBlockForProcess();
    LockSharedWatch(block);
    InterlockedIncrement64(&block.watched_pages);
    if (shard_index < kWatchShardCount) {
        ++block.shard_pages[shard_index];
    }
    UnlockSharedWatch(block);
}

void NoteWatchedPageRemoved(uint32_t shard_index) {
    SharedWatchBlock& block = *SharedWatchBlockForProcess();
    LockSharedWatch(block);
    if (InterlockedCompareExchange64(&block.watched_pages, 0, 0) > 0) {
        InterlockedDecrement64(&block.watched_pages);
    }
    if (shard_index < kWatchShardCount && block.shard_pages[shard_index] > 0) {
        --block.shard_pages[shard_index];
    }
    UnlockSharedWatch(block);
}

void AddFaultCount() {
    AddWatchCounter(&SharedWatchBlockForProcess()->faults, 1);
}

void AddRejectedFaultCount() {
    AddWatchCounter(&SharedWatchBlockForProcess()->rejected_faults, 1);
}

void AddPageFailureCount() {
    AddWatchCounter(&SharedWatchBlockForProcess()->page_failures, 1);
}

void AddProtectedRangeCount() {
    AddWatchCounter(&SharedWatchBlockForProcess()->protected_ranges, 1);
}

void AddWatchedBytes(uint64_t bytes) {
    AddWatchCounter(&SharedWatchBlockForProcess()->watched_bytes, bytes);
}

// The installation of the exception handler is once for the process, and it
// is guarded by its own lock so a `Watch` inside one shard does not hold
// every shard's lock while it installs.
std::mutex& HandlerMutex() {
    static std::mutex mutex;
    return mutex;
}

uintptr_t PageBase(uintptr_t address) {
    return address & ~(static_cast<uintptr_t>(kWatchPageBytes) - 1);
}

// Issue #1013: the protection a handled write fault gives the page it answers.
// The watch took the page to PAGE_READONLY from `original`, so the page goes
// back to what `original` allowed, with write access: a page whose original
// protection already carried a write class keeps that class exactly, so an
// execute-write or write-copy page is not flattened to PAGE_READWRITE, and a
// page that was read-only or execute-read keeps its execute class. A guard bit
// on the original protection was consumed by the access that armed it, so it
// is not put back.
DWORD WritableProtectionFor(DWORD original) {
    const DWORD base = original & 0xFFu;
    switch (base) {
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY:
            return original & ~static_cast<DWORD>(PAGE_GUARD);
        case PAGE_EXECUTE_READ:
        case PAGE_EXECUTE:
            return PAGE_EXECUTE_READWRITE;
        default:
            return PAGE_READWRITE;
    }
}

// Issue #1013: a handled write fault takes one page from the watch's read-only
// to writable, so a cached region answer that still says read-only is stale
// and the permission epoch has to move. The epoch is an atomic on a page every
// module shares, and a title that writes a region faults once per 4 KiB page of
// it, so the handler batches the bump: the first fault after the last bump
// moves the epoch and the rest of that burst ride on it. Every other site that
// protects or releases watched pages - Watch, Unwatch, Forget and TakeDirty -
// bumps the epoch itself and clears the pending flag, so a burst that follows
// one of them bumps the epoch once more.
std::atomic<bool>& WritableEpochPending() {
    static std::atomic<bool> pending{false};
    return pending;
}

// The batched bump the fault handler uses: one bump per write burst.
void InvalidatePermissionCacheOnce() {
    if (!WritableEpochPending().exchange(true, std::memory_order_acq_rel)) {
        blackwall::console_insn::InvalidatePermissionCache();
    }
}

// The unbatched bump for a protection change the caller just made: the epoch
// moves now and the next write burst bumps once more of its own.
void InvalidatePermissionCacheNow() {
    WritableEpochPending().store(false, std::memory_order_release);
    blackwall::console_insn::InvalidatePermissionCache();
}

// The handler answers a write to a page the watch holds: the page is marked,
// made writable for the thread that faulted, and the instruction retried.
// Every other fault is passed on untouched, so the runner's own crash paths
// still see theirs. The lock it takes is the one shard the faulting page
// belongs to, and no other.
LONG CALLBACK WatchHandler(PEXCEPTION_POINTERS info) {
    if (!info || !info->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    EXCEPTION_RECORD* record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // ExceptionInformation[0] is the access kind: 0 reads, 1 writes,
    // 8 execution. Only a write is the watch's business.
    if (record->ExceptionInformation[0] != 1) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const uintptr_t page = PageBase(static_cast<uintptr_t>(record->ExceptionInformation[1]));
    WatchShard& shard = WatchShards()[ShardIndexOf(page)];
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto it = shard.pages.find(page);
        if (it == shard.pages.end()) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        // Issue #1013: the page is made writable first and recorded only once
        // the host accepted the protection. A VirtualProtect that fails leaves
        // the page as it was - the guest could not write it - so the fault is
        // not the watch's, it passes on as it would have, and the journal is
        // not told about a write that never landed. The protection the page
        // gets is the one its original protection allowed plus write access,
        // not a flat PAGE_READWRITE.
        DWORD previous = 0;
        const DWORD writable = WritableProtectionFor(it->second.original_protection);
        if (!VirtualProtect(reinterpret_cast<void*>(page), kWatchPageBytes, writable, &previous)) {
            AddRejectedFaultCount();
            return EXCEPTION_CONTINUE_SEARCH;
        }
        it->second.dirty = true;
        shard.dirty.Set(static_cast<uint64_t>(page));
        // A page that was already writable was not transitioned by this fault,
        // so no cached answer went stale and the epoch is left alone.
        if (previous != writable) {
            InvalidatePermissionCacheOnce();
        }
        AddFaultCount();
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

std::atomic<bool>& HandlerInstalled() {
    static std::atomic<bool> installed{false};
    return installed;
}

// Installs the handler once. The caller holds `HandlerMutex`, so the handler
// is never added twice.
bool InstallHandlerLocked() {
    if (HandlerInstalled().load(std::memory_order_acquire)) {
        return true;
    }
    if (!AddVectoredExceptionHandler(1, WatchHandler)) {
        return false;
    }
    HandlerInstalled().store(true, std::memory_order_release);
    return true;
}

#endif  // _WIN32

}  // namespace

XMemDirtyPageWatch& XMemDirtyPageWatch::Instance() {
    static XMemDirtyPageWatch watch;
    return watch;
}

bool XMemDirtyPageWatch::Supported() noexcept {
#if defined(_WIN32)
    return true;
#else
    return false;
#endif
}

Status XMemDirtyPageWatch::Watch(void* address, size_t bytes, uint64_t token, uint32_t index) {
#if defined(_WIN32)
    if (!address || bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A watched range needs an address and a size");
    }
    const uintptr_t address_value = reinterpret_cast<uintptr_t>(address);
    // A range whose last byte would wrap past the top of the address space
    // cannot be watched: `address + bytes - 1` overflows uintptr_t.
    if (bytes - 1 > UINTPTR_MAX - address_value) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The watched range wraps past the top of the address space");
    }
    const uintptr_t first = PageBase(address_value);
    const uintptr_t last = PageBase(address_value + bytes - 1) + kWatchPageBytes;
    // A range whose page span collapses back to at or below its first page
    // overflowed past the top page and cannot be watched.
    if (last <= first) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The watched range overflows past the top page");
    }
    // The pages of the range are grouped by the shard they belong to, so each
    // shard's lock is taken once and only over its own pages.
    std::array<std::vector<uintptr_t>, kWatchShardCount> per_shard;
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        per_shard[ShardIndexOf(page)].push_back(page);
    }
    {
        std::lock_guard<std::mutex> lock(HandlerMutex());
        if (!InstallHandlerLocked()) {
            return Status::Error(StatusCode::DeviceError, "The dirty-page exception handler could not be installed");
        }
    }
    // Protected first, recorded second: a page that cannot be protected never
    // becomes an entry, and an entry is never left on an unprotected page. A
    // failure rolls the whole call back - the pages every shard already
    // protected go back to the protection they had, and the entry is erased
    // for every page this call inserted.
    //
    // An already-watched page keeps the entry it had: Watch does not replace
    // its token, index, original_protection or dirty flag, so a successful
    // Watch over a page watched earlier leaves that earlier watch intact and
    // owns only the pages that had no entry yet. Issue #1013: an overlapping
    // Watch counts one more holder on that entry instead, so the page stays
    // watched read-only until the last holder unwatches it. Rollback therefore
    // erases only the entries this call inserted (DonePage::inserted) and drops
    // one holder from the entries it found; a pre-existing entry keeps its
    // metadata and goes back to the watch's own read-only protection, so its
    // earlier watch keeps working even if a handled write had left the page
    // writable.
    struct DonePage {
        uint32_t shard_index;
        uintptr_t page;
        DWORD restore_protection;
        bool inserted;
    };
    std::vector<DonePage> done;
    done.reserve((last - first) / kWatchPageBytes);
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        if (per_shard[shard_index].empty()) {
            continue;
        }
        WatchShard& shard = WatchShards()[shard_index];
        std::lock_guard<std::mutex> lock(shard.mutex);
        for (uintptr_t page : per_shard[shard_index]) {
            DWORD previous = 0;
            if (!VirtualProtect(reinterpret_cast<void*>(page), kWatchPageBytes, PAGE_READONLY, &previous)) {
                // Roll back every page this call already protected: restore its
                // protection and erase the WatchedPage entry only when this call
                // inserted it, across shards 0..shard_index, taking each affected
                // shard's lock.
                //
                // Lock-order invariant: `done` is grouped by non-decreasing shard
                // index because the outer loop walks the shards in order, so the
                // failing shard's mutex (held above) is always the highest one
                // and the earlier shards are taken one at a time in ascending
                // order. No other path holds more than one shard mutex, so no two
                // calls can wait on each other in opposite order.
                uint32_t locked_shard = kWatchShardCount;
                for (const auto& done_page : done) {
                    if (done_page.shard_index != locked_shard) {
                        if (locked_shard != kWatchShardCount && locked_shard != shard_index) {
                            WatchShards()[locked_shard].mutex.unlock();
                        }
                        locked_shard = done_page.shard_index;
                        if (locked_shard != shard_index) {
                            WatchShards()[locked_shard].mutex.lock();
                        }
                    }
                    WatchShard& done_shard = WatchShards()[done_page.shard_index];
                    DWORD ignored = 0;
                    if (!VirtualProtect(reinterpret_cast<void*>(done_page.page), kWatchPageBytes,
                                        done_page.restore_protection, &ignored)) {
                        // A rollback that cannot restore a page is as visible as
                        // the protection failure that started it.
                        AddPageFailureCount();
                    }
                    if (done_page.inserted) {
                        done_shard.pages.erase(done_page.page);
                        done_shard.dirty.Clear(static_cast<uint64_t>(done_page.page));
                        NoteWatchedPageRemoved(done_page.shard_index);
                    } else {
                        // Issue #1013: this call counted one holder on an entry
                        // an earlier watch made. The rollback gives that holder
                        // back and leaves the earlier watch armed.
                        auto kept = done_shard.pages.find(done_page.page);
                        if (kept != done_shard.pages.end() && kept->second.watch_count > 1) {
                            --kept->second.watch_count;
                        }
                    }
                }
                if (locked_shard != kWatchShardCount && locked_shard != shard_index) {
                    WatchShards()[locked_shard].mutex.unlock();
                }
                AddPageFailureCount();
                // Issue #697: this call changed page protections and rolled them
                // back (or failed to), so a cached region answer is stale either
                // way and the permission epoch moves before the error returns.
                InvalidatePermissionCacheNow();
                return Status::Error(StatusCode::DeviceError, "A page of the watched range could not be protected");
            }
            bool inserted = false;
            auto existing = shard.pages.find(page);
            if (existing == shard.pages.end()) {
                WatchedPage entry;
                entry.token = token;
                entry.index = index;
                entry.original_protection = previous;
                entry.dirty = false;
                entry.watch_count = 1;
                shard.pages.emplace(page, entry);
                shard.dirty.Clear(static_cast<uint64_t>(page));
                NoteWatchedPageAdded(shard_index);
                inserted = true;
            } else {
                // Issue #1013: an overlapping watch shares the entry the first
                // watch made - its token, index, original protection and dirty
                // flag stay as they were - and only counts one more holder.
                ++existing->second.watch_count;
            }
            // A page this call inserted goes back to the protection it had
            // before; a page an earlier watch already held goes back to the
            // watch's own read-only protection, whatever this call saw.
            const DWORD restore = inserted ? previous : PAGE_READONLY;
            done.emplace_back(DonePage{shard_index, page, restore, inserted});
        }
    }
    // Issue #942: the range took the watch; count it beside the bytes the
    // protected host pages cover. A refused range returns above and leaves
    // these two counters untouched while PageFailureCount records the miss.
    AddProtectedRangeCount();
    AddWatchedBytes(bytes);
    // The watched pages just went read-only under every thread's feet.
    InvalidatePermissionCacheNow();
    return Status::Ok();
#else
    (void)address;
    (void)bytes;
    (void)token;
    (void)index;
    return Status::Error(StatusCode::NotImplemented, "The dirty-page watch needs Windows");
#endif
}

void XMemDirtyPageWatch::Unwatch(void* address, size_t bytes) noexcept {
#if defined(_WIN32)
    if (!address || bytes == 0) {
        return;
    }
    const uintptr_t address_value = reinterpret_cast<uintptr_t>(address);
    // The same wraparound guards as Watch: a range whose last byte wraps past
    // the top of the address space, or whose page span collapses past the top
    // page, names no valid pages and is ignored.
    if (bytes - 1 > UINTPTR_MAX - address_value) {
        return;
    }
    const uintptr_t first = PageBase(address_value);
    const uintptr_t last = PageBase(address_value + bytes - 1) + kWatchPageBytes;
    if (last <= first) {
        return;
    }
    // The pages of the range are grouped by shard, so each shard's lock is
    // taken once and only over its own pages.
    std::array<std::vector<uintptr_t>, kWatchShardCount> per_shard;
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        per_shard[ShardIndexOf(page)].push_back(page);
    }
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        if (per_shard[shard_index].empty()) {
            continue;
        }
        WatchShard& shard = WatchShards()[shard_index];
        std::lock_guard<std::mutex> lock(shard.mutex);
        for (uintptr_t page : per_shard[shard_index]) {
            auto it = shard.pages.find(page);
            if (it == shard.pages.end()) {
                continue;
            }
            // Issue #1013: an overlapping watch still holds this page, so only
            // the last holder takes it out of the watch and puts its original
            // protection back. A page another watch still holds stays
            // read-only and keeps its entry and dirty bit.
            if (it->second.watch_count > 1) {
                --it->second.watch_count;
                continue;
            }
            DWORD ignored = 0;
            VirtualProtect(reinterpret_cast<void*>(page), kWatchPageBytes,
                           it->second.original_protection, &ignored);
            shard.dirty.Clear(static_cast<uint64_t>(page));
            shard.pages.erase(it);
            NoteWatchedPageRemoved(shard_index);
        }
    }
    InvalidatePermissionCacheNow();
#else
    (void)address;
    (void)bytes;
#endif
}

Status XMemDirtyPageWatch::TakeDirty(uint64_t token, std::vector<uint32_t>& out_indices) {
    out_indices.clear();
#if defined(_WIN32)
    // One shard at a time: the walk holds a 64 MiB stripe's lock while it
    // collects and re-arms that stripe's pages, drops the lock, and moves to
    // the next stripe. A write landing in a stripe the walk has finished with
    // faults again there and belongs to the next answer, exactly as a write
    // landing after the whole take always has.
    uint64_t dirty_pages = 0;
    uint64_t protect_ns = 0;
    std::vector<uint64_t> dirty_page_bases;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        WatchShard& shard = WatchShards()[shard_index];
        std::lock_guard<std::mutex> lock(shard.mutex);
        // The sparse scan: only the pages whose bit the handler set are visited,
        // rather than every watched page of the shard.
        shard.dirty.CollectSetPages(dirty_page_bases);
        for (uint64_t page_base : dirty_page_bases) {
            shard.dirty.Clear(page_base);
            auto it = shard.pages.find(static_cast<uintptr_t>(page_base));
            if (it == shard.pages.end()) {
                continue;
            }
            WatchedPage& entry = it->second;
            if (entry.token != token || !entry.dirty) {
                if (entry.dirty) {
                    // Another token's write: keep its bit for that token's take.
                    shard.dirty.Set(page_base);
                }
                continue;
            }
            entry.dirty = false;
            // Re-armed before it is reported: a write that lands after this
            // point faults again and belongs to the next answer, so no write
            // is lost and none is reported twice.
            DWORD previous = 0;
            const uint64_t protect_start = MemoryHotspotNowNs();
            if (!VirtualProtect(reinterpret_cast<void*>(page_base), kWatchPageBytes, PAGE_READONLY, &previous)) {
                AddPageFailureCount();
            }
            protect_ns += MemoryHotspotNowNs() - protect_start;
            ++dirty_pages;
            out_indices.push_back(entry.index);
        }
    }
    // Issue #425: the take is the one place that knows how many pages of this
    // region were dirty since the last ask, so the per-region rate and the
    // re-arm cost are recorded here, once per take and never per page.
    if (dirty_pages != 0) {
        MemoryHotspotProfiler::Instance().RecordStall(MemoryStallKind::Protect, protect_ns);
        MemoryHotspotProfiler::Instance().RecordDirtyPages(
            token, dirty_pages, dirty_pages * static_cast<uint64_t>(kWatchPageBytes));
    }
    // The re-armed pages just went read-only under every thread's feet.
    InvalidatePermissionCacheNow();
    std::sort(out_indices.begin(), out_indices.end());
    out_indices.erase(std::unique(out_indices.begin(), out_indices.end()), out_indices.end());
    return Status::Ok();
#else
    (void)token;
    return Status::Error(StatusCode::NotImplemented, "The dirty-page watch needs Windows");
#endif
}

void XMemDirtyPageWatch::Forget(uint64_t token) noexcept {
#if defined(_WIN32)
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        WatchShard& shard = WatchShards()[shard_index];
        std::lock_guard<std::mutex> lock(shard.mutex);
        for (auto it = shard.pages.begin(); it != shard.pages.end();) {
            if (it->second.token == token) {
                DWORD ignored = 0;
                VirtualProtect(reinterpret_cast<void*>(it->first), kWatchPageBytes,
                               it->second.original_protection, &ignored);
                shard.dirty.Clear(static_cast<uint64_t>(it->first));
                it = shard.pages.erase(it);
                NoteWatchedPageRemoved(shard_index);
                continue;
            }
            ++it;
        }
    }
    // Every page the token held went back to its own protection.
    InvalidatePermissionCacheNow();
#else
    (void)token;
#endif
}

Status XMemDirtyPageWatch::RegisterRange(uint64_t base, uint64_t size) {
    if (base == 0 || size == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A registered watch range needs a base and a size");
    }
#if defined(_WIN32)
    SharedWatchBlock& block = *SharedWatchBlockForProcess();
    LockSharedWatch(block);
    for (uint32_t i = 0; i < kSharedWatchMaxRanges; ++i) {
        if (block.ranges[i].occupied != 0 && block.ranges[i].base == base &&
            block.ranges[i].size == size) {
            UnlockSharedWatch(block);
            return Status::Ok();
        }
    }
    bool stored = false;
    for (uint32_t i = 0; i < kSharedWatchMaxRanges; ++i) {
        if (block.ranges[i].occupied == 0) {
            block.ranges[i].base = base;
            block.ranges[i].size = size;
            block.ranges[i].occupied = 1;
            ++block.registered_count;
            stored = true;
            break;
        }
    }
    UnlockSharedWatch(block);
    if (!stored) {
        return Status::Error(StatusCode::OutOfMemory,
                             "The shared dirty watch has no room for that range");
    }
    return Status::Ok();
#else
    RegisteredRangeTable& table = RegisteredRanges();
    std::lock_guard<std::mutex> lock(table.mutex);
    table.ranges.emplace(base, size);
    return Status::Ok();
#endif
}

void XMemDirtyPageWatch::UnregisterRange(uint64_t base, uint64_t size) noexcept {
#if defined(_WIN32)
    SharedWatchBlock& block = *SharedWatchBlockForProcess();
    LockSharedWatch(block);
    for (uint32_t i = 0; i < kSharedWatchMaxRanges; ++i) {
        if (block.ranges[i].occupied != 0 && block.ranges[i].base == base &&
            block.ranges[i].size == size) {
            block.ranges[i] = SharedWatchRange{};
            if (block.registered_count > 0) {
                --block.registered_count;
            }
            break;
        }
    }
    UnlockSharedWatch(block);
#else
    RegisteredRangeTable& table = RegisteredRanges();
    std::lock_guard<std::mutex> lock(table.mutex);
    table.ranges.erase(std::make_pair(base, size));
#endif
}

bool XMemDirtyPageWatch::IsRangeRegistered(uint64_t base, uint64_t size) const {
#if defined(_WIN32)
    SharedWatchBlock& block = *SharedWatchBlockForProcess();
    LockSharedWatch(block);
    bool found = false;
    for (uint32_t i = 0; i < kSharedWatchMaxRanges; ++i) {
        if (block.ranges[i].occupied != 0 && block.ranges[i].base == base &&
            block.ranges[i].size == size) {
            found = true;
            break;
        }
    }
    UnlockSharedWatch(block);
    return found;
#else
    RegisteredRangeTable& table = RegisteredRanges();
    std::lock_guard<std::mutex> lock(table.mutex);
    return table.ranges.find(std::make_pair(base, size)) != table.ranges.end();
#endif
}

size_t XMemDirtyPageWatch::RegisteredRangeCount() const {
#if defined(_WIN32)
    SharedWatchBlock& block = *SharedWatchBlockForProcess();
    LockSharedWatch(block);
    const size_t count = block.registered_count;
    UnlockSharedWatch(block);
    return count;
#else
    RegisteredRangeTable& table = RegisteredRanges();
    std::lock_guard<std::mutex> lock(table.mutex);
    return table.ranges.size();
#endif
}

size_t XMemDirtyPageWatch::WatchedPageCount() const {
#if defined(_WIN32)
    SharedWatchBlock& block = *SharedWatchBlockForProcess();
    LockSharedWatch(block);
    const size_t count = static_cast<size_t>(
        InterlockedCompareExchange64(&block.watched_pages, 0, 0));
    UnlockSharedWatch(block);
    return count;
#else
    return 0;
#endif
}

size_t XMemDirtyPageWatch::WatchedPageCountFor(uint64_t token) const {
#if defined(_WIN32)
    size_t count = 0;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        WatchShard& shard = WatchShards()[shard_index];
        std::lock_guard<std::mutex> lock(shard.mutex);
        for (const auto& entry : shard.pages) {
            if (entry.second.token == token) {
                ++count;
            }
        }
    }
    return count;
#else
    (void)token;
    return 0;
#endif
}

uint32_t XMemDirtyPageWatch::WatchedShardCount() const {
#if defined(_WIN32)
    SharedWatchBlock& block = *SharedWatchBlockForProcess();
    LockSharedWatch(block);
    uint32_t count = 0;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        if (block.shard_pages[shard_index] != 0) {
            ++count;
        }
    }
    UnlockSharedWatch(block);
    return count;
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::HandledFaultCount() const {
#if defined(_WIN32)
    return LoadWatchCounter(&SharedWatchBlockForProcess()->faults);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::RejectedFaultCount() const {
#if defined(_WIN32)
    return LoadWatchCounter(&SharedWatchBlockForProcess()->rejected_faults);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::PageFailureCount() const {
#if defined(_WIN32)
    return LoadWatchCounter(&SharedWatchBlockForProcess()->page_failures);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::ProtectedRangeCount() const {
#if defined(_WIN32)
    return LoadWatchCounter(&SharedWatchBlockForProcess()->protected_ranges);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::WatchedByteCount() const {
#if defined(_WIN32)
    return LoadWatchCounter(&SharedWatchBlockForProcess()->watched_bytes);
#else
    return 0;
#endif
}

XMemDirtyWatchSharedView ReadXMemDirtyWatchSharedViewForTest() {
    XMemDirtyWatchSharedView view;
#if defined(_WIN32)
    const std::wstring name = std::wstring(L"Local\\BlackwallXMemDirtyWatch-") +
                              std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedWatchBlock), name.c_str());
    if (mapping == nullptr) {
        return view;
    }
    void* mapped = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedWatchBlock));
    if (mapped == nullptr) {
        CloseHandle(mapping);
        return view;
    }
    SharedWatchBlock& block = *static_cast<SharedWatchBlock*>(mapped);
    LockSharedWatch(block);
    view.registered_ranges = block.registered_count;
    view.watched_pages = static_cast<size_t>(InterlockedCompareExchange64(&block.watched_pages, 0, 0));
    UnlockSharedWatch(block);
    view.protected_ranges = LoadWatchCounter(&block.protected_ranges);
    view.watched_bytes = LoadWatchCounter(&block.watched_bytes);
    view.handled_faults = LoadWatchCounter(&block.faults);
    UnmapViewOfFile(mapped);
    CloseHandle(mapping);
#endif
    return view;
}

}  // namespace blackwall
