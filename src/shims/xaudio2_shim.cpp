// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/audio/xaudio2_abi.h"
#include "xma2_decoder.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

// xaudio2_guest.cpp
extern "C" int32_t BlackwallGuestXAudio2Create(void** out, uint32_t flags, uint32_t processor);

namespace {

constexpr int32_t kS_OK = 0;
constexpr int32_t kE_INVALIDARG = static_cast<int32_t>(0x80070057u);
constexpr int32_t kE_HANDLE = static_cast<int32_t>(0x80070006u);
constexpr int32_t kE_FAIL = static_cast<int32_t>(0x80004005u);
constexpr int32_t kE_NOTIMPL = static_cast<int32_t>(0x80004001u);

enum class VoiceKind {
    kMastering,
    kSubmix,
    kSource,
};

struct QueuedAudioBuffer {
    std::vector<float> samples;  // interleaved float32
    uint32_t channels = 2;
    uint32_t frame_count = 0;
    double read_pos = 0.0;
    void* context = nullptr;
};

struct EffectSlot {
    uint32_t type = 0;
    bool enabled = true;
    uint32_t output_channels = 0;
    std::vector<uint8_t> params;  // one of the BLACKWALL_FX_*_PARAMETERS blobs

    // Reverb state.
    std::vector<float> delay;
    size_t delay_pos = 0;
    std::vector<float> damp;

    // Equalizer state: two one-pole splits, per channel.
    std::vector<float> eq_low;
    std::vector<float> eq_high;

    // Volume meter readings.
    float meter_peak = 0.0f;
    double meter_sum_sq = 0.0;
    uint64_t meter_frames = 0;
};

struct VoiceObject {
    uint64_t engine_handle = 0;
    VoiceKind kind = VoiceKind::kSource;
    XAUDIO2_WAVE_FORMAT format{};
    bool playing = false;
    float volume = 1.0f;
    float frequency_ratio = 1.0f;
    float max_frequency_ratio = 2.0f;
    uint32_t matrix_src_ch = 0;
    uint32_t matrix_dst_ch = 0;
    std::vector<float> output_matrix;
    std::deque<QueuedAudioBuffer> queue;
    uint64_t samples_played = 0;
    double playhead = 0.0;  // source samples consumed, in source-sample units

    // Where this voice's output goes. Empty means the mastering voice.
    std::vector<XAUDIO2_SEND_DESCRIPTOR> sends;

    // Effect chain applied after the voice's own volume.
    std::vector<EffectSlot> effects;

    // Input filter. XAudio2 leaves it disabled until a title enables it.
    XAUDIO2_FILTER_PARAMETERS filter{BLACKWALL_FILTER_LOWPASS, 1000.0f, 1.0f};
    bool filter_enabled = false;
    std::vector<float> filter_state;  // two one-pole states per channel

    uint32_t channels() const { return format.Channels == 0 ? 2u : format.Channels; }
};

struct EngineObject {
    bool running = true;
    uint32_t master_channels = 2;
    uint32_t master_sample_rate = 48000;
    uint64_t mastering_voice = 0;
    uint64_t total_frames_mixed = 0;
    std::vector<uint64_t> voice_handles;
};

struct AudioState {
    std::mutex mu;
    uint64_t next_handle = 1;
    std::unordered_map<uint64_t, std::shared_ptr<EngineObject>> engines;
    std::unordered_map<uint64_t, std::shared_ptr<VoiceObject>> voices;
};

AudioState& State() {
    static AudioState s;
    return s;
}

int32_t DecodeXma2Internal(
    const uint8_t* packet_data,
    uint32_t packet_bytes,
    std::vector<float>& out_pcm,
    uint32_t& out_frames,
    uint16_t& out_channels,
    uint16_t hint_channels = 2,
    uint32_t hint_rate = 48000) {
    if (!packet_data || packet_bytes < 4) {
        return kE_INVALIDARG;
    }
    if (packet_bytes >= sizeof(XMA2_PACKET_HEADER)) {
        XMA2_PACKET_HEADER hdr{};
        std::memcpy(&hdr, packet_data, sizeof(hdr));
        if (hdr.Magic == 0x32414D58u) {
            if (hdr.Channels == 0 || hdr.Channels > 8 || hdr.SampleCount == 0) {
                return kE_INVALIDARG;
            }
            const uint32_t total_samples = hdr.SampleCount * hdr.Channels;
            const uint32_t payload_bytes = packet_bytes - static_cast<uint32_t>(sizeof(hdr));
            if (payload_bytes < total_samples) {
                return kE_INVALIDARG;
            }

            // DPCM-style deterministic XMA2 test packet decoder (8-bit signed delta * StepSize).
            out_pcm.resize(total_samples);
            const int8_t* deltas = reinterpret_cast<const int8_t*>(packet_data + sizeof(hdr));
            std::vector<int32_t> acc(hdr.Channels, hdr.InitialSample);
            const int32_t step = hdr.StepSize > 0 ? hdr.StepSize : 64;

            for (uint32_t f = 0; f < hdr.SampleCount; ++f) {
                for (uint16_t ch = 0; ch < hdr.Channels; ++ch) {
                    const uint32_t idx = f * hdr.Channels + ch;
                    acc[ch] = std::clamp(acc[ch] + static_cast<int32_t>(deltas[idx]) * step, -32768, 32767);
                    out_pcm[idx] = static_cast<float>(acc[ch]) / 32768.0f;
                }
            }

            out_frames = hdr.SampleCount;
            out_channels = hdr.Channels;
            return kS_OK;
        }
    }

    // Production 2048-byte XMA2 packet stream (WMA Pro 512-sample MDCT frames).
    if (packet_bytes < blackwall::xma2::kPacketBytes) {
        return kE_INVALIDARG;
    }
    const uint16_t ch = (hint_channels >= 1 && hint_channels <= 2) ? hint_channels : 2;
    if (!blackwall::xma2::DecodeXma2Packets(packet_data, packet_bytes, ch, hint_rate, out_pcm, out_frames)) {
        return kE_FAIL;
    }
    out_channels = ch;
    return kS_OK;
}

// ---- deterministic DSP -------------------------------------------------------

constexpr float kPi = 3.14159265358979323846f;

float OnePoleAlpha(float cutoff_hz, uint32_t sample_rate) {
    if (sample_rate == 0) return 0.0f;
    const float nyquist = static_cast<float>(sample_rate) * 0.5f;
    const float fc = std::clamp(cutoff_hz, 1.0f, nyquist * 0.999f);
    return std::exp(-2.0f * kPi * fc / static_cast<float>(sample_rate));
}

// The filter is two cascaded one-pole low-passes at the cutoff. Their
// difference is a band around it, which complements to a notch, and a single
// pass complements to a high-pass. Nothing here needs an allocated biquad.
void ApplyVoiceFilter(VoiceObject& v, float* buf, uint32_t frames, uint32_t channels, uint32_t sample_rate) {
    if (!v.filter_enabled) return;
    if (v.filter.Type > BLACKWALL_FILTER_NOTCH) return;
    const float q_inv = std::clamp(v.filter.OneOverQ, 0.001f, 1000.0f);
    const float spread = std::clamp(q_inv * 0.25f, 0.01f, 0.4f);
    const float base = std::clamp(v.filter.Frequency, 1.0f, static_cast<float>(sample_rate) * 0.499f);
    const float a1 = OnePoleAlpha(base * (1.0f - spread), sample_rate);
    const float a2 = OnePoleAlpha(base * (1.0f + spread), sample_rate);

    if (v.filter_state.size() != static_cast<size_t>(channels) * 2u) {
        v.filter_state.assign(static_cast<size_t>(channels) * 2u, 0.0f);
    }
    for (uint32_t f = 0; f < frames; ++f) {
        for (uint32_t ch = 0; ch < channels; ++ch) {
            const size_t idx = static_cast<size_t>(f) * channels + ch;
            const float x = buf[idx];
            float& s1 = v.filter_state[static_cast<size_t>(ch) * 2u + 0u];
            float& s2 = v.filter_state[static_cast<size_t>(ch) * 2u + 1u];
            s1 = a1 * s1 + (1.0f - a1) * x;
            s2 = a2 * s2 + (1.0f - a2) * x;
            const float band = s1 - s2;
            switch (v.filter.Type) {
                case BLACKWALL_FILTER_LOWPASS: buf[idx] = s2; break;
                case BLACKWALL_FILTER_HIGHPASS: buf[idx] = x - s2; break;
                case BLACKWALL_FILTER_BANDPASS: buf[idx] = band; break;
                default: buf[idx] = x - band; break;  // notch
            }
        }
    }
}

template <typename T>
bool EffectParamsMatch(const EffectSlot& fx) {
    return fx.params.size() == sizeof(T);
}

float DbToLinear(float db) { return std::pow(10.0f, db / 20.0f); }

// Applies one effect to an interleaved float buffer in place. A volume meter
// only observes; the reverb and the equalizer alter the signal.
void ApplyEffectSlot(EffectSlot& fx, float* buf, uint32_t frames, uint32_t channels, uint32_t sample_rate) {
    if (!fx.enabled || channels == 0 || frames == 0) return;

    if (fx.type == BLACKWALL_FX_VOLUME_METER) {
        float peak = fx.meter_peak;
        const size_t total = static_cast<size_t>(frames) * channels;
        for (size_t i = 0; i < total; ++i) {
            const float a = std::fabs(buf[i]);
            if (a > peak) peak = a;
            fx.meter_sum_sq += static_cast<double>(a) * static_cast<double>(a);
        }
        fx.meter_peak = peak;
        fx.meter_frames += total;
        return;
    }

    if (fx.type == BLACKWALL_FX_REVERB) {
        BLACKWALL_FX_REVERB_PARAMETERS p{};
        if (!EffectParamsMatch<BLACKWALL_FX_REVERB_PARAMETERS>(fx)) return;
        std::memcpy(&p, fx.params.data(), sizeof(p));

        const float wet = std::clamp(p.WetDryMix, 0.0f, 100.0f) / 100.0f;
        const float decay = std::clamp(p.DecayTime, 0.001f, 4.0f);
        const float room = std::clamp(p.RoomSize, 0.0f, 100.0f) / 100.0f;
        const float damp = std::clamp(p.Damping, 0.0f, 1.0f);
        const size_t delay_samples = std::max<size_t>(1u, static_cast<size_t>(decay * 0.125f * sample_rate));
        const size_t needed = delay_samples * channels;
        if (fx.delay.size() != needed) {
            fx.delay.assign(needed, 0.0f);
            fx.delay_pos = 0;
            fx.damp.assign(channels, 0.0f);
        }
        const float feedback = std::clamp(0.25f + room * 0.6f, 0.0f, 0.9f);

        for (uint32_t f = 0; f < frames; ++f) {
            fx.delay_pos = (fx.delay_pos + 1u) % delay_samples;
            for (uint32_t ch = 0; ch < channels; ++ch) {
                const size_t d = fx.delay_pos * channels + ch;
                const size_t idx = static_cast<size_t>(f) * channels + ch;
                const float dry = buf[idx];
                const float wet_sample = fx.delay[d];
                fx.damp[ch] = damp * fx.damp[ch] + (1.0f - damp) * wet_sample;
                fx.delay[d] = std::clamp(dry + fx.damp[ch] * feedback, -4.0f, 4.0f);
                buf[idx] = std::clamp(dry * (1.0f - wet) + wet_sample * wet, -1.0f, 1.0f);
            }
        }
        return;
    }

    if (fx.type == BLACKWALL_FX_EQUALIZER) {
        BLACKWALL_FX_EQUALIZER_PARAMETERS p{};
        if (!EffectParamsMatch<BLACKWALL_FX_EQUALIZER_PARAMETERS>(fx)) return;
        std::memcpy(&p, fx.params.data(), sizeof(p));

        if (fx.eq_low.size() != channels) {
            fx.eq_low.assign(channels, 0.0f);
            fx.eq_high.assign(channels, 0.0f);
        }
        const float low_gain = DbToLinear(std::clamp(p.BandGainDb[0], -24.0f, 24.0f));
        const float mid_gain = DbToLinear(std::clamp(p.BandGainDb[1], -24.0f, 24.0f));
        const float high_gain = DbToLinear(std::clamp(p.BandGainDb[2], -24.0f, 24.0f));
        const float a_low = OnePoleAlpha(250.0f, sample_rate);
        const float a_high = OnePoleAlpha(4000.0f, sample_rate);

        for (uint32_t f = 0; f < frames; ++f) {
            for (uint32_t ch = 0; ch < channels; ++ch) {
                const size_t idx = static_cast<size_t>(f) * channels + ch;
                const float x = buf[idx];
                float& low = fx.eq_low[ch];
                float& high = fx.eq_high[ch];
                low = a_low * low + (1.0f - a_low) * x;
                high = a_high * high + (1.0f - a_high) * x;
                const float low_band = low;
                const float high_band = x - high;
                const float mid_band = x - low_band - high_band;
                buf[idx] = std::clamp(low_band * low_gain + mid_band * mid_gain + high_band * high_gain, -1.0f, 1.0f);
            }
        }
        return;
    }
}

void ApplyEffectChain(VoiceObject& v, float* buf, uint32_t frames, uint32_t channels, uint32_t sample_rate) {
    for (auto& fx : v.effects) {
        ApplyEffectSlot(fx, buf, frames, channels, sample_rate);
    }
}

// Folds `src` into an interleaved `dst` buffer, mapping channels the way a
// voice's output matrix does when none was set: mono replicates, a wider
// source is taken modulo the destination, and a narrower one repeats.
void MixInto(float* dst, uint32_t dst_ch, const float* src, uint32_t src_ch, uint32_t frames) {
    if (dst_ch == 0 || src_ch == 0) return;
    for (uint32_t f = 0; f < frames; ++f) {
        for (uint32_t dc = 0; dc < dst_ch; ++dc) {
            const uint32_t sc = (src_ch == 1u) ? 0u : (dc % src_ch);
            dst[static_cast<size_t>(f) * dst_ch + dc] += src[static_cast<size_t>(f) * src_ch + sc];
        }
    }
}

// Same, but through the voice's configured output matrix when it matches.
void MixIntoWithMatrix(float* dst, uint32_t dst_ch, const float* src, uint32_t src_ch, uint32_t frames,
                       const VoiceObject& v) {
    const bool use_matrix = v.matrix_src_ch == src_ch && v.matrix_dst_ch == dst_ch &&
                            v.output_matrix.size() == static_cast<size_t>(src_ch) * dst_ch;
    if (!use_matrix) {
        MixInto(dst, dst_ch, src, src_ch, frames);
        return;
    }
    for (uint32_t f = 0; f < frames; ++f) {
        for (uint32_t dc = 0; dc < dst_ch; ++dc) {
            float sum = 0.0f;
            for (uint32_t sc = 0; sc < src_ch; ++sc) {
                sum += src[static_cast<size_t>(f) * src_ch + sc] * v.output_matrix[static_cast<size_t>(dc) * src_ch + sc];
            }
            dst[static_cast<size_t>(f) * dst_ch + dc] += sum;
        }
    }
}

// ---- PCM buffer conversion ---------------------------------------------------

// PCM container widths the buffer submit path converts. 8-bit PCM is unsigned
// with a 128 midpoint; 16, 24 and 32-bit PCM are signed little-endian two's
// complement. Any other container width is refused when the voice is created.
constexpr uint16_t kPcm8Bit = 8;
constexpr uint16_t kPcm16Bit = 16;
constexpr uint16_t kPcm24Bit = 24;
constexpr uint16_t kPcm32Bit = 32;

bool IsSupportedPcmWidth(uint16_t bits) {
    return bits == kPcm8Bit || bits == kPcm16Bit || bits == kPcm24Bit || bits == kPcm32Bit;
}

// Normalises one PCM sample to the float range [-1, 1). The 24-bit sample is
// read byte by byte so the read does not depend on host alignment.
float ReadPcmSample(const uint8_t* data, uint16_t bits) {
    switch (bits) {
        case kPcm8Bit:
            return (static_cast<int32_t>(data[0]) - 128) / 128.0f;
        case kPcm16Bit: {
            int16_t s = 0;
            std::memcpy(&s, data, sizeof(s));
            return static_cast<float>(s) / 32768.0f;
        }
        case kPcm24Bit: {
            int32_t s = static_cast<int32_t>(data[0]) | (static_cast<int32_t>(data[1]) << 8) |
                        (static_cast<int32_t>(data[2]) << 16);
            if ((s & 0x00800000) != 0) s |= static_cast<int32_t>(0xFF000000u);
            return static_cast<float>(s) / 8388608.0f;
        }
        case kPcm32Bit: {
            int32_t s = 0;
            std::memcpy(&s, data, sizeof(s));
            return static_cast<float>(s) / 2147483648.0f;
        }
        default:
            return 0.0f;
    }
}

// Converts a PCM buffer into the float queue. BlockAlign is the byte stride of
// one frame, so frame `f` starts at `f * BlockAlign` and its channel samples
// sit at `channel * (BitsPerSample / 8)` inside the frame. A buffer whose byte
// count is not a whole number of frames keeps the whole frames only.
int32_t ConvertPcmBuffer(const XAUDIO2_WAVE_FORMAT& format,
                         const XAUDIO2_BUFFER* buffer,
                         QueuedAudioBuffer& out) {
    if (!IsSupportedPcmWidth(format.BitsPerSample)) return kE_NOTIMPL;
    const uint32_t channels = format.Channels;
    if (channels == 0) return kE_INVALIDARG;
    const uint32_t sample_bytes = format.BitsPerSample / 8u;
    const uint32_t tight_align = channels * sample_bytes;
    const uint32_t block_align = format.BlockAlign == 0 ? tight_align : format.BlockAlign;
    if (block_align < tight_align) return kE_INVALIDARG;

    out.channels = channels;
    out.frame_count = buffer->AudioBytes / block_align;
    out.samples.resize(static_cast<size_t>(out.frame_count) * channels);
    const uint8_t* data = buffer->AudioData;
    for (uint32_t f = 0; f < out.frame_count; ++f) {
        const uint8_t* frame = data + static_cast<size_t>(f) * block_align;
        for (uint32_t c = 0; c < channels; ++c) {
            out.samples[static_cast<size_t>(f) * channels + c] =
                ReadPcmSample(frame + static_cast<size_t>(c) * sample_bytes, format.BitsPerSample);
        }
    }
    return kS_OK;
}

}  // namespace

extern "C" {

int32_t XAudio2CreateEngine(uint32_t /*flags*/, uint64_t* out_engine) {
    if (!out_engine) return kE_INVALIDARG;
    auto eng = std::make_shared<EngineObject>();
    std::lock_guard<std::mutex> lk(State().mu);
    const uint64_t h = State().next_handle++;
    State().engines[h] = std::move(eng);
    *out_engine = h;
    return kS_OK;
}

int32_t XAudio2DestroyEngine(uint64_t engine) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto it = State().engines.find(engine);
    if (it == State().engines.end()) return kE_HANDLE;
    for (uint64_t vh : it->second->voice_handles) {
        State().voices.erase(vh);
    }
    State().engines.erase(it);
    return kS_OK;
}

int32_t XAudio2StartEngine(uint64_t engine) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto it = State().engines.find(engine);
    if (it == State().engines.end()) return kE_HANDLE;
    it->second->running = true;
    return kS_OK;
}

int32_t XAudio2StopEngine(uint64_t engine) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto it = State().engines.find(engine);
    if (it == State().engines.end()) return kE_HANDLE;
    it->second->running = false;
    return kS_OK;
}

int32_t XAudio2GetPerformanceData(uint64_t engine, XAUDIO2_PERFORMANCE_DATA* out_data) {
    if (!out_data) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto it = State().engines.find(engine);
    if (it == State().engines.end()) return kE_HANDLE;

    XAUDIO2_PERFORMANCE_DATA data{};
    data.TotalFramesMixed = it->second->total_frames_mixed;
    for (uint64_t vh : it->second->voice_handles) {
        auto vit = State().voices.find(vh);
        if (vit == State().voices.end()) continue;
        if (vit->second->kind == VoiceKind::kSource) {
            data.TotalSourceVoiceCount++;
            if (vit->second->playing && !vit->second->queue.empty()) {
                data.ActiveSourceVoiceCount++;
            }
        } else if (vit->second->kind == VoiceKind::kSubmix) {
            data.ActiveSubmixVoiceCount++;
        }
    }
    *out_data = data;
    return kS_OK;
}

int32_t XAudio2CreateMasteringVoice(
    uint64_t engine,
    uint32_t input_channels,
    uint32_t input_sample_rate,
    uint64_t* out_voice) {
    if (!out_voice) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto it = State().engines.find(engine);
    if (it == State().engines.end()) return kE_HANDLE;

    const uint32_t ch = input_channels == 0 ? 2u : input_channels;
    const uint32_t sr = input_sample_rate == 0 ? 48000u : input_sample_rate;
    it->second->master_channels = ch;
    it->second->master_sample_rate = sr;

    auto v = std::make_shared<VoiceObject>();
    v->engine_handle = engine;
    v->kind = VoiceKind::kMastering;
    v->format.FormatTag = BLACKWALL_WAVE_FORMAT_IEEE_FLOAT;
    v->format.Channels = static_cast<uint16_t>(ch);
    v->format.SampleRate = sr;
    v->format.BitsPerSample = 32;
    v->playing = true;

    const uint64_t vh = State().next_handle++;
    State().voices[vh] = std::move(v);
    it->second->mastering_voice = vh;
    it->second->voice_handles.push_back(vh);
    *out_voice = vh;
    return kS_OK;
}

int32_t XAudio2CreateSubmixVoice(
    uint64_t engine,
    uint32_t input_channels,
    uint32_t input_sample_rate,
    uint32_t /*processing_stage*/,
    uint64_t* out_voice) {
    if (!out_voice || input_channels == 0 || input_sample_rate == 0) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto it = State().engines.find(engine);
    if (it == State().engines.end()) return kE_HANDLE;

    auto v = std::make_shared<VoiceObject>();
    v->engine_handle = engine;
    v->kind = VoiceKind::kSubmix;
    v->format.FormatTag = BLACKWALL_WAVE_FORMAT_IEEE_FLOAT;
    v->format.Channels = static_cast<uint16_t>(input_channels);
    v->format.SampleRate = input_sample_rate;
    v->format.BitsPerSample = 32;
    v->playing = true;

    const uint64_t vh = State().next_handle++;
    State().voices[vh] = std::move(v);
    it->second->voice_handles.push_back(vh);
    *out_voice = vh;
    return kS_OK;
}

// ---- WAVE_FORMAT_EXTENSIBLE resolution ---------------------------------------

// WAVEFORMATEXTENSIBLE adds ValidBitsPerSample (2 bytes), ChannelMask (4) and
// the SubFormat GUID (16) behind CbSize, so its extra bytes are 22 at least.
constexpr uint16_t kExtensibleMinExtraBytes = 22;
// Speaker positions 0..17 are the defined channel-mask bits; bits above them
// are reserved or SPEAKER_ALL and are not a channel assignment.
constexpr uint32_t kChannelMaskDefinedBits = 0x0003FFFFu;
// The console voices carry at most 8 channels.
constexpr uint16_t kMaxExtensibleChannels = 8;

// A WAVEFORMATEXTENSIBLE sub-format GUID built from a wave-format tag: the
// tag in the low word of data1, zeros in the high word and data2, 0x0010 in
// data3 and the fixed tail 80-00-00-AA-00-38-9B-71.
bool SubFormatMatchesTag(const uint8_t guid[16], uint16_t tag) {
    static constexpr uint8_t kTail[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
                                          0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
    return guid[0] == static_cast<uint8_t>(tag & 0xFFu) &&
           guid[1] == static_cast<uint8_t>(tag >> 8) && guid[2] == 0 && guid[3] == 0 &&
           std::memcmp(guid + 4, kTail, sizeof(kTail)) == 0;
}

enum class FormatRead {
    kAccepted,     // descriptor read; out holds the normalised 12-byte form
    kMalformed,    // extensible fields contradict the format: E_INVALIDARG
    kUnresolvable, // extensible sub-format names no supported tag: E_NOTIMPL
};

// Reads a caller's format descriptor. A plain format is copied as it is and
// the caller decides whether its tag is supported. An extensible one is
// validated and resolved: its sub-format GUID must name PCM, IEEE float or
// XMA2, and the resolved tag is fed to the same per-tag voice and buffer path
// the non-extensible forms use. A sub-format with no resolvable tag keeps
// answering E_NOTIMPL, the same refusal an unknown plain tag already gets.
FormatRead ReadWaveFormat(const XAUDIO2_WAVE_FORMAT* format, XAUDIO2_WAVE_FORMAT& out) {
    if (format->FormatTag != BLACKWALL_WAVE_FORMAT_EXTENSIBLE) {
        out = *format;
        return FormatRead::kAccepted;
    }
    const auto* ext = reinterpret_cast<const XAUDIO2_WAVE_FORMAT_EXTENSIBLE*>(format);
    if (ext->CbSize < kExtensibleMinExtraBytes) return FormatRead::kMalformed;
    if (ext->Channels == 0 || ext->Channels > kMaxExtensibleChannels) return FormatRead::kMalformed;
    if (ext->SampleRate == 0) return FormatRead::kMalformed;
    if (ext->BitsPerSample == 0 || (ext->BitsPerSample % 8) != 0) return FormatRead::kMalformed;
    // Zero valid bits is the unspecified case and means the container width.
    if (ext->ValidBitsPerSample > ext->BitsPerSample) return FormatRead::kMalformed;
    if (ext->ChannelMask != 0) {
        if ((ext->ChannelMask & ~kChannelMaskDefinedBits) != 0) return FormatRead::kMalformed;
        if (std::popcount(ext->ChannelMask) != static_cast<int>(ext->Channels)) {
            return FormatRead::kMalformed;
        }
    }

    uint16_t resolved_tag = 0;
    if (SubFormatMatchesTag(ext->SubFormat, BLACKWALL_WAVE_FORMAT_PCM)) {
        resolved_tag = BLACKWALL_WAVE_FORMAT_PCM;
    } else if (SubFormatMatchesTag(ext->SubFormat, BLACKWALL_WAVE_FORMAT_IEEE_FLOAT)) {
        resolved_tag = BLACKWALL_WAVE_FORMAT_IEEE_FLOAT;
    } else if (SubFormatMatchesTag(ext->SubFormat, BLACKWALL_WAVE_FORMAT_XMA2)) {
        resolved_tag = BLACKWALL_WAVE_FORMAT_XMA2;
    } else {
        return FormatRead::kUnresolvable;
    }
    // An IEEE float sample is 32 bits wide. PCM keeps its container width:
    // the per-tag path plays 8, 16, 24 and 32-bit containers, and any other
    // PCM container width is refused at voice creation with E_NOTIMPL.
    if (resolved_tag == BLACKWALL_WAVE_FORMAT_IEEE_FLOAT && ext->BitsPerSample != 32) {
        return FormatRead::kMalformed;
    }

    out = XAUDIO2_WAVE_FORMAT{};
    out.FormatTag = resolved_tag;
    out.Channels = ext->Channels;
    out.SampleRate = ext->SampleRate;
    out.BitsPerSample = ext->BitsPerSample;
    out.BlockAlign = ext->BlockAlign;
    return FormatRead::kAccepted;
}

int32_t XAudio2CreateSourceVoice(
    uint64_t engine,
    const XAUDIO2_WAVE_FORMAT* format,
    uint32_t /*flags*/,
    float max_frequency_ratio,
    uint64_t* out_voice) {
    if (!format || !out_voice || format->Channels == 0 || format->SampleRate == 0) {
        return kE_INVALIDARG;
    }
    XAUDIO2_WAVE_FORMAT resolved{};
    const FormatRead read = ReadWaveFormat(format, resolved);
    if (read == FormatRead::kMalformed) return kE_INVALIDARG;
    if (read == FormatRead::kUnresolvable) return kE_NOTIMPL;
    if (resolved.FormatTag != BLACKWALL_WAVE_FORMAT_PCM &&
        resolved.FormatTag != BLACKWALL_WAVE_FORMAT_IEEE_FLOAT &&
        resolved.FormatTag != BLACKWALL_WAVE_FORMAT_XMA2) {
        return kE_NOTIMPL;
    }
    if (resolved.FormatTag == BLACKWALL_WAVE_FORMAT_PCM) {
        // A PCM container width the submit path does not convert is refused
        // here with E_NOTIMPL, so a created voice can always play its width.
        if (!IsSupportedPcmWidth(resolved.BitsPerSample)) return kE_NOTIMPL;
        const uint32_t tight_align =
            static_cast<uint32_t>(resolved.Channels) * (resolved.BitsPerSample / 8u);
        if (tight_align > 0xFFFFu) return kE_INVALIDARG;
        if (resolved.BlockAlign == 0) {
            resolved.BlockAlign = static_cast<uint16_t>(tight_align);
        } else if (resolved.BlockAlign < tight_align) {
            // A block align below one packed frame cannot hold its channels.
            return kE_INVALIDARG;
        }
    }

    std::lock_guard<std::mutex> lk(State().mu);
    auto it = State().engines.find(engine);
    if (it == State().engines.end()) return kE_HANDLE;

    auto v = std::make_shared<VoiceObject>();
    v->engine_handle = engine;
    v->kind = VoiceKind::kSource;
    v->format = resolved;
    v->max_frequency_ratio = max_frequency_ratio > 0.0f ? max_frequency_ratio : 2.0f;

    const uint64_t vh = State().next_handle++;
    State().voices[vh] = std::move(v);
    it->second->voice_handles.push_back(vh);
    *out_voice = vh;
    return kS_OK;
}

int32_t XAudio2DestroyVoice(uint64_t voice) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    const uint64_t eng_h = vit->second->engine_handle;
    auto eit = State().engines.find(eng_h);
    if (eit != State().engines.end()) {
        auto& vec = eit->second->voice_handles;
        vec.erase(std::remove(vec.begin(), vec.end(), voice), vec.end());
        if (eit->second->mastering_voice == voice) {
            eit->second->mastering_voice = 0;
        }
    }
    // Drop sends that pointed at this voice so a later render cannot route
    // into a handle that no longer exists.
    for (auto& entry : State().voices) {
        if (entry.first == voice) continue;
        auto& sends = entry.second->sends;
        if (sends.empty()) continue;
        sends.erase(std::remove_if(sends.begin(), sends.end(),
                                   [voice](const XAUDIO2_SEND_DESCRIPTOR& s) {
                                       return s.OutputVoice == voice;
                                   }),
                    sends.end());
    }
    State().voices.erase(vit);
    return kS_OK;
}

int32_t XAudio2VoiceStart(uint64_t voice, uint32_t /*flags*/) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    vit->second->playing = true;
    return kS_OK;
}

int32_t XAudio2VoiceStop(uint64_t voice, uint32_t /*flags*/) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    vit->second->playing = false;
    return kS_OK;
}

int32_t XAudio2VoiceSubmitSourceBuffer(uint64_t voice, const XAUDIO2_BUFFER* buffer) {
    if (!buffer || !buffer->AudioData || buffer->AudioBytes == 0) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    auto& v = *vit->second;
    if (v.kind != VoiceKind::kSource) return kE_INVALIDARG;

    QueuedAudioBuffer qbuf;
    qbuf.context = buffer->Context;
    qbuf.channels = v.format.Channels;

    if (v.format.FormatTag == BLACKWALL_WAVE_FORMAT_IEEE_FLOAT) {
        const uint32_t sample_count = buffer->AudioBytes / sizeof(float);
        qbuf.frame_count = sample_count / v.format.Channels;
        qbuf.samples.resize(qbuf.frame_count * v.format.Channels);
        std::memcpy(qbuf.samples.data(), buffer->AudioData, qbuf.samples.size() * sizeof(float));
    } else if (v.format.FormatTag == BLACKWALL_WAVE_FORMAT_PCM) {
        const int32_t hr = ConvertPcmBuffer(v.format, buffer, qbuf);
        if (hr < 0) return hr;
    } else if (v.format.FormatTag == BLACKWALL_WAVE_FORMAT_XMA2) {
        uint16_t decoded_ch = 0;
        int32_t hr = DecodeXma2Internal(
            buffer->AudioData,
            buffer->AudioBytes,
            qbuf.samples,
            qbuf.frame_count,
            decoded_ch,
            v.format.Channels,
            v.format.SampleRate);
        if (hr < 0) return hr;
        qbuf.channels = decoded_ch;
    } else {
        return kE_NOTIMPL;
    }

    if (qbuf.frame_count == 0) return kE_INVALIDARG;
    v.queue.push_back(std::move(qbuf));
    return kS_OK;
}

int32_t XAudio2VoiceFlushSourceBuffers(uint64_t voice) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    vit->second->queue.clear();
    return kS_OK;
}

int32_t XAudio2VoiceGetState(uint64_t voice, XAUDIO2_VOICE_STATE* out_state) {
    if (!out_state) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    const auto& v = *vit->second;
    out_state->BuffersQueued = static_cast<uint32_t>(v.queue.size());
    out_state->SamplesPlayed = v.samples_played;
    out_state->CurrentBufferContext = v.queue.empty() ? nullptr : v.queue.front().context;
    return kS_OK;
}

int32_t XAudio2VoiceSetVolume(uint64_t voice, float volume) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    vit->second->volume = volume;
    return kS_OK;
}

int32_t XAudio2VoiceGetVolume(uint64_t voice, float* out_volume) {
    if (!out_volume) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    *out_volume = vit->second->volume;
    return kS_OK;
}

int32_t XAudio2VoiceSetFrequencyRatio(uint64_t voice, float ratio) {
    if (ratio <= 0.0f) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    vit->second->frequency_ratio = std::min(ratio, vit->second->max_frequency_ratio);
    return kS_OK;
}

int32_t XAudio2VoiceGetFrequencyRatio(uint64_t voice, float* out_ratio) {
    if (!out_ratio) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    *out_ratio = vit->second->frequency_ratio;
    return kS_OK;
}

int32_t XAudio2VoiceSetOutputMatrix(
    uint64_t voice,
    uint32_t src_channels,
    uint32_t dst_channels,
    const float* level_matrix) {
    if (!level_matrix || src_channels == 0 || dst_channels == 0) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    vit->second->matrix_src_ch = src_channels;
    vit->second->matrix_dst_ch = dst_channels;
    vit->second->output_matrix.assign(level_matrix, level_matrix + src_channels * dst_channels);
    return kS_OK;
}

namespace {

// True when `target` is reachable from `from` by following send lists. Used to
// refuse a send list that would route a voice back into itself.
bool SendPathExists(uint64_t from, uint64_t target) {
    std::vector<uint64_t> pending;
    auto start = State().voices.find(from);
    if (start == State().voices.end()) return false;
    for (const auto& send : start->second->sends) {
        if (send.OutputVoice != 0) pending.push_back(send.OutputVoice);
    }
    std::vector<uint64_t> seen;
    while (!pending.empty()) {
        const uint64_t cur = pending.back();
        pending.pop_back();
        if (cur == target) return true;
        if (std::find(seen.begin(), seen.end(), cur) != seen.end()) continue;
        seen.push_back(cur);
        auto it = State().voices.find(cur);
        if (it == State().voices.end()) continue;
        for (const auto& send : it->second->sends) {
            if (send.OutputVoice != 0) pending.push_back(send.OutputVoice);
        }
    }
    return false;
}

size_t EffectParamBytes(uint32_t type) {
    switch (type) {
        case BLACKWALL_FX_VOLUME_METER: return sizeof(BLACKWALL_FX_VOLUME_METER_PARAMETERS);
        case BLACKWALL_FX_REVERB: return sizeof(BLACKWALL_FX_REVERB_PARAMETERS);
        case BLACKWALL_FX_EQUALIZER: return sizeof(BLACKWALL_FX_EQUALIZER_PARAMETERS);
        default: return 0;
    }
}

void DefaultEffectParams(EffectSlot& fx) {
    fx.params.assign(EffectParamBytes(fx.type), 0);
    if (fx.type == BLACKWALL_FX_REVERB) {
        BLACKWALL_FX_REVERB_PARAMETERS p{};
        p.WetDryMix = 30.0f;
        p.RoomSize = 50.0f;
        p.Damping = 0.5f;
        p.DecayTime = 0.5f;
        std::memcpy(fx.params.data(), &p, sizeof(p));
    } else if (fx.type == BLACKWALL_FX_EQUALIZER) {
        BLACKWALL_FX_EQUALIZER_PARAMETERS p{};
        p.BandCount = BLACKWALL_FX_EQ_BANDS;
        std::memcpy(fx.params.data(), &p, sizeof(p));
    }
}

}  // namespace

int32_t XAudio2VoiceSetOutputVoices(uint64_t voice, const XAUDIO2_VOICE_SENDS* sends) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    auto& v = *vit->second;

    // A null send list restores the default: straight to the mastering voice.
    if (!sends) {
        v.sends.clear();
        return kS_OK;
    }
    if (sends->SendCount != 0 && !sends->pSends) return kE_INVALIDARG;
    if (sends->SendCount > 32u) return kE_INVALIDARG;

    std::vector<XAUDIO2_SEND_DESCRIPTOR> next;
    next.reserve(sends->SendCount);
    for (uint32_t i = 0; i < sends->SendCount; ++i) {
        const uint64_t dest = sends->pSends[i].OutputVoice;
        if (dest == 0) {
            next.push_back({sends->pSends[i].Flags, 0});
            continue;
        }
        auto dit = State().voices.find(dest);
        if (dit == State().voices.end()) return kE_INVALIDARG;
        if (dit->second->engine_handle != v.engine_handle) return kE_INVALIDARG;
        // XAudio2 routes a source voice into a submix or the mastering voice,
        // and a submix into another submix or the mastering voice. Nothing is
        // routed into a source voice.
        if (dit->second->kind == VoiceKind::kSource) return kE_INVALIDARG;
        if (dest == voice) return kE_INVALIDARG;
        next.push_back({sends->pSends[i].Flags, dest});
    }

    const auto previous = v.sends;
    v.sends = std::move(next);
    if (SendPathExists(voice, voice)) {
        v.sends = previous;  // the new list would close a routing cycle
        return kE_INVALIDARG;
    }
    return kS_OK;
}

int32_t XAudio2VoiceGetOutputVoices(
    uint64_t voice,
    XAUDIO2_SEND_DESCRIPTOR* out_sends,
    uint32_t capacity,
    uint32_t* out_count) {
    if (!out_count) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    const auto& sends = vit->second->sends;
    *out_count = static_cast<uint32_t>(sends.size());
    if (sends.empty() || !out_sends) return kS_OK;
    if (capacity < sends.size()) return kE_INVALIDARG;
    for (size_t i = 0; i < sends.size(); ++i) out_sends[i] = sends[i];
    return kS_OK;
}

int32_t XAudio2VoiceSetEffectChain(uint64_t voice, const XAUDIO2_EFFECT_CHAIN* chain) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    auto& v = *vit->second;

    if (!chain || chain->EffectCount == 0) {
        v.effects.clear();
        return kS_OK;
    }
    if (!chain->pEffectDescriptors) return kE_INVALIDARG;
    if (chain->EffectCount > BLACKWALL_MAX_EFFECTS_PER_CHAIN) return kE_INVALIDARG;

    std::vector<EffectSlot> next;
    next.reserve(chain->EffectCount);
    for (uint32_t i = 0; i < chain->EffectCount; ++i) {
        const auto& desc = chain->pEffectDescriptors[i];
        if (EffectParamBytes(desc.EffectType) == 0) return kE_NOTIMPL;
        if (desc.OutputChannels != 0 && desc.OutputChannels != v.channels()) return kE_INVALIDARG;
        EffectSlot slot;
        slot.type = desc.EffectType;
        slot.enabled = desc.InitialState != 0;
        slot.output_channels = desc.OutputChannels;
        DefaultEffectParams(slot);
        next.push_back(std::move(slot));
    }
    v.effects = std::move(next);
    return kS_OK;
}

int32_t XAudio2VoiceGetEffectChain(
    uint64_t voice,
    XAUDIO2_EFFECT_DESCRIPTOR* out_effects,
    uint32_t capacity,
    uint32_t* out_count) {
    if (!out_count) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    const auto& effects = vit->second->effects;
    *out_count = static_cast<uint32_t>(effects.size());
    if (effects.empty() || !out_effects) return kS_OK;
    if (capacity < effects.size()) return kE_INVALIDARG;
    for (size_t i = 0; i < effects.size(); ++i) {
        out_effects[i].EffectType = effects[i].type;
        out_effects[i].InitialState = effects[i].enabled ? 1u : 0u;
        out_effects[i].OutputChannels = effects[i].output_channels;
    }
    return kS_OK;
}

int32_t XAudio2VoiceEnableEffect(uint64_t voice, uint32_t effect_index, uint32_t /*operation_set*/) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    auto& effects = vit->second->effects;
    if (effect_index >= effects.size()) return kE_INVALIDARG;
    effects[effect_index].enabled = true;
    return kS_OK;
}

int32_t XAudio2VoiceDisableEffect(uint64_t voice, uint32_t effect_index, uint32_t /*operation_set*/) {
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    auto& effects = vit->second->effects;
    if (effect_index >= effects.size()) return kE_INVALIDARG;
    effects[effect_index].enabled = false;
    return kS_OK;
}

int32_t XAudio2VoiceGetEffectState(uint64_t voice, uint32_t effect_index, int32_t* out_enabled) {
    if (!out_enabled) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    const auto& effects = vit->second->effects;
    if (effect_index >= effects.size()) return kE_INVALIDARG;
    *out_enabled = effects[effect_index].enabled ? 1 : 0;
    return kS_OK;
}

int32_t XAudio2VoiceSetEffectParameters(
    uint64_t voice,
    uint32_t effect_index,
    const void* params,
    uint32_t params_bytes,
    uint32_t /*operation_set*/) {
    if (!params) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    auto& effects = vit->second->effects;
    if (effect_index >= effects.size()) return kE_INVALIDARG;
    auto& fx = effects[effect_index];
    const size_t want = EffectParamBytes(fx.type);
    if (want == 0 || params_bytes != want) return kE_INVALIDARG;

    if (fx.type == BLACKWALL_FX_EQUALIZER) {
        BLACKWALL_FX_EQUALIZER_PARAMETERS p{};
        std::memcpy(&p, params, sizeof(p));
        if (p.BandCount == 0 || p.BandCount > BLACKWALL_FX_EQ_BANDS) return kE_INVALIDARG;
    }
    fx.params.assign(want, 0);
    std::memcpy(fx.params.data(), params, want);

    // A new reverb shape restarts the delay line at the new length.
    if (fx.type == BLACKWALL_FX_REVERB) {
        fx.delay.clear();
        fx.damp.clear();
        fx.delay_pos = 0;
    }
    return kS_OK;
}

int32_t XAudio2VoiceGetEffectParameters(
    uint64_t voice,
    uint32_t effect_index,
    void* params,
    uint32_t params_bytes) {
    if (!params) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    auto& effects = vit->second->effects;
    if (effect_index >= effects.size()) return kE_INVALIDARG;
    auto& fx = effects[effect_index];
    const size_t want = EffectParamBytes(fx.type);
    if (want == 0 || params_bytes != want) return kE_INVALIDARG;

    if (fx.type == BLACKWALL_FX_VOLUME_METER) {
        BLACKWALL_FX_VOLUME_METER_PARAMETERS p{};
        p.Peak = fx.meter_peak;
        p.Rms = fx.meter_frames == 0
                    ? 0.0f
                    : static_cast<float>(std::sqrt(fx.meter_sum_sq / static_cast<double>(fx.meter_frames)));
        std::memcpy(params, &p, sizeof(p));
        return kS_OK;
    }
    std::memcpy(params, fx.params.data(), want);
    return kS_OK;
}

int32_t XAudio2VoiceSetFilterParameters(
    uint64_t voice,
    const XAUDIO2_FILTER_PARAMETERS* params,
    uint32_t /*operation_set*/) {
    if (!params) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    auto& v = *vit->second;
    if (params->Type > BLACKWALL_FILTER_NOTCH) return kE_INVALIDARG;
    if (!(params->Frequency > 0.0f)) return kE_INVALIDARG;
    if (!(params->OneOverQ > 0.0f)) return kE_INVALIDARG;
    v.filter = *params;
    v.filter_enabled = true;
    v.filter_state.clear();
    return kS_OK;
}

int32_t XAudio2VoiceGetFilterParameters(uint64_t voice, XAUDIO2_FILTER_PARAMETERS* params) {
    if (!params) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    *params = vit->second->filter;
    return kS_OK;
}

int32_t XAudio2SourceVoiceSetSampleRate(uint64_t voice, uint32_t sample_rate) {
    if (sample_rate == 0) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto vit = State().voices.find(voice);
    if (vit == State().voices.end()) return kE_HANDLE;
    if (vit->second->kind != VoiceKind::kSource) return kE_INVALIDARG;
    vit->second->format.SampleRate = sample_rate;
    return kS_OK;
}

int32_t XAudio2RenderAudioFrames(
    uint64_t engine,
    uint32_t frame_count,
    float* out_interleaved_pcm,
    uint32_t out_sample_capacity) {
    if (!out_interleaved_pcm || frame_count == 0) return kE_INVALIDARG;
    std::lock_guard<std::mutex> lk(State().mu);
    auto eit = State().engines.find(engine);
    if (eit == State().engines.end()) return kE_HANDLE;
    auto& eng = *eit->second;

    const uint32_t dst_ch = eng.master_channels;
    const uint32_t sample_rate = eng.master_sample_rate;
    const uint32_t needed_samples = frame_count * dst_ch;
    if (out_sample_capacity < needed_samples) return kE_INVALIDARG;

    std::fill_n(out_interleaved_pcm, needed_samples, 0.0f);
    if (!eng.running) return kS_OK;

    // One interleaved bus per voice, at that voice's own channel count. A
    // source fills its bus from its queue; a submix accumulates its senders
    // into its bus and is then processed and forwarded. Every bus is created
    // up front so a later lookup can never rehash the map under a live
    // reference.
    std::unordered_map<uint64_t, std::vector<float>> bus;
    bus.reserve(eng.voice_handles.size() + 1u);
    for (uint64_t vh : eng.voice_handles) {
        auto vit = State().voices.find(vh);
        if (vit == State().voices.end()) continue;
        bus.emplace(vh, std::vector<float>(static_cast<size_t>(frame_count) * vit->second->channels(), 0.0f));
    }
    auto bus_for = [&](uint64_t handle, uint32_t channels) -> std::vector<float>& {
        auto it = bus.find(handle);
        if (it != bus.end()) return it->second;
        // A destination that is not one of this engine's voices still needs
        // somewhere to land; it is dropped by the send-list validation.
        return bus.emplace(handle, std::vector<float>(static_cast<size_t>(frame_count) * channels, 0.0f))
            .first->second;
    };

    std::vector<uint64_t> sources;
    std::vector<uint64_t> submixes;
    for (uint64_t vh : eng.voice_handles) {
        auto vit = State().voices.find(vh);
        if (vit == State().voices.end()) continue;
        if (vit->second->kind == VoiceKind::kSource) {
            sources.push_back(vh);
        } else if (vit->second->kind == VoiceKind::kSubmix) {
            submixes.push_back(vh);
        }
    }

    // Where a voice's output goes: its own send list, or the mastering voice.
    auto destinations_of = [&](const VoiceObject& v, std::vector<uint64_t>& out) {
        out.clear();
        if (v.sends.empty()) {
            out.push_back(eng.mastering_voice);
            return;
        }
        for (const auto& send : v.sends) {
            out.push_back(send.OutputVoice == 0 ? eng.mastering_voice : send.OutputVoice);
        }
    };
    std::vector<uint64_t> destinations;

    // Stage 1: pull each source voice's queued audio into its own bus.
    for (uint64_t vh : sources) {
        auto& v = *State().voices[vh];
        const uint32_t src_ch = v.channels();
        auto& buf = bus_for(vh, src_ch);
        if (!v.playing || v.queue.empty()) continue;

        const double step = (static_cast<double>(v.format.SampleRate) / static_cast<double>(sample_rate)) *
                            static_cast<double>(v.frequency_ratio);

        for (uint32_t f = 0; f < frame_count; ++f) {
            if (v.queue.empty()) break;
            auto& qb = v.queue.front();
            const uint32_t idx0 = static_cast<uint32_t>(qb.read_pos);
            const uint32_t idx1 = std::min(idx0 + 1u, qb.frame_count - 1u);
            const float frac = static_cast<float>(qb.read_pos - static_cast<double>(idx0));
            const uint32_t qch = qb.channels;

            for (uint32_t sc = 0; sc < src_ch; ++sc) {
                const uint32_t qc = (qch == 0) ? 0u : (sc % qch);
                const float s0 = qb.samples[static_cast<size_t>(idx0) * qch + qc];
                const float s1 = qb.samples[static_cast<size_t>(idx1) * qch + qc];
                buf[static_cast<size_t>(f) * src_ch + sc] = s0 + (s1 - s0) * frac;
            }

            qb.read_pos += step;
            v.playhead += step;
            v.samples_played = static_cast<uint64_t>(v.playhead);
            if (qb.read_pos >= static_cast<double>(qb.frame_count)) {
                v.queue.pop_front();
            }
        }

        // Voice processing order: filter, then volume, then the effect chain.
        ApplyVoiceFilter(v, buf.data(), frame_count, src_ch, sample_rate);
        for (auto& s : buf) s *= v.volume;
        ApplyEffectChain(v, buf.data(), frame_count, src_ch, sample_rate);
    }

    // Stage 2: forward each source voice to its destinations.
    auto forward = [&](VoiceObject& v, uint64_t self) {
        const uint32_t src_ch = v.channels();
        const auto& buf = bus_for(self, src_ch);
        destinations_of(v, destinations);
        for (uint64_t dest : destinations) {
            if (dest == eng.mastering_voice || dest == 0) {
                MixIntoWithMatrix(out_interleaved_pcm, dst_ch, buf.data(), src_ch, frame_count, v);
                continue;
            }
            auto dit = State().voices.find(dest);
            if (dit == State().voices.end()) continue;
            auto& dbuf = bus_for(dest, dit->second->channels());
            MixIntoWithMatrix(dbuf.data(), dit->second->channels(), buf.data(), src_ch, frame_count, v);
        }    };

    for (uint64_t vh : sources) {
        auto& v = *State().voices[vh];
        if (!v.playing) continue;
        forward(v, vh);
    }

    // Stage 3: submixes, in an order where every submix has already received
    // everything its senders produce. A routing cycle is refused when the send
    // list is set, so this always settles.
    std::vector<uint64_t> order;
    {
        std::unordered_map<uint64_t, uint32_t> pending;  // unprocessed senders per submix
        std::unordered_map<uint64_t, bool> emitted;
        for (uint64_t vh : submixes) {
            pending[vh] = 0;
            emitted[vh] = false;
        }
        for (uint64_t sb : submixes) {
            auto& v = *State().voices[sb];
            for (const auto& send : v.sends) {
                const uint64_t dest = send.OutputVoice;
                if (dest == sb) continue;
                if (pending.find(dest) != pending.end()) ++pending[dest];
            }
        }
        bool progressed = true;
        while (progressed) {
            progressed = false;
            for (uint64_t vh : submixes) {
                if (emitted[vh] || pending[vh] != 0) continue;
                order.push_back(vh);
                emitted[vh] = true;
                progressed = true;
                auto& v = *State().voices[vh];
                for (const auto& send : v.sends) {
                    const uint64_t dest = send.OutputVoice;
                    auto pit = pending.find(dest);
                    if (pit == pending.end() || emitted[dest]) continue;
                    if (pit->second > 0) --pit->second;
                }
            }
        }
        // Anything left is part of a cycle the send validation failed to catch;
        // it is still processed once so its state is not silently dropped.
        for (uint64_t vh : submixes) {
            if (!emitted[vh]) order.push_back(vh);
        }
    }

    for (uint64_t vh : order) {
        auto& v = *State().voices[vh];
        const uint32_t ch = v.channels();
        auto& buf = bus_for(vh, ch);
        if (v.playing) {
            ApplyVoiceFilter(v, buf.data(), frame_count, ch, sample_rate);
            for (auto& s : buf) s *= v.volume;
            ApplyEffectChain(v, buf.data(), frame_count, ch, sample_rate);
            forward(v, vh);
        }
        std::fill(buf.begin(), buf.end(), 0.0f);
    }

    // Stage 4: the mastering voice finishes the mix.
    if (eng.mastering_voice != 0) {
        auto mit = State().voices.find(eng.mastering_voice);
        if (mit != State().voices.end()) {
            auto& mv = *mit->second;
            ApplyVoiceFilter(mv, out_interleaved_pcm, frame_count, dst_ch, sample_rate);
            for (uint32_t i = 0; i < needed_samples; ++i) out_interleaved_pcm[i] *= mv.volume;
            ApplyEffectChain(mv, out_interleaved_pcm, frame_count, dst_ch, sample_rate);
        }
    }

    for (uint32_t i = 0; i < needed_samples; ++i) {
        out_interleaved_pcm[i] = std::clamp(out_interleaved_pcm[i], -1.0f, 1.0f);
    }
    eng.total_frames_mixed += frame_count;
    return kS_OK;
}

int32_t XAudio2WriteWavFile(
    const char* path,
    uint32_t sample_rate,
    uint16_t channels,
    const float* interleaved_pcm,
    uint32_t frame_count) {
    if (!path || !interleaved_pcm || sample_rate == 0 || channels == 0 || frame_count == 0) {
        return kE_INVALIDARG;
    }

    const uint32_t data_bytes = frame_count * channels * sizeof(int16_t);
    const uint32_t riff_size = 36u + data_bytes;
    const uint32_t byte_rate = sample_rate * channels * sizeof(int16_t);
    const uint16_t block_align = static_cast<uint16_t>(channels * sizeof(int16_t));
    const uint16_t bits_per_sample = 16;
    const uint16_t pcm_fmt = 1;
    const uint32_t fmt_chunk_size = 16;

    std::ofstream ofs(path, std::ios::binary);
    if (!ofs) return kE_FAIL;

    ofs.write("RIFF", 4);
    ofs.write(reinterpret_cast<const char*>(&riff_size), 4);
    ofs.write("WAVE", 4);
    ofs.write("fmt ", 4);
    ofs.write(reinterpret_cast<const char*>(&fmt_chunk_size), 4);
    ofs.write(reinterpret_cast<const char*>(&pcm_fmt), 2);
    ofs.write(reinterpret_cast<const char*>(&channels), 2);
    ofs.write(reinterpret_cast<const char*>(&sample_rate), 4);
    ofs.write(reinterpret_cast<const char*>(&byte_rate), 4);
    ofs.write(reinterpret_cast<const char*>(&block_align), 2);
    ofs.write(reinterpret_cast<const char*>(&bits_per_sample), 2);
    ofs.write("data", 4);
    ofs.write(reinterpret_cast<const char*>(&data_bytes), 4);

    const uint32_t total_samples = frame_count * channels;
    for (uint32_t i = 0; i < total_samples; ++i) {
        const float clamped = std::clamp(interleaved_pcm[i], -1.0f, 1.0f);
        const int16_t s16 = static_cast<int16_t>(std::lround(clamped * 32767.0f));
        ofs.write(reinterpret_cast<const char*>(&s16), sizeof(s16));
    }
    return ofs.good() ? kS_OK : kE_FAIL;
}

int32_t Xma2DecodePacket(
    const uint8_t* packet_data,
    uint32_t packet_bytes,
    float* out_interleaved_pcm,
    uint32_t out_sample_capacity,
    uint32_t* out_frames_decoded,
    uint16_t* out_channels) {
    if (!out_interleaved_pcm || !out_frames_decoded || !out_channels) return kE_INVALIDARG;
    std::vector<float> pcm;
    uint32_t frames = 0;
    uint16_t ch = 0;
    int32_t hr = DecodeXma2Internal(packet_data, packet_bytes, pcm, frames, ch);
    if (hr < 0) return hr;
    if (out_sample_capacity < pcm.size()) return kE_INVALIDARG;
    std::memcpy(out_interleaved_pcm, pcm.data(), pcm.size() * sizeof(float));
    *out_frames_decoded = frames;
    *out_channels = ch;
    return kS_OK;
}

int32_t XAudio2Create(void** ppXAudio2, uint32_t flags, uint32_t xaudio2_processor) {
    // Always guest-facing objects, never the host COM pointer.
    return BlackwallGuestXAudio2Create(ppXAudio2, flags, xaudio2_processor);
}

}  // extern "C"
