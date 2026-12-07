// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/kernel/xmem_dirty_watch.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace blackwall {

namespace {

// The granularity of the host's page protection, which is the granularity the
// fault reports: the console's 64 KiB frame is sixteen of these, so a caller
// asks for its own page size and the watch answers per protection page.
constexpr size_t kWatchPageBytes = 4096;

#if defined(_WIN32)

struct WatchedPage {
    uint64_t token = 0;
    uint32_t index = 0;
    DWORD original_protection = PAGE_READWRITE;
    bool dirty = false;
};

// The pages being watched, by the address of the protection page they start
// at. A page is one entry: watching the same page twice replaces the entry,
// which is what a caller re-mapping a view over the same address asks for.
std::mutex& WatchMutex() {
    static std::mutex mutex;
    return mutex;
}

std::map<uintptr_t, WatchedPage>& WatchedPages() {
    static std::map<uintptr_t, WatchedPage> pages;
    return pages;
}

std::atomic<uint64_t>& Faults() {
    static std::atomic<uint64_t> faults{0};
    return faults;
}

std::atomic<uint64_t>& RejectedFaults() {
    static std::atomic<uint64_t> rejected{0};
    return rejected;
}

std::atomic<uint64_t>& PageFailures() {
    static std::atomic<uint64_t> failures{0};
    return failures;
}

uintptr_t PageBase(uintptr_t address) {
    return address & ~(static_cast<uintptr_t>(kWatchPageBytes) - 1);
}

// The handler answers a write to a page the watch holds: the page is marked,
// made writable for the thread that faulted, and the instruction retried.
// Every other fault is passed on untouched, so the runner's own crash paths
// still see theirs.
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
    DWORD previous = 0;
    {
        std::lock_guard<std::mutex> lock(WatchMutex());
        auto it = WatchedPages().find(page);
        if (it == WatchedPages().end()) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        it->second.dirty = true;
        if (!VirtualProtect(reinterpret_cast<void*>(page), kWatchPageBytes, PAGE_READWRITE,
                            &previous)) {
            // A page that cannot be made writable cannot be written: the fault
            // is not the watch's any more and passes on as it would have.
            RejectedFaults().fetch_add(1, std::memory_order_relaxed);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        Faults().fetch_add(1, std::memory_order_relaxed);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

std::atomic<bool>& HandlerInstalled() {
    static std::atomic<bool> installed{false};
    return installed;
}

// Installs the handler once. The lock is the watch's own, so `Watch` holds it
// and the handler is never added twice.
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
    const uintptr_t first = PageBase(reinterpret_cast<uintptr_t>(address));
    const uintptr_t last = PageBase(reinterpret_cast<uintptr_t>(address) + bytes - 1) + kWatchPageBytes;
    std::lock_guard<std::mutex> lock(WatchMutex());
    if (!InstallHandlerLocked()) {
        return Status::Error(StatusCode::DeviceError, "The dirty-page exception handler could not be installed");
    }
    // Protected first, recorded second: a page that cannot be protected never
    // becomes an entry, and an entry is never left on an unprotected page.
    std::vector<std::pair<uintptr_t, DWORD>> done;
    done.reserve((last - first) / kWatchPageBytes);
    for (uintptr_t page = first; page < last; page += kWatchPageBytes) {
        DWORD previous = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(page), kWatchPageBytes, PAGE_READONLY, &previous)) {
            // Roll the range back: the pages this call already protected go
            // back to the protection they had, and no entry is recorded.
            for (const auto& [done_page, done_protection] : done) {
                DWORD ignored = 0;
                VirtualProtect(reinterpret_cast<void*>(done_page), kWatchPageBytes, done_protection,
                               &ignored);
            }
            PageFailures().fetch_add(1, std::memory_order_relaxed);
            return Status::Error(StatusCode::DeviceError, "A page of the watched range could not be protected");
        }
        done.emplace_back(page, previous);
        WatchedPage& entry = WatchedPages()[page];
        entry.token = token;
        entry.index = index;
        entry.original_protection = previous;
        entry.dirty = false;
    }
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
    const uintptr_t first = PageBase(reinterpret_cast<uintptr_t>(address));
    const uintptr_t last = PageBase(reinterpret_cast<uintptr_t>(address) + bytes - 1) + kWatchPageBytes;
    std::lock_guard<std::mutex> lock(WatchMutex());
    auto it = WatchedPages().lower_bound(first);
    while (it != WatchedPages().end() && it->first < last) {
        DWORD ignored = 0;
        VirtualProtect(reinterpret_cast<void*>(it->first), kWatchPageBytes, it->second.original_protection,
                       &ignored);
        it = WatchedPages().erase(it);
    }
#else
    (void)address;
    (void)bytes;
#endif
}

Status XMemDirtyPageWatch::TakeDirty(uint64_t token, std::vector<uint32_t>& out_indices) {
    out_indices.clear();
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock(WatchMutex());
    for (auto& [page, entry] : WatchedPages()) {
        if (entry.token != token || !entry.dirty) {
            continue;
        }
        entry.dirty = false;
        // Re-armed before it is reported: a write that lands after this point
        // faults again and belongs to the next answer, so no write is lost and
        // none is reported twice.
        DWORD previous = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(page), kWatchPageBytes, PAGE_READONLY, &previous)) {
            PageFailures().fetch_add(1, std::memory_order_relaxed);
        }
        out_indices.push_back(entry.index);
    }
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
    std::lock_guard<std::mutex> lock(WatchMutex());
    for (auto it = WatchedPages().begin(); it != WatchedPages().end();) {
        if (it->second.token == token) {
            DWORD ignored = 0;
            VirtualProtect(reinterpret_cast<void*>(it->first), kWatchPageBytes,
                           it->second.original_protection, &ignored);
            it = WatchedPages().erase(it);
            continue;
        }
        ++it;
    }
#else
    (void)token;
#endif
}

size_t XMemDirtyPageWatch::WatchedPageCount() const {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock(WatchMutex());
    return WatchedPages().size();
#else
    return 0;
#endif
}

size_t XMemDirtyPageWatch::WatchedPageCountFor(uint64_t token) const {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock(WatchMutex());
    size_t count = 0;
    for (const auto& entry : WatchedPages()) {
        if (entry.second.token == token) {
            ++count;
        }
    }
    return count;
#else
    (void)token;
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::HandledFaultCount() const {
#if defined(_WIN32)
    return Faults().load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::RejectedFaultCount() const {
#if defined(_WIN32)
    return RejectedFaults().load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t XMemDirtyPageWatch::PageFailureCount() const {
#if defined(_WIN32)
    return PageFailures().load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

}  // namespace blackwall
