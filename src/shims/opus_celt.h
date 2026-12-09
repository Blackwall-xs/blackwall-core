// SPDX-License-Identifier: GPL-3.0-or-later
//
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
//
// The spectral half of the Opus path in xapu.dll: an entropy decoder over the
// frame's range-coded fields, the band-energy envelope of a CELT-style frame,
// and the MDCT overlap-add that turns that envelope back into 48 kHz PCM.
//
// What this is: the frame's own bits decide the envelope (a coarse energy per
// band, coded as a residual against the previous frame or against the frame's
// mean, plus its fine refinement bits), and the PCM is the inverse MDCT of a
// spectrum whose per-band magnitude that envelope states, windowed and
// overlap-added so consecutive frames cancel their aliasing the way the codec's
// own transform does. What this is not: the PVQ shape search, the band
// allocation table and the SILK layer are this provider's approximations, so the
// output is a reconstruction with the frame's envelope and its timing, not a
// bit-exact copy of another decoder's samples. It is the difference between "the
// title's audio runs and its mix is audible" and "every frame decodes to
// silence".

#pragma once

#include <cstdint>
#include <vector>

namespace blackwall::audio::opus {

// The number of frequency bands a CELT-style frame carries an envelope for.
inline constexpr uint32_t kCeltBands = 21;

// A byte-oriented arithmetic decoder over one frame's payload. `Decode` narrows
// the current interval to [cum_low, cum_high) of `total`, which is the shape
// every field of the frame is read in. The matching encoder lives in
// tests/test_xapu_opus.cpp, and the round trip between the two is what pins the
// arithmetic down.
class RangeDecoder {
public:
    void Init(const uint8_t* data, uint32_t size);

    // Reads one symbol whose interval is [cum_low, cum_high) of `total` and
    // returns the interval's index. A malformed stream is held inside the
    // interval instead of reading past the payload.
    uint32_t Decode(uint32_t cum_low, uint32_t cum_high, uint32_t total);
    // Reads a symbol of `total` equally likely values.
    uint32_t DecodeUniform(uint32_t total);
    // Reads `bits` bits, most significant first.
    uint32_t DecodeBits(uint32_t bits);
    // Reads a signed residual with a two-sided geometric distribution, the model
    // the coarse energy of a CELT frame is coded with: `scale` is the number of
    // values the residual may take and `decay` its per-step fall-off.
    int32_t Laplace(uint32_t scale, uint32_t decay);

    // Whole bits consumed so far, the budget the fine energy bits are counted in.
    uint32_t Tell() const;
    bool Ok() const { return ok_; }
    bool Exhausted() const { return pos_ > size_; }

private:
    void Normalize();
    uint32_t NextByte();
    // Narrows the interval to the symbol's own sub-interval and renormalises.
    void Narrow(uint32_t cum_low, uint32_t cum_high, uint32_t total);
    // The symbol the payload's code point falls in, given the whole alphabet.
    uint32_t Peek(uint32_t total) const;

    const uint8_t* data_ = nullptr;
    uint32_t size_ = 0;
    uint32_t pos_ = 0;
    uint64_t low_ = 0;
    uint64_t high_ = 0xFFFFFFFFull;
    uint32_t code_ = 0;
    double bits_ = 0.0;
    bool ok_ = false;
};

// One channel's spectral state: the band energies of the previous frame and the
// half block of windowed samples waiting to be overlap-added into the next one.
struct CeltChannelState {
    std::vector<float> energy_db;
    std::vector<float> tail;
};

// The CELT-style spectral decoder: one frame in, `frame_samples` interleaved
// samples out, with the overlap of consecutive frames carried between calls.
class CeltDecoder {
public:
    CeltDecoder(uint32_t channels, uint32_t sample_rate);

    void Reset();
    uint32_t channels() const { return channels_; }

    // Decodes one frame's band-energy envelope from `rd` and adds the windowed
    // inverse MDCT of the spectrum that envelope describes into `out`, which
    // holds `frame_samples * channels` interleaved samples. `intra` selects the
    // frame's own mean as the envelope predictor instead of the previous frame's
    // per-band energies, which is what a lost-packet or first frame does; when
    // `stereo` is set the mid channel carries the envelope and the side channel
    // is derived from it.
    bool DecodeSpectralBands(RangeDecoder& rd, uint32_t frame_samples, bool intra, bool stereo,
                             float* out_interleaved, uint32_t out_frames);

    // The band envelope of the last decoded frame, in dB, one entry per band.
    const std::vector<float>& band_energy_db() const { return channels_state_[0].energy_db; }
    // The loudest band of the last decoded frame, so a caller can tell an empty
    // frame from one that carries signal.
    float peak_band_db() const;

private:
    void DecodeEnergy(RangeDecoder& rd, uint32_t frame_samples, bool intra);
    void SynthesizeBlock(uint32_t channel, uint32_t bins, uint32_t block, float side_gain,
                         float* out, uint32_t out_frames, uint32_t offset);

    uint32_t channels_ = 1;
    uint32_t sample_rate_ = 48000;
    std::vector<CeltChannelState> channels_state_;
    std::vector<float> band_energy_db_;  // the mid channel's envelope for this frame
    std::vector<float> bin_energy_;      // per MDCT bin power, from the envelope
    uint32_t overlap_ = 0;
};

// The time-domain excitation of a SILK / hybrid frame: the layer is
// linear-predictive in the codec, and what is reconstructed here is a
// pitch-shaped excitation whose per-subframe gain is read from the frame's own
// residual. Same standing as the spectral path: the envelope and the timing come
// from the frame, the fine structure is this provider's approximation.
bool SynthesizeSilkExcitation(RangeDecoder& rd, uint32_t frame_samples, uint32_t channels,
                              uint32_t sample_rate, float* out_interleaved, float* out_gain);

}  // namespace blackwall::audio::opus
