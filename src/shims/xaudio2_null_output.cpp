// Silent XAudio2 output for hosts without an audio device.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Objects with the vtable shapes of the host's IXAudio2 and voices, so the
// guest-facing proxies in xaudio2_guest.cpp can sit on top of them unchanged.
// Source voices consume their queued buffers in real time, in 10 ms steps like
// the real engine, and report progress through the voice callbacks. No sample
// is read or mixed.
#include "blackwall/audio/av_sync_live.h"
#include "blackwall/audio/rate_stretcher.h"
#include "blackwall/audio/xaudio2_abi.h"
#include "blackwall/core/thread_placement.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>

namespace {

constexpr int32_t kOk = 0;
constexpr int32_t kInvalidArg = static_cast<int32_t>(0x80070057u);
constexpr uint32_t kEndOfStream = 0x40;   // XAUDIO2_END_OF_STREAM
constexpr uint32_t kLoopInfinite = 255;   // XAUDIO2_LOOP_INFINITE
// The console engine's ceiling on one voice's effect chain, and the ceilings one
// pass of the quiet path holds a block and its channel count to. A 10 ms pass at
// 48 kHz is the voice's own rate divided by 100 frames.
constexpr uint32_t kMaxEffectSlots = 8;
constexpr uint32_t kMaxEffectBlockFrames = 4096;
constexpr uint32_t kMaxEffectChannels = 8;
constexpr uint16_t kWaveFormatPcm = 1;
constexpr uint16_t kWaveFormatIeeeFloat = 3;

// IXAPO methods, in the declaration order xapo.h gives them with IUnknown's
// three slots first. The effect object is the title's own implementation, read
// through its vtable the way this module reads every other guest interface.
constexpr int kXapoQueryInterface = 0;
constexpr int kXapoRelease = 2;
constexpr int kXapoLockForProcess = 8;
constexpr int kXapoUnlockForProcess = 9;
constexpr int kXapoProcess = 10;
// IXAPOParameters, the optional interface QueryInterface hands back for its own
// IID: SetParameters is slot 3 after IUnknown.
constexpr int kXapoParametersSet = 3;
constexpr int32_t kXapoBufferValid = 1;  // XAPO_BUFFER_VALID

struct XapoGuid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
};
// IID_IXAPOParameters, xapo.h.
const XapoGuid kIidXapoParameters = {0x26D95C66u, 0x80F2u, 0x499Au,
                                     {0xAD, 0x54, 0x5A, 0xE7, 0xF0, 0x1C, 0x6D, 0x98}};

// The structs a locked effect reads, as xapo.h packs them (1-byte packing there
// as well) and the 18-byte WAVEFORMATEX its LockForProcess receives.
#pragma pack(push, 1)
struct EffectLockedParams {
    const void* format;
    uint32_t max_frames;
};
struct EffectProcessParams {
    void* buffer;
    int32_t buffer_flags;
    uint32_t valid_frames;
};
struct EffectWaveFormat {
    uint16_t format_tag;
    uint16_t channels;
    uint32_t sample_rate;
    uint32_t avg_bytes_per_second;
    uint16_t block_align;
    uint16_t bits_per_sample;
    uint16_t extra_size;
};
#pragma pack(pop)

// Process-wide counters of the effect calls the quiet path made, read back
// through BlackwallXAudio2EffectStats.
std::atomic<uint64_t> g_effect_runs{0};
std::atomic<uint64_t> g_effect_refusals{0};
std::atomic<uint64_t> g_effect_crashes{0};
// Issue #1203: passes of an effect chain over the real block a voice played
// versus passes over a block of silence, counted apart so the two cannot be
// confused. The guest-side fallback adds its own pair in BlackwallXAudio2EffectStats.
std::atomic<uint64_t> g_effect_real_blocks{0};
std::atomic<uint64_t> g_effect_silence_blocks{0};

// Issue #768: process-wide record of the silent output fallback. Every null
// engine created here is one fallback (the host engine create failed, the
// mastering voice fell back, or the switch forced silence); the boot report
// and diagnose read the flag and counter back through
// BlackwallXAudio2SilentOutputStats.
std::atomic<uint64_t> g_silent_fallbacks{0};
std::atomic<uint32_t> g_silent_fallback{0};

template <typename Ret, typename... Args>
Ret VCall(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = Ret (WINAPI*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

// Layouts from xaudio2.h (1-byte packing there as well).
#pragma pack(push, 1)
struct Buffer {
    uint32_t flags;
    uint32_t audio_bytes;
    const uint8_t* audio_data;
    uint32_t play_begin;
    uint32_t play_length;
    uint32_t loop_begin;
    uint32_t loop_length;
    uint32_t loop_count;
    void* context;
};
struct VoiceState {
    void* current_buffer_context;
    uint32_t buffers_queued;
    uint64_t samples_played;
};
struct VoiceDetails {
    uint32_t creation_flags;
    uint32_t active_flags;
    uint32_t input_channels;
    uint32_t input_sample_rate;
};
#pragma pack(pop)

struct NullEngine;

struct NullVoice {
    void* const* vtbl;
    NullEngine* engine = nullptr;
    bool is_source = false;
    void* callback = nullptr;  // IXAudio2VoiceCallback, may be null
    uint32_t flags = 0;
    uint32_t channels = 2;
    uint32_t rate = 48000;
    uint32_t block_align = 4;
    // The creation format the chain's effects are locked with: 16-bit PCM for a
    // PCM16 voice, 32-bit IEEE float for a float or decoder-fed stream and for
    // the submix and mastering voices, which mix in float.
    uint16_t format_tag = kWaveFormatIeeeFloat;
    uint16_t bits_per_sample = 32;
    float volume = 1.0f;
    float frequency_ratio = 1.0f;
    bool started = false;
    std::deque<Buffer> queue;
    bool front_started = false;
    uint64_t front_pos = 0;      // next frame of the front buffer
    uint32_t front_loops_left = 0;
    uint64_t samples_played = 0;
    // Issue #619: frames queued by the title, for the live sync feed pass.
    uint64_t samples_submitted = 0;
    // Effect-chain state, so the guest-facing proxy sees the same answers from
    // the silent engine as from a real host: one entry per chain slot with the
    // title's effect object, the enable flag, the output channel count, the
    // parameter bytes the title last wrote, and whether the slot's own
    // LockForProcess succeeded or a call into it failed.
    struct EffectSlot {
        void* effect = nullptr;  // the title's IXAPO object
        bool enabled = true;
        uint32_t output_channels = 2;
        std::vector<uint8_t> parameters;
        bool locked = false;  // LockForProcess succeeded for this voice's format
        bool failed = false;  // a call failed: the slot stays out of the chain from now on
    };
    std::vector<EffectSlot> effects;
    // Issue #1203: the real samples this voice consumed in the last 10 ms pass,
    // in the voice's creation format. ProcessVoice fills it from the front
    // queued buffer, ProcessEffects runs the chain over it and writes the
    // chain's output back into it, so it is the mix block the output path
    // would consume instead of a discarded block of silence. Empty when no
    // samples exist for the pass (the silence-block fallback).
    std::vector<uint8_t> pass_block;
};

struct NullEngine {
    void* const* vtbl;
    std::atomic<uint32_t> refs{1};
    // Held while callbacks run; a callback may submit buffers.
    std::recursive_mutex mu;
    std::vector<NullVoice*> voices;
    std::vector<void*> callbacks;  // IXAudio2EngineCallback
    bool running = true;
    HANDLE thread = nullptr;
    HANDLE stop = nullptr;
    // F61: adaptive rate-stretching. `stretch_ratio` is the ratio the last
    // measurement answered and every source voice consumes at; written by the
    // engine thread between passes and read under `mu` inside one.
    blackwall::audio::RateStretcher stretcher;
    double stretch_ratio = 1.0;
    bool stretch_enabled = false;
    // Issue #619: the primary started source voice and the frames already
    // reported to the live sync feed. Null while the feed is off.
    NullVoice* feed_voice = nullptr;
    uint64_t feed_reported = 0;
};

// Issue #619: the shared steady clock the live audio and video sync feed
// samples, the same clock the present pacer reads by default.
int64_t SteadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// The frames a buffer plays, and the region it repeats while loops remain.
struct Region {
    uint64_t play_begin, play_end, loop_begin, loop_end;
};
Region RegionOf(const NullVoice& v, const Buffer& b) {
    const uint64_t total = v.block_align ? b.audio_bytes / v.block_align : 0;
    Region r{};
    r.play_begin = b.play_begin < total ? b.play_begin : total;
    r.play_end = b.play_length != 0 && r.play_begin + b.play_length < total ? r.play_begin + b.play_length : total;
    r.loop_begin = b.loop_begin < r.play_end ? b.loop_begin : r.play_end;
    r.loop_end = b.loop_length != 0 && r.loop_begin + b.loop_length < r.play_end ? r.loop_begin + b.loop_length
                                                                              : r.play_end;
    return r;
}

// One processing pass of a started source voice. Engine lock held.
void ProcessVoice(NullVoice& v, uint32_t quantum_ms) {
    // Issue #1203: start the pass with an empty pass block. The frames this
    // pass consumes from the queued buffer are kept here as the real block the
    // effect chain runs over (ProcessEffects copies them in and writes the
    // chain output back); a pass with no queued samples leaves it empty and
    // the chain keeps the silence-block fallback.
    v.pass_block.clear();
    // F61: the voice consumes at its own rate stretched by the engine's
    // adaptive ratio, which is what walks the queue depth back to the target.
    const double rate = static_cast<double>(v.rate) * static_cast<double>(v.frequency_ratio) *
                        v.engine->stretch_ratio;
    uint64_t remaining = static_cast<uint64_t>(rate * quantum_ms / 1000);
    if (v.callback) {
        const uint32_t needed = v.queue.empty() ? static_cast<uint32_t>(remaining * v.block_align) : 0;
        VCall<void, uint32_t>(v.callback, 0, needed);
    }
    while (remaining > 0 && !v.queue.empty()) {
        Buffer b = v.queue.front();
        if (!v.front_started) {
            v.front_started = true;
            v.front_pos = RegionOf(v, b).play_begin;
            v.front_loops_left = b.loop_count;
            if (v.callback) VCall<void, void*>(v.callback, 3, b.context);
            if (v.queue.empty()) break;  // flushed from the callback
        }
        const Region r = RegionOf(v, b);
        const bool looping = v.front_loops_left != 0 && r.loop_end > r.loop_begin;
        const uint64_t target = looping ? r.loop_end : r.play_end;
        const uint64_t left = target > v.front_pos ? target - v.front_pos : 0;
        const uint64_t take = left < remaining ? left : remaining;
        // Issue #1203: keep the real frames this pass consumes, bounded by the
        // chain's block ceiling and by the buffer the title submitted.
        const size_t max_block_bytes = static_cast<size_t>(kMaxEffectBlockFrames) * v.block_align;
        if (v.block_align != 0 && b.audio_data != nullptr && v.pass_block.size() < max_block_bytes) {
            const size_t offset = static_cast<size_t>(v.front_pos) * v.block_align;
            size_t bytes = static_cast<size_t>(take) * v.block_align;
            if (offset < b.audio_bytes) {
                if (bytes > b.audio_bytes - offset) bytes = b.audio_bytes - offset;
                if (v.pass_block.size() + bytes > max_block_bytes) bytes = max_block_bytes - v.pass_block.size();
                v.pass_block.insert(v.pass_block.end(), b.audio_data + offset, b.audio_data + offset + bytes);
            }
        }
        v.front_pos += take;
        v.samples_played += take;
        remaining -= take;
        if (v.front_pos < target) break;
        if (looping) {
            if (v.front_loops_left != kLoopInfinite) --v.front_loops_left;
            v.front_pos = r.loop_begin;
            if (v.callback) VCall<void, void*>(v.callback, 5, b.context);
            continue;
        }
        b.flags = v.queue.front().flags;  // Discontinuity may have marked it meanwhile
        v.queue.pop_front();
        v.front_started = false;
        if (v.callback) VCall<void, void*>(v.callback, 4, b.context);
        if ((b.flags & kEndOfStream) != 0) {
            v.samples_played = 0;  // counted per stream
            if (v.callback) VCall<void>(v.callback, 2);
        }
    }
    if (v.callback) VCall<void>(v.callback, 1);
}

// The latency the queues of one voice still hold, in milliseconds of that
// voice's own clock: the front buffer's unplayed span (a loop region counted
// once) plus every buffer behind it. A voice that is not started holds no
// latency the engine can act on.
double QueuedLatencyMs(const NullVoice& v) {
    if (!v.started || v.queue.empty() || v.rate == 0) return 0.0;
    double frames = 0.0;
    for (size_t i = 0; i < v.queue.size(); ++i) {
        const Region r = RegionOf(v, v.queue[i]);
        if (i == 0 && v.front_started) {
            // The front buffer counts only what is still ahead of the play
            // head; a loop it is inside counts its remaining span once, since
            // a loop repeats content rather than adding queued latency.
            frames += static_cast<double>(r.play_end > v.front_pos ? r.play_end - v.front_pos : 0);
        } else {
            frames += static_cast<double>(r.play_end > r.play_begin ? r.play_end - r.play_begin : 0);
        }
    }
    return frames * 1000.0 / static_cast<double>(v.rate);
}

// Calls one method of the title's effect object. Scalars only: MSVC refuses
// `__try` in a frame that owns anything with a destructor (C2712), so the vtable
// lookup and the call live here and the caller keeps the state. The vtable read
// is inside the guard too, because a title that installed something that is not
// an object pointer is one of the failures this has to survive.
uint64_t GuardedEffectInvoke(void* object, int slot, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4,
                             uintptr_t a5, int* faulted) {
    *faulted = 0;
    uint64_t result = 0;
#if defined(_MSC_VER)
    __try {
        void** vtable = *reinterpret_cast<void***>(object);
        using Fn = uint64_t(WINAPI*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
        result = reinterpret_cast<Fn>(vtable[slot])(object, a1, a2, a3, a4, a5);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *faulted = 1;
        result = 0;
    }
#else
    (void)object;
    (void)slot;
    (void)a1;
    (void)a2;
    (void)a3;
    (void)a4;
    (void)a5;
    *faulted = 1;
#endif
    return result;
}

// One guarded call into a title's effect object. A fault is caught by the
// structured-exception frame above and a C++ exception thrown by the title's
// own code is caught here; either way the caller takes the passthrough path.
uint64_t InvokeEffect(void* object, int slot, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4,
                      uintptr_t a5, int* faulted) {
    *faulted = 0;
    try {
        return GuardedEffectInvoke(object, slot, a1, a2, a3, a4, a5, faulted);
    } catch (...) {
        *faulted = 1;
        return 0;
    }
}

// The format one slot is locked with: the voice's creation format with that
// slot's channel count. Anything that is not 16-bit PCM is locked as 32-bit IEEE
// float, which is what a decoder-fed or mixing voice carries.
EffectWaveFormat EffectFormat(const NullVoice& v, uint32_t channels) {
    EffectWaveFormat format{};
    const bool pcm16 = v.format_tag == kWaveFormatPcm && v.bits_per_sample == 16;
    format.format_tag = pcm16 ? kWaveFormatPcm : kWaveFormatIeeeFloat;
    format.channels = static_cast<uint16_t>(channels);
    format.sample_rate = v.rate;
    format.bits_per_sample = pcm16 ? 16 : 32;
    format.block_align = static_cast<uint16_t>(channels * (format.bits_per_sample / 8));
    format.avg_bytes_per_second = v.rate * format.block_align;
    format.extra_size = 0;
    return format;
}

// Unlocks a slot's effect and forgets its lock state. A fault is counted and
// swallowed: the voice is being destroyed or its chain replaced.
void UnlockEffectSlot(NullVoice::EffectSlot& slot) {
    if (slot.locked && slot.effect != nullptr) {
        int faulted = 0;
        InvokeEffect(slot.effect, kXapoUnlockForProcess, 0, 0, 0, 0, 0, &faulted);
        if (faulted) g_effect_crashes.fetch_add(1, std::memory_order_relaxed);
    }
    slot.locked = false;
}

// Hands parameter bytes to the effect object's own IXAPOParameters interface the
// way a host engine does (QueryInterface, SetParameters, Release). An object
// that does not expose IXAPOParameters keeps the bytes in the slot state only,
// which is what the title reads back from GetEffectParameters.
void DeliverEffectParameters(NullVoice::EffectSlot& slot, const uint8_t* bytes, uintptr_t count) {
    if (slot.effect == nullptr || slot.failed) return;
    void* parameters = nullptr;
    int faulted = 0;
    const int32_t hr = static_cast<int32_t>(InvokeEffect(
        slot.effect, kXapoQueryInterface, reinterpret_cast<uintptr_t>(&kIidXapoParameters),
        reinterpret_cast<uintptr_t>(&parameters), 0, 0, 0, &faulted));
    if (faulted) {
        g_effect_crashes.fetch_add(1, std::memory_order_relaxed);
        slot.failed = true;
        return;
    }
    if (hr < 0 || parameters == nullptr) return;
    InvokeEffect(parameters, kXapoParametersSet, reinterpret_cast<uintptr_t>(bytes), count, 0, 0, 0, &faulted);
    if (faulted) {
        g_effect_crashes.fetch_add(1, std::memory_order_relaxed);
        slot.failed = true;
    }
    int release_faulted = 0;
    InvokeEffect(parameters, kXapoRelease, 0, 0, 0, 0, 0, &release_faulted);
    if (release_faulted) g_effect_crashes.fetch_add(1, std::memory_order_relaxed);
}

// Runs the title's effect chain over one 10 ms pass's block. When the voice
// played real samples this pass, the block is the pass block ProcessVoice kept
// (the voice's creation format) and the chain's final output is written back
// into it, the mix block the output path would consume; otherwise the block is
// silence and the output is discarded, which is the silence fallback. What
// runs is the title's own objects, in the chain's order, honouring each slot's
// enabled state, output channel count and stored parameters, bounded by the
// console ceiling of 8 slots and the block and channel ceilings above. A slot
// whose lock is refused or whose call faults is left out of the chain from
// then on and the block passes through it unchanged, which is the fallback the
// quiet path promises. Engine lock held.
void ProcessEffects(NullVoice& v, uint32_t quantum_ms) {
    bool any_enabled = false;
    for (const NullVoice::EffectSlot& slot : v.effects) {
        if (slot.enabled && slot.effect != nullptr && !slot.failed) {
            any_enabled = true;
            break;
        }
    }
    if (!any_enabled) return;

    const uint64_t nominal = static_cast<uint64_t>(v.rate) * quantum_ms / 1000u;
    const uint32_t frames = static_cast<uint32_t>(
        nominal == 0 ? 1u : (nominal > kMaxEffectBlockFrames ? kMaxEffectBlockFrames : nominal));
    const uint32_t sample_bytes = (v.format_tag == kWaveFormatPcm && v.bits_per_sample == 16) ? 2u : 4u;
    std::vector<uint8_t> first_block;
    std::vector<uint8_t> second_block;
    std::vector<uint8_t>* in = &first_block;
    std::vector<uint8_t>* out = &second_block;
    uint32_t in_channels = v.channels;
    if (in_channels == 0 || in_channels > kMaxEffectChannels) return;
    const size_t block_bytes = static_cast<size_t>(frames) * in_channels * sample_bytes;
    first_block.assign(block_bytes, 0);
    // Issue #1203: real samples when the pass has them, silence when it does
    // not, and the two pass kinds counted apart.
    const bool real_block = !v.pass_block.empty();
    if (real_block) {
        const size_t copy = v.pass_block.size() < block_bytes ? v.pass_block.size() : block_bytes;
        std::memcpy(first_block.data(), v.pass_block.data(), copy);
        g_effect_real_blocks.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_effect_silence_blocks.fetch_add(1, std::memory_order_relaxed);
    }

    for (NullVoice::EffectSlot& slot : v.effects) {
        if (!slot.enabled || slot.effect == nullptr || slot.failed) continue;
        const uint32_t out_channels = slot.output_channels != 0 ? slot.output_channels : in_channels;
        if (out_channels == 0 || out_channels > kMaxEffectChannels) {
            g_effect_refusals.fetch_add(1, std::memory_order_relaxed);
            slot.failed = true;
            continue;
        }
        out->assign(static_cast<size_t>(frames) * out_channels * sample_bytes, 0);
        if (!slot.locked) {
            EffectWaveFormat in_format = EffectFormat(v, in_channels);
            EffectWaveFormat out_format = EffectFormat(v, out_channels);
            EffectLockedParams in_locked{&in_format, frames};
            EffectLockedParams out_locked{&out_format, frames};
            int faulted = 0;
            const int32_t hr = static_cast<int32_t>(InvokeEffect(
                slot.effect, kXapoLockForProcess, 1u, reinterpret_cast<uintptr_t>(&in_locked), 1u,
                reinterpret_cast<uintptr_t>(&out_locked), 0, &faulted));
            if (faulted) {
                g_effect_crashes.fetch_add(1, std::memory_order_relaxed);
                slot.failed = true;
                continue;
            }
            if (hr < 0) {
                g_effect_refusals.fetch_add(1, std::memory_order_relaxed);
                slot.failed = true;
                continue;
            }
            slot.locked = true;
        }
        EffectProcessParams in_process{in->data(), kXapoBufferValid, frames};
        EffectProcessParams out_process{out->data(), kXapoBufferValid, frames};
        int faulted = 0;
        InvokeEffect(slot.effect, kXapoProcess, 1u, reinterpret_cast<uintptr_t>(&in_process), 1u,
                     reinterpret_cast<uintptr_t>(&out_process), 1u, &faulted);
        if (faulted) {
            // Passthrough: the block the chain holds stays the one that went in.
            g_effect_crashes.fetch_add(1, std::memory_order_relaxed);
            slot.failed = true;
            continue;
        }
        g_effect_runs.fetch_add(1, std::memory_order_relaxed);
        std::swap(in, out);
        in_channels = out_channels;
    }
    if (real_block) {
        // Issue #1203: write the chain's output back into the mix block the
        // output path would consume instead of discarding it.
        v.pass_block = *in;
    }
}

DWORD WINAPI EngineThread(void* param) {
    auto* e = static_cast<NullEngine*>(param);
    // Issue #1001: the audio pass thread joins the background CPU-set group
    // when soft partitioning is armed, through SetThreadSelectedCpuSets only.
    if (blackwall::SoftCpuSetPartitionEnabledFromEnvironment()) {
        (void)blackwall::ApplySoftCpuSetRoleForCurrentThread(
            blackwall::ThreadRole::Audio,
            blackwall::ThreadPlacementService::Instance().Topology());
    }
    constexpr uint32_t kQuantumMs = 10;
    uint64_t next = GetTickCount64() + kQuantumMs;
    for (;;) {
        const uint64_t now = GetTickCount64();
        if (WaitForSingleObject(e->stop, next > now ? static_cast<DWORD>(next - now) : 0) == WAIT_OBJECT_0) break;
        next += kQuantumMs;
        if (next + 500 < GetTickCount64()) next = GetTickCount64() + kQuantumMs;  // do not replay a long stall
        std::lock_guard<std::recursive_mutex> lock(e->mu);
        if (!e->running) continue;
        // Issue #619: with the live sync switch on, pick the primary started
        // source voice and remember the pass start on the shared steady clock
        // before this pass runs. With the switch off this is one cached null
        // pointer check and reads no clock.
        blackwall::audio::AvSyncLiveRecorder* av_recorder =
            blackwall::audio::AvSyncLiveRecorder::FromEnvironment();
        NullVoice* av_voice = nullptr;
        int64_t av_pass_us = 0;
        uint32_t av_requested = 0;
        if (av_recorder != nullptr) {
            if (e->feed_voice != nullptr && e->feed_voice->started) {
                av_voice = e->feed_voice;
            } else {
                for (NullVoice* v : e->voices) {
                    if (v->is_source && v->started) {
                        e->feed_voice = v;
                        e->feed_reported = 0;
                        av_voice = v;
                        break;
                    }
                }
            }
            if (av_voice != nullptr) {
                av_pass_us = SteadyNowUs();
                av_requested =
                    static_cast<uint32_t>(static_cast<double>(av_voice->rate) * kQuantumMs / 1000.0);
                av_recorder->NoteAudioFormat(av_voice->rate, av_requested);
            }
        }
        // F61: one measurement/reply cycle per pass. The depth every started
        // source voice still holds is the queue the controller holds steady;
        // the ratio it answers is what every voice consumes at this pass.
        if (e->stretch_enabled) {
            double queued_ms = 0.0;
            for (NullVoice* v : e->voices) {
                if (v->is_source) queued_ms += QueuedLatencyMs(*v);
            }
            e->stretch_ratio = e->stretcher.OnQueueLatency(queued_ms);
        }
        for (size_t i = 0; i < e->callbacks.size(); ++i) VCall<void>(e->callbacks[i], 0);
        for (size_t i = 0; i < e->voices.size(); ++i) {
            NullVoice* v = e->voices[i];
            if (v->is_source) {
                if (!v->started) continue;
                ProcessVoice(*v, kQuantumMs);
                // A voice destroyed by its own callback is gone from the list.
                if (std::find(e->voices.begin(), e->voices.end(), v) == e->voices.end()) continue;
            }
            // The quiet path still runs the title's chain: a started source
            // voice after its pass, and a submix or mastering voice once per
            // pass, which is where master, reverb and compression effects sit.
            ProcessEffects(*v, kQuantumMs);
        }
        if (av_recorder != nullptr && av_voice != nullptr) {
            uint64_t produced = 0;
            if (std::find(e->voices.begin(), e->voices.end(), av_voice) != e->voices.end() &&
                av_voice->samples_submitted >= e->feed_reported) {
                produced = av_voice->samples_submitted - e->feed_reported;
                e->feed_reported = av_voice->samples_submitted;
            }
            blackwall::audio::NullOutputStep(*av_recorder, av_pass_us, av_requested,
                                             static_cast<uint32_t>(produced));
        }
        for (size_t i = 0; i < e->callbacks.size(); ++i) VCall<void>(e->callbacks[i], 1);
    }
    return 0;
}

// ---- voices (host IXAudio2Voice / IXAudio2SourceVoice / IXAudio2MasteringVoice shapes) ----

void WINAPI VoiceGetDetails(NullVoice* v, VoiceDetails* out) {
    if (!out) return;
    out->creation_flags = v->flags;
    out->active_flags = v->flags;
    out->input_channels = v->channels;
    out->input_sample_rate = v->rate;
}
int32_t WINAPI VoiceOk1(NullVoice*, uintptr_t) { return kOk; }
int32_t WINAPI VoiceOk2(NullVoice*, uintptr_t, uintptr_t) { return kOk; }
int32_t WINAPI VoiceOk3(NullVoice*, uintptr_t, uintptr_t, uintptr_t) { return kOk; }
int32_t WINAPI VoiceOk4(NullVoice*, uintptr_t, uintptr_t, uintptr_t, uintptr_t) { return kOk; }
int32_t WINAPI VoiceOk5(NullVoice*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t) { return kOk; }

// Effect chain of the silent engine. The shapes match XAudio2 2.9, so the
// guest-facing proxy forwards a title's chain here exactly as it would to a
// real host. A run without an audio device sees its own effects as installed
// and enabled instead of having the calls refused, and the chain's objects run
// over each 10 ms pass's block (ProcessEffects above) with passthrough on any
// failure.
#pragma pack(push, 1)
struct NullEffectDescriptor {
    void* effect;
    int32_t initial_state;
    uint32_t output_channels;
};
struct NullEffectChain {
    uint32_t effect_count;
    void* effect_descriptors;
};
#pragma pack(pop)

int32_t WINAPI VoiceSetEffectChain(NullVoice* v, const NullEffectChain* chain) {
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    if (chain) {
        if (chain->effect_count != 0 && !chain->effect_descriptors) return kInvalidArg;
        if (chain->effect_count > kMaxEffectSlots) return kInvalidArg;  // the console engine's ceiling
        const auto* descs = static_cast<const NullEffectDescriptor*>(chain->effect_descriptors);
        for (uint32_t i = 0; i < chain->effect_count; ++i) {
            if (descs[i].effect == nullptr) return kInvalidArg;
        }
        std::vector<NullVoice::EffectSlot> next(chain->effect_count);
        for (uint32_t i = 0; i < chain->effect_count; ++i) {
            next[i].effect = descs[i].effect;
            next[i].enabled = descs[i].initial_state != 0;
            next[i].output_channels = descs[i].output_channels;
        }
        for (NullVoice::EffectSlot& old : v->effects) UnlockEffectSlot(old);
        v->effects = std::move(next);
        return kOk;
    }
    for (NullVoice::EffectSlot& old : v->effects) UnlockEffectSlot(old);
    v->effects.clear();
    return kOk;
}

int32_t WINAPI VoiceEnableEffect(NullVoice* v, uintptr_t slot, uintptr_t) {
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    if (slot >= v->effects.size()) return kInvalidArg;
    v->effects[slot].enabled = true;
    return kOk;
}

int32_t WINAPI VoiceDisableEffect(NullVoice* v, uintptr_t slot, uintptr_t) {
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    if (slot >= v->effects.size()) return kInvalidArg;
    v->effects[slot].enabled = false;
    return kOk;
}

void WINAPI VoiceGetEffectState(NullVoice* v, uint32_t slot, int32_t* enabled) {
    if (!enabled) return;
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    *enabled = slot < v->effects.size() && v->effects[slot].enabled ? 1 : 0;
}

int32_t WINAPI VoiceSetEffectParameters(NullVoice* v, uintptr_t slot, const void* params, uintptr_t bytes,
                                        uintptr_t) {
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    if (slot >= v->effects.size()) return kInvalidArg;
    if (bytes != 0 && !params) return kInvalidArg;
    const auto* bytes_in = static_cast<const uint8_t*>(params);
    v->effects[slot].parameters.assign(bytes_in, bytes_in + bytes);
    // The title's effect object hears its own parameters through its
    // IXAPOParameters interface, as it would from any host engine.
    DeliverEffectParameters(v->effects[slot], v->effects[slot].parameters.data(), bytes);
    return kOk;
}

int32_t WINAPI VoiceGetEffectParameters(NullVoice* v, uintptr_t slot, void* params, uintptr_t bytes) {
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    if (slot >= v->effects.size()) return kInvalidArg;
    if (bytes != 0 && !params) return kInvalidArg;
    const std::vector<uint8_t>& stored = v->effects[slot].parameters;
    auto* out = static_cast<uint8_t*>(params);
    const size_t copy = stored.size() < bytes ? stored.size() : static_cast<size_t>(bytes);
    if (copy != 0) std::memcpy(out, stored.data(), copy);
    if (copy < bytes) std::memset(out + copy, 0, static_cast<size_t>(bytes) - copy);
    return kOk;
}
void WINAPI VoiceGetNothing1(NullVoice*, uintptr_t) {}
void WINAPI VoiceGetNothing2(NullVoice*, uintptr_t, uintptr_t) {}
int32_t WINAPI VoiceSetVolume(NullVoice* v, float volume, uint32_t) { v->volume = volume; return kOk; }
void WINAPI VoiceGetVolume(NullVoice* v, float* out) { if (out) *out = v->volume; }
void WINAPI VoiceGetChannelVolumes(NullVoice*, uint32_t channels, float* out) {
    for (uint32_t i = 0; out && i < channels; ++i) out[i] = 1.0f;
}
void WINAPI VoiceGetOutputMatrix(NullVoice*, void*, uint32_t src, uint32_t dst, float* out) {
    for (uint32_t i = 0; out && i < src * dst; ++i) out[i] = 0.0f;
}
void WINAPI VoiceDestroy(NullVoice* v) {
    NullEngine* e = v->engine;
    {
        // Waits for a processing pass that is inside this voice's callbacks.
        std::lock_guard<std::recursive_mutex> lock(e->mu);
        if (e->feed_voice == v) {
            e->feed_voice = nullptr;
            e->feed_reported = 0;
        }
        for (NullVoice::EffectSlot& slot : v->effects) UnlockEffectSlot(slot);
        for (auto it = e->voices.begin(); it != e->voices.end(); ++it) {
            if (*it == v) { e->voices.erase(it); break; }
        }
    }
    delete v;
}

int32_t WINAPI SourceStart(NullVoice* v, uint32_t, uint32_t) {
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    v->started = true;
    if (v->is_source && v->engine->feed_voice == nullptr) {
        v->engine->feed_voice = v;
        v->engine->feed_reported = 0;
    }
    return kOk;
}
int32_t WINAPI SourceStop(NullVoice* v, uint32_t, uint32_t) {
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    v->started = false;
    return kOk;
}
int32_t WINAPI SourceSubmit(NullVoice* v, const Buffer* buffer, const void*) {
    if (!buffer || !buffer->audio_data || buffer->audio_bytes == 0) return kInvalidArg;
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    if (v->queue.size() >= 64) return kInvalidArg;  // XAUDIO2_MAX_QUEUED_BUFFERS
    v->queue.push_back(*buffer);
    if (v->is_source && v->block_align != 0) {
        v->samples_submitted += buffer->audio_bytes / v->block_align;
    }
    return kOk;
}
int32_t WINAPI SourceFlush(NullVoice* v) {
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    // Only a buffer that is playing on a started voice stays; each dropped
    // buffer still reports its end.
    const size_t keep = v->started && v->front_started ? 1u : 0u;
    std::deque<Buffer> dropped;
    while (v->queue.size() > keep) {
        dropped.push_front(v->queue.back());
        v->queue.pop_back();
    }
    if (keep == 0) v->front_started = false;
    for (const Buffer& b : dropped) {
        if (v->callback) VCall<void, void*>(v->callback, 4, b.context);
    }
    return kOk;
}
int32_t WINAPI SourceDiscontinuity(NullVoice* v) {
    // No more buffers follow the last queued one: it ends the stream.
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    if (!v->queue.empty()) v->queue.back().flags |= kEndOfStream;
    return kOk;
}
int32_t WINAPI SourceExitLoop(NullVoice* v, uint32_t) {
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    v->front_loops_left = 0;
    return kOk;
}
void WINAPI SourceGetState(NullVoice* v, VoiceState* out, uint32_t) {
    if (!out) return;
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    out->current_buffer_context = v->front_started && !v->queue.empty() ? v->queue.front().context : nullptr;
    out->buffers_queued = static_cast<uint32_t>(v->queue.size());
    out->samples_played = v->samples_played;
}
int32_t WINAPI SourceSetFrequencyRatio(NullVoice* v, float ratio, uint32_t) {
    if (!(ratio > 0.0f)) return kInvalidArg;
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    v->frequency_ratio = ratio;
    return kOk;
}
void WINAPI SourceGetFrequencyRatio(NullVoice* v, float* out) { if (out) *out = v->frequency_ratio; }
int32_t WINAPI SourceSetSampleRate(NullVoice* v, uint32_t rate) {
    if (rate == 0) return kInvalidArg;
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    v->rate = rate;
    return kOk;
}
int32_t WINAPI MasteringGetChannelMask(NullVoice* v, uint32_t* mask) {
    if (!mask) return kInvalidArg;
    *mask = v->channels == 1 ? 0x4u : 0x3u;  // front centre, or front left and right
    return kOk;
}

#define NULL_FN(fn) reinterpret_cast<void*>(&fn)
#define NULL_VOICE_COMMON                                                   \
    NULL_FN(VoiceGetDetails),        /* 0 GetVoiceDetails */                \
    NULL_FN(VoiceOk1),               /* 1 SetOutputVoices */                \
    NULL_FN(VoiceSetEffectChain),               /* 2 SetEffectChain */                 \
    NULL_FN(VoiceEnableEffect),               /* 3 EnableEffect */                   \
    NULL_FN(VoiceDisableEffect),               /* 4 DisableEffect */                  \
    NULL_FN(VoiceGetEffectState),    /* 5 GetEffectState */                 \
    NULL_FN(VoiceSetEffectParameters),          /* 6 SetEffectParameters */            \
    NULL_FN(VoiceGetEffectParameters),          /* 7 GetEffectParameters */            \
    NULL_FN(VoiceOk2),               /* 8 SetFilterParameters */            \
    NULL_FN(VoiceGetNothing1),       /* 9 GetFilterParameters */            \
    NULL_FN(VoiceOk3),               /* 10 SetOutputFilterParameters */     \
    NULL_FN(VoiceGetNothing2),       /* 11 GetOutputFilterParameters */     \
    NULL_FN(VoiceSetVolume),         /* 12 SetVolume */                     \
    NULL_FN(VoiceGetVolume),         /* 13 GetVolume */                     \
    NULL_FN(VoiceOk3),               /* 14 SetChannelVolumes */             \
    NULL_FN(VoiceGetChannelVolumes), /* 15 GetChannelVolumes */             \
    NULL_FN(VoiceOk5),               /* 16 SetOutputMatrix */               \
    NULL_FN(VoiceGetOutputMatrix),   /* 17 GetOutputMatrix */               \
    NULL_FN(VoiceDestroy)            /* 18 DestroyVoice */

void* const kNullSourceVtbl[29] = {
    NULL_VOICE_COMMON,
    NULL_FN(SourceStart), NULL_FN(SourceStop), NULL_FN(SourceSubmit), NULL_FN(SourceFlush),
    NULL_FN(SourceDiscontinuity), NULL_FN(SourceExitLoop), NULL_FN(SourceGetState),
    NULL_FN(SourceSetFrequencyRatio), NULL_FN(SourceGetFrequencyRatio), NULL_FN(SourceSetSampleRate),
};
void* const kNullSubmixVtbl[19] = {NULL_VOICE_COMMON};
void* const kNullMasteringVtbl[20] = {NULL_VOICE_COMMON, NULL_FN(MasteringGetChannelMask)};

// ---- engine (host IXAudio2 shape) --------------------------------------------

int32_t WINAPI EngineQueryInterface(NullEngine*, const void*, void** out) {
    if (out) *out = nullptr;
    return static_cast<int32_t>(0x80004002u);  // only used through the guest-facing proxy
}
uint32_t WINAPI EngineAddRef(NullEngine* e) { return e->refs.fetch_add(1) + 1; }
uint32_t WINAPI EngineRelease(NullEngine* e) {
    const uint32_t remaining = e->refs.fetch_sub(1) - 1;
    if (remaining != 0) return remaining;
    SetEvent(e->stop);
    WaitForSingleObject(e->thread, INFINITE);
    CloseHandle(e->thread);
    CloseHandle(e->stop);
    for (NullVoice* v : e->voices) delete v;
    delete e;
    return 0;
}
int32_t WINAPI EngineRegister(NullEngine* e, void* callback) {
    if (!callback) return kInvalidArg;
    std::lock_guard<std::recursive_mutex> lock(e->mu);
    e->callbacks.push_back(callback);
    return kOk;
}
void WINAPI EngineUnregister(NullEngine* e, void* callback) {
    std::lock_guard<std::recursive_mutex> lock(e->mu);
    for (auto it = e->callbacks.begin(); it != e->callbacks.end(); ++it) {
        if (*it == callback) { e->callbacks.erase(it); break; }
    }
}
NullVoice* AddVoice(NullEngine* e, void* const* vtbl, uint32_t flags, uint32_t channels, uint32_t rate) {
    auto* v = new NullVoice{};
    v->vtbl = vtbl;
    v->engine = e;
    v->flags = flags;
    v->channels = channels ? channels : 2;
    v->rate = rate ? rate : 48000;
    // A submix or mastering voice mixes in 32-bit float; a source voice
    // overrides this with its own creation format below.
    v->format_tag = kWaveFormatIeeeFloat;
    v->bits_per_sample = 32;
    std::lock_guard<std::recursive_mutex> lock(e->mu);
    e->voices.push_back(v);
    return v;
}
int32_t WINAPI EngineCreateSourceVoice(NullEngine* e, void** out, const uint8_t* format, uint32_t flags, float,
                                       void* callback, const void*, const void*) {
    if (!out || !format) return kInvalidArg;
    // WAVEFORMATEX: format tag at +0, channels at +2, samples per second at +4,
    // block align at +12, bits per sample at +14.
    uint16_t format_tag, channels, block_align, bits;
    uint32_t rate;
    std::memcpy(&format_tag, format, 2);
    std::memcpy(&channels, format + 2, 2);
    std::memcpy(&rate, format + 4, 4);
    std::memcpy(&block_align, format + 12, 2);
    std::memcpy(&bits, format + 14, 2);
    if (channels == 0 || rate == 0 || block_align == 0) return kInvalidArg;
    NullVoice* v = AddVoice(e, kNullSourceVtbl, flags, channels, rate);
    std::lock_guard<std::recursive_mutex> lock(e->mu);
    v->block_align = block_align;
    const bool pcm16 = format_tag == kWaveFormatPcm && bits == 16;
    v->format_tag = pcm16 ? kWaveFormatPcm : kWaveFormatIeeeFloat;
    v->bits_per_sample = pcm16 ? 16 : 32;
    v->callback = callback;
    v->is_source = true;
    *out = v;
    return kOk;
}
int32_t WINAPI EngineCreateSubmixVoice(NullEngine* e, void** out, uint32_t channels, uint32_t rate, uint32_t flags,
                                       uint32_t, const void*, const void*) {
    if (!out) return kInvalidArg;
    *out = AddVoice(e, kNullSubmixVtbl, flags, channels, rate);
    return kOk;
}
int32_t WINAPI EngineCreateMasteringVoice(NullEngine* e, void** out, uint32_t channels, uint32_t rate,
                                          uint32_t flags, const void*, const void*, uint32_t) {
    if (!out) return kInvalidArg;
    *out = AddVoice(e, kNullMasteringVtbl, flags, channels, rate);
    return kOk;
}
int32_t WINAPI EngineStart(NullEngine* e) {
    std::lock_guard<std::recursive_mutex> lock(e->mu);
    e->running = true;
    return kOk;
}
void WINAPI EngineStop(NullEngine* e) {
    std::lock_guard<std::recursive_mutex> lock(e->mu);
    e->running = false;
}
int32_t WINAPI EngineCommitChanges(NullEngine*, uint32_t) { return kOk; }
void WINAPI EngineGetPerformanceData(NullEngine*, void* out) {
    if (out) std::memset(out, 0, 64);  // sizeof(XAUDIO2_PERFORMANCE_DATA)
}
void WINAPI EngineSetDebugConfiguration(NullEngine*, const void*, void*) {}

void* const kNullEngineVtbl[13] = {
    NULL_FN(EngineQueryInterface), NULL_FN(EngineAddRef), NULL_FN(EngineRelease), NULL_FN(EngineRegister),
    NULL_FN(EngineUnregister), NULL_FN(EngineCreateSourceVoice), NULL_FN(EngineCreateSubmixVoice),
    NULL_FN(EngineCreateMasteringVoice), NULL_FN(EngineStart), NULL_FN(EngineStop),
    NULL_FN(EngineCommitChanges), NULL_FN(EngineGetPerformanceData), NULL_FN(EngineSetDebugConfiguration),
};

}  // namespace

// xaudio2_guest.cpp: process-wide counters of the guest-side effect chain that
// runs when the host engine refuses a voice's chain (issue #1114), and its
// real-block and silence-block pass pair (issue #1203).
extern "C" void BlackwallGuestXAudio2EffectStats(uint64_t* out_passes, uint64_t* out_failures,
                                                 uint64_t* out_real_passes,
                                                 uint64_t* out_silence_passes);

// Issue #1203: the real pass block a silent output voice played in the last
// 10 ms pass, and the writeback of a chain's output into the same mix block.
// The guest-side effect chain reads the block here when its host is the silent
// output engine and the output path has samples. Returns the bytes copied.
extern "C" uint32_t BlackwallNullVoiceMixBlock(void* host_voice, void* out_block, uint32_t capacity) {
    if (host_voice == nullptr || out_block == nullptr || capacity == 0) return 0;
    auto* v = static_cast<NullVoice*>(host_voice);
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    const size_t copy = v->pass_block.size() < capacity ? v->pass_block.size() : capacity;
    if (copy != 0) std::memcpy(out_block, v->pass_block.data(), copy);
    return static_cast<uint32_t>(copy);
}

// Issue #1203: writes a guest-side chain's output back into the voice's mix
// block (the pass block the output path would consume). Returns the bytes kept.
extern "C" uint32_t BlackwallNullVoiceWriteMixBlock(void* host_voice, const void* in_block, uint32_t bytes) {
    if (host_voice == nullptr || in_block == nullptr) return 0;
    auto* v = static_cast<NullVoice*>(host_voice);
    std::lock_guard<std::recursive_mutex> lock(v->engine->mu);
    v->pass_block.assign(static_cast<const uint8_t*>(in_block),
                         static_cast<const uint8_t*>(in_block) + bytes);
    return bytes;
}

extern "C" int32_t BlackwallXAudio2EffectStats(XAUDIO2_EFFECT_STATS* out_stats) {
    if (!out_stats) return kInvalidArg;
    out_stats->EffectsRun = g_effect_runs.load(std::memory_order_relaxed);
    out_stats->EffectsRefused = g_effect_refusals.load(std::memory_order_relaxed);
    out_stats->EffectsCrashed = g_effect_crashes.load(std::memory_order_relaxed);
    uint64_t guest_passes = 0;
    uint64_t guest_failures = 0;
    uint64_t guest_real_passes = 0;
    uint64_t guest_silence_passes = 0;
    BlackwallGuestXAudio2EffectStats(&guest_passes, &guest_failures, &guest_real_passes,
                                     &guest_silence_passes);
    out_stats->GuestPasses = guest_passes;
    out_stats->GuestFailures = guest_failures;
    out_stats->RealBlockPasses =
        g_effect_real_blocks.load(std::memory_order_relaxed) + guest_real_passes;
    out_stats->SilenceBlockPasses =
        g_effect_silence_blocks.load(std::memory_order_relaxed) + guest_silence_passes;
    return 0;
}

extern "C" int32_t BlackwallXAudio2SilentOutputStats(XAUDIO2_SILENT_OUTPUT_STATS* out_stats) {
    if (!out_stats) return kInvalidArg;
    out_stats->SilentFallbacks = g_silent_fallbacks.load(std::memory_order_relaxed);
    out_stats->SilentFallback = g_silent_fallback.load(std::memory_order_acquire);
    out_stats->Reserved = 0;
    return 0;
}

extern "C" void* BlackwallCreateNullXAudio2() {
    auto* e = new NullEngine;
    e->vtbl = kNullEngineVtbl;
    // F61: the adaptive stretch is on by default; BLACKWALL_AUDIO_RATE_STRETCH=0
    // turns it off for a run that must consume at the exact nominal rate.
    const char* stretch_env = std::getenv("BLACKWALL_AUDIO_RATE_STRETCH");
    e->stretch_enabled = true;
    if (stretch_env) {
        const std::string value = stretch_env;
        e->stretch_enabled = !(value == "0" || value == "off" || value == "false" ||
                               value == "OFF" || value == "FALSE");
    }
    if (e->stretch_enabled) e->stretcher.Reset(48000.0);
    e->stop = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    e->thread = e->stop ? CreateThread(nullptr, 0, &EngineThread, e, 0, nullptr) : nullptr;
    if (!e->thread) {
        if (e->stop) CloseHandle(e->stop);
        delete e;
        return nullptr;
    }
    g_silent_fallbacks.fetch_add(1, std::memory_order_relaxed);
    g_silent_fallback.store(1, std::memory_order_release);
    std::fprintf(stderr,
                 "[Blackwall][xaudio2_9] silent output fallback: no host audio device, every sample "
                 "is discarded\n");
    return e;
}

#else  // !_WIN32

extern "C" void* BlackwallCreateNullXAudio2() { return nullptr; }

extern "C" int32_t BlackwallXAudio2EffectStats(XAUDIO2_EFFECT_STATS* out_stats) {
    if (out_stats) {
        out_stats->EffectsRun = 0;
        out_stats->EffectsRefused = 0;
        out_stats->EffectsCrashed = 0;
        out_stats->GuestPasses = 0;
        out_stats->GuestFailures = 0;
        out_stats->RealBlockPasses = 0;
        out_stats->SilenceBlockPasses = 0;
    }
    return 0;
}

extern "C" int32_t BlackwallXAudio2SilentOutputStats(XAUDIO2_SILENT_OUTPUT_STATS* out_stats) {
    if (!out_stats) return static_cast<int32_t>(0x80070057u);
    out_stats->SilentFallbacks = 0;
    out_stats->SilentFallback = 0;
    out_stats->Reserved = 0;
    return 0;
}

#endif
