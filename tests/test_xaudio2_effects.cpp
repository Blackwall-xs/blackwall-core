// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// XAudio2 submix routing, effect chains, effect parameters, filter state and
// frequency-ratio coverage for the deterministic software mixer. Everything
// here runs headless and produces the same result on every machine.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <vector>

#include "blackwall/audio/xaudio2_abi.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_xaudio2_effects] FAILED: " #cond                \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                       \
    do {                                                                        \
        const auto _a = (a);                                                    \
        const auto _b = (b);                                                    \
        if (!(_a == _b)) {                                                      \
            std::cerr << "[test_xaudio2_effects] FAILED: " #a " == " #b         \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__ \
                      << "\n";                                                  \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

constexpr uint32_t kFrames = 256;
constexpr uint32_t kChannels = 2;
constexpr uint32_t kSampleRate = 48000;

XAUDIO2_WAVE_FORMAT MonoFloatFormat() {
    XAUDIO2_WAVE_FORMAT fmt{};
    fmt.FormatTag = BLACKWALL_WAVE_FORMAT_IEEE_FLOAT;
    fmt.Channels = 1;
    fmt.SampleRate = kSampleRate;
    fmt.BitsPerSample = 32;
    fmt.BlockAlign = 4;
    return fmt;
}

// Submits a constant-level mono buffer to a source voice and starts it.
void PlayConstant(uint64_t voice, float level) {
    std::vector<float> samples(kFrames, level);
    XAUDIO2_BUFFER buf{};
    buf.AudioBytes = static_cast<uint32_t>(samples.size() * sizeof(float));
    buf.AudioData = reinterpret_cast<const uint8_t*>(samples.data());
    XAudio2VoiceSubmitSourceBuffer(voice, &buf);
    XAudio2VoiceStart(voice, 0);
}

// Submits a mono sine wave to a source voice and starts it.
void PlaySine(uint64_t voice, float frequency, float amplitude) {
    std::vector<float> samples(kFrames);
    for (uint32_t i = 0; i < kFrames; ++i) {
        samples[i] = amplitude * std::sin(2.0f * 3.14159265f * frequency * static_cast<float>(i) /
                                          static_cast<float>(kSampleRate));
    }
    XAUDIO2_BUFFER buf{};
    buf.AudioBytes = static_cast<uint32_t>(samples.size() * sizeof(float));
    buf.AudioData = reinterpret_cast<const uint8_t*>(samples.data());
    XAudio2VoiceSubmitSourceBuffer(voice, &buf);
    XAudio2VoiceStart(voice, 0);
}

float SumAbs(const std::vector<float>& samples) {
    float total = 0.0f;
    for (float s : samples) total += std::fabs(s);
    return total;
}

struct Rig {
    uint64_t engine = 0;
    uint64_t master = 0;
};

Rig MakeRig(uint32_t master_channels = kChannels) {
    Rig rig;
    if (XAudio2CreateEngine(0, &rig.engine) != 0) return rig;
    XAudio2CreateMasteringVoice(rig.engine, master_channels, kSampleRate, &rig.master);
    return rig;
}

}  // namespace

int main() {
    // 1. Submix routing: a source feeding a submix, and a submix feeding a
    //    second submix, with the graph readable back through the API.
    {
        Rig rig = MakeRig();
        SX_CHECK(rig.engine != 0 && rig.master != 0);

        uint64_t submix_a = 0;
        uint64_t submix_b = 0;
        SX_CHECK_EQ(XAudio2CreateSubmixVoice(rig.engine, kChannels, kSampleRate, 0, &submix_a), 0);
        SX_CHECK_EQ(XAudio2CreateSubmixVoice(rig.engine, kChannels, kSampleRate, 0, &submix_b), 0);

        const XAUDIO2_WAVE_FORMAT fmt = MonoFloatFormat();
        uint64_t src_a = 0;
        uint64_t src_b = 0;
        SX_CHECK_EQ(XAudio2CreateSourceVoice(rig.engine, &fmt, 0, 2.0f, &src_a), 0);
        SX_CHECK_EQ(XAudio2CreateSourceVoice(rig.engine, &fmt, 0, 2.0f, &src_b), 0);

        // Send lists: src_a and src_b feed their own submix, and submix_b feeds
        // submix_a, which keeps the default route into the mastering voice.
        const XAUDIO2_SEND_DESCRIPTOR to_a[1] = {{0u, submix_a}};
        const XAUDIO2_VOICE_SENDS sends_a{1u, to_a};
        const XAUDIO2_SEND_DESCRIPTOR to_b[1] = {{0u, submix_b}};
        const XAUDIO2_VOICE_SENDS sends_b{1u, to_b};
        const XAUDIO2_SEND_DESCRIPTOR to_nested[1] = {{0u, submix_a}};
        const XAUDIO2_VOICE_SENDS sends_nested{1u, to_nested};

        SX_CHECK_EQ(XAudio2VoiceSetOutputVoices(src_a, &sends_a), 0);
        SX_CHECK_EQ(XAudio2VoiceSetOutputVoices(src_b, &sends_b), 0);
        SX_CHECK_EQ(XAudio2VoiceSetOutputVoices(submix_b, &sends_nested), 0);

        // Read the routing back.
        XAUDIO2_SEND_DESCRIPTOR got[4]{};
        uint32_t got_count = 0;
        SX_CHECK_EQ(XAudio2VoiceGetOutputVoices(src_a, got, 4, &got_count), 0);
        SX_CHECK_EQ(got_count, 1u);
        SX_CHECK_EQ(got[0].OutputVoice, submix_a);
        SX_CHECK_EQ(XAudio2VoiceGetOutputVoices(submix_b, got, 4, &got_count), 0);
        SX_CHECK_EQ(got_count, 1u);
        SX_CHECK_EQ(got[0].OutputVoice, submix_a);
        // A voice that was never routed reports no explicit send list, which is
        // the documented "send to the only output voice" default.
        SX_CHECK_EQ(XAudio2VoiceGetOutputVoices(submix_a, got, 4, &got_count), 0);
        SX_CHECK_EQ(got_count, 0u);

        PlayConstant(src_a, 0.25f);
        PlayConstant(src_b, 0.25f);

        std::vector<float> mixed(kFrames * kChannels, 0.0f);
        SX_CHECK_EQ(XAudio2RenderAudioFrames(rig.engine, kFrames, mixed.data(),
                                            static_cast<uint32_t>(mixed.size())),
                    0);
        // Both chains reach the master: 0.25 + 0.25 = 0.5 per channel.
        SX_CHECK(SumAbs(mixed) > kFrames * 2u * 0.4f);
        SX_CHECK(mixed[0] > 0.45f && mixed[0] < 0.55f);

        // 2. Submix gain applies to everything routed through it.
        SX_CHECK_EQ(XAudio2VoiceSetVolume(submix_b, 0.0f), 0);
        PlayConstant(src_a, 0.25f);
        PlayConstant(src_b, 0.25f);
        std::vector<float> gated(kFrames * kChannels, 0.0f);
        SX_CHECK_EQ(XAudio2RenderAudioFrames(rig.engine, kFrames, gated.data(),
                                            static_cast<uint32_t>(gated.size())),
                    0);
        SX_CHECK(gated[0] > 0.2f && gated[0] < 0.3f);
        SX_CHECK_EQ(XAudio2VoiceSetVolume(submix_b, 1.0f), 0);

        // 3. Routing a voice back into itself, or into a source voice, is
        //    refused rather than deferred to render time.
        const XAUDIO2_SEND_DESCRIPTOR bad_self[1] = {{0u, submix_a}};
        const XAUDIO2_VOICE_SENDS bad_self_sends{1u, bad_self};
        SX_CHECK(XAudio2VoiceSetOutputVoices(submix_a, &bad_self_sends) < 0);
        const XAUDIO2_SEND_DESCRIPTOR bad_source[1] = {{0u, src_a}};
        const XAUDIO2_VOICE_SENDS bad_source_sends{1u, bad_source};
        SX_CHECK(XAudio2VoiceSetOutputVoices(submix_a, &bad_source_sends) < 0);
        const XAUDIO2_SEND_DESCRIPTOR bad_handle[1] = {{0u, 0xDEADBEEFull}};
        const XAUDIO2_VOICE_SENDS bad_handle_sends{1u, bad_handle};
        SX_CHECK(XAudio2VoiceSetOutputVoices(submix_a, &bad_handle_sends) < 0);
        // submix_b already feeds submix_a, so the reverse would close a cycle.
        const XAUDIO2_SEND_DESCRIPTOR to_b_cycle[1] = {{0u, submix_b}};
        const XAUDIO2_VOICE_SENDS to_b_cycle_sends{1u, to_b_cycle};
        SX_CHECK(XAudio2VoiceSetOutputVoices(submix_a, &to_b_cycle_sends) < 0);
        // The failed attempt left the previous routing in place.
        SX_CHECK_EQ(XAudio2VoiceGetOutputVoices(submix_a, got, 4, &got_count), 0);
        SX_CHECK_EQ(got_count, 0u);

        // A null send list restores the mastering-voice default.
        SX_CHECK_EQ(XAudio2VoiceSetOutputVoices(src_a, nullptr), 0);
        SX_CHECK_EQ(XAudio2VoiceGetOutputVoices(src_a, got, 4, &got_count), 0);
        SX_CHECK_EQ(got_count, 0u);

        SX_CHECK_EQ(XAudio2DestroyVoice(src_a), 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(src_b), 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(submix_a), 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(submix_b), 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(rig.master), 0);
        SX_CHECK_EQ(XAudio2DestroyEngine(rig.engine), 0);
    }

    // 4. Effect chain descriptors, enable/disable state and parameter
    //    round-trips, including a volume meter that reports the real level.
    {
        Rig rig = MakeRig();
        SX_CHECK(rig.engine != 0 && rig.master != 0);

        uint64_t submix = 0;
        SX_CHECK_EQ(XAudio2CreateSubmixVoice(rig.engine, kChannels, kSampleRate, 0, &submix), 0);

        XAUDIO2_EFFECT_DESCRIPTOR descriptors[3]{};
        descriptors[0].EffectType = BLACKWALL_FX_VOLUME_METER;
        descriptors[0].InitialState = 1;
        descriptors[0].OutputChannels = kChannels;
        descriptors[1].EffectType = BLACKWALL_FX_REVERB;
        descriptors[1].InitialState = 0;
        descriptors[1].OutputChannels = kChannels;
        descriptors[2].EffectType = BLACKWALL_FX_EQUALIZER;
        descriptors[2].InitialState = 0;
        descriptors[2].OutputChannels = kChannels;
        const XAUDIO2_EFFECT_CHAIN chain{3u, descriptors};
        SX_CHECK_EQ(XAudio2VoiceSetEffectChain(submix, &chain), 0);

        XAUDIO2_EFFECT_DESCRIPTOR readback[4]{};
        uint32_t effect_count = 0;
        SX_CHECK_EQ(XAudio2VoiceGetEffectChain(submix, readback, 4, &effect_count), 0);
        SX_CHECK_EQ(effect_count, 3u);
        SX_CHECK_EQ(readback[0].EffectType, BLACKWALL_FX_VOLUME_METER);
        SX_CHECK_EQ(readback[0].InitialState, 1u);
        SX_CHECK_EQ(readback[1].EffectType, BLACKWALL_FX_REVERB);
        SX_CHECK_EQ(readback[1].InitialState, 0u);
        SX_CHECK_EQ(readback[2].EffectType, BLACKWALL_FX_EQUALIZER);

        int32_t enabled = -1;
        SX_CHECK_EQ(XAudio2VoiceGetEffectState(submix, 0, &enabled), 0);
        SX_CHECK_EQ(enabled, 1);
        SX_CHECK_EQ(XAudio2VoiceGetEffectState(submix, 1, &enabled), 0);
        SX_CHECK_EQ(enabled, 0);
        SX_CHECK_EQ(XAudio2VoiceEnableEffect(submix, 1, 0), 0);
        SX_CHECK_EQ(XAudio2VoiceGetEffectState(submix, 1, &enabled), 0);
        SX_CHECK_EQ(enabled, 1);
        SX_CHECK_EQ(XAudio2VoiceDisableEffect(submix, 1, 0), 0);
        SX_CHECK_EQ(XAudio2VoiceGetEffectState(submix, 1, &enabled), 0);
        SX_CHECK_EQ(enabled, 0);
        SX_CHECK(XAudio2VoiceEnableEffect(submix, 9, 0) < 0);

        // An effect type the shim cannot run is refused instead of being
        // silently accepted and never applied.
        XAUDIO2_EFFECT_DESCRIPTOR unknown[1]{};
        unknown[0].EffectType = 0x7FFFFFFFu;
        const XAUDIO2_EFFECT_CHAIN unknown_chain{1u, unknown};
        SX_CHECK(XAudio2VoiceSetEffectChain(submix, &unknown_chain) < 0);

        // Parameter round-trip for the equalizer.
        BLACKWALL_FX_EQUALIZER_PARAMETERS eq{};
        eq.BandCount = BLACKWALL_FX_EQ_BANDS;
        eq.BandGainDb[0] = 6.0f;
        eq.BandGainDb[1] = -3.0f;
        eq.BandGainDb[2] = 1.5f;
        SX_CHECK_EQ(XAudio2VoiceSetEffectParameters(submix, 2, &eq, sizeof(eq), 0), 0);
        BLACKWALL_FX_EQUALIZER_PARAMETERS eq_read{};
        SX_CHECK_EQ(XAudio2VoiceGetEffectParameters(submix, 2, &eq_read, sizeof(eq_read)), 0);
        SX_CHECK(std::fabs(eq_read.BandGainDb[0] - 6.0f) < 1e-5f);
        SX_CHECK(std::fabs(eq_read.BandGainDb[1] + 3.0f) < 1e-5f);
        SX_CHECK_EQ(eq_read.BandCount, BLACKWALL_FX_EQ_BANDS);
        // A parameter blob of the wrong size is rejected.
        SX_CHECK(XAudio2VoiceSetEffectParameters(submix, 2, &eq, sizeof(eq) - 1u, 0) < 0);

        const XAUDIO2_WAVE_FORMAT fmt = MonoFloatFormat();
        uint64_t source = 0;
        SX_CHECK_EQ(XAudio2CreateSourceVoice(rig.engine, &fmt, 0, 2.0f, &source), 0);
        const XAUDIO2_SEND_DESCRIPTOR to_submix[1] = {{0u, submix}};
        const XAUDIO2_VOICE_SENDS sends{1u, to_submix};
        SX_CHECK_EQ(XAudio2VoiceSetOutputVoices(source, &sends), 0);
        PlayConstant(source, 0.5f);

        std::vector<float> mixed(kFrames * kChannels, 0.0f);
        SX_CHECK_EQ(XAudio2RenderAudioFrames(rig.engine, kFrames, mixed.data(),
                                            static_cast<uint32_t>(mixed.size())),
                    0);
        SX_CHECK(SumAbs(mixed) > 0.0f);

        // The volume meter observed the submix input, so it reports a real
        // level rather than the zeros it was created with.
        BLACKWALL_FX_VOLUME_METER_PARAMETERS meter{};
        SX_CHECK_EQ(XAudio2VoiceGetEffectParameters(submix, 0, &meter, sizeof(meter)), 0);
        SX_CHECK(meter.Peak > 0.4f && meter.Peak <= 0.51f);
        SX_CHECK(meter.Rms > 0.4f && meter.Rms <= meter.Peak);

        SX_CHECK_EQ(XAudio2DestroyVoice(source), 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(submix), 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(rig.master), 0);
        SX_CHECK_EQ(XAudio2DestroyEngine(rig.engine), 0);
    }

    // 5. An enabled equalizer changes the signal, and disabling it restores
    //    the unfolded one.
    {
        float plain_energy = 0.0f;
        float boosted_energy = 0.0f;
        float restored_energy = 0.0f;

        for (int mode = 0; mode < 3; ++mode) {
            Rig rig = MakeRig();
            SX_CHECK(rig.engine != 0);
            const XAUDIO2_WAVE_FORMAT fmt = MonoFloatFormat();
            uint64_t source = 0;
            SX_CHECK_EQ(XAudio2CreateSourceVoice(rig.engine, &fmt, 0, 2.0f, &source), 0);

            if (mode != 0) {
                XAUDIO2_EFFECT_DESCRIPTOR descriptor{};
                descriptor.EffectType = BLACKWALL_FX_EQUALIZER;
                descriptor.InitialState = 1;
                const XAUDIO2_EFFECT_CHAIN chain{1u, &descriptor};
                SX_CHECK_EQ(XAudio2VoiceSetEffectChain(rig.master, &chain), 0);
                BLACKWALL_FX_EQUALIZER_PARAMETERS eq{};
                eq.BandCount = BLACKWALL_FX_EQ_BANDS;
                eq.BandGainDb[0] = 12.0f;
                eq.BandGainDb[1] = 12.0f;
                eq.BandGainDb[2] = 12.0f;
                SX_CHECK_EQ(XAudio2VoiceSetEffectParameters(rig.master, 0, &eq, sizeof(eq), 0), 0);
                if (mode == 2) SX_CHECK_EQ(XAudio2VoiceDisableEffect(rig.master, 0, 0), 0);
            }

            PlayConstant(source, 0.1f);
            std::vector<float> mixed(kFrames * kChannels, 0.0f);
            SX_CHECK_EQ(XAudio2RenderAudioFrames(rig.engine, kFrames, mixed.data(),
                                                static_cast<uint32_t>(mixed.size())),
                        0);
            const float energy = SumAbs(mixed);
            if (mode == 0) plain_energy = energy;
            if (mode == 1) boosted_energy = energy;
            if (mode == 2) restored_energy = energy;

            SX_CHECK_EQ(XAudio2DestroyVoice(source), 0);
            SX_CHECK_EQ(XAudio2DestroyVoice(rig.master), 0);
            SX_CHECK_EQ(XAudio2DestroyEngine(rig.engine), 0);
        }

        SX_CHECK(plain_energy > 0.0f);
        SX_CHECK(boosted_energy > plain_energy * 2.0f);
        SX_CHECK(std::fabs(restored_energy - plain_energy) < plain_energy * 0.05f);
    }

    // 6. Voice filter state: a low-pass at 100 Hz removes a 440 Hz tone, and
    //    the parameters read back unchanged.
    {
        float unfiltered = 0.0f;
        float filtered = 0.0f;

        for (int mode = 0; mode < 2; ++mode) {
            Rig rig = MakeRig();
            SX_CHECK(rig.engine != 0);
            const XAUDIO2_WAVE_FORMAT fmt = MonoFloatFormat();
            uint64_t source = 0;
            SX_CHECK_EQ(XAudio2CreateSourceVoice(rig.engine, &fmt, 0, 2.0f, &source), 0);

            if (mode == 1) {
                XAUDIO2_FILTER_PARAMETERS filter{};
                filter.Type = BLACKWALL_FILTER_LOWPASS;
                filter.Frequency = 100.0f;
                filter.OneOverQ = 1.0f;
                SX_CHECK_EQ(XAudio2VoiceSetFilterParameters(source, &filter, 0), 0);
                XAUDIO2_FILTER_PARAMETERS readback{};
                SX_CHECK_EQ(XAudio2VoiceGetFilterParameters(source, &readback), 0);
                SX_CHECK_EQ(readback.Type, BLACKWALL_FILTER_LOWPASS);
                SX_CHECK(std::fabs(readback.Frequency - 100.0f) < 1e-5f);
                SX_CHECK(std::fabs(readback.OneOverQ - 1.0f) < 1e-5f);
            }

            PlaySine(source, 440.0f, 0.8f);
            std::vector<float> mixed(kFrames * kChannels, 0.0f);
            SX_CHECK_EQ(XAudio2RenderAudioFrames(rig.engine, kFrames, mixed.data(),
                                                static_cast<uint32_t>(mixed.size())),
                        0);
            const float energy = SumAbs(mixed);
            if (mode == 0) unfiltered = energy;
            if (mode == 1) filtered = energy;

            SX_CHECK_EQ(XAudio2DestroyVoice(source), 0);
            SX_CHECK_EQ(XAudio2DestroyVoice(rig.master), 0);
            SX_CHECK_EQ(XAudio2DestroyEngine(rig.engine), 0);
        }

        SX_CHECK(unfiltered > 0.0f);
        SX_CHECK(filtered < unfiltered * 0.5f);
    }

    // 7. Frequency ratio is clamped to the voice's declared maximum, and a
    //    non-positive ratio is refused.
    {
        Rig rig = MakeRig();
        SX_CHECK(rig.engine != 0);
        const XAUDIO2_WAVE_FORMAT fmt = MonoFloatFormat();
        uint64_t source = 0;
        SX_CHECK_EQ(XAudio2CreateSourceVoice(rig.engine, &fmt, 0, 2.0f, &source), 0);

        SX_CHECK_EQ(XAudio2VoiceSetFrequencyRatio(source, 8.0f), 0);
        float ratio = 0.0f;
        SX_CHECK_EQ(XAudio2VoiceGetFrequencyRatio(source, &ratio), 0);
        SX_CHECK(std::fabs(ratio - 2.0f) < 1e-5f);
        SX_CHECK_EQ(XAudio2VoiceSetFrequencyRatio(source, 0.5f), 0);
        SX_CHECK_EQ(XAudio2VoiceGetFrequencyRatio(source, &ratio), 0);
        SX_CHECK(std::fabs(ratio - 0.5f) < 1e-5f);
        SX_CHECK(XAudio2VoiceSetFrequencyRatio(source, 0.0f) < 0);

        SX_CHECK_EQ(XAudio2DestroyVoice(source), 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(rig.master), 0);
        SX_CHECK_EQ(XAudio2DestroyEngine(rig.engine), 0);
    }

    // 8. The mastering voice volume scales the finished mix.
    {
        float full = 0.0f;
        float half = 0.0f;
        for (int mode = 0; mode < 2; ++mode) {
            Rig rig = MakeRig();
            SX_CHECK(rig.engine != 0);
            const XAUDIO2_WAVE_FORMAT fmt = MonoFloatFormat();
            uint64_t source = 0;
            SX_CHECK_EQ(XAudio2CreateSourceVoice(rig.engine, &fmt, 0, 2.0f, &source), 0);
            if (mode == 1) SX_CHECK_EQ(XAudio2VoiceSetVolume(rig.master, 0.5f), 0);
            PlayConstant(source, 0.4f);
            std::vector<float> mixed(kFrames * kChannels, 0.0f);
            SX_CHECK_EQ(XAudio2RenderAudioFrames(rig.engine, kFrames, mixed.data(),
                                                static_cast<uint32_t>(mixed.size())),
                        0);
            const float energy = SumAbs(mixed);
            if (mode == 0) full = energy;
            if (mode == 1) half = energy;
            SX_CHECK_EQ(XAudio2DestroyVoice(source), 0);
            SX_CHECK_EQ(XAudio2DestroyVoice(rig.master), 0);
            SX_CHECK_EQ(XAudio2DestroyEngine(rig.engine), 0);
        }
        SX_CHECK(full > 0.0f);
        SX_CHECK(std::fabs(half - full * 0.5f) < full * 0.02f);
    }

    // 9. A source voice whose format rate is changed consumes samples at the
    //    new rate on the next render.
    {
        Rig rig = MakeRig();
        SX_CHECK(rig.engine != 0);
        XAUDIO2_WAVE_FORMAT fmt = MonoFloatFormat();
        fmt.SampleRate = 24000;
        uint64_t source = 0;
        SX_CHECK_EQ(XAudio2CreateSourceVoice(rig.engine, &fmt, 0, 2.0f, &source), 0);

        PlayConstant(source, 0.1f);
        std::vector<float> mixed(kFrames * kChannels, 0.0f);
        SX_CHECK_EQ(XAudio2RenderAudioFrames(rig.engine, kFrames, mixed.data(),
                                            static_cast<uint32_t>(mixed.size())),
                    0);
        XAUDIO2_VOICE_STATE state{};
        SX_CHECK_EQ(XAudio2VoiceGetState(source, &state), 0);
        // Half rate consumes about half as many source samples as mix frames.
        SX_CHECK(state.SamplesPlayed > kFrames / 2u - 4u && state.SamplesPlayed < kFrames / 2u + 4u);

        SX_CHECK_EQ(XAudio2SourceVoiceSetSampleRate(source, kSampleRate), 0);
        PlayConstant(source, 0.1f);
        SX_CHECK_EQ(XAudio2RenderAudioFrames(rig.engine, kFrames, mixed.data(),
                                            static_cast<uint32_t>(mixed.size())),
                    0);
        SX_CHECK_EQ(XAudio2VoiceGetState(source, &state), 0);
        SX_CHECK(state.SamplesPlayed > kFrames + kFrames / 2u - 8u);

        SX_CHECK_EQ(XAudio2DestroyVoice(source), 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(rig.master), 0);
        SX_CHECK_EQ(XAudio2DestroyEngine(rig.engine), 0);
    }

    std::cout << "[test_xaudio2_effects] Submix routing, effect chains, filters and ratio checks passed.\n";
    return 0;
}
