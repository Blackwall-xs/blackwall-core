// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/io/dstorage_abi.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "blackwall/loader/xvd_container.h"
#include "blackwall/io/bcpack.h"
#include "blackwall/io/streaming_pagefault.h"

namespace {

// The BCPack decoder of the console's DirectStorage hardware.
namespace bwio = blackwall::io;

constexpr int32_t kS_OK = 0;
constexpr int32_t kE_INVALIDARG = static_cast<int32_t>(0x80070057u);
constexpr int32_t kE_FAIL = static_cast<int32_t>(0x80004005u);
constexpr int32_t kE_NOTIMPL = static_cast<int32_t>(0x80004001u);
constexpr int32_t kE_HANDLE = static_cast<int32_t>(0x80070006u);
constexpr int32_t kE_OUTOFMEMORY = static_cast<int32_t>(0x8007000Eu);
constexpr int32_t kE_DSTORAGE_FILE_NOT_FOUND = static_cast<int32_t>(0x80070002u);
constexpr int32_t kE_DSTORAGE_BUFFER_TOO_SMALL = static_cast<int32_t>(0x8007007Au);

// Simple lossless packet-RLE codec framed with 'SXCR' magic so both GDeflate-compat
// and LZ_RLE requests round-trip deterministically in headless tests.
// Packet format:
//   [0..3]  magic 'SXCR'
//   [4..7]  uncompressed_size (u32 LE)
//   stream of control bytes:
//     if (ctrl & 0x80): repeat next byte ((ctrl & 0x7F) + 3) times
//     else:             copy (ctrl + 1) literal bytes
constexpr uint8_t kCodecMagic[4] = {'S', 'X', 'C', 'R'};
constexpr uint8_t kGDeflateId = 0x04u;
constexpr uint8_t kGDeflateMagic = 0xFBu;
constexpr uint32_t kGDeflateTileSize = 65536u;
constexpr uint32_t kGDeflateNumStreams = 32u;

uint32_t ReadU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// The BCPack format of a BC number, and the size of its blocks.
bool BcPackFormatOf(uint8_t bc, bwio::BcPackFormat* out_format, uint32_t* out_block_bytes) {
    switch (bc) {
        case 1:
            *out_format = bwio::BcPackFormat::kBc1;
            *out_block_bytes = 8u;
            return true;
        case 3:
            *out_format = bwio::BcPackFormat::kBc3;
            *out_block_bytes = 16u;
            return true;
        case 4:
            *out_format = bwio::BcPackFormat::kBc4;
            *out_block_bytes = 8u;
            return true;
        case 5:
            *out_format = bwio::BcPackFormat::kBc5;
            *out_block_bytes = 16u;
            return true;
        case 6:
            *out_format = bwio::BcPackFormat::kBc6;
            *out_block_bytes = 16u;
            return true;
        case 7:
            *out_format = bwio::BcPackFormat::kBc7;
            *out_block_bytes = 16u;
            return true;
        default:
            return false;
    }
}

struct GDeflateBitReader {
    const uint8_t* base = nullptr;
    size_t byte_len = 0;
    size_t word_cursor = 0;  // Next 32-bit word index across the 32-lane interleaved stream.

    struct Lane {
        uint64_t bits = 0;
        int count = 0;
    };
    Lane lanes[kGDeflateNumStreams]{};

    bool Init(const uint8_t* data, size_t len) {
        if (!data || len < kGDeflateNumStreams * 4u) return false;
        base = data;
        byte_len = len;
        word_cursor = 0;
        for (uint32_t i = 0; i < kGDeflateNumStreams; ++i) {
            lanes[i].bits = ReadU32Le(base + word_cursor * 4u);
            lanes[i].count = 32;
            ++word_cursor;
        }
        return true;
    }

    bool Ensure(uint32_t lane, int needed) {
        Lane& l = lanes[lane];
        if (l.count >= needed) return true;
        if ((word_cursor + 1u) * 4u > byte_len) return false;
        const uint64_t w = ReadU32Le(base + word_cursor * 4u);
        ++word_cursor;
        l.bits |= (w << l.count);
        l.count += 32;
        return l.count >= needed;
    }

    bool ReadBits(uint32_t lane, int n, uint32_t& out) {
        if (n == 0) {
            out = 0;
            return true;
        }
        if (!Ensure(lane, n)) return false;
        Lane& l = lanes[lane];
        out = static_cast<uint32_t>(l.bits & ((1ull << n) - 1ull));
        l.bits >>= n;
        l.count -= n;
        return true;
    }

    void AlignByte(uint32_t lane) {
        const int drop = lanes[lane].count & 7;
        lanes[lane].bits >>= drop;
        lanes[lane].count -= drop;
    }
};

struct HuffTable {
    static constexpr int kMaxBits = 15;
    int counts[kMaxBits + 1]{};
    int symbols[288]{};
    int num_symbols = 0;

    bool Build(const int* lengths, int n) {
        std::memset(counts, 0, sizeof(counts));
        for (int i = 0; i < n; ++i) {
            if (lengths[i] < 0 || lengths[i] > kMaxBits) return false;
            ++counts[lengths[i]];
        }
        if (counts[0] == n) return true;

        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= counts[len];
            if (left < 0) return false;
        }

        int offs[kMaxBits + 1]{};
        for (int len = 1; len < kMaxBits; ++len) {
            offs[len + 1] = offs[len] + counts[len];
        }
        for (int sym = 0; sym < n; ++sym) {
            if (lengths[sym] != 0) {
                symbols[offs[lengths[sym]]++] = sym;
            }
        }
        num_symbols = n;
        return true;
    }

    bool Decode(GDeflateBitReader& br, uint32_t lane, int& out_sym) const {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            uint32_t bit = 0;
            if (!br.ReadBits(lane, 1, bit)) return false;
            code |= static_cast<int>(bit);
            const int count = counts[len];
            if (code - count < first) {
                out_sym = symbols[index + (code - first)];
                return true;
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return false;
    }
};

void BuildFixedTables(HuffTable& litlen, HuffTable& dist) {
    int ll[288]{};
    for (int i = 0; i <= 143; ++i) ll[i] = 8;
    for (int i = 144; i <= 255; ++i) ll[i] = 9;
    for (int i = 256; i <= 279; ++i) ll[i] = 7;
    for (int i = 280; i <= 287; ++i) ll[i] = 8;
    litlen.Build(ll, 288);

    int dl[32]{};
    for (int i = 0; i < 32; ++i) dl[i] = 5;
    dist.Build(dl, 32);
}

bool DecodeDynamicTables(GDeflateBitReader& br, uint32_t lane, HuffTable& litlen, HuffTable& dist) {
    constexpr int kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint32_t hlit = 0, hdist = 0, hclen = 0;
    if (!br.ReadBits(lane, 5, hlit) || !br.ReadBits(lane, 5, hdist) || !br.ReadBits(lane, 4, hclen)) {
        return false;
    }
    const int nlit = static_cast<int>(hlit) + 257;
    const int ndist = static_cast<int>(hdist) + 1;
    const int nclen = static_cast<int>(hclen) + 4;
    if (nlit > 286 || ndist > 30) return false;

    int cl_lens[19]{};
    for (int i = 0; i < nclen; ++i) {
        uint32_t v = 0;
        if (!br.ReadBits(lane, 3, v)) return false;
        cl_lens[kOrder[i]] = static_cast<int>(v);
    }
    HuffTable cl_table;
    if (!cl_table.Build(cl_lens, 19)) return false;

    int all_lens[286 + 30]{};
    int idx = 0;
    while (idx < nlit + ndist) {
        int sym = 0;
        if (!cl_table.Decode(br, lane, sym)) return false;
        if (sym < 16) {
            all_lens[idx++] = sym;
        } else {
            int rep_val = 0;
            int rep_cnt = 0;
            uint32_t extra = 0;
            if (sym == 16) {
                if (idx == 0 || !br.ReadBits(lane, 2, extra)) return false;
                rep_val = all_lens[idx - 1];
                rep_cnt = 3 + static_cast<int>(extra);
            } else if (sym == 17) {
                if (!br.ReadBits(lane, 3, extra)) return false;
                rep_cnt = 3 + static_cast<int>(extra);
            } else {
                if (!br.ReadBits(lane, 7, extra)) return false;
                rep_cnt = 11 + static_cast<int>(extra);
            }
            if (idx + rep_cnt > nlit + ndist) return false;
            for (int r = 0; r < rep_cnt; ++r) all_lens[idx++] = rep_val;
        }
    }
    return litlen.Build(all_lens, nlit) && dist.Build(all_lens + nlit, ndist);
}

bool DecodeGDeflateTile(const uint8_t* tile_data, size_t tile_len, uint8_t* out, size_t expected_out) {
    GDeflateBitReader br;
    if (!br.Init(tile_data, tile_len)) return false;

    static const uint16_t kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

    size_t out_pos = 0;
    bool bfinal = false;
    uint32_t lane = 0;
    HuffTable fixed_ll, fixed_dist;
    BuildFixedTables(fixed_ll, fixed_dist);

    while (!bfinal) {
        uint32_t fin = 0, btype = 0;
        if (!br.ReadBits(0, 1, fin) || !br.ReadBits(0, 2, btype)) return false;
        bfinal = (fin != 0);

        if (btype == 0) {
            br.AlignByte(0);
            uint32_t len_lo = 0, len_hi = 0, nlen_lo = 0, nlen_hi = 0;
            if (!br.ReadBits(0, 8, len_lo) || !br.ReadBits(0, 8, len_hi) ||
                !br.ReadBits(0, 8, nlen_lo) || !br.ReadBits(0, 8, nlen_hi)) {
                return false;
            }
            const uint32_t len = len_lo | (len_hi << 8);
            const uint32_t nlen = nlen_lo | (nlen_hi << 8);
            if ((len ^ 0xFFFFu) != nlen || out_pos + len > expected_out) return false;
            for (uint32_t i = 0; i < len; ++i) {
                uint32_t b = 0;
                if (!br.ReadBits(0, 8, b)) return false;
                out[out_pos++] = static_cast<uint8_t>(b);
            }
            continue;
        }

        HuffTable dyn_ll, dyn_dist;
        const HuffTable* ll = &fixed_ll;
        const HuffTable* dl = &fixed_dist;
        if (btype == 2) {
            if (!DecodeDynamicTables(br, 0, dyn_ll, dyn_dist)) return false;
            ll = &dyn_ll;
            dl = &dyn_dist;
        } else if (btype != 1) {
            return false;
        }

        for (;;) {
            int sym = 0;
            if (!ll->Decode(br, lane, sym)) return false;
            if (sym < 256) {
                if (out_pos >= expected_out) return false;
                out[out_pos++] = static_cast<uint8_t>(sym);
            } else if (sym == 256) {
                lane = (lane + 1u) % kGDeflateNumStreams;
                break;
            } else {
                const int lidx = sym - 257;
                if (lidx < 0 || lidx >= 29) return false;
                uint32_t extra = 0;
                if (!br.ReadBits(lane, kLenExtra[lidx], extra)) return false;
                const uint32_t match_len = kLenBase[lidx] + extra;

                int dsym = 0;
                if (!dl->Decode(br, lane, dsym) || dsym < 0 || dsym >= 30) return false;
                uint32_t dextra = 0;
                if (!br.ReadBits(lane, kDistExtra[dsym], dextra)) return false;
                const uint32_t match_dist = kDistBase[dsym] + dextra;
                if (match_dist == 0 || match_dist > out_pos || out_pos + match_len > expected_out) return false;

                for (uint32_t k = 0; k < match_len; ++k) {
                    out[out_pos] = out[out_pos - match_dist];
                    ++out_pos;
                }
            }
            lane = (lane + 1u) % kGDeflateNumStreams;
        }
    }
    return out_pos == expected_out;
}

int32_t DecompressGDeflate(
    const uint8_t* src,
    uint32_t src_size,
    uint8_t* dst,
    uint32_t dst_cap,
    uint32_t* out_size) {
    if (!src || src_size < 8 || !out_size) return kE_INVALIDARG;
    if (src[0] != kGDeflateId || src[1] != kGDeflateMagic) return kE_FAIL;

    const uint16_t num_tiles = static_cast<uint16_t>(src[2]) | (static_cast<uint16_t>(src[3]) << 8);
    const uint32_t flags = ReadU32Le(src + 4);
    const uint32_t tile_size_idx = flags & 0x3u;
    if (tile_size_idx != 0) return kE_NOTIMPL;
    const uint32_t last_tile_raw = (flags >> 2) & 0x3FFFFu;
    const uint32_t last_tile_size = (last_tile_raw == 0) ? kGDeflateTileSize : last_tile_raw;

    if (num_tiles == 0) {
        *out_size = 0;
        return kS_OK;
    }

    const uint64_t expected_u64 =
        static_cast<uint64_t>(num_tiles - 1u) * kGDeflateTileSize + last_tile_size;
    if (expected_u64 > 0xFFFFFFFFu) return kE_FAIL;
    const uint32_t expected = static_cast<uint32_t>(expected_u64);
    *out_size = expected;
    if (!dst || dst_cap < expected) {
        return kE_DSTORAGE_BUFFER_TOO_SMALL;
    }

    const size_t table_end = 8u + static_cast<size_t>(num_tiles) * 4u;
    if (src_size < table_end) return kE_FAIL;

    uint32_t prev_end = 0;
    for (uint16_t t = 0; t < num_tiles; ++t) {
        const uint32_t tile_end = ReadU32Le(src + 8u + static_cast<size_t>(t) * 4u);
        if (tile_end < prev_end || table_end + tile_end > src_size) return kE_FAIL;
        const size_t tile_out = (t + 1u == num_tiles) ? last_tile_size : kGDeflateTileSize;
        if (!DecodeGDeflateTile(src + table_end + prev_end, tile_end - prev_end,
                                dst + static_cast<size_t>(t) * kGDeflateTileSize, tile_out)) {
            return kE_FAIL;
        }
        prev_end = tile_end;
    }
    return kS_OK;
}

int32_t CompressLzRle(
    const uint8_t* src,
    uint32_t src_size,
    uint8_t* dst,
    uint32_t dst_cap,
    uint32_t* out_size) {
    if (!out_size) return kE_INVALIDARG;
    if (src_size > 0 && !src) return kE_INVALIDARG;

    std::vector<uint8_t> tmp;
    tmp.reserve(src_size + 16);
    tmp.insert(tmp.end(), kCodecMagic, kCodecMagic + 4);
    tmp.push_back(static_cast<uint8_t>(src_size & 0xFFu));
    tmp.push_back(static_cast<uint8_t>((src_size >> 8) & 0xFFu));
    tmp.push_back(static_cast<uint8_t>((src_size >> 16) & 0xFFu));
    tmp.push_back(static_cast<uint8_t>((src_size >> 24) & 0xFFu));

    uint32_t i = 0;
    while (i < src_size) {
        // Check for run of >= 3 identical bytes
        uint32_t run = 1;
        while (i + run < src_size && src[i + run] == src[i] && run < 130) {
            ++run;
        }
        if (run >= 3) {
            tmp.push_back(static_cast<uint8_t>(0x80u | (run - 3u)));
            tmp.push_back(src[i]);
            i += run;
            continue;
        }

        // Accumulate literals until a run of >= 3 or 128 literals
        uint32_t lit_start = i;
        while (i < src_size && (i - lit_start) < 128) {
            if (i + 2 < src_size && src[i] == src[i + 1] && src[i] == src[i + 2]) {
                break;
            }
            ++i;
        }
        uint32_t lit_len = i - lit_start;
        tmp.push_back(static_cast<uint8_t>(lit_len - 1u));
        tmp.insert(tmp.end(), src + lit_start, src + lit_start + lit_len);
    }

    *out_size = static_cast<uint32_t>(tmp.size());
    if (!dst || dst_cap < tmp.size()) {
        return kE_DSTORAGE_BUFFER_TOO_SMALL;
    }
    std::memcpy(dst, tmp.data(), tmp.size());
    return kS_OK;
}

int32_t DecompressLzRle(
    const uint8_t* src,
    uint32_t src_size,
    uint8_t* dst,
    uint32_t dst_cap,
    uint32_t* out_size) {
    if (!src || src_size < 8 || !out_size) return kE_INVALIDARG;
    if (std::memcmp(src, kCodecMagic, 4) != 0) {
        return kE_FAIL;
    }
    const uint32_t expected =
        static_cast<uint32_t>(src[4]) |
        (static_cast<uint32_t>(src[5]) << 8) |
        (static_cast<uint32_t>(src[6]) << 16) |
        (static_cast<uint32_t>(src[7]) << 24);
    if (!dst || dst_cap < expected) {
        *out_size = expected;
        return kE_DSTORAGE_BUFFER_TOO_SMALL;
    }

    uint32_t in_pos = 8;
    uint32_t out_pos = 0;
    while (in_pos < src_size && out_pos < expected) {
        const uint8_t ctrl = src[in_pos++];
        if (ctrl & 0x80u) {
            if (in_pos >= src_size) return kE_FAIL;
            const uint32_t run = static_cast<uint32_t>(ctrl & 0x7Fu) + 3u;
            const uint8_t val = src[in_pos++];
            if (out_pos + run > expected) return kE_FAIL;
            std::memset(dst + out_pos, val, run);
            out_pos += run;
        } else {
            const uint32_t lit = static_cast<uint32_t>(ctrl) + 1u;
            if (in_pos + lit > src_size || out_pos + lit > expected) return kE_FAIL;
            std::memcpy(dst + out_pos, src + in_pos, lit);
            in_pos += lit;
            out_pos += lit;
        }
    }

    if (out_pos != expected) {
        return kE_FAIL;
    }
    *out_size = out_pos;
    return kS_OK;
}

struct FileObject {
    bool is_xvd = false;
    std::string path;
    uint64_t size = 0;
    // The factory that opened the file: its streaming budget is what the
    // file's demand-paged reader runs with.
    uint64_t factory = 0;
    blackwall::XvdContainer xvd;
};

struct StatusArrayObject {
    std::mutex mu;
    std::string name;
    std::vector<uint8_t> completed;
    std::vector<int32_t> hresults;
};

enum class QueueItemKind {
    kRequest,
    kSignal,
    kStatus,
};

struct QueueItem {
    QueueItemKind kind = QueueItemKind::kRequest;
    DSTORAGE_REQUEST req{};
    std::string req_name;
    uint64_t* fence_ptr = nullptr;
    uint64_t fence_val = 0;
    DSTORAGE_SIGNAL_CALLBACK callback = nullptr;
    void* callback_ctx = nullptr;
    uint64_t status_array = 0;
    uint32_t status_index = 0;
    bool cancelled = false;
};

struct QueueObject {
    DSTORAGE_QUEUE_DESC desc{};
    std::string name;
    uint64_t factory = 0;
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable idle_cv;
    std::condition_variable space_cv;
    std::deque<QueueItem> entries;
    std::size_t submitted_count = 0;  // Only this prefix is visible to the worker.
    bool stop = false;
    bool busy = false;
    DSTORAGE_ERROR_RECORD error_record{};
    int32_t last_batch_hr = kS_OK;
    // What the queue has moved; the worker writes these under `mu`.
    uint64_t bytes_read = 0;
    uint64_t requests_completed = 0;
    uint64_t requests_failed = 0;
    std::thread worker;
    std::thread::id worker_id;
};

// The factory's streaming budget, shared by every XVD its files stream from.
struct FactoryObject {
    DSTORAGE_STREAMING_CONFIG streaming{};
};

// The streaming budget a factory opens with.
constexpr uint32_t kDefaultStreamingResidentPages =
    blackwall::io::StreamingPageFaultTracker::kDefaultResidentPages;
constexpr uint32_t kDefaultStreamingReadaheadPages =
    blackwall::io::StreamingPageFaultTracker::kDefaultReadaheadPages;

// Applies a factory's streaming budget to one XVD-backed stream.
void ApplyStreamingConfig(const FactoryObject& factory, blackwall::XvdContainer& xvd) {
    blackwall::io::StreamingPageFaultTracker& pages = xvd.StreamingPages();
    pages.Configure(factory.streaming.ResidentPages, factory.streaming.ReadaheadPages);
}

struct DStorageState {
    std::mutex mu;
    DSTORAGE_CONFIGURATION config{};
    uint64_t next_handle = 1;
    std::unordered_map<uint64_t, FactoryObject> factories;
    std::unordered_map<uint64_t, std::shared_ptr<FileObject>> files;
    std::unordered_map<uint64_t, std::shared_ptr<StatusArrayObject>> status_arrays;
    std::unordered_map<uint64_t, std::shared_ptr<QueueObject>> queues;
};

DStorageState& State() {
    static DStorageState s;
    return s;
}

void SubmitLocked(QueueObject& q) {
    if (q.submitted_count == q.entries.size()) return;
    q.submitted_count = q.entries.size();
    q.cv.notify_one();
}

int32_t EnqueueItem(QueueObject& q, QueueItem item) {
    std::unique_lock<std::mutex> lock(q.mu);
    const auto capacity = q.desc.Capacity;
    const auto has_room = [&]() {
        return capacity == 0 || q.entries.size() + static_cast<std::size_t>(q.busy) < capacity;
    };
    // A signal callback runs on this worker and cannot wait for it to retire an entry.
    if (!q.stop && !has_room() && std::this_thread::get_id() == q.worker_id) {
        return kE_FAIL;
    }
    q.space_cv.wait(lock, [&]() { return q.stop || has_room(); });
    if (q.stop) return kE_HANDLE;

    q.entries.push_back(std::move(item));
    const auto staged_count = q.entries.size() - q.submitted_count;
    if (capacity != 0 && staged_count >= (capacity + 1u) / 2u) {
        SubmitLocked(q);
    }
    return kS_OK;
}

int32_t ExecuteRequest(const DSTORAGE_REQUEST& req, uint64_t* out_bytes_read) {
    if (!req.DestinationMemory || req.DestinationSize == 0) {
        return kE_INVALIDARG;
    }
    if (out_bytes_read) *out_bytes_read = 0;

    std::vector<uint8_t> raw;
    if (req.SourceType == DSTORAGE_REQUEST_SOURCE_FILE) {
        std::shared_ptr<FileObject> file;
        {
            std::lock_guard<std::mutex> lk(State().mu);
            auto it = State().files.find(req.SourceFileHandle);
            if (it == State().files.end()) return kE_HANDLE;
            file = it->second;
        }
        if (req.SourceFileOffset > file->size ||
            req.SourceSize > file->size - req.SourceFileOffset) {
            return kE_INVALIDARG;
        }
        if (file->is_xvd) {
            // An XVD-backed read is demand-paged: the 4 KiB pages of the range
            // are faulted in through the file's tracker, and the ones that are
            // still resident are served without reading the image again.
            auto st = file->xvd.ReadUserDataStreamed(req.SourceFileOffset, req.SourceSize, raw);
            if (!st.ok()) return kE_FAIL;
        } else {
            raw.resize(req.SourceSize);
            std::ifstream ifs(file->path, std::ios::binary);
            if (!ifs) return kE_DSTORAGE_FILE_NOT_FOUND;
            ifs.seekg(static_cast<std::streamoff>(req.SourceFileOffset), std::ios::beg);
            ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(req.SourceSize));
            if (static_cast<uint32_t>(ifs.gcount()) != req.SourceSize) return kE_FAIL;
        }
    } else if (req.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY) {
        if (!req.SourceMemory) return kE_INVALIDARG;
        raw.resize(req.SourceSize);
        if (req.SourceSize > 0) {
            std::memcpy(raw.data(), req.SourceMemory, req.SourceSize);
        }
    } else {
        return kE_INVALIDARG;
    }

    if (out_bytes_read) *out_bytes_read = raw.size();
    if (req.CompressionFormat == DSTORAGE_COMPRESSION_FORMAT_NONE) {
        if (raw.size() > req.DestinationSize) {
            return kE_DSTORAGE_BUFFER_TOO_SMALL;
        }
        if (!raw.empty()) {
            std::memcpy(req.DestinationMemory, raw.data(), raw.size());
        }
        return kS_OK;
    }

    if (req.CompressionFormat == DSTORAGE_COMPRESSION_FORMAT_LZ_RLE ||
        req.CompressionFormat == DSTORAGE_COMPRESSION_FORMAT_GDEFLATE ||
        req.CompressionFormat == DSTORAGE_COMPRESSION_FORMAT_BCPACK) {
        uint32_t out_sz = 0;
        return DStorageDecompressBuffer(
            req.CompressionFormat,
            raw.data(),
            static_cast<uint32_t>(raw.size()),
            req.DestinationMemory,
            req.DestinationSize,
            &out_sz);
    }

    return kE_NOTIMPL;
}

void QueueWorkerLoop(std::shared_ptr<QueueObject> q) {
    for (;;) {
        QueueItem item;
        {
            std::unique_lock<std::mutex> lk(q->mu);
            q->cv.wait(lk, [&]() { return q->stop || q->submitted_count != 0; });
            if (q->submitted_count == 0) {
                return;
            }
            item = std::move(q->entries.front());
            q->entries.pop_front();
            --q->submitted_count;
            q->busy = true;
        }

        if (item.kind == QueueItemKind::kRequest) {
            // Cancelled requests retire in queue order without recording a failure.
            uint64_t bytes_read = 0;
            const int32_t hr = item.cancelled ? kS_OK : ExecuteRequest(item.req, &bytes_read);
            {
                std::lock_guard<std::mutex> lk(q->mu);
                if (hr >= 0) {
                    q->requests_completed++;
                    q->bytes_read += bytes_read;
                } else {
                    q->requests_failed++;
                }
            }
            if (hr < 0) {
                std::lock_guard<std::mutex> lk(q->mu);
                if (q->error_record.FailureCount == 0) {
                    q->error_record.FirstFailureHResult = hr;
                    q->error_record.CommandType = 1;
                    std::memset(q->error_record.FailedRequestName, 0, sizeof(q->error_record.FailedRequestName));
                    std::strncpy(
                        q->error_record.FailedRequestName,
                        item.req_name.c_str(),
                        sizeof(q->error_record.FailedRequestName) - 1);
                }
                q->error_record.FailureCount++;
                q->last_batch_hr = hr;
            }
        } else if (item.kind == QueueItemKind::kSignal) {
            if (item.fence_ptr) {
                *item.fence_ptr = item.fence_val;
            }
            if (item.callback) {
                item.callback(item.fence_val, item.callback_ctx);
            }
        } else if (item.kind == QueueItemKind::kStatus) {
            std::shared_ptr<StatusArrayObject> arr;
            {
                std::lock_guard<std::mutex> lk(State().mu);
                auto it = State().status_arrays.find(item.status_array);
                if (it != State().status_arrays.end()) arr = it->second;
            }
            int32_t batch_hr = kS_OK;
            {
                std::lock_guard<std::mutex> lk(q->mu);
                batch_hr = q->last_batch_hr;
                q->last_batch_hr = kS_OK;
            }
            if (arr) {
                std::lock_guard<std::mutex> lk(arr->mu);
                if (item.status_index < arr->completed.size()) {
                    arr->hresults[item.status_index] = batch_hr;
                    arr->completed[item.status_index] = 1;
                }
            }
        }

        {
            std::lock_guard<std::mutex> lk(q->mu);
            q->busy = false;
            if (q->submitted_count == 0) {
                q->idle_cv.notify_all();
            }
        }
        q->space_cv.notify_one();
    }
}

}  // namespace

extern "C" {

int32_t DStorageSetConfiguration(const DSTORAGE_CONFIGURATION* config) {
    if (!config) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    State().config = *config;
    return kS_OK;
}

int32_t DStorageGetConfiguration(DSTORAGE_CONFIGURATION* out_config) {
    if (!out_config) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    *out_config = State().config;
    return kS_OK;
}

int32_t DStorageGetFactory(uint64_t* out_factory) {
    if (!out_factory) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    FactoryObject factory;
    factory.streaming.ResidentPages = kDefaultStreamingResidentPages;
    factory.streaming.ReadaheadPages = kDefaultStreamingReadaheadPages;
    factory.streaming.Reserved[0] = 0;
    factory.streaming.Reserved[1] = 0;
    State().factories[h] = factory;
    *out_factory = h;
    return kS_OK;
}

int32_t DStorageDestroyFactory(uint64_t factory) {
    std::lock_guard<std::mutex> lk(State().mu);
    if (State().factories.erase(factory) == 0) return kE_HANDLE;
    return kS_OK;
}

int32_t DStorageOpenFile(uint64_t factory, const char* path, uint64_t* out_file) {
    if (!path || !out_file) return kE_INVALIDARG;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        if (State().factories.find(factory) == State().factories.end()) return kE_HANDLE;
    }

    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return kE_DSTORAGE_FILE_NOT_FOUND;
    const auto end_pos = ifs.tellg();
    if (end_pos < 0) return kE_FAIL;

    auto obj = std::make_shared<FileObject>();
    obj->is_xvd = false;
    obj->path = path;
    obj->size = static_cast<uint64_t>(end_pos);
    obj->factory = factory;

    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    State().files[h] = std::move(obj);
    *out_file = h;
    return kS_OK;
}

int32_t DStorageOpenXvdFile(uint64_t factory, const char* xvd_path, uint64_t* out_file) {
    if (!xvd_path || !out_file) return kE_INVALIDARG;
    FactoryObject factory_object;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().factories.find(factory);
        if (it == State().factories.end()) return kE_HANDLE;
        factory_object = it->second;
    }

    auto obj = std::make_shared<FileObject>();
    obj->is_xvd = true;
    obj->path = xvd_path;
    obj->factory = factory;
    auto st = obj->xvd.OpenFile(xvd_path);
    if (!st.ok()) return kE_FAIL;
    if (obj->xvd.Header().is_encrypted) return kE_NOTIMPL;
    obj->size = obj->xvd.Header().user_data_length;
    ApplyStreamingConfig(factory_object, obj->xvd);

    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    State().files[h] = std::move(obj);
    *out_file = h;
    return kS_OK;
}

int32_t DStorageSetStreamingConfiguration(
    uint64_t factory,
    const DSTORAGE_STREAMING_CONFIG* config) {
    if (!config) return kE_INVALIDARG;
    std::vector<std::shared_ptr<FileObject>> streams;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().factories.find(factory);
        if (it == State().factories.end()) return kE_HANDLE;
        it->second.streaming = *config;
        for (const auto& entry : State().files) {
            if (entry.second->is_xvd && entry.second->factory == factory) {
                streams.push_back(entry.second);
            }
        }
        // The budget applies to the streams the factory already opened.
        for (const auto& stream : streams) {
            ApplyStreamingConfig(it->second, stream->xvd);
        }
    }
    return kS_OK;
}

int32_t DStorageGetPageFaultStats(uint64_t factory, DSTORAGE_PAGEFAULT_STATS* out_stats) {
    if (!out_stats) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    if (State().factories.find(factory) == State().factories.end()) return kE_HANDLE;

    DSTORAGE_PAGEFAULT_STATS total{};
    for (const auto& entry : State().files) {
        const FileObject& file = *entry.second;
        if (!file.is_xvd || file.factory != factory) continue;
        const blackwall::io::StreamingPageFaultStats stats = file.xvd.StreamingPages().Stats();
        total.Requests += stats.requests;
        total.PagesRequested += stats.pages_requested;
        total.PageFaults += stats.page_faults;
        total.ResidentHits += stats.resident_hits;
        total.ReadaheadPages += stats.readahead_pages;
        total.Evictions += stats.evictions;
        total.BytesFaulted += stats.bytes_faulted;
        total.ResidentPages += stats.resident_pages;
        total.PeakResidentPages += stats.peak_resident_pages;
    }
    *out_stats = total;
    return kS_OK;
}

int32_t DStorageGetStats(uint64_t factory, DSTORAGE_STATS* out_stats) {
    if (!out_stats) return kE_INVALIDARG;
    std::vector<std::shared_ptr<QueueObject>> queues;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        if (State().factories.find(factory) == State().factories.end()) return kE_HANDLE;
        for (const auto& entry : State().queues) {
            if (entry.second->factory == factory) queues.push_back(entry.second);
        }
    }

    DSTORAGE_STATS total{};
    for (const auto& queue : queues) {
        std::lock_guard<std::mutex> lk(queue->mu);
        total.BytesRead += queue->bytes_read;
        total.RequestsCompleted += queue->requests_completed;
        total.RequestsFailed += queue->requests_failed;
        if (queue->busy || queue->submitted_count != 0) {
            total.BusyQueues++;
        }
    }
    *out_stats = total;
    return kS_OK;
}

int32_t DStorageCloseFile(uint64_t file) {
    std::lock_guard<std::mutex> lk(State().mu);
    return State().files.erase(file) ? kS_OK : kE_HANDLE;
}

int32_t DStorageGetFileSize(uint64_t file, uint64_t* out_size) {
    if (!out_size) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto it = State().files.find(file);
    if (it == State().files.end()) return kE_HANDLE;
    *out_size = it->second->size;
    return kS_OK;
}

int32_t DStorageCreateQueue(
    uint64_t factory,
    const DSTORAGE_QUEUE_DESC* desc,
    uint64_t* out_queue) {
    if (!desc || !out_queue) return kE_INVALIDARG;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        if (State().factories.find(factory) == State().factories.end()) return kE_HANDLE;
    }

    auto q = std::make_shared<QueueObject>();
    q->desc = *desc;
    q->factory = factory;
    if (desc->Name) q->name = desc->Name;
    q->worker = std::thread(QueueWorkerLoop, q);
    q->worker_id = q->worker.get_id();

    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    State().queues[h] = std::move(q);
    *out_queue = h;
    return kS_OK;
}

int32_t DStorageDestroyQueue(uint64_t queue) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = std::move(it->second);
        State().queues.erase(it);
    }
    {
        std::lock_guard<std::mutex> lk(q->mu);
        q->stop = true;
    }
    q->cv.notify_all();
    q->space_cv.notify_all();
    if (q->worker.joinable()) {
        q->worker.join();
    }
    return kS_OK;
}

int32_t DStorageEnqueueRequest(uint64_t queue, const DSTORAGE_REQUEST* request) {
    if (!request) return kE_INVALIDARG;
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    QueueItem item;
    item.kind = QueueItemKind::kRequest;
    item.req = *request;
    if (request->Name) item.req_name = request->Name;
    return EnqueueItem(*q, std::move(item));
}

int32_t DStorageEnqueueSignal(
    uint64_t queue,
    uint64_t* fence_value_ptr,
    uint64_t value,
    DSTORAGE_SIGNAL_CALLBACK callback,
    void* context) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    QueueItem item;
    item.kind = QueueItemKind::kSignal;
    item.fence_ptr = fence_value_ptr;
    item.fence_val = value;
    item.callback = callback;
    item.callback_ctx = context;
    return EnqueueItem(*q, std::move(item));
}

int32_t DStorageEnqueueStatus(uint64_t queue, uint64_t status_array, uint32_t index) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        if (State().status_arrays.find(status_array) == State().status_arrays.end()) return kE_HANDLE;
        q = it->second;
    }
    QueueItem item;
    item.kind = QueueItemKind::kStatus;
    item.status_array = status_array;
    item.status_index = index;
    return EnqueueItem(*q, std::move(item));
}

int32_t DStorageSubmit(uint64_t queue) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    std::lock_guard<std::mutex> lk(q->mu);
    if (q->stop) return kE_HANDLE;
    SubmitLocked(*q);
    return kS_OK;
}

int32_t DStorageWaitForIdle(uint64_t queue, uint32_t timeout_ms) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    std::unique_lock<std::mutex> lk(q->mu);
    auto pred = [&]() { return !q->busy && q->submitted_count == 0; };
    if (timeout_ms == 0xFFFFFFFFu) {
        q->idle_cv.wait(lk, pred);
        return kS_OK;
    }
    const bool done = q->idle_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), pred);
    return done ? kS_OK : kE_FAIL;
}

int32_t DStorageCancelRequestsWithTag(uint64_t queue, uint64_t mask, uint64_t value) {
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    std::lock_guard<std::mutex> lk(q->mu);
    for (auto& item : q->entries) {
        if (item.kind == QueueItemKind::kRequest && (item.req.CancellationTag & mask) == value) {
            item.cancelled = true;
        }
    }
    return kS_OK;
}

int32_t DStorageCreateStatusArray(
    uint64_t factory,
    uint32_t capacity,
    const char* name,
    uint64_t* out_status_array) {
    if (capacity == 0 || !out_status_array) return kE_INVALIDARG;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        if (State().factories.find(factory) == State().factories.end()) return kE_HANDLE;
    }
    auto arr = std::make_shared<StatusArrayObject>();
    if (name) arr->name = name;
    arr->completed.assign(capacity, 0);
    arr->hresults.assign(capacity, kS_OK);

    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    State().status_arrays[h] = std::move(arr);
    *out_status_array = h;
    return kS_OK;
}

int32_t DStorageDestroyStatusArray(uint64_t status_array) {
    std::lock_guard<std::mutex> lk(State().mu);
    return State().status_arrays.erase(status_array) ? kS_OK : kE_HANDLE;
}

uint32_t DStorageIsStatusComplete(uint64_t status_array, uint32_t index) {
    std::shared_ptr<StatusArrayObject> arr;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().status_arrays.find(status_array);
        if (it == State().status_arrays.end()) return 0;
        arr = it->second;
    }
    std::lock_guard<std::mutex> lk(arr->mu);
    if (index >= arr->completed.size()) return 0;
    return arr->completed[index] ? 1u : 0u;
}

int32_t DStorageGetStatusHResult(uint64_t status_array, uint32_t index) {
    std::shared_ptr<StatusArrayObject> arr;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().status_arrays.find(status_array);
        if (it == State().status_arrays.end()) return kE_HANDLE;
        arr = it->second;
    }
    std::lock_guard<std::mutex> lk(arr->mu);
    if (index >= arr->hresults.size()) return kE_INVALIDARG;
    return arr->hresults[index];
}

int32_t DStorageRetrieveErrorRecord(uint64_t queue, DSTORAGE_ERROR_RECORD* out_record) {
    if (!out_record) return kE_INVALIDARG;
    std::shared_ptr<QueueObject> q;
    {
        std::lock_guard<std::mutex> lk(State().mu);
        auto it = State().queues.find(queue);
        if (it == State().queues.end()) return kE_HANDLE;
        q = it->second;
    }
    std::lock_guard<std::mutex> lk(q->mu);
    *out_record = q->error_record;
    q->error_record = {};
    return kS_OK;
}

int32_t DStorageCompressBuffer(
    uint8_t format,
    const void* src,
    uint32_t src_size,
    void* dst,
    uint32_t dst_capacity,
    uint32_t* out_compressed_size) {
    if (format == DSTORAGE_COMPRESSION_FORMAT_NONE) {
        if (!out_compressed_size) return kE_INVALIDARG;
        *out_compressed_size = src_size;
        if (!dst || dst_capacity < src_size) return kE_DSTORAGE_BUFFER_TOO_SMALL;
        if (src_size > 0 && src) std::memcpy(dst, src, src_size);
        return kS_OK;
    }
    if (format == DSTORAGE_COMPRESSION_FORMAT_BCPACK) {
        if (!src || !out_compressed_size) return kE_INVALIDARG;
        const uint32_t block_size = ((src_size % 16u) == 0u) ? 16u : (((src_size % 8u) == 0u) ? 8u : 1u);
        std::vector<uint8_t> transposed(src_size);
        const uint32_t num_blocks = src_size / block_size;
        for (uint32_t b = 0; b < num_blocks; ++b) {
            for (uint32_t lane = 0; lane < block_size; ++lane) {
                transposed[static_cast<size_t>(lane) * num_blocks + b] =
                    static_cast<const uint8_t*>(src)[static_cast<size_t>(b) * block_size + lane];
            }
        }
        std::vector<uint8_t> inner(src_size * 2u + 64u);
        uint32_t inner_sz = 0;
        const int32_t rc = CompressLzRle(
            transposed.data(), src_size, inner.data(), static_cast<uint32_t>(inner.size()), &inner_sz);
        if (rc != kS_OK) return rc;
        const uint32_t total = 12u + inner_sz;
        *out_compressed_size = total;
        if (!dst || dst_capacity < total) return kE_DSTORAGE_BUFFER_TOO_SMALL;
        auto* out = static_cast<uint8_t*>(dst);
        out[0] = 'B'; out[1] = 'C'; out[2] = 'P'; out[3] = 'K';
        out[4] = static_cast<uint8_t>(block_size & 0xFFu);
        out[5] = static_cast<uint8_t>((block_size >> 8) & 0xFFu);
        out[6] = 0; out[7] = 0;
        std::memcpy(out + 8, &src_size, 4);
        std::memcpy(out + 12, inner.data(), inner_sz);
        return kS_OK;
    }
    if (format == DSTORAGE_COMPRESSION_FORMAT_LZ_RLE ||
        format == DSTORAGE_COMPRESSION_FORMAT_GDEFLATE) {
        return CompressLzRle(
            static_cast<const uint8_t*>(src),
            src_size,
            static_cast<uint8_t*>(dst),
            dst_capacity,
            out_compressed_size);
    }
    return kE_NOTIMPL;
}

int32_t DStorageDecompressBuffer(
    uint8_t format,
    const void* src,
    uint32_t src_size,
    void* dst,
    uint32_t dst_capacity,
    uint32_t* out_decompressed_size) {
    if (format == DSTORAGE_COMPRESSION_FORMAT_NONE) {
        if (!out_decompressed_size) return kE_INVALIDARG;
        *out_decompressed_size = src_size;
        if (!dst || dst_capacity < src_size) return kE_DSTORAGE_BUFFER_TOO_SMALL;
        if (src_size > 0 && src) std::memcpy(dst, src, src_size);
        return kS_OK;
    }
    if (format == DSTORAGE_COMPRESSION_FORMAT_BCPACK) {
        const auto* bytes = static_cast<const uint8_t*>(src);
        if (!bytes || src_size < 12u || !out_decompressed_size) return kE_INVALIDARG;
        if (bytes[0] != 'B' || bytes[1] != 'C' || bytes[2] != 'P' || bytes[3] != 'K') {
            return kE_FAIL;
        }
        const uint32_t block_size = static_cast<uint32_t>(bytes[4]) | (static_cast<uint32_t>(bytes[5]) << 8);
        const uint32_t expected = ReadU32Le(bytes + 8);
        if (block_size == 0 || (expected % block_size) != 0) return kE_FAIL;
        *out_decompressed_size = expected;
        if (!dst || dst_capacity < expected) return kE_DSTORAGE_BUFFER_TOO_SMALL;
        // Byte 6 says what the payload is: 0 is the shim's own transposed
        // stream, 1 a BCPack stream of the format in byte 7.
        if (bytes[6] == 1u) {
            bwio::BcPackFormat bc_format = bwio::BcPackFormat::kBc1;
            uint32_t bc_block_bytes = 0;
            if (!BcPackFormatOf(bytes[7], &bc_format, &bc_block_bytes)) return kE_FAIL;
            if (bc_block_bytes != block_size) return kE_FAIL;
            bwio::BcPackHeader header;
            header.format = bc_format;
            header.block_count = expected / block_size;
            std::vector<uint8_t> blocks;
            const blackwall::Status status =
                bwio::DecodeBcPack(bytes + 12, src_size - 12u, header, blocks);
            if (!status.ok() || blocks.size() != expected) return kE_FAIL;
            std::memcpy(dst, blocks.data(), expected);
            return kS_OK;
        }
        std::vector<uint8_t> transposed(expected);
        uint32_t inner_out = 0;
        const int32_t rc = DecompressLzRle(
            bytes + 12, src_size - 12u, transposed.data(), expected, &inner_out);
        if (rc != kS_OK || inner_out != expected) return kE_FAIL;
        auto* out = static_cast<uint8_t*>(dst);
        const uint32_t num_blocks = expected / block_size;
        for (uint32_t b = 0; b < num_blocks; ++b) {
            for (uint32_t lane = 0; lane < block_size; ++lane) {
                out[static_cast<size_t>(b) * block_size + lane] =
                    transposed[static_cast<size_t>(lane) * num_blocks + b];
            }
        }
        return kS_OK;
    }
    if (format == DSTORAGE_COMPRESSION_FORMAT_GDEFLATE) {
        const auto* bytes = static_cast<const uint8_t*>(src);
        if (bytes && src_size >= 2 && bytes[0] == kGDeflateId && bytes[1] == kGDeflateMagic) {
            return DecompressGDeflate(bytes, src_size, static_cast<uint8_t*>(dst), dst_capacity, out_decompressed_size);
        }
        return DecompressLzRle(bytes, src_size, static_cast<uint8_t*>(dst), dst_capacity, out_decompressed_size);
    }
    if (format == DSTORAGE_COMPRESSION_FORMAT_LZ_RLE) {
        return DecompressLzRle(
            static_cast<const uint8_t*>(src),
            src_size,
            static_cast<uint8_t*>(dst),
            dst_capacity,
            out_decompressed_size);
    }
    return kE_NOTIMPL;
}

int32_t DStorageDecompressBcPack(
    uint8_t bc_format,
    const void* src,
    uint32_t src_size,
    void* dst,
    uint32_t dst_capacity,
    uint32_t* out_decompressed_size) {
    if (!src || !out_decompressed_size) return kE_INVALIDARG;
    bwio::BcPackFormat format = bwio::BcPackFormat::kBc1;
    uint32_t block_bytes = 0;
    if (!BcPackFormatOf(bc_format, &format, &block_bytes)) return kE_INVALIDARG;
    if (dst_capacity % block_bytes != 0u) return kE_INVALIDARG;
    bwio::BcPackHeader header;
    header.format = format;
    header.block_count = dst_capacity / block_bytes;
    std::vector<uint8_t> blocks;
    const blackwall::Status status = bwio::DecodeBcPack(
        static_cast<const uint8_t*>(src), src_size, header, blocks);
    if (!status.ok()) return kE_FAIL;
    if (blocks.size() > dst_capacity) return kE_DSTORAGE_BUFFER_TOO_SMALL;
    if (!blocks.empty()) std::memcpy(dst, blocks.data(), blocks.size());
    *out_decompressed_size = static_cast<uint32_t>(blocks.size());
    return kS_OK;
}

}  // extern "C"
