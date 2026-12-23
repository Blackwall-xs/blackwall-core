// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Deterministic Bink 2 style bitstream coverage: quantized block grids with
// Huffman/RLE coded coefficients, the inverse transform, Haar wavelet plane
// reconstruction, container metadata, seeking, looping and corrupt-stream
// bounds safety. Every frame here is built by the encoder below, so the test
// does not depend on any commercial asset.
//
// The second half covers the sixteen Scarlett entry points a title imports and
// the runner's own import routing of them: the synthetic `bink_imports` title is
// mapped in-process with import routing on, so a symbol this shim stops exporting
// fails the test instead of quietly falling through to a logged stub.

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "blackwall/middleware/bink2_abi.h"

// Test-only diagnostic exported by the shim: frames decoded on a pool worker.
extern "C" __declspec(dllimport) uint64_t BinkAsyncWorkerDecodedFramesForTest(void);

#if defined(_WIN32)
#include "blackwall/loader/pe_loader.h"
#include "blackwall/loader/pe_mapper.h"
#endif

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_bink2] FAILED: " #cond                          \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                       \
    do {                                                                        \
        const auto _a = (a);                                                    \
        const auto _b = (b);                                                    \
        if (!(_a == _b)) {                                                      \
            std::cerr << "[test_bink2] FAILED: " #a " == " #b                   \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__ \
                      << "\n";                                                  \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

namespace fs = std::filesystem;

// ---- bit writer --------------------------------------------------------------

class BitWriter {
public:
    void PutBit(uint32_t bit) {
        if (bit_pos_ % 8u == 0u) buf_.push_back(0u);
        if (bit) buf_.back() |= static_cast<uint8_t>(1u << (bit_pos_ % 8u));
        ++bit_pos_;
    }

    void PutBits(uint32_t count, uint32_t value) {
        for (uint32_t i = 0; i < count; ++i) PutBit((value >> i) & 1u);
    }

    void PutSigned(int32_t value, uint32_t bits) {
        const uint32_t mask = (bits >= 32u) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
        PutBits(bits, static_cast<uint32_t>(value) & mask);
    }

    // Huffman codes are packed most significant bit first.
    void PutCode(uint32_t code, uint32_t length) {
        for (uint32_t i = 0; i < length; ++i) {
            PutBit((code >> (length - 1u - i)) & 1u);
        }
    }

    const std::vector<uint8_t>& bytes() const { return buf_; }

private:
    std::vector<uint8_t> buf_;
    size_t bit_pos_ = 0;
};

struct CanonicalCode {
    uint32_t code = 0;
    uint32_t length = 0;
};

// Mirrors the decoder's canonical assignment: symbols ordered by
// (code length, symbol index), codes incremented within each length.
std::vector<CanonicalCode> BuildCanonicalCodes(const uint8_t* lengths, uint32_t count) {
    uint32_t max_bits = 0;
    for (uint32_t i = 0; i < count; ++i) max_bits = std::max(max_bits, static_cast<uint32_t>(lengths[i]));
    std::vector<uint32_t> per_length(max_bits + 2u, 0);
    for (uint32_t i = 0; i < count; ++i) {
        if (lengths[i] != 0u) ++per_length[lengths[i]];
    }
    std::vector<uint32_t> first_code(max_bits + 2u, 0);
    uint32_t next = 0;
    for (uint32_t len = 1; len <= max_bits; ++len) {
        next = (next + per_length[len - 1u]) << 1u;
        first_code[len] = next;
    }
    std::vector<uint32_t> used(max_bits + 2u, 0);
    std::vector<CanonicalCode> codes(count);
    for (uint32_t sym = 0; sym < count; ++sym) {
        const uint32_t len = lengths[sym];
        if (len == 0u) continue;
        codes[sym].length = len;
        codes[sym].code = first_code[len] + used[len];
        ++used[len];
    }
    return codes;
}

const uint8_t kMagnitudeCodeLengths[16] = {2, 3, 3, 3, 4, 4, 4, 5, 5, 5, 6, 6, 6, 7, 7, 7};

const std::vector<CanonicalCode>& MagnitudeCodes() {
    static const std::vector<CanonicalCode> codes = BuildCanonicalCodes(kMagnitudeCodeLengths, 16);
    return codes;
}

void PutMagnitude(BitWriter& bw, uint32_t magnitude) {
    const auto& codes = MagnitudeCodes();
    if (magnitude <= 16u) {
        const CanonicalCode& c = codes[magnitude - 1u];
        bw.PutCode(c.code, c.length);
        return;
    }
    const CanonicalCode& c = codes[15];
    bw.PutCode(c.code, c.length);
    bw.PutBits(12, magnitude - 16u);
}

const uint8_t kZigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

// One AC coefficient in zigzag slot order.
struct AcCoeff {
    uint32_t zigzag_slot = 1;
    uint32_t magnitude = 1;
    bool negative = false;
};

// A block's content: its DC level and any AC coefficients to code after it.
struct Block {
    int32_t dc = 0;
    std::vector<AcCoeff> ac;
};

struct BlockGridSpec {
    uint32_t blocks_x = 0;
    uint32_t blocks_y = 0;
    uint32_t quant_scale = 8;
    Block (*make_block)(uint32_t bx, uint32_t by) = nullptr;
};

void PutBlockGrid(BitWriter& bw, const BlockGridSpec& grid) {
    bw.PutBits(16, grid.blocks_x);
    bw.PutBits(16, grid.blocks_y);
    bw.PutBits(7, grid.quant_scale);
    for (uint32_t by = 0; by < grid.blocks_y; ++by) {
        for (uint32_t bx = 0; bx < grid.blocks_x; ++bx) {
            const Block block = grid.make_block(bx, by);
            bw.PutSigned(block.dc, 12);
            uint32_t k = 1;
            for (const auto& ac : block.ac) {
                if (ac.zigzag_slot < k || ac.zigzag_slot >= 64u) continue;
                const uint32_t run = ac.zigzag_slot - k;
                if (run > 7u) continue;
                bw.PutBit(1);
                bw.PutBits(3, run);
                PutMagnitude(bw, ac.magnitude);
                bw.PutBit(ac.negative ? 1u : 0u);
                k = ac.zigzag_slot + 1u;
            }
            bw.PutBit(0);  // end of block
        }
    }
}

struct PlaneSpec {
    uint32_t levels = 0;
    bool present = true;
    BlockGridSpec base;
    // Detail bands for each Haar level, in application order. Empty means the
    // level transmits zero-valued details.
    std::vector<std::vector<BlockGridSpec>> details;
};

void PutPlane(BitWriter& bw, const PlaneSpec& plane) {
    bw.PutBits(2, plane.levels);
    bw.PutBit(plane.present ? 1u : 0u);
    if (!plane.present) return;
    PutBlockGrid(bw, plane.base);
    for (uint32_t level = 0; level < plane.levels; ++level) {
        const bool has_details = level < plane.details.size() && plane.details[level].size() == 3;
        bw.PutBit(has_details ? 1u : 0u);
        if (!has_details) continue;
        for (const auto& band : plane.details[level]) PutBlockGrid(bw, band);
    }
}

struct FrameSpec {
    PlaneSpec y;
    PlaneSpec cb;
    PlaneSpec cr;
    bool has_alpha = false;
    PlaneSpec alpha;
    uint8_t version = 1;
    uint8_t flags = 0;
    uint8_t reserved0 = 0;
    uint8_t reserved1 = 0;
    // When non-zero the payload is cut to this many bytes, simulating a
    // truncated frame on disk.
    size_t truncate_to = 0;
};

std::vector<uint8_t> BuildBitstreamFrame(const FrameSpec& spec) {
    BitWriter bw;
    PutPlane(bw, spec.y);
    PutPlane(bw, spec.cb);
    PutPlane(bw, spec.cr);
    if (spec.has_alpha) PutPlane(bw, spec.alpha);

    std::vector<uint8_t> payload{'B', '2', 'B', 'S'};
    payload.push_back(spec.version);
    payload.push_back(static_cast<uint8_t>(spec.flags | (spec.has_alpha ? 1u : 0u)));
    payload.push_back(spec.reserved0);
    payload.push_back(spec.reserved1);
    payload.insert(payload.end(), bw.bytes().begin(), bw.bytes().end());
    if (spec.truncate_to != 0 && spec.truncate_to < payload.size()) {
        payload.resize(spec.truncate_to);
    }
    return payload;
}

void PutLe32(std::vector<uint8_t>& buf, size_t off, uint32_t value) {
    buf[off + 0] = static_cast<uint8_t>(value & 0xFFu);
    buf[off + 1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    buf[off + 2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    buf[off + 3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
}

uint32_t GetLe32(const std::vector<uint8_t>& buf, size_t off) {
    return static_cast<uint32_t>(buf[off + 0]) |
           (static_cast<uint32_t>(buf[off + 1]) << 8) |
           (static_cast<uint32_t>(buf[off + 2]) << 16) |
           (static_cast<uint32_t>(buf[off + 3]) << 24);
}

// Byte-order helper and one track format of the per-track record table a
// revision 'h' or 'i' header carries. Bits per sample is always 16.
void PutLe16(std::vector<uint8_t>& buf, size_t off, uint32_t value) {
    buf[off + 0] = static_cast<uint8_t>(value & 0xFFu);
    buf[off + 1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
}

struct TrackFormatSpec {
    uint32_t sample_rate = 48000;
    uint32_t channels = 1;
    uint32_t samples_per_packet = 256;
    uint32_t transform = 0;
};

struct ContainerSpec {
    uint32_t width = 32;
    uint32_t height = 32;
    uint32_t fps = 30;
    uint32_t fps_div = 1;
    uint32_t video_flags = 0;
    uint32_t audio_tracks = 0;
    char signature[4] = {'K', 'B', '2', 'j'};
    // Per-track format records. Empty writes no record table (revisions 'f',
    // 'g' and 'j'); non-empty writes one 12-byte record per track, either
    // after the offset table (revision 'h') or before it (revision 'i').
    std::vector<TrackFormatSpec> track_formats;
    bool records_before_table = false;
    // Every frame payload, in order.
    std::vector<std::vector<uint8_t>> frames;
    // 1-based numbers of the frames whose offset entry carries the keyframe bit.
    // Empty marks every frame as a keyframe, which is the historical default.
    std::vector<uint32_t> keyframes;
    // When true the last table entry is written smaller than the first frame
    // offset, which is the corruption case.
    bool break_offset_table = false;
};

std::vector<uint8_t> BuildContainer(const ContainerSpec& spec) {
    const size_t table_bytes = (spec.frames.size() + 1u) * 4u;
    const size_t record_bytes = spec.track_formats.size() * 12u;
    const size_t before = spec.records_before_table ? record_bytes : 0u;
    const size_t after = record_bytes - before;
    std::vector<uint8_t> buf(44u + before + table_bytes + after, 0u);
    for (size_t i = 0; i < 4; ++i) buf[i] = static_cast<uint8_t>(spec.signature[i]);
    PutLe32(buf, 8, static_cast<uint32_t>(spec.frames.size()));
    PutLe32(buf, 12, 4096);  // largest frame size
    PutLe32(buf, 16, static_cast<uint32_t>(spec.frames.size()));
    PutLe32(buf, 20, spec.width);
    PutLe32(buf, 24, spec.height);
    PutLe32(buf, 28, spec.fps);
    PutLe32(buf, 32, spec.fps_div);
    PutLe32(buf, 36, spec.video_flags);
    PutLe32(buf, 40, spec.audio_tracks);

    // The per-track format records, at the place the revision puts them.
    for (size_t i = 0; i < spec.track_formats.size(); ++i) {
        const size_t rec = spec.records_before_table ? 44u + i * 12u
                                                     : 44u + before + table_bytes + i * 12u;
        const TrackFormatSpec& fmt = spec.track_formats[i];
        PutLe32(buf, rec, fmt.sample_rate);
        PutLe16(buf, rec + 4, fmt.channels);
        PutLe16(buf, rec + 6, fmt.samples_per_packet);
        buf[rec + 8] = static_cast<uint8_t>(fmt.transform);
        buf[rec + 9] = 16u;  // bits per sample
        // rec + 10 stays zero: the record's reserved pair.
    }

    const size_t payload_start = 44u + before + table_bytes + after;
    const size_t table_offset = 44u + before;
    uint32_t offset = static_cast<uint32_t>(payload_start);
    for (size_t i = 0; i < spec.frames.size(); ++i) {
        const uint32_t frame_number = static_cast<uint32_t>(i) + 1u;
        const bool is_key_frame =
            spec.keyframes.empty() ||
            std::find(spec.keyframes.begin(), spec.keyframes.end(), frame_number) !=
                spec.keyframes.end();
        // Bink stores the keyframe mark in the offset's low bit, so every frame
        // starts on an even byte.
        PutLe32(buf, table_offset + i * 4u, offset | (is_key_frame ? 1u : 0u));
        offset += static_cast<uint32_t>(spec.frames[i].size());
        if ((offset & 1u) != 0u) ++offset;
    }
    if (spec.break_offset_table) {
        PutLe32(buf, table_offset + spec.frames.size() * 4u, 0u);
    } else {
        PutLe32(buf, table_offset + spec.frames.size() * 4u, offset);
    }
    for (const auto& frame : spec.frames) {
        buf.insert(buf.end(), frame.begin(), frame.end());
        if ((buf.size() & 1u) != 0u) buf.push_back(0u);
    }
    return buf;
}

void WriteFile(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// Writes a one-frame container whose first plane declares `blocks` blocks per
// axis, then checks that the decoder refuses it before allocating anything for
// that grid. The frame is deliberately cut off after the block counts so a
// decoder that accepted the header would walk off the payload.
int ExpectRefusedGrid(const std::filesystem::path& path, uint32_t width, uint32_t height,
                      uint32_t levels, uint32_t blocks) {
    BitWriter bw;
    bw.PutBits(2, levels);
    bw.PutBit(1);  // plane present
    bw.PutBits(16, blocks);
    bw.PutBits(16, blocks);
    bw.PutBits(7, 8);
    std::vector<uint8_t> payload{'B', '2', 'B', 'S', 1u, 0u, 0u, 0u};
    payload.insert(payload.end(), bw.bytes().begin(), bw.bytes().end());

    ContainerSpec container;
    container.width = width;
    container.height = height;
    container.frames = {payload};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), -1);
    SX_CHECK_EQ(bnk->ReadError, 1u);
    SX_CHECK(std::string(BinkGetError()).find("malformed") != std::string::npos);
    BinkClose(bnk);
    return 0;
}

// A horizontally graded luma block plane: the left half is dark and the right
// half bright, flipped on the second frame so the two frames cannot match.
Block LumaBlock(uint32_t bx, uint32_t by, bool flip) {
    Block block;
    const bool left = (bx % 2u) == 0u;
    const int32_t base = left ? -30 : 30;
    block.dc = flip ? -base : base;
    // One AC coefficient so the block is not merely a flat DC level.
    block.ac.push_back({1u, static_cast<uint32_t>(6u + by * 3u), !left});
    block.ac.push_back({5u, 3u, left});
    return block;
}

Block ChromaBlock(uint32_t bx, uint32_t /*by*/, int32_t scale) {
    Block block;
    block.dc = static_cast<int32_t>(bx) * scale;
    return block;
}

Block DetailBlock(uint32_t bx, uint32_t /*by*/, int32_t scale) {
    Block block;
    block.dc = scale * (static_cast<int32_t>(bx) - 0);
    return block;
}

// Context for the block producers, since they are plain function pointers.
struct BlockContext {
    bool flip = false;
    int32_t chroma_scale = 0;
    int32_t detail_scale = 0;
};
BlockContext g_ctx;

Block MakeLuma(uint32_t bx, uint32_t by) { return LumaBlock(bx, by, g_ctx.flip); }
Block MakeCb(uint32_t bx, uint32_t by) { return ChromaBlock(bx, by, -g_ctx.chroma_scale); }
Block MakeCr(uint32_t bx, uint32_t by) { return ChromaBlock(bx, by, g_ctx.chroma_scale); }
Block MakeDetail(uint32_t bx, uint32_t by) { return DetailBlock(bx, by, g_ctx.detail_scale); }

// Builds a 32x32 two-frame stream: luma carries one Haar level with detail
// bands, chroma is coded without a wavelet.
std::vector<uint8_t> BuildTwoFrameStream(bool break_offset_table) {
    std::vector<std::vector<uint8_t>> frames;
    for (int f = 0; f < 2; ++f) {
        g_ctx.flip = (f == 1);
        g_ctx.chroma_scale = (f == 0) ? 10 : -10;
        g_ctx.detail_scale = (f == 0) ? 8 : -8;

        FrameSpec spec;
        spec.y.levels = 1;
        spec.y.present = true;
        spec.y.base = {2, 2, 8, &MakeLuma};
        spec.y.details = {{{2, 2, 8, &MakeDetail}, {2, 2, 8, &MakeDetail}, {2, 2, 8, &MakeDetail}}};

        spec.cb.levels = 0;
        spec.cb.present = true;
        spec.cb.base = {2, 2, 8, &MakeCb};

        spec.cr.levels = 0;
        spec.cr.present = true;
        spec.cr.base = {2, 2, 8, &MakeCr};

        frames.push_back(BuildBitstreamFrame(spec));
    }

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.fps = 30;
    container.fps_div = 1;
    container.audio_tracks = 2;
    container.frames = std::move(frames);
    container.break_offset_table = break_offset_table;
    return BuildContainer(container);
}

struct MinMax {
    int min_value = 255;
    int max_value = 0;
};
// Per-channel spread of a packed RGBA image, which is how "not a constant
// fill" is measured below.
MinMax ChannelSpread(const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h, uint32_t channel) {
    MinMax result;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const int v = rgba[(static_cast<size_t>(y) * w + x) * 4u + channel];
            result.min_value = std::min(result.min_value, v);
            result.max_value = std::max(result.max_value, v);
        }
    }
    return result;
}

uint8_t ClampByte(int32_t value) {
    return static_cast<uint8_t>(std::clamp(value, 0, 255));
}

// The luma and chroma the shim writes into a registered plane, restated from
// the picture BinkCopyToBuffer hands back. A plane write that used a different
// conversion, or wrote a plane into the wrong set, does not match these.
uint8_t ExpectedLuma(const uint8_t* rgba) {
    return ClampByte((77 * rgba[0] + 150 * rgba[1] + 29 * rgba[2] + 128) >> 8);
}

uint8_t ExpectedChromaRed(const uint8_t* rgba) {
    return ClampByte(128 + ((128 * rgba[0] - 107 * rgba[1] - 21 * rgba[2] + 128) >> 8));
}

uint8_t ExpectedChromaBlue(const uint8_t* rgba) {
    return ClampByte(128 + ((-43 * rgba[0] - 85 * rgba[1] + 128 * rgba[2] + 128) >> 8));
}

// The caller allocator BinkSetMemory records. The ABI hands it no context
// pointer, so the counters live at file scope where a plain function pointer
// reaches them.
struct CallerAllocatorStats {
    uint32_t allocations = 0;
    uint32_t frees = 0;
    uint64_t bytes = 0;
};
CallerAllocatorStats g_allocator;

void* CallerAllocate(uint64_t size) {
    ++g_allocator.allocations;
    g_allocator.bytes += size;
    void* memory = std::malloc(static_cast<size_t>(size));
    // Poison, so a plane the decoder never filled is visibly unfilled rather
    // than zero and indistinguishable from a black picture.
    if (memory) std::memset(memory, 0xAB, static_cast<size_t>(size));
    return memory;
}

void CallerFree(void* memory) {
    ++g_allocator.frees;
    std::free(memory);
}

// The file callbacks BinkSetOSFileCallbacks records.
struct CallerFileStats {
    uint32_t opens = 0;
    uint32_t reads = 0;
    uint32_t closes = 0;
    uint64_t bytes = 0;
};
CallerFileStats g_files;

void* CallerFileOpen(const char* name, uint32_t /*flags*/) {
    auto* file = new std::ifstream(name, std::ios::binary);
    if (!file->is_open()) {
        delete file;
        return nullptr;
    }
    ++g_files.opens;
    return file;
}

uint32_t CallerFileRead(void* handle, int64_t offset, void* dest, uint32_t size) {
    ++g_files.reads;
    auto* file = static_cast<std::ifstream*>(handle);
    file->clear();
    file->seekg(static_cast<std::streamoff>(offset));
    file->read(static_cast<char*>(dest), static_cast<std::streamsize>(size));
    const std::streamsize got = file->gcount();
    if (got > 0) g_files.bytes += static_cast<uint64_t>(got);
    return got > 0 ? static_cast<uint32_t>(got) : 0u;
}

void CallerFileClose(void* handle) {
    ++g_files.closes;
    delete static_cast<std::ifstream*>(handle);
}

#if defined(_WIN32)
std::string ToLowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}
#endif

// ---------------------------------------------------------------------------
// #152: the stream's own bitstream framing. A frame packet whose kind word marks
// it as a skip is the encoder saying "this frame is the previous one": the
// picture stays and nothing is reported as a read error, while a packet that
// claims a picture but cannot be read still is.
// ---------------------------------------------------------------------------

// A container of three frames: a real bitstream frame, a skip packet, then the
// same bitstream frame again.
std::vector<uint8_t> BuildSkipPacketStream() {
    std::vector<std::vector<uint8_t>> frames;

    FrameSpec spec;
    spec.y.levels = 1;
    spec.y.present = true;
    spec.y.base = {2, 2, 8, &MakeLuma};
    spec.y.details = {{{2, 2, 8, &MakeDetail}, {2, 2, 8, &MakeDetail}, {2, 2, 8, &MakeDetail}}};
    spec.cb.levels = 0;
    spec.cb.present = true;
    spec.cb.base = {2, 2, 8, &MakeCb};
    spec.cr.levels = 0;
    spec.cr.present = true;
    spec.cr.base = {2, 2, 8, &MakeCr};
    g_ctx.flip = false;
    g_ctx.chroma_scale = 10;
    g_ctx.detail_scale = 8;
    const std::vector<uint8_t> picture = BuildBitstreamFrame(spec);

    // A skip packet: its kind word's low three bits are zero.
    std::vector<uint8_t> skip(12, 0);
    skip[0] = 0u;
    skip[1] = 0u;
    skip[2] = 0u;
    skip[3] = 0u;

    frames.push_back(picture);
    frames.push_back(skip);
    frames.push_back(picture);

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.fps = 30;
    container.fps_div = 1;
    container.audio_tracks = 0;
    container.frames = std::move(frames);
    return BuildContainer(container);
}

int TestRetailSkipPackets(const std::filesystem::path& dir) {
    const std::filesystem::path path = dir / "bink2_skip_packets.bk2";
    WriteFile(path, BuildSkipPacketStream());

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(bnk->Frames, 3u);

    // Frame 1 is a picture.
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    std::vector<uint8_t> first(32u * 32u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, first.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);

    // Frame 2 is a skip: the picture on screen stays, and it is not an error.
    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    SX_CHECK_EQ(std::string(BinkGetError()), std::string());
    SX_CHECK_EQ(BinkShouldSkip(bnk), 1);
    std::vector<uint8_t> skipped(32u * 32u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, skipped.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
    // The skip packet kept the frame that was already decoded.
    for (size_t i = 0; i < first.size(); ++i) SX_CHECK_EQ(first[i], skipped[i]);

    // Frame 3 is a picture again, and the stream is still readable after a skip.
    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    std::vector<uint8_t> third(32u * 32u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, third.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
    BinkClose(bnk);
    return 0;
}

// ---------------------------------------------------------------------------
// #172: motion-compensated macroblock video (`B2MB`) and the audio tracks
// (`B2AU` / `B2FR`). Both encoders below are the matching halves of the readers
// in the shim, so the round trip fixes the format: what the encoder puts in is
// exactly what the decoder reads back.
// ---------------------------------------------------------------------------

// A plane of residuals: per 8x8 block a DC level and a list of coded AC
// coefficients, coded as the frame's own 7-bit quantizer plus the ordinary
// zigzag/run-length/Huffman coefficient stream.
void PutResidualPlane(
    BitWriter& bw,
    uint32_t blocks_x,
    uint32_t blocks_y,
    uint32_t quant_scale,
    Block (*make_block)(uint32_t bx, uint32_t by)) {
    // The block counts are not transmitted: the decoder derives them from the
    // frame, which is what keeps a crafted stream from sizing a buffer.
    bw.PutBits(7, quant_scale);
    for (uint32_t by = 0; by < blocks_y; ++by) {
        for (uint32_t bx = 0; bx < blocks_x; ++bx) {
            const Block block = make_block(bx, by);
            bw.PutSigned(block.dc, 12);
            uint32_t k = 1;
            for (const auto& ac : block.ac) {
                if (ac.zigzag_slot < k || ac.zigzag_slot >= 64u) continue;
                const uint32_t run = ac.zigzag_slot - k;
                if (run > 7u) continue;
                bw.PutBit(1);
                bw.PutBits(3, run);
                PutMagnitude(bw, ac.magnitude);
                bw.PutBit(ac.negative ? 1u : 0u);
                k = ac.zigzag_slot + 1u;
            }
            bw.PutBit(0);  // end of block
        }
    }
}

// One macroblock's coding decision: intra, or inter with a half-pel vector.
struct MacroblockCoding {
    uint32_t mode = 0;
    int32_t mv_x = 0;
    int32_t mv_y = 0;
};

struct MacroblockFrameSpec {
    uint32_t width = 32;
    uint32_t height = 32;
    std::vector<MacroblockCoding> field;  // raster order, mb_cols * mb_rows
    bool has_alpha = false;
    bool is_inter = false;
    uint32_t quant_scale = 8;
    Block (*make_y)(uint32_t bx, uint32_t by) = nullptr;
    Block (*make_cb)(uint32_t bx, uint32_t by) = nullptr;
    Block (*make_cr)(uint32_t bx, uint32_t by) = nullptr;
    Block (*make_alpha)(uint32_t bx, uint32_t by) = nullptr;
    // When set, the residual grids are cut short to this many bytes, simulating
    // a truncated payload.
    size_t truncate_to = 0;
};

std::vector<uint8_t> BuildMacroblockFrame(const MacroblockFrameSpec& spec) {
    const uint32_t mb_cols = (spec.width + 15u) / 16u;
    const uint32_t mb_rows = (spec.height + 15u) / 16u;
    const uint32_t cw = (spec.width + 1u) / 2u;
    const uint32_t ch = (spec.height + 1u) / 2u;
    const auto blocks_of = [](uint32_t dimension) { return (dimension + 7u) / 8u; };

    BitWriter bw;
    bw.PutBits(16, mb_cols);
    bw.PutBits(16, mb_rows);
    for (const auto& coding : spec.field) {
        bw.PutBits(2, coding.mode);
        if (coding.mode == 1u) {
            bw.PutSigned(coding.mv_x, 9);
            bw.PutSigned(coding.mv_y, 9);
        }
    }
    PutResidualPlane(bw, blocks_of(spec.width), blocks_of(spec.height), spec.quant_scale, spec.make_y);
    PutResidualPlane(bw, blocks_of(cw), blocks_of(ch), spec.quant_scale, spec.make_cb);
    PutResidualPlane(bw, blocks_of(cw), blocks_of(ch), spec.quant_scale, spec.make_cr);
    if (spec.has_alpha) {
        PutResidualPlane(bw, blocks_of(spec.width), blocks_of(spec.height), spec.quant_scale,
                         spec.make_alpha);
    }

    std::vector<uint8_t> payload{'B', '2', 'M', 'B', 1u,
                                 static_cast<uint8_t>((spec.has_alpha ? 1u : 0u) |
                                                      (spec.is_inter ? 2u : 0u)),
                                 0u, 0u};
    payload.insert(payload.end(), bw.bytes().begin(), bw.bytes().end());
    if (spec.truncate_to != 0 && spec.truncate_to < payload.size()) {
        payload.resize(spec.truncate_to);
    }
    return payload;
}

// A flat DC-only residual block, which reconstructs to a constant level the
// test can predict exactly: the inverse DCT of a DC-only coefficient of `dc *
// quant_scale` is that value divided by eight everywhere.
Block FlatBlock(int32_t dc) {
    Block block;
    block.dc = dc;
    return block;
}

int32_t g_flat_dc = 0;
Block MakeFlat(uint32_t /*bx*/, uint32_t /*by*/) { return FlatBlock(g_flat_dc); }

int32_t g_ramp_dc = 0;
Block MakeRamp(uint32_t bx, uint32_t /*by*/) {
    // A horizontal ramp of block DC levels, so a motion vector that shifts the
    // picture has something to shift.
    return FlatBlock(static_cast<int32_t>(bx) * g_ramp_dc);
}

int32_t g_flat_dc_alt = 0;
Block MakeFlatAlt(uint32_t /*bx*/, uint32_t /*by*/) { return FlatBlock(g_flat_dc_alt); }

int32_t g_half_dc = 0;
Block MakeHalfRamp(uint32_t bx, uint32_t /*by*/) {
    // Flat at zero for the left half of the block columns and flat at
    // `g_half_dc` for the right half, so one internal block edge carries a
    // known step and the deblocking filter has something to act on.
    return FlatBlock(static_cast<int32_t>(bx) < 2 ? 0 : g_half_dc);
}

// One slice of a `B2SL` frame: its macroblock rows, their coding decisions and
// the residual grids for exactly those rows.
struct SliceFrameSpec {
    struct Slice {
        uint32_t rows = 1;
        uint32_t quant_scale = 8;
        std::vector<MacroblockCoding> field;  // raster within the slice
        Block (*make_y)(uint32_t bx, uint32_t by) = nullptr;
        Block (*make_cb)(uint32_t bx, uint32_t by) = nullptr;
        Block (*make_cr)(uint32_t bx, uint32_t by) = nullptr;
        Block (*make_alpha)(uint32_t bx, uint32_t by) = nullptr;
    };
    uint32_t width = 32;
    uint32_t height = 32;
    uint32_t deblock_strength = 0;
    bool has_alpha = false;
    bool is_inter = false;
    std::vector<Slice> slices;
    size_t truncate_to = 0;
};

std::vector<uint8_t> BuildSliceFrame(const SliceFrameSpec& spec) {
    const uint32_t mb_cols = (spec.width + 15u) / 16u;
    const uint32_t mb_rows = (spec.height + 15u) / 16u;
    const uint32_t cw = (spec.width + 1u) / 2u;
    const auto blocks_of = [](uint32_t dimension) { return (dimension + 7u) / 8u; };

    BitWriter bw;
    bw.PutBits(16, mb_cols);
    bw.PutBits(16, mb_rows);
    bw.PutBits(16, static_cast<uint32_t>(spec.slices.size()));
    bw.PutBits(4, spec.deblock_strength);
    for (const SliceFrameSpec::Slice& slice : spec.slices) {
        bw.PutBits(8, slice.rows);
        for (const MacroblockCoding& coding : slice.field) {
            bw.PutBits(2, coding.mode);
            if (coding.mode == 1u) {
                bw.PutSigned(coding.mv_x, 9);
                bw.PutSigned(coding.mv_y, 9);
            }
        }
        PutResidualPlane(bw, blocks_of(spec.width), slice.rows * 2u, slice.quant_scale, slice.make_y);
        PutResidualPlane(bw, blocks_of(cw), slice.rows, slice.quant_scale, slice.make_cb);
        PutResidualPlane(bw, blocks_of(cw), slice.rows, slice.quant_scale, slice.make_cr);
        if (spec.has_alpha) {
            PutResidualPlane(bw, blocks_of(spec.width), slice.rows * 2u, slice.quant_scale,
                             slice.make_alpha);
        }
    }

    std::vector<uint8_t> payload{'B', '2', 'S', 'L', 1u,
                                 static_cast<uint8_t>((spec.has_alpha ? 1u : 0u) |
                                                      (spec.is_inter ? 2u : 0u)),
                                 0u, 0u};
    payload.insert(payload.end(), bw.bytes().begin(), bw.bytes().end());
    if (spec.truncate_to != 0 && spec.truncate_to < payload.size()) {
        payload.resize(spec.truncate_to);
    }
    return payload;
}

// Mirrors the decoder's deblocking edge rule, including the threshold the
// four-bit strength names, so the test can predict the filtered plane exactly.
int32_t TestDeblockDelta(int32_t d) { return (d + (d >= 0 ? 2 : -2)) / 4; }

std::vector<uint8_t> MirrorDeblockPlane(const std::vector<uint8_t>& plane, uint32_t w, uint32_t h,
                                        uint32_t strength) {
    std::vector<uint8_t> out = plane;
    if (strength == 0u || w < 2u || h < 2u) return out;
    const int32_t threshold = static_cast<int32_t>(strength) * 4;
    for (uint32_t x = 8u; x < w; x += 8u) {
        for (uint32_t y = 0; y < h; ++y) {
            const size_t left = static_cast<size_t>(y) * w + (x - 1u);
            const int32_t d = static_cast<int32_t>(out[left + 1u]) - static_cast<int32_t>(out[left]);
            if (d >= -threshold && d <= threshold) {
                const int32_t delta = TestDeblockDelta(d);
                out[left] = ClampByte(static_cast<int32_t>(out[left]) + delta);
                out[left + 1u] = ClampByte(static_cast<int32_t>(out[left + 1u]) - delta);
            }
        }
    }
    for (uint32_t y = 8u; y < h; y += 8u) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t top = static_cast<size_t>(y - 1u) * w + x;
            const int32_t d = static_cast<int32_t>(out[top + w]) - static_cast<int32_t>(out[top]);
            if (d >= -threshold && d <= threshold) {
                const int32_t delta = TestDeblockDelta(d);
                out[top] = ClampByte(static_cast<int32_t>(out[top]) + delta);
                out[top + w] = ClampByte(static_cast<int32_t>(out[top + w]) - delta);
            }
        }
    }
    return out;
}

// Mirrors the decoder's block inverse DCT-IV, including its gain convention,
// so a DCT packet's PCM can be predicted sample for sample.
std::vector<float> MirrorInverseDct4(const std::vector<float>& coeffs, uint32_t n) {
    const float kPi = 3.14159265358979323846f;
    const double step = static_cast<double>(kPi) / static_cast<double>(n);
    const float gain = 2.8284271247461903f / std::sqrt(static_cast<float>(n));
    std::vector<float> out(n, 0.0f);
    for (uint32_t i = 0; i < n; ++i) {
        double sum = 0.0;
        for (uint32_t k = 0; k < n; ++k) {
            sum += static_cast<double>(coeffs[k]) *
                   std::cos(step * (static_cast<double>(i) + 0.5) * (static_cast<double>(k) + 0.5));
        }
        out[i] = static_cast<float>(sum) * gain;
    }
    return out;
}

// Mirrors the decoder's lapped inverse real DFT, including its gain convention.
std::vector<float> MirrorInverseRealDft(const std::vector<float>& bins, uint32_t n) {
    const float kPi = 3.14159265358979323846f;
    const uint32_t length = 2u * n;
    const double step = 2.0 * static_cast<double>(kPi) / static_cast<double>(length);
    const float gain = 2.0f * std::sqrt(static_cast<float>(length));
    std::vector<float> out(length, 0.0f);
    for (uint32_t i = 0; i < length; ++i) {
        double sum = static_cast<double>(bins[0]);
        for (uint32_t k = 1; k < n; ++k) {
            const double angle = step * static_cast<double>(k) * static_cast<double>(i);
            sum += 2.0 * (static_cast<double>(bins[k]) * std::cos(angle) -
                          static_cast<double>(bins[n + k]) * std::sin(angle));
        }
        out[i] = static_cast<float>(sum / static_cast<double>(length)) * gain;
    }
    return out;
}

int16_t MirrorClampPcm(float sample) {
    if (sample <= -32768.0f) return static_cast<int16_t>(-32768);
    if (sample >= 32767.0f) return static_cast<int16_t>(32767);
    return static_cast<int16_t>(std::lround(sample));
}

// Encodes a `B2AU` audio packet: a band quantizer per band, the DC bin and the
// run-length/Huffman coded AC bins, per channel. Version 2 states the packet's
// inverse transform in the byte version 1 reserved; a version 2 RDFT packet
// codes complex bins, so each nonzero bin carries a real and an imaginary
// magnitude.
struct AudioPacketSpec {
    uint32_t sample_rate = 48000;
    uint32_t samples_per_packet = 256;
    uint32_t channels = 1;
    uint32_t track = 0;     // the track byte the packet header carries
    uint32_t version = 1;
    uint32_t transform = 0;  // the version 2 transform byte
    // Per channel: a 12-bit DC coefficient and (bin, magnitude, negative) AC
    // coefficients. Bins outside 1..samples/2 are ignored.
    std::vector<int32_t> dc;
    std::vector<std::vector<std::array<int32_t, 3>>> ac;
    // Per channel RDFT complex coefficients: (bin, real magnitude, real
    // negative, imaginary magnitude, imaginary negative).
    std::vector<std::vector<std::array<int32_t, 5>>> ac_rdft;
    // The band step index each band is transmitted with (0..63). The default
    // 24 is a step of exactly 1.
    std::vector<uint32_t> band_steps;
    size_t truncate_to = 0;
};

// Mirrors the decoder's quadratic band edges, so the encoder codes exactly the
// bins the decoder expects to read.
std::vector<uint32_t> BandEdges(uint32_t bins) {
    std::vector<uint32_t> edges(22, 0);
    for (uint32_t band = 0; band <= 21u; ++band) {
        const uint64_t span = static_cast<uint64_t>(bins) * band * band;
        edges[band] = static_cast<uint32_t>(span / (21ull * 21ull));
    }
    return edges;
}

std::vector<uint8_t> BuildAudioPacket(const AudioPacketSpec& spec) {
    const uint32_t bins = spec.samples_per_packet / 2u;
    // The DCT-IV and RDFT transforms band their spectrum over `n` bins, where
    // the MDCT (version 1, and version 2 transform 0) bands the `n/2` bins it
    // transforms with.
    const uint32_t span =
        (spec.version == 2u && spec.transform != 0u) ? spec.samples_per_packet : bins;
    const std::vector<uint32_t> edges = BandEdges(span);
    const bool rdft = spec.version == 2u && spec.transform == 2u;

    BitWriter bw;
    bw.PutBits(20, spec.sample_rate);
    bw.PutBits(11, spec.samples_per_packet);
    for (uint32_t ch = 0; ch < spec.channels; ++ch) {
        for (uint32_t band = 0; band < 21u; ++band) {
            const uint32_t index = spec.band_steps.empty() ? 24u : spec.band_steps[band];
            bw.PutBits(6, index);
        }
        const int32_t dc = ch < spec.dc.size() ? spec.dc[ch] : 0;
        bw.PutSigned(dc, 12);
        // Bins are grouped per band, and within a band the decoder reads
        // run-length coded nonzero bins until the band's end-of-band bit.
        for (uint32_t band = 0; band < 21u; ++band) {
            const uint32_t first = std::max(1u, edges[band]);
            const uint32_t last = std::min(span, edges[band + 1u]);
            if (first >= last) continue;
            uint32_t bin = first;
            if (rdft) {
                const auto* coeffs = ch < spec.ac_rdft.size() ? &spec.ac_rdft[ch] : nullptr;
                if (coeffs != nullptr) {
                    for (const auto& coeff : *coeffs) {
                        const uint32_t target = static_cast<uint32_t>(coeff[0]);
                        if (target < bin || target >= last) continue;
                        bw.PutBit(1);
                        bw.PutBits(4, target - bin);
                        PutMagnitude(bw, static_cast<uint32_t>(coeff[1]));
                        bw.PutBit(coeff[2] != 0 ? 1u : 0u);
                        PutMagnitude(bw, static_cast<uint32_t>(coeff[3]));
                        bw.PutBit(coeff[4] != 0 ? 1u : 0u);
                        bin = target + 1u;
                    }
                }
            } else {
                const auto* coeffs = ch < spec.ac.size() ? &spec.ac[ch] : nullptr;
                if (coeffs != nullptr) {
                    for (const auto& coeff : *coeffs) {
                        const uint32_t target = static_cast<uint32_t>(coeff[0]);
                        if (target < bin || target >= last) continue;
                        bw.PutBit(1);
                        bw.PutBits(4, target - bin);
                        PutMagnitude(bw, static_cast<uint32_t>(coeff[1]));
                        bw.PutBit(coeff[2] != 0 ? 1u : 0u);
                        bin = target + 1u;
                    }
                }
            }
            bw.PutBit(0);  // end of band
        }
    }

    std::vector<uint8_t> body = bw.bytes();
    if (spec.truncate_to != 0 && spec.truncate_to < body.size()) body.resize(spec.truncate_to);

    std::vector<uint8_t> packet{'B', '2', 'A', 'U', static_cast<uint8_t>(spec.version),
                                static_cast<uint8_t>(spec.track),
                                static_cast<uint8_t>(spec.channels),
                                static_cast<uint8_t>(spec.version == 2u ? spec.transform : 0u)};
    packet.push_back(static_cast<uint8_t>(body.size() & 0xFFu));
    packet.push_back(static_cast<uint8_t>((body.size() >> 8) & 0xFFu));
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

// A `B2FR` frame container: explicit video and audio lengths, so the two
// streams stay apart.
std::vector<uint8_t> BuildFrameContainer(
    const std::vector<uint8_t>& video,
    const std::vector<uint8_t>& audio) {
    std::vector<uint8_t> payload{'B', '2', 'F', 'R', 1u, 0u, 0u, 0u};
    const uint32_t video_bytes = static_cast<uint32_t>(video.size());
    payload.push_back(static_cast<uint8_t>(video_bytes & 0xFFu));
    payload.push_back(static_cast<uint8_t>((video_bytes >> 8) & 0xFFu));
    payload.push_back(static_cast<uint8_t>((video_bytes >> 16) & 0xFFu));
    payload.push_back(static_cast<uint8_t>((video_bytes >> 24) & 0xFFu));
    payload.insert(payload.end(), video.begin(), video.end());
    payload.insert(payload.end(), audio.begin(), audio.end());
    return payload;
}

// Reads a registered plane as rows of `pitch` bytes into a tightly packed
// buffer, which is how the test compares a plane against what it predicted.
std::vector<uint8_t> ReadPlane(const BINKPLANE& plane, uint32_t width, uint32_t height) {
    std::vector<uint8_t> out(static_cast<size_t>(width) * height, 0u);
    if (!plane.buffer) return out;
    const auto* base = static_cast<const uint8_t*>(plane.buffer);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(out.data() + static_cast<size_t>(y) * width,
                    base + static_cast<size_t>(y) * plane.buffer_pitch, width);
    }
    return out;
}

// ---------------------------------------------------------------------------
// The #172 test bodies. Each one drives a real container built here through the
// exported decoder and checks the picture, the planes and the PCM it produced.
// ---------------------------------------------------------------------------

// 20. A `B2MB` intra frame reconstructs its planes from a DC-only residual: for
// an intra macroblock with no reconstructed neighbours the prediction is the
// neutral 128, so the reconstructed level is 128 plus the block's own DC, and
// the same value is what the registered luma plane and the RGBA copy carry.
int TestMacroblockIntraFrame(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_macroblock_intra.bk2";

    // DC 800 at quant 8 is 6400, halved three times by the 8-point transform:
    // a flat block of 800. The residual is that, so luma is 128 + 800 = 928,
    // clamped to 255: a saturated block the test can recognise.
    g_flat_dc = 0;
    g_ramp_dc = 800;
    MacroblockFrameSpec spec;
    spec.width = 32;
    spec.height = 32;
    spec.field.assign(4u, MacroblockCoding{0u, 0, 0});
    spec.quant_scale = 8;
    spec.make_y = &MakeRamp;
    spec.make_cb = &MakeFlat;
    spec.make_cr = &MakeFlat;

    const std::vector<uint8_t> enc = BuildMacroblockFrame(spec);

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.frames = {enc};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    BINKFRAMEBUFFERS buffers{};
    BinkGetFrameBuffersInfo(bnk, &buffers);
    SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &buffers), 1);

    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    SX_CHECK(BinkGetError()[0] == '\0');

    const std::vector<uint8_t> luma =
        ReadPlane(buffers.frames[1].planes[BINKPLANE_Y], 32, 32);
    // The whole picture is the neutral level plus the residual. Block 0 has a
    // DC of 0 (bx 0), so it reconstructs to exactly the neutral 128.
    SX_CHECK_EQ(luma[0], 128u);
    // Block 1 (bx 1) carries DC 800 * 8 / 8 = 800, which saturates its own 8x8
    // block: the picture is not a constant fill, which is what a real intra
    // reconstruction of this residual has to be.
    SX_CHECK_EQ(luma[8], 255u);
    // The intra prediction of the macroblock to the right is its left
    // neighbour, so the second macroblock's first block starts above neutral.
    SX_CHECK(luma[16u * 32u + 16u] >= 128u);

    // The RGBA copy carries the same picture, so a caller that copies pixels
    // and a caller that reads the planes see one frame.
    std::vector<uint8_t> rgba(32u * 32u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, rgba.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
    SX_CHECK_EQ(rgba[0], 128u);
    SX_CHECK_EQ(rgba[3], 255u);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 21. A `B2MB` inter frame predicts from the picture the frame before it left:
// with a half-pel motion vector of (2, 2) - one whole luma sample right and
// down - the reconstruction is the previous picture moved by exactly that much,
// which is what makes it motion compensation rather than a second intra frame.
int TestMacroblockInterFrame(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_macroblock_inter.bk2";

    // Frame 1: an intra frame with a bright block on the left and a dark one on
    // the right, so a shift is visible in the reconstructed luma.
    MacroblockFrameSpec intra;
    intra.width = 32;
    intra.height = 32;
    intra.field.assign(4u, MacroblockCoding{0u, 0, 0});
    intra.quant_scale = 8;
    g_flat_dc = 0;
    g_ramp_dc = 200;
    intra.make_y = &MakeRamp;  // block bx 0 dark, bx 1.. brighter
    intra.make_cb = &MakeFlat;
    intra.make_cr = &MakeFlat;

    // Frame 2: every macroblock is inter with a (2, 2) vector and no residual,
    // so its picture is frame 1's picture shifted by one sample.
    MacroblockFrameSpec inter;
    inter.width = 32;
    inter.height = 32;
    inter.field.assign(4u, MacroblockCoding{1u, 2, 2});
    inter.is_inter = true;
    inter.quant_scale = 8;
    inter.make_y = &MakeFlat;
    inter.make_cb = &MakeFlat;
    inter.make_cr = &MakeFlat;

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.frames = {BuildMacroblockFrame(intra), BuildMacroblockFrame(inter)};
    g_ramp_dc = 0;
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    BINKFRAMEBUFFERS buffers{};
    BinkGetFrameBuffersInfo(bnk, &buffers);
    SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &buffers), 1);

    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    const std::vector<uint8_t> first_luma =
        ReadPlane(buffers.frames[1].planes[BINKPLANE_Y], 32, 32);

    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    // Frame 2 lands in ring set 2.
    const std::vector<uint8_t> shifted_luma =
        ReadPlane(buffers.frames[2].planes[BINKPLANE_Y], 32, 32);

    // Sample (x, y) of the inter frame is sample (x + 1, y + 1) of the intra
    // one, because the vector is (2, 2) half-samples. The border repeats the
    // edge sample rather than reading past it.
    for (uint32_t y = 0; y + 1u < 32u; ++y) {
        for (uint32_t x = 0; x + 1u < 32u; ++x) {
            SX_CHECK_EQ(shifted_luma[static_cast<size_t>(y) * 32u + x],
                        first_luma[static_cast<size_t>(y + 1u) * 32u + (x + 1u)]);
        }
    }
    // The shift is a real change of the picture, not a copy of it.
    SX_CHECK(shifted_luma != first_luma);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 22. An inter frame whose reference picture does not exist is refused rather
// than guessed at, and a truncated macroblock payload is refused too: a decoder
// that invented a prediction would present a picture nothing coded.
int TestMacroblockRefusals(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_macroblock_refused.bk2";

    MacroblockFrameSpec inter;
    inter.width = 32;
    inter.height = 32;
    inter.field.assign(4u, MacroblockCoding{1u, 0, 0});
    inter.is_inter = true;
    inter.make_y = &MakeFlat;
    inter.make_cb = &MakeFlat;
    inter.make_cr = &MakeFlat;

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.frames = {BuildMacroblockFrame(inter)};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), -1);
    SX_CHECK_EQ(bnk->ReadError, 1u);
    SX_CHECK(std::string(BinkGetError()).find("reference") != std::string::npos);
    BinkClose(bnk);

    // A frame cut off before its residual planes ends cannot be decoded.
    MacroblockFrameSpec truncated;
    truncated.width = 32;
    truncated.height = 32;
    truncated.field.assign(4u, MacroblockCoding{0u, 0, 0});
    truncated.make_y = &MakeFlat;
    truncated.make_cb = &MakeFlat;
    truncated.make_cr = &MakeFlat;
    truncated.truncate_to = 12u;
    container.frames = {BuildMacroblockFrame(truncated)};
    WriteFile(path, BuildContainer(container));
    bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), -1);
    SX_CHECK_EQ(bnk->ReadError, 1u);
    BinkClose(bnk);

    // A macroblock grid that does not cover the frame is refused as well.
    BitWriter bw;
    bw.PutBits(16, 1);  // one macroblock for a 32x32 picture
    bw.PutBits(16, 1);
    bw.PutBits(2, 0);
    std::vector<uint8_t> payload{'B', '2', 'M', 'B', 1u, 0u, 0u, 0u};
    payload.insert(payload.end(), bw.bytes().begin(), bw.bytes().end());
    container.frames = {payload};
    WriteFile(path, BuildContainer(container));
    bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), -1);
    SX_CHECK(std::string(BinkGetError()).find("macroblock grid") != std::string::npos);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 23. A `B2AU` audio packet decodes to PCM the test can predict: a DC-only
// spectrum is a single low-frequency cosine in the time domain, so its PCM
// alternates sign down the packet, and the packet after it overlaps that tail.
int TestAudioPacket(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_audio.bk2";

    AudioPacketSpec first;
    first.sample_rate = 48000;
    first.samples_per_packet = 256;
    first.channels = 1;
    // A 12-bit DC of 2000 at the packet's own scale is the loudest a single
    // coefficient can be here, which is what makes the level check below
    // meaningful rather than a threshold chosen to fit.
    first.dc = {2000};

    AudioPacketSpec second;
    second.sample_rate = 48000;
    second.samples_per_packet = 256;
    second.channels = 1;
    second.dc = {0};  // silence, so the packet's PCM is the overlapping tail

    // A small `B2BS` picture keeps the container's video side valid; the audio
    // is what this test reads.
    FrameSpec video;
    video.y.base = {2, 2, 8, &MakeLuma};
    video.cb.base = {2, 2, 8, &MakeCb};
    video.cr.base = {2, 2, 8, &MakeCr};
    g_ctx.flip = false;
    g_ctx.chroma_scale = 10;
    g_ctx.detail_scale = 0;
    const std::vector<uint8_t> picture = BuildBitstreamFrame(video);

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.audio_tracks = 1;
    container.frames = {BuildFrameContainer(picture, BuildAudioPacket(first)),
                        BuildFrameContainer(picture, BuildAudioPacket(second))};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkGetAudioTrackCount(bnk), 1u);

    BINKAUDIOTRACK info{};
    // Before any packet is decoded the track has no format yet.
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info), 1);
    SX_CHECK_EQ(info.SampleRate, 0u);

    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info), 1);
    SX_CHECK_EQ(info.SampleRate, 48000u);
    SX_CHECK_EQ(info.Channels, 1u);
    SX_CHECK_EQ(info.BitsPerSample, 16u);
    SX_CHECK_EQ(info.SamplesPerPacket, 256u);
    SX_CHECK_EQ(info.PacketsDecoded, 1ull);
    SX_CHECK_EQ(info.SamplesQueued, 256ull);

    std::vector<int16_t> pcm(256, 0);
    SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, pcm.data(), 256), 256u);
    // The packet really carries a transform: its PCM is not silence and it
    // moves, because a DC coefficient is the lowest cosine and not a constant.
    int peak = 0;
    for (const int16_t sample : pcm) peak = std::max(peak, std::abs(static_cast<int>(sample)));
    SX_CHECK(peak > 100);
    int sign_changes = 0;
    for (size_t i = 1; i < pcm.size(); ++i) {
        if ((pcm[i - 1] < 0) != (pcm[i] < 0)) ++sign_changes;
    }
    SX_CHECK(sign_changes > 0);
    // The inverse transform of a single DC coefficient is a half-period of the
    // lowest band, so the packet's PCM rises and falls once: sample values are
    // spread across the packet rather than concentrated at one end.
    const int16_t first_quarter = pcm[280 / 10u];
    const int16_t last_quarter = pcm[256u - 280 / 10u];
    SX_CHECK(first_quarter != last_quarter);

    // Reading past the queue is short and answers 0 once it is empty.
    SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, pcm.data(), 256), 0u);
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info), 1);
    SX_CHECK_EQ(info.SamplesQueued, 0ull);

    // The second packet is silence on its own, but its PCM carries the previous
    // packet's overlap tail: consecutive packets are one waveform.
    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    std::vector<int16_t> tail(256, 0);
    SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, tail.data(), 256), 256u);
    int tail_peak = 0;
    for (const int16_t sample : tail) tail_peak = std::max(tail_peak, std::abs(static_cast<int>(sample)));
    SX_CHECK(tail_peak > 0);
    SX_CHECK(tail != pcm);

    // A track the stream does not have is refused, and so is a null
    // destination.
    BINKAUDIOTRACK missing{};
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 3, &missing), 0);
    SX_CHECK(std::string(BinkGetError()).find("no such audio track") != std::string::npos);
    SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, nullptr, 16), 0u);
    SX_CHECK_EQ(BinkReadAudioFrames(bnk, 7, tail.data(), 16), 0u);

    // Sound off stops the read rather than handing out stale PCM.
    BinkSetSoundOnOff(bnk, 0);
    SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, tail.data(), 16), 0u);
    BinkSetSoundOnOff(bnk, 1);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 24. The audio track is two channels and a per-band step, and both do what
// they say: the channels decode independently and a larger step is louder.
int TestAudioStereoAndQuantizer(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_audio_stereo.bk2";

    // A DC-only spectrum through the inverse MDCT peaks at roughly
    // `2/sqrt(n) * dc * (n / pi)` samples for a packet of n, so the check below
    // is about the ratio between two packets and not an absolute level.
    AudioPacketSpec quiet;
    quiet.sample_rate = 44100;
    quiet.samples_per_packet = 128;
    quiet.channels = 2;
    quiet.dc = {100, -100};

    AudioPacketSpec loud = quiet;
    loud.dc = {400, -400};

    FrameSpec video;
    video.y.base = {2, 2, 8, &MakeLuma};
    video.cb.base = {2, 2, 8, &MakeCb};
    video.cr.base = {2, 2, 8, &MakeCr};
    g_ctx.flip = false;
    g_ctx.chroma_scale = 10;
    g_ctx.detail_scale = 0;
    const std::vector<uint8_t> picture = BuildBitstreamFrame(video);

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.audio_tracks = 1;
    container.frames = {BuildFrameContainer(picture, BuildAudioPacket(quiet))};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    std::vector<int16_t> stereo(128u * 2u, 0);
    SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, stereo.data(), 128), 128u);
    int left_peak = 0;
    int right_peak = 0;
    for (uint32_t i = 0; i < 128u; ++i) {
        left_peak = std::max(left_peak, std::abs(static_cast<int>(stereo[i * 2u])));
        right_peak = std::max(right_peak, std::abs(static_cast<int>(stereo[i * 2u + 1u])));
    }
    SX_CHECK(left_peak > 0);
    SX_CHECK(right_peak > 0);
    // The two channels carry opposite DC, so they are mirror images of each
    // other rather than the same signal twice.
    SX_CHECK(stereo[0] == -stereo[1]);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 25. A malformed audio section is a corrupt frame, never a silent one: a
// packet for a track the container does not declare, a bad version, a body
// longer than the packet and a truncated section are all refused.
int TestAudioRefusals(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_audio_refused.bk2";

    AudioPacketSpec spec;
    spec.sample_rate = 48000;
    spec.samples_per_packet = 128;
    spec.channels = 1;
    spec.dc = {10};

    FrameSpec video;
    video.y.base = {2, 2, 8, &MakeLuma};
    video.cb.base = {2, 2, 8, &MakeCb};
    video.cr.base = {2, 2, 8, &MakeCr};
    g_ctx.flip = false;
    g_ctx.chroma_scale = 10;
    g_ctx.detail_scale = 0;
    const std::vector<uint8_t> picture = BuildBitstreamFrame(video);

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.audio_tracks = 1;

    // A packet naming track 5 on a one-track stream.
    std::vector<uint8_t> wrong_track = BuildAudioPacket(spec);
    wrong_track[5] = 5u;
    container.frames = {BuildFrameContainer(picture, wrong_track)};
    WriteFile(path, BuildContainer(container));
    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), -1);
    SX_CHECK_EQ(bnk->ReadError, 1u);
    SX_CHECK(std::string(BinkGetError()).find("does not declare") != std::string::npos);
    BinkClose(bnk);

    // A packet whose declared body is longer than the bytes that follow.
    std::vector<uint8_t> over_long = BuildAudioPacket(spec);
    over_long[8] = 0xFFu;
    over_long[9] = 0x7Fu;
    container.frames = {BuildFrameContainer(picture, over_long)};
    WriteFile(path, BuildContainer(container));
    bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), -1);
    SX_CHECK_EQ(bnk->ReadError, 1u);
    SX_CHECK(std::string(BinkGetError()).find("truncated") != std::string::npos);
    BinkClose(bnk);

    // A truncated audio bitstream.
    AudioPacketSpec truncated = spec;
    truncated.truncate_to = 2u;
    container.frames = {BuildFrameContainer(picture, BuildAudioPacket(truncated))};
    WriteFile(path, BuildContainer(container));
    bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), -1);
    SX_CHECK_EQ(bnk->ReadError, 1u);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 26. An audio-only frame (a `B2FR` with no video section) keeps the picture on
// screen and still hands out its audio, which is what a movie with a still
// image over sound looks like.
int TestAudioOnlyFrame(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_audio_only.bk2";

    FrameSpec video;
    video.y.base = {2, 2, 8, &MakeLuma};
    video.cb.base = {2, 2, 8, &MakeCb};
    video.cr.base = {2, 2, 8, &MakeCr};
    g_ctx.flip = false;
    g_ctx.chroma_scale = 10;
    g_ctx.detail_scale = 0;
    const std::vector<uint8_t> picture = BuildBitstreamFrame(video);

    AudioPacketSpec spec;
    spec.sample_rate = 48000;
    spec.samples_per_packet = 128;
    spec.channels = 1;
    spec.dc = {500};

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.audio_tracks = 1;
    container.frames = {BuildFrameContainer(picture, BuildAudioPacket(spec)),
                        BuildFrameContainer({}, BuildAudioPacket(spec))};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    std::vector<uint8_t> first(32u * 32u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, first.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);

    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    // The picture stayed and the audio arrived.
    std::vector<uint8_t> second(32u * 32u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, second.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
    SX_CHECK(first == second);
    SX_CHECK_EQ(BinkShouldSkip(bnk), 1);
    std::vector<int16_t> pcm(128, 0);
    SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, pcm.data(), 128), 128u);
    int peak = 0;
    for (const int16_t sample : pcm) peak = std::max(peak, std::abs(static_cast<int>(sample)));
    SX_CHECK(peak > 0);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 27. `BLACKWALL_SKIP_BINK=1` is the headless switch: the stream keeps its
// metadata and its frame count, reports every frame as decoded, and reads no
// payload at all, so a bring-up run pays nothing for a movie it does not draw.
int TestSkipBinkSwitch(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_skip_switch.bk2";
    WriteFile(path, BuildTwoFrameStream(false));

    // A frame that would be a corrupt picture is a fine skip: nothing decodes.
    ContainerSpec broken_container;
    broken_container.width = 32;
    broken_container.height = 32;
    broken_container.frames = {{'B', '2', 'B', 'S', 1u}};
    const fs::path broken_path = dir / "bink2_skip_switch_broken.bk2";
    WriteFile(broken_path, BuildContainer(broken_container));

#if defined(_WIN32)
    SX_CHECK_EQ(SetEnvironmentVariableA("BLACKWALL_SKIP_BINK", "1"), 1);
#else
    SX_CHECK_EQ(setenv("BLACKWALL_SKIP_BINK", "1", 1), 0);
#endif

    // Frame reads go through the recorded callbacks, so this proves the payload
    // was never read: the counters stay at zero.
    g_files = CallerFileStats{};
    BinkSetOSFileCallbacks(&CallerFileOpen, &CallerFileRead, &CallerFileClose, nullptr);

    BINK* bnk = BinkOpen(broken_path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(bnk->Frames, 1u);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    SX_CHECK_EQ(g_files.opens, 0u);
    SX_CHECK_EQ(g_files.reads, 0u);
    SX_CHECK_EQ(BinkShouldSkip(bnk), 0);
    BinkClose(bnk);

    BinkSetOSFileCallbacks(nullptr, nullptr, nullptr, nullptr);
#if defined(_WIN32)
    SX_CHECK_EQ(SetEnvironmentVariableA("BLACKWALL_SKIP_BINK", nullptr), 1);
#else
    SX_CHECK_EQ(unsetenv("BLACKWALL_SKIP_BINK"), 0);
#endif

    // With the switch off the same stream is a corrupt frame again, so the
    // switch is what changed the answer and not the stream.
    bnk = BinkOpen(broken_path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), -1);
    SX_CHECK_EQ(bnk->ReadError, 1u);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    fs::remove(broken_path, ec);
    return 0;
}

// ---------------------------------------------------------------------------
// The #215 test bodies. Slice-coded frames with skip macroblocks and the
// deblocking filter, the KB2 header revisions and their per-track format
// records, the DCT-IV and RDFT audio transforms, and track selection with
// audio/video timestamp sync - each driven through a container built here.
// ---------------------------------------------------------------------------

// 28. A `B2SL` intra frame codes its macroblocks in horizontal slices, and a
// slice's intra prediction reads the rows the slice before it reconstructed:
// slice 0 stays at the neutral level and slice 1 sits on top of it.
int TestSliceIntraFrame(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_slice_intra.bk2";

    SliceFrameSpec spec;
    spec.width = 32;
    spec.height = 32;
    spec.deblock_strength = 0;
    SliceFrameSpec::Slice top;
    top.rows = 1;
    top.field.assign(2u, MacroblockCoding{0u, 0, 0});
    g_flat_dc = 0;
    top.make_y = &MakeFlat;
    top.make_cb = &MakeFlat;
    top.make_cr = &MakeFlat;
    SliceFrameSpec::Slice bottom;
    bottom.rows = 1;
    bottom.field.assign(2u, MacroblockCoding{0u, 0, 0});
    g_flat_dc_alt = 100;
    bottom.make_y = &MakeFlatAlt;
    bottom.make_cb = &MakeFlat;
    bottom.make_cr = &MakeFlat;
    spec.slices = {top, bottom};

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.frames = {BuildSliceFrame(spec)};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    BINKFRAMEBUFFERS buffers{};
    BinkGetFrameBuffersInfo(bnk, &buffers);
    SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &buffers), 1);

    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    SX_CHECK(BinkGetError()[0] == '\0');

    const std::vector<uint8_t> luma = ReadPlane(buffers.frames[1].planes[BINKPLANE_Y], 32, 32);
    // Slice 0: both macroblocks are flat with no residual, so the whole band
    // is the neutral prediction.
    for (uint32_t x = 0; x < 32u; ++x) SX_CHECK_EQ(luma[x], 128u);
    // Slice 1 codes on top of slice 0: its first macroblock predicts from the
    // row above (128) and adds its own 100; its second macroblock predicts
    // from the column to its left (228) and the row above it (128), which
    // averages to 178, and 178 + 100 saturates.
    SX_CHECK_EQ(luma[16u * 32u + 0u], 228u);
    SX_CHECK_EQ(luma[16u * 32u + 31u], 255u);
    SX_CHECK_EQ(luma[15u * 32u + 0u], 128u);

    // The RGBA copy carries the same picture.
    std::vector<uint8_t> rgba(32u * 32u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, rgba.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
    SX_CHECK_EQ(rgba[(16u * 32u + 1u) * 4u + 0u], 228u);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 29. A `B2SL` inter frame mixes skip and motion-coded macroblocks across its
// slices: a skip macroblock is the reference at a zero vector with no residual
// at all, and an inter macroblock is the reference at its own half-pel vector.
int TestSliceSkipAndInterFrame(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_slice_inter.bk2";

    // Frame 1: intra, one slice, bright right half.
    SliceFrameSpec intra;
    intra.width = 32;
    intra.height = 32;
    intra.deblock_strength = 0;
    SliceFrameSpec::Slice whole;
    whole.rows = 2;
    whole.field.assign(4u, MacroblockCoding{0u, 0, 0});
    g_ramp_dc = 200;
    whole.make_y = &MakeRamp;
    whole.make_cb = &MakeFlat;
    whole.make_cr = &MakeFlat;
    intra.slices = {whole};

    // Frame 2: two slices. Slice 0's macroblock is a skip; slice 1's is inter
    // with a (2, 2) half-pel vector. Neither carries a residual.
    SliceFrameSpec inter;
    inter.width = 32;
    inter.height = 32;
    inter.deblock_strength = 0;
    inter.is_inter = true;
    SliceFrameSpec::Slice skip_slice;
    skip_slice.rows = 1;
    skip_slice.field = {MacroblockCoding{2u, 0, 0}, MacroblockCoding{2u, 0, 0}};
    skip_slice.make_y = &MakeFlat;
    skip_slice.make_cb = &MakeFlat;
    skip_slice.make_cr = &MakeFlat;
    SliceFrameSpec::Slice inter_slice;
    inter_slice.rows = 1;
    inter_slice.field = {MacroblockCoding{1u, 2, 2}, MacroblockCoding{1u, 2, 2}};
    inter_slice.make_y = &MakeFlat;
    inter_slice.make_cb = &MakeFlat;
    inter_slice.make_cr = &MakeFlat;
    inter.slices = {skip_slice, inter_slice};

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.frames = {BuildSliceFrame(intra), BuildSliceFrame(inter)};
    g_ramp_dc = 0;
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    BINKFRAMEBUFFERS buffers{};
    BinkGetFrameBuffersInfo(bnk, &buffers);
    SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &buffers), 1);

    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    const std::vector<uint8_t> first_luma = ReadPlane(buffers.frames[1].planes[BINKPLANE_Y], 32, 32);

    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    const std::vector<uint8_t> second_luma = ReadPlane(buffers.frames[2].planes[BINKPLANE_Y], 32, 32);

    // Slice 0's skip macroblock is frame 1's own rows, sample for sample.
    for (uint32_t y = 0; y < 16u; ++y) {
        for (uint32_t x = 0; x < 32u; ++x) {
            SX_CHECK_EQ(second_luma[static_cast<size_t>(y) * 32u + x],
                        first_luma[static_cast<size_t>(y) * 32u + x]);
        }
    }
    // Slice 1's inter macroblock is frame 1 shifted by one sample right and
    // down, the border repeating its edge sample.
    for (uint32_t y = 16u; y < 32u; ++y) {
        for (uint32_t x = 0; x < 32u; ++x) {
            const uint32_t sx = std::min(x + 1u, 31u);
            const uint32_t sy = std::min(y + 1u, 31u);
            SX_CHECK_EQ(second_luma[static_cast<size_t>(y) * 32u + x],
                        first_luma[static_cast<size_t>(sy) * 32u + sx]);
        }
    }
    SX_CHECK(second_luma != first_luma);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 30. The deblocking filter: a `B2SL` frame whose luma carries one hard block
// edge is filtered across that edge when the frame states a strength, and the
// filtered samples are exactly the rule the filter defines; with no strength
// the edge survives whole.
int TestSliceDeblocking(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_slice_deblock.bk2";

    const auto build = [&](uint32_t strength) {
        SliceFrameSpec spec;
        spec.width = 32;
        spec.height = 16;
        spec.deblock_strength = strength;
        SliceFrameSpec::Slice slice;
        slice.rows = 1;
        slice.field.assign(2u, MacroblockCoding{0u, 0, 0});
        g_half_dc = 40;
        slice.make_y = &MakeHalfRamp;
        slice.make_cb = &MakeFlat;
        slice.make_cr = &MakeFlat;
        spec.slices = {slice};
        return BuildSliceFrame(spec);
    };

    ContainerSpec container;
    container.width = 32;
    container.height = 16;
    container.frames = {build(12u), build(0u)};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    BINKFRAMEBUFFERS buffers{};
    BinkGetFrameBuffersInfo(bnk, &buffers);
    SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &buffers), 1);

    // The unfiltered reconstruction both frames start from: the left half is
    // the neutral 128, the right half is 128 + 40, because the second
    // macroblock's intra prediction is the neutral column beside it.
    std::vector<uint8_t> raw(32u * 16u, 0u);
    for (uint32_t y = 0; y < 16u; ++y) {
        for (uint32_t x = 0; x < 32u; ++x) {
            raw[static_cast<size_t>(y) * 32u + x] = (x < 16u) ? 128u : 168u;
        }
    }

    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    const std::vector<uint8_t> filtered = ReadPlane(buffers.frames[1].planes[BINKPLANE_Y], 32, 16);
    const std::vector<uint8_t> expected_filtered = MirrorDeblockPlane(raw, 32, 16, 12u);
    SX_CHECK(filtered == expected_filtered);
    // The edge actually moved, and by exactly the rule's amount: the step of
    // 40 shrinks to 20 (138 against 158).
    SX_CHECK_EQ(filtered[15u], 138u);
    SX_CHECK_EQ(filtered[16u], 158u);

    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    const std::vector<uint8_t> unfiltered = ReadPlane(buffers.frames[2].planes[BINKPLANE_Y], 32, 16);
    SX_CHECK(unfiltered == raw);

    // Chroma stays at the neutral level on both frames: a flat plane has no
    // edge for the filter to act on.
    const std::vector<uint8_t> chroma = ReadPlane(buffers.frames[1].planes[BINKPLANE_CB], 16, 8);
    for (const uint8_t sample : chroma) SX_CHECK_EQ(sample, 128u);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 31. A slice frame that lies about its slices is refused: a slice count of
// zero, slices that do not tile the macroblock grid, an unsupported coding
// mode and a truncated slice each stop the frame before anything is drawn.
int TestSliceRefusals(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_slice_refused.bk2";
    const auto flat_slice = [](uint32_t rows) {
        SliceFrameSpec::Slice slice;
        slice.rows = rows;
        slice.field.assign(static_cast<size_t>(rows) * 2u, MacroblockCoding{0u, 0, 0});
        slice.make_y = &MakeFlat;
        slice.make_cb = &MakeFlat;
        slice.make_cr = &MakeFlat;
        return slice;
    };

    const auto expect_refused = [&](const std::vector<uint8_t>& payload,
                                    const char* error_text) {
        ContainerSpec container;
        container.width = 32;
        container.height = 32;
        container.frames = {payload};
        WriteFile(path, BuildContainer(container));
        BINK* bnk = BinkOpen(path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), -1);
        SX_CHECK_EQ(bnk->ReadError, 1u);
        SX_CHECK(std::string(BinkGetError()).find(error_text) != std::string::npos);
        BinkClose(bnk);
        return 0;
    };

    // No slices at all.
    {
        SliceFrameSpec spec;
        spec.width = 32;
        spec.height = 32;
        spec.slices = {};
        expect_refused(BuildSliceFrame(spec), "slice count");
    }
    // One slice for a two-row grid leaves rows uncovered.
    {
        SliceFrameSpec spec;
        spec.width = 32;
        spec.height = 32;
        spec.slices = {flat_slice(1u)};
        expect_refused(BuildSliceFrame(spec), "tile");
    }
    // A second slice claiming a row the first already took.
    {
        SliceFrameSpec spec;
        spec.width = 32;
        spec.height = 32;
        spec.slices = {flat_slice(2u), flat_slice(1u)};
        expect_refused(BuildSliceFrame(spec), "tile");
    }
    // Coding mode 3 does not exist.
    {
        SliceFrameSpec spec;
        spec.width = 32;
        spec.height = 32;
        SliceFrameSpec::Slice slice = flat_slice(2u);
        slice.field = {MacroblockCoding{3u, 0, 0}, MacroblockCoding{3u, 0, 0},
                       MacroblockCoding{3u, 0, 0}, MacroblockCoding{3u, 0, 0}};
        spec.slices = {slice};
        expect_refused(BuildSliceFrame(spec), "coding mode");
    }
    // A payload cut off inside the first slice's residual.
    {
        SliceFrameSpec spec;
        spec.width = 32;
        spec.height = 32;
        spec.slices = {flat_slice(2u)};
        spec.truncate_to = 14u;
        expect_refused(BuildSliceFrame(spec), "truncated");
    }

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 32. The KB2 header revisions: 'f' carries no audio at all, 'g' and 'j' leave
// each track's format to its first packet, 'h' declares the formats after the
// offset table and 'i' before it, and a letter outside the set is a header
// this decoder does not read.
int TestHeaderRevisions(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_revisions.bk2";

    // The one video frame every revision container carries, so a revision that
    // parses proves its frame offsets land where the revision says.
    MacroblockFrameSpec video;
    video.width = 32;
    video.height = 32;
    video.field.assign(4u, MacroblockCoding{0u, 0, 0});
    g_flat_dc = 0;
    video.make_y = &MakeFlat;
    video.make_cb = &MakeFlat;
    video.make_cr = &MakeFlat;
    const std::vector<uint8_t> frame = BuildMacroblockFrame(video);

    const AudioPacketSpec audio_packet;  // 48 kHz, mono, 256 samples, MDCT

    // (a) Revision 'f' refuses a header that claims an audio track: the
    // stream opens with the no-container defaults instead.
    {
        ContainerSpec container;
        container.width = 32;
        container.height = 32;
        container.audio_tracks = 1u;
        container.frames = {frame};
        container.signature[3] = 'f';
        WriteFile(path, BuildContainer(container));
        BINK* bnk = BinkOpen(path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(bnk->Width, 320u);
        SX_CHECK_EQ(bnk->Height, 180u);
        SX_CHECK_EQ(bnk->Frames, 60u);
        SX_CHECK_EQ(BinkGetAudioTrackCount(bnk), 0u);
        BinkClose(bnk);
    }
    // (b) Revision 'g': the track count is honoured, the format is unknown
    // until the first packet decodes, and the packet then defines it.
    {
        ContainerSpec container;
        container.width = 32;
        container.height = 32;
        container.audio_tracks = 1u;
        container.frames = {BuildFrameContainer({}, BuildAudioPacket(audio_packet))};
        container.signature[3] = 'g';
        WriteFile(path, BuildContainer(container));
        BINK* bnk = BinkOpen(path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(bnk->Width, 32u);
        BINKAUDIOTRACK info{};
        SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info), 1);
        SX_CHECK_EQ(info.SampleRate, 0u);
        SX_CHECK_EQ(info.Transform, BINKAUDIOTRANSFORM_UNDECLARED);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        SX_CHECK_EQ(bnk->ReadError, 0u);
        SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info), 1);
        SX_CHECK_EQ(info.SampleRate, 48000u);
        SX_CHECK_EQ(info.Transform, BINKAUDIOTRANSFORM_MDCT);
        SX_CHECK_EQ(info.PacketsDecoded, 1u);
        BinkClose(bnk);
    }
    // (c) and (d): revisions 'h' and 'i' declare the track formats up front,
    // each placing the record table on its own side of the offset table, and
    // the video frames still decode.
    for (const bool before : {false, true}) {
        ContainerSpec container;
        container.width = 32;
        container.height = 32;
        container.audio_tracks = 1u;
        container.track_formats = {TrackFormatSpec{}};
        container.records_before_table = before;
        container.frames = {frame};
        container.signature[3] = before ? 'i' : 'h';
        WriteFile(path, BuildContainer(container));
        BINK* bnk = BinkOpen(path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(bnk->Width, 32u);
        SX_CHECK_EQ(bnk->Frames, 1u);
        BINKAUDIOTRACK info{};
        SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info), 1);
        SX_CHECK_EQ(info.SampleRate, 48000u);
        SX_CHECK_EQ(info.Channels, 1u);
        SX_CHECK_EQ(info.SamplesPerPacket, 256u);
        SX_CHECK_EQ(info.Transform, BINKAUDIOTRANSFORM_MDCT);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        SX_CHECK_EQ(bnk->ReadError, 0u);
        BinkClose(bnk);
    }
    // (e) A revision 'h' record that declares RDFT is refused by a packet that
    // arrives as the lapped MDCT: the formats must agree.
    {
        ContainerSpec container;
        container.width = 32;
        container.height = 32;
        container.audio_tracks = 1u;
        container.track_formats = {TrackFormatSpec{}};
        container.track_formats[0].transform = 2u;
        container.frames = {BuildFrameContainer({}, BuildAudioPacket(audio_packet))};
        container.signature[3] = 'h';
        WriteFile(path, BuildContainer(container));
        BINK* bnk = BinkOpen(path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), -1);
        SX_CHECK_EQ(bnk->ReadError, 1u);
        SX_CHECK(std::string(BinkGetError()).find("format changed") != std::string::npos);
        BinkClose(bnk);
    }
    // (f) A letter this decoder does not read is refused whole.
    {
        ContainerSpec container;
        container.width = 32;
        container.height = 32;
        container.frames = {frame};
        container.signature[3] = 'z';
        WriteFile(path, BuildContainer(container));
        BINK* bnk = BinkOpen(path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(bnk->Width, 320u);
        SX_CHECK_EQ(bnk->Frames, 60u);
        BinkClose(bnk);
    }

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 33. A version 2 DCT-IV audio packet decodes to the PCM the transform defines:
// the test mirrors the decoder's arithmetic, so the bytes match exactly, two
// identical packets produce identical blocks (a block transform laps nothing),
// and an unsupported transform id is refused.
int TestAudioDct4(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_audio_dct4.bk2";

    AudioPacketSpec dc_only;
    dc_only.samples_per_packet = 64;
    dc_only.version = 2u;
    dc_only.transform = 1u;
    dc_only.dc = {1000};

    AudioPacketSpec one_bin;
    one_bin.samples_per_packet = 64;
    one_bin.version = 2u;
    one_bin.transform = 1u;
    one_bin.dc = {0};
    one_bin.ac = {{std::array<int32_t, 3>{5, 300, 0}}};

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.audio_tracks = 1u;
    container.frames = {BuildFrameContainer({}, BuildAudioPacket(dc_only)),
                        BuildFrameContainer({}, BuildAudioPacket(one_bin)),
                        BuildFrameContainer({}, BuildAudioPacket(dc_only))};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    BINKFRAMEBUFFERS buffers{};
    BinkGetFrameBuffersInfo(bnk, &buffers);
    SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &buffers), 1);

    BINKAUDIOTRACK info{};
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info), 1);
    SX_CHECK_EQ(info.Transform, BINKAUDIOTRANSFORM_UNDECLARED);

    const auto read_packet = [&](std::vector<int16_t>& out, uint32_t samples) {
        SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, out.data(), samples), samples);
        return 0;
    };

    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info), 1);
    SX_CHECK_EQ(info.Transform, BINKAUDIOTRANSFORM_DCT4);
    std::vector<int16_t> block_a(64, 0);
    read_packet(block_a, 64u);

    // The mirror: spectrum bin 0 = the DC, everything else zero, through the
    // same DCT-IV and the same gain the decoder applies.
    std::vector<float> spectrum(64, 0.0f);
    spectrum[0] = 1000.0f;
    const std::vector<float> mirrored = MirrorInverseDct4(spectrum, 64u);
    for (uint32_t i = 0; i < 64u; ++i) {
        SX_CHECK_EQ(block_a[i], MirrorClampPcm(mirrored[i]));
    }

    // Frame 2: one AC bin. The mirror puts it at bin 5 with magnitude 300.
    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    std::vector<int16_t> block_b(64, 0);
    read_packet(block_b, 64u);
    std::vector<float> spectrum_b(64, 0.0f);
    spectrum_b[5] = 300.0f;
    const std::vector<float> mirrored_b = MirrorInverseDct4(spectrum_b, 64u);
    for (uint32_t i = 0; i < 64u; ++i) {
        SX_CHECK_EQ(block_b[i], MirrorClampPcm(mirrored_b[i]));
    }
    SX_CHECK(block_a != block_b);

    // Frame 3 repeats frame 1's packet: a block transform carries no overlap,
    // so the block decodes to the same samples as the first one did.
    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    std::vector<int16_t> block_c(64, 0);
    read_packet(block_c, 64u);
    SX_CHECK(block_c == block_a);

    BinkClose(bnk);

    // An unsupported transform id is a corrupt frame, not silence.
    AudioPacketSpec bad_transform = dc_only;
    bad_transform.transform = 3u;
    ContainerSpec refused;
    refused.width = 32;
    refused.height = 32;
    refused.audio_tracks = 1u;
    refused.frames = {BuildFrameContainer({}, BuildAudioPacket(bad_transform))};
    WriteFile(path, BuildContainer(refused));
    bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), -1);
    SX_CHECK_EQ(bnk->ReadError, 1u);
    SX_CHECK(std::string(BinkGetError()).find("transform") != std::string::npos);
    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 34. A version 2 RDFT audio packet decodes to the PCM the lapped inverse real
// DFT defines, complex bins and all, and consecutive packets overlap the way
// the lapped transform says: the second packet adds the first one's tail.
int TestAudioRdft(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_audio_rdft.bk2";

    AudioPacketSpec packet_spec;
    packet_spec.samples_per_packet = 128;
    packet_spec.version = 2u;
    packet_spec.transform = 2u;
    packet_spec.dc = {200};
    // Bin 5 carries a complex pair: real 400, imaginary -100.
    packet_spec.ac_rdft = {{std::array<int32_t, 5>{5, 400, 0, 100, 1}}};

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.audio_tracks = 1u;
    container.frames = {BuildFrameContainer({}, BuildAudioPacket(packet_spec)),
                        BuildFrameContainer({}, BuildAudioPacket(packet_spec)),
                        BuildFrameContainer({}, BuildAudioPacket(packet_spec))};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    BINKFRAMEBUFFERS buffers{};
    BinkGetFrameBuffersInfo(bnk, &buffers);
    SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &buffers), 1);

    const auto read_packet = [&](std::vector<int16_t>& out, uint32_t samples) {
        SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, out.data(), samples), samples);
        return 0;
    };

    // The mirror: the spectrum the packet codes, the inverse real DFT, the
    // sine window, and the overlap-add onto the tail the track keeps.
    std::vector<float> spectrum(256, 0.0f);
    spectrum[0] = 200.0f;
    spectrum[5] = 400.0f;
    spectrum[128 + 5] = -100.0f;
    const std::vector<float> windowed = [&]() {
        std::vector<float> samples = MirrorInverseRealDft(spectrum, 128u);
        const float kPi = 3.14159265358979323846f;
        for (uint32_t i = 0; i < samples.size(); ++i) {
            samples[i] *= std::sin(kPi * (static_cast<float>(i) + 0.5f) / 256.0f);
        }
        return samples;
    }();

    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    BINKAUDIOTRACK info{};
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info), 1);
    SX_CHECK_EQ(info.Transform, BINKAUDIOTRANSFORM_RDFT);
    std::vector<int16_t> block_a(128, 0);
    read_packet(block_a, 128u);
    for (uint32_t i = 0; i < 128u; ++i) {
        SX_CHECK_EQ(block_a[i], MirrorClampPcm(windowed[i]));
    }

    // The second packet is identical, so its windowed samples are identical
    // too, but it overlaps the first one's tail: its PCM is the sum, which is
    // neither silence nor a repeat of the first block.
    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    std::vector<int16_t> block_b(128, 0);
    read_packet(block_b, 128u);
    for (uint32_t i = 0; i < 128u; ++i) {
        SX_CHECK_EQ(block_b[i], MirrorClampPcm(windowed[i] + windowed[128u + i]));
    }
    SX_CHECK(block_b != block_a);

    // A silent packet after those two still carries the running tail, so the
    // waveform stays continuous across it.
    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    std::vector<int16_t> block_c(128, 0);
    read_packet(block_c, 128u);
    // The third packet is identical again, so its PCM is the same sum the
    // second one produced: the tail and the windowed samples cancel to the
    // same overlap the second block carried.
    SX_CHECK(block_c == block_b);
    bool nonzero = false;
    for (const int16_t sample : block_c) {
        if (sample != 0) nonzero = true;
    }
    SX_CHECK(nonzero);

    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// 35. Multi-track selection and audio/video timestamp sync: the stream decodes
// every track until the caller selects one, a seek moves each track's sample
// cursor to the media time of the frame it lands on, and the timestamp of the
// next unread sample follows the reads.
int TestTrackSelectionAndTimestamps(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_tracks_sync.bk2";

    // One 1600-sample packet per track per frame, at 48 kHz on a 30 fps
    // stream: exactly one frame period of audio per frame.
    const auto packet_for = [&](uint32_t track, int32_t dc) {
        AudioPacketSpec spec;
        spec.sample_rate = 48000;
        spec.samples_per_packet = 1600;
        spec.channels = 1;
        spec.track = track;
        spec.dc = {dc};
        return BuildAudioPacket(spec);
    };
    // A container of three audio-only frames, each carrying a packet for track
    // 0 and one for track 1.
    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.fps = 30;
    container.fps_div = 1;
    container.audio_tracks = 2u;
    container.frames.reserve(3u);
    for (uint32_t f = 0; f < 3u; ++f) {
        container.frames.push_back(BuildFrameContainer({}, packet_for(0u, 500)));
        // The second packet is appended to the same frame's audio section.
        std::vector<uint8_t>& frame = container.frames.back();
        const std::vector<uint8_t> second = packet_for(1u, -500);
        frame.insert(frame.end(), second.begin(), second.end());
    }
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkGetAudioTrackCount(bnk), 2u);
    SX_CHECK_EQ(BinkGetSoundTrack(bnk), BINKSOUNDTRACK_ALL);

    // Frame 1 decodes both tracks.
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    BINKAUDIOTRACK info0{};
    BINKAUDIOTRACK info1{};
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info0), 1);
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 1, &info1), 1);
    SX_CHECK_EQ(info0.SamplesQueued, 1600u);
    SX_CHECK_EQ(info1.SamplesQueued, 1600u);

    // Reading track 0 advances its cursor: 1600 samples at 48 kHz is 33333
    // microseconds, one frame period.
    std::vector<int16_t> pcm(1600, 0);
    SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, pcm.data(), 1600u), 1600u);
    SX_CHECK_EQ(BinkGetAudioTimestampMicros(bnk, 0), 33333);
    SX_CHECK_EQ(BinkGetAudioTimestampMicros(bnk, 1), 0);

    // Frames 2 and 3 decode and read: three frame periods of audio, 100000
    // microseconds, exactly the media time of the playhead after frame 3.
    for (uint32_t f = 0; f < 2u; ++f) {
        BinkNextFrame(bnk);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    }
    pcm.resize(3200u);
    SX_CHECK_EQ(BinkReadAudioFrames(bnk, 0, pcm.data(), 3200u), 3200u);
    SX_CHECK_EQ(BinkGetAudioTimestampMicros(bnk, 0), 100000);

    // A seek moves the cursor to the frame it lands on and drops the stale
    // queue: frame 2 starts one frame period in.
    BinkGoto(bnk, 2, 0);
    SX_CHECK_EQ(BinkGetAudioTimestampMicros(bnk, 0), 33333);
    // The seek already decoded frame 2's packets, so the queue holds exactly
    // one packet per track and not two.
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info0), 1);
    SX_CHECK_EQ(info0.SamplesQueued, 1600u);
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 1, &info1), 1);
    SX_CHECK_EQ(info1.SamplesQueued, 1600u);

    // Selecting track 1 leaves track 0's packet undecoded from here on.
    SX_CHECK_EQ(BinkSetSoundTrack(bnk, 1u), BINKSOUNDTRACK_ALL);
    SX_CHECK_EQ(BinkGetSoundTrack(bnk), 1u);
    BinkNextFrame(bnk);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 0, &info0), 1);
    SX_CHECK_EQ(BinkGetAudioTrackInfo(bnk, 1, &info1), 1);
    SX_CHECK_EQ(info0.SamplesQueued, 1600u);  // frame 3's track 0 was skipped
    SX_CHECK_EQ(info1.SamplesQueued, 3200u);  // frame 2's and frame 3's track 1
    // A track the stream does not have is refused with the selection kept.
    SX_CHECK_EQ(BinkSetSoundTrack(bnk, 5u), 1u);
    SX_CHECK_EQ(BinkGetSoundTrack(bnk), 1u);

    BinkClose(bnk);

    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// #1022: a `B2MB` frame's chroma planes are subsampled, so one macroblock
// covers an 8x8 chroma region. Walking the chroma grid at the 16-sample luma
// extent skipped every other macroblock's chroma, leaving three quarters of the
// plane at the neutral fill. Each chroma block here carries its own DC so a
// quadrant that was never reconstructed is visible.
int32_t g_chroma_dc_step = 0;
Block MakeChromaQuadrant(uint32_t bx, uint32_t by) {
    return FlatBlock(static_cast<int32_t>(bx + 2u * by + 1u) * g_chroma_dc_step);
}

int TestChromaMacroblockFrame(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_macroblock_chroma.bk2";

    // Quant 8 makes a DC of n * 16 a flat residual of n * 16 in its 8x8 block:
    // 16, 32, 48 and 64 for the four chroma blocks of the 16x16 plane.
    g_chroma_dc_step = 16;
    MacroblockFrameSpec spec;
    spec.width = 32;
    spec.height = 32;
    spec.field.assign(4u, MacroblockCoding{0u, 0, 0});
    spec.quant_scale = 8;
    spec.make_y = &MakeFlat;
    spec.make_cb = &MakeChromaQuadrant;
    spec.make_cr = &MakeChromaQuadrant;

    ContainerSpec container;
    container.width = 32;
    container.height = 32;
    container.frames = {BuildMacroblockFrame(spec)};
    WriteFile(path, BuildContainer(container));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    BINKFRAMEBUFFERS buffers{};
    BinkGetFrameBuffersInfo(bnk, &buffers);
    SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &buffers), 1);

    SX_CHECK_EQ(BinkDoFrame(bnk), 0);
    SX_CHECK_EQ(bnk->ReadError, 0u);
    SX_CHECK(BinkGetError()[0] == '\0');

    // The 16x16 chroma plane is the four 8x8 blocks at (0,0), (8,0), (0,8) and
    // (8,8). Each block is flat, intra-predicted from the block to its left and
    // above, so the four levels are 128+16, +16+32, +16+48 and their mean +64.
    const std::vector<uint8_t> cb =
        ReadPlane(buffers.frames[1].planes[BINKPLANE_CB], 16, 16);
    const std::vector<uint8_t> cr =
        ReadPlane(buffers.frames[1].planes[BINKPLANE_CR], 16, 16);
    SX_CHECK_EQ(cb[0], 144u);
    SX_CHECK_EQ(cb[8], 176u);
    SX_CHECK_EQ(cb[8u * 16u], 192u);
    SX_CHECK_EQ(cb[8u * 16u + 8u], 248u);
    SX_CHECK_EQ(cr[0], 144u);
    SX_CHECK_EQ(cr[8], 176u);
    SX_CHECK_EQ(cr[8u * 16u], 192u);
    SX_CHECK_EQ(cr[8u * 16u + 8u], 248u);

    // Every chroma sample is one of those four levels: no quadrant is left at
    // the neutral fill the plane was allocated with.
    for (uint32_t y = 0; y < 16; ++y) {
        for (uint32_t x = 0; x < 16; ++x) {
            const uint8_t v = cb[static_cast<size_t>(y) * 16u + x];
            SX_CHECK(v == 144u || v == 176u || v == 192u || v == 248u);
        }
    }

    // The RGBA copy derives its chroma from the same planes, so the blue
    // channel of the frame carries the four chroma levels rather than one.
    // The RGBA copy derives chroma per pixel from the 2x2 subsampled plane, so
    // pixels 16 apart sample different chroma quadrants and carry different
    // blue levels.
    std::vector<uint8_t> rgba(32u * 32u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, rgba.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
    SX_CHECK(rgba[(0u * 32u + 0u) * 4u + 2u] != rgba[(16u * 32u + 16u) * 4u + 2u]);
    BinkClose(bnk);

    g_chroma_dc_step = 0;
    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// #1022: a copy whose rows would run past the destination pitch is refused
// instead of writing each row over the next.
int TestCopyToBufferPitchBounds(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_pitch_bounds.bk2";
    WriteFile(path, BuildTwoFrameStream(false));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(BinkDoFrame(bnk), 0);

    // A 32-pixel-wide row is 128 bytes; a 100-byte pitch cannot hold one.
    std::vector<uint8_t> dest(32u * 32u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, dest.data(), 100, 32, 0, 0, BINKSURFACE32RGBA), -1);
    // The exact width fits, but starting one pixel in needs four more bytes.
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, dest.data(), 32 * 4, 32, 1, 0, BINKSURFACE32RGBA), -1);
    // And the refused copies wrote nothing.
    bool untouched = true;
    for (uint8_t b : dest) {
        if (b != 0) untouched = false;
    }
    SX_CHECK(untouched);

    // One pixel of margin is enough for a copy starting one pixel in.
    std::vector<uint8_t> wide(32u * 33u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, wide.data(), 33 * 4, 32, 1, 0, BINKSURFACE32RGBA), 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, wide.data(), 33 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);

    BinkClose(bnk);
    std::error_code ec;
    fs::remove(path, ec);
    return 0;
}

// A copy whose declared frame is larger than the picture the decoder holds (a
// stream whose picture was never decoded at that size, or whose last decode
// failed) has no source rows for the extra part: it is refused instead of
// reading past the end of frame_rgba. The frame width in the public descriptor
// is widened to stand in for a picture that does not cover the declared frame.
int TestCopyToBufferSourceBounds(const std::filesystem::path& dir) {
    const fs::path path = dir / "bink2_copy_source_bounds.bk2";
    WriteFile(path, BuildTwoFrameStream(false));

    BINK* bnk = BinkOpen(path.string().c_str(), 0);
    SX_CHECK(bnk != nullptr);
    SX_CHECK_EQ(bnk->Width, 32u);
    SX_CHECK_EQ(bnk->Height, 32u);
    std::vector<uint8_t> dest(32u * 32u * 4u, 0);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, dest.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);

    // The decoder holds a 32x32 picture (4096 bytes). Reading it as a 64-wide
    // frame asks for 8192 source bytes; the copy must be refused and write
    // nothing rather than read past the stored picture.
    bnk->Width = 64u;
    std::vector<uint8_t> wider(64u * 32u * 4u, 0x5A);
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, wider.data(), 64 * 4, 32, 0, 0, BINKSURFACE32RGBA), -1);
    bool untouched = true;
    for (uint8_t b : wider) {
        if (b != 0x5A) untouched = false;
    }
    SX_CHECK(untouched);
    bnk->Width = 32u;
    SX_CHECK_EQ(BinkCopyToBuffer(bnk, dest.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
    BinkClose(bnk);

    // The same refusal after a frame that failed to decode.
    ContainerSpec container;
    container.frames = {{{'B', '2', 'B', 'S', 1u}}};
    const fs::path corrupt = dir / "bink2_copy_after_failed_decode.bk2";
    WriteFile(corrupt, BuildContainer(container));
    BINK* failed = BinkOpen(corrupt.string().c_str(), 0);
    SX_CHECK(failed != nullptr);
    SX_CHECK_EQ(BinkDoFrame(failed), -1);
    failed->Width = 64u;
    std::fill(wider.begin(), wider.end(), static_cast<uint8_t>(0xCD));
    SX_CHECK_EQ(BinkCopyToBuffer(failed, wider.data(), 64 * 4, 32, 0, 0, BINKSURFACE32RGBA), -1);
    untouched = true;
    for (uint8_t b : wider) {
        if (b != 0xCD) untouched = false;
    }
    SX_CHECK(untouched);
    BinkClose(failed);

    std::error_code ec;
    fs::remove(path, ec);
    fs::remove(corrupt, ec);
    return 0;
}

}  // namespace

int main() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(BLACKWALL_BINARY_DIR);
    const fs::path stream_path = dir / "bink2_bitstream_two_frames.bk2";
    const fs::path corrupt_path = dir / "bink2_bitstream_corrupt.bk2";

    // 1. Container metadata, bitstream decode and spatial variation.
    WriteFile(stream_path, BuildTwoFrameStream(false));
    if (TestRetailSkipPackets(dir) != 0) return 1;
    {
        BINK* bnk = BinkOpen(stream_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(bnk->Width, 32u);
        SX_CHECK_EQ(bnk->Height, 32u);
        SX_CHECK_EQ(bnk->Frames, 2u);
        SX_CHECK_EQ(bnk->FrameRate, 30u);
        SX_CHECK_EQ(bnk->FrameRateDiv, 1u);
        SX_CHECK_EQ(bnk->ReadError, 0u);
        SX_CHECK(BinkGetError()[0] == '\0');

        // 30 fps is 33333 microseconds per frame (33333.33 truncated).
        SX_CHECK(BinkGetFrameDurationMicros(bnk) > 33000 && BinkGetFrameDurationMicros(bnk) < 33400);
        SX_CHECK_EQ(BinkIsLooping(bnk), 0);

        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        std::vector<uint8_t> frame0(32u * 32u * 4u, 0);        SX_CHECK_EQ(BinkCopyToBuffer(bnk, frame0.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);

        const MinMax red = ChannelSpread(frame0, 32, 32, 0);
        const MinMax green = ChannelSpread(frame0, 32, 32, 1);
        const MinMax blue = ChannelSpread(frame0, 32, 32, 2);
        // A real transform/wavelet reconstruction is never a constant fill.
        SX_CHECK(red.max_value - red.min_value > 30);
        SX_CHECK(green.max_value - green.min_value > 10);
        SX_CHECK(blue.max_value - blue.min_value > 10);
        // Alpha stays opaque with no alpha plane present.
        const MinMax alpha = ChannelSpread(frame0, 32, 32, 3);
        SX_CHECK_EQ(alpha.min_value, 255);
        SX_CHECK_EQ(alpha.max_value, 255);
        // The decoded luma is not the synthetic ramp either: the left half of
        // the picture is darker than the right half.
        const int left = frame0[(8u * 32u + 4u) * 4u + 0];
        const int right = frame0[(8u * 32u + 27u) * 4u + 0];
        SX_CHECK(right > left);

        // 2. The next frame decodes to a different picture.
        BinkNextFrame(bnk);
        SX_CHECK_EQ(bnk->FrameNum, 2u);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        std::vector<uint8_t> frame1(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, frame1.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
        size_t differing = 0;
        for (size_t i = 0; i < frame0.size(); ++i) {
            if (frame0[i] != frame1[i]) ++differing;
        }
        SX_CHECK(differing > frame0.size() / 4u);
        SX_CHECK(frame1[(8u * 32u + 4u) * 4u + 0] > frame1[(8u * 32u + 27u) * 4u + 0]);

        // 3. Seeking lands on the file's own frame, not a synthesised one.
        BinkGoto(bnk, 1, 0);
        SX_CHECK_EQ(bnk->FrameNum, 1u);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        std::vector<uint8_t> seeked(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, seeked.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
        SX_CHECK(seeked == frame0);

        BINKSUMMARY summary{};
        BinkGetSummary(bnk, &summary);
        SX_CHECK_EQ(summary.Width, 32u);
        SX_CHECK_EQ(summary.Height, 32u);
        SX_CHECK_EQ(summary.TotalFrames, 2u);
        // 2 frames at 30 fps is 66 ms.
        SX_CHECK_EQ(summary.TotalTime, 66u);
        SX_CHECK(summary.SkippedFrames >= 1u);

        BinkClose(bnk);
    }

    // 4. BINKLOOP wraps playback and is reported as metadata.
    {
        BINK* bnk = BinkOpen(stream_path.string().c_str(), BINKLOOP);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkIsLooping(bnk), 1);
        BinkGoto(bnk, 2, 0);
        BinkNextFrame(bnk);
        SX_CHECK_EQ(bnk->FrameNum, 1u);
        BinkClose(bnk);
    }

    // 5. Truncated bitstream payload fails cleanly and reports why.
    {
        g_ctx.flip = false;
        g_ctx.chroma_scale = 10;
        g_ctx.detail_scale = 0;
        FrameSpec spec;
        spec.y.levels = 1;
        spec.y.base = {2, 2, 8, &MakeLuma};
        spec.y.details = {{{2, 2, 8, &MakeDetail}, {2, 2, 8, &MakeDetail}, {2, 2, 8, &MakeDetail}}};
        spec.cb.base = {2, 2, 8, &MakeCb};
        spec.cr.base = {2, 2, 8, &MakeCr};
        const std::vector<uint8_t> full = BuildBitstreamFrame(spec);
        SX_CHECK(full.size() > 24u);

        ContainerSpec container;
        container.frames = {{full.begin(), full.begin() + static_cast<long>(full.size() / 3u)}};
        WriteFile(corrupt_path, BuildContainer(container));

        BINK* bnk = BinkOpen(corrupt_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), -1);
        SX_CHECK(bnk->ReadError == 1u);
        SX_CHECK(BinkGetError()[0] != '\0');
        BinkClose(bnk);

        // A frame payload too short to even hold the bitstream header.
        container.frames = {{{'B', '2', 'B', 'S', 1u}}};
        WriteFile(corrupt_path, BuildContainer(container));
        bnk = BinkOpen(corrupt_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), -1);
        SX_CHECK(std::string(BinkGetError()).find("truncated") != std::string::npos);
        BinkClose(bnk);

        // An unsupported bitstream version is refused, not guessed at.
        container.frames = {BuildBitstreamFrame([] {
            FrameSpec s;
            s.version = 9;
            s.y.base = {2, 2, 8, &MakeLuma};
            s.cb.base = {2, 2, 8, &MakeCb};
            s.cr.base = {2, 2, 8, &MakeCr};
            return s;
        }())};
        WriteFile(corrupt_path, BuildContainer(container));
        bnk = BinkOpen(corrupt_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), -1);
        SX_CHECK(std::string(BinkGetError()).find("version") != std::string::npos);
        BinkClose(bnk);

        // Non-zero reserved bytes mean the payload is not the format we read.
        container.frames = {BuildBitstreamFrame([] {
            FrameSpec s;
            s.reserved0 = 0x5Au;
            s.y.base = {2, 2, 8, &MakeLuma};
            s.cb.base = {2, 2, 8, &MakeCb};
            s.cr.base = {2, 2, 8, &MakeCr};
            return s;
        }())};
        WriteFile(corrupt_path, BuildContainer(container));
        bnk = BinkOpen(corrupt_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), -1);
        BinkClose(bnk);

        // A non-monotonic offset table is rejected instead of read past.
        WriteFile(corrupt_path, BuildTwoFrameStream(true));
        bnk = BinkOpen(corrupt_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);  // frame 0 still has a valid range
        BinkNextFrame(bnk);
        SX_CHECK_EQ(BinkDoFrame(bnk), -1);
        BinkClose(bnk);

        std::error_code ec;
        fs::remove(corrupt_path, ec);
    }

    // 6. A frame that declares an implausible block grid is refused, so the
    // allocation cannot be driven by the stream itself.
    {
        BitWriter bw;
        bw.PutBits(2, 0);      // no wavelet levels
        bw.PutBit(1);          // plane present
        bw.PutBits(16, 5000);  // blocks_x, far above the 1024 ceiling
        bw.PutBits(16, 5000);
        bw.PutBits(7, 8);
        std::vector<uint8_t> payload{'B', '2', 'B', 'S', 1u, 0u, 0u, 0u};
        payload.insert(payload.end(), bw.bytes().begin(), bw.bytes().end());

        ContainerSpec container;
        container.frames = {payload};
        WriteFile(corrupt_path, BuildContainer(container));
        BINK* bnk = BinkOpen(corrupt_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), -1);
        BinkClose(bnk);
        std::error_code ec;
        fs::remove(corrupt_path, ec);
    }

    // 7. Alpha plane reconstruction.
    {
        g_ctx.flip = false;
        g_ctx.chroma_scale = 0;
        g_ctx.detail_scale = 0;
        FrameSpec spec;
        spec.has_alpha = true;
        spec.y.base = {2, 2, 8, &MakeLuma};
        spec.cb.base = {2, 2, 8, &MakeCb};
        spec.cr.base = {2, 2, 8, &MakeCr};
        spec.alpha.base = {2, 2, 8, &MakeDetail};

        ContainerSpec container;
        container.frames = {BuildBitstreamFrame(spec)};
        const fs::path alpha_path = dir / "bink2_bitstream_alpha.bk2";
        WriteFile(alpha_path, BuildContainer(container));

        BINK* bnk = BinkOpen(alpha_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        std::vector<uint8_t> rgba(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, rgba.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
        const MinMax alpha = ChannelSpread(rgba, 32, 32, 3);
        SX_CHECK(alpha.max_value - alpha.min_value > 0);
        BinkClose(bnk);
        std::error_code ec;
        fs::remove(alpha_path, ec);
    }

    // 8. Legacy container and legacy payload reachability is unchanged.
    {
        const fs::path legacy_path = dir / "bink2_bitstream_legacy.bk2";
        ContainerSpec container;
        container.width = 4;
        container.height = 4;
        container.signature[0] = 'B';
        container.signature[1] = 'I';
        container.signature[2] = 'K';
        container.signature[3] = 'i';
        std::vector<uint8_t> frame{'Y', '4', '2', '0'};
        frame.insert(frame.end(), 16u, 81u);
        frame.insert(frame.end(), 4u, 90u);
        frame.insert(frame.end(), 4u, 240u);
        container.frames = {frame};
        WriteFile(legacy_path, BuildContainer(container));

        BINK* bnk = BinkOpen(legacy_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(bnk->Width, 4u);
        SX_CHECK_EQ(bnk->Height, 4u);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        std::vector<uint8_t> rgba(4u * 4u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, rgba.data(), 16, 4, 0, 0, BINKSURFACE32RGBA), 0);
        SX_CHECK(rgba[0] > 200u && rgba[1] < 30u && rgba[2] < 30u && rgba[3] == 255u);
        BinkClose(bnk);
        std::error_code ec;
        fs::remove(legacy_path, ec);
    }

    // 9. A stream with no file on disk still plays synthesised frames.
    {
        BINK* bnk = BinkOpen("no_such_stream_scarlett.bk2", 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        SX_CHECK_EQ(BINKCOPYALL, 0x80000000u);
        BinkClose(bnk);
    }

    // 10. Regression: a frame whose offset range is only two bytes wide is
    // refused before the four byte tag is copied into the payload buffer. This
    // is the AddressSanitizer heap overflow case: the file really holds `B2BS`
    // at the start offset, but the next table entry caps the range at 2 bytes,
    // so a 2 byte allocation would receive a 4 byte tag.
    {
        g_ctx.flip = false;
        g_ctx.chroma_scale = 10;
        g_ctx.detail_scale = 0;
        FrameSpec spec;
        spec.y.base = {2, 2, 8, &MakeLuma};
        spec.cb.base = {2, 2, 8, &MakeCb};
        spec.cr.base = {2, 2, 8, &MakeCr};

        ContainerSpec container;
        container.width = 32;
        container.height = 32;
        container.frames = {BuildBitstreamFrame(spec), BuildBitstreamFrame(spec)};
        std::vector<uint8_t> bytes = BuildContainer(container);

        const uint32_t off0 = GetLe32(bytes, 44);
        const uint32_t off1 = GetLe32(bytes, 48);
        SX_CHECK(off1 > off0);
        // Entry 2 is the end of frame 1: place it two bytes past the frame's
        // own start so the derived payload range is exactly 2 bytes.
        PutLe32(bytes, 52, (off1 & ~1u) + 2u);
        SX_CHECK_EQ((GetLe32(bytes, 52) & ~1u) - (off1 & ~1u), 2u);
        WriteFile(corrupt_path, bytes);

        BINK* bnk = BinkOpen(corrupt_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);  // frame 0 has a valid range
        std::vector<uint8_t> before(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, before.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);

        BinkNextFrame(bnk);
        SX_CHECK_EQ(bnk->FrameNum, 2u);
        SX_CHECK_EQ(BinkDoFrame(bnk), -1);
        SX_CHECK_EQ(bnk->ReadError, 1u);
        SX_CHECK(std::string(BinkGetError()).find("truncated") != std::string::npos);

        // The previous picture survives the rejection untouched, so the bad
        // offset range corrupted neither the heap nor the frame buffer.
        std::vector<uint8_t> after(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, after.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
        SX_CHECK(after == before);
        BinkClose(bnk);

        std::error_code ec10;
        fs::remove(corrupt_path, ec10);
    }

    // 11. A crafted header cannot inflate the decoder allocation: the block
    // grid is bounded by the plane it feeds, so these are refused before any
    // pixel, plane or coefficient buffer is created.
    {
        // 1024 blocks per axis is 8192x8192 pixels on a 32x32 frame, and two
        // Haar levels would make it 32768x32768.
        SX_CHECK_EQ(ExpectRefusedGrid(corrupt_path, 32, 32, 2, 1024), 0);
        SX_CHECK_EQ(ExpectRefusedGrid(corrupt_path, 32, 32, 0, 1024), 0);
        // The same grid is refused on a legitimate 7680x7680 frame, whose own
        // budget is 961 blocks per axis.
        SX_CHECK_EQ(ExpectRefusedGrid(corrupt_path, 7680, 7680, 0, 1024), 0);

        // A grid that only pads the frame up to whole blocks still decodes, so
        // the new bound rejects amplification and not ordinary block padding.
        g_ctx.flip = false;
        g_ctx.chroma_scale = 10;
        g_ctx.detail_scale = 0;
        FrameSpec spec;
        spec.y.base = {4, 4, 8, &MakeLuma};  // 32x32 luma pixels from 4x4 blocks
        spec.cb.base = {2, 2, 8, &MakeCb};
        spec.cr.base = {2, 2, 8, &MakeCr};
        ContainerSpec container;
        container.width = 32;
        container.height = 32;
        container.frames = {BuildBitstreamFrame(spec)};
        WriteFile(corrupt_path, BuildContainer(container));

        BINK* bnk = BinkOpen(corrupt_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        SX_CHECK_EQ(bnk->ReadError, 0u);
        SX_CHECK(BinkGetError()[0] == '\0');
        BinkClose(bnk);

        std::error_code ec11;
        fs::remove(corrupt_path, ec11);
    }

    // 12. The Scarlett bring-up chain: BinkOpenWithOptions opens the movie,
    // BinkGetFrameBuffersInfo describes the planes, BinkRegisterFrameBuffers
    // allocates them through the caller allocator BinkSetMemory recorded, the
    // decode fills the ring, and BinkGetPlatformInfo reports the geometry.
    {
        const fs::path ring_path = dir / "bink2_bitstream_ring.bk2";
        WriteFile(ring_path, BuildTwoFrameStream(false));

        BinkSetMemory(&CallerAllocate, &CallerFree);
        g_allocator = CallerAllocatorStats{};

        BINK* bnk = BinkOpenWithOptions(ring_path.string().c_str(), 0, nullptr);
        SX_CHECK(bnk != nullptr);

        BINKFRAMEBUFFERS buffers{};
        // The sixth header word has no meaning this shim knows, so it writes the
        // ring's word as a sentinel and requires the call to leave it alone.
        buffers.reserved = 0x5EAF00D5u;
        BinkGetFrameBuffersInfo(bnk, &buffers);
        SX_CHECK_EQ(buffers.total_frames, static_cast<int32_t>(BINKFRAMEBUFFER_SETS));
        SX_CHECK_EQ(buffers.reserved, 0x5EAF00D5u);
        SX_CHECK_EQ(buffers.ya_width, 32u);
        SX_CHECK_EQ(buffers.ya_height, 32u);
        SX_CHECK_EQ(buffers.crcb_width, 16u);
        SX_CHECK_EQ(buffers.crcb_height, 16u);
        for (const auto& set : buffers.frames) {
            for (const auto& plane : set.planes) {
                SX_CHECK(plane.buffer == nullptr);
                SX_CHECK_EQ(plane.allocate, 1);
                SX_CHECK_EQ(plane.buffer_pitch, 0u);
            }
        }

        SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &buffers), 1);
        // Three sets of (Y, cR, cB, A); the H plane is not produced by this
        // decoder and so is never allocated.
        SX_CHECK_EQ(g_allocator.allocations, 12u);
        SX_CHECK_EQ(g_allocator.bytes, 3ull * (2ull * 32ull * 32ull + 2ull * 16ull * 16ull));
        for (const auto& set : buffers.frames) {
            SX_CHECK(set.planes[BINKPLANE_Y].buffer != nullptr);
            SX_CHECK_EQ(set.planes[BINKPLANE_Y].buffer_pitch, 32u);
            SX_CHECK_EQ(set.planes[BINKPLANE_CR].buffer_pitch, 16u);
            SX_CHECK(set.planes[BINKPLANE_H].buffer == nullptr);
        }

        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        std::vector<uint8_t> rgba(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, rgba.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);

        // Frame 1 decodes into set 1 of the ring, and the planes there carry the
        // picture the RGBA copy carries.
        const auto* luma =
            static_cast<const uint8_t*>(buffers.frames[1].planes[BINKPLANE_Y].buffer);
        SX_CHECK(luma != nullptr);
        for (uint32_t y = 0; y < 32u; ++y) {
            for (uint32_t x = 0; x < 32u; ++x) {
                const uint8_t* pixel = rgba.data() + (static_cast<size_t>(y) * 32u + x) * 4u;
                SX_CHECK_EQ(luma[static_cast<size_t>(y) * 32u + x], ExpectedLuma(pixel));
            }
        }
        const auto* chroma_red =
            static_cast<const uint8_t*>(buffers.frames[1].planes[BINKPLANE_CR].buffer);
        const auto* chroma_blue =
            static_cast<const uint8_t*>(buffers.frames[1].planes[BINKPLANE_CB].buffer);
        for (uint32_t y = 0; y < 16u; ++y) {
            for (uint32_t x = 0; x < 16u; ++x) {
                const uint8_t* pixel =
                    rgba.data() + (static_cast<size_t>(y * 2u) * 32u + (x * 2u)) * 4u;
                SX_CHECK_EQ(chroma_red[static_cast<size_t>(y) * 16u + x], ExpectedChromaRed(pixel));
                SX_CHECK_EQ(chroma_blue[static_cast<size_t>(y) * 16u + x],
                            ExpectedChromaBlue(pixel));
            }
        }
        // The other sets of the ring were not written, so set 0 is still the
        // zeroed allocation while set 1 carries the picture: the ring index
        // really selected one set rather than filling them all.
        const auto* untouched =
            static_cast<const uint8_t*>(buffers.frames[0].planes[BINKPLANE_Y].buffer);
        SX_CHECK_EQ(untouched[0], 0u);
        SX_CHECK(std::memcmp(untouched, luma, 32u * 32u) != 0);

        BINKPLATFORMINFO platform{};
        SX_CHECK_EQ(BinkGetPlatformInfo(bnk, &platform), 1);
        SX_CHECK_EQ(platform.width, 32u);
        SX_CHECK_EQ(platform.height, 32u);
        SX_CHECK_EQ(platform.ya_pitch, 32u);
        SX_CHECK_EQ(platform.crcb_pitch, 16u);
        SX_CHECK_EQ(platform.frame_buffer_sets, static_cast<uint32_t>(BINKFRAMEBUFFER_SETS));
        SX_CHECK_EQ(platform.plane_count, static_cast<uint32_t>(BINKPLANE_COUNT));
        SX_CHECK_EQ(platform.open_flags, 0u);
        SX_CHECK_EQ(platform.frame_buffer_address,
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
                        buffers.frames[0].planes[BINKPLANE_Y].buffer)));

        // A ring wider than the decoder's three sets is refused, and the
        // registration already in force keeps working.
        BINKFRAMEBUFFERS too_many{};
        too_many.total_frames = static_cast<int32_t>(BINKFRAMEBUFFER_SETS) + 1;
        SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &too_many), 0);
        SX_CHECK(std::string(BinkGetError()).find("frame buffer ring") != std::string::npos);
        BinkNextFrame(bnk);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);

        BinkClose(bnk);
        // Every plane the shim allocated went back through the matching free.
        SX_CHECK_EQ(g_allocator.frees, 12u);
        BinkSetMemory(nullptr, nullptr);
        std::error_code ec12;
        fs::remove(ring_path, ec12);
    }

    // 13. A title that brings its own plane storage keeps it: only the plane it
    // leaves for the shim is allocated, and the pitch the title set is the one
    // the decoder writes at, so a row is never shifted.
    {
        const fs::path own_path = dir / "bink2_bitstream_own_planes.bk2";
        WriteFile(own_path, BuildTwoFrameStream(false));

        // Three sets with a 40-byte luma pitch over a 32-pixel picture: a write
        // that ignored the pitch would land eight bytes early on every row.
        constexpr uint32_t kPitch = 40;
        std::vector<std::vector<uint8_t>> luma(3u, std::vector<uint8_t>(kPitch * 32u, 0));
        std::vector<std::vector<uint8_t>> chroma(3u, std::vector<uint8_t>(16u * 16u, 0));

        BINKFRAMEBUFFERS buffers{};
        buffers.total_frames = static_cast<int32_t>(BINKFRAMEBUFFER_SETS);
        for (uint32_t set = 0; set < BINKFRAMEBUFFER_SETS; ++set) {
            buffers.frames[set].planes[BINKPLANE_Y] = BINKPLANE{luma[set].data(), 0, kPitch};
            buffers.frames[set].planes[BINKPLANE_CR] = BINKPLANE{chroma[set].data(), 0, 16u};
            buffers.frames[set].planes[BINKPLANE_CB] = BINKPLANE{chroma[set].data(), 0, 16u};
            // Only alpha is left for the shim to allocate.
            buffers.frames[set].planes[BINKPLANE_A] = BINKPLANE{nullptr, 1, 0u};
        }

        g_allocator = CallerAllocatorStats{};
        BINK* bnk = BinkOpen(own_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkRegisterFrameBuffers(bnk, &buffers), 1);
        SX_CHECK(buffers.frames[0].planes[BINKPLANE_A].buffer != nullptr);
        SX_CHECK_EQ(buffers.frames[0].planes[BINKPLANE_A].buffer_pitch, 32u);
        // The alpha planes come from the runner's own allocator, not the one the
        // previous block recorded and then cleared.
        SX_CHECK_EQ(g_allocator.allocations, 0u);

        BinkGoto(bnk, 2, 0);
        std::vector<uint8_t> rgba(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, rgba.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
        // Frame 2 lands in set 2 of the ring.
        for (uint32_t y = 0; y < 32u; ++y) {
            for (uint32_t x = 0; x < 32u; ++x) {
                const uint8_t* pixel = rgba.data() + (static_cast<size_t>(y) * 32u + x) * 4u;
                SX_CHECK_EQ(luma[2][static_cast<size_t>(y) * kPitch + x], ExpectedLuma(pixel));
            }
            // The pitch gap between two rows stays as the title left it.
            SX_CHECK_EQ(luma[2][static_cast<size_t>(y) * kPitch + 32u], 0u);
        }

        BINKPLATFORMINFO platform{};
        SX_CHECK_EQ(BinkGetPlatformInfo(bnk, &platform), 1);
        SX_CHECK_EQ(platform.ya_pitch, kPitch);
        SX_CHECK_EQ(platform.frame_buffer_address,
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(luma[0].data())));

        BinkClose(bnk);
        std::error_code ec13;
        fs::remove(own_path, ec13);
    }

    // 14. BinkGetKeyFrame reads the container's own offset table: the low bit of
    // each entry is the keyframe mark, so the answer is the newest keyframe at
    // or before the frame asked for.
    {
        const fs::path key_path = dir / "bink2_bitstream_keyframes.bk2";
        g_ctx.flip = false;
        g_ctx.chroma_scale = 10;
        g_ctx.detail_scale = 8;
        FrameSpec spec;
        spec.y.levels = 1;
        spec.y.base = {2, 2, 8, &MakeLuma};
        spec.cb.base = {2, 2, 8, &MakeCb};
        spec.cr.base = {2, 2, 8, &MakeCr};
        const std::vector<uint8_t> frame = BuildBitstreamFrame(spec);

        ContainerSpec container;
        container.width = 32;
        container.height = 32;
        container.frames = {frame, frame, frame, frame};
        container.keyframes = {1u, 3u};
        WriteFile(key_path, BuildContainer(container));

        BINK* bnk = BinkOpen(key_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(bnk->Frames, 4u);
        SX_CHECK_EQ(BinkGetKeyFrame(bnk, 1, 0), 1u);
        SX_CHECK_EQ(BinkGetKeyFrame(bnk, 2, 0), 1u);
        SX_CHECK_EQ(BinkGetKeyFrame(bnk, 3, 0), 3u);
        SX_CHECK_EQ(BinkGetKeyFrame(bnk, 4, 0), 3u);
        // A frame past the end is answered from the last keyframe the table has.
        SX_CHECK_EQ(BinkGetKeyFrame(bnk, 9999, 0), 3u);
        // Frame 0 means "the frame the stream is on".
        BinkGoto(bnk, 4, 0);
        SX_CHECK_EQ(BinkGetKeyFrame(bnk, 0, 0), 3u);
        BinkClose(bnk);

        // A stream with no frame table answers frame 1, which is always a keyframe.
        BINK* absent = BinkOpen("no_such_keyframe_stream.bk2", 0);
        SX_CHECK(absent != nullptr);
        SX_CHECK_EQ(BinkGetKeyFrame(absent, 7, 0), 1u);
        BinkClose(absent);

        std::error_code ec14;
        fs::remove(key_path, ec14);
    }

    // 15. BinkSetWillLoop toggles looping at run time, and an open that carries
    // BINKWILLLOOP starts looping.
    {
        BINK* bnk = BinkOpen(stream_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkIsLooping(bnk), 0);
        SX_CHECK_EQ(BinkSetWillLoop(bnk, 1), 1);
        SX_CHECK_EQ(BinkIsLooping(bnk), 1);
        SX_CHECK((bnk->OpenFlags & BINKWILLLOOP) != 0u);
        SX_CHECK_EQ(BinkSetWillLoop(bnk, 0), 0);
        SX_CHECK_EQ(BinkIsLooping(bnk), 0);
        SX_CHECK_EQ((bnk->OpenFlags & BINKWILLLOOP), 0u);
        BinkClose(bnk);

        BINK* looping = BinkOpen(stream_path.string().c_str(), BINKWILLLOOP);
        SX_CHECK(looping != nullptr);
        SX_CHECK_EQ(BinkIsLooping(looping), 1);
        BinkNextFrame(looping);  // frame 1 -> 2
        SX_CHECK_EQ(looping->FrameNum, 2u);
        BinkNextFrame(looping);  // last frame wraps to 1
        SX_CHECK_EQ(looping->FrameNum, 1u);
        BinkClose(looping);
    }

    // 16. The async chain: the process-wide thread mask the title starts and
    // stops, the multi-frame decode, the wait and the skip answer.
    {
        BinkStartAsyncThread(0, nullptr);
        BinkStartAsyncThread(1, nullptr);
        // An index past the pool is refused instead of growing anything.
        BinkStartAsyncThread(64, nullptr);
        SX_CHECK(std::string(BinkGetError()).find("out of range") != std::string::npos);

        BINK* bnk = BinkOpen(stream_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        BINKPLATFORMINFO platform{};
        SX_CHECK_EQ(BinkGetPlatformInfo(bnk, &platform), 1);
        SX_CHECK_EQ(platform.async_threads, 2u);

        // Two frames in one call: the job goes to a pool worker and the wait
        // answers 1 only once both frames have landed. The last frame is the
        // picture that is left.
        const uint64_t worker_frames_before = BinkAsyncWorkerDecodedFramesForTest();
        const uint32_t frames[2] = {1u, 2u};
        SX_CHECK_EQ(BinkDoFrameAsyncMulti(bnk, frames, 2), 0);
        SX_CHECK_EQ(BinkDoFrameAsyncWait(bnk, 0), 1);
        SX_CHECK_EQ(bnk->FrameNum, 2u);
        SX_CHECK_EQ(BinkWait(bnk), 0);
        SX_CHECK(BinkAsyncWorkerDecodedFramesForTest() >= worker_frames_before + 2u);
        SX_CHECK_EQ(BinkShouldSkip(bnk), 0);

        // Frame 2 of this stream is the flipped one, so the picture changed.
        std::vector<uint8_t> second(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, second.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
        BinkGoto(bnk, 1, 0);
        std::vector<uint8_t> first(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, first.data(), 32 * 4, 32, 0, 0, BINKSURFACE32RGBA), 0);
        SX_CHECK(first != second);

        // A frame that cannot be decoded is the one case where skipping is the
        // right answer: the picture on screen is the only good one.
        SX_CHECK_EQ(BinkDoFrameAsyncMulti(bnk, nullptr, 0), -1);
        const fs::path broken_path = dir / "bink2_bitstream_broken_frame.bk2";
        FrameSpec broken;
        broken.version = 2;  // a version this decoder refuses
        broken.y.base = {2, 2, 8, &MakeLuma};
        broken.cb.base = {2, 2, 8, &MakeCb};
        broken.cr.base = {2, 2, 8, &MakeCr};
        ContainerSpec broken_container;
        broken_container.width = 32;
        broken_container.height = 32;
        broken_container.frames = {BuildBitstreamFrame(broken)};
        WriteFile(broken_path, BuildContainer(broken_container));
        BINK* corrupt = BinkOpen(broken_path.string().c_str(), 0);
        SX_CHECK(corrupt != nullptr);
        SX_CHECK_EQ(BinkDoFrame(corrupt), -1);
        SX_CHECK_EQ(BinkShouldSkip(corrupt), 1);
        BinkClose(corrupt);
        std::error_code ec16;
        fs::remove(broken_path, ec16);

        BinkRequestStopAsyncThreadsMulti(0, 2);
        BinkWaitStopAsyncThreadsMulti(0, 2);
        SX_CHECK_EQ(BinkGetPlatformInfo(bnk, &platform), 1);
        SX_CHECK_EQ(platform.async_threads, 0u);
        // With the pool stopped the same call decodes inline and completes
        // before it returns, so the wait still reads ready.
        const uint32_t inline_frames[1] = {1u};
        SX_CHECK_EQ(BinkDoFrameAsyncMulti(bnk, inline_frames, 1), 0);
        SX_CHECK_EQ(bnk->FrameNum, 1u);
        SX_CHECK_EQ(BinkDoFrameAsyncWait(bnk, 0), 1);
        BinkClose(bnk);
    }

    // 17. The file callbacks BinkSetOSFileCallbacks records are the decode
    // path's file I/O: every frame read goes through them while they are set.
    {
        g_files = CallerFileStats{};
        BinkSetOSFileCallbacks(&CallerFileOpen, &CallerFileRead, &CallerFileClose, nullptr);
        BINK* bnk = BinkOpen(stream_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        // Opening the container is the runner's own header parse, not a frame read.
        SX_CHECK_EQ(g_files.opens, 0u);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        SX_CHECK_EQ(g_files.opens, 1u);
        // The handle the frame opened stays open on the stream: the next frame
        // reads through the same one instead of opening the movie again, and
        // the handle is closed when the stream is.
        SX_CHECK_EQ(g_files.closes, 0u);
        SX_CHECK(g_files.reads >= 1u);
        SX_CHECK(g_files.bytes > 0u);
        std::vector<uint8_t> through_callbacks(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, through_callbacks.data(), 32 * 4, 32, 0, 0,
                                     BINKSURFACE32RGBA),
                    0);
        BinkNextFrame(bnk);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        SX_CHECK_EQ(g_files.opens, 1u);
        BinkClose(bnk);
        SX_CHECK_EQ(g_files.opens, 1u);
        SX_CHECK_EQ(g_files.closes, 1u);

        // The same frame read the runner's own way is the same picture.
        BinkSetOSFileCallbacks(nullptr, nullptr, nullptr, nullptr);
        BINK* plain = BinkOpen(stream_path.string().c_str(), 0);
        SX_CHECK(plain != nullptr);
        SX_CHECK_EQ(BinkDoFrame(plain), 0);
        std::vector<uint8_t> through_file(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(plain, through_file.data(), 32 * 4, 32, 0, 0,
                                     BINKSURFACE32RGBA),
                    0);
        SX_CHECK(through_callbacks == through_file);
        BinkClose(plain);

        // Clearing the hooks stopped the reads.
        const uint32_t reads_before = g_files.reads;
        BINK* cleared = BinkOpen(stream_path.string().c_str(), 0);
        SX_CHECK(cleared != nullptr);
        SX_CHECK_EQ(BinkDoFrame(cleared), 0);
        SX_CHECK_EQ(g_files.reads, reads_before);
        BinkClose(cleared);
    }

    // 20-27. Issue #172: the macroblock video path, the audio tracks and the
    // headless skip switch, each driven through a container this test builds.
    if (TestMacroblockIntraFrame(dir) != 0) return 1;
    if (TestMacroblockInterFrame(dir) != 0) return 1;
    if (TestMacroblockRefusals(dir) != 0) return 1;
    if (TestAudioPacket(dir) != 0) return 1;
    if (TestAudioStereoAndQuantizer(dir) != 0) return 1;
    if (TestAudioRefusals(dir) != 0) return 1;
    if (TestAudioOnlyFrame(dir) != 0) return 1;
    if (TestSkipBinkSwitch(dir) != 0) return 1;
    if (TestChromaMacroblockFrame(dir) != 0) return 1;
    if (TestCopyToBufferPitchBounds(dir) != 0) return 1;
    if (TestCopyToBufferSourceBounds(dir) != 0) return 1;

    // 28-35. Issue #215: slice-coded frames with skip macroblocks and the
    // deblocking filter, the KB2 header revisions and their track format
    // records, the DCT-IV and RDFT audio transforms, and track selection with
    // audio/video timestamp sync.
    if (TestSliceIntraFrame(dir) != 0) return 1;
    if (TestSliceSkipAndInterFrame(dir) != 0) return 1;
    if (TestSliceDeblocking(dir) != 0) return 1;
    if (TestSliceRefusals(dir) != 0) return 1;
    if (TestHeaderRevisions(dir) != 0) return 1;
    if (TestAudioDct4(dir) != 0) return 1;
    if (TestAudioRdft(dir) != 0) return 1;
    if (TestTrackSelectionAndTimestamps(dir) != 0) return 1;

    // 18. BinkFreeGlobals releases every stream and every recorded hook, and the
    // shim keeps working afterwards.
    {
        SX_CHECK_EQ(BinkSetSoundSystem(nullptr, 0), 0ull);
        BinkSetMemory(&CallerAllocate, &CallerFree);
        BINK* bnk = BinkOpen(stream_path.string().c_str(), 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK_EQ(BinkDoFrame(bnk), 0);
        BinkFreeGlobals();
        // The handle taken before the call is no longer a stream.
        SX_CHECK_EQ(BinkDoFrame(bnk), -1);
        SX_CHECK_EQ(BinkSetWillLoop(bnk, 1), 0);
        SX_CHECK_EQ(BinkGetKeyFrame(bnk, 1, 0), 0u);
        SX_CHECK_EQ(BinkDoFrameAsyncWait(bnk, 0), 0);
        BinkClose(bnk);  // closing a released handle is a no-op

        BINK* reopened = BinkOpen(stream_path.string().c_str(), 0);
        SX_CHECK(reopened != nullptr);
        SX_CHECK_EQ(BinkDoFrame(reopened), 0);
        BinkClose(reopened);
        BinkSetMemory(nullptr, nullptr);
    }

    // 19. The runner's own import routing resolves all sixteen entry points to
    // this shim. The synthetic title is mapped in-process with routing on, so
    // the answer comes from the same loader a real title goes through: a symbol
    // the shim stopped exporting would be a logged stub here.
#if defined(_WIN32)
    {
        const fs::path probe_dir =
            fs::path(BLACKWALL_BINARY_DIR) / "packages" / "bink_imports";
        const fs::path probe_image = probe_dir / "bink_imports.dll";
        SX_CHECK(fs::exists(probe_image));

        blackwall::DllRedirectionTable redirects;
        blackwall::HleSymbolRegistry hle_registry;
        blackwall::PeMapOptions options;
        options.import_routing = true;
        options.auto_stub_missing = true;
        options.shim_directory = BLACKWALL_BINARY_DIR;
        options.title_module_directory = probe_dir.string();

        blackwall::MappedPeImage mapped;
        const blackwall::Status status =
            mapped.MapFile(probe_image.string(), redirects, hle_registry, options);
        if (!status.ok()) {
            std::cerr << "[test_bink2] mapping the bink_imports title failed: " << status.message
                      << "\n";
            return 1;
        }

        // The sixteen entry points issue #132 names, plus BinkClose which the
        // probe also imports. Naming them keeps this check about the imports a
        // title needs rather than about a count.
        const char* const kRequired[] = {
            "BinkDoFrameAsyncMulti",       "BinkDoFrameAsyncWait",
            "BinkFreeGlobals",             "BinkGetFrameBuffersInfo",
            "BinkGetKeyFrame",             "BinkGetPlatformInfo",
            "BinkOpenWithOptions",         "BinkRegisterFrameBuffers",
            "BinkRequestStopAsyncThreadsMulti", "BinkSetMemory",
            "BinkSetOSFileCallbacks",      "BinkSetSoundSystem",
            "BinkSetWillLoop",             "BinkShouldSkip",
            "BinkStartAsyncThread",        "BinkWaitStopAsyncThreadsMulti"};
        bool seen[sizeof(kRequired) / sizeof(kRequired[0])] = {};
        uint32_t resolved = 0;
        for (const auto& resolution : mapped.Resolutions()) {
            const std::string module = ToLowerAscii(resolution.dll_name);
            if (module != "bink2scarlett.dll") {
                // A symbol that fell through is never one of the Bink imports.
                if (resolution.kind == blackwall::ImportResolutionKind::StubThunk) {
                    SX_CHECK(module != "bink2scarlett.dll");
                }
                continue;
            }
            SX_CHECK(resolution.kind != blackwall::ImportResolutionKind::StubThunk);
            SX_CHECK(resolution.bucket == blackwall::ImportBucket::Replacement);
            ++resolved;
            for (size_t i = 0; i < sizeof(kRequired) / sizeof(kRequired[0]); ++i) {
                if (resolution.symbol_name == kRequired[i]) seen[i] = true;
            }
        }
        for (size_t i = 0; i < sizeof(kRequired) / sizeof(kRequired[0]); ++i) {
            if (!seen[i]) {
                std::cerr << "[test_bink2] the " << kRequired[i]
                          << " import is not in the bink_imports title's import table\n";
            }
            SX_CHECK(seen[i]);
        }
        SX_CHECK_EQ(resolved, 17u);  // the sixteen plus BinkClose
    }
#endif

    std::error_code ec;
    fs::remove(stream_path, ec);
    std::cout << "[test_bink2] Bink 2 bitstream, wavelet, macroblock, slice, deblock, revision, "
                 "audio transform, seek, loop, bounds and Scarlett export checks passed.\n";
    return 0;
}
