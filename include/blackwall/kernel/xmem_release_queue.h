// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

namespace blackwall {

// Issue #404: a bounded background queue for VirtualFree and heap teardown.
//
// Releasing a reservation or closing a section used to run inside the
// allocator's mutex, and a kernel call that takes the mapping lock while the
// allocator lock is held stalls every other allocation. The queue moves those
// teardown calls to one worker thread after the bookkeeping lock is dropped.
//
// The queue is bounded: a task whose bytes would push the pending total past
// kPendingCapBytes (256 MiB by default) is not queued at all and runs inline on
// the caller, and when the system reports memory pressure every task runs
// inline so memory is returned before the next allocation asks for it. Both
// paths are counted so a run can see how often the bound or the pressure valve
// fired.
class XMemReleaseQueue {
public:
    static constexpr size_t kPendingCapBytes = 256ull * 1024ull * 1024ull;
    static constexpr uint64_t kDefaultPressureFreeBytes = 512ull * 1024ull * 1024ull;
    static constexpr uint32_t kDefaultPressureLoadPercent = 90;

    // The process's queue. It outlives every allocator and store.
    static XMemReleaseQueue& Instance();

    // Queues `task` to run off the caller's lock, or runs it inline when the
    // pending byte cap would be crossed, the queue is shutting down, or the host
    // reports memory pressure. `bytes` is what the task returns to the system,
    // which is what the cap and the pressure valve bound.
    void Enqueue(std::function<void()> task, size_t bytes = 0);

    // Waits until every queued task has finished running. Used by tests and by
    // a teardown that needs the address space back before it returns.
    void Flush();

    // The bytes a task is charged against the cap. Exposed so a test can make
    // the arithmetic explicit without allocating 256 MiB.
    void SetPendingCapForTest(size_t cap_bytes);
    void ResetPendingCapForTest();

    // The pressure test for this host: true when available physical memory or
    // the memory load crosses the default valve thresholds.
    static bool SystemUnderMemoryPressure() noexcept;
    // Test hooks: force the pressure answer on or off, and clear the override.
    void SetPressureOverride(bool under_pressure) noexcept;
    void ClearPressureOverride() noexcept;
    bool UnderMemoryPressure() const noexcept;

    size_t PendingCapBytes() const noexcept;
    size_t PendingBytes() const noexcept;
    size_t PendingCount() const noexcept;
    uint64_t CompletedCount() const noexcept;
    uint64_t BypassedCount() const noexcept;
    uint64_t BypassedBytes() const noexcept;

private:
    XMemReleaseQueue();
    ~XMemReleaseQueue();
    XMemReleaseQueue(const XMemReleaseQueue&) = delete;
    XMemReleaseQueue& operator=(const XMemReleaseQueue&) = delete;

    struct QueuedTask {
        std::function<void()> run;
        size_t bytes = 0;
    };

    void WorkerLoop();
    void RunInline(std::function<void()> task, size_t bytes);

    struct Impl;
    Impl* impl_;
};

// Issue #1065: the process-scoped shared queue pointer as a fresh attachment
// to the PID mapping reads it. Test seam only.
const XMemReleaseQueue* ReadXMemReleaseQueueSharedPointerForTest();

}  // namespace blackwall
