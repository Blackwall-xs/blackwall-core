// Drives the guest-facing DirectStorage objects the way a title does: one
// SPDX-License-Identifier: GPL-3.0-or-later
// imported function, then raw vtable slots and SDK-layout structures.
//
// Beyond the plain transfers this covers what a title's own requests name: a
// zlib source, a GDeflate tile stream, a BCPack block source, a swizzled
// destination, physical-memory views, and the queue's fence signals,
// cancellation, query and error record.

#define _CRT_SECURE_NO_WARNINGS

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <malloc.h>
#include <windows.h>

#include "skip_report.h"
#include "blackwall/gpu/xg_layout.h"
#include "blackwall/io/dstorage_codec.h"
#include "blackwall/io/dstorage_scheduler.h"
#include "blackwall/runtime/hle_api.h"

extern "C" __declspec(dllimport) int32_t WINAPI DStorageGetFactory(const void* riid, void** out);
// The shim's own scheduling and BCPack cache counters, so this test drives the
// policy rather than guessing at it from timings.
extern "C" __declspec(dllimport) int32_t WINAPI BlackwallDStorageGuestQueueStats(
    blackwall::io::QueueScheduleStats* out, uint32_t capacity);
extern "C" __declspec(dllimport) int32_t WINAPI BlackwallDStorageGuestBcPackCacheStats(
    blackwall::io::BcPackCacheStats* out);
// The guest shim's slot-name table and its unanswered-slot counters.
extern "C" __declspec(dllimport) const char* WINAPI BlackwallDStorageGuestSlotName(
    uint32_t interface_id, uint32_t slot);
extern "C" __declspec(dllimport) uint32_t WINAPI BlackwallDStorageGuestUnansweredSlotCalls(
    uint32_t interface_id, uint32_t slot);

#define SX_CHECK(...)                                                           \
    do {                                                                        \
        if (!(__VA_ARGS__)) {                                                   \
            std::cerr << "[test_dstorage_guest] FAILED: " #__VA_ARGS__          \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

namespace bwxg = blackwall::gpu::xg;

template <typename Ret, typename... Args>
Ret VCall(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = Ret (WINAPI*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

struct Guid { uint32_t a; uint16_t b, c; uint8_t d[8]; };
const Guid kAnyIid = {0xfb3b54ac, 0xbf82, 0x463a, {0xb7, 0x77, 0x73, 0x19, 0x58, 0x37, 0x86, 0x4d}};

struct QueueDesc {
    uint64_t source_type;
    uint16_t capacity;
    int8_t priority;
    const char* name;
};

struct Request {
    uint64_t options;
    void* destination;
    uint64_t destination_page_offset;
    uint32_t destination_size;
    uint32_t reserved;
    void* source;
    uint64_t file_offset;
    uint32_t source_size;
    uint32_t intermediate_size;
    uint64_t cancellation_tag;
    const char* name;
};

struct ErrorRecord {
    uint32_t failure_count;
    int32_t first_failure;
    uint32_t command_type;
    uint32_t reserved;
    char failed_request_name[64];
};

// The console's DSTORAGE_PRIORITY_STATS and DSTORAGE_STATS (public GDK layout).
struct PriorityStats {
    uint32_t current_queue_count, max_queue_count, cumulative_queue_count, total_status_count,
        total_fence_count, pending_request_count, total_request_count;
    uint64_t total_request_source_byte_count, total_request_destination_byte_count;
};
struct FactoryStats {
    PriorityStats priority[4];  // low, normal, high, realtime
    uint8_t current_open_virtual_disk_count, max_open_virtual_disk_count;
    uint32_t cumulative_open_virtual_disk_count, pending_storage_request_count,
        total_storage_request_count, storage_retries, storage_errors,
        pending_decompression_request_count, total_decompression_request_count,
        decompression_errors, staging_buffer_stall_count, current_open_file_count,
        max_open_file_count, cumulative_open_file_count, current_title_memory_usage_bytes,
        max_title_memory_usage_bytes, error_count;
};
static_assert(sizeof(PriorityStats) == 48 && sizeof(FactoryStats) == 256,
              "console DSTORAGE_STATS layout");

// The extended queue info IDStorageQueueX2::Query1 fills (see
// src/shims/dstorage_guest.cpp): the live queue counters and pending depths.
struct QueueInfo1 {
    uint64_t bytes_completed;
    uint32_t queued_depth, pending_depth, requests_enqueued, statuses_enqueued,
        signals_enqueued, events_enqueued;
};
static_assert(sizeof(QueueInfo1) == 32, "extended queue info layout");

// The request option bits this test drives (see src/shims/dstorage_guest.cpp).
constexpr uint64_t kZlib = 1ull << 0;
constexpr uint64_t kBcFormatShift = 1;
constexpr uint64_t kSwizzleShift = 5;
constexpr uint64_t kDestinationPhysical = 1ull << 21;
constexpr uint64_t kSourceMemory = 1ull << 22;
constexpr uint64_t kSourcePhysical = 1ull << 23;
constexpr uint64_t kGDeflate = 1ull << 24;
constexpr uint64_t kBcPack = 1ull << 25;

// The factory's slots: IDStorageFactoryX's creation trio, its three setters,
// IDStorageFactoryX1::GetStats and IDStorageFactoryX2::CreateQueue1.
constexpr int kCreateQueue = 3, kOpenFile = 4, kCreateStatusArray = 5;
constexpr int kSetCpuAffinity = 6, kSetDebugFlags = 7, kSetStagingBufferSize = 8, kGetStats = 9;
constexpr int kCreateQueueXbox = 10;
// IDStorageQueueX in the public dstorage_xs.h declaration order: EnqueueRequest,
// EnqueueStatus, EnqueueSignal, Submit, CancelRequestsWithTag, Close,
// GetErrorEvent, RetrieveErrorRecord, Query. EnqueueSetEvent (12) and Query1 (13)
// are the IDStorageQueueX1/X2 extension slots.
constexpr int kEnqueueRequest = 3, kEnqueueStatus = 4, kEnqueueSignal = 5, kSubmit = 6;
constexpr int kCancelRequestsWithTag = 7;
constexpr int kQueueClose = 8, kQueueGetErrorEvent = 9, kRetrieveErrorRecord = 10, kQuery = 11;
constexpr int kQueueEnqueueSetEvent = 12, kQueueQuery1 = 13;
constexpr int kFileClose = 3, kFileGetHandle = 4;
constexpr int kIsComplete = 3, kGetHResult = 4;
constexpr int kRelease = 2;

// The interface ids the shim's slot table and unanswered-slot counters use.
constexpr uint32_t kFactoryInterface = 0, kQueueInterface = 1, kFileInterface = 2,
                   kStatusArrayInterface = 3;

constexpr int32_t kFailed = static_cast<int32_t>(0x80004005u);
constexpr int32_t kInvalidArg = static_cast<int32_t>(0x80070057u);
constexpr int32_t kNotImpl = static_cast<int32_t>(0x80004001u);

uint8_t Pattern(size_t i) { return static_cast<uint8_t>(i * 7 + (i >> 8) + 3); }

bool SlotIs(uint32_t interface_id, uint32_t slot, const char* expected) {
    const char* name = BlackwallDStorageGuestSlotName(interface_id, slot);
    return name != nullptr && std::strcmp(name, expected) == 0;
}

QueueInfo1 QueryExtended(void* queue, uint32_t* out_size = nullptr) {
    QueueInfo1 info{};
    uint32_t size = 0;
    VCall<void>(queue, kQueueQuery1, 0u, static_cast<void*>(&info),
                static_cast<uint32_t>(sizeof(info)), &size);
    if (out_size) *out_size = size;
    return info;
}

bool WaitComplete(void* status, uint32_t index) {
    for (int i = 0; i < 5000; ++i) {
        if (VCall<int32_t>(status, kIsComplete, index)) return true;
        Sleep(1);
    }
    return false;
}

Request FileRead(void* file, uint64_t offset, void* destination, uint32_t size) {
    Request r{};
    r.destination = destination;
    r.destination_size = size;
    r.source = file;
    r.file_offset = offset;
    r.source_size = size;
    r.name = "test read";
    return r;
}

Request MemoryWrite(void* source, uint32_t size, void* destination, uint32_t destination_size) {
    Request r{};
    r.options = kSourceMemory;
    r.destination = destination;
    r.destination_size = destination_size;
    r.source = source;
    r.source_size = size;
    r.name = "memory request";
    return r;
}

bool Matches(const std::vector<uint8_t>& got, size_t offset) {
    for (size_t i = 0; i < got.size(); ++i) {
        if (got[i] != Pattern(offset + i)) return false;
    }
    return true;
}

uint32_t Adler32(const uint8_t* data, size_t size) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < size; ++i) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

void PushU32Le(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

// An RFC 1950 stream around one stored DEFLATE block, which every inflate
// reads: the two header bytes, the block, then its Adler-32.
std::vector<uint8_t> ZlibStored(const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> out;
    out.push_back(0x78);
    out.push_back(0x01);
    out.push_back(0x01);  // bfinal = 1, btype = 00 and five padding bits
    const uint16_t len = static_cast<uint16_t>(raw.size());
    const uint16_t nlen = static_cast<uint16_t>(~len);
    out.push_back(static_cast<uint8_t>(len & 0xFFu));
    out.push_back(static_cast<uint8_t>(len >> 8));
    out.push_back(static_cast<uint8_t>(nlen & 0xFFu));
    out.push_back(static_cast<uint8_t>(nlen >> 8));
    out.insert(out.end(), raw.begin(), raw.end());
    const uint32_t adler = Adler32(raw.data(), raw.size());
    out.push_back(static_cast<uint8_t>(adler >> 24));
    out.push_back(static_cast<uint8_t>(adler >> 16));
    out.push_back(static_cast<uint8_t>(adler >> 8));
    out.push_back(static_cast<uint8_t>(adler));
    return out;
}

// Builds a GDeflate tile the way the console's format lays its bits out: 32
// interleaved lane packets, fields read in lane order, and a lane that drops
// below 32 buffered bits after a field claims the next unclaimed packet.
struct GDeflateTileBuilder {
    std::vector<uint32_t> packets;
    std::vector<std::vector<size_t>> lane_words;
    std::vector<size_t> lane_bitpos;

    GDeflateTileBuilder() : lane_words(32), lane_bitpos(32, 0) {
        packets.assign(32, 0);
        for (uint32_t i = 0; i < 32; ++i) lane_words[i].push_back(i);
    }

    void WriteBit(uint32_t lane, uint32_t bit) {
        const size_t pos = lane_bitpos[lane]++;
        const size_t word_index = pos / 32u;
        const uint32_t offset = static_cast<uint32_t>(pos % 32u);
        if (bit & 1u) packets[lane_words[lane][word_index]] |= (1u << offset);
    }

    void MaybeClaim(uint32_t lane) {
        const size_t capacity = lane_words[lane].size() * 32u;
        if (capacity - lane_bitpos[lane] < 32u) {
            const size_t index = packets.size();
            packets.push_back(0);
            lane_words[lane].push_back(index);
        }
    }

    void WriteNumericField(uint32_t lane, uint32_t value, int bits) {
        for (int i = 0; i < bits; ++i) WriteBit(lane, (value >> i) & 1u);
        MaybeClaim(lane);
    }

    void AppendCode(uint32_t lane, uint32_t code, int bits) {
        for (int i = bits - 1; i >= 0; --i) WriteBit(lane, (code >> i) & 1u);
    }

    void AppendExtra(uint32_t lane, uint32_t extra, int bits) {
        for (int i = 0; i < bits; ++i) WriteBit(lane, (extra >> i) & 1u);
    }

    void EndField(uint32_t lane) { MaybeClaim(lane); }

    std::vector<uint8_t> Bytes() const {
        std::vector<uint8_t> out;
        out.reserve(packets.size() * 4u);
        for (uint32_t word : packets) PushU32Le(out, word);
        return out;
    }
};

std::vector<uint8_t> GDeflateStream(const std::vector<uint8_t>& tile, size_t out_size) {
    std::vector<uint8_t> stream;
    stream.push_back(0x04);  // 'G'
    stream.push_back(0xFB);  // 'D'
    stream.push_back(1);     // one tile
    stream.push_back(0);
    PushU32Le(stream, static_cast<uint32_t>(out_size) << 2);  // 64 KiB tiles, last tile's size
    PushU32Le(stream, static_cast<uint32_t>(tile.size()));    // the tile table
    stream.insert(stream.end(), tile.begin(), tile.end());
    return stream;
}

// One stored GDeflate tile: no NLEN and no byte alignment, and the stored bytes
// are read in rounds across all 32 lanes.
std::vector<uint8_t> GDeflateStored(const std::vector<uint8_t>& raw) {
    GDeflateTileBuilder builder;
    builder.WriteNumericField(0, 1, 3);  // bfinal = 1, btype = 00
    builder.WriteNumericField(0, static_cast<uint32_t>(raw.size()), 16);
    for (size_t i = 0; i < raw.size(); ++i) {
        builder.WriteNumericField(static_cast<uint32_t>(i % 32u), raw[i], 8);
    }
    return GDeflateStream(builder.Bytes(), raw.size());
}

// A dynamic-Huffman GDeflate tile whose header, precode and literal symbols all
// span lanes, rather than living in lane 0 alone.
std::vector<uint8_t> GDeflateDynamicLiterals(const std::vector<uint8_t>& raw) {
    GDeflateTileBuilder builder;
    builder.WriteNumericField(0, 5, 3);  // bfinal = 1, btype = 10
    // HLIT = 0 (257 litlen symbols), HDIST = 0 (1 distance symbol), HCLEN = 12
    // (16 precode lengths).
    builder.WriteNumericField(0, 12u << 10, 14);

    // Precode symbols 0, 2, 17 and 18 all have length 2, in canonical order.
    constexpr int kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    for (int i = 0; i < 16; ++i) {
        int len = 0;
        if (kOrder[i] == 17 || kOrder[i] == 18 || kOrder[i] == 0 || kOrder[i] == 2) len = 2;
        builder.WriteNumericField(static_cast<uint32_t>(i), static_cast<uint32_t>(len), 3);
    }

    // Canonical codes for length 2: symbol 0 = 00, symbol 2 = 01, symbol 17 =
    // 10, symbol 18 = 11. Encode the length tables: 65 zeros, lengths 2 for
    // symbols 65-67, 188 zeros, length 2 for 256, and length 0 for the single
    // distance symbol.
    struct PrecodeSymbol {
        uint32_t code;
        uint32_t extra;
        int extra_bits;
    };
    const PrecodeSymbol symbols[8] = {
        {3, 54, 7},  // symbol 18: repeat zero 65 times
        {1, 0, 0},   // symbol 2
        {1, 0, 0},
        {1, 0, 0},
        {3, 127, 7},  // symbol 18: repeat zero 138 times
        {3, 39, 7},   // symbol 18: repeat zero 50 times
        {1, 0, 0},    // symbol 2 for symbol 256
        {0, 0, 0},    // symbol 0 for the distance code length
    };
    for (uint32_t lane = 0; lane < 8; ++lane) {
        builder.AppendCode(lane, symbols[lane].code, 2);
        builder.AppendExtra(lane, symbols[lane].extra, symbols[lane].extra_bits);
        builder.EndField(lane);
    }

    // Litlen canonical codes of length 2: 65 = 00, 66 = 01, 67 = 10, 256 = 11.
    uint32_t offset = 0;
    while (offset < raw.size()) {
        const uint32_t round_bytes = std::min<uint32_t>(32u, static_cast<uint32_t>(raw.size() - offset));
        for (uint32_t lane = 0; lane < round_bytes; ++lane) {
            const uint8_t ch = raw[offset + lane];
            const uint32_t code = ch == 65 ? 0u : ch == 66 ? 1u : 2u;
            builder.AppendCode(lane, code, 2);
            builder.EndField(lane);
        }
        offset += round_bytes;
        if (offset >= raw.size()) {
            // End of block on the next free lane of the last round (or lane 0 of
            // a new round when the last round was full).
            const uint32_t eob_lane = round_bytes < 32u ? round_bytes : 0u;
            builder.AppendCode(eob_lane, 3, 2);
            builder.EndField(eob_lane);
            break;
        }
    }
    return GDeflateStream(builder.Bytes(), raw.size());
}

// The 'BCPK' container the shim's own compressor writes, for a stream of
// 8-byte blocks: the block size, the uncompressed size, then the transposed
// packet stream.
std::vector<uint8_t> BcPackContainer(const std::vector<uint8_t>& blocks, uint32_t block_bytes) {
    const uint32_t num_blocks = static_cast<uint32_t>(blocks.size() / block_bytes);
    std::vector<uint8_t> transposed(blocks.size());
    for (uint32_t b = 0; b < num_blocks; ++b) {
        for (uint32_t lane = 0; lane < block_bytes; ++lane) {
            transposed[static_cast<size_t>(lane) * num_blocks + b] =
                blocks[static_cast<size_t>(b) * block_bytes + lane];
        }
    }
    std::vector<uint8_t> inner;
    if (!blackwall::io::DsEncodePacketRle(transposed.data(), transposed.size(), inner).ok()) {
        return {};
    }
    std::vector<uint8_t> out;
    out.push_back('B');
    out.push_back('C');
    out.push_back('P');
    out.push_back('K');
    out.push_back(static_cast<uint8_t>(block_bytes & 0xFFu));
    out.push_back(static_cast<uint8_t>((block_bytes >> 8) & 0xFFu));
    out.push_back(0);  // the shim's own transposed payload
    out.push_back(0);
    PushU32Le(out, static_cast<uint32_t>(blocks.size()));
    out.insert(out.end(), inner.begin(), inner.end());
    return out;
}

// ---- the decoded BCPack disk cache -------------------------------------------

std::string Narrow(const std::wstring& text) {
    char buffer[MAX_PATH * 4] = {};
    const int written = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, buffer,
                                            static_cast<int>(sizeof(buffer)), nullptr, nullptr);
    return written > 0 ? std::string(buffer) : std::string();
}

std::vector<std::wstring> CacheEntries(const std::wstring& directory) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW found{};
    const std::wstring pattern = directory + L"\\*.bcpack";
    HANDLE search = FindFirstFileW(pattern.c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return out;
    do {
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            out.push_back(directory + L"\\" + found.cFileName);
        }
    } while (FindNextFileW(search, &found));
    FindClose(search);
    return out;
}

std::vector<uint8_t> ReadWhole(const std::wstring& path) {
    std::vector<uint8_t> bytes;
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return bytes;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(handle, &size)) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!bytes.empty() &&
            (!ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) ||
             read != bytes.size())) {
            bytes.clear();
        }
    }
    CloseHandle(handle);
    return bytes;
}

bool WriteWhole(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = bytes.empty() ||
                    (WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written,
                               nullptr) &&
                     written == bytes.size());
    CloseHandle(handle);
    return ok;
}

// The cache in its own directory: the three inputs name the entry, a corrupt
// entry is refused and healed, and a directory that is not set turns it off.
int TestBcPackDecodeCache(const std::wstring& directory) {
    namespace bwd = blackwall::io;
    bwd::BcPackDecodeCache& cache = bwd::BcPackDecodeCache::Shared();
    std::vector<uint8_t> blocks(4096);
    for (size_t i = 0; i < blocks.size(); ++i) blocks[i] = Pattern(i + 11);
    const std::vector<uint8_t> container = BcPackContainer(blocks, 8);
    SX_CHECK(!container.empty());

    cache.SetDirectory(Narrow(directory));
    cache.Clear();
    cache.ResetStats();

    std::vector<uint8_t> out;
    SX_CHECK(cache.Decode(1, container.data(), container.size(), blocks.size(), out).ok());
    SX_CHECK(out == blocks);
    bwd::BcPackCacheStats stats = cache.Stats();
    SX_CHECK(stats.misses == 1 && stats.stores == 1 && stats.hits == 0 && stats.bytes_written == blocks.size());
    SX_CHECK(CacheEntries(directory).size() == 1);

    // The same source, format and room are answered from the disk; a different
    // room is a different decode and its own entry.
    out.clear();
    SX_CHECK(cache.Decode(1, container.data(), container.size(), blocks.size(), out).ok());
    SX_CHECK(out == blocks);
    stats = cache.Stats();
    SX_CHECK(stats.hits == 1 && stats.stores == 1 && stats.misses == 1);
    out.clear();
    SX_CHECK(cache.Decode(1, container.data(), container.size(), blocks.size() + 64, out).ok());
    SX_CHECK(out == blocks);
    stats = cache.Stats();
    SX_CHECK(stats.hits == 1 && stats.stores == 2 && stats.misses == 2);
    SX_CHECK(CacheEntries(directory).size() == 2);

    // An entry a hand or a torn write damaged is refused, deleted and rebuilt
    // from the source: the blocks are still the source's answer, not the file's.
    for (const std::wstring& entry : CacheEntries(directory)) {
        std::vector<uint8_t> bytes = ReadWhole(entry);
        SX_CHECK(bytes.size() > 80);
        bytes[72] = static_cast<uint8_t>(bytes[72] ^ 0x5A);
        SX_CHECK(WriteWhole(entry, bytes));
    }
    out.clear();
    SX_CHECK(cache.Decode(1, container.data(), container.size(), blocks.size(), out).ok());
    SX_CHECK(out == blocks);
    out.clear();
    SX_CHECK(cache.Decode(1, container.data(), container.size(), blocks.size() + 64, out).ok());
    SX_CHECK(out == blocks);
    stats = cache.Stats();
    SX_CHECK(stats.corrupt_rejections == 2 && stats.stores == 4 && stats.misses == 4 && stats.hits == 1);
    // ... and the healed entries are readable again.
    out.clear();
    SX_CHECK(cache.Decode(1, container.data(), container.size(), blocks.size(), out).ok());
    SX_CHECK(out == blocks && cache.Stats().hits == 2);

    // A source the decoder refuses is reported as a miss and stores nothing.
    std::vector<uint8_t> odd(4000, 0);
    out.clear();
    SX_CHECK(!cache.Decode(1, container.data(), container.size(), odd.size(), out).ok());
    SX_CHECK(cache.Stats().stores == 4);

    // An empty directory turns the cache off: no counters move and no entry is
    // written.
    cache.SetDirectory(std::string());
    const bwd::BcPackCacheStats before = cache.Stats();
    out.clear();
    SX_CHECK(cache.Decode(1, container.data(), container.size(), blocks.size(), out).ok());
    SX_CHECK(out == blocks);
    stats = cache.Stats();
    SX_CHECK(stats.misses == before.misses && stats.stores == before.stores &&
             stats.hits == before.hits);
    return 0;
}

// A fence shaped the way a title's is: an object whose first word is its
// vtable, with ID3D12Fence's Signal in slot 5.
struct StubFence {
    void* const* vtable;
    std::atomic<int32_t> refs;
    uint64_t value;
    int32_t signals;
    int32_t addrefs;
    int32_t releases;
};

uint32_t WINAPI StubFenceAddRef(void* self) {
    auto* fence = static_cast<StubFence*>(self);
    fence->addrefs++;
    return static_cast<uint32_t>(fence->refs.fetch_add(1) + 1);
}

uint32_t WINAPI StubFenceRelease(void* self) {
    auto* fence = static_cast<StubFence*>(self);
    fence->releases++;
    return static_cast<uint32_t>(fence->refs.fetch_sub(1) - 1);
}

int32_t WINAPI StubFenceSignal(void* self, uint64_t value) {
    auto* fence = static_cast<StubFence*>(self);
    fence->value = value;
    fence->signals++;
    return 0;
}

void* kStubFenceVtbl[6] = {nullptr, reinterpret_cast<void*>(&StubFenceAddRef),
                           reinterpret_cast<void*>(&StubFenceRelease), nullptr, nullptr,
                           reinterpret_cast<void*>(&StubFenceSignal)};

}  // namespace

int main() {
    constexpr size_t kFileSize = 200000;
    wchar_t dir[MAX_PATH], path[MAX_PATH], packed_path[MAX_PATH];
    SX_CHECK(GetTempPathW(MAX_PATH, dir) != 0);
    // The shim's BCPack cache is opted into before its first decode: one
    // directory for the requests that go through the shim and one for the cache's
    // own checks, so neither counts the other's entries.
    const std::wstring shim_cache_dir = std::wstring(dir) + L"bwbcpack-shim-" +
                                        std::to_wstring(GetCurrentProcessId());
    const std::wstring cache_dir = std::wstring(dir) + L"bwbcpack-own-" +
                                   std::to_wstring(GetCurrentProcessId());
    SX_CHECK(CreateDirectoryW(shim_cache_dir.c_str(), nullptr) != 0);
    SX_CHECK(CreateDirectoryW(cache_dir.c_str(), nullptr) != 0);
    SX_CHECK(_wputenv_s(L"BLACKWALL_BCPACK_CACHE_DIR", shim_cache_dir.c_str()) == 0);
    // The cache's own checks run last, after every shim request has been made: they
    // name a directory of their own, and the shim's requests have to be counted
    // against the directory the environment named before anything moves it.
    SX_CHECK(GetTempFileNameW(dir, L"sxd", 0, path) != 0);
    {
        std::vector<uint8_t> content(kFileSize);
        for (size_t i = 0; i < kFileSize; ++i) content[i] = Pattern(i);
        const HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        SX_CHECK(h != INVALID_HANDLE_VALUE);
        DWORD written = 0;
        SX_CHECK(WriteFile(h, content.data(), static_cast<DWORD>(kFileSize), &written, nullptr) && written == kFileSize);
        CloseHandle(h);
    }

    // A file holding a zlib stream, so a title's compressed read from disk is
    // driven end to end.
    std::vector<uint8_t> zlib_payload;
    {
        std::vector<uint8_t> raw(4000);
        for (size_t i = 0; i < raw.size(); ++i) raw[i] = Pattern(i + 5);
        zlib_payload = ZlibStored(raw);
    }
    SX_CHECK(GetTempFileNameW(dir, L"sxz", 0, packed_path) != 0);
    {
        const HANDLE h = CreateFileW(packed_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
        SX_CHECK(h != INVALID_HANDLE_VALUE);
        DWORD written = 0;
        SX_CHECK(WriteFile(h, zlib_payload.data(), static_cast<DWORD>(zlib_payload.size()), &written, nullptr) &&
                 written == zlib_payload.size());
        CloseHandle(h);
    }

    void* factory = nullptr;
    SX_CHECK(DStorageGetFactory(&kAnyIid, &factory) == 0 && factory != nullptr);
    SX_CHECK(DStorageGetFactory(&kAnyIid, nullptr) < 0);
    void* again = nullptr;
    SX_CHECK(DStorageGetFactory(&kAnyIid, &again) == 0 && again == factory);
    VCall<uint32_t>(again, kRelease);

    // Every vtable slot is named in the public dstorage_xs.h declaration order,
    // and the factory's formerly unnamed slots answer from the factory's own
    // state: the setters record what they were given and GetStats reports the
    // open queues, files and failures. Slots past the documented tables are named
    // by nothing, are counted, and answer E_NOTIMPL rather than 0.
    {
        SX_CHECK(SlotIs(kFactoryInterface, kCreateQueue, "CreateQueue"));
        SX_CHECK(SlotIs(kFactoryInterface, kSetCpuAffinity, "SetCpuAffinity"));
        SX_CHECK(SlotIs(kFactoryInterface, kSetDebugFlags, "SetDebugFlags"));
        SX_CHECK(SlotIs(kFactoryInterface, kSetStagingBufferSize, "SetStagingBufferSize"));
        SX_CHECK(SlotIs(kFactoryInterface, kGetStats, "GetStats"));
        SX_CHECK(SlotIs(kFactoryInterface, kCreateQueueXbox, "CreateQueue1"));
        SX_CHECK(BlackwallDStorageGuestSlotName(kFactoryInterface, 11) == nullptr);
        SX_CHECK(SlotIs(kQueueInterface, kQueueClose, "Close"));
        SX_CHECK(SlotIs(kQueueInterface, kQueueGetErrorEvent, "GetErrorEvent"));
        SX_CHECK(SlotIs(kQueueInterface, kRetrieveErrorRecord, "RetrieveErrorRecord"));
        SX_CHECK(SlotIs(kQueueInterface, kQuery, "Query"));
        SX_CHECK(SlotIs(kQueueInterface, kQueueEnqueueSetEvent, "EnqueueSetEvent"));
        SX_CHECK(SlotIs(kQueueInterface, kQueueQuery1, "Query1"));
        SX_CHECK(BlackwallDStorageGuestSlotName(kQueueInterface, 14) == nullptr);
        SX_CHECK(SlotIs(kFileInterface, kFileClose, "Close"));
        SX_CHECK(SlotIs(kFileInterface, kFileGetHandle, "GetHandle"));
        SX_CHECK(BlackwallDStorageGuestSlotName(kFileInterface, 5) == nullptr);
        SX_CHECK(SlotIs(kStatusArrayInterface, kIsComplete, "IsComplete"));
        SX_CHECK(SlotIs(kStatusArrayInterface, kGetHResult, "GetHResult"));
        SX_CHECK(BlackwallDStorageGuestSlotName(kStatusArrayInterface, 5) == nullptr);

        // Factory 6 SetCpuAffinity and 7 SetDebugFlags record what they were
        // given and answer without a failure.
        SX_CHECK(VCall<int32_t>(factory, kSetCpuAffinity, 0xFFull) == 0);
        VCall<void>(factory, kSetDebugFlags, 1u);
        // Factory 8 SetStagingBufferSize: the documented sizes are accepted while
        // no queue or file exists, and anything else is refused.
        SX_CHECK(VCall<int32_t>(factory, kSetStagingBufferSize, 24u << 20) == 0);
        SX_CHECK(VCall<int32_t>(factory, kSetStagingBufferSize, 0u) == 0);
        SX_CHECK(VCall<int32_t>(factory, kSetStagingBufferSize, 32u << 20) == 0);
        SX_CHECK(VCall<int32_t>(factory, kSetStagingBufferSize, 12345u) == kInvalidArg);
        // Factory 9 GetStats: an empty factory reports no queues, files or errors.
        FactoryStats stats{};
        VCall<void>(factory, kGetStats, &stats);
        for (int i = 0; i < 4; ++i) {
            SX_CHECK(stats.priority[i].current_queue_count == 0 &&
                     stats.priority[i].total_request_count == 0);
        }
        SX_CHECK(stats.current_open_file_count == 0 && stats.error_count == 0);
        // Factory 11 is past IDStorageFactoryX2's table, slot 15 is past even the
        // padded guards' table: counted, logged and E_NOTIMPL, not 0.
        SX_CHECK(VCall<int32_t>(factory, 11) == kNotImpl);
        SX_CHECK(BlackwallDStorageGuestUnansweredSlotCalls(kFactoryInterface, 11) == 1);
        SX_CHECK(VCall<int32_t>(factory, 15) == kNotImpl);
        SX_CHECK(BlackwallDStorageGuestUnansweredSlotCalls(kFactoryInterface, 15) == 1);
    }

    QueueDesc desc{};
    desc.capacity = 0x80;
    desc.name = "test queue";
    void* queue = nullptr;
    SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &desc, &kAnyIid, &queue) == 0 && queue != nullptr);
    QueueDesc bad = desc;
    bad.capacity = 0x7F;
    void* none = &bad;
    SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &bad, &kAnyIid, &none) < 0 && none == nullptr);
    // The Xbox factory table answers the same description in its queue slot
    // after the extra methods, and a queue created there is usable.
    {
        void* xbox_queue = nullptr;
        SX_CHECK(VCall<int32_t>(factory, kCreateQueueXbox, &desc, &kAnyIid, &xbox_queue) == 0 &&
                 xbox_queue != nullptr);
        void* xbox_none = &bad;
        SX_CHECK(VCall<int32_t>(factory, kCreateQueueXbox, &bad, &kAnyIid, &xbox_none) < 0 &&
                 xbox_none == nullptr);
        SX_CHECK(VCall<uint32_t>(xbox_queue, kRelease) == 0);
    }

    // With a queue alive the staging buffer size can no longer change.
    SX_CHECK(VCall<int32_t>(factory, kSetStagingBufferSize, 16u << 20) == kInvalidArg);

    void* status = nullptr;
    SX_CHECK(VCall<int32_t>(factory, kCreateStatusArray, 4u, "test status", &kAnyIid, &status) == 0 && status != nullptr);
    SX_CHECK(VCall<int32_t>(status, kIsComplete, 0u) != 0);
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);

    void* file = nullptr;
    SX_CHECK(VCall<int32_t>(factory, kOpenFile, static_cast<const wchar_t*>(path), &kAnyIid, &file) == 0 && file != nullptr);
    void* missing = &bad;
    SX_CHECK(VCall<int32_t>(factory, kOpenFile, L"Z:\\no\\such\\file.bin", &kAnyIid, &missing) < 0 && missing == nullptr);

    // Slot 5 of the status array and of the file is past their documented tables:
    // counted and E_NOTIMPL, not 0.
    SX_CHECK(VCall<int32_t>(status, 5) == kNotImpl);
    SX_CHECK(BlackwallDStorageGuestUnansweredSlotCalls(kStatusArrayInterface, 5) == 1);
    SX_CHECK(VCall<int32_t>(file, 5) == kNotImpl);
    SX_CHECK(BlackwallDStorageGuestUnansweredSlotCalls(kFileInterface, 5) == 1);

    // A title sizes the file through a handle it then closes itself.
    {
        const HANDLE h = VCall<HANDLE>(file, kFileGetHandle);
        SX_CHECK(h != nullptr && h != INVALID_HANDLE_VALUE);
        LARGE_INTEGER size{};
        SX_CHECK(GetFileSizeEx(h, &size) && size.QuadPart == static_cast<LONGLONG>(kFileSize));
        SX_CHECK(CloseHandle(h));
    }

    // Two reads and a status write; nothing runs before Submit.
    std::vector<uint8_t> a(1000), b(50000);
    Request ra = FileRead(file, 100, a.data(), static_cast<uint32_t>(a.size()));
    Request rb = FileRead(file, 123456, b.data(), static_cast<uint32_t>(b.size()));
    VCall<void>(queue, kEnqueueRequest, &ra);
    VCall<void>(queue, kEnqueueRequest, &rb);
    std::memset(&ra, 0xEE, sizeof(ra));  // the title may reuse the structure at once
    VCall<void>(queue, kEnqueueStatus, status, 0u);
    SX_CHECK(VCall<int32_t>(status, kIsComplete, 0u) == 0);
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == static_cast<int32_t>(0x8000000Au));
    Sleep(20);
    SX_CHECK(VCall<int32_t>(status, kIsComplete, 0u) == 0);
    VCall<void>(queue, kSubmit);
    SX_CHECK(WaitComplete(status, 0));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
    SX_CHECK(Matches(a, 100) && Matches(b, 123456));

    // A queue that has nothing in it says so, and it reports the description and
    // the bytes it moved.
    {
        uint32_t info_size = 0;
        uint32_t empty = 0xFFFFFFFFu;
        VCall<void>(queue, kQuery, 1u, &empty, static_cast<uint32_t>(sizeof(empty)), &info_size);
        SX_CHECK(info_size == sizeof(empty) && empty == 1u);
        uint64_t bytes = 0;
        VCall<void>(queue, kQuery, 2u, &bytes, static_cast<uint32_t>(sizeof(bytes)), &info_size);
        SX_CHECK(info_size == sizeof(bytes) && bytes == 1000u + 50000u);
        QueueDesc described{};
        VCall<void>(queue, kQuery, 0u, &described, static_cast<uint32_t>(sizeof(described)), &info_size);
        SX_CHECK(info_size == sizeof(described) && described.capacity == desc.capacity &&
                 described.source_type == 0u);
        // An info type the shim does not fill answers with a size of zero.
        info_size = 0xFFFFFFFFu;
        VCall<void>(queue, kQuery, 40u, &empty, static_cast<uint32_t>(sizeof(empty)), &info_size);
        SX_CHECK(info_size == 0u);
    }

    // Factory 9 GetStats reports that queue from the queue's own counters: two
    // requests enqueued and finished, one status entry, 51,000 source bytes, one
    // open file and no failure yet.
    {
        FactoryStats stats{};
        VCall<void>(factory, kGetStats, &stats);
        // Two normal-priority queues were created (this one and the released Xbox
        // queue), never more than two at once.
        SX_CHECK(stats.priority[1].current_queue_count == 1 && stats.priority[1].max_queue_count == 2);
        SX_CHECK(stats.priority[1].pending_request_count == 0);
        SX_CHECK(stats.priority[1].total_request_count == 2);
        SX_CHECK(stats.priority[1].total_status_count == 1);
        SX_CHECK(stats.priority[1].total_fence_count == 0);
        SX_CHECK(stats.priority[1].total_request_source_byte_count == 1000u + 50000u);
        SX_CHECK(stats.priority[1].cumulative_queue_count == 2);  // the released Xbox queue and this one
        SX_CHECK(stats.priority[0].current_queue_count == 0 && stats.priority[2].current_queue_count == 0 &&
                 stats.priority[3].current_queue_count == 0);
        SX_CHECK(stats.current_open_file_count == 1 && stats.max_open_file_count == 1 &&
                 stats.cumulative_open_file_count == 1);
        SX_CHECK(stats.error_count == 0);
    }

    // A read past the end fails its status entry; the next batch is clean again.
    // GetErrorEvent (slot 9) hands the title an event the queue signals when a
    // request fails, and it is quiet until the failure has happened.
    HANDLE error_event = VCall<HANDLE>(queue, kQueueGetErrorEvent);
    SX_CHECK(error_event != nullptr && error_event != INVALID_HANDLE_VALUE);
    SX_CHECK(WaitForSingleObject(error_event, 0) == WAIT_TIMEOUT);
    std::vector<uint8_t> c(64);
    Request rc = FileRead(file, kFileSize - 10, c.data(), static_cast<uint32_t>(c.size()));
    rc.name = "past the end";
    Request rd = FileRead(file, 0, a.data(), static_cast<uint32_t>(a.size()));
    VCall<void>(queue, kEnqueueRequest, &rc);
    VCall<void>(queue, kEnqueueRequest, &rd);
    VCall<void>(queue, kEnqueueStatus, status, 1u);
    VCall<void>(queue, kSubmit);
    SX_CHECK(WaitComplete(status, 1));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) < 0);
    SX_CHECK(Matches(a, 0));
    SX_CHECK(WaitForSingleObject(error_event, 2000) == WAIT_OBJECT_0);

    // The failure is in the queue's own record, which the reader drains; the
    // drain also disarms the event, because no failure is left to retrieve. A
    // second GetErrorEvent handle names the same event and is the title's to close.
    {
        ErrorRecord record{};
        VCall<void>(queue, kRetrieveErrorRecord, &record);
        SX_CHECK(record.failure_count == 1u && record.first_failure < 0);
        SX_CHECK(std::strcmp(record.failed_request_name, "past the end") == 0);
        SX_CHECK(WaitForSingleObject(error_event, 0) == WAIT_TIMEOUT);
        ErrorRecord empty_record{};
        VCall<void>(queue, kRetrieveErrorRecord, &empty_record);
        SX_CHECK(empty_record.failure_count == 0u);
        HANDLE same_event = VCall<HANDLE>(queue, kQueueGetErrorEvent);
        SX_CHECK(same_event != nullptr && same_event != INVALID_HANDLE_VALUE && same_event != error_event);
        SX_CHECK(CloseHandle(same_event));
        SX_CHECK(CloseHandle(error_event));
    }

    // DSTORAGE_REQUEST::Name is the title's string and stays the title's: it may
    // be overwritten or freed the moment EnqueueRequest returns. The failure
    // record must still carry the name the request was enqueued with, copied at
    // enqueue rather than read through the caller's pointer when the request
    // fails.
    {
        std::vector<uint8_t> short_read(64, 0);
        char stack_name[40];
        std::strcpy(stack_name, "transient stack name");
        Request stack_request = FileRead(file, kFileSize - 10, short_read.data(),
                                         static_cast<uint32_t>(short_read.size()));
        stack_request.name = stack_name;
        VCall<void>(queue, kEnqueueRequest, &stack_request);
        // The title reuses the buffer before the request has run.
        std::strcpy(stack_name, "OVERWRITTEN AFTER ENQUEUE");

        std::string heap_name = "transient heap name";
        Request heap_request = FileRead(file, kFileSize - 10, short_read.data(),
                                        static_cast<uint32_t>(short_read.size()));
        heap_request.name = heap_name.c_str();
        VCall<void>(queue, kEnqueueRequest, &heap_request);
        // The title releases the string before the request has run.
        heap_name.assign(512, 'z');
        heap_name.shrink_to_fit();
        heap_name.clear();

        VCall<void>(queue, kEnqueueStatus, status, 2u);
        VCall<void>(queue, kSubmit);
        SX_CHECK(WaitComplete(status, 2));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 2u) < 0);
        ErrorRecord record{};
        VCall<void>(queue, kRetrieveErrorRecord, &record);
        SX_CHECK(record.failure_count == 2u && record.first_failure < 0);
        SX_CHECK(std::strcmp(record.failed_request_name, "transient stack name") == 0);
    }

    VCall<void>(queue, kEnqueueRequest, &rb);
    VCall<void>(queue, kEnqueueStatus, status, 2u);
    VCall<void>(queue, kSubmit);
    SX_CHECK(WaitComplete(status, 2));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 2u) == 0);

    // A zlib source is inflated on the way to the destination, both from a file
    // and from memory.
    {
        void* packed_file = nullptr;
        SX_CHECK(VCall<int32_t>(factory, kOpenFile, static_cast<const wchar_t*>(packed_path), &kAnyIid,
                                &packed_file) == 0 && packed_file != nullptr);
        std::vector<uint8_t> inflated(4000, 0);
        Request rz = FileRead(packed_file, 0, inflated.data(), static_cast<uint32_t>(zlib_payload.size()));
        rz.destination_size = static_cast<uint32_t>(inflated.size());
        rz.options = kZlib;
        rz.name = "zlib read";
        VCall<void>(queue, kEnqueueRequest, &rz);
        VCall<void>(queue, kEnqueueStatus, status, 3u);
        VCall<void>(queue, kSubmit);
        SX_CHECK(WaitComplete(status, 3));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 3u) == 0);
        for (size_t i = 0; i < inflated.size(); ++i) SX_CHECK(inflated[i] == Pattern(i + 5));
        SX_CHECK(VCall<uint32_t>(packed_file, kRelease) == 0);
    }

    // More than half the capacity waiting (65 of 128 entries) submits without a Submit call.
    std::vector<uint8_t> many(64 * 16);
    for (uint32_t i = 0; i < 64; ++i) {
        Request r = FileRead(file, i * 1000, many.data() + i * 16, 16);
        VCall<void>(queue, kEnqueueRequest, &r);
    }
    Sleep(20);
    SX_CHECK(many[0] == 0 && many[15] == 0);
    VCall<void>(queue, kEnqueueStatus, status, 0u);
    SX_CHECK(WaitComplete(status, 0));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
    for (uint32_t i = 0; i < 64; ++i) {
        SX_CHECK(many[i * 16] == Pattern(i * 1000) && many[i * 16 + 15] == Pattern(i * 1000 + 15));
    }

    // Memory-sourced queue.
    QueueDesc mem_desc = desc;
    mem_desc.source_type = 1;
    void* mem_queue = nullptr;
    SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &mem_desc, &kAnyIid, &mem_queue) == 0 && mem_queue != nullptr);
    std::vector<uint8_t> src(4096), dst(4096);
    for (size_t i = 0; i < src.size(); ++i) src[i] = Pattern(i + 77);
    Request rm = MemoryWrite(src.data(), static_cast<uint32_t>(src.size()), dst.data(),
                             static_cast<uint32_t>(dst.size()));
    VCall<void>(mem_queue, kEnqueueRequest, &rm);
    VCall<void>(mem_queue, kEnqueueStatus, status, 1u);
    VCall<void>(mem_queue, kSubmit);
    SX_CHECK(WaitComplete(status, 1));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) == 0);
    SX_CHECK(dst == src);
    // A file request does not belong on it.
    VCall<void>(mem_queue, kEnqueueRequest, &rd);
    VCall<void>(mem_queue, kEnqueueStatus, status, 1u);
    VCall<void>(mem_queue, kSubmit);
    SX_CHECK(WaitComplete(status, 1));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) < 0);

    // A GDeflate tile stream is the console's own hardware framing, and the
    // request decodes it on the way to the destination.
    {
        std::vector<uint8_t> raw(4096);
        for (size_t i = 0; i < raw.size(); ++i) raw[i] = Pattern(i + 9);
        std::vector<uint8_t> stream = GDeflateStored(raw);
        std::vector<uint8_t> out(4096, 0);
        Request rg = MemoryWrite(stream.data(), static_cast<uint32_t>(stream.size()), out.data(),
                                 static_cast<uint32_t>(out.size()));
        rg.options |= kGDeflate;
        rg.name = "gdeflate request";
        VCall<void>(mem_queue, kEnqueueRequest, &rg);
        VCall<void>(mem_queue, kEnqueueStatus, status, 3u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 3));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 3u) == 0);
        SX_CHECK(out == raw);

        // Multi-lane stored and dynamic-Huffman vectors: the stored bytes and
        // the dynamic precode/literal symbols live across the 32 lanes, not in
        // lane 0 alone.
        std::vector<uint8_t> stored_raw(96);
        for (size_t i = 0; i < stored_raw.size(); ++i) stored_raw[i] = Pattern(i + 33);
        const std::vector<uint8_t> stored_stream = GDeflateStored(stored_raw);
        std::vector<uint8_t> stored_decoded;
        SX_CHECK(blackwall::io::DsDecodeGDeflate(stored_stream.data(), stored_stream.size(),
                                                 stored_decoded).ok());
        SX_CHECK(stored_decoded == stored_raw);

        std::vector<uint8_t> dynamic_raw(40);
        const uint8_t letters[3] = {'A', 'B', 'C'};
        for (size_t i = 0; i < dynamic_raw.size(); ++i) dynamic_raw[i] = letters[i % 3u];
        const std::vector<uint8_t> dynamic_stream = GDeflateDynamicLiterals(dynamic_raw);
        std::vector<uint8_t> dynamic_decoded;
        SX_CHECK(blackwall::io::DsDecodeGDeflate(dynamic_stream.data(), dynamic_stream.size(),
                                                 dynamic_decoded).ok());
        SX_CHECK(dynamic_decoded == dynamic_raw);
        std::vector<uint8_t> dynamic_out(40, 0);
        Request rdyn = MemoryWrite(const_cast<uint8_t*>(dynamic_stream.data()),
                                   static_cast<uint32_t>(dynamic_stream.size()), dynamic_out.data(),
                                   static_cast<uint32_t>(dynamic_out.size()));
        rdyn.options |= kGDeflate;
        rdyn.name = "dynamic multi-lane gdeflate request";
        VCall<void>(mem_queue, kEnqueueRequest, &rdyn);
        VCall<void>(mem_queue, kEnqueueStatus, status, 3u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 3));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 3u) == 0);
        SX_CHECK(dynamic_out == dynamic_raw);
    }

    // A BCPack request reaches the block decoder: the container the shim's own
    // compressor writes carries 8-byte blocks transposed by lane, and the
    // destination is the blocks put back in order.
    {
        std::vector<uint8_t> blocks(4096);
        for (size_t i = 0; i < blocks.size(); ++i) blocks[i] = Pattern(i + 11);
        const std::vector<uint8_t> container = BcPackContainer(blocks, 8);
        SX_CHECK(!container.empty());

        std::vector<uint8_t> out(4096, 0);
        Request rbc = MemoryWrite(const_cast<uint8_t*>(container.data()),
                                  static_cast<uint32_t>(container.size()), out.data(),
                                  static_cast<uint32_t>(out.size()));
        rbc.options |= kBcPack | (1ull << kBcFormatShift);  // BC1
        rbc.name = "bcpack request";
        VCall<void>(mem_queue, kEnqueueRequest, &rbc);
        VCall<void>(mem_queue, kEnqueueStatus, status, 0u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 0));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
        SX_CHECK(out == blocks);

        // A destination that is not a whole number of the format's blocks is
        // refused rather than decoded in part.
        std::vector<uint8_t> odd(4000, 0);
        Request rbad = rbc;
        rbad.destination = odd.data();
        rbad.destination_size = static_cast<uint32_t>(odd.size());
        VCall<void>(mem_queue, kEnqueueRequest, &rbad);
        VCall<void>(mem_queue, kEnqueueStatus, status, 0u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 0));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) < 0);

        // The shim's decode went through the decoded BCPack disk cache: one entry
        // was written for the request that decoded, and the same request again is
        // answered from the disk without decoding.
        {
            std::vector<uint8_t> again_blocks(4096, 0);
            Request rsame = rbc;
            rsame.destination = again_blocks.data();
            VCall<void>(mem_queue, kEnqueueRequest, &rsame);
            VCall<void>(mem_queue, kEnqueueStatus, status, 0u);
            VCall<void>(mem_queue, kSubmit);
            SX_CHECK(WaitComplete(status, 0));
            SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
            SX_CHECK(again_blocks == blocks);
            blackwall::io::BcPackCacheStats cache_stats{};
            SX_CHECK(BlackwallDStorageGuestBcPackCacheStats(&cache_stats) == 0);
            SX_CHECK(cache_stats.stores == 1 && cache_stats.hits == 1);
            SX_CHECK(CacheEntries(shim_cache_dir).size() == 1);
        }
    }

    // A swizzled destination is a texture's resource memory: the request's BC
    // number names the format and `reserved` names the subresource's box in
    // elements, and the rows land where the console's layout puts them.
    {
        const uint32_t width_elements = 64, height_elements = 32;
        std::vector<uint8_t> linear(static_cast<size_t>(width_elements) * height_elements * 8);
        for (size_t i = 0; i < linear.size(); ++i) linear[i] = Pattern(i + 3);

        XG_TEXTURE2D_DESC texture_desc{};
        texture_desc.Width = width_elements * 4;
        texture_desc.Height = height_elements * 4;
        texture_desc.MipLevels = 1;
        texture_desc.ArraySize = 1;
        texture_desc.Format = 71;  // DXGI_FORMAT_BC1_UNORM
        texture_desc.SampleDesc.Count = 1;
        texture_desc.SwizzleMode = XG_SWIZZLE_MODE_4KB_S;
        XG_RESOURCE_LAYOUT layout{};
        bwxg::ComputeTexture2DLayout(texture_desc, &layout);
        SX_CHECK(bwxg::IsAddressable(layout) && layout.SizeBytes >= linear.size());

        std::vector<uint8_t> texture(layout.SizeBytes, 0);
        Request rsw = MemoryWrite(linear.data(), static_cast<uint32_t>(linear.size()), texture.data(),
                                  static_cast<uint32_t>(texture.size()));
        rsw.options |= (static_cast<uint64_t>(XG_SWIZZLE_MODE_4KB_S) << kSwizzleShift) |
                       (1ull << kBcFormatShift);
        rsw.reserved = width_elements | (height_elements << 16);
        rsw.name = "swizzled request";
        VCall<void>(mem_queue, kEnqueueRequest, &rsw);
        VCall<void>(mem_queue, kEnqueueStatus, status, 1u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 1));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) == 0);

        // The bytes really are in the console's layout, not in row order ...
        SX_CHECK(std::memcmp(texture.data(), linear.data(), linear.size()) != 0);
        // ... and reading the subresource back through the same layout returns
        // the rows the request carried.
        std::vector<uint8_t> back(linear.size(), 0);
        SX_CHECK(bwxg::CopyFromSubresource(layout, texture.data(), 0, 0, back.data(), width_elements * 8));
        SX_CHECK(back == linear);

        // With no box word, the standard default placement treats the decoded
        // blocks as one linear row of blocks instead of refusing the request.
        {
            const uint32_t default_blocks = static_cast<uint32_t>(linear.size() / 8u);
            XG_TEXTURE2D_DESC default_desc{};
            default_desc.Width = default_blocks * 4u;
            default_desc.Height = 4u;
            default_desc.MipLevels = 1;
            default_desc.ArraySize = 1;
            default_desc.Format = 71;
            default_desc.SampleDesc.Count = 1;
            default_desc.SwizzleMode = XG_SWIZZLE_MODE_4KB_S;
            XG_RESOURCE_LAYOUT default_layout{};
            bwxg::ComputeTexture2DLayout(default_desc, &default_layout);
            SX_CHECK(bwxg::IsAddressable(default_layout));
            std::vector<uint8_t> default_texture(default_layout.SizeBytes, 0);
            Request rdefault = rsw;
            rdefault.destination = default_texture.data();
            rdefault.destination_size = static_cast<uint32_t>(default_texture.size());
            rdefault.reserved = 0;
            rdefault.name = "default swizzle placement";
            VCall<void>(mem_queue, kEnqueueRequest, &rdefault);
            VCall<void>(mem_queue, kEnqueueStatus, status, 1u);
            VCall<void>(mem_queue, kSubmit);
            SX_CHECK(WaitComplete(status, 1));
            SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) == 0);
            std::vector<uint8_t> default_back(linear.size(), 0);
            SX_CHECK(bwxg::CopyFromSubresource(default_layout, default_texture.data(), 0, 0,
                                               default_back.data(), default_blocks * 8u));
            SX_CHECK(default_back == linear);
        }

        // A swizzle mode with no texel addressing is refused, and so is a
        // swizzled destination that names no BC format.
        Request rbad = rsw;
        rbad.options = kSourceMemory |
                       (static_cast<uint64_t>(XG_SWIZZLE_MODE_64KB_S) << kSwizzleShift) |
                       (1ull << kBcFormatShift);
        VCall<void>(mem_queue, kEnqueueRequest, &rbad);
        VCall<void>(mem_queue, kEnqueueStatus, status, 1u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 1));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) < 0);

        Request rnoformat = rsw;
        rnoformat.options = kSourceMemory | (static_cast<uint64_t>(XG_SWIZZLE_MODE_4KB_S) << kSwizzleShift);
        VCall<void>(mem_queue, kEnqueueRequest, &rnoformat);
        VCall<void>(mem_queue, kEnqueueStatus, status, 1u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 1));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) < 0);
    }

    // A physical destination is a view of the console's own pages: the request
    // names the 4 KiB page inside it the write starts at, and the view's base is
    // a whole 64 KiB page.
    {
        auto* phys = static_cast<uint8_t*>(_aligned_malloc(65536, 65536));
        SX_CHECK(phys != nullptr);
        std::memset(phys, 0, 65536);

        Request rp = MemoryWrite(src.data(), 4096, phys, 65536);
        rp.options |= kDestinationPhysical;
        rp.destination_page_offset = 1;  // the second page of the view
        VCall<void>(mem_queue, kEnqueueRequest, &rp);
        VCall<void>(mem_queue, kEnqueueStatus, status, 0u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 0));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
        SX_CHECK(std::memcmp(phys + 4096, src.data(), 4096) == 0);
        SX_CHECK(phys[0] == 0 && phys[4095] == 0);

        // A page past the view, and a view the host did not hand out on a page
        // boundary, are both refused.
        Request rpast = rp;
        rpast.destination_page_offset = 16;  // 64 KiB in, which is the whole view
        VCall<void>(mem_queue, kEnqueueRequest, &rpast);
        VCall<void>(mem_queue, kEnqueueStatus, status, 0u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 0));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) < 0);

        Request rmisaligned = rp;
        rmisaligned.destination = phys + 4096;
        rmisaligned.destination_page_offset = 0;
        VCall<void>(mem_queue, kEnqueueRequest, &rmisaligned);
        VCall<void>(mem_queue, kEnqueueStatus, status, 0u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 0));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) < 0);

        // The source side of the same rule.
        std::memcpy(phys, src.data(), 4096);
        std::vector<uint8_t> from_phys(4096, 0);
        Request rphys = MemoryWrite(phys, 4096, from_phys.data(), 4096);
        rphys.options = kSourcePhysical;
        VCall<void>(mem_queue, kEnqueueRequest, &rphys);
        VCall<void>(mem_queue, kEnqueueStatus, status, 0u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 0));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
        SX_CHECK(from_phys == src);

        Request rphysbad = rphys;
        rphysbad.source = phys + 4096;
        VCall<void>(mem_queue, kEnqueueRequest, &rphysbad);
        VCall<void>(mem_queue, kEnqueueStatus, status, 0u);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 0));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) < 0);

        _aligned_free(phys);
    }

    // A fence signal retires in queue order: nothing is signalled before the
    // queue is submitted, and the requests ahead of it have run when it is.
    // The queue holds its own fence reference, so the caller may release its
    // reference before the signal entry runs.
    {
        StubFence fence{const_cast<void* const*>(kStubFenceVtbl), 1, 0, 0, 0, 0};
        std::vector<uint8_t> out(1024, 0);
        Request rf = MemoryWrite(src.data(), 1024, out.data(), 1024);
        VCall<void>(mem_queue, kEnqueueRequest, &rf);
        VCall<void>(mem_queue, kEnqueueSignal, static_cast<void*>(&fence), 500ull);
        VCall<void>(mem_queue, kEnqueueStatus, status, 2u);
        SX_CHECK(fence.addrefs == 1 && fence.refs.load() == 2);
        SX_CHECK(VCall<uint32_t>(static_cast<void*>(&fence), kRelease) == 1);
        SX_CHECK(fence.refs.load() == 1);
        SX_CHECK(fence.signals == 0);
        SX_CHECK(out[0] == 0);
        VCall<void>(mem_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 2));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 2u) == 0);
        SX_CHECK(fence.signals == 1 && fence.value == 500ull);
        SX_CHECK(fence.addrefs == 1 && fence.releases == 2 && fence.refs.load() == 0);
        SX_CHECK(std::memcmp(out.data(), src.data(), 1024) == 0);
    }

    // Cancelling by tag retires the matching request without running it, and
    // leaves the rest of the batch alone.
    {
        std::vector<uint8_t> keep(256, 0), drop(256, 0x5A);
        Request rkeep = FileRead(file, 0, keep.data(), static_cast<uint32_t>(keep.size()));
        rkeep.cancellation_tag = 0x21;
        Request rdrop = FileRead(file, 512, drop.data(), static_cast<uint32_t>(drop.size()));
        rdrop.cancellation_tag = 0x11;
        VCall<void>(queue, kEnqueueRequest, &rkeep);
        VCall<void>(queue, kEnqueueRequest, &rdrop);
        VCall<void>(queue, kCancelRequestsWithTag, 0xF0ull, 0x10ull);
        VCall<void>(queue, kEnqueueStatus, status, 3u);
        VCall<void>(queue, kSubmit);
        SX_CHECK(WaitComplete(status, 3));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 3u) == 0);
        SX_CHECK(drop[0] == 0x5A && keep[0] == Pattern(0));
    }

    // Close (slot 8) submits what is enqueued and blocks until every entry has
    // run: a request and a status write enqueued without a Submit are both done
    // when Close returns, and the queue ignores what is enqueued after it.
    {
        std::vector<uint8_t> out(1024, 0);
        Request r = MemoryWrite(src.data(), 1024, out.data(), 1024);
        VCall<void>(mem_queue, kEnqueueRequest, &r);
        VCall<void>(mem_queue, kEnqueueStatus, status, 1u);
        VCall<void>(mem_queue, kQueueClose);
        SX_CHECK(VCall<int32_t>(status, kIsComplete, 1u) != 0);
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) == 0);
        SX_CHECK(out == std::vector<uint8_t>(src.begin(), src.begin() + 1024));

        std::vector<uint8_t> after(1024, 0xAB);
        Request late = MemoryWrite(src.data(), 1024, after.data(), 1024);
        VCall<void>(mem_queue, kEnqueueRequest, &late);
        VCall<void>(mem_queue, kEnqueueStatus, status, 2u);
        VCall<void>(mem_queue, kSubmit);
        Sleep(20);
        SX_CHECK(after[0] == 0xAB && after[1023] == 0xAB);
    }

    // IDStorageQueueX1::EnqueueSetEvent (slot 12) and IDStorageQueueX2::Query1
    // (slot 13) answer from the queue's own state. An event enqueued after two
    // requests is not signalled before the queue is submitted and is signalled
    // only once both requests have completed, and only once. The queue
    // duplicates the handle at enqueue, so the title's own handle is closed
    // before the batch runs.
    {
        uint32_t info_size = 0;
        const QueueInfo1 base = QueryExtended(queue, &info_size);
        SX_CHECK(info_size == sizeof(base));
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        SX_CHECK(event != nullptr && event != INVALID_HANDLE_VALUE);
        HANDLE watcher = nullptr;
        SX_CHECK(DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &watcher, 0, FALSE,
                                 DUPLICATE_SAME_ACCESS) != 0);
        std::vector<uint8_t> first(1000, 0), second(50000, 0);
        Request r1 = FileRead(file, 100, first.data(), static_cast<uint32_t>(first.size()));
        Request r2 = FileRead(file, 123456, second.data(), static_cast<uint32_t>(second.size()));
        VCall<void>(queue, kEnqueueRequest, &r1);
        VCall<void>(queue, kEnqueueRequest, &r2);
        VCall<void>(queue, kQueueEnqueueSetEvent, event);
        SX_CHECK(CloseHandle(event));  // the queue holds its own duplicate
        SX_CHECK(WaitForSingleObject(watcher, 0) == WAIT_TIMEOUT && first[0] == 0 && second[0] == 0);
        // Two requests and the event entry itself are waiting, none submitted.
        const QueueInfo1 waiting = QueryExtended(queue);
        SX_CHECK(waiting.pending_depth == 3u && waiting.queued_depth == 0u);
        VCall<void>(queue, kSubmit);
        SX_CHECK(WaitForSingleObject(watcher, 5000) == WAIT_OBJECT_0);
        // The event retired after both requests completed ...
        SX_CHECK(Matches(first, 100) && Matches(second, 123456));
        // ... and was signalled once: later work does not signal it again.
        {
            std::vector<uint8_t> after(1024, 0);
            Request r3 = FileRead(file, 0, after.data(), static_cast<uint32_t>(after.size()));
            VCall<void>(queue, kEnqueueRequest, &r3);
            VCall<void>(queue, kEnqueueStatus, status, 0u);
            VCall<void>(queue, kSubmit);
            SX_CHECK(WaitComplete(status, 0));
            SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
            SX_CHECK(WaitForSingleObject(watcher, 0) == WAIT_TIMEOUT);
            SX_CHECK(Matches(after, 0));
        }
        const QueueInfo1 after = QueryExtended(queue);
        SX_CHECK(after.requests_enqueued - base.requests_enqueued == 3u);
        SX_CHECK(after.statuses_enqueued - base.statuses_enqueued == 1u);
        SX_CHECK(after.events_enqueued - base.events_enqueued == 1u);
        SX_CHECK(after.signals_enqueued == base.signals_enqueued);
        SX_CHECK(after.bytes_completed - base.bytes_completed == 1000u + 50000u + 1024u);
        SX_CHECK(after.pending_depth == 0u && after.queued_depth == 0u);
        SX_CHECK(CloseHandle(watcher));
    }

    // Two events fire in order: the first is signalled while the backlog behind
    // it is still waiting, the second only once that backlog has completed, and
    // the extended query reports the live queued depth of the backlog.
    {
        HANDLE first_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE second_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        SX_CHECK(first_event != nullptr && second_event != nullptr);
        std::vector<uint8_t> scratch(kFileSize, 0);
        Request read = FileRead(file, 0, scratch.data(), static_cast<uint32_t>(scratch.size()));
        VCall<void>(queue, kQueueEnqueueSetEvent, first_event);
        for (int i = 0; i < 512; ++i) VCall<void>(queue, kEnqueueRequest, &read);
        VCall<void>(queue, kQueueEnqueueSetEvent, second_event);
        VCall<void>(queue, kSubmit);
        SX_CHECK(WaitForSingleObject(first_event, 5000) == WAIT_OBJECT_0);
        const QueueInfo1 live = QueryExtended(queue);
        SX_CHECK(live.queued_depth > 0u);
        SX_CHECK(WaitForSingleObject(second_event, 0) == WAIT_TIMEOUT);
        SX_CHECK(WaitForSingleObject(second_event, 15000) == WAIT_OBJECT_0);
        SX_CHECK(Matches(scratch, 0));
        SX_CHECK(CloseHandle(first_event));
        SX_CHECK(CloseHandle(second_event));
    }

    // A failed request entry still results in the event enqueued after it being
    // signalled, and the failure lands in the queue's own error record.
    {
        HANDLE fail_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        SX_CHECK(fail_event != nullptr);
        std::vector<uint8_t> short_read(64, 0);
        Request failing = FileRead(file, kFileSize - 10, short_read.data(),
                                   static_cast<uint32_t>(short_read.size()));
        failing.name = "event after failure";
        VCall<void>(queue, kEnqueueRequest, &failing);
        VCall<void>(queue, kQueueEnqueueSetEvent, fail_event);
        VCall<void>(queue, kSubmit);
        SX_CHECK(WaitForSingleObject(fail_event, 5000) == WAIT_OBJECT_0);
        ErrorRecord failed{};
        VCall<void>(queue, kRetrieveErrorRecord, &failed);
        SX_CHECK(failed.failure_count == 1u && failed.first_failure < 0);
        SX_CHECK(std::strcmp(failed.failed_request_name, "event after failure") == 0);
        SX_CHECK(CloseHandle(fail_event));
    }

    // Query1 uses the same size negotiation as the base Query: a short buffer, a
    // null buffer or an info type the shim does not fill answers a size of zero
    // and fills nothing.
    {
        QueueInfo1 small{};
        uint32_t info_size = 0xFFFFFFFFu;
        VCall<void>(queue, kQueueQuery1, 0u, static_cast<void*>(&small),
                    static_cast<uint32_t>(sizeof(QueueInfo1) - 1), &info_size);
        SX_CHECK(info_size == 0u && small.bytes_completed == 0u && small.requests_enqueued == 0u);
        info_size = 0xFFFFFFFFu;
        VCall<void>(queue, kQueueQuery1, 0u, static_cast<void*>(nullptr),
                    static_cast<uint32_t>(sizeof(QueueInfo1)), &info_size);
        SX_CHECK(info_size == 0u);
        info_size = 0xFFFFFFFFu;
        VCall<void>(queue, kQueueQuery1, 40u, static_cast<void*>(&small),
                    static_cast<uint32_t>(sizeof(QueueInfo1)), &info_size);
        SX_CHECK(info_size == 0u && small.bytes_completed == 0u);
    }

    // A closed queue ignores a late EnqueueSetEvent like its neighbours, while
    // an event enqueued before Close is signalled when Close drains the queue.
    // An event still waiting when its queue is destroyed is released with it.
    {
        QueueDesc event_desc = desc;
        event_desc.name = "event queue";
        void* event_queue = nullptr;
        SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &event_desc, &kAnyIid, &event_queue) == 0 &&
                 event_queue != nullptr);
        HANDLE drained = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE late = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SX_CHECK(drained != nullptr && late != nullptr);
        VCall<void>(event_queue, kQueueEnqueueSetEvent, drained);
        VCall<void>(event_queue, kQueueClose);
        SX_CHECK(WaitForSingleObject(drained, 0) == WAIT_OBJECT_0);
        VCall<void>(event_queue, kQueueEnqueueSetEvent, late);
        VCall<void>(event_queue, kSubmit);
        Sleep(20);
        SX_CHECK(WaitForSingleObject(late, 0) == WAIT_TIMEOUT);
        const QueueInfo1 closed = QueryExtended(event_queue);
        SX_CHECK(closed.events_enqueued == 1u && closed.pending_depth == 0u &&
                 closed.queued_depth == 0u && closed.bytes_completed == 0u);
        SX_CHECK(CloseHandle(drained));
        SX_CHECK(CloseHandle(late));
        SX_CHECK(VCall<uint32_t>(event_queue, kRelease) == 0);

        void* dropped_queue = nullptr;
        SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &event_desc, &kAnyIid, &dropped_queue) == 0 &&
                 dropped_queue != nullptr);
        HANDLE dropped = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        SX_CHECK(dropped != nullptr);
        VCall<void>(dropped_queue, kQueueEnqueueSetEvent, dropped);
        SX_CHECK(VCall<uint32_t>(dropped_queue, kRelease) == 0);
        SX_CHECK(CloseHandle(dropped));
    }

    // Slots 14 and 15 are past the documented queue table: counted, logged and
    // E_NOTIMPL, not 0. Neither answered extension slot has landed on the
    // unanswered-slot counter.
    SX_CHECK(BlackwallDStorageGuestUnansweredSlotCalls(kQueueInterface, kQueueEnqueueSetEvent) == 0);
    SX_CHECK(BlackwallDStorageGuestUnansweredSlotCalls(kQueueInterface, kQueueQuery1) == 0);
    SX_CHECK(VCall<int32_t>(queue, 14) == kNotImpl);
    SX_CHECK(BlackwallDStorageGuestUnansweredSlotCalls(kQueueInterface, 14) == 1);
    SX_CHECK(VCall<int32_t>(queue, 15) == kNotImpl);
    SX_CHECK(BlackwallDStorageGuestUnansweredSlotCalls(kQueueInterface, 15) == 1);

    // The scheduler's policy on its own: a priority is a weight, and the
    // weighted round robin serves the queues that have work in that proportion.
    {
        using blackwall::io::PriorityWeight;
        using blackwall::io::WeightedRoundRobin;
        SX_CHECK(PriorityWeight(-1) == 1);
        SX_CHECK(PriorityWeight(0) == 2);
        SX_CHECK(PriorityWeight(1) == 4);
        SX_CHECK(PriorityWeight(2) == 8);
        // A priority outside the SDK's range is held to the nearest end of it.
        SX_CHECK(PriorityWeight(-5) == 1 && PriorityWeight(9) == 8);

        WeightedRoundRobin rr;
        const int normal = rr.Add(0), realtime = rr.Add(2), low = rr.Add(-1);
        SX_CHECK(normal == 0 && realtime == 1 && low == 2);
        SX_CHECK(rr.Weight(normal) == 2 && rr.Weight(realtime) == 8 && rr.Weight(low) == 1);
        std::vector<uint8_t> ready(3, 1);
        uint32_t served[3] = {0, 0, 0};
        for (int i = 0; i < 22; ++i) {  // two whole rounds of the eleven weights
            const int pick = rr.Next(ready);
            SX_CHECK(pick >= 0 && pick < 3);
            ++served[pick];
        }
        SX_CHECK(served[normal] == 4 && served[realtime] == 16 && served[low] == 2);
        // A queue with nothing waiting is not served, and its credit restarts.
        ready[realtime] = 0;
        served[0] = served[1] = served[2] = 0;
        for (int i = 0; i < 3; ++i) {
            const int pick = rr.Next(ready);
            SX_CHECK(pick >= 0 && pick != realtime);
            ++served[pick];
        }
        SX_CHECK(served[normal] == 2 && served[low] == 1);
        for (uint8_t& flag : ready) flag = 0;
        SX_CHECK(rr.Next(ready) == -1);
        ready[low] = 1;
        rr.Remove(normal);
        SX_CHECK(!rr.Has(normal) && rr.Weight(normal) == 0);
        for (int i = 0; i < 3; ++i) SX_CHECK(rr.Next(ready) == low);
        SX_CHECK(rr.SetPriority(low, 2) && rr.Weight(low) == 8 && rr.Priority(low) == 2);
    }

    // The shim runs on that scheduler: two queues carry the same backlog, and the
    // realtime one is served eight times as often. The snapshot is taken while
    // both queues still have work, so the check measures the weights rather than
    // how fast the low queue drains once the realtime one is finished. The
    // realtime backlog reads the whole test file per request, which keeps that
    // window open long enough to be sampled on a fast machine: with sixteen-byte
    // requests the whole phase can end inside one timer tick.
    {
        constexpr uint32_t kLiveBacklog = 2048;
        QueueDesc low_desc = desc;
        low_desc.priority = -1;
        low_desc.capacity = 0x2000;
        low_desc.name = "low priority queue";
        void* low_queue = nullptr;
        SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &low_desc, &kAnyIid, &low_queue) == 0 &&
                 low_queue != nullptr);
        QueueDesc rt_desc = desc;
        rt_desc.priority = 2;
        rt_desc.capacity = 0x2000;
        rt_desc.name = "realtime queue";
        void* rt_queue = nullptr;
        SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &rt_desc, &kAnyIid, &rt_queue) == 0 &&
                 rt_queue != nullptr);

        std::vector<uint8_t> low_backlog(kLiveBacklog * 16, 0);
        // Every realtime request reads the same region, and the engine runs one
        // request at a time under its single turn, so one destination is enough.
        std::vector<uint8_t> rt_block(kFileSize, 0);

        blackwall::io::QueueScheduleStats queues[8] = {};
        const blackwall::io::QueueScheduleStats* low_stats = nullptr;
        const blackwall::io::QueueScheduleStats* rt_stats = nullptr;
        const auto scan = [&queues, &low_stats, &rt_stats]() {
            low_stats = nullptr;
            rt_stats = nullptr;
            const int32_t count = BlackwallDStorageGuestQueueStats(queues, 8);
            for (int32_t i = 0; i < count && i < 8; ++i) {
                if (queues[i].priority == -1) low_stats = &queues[i];
                if (queues[i].priority == 2) rt_stats = &queues[i];
            }
        };

        bool observed = false;
        bool stats_lost = false;
        uint32_t passes = 0;
        uint64_t low_base = 0;
        uint64_t rt_base = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        // The snapshot races the drain: on a loaded or virtualized runner the
        // whole backlog can drain between two scheduler quanta, and one
        // enqueue-and-sample pass then never sees work in flight (CI saw
        // turns=2049 with depth=0 across a whole thirty-second window on code
        // that passes everywhere else). A pass is one lottery, so a pass that
        // ends with both queues drained and nothing observed is retried: a
        // fresh backlog goes in and the sample runs again until the deadline.
        // The weights are measured against the turns served since this pass's
        // submit, so a retry cannot inherit the earlier passes' counts.
        while (!observed && !stats_lost && std::chrono::steady_clock::now() < deadline) {
            ++passes;
            for (uint32_t i = 0; i < kLiveBacklog; ++i) {
                Request low = FileRead(file, static_cast<uint64_t>(i) * 16,
                                       low_backlog.data() + i * 16, 16);
                low.name = "low backlog";
                VCall<void>(low_queue, kEnqueueRequest, &low);
                Request rt = FileRead(file, 0, rt_block.data(), static_cast<uint32_t>(kFileSize));
                rt.name = "realtime backlog";
                VCall<void>(rt_queue, kEnqueueRequest, &rt);
            }
            if (passes == 1) {
                VCall<void>(low_queue, kEnqueueStatus, status, 0u);
                VCall<void>(rt_queue, kEnqueueStatus, status, 1u);
            }
            // The realtime queue is submitted first: the check must not credit it
            // a head start that hides a queue that was starved.
            VCall<void>(rt_queue, kSubmit);
            VCall<void>(low_queue, kSubmit);
            // The turn baseline is read after the submit, so only the service
            // this pass earned is measured against the weights.
            scan();
            if (!low_stats || !rt_stats) {
                stats_lost = true;
                break;
            }
            low_base = low_stats->turns;
            rt_base = rt_stats->turns;
            while (std::chrono::steady_clock::now() < deadline) {
                scan();
                if (!low_stats || !rt_stats) {
                    stats_lost = true;
                    break;
                }
                if (rt_stats->turns - rt_base >= 32 && rt_stats->depth > 0) {
                    observed = true;
                    break;
                }
                // Both queues drained: this pass's window closed unobserved, and
                // polling a finished drain cannot open it again. Re-arm.
                if (low_stats->depth == 0 && rt_stats->depth == 0) break;
                Sleep(0);
            }
        }
        if (!observed) {
            std::cerr << "[test_dstorage_guest] no live queue sample in " << passes
                      << " passes: rt turns="
                      << (rt_stats ? rt_stats->turns : 0) << " depth="
                      << (rt_stats ? rt_stats->depth : 0) << ", low turns="
                      << (low_stats ? low_stats->turns : 0) << " depth="
                      << (low_stats ? low_stats->depth : 0) << "\n";
        }
        SX_CHECK(observed && !stats_lost && low_stats != nullptr && rt_stats != nullptr);
        SX_CHECK(low_stats->weight == 1 && rt_stats->weight == 8);
        // At thirty-two realtime turns served in the observed pass the low queue
        // has had about four; four to one leaves room for a slow thread but not
        // for a queue that is served at the realtime queue's rate.
        SX_CHECK(rt_stats->turns - rt_base >= 4 * (low_stats->turns - low_base));
        SX_CHECK(low_stats->depth > 0);
        // A retried pass enqueues after the first pass's status entries, so the
        // status flags alone do not prove the last pass drained: wait for both
        // queues to empty before the destination buffers are read back. A depth
        // of zero is stored when the last entry is popped and before it runs, so
        // one quiet scan proves little; two, a millisecond apart, prove the
        // queue is empty and nothing of it is still executing.
        bool drained = false;
        uint32_t quiet_scans = 0;
        const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!drained && std::chrono::steady_clock::now() < drain_deadline) {
            scan();
            if (low_stats != nullptr && rt_stats != nullptr &&
                low_stats->depth == 0 && rt_stats->depth == 0) {
                if (++quiet_scans >= 2) drained = true;
            } else {
                quiet_scans = 0;
            }
            if (!drained) Sleep(1);
        }
        SX_CHECK(drained);
        SX_CHECK(WaitComplete(status, 1));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 1u) == 0);
        SX_CHECK(rt_block[0] == Pattern(0) &&
                 rt_block[kFileSize - 1] == Pattern(kFileSize - 1));
        SX_CHECK(WaitComplete(status, 0));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
        for (uint32_t i = 0; i < kLiveBacklog; ++i) {
            SX_CHECK(low_backlog[i * 16] == Pattern(i * 16));
        }
        SX_CHECK(VCall<uint32_t>(low_queue, kRelease) == 0);
        SX_CHECK(VCall<uint32_t>(rt_queue, kRelease) == 0);
    }

    // IDStorageFactoryX::OpenFile resolves a virtual drive path through the
    // runner's HLE path translation before calling the host.
    {
        const std::wstring virt_dir =
            std::wstring(dir) + L"bw-dstorage-virt-" + std::to_wstring(GetCurrentProcessId());
        SX_CHECK(CreateDirectoryW(virt_dir.c_str(), nullptr) != 0 ||
                 GetLastError() == ERROR_ALREADY_EXISTS);
        const std::wstring virt_path = virt_dir + L"\\asset.bin";
        std::vector<uint8_t> virt_bytes(4096);
        for (size_t i = 0; i < virt_bytes.size(); ++i) virt_bytes[i] = Pattern(i + 21);
        SX_CHECK(WriteWhole(virt_path, virt_bytes));
        blackwall::hle::MountDriveAt('Q', virt_dir);

        void* virt_file = nullptr;
        SX_CHECK(VCall<int32_t>(factory, kOpenFile, L"Q:\\asset.bin", &kAnyIid, &virt_file) == 0 &&
                 virt_file != nullptr);
        const HANDLE host_handle = VCall<HANDLE>(virt_file, kFileGetHandle);
        SX_CHECK(host_handle != nullptr && host_handle != INVALID_HANDLE_VALUE);
        LARGE_INTEGER size{};
        SX_CHECK(GetFileSizeEx(host_handle, &size) && size.QuadPart == static_cast<LONGLONG>(virt_bytes.size()));
        SX_CHECK(CloseHandle(host_handle));

        QueueDesc virt_desc = desc;
        virt_desc.name = "virtual drive queue";
        void* virt_queue = nullptr;
        SX_CHECK(VCall<int32_t>(factory, kCreateQueue, &virt_desc, &kAnyIid, &virt_queue) == 0 &&
                 virt_queue != nullptr);
        std::vector<uint8_t> virt_out(virt_bytes.size(), 0);
        Request rv = FileRead(virt_file, 0, virt_out.data(), static_cast<uint32_t>(virt_out.size()));
        VCall<void>(virt_queue, kEnqueueRequest, &rv);
        VCall<void>(virt_queue, kEnqueueStatus, status, 0u);
        VCall<void>(virt_queue, kSubmit);
        SX_CHECK(WaitComplete(status, 0));
        SX_CHECK(VCall<int32_t>(status, kGetHResult, 0u) == 0);
        SX_CHECK(virt_out == virt_bytes);
        SX_CHECK(VCall<uint32_t>(virt_queue, kRelease) == 0);
        SX_CHECK(VCall<uint32_t>(virt_file, kRelease) == 0);
        blackwall::hle::UnmountAll();
        SX_CHECK(DeleteFileW(virt_path.c_str()));
        SX_CHECK(RemoveDirectoryW(virt_dir.c_str()));
    }

    // A request still queued keeps its file alive; a closed file fails its reads.
    VCall<void>(file, kFileClose);
    VCall<void>(queue, kEnqueueRequest, &rd);
    VCall<void>(queue, kEnqueueStatus, status, 2u);
    SX_CHECK(VCall<uint32_t>(file, kRelease) == 1);
    VCall<void>(queue, kSubmit);
    SX_CHECK(WaitComplete(status, 2));
    SX_CHECK(VCall<int32_t>(status, kGetHResult, 2u) < 0);

    SX_CHECK(VCall<uint32_t>(mem_queue, kRelease) == 0);
    SX_CHECK(VCall<uint32_t>(queue, kRelease) == 0);
    SX_CHECK(VCall<uint32_t>(status, kRelease) == 0);
    VCall<uint32_t>(factory, kRelease);
    SX_CHECK(DeleteFileW(path));
    SX_CHECK(DeleteFileW(packed_path));
    // Now that no shim request is left to make, the cache's own directory is
    // named and its checks run.
    SX_CHECK(TestBcPackDecodeCache(cache_dir) == 0);
    for (const std::wstring& entry : CacheEntries(shim_cache_dir)) DeleteFileW(entry.c_str());
    RemoveDirectoryW(shim_cache_dir.c_str());
    for (const std::wstring& entry : CacheEntries(cache_dir)) DeleteFileW(entry.c_str());
    RemoveDirectoryW(cache_dir.c_str());

    std::cout << "[PASS] test_dstorage_guest (factory, file, queues, status array, slot names, zlib, "
                 "GDeflate, BCPack, decoded BCPack disk cache, priority scheduling, swizzle, physical "
                 "views, signals, cancel, close, error event, set event, query, query1, error record, "
                 "factory stats)\n";
    return 0;
}

#else

int main() {
    return blackwall::test::ReportSkip("test_dstorage_guest", "Windows only");
}

#endif
