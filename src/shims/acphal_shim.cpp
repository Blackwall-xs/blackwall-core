// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_ACPHAL 1
#include "blackwall/audio/acphal_abi.h"

#include "xma2_decoder.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <new>
#include <vector>

#if defined(_WIN32)
#include <malloc.h>
#endif

namespace {

constexpr int32_t kS_OK = 0;
constexpr int32_t kE_INVALIDARG = static_cast<int32_t>(0x80070057u);
constexpr int32_t kE_OUTOFMEMORY = static_cast<int32_t>(0x8007000Eu);

// The APU device address space this heap hands out. Address 0 is the null
// device address: a title uses it to mean "no address", so it is never
// allocated, and every address below 0x10000 is left alone the way the console
// leaves the APU's own reserved window alone.
constexpr uint32_t kDeviceBase = 0x10000000u;
constexpr uint64_t kDeviceEnd = 0x100000000ull;  // one past the last 32-bit address
constexpr uint32_t kDefaultHeapBytes = 64u * 1024u * 1024u;
constexpr uint32_t kMinAlignment = 64u;
constexpr uint32_t kMaxAlignment = 0x10000u;

bool TraceEnabled() {
    const char* v = std::getenv("BLACKWALL_TRACE");
    return v && v[0] != '\0' && v[0] != '0';
}

// ---------------------------------------------------------------------------
// Shape context sets
//
// ACP_SHAPE_CONTEXT_COUNTS carries both the requested counts and the buffers
// the APU wrote them into. The counts and strides below are the ones observed
// in a Scarlett title's own calls: src 32 B, dma 16 B, xma 64 B, everything
// else 64 B. The registry keeps the last set so a failed allocation can be
// torn down instead of leaking, and so a release always frees the set the
// title actually received.
// ---------------------------------------------------------------------------
constexpr size_t kShapeContextStrides[6] = {32u, 64u, 64u, 16u, 64u, 64u};
constexpr const char* kShapeContextNames[6] = {"src", "eqcomp", "filtvol", "dma", "xma", "pcm"};
constexpr uint32_t kShapeCountFields[6] = {0u, 1u, 2u, 3u, 4u, 5u};

struct ShapeContextSet {
    uint32_t counts[6] = {};
    void* buffers[6] = {};
    uint64_t generation = 0;
};

void* ShapeAlloc(uint32_t count, size_t stride) {
    if (count == 0) return nullptr;
    const size_t bytes = static_cast<size_t>(count) * stride;
#if defined(_WIN32)
    void* p = _aligned_malloc(bytes, 64);
#else
    void* p = nullptr;
    if (posix_memalign(&p, 64, bytes) != 0) p = nullptr;
#endif
    if (p) std::memset(p, 0, bytes);
    return p;
}

void ShapeFree(void*& p) {
    if (!p) return;
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
    p = nullptr;
}

struct ShapeRegistry {
    ShapeContextSet live;
    uint32_t live_sets = 0;
    uint64_t next_generation = 1;
};

// ---------------------------------------------------------------------------
// APU heap
//
// A title sees a 32-bit device address space, not a pointer: ApuAlloc returns a
// host pointer to write through and a device address the APU commands carry.
// The two are mapped through this heap, which is a first-fit free list over
// [kDeviceBase, kDeviceBase + capacity), split and coalesced on every change so
// a title that allocates and frees frame-sized blocks does not run the address
// space out.
// ---------------------------------------------------------------------------
struct DeviceBlock {
    uint32_t address = 0;
    uint32_t size = 0;
};

struct ApuAllocation {
    void* va = nullptr;
    uint32_t device = 0;
    uint32_t size = 0;
    uint32_t alignment = 0;
    uint32_t flags = 0;
};

struct ApuState {
    std::mutex mu;
    uint32_t heap_base = kDeviceBase;
    uint64_t heap_capacity = kDefaultHeapBytes;
    // Free blocks, ordered by address, always coalesced and never overlapping.
    std::vector<DeviceBlock> free_blocks;
    std::map<uint32_t, ApuAllocation> by_device;
    std::map<uintptr_t, uint32_t> by_va;  // host pointer -> device address
    uint64_t bytes_allocated = 0;
    uint64_t peak_bytes_allocated = 0;
    ShapeRegistry shapes;
    bool heap_created = false;

    ApuState() { ResetHeap(kDefaultHeapBytes); }

    void ResetHeap(uint32_t capacity) {
        free_blocks.clear();
        by_device.clear();
        by_va.clear();
        bytes_allocated = 0;
        heap_base = kDeviceBase;
        heap_capacity = std::min<uint64_t>(capacity, kDeviceEnd - heap_base);
        if (heap_capacity > 0) {
            free_blocks.push_back(DeviceBlock{heap_base, static_cast<uint32_t>(heap_capacity)});
        }
    }
};

ApuState& State() {
    static ApuState s;
    return s;
}

bool RangesOverlap(const void* a, size_t a_bytes, const void* b, size_t b_bytes) {
    if (a == nullptr || b == nullptr || a_bytes == 0 || b_bytes == 0) return false;
    const uintptr_t a0 = reinterpret_cast<uintptr_t>(a);
    const uintptr_t b0 = reinterpret_cast<uintptr_t>(b);
    const uintptr_t a1 = a0 + a_bytes;
    const uintptr_t b1 = b0 + b_bytes;
    if (a1 < a0 || b1 < b0) return true;
    return a0 < b1 && b0 < a1;
}

// Active-slot bitset of APU command destinations. Two command threads writing
// overlapping device ranges would race the title's mixer, so a submission whose
// destination overlaps an in-flight one is refused instead of dispatched.
constexpr size_t kMaxActiveCommandSlots = 16;
struct ActiveCommandSlots {
    std::atomic<uint32_t> bits{0};
    std::atomic_flag spin = ATOMIC_FLAG_INIT;
    uint32_t address[kMaxActiveCommandSlots]{};
    uint32_t bytes[kMaxActiveCommandSlots]{};
};

ActiveCommandSlots& CommandSlots() {
    static ActiveCommandSlots slots;
    return slots;
}

void LockCommandSlots(ActiveCommandSlots& slots) {
    while (slots.spin.test_and_set(std::memory_order_acquire)) {
    }
}

void UnlockCommandSlots(ActiveCommandSlots& slots) {
    slots.spin.clear(std::memory_order_release);
}

bool DeviceRangesOverlap(uint32_t a, uint32_t a_bytes, uint32_t b, uint32_t b_bytes) {
    const uint64_t a1 = static_cast<uint64_t>(a) + a_bytes;
    const uint64_t b1 = static_cast<uint64_t>(b) + b_bytes;
    if (a1 > 0x100000000ull || b1 > 0x100000000ull) return true;
    return a < b1 && b < a1;
}

// Returns the slot index, or -1 when the destination overlaps an active one or
// every slot is in use.
int AcquireCommandSlot(uint32_t device, uint32_t bytes) {
    ActiveCommandSlots& slots = CommandSlots();
    LockCommandSlots(slots);
    const uint32_t active = slots.bits.load(std::memory_order_relaxed);
    for (size_t i = 0; i < kMaxActiveCommandSlots; ++i) {
        if ((active & (1u << i)) == 0) continue;
        if (DeviceRangesOverlap(device, bytes, slots.address[i], slots.bytes[i])) {
            UnlockCommandSlots(slots);
            return -1;
        }
    }
    for (size_t i = 0; i < kMaxActiveCommandSlots; ++i) {
        if ((active & (1u << i)) != 0) continue;
        slots.address[i] = device;
        slots.bytes[i] = bytes;
        slots.bits.store(active | (1u << i), std::memory_order_release);
        UnlockCommandSlots(slots);
        return static_cast<int>(i);
    }
    UnlockCommandSlots(slots);
    return -1;
}

void ReleaseCommandSlot(int slot) {
    if (slot < 0) return;
    ActiveCommandSlots& slots = CommandSlots();
    LockCommandSlots(slots);
    slots.address[static_cast<size_t>(slot)] = 0;
    slots.bytes[static_cast<size_t>(slot)] = 0;
    slots.bits.fetch_and(~(1u << static_cast<unsigned>(slot)), std::memory_order_release);
    UnlockCommandSlots(slots);
}

uint64_t AlignUp(uint64_t value, uint32_t alignment) {
    return (value + alignment - 1u) & ~static_cast<uint64_t>(alignment - 1u);
}

// Round a requested alignment to a power of two the host allocator and the
// device address space can both honour.
uint32_t NormalizeAlignment(uint32_t requested) {
    uint32_t align = requested ? requested : kMinAlignment;
    if (align < kMinAlignment) align = kMinAlignment;
    if (align > kMaxAlignment) align = kMaxAlignment;
    uint32_t pow2 = kMinAlignment;
    while (pow2 < align) pow2 <<= 1;
    return pow2;
}

void InsertFreeBlockLocked(ApuState& s, uint32_t address, uint32_t size) {
    if (size == 0) return;
    auto it = std::lower_bound(s.free_blocks.begin(), s.free_blocks.end(), address,
                               [](const DeviceBlock& b, uint32_t a) { return b.address < a; });
    it = s.free_blocks.insert(it, DeviceBlock{address, size});
    // Coalesce with the following block, then with the preceding one.
    size_t index = static_cast<size_t>(it - s.free_blocks.begin());
    if (index + 1 < s.free_blocks.size()) {
        DeviceBlock& cur = s.free_blocks[index];
        DeviceBlock& next = s.free_blocks[index + 1];
        if (static_cast<uint64_t>(cur.address) + cur.size == next.address) {
            cur.size += next.size;
            s.free_blocks.erase(s.free_blocks.begin() + static_cast<ptrdiff_t>(index + 1));
        }
    }
    if (index > 0) {
        DeviceBlock& prev = s.free_blocks[index - 1];
        DeviceBlock& cur = s.free_blocks[index];
        if (static_cast<uint64_t>(prev.address) + prev.size == cur.address) {
            prev.size += cur.size;
            s.free_blocks.erase(s.free_blocks.begin() + static_cast<ptrdiff_t>(index));
        }
    }
}

uint64_t FreeBytesLocked(const ApuState& s) {
    uint64_t total = 0;
    for (const auto& b : s.free_blocks) total += b.size;
    return total;
}

uint32_t LargestFreeBlockLocked(const ApuState& s) {
    uint32_t largest = 0;
    for (const auto& b : s.free_blocks) largest = std::max(largest, b.size);
    return largest;
}

// IAcpHal vtable layout observed from real Scarlett target disassembly
// (non-IUnknown interface):
//   +0x00: Connect(uint32_t cmdQueueLen, uint32_t msgQueueLen) -> HRESULT
//   +0x08: Disconnect() -> HRESULT
//   +0x10: SubmitCommand(uint32_t type, uint32_t id, uint32_t flags, const void* data, uint32_t extra) -> HRESULT
//   +0x18: PopMessage(void* msg) -> bool (uint8_t; 0 = empty, 1 = popped; Disconnect expects msg[0] == 0x80)
//   +0x20: StubSlot4() -> HRESULT
//   +0x28: Release() -> uint32_t
struct IAcpHalVtbl {
    int32_t (BLACKWALL_ACP_CALL* Connect)(void* self, uint32_t cmdQueueLen, uint32_t msgQueueLen);
    int32_t (BLACKWALL_ACP_CALL* Disconnect)(void* self);
    int32_t (BLACKWALL_ACP_CALL* SubmitCommand)(
        void* self, uint32_t type, uint32_t id, uint32_t flags, const void* data, uint32_t extra);
    uint8_t (BLACKWALL_ACP_CALL* PopMessage)(void* self, void* msg);
    int32_t (BLACKWALL_ACP_CALL* StubSlot4)(void* self);
    uint32_t (BLACKWALL_ACP_CALL* Release)(void* self);
    int32_t (BLACKWALL_ACP_CALL* StubSlot6)(void* self);
    int32_t (BLACKWALL_ACP_CALL* StubSlot7)(void* self);
};

// The completion message a submitted command leaves for PopMessage. The console's
// own layout is private; this is the shim's, and it is what a title reads back
// through the same 24-byte buffer the disconnect message uses.
struct AcpMessage {
    uint32_t kind = 0;
    uint32_t command_id = 0;
    int32_t status = 0;
    uint32_t bytes_written = 0;
    uint64_t sequence = 0;
};
static_assert(sizeof(AcpMessage) == 24, "the message buffer PopMessage fills");

constexpr uint32_t kDefaultCommandQueue = 256u;
constexpr uint32_t kDefaultMessageQueue = 256u;

struct AcpHalImpl {
    const IAcpHalVtbl* lpVtbl;
    std::atomic<uint32_t> ref_count{1};
    std::atomic<bool> disconnect_pending{false};

    // The command and message queues Connect sized, and the counters a run reads
    // back through BlackwallAcpHalGetStats. A command is executed when it is
    // submitted (there is no APU to run it later), so the command queue is
    // bookkeeping and the message queue is what a title actually polls.
    std::mutex queue_mutex;
    std::deque<AcpMessage> messages;
    uint32_t command_capacity = kDefaultCommandQueue;
    uint32_t message_capacity = kDefaultMessageQueue;
    uint64_t next_sequence = 1;
    BLACKWALL_ACP_HAL_STATS stats{};
};

int32_t BLACKWALL_ACP_CALL AcpConnect(void* self, uint32_t cmdLen, uint32_t msgLen) {
    auto* obj = static_cast<AcpHalImpl*>(self);
    obj->disconnect_pending.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(obj->queue_mutex);
        obj->command_capacity = cmdLen != 0 ? cmdLen : kDefaultCommandQueue;
        obj->message_capacity = msgLen != 0 ? msgLen : kDefaultMessageQueue;
    }
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][AcpHal] IAcpHal::Connect(cmd=" << cmdLen << ", msg=" << msgLen << ")\n";
    }
    return kS_OK;
}

int32_t BLACKWALL_ACP_CALL AcpDisconnect(void* self) {
    auto* obj = static_cast<AcpHalImpl*>(self);
    obj->disconnect_pending.store(true, std::memory_order_release);
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][AcpHal] IAcpHal::Disconnect()\n";
    }
    return kS_OK;
}

// Resolves a device range that must lie wholly inside the single APU allocation
// holding its first byte. ApuMapApuAddress proves only that the start address
// belongs to an allocation; a transfer that runs past that allocation's end
// would write over whatever the APU heap placed next, so its full extent is
// checked here before any memcpy.
void* ApuMapApuRange(uint32_t device, uint32_t bytes) {
    ApuState& s = State();
    std::lock_guard<std::mutex> lk(s.mu);
    auto it = s.by_device.upper_bound(device);
    if (it == s.by_device.begin()) return nullptr;
    --it;
    const ApuAllocation& rec = it->second;
    if (device < rec.device) return nullptr;
    const uint64_t offset = static_cast<uint64_t>(device) - rec.device;
    if (offset > rec.size) return nullptr;
    if (static_cast<uint64_t>(bytes) > static_cast<uint64_t>(rec.size) - offset) return nullptr;
    return static_cast<uint8_t*>(rec.va) + offset;
}

// Decodes XMA2 packets from `data` into interleaved float PCM at the device
// address the command id names. The APU heap maps that address onto host memory,
// so the decode lands where the title's own audio code reads it.
int32_t DispatchXma2Decode(uint32_t id, uint32_t flags, const void* data, uint32_t extra,
                          uint32_t* out_bytes, uint32_t* out_frames) {
    if (data == nullptr || extra < blackwall::xma2::kPacketBytes) return kE_INVALIDARG;
    void* destination = ApuMapApuAddress(id);
    if (destination == nullptr) return kE_INVALIDARG;
    const uint32_t channels = flags & 0xFFFFu;
    if (channels == 0 || channels > 8) return kE_INVALIDARG;
    std::vector<float> pcm;
    uint32_t frames = 0;
    if (!blackwall::xma2::DecodeXma2Packets(static_cast<const uint8_t*>(data), extra,
                                            static_cast<uint16_t>(channels), 48000u, pcm, frames) ||
        frames == 0) {
        return static_cast<int32_t>(0x80004005u);  // E_FAIL: the packet stream is not well formed
    }
    const uint32_t decoded_bytes = static_cast<uint32_t>(pcm.size() * sizeof(float));
    // The whole decoded extent has to fit the allocation the id names: a title
    // that sized its buffer for fewer frames than the packet stream carries is
    // refused instead of having the tail of the decode write past its block.
    destination = ApuMapApuRange(id, decoded_bytes);
    if (destination == nullptr) return kE_INVALIDARG;
    // Strict overlapping-buffer rejection: a decode whose source packet bytes
    // overlap its destination would corrupt its own input, and one whose
    // destination overlaps another in-flight command would race the mixer.
    if (RangesOverlap(data, extra, destination, decoded_bytes)) return kE_INVALIDARG;
    const int slot = AcquireCommandSlot(id, decoded_bytes);
    if (slot < 0) return kE_INVALIDARG;
    std::memcpy(destination, pcm.data(), decoded_bytes);
    ReleaseCommandSlot(slot);
    *out_bytes = decoded_bytes;
    *out_frames = frames;
    return kS_OK;
}

// Copies `extra` bytes from `data` into the APU device address the command id
// names, the APU's own PCM path.
int32_t DispatchPcmCopy(uint32_t id, const void* data, uint32_t extra, uint32_t* out_bytes) {
    if (data == nullptr || extra == 0) return kE_INVALIDARG;
    // The copy lands at `id` only when its whole length fits the allocation the
    // address belongs to; a title that sized the block short of the payload is
    // refused rather than overwriting the APU heap past it.
    void* destination = ApuMapApuRange(id, extra);
    if (destination == nullptr) return kE_INVALIDARG;
    if (RangesOverlap(data, extra, destination, extra)) return kE_INVALIDARG;
    const int slot = AcquireCommandSlot(id, extra);
    if (slot < 0) return kE_INVALIDARG;
    std::memcpy(destination, data, extra);
    ReleaseCommandSlot(slot);
    *out_bytes = extra;
    return kS_OK;
}

// IAcpHal::SubmitCommand. The APU is a device this host does not have, so a
// command is executed as it arrives instead of being queued for hardware: the two
// families whose transfer the runner can perform (an XMA2 packet decode and a
// PCM copy) write into the APU's own device memory through the heap this shim
// owns, and every other family is completed as a command there is nothing to do
// for. Each submission leaves one completion message for PopMessage, so a title
// that drains messages sees its commands finish in order.
int32_t BLACKWALL_ACP_CALL AcpSubmitCommand(
    void* self, uint32_t type, uint32_t id, uint32_t flags, const void* data, uint32_t extra) {
    if (self == nullptr) return kE_INVALIDARG;
    auto* obj = static_cast<AcpHalImpl*>(self);

    AcpMessage message;
    message.command_id = id;
    uint32_t frames = 0;
    switch (type & 0xFFu) {
        case BLACKWALL_ACP_CMD_PCM_COPY:
            message.status = DispatchPcmCopy(id, data, extra, &message.bytes_written);
            break;
        case BLACKWALL_ACP_CMD_XMA2_DECODE:
            message.status =
                DispatchXma2Decode(id, flags, data, extra, &message.bytes_written, &frames);
            break;
        case BLACKWALL_ACP_CMD_NONE:
            // No-op family: accepted and completed, no side effect.
            message.status = kS_OK;
            break;
        default:
            // A family this shim has no transfer for: the command is accepted and
            // completes, which is what keeps a title's command stream moving.
            message.status = kS_OK;
            break;
    }
    message.kind = BLACKWALL_ACP_MSG_COMMAND_DONE;

    {
        std::lock_guard<std::mutex> lk(obj->queue_mutex);
        ++obj->stats.commandsSubmitted;
        if (message.status < 0) {
            ++obj->stats.commandsRejected;
            if ((type & 0xFFu) == BLACKWALL_ACP_CMD_XMA2_DECODE) ++obj->stats.decodeFailures;
        } else {
            ++obj->stats.commandsCompleted;
            if ((type & 0xFFu) == BLACKWALL_ACP_CMD_PCM_COPY) {
                obj->stats.pcmBytesCopied += message.bytes_written;
            } else if ((type & 0xFFu) == BLACKWALL_ACP_CMD_XMA2_DECODE) {
                obj->stats.framesDecoded += frames;
            }
        }
        // An unmodelled command family is accepted (S_OK) and counted rather than
        // silently ignored: track its command count and a bounded last-seen table
        // of the distinct types it carried.
        const uint32_t family = type & 0xFFu;
        if (family != BLACKWALL_ACP_CMD_PCM_COPY &&
            family != BLACKWALL_ACP_CMD_XMA2_DECODE &&
            family != BLACKWALL_ACP_CMD_NONE) {
            ++obj->stats.unknownFamilyCommands;
            bool found = false;
            for (uint32_t i = 0; i < obj->stats.unknownFamilyUniqueCount; ++i) {
                if (obj->stats.unknownFamilyTypes[i] == family) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (obj->stats.unknownFamilyUniqueCount < BLACKWALL_ACP_HAL_UNKNOWN_FAMILY_MAX) {
                    obj->stats.unknownFamilyTypes[obj->stats.unknownFamilyUniqueCount++] = family;
                } else {
                    std::memmove(obj->stats.unknownFamilyTypes,
                                 obj->stats.unknownFamilyTypes + 1,
                                 (BLACKWALL_ACP_HAL_UNKNOWN_FAMILY_MAX - 1) * sizeof(uint32_t));
                    obj->stats.unknownFamilyTypes[BLACKWALL_ACP_HAL_UNKNOWN_FAMILY_MAX - 1] = family;
                }
                // Log each new unknown type once: it is the first time this type
                // is recorded into the bounded table (at most eight unique types).
                std::cerr << "[Blackwall][AcpHal] IAcpHal::SubmitCommand unknown family type=0x"
                          << std::hex << family << std::dec << " (completing with S_OK)\n";
            }
        }
        message.sequence = obj->next_sequence++;
        // A command queue that a title never drains must not grow without end:
        // the oldest completion is dropped and counted, exactly as a bounded APU
        // message queue would drop it.
        const uint32_t capacity = obj->command_capacity < obj->message_capacity
                                      ? obj->command_capacity
                                      : obj->message_capacity;
        while (obj->messages.size() >= capacity && !obj->messages.empty()) {
            obj->messages.pop_front();
            ++obj->stats.messagesDropped;
        }
        obj->messages.push_back(message);
        obj->stats.messagesPending = static_cast<uint32_t>(obj->messages.size());
    }

    if (TraceEnabled()) {
        std::cerr << "[Blackwall][AcpHal] IAcpHal::SubmitCommand(type=0x" << std::hex << type
                  << ", id=0x" << id << std::dec << ", flags=0x" << std::hex << flags << std::dec
                  << ", " << extra << " bytes) -> 0x" << std::hex << static_cast<uint32_t>(message.status)
                  << std::dec << ", " << frames << " frames\n";
    }
    return kS_OK;
}

uint8_t BLACKWALL_ACP_CALL AcpPopMessage(void* self, void* msg) {
    auto* obj = static_cast<AcpHalImpl*>(self);
    // The disconnect message comes after whatever the queue still holds, which is
    // the order the APU's own queue delivers in.
    {
        std::lock_guard<std::mutex> lk(obj->queue_mutex);
        if (!obj->messages.empty()) {
            if (msg) std::memcpy(msg, &obj->messages.front(), sizeof(AcpMessage));
            obj->messages.pop_front();
            obj->stats.messagesPending = static_cast<uint32_t>(obj->messages.size());
            return 1;
        }
    }
    if (obj->disconnect_pending.exchange(false, std::memory_order_acq_rel)) {
        if (msg) {
            std::memset(msg, 0, sizeof(AcpMessage));
            uint32_t disc = BLACKWALL_ACP_MSG_DISCONNECT;
            std::memcpy(msg, &disc, sizeof(disc));
        }
        return 1;
    }
    return 0;
}

uint32_t BLACKWALL_ACP_CALL AcpRelease(void* self) {
    auto* obj = static_cast<AcpHalImpl*>(self);
    const uint32_t rem = obj->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rem == 0) {
        BLACKWALL_ACP_HAL_STATS stats{};
        {
            std::lock_guard<std::mutex> lk(obj->queue_mutex);
            stats = obj->stats;
        }
        if (TraceEnabled() || stats.unknownFamilyCommands > 0) {
            std::cerr << "[Blackwall][AcpHal] stats: submitted=" << stats.commandsSubmitted
                      << " completed=" << stats.commandsCompleted
                      << " rejected=" << stats.commandsRejected
                      << " dropped=" << stats.messagesDropped;
            if (stats.unknownFamilyCommands > 0) {
                std::cerr << " unknown_families=" << stats.unknownFamilyUniqueCount;
            }
            std::cerr << "\n";
        }
        delete obj;
    }
    return rem;
}

int32_t BLACKWALL_ACP_CALL AcpStubOk(void* /*self*/) {
    return kS_OK;
}

const IAcpHalVtbl kAcpVtbl = {
    &AcpConnect,
    &AcpDisconnect,
    &AcpSubmitCommand,
    &AcpPopMessage,
    &AcpStubOk,
    &AcpRelease,
    &AcpStubOk,
    &AcpStubOk,
};

}  // namespace

extern "C" {

int32_t BLACKWALL_ACP_CALL BlackwallAcpHalGetStats(void* acpHal, BLACKWALL_ACP_HAL_STATS* out_stats) {
    if (!acpHal || !out_stats) return kE_INVALIDARG;
    auto* obj = static_cast<AcpHalImpl*>(acpHal);
    std::lock_guard<std::mutex> lk(obj->queue_mutex);
    *out_stats = obj->stats;
    out_stats->messagesPending = static_cast<uint32_t>(obj->messages.size());
    return kS_OK;
}

int32_t BLACKWALL_ACP_CALL AcpHalAllocateShapeContexts(ACP_SHAPE_CONTEXT_COUNTS* ctx) {
    if (!ctx) return kE_INVALIDARG;
    // The requested counts live in the first six words of the structure, in the
    // same order as the buffers they describe.
    const uint32_t* counts = &ctx->numSrcContexts;

    void* fresh[6] = {};
    uint64_t fresh_bytes = 0;
    for (int i = 0; i < 6; ++i) {
        fresh[i] = ShapeAlloc(counts[kShapeCountFields[i]], kShapeContextStrides[i]);
        if (counts[kShapeCountFields[i]] != 0 && fresh[i] == nullptr) {
            for (int j = 0; j < i; ++j) ShapeFree(fresh[j]);
            if (TraceEnabled()) {
                std::cerr << "[Blackwall][AcpHal] AcpHalAllocateShapeContexts(" << kShapeContextNames[i]
                          << " x" << counts[kShapeCountFields[i]] << ") -> E_OUTOFMEMORY\n";
            }
            return kE_OUTOFMEMORY;
        }
        fresh_bytes += static_cast<uint64_t>(counts[kShapeCountFields[i]]) * kShapeContextStrides[i];
    }

    ApuState& s = State();
    std::lock_guard<std::mutex> lk(s.mu);
    // A second allocation replaces the previous set: the APU owns one set at a
    // time, and the title would leak the old buffers otherwise.
    for (int i = 0; i < 6; ++i) ShapeFree(s.shapes.live.buffers[i]);
    s.shapes.live = ShapeContextSet{};
    for (int i = 0; i < 6; ++i) {
        s.shapes.live.counts[i] = counts[kShapeCountFields[i]];
        s.shapes.live.buffers[i] = fresh[i];
    }
    s.shapes.live.generation = s.shapes.next_generation++;
    s.shapes.live_sets = 1;

    ctx->srcContexts = fresh[0];
    ctx->eqCompContexts = fresh[1];
    ctx->filtVolContexts = fresh[2];
    ctx->dmaContexts = fresh[3];
    ctx->xmaContexts = fresh[4];
    ctx->pcmContexts = fresh[5];

    if (TraceEnabled()) {
        std::cerr << "[Blackwall][AcpHal] AcpHalAllocateShapeContexts(src=" << ctx->numSrcContexts
                  << ", dma=" << ctx->numDmaContexts
                  << ", xma=" << ctx->numXmaContexts
                  << ", pcm=" << ctx->numPcmContexts
                  << ") -> " << fresh_bytes << " bytes, generation " << s.shapes.live.generation
                  << ", src=" << ctx->srcContexts
                  << " dma=" << ctx->dmaContexts
                  << " xma=" << ctx->xmaContexts << "\n";
    }
    return kS_OK;
}

int32_t BLACKWALL_ACP_CALL AcpHalCreate(void** acpHal) {
    if (!acpHal) return kE_INVALIDARG;
    auto* obj = new (std::nothrow) AcpHalImpl();
    if (!obj) return kE_OUTOFMEMORY;
    obj->lpVtbl = &kAcpVtbl;
    *acpHal = obj;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][AcpHal] AcpHalCreate -> " << obj << "\n";
    }
    return kS_OK;
}

int32_t BLACKWALL_ACP_CALL AcpHalReleaseShapeContexts(void) {
    ApuState& s = State();
    std::lock_guard<std::mutex> lk(s.mu);
    for (int i = 0; i < 6; ++i) ShapeFree(s.shapes.live.buffers[i]);
    s.shapes.live = ShapeContextSet{};
    s.shapes.live_sets = 0;
    return kS_OK;
}

int32_t BLACKWALL_ACP_CALL ApuCreateHeap(uint32_t cachedSizeInBytes, uint32_t nonCachedSizeInBytes) {
    const uint64_t total = static_cast<uint64_t>(cachedSizeInBytes) + nonCachedSizeInBytes;
    ApuState& s = State();
    std::lock_guard<std::mutex> lk(s.mu);
    // Re-creating the heap drops whatever the title had mapped: the console
    // hands the whole device address space back and the title must allocate
    // again, so the host backing of the live allocations goes too.
    for (auto& kv : s.by_device) {
        const ApuAllocation& rec = kv.second;
#if defined(_WIN32)
        _aligned_free(rec.va);
#else
        std::free(rec.va);
#endif
    }
    s.by_device.clear();
    s.by_va.clear();
    s.bytes_allocated = 0;
    s.peak_bytes_allocated = 0;
    s.ResetHeap(total > 0 ? static_cast<uint32_t>(std::min<uint64_t>(total, kDeviceEnd - kDeviceBase))
                          : kDefaultHeapBytes);
    s.heap_created = true;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][AcpHal] ApuCreateHeap(cached=" << cachedSizeInBytes
                  << ", nonCached=" << nonCachedSizeInBytes << ") -> capacity 0x"
                  << std::hex << s.heap_capacity << std::dec << "\n";
    }
    return kS_OK;
}

int32_t BLACKWALL_ACP_CALL ApuAlloc(
    void** virtualAddress,
    uint32_t* physicalAddress,
    uint32_t sizeInBytes,
    uint32_t alignmentInBytes,
    uint32_t flags) {
    if (!virtualAddress || sizeInBytes == 0) return kE_INVALIDARG;
    const uint32_t align = NormalizeAlignment(alignmentInBytes);

    ApuState& s = State();
    std::lock_guard<std::mutex> lk(s.mu);

    if (s.bytes_allocated + sizeInBytes > s.heap_capacity) return kE_OUTOFMEMORY;

    // First fit inside the free list, aligned up to the requested alignment.
    uint32_t device = 0;
    size_t chosen = s.free_blocks.size();
    uint64_t aligned = 0;
    for (size_t i = 0; i < s.free_blocks.size(); ++i) {
        const DeviceBlock& block = s.free_blocks[i];
        const uint64_t block_end = static_cast<uint64_t>(block.address) + block.size;
        const uint64_t start = AlignUp(block.address, align);
        if (start + sizeInBytes <= block_end) {
            chosen = i;
            aligned = start;
            device = static_cast<uint32_t>(start);
            break;
        }
    }
    if (chosen == s.free_blocks.size()) return kE_OUTOFMEMORY;

    void* mem = nullptr;
#if defined(_WIN32)
    mem = _aligned_malloc(sizeInBytes, align);
#else
    if (posix_memalign(&mem, align, sizeInBytes) != 0) mem = nullptr;
#endif
    if (!mem) return kE_OUTOFMEMORY;
    std::memset(mem, 0, sizeInBytes);

    // Carve the allocation out of the free block, keeping both of its ends.
    DeviceBlock block = s.free_blocks[chosen];
    const uint64_t block_end = static_cast<uint64_t>(block.address) + block.size;
    const uint64_t end = aligned + sizeInBytes;
    s.free_blocks.erase(s.free_blocks.begin() + static_cast<ptrdiff_t>(chosen));
    if (aligned > block.address) {
        InsertFreeBlockLocked(s, block.address, static_cast<uint32_t>(aligned - block.address));
    }
    if (end < block_end) {
        InsertFreeBlockLocked(s, static_cast<uint32_t>(end), static_cast<uint32_t>(block_end - end));
    }

    ApuAllocation rec{};
    rec.va = mem;
    rec.device = device;
    rec.size = sizeInBytes;
    rec.alignment = align;
    rec.flags = flags;
    s.by_device[device] = rec;
    s.by_va[reinterpret_cast<uintptr_t>(mem)] = device;
    s.bytes_allocated += sizeInBytes;
    s.peak_bytes_allocated = std::max(s.peak_bytes_allocated, s.bytes_allocated);

    *virtualAddress = mem;
    if (physicalAddress) *physicalAddress = device;
    if (TraceEnabled()) {
        std::cerr << "[Blackwall][AcpHal] ApuAlloc(size=" << sizeInBytes << ", align=" << align
                  << ", flags=0x" << std::hex << flags << ") -> va=" << mem << ", device=0x" << device
                  << std::dec << "\n";
    }
    return kS_OK;
}

int32_t BLACKWALL_ACP_CALL ApuFree(void* virtualAddress) {
    if (!virtualAddress) return kS_OK;
    ApuState& s = State();
    std::lock_guard<std::mutex> lk(s.mu);
    auto it = s.by_va.find(reinterpret_cast<uintptr_t>(virtualAddress));
    if (it == s.by_va.end()) return kE_INVALIDARG;
    auto dev = s.by_device.find(it->second);
    if (dev == s.by_device.end()) return kE_INVALIDARG;
    const ApuAllocation rec = dev->second;
    s.by_va.erase(it);
    s.by_device.erase(dev);
    s.bytes_allocated = s.bytes_allocated >= rec.size ? s.bytes_allocated - rec.size : 0;
    InsertFreeBlockLocked(s, rec.device, rec.size);
#if defined(_WIN32)
    _aligned_free(rec.va);
#else
    std::free(rec.va);
#endif
    return kS_OK;
}

int32_t BLACKWALL_ACP_CALL ApuHeapGetState(APU_HEAP_STATE* apuHeapState, uint32_t /*flags*/) {
    if (!apuHeapState) return kE_INVALIDARG;
    ApuState& s = State();
    std::lock_guard<std::mutex> lk(s.mu);
    const uint64_t free_bytes = FreeBytesLocked(s);
    std::memset(apuHeapState, 0, sizeof(*apuHeapState));
    apuHeapState->bytesAllocated = static_cast<uint32_t>(
        std::min<uint64_t>(s.bytes_allocated, 0xFFFFFFFFu));
    apuHeapState->bytesFree = static_cast<uint32_t>(std::min<uint64_t>(free_bytes, 0xFFFFFFFFu));
    apuHeapState->maximumBlockSizeAvailable = LargestFreeBlockLocked(s);
    apuHeapState->allocationCount = static_cast<uint32_t>(s.by_device.size());
    // Address space that is neither live nor reusable: alignment padding the
    // heap had to skip and any bytes lost between blocks.
    const uint64_t lost = s.heap_capacity > s.bytes_allocated + free_bytes
                              ? s.heap_capacity - s.bytes_allocated - free_bytes
                              : 0;
    apuHeapState->bytesLost = static_cast<uint32_t>(std::min<uint64_t>(lost, 0xFFFFFFFFu));
    return kS_OK;
}

int32_t BLACKWALL_ACP_CALL ApuIsVirtualAddressValid(const void* virtualAddress, uint32_t sizeInBytes) {
    if (!virtualAddress) return 0;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(virtualAddress);
    ApuState& s = State();
    std::lock_guard<std::mutex> lk(s.mu);
    for (const auto& kv : s.by_va) {
        const auto dev = s.by_device.find(kv.second);
        if (dev == s.by_device.end()) continue;
        const uintptr_t base = kv.first;
        const uint64_t end = static_cast<uint64_t>(base) + dev->second.size;
        if (static_cast<uint64_t>(addr) >= base && static_cast<uint64_t>(addr) + sizeInBytes <= end) {
            return 1;
        }
    }
    return 0;
}

void* BLACKWALL_ACP_CALL ApuMapApuAddress(uint32_t apuPhysicalAddress) {
    ApuState& s = State();
    std::lock_guard<std::mutex> lk(s.mu);
    // The allocation holding the address is the last one that starts at or
    // below it; a device address inside it maps to the matching host byte.
    auto it = s.by_device.upper_bound(apuPhysicalAddress);
    if (it == s.by_device.begin()) return nullptr;
    --it;
    const ApuAllocation& rec = it->second;
    if (apuPhysicalAddress >= rec.device &&
        static_cast<uint64_t>(apuPhysicalAddress) < static_cast<uint64_t>(rec.device) + rec.size) {
        return static_cast<uint8_t*>(rec.va) + (apuPhysicalAddress - rec.device);
    }
    return nullptr;
}

uint32_t BLACKWALL_ACP_CALL ApuMapVirtualAddress(const void* virtualAddress) {
    if (!virtualAddress) return 0;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(virtualAddress);
    ApuState& s = State();
    std::lock_guard<std::mutex> lk(s.mu);
    auto it = s.by_va.upper_bound(addr);
    if (it == s.by_va.begin()) return 0;
    --it;
    const auto dev = s.by_device.find(it->second);
    if (dev == s.by_device.end()) return 0;
    const ApuAllocation& rec = dev->second;
    const uint64_t offset = static_cast<uint64_t>(addr) - it->first;
    if (offset >= rec.size) return 0;
    return rec.device + static_cast<uint32_t>(offset);
}

}  // extern "C"
