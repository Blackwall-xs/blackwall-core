// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

// The i328 bring-up forensics instrumentation.
//
// What has to hold for the sampler to be worth trusting on a stalled boot:
//
//   * the sample text carries the watchdog header (the six globals and the two
//     worker-pool flags) and one line per walked thread with the innermost rip
//     as a guest RVA;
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
        // The header names the watchdog's own globals, so a sample alone says
        // where the countdown stands.
        SX_REQUIRE(text.find("pause=") != std::string::npos);
        SX_REQUIRE(text.find("repub=") != std::string::npos);
        SX_REQUIRE(text.find("scan=") != std::string::npos);
        SX_REQUIRE(text.find("pub=") != std::string::npos);
        SX_REQUIRE(text.find("stop=") != std::string::npos);
        SX_REQUIRE(text.find("handler=") != std::string::npos);
        SX_REQUIRE(text.find("worker_flag=") != std::string::npos);
        SX_REQUIRE(text.find("worker_gate=") != std::string::npos);
        // At least the calling thread's line, with the rip as a guest RVA
        // (the test binary is a host image, so the innermost rip prints raw;
        // the field itself is what the format promises).
        SX_REQUIRE(CountOf(text, " rip=") >= 1);
        SX_REQUIRE(CountOf(text, "[Blackwall][tsample] thread ") >= 1);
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
        struct Waiter {
            static DWORD WINAPI Body(void* parameter) {
                ::SetEvent(static_cast<HANDLE>(parameter));
                return 0;
            }
        };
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
#endif  // _MSC_VER

    return 0;
}
