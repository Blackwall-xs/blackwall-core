// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #593: the per-frame compile wait budget and the free-memory gate for
// large compiles.
//
// Device-free: a fake compile sink stands in for the driver compile and every
// wait runs through the real pipeline worker pool, so the budget expiry, the
// deferral order, the memory gate pass and refusal, and the disabled default
// are all proven without a device. The parked cases use a budget far above
// thread startup and far below the pool's own wait bound, and release the sink
// only after the checks that need it parked.

#include "sx_check.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gpu/pipeline_pool.h"

using namespace blackwall;
using namespace blackwall::gpu;

namespace {

using Clock = std::chrono::steady_clock;

void SleepMicros(uint64_t micros) {
    std::this_thread::sleep_for(std::chrono::microseconds(micros));
}

uint64_t MicrosSince(Clock::time_point start) {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
}

// The fake compile sink: work that blocks until the test releases it, counting
// how many times the compile was entered.
struct BlockingSink {
    std::mutex mutex;
    std::condition_variable cv;
    bool released = false;
    std::atomic<uint32_t> calls{0};

    void Release() {
        std::lock_guard<std::mutex> lock(mutex);
        released = true;
        cv.notify_all();
    }

    Status Run() {
        calls.fetch_add(1, std::memory_order_relaxed);
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this]() { return released; });
        return Status::Ok();
    }
};

// The three switches: off when unset, empty, zero or unparsable; a larger
// plain decimal is capped; the size class defaults to 1 MiB when unset.
void TheGateValuesAreParsedOrDefaulted() {
    SX_REQUIRE(PipelineFrameBudgetMsFromValue(nullptr) == 0u);
    SX_REQUIRE(PipelineFrameBudgetMsFromValue("") == 0u);
    SX_REQUIRE(PipelineFrameBudgetMsFromValue("0") == 0u);
    SX_REQUIRE(PipelineFrameBudgetMsFromValue("4") == 4u);
    SX_REQUIRE(PipelineFrameBudgetMsFromValue("60000") == kMaxPipelineFrameBudgetMs);
    SX_REQUIRE(PipelineFrameBudgetMsFromValue("60001") == kMaxPipelineFrameBudgetMs);
    SX_REQUIRE(PipelineFrameBudgetMsFromValue("abc") == 0u);

    SX_REQUIRE(PipelineMemoryReserveMbFromValue(nullptr) == 0u);
    SX_REQUIRE(PipelineMemoryReserveMbFromValue("") == 0u);
    SX_REQUIRE(PipelineMemoryReserveMbFromValue("0") == 0u);
    SX_REQUIRE(PipelineMemoryReserveMbFromValue("512") == 512u);
    SX_REQUIRE(PipelineMemoryReserveMbFromValue("1048577") == kMaxPipelineMemoryReserveMb);
    SX_REQUIRE(PipelineMemoryReserveMbFromValue("12x") == 0u);

    SX_REQUIRE(PipelineLargeCompileBytesFromValue(nullptr) == kDefaultLargeCompileBytes);
    SX_REQUIRE(PipelineLargeCompileBytesFromValue("") == kDefaultLargeCompileBytes);
    SX_REQUIRE(PipelineLargeCompileBytesFromValue("0") == kDefaultLargeCompileBytes);
    SX_REQUIRE(PipelineLargeCompileBytesFromValue("abc") == kDefaultLargeCompileBytes);
    SX_REQUIRE(PipelineLargeCompileBytesFromValue("1") == 1024ull);
    SX_REQUIRE(PipelineLargeCompileBytesFromValue("2048") == 2048ull * 1024ull);
    SX_REQUIRE(PipelineLargeCompileBytesFromValue("1048577") ==
               static_cast<uint64_t>(kMaxPipelineLargeCompileKb) * 1024ull);

    SX_REQUIRE(std::string(CompileGateReasonName(CompileGateReason::kNone)) == "none");
    SX_REQUIRE(std::string(CompileGateReasonName(CompileGateReason::kWaitBudget)) == "wait-budget");
    SX_REQUIRE(std::string(CompileGateReasonName(CompileGateReason::kMemoryReserve)) ==
               "memory-reserve");
}

// The pure memory gate: small compiles always pass, a compile at or above the
// size class is refused only while free memory is strictly below the reserve,
// an unknown free figure never refuses and a zero reserve turns the gate off.
void TheMemoryGateDecisionIsPure() {
    constexpr uint64_t mib = 1024ull * 1024ull;
    constexpr uint64_t gib = 1024ull * mib;
    const uint64_t size_class = mib;
    const uint64_t reserve = 2ull * gib;

    // Reserve zero: the gate is off, however large the compile and however
    // little memory is free.
    SX_REQUIRE(EvaluateCompileMemoryGate(8ull * mib, 1ull, size_class, 0ull) ==
               CompileGateReason::kNone);
    // Below the size class: pass even with free memory far below the reserve.
    SX_REQUIRE(EvaluateCompileMemoryGate(mib - 1ull, 1ull, size_class, reserve) ==
               CompileGateReason::kNone);
    // At or above the size class with enough free memory: pass.
    SX_REQUIRE(EvaluateCompileMemoryGate(mib, reserve, size_class, reserve) ==
               CompileGateReason::kNone);
    SX_REQUIRE(EvaluateCompileMemoryGate(2ull * mib, 3ull * gib, size_class, reserve) ==
               CompileGateReason::kNone);
    // One byte below the reserve on a large compile: refused.
    SX_REQUIRE(EvaluateCompileMemoryGate(mib, reserve - 1ull, size_class, reserve) ==
               CompileGateReason::kMemoryReserve);
    SX_REQUIRE(EvaluateCompileMemoryGate(2ull * mib, 1ull * gib, size_class, reserve) ==
               CompileGateReason::kMemoryReserve);
    // Unknown free memory (zero) never refuses.
    SX_REQUIRE(EvaluateCompileMemoryGate(2ull * mib, 0ull, size_class, reserve) ==
               CompileGateReason::kNone);
    // A zero size class is read as the default 1 MiB class.
    SX_REQUIRE(EvaluateCompileMemoryGate(2ull * mib, 1ull, 0ull, reserve) ==
               CompileGateReason::kMemoryReserve);
    SX_REQUIRE(EvaluateCompileMemoryGate(4ull * 1024ull, 1ull, 0ull, reserve) ==
               CompileGateReason::kNone);
}

// The gate's own memory check counts every check, pass and refusal, uses its
// free-memory query outside the decision, and reads a throwing query as unknown.
void TheMemoryGateCountsAndQueries() {
    constexpr uint64_t mib = 1024ull * 1024ull;
    constexpr uint64_t gib = 1024ull * mib;

    std::atomic<uint64_t> free_bytes{1ull * gib};
    PipelineFrameGateLimits limits;
    limits.memory_reserve_bytes = 2ull * gib;
    limits.large_compile_bytes = mib;
    PipelineFrameGate gate(limits, [&free_bytes]() {
        return free_bytes.load(std::memory_order_relaxed);
    });
    SX_REQUIRE(gate.memory_gate_armed());
    SX_REQUIRE(!gate.wait_budget_armed());

    SX_REQUIRE(gate.AdmitCompile(2ull * mib) == CompileGateReason::kMemoryReserve);
    free_bytes.store(4ull * gib, std::memory_order_relaxed);
    SX_REQUIRE(gate.AdmitCompile(2ull * mib) == CompileGateReason::kNone);
    SX_REQUIRE(gate.AdmitCompile(4096ull) == CompileGateReason::kNone);
    PipelineFrameGateStats stats = gate.Stats();
    SX_REQUIRE(stats.gate_checks == 3u);
    SX_REQUIRE(stats.gate_passes == 2u);
    SX_REQUIRE(stats.gate_refusals == 1u);

    // A throw from the query is read as unknown free memory, so nothing refuses.
    PipelineFrameGate throwing(limits, []() -> uint64_t { throw 7; });
    SX_REQUIRE(throwing.AdmitCompile(2ull * mib) == CompileGateReason::kNone);
    SX_REQUIRE(throwing.Stats().gate_passes == 1u);
    SX_REQUIRE(throwing.Stats().gate_refusals == 0u);

    // A gate with no query and no reserve never refuses a large compile.
    PipelineFrameGate off;
    SX_REQUIRE(!off.memory_gate_armed());
    SX_REQUIRE(!off.wait_budget_armed());
    SX_REQUIRE(off.AdmitCompile(64ull * mib) == CompileGateReason::kNone);
}

// The memory gate on the pool's submit path: a large compile with free memory
// below the reserve starts nothing and is counted; the same compile passes once
// free memory is back above the reserve, and a small compile passes either way.
void TheMemoryGateRefusesAndPassesACompile() {
    constexpr uint64_t mib = 1024ull * 1024ull;
    constexpr uint64_t gib = 1024ull * mib;
    std::atomic<uint64_t> free_bytes{1ull * gib};
    PipelineFrameGateLimits limits;
    limits.memory_reserve_bytes = 2ull * gib;
    limits.large_compile_bytes = mib;
    PipelineFrameGate gate(limits, [&free_bytes]() {
        return free_bytes.load(std::memory_order_relaxed);
    });
    PipelineWorkerPool pool(1, 200, kDefaultSlowPipelineMicros);
    std::atomic<uint32_t> calls{0};
    const auto compile = [&calls]() {
        calls.fetch_add(1, std::memory_order_relaxed);
        return Status::Ok();
    };

    // Free memory (1 GiB) is below the reserve (2 GiB) and the compile is at the
    // size class: refused before anything is queued, with nothing compiled.
    const uint64_t large_key = 0x5941ull;
    SX_REQUIRE(!pool.SubmitInFrame(large_key, 2ull * mib, compile, gate));
    SX_REQUIRE(calls.load() == 0u);
    SX_REQUIRE(pool.Stats().submitted == 0u);
    SX_REQUIRE(pool.Await(large_key).outcome == PipelineWait::kSkipped);
    SX_REQUIRE(gate.Stats().gate_refusals == 1u);
    SX_REQUIRE(gate.Stats().gate_checks == 1u);

    // Above the reserve the same large compile passes and runs.
    free_bytes.store(4ull * gib, std::memory_order_relaxed);
    SX_REQUIRE(pool.SubmitInFrame(large_key, 2ull * mib, compile, gate));
    pool.Drain();
    SX_REQUIRE(pool.AwaitInFrame(large_key, gate).outcome == PipelineWait::kReady);
    SX_REQUIRE(calls.load() == 1u);
    SX_REQUIRE(gate.Stats().gate_passes == 1u);

    // Below the size class the compile passes even with free memory below the
    // reserve.
    free_bytes.store(1024ull, std::memory_order_relaxed);
    const uint64_t small_key = 0x5942ull;
    SX_REQUIRE(pool.SubmitInFrame(small_key, 4096ull, compile, gate));
    pool.Drain();
    SX_REQUIRE(pool.AwaitInFrame(small_key, gate).outcome == PipelineWait::kReady);
    SX_REQUIRE(calls.load() == 2u);
    SX_REQUIRE(gate.Stats().gate_checks == 3u);
    SX_REQUIRE(gate.Stats().gate_passes == 2u);
    SX_REQUIRE(gate.Stats().gate_refusals == 1u);
    SX_REQUIRE(gate.Stats().deferrals == 0u);
}

// Budget expiry: a wait cut short by the frame's budget while the compile is
// still running answers kDeferred well below the pool's own wait bound, counts
// the deferral on the pool and the gate, leaves the timeout counter alone, and
// leaves the key's one wait for the next frame, which then answers ready.
void TheBudgetDefersAStillCompilingState() {
    BlockingSink sink;
    PipelineWorkerPool pool(1, 5000, kDefaultSlowPipelineMicros);
    PipelineFrameGateLimits limits;
    limits.frame_budget_ms = 30;
    PipelineFrameGate gate(limits);
    gate.BeginFrame();
    SX_REQUIRE(gate.wait_budget_armed());
    SX_REQUIRE(!gate.memory_gate_armed());
    SX_REQUIRE(gate.RemainingWaitBudgetMicros() == 30000ull);
    SX_REQUIRE(gate.Stats().frames == 1u);

    const uint64_t key = 0x5931ull;
    SX_REQUIRE(pool.SubmitInFrame(key, 4096ull, [&sink]() { return sink.Run(); }, gate));
    const Clock::time_point start = Clock::now();
    const PipelineAwaitResult awaited = pool.AwaitInFrame(key, gate);
    const uint64_t elapsed_us = MicrosSince(start);
    SX_REQUIRE(awaited.outcome == PipelineWait::kDeferred);
    SX_REQUIRE(!awaited.waited_before);
    // The budget is the policy, not the five second pool bound.
    SX_REQUIRE(awaited.waited_us >= 20000ull);
    SX_REQUIRE(elapsed_us < 2000000ull);

    const std::vector<uint64_t> deferred = gate.DeferredKeys();
    SX_REQUIRE(deferred.size() == 1u);
    SX_REQUIRE(deferred[0] == key);
    SX_REQUIRE(gate.RemainingWaitBudgetMicros() == 0ull);
    SX_REQUIRE(gate.waited_this_frame_us() >= 20000ull);
    const PipelineFrameGateStats gate_mid = gate.Stats();
    SX_REQUIRE(gate_mid.deferrals == 1u);
    SX_REQUIRE(gate_mid.waits == 1u);
    SX_REQUIRE(gate_mid.wait_micros >= 20000ull);
    SX_REQUIRE(gate_mid.gate_checks == 0u);
    const PipelinePoolStats pool_mid = pool.Stats();
    SX_REQUIRE(pool_mid.deferred == 1u);
    SX_REQUIRE(pool_mid.timeouts == 0u);
    SX_REQUIRE(pool_mid.waits == 1u);
    SX_REQUIRE(pool_mid.wait_micros >= 20000ull);

    // The worker still finishes the compile in the background. The next frame
    // refreshes the budget, clears the deferral list and is answered ready.
    sink.Release();
    pool.Drain();
    gate.BeginFrame();
    SX_REQUIRE(gate.Stats().frames == 2u);
    SX_REQUIRE(gate.DeferredKeys().empty());
    SX_REQUIRE(gate.waited_this_frame_us() == 0u);
    SX_REQUIRE(gate.RemainingWaitBudgetMicros() == 30000ull);
    const PipelineAwaitResult next = pool.AwaitInFrame(key, gate);
    SX_REQUIRE(next.outcome == PipelineWait::kReady);
    SX_REQUIRE(gate.Stats().deferrals == 1u);
    SX_REQUIRE(pool.Stats().timeouts == 0u);
}

// Deferral order: once a frame's budget is spent, each later still-compiling
// state is deferred without waiting at all and recorded in the order it was
// awaited; every deferred key kept its one wait and answers ready next frame.
void TheBudgetDefersInOrderAndSpentBudgetDoesNotWait() {
    BlockingSink sink;
    PipelineWorkerPool pool(1, 5000, kDefaultSlowPipelineMicros);
    PipelineFrameGateLimits limits;
    limits.frame_budget_ms = 25;
    PipelineFrameGate gate(limits);
    gate.BeginFrame();
    const uint64_t key_a = 0x593aull;
    const uint64_t key_b = 0x593bull;
    const uint64_t key_c = 0x593cull;
    SX_REQUIRE(pool.SubmitInFrame(key_a, 1024ull, [&sink]() { return sink.Run(); }, gate));
    SX_REQUIRE(pool.SubmitInFrame(key_b, 1024ull, [&sink]() { return sink.Run(); }, gate));
    SX_REQUIRE(pool.SubmitInFrame(key_c, 1024ull, [&sink]() { return sink.Run(); }, gate));

    // The first key spends the whole frame budget while still compiling.
    SX_REQUIRE(pool.AwaitInFrame(key_a, gate).outcome == PipelineWait::kDeferred);
    SX_REQUIRE(gate.RemainingWaitBudgetMicros() == 0ull);

    const Clock::time_point start = Clock::now();
    const PipelineAwaitResult b = pool.AwaitInFrame(key_b, gate);
    const PipelineAwaitResult c = pool.AwaitInFrame(key_c, gate);
    const uint64_t elapsed_us = MicrosSince(start);
    SX_REQUIRE(b.outcome == PipelineWait::kDeferred);
    SX_REQUIRE(c.outcome == PipelineWait::kDeferred);
    SX_REQUIRE(b.waited_us == 0ull);
    SX_REQUIRE(c.waited_us == 0ull);
    // A spent budget parks no one: both deferrals answer immediately.
    SX_REQUIRE(elapsed_us < 20000ull);

    const std::vector<uint64_t> order = gate.DeferredKeys();
    SX_REQUIRE(order.size() == 3u);
    SX_REQUIRE(order[0] == key_a);
    SX_REQUIRE(order[1] == key_b);
    SX_REQUIRE(order[2] == key_c);
    SX_REQUIRE(gate.Stats().deferrals == 3u);
    SX_REQUIRE(gate.Stats().waits == 1u);
    SX_REQUIRE(pool.Stats().deferred == 3u);
    SX_REQUIRE(pool.Stats().timeouts == 0u);
    SX_REQUIRE(sink.calls.load() == 1u);

    sink.Release();
    pool.Drain();
    // Every deferred key kept its one wait for the next frame and answers ready.
    gate.BeginFrame();
    SX_REQUIRE(gate.DeferredKeys().empty());
    SX_REQUIRE(pool.AwaitInFrame(key_b, gate).outcome == PipelineWait::kReady);
    SX_REQUIRE(pool.AwaitInFrame(key_c, gate).outcome == PipelineWait::kReady);
    SX_REQUIRE(pool.AwaitInFrame(key_a, gate).outcome == PipelineWait::kReady);
    SX_REQUIRE(pool.Stats().deferred == 3u);
}

// The disabled default: with both limits zero the gate is inert, a large
// compile passes with unknown free memory, no deferral or refusal is counted,
// and a wait past the pool's own bound is still the one pool timeout it was.
void TheDisabledGatePreservesTheCurrentBehaviour() {
    PipelineFrameGate gate;
    SX_REQUIRE(!gate.wait_budget_armed());
    SX_REQUIRE(!gate.memory_gate_armed());
    SX_REQUIRE(gate.RemainingWaitBudgetMicros() == std::numeric_limits<uint64_t>::max());

    {
        PipelineWorkerPool pool(1, 80, kDefaultSlowPipelineMicros);
        const uint64_t key = 0x593dull;
        std::atomic<uint32_t> calls{0};
        SX_REQUIRE(pool.SubmitInFrame(key, 64ull * 1024ull * 1024ull, [&calls]() {
            calls.fetch_add(1, std::memory_order_relaxed);
            return Status::Ok();
        }, gate));
        const PipelineAwaitResult awaited = pool.AwaitInFrame(key, gate);
        SX_REQUIRE(awaited.outcome == PipelineWait::kReady);
        SX_REQUIRE(awaited.waited_us <= 80000ull);
        SX_REQUIRE(calls.load() == 1u);
        SX_REQUIRE(pool.Stats().deferred == 0u);
        SX_REQUIRE(pool.Stats().timeouts == 0u);
        SX_REQUIRE(gate.Stats().deferrals == 0u);
        SX_REQUIRE(gate.Stats().gate_checks == 0u);
        SX_REQUIRE(gate.Stats().gate_refusals == 0u);
        SX_REQUIRE(gate.DeferredKeys().empty());
    }
    {
        // With the budget off a wait past the pool's bound is the pool timeout
        // it was, granted once per key and not a deferral.
        PipelineWorkerPool pool(1, 20, kDefaultSlowPipelineMicros);
        const uint64_t key = 0x593eull;
        SX_REQUIRE(pool.SubmitInFrame(key, 4096ull, []() {
            SleepMicros(80000);
            return Status::Ok();
        }, gate));
        const PipelineAwaitResult first = pool.AwaitInFrame(key, gate);
        SX_REQUIRE(first.outcome == PipelineWait::kTimedOut);
        SX_REQUIRE(!first.waited_before);
        const PipelineAwaitResult second = pool.AwaitInFrame(key, gate);
        SX_REQUIRE(second.outcome == PipelineWait::kTimedOut);
        SX_REQUIRE(second.waited_before);
        SX_REQUIRE(pool.Stats().timeouts == 1u);
        SX_REQUIRE(pool.Stats().deferred == 0u);
        SX_REQUIRE(gate.Stats().deferrals == 0u);
        pool.Drain();
    }
    {
        // A budget far above the pool's bound leaves the pool's own timeout the
        // timeout it was: only a wait the frame budget actually ends is deferred.
        PipelineWorkerPool pool(1, 20, kDefaultSlowPipelineMicros);
        PipelineFrameGateLimits limits;
        limits.frame_budget_ms = 5000;
        PipelineFrameGate budget_gate(limits);
        budget_gate.BeginFrame();
        const uint64_t key = 0x593full;
        SX_REQUIRE(pool.SubmitInFrame(key, 4096ull, []() {
            SleepMicros(80000);
            return Status::Ok();
        }, budget_gate));
        const PipelineAwaitResult timed = pool.AwaitInFrame(key, budget_gate);
        SX_REQUIRE(timed.outcome == PipelineWait::kTimedOut);
        SX_REQUIRE(!timed.waited_before);
        SX_REQUIRE(pool.Stats().timeouts == 1u);
        SX_REQUIRE(pool.Stats().deferred == 0u);
        SX_REQUIRE(budget_gate.Stats().deferrals == 0u);
        SX_REQUIRE(budget_gate.DeferredKeys().empty());
        pool.Drain();
    }
}

}  // namespace

int main() {
    TheGateValuesAreParsedOrDefaulted();
    TheMemoryGateDecisionIsPure();
    TheMemoryGateCountsAndQueries();
    TheMemoryGateRefusesAndPassesACompile();
    TheBudgetDefersAStillCompilingState();
    TheBudgetDefersInOrderAndSpentBudgetDoesNotWait();
    TheDisabledGatePreservesTheCurrentBehaviour();
    std::cout << "[test_i593_pipeline_frame_gate] all checks passed\n";
    return 0;
}
