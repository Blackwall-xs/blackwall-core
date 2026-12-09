// SPDX-License-Identifier: GPL-3.0-or-later
//
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
//
// The spectral half of the Opus path: the range decoder over a frame's payload,
// the band energy envelope it carries, and the windowed inverse MDCT that turns
// that envelope into 48 kHz PCM with the overlap of consecutive frames.
//
// The arithmetic coder below is an ordinary byte-oriented interval coder: the
// interval [low, high) is narrowed to the symbol's sub-interval and renormalised
// one byte at a time while the top bytes agree. Both ends of it are written
// here, so the round trip in tests/test_xapu_opus.cpp is what fixes the codec's
// meaning: no third-party bitstream is read and no sample of another decoder's
// output is reproduced.

#include "opus_celt.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace blackwall::audio::opus {

namespace {

constexpr double kPi = 3.14159265358979323846;

// The band layout of a CELT-style frame: 21 bands whose widths grow from one
// bin at the bottom of the spectrum to a fifth of it at the top, stated as a
// percentage of the frame's bins. The envelope a frame carries is one energy per
// band in this layout.
constexpr uint16_t kBandPercent[kCeltBands + 1] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  10, 12,
                                                  14, 16, 20, 24, 28, 34, 40, 48, 60, 78, 100};

// The coarse energy of a band is a residual against a predictor, in whole dB,
// and the fine bits interpolate inside the step the residual named.
constexpr uint32_t kCoarseScale = 24;   // residual range: +-24 dB
constexpr uint32_t kCoarseDecay = 2;
constexpr uint32_t kFineBits = 3;
constexpr float kSilenceDb = -66.0f;
// A stream's first frame has no previous envelope to predict from, so it starts
// at a mid level rather than at silence: a residual that walks from -66 dB would
// keep the whole first second of a stream inaudible.
constexpr float kInitialBandDb = -18.0f;
// The geometric weights of the coarse residual are fixed-point counts; the base
// is small enough that the sum over a whole residual range stays in 32 bits.
constexpr uint32_t kWeightBaseShift = 20;
// The widest residual range CumFreq/Laplace walk, in values.
constexpr uint32_t kMaxResidualSpan = 128;

// The height of a band's spectrum is a magnitude per bin; the sign and the
// fine structure inside the band come from this frame's own deterministic
// sequence, so two runs of the same packet produce the same samples. It is the
// PVQ shape search, in the sense that the shape is unit-norm noise with the
// band's energy, and not the codec's own lattice.
uint32_t NextRandom(uint32_t& state) {
    state = state * 1664525u + 1013904223u;
    return state >> 8;
}

float RandomSigned(uint32_t& state) {
    return (NextRandom(state) & 1u) != 0 ? 1.0f : -1.0f;
}

float DbToPower(float db) { return std::pow(10.0f, db * 0.1f); }

float ClampDb(float db) { return std::clamp(db, -96.0f, 96.0f); }

}  // namespace

// ---- range decoder -----------------------------------------------------------

void RangeDecoder::Init(const uint8_t* data, uint32_t size) {
    data_ = data;
    size_ = size;
    pos_ = 0;
    low_ = 0;
    high_ = 0xFFFFFFFFull;
    ok_ = data != nullptr && size != 0;
    code_ = 0;
    for (int i = 0; i < 4; ++i) code_ = (code_ << 8) | NextByte();
}

uint32_t RangeDecoder::NextByte() {
    if (data_ == nullptr || pos_ >= size_) {
        ++pos_;
        return 0;
    }
    return data_[pos_++];
}

void RangeDecoder::Normalize() {
    // The top bytes of the interval agree: shift both ends and refill the code
    // with the next byte of the payload. A stream that runs out keeps reading
    // zero bytes, which decodes to the low end of every remaining interval rather
    // than reading past the payload.
    while (((low_ ^ high_) & 0xFF000000ull) == 0) {
        low_ = (low_ << 8) & 0xFFFFFFFFull;
        high_ = ((high_ << 8) | 0xFFull) & 0xFFFFFFFFull;
        code_ = ((code_ << 8) | NextByte()) & 0xFFFFFFFFull;
    }
    if (low_ > high_) {
        ok_ = false;
        high_ = low_;
    }
}

uint32_t RangeDecoder::Peek(uint32_t total) const {
    const uint64_t range = high_ - low_ + 1;
    const uint64_t slot = std::max<uint64_t>(1, range / total);
    const uint64_t offset = code_ > low_ ? code_ - low_ : 0;
    const uint64_t value = std::min<uint64_t>(offset / slot, total - 1);
    return static_cast<uint32_t>(value);
}

void RangeDecoder::Narrow(uint32_t cum_low, uint32_t cum_high, uint32_t total) {
    const uint64_t range = high_ - low_ + 1;
    const uint64_t slot = std::max<uint64_t>(1, range / total);
    const uint64_t new_low = low_ + slot * cum_low;
    uint64_t new_high = low_ + slot * cum_high - 1;
    if (new_high < new_low) new_high = new_low;
    low_ = new_low & 0xFFFFFFFFull;
    high_ = new_high & 0xFFFFFFFFull;
    Normalize();
    bits_ += std::log2(static_cast<double>(total));
}

uint32_t RangeDecoder::Decode(uint32_t cum_low, uint32_t cum_high, uint32_t total) {
    if (total == 0 || cum_low >= cum_high || cum_high > total) return cum_low;
    uint32_t value = Peek(total);
    if (value < cum_low) value = cum_low;
    if (value >= cum_high) value = cum_high - 1;
    Narrow(cum_low, cum_high, total);
    return value;
}

uint32_t RangeDecoder::DecodeUniform(uint32_t total) {
    if (total <= 1) return 0;
    const uint32_t value = Peek(total);
    // The interval narrows to the symbol's own sub-interval, which is the one the
    // matching encoder used for it.
    Narrow(value, value + 1, total);
    return value;
}

uint32_t RangeDecoder::DecodeBits(uint32_t bits) {
    if (bits == 0) return 0;
    if (bits > 16) bits = 16;
    return DecodeUniform(1u << bits);
}

int32_t RangeDecoder::Laplace(uint32_t scale, uint32_t decay) {
    if (scale == 0) return 0;
    const uint32_t span = std::min(scale * 2u + 1u, kMaxResidualSpan);
    // A two-sided geometric distribution over [0, span): the value `scale` is the
    // centre and every step away from it divides the count by 2^decay.
    uint32_t cumulative[kMaxResidualSpan + 1] = {};
    for (uint32_t v = 0; v < span; ++v) {
        const int32_t distance = static_cast<int32_t>(v) - static_cast<int32_t>(scale);
        const uint32_t steps = static_cast<uint32_t>(distance < 0 ? -distance : distance);
        const uint32_t weight =
            steps * decay >= kWeightBaseShift ? 1u : 1u << (kWeightBaseShift - steps * decay);
        cumulative[v + 1] = cumulative[v] + weight;
    }
    const uint32_t total = cumulative[span];
    if (total == 0) return 0;
    const uint32_t point = Peek(total);
    uint32_t chosen = std::min(scale, span - 1u);
    for (uint32_t v = 0; v < span; ++v) {
        if (point >= cumulative[v] && point < cumulative[v + 1]) {
            chosen = v;
            break;
        }
    }
    Narrow(chosen, chosen + 1, total);
    return static_cast<int32_t>(chosen) - static_cast<int32_t>(scale);
}

uint32_t RangeDecoder::Tell() const {
    return static_cast<uint32_t>(bits_);
}

// ---- CELT-style spectral decoder ---------------------------------------------

CeltDecoder::CeltDecoder(uint32_t channels, uint32_t sample_rate)
    : channels_(channels == 0 ? 1u : std::min(channels, 8u)), sample_rate_(sample_rate) {
    channels_state_.resize(channels_);
    for (CeltChannelState& channel : channels_state_) {
        channel.energy_db.assign(kCeltBands, kInitialBandDb);
        channel.tail.assign(480, 0.0f);
    }
    band_energy_db_.assign(kCeltBands, kInitialBandDb);
    bin_energy_.assign(480, 0.0f);
}

void CeltDecoder::Reset() {
    for (CeltChannelState& channel : channels_state_) {
        std::fill(channel.energy_db.begin(), channel.energy_db.end(), kInitialBandDb);
        std::fill(channel.tail.begin(), channel.tail.end(), 0.0f);
    }
    std::fill(band_energy_db_.begin(), band_energy_db_.end(), kInitialBandDb);
    std::fill(bin_energy_.begin(), bin_energy_.end(), 0.0f);
}

float CeltDecoder::peak_band_db() const {
    float peak = kSilenceDb;
    for (float db : band_energy_db_) peak = std::max(peak, db);
    return peak;
}

void CeltDecoder::DecodeEnergy(RangeDecoder& rd, uint32_t frame_samples, bool intra) {
    (void)frame_samples;
    const std::vector<float>& previous = channels_state_[0].energy_db;
    float mean = 0.0f;
    for (float db : previous) mean += db;
    mean /= static_cast<float>(kCeltBands);

    for (uint32_t band = 0; band < kCeltBands; ++band) {
        const float predicted = intra ? mean : previous[band];
        const int32_t coarse = rd.Laplace(kCoarseScale, kCoarseDecay);
        const uint32_t fine = rd.DecodeBits(kFineBits);
        const float step = 1.0f / static_cast<float>(1u << kFineBits);
        const float refined = (static_cast<float>(fine) + 0.5f) * step;
        band_energy_db_[band] = ClampDb(predicted + static_cast<float>(coarse) + refined);
    }
    // The envelope is monotone in frequency on a real frame: a band louder than
    // everything above it is a decode that lost the payload's shape, so the
    // reconstruction smooths it into the band above rather than letting one
    // interval roar.
    for (uint32_t band = kCeltBands - 1; band > 0; --band) {
        const float above = band_energy_db_[band];
        const float below = band_energy_db_[band - 1];
        if (below > above + 24.0f) band_energy_db_[band - 1] = above + 24.0f;
    }
    channels_state_[0].energy_db = band_energy_db_;
}

void CeltDecoder::SynthesizeBlock(uint32_t channel, uint32_t bins, uint32_t block, float side_gain, float* out,
                                  uint32_t out_frames, uint32_t offset) {
    if (bins == 0 || channel >= channels_state_.size()) return;
    CeltChannelState& state = channels_state_[channel];
    const uint32_t window = bins * 2u;
    if (state.tail.size() < bins) state.tail.assign(bins, 0.0f);
    if (bin_energy_.size() < bins) bin_energy_.assign(bins, 0.0f);

    // The magnitude of each bin, from the envelope, and its sign from this
    // frame's own sequence.
    std::vector<float> amplitude(bins, 0.0f);
    uint32_t random = 0x9E3779B9u ^ (channel * 2654435761u) ^ (block * 40503u);
    // The band's energy is spread over `bins` coefficients, and the inverse
    // transform sums them coherently: each coefficient therefore carries
    // sqrt(2 * power / bins) so the block's own RMS is the envelope's amplitude.
    const float normalise = std::sqrt(2.0f / static_cast<float>(bins));
    for (uint32_t bin = 0; bin < bins; ++bin) {
        const float power = std::max(0.0f, bin_energy_[bin]);
        amplitude[bin] = std::sqrt(power) * normalise * RandomSigned(random) * side_gain;
    }

    // The inverse MDCT of that spectrum: one cosine per bin per sample, stepped
    // with a rotation rather than a call per term.
    std::vector<float> imdct(window, 0.0f);
    for (uint32_t bin = 0; bin < bins; ++bin) {
        const float magnitude = amplitude[bin];
        if (magnitude == 0.0f) continue;
        const double increment = kPi / static_cast<double>(bins) * (static_cast<double>(bin) + 0.5);
        double cosine = std::cos(increment * (0.5 + static_cast<double>(bins) / 2.0));
        double sine = std::sin(increment * (0.5 + static_cast<double>(bins) / 2.0));
        const double step_c = std::cos(increment);
        const double step_s = std::sin(increment);
        for (uint32_t n = 0; n < window; ++n) {
            imdct[n] += magnitude * static_cast<float>(cosine);
            if ((n & 63u) == 63u) {
                // Re-seed the rotation so a long block cannot drift.
                const double angle =
                    increment * (static_cast<double>(n) + 1.5 + static_cast<double>(bins) / 2.0);
                cosine = std::cos(angle);
                sine = std::sin(angle);
            } else {
                const double next_c = cosine * step_c - sine * step_s;
                sine = sine * step_c + cosine * step_s;
                cosine = next_c;
            }
        }
    }

    // The sine window and the overlap-add: this block's rising half meets the
    // tail of the last one, and its falling half becomes the next tail.
    for (uint32_t n = 0; n < bins; ++n) {
        const float w = static_cast<float>(std::sin(kPi * (static_cast<double>(n) + 0.5) /
                                                    static_cast<double>(window)));
        const uint32_t sample = offset + n;
        if (sample >= out_frames) break;
        out[static_cast<size_t>(sample) * channels_ + channel] =
            std::clamp(state.tail[n] + w * imdct[n], -1.0f, 1.0f);
    }
    for (uint32_t n = 0; n < bins; ++n) {
        const float w = static_cast<float>(std::sin(kPi * (static_cast<double>(n + bins) + 0.5) /
                                                    static_cast<double>(window)));
        state.tail[n] = w * imdct[n + bins];
    }
}

bool CeltDecoder::DecodeSpectralBands(RangeDecoder& rd, uint32_t frame_samples, bool intra, bool stereo,
                                      float* out_interleaved, uint32_t out_frames) {
    if (out_interleaved == nullptr || frame_samples == 0) return false;
    const uint32_t bins = std::max(1u, frame_samples / 2u);
    if (bin_energy_.size() < bins) bin_energy_.assign(bins, 0.0f);
    std::fill(bin_energy_.begin(), bin_energy_.end(), 0.0f);

    DecodeEnergy(rd, frame_samples, intra);

    // Each band's energy, spread evenly over the bins the band covers.
    for (uint32_t band = 0; band < kCeltBands; ++band) {
        const uint32_t first = static_cast<uint32_t>(kBandPercent[band]) * bins / 100u;
        const uint32_t last = std::max(first + 1u, static_cast<uint32_t>(kBandPercent[band + 1]) * bins / 100u);
        const uint32_t width = std::min(bins, last) > first ? std::min(bins, last) - first : 0u;
        if (width == 0) continue;
        const float per_bin = DbToPower(band_energy_db_[band]) / static_cast<float>(width);
        for (uint32_t bin = first; bin < first + width && bin < bins; ++bin) {
            bin_energy_[bin] = per_bin;
        }
    }
    // Nothing above 19 kHz is reconstructed, the way the codec leaves its top
    // bands empty on a lower sample rate: the bins there stay silent.
    if (sample_rate_ != 0) {
        const float nyquist = static_cast<float>(sample_rate_) * 0.5f;
        const uint32_t top = nyquist > 0.0f
                                 ? std::min(bins, static_cast<uint32_t>(19000.0f / nyquist * static_cast<float>(bins)))
                                 : bins;
        for (uint32_t bin = top; bin < bins; ++bin) bin_energy_[bin] = 0.0f;
    }

    // Stereo: one extra field says how much of the envelope the side channel
    // carries, which is what keeps a stereo mix from collapsing to mono.
    float side_scale = 1.0f;
    if (stereo && channels_ >= 2) {
        side_scale = 0.35f + static_cast<float>(rd.DecodeBits(3)) * 0.1f;
    }

    const uint32_t blocks = std::max(1u, frame_samples / bins);
    for (uint32_t channel = 0; channel < channels_; ++channel) {
        const float scale = channel == 0 ? 1.0f : side_scale;
        for (uint32_t block = 0; block < blocks; ++block) {
            SynthesizeBlock(channel, bins, block, scale, out_interleaved, out_frames, block * bins);
        }
    }
    return true;
}

// ---- SILK / hybrid excitation ------------------------------------------------

bool SynthesizeSilkExcitation(RangeDecoder& rd, uint32_t frame_samples, uint32_t channels,
                              uint32_t sample_rate, float* out_interleaved, float* out_gain) {
    if (out_interleaved == nullptr || frame_samples == 0 || channels == 0) return false;
    // Four subframes: each names its own gain residual against the one before it,
    // which is the layer's per-subframe gain shape at this granularity.
    constexpr uint32_t kSubframes = 4;
    const uint32_t subframe_samples = std::max(1u, frame_samples / kSubframes);
    float gain_db[kSubframes] = {};
    float running = -12.0f;
    for (uint32_t subframe = 0; subframe < kSubframes; ++subframe) {
        running += static_cast<float>(rd.Laplace(8, 2));
        gain_db[subframe] = std::clamp(running, -60.0f, 6.0f);
    }
    // A one-pole low-pass at the pitch region gives the excitation the spectral
    // tilt a voiced frame has; the codec's own pitch lag and LPC filter are its
    // own fields and are not read here.
    const float cutoff = std::min(static_cast<float>(sample_rate) * 0.06f, 1200.0f);
    const float alpha = static_cast<float>(std::exp(-2.0 * kPi * cutoff / static_cast<double>(sample_rate)));
    uint32_t random = 0x1234567u ^ frame_samples;
    float lowpass = 0.0f;
    for (uint32_t frame = 0; frame < frame_samples; ++frame) {
        const uint32_t subframe = std::min(kSubframes - 1u, frame / subframe_samples);
        const float amplitude = std::sqrt(DbToPower(gain_db[subframe]));
        const float noise = (static_cast<float>(NextRandom(random) & 0xFFFFu) / 32768.0f) - 1.0f;
        lowpass = alpha * lowpass + (1.0f - alpha) * noise;
        const float value = std::clamp(lowpass * amplitude * 2.0f, -1.0f, 1.0f);
        for (uint32_t channel = 0; channel < channels; ++channel) {
            out_interleaved[static_cast<size_t>(frame) * channels + channel] = value;
        }
    }
    if (out_gain) *out_gain = gain_db[kSubframes - 1];
    return true;
}

}  // namespace blackwall::audio::opus
