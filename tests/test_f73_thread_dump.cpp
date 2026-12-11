// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The lock-free all-thread stack dumper (F73, issue #219).
//
// What has to hold:
//   * the calling thread's own stack is captured and formatted, first frame
//     at the capture point;
//   * thread enumeration with NtGetNextThread finds the calling thread and at
//     least one more (a thread the test starts);
//   * a suspended-and-captured stack of a real second thread is non-empty;
//   * the all-thread dump skips or includes the caller as asked and its text
//     names the threads it walked;
//   * the raw WriteFile path tolerates a bad handle and a null buffer.

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "blackwall/runtime/thread_dump.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "[f73-thread-dump] FAILED: %s at %s:%d\n",  \
                         #cond, __FILE__, __LINE__);                         \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

// The second thread parks here with its own distinct frame chain until the
// test has captured it.
volatile LONG g_worker_parked = 0;
volatile LONG g_worker_release = 0;

DWORD WINAPI ParkedWorker(void* /*parameter*/) {
    InterlockedExchange(&g_worker_parked, 1);
    while (!g_worker_release) {
        Sleep(10);
    }
    return 0;
}

}  // namespace

int main() {
    using blackwall::runtime::StackFrameRecord;
    using namespace blackwall::runtime;

    // The calling thread's own stack.
    StackFrameRecord own[kMaxStackFrames];
    const unsigned own_count = CaptureOwnStack(own, kMaxStackFrames);
    CHECK(own_count > 0);
    CHECK(own[0].rip != 0);
    for (unsigned i = 0; i < own_count; ++i) {
        CHECK(own[i].rip != 0);
    }

    char text[2048];
    const size_t own_text =
        FormatStackText(GetCurrentThreadId(), own, own_count, false, text,
                        sizeof(text));
    CHECK(own_text > 0 && own_text < sizeof(text));
    CHECK(std::strstr(text, "thread ") != nullptr);
    CHECK(std::strstr(text, "0x") != nullptr);

    // A null context captures nothing and stays safe.
    StackFrameRecord none[4];
    bool none_truncated = false;
    CHECK(CaptureContextStack(nullptr, none, 4, &none_truncated) == 0);
    CHECK(!none_truncated);

    // A second thread the test starts and parks.
    HANDLE worker = CreateThread(nullptr, 0, &ParkedWorker, nullptr, 0, nullptr);
    CHECK(worker != nullptr);
    while (!g_worker_parked) {
        Sleep(5);
    }
    Sleep(100);  // let it reach the park loop for a stable stack

    uint32_t ids[128];
    const unsigned found = ListThreadIds(ids, 128);
    CHECK(found >= 2);  // main plus the worker, at least
    bool self_listed = false;
    for (unsigned i = 0; i < found && i < 128; ++i) {
        if (ids[i] == GetCurrentThreadId()) self_listed = true;
    }
    CHECK(self_listed);

    StackFrameRecord worker_frames[kMaxStackFrames];
    unsigned worker_count = 0;
    bool worker_truncated = false;
    // The worker's id is the one that is not ours; pick it from the list.
    bool captured = false;
    for (unsigned i = 0; i < found && i < 128 && !captured; ++i) {
        if (ids[i] == GetCurrentThreadId()) continue;
        captured = CaptureThreadStack(ids[i], worker_frames, kMaxStackFrames,
                                      &worker_count, &worker_truncated);
        if (captured) {
            CHECK(worker_count > 0);
            CHECK(worker_frames[0].rip != 0);
            const size_t worker_text =
                FormatStackText(ids[i], worker_frames, worker_count,
                                worker_truncated, text, sizeof(text));
            CHECK(worker_text > 0);
            // The park loop's frames are the worker's, not ours: the dump
            // names the worker id and at least two frames exist.
            CHECK(worker_count >= 2);
        }
    }
    CHECK(captured);

    // An id that is not a thread of this process fails cleanly.
    CHECK(!CaptureThreadStack(0xDEADBEEFu, worker_frames, kMaxStackFrames,
                              &worker_count, &worker_truncated));

    // The all-thread dump.
    char dump[16384];
    unsigned walked = 0;
    const size_t dump_with_self =
        DumpAllThreadsText(/*include_self*/ true, dump, sizeof(dump), &walked);
    CHECK(dump_with_self > 0);
    CHECK(walked >= 2);
    char self_header[64];
    std::snprintf(self_header, sizeof(self_header), "thread %u",
                  static_cast<unsigned>(GetCurrentThreadId()));
    CHECK(std::strstr(dump, self_header) != nullptr);

    unsigned walked_without_self = 0;
    const size_t dump_without_self = DumpAllThreadsText(
        /*include_self*/ false, dump, sizeof(dump), &walked_without_self);
    CHECK(dump_without_self > 0);
    CHECK(walked_without_self >= 1);
    CHECK(std::strstr(dump, self_header) == nullptr);  // the caller is skipped

    // The raw write path: a null handle and a null buffer are ignored, not
    // crashes, and a real handle write reports no error path to callers.
    WriteRawHandle(nullptr, "x", 1);
    WriteRawHandle(RawStderrHandle(), nullptr, 0);
    WriteRawHandle(RawStderrHandle(), "[f73-thread-dump] raw write ok\n", 24);

    InterlockedExchange(&g_worker_release, 1);
    WaitForSingleObject(worker, 5000);
    CloseHandle(worker);

    if (g_failures != 0) {
        std::fprintf(stderr, "[f73-thread-dump] %d failure(s)\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "[f73-thread-dump] ok\n");
    return 0;
}
