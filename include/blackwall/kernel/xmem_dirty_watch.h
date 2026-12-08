// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall {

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
// Nothing here changes the default behaviour: the watch only exists when a
// caller watches a page, and the default mapping mode is never protected.
class XMemDirtyPageWatch {
public:
    // The process's watch.
    static XMemDirtyPageWatch& Instance();

    // Whether the host can serve the watch at all.
    static bool Supported() noexcept;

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

    size_t WatchedPageCount() const;
    // The host pages watched under one token.
    size_t WatchedPageCountFor(uint64_t token) const;
    uint64_t HandledFaultCount() const;
    uint64_t RejectedFaultCount() const;
    uint64_t PageFailureCount() const;

private:
    XMemDirtyPageWatch() = default;
};

}  // namespace blackwall
