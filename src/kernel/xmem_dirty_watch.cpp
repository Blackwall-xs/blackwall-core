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
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#elif defined(__linux__)
// Issue #1009: the Linux watch needs the fault handler, the memory mapping
// calls, the pagemap and userfaultfd ioctls and the process memory map.
#  include <cerrno>
#  include <csignal>
#  include <cstdio>
#  include <fcntl.h>
#  include <poll.h>
#  include <pthread.h>
#  include <sys/ioctl.h>
#  include <sys/mman.h>
#  include <sys/syscall.h>
#  include <thread>
#  include <unistd.h>
#  if defined(__has_include)
#    if __has_include(<linux/userfaultfd.h>)
#      include <linux/types.h>
#      include <linux/userfaultfd.h>
#      define BLACKWALL_XMEM_HAVE_UFFD_UAPI 1
#    endif
#  endif
// MADV_COLLAPSE (Linux 6.1) and the userfaultfd feature bits are newer than
// some host headers; state them when the headers do not carry them.
#  ifndef MADV_COLLAPSE
#    define MADV_COLLAPSE 25
#  endif
#  if defined(SYS_userfaultfd)
#    define BLACKWALL_XMEM_NR_USERFAULTFD SYS_userfaultfd
#  elif defined(__NR_userfaultfd)
#    define BLACKWALL_XMEM_NR_USERFAULTFD __NR_userfaultfd
#  endif
#  if defined(BLACKWALL_XMEM_HAVE_UFFD_UAPI)
#    ifndef UFFD_FEATURE_WP_UNPOPULATED
#      define UFFD_FEATURE_WP_UNPOPULATED (1ull << 13)
#    endif
#    ifndef UFFD_FEATURE_WP_ASYNC
#      define UFFD_FEATURE_WP_ASYNC (1ull << 15)
#    endif
#    ifndef UFFD_PAGEFAULT_FLAG_WP
#      define UFFD_PAGEFAULT_FLAG_WP (1ull << 1)
#    endif
#    ifndef UFFDIO_REGISTER_MODE_WP
#      define UFFDIO_REGISTER_MODE_WP ((__u64)1 << 1)
#    endif
#    ifndef UFFDIO_WRITEPROTECT_MODE_WP
#      define UFFDIO_WRITEPROTECT_MODE_WP ((__u64)1 << 0)
#    endif
#  endif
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

uint32_t ShardIndexOf(uintptr_t page) {
    return static_cast<uint32_t>((page / kWatchShardBytes) % kWatchShardCount);
}

// Issue #1014: the watch is linked into every module of the process, so its
// registered ranges and its telemetry counters live in one named mapping keyed
// by the process id. Issue #1065: the watched page tables are bridged too, so
// a page watched by one module (xmem.dll, d3d12_xs.dll) is the same entry a
// take or a fault in another module sees; the PID mapping holds a pointer slot
// to the one shard table, published atomically by the first module that asks.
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
    PVOID shards;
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

std::array<WatchShard, kWatchShardCount>& WatchShards() {
    static std::array<WatchShard, kWatchShardCount>* cached = nullptr;
    if (cached != nullptr) {
        return *cached;
    }
    SharedWatchBlock& block = *SharedWatchBlockForProcess();
    PVOID published = InterlockedCompareExchangePointer(&block.shards, nullptr, nullptr);
    if (published == nullptr) {
        auto* created = new std::array<WatchShard, kWatchShardCount>();
        PVOID prior =
            InterlockedCompareExchangePointer(&block.shards, created, nullptr);
        if (prior != nullptr) {
            delete created;
            published = prior;
        } else {
            published = created;
        }
    }
    cached = static_cast<std::array<WatchShard, kWatchShardCount>*>(published);
    return *cached;
}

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

#if defined(__linux__)

// Issue #1009: the Linux backend. The watch protects the host's 4 KiB page and
// reports the caller's own index for every page of a range, the same contract
// the Windows branch keeps with VirtualProtect and a vectored handler. Two
// mechanisms can serve it:
//
//   * userfaultfd asynchronous write-protect (`UFFD_FEATURE_WP_ASYNC |
//     UFFD_FEATURE_WP_UNPOPULATED`) with the pagemap `PAGEMAP_SCAN` ioctl:
//     pages are write-protected through the userfaultfd, a write is resolved by
//     the kernel without a signal (a reader thread records the queued
//     page-fault event), and a take scans and re-arms the written pages in one
//     ioctl.
//   * the fallback: mprotect drops write permission and a SA_SIGINFO SIGSEGV
//     handler answers the write fault, records the page in the shard's radix
//     bitmap and restores the page's original protection with write access.
//     This is the mechanism when the kernel or the process cannot use
//     userfaultfd (unprivileged userfaultfd disabled, older kernel).

constexpr size_t kWatchPageBytes = 4096;
constexpr uint32_t kWatchShardCount = 64;
constexpr uintptr_t kWatchShardBytes = 64ull * 1024ull * 1024ull;
constexpr size_t kHugePageBytes = 2u * 1024u * 1024u;

struct WatchedPage {
    uint64_t token = 0;
    uint32_t index = 0;
    int original_protection = PROT_READ | PROT_WRITE;
    bool dirty = false;
    uint32_t watch_count = 1;
};

// Issue #1065: the SIGSEGV handler answers a fault with no std::mutex
// acquisition. Each shard is guarded by a spin lock whose only operations are
// lock-free atomics, and normal code blocks SIGSEGV around every critical
// section, so the handler can never interrupt the same thread while it holds a
// shard lock and spin until another thread finishes its short bookkeeping.
class WatchShardLock {
public:
    void Lock() noexcept {
        while (flag_.test_and_set(std::memory_order_acquire)) {
            while (flag_.test(std::memory_order_relaxed)) {
            }
        }
    }
    void Unlock() noexcept { flag_.clear(std::memory_order_release); }

private:
    std::atomic_flag flag_ = ATOMIC_FLAG_INIT;
};

class ShardSegvBlocker {
public:
    ShardSegvBlocker() noexcept {
        sigemptyset(&set_);
        sigaddset(&set_, SIGSEGV);
        blocked_ = pthread_sigmask(SIG_BLOCK, &set_, &old_) == 0;
    }
    ~ShardSegvBlocker() {
        if (blocked_) {
            (void)pthread_sigmask(SIG_SETMASK, &old_, nullptr);
        }
    }
    ShardSegvBlocker(const ShardSegvBlocker&) = delete;
    ShardSegvBlocker& operator=(const ShardSegvBlocker&) = delete;

private:
    sigset_t set_{};
    sigset_t old_{};
    bool blocked_ = false;
};

struct WatchShard {
    WatchShardLock mutex;
    std::map<uintptr_t, WatchedPage> pages;
    PageBits dirty;
};

class ShardLockGuard {
public:
    explicit ShardLockGuard(WatchShard& shard) : shard_(shard) { shard_.mutex.Lock(); }
    ~ShardLockGuard() { shard_.mutex.Unlock(); }
    ShardLockGuard(const ShardLockGuard&) = delete;
    ShardLockGuard& operator=(const ShardLockGuard&) = delete;

private:
    ShardSegvBlocker blocker_;
    WatchShard& shard_;
};

std::array<WatchShard, kWatchShardCount>& WatchShards() {
    static std::array<WatchShard, kWatchShardCount> shards;
    static const bool prepared = [](std::array<WatchShard, kWatchShardCount>& table) {
        for (WatchShard& shard : table) {
            shard.dirty.RetainLeaves(true);
        }
        return true;
    }(shards);
    (void)prepared;
    return shards;
}

uint32_t ShardIndexOf(uintptr_t page) {
    return static_cast<uint32_t>((page / kWatchShardBytes) % kWatchShardCount);
}

uintptr_t PageBase(uintptr_t address) {
    return address & ~(static_cast<uintptr_t>(kWatchPageBytes) - 1);
}

// The process's Linux watch counters. The Windows branch shares its counters
// between modules through a named mapping; the Linux host is one process and
// keeps plain atomics.
struct LinuxWatchCounters {
    std::atomic<uint64_t> faults{0};
    std::atomic<uint64_t> rejected_faults{0};
    std::atomic<uint64_t> page_failures{0};
    std::atomic<uint64_t> protected_ranges{0};
    std::atomic<uint64_t> watched_bytes{0};
    std::atomic<uint64_t> watched_pages{0};
    std::atomic<uint64_t> collapsed_ranges{0};
    std::atomic<uint64_t> collapsed_bytes{0};
    std::array<std::atomic<uint32_t>, kWatchShardCount> shard_pages{};
};

LinuxWatchCounters& Counters() {
    static LinuxWatchCounters counters;
    return counters;
}

void AddFaultCount() { Counters().faults.fetch_add(1, std::memory_order_relaxed); }
void AddRejectedFaultCount() {
    Counters().rejected_faults.fetch_add(1, std::memory_order_relaxed);
}
void AddPageFailureCount() {
    Counters().page_failures.fetch_add(1, std::memory_order_relaxed);
}
void AddProtectedRangeCount() {
    Counters().protected_ranges.fetch_add(1, std::memory_order_relaxed);
}
void AddWatchedBytes(uint64_t bytes) {
    Counters().watched_bytes.fetch_add(bytes, std::memory_order_relaxed);
}

void NoteWatchedPageAdded(uint32_t shard_index) {
    Counters().watched_pages.fetch_add(1, std::memory_order_relaxed);
    if (shard_index < kWatchShardCount) {
        Counters().shard_pages[shard_index].fetch_add(1, std::memory_order_relaxed);
    }
}

void NoteWatchedPageRemoved(uint32_t shard_index) {
    uint64_t pages_value = Counters().watched_pages.load(std::memory_order_relaxed);
    while (pages_value > 0 &&
           !Counters().watched_pages.compare_exchange_weak(pages_value, pages_value - 1,
                                                           std::memory_order_relaxed)) {
    }
    if (shard_index < kWatchShardCount) {
        uint32_t shard_value = Counters().shard_pages[shard_index].load(std::memory_order_relaxed);
        while (shard_value > 0 &&
               !Counters().shard_pages[shard_index].compare_exchange_weak(
                   shard_value, shard_value - 1, std::memory_order_relaxed)) {
        }
    }
}

// --- Host capabilities and probes (issue #1009) ---

// The pagemap PAGEMAP_SCAN ioctl argument and result layouts (Linux 6.7),
// stated here so the watch builds against headers older than the ioctl.
struct LinuxPmScanArg {
    uint64_t size;
    uint64_t flags;
    uint64_t start;
    uint64_t end;
    uint64_t walk_end;
    uint64_t vec;
    uint64_t vec_len;
    uint64_t max_pages;
    uint64_t category_inverted;
    uint64_t category_mask;
    uint64_t category_anyof_mask;
    uint64_t return_mask;
};

struct LinuxPageRegion {
    uint64_t start;
    uint64_t end;
    uint64_t categories;
};

constexpr uint64_t kPageIsWritten = 1ull << 1;
constexpr uint64_t kPageIsPresent = 1ull << 3;
constexpr uint64_t kPmScanWpMatching = 1ull << 0;
constexpr uint64_t kPmScanCheckWpAsync = 1ull << 1;
const unsigned long kPagemapScanIoctl =
    static_cast<unsigned long>(_IOWR('f', 16, LinuxPmScanArg));

// Probes whether /proc/self/pagemap accepts PAGEMAP_SCAN by scanning one owned
// page. An older kernel refuses the ioctl with EINVAL or ENOTTY.
bool ProbePagemapScanRaw() {
    const int pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pagemap < 0) {
        return false;
    }
    void* page = mmap(nullptr, kWatchPageBytes, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) {
        close(pagemap);
        return false;
    }
    *static_cast<volatile uint8_t*>(page) = 1;
    LinuxPageRegion regions[4] = {};
    LinuxPmScanArg arg{};
    arg.size = sizeof(arg);
    arg.flags = 0;
    arg.start = reinterpret_cast<uint64_t>(page);
    arg.end = arg.start + kWatchPageBytes;
    arg.vec = reinterpret_cast<uint64_t>(&regions[0]);
    arg.vec_len = 4;
    arg.max_pages = 0;
    arg.category_inverted = 0;
    arg.category_mask = 0;
    arg.category_anyof_mask = 0;
    arg.return_mask = kPageIsPresent;
    const bool ok = ioctl(pagemap, kPagemapScanIoctl, &arg) >= 0;
    munmap(page, kWatchPageBytes);
    close(pagemap);
    return ok;
}

// Probes userfaultfd asynchronous write-protect. The syscall and the newer
// /dev/userfaultfd node are both tried; the API ioctl answers which features
// the kernel actually offers.
bool ProbeUserfaultfdAsyncWpRaw() {
#if defined(BLACKWALL_XMEM_HAVE_UFFD_UAPI) && defined(BLACKWALL_XMEM_NR_USERFAULTFD)
    int fd = open("/dev/userfaultfd", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        fd = static_cast<int>(syscall(BLACKWALL_XMEM_NR_USERFAULTFD, O_CLOEXEC | O_NONBLOCK));
    }
    if (fd < 0) {
        return false;
    }
    uffdio_api api{};
    api.api = UFFD_API;
    api.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
    const bool ok = ioctl(fd, UFFDIO_API, &api) == 0 &&
                    (api.features & UFFD_FEATURE_WP_ASYNC) != 0 &&
                    (api.features & UFFD_FEATURE_WP_UNPOPULATED) != 0;
    close(fd);
    return ok;
#else
    return false;
#endif
}

// Probes madvise(MADV_COLLAPSE) on a fresh 2 MiB aligned anonymous range.
bool ProbeHugePageCollapseRaw() {
    const size_t span = kHugePageBytes * 2;
    void* raw = mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        return false;
    }
    const uintptr_t raw_begin = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t raw_end = raw_begin + span;
    const uintptr_t aligned =
        (raw_begin + kHugePageBytes - 1) & ~(static_cast<uintptr_t>(kHugePageBytes) - 1);
    if (aligned > raw_begin) {
        (void)munmap(reinterpret_cast<void*>(raw_begin), aligned - raw_begin);
    }
    if (raw_end > aligned + kHugePageBytes) {
        (void)munmap(reinterpret_cast<void*>(aligned + kHugePageBytes),
                     raw_end - (aligned + kHugePageBytes));
    }
    *static_cast<volatile uint8_t*>(reinterpret_cast<void*>(aligned)) = 1;
    const bool ok = madvise(reinterpret_cast<void*>(aligned), kHugePageBytes, MADV_COLLAPSE) == 0;
    (void)munmap(reinterpret_cast<void*>(aligned), kHugePageBytes);
    return ok;
}

struct LinuxCapabilities {
    bool userfaultfd_async_wp = false;
    bool pagemap_scan = false;
    bool huge_page_collapse = false;
};

const LinuxCapabilities& Capabilities() {
    static const LinuxCapabilities caps = [] {
        LinuxCapabilities out;
        out.userfaultfd_async_wp = ProbeUserfaultfdAsyncWpRaw();
        out.pagemap_scan = ProbePagemapScanRaw();
        out.huge_page_collapse = ProbeHugePageCollapseRaw();
        return out;
    }();
    return caps;
}

std::atomic<bool>& ForceSignalBackend() {
    static std::atomic<bool> force{false};
    return force;
}

XMemDirtyWatchBackend LinuxBackend() {
    const LinuxCapabilities& caps = Capabilities();
    if (!ForceSignalBackend().load(std::memory_order_relaxed) && caps.userfaultfd_async_wp &&
        caps.pagemap_scan) {
        return XMemDirtyWatchBackend::UserfaultfdAsyncWriteProtect;
    }
    return XMemDirtyWatchBackend::SignalMprotect;
}

// --- Host mapping permissions ---

struct HostMapping {
    uintptr_t start = 0;
    uintptr_t end = 0;
    int protection = 0;
};

// Reads /proc/self/maps into a list of mapped ranges with their permissions.
bool ReadHostMappings(std::vector<HostMapping>& out) {
    out.clear();
    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    std::string text;
    char buffer[4096];
    for (;;) {
        const ssize_t got = read(fd, buffer, sizeof(buffer));
        if (got <= 0) {
            break;
        }
        text.append(buffer, static_cast<size_t>(got));
    }
    close(fd);
    size_t cursor = 0;
    while (cursor < text.size()) {
        size_t line_end = text.find('\n', cursor);
        if (line_end == std::string::npos) {
            line_end = text.size();
        }
        const std::string line = text.substr(cursor, line_end - cursor);
        cursor = line_end + 1;
        unsigned long long start = 0;
        unsigned long long end = 0;
        char perms[8] = {};
        if (std::sscanf(line.c_str(), "%llx-%llx %7s", &start, &end, perms) != 3) {
            continue;
        }
        HostMapping mapping;
        mapping.start = static_cast<uintptr_t>(start);
        mapping.end = static_cast<uintptr_t>(end);
        if (perms[0] == 'r') {
            mapping.protection |= PROT_READ;
        }
        if (perms[1] == 'w') {
            mapping.protection |= PROT_WRITE;
        }
        if (perms[2] == 'x') {
            mapping.protection |= PROT_EXEC;
        }
        out.push_back(mapping);
    }
    return true;
}

// The PROT_* bits the host has mapped for `page`, or -1 when it is not mapped.
int HostProtectionForPage(const std::vector<HostMapping>& mappings, uintptr_t page) {
    for (const HostMapping& mapping : mappings) {
        if (page >= mapping.start && page < mapping.end) {
            return mapping.protection;
        }
    }
    return -1;
}

// --- The signal fallback backend (mprotect plus SA_SIGINFO SIGSEGV) ---

struct sigaction& PreviousSegvAction() {
    static struct sigaction action {};
    return action;
}

std::atomic<bool>& SignalHandlerInstalled() {
    static std::atomic<bool> installed{false};
    return installed;
}

std::mutex& SignalInstallMutex() {
    static std::mutex mutex;
    return mutex;
}

void ChainToPreviousSegv(int sig, siginfo_t* info, void* ucontext) {
    struct sigaction& previous = PreviousSegvAction();
    if ((previous.sa_flags & SA_SIGINFO) != 0 && previous.sa_sigaction != nullptr) {
        previous.sa_sigaction(sig, info, ucontext);
        return;
    }
    if (previous.sa_handler != nullptr && previous.sa_handler != SIG_DFL &&
        previous.sa_handler != SIG_IGN) {
        previous.sa_handler(sig);
        return;
    }
    // No earlier handler: put the default disposition back and return, so the
    // faulting instruction runs again and the process ends the way it would
    // have without the watch.
    struct sigaction fallback {};
    fallback.sa_handler = SIG_DFL;
    sigemptyset(&fallback.sa_mask);
    (void)sigaction(SIGSEGV, &fallback, nullptr);
}

// Issue #1065: an alternate signal stack per thread, so the handler runs on a
// stack the faulting guest stack cannot have exhausted when SA_ONSTACK is set.
constexpr size_t kAltSignalStackBytes = 64u * 1024u;

class ThreadAltSignalStack {
public:
    ThreadAltSignalStack() {
        memory_ = static_cast<unsigned char*>(std::malloc(kAltSignalStackBytes));
        if (memory_ == nullptr) {
            return;
        }
        stack_t stack{};
        stack.ss_sp = memory_;
        stack.ss_size = kAltSignalStackBytes;
        stack.ss_flags = 0;
        if (sigaltstack(&stack, nullptr) == 0) {
            installed_ = true;
        } else {
            std::free(memory_);
            memory_ = nullptr;
        }
    }
    ~ThreadAltSignalStack() {
        if (installed_) {
            stack_t disable{};
            disable.ss_flags = SS_DISABLE;
            (void)sigaltstack(&disable, nullptr);
        }
        std::free(memory_);
    }
    ThreadAltSignalStack(const ThreadAltSignalStack&) = delete;
    ThreadAltSignalStack& operator=(const ThreadAltSignalStack&) = delete;

private:
    unsigned char* memory_ = nullptr;
    bool installed_ = false;
};

void EnsureSignalAltStack() {
    thread_local ThreadAltSignalStack alt_stack;
    (void)alt_stack;
}

void LinuxSegvHandler(int sig, siginfo_t* info, void* ucontext) {
    // Issue #1065: no std::mutex and no allocation in the handler. The shard
    // lock is a spin lock that normal code only holds with SIGSEGV blocked, so
    // this thread can never interrupt itself while holding it; the dirty bit
    // goes into a leaf reserved when the page was watched.
    if (info != nullptr && info->si_code == SEGV_ACCERR) {
        const uintptr_t fault = reinterpret_cast<uintptr_t>(info->si_addr);
        const uintptr_t page = PageBase(fault);
        WatchShard& shard = WatchShards()[ShardIndexOf(page)];
        bool handled = false;
        bool rejected = false;
        shard.mutex.Lock();
        auto it = shard.pages.find(page);
        if (it != shard.pages.end()) {
            const int writable = it->second.original_protection | PROT_WRITE;
#if defined(SYS_mprotect)
            const long prot_result =
                syscall(SYS_mprotect, reinterpret_cast<void*>(page), kWatchPageBytes, writable);
#else
            const long prot_result =
                mprotect(reinterpret_cast<void*>(page), kWatchPageBytes, writable);
#endif
            if (prot_result == 0) {
                it->second.dirty = true;
                shard.dirty.SetReserved(static_cast<uint64_t>(page));
                handled = true;
            } else {
                rejected = true;
            }
        }
        shard.mutex.Unlock();
        if (handled) {
            AddFaultCount();
            return;
        }
        if (rejected) {
            AddRejectedFaultCount();
        }
    }
    ChainToPreviousSegv(sig, info, ucontext);
}

bool InstallSignalHandlerLocked() {
    if (SignalHandlerInstalled().load(std::memory_order_acquire)) {
        return true;
    }
    // Warm the function-local statics the handler uses so its first call never
    // runs a guard or constructor.
    (void)Counters();
    (void)WatchShards();
    struct sigaction action {};
    action.sa_sigaction = &LinuxSegvHandler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    struct sigaction previous {};
    if (sigaction(SIGSEGV, &action, &previous) != 0) {
        return false;
    }
    PreviousSegvAction() = previous;
    SignalHandlerInstalled().store(true, std::memory_order_release);
    return true;
}

struct DonePage {
    uint32_t shard_index;
    uintptr_t page;
    int restore_protection;
    bool inserted;
};

// Rolls a failed Watch back: every page this call already protected goes back
// to the protection it had, and the entry is erased for every page this call
// inserted. `done` is grouped by non-decreasing shard index, so each shard's
// lock is taken once and no two shard locks are held at the same time.
void SignalRollbackPages(const std::vector<DonePage>& done) {
    size_t index = 0;
    while (index < done.size()) {
        const uint32_t shard_index = done[index].shard_index;
        WatchShard& shard = WatchShards()[shard_index];
        ShardLockGuard lock(shard);
        while (index < done.size() && done[index].shard_index == shard_index) {
            const DonePage& done_page = done[index];
            if (mprotect(reinterpret_cast<void*>(done_page.page), kWatchPageBytes,
                         done_page.restore_protection) != 0) {
                AddPageFailureCount();
            }
            if (done_page.inserted) {
                shard.pages.erase(done_page.page);
                shard.dirty.Clear(static_cast<uint64_t>(done_page.page));
                NoteWatchedPageRemoved(shard_index);
            } else {
                auto kept = shard.pages.find(done_page.page);
                if (kept != shard.pages.end() && kept->second.watch_count > 1) {
                    --kept->second.watch_count;
                }
            }
            ++index;
        }
    }
}

Status SignalWatchRange(uintptr_t first, uintptr_t last, uint64_t token, uint32_t index,
                        size_t bytes) {
    std::vector<HostMapping> mappings;
    if (!ReadHostMappings(mappings)) {
        AddPageFailureCount();
        return Status::Error(StatusCode::DeviceError, "The host memory map could not be read");
    }
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        const int prot = HostProtectionForPage(mappings, page);
        if (prot < 0 || (prot & PROT_READ) == 0) {
            AddPageFailureCount();
            return Status::Error(StatusCode::DeviceError,
                                 "A page of the watched range could not be protected");
        }
    }
    EnsureSignalAltStack();
    {
        std::lock_guard<std::mutex> lock(SignalInstallMutex());
        if (!InstallSignalHandlerLocked()) {
            return Status::Error(StatusCode::DeviceError,
                                 "The dirty-page signal handler could not be installed");
        }
    }
    std::array<std::vector<uintptr_t>, kWatchShardCount> per_shard;
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        per_shard[ShardIndexOf(page)].push_back(page);
    }
    std::vector<DonePage> done;
    done.reserve((last - first) / kWatchPageBytes);
    bool failed = false;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount && !failed; ++shard_index) {
        if (per_shard[shard_index].empty()) {
            continue;
        }
        WatchShard& shard = WatchShards()[shard_index];
        ShardLockGuard lock(shard);
        for (uintptr_t page : per_shard[shard_index]) {
            auto existing = shard.pages.find(page);
            int previous = 0;
            int target = 0;
            if (existing != shard.pages.end()) {
                previous = existing->second.original_protection & ~PROT_WRITE;
                target = previous;
            } else {
                previous = HostProtectionForPage(mappings, page);
                target = previous & ~PROT_WRITE;
            }
            if (mprotect(reinterpret_cast<void*>(page), kWatchPageBytes, target) != 0) {
                failed = true;
                break;
            }
            bool inserted = false;
            if (existing == shard.pages.end()) {
                WatchedPage entry;
                entry.token = token;
                entry.index = index;
                entry.original_protection = previous;
                entry.dirty = false;
                entry.watch_count = 1;
                shard.dirty.Reserve(static_cast<uint64_t>(page));
                shard.pages.emplace(page, entry);
                shard.dirty.Clear(static_cast<uint64_t>(page));
                NoteWatchedPageAdded(shard_index);
                inserted = true;
            } else {
                ++existing->second.watch_count;
            }
            const int restore = inserted ? previous : target;
            done.push_back(DonePage{shard_index, page, restore, inserted});
        }
    }
    if (failed) {
        SignalRollbackPages(done);
        AddPageFailureCount();
        return Status::Error(StatusCode::DeviceError,
                             "A page of the watched range could not be protected");
    }
    AddProtectedRangeCount();
    AddWatchedBytes(bytes);
    return Status::Ok();
}

void SignalUnwatchRange(uintptr_t first, uintptr_t last) {
    std::array<std::vector<uintptr_t>, kWatchShardCount> per_shard;
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        per_shard[ShardIndexOf(page)].push_back(page);
    }
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        if (per_shard[shard_index].empty()) {
            continue;
        }
        WatchShard& shard = WatchShards()[shard_index];
        ShardLockGuard lock(shard);
        for (uintptr_t page : per_shard[shard_index]) {
            auto it = shard.pages.find(page);
            if (it == shard.pages.end()) {
                continue;
            }
            if (it->second.watch_count > 1) {
                --it->second.watch_count;
                continue;
            }
            (void)mprotect(reinterpret_cast<void*>(page), kWatchPageBytes,
                           it->second.original_protection);
            shard.dirty.Clear(static_cast<uint64_t>(page));
            shard.pages.erase(it);
            NoteWatchedPageRemoved(shard_index);
        }
    }
}

void SignalForgetToken(uint64_t token) {
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        WatchShard& shard = WatchShards()[shard_index];
        ShardLockGuard lock(shard);
        for (auto it = shard.pages.begin(); it != shard.pages.end();) {
            if (it->second.token == token) {
                (void)mprotect(reinterpret_cast<void*>(it->first), kWatchPageBytes,
                               it->second.original_protection);
                shard.dirty.Clear(static_cast<uint64_t>(it->first));
                it = shard.pages.erase(it);
                NoteWatchedPageRemoved(shard_index);
                continue;
            }
            ++it;
        }
    }
}

Status SignalTakeDirty(uint64_t token, std::vector<uint32_t>& out_indices) {
    uint64_t dirty_pages = 0;
    uint64_t protect_ns = 0;
    std::vector<uint64_t> dirty_page_bases;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        WatchShard& shard = WatchShards()[shard_index];
        ShardLockGuard lock(shard);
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
                    shard.dirty.Set(page_base);
                }
                continue;
            }
            entry.dirty = false;
            // Re-armed before it is reported: a write that lands after this
            // point faults again and belongs to the next answer.
            const uint64_t protect_start = MemoryHotspotNowNs();
            if (mprotect(reinterpret_cast<void*>(static_cast<uintptr_t>(page_base)),
                         kWatchPageBytes, entry.original_protection & ~PROT_WRITE) != 0) {
                AddPageFailureCount();
            }
            protect_ns += MemoryHotspotNowNs() - protect_start;
            ++dirty_pages;
            out_indices.push_back(entry.index);
        }
    }
    if (dirty_pages != 0) {
        MemoryHotspotProfiler::Instance().RecordStall(MemoryStallKind::Protect, protect_ns);
        MemoryHotspotProfiler::Instance().RecordDirtyPages(
            token, dirty_pages, dirty_pages * static_cast<uint64_t>(kWatchPageBytes));
    }
    std::sort(out_indices.begin(), out_indices.end());
    out_indices.erase(std::unique(out_indices.begin(), out_indices.end()), out_indices.end());
    return Status::Ok();
}

// --- The userfaultfd async write-protect backend ---

// Whether libc resolved the ioctl calls the async write-protect path needs.
#if defined(BLACKWALL_XMEM_HAVE_UFFD_UAPI) && defined(BLACKWALL_XMEM_NR_USERFAULTFD)

struct PageRun {
    uintptr_t start = 0;
    size_t bytes = 0;
};

std::vector<PageRun> GroupPageRuns(std::vector<uintptr_t> pages) {
    std::vector<PageRun> runs;
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    for (uintptr_t page : pages) {
        if (!runs.empty() && runs.back().start + runs.back().bytes == page) {
            runs.back().bytes += kWatchPageBytes;
        } else {
            PageRun run;
            run.start = page;
            run.bytes = kWatchPageBytes;
            runs.push_back(run);
        }
    }
    return runs;
}

struct UffdWatchState {
    std::once_flag once;
    std::atomic<bool> ok{false};
    int fd = -1;
};

UffdWatchState& UffdState() {
    static UffdWatchState state;
    return state;
}

void MarkUffdPageDirty(uintptr_t page) {
    WatchShard& shard = WatchShards()[ShardIndexOf(page)];
    ShardLockGuard lock(shard);
    auto it = shard.pages.find(page);
    if (it == shard.pages.end()) {
        return;
    }
    it->second.dirty = true;
    shard.dirty.Set(static_cast<uint64_t>(page));
    AddFaultCount();
}

void UffdReaderLoop(int fd) {
    for (;;) {
        struct pollfd descriptor {};
        descriptor.fd = fd;
        descriptor.events = POLLIN;
        const int ready = poll(&descriptor, 1, -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if ((descriptor.revents & POLLIN) != 0) {
            uffd_msg message{};
            const ssize_t got = read(fd, &message, sizeof(message));
            if (got < 0) {
                if (errno == EINTR || errno == EAGAIN) {
                    continue;
                }
                break;
            }
            if (got != static_cast<ssize_t>(sizeof(message))) {
                continue;
            }
            if (message.event != UFFD_EVENT_PAGEFAULT) {
                continue;
            }
            if ((message.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WP) == 0) {
                continue;
            }
            MarkUffdPageDirty(PageBase(static_cast<uintptr_t>(message.arg.pagefault.address)));
            continue;
        }
        if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            break;
        }
    }
}

bool UffdEnsureOpen() {
    UffdWatchState& state = UffdState();
    std::call_once(state.once, [&state] {
        int fd = open("/dev/userfaultfd", O_RDWR | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            fd = static_cast<int>(syscall(BLACKWALL_XMEM_NR_USERFAULTFD, O_CLOEXEC | O_NONBLOCK));
        }
        if (fd < 0) {
            return;
        }
        uffdio_api api{};
        api.api = UFFD_API;
        api.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
        if (ioctl(fd, UFFDIO_API, &api) != 0 ||
            (api.features & UFFD_FEATURE_WP_ASYNC) == 0 ||
            (api.features & UFFD_FEATURE_WP_UNPOPULATED) == 0) {
            close(fd);
            return;
        }
        state.fd = fd;
        state.ok.store(true, std::memory_order_release);
        // One reader drains the kernel event queue for the life of the
        // process, so an asynchronous write-protect fault is recorded without
        // a signal and the queue never fills.
        std::thread([fd] { UffdReaderLoop(fd); }).detach();
    });
    return state.ok.load(std::memory_order_acquire);
}

bool UffdRegisterRange(uintptr_t start, size_t bytes) {
    if (!UffdEnsureOpen()) {
        return false;
    }
    uffdio_register reg{};
    reg.range.start = static_cast<__u64>(start);
    reg.range.len = static_cast<__u64>(bytes);
    reg.mode = UFFDIO_REGISTER_MODE_WP;
    return ioctl(UffdState().fd, UFFDIO_REGISTER, &reg) == 0;
}

bool UffdUnregisterRange(uintptr_t start, size_t bytes) {
    if (!UffdEnsureOpen()) {
        return false;
    }
    uffdio_range range{};
    range.start = static_cast<__u64>(start);
    range.len = static_cast<__u64>(bytes);
    return ioctl(UffdState().fd, UFFDIO_UNREGISTER, &range) == 0;
}

bool UffdWriteProtectRange(uintptr_t start, size_t bytes, bool protect) {
    if (!UffdEnsureOpen()) {
        return false;
    }
    uffdio_writeprotect wp{};
    wp.range.start = static_cast<__u64>(start);
    wp.range.len = static_cast<__u64>(bytes);
    wp.mode = protect ? UFFDIO_WRITEPROTECT_MODE_WP : 0;
    return ioctl(UffdState().fd, UFFDIO_WRITEPROTECT, &wp) == 0;
}

// Scans one registered range for pages written since they were write-protected
// and re-protects them in the same ioctl (PM_SCAN_WP_MATCHING).
bool PagemapScanWrittenPages(uintptr_t start, size_t bytes,
                             std::vector<uintptr_t>& out_pages) {
    out_pages.clear();
    const int pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pagemap < 0) {
        return false;
    }
    constexpr size_t kMaxRegions = 64;
    LinuxPageRegion regions[kMaxRegions];
    uint64_t cursor = static_cast<uint64_t>(start);
    const uint64_t end = static_cast<uint64_t>(start) + static_cast<uint64_t>(bytes);
    bool ok = true;
    while (cursor < end) {
        std::memset(regions, 0, sizeof(regions));
        LinuxPmScanArg arg{};
        arg.size = sizeof(arg);
        arg.flags = kPmScanWpMatching | kPmScanCheckWpAsync;
        arg.start = cursor;
        arg.end = end;
        arg.walk_end = 0;
        arg.vec = reinterpret_cast<uint64_t>(&regions[0]);
        arg.vec_len = kMaxRegions;
        arg.max_pages = 0;
        arg.category_inverted = 0;
        arg.category_mask = kPageIsWritten;
        arg.category_anyof_mask = 0;
        arg.return_mask = kPageIsWritten;
        if (ioctl(pagemap, kPagemapScanIoctl, &arg) < 0) {
            ok = false;
            break;
        }
        for (size_t i = 0; i < kMaxRegions; ++i) {
            if (regions[i].end <= regions[i].start) {
                break;
            }
            if ((regions[i].categories & kPageIsWritten) == 0) {
                continue;
            }
            for (uint64_t page = regions[i].start; page < regions[i].end;
                 page += kWatchPageBytes) {
                out_pages.push_back(static_cast<uintptr_t>(page));
            }
        }
        if (arg.walk_end <= cursor) {
            break;
        }
        cursor = arg.walk_end;
    }
    close(pagemap);
    return ok;
}

struct UffdPageRecord {
    uint32_t shard_index;
    uintptr_t page;
    bool inserted;
};

void UffdRollbackRecords(const std::vector<UffdPageRecord>& records) {
    for (const UffdPageRecord& record : records) {
        WatchShard& shard = WatchShards()[record.shard_index];
        ShardLockGuard lock(shard);
        if (record.inserted) {
            shard.pages.erase(record.page);
            shard.dirty.Clear(static_cast<uint64_t>(record.page));
            NoteWatchedPageRemoved(record.shard_index);
        } else {
            auto kept = shard.pages.find(record.page);
            if (kept != shard.pages.end() && kept->second.watch_count > 1) {
                --kept->second.watch_count;
            }
        }
    }
}

Status UffdWatchRange(uintptr_t first, uintptr_t last, uint64_t token, uint32_t index,
                      size_t bytes) {
    if (!UffdEnsureOpen()) {
        AddPageFailureCount();
        return Status::Error(StatusCode::DeviceError, "The userfaultfd watch could not be opened");
    }
    // Issue #1065: record the host's own protection for each page from
    // /proc/self/maps, the same way the signal backend does, instead of
    // assuming every watched range was mapped read-write.
    std::vector<HostMapping> mappings;
    if (!ReadHostMappings(mappings)) {
        AddPageFailureCount();
        return Status::Error(StatusCode::DeviceError, "The host memory map could not be read");
    }
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        const int prot = HostProtectionForPage(mappings, page);
        if (prot < 0 || (prot & PROT_READ) == 0) {
            AddPageFailureCount();
            return Status::Error(StatusCode::DeviceError,
                                 "A page of the watched range could not be protected");
        }
    }
    std::array<std::vector<uintptr_t>, kWatchShardCount> per_shard;
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        per_shard[ShardIndexOf(page)].push_back(page);
    }
    std::vector<UffdPageRecord> records;
    std::vector<uintptr_t> inserted_pages;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        if (per_shard[shard_index].empty()) {
            continue;
        }
        WatchShard& shard = WatchShards()[shard_index];
        ShardLockGuard lock(shard);
        for (uintptr_t page : per_shard[shard_index]) {
            auto existing = shard.pages.find(page);
            if (existing != shard.pages.end()) {
                ++existing->second.watch_count;
                records.push_back(UffdPageRecord{shard_index, page, false});
                continue;
            }
            WatchedPage entry;
            entry.token = token;
            entry.index = index;
            entry.original_protection = HostProtectionForPage(mappings, page);
            entry.dirty = false;
            entry.watch_count = 1;
            shard.dirty.Reserve(static_cast<uint64_t>(page));
            shard.pages.emplace(page, entry);
            shard.dirty.Clear(static_cast<uint64_t>(page));
            NoteWatchedPageAdded(shard_index);
            records.push_back(UffdPageRecord{shard_index, page, true});
            inserted_pages.push_back(page);
        }
    }
    const std::vector<PageRun> runs = GroupPageRuns(inserted_pages);
    std::vector<PageRun> armed;
    bool failed = false;
    for (const PageRun& run : runs) {
        if (!UffdRegisterRange(run.start, run.bytes)) {
            failed = true;
            break;
        }
        if (!UffdWriteProtectRange(run.start, run.bytes, true)) {
            (void)UffdUnregisterRange(run.start, run.bytes);
            failed = true;
            break;
        }
        armed.push_back(run);
    }
    if (failed) {
        for (const PageRun& run : armed) {
            (void)UffdWriteProtectRange(run.start, run.bytes, false);
            (void)UffdUnregisterRange(run.start, run.bytes);
        }
        UffdRollbackRecords(records);
        AddPageFailureCount();
        return Status::Error(StatusCode::DeviceError,
                             "A page of the watched range could not be protected");
    }
    AddProtectedRangeCount();
    AddWatchedBytes(bytes);
    return Status::Ok();
}

void UffdUnwatchRange(uintptr_t first, uintptr_t last) {
    std::array<std::vector<uintptr_t>, kWatchShardCount> per_shard;
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        per_shard[ShardIndexOf(page)].push_back(page);
    }
    std::vector<uintptr_t> removed_pages;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        if (per_shard[shard_index].empty()) {
            continue;
        }
        WatchShard& shard = WatchShards()[shard_index];
        ShardLockGuard lock(shard);
        for (uintptr_t page : per_shard[shard_index]) {
            auto it = shard.pages.find(page);
            if (it == shard.pages.end()) {
                continue;
            }
            if (it->second.watch_count > 1) {
                --it->second.watch_count;
                continue;
            }
            shard.dirty.Clear(static_cast<uint64_t>(page));
            shard.pages.erase(it);
            NoteWatchedPageRemoved(shard_index);
            removed_pages.push_back(page);
        }
    }
    for (const PageRun& run : GroupPageRuns(removed_pages)) {
        (void)UffdWriteProtectRange(run.start, run.bytes, false);
        (void)UffdUnregisterRange(run.start, run.bytes);
    }
}

void UffdForgetToken(uint64_t token) {
    std::vector<uintptr_t> removed_pages;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        WatchShard& shard = WatchShards()[shard_index];
        ShardLockGuard lock(shard);
        for (auto it = shard.pages.begin(); it != shard.pages.end();) {
            if (it->second.token == token) {
                shard.dirty.Clear(static_cast<uint64_t>(it->first));
                removed_pages.push_back(it->first);
                it = shard.pages.erase(it);
                NoteWatchedPageRemoved(shard_index);
                continue;
            }
            ++it;
        }
    }
    for (const PageRun& run : GroupPageRuns(removed_pages)) {
        (void)UffdWriteProtectRange(run.start, run.bytes, false);
        (void)UffdUnregisterRange(run.start, run.bytes);
    }
}

Status UffdTakeDirty(uint64_t token, std::vector<uint32_t>& out_indices) {
    uint64_t dirty_pages = 0;
    uint64_t protect_ns = 0;
    std::vector<uintptr_t> written;
    std::vector<uintptr_t> run_pages;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        WatchShard& shard = WatchShards()[shard_index];
        ShardLockGuard lock(shard);
        run_pages.clear();
        auto flush_run = [&]() {
            if (run_pages.empty()) {
                return;
            }
            const std::vector<PageRun> runs = GroupPageRuns(run_pages);
            run_pages.clear();
            for (const PageRun& run : runs) {
                const uint64_t protect_start = MemoryHotspotNowNs();
                const bool scanned = PagemapScanWrittenPages(run.start, run.bytes, written);
                protect_ns += MemoryHotspotNowNs() - protect_start;
                if (!scanned) {
                    AddPageFailureCount();
                    continue;
                }
                // Issue #1065: the pagemap scan is the authoritative answer for
                // this backend and re-armed the run in the same ioctl. The
                // reader thread may have recorded a queued page-fault event for
                // a page the scan just re-armed (the event can arrive after the
                // scan). Clear the recorder's dirty state for every page of the
                // scanned run before reporting only the pages the scan found
                // written, so a late event never leaves a stale dirty bit that
                // a later scan, seeing the page clean, would never clear. The
                // shard lock is held across the ioctl, so the reader cannot set
                // one during it; a write after the ioctl re-arms the page and is
                // reported by the next take.
                for (uintptr_t page = run.start; page < run.start + run.bytes;
                     page += kWatchPageBytes) {
                    auto it = shard.pages.find(page);
                    if (it == shard.pages.end() || it->second.token != token) {
                        continue;
                    }
                    it->second.dirty = false;
                    shard.dirty.Clear(static_cast<uint64_t>(page));
                }
                for (uintptr_t page : written) {
                    auto it = shard.pages.find(page);
                    if (it == shard.pages.end() || it->second.token != token) {
                        continue;
                    }
                    it->second.dirty = false;
                    shard.dirty.Clear(static_cast<uint64_t>(page));
                    ++dirty_pages;
                    out_indices.push_back(it->second.index);
                }
            }
        };
        for (const auto& entry : shard.pages) {
            if (entry.second.token != token) {
                flush_run();
                continue;
            }
            if (!run_pages.empty() && run_pages.back() + kWatchPageBytes != entry.first) {
                flush_run();
            }
            run_pages.push_back(entry.first);
        }
        flush_run();
    }
    if (dirty_pages != 0) {
        MemoryHotspotProfiler::Instance().RecordStall(MemoryStallKind::Protect, protect_ns);
        MemoryHotspotProfiler::Instance().RecordDirtyPages(
            token, dirty_pages, dirty_pages * static_cast<uint64_t>(kWatchPageBytes));
    }
    std::sort(out_indices.begin(), out_indices.end());
    out_indices.erase(std::unique(out_indices.begin(), out_indices.end()), out_indices.end());
    return Status::Ok();
}

#else  // no userfaultfd UAPI header at build time

Status UffdWatchRange(uintptr_t first, uintptr_t last, uint64_t token, uint32_t index,
                      size_t bytes) {
    (void)first;
    (void)last;
    (void)token;
    (void)index;
    (void)bytes;
    AddPageFailureCount();
    return Status::Error(StatusCode::NotImplemented, "The userfaultfd watch needs the uapi header");
}

void UffdUnwatchRange(uintptr_t first, uintptr_t last) {
    (void)first;
    (void)last;
}

void UffdForgetToken(uint64_t token) { (void)token; }

Status UffdTakeDirty(uint64_t token, std::vector<uint32_t>& out_indices) {
    (void)token;
    out_indices.clear();
    return Status::Error(StatusCode::NotImplemented, "The userfaultfd watch needs the uapi header");
}

#endif

bool XMemHugeCodePagesSwitchOn() {
    const char* value = std::getenv("BLACKWALL_XMEM_HUGE_CODE_PAGES");
    return value != nullptr && std::strcmp(value, "1") == 0;
}

#endif  // __linux__

}  // namespace

XMemDirtyPageWatch& XMemDirtyPageWatch::Instance() {
    static XMemDirtyPageWatch watch;
    return watch;
}

bool XMemDirtyPageWatch::Supported() noexcept {
#if defined(_WIN32)
    return true;
#elif defined(__linux__)
    // The mprotect plus SIGSEGV fallback is always available on Linux, so the
    // watch is served whichever way the host probe answers.
    return true;
#else
    return false;
#endif
}

XMemDirtyWatchProbe XMemDirtyPageWatch::Probe() noexcept {
    XMemDirtyWatchProbe probe;
#if defined(_WIN32)
    probe.backend = XMemDirtyWatchBackend::WindowsVehReadOnly;
#elif defined(__linux__)
    const LinuxCapabilities& caps = Capabilities();
    probe.signal_mprotect = true;
    probe.userfaultfd_async_wp = caps.userfaultfd_async_wp;
    probe.pagemap_scan = caps.pagemap_scan;
    probe.huge_page_collapse = caps.huge_page_collapse;
    probe.backend = LinuxBackend();
#endif
    return probe;
}

XMemDirtyWatchBackend XMemDirtyPageWatch::Backend() noexcept {
    return Probe().backend;
}

const char* XMemDirtyPageWatch::BackendName(XMemDirtyWatchBackend backend) noexcept {
    switch (backend) {
        case XMemDirtyWatchBackend::SignalMprotect:
            return "mprotect-sigsegv";
        case XMemDirtyWatchBackend::UserfaultfdAsyncWriteProtect:
            return "userfaultfd-wp-async-pagemap-scan";
        case XMemDirtyWatchBackend::WindowsVehReadOnly:
            return "windows-veh-readonly";
        case XMemDirtyWatchBackend::None:
            return "none";
        default:
            return "unknown";
    }
}

void ForceXMemDirtyWatchSignalBackendForTest(bool force) noexcept {
#if defined(__linux__)
    ForceSignalBackend().store(force, std::memory_order_relaxed);
#else
    (void)force;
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
#elif defined(__linux__)
    if (!address || bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A watched range needs an address and a size");
    }
    const uintptr_t address_value = reinterpret_cast<uintptr_t>(address);
    if (bytes - 1 > UINTPTR_MAX - address_value) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The watched range wraps past the top of the address space");
    }
    const uintptr_t first = PageBase(address_value);
    const uintptr_t last = PageBase(address_value + bytes - 1) + kWatchPageBytes;
    if (last <= first) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The watched range overflows past the top page");
    }
    if (LinuxBackend() == XMemDirtyWatchBackend::UserfaultfdAsyncWriteProtect) {
        return UffdWatchRange(first, last, token, index, bytes);
    }
    return SignalWatchRange(first, last, token, index, bytes);
#else
    (void)address;
    (void)bytes;
    (void)token;
    (void)index;
    return Status::Error(StatusCode::NotImplemented, "The dirty-page watch needs Windows or Linux");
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
#elif defined(__linux__)
    if (!address || bytes == 0) {
        return;
    }
    const uintptr_t address_value = reinterpret_cast<uintptr_t>(address);
    if (bytes - 1 > UINTPTR_MAX - address_value) {
        return;
    }
    const uintptr_t first = PageBase(address_value);
    const uintptr_t last = PageBase(address_value + bytes - 1) + kWatchPageBytes;
    if (last <= first) {
        return;
    }
    if (LinuxBackend() == XMemDirtyWatchBackend::UserfaultfdAsyncWriteProtect) {
        UffdUnwatchRange(first, last);
    } else {
        SignalUnwatchRange(first, last);
    }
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
#elif defined(__linux__)
    if (LinuxBackend() == XMemDirtyWatchBackend::UserfaultfdAsyncWriteProtect) {
        return UffdTakeDirty(token, out_indices);
    }
    return SignalTakeDirty(token, out_indices);
#else
    (void)token;
    return Status::Error(StatusCode::NotImplemented, "The dirty-page watch needs Windows or Linux");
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
#elif defined(__linux__)
    if (LinuxBackend() == XMemDirtyWatchBackend::UserfaultfdAsyncWriteProtect) {
        UffdForgetToken(token);
    } else {
        SignalForgetToken(token);
    }
#else
    (void)token;
#endif
}

void XMemDirtyPageWatch::SuspendWatchUnderToken(
    void* address, size_t bytes, uint64_t token,
    std::vector<XMemDirtyWatchSavedPage>& out_saved) noexcept {
#if defined(_WIN32)
    if (!address || bytes == 0) {
        return;
    }
    const uintptr_t address_value = reinterpret_cast<uintptr_t>(address);
    if (bytes - 1 > UINTPTR_MAX - address_value) {
        return;
    }
    const uintptr_t first = PageBase(address_value);
    const uintptr_t last = PageBase(address_value + bytes - 1) + kWatchPageBytes;
    if (last <= first) {
        return;
    }
    std::array<std::vector<uintptr_t>, kWatchShardCount> per_shard;
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        per_shard[ShardIndexOf(page)].push_back(page);
    }
    bool changed = false;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        if (per_shard[shard_index].empty()) {
            continue;
        }
        WatchShard& shard = WatchShards()[shard_index];
        std::lock_guard<std::mutex> lock(shard.mutex);
        for (uintptr_t page : per_shard[shard_index]) {
            auto it = shard.pages.find(page);
            if (it == shard.pages.end() || it->second.token != token) {
                continue;
            }
            if (it->second.watch_count > 1) {
                --it->second.watch_count;
                continue;
            }
            DWORD ignored = 0;
            VirtualProtect(reinterpret_cast<void*>(page), kWatchPageBytes,
                           it->second.original_protection, &ignored);
            XMemDirtyWatchSavedPage saved;
            saved.page = static_cast<uint64_t>(page);
            saved.index = it->second.index;
            saved.dirty = it->second.dirty ? 1u : 0u;
            out_saved.push_back(saved);
            shard.dirty.Clear(static_cast<uint64_t>(page));
            shard.pages.erase(it);
            NoteWatchedPageRemoved(shard_index);
            changed = true;
        }
    }
    if (changed) {
        InvalidatePermissionCacheNow();
    }
#else
    (void)address;
    (void)bytes;
    (void)token;
    (void)out_saved;
#endif
}

void XMemDirtyPageWatch::RestoreWatch(const std::vector<XMemDirtyWatchSavedPage>& saved,
                                     uint64_t token) noexcept {
#if defined(_WIN32)
    if (saved.empty()) {
        return;
    }
    XMemDirtyPageWatch& watch = XMemDirtyPageWatch::Instance();
    for (const XMemDirtyWatchSavedPage& page : saved) {
        if (!watch.Watch(reinterpret_cast<void*>(static_cast<uintptr_t>(page.page)),
                         kWatchPageBytes, token, page.index)
                 .ok()) {
            continue;
        }
        if (page.dirty == 0) {
            continue;
        }
        const uintptr_t page_base = static_cast<uintptr_t>(page.page);
        WatchShard& shard = WatchShards()[ShardIndexOf(page_base)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto it = shard.pages.find(page_base);
        if (it != shard.pages.end() && it->second.token == token) {
            it->second.dirty = true;
            shard.dirty.Set(static_cast<uint64_t>(page_base));
        }
    }
#else
    (void)saved;
    (void)token;
#endif
}

void XMemDirtyPageWatch::RestoreDirtyBits(const std::vector<XMemDirtyWatchSavedPage>& saved,
                                         uint64_t token) noexcept {
#if defined(_WIN32)
    bool changed = false;
    for (const XMemDirtyWatchSavedPage& page : saved) {
        if (page.dirty == 0) {
            continue;
        }
        const uintptr_t page_base = static_cast<uintptr_t>(page.page);
        WatchShard& shard = WatchShards()[ShardIndexOf(page_base)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto it = shard.pages.find(page_base);
        if (it != shard.pages.end() && it->second.token == token) {
            it->second.dirty = true;
            shard.dirty.Set(static_cast<uint64_t>(page_base));
            changed = true;
        }
    }
    if (changed) {
        InvalidatePermissionCacheNow();
    }
#else
    (void)saved;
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

bool XMemDirtyPageWatch::IsWatched(const void* address) const {
#if defined(_WIN32) || defined(__linux__)
    const uintptr_t page = PageBase(reinterpret_cast<uintptr_t>(address));
    WatchShard& shard = WatchShards()[ShardIndexOf(page)];
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock(shard.mutex);
#else
    ShardLockGuard lock(shard);
#endif
    return shard.pages.find(page) != shard.pages.end();
#else
    (void)address;
    return false;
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
#elif defined(__linux__)
    return static_cast<size_t>(Counters().watched_pages.load(std::memory_order_relaxed));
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
#elif defined(__linux__)
    size_t count = 0;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        WatchShard& shard = WatchShards()[shard_index];
        ShardLockGuard lock(shard);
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
#elif defined(__linux__)
    uint32_t count = 0;
    for (uint32_t shard_index = 0; shard_index < kWatchShardCount; ++shard_index) {
        if (Counters().shard_pages[shard_index].load(std::memory_order_relaxed) != 0) {
            ++count;
        }
    }
    return count;
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::HandledFaultCount() const {
#if defined(_WIN32)
    return LoadWatchCounter(&SharedWatchBlockForProcess()->faults);
#elif defined(__linux__)
    return Counters().faults.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::RejectedFaultCount() const {
#if defined(_WIN32)
    return LoadWatchCounter(&SharedWatchBlockForProcess()->rejected_faults);
#elif defined(__linux__)
    return Counters().rejected_faults.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::PageFailureCount() const {
#if defined(_WIN32)
    return LoadWatchCounter(&SharedWatchBlockForProcess()->page_failures);
#elif defined(__linux__)
    return Counters().page_failures.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::ProtectedRangeCount() const {
#if defined(_WIN32)
    return LoadWatchCounter(&SharedWatchBlockForProcess()->protected_ranges);
#elif defined(__linux__)
    return Counters().protected_ranges.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::WatchedByteCount() const {
#if defined(_WIN32)
    return LoadWatchCounter(&SharedWatchBlockForProcess()->watched_bytes);
#elif defined(__linux__)
    return Counters().watched_bytes.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

Status XMemDirtyPageWatch::PromoteCodePages(void* address, size_t bytes) {
#if defined(_WIN32)
    (void)address;
    (void)bytes;
    return Status::Error(StatusCode::NotImplemented,
                         "Code page promotion needs Linux madvise(MADV_COLLAPSE)");
#elif defined(__linux__)
    if (!address || bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A promoted range needs an address and a size");
    }
    if (!XMemHugeCodePagesSwitchOn()) {
        return Status::Error(StatusCode::NotImplemented,
                             "The BLACKWALL_XMEM_HUGE_CODE_PAGES switch is off");
    }
    if (!Capabilities().huge_page_collapse) {
        return Status::Error(StatusCode::NotImplemented,
                             "The host does not support madvise(MADV_COLLAPSE)");
    }
    const uintptr_t address_value = reinterpret_cast<uintptr_t>(address);
    if (bytes - 1 > UINTPTR_MAX - address_value) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The promoted range wraps past the top of the address space");
    }
    if ((address_value % kHugePageBytes) != 0 || (bytes % kHugePageBytes) != 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A promoted range must be 2 MiB aligned and a multiple of 2 MiB");
    }
    const uintptr_t first = PageBase(address_value);
    const uintptr_t last = PageBase(address_value + bytes - 1) + kWatchPageBytes;
    std::vector<HostMapping> mappings;
    if (!ReadHostMappings(mappings)) {
        return Status::Error(StatusCode::DeviceError, "The host memory map could not be read");
    }
    // Only read-execute mapped code pages are promoted: a writable data page
    // keeps its write tracking and is not collapsed here.
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        const int prot = HostProtectionForPage(mappings, page);
        if (prot < 0 || (prot & PROT_READ) == 0 || (prot & PROT_EXEC) == 0 ||
            (prot & PROT_WRITE) != 0) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Code page promotion needs a read-execute mapped range");
        }
    }
    for (uintptr_t page = first; page < last; page += kHugePageBytes) {
        if (madvise(reinterpret_cast<void*>(page), kHugePageBytes, MADV_COLLAPSE) != 0) {
            return Status::Error(StatusCode::DeviceError,
                                 "madvise(MADV_COLLAPSE) refused the code range");
        }
    }
    Counters().collapsed_ranges.fetch_add(1, std::memory_order_relaxed);
    Counters().collapsed_bytes.fetch_add(static_cast<uint64_t>(last - first),
                                         std::memory_order_relaxed);
    return Status::Ok();
#else
    (void)address;
    (void)bytes;
    return Status::Error(StatusCode::NotImplemented,
                         "Code page promotion needs Linux madvise(MADV_COLLAPSE)");
#endif
}

uint64_t XMemDirtyPageWatch::CollapsedRangeCount() const {
#if defined(__linux__)
    return Counters().collapsed_ranges.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::CollapsedByteCount() const {
#if defined(__linux__)
    return Counters().collapsed_bytes.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

const void* ReadXMemDirtyWatchShardsPointerForTest() {
#if defined(_WIN32)
    const std::wstring name = std::wstring(L"Local\\BlackwallXMemDirtyWatch-") +
                              std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedWatchBlock), name.c_str());
    if (mapping == nullptr) {
        return nullptr;
    }
    void* mapped = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedWatchBlock));
    if (mapped == nullptr) {
        CloseHandle(mapping);
        return nullptr;
    }
    SharedWatchBlock& block = *static_cast<SharedWatchBlock*>(mapped);
    const void* pointer = InterlockedCompareExchangePointer(&block.shards, nullptr, nullptr);
    UnmapViewOfFile(mapped);
    CloseHandle(mapping);
    return pointer;
#elif defined(__linux__)
    return static_cast<const void*>(&WatchShards());
#else
    return nullptr;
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
#elif defined(__linux__)
    {
        RegisteredRangeTable& table = RegisteredRanges();
        std::lock_guard<std::mutex> lock(table.mutex);
        view.registered_ranges = table.ranges.size();
    }
    view.watched_pages = static_cast<size_t>(Counters().watched_pages.load(std::memory_order_relaxed));
    view.protected_ranges = Counters().protected_ranges.load(std::memory_order_relaxed);
    view.watched_bytes = Counters().watched_bytes.load(std::memory_order_relaxed);
    view.handled_faults = Counters().faults.load(std::memory_order_relaxed);
#endif
    return view;
}

}  // namespace blackwall
