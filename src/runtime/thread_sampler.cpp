// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/thread_sampler.h"

#include <cstdlib>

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

// One safe read of a guest global for the sample header. An unreadable slot
// prints through the `ok` flag instead of ending the sample.
unsigned long long ReadGuest(unsigned rva, unsigned bytes, bool* ok) {
    const void* address = reinterpret_cast<const void*>(kGuestBase + rva);
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
        if (ok) *ok = false;
        return 0;
    }
    __try {
        if (ok) *ok = true;
        if (bytes == 1) {
            return *static_cast<volatile const unsigned char*>(address);
        }
        return *static_cast<volatile const unsigned long long*>(address);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (ok) *ok = false;
        return 0;
    }
}

// The boot watchdog's own globals, read for the header line so every sample
// says where the countdown stands without a second tool.
size_t AppendHeader(char* out, size_t cap, unsigned long long sample_ms) {
    bool ok = false;
    const unsigned long long pause = ReadGuest(0x71B6330, 1, &ok);
    const bool pause_ok = ok;
    const unsigned long long republish = ReadGuest(0x71B6331, 1, &ok);
    const unsigned long long scan = ReadGuest(0x71B6334, 8, &ok);
    const unsigned long long pub = ReadGuest(0x71B6338, 8, &ok);
    const unsigned long long stop = ReadGuest(0x71B6340, 8, &ok);
    const unsigned long long handler = ReadGuest(0x71B6348, 8, &ok);
    // The byte the worker-loop entry 0x1C82B20 sets to 1 (any entry into the
    // runtime worker loop), and the byte the pool gate 0x9DAAC0 reads.
    const unsigned long long worker_flag = ReadGuest(0xAB731E0, 1, &ok);
    const unsigned long long worker_gate = ReadGuest(0xAB731E4, 1, &ok);
    char line[512];
    const int len = std::snprintf(
        line, sizeof(line),
        "[Blackwall][tsample] t=%llu ms pause=%llu%s repub=%llu scan=%llu pub=%llx "
        "stop=%llx handler=%llx worker_flag=%llu worker_gate=%llu\n",
        static_cast<unsigned long long>(sample_ms), pause, pause_ok ? "" : "?",
        republish, scan, pub, stop, handler, worker_flag, worker_gate);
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
    SetEvent(g_stop_event);
    WaitForSingleObject(g_thread, 10000);
    CloseHandle(g_thread);
    g_thread = nullptr;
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
