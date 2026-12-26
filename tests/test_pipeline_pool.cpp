// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1173: the pooled compile fault boundary.
//
// A worker runs a caller-supplied compile callback. This test proves, with no
// device and with synthetic callbacks only, that a callback which throws or
// faults does not strand the waiters parked on its key: the bounded wait is
// answered with the bad status, the throw is counted in
// `pipeline_compile_throws`, the key is remembered bad at once, and the pool
// keeps building the states that are clean. The armed test hooks raise the
// throw and the fault from inside the guarded callback body, so the boundary is
// exercised end to end without a driver.

#include "sx_check.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <thread>

#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/pso_seh_guard.h"

using namespace blackwall;
using namespace blackwall::gpu;

namespace {

using Clock = std::chrono::steady_clock;

// A compile that answers at once, so the pool never waits on anything but the
// job it was given.
PipelineWorkerPool::Compile OkCompile(std::atomic<uint64_t>* runs) {
    return [runs]() -> Status {
        if (runs != nullptr) runs->fetch_add(1, std::memory_order_relaxed);
        return Status::Ok();
    };
}

// A compile that refuses, which is the ordinary failed compile the pool has
// always counted by strikes.
PipelineWorkerPool::Compile FailingCompile() {
    return []() -> Status {
        return Status::Error(StatusCode::DeviceError, "synthetic refusal");
    };
}

// Issue #1173: a throwing callback is answered bad once, counted once, and
// leaves its key bad for the rest of the run.
void AThrowingCompileAnswersItsWaiterBad() {
    PipelineWorkerPool pool(1, 2000, kDefaultSlowPipelineMicros, kDefaultBadPipelineStrikes);
    std::atomic<uint64_t> runs{0};
    ArmPooledCompileThrowForTest();
    const uint64_t key = 0x11730001ull;
    SX_REQUIRE(pool.Submit(key, OkCompile(&runs)));

    const PipelineAwaitResult first = pool.Await(key);
    SX_REQUIRE(first.outcome == PipelineWait::kBad);
    // The hook threw before the callback ran, so the compile never reached it.
    SX_REQUIRE(runs.load() == 0);
    SX_REQUIRE(pool.IsBad(key));

    const PipelinePoolStats stats = pool.Stats();
    SX_REQUIRE(stats.pipeline_compile_throws == 1u);
    SX_REQUIRE(stats.failed == 1u);
    SX_REQUIRE(stats.compiled == 0u);
    SX_REQUIRE(stats.pipeline_faults == 1u);
    SX_REQUIRE(stats.bad_marks == 1u);
    SX_REQUIRE(stats.timeouts == 0u);

    // A second waiter on the same key is answered bad at once, and a resubmit
    // of the bad key is refused instead of starting another compile.
    const PipelineAwaitResult second = pool.Await(key);
    SX_REQUIRE(second.outcome == PipelineWait::kBad);
    SX_REQUIRE(second.waited_us == 0u);
    SX_REQUIRE(!pool.Submit(key, OkCompile(&runs)));
    SX_REQUIRE(pool.Stats().skipped_bad == 1u);
}

// Issue #1173: a compile that faults (the guard's access-violation class) is
// contained on the worker thread, counted and answered bad, and the worker
// keeps running compiles afterwards.
void AFaultingCompileAnswersItsWaiterBad() {
#if defined(_WIN32)
    PipelineWorkerPool pool(1, 2000, kDefaultSlowPipelineMicros, kDefaultBadPipelineStrikes);
    const uint64_t guard_faults_before = BwPsoGuardFaultCount();
    ArmPooledCompileFaultForTest();
    const uint64_t key = 0x11730002ull;
    SX_REQUIRE(pool.Submit(key, OkCompile(nullptr)));

    const PipelineAwaitResult awaited = pool.Await(key);
    SX_REQUIRE(awaited.outcome == PipelineWait::kBad);
    SX_REQUIRE(pool.IsBad(key));
    SX_REQUIRE(pool.Stats().pipeline_compile_throws == 1u);
    SX_REQUIRE(pool.Stats().bad_marks == 1u);
    SX_REQUIRE(BwPsoGuardFaultCount() == guard_faults_before + 1u);

    // The worker survived the contained fault: the next clean key builds.
    const uint64_t clean_key = 0x11730003ull;
    SX_REQUIRE(pool.Submit(clean_key, OkCompile(nullptr)));
    const PipelineAwaitResult clean = pool.Await(clean_key);
    SX_REQUIRE(clean.outcome == PipelineWait::kReady);
    SX_REQUIRE(pool.Stats().pipeline_compile_throws == 1u);
#endif
}

// Issue #1173: the key is bad on the fault whatever the strike count, while an
// ordinary failed compile keeps the strike policy it had.
void AFaultIgnoresTheStrikeCountAndAPlainFailureKeepsIt() {
    PipelineWorkerPool pool(1, 2000, kDefaultSlowPipelineMicros, 3);
    std::atomic<uint64_t> runs{0};

    // An ordinary failed compile is one strike of three: no bad mark yet and no
    // throw counted.
    const uint64_t plain_key = 0x11730010ull;
    SX_REQUIRE(pool.Submit(plain_key, FailingCompile()));
    SX_REQUIRE(pool.Await(plain_key).outcome == PipelineWait::kBad);
    SX_REQUIRE(!pool.IsBad(plain_key));
    SX_REQUIRE(pool.Stats().pipeline_compile_throws == 0u);
    SX_REQUIRE(pool.Stats().pipeline_faults == 1u);
    SX_REQUIRE(pool.Stats().bad_marks == 0u);

    // A throw is bad on the first one even with strikes left.
    const uint64_t throw_key = 0x11730011ull;
    ArmPooledCompileThrowForTest();
    SX_REQUIRE(pool.Submit(throw_key, OkCompile(&runs)));
    SX_REQUIRE(pool.Await(throw_key).outcome == PipelineWait::kBad);
    SX_REQUIRE(pool.IsBad(throw_key));
    SX_REQUIRE(pool.Stats().pipeline_compile_throws == 1u);
    SX_REQUIRE(pool.Stats().bad_marks == 1u);
}

// Issue #1173: a clean compile behaves as it did before, and a fresh pool
// builds the key a throw poisoned in the earlier pool.
void ACleanCompileIsUnchangedAndAFreshPoolBuildsTheSameKey() {
    const uint64_t key = 0x11730020ull;
    {
        PipelineWorkerPool pool(1, 2000, kDefaultSlowPipelineMicros, kDefaultBadPipelineStrikes);
        ArmPooledCompileThrowForTest();
        SX_REQUIRE(pool.Submit(key, OkCompile(nullptr)));
        SX_REQUIRE(pool.Await(key).outcome == PipelineWait::kBad);
        SX_REQUIRE(pool.IsBad(key));
    }
    {
        // The next run starts clean: the same key compiles and answers ready,
        // and the clean path moves no throw counter.
        PipelineWorkerPool pool(1, 2000, kDefaultSlowPipelineMicros, kDefaultBadPipelineStrikes);
        std::atomic<uint64_t> runs{0};
        SX_REQUIRE(pool.Submit(key, OkCompile(&runs)));
        const PipelineAwaitResult awaited = pool.Await(key);
        SX_REQUIRE(awaited.outcome == PipelineWait::kReady);
        SX_REQUIRE(runs.load() == 1u);
        const PipelinePoolStats stats = pool.Stats();
        SX_REQUIRE(stats.compiled == 1u);
        SX_REQUIRE(stats.failed == 0u);
        SX_REQUIRE(stats.pipeline_compile_throws == 0u);
        SX_REQUIRE(stats.bad_marks == 0u);
        SX_REQUIRE(!pool.IsBad(key));
    }
}

// Issue #1173: a submission with no callback is refused where it was made, so
// no job is left queued with nothing to run it and no waiter is ever parked.
void ANullCompileIsRefused() {
    PipelineWorkerPool pool(1, 2000, kDefaultSlowPipelineMicros, kDefaultBadPipelineStrikes);
    const uint64_t key = 0x11730030ull;
    SX_REQUIRE(!pool.Submit(key, PipelineWorkerPool::Compile{}));
    SX_REQUIRE(pool.Stats().submitted == 0u);
    const PipelineAwaitResult awaited = pool.Await(key);
    SX_REQUIRE(awaited.outcome == PipelineWait::kSkipped);
    SX_REQUIRE(awaited.waited_us == 0u);
    SX_REQUIRE(!pool.IsBad(key));
}

// Issue #1173: a waiter that parks before the throwing compile runs is woken by
// it, so the wait is bounded by the compile and not by the pool's wait.
void AParkedWaiterIsWokenByTheThrow() {
    PipelineWorkerPool pool(1, 5000, kDefaultSlowPipelineMicros, kDefaultBadPipelineStrikes);
    const uint64_t key = 0x11730040ull;
    ArmPooledCompileThrowForTest();
    SX_REQUIRE(pool.Submit(key, OkCompile(nullptr)));
    const Clock::time_point start = Clock::now();
    const PipelineAwaitResult awaited = pool.Await(key);
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    SX_REQUIRE(awaited.outcome == PipelineWait::kBad);
    // The throw lands at once: the wait never runs out to the pool's five
    // second bound.
    SX_REQUIRE(waited.count() < 5000);
    SX_REQUIRE(pool.Stats().timeouts == 0u);
}

}  // namespace

int main() {
    AThrowingCompileAnswersItsWaiterBad();
    AFaultingCompileAnswersItsWaiterBad();
    AFaultIgnoresTheStrikeCountAndAPlainFailureKeepsIt();
    ACleanCompileIsUnchangedAndAFreshPoolBuildsTheSameKey();
    ANullCompileIsRefused();
    AParkedWaiterIsWokenByTheThrow();
    std::cout << "[test_pipeline_pool] all checks passed\n";
    return 0;
}
