// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F10 - the background submission of the work a frame's own thread records.
//
// A console title's `ExecuteCommandLists` is asynchronous by contract: the call
// hands the command lists to the GPU and returns, and the title is free to keep
// building the next frame while they run. The host's side of that call is not
// free: the lists are translated into host command lists, the buffer shadows are
// staged and recorded, and each of those is a host API call that runs on the
// title's thread at the moment it happens to call.
//
// This queue is where that work goes instead. A caller hands over a job - the
// translation and submission of one submission's worth of work - and gets a
// ticket back; a worker thread runs the jobs one at a time, in the order the
// tickets were handed out, so the GPU sees the work in the order the title
// submitted it however the thread scheduler orders things. A caller that needs
// the work to have been handed to the GPU (the console's own rule for reading
// memory a shader wrote) waits on its ticket rather than on a fence.
//
// The queue is switched on with `BLACKWALL_ASYNC_SUBMIT=1`. A run without it
// does the same work on the title's thread, which is what the runner did before
// this stage and is what the asynchronous path is compared against.

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace blackwall::gpu {

// Whether a run asked for the asynchronous submission path. The environment
// variable is read once: a run that turns it on does so for its whole life.
bool AsyncSubmitEnabled();

// The depth the queue is created with: how many jobs may be waiting before the
// caller that hands one over has to wait for the worker to take one.
inline constexpr uint32_t kDefaultAsyncSubmitDepth = 32;

// What one queue did, for a statistics call or a test. Every counter is a count
// of jobs or of the waits they caused.
struct AsyncSubmitStats {
    // Jobs handed over, and the ones the worker has run.
    uint64_t jobs_enqueued = 0;
    uint64_t jobs_executed = 0;
    // Jobs whose body answered false, which the caller reports as a failed
    // translation rather than a completed one.
    uint64_t jobs_failed = 0;
    // The most jobs that were ever waiting at once.
    uint64_t max_depth = 0;
    // Jobs a caller handed over while the queue was full, so it waited for the
    // worker to take one. This is the stall the queue itself can add.
    uint64_t caller_stalls = 0;
    // Waits for a ticket, and the ones that ran out of time.
    uint64_t waits = 0;
    uint64_t wait_timeouts = 0;
    // Jobs the worker ran out of their ticket order. A single worker runs the
    // queue in order, so a nonzero count is a defect and not a slow run.
    uint64_t ordering_violations = 0;
};

// One worker thread and the jobs handed to it.
//
// The queue owns its thread: `Start` creates it, `Stop` drains it and joins it,
// and the destructor does the same, so a caller that forgets either still leaves
// no thread behind. A job is a `std::function<bool()>`: its body returns false
// when the translation it performed failed, and the failure is counted rather
// than thrown.
class AsyncSubmitQueue {
public:
    using Job = std::function<bool()>;

    explicit AsyncSubmitQueue(uint32_t depth_limit = kDefaultAsyncSubmitDepth,
                              std::string name = std::string());
    ~AsyncSubmitQueue();
    AsyncSubmitQueue(const AsyncSubmitQueue&) = delete;
    AsyncSubmitQueue& operator=(const AsyncSubmitQueue&) = delete;

    // Creates the worker. A second call is a no-op that answers true.
    bool Start();
    // Waits for every job already handed over, then joins the worker. A job
    // handed over after this call is run on the caller's own thread, which keeps
    // ordering: there is no worker left to race with.
    void Stop();

    bool started() const;

    // Hands `job` to the worker and answers with its ticket, counted from one in
    // the order the jobs were handed over. Zero means the job was not taken - the
    // queue is only in that state when it never started - and the caller has to
    // run the job itself.
    uint64_t Enqueue(Job job);

    // Waits until the job handed back by this ticket has run. A queue that was
    // never started has no worker to run it, so this waits for nothing and
    // answers true.
    bool WaitFor(uint64_t ticket, uint32_t timeout_ms = 5000);

    // Waits for every job handed over so far.
    void Drain();

    // The jobs waiting right now, and the depth limit they are held to.
    uint64_t depth() const;
    uint32_t depth_limit() const { return depth_limit_; }

    AsyncSubmitStats GetStats() const;

    // The name the worker's thread is given, for a debugger or a log.
    const std::string& name() const { return name_; }

private:
    void Work();

    struct Pending {
        uint64_t ticket = 0;
        Job job;
    };

    std::string name_;
    uint32_t depth_limit_ = kDefaultAsyncSubmitDepth;

    mutable std::mutex mutex_;
    std::condition_variable work_ready_;
    std::condition_variable slot_ready_;
    std::condition_variable done_;
    std::deque<Pending> pending_;
    std::thread worker_;
    bool started_ = false;
    bool stopping_ = false;
    uint64_t next_ticket_ = 1;
    uint64_t next_to_run_ = 1;
    uint64_t completed_ticket_ = 0;
    AsyncSubmitStats stats_;
};

}  // namespace blackwall::gpu
