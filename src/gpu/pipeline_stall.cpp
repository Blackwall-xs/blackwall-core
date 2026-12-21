// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #616: the bounded compile dispatcher. The design and the lifetime rules
// are stated in the header.

#include "blackwall/gpu/pipeline_stall.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>

namespace blackwall::gpu {

namespace {

// The answer a work function that threw is given, so a compile that throws
// inside the job is a failed compile and not a terminated process.
constexpr int32_t kPipelineCompileThrewHr = static_cast<int32_t>(0x80004005u);

}  // namespace

uint32_t PipelineStallMsFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') return kDefaultPipelineStallMs;
    uint64_t parsed = 0;
    for (const char* p = value; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return kDefaultPipelineStallMs;
        parsed = parsed * 10u + static_cast<uint64_t>(*p - '0');
        if (parsed > kMaxPipelineStallMs) return kDefaultPipelineStallMs;
    }
    return static_cast<uint32_t>(parsed);
}

const char* PipelineCompileRoleName(PipelineCompileRole role) noexcept {
    switch (role) {
        case PipelineCompileRole::kWorker: return "worker";
        case PipelineCompileRole::kCaller: break;
    }
    return "caller";
}

// What every job and the dispatcher itself hold a reference to, so a parked
// compile thread never reaches into the dispatcher object.
struct PipelineCompileDispatcher::Shared {
    struct Counters {
        std::atomic<uint64_t> bounded{0};
        std::atomic<uint64_t> completed{0};
        std::atomic<uint64_t> stalled{0};
        std::atomic<uint64_t> parked_threads{0};
        std::atomic<uint64_t> late{0};
        std::atomic<uint64_t> refused{0};
        std::atomic<uint64_t> slot_handovers{0};
        std::atomic<uint64_t> device_lost{0};
        std::atomic<uint64_t> poll_iterations{0};
    };

    Shared(PipelineCompileJobGate& compile_gate, Hooks dispatcher_hooks)
        : gate(&compile_gate), hooks(std::move(dispatcher_hooks)) {}

    PipelineCompileJobGate* gate = nullptr;
    Hooks hooks;
    std::shared_ptr<Counters> counters = std::make_shared<Counters>();
    mutable std::mutex refused_mutex;
    std::unordered_set<uint64_t> refused;
};

// One job's state, shared by the caller and its compile thread. The mutex is the
// job's own: a late answer after the dispatcher is gone is still serialized
// against this record, never against the dispatcher.
struct PipelineCompileDispatcher::Record {
    std::mutex mutex;
    std::condition_variable cv;
    bool finished = false;   // the work answered; `answer` is valid
    bool abandoned = false;  // the caller stopped waiting; the answer is discarded
    bool slot_held = false;  // the compile thread holds gate slot `slot`
    bool slot_released = false;  // the slot was released exactly once
    uint32_t slot = 0;
    PipelineCompileAnswer answer;
    PipelineCompileDispatcher::Job job;
    std::shared_ptr<PipelineCompileDispatcher::Shared> shared;
};

// Runs the job's work and records its answer. The gate slot is taken here, on
// the job's own thread, and released either by the compile thread itself or, if
// the caller took it over at expiry, not at all.
void PipelineCompileDispatcher::RunJob(std::shared_ptr<Record> record) {
    const std::shared_ptr<Shared> shared = record->shared;
    {
        std::lock_guard<std::mutex> lock(record->mutex);
        // The caller gave up before this thread even looked for a slot.
        if (record->abandoned) return;
    }
    const uint32_t slot = shared->gate->AcquireSlot();
    {
        std::unique_lock<std::mutex> lock(record->mutex);
        record->slot = slot;
        record->slot_held = true;
        if (record->abandoned) {
            // The caller stopped waiting while this thread queued for a slot. It
            // could not take a slot the thread had not taken yet, so the release
            // is ours.
            record->slot_released = true;
            record->slot_held = false;
            lock.unlock();
            shared->gate->ReleaseSlot(slot);
            return;
        }
    }
    PipelineCompileAnswer answer;
    try {
        answer = record->job.work ? record->job.work() : PipelineCompileAnswer{};
    } catch (...) {
        answer.hr = kPipelineCompileThrewHr;
        answer.value = nullptr;
    }
    bool late = false;
    bool release_slot = false;
    {
        std::lock_guard<std::mutex> lock(record->mutex);
        record->answer = answer;
        record->finished = true;
        if (record->abandoned) {
            // The caller was already answered with the refusal. Its out slot is
            // gone, so the value is discarded and the late answer counted, and
            // the slot is released here only if the caller did not take it.
            late = true;
            if (!record->slot_released) {
                record->slot_released = true;
                release_slot = true;
            }
        }
        record->cv.notify_all();
    }
    if (release_slot) shared->gate->ReleaseSlot(slot);
    if (late) {
        if (answer.value != nullptr && record->job.discard) record->job.discard(answer.value);
        shared->counters->late.fetch_add(1, std::memory_order_relaxed);
    }
}

PipelineCompileDispatcher::PipelineCompileDispatcher(PipelineCompileJobGate& gate, Hooks hooks)
    : shared_(std::make_shared<Shared>(gate, std::move(hooks))) {}

PipelineCompileDispatcher::~PipelineCompileDispatcher() = default;

bool PipelineCompileDispatcher::IsStalled(uint64_t state) const {
    std::lock_guard<std::mutex> lock(shared_->refused_mutex);
    return shared_->refused.count(state) != 0;
}

PipelineStallStats PipelineCompileDispatcher::Stats() const {
    PipelineStallStats stats;
    const std::shared_ptr<Shared::Counters> counters = shared_->counters;
    stats.bounded = counters->bounded.load(std::memory_order_relaxed);
    stats.completed = counters->completed.load(std::memory_order_relaxed);
    stats.stalled = counters->stalled.load(std::memory_order_relaxed);
    stats.parked_threads = counters->parked_threads.load(std::memory_order_relaxed);
    stats.late = counters->late.load(std::memory_order_relaxed);
    stats.refused = counters->refused.load(std::memory_order_relaxed);
    stats.slot_handovers = counters->slot_handovers.load(std::memory_order_relaxed);
    stats.device_lost = counters->device_lost.load(std::memory_order_relaxed);
    stats.poll_iterations = counters->poll_iterations.load(std::memory_order_relaxed);
    return stats;
}

PipelineCompileDispatcher::Result PipelineCompileDispatcher::Run(
    uint64_t state, uint32_t wait_ms, Job job, PipelineCompileRole role,
    PipelineCompileWaitOptions options) {
    const std::shared_ptr<Shared> shared = shared_;
    const std::shared_ptr<Shared::Counters> counters = shared->counters;
    Result result;
    result.wait_ms = wait_ms;
    result.hr = kPipelineCompileStalledHr;
    result.slot = shared->gate->cap();

    {
        std::lock_guard<std::mutex> lock(shared->refused_mutex);
        if (shared->refused.count(state) != 0) {
            counters->refused.fetch_add(1, std::memory_order_relaxed);
            result.refused_before = true;
            return result;
        }
    }

    // Runs the job on the calling thread while holding one gate slot: the
    // unbounded call the runtime had before the switch existed. Used when no
    // bound was asked for, and when no compile thread could be started.
    const auto run_inline = [&](Job& job_ref) -> Result {
        const uint32_t slot = shared->gate->AcquireSlot();
        PipelineCompileAnswer answer;
        try {
            answer = job_ref.work ? job_ref.work() : PipelineCompileAnswer{};
        } catch (...) {
            answer.hr = kPipelineCompileThrewHr;
            answer.value = nullptr;
        }
        shared->gate->ReleaseSlot(slot);
        counters->completed.fetch_add(1, std::memory_order_relaxed);
        Result inline_result;
        inline_result.wait_ms = wait_ms;
        inline_result.slot = slot;
        inline_result.hr = answer.hr;
        inline_result.value = answer.value;
        return inline_result;
    };
    if (wait_ms == 0) {
        counters->bounded.fetch_add(1, std::memory_order_relaxed);
        return run_inline(job);
    }

    auto record = std::make_shared<Record>();
    record->shared = shared;
    record->job = std::move(job);
    counters->bounded.fetch_add(1, std::memory_order_relaxed);

    std::thread worker;
    try {
        worker = std::thread(&PipelineCompileDispatcher::RunJob, record);
    } catch (...) {
        // The host refused another thread. The compile is not refused: it runs
        // inline, which is the call it was before the bound existed.
        return run_inline(record->job);
    }
    bool finished = false;
    bool handover = false;
    bool device_lost = false;
    uint32_t slot_at_expiry = shared->gate->cap();
    std::string lost_reason;
    // Marks the job abandoned and takes its gate slot back to the caller when
    // it still holds one. The caller must hold `record->mutex`.
    const auto abandon_job = [&record, &handover, &slot_at_expiry]() {
        record->abandoned = true;
        if (record->slot_held && !record->slot_released) {
            // The job holds a gate slot it will never give back: the slot
            // comes back to the caller now, and the abandoned thread is told
            // not to release it again when (if) it answers.
            record->slot_released = true;
            handover = true;
        }
        if (record->slot_held) slot_at_expiry = record->slot;
    };
    if (!options.device_removed) {
        std::unique_lock<std::mutex> lock(record->mutex);
        finished = record->cv.wait_for(lock, std::chrono::milliseconds(wait_ms),
                                       [&record]() { return record->finished; });
        if (!finished) abandon_job();
    } else {
        // Issue #931: poll the device-removed predicate while the caller waits.
        // The wait stays bounded by `wait_ms`: a poll never starts past the
        // deadline, and a poll that answers true returns the named device-lost
        // refusal before the bound expires.
        const uint32_t interval =
            options.poll_ms == 0 ? kDefaultPipelineDevicePollMs : options.poll_ms;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
        auto next_poll =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(interval);
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(record->mutex);
                if (record->finished) {
                    finished = true;
                    break;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    abandon_job();
                    break;
                }
                const auto wake = std::min(deadline, next_poll);
                record->cv.wait_until(lock, wake,
                                      [&record]() { return record->finished; });
                if (record->finished) {
                    finished = true;
                    break;
                }
                const auto after = std::chrono::steady_clock::now();
                if (after >= deadline) {
                    abandon_job();
                    break;
                }
                // A spurious wake before the next poll goes back to waiting.
                if (after < next_poll) continue;
            }
            // The predicate asks the device, not the dispatcher: it runs with
            // the job record's lock released so a device query cannot hold the
            // compile thread's answer path.
            bool gone = false;
            std::string reason;
            try {
                gone = options.device_removed(&reason);
            } catch (...) {
                gone = false;
            }
            counters->poll_iterations.fetch_add(1, std::memory_order_relaxed);
            if (!gone) {
                next_poll =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(interval);
                continue;
            }
            {
                std::unique_lock<std::mutex> lock(record->mutex);
                // A clean compile that finished first is the job's own answer.
                if (record->finished) {
                    finished = true;
                    break;
                }
                device_lost = true;
                lost_reason = std::move(reason);
                abandon_job();
            }
            break;
        }
    }

    if (device_lost) {
        // Issue #931: the device was removed while the caller waited. Release
        // the gate slot the same way the expiry path does, do not remember the
        // state as stalled (a removal is not the state's fault), and detach the
        // compile thread so the caller is never parked behind it. The thread
        // owns the last reference to the job record and its late answer is
        // discarded and counted once when it arrives.
        if (handover) {
            shared->gate->ReleaseSlot(slot_at_expiry);
            counters->slot_handovers.fetch_add(1, std::memory_order_relaxed);
        }
        counters->device_lost.fetch_add(1, std::memory_order_relaxed);
        worker.detach();
        result.device_lost = true;
        result.device_lost_reason = std::move(lost_reason);
        result.slot = slot_at_expiry;
        result.hr = kPipelineCompileDeviceLostHr;
        return result;
    }

    if (!finished) {
        if (handover) {
            shared->gate->ReleaseSlot(slot_at_expiry);
            counters->slot_handovers.fetch_add(1, std::memory_order_relaxed);
        }
        {
            std::lock_guard<std::mutex> lock(shared->refused_mutex);
            shared->refused.insert(state);
        }
        counters->stalled.fetch_add(1, std::memory_order_relaxed);
        counters->parked_threads.fetch_add(1, std::memory_order_relaxed);
        // The parked thread is never joined: it owns the last reference to the
        // job record and returns (or never returns) on its own.
        worker.detach();
        result.stalled = true;
        result.slot = slot_at_expiry;
        if (shared->hooks.on_stall) {
            shared->hooks.on_stall(state, wait_ms, slot_at_expiry, role);
        }
        return result;
    }

    worker.join();
    int32_t hr = 0;
    void* value = nullptr;
    uint32_t slot = shared->gate->cap();
    bool release_slot = false;
    {
        std::lock_guard<std::mutex> lock(record->mutex);
        hr = record->answer.hr;
        value = record->answer.value;
        slot = record->slot;
        if (record->slot_held && !record->slot_released) {
            record->slot_released = true;
            release_slot = true;
        }
    }
    if (release_slot) shared->gate->ReleaseSlot(slot);
    counters->completed.fetch_add(1, std::memory_order_relaxed);
    result.slot = slot;
    result.hr = hr;
    result.value = value;
    return result;
}

}  // namespace blackwall::gpu
