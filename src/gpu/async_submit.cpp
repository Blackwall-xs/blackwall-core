// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/async_submit.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace blackwall::gpu {

bool AsyncSubmitEnabled() {
    static const bool enabled = []() {
        const char* value = std::getenv("BLACKWALL_ASYNC_SUBMIT");
        if (!value || value[0] == '\0') {
            return false;
        }
        // `0`, `off` and `false` are the same answer as leaving it unset: a run
        // that wants the title's own thread to do the work says so.
        if ((value[0] == '0' && value[1] == '\0') || std::strcmp(value, "off") == 0 ||
            std::strcmp(value, "false") == 0) {
            return false;
        }
        return true;
    }();
    return enabled;
}

AsyncSubmitQueue::AsyncSubmitQueue(uint32_t depth_limit, std::string name)
    : name_(std::move(name)), depth_limit_(depth_limit == 0 ? 1 : depth_limit) {}

AsyncSubmitQueue::~AsyncSubmitQueue() {
    Stop();
}

bool AsyncSubmitQueue::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
        return true;
    }
    stopping_ = false;
    started_ = true;
    worker_ = std::thread([this] { Work(); });
    return true;
}

void AsyncSubmitQueue::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_) {
            return;
        }
        stopping_ = true;
    }
    work_ready_.notify_all();
    slot_ready_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        // Every job the worker had is run by `Work` before it answers, so a job
        // still in the queue here is one that arrived after the join started.
        // Running it on this thread keeps the ordering the worker was holding:
        // there is no worker left to be ordered against.
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
        while (!pending_.empty()) {
            Pending job = std::move(pending_.front());
            pending_.pop_front();
            if (job.ticket != next_to_run_) {
                ++stats_.ordering_violations;
            }
            next_to_run_ = job.ticket + 1;
            const bool ok = job.job ? job.job() : false;
            if (ok) {
                ++stats_.jobs_executed;
            } else {
                ++stats_.jobs_failed;
            }
            completed_ticket_ = job.ticket;
        }
    }
    done_.notify_all();
    slot_ready_.notify_all();
}

bool AsyncSubmitQueue::started() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return started_;
}

uint64_t AsyncSubmitQueue::Enqueue(Job job) {
    if (!job) {
        return 0;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (!started_) {
        return 0;
    }
    // The queue is held to its depth rather than grown without bound: a caller
    // that gets ahead of the worker waits for it, which is the one stall this
    // queue can add to a title's thread and is counted as such.
    while (started_ && !stopping_ && pending_.size() >= depth_limit_) {
        ++stats_.caller_stalls;
        slot_ready_.wait(lock);
    }
    if (!started_ || stopping_) {
        return 0;
    }
    const uint64_t ticket = next_ticket_++;
    pending_.push_back(Pending{ticket, std::move(job)});
    ++stats_.jobs_enqueued;
    if (pending_.size() > stats_.max_depth) {
        stats_.max_depth = pending_.size();
    }
    lock.unlock();
    work_ready_.notify_one();
    return ticket;
}

bool AsyncSubmitQueue::WaitFor(uint64_t ticket, uint32_t timeout_ms) {
    if (ticket == 0) {
        return true;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    ++stats_.waits;
    if (completed_ticket_ >= ticket) {
        return true;
    }
    const bool waited = done_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this, ticket] {
        return completed_ticket_ >= ticket;
    });
    if (!waited) {
        ++stats_.wait_timeouts;
    }
    return waited;
}

void AsyncSubmitQueue::Drain() {
    uint64_t last = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last = next_ticket_ - 1;
    }
    if (last != 0) {
        (void)WaitFor(last);
    }
}

uint64_t AsyncSubmitQueue::depth() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<uint64_t>(pending_.size());
}

AsyncSubmitStats AsyncSubmitQueue::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void AsyncSubmitQueue::Work() {
#if defined(_WIN32)
    // The worker's own name, so a profile of a title that stalled on a buffer
    // shadow says which thread the work went to.
    if (!name_.empty()) {
        // SetThreadDescription is Windows 10 1607 and later; a host without it
        // simply leaves the thread with the default name.
        using SetDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        if (HMODULE kernel = GetModuleHandleW(L"kernel32.dll")) {
            auto set_description = reinterpret_cast<SetDescriptionFn>(
                GetProcAddress(kernel, "SetThreadDescription"));
            if (set_description) {
                const std::wstring wide(name_.begin(), name_.end());
                set_description(GetCurrentThread(), wide.c_str());
            }
        }
    }
#endif
    for (;;) {
        Pending job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            work_ready_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
            if (pending_.empty()) {
                // Stopping, and nothing is waiting: the worker is done.
                return;
            }
            job = std::move(pending_.front());
            pending_.pop_front();
            if (job.ticket != next_to_run_) {
                ++stats_.ordering_violations;
            }
            next_to_run_ = job.ticket + 1;
            // The slot the job left is free now, before it runs: a caller waiting
            // for room is waiting on the queue's depth and not on the job.
            slot_ready_.notify_all();
        }
        const bool ok = job.job ? job.job() : false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ok) {
                ++stats_.jobs_executed;
            } else {
                ++stats_.jobs_failed;
            }
            completed_ticket_ = job.ticket;
        }
        done_.notify_all();
    }
}

}  // namespace blackwall::gpu
