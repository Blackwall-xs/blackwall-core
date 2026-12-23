// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Demand-paged streaming of a title's assets.
//
// A title does not map its whole package: DirectStorage file requests name
// ranges of an XVD's user-data region and the console's memory manager faults
// the 4 KiB pages those ranges touch in on demand, keeping the pages it can
// afford resident and evicting the least recently used ones.  The counters the
// hardware exposes per stream (requests, faults, resident hits, read-ahead,
// evictions) are what a title's own streaming telemetry reads back.
//
// This is that view, kept off the XVD parser and the shim: the tracker owns
// the resident set and the counters, and reads a page through the callback it
// is given.  The counters are deterministic: the same request sequence over
// the same budget always reports the same numbers.

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::io {

// One page of a stream that a demand-paged request brought in.
struct StreamingPageRange {
    // The page's offset in the user-data region of the stream.
    uint64_t offset = 0;
    // The page's bytes: 4 KiB, or less at the end of the region.
    uint32_t length = 0;
    // Whether the page was read ahead of a fault rather than demanded.
    bool readahead = false;
};

// What a stream faulted in and read back.
struct StreamingPageFaultStats {
    // The demand-paged requests served.
    uint64_t requests = 0;
    // The pages those requests named.
    uint64_t pages_requested = 0;
    // The pages that were not resident and were read.
    uint64_t page_faults = 0;
    // The pages that were already resident (a fault the cache absorbed).
    uint64_t resident_hits = 0;
    // The pages read ahead of a fault.
    uint64_t readahead_pages = 0;
    // The pages dropped to stay inside the resident budget.
    uint64_t evictions = 0;
    // The bytes of the pages read (faults and read-ahead).
    uint64_t bytes_faulted = 0;
    // The pages resident after the last request.
    uint64_t resident_pages = 0;
    // The most pages the stream ever held at once.
    uint64_t peak_resident_pages = 0;
};

// The demand-paged view of one stream: a resident page set with an LRU
// eviction policy and the counters above.
class StreamingPageFaultTracker {
public:
    // The console's streaming page (the XVD's own page size).
    static constexpr uint32_t kPageSize = 4096;
    // The resident budget a stream starts with.
    static constexpr uint32_t kDefaultResidentPages = 512;
    // The smallest budget the tracker accepts.
    static constexpr uint32_t kMinResidentPages = 4;
    // The read-ahead a stream starts with.
    static constexpr uint32_t kDefaultReadaheadPages = 2;
    // The largest read-ahead the tracker accepts.
    static constexpr uint32_t kMaxReadaheadPages = 32;

    // Reads `size` bytes at `offset` of the stream's user-data region.
    using PageReader = std::function<Status(uint64_t offset, uint64_t size, std::vector<uint8_t>& out)>;

    StreamingPageFaultTracker() = default;
    StreamingPageFaultTracker(const StreamingPageFaultTracker&) = delete;
    StreamingPageFaultTracker& operator=(const StreamingPageFaultTracker&) = delete;

    // Sets the resident budget and the read-ahead, evicting the least recently
    // used pages when the budget shrinks.  The counters are kept.
    void Configure(uint32_t resident_pages, uint32_t readahead_pages);

    // Drops every resident page and zeroes the counters.
    void Reset();

    // Serves the demand-paged range [offset, offset + size): every page of it
    // that is not resident is read through `reader` and kept, the pages that
    // follow the range are read ahead, and the least recently used pages are
    // evicted to stay inside the budget.  `out_bytes` (when given) receives the
    // range's bytes, read out of the resident pages as they arrive, and
    // `out_faults` (when given) receives the pages this request faulted in, in
    // ascending offset order.
    Status Read(const PageReader& reader, uint64_t offset, uint64_t size,
                std::vector<uint8_t>* out_bytes, std::vector<StreamingPageRange>* out_faults);

    // Copies the resident page that holds `offset` under the tracker lock.
    // Answers false when the page is not resident; `out` may be null to test
    // residency only.
    bool ReadResidentPage(uint64_t offset, std::vector<uint8_t>* out) const;

    // The resident page that holds `offset`, or null. The returned view is a
    // per-thread copy taken under the lock, so eviction cannot invalidate it
    // until the next call on the same thread.
    const std::vector<uint8_t>* ResidentPage(uint64_t offset) const;

    StreamingPageFaultStats Stats() const;

    uint32_t resident_pages() const;
    uint32_t resident_limit() const;
    uint32_t readahead_pages() const;

private:
    struct Page {
        std::vector<uint8_t> bytes;
        uint64_t tick = 0;
    };

    // Reads one page through the reader and makes it resident. Called with the
    // tracker lock held on entry and held again on return; the lock is released
    // around the reader callback so a slow disk read does not stall the tracker.
    Status FaultPage(std::unique_lock<std::mutex>& lk, const PageReader& reader, uint64_t page,
                     bool readahead, std::vector<StreamingPageRange>* out_faults);
    // Copies [offset, offset + size) of a resident page into `out_bytes` at `at`.
    bool CopyResident(uint64_t page, uint64_t offset, uint64_t size, size_t at,
                      std::vector<uint8_t>* out_bytes) const;
    void EvictLocked();

    mutable std::mutex mu_;
    std::map<uint64_t, Page> pages_;
    uint32_t resident_pages_ = kDefaultResidentPages;
    uint32_t readahead_pages_ = kDefaultReadaheadPages;
    uint64_t tick_ = 0;
    StreamingPageFaultStats stats_{};
};

}  // namespace blackwall::io
