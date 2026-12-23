// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_BINK2 1
#include "blackwall/middleware/bink2_abi.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

// Async decode threads are process-wide in the Bink 2 API (none of the three
// pool entry points names a stream), so the pool bookkeeping lives here rather
// than in a stream. Eight is the widest pool a caller may ask for; a wider index
// is refused instead of growing a table.
constexpr uint32_t kMaxAsyncThreads = 8u;
// The frame buffer ring the title registers: frame `n` decodes into set
// `n % BINKFRAMEBUFFER_SETS`.
constexpr uint32_t kFrameBufferSets = BINKFRAMEBUFFER_SETS;

// ---------------------------------------------------------------------------
// Audio track state
// ---------------------------------------------------------------------------
//
// A stream's audio is a transform codec: each packet carries the quantization
// step of every band, a DC coefficient and run-length/Huffman coded AC
// coefficients per channel, and the packet's PCM is the inverse MDCT of that
// spectrum, windowed and overlap-added onto the tail of the packet before it.
// The track keeps the tail (the overlap) and the PCM decoded but not yet
// handed to the caller, so consecutive packets are one continuous waveform.

constexpr uint32_t kAudioBandCount = 21u;
constexpr uint32_t kAudioMaxPacketSamples = 2048u;
constexpr uint32_t kAudioMaxChannels = 2u;
// A decoded-but-unread audio buffer is bounded so a title that never reads its
// audio cannot grow one packet at a time without end.
constexpr size_t kAudioMaxQueuedSamples = 1ull << 20;

// The inverse transform a track's packets use. The id is carried by a version 2
// audio packet and by the per-track format record of a `KB2` header revision
// that declares track formats; the values are this decoder's own.
constexpr uint32_t kAudioTransformMdct = 0u;  // lapped MDCT, sine window, 50% overlap
constexpr uint32_t kAudioTransformDct4 = 1u;  // block DCT-IV, packets independent
constexpr uint32_t kAudioTransformRdft = 2u;  // lapped inverse real DFT, 50% overlap
constexpr uint32_t kAudioTransformUndeclared = 0xFFFFFFFFu;

// BinkSetSoundTrack's "decode every track" selection.
constexpr uint32_t kAllAudioTracks = 0xFFFFFFFFu;

// A decoded picture in the form the decoder produces it: planes at their own
// resolutions, never converted through RGB.
struct DecodedPicture {
    uint32_t width = 0;
    uint32_t height = 0;
    bool has_alpha = false;
    bool valid = false;
    std::vector<uint8_t> y;
    std::vector<uint8_t> cb;
    std::vector<uint8_t> cr;
    std::vector<uint8_t> a;
};

struct AudioTrackState {
    uint32_t sample_rate = 0;
    uint32_t channels = 0;
    uint32_t bits_per_sample = 16;
    // Overlap tail of each channel, `samples_per_packet` long.
    std::vector<std::vector<float>> overlap;
    uint32_t samples_per_packet = 0;
    uint32_t packets = 0;
    // Interleaved 16-bit PCM decoded and waiting to be read.
    std::vector<int16_t> pcm;
    size_t pcm_read = 0;
    // The inverse transform this track's packets use, and whether the container
    // declared the format up front (a revision 'h'/'i' format record) rather
    // than leaving it to the first packet to state.
    uint32_t transform = kAudioTransformMdct;
    bool format_declared = false;
    // The stream position of the next PCM sample a read will hand out, in
    // samples from the start of the movie. Reads advance it, a seek resets it
    // to the seeked frame's own position, and the timestamp a caller asks for
    // is this count in microseconds of the track's sample rate.
    uint64_t next_sample = 0;
};

// Forward declared here: the stream caches the open file the frame decoder
// reads through, and the class is defined further down beside the decoder.
class FrameSource;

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
    // Set when the caller asked for a headless run: frames are still numbered
    // and paced, but no payload is read.
    bool skip_decode = false;

    // The picture the current frame decoded to, in the decoder's own planes,
    // and the one the frame before it left behind. A payload that decodes to
    // planes (a macroblock frame) sets `picture`, so the registered frame
    // buffers receive those planes directly rather than a value derived back
    // out of the RGBA copy, and an inter frame predicts from `reference_picture`.
    DecodedPicture picture;
    DecodedPicture reference_picture;

    // One entry per audio track the container declares.
    std::vector<AudioTrackState> tracks;
    // The track BinkSetSoundTrack selected, or kAllAudioTracks: the packets of
    // a track the caller did not select are walked over without decoding.
    uint32_t selected_track = kAllAudioTracks;
    // The frame BinkGoto already decoded in the seek itself, so the BinkDoFrame
    // that follows does not decode it a second time (and queue its audio
    // twice). Zero when the last seek landed on nothing decodable.
    uint32_t seek_decoded_frame = 0;
    bool seek_decoded_was_skip = false;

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

    // The open file the frame decoder reads through, opened on the first frame
    // that needs it and kept for the stream's lifetime so a movie with an
    // audio track and hundreds of frames does not reopen the file per frame.
    std::unique_ptr<FrameSource> frame_source;

    ~BinkStreamState();
};

// A headless bring-up run still opens, seeks and presents the movie; what it
// does not need is the pixel work. `BLACKWALL_SKIP_BINK=1` says so: the stream
// keeps its container metadata and its timing, reports every frame as decoded,
// and never reads a frame payload. The picture stays whatever the shim has, so
// a caller that draws it draws the neutral frame rather than a black hole.
bool SkipBinkFromEnvironment() {
    // The host's own environment read: the shim builds with the host CRT's
    // deprecation warnings turned into errors, so it asks Windows directly on
    // Windows and the C library everywhere else.
    char buffer[16] = {};
#if defined(_WIN32)
    const unsigned long read =
        GetEnvironmentVariableA("BLACKWALL_SKIP_BINK", buffer, sizeof(buffer));
    if (read == 0ul || read >= sizeof(buffer)) return false;
#else
    const char* value = std::getenv("BLACKWALL_SKIP_BINK");
    if (value == nullptr) return false;
    std::strncpy(buffer, value, sizeof(buffer) - 1u);
#endif
    return !(buffer[0] == '0' && buffer[1] == '\0');
}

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

// The process-wide async pool mask the title starts and stops, with one real
// worker thread per started slot and a queue of frame jobs between them.
// BinkDoFrameAsyncMulti hands a job to the pool and returns; the worker decodes
// the frames one at a time and clears the stream's in-flight count, which is
// what BinkWait and BinkDoFrameAsyncWait observe.
uint32_t g_async_threads_running = 0;
uint32_t g_async_threads_stopping = 0;
std::condition_variable g_async_cv;
std::thread g_async_workers[kMaxAsyncThreads];

struct AsyncBinkJob {
    uint64_t stream_id = 0;
    std::vector<uint32_t> frames;
};
std::deque<AsyncBinkJob> g_async_jobs;
// Test-only count of the frames decoded on a pool worker, so the async test can
// tell a real worker decode from an inline fallback.
std::atomic<uint64_t> g_async_worker_decoded{0};

uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t ReadLe16(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8);
}

uint8_t ClampSample(int32_t value) {
    return static_cast<uint8_t>(std::clamp(value, 0, 255));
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

// The AC tail of one 8x8 block: a zero-run length plus a Huffman-coded
// magnitude and a sign, repeated until the block's end-of-block bit. This is
// the one coefficient reader the video transform and the audio transform both
// use, so a coefficient stream means the same thing in either.
bool DecodeAcCoefficients(BitReader& br, float* coeffs, float quant_scale) {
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
        const float value = static_cast<float>(magnitude) * quant_scale * DequantWeight(k);
        coeffs[kZigzag[k]] = sign ? -value : value;
        ++k;
    }
    return true;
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

            if (!DecodeAcCoefficients(br, coeffs, static_cast<float>(quant_scale))) return false;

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

// ---------------------------------------------------------------------------
// Motion-compensated macroblock video (`B2MB`)
// ---------------------------------------------------------------------------
//
// The `B2BS` payload above codes three independent planes. A `B2MB` payload is
// the same transform codec with prediction in front of it: the picture is cut
// into 16x16 luma macroblocks, each one states whether it is coded on its own
// (intra) or predicted from the picture before it (inter) with a motion vector
// transmitted in half-pel units, and the residual of every 8x8 block is then
// the ordinary zigzag/Huffman/DCT block the `B2BS` path already reads. The
// reconstruction is planar - luma, both chroma planes and an optional alpha
// plane at their own resolutions - and that is what the registered frame
// buffers receive, so a title's own YUV shader reads the decoder's planes
// rather than a value derived back out of an RGBA copy.

// One plane of quantized residuals. The samples are signed corrections around
// zero (the caller adds them to the prediction), so this is the block reader of
// `DecodeBlockGrid` without the 128 level shift and without the byte clamp.
struct ResidualPlane {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<int16_t> samples;
};

bool DecodeResidualGrid(BitReader& br, uint32_t blocks_x, uint32_t blocks_y, ResidualPlane& out) {
    if (blocks_x == 0u || blocks_y == 0u) return false;
    if (blocks_x > kMaxBinkBlocksPerAxis || blocks_y > kMaxBinkBlocksPerAxis) return false;
    const uint32_t grid_width = blocks_x * 8u;
    const uint32_t grid_height = blocks_y * 8u;
    const size_t grid_samples = static_cast<size_t>(grid_width) * grid_height;
    if (grid_samples > kMaxBinkPlaneSamples) return false;

    uint32_t quant_scale = 0;
    if (!br.ReadBits(7, quant_scale)) return false;
    if (quant_scale == 0u) quant_scale = 1u;

    out.width = grid_width;
    out.height = grid_height;
    out.samples.assign(grid_samples, 0);

    float coeffs[64];
    float pixels[64];
    for (uint32_t by = 0; by < blocks_y; ++by) {
        for (uint32_t bx = 0; bx < blocks_x; ++bx) {
            for (float& c : coeffs) c = 0.0f;
            int32_t dc = 0;
            if (!br.ReadSigned(12, dc)) return false;
            coeffs[0] = static_cast<float>(dc) * static_cast<float>(quant_scale);
            if (!DecodeAcCoefficients(br, coeffs, static_cast<float>(quant_scale))) return false;
            Idct8x8(coeffs, pixels);
            for (uint32_t y = 0; y < 8; ++y) {
                for (uint32_t x = 0; x < 8; ++x) {
                    const long rounded = std::lround(pixels[static_cast<size_t>(y) * 8u + x]);
                    out.samples[static_cast<size_t>(by * 8u + y) * grid_width + (bx * 8u + x)] =
                        static_cast<int16_t>(std::clamp<long>(rounded, -4096, 4096));
                }
            }
        }
    }
    return true;
}

// Bilinear sample of one plane at a half-sample coordinate. `x_half`/`y_half`
// are in half-sample units, so `2 * x` is the centre of sample `x`; a plane
// edge repeats its last sample rather than reading past it, which is what a
// motion vector pointing off the picture has to mean.
uint8_t BilinearSample(
    const std::vector<uint8_t>& plane,
    uint32_t pitch,
    uint32_t plane_w,
    uint32_t plane_h,
    int32_t x_half,
    int32_t y_half) {
    if (plane.empty() || pitch == 0u || plane_w == 0u || plane_h == 0u) return 128u;
    const int32_t x0 = x_half >> 1;
    const int32_t y0 = y_half >> 1;
    const uint32_t fx = static_cast<uint32_t>(x_half & 1);
    const uint32_t fy = static_cast<uint32_t>(y_half & 1);
    const auto clamp_x = [plane_w](int32_t v) {
        return static_cast<uint32_t>(std::clamp<int32_t>(v, 0, static_cast<int32_t>(plane_w) - 1));
    };
    const auto clamp_y = [plane_h](int32_t v) {
        return static_cast<uint32_t>(std::clamp<int32_t>(v, 0, static_cast<int32_t>(plane_h) - 1));
    };
    const auto at = [&](uint32_t x, uint32_t y) -> uint32_t {
        return plane[static_cast<size_t>(y) * pitch + x];
    };
    const uint32_t xa = clamp_x(x0);
    const uint32_t xb = clamp_x(x0 + 1);
    const uint32_t ya = clamp_y(y0);
    const uint32_t yb = clamp_y(y0 + 1);
    const uint32_t top = at(xa, ya) * (2u - fx) + at(xb, ya) * fx;
    const uint32_t bottom = at(xa, yb) * (2u - fx) + at(xb, yb) * fx;
    const uint32_t value = top * (2u - fy) + bottom * fy;
    return static_cast<uint8_t>((value + 2u) / 4u);
}

// Intra prediction for one macroblock: the mean of the column to its left and
// the row above it, which are already reconstructed because macroblocks are
// coded in raster order. The first macroblock has neither and predicts the
// neutral level.
int32_t IntraMacroblockPrediction(
    const std::vector<uint8_t>& plane,
    uint32_t pitch,
    uint32_t plane_w,
    uint32_t plane_h,
    uint32_t x,
    uint32_t y,
    uint32_t size) {
    int64_t sum = 0;
    int64_t count = 0;
    if (x > 0u) {
        for (uint32_t r = 0; r < size && y + r < plane_h; ++r) {
            sum += plane[static_cast<size_t>(y + r) * pitch + (x - 1u)];
            ++count;
        }
    }
    if (y > 0u) {
        for (uint32_t c = 0; c < size && x + c < plane_w; ++c) {
            sum += plane[static_cast<size_t>(y - 1u) * pitch + (x + c)];
            ++count;
        }
    }
    if (count == 0) return 128;
    return static_cast<int32_t>(sum / count);
}

// One macroblock's coding decision: intra, inter with a half-pel vector, or
// skip (prediction only, no residual).
struct MacroblockCoding {
    uint32_t mode = 0u;  // 0 = intra, 1 = inter with a motion vector, 2 = skip
    int32_t mv_x = 0;    // half-pel units of the luma plane
    int32_t mv_y = 0;
};

constexpr uint32_t kVideoMacroblockSize = 16u;
// Ceiling on a macroblock grid, so a crafted frame cannot drive an allocation
// through its macroblock counts any more than through its block counts.
constexpr uint32_t kMaxBinkMacroblocksPerAxis = 512u;

// Reconstructs the macroblock rows `[mb_row_begin, mb_row_end)` of one plane
// into `out`, which the caller has already filled with the neutral level. Each
// macroblock covers an `mb_extent` x `mb_extent` region of this plane (16 for a
// luma or alpha plane, 8 for a chroma plane one plane down), so `x0`/`y0` are
// `mx`/`my` times that extent and the field is indexed relative to the band's
// first row. `residual_row_begin` is the plane row the residual grid starts at
// (a whole-frame grid starts at row 0, a slice's grid at its own first row).
// Mode 2 (skip) predicts without a residual: from the reference at a zero
// vector when there is one, and from the spatial prediction otherwise.
template <typename PlaneFn>
void ReconstructMacroblockRows(
    const std::vector<MacroblockCoding>& field,
    uint32_t mb_cols,
    uint32_t mb_row_begin,
    uint32_t mb_row_end,
    uint32_t mb_extent,
    uint32_t residual_row_begin,
    uint32_t plane_w,
    uint32_t plane_h,
    uint32_t plane_pitch,
    const ResidualPlane& residual,
    const std::vector<uint8_t>* reference,
    uint32_t reference_pitch,
    std::vector<uint8_t>& out,
    PlaneFn&& motion_scale_x) {
    for (uint32_t my = mb_row_begin; my < mb_row_end; ++my) {
        for (uint32_t mx = 0; mx < mb_cols; ++mx) {
            const MacroblockCoding& coding =
                field[static_cast<size_t>(my - mb_row_begin) * mb_cols + mx];
            const uint32_t x0 = mx * mb_extent;
            const uint32_t y0 = my * mb_extent;
            if (x0 >= plane_w || y0 >= plane_h) continue;
            const uint32_t x_end = std::min(x0 + mb_extent, plane_w);
            const uint32_t y_end = std::min(y0 + mb_extent, plane_h);
            const auto residual_at = [&](uint32_t x, uint32_t y) -> int16_t {
                if (residual.width == 0u || x >= residual.width) return 0;
                const uint32_t row = y - residual_row_begin;
                if (row >= residual.height) return 0;
                return residual.samples[static_cast<size_t>(row) * residual.width + x];
            };

            if (coding.mode == 0u || reference == nullptr || reference->empty()) {
                // Intra, or a skip with no reference to copy: the mean of the
                // column to the left and the row above, which are already
                // reconstructed because macroblocks are coded in raster order.
                const int32_t dc = IntraMacroblockPrediction(out, plane_pitch, plane_w, plane_h, x0,
                                                             y0, mb_extent);
                for (uint32_t y = y0; y < y_end; ++y) {
                    for (uint32_t x = x0; x < x_end; ++x) {
                        const int16_t r = (coding.mode == 0u) ? residual_at(x, y) : static_cast<int16_t>(0);
                        out[static_cast<size_t>(y) * plane_pitch + x] = ClampSample(dc + r);
                    }
                }
                continue;
            }

            // The luma vector is in half-pel luma units; a subsampled plane
            // moves by half of it in its own half-pel units, which is the same
            // picture displacement one plane down. A skip moves by nothing.
            const int32_t plane_mv_x = (coding.mode == 1u) ? motion_scale_x(coding.mv_x) : 0;
            const int32_t plane_mv_y = (coding.mode == 1u) ? motion_scale_x(coding.mv_y) : 0;
            for (uint32_t y = y0; y < y_end; ++y) {
                for (uint32_t x = x0; x < x_end; ++x) {
                    const int32_t sx_half = static_cast<int32_t>(2u * x) + plane_mv_x;
                    const int32_t sy_half = static_cast<int32_t>(2u * y) + plane_mv_y;
                    const uint8_t predicted = BilinearSample(*reference, reference_pitch, plane_w, plane_h,
                                                             sx_half, sy_half);
                    const int16_t r = (coding.mode == 2u) ? static_cast<int16_t>(0) : residual_at(x, y);
                    out[static_cast<size_t>(y) * plane_pitch + x] =
                        ClampSample(static_cast<int32_t>(predicted) + r);
                }
            }
        }
    }
}

// Builds the planar picture a `B2MB` payload describes. `reference` is the
// picture the previous frame decoded to, or null when there is none (an inter
// macroblock then has nothing to predict from, which is refused rather than
// guessed at).
bool DecodeMacroblockFrame(
    const std::vector<uint8_t>& payload,
    uint32_t w,
    uint32_t h,
    const DecodedPicture* reference,
    DecodedPicture& out,
    std::string& error) {
    if (payload.size() < kBitstreamFrameHeaderBytes) {
        error = "Bink 2 macroblock frame is truncated";
        return false;
    }
    if (payload[4] != 1u) {
        error = "Bink 2 macroblock frame version is not supported";
        return false;
    }
    const uint8_t flags = payload[5];
    if (payload[6] != 0u || payload[7] != 0u) {
        error = "Bink 2 macroblock frame reserved bytes are not zero";
        return false;
    }
    if (w == 0u || h == 0u || w > kMaxBinkDimension || h > kMaxBinkDimension) {
        error = "Bink 2 macroblock frame dimensions are out of range";
        return false;
    }
    const bool has_alpha = (flags & 1u) != 0u;
    const bool is_inter = (flags & 2u) != 0u;
    if (is_inter && (reference == nullptr || !reference->valid || reference->width != w ||
                     reference->height != h)) {
        error = "Bink 2 inter frame has no reference picture";
        return false;
    }

    BitReader br(payload.data() + kBitstreamFrameHeaderBytes, payload.size() - kBitstreamFrameHeaderBytes);
    uint32_t mb_cols = 0;
    uint32_t mb_rows = 0;
    if (!br.ReadBits(16, mb_cols) || !br.ReadBits(16, mb_rows)) {
        error = "Bink 2 macroblock frame is truncated";
        return false;
    }
    const uint32_t expected_cols = (w + kVideoMacroblockSize - 1u) / kVideoMacroblockSize;
    const uint32_t expected_rows = (h + kVideoMacroblockSize - 1u) / kVideoMacroblockSize;
    if (mb_cols == 0u || mb_rows == 0u || mb_cols > kMaxBinkMacroblocksPerAxis ||
        mb_rows > kMaxBinkMacroblocksPerAxis) {
        error = "Bink 2 macroblock grid is out of range";
        return false;
    }
    if (mb_cols != expected_cols || mb_rows != expected_rows) {
        error = "Bink 2 macroblock grid does not cover the frame";
        return false;
    }

    std::vector<MacroblockCoding> field(static_cast<size_t>(mb_cols) * mb_rows);
    for (auto& coding : field) {
        uint32_t mode = 0;
        if (!br.ReadBits(2, mode)) {
            error = "Bink 2 macroblock frame is truncated";
            return false;
        }
        if (mode > 1u) {
            error = "Bink 2 macroblock coding mode is not supported";
            return false;
        }
        coding.mode = mode;
        if (mode == 1u) {
            int32_t mv_x = 0;
            int32_t mv_y = 0;
            if (!br.ReadSigned(9, mv_x) || !br.ReadSigned(9, mv_y)) {
                error = "Bink 2 macroblock motion vector is truncated";
                return false;
            }
            coding.mv_x = mv_x;
            coding.mv_y = mv_y;
        }
    }

    const uint32_t cw = (w + 1u) / 2u;
    const uint32_t ch = (h + 1u) / 2u;
    const auto blocks_of = [](uint32_t dimension) { return (dimension + 7u) / 8u; };

    ResidualPlane residual_y;
    ResidualPlane residual_cb;
    ResidualPlane residual_cr;
    ResidualPlane residual_a;
    if (!DecodeResidualGrid(br, blocks_of(w), blocks_of(h), residual_y) ||
        !DecodeResidualGrid(br, blocks_of(cw), blocks_of(ch), residual_cb) ||
        !DecodeResidualGrid(br, blocks_of(cw), blocks_of(ch), residual_cr)) {
        error = "Bink 2 macroblock residual is malformed or truncated";
        return false;
    }
    if (has_alpha && !DecodeResidualGrid(br, blocks_of(w), blocks_of(h), residual_a)) {
        error = "Bink 2 macroblock alpha residual is malformed or truncated";
        return false;
    }
    if (!br.ok()) {
        error = "Bink 2 macroblock frame is truncated";
        return false;
    }

    const std::vector<uint8_t>* reference_y = is_inter ? &reference->y : nullptr;
    const std::vector<uint8_t>* reference_cb = is_inter ? &reference->cb : nullptr;
    const std::vector<uint8_t>* reference_cr = is_inter ? &reference->cr : nullptr;
    const uint32_t reference_pitch = is_inter ? reference->width : 0u;
    const uint32_t reference_chroma_pitch = is_inter ? (reference->width + 1u) / 2u : 0u;

    DecodedPicture picture;
    picture.width = w;
    picture.height = h;
    picture.has_alpha = has_alpha;

    picture.y.assign(static_cast<size_t>(w) * h, 128u);
    picture.cb.assign(static_cast<size_t>(cw) * ch, 128u);
    picture.cr.assign(static_cast<size_t>(cw) * ch, 128u);
    picture.a.assign(static_cast<size_t>(w) * h, 128u);
    ReconstructMacroblockRows(field, mb_cols, 0u, mb_rows, kVideoMacroblockSize, 0u, w, h, w,
                              residual_y, reference_y, reference_pitch, picture.y,
                              [](int32_t mv) { return mv; });
    const auto chroma_motion = [](int32_t mv) {
        // One plane down, the same picture displacement is half as many
        // half-samples: the division truncates toward zero on purpose, so both
        // signs of a vector resolve the same way.
        return mv / 2;
    };
    // A chroma plane is subsampled one step in each direction, so one macroblock
    // covers an 8x8 chroma region: half the 16-sample luma extent. Walking it at
    // the luma extent would skip every other macroblock's chroma and spread the
    // first one over four times the region it codes.
    constexpr uint32_t kChromaMacroblockExtent = 8u;
    ReconstructMacroblockRows(field, mb_cols, 0u, mb_rows, kChromaMacroblockExtent, 0u, cw, ch, cw,
                              residual_cb, reference_cb, reference_chroma_pitch, picture.cb,
                              chroma_motion);
    ReconstructMacroblockRows(field, mb_cols, 0u, mb_rows, kChromaMacroblockExtent, 0u, cw, ch, cw,
                              residual_cr, reference_cr, reference_chroma_pitch, picture.cr,
                              chroma_motion);
    if (has_alpha) {
        ReconstructMacroblockRows(field, mb_cols, 0u, mb_rows, kVideoMacroblockSize, 0u, w, h, w,
                                  residual_a, is_inter ? &reference->a : nullptr, reference_pitch,
                                  picture.a, [](int32_t mv) { return mv; });
    }

    picture.valid = true;
    out = std::move(picture);
    return true;
}

// ---------------------------------------------------------------------------
// Slice-coded macroblock frames (`B2SL`) and the in-loop deblocking filter
// ---------------------------------------------------------------------------
//
// A `B2MB` payload codes the whole frame as one macroblock grid. A `B2SL`
// payload codes the same transform codec cut into horizontal slices: each
// slice states its own macroblock rows, its own coding decisions (intra, inter
// with a motion vector, or skip) and its own residual grids, so an encoder can
// spend its bits where the picture moved and a decoder can stop at the first
// slice that fails to parse. Three things differ from `B2MB`, and all three are
// this decoder's own clean-room rules, stated where they are defined:
//
//  * a skip macroblock (mode 2) predicts without a residual - from the
//    reference at a zero vector when the frame is inter, from the spatial
//    prediction otherwise - and transmits no vector and no coefficients;
//  * each chroma 8x8 region is coded by the macroblock that covers it, where
//    `B2MB` reconstructs the whole chroma plane from the first macroblock's
//    decision (kept exactly as it is for that payload);
//  * the frame carries a four-bit deblocking strength, and when it is not
//    zero the reconstructed luma and chroma planes are deblocked across every
//    internal 8-sample block edge, vertical edges first and then horizontal,
//    before the picture is used or handed on.

// One edge of the deblocking filter: the step between the two samples beside
// an internal 8-sample block edge is shortened toward zero when it is smaller
// than the frame's threshold, in integer arithmetic both the encoder in the
// test and this decoder compute identically. `d` is `right - left`.
int32_t DeblockDelta(int32_t d) { return (d + (d >= 0 ? 2 : -2)) / 4; }

void DeblockPlane(std::vector<uint8_t>& plane, uint32_t w, uint32_t h, uint32_t strength) {
    if (strength == 0u || w < 2u || h < 2u) return;
    const int32_t threshold = static_cast<int32_t>(strength) * 4;
    // Vertical edges first: the boundary between columns x-1 and x at every
    // multiple of 8 that is inside the plane.
    for (uint32_t x = 8u; x < w; x += 8u) {
        for (uint32_t y = 0; y < h; ++y) {
            const size_t left = static_cast<size_t>(y) * w + (x - 1u);
            const int32_t d = static_cast<int32_t>(plane[left + 1u]) - static_cast<int32_t>(plane[left]);
            if (d >= -threshold && d <= threshold) {
                const int32_t delta = DeblockDelta(d);
                plane[left] = ClampSample(static_cast<int32_t>(plane[left]) + delta);
                plane[left + 1u] = ClampSample(static_cast<int32_t>(plane[left + 1u]) - delta);
            }
        }
    }
    // Then horizontal edges, over the values the vertical pass left behind.
    for (uint32_t y = 8u; y < h; y += 8u) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t top = static_cast<size_t>(y - 1u) * w + x;
            const int32_t d = static_cast<int32_t>(plane[top + w]) - static_cast<int32_t>(plane[top]);
            if (d >= -threshold && d <= threshold) {
                const int32_t delta = DeblockDelta(d);
                plane[top] = ClampSample(static_cast<int32_t>(plane[top]) + delta);
                plane[top + w] = ClampSample(static_cast<int32_t>(plane[top + w]) - delta);
            }
        }
    }
}

// One slice's coding: the macroblock rows it covers, their decisions, and the
// residual grids for exactly those rows.
struct SliceCoding {
    uint32_t row_begin = 0;  // first macroblock row, slices tile in order
    uint32_t rows = 0;
    std::vector<MacroblockCoding> field;
    ResidualPlane y;
    ResidualPlane cb;
    ResidualPlane cr;
    ResidualPlane a;
};

// Decodes a `B2SL` payload into a planar picture.
bool DecodeSliceFrame(
    const std::vector<uint8_t>& payload,
    uint32_t w,
    uint32_t h,
    const DecodedPicture* reference,
    DecodedPicture& out,
    std::string& error) {
    if (payload.size() < kBitstreamFrameHeaderBytes) {
        error = "Bink 2 slice frame is truncated";
        return false;
    }
    if (payload[4] != 1u) {
        error = "Bink 2 slice frame version is not supported";
        return false;
    }
    const uint8_t flags = payload[5];
    if (payload[6] != 0u || payload[7] != 0u) {
        error = "Bink 2 slice frame reserved bytes are not zero";
        return false;
    }
    if (w == 0u || h == 0u || w > kMaxBinkDimension || h > kMaxBinkDimension) {
        error = "Bink 2 slice frame dimensions are out of range";
        return false;
    }
    const bool has_alpha = (flags & 1u) != 0u;
    const bool is_inter = (flags & 2u) != 0u;
    if (is_inter && (reference == nullptr || !reference->valid || reference->width != w ||
                     reference->height != h)) {
        error = "Bink 2 inter slice frame has no reference picture";
        return false;
    }

    BitReader br(payload.data() + kBitstreamFrameHeaderBytes, payload.size() - kBitstreamFrameHeaderBytes);
    uint32_t mb_cols = 0;
    uint32_t mb_rows = 0;
    uint32_t slice_count = 0;
    uint32_t strength = 0;
    if (!br.ReadBits(16, mb_cols) || !br.ReadBits(16, mb_rows) || !br.ReadBits(16, slice_count) ||
        !br.ReadBits(4, strength)) {
        error = "Bink 2 slice frame is truncated";
        return false;
    }
    const uint32_t expected_cols = (w + kVideoMacroblockSize - 1u) / kVideoMacroblockSize;
    const uint32_t expected_rows = (h + kVideoMacroblockSize - 1u) / kVideoMacroblockSize;
    if (mb_cols == 0u || mb_rows == 0u || mb_cols > kMaxBinkMacroblocksPerAxis ||
        mb_rows > kMaxBinkMacroblocksPerAxis || mb_cols != expected_cols || mb_rows != expected_rows) {
        error = "Bink 2 slice frame macroblock grid is out of range";
        return false;
    }
    if (slice_count == 0u || slice_count > mb_rows) {
        error = "Bink 2 slice frame slice count is out of range";
        return false;
    }

    const uint32_t cw = (w + 1u) / 2u;
    const uint32_t ch = (h + 1u) / 2u;
    const auto blocks_of = [](uint32_t dimension) { return (dimension + 7u) / 8u; };

    std::vector<SliceCoding> slices(static_cast<size_t>(slice_count));
    uint32_t rows_left = mb_rows;
    for (uint32_t slice = 0; slice < slice_count; ++slice) {
        SliceCoding& s = slices[slice];
        uint32_t rows = 0;
        if (!br.ReadBits(8, rows)) {
            error = "Bink 2 slice frame is truncated";
            return false;
        }
        if (rows == 0u || rows > rows_left) {
            error = "Bink 2 slice frame slices do not tile the macroblock grid";
            return false;
        }
        s.row_begin = mb_rows - rows_left;
        s.rows = rows;
        rows_left -= rows;

        s.field.resize(static_cast<size_t>(rows) * mb_cols);
        for (auto& coding : s.field) {
            uint32_t mode = 0;
            if (!br.ReadBits(2, mode)) {
                error = "Bink 2 slice frame is truncated";
                return false;
            }
            if (mode > 2u) {
                error = "Bink 2 slice macroblock coding mode is not supported";
                return false;
            }
            coding.mode = mode;
            if (mode == 1u) {
                int32_t mv_x = 0;
                int32_t mv_y = 0;
                if (!br.ReadSigned(9, mv_x) || !br.ReadSigned(9, mv_y)) {
                    error = "Bink 2 slice macroblock motion vector is truncated";
                    return false;
                }
                coding.mv_x = mv_x;
                coding.mv_y = mv_y;
            }
        }

        // The slice's own residual grids, covering exactly its rows: luma and
        // alpha at two blocks per macroblock row, chroma at one.
        if (!DecodeResidualGrid(br, blocks_of(w), rows * 2u, s.y) ||
            !DecodeResidualGrid(br, blocks_of(cw), rows, s.cb) ||
            !DecodeResidualGrid(br, blocks_of(cw), rows, s.cr)) {
            error = "Bink 2 slice residual is malformed or truncated";
            return false;
        }
        if (has_alpha && !DecodeResidualGrid(br, blocks_of(w), rows * 2u, s.a)) {
            error = "Bink 2 slice alpha residual is malformed or truncated";
            return false;
        }
    }
    if (rows_left != 0u) {
        error = "Bink 2 slice frame slices do not tile the macroblock grid";
        return false;
    }
    if (!br.ok()) {
        error = "Bink 2 slice frame is truncated";
        return false;
    }

    const std::vector<uint8_t>* reference_y = is_inter ? &reference->y : nullptr;
    const std::vector<uint8_t>* reference_cb = is_inter ? &reference->cb : nullptr;
    const std::vector<uint8_t>* reference_cr = is_inter ? &reference->cr : nullptr;
    const uint32_t reference_pitch = is_inter ? reference->width : 0u;
    const uint32_t reference_chroma_pitch = is_inter ? (reference->width + 1u) / 2u : 0u;

    DecodedPicture picture;
    picture.width = w;
    picture.height = h;
    picture.has_alpha = has_alpha;
    picture.y.assign(static_cast<size_t>(w) * h, 128u);
    picture.cb.assign(static_cast<size_t>(cw) * ch, 128u);
    picture.cr.assign(static_cast<size_t>(cw) * ch, 128u);
    picture.a.assign(static_cast<size_t>(w) * h, 128u);

    const auto chroma_motion = [](int32_t mv) { return mv / 2; };
    for (const SliceCoding& slice : slices) {
        const uint32_t row_end = slice.row_begin + slice.rows;
        ReconstructMacroblockRows(slice.field, mb_cols, slice.row_begin, row_end,
                                  kVideoMacroblockSize, slice.row_begin * kVideoMacroblockSize, w, h,
                                  w, slice.y, reference_y, reference_pitch, picture.y,
                                  [](int32_t mv) { return mv; });
        ReconstructMacroblockRows(slice.field, mb_cols, slice.row_begin, row_end, 8u,
                                  slice.row_begin * 8u, cw, ch, cw, slice.cb, reference_cb,
                                  reference_chroma_pitch, picture.cb, chroma_motion);
        ReconstructMacroblockRows(slice.field, mb_cols, slice.row_begin, row_end, 8u,
                                  slice.row_begin * 8u, cw, ch, cw, slice.cr, reference_cr,
                                  reference_chroma_pitch, picture.cr, chroma_motion);
        if (has_alpha) {
            ReconstructMacroblockRows(slice.field, mb_cols, slice.row_begin, row_end,
                                      kVideoMacroblockSize, slice.row_begin * kVideoMacroblockSize,
                                      w, h, w, slice.a, is_inter ? &reference->a : nullptr,
                                      reference_pitch, picture.a, [](int32_t mv) { return mv; });
        }
    }

    if (strength != 0u) {
        DeblockPlane(picture.y, w, h, strength);
        DeblockPlane(picture.cb, cw, ch, strength);
        DeblockPlane(picture.cr, cw, ch, strength);
    }

    picture.valid = true;
    out = std::move(picture);
    return true;
}

// The planar picture an RGBA buffer stands for, in the same BT.601 conversion
// `WriteFramePlanes` uses. The pixel path keeps this so an inter frame can
// predict from whatever the previous frame left behind, whichever payload
// coded it.
DecodedPicture PictureFromRgba(const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h, bool has_alpha);

void RgbaFromPicture(const DecodedPicture& picture, std::vector<uint8_t>& out_rgba) {
    DecodeYCbCr420ToRgba(picture.y.data(), picture.cb.data(), picture.cr.data(), picture.width,
                         picture.height, out_rgba);
    if (picture.has_alpha && !picture.a.empty()) {
        for (size_t i = 0; i < static_cast<size_t>(picture.width) * picture.height; ++i) {
            out_rgba[i * 4u + 3u] = picture.a[i];
        }
    }
}

// ---------------------------------------------------------------------------
// Bink 2 style audio tracks (`B2AU`)
// ---------------------------------------------------------------------------
//
// The audio is a lapped transform codec, the same shape a Bink audio track has:
// one packet carries a band quantizer per band, the DC bin, and run-length plus
// Huffman coded AC bins per channel; the packet's PCM is the windowed inverse
// MDCT of that spectrum overlap-added onto the tail of the packet before it, so
// consecutive packets are one continuous waveform rather than spliced blocks.
//
// Band edges are quadratic over the first half of the spectrum, which is the
// band layout a transform codec of this shape uses (narrow bands where the ear
// resolves pitch, wide ones at the top). The layout is derived from the packet
// length alone, so no table is stored and nothing is hard coded per stream.

// Bin `b` of the spectrum is scaled by `2^((index - 24)/4)`, so the transmitted
// six-bit index names a step from 1/256 to 16 in quarter-octave steps.
float BandStep(uint32_t index) {
    // Quarter-octave steps, so the transmitted index names 2^(index - 24)/4.
    return std::exp2((static_cast<float>(index) - 24.0f) * 0.25f);
}

uint32_t AudioBandEdge(uint32_t band, uint32_t bins) {
    // Quadratic edges: band `b` starts at bins * (b/bands)^2, so the lowest
    // band is the narrowest and the last one reaches the top of the spectrum.
    const uint64_t span = static_cast<uint64_t>(bins) * band * band;
    const uint64_t total = static_cast<uint64_t>(kAudioBandCount) * kAudioBandCount;
    return static_cast<uint32_t>(span / (total == 0 ? 1 : total));
}

// Reads one channel's AC bins with the shared zero-run/Huffman coefficient
// reader, and leaves `spectrum` holding the dequantized coefficients.
bool DecodeSpectrumBand(
    BitReader& br,
    float* spectrum,
    uint32_t first_bin,
    uint32_t last_bin,
    float step) {
    uint32_t bin = first_bin;
    while (bin < last_bin) {
        uint32_t nonzero = 0;
        if (!br.ReadBit(nonzero)) return false;
        if (!nonzero) break;
        uint32_t run = 0;
        if (!br.ReadBits(4, run)) return false;
        bin += run;
        if (bin >= last_bin) return false;
        uint32_t magnitude = 0;
        if (!DecodeMagnitude(br, magnitude)) return false;
        uint32_t sign = 0;
        if (!br.ReadBit(sign)) return false;
        const float value = static_cast<float>(magnitude) * step;
        spectrum[bin] = sign ? -value : value;
        ++bin;
    }
    return true;
}

// One band of an RDFT track's spectrum: the bins are complex, so a nonzero bin
// carries a magnitude and a sign for the real part and then for the imaginary
// part, and the imaginary part is stored `imag_base` entries past the real one.
bool DecodeRdftSpectrumBand(
    BitReader& br,
    float* bins,
    uint32_t imag_base,
    uint32_t first_bin,
    uint32_t last_bin,
    float step) {
    uint32_t bin = first_bin;
    while (bin < last_bin) {
        uint32_t nonzero = 0;
        if (!br.ReadBit(nonzero)) return false;
        if (!nonzero) break;
        uint32_t run = 0;
        if (!br.ReadBits(4, run)) return false;
        bin += run;
        if (bin >= last_bin) return false;
        uint32_t magnitude = 0;
        if (!DecodeMagnitude(br, magnitude)) return false;
        uint32_t sign = 0;
        if (!br.ReadBit(sign)) return false;
        bins[bin] = sign ? -static_cast<float>(magnitude) * step : static_cast<float>(magnitude) * step;
        if (!DecodeMagnitude(br, magnitude)) return false;
        if (!br.ReadBit(sign)) return false;
        bins[imag_base + bin] =
            sign ? -static_cast<float>(magnitude) * step : static_cast<float>(magnitude) * step;
        ++bin;
    }
    return true;
}

// The cosine table the inverse MDCT of `length` coefficients needs. It depends
// only on `length`, so it is built once per distinct packet size.
const std::vector<float>& InverseMdctCosines(uint32_t length);

// Windowed inverse MDCT: `length` coefficients in, `2 * length` windowed
// samples out, 50% overlap-add ready. The scale keeps the transform's gain
// independent of the packet size, so a coefficient means the same amplitude at
// any packet length.
void InverseMdct(const float* coeffs, uint32_t length, float* out, float scale) {
    const std::vector<float>& cosines = InverseMdctCosines(length);
    const uint32_t n = length;
    for (uint32_t i = 0; i < 2u * n; ++i) {
        const float* row = cosines.data() + static_cast<size_t>(i) * n;
        float sum = 0.0f;
        for (uint32_t k = 0; k < n; ++k) sum += row[k] * coeffs[k];
        out[i] = sum * scale;
    }
}

void ApplySineWindow(float* samples, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        samples[i] *= std::sin(kPi * (static_cast<float>(i) + 0.5f) / static_cast<float>(count));
    }
}

// Inverse DCT-IV of `n` coefficients into `n` samples, evaluated directly from
// the defining sum. The transform is its own inverse and orthonormal up to the
// gain this codec applies, and it laps nothing: a packet's samples stand alone,
// so the track's overlap tail takes no part and carries nothing away. Packet
// lengths here are small, so the direct form is what the encoder in the test
// mirrors rather than a fast cosine library this tree does not have.
void InverseDct4(const float* coeffs, uint32_t n, float* out, float gain) {
    const double step = kPi / static_cast<double>(n);
    for (uint32_t i = 0; i < n; ++i) {
        double sum = 0.0;
        for (uint32_t k = 0; k < n; ++k) {
            sum += static_cast<double>(coeffs[k]) *
                   std::cos(step * (static_cast<double>(i) + 0.5) * (static_cast<double>(k) + 0.5));
        }
        out[i] = static_cast<float>(sum) * gain;
    }
}

// Inverse real-input DFT of length `2 * n` from the `n` complex bins the codec
// codes: real parts at `bins[0..n)`, imaginary parts at `bins[n..2n)`. The
// Nyquist bin is this codec's zero and is never coded, so the conjugate
// symmetry the real output needs is the DC bin plus the coded pairs alone.
// Like the DCT-IV path this is evaluated directly from the defining sum, which
// is what the encoder in the test mirrors.
void InverseRealDft(const float* bins, uint32_t n, float* out, float gain) {
    const uint32_t length = 2u * n;
    const double step = 2.0 * kPi / static_cast<double>(length);
    for (uint32_t i = 0; i < length; ++i) {
        double sum = static_cast<double>(bins[0]);
        for (uint32_t k = 1; k < n; ++k) {
            const double angle = step * static_cast<double>(k) * static_cast<double>(i);
            sum += 2.0 * (static_cast<double>(bins[k]) * std::cos(angle) -
                          static_cast<double>(bins[n + k]) * std::sin(angle));
        }
        out[i] = static_cast<float>(sum / static_cast<double>(length)) * gain;
    }
}

int16_t ClampPcm(float sample) {
    const float scaled = sample;
    if (scaled <= -32768.0f) return static_cast<int16_t>(-32768);
    if (scaled >= 32767.0f) return static_cast<int16_t>(32767);
    return static_cast<int16_t>(std::lround(scaled));
}

// One `B2AU` packet: a four byte tag, its version, the track it belongs to,
// its channel count, the length of the bitstream that follows and then that
// bitstream. The length keeps each packet self-framing, so a frame carries as
// many packets as it has tracks and no reader has to guess where one ends.
// Version 1 is the lapped inverse-MDCT codec alone. Version 2 states the
// track's inverse transform in the byte version 1 reserved: 0 is that same
// lapped MDCT, 1 a block DCT-IV whose packets stand alone, and 2 a lapped
// inverse real DFT. All three share the band quantizer, the DC bin and the
// run-length/Huffman coefficient reader, and differ only in the transform that
// turns the spectrum into samples and in what laps onto the next packet.
constexpr size_t kAudioPacketHeaderBytes = 10u;

// Decodes one `B2AU` packet's bitstream into `track`. A packet that decodes is
// appended to the track's PCM queue after its window is overlap-added onto the
// previous packet's tail, so consecutive packets are one continuous waveform
// (a block DCT-IV packet stands alone instead, by the transform's own rule).
bool DecodeAudioPacket(const uint8_t* packet, size_t bytes, AudioTrackState& track, std::string& error) {
    if (packet == nullptr || bytes < kAudioPacketHeaderBytes) {
        error = "Bink 2 audio packet is truncated";
        return false;
    }
    if (packet[4] != 1u && packet[4] != 2u) {
        error = "Bink 2 audio packet version is not supported";
        return false;
    }
    uint32_t transform = kAudioTransformMdct;
    if (packet[4] == 1u) {
        if (packet[7] != 0u) {
            error = "Bink 2 audio packet reserved byte is not zero";
            return false;
        }
    } else {
        transform = packet[7];
        if (transform > kAudioTransformRdft) {
            error = "Bink 2 audio packet transform is not supported";
            return false;
        }
    }
    const uint32_t channels = packet[6];
    if (channels < 1u || channels > kAudioMaxChannels) {
        error = "Bink 2 audio packet channel count is out of range";
        return false;
    }
    const size_t body_bytes = ReadLe16(packet + 8);
    if (body_bytes > bytes - kAudioPacketHeaderBytes) {
        error = "Bink 2 audio packet states more bitstream than it carries";
        return false;
    }

    BitReader br(packet + kAudioPacketHeaderBytes, body_bytes);
    uint32_t sample_rate = 0;
    uint32_t samples_per_packet = 0;
    if (!br.ReadBits(20, sample_rate) || !br.ReadBits(11, samples_per_packet)) {
        error = "Bink 2 audio packet is truncated";
        return false;
    }
    if (sample_rate == 0u || sample_rate > 192000u) {
        error = "Bink 2 audio sample rate is out of range";
        return false;
    }
    if (samples_per_packet < 64u || samples_per_packet > kAudioMaxPacketSamples ||
        (samples_per_packet & 1u) != 0u) {
        error = "Bink 2 audio packet length is out of range";
        return false;
    }

    if (track.sample_rate != sample_rate || track.channels != channels ||
        track.samples_per_packet != samples_per_packet ||
        (track.format_declared && track.transform != transform)) {
        if (track.samples_per_packet != 0u) {
            error = "Bink 2 audio packet format changed mid-stream";
            return false;
        }
        track.sample_rate = sample_rate;
        track.channels = channels;
        track.samples_per_packet = samples_per_packet;
        track.transform = transform;
        // The packet has now stated the track's format, so the transform the
        // info call reports is the packet's and later packets must agree with
        // it exactly like a declared format.
        track.format_declared = true;
        track.overlap.assign(channels, std::vector<float>(samples_per_packet, 0.0f));
    }

    const uint32_t n = samples_per_packet;
    // A packet decodes whole or not at all: the PCM and the overlap tail of a
    // half-read packet are built here and only reach the track once every
    // channel of the packet has been read, so a truncated packet cannot leave
    // a partly decoded run behind for the next one to overlap onto.
    std::vector<int16_t> decoded(static_cast<size_t>(n) * channels, 0);
    std::vector<std::vector<float>> tails = track.overlap;
    std::vector<float> transformed(2u * n, 0.0f);
    for (uint32_t ch = 0; ch < channels; ++ch) {
        std::vector<float> steps(kAudioBandCount, 1.0f);
        for (uint32_t band = 0; band < kAudioBandCount; ++band) {
            uint32_t index = 0;
            if (!br.ReadBits(6, index)) {
                error = "Bink 2 audio packet is truncated";
                return false;
            }
            steps[band] = BandStep(index);
        }
        int32_t dc = 0;
        if (!br.ReadSigned(12, dc)) {
            error = "Bink 2 audio packet is truncated";
            return false;
        }

        if (transform == kAudioTransformRdft) {
            // Real parts at [0, n), imaginary parts at [n, 2n). The band span
            // is n and the Nyquist bin is this codec's zero, so the coded bins
            // are 1..n-1 exactly like the MDCT path's 1..n/2-1.
            std::vector<float> spectrum(2u * n, 0.0f);
            spectrum[0] = static_cast<float>(dc) * steps[0];
            for (uint32_t band = 0; band < kAudioBandCount; ++band) {
                const uint32_t first = std::max(1u, AudioBandEdge(band, n));
                const uint32_t last = std::min(n, AudioBandEdge(band + 1u, n));
                if (first >= last) continue;
                if (!DecodeRdftSpectrumBand(br, spectrum.data(), n, first, last, steps[band])) {
                    error = "Bink 2 audio coefficient stream is malformed or truncated";
                    return false;
                }
            }
            const float scale = 2.0f * std::sqrt(static_cast<float>(2u * n));
            InverseRealDft(spectrum.data(), n, transformed.data(), scale);
            ApplySineWindow(transformed.data(), 2u * n);
            std::vector<float>& tail = tails[ch];
            for (uint32_t i = 0; i < n; ++i) {
                decoded[static_cast<size_t>(i) * channels + ch] = ClampPcm(transformed[i] + tail[i]);
                tail[i] = transformed[n + i];
            }
            continue;
        }

        std::vector<float> spectrum(n, 0.0f);
        spectrum[0] = static_cast<float>(dc) * steps[0];
        if (transform == kAudioTransformMdct) {
            const uint32_t bins = n / 2u;
            for (uint32_t band = 0; band < kAudioBandCount; ++band) {
                const uint32_t first = std::max(1u, AudioBandEdge(band, bins));
                const uint32_t last = std::min(bins, AudioBandEdge(band + 1u, bins));
                if (first >= last) continue;
                if (!DecodeSpectrumBand(br, spectrum.data(), first, last, steps[band])) {
                    error = "Bink 2 audio coefficient stream is malformed or truncated";
                    return false;
                }
            }
            const float scale = 2.0f / std::sqrt(static_cast<float>(n));
            InverseMdct(spectrum.data(), n, transformed.data(), scale);
            ApplySineWindow(transformed.data(), 2u * n);
            std::vector<float>& tail = tails[ch];
            for (uint32_t i = 0; i < n; ++i) {
                decoded[static_cast<size_t>(i) * channels + ch] = ClampPcm(transformed[i] + tail[i]);
                tail[i] = transformed[n + i];
            }
            continue;
        }

        // The block DCT-IV: `n` coded bins in, `n` samples out, no window and
        // no overlap. In DCT mode the "DC bin" header field is bin 0 of the
        // DCT spectrum like any other, kept in the same slot so the packet
        // header means one thing whatever the transform.
        for (uint32_t band = 0; band < kAudioBandCount; ++band) {
            const uint32_t first = std::max(1u, AudioBandEdge(band, n));
            const uint32_t last = std::min(n, AudioBandEdge(band + 1u, n));
            if (first >= last) continue;
            if (!DecodeSpectrumBand(br, spectrum.data(), first, last, steps[band])) {
                error = "Bink 2 audio coefficient stream is malformed or truncated";
                return false;
            }
        }
        const float gain = 2.8284271247461903f / std::sqrt(static_cast<float>(n));
        InverseDct4(spectrum.data(), n, transformed.data(), gain);
        for (uint32_t i = 0; i < n; ++i) {
            decoded[static_cast<size_t>(i) * channels + ch] = ClampPcm(transformed[i]);
        }
    }
    if (!br.ok()) {
        error = "Bink 2 audio packet is truncated";
        return false;
    }
    track.overlap = std::move(tails);
    track.pcm.insert(track.pcm.end(), decoded.begin(), decoded.end());
    ++track.packets;
    return true;
}

// A `B2FR` payload carries one frame's video and audio together: explicit byte
// lengths keep the two streams apart, so the video bit reader never has to know
// where the audio starts. A payload with a zero `video_bytes` is an audio-only
// frame (the picture on screen stays) and one with a zero `audio_bytes` is a
// picture with no audio.
constexpr size_t kFrameContainerHeaderBytes = 12u;

struct FramePacketContents {
    const uint8_t* video = nullptr;
    size_t video_bytes = 0;
    const uint8_t* audio = nullptr;
    size_t audio_bytes = 0;
};

bool SplitFrameContainer(const std::vector<uint8_t>& payload, FramePacketContents& out, std::string& error) {
    if (payload.size() < kFrameContainerHeaderBytes) {
        error = "Bink 2 frame container is truncated";
        return false;
    }
    if (payload[4] != 1u) {
        error = "Bink 2 frame container version is not supported";
        return false;
    }
    if (payload[6] != 0u || payload[7] != 0u) {
        error = "Bink 2 frame container reserved bytes are not zero";
        return false;
    }
    const uint32_t video_bytes = ReadLe32(payload.data() + 8);
    const uint64_t audio_start = static_cast<uint64_t>(kFrameContainerHeaderBytes) + video_bytes;
    if (audio_start > payload.size()) {
        error = "Bink 2 frame container states more video than it carries";
        return false;
    }
    out.video = payload.data() + kFrameContainerHeaderBytes;
    out.video_bytes = video_bytes;
    out.audio = payload.data() + audio_start;
    out.audio_bytes = payload.size() - static_cast<size_t>(audio_start);
    return true;
}

// Walks a frame's audio section and decodes every `B2AU` packet in it into the
// track the packet names. A packet for a track the container never declared, or
// a packet that is not this format, is a malformed frame rather than a silent
// one.
bool DecodeAudioSection(BinkStreamState& s, const uint8_t* data, size_t bytes, std::string& error) {
    size_t offset = 0;
    while (offset < bytes) {
        // The container pads a frame to an even byte count, so the last one or
        // two bytes of a payload can be alignment rather than a packet. Zero
        // padding that cannot hold a header ends the section; anything else is
        // a truncation.
        if (bytes - offset < kAudioPacketHeaderBytes) {
            bool padding = true;
            for (size_t i = offset; i < bytes; ++i) {
                if (data[i] != 0u) padding = false;
            }
            if (padding) return true;
            error = "Bink 2 audio section is truncated";
            return false;
        }
        if (std::memcmp(data + offset, "B2AU", 4) != 0) {
            error = "Bink 2 audio section holds a packet this decoder does not read";
            return false;
        }
        const uint32_t track_id = data[offset + 5];
        const size_t body = ReadLe16(data + offset + 8);
        const size_t packet_bytes = kAudioPacketHeaderBytes + body;
        if (packet_bytes > bytes - offset) {
            error = "Bink 2 audio section is truncated";
            return false;
        }
        if (track_id >= s.tracks.size()) {
            error = "Bink 2 audio packet names a track the container does not declare";
            return false;
        }
        // A track the caller did not select is walked over without decoding,
        // so a title that plays one track of many pays for one. The packet's
        // bytes are still consumed: the section's framing stays intact.
        if (s.selected_track != kAllAudioTracks && track_id != s.selected_track) {
            offset += packet_bytes;
            continue;
        }
        AudioTrackState& track = s.tracks[track_id];
        if (track.pcm.size() > kAudioMaxQueuedSamples) {
            error = "Bink 2 audio track has more decoded audio queued than it can hold";
            return false;
        }
        if (!DecodeAudioPacket(data + offset, packet_bytes, track, error)) return false;
        offset += packet_bytes;
    }
    return true;
}

// The cosine table the inverse MDCT of a given length needs: a 2n x n block of
// cos(pi/n * (i + 0.5 + n/2) * (k + 0.5)). Built on first use and kept, because
// every packet of a track is the same length.
const std::vector<float>& InverseMdctCosines(uint32_t length) {
    static std::mutex cache_mutex;
    static std::unordered_map<uint32_t, std::vector<float>> cache;
    std::lock_guard<std::mutex> lock(cache_mutex);
    auto it = cache.find(length);
    if (it != cache.end()) return it->second;
    std::vector<float> table(static_cast<size_t>(length) * 2u * length);
    const double n = static_cast<double>(length);
    for (uint32_t i = 0; i < 2u * length; ++i) {
        for (uint32_t k = 0; k < length; ++k) {
            const double angle = 3.14159265358979323846 / n *
                                 (static_cast<double>(i) + 0.5 + n / 2.0) *
                                 (static_cast<double>(k) + 0.5);
            table[static_cast<size_t>(i) * length + k] = static_cast<float>(std::cos(angle));
        }
    }
    auto inserted = cache.emplace(length, std::move(table));
    return inserted.first->second;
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

// Decodes one frame payload this shim reads itself: a planar macroblock frame
// (`B2MB`), a frame container that carries video and audio together (`B2FR`),
// the independent-plane bitstream (`B2BS`) or one of the raw pixel layouts.
// Whatever the payload is, the decoder that owns it answers: a payload this
// shim cannot read is a corrupt frame, never a silently invented picture.
FrameResult DecodeFramePayload(BinkStreamState& s, const std::vector<uint8_t>& payload) {
    if (payload.size() < kBinkFrameTagBytes) {
        s.pub.ReadError = 1u;
        g_last_error = "Bink 2 frame payload is truncated";
        return FrameResult::kCorrupt;
    }
    const uint32_t w = s.pub.Width;
    const uint32_t h = s.pub.Height;
    std::string error;

    if (std::memcmp(payload.data(), "B2SL", 4) == 0) {
        DecodedPicture picture;
        const DecodedPicture* reference = s.reference_picture.valid ? &s.reference_picture : nullptr;
        if (!DecodeSliceFrame(payload, w, h, reference, picture, error)) {
            s.pub.ReadError = 1u;
            g_last_error = error;
            return FrameResult::kCorrupt;
        }
        RgbaFromPicture(picture, s.frame_rgba);
        s.reference_picture = picture;
        s.picture = std::move(picture);
        return FrameResult::kDecoded;
    }

    if (std::memcmp(payload.data(), "B2MB", 4) == 0) {
        DecodedPicture picture;
        const DecodedPicture* reference = s.reference_picture.valid ? &s.reference_picture : nullptr;
        if (!DecodeMacroblockFrame(payload, w, h, reference, picture, error)) {
            s.pub.ReadError = 1u;
            g_last_error = error;
            return FrameResult::kCorrupt;
        }
        RgbaFromPicture(picture, s.frame_rgba);
        s.reference_picture = picture;
        s.picture = std::move(picture);
        return FrameResult::kDecoded;
    }

    if (std::memcmp(payload.data(), "B2FR", 4) == 0) {
        FramePacketContents contents;
        if (!SplitFrameContainer(payload, contents, error)) {
            s.pub.ReadError = 1u;
            g_last_error = error;
            return FrameResult::kCorrupt;
        }
        // The audio is decoded first and independently of the picture, so a
        // frame whose picture is a skip still hands its audio to the caller.
        if (contents.audio_bytes != 0u &&
            !DecodeAudioSection(s, contents.audio, contents.audio_bytes, error)) {
            s.pub.ReadError = 1u;
            g_last_error = error;
            return FrameResult::kCorrupt;
        }
        if (contents.video_bytes == 0u) {
            // An audio-only frame: the picture on screen is still this frame's
            // picture, exactly like the encoder's own skip packet.
            return FrameResult::kSkipped;
        }
        if (contents.video_bytes < kBinkFrameTagBytes) {
            s.pub.ReadError = 1u;
            g_last_error = "Bink 2 frame container video section is truncated";
            return FrameResult::kCorrupt;
        }
        const std::vector<uint8_t> video(contents.video, contents.video + contents.video_bytes);
        return DecodeFramePayload(s, video);
    }

    if (std::memcmp(payload.data(), "B2BS", 4) == 0) {
        if (!DecodeBink2BitstreamFrame(payload, w, h, s.frame_rgba, error)) {
            s.pub.ReadError = 1u;
            g_last_error = error;
            return FrameResult::kCorrupt;
        }
        s.picture = DecodedPicture{};
        s.reference_picture = PictureFromRgba(s.frame_rgba, w, h, (s.video_flags & 1u) != 0u);
        return FrameResult::kDecoded;
    }

    if (std::memcmp(payload.data(), "RGBA", 4) == 0) {
        const size_t rgba_bytes = static_cast<size_t>(w) * h * 4ull;
        if (payload.size() < kBinkFrameTagBytes + rgba_bytes) {
            s.pub.ReadError = 1u;
            g_last_error = "Bink 2 raw frame is truncated";
            return FrameResult::kCorrupt;
        }
        s.frame_rgba.assign(payload.begin() + kBinkFrameTagBytes,
                            payload.begin() + kBinkFrameTagBytes + static_cast<long>(rgba_bytes));
        s.picture = DecodedPicture{};
        s.reference_picture = PictureFromRgba(s.frame_rgba, w, h, (s.video_flags & 1u) != 0u);
        return FrameResult::kDecoded;
    }

    // Any other payload belongs to the stream's own container reader, which
    // answers a skip packet as a skip and a picture packet as a picture.
    Bink2RetailBitstream stream;
    stream.width = w;
    stream.height = h;
    stream.has_alpha = (s.video_flags & 1u) != 0u;
    switch (DecodeRetailKb2Frame(stream, payload.data(), payload.size(), s.frame_rgba, error)) {
        case RetailFrameResult::kDecoded:
            s.picture = DecodedPicture{};
            s.reference_picture = PictureFromRgba(s.frame_rgba, w, h, stream.has_alpha);
            return FrameResult::kDecoded;
        case RetailFrameResult::kSkipped:
            return FrameResult::kSkipped;
        case RetailFrameResult::kCorrupt:
            break;
    }
    s.pub.ReadError = 1u;
    g_last_error = error;
    return FrameResult::kCorrupt;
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

// Out of line so the unique_ptr member sees the complete FrameSource type.
BinkStreamState::~BinkStreamState() = default;

FrameResult TryDecodeFileFrame(BinkStreamState& s) {
    // The planar picture belongs to the frame about to be decoded. A payload
    // that does not produce one leaves it empty, so the plane write falls back
    // to the RGBA derivation instead of repeating the previous frame's planes.
    s.picture = DecodedPicture{};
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

    // One open file per stream: the first frame that needs bytes opens it and
    // every later frame reads through the same handle instead of reopening the
    // movie once per frame. A stream whose handle could not be opened keeps
    // answering that there is no file data.
    if (!s.frame_source) {
        auto opened = std::make_unique<FrameSource>(s);
        if (!opened->ok()) return FrameResult::kNoFileData;
        s.frame_source = std::move(opened);
    }
    FrameSource& file = *s.frame_source;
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

    // `B2BS`, `B2MB`, `B2FR` and the packet kinds the stream's own container
    // reader names all read their body the same way: the whole frame range,
    // clamped to the payload ceiling, then their own decoder. A short read
    // leaves only the bytes that arrived, so a truncated payload is refused by
    // the decoder that owns it rather than by a copy of the missing bytes.
    const bool whole_frame_payload =
        std::memcmp(tag, "B2BS", 4) == 0 || std::memcmp(tag, "B2MB", 4) == 0 ||
        std::memcmp(tag, "B2SL", 4) == 0 || std::memcmp(tag, "B2FR", 4) == 0;
    if (whole_frame_payload) {
        if (frame_bytes < kBinkFrameTagBytes || frame_bytes > kMaxBinkFramePayloadBytes) {
            s.pub.ReadError = 1u;
            g_last_error = "Bink 2 frame payload is implausibly large";
            return FrameResult::kCorrupt;
        }
        const size_t payload_size = static_cast<size_t>(frame_bytes);
        std::vector<uint8_t> payload(payload_size);
        std::memcpy(payload.data(), tag, kBinkFrameTagBytes);
        const size_t body_bytes = payload_size - kBinkFrameTagBytes;
        const size_t read_bytes = file.ReadAt(raw_off + kBinkFrameTagBytes,
                                              payload.data() + kBinkFrameTagBytes, body_bytes);
        if (read_bytes != body_bytes) payload.resize(kBinkFrameTagBytes + read_bytes);
        return DecodeFramePayload(s, payload);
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
        // `comp` is ours from here on.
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
    return DecodeFramePayload(s, packet);
}

void SynthesizeFrame(BinkStreamState& s) {
    const uint32_t w = s.pub.Width;
    const uint32_t h = s.pub.Height;
    s.picture = DecodedPicture{};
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

// The planar picture an RGBA buffer stands for. A payload that codes planes
// sets the decoder's own picture directly; a payload that codes pixels (a raw
// frame, the legacy layouts, the `B2BS` plane bitstream) leaves only this
// derivation, and an inter frame predicting from it starts from the same values
// the planes would carry.
DecodedPicture PictureFromRgba(const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h, bool has_alpha) {
    DecodedPicture picture;
    picture.width = w;
    picture.height = h;
    picture.has_alpha = has_alpha;
    if (w == 0u || h == 0u || rgba.size() < static_cast<size_t>(w) * h * 4ull) return picture;
    const uint32_t cw = (w + 1u) / 2u;
    const uint32_t ch = (h + 1u) / 2u;
    picture.y.assign(static_cast<size_t>(w) * h, 0u);
    picture.cb.assign(static_cast<size_t>(cw) * ch, 128u);
    picture.cr.assign(static_cast<size_t>(cw) * ch, 128u);
    picture.a.assign(static_cast<size_t>(w) * h, 255u);
    const auto at = [&](uint32_t x, uint32_t y) {
        return rgba.data() + (static_cast<size_t>(y) * w + x) * 4ull;
    };
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* pixel = at(x, y);
            picture.y[static_cast<size_t>(y) * w + x] = LumaOf(pixel);
            picture.a[static_cast<size_t>(y) * w + x] = pixel[3];
        }
    }
    for (uint32_t y = 0; y < ch; ++y) {
        for (uint32_t x = 0; x < cw; ++x) {
            const uint8_t* pixel = at(std::min(x * 2u, w - 1u), std::min(y * 2u, h - 1u));
            picture.cr[static_cast<size_t>(y) * cw + x] = ChromaRedOf(pixel);
            picture.cb[static_cast<size_t>(y) * cw + x] = ChromaBlueOf(pixel);
        }
    }
    picture.valid = true;
    return picture;
}

// Copies one plane of the decoded picture into the plane the title registered,
// row by row at the title's pitch. A plane the title left without a buffer is
// skipped rather than invented, and a row shorter than the picture's width is
// written only as far as the pitch allows.
void WritePlane(const std::vector<uint8_t>& source, uint32_t source_pitch, uint32_t width,
                uint32_t height, BINKPLANE& plane) {
    if (!plane.buffer || plane.buffer_pitch < width) return;
    // A picture with no alpha plane has nothing to write there, so the plane the
    // title registered stays as it was rather than being read past the end of
    // an absent source.
    if (source.size() < static_cast<size_t>(source_pitch) * height) return;
    auto* base = static_cast<uint8_t*>(plane.buffer);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(base + static_cast<size_t>(y) * plane.buffer_pitch,
                    source.data() + static_cast<size_t>(y) * source_pitch, width);
    }
}

// Copies the decoded picture into the plane ring the title registered: full
// size luma and alpha, half size chroma, each row written at the pitch the
// title set. Frame `n` lands in set `n % total_frames`.
//
// A picture the decoder produced as planes is written from those planes, which
// is what a title's own YUV shader expects: the values are the decoder's, not a
// value derived back out of the RGBA copy. A payload that only produced pixels
// goes through `PictureFromRgba`, so both paths write real planes.
void WriteFramePlanes(BinkStreamState& s) {
    const uint32_t sets = FrameBufferSetCount(s);
    if (sets == 0u) return;
    const uint32_t w = s.pub.Width;
    const uint32_t h = s.pub.Height;
    if (w == 0u || h == 0u) return;
    const uint32_t cw = (w + 1u) / 2u;
    const uint32_t ch = (h + 1u) / 2u;

    const DecodedPicture picture = (s.picture.valid && s.picture.width == w && s.picture.height == h)
                                       ? s.picture
                                       : PictureFromRgba(s.frame_rgba, w, h, (s.video_flags & 1u) != 0u);
    if (!picture.valid) return;

    BINKFRAMEPLANESET& set = s.frame_buffers->frames[s.pub.FrameNum % sets];
    WritePlane(picture.y, w, w, h, set.planes[BINKPLANE_Y]);
    WritePlane(picture.cr, cw, cw, ch, set.planes[BINKPLANE_CR]);
    WritePlane(picture.cb, cw, cw, ch, set.planes[BINKPLANE_CB]);
    if (picture.has_alpha) WritePlane(picture.a, w, w, h, set.planes[BINKPLANE_A]);
}

// Decodes the stream's current frame into the RGBA picture and, when the title
// registered frame buffers, into its planes. Returns false when the frame is
// present but undecodable, so the caller keeps the previous picture and reports
// the failure instead of inventing one.
bool DecodeCurrentFrame(BinkStreamState& s) {
    if (s.skip_decode) {
        // The movie is being skipped on purpose: keep the picture the stream
        // last handed out, count the frame and report it as decoded.
        s.pub.ReadError = 0u;
        s.last_frame_was_skip = false;
        s.pub.LastFrameNum = s.pub.FrameNum;
        ++s.played_frames;
        return true;
    }
    if (s.seek_decoded_frame == s.pub.FrameNum && s.pub.FrameNum != 0u) {
        // The seek decoded this frame already; its picture, planes and audio
        // are current, so the call only books the frame again.
        s.seek_decoded_frame = 0u;
        s.pub.ReadError = 0u;
        s.last_frame_was_skip = s.seek_decoded_was_skip;
        if (s.seek_decoded_was_skip) {
            ++s.skip_packets;
        } else {
            ++s.played_frames;
        }
        s.pub.LastFrameNum = s.pub.FrameNum;
        return true;
    }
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

// One pool worker: waits for a queued frame job, decodes its frames in the
// order the caller gave them and updates the stream's completion counters.
// The worker takes the shim's own lock while it touches the stream, so every
// other entry point keeps its single-lock data contract.
void AsyncWorkerLoop(uint32_t thread_num) {
    const uint32_t bit = 1u << thread_num;
    std::unique_lock<std::mutex> lock(g_mutex);
    for (;;) {
        g_async_cv.wait(lock, [bit] {
            return !g_async_jobs.empty() || (g_async_threads_stopping & bit) != 0u;
        });
        if (g_async_jobs.empty()) {
            if ((g_async_threads_stopping & bit) != 0u) break;
            continue;
        }
        AsyncBinkJob job = std::move(g_async_jobs.front());
        g_async_jobs.pop_front();
        const auto it = g_streams.find(job.stream_id);
        if (it != g_streams.end()) {
            BinkStreamState& s = *it->second;
            const uint32_t total = std::max(1u, s.pub.Frames);
            for (uint32_t frame : job.frames) {
                s.pub.FrameNum = std::clamp(frame, 1u, total);
                if (DecodeCurrentFrame(s)) {
                    ++s.async_frames_completed;
                    g_async_worker_decoded.fetch_add(1u, std::memory_order_relaxed);
                }
                if (s.async_frames_in_flight > 0u) --s.async_frames_in_flight;
            }
            if (s.async_frames_in_flight == 0u) s.async_wait_expired = false;
        }
        g_async_cv.notify_all();
    }
}

// Stops and joins the worker slots [first, first + count). The join happens
// outside the shim lock because a worker takes that lock to leave its loop.
void StopAndJoinAsyncWorkers(uint32_t first, uint32_t count) {
    std::thread local[kMaxAsyncThreads];
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t bit = 1u << (first + i);
            if ((g_async_threads_running & bit) != 0u) g_async_threads_stopping |= bit;
        }
        g_async_cv.notify_all();
        for (uint32_t i = 0; i < count; ++i) {
            local[i] = std::move(g_async_workers[first + i]);
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (local[i].joinable()) local[i].join();
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t bit = 1u << (first + i);
        g_async_threads_running &= ~bit;
        g_async_threads_stopping &= ~bit;
    }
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

// Drops every track's decoded-but-unread PCM and overlap tail and moves each
// track's sample cursor to the media time the frame names, so the audio a
// later packet appends lines up with the picture the caller sought to. The
// position of frame `frame` is `(frame - 1)` frame periods in samples, rounded
// to the nearest sample. A track whose format no packet has stated yet has no
// sample rate to convert with, so its cursor stays at zero and the first
// packet after the seek defines the format from there.
void ResyncAudioTracks(BinkStreamState& s, uint32_t frame) {
    const uint32_t fps = std::max(1u, s.pub.FrameRate);
    const uint32_t div = std::max(1u, s.pub.FrameRateDiv);
    for (AudioTrackState& track : s.tracks) {
        track.pcm.clear();
        track.pcm_read = 0;
        for (std::vector<float>& tail : track.overlap) {
            std::fill(tail.begin(), tail.end(), 0.0f);
        }
        if (track.sample_rate != 0u) {
            const uint64_t numerator = static_cast<uint64_t>(frame - 1u) *
                                       static_cast<uint64_t>(track.sample_rate) * div;
            track.next_sample = (numerator + fps / 2u) / fps;
        } else {
            track.next_sample = 0;
        }
    }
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
    state->skip_decode = SkipBinkFromEnvironment();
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
    // Per-track formats a revision 'h'/'i' header declared, applied to the
    // track states once the container's own track count has sized them.
    std::vector<AudioTrackState> declared_tracks;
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
                const uint32_t tracks = ReadLe32(hdr + 40);
                (void)max_frame_size;

                // The letter after the `KB2` signature names the header
                // revision. The layouts below are this decoder's own clean-room
                // reading, not the shipped library's: 'f' carries no audio at
                // all, 'g' and 'j' carry the track count alone and leave each
                // track's format to its first packet, 'h' adds a 12-byte format
                // record per track after the frame offset table, and 'i' puts
                // that table before the offsets instead. A letter outside this
                // set is a header this decoder does not read, and the stream
                // opens as if the file had no readable container.
                const uint64_t table_bytes =
                    (static_cast<uint64_t>(frames) + 1ull) * sizeof(uint32_t);
                bool header_ok = true;
                bool audio_allowed = true;
                uint64_t table_offset = 44;
                uint64_t records_offset = 0;
                if (is_bink2) {
                    switch (hdr[3]) {
                        case 'f':
                            audio_allowed = false;
                            break;
                        case 'g':
                        case 'j':
                            break;
                        case 'h':
                            records_offset = 44ull + table_bytes;
                            break;
                        case 'i':
                            records_offset = 44ull;
                            table_offset = 44ull + static_cast<uint64_t>(tracks) * 12ull;
                            break;
                        default:
                            header_ok = false;
                            break;
                    }
                    if (tracks > 64u || (!audio_allowed && tracks != 0u)) header_ok = false;
                }

                // Per-track format records: sample rate (u32), channels (u16),
                // samples per packet (u16), the inverse transform (u8), bits
                // per sample (u8, 16) and two reserved zero bytes. Read and
                // validated before anything is adopted, so a malformed record
                // leaves the stream exactly as an unreadable header would.
                if (header_ok && records_offset != 0u && tracks > 0u) {
                    const uint64_t records_bytes = static_cast<uint64_t>(tracks) * 12ull;
                    bool records_ok = false;
                    if (records_offset + records_bytes <= static_cast<uint64_t>(state->file_size)) {
                        std::vector<uint8_t> records(static_cast<size_t>(records_bytes));
                        file.seekg(static_cast<std::streamoff>(records_offset));
                        file.read(reinterpret_cast<char*>(records.data()),
                                  static_cast<std::streamsize>(records.size()));
                        if (static_cast<size_t>(file.gcount()) == records.size()) {
                            records_ok = true;
                            declared_tracks.resize(tracks);
                            for (uint32_t t = 0; t < tracks; ++t) {
                                const uint8_t* rec = records.data() + static_cast<size_t>(t) * 12u;
                                AudioTrackState& format = declared_tracks[t];
                                format.sample_rate = ReadLe32(rec);
                                format.channels = static_cast<uint16_t>(ReadLe16(rec + 4));
                                format.samples_per_packet = static_cast<uint16_t>(ReadLe16(rec + 6));
                                format.transform = rec[8];
                                format.bits_per_sample = rec[9];
                                const uint16_t reserved = static_cast<uint16_t>(ReadLe16(rec + 10));
                                if (format.sample_rate == 0u || format.sample_rate > 192000u ||
                                    format.channels < 1u || format.channels > kAudioMaxChannels ||
                                    format.samples_per_packet < 64u ||
                                    format.samples_per_packet > kAudioMaxPacketSamples ||
                                    (format.samples_per_packet & 1u) != 0u ||
                                    format.transform > kAudioTransformRdft ||
                                    format.bits_per_sample != 16u || reserved != 0u) {
                                    records_ok = false;
                                    break;
                                }
                                format.format_declared = true;
                            }
                        }
                    }
                    if (!records_ok) header_ok = false;
                }

                if (header_ok) {
                    if (width > 0 && width <= kMaxBinkDimension && height > 0 &&
                        height <= kMaxBinkDimension) {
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
                    state->loop_enabled = (flags & (BINKLOOP | BINKWILLLOOP)) != 0u;
                    state->audio_tracks = tracks;

                    // Parse the frame offset table: Frames + 1 entries, low bit
                    // = keyframe, at the offset the revision places it. It only
                    // survives if it fits inside the file.
                    if (frames > 0 && frames <= 65536u &&
                        table_offset + table_bytes <= static_cast<uint64_t>(state->file_size)) {
                        std::vector<uint32_t> table(frames + 1u);
                        file.seekg(static_cast<std::streamoff>(table_offset));
                        file.read(reinterpret_cast<char*>(table.data()),
                                  static_cast<std::streamsize>(table.size() * sizeof(uint32_t)));
                        if (static_cast<size_t>(file.gcount()) == table.size() * sizeof(uint32_t)) {
                            state->frame_offsets = std::move(table);
                            state->has_file_frames = true;
                        }
                    }
                }
            }
        }
    }

    // One state per declared audio track. A stream whose header names no track
    // has none, and a declared track carries no format until its first packet
    // arrives - unless the container's revision declared the formats itself,
    // in which case the track answers its format before any packet decodes.
    state->tracks.resize(std::min<uint32_t>(state->audio_tracks, 64u));
    for (size_t i = 0; i < state->tracks.size() && i < declared_tracks.size(); ++i) {
        AudioTrackState& track = state->tracks[i];
        track.sample_rate = declared_tracks[i].sample_rate;
        track.channels = declared_tracks[i].channels;
        track.samples_per_packet = declared_tracks[i].samples_per_packet;
        track.transform = declared_tracks[i].transform;
        track.bits_per_sample = declared_tracks[i].bits_per_sample;
        track.format_declared = true;
        track.overlap.assign(track.channels, std::vector<float>(track.samples_per_packet, 0.0f));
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
    // The seek-decode booking names the frame the seek landed on; once
    // playback moves off it, the booking no longer applies.
    s.seek_decoded_frame = 0u;
    const uint32_t total = std::max(1u, s.pub.Frames);
    if (s.pub.FrameNum >= total) {
        if (s.loop_enabled) {
            s.pub.FrameNum = 1u;
            // The picture restarts, so the audio cursor restarts with it and
            // the next packet's samples line up with frame 1 again.
            ResyncAudioTracks(s, 1u);
        } else {
            s.pub.FrameNum = total;
        }
        return;
    }
    s.pub.FrameNum += 1u;
}

int32_t BinkWait(BINK* bnk) {
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_streams.find(bnk->InternalId);
    if (it != g_streams.end() && it->second->async_frames_in_flight != 0u) return 1;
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
    // Every destination row writes the whole frame width four bytes per pixel,
    // starting dest_x pixels in: a pitch too narrow for that would run each row
    // over the next one, and past the end of the caller's buffer on the last.
    const uint64_t row_end = (static_cast<uint64_t>(dest_x) + static_cast<uint64_t>(s.pub.Width)) * 4ull;
    if (row_end > static_cast<uint64_t>(dest_pitch)) return -1;
    // The stored picture has to cover every source row the copy reads: before a
    // picture exists at the stream's declared size, or after a decode that left
    // no full frame behind, refuse rather than read past the end of frame_rgba.
    const uint64_t src_bytes = static_cast<uint64_t>(copy_h) * static_cast<uint64_t>(s.pub.Width) * 4ull;
    if (static_cast<uint64_t>(s.frame_rgba.size()) < src_bytes) return -1;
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
    // The audio is resynced before the frame at the seek target decodes, so
    // that frame's own packets queue at the seeked media time and not at the
    // position the playback had before the seek.
    ResyncAudioTracks(s, clamped);
    // A seek lands on a real picture when the file has one for that frame; the
    // synthesised frame is only a fallback for streams with no frame payload.
    // A frame decoded here is booked so the BinkDoFrame that follows does not
    // decode it - and queue its audio - a second time.
    const FrameResult seek_result = TryDecodeFileFrame(s);
    if (seek_result == FrameResult::kDecoded || seek_result == FrameResult::kSkipped) {
        s.seek_decoded_frame = s.pub.FrameNum;
        s.seek_decoded_was_skip = (seek_result == FrameResult::kSkipped);
    } else {
        s.seek_decoded_frame = 0u;
    }
    if (seek_result != FrameResult::kDecoded) {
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
    // The message is copied into a thread-local buffer while the lock is held:
    // returning the shared string's own pointer would hand the caller a buffer
    // another thread can reallocate or clear the moment the lock is released.
    thread_local std::string message;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        message = g_last_error;
    }
    return message.c_str();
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
    // Cached handles were opened through the hooks in force before this call,
    // so they are dropped and the next frame reopens through the new ones with
    // the close that matches the open that produced them.
    for (auto& kv : g_streams) {
        kv.second->frame_source.reset();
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

    if (g_async_threads_running == 0u) {
        // No pool was started: decode inline so a title that never calls
        // BinkStartAsyncThread still gets its frames, exactly as before.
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
        s.async_frames_in_flight = 0;
        s.async_wait_expired = false;
        return result;
    }

    // Hand the job to the pool. The worker decodes the frames in the order
    // given and the last one is the picture the planes carry afterwards.
    AsyncBinkJob job;
    job.stream_id = bnk->InternalId;
    job.frames.assign(frames, frames + num_frames);
    s.async_frames_in_flight += num_frames;
    s.async_wait_expired = false;
    g_async_jobs.push_back(std::move(job));
    g_async_cv.notify_one();
    return 0;
}

int32_t BinkDoFrameAsyncWait(BINK* bnk, int32_t max_wait_micros) {
    if (!bnk) return 0;
    std::unique_lock<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    auto ready = [bnk] {
        const auto found = g_streams.find(bnk->InternalId);
        return found == g_streams.end() || found->second->async_frames_in_flight == 0u;
    };
    bool done = false;
    if (ready()) {
        done = true;
    } else if (max_wait_micros > 0) {
        done = g_async_cv.wait_for(lock, std::chrono::microseconds(max_wait_micros), ready);
    } else {
        // A zero or negative budget waits for the frames to land.
        g_async_cv.wait(lock, ready);
        done = true;
    }
    it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    BinkStreamState& s = *it->second;
    s.async_wait_expired = !done;
    return s.async_wait_expired ? 0 : 1;
}

void BinkStartAsyncThread(uint32_t thread_num, void* param) {
    (void)param;  // a worker's private parameter; the pool owns its slot
    std::lock_guard<std::mutex> lock(g_mutex);
    if (thread_num >= kMaxAsyncThreads) {
        g_last_error = "BinkStartAsyncThread: thread index is out of range";
        return;
    }
    const uint32_t bit = 1u << thread_num;
    if ((g_async_threads_running & bit) != 0u) return;
    g_async_threads_running |= bit;
    g_async_threads_stopping &= ~bit;
    g_async_workers[thread_num] = std::thread(AsyncWorkerLoop, thread_num);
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
    g_async_cv.notify_all();
}

void BinkWaitStopAsyncThreadsMulti(uint32_t thread_num, uint32_t thread_count) {
    if (thread_num >= kMaxAsyncThreads) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_last_error = "BinkWaitStopAsyncThreadsMulti: thread index is out of range";
        return;
    }
    const uint32_t count = std::clamp(thread_count, 1u, kMaxAsyncThreads - thread_num);
    StopAndJoinAsyncWorkers(thread_num, count);
}

uint32_t BinkGetAudioTrackCount(BINK* bnk) {
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    return static_cast<uint32_t>(it->second->tracks.size());
}

int32_t BinkGetAudioTrackInfo(BINK* bnk, uint32_t track, BINKAUDIOTRACK* info) {
    if (!bnk || !info) return 0;
    std::memset(info, 0, sizeof(*info));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    const auto& tracks = it->second->tracks;
    if (track >= tracks.size()) {
        g_last_error = "BinkGetAudioTrackInfo: the stream has no such audio track";
        return 0;
    }
    const AudioTrackState& state = tracks[track];
    info->SampleRate = state.sample_rate;
    info->Channels = state.channels;
    info->BitsPerSample = state.bits_per_sample;
    info->SamplesPerPacket = state.samples_per_packet;
    info->Transform = state.format_declared ? state.transform : kAudioTransformUndeclared;
    info->PacketsDecoded = state.packets;
    info->SamplesQueued =
        static_cast<uint64_t>(state.pcm.size() - state.pcm_read) /
        std::max<uint32_t>(state.channels, 1u);
    return 1;
}

uint32_t BinkReadAudioFrames(BINK* bnk, uint32_t track, void* dest, uint32_t frames) {
    if (!bnk || !dest || frames == 0u) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    auto& tracks = it->second->tracks;
    if (track >= tracks.size()) {
        g_last_error = "BinkReadAudioFrames: the stream has no such audio track";
        return 0;
    }
    AudioTrackState& state = tracks[track];
    if (!it->second->pub.SoundOn) return 0;
    const uint32_t channels = std::max<uint32_t>(state.channels, 1u);
    const size_t available = (state.pcm.size() - state.pcm_read) / channels;
    const size_t take = std::min<size_t>(frames, available);
    if (take == 0u) return 0;
    auto* out = static_cast<int16_t*>(dest);
    std::memcpy(out, state.pcm.data() + state.pcm_read, take * channels * sizeof(int16_t));
    state.pcm_read += take * channels;
    state.next_sample += take;
    // Compaction keeps the queue from growing without end over a long movie:
    // once the unread tail is small, the buffer is reset to the tail alone.
    if (state.pcm_read >= state.pcm.size() || state.pcm_read * 2u >= state.pcm.size()) {
        state.pcm.erase(state.pcm.begin(), state.pcm.begin() + static_cast<long>(state.pcm_read));
        state.pcm_read = 0;
    }
    return static_cast<uint32_t>(take);
}

uint32_t BinkSetSoundTrack(BINK* bnk, uint32_t track) {
    if (!bnk) return kAllAudioTracks;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return kAllAudioTracks;
    auto& s = *it->second;
    const uint32_t previous = s.selected_track;
    // A track the stream does not have is refused with the selection left as
    // it was, so a typo cannot silence a movie that was playing.
    if (track != kAllAudioTracks && track >= s.tracks.size()) {
        g_last_error = "BinkSetSoundTrack: the stream has no such audio track";
        return previous;
    }
    s.selected_track = track;
    return previous;
}

uint32_t BinkGetSoundTrack(BINK* bnk) {
    if (!bnk) return kAllAudioTracks;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return kAllAudioTracks;
    return it->second->selected_track;
}

int64_t BinkGetAudioTimestampMicros(BINK* bnk, uint32_t track) {
    if (!bnk) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_streams.find(bnk->InternalId);
    if (it == g_streams.end()) return 0;
    const auto& tracks = it->second->tracks;
    if (track >= tracks.size()) return 0;
    const AudioTrackState& state = tracks[track];
    if (state.sample_rate == 0u) return 0;
    return static_cast<int64_t>(state.next_sample * 1000000ull /
                                static_cast<uint64_t>(state.sample_rate));
}

// Test-only diagnostic, not part of the guest ABI header: the number of frames
// decoded on a pool worker thread since the process started.
BLACKWALL_BINK2_API uint64_t BinkAsyncWorkerDecodedFramesForTest(void) {
    return g_async_worker_decoded.load(std::memory_order_relaxed);
}

void BinkFreeGlobals(void) {
    StopAndJoinAsyncWorkers(0u, kMaxAsyncThreads);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_async_jobs.clear();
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
