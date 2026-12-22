// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #593: the per-frame compile wait budget and the free-memory gate for
// large compiles. Issue #932: the same gate on the offline warm-up and in-run
// preload paths, the named memory-reserve preload stop, and the deferred retry
// answering from the key's worker build instead of compiling inline. Issue
// #997: cull-chain PSO protection from residency, warm-up and preload drops,
// and the bounded multi-frame compile grace for non-lasting draws.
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
#include <memory>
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

// Issue #932: a preload compile over the memory reserve is refused under the
// named stop reason, one under the reserve passes, and the refusal counters
// match the gate calls. A state the gate refuses is refused before the preload
// ceiling charges its bytes, so the states that follow still fit.
void ThePreloadIsGatedByTheMemoryReserve() {
    constexpr uint64_t mib = 1024ull * 1024ull;
    constexpr uint64_t gib = 1024ull * mib;
    SX_REQUIRE(std::string(PreloadStopReasonName(PreloadStopReason::kMemoryReserve)) ==
               "memory-reserve");

    auto make_entry = [](uint64_t key, uint64_t bytes) {
        PipelineBookEntry entry;
        entry.key = key;
        entry.kind = "graphics";
        entry.shader_bytes = bytes;
        entry.vs_blob = PipelineBookShaderBlobName(key ^ 0x932ull);
        return entry;
    };
    auto make_gate = [](uint64_t free_bytes) {
        PipelineFrameGateLimits limits;
        limits.memory_reserve_bytes = 2ull * gib;
        limits.large_compile_bytes = mib;
        return PipelineFrameGate(limits, [free_bytes]() { return free_bytes; });
    };
    PipelineWorkerPool known_bad(1, 100);
    std::vector<PipelineBookEntry> large_book;
    for (uint32_t i = 0; i < 3; ++i) {
        large_book.push_back(make_entry(0x9320ull + i, 2ull * mib));
    }

    // Over the reserve: all three large states are refused by the free-memory
    // admission, nothing is submitted or compiled, and the named stop is
    // memory-reserve. Every refusal is one gate call and one refused state.
    {
        std::atomic<uint32_t> compiled{0};
        PipelineFrameGate gate = make_gate(1ull * gib);
        auto run = PipelinePreloadRun::Start(
            large_book, known_bad,
            [&compiled](const PipelineBookEntry&) {
                compiled.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            },
            nullptr, {}, 1, &gate);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.unique == 3u);
        SX_REQUIRE(stats.admitted == 0u);
        SX_REQUIRE(stats.submitted == 0u);
        SX_REQUIRE(stats.preloaded == 0u);
        SX_REQUIRE(stats.refused == 3u);
        SX_REQUIRE(stats.refused_by_memory_gate == 3u);
        SX_REQUIRE(stats.stop == PreloadStopReason::kMemoryReserve);
        SX_REQUIRE(compiled.load() == 0u);
        const PipelineFrameGateStats gate_stats = gate.Stats();
        SX_REQUIRE(gate_stats.gate_checks == 3u);
        SX_REQUIRE(gate_stats.gate_refusals == stats.refused_by_memory_gate);
        SX_REQUIRE(gate_stats.gate_passes == 0u);
    }

    // Under the reserve: the same three large states all pass the gate and are
    // submitted and preloaded; no refusal is counted and the stop stays none.
    {
        std::atomic<uint32_t> compiled{0};
        PipelineFrameGate gate = make_gate(4ull * gib);
        auto run = PipelinePreloadRun::Start(
            large_book, known_bad,
            [&compiled](const PipelineBookEntry&) {
                compiled.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            },
            nullptr, {}, 1, &gate);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.admitted == 3u);
        SX_REQUIRE(stats.submitted == 3u);
        SX_REQUIRE(stats.preloaded == 3u);
        SX_REQUIRE(stats.refused == 0u);
        SX_REQUIRE(stats.refused_by_memory_gate == 0u);
        SX_REQUIRE(stats.stop == PreloadStopReason::kNone);
        SX_REQUIRE(compiled.load() == 3u);
        const PipelineFrameGateStats gate_stats = gate.Stats();
        SX_REQUIRE(gate_stats.gate_checks == 3u);
        SX_REQUIRE(gate_stats.gate_passes == 3u);
        SX_REQUIRE(gate_stats.gate_refusals == 0u);
    }

    // Mixed book: the large state is refused by the gate before the preload
    // ceiling charges it, so the two small states behind it still fit the 8192
    // bytes of room above the RAM floor and are preloaded. Had the refused
    // state been charged first, the ceiling would have latched and deferred
    // them. One refused state and two passes make one refusal over three calls.
    {
        std::vector<PipelineBookEntry> mixed;
        mixed.push_back(make_entry(0x9330ull, 2ull * mib));
        mixed.push_back(make_entry(0x9331ull, 4096ull));
        mixed.push_back(make_entry(0x9332ull, 4096ull));
        PreloadMemoryFacts facts;
        facts.free_physical_ram_bytes = 2ull * gib + 8192ull;
        WarmStartPreloadCeiling ceiling(PreloadCeilingLimits{}, facts);
        PipelineFrameGate gate = make_gate(1ull * gib);
        std::atomic<uint32_t> compiled{0};
        auto run = PipelinePreloadRun::Start(
            mixed, known_bad,
            [&compiled](const PipelineBookEntry&) {
                compiled.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            },
            &ceiling, {}, 1, &gate);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.unique == 3u);
        SX_REQUIRE(stats.admitted == 2u);
        SX_REQUIRE(stats.submitted == 2u);
        SX_REQUIRE(stats.preloaded == 2u);
        SX_REQUIRE(stats.deferred == 0u);
        SX_REQUIRE(stats.refused == 1u);
        SX_REQUIRE(stats.refused_by_memory_gate == 1u);
        SX_REQUIRE(stats.admitted_bytes == 8192u);
        SX_REQUIRE(stats.stop == PreloadStopReason::kMemoryReserve);
        SX_REQUIRE(compiled.load() == 2u);
        SX_REQUIRE(ceiling.admitted_bytes() == 8192u);
        SX_REQUIRE(ceiling.deferred_count() == 0u);
        SX_REQUIRE(ceiling.stop_reason() == PreloadStopReason::kNone);
        const PipelineFrameGateStats gate_stats = gate.Stats();
        SX_REQUIRE(gate_stats.gate_checks == 3u);
        SX_REQUIRE(gate_stats.gate_passes == 2u);
        SX_REQUIRE(gate_stats.gate_refusals == stats.refused_by_memory_gate);
    }

    // With the gate off the preload is the plan it was: every state admitted,
    // the gate never asked and no memory refusal or stop counted.
    {
        std::vector<PipelineBookEntry> small;
        small.push_back(make_entry(0x9333ull, 4ull * mib));
        small.push_back(make_entry(0x9334ull, 4ull * mib));
        PipelineFrameGate off;
        SX_REQUIRE(!off.memory_gate_armed());
        std::atomic<uint32_t> compiled{0};
        auto run = PipelinePreloadRun::Start(
            small, known_bad,
            [&compiled](const PipelineBookEntry&) {
                compiled.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            },
            nullptr, {}, 1, &off);
        run->Wait();
        const PipelinePreloadStats stats = run->Stats();
        SX_REQUIRE(stats.admitted == 2u);
        SX_REQUIRE(stats.submitted == 2u);
        SX_REQUIRE(stats.preloaded == 2u);
        SX_REQUIRE(stats.refused == 0u);
        SX_REQUIRE(stats.refused_by_memory_gate == 0u);
        SX_REQUIRE(stats.stop == PreloadStopReason::kNone);
        SX_REQUIRE(compiled.load() == 2u);
        const PipelineFrameGateStats gate_stats = off.Stats();
        SX_REQUIRE(gate_stats.gate_checks == 0u);
        SX_REQUIRE(gate_stats.gate_refusals == 0u);
    }
}

// Issue #932: the offline warm-up submission path goes through the same
// free-memory admission. Over the reserve its large states are refused under
// the named stop and left for on-demand loading without being counted as
// failures; under the reserve they are warmed; with the gate off the warm-up
// is the call it was.
void TheWarmupIsGatedByTheMemoryReserve() {
    constexpr uint64_t mib = 1024ull * 1024ull;
    constexpr uint64_t gib = 1024ull * mib;
    std::vector<PipelineBookEntry> shard;
    for (uint32_t i = 0; i < 3; ++i) {
        PipelineBookEntry entry;
        entry.key = 0x9340ull + i;
        entry.kind = "graphics";
        entry.shader_bytes = 2ull * mib;
        shard.push_back(entry);
    }
    auto make_gate = [](uint64_t free_bytes) {
        PipelineFrameGateLimits limits;
        limits.memory_reserve_bytes = 2ull * gib;
        limits.large_compile_bytes = mib;
        return PipelineFrameGate(limits, [free_bytes]() { return free_bytes; });
    };

    // Over the reserve: every state is refused before anything is submitted.
    {
        PipelineWorkerPool pool(1, 100);
        PipelineFrameGate gate = make_gate(1ull * gib);
        std::atomic<uint32_t> compiled{0};
        const WarmupReport report = WarmPipelineShard(
            shard, pool,
            [&compiled](const PipelineBookEntry&) {
                compiled.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            },
            nullptr, &gate);
        SX_REQUIRE(report.unique == 3u);
        SX_REQUIRE(report.warmed == 0u);
        SX_REQUIRE(report.failed == 0u);
        SX_REQUIRE(report.refused_by_memory_gate == 3u);
        SX_REQUIRE(report.preload_stop == PreloadStopReason::kMemoryReserve);
        SX_REQUIRE(compiled.load() == 0u);
        SX_REQUIRE(pool.Stats().submitted == 0u);
        const PipelineFrameGateStats gate_stats = gate.Stats();
        SX_REQUIRE(gate_stats.gate_checks == 3u);
        SX_REQUIRE(gate_stats.gate_refusals == report.refused_by_memory_gate);
        SX_REQUIRE(gate_stats.gate_passes == 0u);
    }

    // Under the reserve: the same states all warm.
    {
        PipelineWorkerPool pool(1, 100);
        PipelineFrameGate gate = make_gate(4ull * gib);
        std::atomic<uint32_t> compiled{0};
        const WarmupReport report = WarmPipelineShard(
            shard, pool,
            [&compiled](const PipelineBookEntry&) {
                compiled.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            },
            nullptr, &gate);
        SX_REQUIRE(report.unique == 3u);
        SX_REQUIRE(report.warmed == 3u);
        SX_REQUIRE(report.failed == 0u);
        SX_REQUIRE(report.refused_by_memory_gate == 0u);
        SX_REQUIRE(report.preload_stop == PreloadStopReason::kNone);
        SX_REQUIRE(compiled.load() == 3u);
        const PipelineFrameGateStats gate_stats = gate.Stats();
        SX_REQUIRE(gate_stats.gate_checks == 3u);
        SX_REQUIRE(gate_stats.gate_passes == 3u);
        SX_REQUIRE(gate_stats.gate_refusals == 0u);
    }

    // With the gate off the warm-up is the call it was and the gate is never
    // asked, whether the gate object is passed inert or omitted.
    {
        PipelineWorkerPool pool(1, 100);
        PipelineFrameGate off;
        const WarmupReport report = WarmPipelineShard(
            shard, pool, [](const PipelineBookEntry&) { return Status::Ok(); }, nullptr, &off);
        SX_REQUIRE(report.warmed == 3u);
        SX_REQUIRE(report.failed == 0u);
        SX_REQUIRE(report.refused_by_memory_gate == 0u);
        SX_REQUIRE(report.preload_stop == PreloadStopReason::kNone);
        SX_REQUIRE(off.Stats().gate_checks == 0u);
    }
    {
        PipelineWorkerPool pool(1, 100);
        const WarmupReport report =
            WarmPipelineShard(shard, pool, [](const PipelineBookEntry&) { return Status::Ok(); });
        SX_REQUIRE(report.warmed == 3u);
        SX_REQUIRE(report.refused_by_memory_gate == 0u);
        SX_REQUIRE(report.preload_stop == PreloadStopReason::kNone);
    }
}

// Issue #932: the bounded deferred-build store a deferred retry adopts its
// holder from. It keeps one holder per key, replaces and forgets one, takes it
// back out once and evicts the oldest key past its cap.
void TheDeferredBuildStoreIsBounded() {
    PipelineDeferredBuilds builds(2);
    SX_REQUIRE(builds.cap() == 2u);
    SX_REQUIRE(builds.size() == 0u);
    auto a = std::make_shared<int>(1);
    auto b = std::make_shared<int>(2);
    auto c = std::make_shared<int>(3);
    builds.Keep(0x101ull, nullptr);  // a null holder is not kept
    SX_REQUIRE(builds.size() == 0u);
    builds.Keep(0x101ull, a);
    builds.Keep(0x102ull, b);
    SX_REQUIRE(builds.size() == 2u);
    SX_REQUIRE(builds.Find(0x101ull) == a);
    // Replacing a kept holder does not evict anything and keeps the key's place
    // in the eviction order; the replaced holder is released.
    auto a2 = std::make_shared<int>(4);
    builds.Keep(0x101ull, a2);
    SX_REQUIRE(builds.size() == 2u);
    SX_REQUIRE(builds.evicted() == 0u);
    SX_REQUIRE(builds.Find(0x101ull) == a2);
    SX_REQUIRE(a.use_count() == 1);
    // A third key at the cap evicts the oldest kept key, 0x101.
    builds.Keep(0x103ull, c);
    SX_REQUIRE(builds.size() == 2u);
    SX_REQUIRE(builds.evicted() == 1u);
    SX_REQUIRE(builds.Find(0x101ull) == nullptr);
    SX_REQUIRE(builds.Find(0x102ull) == b);
    SX_REQUIRE(builds.Find(0x103ull) == c);
    // Taking removes and returns the holder once; forgetting drops it; a null
    // cap falls back to the default cap.
    SX_REQUIRE(builds.Take(0x102ull) == b);
    SX_REQUIRE(builds.Take(0x102ull) == nullptr);
    SX_REQUIRE(builds.taken() == 1u);
    builds.Forget(0x103ull);
    SX_REQUIRE(builds.size() == 0u);
    SX_REQUIRE(builds.kept() == 4u);
    PipelineDeferredBuilds defaults;
    SX_REQUIRE(defaults.cap() == kDefaultDeferredBuildsCap);
}

// Issue #932: a deferred state is built on a worker thread, the retry adopts
// the holder kept under the key without submitting a second build, and the
// next frame's wait answers ready from the key. The compile runs once, on a
// worker thread, never on the calling thread.
void TheDeferredRetryAnswersFromTheKeyOnTheWorker() {
    BlockingSink sink;
    PipelineWorkerPool pool(1, 5000, kDefaultSlowPipelineMicros);
    PipelineFrameGateLimits limits;
    limits.frame_budget_ms = 25;
    PipelineFrameGate gate(limits);
    gate.BeginFrame();
    PipelineDeferredBuilds builds;
    const uint64_t key = 0x9351ull;
    auto holder = std::make_shared<std::atomic<int>>(0);
    const std::thread::id caller = std::this_thread::get_id();
    std::atomic<bool> built_on_worker{false};
    std::atomic<bool> built_on_caller{false};
    std::atomic<uint32_t> calls{0};
    auto compile = [&sink, holder, &calls, caller, &built_on_worker, &built_on_caller]() {
        calls.fetch_add(1, std::memory_order_relaxed);
        if (OnPipelineWorkerThread()) built_on_worker.store(true, std::memory_order_relaxed);
        if (std::this_thread::get_id() == caller) {
            built_on_caller.store(true, std::memory_order_relaxed);
        }
        const Status status = sink.Run();
        if (status.ok()) holder->store(7, std::memory_order_relaxed);
        return status;
    };
    SX_REQUIRE(pool.SubmitInFrame(key, 4096ull, compile, gate));

    // Frame 1: the budget defers the still-compiling state and its holder is
    // kept under the key.
    const PipelineAwaitResult first = pool.AwaitInFrame(key, gate);
    SX_REQUIRE(first.outcome == PipelineWait::kDeferred);
    builds.Keep(key, holder);
    SX_REQUIRE(builds.size() == 1u);
    SX_REQUIRE(builds.Find(key) == holder);
    SX_REQUIRE(pool.Stats().deferred == 1u);

    // Frame 2: the retry finds the kept holder and awaits the same key without
    // submitting anything. The worker is still parked, so it defers again.
    gate.BeginFrame();
    auto adopted = std::static_pointer_cast<std::atomic<int>>(builds.Find(key));
    SX_REQUIRE(adopted == holder);
    const PipelineAwaitResult second = pool.AwaitInFrame(key, gate);
    SX_REQUIRE(second.outcome == PipelineWait::kDeferred);
    SX_REQUIRE(builds.Find(key) == holder);
    SX_REQUIRE(calls.load() == 1u);

    // The worker finishes; the next frame answers ready from the key and takes
    // the holder back out of the store.
    sink.Release();
    pool.Drain();
    gate.BeginFrame();
    const PipelineAwaitResult third = pool.AwaitInFrame(key, gate);
    SX_REQUIRE(third.outcome == PipelineWait::kReady);
    SX_REQUIRE(adopted->load() == 7);
    SX_REQUIRE(builds.Take(key) == holder);
    SX_REQUIRE(builds.size() == 0u);
    SX_REQUIRE(builds.taken() == 1u);
    // Built once, on a worker thread, never on the calling thread, and no pool
    // timeout was counted.
    SX_REQUIRE(calls.load() == 1u);
    SX_REQUIRE(built_on_worker.load());
    SX_REQUIRE(!built_on_caller.load());
    SX_REQUIRE(pool.Stats().timeouts == 0u);
    SX_REQUIRE(pool.Stats().compiled == 1u);
}

// Issue #932 B1: a retry of a key whose kept holder the cap evicted makes a
// fresh holder, but the pool still carries the key, so the retry's submission
// is refused and nothing is kept. The retry answers pending without keeping
// the holder; once the earlier job is done, the next retry finds no holder and
// falls through to the inline compile, instead of adopting a holder no worker
// ever fills and answering pending forever.
void TheEvictedDeferredHolderRetryFallsBackToTheInlineCompile() {
    // The adopt/keep decision: a fresh holder is kept only when its own
    // submission was accepted by the pool.
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kDeferred, false, false, false) ==
               DeferredBuildAction::kPending);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kDeferred, false, false, true) ==
               DeferredBuildAction::kKeepAndPending);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kDeferred, false, true, false) ==
               DeferredBuildAction::kPending);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kReady, true, false, true) ==
               DeferredBuildAction::kTakeReady);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kReady, true, true, false) ==
               DeferredBuildAction::kTakeReady);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kReady, false, false, false) ==
               DeferredBuildAction::kCompileInline);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kReady, false, true, false) ==
               DeferredBuildAction::kPending);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kBad, false, false, true) ==
               DeferredBuildAction::kFailBad);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kBad, false, true, false) ==
               DeferredBuildAction::kFailBad);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kDeviceLost, false, false, true) ==
               DeferredBuildAction::kFailDeviceLost);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kTimedOut, false, false, true) ==
               DeferredBuildAction::kCompileInline);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kSkipped, false, false, true) ==
               DeferredBuildAction::kCompileInline);
    SX_REQUIRE(DecideDeferredBuild(PipelineWait::kTimedOut, false, true, false) ==
               DeferredBuildAction::kPending);

    // The evicted-holder retry over the real pool and store, cap 1.
    BlockingSink sink;
    PipelineWorkerPool pool(1, 5000, kDefaultSlowPipelineMicros);
    PipelineFrameGateLimits limits;
    limits.frame_budget_ms = 25;
    PipelineFrameGate gate(limits);
    PipelineDeferredBuilds builds(1);
    const uint64_t key = 0x9321ull;
    const uint64_t other = 0x9322ull;
    auto holder = std::make_shared<std::atomic<int>>(0);
    SX_REQUIRE(pool.SubmitInFrame(key, 4096ull, [&sink]() { return sink.Run(); }, gate));

    // Frame 1: the budget defers the first compile. Its holder was submitted
    // by this call, so the decision keeps it under the key.
    gate.BeginFrame();
    const PipelineAwaitResult first = pool.AwaitInFrame(key, gate);
    SX_REQUIRE(first.outcome == PipelineWait::kDeferred);
    SX_REQUIRE(DecideDeferredBuild(first.outcome, false, false, true) ==
               DeferredBuildAction::kKeepAndPending);
    builds.Keep(key, holder);
    SX_REQUIRE(builds.Find(key) == holder);

    // One more key at cap 1 evicts the holder of `key` while its job still
    // runs. The worker writes into the evicted holder, nobody else.
    builds.Keep(other, std::make_shared<std::atomic<int>>(0));
    SX_REQUIRE(builds.evicted() == 1u);
    SX_REQUIRE(builds.Find(key) == nullptr);

    // Frame 2: the retry finds no kept holder, makes a fresh one, and the pool
    // refuses its submission because the key still carries the first job. The
    // budget defers it again: the fresh holder is not kept, and the key stays
    // without a holder while the job runs.
    gate.BeginFrame();
    auto fresh = std::static_pointer_cast<std::atomic<int>>(builds.Find(key));
    SX_REQUIRE(fresh == nullptr);
    fresh = std::make_shared<std::atomic<int>>(0);
    const bool submitted = pool.SubmitInFrame(key, 4096ull, [&sink]() { return sink.Run(); }, gate);
    SX_REQUIRE(!submitted);
    const PipelineAwaitResult second = pool.AwaitInFrame(key, gate);
    SX_REQUIRE(second.outcome == PipelineWait::kDeferred);
    const DeferredBuildAction second_action =
        DecideDeferredBuild(second.outcome, fresh->load() != 0, false, submitted);
    SX_REQUIRE(second_action == DeferredBuildAction::kPending);
    SX_REQUIRE(builds.Find(key) == nullptr);
    SX_REQUIRE(builds.size() == 1u);
    // The refused submission queued nothing: one worker compile in all.
    SX_REQUIRE(sink.calls.load() == 1u);

    // The first job finishes. The next retry again has nothing kept and is
    // refused by a key the pool already built; its await answers ready with no
    // result its fresh holder can own, so the decision compiles inline instead
    // of answering pending forever.
    sink.Release();
    pool.Drain();
    gate.BeginFrame();
    SX_REQUIRE(builds.Find(key) == nullptr);
    const bool resubmitted =
        pool.SubmitInFrame(key, 4096ull, [&sink]() { return sink.Run(); }, gate);
    SX_REQUIRE(!resubmitted);
    const PipelineAwaitResult third = pool.AwaitInFrame(key, gate);
    SX_REQUIRE(third.outcome == PipelineWait::kReady);
    const DeferredBuildAction third_action =
        DecideDeferredBuild(third.outcome, fresh->load() != 0, false, resubmitted);
    SX_REQUIRE(third_action == DeferredBuildAction::kCompileInline);
    SX_REQUIRE(builds.Find(key) == nullptr);
    SX_REQUIRE(sink.calls.load() == 1u);
    SX_REQUIRE(pool.Stats().compiled == 1u);
}


// Issue #997: the cull-chain role names, the exact-1 protection switch and the
// pure drop policy. With protection off every state may be dropped; with it
// armed a depth-pyramid or occlusion-cull state may not.
void TheCullChainRolesAndDropPolicyArePure() {
    SX_REQUIRE(std::string(PsoChainRoleName(PsoChainRole::kNone)) == "none");
    SX_REQUIRE(std::string(PsoChainRoleName(PsoChainRole::kDepthPyramid)) == "depth-pyramid");
    SX_REQUIRE(std::string(PsoChainRoleName(PsoChainRole::kOcclusionCull)) == "occlusion-cull");
    SX_REQUIRE(!IsCullChainRole(PsoChainRole::kNone));
    SX_REQUIRE(IsCullChainRole(PsoChainRole::kDepthPyramid));
    SX_REQUIRE(IsCullChainRole(PsoChainRole::kOcclusionCull));

    SX_REQUIRE(!PsoCullChainProtectFromValue(nullptr));
    SX_REQUIRE(!PsoCullChainProtectFromValue(""));
    SX_REQUIRE(!PsoCullChainProtectFromValue("0"));
    SX_REQUIRE(!PsoCullChainProtectFromValue("true"));
    SX_REQUIRE(!PsoCullChainProtectFromValue("11"));
    SX_REQUIRE(PsoCullChainProtectFromValue("1"));

    // Protection off: every state keeps the drop policy it had.
    SX_REQUIRE(PsoDropAllowed(PsoChainRole::kNone, false));
    SX_REQUIRE(PsoDropAllowed(PsoChainRole::kDepthPyramid, false));
    SX_REQUIRE(PsoDropAllowed(PsoChainRole::kOcclusionCull, false));
    // Protection armed: only an untagged state may still be dropped.
    SX_REQUIRE(PsoDropAllowed(PsoChainRole::kNone, true));
    SX_REQUIRE(!PsoDropAllowed(PsoChainRole::kDepthPyramid, true));
    SX_REQUIRE(!PsoDropAllowed(PsoChainRole::kOcclusionCull, true));
}

// Issue #997: residency never names a cull-chain state for a sweep, a hot-set
// release or a shed while protection is armed, and MarkEvicted refuses it. With
// protection off the same tracker names and drops it as it did before.
void CullChainPsosAreNeverDroppedByResidency() {
    // Protection off: the tracker names and releases a cull-chain state as any
    // other graphics state, so the default drop behaviour is unchanged.
    {
        PsoResidencyTracker tracker(1, 0, 0);
        tracker.Track(0x9971ull, PsoKind::kGraphics, PsoChainRole::kDepthPyramid);
        tracker.Track(0x9972ull, PsoKind::kGraphics, PsoChainRole::kOcclusionCull);
        tracker.Track(0x9973ull, PsoKind::kGraphics);
        SX_REQUIRE(!tracker.cull_chain_protection_armed());
        SX_REQUIRE(tracker.ChainRoleOf(0x9971ull) == PsoChainRole::kDepthPyramid);
        SX_REQUIRE(tracker.ChainRoleOf(0x9972ull) == PsoChainRole::kOcclusionCull);
        SX_REQUIRE(tracker.ChainRoleOf(0x9973ull) == PsoChainRole::kNone);
        SX_REQUIRE(!tracker.IsCullChainProtected(0x9971ull));
        const std::vector<uint64_t> cold = tracker.ColdGraphics();
        SX_REQUIRE(cold.size() == 2u);
        SX_REQUIRE(tracker.Stats().retained_cull_chain == 0u);
        const std::vector<uint64_t> undrawn = tracker.TakeUndrawnGraphics();
        SX_REQUIRE(undrawn.size() == 3u);
        const std::vector<uint64_t> shed = tracker.GraphicsToShed(8);
        SX_REQUIRE(shed.size() == 3u);
        tracker.MarkEvicted(0x9971ull);
        SX_REQUIRE(!tracker.IsResident(0x9971ull));
    }

    // Protection armed: the two cull-chain states are never named and never
    // evicted, and the tracker counts what it refused to drop.
    {
        PsoResidencyTracker tracker(1, 0, 0);
        tracker.SetCullChainProtectionArmed(true);
        SX_REQUIRE(tracker.cull_chain_protection_armed());
        tracker.Track(0x9971ull, PsoKind::kGraphics, PsoChainRole::kDepthPyramid);
        tracker.Track(0x9972ull, PsoKind::kGraphics, PsoChainRole::kOcclusionCull);
        tracker.Track(0x9973ull, PsoKind::kGraphics);
        SX_REQUIRE(tracker.IsCullChainProtected(0x9971ull));
        SX_REQUIRE(tracker.IsCullChainProtected(0x9972ull));
        SX_REQUIRE(!tracker.IsCullChainProtected(0x9973ull));

        const std::vector<uint64_t> cold = tracker.ColdGraphics();
        SX_REQUIRE(cold.size() == 1u);
        SX_REQUIRE(cold[0] == 0x9973ull);
        const uint64_t retained_after_sweep = tracker.Stats().retained_cull_chain;
        SX_REQUIRE(retained_after_sweep >= 2u);

        const std::vector<uint64_t> undrawn = tracker.TakeUndrawnGraphics();
        SX_REQUIRE(undrawn.size() == 1u);
        SX_REQUIRE(undrawn[0] == 0x9973ull);
        SX_REQUIRE(tracker.Stats().retained_cull_chain >= retained_after_sweep + 2u);

        const std::vector<uint64_t> shed = tracker.GraphicsToShed(8);
        SX_REQUIRE(shed.size() == 1u);
        SX_REQUIRE(shed[0] == 0x9973ull);
        SX_REQUIRE(tracker.IsResident(0x9971ull));
        SX_REQUIRE(tracker.IsResident(0x9972ull));

        const uint64_t retained_before_evict = tracker.Stats().retained_cull_chain;
        tracker.MarkEvicted(0x9971ull);
        SX_REQUIRE(tracker.IsResident(0x9971ull));
        SX_REQUIRE(tracker.Stats().retained_cull_chain == retained_before_evict + 1u);
        SX_REQUIRE(tracker.Stats().evicted == 0u);
        tracker.MarkEvicted(0x9973ull);
        SX_REQUIRE(!tracker.IsResident(0x9973ull));
        SX_REQUIRE(tracker.Stats().evicted == 1u);

        // A role set before Track is consumed by Track, and a non-culling role
        // is refused.
        PsoResidencyTracker late(1, 0, 0);
        late.SetCullChainProtectionArmed(true);
        SX_REQUIRE(late.SetChainRole(0x9974ull, PsoChainRole::kOcclusionCull));
        SX_REQUIRE(!late.SetChainRole(0x9975ull, PsoChainRole::kNone));
        SX_REQUIRE(late.IsCullChainProtected(0x9974ull));
        late.Track(0x9974ull, PsoKind::kGraphics);
        SX_REQUIRE(late.ChainRoleOf(0x9974ull) == PsoChainRole::kOcclusionCull);
    }
}

// Issue #997: the warm-up and in-run preload policies never skip or defer a
// cull-chain state while protection is armed, including past the bad-key
// refusal, the free-memory gate and the warm-start ceiling. With protection off
// or for an untagged state the same inputs skip and defer as before.
void CullChainPsosAreNeverSkippedByWarmupAndPreload() {
    constexpr uint64_t mib = 1024ull * 1024ull;
    auto make_entry = [](uint64_t key, uint64_t bytes) {
        PipelineBookEntry entry;
        entry.key = key;
        entry.kind = "graphics";
        entry.shader_bytes = bytes;
        entry.vs_blob = PipelineBookShaderBlobName(key ^ 0x997ull);
        return entry;
    };
    const std::vector<PipelineBookEntry> book = {
        make_entry(0x9971ull, 4096ull),
        make_entry(0x9972ull, 4096ull),
        make_entry(0x9973ull, 4096ull),
    };

    // The protection set on the pool: tagging, role lookup and the armed flag.
    {
        PipelineWorkerPool pool(1, 100);
        SX_REQUIRE(!pool.TagCullChainRole(0, PsoChainRole::kDepthPyramid));
        SX_REQUIRE(!pool.TagCullChainRole(0x9971ull, PsoChainRole::kNone));
        SX_REQUIRE(pool.TagCullChainRole(0x9971ull, PsoChainRole::kDepthPyramid));
        SX_REQUIRE(pool.TagCullChainRole(0x9972ull, PsoChainRole::kOcclusionCull));
        SX_REQUIRE(pool.CullChainRoleOf(0x9971ull) == PsoChainRole::kDepthPyramid);
        SX_REQUIRE(pool.CullChainRoleOf(0x9972ull) == PsoChainRole::kOcclusionCull);
        SX_REQUIRE(pool.CullChainRoleOf(0x9973ull) == PsoChainRole::kNone);
        // Protection off: nothing is protected yet.
        SX_REQUIRE(!pool.IsCullChainProtected(0x9971ull));
        pool.SetCullChainProtectionArmed(true);
        SX_REQUIRE(pool.cull_chain_protection_armed());
        SX_REQUIRE(pool.IsCullChainProtected(0x9971ull));
        SX_REQUIRE(pool.IsCullChainProtected(0x9972ull));
        SX_REQUIRE(!pool.IsCullChainProtected(0x9973ull));
    }

    // Warm-up over a book with bad keys. With protection armed the two
    // cull-chain states are compiled, not skipped; the untagged bad state is
    // still skipped.
    {
        PipelineWorkerPool pool(1, 100);
        pool.SetCullChainProtectionArmed(true);
        SX_REQUIRE(pool.TagCullChainRole(0x9971ull, PsoChainRole::kDepthPyramid));
        SX_REQUIRE(pool.TagCullChainRole(0x9972ull, PsoChainRole::kOcclusionCull));
        pool.MarkBad(0x9971ull);
        pool.MarkBad(0x9973ull);
        SX_REQUIRE(pool.IsBad(0x9971ull));
        SX_REQUIRE(pool.IsBad(0x9973ull));
        std::atomic<uint32_t> compiled{0};
        const WarmupReport report = WarmPipelineShard(
            book, pool, [&compiled](const PipelineBookEntry&) {
                compiled.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            });
        SX_REQUIRE(report.unique == 3u);
        SX_REQUIRE(report.skipped_bad == 1u);
        SX_REQUIRE(report.warmed == 2u);
        SX_REQUIRE(report.failed == 0u);
        SX_REQUIRE(compiled.load() == 2u);
    }
    // The same book and bad keys with protection off: both bad states are
    // skipped, the default policy unchanged.
    {
        PipelineWorkerPool pool(1, 100);
        SX_REQUIRE(pool.TagCullChainRole(0x9971ull, PsoChainRole::kDepthPyramid));
        SX_REQUIRE(pool.TagCullChainRole(0x9972ull, PsoChainRole::kOcclusionCull));
        pool.MarkBad(0x9971ull);
        pool.MarkBad(0x9973ull);
        std::atomic<uint32_t> compiled{0};
        const WarmupReport report = WarmPipelineShard(
            book, pool, [&compiled](const PipelineBookEntry&) {
                compiled.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            });
        SX_REQUIRE(report.skipped_bad == 2u);
        SX_REQUIRE(report.warmed == 1u);
        SX_REQUIRE(compiled.load() == 1u);
    }

    // The free-memory gate and the warm-start ceiling: a protected large state
    // is admitted past both while the untagged large state is refused and
    // deferred as before.
    {
        const std::vector<PipelineBookEntry> large = {
            make_entry(0x9981ull, 2ull * mib),
            make_entry(0x9982ull, 2ull * mib),
        };
        PipelineFrameGateLimits limits;
        limits.memory_reserve_bytes = 2ull * mib * 1024ull;
        limits.large_compile_bytes = mib;
        PreloadMemoryFacts facts;
        facts.free_physical_ram_bytes = 1024ull;  // below the RAM floor

        // Armed: the protected state bypasses the gate and the ceiling, and the
        // untagged state is refused by the gate.
        PipelineWorkerPool armed_pool(1, 100);
        armed_pool.SetCullChainProtectionArmed(true);
        SX_REQUIRE(armed_pool.TagCullChainRole(0x9981ull, PsoChainRole::kDepthPyramid));
        PipelineFrameGate gate(limits, []() { return 1ull; });
        WarmStartPreloadCeiling armed_ceiling(PreloadCeilingLimits{}, facts);
        std::atomic<uint32_t> armed_compiled{0};
        const WarmupReport armed_report = WarmPipelineShard(
            large, armed_pool,
            [&armed_compiled](const PipelineBookEntry&) {
                armed_compiled.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            },
            &armed_ceiling, &gate);
        SX_REQUIRE(armed_report.warmed == 1u);
        SX_REQUIRE(armed_report.refused_by_memory_gate == 1u);
        SX_REQUIRE(armed_report.deferred_by_ceiling == 0u);
        SX_REQUIRE(armed_compiled.load() == 1u);
        SX_REQUIRE(gate.Stats().gate_checks == 1u);
        SX_REQUIRE(armed_ceiling.admitted_bytes() == 0u);

        // Protection off, same gate: both large states are refused by the
        // free-memory gate, so nothing warms.
        PipelineWorkerPool plain_pool(1, 100);
        SX_REQUIRE(plain_pool.TagCullChainRole(0x9981ull, PsoChainRole::kDepthPyramid));
        PipelineFrameGate plain_gate(limits, []() { return 1ull; });
        WarmStartPreloadCeiling plain_ceiling(PreloadCeilingLimits{}, facts);
        const WarmupReport plain_report = WarmPipelineShard(
            large, plain_pool, [](const PipelineBookEntry&) { return Status::Ok(); },
            &plain_ceiling, &plain_gate);
        SX_REQUIRE(plain_report.warmed == 0u);
        SX_REQUIRE(plain_report.refused_by_memory_gate == 2u);
        SX_REQUIRE(plain_report.deferred_by_ceiling == 0u);
        SX_REQUIRE(plain_gate.Stats().gate_checks == 2u);

        // Protection off, no gate: the ceiling refuses the first state and
        // defers both, so neither warms. With protection armed the cull-chain
        // state bypasses the ceiling and warms while the untagged state is
        // still deferred.
        PipelineWorkerPool ceiling_plain(1, 100);
        WarmStartPreloadCeiling ceiling_plain_limit(PreloadCeilingLimits{}, facts);
        const WarmupReport ceiling_plain_report = WarmPipelineShard(
            large, ceiling_plain, [](const PipelineBookEntry&) { return Status::Ok(); },
            &ceiling_plain_limit);
        SX_REQUIRE(ceiling_plain_report.warmed == 0u);
        SX_REQUIRE(ceiling_plain_report.deferred_by_ceiling == 2u);
        SX_REQUIRE(ceiling_plain_report.refused_by_memory_gate == 0u);

        PipelineWorkerPool ceiling_armed(1, 100);
        ceiling_armed.SetCullChainProtectionArmed(true);
        SX_REQUIRE(ceiling_armed.TagCullChainRole(0x9981ull, PsoChainRole::kDepthPyramid));
        WarmStartPreloadCeiling ceiling_armed_limit(PreloadCeilingLimits{}, facts);
        const WarmupReport ceiling_armed_report = WarmPipelineShard(
            large, ceiling_armed, [](const PipelineBookEntry&) { return Status::Ok(); },
            &ceiling_armed_limit);
        SX_REQUIRE(ceiling_armed_report.warmed == 1u);
        SX_REQUIRE(ceiling_armed_report.deferred_by_ceiling == 1u);
        SX_REQUIRE(ceiling_armed_report.refused_by_memory_gate == 0u);
        SX_REQUIRE(ceiling_armed_limit.admitted_bytes() == 0u);
    }

    // In-run preload: a protected cull-chain state is admitted even when the
    // frame pool remembers it bad, while the untagged bad state is refused and
    // the clean state is admitted.
    {
        PipelineWorkerPool pool(1, 100);
        pool.SetCullChainProtectionArmed(true);
        SX_REQUIRE(pool.TagCullChainRole(0x9971ull, PsoChainRole::kDepthPyramid));
        SX_REQUIRE(pool.TagCullChainRole(0x9972ull, PsoChainRole::kOcclusionCull));
        pool.MarkBad(0x9971ull);
        pool.MarkBad(0x9973ull);
        const PipelinePreloadPlan plan = PlanPipelinePreload(book, pool, nullptr);
        SX_REQUIRE(plan.stats.unique == 3u);
        SX_REQUIRE(plan.stats.admitted == 2u);
        SX_REQUIRE(plan.stats.refused == 1u);
        // With protection off the same bad states are both refused.
        pool.SetCullChainProtectionArmed(false);
        const PipelinePreloadPlan plain = PlanPipelinePreload(book, pool, nullptr);
        SX_REQUIRE(plain.stats.admitted == 1u);
        SX_REQUIRE(plain.stats.refused == 2u);
    }
}

// Issue #997: the two grace switches, the outcome names and the bounded hold
// semantics of the multi-frame compile grace.
void TheCompileGraceParsersAndNames() {
    SX_REQUIRE(PipelineCompileGraceFramesFromValue(nullptr) == 0u);
    SX_REQUIRE(PipelineCompileGraceFramesFromValue("") == 0u);
    SX_REQUIRE(PipelineCompileGraceFramesFromValue("0") == 0u);
    SX_REQUIRE(PipelineCompileGraceFramesFromValue("abc") == 0u);
    SX_REQUIRE(PipelineCompileGraceFramesFromValue("2") == 2u);
    SX_REQUIRE(PipelineCompileGraceFramesFromValue("120") == kMaxPipelineCompileGraceFrames);
    SX_REQUIRE(PipelineCompileGraceFramesFromValue("121") == kMaxPipelineCompileGraceFrames);

    SX_REQUIRE(PipelineCompileGraceMsFromValue(nullptr) == 0u);
    SX_REQUIRE(PipelineCompileGraceMsFromValue("") == 0u);
    SX_REQUIRE(PipelineCompileGraceMsFromValue("0") == 0u);
    SX_REQUIRE(PipelineCompileGraceMsFromValue("12x") == 0u);
    SX_REQUIRE(PipelineCompileGraceMsFromValue("250") == 250u);
    SX_REQUIRE(PipelineCompileGraceMsFromValue("99999") == kMaxPipelineCompileGraceMs);

    SX_REQUIRE(std::string(CompileGraceOutcomeName(CompileGraceOutcome::kOff)) == "off");
    SX_REQUIRE(std::string(CompileGraceOutcomeName(CompileGraceOutcome::kProtected)) ==
               "protected");
    SX_REQUIRE(std::string(CompileGraceOutcomeName(CompileGraceOutcome::kHeld)) == "held");
    SX_REQUIRE(std::string(CompileGraceOutcomeName(CompileGraceOutcome::kPromoted)) ==
               "promoted");
    SX_REQUIRE(std::string(CompileGraceOutcomeName(CompileGraceOutcome::kExpired)) == "expired");
}

// Issue #997: the disabled default drops on first sight; a held draw is
// promoted when its compile finishes inside the window; a hold past the frame
// or millisecond bound expires and falls back; a cull-chain draw under armed
// protection is answered protected and never held or dropped; and the hold cap
// evicts the oldest hold and counts it expired.
void TheCompileGraceHoldsPromotesAndExpires() {
    // Grace off: an untagged draw answers off and moves no counter, and a
    // cull-chain draw under armed protection answers protected and is counted.
    {
        PipelineCompileGrace off;
        SX_REQUIRE(!off.armed());
        SX_REQUIRE(off.Hold(0x9971ull, PsoChainRole::kNone, 1000) == CompileGraceOutcome::kOff);
        SX_REQUIRE(off.Promote(0x9971ull, PsoChainRole::kNone) == CompileGraceOutcome::kOff);
        SX_REQUIRE(off.Poll(0x9971ull, 1000) == CompileGraceOutcome::kOff);
        SX_REQUIRE(!off.IsHeld(0x9971ull));
        SX_REQUIRE(off.Stats().held == 0u);
        SX_REQUIRE(off.Stats().protected_holds == 0u);

        PipelineCompileGrace protected_off({}, /*cull_chain_protection_armed=*/true);
        SX_REQUIRE(protected_off.Hold(0x9971ull, PsoChainRole::kDepthPyramid, 1000) ==
                   CompileGraceOutcome::kProtected);
        SX_REQUIRE(protected_off.Hold(0x9972ull, PsoChainRole::kOcclusionCull, 1000) ==
                   CompileGraceOutcome::kProtected);
        SX_REQUIRE(protected_off.Hold(0x9973ull, PsoChainRole::kNone, 1000) ==
                   CompileGraceOutcome::kOff);
        SX_REQUIRE(protected_off.Stats().protected_holds == 2u);
        SX_REQUIRE(protected_off.Stats().held == 0u);
        SX_REQUIRE(protected_off.Stats().active == 0u);
        SX_REQUIRE(protected_off.Stats().expired == 0u);
    }

    // Frame bound of two frames: the hold survives one BeginFrame and expires on
    // the second, and a draw promoted inside the window counts one promotion.
    {
        PipelineCompileGrace grace({2, 0}, false);
        SX_REQUIRE(grace.armed());
        SX_REQUIRE(grace.limits().max_frames == 2u);
        SX_REQUIRE(grace.Hold(0x9971ull, PsoChainRole::kNone, 1000) == CompileGraceOutcome::kHeld);
        SX_REQUIRE(grace.Hold(0x9971ull, PsoChainRole::kNone, 1001) == CompileGraceOutcome::kHeld);
        SX_REQUIRE(grace.IsHeld(0x9971ull));
        const std::vector<uint64_t> keys = grace.HeldKeys();
        SX_REQUIRE(keys.size() == 1u && keys[0] == 0x9971ull);
        SX_REQUIRE(grace.Stats().held == 1u);
        SX_REQUIRE(grace.Stats().active == 1u);

        SX_REQUIRE(grace.BeginFrame(1010).empty());
        SX_REQUIRE(grace.frame() == 1u);
        SX_REQUIRE(grace.Poll(0x9971ull, 1010) == CompileGraceOutcome::kHeld);
        const std::vector<uint64_t> expired = grace.BeginFrame(1020);
        SX_REQUIRE(expired.size() == 1u && expired[0] == 0x9971ull);
        SX_REQUIRE(grace.frame() == 2u);
        SX_REQUIRE(!grace.IsHeld(0x9971ull));
        SX_REQUIRE(grace.Stats().expired == 1u);
        SX_REQUIRE(grace.Stats().active == 0u);
        SX_REQUIRE(grace.Poll(0x9971ull, 1020) == CompileGraceOutcome::kOff);

        SX_REQUIRE(grace.Hold(0x9972ull, PsoChainRole::kNone, 2000) == CompileGraceOutcome::kHeld);
        SX_REQUIRE(grace.BeginFrame(2010).empty());
        SX_REQUIRE(grace.Promote(0x9972ull, PsoChainRole::kNone) == CompileGraceOutcome::kPromoted);
        SX_REQUIRE(!grace.IsHeld(0x9972ull));
        SX_REQUIRE(grace.Stats().held == 2u);
        SX_REQUIRE(grace.Stats().promoted == 1u);
        SX_REQUIRE(grace.Stats().expired == 1u);
        SX_REQUIRE(grace.Stats().active == 0u);
        // Promoting a key that is not held moves no counter.
        SX_REQUIRE(grace.Promote(0x9972ull, PsoChainRole::kNone) == CompileGraceOutcome::kOff);
        SX_REQUIRE(grace.Stats().promoted == 1u);
    }

    // Millisecond bound with no frame bound: the clock decides at Poll and at
    // BeginFrame, and a hold that reaches the bound expires.
    {
        PipelineCompileGrace grace({0, 100}, false);
        SX_REQUIRE(grace.armed());
        SX_REQUIRE(grace.Hold(0x9971ull, PsoChainRole::kNone, 5000) ==
                   CompileGraceOutcome::kHeld);
        SX_REQUIRE(grace.Poll(0x9971ull, 5050) == CompileGraceOutcome::kHeld);
        SX_REQUIRE(grace.Poll(0x9971ull, 5100) == CompileGraceOutcome::kExpired);
        SX_REQUIRE(grace.Stats().expired == 1u);

        SX_REQUIRE(grace.Hold(0x9972ull, PsoChainRole::kNone, 5000) == CompileGraceOutcome::kHeld);
        SX_REQUIRE(grace.BeginFrame(5099).empty());
        const std::vector<uint64_t> expired = grace.BeginFrame(5100);
        SX_REQUIRE(expired.size() == 1u && expired[0] == 0x9972ull);
        SX_REQUIRE(grace.Stats().expired == 2u);
    }

    // A cull-chain draw under armed protection is never held and never expires,
    // even with both windows armed, so it is never dropped.
    {
        PipelineCompileGrace grace({1, 10}, true);
        SX_REQUIRE(grace.Hold(0x9971ull, PsoChainRole::kDepthPyramid, 100) ==
                   CompileGraceOutcome::kProtected);
        SX_REQUIRE(grace.Hold(0x9972ull, PsoChainRole::kOcclusionCull, 100) ==
                   CompileGraceOutcome::kProtected);
        SX_REQUIRE(!grace.IsHeld(0x9971ull));
        SX_REQUIRE(grace.Promote(0x9971ull, PsoChainRole::kDepthPyramid) ==
                   CompileGraceOutcome::kProtected);
        SX_REQUIRE(grace.BeginFrame(1000).empty());
        SX_REQUIRE(grace.Stats().held == 0u);
        SX_REQUIRE(grace.Stats().expired == 0u);
        SX_REQUIRE(grace.Stats().protected_holds == 2u);
    }

    // The hold cap: a new hold past the cap drops the oldest hold and counts it
    // expired, so the store never grows without bound.
    {
        PipelineCompileGrace grace({4, 0}, false, 2);
        SX_REQUIRE(grace.max_holds() == 2u);
        SX_REQUIRE(grace.Hold(0xa1ull, PsoChainRole::kNone, 100) == CompileGraceOutcome::kHeld);
        SX_REQUIRE(grace.Hold(0xa2ull, PsoChainRole::kNone, 100) == CompileGraceOutcome::kHeld);
        SX_REQUIRE(grace.Hold(0xa3ull, PsoChainRole::kNone, 100) == CompileGraceOutcome::kHeld);
        SX_REQUIRE(!grace.IsHeld(0xa1ull));
        SX_REQUIRE(grace.IsHeld(0xa2ull));
        SX_REQUIRE(grace.IsHeld(0xa3ull));
        SX_REQUIRE(grace.Stats().evicted == 1u);
        SX_REQUIRE(grace.Stats().expired == 1u);
        SX_REQUIRE(grace.Stats().active == 2u);
        const std::vector<uint64_t> held = grace.HeldKeys();
        SX_REQUIRE(held.size() == 2u && held[0] == 0xa2ull && held[1] == 0xa3ull);
        grace.Clear();
        SX_REQUIRE(grace.Stats().held == 0u);
        SX_REQUIRE(grace.frame() == 0u);
        SX_REQUIRE(grace.HeldKeys().empty());
    }
}

// Issue #997: over the real worker pool, frame gate and grace together: a
// non-lasting draw the frame budget defers is held across the frame boundary,
// the worker finishing inside the window promotes it on the ready answer, and a
// second draw whose window runs out expires and falls back.
void ADeferredDrawIsHeldAcrossFramesAndPromotedOrExpired() {
    BlockingSink sink;
    PipelineWorkerPool pool(1, 5000, kDefaultSlowPipelineMicros);
    PipelineFrameGateLimits limits;
    limits.frame_budget_ms = 25;
    PipelineFrameGate gate(limits);
    gate.BeginFrame();
    PipelineCompileGrace grace({3, 0}, false);
    SX_REQUIRE(grace.armed());

    const uint64_t held_key = 0x9971ull;
    SX_REQUIRE(pool.SubmitInFrame(held_key, 4096ull, [&sink]() { return sink.Run(); }, gate));
    SX_REQUIRE(pool.AwaitInFrame(held_key, gate).outcome == PipelineWait::kDeferred);
    SX_REQUIRE(grace.Hold(held_key, PsoChainRole::kNone, 1000) == CompileGraceOutcome::kHeld);
    SX_REQUIRE(grace.Stats().held == 1u);

    // Frame 2: the draw is still held while its compile runs and defers again.
    gate.BeginFrame();
    SX_REQUIRE(grace.BeginFrame(1010).empty());
    SX_REQUIRE(pool.AwaitInFrame(held_key, gate).outcome == PipelineWait::kDeferred);
    SX_REQUIRE(grace.Hold(held_key, PsoChainRole::kNone, 1010) == CompileGraceOutcome::kHeld);
    SX_REQUIRE(grace.Stats().held == 1u);

    // The worker finishes inside the frame window: the ready answer promotes.
    sink.Release();
    pool.Drain();
    gate.BeginFrame();
    SX_REQUIRE(grace.BeginFrame(1020).empty());
    SX_REQUIRE(pool.AwaitInFrame(held_key, gate).outcome == PipelineWait::kReady);
    SX_REQUIRE(grace.Promote(held_key, PsoChainRole::kNone) == CompileGraceOutcome::kPromoted);
    SX_REQUIRE(grace.Stats().promoted == 1u);
    SX_REQUIRE(grace.Stats().expired == 0u);
    SX_REQUIRE(grace.Stats().active == 0u);

    // A second deferred draw whose window runs out expires and leaves no hold.
    BlockingSink slow_sink;
    const uint64_t expired_key = 0x9972ull;
    SX_REQUIRE(pool.SubmitInFrame(expired_key, 4096ull, [&slow_sink]() { return slow_sink.Run(); },
                                  gate));
    SX_REQUIRE(grace.Hold(expired_key, PsoChainRole::kNone, 2000) == CompileGraceOutcome::kHeld);
    gate.BeginFrame();
    SX_REQUIRE(grace.BeginFrame(2010).empty());
    gate.BeginFrame();
    SX_REQUIRE(grace.BeginFrame(2020).empty());
    gate.BeginFrame();
    const std::vector<uint64_t> expired = grace.BeginFrame(2030);
    SX_REQUIRE(expired.size() == 1u && expired[0] == expired_key);
    SX_REQUIRE(!grace.IsHeld(expired_key));
    SX_REQUIRE(grace.Stats().expired == 1u);
    SX_REQUIRE(grace.Promote(expired_key, PsoChainRole::kNone) == CompileGraceOutcome::kOff);
    slow_sink.Release();
    pool.Drain();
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
    ThePreloadIsGatedByTheMemoryReserve();
    TheWarmupIsGatedByTheMemoryReserve();
    TheDeferredBuildStoreIsBounded();
    TheDeferredRetryAnswersFromTheKeyOnTheWorker();
    TheEvictedDeferredHolderRetryFallsBackToTheInlineCompile();
    TheCullChainRolesAndDropPolicyArePure();
    CullChainPsosAreNeverDroppedByResidency();
    CullChainPsosAreNeverSkippedByWarmupAndPreload();
    TheCompileGraceParsersAndNames();
    TheCompileGraceHoldsPromotesAndExpires();
    ADeferredDrawIsHeldAcrossFramesAndPromotedOrExpired();
    std::cout << "[test_i593_pipeline_frame_gate] all checks passed\n";
    return 0;
}
