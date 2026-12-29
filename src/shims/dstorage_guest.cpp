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
// match what a title builds, and so does each interface's vtable. Every slot is
// named in a per-interface table in the declaration order that header gives
// (IUnknown's three slots, the interface's own methods, then the ones its X1
// and X2 extensions add). A slot this shim has no handler for answers E_NOTIMPL,
// never 0 - a title reads 0 as S_OK and carries on against state that never
// moved - and is named, logged and counted; so is a call past the documented
// table, which the padded vtables catch before it reads past the array.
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
#include "blackwall/runtime/hle_api.h"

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
//   bits 1..4    the BC number of the blocks: 1, 2, 3, 4, 5, 6, 7 or 8.
//                2 is BC2 and 8 is BC6H_SF16; 1, 3, 4, 5, 6 and 7 are BC1 to
//                BC7 as before. It names the format a BCPack source holds and
//                the format a swizzled destination holds, so one field serves
//                both.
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

#define DS_LOG(...)                                                             \
    do {                                                                        \
        char ds_buf_[512];                                                      \
        int ds_len_ = std::snprintf(ds_buf_, sizeof(ds_buf_) - 2u,              \
                                    "[Blackwall][dstorage] " __VA_ARGS__);      \
        if (ds_len_ > 0) {                                                      \
            size_t ds_n_ = static_cast<size_t>(ds_len_);                        \
            if (ds_n_ >= sizeof(ds_buf_) - 1u) ds_n_ = sizeof(ds_buf_) - 2u;    \
            ds_buf_[ds_n_++] = '\n';                                            \
            DWORD ds_written_ = 0;                                              \
            WriteFile(GetStdHandle(STD_ERROR_HANDLE), ds_buf_,                  \
                      static_cast<DWORD>(ds_n_), &ds_written_, nullptr);        \
        }                                                                       \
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

// ---- slot names, the unanswered-slot answer and the factory's state --------

const char* const kInterfaceNames[] = {"IDStorageFactoryX", "IDStorageQueueX", "IDStorageFileX",
                                       "IDStorageStatusArrayX"};

// The index into kInterfaceNames, the slot tables and the diagnostics exports.
constexpr uint32_t kFactoryInterface = 0;
constexpr uint32_t kQueueInterface = 1;
constexpr uint32_t kFileInterface = 2;
constexpr uint32_t kStatusArrayInterface = 3;
constexpr uint32_t kInterfaceCount = 4;

// Every vtable is padded to this many entries with guarded slots, so a call past
// the documented methods lands on a handler this file owns instead of reading
// past the array. It leaves room for the IDStorageQueueX1/X2 extension slots.
constexpr uint32_t kMaxSlots = 16;

// Each interface's vtable shape in the declaration order the public dstorage_xs.h
// gives: IUnknown's three slots, then the interface's own methods, then the ones
// its X1 and X2 extensions add. These tables name a slot in the log and tell a
// documented method apart from a slot past the documented interface.
const char* const kFactorySlotNames[] = {
    "QueryInterface", "AddRef", "Release",
    "CreateQueue",           // 3,  IDStorageFactoryX
    "OpenFile",              // 4
    "CreateStatusArray",     // 5
    "SetCpuAffinity",        // 6
    "SetDebugFlags",         // 7
    "SetStagingBufferSize",  // 8
    "GetStats",              // 9,  IDStorageFactoryX1
    "CreateQueue1",          // 10, IDStorageFactoryX2
};
const char* const kQueueSlotNames[] = {
    "QueryInterface", "AddRef", "Release",
    "EnqueueRequest",         // 3,  IDStorageQueueX
    "EnqueueStatus",          // 4
    "EnqueueSignal",          // 5
    "Submit",                 // 6
    "CancelRequestsWithTag",  // 7
    "Close",                  // 8
    "GetErrorEvent",          // 9
    "RetrieveErrorRecord",    // 10
    "Query",                  // 11
    "EnqueueSetEvent",        // 12, IDStorageQueueX1
    "Query1",                 // 13, IDStorageQueueX2
};
const char* const kFileSlotNames[] = {
    "QueryInterface", "AddRef", "Release",
    "Close",      // 3, IDStorageFileX
    "GetHandle",  // 4
};
const char* const kStatusArraySlotNames[] = {
    "QueryInterface", "AddRef", "Release",
    "IsComplete",  // 3, IDStorageStatusArrayX
    "GetHResult",  // 4
};

const char* const* SlotNamesOf(uint32_t interface) {
    switch (interface) {
        case kFactoryInterface: return kFactorySlotNames;
        case kQueueInterface: return kQueueSlotNames;
        case kFileInterface: return kFileSlotNames;
        case kStatusArrayInterface: return kStatusArraySlotNames;
        default: return nullptr;
    }
}

uint32_t SlotCountOf(uint32_t interface) {
    switch (interface) {
        case kFactoryInterface: return sizeof(kFactorySlotNames) / sizeof(kFactorySlotNames[0]);
        case kQueueInterface: return sizeof(kQueueSlotNames) / sizeof(kQueueSlotNames[0]);
        case kFileInterface: return sizeof(kFileSlotNames) / sizeof(kFileSlotNames[0]);
        case kStatusArrayInterface: return sizeof(kStatusArraySlotNames) / sizeof(kStatusArraySlotNames[0]);
        default: return 0;
    }
}

// The documented name of a slot, or nullptr when the slot is past the
// interface's table or names no interface.
const char* SlotNameOf(uint32_t interface, uint32_t slot) {
    if (interface >= kInterfaceCount || slot >= kMaxSlots) return nullptr;
    const char* const* names = SlotNamesOf(interface);
    if (!names || slot >= SlotCountOf(interface)) return nullptr;
    return names[slot];
}

// Calls that reached a slot this shim has no handler for, one counter per
// interface and slot number: a documented method it does not answer and a slot
// past the documented table both land here.
std::atomic<uint32_t> g_unanswered_calls[kInterfaceCount][kMaxSlots];

// A slot with no handler. It logs (at most four lines per slot), counts the
// call, names the slot when the public table names it, and returns E_NOTIMPL:
// never 0, which a title reads as S_OK and acts on.
template <uint32_t Interface, uint32_t Slot>
intptr_t WINAPI UnansweredSlot(Object* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    g_unanswered_calls[Interface][Slot].fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 4) {
        const char* name = SlotNameOf(Interface, Slot);
        if (name) {
            DS_LOG("%s::%s (slot %u) is not answered here: E_NOTIMPL (0x%llx, 0x%llx, 0x%llx)",
                   kInterfaceNames[Interface], name, Slot, static_cast<unsigned long long>(a1),
                   static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3));
        } else {
            DS_LOG("%s slot %u is past the documented table: E_NOTIMPL (0x%llx, 0x%llx, 0x%llx)",
                   kInterfaceNames[Interface], Slot, static_cast<unsigned long long>(a1),
                   static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3));
        }
    }
    return static_cast<intptr_t>(kNotImpl);
}

// ---- factory state ----------------------------------------------------------

constexpr uint32_t kDefaultStagingBufferBytes = 32u << 20;

// DSTORAGE_PRIORITY's low, normal, high and realtime buckets, indexed 0 to 3; a
// priority outside the range is held to the nearest end, as the scheduler does.
uint32_t PriorityBucketOf(int8_t priority) {
    const int index = static_cast<int>(priority) + 1;
    if (index < 0) return 0;
    if (index > 3) return 3;
    return static_cast<uint32_t>(index);
}

// What the factory's own methods record: the CPU affinity, debug flags and
// staging buffer size a title set, and the open queues and files. The counters
// answer SetStagingBufferSize's rule that no queue or file may exist when the
// staging buffer changes, and the counts GetStats reports.
struct FactoryState {
    std::mutex mu;
    uint64_t cpu_affinity = 0;
    uint32_t debug_flags = 0;
    uint32_t staging_buffer_bytes = kDefaultStagingBufferBytes;
    uint32_t open_queues = 0;
    uint32_t open_files = 0;
    uint32_t max_open_files = 0;
    uint32_t cumulative_files = 0;
    uint32_t open_queues_by_priority[4] = {};
    uint32_t max_queues_by_priority[4] = {};
    uint32_t cumulative_queues_by_priority[4] = {};
};

FactoryState& TheFactoryState() {
    static FactoryState state;
    return state;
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

void* const kStatusArrayVtbl[kMaxSlots] = {
    DS_SLOT(ObjectQueryInterface), DS_SLOT(ObjectAddRef), DS_SLOT(ObjectRelease),
    DS_SLOT(StatusIsComplete),  // 3, IDStorageStatusArrayX::IsComplete, confirmed
    DS_SLOT(StatusGetHResult),  // 4, IDStorageStatusArrayX::GetHResult, confirmed
    // 5 and up are past IDStorageStatusArrayX's documented table.
    DS_SLOT((UnansweredSlot<kStatusArrayInterface, 5>)), DS_SLOT((UnansweredSlot<kStatusArrayInterface, 6>)),
    DS_SLOT((UnansweredSlot<kStatusArrayInterface, 7>)), DS_SLOT((UnansweredSlot<kStatusArrayInterface, 8>)),
    DS_SLOT((UnansweredSlot<kStatusArrayInterface, 9>)), DS_SLOT((UnansweredSlot<kStatusArrayInterface, 10>)),
    DS_SLOT((UnansweredSlot<kStatusArrayInterface, 11>)), DS_SLOT((UnansweredSlot<kStatusArrayInterface, 12>)),
    DS_SLOT((UnansweredSlot<kStatusArrayInterface, 13>)), DS_SLOT((UnansweredSlot<kStatusArrayInterface, 14>)),
    DS_SLOT((UnansweredSlot<kStatusArrayInterface, 15>)),
};

// ---- file -------------------------------------------------------------------

struct File : Object {
    std::mutex mu;
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::string path;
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
    {
        FactoryState& state = TheFactoryState();
        std::lock_guard<std::mutex> lock(state.mu);
        if (state.open_files > 0) --state.open_files;
    }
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

void* const kFileVtbl[kMaxSlots] = {
    DS_SLOT(ObjectQueryInterface), DS_SLOT(ObjectAddRef), DS_SLOT(ObjectRelease),
    DS_SLOT(FileClose),      // 3, IDStorageFileX::Close, confirmed
    DS_SLOT(FileGetHandle),  // 4, IDStorageFileX::GetHandle, confirmed
    // 5 and up are past IDStorageFileX's documented table.
    DS_SLOT((UnansweredSlot<kFileInterface, 5>)), DS_SLOT((UnansweredSlot<kFileInterface, 6>)),
    DS_SLOT((UnansweredSlot<kFileInterface, 7>)), DS_SLOT((UnansweredSlot<kFileInterface, 8>)),
    DS_SLOT((UnansweredSlot<kFileInterface, 9>)), DS_SLOT((UnansweredSlot<kFileInterface, 10>)),
    DS_SLOT((UnansweredSlot<kFileInterface, 11>)), DS_SLOT((UnansweredSlot<kFileInterface, 12>)),
    DS_SLOT((UnansweredSlot<kFileInterface, 13>)), DS_SLOT((UnansweredSlot<kFileInterface, 14>)),
    DS_SLOT((UnansweredSlot<kFileInterface, 15>)),
};

// ---- what a request asks the queue to do ------------------------------------

enum class EntryKind { kRequest, kStatus, kSignal, kEvent };

struct Entry {
    EntryKind kind = EntryKind::kRequest;
    Request request{};
    // The request's debug name, copied out of DSTORAGE_REQUEST::Name at enqueue:
    // the title owns the string behind that pointer and may free or reuse it
    // before the request runs or fails.
    std::string name;
    File* file = nullptr;           // held until the request has run
    StatusArray* status = nullptr;  // held until the status is written
    uint32_t index = 0;
    void* fence = nullptr;  // a signal: an ID3D12Fence*
    uint64_t fence_value = 0;
    HANDLE event = nullptr;  // a set-event: the queue's own duplicate
    bool cancelled = false;
};

uint32_t FenceAddRef(void* fence) {
    if (!fence) return 0;
    void* const* vtable = *static_cast<void* const* const*>(fence);
    if (!vtable || !vtable[1]) return 0;
    using AddRefFn = uint32_t(WINAPI*)(void*);
    return reinterpret_cast<AddRefFn>(vtable[1])(fence);
}

void FenceRelease(void* fence) {
    if (!fence) return;
    void* const* vtable = *static_cast<void* const* const*>(fence);
    if (!vtable || !vtable[2]) return;
    using ReleaseFn = uint32_t(WINAPI*)(void*);
    reinterpret_cast<ReleaseFn>(vtable[2])(fence);
}

void ReleaseEntry(const Entry& entry) {
    if (entry.file) ObjectRelease(entry.file);
    if (entry.status) ObjectRelease(entry.status);
    if (entry.fence) FenceRelease(entry.fence);
    // The duplicate an EnqueueSetEvent entry holds is released here, whether
    // the entry has run or the queue is destroyed with it still waiting.
    if (entry.event) CloseHandle(entry.event);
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
    // Close (slot 8): once closed the queue accepts no more work, and Close
    // waits until everything enqueued before it has run or failed. `running`
    // names the one entry the worker holds outside `submitted`.
    bool closed = false;
    bool closed_logged = false;
    bool running = false;
    std::condition_variable idle;
    // GetErrorEvent (slot 9): the event the queue signals when a request fails.
    // The queue keeps this handle and hands the title a duplicate of it.
    HANDLE error_event = nullptr;
    // What GetStats reports: entries accepted of each kind.
    std::atomic<uint32_t> requests_enqueued{0};
    std::atomic<uint32_t> statuses_enqueued{0};
    std::atomic<uint32_t> signals_enqueued{0};
    std::atomic<uint32_t> events_enqueued{0};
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

// Reserves and consumes one scheduler turn for this queue, answering false when
// the queue is being destroyed instead. The turn is consumed before the entry
// runs, so blocking disk I/O and CPU decode in one queue do not hold the global
// Arbiter while other queues' entries can run. The next wheel slot is reserved
// while its queue is still work-ready, which keeps the weighted turn counts in
// priority order even when entries overlap.
bool ArbiterWaitTurn(Queue* queue) {
    Arbiter& arbiter = TheArbiter();
    const int slot = queue->schedule_slot;
    if (slot < 0) return true;
    std::unique_lock<std::mutex> lock(arbiter.mu);
    if (static_cast<size_t>(slot) >= arbiter.ready.size()) return true;
    arbiter.ready[static_cast<size_t>(slot)] = 1;
    for (;;) {
        if (queue->stopping.load()) {
            if (arbiter.holder == slot) arbiter.holder = -1;
            arbiter.cv.notify_all();
            return false;
        }
        if (arbiter.holder == slot) {
            arbiter.holder = -1;
            ++queue->turns;
            arbiter.cv.notify_all();
            return true;
        }
        if (arbiter.holder == -1) {
            const int pick = arbiter.wheels.Next(arbiter.ready);
            if (pick >= 0) {
                arbiter.holder = pick;
                arbiter.cv.notify_all();
                continue;
            }
        }
        arbiter.cv.wait(lock);
    }
}

// Records whether this queue still has submitted entries after the entry that
// just consumed its turn was popped. The turn itself was already consumed by
// ArbiterWaitTurn, so independent queues can now overlap their blocking work.
void ArbiterDropTurn(Queue* queue, bool more_waiting) {
    Arbiter& arbiter = TheArbiter();
    const int slot = queue->schedule_slot;
    if (slot < 0) return;
    std::lock_guard<std::mutex> lock(arbiter.mu);
    if (static_cast<size_t>(slot) < arbiter.ready.size()) {
        arbiter.ready[static_cast<size_t>(slot)] = more_waiting ? 1 : 0;
    }
    if (arbiter.holder == slot) arbiter.holder = -1;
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
    uint32_t block_bytes = 0;
    uint32_t dxgi_format = 0;
    if (!bwio::DsBcPackBlockBytes(static_cast<uint8_t>(bc_format), &block_bytes) ||
        !bwio::DsBcPackDxgiFormat(static_cast<uint8_t>(bc_format), &dxgi_format)) {
        DS_TRACE(4, "swizzled destination names no BC format (%u)", bc_format);
        return kInvalidArg;
    }
    uint32_t width = box & 0xFFFFu;
    uint32_t height = box >> 16;
    if (box == 0) {
        // No explicit box: place the decoded blocks as one linear row of
        // blocks in the standard default swizzle placement.
        if (decoded.empty()) return kOk;
        if (decoded.size() % block_bytes != 0) return kInvalidArg;
        const uint64_t blocks = decoded.size() / block_bytes;
        if (blocks > 0xFFFFull) return kInvalidArg;
        width = static_cast<uint32_t>(blocks);
        height = 1;
    } else if (width == 0 || height == 0) {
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

// Reads at an explicit offset on a handle opened FILE_FLAG_OVERLAPPED, waiting
// for an asynchronous completion when the host returns ERROR_IO_PENDING. A
// synchronous handle takes the same path and completes inline.
bool ReadFileAt(HANDLE handle, void* destination, uint32_t size, uint64_t offset,
                uint32_t* out_read) {
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(offset);
    at.OffsetHigh = static_cast<DWORD>(offset >> 32);
    // Several queues can read from the same file at once, and every read here
    // uses its own duplicate handle to the same file object. With hEvent left
    // NULL, completion is signalled on the file object and concurrent reads
    // wake each other's GetOverlappedResult, returning another request's byte
    // count or zero. A private event per read keeps each wait on its own
    // completion.
    at.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!at.hEvent) {
        const DWORD error = GetLastError();
        SetLastError(error);
        return false;
    }
    DWORD read = 0;
    BOOL ok = ReadFile(handle, destination, size, &read, &at);
    if (!ok) {
        const DWORD error = GetLastError();
        if (error != ERROR_IO_PENDING) {
            CloseHandle(at.hEvent);
            SetLastError(error);
            return false;
        }
        if (!GetOverlappedResult(handle, &at, &read, TRUE)) {
            const DWORD wait_error = GetLastError();
            CloseHandle(at.hEvent);
            SetLastError(wait_error);
            return false;
        }
        ok = TRUE;
    }
    CloseHandle(at.hEvent);
    if (!ok) return false;
    *out_read = read;
    return true;
}

// Reads a request's source out of a file object without holding the file's
// mutex across the blocking I/O. The handle is duplicated under the mutex and
// the read runs on the duplicate with the mutex released, so a slow read never
// stalls FileClose, FileGetHandle or another request on the same file, and the
// handle it reads stays valid even when the title closes its own.
bool ReadFileFromObject(File* file, void* destination, uint32_t size, uint64_t offset,
                        uint32_t* out_read) {
    HANDLE handle = INVALID_HANDLE_VALUE;
    {
        std::lock_guard<std::mutex> lock(file->mu);
        if (file->handle == INVALID_HANDLE_VALUE) {
            SetLastError(ERROR_INVALID_HANDLE);
            return false;
        }
        if (!DuplicateHandle(GetCurrentProcess(), file->handle, GetCurrentProcess(), &handle, 0,
                             FALSE, DUPLICATE_SAME_ACCESS)) {
            return false;
        }
    }
    const bool ok = ReadFileAt(handle, destination, size, offset, out_read);
    const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(handle);
    if (!ok) SetLastError(error);
    return ok;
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
        uint32_t read = 0;
        if (!ReadFileFromObject(entry.file, destination, r.source_size, r.file_offset, &read)) {
            return HresultFromWin32(GetLastError());
        }
        if (read != r.source_size) {
            DS_LOG("ReadFileFromObject short read: offset=%llu size=%u read=%u file=%s",
                   static_cast<unsigned long long>(r.file_offset), r.source_size, read,
                   (entry.file && !entry.file->path.empty()) ? entry.file->path.c_str() : "(none)");
            return HresultFromWin32(ERROR_HANDLE_EOF);
        }
        return kOk;
    }

    std::vector<uint8_t> source_bytes(r.source_size);
    if (source_memory || source_physical) {
        std::memcpy(source_bytes.data(), r.source, r.source_size);
    } else {
        uint32_t read = 0;
        if (!ReadFileFromObject(entry.file, source_bytes.data(), r.source_size, r.file_offset,
                                &read)) {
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

// Caller holds queue->mu. Makes the queue's error event on first use, and arms
// it when a failure is already waiting to be retrieved.
bool EnsureErrorEventLocked(Queue* queue) {
    if (!queue->error_event) {
        queue->error_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!queue->error_event) return false;
    }
    if (queue->record.failure_count > 0) SetEvent(queue->error_event);
    return true;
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
    } else if (entry.kind == EntryKind::kEvent) {
        // A set-event retires in queue order like the rest: every entry
        // enqueued before it has run or failed when the event is signalled.
        counted = false;
        if (entry.event && !SetEvent(entry.event)) {
            DS_TRACE(4, "EnqueueSetEvent: SetEvent failed hr=0x%08X",
                     static_cast<unsigned>(HresultFromWin32(GetLastError())));
        }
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
                    if (!entry.name.empty()) {
                        std::strncpy(queue->record.failed_request_name, entry.name.c_str(),
                                     sizeof(queue->record.failed_request_name) - 1);
                    }
                }
                queue->record.failure_count++;
                if (EnsureErrorEventLocked(queue)) SetEvent(queue->error_event);
                if (queue->first_failure >= 0) queue->first_failure = hr;
            }
        }
    }
    if (hr < 0) {
        static std::atomic<int> reported{0};
        if (reported.fetch_add(1) < 16) {
            DS_LOG("%s failed: hr=0x%08X options=0x%llx offset=%llu size=%u file=%s",
                   entry.kind == EntryKind::kSignal ? "EnqueueSignal" : "request",
                   static_cast<unsigned>(hr),
                   static_cast<unsigned long long>(entry.request.options),
                   static_cast<unsigned long long>(entry.request.file_offset),
                   entry.request.source_size,
                   (entry.file && !entry.file->path.empty()) ? entry.file->path.c_str() : "(none)");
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
            queue->running = true;
        }
        // Only one request runs at a time process-wide, under the turn the
        // scheduler grants by priority: a realtime queue's request does not wait
        // behind a low queue's backlog.
        const bool holds_turn = ArbiterWaitTurn(queue);
        if (!holds_turn || queue->stopping.load()) {
            {
                std::lock_guard<std::mutex> lock(queue->mu);
                queue->running = false;
            }
            queue->idle.notify_all();
            ReleaseEntry(entry);
            if (holds_turn) ArbiterDropTurn(queue, false);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(queue->mu);
            more_waiting = !queue->submitted.empty();
        }
        // The scheduler turn is consumed before the entry runs, so this queue's
        // blocking I/O and decode overlap other queues' entries. One worker per
        // queue still retires entries strictly in order, keeping status, signal
        // and event entries behind every request enqueued before them.
        ArbiterDropTurn(queue, more_waiting);
        RunEntry(queue, entry);
        {
            std::lock_guard<std::mutex> lock(queue->mu);
            queue->running = false;
        }
        queue->idle.notify_all();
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
    if (queue->error_event) CloseHandle(queue->error_event);
    {
        FactoryState& state = TheFactoryState();
        std::lock_guard<std::mutex> lock(state.mu);
        if (state.open_queues > 0) --state.open_queues;
        const uint32_t bucket = PriorityBucketOf(queue->priority);
        if (state.open_queues_by_priority[bucket] > 0) --state.open_queues_by_priority[bucket];
    }
    delete queue;
}

// A closed queue completes nothing more, whatever is submitted to it; the first
// attempt is logged and the rest are dropped quietly. Caller holds queue->mu.
bool RefuseClosedLocked(Queue* queue, const char* method) {
    if (!queue->closed) return false;
    if (!queue->closed_logged) {
        queue->closed_logged = true;
        DS_LOG("%s called on a closed queue: ignored", method);
    }
    return true;
}

void WINAPI QueueEnqueueRequest(Object* self, const Request* request) {
    auto* queue = static_cast<Queue*>(self);
    if (!request) return;
    DS_TRACE(8, "EnqueueRequest options=0x%llx file/source=%p offset=%llu size=%u -> %p (%u)",
             static_cast<unsigned long long>(request->options), request->source,
             static_cast<unsigned long long>(request->file_offset), request->source_size,
             request->destination, request->destination_size);
    std::lock_guard<std::mutex> lock(queue->mu);
    if (RefuseClosedLocked(queue, "EnqueueRequest")) return;
    Entry entry;
    entry.request = *request;
    // The title owns the string DSTORAGE_REQUEST::Name points at and may free or
    // overwrite it as soon as EnqueueRequest returns, so the entry keeps its own
    // copy and drops the raw pointer.
    if (request->name) entry.name = request->name;
    entry.request.name = nullptr;
    if (!(request->options & kOptSourceMemory) && !(request->options & kOptSourcePhysical) &&
        request->source) {
        entry.file = static_cast<File*>(static_cast<Object*>(request->source));
        ObjectAddRef(entry.file);
    }
    queue->requests_enqueued.fetch_add(1, std::memory_order_relaxed);
    EnqueueLocked(queue, entry);
}

void WINAPI QueueEnqueueStatus(Object* self, Object* status_array, uint32_t index) {
    auto* queue = static_cast<Queue*>(self);
    auto* array = static_cast<StatusArray*>(status_array);
    if (!array || index >= array->capacity) {
        DS_LOG("EnqueueStatus ignored: array=%p index=%u", static_cast<void*>(array), index);
        return;
    }
    std::lock_guard<std::mutex> lock(queue->mu);
    if (RefuseClosedLocked(queue, "EnqueueStatus")) return;
    array->entries[index].complete.store(false);
    Entry entry;
    entry.kind = EntryKind::kStatus;
    entry.status = array;
    entry.index = index;
    ObjectAddRef(array);
    queue->statuses_enqueued.fetch_add(1, std::memory_order_relaxed);
    EnqueueLocked(queue, entry);
}

void WINAPI QueueEnqueueSignal(Object* self, void* fence, uint64_t value) {
    auto* queue = static_cast<Queue*>(self);
    DS_TRACE(8, "EnqueueSignal fence=%p value=%llu", fence, static_cast<unsigned long long>(value));
    std::lock_guard<std::mutex> lock(queue->mu);
    if (RefuseClosedLocked(queue, "EnqueueSignal")) return;
    Entry entry;
    entry.kind = EntryKind::kSignal;
    entry.fence = fence;
    FenceAddRef(fence);
    entry.fence_value = value;
    queue->signals_enqueued.fetch_add(1, std::memory_order_relaxed);
    EnqueueLocked(queue, entry);
}

// EnqueueSetEvent (slot 12, IDStorageQueueX1): the queue signals the title's
// event once every entry enqueued before it has completed, in queue order. The
// handle is duplicated at enqueue so the title may close its own copy at once;
// the duplicate is released once the entry has run or the queue is destroyed.
void WINAPI QueueEnqueueSetEvent(Object* self, HANDLE event) {
    auto* queue = static_cast<Queue*>(self);
    DS_TRACE(8, "EnqueueSetEvent event=%p", event);
    if (!event) {
        DS_LOG("EnqueueSetEvent ignored: null event");
        return;
    }
    std::lock_guard<std::mutex> lock(queue->mu);
    if (RefuseClosedLocked(queue, "EnqueueSetEvent")) return;
    HANDLE duplicate = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &duplicate, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        DS_LOG("EnqueueSetEvent ignored: DuplicateHandle failed hr=0x%08X",
               static_cast<unsigned>(HresultFromWin32(GetLastError())));
        return;
    }
    Entry entry;
    entry.kind = EntryKind::kEvent;
    entry.event = duplicate;
    queue->events_enqueued.fetch_add(1, std::memory_order_relaxed);
    EnqueueLocked(queue, entry);
}

void WINAPI QueueSubmit(Object* self) {
    auto* queue = static_cast<Queue*>(self);
    std::lock_guard<std::mutex> lock(queue->mu);
    if (queue->closed) return;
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

// Query1 (slot 13, IDStorageQueueX2) fills the extended queue info from the
// queue's own counters and pending sizes under the queue lock. The shim
// documents one extended info type; a type it does not fill answers with a
// size of zero, and so does a buffer too small for the structure, which is the
// same size negotiation the base Query uses.
constexpr uint32_t kQueueInfo1Extended = 0;

struct QueueInfo1 {
    uint64_t bytes_completed;    // source bytes the queue's requests have moved
    uint32_t queued_depth;       // submitted entries not yet run
    uint32_t pending_depth;      // enqueued entries not yet submitted
    uint32_t requests_enqueued;  // entries accepted of each kind
    uint32_t statuses_enqueued;
    uint32_t signals_enqueued;
    uint32_t events_enqueued;
};
static_assert(sizeof(QueueInfo1) == 32, "extended queue info size");

void WINAPI QueueQuery1(Object* self, uint32_t info_type, void* info, uint32_t info_size,
                        uint32_t* out_size) {
    auto* queue = static_cast<Queue*>(self);
    if (out_size) *out_size = 0;
    if (!out_size) return;
    if (info_type != kQueueInfo1Extended) {
        DS_TRACE(8, "Query1 info type %u is not one this shim fills", info_type);
        return;
    }
    std::lock_guard<std::mutex> lock(queue->mu);
    if (!info || info_size < sizeof(QueueInfo1)) return;
    QueueInfo1 filled{};
    filled.bytes_completed = queue->bytes_completed.Value();
    filled.queued_depth = static_cast<uint32_t>(queue->submitted.size());
    filled.pending_depth = static_cast<uint32_t>(queue->pending.size());
    filled.requests_enqueued = queue->requests_enqueued.load(std::memory_order_relaxed);
    filled.statuses_enqueued = queue->statuses_enqueued.load(std::memory_order_relaxed);
    filled.signals_enqueued = queue->signals_enqueued.load(std::memory_order_relaxed);
    filled.events_enqueued = queue->events_enqueued.load(std::memory_order_relaxed);
    std::memcpy(info, &filled, sizeof(filled));
    *out_size = sizeof(filled);
}

// void RetrieveErrorRecord(DSTORAGE_ERROR_RECORD*): the queue hands its record
// over and starts a new one, which is what the SDK's reader does.
void WINAPI QueueRetrieveErrorRecord(Object* self, ErrorRecord* out) {
    auto* queue = static_cast<Queue*>(self);
    if (!out) return;
    std::lock_guard<std::mutex> lock(queue->mu);
    *out = queue->record;
    queue->record = ErrorRecord{};
    // The error event and the record describe the same pending failure, so the
    // drain disarms the event too (a waiter already consumed the signal; this
    // covers a title that retrieved without waiting).
    if (queue->error_event) ResetEvent(queue->error_event);
}

// Close (slot 8): the queue accepts no more work, and every entry enqueued
// before the call is submitted and run to completion or failure before Close
// returns, which is what the public reference states. Release still frees the
// object afterwards.
void WINAPI QueueClose(Object* self) {
    auto* queue = static_cast<Queue*>(self);
    std::unique_lock<std::mutex> lock(queue->mu);
    if (queue->closed) return;
    queue->closed = true;
    SubmitLocked(queue);
    queue->idle.wait(lock, [queue] {
        return queue->pending.empty() && queue->submitted.empty() && !queue->running;
    });
}

// GetErrorEvent (slot 9): a handle to the event the queue signals when a request
// fails. The queue keeps its own handle to the event and hands the title a
// duplicate, so the title may CloseHandle what it was given and the queue's
// handle stays valid.
HANDLE WINAPI QueueGetErrorEvent(Object* self) {
    auto* queue = static_cast<Queue*>(self);
    std::lock_guard<std::mutex> lock(queue->mu);
    if (!EnsureErrorEventLocked(queue)) return nullptr;
    HANDLE copy = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), queue->error_event, GetCurrentProcess(), &copy, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        return nullptr;
    }
    return copy;
}

void* const kQueueVtbl[kMaxSlots] = {
    DS_SLOT(ObjectQueryInterface), DS_SLOT(ObjectAddRef), DS_SLOT(ObjectRelease),
    DS_SLOT(QueueEnqueueRequest),         // 3,  IDStorageQueueX::EnqueueRequest, confirmed
    DS_SLOT(QueueEnqueueStatus),          // 4,  IDStorageQueueX::EnqueueStatus, confirmed
    DS_SLOT(QueueEnqueueSignal),          // 5,  IDStorageQueueX::EnqueueSignal
    DS_SLOT(QueueSubmit),                 // 6,  IDStorageQueueX::Submit, confirmed
    DS_SLOT(QueueCancelRequestsWithTag),  // 7,  IDStorageQueueX::CancelRequestsWithTag
    DS_SLOT(QueueClose),                  // 8,  IDStorageQueueX::Close
    DS_SLOT(QueueGetErrorEvent),          // 9,  IDStorageQueueX::GetErrorEvent
    DS_SLOT(QueueRetrieveErrorRecord),    // 10, IDStorageQueueX::RetrieveErrorRecord
    DS_SLOT(QueueQuery),                  // 11, IDStorageQueueX::Query
    DS_SLOT(QueueEnqueueSetEvent),        // 12, IDStorageQueueX1::EnqueueSetEvent
    DS_SLOT(QueueQuery1),                 // 13, IDStorageQueueX2::Query1
    // 14 and up are past the documented queue tables.
    DS_SLOT((UnansweredSlot<kQueueInterface, 14>)), DS_SLOT((UnansweredSlot<kQueueInterface, 15>)),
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
    {
        FactoryState& state = TheFactoryState();
        std::lock_guard<std::mutex> lock(state.mu);
        const uint32_t bucket = PriorityBucketOf(queue->priority);
        ++state.open_queues;
        ++state.open_queues_by_priority[bucket];
        ++state.cumulative_queues_by_priority[bucket];
        if (state.open_queues_by_priority[bucket] > state.max_queues_by_priority[bucket]) {
            state.max_queues_by_priority[bucket] = state.open_queues_by_priority[bucket];
        }
    }
    DS_TRACE(8, "CreateQueue source=%llu capacity=%u name=%s -> %p", static_cast<unsigned long long>(desc->source_type),
             desc->capacity, desc->name ? desc->name : "", static_cast<void*>(queue));
    *out = static_cast<Object*>(queue);
    return kOk;
}

// IDStorageFactoryX methods beyond creation, then IDStorageFactoryX1::GetStats
// and the repeated queue creation of IDStorageFactoryX2.

// SetCpuAffinity (slot 6): the mask is kept so a read of the factory's state
// answers what the title set; the shim's worker threads are not bound to it.
int32_t WINAPI FactorySetCpuAffinity(Object* /*self*/, uint64_t affinity) {
    FactoryState& state = TheFactoryState();
    std::lock_guard<std::mutex> lock(state.mu);
    state.cpu_affinity = affinity;
    DS_TRACE(4, "SetCpuAffinity mask=0x%llx", static_cast<unsigned long long>(affinity));
    return kOk;
}

// SetDebugFlags (slot 7): flags for the debug layer's enqueue-time validations.
// The shim has no debug layer, so the word is kept and the void call answers.
void WINAPI FactorySetDebugFlags(Object* /*self*/, uint32_t flags) {
    FactoryState& state = TheFactoryState();
    std::lock_guard<std::mutex> lock(state.mu);
    state.debug_flags = flags;
    DS_TRACE(4, "SetDebugFlags flags=0x%x", flags);
}

// DSTORAGE_STAGING_BUFFER_SIZE's enumerated values: zero and 16 to 32 MiB in
// 4 MiB steps.
bool ValidStagingBufferSize(uint32_t size) {
    switch (size) {
        case 0u:
        case 16u << 20:
        case 20u << 20:
        case 24u << 20:
        case 28u << 20:
        case 32u << 20:
            return true;
        default:
            return false;
    }
}

// SetStagingBufferSize (slot 8): only the enumerated sizes are valid and, as the
// public reference states, only while no queue or file exists; the factory's
// live counts answer the second rule. The shim decodes into per-request buffers
// rather than a fixed staging allocation, so the accepted size is kept as state.
int32_t WINAPI FactorySetStagingBufferSize(Object* /*self*/, uint32_t size) {
    FactoryState& state = TheFactoryState();
    std::lock_guard<std::mutex> lock(state.mu);
    if (!ValidStagingBufferSize(size)) {
        DS_LOG("SetStagingBufferSize rejected: %u bytes is not a documented size", size);
        return kInvalidArg;
    }
    if (state.open_queues != 0 || state.open_files != 0) {
        DS_LOG("SetStagingBufferSize rejected: %u queue(s) and %u file(s) exist", state.open_queues,
               state.open_files);
        return kInvalidArg;
    }
    state.staging_buffer_bytes = size;
    return kOk;
}

// DSTORAGE_PRIORITY_STATS and DSTORAGE_STATS as the public reference lays them
// out: the four priority buckets low to realtime, then the factory-wide fields.
struct PriorityStats {
    uint32_t current_queue_count;
    uint32_t max_queue_count;
    uint32_t cumulative_queue_count;
    uint32_t total_status_count;
    uint32_t total_fence_count;
    uint32_t pending_request_count;
    uint32_t total_request_count;
    uint64_t total_request_source_byte_count;
    uint64_t total_request_destination_byte_count;
};
static_assert(sizeof(PriorityStats) == 48, "DSTORAGE_PRIORITY_STATS size");
static_assert(offsetof(PriorityStats, total_request_source_byte_count) == 32,
              "DSTORAGE_PRIORITY_STATS layout");

struct GuestStats {
    PriorityStats priority[4];
    uint8_t current_open_virtual_disk_count;
    uint8_t max_open_virtual_disk_count;
    uint32_t cumulative_open_virtual_disk_count;
    uint32_t pending_storage_request_count;
    uint32_t total_storage_request_count;
    uint32_t storage_retries;
    uint32_t storage_errors;
    uint32_t pending_decompression_request_count;
    uint32_t total_decompression_request_count;
    uint32_t decompression_errors;
    uint32_t staging_buffer_stall_count;
    uint32_t current_open_file_count;
    uint32_t max_open_file_count;
    uint32_t cumulative_open_file_count;
    uint32_t current_title_memory_usage_bytes;
    uint32_t max_title_memory_usage_bytes;
    uint32_t error_count;
};
static_assert(sizeof(GuestStats) == 256, "DSTORAGE_STATS size");
static_assert(offsetof(GuestStats, priority[1]) == 48 && offsetof(GuestStats, error_count) == 252,
              "DSTORAGE_STATS layout");

// GetStats (slot 9, IDStorageFactoryX1): the counters this shim keeps are the
// queues' own - entries enqueued and finished, bytes completed, entries still
// waiting - summed per priority bucket, plus the factory's open file count and
// the failures across all queues. Fields the shim does not measure (virtual
// disks, storage and decompression timing, memory footprint) stay zero.
void WINAPI FactoryGetStats(Object* /*self*/, GuestStats* out) {
    if (!out) return;
    *out = GuestStats{};
    {
        Arbiter& arbiter = TheArbiter();
        std::lock_guard<std::mutex> lock(arbiter.mu);
        for (Queue* queue : arbiter.queues) {
            if (!queue) continue;
            PriorityStats& stats = out->priority[PriorityBucketOf(queue->priority)];
            stats.current_queue_count += 1;
            stats.pending_request_count += queue->queued_depth.load();
            stats.total_status_count += queue->statuses_enqueued.load();
            stats.total_fence_count += queue->signals_enqueued.load();
            stats.total_request_count += queue->requests_enqueued.load();
            stats.total_request_source_byte_count += queue->bytes_completed.Value();
            out->error_count += queue->requests_failed.Value();
        }
    }
    FactoryState& state = TheFactoryState();
    std::lock_guard<std::mutex> lock(state.mu);
    for (uint32_t bucket = 0; bucket < 4; ++bucket) {
        out->priority[bucket].max_queue_count = state.max_queues_by_priority[bucket];
        out->priority[bucket].cumulative_queue_count = state.cumulative_queues_by_priority[bucket];
    }
    out->current_open_file_count = state.open_files;
    out->max_open_file_count = state.max_open_files;
    out->cumulative_open_file_count = state.cumulative_files;
}

int32_t WINAPI FactoryOpenFile(Object* /*self*/, const wchar_t* path, const void* /*riid*/, void** out) {
    if (!out) return kPointer;
    *out = nullptr;
    if (!path) return kInvalidArg;
    std::wstring translated = blackwall::hle::TranslatePath(path);
    const wchar_t* open_path = translated.empty() ? path : translated.c_str();
    const HANDLE handle = CreateFileW(open_path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                                      nullptr);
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
    LARGE_INTEGER fsize{};
    if (GetFileSizeEx(handle, &fsize)) {
        static std::atomic<int> size_logs{0};
        if (size_logs.fetch_add(1) < 8) {
            DS_LOG("OpenFile %ls -> handle=%p size=%lld", path, handle,
                   static_cast<long long>(fsize.QuadPart));
        }
    }
    auto* file = new (std::nothrow) File();
    if (!file) {
        CloseHandle(handle);
        return kOutOfMemory;
    }
    file->vtbl = kFileVtbl;
    file->destroy = &DestroyFile;
    file->handle = handle;
    {
        char utf8_path[260] = {};
        WideCharToMultiByte(CP_UTF8, 0, open_path, -1, utf8_path, sizeof(utf8_path) - 1, nullptr,
                            nullptr);
        file->path = utf8_path;
    }
    {
        FactoryState& state = TheFactoryState();
        std::lock_guard<std::mutex> lock(state.mu);
        ++state.open_files;
        ++state.cumulative_files;
        if (state.open_files > state.max_open_files) state.max_open_files = state.open_files;
    }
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

void* const kFactoryVtbl[kMaxSlots] = {
    DS_SLOT(ObjectQueryInterface), DS_SLOT(ObjectAddRef), DS_SLOT(ObjectRelease),
    DS_SLOT(FactoryCreateQueue),           // 3,  IDStorageFactoryX::CreateQueue, confirmed
    DS_SLOT(FactoryOpenFile),              // 4,  IDStorageFactoryX::OpenFile, confirmed
    DS_SLOT(FactoryCreateStatusArray),     // 5,  IDStorageFactoryX::CreateStatusArray, confirmed
    DS_SLOT(FactorySetCpuAffinity),        // 6,  IDStorageFactoryX::SetCpuAffinity
    DS_SLOT(FactorySetDebugFlags),         // 7,  IDStorageFactoryX::SetDebugFlags
    DS_SLOT(FactorySetStagingBufferSize),  // 8,  IDStorageFactoryX::SetStagingBufferSize
    DS_SLOT(FactoryGetStats),              // 9,  IDStorageFactoryX1::GetStats
    // The Xbox factory table repeats queue creation after its extra methods.
    // A title that uses that slot passes the same description (source type at
    // 0, capacity at 8, priority at 0xa, name at 0x10), the same interface id
    // and the same out pointer, so both slots answer with the same handler; a
    // title that gets nothing back there enqueues on a null queue later.
    DS_SLOT(FactoryCreateQueue),  // 10, IDStorageFactoryX2::CreateQueue1
    // 11 and up are past IDStorageFactoryX2's documented table.
    DS_SLOT((UnansweredSlot<kFactoryInterface, 11>)), DS_SLOT((UnansweredSlot<kFactoryInterface, 12>)),
    DS_SLOT((UnansweredSlot<kFactoryInterface, 13>)), DS_SLOT((UnansweredSlot<kFactoryInterface, 14>)),
    DS_SLOT((UnansweredSlot<kFactoryInterface, 15>)),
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

// The name of a vtable slot in the public dstorage_xs.h declaration order, or
// nullptr past the interface's documented table. `interface_id` is the index
// kInterfaceNames lists the interfaces in: 0 IDStorageFactoryX, 1
// IDStorageQueueX, 2 IDStorageFileX, 3 IDStorageStatusArrayX.
extern "C" __declspec(dllexport) const char* WINAPI BlackwallDStorageGuestSlotName(
    uint32_t interface_id, uint32_t slot) {
    return SlotNameOf(interface_id, slot);
}

// How many calls have landed on a slot with no handler: a documented method
// this shim does not answer or a slot past the interface's documented table.
// Both answer E_NOTIMPL and are logged.
extern "C" __declspec(dllexport) uint32_t WINAPI BlackwallDStorageGuestUnansweredSlotCalls(
    uint32_t interface_id, uint32_t slot) {
    if (interface_id >= kInterfaceCount || slot >= kMaxSlots) return 0;
    return g_unanswered_calls[interface_id][slot].load();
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
