// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #641: WAVE_FORMAT_EXTENSIBLE (0xFFFE) on the flat XAudio2 exports.
// An extensible source-voice descriptor resolves its sub-format GUID (PCM,
// IEEE float, XMA2) onto the same per-tag path the plain forms use; malformed
// extensible fields are E_INVALIDARG and an unresolvable sub-format keeps
// answering E_NOTIMPL.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

#include "blackwall/audio/xaudio2_abi.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_xaudio2_extensible] FAILED: " #cond             \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                       \
    do {                                                                        \
        const auto _a = (a);                                                    \
        const auto _b = (b);                                                    \
        if (!(_a == _b)) {                                                      \
            std::cerr << "[test_xaudio2_extensible] FAILED: " #a " == " #b      \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__ \
                      << "\n";                                                  \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

constexpr int32_t kE_INVALIDARG = static_cast<int32_t>(0x80070057u);
constexpr int32_t kE_HANDLE = static_cast<int32_t>(0x80070006u);
constexpr int32_t kE_NOTIMPL = static_cast<int32_t>(0x80004001u);
constexpr uint32_t kFrames = 480;
constexpr uint32_t kRate = 48000;

XAUDIO2_WAVE_FORMAT_EXTENSIBLE MakeExtensible(uint16_t channels,
                                              uint16_t bits,
                                              uint16_t valid_bits,
                                              uint32_t mask,
                                              const uint8_t subformat[16]) {
    XAUDIO2_WAVE_FORMAT_EXTENSIBLE f{};
    f.FormatTag = BLACKWALL_WAVE_FORMAT_EXTENSIBLE;
    f.Channels = channels;
    f.SampleRate = kRate;
    f.BlockAlign = static_cast<uint16_t>(channels * (bits / 8));
    f.AvgBytesPerSec = kRate * f.BlockAlign;
    f.BitsPerSample = bits;
    f.CbSize = 22;
    f.ValidBitsPerSample = valid_bits;
    f.ChannelMask = mask;
    std::memcpy(f.SubFormat, subformat, sizeof(f.SubFormat));
    return f;
}

XAUDIO2_WAVE_FORMAT MakePlain(uint16_t tag, uint16_t channels, uint16_t bits) {
    XAUDIO2_WAVE_FORMAT f{};
    f.FormatTag = tag;
    f.Channels = channels;
    f.SampleRate = kRate;
    f.BitsPerSample = bits;
    f.BlockAlign = static_cast<uint16_t>(channels * (bits / 8));
    return f;
}

int32_t CreateExt(uint64_t engine, const XAUDIO2_WAVE_FORMAT_EXTENSIBLE& f, uint64_t* out) {
    return XAudio2CreateSourceVoice(
        engine, reinterpret_cast<const XAUDIO2_WAVE_FORMAT*>(&f), 0, 2.0f, out);
}

struct RenderResult {
    int32_t create = kE_INVALIDARG;
    int32_t submit = kE_INVALIDARG;
    int32_t start = kE_INVALIDARG;
    int32_t render = kE_INVALIDARG;
    uint32_t queued = 0;
    void* context = nullptr;
    std::vector<float> out;
};

// Fresh engine, mastering voice and one source voice from the descriptor:
// submit one buffer and render the requested stereo frames.
RenderResult RenderOne(const void* format, const void* data, uint32_t bytes, void* ctx) {
    RenderResult r;
    r.out.assign(static_cast<size_t>(kFrames) * 2u, 0.0f);
    uint64_t engine = 0;
    uint64_t master = 0;
    uint64_t voice = 0;
    if (XAudio2CreateEngine(0, &engine) != 0) return r;
    if (XAudio2CreateMasteringVoice(engine, 2, kRate, &master) != 0) {
        XAudio2DestroyEngine(engine);
        return r;
    }
    r.create = XAudio2CreateSourceVoice(
        engine, static_cast<const XAUDIO2_WAVE_FORMAT*>(format), 0, 2.0f, &voice);
    if (r.create == 0) {
        XAUDIO2_BUFFER buf{};
        buf.AudioBytes = bytes;
        buf.AudioData = static_cast<const uint8_t*>(data);
        buf.Context = ctx;
        r.submit = XAudio2VoiceSubmitSourceBuffer(voice, &buf);
        XAUDIO2_VOICE_STATE state{};
        if (XAudio2VoiceGetState(voice, &state) == 0) {
            r.queued = state.BuffersQueued;
            r.context = state.CurrentBufferContext;
        }
        r.start = XAudio2VoiceStart(voice, 0);
        if (r.start == 0) {
            r.render = XAudio2RenderAudioFrames(engine, kFrames, r.out.data(), kFrames * 2u);
        }
    }
    XAudio2DestroyEngine(engine);
    return r;
}

bool RenderOk(const RenderResult& r, void* ctx) {
    return r.create == 0 && r.submit == 0 && r.start == 0 && r.render == 0 && r.queued == 1u &&
           r.context == ctx;
}

bool SameOutput(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
}

bool NonSilent(const std::vector<float>& samples) {
    for (float s : samples) {
        if (std::fabs(s) > 1e-6f) return true;
    }
    return false;
}

// The explanatory form submits and renders exactly like its non-extensible
// counterpart on its own engine.
bool SameAsPlain(const void* plain, const void* ext, const void* data, uint32_t bytes, void* ctx) {
    const RenderResult plain_r = RenderOne(plain, data, bytes, ctx);
    const RenderResult ext_r = RenderOne(ext, data, bytes, ctx);
    return RenderOk(plain_r, ctx) && RenderOk(ext_r, ctx) && NonSilent(ext_r.out) &&
           SameOutput(plain_r.out, ext_r.out);
}

}  // namespace

int main() {
    SX_CHECK_EQ(sizeof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE), 40u);
    SX_CHECK_EQ(sizeof(XAUDIO2_WAVE_FORMAT), 12u);
    SX_CHECK_EQ(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, CbSize), 16u);
    SX_CHECK_EQ(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, ChannelMask), 20u);
    SX_CHECK_EQ(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, SubFormat), 24u);

    uint64_t engine = 0;
    SX_CHECK_EQ(XAudio2CreateEngine(0, &engine), 0);
    uint64_t master = 0;
    SX_CHECK_EQ(XAudio2CreateMasteringVoice(engine, 2, kRate, &master), 0);
    void* const kContext = reinterpret_cast<void*>(0x6410);

    // 1. Extensible IEEE float, extensible 16-bit PCM and extensible XMA2 each
    // create a voice, accept a buffer and render identical output to their
    // non-extensible forms.
    std::vector<float> floats(kFrames * 2u);
    std::vector<int16_t> pcm16(kFrames * 2u);
    for (uint32_t i = 0; i < kFrames; ++i) {
        floats[i * 2u] = 0.5f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / kRate);
        floats[i * 2u + 1u] =
            0.25f * std::cos(2.0f * 3.14159265f * 660.0f * static_cast<float>(i) / kRate);
        pcm16[i * 2u] =
            static_cast<int16_t>(12000.0 * std::sin(2.0 * 3.14159265 * 330.0 * i / kRate));
        pcm16[i * 2u + 1u] =
            static_cast<int16_t>(9000.0 * std::cos(2.0 * 3.14159265 * 550.0 * i / kRate));
    }
    const XAUDIO2_WAVE_FORMAT plain_float =
        MakePlain(BLACKWALL_WAVE_FORMAT_IEEE_FLOAT, 2, 32);
    const XAUDIO2_WAVE_FORMAT plain_pcm16 = MakePlain(BLACKWALL_WAVE_FORMAT_PCM, 2, 16);
    const XAUDIO2_WAVE_FORMAT plain_xma2 = MakePlain(BLACKWALL_WAVE_FORMAT_XMA2, 1, 16);
    const XAUDIO2_WAVE_FORMAT_EXTENSIBLE ext_float =
        MakeExtensible(2, 32, 32, 0x3u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
    const XAUDIO2_WAVE_FORMAT_EXTENSIBLE ext_pcm16 =
        MakeExtensible(2, 16, 16, 0x3u, BLACKWALL_SUBFORMAT_PCM);
    const XAUDIO2_WAVE_FORMAT_EXTENSIBLE ext_xma2 =
        MakeExtensible(1, 16, 16, 0x4u, BLACKWALL_SUBFORMAT_XMA2);
    SX_CHECK(SameAsPlain(&plain_float, &ext_float, floats.data(),
                         static_cast<uint32_t>(floats.size() * sizeof(float)), kContext));
    SX_CHECK(SameAsPlain(&plain_pcm16, &ext_pcm16, pcm16.data(),
                         static_cast<uint32_t>(pcm16.size() * sizeof(int16_t)), kContext));

    XMA2_PACKET_HEADER hdr{};
    hdr.Magic = 0x32414D58u;
    hdr.Channels = 1;
    hdr.SampleRateDiv100 = 480;
    hdr.SampleCount = kFrames;
    hdr.InitialSample = 0;
    hdr.StepSize = 128;
    std::vector<uint8_t> packet(sizeof(hdr) + kFrames);
    std::memcpy(packet.data(), &hdr, sizeof(hdr));
    for (uint32_t i = 0; i < kFrames; ++i) {
        packet[sizeof(hdr) + i] = static_cast<uint8_t>((i % 16 < 8) ? 4 : -4);
    }
    SX_CHECK(SameAsPlain(&plain_xma2, &ext_xma2, packet.data(),
                         static_cast<uint32_t>(packet.size()), kContext));

    // 2. Valid edge forms: zero valid bits means the container width, a zero
    // channel mask leaves positions unassigned, CbSize above 22 is accepted,
    // and a mono centre-masked extensible PCM voice creates and submits.
    {
        XAUDIO2_WAVE_FORMAT_EXTENSIBLE ext =
            MakeExtensible(2, 32, 0, 0x3u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        uint64_t voice = 0;
        SX_CHECK_EQ(CreateExt(engine, ext, &voice), 0);
        SX_CHECK(voice != 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(voice), 0);

        ext = MakeExtensible(2, 32, 32, 0u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        voice = 0;
        SX_CHECK_EQ(CreateExt(engine, ext, &voice), 0);
        SX_CHECK(voice != 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(voice), 0);

        ext = MakeExtensible(2, 32, 32, 0x3u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        ext.CbSize = 24;
        voice = 0;
        SX_CHECK_EQ(CreateExt(engine, ext, &voice), 0);
        SX_CHECK(voice != 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(voice), 0);

        ext = MakeExtensible(1, 16, 16, 0x4u, BLACKWALL_SUBFORMAT_PCM);
        voice = 0;
        SX_CHECK_EQ(CreateExt(engine, ext, &voice), 0);
        SX_CHECK(voice != 0);
        std::vector<int16_t> mono(kFrames, 4000);
        XAUDIO2_BUFFER buf{};
        buf.AudioBytes = static_cast<uint32_t>(mono.size() * sizeof(int16_t));
        buf.AudioData = reinterpret_cast<const uint8_t*>(mono.data());
        SX_CHECK_EQ(XAudio2VoiceSubmitSourceBuffer(voice, &buf), 0);
        SX_CHECK_EQ(XAudio2DestroyVoice(voice), 0);
    }

    // 3. A resolvable extensible descriptor still needs a live engine, and a
    // malformed descriptor is refused before the engine is looked up.
    {
        XAUDIO2_WAVE_FORMAT_EXTENSIBLE ext =
            MakeExtensible(2, 32, 32, 0x3u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        uint64_t voice = 0;
        SX_CHECK_EQ(CreateExt(0xDEADBEEFu, ext, &voice), kE_HANDLE);
        SX_CHECK_EQ(voice, 0u);
        ext.CbSize = 0;
        SX_CHECK_EQ(CreateExt(0xDEADBEEFu, ext, &voice), kE_INVALIDARG);
        SX_CHECK_EQ(voice, 0u);
    }

    // 4. Malformed extensible descriptors answer E_INVALIDARG and create no
    // voice.
    {
        auto expect_invalid = [&](const char* what, const XAUDIO2_WAVE_FORMAT_EXTENSIBLE& f) {
            uint64_t voice = 0;
            const int32_t hr = CreateExt(engine, f, &voice);
            if (hr == kE_INVALIDARG && voice == 0) return true;
            std::cerr << "[test_xaudio2_extensible] FAILED: malformed case '" << what
                      << "' answered 0x" << std::hex << static_cast<uint32_t>(hr) << std::dec
                      << " (voice " << voice << ", expected E_INVALIDARG)\n";
            return false;
        };
        const XAUDIO2_WAVE_FORMAT_EXTENSIBLE f32 =
            MakeExtensible(2, 32, 32, 0x3u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        XAUDIO2_WAVE_FORMAT_EXTENSIBLE f = f32;
        f.CbSize = 0;
        SX_CHECK(expect_invalid("cbSize 0", f));
        f = f32;
        f.CbSize = 21;
        SX_CHECK(expect_invalid("cbSize 21", f));
        f = f32;
        f.ValidBitsPerSample = 33;
        SX_CHECK(expect_invalid("valid bits above container", f));
        f = MakeExtensible(2, 16, 17, 0x3u, BLACKWALL_SUBFORMAT_PCM);
        SX_CHECK(expect_invalid("PCM valid bits above container", f));
        f = f32;
        f.ChannelMask = 0x1u;
        SX_CHECK(expect_invalid("mask popcount below channels", f));
        f = f32;
        f.ChannelMask = 0x7u;
        SX_CHECK(expect_invalid("mask popcount above channels", f));
        f = MakeExtensible(1, 32, 32, 0x80000000u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        SX_CHECK(expect_invalid("mask names SPEAKER_ALL only", f));
        f = MakeExtensible(1, 32, 32, 0x00040000u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        SX_CHECK(expect_invalid("mask uses a reserved bit", f));
        f = f32;
        f.BitsPerSample = 0;
        SX_CHECK(expect_invalid("zero bits per sample", f));
        f = f32;
        f.BitsPerSample = 20;
        f.ValidBitsPerSample = 20;
        SX_CHECK(expect_invalid("bits per sample not a multiple of 8", f));
        f = MakeExtensible(2, 16, 16, 0x3u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        SX_CHECK(expect_invalid("float sub-format in a 16-bit container", f));
        f = MakeExtensible(9, 16, 16, 0x1FFu, BLACKWALL_SUBFORMAT_PCM);
        SX_CHECK(expect_invalid("nine channels", f));
        f = MakeExtensible(0, 16, 16, 0x4u, BLACKWALL_SUBFORMAT_PCM);
        SX_CHECK(expect_invalid("zero channels", f));
        f = MakeExtensible(2, 16, 16, 0x3u, BLACKWALL_SUBFORMAT_PCM);
        f.SampleRate = 0;
        SX_CHECK(expect_invalid("zero sample rate", f));
    }

    // 5. A well-formed extensible descriptor whose sub-format names no
    // supported tag keeps answering E_NOTIMPL, like an unknown plain tag.
    {
        XAUDIO2_WAVE_FORMAT_EXTENSIBLE ext =
            MakeExtensible(2, 32, 32, 0x3u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        const uint8_t ac3_subformat[16] = {0x92, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                           0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
        std::memcpy(ext.SubFormat, ac3_subformat, sizeof(ext.SubFormat));
        uint64_t voice = 0;
        SX_CHECK_EQ(CreateExt(engine, ext, &voice), kE_NOTIMPL);
        SX_CHECK_EQ(voice, 0u);

        ext = MakeExtensible(2, 32, 32, 0x3u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        ext.SubFormat[15] = 0x70;
        voice = 0;
        SX_CHECK_EQ(CreateExt(engine, ext, &voice), kE_NOTIMPL);
        SX_CHECK_EQ(voice, 0u);

        ext = MakeExtensible(2, 32, 32, 0x3u, BLACKWALL_SUBFORMAT_IEEE_FLOAT);
        std::memset(ext.SubFormat, 0, sizeof(ext.SubFormat));
        voice = 0;
        SX_CHECK_EQ(CreateExt(engine, ext, &voice), kE_NOTIMPL);
        SX_CHECK_EQ(voice, 0u);

        const XAUDIO2_WAVE_FORMAT unknown_plain = MakePlain(0x0002, 2, 16);
        voice = 0;
        SX_CHECK_EQ(
            XAudio2CreateSourceVoice(engine, &unknown_plain, 0, 2.0f, &voice), kE_NOTIMPL);
        SX_CHECK_EQ(voice, 0u);
    }

    SX_CHECK_EQ(XAudio2DestroyEngine(engine), 0);
    std::cout << "[test_xaudio2_extensible] PASSED\n";
    return 0;
}
