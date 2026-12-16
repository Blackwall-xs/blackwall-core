// Guest-facing DirectStorage objects for real titles.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A title imports a single function, XCRDAPI.dll!DStorageGetFactory, and
// drives everything else through COM-style objects: the factory, queues,
// files and status arrays. Requests are read from host files or from memory on
// one worker thread per queue, in the order they were enqueued on that queue,
// and a request that names a
// compression, a swizzled destination or physical memory is decoded and placed
// by the same code the handle-based shim uses (`blackwall/io/dstorage_codec.h`,
// `blackwall/gpu/xg_layout.h`).
//
// The process runs one request engine, as the console does: a queue's worker
// holds the engine's turn while it runs one entry, and the turn moves by the
// weighted round robin of `blackwall/io/dstorage_scheduler.h` over the queues
// that have work, so `DSTORAGE_QUEUE_DESC::Priority` decides how much of the
// engine a queue gets instead of the order the submissions happened to arrive
// in. A BCPack decode goes through the content-addressed disk cache
// `blackwall/io/dstorage_codec.h` names, which is off unless
// `BLACKWALL_BCPACK_CACHE_DIR` points at a directory.
//
// Structure layouts follow the public GDK reference for dstorage_xs.h and
// match what a title builds. A vtable slot has a name here only if a title's
// call confirmed it; the others report themselves when called.
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/core/sharded_counter.h"
#include "blackwall/gpu/bcpack_gpu.h"
#include "blackwall/gpu/xg_layout.h"
#include "blackwall/io/dstorage_codec.h"
#include "blackwall/io/dstorage_scheduler.h"
#include "blackwall/runtime/boot_trace.h"

#if defined(_WIN32)
#include <windows.h>

namespace {

namespace bwio = blackwall::io;
namespace bwxg = blackwall::gpu::xg;
namespace bwgpu = blackwall::gpu;

constexpr int32_t kOk = 0;
constexpr int32_t kInvalidArg = static_cast<int32_t>(0x80070057u);
constexpr int32_t kNotImpl = static_cast<int32_t>(0x80004001u);
constexpr int32_t kPointer = static_cast<int32_t>(0x80004003u);
constexpr int32_t kPending = static_cast<int32_t>(0x8000000Au);
constexpr int32_t kOutOfMemory = static_cast<int32_t>(0x8007000Eu);
constexpr int32_t kFail = static_cast<int32_t>(0x80004005u);

constexpr uint16_t kMinQueueCapacity = 0x80;
constexpr uint16_t kMaxQueueCapacity = 0x2000;

// DSTORAGE_REQUEST_OPTIONS bits, as this shim reads them.
//
// The options word is one field of the request the title builds, so these are
// the bits this file names; a bit a title sets that is not named here is
// reported once and the request is carried out without it.
//
//   bit 0        the source is an RFC 1950 zlib stream
//   bits 1..4    the BC number of the blocks: 1, 3, 4, 5, 6 or 7.  It names
//                the format a BCPack source holds and the format a swizzled
//                destination holds, so one field serves both.
//   bits 5..20   the swizzle mode of the destination, an XG_SWIZZLE_MODE
//                (`blackwall/gpu/xg_xs_abi.h`); 0 is a linear destination.
//   bit 21       the destination is a view of physical memory
//   bit 22       the source is memory rather than a file
//   bit 23       the source is a view of physical memory
//   bit 24       the source is a GDeflate tile stream
//   bit 25       the source is a BCPack stream of the BC number above
constexpr uint64_t kOptZlib = 1ull << 0;
constexpr uint64_t kOptBcFormat = 0xFull << 1;
constexpr uint32_t kBcFormatShift = 1;
constexpr uint64_t kOptSwizzle = 0xFFFFull << 5;
constexpr uint32_t kSwizzleShift = 5;
constexpr uint64_t kOptDestinationPhysical = 1ull << 21;
constexpr uint64_t kOptSourceMemory = 1ull << 22;
constexpr uint64_t kOptSourcePhysical = 1ull << 23;
constexpr uint64_t kOptGDeflate = 1ull << 24;
constexpr uint64_t kOptBcPack = 1ull << 25;

// The console's physical memory is counted in 64 KiB pages, and a view of it
// is what a request's physical option names.
constexpr uint64_t kPhysicalPageBytes = 65536;
constexpr uint64_t kHostPageBytes = 4096;

bool TraceEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("BLACKWALL_TRACE");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    return on;
}

#define DS_LOG(...)                                                \
    do {                                                           \
        std::fprintf(stderr, "[Blackwall][dstorage] " __VA_ARGS__); \
        std::fputc('\n', stderr);                                  \
        std::fflush(stderr);                                       \
    } while (0)

// Traces the first calls of a kind only; requests arrive by the thousand.
#define DS_TRACE(limit, ...)                                             \
    do {                                                                 \
        static std::atomic<int> ds_trace_count{0};                       \
        if (TraceEnabled() && ds_trace_count.fetch_add(1) < (limit)) {   \
            DS_LOG(__VA_ARGS__);                                         \
        }                                                                \
    } while (0)

int32_t HresultFromWin32(DWORD error) {
    return error == 0 ? kOk : static_cast<int32_t>((error & 0xFFFFu) | 0x80070000u);
}

// DSTORAGE_QUEUE_DESC
struct QueueDesc {
    uint64_t source_type;  // 0 = file, 1 = memory
    uint16_t capacity;
    int8_t priority;
    const char* name;
};
static_assert(sizeof(QueueDesc) == 0x18 && offsetof(QueueDesc, name) == 0x10, "DSTORAGE_QUEUE_DESC layout");

// DSTORAGE_REQUEST
struct Request {
    uint64_t options;
    void* destination;
    uint64_t destination_page_offset;  // UINT16 in the SDK, padded
    uint32_t destination_size;
    uint32_t reserved;
    void* source;                      // IDStorageFileX* or the source memory
    uint64_t file_offset;
    uint32_t source_size;
    uint32_t intermediate_size;
    uint64_t cancellation_tag;
    const char* name;
};
static_assert(sizeof(Request) == 0x48, "DSTORAGE_REQUEST size");
static_assert(offsetof(Request, destination_size) == 0x18 && offsetof(Request, source) == 0x20 &&
                  offsetof(Request, source_size) == 0x30 && offsetof(Request, name) == 0x40,
              "DSTORAGE_REQUEST layout");

// DSTORAGE_ERROR_RECORD
struct ErrorRecord {
    uint32_t failure_count;
    int32_t first_failure;
    uint32_t command_type;
    uint32_t reserved;
    char failed_request_name[64];
};
static_assert(sizeof(ErrorRecord) == 80, "DSTORAGE_ERROR_RECORD size");

// What the title holds: a pointer to the vtable pointer.
struct Object {
    void* const* vtbl = nullptr;
    std::atomic<int32_t> refs{1};
    void (*destroy)(Object*) = nullptr;
};

uint32_t WINAPI ObjectAddRef(Object* self) {
    return static_cast<uint32_t>(self->refs.fetch_add(1) + 1);
}

uint32_t WINAPI ObjectRelease(Object* self) {
    const int32_t left = self->refs.fetch_sub(1) - 1;
    if (left == 0 && self->destroy) self->destroy(self);
    return static_cast<uint32_t>(left);
}

// Every object has one interface, so any interface id answers with it.
int32_t WINAPI ObjectQueryInterface(Object* self, const void* /*riid*/, void** out) {
    if (!out) return kPointer;
    ObjectAddRef(self);
    *out = self;
    return kOk;
}

const char* const kInterfaceNames[] = {"IDStorageFactoryX", "IDStorageQueueX", "IDStorageFileX",
                                       "IDStorageStatusArrayX"};

template <int Interface, int Slot>
intptr_t WINAPI UnnamedSlot(Object* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    static std::atomic<int> calls{0};
    if (calls.fetch_add(1) < 4) {
        DS_LOG("%s slot %d is not implemented (0x%llx, 0x%llx, 0x%llx)", kInterfaceNames[Interface], Slot,
               static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
               static_cast<unsigned long long>(a3));
    }
    return 0;
}

#define DS_SLOT(fn) reinterpret_cast<void*>(&fn)

// ---- status array -----------------------------------------------------------

struct StatusEntry {
    std::atomic<bool> complete{true};
    std::atomic<int32_t> hr{kOk};
};

struct StatusArray : Object {
    uint32_t capacity = 0;
    StatusEntry* entries = nullptr;
};

void DestroyStatusArray(Object* self) {
    auto* array = static_cast<StatusArray*>(self);
    delete[] array->entries;
    delete array;
}

int32_t WINAPI StatusIsComplete(Object* self, uint32_t index) {
    auto* array = static_cast<StatusArray*>(self);
    return index < array->capacity && array->entries[index].complete.load() ? 1 : 0;
}

int32_t WINAPI StatusGetHResult(Object* self, uint32_t index) {
    auto* array = static_cast<StatusArray*>(self);
    if (index >= array->capacity) return kInvalidArg;
    const StatusEntry& entry = array->entries[index];
    return entry.complete.load() ? entry.hr.load() : kPending;
}

void* const kStatusArrayVtbl[] = {
    DS_SLOT(ObjectQueryInterface), DS_SLOT(ObjectAddRef), DS_SLOT(ObjectRelease),
    DS_SLOT(StatusIsComplete),   // 3, confirmed
    DS_SLOT(StatusGetHResult),   // 4, confirmed
    DS_SLOT((UnnamedSlot<3, 5>)),
};

// ---- file -------------------------------------------------------------------

struct File : Object {
    std::mutex mu;
    HANDLE handle = INVALID_HANDLE_VALUE;
};

void CloseFileLocked(File* file) {
    if (file->handle != INVALID_HANDLE_VALUE) {
        CloseHandle(file->handle);
        file->handle = INVALID_HANDLE_VALUE;
    }
}

void DestroyFile(Object* self) {
    auto* file = static_cast<File*>(self);
    CloseFileLocked(file);
    delete file;
}

void WINAPI FileClose(Object* self) {
    auto* file = static_cast<File*>(self);
    std::lock_guard<std::mutex> lock(file->mu);
    CloseFileLocked(file);
}

// The title owns the returned handle and closes it.
HANDLE WINAPI FileGetHandle(Object* self) {
    auto* file = static_cast<File*>(self);
    std::lock_guard<std::mutex> lock(file->mu);
    HANDLE copy = nullptr;
    if (file->handle == INVALID_HANDLE_VALUE ||
        !DuplicateHandle(GetCurrentProcess(), file->handle, GetCurrentProcess(), &copy, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        return INVALID_HANDLE_VALUE;
    }
    return copy;
}

void* const kFileVtbl[] = {
    DS_SLOT(ObjectQueryInterface), DS_SLOT(ObjectAddRef), DS_SLOT(ObjectRelease),
    DS_SLOT(FileClose),      // 3, confirmed
    DS_SLOT(FileGetHandle),  // 4, confirmed
    DS_SLOT((UnnamedSlot<2, 5>)),
};

// ---- what a request asks the queue to do ------------------------------------

enum class EntryKind { kRequest, kStatus, kSignal };

struct Entry {
    EntryKind kind = EntryKind::kRequest;
    Request request{};
    File* file = nullptr;           // held until the request has run
    StatusArray* status = nullptr;  // held until the status is written
    uint32_t index = 0;
    void* fence = nullptr;  // a signal: an ID3D12Fence*
    uint64_t fence_value = 0;
    bool cancelled = false;
};

void ReleaseEntry(const Entry& entry) {
    if (entry.file) ObjectRelease(entry.file);
    if (entry.status) ObjectRelease(entry.status);
}

struct Queue : Object {
    uint64_t source_type = 0;
    uint16_t capacity = 0;
    int8_t priority = 0;
    std::string name;
    std::mutex mu;
    std::condition_variable wake;
    std::vector<Entry> pending;    // enqueued, not yet submitted
    std::deque<Entry> submitted;
    std::thread worker;
    std::atomic<bool> stopping{false};
    // The scheduler slot this queue holds, and the turns its worker has been
    // served: the weight its priority buys is spent one turn at a time.
    int schedule_slot = -1;
    uint64_t turns = 0;
    // Entries submitted and not yet run, kept as one word so a caller reading the
    // scheduler stats does not have to take this queue's lock.
    std::atomic<uint32_t> queued_depth{0};
    int32_t first_failure = kOk;   // since the last status write; worker thread only
    // The queue's error record, written by the worker and drained by
    // RetrieveErrorRecord.  Both are under `mu`.
    ErrorRecord record{};
    // Issue #404: the queue's moving totals are 16-way sharded lock-free
    // counters, so the worker does not take the queue mutex to add to them and
    // a Query reads them without the lock.
    blackwall::ShardedCounter<16> bytes_completed;
    blackwall::ShardedCounter<16> requests_completed;
    blackwall::ShardedCounter<16> requests_failed;
};

// ---- scheduling: one request engine, weighted round robin over the queues ----
//
// The console's DirectStorage engine is one engine, and a queue's priority is how
// much of it that queue may have.  This shim models that with one process-wide
// turn: a request runs only while its queue holds the turn, and the turn moves by
// the weighted round robin in `blackwall/io/dstorage_scheduler.h`, over exactly
// the queues that have work.  A queue that has submitted work is ready, whatever
// its worker thread is doing at that instant, so the decision is a function of
// what was submitted and not of which thread woke first.
struct Arbiter {
    std::mutex mu;
    std::condition_variable cv;
    blackwall::io::WeightedRoundRobin wheels;
    std::vector<uint8_t> ready;  // one flag per slot
    std::vector<Queue*> queues;  // one entry per slot, for the stats reader
    int holder = -1;             // the slot holding the turn, -1 when free
};

Arbiter& TheArbiter() {
    static Arbiter arbiter;
    return arbiter;
}

int ArbiterAddQueue(Queue* queue) {
    Arbiter& arbiter = TheArbiter();
    std::lock_guard<std::mutex> lock(arbiter.mu);
    const int slot = arbiter.wheels.Add(queue->priority);
    if (slot < 0) return -1;
    const size_t at = static_cast<size_t>(slot);
    if (arbiter.ready.size() <= at) arbiter.ready.resize(at + 1, 0);
    if (arbiter.queues.size() <= at) arbiter.queues.resize(at + 1, nullptr);
    arbiter.ready[at] = 0;
    arbiter.queues[at] = queue;
    return slot;
}

void ArbiterRemoveQueue(int slot) {
    if (slot < 0) return;
    Arbiter& arbiter = TheArbiter();
    std::lock_guard<std::mutex> lock(arbiter.mu);
    const size_t at = static_cast<size_t>(slot);
    if (at < arbiter.queues.size()) arbiter.queues[at] = nullptr;
    if (at < arbiter.ready.size()) arbiter.ready[at] = 0;
    if (arbiter.holder == slot) arbiter.holder = -1;
    arbiter.wheels.Remove(slot);
    arbiter.cv.notify_all();
}

// A queue that has just submitted work is ready to be served. Announcing it here,
// rather than when its worker thread next runs, is what makes the order the
// scheduler answers a function of the submissions alone.
void ArbiterNoteWork(int slot) {
    if (slot < 0) return;
    Arbiter& arbiter = TheArbiter();
    std::lock_guard<std::mutex> lock(arbiter.mu);
    if (static_cast<size_t>(slot) >= arbiter.ready.size()) return;
    arbiter.ready[static_cast<size_t>(slot)] = 1;
    arbiter.cv.notify_all();
}

// Blocks until this queue holds the turn, answering false when the queue is being
// destroyed instead. Exactly one grant is made per turn, so the weights are spent
// on requests that actually run.
bool ArbiterWaitTurn(Queue* queue) {
    Arbiter& arbiter = TheArbiter();
    const int slot = queue->schedule_slot;
    if (slot < 0) return true;
    std::unique_lock<std::mutex> lock(arbiter.mu);
    arbiter.ready[static_cast<size_t>(slot)] = 1;
    for (;;) {
        if (queue->stopping.load()) return false;
        if (arbiter.holder == slot) {
            ++queue->turns;
            return true;
        }
        if (arbiter.holder == -1) {
            const int pick = arbiter.wheels.Next(arbiter.ready);
            if (pick >= 0) {
                arbiter.holder = pick;
                arbiter.cv.notify_all();
                if (pick == slot) {
                    ++queue->turns;
                    return true;
                }
            }
        }
        arbiter.cv.wait(lock);
    }
}

void ArbiterDropTurn(Queue* queue, bool more_waiting) {
    Arbiter& arbiter = TheArbiter();
    const int slot = queue->schedule_slot;
    if (slot < 0) return;
    std::lock_guard<std::mutex> lock(arbiter.mu);
    arbiter.holder = -1;
    if (!more_waiting && static_cast<size_t>(slot) < arbiter.ready.size()) {
        arbiter.ready[static_cast<size_t>(slot)] = 0;
    }
    arbiter.cv.notify_all();
}

uint32_t BcFormatOf(uint64_t options) {
    return static_cast<uint32_t>((options & kOptBcFormat) >> kBcFormatShift);
}

uint32_t SwizzleModeOf(uint64_t options) {
    return static_cast<uint32_t>((options & kOptSwizzle) >> kSwizzleShift);
}

// The compression a request's source is in. At most one of the flags is set;
// the order below is the precedence when more than one is.
bwio::DsCompression CompressionOf(uint64_t options) {
    if (options & kOptBcPack) return bwio::DsCompression::kBcPack;
    if (options & kOptGDeflate) return bwio::DsCompression::kGDeflate;
    if (options & kOptZlib) return bwio::DsCompression::kZlib;
    return bwio::DsCompression::kNone;
}

// Places a subresource's linear rows in the console's own swizzled layout.
//
// A swizzled destination is a texture's resource memory, so the request states
// the subresource's box in the one word the SDK leaves the title (`reserved`):
// its width in elements in the low half and its height in the high half, where
// an element is a 4x4 block for the BC formats this shim addresses.  The
// destination's format is the request's BC number field, so one field names the
// format a BCPack source holds and the format the blocks land in.
int32_t PlaceSwizzled(
    void* destination,
    size_t destination_capacity,
    uint32_t swizzle,
    uint32_t bc_format,
    uint32_t box,
    const std::vector<uint8_t>& decoded) {
    const uint32_t width = box & 0xFFFFu;
    const uint32_t height = box >> 16;
    if (width == 0 || height == 0) return kInvalidArg;

    uint32_t block_bytes = 0;
    uint32_t dxgi_format = 0;
    if (!bwio::DsBcPackBlockBytes(static_cast<uint8_t>(bc_format), &block_bytes) ||
        !bwio::DsBcPackDxgiFormat(static_cast<uint8_t>(bc_format), &dxgi_format)) {
        DS_TRACE(4, "swizzled destination names no BC format (%u)", bc_format);
        return kInvalidArg;
    }
    if (decoded.size() != static_cast<size_t>(width) * height * block_bytes) {
        DS_TRACE(4, "swizzled destination: %zu bytes for a %ux%u subresource of %u-byte blocks",
                 decoded.size(), width, height, block_bytes);
        return kInvalidArg;
    }

    XG_TEXTURE2D_DESC desc{};
    desc.Width = width * 4u;
    desc.Height = height * 4u;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = dxgi_format;
    desc.SampleDesc.Count = 1;
    desc.SwizzleMode = swizzle;
    XG_RESOURCE_LAYOUT layout{};
    bwxg::ComputeTexture2DLayout(desc, &layout);
    if (!bwxg::IsAddressable(layout)) {
        DS_TRACE(4, "swizzle mode %u has no texel addressing", swizzle);
        return kInvalidArg;
    }
    if (layout.SizeBytes > destination_capacity) {
        DS_TRACE(4, "swizzled destination holds %llu bytes, the request has %zu",
                 static_cast<unsigned long long>(layout.SizeBytes), destination_capacity);
        return kInvalidArg;
    }
    const uint32_t row_pitch = width * block_bytes;
    // The placement goes to the compute path when the run asked for it
    // (`BLACKWALL_GPU_BCPACK=1`) and the layout is one the untile kernel
    // covers; everything else - a switch that is off, a host without the
    // device, a tail mip, pipe bits - takes the CPU copy below, unchanged.
    bwxg::UntileParams untile;
    if (bwxg::UntileParamsFor(layout, 0, 0, &untile) &&
        bwgpu::GpuUntileSubresource(untile, decoded.data(), decoded.size(),
                                  static_cast<uint8_t*>(destination), destination_capacity)) {
        return kOk;
    }
    if (!bwxg::CopyIntoSubresource(layout, destination, 0, 0, decoded.data(), row_pitch)) {
        return kInvalidArg;
    }
    return kOk;
}

int32_t RunRequest(const Queue* queue, const Entry& entry) {
    const Request& r = entry.request;
    const bool source_memory = (r.options & kOptSourceMemory) != 0;
    const bool source_physical = (r.options & kOptSourcePhysical) != 0;
    const bool destination_physical = (r.options & kOptDestinationPhysical) != 0;
    if ((source_memory || source_physical) != (queue->source_type == 1)) return kInvalidArg;
    if (r.source_size == 0) return kOk;
    if (!r.destination || !r.source) return kInvalidArg;

    // A physical view is the console's own page of memory: a whole 64 KiB page
    // at its base, and the request names the 4 KiB page inside it the write
    // starts at.
    uint64_t destination_offset = 0;
    if (destination_physical) {
        if (reinterpret_cast<uintptr_t>(r.destination) % kPhysicalPageBytes != 0) return kInvalidArg;
        destination_offset = (r.destination_page_offset & 0xFFFFull) * kHostPageBytes;
        if (destination_offset >= r.destination_size) return kInvalidArg;
    }
    if (source_physical && reinterpret_cast<uintptr_t>(r.source) % kPhysicalPageBytes != 0) {
        return kInvalidArg;
    }

    auto* destination = static_cast<uint8_t*>(r.destination) + destination_offset;
    const size_t destination_capacity = r.destination_size - destination_offset;
    const bwio::DsCompression compression = CompressionOf(r.options);
    const uint32_t swizzle = SwizzleModeOf(r.options);

    // A request that needs no decode and no placement is read straight into the
    // destination, which is what a plain file transfer is.
    if (compression == bwio::DsCompression::kNone && swizzle == 0) {
        if (r.source_size > destination_capacity) return kInvalidArg;
        if (source_memory || source_physical) {
            std::memcpy(destination, r.source, r.source_size);
            return kOk;
        }
        std::lock_guard<std::mutex> lock(entry.file->mu);
        if (entry.file->handle == INVALID_HANDLE_VALUE) return HresultFromWin32(ERROR_INVALID_HANDLE);
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(r.file_offset);
        at.OffsetHigh = static_cast<DWORD>(r.file_offset >> 32);
        DWORD read = 0;
        if (!ReadFile(entry.file->handle, destination, r.source_size, &read, &at)) {
            return HresultFromWin32(GetLastError());
        }
        return read == r.source_size ? kOk : HresultFromWin32(ERROR_HANDLE_EOF);
    }

    std::vector<uint8_t> source_bytes(r.source_size);
    if (source_memory || source_physical) {
        std::memcpy(source_bytes.data(), r.source, r.source_size);
    } else {
        std::lock_guard<std::mutex> lock(entry.file->mu);
        if (entry.file->handle == INVALID_HANDLE_VALUE) return HresultFromWin32(ERROR_INVALID_HANDLE);
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(r.file_offset);
        at.OffsetHigh = static_cast<DWORD>(r.file_offset >> 32);
        DWORD read = 0;
        if (!ReadFile(entry.file->handle, source_bytes.data(), r.source_size, &read, &at)) {
            return HresultFromWin32(GetLastError());
        }
        if (read != r.source_size) return HresultFromWin32(ERROR_HANDLE_EOF);
    }

    // Decoding happens into a staging buffer, so a source that does not decode
    // leaves the destination untouched.
    std::vector<uint8_t> decoded;
    const blackwall::Status status = bwio::DsDecodeSource(
        compression, static_cast<uint8_t>(BcFormatOf(r.options)), source_bytes.data(),
        source_bytes.size(), destination_capacity, decoded);
    if (!status.ok()) {
        DS_TRACE(8, "request source did not decode: %s", status.message.c_str());
        return kFail;
    }

    if (swizzle != 0) {
        return PlaceSwizzled(destination, destination_capacity, swizzle, BcFormatOf(r.options),
                             r.reserved, decoded);
    }
    if (decoded.size() > destination_capacity) return kInvalidArg;
    if (!decoded.empty()) std::memcpy(destination, decoded.data(), decoded.size());
    return kOk;
}

// ID3D12Fence::Signal, which a queue's EnqueueSignal reaches through the
// fence's own vtable: IUnknown's three slots, GetCompletedValue,
// SetEventOnCompletion, then Signal.  A title's fence is the d3d12_xs proxy of
// that interface and a host fence is the same shape.
int32_t SignalFence(void* fence, uint64_t value) {
    if (!fence) return kInvalidArg;
    void* const* vtable = *static_cast<void* const* const*>(fence);
    if (!vtable || !vtable[5]) return kInvalidArg;
    using SignalFn = int32_t(WINAPI*)(void*, uint64_t);
    return reinterpret_cast<SignalFn>(vtable[5])(fence, value);
}

// Runs one entry of a queue that holds the engine's turn.
void RunEntry(Queue* queue, const Entry& entry) {
    int32_t hr = kOk;
    bool counted = true;  // a request or a signal is what the counters count
    if (entry.kind == EntryKind::kStatus) {
        counted = false;
        StatusEntry& slot = entry.status->entries[entry.index];
        slot.hr.store(queue->first_failure);
        slot.complete.store(true);
        queue->first_failure = kOk;
    } else if (entry.kind == EntryKind::kSignal) {
        hr = SignalFence(entry.fence, entry.fence_value);
    } else if (entry.cancelled) {
        // A cancelled request retires in queue order without running and
        // without counting as a failure.
        hr = kOk;
    } else {
        hr = RunRequest(queue, entry);
    }

    if (counted) {
        if (hr >= 0) {
            queue->requests_completed.Increment();
            if (entry.kind == EntryKind::kRequest) {
                queue->bytes_completed.Add(entry.request.source_size);
            }
        } else {
            queue->requests_failed.Increment();
            if (entry.kind == EntryKind::kRequest) {
                std::lock_guard<std::mutex> relock(queue->mu);
                if (queue->record.failure_count == 0) {
                    queue->record.first_failure = hr;
                    queue->record.command_type = 1;  // a read followed by a decode
                    queue->record.reserved = 0;
                    std::memset(queue->record.failed_request_name, 0,
                                sizeof(queue->record.failed_request_name));
                    if (entry.request.name) {
                        std::strncpy(queue->record.failed_request_name, entry.request.name,
                                     sizeof(queue->record.failed_request_name) - 1);
                    }
                }
                queue->record.failure_count++;
                if (queue->first_failure >= 0) queue->first_failure = hr;
            }
        }
    }
    if (hr < 0) {
        static std::atomic<int> reported{0};
        if (reported.fetch_add(1) < 16) {
            DS_LOG("%s failed: hr=0x%08X options=0x%llx offset=%llu size=%u",
                   entry.kind == EntryKind::kSignal ? "EnqueueSignal" : "request",
                   static_cast<unsigned>(hr),
                   static_cast<unsigned long long>(entry.request.options),
                   static_cast<unsigned long long>(entry.request.file_offset),
                   entry.request.source_size);
        }
    }
    ReleaseEntry(entry);
}

void QueueRun(Queue* queue) {
    for (;;) {
        Entry entry;
        bool more_waiting = false;
        {
            std::unique_lock<std::mutex> lock(queue->mu);
            queue->wake.wait(lock, [queue] {
                return queue->stopping.load() || !queue->submitted.empty();
            });
            if (queue->stopping.load()) return;
            entry = std::move(queue->submitted.front());
            queue->submitted.pop_front();
            more_waiting = !queue->submitted.empty();
            queue->queued_depth.store(static_cast<uint32_t>(queue->submitted.size()));
        }
        // Only one request runs at a time process-wide, under the turn the
        // scheduler grants by priority: a realtime queue's request does not wait
        // behind a low queue's backlog.
        const bool holds_turn = ArbiterWaitTurn(queue);
        if (!holds_turn || queue->stopping.load()) {
            ReleaseEntry(entry);
            if (holds_turn) ArbiterDropTurn(queue, false);
            return;
        }
        RunEntry(queue, entry);
        ArbiterDropTurn(queue, more_waiting);
    }
}

// Caller holds queue->mu.
void SubmitLocked(Queue* queue) {
    if (queue->pending.empty()) return;
    queue->submitted.insert(queue->submitted.end(), queue->pending.begin(), queue->pending.end());
    queue->pending.clear();
    queue->queued_depth.store(static_cast<uint32_t>(queue->submitted.size()));
    if (!queue->worker.joinable()) queue->worker = std::thread(&QueueRun, queue);
    ArbiterNoteWork(queue->schedule_slot);
    queue->wake.notify_one();
}

// Caller holds queue->mu. The console submits on its own once more than
// half of the queue's capacity is waiting.
void EnqueueLocked(Queue* queue, const Entry& entry) {
    queue->pending.push_back(entry);
    if (queue->pending.size() * 2 > queue->capacity) SubmitLocked(queue);
}

void DestroyQueue(Object* self) {
    auto* queue = static_cast<Queue*>(self);
    {
        std::lock_guard<std::mutex> lock(queue->mu);
        queue->stopping.store(true);
    }
    // The scheduler's slot goes first: a worker waiting for its turn is woken by
    // the removal and leaves, rather than holding a turn for a queue that is
    // going away.
    ArbiterRemoveQueue(queue->schedule_slot);
    queue->wake.notify_all();
    if (queue->worker.joinable()) queue->worker.join();
    queue->queued_depth.store(0);
    for (const Entry& entry : queue->pending) ReleaseEntry(entry);
    for (const Entry& entry : queue->submitted) ReleaseEntry(entry);
    delete queue;
}

void WINAPI QueueEnqueueRequest(Object* self, const Request* request) {
    auto* queue = static_cast<Queue*>(self);
    if (!request) return;
    DS_TRACE(8, "EnqueueRequest options=0x%llx file/source=%p offset=%llu size=%u -> %p (%u)",
             static_cast<unsigned long long>(request->options), request->source,
             static_cast<unsigned long long>(request->file_offset), request->source_size,
             request->destination, request->destination_size);
    Entry entry;
    entry.request = *request;
    if (!(request->options & kOptSourceMemory) && !(request->options & kOptSourcePhysical) &&
        request->source) {
        entry.file = static_cast<File*>(static_cast<Object*>(request->source));
        ObjectAddRef(entry.file);
    }
    std::lock_guard<std::mutex> lock(queue->mu);
    EnqueueLocked(queue, entry);
}

void WINAPI QueueEnqueueStatus(Object* self, Object* status_array, uint32_t index) {
    auto* queue = static_cast<Queue*>(self);
    auto* array = static_cast<StatusArray*>(status_array);
    if (!array || index >= array->capacity) {
        DS_LOG("EnqueueStatus ignored: array=%p index=%u", static_cast<void*>(array), index);
        return;
    }
    array->entries[index].complete.store(false);
    Entry entry;
    entry.kind = EntryKind::kStatus;
    entry.status = array;
    entry.index = index;
    ObjectAddRef(array);
    std::lock_guard<std::mutex> lock(queue->mu);
    EnqueueLocked(queue, entry);
}

void WINAPI QueueEnqueueSignal(Object* self, void* fence, uint64_t value) {
    auto* queue = static_cast<Queue*>(self);
    DS_TRACE(8, "EnqueueSignal fence=%p value=%llu", fence, static_cast<unsigned long long>(value));
    Entry entry;
    entry.kind = EntryKind::kSignal;
    entry.fence = fence;
    entry.fence_value = value;
    std::lock_guard<std::mutex> lock(queue->mu);
    EnqueueLocked(queue, entry);
}

void WINAPI QueueSubmit(Object* self) {
    auto* queue = static_cast<Queue*>(self);
    std::lock_guard<std::mutex> lock(queue->mu);
    SubmitLocked(queue);
}

// Every request whose cancellation tag matches retires without running: the
// tag matches when `(tag & mask) == value`, which is how the SDK states it.
void WINAPI QueueCancelRequestsWithTag(Object* self, uint64_t mask, uint64_t value) {
    auto* queue = static_cast<Queue*>(self);
    std::lock_guard<std::mutex> lock(queue->mu);
    size_t cancelled = 0;
    for (Entry& entry : queue->pending) {
        if (entry.kind != EntryKind::kRequest) continue;
        if ((entry.request.cancellation_tag & mask) != value) continue;
        entry.cancelled = true;
        ++cancelled;
    }
    // A request already submitted but not yet run is cancelled the same way.
    for (Entry& entry : queue->submitted) {
        if (entry.kind != EntryKind::kRequest) continue;
        if ((entry.request.cancellation_tag & mask) != value) continue;
        entry.cancelled = true;
        ++cancelled;
    }
    DS_TRACE(8, "CancelRequestsWithTag mask=0x%llx value=0x%llx -> %zu request(s)",
             static_cast<unsigned long long>(mask), static_cast<unsigned long long>(value), cancelled);
}

// DSTORAGE_QUEUE_INFO_*
constexpr uint32_t kQueueInfoDescription = 0;
constexpr uint32_t kQueueInfoEmpty = 1;
constexpr uint32_t kQueueInfoBytesCompleted = 2;

// void Query(DSTORAGE_QUEUE_INFO, void*, UINT32, UINT32*): an info type this
// shim does not fill answers with a size of zero, which is how a void call
// reports that it filled nothing.
void WINAPI QueueQuery(Object* self, uint32_t info_type, void* info, uint32_t info_size,
                       uint32_t* out_size) {
    auto* queue = static_cast<Queue*>(self);
    if (out_size) *out_size = 0;
    if (!out_size) return;
    if (info_type == kQueueInfoBytesCompleted) {
        // Issue #404: the moving total is read lock-free from its sharded
        // counters rather than taking the queue mutex.
        if (!info || info_size < sizeof(uint64_t)) return;
        const uint64_t completed = queue->bytes_completed.Value();
        std::memcpy(info, &completed, sizeof(uint64_t));
        *out_size = sizeof(uint64_t);
        return;
    }
    std::lock_guard<std::mutex> lock(queue->mu);
    switch (info_type) {
        case kQueueInfoDescription: {
            if (!info || info_size < sizeof(QueueDesc)) return;
            auto* desc = static_cast<QueueDesc*>(info);
            desc->source_type = queue->source_type;
            desc->capacity = queue->capacity;
            desc->priority = queue->priority;
            desc->name = queue->name.c_str();
            *out_size = sizeof(QueueDesc);
            return;
        }
        case kQueueInfoEmpty: {
            if (!info || info_size < sizeof(uint32_t)) return;
            const uint32_t empty =
                (queue->pending.empty() && queue->submitted.empty()) ? 1u : 0u;
            std::memcpy(info, &empty, sizeof(empty));
            *out_size = sizeof(empty);
            return;
        }
        default:
            DS_TRACE(8, "Query info type %u is not one this shim fills", info_type);
            return;
    }
}

// void RetrieveErrorRecord(DSTORAGE_ERROR_RECORD*): the queue hands its record
// over and starts a new one, which is what the SDK's reader does.
void WINAPI QueueRetrieveErrorRecord(Object* self, ErrorRecord* out) {
    auto* queue = static_cast<Queue*>(self);
    if (!out) return;
    std::lock_guard<std::mutex> lock(queue->mu);
    *out = queue->record;
    queue->record = ErrorRecord{};
}

void* const kQueueVtbl[] = {
    DS_SLOT(ObjectQueryInterface), DS_SLOT(ObjectAddRef), DS_SLOT(ObjectRelease),
    DS_SLOT(QueueEnqueueRequest),         // 3, confirmed
    DS_SLOT(QueueEnqueueStatus),          // 4, confirmed
    DS_SLOT(QueueEnqueueSignal),          // 5
    DS_SLOT(QueueSubmit),                 // 6, confirmed
    DS_SLOT(QueueCancelRequestsWithTag),  // 7
    DS_SLOT((UnnamedSlot<1, 8>)),
    DS_SLOT(QueueQuery),                  // 9
    DS_SLOT(QueueRetrieveErrorRecord),    // 10
    DS_SLOT((UnnamedSlot<1, 11>)),
};

// ---- factory ----------------------------------------------------------------

int32_t WINAPI FactoryCreateQueue(Object* /*self*/, const QueueDesc* desc, const void* /*riid*/, void** out) {
    if (!out) return kPointer;
    *out = nullptr;
    if (!desc || desc->source_type > 1 || desc->capacity < kMinQueueCapacity || desc->capacity > kMaxQueueCapacity) {
        DS_LOG("CreateQueue rejected source=%llu capacity=%u",
               static_cast<unsigned long long>(desc ? desc->source_type : 0),
               desc ? static_cast<unsigned>(desc->capacity) : 0u);
        return kInvalidArg;
    }
    auto* queue = new (std::nothrow) Queue();
    if (!queue) return kOutOfMemory;
    queue->vtbl = kQueueVtbl;
    queue->destroy = &DestroyQueue;
    queue->source_type = desc->source_type;
    queue->capacity = desc->capacity;
    queue->priority = desc->priority;
    queue->schedule_slot = ArbiterAddQueue(queue);
    if (desc->name) queue->name = desc->name;
    DS_TRACE(8, "CreateQueue source=%llu capacity=%u name=%s -> %p", static_cast<unsigned long long>(desc->source_type),
             desc->capacity, desc->name ? desc->name : "", static_cast<void*>(queue));
    *out = static_cast<Object*>(queue);
    return kOk;
}

int32_t WINAPI FactoryOpenFile(Object* /*self*/, const wchar_t* path, const void* /*riid*/, void** out) {
    if (!out) return kPointer;
    *out = nullptr;
    if (!path) return kInvalidArg;
    const HANDLE handle =
        CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const int32_t hr = HresultFromWin32(GetLastError());
        // The guest's own OpenFile reaches the host's CreateFileW directly, so
        // the runner's file hooks never see it. A title whose first streaming
        // read stalls is usually here, and this is the only record of it.
        blackwall::RecordBootShimFileOpened("dstorage-guest", std::wstring(path), false,
                                            static_cast<uint32_t>(hr));
        DS_LOG("OpenFile failed: %ls hr=0x%08X", path, static_cast<unsigned>(hr));
        return hr;
    }
    blackwall::RecordBootShimFileOpened("dstorage-guest", std::wstring(path), true, 0);
    auto* file = new (std::nothrow) File();
    if (!file) {
        CloseHandle(handle);
        return kOutOfMemory;
    }
    file->vtbl = kFileVtbl;
    file->destroy = &DestroyFile;
    file->handle = handle;
    DS_TRACE(32, "OpenFile %ls -> %p", path, static_cast<void*>(file));
    *out = static_cast<Object*>(file);
    return kOk;
}

int32_t WINAPI FactoryCreateStatusArray(Object* /*self*/, uint32_t capacity, const char* name, const void* /*riid*/,
                                        void** out) {
    if (!out) return kPointer;
    *out = nullptr;
    if (capacity == 0) return kInvalidArg;
    auto* array = new (std::nothrow) StatusArray();
    StatusEntry* entries = new (std::nothrow) StatusEntry[capacity];
    if (!array || !entries) {
        delete array;
        delete[] entries;
        return kOutOfMemory;
    }
    array->vtbl = kStatusArrayVtbl;
    array->destroy = &DestroyStatusArray;
    array->capacity = capacity;
    array->entries = entries;
    DS_TRACE(8, "CreateStatusArray capacity=%u name=%s -> %p", capacity, name ? name : "", static_cast<void*>(array));
    *out = static_cast<Object*>(array);
    return kOk;
}

void* const kFactoryVtbl[] = {
    DS_SLOT(ObjectQueryInterface), DS_SLOT(ObjectAddRef), DS_SLOT(ObjectRelease),
    DS_SLOT(FactoryCreateQueue),        // 3, confirmed
    DS_SLOT(FactoryOpenFile),           // 4, confirmed
    DS_SLOT(FactoryCreateStatusArray),  // 5, confirmed
    // The Xbox factory table repeats queue creation after its extra methods.
    // A title that uses that slot passes the same description (source type at
    // 0, capacity at 8, priority at 0xa, name at 0x10), the same interface id
    // and the same out pointer, so both slots answer with the same handler; a
    // title that gets nothing back there enqueues on a null queue later.
    DS_SLOT((UnnamedSlot<0, 6>)), DS_SLOT((UnnamedSlot<0, 7>)), DS_SLOT((UnnamedSlot<0, 8>)),
    DS_SLOT((UnnamedSlot<0, 9>)), DS_SLOT(FactoryCreateQueue),  // 10, queue creation
    DS_SLOT((UnnamedSlot<0, 11>)),
};

// The factory is a process-wide singleton and is never destroyed.
Object g_factory{kFactoryVtbl};

}  // namespace

// The scheduling of the factory's queues, one entry per live queue: the priority
// each was made with, the weight that buys, the turns served and the entries
// still waiting. Answers the number of queues, which may exceed `capacity`, so a
// caller with no buffer learns how many there are.
extern "C" __declspec(dllexport) int32_t WINAPI BlackwallDStorageGuestQueueStats(
    blackwall::io::QueueScheduleStats* out, uint32_t capacity) {
    if (!out && capacity != 0) return kPointer;
    Arbiter& arbiter = TheArbiter();
    std::lock_guard<std::mutex> lock(arbiter.mu);
    uint32_t written = 0;
    for (size_t slot = 0; slot < arbiter.queues.size(); ++slot) {
        Queue* queue = arbiter.queues[slot];
        if (!queue) continue;
        if (written < capacity && out) {
            blackwall::io::QueueScheduleStats& stats = out[written];
            stats.priority = queue->priority;
            stats.weight = arbiter.wheels.Weight(static_cast<int>(slot));
            stats.turns = queue->turns;
            stats.depth = queue->queued_depth.load();
            stats.slot = static_cast<uint32_t>(slot);
        }
        ++written;
    }
    return static_cast<int32_t>(written);
}

// The decoded BCPack disk cache's counters, so a run can see that a decode was
// answered from the disk instead of being run again.
extern "C" __declspec(dllexport) int32_t WINAPI BlackwallDStorageGuestBcPackCacheStats(
    blackwall::io::BcPackCacheStats* out) {
    if (!out) return kPointer;
    *out = blackwall::io::BcPackDecodeCache::Shared().Stats();
    return kOk;
}

extern "C" __declspec(dllexport) int32_t WINAPI DStorageGetFactory(const void* riid, void** out) {
    if (!out) return kPointer;
    if (riid) {
        const auto* g = static_cast<const uint32_t*>(riid);
        DS_TRACE(4, "DStorageGetFactory riid=%08x-%08x-%08x-%08x", g[0], g[1], g[2], g[3]);
    }
    ObjectAddRef(&g_factory);
    *out = &g_factory;
    return kOk;
}

#else  // !_WIN32

extern "C" int32_t DStorageGetFactory(const void*, void** out) {
    if (out) *out = nullptr;
    return static_cast<int32_t>(0x80004001u);
}

#endif
