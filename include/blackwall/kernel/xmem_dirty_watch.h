// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall {

// Issue #1009: which host mechanism serves the dirty-page watch. Windows puts
// the watched pages under a read-only protection and answers the write fault
// in a vectored exception handler. Linux probes userfaultfd asynchronous
// write-protect (`UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED`) with
// the pagemap `PAGEMAP_SCAN` ioctl, and falls back to `mprotect` plus a
// `SA_SIGINFO` `SIGSEGV` handler with the same radix dirty bitmaps when the
// kernel or the process cannot use userfaultfd.
enum class XMemDirtyWatchBackend : uint32_t {
    None = 0,
    SignalMprotect = 1,
    UserfaultfdAsyncWriteProtect = 2,
    WindowsVehReadOnly = 3,
};

// Issue #1009: what the host offers the watch, probed once per process.
struct XMemDirtyWatchProbe {
    bool signal_mprotect = false;
    bool userfaultfd_async_wp = false;
    bool pagemap_scan = false;
    bool huge_page_collapse = false;
    XMemDirtyWatchBackend backend = XMemDirtyWatchBackend::None;
};

// Issue #1065: one watched host page saved before a remap forgets it.
struct XMemDirtyWatchSavedPage {
    uint64_t page = 0;
    uint32_t index = 0;
    uint32_t dirty = 0;
};

// A read-only write watch for section views.
//
// The host's `MEM_WRITE_WATCH` flag belongs to `VirtualAlloc`, so it cannot be
// asked for on a view of a section: a title's writes into its physical memory
// - which the console maps into the title's own address space and which the
// host maps with `MapViewOfFile3` - are invisible to `GetWriteWatch`. A
// read-only view is not invisible: the first write to a page faults, and a
// vectored exception handler records the page, makes it writable for the
// thread that faulted and lets the instruction run again. That is the same
// answer `MEM_WRITE_WATCH` gives:
//
//   * a page written since the last ask is reported, and reported once;
//   * asking for the pages re-arms them, so a write after the ask faults again;
//   * the granularity is the host's 4 KiB protection page, whatever the size
//     of the console page the caller watched.
//
// The watch is a process-wide singleton because one exception handler serves
// every store and every region. Each watched page carries the caller's own
// token and index: the store watches the pages of a PFN with its own token and
// the PFN as the index, and the unified manager watches the pages of a
// physical region with the region id as the token and the page's offset in the
// region as the index. Two views of the same physical page - the aliasing the
// console allows and the host's `MapViewOfFile` gives for free - are two
// watched pages with the same token and index, and a write through either one
// marks that index once.
//
// The one lock the singleton used to hold over every watched page is gone
// (F80): the pages are striped over 64 address shards of 64 MiB each, every
// shard keeps its own mutex and its own journal, and the exception handler
// takes only the lock of the page it answers. A take walks the shards one at
// a time, so a caller that asks for the dirty pages holds one 64 MiB stripe's
// lock at a time instead of the whole process's.
//
// Nothing here changes the default behaviour: the watch only exists when a
// caller watches a page, and the default mapping mode is never protected.
class XMemDirtyPageWatch {
public:
    // The process's watch.
    static XMemDirtyPageWatch& Instance();

    // Whether the host can serve the watch at all.
    static bool Supported() noexcept;

    // Issue #1009: the host probe behind the watch and the backend that
    // serves it. The probe runs once per process and both calls return the
    // cached answer.
    static XMemDirtyWatchProbe Probe() noexcept;
    static XMemDirtyWatchBackend Backend() noexcept;
    static const char* BackendName(XMemDirtyWatchBackend backend) noexcept;

    // Watches every host page of `[address, address + bytes)` under `token`
    // and `index`. The pages are protected read-only, so a write to any of
    // them is a fault the handler answers. The call is whole: a page that
    // cannot be protected leaves no page of the range watched.
    Status Watch(void* address, size_t bytes, uint64_t token, uint32_t index);

    // Stops watching `[address, address + bytes)`. The pages are left
    // writable, because the caller is about to drop the view they belong to.
    void Unwatch(void* address, size_t bytes) noexcept;

    // The indices of `token` whose pages were written since the last call, in
    // ascending order and each at most once. The pages are re-armed, so the
    // next call reports only the writes after this one.
    Status TakeDirty(uint64_t token, std::vector<uint32_t>& out_indices);

    // Stops watching every page of `token`, for a region that is going away.
    void Forget(uint64_t token) noexcept;

    // Issue #1065: suspends the watch of [address, address + bytes) under
    // `token` for a view that is about to be replaced, recording every host
    // page that was watched under that token and whether it was waiting in the
    // dirty journal. RestoreWatch puts the saved pages back with the same token
    // and index and restores their dirty bits, so a failed remap rollback leaves
    // the watch exactly as it found it.
    void SuspendWatchUnderToken(void* address, size_t bytes, uint64_t token,
                                std::vector<XMemDirtyWatchSavedPage>& out_saved) noexcept;
    void RestoreWatch(const std::vector<XMemDirtyWatchSavedPage>& saved,
                      uint64_t token) noexcept;
    // Marks the saved pages that are already watched under `token` dirty again,
    // without touching their protection, for a remap that re-armed them itself.
    void RestoreDirtyBits(const std::vector<XMemDirtyWatchSavedPage>& saved,
                          uint64_t token) noexcept;

    // Range registration (issue #847). A guest XMem allocation is armed with
    // the dirty-page watch before any host view of it exists: the range it
    // names is recorded here, so the watch answers which guest ranges a run
    // armed even when no page of one has been watched yet. Registration is
    // bookkeeping only and makes no platform call.
    Status RegisterRange(uint64_t base, uint64_t size);
    void UnregisterRange(uint64_t base, uint64_t size) noexcept;
    bool IsRangeRegistered(uint64_t base, uint64_t size) const;
    size_t RegisteredRangeCount() const;

    // Issue #1066: whether the host page holding `address` is currently
    // watched. The console CLZERO VEH uses it to raise the write fault only
    // for a page whose own handler (the watch) will answer it, and to let the
    // hardware fault continue at the guest RIP for a page nobody watches.
    bool IsWatched(const void* address) const;

    size_t WatchedPageCount() const;
    // The host pages watched under one token.
    size_t WatchedPageCountFor(uint64_t token) const;
    // How many of the 64 address shards hold at least one watched page (F80).
    // The watch stripes its pages and its lock over 64 MiB address shards, so
    // a count past one says the watched pages do not all meet one lock.
    uint32_t WatchedShardCount() const;
    uint64_t HandledFaultCount() const;
    uint64_t RejectedFaultCount() const;
    uint64_t PageFailureCount() const;
    // Issue #942: successful range protections and the bytes they covered, so
    // a caller that protects guest section views can report them beside the
    // existing page failure count.
    uint64_t ProtectedRangeCount() const;
    uint64_t WatchedByteCount() const;

    // Issue #1009: collapse a read-execute mapped code range to 2 MiB huge
    // pages with madvise(MADV_COLLAPSE). Opt-in: the call is refused unless
    // BLACKWALL_XMEM_HUGE_CODE_PAGES is exactly `1` and the host supports
    // collapse, and the range must be 2 MiB aligned, 2 MiB sized and mapped
    // read-execute. Linux only; Windows refuses with NotImplemented.
    Status PromoteCodePages(void* address, size_t bytes);
    uint64_t CollapsedRangeCount() const;
    uint64_t CollapsedByteCount() const;

private:
    XMemDirtyPageWatch() = default;
};

// Issue #1014: the process-shared control and telemetry fields of the watch,
// as a fresh view of the process-scoped mapping reads them. Test seam only.
struct XMemDirtyWatchSharedView {
    size_t registered_ranges = 0;
    size_t watched_pages = 0;
    uint64_t protected_ranges = 0;
    uint64_t watched_bytes = 0;
    uint64_t handled_faults = 0;
};

XMemDirtyWatchSharedView ReadXMemDirtyWatchSharedViewForTest();

// Issue #1065: the process-shared shard table pointer as a fresh attachment to
// the PID mapping reads it. Test seam only.
const void* ReadXMemDirtyWatchShardsPointerForTest();

// Issue #1009 test seam: force the signal fallback backend (mprotect plus a
// SA_SIGINFO SIGSEGV handler) so the fallback path is exercised even on a host
// whose kernel offers userfaultfd asynchronous write-protect. Call before the
// first Watch of the process.
void ForceXMemDirtyWatchSignalBackendForTest(bool force) noexcept;

}  // namespace blackwall
