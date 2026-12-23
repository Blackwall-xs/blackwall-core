// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1074: portable host checks for the Linux runtime parity paths:
// POSIX shared-memory ChildRunState round-trip and teardown, sched_getaffinity
// and sched_setaffinity SoftCpuSet save/restore, and the SYS_futex_waitv
// multi-wait helper with its ENOSYS fallback.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <system_error>
#include <thread>

#include "blackwall/core/thread_placement.h"
#include "blackwall/kernel/xruntime.h"
#include "blackwall/runtime/child_run_state.h"
#include "sx_check.h"

#if defined(__linux__)
#include <fcntl.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace {

#if defined(__linux__)

void TestChildRunStatePosixRoundTrip() {
    using namespace blackwall::runtime;
    const char* previous_env = std::getenv(kChildRunStateSwitchName);
    const std::string previous = previous_env != nullptr ? previous_env : "";
    std::string page_name;
    {
        ChildRunStatePage page;
        SX_REQUIRE(page.Create());
        page_name = page.name();
        SX_REQUIRE(!page_name.empty() && page_name[0] == '/');
        setenv(kChildRunStateSwitchName, page_name.c_str(), 1);
        ChildRunStateResetForTest();
        SX_REQUIRE(!page.Read().present);
        SX_REQUIRE(ChildRunStateAttached());
        SX_REQUIRE(page.Read().present);
        ChildRunStateNotePresented();
        ChildRunStateNoteRefused();
        ChildRunStateNoteInputReading(0, true);
        ChildRunStateNoteSaveProviderOpened("redacted-save-key-0001");
        ChildRunStateNoteSaveBlobWritten(7);
        const ChildRunStateSnapshot snapshot = page.Read();
        SX_REQUIRE(snapshot.present);
        SX_REQUIRE(snapshot.frames_presented == 1u);
        SX_REQUIRE(snapshot.frames_refused == 1u);
        SX_REQUIRE(snapshot.input_polls[0] == 1u);
        SX_REQUIRE(snapshot.input_changes[0] == 1u);
        SX_REQUIRE(snapshot.save.present);
        SX_REQUIRE(snapshot.save.key == "redacted-save-key-0001");
        SX_REQUIRE(snapshot.save.write_count == 1u);
        SX_REQUIRE(snapshot.save.bytes_written == 7u);
        ChildRunStateResetForTest();
        if (previous.empty()) {
            unsetenv(kChildRunStateSwitchName);
        } else {
            setenv(kChildRunStateSwitchName, previous.c_str(), 1);
        }
    }
    // The destructor unmapped and unlinked the shared-memory object.
    const int fd = shm_open(page_name.c_str(), O_RDWR, 0600);
    SX_REQUIRE(fd < 0);
    if (fd >= 0) close(fd);
}

void TestSoftCpuSetLinuxSaveRestore() {
    using namespace blackwall;
    const SoftCpuSetOps ops = HostSoftCpuSetOps();
    SX_REQUIRE(ops.query_thread_cpu_sets != nullptr);
    SX_REQUIRE(ops.select_thread_cpu_sets != nullptr);
    SX_REQUIRE(ops.resolve_processor_cpu_set != nullptr);
    std::vector<uint32_t> prior;
    SX_REQUIRE(ops.query_thread_cpu_sets(ops.context, nullptr, &prior));
    SX_REQUIRE(!prior.empty());

    if (prior.size() >= 2) {
        const std::vector<uint32_t> narrowed = {prior[0]};
        SX_REQUIRE(ops.select_thread_cpu_sets(ops.context, nullptr, narrowed));
        std::vector<uint32_t> readback;
        SX_REQUIRE(ops.query_thread_cpu_sets(ops.context, nullptr, &readback));
        SX_REQUIRE(readback == narrowed);
        SX_REQUIRE(ops.select_thread_cpu_sets(ops.context, nullptr, prior));
        SX_REQUIRE(ops.query_thread_cpu_sets(ops.context, nullptr, &readback));
        SX_REQUIRE(readback == prior);
    }

    const SoftCpuSetPartition partition = PlanSoftCpuSetPartition(QueryHostTopology());
    if (!partition.complete()) return;
    SoftCpuSetState state;
    const SoftCpuSetApplyResult applied = ApplyHostSoftCpuSetPartition(
        partition, SoftCpuSetGroup::Frame, nullptr, &state);
    if (!applied.applied) return;
    SX_REQUIRE(state.saved);
    SX_REQUIRE(state.applied);
    SX_REQUIRE(RestoreHostSoftCpuSetSelection(&state, nullptr));
    SX_REQUIRE(state.restored);
    std::vector<uint32_t> after;
    SX_REQUIRE(ops.query_thread_cpu_sets(ops.context, nullptr, &after));
    SX_REQUIRE(after == prior);
}

void TestFutexWaitvLinux() {
    using namespace blackwall;
    const auto errc = [](std::errc code) {
        return static_cast<int>(std::make_error_code(code).value());
    };
    uint32_t first = 0;
    uint32_t second = 0;
    XFutexWait items[2]{{&first, 0}, {&second, 0}};

    XFutexWaitResult result =
        FutexWaitMultiple(items, 0, 1000, HostFutexWaitvOps());
    SX_REQUIRE(result.status == XFutexWaitStatus::Error);
    SX_REQUIRE(result.error == errc(std::errc::invalid_argument));
    result = FutexWaitMultiple(items, kXFutexWaitvMax + 1, 1000, HostFutexWaitvOps());
    SX_REQUIRE(result.status == XFutexWaitStatus::Error);
    SX_REQUIRE(result.error == errc(std::errc::invalid_argument));

    second = 5;
    result = FutexWaitMultiple(items, 2, 1000, HostFutexWaitvOps());
    SX_REQUIRE(result.status == XFutexWaitStatus::ValueChanged);
    SX_REQUIRE(result.index == 1u);
    second = 0;

    result = FutexWaitMultiple(items, 2, 0, HostFutexWaitvOps());
    SX_REQUIRE(result.status == XFutexWaitStatus::TimedOut);

    // A wait with no wake times out through SYS_futex_waitv.
    const auto timeout_start = std::chrono::steady_clock::now();
    result = FutexWaitMultiple(items, 2, 20ull * 1000000ull, HostFutexWaitvOps());
    const auto timeout_elapsed = std::chrono::steady_clock::now() - timeout_start;
    SX_REQUIRE(result.status == XFutexWaitStatus::TimedOut);
    SX_REQUIRE(result.error == errc(std::errc::timed_out));
    SX_REQUIRE(timeout_elapsed >= std::chrono::milliseconds(10));

    // Multi-handle wake: only the second handle changes and is woken.
    std::thread waker([&second]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        std::atomic_ref<uint32_t>(second).store(1, std::memory_order_release);
        syscall(SYS_futex, &second, FUTEX_WAKE, 1, nullptr, nullptr, 0);
    });
    const auto wake_start = std::chrono::steady_clock::now();
    result = FutexWaitMultiple(items, 2, 1000ull * 1000000ull, HostFutexWaitvOps());
    const auto wake_elapsed = std::chrono::steady_clock::now() - wake_start;
    waker.join();
    SX_REQUIRE(result.status == XFutexWaitStatus::Woken ||
               result.status == XFutexWaitStatus::ValueChanged);
    SX_REQUIRE(result.index == 1u);
    SX_REQUIRE(wake_elapsed < std::chrono::milliseconds(900));

    // ENOSYS fallback shape: no waitv callback, the host fallback polls the
    // handles and honours the timeout.
    second = 0;
    XFutexWaitvOps fallback_ops = HostFutexWaitvOps();
    fallback_ops.waitv = nullptr;
    result = FutexWaitMultiple(items, 2, 10ull * 1000000ull, fallback_ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::TimedOut);
    SX_REQUIRE(result.used_fallback);
    SX_REQUIRE(result.error == errc(std::errc::timed_out));
}

void TestFutexWaitvFakeEnosysFallback() {
    using namespace blackwall;
    uint32_t value = 0;
    XFutexWait item{&value, 0};
    struct Fake {
        int waitv_calls = 0;
        int fallback_calls = 0;
    } fake;
    auto waitv = [](void* context, const XFutexWait* /*waits*/, uint32_t /*count*/,
                    uint64_t /*timeout*/, int* out_error) {
        auto* state = static_cast<Fake*>(context);
        ++state->waitv_calls;
        if (out_error != nullptr) {
            *out_error = static_cast<int>(std::make_error_code(std::errc::function_not_supported).value());
        }
        return -1;
    };
    auto fallback = [](void* context, const XFutexWait* /*waits*/, uint32_t /*count*/,
                       uint64_t /*timeout*/, int* out_error) {
        auto* state = static_cast<Fake*>(context);
        ++state->fallback_calls;
        if (out_error != nullptr) *out_error = 0;
        return 0;
    };
    XFutexWaitvOps ops;
    ops.context = &fake;
    ops.waitv = waitv;
    ops.fallback = fallback;
    const XFutexWaitResult result = FutexWaitMultiple(&item, 1, 1000, ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::Woken);
    SX_REQUIRE(result.index == 0u);
    SX_REQUIRE(result.used_fallback);
    SX_REQUIRE(result.error == 0);
    SX_REQUIRE(fake.waitv_calls == 1);
    SX_REQUIRE(fake.fallback_calls == 1);
}

#endif  // __linux__

}  // namespace

int main() {
#if defined(__linux__)
    TestChildRunStatePosixRoundTrip();
    TestSoftCpuSetLinuxSaveRestore();
    TestFutexWaitvLinux();
    TestFutexWaitvFakeEnosysFallback();
#else
    std::printf("[runtime-parity-host] Linux checks skipped on this host\n");
#endif
    std::printf("[runtime-parity-host] all checks passed\n");
    return 0;
}
