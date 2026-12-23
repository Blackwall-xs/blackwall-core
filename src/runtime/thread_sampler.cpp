// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/runtime/thread_sampler.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "blackwall/runtime/crash_report.h"
#include "blackwall/runtime/thread_dump.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstring>

namespace blackwall::runtime {

namespace {

constexpr uint32_t kThreadAccess =
    /*THREAD_SUSPEND_RESUME*/ 0x0002u | /*THREAD_GET_CONTEXT*/ 0x0008u |
    /*THREAD_QUERY_INFORMATION*/ 0x0040u;

constexpr unsigned kFramesPerThread = 8;

unsigned EnvIntervalMs() {
    const char* text = std::getenv("BLACKWALL_THREAD_SAMPLE_MS");
    if (!text || text[0] == '\0') return 0;
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || value <= 0) return 0;
    return static_cast<unsigned>(value);
}

// The guest-image range, so a frame the guest owns prints as g+0xRVA and a
// frame anywhere else prints raw.
bool InGuest(uintptr_t address) {
    return address >= kGuestBase && address < kGuestLimit;
}

void AppendRva(char* out, size_t cap, size_t& used, uintptr_t address) {
    char piece[32];
    int len;
    if (InGuest(address)) {
        len = std::snprintf(piece, sizeof(piece), "g+0x%llx",
                            static_cast<unsigned long long>(address - kGuestBase));
    } else {
        len = std::snprintf(piece, sizeof(piece), "%llx",
                            static_cast<unsigned long long>(address));
    }
    if (len <= 0) return;
    const size_t want = static_cast<size_t>(len);
    if (used + want + 1 > cap) return;
    std::memcpy(out + used, piece, want);
    used += want;
    out[used] = '\0';
}

// The sample's opening line: the capture timestamp, so a sample log reads in
// order and each block of thread lines is marked.
size_t AppendHeader(char* out, size_t cap, unsigned long long sample_ms) {
    char line[64];
    const int len = std::snprintf(line, sizeof(line), "[Blackwall][tsample] t=%llu ms\n",
                                  static_cast<unsigned long long>(sample_ms));
    if (len <= 0 || static_cast<size_t>(len) >= cap) return 0;
    std::memcpy(out, line, static_cast<size_t>(len));
    return static_cast<size_t>(len);
}

// One thread's line, captured under one suspension: the innermost rip, the
// integer registers (a wait's handle is in rcx), the thread's creation time,
// and the return addresses of the frames below, which name the spawn site or
// loop body the thread sits in.
size_t AppendThread(char* out, size_t cap, size_t used, uint32_t thread_id) {
    HANDLE thread = OpenThread(kThreadAccess, FALSE, thread_id);
    if (!thread) return used;
    if (thread_id == GetCurrentThreadId()) {
        // The own thread cannot be suspended; its capture keeps only the walk.
        StackFrameRecord frames[kFramesPerThread];
        const unsigned count = CaptureOwnStack(frames, kFramesPerThread);
        CloseHandle(thread);
        if (count == 0) return used;
        char line[256];
        int len = std::snprintf(line, sizeof(line),
                                "[Blackwall][tsample] thread %u rip=", thread_id);
        if (len <= 0) return used;
        size_t line_used = static_cast<size_t>(len);
        AppendRva(line, sizeof(line), line_used,
                  static_cast<uintptr_t>(frames[0].rip));
        if (line_used + 1 < sizeof(line)) line[line_used++] = '\n';
        line[line_used] = '\0';
        if (used + line_used + 1 > cap) return used;
        std::memcpy(out + used, line, line_used);
        return used + line_used;
    }
    if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
        CloseHandle(thread);
        return used;
    }
    alignas(16) CONTEXT context;
    std::memset(&context, 0, sizeof(context));
    context.ContextFlags = CONTEXT_FULL;
    StackFrameRecord frames[kFramesPerThread];
    unsigned count = 0;
    bool truncated = false;
    if (GetThreadContext(thread, &context)) {
        count = CaptureContextStack(&context, frames, kFramesPerThread, &truncated);
    }
    ULONGLONG creation_100ns = 0, exit_100ns = 0, kernel_100ns = 0, user_100ns = 0;
    GetThreadTimes(thread, reinterpret_cast<FILETIME*>(&creation_100ns),
                   reinterpret_cast<FILETIME*>(&exit_100ns),
                   reinterpret_cast<FILETIME*>(&kernel_100ns),
                   reinterpret_cast<FILETIME*>(&user_100ns));
    ResumeThread(thread);
    CloseHandle(thread);

    if (count == 0) return used;
    char line[768];
    int len = std::snprintf(line, sizeof(line),
                            "[Blackwall][tsample] thread %u rip=", thread_id);
    if (len <= 0) return used;
    size_t line_used = static_cast<size_t>(len);
    AppendRva(line, sizeof(line), line_used, static_cast<uintptr_t>(frames[0].rip));
    const int reg_len = std::snprintf(
        line + line_used, sizeof(line) - line_used,
        " rcx=%llx rdx=%llx created=%llx%s\n",
        static_cast<unsigned long long>(context.Rcx),
        static_cast<unsigned long long>(context.Rdx),
        static_cast<unsigned long long>(creation_100ns),
        truncated ? " trunc" : "");
    if (reg_len <= 0) return used;
    const size_t reg_want = static_cast<size_t>(reg_len);
    if (line_used + reg_want >= sizeof(line)) return used;
    line_used += reg_want;
    if (used + line_used + 1 > cap) return used;
    std::memcpy(out + used, line, line_used);
    used += line_used;

    for (unsigned i = 1; i < count; ++i) {
        char frame_line[96];
        size_t frame_used = 0;
        const int idx_len = std::snprintf(frame_line, sizeof(frame_line), "    f%u=",
                                          static_cast<unsigned>(i));
        if (idx_len <= 0) continue;
        frame_used = static_cast<size_t>(idx_len);
        AppendRva(frame_line, sizeof(frame_line), frame_used,
                  static_cast<uintptr_t>(frames[i].rip));
        if (frame_used + 1 < sizeof(frame_line)) {
            frame_line[frame_used++] = '\n';
            frame_line[frame_used] = '\0';
        }
        if (used + frame_used + 1 > cap) break;
        std::memcpy(out + used, frame_line, frame_used);
        used += frame_used;
    }
    return used;
}

}  // namespace

size_t FormatThreadSample(char* out, size_t cap, unsigned* thread_count) {
    if (!out || cap == 0) return 0;
    if (thread_count) *thread_count = 0;
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    const unsigned long long sample_ms =
        static_cast<unsigned long long>(now.QuadPart * 1000ULL / freq.QuadPart);

    size_t used = AppendHeader(out, cap, sample_ms);
    uint32_t ids[128];
    const unsigned found = ListThreadIds(ids, 128);
    for (unsigned i = 0; i < found && i < 128; ++i) {
        used = AppendThread(out, cap, used, ids[i]);
    }
    if (thread_count) *thread_count = found;
    if (used >= cap) used = cap - 1;
    out[used] = '\0';
    return used;
}

namespace {

HANDLE g_stop_event = nullptr;
HANDLE g_thread = nullptr;
volatile LONG g_running = 0;

DWORD WINAPI SamplerThread(void* /*parameter*/) {
    const unsigned interval = ThreadSampleIntervalMs();
    char* buffer = static_cast<char*>(
        VirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    for (;;) {
        const DWORD waited = WaitForSingleObject(g_stop_event, interval);
        if (waited == WAIT_OBJECT_0) break;
        if (!buffer) continue;
        unsigned count = 0;
        const size_t bytes = FormatThreadSample(buffer, 65536, &count);
        WriteRawHandle(RawStderrHandle(), buffer, bytes);
    }
    if (buffer) VirtualFree(buffer, 0, MEM_RELEASE);
    return 0;
}

}  // namespace

unsigned ThreadSampleIntervalMs() {
    static unsigned cached = 0;
    static bool resolved = false;
    if (!resolved) {
        cached = EnvIntervalMs();
        resolved = true;
    }
    return cached;
}

bool StartThreadSampler() {
    if (ThreadSampleIntervalMs() == 0) return false;
    if (InterlockedCompareExchange(&g_running, 1, 0) != 0) return true;
    if (!g_stop_event) {
        g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!g_stop_event) {
            InterlockedExchange(&g_running, 0);
            return false;
        }
    }
    ResetEvent(g_stop_event);
    g_thread = CreateThread(nullptr, 0, &SamplerThread, nullptr, 0, nullptr);
    if (!g_thread) {
        InterlockedExchange(&g_running, 0);
        return false;
    }
    return true;
}

void StopThreadSampler() {
    if (!g_thread) return;
    if (g_stop_event) {
        SetEvent(g_stop_event);
    }
    // Issue #1066: close the thread handle and the stop event only once the
    // thread has actually exited, so a timed-out stop never closes a handle
    // whose thread is still running and a later stop can still join it.
    if (WaitForSingleObject(g_thread, 10000) != WAIT_OBJECT_0) {
        return;
    }
    CloseHandle(g_thread);
    g_thread = nullptr;
    if (g_stop_event) {
        CloseHandle(g_stop_event);
        g_stop_event = nullptr;
    }
    InterlockedExchange(&g_running, 0);
}

bool ThreadSamplerRunning() { return g_running != 0; }

}  // namespace blackwall::runtime

#else  // !_WIN32

namespace blackwall::runtime {

unsigned ThreadSampleIntervalMs() { return 0; }
bool StartThreadSampler() { return false; }
void StopThreadSampler() {}
bool ThreadSamplerRunning() { return false; }
size_t FormatThreadSample(char* out, size_t cap, unsigned* thread_count) {
    if (out && cap) out[0] = 0;
    if (thread_count) *thread_count = 0;
    return 0;
}

}  // namespace blackwall::runtime

#endif  // _WIN32

// ---------------------------------------------------------------------------
// Issue #1010: the shared-memory wait-holder attribution probe
// ---------------------------------------------------------------------------

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace blackwall::runtime {

namespace {

// The shared region opens with this header, padded to 64 bytes so the edge
// rows behind it stay 8-byte aligned in both mappings.
constexpr uint32_t kWaitRingMagic = 0x52575742u;  // 'BWWR' little endian
constexpr uint32_t kWaitRingVersion = 1;
constexpr size_t kWaitRingHeaderBytes = 64;
constexpr uint32_t kMinWaitRingSlots = 2;
constexpr uint32_t kMaxWaitRingSlots = 4096;
constexpr size_t kMaxAttributedWaiters = 128;

template <typename T>
std::atomic_ref<T> Ref(T& value) {
    return std::atomic_ref<T>(value);
}

}  // namespace

// The region header. Plain integers, because the same bytes are read by a
// second process: every access goes through std::atomic_ref.
struct WaitHolderRing::Header {
    uint32_t magic;
    uint32_t version;
    uint32_t slots;
    uint32_t reserved;
    uint64_t head;     // total edges published
    uint64_t rotated;  // edges that rotated out of the ring
    uint64_t reserved2[4];
};
static_assert(sizeof(WaitHolderRing::Header) == kWaitRingHeaderBytes,
              "the shared region header must stay 64 bytes");

WaitHolderRing::~WaitHolderRing() { Close(); }

bool WaitHolderRing::Open(const std::string& shared_name, uint32_t slots) {
    Close();
    if (shared_name.empty() || shared_name.size() > 200) return false;
    if (slots < kMinWaitRingSlots || slots > kMaxWaitRingSlots) return false;
    const size_t bytes =
        kWaitRingHeaderBytes + static_cast<size_t>(slots) * sizeof(WaitEdge);
#if defined(_WIN32)
    const std::string full_name = "Local\\" + shared_name;
    HANDLE mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(bytes), full_name.c_str());
    if (!mapping) return false;
    const bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
    if (!view) {
        CloseHandle(mapping);
        return false;
    }
    Header* header = static_cast<Header*>(view);
    WaitEdge* edges = reinterpret_cast<WaitEdge*>(
        static_cast<unsigned char*>(view) + kWaitRingHeaderBytes);
    if (existed) {
        if (header->magic != kWaitRingMagic || header->version != kWaitRingVersion ||
            header->slots != slots) {
            UnmapViewOfFile(view);
            CloseHandle(mapping);
            return false;
        }
    } else {
        header->magic = kWaitRingMagic;
        header->version = kWaitRingVersion;
        header->slots = slots;
        header->reserved = 0;
        header->head = 0;
        header->rotated = 0;
        for (uint64_t& word : header->reserved2) word = 0;
        std::memset(edges, 0, static_cast<size_t>(slots) * sizeof(WaitEdge));
    }
    mapping_ = mapping;
    region_ = view;
    header_ = header;
    edges_ = edges;
#else
    std::string full_name = shared_name;
    if (full_name.front() != '/') full_name.insert(full_name.begin(), '/');
    const int fd = shm_open(full_name.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0) return false;
    struct stat info;
    const bool existed = fstat(fd, &info) == 0 && info.st_size >= static_cast<off_t>(bytes);
    if (!existed && ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
        close(fd);
        return false;
    }
    void* view = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (view == MAP_FAILED) return false;
    Header* header = static_cast<Header*>(view);
    WaitEdge* edges = reinterpret_cast<WaitEdge*>(
        static_cast<unsigned char*>(view) + kWaitRingHeaderBytes);
    if (existed) {
        if (header->magic != kWaitRingMagic || header->version != kWaitRingVersion ||
            header->slots != slots) {
            munmap(view, bytes);
            return false;
        }
    } else {
        header->magic = kWaitRingMagic;
        header->version = kWaitRingVersion;
        header->slots = slots;
        header->reserved = 0;
        header->head = 0;
        header->rotated = 0;
        for (uint64_t& word : header->reserved2) word = 0;
        std::memset(edges, 0, static_cast<size_t>(slots) * sizeof(WaitEdge));
    }
    region_ = view;
    header_ = header;
    edges_ = edges;
#endif
    region_bytes_ = bytes;
    name_ = shared_name;
    return true;
}

void WaitHolderRing::Close() {
#if defined(_WIN32)
    if (region_) UnmapViewOfFile(region_);
    if (mapping_) CloseHandle(static_cast<HANDLE>(mapping_));
    mapping_ = nullptr;
#else
    if (region_) munmap(region_, region_bytes_);
#endif
    region_ = nullptr;
    header_ = nullptr;
    edges_ = nullptr;
    region_bytes_ = 0;
    name_.clear();
}

uint32_t WaitHolderRing::slots() const {
    return region_ && header_ ? header_->slots : 0;
}

void WaitHolderRing::Record(WaitEdgeKind kind, uint32_t waiter_tid, uint64_t lock_id,
                            uint32_t holder_tid, uint64_t holder_rva, uint64_t waiter_rva,
                            uint64_t waited_us) {
    if (!region_ || !header_ || !edges_) return;
    const uint32_t capacity = header_->slots;
    auto head = Ref(header_->head);
    auto rotated = Ref(header_->rotated);
    const uint64_t sequence = head.load(std::memory_order_relaxed) + 1;
    WaitEdge edge;
    edge.sequence = sequence;
    edge.waiter_tid = waiter_tid;
    edge.holder_tid = holder_tid;
    edge.kind = static_cast<uint32_t>(kind);
    edge.held = holder_tid != 0 ? 1u : 0u;
    edge.lock_id = lock_id;
    edge.waiter_rva = waiter_rva;
    edge.holder_rva = holder_tid != 0 ? holder_rva : 0;
    edge.waited_us = waited_us;
    edges_[static_cast<size_t>((sequence - 1) % capacity)] = edge;
    head.store(sequence, std::memory_order_release);
    if (sequence > capacity) rotated.store(sequence - capacity, std::memory_order_relaxed);
}

size_t WaitHolderRing::Snapshot(WaitEdge* out, size_t cap) const {
    if (!out || cap == 0 || !header_ || !edges_) return 0;
    auto head = Ref(header_->head);
    const uint64_t published = head.load(std::memory_order_acquire);
    const uint32_t capacity = header_->slots;
    const uint64_t available = published < capacity ? published : capacity;
    size_t count = static_cast<size_t>(available);
    if (count > cap) count = cap;
    const uint64_t first = published - count;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t sequence = first + static_cast<uint64_t>(i) + 1;
        out[i] = edges_[static_cast<size_t>((sequence - 1) % capacity)];
    }
    return count;
}

bool WaitHolderRing::Attribute(uint32_t waiter_tid, WaitHolderAttribution* out) const {
    if (waiter_tid == 0 || !header_ || !edges_) return false;
    auto head = Ref(header_->head);
    const uint64_t published = head.load(std::memory_order_acquire);
    const uint32_t capacity = header_->slots;
    const uint64_t limit = published < capacity ? published : capacity;
    for (uint64_t back = 0; back < limit; ++back) {
        const uint64_t sequence = published - back;
        const WaitEdge& edge = edges_[static_cast<size_t>((sequence - 1) % capacity)];
        if (edge.sequence != sequence) continue;
        if (edge.waiter_tid != waiter_tid || edge.held == 0) continue;
        if (out != nullptr) {
            out->sequence = edge.sequence;
            out->waiter_tid = edge.waiter_tid;
            out->holder_tid = edge.holder_tid;
            out->kind = static_cast<WaitEdgeKind>(edge.kind);
            out->lock_id = edge.lock_id;
            out->waiter_rva = edge.waiter_rva;
            out->holder_rva = edge.holder_rva;
            out->waited_us = edge.waited_us;
        }
        return true;
    }
    return false;
}

size_t WaitHolderRing::WaitersOf(uint32_t holder_tid, WaitHolderAttribution* out,
                                 size_t cap) const {
    if (holder_tid == 0 || out == nullptr || cap == 0 || !header_ || !edges_) return 0;
    auto head = Ref(header_->head);
    const uint64_t published = head.load(std::memory_order_acquire);
    const uint32_t capacity = header_->slots;
    const uint64_t limit = published < capacity ? published : capacity;
    uint32_t seen[kMaxAttributedWaiters] = {};
    size_t seen_count = 0;
    size_t written = 0;
    for (uint64_t back = 0; back < limit && written < cap; ++back) {
        const uint64_t sequence = published - back;
        const WaitEdge& edge = edges_[static_cast<size_t>((sequence - 1) % capacity)];
        if (edge.sequence != sequence) continue;
        if (edge.waiter_tid == 0 || edge.held == 0) continue;
        bool already = false;
        for (size_t i = 0; i < seen_count; ++i) {
            if (seen[i] == edge.waiter_tid) {
                already = true;
                break;
            }
        }
        if (already) continue;
        if (seen_count < kMaxAttributedWaiters) seen[seen_count++] = edge.waiter_tid;
        if (edge.holder_tid != holder_tid) continue;
        WaitHolderAttribution& row = out[written++];
        row.sequence = edge.sequence;
        row.waiter_tid = edge.waiter_tid;
        row.holder_tid = edge.holder_tid;
        row.kind = static_cast<WaitEdgeKind>(edge.kind);
        row.lock_id = edge.lock_id;
        row.waiter_rva = edge.waiter_rva;
        row.holder_rva = edge.holder_rva;
        row.waited_us = edge.waited_us;
    }
    return written;
}

uint64_t WaitHolderRing::Recorded() const {
    if (!header_) return 0;
    return Ref(header_->head).load(std::memory_order_acquire);
}

uint64_t WaitHolderRing::Dropped() const {
    if (!header_) return 0;
    return Ref(header_->rotated).load(std::memory_order_relaxed);
}

const char* WaitEdgeKindName(WaitEdgeKind kind) {
    switch (kind) {
        case WaitEdgeKind::kMutex: return "mutex";
        case WaitEdgeKind::kCondvar: return "condvar";
        case WaitEdgeKind::kFence: return "fence";
        case WaitEdgeKind::kLimiter: return "limiter";
        case WaitEdgeKind::kIo: return "io";
    }
    return "unknown";
}

bool ParseWaitEdgeKind(const std::string& name, WaitEdgeKind* out) {
    for (uint32_t i = 0; i < kWaitEdgeKindCount; ++i) {
        const WaitEdgeKind kind = static_cast<WaitEdgeKind>(i);
        if (name == WaitEdgeKindName(kind)) {
            if (out != nullptr) *out = kind;
            return true;
        }
    }
    return false;
}

uint32_t WaitHolderProcessId() {
#if defined(_WIN32)
    return static_cast<uint32_t>(GetCurrentProcessId());
#else
    return static_cast<uint32_t>(getpid());
#endif
}

namespace {

// One atomic flag gates the hot path: with the probe off every record call is
// a relaxed load and a return, and no shared region is ever mapped.
std::atomic<bool> g_wait_probe_armed{false};
std::atomic<bool> g_wait_probe_resolved{false};
std::mutex g_wait_ring_mutex;

bool ReadWaitProbeSwitch() {
    const char* text = std::getenv("BLACKWALL_WAIT_HOLDER_PROBE");
    return text != nullptr && std::strcmp(text, "1") == 0;
}

}  // namespace

bool WaitHolderProbeEnabled() {
    if (!g_wait_probe_resolved.load(std::memory_order_acquire)) {
        g_wait_probe_armed.store(ReadWaitProbeSwitch(), std::memory_order_relaxed);
        g_wait_probe_resolved.store(true, std::memory_order_release);
    }
    return g_wait_probe_armed.load(std::memory_order_relaxed);
}

void SetWaitHolderProbeArmed(bool armed) {
    g_wait_probe_armed.store(armed, std::memory_order_relaxed);
    g_wait_probe_resolved.store(true, std::memory_order_release);
}

WaitHolderRing& SharedWaitHolderRing() {
    static WaitHolderRing ring;
    if (ring.valid()) return ring;
    if (!g_wait_probe_armed.load(std::memory_order_relaxed)) return ring;
    std::lock_guard<std::mutex> lock(g_wait_ring_mutex);
    if (!ring.valid()) {
        char name[96];
        std::snprintf(name, sizeof(name), "blackwall-wait-holder-%u",
                      static_cast<unsigned>(WaitHolderProcessId()));
        ring.Open(name, kDefaultWaitHolderRingSlots);
    }
    return ring;
}

void RecordWaitEdge(WaitEdgeKind kind, uint32_t waiter_tid, uint64_t lock_id,
                    uint32_t holder_tid, uint64_t holder_rva, uint64_t waiter_rva,
                    uint64_t waited_us) {
    if (!g_wait_probe_armed.load(std::memory_order_relaxed)) return;
    SharedWaitHolderRing().Record(kind, waiter_tid, lock_id, holder_tid, holder_rva,
                                  waiter_rva, waited_us);
}

}  // namespace blackwall::runtime
