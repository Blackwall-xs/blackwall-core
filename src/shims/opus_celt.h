// SPDX-License-Identifier: GPL-3.0-or-later
//
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
//
// The spectral half of the Opus path in xapu.dll: an RFC 6716 CELT decoder.
//
// What this is: the frame's own bits are read with the range coder of RFC 6716
// section 4.1 (src/shims/opus_range.h), and everything the bitstream carries -
// the silence, post-filter, transient and intra flags, the coarse and fine band
// energies, the time-frequency resolution changes, the spread, the dynamic
// allocation boosts, the trim, the band allocation itself, the PVQ code words
// decoded through the CWRS enumeration of section 4.3.4, the anti-collapse flag
// - is decoded exactly as the RFC specifies, from the normative tables in
// src/shims/opus_celt_tables.h. A frame decoded here takes the same branch and
// reads the same symbols, in the same order, as any other RFC 6716 decoder.
//
// What this is not: a sample-identical copy of libopus. The synthesis stage -
// the inverse MDCT, its windowing, the overlap-add, the comb post-filter and
// the de-emphasis - is this provider's own transform, written against the same
// mathematical definition but not against libopus's rounding, so the PCM it
// produces is equivalent in content and level, not bit for bit. The SILK layer
// is not reconstructed at all: a SILK or hybrid frame keeps the excitation
// approximation in SynthesizeSilkExcitation() below. The difference is between
// "the title's CELT audio decodes to what the encoder sent" and "every frame
// decodes to silence".

#pragma once

#include <cstdint>
#include <vector>

#include "opus_celt_tables.h"
#include "opus_range.h"

namespace blackwall::audio::opus {

// The number of frequency bands a CELT frame carries an envelope for.
inline constexpr uint32_t kCeltBands = 21;

// What one decoded frame's signalling said, kept for callers and tests: it is
// the part of the decode that is bit-exact, so it is worth being able to assert
// on directly.
struct CeltFrameInfo {
    bool silence = false;
    bool transient = false;
    bool intra = false;
    bool anti_collapse = false;
    bool dual_stereo = false;
    int spread = 0;
    int alloc_trim = 0;
    int coded_bands = 0;
    int intensity = 0;
    int postfilter_pitch = 0;
    float postfilter_gain = 0.0f;
    uint32_t bits_used = 0;
};

// The CELT decoder: one frame in, `frame_samples` interleaved samples out, with
// the band-energy history and the transform overlap of consecutive frames
// carried between calls.
class CeltDecoder {
public:
    CeltDecoder(uint32_t channels, uint32_t sample_rate);

    void Reset();
    uint32_t channels() const { return channels_; }
    uint32_t sample_rate() const { return sample_rate_; }

    // Decodes one 120/240/480/960-sample frame from `rd` into `out`, which
    // holds `frame_samples * channels` interleaved samples. Returns false if
    // the frame size is not one CELT can carry or the buffers are too small; a
    // frame whose payload is malformed is decoded as far as it goes and still
    // produces samples.
    bool DecodeFrame(RangeDecoder& rd, uint32_t frame_samples, float* out_interleaved,
                     uint32_t out_frames);

    // The band envelope of the last decoded frame, in dB, one entry per band.
    const std::vector<float>& band_energy_db() const { return band_energy_db_; }
    // The loudest band of the last decoded frame, so a caller can tell an empty
    // frame from one that carries signal.
    float peak_band_db() const;
    // The signalling of the last decoded frame.
    const CeltFrameInfo& last_frame() const { return last_; }
    // The PVQ pulse count and fine-energy bits per band of the last frame.
    const std::vector<int>& last_pulses() const { return last_pulses_; }
    const std::vector<int>& last_fine_bits() const { return last_fine_bits_; }

private:
    struct ChannelState {
        std::vector<float> energy;       // running coarse energy, log2 domain
        std::vector<float> energy_prev;  // previous frame, for anti-collapse
        std::vector<float> energy_prev2; // frame before that
        std::vector<float> tail;         // windowed overlap of the previous frame
    };

    // Reads the coarse energy of every band out of the frame.
    void DecodeCoarseEnergy(RangeDecoder& rd, int lm, int channels, int intra, uint32_t budget_bits);
    void DecodeFineEnergy(RangeDecoder& rd, int channels, const std::vector<int>& fine_bits);
    void FinaliseEnergy(RangeDecoder& rd, int channels, const std::vector<int>& fine_bits,
                        const std::vector<int>& fine_priority, int bits_left);
    // Rebuilds the band spectrum: one PVQ code word per band, or the folding
    // the frame asked for where a band got no bits.
    void DecodeBands(RangeDecoder& rd, int lm, int short_blocks, int spread, int dual_stereo,
                     int intensity, const std::vector<int>& tf_res,
                     const std::vector<int>& pulses, int total_bits, int balance,
                     int coded_bands);
    void RenderFrame(uint32_t frame_samples, float* out_interleaved, uint32_t out_frames);

    uint32_t channels_ = 1;
    uint32_t sample_rate_ = 48000;
    std::vector<ChannelState> state_;
    std::vector<float> band_energy_db_;
    std::vector<float> spectrum_;  // normalized MDCT coefficients of this frame
    std::vector<int> last_pulses_;
    std::vector<int> last_fine_bits_;
    // Which short blocks of each band the PVQ code word actually populated;
    // anti-collapse fills the ones it did not.
    std::vector<unsigned char> collapse_masks_;
    uint32_t rng_ = 0;
    int postfilter_period_ = 0;
    float postfilter_gain_ = 0.0f;
    CeltFrameInfo last_;
};

// The time-domain excitation of a SILK / hybrid frame: the layer is
// linear-predictive in the codec, and what is reconstructed here is a
// pitch-shaped excitation whose per-subframe gain is read from the frame's own
// residual. Same standing as the spectral path's synthesis stage: the envelope
// and the timing come from the frame, the fine structure is this provider's
// approximation.
bool SynthesizeSilkExcitation(RangeDecoder& rd, uint32_t frame_samples, uint32_t channels,
                              uint32_t sample_rate, float* out_interleaved, float* out_gain);

}  // namespace blackwall::audio::opus
