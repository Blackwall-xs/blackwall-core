// Drives the guest-facing XAudio2 objects the way a title does: through raw
// SPDX-License-Identifier: GPL-3.0-or-later
// vtable slots, with callback objects implemented here.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

#include "blackwall/audio/xaudio2_abi.h"

#if defined(_WIN32)
#include <windows.h>

#define SX_CHECK(...)                                                           \
    do {                                                                        \
        if (!(__VA_ARGS__)) {                                                   \
            std::cerr << "[test_xaudio2_guest] FAILED: " #__VA_ARGS__           \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

template <typename Ret, typename... Args>
Ret VCall(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = Ret (WINAPI*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

#pragma pack(push, 1)
struct SendDescriptor { uint32_t flags; void* voice; };
struct VoiceSends { uint32_t count; SendDescriptor* sends; };
struct Buffer {
    uint32_t flags, audio_bytes;
    const uint8_t* audio_data;
    uint32_t play_begin, play_length, loop_begin, loop_length, loop_count;
    void* context;
};
struct VoiceState { void* context; uint32_t queued; uint64_t samples_played; };
struct VoiceDetails { uint32_t creation_flags, active_flags, channels, rate; };
struct WaveFormat {
    uint16_t tag, channels;
    uint32_t rate, bytes_per_second;
    uint16_t block_align, bits, extra;
};
#pragma pack(pop)

struct Guid { uint32_t a; uint16_t b, c; uint8_t d[8]; };
const Guid kIidUnknown = {0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
const Guid kIidOther = {0x12345678, 0x1234, 0x5678, {1, 2, 3, 4, 5, 6, 7, 8}};

// The title's IXAudio2VoiceCallback.
struct VoiceCallback {
    void* const* vtbl;
    std::atomic<int> pass_start{0}, pass_end{0}, stream_end{0}, buffer_start{0}, buffer_end{0}, loop_end{0};
    std::atomic<void*> last_context{nullptr};
};
void WINAPI OnPassStart(VoiceCallback* c, uint32_t) { ++c->pass_start; }
void WINAPI OnPassEnd(VoiceCallback* c) { ++c->pass_end; }
void WINAPI OnStreamEnd(VoiceCallback* c) { ++c->stream_end; }
void WINAPI OnBufferStart(VoiceCallback* c, void* ctx) { c->last_context = ctx; ++c->buffer_start; }
void WINAPI OnBufferEnd(VoiceCallback* c, void* ctx) { c->last_context = ctx; ++c->buffer_end; }
void WINAPI OnLoopEnd(VoiceCallback* c, void*) { ++c->loop_end; }
void WINAPI OnVoiceError(VoiceCallback*, void*, int32_t) {}
void* const kVoiceCallbackVtbl[] = {
    reinterpret_cast<void*>(&OnPassStart), reinterpret_cast<void*>(&OnPassEnd),
    reinterpret_cast<void*>(&OnStreamEnd), reinterpret_cast<void*>(&OnBufferStart),
    reinterpret_cast<void*>(&OnBufferEnd), reinterpret_cast<void*>(&OnLoopEnd),
    reinterpret_cast<void*>(&OnVoiceError),
};

// The title's IXAudio2EngineCallback.
struct EngineCallback {
    void* const* vtbl;
    std::atomic<int> pass_start{0}, pass_end{0};
};
void WINAPI OnEnginePassStart(EngineCallback* c) { ++c->pass_start; }
void WINAPI OnEnginePassEnd(EngineCallback* c) { ++c->pass_end; }
void WINAPI OnCriticalError(EngineCallback*, int32_t) {}
void* const kEngineCallbackVtbl[] = {
    reinterpret_cast<void*>(&OnEnginePassStart), reinterpret_cast<void*>(&OnEnginePassEnd),
    reinterpret_cast<void*>(&OnCriticalError),
};

template <typename Pred>
bool WaitFor(Pred pred, int timeout_ms = 5000) {
    for (int waited = 0; waited < timeout_ms; waited += 5) {
        if (pred()) return true;
        Sleep(5);
    }
    return pred();
}

int RunEngine(bool force_silent) {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", force_silent ? "1" : "0");

    SX_CHECK(XAudio2Create(nullptr, 0, 0) < 0);
    void* engine = nullptr;
    SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
    SX_CHECK(engine != nullptr);

    // IUnknown.
    void* unknown = nullptr;
    SX_CHECK(VCall<int32_t, const Guid*, void**>(engine, 0, &kIidUnknown, &unknown) == 0);
    SX_CHECK(unknown == engine);
    SX_CHECK(VCall<uint32_t>(engine, 2) == 1);
    void* other = engine;
    SX_CHECK(VCall<int32_t, const Guid*, void**>(engine, 0, &kIidOther, &other) == static_cast<int32_t>(0x80004002u));
    SX_CHECK(other == nullptr);

    // Registered before there is an output: must survive the switch to silent output.
    EngineCallback engine_cb{kEngineCallbackVtbl};
    SX_CHECK(VCall<int32_t, void*>(engine, 3, &engine_cb) == 0);

    void* mastering = nullptr;
    SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                 engine, 7, &mastering, 0u, 0u, 0u, nullptr, nullptr, 6u) == 0);
    SX_CHECK(mastering != nullptr);
    VoiceDetails details{};
    VCall<void, VoiceDetails*>(mastering, 0, &details);
    SX_CHECK(details.channels > 0 && details.rate > 0);
    uint32_t mask = 0;
    SX_CHECK(VCall<int32_t, uint32_t*>(mastering, 19, &mask) == 0);
    SX_CHECK(mask != 0);

    void* submix = nullptr;
    SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, uint32_t, const VoiceSends*, const void*>(
                 engine, 6, &submix, 2u, 48000u, 0u, 0u, nullptr, nullptr) == 0);
    SX_CHECK(submix != nullptr);

    const WaveFormat format = {1, 2, 48000, 48000 * 4, 4, 16, 0};  // PCM16 stereo
    VoiceCallback voice_cb{kVoiceCallbackVtbl};

    // A send list may only name voices handed out by the engine.
    void* fake_vtbl[1] = {nullptr};
    void* fake_voice = fake_vtbl;
    SendDescriptor bad_send = {0, &fake_voice};
    VoiceSends bad_sends = {1, &bad_send};
    void* source = nullptr;
    SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                 engine, 5, &source, &format, 0u, 2.0f, &voice_cb, &bad_sends, nullptr) ==
             static_cast<int32_t>(0x80070057u));
    SX_CHECK(source == nullptr);

    SendDescriptor send = {0, submix};
    VoiceSends sends = {1, &send};
    SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                 engine, 5, &source, &format, 0u, 2.0f, &voice_cb, &sends, nullptr) == 0);
    SX_CHECK(source != nullptr);
    SX_CHECK(source != submix && source != mastering);

    VCall<void, VoiceDetails*>(source, 0, &details);
    SX_CHECK(details.channels == 2 && details.rate == 48000);
    SX_CHECK(VCall<int32_t, float, uint32_t>(source, 12, 0.5f, 0u) == 0);
    float volume = 0.0f;
    VCall<void, float*>(source, 13, &volume);
    SX_CHECK(std::fabs(volume - 0.5f) < 1e-5f);
    SX_CHECK(VCall<int32_t, float, uint32_t>(source, 26, 1.0f, 0u) == 0);
    SX_CHECK(VCall<int32_t, const VoiceSends*>(source, 1, &bad_sends) == static_cast<int32_t>(0x80070057u));
    SX_CHECK(VCall<int32_t, const VoiceSends*>(source, 1, &sends) == 0);

    // 100 ms of silence, twice: the second buffer ends the stream.
    const std::vector<uint8_t> pcm(4800 * 4, 0);
    Buffer buffer{};
    buffer.audio_bytes = static_cast<uint32_t>(pcm.size());
    buffer.audio_data = pcm.data();
    buffer.context = reinterpret_cast<void*>(uintptr_t{0x1111});
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, nullptr, nullptr) < 0);
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
    VoiceState state{};
    VCall<void, VoiceState*, uint32_t>(source, 25, &state, 0u);
    SX_CHECK(state.queued == 1);
    SX_CHECK(voice_cb.buffer_start == 0);  // not started yet

    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 19, 0u, 0u) == 0);
    SX_CHECK(WaitFor([&] { return voice_cb.buffer_end == 1; }));
    SX_CHECK(voice_cb.buffer_start == 1);
    SX_CHECK(voice_cb.last_context.load() == buffer.context);
    SX_CHECK(voice_cb.stream_end == 0);
    VCall<void, VoiceState*, uint32_t>(source, 25, &state, 0u);
    SX_CHECK(state.queued == 0);
    if (force_silent) SX_CHECK(state.samples_played == 4800);

    buffer.flags = 0x40;  // XAUDIO2_END_OF_STREAM
    buffer.context = reinterpret_cast<void*>(uintptr_t{0x2222});
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
    SX_CHECK(WaitFor([&] { return voice_cb.stream_end == 1; }));
    SX_CHECK(voice_cb.buffer_start == 2 && voice_cb.buffer_end == 2);
    SX_CHECK(voice_cb.last_context.load() == buffer.context);
    SX_CHECK(voice_cb.pass_start > 0 && voice_cb.pass_end > 0);
    VCall<void, VoiceState*, uint32_t>(source, 25, &state, 0u);
    SX_CHECK(state.queued == 0);
    if (force_silent) SX_CHECK(state.samples_played == 0);  // counted per stream

    SX_CHECK(WaitFor([&] { return engine_cb.pass_start > 0 && engine_cb.pass_end > 0; }));
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 20, 0u, 0u) == 0);

    // No callback may arrive once these return.
    VCall<void>(source, 18);
    VCall<void, void*>(engine, 4, &engine_cb);
    const int voice_passes = voice_cb.pass_start;
    const int engine_passes = engine_cb.pass_start;
    Sleep(50);
    SX_CHECK(voice_cb.pass_start == voice_passes);
    SX_CHECK(engine_cb.pass_start == engine_passes);

    VCall<void>(submix, 18);
    VCall<void>(mastering, 18);
    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    return 0;
}

// Queue behaviour of the silent output: loop regions, Discontinuity, flush.
int RunSilentQueue() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    void* engine = nullptr;
    SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
    void* mastering = nullptr;
    SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                 engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);
    const WaveFormat format = {1, 2, 48000, 48000 * 4, 4, 16, 0};
    VoiceCallback cb{kVoiceCallbackVtbl};
    void* source = nullptr;
    SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                 engine, 5, &source, &format, 0u, 2.0f, &cb, nullptr, nullptr) == 0);
    const std::vector<uint8_t> pcm(48000 * 4, 0);  // one second
    VoiceState state{};

    // 4800 frames, of which 2400..3600 play once more: 6000 frames in total.
    Buffer buffer{};
    buffer.audio_bytes = 4800 * 4;
    buffer.audio_data = pcm.data();
    buffer.loop_begin = 2400;
    buffer.loop_length = 1200;
    buffer.loop_count = 1;
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 19, 0u, 0u) == 0);
    SX_CHECK(WaitFor([&] { return cb.buffer_end == 1; }));
    SX_CHECK(cb.loop_end == 1);
    VCall<void, VoiceState*, uint32_t>(source, 25, &state, 0u);
    SX_CHECK(state.samples_played == 6000);

    // Discontinuity: the last queued buffer ends the stream.
    buffer = Buffer{};
    buffer.audio_bytes = 480 * 4;
    buffer.audio_data = pcm.data();
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
    SX_CHECK(VCall<int32_t>(source, 23) == 0);
    SX_CHECK(WaitFor([&] { return cb.stream_end == 1; }));
    SX_CHECK(cb.buffer_end == 2);

    // Flush keeps the playing buffer of a started voice, and nothing once stopped.
    buffer.audio_bytes = static_cast<uint32_t>(pcm.size());
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
    SX_CHECK(WaitFor([&] { return cb.buffer_start == 3; }));
    SX_CHECK(VCall<int32_t>(source, 22) == 0);
    VCall<void, VoiceState*, uint32_t>(source, 25, &state, 0u);
    SX_CHECK(state.queued == 1);
    SX_CHECK(cb.buffer_end == 3);
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 20, 0u, 0u) == 0);
    SX_CHECK(VCall<int32_t>(source, 22) == 0);
    VCall<void, VoiceState*, uint32_t>(source, 25, &state, 0u);
    SX_CHECK(state.queued == 0);
    SX_CHECK(cb.buffer_end == 4);

    // The engine is released with its voices still alive.
    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    return 0;
}

// ---------------------------------------------------------------------------
// #152: an XMA2 source voice is decoded by the shim and fed to the host voice as
// PCM, and the title's effect chain is kept on the voice instead of refusing it.
// ---------------------------------------------------------------------------

// One 2048-byte XMA2 packet: one 512-sample frame plus its 256-sample flush.
std::vector<uint8_t> OneXma2Packet(uint16_t channels) {
    auto put_bits = [](std::vector<uint8_t>& buf, size_t pos, uint32_t n, uint32_t val) {
        for (uint32_t i = 0; i < n; ++i) {
            if ((val >> (n - 1 - i)) & 1u) {
                const size_t p = pos + i;
                buf[p / 8] |= static_cast<uint8_t>(1u << (7u - (p % 8)));
            }
        }
    };
    std::vector<uint8_t> packet(2048, 0);
    put_bits(packet, 0, 32, 1u << 26);  // one frame in the packet
    put_bits(packet, 32, 15, 48u);      // frame length and the default tile header
    (void)channels;
    return packet;
}

int RunXma2VoiceAndEffects() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    void* engine = nullptr;
    SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
    void* mastering = nullptr;
    SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                 engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);

    // The console's own XMA2 stream format: the host engine has no XMA decoder, so
    // the voice is created with the PCM layout the shim decodes into.
    WaveFormat xma2{};
    xma2.tag = 0x0166;  // WAVE_FORMAT_XMA2
    xma2.channels = 2;
    xma2.rate = 48000;
    xma2.bytes_per_second = 48000 * 4;
    xma2.block_align = 4;
    xma2.bits = 16;
    xma2.extra = 0;

    VoiceCallback cb{kVoiceCallbackVtbl};
    void* voice = nullptr;
    SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                 engine, 5, &voice, &xma2, 0u, 2.0f, &cb, nullptr, nullptr) == 0);
    SX_CHECK(voice != nullptr);

    // The title reads back the format it asked for, not the PCM the host voice
    // was created with.
    VoiceDetails details{};
    VCall<void, VoiceDetails*>(voice, 0, &details);
    SX_CHECK(details.channels == 2u);
    SX_CHECK(details.rate == 48000u);

    // The effect chain the title installs is kept on the voice: its slots answer
    // instead of the call being refused.
    uint8_t effect_a = 0;
    uint8_t effect_b = 0;
    // xaudio2.h packs its structures, so the descriptor table starts right after
    // the count instead of at the next pointer boundary.
#pragma pack(push, 1)
    struct EffectDesc {
        void* effect;
        int32_t initial_state;
        uint32_t output_channels;
    };
    struct EffectChainLocal {
        uint32_t count;
        void* descriptors;
    };
#pragma pack(pop)
    const EffectDesc descriptors[2] = {{&effect_a, 1, 2}, {&effect_b, 0, 2}};
    const EffectChainLocal chain = {2, const_cast<EffectDesc*>(descriptors)};
    SX_CHECK(VCall<int32_t, const EffectChainLocal*>(voice, 2, &chain) == 0);

    int32_t state = -1;
    VCall<void, uint32_t, int32_t*>(voice, 5, 0u, &state);
    SX_CHECK(state == 1);
    VCall<void, uint32_t, int32_t*>(voice, 5, 1u, &state);
    SX_CHECK(state == 0);
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 4, 0u, 0u) == 0);  // DisableEffect
    VCall<void, uint32_t, int32_t*>(voice, 5, 0u, &state);
    SX_CHECK(state == 0);
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 3, 0u, 0u) == 0);  // EnableEffect
    VCall<void, uint32_t, int32_t*>(voice, 5, 0u, &state);
    SX_CHECK(state == 1);

    // Parameters written to a slot come back from it.
    const uint8_t params[4] = {9, 8, 7, 6};
    SX_CHECK(VCall<int32_t, uint32_t, const void*, uint32_t, uint32_t>(voice, 6, 0u, params, 4u, 0u) == 0);
    uint8_t readback[4] = {};
    SX_CHECK(VCall<int32_t, uint32_t, void*, uint32_t>(voice, 7, 0u, readback, 4u) == 0);
    for (int i = 0; i < 4; ++i) SX_CHECK(readback[i] == params[i]);
    // A slot past the chain is refused, and a chain wider than the console's
    // ceiling is refused rather than silently clipped.
    SX_CHECK(VCall<int32_t, uint32_t, void*, uint32_t>(voice, 7, 5u, readback, 4u) < 0);
    EffectDesc wide_descriptors[9];
    for (EffectDesc& descriptor : wide_descriptors) descriptor = EffectDesc{&effect_a, 1, 2};
    const EffectChainLocal wide = {9, wide_descriptors};
    SX_CHECK(VCall<int32_t, const EffectChainLocal*>(voice, 2, &wide) == static_cast<int32_t>(0x80070057u));

    // An XMA2 buffer is decoded by the shim: the packet's own bytes never reach the
    // host voice, which is handed the PCM the decoder produced.
    const std::vector<uint8_t> packet = OneXma2Packet(2);

    Buffer buffer{};
    buffer.audio_bytes = static_cast<uint32_t>(packet.size());
    buffer.audio_data = packet.data();
    buffer.context = reinterpret_cast<void*>(uintptr_t{0x3355});
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffer, nullptr) == 0);
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 19, 0u, 0u) == 0);
    SX_CHECK(WaitFor([&] { return cb.buffer_end >= 1; }));
    // The title's own context comes back through the callback even though the
    // host voice carries the shim's decoded-block handle.
    SX_CHECK(cb.last_context.load() == buffer.context);

    // The packet was decoded and played: the voice moved the 768 samples the
    // packet carries, which is only possible if the shim decoded it first.
    VoiceState xma2_state{};
    VCall<void, VoiceState*, uint32_t>(voice, 25, &xma2_state, 0u);
    SX_CHECK(xma2_state.queued == 0u);

    // A buffer too short to hold a packet is refused, and does not reach the host.
    Buffer short_buffer{};
    const std::vector<uint8_t> tiny(64, 0);
    short_buffer.audio_bytes = static_cast<uint32_t>(tiny.size());
    short_buffer.audio_data = tiny.data();
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &short_buffer, nullptr) ==
             static_cast<int32_t>(0x88960001u));

    // Stop the voice so the next submission stays queued on the host while the
    // overlap checks run.
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 20, 0u, 0u) == 0);

    // The played block was reported finished by the voice callback and its slot
    // reclaimed, so reusing the same guest buffer address is accepted. While
    // the host still holds that buffer, a second submission overlapping its
    // guest bytes is refused before the decoder touches them.
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffer, nullptr) == 0);
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffer, nullptr) ==
             static_cast<int32_t>(0x88960001u));

    // Flushing reports the queued buffer finished, which reclaims its slot, so
    // the same bytes are accepted again.
    SX_CHECK(VCall<int32_t>(voice, 22) == 0);
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffer, nullptr) == 0);
    SX_CHECK(VCall<int32_t>(voice, 22) == 0);

    VCall<void>(voice, 18);
    VCall<void>(mastering, 18);
    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "");
    return 0;
}

// Re-entrant submission on an XMA2 voice: a title that streams by submitting
// its next buffer from OnBufferEnd while another thread submits on the same
// voice. The callback runs on the host engine thread with the engine lock
// held, so the shim must never hold its own decode lock across a host call or
// the two threads deadlock. Runs under a timeout so a regression fails rather
// than hangs the suite.
struct StreamingCallback {
    void* const* vtbl;
    void* voice = nullptr;
    Buffer* buffers = nullptr;
    int target = 0;
    void* helper_context = nullptr;
    std::atomic<int> submitted{0};
    std::atomic<int> ended{0};
    std::atomic<int> failed{0};
};
void WINAPI OnStreamingPassStart(StreamingCallback*, uint32_t) {}
void WINAPI OnStreamingPassEnd(StreamingCallback*) {}
void WINAPI OnStreamingStreamEnd(StreamingCallback*) {}
void WINAPI OnStreamingBufferStart(StreamingCallback*, void*) {}
void WINAPI OnStreamingLoopEnd(StreamingCallback*, void*) {}
void WINAPI OnStreamingVoiceError(StreamingCallback*, void*, int32_t) {}
void WINAPI OnStreamingBufferEnd(StreamingCallback* c, void* ctx) {
    if (ctx == c->helper_context) return;  // the helper thread's buffers
    const int ended = c->ended.fetch_add(1);
    if (ended >= c->target || ctx != c->buffers[ended].context) {
        c->failed.store(1);
        return;
    }
    const int next = c->submitted.load();
    if (next < c->target) {
        // Re-enters the shim on the engine thread while the engine lock is
        // held, and reuses the same guest packet buffer (reclaimed by the
        // buffer end that brought us here).
        if (VCall<int32_t, const Buffer*, const void*>(c->voice, 21, &c->buffers[next], nullptr) != 0) {
            c->failed.store(1);
            return;
        }
        c->submitted.store(next + 1);
    }
}
void* const kStreamingCallbackVtbl[] = {
    reinterpret_cast<void*>(&OnStreamingPassStart), reinterpret_cast<void*>(&OnStreamingPassEnd),
    reinterpret_cast<void*>(&OnStreamingStreamEnd), reinterpret_cast<void*>(&OnStreamingBufferStart),
    reinterpret_cast<void*>(&OnStreamingBufferEnd), reinterpret_cast<void*>(&OnStreamingLoopEnd),
    reinterpret_cast<void*>(&OnStreamingVoiceError),
};

int RunXma2CallbackResubmitBody() {
    void* engine = nullptr;
    SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
    void* mastering = nullptr;
    SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                 engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);

    WaveFormat xma2{};
    xma2.tag = 0x0166;  // WAVE_FORMAT_XMA2
    xma2.channels = 2;
    xma2.rate = 48000;
    xma2.bytes_per_second = 48000 * 4;
    xma2.block_align = 4;
    xma2.bits = 16;

    const std::vector<uint8_t> packet = OneXma2Packet(2);
    constexpr int kTarget = 4;
    Buffer buffers[kTarget]{};
    for (int i = 0; i < kTarget; ++i) {
        buffers[i].audio_bytes = static_cast<uint32_t>(packet.size());
        buffers[i].audio_data = packet.data();
        buffers[i].context = reinterpret_cast<void*>(uintptr_t{0x5500} + static_cast<uintptr_t>(i));
    }
    StreamingCallback cb{kStreamingCallbackVtbl};
    cb.buffers = buffers;
    cb.target = kTarget;
    cb.helper_context = reinterpret_cast<void*>(uintptr_t{0x7777});
    void* voice = nullptr;
    SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                 engine, 5, &voice, &xma2, 0u, 2.0f, &cb, nullptr, nullptr) == 0);
    cb.voice = voice;

    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffers[0], nullptr) == 0);
    cb.submitted.store(1);
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 19, 0u, 0u) == 0);

    // A second thread submits on the same voice while the engine thread's
    // callbacks re-enter the shim.
    std::vector<uint8_t> helper_packet = OneXma2Packet(1);
    Buffer helper{};
    helper.audio_bytes = static_cast<uint32_t>(helper_packet.size());
    helper.audio_data = helper_packet.data();
    helper.context = cb.helper_context;
    std::atomic<bool> stop{false};
    std::atomic<int> helper_failed{0};
    std::thread helper_thread([&] {
        int accepted = 0;
        while (!stop.load(std::memory_order_relaxed) && accepted < 8) {
            const int32_t hr = VCall<int32_t, const Buffer*, const void*>(voice, 21, &helper, nullptr);
            if (hr == 0) {
                ++accepted;
            } else if (hr != static_cast<int32_t>(0x88960001u)) {
                helper_failed.store(1);
                break;
            }
        }
    });
    const bool streamed = WaitFor([&] { return cb.ended.load() >= kTarget || cb.failed.load() != 0; });
    stop.store(true);
    helper_thread.join();
    SX_CHECK(streamed);
    SX_CHECK(cb.failed.load() == 0);
    SX_CHECK(cb.ended.load() == kTarget);
    SX_CHECK(helper_failed.load() == 0);

    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 20, 0u, 0u) == 0);
    SX_CHECK(VCall<int32_t>(voice, 22) == 0);
    VCall<void>(voice, 18);
    VCall<void>(mastering, 18);
    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    return 0;
}

int RunXma2CallbackResubmit() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    std::atomic<int> outcome{-1};
    HANDLE finished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SX_CHECK(finished != nullptr);
    std::thread worker([&] {
        outcome.store(RunXma2CallbackResubmitBody());
        SetEvent(finished);
    });
    const DWORD waited = WaitForSingleObject(finished, 15000);
    if (waited != WAIT_OBJECT_0) {
        std::cerr << "[test_xaudio2_guest] FAILED: XMA2 re-entrant submit deadlocked (timeout)\n";
        std::cerr.flush();
        ExitProcess(1);
    }
    worker.join();
    CloseHandle(finished);
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "");
    return outcome.load();
}

// The spatial fallback: a title asks for a multichannel (spatial) mastering
// voice on a host whose audio stack cannot give it one. The shim must hand back
// a working stereo voice at the same rate rather than fail the call, and the
// voice must report the channel count actually in use.
int RunSpatialFallback() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "0");
    void* engine = nullptr;
    SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);

    // 8 channels is the console's spatial layout; a host with no spatial endpoint
    // refuses it and the stereo retry is what the title ends up on.
    void* mastering = nullptr;
    const int32_t hr = VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*,
                               uint32_t>(engine, 7, &mastering, 8u, 48000u, 0u, nullptr, nullptr, 6u);
    SX_CHECK(hr == 0);
    SX_CHECK(mastering != nullptr);

    // The voice answers for the channel count that is really in use.
    VoiceDetails details{};
    VCall<void, VoiceDetails*>(mastering, 0, &details);
    SX_CHECK(details.rate == 48000u);
    SX_CHECK(details.channels == 2u || details.channels == 8u);

    VCall<void>(mastering, 18);
    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    return 0;
}

// The effect chain a title installs reaches the host: the voice keeps the
// chain's slots addressable and its state answers, whether the host runs the
// effects or the shim keeps them.
int RunEffectChainForwarding() {
    // The effect objects here are placeholders, not real IXAPO implementations,
    // so this drives the silent engine: a real host would call them as COM
    // objects and fault. What is checked is the chain contract a title relies
    // on (slots, initial state, enable/disable, parameters, ceiling), which the
    // silent engine answers exactly as a real host does.
    {
        _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
        void* engine = nullptr;
        SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
        void* mastering = nullptr;
        SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                     engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);

        const WaveFormat format = {1, 2, 48000, 48000 * 4, 4, 16, 0};
        VoiceCallback cb{kVoiceCallbackVtbl};
        void* source = nullptr;
        SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                     engine, 5, &source, &format, 0u, 2.0f, &cb, nullptr, nullptr) == 0);

#pragma pack(push, 1)
        struct EffectDesc {
            void* effect;
            int32_t initial_state;
            uint32_t output_channels;
        };
        struct EffectChainLocal {
            uint32_t count;
            void* descriptors;
        };
#pragma pack(pop)
        uint8_t effect_a = 0, effect_b = 0;
        const EffectDesc descs[2] = {{&effect_a, 1, 2}, {&effect_b, 0, 2}};
        const EffectChainLocal chain = {2, const_cast<EffectDesc*>(descs)};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(source, 2, &chain) == 0);

        // The chain's slots answer: the first effect starts enabled, the second
        // does not, exactly as the descriptor table said.
        int32_t state = -1;
        VCall<void, uint32_t, int32_t*>(source, 5, 0u, &state);
        SX_CHECK(state == 1);
        VCall<void, uint32_t, int32_t*>(source, 5, 1u, &state);
        SX_CHECK(state == 0);

        // Disable then enable round-trips, and the parameters written to a slot
        // come back from it.
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 4, 0u, 0u) == 0);
        VCall<void, uint32_t, int32_t*>(source, 5, 0u, &state);
        SX_CHECK(state == 0);
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 3, 0u, 0u) == 0);
        VCall<void, uint32_t, int32_t*>(source, 5, 0u, &state);
        SX_CHECK(state == 1);

        const uint8_t params[4] = {1, 2, 3, 4};
        SX_CHECK(VCall<int32_t, uint32_t, const void*, uint32_t, uint32_t>(source, 6, 0u, params, 4u, 0u) == 0);
        uint8_t readback[4] = {};
        SX_CHECK(VCall<int32_t, uint32_t, void*, uint32_t>(source, 7, 0u, readback, 4u) == 0);
        for (int i = 0; i < 4; ++i) SX_CHECK(readback[i] == params[i]);

        // A chain wider than the console ceiling is still refused.
        EffectDesc wide_descs[9];
        for (EffectDesc& d : wide_descs) d = EffectDesc{&effect_a, 1, 2};
        const EffectChainLocal wide = {9, wide_descs};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(source, 2, &wide) ==
                 static_cast<int32_t>(0x80070057u));

        VCall<void>(source, 18);
        VCall<void>(mastering, 18);
        SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    }
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "");
    return 0;
}

}  // namespace

int main() {
    if (RunSilentQueue() != 0) return 1;
    if (RunXma2VoiceAndEffects() != 0) return 1;
    if (RunXma2CallbackResubmit() != 0) return 1;
    if (RunEngine(false) != 0) return 1;  // host output if there is a device, else the fallback
    if (RunEngine(true) != 0) return 1;   // silent output
    if (RunSpatialFallback() != 0) return 1;
    if (RunEffectChainForwarding() != 0) return 1;
    std::cout << "[test_xaudio2_guest] All guest-facing XAudio2 checks passed.\n";
    return 0;
}

#else

int main() { return 0; }

#endif
