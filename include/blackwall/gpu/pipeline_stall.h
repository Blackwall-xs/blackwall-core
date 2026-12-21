// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #616: a bounded compile dispatcher for the host driver's pipeline-state
// calls.
//
// A title creates thousands of pipeline states, and the one failure the runtime
// cannot survive is a host compile that never returns. The exception guard
// around the driver call (pso_seh_guard.h) claims faults only, and the pool's
// bounded wait answers by compiling on the guest's own thread - which is the
// same call that can hang. A driver call that never returns used to hold its
// caller, and one of the compile-job gate's slots, for the rest of the run.
//
// `BLACKWALL_PIPELINE_STALL_MS` puts a bound on that wait. The dispatcher below
// is the bound. A caller hands over a job - its own copies of the description,
// the modules it names and the slot the built state belongs in - and the job
// runs on a dedicated compile thread that takes one numbered slot of the
// compile-job gate and answers by value. The caller waits at most `wait_ms`:
//
//   - an answer that arrives in time is handed back with the gate slot, and the
//     compile thread is joined;
//   - a job still running when the bound expires is abandoned. The caller
//     answers the named refusal `kPipelineCompileStalledHr`, the job's state is
//     recorded as stalled so the same state is refused again with no new thread
//     and no new driver call, and the gate slot the job held is handed back to
//     the caller, so one compile that never returns cannot starve the gate;
//   - the parked compile thread is counted and never joined. When it finally
//     answers, its value goes to the job's `discard` hook under the job's own
//     lock, the gate slot is not released a second time, and the late answer is
//     counted.
//
// Lifetime: a parked thread never touches the dispatcher object again. Its
// counters, its refused-state record and its hooks live in a shared block the
// job holds a reference to, so a dispatcher destroyed while a compile is parked
// is safe, and a compile that never returns leaks its job state and its thread
// by design.
//
// Device lifetime: the job record also owns every reference the job keeps to a
// reference-counted driver object its work runs against, the host device the
// compile is issued on, through `Job::retained`, which the shim builds with
// `RetainComObject`. The object's AddRef is taken when the job is built and its
// Release runs when the job record dies: after an answer in time, on every
// abandoned path, and on the detached compile thread once a parked compile
// finally returns. A caller that receives `kPipelineCompileStalledHr` may
// release or destroy its device at once, because the parked compile's own
// reference keeps the device alive underneath it. A compile that never returns
// keeps its device reference, like its job state and its thread, by design.
//
// Issue #931: the caller may pass a device-removed predicate with the wait.
// The predicate is asked outside the job record's lock at most once per poll
// interval while the caller waits on an unfinished compile, and a poll never
// starts past the wait bound. When it answers true the caller returns the named
// device-lost refusal `kPipelineCompileDeviceLostHr` with the removal reason it
// reported, releases the gate slot the same way the expiry path does, and does
// not remember the state as stalled: a device removal is not the state's fault,
// so the same state may compile later on a healthy device. A predicate that is
// unset or stays false leaves the stall bound and the refusal path unchanged.
//
// With `wait_ms` zero nothing here runs a thread: the job runs inline on the
// calling thread, which is the unbounded call the runtime had before the switch
// existed. The switch's default is zero.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "blackwall/gpu/pipeline_pool.h"

namespace blackwall::gpu {

// The switch: milliseconds a caller waits for a host pipeline compile before it
// refuses the state. `0` (the default) turns the bound off.
inline constexpr std::string_view kPipelineStallEnvVar = "BLACKWALL_PIPELINE_STALL_MS";
// Off: the unbounded call and the caller's wait are the ones the runtime had.
inline constexpr uint32_t kDefaultPipelineStallMs = 0;
// The largest bound a published value may ask for, matching the pool wait.
inline constexpr uint32_t kMaxPipelineStallMs = 60000;

// A plain decimal in [1, kMaxPipelineStallMs]; zero, empty, non-decimal or a
// value above the ceiling is the default (the bound off).
uint32_t PipelineStallMsFromValue(const char* value);

// The refusal a compile that did not answer within the bound returns:
// SEVERITY_ERROR | FACILITY_ITF with code 0x0616. Defined as a constant here so
// the core needs no Windows SDK, and spelled in the shim where it is returned.
inline constexpr uint32_t kPipelineCompileStalledHrBits = 0x80040616u;
inline constexpr int32_t kPipelineCompileStalledHr =
    static_cast<int32_t>(kPipelineCompileStalledHrBits);

// Issue #931: the refusal a compile that was waiting when the device was
// removed returns: DXGI_ERROR_DEVICE_REMOVED. Defined as a constant here so the
// core needs no Windows or DXGI header, and spelled in the shim where it is
// returned. A shim whose device reports its own removal reason answers that
// reason instead.
inline constexpr uint32_t kPipelineCompileDeviceLostHrBits = 0x887A0005u;
inline constexpr int32_t kPipelineCompileDeviceLostHr =
    static_cast<int32_t>(kPipelineCompileDeviceLostHrBits);

// Which thread submitted the job: the title's own, or one of the pipeline
// pool's workers (see `OnPipelineWorkerThread`).
enum class PipelineCompileRole : uint8_t { kCaller, kWorker };
const char* PipelineCompileRoleName(PipelineCompileRole role) noexcept;

// Issue #616: one reference to a COM-style driver object, taken now and dropped
// by the object's own Release when the last holder of the returned pointer
// goes. The reference travels with the job record that holds it, so it is
// dropped on every path the record dies on and never earlier.
template <typename T>
std::shared_ptr<T> RetainComObject(T* object) {
    if (object == nullptr) return nullptr;
    object->AddRef();
    return std::shared_ptr<T>(object, [](T* held) {
        if (held != nullptr) held->Release();
    });
}

// One answer a job hands back: the compile's own result and the value it
// produced, by value, so the compile thread never writes through a pointer the
// caller still holds.
struct PipelineCompileAnswer {
    int32_t hr = 0;
    void* value = nullptr;
};

// Issue #931: the optional device-removed predicate a bounded wait carries. It
// answers true when the device the compile is issued on is gone, and may write
// a short reason description through `out_reason`. The wait asks it outside the
// job record's lock, at most once per poll interval, and only while the job is
// still running. A predicate that throws is read as false.
using PipelineCompileDeviceRemovedPredicate = std::function<bool(std::string* out_reason)>;

// Issue #931: the options one bounded wait carries. An empty predicate keeps the
// wait the single bounded wait it was, with no poll at all. `poll_ms` zero keeps
// `kDefaultPipelineDevicePollMs` so a poll interval of zero cannot spin.
struct PipelineCompileWaitOptions {
    PipelineCompileDeviceRemovedPredicate device_removed;
    uint32_t poll_ms = kDefaultPipelineDevicePollMs;
};

struct PipelineStallStats {
    uint64_t bounded = 0;         // jobs run under a bound or inline by request
    uint64_t completed = 0;       // jobs that answered within the bound
    uint64_t stalled = 0;         // jobs whose caller stopped waiting at the bound
    uint64_t parked_threads = 0;  // compile threads left parked by design
    uint64_t late = 0;            // parked jobs that answered after the refusal
    uint64_t refused = 0;         // submissions refused because the state had stalled
    uint64_t slot_handovers = 0;  // gate slots the caller took back from a parked job
    uint64_t device_lost = 0;     // Issue #931: jobs answered by the removal predicate
    uint64_t poll_iterations = 0;  // Issue #931: device-removed predicate polls run
};

class PipelineCompileDispatcher {
public:
    // One compile job. Everything the work touches is its own: the shim built
    // it from copies, so a parked job never reads the caller's stack.
    struct Job {
        // Issue #616: the device the compile is issued on, retained with
        // `RetainComObject` so it outlives a caller that released it on the
        // refusal. Declared first so it is the last member the job record
        // drops: the work and everything it owns are destroyed while the
        // device reference is still held.
        std::shared_ptr<void> retained;
        // Runs on the job's own thread (or on the calling thread when the bound
        // is zero). An exception is caught and answered with E_FAIL.
        std::function<PipelineCompileAnswer()> work;
        // Frees a value the caller never took: the answer of a job that was
        // abandoned before it answered.
        std::function<void(void*)> discard;
    };

    struct Result {
        // The bound expired and the caller stopped waiting: `hr` is
        // kPipelineCompileStalledHr and `value` is null.
        bool stalled = false;
        // The state had already stalled; nothing was started and no work ran.
        bool refused_before = false;
        // Issue #931: the device-removed predicate answered true while the
        // caller waited: `hr` is kPipelineCompileDeviceLostHr (or the shim's
        // own removal reason) and `device_lost_reason` is what it reported.
        bool device_lost = false;
        // The job's own answer, or the refusal.
        int32_t hr = 0;
        // The value the job produced. Valid only when `ok()` is true.
        void* value = nullptr;
        // The compile-job gate slot the job took: its index in [0, cap()), or
        // `cap()` when the job held none at the moment of expiry.
        uint32_t slot = 0;
        uint32_t wait_ms = 0;
        // Issue #931: the reason the removal predicate reported, or empty.
        std::string device_lost_reason;

        bool ok() const noexcept { return !stalled && !refused_before && !device_lost; }
    };

    struct Hooks {
        // One call per expiry, on the waiting thread: the slot is the gate slot
        // the parked job held, or the gate's cap when it held none. The shim
        // prints its `compile_stalled` line here and records the state as bad
        // in the pipeline journal.
        std::function<void(uint64_t state, uint32_t wait_ms, uint32_t slot,
                           PipelineCompileRole role)>
            on_stall;
    };

    // `gate` must outlive every compile that can still answer: the shim's gate
    // is a function-local static of the process, and a caller that destroys the
    // gate before the dispatcher's parked threads have answered breaks that.
    explicit PipelineCompileDispatcher(PipelineCompileJobGate& gate, Hooks hooks = {});
    ~PipelineCompileDispatcher();

    PipelineCompileDispatcher(const PipelineCompileDispatcher&) = delete;
    PipelineCompileDispatcher& operator=(const PipelineCompileDispatcher&) = delete;

    // Runs one job under a bound. A state already remembered as stalled is
    // refused with no thread started and no work run. Issue #931: `options`
    // may carry a device-removed predicate polled while the caller waits.
    Result Run(uint64_t state, uint32_t wait_ms, Job job, PipelineCompileRole role,
               PipelineCompileWaitOptions options = {});

    bool IsStalled(uint64_t state) const;
    PipelineStallStats Stats() const;

private:
    struct Shared;
    struct Record;
    // The compile thread's body. A static member so it can reach `Record` and
    // `Shared` without either leaving the class.
    static void RunJob(std::shared_ptr<Record> record);
    std::shared_ptr<Shared> shared_;
};

}  // namespace blackwall::gpu
