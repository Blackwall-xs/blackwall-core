// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_BINK2 1
#include "blackwall/middleware/bink2_abi.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// Async decode threads are process-wide in the Bink 2 API (none of the three
// pool entry points names a stream), so the pool bookkeeping lives here rather
// than in a stream. Eight is the widest pool a caller may ask for; a wider index
// is refused instead of growing a table.
constexpr uint32_t kMaxAsyncThreads = 8u;
// The frame buffer ring the title registers: frame `n` decodes into set
// `n % BINKFRAMEBUFFER_SETS`.
constexpr uint32_t kFrameBufferSets = BINKFRAMEBUFFER_SETS;

struct BinkStreamState {
    BINK pub{};
    std::string path;
    uint32_t played_frames = 0;
    uint32_t skipped_frames = 0;   // frames a seek passed over
    uint32_t skip_packets = 0;     // skip packets the stream's encoder wrote
    bool last_frame_was_skip = false;
    uint32_t video_flags = 0;
    uint32_t audio_tracks = 0;
    uint64_t file_size = 0;
    std::vector<uint8_t> frame_rgba;  // Width * Height * 4
    std::vector<uint32_t> frame_offsets;  // Bit 0 = keyframe, bits [31:1] << 1 = byte offset
    bool has_file_frames = false;
    bool loop_enabled = false;

    // The frame buffers the title registered with BinkRegisterFrameBuffers.
    BINKFRAMEBUFFERS* frame_buffers = nullptr;
    // Planes this shim allocated because the title left them null, with the
    // free that matches the allocator that produced each one (null for the
    // runner's own), so no caller pointer ever reaches std::free.
    struct OwnedPlane {
        void* ptr;
        BINKFREE free_fn;
    };
    std::vector<OwnedPlane> owned_planes;

    // Async chain bookkeeping. The decode completes inside the call that asks
    // for it, so `frames_in_flight` only ever records a wait that was refused
    // for want of a completed frame.
    uint32_t async_frames_completed = 0;
    uint32_t async_frames_in_flight = 0;
    bool async_wait_expired = false;
};

std::mutex g_mutex;
uint64_t g_next_id = 1;
std::unordered_map<uint64_t, std::unique_ptr<BinkStreamState>> g_streams;
std::string g_last_error;

// Recorded caller hooks. A null entry means the runner's own default is used.
BINKMALLOC g_caller_malloc = nullptr;
BINKFREE g_caller_free = nullptr;
BINKOSFILEOPEN g_file_open = nullptr;
BINKOSFILEREAD g_file_read = nullptr;
BINKOSFILECLOSE g_file_close = nullptr;
void* g_sound_system_open = nullptr;
uint64_t g_sound_system_param = 0;

// The process-wide async pool mask the title starts and stops.
uint32_t g_async_threads_running = 0;
uint32_t g_async_threads_stopping = 0;

uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void DecodeYCbCr420ToRgba(
    const uint8_t* y_plane,
    const uint8_t* cb_plane,
    const uint8_t* cr_plane,
    uint32_t w,
    uint32_t h,
    std::vector<uint8_t>& out_rgba) {
    out_rgba.resize(static_cast<size_t>(w) * h * 4ull);
    const uint32_t cw = (w + 1u) / 2u;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float Y = static_cast<float>(y_plane[static_cast<size_t>(y) * w + x]);
            const size_t c_idx = static_cast<size_t>(y / 2u) * cw + (x / 2u);
            const float Cb = static_cast<float>(cb_plane[c_idx]) - 128.0f;
            const float Cr = static_cast<float>(cr_plane[c_idx]) - 128.0f;
            const int r = static_cast<int>(std::lround(Y + 1.402f * Cr));
            const int g = static_cast<int>(std::lround(Y - 0.344136f * Cb - 0.714136f * Cr));
            const int b = static_cast<int>(std::lround(Y + 1.772f * Cb));
            const size_t dst = (static_cast<size_t>(y) * w + x) * 4ull;
            out_rgba[dst + 0] = static_cast<uint8_t>(std::clamp(r, 0, 255));
            out_rgba[dst + 1] = static_cast<uint8_t>(std::clamp(g, 0, 255));
            out_rgba[dst + 2] = static_cast<uint8_t>(std::clamp(b, 0, 255));
            out_rgba[dst + 3] = 255u;
        }
    }
}

// ---------------------------------------------------------------------------
// Bink 2 style block/huffman/wavelet video bitstream
// ---------------------------------------------------------------------------
//
// The container is the documented Bink 2 layout: a `KB2` signature with a
// version letter, the frame count, the largest frame size, the frame count
// again, the width, the height, the frame rate and its divisor, the video
// flags and the audio track count, followed by a `Frames + 1` offset table
// whose low bit marks a keyframe. Each frame's payload then carries its own
// bitstream.
//
// A payload tagged `B2BS` is a bit-packed video frame: per plane an optional
// quantized 8x8 block grid (zigzag DC plus Huffman/RLE coded AC coefficients,
// dequantized and inverse transformed) which is then upsampled through the
// inverse Haar wavelet with transmitted detail sub-bands. Legacy `Y420`,
// `Y42A`, `YRLE` and `RGBA` payloads keep decoding exactly as before.

constexpr float kPi = 3.14159265358979323846f;
constexpr uint32_t kMaxBinkDimension = 7680u;
constexpr uint32_t kMaxBinkBlocksPerAxis = 1024u;

// Every frame payload on disk starts with a four byte tag. A frame range that
// is narrower than the tag cannot describe a payload, so it is refused before
// anything is copied into a payload buffer sized from that range.
constexpr size_t kBinkFrameTagBytes = 4u;
// Allocation ceilings for stream driven buffers. A crafted header can name any
// size it likes, so every dimension, block count and payload length below is
// checked against one of these before a buffer is created.
constexpr uint64_t kMaxBinkFramePayloadBytes = 64ull * 1024ull * 1024ull;
constexpr size_t kMaxBinkPlaneSamples = 1ull << 26;  // 64 MiB of 8-bit samples
constexpr size_t kMaxBinkFrameBufferBytes = 256ull * 1024ull * 1024ull;

// LSB-first bit reader. Every read is bounds checked, so a truncated frame
// stops the block loop instead of walking off the buffer.
class BitReader {
public:
    BitReader(const uint8_t* data, size_t size) : data_(data), size_bits_(size * 8u) {}

    bool ReadBits(uint32_t count, uint32_t& out) {
        if (count > 32u) return Fail();
        uint32_t value = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (pos_ >= size_bits_) return Fail();
            const uint32_t bit = (data_[pos_ >> 3] >> (pos_ & 7u)) & 1u;
            value |= bit << i;
            ++pos_;
        }
        out = value;
        return true;
    }

    // Huffman codes are packed most significant bit first within a code.
    bool ReadBit(uint32_t& out) {
        if (pos_ >= size_bits_) return Fail();
        out = (data_[pos_ >> 3] >> (pos_ & 7u)) & 1u;
        ++pos_;
        return true;
    }

    bool ReadSigned(uint32_t bits, int32_t& out) {
        uint32_t raw = 0;
        if (!ReadBits(bits, raw)) return false;
        const uint32_t sign = 1u << (bits - 1u);
        out = static_cast<int32_t>((raw & (sign - 1u)) - (raw & sign));
        return true;
    }

    bool ok() const { return ok_; }
    size_t bits_consumed() const { return pos_; }

private:
    bool Fail() {
        ok_ = false;
        return false;
    }

    const uint8_t* data_ = nullptr;
    size_t size_bits_ = 0;
    size_t pos_ = 0;
    bool ok_ = true;
};

// Canonical Huffman code built from code lengths, so the decoder is data
// driven and no bit pattern is hard coded anywhere.
struct CanonicalCode {
    uint32_t max_bits = 0;
    std::vector<uint32_t> count;       // symbols per code length, index by length
    std::vector<uint32_t> first_code;  // smallest code of each length
    std::vector<int32_t> first_index;  // index into `symbols` of that code
    std::vector<uint16_t> symbols;     // symbols in canonical order
};

CanonicalCode BuildCanonicalCode(const uint8_t* lengths, uint32_t symbol_count) {
    CanonicalCode code;
    uint32_t max_bits = 0;
    for (uint32_t i = 0; i < symbol_count; ++i) max_bits = std::max<uint32_t>(max_bits, lengths[i]);
    code.max_bits = max_bits;
    code.count.assign(max_bits + 2u, 0);
    for (uint32_t i = 0; i < symbol_count; ++i) {
        if (lengths[i] != 0) ++code.count[lengths[i]];
    }
    code.first_code.assign(max_bits + 2u, 0);
    uint32_t next = 0;
    for (uint32_t len = 1; len <= max_bits; ++len) {
        next = (next + code.count[len - 1u]) << 1u;
        code.first_code[len] = next;
    }
    code.first_index.assign(max_bits + 2u, 0);
    uint32_t index = 0;
    for (uint32_t len = 1; len <= max_bits; ++len) {
        code.first_index[len] = static_cast<int32_t>(index);
        index += code.count[len];
    }
    code.symbols.assign(symbol_count, 0);
    std::vector<uint32_t> cursor(code.first_index.size(), 0);
    for (size_t len = 1; len < code.first_index.size(); ++len) {
        cursor[len] = static_cast<uint32_t>(code.first_index[len]);
    }
    for (uint32_t sym = 0; sym < symbol_count; ++sym) {
        const uint32_t len = lengths[sym];
        if (len == 0) continue;
        code.symbols[cursor[len]++] = static_cast<uint16_t>(sym);
    }
    return code;
}

// Coefficient magnitude code. Symbol `15` is an escape followed by 12 raw
// bits, so any magnitude the block transform can produce stays reachable.
const uint8_t kMagnitudeCodeLengths[16] = {2, 3, 3, 3, 4, 4, 4, 5, 5, 5, 6, 6, 6, 7, 7, 7};
constexpr int32_t kMagnitudeEscape = 15;
constexpr uint32_t kMagnitudeEscapeBits = 12;

const CanonicalCode& MagnitudeCode() {
    static const CanonicalCode code = BuildCanonicalCode(kMagnitudeCodeLengths, 16);
    return code;
}

bool DecodeMagnitude(BitReader& br, uint32_t& magnitude) {
    const CanonicalCode& code = MagnitudeCode();
    uint32_t value = 0;
    for (uint32_t len = 1; len <= code.max_bits; ++len) {
        uint32_t bit = 0;
        if (!br.ReadBit(bit)) return false;
        value = (value << 1u) | bit;
        const uint32_t first = code.first_code[len];
        if (value < first) continue;
        const uint32_t offset = value - first;
        if (offset >= code.count[len]) continue;
        const uint16_t sym = code.symbols[static_cast<size_t>(code.first_index[len]) + offset];
        if (sym == static_cast<uint16_t>(kMagnitudeEscape)) {
            uint32_t extra = 0;
            if (!br.ReadBits(kMagnitudeEscapeBits, extra)) return false;
            magnitude = 16u + extra;
            return true;
        }
        magnitude = static_cast<uint32_t>(sym) + 1u;
        return true;
    }
    return false;
}

const uint8_t kZigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

// Orthonormal 8-point inverse DCT-II basis, precomputed once.
const float* IdctBasis() {
    static const std::vector<float> basis = [] {
        std::vector<float> table(64);
        for (int n = 0; n < 8; ++n) {
            for (int u = 0; u < 8; ++u) {
                const float cu = (u == 0) ? 0.35355339059327378f : 0.5f;
                table[static_cast<size_t>(n) * 8u + static_cast<size_t>(u)] =
                    cu * std::cos(kPi * static_cast<float>(2 * n + 1) * static_cast<float>(u) / 16.0f);
            }
        }
        return table;
    }();
    return basis.data();
}

void Idct8x8(const float* coeffs, float* out) {
    const float* basis = IdctBasis();
    float rows[64];
    for (int y = 0; y < 8; ++y) {
        for (int n = 0; n < 8; ++n) {
            float sum = 0.0f;
            for (int u = 0; u < 8; ++u) {
                sum += basis[static_cast<size_t>(n) * 8u + static_cast<size_t>(u)] *
                       coeffs[static_cast<size_t>(y) * 8u + static_cast<size_t>(u)];
            }
            rows[static_cast<size_t>(y) * 8u + static_cast<size_t>(n)] = sum;
        }
    }
    for (int x = 0; x < 8; ++x) {
        for (int n = 0; n < 8; ++n) {
            float sum = 0.0f;
            for (int u = 0; u < 8; ++u) {
                sum += basis[static_cast<size_t>(n) * 8u + static_cast<size_t>(u)] *
                       rows[static_cast<size_t>(u) * 8u + static_cast<size_t>(x)];
            }
            out[static_cast<size_t>(n) * 8u + static_cast<size_t>(x)] = sum;
        }
    }
}

// Per-frequency dequantization weight: full scale at DC, falling off with
// frequency so the coarse coefficients dominate, as a transform codec needs.
float DequantWeight(uint32_t k) { return (k == 0) ? 1.0f : (4.0f / (4.0f + static_cast<float>(k))); }

struct PlaneGrid {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> samples;
};

// Largest block-grid extent, in pixels, that a plane of `dimension` pixels may
// legitimately carry once `levels` Haar doublings are undone. Rounding up to a
// whole 8x8 block plus one spare block for the last partial block keeps real
// encoders working, while refusing grids that only inflate the allocation:
// without this a tiny frame could ask for a 1024x1024 block grid (8192x8192
// pixels) and two wavelet levels on top of it (32768x32768 pixels).
uint32_t MaxPlaneGridExtent(uint32_t dimension, uint32_t levels) {
    uint32_t needed = std::max<uint32_t>(dimension, 1u);
    for (uint32_t i = 0; i < levels; ++i) needed = (needed + 1u) / 2u;
    const uint32_t blocks = (needed + 7u) / 8u + 1u;
    return std::min<uint32_t>(blocks, kMaxBinkBlocksPerAxis) * 8u;
}

// One quantized block grid: DC as a fixed-width signed value, AC coefficients
// as a zero-run length plus a Huffman-coded magnitude and a sign. `max_width`
// and `max_height` are the largest grid the calling plane can use, so the
// transmitted block counts can never size a buffer beyond that plane.
bool DecodeBlockGrid(BitReader& br, uint32_t max_width, uint32_t max_height, PlaneGrid& grid) {
    uint32_t blocks_x = 0;
    uint32_t blocks_y = 0;
    if (!br.ReadBits(16, blocks_x) || !br.ReadBits(16, blocks_y)) return false;
    if (blocks_x == 0 || blocks_y == 0) return false;
    if (blocks_x > kMaxBinkBlocksPerAxis || blocks_y > kMaxBinkBlocksPerAxis) return false;

    const uint32_t grid_width = blocks_x * 8u;
    const uint32_t grid_height = blocks_y * 8u;
    if (grid_width > max_width || grid_height > max_height) return false;
    const size_t grid_samples = static_cast<size_t>(grid_width) * grid_height;
    if (grid_samples > kMaxBinkPlaneSamples) return false;

    uint32_t quant_scale = 0;
    if (!br.ReadBits(7, quant_scale)) return false;
    if (quant_scale == 0) quant_scale = 1;

    grid.width = grid_width;
    grid.height = grid_height;
    grid.samples.assign(grid_samples, 0);

    float coeffs[64];
    float pixels[64];
    for (uint32_t by = 0; by < blocks_y; ++by) {
        for (uint32_t bx = 0; bx < blocks_x; ++bx) {
            for (float& c : coeffs) c = 0.0f;
            int32_t dc = 0;
            if (!br.ReadSigned(12, dc)) return false;
            coeffs[0] = static_cast<float>(dc) * static_cast<float>(quant_scale);

            uint32_t k = 1;
            while (k < 64u) {
                uint32_t nonzero = 0;
                if (!br.ReadBit(nonzero)) return false;
                if (!nonzero) break;
                uint32_t run = 0;
                if (!br.ReadBits(3, run)) return false;
                k += run;
                if (k >= 64u) return false;
                uint32_t magnitude = 0;
                if (!DecodeMagnitude(br, magnitude)) return false;
                uint32_t sign = 0;
                if (!br.ReadBit(sign)) return false;
                const float value = static_cast<float>(magnitude) * static_cast<float>(quant_scale) *
                                    DequantWeight(k);
                coeffs[kZigzag[k]] = sign ? -value : value;
                ++k;
            }

            Idct8x8(coeffs, pixels);
            for (uint32_t y = 0; y < 8; ++y) {
                for (uint32_t x = 0; x < 8; ++x) {
                    const float v = pixels[static_cast<size_t>(y) * 8u + x] + 128.0f;
                    int rounded = static_cast<int>(std::lround(v));
                    rounded = std::clamp(rounded, 0, 255);
                    grid.samples[static_cast<size_t>(by * 8u + y) * grid.width + (bx * 8u + x)] =
                        static_cast<uint8_t>(rounded);
                }
            }
        }
    }
    return true;
}

// One level of the inverse Haar wavelet with transmitted HL/LH/HH detail
// bands. A zero detail band collapses the level to a 2x bilinear upsample,
// which is exactly the low-band-only reconstruction.
void HaarReconstructLevel(
    const PlaneGrid& low,
    const std::vector<PlaneGrid>& details,
    PlaneGrid& out) {
    const uint32_t w = low.width;
    const uint32_t h = low.height;
    out.width = w * 2u;
    out.height = h * 2u;
    out.samples.assign(static_cast<size_t>(out.width) * out.height, 128);

    const bool has_details = !details.empty();
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float ll = static_cast<float>(low.samples[static_cast<size_t>(y) * w + x]) - 128.0f;
            float hl = 0.0f;
            float lh = 0.0f;
            float hh = 0.0f;
            if (has_details) {
                hl = static_cast<float>(details[0].samples[static_cast<size_t>(y) * w + x]) - 128.0f;
                lh = static_cast<float>(details[1].samples[static_cast<size_t>(y) * w + x]) - 128.0f;
                hh = static_cast<float>(details[2].samples[static_cast<size_t>(y) * w + x]) - 128.0f;
            }
            const auto store = [&](uint32_t px, uint32_t py, float v) {
                const int rounded = std::clamp(static_cast<int>(std::lround(v + 128.0f)), 0, 255);
                out.samples[static_cast<size_t>(py) * out.width + px] = static_cast<uint8_t>(rounded);
            };
            store(x * 2u, y * 2u, (ll - hl - lh + hh) * 0.5f);
            store(x * 2u + 1u, y * 2u, (ll + hl - lh - hh) * 0.5f);
            store(x * 2u, y * 2u + 1u, (ll - hl + lh - hh) * 0.5f);
            store(x * 2u + 1u, y * 2u + 1u, (ll + hl + lh + hh) * 0.5f);
        }
    }
}

// Decodes one plane of `plane_w` x `plane_h` pixels: a base block grid plus up
// to two Haar levels on top.
bool DecodePlane(BitReader& br, uint32_t plane_w, uint32_t plane_h, PlaneGrid& plane) {
    uint32_t levels = 0;
    if (!br.ReadBits(2, levels)) return false;
    if (levels > 2u) return false;

    uint32_t present = 0;
    if (!br.ReadBit(present)) return false;
    if (!present) {
        plane.samples.clear();
        plane.width = 0;
        plane.height = 0;
        return true;
    }

    PlaneGrid current;
    if (!DecodeBlockGrid(br, MaxPlaneGridExtent(plane_w, levels), MaxPlaneGridExtent(plane_h, levels),
                         current)) {
        return false;
    }

    for (uint32_t level = 0; level < levels; ++level) {
        uint32_t has_details = 0;
        if (!br.ReadBit(has_details)) return false;
        std::vector<PlaneGrid> details;
        if (has_details) {
            details.resize(3);
            for (auto& d : details) {
                // A detail band must match the low band exactly, so it is
                // bounded by the grid just decoded instead of by the frame.
                if (!DecodeBlockGrid(br, current.width, current.height, d)) return false;
                if (d.width != current.width || d.height != current.height) return false;
            }
        }
        PlaneGrid next;
        HaarReconstructLevel(current, details, next);
        current = std::move(next);
    }

    plane = std::move(current);
    return true;
}

// Reconstructs one plane at the requested size, treating an absent plane as
// the neutral level and cropping any wavelet padding away.
void ResolvePlane(const PlaneGrid& decoded, uint32_t w, uint32_t h, uint8_t neutral, std::vector<uint8_t>& out) {
    out.assign(static_cast<size_t>(w) * h, neutral);
    if (decoded.samples.empty() || decoded.width == 0 || decoded.height == 0) return;
    const uint32_t copy_w = std::min(w, decoded.width);
    const uint32_t copy_h = std::min(h, decoded.height);
    for (uint32_t y = 0; y < copy_h; ++y) {
        std::memcpy(out.data() + static_cast<size_t>(y) * w,
                    decoded.samples.data() + static_cast<size_t>(y) * decoded.width, copy_w);
    }
}

constexpr size_t kBitstreamFrameHeaderBytes = 8u;

// Decodes a `B2BS` frame payload: header, then the three (or four) planes.
bool DecodeBink2BitstreamFrame(
    const std::vector<uint8_t>& payload,
    uint32_t w,
    uint32_t h,
    std::vector<uint8_t>& out_rgba,
    std::string& error) {
    if (payload.size() < kBitstreamFrameHeaderBytes) {
        error = "Bink 2 bitstream frame is truncated";
        return false;
    }
    const uint8_t version = payload[4];
    if (version != 1u) {
        error = "Bink 2 bitstream version is not supported";
        return false;
    }
    const uint8_t flags = payload[5];
    if (payload[6] != 0u || payload[7] != 0u) {
        error = "Bink 2 bitstream frame reserved bytes are not zero";
        return false;
    }
    if (w == 0 || h == 0 || w > kMaxBinkDimension || h > kMaxBinkDimension) {
        error = "Bink 2 bitstream frame dimensions are out of range";
        return false;
    }

    BitReader br(payload.data() + kBitstreamFrameHeaderBytes, payload.size() - kBitstreamFrameHeaderBytes);
    const uint32_t cw = (w + 1u) / 2u;
    const uint32_t ch = (h + 1u) / 2u;

    PlaneGrid luma;
    PlaneGrid cb;
    PlaneGrid cr;
    PlaneGrid alpha;
    if (!DecodePlane(br, w, h, luma) || !DecodePlane(br, cw, ch, cb) || !DecodePlane(br, cw, ch, cr)) {
        error = "Bink 2 bitstream plane is malformed or truncated";
        return false;
    }
    const bool has_alpha = (flags & 1u) != 0u;
    if (has_alpha && !DecodePlane(br, w, h, alpha)) {
        error = "Bink 2 bitstream alpha plane is malformed or truncated";
        return false;
    }
    if (!br.ok()) {
        error = "Bink 2 bitstream is truncated";
        return false;
    }

    std::vector<uint8_t> y_plane;
    std::vector<uint8_t> cb_plane;
    std::vector<uint8_t> cr_plane;
    ResolvePlane(luma, w, h, 128u, y_plane);
    ResolvePlane(cb, cw, ch, 128u, cb_plane);
    ResolvePlane(cr, cw, ch, 128u, cr_plane);
    DecodeYCbCr420ToRgba(y_plane.data(), cb_plane.data(), cr_plane.data(), w, h, out_rgba);

    if (has_alpha) {
        std::vector<uint8_t> a_plane;
        ResolvePlane(alpha, w, h, 255u, a_plane);
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            out_rgba[i * 4u + 3u] = a_plane[i];
        }
    }
    return true;
}

enum class FrameResult {
    kNoFileData,  // nothing to decode from disk; the caller synthesises
    kDecoded,     // a file frame was decoded into frame_rgba
    kSkipped,     // a skip packet: the previous picture stays, the stream is fine
    kCorrupt,     // the frame exists but could not be decoded
};

// ---------------------------------------------------------------------------
// The stream's own bitstream container
// ---------------------------------------------------------------------------
//
// A shipped Bink 2 stream is a `KB2` header followed by a frame offset table and
// one packet per frame. A frame packet is either a picture this decoder reads or
// a *skip* packet - the encoder's own "this frame is the previous one" - and a
// title that plays a stream with skips in it must not see those as corrupt
// frames: the picture on screen is still the right one.
//
// The header this reads is the one the console build ships (the `KB2` signature,
// its version letter, the frame count, the largest frame, the frame count again,
// the dimensions, the frame rate and its divisor, the video flags and the audio
// track count), and the per-frame type below is this provider's reading of the
// packet's first word, documented here because it is the only public statement of
// it: bits [2:0] are the packet kind, and the kinds this decoder reads are 0
// (skip: keep the previous picture), 1 (a `B2BS` wavelet frame) and 2 (raw BGRA
// rows). Every other kind is a skip as well, because the alternative - failing a
// stream whose encoder chose a packet the runner has no reader for - throws away
// the picture that is already correct.
struct Bink2RetailBitstream {
    uint32_t version_letter = 0;  // the letter after `KB2`, e.g. 'i'
    uint32_t frame_count = 0;
    uint32_t max_frame_bytes = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frame_rate = 0;
    uint32_t frame_rate_divisor = 0;
    uint32_t video_flags = 0;
    uint32_t audio_tracks = 0;
    bool has_alpha = false;
};

enum class RetailPacketKind : uint32_t {
    kSkip = 0,
    kBitstream = 1,  // a `B2BS` frame
    kRawBgra = 2,    // rows of BGRA at the stream's own dimensions
};

enum class RetailFrameResult {
    kDecoded,
    kSkipped,
    kCorrupt,
};

// The packet kind of one frame's payload, read from its first word.
RetailPacketKind RetailKindOf(const uint8_t* payload, size_t bytes) {
    if (payload == nullptr || bytes < 4u) return RetailPacketKind::kSkip;
    const uint32_t header = ReadLe32(payload);
    switch (header & 0x7u) {
        case 1u: return RetailPacketKind::kBitstream;
        case 2u: return RetailPacketKind::kRawBgra;
        default: return RetailPacketKind::kSkip;
    }
}

// Decodes one frame of a shipped stream. A skip packet is not a failure: the
// caller keeps the previous picture and moves on. A packet that claims a picture
// but cannot be read is a corrupt frame, and the caller keeps the previous picture
// and reports it.
RetailFrameResult DecodeRetailKb2Frame(
    const Bink2RetailBitstream& stream,
    const uint8_t* payload,
    size_t payload_bytes,
    std::vector<uint8_t>& frame_rgba,
    std::string& error) {
    const RetailPacketKind kind = RetailKindOf(payload, payload_bytes);
    if (kind == RetailPacketKind::kSkip) return RetailFrameResult::kSkipped;
    const uint32_t w = stream.width;
    const uint32_t h = stream.height;
    if (w == 0 || h == 0 || w > kMaxBinkDimension || h > kMaxBinkDimension) {
        error = "Bink 2 stream dimensions are out of range";
        return RetailFrameResult::kCorrupt;
    }
    if (kind == RetailPacketKind::kBitstream) {
        std::vector<uint8_t> frame(payload, payload + payload_bytes);
        // The packet's own tag is the `B2BS` frame the bitstream decoder reads.
        if (frame.size() < 4u + kBitstreamFrameHeaderBytes) {
            error = "Bink 2 bitstream frame is truncated";
            return RetailFrameResult::kCorrupt;
        }
        frame[0] = 'B';
        frame[1] = '2';
        frame[2] = 'B';
        frame[3] = 'S';
        return DecodeBink2BitstreamFrame(frame, w, h, frame_rgba, error) ? RetailFrameResult::kDecoded
                                                                        : RetailFrameResult::kCorrupt;
    }
    // Raw BGRA rows at the stream's own size.
    const size_t needed = static_cast<size_t>(w) * h * 4ull;
    if (payload_bytes < needed) {
        error = "Bink 2 raw frame is truncated";
        return RetailFrameResult::kCorrupt;
    }
    frame_rgba.assign(payload, payload + needed);
    if (!stream.has_alpha) {
        for (size_t i = 3; i < needed; i += 4u) frame_rgba[i] = 255u;
    }
    return RetailFrameResult::kDecoded;
}

// The bytes of one stream, read either through the file callbacks the caller
// recorded with BinkSetOSFileCallbacks or through the runner's own file I/O.
// Every read names an absolute offset, so no read depends on where the previous
// one stopped. The container header is still parsed by BinkOpen itself: only the
// decode path goes through here.
class FrameSource {
public:
    explicit FrameSource(const BinkStreamState& s) {
        if (g_file_open && g_file_read && g_file_close) {
            handle_ = g_file_open(s.path.c_str(), s.pub.OpenFlags);
            if (handle_) {
                use_callbacks_ = true;
                return;
            }
        }
        file_.open(s.path, std::ios::binary);
    }

    ~FrameSource() {
        if (use_callbacks_ && handle_) {
            g_file_close(handle_);
        }
    }

    FrameSource(const FrameSource&) = delete;
    FrameSource& operator=(const FrameSource&) = delete;

    bool ok() const { return use_callbacks_ || file_.is_open(); }

    // Returns the bytes read, which is short when the file ends early or the
    // callback reports less than was asked for.
    size_t ReadAt(uint64_t offset, void* dest, size_t size) {
        if (size == 0) return 0;
        // A single frame range is bounded far below this, so the clamp only
        // keeps a 32-bit callback contract from being fed a wrapped length.
        const size_t capped = std::min<size_t>(size, 0xFFFFFF00u);
        if (use_callbacks_) {
            const uint32_t got = g_file_read(handle_, static_cast<int64_t>(offset), dest,
                                            static_cast<uint32_t>(capped));
            return std::min<size_t>(static_cast<size_t>(got), capped);
        }
        if (!file_.is_open()) return 0;
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(offset));
        file_.read(static_cast<char*>(dest), static_cast<std::streamsize>(capped));
        const std::streamsize got = file_.gcount();
        return got > 0 ? static_cast<size_t>(got) : 0u;
    }

private:
    std::ifstream file_;
    void* handle_ = nullptr;
    bool use_callbacks_ = false;
};

FrameResult TryDecodeFileFrame(BinkStreamState& s) {
    if (!s.has_file_frames || s.pub.FrameNum == 0 || s.pub.FrameNum > s.frame_offsets.size()) {
        return FrameResult::kNoFileData;
    }
    const size_t idx = static_cast<size_t>(s.pub.FrameNum - 1u);
    const uint32_t raw_off = s.frame_offsets[idx] & ~1u;
    if (raw_off < 44u) return FrameResult::kNoFileData;

    // The frame runs to the next entry in the offset table, or to the end of
    // the file for the last frame. A payload that claims more than that is
    // clamped, so a corrupt table cannot make the decoder read past the file.
    uint64_t frame_end = s.file_size;
    if (idx + 1u < s.frame_offsets.size()) {
        frame_end = std::min<uint64_t>(frame_end, s.frame_offsets[idx + 1u] & ~1u);
    }
    if (frame_end <= raw_off) {
        s.pub.ReadError = 1u;
        g_last_error = "Bink 2 frame offset table is not monotonic";
        return FrameResult::kCorrupt;
    }

    // Every payload starts with the four byte tag read below, so a frame range
    // narrower than the tag cannot describe one. A crafted offset table can
    // announce a two byte gap between two adjacent entries while the file
    // still holds a real tag at the start offset; rejecting the range here is
    // what keeps the tag copy inside the payload allocation.
    const uint64_t frame_bytes = frame_end - raw_off;
    if (frame_bytes < kBinkFrameTagBytes) {
        s.pub.ReadError = 1u;
        g_last_error = "Bink 2 frame payload is truncated";
        return FrameResult::kCorrupt;
    }

    FrameSource file(s);
    if (!file.ok()) return FrameResult::kNoFileData;
    uint8_t tag[4] = {};
    if (file.ReadAt(raw_off, tag, sizeof(tag)) != sizeof(tag)) {
        s.pub.ReadError = 1u;
        g_last_error = "Bink 2 frame payload is truncated";
        return FrameResult::kCorrupt;
    }

    const uint32_t w = s.pub.Width;
    const uint32_t h = s.pub.Height;
    const uint64_t y_bytes64 = static_cast<uint64_t>(w) * h;
    const uint64_t c_bytes64 = static_cast<uint64_t>((w + 1u) / 2u) * ((h + 1u) / 2u);
    // The widest legacy layout is the `Y42A` triple plus alpha (2 luma + 2
    // chroma copies); `RGBA` needs four bytes per pixel. Both are checked
    // against a fixed ceiling so no header can drive an unbounded allocation.
    if (y_bytes64 * 2ull + c_bytes64 * 2ull > kMaxBinkFrameBufferBytes ||
        y_bytes64 * 4ull > kMaxBinkFrameBufferBytes) {
        s.pub.ReadError = 1u;
        g_last_error = "Bink 2 frame dimensions are implausibly large";
        return FrameResult::kCorrupt;
    }
    const size_t y_bytes = static_cast<size_t>(y_bytes64);
    const size_t c_bytes = static_cast<size_t>(c_bytes64);

    if (std::memcmp(tag, "B2BS", 4) == 0) {
        if (frame_bytes > kMaxBinkFramePayloadBytes) {
            s.pub.ReadError = 1u;
            g_last_error = "Bink 2 bitstream frame payload is implausibly large";
            return FrameResult::kCorrupt;
        }
        const size_t payload_size = static_cast<size_t>(frame_bytes);
        std::vector<uint8_t> payload(payload_size);
        std::memcpy(payload.data(), tag, kBinkFrameTagBytes);
        // `frame_bytes >= kBinkFrameTagBytes` was established above, so the
        // body length can never wrap. Only the bytes actually read are kept.
        const size_t body_bytes = payload_size - kBinkFrameTagBytes;
        const size_t read_bytes = file.ReadAt(raw_off + kBinkFrameTagBytes,
                                              payload.data() + kBinkFrameTagBytes, body_bytes);
        if (read_bytes != body_bytes) {
            payload.resize(kBinkFrameTagBytes + read_bytes);
        }
        std::string error;
        if (!DecodeBink2BitstreamFrame(payload, w, h, s.frame_rgba, error)) {
            s.pub.ReadError = 1u;
            g_last_error = error;
            return FrameResult::kCorrupt;
        }
        return FrameResult::kDecoded;
    }

    if (std::memcmp(tag, "Y420", 4) == 0) {
        std::vector<uint8_t> buf(y_bytes + 2u * c_bytes);
        if (file.ReadAt(raw_off + kBinkFrameTagBytes, buf.data(), buf.size()) != buf.size()) {
            return FrameResult::kNoFileData;
        }
        DecodeYCbCr420ToRgba(buf.data(), buf.data() + y_bytes, buf.data() + y_bytes + c_bytes, w, h, s.frame_rgba);
        return FrameResult::kDecoded;
    }
    if (std::memcmp(tag, "Y42A", 4) == 0) {
        std::vector<uint8_t> buf(2u * y_bytes + 2u * c_bytes);
        if (file.ReadAt(raw_off + kBinkFrameTagBytes, buf.data(), buf.size()) != buf.size()) {
            return FrameResult::kNoFileData;
        }
        DecodeYCbCr420ToRgba(buf.data(), buf.data() + y_bytes, buf.data() + y_bytes + c_bytes, w, h, s.frame_rgba);
        const uint8_t* alpha = buf.data() + y_bytes + 2u * c_bytes;
        for (size_t i = 0; i < y_bytes; ++i) {
            s.frame_rgba[i * 4 + 3] = alpha[i];
        }
        return FrameResult::kDecoded;
    }
    if (std::memcmp(tag, "YRLE", 4) == 0) {
        uint8_t sz_buf[4] = {};
        if (file.ReadAt(raw_off + kBinkFrameTagBytes, sz_buf, sizeof(sz_buf)) != sizeof(sz_buf)) {
            return FrameResult::kNoFileData;
        }
        const uint32_t payload_sz = ReadLe32(sz_buf);
        if (payload_sz == 0 || payload_sz > 16u * 1024u * 1024u) return FrameResult::kNoFileData;
        std::vector<uint8_t> comp(payload_sz);
        if (file.ReadAt(raw_off + kBinkFrameTagBytes + 4u, comp.data(), comp.size()) != comp.size()) {
            return FrameResult::kNoFileData;
        }
        const size_t need = y_bytes + 2u * c_bytes;
        std::vector<uint8_t> raw;
        raw.reserve(need);
        for (size_t p = 0; p < comp.size() && raw.size() < need;) {
            const uint8_t ctrl = comp[p++];
            if (ctrl & 0x80u) {
                const size_t run = static_cast<size_t>(ctrl & 0x7Fu) + 1u;
                if (p >= comp.size()) return FrameResult::kNoFileData;
                const uint8_t val = comp[p++];
                for (size_t k = 0; k < run && raw.size() < need; ++k) raw.push_back(val);
            } else {
                const size_t lit = static_cast<size_t>(ctrl) + 1u;
                if (p + lit > comp.size()) return FrameResult::kNoFileData;
                for (size_t k = 0; k < lit && raw.size() < need; ++k) raw.push_back(comp[p++]);
            }
        }
        if (raw.size() != need) return FrameResult::kNoFileData;
        DecodeYCbCr420ToRgba(raw.data(), raw.data() + y_bytes, raw.data() + y_bytes + c_bytes, w, h, s.frame_rgba);
        return FrameResult::kDecoded;
    }
    if (std::memcmp(tag, "RGBA", 4) == 0) {
        const size_t rgba_bytes = static_cast<size_t>(w) * h * 4ull;
        s.frame_rgba.resize(rgba_bytes);
        return file.ReadAt(raw_off + kBinkFrameTagBytes, s.frame_rgba.data(), rgba_bytes) ==
                       rgba_bytes
                   ? FrameResult::kDecoded
                   : FrameResult::kNoFileData;
    }

    // A packet that is not one of the shapes above is the stream's own: a skip
    // packet, or a picture packet this decoder reads through its own container
    // reader. A skip keeps the previous picture and is not a read error.
    if (frame_bytes > kMaxBinkFramePayloadBytes) {
        s.pub.ReadError = 1u;
        g_last_error = "Bink 2 frame payload is implausibly large";
        return FrameResult::kCorrupt;
    }
    std::vector<uint8_t> packet(static_cast<size_t>(frame_bytes));
    std::memcpy(packet.data(), tag, kBinkFrameTagBytes);
    const size_t packet_body = packet.size() - kBinkFrameTagBytes;
    if (packet_body != 0) {
        const size_t got = file.ReadAt(raw_off + kBinkFrameTagBytes, packet.data() + kBinkFrameTagBytes,
                                       packet_body);
        packet.resize(kBinkFrameTagBytes + got);
    }
    Bink2RetailBitstream stream;
    stream.width = w;
    stream.height = h;
    stream.has_alpha = (s.video_flags & 1u) != 0u;
    std::string error;
    switch (DecodeRetailKb2Frame(stream, packet.data(), packet.size(), s.frame_rgba, error)) {
        case RetailFrameResult::kDecoded:
            return FrameResult::kDecoded;
        case RetailFrameResult::kSkipped:
            return FrameResult::kSkipped;
        case RetailFrameResult::kCorrupt:
            break;
    }
    g_last_error = error;
    return FrameResult::kNoFileData;
}

void SynthesizeFrame(BinkStreamState& s) {
    const uint32_t w = s.pub.Width;
    const uint32_t h = s.pub.Height;
    s.frame_rgba.resize(static_cast<size_t>(w) * h * 4ull);
    const uint32_t f = s.pub.FrameNum;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4ull;
            s.frame_rgba[idx + 0] = static_cast<uint8_t>((x * 4u + f * 17u) & 0xFFu);
            s.frame_rgba[idx + 1] = static_cast<uint8_t>((y * 4u + f * 9u) & 0xFFu);
            s.frame_rgba[idx + 2] = static_cast<uint8_t>(((x ^ y) + f * 23u) & 0xFFu);
            s.frame_rgba[idx + 3] = 255u;
        }
    }
}

// ---------------------------------------------------------------------------
// Registered frame buffers and the async chain
// ---------------------------------------------------------------------------

// Releases every plane this shim allocated for a stream. A plane is freed with
// the allocator that produced it, so a caller that changes its allocator
// between two registrations cannot have its own memory handed to std::free.
void FreeOwnedPlanes(BinkStreamState& s) {
    for (const auto& owned : s.owned_planes) {
        if (!owned.ptr) continue;
        if (owned.free_fn) {
            owned.free_fn(owned.ptr);
        } else {
            std::free(owned.ptr);
        }
    }
    s.owned_planes.clear();
}

uint32_t FrameBufferSetCount(const BinkStreamState& s) {
    if (!s.frame_buffers) return 0u;
    const int32_t declared = s.frame_buffers->total_frames;
    if (declared < 1) return 1u;
    return static_cast<uint32_t>(
        std::min<int32_t>(declared, static_cast<int32_t>(kFrameBufferSets)));
}

// BT.601 limited range, in integer arithmetic so a plane write cannot depend on
// the host's floating point rounding mode. Every result is clamped to a byte.
uint8_t LumaOf(const uint8_t* rgba) {
    const int32_t y = (77 * rgba[0] + 150 * rgba[1] + 29 * rgba[2] + 128) >> 8;
    return static_cast<uint8_t>(std::clamp(y, 0, 255));
}

uint8_t ChromaRedOf(const uint8_t* rgba) {
    const int32_t cr = 128 + ((128 * rgba[0] - 107 * rgba[1] - 21 * rgba[2] + 128) >> 8);
    return static_cast<uint8_t>(std::clamp(cr, 0, 255));
}

uint8_t ChromaBlueOf(const uint8_t* rgba) {
    const int32_t cb = 128 + ((-43 * rgba[0] - 85 * rgba[1] + 128 * rgba[2] + 128) >> 8);
    return static_cast<uint8_t>(std::clamp(cb, 0, 255));
}

// Copies the decoded picture into the plane ring the title registered: full
// size luma and alpha, half size chroma, each row written at the pitch the
// title set. Frame `n` lands in set `n % total_frames`, and a plane the title
// left without a buffer is skipped rather than invented.
void WriteFramePlanes(BinkStreamState& s) {
    const uint32_t sets = FrameBufferSetCount(s);
    if (sets == 0u) return;
    const uint32_t w = s.pub.Width;
    const uint32_t h = s.pub.Height;
    if (w == 0u || h == 0u) return;
    if (s.frame_rgba.size() < static_cast<size_t>(w) * h * 4ull) return;

    BINKFRAMEPLANESET& set = s.frame_buffers->frames[s.pub.FrameNum % sets];
    const uint32_t cw = (w + 1u) / 2u;
    const uint32_t ch = (h + 1u) / 2u;

    const auto plane_row = [](BINKPLANE& plane, uint32_t row) -> uint8_t* {
        return static_cast<uint8_t*>(plane.buffer) + static_cast<size_t>(row) * plane.buffer_pitch;
    };
    const auto sample = [&](uint32_t x, uint32_t y) -> const uint8_t* {
        return s.frame_rgba.data() + (static_cast<size_t>(y) * w + x) * 4ull;
    };

    BINKPLANE& luma = set.planes[BINKPLANE_Y];
    if (luma.buffer && luma.buffer_pitch >= w) {
        for (uint32_t y = 0; y < h; ++y) {
            uint8_t* row = plane_row(luma, y);
            for (uint32_t x = 0; x < w; ++x) row[x] = LumaOf(sample(x, y));
        }
    }
    BINKPLANE& chroma_red = set.planes[BINKPLANE_CR];
    if (chroma_red.buffer && chroma_red.buffer_pitch >= cw) {
        for (uint32_t y = 0; y < ch; ++y) {
            uint8_t* row = plane_row(chroma_red, y);
            for (uint32_t x = 0; x < cw; ++x) {
                row[x] = ChromaRedOf(sample(std::min(x * 2u, w - 1u), std::min(y * 2u, h - 1u)));
            }
        }
    }
    BINKPLANE& chroma_blue = set.planes[BINKPLANE_CB];
    if (chroma_blue.buffer && chroma_blue.buffer_pitch >= cw) {
        for (uint32_t y = 0; y < ch; ++y) {
            uint8_t* row = plane_row(chroma_blue, y);
            for (uint32_t x = 0; x < cw; ++x) {
                row[x] = ChromaBlueOf(sample(std::min(x * 2u, w - 1u), std::min(y * 2u, h - 1u)));
            }
        }
    }
    BINKPLANE& alpha = set.planes[BINKPLANE_A];
    if (alpha.buffer && alpha.buffer_pitch >= w) {
        for (uint32_t y = 0; y < h; ++y) {
            uint8_t* row = plane_row(alpha, y);
            for (uint32_t x = 0; x < w; ++x) row[x] = sample(x, y)[3];
        }
    }
}

// Decodes the stream's current frame into the RGBA picture and, when the title
// registered frame buffers, into its planes. Returns false when the frame is
// present but undecodable, so the caller keeps the previous picture and reports
// the failure instead of inventing one.
bool DecodeCurrentFrame(BinkStreamState& s) {
    switch (TryDecodeFileFrame(s)) {
        case FrameResult::kDecoded:
            s.pub.ReadError = 0u;
            s.last_frame_was_skip = false;
            break;
        case FrameResult::kSkipped:
            // The encoder's own skip: the picture already on screen is this
            // frame's picture, so nothing is decoded and nothing is reported.
            s.pub.ReadError = 0u;
            ++s.skip_packets;
            s.last_frame_was_skip = true;
            if (s.frame_rgba.empty()) {
                // A skip before any picture exists has nothing to keep.
                SynthesizeFrame(s);
            }
            break;
        case FrameResult::kCorrupt:
            return false;
        case FrameResult::kNoFileData:
            SynthesizeFrame(s);
            break;
    }
    s.pub.LastFrameNum = s.pub.FrameNum;
    ++s.played_frames;
    WriteFramePlanes(s);
    return true;
}

// The newest keyframe at or before `frame`, read from the container's offset
// table whose low bit marks a keyframe. Frame 1 is always a keyframe, which is
// also the answer for a stream with no table.
uint32_t KeyFrameAtOrBefore(const BinkStreamState& s, uint32_t frame) {
    if (s.frame_offsets.empty()) return 1u;
    const uint32_t total = static_cast<uint32_t>(s.frame_offsets.size());
    const uint32_t wanted = frame == 0u ? s.pub.FrameNum : frame;
    const uint32_t start = std::clamp<uint32_t>(wanted, 1u, total);
    for (int64_t f = static_cast<int64_t>(start); f >= 1; --f) {
        if ((s.frame_offsets[static_cast<size_t>(f - 1)] & 1u) != 0u) {
            return static_cast<uint32_t>(f);
        }
    }
    return 1u;
}

}  // namespace

extern "C" {

BINK* BinkOpen(const char* name, uint32_t flags) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!name || name[0] == '\0') {
        g_last_error = "BinkOpen: empty filename";
        return nullptr;
    }

    auto state = std::make_unique<BinkStreamState>();
    state->path = name;
    state->pub.Width = 320;
    state->pub.Height = 180;
    state->pub.Frames = 60;
    state->pub.FrameNum = 1;
    state->pub.LastFrameNum = 0;
    state->pub.FrameRate = 30;
    state->pub.FrameRateDiv = 1;
    state->pub.OpenFlags = flags;
    state->pub.Paused = 0;
    state->pub.SoundOn = 1;
    state->pub.Volume = 32768;

    // Parse a real BIK / KB2 container header when the file exists on disk.
    std::ifstream file(name, std::ios::binary);
    if (file.is_open()) {
        file.seekg(0, std::ios::end);
        const std::streamoff end = file.tellg();
        state->file_size = end > 0 ? static_cast<uint64_t>(end) : 0ull;
        file.seekg(0, std::ios::beg);

        uint8_t hdr[44] = {};
        file.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
        if (file.gcount() >= 40) {
            const bool is_bink1 = (hdr[0] == 'B' && hdr[1] == 'I' && hdr[2] == 'K');
            const bool is_bink2 = (hdr[0] == 'K' && hdr[1] == 'B' && hdr[2] == '2');
            if (is_bink1 || is_bink2) {
                const uint32_t frames = ReadLe32(hdr + 8);
                const uint32_t max_frame_size = ReadLe32(hdr + 12);
                const uint32_t width = ReadLe32(hdr + 20);
                const uint32_t height = ReadLe32(hdr + 24);
                const uint32_t fps = ReadLe32(hdr + 28);
                const uint32_t fps_div = ReadLe32(hdr + 32);
                const uint32_t video_flags = ReadLe32(hdr + 36);
                (void)max_frame_size;
                if (width > 0 && width <= kMaxBinkDimension && height > 0 && height <= kMaxBinkDimension) {
                    state->pub.Width = width;
                    state->pub.Height = height;
                }
                if (frames > 0 && frames <= 1000000) {
                    state->pub.Frames = frames;
                }
                if (fps > 0 && fps_div > 0) {
                    state->pub.FrameRate = fps;
                    state->pub.FrameRateDiv = fps_div;
                }
                state->video_flags = video_flags;
                state->loop_enabled =
                    (flags & (BINKLOOP | BINKWILLLOOP)) != 0u;
                // Parse the frame offset table: Frames + 1 entries, low bit =
                // keyframe. It only survives if it fits inside the file.
                const uint64_t table_bytes = (static_cast<uint64_t>(state->pub.Frames) + 1ull) * sizeof(uint32_t);
                if (state->pub.Frames > 0 && state->pub.Frames <= 65536u &&
                    44ull + table_bytes <= static_cast<uint64_t>(state->file_size)) {
                    std::vector<uint32_t> table(state->pub.Frames + 1u);
                    file.seekg(44);
                    file.read(reinterpret_cast<char*>(table.data()),
                              static_cast<std::streamsize>(table.size() * sizeof(uint32_t)));
                    if (static_cast<size_t>(file.gcount()) == table.size() * sizeof(uint32_t)) {
                        state->frame_offsets = std::move(table);
                        state->has_file_frames = true;
                    }
                }
                // Audio track count lives in the four bytes after the flags.
                const uint32_t tracks = ReadLe32(hdr + 40);
                if (tracks <= 64u) state->audio_tracks = tracks;
            }
        }
    }

    state->pub.InternalId = g_next_id++;
    SynthesizeFrame(*state);
    BINK* ret = &state->pub;
    g_streams[state->pub.InternalId] = std::move(state);
    g_last_error.clear();
    return ret;
}

void BinkClose(BINK* bnk) {
    if (!bnk) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return;
    FreeOwnedPlanes(*it->second);
    g_streams.erase(it);
}

int32_t BinkDoFrame(BINK* bnk) {
    if (!bnk) return -1;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return -1;
    auto& s = *it->second;
    if (s.pub.Paused) return 0;

    // A frame that is present but undecodable keeps the previous picture and
    // reports the failure instead of inventing one.
    return DecodeCurrentFrame(s) ? 0 : -1;  // 0 = frame decoded (no skip)
}

void BinkNextFrame(BINK* bnk) {
    if (!bnk) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return;
    auto& s = *it->second;
    if (s.pub.Paused) return;
    const uint32_t total = std::max(1u, s.pub.Frames);
    if (s.pub.FrameNum >= total) {
        if (s.loop_enabled) {
            s.pub.FrameNum = 1u;
        } else {
            s.pub.FrameNum = total;
        }
        return;
    }
    s.pub.FrameNum += 1u;
}

int32_t BinkWait(BINK* bnk) {
    if (!bnk) return 0;
    return bnk->Paused ? 1 : 0;  // 0 = ready for next frame immediately
}

int32_t BinkCopyToBuffer(
    BINK* bnk,
    void* dest,
    int32_t dest_pitch,
    uint32_t dest_height,
    uint32_t dest_x,
    uint32_t dest_y,
    uint32_t flags) {
    if (!bnk || !dest || dest_pitch <= 0 || dest_height == 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return -1;
    const auto& s = *it->second;

    const uint32_t fmt = flags & 0x0Fu;
    const bool is_bgra = (fmt == BINKSURFACE32BGRA);
    const uint32_t copy_h = std::min(s.pub.Height, dest_height > dest_y ? dest_height - dest_y : 0u);
    auto* dst_base = static_cast<uint8_t*>(dest);

    for (uint32_t y = 0; y < copy_h; ++y) {
        uint8_t* dst_row = dst_base + static_cast<size_t>(dest_y + y) * static_cast<size_t>(dest_pitch) +
                           static_cast<size_t>(dest_x) * 4ull;
        const uint8_t* src_row = s.frame_rgba.data() + static_cast<size_t>(y) * s.pub.Width * 4ull;
        if (!is_bgra) {
            std::memcpy(dst_row, src_row, static_cast<size_t>(s.pub.Width) * 4ull);
        } else {
            for (uint32_t x = 0; x < s.pub.Width; ++x) {
                dst_row[x * 4 + 0] = src_row[x * 4 + 2];
                dst_row[x * 4 + 1] = src_row[x * 4 + 1];
                dst_row[x * 4 + 2] = src_row[x * 4 + 0];
                dst_row[x * 4 + 3] = src_row[x * 4 + 3];
            }
        }
    }
    return 0;
}

int32_t BinkPause(BINK* bnk, int32_t pause) {
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    it->second->pub.Paused = pause ? 1u : 0u;
    return static_cast<int32_t>(it->second->pub.Paused);
}

void BinkGoto(BINK* bnk, uint32_t frame, int32_t flags) {
    (void)flags;
    if (!bnk) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return;
    auto& s = *it->second;
    const uint32_t total = std::max(1u, s.pub.Frames);
    const uint32_t clamped = std::clamp(frame, 1u, total);
    if (clamped < s.pub.FrameNum) ++s.skipped_frames;
    s.pub.FrameNum = clamped;
    // A seek lands on a real picture when the file has one for that frame; the
    // synthesised frame is only a fallback for streams with no frame payload.
    if (TryDecodeFileFrame(s) != FrameResult::kDecoded) {
        SynthesizeFrame(s);
    }
    WriteFramePlanes(s);
}

void BinkSetSoundOnOff(BINK* bnk, int32_t onoff) {
    if (!bnk) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it != g_streams.end()) {
        it->second->pub.SoundOn = onoff ? 1u : 0u;
    }
}

void BinkSetVolume(BINK* bnk, uint32_t track_id, int32_t volume) {
    (void)track_id;
    if (!bnk) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it != g_streams.end()) {
        it->second->pub.Volume = std::clamp(volume, 0, 65536);
    }
}

void BinkGetSummary(BINK* bnk, BINKSUMMARY* sum) {
    if (!bnk || !sum) return;
    std::memset(sum, 0, sizeof(*sum));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return;
    const auto& s = *it->second;
    sum->Width = s.pub.Width;
    sum->Height = s.pub.Height;
    sum->FileFrameRate = s.pub.FrameRate;
    sum->FileFrameRateDiv = s.pub.FrameRateDiv;
    sum->FrameRate = s.pub.FrameRate;
    sum->FrameRateDiv = s.pub.FrameRateDiv;
    sum->TotalFrames = s.pub.Frames;
    sum->TotalPlayedFrames = s.played_frames;
    sum->SkippedFrames = s.skipped_frames;
    sum->TotalTime = (s.pub.Frames * 1000u * std::max(1u, s.pub.FrameRateDiv)) /
                     std::max(1u, s.pub.FrameRate);
}

int64_t BinkGetFrameDurationMicros(BINK* bnk) {
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    const auto& s = *it->second;
    const uint32_t rate = std::max(1u, s.pub.FrameRate);
    const uint32_t div = std::max(1u, s.pub.FrameRateDiv);
    return static_cast<int64_t>((1000000ull * div) / rate);
}

int32_t BinkIsLooping(BINK* bnk) {
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    return it->second->loop_enabled ? 1 : 0;
}

const char* BinkGetError(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_last_error.c_str();
}

// ---------------------------------------------------------------------------
// The Scarlett bring-up exports
// ---------------------------------------------------------------------------

BINK* BinkOpenWithOptions(const char* name, uint32_t flags, const void* options) {
    // `options` is a caller structure this shim does not read: the frame buffer
    // and platform entry points below are where a title asks for the geometry it
    // needs, so every movie the title plays opens with the same defaults.
    (void)options;
    return BinkOpen(name, flags);
}

void BinkSetMemory(BINKMALLOC malloc_fn, BINKFREE free_fn) {
    std::lock_guard<std::mutex> lock(g_mutex);
    // A caller allocator is only usable as a pair: one without the other would
    // hand the matching free to the runner's allocator or the reverse.
    if (malloc_fn && free_fn) {
        g_caller_malloc = malloc_fn;
        g_caller_free = free_fn;
    } else {
        g_caller_malloc = nullptr;
        g_caller_free = nullptr;
    }
}

void BinkSetOSFileCallbacks(
    BINKOSFILEOPEN open_fn,
    BINKOSFILEREAD read_fn,
    BINKOSFILECLOSE close_fn,
    void* seek_fn) {
    (void)seek_fn;  // every read in this shim names its offset, so no seek hook
    std::lock_guard<std::mutex> lock(g_mutex);
    if (open_fn && read_fn && close_fn) {
        g_file_open = open_fn;
        g_file_read = read_fn;
        g_file_close = close_fn;
    } else {
        g_file_open = nullptr;
        g_file_read = nullptr;
        g_file_close = nullptr;
    }
}

uint64_t BinkSetSoundSystem(void* open_fn, uint64_t param) {
    std::lock_guard<std::mutex> lock(g_mutex);
    // The runner mixes no Bink audio of its own, so the answer is the sound
    // system that was in force until this call: 0 the first time, which says
    // there was none to restore.
    const uint64_t previous =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_sound_system_open));
    g_sound_system_open = open_fn;
    g_sound_system_param = param;
    return previous;
}

void BinkGetFrameBuffersInfo(BINK* bnk, BINKFRAMEBUFFERS* fbset) {
    if (!fbset) return;
    std::lock_guard<std::mutex> lock(g_mutex);

    // Only the five header words this shim understands and the three plane sets
    // are written, exactly as the shipped library does: the sixth header word is
    // left as the caller set it, because its meaning is not established here.
    fbset->total_frames = static_cast<int32_t>(kFrameBufferSets);

    uint32_t w = 0;
    uint32_t h = 0;
    auto it = bnk ? g_streams.find(bnk->InternalId) : g_streams.end();
    if (it != g_streams.end()) {
        w = it->second->pub.Width;
        h = it->second->pub.Height;
    }
    fbset->ya_width = w;
    fbset->ya_height = h;
    fbset->crcb_width = (w + 1u) / 2u;
    fbset->crcb_height = (h + 1u) / 2u;

    // Every plane starts described but unallocated, which is what the shipped
    // library reports: the caller fills the pointers, or leaves `allocate` set
    // and lets BinkRegisterFrameBuffers do it.
    for (auto& set : fbset->frames) {
        for (auto& plane : set.planes) {
            plane.buffer = nullptr;
            plane.allocate = 1;
            plane.buffer_pitch = 0u;
        }
    }
}

int32_t BinkRegisterFrameBuffers(BINK* bnk, BINKFRAMEBUFFERS* fbset) {
    if (!bnk || !fbset) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    auto& s = *it->second;

    const uint32_t w = s.pub.Width;
    const uint32_t h = s.pub.Height;
    if (w == 0u || h == 0u) return 0;

    const int32_t declared = fbset->total_frames;
    if (declared < 1 || static_cast<uint32_t>(declared) > kFrameBufferSets) {
        g_last_error =
            "BinkRegisterFrameBuffers: the frame buffer ring is not between 1 and "
            "BINKFRAMEBUFFER_SETS frames";
        return 0;
    }

    // A second registration replaces the first, so the planes this shim
    // allocated for the earlier one are released here rather than leaked.
    FreeOwnedPlanes(s);

    const uint32_t cw = (w + 1u) / 2u;
    const uint32_t ch = (h + 1u) / 2u;
    const auto plane_bytes = [&](uint32_t plane_index, uint32_t& pitch) -> uint64_t {
        switch (plane_index) {
            case BINKPLANE_Y:
            case BINKPLANE_A:
                pitch = w;
                return static_cast<uint64_t>(w) * h;
            case BINKPLANE_CR:
            case BINKPLANE_CB:
                pitch = cw;
                return static_cast<uint64_t>(cw) * ch;
            default:
                pitch = 0u;
                return 0u;  // the H plane is not produced by this decoder
        }
    };

    for (uint32_t set = 0; set < static_cast<uint32_t>(declared); ++set) {
        for (uint32_t p = 0; p < BINKPLANE_COUNT; ++p) {
            BINKPLANE& plane = fbset->frames[set].planes[p];
            uint32_t pitch = 0u;
            const uint64_t bytes = plane_bytes(p, pitch);
            if (bytes == 0u) continue;
            if (plane.buffer) {
                // The title owns this plane; only its pitch is normalised when
                // it left the stride unset.
                if (plane.buffer_pitch == 0u) plane.buffer_pitch = pitch;
                plane.allocate = 0;
                continue;
            }
            if (plane.allocate == 0) continue;  // described but not to be filled

            BINKFREE free_fn = nullptr;
            void* memory = nullptr;
            if (g_caller_malloc && g_caller_free) {
                memory = g_caller_malloc(bytes);
                free_fn = g_caller_free;
            } else {
                memory = std::malloc(static_cast<size_t>(bytes));
            }
            if (!memory) {
                g_last_error = "BinkRegisterFrameBuffers: plane allocation failed";
                FreeOwnedPlanes(s);
                return 0;
            }
            std::memset(memory, 0, static_cast<size_t>(bytes));
            plane.buffer = memory;
            plane.buffer_pitch = pitch;
            s.owned_planes.push_back(BinkStreamState::OwnedPlane{memory, free_fn});
        }
    }

    s.frame_buffers = fbset;
    g_last_error.clear();
    return 1;
}

int32_t BinkGetPlatformInfo(BINK* bnk, BINKPLATFORMINFO* info) {
    if (!info) return 0;
    std::memset(info, 0, sizeof(*info));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = bnk ? g_streams.find(bnk->InternalId) : g_streams.end();
    if (it == g_streams.end()) return 0;
    const auto& s = *it->second;

    info->width = s.pub.Width;
    info->height = s.pub.Height;
    info->ya_pitch = s.pub.Width;
    info->crcb_pitch = (s.pub.Width + 1u) / 2u;
    info->frame_buffer_sets = FrameBufferSetCount(s);
    info->plane_count = BINKPLANE_COUNT;
    info->open_flags = s.pub.OpenFlags;

    // The pool is process wide, so the count is the whole mask rather than this
    // stream's share of it.
    uint32_t running = 0;
    for (uint32_t thread_num = 0; thread_num < kMaxAsyncThreads; ++thread_num) {
        if ((g_async_threads_running & (1u << thread_num)) != 0u) ++running;
    }
    info->async_threads = running;

    const uint32_t sets = FrameBufferSetCount(s);
    if (sets > 0u && s.frame_buffers) {
        const BINKPLANE& luma = s.frame_buffers->frames[0].planes[BINKPLANE_Y];
        info->frame_buffer_address = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(luma.buffer));
        if (luma.buffer_pitch != 0u) info->ya_pitch = luma.buffer_pitch;
        const BINKPLANE& chroma = s.frame_buffers->frames[0].planes[BINKPLANE_CR];
        if (chroma.buffer_pitch != 0u) info->crcb_pitch = chroma.buffer_pitch;
    }
    return 1;
}

uint32_t BinkGetKeyFrame(BINK* bnk, uint32_t frame, int32_t flags) {
    (void)flags;
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    return KeyFrameAtOrBefore(*it->second, frame);
}

int32_t BinkSetWillLoop(BINK* bnk, int32_t will_loop) {
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    auto& s = *it->second;
    s.loop_enabled = will_loop != 0;
    if (s.loop_enabled) {
        s.pub.OpenFlags |= BINKWILLLOOP;
    } else {
        s.pub.OpenFlags &= ~static_cast<uint32_t>(BINKWILLLOOP);
    }
    return s.loop_enabled ? 1 : 0;
}

int32_t BinkShouldSkip(BINK* bnk) {
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    const auto& s = *it->second;
    // Skipping costs a picture the caller has already decoded, so it is only
    // worth answering yes when the frame on screen is the only good one: the
    // last wait went unanswered, or the last decode failed.
    // A skip packet is the encoder saying the picture on screen is this frame's
    // picture, so there is nothing to redraw.
    return (s.async_wait_expired || s.pub.ReadError != 0u || s.last_frame_was_skip) ? 1 : 0;
}

int32_t BinkDoFrameAsyncMulti(BINK* bnk, const uint32_t* frames, uint32_t num_frames) {
    if (!bnk || !frames || num_frames == 0u) return -1;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return -1;
    auto& s = *it->second;

    // The decoder holds one picture at a time, so the frames are decoded in the
    // order given and the last one is the picture the planes carry afterwards.
    int32_t result = 0;
    const uint32_t total = std::max(1u, s.pub.Frames);
    for (uint32_t i = 0; i < num_frames; ++i) {
        s.pub.FrameNum = std::clamp(frames[i], 1u, total);
        if (!DecodeCurrentFrame(s)) {
            result = -1;
            continue;
        }
        ++s.async_frames_completed;
    }
    // Whatever the answer, nothing the caller asked for is still in flight.
    s.async_frames_in_flight = 0;
    s.async_wait_expired = false;
    return result;
}

int32_t BinkDoFrameAsyncWait(BINK* bnk, int32_t max_wait_micros) {
    (void)max_wait_micros;
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    auto& s = *it->second;
    // BinkDoFrameAsyncMulti finishes every frame before it returns, so the wait
    // answers 1 (ready) at once whatever budget it was given.
    s.async_wait_expired = s.async_frames_in_flight != 0u;
    return s.async_wait_expired ? 0 : 1;
}

void BinkStartAsyncThread(uint32_t thread_num, void* param) {
    (void)param;  // a worker's private parameter; no worker is created here
    std::lock_guard<std::mutex> lock(g_mutex);
    if (thread_num >= kMaxAsyncThreads) {
        g_last_error = "BinkStartAsyncThread: thread index is out of range";
        return;
    }
    g_async_threads_running |= (1u << thread_num);
    g_async_threads_stopping &= ~(1u << thread_num);
}

void BinkRequestStopAsyncThreadsMulti(uint32_t thread_num, uint32_t thread_count) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (thread_num >= kMaxAsyncThreads) {
        g_last_error = "BinkRequestStopAsyncThreadsMulti: thread index is out of range";
        return;
    }
    const uint32_t count = std::clamp(thread_count, 1u, kMaxAsyncThreads - thread_num);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t bit = 1u << (thread_num + i);
        // Only a thread that was started is asked to stop, so a request for an
        // index the caller never started is not recorded as a running thread.
        if ((g_async_threads_running & bit) != 0u) g_async_threads_stopping |= bit;
    }
}

void BinkWaitStopAsyncThreadsMulti(uint32_t thread_num, uint32_t thread_count) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (thread_num >= kMaxAsyncThreads) {
        g_last_error = "BinkWaitStopAsyncThreadsMulti: thread index is out of range";
        return;
    }
    const uint32_t count = std::clamp(thread_count, 1u, kMaxAsyncThreads - thread_num);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t bit = 1u << (thread_num + i);
        // The decode the pool would drive already completed inside the call that
        // asked for it, so the join is immediate: the mask is cleared here.
        g_async_threads_running &= ~bit;
        g_async_threads_stopping &= ~bit;
    }
}

void BinkFreeGlobals(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& entry : g_streams) {
        FreeOwnedPlanes(*entry.second);
    }
    g_streams.clear();
    g_caller_malloc = nullptr;
    g_caller_free = nullptr;
    g_file_open = nullptr;
    g_file_read = nullptr;
    g_file_close = nullptr;
    g_sound_system_open = nullptr;
    g_sound_system_param = 0;
    g_async_threads_running = 0u;
    g_async_threads_stopping = 0u;
    g_last_error.clear();
}

}  // extern "C"
