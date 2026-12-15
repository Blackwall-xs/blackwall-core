// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace blackwall::xma2 {

inline constexpr size_t kPacketBytes = 2048;
inline constexpr size_t kPacketBits = kPacketBytes * 8;
inline constexpr size_t kHeaderBits = 32;
inline constexpr size_t kFrameSamples = 512;
inline constexpr size_t kSubframeSamples = 128;
inline constexpr size_t kMaxBands = 29;
inline constexpr size_t kMaxSubframes = 32;
inline constexpr size_t kBlockSizes = 3;

struct PacketHeader {
    uint32_t frames = 0;
    uint32_t first_frame_bit = 0;
    uint32_t skip = 0;
};

struct Frame {
    std::vector<uint8_t> data;
    size_t bits = 0;
    size_t start = 0;
    bool has_next = false;
    size_t next = 0;
};

bool ParsePacketHeader(const uint8_t* data, size_t len, size_t index, PacketHeader& out);
bool ReadFrame(const uint8_t* data, size_t len, size_t start, Frame& out);

class Decoder {
public:
    Decoder(size_t channels, uint32_t sample_rate);

    size_t Channels() const { return channels_; }
    void Reset();
    bool DecodeFrame(const uint8_t* data, size_t byte_len, size_t bits, std::vector<int16_t>& out);
    void Flush(std::vector<int16_t>& out);

private:
    struct ChannelState {
        size_t prev_block_len = kFrameSamples;
        bool transmit_coefs = false;
        size_t num_subframes = 0;
        size_t subframe_len[kMaxSubframes]{};
        size_t cur_subframe = 0;
        size_t decoded_samples = 0;
        int32_t quant_step = 0;
        bool reuse_sf = false;
        int32_t scale_factor_step = 1;
        int32_t max_scale_factor = 0;
        int32_t saved_scale_factors[2][kMaxBands]{};
        size_t scale_factor_idx = 0;
        size_t scale_factors = 0;
        size_t table_idx = 0;
        size_t num_vec_coeffs = 0;
        float coeffs[kFrameSamples]{};
        float out[kFrameSamples + kFrameSamples / 2]{};
    };

    struct Bits;

    bool DecodeInternal(Bits& b, size_t len);
    bool TileHeader(Bits& b);
    bool SubframeLength(Bits& b, size_t offset, size_t& out_len) const;
    bool Subframe(Bits& b);
    bool ChannelTransform(Bits& b);
    bool ScaleFactors(Bits& b);
    bool Coefficients(Bits& b, size_t c);
    void InverseChannelTransform();

    size_t channels_ = 1;
    size_t num_sfb_[kBlockSizes]{};
    size_t sfb_offsets_[kBlockSizes][kMaxBands + 1]{};
    size_t sf_offsets_[kBlockSizes][kBlockSizes][kMaxBands]{};
    ChannelState ch_[2]{};

    size_t subframe_len_ = kFrameSamples;
    size_t channels_for_cur_subframe_ = 0;
    size_t channel_indexes_[2]{0, 1};
    size_t num_bands_ = 0;
    size_t table_idx_ = 0;
    uint32_t esc_len_ = 0;
    bool transmit_num_vec_coeffs_ = false;
    bool transform_ = false;
    bool transform_band_[kMaxBands]{};
    bool parsed_all_subframes_ = false;
};

// Decodes a sequence of 2048-byte XMA2 packets into interleaved float PCM [-1, 1].
bool DecodeXma2Packets(
    const uint8_t* data,
    size_t bytes,
    uint16_t channels,
    uint32_t sample_rate,
    std::vector<float>& out_pcm,
    uint32_t& out_frames);

// True when the overlap-add and FFT stages are running on the AVX2 path. False
// when the host lacks AVX2 or the scalar reference path was forced.
bool Avx2AccelerationActive();

// Test and diagnostics override for the dispatch: -1 = automatic (AVX2 when the
// host supports it), 0 = force the bit-exact scalar fallback, 1 = force AVX2.
void SetAvx2DispatchOverride(int mode);

namespace detail {

// The sine-window overlap-add stage and the inverse-MDCT half, exposed so a
// test can compare the accelerated path against the scalar reference sample for
// sample. The decoder itself calls the same two functions.
void WindowOverlapBlock(float* block, size_t block_len, const float* window);
void ImdctHalfBlock(const float* input, size_t n, float* out, float scale);

}  // namespace detail

}  // namespace blackwall::xma2
