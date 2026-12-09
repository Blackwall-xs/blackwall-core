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
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/middleware/bink2_abi.h"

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

struct ContainerSpec {
    uint32_t width = 32;
    uint32_t height = 32;
    uint32_t fps = 30;
    uint32_t fps_div = 1;
    uint32_t video_flags = 0;
    uint32_t audio_tracks = 0;
    char signature[4] = {'K', 'B', '2', 'j'};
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
    std::vector<uint8_t> buf(44u + table_bytes, 0u);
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

    uint32_t offset = static_cast<uint32_t>(44u + table_bytes);
    for (size_t i = 0; i < spec.frames.size(); ++i) {
        const uint32_t frame_number = static_cast<uint32_t>(i) + 1u;
        const bool is_key_frame =
            spec.keyframes.empty() ||
            std::find(spec.keyframes.begin(), spec.keyframes.end(), frame_number) !=
                spec.keyframes.end();
        // Bink stores the keyframe mark in the offset's low bit, so every frame
        // starts on an even byte.
        PutLe32(buf, 44u + i * 4u, offset | (is_key_frame ? 1u : 0u));
        offset += static_cast<uint32_t>(spec.frames[i].size());
        if ((offset & 1u) != 0u) ++offset;
    }
    if (spec.break_offset_table) {
        PutLe32(buf, 44u + spec.frames.size() * 4u, 0u);
    } else {
        PutLe32(buf, 44u + spec.frames.size() * 4u, offset);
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

        // Two frames in one call: the last one is the picture that is left.
        const uint32_t frames[2] = {1u, 2u};
        SX_CHECK_EQ(BinkDoFrameAsyncMulti(bnk, frames, 2), 0);
        SX_CHECK_EQ(bnk->FrameNum, 2u);
        SX_CHECK_EQ(BinkDoFrameAsyncWait(bnk, 0), 1);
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
        SX_CHECK_EQ(g_files.closes, 1u);
        SX_CHECK(g_files.reads >= 1u);
        SX_CHECK(g_files.bytes > 0u);
        std::vector<uint8_t> through_callbacks(32u * 32u * 4u, 0);
        SX_CHECK_EQ(BinkCopyToBuffer(bnk, through_callbacks.data(), 32 * 4, 32, 0, 0,
                                     BINKSURFACE32RGBA),
                    0);
        BinkClose(bnk);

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
    std::cout << "[test_bink2] Bink 2 bitstream, wavelet, seek, loop, bounds and Scarlett export "
                 "checks passed.\n";
    return 0;
}
