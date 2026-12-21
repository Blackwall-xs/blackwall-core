// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #616: the bounded compile dispatcher.
//
// A fake compile sink stands in for the host's CreateGraphicsPipelineState and
// CreateComputePipelineState, so every case here is proven without a device: the
// switch parsing and its default, a bound that returns the named refusal with
// the compile-job slot handed back, a second submission of the same state
// refused without a new sink call, a late answer discarded once with no slot
// released twice and no slot handed out twice, an answer in time passed through,
// a zero bound that runs inline on the calling thread, a throwing job answered
// as a failed compile, a dispatcher destroyed while a compile is still parked,
// the device reference a job retains outliving the caller's own release, and a
// refusal before the compile thread entered its work (no slot named, no sink
// call). The parked cases wait for the job's work to publish its entry before
// the bound expires, on bounds far above thread startup, so none of them rests
// on host scheduling.

#include "sx_check.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gpu/pipeline_stall.h"

using namespace blackwall::gpu;

namespace {

using Clock = std::chrono::steady_clock;

void SleepMicros(uint64_t micros) {
    std::this_thread::sleep_for(std::chrono::microseconds(micros));
}

uint64_t MillisSince(Clock::time_point start) {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
}

// The bound the parked cases wait out. Thread startup and one lock must fit
// inside it many times over, even on a fully loaded host, so a refusal is
// never caused by a slow start; the parked assertions also wait for the job's
// work to enter the sink before they are made.
constexpr uint32_t kParkedBoundMs = 2000;
// The bound for a job the test releases itself after its work has entered: it
// only has to outlast the few checks the test makes before the release.
constexpr uint32_t kInTimeBoundMs = 20000;

// Polls `done` until it answers or fifteen seconds pass. A late answer runs on
// the parked thread, so the test waits for it rather than assuming it has
// landed.
bool WaitUntil(const std::function<bool()>& done) {
    const Clock::time_point start = Clock::now();
    while (!done()) {
        if (MillisSince(start) > 15000) return false;
        SleepMicros(1000);
    }
    return true;
}

// The fake compile sink: a driver call that either answers at once with a value
// of its own, or blocks until the test releases it. `Run` is what the job's work
// calls; `Discard` is what the job's discard hook calls for a value the caller
// never took.
struct FakeSink {
    std::mutex mutex;
    std::condition_variable cv;
    bool blocking = false;
    bool released = false;
    int32_t hr = 0;
    int payload = 0x616;
    std::atomic<uint64_t> calls{0};
    // Published inside Run before the sink blocks, so a test can wait for the
    // job's work to have entered the compile thread.
    std::atomic<uint64_t> entered{0};
    std::atomic<uint64_t> discards{0};
    std::atomic<void*> discarded{nullptr};
    std::atomic<std::thread::id> caller_thread{};

    FakeSink() = default;
    FakeSink(const FakeSink&) = delete;
    FakeSink& operator=(const FakeSink&) = delete;

    PipelineCompileAnswer Run() {
        calls.fetch_add(1, std::memory_order_relaxed);
        caller_thread.store(std::this_thread::get_id());
        entered.fetch_add(1, std::memory_order_release);
        if (blocking) {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait(lock, [this]() { return released; });
        }
        PipelineCompileAnswer answer;
        answer.hr = hr;
        answer.value = hr == 0 ? static_cast<void*>(&payload) : nullptr;
        return answer;
    }

    void Discard(void* value) {
        discarded.store(value);
        discards.fetch_add(1, std::memory_order_relaxed);
    }

    void Release() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            released = true;
        }
        cv.notify_all();
    }
};

// The host device a job's compile is issued on, as far as the dispatcher sees
// it: an object that answers AddRef and Release and counts its references. The
// test starts it at one reference, the caller's own.
struct MockDevice {
    std::atomic<uint32_t> refs{1};
    void AddRef() { refs.fetch_add(1, std::memory_order_relaxed); }
    void Release() { refs.fetch_sub(1, std::memory_order_acq_rel); }
};

PipelineCompileDispatcher::Job MakeJob(FakeSink& sink) {
    PipelineCompileDispatcher::Job job;
    job.work = [&sink]() { return sink.Run(); };
    job.discard = [&sink](void* value) { sink.Discard(value); };
    return job;
}

// A retained object whose only job is to report when the job record dropped it.
// A case whose compile thread exits without calling the sink has no counter to
// wait on, so the record's own death is the signal that the thread has left the
// test's gate.
std::shared_ptr<void> RetainProbe(std::atomic<uint64_t>& dropped) {
    return std::shared_ptr<void>(static_cast<void*>(&dropped), [&dropped](void*) {
        dropped.store(1u, std::memory_order_release);
    });
}

// One bounded run whose caller thread is joined, with the fact that the job's
// work entered the sink before the bound expired. The bound must be far above
// thread startup (kParkedBoundMs), and every parked assertion requires
// `entered`, so a loaded host cannot turn a parked case into a refusal before
// the work ran. `result` is written by the caller thread and read after join.
struct ParkedOutcome {
    PipelineCompileDispatcher::Result result;
    bool entered = false;
};

ParkedOutcome RunParked(PipelineCompileDispatcher& dispatcher, uint64_t state,
                        PipelineCompileDispatcher::Job job, FakeSink& sink,
                        PipelineCompileRole role, uint32_t wait_ms = kParkedBoundMs) {
    ParkedOutcome outcome;
    std::atomic<bool> returned{false};
    std::thread caller([&]() {
        outcome.result = dispatcher.Run(state, wait_ms, std::move(job), role);
        returned.store(true, std::memory_order_release);
    });
    WaitUntil([&]() {
        return sink.entered.load(std::memory_order_acquire) != 0u ||
               returned.load(std::memory_order_acquire);
    });
    outcome.entered = sink.entered.load(std::memory_order_acquire) != 0u;
    caller.join();
    return outcome;
}

// The same parked run with wait options: the device-removed predicate cases of
// issue #931 wait for the job's work to enter the sink before the predicate can
// answer true, so the gate slot and the late answer are both deterministic.
ParkedOutcome RunParkedOptions(PipelineCompileDispatcher& dispatcher, uint64_t state,
                               PipelineCompileDispatcher::Job job, FakeSink& sink,
                               PipelineCompileRole role, uint32_t wait_ms,
                               PipelineCompileWaitOptions options) {
    ParkedOutcome outcome;
    std::atomic<bool> returned{false};
    std::thread caller([&]() {
        outcome.result =
            dispatcher.Run(state, wait_ms, std::move(job), role, std::move(options));
        returned.store(true, std::memory_order_release);
    });
    WaitUntil([&]() {
        return sink.entered.load(std::memory_order_acquire) != 0u ||
               returned.load(std::memory_order_acquire);
    });
    outcome.entered = sink.entered.load(std::memory_order_acquire) != 0u;
    caller.join();
    return outcome;
}

// The environment spellings, the default that leaves the bound off, and the
// named refusal the refusal path returns.
void TheSwitchParsesAndDefaultsOff() {
    // The constants go through locals on purpose: comparing two constants is a
    // C4127 warning under the warnings policy.
    uint32_t default_bound = kDefaultPipelineStallMs;
    uint32_t ceiling = kMaxPipelineStallMs;
    uint32_t refusal_bits = kPipelineCompileStalledHrBits;
    int32_t refusal_hr = kPipelineCompileStalledHr;
    SX_REQUIRE(default_bound == 0u);
    SX_REQUIRE(PipelineStallMsFromValue(nullptr) == default_bound);
    SX_REQUIRE(PipelineStallMsFromValue("") == default_bound);
    SX_REQUIRE(PipelineStallMsFromValue("0") == default_bound);
    SX_REQUIRE(PipelineStallMsFromValue("250") == 250u);
    SX_REQUIRE(PipelineStallMsFromValue("60000") == ceiling);
    SX_REQUIRE(PipelineStallMsFromValue("60001") == default_bound);
    SX_REQUIRE(PipelineStallMsFromValue("abc") == default_bound);
    SX_REQUIRE(PipelineStallMsFromValue("25x") == default_bound);
    SX_REQUIRE(PipelineStallMsFromValue("-5") == default_bound);
    // SEVERITY_ERROR | FACILITY_ITF | 0x0616, the named refusal.
    SX_REQUIRE(refusal_bits == 0x80040616u);
    SX_REQUIRE(refusal_hr == static_cast<int32_t>(0x80040616u));
    SX_REQUIRE(std::string(PipelineCompileRoleName(PipelineCompileRole::kCaller)) == "caller");
    SX_REQUIRE(std::string(PipelineCompileRoleName(PipelineCompileRole::kWorker)) == "worker");
}

// The bound: the caller stops waiting at the switch's value with the named
// refusal, the gate slot comes back, the hook sees one line, and a second
// submission of the same state is refused with no new sink call.
void TheBoundRefusesAndHandsTheSlotBack() {
    PipelineCompileJobGate gate(2);
    FakeSink sink;
    sink.blocking = true;
    struct StallCall {
        uint64_t state = 0;
        uint32_t wait_ms = 0;
        uint32_t slot = 0;
        PipelineCompileRole role = PipelineCompileRole::kCaller;
    };
    std::mutex hook_mutex;
    std::vector<StallCall> stalls;
    PipelineCompileDispatcher dispatcher(
        gate, PipelineCompileDispatcher::Hooks{
                  [&](uint64_t state, uint32_t wait_ms, uint32_t slot, PipelineCompileRole role) {
                      std::lock_guard<std::mutex> lock(hook_mutex);
                      StallCall call;
                      call.state = state;
                      call.wait_ms = wait_ms;
                      call.slot = slot;
                      call.role = role;
                      stalls.push_back(call);
                  }});

    const uint64_t state = 0x6160a5a5ull;
    const Clock::time_point start = Clock::now();
    const ParkedOutcome parked =
        RunParked(dispatcher, state, MakeJob(sink), sink, PipelineCompileRole::kCaller);
    const uint64_t elapsed_ms = MillisSince(start);
    SX_REQUIRE(parked.entered);
    const PipelineCompileDispatcher::Result first = parked.result;

    SX_REQUIRE(first.stalled);
    SX_REQUIRE(!first.refused_before);
    SX_REQUIRE(!first.ok());
    SX_REQUIRE(first.hr == kPipelineCompileStalledHr);
    SX_REQUIRE(first.value == nullptr);
    SX_REQUIRE(first.wait_ms == kParkedBoundMs);
    SX_REQUIRE(first.slot < gate.cap());
    SX_REQUIRE(elapsed_ms >= kParkedBoundMs);
    SX_REQUIRE(elapsed_ms < 15000u);
    // The sink started on the job's own thread, not on this one.
    SX_REQUIRE(sink.calls.load() == 1u);
    SX_REQUIRE(sink.caller_thread.load() != std::this_thread::get_id());
    // No slot leak: the gate slot came back and the whole width is free.
    SX_REQUIRE(gate.in_flight() == 0u);
    const PipelineStallStats after_first = dispatcher.Stats();
    SX_REQUIRE(after_first.bounded == 1u);
    SX_REQUIRE(after_first.completed == 0u);
    SX_REQUIRE(after_first.stalled == 1u);
    SX_REQUIRE(after_first.parked_threads == 1u);
    SX_REQUIRE(after_first.slot_handovers == 1u);
    SX_REQUIRE(after_first.late == 0u);
    SX_REQUIRE(dispatcher.IsStalled(state));
    {
        std::lock_guard<std::mutex> lock(hook_mutex);
        SX_REQUIRE(stalls.size() == 1u);
        SX_REQUIRE(stalls[0].state == state);
        SX_REQUIRE(stalls[0].wait_ms == kParkedBoundMs);
        SX_REQUIRE(stalls[0].slot == first.slot);
        SX_REQUIRE(stalls[0].role == PipelineCompileRole::kCaller);
    }

    // The same state again: refused before any thread or sink call, whatever
    // the role it is asked from.
    const PipelineCompileDispatcher::Result second =
        dispatcher.Run(state, kParkedBoundMs, MakeJob(sink), PipelineCompileRole::kWorker);
    SX_REQUIRE(second.refused_before);
    SX_REQUIRE(!second.stalled);
    SX_REQUIRE(!second.ok());
    SX_REQUIRE(second.hr == kPipelineCompileStalledHr);
    SX_REQUIRE(second.value == nullptr);
    SX_REQUIRE(sink.calls.load() == 1u);
    SX_REQUIRE(gate.in_flight() == 0u);
    SX_REQUIRE(dispatcher.Stats().refused == 1u);
    SX_REQUIRE(dispatcher.Stats().bounded == 1u);
    {
        std::lock_guard<std::mutex> lock(hook_mutex);
        SX_REQUIRE(stalls.size() == 1u);
    }

    // Let the parked compile answer now. Its value is discarded once, the gate
    // does not lose a second slot, and the answer is counted as late.
    sink.Release();
    SX_REQUIRE(WaitUntil([&]() { return dispatcher.Stats().late == 1u; }));
    SX_REQUIRE(sink.discards.load() == 1u);
    SX_REQUIRE(sink.discarded.load() == static_cast<void*>(&sink.payload));
    SX_REQUIRE(gate.in_flight() == 0u);
    SX_REQUIRE(dispatcher.Stats().parked_threads == 1u);
    SX_REQUIRE(dispatcher.Stats().slot_handovers == 1u);
}

// The late answer must not free a slot a later compile is holding under the
// same index, and must not free its own twice. A second job is parked on the
// slot the handover returned; releasing the first sink must leave exactly one
// slot in flight and must not hand the same index out twice.
void ALateAnswerLeavesAnotherJobsSlotAlone() {
    PipelineCompileJobGate gate(2);
    FakeSink first_sink;
    first_sink.blocking = true;
    FakeSink second_sink;
    second_sink.blocking = true;
    PipelineCompileDispatcher dispatcher(gate);

    const uint64_t first_state = 0x61600001ull;
    const uint64_t second_state = 0x61600002ull;
    const ParkedOutcome first_parked =
        RunParked(dispatcher, first_state, MakeJob(first_sink), first_sink,
                  PipelineCompileRole::kCaller);
    SX_REQUIRE(first_parked.entered);
    const PipelineCompileDispatcher::Result first = first_parked.result;
    SX_REQUIRE(first.stalled);
    SX_REQUIRE(first.slot < gate.cap());
    SX_REQUIRE(gate.in_flight() == 0u);

    // The second job takes the slot the handover returned and stays parked
    // inside its sink. Its bound is far above the release the test makes once
    // the work has entered, and the entry is waited for before anything else.
    PipelineCompileDispatcher::Result second;
    std::thread second_caller([&]() {
        second = dispatcher.Run(second_state, kInTimeBoundMs, MakeJob(second_sink),
                                PipelineCompileRole::kWorker);
    });
    SX_REQUIRE(WaitUntil([&]() {
        return second_sink.entered.load(std::memory_order_acquire) != 0u &&
               gate.in_flight() == 1u;
    }));
    SX_REQUIRE(second_sink.calls.load() == 1u);
    SX_REQUIRE(gate.in_flight() == 1u);

    // The first parked compile answers now: it must discard its value and
    // release nothing, because the slot is the second job's.
    first_sink.Release();
    SX_REQUIRE(WaitUntil([&]() { return dispatcher.Stats().late == 1u; }));
    SX_REQUIRE(first_sink.discards.load() == 1u);
    SX_REQUIRE(second_sink.discards.load() == 0u);
    SX_REQUIRE(gate.in_flight() == 1u);

    // The first job held slot 0 and the second job took it from the handover,
    // so the one free slot is index 1. A probe must get that index: a duplicate
    // of the held one would mean the late answer freed the wrong slot.
    const uint32_t probe = gate.AcquireSlot();
    SX_REQUIRE(probe == 1u);
    SX_REQUIRE(gate.in_flight() == 2u);
    gate.ReleaseSlot(probe);
    SX_REQUIRE(gate.in_flight() == 1u);

    // The second job answers in time: its value is handed back and the slot
    // released exactly once.
    second_sink.Release();
    second_caller.join();
    SX_REQUIRE(second.ok());
    SX_REQUIRE(second.hr == 0);
    SX_REQUIRE(second.value == static_cast<void*>(&second_sink.payload));
    SX_REQUIRE(second_sink.discards.load() == 0u);
    SX_REQUIRE(gate.in_flight() == 0u);
    const PipelineStallStats stats = dispatcher.Stats();
    SX_REQUIRE(stats.completed == 1u);
    SX_REQUIRE(stats.stalled == 1u);
    SX_REQUIRE(stats.late == 1u);
    SX_REQUIRE(stats.parked_threads == 1u);
}

// An answer that arrives inside the bound is handed back with its slot, the
// driver's own HRESULT included, and nothing is discarded.
void AnAnswerInTimeIsHandedBack() {
    PipelineCompileJobGate gate(1);
    FakeSink sink;
    PipelineCompileDispatcher dispatcher(gate);
    const PipelineCompileDispatcher::Result ready =
        dispatcher.Run(0x61600010ull, 5000, MakeJob(sink), PipelineCompileRole::kCaller);
    SX_REQUIRE(ready.ok());
    SX_REQUIRE(!ready.stalled);
    SX_REQUIRE(!ready.refused_before);
    SX_REQUIRE(ready.hr == 0);
    SX_REQUIRE(ready.value == static_cast<void*>(&sink.payload));
    SX_REQUIRE(ready.slot == 0u);
    SX_REQUIRE(gate.in_flight() == 0u);
    SX_REQUIRE(sink.calls.load() == 1u);
    SX_REQUIRE(sink.discards.load() == 0u);
    const PipelineStallStats stats = dispatcher.Stats();
    SX_REQUIRE(stats.completed == 1u);
    SX_REQUIRE(stats.stalled == 0u);
    SX_REQUIRE(stats.parked_threads == 0u);
    SX_REQUIRE(stats.late == 0u);
    SX_REQUIRE(!dispatcher.IsStalled(0x61600010ull));

    // A driver refusal inside the bound is the job's own answer, not the
    // dispatcher's refusal, and it is not recorded as stalled.
    FakeSink refusing;
    refusing.hr = static_cast<int32_t>(0x80070057u);
    const PipelineCompileDispatcher::Result refused =
        dispatcher.Run(0x61600011ull, 5000, MakeJob(refusing), PipelineCompileRole::kWorker);
    SX_REQUIRE(refused.ok());
    SX_REQUIRE(refused.hr == refusing.hr);
    SX_REQUIRE(refused.value == nullptr);
    SX_REQUIRE(!dispatcher.IsStalled(0x61600011ull));
    SX_REQUIRE(gate.in_flight() == 0u);
}

// A zero bound is the unbounded call: the work runs inline on the calling
// thread, no job thread is parked, and the slot still comes back.
void AZeroBoundRunsInlineOnTheCaller() {
    PipelineCompileJobGate gate(1);
    PipelineCompileDispatcher dispatcher(gate);
    std::atomic<std::thread::id> ran_on{};
    int payload = 0x617;
    PipelineCompileDispatcher::Job job;
    job.work = [&]() -> PipelineCompileAnswer {
        ran_on.store(std::this_thread::get_id());
        PipelineCompileAnswer answer;
        answer.hr = 0;
        answer.value = &payload;
        return answer;
    };
    const PipelineCompileDispatcher::Result result =
        dispatcher.Run(0x61600020ull, 0, std::move(job), PipelineCompileRole::kCaller);
    SX_REQUIRE(result.ok());
    SX_REQUIRE(result.wait_ms == 0u);
    SX_REQUIRE(result.value == &payload);
    SX_REQUIRE(ran_on.load() == std::this_thread::get_id());
    SX_REQUIRE(gate.in_flight() == 0u);
    const PipelineStallStats stats = dispatcher.Stats();
    SX_REQUIRE(stats.completed == 1u);
    SX_REQUIRE(stats.parked_threads == 0u);
}

// A job that throws is a failed compile, not a terminated process, and its
// slot still comes back.
void AThrowingJobIsAFailedAnswer() {
    PipelineCompileJobGate gate(1);
    PipelineCompileDispatcher dispatcher(gate);
    volatile bool boom = true;
    PipelineCompileDispatcher::Job job;
    job.work = [&boom]() -> PipelineCompileAnswer {
        if (boom) throw std::runtime_error("the compile threw");
        return PipelineCompileAnswer{};
    };
    const PipelineCompileDispatcher::Result result =
        dispatcher.Run(0x61600030ull, 5000, std::move(job), PipelineCompileRole::kCaller);
    SX_REQUIRE(result.ok());
    SX_REQUIRE(result.hr == static_cast<int32_t>(0x80004005u));
    SX_REQUIRE(result.value == nullptr);
    SX_REQUIRE(gate.in_flight() == 0u);
}

// The worker role reaches the hook. The barrier is the path the shim reads to
// tell a pool worker's compile from the title's own.
void TheWorkerRoleReachesTheHook() {
    PipelineCompileJobGate gate(1);
    FakeSink sink;
    sink.blocking = true;
    std::atomic<int> seen_role{-1};
    std::atomic<uint32_t> seen_wait{0};
    PipelineCompileDispatcher dispatcher(
        gate, PipelineCompileDispatcher::Hooks{
                  [&](uint64_t /*state*/, uint32_t wait_ms, uint32_t /*slot*/,
                      PipelineCompileRole role) {
                      seen_wait.store(wait_ms);
                      seen_role.store(role == PipelineCompileRole::kWorker ? 1 : 0);
                  }});
    const ParkedOutcome parked =
        RunParked(dispatcher, 0x61600040ull, MakeJob(sink), sink, PipelineCompileRole::kWorker);
    SX_REQUIRE(parked.entered);
    const PipelineCompileDispatcher::Result result = parked.result;
    SX_REQUIRE(result.stalled);
    SX_REQUIRE(seen_role.load() == 1);
    SX_REQUIRE(seen_wait.load() == kParkedBoundMs);
    sink.Release();
    SX_REQUIRE(WaitUntil([&]() { return sink.discards.load() == 1u; }));
    SX_REQUIRE(gate.in_flight() == 0u);
}

// The job record owns the device reference the way it owns its root signature:
// the caller may release its own reference the moment it receives the refusal,
// and the parked compile's device survives until the record dies with its
// compile thread. The in-time path and the inline path drop the reference when
// the record dies at the end of the call.
void TheRetainedDeviceOutlivesTheCaller() {
    PipelineCompileJobGate gate(1);
    PipelineCompileDispatcher dispatcher(gate);

    // Parked: the caller expires and drops its own reference at once.
    MockDevice device;
    SX_REQUIRE(device.refs.load() == 1u);
    FakeSink sink;
    sink.blocking = true;
    PipelineCompileDispatcher::Job job = MakeJob(sink);
    job.retained = RetainComObject(&device);
    SX_REQUIRE(job.retained.get() == static_cast<void*>(&device));
    SX_REQUIRE(device.refs.load() == 2u);

    const ParkedOutcome parked =
        RunParked(dispatcher, 0x61600060ull, std::move(job), sink, PipelineCompileRole::kCaller);
    SX_REQUIRE(parked.entered);
    const PipelineCompileDispatcher::Result stalled = parked.result;
    SX_REQUIRE(stalled.stalled);
    device.Release();
    SX_REQUIRE(device.refs.load() == 1u);
    // Let the parked compile answer: the late answer is discarded, and the
    // record that dies with its compile thread drops the last reference.
    sink.Release();
    SX_REQUIRE(WaitUntil([&]() { return sink.discards.load() == 1u; }));
    SX_REQUIRE(WaitUntil([&]() { return device.refs.load() == 0u; }));
    SX_REQUIRE(device.refs.load() == 0u);
    SX_REQUIRE(gate.in_flight() == 0u);

    // In time: the reference is held for the length of the call and dropped
    // when the record dies at the end of it.
    MockDevice ready_device;
    FakeSink immediate;
    PipelineCompileDispatcher::Job ready_job = MakeJob(immediate);
    ready_job.retained = RetainComObject(&ready_device);
    SX_REQUIRE(ready_device.refs.load() == 2u);
    const PipelineCompileDispatcher::Result ready =
        dispatcher.Run(0x61600061ull, 5000, std::move(ready_job), PipelineCompileRole::kCaller);
    SX_REQUIRE(ready.ok());
    SX_REQUIRE(ready_device.refs.load() == 1u);
    ready_device.Release();
    SX_REQUIRE(ready_device.refs.load() == 0u);

    // Inline: a zero bound drops the reference when the call returns too.
    MockDevice inline_device;
    PipelineCompileDispatcher::Job inline_job = MakeJob(immediate);
    inline_job.retained = RetainComObject(&inline_device);
    const PipelineCompileDispatcher::Result inlined =
        dispatcher.Run(0x61600062ull, 0, std::move(inline_job), PipelineCompileRole::kCaller);
    SX_REQUIRE(inlined.ok());
    SX_REQUIRE(inline_device.refs.load() == 1u);
    inline_device.Release();
    SX_REQUIRE(inline_device.refs.load() == 0u);
}

// The parked thread holds the last reference to the job's shared state, so a
// dispatcher destroyed before the sink is released is safe: the late answer is
// still discarded once and no lock of the dispatcher is touched.
void TheDispatcherMayGoBeforeTheParkedAnswer() {
    PipelineCompileJobGate gate(1);
    FakeSink sink;
    sink.blocking = true;
    uint32_t stalled_slot = gate.cap();
    {
        PipelineCompileDispatcher dispatcher(gate);
        // The work entered the sink before the bound (RunParked requires it),
        // so the compile thread held the gate slot when the caller expired and
        // the handover returned that slot.
        const ParkedOutcome parked =
            RunParked(dispatcher, 0x61600050ull, MakeJob(sink), sink,
                      PipelineCompileRole::kCaller);
        SX_REQUIRE(parked.entered);
        SX_REQUIRE(parked.result.stalled);
        SX_REQUIRE(gate.in_flight() == 0u);
        stalled_slot = parked.result.slot;
    }
    // The dispatcher is gone; the gate slot was already handed back.
    SX_REQUIRE(stalled_slot < gate.cap());
    SX_REQUIRE(gate.in_flight() == 0u);
    sink.Release();
    SX_REQUIRE(WaitUntil([&]() { return sink.discards.load() == 1u; }));
    SX_REQUIRE(sink.discards.load() == 1u);
    SX_REQUIRE(sink.discarded.load() == static_cast<void*>(&sink.payload));
    SX_REQUIRE(gate.in_flight() == 0u);
    // The slot is still usable afterwards: the gate's width is whole.
    const uint32_t slot = gate.AcquireSlot();
    SX_REQUIRE(slot < gate.cap());
    SX_REQUIRE(gate.in_flight() == 1u);
    gate.ReleaseSlot(slot);
    SX_REQUIRE(gate.in_flight() == 0u);
}

// Issue #931: a device-removed predicate that turns true returns the named
// device-lost result before the stall bound, hands the gate slot back to 0, and
// leaves no compile thread parked: the late answer is discarded once and the
// thread that owned the record exits.
void ADeviceRemovePredicateReturnsBeforeTheBound() {
    PipelineCompileJobGate gate(2);
    FakeSink sink;
    sink.blocking = true;
    PipelineCompileDispatcher dispatcher(gate);
    std::atomic<uint64_t> polls{0};
    std::atomic<uint64_t> record_dropped{0};
    constexpr uint32_t kPollMs = 10;

    PipelineCompileWaitOptions options;
    options.poll_ms = kPollMs;
    options.device_removed = [&](std::string* out_reason) -> bool {
        polls.fetch_add(1, std::memory_order_relaxed);
        // The job holds its gate slot and is blocked in the sink before the
        // predicate answers true, so the handover and late-answer paths are
        // the ones exercised.
        if (sink.entered.load(std::memory_order_acquire) == 0u) return false;
        if (out_reason != nullptr) *out_reason = "device-removed";
        return true;
    };

    const uint64_t state = 0x61600080ull;
    PipelineCompileDispatcher::Job job = MakeJob(sink);
    job.retained = RetainProbe(record_dropped);
    const Clock::time_point start = Clock::now();
    const ParkedOutcome parked = RunParkedOptions(
        dispatcher, state, std::move(job), sink, PipelineCompileRole::kCaller,
        kParkedBoundMs, std::move(options));
    const uint64_t elapsed_ms = MillisSince(start);
    SX_REQUIRE(parked.entered);
    const PipelineCompileDispatcher::Result result = parked.result;

    SX_REQUIRE(result.device_lost);
    SX_REQUIRE(!result.stalled);
    SX_REQUIRE(!result.refused_before);
    SX_REQUIRE(!result.ok());
    SX_REQUIRE(result.hr == kPipelineCompileDeviceLostHr);
    SX_REQUIRE(result.device_lost_reason == "device-removed");
    SX_REQUIRE(result.value == nullptr);
    SX_REQUIRE(result.slot < gate.cap());
    SX_REQUIRE(result.wait_ms == kParkedBoundMs);
    SX_REQUIRE(elapsed_ms < kParkedBoundMs);
    SX_REQUIRE(polls.load() >= 1u);
    SX_REQUIRE(gate.in_flight() == 0u);
    SX_REQUIRE(dispatcher.IsStalled(state) == false);
    const PipelineStallStats stats = dispatcher.Stats();
    SX_REQUIRE(stats.bounded == 1u);
    SX_REQUIRE(stats.completed == 0u);
    SX_REQUIRE(stats.stalled == 0u);
    SX_REQUIRE(stats.parked_threads == 0u);
    SX_REQUIRE(stats.device_lost == 1u);
    SX_REQUIRE(stats.slot_handovers == 1u);
    SX_REQUIRE(stats.poll_iterations >= 1u);

    // Let the abandoned compile answer: its value is discarded once and the
    // record's death proves no thread is left parked on the caller or gate.
    sink.Release();
    SX_REQUIRE(WaitUntil([&]() { return sink.discards.load() == 1u; }));
    SX_REQUIRE(
        WaitUntil([&]() { return record_dropped.load(std::memory_order_acquire) == 1u; }));
    SX_REQUIRE(sink.discarded.load() == static_cast<void*>(&sink.payload));
    SX_REQUIRE(gate.in_flight() == 0u);
    SX_REQUIRE(dispatcher.Stats().late == 1u);
    SX_REQUIRE(dispatcher.Stats().parked_threads == 0u);
}

// Issue #931: a predicate that stays false keeps the existing timeout path: the
// caller waits out the bound, answers the stalled refusal, records the state
// and hands the gate slot back.
void AFalseDeviceRemovePredicateKeepsTheStallBound() {
    PipelineCompileJobGate gate(1);
    FakeSink sink;
    sink.blocking = true;
    PipelineCompileDispatcher dispatcher(gate);
    std::atomic<uint64_t> polls{0};

    PipelineCompileWaitOptions options;
    options.poll_ms = 10;
    options.device_removed = [&](std::string* /*out_reason*/) -> bool {
        polls.fetch_add(1, std::memory_order_relaxed);
        return false;
    };

    const uint64_t state = 0x61600081ull;
    const Clock::time_point start = Clock::now();
    const ParkedOutcome parked =
        RunParkedOptions(dispatcher, state, MakeJob(sink), sink, PipelineCompileRole::kWorker,
                         kParkedBoundMs, std::move(options));
    const uint64_t elapsed_ms = MillisSince(start);
    SX_REQUIRE(parked.entered);
    const PipelineCompileDispatcher::Result result = parked.result;

    SX_REQUIRE(result.stalled);
    SX_REQUIRE(!result.device_lost);
    SX_REQUIRE(!result.refused_before);
    SX_REQUIRE(!result.ok());
    SX_REQUIRE(result.hr == kPipelineCompileStalledHr);
    SX_REQUIRE(result.device_lost_reason.empty());
    SX_REQUIRE(result.value == nullptr);
    SX_REQUIRE(result.slot < gate.cap());
    SX_REQUIRE(elapsed_ms >= kParkedBoundMs);
    SX_REQUIRE(elapsed_ms < 15000u);
    SX_REQUIRE(polls.load() >= 1u);
    SX_REQUIRE(gate.in_flight() == 0u);
    SX_REQUIRE(dispatcher.IsStalled(state));
    const PipelineStallStats stats = dispatcher.Stats();
    SX_REQUIRE(stats.stalled == 1u);
    SX_REQUIRE(stats.parked_threads == 1u);
    SX_REQUIRE(stats.device_lost == 0u);
    SX_REQUIRE(stats.slot_handovers == 1u);
    SX_REQUIRE(stats.poll_iterations >= 1u);

    sink.Release();
    SX_REQUIRE(WaitUntil([&]() { return dispatcher.Stats().late == 1u; }));
    SX_REQUIRE(sink.discards.load() == 1u);
    SX_REQUIRE(gate.in_flight() == 0u);
}

// Issue #931: a device removal during one compile leaves no stale refusal, so
// the same state compiles on a healthy device afterwards and the gate returns
// to zero in both cases.
void AHealthyCompileSucceedsAfterADeviceRemovedOne() {
    PipelineCompileJobGate gate(2);
    FakeSink lost_sink;
    lost_sink.blocking = true;
    PipelineCompileDispatcher dispatcher(gate);
    std::atomic<uint64_t> record_dropped{0};

    PipelineCompileWaitOptions options;
    options.poll_ms = 10;
    options.device_removed = [&](std::string* out_reason) -> bool {
        if (lost_sink.entered.load(std::memory_order_acquire) == 0u) return false;
        if (out_reason != nullptr) *out_reason = "device-removed";
        return true;
    };

    const uint64_t state = 0x61600082ull;
    PipelineCompileDispatcher::Job lost_job = MakeJob(lost_sink);
    lost_job.retained = RetainProbe(record_dropped);
    const ParkedOutcome parked =
        RunParkedOptions(dispatcher, state, std::move(lost_job), lost_sink,
                         PipelineCompileRole::kCaller, kParkedBoundMs, std::move(options));
    SX_REQUIRE(parked.entered);
    SX_REQUIRE(parked.result.device_lost);
    SX_REQUIRE(!parked.result.stalled);
    SX_REQUIRE(parked.result.hr == kPipelineCompileDeviceLostHr);
    SX_REQUIRE(gate.in_flight() == 0u);
    SX_REQUIRE(!dispatcher.IsStalled(state));

    lost_sink.Release();
    SX_REQUIRE(WaitUntil([&]() { return lost_sink.discards.load() == 1u; }));
    SX_REQUIRE(
        WaitUntil([&]() { return record_dropped.load(std::memory_order_acquire) == 1u; }));
    SX_REQUIRE(gate.in_flight() == 0u);

    // Same state, healthy device: a plain bounded compile succeeds and the gate
    // is whole again.
    FakeSink healthy;
    const PipelineCompileDispatcher::Result next =
        dispatcher.Run(state, 5000, MakeJob(healthy), PipelineCompileRole::kCaller);
    SX_REQUIRE(next.ok());
    SX_REQUIRE(!next.stalled);
    SX_REQUIRE(!next.device_lost);
    SX_REQUIRE(next.hr == 0);
    SX_REQUIRE(next.value == static_cast<void*>(&healthy.payload));
    SX_REQUIRE(healthy.calls.load() == 1u);
    SX_REQUIRE(gate.in_flight() == 0u);
    const PipelineStallStats stats = dispatcher.Stats();
    SX_REQUIRE(stats.device_lost == 1u);
    SX_REQUIRE(stats.completed == 1u);
    SX_REQUIRE(stats.stalled == 0u);
}

// A refusal that lands before the compile thread has entered its work names the
// gate's cap as the slot (the job held none at expiry), runs no sink call and
// is still counted as one stalled compile with one parked thread. The test
// saturates the gate itself, so the compile thread cannot take a slot before
// the bound expires whatever the host's thread-start timing.
void ARefusalBeforeWorkNamesNoSlotAndRunsNothing() {
    PipelineCompileJobGate gate(1);
    FakeSink sink;
    sink.blocking = true;
    PipelineCompileDispatcher dispatcher(gate);
    std::atomic<uint64_t> record_dropped{0};

    PipelineCompileDispatcher::Job job = MakeJob(sink);
    job.retained = RetainProbe(record_dropped);

    const uint32_t held = gate.AcquireSlot();
    SX_REQUIRE(gate.in_flight() == 1u);
    const uint64_t state = 0x61600070ull;
    const PipelineCompileDispatcher::Result result =
        dispatcher.Run(state, 100, std::move(job), PipelineCompileRole::kCaller);
    SX_REQUIRE(result.stalled);
    SX_REQUIRE(!result.refused_before);
    SX_REQUIRE(result.slot == gate.cap());
    SX_REQUIRE(result.hr == kPipelineCompileStalledHr);
    SX_REQUIRE(result.value == nullptr);
    SX_REQUIRE(result.wait_ms == 100u);
    SX_REQUIRE(dispatcher.IsStalled(state));
    const PipelineStallStats parked = dispatcher.Stats();
    SX_REQUIRE(parked.bounded == 1u);
    SX_REQUIRE(parked.completed == 0u);
    SX_REQUIRE(parked.stalled == 1u);
    SX_REQUIRE(parked.parked_threads == 1u);
    SX_REQUIRE(parked.slot_handovers == 0u);
    SX_REQUIRE(parked.late == 0u);
    SX_REQUIRE(sink.calls.load() == 0u);

    // Letting the gate go frees the compile thread, which finds the record
    // abandoned, hands its slot back and never runs the work. The record's
    // retained probe reports the thread out of the test's gate.
    gate.ReleaseSlot(held);
    SX_REQUIRE(
        WaitUntil([&]() { return record_dropped.load(std::memory_order_acquire) == 1u; }));
    SX_REQUIRE(gate.in_flight() == 0u);
    SX_REQUIRE(sink.calls.load() == 0u);
    SX_REQUIRE(sink.discards.load() == 0u);
    SX_REQUIRE(dispatcher.Stats().late == 0u);

    // The state stays refused: a second submission runs nothing and starts no
    // thread.
    const PipelineCompileDispatcher::Result again =
        dispatcher.Run(state, kParkedBoundMs, MakeJob(sink), PipelineCompileRole::kWorker);
    SX_REQUIRE(again.refused_before);
    SX_REQUIRE(!again.stalled);
    SX_REQUIRE(sink.calls.load() == 0u);
    SX_REQUIRE(gate.in_flight() == 0u);
    SX_REQUIRE(dispatcher.Stats().refused == 1u);
}

}  // namespace

int main() {
    TheSwitchParsesAndDefaultsOff();
    TheBoundRefusesAndHandsTheSlotBack();
    ALateAnswerLeavesAnotherJobsSlotAlone();
    AnAnswerInTimeIsHandedBack();
    AZeroBoundRunsInlineOnTheCaller();
    AThrowingJobIsAFailedAnswer();
    TheWorkerRoleReachesTheHook();
    TheRetainedDeviceOutlivesTheCaller();
    TheDispatcherMayGoBeforeTheParkedAnswer();
    ARefusalBeforeWorkNamesNoSlotAndRunsNothing();
    ADeviceRemovePredicateReturnsBeforeTheBound();
    AFalseDeviceRemovePredicateKeepsTheStallBound();
    AHealthyCompileSucceedsAfterADeviceRemovedOne();
    std::cout << "[test_i616_pipeline_compile_stall] all checks passed\n";
    return 0;
}
