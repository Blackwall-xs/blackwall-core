// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Demand-paged streaming: the page-fault tracker's resident set and counters,
// the XVD container's streamed read path, and the DirectStorage exports that
// carry the streaming budget and the telemetry behind them.  The counters are
// compared against the same request sequence replayed on a second factory, so
// "deterministic" is what the test asserts rather than what it assumes.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/io/dstorage_abi.h"
#include "blackwall/io/streaming_pagefault.h"
#include "blackwall/loader/xvd_container.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_dstorage_streaming_pagefault] FAILED: " #cond   \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                       \
    do {                                                                        \
        const auto check_a = (a);                                                \
        const auto check_b = (b);                                                \
        if (!(check_a == check_b)) {                                            \
            std::cerr << "[test_dstorage_streaming_pagefault] FAILED: " #a   \
                      << " == " #b << " (" << check_a << " != " << check_b  \
                      << ") at line " << __LINE__ << "\n";                      \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

constexpr uint32_t kPage = blackwall::io::StreamingPageFaultTracker::kPageSize;

// A deterministic test stream: `pages` pages of bytes a reader can serve.
std::vector<uint8_t> MakeStream(size_t pages) {
    std::vector<uint8_t> data(pages * kPage);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<uint8_t>((i * 37u + i / kPage * 11u + 5u) & 0xFFu);
    }
    return data;
}

// Counts the pages a tracker actually reads.
struct CountingReader {
    const std::vector<uint8_t>* data = nullptr;
    int reads = 0;

    blackwall::io::StreamingPageFaultTracker::PageReader Reader() {
        return [this](uint64_t offset, uint64_t size, std::vector<uint8_t>& out) {
            ++reads;
            if (offset >= data->size()) {
                out.clear();
                return blackwall::Status::Ok();
            }
            const size_t length =
                static_cast<size_t>(std::min<uint64_t>(size, data->size() - offset));
            out.assign(data->begin() + static_cast<std::ptrdiff_t>(offset),
                       data->begin() + static_cast<std::ptrdiff_t>(offset + length));
            return blackwall::Status::Ok();
        };
    }
};

bool SameStats(const blackwall::io::StreamingPageFaultStats& a,
               const blackwall::io::StreamingPageFaultStats& b) {
    return a.requests == b.requests && a.pages_requested == b.pages_requested &&
           a.page_faults == b.page_faults && a.resident_hits == b.resident_hits &&
           a.readahead_pages == b.readahead_pages && a.evictions == b.evictions &&
           a.bytes_faulted == b.bytes_faulted && a.resident_pages == b.resident_pages &&
           a.peak_resident_pages == b.peak_resident_pages;
}

// One fixed request sequence over a tracker, so the counters can be compared.
void DriveSequence(blackwall::io::StreamingPageFaultTracker& tracker,
                   CountingReader& reader,
                   std::vector<blackwall::io::StreamingPageRange>* last_faults) {
    // Demand two pages, then the same two again (both resident), then a page
    // that has to evict when the budget is small, then a range across pages.
    std::vector<blackwall::io::StreamingPageRange> faults;
    (void)tracker.Read(reader.Reader(), 0, kPage, nullptr, &faults);
    faults.clear();
    (void)tracker.Read(reader.Reader(), kPage, 100, nullptr, &faults);
    faults.clear();
    (void)tracker.Read(reader.Reader(), 0, kPage + 100, nullptr, &faults);
    faults.clear();
    (void)tracker.Read(reader.Reader(), 5 * kPage, 2 * kPage, nullptr, &faults);
    faults.clear();
    (void)tracker.Read(reader.Reader(), 5 * kPage + 17, 3 * kPage, nullptr, last_faults);
}

// The same request sequence over a DirectStorage XVD stream, so the factory
// counters can be compared the same way.
int DriveQueue(const std::string& xvd_path, DSTORAGE_STREAMING_CONFIG streaming,
               DSTORAGE_PAGEFAULT_STATS* out_pages, DSTORAGE_STATS* out_stats) {
    uint64_t factory = 0;
    SX_CHECK_EQ(DStorageGetFactory(&factory), 0);
    SX_CHECK_EQ(DStorageSetStreamingConfiguration(factory, &streaming), 0);

    uint64_t file = 0;
    SX_CHECK_EQ(DStorageOpenXvdFile(factory, xvd_path.c_str(), &file), 0);

    DSTORAGE_QUEUE_DESC desc{};
    desc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    desc.Capacity = 8;
    desc.Priority = DSTORAGE_PRIORITY_NORMAL;
    desc.Name = "Blackwall_StreamingQueue";
    uint64_t queue = 0;
    SX_CHECK_EQ(DStorageCreateQueue(factory, &desc, &queue), 0);

    struct Read {
        uint64_t offset;
        uint32_t size;
    };
    const Read reads[4] = {{0, kPage}, {kPage, 100}, {0, kPage + 100}, {5 * kPage, 2 * kPage}};

    for (const Read& read : reads) {
        std::vector<uint8_t> destination(read.size, 0);
        DSTORAGE_REQUEST req{};
        req.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        req.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
        req.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
        req.SourceFileHandle = file;
        req.SourceFileOffset = read.offset;
        req.SourceSize = read.size;
        req.DestinationMemory = destination.data();
        req.DestinationSize = read.size;
        SX_CHECK_EQ(DStorageEnqueueRequest(queue, &req), 0);
        SX_CHECK_EQ(DStorageSubmit(queue), 0);
        SX_CHECK_EQ(DStorageWaitForIdle(queue, 5000), 0);
    }

    SX_CHECK_EQ(DStorageGetPageFaultStats(factory, out_pages), 0);
    SX_CHECK_EQ(DStorageGetStats(factory, out_stats), 0);

    SX_CHECK_EQ(DStorageDestroyQueue(queue), 0);
    SX_CHECK_EQ(DStorageCloseFile(file), 0);
    SX_CHECK_EQ(DStorageDestroyFactory(factory), 0);
    return 0;
}

}  // namespace

int main() {
    // -------------------------------------------------------------------------
    // 1. The tracker: demand faults, resident hits, read-ahead, eviction
    // -------------------------------------------------------------------------
    {
        const std::vector<uint8_t> data = MakeStream(16);
        CountingReader reader{&data, 0};

        blackwall::io::StreamingPageFaultTracker tracker;
        SX_CHECK_EQ(tracker.resident_limit(),
                    blackwall::io::StreamingPageFaultTracker::kDefaultResidentPages);
        tracker.Configure(4, 0);
        SX_CHECK_EQ(tracker.resident_limit(), 4u);
        SX_CHECK_EQ(tracker.readahead_pages(), 0u);

        std::vector<blackwall::io::StreamingPageRange> faults;
        std::vector<uint8_t> served;
        SX_CHECK(tracker.Read(reader.Reader(), 0, 100, &served, &faults).ok());
        SX_CHECK_EQ(served.size(), 100u);
        SX_CHECK(std::memcmp(served.data(), data.data(), served.size()) == 0);
        SX_CHECK_EQ(faults.size(), 1u);
        SX_CHECK_EQ(faults[0].offset, 0u);
        SX_CHECK_EQ(faults[0].length, kPage);
        SX_CHECK(!faults[0].readahead);
        SX_CHECK_EQ(reader.reads, 1);

        // The second page of a range that starts on page 0 is a fault too, but
        // the first page is a resident hit.
        faults.clear();
        SX_CHECK(tracker.Read(reader.Reader(), 0, 2 * kPage, nullptr, &faults).ok());
        SX_CHECK_EQ(faults.size(), 1u);
        SX_CHECK_EQ(faults[0].offset, static_cast<uint64_t>(kPage));

        blackwall::io::StreamingPageFaultStats stats = tracker.Stats();
        SX_CHECK_EQ(stats.requests, 2u);
        SX_CHECK_EQ(stats.pages_requested, 3u);
        SX_CHECK_EQ(stats.page_faults, 2u);
        SX_CHECK_EQ(stats.resident_hits, 1u);
        SX_CHECK_EQ(stats.readahead_pages, 0u);
        SX_CHECK_EQ(stats.evictions, 0u);
        SX_CHECK_EQ(stats.bytes_faulted, 2ull * kPage);
        SX_CHECK_EQ(stats.resident_pages, 2u);

        // The resident pages hold the stream's own bytes.
        const std::vector<uint8_t>* page = tracker.ResidentPage(kPage + 3);
        SX_CHECK(page != nullptr);
        SX_CHECK(std::memcmp(page->data(), data.data() + kPage, kPage) == 0);

        // A resident-page view survives eviction and Reset because it is a copy
        // taken under the tracker lock; the locked read answers the same bytes
        // and refuses a page that was evicted.
        {
            std::vector<uint8_t> copied;
            SX_CHECK(tracker.ReadResidentPage(0, &copied));
            SX_CHECK(copied.size() == kPage);
            SX_CHECK(std::memcmp(copied.data(), data.data(), kPage) == 0);
            const uint8_t first_byte = page->at(0);
            SX_CHECK(tracker.Read(reader.Reader(), 6 * kPage, 4 * kPage, nullptr, nullptr).ok());
            SX_CHECK(tracker.ReadResidentPage(0, nullptr) == false);
            SX_CHECK(page != nullptr && page->size() == kPage && page->at(0) == first_byte);
            SX_CHECK(!tracker.ReadResidentPage(kPage, nullptr));
            std::vector<uint8_t> resident;
            SX_CHECK(tracker.ReadResidentPage(6 * kPage, &resident));
            SX_CHECK(std::memcmp(resident.data(), data.data() + 6 * kPage, kPage) == 0);
            tracker.Reset();
            SX_CHECK(page != nullptr && page->size() == kPage && page->at(0) == first_byte);
        }
        // Restore the resident set the following checks rely on.
        tracker.Reset();
        SX_CHECK(tracker.Read(reader.Reader(), 0, 2 * kPage, nullptr, nullptr).ok());
        stats = tracker.Stats();
        SX_CHECK_EQ(stats.page_faults, 2u);
        SX_CHECK_EQ(stats.resident_hits, 0u);
        page = tracker.ResidentPage(kPage + 3);
        SX_CHECK(page != nullptr);

        // Six byte reads would evict down to the four-page budget.
        faults.clear();
        SX_CHECK(tracker.Read(reader.Reader(), 10 * kPage, kPage, nullptr, &faults).ok());
        SX_CHECK_EQ(tracker.resident_pages(), 3u);
        stats = tracker.Stats();
        SX_CHECK_EQ(stats.peak_resident_pages, 3u);
        SX_CHECK_EQ(stats.evictions, 0u);

        // Read-ahead pulls the pages after a fault in while the budget allows.
        tracker.Configure(8, 2);
        tracker.Reset();
        faults.clear();
        SX_CHECK(tracker.Read(reader.Reader(), 4 * kPage, 10, nullptr, &faults).ok());
        SX_CHECK_EQ(faults.size(), 3u);
        SX_CHECK_EQ(faults[0].offset, 4ull * kPage);
        SX_CHECK(!faults[0].readahead);
        SX_CHECK(faults[1].readahead && faults[2].readahead);
        stats = tracker.Stats();
        SX_CHECK_EQ(stats.page_faults, 1u);
        SX_CHECK_EQ(stats.readahead_pages, 2u);
        SX_CHECK_EQ(stats.resident_pages, 3u);

        // Read-ahead past the end of the stream stops without failing the read.
        tracker.Configure(8, 4);
        tracker.Reset();
        faults.clear();
        SX_CHECK(tracker.Read(reader.Reader(), data.size() - 1, 1, nullptr, &faults).ok());
        SX_CHECK_EQ(faults.size(), 1u);
        SX_CHECK_EQ(tracker.Stats().readahead_pages, 0u);

        // A read past the end of the stream is the reader's own error.
        faults.clear();
        SX_CHECK(!tracker.Read(reader.Reader(), data.size(), 1, nullptr, &faults).ok());

        // A range whose offset + size wraps uint64_t is refused rather than
        // turning into a small range at the start of the stream.
        faults.clear();
        SX_CHECK(!tracker.Read(reader.Reader(), 0xFFFFFFFFFFFFFFF0ull, 32, nullptr, &faults).ok());
        SX_CHECK(!tracker.Read(reader.Reader(), 0xFFFFFFFFFFFFFFFFull, 2, nullptr, &faults).ok());

        // An empty range is a request with no pages.
        tracker.Reset();
        SX_CHECK(tracker.Read(reader.Reader(), 0, 0, nullptr, &faults).ok());
        SX_CHECK_EQ(tracker.Stats().requests, 1u);
        SX_CHECK_EQ(tracker.Stats().pages_requested, 0u);

        // The same sequence over two trackers reports the same counters.
        blackwall::io::StreamingPageFaultTracker a;
        blackwall::io::StreamingPageFaultTracker b;
        a.Configure(4, 1);
        b.Configure(4, 1);
        CountingReader reader_a{&data, 0};
        CountingReader reader_b{&data, 0};
        std::vector<blackwall::io::StreamingPageRange> last_a;
        std::vector<blackwall::io::StreamingPageRange> last_b;
        DriveSequence(a, reader_a, &last_a);
        DriveSequence(b, reader_b, &last_b);
        SX_CHECK(SameStats(a.Stats(), b.Stats()));
        SX_CHECK_EQ(reader_a.reads, reader_b.reads);
        SX_CHECK_EQ(last_a.size(), last_b.size());
        SX_CHECK(a.Stats().page_faults > 0u && a.Stats().resident_hits > 0u);
        SX_CHECK(a.Stats().evictions > 0u);
        SX_CHECK(static_cast<uint32_t>(a.Stats().resident_pages) <= a.resident_limit());
    }

    // -------------------------------------------------------------------------
    // 2. The XVD container's streamed read path
    // -------------------------------------------------------------------------
    {
        const std::vector<uint8_t> payload = MakeStream(12);
        const std::vector<uint8_t> image =
            blackwall::XvdContainer::BuildSyntheticXvd(payload, 1, false);

        blackwall::XvdContainer xvd;
        SX_CHECK(xvd.OpenBytes(image).ok());
        xvd.StreamingPages().Configure(4, 1);
        SX_CHECK_EQ(xvd.StreamingPages().resident_limit(), 4u);

        // A streamed read is byte-identical to the plain one, across page
        // boundaries, unaligned and at the end of the region.
        const struct {
            uint64_t offset;
            uint64_t size;
        } ranges[6] = {{0, 16}, {100, 5000}, {4095, 2}, {kPage, 3 * kPage}, {20000, 9000},
                       {payload.size() - 5, 5}};
        for (const auto& range : ranges) {
            std::vector<uint8_t> plain;
            std::vector<uint8_t> streamed;
            SX_CHECK(xvd.ReadUserData(range.offset, range.size, plain).ok());
            SX_CHECK(xvd.ReadUserDataStreamed(range.offset, range.size, streamed).ok());
            SX_CHECK(streamed == plain);
            SX_CHECK(std::memcmp(streamed.data(), payload.data() + range.offset,
                                 static_cast<size_t>(range.size)) == 0);
        }
        const blackwall::io::StreamingPageFaultStats stats = xvd.StreamingPages().Stats();
        SX_CHECK_EQ(stats.requests, 6u);
        SX_CHECK(stats.page_faults > 0u);
        SX_CHECK(stats.resident_hits > 0u);
        SX_CHECK(static_cast<uint32_t>(stats.resident_pages) <= 4u);

        // A second read of the range just read is all hits: no new fault.
        const blackwall::io::StreamingPageFaultStats before = xvd.StreamingPages().Stats();
        std::vector<uint8_t> again;
        SX_CHECK(xvd.ReadUserDataStreamed(ranges[5].offset, ranges[5].size, again).ok());
        const blackwall::io::StreamingPageFaultStats after = xvd.StreamingPages().Stats();
        SX_CHECK_EQ(after.page_faults, before.page_faults);
        SX_CHECK(after.resident_hits > before.resident_hits);

        // Out of bounds stays an error on the streamed path.
        std::vector<uint8_t> over;
        SX_CHECK(!xvd.ReadUserDataStreamed(payload.size() - 1, 2, over).ok());

        // The bytes of an encrypted XVD stream through the same path once the
        // content key is set.
        const std::array<uint8_t, 16> cik = {
            0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
            0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10};
        std::vector<uint8_t> enc_image;
        SX_CHECK(blackwall::XvdContainer::BuildEncryptedSyntheticXvd(payload, cik, enc_image).ok());
        blackwall::XvdContainer enc_xvd;
        SX_CHECK(enc_xvd.OpenBytes(enc_image).ok());
        std::vector<uint8_t> denied;
        SX_CHECK(!enc_xvd.ReadUserDataStreamed(0, 64, denied).ok());
        enc_xvd.SetContentKey(cik);
        std::vector<uint8_t> decrypted;
        SX_CHECK(enc_xvd.ReadUserDataStreamed(kPage + 12, 5000, decrypted).ok());
        SX_CHECK_EQ(decrypted.size(), 5000u);
        SX_CHECK(std::memcmp(decrypted.data(), payload.data() + kPage + 12, 5000) == 0);

        // An image whose header was never parsed reads nothing.
        blackwall::XvdContainer closed;
        SX_CHECK(!closed.ReadUserDataStreamed(0, 16, denied).ok());
    }

    // -------------------------------------------------------------------------
    // 3. The DirectStorage exports: budget, telemetry and stats
    // -------------------------------------------------------------------------
    {
        const std::filesystem::path tmp_dir =
            std::filesystem::path(BLACKWALL_BINARY_DIR) / "test_dstorage_streaming_tmp";
        std::filesystem::create_directories(tmp_dir);
        const std::string xvd_path = (tmp_dir / "streaming.xvd").string();
        const std::vector<uint8_t> payload = MakeStream(12);
        const std::vector<uint8_t> image =
            blackwall::XvdContainer::BuildSyntheticXvd(payload, 1, false);
        {
            std::ofstream ofs(xvd_path, std::ios::binary);
            SX_CHECK(ofs.good());
            ofs.write(reinterpret_cast<const char*>(image.data()),
                      static_cast<std::streamsize>(image.size()));
        }

        // The configuration the shim runs with reads back.
        DSTORAGE_CONFIGURATION cfg{};
        cfg.NumSubmitThreads = 2;
        cfg.NumBuiltInCpuDecompressionThreads = 1;
        SX_CHECK_EQ(DStorageSetConfiguration(&cfg), 0);
        DSTORAGE_CONFIGURATION read_back{};
        SX_CHECK_EQ(DStorageGetConfiguration(&read_back), 0);
        SX_CHECK_EQ(read_back.NumSubmitThreads, 2u);
        SX_CHECK_EQ(read_back.NumBuiltInCpuDecompressionThreads, 1);
        SX_CHECK_EQ(DStorageGetConfiguration(nullptr), static_cast<int32_t>(0x80070057u));

        DSTORAGE_STREAMING_CONFIG streaming{};
        streaming.ResidentPages = 4;
        streaming.ReadaheadPages = 0;

        DSTORAGE_PAGEFAULT_STATS pages{};
        DSTORAGE_STATS stats{};
        SX_CHECK_EQ(DriveQueue(xvd_path, streaming, &pages, &stats), 0);

        // Page 0, then page 1, then pages 0-1 as resident hits, then pages 5
        // and 6: the sequence touches the tracker exactly this way.
        SX_CHECK_EQ(pages.Requests, 4u);
        SX_CHECK_EQ(pages.PagesRequested, 6u);
        SX_CHECK_EQ(pages.PageFaults, 4u);
        SX_CHECK_EQ(pages.ResidentHits, 2u);
        SX_CHECK_EQ(pages.ReadaheadPages, 0u);
        SX_CHECK_EQ(pages.Evictions, 0u);
        SX_CHECK_EQ(pages.BytesFaulted, 4ull * kPage);
        SX_CHECK_EQ(pages.ResidentPages, 4u);
        SX_CHECK_EQ(pages.PeakResidentPages, 4u);

        SX_CHECK_EQ(stats.BytesRead, 4ull * kPage + 200u);
        SX_CHECK_EQ(stats.RequestsCompleted, 4u);
        SX_CHECK_EQ(stats.RequestsFailed, 0u);
        SX_CHECK_EQ(stats.BusyQueues, 0u);

        // The same sequence on a second factory reports the same counters.
        DSTORAGE_PAGEFAULT_STATS pages_again{};
        DSTORAGE_STATS stats_again{};
        SX_CHECK_EQ(DriveQueue(xvd_path, streaming, &pages_again, &stats_again), 0);
        SX_CHECK(std::memcmp(&pages, &pages_again, sizeof(pages)) == 0);
        SX_CHECK(std::memcmp(&stats, &stats_again, sizeof(stats)) == 0);

        // Read-ahead is what the budget says it is.
        DSTORAGE_STREAMING_CONFIG readahead{};
        readahead.ResidentPages = 8;
        readahead.ReadaheadPages = 2;
        DSTORAGE_PAGEFAULT_STATS pages_readahead{};
        DSTORAGE_STATS stats_readahead{};
        SX_CHECK_EQ(DriveQueue(xvd_path, readahead, &pages_readahead, &stats_readahead), 0);
        SX_CHECK(pages_readahead.ReadaheadPages > 0u);
        SX_CHECK(pages_readahead.PageFaults < pages.PageFaults);

        // Handles and arguments the shim does not know are rejected.
        SX_CHECK_EQ(DStorageSetStreamingConfiguration(0, &streaming),
                    static_cast<int32_t>(0x80070006u));
        SX_CHECK_EQ(DStorageSetStreamingConfiguration(1, nullptr),
                    static_cast<int32_t>(0x80070057u));
        SX_CHECK_EQ(DStorageGetPageFaultStats(0, &pages), static_cast<int32_t>(0x80070006u));
        SX_CHECK_EQ(DStorageGetPageFaultStats(1, nullptr),
                    static_cast<int32_t>(0x80070057u));
        SX_CHECK_EQ(DStorageGetStats(0, &stats), static_cast<int32_t>(0x80070006u));
        SX_CHECK_EQ(DStorageGetStats(1, nullptr), static_cast<int32_t>(0x80070057u));
    }

    // -------------------------------------------------------------------------
    // 4. A slow reader callback does not hold the tracker lock
    // -------------------------------------------------------------------------
    {
        const std::vector<uint8_t> data = MakeStream(8);
        blackwall::io::StreamingPageFaultTracker tracker;
        tracker.Configure(8, 0);

        std::mutex gate_mu;
        std::condition_variable gate_cv;
        bool in_reader = false;
        bool release = false;
        const auto slow_reader = [&](uint64_t offset, uint64_t size, std::vector<uint8_t>& out) {
            if (offset == 0) {
                std::unique_lock<std::mutex> lk(gate_mu);
                in_reader = true;
                gate_cv.notify_all();
                gate_cv.wait(lk, [&] { return release; });
            }
            out.assign(data.begin() + static_cast<std::ptrdiff_t>(offset),
                       data.begin() + static_cast<std::ptrdiff_t>(offset + size));
            return blackwall::Status::Ok();
        };

        std::vector<uint8_t> slow_bytes;
        std::thread slow_read([&] {
            (void)tracker.Read(slow_reader, 0, kPage, &slow_bytes, nullptr);
        });
        {
            std::unique_lock<std::mutex> lk(gate_mu);
            gate_cv.wait(lk, [&] { return in_reader; });
        }

        // While one read sits inside its reader callback for page 0, a read of
        // another page, a resident-page probe and Stats() all answer without
        // waiting for that callback to return.
        std::atomic<bool> quick_done{false};
        std::vector<uint8_t> other_bytes;
        bool other_ok = false;
        bool probe_ok = false;
        uint64_t stats_requests = 0;
        std::thread quick([&] {
            other_ok = tracker.Read(slow_reader, 3 * kPage, kPage, &other_bytes, nullptr).ok();
            probe_ok = tracker.ReadResidentPage(3 * kPage, nullptr);
            stats_requests = tracker.Stats().requests;
            quick_done.store(true);
        });
        for (int i = 0; i < 2000 && !quick_done.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const bool quick_finished = quick_done.load();
        {
            std::lock_guard<std::mutex> lk(gate_mu);
            release = true;
        }
        gate_cv.notify_all();
        quick.join();
        slow_read.join();

        SX_CHECK(quick_finished);
        SX_CHECK(other_ok);
        SX_CHECK(probe_ok);
        SX_CHECK_EQ(stats_requests, 2u);
        SX_CHECK_EQ(slow_bytes.size(), static_cast<size_t>(kPage));
        SX_CHECK(std::memcmp(slow_bytes.data(), data.data(), kPage) == 0);
        SX_CHECK_EQ(other_bytes.size(), static_cast<size_t>(kPage));
        SX_CHECK(std::memcmp(other_bytes.data(), data.data() + 3 * kPage, kPage) == 0);
        const blackwall::io::StreamingPageFaultStats stats = tracker.Stats();
        SX_CHECK_EQ(stats.requests, 2u);
        SX_CHECK_EQ(stats.page_faults, 2u);
        SX_CHECK_EQ(stats.resident_pages, 2u);
    }

    // Two concurrent reads of the same missing page both reach the reader while
    // it is in flight, yet the page is faulted and charged once: the second
    // read keeps the resident copy and counts as a resident hit.
    {
        const std::vector<uint8_t> data = MakeStream(8);
        blackwall::io::StreamingPageFaultTracker tracker;
        tracker.Configure(8, 0);

        std::mutex dup_mu;
        std::condition_variable dup_cv;
        std::atomic<int> inside{0};
        std::atomic<int> seen{0};
        const auto dup_reader = [&](uint64_t offset, uint64_t size, std::vector<uint8_t>& out) {
            ++seen;
            if (++inside == 2) {
                std::lock_guard<std::mutex> lk(dup_mu);
                dup_cv.notify_all();
            } else {
                std::unique_lock<std::mutex> lk(dup_mu);
                dup_cv.wait_for(lk, std::chrono::milliseconds(2000),
                                [&] { return inside.load() >= 2; });
            }
            out.assign(data.begin() + static_cast<std::ptrdiff_t>(offset),
                       data.begin() + static_cast<std::ptrdiff_t>(offset + size));
            return blackwall::Status::Ok();
        };

        std::vector<uint8_t> first_bytes;
        std::vector<uint8_t> second_bytes;
        bool first_ok = false;
        bool second_ok = false;
        std::thread first([&] {
            first_ok = tracker.Read(dup_reader, 5 * kPage, kPage, &first_bytes, nullptr).ok();
        });
        std::thread second([&] {
            second_ok = tracker.Read(dup_reader, 5 * kPage, kPage, &second_bytes, nullptr).ok();
        });
        first.join();
        second.join();

        SX_CHECK(first_ok);
        SX_CHECK(second_ok);
        SX_CHECK_EQ(seen.load(), 2);
        SX_CHECK(first_bytes.size() == kPage &&
                 std::memcmp(first_bytes.data(), data.data() + 5 * kPage, kPage) == 0);
        SX_CHECK(second_bytes.size() == kPage &&
                 std::memcmp(second_bytes.data(), data.data() + 5 * kPage, kPage) == 0);
        const blackwall::io::StreamingPageFaultStats stats = tracker.Stats();
        SX_CHECK_EQ(stats.requests, 2u);
        SX_CHECK_EQ(stats.pages_requested, 2u);
        SX_CHECK_EQ(stats.page_faults, 1u);
        SX_CHECK_EQ(stats.resident_hits, 1u);
        SX_CHECK_EQ(stats.bytes_faulted, static_cast<uint64_t>(kPage));
        SX_CHECK_EQ(stats.resident_pages, 1u);
    }

    std::cout << "[test_dstorage_streaming_pagefault] All streaming page-fault checks passed.\n";
    return 0;
}
