// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

// I277: the shim-result ring and the SEH guest-call wrapper.
//
// The ring is the last-N record the first-chance fault tracer prints beside an
// access violation, so a -1 the host handed the guest as a pointer names the
// call that produced it. The wrapper is the second-pass half: a fault the
// guest's own handler swallows first chance and dies from later still prints
// the ring. The wrapper is held against a real read at the -1 sentinel the
// issue chases, so the construct is proven on the exact fault, not on paper.

#include "blackwall/runtime/av_trace.h"
#include "blackwall/runtime/seh_call.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

#include "sx_check.h"

#if defined(_MSC_VER)
#include <windows.h>
#endif

namespace {

// Reads one qword at the address. Used with the -1 sentinel to reproduce the
// exact fault of the issue: a READ of VA 0xFFFFFFFFFFFFFFFF.
uint64_t ReadAt(void* ctx) {
    return *reinterpret_cast<const volatile uint64_t*>(ctx);
}

#if defined(_MSC_VER)
// Issue #766: the fixed-buffer read the crash evidence writer calls. With the
// ring armed and more records than the bound, the snapshot holds the last 16
// entries oldest first; with the shared page lock held, as a fault inside
// AvTraceRecord leaves it, the read returns at once with `readable` false.
void TestFixedSnapshotAndTryLock() {
    blackwall::AvTraceSetArmedForTest(true);
    const uint64_t before = blackwall::AvTraceRecordedCount();
    for (int i = 0; i < 20; ++i) {
        blackwall::AvTraceRecord("XMemAlloc", "size=0x40", static_cast<uint64_t>(0x2000 + i));
    }
    blackwall::AvTraceFixedSnapshot snapshot;
    blackwall::ReadAvTraceFixed(&snapshot);
    SX_REQUIRE(snapshot.enabled);
    SX_REQUIRE(snapshot.readable);
    SX_REQUIRE(snapshot.recorded == before + 20);
    SX_REQUIRE(snapshot.count == blackwall::kAvTraceCrashEntries);
    SX_REQUIRE(snapshot.count == 16u);
    SX_REQUIRE(snapshot.entries[0].seq == before + 5);
    SX_REQUIRE(snapshot.entries[15].seq == before + 20);
    SX_REQUIRE(std::string(snapshot.entries[15].api) == "XMemAlloc");
    SX_REQUIRE(std::string(snapshot.entries[15].detail) == "size=0x40");
    SX_REQUIRE(snapshot.entries[15].result == 0x2000u + 19u);

    // A null pointer is a no-op, not a fault.
    blackwall::ReadAvTraceFixed(nullptr);

    const std::wstring name =
        L"Local\\BlackwallAvTrace-" + std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
    SX_REQUIRE(mapping != nullptr);
    if (mapping != nullptr) {
        void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LONG));
        SX_REQUIRE(view != nullptr);
        if (view != nullptr) {
            volatile LONG* lock = static_cast<volatile LONG*>(view);
            InterlockedExchange(lock, 1);
            const ULONGLONG start = GetTickCount64();
            blackwall::ReadAvTraceFixed(&snapshot);
            const ULONGLONG elapsed = GetTickCount64() - start;
            InterlockedExchange(lock, 0);
            SX_REQUIRE(!snapshot.readable);
            SX_REQUIRE(snapshot.count == 0u);
            SX_REQUIRE(elapsed < 1000);
            UnmapViewOfFile(view);
        }
        CloseHandle(mapping);
    }

    // Disarmed: the fixed read says enabled false and keeps whatever the ring
    // still holds out of the entry list only when the trace never recorded.
    blackwall::AvTraceSetArmedForTest(false);
    blackwall::AvTraceFixedSnapshot disarmed;
    blackwall::ReadAvTraceFixed(&disarmed);
    SX_REQUIRE(!disarmed.enabled);
    SX_REQUIRE(disarmed.readable);
    blackwall::AvTraceSetArmedForTest(true);
}

// Occurrences of needle in text.
size_t CountOf(const std::string& text, const std::string& needle) {
    size_t count = 0;
    size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

// Calls note(info, phase) with stderr redirected into a temp file and returns
// what the note wrote. The fault block goes out through the raw stderr
// handle, which RawStderrHandle re-reads per call, so swapping the std handle
// captures it. A temp file, not a pipe: a pipe's buffer fills while the note
// writes and nobody has started reading yet.
std::string CaptureFaultNote(EXCEPTION_POINTERS* info, const char* phase) {
    char dir[MAX_PATH] = {};
    char path[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, dir);
    GetTempFileNameA(dir, "avt", 0, path);
    HANDLE file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE) return "<capture-open-failed>";
    HANDLE old_err = GetStdHandle(STD_ERROR_HANDLE);
    SetStdHandle(STD_ERROR_HANDLE, file);
    blackwall::AvTraceNoteFault(info, phase);
    SetStdHandle(STD_ERROR_HANDLE, old_err);
    CloseHandle(file);
    HANDLE read_back = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    std::string captured;
    if (read_back != INVALID_HANDLE_VALUE) {
        char chunk[4096];
        DWORD got = 0;
        while (ReadFile(read_back, chunk, sizeof(chunk), &got, nullptr) && got > 0) {
            captured.append(chunk, got);
        }
        CloseHandle(read_back);
    }
    DeleteFileA(path);
    return captured;
}

// Issue #823: a fault block armed while the page lock is held, as a fault
// inside AvTraceRecord leaves it on the faulting thread, must print the busy
// line and return instead of spinning on the lock. A releaser thread clears
// the lock only after a bounded delay as a safety valve, so the unfixed
// spinning implementation fails the elapsed check instead of hanging the
// test run.
void TestArmedFaultNoteBounded() {
    blackwall::AvTraceSetArmedForTest(true);
    blackwall::AvTraceRecord("XMemAlloc", "bounded-lock-held", 0x5151u);

    const std::wstring name =
        L"Local\\BlackwallAvTrace-" + std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
    SX_REQUIRE(mapping != nullptr);
    if (mapping == nullptr) return;
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LONG));
    SX_REQUIRE(view != nullptr);
    if (view != nullptr) {
        volatile LONG* lock = static_cast<volatile LONG*>(view);
        InterlockedExchange(lock, 1);
        std::atomic<bool> note_done{false};
        std::thread releaser([lock, &note_done]() {
            for (int i = 0; i < 300 && !note_done.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            InterlockedExchange(lock, 0);
        });
        EXCEPTION_RECORD record = {};
        record.ExceptionCode = 0xC0000005u;
        EXCEPTION_POINTERS info = {&record, nullptr};
        const auto start = std::chrono::steady_clock::now();
        const std::string captured = CaptureFaultNote(&info, "lock-held");
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start)
                .count();
        note_done.store(true, std::memory_order_release);
        releaser.join();
        InterlockedExchange(lock, 0);
        SX_REQUIRE(captured.find("[av-trace] lock-held: last shim results") !=
                   std::string::npos);
        SX_REQUIRE(captured.find("ring busy: lock held") != std::string::npos);
        SX_REQUIRE(captured.find("bounded-lock-held") == std::string::npos);
        SX_REQUIRE(elapsed < 1000);
        UnmapViewOfFile(view);
    }
    CloseHandle(mapping);
}
#endif

uint64_t ReturnSeven(void* /*ctx*/) { return 7; }

#if defined(_MSC_VER)
// The wrapper never handles the fault, so a test that must survive one wraps
// the call in its own handler, exactly the shape a runner that keeps going
// after a fault would use. The answer is the exception code the OS recorded.
uint32_t WrappedFaultAtSentinel(int* exit_code) {
    __try {
        return blackwall::SehCallGuest(&ReadAt,
                                       reinterpret_cast<void*>(0xFFFFFFFFFFFFFFFFull),
                                       exit_code);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return static_cast<uint32_t>(GetExceptionCode());
    }
}
#endif

}  // namespace

int main() {
    // The switch itself: the armed answer follows the environment before any
    // test override, so this run covers whichever arm this machine took.
    {
        const bool from_env = blackwall::AvTraceArmed();
        const bool expected = std::getenv("BLACKWALL_AV_TRACE") != nullptr ||
                              std::getenv("BLACKWALL_TRACE_AV") != nullptr;
        SX_REQUIRE(from_env == expected);
    }

    // The inert path: whatever the environment of the machine running this
    // test says, an explicit off means nothing is recorded.
    blackwall::AvTraceSetArmedForTest(false);
    blackwall::AvTraceRecord("XMemAlloc", "must-not-record", 0x1234);
    SX_REQUIRE(blackwall::AvTraceRecordedCount() == 0);
    SX_REQUIRE(blackwall::AvTraceSnapshot().empty());

    // The armed path: three producers, then the ring names them in order with
    // the results they returned.
    blackwall::AvTraceSetArmedForTest(true);
    blackwall::AvTraceRecord("XMemAlloc", "size=0x100", 0xAA00);
    blackwall::AvTraceRecord("XMemAllocatePhysical", "phys-id", 0x2);
    blackwall::AvTraceRecord("GetResourceAllocationInfo2", "desktop-vaddr", 0xFFFFFFFFFFFFFFFFull);
    SX_REQUIRE(blackwall::AvTraceRecordedCount() == 3);
    const std::string snapshot = blackwall::AvTraceSnapshot();
    SX_REQUIRE(snapshot.find("api=XMemAlloc") != std::string::npos);
    SX_REQUIRE(snapshot.find("detail=size=0x100") != std::string::npos);
    SX_REQUIRE(snapshot.find("result=0xAA00") != std::string::npos);
    SX_REQUIRE(snapshot.find("api=XMemAllocatePhysical") != std::string::npos);
    // The -1 result is spelled out, so a reader of the printed block sees the
    // sentinel itself and not a decimal rendering of it.
    SX_REQUIRE(snapshot.find("result=0xFFFFFFFFFFFFFFFF") != std::string::npos);

    // The wrap: the ring holds a fixed tail, so 200 producers leave the last
    // ones and drop the first ones, in order.
    for (int i = 0; i < 200; ++i) {
        blackwall::AvTraceRecord("stub", "wrap-check", static_cast<uint64_t>(i));
    }
    const std::string wrapped = blackwall::AvTraceSnapshot();
    SX_REQUIRE(wrapped.find("detail=wrap-check") != std::string::npos);
    // 200 records: the oldest slot left holds the 136th producer, so that one
    // and everything after it is in, and the 135th is out.
    SX_REQUIRE(wrapped.find("result=0x87") == std::string::npos);      // 135, dropped
    SX_REQUIRE(wrapped.find("result=0x88") != std::string::npos);      // 136, kept
    SX_REQUIRE(wrapped.find("result=0xC7") != std::string::npos);      // 199, kept

#if defined(_MSC_VER)
    // Issue #766: the fixed snapshot the crash evidence record reads.
    TestFixedSnapshotAndTryLock();
#endif

    // The wrapper on a clean call: the exit code comes through and the answer
    // is 0.
    int exit_code = -5;
    SX_REQUIRE(blackwall::SehCallGuest(&ReturnSeven, nullptr, &exit_code) == 0);
    SX_REQUIRE(exit_code == 7);

#if defined(_MSC_VER)
    // The wrapper on the fault the issue chases: a READ at the -1 sentinel
    // never comes back from the wrapper itself, because its filter continues
    // the search after noting the ring; the outer handler above catches what
    // it lets through and names the code. The ring block it printed is on
    // stderr above this line.
    exit_code = -5;
    const uint32_t code = WrappedFaultAtSentinel(&exit_code);
    SX_REQUIRE(code == 0xC0000005u);
    SX_REQUIRE(exit_code == -5);  // untouched: the call never came back

    // The fault note dedupes per exception record, not per process. The same
    // record handed to two handlers (the vectored first pass, then the SEH
    // second pass) prints one block; a later fault with its own record prints
    // again. The issue's chain is exactly that: a first-chance AV the guest
    // handles, then the int3 that ends the run, and a process-wide one-shot
    // would silence the second fault's block.
    {
        EXCEPTION_RECORD record_a = {};
        EXCEPTION_RECORD record_b = {};
        record_a.ExceptionCode = 0xC0000005u;
        record_b.ExceptionCode = 0x80000003u;
        EXCEPTION_POINTERS info_a = {&record_a, nullptr};
        EXCEPTION_POINTERS info_b = {&record_b, nullptr};
        const std::string first = CaptureFaultNote(&info_a, "note-a");
        SX_REQUIRE(first.find("[av-trace] note-a: last shim results") != std::string::npos);
        // Issue #823: the fault block formats the ring from the fixed
        // try-lock snapshot, with the same entries the live ring holds.
        SX_REQUIRE(first.find("api=XMemAlloc") != std::string::npos);
        SX_REQUIRE(first.find("detail=size=0x40") != std::string::npos);
        SX_REQUIRE(first.find("result=0x2013") != std::string::npos);
        const std::string again = CaptureFaultNote(&info_a, "note-a");
        SX_REQUIRE(CountOf(again, "note-a: last shim results") == 0);  // deduped: nothing written
        const std::string second = CaptureFaultNote(&info_b, "note-b");
        SX_REQUIRE(second.find("[av-trace] note-b: last shim results") != std::string::npos);
    }

    // Issue #823: the armed fault block is bounded under a held page lock.
    TestArmedFaultNoteBounded();
#endif

    std::puts("test_av_trace: all checks passed");
    return 0;
}
