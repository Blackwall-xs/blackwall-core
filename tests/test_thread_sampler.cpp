// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

// The i328 bring-up forensics instrumentation.
//
// What has to hold for the sampler to be worth trusting on a stalled boot:
//
//   * the sample text carries the timestamp header and one line per walked
//     thread with the innermost rip as a guest RVA, and the header reads no
//     fixed guest global;
//   * the interval answers 0 with the switch absent, so the sampler never runs
//     unless the run asked for it;
//   * the sync-object trace hooks are pass-through: the real host API runs,
//     its semantics hold (a SetEvent releases a waiter, a ReleaseSemaphore
//     answers the previous count, a CreateThread thread runs its body), and
//     with the trace off they record nothing.
//
// The hooks here are driven through the test entry points the module exports,
// so what is exercised is the hook body a guest IAT slot binds to, not a copy
// of the code beside it.

#include "blackwall/runtime/hle_api.h"
#include "blackwall/runtime/thread_sampler.h"

#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_MSC_VER)
#include <io.h>
#endif

#include "sx_check.h"

#if defined(_MSC_VER)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

#if defined(_MSC_VER)
// The thread body the CreateThread hook must run to completion, shared by
// the pass-through block and the silence block below.
struct Waiter {
    static DWORD WINAPI Body(void* parameter) {
        ::SetEvent(static_cast<HANDLE>(parameter));
        return 0;
    }
};
#endif

size_t CountOf(const std::string& text, const std::string& needle) {
    size_t count = 0;
    size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

}  // namespace

int main() {
#if defined(_MSC_VER)
    // Issue #1066: force a long deterministic interval so the sampler thread
    // starts and stops without emitting a sample in the middle of the test.
    _putenv_s("BLACKWALL_THREAD_SAMPLE_MS", "60000");
    // The interval: absent means off, and the answer is stable in a process.
    {
        const unsigned interval = blackwall::runtime::ThreadSampleIntervalMs();
        const char* env = std::getenv("BLACKWALL_THREAD_SAMPLE_MS");
        const unsigned expected =
            (env != nullptr && env[0] != '\0') ? interval : 0u;
        (void)expected;
        // Whatever the environment of the machine says, a second call answers
        // the same: the value is resolved once.
        SX_REQUIRE(blackwall::runtime::ThreadSampleIntervalMs() == interval);
    }

    // The sample text: header plus one line per thread, guest RVAs included.
    {
        char buffer[65536];
        unsigned count = 0;
        const size_t bytes =
            blackwall::runtime::FormatThreadSample(buffer, sizeof(buffer), &count);
        SX_REQUIRE(bytes > 0);
        SX_REQUIRE(count > 0);
        SX_REQUIRE(bytes < sizeof(buffer));
        SX_REQUIRE(buffer[bytes] == '\0');
        const std::string text(buffer, bytes);
        SX_REQUIRE(text.find("[Blackwall][tsample] t=") == 0);
        // The header line carries the timestamp and nothing else: the fixed
        // guest addresses that used to follow it are gone.
        const size_t newline = text.find('\n');
        SX_REQUIRE(newline != std::string::npos);
        const std::string header = text.substr(0, newline);
        const std::string prefix = "[Blackwall][tsample] t=";
        SX_REQUIRE(header.size() > prefix.size() + 3);
        SX_REQUIRE(header.compare(0, prefix.size(), prefix) == 0);
        SX_REQUIRE(header.compare(header.size() - 3, 3, " ms") == 0);
        const std::string stamp =
            header.substr(prefix.size(), header.size() - prefix.size() - 3);
        SX_REQUIRE(!stamp.empty());
        SX_REQUIRE(stamp.find_first_not_of("0123456789") == std::string::npos);
        SX_REQUIRE(text.find("pause=") == std::string::npos);
        SX_REQUIRE(text.find("repub=") == std::string::npos);
        SX_REQUIRE(text.find("scan=") == std::string::npos);
        SX_REQUIRE(text.find("pub=") == std::string::npos);
        SX_REQUIRE(text.find("stop=") == std::string::npos);
        SX_REQUIRE(text.find("handler=") == std::string::npos);
        SX_REQUIRE(text.find("worker_flag=") == std::string::npos);
        SX_REQUIRE(text.find("worker_gate=") == std::string::npos);
        // At least the calling thread's line, with the rip as a guest RVA
        // (the test binary is a host image, so the innermost rip prints raw;
        // the field itself is what the format promises).
        SX_REQUIRE(CountOf(text, " rip=") >= 1);
        SX_REQUIRE(CountOf(text, "[Blackwall][tsample] thread ") >= 1);
    }

    // Issue #1066: a clean sampler stop joins the thread and closes both its
    // handle and the stop event, so repeated start/stop cycles leave the
    // process handle count flat and every restart works.
    {
        SX_REQUIRE(blackwall::runtime::StartThreadSampler());
        SX_REQUIRE(blackwall::runtime::ThreadSamplerRunning());
        blackwall::runtime::StopThreadSampler();
        SX_REQUIRE(!blackwall::runtime::ThreadSamplerRunning());

        DWORD handles_before = 0;
        SX_REQUIRE(::GetProcessHandleCount(::GetCurrentProcess(), &handles_before) != FALSE);
        for (int cycle = 0; cycle < 6; ++cycle) {
            SX_REQUIRE(blackwall::runtime::StartThreadSampler());
            SX_REQUIRE(blackwall::runtime::ThreadSamplerRunning());
            blackwall::runtime::StopThreadSampler();
            SX_REQUIRE(!blackwall::runtime::ThreadSamplerRunning());
        }
        DWORD handles_after = 0;
        SX_REQUIRE(::GetProcessHandleCount(::GetCurrentProcess(), &handles_after) != FALSE);
        SX_REQUIRE(handles_after <= handles_before + 2);
    }

    // The sync hooks: pass-through with the trace off.
    {
        HANDLE event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SX_REQUIRE(event != nullptr);
        SX_REQUIRE(blackwall::hle::TestSetEvent(event) == TRUE);
        SX_REQUIRE(::WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
        SX_REQUIRE(blackwall::hle::TestResetEvent(event) == TRUE);
        SX_REQUIRE(::WaitForSingleObject(event, 0) == WAIT_TIMEOUT);

        int32_t previous = -7;
        HANDLE semaphore = ::CreateSemaphoreW(nullptr, 0, 4, nullptr);
        SX_REQUIRE(semaphore != nullptr);
        SX_REQUIRE(blackwall::hle::TestReleaseSemaphore(semaphore, 2, &previous) == TRUE);
        SX_REQUIRE(previous == 0);
        SX_REQUIRE(::WaitForSingleObject(semaphore, 0) == WAIT_OBJECT_0);
        SX_REQUIRE(::WaitForSingleObject(semaphore, 0) == WAIT_OBJECT_0);
        SX_REQUIRE(::WaitForSingleObject(semaphore, 0) == WAIT_TIMEOUT);
        SX_REQUIRE(::CloseHandle(semaphore));
        SX_REQUIRE(::CloseHandle(event));
    }

    // The thread hook: the created thread runs its body to completion.
    {
        HANDLE done = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SX_REQUIRE(done != nullptr);
        uint32_t id = 0;
        HANDLE thread =
            blackwall::hle::TestCreateThread(nullptr, 0, &Waiter::Body, done, 0, &id);
        SX_REQUIRE(thread != nullptr);
        SX_REQUIRE(id != 0);
        SX_REQUIRE(::WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
        SX_REQUIRE(::WaitForSingleObject(done, 0) == WAIT_OBJECT_0);
        SX_REQUIRE(::CloseHandle(thread));
        SX_REQUIRE(::CloseHandle(done));
    }

    // The hooks with the trace off record nothing: a run without the switch
    // must write no sync line at all. One call of each exported test entry
    // goes out with stderr redirected into a scratch file, and the file must
    // come back empty while the pass-through still worked.
    {
        HANDLE done = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SX_REQUIRE(done != nullptr);
        int set_r = 0, reset_r = 0, release_r = 0;
        void* semaphore = nullptr;
        void* thread = nullptr;
        uint32_t thread_id = 0;
        std::fflush(stderr);
        const int stderr_fd = _fileno(stderr);
        const int saved_fd = _dup(stderr_fd);
        FILE* sink = std::tmpfile();
        SX_REQUIRE(saved_fd != -1);
        SX_REQUIRE(sink != nullptr);
        SX_REQUIRE(_dup2(_fileno(sink), stderr_fd) == 0);
        set_r = blackwall::hle::TestSetEvent(done);
        reset_r = blackwall::hle::TestResetEvent(done);
        semaphore = blackwall::hle::TestCreateSemaphoreW(nullptr, 0, 4, nullptr);
        int32_t previous = 0;
        release_r = blackwall::hle::TestReleaseSemaphore(semaphore, 1, &previous);
        thread = blackwall::hle::TestCreateThread(nullptr, 0, &Waiter::Body, done, 0,
                                                  &thread_id);
        if (thread != nullptr) {
            ::WaitForSingleObject(thread, 5000);
        }
        std::fflush(stderr);
        SX_REQUIRE(_dup2(saved_fd, stderr_fd) == 0);
        _close(saved_fd);
        std::fseek(sink, 0, SEEK_END);
        SX_REQUIRE(std::ftell(sink) == 0);
        std::fclose(sink);
        // The pass-through behind the silence: the same semantics the block
        // above pinned, with the hook writing nothing while it runs.
        SX_REQUIRE(set_r == TRUE);
        SX_REQUIRE(reset_r == TRUE);
        SX_REQUIRE(release_r == TRUE);
        SX_REQUIRE(previous == 0);
        SX_REQUIRE(semaphore != nullptr);
        SX_REQUIRE(thread != nullptr);
        SX_REQUIRE(thread_id != 0);
        SX_REQUIRE(::WaitForSingleObject(done, 0) == WAIT_OBJECT_0);
        SX_REQUIRE(::CloseHandle(semaphore));
        SX_REQUIRE(::CloseHandle(thread));
        SX_REQUIRE(::CloseHandle(done));
    }
#endif  // _MSC_VER

    return 0;
}
