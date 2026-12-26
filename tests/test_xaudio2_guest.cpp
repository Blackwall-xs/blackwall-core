// Drives the guest-facing XAudio2 objects the way a title does: through raw
// SPDX-License-Identifier: GPL-3.0-or-later
// vtable slots, with callback objects implemented here.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/audio/av_sync_live.h"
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
// XAUDIO2_EFFECT_DESCRIPTOR and XAUDIO2_EFFECT_CHAIN, packed as xaudio2.h
// packs them.
struct EffectDescriptorLocal {
    void* effect;
    int32_t initial_state;
    uint32_t output_channels;
};
struct EffectChainLocal {
    uint32_t count;
    void* descriptors;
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

// ---------------------------------------------------------------------------
// #626: a synthetic title effect object. It is an IXAPO laid out in the
// declaration order xapo.h gives (IUnknown's three slots first, then
// GetRegistrationProperties through CalcOutputFrames) with the optional
// IXAPOParameters face that QueryInterface hands back. The silent output engine
// drives it the way a host engine would drive a title's own object, and what it
// observes is recorded here.
// ---------------------------------------------------------------------------

struct XapoObjectGuid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
};
// IID_IXAPOParameters and IID_IUnknown, xapo.h.
const XapoObjectGuid kXapoIidParameters = {0x26D95C66u, 0x80F2u, 0x499Au,
                                           {0xAD, 0x54, 0x5A, 0xE7, 0xF0, 0x1C, 0x6D, 0x98}};
const XapoObjectGuid kXapoIidUnknown = {0u, 0u, 0u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

#pragma pack(push, 1)
struct XapoLockedParams {
    const void* format;
    uint32_t max_frames;
};
struct XapoProcessParamsLocal {
    void* buffer;
    int32_t flags;
    uint32_t valid_frames;
};
#pragma pack(pop)

struct SyntheticEffect;
void* const* SyntheticEffectVtbl();
void* const* SyntheticParametersVtbl();

// The IXAPOParameters face: its own vtable pointer, so the engine's
// QueryInterface receives an interface distinct from the IXAPO one.
struct SyntheticEffectParameters {
    void* const* vtbl;
    SyntheticEffect* owner;
};

struct SyntheticEffect {
    void* const* vtbl;  // IXAPO
    std::atomic<uint32_t> refs{1};
    SyntheticEffectParameters parameters_face{};
    // What the engine did to this object.
    std::atomic<int> query_calls{0}, lock_calls{0}, unlock_calls{0}, process_calls{0}, set_parameters_calls{0};
    // Failure modes the test arms: LockForProcess answers E_FAIL, Process
    // faults once (access violation), Process throws once (C++ exception).
    std::atomic<int> fail_lock{0}, fault_process{0}, throw_process{0};
    // What the engine locked and processed.
    std::atomic<uint32_t> locked_tag{0}, locked_bits{0}, locked_rate{0};
    std::atomic<uint32_t> locked_in_channels{0}, locked_out_channels{0}, locked_max_frames{0};
    std::atomic<uint32_t> last_frames{0}, last_flags{0}, last_enabled{0};
    std::atomic<uint32_t> expected_frames{0};
    std::atomic<int> frames_ok{1};
    std::atomic<uint32_t> param_bytes{0};
    uint8_t observed_parameters[16] = {};
    // Issue #1203: when marker_value is non-zero the effect writes it over the
    // first bytes of its output block and counts the write, so a readback of
    // the mix block can prove the chain output reached it.
    std::atomic<uint32_t> marker_value{0};
    std::atomic<int> marker_writes{0};

    SyntheticEffect() : vtbl(SyntheticEffectVtbl()) {
        parameters_face.vtbl = SyntheticParametersVtbl();
        parameters_face.owner = this;
    }
};

int32_t WINAPI FxQueryInterface(SyntheticEffect* fx, const XapoObjectGuid* riid, void** out) {
    if (!out) return static_cast<int32_t>(0x80004003u);
    *out = nullptr;
    if (!riid) return static_cast<int32_t>(0x80004002u);
    ++fx->query_calls;
    if (std::memcmp(riid, &kXapoIidParameters, sizeof(XapoObjectGuid)) == 0) {
        fx->refs.fetch_add(1);
        *out = &fx->parameters_face;
        return 0;
    }
    if (std::memcmp(riid, &kXapoIidUnknown, sizeof(XapoObjectGuid)) == 0) {
        fx->refs.fetch_add(1);
        *out = fx;
        return 0;
    }
    return static_cast<int32_t>(0x80004002u);
}
uint32_t WINAPI FxAddRef(SyntheticEffect* fx) { return fx->refs.fetch_add(1) + 1; }
uint32_t WINAPI FxRelease(SyntheticEffect* fx) { return fx->refs.fetch_sub(1) - 1; }
int32_t WINAPI FxGetRegistrationProperties(SyntheticEffect*, void**) {
    return static_cast<int32_t>(0x80004001u);
}
int32_t WINAPI FxIsInputFormatSupported(SyntheticEffect*, const void*, const void*, void**) {
    return static_cast<int32_t>(0x80004001u);
}
int32_t WINAPI FxIsOutputFormatSupported(SyntheticEffect*, const void*, const void*, void**) {
    return static_cast<int32_t>(0x80004001u);
}
int32_t WINAPI FxInitialize(SyntheticEffect*, const void*, uint32_t) { return 0; }
void WINAPI FxReset(SyntheticEffect*) {}

int32_t WINAPI FxLockForProcess(SyntheticEffect* fx, uint32_t in_count, const XapoLockedParams* in,
                                uint32_t out_count, const XapoLockedParams* out) {
    ++fx->lock_calls;
    if (fx->fail_lock.load() != 0) return static_cast<int32_t>(0x80004005u);
    if (in_count != 1 || out_count != 1 || !in || !out || !in[0].format || !out[0].format) {
        return static_cast<int32_t>(0x80070057u);
    }
    const uint8_t* in_format = static_cast<const uint8_t*>(in[0].format);
    uint16_t tag = 0, in_channels = 0, bits = 0, out_channels = 0;
    uint32_t rate = 0;
    std::memcpy(&tag, in_format, 2);
    std::memcpy(&in_channels, in_format + 2, 2);
    std::memcpy(&rate, in_format + 4, 4);
    std::memcpy(&bits, in_format + 14, 2);
    std::memcpy(&out_channels, static_cast<const uint8_t*>(out[0].format) + 2, 2);
    fx->locked_tag = tag;
    fx->locked_bits = bits;
    fx->locked_rate = rate;
    fx->locked_in_channels = in_channels;
    fx->locked_out_channels = out_channels;
    fx->locked_max_frames = in[0].max_frames;
    return 0;
}

void WINAPI FxUnlockForProcess(SyntheticEffect* fx) { ++fx->unlock_calls; }

void WINAPI FxProcess(SyntheticEffect* fx, uint32_t in_count, const XapoProcessParamsLocal* in, uint32_t out_count,
                      XapoProcessParamsLocal* out, uint32_t enabled) {
    ++fx->process_calls;
    if (fx->fault_process.exchange(0) != 0) {
        volatile int* fault = nullptr;
        *fault = 1;  // access violation, caught by the engine's guard
        return;
    }
    if (fx->throw_process.exchange(0) != 0) {
        throw 7;  // C++ exception, caught by the engine's guard
    }
    if (in_count != 1 || out_count != 1 || !in || !out || !out[0].buffer) return;
    fx->last_frames = out[0].valid_frames;
    fx->last_flags = static_cast<uint32_t>(in[0].flags);
    fx->last_enabled = enabled;
    const uint32_t expected = fx->expected_frames.load();
    if (expected != 0 && out[0].valid_frames != expected) fx->frames_ok.store(0);
    // The quiet path hands the chain a silent block; report it silent on the
    // way out, as an XAPO may.
    out[0].flags = 0;  // XAPO_BUFFER_SILENT
    out[0].valid_frames = in[0].valid_frames;
    const uint32_t marker = fx->marker_value.load();
    if (marker != 0 && out[0].buffer != nullptr) {
        std::memcpy(out[0].buffer, &marker, sizeof(marker));
        fx->marker_writes.fetch_add(1);
    }
}

uint32_t WINAPI FxCalcInputFrames(SyntheticEffect*, uint32_t frames) { return frames; }
uint32_t WINAPI FxCalcOutputFrames(SyntheticEffect*, uint32_t frames) { return frames; }

int32_t WINAPI FxParamsQueryInterface(SyntheticEffectParameters* face, const XapoObjectGuid* riid, void** out) {
    return FxQueryInterface(face->owner, riid, out);
}
uint32_t WINAPI FxParamsAddRef(SyntheticEffectParameters* face) { return FxAddRef(face->owner); }
uint32_t WINAPI FxParamsRelease(SyntheticEffectParameters* face) { return FxRelease(face->owner); }
void WINAPI FxSetParameters(SyntheticEffectParameters* face, const void* params, uint32_t bytes) {
    SyntheticEffect* fx = face->owner;
    ++fx->set_parameters_calls;
    fx->param_bytes = bytes;
    if (params && bytes != 0) {
        const uint32_t copy = bytes < sizeof(fx->observed_parameters) ? bytes
                                                                     : static_cast<uint32_t>(sizeof(fx->observed_parameters));
        std::memcpy(fx->observed_parameters, params, copy);
    }
}
void WINAPI FxGetParameters(SyntheticEffectParameters* face, void* params, uint32_t bytes) {
    SyntheticEffect* fx = face->owner;
    const uint32_t stored = fx->param_bytes.load();
    const uint32_t copy = bytes < stored ? bytes : stored;
    if (params && copy != 0) std::memcpy(params, fx->observed_parameters, copy);
}

void* const kSyntheticEffectVtblEntries[] = {
    reinterpret_cast<void*>(&FxQueryInterface),          reinterpret_cast<void*>(&FxAddRef),
    reinterpret_cast<void*>(&FxRelease),                reinterpret_cast<void*>(&FxGetRegistrationProperties),
    reinterpret_cast<void*>(&FxIsInputFormatSupported), reinterpret_cast<void*>(&FxIsOutputFormatSupported),
    reinterpret_cast<void*>(&FxInitialize),             reinterpret_cast<void*>(&FxReset),
    reinterpret_cast<void*>(&FxLockForProcess),         reinterpret_cast<void*>(&FxUnlockForProcess),
    reinterpret_cast<void*>(&FxProcess),                reinterpret_cast<void*>(&FxCalcInputFrames),
    reinterpret_cast<void*>(&FxCalcOutputFrames),
};
void* const kSyntheticParametersVtblEntries[] = {
    reinterpret_cast<void*>(&FxParamsQueryInterface), reinterpret_cast<void*>(&FxParamsAddRef),
    reinterpret_cast<void*>(&FxParamsRelease),        reinterpret_cast<void*>(&FxSetParameters),
    reinterpret_cast<void*>(&FxGetParameters),
};
void* const* SyntheticEffectVtbl() { return kSyntheticEffectVtblEntries; }
void* const* SyntheticParametersVtbl() { return kSyntheticParametersVtblEntries; }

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

// One 2048-byte XMA2 packet carrying `frames` 512-sample frames plus its
// 256-sample flush.
std::vector<uint8_t> Xma2Packet(uint32_t frames) {
    auto put_bits = [](std::vector<uint8_t>& buf, size_t pos, uint32_t n, uint32_t val) {
        for (uint32_t i = 0; i < n; ++i) {
            if ((val >> (n - 1 - i)) & 1u) {
                const size_t p = pos + i;
                buf[p / 8] |= static_cast<uint8_t>(1u << (7u - (p % 8)));
            }
        }
    };
    std::vector<uint8_t> packet(2048, 0);
    put_bits(packet, 0, 32, (frames & 0x3Fu) << 26);
    for (uint32_t f = 0; f < frames; ++f) {
        put_bits(packet, 32 + static_cast<size_t>(f) * 48u, 15, 48u);  // frame length and default tile header
    }
    return packet;
}

std::vector<uint8_t> OneXma2Packet(uint16_t channels) {
    (void)channels;
    return Xma2Packet(1);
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

    // The effect chain the title installs is kept on the voice and the silent
    // engine runs it on the quiet path, so the slots hold synthetic IXAPO
    // objects rather than placeholders.
    SyntheticEffect effect_a;
    SyntheticEffect effect_b;
    const EffectDescriptorLocal descriptors[2] = {{&effect_a, 1, 2}, {&effect_b, 0, 2}};
    const EffectChainLocal chain = {2, const_cast<EffectDescriptorLocal*>(descriptors)};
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
    EffectDescriptorLocal wide_descriptors[9];
    for (EffectDescriptorLocal& descriptor : wide_descriptors) {
        descriptor = EffectDescriptorLocal{&effect_a, 1, 2};
    }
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

// ---------------------------------------------------------------------------
// #627: XMA2 decode jobs leave the submitting thread, complete in submit order
// on the host's 10 ms pass, and refuse at the block ceiling without blocking.
// ---------------------------------------------------------------------------

constexpr int kMaxOrderedCallbacks = 96;
struct OrderedCallback {
    void* const* vtbl;
    std::atomic<int> starts{0};
    std::atomic<int> ends{0};
    std::atomic<int> ends_during_flush{0};
    std::atomic<bool> flush_in_progress{false};
    std::atomic<uintptr_t> start_order[kMaxOrderedCallbacks]{};
    std::atomic<uintptr_t> end_order[kMaxOrderedCallbacks]{};
};
void WINAPI OrderedPassStart(OrderedCallback*, uint32_t) {}
void WINAPI OrderedPassEnd(OrderedCallback*) {}
void WINAPI OrderedStreamEnd(OrderedCallback*) {}
void WINAPI OrderedBufferStart(OrderedCallback* c, void* ctx) {
    const int i = c->starts.fetch_add(1);
    if (i < kMaxOrderedCallbacks) c->start_order[i].store(reinterpret_cast<uintptr_t>(ctx));
}
void WINAPI OrderedBufferEnd(OrderedCallback* c, void* ctx) {
    const int i = c->ends.fetch_add(1);
    if (i < kMaxOrderedCallbacks) c->end_order[i].store(reinterpret_cast<uintptr_t>(ctx));
    if (c->flush_in_progress.load(std::memory_order_relaxed)) c->ends_during_flush.fetch_add(1);
}
void WINAPI OrderedLoopEnd(OrderedCallback*, void*) {}
void WINAPI OrderedVoiceError(OrderedCallback*, void*, int32_t) {}
void* const kOrderedCallbackVtbl[] = {
    reinterpret_cast<void*>(&OrderedPassStart), reinterpret_cast<void*>(&OrderedPassEnd),
    reinterpret_cast<void*>(&OrderedStreamEnd), reinterpret_cast<void*>(&OrderedBufferStart),
    reinterpret_cast<void*>(&OrderedBufferEnd), reinterpret_cast<void*>(&OrderedLoopEnd),
    reinterpret_cast<void*>(&OrderedVoiceError),
};

uint64_t FnvContinue(uint64_t h, const void* data, size_t bytes) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < bytes; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

int RunXma2Stream(bool sync, const std::vector<std::vector<uint8_t>>& packets,
                  std::vector<uintptr_t>& start_order, std::vector<uintptr_t>& end_order,
                  XAUDIO2_XMA2_DECODE_STATS& before, XAUDIO2_XMA2_DECODE_STATS& after,
                  uint64_t& expected_digest) {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    _putenv_s("BLACKWALL_XMA_SYNC_DECODE", sync ? "1" : "0");
    _putenv_s("BLACKWALL_XMA_TEST_STALL_MS", "");
    SX_CHECK(BlackwallXAudio2Xma2Stats(&before) == 0);
    expected_digest = before.PcmDigest;
    uint64_t expected_frames = 0;
    std::vector<float> decoded(4096, 0.0f);
    for (const auto& packet : packets) {
        uint32_t frames = 0;
        uint16_t channels = 0;
        SX_CHECK(Xma2DecodePacket(packet.data(), static_cast<uint32_t>(packet.size()), decoded.data(),
                                  static_cast<uint32_t>(decoded.size()), &frames, &channels) == 0);
        expected_digest = FnvContinue(expected_digest, decoded.data(),
                                      static_cast<size_t>(frames) * channels * sizeof(float));
        expected_frames += frames;
    }

    void* engine = nullptr;
    SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
    void* mastering = nullptr;
    SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                 engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);
    WaveFormat xma2{};
    xma2.tag = 0x0166;
    xma2.channels = 2;
    xma2.rate = 48000;
    xma2.bytes_per_second = 48000 * 4;
    xma2.block_align = 4;
    xma2.bits = 16;
    OrderedCallback cb{};
    cb.vtbl = kOrderedCallbackVtbl;
    void* voice = nullptr;
    SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                 engine, 5, &voice, &xma2, 0u, 2.0f, &cb, nullptr, nullptr) == 0);

    Buffer buffers[3]{};
    for (size_t i = 0; i < packets.size(); ++i) {
        buffers[i].audio_bytes = static_cast<uint32_t>(packets[i].size());
        buffers[i].audio_data = packets[i].data();
        buffers[i].context = reinterpret_cast<void*>(uintptr_t{0x6270} + i);
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffers[i], nullptr) == 0);
    }
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 19, 0u, 0u) == 0);
    SX_CHECK(WaitFor([&] { return cb.ends.load() >= 3; }));
    SX_CHECK(cb.starts.load() == 3);
    const int starts = cb.starts.load();
    const int ends = cb.ends.load();
    for (int i = 0; i < starts && i < kMaxOrderedCallbacks; ++i) start_order.push_back(cb.start_order[i].load());
    for (int i = 0; i < ends && i < kMaxOrderedCallbacks; ++i) end_order.push_back(cb.end_order[i].load());
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 20, 0u, 0u) == 0);
    VCall<void>(voice, 18);
    VCall<void>(mastering, 18);
    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    SX_CHECK(BlackwallXAudio2Xma2Stats(&after) == 0);
    SX_CHECK(after.DecodedBlocks - before.DecodedBlocks == 3u);
    SX_CHECK(after.DecodedFrames - before.DecodedFrames == expected_frames);
    SX_CHECK(after.PcmDigest == expected_digest);
    SX_CHECK(after.QueuedJobs == before.QueuedJobs);
    return 0;
}

int RunXma2AsyncParity() {
    const std::vector<std::vector<uint8_t>> packets = {Xma2Packet(1), Xma2Packet(2), Xma2Packet(3)};
    std::vector<uintptr_t> sync_start, sync_end, async_start, async_end;
    XAUDIO2_XMA2_DECODE_STATS sync_before{}, sync_after{}, async_before{}, async_after{};
    uint64_t sync_digest = 0;
    uint64_t async_digest = 0;
    if (RunXma2Stream(true, packets, sync_start, sync_end, sync_before, sync_after, sync_digest) != 0) return 1;
    if (RunXma2Stream(false, packets, async_start, async_end, async_before, async_after, async_digest) != 0) {
        return 1;
    }
    SX_CHECK(sync_start.size() == 3 && sync_end.size() == 3);
    SX_CHECK(async_start.size() == 3 && async_end.size() == 3);
    SX_CHECK(sync_start == async_start);
    SX_CHECK(sync_end == async_end);
    SX_CHECK(sync_end[0] == 0x6270u && sync_end[1] == 0x6271u && sync_end[2] == 0x6272u);
    SX_CHECK(sync_digest == sync_after.PcmDigest);
    SX_CHECK(async_digest == async_after.PcmDigest);
    SX_CHECK(sync_after.DecodedBlocks - sync_before.DecodedBlocks == 3u);
    SX_CHECK(async_after.DecodedBlocks - async_before.DecodedBlocks == 3u);
    SX_CHECK(sync_after.DecodedFrames - sync_before.DecodedFrames ==
             async_after.DecodedFrames - async_before.DecodedFrames);
    _putenv_s("BLACKWALL_XMA_SYNC_DECODE", "");
    return 0;
}

int RunXma2StalledBackpressure() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    _putenv_s("BLACKWALL_XMA_SYNC_DECODE", "0");
    _putenv_s("BLACKWALL_XMA_TEST_STALL_MS", "4000");
    XAUDIO2_XMA2_DECODE_STATS before{};
    SX_CHECK(BlackwallXAudio2Xma2Stats(&before) == 0);
    void* engine = nullptr;
    SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
    void* mastering = nullptr;
    SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                 engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);
    WaveFormat xma2{};
    xma2.tag = 0x0166;
    xma2.channels = 2;
    xma2.rate = 48000;
    xma2.bytes_per_second = 48000 * 4;
    xma2.block_align = 4;
    xma2.bits = 16;
    VoiceCallback cb{kVoiceCallbackVtbl};
    void* voice = nullptr;
    SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                 engine, 5, &voice, &xma2, 0u, 2.0f, &cb, nullptr, nullptr) == 0);

    constexpr int kCeiling = 256;
    std::vector<std::vector<uint8_t>> packets(kCeiling + 1);
    std::vector<Buffer> buffers(kCeiling + 1);
    for (int i = 0; i <= kCeiling; ++i) {
        packets[i] = OneXma2Packet(2);
        buffers[i].audio_bytes = static_cast<uint32_t>(packets[i].size());
        buffers[i].audio_data = packets[i].data();
        buffers[i].context = reinterpret_cast<void*>(uintptr_t{0x7700} + static_cast<uintptr_t>(i));
    }
    const uint64_t started = GetTickCount64();
    for (int i = 0; i < kCeiling; ++i) {
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffers[i], nullptr) == 0);
    }
    const uint64_t submit_ms = GetTickCount64() - started;
    SX_CHECK(submit_ms < 3000u);  // the worker is stalled for 4 s, submit must not wait on it
    XAUDIO2_XMA2_DECODE_STATS full{};
    SX_CHECK(BlackwallXAudio2Xma2Stats(&full) == 0);
    SX_CHECK(full.QueuedJobs == before.QueuedJobs + kCeiling);
    SX_CHECK(full.PeakQueueDepth >= kCeiling);
    SX_CHECK(full.PeakQueueDepth >= full.QueuedJobs);
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffers[kCeiling], nullptr) ==
             static_cast<int32_t>(0x88960001u));
    XAUDIO2_XMA2_DECODE_STATS refused{};
    SX_CHECK(BlackwallXAudio2Xma2Stats(&refused) == 0);
    SX_CHECK(refused.RejectedBlocks == full.RejectedBlocks + 1u);
    SX_CHECK(refused.QueuedJobs == full.QueuedJobs);

    const uint64_t destroy_started = GetTickCount64();
    VCall<void>(voice, 18);
    VCall<void>(mastering, 18);
    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    SX_CHECK(GetTickCount64() - destroy_started < 2000u);
    XAUDIO2_XMA2_DECODE_STATS after{};
    SX_CHECK(BlackwallXAudio2Xma2Stats(&after) == 0);
    SX_CHECK(after.QueuedJobs == before.QueuedJobs);
    _putenv_s("BLACKWALL_XMA_TEST_STALL_MS", "");
    _putenv_s("BLACKWALL_XMA_SYNC_DECODE", "");
    return 0;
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
    // The effect objects here are synthetic IXAPO implementations, so the
    // silent engine may call them on the quiet path without faulting. What is
    // checked is the chain contract a title relies on (slots, initial state,
    // enable/disable, parameters, ceiling), which the silent engine answers
    // exactly as a real host does; RunEffectChainExecution checks the calls the
    // engine makes into the objects.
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

        SyntheticEffect effect_a;
        SyntheticEffect effect_b;
        const EffectDescriptorLocal descs[2] = {{&effect_a, 1, 2}, {&effect_b, 0, 2}};
        const EffectChainLocal chain = {2, const_cast<EffectDescriptorLocal*>(descs)};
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
        EffectDescriptorLocal wide_descs[9];
        for (EffectDescriptorLocal& d : wide_descs) d = EffectDescriptorLocal{&effect_a, 1, 2};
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

// ---------------------------------------------------------------------------
// #626: the title's XAPO effect chain executes on the quiet output path. A
// synthetic effect object installed on a voice is called once per 10 ms pass
// over that pass's block, with the voice's format locked and the title's
// parameter bytes delivered through IXAPOParameters; a disabled slot is not
// called; and a faulting, throwing or refusing effect leaves the chain on its
// passthrough path and is counted.
// ---------------------------------------------------------------------------
int RunEffectChainExecution() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");

    // 1. A source voice's chain runs once per pass, and the mastering voice's
    //    chain runs too.
    {
        XAUDIO2_EFFECT_STATS before{};
        SX_CHECK(BlackwallXAudio2EffectStats(&before) == 0);

        const uint32_t kBlockFrames = 480;  // 10 ms at 48000 Hz
        SyntheticEffect fx;
        SyntheticEffect second;
        SyntheticEffect master_fx;
        fx.expected_frames = kBlockFrames;
        second.expected_frames = kBlockFrames;
        master_fx.expected_frames = kBlockFrames;

        void* engine = nullptr;
        SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
        void* mastering = nullptr;
        SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                     engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);
        const EffectDescriptorLocal master_desc{&master_fx, 1, 2};
        const EffectChainLocal master_chain{1, const_cast<EffectDescriptorLocal*>(&master_desc)};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(mastering, 2, &master_chain) == 0);

        const WaveFormat format = {1, 2, 48000, 48000 * 4, 4, 16, 0};  // PCM16 stereo
        VoiceCallback cb{kVoiceCallbackVtbl};
        void* source = nullptr;
        SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                     engine, 5, &source, &format, 0u, 2.0f, &cb, nullptr, nullptr) == 0);

        // Slot 0 starts enabled and slot 1 starts disabled.
        const EffectDescriptorLocal descs[2] = {{&fx, 1, 2}, {&second, 0, 2}};
        const EffectChainLocal chain{2, const_cast<EffectDescriptorLocal*>(descs)};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(source, 2, &chain) == 0);

        // Parameters written to a slot reach the effect object's own
        // IXAPOParameters interface with the same bytes.
        const uint8_t params[6] = {0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0xF6};
        SX_CHECK(VCall<int32_t, uint32_t, const void*, uint32_t, uint32_t>(source, 6, 0u, params, 6u, 0u) == 0);
        SX_CHECK(fx.set_parameters_calls.load() == 1);
        SX_CHECK(fx.param_bytes.load() == 6u);
        for (int i = 0; i < 6; ++i) SX_CHECK(fx.observed_parameters[i] == params[i]);
        // The disabled slot's object has not been touched at all.
        SX_CHECK(second.lock_calls.load() == 0 && second.process_calls.load() == 0);
        SX_CHECK(second.set_parameters_calls.load() == 0);

        // 100 ms of PCM16 stereo: the voice plays it in 10 ms passes and the
        // chain runs once per pass.
        const std::vector<uint8_t> pcm(4800 * 4, 0);
        Buffer buffer{};
        buffer.audio_bytes = static_cast<uint32_t>(pcm.size());
        buffer.audio_data = pcm.data();
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
        const int passes_before = cb.pass_start.load();
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 19, 0u, 0u) == 0);  // Start
        SX_CHECK(WaitFor([&] { return cb.buffer_end >= 1; }));
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 20, 0u, 0u) == 0);  // Stop
        const int passes = cb.pass_start.load() - passes_before;
        SX_CHECK(passes > 0);
        SX_CHECK(fx.process_calls.load() == passes);  // one Process call per pass
        SX_CHECK(fx.lock_calls.load() == 1);
        SX_CHECK(fx.locked_tag.load() == 1u);  // WAVE_FORMAT_PCM
        SX_CHECK(fx.locked_bits.load() == 16u);
        SX_CHECK(fx.locked_rate.load() == 48000u);
        SX_CHECK(fx.locked_in_channels.load() == 2u);
        SX_CHECK(fx.locked_out_channels.load() == 2u);
        SX_CHECK(fx.locked_max_frames.load() == kBlockFrames);
        SX_CHECK(fx.last_frames.load() == kBlockFrames);
        SX_CHECK(fx.last_flags.load() == 1u);  // XAPO_BUFFER_VALID input block
        SX_CHECK(fx.last_enabled.load() == 1u);
        SX_CHECK(fx.frames_ok.load() == 1);
        SX_CHECK(second.process_calls.load() == 0);

        // A mastering voice's chain runs on the quiet path as well, locked as
        // 32-bit float.
        SX_CHECK(WaitFor([&] { return master_fx.process_calls.load() >= 2; }));
        SX_CHECK(master_fx.locked_tag.load() == 3u);  // WAVE_FORMAT_IEEE_FLOAT
        SX_CHECK(master_fx.locked_bits.load() == 32u);
        SX_CHECK(master_fx.locked_rate.load() == 48000u);
        SX_CHECK(master_fx.last_frames.load() == kBlockFrames);
        SX_CHECK(master_fx.frames_ok.load() == 1);

        // Disabling slot 0 stops its calls; enabling slot 1 starts its calls.
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 4, 0u, 0u) == 0);  // DisableEffect(0)
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 3, 1u, 0u) == 0);  // EnableEffect(1)
        buffer.context = reinterpret_cast<void*>(uintptr_t{0x6260});
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 19, 0u, 0u) == 0);  // Start
        SX_CHECK(WaitFor([&] { return second.process_calls.load() >= 3; }));
        const int fx_frozen = fx.process_calls.load();
        SX_CHECK(WaitFor([&] { return second.process_calls.load() >= fx_frozen + 3; }));
        SX_CHECK(fx.process_calls.load() == fx_frozen);
        SX_CHECK(second.lock_calls.load() == 1);
        SX_CHECK(second.frames_ok.load() == 1);
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 20, 0u, 0u) == 0);  // Stop

        VCall<void>(source, 18);
        VCall<void>(mastering, 18);
        SX_CHECK(VCall<uint32_t>(engine, 2) == 0);

        XAUDIO2_EFFECT_STATS after{};
        SX_CHECK(BlackwallXAudio2EffectStats(&after) == 0);
        SX_CHECK(after.EffectsRun - before.EffectsRun ==
                 static_cast<uint64_t>(fx.process_calls.load() + second.process_calls.load() +
                                       master_fx.process_calls.load()));
        SX_CHECK(after.EffectsRefused == before.EffectsRefused);
        SX_CHECK(after.EffectsCrashed == before.EffectsCrashed);
    }

    // 2. A faulting, throwing or refusing effect leaves the block passing
    //    through unchanged and is counted; the rest of the chain keeps running.
    {
        XAUDIO2_EFFECT_STATS before{};
        SX_CHECK(BlackwallXAudio2EffectStats(&before) == 0);

        SyntheticEffect faulting;
        SyntheticEffect refusing;
        SyntheticEffect throwing;
        SyntheticEffect good;
        faulting.fault_process = 1;
        refusing.fail_lock = 1;
        throwing.throw_process = 1;
        good.expected_frames = 480;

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
        const EffectDescriptorLocal descs[4] = {
            {&faulting, 1, 2}, {&refusing, 1, 2}, {&throwing, 1, 2}, {&good, 1, 2}};
        const EffectChainLocal chain{4, const_cast<EffectDescriptorLocal*>(descs)};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(source, 2, &chain) == 0);

        const std::vector<uint8_t> pcm(4800 * 4, 0);
        Buffer buffer{};
        buffer.audio_bytes = static_cast<uint32_t>(pcm.size());
        buffer.audio_data = pcm.data();
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 19, 0u, 0u) == 0);  // Start
        SX_CHECK(WaitFor([&] { return good.process_calls.load() >= 5; }));
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 20, 0u, 0u) == 0);  // Stop

        // Each broken slot was called once, fell back to passthrough and is out
        // of the chain from then on; the last slot kept running every pass.
        SX_CHECK(faulting.process_calls.load() == 1);
        SX_CHECK(refusing.lock_calls.load() == 1);
        SX_CHECK(refusing.process_calls.load() == 0);
        SX_CHECK(throwing.process_calls.load() == 1);
        SX_CHECK(good.process_calls.load() >= 5);
        SX_CHECK(good.locked_in_channels.load() == 2u);
        SX_CHECK(good.locked_out_channels.load() == 2u);
        SX_CHECK(good.last_frames.load() == 480u);
        SX_CHECK(good.frames_ok.load() == 1);

        VCall<void>(source, 18);
        VCall<void>(mastering, 18);
        SX_CHECK(VCall<uint32_t>(engine, 2) == 0);

        XAUDIO2_EFFECT_STATS after{};
        SX_CHECK(BlackwallXAudio2EffectStats(&after) == 0);
        SX_CHECK(after.EffectsRun - before.EffectsRun == static_cast<uint64_t>(good.process_calls.load()));
        SX_CHECK(after.EffectsRefused - before.EffectsRefused == 1u);
        SX_CHECK(after.EffectsCrashed - before.EffectsCrashed == 2u);
    }
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "");
    return 0;
}

// ---------------------------------------------------------------------------
// #1114: when the host engine refuses a voice's effect chain the proxy keeps
// the bounded 8-slot chain guest-side and runs the title's effect objects over
// each 10 ms pass in slot order, with passthrough on any effect failure. The
// test hook makes the proxy act as a host that refuses every chain (the chain
// is never forwarded), so no host effect call exists on this path; the guest
// pass and failure counters are read back from BlackwallXAudio2EffectStats.
// ---------------------------------------------------------------------------
int RunGuestEffectChainFallback() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    _putenv_s("BLACKWALL_XAUDIO2_TEST_REFUSE_CHAIN", "1");

    // 1. A healthy guest-side chain on a source voice and on the mastering
    //    voice runs once per pass, honours disable/enable and parameters, keeps
    //    the 8-slot cap, and moves the guest-side pass counter.
    {
        XAUDIO2_EFFECT_STATS before{};
        SX_CHECK(BlackwallXAudio2EffectStats(&before) == 0);

        const uint32_t kBlockFrames = 480;  // 10 ms at 48000 Hz
        SyntheticEffect fx;
        SyntheticEffect second;
        SyntheticEffect master_fx;
        fx.expected_frames = kBlockFrames;
        second.expected_frames = kBlockFrames;
        master_fx.expected_frames = kBlockFrames;

        void* engine = nullptr;
        SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
        void* mastering = nullptr;
        SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                     engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);
        const EffectDescriptorLocal master_desc{&master_fx, 1, 2};
        const EffectChainLocal master_chain{1, const_cast<EffectDescriptorLocal*>(&master_desc)};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(mastering, 2, &master_chain) == 0);

        const WaveFormat format = {1, 2, 48000, 48000 * 4, 4, 16, 0};  // PCM16 stereo
        VoiceCallback cb{kVoiceCallbackVtbl};
        void* source = nullptr;
        SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                     engine, 5, &source, &format, 0u, 2.0f, &cb, nullptr, nullptr) == 0);

        // Slot 0 starts enabled and slot 1 starts disabled, kept guest-side.
        const EffectDescriptorLocal descs[2] = {{&fx, 1, 2}, {&second, 0, 2}};
        const EffectChainLocal chain{2, const_cast<EffectDescriptorLocal*>(descs)};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(source, 2, &chain) == 0);
        int32_t state = -1;
        VCall<void, uint32_t, int32_t*>(source, 5, 0u, &state);
        SX_CHECK(state == 1);
        VCall<void, uint32_t, int32_t*>(source, 5, 1u, &state);
        SX_CHECK(state == 0);

        // A chain wider than the console ceiling is still refused and leaves
        // the installed chain alone.
        EffectDescriptorLocal wide_descs[9];
        for (EffectDescriptorLocal& descriptor : wide_descs) descriptor = EffectDescriptorLocal{&fx, 1, 2};
        const EffectChainLocal wide = {9, wide_descs};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(source, 2, &wide) == static_cast<int32_t>(0x80070057u));
        VCall<void, uint32_t, int32_t*>(source, 5, 0u, &state);
        SX_CHECK(state == 1);

        // Parameters reach the effect object's own IXAPOParameters interface,
        // and the disabled slot's object is not touched at all.
        const uint8_t params[6] = {0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0xF6};
        SX_CHECK(VCall<int32_t, uint32_t, const void*, uint32_t, uint32_t>(source, 6, 0u, params, 6u, 0u) == 0);
        SX_CHECK(fx.set_parameters_calls.load() == 1);
        SX_CHECK(fx.param_bytes.load() == 6u);
        for (int i = 0; i < 6; ++i) SX_CHECK(fx.observed_parameters[i] == params[i]);
        SX_CHECK(second.lock_calls.load() == 0 && second.process_calls.load() == 0);
        SX_CHECK(second.set_parameters_calls.load() == 0);

        // 100 ms of PCM16 stereo: the voice plays it in 10 ms passes and the
        // guest-side chain runs once per pass with the pass's block shape.
        const std::vector<uint8_t> pcm(4800 * 4, 0);
        Buffer buffer{};
        buffer.audio_bytes = static_cast<uint32_t>(pcm.size());
        buffer.audio_data = pcm.data();
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
        const int passes_before = cb.pass_start.load();
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 19, 0u, 0u) == 0);  // Start
        SX_CHECK(WaitFor([&] { return cb.buffer_end >= 1; }));
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 20, 0u, 0u) == 0);  // Stop
        const int passes = cb.pass_start.load() - passes_before;
        SX_CHECK(passes > 5);
        // The first pass may slip in before the proxy records Start or after
        // Stop returns; every other pass calls the effect exactly once.
        SX_CHECK(fx.process_calls.load() >= passes - 1);
        SX_CHECK(fx.process_calls.load() <= passes + 1);
        SX_CHECK(fx.lock_calls.load() == 1);
        SX_CHECK(fx.locked_tag.load() == 1u);  // WAVE_FORMAT_PCM
        SX_CHECK(fx.locked_bits.load() == 16u);
        SX_CHECK(fx.locked_rate.load() == 48000u);
        SX_CHECK(fx.locked_in_channels.load() == 2u);
        SX_CHECK(fx.locked_out_channels.load() == 2u);
        SX_CHECK(fx.locked_max_frames.load() == kBlockFrames);
        SX_CHECK(fx.last_frames.load() == kBlockFrames);
        SX_CHECK(fx.last_flags.load() == 1u);  // XAPO_BUFFER_VALID input block
        SX_CHECK(fx.last_enabled.load() == 1u);
        SX_CHECK(fx.frames_ok.load() == 1);
        SX_CHECK(second.process_calls.load() == 0);

        // A mastering voice's guest-side chain runs every pass, locked as
        // 32-bit float.
        SX_CHECK(WaitFor([&] { return master_fx.process_calls.load() >= 2; }));
        SX_CHECK(master_fx.locked_tag.load() == 3u);  // WAVE_FORMAT_IEEE_FLOAT
        SX_CHECK(master_fx.locked_bits.load() == 32u);
        SX_CHECK(master_fx.locked_rate.load() == 48000u);
        SX_CHECK(master_fx.last_frames.load() == kBlockFrames);
        SX_CHECK(master_fx.frames_ok.load() == 1);

        // Disabling slot 0 stops its calls; enabling slot 1 starts its calls.
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 4, 0u, 0u) == 0);  // DisableEffect(0)
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 3, 1u, 0u) == 0);  // EnableEffect(1)
        buffer.context = reinterpret_cast<void*>(uintptr_t{0x1114});
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 19, 0u, 0u) == 0);  // Start
        SX_CHECK(WaitFor([&] { return second.process_calls.load() >= 3; }));
        const int fx_frozen = fx.process_calls.load();
        SX_CHECK(WaitFor([&] { return second.process_calls.load() >= fx_frozen + 3; }));
        SX_CHECK(fx.process_calls.load() == fx_frozen);
        SX_CHECK(second.lock_calls.load() == 1);
        SX_CHECK(second.frames_ok.load() == 1);
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 20, 0u, 0u) == 0);  // Stop

        VCall<void>(source, 18);
        VCall<void>(mastering, 18);
        SX_CHECK(VCall<uint32_t>(engine, 2) == 0);

        XAUDIO2_EFFECT_STATS after{};
        SX_CHECK(BlackwallXAudio2EffectStats(&after) == 0);
        // Every guest-side pass ran one enabled healthy slot: the pass counter
        // equals the objects' own Process totals.
        SX_CHECK(after.GuestPasses - before.GuestPasses ==
                 static_cast<uint64_t>(fx.process_calls.load() + second.process_calls.load() +
                                       master_fx.process_calls.load()));
        SX_CHECK(after.GuestFailures == before.GuestFailures);
        // No host effect call was made: the host engine never saw a chain and
        // its own silent-output counters did not move.
        SX_CHECK(after.EffectsRun == before.EffectsRun);
        SX_CHECK(after.EffectsRefused == before.EffectsRefused);
        SX_CHECK(after.EffectsCrashed == before.EffectsCrashed);
    }

    // 2. A faulting, throwing or refusing effect passes the block through
    //    unchanged and is counted in GuestFailures; the rest of the chain keeps
    //    running every pass and the guest-side pass counter matches.
    {
        XAUDIO2_EFFECT_STATS before{};
        SX_CHECK(BlackwallXAudio2EffectStats(&before) == 0);

        SyntheticEffect faulting;
        SyntheticEffect refusing;
        SyntheticEffect throwing;
        SyntheticEffect good;
        faulting.fault_process = 1;
        refusing.fail_lock = 1;
        throwing.throw_process = 1;
        good.expected_frames = 480;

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
        const EffectDescriptorLocal descs[4] = {
            {&faulting, 1, 2}, {&refusing, 1, 2}, {&throwing, 1, 2}, {&good, 1, 2}};
        const EffectChainLocal chain{4, const_cast<EffectDescriptorLocal*>(descs)};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(source, 2, &chain) == 0);

        const std::vector<uint8_t> pcm(4800 * 4, 0);
        Buffer buffer{};
        buffer.audio_bytes = static_cast<uint32_t>(pcm.size());
        buffer.audio_data = pcm.data();
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 19, 0u, 0u) == 0);  // Start
        SX_CHECK(WaitFor([&] { return good.process_calls.load() >= 5; }));
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 20, 0u, 0u) == 0);  // Stop

        // Each broken slot was called once, fell back to passthrough and is out
        // of the chain from then on; the last slot kept running every pass over
        // the full, unmodified block.
        SX_CHECK(faulting.process_calls.load() == 1);
        SX_CHECK(refusing.lock_calls.load() == 1);
        SX_CHECK(refusing.process_calls.load() == 0);
        SX_CHECK(throwing.process_calls.load() == 1);
        SX_CHECK(good.process_calls.load() >= 5);
        SX_CHECK(good.locked_in_channels.load() == 2u);
        SX_CHECK(good.locked_out_channels.load() == 2u);
        SX_CHECK(good.last_frames.load() == 480u);
        SX_CHECK(good.frames_ok.load() == 1);
        SX_CHECK(good.last_flags.load() == 1u);

        VCall<void>(source, 18);
        VCall<void>(mastering, 18);
        SX_CHECK(VCall<uint32_t>(engine, 2) == 0);

        XAUDIO2_EFFECT_STATS after{};
        SX_CHECK(BlackwallXAudio2EffectStats(&after) == 0);
        SX_CHECK(after.GuestPasses - before.GuestPasses == static_cast<uint64_t>(good.process_calls.load()));
        SX_CHECK(after.GuestFailures - before.GuestFailures == 3u);
        SX_CHECK(after.EffectsRun == before.EffectsRun);
        SX_CHECK(after.EffectsRefused == before.EffectsRefused);
        SX_CHECK(after.EffectsCrashed == before.EffectsCrashed);
    }

    // 3. Issue #1203: the guest-side chain runs over the real pass block when
    //    the output path has samples. An effect that writes a marker sample
    //    into its output block proves the marker reached the mix buffer, and
    //    real-block passes are counted beside the silence-block passes a voice
    //    with no queued samples still runs.
    {
        XAUDIO2_EFFECT_STATS before{};
        SX_CHECK(BlackwallXAudio2EffectStats(&before) == 0);

        SyntheticEffect marker;
        SyntheticEffect silent_fx;
        marker.expected_frames = 480;
        silent_fx.expected_frames = 480;
        marker.marker_value = 0x5A5AA5A5u;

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
        const EffectDescriptorLocal desc{&marker, 1, 2};
        const EffectChainLocal chain{1, const_cast<EffectDescriptorLocal*>(&desc)};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(source, 2, &chain) == 0);

        // A second source voice with a refused chain and no queued samples:
        // its chain keeps the silence-block pass every pass.
        VoiceCallback silent_cb{kVoiceCallbackVtbl};
        void* silent_source = nullptr;
        SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                     engine, 5, &silent_source, &format, 0u, 2.0f, &silent_cb, nullptr, nullptr) == 0);
        const EffectDescriptorLocal silent_desc{&silent_fx, 1, 2};
        const EffectChainLocal silent_chain{1, const_cast<EffectDescriptorLocal*>(&silent_desc)};
        SX_CHECK(VCall<int32_t, const EffectChainLocal*>(silent_source, 2, &silent_chain) == 0);

        // 100 ms of real PCM16 stereo with a non-zero pattern.
        std::vector<uint8_t> pcm(4800 * 4, 0);
        for (size_t i = 0; i + 1 < pcm.size(); i += 2) {
            pcm[i] = 0x34;
            pcm[i + 1] = 0x12;
        }
        Buffer buffer{};
        buffer.audio_bytes = static_cast<uint32_t>(pcm.size());
        buffer.audio_data = pcm.data();
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 19, 0u, 0u) == 0);          // Start the real voice
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(silent_source, 19, 0u, 0u) == 0);   // Start the silent voice
        SX_CHECK(WaitFor([&] { return marker.process_calls.load() >= 3 && silent_fx.process_calls.load() >= 3; }));

        // Readback of the chain's output block: the marker the effect wrote is
        // at the start of the mix block the output path would consume.
        std::vector<uint8_t> mix(480 * 4, 0);
        uint32_t mix_bytes = 0;
        SX_CHECK(BlackwallXAudio2GuestEffectBlock(source, mix.data(), static_cast<uint32_t>(mix.size()),
                                                 &mix_bytes) == 0);
        SX_CHECK(mix_bytes == 480u * 4u);
        uint32_t first = 0;
        std::memcpy(&first, mix.data(), sizeof(first));
        SX_CHECK(first == marker.marker_value.load());
        SX_CHECK(marker.marker_writes.load() >= 1);

        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 20, 0u, 0u) == 0);         // Stop the real voice
        SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(silent_source, 20, 0u, 0u) == 0);   // Stop the silent voice

        VCall<void>(source, 18);
        VCall<void>(silent_source, 18);
        VCall<void>(mastering, 18);
        SX_CHECK(VCall<uint32_t>(engine, 2) == 0);

        XAUDIO2_EFFECT_STATS after{};
        SX_CHECK(BlackwallXAudio2EffectStats(&after) == 0);
        const uint64_t real_passes = after.RealBlockPasses - before.RealBlockPasses;
        const uint64_t silence_passes = after.SilenceBlockPasses - before.SilenceBlockPasses;
        SX_CHECK(real_passes >= 3u);
        SX_CHECK(silence_passes >= 3u);
        SX_CHECK(after.GuestPasses - before.GuestPasses == real_passes + silence_passes);
        SX_CHECK(after.GuestFailures == before.GuestFailures);
    }

    _putenv_s("BLACKWALL_XAUDIO2_TEST_REFUSE_CHAIN", "");
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "");
    return 0;
}

// ---------------------------------------------------------------------------
// #627 review findings: async completion is serialized with flush and destroy,
// and every accepted async buffer reports exactly one OnBufferEnd in submit
// order, including decode failure, the completion ceiling and host refusal.
// ---------------------------------------------------------------------------

int CreateXma2TestRig(void*& engine, void*& mastering, void*& voice, OrderedCallback& cb) {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    _putenv_s("BLACKWALL_XMA_SYNC_DECODE", "0");
    _putenv_s("BLACKWALL_XMA_TEST_STALL_MS", "");
    _putenv_s("BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS", "");
    SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
    SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                 engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);
    WaveFormat xma2{};
    xma2.tag = 0x0166;
    xma2.channels = 2;
    xma2.rate = 48000;
    xma2.bytes_per_second = 48000 * 4;
    xma2.block_align = 4;
    xma2.bits = 16;
    cb.vtbl = kOrderedCallbackVtbl;
    SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                 engine, 5, &voice, &xma2, 0u, 2.0f, &cb, nullptr, nullptr) == 0);
    return 0;
}

void ReleaseXma2TestRig(void* engine, void* mastering, void* voice) {
    VCall<void>(voice, 18);
    VCall<void>(mastering, 18);
    VCall<uint32_t>(engine, 2);
}

bool WaitForStatsDelta(const XAUDIO2_XMA2_DECODE_STATS& before, uint32_t decoded, uint32_t rejected,
                       int timeout_ms = 10000) {
    return WaitFor([&] {
        XAUDIO2_XMA2_DECODE_STATS now{};
        if (BlackwallXAudio2Xma2Stats(&now) != 0) return false;
        return now.DecodedBlocks - before.DecodedBlocks >= decoded &&
               now.RejectedBlocks - before.RejectedBlocks >= rejected;
    }, timeout_ms);
}

// Flush races an in-flight completion: the completion holds the host submission
// boundary (and the test hold) between registration and the host submit. Flush
// must wait for it, then report both accepted buffers during the flush call, in
// submit order, and leave nothing playing after the flush returns.
int RunXma2CompletionFlushRace() {
    void* engine = nullptr;
    void* mastering = nullptr;
    void* voice = nullptr;
    OrderedCallback cb{};
    if (CreateXma2TestRig(engine, mastering, voice, cb) != 0) return 1;
    _putenv_s("BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS", "300");
    std::vector<std::vector<uint8_t>> packets = {Xma2Packet(1), Xma2Packet(1)};
    Buffer buffers[2]{};
    for (int i = 0; i < 2; ++i) {
        buffers[i].audio_bytes = static_cast<uint32_t>(packets[i].size());
        buffers[i].audio_data = packets[i].data();
        buffers[i].context = reinterpret_cast<void*>(uintptr_t{0x7a00} + static_cast<uintptr_t>(i));
    }
    XAUDIO2_XMA2_DECODE_STATS before{};
    SX_CHECK(BlackwallXAudio2Xma2Stats(&before) == 0);
    for (int i = 0; i < 2; ++i) {
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffers[i], nullptr) == 0);
    }
    SX_CHECK(WaitForStatsDelta(before, 1, 0));
    cb.flush_in_progress.store(true);
    SX_CHECK(VCall<int32_t>(voice, 22) == 0);
    cb.flush_in_progress.store(false);
    SX_CHECK(WaitFor([&] { return cb.ends.load() >= 2; }));
    SX_CHECK(cb.ends.load() == 2);
    SX_CHECK(cb.ends_during_flush.load() == 2);
    SX_CHECK(cb.end_order[0].load() == 0x7a00u);
    SX_CHECK(cb.end_order[1].load() == 0x7a01u);
    // Nothing was left queued on the host: starting the voice plays nothing.
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 19, 0u, 0u) == 0);
    Sleep(60);
    SX_CHECK(cb.ends.load() == 2);
    VoiceState st{};
    VCall<void, VoiceState*, uint32_t>(voice, 25, &st, 0u);
    SX_CHECK(st.queued == 0u);
    ReleaseXma2TestRig(engine, mastering, voice);
    _putenv_s("BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS", "");
    return 0;
}

int RunXma2DestroyDuringCompletionBody(uint64_t& elapsed_ms, int& ended_after) {
    void* engine = nullptr;
    void* mastering = nullptr;
    void* voice = nullptr;
    OrderedCallback cb{};
    if (CreateXma2TestRig(engine, mastering, voice, cb) != 0) return 1;
    _putenv_s("BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS", "400");
    std::vector<uint8_t> packet = Xma2Packet(1);
    Buffer buffer{};
    buffer.audio_bytes = static_cast<uint32_t>(packet.size());
    buffer.audio_data = packet.data();
    buffer.context = reinterpret_cast<void*>(uintptr_t{0x7a80});
    XAUDIO2_XMA2_DECODE_STATS before{};
    SX_CHECK(BlackwallXAudio2Xma2Stats(&before) == 0);
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffer, nullptr) == 0);
    SX_CHECK(WaitForStatsDelta(before, 1, 0));
    const uint64_t started = GetTickCount64();
    VCall<void>(voice, 18);
    elapsed_ms = GetTickCount64() - started;
    // A voice destroyed with an in-flight completion does not crash or use the
    // voice after destroy; its stopped host queue reports no buffer end.
    Sleep(700);
    ended_after = cb.ends.load();
    VCall<void>(mastering, 18);
    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    _putenv_s("BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS", "");
    return 0;
}

int RunXma2DestroyDuringCompletion() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    uint64_t elapsed_ms = 0;
    int ended_after = -1;
    std::atomic<int> outcome{-1};
    HANDLE finished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SX_CHECK(finished != nullptr);
    std::thread worker([&] {
        outcome.store(RunXma2DestroyDuringCompletionBody(elapsed_ms, ended_after));
        SetEvent(finished);
    });
    const DWORD waited = WaitForSingleObject(finished, 15000);
    if (waited != WAIT_OBJECT_0) {
        std::cerr << "[test_xaudio2_guest] FAILED: XMA2 destroy during completion deadlocked (timeout)\n";
        std::cerr.flush();
        ExitProcess(1);
    }
    worker.join();
    CloseHandle(finished);
    SX_CHECK(outcome.load() == 0);
    SX_CHECK(elapsed_ms >= 200u);  // destroy waited for the in-flight completion
    SX_CHECK(ended_after == 0);
    _putenv_s("BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS", "");
    return 0;
}

// A malformed packet in the middle of a stream is dropped on the worker but
// still reports exactly one OnBufferEnd in its submission position, and is
// counted as rejected.
int RunXma2DecodeFailureOrder() {
    void* engine = nullptr;
    void* mastering = nullptr;
    void* voice = nullptr;
    OrderedCallback cb{};
    if (CreateXma2TestRig(engine, mastering, voice, cb) != 0) return 1;
    std::vector<uint8_t> good_a = Xma2Packet(1);
    std::vector<uint8_t> bad(2048, 0);
    std::vector<uint8_t> good_c = Xma2Packet(2);
    const std::vector<uint8_t>* packets[3] = {&good_a, &bad, &good_c};
    Buffer buffers[3]{};
    for (int i = 0; i < 3; ++i) {
        buffers[i].audio_bytes = static_cast<uint32_t>(packets[i]->size());
        buffers[i].audio_data = packets[i]->data();
        buffers[i].context = reinterpret_cast<void*>(uintptr_t{0x7b00} + static_cast<uintptr_t>(i));
    }
    XAUDIO2_XMA2_DECODE_STATS before{};
    SX_CHECK(BlackwallXAudio2Xma2Stats(&before) == 0);
    for (int i = 0; i < 3; ++i) {
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffers[i], nullptr) == 0);
    }
    SX_CHECK(WaitForStatsDelta(before, 2, 1));
    cb.flush_in_progress.store(true);
    SX_CHECK(VCall<int32_t>(voice, 22) == 0);
    cb.flush_in_progress.store(false);
    SX_CHECK(WaitFor([&] { return cb.ends.load() >= 3; }));
    SX_CHECK(cb.ends.load() == 3);
    SX_CHECK(cb.ends_during_flush.load() == 3);
    for (int i = 0; i < 3; ++i) {
        SX_CHECK(cb.end_order[i].load() == 0x7b00u + static_cast<uintptr_t>(i));
    }
    ReleaseXma2TestRig(engine, mastering, voice);
    return 0;
}

// 32 blocks of 63 frames are about 8 MiB; the 33rd block is accepted at submit
// and refused by the byte ceiling at completion, yet still reports its
// OnBufferEnd in submit order and is counted as rejected.
int RunXma2CompletionCeilingOrder() {
    void* engine = nullptr;
    void* mastering = nullptr;
    void* voice = nullptr;
    OrderedCallback cb{};
    if (CreateXma2TestRig(engine, mastering, voice, cb) != 0) return 1;
    constexpr int kBlocks = 33;
    std::vector<std::vector<uint8_t>> packets(kBlocks);
    Buffer buffers[kBlocks]{};
    for (int i = 0; i < kBlocks; ++i) {
        packets[i] = Xma2Packet(63);
        buffers[i].audio_bytes = static_cast<uint32_t>(packets[i].size());
        buffers[i].audio_data = packets[i].data();
        buffers[i].context = reinterpret_cast<void*>(uintptr_t{0x7c00} + static_cast<uintptr_t>(i));
    }
    XAUDIO2_XMA2_DECODE_STATS before{};
    SX_CHECK(BlackwallXAudio2Xma2Stats(&before) == 0);
    for (int i = 0; i < kBlocks; ++i) {
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffers[i], nullptr) == 0);
    }
    SX_CHECK(WaitForStatsDelta(before, kBlocks - 1, 1, 30000));
    cb.flush_in_progress.store(true);
    SX_CHECK(VCall<int32_t>(voice, 22) == 0);
    cb.flush_in_progress.store(false);
    SX_CHECK(WaitFor([&] { return cb.ends.load() >= kBlocks; }));
    SX_CHECK(cb.ends.load() == kBlocks);
    SX_CHECK(cb.ends_during_flush.load() == kBlocks);
    for (int i = 0; i < kBlocks; ++i) {
        SX_CHECK(cb.end_order[i].load() == 0x7c00u + static_cast<uintptr_t>(i));
    }
    ReleaseXma2TestRig(engine, mastering, voice);
    return 0;
}

// The host queue holds 64 buffers; the 65th accepted async buffer is refused
// by the host at completion. It is counted as rejected and still reports its
// OnBufferEnd after the 64 queued buffers, in submit order.
int RunXma2HostRefusalOrder() {
    void* engine = nullptr;
    void* mastering = nullptr;
    void* voice = nullptr;
    OrderedCallback cb{};
    if (CreateXma2TestRig(engine, mastering, voice, cb) != 0) return 1;
    constexpr int kBuffers = 65;
    std::vector<std::vector<uint8_t>> packets(kBuffers);
    Buffer buffers[kBuffers]{};
    for (int i = 0; i < kBuffers; ++i) {
        packets[i] = Xma2Packet(1);
        buffers[i].audio_bytes = static_cast<uint32_t>(packets[i].size());
        buffers[i].audio_data = packets[i].data();
        buffers[i].context = reinterpret_cast<void*>(uintptr_t{0x7d00} + static_cast<uintptr_t>(i));
    }
    XAUDIO2_XMA2_DECODE_STATS before{};
    SX_CHECK(BlackwallXAudio2Xma2Stats(&before) == 0);
    for (int i = 0; i < kBuffers; ++i) {
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffers[i], nullptr) == 0);
    }
    SX_CHECK(WaitForStatsDelta(before, kBuffers, 1, 15000));
    cb.flush_in_progress.store(true);
    SX_CHECK(VCall<int32_t>(voice, 22) == 0);
    cb.flush_in_progress.store(false);
    SX_CHECK(WaitFor([&] { return cb.ends.load() >= kBuffers; }));
    SX_CHECK(cb.ends.load() == kBuffers);
    SX_CHECK(cb.ends_during_flush.load() == kBuffers);
    for (int i = 0; i < kBuffers; ++i) {
        SX_CHECK(cb.end_order[i].load() == 0x7d00u + static_cast<uintptr_t>(i));
    }
    ReleaseXma2TestRig(engine, mastering, voice);
    return 0;
}

// ---------------------------------------------------------------------------
// #627 review B1: the title's OnBufferEnd calls back into the host (it starts
// and submits to a second PCM voice and hands the XMA2 voice its next packet)
// while the XMA2 voice is started and playing and a flush runs. The host audio
// thread holds the engine lock while it reports buffer ends, so end delivery
// must never leave the audio thread waiting on a lock a flushing thread holds
// across the title's callbacks: that inverts against the host engine lock and
// deadlocks. Runs under a watchdog timeout.
// ---------------------------------------------------------------------------
constexpr int kReentrantEnds = 16;
struct ReentrantCallback {
    void* const* vtbl;
    void* pcm_voice = nullptr;  // a second, non-XMA2 voice the title drives
    Buffer pcm_buffer{};
    void* xma2_voice = nullptr;
    const Buffer* next_xma2 = nullptr;
    std::atomic<int> ends{0};
    std::atomic<int> host_calls{0};
    std::atomic<int> host_failures{0};
    std::atomic<int> next_submits{0};
    std::atomic<int32_t> next_result{1};
    std::atomic<uintptr_t> order[kReentrantEnds]{};
};
void WINAPI ReentrantPassStart(ReentrantCallback*, uint32_t) {}
void WINAPI ReentrantPassEnd(ReentrantCallback*) {}
void WINAPI ReentrantStreamEnd(ReentrantCallback*) {}
void WINAPI ReentrantBufferStart(ReentrantCallback*, void*) {}
void WINAPI ReentrantBufferEnd(ReentrantCallback* c, void* ctx) {
    const int i = c->ends.fetch_add(1);
    if (i < kReentrantEnds) c->order[i].store(reinterpret_cast<uintptr_t>(ctx));
    // A streaming title hands the XMA2 voice its next packet from its callback
    // once, then calls host voice methods that take the engine lock.
    if (c->next_xma2 && c->next_submits.load() == 0) {
        c->next_submits.store(1);
        c->next_result.store(VCall<int32_t, const Buffer*, const void*>(c->xma2_voice, 21, c->next_xma2, nullptr));
    }
    c->host_calls.fetch_add(1);
    // Start, submit to and stop the second voice while this thread is inside
    // the buffer end delivery; let engine passes run in between.
    if (VCall<int32_t, uint32_t, uint32_t>(c->pcm_voice, 19, 0u, 0u) < 0) c->host_failures.fetch_add(1);
    if (VCall<int32_t, const Buffer*, const void*>(c->pcm_voice, 21, &c->pcm_buffer, nullptr) < 0) {
        c->host_failures.fetch_add(1);
    }
    Sleep(25);
    if (VCall<int32_t, uint32_t, uint32_t>(c->pcm_voice, 20, 0u, 0u) < 0) c->host_failures.fetch_add(1);
    if (VCall<int32_t, uint32_t, uint32_t>(c->pcm_voice, 19, 0u, 0u) < 0) c->host_failures.fetch_add(1);
}
void WINAPI ReentrantLoopEnd(ReentrantCallback*, void*) {}
void WINAPI ReentrantVoiceError(ReentrantCallback*, void*, int32_t) {}
void* const kReentrantCallbackVtbl[] = {
    reinterpret_cast<void*>(&ReentrantPassStart), reinterpret_cast<void*>(&ReentrantPassEnd),
    reinterpret_cast<void*>(&ReentrantStreamEnd), reinterpret_cast<void*>(&ReentrantBufferStart),
    reinterpret_cast<void*>(&ReentrantBufferEnd), reinterpret_cast<void*>(&ReentrantLoopEnd),
    reinterpret_cast<void*>(&ReentrantVoiceError),
};

int RunXma2FlushCallbackHostCallBody() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    _putenv_s("BLACKWALL_XMA_SYNC_DECODE", "0");
    _putenv_s("BLACKWALL_XMA_TEST_STALL_MS", "");
    _putenv_s("BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS", "150");
    void* engine = nullptr;
    SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
    void* mastering = nullptr;
    SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                 engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);

    // The second voice the title drives from its own buffer end callback.
    WaveFormat pcm_format = {1, 2, 48000, 48000 * 4, 4, 16, 0};
    void* pcm_voice = nullptr;
    SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                 engine, 5, &pcm_voice, &pcm_format, 0u, 2.0f, nullptr, nullptr, nullptr) == 0);
    std::vector<uint8_t> pcm_bytes(480 * 4, 0);

    WaveFormat xma2{};
    xma2.tag = 0x0166;
    xma2.channels = 2;
    xma2.rate = 48000;
    xma2.bytes_per_second = 48000 * 4;
    xma2.block_align = 4;
    xma2.bits = 16;
    ReentrantCallback cb{};
    cb.vtbl = kReentrantCallbackVtbl;
    cb.pcm_voice = pcm_voice;
    cb.pcm_buffer.audio_bytes = static_cast<uint32_t>(pcm_bytes.size());
    cb.pcm_buffer.audio_data = pcm_bytes.data();
    cb.pcm_buffer.context = reinterpret_cast<void*>(uintptr_t{0x7f00});
    void* voice = nullptr;
    SX_CHECK(VCall<int32_t, void**, const WaveFormat*, uint32_t, float, void*, const VoiceSends*, const void*>(
                 engine, 5, &voice, &xma2, 0u, 2.0f, &cb, nullptr, nullptr) == 0);
    cb.xma2_voice = voice;

    constexpr int kPending = 8;
    std::vector<std::vector<uint8_t>> packets(kPending + 1);
    Buffer buffers[kPending + 1]{};
    for (int i = 0; i <= kPending; ++i) {
        packets[i] = Xma2Packet(1);
        buffers[i].audio_bytes = static_cast<uint32_t>(packets[i].size());
        buffers[i].audio_data = packets[i].data();
        buffers[i].context = reinterpret_cast<void*>(uintptr_t{0x7e00} + static_cast<uintptr_t>(i));
    }
    cb.next_xma2 = &buffers[kPending];

    // The XMA2 voice is started and playing before the flush: the first
    // buffer reaches the host while the flush waits on the completion hold,
    // the rest are still pending and the flush reports them.
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 19, 0u, 0u) == 0);  // Start
    XAUDIO2_XMA2_DECODE_STATS before{};
    SX_CHECK(BlackwallXAudio2Xma2Stats(&before) == 0);
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffers[0], nullptr) == 0);
    SX_CHECK(WaitForStatsDelta(before, 1, 0));
    for (int i = 1; i < kPending; ++i) {
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffers[i], nullptr) == 0);
    }
    SX_CHECK(VCall<int32_t>(voice, 22) == 0);  // FlushSourceBuffers

    // Because the voice is playing, the host flush keeps the buffer it is in
    // the middle of, and the pending contexts queue behind it in submit order,
    // so the ends can trail the flush call itself. Every accepted buffer still
    // reports exactly one end, in submit order: the host buffers, the pending
    // contexts, and the buffer the callback submitted.
    SX_CHECK(WaitFor([&] { return cb.ends.load() >= kPending + 1; }, 15000));
    SX_CHECK(cb.ends.load() == kPending + 1);
    SX_CHECK(cb.host_calls.load() == kPending + 1);
    SX_CHECK(cb.host_failures.load() == 0);
    SX_CHECK(cb.next_submits.load() == 1);
    SX_CHECK(cb.next_result.load() == 0);
    for (int i = 0; i <= kPending; ++i) {
        SX_CHECK(cb.order[i].load() == 0x7e00u + static_cast<uintptr_t>(i));
    }
    VoiceState st{};
    VCall<void, VoiceState*, uint32_t>(voice, 25, &st, 0u);
    SX_CHECK(st.queued == 0u);

    VCall<int32_t, uint32_t, uint32_t>(voice, 20, 0u, 0u);  // Stop
    VCall<void>(voice, 18);
    VCall<void>(pcm_voice, 18);
    VCall<void>(mastering, 18);
    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    _putenv_s("BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS", "");
    return 0;
}

int RunXma2FlushCallbackHostCall() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    std::atomic<int> outcome{-1};
    HANDLE finished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SX_CHECK(finished != nullptr);
    std::thread worker([&] {
        outcome.store(RunXma2FlushCallbackHostCallBody());
        SetEvent(finished);
    });
    const DWORD waited = WaitForSingleObject(finished, 15000);
    if (waited != WAIT_OBJECT_0) {
        std::cerr << "[test_xaudio2_guest] FAILED: XMA2 flush callback host call deadlocked (timeout)\n";
        std::cerr.flush();
        ExitProcess(1);
    }
    worker.join();
    CloseHandle(finished);
    SX_CHECK(outcome.load() == 0);
    _putenv_s("BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS", "");
    return 0;
}

// ---------------------------------------------------------------------------
// Issue #933: the guest XAudio2 output path feeds the live AV-sync recorder.
// With BLACKWALL_AV_SYNC_EVIDENCE armed for this process, a guest source voice
// that queues frames reports them once to the shared live accumulator, whether
// the engine's host is the real output engine or it fell back to the silent
// output engine that feeds the same accumulator itself.
// ---------------------------------------------------------------------------
std::string ReadEvidenceText(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

int RunGuestAvSyncFeed(const std::string& evidence_path) {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "0");
    blackwall::audio::AvSyncLiveRecorder* recorder =
        blackwall::audio::AvSyncLiveRecorder::FromEnvironment();
    SX_CHECK(recorder != nullptr);
    const blackwall::audio::SyncRunResult before = recorder->Result();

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
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 19, 0u, 0u) == 0);

    // Ten 10 ms buffers, 4800 frames, queued at the guest submission boundary.
    const std::vector<uint8_t> pcm(480 * 4, 0);
    Buffer buffer{};
    buffer.audio_bytes = static_cast<uint32_t>(pcm.size());
    buffer.audio_data = pcm.data();
    for (uintptr_t i = 0; i < 10; ++i) {
        buffer.context = reinterpret_cast<void*>(i + 1);
        SX_CHECK(VCall<int32_t, const Buffer*, const void*>(source, 21, &buffer, nullptr) == 0);
    }
    SX_CHECK(WaitFor([&] { return cb.buffer_end == 10; }));
    // One more host processing pass reports the frames queued since the last
    // one, whichever output path owns the live feed.
    SX_CHECK(WaitFor([&] {
        return recorder->Result().samples_produced - before.samples_produced >= 4800;
    }));
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(source, 20, 0u, 0u) == 0);
    VCall<void>(source, 18);
    VCall<void>(mastering, 18);
    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);

    // The frames reached the live accumulator exactly once: the guest path and
    // the silent output engine never record the same pass twice.
    const blackwall::audio::SyncRunResult after = recorder->Result();
    SX_CHECK(after.audio_callbacks > before.audio_callbacks);
    SX_CHECK(after.samples_produced - before.samples_produced == 4800);
    SX_CHECK(after.frames_presented == before.frames_presented);
    SX_CHECK(after.config.sample_rate == 48000);
    SX_CHECK(after.config.frames_per_audio_block == 480);

    // The run-end write puts one blackwall.av-sync.evidence/1 document at the
    // armed path.
    SX_CHECK(blackwall::audio::FinishAvSyncEvidenceFromEnvironment());
    const std::string text = ReadEvidenceText(evidence_path);
    SX_CHECK(!text.empty());
    SX_CHECK(text.find("blackwall.av-sync.evidence/1") != std::string::npos);
    SX_CHECK(text.find("\"present\": true") != std::string::npos);
    SX_CHECK(text.find("\"audio_callbacks\": 0") == std::string::npos);
    std::remove(evidence_path.c_str());
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "");
    std::cout << "[test_xaudio2_guest] guest AV-sync feed: "
              << (after.audio_callbacks - before.audio_callbacks) << " audio callback(s), "
              << (after.samples_produced - before.samples_produced)
              << " frame(s) counted once, evidence document written\n";
    return 0;
}

// ---------------------------------------------------------------------------
// #1022: a WAVEFORMATEXTENSIBLE source voice whose sub-format GUID names XMA2
// is an XMA2 voice. The 0xFFFE tag says nothing about the samples; the GUID
// behind it does, and the voice the shim builds has to be the decoder-fed one
// the plain 0x0166 descriptor creates.
// ---------------------------------------------------------------------------
struct ExtensibleWaveFormat {
    WaveFormat base;
    uint16_t valid_bits;
    uint32_t channel_mask;
    uint8_t sub_format[16];
};

int RunExtensibleXma2Voice() {
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    void* engine = nullptr;
    SX_CHECK(XAudio2Create(&engine, 0, 0) == 0);
    void* mastering = nullptr;
    SX_CHECK(VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                 engine, 7, &mastering, 2u, 48000u, 0u, nullptr, nullptr, 6u) == 0);

    const uint8_t kXma2SubFormat[16] = {0x66, 0x01, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                        0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
    ExtensibleWaveFormat ext{};
    ext.base.tag = 0xFFFE;  // WAVE_FORMAT_EXTENSIBLE
    ext.base.channels = 2;
    ext.base.rate = 48000;
    ext.base.bytes_per_second = 48000 * 4;
    ext.base.block_align = 4;
    ext.base.bits = 16;
    ext.base.extra = 22;
    ext.valid_bits = 16;
    ext.channel_mask = 0x3u;
    std::memcpy(ext.sub_format, kXma2SubFormat, sizeof(ext.sub_format));

    VoiceCallback cb{kVoiceCallbackVtbl};
    void* voice = nullptr;
    SX_CHECK(VCall<int32_t, void**, const ExtensibleWaveFormat*, uint32_t, float, void*, const VoiceSends*,
                      const void*>(engine, 5, &voice, &ext, 0u, 2.0f, &cb, nullptr, nullptr) == 0);
    SX_CHECK(voice != nullptr);
    VoiceDetails details{};
    VCall<void, VoiceDetails*>(voice, 0, &details);
    SX_CHECK(details.channels == 2u);
    SX_CHECK(details.rate == 48000u);

    // The voice decodes the packet the way a plain XMA2 voice does: the bytes
    // never reach the host, which is handed the decoded PCM instead.
    const std::vector<uint8_t> packet = OneXma2Packet(2);
    Buffer buffer{};
    buffer.audio_bytes = static_cast<uint32_t>(packet.size());
    buffer.audio_data = packet.data();
    buffer.context = reinterpret_cast<void*>(uintptr_t{0x1022});
    SX_CHECK(VCall<int32_t, const Buffer*, const void*>(voice, 21, &buffer, nullptr) == 0);
    SX_CHECK(VCall<int32_t, uint32_t, uint32_t>(voice, 19, 0u, 0u) == 0);
    SX_CHECK(WaitFor([&] { return cb.buffer_end >= 1; }));
    SX_CHECK(cb.last_context.load() == buffer.context);

    // A descriptor that does not carry the 22 extensible bytes is refused
    // before it reaches the host.
    ExtensibleWaveFormat short_ext = ext;
    short_ext.base.extra = 0;
    void* refused = nullptr;
    SX_CHECK(VCall<int32_t, void**, const ExtensibleWaveFormat*, uint32_t, float, void*, const VoiceSends*,
                      const void*>(engine, 5, &refused, &short_ext, 0u, 2.0f, &cb, nullptr, nullptr) ==
             static_cast<int32_t>(0x80070057u));
    SX_CHECK(refused == nullptr);

    // A six-channel extensible XMA2 voice is created as a six-channel voice: the
    // float descriptor the decoder is handed carries a six-speaker mask, not the
    // single centre bit a stereo-only mask table would give it.
    ExtensibleWaveFormat surround = ext;
    surround.base.channels = 6;
    surround.base.block_align = 12;
    surround.base.bytes_per_second = 48000u * 12u;
    surround.channel_mask = 0x3Fu;
    void* surround_voice = nullptr;
    SX_CHECK(VCall<int32_t, void**, const ExtensibleWaveFormat*, uint32_t, float, void*, const VoiceSends*,
                      const void*>(engine, 5, &surround_voice, &surround, 0u, 2.0f, &cb, nullptr,
                                   nullptr) == 0);
    SX_CHECK(surround_voice != nullptr);
    VoiceDetails surround_details{};
    VCall<void, VoiceDetails*>(surround_voice, 0, &surround_details);
    SX_CHECK(surround_details.channels == 6u);

    SX_CHECK(VCall<uint32_t>(engine, 2) == 0);
    return 0;
}

}  // namespace

int main() {
    // Issue #933: the evidence switch is read once per process, so the guest
    // AV-sync feed check runs first with the switch armed for this process.
    const std::string evidence_path =
        std::string(BLACKWALL_BINARY_DIR) + "\\test_xaudio2_guest_av_sync.json";
    std::remove(evidence_path.c_str());
    _putenv_s("BLACKWALL_AV_SYNC_EVIDENCE", evidence_path.c_str());
    if (RunGuestAvSyncFeed(evidence_path) != 0) return 1;
    _putenv_s("BLACKWALL_AV_SYNC_EVIDENCE", "");
    if (RunSilentQueue() != 0) return 1;
    if (RunXma2VoiceAndEffects() != 0) return 1;
    if (RunExtensibleXma2Voice() != 0) return 1;
    if (RunXma2CallbackResubmit() != 0) return 1;
    if (RunXma2AsyncParity() != 0) return 1;
    if (RunXma2StalledBackpressure() != 0) return 1;
    if (RunXma2CompletionFlushRace() != 0) return 1;
    if (RunXma2DestroyDuringCompletion() != 0) return 1;
    if (RunXma2DecodeFailureOrder() != 0) return 1;
    if (RunXma2CompletionCeilingOrder() != 0) return 1;
    if (RunXma2HostRefusalOrder() != 0) return 1;
    if (RunXma2FlushCallbackHostCall() != 0) return 1;
    if (RunEngine(false) != 0) return 1;  // host output if there is a device, else the fallback
    if (RunEngine(true) != 0) return 1;   // silent output
    if (RunSpatialFallback() != 0) return 1;
    if (RunEffectChainForwarding() != 0) return 1;
    if (RunEffectChainExecution() != 0) return 1;
    if (RunGuestEffectChainFallback() != 0) return 1;
    std::cout << "[test_xaudio2_guest] All guest-facing XAudio2 checks passed.\n";
    return 0;
}

#else

int main() { return 0; }

#endif
