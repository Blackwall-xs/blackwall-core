// F9 - the async pipeline pool: a wait is bounded and granted once per state, a
// state that cannot compile is remembered and skipped, and the pipeline book is
// cut into shards an offline warm-up can run in several processes. Every compile
// here is synthetic, so the pool is proven without a device.
#include "sx_check.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <process.h>
// rpcndr.h defines `small` as char, which collides with the test's own locals.
#ifdef small
#undef small
#endif
#define BLACKWALL_TEST_GETPID _getpid
#else
#include <unistd.h>
#define BLACKWALL_TEST_GETPID getpid
#endif

#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/pipeline_warmup.h"
#include "blackwall/gpu/shader_ir.h"
#include "skip_report.h"

using namespace blackwall;
using namespace blackwall::gpu;

namespace {

using Clock = std::chrono::steady_clock;

class TempDirectory {
public:
    explicit TempDirectory(const char* name) {
        static int counter = 0;
        std::filesystem::path base(BLACKWALL_BINARY_DIR);
        dir_ = base / (std::string(name) + "-" + std::to_string(BLACKWALL_TEST_GETPID()) + "-" +
                       std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        std::filesystem::create_directories(dir_, ec);
    }
    ~TempDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
    std::string path() const { return dir_.string(); }
    std::string child(const std::string& name) const { return (dir_ / name).string(); }

private:
    std::filesystem::path dir_;
};

void SleepMicros(uint64_t micros) {
    std::this_thread::sleep_for(std::chrono::microseconds(micros));
}

// The environment spellings, and the defaults that stay in place without one.
// i378: the default wait arms the pool, and `0` is the documented off switch.
void TheValuesAreParsedOrDefaulted() {
    // Not a constant comparison on purpose: the check has to stay a check under
    // the warnings policy, and two literals do not.
    uint32_t default_wait = kDefaultPipelineWaitMs;
    SX_REQUIRE(default_wait == 5000u);
    SX_REQUIRE(PipelineWaitMsFromValue(nullptr) == default_wait);
    SX_REQUIRE(PipelineWaitMsFromValue("") == default_wait);
    SX_REQUIRE(PipelineWaitMsFromValue("4") == 4u);
    // Zero is the off switch: the fully synchronous behaviour of every run
    // before the pool was armed by default.
    SX_REQUIRE(PipelineWaitMsFromValue("0") == 0u);
    SX_REQUIRE(PipelineWaitMsFromValue("60001") == default_wait);
    SX_REQUIRE(PipelineWaitMsFromValue("abc") == default_wait);
    SX_REQUIRE(PipelineWorkersFromValue(nullptr) == kDefaultPipelineWorkers);
    SX_REQUIRE(PipelineWorkersFromValue("") == kDefaultPipelineWorkers);
    SX_REQUIRE(PipelineWorkersFromValue("0") == 1u);
    SX_REQUIRE(PipelineWorkersFromValue("3") == 3u);
    SX_REQUIRE(PipelineWorkersFromValue("999") == kMaxPipelineWorkers);
    SX_REQUIRE(PipelineBookFromValue(nullptr).empty());
    SX_REQUIRE(PipelineBookFromValue("cache") == "cache");
    SX_REQUIRE(PipelineBookShaderBlobName(0x1a2bull) == "shader-0000000000001a2b.bin");
}

// i378: the pool width the machine's resources decide, band by band.
void TheSizingFollowsTheMachine() {
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;

    // A machine with nothing readable falls to the smallest safe pool.
    PipelinePoolSizing none = SizePipelinePoolForMachine(0, 0);
    SX_REQUIRE(none.steady_workers == 2u);
    SX_REQUIRE(none.ram_cap_workers == 4u);
    SX_REQUIRE(none.ram_band_gib == 16u);
    SX_REQUIRE(none.workers == 2u);

    // One core: the clamp lifts the steady width to two.
    PipelinePoolSizing one = SizePipelinePoolForMachine(1, 8 * gib);
    SX_REQUIRE(one.steady_workers == 2u);
    SX_REQUIRE(one.workers == 2u);

    // Below 16 GiB the band caps at four.
    PipelinePoolSizing small = SizePipelinePoolForMachine(16, 15 * gib);
    SX_REQUIRE(small.steady_workers == 12u);
    SX_REQUIRE(small.ram_cap_workers == 4u);
    SX_REQUIRE(small.ram_band_gib == 16u);
    SX_REQUIRE(small.workers == 4u);

    // Exactly 16 GiB is the next band (below 24).
    PipelinePoolSizing sixteen = SizePipelinePoolForMachine(8, 16 * gib);
    SX_REQUIRE(sixteen.ram_cap_workers == 6u);
    SX_REQUIRE(sixteen.ram_band_gib == 24u);
    SX_REQUIRE(sixteen.workers == 6u);

    // Below 24 GiB the wider core count is capped at six.
    PipelinePoolSizing mid = SizePipelinePoolForMachine(32, 23 * gib);
    SX_REQUIRE(mid.steady_workers == 24u);
    SX_REQUIRE(mid.ram_cap_workers == 6u);
    SX_REQUIRE(mid.ram_band_gib == 24u);
    SX_REQUIRE(mid.workers == 6u);

    // Below 32 GiB the cap is eight: the shape of the machine this runs on.
    PipelinePoolSizing host = SizePipelinePoolForMachine(16, 32 * gib - 1);
    SX_REQUIRE(host.steady_workers == 12u);
    SX_REQUIRE(host.ram_cap_workers == 8u);
    SX_REQUIRE(host.ram_band_gib == 32u);
    SX_REQUIRE(host.workers == 8u);

    // Below 64 GiB the cap is sixteen.
    PipelinePoolSizing big = SizePipelinePoolForMachine(64, 63 * gib);
    SX_REQUIRE(big.steady_workers == 24u);
    SX_REQUIRE(big.ram_cap_workers == 16u);
    SX_REQUIRE(big.ram_band_gib == 64u);
    SX_REQUIRE(big.workers == 16u);

    // 64 GiB and above: the RAM caps nothing, the band is the top one, and the
    // clamp is what holds the count at twenty-four.
    PipelinePoolSizing wide = SizePipelinePoolForMachine(64, 64 * gib);
    SX_REQUIRE(wide.steady_workers == 24u);
    SX_REQUIRE(wide.ram_cap_workers == kMaxPipelineWorkers);
    SX_REQUIRE(wide.ram_band_gib == 0u);
    SX_REQUIRE(wide.workers == kMaxPipelineWorkers);

    // Three quarters, not rounded up: five cores give three.
    PipelinePoolSizing odd = SizePipelinePoolForMachine(5, 64 * gib);
    SX_REQUIRE(odd.steady_workers == 3u);
    SX_REQUIRE(odd.workers == 3u);
}

// i378: an explicit override wins over the machine; an unreadable one falls to
// the default width.
void TheOverrideWins() {
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;
    // No override: the machine decides (16 cores, under-32 band -> 8).
    SX_REQUIRE(ResolvePipelineWorkers(nullptr, 16, 32 * gib - 1) == 8u);
    SX_REQUIRE(ResolvePipelineWorkers("", 16, 32 * gib - 1) == 8u);
    // An explicit count wins, with the same clamps the parse helper applies.
    SX_REQUIRE(ResolvePipelineWorkers("3", 16, 32 * gib - 1) == 3u);
    SX_REQUIRE(ResolvePipelineWorkers("0", 16, 32 * gib - 1) == 1u);
    SX_REQUIRE(ResolvePipelineWorkers("999", 16, 32 * gib - 1) == kMaxPipelineWorkers);
    // Unreadable text falls to the default width, not to the machine.
    SX_REQUIRE(ResolvePipelineWorkers("abc", 16, 32 * gib - 1) == kDefaultPipelineWorkers);
    // No override on a wide machine reaches the clamp.
    SX_REQUIRE(ResolvePipelineWorkers(nullptr, 64, 128 * gib) == kMaxPipelineWorkers);
}

// i378: two compiles are in flight at once. Each blocks until it sees the
// other inside the pool, so a pool that serialises its compiles fails here:
// with one worker the first compile spins to its deadline without ever seeing
// a second entrant.
void TwoCompilesRunInParallel() {
    PipelineWorkerPool pool(2, 10000);
    std::atomic<int> entered{0};
    std::atomic<bool> both_seen{false};
    const auto blocking = [&entered, &both_seen]() -> Status {
        entered.fetch_add(1);
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        while (Clock::now() < deadline && entered.load() < 2) {
            std::this_thread::yield();
        }
        if (entered.load() >= 2) both_seen.store(true);
        return Status::Ok();
    };
    SX_REQUIRE(pool.Submit(0xa1ull, blocking));
    SX_REQUIRE(pool.Submit(0xa2ull, blocking));
    const PipelineAwaitResult first = pool.Await(0xa1ull);
    const PipelineAwaitResult second = pool.Await(0xa2ull);
    SX_REQUIRE(first.outcome == PipelineWait::kReady);
    SX_REQUIRE(second.outcome == PipelineWait::kReady);
    SX_REQUIRE(both_seen.load());
    SX_REQUIRE(entered.load() == 2);
    SX_REQUIRE(pool.Stats().compiled == 2u);
}

// i378: a compile that itself creates a state must not deadlock. The outer
// compile submits the inner one and waits for it; the pool's mutex is not held
// across a compile, so the other worker builds the inner one and both finish.
void ACompileMayCreateAnotherState() {
    PipelineWorkerPool pool(2, 10000);
    const uint64_t outer = 0xb1ull;
    const uint64_t inner = 0xb2ull;
    std::atomic<bool> inner_ready{false};
    std::atomic<bool> inner_submitted{false};
    SX_REQUIRE(pool.Submit(outer, [&]() -> Status {
        inner_submitted.store(pool.Submit(inner, []() { return Status::Ok(); }));
        const PipelineAwaitResult waited = pool.Await(inner);
        inner_ready.store(waited.outcome == PipelineWait::kReady);
        return Status::Ok();
    }));
    const PipelineAwaitResult result = pool.Await(outer);
    SX_REQUIRE(result.outcome == PipelineWait::kReady);
    SX_REQUIRE(inner_submitted.load());
    SX_REQUIRE(inner_ready.load());
    SX_REQUIRE(pool.Stats().compiled == 2u);
}

// i378: the disabled path - a wait of zero - never holds the caller for the
// pool: the wait answers at once and the compile is the caller's own, which is
// what the shim's unarmed path does. Issue #1016: the job is queued behind a
// busy worker so the claim is deterministic - the caller's compile claims the
// queued job, clears its compile, and the worker that pops it later runs
// nothing, so the state is built exactly once.
void TheDisabledWaitLeavesTheCallerItsOwnCompile() {
    PipelineWorkerPool pool(1, 0);
    const uint64_t blocker = 0xc2ull;
    const uint64_t key = 0xc3ull;
    std::atomic<bool> block{true};
    std::atomic<bool> entered{false};
    SX_REQUIRE(pool.Submit(blocker, [&block, &entered]() {
        entered.store(true);
        while (block.load()) SleepMicros(200);
        return Status::Ok();
    }));
    while (!entered.load()) SleepMicros(200);
    std::atomic<int> calls{0};
    SX_REQUIRE(pool.Submit(key, [&calls]() {
        calls.fetch_add(1);
        return Status::Ok();
    }));
    const Clock::time_point start = Clock::now();
    const PipelineAwaitResult waited = pool.Await(key);
    SX_REQUIRE(waited.outcome == PipelineWait::kTimedOut);
    SX_REQUIRE(waited.waited_us < 2000u);
    // The caller builds the queued state itself rather than waiting again.
    std::atomic<bool> on_caller{false};
    const Status built = pool.CompileNow(key, [&on_caller, &calls]() {
        on_caller.store(true);
        calls.fetch_add(1);
        return Status::Ok();
    });
    SX_REQUIRE(built.ok());
    SX_REQUIRE(on_caller.load());
    SX_REQUIRE(calls.load() == 1);
    block.store(false);
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kReady);
    pool.Drain();
    // The submitted compile was never run by the worker behind the caller's.
    SX_REQUIRE(calls.load() == 1);
    SX_REQUIRE(pool.Stats().timeouts == 1u);
    const uint64_t elapsed_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
    SX_REQUIRE(elapsed_us < 2000000u);  // no five-second wait anywhere
}

// Issue #1016: a `CompileNow` that arrives while a worker is compiling the same
// key does not compile it a second time and does not record the result twice.
// The one worker compile runs, the caller waits for its recorded answer, and the
// pool counts one compiled state.
void CompileNowDoesNotCompileWhileAWorkerRuns() {
    PipelineWorkerPool pool(1, 0);
    const uint64_t key = 0xc1016ull;
    std::atomic<int> worker_calls{0};
    std::atomic<int> caller_calls{0};
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    SX_REQUIRE(pool.Submit(key, [&worker_calls, &entered, &release]() {
        worker_calls.fetch_add(1);
        entered.store(true);
        while (!release.load()) SleepMicros(200);
        return Status::Ok();
    }));
    while (!entered.load()) SleepMicros(200);
    std::atomic<bool> now_ok{false};
    std::thread now_thread([&pool, key, &caller_calls, &now_ok]() {
        now_ok.store(pool.CompileNow(key, [&caller_calls]() {
            caller_calls.fetch_add(1);
            return Status::Ok();
        }).ok());
    });
    // Give the caller's call time to observe the running job and park on it,
    // then let the worker finish and publish the result.
    SleepMicros(20000);
    SX_REQUIRE(caller_calls.load() == 0);
    release.store(true);
    now_thread.join();
    SX_REQUIRE(now_ok.load());
    SX_REQUIRE(worker_calls.load() == 1);
    SX_REQUIRE(caller_calls.load() == 0);
    const PipelinePoolStats stats = pool.Stats();
    SX_REQUIRE(stats.compiled == 1u);
    SX_REQUIRE(stats.failed == 0u);
    SX_REQUIRE(stats.bad_marks == 0u);
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kReady);
    // The state is already built: a later CompileNow answers its recorded
    // status and compiles nothing.
    const Status again = pool.CompileNow(key, [&caller_calls]() {
        caller_calls.fetch_add(1);
        return Status::Ok();
    });
    SX_REQUIRE(again.ok());
    SX_REQUIRE(caller_calls.load() == 0);
    SX_REQUIRE(pool.Stats().compiled == 1u);
    pool.Drain();
}

// Issue #1016: two `CompileNow` calls racing for one fresh key compile it once.
// The first claims the job and the second waits for the one recorded result
// instead of running a second compile over the first.
void CompileNowRacingItselfCompilesOnce() {
    PipelineWorkerPool pool(1, 100);
    const uint64_t key = 0xc1017ull;
    std::atomic<int> calls{0};
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    const PipelineWorkerPool::Compile compile = [&calls, &entered, &release]() {
        calls.fetch_add(1);
        entered.store(true);
        while (!release.load()) SleepMicros(200);
        return Status::Ok();
    };
    std::atomic<bool> first_ok{false};
    std::atomic<bool> second_ok{false};
    std::thread first([&pool, key, &compile, &first_ok]() {
        first_ok.store(pool.CompileNow(key, compile).ok());
    });
    while (!entered.load()) SleepMicros(200);
    std::thread second([&pool, key, &compile, &second_ok]() {
        second_ok.store(pool.CompileNow(key, compile).ok());
    });
    SleepMicros(20000);
    SX_REQUIRE(calls.load() == 1);
    release.store(true);
    first.join();
    second.join();
    SX_REQUIRE(first_ok.load());
    SX_REQUIRE(second_ok.load());
    SX_REQUIRE(calls.load() == 1);
    SX_REQUIRE(pool.Stats().compiled == 1u);
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kReady);
    pool.Drain();
}

// A compile that runs on a worker is answered by `Await` without the caller
// having compiled it.
void AQuickCompileIsReadyAfterTheWait() {
    PipelineWorkerPool pool(1, 100, kDefaultSlowPipelineMicros);
    std::atomic<int> ran{0};
    std::atomic<std::thread::id> thread_id{};
    const uint64_t key = 0x1234ull;
    SX_REQUIRE(pool.Submit(key, [&ran, &thread_id]() {
        thread_id.store(std::this_thread::get_id());
        ran.fetch_add(1);
        return Status::Ok();
    }));
    const PipelineAwaitResult result = pool.Await(key);
    SX_REQUIRE(result.outcome == PipelineWait::kReady);
    SX_REQUIRE(!result.waited_before);
    SX_REQUIRE(ran.load() == 1);
    SX_REQUIRE(thread_id.load() != std::this_thread::get_id());
    SX_REQUIRE(pool.Stats().compiled == 1u);

    // A key already compiled is not submitted again.
    SX_REQUIRE(!pool.Submit(key, []() { return Status::Ok(); }));
    SX_REQUIRE(ran.load() == 1);
    pool.Drain();
}

// The wait is bounded and granted once: a compile that outlives it answers the
// first wait with a timeout and every later one without waiting at all.
void TheWaitIsBoundedAndGrantedOnce() {
    PipelineWorkerPool pool(1, 5, kDefaultSlowPipelineMicros);
    const uint64_t key = 0x5678ull;
    SX_REQUIRE(pool.Submit(key, []() {
        SleepMicros(60000);
        return Status::Ok();
    }));
    const Clock::time_point start = Clock::now();
    const PipelineAwaitResult first = pool.Await(key);
    const uint64_t first_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
    SX_REQUIRE(first.outcome == PipelineWait::kTimedOut);
    SX_REQUIRE(!first.waited_before);
    // The bound is the policy, not the compile: five milliseconds, not sixty.
    SX_REQUIRE(first_us < 55000u);

    const Clock::time_point second_start = Clock::now();
    const PipelineAwaitResult second = pool.Await(key);
    const uint64_t second_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - second_start).count());
    SX_REQUIRE(second.outcome == PipelineWait::kTimedOut);
    SX_REQUIRE(second.waited_before);
    SX_REQUIRE(second_us < 2000u);
    SX_REQUIRE(pool.Stats().timeouts == 1u);
    SX_REQUIRE(pool.Stats().waits == 1u);
    pool.Drain();
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kReady);
}

// A state whose compile fails is remembered as bad, never waited for again and
// never submitted again.
void ABadStateIsSkipped() {
    PipelineWorkerPool pool(1, 100, kDefaultSlowPipelineMicros);
    const uint64_t key = 0x9abcull;
    std::atomic<int> calls{0};
    SX_REQUIRE(pool.Submit(key, [&calls]() {
        calls.fetch_add(1);
        return Status::Error(StatusCode::ShaderError, "synthetic compile failure");
    }));
    pool.Drain();
    SX_REQUIRE(calls.load() == 1);
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kBad);
    SX_REQUIRE(pool.IsBad(key));
    SX_REQUIRE(pool.Stats().failed == 1u);
    SX_REQUIRE(pool.Stats().bad_marks == 1u);

    // A second submission is refused before it starts, and the calling thread is
    // not asked to compile it either.
    SX_REQUIRE(!pool.Submit(key, [&calls]() {
        calls.fetch_add(1);
        return Status::Ok();
    }));
    const Status now = pool.CompileNow(key, [&calls]() {
        calls.fetch_add(1);
        return Status::Ok();
    });
    SX_REQUIRE(!now.ok());
    SX_REQUIRE(calls.load() == 1);
    SX_REQUIRE(pool.Stats().skipped_bad >= 1u);

    const std::vector<uint64_t> bad = pool.BadKeys();
    SX_REQUIRE(bad.size() == 1u);
    SX_REQUIRE(bad[0] == key);
}

// Issue #838: a failed compile is attributed to device loss when the compile's
// device-lost query says the device is gone, and to the pipeline otherwise. A
// device-lost failure records no strike, leaves the key not bad and marks it
// excluded for the run only; a pipeline fault marks only the key being
// compiled while another in-flight key stays clean.
void DeviceLostFailuresAreNotPipelineFaults() {
    // Pure classification: a success never asks the query, a failure asks it
    // once, and a query that throws leaves the failure on the pipeline.
    int asked = 0;
    const PipelineDeviceLostQuery gone = [&asked]() {
        ++asked;
        return true;
    };
    const PipelineDeviceLostQuery throwing = []() -> bool { throw 1; };
    SX_REQUIRE(ClassifyPipelineCompileFailure(Status::Ok(), gone) ==
               PipelineCompileFailure::kNone);
    SX_REQUIRE(ClassifyPipelineCompileFailure(Status::Ok(), throwing) ==
               PipelineCompileFailure::kNone);
    SX_REQUIRE(asked == 0);
    SX_REQUIRE(ClassifyPipelineCompileFailure(
                   Status::Error(StatusCode::DeviceError, "synthetic failure"), gone) ==
               PipelineCompileFailure::kDeviceLost);
    SX_REQUIRE(asked == 1);
    const PipelineDeviceLostQuery healthy = []() { return false; };
    SX_REQUIRE(ClassifyPipelineCompileFailure(
                   Status::Error(StatusCode::DeviceError, "synthetic failure"), healthy) ==
               PipelineCompileFailure::kPipelineFault);
    SX_REQUIRE(ClassifyPipelineCompileFailure(
                   Status::Error(StatusCode::ShaderError, "synthetic failure"),
                   PipelineDeviceLostQuery{}) == PipelineCompileFailure::kPipelineFault);
    SX_REQUIRE(ClassifyPipelineCompileFailure(
                   Status::Error(StatusCode::DeviceError, "synthetic failure"), throwing) ==
               PipelineCompileFailure::kPipelineFault);

    // A device-lost failure leaves the key not bad, records no strike and marks
    // it excluded for the rest of the run.
    PipelineWorkerPool pool(1, 100);
    std::atomic<bool> device_lost{true};
    std::atomic<int> calls{0};
    const uint64_t key = 0xd838ull;
    SX_REQUIRE(pool.Submit(
        key,
        [&calls]() {
            calls.fetch_add(1);
            return Status::Error(StatusCode::DeviceError, "synthetic device lost");
        },
        [&device_lost]() { return device_lost.load(); }));
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kBad);
    pool.Drain();
    SX_REQUIRE(calls.load() == 1);
    SX_REQUIRE(!pool.IsBad(key));
    SX_REQUIRE(pool.BadKeys().empty());
    SX_REQUIRE(pool.IsDeviceLostExcluded(key));
    const std::vector<uint64_t> excluded = pool.DeviceLostExcludedKeys();
    SX_REQUIRE(excluded.size() == 1u);
    SX_REQUIRE(excluded[0] == key);
    SX_REQUIRE(!pool.Submit(key, []() { return Status::Ok(); }));
    const Status refused = pool.CompileNow(key, [&calls]() {
        calls.fetch_add(1);
        return Status::Ok();
    });
    SX_REQUIRE(!refused.ok());
    SX_REQUIRE(calls.load() == 1);
    PipelinePoolStats stats = pool.Stats();
    SX_REQUIRE(stats.failed == 1u);
    SX_REQUIRE(stats.bad_marks == 0u);
    SX_REQUIRE(stats.pipeline_faults == 0u);
    SX_REQUIRE(stats.device_lost_failures == 1u);
    SX_REQUIRE(stats.device_lost_excluded == 1u);
    SX_REQUIRE(stats.device_lost_skips == 2u);

    // A genuine pipeline fault marks only the key being compiled, while a second
    // compile still in flight stays clean and finishes ready.
    PipelineWorkerPool two(2, 5000);
    std::atomic<int> entered{0};
    std::atomic<bool> release{false};
    std::atomic<bool> other_done{false};
    const uint64_t faulty = 0xd839ull;
    const uint64_t other = 0xd83aull;
    SX_REQUIRE(two.Submit(
        faulty,
        [&entered, &release]() -> Status {
            entered.fetch_add(1);
            const auto deadline = Clock::now() + std::chrono::seconds(5);
            while (!release.load() && Clock::now() < deadline) std::this_thread::yield();
            return Status::Error(StatusCode::ShaderError, "synthetic pipeline fault");
        },
        []() { return false; }));
    SX_REQUIRE(two.Submit(
        other,
        [&entered, &other_done]() -> Status {
            other_done.store(true);
            entered.fetch_add(1);
            return Status::Ok();
        },
        []() { return false; }));
    // Let both compiles run together before either answers, so the clean one is
    // genuinely in flight when the faulty one is charged. Wait for both markers
    // with a deadline so a preempted worker between the two stores cannot trip
    // the assertion after entered reaches two.
    const auto enter_deadline = Clock::now() + std::chrono::seconds(5);
    while ((entered.load() < 2 || !other_done.load()) && Clock::now() < enter_deadline) {
        std::this_thread::yield();
    }
    SX_REQUIRE(entered.load() == 2);
    SX_REQUIRE(other_done.load());
    release.store(true);
    two.Drain();
    SX_REQUIRE(two.IsBad(faulty));
    SX_REQUIRE(!two.IsBad(other));
    SX_REQUIRE(!two.IsDeviceLostExcluded(faulty));
    SX_REQUIRE(!two.IsDeviceLostExcluded(other));
    SX_REQUIRE(two.IsDone(other));
    stats = two.Stats();
    SX_REQUIRE(stats.bad_marks == 1u);
    SX_REQUIRE(stats.pipeline_faults == 1u);
    SX_REQUIRE(stats.device_lost_failures == 0u);
    SX_REQUIRE(stats.device_lost_excluded == 0u);
    const std::vector<uint64_t> bad_keys = two.BadKeys();
    SX_REQUIRE(bad_keys.size() == 1u);
    SX_REQUIRE(bad_keys[0] == faulty);
}

// Issue #839: a thread waiting on a pooled compile polls a supplied
// device-removed predicate, so a device removal wakes every waiting key with
// the device-removed status as soon as the predicate answers true instead of
// holding every waiter out to the compile timeout. A clean compile wakes as it
// always did with no poll, and a pool with no compile in flight polls nothing.
void DeviceRemovalWakesWaitersBeforeTheTimeout() {
    const auto elapsed_us = [](Clock::time_point start) {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
    };

    // 1. One waiter whose predicate answers true on its third poll wakes with
    // the device-removed status far below the 2000 ms wait bound, and both the
    // poll iterations and the removal wake are counted.
    {
        PipelineWorkerPool pool(1, 2000);
        std::atomic<bool> release{false};
        std::atomic<int> polls{0};
        const uint64_t key = 0xd8390ull;
        SX_REQUIRE(pool.Submit(key, [&release]() -> Status {
            const auto deadline = Clock::now() + std::chrono::seconds(5);
            while (!release.load() && Clock::now() < deadline) SleepMicros(200);
            return Status::Ok();
        }));
        const Clock::time_point started = Clock::now();
        const PipelineAwaitResult woken =
            pool.Await(key, [&polls]() { return polls.fetch_add(1) + 1 >= 3; }, 10);
        const uint64_t awake_us = elapsed_us(started);
        SX_REQUIRE(woken.outcome == PipelineWait::kDeviceLost);
        SX_REQUIRE(awake_us < 1500000ull);
        SX_REQUIRE(polls.load() == 3);
        const PipelinePoolStats stats = pool.Stats();
        SX_REQUIRE(stats.removal_wakes == 1u);
        SX_REQUIRE(stats.poll_iterations == 3u);
        SX_REQUIRE(stats.timeouts == 0u);
        SX_REQUIRE(stats.waits == 1u);
        release.store(true);
        pool.Drain();
        SX_REQUIRE(pool.IsDone(key));
    }

    // 2. Every waiter parked on the pool is woken: one waiter polls a predicate
    // that answers true on its second poll, the other carries no predicate of
    // its own, and both answer the device-removed status at once.
    {
        PipelineWorkerPool pool(2, 2000);
        std::atomic<bool> release{false};
        std::atomic<int> polls{0};
        std::atomic<int> other_outcome{-1};
        const uint64_t key = 0xd8391ull;
        const uint64_t other = 0xd8392ull;
        const auto blocker = [&release]() -> Status {
            const auto deadline = Clock::now() + std::chrono::seconds(5);
            while (!release.load() && Clock::now() < deadline) SleepMicros(200);
            return Status::Ok();
        };
        SX_REQUIRE(pool.Submit(key, blocker));
        SX_REQUIRE(pool.Submit(other, blocker));
        std::thread parked([&pool, other, &other_outcome]() {
            other_outcome.store(static_cast<int>(pool.Await(other).outcome));
        });
        // Let the second waiter park before the first waiter's poll answers.
        SleepMicros(100000);
        const Clock::time_point started = Clock::now();
        const PipelineAwaitResult woken =
            pool.Await(key, [&polls]() { return polls.fetch_add(1) + 1 >= 2; }, 10);
        parked.join();
        const uint64_t awake_us = elapsed_us(started);
        SX_REQUIRE(woken.outcome == PipelineWait::kDeviceLost);
        SX_REQUIRE(other_outcome.load() == static_cast<int>(PipelineWait::kDeviceLost));
        SX_REQUIRE(awake_us < 1500000ull);
        const PipelinePoolStats stats = pool.Stats();
        SX_REQUIRE(stats.removal_wakes == 2u);
        SX_REQUIRE(stats.poll_iterations == 2u);
        SX_REQUIRE(stats.timeouts == 0u);
        release.store(true);
        pool.Drain();
    }

    // 3. A clean compile wakes exactly as today with no poll: the compile
    // finishes before the first poll interval, so the predicate is never asked,
    // and a key with no compile in flight and an already-done key ask nothing
    // either. With no wait in flight nothing polls in the background.
    {
        PipelineWorkerPool pool(1, 2000);
        std::atomic<int> polls{0};
        std::atomic<bool> go{false};
        const uint64_t key = 0xd8393ull;
        SX_REQUIRE(pool.Submit(key, [&go]() -> Status {
            const auto deadline = Clock::now() + std::chrono::seconds(5);
            while (!go.load() && Clock::now() < deadline) SleepMicros(200);
            return Status::Ok();
        }));
        std::thread finisher([&go]() {
            SleepMicros(20000);
            go.store(true);
        });
        const Clock::time_point started = Clock::now();
        const PipelineAwaitResult ready =
            pool.Await(key, [&polls]() { return polls.fetch_add(1) + 1 > 0; }, 300);
        finisher.join();
        const uint64_t ready_us = elapsed_us(started);
        SX_REQUIRE(ready.outcome == PipelineWait::kReady);
        SX_REQUIRE(ready_us < 1500000ull);
        SX_REQUIRE(polls.load() == 0);
        SX_REQUIRE(pool.Await(0xd8394ull, [&polls]() { return true; }, 10).outcome ==
                   PipelineWait::kSkipped);
        SX_REQUIRE(pool.Await(key, [&polls]() { return true; }, 10).outcome ==
                   PipelineWait::kReady);
        SX_REQUIRE(polls.load() == 0);
        SleepMicros(80000);
        const PipelinePoolStats stats = pool.Stats();
        SX_REQUIRE(stats.poll_iterations == 0u);
        SX_REQUIRE(stats.removal_wakes == 0u);
        SX_REQUIRE(stats.timeouts == 0u);
        SX_REQUIRE(stats.compiled == 1u);
    }

    // 4. A predicate that never answers true, and one that throws, are both read
    // as "device present": the wait runs out at its bound after a bounded set of
    // polls, counts the timeout and no removal wake.
    {
        PipelineWorkerPool pool(2, 150);
        std::atomic<bool> release{false};
        std::atomic<int> polls{0};
        const auto blocker = [&release]() -> Status {
            const auto deadline = Clock::now() + std::chrono::seconds(5);
            while (!release.load() && Clock::now() < deadline) SleepMicros(200);
            return Status::Ok();
        };
        const uint64_t healthy_key = 0xd8395ull;
        const uint64_t throwing_key = 0xd8396ull;
        SX_REQUIRE(pool.Submit(healthy_key, blocker));
        SX_REQUIRE(pool.Submit(throwing_key, blocker));
        const Clock::time_point started = Clock::now();
        const PipelineAwaitResult healthy =
            pool.Await(healthy_key, [&polls]() { polls.fetch_add(1); return false; }, 20);
        const uint64_t waited_us = elapsed_us(started);
        SX_REQUIRE(healthy.outcome == PipelineWait::kTimedOut);
        SX_REQUIRE(waited_us >= 100000ull);
        SX_REQUIRE(polls.load() >= 2);
        const PipelineAwaitResult thrown = pool.Await(
            throwing_key, [&polls]() -> bool { polls.fetch_add(1); throw 1; }, 20);
        SX_REQUIRE(thrown.outcome == PipelineWait::kTimedOut);
        const PipelinePoolStats stats = pool.Stats();
        SX_REQUIRE(stats.timeouts == 2u);
        SX_REQUIRE(stats.removal_wakes == 0u);
        SX_REQUIRE(stats.poll_iterations == static_cast<uint64_t>(polls.load()));
        SX_REQUIRE(stats.poll_iterations <= 24u);
        release.store(true);
        pool.Drain();
    }
}

// A compile that takes longer than the threshold is remembered as slow, so a run
// can name the states responsible for its hitches.
void ASlowStateIsRemembered() {
    PipelineWorkerPool pool(1, 100, 1000);
    const uint64_t key = 0xcdefull;
    SX_REQUIRE(pool.Submit(key, []() {
        SleepMicros(15000);
        return Status::Ok();
    }));
    pool.Drain();
    SX_REQUIRE(pool.IsSlow(key));
    SX_REQUIRE(pool.Stats().slow_marks == 1u);
    SX_REQUIRE(pool.SlowKeys().size() == 1u);
}

// The journal carries bad and slow states into the next process.
void TheJournalSurvivesTheProcess() {
    TempDirectory temp("bw-pipeline-journal");
    const std::string journal = temp.child(std::string(kPipelineJournalFileName));
    {
        PipelineWorkerPool pool(1, 100);
        pool.MarkBad(0xaaull);
        pool.MarkBad(0xbbull);
        SX_REQUIRE(pool.Submit(0xccull, []() {
            SleepMicros(5000);
            return Status::Ok();
        }));
        pool.Drain();
        SX_REQUIRE(pool.IsSlow(0xccull));
        SX_REQUIRE(pool.SaveJournal(journal));
    }
    {
        PipelineWorkerPool next_run(1, 100);
        SX_REQUIRE(!next_run.IsBad(0xaaull));
        SX_REQUIRE(next_run.LoadJournal(journal));
        SX_REQUIRE(next_run.IsBad(0xaaull));
        SX_REQUIRE(next_run.IsBad(0xbbull));
        SX_REQUIRE(next_run.IsSlow(0xccull));
        SX_REQUIRE(!next_run.IsBad(0xccull));
    }
}

// The book round-trips, and a shard split covers every key exactly once across
// the processes.
void TheBookIsRecordedAndSharded() {
    TempDirectory temp("bw-pipeline-book");
    const std::string path = temp.child(std::string(kPipelineBookFileName));
    std::vector<uint64_t> keys;
    for (uint32_t i = 1; i <= 16; ++i) keys.push_back(0x1000ull * i);
    for (uint64_t key : keys) {
        PipelineBookEntry entry;
        entry.key = key;
        entry.kind = "graphics";
        entry.vs_digest = key ^ 0x5a5aull;
        entry.ps_digest = key ^ 0xa5a5ull;
        entry.root_signature_digest = key + 7u;
        entry.shader_bytes = 4096u + key;
        entry.rtv_format = 28u;
        entry.sample_count = 1u;
        entry.vs_blob = PipelineBookShaderBlobName(entry.vs_digest);
        entry.ps_blob = PipelineBookShaderBlobName(entry.ps_digest);
        SX_REQUIRE(AppendPipelineBook(path, entry));
    }
    const std::vector<PipelineBookEntry> book = ReadPipelineBook(path);
    SX_REQUIRE(book.size() == keys.size());
    SX_REQUIRE(book[0].key == keys[0]);
    SX_REQUIRE(book[0].kind == "graphics");
    SX_REQUIRE(book[0].shader_bytes == 4096u + keys[0]);
    SX_REQUIRE(book[0].rtv_format == 28u);
    SX_REQUIRE(book[0].vs_blob == PipelineBookShaderBlobName(book[0].vs_digest));

    // Three processes, each with its own shard, cover the book once.
    std::vector<uint64_t> covered;
    for (uint32_t process = 0; process < 3; ++process) {
        for (const PipelineBookEntry& entry : WarmupShard(book, process, 3)) {
            covered.push_back(entry.key);
        }
    }
    SX_REQUIRE(covered.size() == book.size());
    std::sort(covered.begin(), covered.end());
    for (size_t i = 0; i < keys.size(); ++i) SX_REQUIRE(covered[i] == keys[i]);
}

// A dry run plans the shard, a real run reports what warmed, and a state the
// first run recorded as bad is skipped by the second.
void TheWarmupSkipsWhatIsBad() {
    PipelineWorkerPool pool(2, 100);
    std::vector<PipelineBookEntry> shard;
    for (uint32_t i = 0; i < 8; ++i) {
        PipelineBookEntry entry;
        entry.key = 0x7000ull + i;
        entry.kind = "graphics";
        shard.push_back(entry);
    }

    // Dry run: every entry is reported as warmed, and nothing is compiled.
    std::atomic<int> compiled{0};
    const WarmupReport plan = WarmPipelineShard(shard, pool, nullptr);
    SX_REQUIRE(plan.unique == 8u);
    SX_REQUIRE(plan.warmed == 8u);
    SX_REQUIRE(plan.failed == 0u);

    // A real run where one state fails.
    const WarmupReport first = WarmPipelineShard(shard, pool,
                                                 [&compiled](const PipelineBookEntry& entry) {
                                                     compiled.fetch_add(1);
                                                     if (entry.key == 0x7003ull) {
                                                         return Status::Error(StatusCode::ShaderError,
                                                                              "synthetic warm-up failure");
                                                     }
                                                     return Status::Ok();
                                                 });
    SX_REQUIRE(first.unique == 8u);
    SX_REQUIRE(first.warmed == 7u);
    SX_REQUIRE(first.failed == 1u);
    SX_REQUIRE(compiled.load() == 8);
    SX_REQUIRE(pool.IsBad(0x7003ull));

    // The second run does not call the compile for the bad state at all.
    compiled.store(0);
    const WarmupReport second = WarmPipelineShard(shard, pool,
                                                  [&compiled](const PipelineBookEntry&) {
                                                      compiled.fetch_add(1);
                                                      return Status::Ok();
                                                  });
    SX_REQUIRE(second.unique == 8u);
    SX_REQUIRE(second.warmed == 7u);
    SX_REQUIRE(second.skipped_bad == 1u);
    // The seven were built in this process already, so nothing is compiled again.
    SX_REQUIRE(compiled.load() == 0);
}

// A compile that runs on the calling thread still counts as the state's build,
// and a later wait is answered rather than repeating it.
void CompileNowIsTheCallersThread() {
    PipelineWorkerPool pool(1, 100);
    const uint64_t key = 0x4242ull;
    std::atomic<int> calls{0};
    const Status status = pool.CompileNow(key, [&calls]() {
        calls.fetch_add(1);
        return Status::Ok();
    });
    SX_REQUIRE(status.ok());
    SX_REQUIRE(calls.load() == 1);
    SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kReady);
    SX_REQUIRE(pool.Stats().compiled == 1u);
}

// The warm-up reads a book from disk, shards it and runs it through the pool,
// and a directory with no book is an empty plan rather than an error.
void TheBookWarmupRunsFromDisk() {
    TempDirectory temp("bw-pipeline-warmup");
    const std::string book_path = temp.child(std::string(kPipelineBookFileName));
    for (uint32_t i = 0; i < 4; ++i) {
        PipelineBookEntry entry;
        entry.key = 0x9000ull + i;
        entry.kind = "graphics";
        entry.shader_bytes = 64u;
        SX_REQUIRE(AppendPipelineBook(book_path, entry));
    }

    WarmupOptions options;
    options.book_directory = temp.path();
    options.workers = 2;
    const WarmupSummary summary = WarmPipelineBook(options);
    SX_REQUIRE(summary.report.entries == 4u);
    SX_REQUIRE(summary.report.unique == 4u);
    SX_REQUIRE(summary.report.warmed == 4u);
    SX_REQUIRE(summary.report.failed == 0u);
    // No blob was recorded, so nothing was translated and nothing failed.
    SX_REQUIRE(summary.skipped_no_blob == 4u);
    SX_REQUIRE(summary.shaders_translated == 0u);
    SX_REQUIRE(std::filesystem::exists(
        temp.child(std::string(kPipelineJournalFileName))));

    // A dry run plans the same shard and translates nothing.
    options.dry_run = true;
    const WarmupSummary plan = WarmPipelineBook(options);
    SX_REQUIRE(plan.report.unique == 4u);
    SX_REQUIRE(plan.report.warmed == 4u);

    // The default worker request (0) takes the machine plan inside the book
    // warm-up and still warms the shard.
    options.workers = 0;
    const WarmupSummary machine_plan = WarmPipelineBook(options);
    SX_REQUIRE(machine_plan.report.unique == 4u);
    SX_REQUIRE(machine_plan.report.warmed == 4u);
    SX_REQUIRE(machine_plan.report.failed == 0u);
    options.workers = 2;

    // A shard of the book holds only the keys that hash to it.
    uint64_t sharded = 0;
    for (uint32_t shard = 0; shard < 3; ++shard) {
        options.shard_index = shard;
        options.shard_count = 3;
        sharded += WarmPipelineBook(options).report.entries;
    }
    SX_REQUIRE(sharded == 4u);

    // A directory with no book is an empty plan, not an error.
    TempDirectory empty("bw-pipeline-warmup-empty");
    options.book_directory = empty.path();
    options.shard_index = 0;
    options.shard_count = 1;
    const WarmupSummary none = WarmPipelineBook(options);
    SX_REQUIRE(none.report.entries == 0u);
    SX_REQUIRE(none.report.failed == 0u);
}

// The pool stays alive with no work and no compile submitted.
void AnIdlePoolIsQuiet() {
    PipelineWorkerPool pool(3, 0);
    SX_REQUIRE(pool.Await(0x11ull).outcome == PipelineWait::kSkipped);
    pool.Drain();
    const PipelinePoolStats stats = pool.Stats();
    SX_REQUIRE(stats.submitted == 0u);
    SX_REQUIRE(stats.compiled == 0u);
}

// Issue #525: the in-flight driver compile job cap is a single digit, parses
// with a safe default, and the gate never lets more jobs than its cap run at
// once.
void TheCompileJobCapBoundsTheGate() {
    SX_REQUIRE(CompileJobCapFromValue(nullptr) == kDefaultCompileJobCap);
    SX_REQUIRE(CompileJobCapFromValue("") == kDefaultCompileJobCap);
    SX_REQUIRE(CompileJobCapFromValue("0") == kDefaultCompileJobCap);
    SX_REQUIRE(CompileJobCapFromValue("1") == 1u);
    SX_REQUIRE(CompileJobCapFromValue("3") == 3u);
    SX_REQUIRE(CompileJobCapFromValue("8") == 8u);
    SX_REQUIRE(CompileJobCapFromValue("9") == kMaxCompileJobCap);
    SX_REQUIRE(CompileJobCapFromValue("999") == kMaxCompileJobCap);
    SX_REQUIRE(CompileJobCapFromValue("abc") == kDefaultCompileJobCap);
    SX_REQUIRE(CompileJobCapFromValue("3x") == kDefaultCompileJobCap);
    uint32_t single_digit_ceiling = kMaxCompileJobCap;
    SX_REQUIRE(single_digit_ceiling == 8u);

    // A gate built past the single-digit ceiling is still capped at eight, and
    // the default gate carries the default cap.
    PipelineCompileJobGate default_gate;
    SX_REQUIRE(default_gate.cap() == kDefaultCompileJobCap);
    PipelineCompileJobGate wide(64);
    SX_REQUIRE(wide.cap() == kMaxCompileJobCap);

    PipelineCompileJobGate gate(3);
    SX_REQUIRE(gate.cap() == 3u);
    std::atomic<int> current{0};
    std::atomic<int> peak{0};
    // A start barrier and a rendezvous: all nine threads are released together,
    // and the threads that got a slot hold it until three are inside (or two
    // seconds pass, so a broken cap fails the assertion instead of hanging).
    // That keeps `peak == 3` and `contended >= 1` independent of CI thread
    // scheduling instead of racing a short sleep.
    std::atomic<int> ready{0};
    std::atomic<bool> three_inside{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < 9; ++i) {
        threads.emplace_back([&gate, &current, &peak, &ready, &three_inside]() {
            ready.fetch_add(1);
            while (ready.load(std::memory_order_acquire) < 9) {
                std::this_thread::yield();
            }
            gate.Acquire();
            const int now = current.fetch_add(1) + 1;
            int seen = peak.load();
            while (now > seen && !peak.compare_exchange_weak(seen, now)) {
            }
            if (now >= 3) three_inside.store(true, std::memory_order_release);
            const auto deadline = Clock::now() + std::chrono::seconds(2);
            while (!three_inside.load(std::memory_order_acquire) && Clock::now() < deadline) {
                std::this_thread::yield();
            }
            SleepMicros(1000);
            current.fetch_sub(1);
            gate.Release();
        });
    }
    for (std::thread& t : threads) t.join();
    SX_REQUIRE(peak.load() <= 3);
    SX_REQUIRE(peak.load() == 3);
    SX_REQUIRE(gate.peak() == 3u);
    SX_REQUIRE(gate.acquisitions() == 9u);
    SX_REQUIRE(gate.contended() >= 1u);
    SX_REQUIRE(gate.in_flight() == 0u);

    // Issue #616: a numbered acquire answers the slot index and counts against
    // the same cap; ReleaseSlot hands that index back once, and a repeated
    // release of it changes nothing.
    const uint32_t first_slot = gate.AcquireSlot();
    const uint32_t second_slot = gate.AcquireSlot();
    SX_REQUIRE(first_slot < gate.cap());
    SX_REQUIRE(second_slot < gate.cap());
    SX_REQUIRE(first_slot != second_slot);
    SX_REQUIRE(gate.in_flight() == 2u);
    gate.ReleaseSlot(first_slot);
    gate.ReleaseSlot(first_slot);
    SX_REQUIRE(gate.in_flight() == 1u);
    gate.ReleaseSlot(second_slot);
    SX_REQUIRE(gate.in_flight() == 0u);
    // A slot index the cap never had is refused without touching the count.
    gate.ReleaseSlot(gate.cap());
    SX_REQUIRE(gate.in_flight() == 0u);
}

// Issue #616: the marker a bounded compile reads to name its submitter. A pool
// worker's own compile is marked as a worker thread; the title's calling thread
// is not.
void TheWorkerThreadMarkerTellsTheCallerApart() {
    SX_REQUIRE(!OnPipelineWorkerThread());
    PipelineWorkerPool pool(1, 5000);
    std::atomic<int> on_worker{-1};
    const uint64_t key = 0xd4ull;
    SX_REQUIRE(pool.Submit(key, [&on_worker]() {
        on_worker.store(OnPipelineWorkerThread() ? 1 : 0);
        return Status::Ok();
    }));
    const PipelineAwaitResult awaited = pool.Await(key);
    SX_REQUIRE(awaited.outcome == PipelineWait::kReady);
    SX_REQUIRE(on_worker.load() == 1);
    SX_REQUIRE(!OnPipelineWorkerThread());
    // The marker lives on the caller's own thread: submitting and compiling on
    // this thread never flips it.
    SX_REQUIRE(pool.CompileNow(0xd5ull, [&on_worker]() {
        on_worker.store(OnPipelineWorkerThread() ? 1 : 0);
        return Status::Ok();
    }).ok());
    SX_REQUIRE(on_worker.load() == 0);
}

// Issue #525: the startup warm-up burst's worker plan is bounded by the
// machine's RAM band and by the compile job cap, whichever is smaller.
void TheWarmupWorkerPlanIsRamBoundedAndCapped() {
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;
    // 64 cores and 128 GiB: the machine asks for 24, the job cap holds it at 8.
    WarmupWorkerPlan wide = PlanWarmupWorkers(0, 64, 128 * gib, kDefaultCompileJobCap);
    SX_REQUIRE(wide.machine_workers == kMaxPipelineWorkers);
    SX_REQUIRE(wide.ram_cap_workers == kMaxPipelineWorkers);
    SX_REQUIRE(wide.workers == 8u);
    // 15 GiB: the RAM band holds even an explicit wide request at four.
    WarmupWorkerPlan small = PlanWarmupWorkers(16, 64, 15 * gib, kDefaultCompileJobCap);
    SX_REQUIRE(small.ram_cap_workers == 4u);
    SX_REQUIRE(small.workers == 4u);
    // A lower job cap wins over the RAM band.
    WarmupWorkerPlan capped = PlanWarmupWorkers(0, 16, 32 * gib - 1, 3);
    SX_REQUIRE(capped.workers == 3u);
    SX_REQUIRE(capped.job_cap == 3u);
    // An explicit small request stays small; a wide one clamps.
    SX_REQUIRE(PlanWarmupWorkers(2, 64, 64 * gib, 8).workers == 2u);
    SX_REQUIRE(PlanWarmupWorkers(16, 64, 64 * gib, 8).workers == 8u);
    // Nothing readable: the smallest safe pool.
    WarmupWorkerPlan none = PlanWarmupWorkers(0, 0, 0, 8);
    SX_REQUIRE(none.workers == 2u);
}

// Issue #525: the warm-start preload ceiling is six tenths of the card budget
// with RAM and commit headroom floors, and unknown figures never stop a preload.
void ThePreloadCeilingStopsAtSixTenthsWithFloors() {
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;
    SX_REQUIRE(PreloadCardTenthsFromValue(nullptr) == 6u);
    SX_REQUIRE(PreloadCardTenthsFromValue("") == 6u);
    SX_REQUIRE(PreloadCardTenthsFromValue("0") == 6u);
    SX_REQUIRE(PreloadCardTenthsFromValue("7") == 7u);
    SX_REQUIRE(PreloadCardTenthsFromValue("11") == 10u);
    SX_REQUIRE(PreloadCardTenthsFromValue("7x") == 6u);
    SX_REQUIRE(PreloadCardTenthsFromValue("abc") == 6u);
    SX_REQUIRE(PreloadRamFloorBytesFromValue(nullptr) == 2048ull * 1024ull * 1024ull);
    SX_REQUIRE(PreloadRamFloorBytesFromValue("0") == 2048ull * 1024ull * 1024ull);
    SX_REQUIRE(PreloadRamFloorBytesFromValue("1024") == gib);
    SX_REQUIRE(PreloadRamFloorBytesFromValue("abc") == 2048ull * 1024ull * 1024ull);
    SX_REQUIRE(std::string(PreloadStopReasonName(PreloadStopReason::kCardBudget)) ==
               "card-budget");
    SX_REQUIRE(std::string(PreloadStopReasonName(PreloadStopReason::kRamHeadroom)) ==
               "ram-headroom");
    SX_REQUIRE(std::string(PreloadStopReasonName(PreloadStopReason::kCommitHeadroom)) ==
               "commit-headroom");

    // Card ceiling: 6 tenths of 1000 bytes is 600; used 500 leaves room for 100.
    PreloadCeilingLimits limits;
    PreloadMemoryFacts facts;
    facts.card_budget_bytes = 1000;
    facts.card_used_bytes = 500;
    facts.free_physical_ram_bytes = 8 * gib;
    facts.commit_headroom_bytes = 8 * gib;
    WarmStartPreloadCeiling ceiling(limits, facts);
    SX_REQUIRE(ceiling.card_limit_bytes() == 600u);
    SX_REQUIRE(ceiling.Admit(40));
    SX_REQUIRE(ceiling.Admit(40));
    SX_REQUIRE(ceiling.admitted_count() == 2u);
    SX_REQUIRE(ceiling.admitted_bytes() == 80u);
    SX_REQUIRE(!ceiling.Admit(40));  // 580 + 40 > 600
    SX_REQUIRE(ceiling.stop_reason() == PreloadStopReason::kCardBudget);
    // The ceiling latches: even a state that would fit stays deferred.
    SX_REQUIRE(!ceiling.Admit(1));
    SX_REQUIRE(ceiling.deferred_count() == 2u);
    SX_REQUIRE(ceiling.deferred_bytes() == 41u);
    SX_REQUIRE(ceiling.Describe().find("card-budget") != std::string::npos);

    // RAM floor: 1 GiB free is under the 2 GiB floor even with no card figures.
    PreloadMemoryFacts low_ram;
    low_ram.free_physical_ram_bytes = gib;
    WarmStartPreloadCeiling ram_ceiling(limits, low_ram);
    SX_REQUIRE(!ram_ceiling.Admit(0));
    SX_REQUIRE(ram_ceiling.stop_reason() == PreloadStopReason::kRamHeadroom);

    // Commit headroom floor.
    PreloadMemoryFacts low_commit;
    low_commit.commit_headroom_bytes = gib;
    WarmStartPreloadCeiling commit_ceiling(limits, low_commit);
    SX_REQUIRE(!commit_ceiling.Admit(0));
    SX_REQUIRE(commit_ceiling.stop_reason() == PreloadStopReason::kCommitHeadroom);

    // The headroom floors are charged with what the run admitted: 1 GiB above
    // the 2 GiB floor leaves room for 1 GiB of preloads, and the next state that
    // would dip under the floor latches the named reason.
    PreloadMemoryFacts room_ram;
    room_ram.free_physical_ram_bytes = 3 * gib;
    room_ram.commit_headroom_bytes = 8 * gib;
    WarmStartPreloadCeiling charged_ram(limits, room_ram);
    SX_REQUIRE(charged_ram.Admit(gib));
    SX_REQUIRE(charged_ram.stop_reason() == PreloadStopReason::kNone);
    SX_REQUIRE(!charged_ram.Admit(1));
    SX_REQUIRE(charged_ram.stop_reason() == PreloadStopReason::kRamHeadroom);
    PreloadMemoryFacts room_commit;
    room_commit.free_physical_ram_bytes = 8 * gib;
    room_commit.commit_headroom_bytes = 3 * gib;
    WarmStartPreloadCeiling charged_commit(limits, room_commit);
    SX_REQUIRE(charged_commit.Admit(gib));
    SX_REQUIRE(!charged_commit.Admit(1));
    SX_REQUIRE(charged_commit.stop_reason() == PreloadStopReason::kCommitHeadroom);

    // Unknown figures never stop a preload.
    WarmStartPreloadCeiling unknown(limits, PreloadMemoryFacts{});
    SX_REQUIRE(unknown.Admit(1ull << 40));
    SX_REQUIRE(unknown.stop_reason() == PreloadStopReason::kNone);
}

// Issue #525: the warm-up stops submitting entries at the ceiling and reports
// them as deferred to on-demand loading, with no failure counted.
void TheWarmupStopsPreloadingAtTheCeiling() {
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;
    PipelineWorkerPool pool(2, 100);
    std::vector<PipelineBookEntry> shard;
    for (uint32_t i = 0; i < 5; ++i) {
        PipelineBookEntry entry;
        entry.key = 0x7100ull + i;
        entry.kind = "graphics";
        entry.shader_bytes = 40u;
        shard.push_back(entry);
    }
    PreloadCeilingLimits limits;
    PreloadMemoryFacts facts;
    facts.card_budget_bytes = 1000u;
    facts.card_used_bytes = 500u;  // 100 bytes under the 600-byte ceiling
    facts.free_physical_ram_bytes = 8 * gib;
    facts.commit_headroom_bytes = 8 * gib;
    WarmStartPreloadCeiling ceiling(limits, facts);
    std::atomic<int> compiled{0};
    const WarmupReport report =
        WarmPipelineShard(shard, pool,
                          [&compiled](const PipelineBookEntry&) {
                              compiled.fetch_add(1);
                              return Status::Ok();
                          },
                          &ceiling);
    SX_REQUIRE(report.unique == 5u);
    SX_REQUIRE(report.warmed == 2u);
    SX_REQUIRE(report.deferred_by_ceiling == 3u);
    SX_REQUIRE(report.deferred_bytes == 120u);
    SX_REQUIRE(report.failed == 0u);
    SX_REQUIRE(report.preload_stop == PreloadStopReason::kCardBudget);
    SX_REQUIRE(compiled.load() == 2);

    // A dry run against a fresh pool plans the same stop and compiles nothing.
    PipelineWorkerPool dry_pool(2, 100);
    WarmStartPreloadCeiling dry_ceiling(limits, facts);
    const WarmupReport plan = WarmPipelineShard(shard, dry_pool, nullptr, &dry_ceiling);
    SX_REQUIRE(plan.warmed == 2u);
    SX_REQUIRE(plan.deferred_by_ceiling == 3u);
    SX_REQUIRE(plan.deferred_bytes == 120u);
    SX_REQUIRE(plan.failed == 0u);
}

// Issue #525: the book warm-up takes its ceiling facts from WarmupOptions.
void TheBookWarmupKeepsTheCeilingFromItsOptions() {
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;
    TempDirectory temp("bw-pipeline-warmup-ceiling");
    const std::string book_path = temp.child(std::string(kPipelineBookFileName));
    for (uint32_t i = 0; i < 5; ++i) {
        PipelineBookEntry entry;
        entry.key = 0x9200ull + i;
        entry.kind = "graphics";
        entry.shader_bytes = 40u;
        SX_REQUIRE(AppendPipelineBook(book_path, entry));
    }
    WarmupOptions options;
    options.book_directory = temp.path();
    options.workers = 2;
    options.preload_memory.card_budget_bytes = 1000u;
    options.preload_memory.card_used_bytes = 500u;
    options.preload_memory.free_physical_ram_bytes = 8 * gib;
    options.preload_memory.commit_headroom_bytes = 8 * gib;
    const WarmupSummary summary = WarmPipelineBook(options);
    SX_REQUIRE(summary.report.unique == 5u);
    SX_REQUIRE(summary.report.warmed == 2u);
    SX_REQUIRE(summary.report.deferred_by_ceiling == 3u);
    SX_REQUIRE(summary.report.deferred_bytes == 120u);
    SX_REQUIRE(summary.report.failed == 0u);
    SX_REQUIRE(summary.skipped_no_blob == 2u);
}

// Issue #576: the preload switch is exact "1" and nothing else arms it.
void TheWarmupSwitchIsExactOne() {
    SX_REQUIRE(PipelineWarmupFromValue("1"));
    SX_REQUIRE(!PipelineWarmupFromValue(nullptr));
    SX_REQUIRE(!PipelineWarmupFromValue(""));
    SX_REQUIRE(!PipelineWarmupFromValue("0"));
    SX_REQUIRE(!PipelineWarmupFromValue("true"));
    SX_REQUIRE(!PipelineWarmupFromValue("on"));
    SX_REQUIRE(!PipelineWarmupFromValue("10"));
    SX_REQUIRE(!PipelineWarmupFromValue(" 1"));
}

// Issue #576: the planner and admission driven with a fake compile sink. It
// covers the ceiling stop, the refusals (bad key, no recorded blob, a failed
// compile sink) and the duplicate record, and a second run proves a state the
// pool already holds is never compiled again.
void ThePreloadPlansAdmissionAndRefusal() {
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;
    PipelineWorkerPool pool(2, 100);
    // A key the pool remembers as bad, so the plan refuses it before the sink.
    pool.MarkBad(0x7105ull);
    SX_REQUIRE(pool.IsBad(0x7105ull));

    auto make_entry = [](uint64_t key, uint64_t bytes, bool vs_blob, bool ps_blob) {
        PipelineBookEntry entry;
        entry.key = key;
        entry.kind = "graphics";
        entry.shader_bytes = bytes;
        if (vs_blob) entry.vs_blob = PipelineBookShaderBlobName(key ^ 0x5a5aull);
        if (ps_blob) entry.ps_blob = PipelineBookShaderBlobName(key ^ 0xa5a5ull);
        return entry;
    };
    std::vector<PipelineBookEntry> book;
    book.push_back(make_entry(0x7101ull, 100, true, true));
    book.push_back(make_entry(0x7101ull, 100, true, true));  // duplicate key
    book.push_back(make_entry(0x7102ull, 100, true, false));
    book.push_back(make_entry(0x7105ull, 100, true, true));  // remembered bad
    book.push_back(make_entry(0x7103ull, 100, false, false));  // no blob
    book.push_back(make_entry(0x7104ull, 100, false, true));
    book.push_back(make_entry(0x7106ull, 200, true, false));
    book.push_back(make_entry(0x7107ull, 200, true, false));  // over the ceiling
    book.push_back(make_entry(0x7108ull, 50, true, false));   // latched deferred

    PreloadCeilingLimits limits;
    PreloadMemoryFacts facts;
    facts.card_budget_bytes = 1000u;
    facts.card_used_bytes = 0u;  // 600 bytes of card room at six tenths
    facts.free_physical_ram_bytes = 8 * gib;
    facts.commit_headroom_bytes = 8 * gib;
    WarmStartPreloadCeiling ceiling(limits, facts);

    std::atomic<int> compiled{0};
    auto run = PipelinePreloadRun::Start(
        book, pool,
        [&compiled](const PipelineBookEntry& entry) -> Status {
            compiled.fetch_add(1);
            if (entry.key == 0x7104ull) {
                return Status::Error(StatusCode::ShaderError, "synthetic lift failure");
            }
            return Status::Ok();
        },
        &ceiling);
    SX_REQUIRE(run != nullptr);
    run->Wait();
    const PipelinePreloadStats stats = run->Stats();
    SX_REQUIRE(stats.entries == 9u);
    SX_REQUIRE(stats.unique == 8u);
    // 0x7101, 0x7102, 0x7104 and 0x7106 fit under the 600-byte ceiling: 500 bytes.
    SX_REQUIRE(stats.admitted == 4u);
    SX_REQUIRE(stats.submitted == 4u);
    SX_REQUIRE(stats.admitted_bytes == 500u);
    // One sink call failed, so three preloaded and three refused (the bad key,
    // the record with no blob and the failed lift).
    SX_REQUIRE(stats.preloaded == 3u);
    SX_REQUIRE(stats.refused == 3u);
    SX_REQUIRE(stats.deferred == 2u);
    SX_REQUIRE(stats.cancelled == 0u);
    SX_REQUIRE(stats.preloaded + stats.refused + stats.deferred + stats.cancelled ==
               stats.unique);
    SX_REQUIRE(stats.stop == PreloadStopReason::kCardBudget);
    // The duplicate record never reached the sink, so four calls for eight keys.
    SX_REQUIRE(compiled.load() == 4);
    // Issue #576 fix round 1 (B1): the preload runs in its own key space. The
    // frame pool the plan read for its bad set neither built the keys nor
    // remembers the failed lift as bad.
    SX_REQUIRE(!pool.IsDone(0x7101ull));
    SX_REQUIRE(!pool.IsBad(0x7104ull));

    // Issue #576 fix round 1 (B3): a second run fills the cache it was started
    // for, so it submits the same states again instead of counting the first
    // run's work as its own.
    compiled.store(0);
    WarmStartPreloadCeiling second_ceiling(limits, facts);
    auto second = PipelinePreloadRun::Start(
        book, pool,
        [&compiled](const PipelineBookEntry& entry) -> Status {
            compiled.fetch_add(1);
            if (entry.key == 0x7104ull) {
                return Status::Error(StatusCode::ShaderError, "synthetic lift failure");
            }
            return Status::Ok();
        },
        &second_ceiling);
    second->Wait();
    const PipelinePreloadStats again = second->Stats();
    SX_REQUIRE(again.unique == 8u);
    SX_REQUIRE(again.admitted == 4u);
    SX_REQUIRE(again.submitted == 4u);
    SX_REQUIRE(again.preloaded == 3u);
    SX_REQUIRE(again.refused == 3u);
    SX_REQUIRE(again.deferred == 2u);
    SX_REQUIRE(again.stop == PreloadStopReason::kCardBudget);
    SX_REQUIRE(compiled.load() == 4);
}

// Issue #576: a cancellation request stops admission at the next state; the
// states already planned stay with the pool and nothing is compiled twice.
void ThePreloadCancelsBeforeAdmission() {
    PipelineWorkerPool pool(2, 100);
    std::vector<PipelineBookEntry> book;
    for (uint32_t i = 0; i < 5; ++i) {
        PipelineBookEntry entry;
        entry.key = 0x7200ull + i;
        entry.kind = "graphics";
        entry.shader_bytes = 64u;
        entry.vs_blob = PipelineBookShaderBlobName(entry.key);
        book.push_back(entry);
    }
    // The request arrives after the first state was checked, so one state is
    // admitted and the remaining four count as cancelled.
    std::atomic<int> polls{0};
    std::atomic<int> compiled{0};
    auto run = PipelinePreloadRun::Start(
        book, pool,
        [&compiled](const PipelineBookEntry&) -> Status {
            compiled.fetch_add(1);
            return Status::Ok();
        },
        nullptr, [&polls]() { return polls.fetch_add(1) > 0; });
    run->Wait();
    const PipelinePreloadStats stats = run->Stats();
    SX_REQUIRE(stats.unique == 5u);
    SX_REQUIRE(stats.admitted == 1u);
    SX_REQUIRE(stats.submitted == 1u);
    SX_REQUIRE(stats.preloaded == 1u);
    SX_REQUIRE(stats.cancelled == 4u);
    SX_REQUIRE(stats.deferred == 0u);
    SX_REQUIRE(stats.refused == 0u);
    SX_REQUIRE(stats.stop == PreloadStopReason::kNone);
    SX_REQUIRE(compiled.load() == 1);

    // Cancel() latches the same request on the run itself.
    run->Cancel();
    SX_REQUIRE(run->cancelled());

    // A plan with no ceiling admits every state with a blob.
    PipelineWorkerPool open_pool(2, 100);
    const PipelinePreloadPlan open = PlanPipelinePreload(book, open_pool, nullptr);
    SX_REQUIRE(open.stats.unique == 5u);
    SX_REQUIRE(open.stats.admitted == 5u);
    SX_REQUIRE(open.admitted.size() == 5u);
}

// Issue #576: the book preload helper is an empty run for a directory with no
// book and does not error when the switch is off or the directory is missing.
void TheBookPreloadHandlesAMissingBook() {
    TempDirectory temp("bw-pipeline-preload-empty");
    PipelineWorkerPool pool(2, 100);
    std::atomic<int> compiled{0};
    auto run = StartPipelineBookPreload(
        temp.path(), pool,
        [&compiled](const PipelineBookEntry&) -> Status {
            compiled.fetch_add(1);
            return Status::Ok();
        },
        PreloadMemoryFacts{});
    SX_REQUIRE(run != nullptr);
    run->Wait();
    const PipelinePreloadStats stats = run->Stats();
    SX_REQUIRE(stats.entries == 0u);
    SX_REQUIRE(stats.unique == 0u);
    SX_REQUIRE(stats.preloaded == 0u);
    SX_REQUIRE(compiled.load() == 0);
}

// Issue #576 fix round 1 (B1): the preload rides a pool of its own, so a
// successful preload never answers the frame pool's compile for the same key
// (which would push the frame compile onto the title thread) and a failed
// preload never marks the key bad in the frame pool (which would make the
// frame's own creation fail without compiling). The frame's pooled flow for
// the key still builds the state on a worker, after both a successful and a
// failed preload of the same key.
void ThePreloadKeepsFramePoolKeysSeparate() {
    PipelineWorkerPool frame(2, 1000);
    auto make_entry = [](uint64_t key) {
        PipelineBookEntry entry;
        entry.key = key;
        entry.kind = "graphics";
        entry.shader_bytes = 64u;
        entry.vs_blob = PipelineBookShaderBlobName(key ^ 0x1111ull);
        return entry;
    };

    // 1. A preload of key A succeeds in the preload pool.
    std::vector<PipelineBookEntry> book_a{make_entry(0x8101ull)};
    std::atomic<int> preload_compiles{0};
    auto ok_run = PipelinePreloadRun::Start(
        book_a, frame,
        [&preload_compiles](const PipelineBookEntry&) -> Status {
            preload_compiles.fetch_add(1);
            return Status::Ok();
        });
    ok_run->Wait();
    SX_REQUIRE(preload_compiles.load() == 1);
    SX_REQUIRE(ok_run->Stats().preloaded == 1u);
    // The frame pool sees nothing of it: not done, not bad.
    SX_REQUIRE(!frame.IsDone(0x8101ull));
    SX_REQUIRE(!frame.IsBad(0x8101ull));
    // The frame's own pooled compile for key A is accepted, runs on the frame
    // pool and answers ready with its own result, so it is not pushed onto the
    // calling thread by the preload.
    std::atomic<int> frame_compiles{0};
    SX_REQUIRE(frame.Submit(0x8101ull, [&frame_compiles]() -> Status {
        frame_compiles.fetch_add(1);
        return Status::Ok();
    }));
    const PipelineAwaitResult ready_a = frame.Await(0x8101ull);
    SX_REQUIRE(ready_a.outcome == PipelineWait::kReady);
    SX_REQUIRE(frame_compiles.load() == 1);
    SX_REQUIRE(frame.IsDone(0x8101ull));
    SX_REQUIRE(!frame.IsBad(0x8101ull));

    // 2. A preload of key B fails in the preload pool.
    std::vector<PipelineBookEntry> book_b{make_entry(0x8102ull)};
    auto failed_run = PipelinePreloadRun::Start(
        book_b, frame,
        [](const PipelineBookEntry&) -> Status {
            return Status::Error(StatusCode::ShaderError, "synthetic lift failure");
        });
    failed_run->Wait();
    SX_REQUIRE(failed_run->Stats().refused == 1u);
    SX_REQUIRE(failed_run->Stats().preloaded == 0u);
    // The failed preload leaves the frame pool clean, so the frame's own
    // pooled compile for key B still runs and succeeds.
    SX_REQUIRE(!frame.IsBad(0x8102ull));
    SX_REQUIRE(!frame.IsDone(0x8102ull));
    SX_REQUIRE(frame.Submit(0x8102ull, [&frame_compiles]() -> Status {
        frame_compiles.fetch_add(1);
        return Status::Ok();
    }));
    const PipelineAwaitResult ready_b = frame.Await(0x8102ull);
    SX_REQUIRE(ready_b.outcome == PipelineWait::kReady);
    SX_REQUIRE(frame_compiles.load() == 2);
    SX_REQUIRE(frame.IsDone(0x8102ull));
    SX_REQUIRE(!frame.IsBad(0x8102ull));
}

// Issue #642: the shader-family pre-request. Three states sharing a vertex
// shader identity: the first submission queues the other two once each and
// never twice; a 65th family member is counted and dropped; a sibling already
// remembered bad is not queued; with the switch off nothing queues.
void TheFamilyPrefetchQueuesSiblingsOnce() {
    // The switch is exact 1, off for every other spelling and for unset.
    SX_REQUIRE(!PipelineFamilyPrefetchFromValue(nullptr));
    SX_REQUIRE(!PipelineFamilyPrefetchFromValue(""));
    SX_REQUIRE(!PipelineFamilyPrefetchFromValue("0"));
    SX_REQUIRE(!PipelineFamilyPrefetchFromValue("yes"));
    SX_REQUIRE(PipelineFamilyPrefetchFromValue("1"));

    // The standalone index: the book records graphics states under their vertex
    // digest, ignores a non-graphics record, and bounds a family at 64.
    {
        std::vector<PipelineBookEntry> book;
        for (uint64_t i = 0; i < 65; ++i) {
            PipelineBookEntry entry;
            entry.key = 0x642000ull + i;
            entry.kind = "graphics";
            entry.vs_digest = 0x642f00ull;
            book.push_back(entry);
        }
        PipelineBookEntry shader_record;
        shader_record.key = 0x642fff00ull;
        shader_record.kind = "shader";
        shader_record.vs_digest = 0x642f00ull;
        book.push_back(shader_record);
        PipelineFamilyIndex index;
        SX_REQUIRE(index.cap() == kMaxShaderFamilySiblings);
        SX_REQUIRE(index.RecordBook(book) == kMaxShaderFamilySiblings);
        SX_REQUIRE(index.FamilySize(0x642f00ull) == kMaxShaderFamilySiblings);
        SX_REQUIRE(index.pipeline_count() == kMaxShaderFamilySiblings);
        SX_REQUIRE(index.cap_spilled() == 1u);
        SX_REQUIRE(index.ShaderOf(0x642000ull) == 0x642f00ull);
        SX_REQUIRE(index.ShaderOf(0x642fff00ull) == 0u);
        const std::vector<uint64_t> siblings = index.Siblings(0x642f00ull, 0x642000ull);
        SX_REQUIRE(siblings.size() == kMaxShaderFamilySiblings - 1);
        for (uint64_t key : siblings) SX_REQUIRE(key != 0x642000ull);
    }

    // Three states sharing one shader identity: submitting one queues the two
    // siblings once each, and a second submission in the family queues nothing.
    {
        PipelineWorkerPool pool(2, 5000);
        pool.SetFamilyPrefetchArmed(true);
        SX_REQUIRE(pool.FamilyPrefetchArmed());
        const uint64_t identity = 0x6421a0ull;
        const uint64_t primary = 0x642101ull;
        const uint64_t sibling_one = 0x642102ull;
        const uint64_t sibling_two = 0x642103ull;
        SX_REQUIRE(pool.RecordFamily({primary, identity}));
        SX_REQUIRE(pool.RecordFamily({sibling_one, identity}));
        SX_REQUIRE(pool.RecordFamily({sibling_two, identity}));
        // A duplicate record is ignored and moves no counter.
        SX_REQUIRE(!pool.RecordFamily({primary, identity}));
        std::mutex calls_mutex;
        std::unordered_map<uint64_t, int> sibling_calls;
        const PipelineWorkerPool::FamilyCompileFactory factory =
            [&calls_mutex, &sibling_calls](uint64_t sibling_key)
            -> PipelineWorkerPool::Compile {
            return [&calls_mutex, &sibling_calls, sibling_key]() -> Status {
                std::lock_guard<std::mutex> lock(calls_mutex);
                ++sibling_calls[sibling_key];
                return Status::Ok();
            };
        };
        std::atomic<int> primary_calls{0};
        SX_REQUIRE(pool.SubmitWithFamily(primary,
                                         [&primary_calls]() -> Status {
                                             primary_calls.fetch_add(1);
                                             return Status::Ok();
                                         },
                                         factory));
        pool.Drain();
        PipelinePoolStats stats = pool.Stats();
        SX_REQUIRE(primary_calls.load() == 1);
        SX_REQUIRE(stats.family_hits == 1u);
        SX_REQUIRE(stats.family_queued == 2u);
        SX_REQUIRE(stats.family_queue_refused == 0u);
        SX_REQUIRE(stats.family_cap_spilled == 0u);
        SX_REQUIRE(stats.submitted == 3u);
        SX_REQUIRE(stats.compiled == 3u);
        SX_REQUIRE(pool.IsDone(primary));
        // The sibling lift jobs sit in their own job-key namespace, so they do
        // not stand in for the states' own pooled compiles.
        SX_REQUIRE(!pool.IsDone(sibling_one));
        SX_REQUIRE(!pool.IsDone(sibling_two));
        {
            std::lock_guard<std::mutex> lock(calls_mutex);
            SX_REQUIRE(sibling_calls.size() == 2u);
            SX_REQUIRE(sibling_calls[sibling_one] == 1);
            SX_REQUIRE(sibling_calls[sibling_two] == 1);
        }
        // A second submission in the same family (even a fresh key added to
        // it) queues nothing again.
        const uint64_t late_sibling = 0x642104ull;
        SX_REQUIRE(pool.RecordFamily({late_sibling, identity}));
        std::atomic<int> late_calls{0};
        SX_REQUIRE(pool.SubmitWithFamily(late_sibling,
                                         [&late_calls]() -> Status {
                                             late_calls.fetch_add(1);
                                             return Status::Ok();
                                         },
                                         factory));
        pool.Drain();
        stats = pool.Stats();
        SX_REQUIRE(late_calls.load() == 1);
        SX_REQUIRE(stats.family_hits == 1u);
        SX_REQUIRE(stats.family_queued == 2u);
        {
            std::lock_guard<std::mutex> lock(calls_mutex);
            SX_REQUIRE(sibling_calls.size() == 2u);
        }
    }

    // The 65th member of one family is counted and dropped, and never queued.
    {
        PipelineWorkerPool pool(1, 5000);
        pool.SetFamilyPrefetchArmed(true);
        const uint64_t identity = 0x6422a0ull;
        uint64_t dropped_key = 0;
        for (uint64_t i = 0; i < 65; ++i) {
            const uint64_t key = 0x642200ull + i;
            if (!pool.RecordFamily({key, identity})) dropped_key = key;
        }
        SX_REQUIRE(dropped_key == 0x642240ull);
        std::atomic<int> factory_calls{0};
        const uint64_t primary = 0x642200ull;
        SX_REQUIRE(pool.SubmitWithFamily(
            primary, []() -> Status { return Status::Ok(); },
            [&factory_calls](uint64_t) -> PipelineWorkerPool::Compile {
                return [&factory_calls]() -> Status {
                    factory_calls.fetch_add(1);
                    return Status::Ok();
                };
            }));
        pool.Drain();
        const PipelinePoolStats stats = pool.Stats();
        SX_REQUIRE(stats.family_cap_spilled == 1u);
        SX_REQUIRE(stats.family_hits == 1u);
        SX_REQUIRE(stats.family_queued == kMaxShaderFamilySiblings - 1);
        SX_REQUIRE(factory_calls.load() == static_cast<int>(kMaxShaderFamilySiblings - 1));
        SX_REQUIRE(!pool.IsDone(dropped_key));
    }

    // A sibling already bad in the journal is not queued; the clean sibling is.
    {
        TempDirectory temp("bw-family-journal");
        const std::string journal = temp.child("pipeline-journal.txt");
        const uint64_t identity = 0x6423a0ull;
        const uint64_t primary = 0x642301ull;
        const uint64_t bad_sibling = 0x642302ull;
        const uint64_t good_sibling = 0x642303ull;
        {
            PipelineWorkerPool writer(1, 100);
            writer.MarkBad(bad_sibling);
            SX_REQUIRE(writer.SaveJournal(journal));
        }
        PipelineWorkerPool pool(1, 5000);
        SX_REQUIRE(pool.LoadJournal(journal));
        pool.SetFamilyPrefetchArmed(true);
        SX_REQUIRE(pool.IsBad(bad_sibling));
        SX_REQUIRE(pool.RecordFamily({primary, identity}));
        SX_REQUIRE(pool.RecordFamily({bad_sibling, identity}));
        SX_REQUIRE(pool.RecordFamily({good_sibling, identity}));
        std::atomic<int> bad_compile_calls{0};
        std::atomic<int> good_compile_calls{0};
        const PipelineWorkerPool::FamilyCompileFactory factory =
            [&bad_compile_calls, &good_compile_calls, bad_sibling, good_sibling](
                uint64_t sibling_key) -> PipelineWorkerPool::Compile {
            if (sibling_key == bad_sibling) {
                return [&bad_compile_calls]() -> Status {
                    bad_compile_calls.fetch_add(1);
                    return Status::Ok();
                };
            }
            if (sibling_key == good_sibling) {
                return [&good_compile_calls]() -> Status {
                    good_compile_calls.fetch_add(1);
                    return Status::Ok();
                };
            }
            return {};
        };
        SX_REQUIRE(pool.SubmitWithFamily(
            primary, []() -> Status { return Status::Ok(); }, factory));
        pool.Drain();
        const PipelinePoolStats stats = pool.Stats();
        SX_REQUIRE(stats.family_hits == 1u);
        SX_REQUIRE(stats.family_queued == 1u);
        SX_REQUIRE(stats.family_queue_refused == 1u);
        SX_REQUIRE(bad_compile_calls.load() == 0);
        SX_REQUIRE(good_compile_calls.load() == 1);
        SX_REQUIRE(!pool.IsDone(bad_sibling));
        // The lift job does not occupy the manifest key of the good sibling.
        SX_REQUIRE(!pool.IsDone(good_sibling));
    }

    // With the switch off the same submission queues nothing and moves no
    // family counter.
    {
        PipelineWorkerPool pool(1, 5000);
        SX_REQUIRE(!pool.FamilyPrefetchArmed());
        const uint64_t identity = 0x6424a0ull;
        const uint64_t primary = 0x642401ull;
        const uint64_t sibling_one = 0x642402ull;
        const uint64_t sibling_two = 0x642403ull;
        SX_REQUIRE(pool.RecordFamily({primary, identity}));
        SX_REQUIRE(pool.RecordFamily({sibling_one, identity}));
        SX_REQUIRE(pool.RecordFamily({sibling_two, identity}));
        std::atomic<int> factory_calls{0};
        const PipelineWorkerPool::FamilyCompileFactory factory =
            [&factory_calls](uint64_t) -> PipelineWorkerPool::Compile {
            return [&factory_calls]() -> Status {
                factory_calls.fetch_add(1);
                return Status::Ok();
            };
        };
        SX_REQUIRE(pool.SubmitWithFamily(
            primary, []() -> Status { return Status::Ok(); }, factory));
        pool.Drain();
        const PipelinePoolStats stats = pool.Stats();
        SX_REQUIRE(factory_calls.load() == 0);
        SX_REQUIRE(stats.family_hits == 0u);
        SX_REQUIRE(stats.family_queued == 0u);
        SX_REQUIRE(stats.family_queue_refused == 0u);
        SX_REQUIRE(stats.submitted == 1u);
        SX_REQUIRE(stats.compiled == 1u);
        SX_REQUIRE(pool.IsDone(primary));
        SX_REQUIRE(!pool.IsDone(sibling_one));
        SX_REQUIRE(!pool.IsDone(sibling_two));
    }
}

// Issue #642: a pre-requested sibling's lift job must not hold the sibling's
// own manifest pipeline key. After the lift job has finished, the state's own
// submission is accepted and its compile runs once on a pool worker instead of
// being refused and falling back to the calling thread.
void AFamilySiblingIsCompiledByThePoolAfterItsLiftJob() {
    PipelineWorkerPool pool(1, 5000);
    pool.SetFamilyPrefetchArmed(true);
    const uint64_t identity = 0x6425a0ull;
    const uint64_t primary = 0x642501ull;
    const uint64_t sibling = 0x642502ull;
    SX_REQUIRE(pool.RecordFamily({primary, identity}));
    SX_REQUIRE(pool.RecordFamily({sibling, identity}));
    std::atomic<int> lift_calls{0};
    std::atomic<int> lift_on_worker{0};
    const PipelineWorkerPool::FamilyCompileFactory factory =
        [&lift_calls, &lift_on_worker, sibling](uint64_t sibling_key)
        -> PipelineWorkerPool::Compile {
        if (sibling_key != sibling) return {};
        return [&lift_calls, &lift_on_worker]() -> Status {
            lift_calls.fetch_add(1);
            if (OnPipelineWorkerThread()) lift_on_worker.fetch_add(1);
            return Status::Ok();
        };
    };
    SX_REQUIRE(pool.SubmitWithFamily(
        primary, []() -> Status { return Status::Ok(); }, factory));
    pool.Drain();
    SX_REQUIRE(lift_calls.load() == 1);
    SX_REQUIRE(lift_on_worker.load() == 1);
    std::atomic<int> real_calls{0};
    std::atomic<int> real_on_worker{0};
    SX_REQUIRE(pool.SubmitWithFamily(
        sibling,
        [&real_calls, &real_on_worker]() -> Status {
            real_calls.fetch_add(1);
            if (OnPipelineWorkerThread()) real_on_worker.fetch_add(1);
            return Status::Ok();
        },
        factory));
    const PipelineAwaitResult awaited = pool.Await(sibling);
    SX_REQUIRE(awaited.outcome == PipelineWait::kReady);
    SX_REQUIRE(real_calls.load() == 1);
    SX_REQUIRE(real_on_worker.load() == 1);
    SX_REQUIRE(pool.IsDone(sibling));
    const PipelinePoolStats stats = pool.Stats();
    SX_REQUIRE(stats.family_hits == 1u);
    SX_REQUIRE(stats.family_queued == 1u);
    SX_REQUIRE(stats.family_queue_refused == 0u);
    SX_REQUIRE(stats.submitted == 3u);
    SX_REQUIRE(stats.compiled == 3u);
}

// Issue #642: a sibling lift compile captures its device's lift cache through a
// shared pointer. The pool keeps a queued or running compile alive after the
// submitter drops its own reference, and releases it once the job finishes.
void AQueuedFamilyLiftJobKeepsItsCacheAlive() {
    PipelineWorkerPool pool(1, 5000);
    pool.SetFamilyPrefetchArmed(true);
    const uint64_t identity = 0x6426a0ull;
    const uint64_t primary = 0x642601ull;
    const uint64_t sibling = 0x642602ull;
    SX_REQUIRE(pool.RecordFamily({primary, identity}));
    SX_REQUIRE(pool.RecordFamily({sibling, identity}));
    auto cache = std::make_shared<int>(0x642);
    std::weak_ptr<int> watch = cache;
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    {
        const PipelineWorkerPool::FamilyCompileFactory factory =
            [cache, &entered, &release, sibling](uint64_t sibling_key)
            -> PipelineWorkerPool::Compile {
            if (sibling_key != sibling) return {};
            return [cache, &entered, &release]() -> Status {
                (void)cache;
                entered.store(true);
                while (!release.load()) SleepMicros(100);
                return Status::Ok();
            };
        };
        SX_REQUIRE(pool.SubmitWithFamily(
            primary, []() -> Status { return Status::Ok(); }, factory));
    }
    // The factory is gone; only the pool's queued job holds the capture now.
    cache.reset();
    for (int i = 0; i < 500 && !entered.load(); ++i) SleepMicros(100);
    SX_REQUIRE(entered.load());
    SX_REQUIRE(!watch.expired());
    release.store(true);
    pool.Drain();
    SX_REQUIRE(watch.expired());
}

#if defined(_WIN32)
std::vector<uint8_t> MakeTestRootSignatureBytes() {
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 0;
    desc.pParameters = nullptr;
    desc.NumStaticSamplers = 0;
    desc.pStaticSamplers = nullptr;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr =
        D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    SX_REQUIRE(SUCCEEDED(hr) && blob != nullptr);
    std::vector<uint8_t> bytes(static_cast<const uint8_t*>(blob->GetBufferPointer()),
                               static_cast<const uint8_t*>(blob->GetBufferPointer()) +
                                   blob->GetBufferSize());
    blob->Release();
    if (errors != nullptr) errors->Release();
    return bytes;
}
#else
std::vector<uint8_t> MakeTestRootSignatureBytes() {
    return {0x44, 0x58, 0x42, 0x43, 1, 0, 0, 0};
}
#endif

// Issue #1107: the pipeline book header identity decides what a preload does.
// A matching header admits the compute entry and builds its host compute PSO
// through the preload sink when the entry carries the full description and the
// certificate matches; a header naming another driver, adapter or lifting ABI
// refuses every entry with the identity_refused counter and builds nothing; a
// record with no header line is lifted as before and builds no host PSO.
void ThePreloadChecksTheBookIdentityAndBuildsComputeHostPso() {
    SX_REQUIRE(std::string(PipelinePreloadIdentityName(PipelinePreloadIdentity::kUnchecked)) ==
               "unchecked");
    SX_REQUIRE(std::string(PipelinePreloadIdentityName(PipelinePreloadIdentity::kMatched)) ==
               "matched");
    SX_REQUIRE(std::string(PipelinePreloadIdentityName(PipelinePreloadIdentity::kMismatch)) ==
               "mismatch");
    SX_REQUIRE(PipelineBookCurrentLiftAbiVersion() != 0u);

    const std::vector<uint8_t> root_sig = MakeTestRootSignatureBytes();
    PipelineBookHostIdentity host;
    host.adapter_description_hash = PipelineBookAdapterDescriptionHash("Blackwall Software Adapter");
    host.vendor_id = 0x1414u;
    host.device_id = 0x008cu;
    host.driver_version = 0x0123456789abcdefull;
    SX_REQUIRE(host.Known());
    SX_REQUIRE(host.lift_abi_version == PipelineBookCurrentLiftAbiVersion());

    constexpr uint64_t kCertLift = 0xC1C1ull;
    constexpr uint64_t kCertIr = 0x1212ull;
    auto write_book = [&root_sig](const std::string& dir, uint64_t key,
                                  const PipelineBookHostIdentity* header, uint64_t cert_lift,
                                  uint64_t cert_ir) {
        const std::vector<uint8_t> shader = {'b', 'w', 'c', 's'};
        const uint64_t rs_digest = blackwall::HashShaderBytes(root_sig.data(), root_sig.size());
        return RecordComputePipelineBookEntry(
            dir, key, shader, blackwall::HashShaderBytes(shader.data(), shader.size()),
            static_cast<uint64_t>(shader.size()), rs_digest, root_sig, header, cert_lift, cert_ir);
    };

    // A matching header admits the state, lifts it and builds its host PSO.
    {
        TempDirectory temp("bw-preload-host-match");
        const std::string dir = temp.path();
        SX_REQUIRE(write_book(dir, 0x1107ull, &host, kCertLift, kCertIr));
        SX_REQUIRE(EvaluatePipelineBookIdentity(dir, host) == PipelinePreloadIdentity::kMatched);
        PipelineWorkerPool frame(2, 100);
        std::atomic<int> builds{0};
        PipelinePreloadSink sink;
        sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
        sink.build_host_pso = [&builds](const PipelineBookEntry& entry) -> Status {
            if (!entry.HasComputeHostPsoDescription()) {
                return Status::Error(StatusCode::InvalidArgument, "description missing");
            }
            if (entry.lift_options_digest != kCertLift || entry.shader_ir_digest != kCertIr) {
                return Status::Error(StatusCode::ShaderError, "certificate mismatch");
            }
            builds.fetch_add(1);
            return Status::Ok();
        };
        auto run = StartPipelineBookPreload(dir, frame, sink, PreloadMemoryFacts{}, host, 2);
        SX_REQUIRE(run != nullptr);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.entries == 1u);
        SX_REQUIRE(stats.unique == 1u);
        SX_REQUIRE(stats.admitted == 1u);
        SX_REQUIRE(stats.submitted == 1u);
        SX_REQUIRE(stats.preloaded == 1u);
        SX_REQUIRE(stats.identity_refused == 0u);
        SX_REQUIRE(stats.host_pso_built == 1u);
        SX_REQUIRE(builds.load() == 1);
    }

    // Another driver, adapter or lifting ABI refuses every entry first.
    {
        TempDirectory temp("bw-preload-host-mismatch");
        const std::string dir = temp.path();
        SX_REQUIRE(write_book(dir, 0x1108ull, &host, kCertLift, kCertIr));
        PipelineBookHostIdentity other = host;
        other.driver_version ^= 0x1ull;
        SX_REQUIRE(EvaluatePipelineBookIdentity(dir, other) ==
                   PipelinePreloadIdentity::kMismatch);
        PipelineBookHostIdentity other_abi = host;
        other_abi.lift_abi_version = host.lift_abi_version + 1u;
        SX_REQUIRE(EvaluatePipelineBookIdentity(dir, other_abi) ==
                   PipelinePreloadIdentity::kMismatch);
        PipelineWorkerPool frame(2, 100);
        std::atomic<int> builds{0};
        std::atomic<int> lifts{0};
        PipelinePreloadSink sink;
        sink.compile = [&lifts](const PipelineBookEntry&) {
            lifts.fetch_add(1);
            return Status::Ok();
        };
        sink.build_host_pso = [&builds](const PipelineBookEntry&) {
            builds.fetch_add(1);
            return Status::Ok();
        };
        auto run = StartPipelineBookPreload(dir, frame, sink, PreloadMemoryFacts{}, other, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.unique == 1u);
        SX_REQUIRE(stats.admitted == 0u);
        SX_REQUIRE(stats.submitted == 0u);
        SX_REQUIRE(stats.preloaded == 0u);
        SX_REQUIRE(stats.refused == 1u);
        SX_REQUIRE(stats.identity_refused == 1u);
        SX_REQUIRE(stats.host_pso_built == 0u);
        SX_REQUIRE(lifts.load() == 0);
        SX_REQUIRE(builds.load() == 0);
    }

    // A matching identity with another certificate lifts but builds nothing.
    {
        TempDirectory temp("bw-preload-cert-mismatch");
        const std::string dir = temp.path();
        SX_REQUIRE(write_book(dir, 0x1109ull, &host, kCertLift ^ 0x5ull, kCertIr));
        PipelineWorkerPool frame(2, 100);
        std::atomic<int> builds{0};
        PipelinePreloadSink sink;
        sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
        sink.build_host_pso = [&builds](const PipelineBookEntry& entry) -> Status {
            builds.fetch_add(1);
            if (entry.lift_options_digest != kCertLift || entry.shader_ir_digest != kCertIr) {
                return Status::Error(StatusCode::ShaderError, "certificate mismatch");
            }
            return Status::Ok();
        };
        auto run = StartPipelineBookPreload(dir, frame, sink, PreloadMemoryFacts{}, host, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.admitted == 1u);
        SX_REQUIRE(stats.preloaded == 1u);
        SX_REQUIRE(stats.identity_refused == 0u);
        SX_REQUIRE(stats.host_pso_built == 0u);
        SX_REQUIRE(builds.load() == 1);
    }

    // An older book with no header line is lifted as before and builds nothing.
    {
        TempDirectory temp("bw-preload-no-header");
        const std::string dir = temp.path();
        SX_REQUIRE(write_book(dir, 0x110aull, nullptr, kCertLift, kCertIr));
        SX_REQUIRE(EvaluatePipelineBookIdentity(dir, host) ==
                   PipelinePreloadIdentity::kUnchecked);
        PipelineWorkerPool frame(2, 100);
        std::atomic<int> builds{0};
        PipelinePreloadSink sink;
        sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
        sink.build_host_pso = [&builds](const PipelineBookEntry&) {
            builds.fetch_add(1);
            return Status::Ok();
        };
        auto run = StartPipelineBookPreload(dir, frame, sink, PreloadMemoryFacts{}, host, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.admitted == 1u);
        SX_REQUIRE(stats.preloaded == 1u);
        SX_REQUIRE(stats.identity_refused == 0u);
        SX_REQUIRE(stats.host_pso_built == 0u);
        SX_REQUIRE(builds.load() == 0);
    }

#if defined(_WIN32)
    // The software-adapter half: a real host compute PSO is built on a WARP
    // device at device creation through the preload sink when the identity and
    // the certificate match, and no PSO is built when the identity differs.
    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter* warp_adapter = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12RootSignature* native_rs = nullptr;
    ID3DBlob* cs_blob = nullptr;
    ID3DBlob* cs_errors = nullptr;
    const auto release_warp = [&]() {
        if (native_rs != nullptr) native_rs->Release();
        if (cs_blob != nullptr) cs_blob->Release();
        if (cs_errors != nullptr) cs_errors->Release();
        if (device != nullptr) device->Release();
        if (warp_adapter != nullptr) warp_adapter->Release();
        if (factory != nullptr) factory->Release();
    };
    const auto skip_warp = [&](const std::string& reason) {
        release_warp();
        blackwall::test::ReportSkippedPart("test_d3d12_pipeline_worker_pool",
                                           "WARP compute host PSO build", reason);
        blackwall::test::ReportSkipSummary("test_d3d12_pipeline_worker_pool", 4, 1);
    };
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || factory == nullptr) {
        skip_warp("no DXGI factory");
        return;
    }
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp_adapter))) || warp_adapter == nullptr) {
        skip_warp("no WARP adapter");
        return;
    }
    HRESULT device_hr = D3D12CreateDevice(warp_adapter, D3D_FEATURE_LEVEL_12_0,
                                          IID_PPV_ARGS(&device));
    if (FAILED(device_hr) || device == nullptr) {
        device_hr = D3D12CreateDevice(warp_adapter, D3D_FEATURE_LEVEL_11_0,
                                      IID_PPV_ARGS(&device));
    }
    if (FAILED(device_hr) || device == nullptr) {
        skip_warp("WARP device creation failed");
        return;
    }
    static const char kHlsl[] = "[numthreads(1,1,1)] void main() {}";
    if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0",
                          0, 0, &cs_blob, &cs_errors)) ||
        cs_blob == nullptr) {
        skip_warp("compute shader compile failed");
        return;
    }
    if (FAILED(device->CreateRootSignature(0, root_sig.data(), root_sig.size(),
                                           IID_PPV_ARGS(&native_rs))) ||
        native_rs == nullptr) {
        skip_warp("root signature creation failed");
        return;
    }

    TempDirectory temp("bw-preload-host-warp");
    const std::string dir = temp.path();
    SX_REQUIRE(write_book(dir, 0x110bull, &host, kCertLift, kCertIr));
    PipelineWorkerPool frame(2, 100);
    std::atomic<int> warp_builds{0};
    std::atomic<int> warp_failures{0};
    PipelinePreloadSink warp_sink;
    warp_sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
    warp_sink.build_host_pso = [&](const PipelineBookEntry& entry) -> Status {
        if (entry.lift_options_digest != kCertLift || entry.shader_ir_digest != kCertIr) {
            return Status::Error(StatusCode::ShaderError, "certificate mismatch");
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = native_rs;
        desc.CS.pShaderBytecode = cs_blob->GetBufferPointer();
        desc.CS.BytecodeLength = cs_blob->GetBufferSize();
        ID3D12PipelineState* pso = nullptr;
        const HRESULT hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso));
        if (FAILED(hr) || pso == nullptr) {
            warp_failures.fetch_add(1);
            return Status::Error(StatusCode::DeviceError,
                                 "WARP compute host PSO creation refused");
        }
        pso->Release();
        warp_builds.fetch_add(1);
        return Status::Ok();
    };
    {
        auto run = StartPipelineBookPreload(dir, frame, warp_sink, PreloadMemoryFacts{}, host, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.admitted == 1u);
        SX_REQUIRE(stats.preloaded == 1u);
        SX_REQUIRE(stats.identity_refused == 0u);
        SX_REQUIRE(stats.host_pso_built == 1u);
        SX_REQUIRE(warp_builds.load() == 1);
        SX_REQUIRE(warp_failures.load() == 0);
    }
    {
        PipelineBookHostIdentity other = host;
        other.vendor_id ^= 0x1u;
        auto run = StartPipelineBookPreload(dir, frame, warp_sink, PreloadMemoryFacts{}, other, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.identity_refused == 1u);
        SX_REQUIRE(stats.host_pso_built == 0u);
        SX_REQUIRE(warp_builds.load() == 1);
        SX_REQUIRE(warp_failures.load() == 0);
    }
    release_warp();
#endif
}

// Issue #1149: a complete graphics entry with a matching host header builds the
// host graphics state at device creation and registers it under the book key; a
// header naming another host refuses the entry and increments identity_refused
// instead of building; an entry without the full state description stays
// lift-only and leaves the counters unchanged.
void ThePreloadBuildsGraphicsHostPso() {
    const std::vector<uint8_t> root_sig = MakeTestRootSignatureBytes();
    PipelineBookHostIdentity host;
    host.adapter_description_hash = PipelineBookAdapterDescriptionHash("Blackwall Software Adapter");
    host.vendor_id = 0x1414u;
    host.device_id = 0x008cu;
    host.driver_version = 0x0123456789abcdefull;
    constexpr uint64_t kGraphicsLift = 0xC1C2ull;
    constexpr uint64_t kGraphicsIr = 0x1213ull;

    auto write_graphics_book = [&root_sig, kGraphicsLift, kGraphicsIr](
                                   const std::string& dir, uint64_t key,
                                   const PipelineBookHostIdentity* header, bool full_shape,
                                   const std::vector<uint32_t>* blend_words = nullptr,
                                   const std::vector<uint32_t>* input_layout_words = nullptr,
                                   bool tamper_blend_digest = false) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::vector<uint8_t> vs = {'g', 'v', 's', '1'};
        const std::vector<uint8_t> ps = {'g', 'p', 's', '1'};
        const auto write = [&dir](const std::string& name, const std::vector<uint8_t>& bytes) {
            std::ofstream out(std::filesystem::path(dir) / name,
                              std::ios::binary | std::ios::trunc);
            if (!out) return false;
            out.write(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
            return out.good();
        };
        PipelineBookEntry entry;
        entry.key = key;
        entry.kind = "graphics";
        entry.vs_digest = blackwall::HashShaderBytes(vs.data(), vs.size());
        entry.ps_digest = blackwall::HashShaderBytes(ps.data(), ps.size());
        entry.vs_blob = PipelineBookShaderBlobName(entry.vs_digest);
        entry.ps_blob = PipelineBookShaderBlobName(entry.ps_digest);
        if (!write(entry.vs_blob, vs) || !write(entry.ps_blob, ps)) return false;
        entry.root_signature_digest =
            blackwall::HashShaderBytes(root_sig.data(), root_sig.size());
        entry.rs_blob = PipelineBookRootSignatureBlobName(entry.root_signature_digest);
        if (!write(entry.rs_blob, root_sig)) return false;
        entry.shader_bytes = 128u;
        entry.rtv_format = 28u;
        entry.sample_count = 1u;
        entry.lift_options_digest = kGraphicsLift;
        entry.shader_ir_digest = kGraphicsIr;
        if (full_shape) {
            entry.topology = 3u;
            entry.sample_mask = 0xffffffffu;
            entry.dsv_format = 45u;
            if (blend_words != nullptr) {
                // Issue #1197: a non-canonical blend and input layout recorded
                // as flattened block words beside their digests.
                entry.blend_words = *blend_words;
                entry.blend_state_hash = PipelineBookStateShapeDigest(
                    entry.blend_words.data(), entry.blend_words.size());
                entry.rasterizer_words = std::vector<uint32_t>{0u, 1u, 0u, 0u, 0u, 0u, 1u,
                                                               0u, 0u, 0u, 0u};
                entry.rasterizer_state_hash = PipelineBookStateShapeDigest(
                    entry.rasterizer_words.data(), entry.rasterizer_words.size());
                entry.depth_stencil_words.assign(14u, 0u);
                entry.depth_stencil_state_hash = PipelineBookStateShapeDigest(
                    entry.depth_stencil_words.data(), entry.depth_stencil_words.size());
                const std::vector<uint32_t> empty_layout{0u};
                entry.input_layout_words =
                    input_layout_words != nullptr ? *input_layout_words : empty_layout;
                entry.input_layout_hash = PipelineBookStateShapeDigest(
                    entry.input_layout_words.data(), entry.input_layout_words.size());
                if (tamper_blend_digest) entry.blend_state_hash ^= 0x1ull;
            } else {
                entry.blend_state_hash = 0x1111ull;
                entry.rasterizer_state_hash = 0x2222ull;
                entry.depth_stencil_state_hash = 0x3333ull;
                entry.input_layout_hash = 0x4444ull;
            }
        }
        const std::string book_path =
            (std::filesystem::path(dir) / std::string(kPipelineBookFileName)).string();
        if (header != nullptr) EnsurePipelineBookHeader(book_path, PipelineBookHeader{*header});
        return AppendPipelineBook(book_path, entry);
    };

    // A complete graphics entry with a matching header builds the host state
    // under the book key and counts it in host_pso_built.
    {
        TempDirectory temp("bw-preload-graphics-match");
        const std::string dir = temp.path();
        constexpr uint64_t kKey = 0x1149ull;
        SX_REQUIRE(write_graphics_book(dir, kKey, &host, true));
        SX_REQUIRE(EvaluatePipelineBookIdentity(dir, host) == PipelinePreloadIdentity::kMatched);
        const std::vector<PipelineBookEntry> entries =
            ReadPipelineBook((std::filesystem::path(dir) / std::string(kPipelineBookFileName))
                                 .string());
        SX_REQUIRE(entries.size() == 1u);
        SX_REQUIRE(entries[0].HasGraphicsHostPsoDescription());
        SX_REQUIRE(!entries[0].HasComputeHostPsoDescription());
        SX_REQUIRE(entries[0].topology == 3u);
        SX_REQUIRE(entries[0].sample_mask == 0xffffffffu);
        SX_REQUIRE(entries[0].dsv_format == 45u);
        SX_REQUIRE(entries[0].blend_state_hash == 0x1111ull);
        SX_REQUIRE(entries[0].input_layout_hash == 0x4444ull);
        PipelineWorkerPool frame(2, 100);
        std::atomic<int> builds{0};
        std::atomic<uint64_t> built_key{0};
        PipelinePreloadSink sink;
        sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
        sink.build_host_pso = [&builds, &built_key](const PipelineBookEntry& entry) -> Status {
            if (!entry.HasGraphicsHostPsoDescription()) {
                return Status::Error(StatusCode::InvalidArgument, "description missing");
            }
            built_key.store(entry.key);
            builds.fetch_add(1);
            return Status::Ok();
        };
        auto run = StartPipelineBookPreload(dir, frame, sink, PreloadMemoryFacts{}, host, 2);
        SX_REQUIRE(run != nullptr);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.entries == 1u);
        SX_REQUIRE(stats.unique == 1u);
        SX_REQUIRE(stats.admitted == 1u);
        SX_REQUIRE(stats.submitted == 1u);
        SX_REQUIRE(stats.preloaded == 1u);
        SX_REQUIRE(stats.identity_refused == 0u);
        SX_REQUIRE(stats.host_pso_built == 1u);
        SX_REQUIRE(stats.host_pso_refused == 0u);
        SX_REQUIRE(builds.load() == 1);
        SX_REQUIRE(built_key.load() == kKey);
    }

    // A header naming another host refuses the graphics entry and builds
    // nothing.
    {
        TempDirectory temp("bw-preload-graphics-mismatch");
        const std::string dir = temp.path();
        SX_REQUIRE(write_graphics_book(dir, 0x114aull, &host, true));
        PipelineBookHostIdentity other = host;
        other.device_id ^= 0x1u;
        SX_REQUIRE(EvaluatePipelineBookIdentity(dir, other) ==
                   PipelinePreloadIdentity::kMismatch);
        PipelineWorkerPool frame(2, 100);
        std::atomic<int> builds{0};
        PipelinePreloadSink sink;
        sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
        sink.build_host_pso = [&builds](const PipelineBookEntry&) {
            builds.fetch_add(1);
            return Status::Ok();
        };
        auto run = StartPipelineBookPreload(dir, frame, sink, PreloadMemoryFacts{}, other, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.unique == 1u);
        SX_REQUIRE(stats.admitted == 0u);
        SX_REQUIRE(stats.submitted == 0u);
        SX_REQUIRE(stats.preloaded == 0u);
        SX_REQUIRE(stats.refused == 1u);
        SX_REQUIRE(stats.identity_refused == 1u);
        SX_REQUIRE(stats.host_pso_built == 0u);
        SX_REQUIRE(stats.host_pso_refused == 0u);
        SX_REQUIRE(builds.load() == 0);
    }

    // An entry without the full state description stays lift-only and leaves
    // the counters unchanged.
    {
        TempDirectory temp("bw-preload-graphics-partial");
        const std::string dir = temp.path();
        SX_REQUIRE(write_graphics_book(dir, 0x114bull, &host, false));
        const std::vector<PipelineBookEntry> entries =
            ReadPipelineBook((std::filesystem::path(dir) / std::string(kPipelineBookFileName))
                                 .string());
        SX_REQUIRE(entries.size() == 1u);
        SX_REQUIRE(!entries[0].HasStateShape());
        SX_REQUIRE(!entries[0].HasGraphicsHostPsoDescription());
        PipelineWorkerPool frame(2, 100);
        std::atomic<int> builds{0};
        PipelinePreloadSink sink;
        sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
        sink.build_host_pso = [&builds](const PipelineBookEntry&) {
            builds.fetch_add(1);
            return Status::Ok();
        };
        auto run = StartPipelineBookPreload(dir, frame, sink, PreloadMemoryFacts{}, host, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.admitted == 1u);
        SX_REQUIRE(stats.preloaded == 1u);
        SX_REQUIRE(stats.identity_refused == 0u);
        SX_REQUIRE(stats.host_pso_built == 0u);
        SX_REQUIRE(stats.host_pso_refused == 0u);
        // Issue #1197: the partial description is counted, not silent.
        SX_REQUIRE(stats.host_pso_partial_refused == 1u);
        SX_REQUIRE(builds.load() == 0);
    }

    // Issue #1197: a non-canonical blend and input layout recorded as block
    // words builds under the book key; the block digests verify against the
    // rebuilt description and the canonical counters are unchanged.
    {
        TempDirectory temp("bw-preload-graphics-noncanonical");
        const std::string dir = temp.path();
        std::vector<uint32_t> blend_words(82u, 0u);
        blend_words[2] = 1u;    // BlendEnable
        blend_words[4] = 5u;    // SrcBlend = SRC_ALPHA
        blend_words[5] = 6u;    // DestBlend = INV_SRC_ALPHA
        blend_words[6] = 1u;    // BlendOp = ADD
        blend_words[7] = 2u;    // SrcBlendAlpha = ONE
        blend_words[8] = 1u;    // DestBlendAlpha = ZERO
        blend_words[9] = 1u;    // BlendOpAlpha = ADD
        blend_words[11] = 0xfu; // RenderTargetWriteMask
        const std::vector<uint32_t> layout_words = {
            1u, 'P', 'O', 'S', 'I', 'T', 'I', 'O', 'N', 0u, 0u, 6u, 0u, 0u, 0u, 0u};
        SX_REQUIRE(write_graphics_book(dir, 0x114eull, &host, true, &blend_words,
                                       &layout_words, false));
        const std::vector<PipelineBookEntry> entries =
            ReadPipelineBook((std::filesystem::path(dir) / std::string(kPipelineBookFileName))
                                 .string());
        SX_REQUIRE(entries.size() == 1u);
        SX_REQUIRE(entries[0].HasGraphicsHostPsoDescription());
        SX_REQUIRE(entries[0].blend_words == blend_words);
        SX_REQUIRE(entries[0].input_layout_words == layout_words);
        PipelineWorkerPool frame(2, 100);
        std::atomic<int> builds{0};
        std::atomic<uint64_t> built_key{0};
        PipelinePreloadSink sink;
        sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
        sink.build_host_pso = [&builds, &built_key](const PipelineBookEntry& entry) -> Status {
            if (entry.blend_words.size() != 82u || entry.input_layout_words.size() != 16u ||
                entry.rasterizer_words.size() != 11u || entry.depth_stencil_words.size() != 14u) {
                return Status::Error(StatusCode::InvalidArgument, "block words missing");
            }
            const uint64_t blend = PipelineBookStateShapeDigest(entry.blend_words.data(),
                                                                entry.blend_words.size());
            const uint64_t raster = PipelineBookStateShapeDigest(entry.rasterizer_words.data(),
                                                                 entry.rasterizer_words.size());
            const uint64_t depth = PipelineBookStateShapeDigest(entry.depth_stencil_words.data(),
                                                                entry.depth_stencil_words.size());
            const uint64_t layout = PipelineBookStateShapeDigest(
                entry.input_layout_words.data(), entry.input_layout_words.size());
            if (blend != entry.blend_state_hash || raster != entry.rasterizer_state_hash ||
                depth != entry.depth_stencil_state_hash || layout != entry.input_layout_hash) {
                return Status::Error(StatusCode::ShaderError, "block digest mismatch");
            }
            built_key.store(entry.key);
            builds.fetch_add(1);
            return Status::Ok();
        };
        auto run = StartPipelineBookPreload(dir, frame, sink, PreloadMemoryFacts{}, host, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.admitted == 1u);
        SX_REQUIRE(stats.preloaded == 1u);
        SX_REQUIRE(stats.host_pso_built == 1u);
        SX_REQUIRE(stats.host_pso_refused == 0u);
        SX_REQUIRE(stats.host_pso_partial_refused == 0u);
        SX_REQUIRE(builds.load() == 1);
        SX_REQUIRE(built_key.load() == 0x114eull);
    }

    // Issue #1197: a tampered block digest is refused before any host build
    // and counted in host_pso_refused, leaving the state lifted only.
    {
        TempDirectory temp("bw-preload-graphics-tampered");
        const std::string dir = temp.path();
        std::vector<uint32_t> blend_words(82u, 0u);
        blend_words[2] = 1u;
        SX_REQUIRE(write_graphics_book(dir, 0x114full, &host, true, &blend_words, nullptr, true));
        PipelineWorkerPool frame(2, 100);
        std::atomic<int> builds{0};
        PipelinePreloadSink sink;
        sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
        sink.build_host_pso = [&builds](const PipelineBookEntry& entry) -> Status {
            if (PipelineBookStateShapeDigest(entry.blend_words.data(),
                                             entry.blend_words.size()) !=
                entry.blend_state_hash) {
                return Status::Error(StatusCode::ShaderError, "tampered block digest");
            }
            builds.fetch_add(1);
            return Status::Ok();
        };
        auto run = StartPipelineBookPreload(dir, frame, sink, PreloadMemoryFacts{}, host, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.admitted == 1u);
        SX_REQUIRE(stats.preloaded == 1u);
        SX_REQUIRE(stats.host_pso_built == 0u);
        SX_REQUIRE(stats.host_pso_refused == 1u);
        SX_REQUIRE(builds.load() == 0);
    }

    // A sink that refuses the build counts in host_pso_refused while the
    // state is still lifted.
    {
        TempDirectory temp("bw-preload-graphics-refused");
        const std::string dir = temp.path();
        SX_REQUIRE(write_graphics_book(dir, 0x114c0ull, &host, true));
        PipelineWorkerPool frame(2, 100);
        std::atomic<int> builds{0};
        PipelinePreloadSink sink;
        sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
        sink.build_host_pso = [&builds](const PipelineBookEntry&) {
            builds.fetch_add(1);
            return Status::Error(StatusCode::ShaderError, "certificate mismatch");
        };
        auto run = StartPipelineBookPreload(dir, frame, sink, PreloadMemoryFacts{}, host, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.admitted == 1u);
        SX_REQUIRE(stats.preloaded == 1u);
        SX_REQUIRE(stats.host_pso_built == 0u);
        SX_REQUIRE(stats.host_pso_refused == 1u);
        SX_REQUIRE(builds.load() == 1);
    }

#if defined(_WIN32)
    // The software-adapter half: a real host graphics PSO is built on a WARP
    // device at device creation through the preload sink when the identity and
    // the full state shape are present, and no PSO is built when the identity
    // differs.
    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter* warp_adapter = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12RootSignature* native_rs = nullptr;
    ID3DBlob* vs_blob = nullptr;
    ID3DBlob* vs_errors = nullptr;
    ID3DBlob* vs_pos_blob = nullptr;
    ID3DBlob* vs_pos_errors = nullptr;
    ID3DBlob* ps_blob = nullptr;
    ID3DBlob* ps_errors = nullptr;
    const auto release_warp = [&]() {
        if (native_rs != nullptr) native_rs->Release();
        if (vs_blob != nullptr) vs_blob->Release();
        if (vs_errors != nullptr) vs_errors->Release();
        if (vs_pos_blob != nullptr) vs_pos_blob->Release();
        if (vs_pos_errors != nullptr) vs_pos_errors->Release();
        if (ps_blob != nullptr) ps_blob->Release();
        if (ps_errors != nullptr) ps_errors->Release();
        if (device != nullptr) device->Release();
        if (warp_adapter != nullptr) warp_adapter->Release();
        if (factory != nullptr) factory->Release();
    };
    const auto skip_warp = [&](const std::string& reason) {
        release_warp();
        blackwall::test::ReportSkippedPart("test_d3d12_pipeline_worker_pool",
                                           "WARP graphics host PSO build", reason);
        blackwall::test::ReportSkipSummary("test_d3d12_pipeline_worker_pool", 4, 1);
    };
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || factory == nullptr) {
        skip_warp("no DXGI factory");
        return;
    }
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp_adapter))) || warp_adapter == nullptr) {
        skip_warp("no WARP adapter");
        return;
    }
    HRESULT device_hr = D3D12CreateDevice(warp_adapter, D3D_FEATURE_LEVEL_12_0,
                                          IID_PPV_ARGS(&device));
    if (FAILED(device_hr) || device == nullptr) {
        device_hr = D3D12CreateDevice(warp_adapter, D3D_FEATURE_LEVEL_11_0,
                                      IID_PPV_ARGS(&device));
    }
    if (FAILED(device_hr) || device == nullptr) {
        skip_warp("WARP device creation failed");
        return;
    }
    static const char kVsHlsl[] =
        "float4 main(uint id : SV_VertexID) : SV_Position { return float4(0.0, 0.0, 0.0, 1.0); }";
    static const char kVsPositionHlsl[] =
        "float4 main(float3 pos : POSITION) : SV_Position { return float4(pos, 1.0); }";
    static const char kPsHlsl[] = "float4 main() : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }";
    if (FAILED(D3DCompile(kVsHlsl, sizeof(kVsHlsl) - 1, nullptr, nullptr, nullptr, "main",
                          "vs_5_0", 0, 0, &vs_blob, &vs_errors)) ||
        vs_blob == nullptr) {
        skip_warp("vertex shader compile failed");
        return;
    }
    if (FAILED(D3DCompile(kVsPositionHlsl, sizeof(kVsPositionHlsl) - 1, nullptr, nullptr,
                          nullptr, "main", "vs_5_0", 0, 0, &vs_pos_blob, &vs_pos_errors)) ||
        vs_pos_blob == nullptr) {
        skip_warp("position vertex shader compile failed");
        return;
    }
    if (FAILED(D3DCompile(kPsHlsl, sizeof(kPsHlsl) - 1, nullptr, nullptr, nullptr, "main",
                          "ps_5_0", 0, 0, &ps_blob, &ps_errors)) ||
        ps_blob == nullptr) {
        skip_warp("pixel shader compile failed");
        return;
    }
    if (FAILED(device->CreateRootSignature(0, root_sig.data(), root_sig.size(),
                                           IID_PPV_ARGS(&native_rs))) ||
        native_rs == nullptr) {
        skip_warp("root signature creation failed");
        return;
    }

    TempDirectory temp("bw-preload-graphics-warp");
    const std::string dir = temp.path();
    SX_REQUIRE(write_graphics_book(dir, 0x114dull, &host, true));
    // Issue #1197: a second entry carries a non-canonical blend and input
    // layout as recorded block words.
    std::vector<uint32_t> noncanonical_blend(82u, 0u);
    noncanonical_blend[2] = 1u;
    noncanonical_blend[4] = 5u;
    noncanonical_blend[5] = 6u;
    noncanonical_blend[6] = 1u;
    noncanonical_blend[7] = 2u;
    noncanonical_blend[8] = 1u;
    noncanonical_blend[9] = 1u;
    noncanonical_blend[10] = 5u;  // D3D12_LOGIC_OP_NOOP
    noncanonical_blend[11] = 0xfu;
    const std::vector<uint32_t> noncanonical_layout = {
        1u, 'P', 'O', 'S', 'I', 'T', 'I', 'O', 'N', 0u, 0u, 6u, 0u, 0u, 0u, 0u};
    SX_REQUIRE(write_graphics_book(dir, 0x114eull, &host, true, &noncanonical_blend,
                                   &noncanonical_layout, false));
    PipelineWorkerPool frame(2, 100);
    std::atomic<int> warp_builds{0};
    std::atomic<int> warp_failures{0};
    std::vector<uint64_t> warp_built_keys;
    std::mutex warp_built_mutex;
    PipelinePreloadSink warp_sink;
    warp_sink.compile = [](const PipelineBookEntry&) { return Status::Ok(); };
    warp_sink.build_host_pso = [&](const PipelineBookEntry& entry) -> Status {
        if (!entry.HasGraphicsHostPsoDescription()) {
            return Status::Error(StatusCode::InvalidArgument, "description missing");
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = native_rs;
        const bool has_layout = !entry.input_layout_words.empty() &&
                                entry.input_layout_words.size() == 16u;
        if (has_layout) {
            desc.VS.pShaderBytecode = vs_pos_blob->GetBufferPointer();
            desc.VS.BytecodeLength = vs_pos_blob->GetBufferSize();
        } else {
            desc.VS.pShaderBytecode = vs_blob->GetBufferPointer();
            desc.VS.BytecodeLength = vs_blob->GetBufferSize();
        }
        desc.PS.pShaderBytecode = ps_blob->GetBufferPointer();
        desc.PS.BytecodeLength = ps_blob->GetBufferSize();
        if (!entry.blend_words.empty()) {
            if (entry.blend_words.size() != 82u ||
                PipelineBookStateShapeDigest(entry.blend_words.data(),
                                             entry.blend_words.size()) !=
                    entry.blend_state_hash) {
                return Status::Error(StatusCode::ShaderError, "blend digest mismatch");
            }
            D3D12_BLEND_DESC& blend = desc.BlendState;
            blend.AlphaToCoverageEnable = entry.blend_words[0] != 0 ? TRUE : FALSE;
            blend.IndependentBlendEnable = entry.blend_words[1] != 0 ? TRUE : FALSE;
            for (UINT rt = 0; rt < 8u; ++rt) {
                const size_t base = 2u + static_cast<size_t>(rt) * 10u;
                D3D12_RENDER_TARGET_BLEND_DESC& target = blend.RenderTarget[rt];
                target.BlendEnable = entry.blend_words[base] != 0 ? TRUE : FALSE;
                target.LogicOpEnable = entry.blend_words[base + 1u] != 0 ? TRUE : FALSE;
                target.SrcBlend = static_cast<D3D12_BLEND>(entry.blend_words[base + 2u]);
                target.DestBlend = static_cast<D3D12_BLEND>(entry.blend_words[base + 3u]);
                target.BlendOp = static_cast<D3D12_BLEND_OP>(entry.blend_words[base + 4u]);
                target.SrcBlendAlpha = static_cast<D3D12_BLEND>(entry.blend_words[base + 5u]);
                target.DestBlendAlpha = static_cast<D3D12_BLEND>(entry.blend_words[base + 6u]);
                target.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(entry.blend_words[base + 7u]);
                target.LogicOp = static_cast<D3D12_LOGIC_OP>(entry.blend_words[base + 8u]);
                target.RenderTargetWriteMask =
                    static_cast<UINT8>(entry.blend_words[base + 9u] & 0xffu);
            }
        } else {
            desc.BlendState.AlphaToCoverageEnable = FALSE;
            desc.BlendState.IndependentBlendEnable = FALSE;
            desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        desc.SampleMask = entry.sample_mask;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.DepthStencilState.DepthEnable = FALSE;
        desc.DepthStencilState.StencilEnable = FALSE;
        desc.PrimitiveTopologyType =
            static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(entry.topology);
        desc.DSVFormat = static_cast<DXGI_FORMAT>(entry.dsv_format);
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = static_cast<DXGI_FORMAT>(entry.rtv_format);
        desc.SampleDesc.Count = entry.sample_count;
        std::string semantic_name;
        D3D12_INPUT_ELEMENT_DESC element{};
        if (has_layout) {
            const std::vector<uint32_t>& words = entry.input_layout_words;
            if (words[0] != 1u ||
                PipelineBookStateShapeDigest(words.data(), words.size()) !=
                    entry.input_layout_hash) {
                return Status::Error(StatusCode::ShaderError, "input layout digest mismatch");
            }
            for (size_t at = 1u; at < 9u; ++at) {
                semantic_name.push_back(static_cast<char>(words[at]));
            }
            element.SemanticName = semantic_name.c_str();
            element.SemanticIndex = words[10];
            element.Format = static_cast<DXGI_FORMAT>(words[11]);
            element.InputSlot = words[12];
            element.AlignedByteOffset = words[13];
            element.InputSlotClass = static_cast<D3D12_INPUT_CLASSIFICATION>(words[14]);
            element.InstanceDataStepRate = words[15];
            desc.InputLayout.pInputElementDescs = &element;
            desc.InputLayout.NumElements = 1u;
        }
        ID3D12PipelineState* pso = nullptr;
        const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
        if (FAILED(hr) || pso == nullptr) {
            warp_failures.fetch_add(1);
            return Status::Error(StatusCode::DeviceError,
                                 "WARP graphics host PSO creation refused");
        }
        pso->Release();
        {
            std::lock_guard<std::mutex> lock(warp_built_mutex);
            warp_built_keys.push_back(entry.key);
        }
        warp_builds.fetch_add(1);
        return Status::Ok();
    };
    {
        auto run = StartPipelineBookPreload(dir, frame, warp_sink, PreloadMemoryFacts{}, host, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.admitted == 2u);
        SX_REQUIRE(stats.preloaded == 2u);
        SX_REQUIRE(stats.identity_refused == 0u);
        SX_REQUIRE(stats.host_pso_built == 2u);
        SX_REQUIRE(stats.host_pso_refused == 0u);
        SX_REQUIRE(stats.host_pso_partial_refused == 0u);
        SX_REQUIRE(warp_builds.load() == 2);
        SX_REQUIRE(warp_failures.load() == 0);
        SX_REQUIRE(warp_built_keys.size() == 2u);
        SX_REQUIRE(std::find(warp_built_keys.begin(), warp_built_keys.end(), 0x114dull) !=
                   warp_built_keys.end());
        SX_REQUIRE(std::find(warp_built_keys.begin(), warp_built_keys.end(), 0x114eull) !=
                   warp_built_keys.end());
    }
    {
        PipelineBookHostIdentity other = host;
        other.vendor_id ^= 0x1u;
        auto run = StartPipelineBookPreload(dir, frame, warp_sink, PreloadMemoryFacts{}, other, 2);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.identity_refused == 2u);
        SX_REQUIRE(stats.host_pso_built == 0u);
        SX_REQUIRE(warp_builds.load() == 2);
        SX_REQUIRE(warp_failures.load() == 0);
    }
    release_warp();
#endif
}

// Issue #1229: the refusal journal the warm preload reads beside the book. A
// synthetic state whose lift fails writes one bounded record; a second preload
// with the same translator identity skips it and counts refused_previously
// instead of retrying; a changed translator identity retries; a record for
// another state digest does not match; and the explicit reset clears records.
void ThePreloadRefusalJournalSkipsARefusedState() {
    TempDirectory temp("bw-preload-refusal-journal");
    const std::string journal_path = WarmCacheRefusalJournalPath(temp.path());
    SX_REQUIRE(journal_path == temp.child(std::string(kPipelineRefusalJournalFileName)));
    const uint64_t translator = 0x1229aaaaull;
    const uint64_t failed_key = 0x9101ull;
    const uint64_t good_key = 0x9102ull;
    const uint64_t unrelated_key = 0x9103ull;

    auto make_entry = [](uint64_t key) {
        PipelineBookEntry entry;
        entry.key = key;
        entry.kind = "graphics";
        entry.shader_bytes = 64u;
        entry.vs_blob = PipelineBookShaderBlobName(key ^ 0x5a5aull);
        return entry;
    };
    std::vector<PipelineBookEntry> book{make_entry(failed_key), make_entry(good_key)};
    PipelineWorkerPool frame(1, 100);

    // First preload: the failed state is retried because no journal record
    // exists yet, and its failure writes one bounded refusal record.
    auto first_journal = std::make_shared<PipelineRefusalJournal>(journal_path, translator);
    first_journal->Load();
    std::atomic<int> calls{0};
    auto first = PipelinePreloadRun::Start(
        book, frame,
        [&calls, failed_key](const PipelineBookEntry& entry) -> Status {
            calls.fetch_add(1);
            if (entry.key == failed_key) {
                return Status::Error(StatusCode::ShaderError,
                                     "shader lift failed under a user folder");
            }
            return Status::Ok();
        },
        nullptr, {}, 1, nullptr, PipelinePreloadIdentity::kUnchecked, {}, first_journal);
    first->Wait();
    SX_REQUIRE(calls.load() == 2);
    SX_REQUIRE(first->Stats().refused_previously == 0u);
    SX_REQUIRE(first->Stats().refused == 1u);
    SX_REQUIRE(first->Stats().preloaded == 1u);
    const std::vector<PipelineRefusalRecord> written = first_journal->Records();
    SX_REQUIRE(written.size() == 1u);
    SX_REQUIRE(written[0].translator_identity == translator);
    SX_REQUIRE(written[0].state_digest == failed_key);
    SX_REQUIRE(written[0].failure_class == PipelineRefusalClass::kLiftFailed);
    SX_REQUIRE(written[0].count == 1u);
    SX_REQUIRE(IsSafePipelineRefusalReason(written[0].reason));
    SX_REQUIRE(written[0].reason.size() <= kMaxPipelineRefusalReasonChars);
    {
        std::ifstream in(journal_path, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        SX_REQUIRE(!text.empty());
        SX_REQUIRE(text.find("user folder") == std::string::npos);
        SX_REQUIRE(text.find("lift_failed:ShaderError") != std::string::npos);
    }

    // A second preload under the same translator identity loads the record and
    // skips the refused state instead of retrying it.
    auto second_journal = std::make_shared<PipelineRefusalJournal>(journal_path, translator);
    SX_REQUIRE(second_journal->Load());
    SX_REQUIRE(second_journal->Records().size() == 1u);
    calls.store(0);
    auto second = PipelinePreloadRun::Start(
        book, frame,
        [&calls](const PipelineBookEntry&) -> Status {
            calls.fetch_add(1);
            return Status::Ok();
        },
        nullptr, {}, 1, nullptr, PipelinePreloadIdentity::kUnchecked, {}, second_journal);
    second->Wait();
    SX_REQUIRE(calls.load() == 1);  // only the good state reaches the sink
    SX_REQUIRE(second->Stats().refused_previously == 1u);
    SX_REQUIRE(second->Stats().refused == 1u);
    SX_REQUIRE(second->Stats().admitted == 1u);
    SX_REQUIRE(second->Stats().preloaded == 1u);
    SX_REQUIRE(second->Stats().preloaded + second->Stats().refused == second->Stats().unique);

    // A record for another state digest is ignored: the unrelated entry is
    // admitted even though the journal holds a refusal for a different key.
    auto digest_journal = std::make_shared<PipelineRefusalJournal>(journal_path, translator);
    SX_REQUIRE(digest_journal->Load());
    SX_REQUIRE(!digest_journal->Find(unrelated_key));
    const std::vector<PipelineBookEntry> unrelated_book{make_entry(unrelated_key)};
    std::atomic<int> unrelated_calls{0};
    auto unrelated = PipelinePreloadRun::Start(
        unrelated_book, frame,
        [&unrelated_calls](const PipelineBookEntry&) -> Status {
            unrelated_calls.fetch_add(1);
            return Status::Ok();
        },
        nullptr, {}, 1, nullptr, PipelinePreloadIdentity::kUnchecked, {}, digest_journal);
    unrelated->Wait();
    SX_REQUIRE(unrelated_calls.load() == 1);
    SX_REQUIRE(unrelated->Stats().refused_previously == 0u);

    // A changed translator identity makes the old record stale and the state
    // is retried.
    auto changed_journal =
        std::make_shared<PipelineRefusalJournal>(journal_path, translator ^ 0x9999ull);
    SX_REQUIRE(changed_journal->Load());
    SX_REQUIRE(changed_journal->Stats().stale == 1u);
    SX_REQUIRE(changed_journal->Records().empty());
    calls.store(0);
    auto retried = PipelinePreloadRun::Start(
        book, frame,
        [&calls](const PipelineBookEntry&) -> Status {
            calls.fetch_add(1);
            return Status::Ok();
        },
        nullptr, {}, 1, nullptr, PipelinePreloadIdentity::kUnchecked, {}, changed_journal);
    retried->Wait();
    SX_REQUIRE(calls.load() == 2);
    SX_REQUIRE(retried->Stats().refused_previously == 0u);

    // The explicit reset clears the refusal records, so a preload under the
    // original identity retries the previously refused state again.
    SX_REQUIRE(ResetPipelineRefusalJournal(temp.path()));
    SX_REQUIRE(!std::filesystem::exists(journal_path));
    auto after_reset = std::make_shared<PipelineRefusalJournal>(journal_path, translator);
    after_reset->Load();
    SX_REQUIRE(after_reset->Records().empty());
    calls.store(0);
    auto after_reset_run = PipelinePreloadRun::Start(
        book, frame,
        [&calls](const PipelineBookEntry&) -> Status {
            calls.fetch_add(1);
            return Status::Ok();
        },
        nullptr, {}, 1, nullptr, PipelinePreloadIdentity::kUnchecked, {}, after_reset);
    after_reset_run->Wait();
    SX_REQUIRE(calls.load() == 2);
    SX_REQUIRE(after_reset_run->Stats().refused_previously == 0u);
}

// Issue #1225: the cache-desc record call ceiling. Device free: the record
// call count includes reuse hits and creations, a new record past the ceiling
// is refused while a reuse hit is still answered, and the refusal is counted
// separately from the created-state ceiling.
void TheCacheDescRecordCallCeilingRefusesNewRecords() {
    SX_REQUIRE(PsoRecordCallCeilingFromValue(nullptr) == 0u);
    SX_REQUIRE(PsoRecordCallCeilingFromValue("0") == 0u);
    SX_REQUIRE(PsoRecordCallCeilingFromValue(" 7") == 0u);
    SX_REQUIRE(PsoRecordCallCeilingFromValue("7") == 7u);
    SX_REQUIRE(PsoRecordCallCeilingFromValue("99999999999") == 10000000u);

    ComPsoCacheRecord record(/*resident_ceiling=*/4096, /*created_ceiling=*/0);
    record.SetRecordCeiling(2);
    bool refused_by_record_ceiling = false;
    SX_REQUIRE(record.Admit(0xA, PsoKind::kGraphics, PsoChainRole::kNone,
                            /*record_call=*/true, &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kCreate);
    SX_REQUIRE(!refused_by_record_ceiling);
    // A reuse hit spends a record call and is still answered.
    SX_REQUIRE(record.Admit(0xA, PsoKind::kGraphics, PsoChainRole::kNone,
                            /*record_call=*/true, &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kReuse);
    SX_REQUIRE(!refused_by_record_ceiling);
    SX_REQUIRE(record.record_calls() == 2u);
    // Past the ceiling a new record is refused and counted.
    SX_REQUIRE(record.Admit(0xB, PsoKind::kGraphics, PsoChainRole::kNone,
                            /*record_call=*/true, &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kRefused);
    SX_REQUIRE(refused_by_record_ceiling);
    SX_REQUIRE(!record.Holds(0xB));
    SX_REQUIRE(record.Admit(0xA, PsoKind::kGraphics, PsoChainRole::kNone,
                            /*record_call=*/true, &refused_by_record_ceiling) ==
               ComPsoCacheRecord::Decision::kReuse);
    SX_REQUIRE(!refused_by_record_ceiling);
    const ComCacheRecordStats stats = record.Stats();
    SX_REQUIRE(stats.created == 1u);
    SX_REQUIRE(stats.reused == 2u);
    SX_REQUIRE(stats.record_calls == 3u);
    SX_REQUIRE(stats.record_ceiling_refused == 1u);
    SX_REQUIRE(stats.ceiling_refused == 0u);
}

// Issue #1196: the eviction switch resolves an unset value against the boot
// mode, an explicit off spelling always turns it off, and any other value arms
// it as before.
void TheResidentSweepSwitchResolvesAgainstTheBootMode() {
    SX_REQUIRE(!PsoEvictionSwitchFromValue(nullptr, false));
    SX_REQUIRE(PsoEvictionSwitchFromValue(nullptr, true));
    SX_REQUIRE(PsoEvictionSwitchFromValue("", true));
    SX_REQUIRE(!PsoEvictionSwitchFromValue("0", true));
    SX_REQUIRE(!PsoEvictionSwitchFromValue("off", true));
    SX_REQUIRE(!PsoEvictionSwitchFromValue("OFF", true));
    SX_REQUIRE(!PsoEvictionSwitchFromValue("false", true));
    SX_REQUIRE(!PsoEvictionSwitchFromValue("no", true));
    SX_REQUIRE(PsoEvictionSwitchFromValue("1", false));
    SX_REQUIRE(PsoEvictionSwitchFromValue("on", false));
    SX_REQUIRE(PsoEvictionSwitchFromValue("yes", false));
    SX_REQUIRE(PsoEvictionSwitchFromValue("anything", false));
    // The documented interactive ceiling stays the named default.
    SX_REQUIRE(PsoResidentCeilingFromValue(nullptr) == kDefaultPsoResidentGraphics);
    SX_REQUIRE(kDefaultPsoResidentGraphics == 4096u);
}

// Issue #1196: a synthetic sequence that crosses the ceiling releases the oldest
// cold graphics state only after its blob write succeeded and refuses to release
// a state whose persist failed.
void TheResidentSweepPersistsBeforeReleasingColdGraphics() {
    PsoResidencyTracker tracker(/*max_resident_graphics=*/2, /*cold_after_sweeps=*/1);
    tracker.Track(1, PsoKind::kGraphics);
    tracker.Track(2, PsoKind::kGraphics);
    tracker.Track(3, PsoKind::kGraphics);
    tracker.Track(4, PsoKind::kGraphics);
    tracker.MarkDrawn(4);
    SX_REQUIRE(tracker.resident_graphics() == 4u);
    SX_REQUIRE(tracker.ceiling_graphics() == 2u);

    // The first consultation opens the cold window; the second names the two
    // oldest undrawn states over the ceiling.
    SX_REQUIRE(tracker.ColdGraphics().empty());
    const std::vector<uint64_t> cold = tracker.ColdGraphics();
    SX_REQUIRE(cold.size() == 2u);
    SX_REQUIRE(cold[0] == 1u);
    SX_REQUIRE(cold[1] == 2u);

    std::vector<std::string> events;
    std::vector<uint64_t> blobs;
    const PsoEvictionOutcome outcome = PersistThenEvict(
        tracker, cold,
        [&events, &blobs](uint64_t key) {
            events.push_back("persist:" + std::to_string(key));
            if (key == 2u) return false;
            blobs.push_back(key);
            return true;
        },
        [&events, &blobs](uint64_t key) {
            events.push_back("evict:" + std::to_string(key));
            // The blob of the state being released is already on disk.
            SX_REQUIRE(std::find(blobs.begin(), blobs.end(), key) != blobs.end());
        });

    SX_REQUIRE(outcome.considered == 2u);
    SX_REQUIRE(outcome.persisted == 1u);
    SX_REQUIRE(outcome.persist_failed == 1u);
    SX_REQUIRE(outcome.evicted == 1u);
    SX_REQUIRE(events.size() == 3u);
    SX_REQUIRE(events[0] == "persist:1");
    SX_REQUIRE(events[1] == "evict:1");
    SX_REQUIRE(events[2] == "persist:2");
    SX_REQUIRE(!tracker.IsResident(1));
    SX_REQUIRE(tracker.IsResident(2));
    SX_REQUIRE(tracker.IsResident(3));
    SX_REQUIRE(tracker.IsResident(4));
    SX_REQUIRE(tracker.resident_graphics() == 3u);
}

}  // namespace

int main() {
    TheValuesAreParsedOrDefaulted();
    TheSizingFollowsTheMachine();
    TheOverrideWins();
    AQuickCompileIsReadyAfterTheWait();
    TheWaitIsBoundedAndGrantedOnce();
    TwoCompilesRunInParallel();
    ACompileMayCreateAnotherState();
    TheDisabledWaitLeavesTheCallerItsOwnCompile();
    CompileNowDoesNotCompileWhileAWorkerRuns();
    CompileNowRacingItselfCompilesOnce();
    ABadStateIsSkipped();
    DeviceLostFailuresAreNotPipelineFaults();
    DeviceRemovalWakesWaitersBeforeTheTimeout();
    ASlowStateIsRemembered();
    TheJournalSurvivesTheProcess();
    TheBookIsRecordedAndSharded();
    TheWarmupSkipsWhatIsBad();
    CompileNowIsTheCallersThread();
    AnIdlePoolIsQuiet();
    TheBookWarmupRunsFromDisk();
    TheCompileJobCapBoundsTheGate();
    TheWorkerThreadMarkerTellsTheCallerApart();
    TheWarmupWorkerPlanIsRamBoundedAndCapped();
    ThePreloadCeilingStopsAtSixTenthsWithFloors();
    TheWarmupStopsPreloadingAtTheCeiling();
    TheBookWarmupKeepsTheCeilingFromItsOptions();
    TheWarmupSwitchIsExactOne();
    ThePreloadPlansAdmissionAndRefusal();
    ThePreloadCancelsBeforeAdmission();
    TheBookPreloadHandlesAMissingBook();
    ThePreloadKeepsFramePoolKeysSeparate();
    ThePreloadChecksTheBookIdentityAndBuildsComputeHostPso();
    ThePreloadBuildsGraphicsHostPso();
    ThePreloadRefusalJournalSkipsARefusedState();
    TheFamilyPrefetchQueuesSiblingsOnce();
    AFamilySiblingIsCompiledByThePoolAfterItsLiftJob();
    AQueuedFamilyLiftJobKeepsItsCacheAlive();
    TheCacheDescRecordCallCeilingRefusesNewRecords();
    TheResidentSweepSwitchResolvesAgainstTheBootMode();
    TheResidentSweepPersistsBeforeReleasingColdGraphics();
    std::cout << "[test_d3d12_pipeline_worker_pool] all checks passed\n";
    return 0;
}
