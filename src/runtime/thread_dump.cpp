// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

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

// ntdll!NtGetNextThread is not in any import library this build links, so it
// is resolved once and cached. Enumeration needs no snapshot and takes no
// lock, which is the point of the whole module.
using NtGetNextThreadFn = LONG(__stdcall*)(void* process, void* thread,
                                           uint32_t desired_access,
                                           uint32_t handle_attributes,
                                           uint32_t flags, void** new_thread);

constexpr uint32_t kThreadAccess =
    /*THREAD_SUSPEND_RESUME*/ 0x0002u | /*THREAD_GET_CONTEXT*/ 0x0008u |
    /*THREAD_QUERY_INFORMATION*/ 0x0040u;

NtGetNextThreadFn NtGetNextThreadFnOrNull() {
    static NtGetNextThreadFn fn = nullptr;
    static bool resolved = false;
    if (!resolved) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) {
            fn = reinterpret_cast<NtGetNextThreadFn>(
                GetProcAddress(ntdll, "NtGetNextThread"));
        }
        resolved = true;
    }
    return fn;
}

// The per-thread values the walk needs are kept on the caller's side, so the
// walk itself touches nothing global.
struct WalkState {
    StackFrameRecord* frames;
    unsigned max_frames;
    unsigned count;
    bool truncated;
};

// One step of the walk: unwind the frame the CONTEXT names and, when it
// worked, record the frame and move the CONTEXT up.
bool AddressReadable(uint64_t address, size_t bytes) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi,
                     sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) return false;
    const uint32_t read_flags = PAGE_READONLY | PAGE_READWRITE |
                                PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & read_flags) == 0) return false;
    const uint64_t region_end =
        reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
    return address + bytes <= region_end;
}

bool UnwindOneStep(CONTEXT* context, WalkState* walk) {
    uint64_t image_base = 0;
    RUNTIME_FUNCTION* entry =
        RtlLookupFunctionEntry(context->Rip, &image_base, nullptr);
    CONTEXT save = *context;
    if (!entry) {
        // Leaf frame in a module without unwind metadata: RIP is the return
        // address, RSP already points at the next one. The read is bounded,
        // because a corrupted stack must stop the walk, not kill the dump.
        if (!AddressReadable(context->Rsp, 8)) return false;
        context->Rip = *(reinterpret_cast<uint64_t*>(context->Rsp));
        context->Rsp += 8;
        if (context->Rip == 0) {
            context->Rip = 0;
            return false;
        }
    } else {
        void* handler_data = nullptr;
        ULONG64 establisher_frame = 0;
        RtlVirtualUnwind(/*UNW_FLAG_NHANDLER*/ 0, image_base, context->Rip, entry,
                         context, &handler_data, &establisher_frame, nullptr);
    }
    if (walk->count < walk->max_frames) {
        StackFrameRecord& record = walk->frames[walk->count++];
        record.rip = save.Rip;
        record.return_address = context->Rip;
        record.frame_pointer = save.Rsp;
        return context->Rip != 0;
    }
    walk->truncated = true;
    return false;
}

}  // namespace

unsigned CaptureContextStack(const void* context_void, StackFrameRecord* frames,
                             unsigned max_frames, bool* truncated) {
    if (truncated) *truncated = false;
    if (!context_void || !frames || max_frames == 0) return 0;
    WalkState walk{frames, max_frames, 0, false};
    alignas(16) CONTEXT context;
    std::memcpy(&context, context_void, sizeof(context));
    context.ContextFlags = CONTEXT_FULL;
    // The walk records the frame before moving up, so the first entry is the
    // capture point itself.
    unsigned guard = 0;
    while (guard++ < max_frames + 1) {
        if (!UnwindOneStep(&context, &walk)) break;
    }
    if (truncated) *truncated = walk.truncated;
    return walk.count;
}

unsigned CaptureOwnStack(StackFrameRecord* frames, unsigned max_frames) {
#if defined(_M_X64)
    alignas(16) CONTEXT context;
    RtlCaptureContext(&context);
    return CaptureContextStack(&context, frames, max_frames, nullptr);
#else
    (void)frames;
    (void)max_frames;
    return 0;
#endif
}

bool CaptureThreadStack(uint32_t thread_id, StackFrameRecord* frames,
                        unsigned max_frames, unsigned* count, bool* truncated) {
    if (count) *count = 0;
    if (truncated) *truncated = false;
#if !defined(_M_X64)
    (void)thread_id;
    (void)frames;
    (void)max_frames;
    return false;
#else
    // The calling thread cannot suspend itself: SuspendThread on the own id
    // parks this thread until someone else resumes it, which is a hang the
    // dump was meant to diagnose, not cause. The own stack needs no
    // suspension anyway.
    if (thread_id == GetCurrentThreadId()) {
        const unsigned walked = CaptureOwnStack(frames, max_frames);
        if (count) *count = walked;
        if (truncated) *truncated = false;
        return walked > 0;
    }
    HANDLE thread = OpenThread(kThreadAccess, FALSE, thread_id);
    if (!thread) return false;
    bool ok = false;
    if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
        alignas(16) CONTEXT context;
        std::memset(&context, 0, sizeof(context));
        context.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(thread, &context)) {
            const unsigned walked =
                CaptureContextStack(&context, frames, max_frames, truncated);
            if (count) *count = walked;
            ok = walked > 0;
        }
        ResumeThread(thread);
    }
    CloseHandle(thread);
    return ok;
#endif
}

unsigned ListThreadIds(uint32_t* ids, unsigned max_ids) {
    const NtGetNextThreadFn next = NtGetNextThreadFnOrNull();
    if (!next) return 0;
    unsigned found = 0;
    void* thread = nullptr;
    void* process = GetCurrentProcess();
    while (true) {
        void* previous = thread;
        const LONG status =
            next(process, previous, kThreadAccess, 0, 0, &thread);
        if (previous) CloseHandle(previous);
        if (status != 0) break;  // no more threads, or the call is refused
        if (ids && found < max_ids) {
            // GetCurrentThreadId cannot run here: the id comes from the handle.
            ids[found] = GetThreadId(static_cast<HANDLE>(thread));
        }
        ++found;
        if (ids && found >= max_ids) {
            CloseHandle(thread);
            break;
        }
    }
    return found;
}

size_t FormatStackText(uint32_t thread_id, const StackFrameRecord* frames,
                       unsigned count, bool truncated, char* out, size_t cap) {
    return FormatThreadStackText(thread_id, frames, count, truncated, out, cap);
}

size_t FormatThreadStackText(uint32_t thread_id, const StackFrameRecord* frames,
                             unsigned count, bool truncated, char* out, size_t cap) {
    if (!out || cap == 0) return 0;
    size_t used = 0;
    auto append = [&](const char* text, size_t len) {
        if (used + len > cap - 1) len = cap - 1 - used;
        std::memcpy(out + used, text, len);
        used += len;
    };
    auto append_u64_hex = [&](uint64_t value) {
        char text[20];
        text[0] = '0';
        text[1] = 'x';
        static const char kDigits[] = "0123456789abcdef";
        size_t at = 2;
        bool any = false;
        for (int shift = 60; shift >= 0; shift -= 4) {
            const unsigned nibble =
                static_cast<unsigned>((value >> shift) & 0xFu);
            if (nibble != 0 || any || shift == 0) {
                text[at++] = kDigits[nibble];
                any = true;
            }
        }
        append(text, at);
    };
    char header[48];
    const int header_len =
        std::snprintf(header, sizeof(header), "thread %u (%u frames%s):\n",
                      static_cast<unsigned>(thread_id), count,
                      truncated ? ", truncated" : "");
    if (header_len > 0) append(header, static_cast<size_t>(header_len));
    for (unsigned i = 0; i < count; ++i) {
        append("  #", 3);
        char number[12];
        const int number_len =
            std::snprintf(number, sizeof(number), "%u ", i);
        if (number_len > 0) append(number, static_cast<size_t>(number_len));
        append_u64_hex(frames[i].rip);
        append("\n", 1);
        if (used >= cap - 1) break;
    }
    out[used] = 0;
    return used;
}

void WriteRawHandle(void* handle_void, const char* text, size_t len) {
    if (!handle_void || !text || len == 0) return;
    HANDLE handle = static_cast<HANDLE>(handle_void);
    DWORD written = 0;
    // One call; a partial write is not retried, because a dump that stops
    // short is still more useful than a dump path that can block forever.
    WriteFile(handle, text, static_cast<DWORD>(len), &written, nullptr);
}

void* RawStderrHandle() {
    return GetStdHandle(STD_ERROR_HANDLE);
}

size_t DumpAllThreadsText(bool include_self, char* out, size_t cap,
                          unsigned* thread_count) {
    if (thread_count) *thread_count = 0;
    if (!out || cap == 0) return 0;
    const uint32_t self = GetCurrentThreadId();
    uint32_t ids[256];
    const unsigned found = ListThreadIds(ids, 256);
    size_t used = 0;
    unsigned walked = 0;
    for (unsigned i = 0; i < found && i < 256; ++i) {
        if (!include_self && ids[i] == self) continue;
        StackFrameRecord frames[kMaxStackFrames];
        unsigned count = 0;
        bool truncated = false;
        if (!CaptureThreadStack(ids[i], frames, kMaxStackFrames, &count,
                                &truncated)) {
            continue;
        }
        char buffer[2048];
        const size_t bytes = FormatThreadStackText(ids[i], frames, count,
                                                   truncated, buffer,
                                                   sizeof(buffer));
        if (used + bytes > cap - 1) break;
        std::memcpy(out + used, buffer, bytes);
        used += bytes;
        ++walked;
    }
    out[used] = 0;
    if (thread_count) *thread_count = walked;
    return used;
}

void DumpAllThreadsToStderr() {
    char buffer[16384];
    unsigned thread_count = 0;
    const size_t bytes = DumpAllThreadsText(/*include_self*/ true, buffer,
                                            sizeof(buffer), &thread_count);
    if (bytes == 0) return;
    WriteRawHandle(RawStderrHandle(), buffer, bytes);
}

}  // namespace blackwall::runtime

#else  // !_WIN32

namespace blackwall::runtime {

unsigned CaptureContextStack(const void*, StackFrameRecord*, unsigned,
                             bool*) { return 0; }
unsigned CaptureOwnStack(StackFrameRecord*, unsigned) { return 0; }
bool CaptureThreadStack(uint32_t, StackFrameRecord*, unsigned, unsigned*,
                        bool*) { return false; }
unsigned ListThreadIds(uint32_t*, unsigned) { return 0; }
size_t FormatStackText(uint32_t, const StackFrameRecord*, unsigned, bool,
                       char* out, size_t cap) {
    if (out && cap) out[0] = 0;
    return 0;
}
size_t FormatThreadStackText(uint32_t, const StackFrameRecord*, unsigned, bool,
                             char* out, size_t cap) {
    if (out && cap) out[0] = 0;
    return 0;
}
size_t DumpAllThreadsText(bool, char* out, size_t cap, unsigned* thread_count) {
    if (thread_count) *thread_count = 0;
    if (out && cap) out[0] = 0;
    return 0;
}
void WriteRawHandle(void*, const char*, size_t) {}
void* RawStderrHandle() { return nullptr; }
void DumpAllThreadsToStderr() {}

}  // namespace blackwall::runtime

#endif  // _WIN32
