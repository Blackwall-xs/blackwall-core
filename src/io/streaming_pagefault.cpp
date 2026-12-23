// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/io/streaming_pagefault.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace blackwall::io {
namespace {

// The page a user-data offset falls in.
uint64_t PageIndex(uint64_t offset) {
    return offset / StreamingPageFaultTracker::kPageSize;
}

}  // namespace

void StreamingPageFaultTracker::Configure(uint32_t resident_pages, uint32_t readahead_pages) {
    std::lock_guard<std::mutex> lk(mu_);
    resident_pages_ = std::max(resident_pages, kMinResidentPages);
    readahead_pages_ = std::min(readahead_pages, kMaxReadaheadPages);
    EvictLocked();
    stats_.resident_pages = pages_.size();
}

void StreamingPageFaultTracker::Reset() {
    std::lock_guard<std::mutex> lk(mu_);
    pages_.clear();
    tick_ = 0;
    stats_ = StreamingPageFaultStats{};
}

Status StreamingPageFaultTracker::FaultPage(
    std::unique_lock<std::mutex>& lk,
    const PageReader& reader,
    uint64_t page,
    bool readahead,
    std::vector<StreamingPageRange>* out_faults) {
    std::vector<uint8_t> bytes;
    // The disk read runs with the tracker lock released: Stats(),
    // ReadResidentPage() and reads of other pages proceed while it is in flight.
    lk.unlock();
    const Status status = reader(page * kPageSize, kPageSize, bytes);
    lk.lock();
    if (!status.ok() || bytes.empty()) {
        // A page past the end of the region is not a fault: the read-ahead
        // simply stops there, and a demanded page past the end is an error.
        if (readahead) {
            return Status::Ok();
        }
        return status.ok()
                   ? Status::Error(StatusCode::InvalidArgument,
                                   "the demand-paged stream ended before the requested page")
                   : status;
    }

    // A concurrent read may have faulted the same page in while the reader ran:
    // the resident page wins and this fault counts as a resident hit, so the
    // page is read and charged once.
    auto resident = pages_.find(page);
    if (resident != pages_.end()) {
        ++stats_.resident_hits;
        resident->second.tick = ++tick_;
        return Status::Ok();
    }

    const uint32_t length = static_cast<uint32_t>(bytes.size());
    Page entry;
    entry.bytes = std::move(bytes);
    entry.tick = ++tick_;
    pages_[page] = std::move(entry);

    if (readahead) {
        ++stats_.readahead_pages;
    } else {
        ++stats_.page_faults;
    }
    stats_.bytes_faulted += length;
    if (out_faults) {
        StreamingPageRange range;
        range.offset = page * kPageSize;
        range.length = length;
        range.readahead = readahead;
        out_faults->push_back(range);
    }
    stats_.peak_resident_pages = std::max<uint64_t>(stats_.peak_resident_pages, pages_.size());
    EvictLocked();
    return Status::Ok();
}

bool StreamingPageFaultTracker::CopyResident(uint64_t page, uint64_t offset, uint64_t size,
                                             size_t at,
                                             std::vector<uint8_t>* out_bytes) const {
    if (!out_bytes) {
        return true;
    }
    auto it = pages_.find(page);
    if (it == pages_.end()) {
        return false;
    }
    if (size > (std::numeric_limits<uint64_t>::max)() - offset) {
        return false;
    }
    const std::vector<uint8_t>& bytes = it->second.bytes;
    const uint64_t page_start = page * kPageSize;
    const uint64_t first = std::max(offset, page_start);
    const uint64_t end = std::min(offset + size, page_start + bytes.size());
    if (end <= first) {
        return false;
    }
    const size_t in_page = static_cast<size_t>(first - page_start);
    const size_t length = static_cast<size_t>(end - first);
    if (in_page + length > bytes.size()) {
        return false;
    }
    std::memcpy(out_bytes->data() + at, bytes.data() + in_page, length);
    return true;
}

Status StreamingPageFaultTracker::Read(
    const PageReader& reader,
    uint64_t offset,
    uint64_t size,
    std::vector<uint8_t>* out_bytes,
    std::vector<StreamingPageRange>* out_faults) {
    if (!reader) {
        return Status::Error(StatusCode::InvalidArgument,
                             "a demand-paged stream needs a page reader");
    }

    if (size != 0 && offset > (std::numeric_limits<uint64_t>::max)() - size) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the demand-paged range wraps past the address space");
    }

    std::unique_lock<std::mutex> lk(mu_);
    ++stats_.requests;
    if (out_bytes) {
        out_bytes->assign(static_cast<size_t>(size), 0);
    }
    if (size == 0) {
        stats_.resident_pages = pages_.size();
        return Status::Ok();
    }

    const uint64_t first = PageIndex(offset);
    const uint64_t last = PageIndex(offset + size - 1u);
    for (uint64_t page = first; page <= last; ++page) {
        ++stats_.pages_requested;
        auto it = pages_.find(page);
        if (it != pages_.end()) {
            ++stats_.resident_hits;
            it->second.tick = ++tick_;
        } else {
            const Status status = FaultPage(lk, reader, page, false, out_faults);
            if (!status.ok()) {
                stats_.resident_pages = pages_.size();
                return status;
            }
        }
        // The page's slice of the range is copied out before anything else can
        // evict it: a later fault or a read-ahead may well have to make room.
        const uint64_t page_start = page * kPageSize;
        const uint64_t slice_end = std::min(offset + size, page_start + kPageSize);
        if (slice_end > page_start) {
            const size_t at = static_cast<size_t>(std::max(offset, page_start) - offset);
            if (!CopyResident(page, offset, size, at, out_bytes)) {
                stats_.resident_pages = pages_.size();
                return Status::Error(StatusCode::IoError, "a demand-paged page is short");
            }
        }
    }

    // The pages that follow the range are read ahead, after the range itself is
    // in hand, so the budget can never evict a page the request still needs.
    for (uint32_t ahead = 1; ahead <= readahead_pages_; ++ahead) {
        const uint64_t next = last + ahead;
        if (pages_.find(next) != pages_.end()) {
            continue;
        }
        // Read-ahead never fails a request: the resident set is what the
        // request needed, and the pages past the end of the stream are absent.
        (void)FaultPage(lk, reader, next, true, out_faults);
    }
    stats_.resident_pages = pages_.size();
    return Status::Ok();
}

void StreamingPageFaultTracker::EvictLocked() {
    while (pages_.size() > resident_pages_) {
        auto victim = pages_.begin();
        for (auto it = pages_.begin(); it != pages_.end(); ++it) {
            if (it->second.tick < victim->second.tick) {
                victim = it;
            }
        }
        pages_.erase(victim);
        ++stats_.evictions;
    }
    stats_.resident_pages = pages_.size();
}

bool StreamingPageFaultTracker::ReadResidentPage(uint64_t offset,
                                                 std::vector<uint8_t>* out) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = pages_.find(PageIndex(offset));
    if (it == pages_.end()) {
        return false;
    }
    if (out) {
        *out = it->second.bytes;
    }
    return true;
}

const std::vector<uint8_t>* StreamingPageFaultTracker::ResidentPage(uint64_t offset) const {
    // Kept for callers that want a view: the view is a per-thread copy taken
    // under the tracker lock, so eviction or Reset cannot make it dangle.
    thread_local std::vector<uint8_t> copy;
    if (!ReadResidentPage(offset, &copy)) {
        return nullptr;
    }
    return &copy;
}

StreamingPageFaultStats StreamingPageFaultTracker::Stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    StreamingPageFaultStats stats = stats_;
    stats.resident_pages = pages_.size();
    return stats;
}

uint32_t StreamingPageFaultTracker::resident_pages() const {
    std::lock_guard<std::mutex> lk(mu_);
    return static_cast<uint32_t>(pages_.size());
}

uint32_t StreamingPageFaultTracker::resident_limit() const {
    std::lock_guard<std::mutex> lk(mu_);
    return resident_pages_;
}

uint32_t StreamingPageFaultTracker::readahead_pages() const {
    std::lock_guard<std::mutex> lk(mu_);
    return readahead_pages_;
}

}  // namespace blackwall::io
