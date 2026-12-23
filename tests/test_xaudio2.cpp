// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <vector>

#include "blackwall/audio/xaudio2_abi.h"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

constexpr int32_t kE_INVALIDARG = static_cast<int32_t>(0x80070057u);
constexpr int32_t kE_NOTIMPL = static_cast<int32_t>(0x80004001u);

// Packs one PCM sample in its wire form: 8-bit unsigned with a 128 midpoint,
// 16, 24 and 32-bit signed little-endian two's complement.
void AppendPcmSample(std::vector<uint8_t>& out, int bits, int32_t value) {
    if (bits == 8) {
        out.push_back(static_cast<uint8_t>(value));
    } else if (bits == 16) {
        const int16_t s = static_cast<int16_t>(value);
        uint8_t b[2];
        std::memcpy(b, &s, sizeof(s));
        out.insert(out.end(), b, b + sizeof(s));
    } else if (bits == 24) {
        const uint32_t u = static_cast<uint32_t>(value) & 0xFFFFFFu;
        out.push_back(static_cast<uint8_t>(u & 0xFFu));
        out.push_back(static_cast<uint8_t>((u >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>((u >> 16) & 0xFFu));
    } else {
        uint8_t b[4];
        std::memcpy(b, &value, sizeof(value));
        out.insert(out.end(), b, b + sizeof(value));
    }
}

float ExpectedPcmFloat(int bits, int32_t value) {
    if (bits == 8) return static_cast<float>(value - 128) / 128.0f;
    if (bits == 16) return static_cast<float>(static_cast<int16_t>(value)) / 32768.0f;
    if (bits == 24) return static_cast<float>(value) / 8388608.0f;
    return static_cast<float>(value) / 2147483648.0f;
}

struct PcmCase {
    int bits;
    std::vector<int32_t> values;  // interleaved stereo, one pair per frame
    uint16_t block_align;         // 0 means tightly packed frames
};

}  // namespace

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_xaudio2] FAILED: " #cond                        \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                       \
    do {                                                                        \
        const auto _a = (a);                                                    \
        const auto _b = (b);                                                    \
        if (!(_a == _b)) {                                                      \
            std::cerr << "[test_xaudio2] FAILED: " #a " == " #b                 \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__ \
                      << "\n";                                                  \
            return 1;                                                           \
        }                                                                       \
    } while (0)

// Issue #768: the silent XAudio2 output fallback is exported as a process-wide
// flag and counter. The device-free hook makes the host mastering-voice create
// report a device failure, so the real fallback branch runs with no device.
int RunSilentFallbackStats() {
    XAUDIO2_SILENT_OUTPUT_STATS before{};
    SX_CHECK_EQ(BlackwallXAudio2SilentOutputStats(&before), 0);
    SX_CHECK_EQ(BlackwallXAudio2SilentOutputStats(nullptr), kE_INVALIDARG);
#if defined(_WIN32)
    _putenv_s("BLACKWALL_XAUDIO2_TEST_FORCE_FALLBACK", "1");
    void* guest_engine = nullptr;
    SX_CHECK_EQ(XAudio2Create(&guest_engine, 0, 0), 0);
    SX_CHECK(guest_engine != nullptr);
    void** vtable = *reinterpret_cast<void***>(guest_engine);
    using CreateMasteringFn = int32_t (WINAPI*)(void*, void**, uint32_t, uint32_t, uint32_t,
                                                const wchar_t*, const void*, uint32_t);
    using ReleaseFn = uint32_t (WINAPI*)(void*);
    void* mastering = nullptr;
    SX_CHECK_EQ(reinterpret_cast<CreateMasteringFn>(vtable[7])(guest_engine, &mastering, 2u, 48000u,
                                                              0u, nullptr, nullptr, 6u),
                0);
    SX_CHECK(mastering != nullptr);
    XAUDIO2_SILENT_OUTPUT_STATS after{};
    SX_CHECK_EQ(BlackwallXAudio2SilentOutputStats(&after), 0);
    SX_CHECK_EQ(after.SilentFallback, 1u);
    SX_CHECK_EQ(after.SilentFallbacks, before.SilentFallbacks + 1u);
    SX_CHECK_EQ(after.Reserved, 0u);
    reinterpret_cast<ReleaseFn>(vtable[2])(guest_engine);
    _putenv_s("BLACKWALL_XAUDIO2_TEST_FORCE_FALLBACK", "0");
#else
    SX_CHECK_EQ(before.SilentFallback, 0u);
    SX_CHECK_EQ(before.SilentFallbacks, 0u);
#endif
    return 0;
}

int main() {
    uint64_t engine = 0;
    SX_CHECK_EQ(XAudio2CreateEngine(0, &engine), 0);
    SX_CHECK(engine != 0);

    uint64_t master = 0;
    SX_CHECK_EQ(XAudio2CreateMasteringVoice(engine, 2, 48000, &master), 0);

    uint64_t submix = 0;
    SX_CHECK_EQ(XAudio2CreateSubmixVoice(engine, 2, 48000, 0, &submix), 0);

    // 1. Float32 mono sine wave panned hard-left via output matrix
    XAUDIO2_WAVE_FORMAT fmt_f32{};
    fmt_f32.FormatTag = BLACKWALL_WAVE_FORMAT_IEEE_FLOAT;
    fmt_f32.Channels = 1;
    fmt_f32.SampleRate = 48000;
    fmt_f32.BitsPerSample = 32;
    fmt_f32.BlockAlign = 4;

    uint64_t src_sine = 0;
    SX_CHECK_EQ(XAudio2CreateSourceVoice(engine, &fmt_f32, 0, 2.0f, &src_sine), 0);
    SX_CHECK_EQ(XAudio2VoiceSetVolume(src_sine, 0.5f), 0);
    float vol = 0.0f;
    SX_CHECK_EQ(XAudio2VoiceGetVolume(src_sine, &vol), 0);
    SX_CHECK(std::fabs(vol - 0.5f) < 1e-5f);

    // 1x2 matrix: left=1.0, right=0.0
    const float pan_left[2] = {1.0f, 0.0f};
    SX_CHECK_EQ(XAudio2VoiceSetOutputMatrix(src_sine, 1, 2, pan_left), 0);

    constexpr uint32_t kFrames = 480;
    std::vector<float> sine(kFrames);
    for (uint32_t i = 0; i < kFrames; ++i) {
        sine[i] = std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f);
    }

    XAUDIO2_BUFFER buf1{};
    buf1.AudioBytes = static_cast<uint32_t>(sine.size() * sizeof(float));
    buf1.AudioData = reinterpret_cast<const uint8_t*>(sine.data());
    SX_CHECK_EQ(XAudio2VoiceSubmitSourceBuffer(src_sine, &buf1), 0);
    SX_CHECK_EQ(XAudio2VoiceStart(src_sine, 0), 0);

    // 2. XMA2 synthetic packet decoded directly through XAudio2 source voice (panned right)
    XMA2_PACKET_HEADER xma_hdr{};
    xma_hdr.Magic = 0x32414D58u;
    xma_hdr.Channels = 1;
    xma_hdr.SampleRateDiv100 = 480;
    xma_hdr.SampleCount = kFrames;
    xma_hdr.InitialSample = 0;
    xma_hdr.StepSize = 128;

    std::vector<uint8_t> xma_pkt(sizeof(xma_hdr) + kFrames);
    std::memcpy(xma_pkt.data(), &xma_hdr, sizeof(xma_hdr));
    for (uint32_t i = 0; i < kFrames; ++i) {
        int8_t delta = (i % 16 < 8) ? 4 : -4;
        xma_pkt[sizeof(xma_hdr) + i] = static_cast<uint8_t>(delta);
    }

    // Verify standalone Xma2DecodePacket
    std::vector<float> decoded_xma(kFrames);
    uint32_t decoded_frames = 0;
    uint16_t decoded_ch = 0;
    SX_CHECK_EQ(
        Xma2DecodePacket(
            xma_pkt.data(),
            static_cast<uint32_t>(xma_pkt.size()),
            decoded_xma.data(),
            kFrames,
            &decoded_frames,
            &decoded_ch),
        0);
    SX_CHECK_EQ(decoded_frames, kFrames);
    SX_CHECK_EQ(decoded_ch, 1u);

    XAUDIO2_WAVE_FORMAT fmt_xma{};
    fmt_xma.FormatTag = BLACKWALL_WAVE_FORMAT_XMA2;
    fmt_xma.Channels = 1;
    fmt_xma.SampleRate = 48000;
    fmt_xma.BitsPerSample = 16;
    fmt_xma.BlockAlign = 2;

    uint64_t src_xma = 0;
    SX_CHECK_EQ(XAudio2CreateSourceVoice(engine, &fmt_xma, 0, 2.0f, &src_xma), 0);
    const float pan_right[2] = {0.0f, 1.0f};
    SX_CHECK_EQ(XAudio2VoiceSetOutputMatrix(src_xma, 1, 2, pan_right), 0);

    XAUDIO2_BUFFER buf2{};
    buf2.AudioBytes = static_cast<uint32_t>(xma_pkt.size());
    buf2.AudioData = xma_pkt.data();
    SX_CHECK_EQ(XAudio2VoiceSubmitSourceBuffer(src_xma, &buf2), 0);
    SX_CHECK_EQ(XAudio2VoiceStart(src_xma, 0), 0);

    // 3. Render mixed stereo frames and verify both channels have non-zero energy
    std::vector<float> mixed(kFrames * 2, 0.0f);
    SX_CHECK_EQ(
        XAudio2RenderAudioFrames(engine, kFrames, mixed.data(), static_cast<uint32_t>(mixed.size())),
        0);

    float left_energy = 0.0f;
    float right_energy = 0.0f;
    for (uint32_t i = 0; i < kFrames; ++i) {
        left_energy += std::fabs(mixed[i * 2 + 0]);
        right_energy += std::fabs(mixed[i * 2 + 1]);
    }
    SX_CHECK(left_energy > 10.0f);
    SX_CHECK(right_energy > 1.0f);

    // 4. Write deterministic WAV file
    const auto wav_path = (std::filesystem::path(BLACKWALL_BINARY_DIR) / "test_xaudio2_mix.wav").string();
    SX_CHECK_EQ(XAudio2WriteWavFile(wav_path.c_str(), 48000, 2, mixed.data(), kFrames), 0);
    SX_CHECK(std::filesystem::exists(wav_path));
    SX_CHECK_EQ(std::filesystem::file_size(wav_path), 44u + kFrames * 2u * sizeof(int16_t));

    // 5. Voice state & performance data
    XAUDIO2_VOICE_STATE st{};
    SX_CHECK_EQ(XAudio2VoiceGetState(src_sine, &st), 0);
    SX_CHECK_EQ(st.SamplesPlayed, kFrames);
    SX_CHECK_EQ(st.BuffersQueued, 0u);

    XAUDIO2_PERFORMANCE_DATA perf{};
    SX_CHECK_EQ(XAudio2GetPerformanceData(engine, &perf), 0);
    SX_CHECK_EQ(perf.TotalFramesMixed, kFrames);
    SX_CHECK_EQ(perf.TotalSourceVoiceCount, 2u);
    SX_CHECK_EQ(perf.ActiveSubmixVoiceCount, 1u);

    // 6. Production 2048-byte XMA2 packet decoder (WMA Pro 512-sample frame + 256-sample flush)
    {
        auto put_bits = [](std::vector<uint8_t>& buf, size_t pos, uint32_t n, uint32_t val) {
            for (uint32_t i = 0; i < n; ++i) {
                if ((val >> (n - 1 - i)) & 1u) {
                    const size_t p = pos + i;
                    buf[p / 8] |= static_cast<uint8_t>(1u << (7u - (p % 8)));
                }
            }
        };
        std::vector<uint8_t> pkt(2048, 0);
        // Packet header: frames=1 (bits 31..26), first_frame_bit=0, skip=0
        put_bits(pkt, 0, 32, 1u << 26);
        // Frame at bit 32: len=48 bits (15 bits), then zeros (fixed=0, subframe=512,
        // postproc=0, drc=0, trim=0, fill=0, reserved=0, ch_transform=0, transmit_coefs=0).
        put_bits(pkt, 32, 15, 48u);

        std::vector<float> out_pcm(2048 * 2, 0.0f);
        uint32_t dec_frames = 0;
        uint16_t dec_ch = 0;
        SX_CHECK_EQ(Xma2DecodePacket(pkt.data(), static_cast<uint32_t>(pkt.size()), out_pcm.data(),
                                     static_cast<uint32_t>(out_pcm.size()), &dec_frames, &dec_ch),
                    0);
        SX_CHECK_EQ(dec_frames, 768u);
        SX_CHECK_EQ(dec_ch, 2u);

        // Short packet without 'XMA2' synthetic magic must fail cleanly.
        std::vector<uint8_t> short_pkt(64, 0);
        SX_CHECK(Xma2DecodePacket(short_pkt.data(), static_cast<uint32_t>(short_pkt.size()), out_pcm.data(),
                                  static_cast<uint32_t>(out_pcm.size()), &dec_frames, &dec_ch) < 0);
    }

    // 7. PCM widths: 8-bit unsigned, 16, 24 and 32-bit signed each create one
    // source voice on the width's own format, submit a known pattern and render
    // the normalised float values; BlockAlign is the frame stride, a padded
    // align keeps its padding out of the decode and a partial trailing frame is
    // dropped. A volume meter on the 24-bit voice proves the effect chain runs
    // over the converted buffer.
    {
        const uint32_t channels = 2;
        const uint32_t frames = 6;
        const int32_t min16 = std::numeric_limits<int16_t>::min();
        const int32_t max16 = std::numeric_limits<int16_t>::max();
        const int32_t min32 = std::numeric_limits<int32_t>::min();
        const int32_t max32 = std::numeric_limits<int32_t>::max();
        const PcmCase cases[] = {
            {8, {0, 128, 255, 64, 192, 1, 127, 200, 32, 224, 96, 160}, 0},
            {16, {min16, 0, max16, -16384, 16384, 1000, -1000, 12345,
                  -20000, 20000, 1, -1}, 0},
            {24, {-8388608, 0, 8388607, -4194304, 4194304, 100000, -100000, 1234567,
                  -2000000, 2000000, 1, -1}, 0},
            {32, {min32, 0, max32, -1073741824, 1073741824, 100000000, -100000000,
                  1234567890, -2000000000, 2000000000, 1, -1}, 0},
            {24, {-8388608, 4194304, 0, -1, 1, 8388607, -100000, 100000, -2000000,
                  2000000, 4194304, -4194304}, 8},
        };
        uint64_t pcm_engine = 0;
        uint64_t pcm_master = 0;
        SX_CHECK_EQ(XAudio2CreateEngine(0, &pcm_engine), 0);
        SX_CHECK_EQ(XAudio2CreateMasteringVoice(pcm_engine, 2, 48000, &pcm_master), 0);

        for (const PcmCase& c : cases) {
            const uint16_t tight = static_cast<uint16_t>(channels * (c.bits / 8));
            const uint16_t align = c.block_align == 0 ? tight : c.block_align;
            // Trailing bytes below one whole frame are ignored.
            const uint32_t partial = static_cast<uint32_t>(align) - 1u;
            std::vector<uint8_t> wire;
            wire.reserve(static_cast<size_t>(frames) * align + partial);
            for (uint32_t f = 0; f < frames; ++f) {
                for (uint32_t ch = 0; ch < channels; ++ch) {
                    AppendPcmSample(wire, c.bits, c.values[f * channels + ch]);
                }
                for (uint32_t pad = tight; pad < align; ++pad) wire.push_back(0xA5u);
            }
            for (uint32_t b = 0; b < partial; ++b) {
                wire.push_back(static_cast<uint8_t>(0x11u + b));
            }

            XAUDIO2_WAVE_FORMAT fmt{};
            fmt.FormatTag = BLACKWALL_WAVE_FORMAT_PCM;
            fmt.Channels = static_cast<uint16_t>(channels);
            fmt.SampleRate = 48000;
            fmt.BitsPerSample = static_cast<uint16_t>(c.bits);
            fmt.BlockAlign = align;
            uint64_t voice = 0;
            SX_CHECK_EQ(XAudio2CreateSourceVoice(pcm_engine, &fmt, 0, 2.0f, &voice), 0);

            const bool with_meter = c.bits == 24 && c.block_align == 0;
            if (with_meter) {
                XAUDIO2_EFFECT_DESCRIPTOR desc{};
                desc.EffectType = BLACKWALL_FX_VOLUME_METER;
                desc.InitialState = 1;
                XAUDIO2_EFFECT_CHAIN chain{};
                chain.EffectCount = 1;
                chain.pEffectDescriptors = &desc;
                SX_CHECK_EQ(XAudio2VoiceSetEffectChain(voice, &chain), 0);
            }

            XAUDIO2_BUFFER pcm_buf{};
            pcm_buf.AudioBytes = static_cast<uint32_t>(wire.size());
            pcm_buf.AudioData = wire.data();
            SX_CHECK_EQ(XAudio2VoiceSubmitSourceBuffer(voice, &pcm_buf), 0);
            SX_CHECK_EQ(XAudio2VoiceStart(voice, 0), 0);

            const uint32_t render_frames = frames + 2;
            std::vector<float> out(static_cast<size_t>(render_frames) * channels, 0.0f);
            SX_CHECK_EQ(XAudio2RenderAudioFrames(pcm_engine, render_frames, out.data(),
                                                 static_cast<uint32_t>(out.size())),
                        0);
            for (uint32_t f = 0; f < frames; ++f) {
                for (uint32_t ch = 0; ch < channels; ++ch) {
                    const float want = ExpectedPcmFloat(c.bits, c.values[f * channels + ch]);
                    const float got = out[static_cast<size_t>(f) * channels + ch];
                    if (std::fabs(got - want) > 1e-6f) {
                        std::cerr << "[test_xaudio2] FAILED: PCM " << c.bits << "-bit align " << align
                                  << " frame " << f << " ch " << ch << " got " << got << " want "
                                  << want << "\n";
                        return 1;
                    }
                }
            }
            for (uint32_t f = frames; f < render_frames; ++f) {
                SX_CHECK_EQ(out[static_cast<size_t>(f) * channels], 0.0f);
                SX_CHECK_EQ(out[static_cast<size_t>(f) * channels + 1u], 0.0f);
            }

            XAUDIO2_VOICE_STATE live_st{};
            SX_CHECK_EQ(XAudio2VoiceGetState(voice, &live_st), 0);
            SX_CHECK_EQ(live_st.SamplesPlayed, static_cast<uint64_t>(frames));
            SX_CHECK_EQ(live_st.BuffersQueued, 0u);

            if (with_meter) {
                BLACKWALL_FX_VOLUME_METER_PARAMETERS meter{};
                SX_CHECK_EQ(XAudio2VoiceGetEffectParameters(voice, 0, &meter, sizeof(meter)), 0);
                SX_CHECK(meter.Peak > 0.99f);
                SX_CHECK(meter.Rms > 0.0f);
            }
            SX_CHECK_EQ(XAudio2DestroyVoice(voice), 0);
        }

        // Unsupported PCM widths are refused at voice creation with E_NOTIMPL
        // and create no voice; a block align below one packed frame is
        // E_INVALIDARG; a zero block align takes the tightly packed stride.
        const uint16_t unsupported[] = {0, 12, 40, 64};
        for (uint16_t bits : unsupported) {
            XAUDIO2_WAVE_FORMAT bad{};
            bad.FormatTag = BLACKWALL_WAVE_FORMAT_PCM;
            bad.Channels = 2;
            bad.SampleRate = 48000;
            bad.BitsPerSample = bits;
            bad.BlockAlign = static_cast<uint16_t>(bits == 0 ? 4u : bits / 8u * 2u);
            uint64_t voice = 0;
            SX_CHECK_EQ(XAudio2CreateSourceVoice(pcm_engine, &bad, 0, 2.0f, &voice), kE_NOTIMPL);
            SX_CHECK_EQ(voice, 0u);
        }
        XAUDIO2_WAVE_FORMAT small_align{};
        small_align.FormatTag = BLACKWALL_WAVE_FORMAT_PCM;
        small_align.Channels = 2;
        small_align.SampleRate = 48000;
        small_align.BitsPerSample = 16;
        small_align.BlockAlign = 3;
        uint64_t bad_voice = 0;
        SX_CHECK_EQ(XAudio2CreateSourceVoice(pcm_engine, &small_align, 0, 2.0f, &bad_voice),
                    kE_INVALIDARG);
        SX_CHECK_EQ(bad_voice, 0u);

        XAUDIO2_WAVE_FORMAT zero_align{};
        zero_align.FormatTag = BLACKWALL_WAVE_FORMAT_PCM;
        zero_align.Channels = 1;
        zero_align.SampleRate = 48000;
        zero_align.BitsPerSample = 8;
        zero_align.BlockAlign = 0;
        uint64_t zero_voice = 0;
        SX_CHECK_EQ(XAudio2CreateSourceVoice(pcm_engine, &zero_align, 0, 2.0f, &zero_voice), 0);
        const uint8_t mono8[4] = {0u, 64u, 128u, 255u};
        XAUDIO2_BUFFER zero_buf{};
        zero_buf.AudioBytes = static_cast<uint32_t>(sizeof(mono8));
        zero_buf.AudioData = mono8;
        SX_CHECK_EQ(XAudio2VoiceSubmitSourceBuffer(zero_voice, &zero_buf), 0);
        SX_CHECK_EQ(XAudio2VoiceStart(zero_voice, 0), 0);
        std::vector<float> zero_out(4u * 2u, 0.0f);
        SX_CHECK_EQ(XAudio2RenderAudioFrames(pcm_engine, 4, zero_out.data(),
                                             static_cast<uint32_t>(zero_out.size())),
                    0);
        SX_CHECK(std::fabs(zero_out[0] - (-1.0f)) < 1e-6f);
        SX_CHECK(std::fabs(zero_out[2] - (-0.5f)) < 1e-6f);
        SX_CHECK_EQ(zero_out[4], 0.0f);
        SX_CHECK(std::fabs(zero_out[6] - (127.0f / 128.0f)) < 1e-6f);
        SX_CHECK_EQ(XAudio2DestroyVoice(zero_voice), 0);

        SX_CHECK_EQ(XAudio2DestroyVoice(pcm_master), 0);
        SX_CHECK_EQ(XAudio2DestroyEngine(pcm_engine), 0);
    }

    SX_CHECK_EQ(XAudio2DestroyVoice(src_sine), 0);
    SX_CHECK_EQ(XAudio2DestroyVoice(src_xma), 0);
    SX_CHECK_EQ(XAudio2DestroyVoice(submix), 0);
    SX_CHECK_EQ(XAudio2DestroyVoice(master), 0);
    SX_CHECK_EQ(XAudio2DestroyEngine(engine), 0);

    // 8. Issue #768: the silent output fallback flag and counter.
    if (RunSilentFallbackStats() != 0) return 1;

    std::cout << "[test_xaudio2] All XAudio2 + XMA2 HLE checks passed.\n";
    return 0;
}
