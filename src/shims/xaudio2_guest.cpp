// Guest-facing XAudio2 2.9 objects for real titles.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A title gets objects owned by this module, never a host COM pointer. Each
// object forwards to the host's XAudio2 2.9 engine or voice. Voices handed
// back in send lists are translated to host voices, and the title's callback
// objects are called through bridges owned by this module.
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "xma2_decoder.h"

#include "blackwall/audio/audio_guardrails.h"
#include "blackwall/audio/av_sync_live.h"
#include "blackwall/audio/xaudio2_abi.h"
#include "blackwall/core/thread_placement.h"

#if defined(_WIN32)
#include <windows.h>

namespace {

constexpr int32_t kOk = 0;
constexpr int32_t kInvalidArg = static_cast<int32_t>(0x80070057u);
constexpr int32_t kNoInterface = static_cast<int32_t>(0x80004002u);
constexpr int32_t kPointer = static_cast<int32_t>(0x80004003u);
constexpr int32_t kInvalidCall = static_cast<int32_t>(0x88960001u);  // XAUDIO2_E_INVALID_CALL

// Process-wide XMA2 decode counters, so a run (and a test) can tell a decoded
// stream from one that was refused before the host voice ever saw it.
std::atomic<uint32_t> g_xma2_decoded{0};
std::atomic<uint32_t> g_xma2_rejected{0};
std::atomic<uint64_t> g_xma2_frames{0};
std::atomic<uint32_t> g_xma2_queued{0};
std::atomic<uint32_t> g_xma2_peak_queue{0};
std::atomic<uint64_t> g_xma2_pcm_digest{14695981039346656037ull};
std::mutex g_xma2_digest_mu;

void NoteQueuedJob() {
    const uint32_t depth = g_xma2_queued.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t peak = g_xma2_peak_queue.load(std::memory_order_relaxed);
    while (peak < depth &&
           !g_xma2_peak_queue.compare_exchange_weak(peak, depth, std::memory_order_relaxed)) {
    }
}

void NoteDequeuedJob() { g_xma2_queued.fetch_sub(1, std::memory_order_relaxed); }

void RecordPcmDigest(const void* data, size_t bytes) {
    const auto* p = static_cast<const uint8_t*>(data);
    std::lock_guard<std::mutex> lock(g_xma2_digest_mu);
    uint64_t h = g_xma2_pcm_digest.load(std::memory_order_relaxed);
    for (size_t i = 0; i < bytes; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    g_xma2_pcm_digest.store(h, std::memory_order_relaxed);
}

bool Xma2SyncDecodeRequested() {
    const char* v = std::getenv("BLACKWALL_XMA_SYNC_DECODE");
    return v && v[0] != '\0' && v[0] != '0';
}

// Test-only stall for the decode worker. This is a harness hook, not a runner
// switch: it lets a test hold the worker busy and prove backpressure.
uint32_t Xma2TestStallMs() {
    const char* v = std::getenv("BLACKWALL_XMA_TEST_STALL_MS");
    if (!v || v[0] == '\0') return 0;
    const unsigned long value = std::strtoul(v, nullptr, 10);
    return value > 60000ul ? 60000u : static_cast<uint32_t>(value);
}

// Test-only hold between a decoded job's registration and its host submit, so
// a test can race a flush or a voice destroy against an in-flight completion.
uint32_t Xma2TestCompletionHoldMs() {
    const char* v = std::getenv("BLACKWALL_XMA_TEST_COMPLETION_HOLD_MS");
    if (!v || v[0] == '\0') return 0;
    const unsigned long value = std::strtoul(v, nullptr, 10);
    return value > 60000ul ? 60000u : static_cast<uint32_t>(value);
}

bool TraceEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("BLACKWALL_TRACE");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    return on;
}

// Traces the first calls of a kind only; voices are driven every few ms.
#define XA2_TRACE(limit, ...)                                              \
    do {                                                                   \
        static std::atomic<int> xa2_trace_count{0};                        \
        if (TraceEnabled() && xa2_trace_count.fetch_add(1) < (limit)) {    \
            std::fprintf(stderr, "[Blackwall][xaudio2_9] " __VA_ARGS__);   \
            std::fputc('\n', stderr);                                      \
        }                                                                  \
    } while (0)

// Calls slot `slot` of a COM-style object (host object or title callback).
template <typename Ret, typename... Args>
Ret VCall(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = Ret (WINAPI*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

// Layouts from xaudio2.h (1-byte packing there as well).
#pragma pack(push, 1)
struct SendDescriptor {
    uint32_t flags;
    void* output_voice;
};
struct VoiceSends {
    uint32_t send_count;
    SendDescriptor* sends;
};
struct EffectChain {
    uint32_t effect_count;
    void* effect_descriptors;
};
// XAUDIO2_EFFECT_DESCRIPTOR: the title's effect object, its initial enable
// state and the channel count it renders to.
struct EffectDescriptor {
    void* effect;
    int32_t initial_state;
    uint32_t output_channels;
};
// XAUDIO2_BUFFER: the flags, the payload, the play and loop window, the loop
// count and the context the voice callback receives.
struct SourceBufferDesc {
    uint32_t flags;
    uint32_t audio_bytes;
    const void* audio_data;
    uint32_t play_begin;
    uint32_t play_length;
    uint32_t loop_begin;
    uint32_t loop_length;
    uint32_t loop_count;
    void* context;
};
// XAUDIO2_VOICE_DETAILS: what the title reads back about its own voice.
struct VoiceDetailsDesc {
    uint32_t creation_flags;
    uint32_t active_flags;
    uint32_t input_channels;
    uint32_t input_sample_rate;
};
#pragma pack(pop)

struct Guid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
};
bool SameGuid(const Guid& x, const Guid& y) { return std::memcmp(&x, &y, sizeof(Guid)) == 0; }
const Guid kIidUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
// IXAudio2 of XAudio2 2.9.
const Guid kIidXAudio2 = {0x2B02E3CF, 0x2E0B, 0x4EC3, {0xBE, 0x45, 0x1B, 0x2A, 0x3F, 0xE7, 0x21, 0x0D}};

// Format tags and limits of the voice paths this module drives itself.
constexpr uint16_t kFormatXma2 = 0x0166;       // WAVE_FORMAT_XMA2
constexpr uint16_t kFormatExtensible = 0xFFFE;  // WAVE_FORMAT_EXTENSIBLE
// The chain slots a voice keeps. The console engine's own ceiling is 8.
constexpr uint32_t kMaxEffectSlots = 8;
// Decoded XMA2 PCM held for the host voice. A block is one packet stream's
// worth of audio; the ring is bounded so a title that never lets its voice play
// cannot make the runner grow without end.
constexpr size_t kMaxDecodedBlocks = 256;
constexpr size_t kMaxDecodedBytes = 8u * 1024u * 1024u;

// Issue #1114: the ceilings one 10 ms pass of a guest-side chain holds a block
// and its channel count to, the same ones the silent output engine's chain
// uses, and the wave-format tags a locked effect format names.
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

// Process-wide counters of the guest-side effect chain that runs when the host
// engine refuses a voice's chain (issue #1114), read back through
// BlackwallXAudio2EffectStats beside the silent output's counters.
std::atomic<uint64_t> g_guest_effect_passes{0};
std::atomic<uint64_t> g_guest_effect_failures{0};
// Issue #1203: guest-side passes over the real pass block (samples the output
// path played) versus passes over a block of silence, counted apart.
std::atomic<uint64_t> g_guest_effect_real_passes{0};
std::atomic<uint64_t> g_guest_effect_silence_passes{0};

// xaudio2_null_output.cpp: the silent output engine's real pass block read and
// writeback (issue #1203). Called only when the engine's host is the silent
// output engine, which is the one host that exposes the samples it played.
extern "C" uint32_t BlackwallNullVoiceMixBlock(void* host_voice, void* out_block, uint32_t capacity);
extern "C" uint32_t BlackwallNullVoiceWriteMixBlock(void* host_voice, const void* in_block, uint32_t bytes);

// ---- objects -----------------------------------------------------------------

enum class VoiceKind { kSource, kSubmix, kMastering };

struct EngineProxy;
struct Xma2DecodeWorker;

// One slot of the effect chain the title installed on a voice. The effect
// object is the title's own IXAPO implementation: the host engine drives it
// when the host accepts the chain (the silent output engine runs it over each
// 10 ms pass). When the host refuses the chain, this slot keeps the object,
// its output channel count, its enabled state, its lock state and the
// parameters it was last given, and the guest-side pass below runs the object
// itself in slot order over each 10 ms pass (issue #1114).
struct EffectSlot {
    void* effect = nullptr;        // the title's IXAPO object
    uint32_t output_channels = 0;  // 0 keeps the previous slot's channel count
    bool enabled = true;
    bool locked = false;  // LockForProcess succeeded on the guest-side pass
    bool failed = false;  // a call failed: the slot stays out of the chain from now on
    std::vector<uint8_t> parameters;
};

bool RangesOverlap(const void* a, size_t a_bytes, const void* b, size_t b_bytes) {
    if (a == nullptr || b == nullptr || a_bytes == 0 || b_bytes == 0) return false;
    const uintptr_t a0 = reinterpret_cast<uintptr_t>(a);
    const uintptr_t b0 = reinterpret_cast<uintptr_t>(b);
    const uintptr_t a1 = a0 + a_bytes;
    const uintptr_t b1 = b0 + b_bytes;
    if (a1 < a0 || b1 < b0) return true;  // wrapped range: treat it as overlapping
    return a0 < b1 && b0 < a1;
}

// What an XMA2 source voice needs beyond the host voice it forwards to: the
// stream layout, the decoded PCM blocks the host voice may still be reading, and
// the counters a run reports.
//
// The decoded PCM lives in a shared-read XMA heap: a fixed array of slots, each
// holding an immutable block through a shared_ptr, so a block the host voice is
// reading is never moved or reallocated underneath it. A slot belongs to the
// host from the moment its buffer is submitted until the host voice reports the
// buffer finished through its buffer end callback, or until the voice is
// destroyed and the host call returns. Only then is the slot reclaimed and its
// bit cleared, so the heap never frees memory out from under the system
// XAudio2 engine while it is still reading. The active-slot bitset (one 64-bit
// word per 64 slots) names which slots are live, and the FIFO of live entries
// records the guest input range each block was decoded from so a second
// submission that overlaps a block the host still holds is refused.
constexpr size_t kDecodedSlotWords = (kMaxDecodedBlocks + 63) / 64;

struct Xma2DecodeState {
    // One decoded block and the handle the host voice carries back to the
    // callback. The slot array is fixed and an entry is not reused until the
    // host reports its buffer finished, so the entry address handed to the host
    // stays valid for as long as the host holds the buffer.
    struct DecodedBlock {
        std::shared_ptr<const std::vector<float>> pcm;
        std::atomic<void*> guest_context{nullptr};
        // Set by the voice callback once the host voice is done with the
        // buffer; read by the submitting thread before it reclaims the slot.
        std::atomic<bool> host_done{false};
    };

    struct LiveBlock {
        size_t slot = 0;
        const uint8_t* guest_data = nullptr;
        size_t guest_bytes = 0;
        size_t bytes = 0;
    };

    // A submitted buffer whose decode job is still queued or in flight. The
    // pending list reserves one of the 256 block slots and keeps the guest
    // range visible to the overlap check until completion removes it.
    struct PendingBlock {
        uint64_t seq = 0;
        const uint8_t* guest_data = nullptr;
        size_t guest_bytes = 0;
        void* guest_context = nullptr;
    };

    // An accepted async buffer still waiting for its OnBufferEnd, in submit
    // order. A host-submitted block carries its slot and its guest context is
    // filled in when the host reports the buffer ended; a dropped block
    // carries its guest context from the start. A host entry is due once
    // host_ended is set, and it holds every entry behind it until then. Voices
    // without a guest callback queue no entries at all, so the queue of an
    // unreported voice cannot grow.
    struct EndEntry {
        bool host = false;
        bool host_ended = false;
        size_t slot = 0;
        void* guest_context = nullptr;
    };

    uint16_t channels = 0;
    uint32_t sample_rate = 48000;
    // Serializes this voice's host submission boundary. A decoded job holds it
    // across registration and the host submit, and flush and destroy take it to
    // wait for any in-flight completion before they snapshot pending jobs or
    // tear the voice down. Lock order: host_mu, then mu. It is released before
    // the host flush and host destroy calls: the silent output engine holds its
    // engine lock across the pass callback that drains completions, so calling
    // a host function that takes the engine lock while holding host_mu would
    // invert that order and deadlock. Recursive because the host can run this
    // voice's callback on the calling thread while a call holds it.
    std::recursive_mutex host_mu;
    std::mutex mu;
    // ---- ordered guest buffer end delivery ----
    //
    // One thread at a time owns delivery of this voice's guest buffer end
    // callbacks (the host audio thread, a decode drain, or a flush).
    // Ownership is a token guarded by end_mu, never a mutex held across the
    // callbacks: the host audio thread must not block on anything a non-audio
    // thread holds while it calls the title, because the title's callback may
    // call back into a host voice, which takes the host engine lock the audio
    // thread is already holding there. So a thread that cannot take ownership
    // records its ends and returns, and the owner drains them in submit order
    // before it releases ownership. end_mu is never held across a host call or
    // a guest callback.
    std::mutex end_mu;
    std::condition_variable end_cv;
    bool delivery_owned = false;
    std::thread::id delivery_owner{};
    // Nesting depth of the owning thread, so a title that re-enters the voice
    // API from its own buffer end callback keeps the callback order intact.
    uint32_t delivery_depth = 0;
    std::deque<EndEntry> end_order;
    std::array<DecodedBlock, kMaxDecodedBlocks> slots{};
    std::array<std::atomic<uint64_t>, kDecodedSlotWords> active_bits{};
    std::deque<LiveBlock> live;
    std::deque<PendingBlock> pending;
    size_t live_bytes = 0;
    uint64_t next_seq = 1;
    uint32_t decoded_blocks = 0;
    uint32_t rejected_blocks = 0;
    uint32_t decoded_frames = 0;
    Xma2DecodeWorker* worker = nullptr;
    bool sync_decode = true;
    bool closing = false;

    Xma2DecodeState() {
        for (auto& word : active_bits) word.store(0, std::memory_order_relaxed);
    }

    bool SlotActive(size_t slot) const {
        return (active_bits[slot / 64].load(std::memory_order_relaxed) & (uint64_t{1} << (slot % 64))) != 0;
    }

    bool TryAcquireSlot(size_t slot) {
        std::atomic<uint64_t>& word = active_bits[slot / 64];
        const uint64_t bit = uint64_t{1} << (slot % 64);
        uint64_t current = word.load(std::memory_order_relaxed);
        while ((current & bit) == 0) {
            if (word.compare_exchange_weak(current, current | bit, std::memory_order_acq_rel,
                                           std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    // The first clear bit of the active-slot bitset, or kMaxDecodedBlocks when
    // every slot is held by a block the host may still be reading.
    size_t AcquireSlot() {
        for (size_t slot = 0; slot < kMaxDecodedBlocks; ++slot) {
            if (!SlotActive(slot) && TryAcquireSlot(slot)) return slot;
        }
        return kMaxDecodedBlocks;
    }

    void ReleaseSlot(size_t slot) {
        active_bits[slot / 64].fetch_and(~(uint64_t{1} << (slot % 64)), std::memory_order_acq_rel);
    }

    bool HasRoomFor(size_t bytes) const {
        return live.size() < kMaxDecodedBlocks && live_bytes + bytes <= kMaxDecodedBytes;
    }

    // The block whose handle the host passed back, or null when the handle is
    // not one of this voice's slots.
    DecodedBlock* BlockForHostHandle(const void* handle) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(slots.data());
        const uintptr_t p = reinterpret_cast<uintptr_t>(handle);
        if (p < base || p >= base + sizeof(slots)) return nullptr;
        const uintptr_t offset = p - base;
        if (offset % sizeof(DecodedBlock) != 0) return nullptr;
        return &slots[offset / sizeof(DecodedBlock)];
    }

    // The title's own context for a handle the host carries back.
    void* GuestContextOf(void* host_handle) {
        DecodedBlock* entry = BlockForHostHandle(host_handle);
        if (!entry) return host_handle;
        return entry->guest_context.load(std::memory_order_relaxed);
    }

    // The title's context for a buffer the host is still working with. Returns
    // null when the block was already reported finished and reclaimed.
    void* ActiveGuestContext(void* host_handle) {
        DecodedBlock* entry = BlockForHostHandle(host_handle);
        if (!entry) return host_handle;
        if (entry->host_done.load(std::memory_order_acquire)) return nullptr;
        return entry->guest_context.load(std::memory_order_relaxed);
    }

    // Called by the voice callback when the host voice reports a buffer ended.
    // Runs on the host audio thread and takes no state.mu lock, so it cannot
    // deadlock with a submitting thread that is waiting on the host engine. The
    // title's context is read before the block is released, so a slot reused
    // right after this call cannot change what the title receives. slot_out is
    // kMaxDecodedBlocks when the handle is not one of this voice's slots.
    bool CompleteHostBuffer(void* host_handle, void*& guest_context, size_t& slot_out) {
        slot_out = kMaxDecodedBlocks;
        DecodedBlock* entry = BlockForHostHandle(host_handle);
        if (!entry) {
            guest_context = host_handle;
            return true;
        }
        if (entry->host_done.load(std::memory_order_acquire)) return false;
        guest_context = entry->guest_context.load(std::memory_order_relaxed);
        slot_out = static_cast<size_t>(entry - slots.data());
        entry->host_done.store(true, std::memory_order_release);
        return true;
    }

    // Frees every slot whose host buffer has been reported finished. Blocks the
    // host has not reported on yet stay live, so the heap keeps every block the
    // system engine may still be reading.
    void ReclaimFinished() {
        for (auto it = live.begin(); it != live.end();) {
            DecodedBlock& entry = slots[it->slot];
            if (!entry.host_done.load(std::memory_order_acquire)) {
                ++it;
                continue;
            }
            entry.pcm.reset();
            entry.guest_context.store(nullptr, std::memory_order_relaxed);
            entry.host_done.store(false, std::memory_order_relaxed);
            live_bytes -= it->bytes;
            ReleaseSlot(it->slot);
            it = live.erase(it);
        }
    }

    // How a delivery attempt ended: the caller owns delivery and must deliver
    // the popped `due` ends, or another thread owns delivery and the ends the
    // caller recorded stay queued for that owner.
    enum class Delivery { kOwned, kDeferred };

    void AppendEndEntry(bool host, size_t slot, void* guest_context) {
        std::lock_guard<std::mutex> lock(end_mu);
        end_order.push_back(EndEntry{host, false, slot, guest_context});
    }

    // Replaces the host entry for `slot` with a dropped entry, after the host
    // refused the buffer.
    void ConvertHostEndToDropped(size_t slot, void* guest_context) {
        std::lock_guard<std::mutex> lock(end_mu);
        for (EndEntry& entry : end_order) {
            if (entry.host && entry.slot == slot) {
                entry.host = false;
                entry.host_ended = false;
                entry.slot = 0;
                entry.guest_context = guest_context;
                return;
            }
        }
        end_order.push_back(EndEntry{false, false, 0, guest_context});
    }

    // Pops every buffer end that is due now into `due`, in submit order: every
    // leading dropped entry and every leading host entry the host has reported
    // ended. A host entry still waiting on the host holds the entries behind
    // it (host FIFO holds its turn). Caller holds end_mu.
    void PopDueEndsLocked(std::vector<void*>& due) {
        while (!end_order.empty()) {
            const EndEntry& front = end_order.front();
            if (front.host && !front.host_ended) break;
            due.push_back(front.guest_context);
            end_order.pop_front();
        }
    }

    // Records a host-reported buffer end. The queued host entry for `slot`
    // (async decode) takes the end and becomes due; without one (synchronous
    // decode, or a handle that is not one of this voice's slots) a host-ended
    // entry is appended in queue order. Caller holds end_mu.
    void RecordHostEndLocked(bool have_slot, size_t slot, void* guest_context) {
        if (have_slot) {
            for (EndEntry& entry : end_order) {
                if (entry.host && entry.slot == slot && !entry.host_ended) {
                    entry.host_ended = true;
                    entry.guest_context = guest_context;
                    return;
                }
            }
        }
        end_order.push_back(EndEntry{true, true, have_slot ? slot : 0, guest_context});
    }

    // Host audio thread: records the buffer end and, when no other thread owns
    // delivery, takes ownership and pops the due ends. Never waits: when
    // another thread owns delivery the end stays queued and false is returned,
    // and that owner delivers it before it releases ownership.
    bool AudioHostEnd(bool have_slot, size_t slot, void* guest_context, std::vector<void*>& due) {
        std::lock_guard<std::mutex> lock(end_mu);
        RecordHostEndLocked(have_slot, slot, guest_context);
        const std::thread::id self = std::this_thread::get_id();
        if (delivery_owned && delivery_owner != self) return false;
        if (delivery_owned) {
            ++delivery_depth;  // re-entered on the owning thread from a callback
        } else {
            delivery_owned = true;
            delivery_owner = self;
            delivery_depth = 1;
        }
        due.clear();
        PopDueEndsLocked(due);
        return true;
    }

    // Takes delivery ownership and pops every due end into `due`. With `wait`
    // false it never blocks and returns kDeferred when another thread owns
    // delivery. With `wait` true it waits for the owner to finish its batch;
    // the owner only ever waits when it is not the audio thread, and the audio
    // thread never waits, so this cannot cycle. Re-entering on the owning
    // thread is a nested batch that keeps the callback order.
    Delivery BeginDelivery(bool wait, std::vector<void*>& due) {
        std::unique_lock<std::mutex> lock(end_mu);
        const std::thread::id self = std::this_thread::get_id();
        if (delivery_owned && delivery_owner != self) {
            if (!wait) return Delivery::kDeferred;
            end_cv.wait(lock, [this] { return !delivery_owned; });
            delivery_owned = true;
            delivery_owner = self;
            delivery_depth = 1;
        } else if (delivery_owned) {
            ++delivery_depth;
        } else {
            delivery_owned = true;
            delivery_owner = self;
            delivery_depth = 1;
        }
        due.clear();
        PopDueEndsLocked(due);
        return Delivery::kOwned;
    }

    // Pops every due end into `due` while this thread owns delivery, keeping
    // ownership. Returns false when nothing is due.
    bool PopDueEndsOwned(std::vector<void*>& due) {
        std::lock_guard<std::mutex> lock(end_mu);
        due.clear();
        PopDueEndsLocked(due);
        return !due.empty();
    }

    // Owner drain step: pops every due end into `due`. When nothing is due the
    // batch ends: a nested batch drops one nest level, and the owning batch
    // releases ownership and wakes a thread waiting to take it, so an end
    // another thread recorded during the callbacks is never stranded.
    // Returns true when the batch ended, false when `due` must be delivered
    // and the owner calls again.
    bool DrainOwned(std::vector<void*>& due) {
        std::lock_guard<std::mutex> lock(end_mu);
        due.clear();
        PopDueEndsLocked(due);
        if (!due.empty()) return false;
        if (delivery_depth > 1) {
            --delivery_depth;
            return true;
        }
        delivery_owned = false;
        delivery_owner = std::thread::id{};
        delivery_depth = 0;
        end_cv.notify_all();
        return true;
    }

    bool OverlapsLive(const void* data, size_t bytes) const {
        for (const LiveBlock& entry : live) {
            if (RangesOverlap(data, bytes, entry.guest_data, entry.guest_bytes)) return true;
            const std::shared_ptr<const std::vector<float>>& block = slots[entry.slot].pcm;
            if (block && RangesOverlap(data, bytes, block->data(), block->size() * sizeof(float))) {
                return true;
            }
        }
        for (const PendingBlock& entry : pending) {
            if (RangesOverlap(data, bytes, entry.guest_data, entry.guest_bytes)) return true;
        }
        return false;
    }

    // The host voice is gone once this runs (after its destroy call returned),
    // so every block is safe to drop, reported finished or not.
    void Clear() {
        {
            std::lock_guard<std::mutex> end_lock(end_mu);
            end_order.clear();
        }
        std::lock_guard<std::mutex> lock(mu);
        for (const LiveBlock& entry : live) {
            DecodedBlock& block = slots[entry.slot];
            block.pcm.reset();
            block.guest_context.store(nullptr, std::memory_order_relaxed);
            block.host_done.store(false, std::memory_order_relaxed);
            ReleaseSlot(entry.slot);
        }
        live.clear();
        pending.clear();
        live_bytes = 0;
    }
};

// ---- bridges: host -> title callback objects --------------------------------

struct CallbackBridge {
    void* const* vtbl;  // what the host calls
    void* guest;        // the title's callback object, may be null
    Xma2DecodeState* xma2 = nullptr;  // set on an XMA2 voice: translates block handles
    Xma2DecodeWorker* worker = nullptr;  // set on the internal decode-completion callback
    EngineProxy* owner = nullptr;  // set on the internal live AV-sync pass callback (issue #933)
};

void WINAPI VoiceCbPassStart(CallbackBridge* b, uint32_t bytes) {
    XA2_TRACE(4, "voice callback %p: processing pass start, %u bytes required", b->guest, bytes);
    if (b->guest) VCall<void>(b->guest, 0, bytes);
}
void WINAPI VoiceCbPassEnd(CallbackBridge* b) {
    if (b->guest) VCall<void>(b->guest, 1);
}
void WINAPI VoiceCbStreamEnd(CallbackBridge* b) {
    XA2_TRACE(4, "voice callback %p: stream end", b->guest);
    if (b->guest) VCall<void>(b->guest, 2);
}
void WINAPI VoiceCbBufferStart(CallbackBridge* b, void* ctx) {
    if (b->xma2) ctx = b->xma2->ActiveGuestContext(ctx);
    XA2_TRACE(4, "voice callback %p: buffer start, context %p", b->guest, ctx);
    if (b->guest) VCall<void>(b->guest, 3, ctx);
}
// Calls the title's OnBufferEnd (slot 4) for each context, in order. The
// caller owns delivery, so no other thread calls the title's buffer end
// callback for this voice at the same time.
void DeliverBufferEnds(void* guest, const std::vector<void*>& contexts) {
    for (void* c : contexts) {
        XA2_TRACE(4, "voice callback %p: buffer end, context %p", guest, c);
        VCall<void, void*>(guest, 4, c);
    }
}

// Delivers every due end while the caller owns delivery and keeps ownership.
void DrainOwnedEnds(void* guest, Xma2DecodeState& state) {
    std::vector<void*> due;
    while (state.PopDueEndsOwned(due)) DeliverBufferEnds(guest, due);
}

// Ends an owned delivery batch: delivers any end another thread recorded while
// the last callbacks ran, then releases ownership (or drops one nest level).
void ReleaseDelivery(void* guest, Xma2DecodeState& state) {
    std::vector<void*> due;
    while (!state.DrainOwned(due)) DeliverBufferEnds(guest, due);
}

void WINAPI VoiceCbBufferEnd(CallbackBridge* b, void* ctx) {
    if (!b->xma2) {
        XA2_TRACE(4, "voice callback %p: buffer end, context %p", b->guest, ctx);
        if (b->guest) VCall<void>(b->guest, 4, ctx);
        return;
    }
    // On an XMA2 voice the host context is the decoded block's handle: reading
    // it here is what lets the shim know the host is done with the PCM. The
    // ordered end queue then delivers this buffer's guest callback together
    // with any dropped buffers ahead of it in submit order.
    Xma2DecodeState& state = *b->xma2;
    size_t slot = kMaxDecodedBlocks;
    void* guest_context = nullptr;
    if (!state.CompleteHostBuffer(ctx, guest_context, slot)) return;
    // Voices without a guest callback queue no end entries (see CompleteDecodedJob).
    if (!b->guest) return;
    // The host calls this on its audio thread with the engine lock held, so it
    // must not wait on a thread that is calling the title's callbacks: when a
    // flush or drain thread owns delivery, the end is recorded on its ordered
    // entry and that owner delivers it before the flush returns.
    std::vector<void*> due;
    if (!state.AudioHostEnd(slot != kMaxDecodedBlocks, slot, guest_context, due)) return;
    DeliverBufferEnds(b->guest, due);
    ReleaseDelivery(b->guest, state);
}
void WINAPI VoiceCbLoopEnd(CallbackBridge* b, void* ctx) {
    if (b->xma2) ctx = b->xma2->ActiveGuestContext(ctx);
    if (b->guest) VCall<void>(b->guest, 5, ctx);
}
void WINAPI VoiceCbError(CallbackBridge* b, void* ctx, int32_t hr) {
    if (b->xma2) ctx = b->xma2->ActiveGuestContext(ctx);
    if (b->guest) VCall<void>(b->guest, 6, ctx, hr);
}
void* const kVoiceCallbackVtbl[] = {
    reinterpret_cast<void*>(&VoiceCbPassStart), reinterpret_cast<void*>(&VoiceCbPassEnd),
    reinterpret_cast<void*>(&VoiceCbStreamEnd), reinterpret_cast<void*>(&VoiceCbBufferStart),
    reinterpret_cast<void*>(&VoiceCbBufferEnd), reinterpret_cast<void*>(&VoiceCbLoopEnd),
    reinterpret_cast<void*>(&VoiceCbError),
};

void WINAPI EngineCbPassStart(CallbackBridge* b) { VCall<void>(b->guest, 0); }
void WINAPI EngineCbPassEnd(CallbackBridge* b) { VCall<void>(b->guest, 1); }
void WINAPI EngineCbCriticalError(CallbackBridge* b, int32_t hr) { VCall<void>(b->guest, 2, hr); }
void* const kEngineCallbackVtbl[] = {
    reinterpret_cast<void*>(&EngineCbPassStart), reinterpret_cast<void*>(&EngineCbPassEnd),
    reinterpret_cast<void*>(&EngineCbCriticalError),
};

struct VoiceProxy {
    void* const* vtbl;
    void* host = nullptr;  // host IXAudio2Voice
    VoiceKind kind = VoiceKind::kSource;
    CallbackBridge* callback = nullptr;
    EngineProxy* engine = nullptr;
    // Slot state of the title's effect chain, in the order the title passed it.
    uint32_t effect_count = 0;
    // True when the host voice accepted the chain and its DSP is running it, so
    // the effect calls go to the host instead of this state.
    bool host_effects = false;
    EffectSlot effects[kMaxEffectSlots];
    // Set on a source voice whose format is XMA2: its packets are decoded here
    // and the host voice is fed the PCM it can play.
    std::unique_ptr<Xma2DecodeState> xma2;
    // The console format the title asked for, so GetVoiceDetails answers it
    // instead of the PCM format the host voice was created with.
    uint16_t guest_channels = 0;
    uint32_t guest_sample_rate = 0;
    // The guest frame stride, so a submitted buffer's frames are counted for
    // the live AV-sync feed at the submission boundary (issue #933).
    uint32_t guest_block_align = 0;
    // True while the voice is started, so the engine knows a source voice is
    // playing (issue #933) and the guest-side effect pass (issue #1114) skips
    // a source voice that is not started.
    std::atomic<bool> started{false};
    // Issue #1114: the creation format the guest-side effect chain locks an
    // object with, matching the silent output engine's rule: 16-bit PCM for a
    // PCM16 source voice, 32-bit IEEE float for a float, decoder-fed or mixing
    // voice.
    uint16_t effect_channels = 0;
    uint32_t effect_sample_rate = 0;
    uint16_t effect_format_tag = kWaveFormatIeeeFloat;
    uint16_t effect_bits = 32;
    // Issue #1203: the block the guest-side chain last produced (the mix block
    // the output path would consume), kept for the effect-block readback.
    std::vector<uint8_t> mix_block;
};

struct EngineProxy {
    void* const* vtbl;
    std::atomic<uint32_t> refs{1};
    std::atomic<void*> host{nullptr};  // host IXAudio2, or the silent engine
    std::atomic<bool> silent{false};
    // Issue #1114: guards the guest-side effect slots and the pass that runs
    // them, and the voice list the pass walks. Recursive so a title's effect
    // object can call back into the voice API on the audio thread.
    std::recursive_mutex guest_effects_mu;
    // True once the internal guest-side effect pass bridge is registered on
    // the host engine, the first time a voice falls back to a guest-side
    // chain. Guarded by mu like the rest of callbacks.
    bool guest_effect_bridge = false;
    // Issue #933: the guest output path's live AV-sync feed. Null with the
    // evidence switch off and on an engine whose host is the silent output
    // engine, which feeds the same live accumulator on its own pass thread.
    blackwall::audio::GuestAvSyncFeed* av_feed = nullptr;
    // Started source voices, so an idle engine reports no audio pass.
    std::atomic<uint32_t> started_sources{0};
    std::mutex mu;
    std::vector<CallbackBridge*> callbacks;
    std::vector<VoiceProxy*> voices;  // not yet destroyed by the title
    std::vector<void*> retired_hosts;  // kept until release: voices may still use them
    Xma2DecodeWorker* decode_worker = nullptr;
    bool xma2_sync_decode = true;
    bool xma2_used = false;
};

// ---- guest-side effect chain (issue #1114) -----------------------------------
//
// When the host engine refuses a voice's effect chain the proxy keeps the
// bounded 8-slot chain guest-side. The title's effect objects are its own
// IXAPO implementations, so the proxy runs them itself over each 10 ms pass's
// block, in slot order, the way the silent output engine runs an accepted
// chain on the quiet path, and no host effect call is made. Every call into a
// title's object goes through one scalar-only frame with a structured-exception
// handler and a C++ catch, so a fault or a throw is caught at the call and the
// slot is left out of the chain with the block passing through it unchanged.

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
EffectWaveFormat GuestEffectFormat(const VoiceProxy& v, uint32_t channels) {
    EffectWaveFormat format{};
    const bool pcm16 = v.effect_format_tag == kWaveFormatPcm && v.effect_bits == 16;
    format.format_tag = pcm16 ? kWaveFormatPcm : kWaveFormatIeeeFloat;
    format.channels = static_cast<uint16_t>(channels);
    format.sample_rate = v.effect_sample_rate;
    format.bits_per_sample = pcm16 ? 16 : 32;
    format.block_align = static_cast<uint16_t>(channels * (format.bits_per_sample / 8));
    format.avg_bytes_per_second = v.effect_sample_rate * format.block_align;
    format.extra_size = 0;
    return format;
}

// Unlocks a slot's effect and forgets its lock state. A fault is counted and
// swallowed: the voice is being destroyed or its chain replaced.
void UnlockGuestEffectSlot(EffectSlot& slot) {
    if (slot.locked && slot.effect != nullptr) {
        int faulted = 0;
        InvokeEffect(slot.effect, kXapoUnlockForProcess, 0, 0, 0, 0, 0, &faulted);
        if (faulted) g_guest_effect_failures.fetch_add(1, std::memory_order_relaxed);
    }
    slot.locked = false;
}

// Hands parameter bytes to the effect object's own IXAPOParameters interface the
// way a host engine does (QueryInterface, SetParameters, Release). An object
// that does not expose IXAPOParameters keeps the bytes in the slot state only,
// which is what the title reads back from GetEffectParameters.
void DeliverGuestEffectParameters(EffectSlot& slot, const uint8_t* bytes, uintptr_t count) {
    if (slot.effect == nullptr || slot.failed) return;
    void* parameters = nullptr;
    int faulted = 0;
    const int32_t hr = static_cast<int32_t>(InvokeEffect(
        slot.effect, kXapoQueryInterface, reinterpret_cast<uintptr_t>(&kIidXapoParameters),
        reinterpret_cast<uintptr_t>(&parameters), 0, 0, 0, &faulted));
    if (faulted) {
        g_guest_effect_failures.fetch_add(1, std::memory_order_relaxed);
        slot.failed = true;
        return;
    }
    if (hr < 0 || parameters == nullptr) return;
    InvokeEffect(parameters, kXapoParametersSet, reinterpret_cast<uintptr_t>(bytes), count, 0, 0, 0, &faulted);
    if (faulted) {
        g_guest_effect_failures.fetch_add(1, std::memory_order_relaxed);
        slot.failed = true;
    }
    int release_faulted = 0;
    InvokeEffect(parameters, kXapoRelease, 0, 0, 0, 0, 0, &release_faulted);
    if (release_faulted) g_guest_effect_failures.fetch_add(1, std::memory_order_relaxed);
}

// Runs one voice's guest-side chain over one 10 ms pass's block. The host
// engine refused the chain, so the title's own objects run in chain order,
// honouring each slot's enabled state, output channel count and stored
// parameters, bounded by the console ceiling of 8 slots and the block and
// channel ceilings above. When the output path has real samples (a source
// voice on the silent output engine) the chain runs over the real pass block
// and its output is written back into the mix block the output path would
// consume; otherwise the block is silence with the pass's frame count and the
// voice's creation format, as before (issue #1203). A slot whose lock is
// refused or whose call faults is left out of the chain from then on and the
// block passes through it unchanged. The caller holds guest_effects_mu.
void ProcessGuestEffects(VoiceProxy& v) {
    bool any_enabled = false;
    for (const EffectSlot& slot : v.effects) {
        if (slot.enabled && slot.effect != nullptr && !slot.failed) {
            any_enabled = true;
            break;
        }
    }
    if (!any_enabled) return;

    const uint64_t nominal = static_cast<uint64_t>(v.effect_sample_rate) * 10u / 1000u;
    const uint32_t frames = static_cast<uint32_t>(
        nominal == 0 ? 1u : (nominal > kMaxEffectBlockFrames ? kMaxEffectBlockFrames : nominal));
    const uint32_t sample_bytes = (v.effect_format_tag == kWaveFormatPcm && v.effect_bits == 16) ? 2u : 4u;
    uint32_t in_channels = v.effect_channels;
    if (in_channels == 0 || in_channels > kMaxEffectChannels) return;
    std::vector<uint8_t> first_block;
    std::vector<uint8_t> second_block;
    std::vector<uint8_t>* in = &first_block;
    std::vector<uint8_t>* out = &second_block;
    const size_t block_bytes = static_cast<size_t>(frames) * in_channels * sample_bytes;
    first_block.assign(block_bytes, 0);
    // Issue #1203: read the real pass block from the silent output engine when
    // the voice is a source on that engine; otherwise the block stays silence.
    bool real_block = false;
    if (v.kind == VoiceKind::kSource && v.engine != nullptr && v.host != nullptr &&
        v.engine->silent.load(std::memory_order_relaxed)) {
        const uint32_t copied =
            BlackwallNullVoiceMixBlock(v.host, first_block.data(), static_cast<uint32_t>(block_bytes));
        real_block = copied != 0;
    }
    if (real_block) {
        g_guest_effect_real_passes.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_guest_effect_silence_passes.fetch_add(1, std::memory_order_relaxed);
    }
    g_guest_effect_passes.fetch_add(1, std::memory_order_relaxed);

    for (EffectSlot& slot : v.effects) {
        if (!slot.enabled || slot.effect == nullptr || slot.failed) continue;
        const uint32_t out_channels = slot.output_channels != 0 ? slot.output_channels : in_channels;
        if (out_channels == 0 || out_channels > kMaxEffectChannels) {
            g_guest_effect_failures.fetch_add(1, std::memory_order_relaxed);
            slot.failed = true;
            continue;
        }
        out->assign(static_cast<size_t>(frames) * out_channels * sample_bytes, 0);
        if (!slot.locked) {
            EffectWaveFormat in_format = GuestEffectFormat(v, in_channels);
            EffectWaveFormat out_format = GuestEffectFormat(v, out_channels);
            EffectLockedParams in_locked{&in_format, frames};
            EffectLockedParams out_locked{&out_format, frames};
            int faulted = 0;
            const int32_t hr = static_cast<int32_t>(InvokeEffect(
                slot.effect, kXapoLockForProcess, 1u, reinterpret_cast<uintptr_t>(&in_locked), 1u,
                reinterpret_cast<uintptr_t>(&out_locked), 0, &faulted));
            if (faulted) {
                g_guest_effect_failures.fetch_add(1, std::memory_order_relaxed);
                slot.failed = true;
                continue;
            }
            if (hr < 0) {
                g_guest_effect_failures.fetch_add(1, std::memory_order_relaxed);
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
            g_guest_effect_failures.fetch_add(1, std::memory_order_relaxed);
            slot.failed = true;
            continue;
        }
        std::swap(in, out);
        in_channels = out_channels;
    }
    // Issue #1203: the chain's final block is the mix block the output path
    // would consume. Keep it for readback, and write it back into the silent
    // host voice's block when the pass had real samples.
    v.mix_block = *in;
    if (real_block && v.host != nullptr) {
        BlackwallNullVoiceWriteMixBlock(v.host, in->data(), static_cast<uint32_t>(in->size()));
    }
}

// One host processing pass drives every voice whose chain the host refused.
// A source voice runs its guest-side chain only while started; a submix or
// mastering voice runs it every pass, matching the silent output engine's
// quiet path. No host engine call is made from here. Runs at the host's pass
// end so the silent output engine has already produced this pass's real block.
void RunGuestEffectPasses(EngineProxy* e) {
    std::lock_guard<std::recursive_mutex> lock(e->guest_effects_mu);
    for (VoiceProxy* v : e->voices) {
        if (v->host_effects || v->effect_count == 0) continue;
        if (v->kind == VoiceKind::kSource && !v->started.load(std::memory_order_relaxed)) continue;
        ProcessGuestEffects(*v);
    }
}

void WINAPI GuestEffectPassStart(CallbackBridge*) {}
void WINAPI GuestEffectPassEnd(CallbackBridge* b) {
    if (b->owner != nullptr) RunGuestEffectPasses(b->owner);
}
void WINAPI GuestEffectPassCriticalError(CallbackBridge*, int32_t) {}
void* const kGuestEffectPassVtbl[] = {
    reinterpret_cast<void*>(&GuestEffectPassStart),
    reinterpret_cast<void*>(&GuestEffectPassEnd),
    reinterpret_cast<void*>(&GuestEffectPassCriticalError),
};

// Registers the internal pass bridge on the host engine once, the first time a
// voice falls back to a guest-side chain. Engine mu held; the host call adds a
// callback, it does not call one.
void EnsureGuestEffectBridgeLocked(EngineProxy* e) {
    if (e->guest_effect_bridge) return;
    auto* bridge = new CallbackBridge{kGuestEffectPassVtbl, nullptr, nullptr, nullptr, e};
    const int32_t hr = VCall<int32_t, void*>(e->host, 3, bridge);
    if (hr < 0) {
        delete bridge;
        return;
    }
    e->callbacks.push_back(bridge);
    e->guest_effect_bridge = true;
}

// One FIFO decode worker per engine. Submit copies the descriptor and returns;
// the worker decodes in submit order and parks results on `completed`, which
// the internal host pass callback drains in order on the existing 10 ms pass.
struct Xma2DecodeWorker {
    struct Job {
        Xma2DecodeState* state = nullptr;
        VoiceProxy* voice = nullptr;
        SourceBufferDesc guest{};
        uint64_t seq = 0;
        std::shared_ptr<std::vector<float>> pcm;
        uint32_t frames = 0;
        bool decoded = false;
        bool counted = false;
        std::atomic<bool> cancelled{false};
    };

    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable idle_cv;
    std::deque<std::shared_ptr<Job>> queue;
    std::deque<std::shared_ptr<Job>> completed;
    std::shared_ptr<Job> active;
    std::thread thread;
    bool stop = false;
    std::atomic<bool> stop_requested{false};

    Xma2DecodeWorker();
    ~Xma2DecodeWorker();
    bool Enqueue(std::shared_ptr<Job> job);
    void CancelVoice(Xma2DecodeState* state);
    void Drain();
    void Stop();

private:
    void Run();
    void ReleaseCountedLocked(Job& job);
};

// The internal host engine callback drains completed XMA2 decode jobs in submit
// order on the existing 10 ms pass.
void WINAPI XmaPassStart(CallbackBridge* b) {
    if (b->worker) b->worker->Drain();
}
void WINAPI XmaPassEnd(CallbackBridge*) {}
void WINAPI XmaPassCriticalError(CallbackBridge*, int32_t) {}
void* const kXmaPassVtbl[] = {
    reinterpret_cast<void*>(&XmaPassStart),
    reinterpret_cast<void*>(&XmaPassEnd),
    reinterpret_cast<void*>(&XmaPassCriticalError),
};

// Issue #933: one host processing pass of the guest output path reported to the
// live AV-sync feed. The guest path feeds the accumulator only while its host
// is the real output engine and at least one source voice is started: an engine
// on the silent output engine is fed by that engine itself and must not record
// the same pass twice. One steady clock read per pass, never per sample, and
// nothing at all while the evidence switch is off (no feed, no bridge).
void WINAPI AvPassStart(CallbackBridge* b) {
    EngineProxy* e = b->owner;
    if (e == nullptr || e->av_feed == nullptr) return;
    if (e->silent.load(std::memory_order_relaxed)) return;
    if (e->started_sources.load(std::memory_order_relaxed) == 0) return;
    e->av_feed->Step(blackwall::audio::AvSyncSteadyNowUs());
}
void WINAPI AvPassEnd(CallbackBridge*) {}
void WINAPI AvPassCriticalError(CallbackBridge*, int32_t) {}
void* const kAvPassVtbl[] = {
    reinterpret_cast<void*>(&AvPassStart),
    reinterpret_cast<void*>(&AvPassEnd),
    reinterpret_cast<void*>(&AvPassCriticalError),
};

// xaudio2_null_output.cpp
extern "C" void* BlackwallCreateNullXAudio2();

// Failures of CreateMasteringVoice that are about the call, not the device.
bool IsCallError(int32_t hr) {
    return hr == kInvalidArg || hr == static_cast<int32_t>(0x8007000Eu) ||  // E_OUTOFMEMORY
           hr == static_cast<int32_t>(0x88960001u);                         // XAUDIO2_E_INVALID_CALL
}

// Test-only hook for the silent fallback (issue #768): a harness switch, not a
// runner switch. A value starting with 1 makes the host mastering-voice create
// report a device failure, so a test drives the real fallback branch with no
// audio device present.
bool XAudio2TestForceFallback() {
    const char* v = std::getenv("BLACKWALL_XAUDIO2_TEST_FORCE_FALLBACK");
    return v != nullptr && v[0] == '1';
}

// Test-only hook for the guest-side effect chain (issue #1114): a harness
// switch, not a runner switch. A value starting with 1 makes VoiceSetEffectChain
// act as a host that refuses the chain (the chain is never forwarded), so a
// test drives the real guest-side fallback branch with no host that refuses.
bool XAudio2TestRefuseChain() {
    const char* v = std::getenv("BLACKWALL_XAUDIO2_TEST_REFUSE_CHAIN");
    return v != nullptr && v[0] == '1';
}

// A host audio device failure (HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) that is
// not a call error, so it takes the silent fallback branch.
constexpr int32_t kHostAudioUnavailable = static_cast<int32_t>(0x80070490u);

extern void* const kSourceVoiceVtbl[29];
extern void* const kSubmixVoiceVtbl[19];
extern void* const kMasteringVoiceVtbl[20];

bool IsVoiceProxy(const void* p) {
    if (!p) return false;
    void* const* v = *reinterpret_cast<void* const* const*>(p);
    return v == kSourceVoiceVtbl || v == kSubmixVoiceVtbl || v == kMasteringVoiceVtbl;
}

// Rewrites a title's send list to host voices. False if an entry is not one
// of this module's voices.
bool TranslateSends(const VoiceSends* in, VoiceSends* out, std::vector<SendDescriptor>* storage) {
    storage->clear();
    if (in->send_count != 0 && !in->sends) return false;
    for (uint32_t i = 0; i < in->send_count; ++i) {
        if (!IsVoiceProxy(in->sends[i].output_voice)) return false;
        storage->push_back({in->sends[i].flags, static_cast<VoiceProxy*>(in->sends[i].output_voice)->host});
    }
    out->send_count = in->send_count;
    out->sends = storage->empty() ? nullptr : storage->data();
    return true;
}

// ---- voices ------------------------------------------------------------------
// Slot numbers and signatures are those of IXAudio2Voice, IXAudio2SourceVoice
// and IXAudio2MasteringVoice in xaudio2.h. Voices have no IUnknown.

// Same call on the host voice, same arguments.
template <int Slot, typename Ret, typename... Args>
Ret WINAPI VoiceForward(VoiceProxy* v, Args... args) {
    XA2_TRACE(1, "voice slot %d first used", Slot);
    return VCall<Ret, Args...>(v->host, Slot, args...);
}

// A destination voice argument: null means "the only output voice".
bool HostDestination(void* guest_voice, void** host_voice) {
    *host_voice = nullptr;
    if (!guest_voice) return true;
    if (!IsVoiceProxy(guest_voice)) return false;
    *host_voice = static_cast<VoiceProxy*>(guest_voice)->host;
    return true;
}

int32_t WINAPI VoiceSetOutputVoices(VoiceProxy* v, const VoiceSends* sends) {
    if (!sends) return VCall<int32_t, const VoiceSends*>(v->host, 1, nullptr);
    VoiceSends host_sends{};
    std::vector<SendDescriptor> storage;
    if (!TranslateSends(sends, &host_sends, &storage)) return kInvalidArg;
    return VCall<int32_t, const VoiceSends*>(v->host, 1, &host_sends);
}

// Installs the title's effect chain on the voice.
//
// The chain is forwarded to the host voice first: the title's effect objects are
// its own IXAPO implementations in this process, so the host engine can call
// them and its DSP runs for real. The silent output engine accepts the chain as
// well and runs the title's objects itself over every 10 ms pass, so a run
// without an audio device still executes them. Only when the host refuses the
// chain (an effect object it cannot drive, or an XAPO its runtime will not
// accept) does the voice fall back to keeping the chain guest-side: the slot
// count, each slot's initial state and the parameters a later
// SetEffectParameters stores are still answered from this state, and the
// guest-side pass (issue #1114) runs the title's effect objects over each host
// processing pass, in slot order, with passthrough on any failure. No host
// effect call is made on that fallback path.
int32_t WINAPI VoiceSetEffectChain(VoiceProxy* v, const EffectChain* chain) {
    EngineProxy* engine = v->engine;
    if (!chain) {
        {
            std::lock_guard<std::recursive_mutex> lock(engine->guest_effects_mu);
            for (EffectSlot& slot : v->effects) {
                UnlockGuestEffectSlot(slot);
                slot = EffectSlot{};
                slot.enabled = false;
            }
            v->effect_count = 0;
            v->host_effects = false;
        }
        return VCall<int32_t, const EffectChain*>(v->host, 2, nullptr);
    }
    if (chain->effect_count > kMaxEffectSlots) {
        XA2_TRACE(8, "voice %p SetEffectChain(%u effects) -> E_INVALIDARG (max %u)", static_cast<void*>(v),
                  chain->effect_count, kMaxEffectSlots);
        return kInvalidArg;
    }
    if (chain->effect_count != 0 && !chain->effect_descriptors) return kInvalidArg;
    const auto* descs = static_cast<const EffectDescriptor*>(chain->effect_descriptors);
    for (uint32_t i = 0; i < chain->effect_count; ++i) {
        if (descs[i].effect == nullptr) return kInvalidArg;
    }

    // The guest descriptor has the same field order as the host's
    // XAUDIO2_EFFECT_DESCRIPTOR (object, initial state, output channels), so the
    // title's table is what the host is handed; the host keeps its own copy.
    // The guest-side state is installed after the host answered, under the
    // lock the guest pass takes, so a pass never sees a half-written chain.
    int32_t host_hr;
    if (XAudio2TestRefuseChain()) {
        host_hr = static_cast<int32_t>(0x80004005u);  // E_FAIL, a host refusal
    } else {
        host_hr = VCall<int32_t, const EffectChain*>(v->host, 2, chain);
    }
    if (host_hr < 0 && chain->effect_count != 0) {
        std::lock_guard<std::mutex> lock(engine->mu);
        EnsureGuestEffectBridgeLocked(engine);
    }
    {
        std::lock_guard<std::recursive_mutex> lock(engine->guest_effects_mu);
        for (uint32_t i = 0; i < kMaxEffectSlots; ++i) {
            EffectSlot& slot = v->effects[i];
            UnlockGuestEffectSlot(slot);
            slot.locked = false;
            slot.failed = false;
            slot.effect = i < chain->effect_count ? descs[i].effect : nullptr;
            slot.output_channels = i < chain->effect_count ? descs[i].output_channels : 0;
            slot.enabled = i < chain->effect_count ? descs[i].initial_state != 0 : false;
            if (i >= chain->effect_count) slot.parameters.clear();
        }
        v->effect_count = chain->effect_count;
        v->host_effects = host_hr >= 0;
    }
    XA2_TRACE(8, "voice %p SetEffectChain(%u effects): %s", static_cast<void*>(v), chain->effect_count,
              host_hr >= 0 ? "forwarded to the host voice"
                           : "host refused the chain, kept guest-side");
    // A host that cannot take the chain must not fail the title's call: the
    // chain is honoured from the guest-side state instead.
    return host_hr >= 0 ? host_hr : static_cast<int32_t>(0);
}

int32_t WINAPI VoiceEnableEffect(VoiceProxy* v, uint32_t slot, uint32_t op_set) {
    bool host_effects;
    {
        std::lock_guard<std::recursive_mutex> lock(v->engine->guest_effects_mu);
        if (slot >= v->effect_count) return kInvalidArg;
        v->effects[slot].enabled = true;
        host_effects = v->host_effects;
    }
    if (host_effects) return VCall<int32_t, uint32_t, uint32_t>(v->host, 3, slot, op_set);
    return kOk;
}

int32_t WINAPI VoiceDisableEffect(VoiceProxy* v, uint32_t slot, uint32_t op_set) {
    bool host_effects;
    {
        std::lock_guard<std::recursive_mutex> lock(v->engine->guest_effects_mu);
        if (slot >= v->effect_count) return kInvalidArg;
        v->effects[slot].enabled = false;
        host_effects = v->host_effects;
    }
    if (host_effects) return VCall<int32_t, uint32_t, uint32_t>(v->host, 4, slot, op_set);
    return kOk;
}

void WINAPI VoiceGetEffectState(VoiceProxy* v, uint32_t slot, int32_t* enabled) {
    if (!enabled) return;
    bool host_effects;
    {
        std::lock_guard<std::recursive_mutex> lock(v->engine->guest_effects_mu);
        if (slot >= v->effect_count) {
            *enabled = 0;
            return;
        }
        host_effects = v->host_effects;
        if (!host_effects) {
            *enabled = v->effects[slot].enabled ? 1 : 0;
            return;
        }
    }
    VCall<void, uint32_t, int32_t*>(v->host, 5, slot, enabled);
}

int32_t WINAPI VoiceSetEffectParameters(VoiceProxy* v, uint32_t slot, const void* params,
                                        uint32_t bytes, uint32_t op_set) {
    bool host_effects;
    {
        std::lock_guard<std::recursive_mutex> lock(v->engine->guest_effects_mu);
        if (slot >= v->effect_count) return kInvalidArg;
        if (bytes != 0 && !params) return kInvalidArg;
        EffectSlot& effect = v->effects[slot];
        effect.parameters.assign(static_cast<const uint8_t*>(params),
                                 static_cast<const uint8_t*>(params) + bytes);
        host_effects = v->host_effects;
        // On the guest-side fallback the effect object hears its own parameters
        // through its IXAPOParameters interface, as it would from any engine.
        if (!host_effects) DeliverGuestEffectParameters(effect, effect.parameters.data(), bytes);
    }
    XA2_TRACE(8, "voice %p SetEffectParameters(slot=%u, %u bytes)", static_cast<void*>(v), slot, bytes);
    if (host_effects) {
        return VCall<int32_t, uint32_t, const void*, uint32_t, uint32_t>(v->host, 6, slot, params, bytes,
                                                                       op_set);
    }
    (void)op_set;
    return kOk;
}

int32_t WINAPI VoiceGetEffectParameters(VoiceProxy* v, uint32_t slot, void* params, uint32_t bytes) {
    bool host_effects;
    {
        std::lock_guard<std::recursive_mutex> lock(v->engine->guest_effects_mu);
        if (slot >= v->effect_count) return kInvalidArg;
        if (bytes != 0 && !params) return kInvalidArg;
        host_effects = v->host_effects;
        if (!host_effects) {
            const std::vector<uint8_t>& stored = v->effects[slot].parameters;
            const size_t copy = stored.size() < bytes ? stored.size() : bytes;
            if (copy != 0) std::memcpy(params, stored.data(), copy);
            if (copy < bytes) std::memset(static_cast<uint8_t*>(params) + copy, 0, bytes - copy);
            return kOk;
        }
    }
    return VCall<int32_t, uint32_t, void*, uint32_t>(v->host, 7, slot, params, bytes);
}

// A source voice's own details: the stream layout the title asked for, over the
// host voice's creation and activity flags.
void WINAPI VoiceGetDetails(VoiceProxy* v, VoiceDetailsDesc* out) {
    if (!out) return;
    VoiceDetailsDesc host{};
    VCall<void, void*>(v->host, 0, &host);
    if (v->guest_channels != 0) {
        host.input_channels = v->guest_channels;
        host.input_sample_rate = v->guest_sample_rate;
    }
    *out = host;
}

int32_t WINAPI VoiceSetOutputFilterParameters(VoiceProxy* v, void* dest, const void* params, uint32_t op_set) {
    void* host_dest = nullptr;
    if (!HostDestination(dest, &host_dest)) return kInvalidArg;
    return VCall<int32_t, void*, const void*, uint32_t>(v->host, 10, host_dest, params, op_set);
}

void WINAPI VoiceGetOutputFilterParameters(VoiceProxy* v, void* dest, void* params) {
    void* host_dest = nullptr;
    if (!HostDestination(dest, &host_dest)) return;
    VCall<void, void*, void*>(v->host, 11, host_dest, params);
}

int32_t WINAPI VoiceSetOutputMatrix(VoiceProxy* v, void* dest, uint32_t src_channels, uint32_t dst_channels,
                                    const float* matrix, uint32_t op_set) {
    void* host_dest = nullptr;
    if (!HostDestination(dest, &host_dest)) return kInvalidArg;
    return VCall<int32_t, void*, uint32_t, uint32_t, const float*, uint32_t>(
        v->host, 16, host_dest, src_channels, dst_channels, matrix, op_set);
}

void WINAPI VoiceGetOutputMatrix(VoiceProxy* v, void* dest, uint32_t src_channels, uint32_t dst_channels,
                                 float* matrix) {
    void* host_dest = nullptr;
    if (!HostDestination(dest, &host_dest)) return;
    VCall<void, void*, uint32_t, uint32_t, float*>(v->host, 17, host_dest, src_channels, dst_channels, matrix);
}

// Clears the started state a source voice held, so an engine with no playing
// source reports no live audio pass (issue #933).
void NoteSourceStopped(VoiceProxy* v) {
    if (!v->started.exchange(false, std::memory_order_relaxed)) return;
    if (v->engine != nullptr) v->engine->started_sources.fetch_sub(1, std::memory_order_relaxed);
}

void WINAPI VoiceDestroy(VoiceProxy* v) {
    NoteSourceStopped(v);
    XA2_TRACE(16, "voice %p DestroyVoice", static_cast<void*>(v));
    if (v->xma2) {
        Xma2DecodeState& state = *v->xma2;
        // Take the host submission boundary first: this waits for an in-flight
        // completion host submit to finish, so no pre-destroy submit is still
        // running when the voice goes away. Closing and cancelling under the
        // same lock stops any later completion from submitting. host_mu is
        // released before the host destroy call: the host engine lock is held
        // across the pass callback that drains completions, so calling into the
        // host while holding host_mu would invert that order and deadlock.
        {
            std::lock_guard<std::recursive_mutex> host_lock(state.host_mu);
            std::lock_guard<std::mutex> lock(state.mu);
            state.closing = true;
            state.pending.clear();
            if (state.worker) state.worker->CancelVoice(&state);
        }
    }
    VCall<void>(v->host, 18);  // returns once no callback of this voice is running
    if (v->xma2) v->xma2->Clear();  // the host voice is gone: no live block is read again
    {
        // Wait for a guest-side effect pass that is inside this voice's chain
        // (issue #1114), unlock any slot it locked, then take the voice out of
        // the engine's list so no later pass sees it again.
        EngineProxy* engine = v->engine;
        std::lock_guard<std::recursive_mutex> effects_lock(engine->guest_effects_mu);
        for (EffectSlot& slot : v->effects) UnlockGuestEffectSlot(slot);
        {
            std::lock_guard<std::mutex> lock(engine->mu);
            auto& voices = engine->voices;
            for (auto it = voices.begin(); it != voices.end(); ++it) {
                if (*it == v) { voices.erase(it); break; }
            }
        }
        delete v->callback;
        delete v;
    }
}

int32_t WINAPI SourceStart(VoiceProxy* v, uint32_t flags, uint32_t op_set) {
    const int32_t hr = VCall<int32_t, uint32_t, uint32_t>(v->host, 19, flags, op_set);
    if (hr >= 0 && !v->started.exchange(true, std::memory_order_relaxed)) {
        if (v->engine != nullptr) {
            v->engine->started_sources.fetch_add(1, std::memory_order_relaxed);
            // Issue #933: the first started source voice reports its format
            // once; the live feed keeps the first rate pair and ignores a later
            // voice's format.
            if (v->engine->av_feed != nullptr) v->engine->av_feed->NoteVoiceFormat(v->guest_sample_rate);
        }
    }
    XA2_TRACE(8, "source voice %p Start(flags=0x%x, set=%u) -> 0x%08x", static_cast<void*>(v), flags, op_set,
              static_cast<uint32_t>(hr));
    return hr;
}

int32_t WINAPI SourceStop(VoiceProxy* v, uint32_t flags, uint32_t op_set) {
    const int32_t hr = VCall<int32_t, uint32_t, uint32_t>(v->host, 20, flags, op_set);
    if (hr >= 0) NoteSourceStopped(v);
    return hr;
}

// Declared here because the source voice's vtable names this before its body.
int32_t WINAPI SubmitXma2Buffer(VoiceProxy* v, const SourceBufferDesc& guest);

int32_t WINAPI SourceSubmitBuffer(VoiceProxy* v, const void* buffer, const void* buffer_wma) {
    if (v->xma2) {
        if (!buffer) return kInvalidArg;
        return SubmitXma2Buffer(v, *static_cast<const SourceBufferDesc*>(buffer));
    }
    const int32_t hr = VCall<int32_t, const void*, const void*>(v->host, 21, buffer, buffer_wma);
    if (buffer) {
        // XAUDIO2_BUFFER: Flags, AudioBytes, ..., LoopCount at +32.
        uint32_t flags, bytes, loops;
        std::memcpy(&flags, buffer, 4);
        std::memcpy(&bytes, static_cast<const uint8_t*>(buffer) + 4, 4);
        std::memcpy(&loops, static_cast<const uint8_t*>(buffer) + 32, 4);
        // Issue #933: the frames the host voice accepted are counted at the
        // guest submission boundary for the live AV-sync feed, using the guest
        // frame stride the title created the voice with.
        if (hr >= 0 && v->engine != nullptr && v->engine->av_feed != nullptr &&
            v->guest_block_align != 0) {
            v->engine->av_feed->NoteFramesQueued(bytes / v->guest_block_align);
        }
        XA2_TRACE(8, "source voice %p SubmitSourceBuffer(flags=0x%x, bytes=%u, loops=%u, wma=%p) -> 0x%08x",
                  static_cast<void*>(v), flags, bytes, loops, buffer_wma, static_cast<uint32_t>(hr));
    }
    return hr;
}

void RejectXma2Block(Xma2DecodeState& state) {
    ++state.rejected_blocks;
    g_xma2_rejected.fetch_add(1, std::memory_order_relaxed);
}

// Registers the decoded PCM block in the voice's fixed heap and fills the host
// descriptor. Called with state.mu held. Returns false after counting a
// rejection when the byte ceiling or the slot ceiling refuses the block.
bool RegisterDecodedBlockLocked(Xma2DecodeState& state, const SourceBufferDesc& guest,
                                const std::shared_ptr<const std::vector<float>>& block, uint32_t frames,
                                size_t& slot_out, SourceBufferDesc& host_out) {
    const size_t bytes = block->size() * sizeof(float);
    // The host reads the block while the voice plays it, so it stays in its
    // immutable heap slot until the host voice reports it finished (its buffer
    // end callback) or until the voice is destroyed. The heap never retires a
    // block the host still holds, and room is checked before a slot bit is
    // taken so a refused submission cannot leak a slot.
    if (bytes > kMaxDecodedBytes || !state.HasRoomFor(bytes)) {
        RejectXma2Block(state);
        return false;
    }
    const size_t slot = state.AcquireSlot();
    if (slot >= kMaxDecodedBlocks) {
        RejectXma2Block(state);
        return false;
    }
    Xma2DecodeState::DecodedBlock* entry = &state.slots[slot];
    entry->pcm = block;
    entry->guest_context.store(guest.context, std::memory_order_relaxed);
    entry->host_done.store(false, std::memory_order_relaxed);
    state.live.push_back(Xma2DecodeState::LiveBlock{slot,
                                                    static_cast<const uint8_t*>(guest.audio_data),
                                                    guest.audio_bytes, bytes});
    state.live_bytes += bytes;
    state.decoded_frames += frames;
    ++state.decoded_blocks;
    g_xma2_decoded.fetch_add(1, std::memory_order_relaxed);
    g_xma2_frames.fetch_add(frames, std::memory_order_relaxed);
    RecordPcmDigest(block->data(), bytes);

    host_out.flags = guest.flags;
    host_out.audio_bytes = static_cast<uint32_t>(bytes);
    host_out.audio_data = block->data();
    host_out.loop_count = guest.loop_count;
    // The host carries our slot handle as the buffer context so its buffer end
    // callback can release the block; the bridge hands the title its own
    // context back.
    host_out.context = entry;
    // The play and loop windows are sample offsets into the stream the title
    // gave; they are kept when they fit the decoded block.
    if (guest.play_begin < frames) {
        host_out.play_begin = guest.play_begin;
        host_out.play_length = guest.play_length != 0 && guest.play_begin + guest.play_length <= frames
                                   ? guest.play_length
                                   : 0u;
    }
    if (guest.loop_count != 0 && guest.loop_begin < frames) {
        host_out.loop_begin = guest.loop_begin;
        host_out.loop_length = guest.loop_length != 0 && guest.loop_begin + guest.loop_length <= frames
                                   ? guest.loop_length
                                   : 0u;
    }
    slot_out = slot;
    return true;
}

// Hands one registered PCM block to the host voice with state.mu released, so
// the host may run this voice's callback (a title that submits its next buffer
// from OnBufferEnd re-enters here) or wait on a lock a callback holds.
int32_t SubmitPreparedBlock(VoiceProxy* v, Xma2DecodeState& state, const SourceBufferDesc& guest,
                            const std::shared_ptr<const std::vector<float>>& block, uint32_t frames,
                            size_t slot, const SourceBufferDesc& host) {
    const int32_t hr = VCall<int32_t, const void*, const void*>(v->host, 21, &host, nullptr);
    // Issue #933: the decoded frames the host voice accepted are counted at the
    // guest submission boundary for the live AV-sync feed.
    if (hr >= 0 && v->engine != nullptr && v->engine->av_feed != nullptr) {
        v->engine->av_feed->NoteFramesQueued(frames);
    }
    if (hr < 0) {
        // The host did not take the buffer, so no callback will report it
        // finished; release the slot here rather than holding it forever.
        // Other threads may have appended live entries while the lock was
        // released, so this submission's entry is found by its slot, which is
        // still exclusively ours.
        std::lock_guard<std::mutex> lock(state.mu);
        for (auto it = state.live.begin(); it != state.live.end(); ++it) {
            if (it->slot == slot) {
                state.live_bytes -= it->bytes;
                state.live.erase(it);
                break;
            }
        }
        RejectXma2Block(state);
        Xma2DecodeState::DecodedBlock& entry = state.slots[slot];
        entry.pcm.reset();
        entry.guest_context.store(nullptr, std::memory_order_relaxed);
        entry.host_done.store(false, std::memory_order_relaxed);
        state.ReleaseSlot(slot);
    }
    XA2_TRACE(8, "xma2 voice %p decoded %u packet bytes -> %u frames, %u float samples queued -> 0x%08x "
                 "(module totals: %u decoded, %u rejected, %llu frames, queued %u, peak %u)",
              static_cast<void*>(v), guest.audio_bytes, frames, static_cast<uint32_t>(block->size()),
              static_cast<uint32_t>(hr), g_xma2_decoded.load(std::memory_order_relaxed),
              g_xma2_rejected.load(std::memory_order_relaxed),
              static_cast<unsigned long long>(g_xma2_frames.load(std::memory_order_relaxed)),
              g_xma2_queued.load(std::memory_order_relaxed),
              g_xma2_peak_queue.load(std::memory_order_relaxed));
    return hr;
}

// Delivers any buffer ends that are due at the head of the voice's ordered
// end queue. Runs outside state.mu and host_mu: the guest callback may re-enter
// the voice API. When a flush thread already owns delivery (it is delivering
// callbacks and will drain the queue before it releases ownership), this
// returns without waiting and the dropped ends stay queued for that owner.
void DeliverDueBufferEnds(VoiceProxy* v, Xma2DecodeState& state) {
    if (!v->callback || !v->callback->guest) return;
    void* guest = v->callback->guest;
    std::vector<void*> due;
    if (state.BeginDelivery(/*wait=*/false, due) == Xma2DecodeState::Delivery::kDeferred) return;
    DeliverBufferEnds(guest, due);
    ReleaseDelivery(guest, state);
}

void CompleteDecodedJob(Xma2DecodeWorker::Job& job) {
    VoiceProxy* v = job.voice;
    Xma2DecodeState& state = *job.state;
    // A voice the title gave no callback object has nobody to report to, so it
    // queues no end entries and its ordered end queue stays empty.
    const bool has_guest = v->callback && v->callback->guest;
    SourceBufferDesc host{};
    size_t slot = kMaxDecodedBlocks;
    std::shared_ptr<const std::vector<float>> block;
    bool dropped = false;
    // Hold the host submission boundary across registration and the host
    // submit, so a flush or destroy either runs before this job or after its
    // host submit, never between the two. The pending entry stays until the
    // host takes the buffer or the job is dropped, so a flush that wins the
    // lock snapshots this buffer and reports it during the flush.
    std::unique_lock<std::recursive_mutex> host_lock(state.host_mu);
    {
        std::lock_guard<std::mutex> lock(state.mu);
        if (state.closing) return;
        auto pending_it = state.pending.begin();
        while (pending_it != state.pending.end() && pending_it->seq != job.seq) ++pending_it;
        if (pending_it == state.pending.end()) return;  // flushed or destroyed meanwhile
        if (!job.decoded || !job.pcm || job.pcm->empty() || job.frames == 0) {
            state.pending.erase(pending_it);
            RejectXma2Block(state);
            dropped = true;
            XA2_TRACE(8, "xma2 voice %p could not decode %u bytes", static_cast<void*>(v),
                      job.guest.audio_bytes);
        } else {
            block = job.pcm;
            if (!RegisterDecodedBlockLocked(state, job.guest, block, job.frames, slot, host)) {
                // The completion ceiling refused the block; it is dropped below
                // with its buffer end reported in submit order.
                state.pending.erase(pending_it);
                dropped = true;
            }
        }
    }
    if (dropped) {
        if (has_guest) state.AppendEndEntry(false, 0, job.guest.context);
        host_lock.unlock();
        DeliverDueBufferEnds(v, state);
        return;
    }
    // Record this buffer's place in the end order before the host sees it, so a
    // host callback that runs before the submit returns finds it.
    if (has_guest) state.AppendEndEntry(true, slot, nullptr);
    // Test-only hold between registration and the host submit.
    const uint32_t hold_ms = Xma2TestCompletionHoldMs();
    if (hold_ms != 0) Sleep(hold_ms);
    const int32_t hr = SubmitPreparedBlock(v, state, job.guest, block, job.frames, slot, host);
    {
        std::lock_guard<std::mutex> lock(state.mu);
        auto pending_it = state.pending.begin();
        while (pending_it != state.pending.end() && pending_it->seq != job.seq) ++pending_it;
        if (pending_it != state.pending.end()) state.pending.erase(pending_it);
    }
    if (hr < 0) {
        // The host refused the buffer after the submit had already accepted it:
        // SubmitPreparedBlock counted the rejection; report the buffer end in
        // its submission position.
        if (has_guest) state.ConvertHostEndToDropped(slot, job.guest.context);
        host_lock.unlock();
        DeliverDueBufferEnds(v, state);
        return;
    }
    host_lock.unlock();
}

// Decodes the XMA2 packet stream of one guest buffer and hands the PCM it
// produced to the host voice. The synchronous path runs when the bisect switch
// asks for it or when no worker is attached; the default path enqueues one
// bounded job and completes it in submit order on the host's 10 ms pass.
int32_t WINAPI SubmitXma2Buffer(VoiceProxy* v, const SourceBufferDesc& guest) {
    Xma2DecodeState& state = *v->xma2;
    if (!state.sync_decode && state.worker) {
        std::lock_guard<std::mutex> lock(state.mu);
        if (state.closing || guest.audio_data == nullptr ||
            guest.audio_bytes < blackwall::xma2::kPacketBytes) {
            RejectXma2Block(state);
            XA2_TRACE(8, "xma2 voice %p rejected a buffer of %u bytes", static_cast<void*>(v),
                      guest.audio_bytes);
            return kInvalidCall;
        }
        state.ReclaimFinished();
        if (state.OverlapsLive(guest.audio_data, guest.audio_bytes)) {
            RejectXma2Block(state);
            XA2_TRACE(8, "xma2 voice %p rejected an overlapping buffer of %u bytes", static_cast<void*>(v),
                      guest.audio_bytes);
            return kInvalidCall;
        }
        if (state.live.size() + state.pending.size() >= kMaxDecodedBlocks) {
            RejectXma2Block(state);
            XA2_TRACE(8, "xma2 voice %p rejected a buffer at the %u block ceiling", static_cast<void*>(v),
                      static_cast<uint32_t>(kMaxDecodedBlocks));
            return kInvalidCall;
        }
        auto job = std::make_shared<Xma2DecodeWorker::Job>();
        job->state = &state;
        job->voice = v;
        job->guest = guest;
        job->seq = state.next_seq++;
        state.pending.push_back(Xma2DecodeState::PendingBlock{job->seq,
                                                              static_cast<const uint8_t*>(guest.audio_data),
                                                              guest.audio_bytes, guest.context});
        if (!state.worker->Enqueue(job)) {
            state.pending.pop_back();
            RejectXma2Block(state);
            return kInvalidCall;
        }
        return kOk;
    }
    // Lock order: the host engine lock may be held while a title callback runs,
    // and that callback can submit here (the ReclaimFinished/overlap check and
    // the block registration below then take state.mu). Holding state.mu
    // across a host call would invert that order: another thread waiting on
    // the host engine lock while holding state.mu, against an engine thread
    // holding its lock in the callback and waiting on state.mu. So state.mu is
    // only ever taken while no host call is in flight, and the host submit
    // runs with the lock released.
    //
    // The slot bit and the slot's shared_ptr keep the decoded block alive
    // across that host call: only this submission owns the slot (no callback
    // can have reported it finished before the host accepted it, and
    // ReclaimFinished only frees host_done slots), and the local shared_ptr
    // keeps the PCM live even if the host refuses it and the slot is cleared.
    // The host submission boundary (host_mu) is taken before state.mu and held
    // across registration and the host submit, so flush and destroy wait for
    // this submission instead of interleaving with it.
    std::unique_lock<std::recursive_mutex> host_lock(state.host_mu);
    size_t slot = kMaxDecodedBlocks;
    uint32_t frames = 0;
    std::shared_ptr<const std::vector<float>> block;
    SourceBufferDesc host{};
    {
        std::lock_guard<std::mutex> lock(state.mu);
        if (state.closing || guest.audio_data == nullptr ||
            guest.audio_bytes < blackwall::xma2::kPacketBytes) {
            RejectXma2Block(state);
            XA2_TRACE(8, "xma2 voice %p rejected a buffer of %u bytes", static_cast<void*>(v),
                      guest.audio_bytes);
            return kInvalidCall;
        }
        // Slots whose host buffer was reported finished are free again, so a
        // title that reuses a streaming buffer after its callback can submit the
        // same address.
        state.ReclaimFinished();
        // Overlapping-buffer rejection: a submission whose guest bytes overlap a
        // source range of a block the host voice still holds is refused before the
        // decoder touches it, so two buffers can never race on the same memory.
        // Completed blocks were reclaimed above and no longer block reuse.
        if (state.OverlapsLive(guest.audio_data, guest.audio_bytes)) {
            RejectXma2Block(state);
            XA2_TRACE(8, "xma2 voice %p rejected an overlapping buffer of %u bytes", static_cast<void*>(v),
                      guest.audio_bytes);
            return kInvalidCall;
        }
        auto pcm = std::make_shared<std::vector<float>>();
        if (!blackwall::xma2::DecodeXma2Packets(static_cast<const uint8_t*>(guest.audio_data), guest.audio_bytes,
                                                state.channels, state.sample_rate, *pcm, frames) ||
            frames == 0 || pcm->empty()) {
            RejectXma2Block(state);
            XA2_TRACE(8, "xma2 voice %p could not decode %u bytes", static_cast<void*>(v), guest.audio_bytes);
            return kInvalidCall;
        }
        block = std::move(pcm);
        if (!RegisterDecodedBlockLocked(state, guest, block, frames, slot, host)) return kInvalidCall;
    }
    // Host submit with state.mu released: the host may run this voice's
    // callback (a title that submits its next buffer from OnBufferEnd
    // re-enters here) or wait on the lock a callback is holding. host_mu stays
    // held until the submit returns.
    const int32_t hr = SubmitPreparedBlock(v, state, guest, block, frames, slot, host);
    host_lock.unlock();
    return hr;
}

void Xma2DecodeWorker::ReleaseCountedLocked(Job& job) {
    if (!job.counted) return;
    job.counted = false;
    NoteDequeuedJob();
}

Xma2DecodeWorker::Xma2DecodeWorker() : thread([this] { Run(); }) {}

Xma2DecodeWorker::~Xma2DecodeWorker() { Stop(); }

bool Xma2DecodeWorker::Enqueue(std::shared_ptr<Job> job) {
    std::lock_guard<std::mutex> lock(mu);
    if (stop) return false;
    job->counted = true;
    NoteQueuedJob();
    queue.push_back(std::move(job));
    cv.notify_one();
    return true;
}

void Xma2DecodeWorker::Run() {
    // Issue #1001: the audio decode worker joins the background CPU-set group
    // when soft partitioning is armed, through SetThreadSelectedCpuSets only.
    if (blackwall::SoftCpuSetPartitionEnabledFromEnvironment()) {
        (void)blackwall::ApplySoftCpuSetRoleForCurrentThread(
            blackwall::ThreadRole::Audio,
            blackwall::ThreadPlacementService::Instance().Topology());
    }
    for (;;) {
        std::shared_ptr<Job> job;
        {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait(lock, [this] { return stop || !queue.empty(); });
            if (stop) break;
            job = queue.front();
            queue.pop_front();
            if (job->cancelled.load(std::memory_order_relaxed)) {
                ReleaseCountedLocked(*job);
                continue;
            }
            active = job;
        }
        const uint32_t stall_ms = Xma2TestStallMs();
        if (stall_ms != 0) {
            const uint64_t end = GetTickCount64() + stall_ms;
            while (!job->cancelled.load(std::memory_order_relaxed) &&
                   !stop_requested.load(std::memory_order_relaxed) && GetTickCount64() < end) {
                Sleep(5);
            }
        }
        std::shared_ptr<std::vector<float>> pcm;
        uint32_t frames = 0;
        bool ok = false;
        if (!job->cancelled.load(std::memory_order_relaxed) &&
            !stop_requested.load(std::memory_order_relaxed)) {
            pcm = std::make_shared<std::vector<float>>();
            ok = blackwall::xma2::DecodeXma2Packets(
                     static_cast<const uint8_t*>(job->guest.audio_data), job->guest.audio_bytes,
                     job->state->channels, job->state->sample_rate, *pcm, frames) &&
                 frames != 0 && !pcm->empty();
        }
        {
            std::lock_guard<std::mutex> lock(mu);
            active.reset();
            if (!stop && !job->cancelled.load(std::memory_order_relaxed) &&
                !stop_requested.load(std::memory_order_relaxed)) {
                job->pcm = std::move(pcm);
                job->frames = frames;
                job->decoded = ok;
                completed.push_back(job);
            } else {
                ReleaseCountedLocked(*job);
            }
            idle_cv.notify_all();
        }
    }
    std::lock_guard<std::mutex> lock(mu);
    for (auto& queued : queue) {
        queued->cancelled.store(true, std::memory_order_relaxed);
        ReleaseCountedLocked(*queued);
    }
    queue.clear();
    for (auto& done : completed) {
        done->cancelled.store(true, std::memory_order_relaxed);
        ReleaseCountedLocked(*done);
    }
    completed.clear();
}

void Xma2DecodeWorker::Stop() {
    stop_requested.store(true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(mu);
        stop = true;
        if (active) active->cancelled.store(true, std::memory_order_relaxed);
        cv.notify_all();
    }
    if (thread.joinable()) thread.join();
}

void Xma2DecodeWorker::CancelVoice(Xma2DecodeState* state) {
    {
        std::lock_guard<std::mutex> lock(mu);
        for (auto& queued : queue) {
            if (queued->state == state) {
                queued->cancelled.store(true, std::memory_order_relaxed);
                ReleaseCountedLocked(*queued);
            }
        }
        for (auto it = queue.begin(); it != queue.end();) {
            it = (*it)->state == state ? queue.erase(it) : ++it;
        }
        for (auto& done : completed) {
            if (done->state == state) {
                done->cancelled.store(true, std::memory_order_relaxed);
                ReleaseCountedLocked(*done);
            }
        }
        for (auto it = completed.begin(); it != completed.end();) {
            it = (*it)->state == state ? completed.erase(it) : ++it;
        }
        if (active && active->state == state) {
            active->cancelled.store(true, std::memory_order_relaxed);
        }
    }
    std::unique_lock<std::mutex> lock(mu);
    idle_cv.wait(lock, [this, state] { return !active || active->state != state; });
}

void Xma2DecodeWorker::Drain() {
    for (;;) {
        std::shared_ptr<Job> job;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (completed.empty()) return;
            job = completed.front();
            completed.pop_front();
            if (job->cancelled.load(std::memory_order_relaxed)) {
                ReleaseCountedLocked(*job);
                continue;
            }
        }
        CompleteDecodedJob(*job);
        std::lock_guard<std::mutex> lock(mu);
        ReleaseCountedLocked(*job);
    }
}

int32_t WINAPI SourceFlushBuffers(VoiceProxy* v) {
    void* guest = v->callback ? v->callback->guest : nullptr;
    bool owns_delivery = false;
    if (v->xma2) {
        Xma2DecodeState& state = *v->xma2;
        {
            // Take the host submission boundary before snapshotting pending
            // jobs, so an in-flight completion host submit finishes first and
            // any later completion finds its pending entry cleared and reports
            // nothing. The lock is released before the host flush call: the
            // host engine lock is held across the pass callback that drains
            // completions, so calling into the host while holding host_mu
            // would invert that order and deadlock.
            std::lock_guard<std::recursive_mutex> host_lock(state.host_mu);
            std::vector<void*> pending_contexts;
            {
                std::lock_guard<std::mutex> lock(state.mu);
                for (const Xma2DecodeState::PendingBlock& entry : state.pending) {
                    pending_contexts.push_back(entry.guest_context);
                }
                state.pending.clear();
                if (state.worker) state.worker->CancelVoice(&state);
            }
            // The flush drops the pending buffers without submitting them, so
            // their ends are due at once. Queue them while host_mu is still
            // held: they take their place after every host-submitted buffer and
            // ahead of anything the title submits from here on (a buffer handed
            // to the voice from a flush-time callback, for instance), and they
            // report in submit order with everything else.
            if (guest) {
                for (void* ctx : pending_contexts) state.AppendEndEntry(false, 0, ctx);
            }
        }
        if (guest) {
            // Take delivery ownership and keep it until the host flush call has
            // returned and every due end has been delivered, so a host end the
            // audio thread reports during the flush is delivered on this thread
            // in submit order before the flush returns. Ownership is a token
            // guarded by end_mu, never a lock held across the callbacks: the
            // audio thread records its end and returns instead of waiting on
            // this thread, so the delivery order cannot invert against the host
            // engine lock when the title's callback calls back into a host
            // voice (SubmitSourceBuffer or Start on another voice).
            std::vector<void*> due;
            state.BeginDelivery(/*wait=*/true, due);
            owns_delivery = true;
            DeliverBufferEnds(guest, due);
            DrainOwnedEnds(guest, state);
        }
    }
    const int32_t hr = VCall<int32_t>(v->host, 22);
    if (hr >= 0 && v->xma2) {
        std::lock_guard<std::mutex> lock(v->xma2->mu);
        // Blocks the host reported finished while flushing are reclaimed here.
        // Any block the host still holds (a buffer still playing) stays live
        // until its own buffer end callback, so its memory is never freed while
        // the engine is reading it.
        v->xma2->ReclaimFinished();
    }
    if (owns_delivery) {
        Xma2DecodeState& state = *v->xma2;
        // Host ends reported during the flush call are delivered on this thread
        // as they arrive; ends the audio thread recorded meanwhile are drained
        // here in the same submit order, pending contexts included.
        DrainOwnedEnds(guest, state);
        // Re-checks the queue once more before releasing ownership, so an end
        // recorded during the last callbacks is delivered in order too.
        ReleaseDelivery(guest, state);
    }
    return hr;
}

void WINAPI SourceGetState(VoiceProxy* v, void* state, uint32_t flags) {
    VCall<void, void*, uint32_t>(v->host, 25, state, flags);
    if (state) {
        // XAUDIO2_VOICE_STATE: current buffer context, BuffersQueued, SamplesPlayed.
        if (v->xma2) {
            // The host reports the slot handle; the title reads back the
            // context it submitted.
            void* host_handle = nullptr;
            std::memcpy(&host_handle, state, sizeof(void*));
            void* guest_context = v->xma2->GuestContextOf(host_handle);
            std::memcpy(state, &guest_context, sizeof(void*));
        }
        uint32_t queued;
        uint64_t played;
        std::memcpy(&queued, static_cast<const uint8_t*>(state) + 8, 4);
        std::memcpy(&played, static_cast<const uint8_t*>(state) + 12, 8);
        XA2_TRACE(6, "source voice %p GetState(flags=0x%x): %u queued, %llu samples played",
                  static_cast<void*>(v), flags, queued, static_cast<unsigned long long>(played));
    }
}

#define XA2_FWD(slot, ...) reinterpret_cast<void*>(&VoiceForward<slot, __VA_ARGS__>)
#define XA2_VOICE_COMMON                                                              \
    reinterpret_cast<void*>(&VoiceGetDetails),                                        \
    reinterpret_cast<void*>(&VoiceSetOutputVoices),                                   \
    reinterpret_cast<void*>(&VoiceSetEffectChain),                                    \
    reinterpret_cast<void*>(&VoiceEnableEffect),                                      \
    reinterpret_cast<void*>(&VoiceDisableEffect),                                     \
    reinterpret_cast<void*>(&VoiceGetEffectState),                                    \
    reinterpret_cast<void*>(&VoiceSetEffectParameters),                               \
    reinterpret_cast<void*>(&VoiceGetEffectParameters),                               \
    XA2_FWD(8, int32_t, const void*, uint32_t),     /* SetFilterParameters */         \
    XA2_FWD(9, void, void*),                        /* GetFilterParameters */         \
    reinterpret_cast<void*>(&VoiceSetOutputFilterParameters),                         \
    reinterpret_cast<void*>(&VoiceGetOutputFilterParameters),                         \
    XA2_FWD(12, int32_t, float, uint32_t),          /* SetVolume */                   \
    XA2_FWD(13, void, float*),                      /* GetVolume */                   \
    XA2_FWD(14, int32_t, uint32_t, const float*, uint32_t), /* SetChannelVolumes */   \
    XA2_FWD(15, void, uint32_t, float*),            /* GetChannelVolumes */           \
    reinterpret_cast<void*>(&VoiceSetOutputMatrix),                                   \
    reinterpret_cast<void*>(&VoiceGetOutputMatrix),                                   \
    reinterpret_cast<void*>(&VoiceDestroy)

void* const kSourceVoiceVtbl[29] = {
    XA2_VOICE_COMMON,
    reinterpret_cast<void*>(&SourceStart),
    reinterpret_cast<void*>(&SourceStop),           // Stop
    reinterpret_cast<void*>(&SourceSubmitBuffer),
    reinterpret_cast<void*>(&SourceFlushBuffers),   // FlushSourceBuffers
    XA2_FWD(23, int32_t),                           // Discontinuity
    XA2_FWD(24, int32_t, uint32_t),                 // ExitLoop
    reinterpret_cast<void*>(&SourceGetState),
    XA2_FWD(26, int32_t, float, uint32_t),          // SetFrequencyRatio
    XA2_FWD(27, void, float*),                      // GetFrequencyRatio
    XA2_FWD(28, int32_t, uint32_t),                 // SetSourceSampleRate
};
void* const kSubmixVoiceVtbl[19] = {XA2_VOICE_COMMON};
void* const kMasteringVoiceVtbl[20] = {
    XA2_VOICE_COMMON,
    XA2_FWD(19, int32_t, uint32_t*),                // GetChannelMask
};

// ---- engine (IXAudio2) -------------------------------------------------------

int32_t WINAPI EngineQueryInterface(EngineProxy* e, const Guid* riid, void** out) {
    if (!out) return kPointer;
    *out = nullptr;
    if (!riid || !(SameGuid(*riid, kIidUnknown) || SameGuid(*riid, kIidXAudio2))) return kNoInterface;
    e->refs.fetch_add(1, std::memory_order_relaxed);
    *out = e;
    return kOk;
}

uint32_t WINAPI EngineAddRef(EngineProxy* e) { return e->refs.fetch_add(1, std::memory_order_relaxed) + 1; }

uint32_t WINAPI EngineRelease(EngineProxy* e) {
    const uint32_t remaining = e->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        XA2_TRACE(8, "IXAudio2 %p released", static_cast<void*>(e));
        for (CallbackBridge* bridge : e->callbacks) VCall<void, void*>(e->host, 4, bridge);
        VCall<uint32_t>(e->host, 2);
        for (void* retired : e->retired_hosts) VCall<uint32_t>(retired, 2);
        if (e->decode_worker) {
            e->decode_worker->Stop();
            delete e->decode_worker;
            e->decode_worker = nullptr;
        }
        delete e->av_feed;
        e->av_feed = nullptr;
        if (e->xma2_used) {
            std::fprintf(stderr,
                         "[Blackwall][xma2] stats decoded=%u rejected=%u frames=%llu queued=%u peak_queue=%u "
                         "pcm_digest=%016llx sync=%s\n",
                         g_xma2_decoded.load(std::memory_order_relaxed),
                         g_xma2_rejected.load(std::memory_order_relaxed),
                         static_cast<unsigned long long>(g_xma2_frames.load(std::memory_order_relaxed)),
                         g_xma2_queued.load(std::memory_order_relaxed),
                         g_xma2_peak_queue.load(std::memory_order_relaxed),
                         static_cast<unsigned long long>(g_xma2_pcm_digest.load(std::memory_order_relaxed)),
                         e->xma2_sync_decode ? "on" : "off");
        }
        // Releasing the engine destroyed the voices the title left behind.
        // Any slot a guest-side chain locked is unlocked first (issue #1114).
        for (VoiceProxy* voice : e->voices) {
            for (EffectSlot& slot : voice->effects) UnlockGuestEffectSlot(slot);
            delete voice->callback;
            delete voice;
        }
        for (CallbackBridge* bridge : e->callbacks) delete bridge;
        delete e;
    }
    return remaining;
}

int32_t WINAPI EngineRegisterForCallbacks(EngineProxy* e, void* guest_callback) {
    if (!guest_callback) return kInvalidArg;
    // Issue #933: the live AV-sync feed's own pass bridge is internal and has
    // no title callback behind it.
    auto* bridge = new CallbackBridge{kEngineCallbackVtbl, guest_callback};
    const int32_t hr = VCall<int32_t, void*>(e->host, 3, bridge);
    XA2_TRACE(8, "IXAudio2::RegisterForCallbacks(%p) -> 0x%08x", guest_callback, static_cast<uint32_t>(hr));
    if (hr < 0) {
        delete bridge;
        return hr;
    }
    std::lock_guard<std::mutex> lock(e->mu);
    e->callbacks.push_back(bridge);
    return hr;
}

void WINAPI EngineUnregisterForCallbacks(EngineProxy* e, void* guest_callback) {
    // The internal decode-drain bridge is registered with a null guest pointer;
    // a null argument never refers to a title callback and must not remove it.
    if (!guest_callback) return;
    CallbackBridge* bridge = nullptr;
    {
        std::lock_guard<std::mutex> lock(e->mu);
        for (auto it = e->callbacks.begin(); it != e->callbacks.end(); ++it) {
            if ((*it)->guest == guest_callback) {
                bridge = *it;
                e->callbacks.erase(it);
                break;
            }
        }
    }
    if (!bridge) return;
    VCall<void, void*>(e->host, 4, bridge);  // returns once the callback is no longer in use
    delete bridge;
}

// Wraps a host voice, or destroys it when there is nothing to hand it to.
int32_t FinishVoice(EngineProxy* e, int32_t hr, void* host_voice, VoiceKind kind, void* const* vtbl,
                    CallbackBridge* bridge,
                    void** out) {
    if (hr < 0 || !host_voice) {
        delete bridge;
        return hr < 0 ? hr : static_cast<int32_t>(0x80004005u);
    }
    auto* voice = new VoiceProxy{vtbl, host_voice, kind, bridge, e};
    {
        // guest_effects_mu keeps the guest-side effect pass from walking the
        // voice list while it changes (issue #1114).
        std::lock_guard<std::recursive_mutex> effects_lock(e->guest_effects_mu);
        std::lock_guard<std::mutex> lock(e->mu);
        e->voices.push_back(voice);
    }
    *out = voice;
    return hr;
}

// The 40-byte WAVEFORMATEXTENSIBLE a decoder-fed source voice is created with:
// 32-bit IEEE float at the console stream's own channel count and rate, which is
// what the XMA2 decoder produces.
#pragma pack(push, 1)
struct FloatVoiceFormat {
    uint16_t tag;
    uint16_t channels;
    uint32_t sample_rate;
    uint32_t avg_bytes_per_second;
    uint16_t block_align;
    uint16_t bits_per_sample;
    uint16_t extra_size;
    uint16_t valid_bits;
    uint32_t channel_mask;
    uint8_t sub_format[16];
};
#pragma pack(pop)

// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT.
constexpr uint8_t kIeeeFloatSubFormat[16] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                             0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
// KSDATAFORMAT_SUBTYPE_XMA2: the sub-format a WAVEFORMATEXTENSIBLE carries when
// the container describes an XMA2 packet stream rather than PCM samples.
constexpr uint8_t kXma2SubFormat[16] = {0x66, 0x01, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                        0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
// The WAVEFORMATEXTENSIBLE fields that follow the 18-byte WAVEFORMATEX: CbSize
// at +16, ValidBitsPerSample at +18, ChannelMask at +20 and the SubFormat GUID
// at +24, so a descriptor that carries any of them has 22 extra bytes.
constexpr size_t kExtSubFormatOffset = 24;
constexpr uint16_t kExtMinExtraBytes = 22;

// A speaker mask naming exactly `channels` positions, so a WAVEFORMATEXTENSIBLE
// the shim writes itself is one the flat-export validator accepts: one bit per
// channel, in the standard order for 1 to 8 channels. A stereo mask on a six
// channel voice, or a single front-centre bit for anything but mono, is a
// descriptor whose channel count and mask contradict each other.
uint32_t SpeakerMaskForChannels(uint16_t channels) {
    switch (channels) {
        case 1: return 0x0004u;   // front centre
        case 2: return 0x0003u;   // front left, front right
        case 3: return 0x0007u;   // 2.0 + centre
        case 4: return 0x0033u;   // quad: FL, FR, BL, BR
        case 5: return 0x0037u;   // 5.0: FL, FR, FC, SL, SR
        case 6: return 0x003Fu;   // 5.1: FL, FR, FC, LFE, BL, BR
        case 7: return 0x013Fu;   // 6.1: 5.1 + back centre
        case 8: return 0x063Fu;   // 7.1: 5.1 + side left, side right
        default: return 0u;
    }
}

FloatVoiceFormat MakeFloatFormat(uint16_t channels, uint32_t rate) {
    FloatVoiceFormat f{};
    f.tag = kFormatExtensible;
    f.channels = channels;
    f.sample_rate = rate;
    f.bits_per_sample = 32;
    f.block_align = static_cast<uint16_t>(channels * 4u);
    f.avg_bytes_per_second = rate * f.block_align;
    f.extra_size = 22;
    f.valid_bits = 32;
    f.channel_mask = SpeakerMaskForChannels(channels);
    std::memcpy(f.sub_format, kIeeeFloatSubFormat, sizeof(f.sub_format));
    return f;
}

int32_t WINAPI EngineCreateSourceVoice(EngineProxy* e, void** out, const void* format, uint32_t flags,
                                       float max_frequency_ratio, void* guest_callback,
                                       const VoiceSends* sends, const EffectChain* chain) {
    if (!out) return kInvalidArg;
    *out = nullptr;
    if (!format) return kInvalidArg;
    VoiceSends host_sends{};
    std::vector<SendDescriptor> storage;
    if (sends && !TranslateSends(sends, &host_sends, &storage)) return kInvalidArg;
    // WAVEFORMATEX: tag, channels, samples per second, ..., block align at +12,
    // bits per sample at +14.
    const auto* w = static_cast<const uint8_t*>(format);
    uint16_t tag, channels, block_align, bits;
    uint32_t rate;
    std::memcpy(&tag, w, 2);
    std::memcpy(&channels, w + 2, 2);
    std::memcpy(&rate, w + 4, 4);
    std::memcpy(&block_align, w + 12, 2);
    std::memcpy(&bits, w + 14, 2);

    // A WAVEFORMATEXTENSIBLE names its real sample layout in the sub-format
    // GUID, not in the 0xFFFE tag, so an XMA2 stream reaches this voice as an
    // extensible descriptor with the XMA2 GUID behind it. Reading the resolved
    // tag here is what routes that voice onto the decoder instead of handing a
    // packet stream to a host engine that would refuse it.
    uint16_t resolved_tag = tag;
    if (tag == kFormatExtensible) {
        uint16_t extra = 0;
        std::memcpy(&extra, w + 16, 2);
        if (extra < kExtMinExtraBytes) return kInvalidArg;
        uint8_t sub_format[16] = {};
        std::memcpy(sub_format, w + kExtSubFormatOffset, sizeof(sub_format));
        if (std::memcmp(sub_format, kXma2SubFormat, sizeof(sub_format)) == 0) {
            resolved_tag = kFormatXma2;
        } else {
            // A PCM or float extensible descriptor keeps its tag for the host,
            // which reads the sub-format itself.
            resolved_tag = kFormatExtensible;
        }
    }

    // An XMA2 source voice is decoded here: the host engine has no XMA decoder,
    // so it is handed 32-bit float PCM instead of a packet stream it would
    // refuse. The voice keeps the console layout it was created with.
    const bool is_xma2 = resolved_tag == kFormatXma2 && channels >= 1 && channels <= 8 && rate != 0;
    FloatVoiceFormat pcm_format{};
    if (is_xma2) {
        pcm_format = MakeFloatFormat(channels, rate);
    }
    // An XMA2 voice always gets a bridge: its host buffer end callback is what
    // releases each decoded block. The title's callback is forwarded when given.
    CallbackBridge* bridge =
        (guest_callback || is_xma2) ? new CallbackBridge{kVoiceCallbackVtbl, guest_callback, nullptr} : nullptr;
    void* host_voice = nullptr;
    // Voice creation flags only the console defines are stripped before they
    // reach the host voice (F72 audio guardrails).
    const uint32_t host_flags = blackwall::audio::SanitizeXAudio2VoiceFlags(flags);
    const int32_t hr = VCall<int32_t, void**, const void*, uint32_t, float, void*, const VoiceSends*, const void*>(
        e->host, 5, &host_voice, is_xma2 ? static_cast<const void*>(&pcm_format) : format, host_flags,
        max_frequency_ratio, bridge, sends ? &host_sends : nullptr, nullptr);
    XA2_TRACE(32, "IXAudio2::CreateSourceVoice(tag=0x%x, ch=%u, rate=%u, bits=%u, flags=0x%x, ratio=%g, "
                  "callback=%p, sends=%u%s) -> 0x%08x",
              tag, channels, rate, bits, flags, static_cast<double>(max_frequency_ratio), guest_callback,
              sends ? sends->send_count : 0u, is_xma2 ? ", xma2 -> float pcm" : "",
              static_cast<uint32_t>(hr));
    const int32_t finished =
        FinishVoice(e, hr, host_voice, VoiceKind::kSource, kSourceVoiceVtbl, bridge, out);
    if (finished >= 0 && *out) {
        auto* voice = static_cast<VoiceProxy*>(*out);
        voice->guest_channels = channels;
        voice->guest_sample_rate = rate;
        // Issue #1114: the creation format a guest-side chain locks with, the
        // same rule the silent output engine follows: 16-bit PCM only for a
        // plain PCM16 descriptor, IEEE float for a float, extensible or
        // decoder-fed (XMA2) voice.
        voice->effect_channels = channels;
        voice->effect_sample_rate = rate != 0 ? rate : 48000u;
        const bool pcm16 = !is_xma2 && tag == kWaveFormatPcm && bits == 16;
        voice->effect_format_tag = pcm16 ? kWaveFormatPcm : kWaveFormatIeeeFloat;
        voice->effect_bits = pcm16 ? 16 : 32;
        // An XMA2 voice's frames arrive from the decoder, not from its packet
        // bytes, so only a PCM voice counts frames by its guest stride.
        voice->guest_block_align = is_xma2 ? 0u : static_cast<uint32_t>(block_align);
        if (is_xma2) {
            voice->xma2 = std::make_unique<Xma2DecodeState>();
            voice->xma2->channels = static_cast<uint16_t>(channels);
            voice->xma2->sample_rate = rate;
            voice->xma2->sync_decode = e->xma2_sync_decode || e->decode_worker == nullptr;
            voice->xma2->worker = e->decode_worker;
            e->xma2_used = true;
            if (voice->callback) voice->callback->xma2 = voice->xma2.get();
        }
    }
    if (chain && chain->effect_count != 0 && finished >= 0 && *out) {
        // The chain is kept on the voice rather than refused or handed to an
        // engine that cannot call the title's effect objects.
        VoiceSetEffectChain(static_cast<VoiceProxy*>(*out), chain);
    }
    return finished;
}

int32_t WINAPI EngineCreateSubmixVoice(EngineProxy* e, void** out, uint32_t channels, uint32_t rate,
                                       uint32_t flags, uint32_t stage, const VoiceSends* sends,
                                       const EffectChain* chain) {
    if (!out) return kInvalidArg;
    *out = nullptr;
    VoiceSends host_sends{};
    std::vector<SendDescriptor> storage;
    if (sends && !TranslateSends(sends, &host_sends, &storage)) return kInvalidArg;
    void* host_voice = nullptr;
    const uint32_t host_flags = blackwall::audio::SanitizeXAudio2VoiceFlags(flags);
    const int32_t hr = VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, uint32_t, const VoiceSends*, const void*>(
        e->host, 6, &host_voice, channels, rate, host_flags, stage, sends ? &host_sends : nullptr, nullptr);
    XA2_TRACE(16, "IXAudio2::CreateSubmixVoice(ch=%u, rate=%u, flags=0x%x, stage=%u) -> 0x%08x", channels, rate,
              flags, stage, static_cast<uint32_t>(hr));
    const int32_t finished = FinishVoice(e, hr, host_voice, VoiceKind::kSubmix, kSubmixVoiceVtbl, nullptr, out);
    if (finished >= 0 && *out) {
        auto* voice = static_cast<VoiceProxy*>(*out);
        voice->effect_channels = channels != 0 ? channels : 2u;
        voice->effect_sample_rate = rate != 0 ? rate : 48000u;
        voice->effect_format_tag = kWaveFormatIeeeFloat;
        voice->effect_bits = 32;
    }
    if (chain && chain->effect_count != 0 && finished >= 0 && *out) {
        VoiceSetEffectChain(static_cast<VoiceProxy*>(*out), chain);
    }
    return finished;
}

// Turns a host mastering voice into the guest-facing proxy, installing the
// title's effect chain when it supplied one.
int32_t FinishMasteringVoice(EngineProxy* e, void** out, int32_t hr, void* host_voice, uint32_t channels,
                             uint32_t rate, const EffectChain* chain) {
    const int32_t finished =
        FinishVoice(e, hr, host_voice, VoiceKind::kMastering, kMasteringVoiceVtbl, nullptr, out);
    if (finished >= 0 && *out) {
        auto* voice = static_cast<VoiceProxy*>(*out);
        voice->effect_channels = channels != 0 ? channels : 2u;
        voice->effect_sample_rate = rate != 0 ? rate : 48000u;
        voice->effect_format_tag = kWaveFormatIeeeFloat;
        voice->effect_bits = 32;
    }
    if (finished >= 0 && *out && chain && chain->effect_count != 0) {
        VoiceSetEffectChain(static_cast<VoiceProxy*>(*out), chain);
    }
    return finished;
}

int32_t WINAPI EngineCreateMasteringVoice(EngineProxy* e, void** out, uint32_t channels, uint32_t rate,
                                          uint32_t flags, const wchar_t* device_id, const EffectChain* chain,
                                          uint32_t category) {
    if (!out) return kInvalidArg;
    *out = nullptr;
    // A console device id means nothing here: always the host's default device.
    const uint32_t wanted_channels = channels == 0 ? 2u : channels;
    const uint32_t host_flags = blackwall::audio::SanitizeXAudio2VoiceFlags(flags);
    void* host_voice = nullptr;
    // Issue #768: the device-free test hook reports a device failure for the
    // host call while the engine still runs on the host output, so the silent
    // fallback below is the branch that runs. An engine already on silent
    // output keeps its calls untouched.
    const bool force_fallback = XAudio2TestForceFallback() && !e->silent;
    int32_t hr = kHostAudioUnavailable;
    if (!force_fallback) {
        hr = VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
            e->host, 7, &host_voice, wanted_channels, rate, host_flags, nullptr, nullptr, category);
    }
    if (hr >= 0) return FinishMasteringVoice(e, out, hr, host_voice, wanted_channels, rate, chain);

    // A spatial (multichannel) endpoint the host audio stack refuses is the case
    // a title must survive: Windows spatial audio can be absent, disabled, or
    // owned by another session. Fall back to a stereo endpoint at the same rate
    // instead of leaving the title with no mastering voice at all. The fallback
    // voice is built with the channel count actually in use, so the engine's
    // downmix is the stereo one and the title's sends still resolve.
    if (wanted_channels > 2 && !e->silent) {
        void* stereo_voice = nullptr;
        const int32_t stereo_hr = force_fallback
            ? kHostAudioUnavailable
            : VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                  e->host, 7, &stereo_voice, 2u, rate, host_flags, nullptr, nullptr, category);
        if (stereo_hr >= 0) {
            std::fprintf(stderr,
                         "[Blackwall][xaudio2_9] CreateMasteringVoice with %u channels failed (0x%08x): "
                         "falling back to a stereo endpoint\n",
                         wanted_channels, static_cast<uint32_t>(hr));
            return FinishMasteringVoice(e, out, stereo_hr, stereo_voice, 2u, rate, chain);
        }
    }

    if (hr < 0 && !IsCallError(hr) && !e->silent) {
        // No usable audio device: keep the title's audio code running, silently.
        if (void* silent_host = BlackwallCreateNullXAudio2()) {
            std::fprintf(stderr,
                         "[Blackwall][xaudio2_9] CreateMasteringVoice failed on the host (0x%08x): "
                         "no audio device, using silent output\n", static_cast<uint32_t>(hr));
            std::lock_guard<std::mutex> lock(e->mu);
            // Mark the engine silent before its bridges move to the silent
            // output engine, whose pass thread feeds the live AV-sync
            // accumulator itself: the guest pass bridge must stay inert from
            // the first pass on, or it could claim the feed ahead of the null
            // output and the same pass would be recorded twice (issue #933).
            e->silent.store(true, std::memory_order_relaxed);
            void* old_host = e->host;
            for (CallbackBridge* bridge : e->callbacks) {
                VCall<void, void*>(old_host, 4, bridge);
                VCall<int32_t, void*>(silent_host, 3, bridge);
            }
            e->retired_hosts.push_back(old_host);
            e->host = silent_host;
            hr = VCall<int32_t, void**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>(
                silent_host, 7, &host_voice, wanted_channels, rate, flags, nullptr, nullptr, category);
        }
    }
    XA2_TRACE(8, "IXAudio2::CreateMasteringVoice(ch=%u, rate=%u, flags=0x%x, device=%p, category=%u) -> 0x%08x",
              wanted_channels, rate, flags, static_cast<const void*>(device_id), category,
              static_cast<uint32_t>(hr));
    return FinishMasteringVoice(e, out, hr, host_voice, wanted_channels, rate, chain);
}

template <int Slot, typename Ret, typename... Args>
Ret WINAPI EngineForward(EngineProxy* e, Args... args) {
    XA2_TRACE(1, "IXAudio2 slot %d first used", Slot);
    return VCall<Ret, Args...>(e->host, Slot, args...);
}

void* const kEngineVtbl[13] = {
    reinterpret_cast<void*>(&EngineQueryInterface),
    reinterpret_cast<void*>(&EngineAddRef),
    reinterpret_cast<void*>(&EngineRelease),
    reinterpret_cast<void*>(&EngineRegisterForCallbacks),
    reinterpret_cast<void*>(&EngineUnregisterForCallbacks),
    reinterpret_cast<void*>(&EngineCreateSourceVoice),
    reinterpret_cast<void*>(&EngineCreateSubmixVoice),
    reinterpret_cast<void*>(&EngineCreateMasteringVoice),
    reinterpret_cast<void*>(&EngineForward<8, int32_t>),                    // StartEngine
    reinterpret_cast<void*>(&EngineForward<9, void>),                       // StopEngine
    reinterpret_cast<void*>(&EngineForward<10, int32_t, uint32_t>),         // CommitChanges
    reinterpret_cast<void*>(&EngineForward<11, void, void*>),               // GetPerformanceData
    reinterpret_cast<void*>(&EngineForward<12, void, const void*, void*>),  // SetDebugConfiguration
};

}  // namespace

extern "C" int32_t BlackwallGuestXAudio2Create(void** out, uint32_t flags, uint32_t processor) {
    if (!out) return kInvalidArg;
    *out = nullptr;
    static const HMODULE host_dll = []() -> HMODULE {
        wchar_t dir[MAX_PATH] = {};
        if (GetSystemDirectoryW(dir, MAX_PATH) == 0) return nullptr;
        return LoadLibraryW((std::wstring(dir) + L"\\XAudio2_9.dll").c_str());
    }();
    using CreateFn = int32_t (WINAPI*)(void**, uint32_t, uint32_t);
    const auto create = host_dll
        ? reinterpret_cast<CreateFn>(reinterpret_cast<void*>(GetProcAddress(host_dll, "XAudio2Create")))
        : nullptr;
    // The host engine opens its device through COM. A console title never
    // initializes COM, so the audio apartment is held before the first host
    // call (F72 audio guardrails).
    static const bool mta_held = blackwall::audio::EnsureAudioComApartment();
    (void)mta_held;
    const char* force_silent = std::getenv("BLACKWALL_XAUDIO2_SILENT");
    void* host = nullptr;
    bool silent = false;
    int32_t hr = static_cast<int32_t>(0x80004005u);
    if (create && !(force_silent && force_silent[0] == '1')) {
        // The console's processor mask does not describe this machine: 0 = default.
        // Engine flags the console defines and the desktop refuses are stripped
        // before they reach the host XAudio2Create.
        hr = create(&host, blackwall::audio::SanitizeXAudio2VoiceFlags(flags), 0);
    }
    if (hr < 0 || !host) {
        host = BlackwallCreateNullXAudio2();
        silent = true;
        if (!host) return hr < 0 ? hr : static_cast<int32_t>(0x80004005u);
        hr = kOk;
    }
    XA2_TRACE(8, "XAudio2Create(flags=0x%x, processor=0x%x) -> 0x%08x%s", flags, processor,
              static_cast<uint32_t>(hr), silent ? " (silent output)" : "");
    auto* engine = new EngineProxy;
    engine->vtbl = kEngineVtbl;
    engine->host = host;
    engine->silent = silent;
    engine->xma2_sync_decode = Xma2SyncDecodeRequested();
    // Issue #933: an engine on the real output path feeds the guest XAudio2
    // path into the live AV-sync accumulator. The silent output engine feeds the
    // same accumulator from its own pass thread, so an engine already on it
    // registers no guest feed and no pass bridge and the same pass is never
    // recorded twice. With the evidence switch off nothing here is allocated
    // and the host engine sees one fewer callback.
    if (!engine->silent) {
        blackwall::audio::AvSyncLiveRecorder* av_recorder =
            blackwall::audio::AvSyncLiveRecorder::FromEnvironment();
        if (av_recorder != nullptr) {
            engine->av_feed = new blackwall::audio::GuestAvSyncFeed(av_recorder);
            auto* av_bridge = new CallbackBridge{kAvPassVtbl, nullptr, nullptr, nullptr, engine};
            const int32_t registered = VCall<int32_t, void*>(engine->host, 3, av_bridge);
            if (registered < 0) {
                delete av_bridge;
                delete engine->av_feed;
                engine->av_feed = nullptr;
            } else {
                std::lock_guard<std::mutex> lock(engine->mu);
                engine->callbacks.push_back(av_bridge);
            }
        }
    }
    if (!engine->xma2_sync_decode) {
        engine->decode_worker = new Xma2DecodeWorker();
        auto* bridge = new CallbackBridge{kXmaPassVtbl, nullptr, nullptr, engine->decode_worker};
        const int32_t registered = VCall<int32_t, void*>(engine->host, 3, bridge);
        if (registered < 0) {
            delete bridge;
            delete engine->decode_worker;
            engine->decode_worker = nullptr;
            engine->xma2_sync_decode = true;
        } else {
            std::lock_guard<std::mutex> lock(engine->mu);
            engine->callbacks.push_back(bridge);
        }
    }
    *out = engine;
    return hr;
}

extern "C" int32_t BlackwallXAudio2Xma2Stats(XAUDIO2_XMA2_DECODE_STATS* out_stats) {
    if (!out_stats) return kInvalidArg;
    out_stats->DecodedBlocks = g_xma2_decoded.load(std::memory_order_relaxed);
    out_stats->RejectedBlocks = g_xma2_rejected.load(std::memory_order_relaxed);
    out_stats->DecodedFrames = g_xma2_frames.load(std::memory_order_relaxed);
    out_stats->QueuedJobs = g_xma2_queued.load(std::memory_order_relaxed);
    out_stats->PeakQueueDepth = g_xma2_peak_queue.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_xma2_digest_mu);
    out_stats->PcmDigest = g_xma2_pcm_digest.load(std::memory_order_relaxed);
    return 0;
}

// Issue #1114: the guest-side effect chain counters read by
// BlackwallXAudio2EffectStats, which owns the statistics export. Issue #1203
// adds the real-block and silence-block pass pair beside them.
extern "C" void BlackwallGuestXAudio2EffectStats(uint64_t* out_passes, uint64_t* out_failures,
                                                 uint64_t* out_real_passes,
                                                 uint64_t* out_silence_passes) {
    if (out_passes) *out_passes = g_guest_effect_passes.load(std::memory_order_relaxed);
    if (out_failures) *out_failures = g_guest_effect_failures.load(std::memory_order_relaxed);
    if (out_real_passes) *out_real_passes = g_guest_effect_real_passes.load(std::memory_order_relaxed);
    if (out_silence_passes) {
        *out_silence_passes = g_guest_effect_silence_passes.load(std::memory_order_relaxed);
    }
}

// Issue #1203: copies the block a guest voice's effect chain last produced
// (the mix block the output path would consume) for readback. At most
// capacity bytes, and reports how many were copied.
extern "C" int32_t BlackwallXAudio2GuestEffectBlock(void* voice, void* out_block, uint32_t capacity,
                                                    uint32_t* out_bytes) {
    if (out_bytes == nullptr) return kInvalidArg;
    *out_bytes = 0;
    if (capacity != 0 && out_block == nullptr) return kInvalidArg;
    if (!IsVoiceProxy(voice)) return kInvalidArg;
    auto* v = static_cast<VoiceProxy*>(voice);
    if (v->engine == nullptr) return kInvalidArg;
    std::lock_guard<std::recursive_mutex> lock(v->engine->guest_effects_mu);
    const size_t copy = v->mix_block.size() < capacity ? v->mix_block.size() : capacity;
    if (copy != 0) std::memcpy(out_block, v->mix_block.data(), copy);
    *out_bytes = static_cast<uint32_t>(copy);
    return kOk;
}

#else  // !_WIN32

extern "C" int32_t BlackwallGuestXAudio2Create(void** out, uint32_t, uint32_t) {
    if (out) *out = nullptr;
    return static_cast<int32_t>(0x80004001u);
}

extern "C" int32_t BlackwallXAudio2Xma2Stats(XAUDIO2_XMA2_DECODE_STATS* out_stats) {
    if (!out_stats) return static_cast<int32_t>(0x80070057u);
    *out_stats = {};
    return 0;
}

extern "C" void BlackwallGuestXAudio2EffectStats(uint64_t* out_passes, uint64_t* out_failures,
                                                 uint64_t* out_real_passes,
                                                 uint64_t* out_silence_passes) {
    if (out_passes) *out_passes = 0;
    if (out_failures) *out_failures = 0;
    if (out_real_passes) *out_real_passes = 0;
    if (out_silence_passes) *out_silence_passes = 0;
}

extern "C" int32_t BlackwallXAudio2GuestEffectBlock(void* voice, void* out_block, uint32_t capacity,
                                                    uint32_t* out_bytes) {
    (void)voice;
    (void)out_block;
    (void)capacity;
    if (out_bytes) *out_bytes = 0;
    return 0;
}

#endif
