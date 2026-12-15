// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Demand-driven translator priority inheritance for the command-list
// translator and pipeline workers.
//
// A title's render thread holds a frame budget. On a hybrid/SMT host a worker
// that the OS runs on a P-core while the render thread waits on an efficiency
// core steals that budget frame after frame, which is exactly the p99 tail
// latency this issue targets. Demand mode answers it two ways:
//
//   * priority inheritance: a translator or worker thread that is not the
//     guest's render thread drops to BELOW_NORMAL so a CPU-bound rig never runs
//     it ahead of the render thread; the render thread itself stays at NORMAL;
//   * largest-first dispatch: a worker picks the biggest remaining unit of
//     work first, so the long translator command lists finish early and the
//     short ones drain the queue instead of waiting behind them;
//   * core-aware worker scaling: the worker count follows the number of
//     performance cores the placement service reports, not the raw logical
//     processor count, so an 8P+16E machine builds 8 workers, not 24.
//
// Nothing here is on by default: `PriorityMode::Default` leaves every thread
// at the priority the host gave it, and the pipeline pool only consults this
// module when a run turns demand mode on through its switch.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "blackwall/core/thread_placement.h"

namespace blackwall {

// What priority a translator or worker thread runs at. Default leaves the
// host's own scheduling untouched; Demand demotes everything that is not the
// guest render thread so the render thread is never preempted for command-list
// translation or pipeline compilation.
enum class PriorityMode : uint8_t {
    Default = 0,
    Demand = 1,
};

// How demand mode sizes the worker pool.
enum class WorkerScaling : uint8_t {
    // One worker per logical processor the host reports (the old behaviour).
    Logical = 0,
    // One worker per performance core, clamped to at least one and at most the
    // number of workers the pool allows (the demand default).
    PerformanceCore = 1,
};

// One unit of translation work the pool can order. Largest-first dispatch
// sorts these by `bytes` descending before a worker takes one.
struct TranslationUnit {
    uint64_t key = 0;          // the pipeline or command-list digest
    uint64_t bytes = 0;        // the command-list or shader byte size
    std::function<void()> work;
};

// Largest-first: bigger units are taken first, so the long command lists that
// dominate a frame finish while the render thread can still breathe between
// them, and the short units drain the queue behind them.
bool LargestFirst(const TranslationUnit& a, const TranslationUnit& b);

// Apply a priority mode to the calling thread, by role. On Windows this is
// SetThreadPriority; on other platforms it is a no-op that returns false.
// Demand mode: render/RHI/audio stay at NORMAL (audio keeps its timer),
// JobWorker/AsyncIo/Background drop to BELOW_NORMAL. Default answers the
// priority the thread already has.
bool ApplyThreadPriority(PriorityMode mode, ThreadRole role) noexcept;

// How many workers demand mode asks for: one per performance core, clamped to
// [1, max_workers], falling back to one worker when the host reports no
// performance cores. `p_core_count` comes from ThreadPlacementService::Topology
// and zero means "read the host topology".
uint32_t DemandWorkerCount(uint32_t p_core_count, uint32_t max_workers);

// The worker count demand mode resolves, reading the placement service's
// topology when `p_core_count` is zero. The service's own switch decides
// whether the topology is meaningful: placement off means one worker.
uint32_t DemandWorkerCount(uint32_t max_workers);

// One line a log can carry, e.g. "thread priority: demand, 8 workers on 8 P
// cores, largest-first dispatch".
std::string PrioritySummary(PriorityMode mode, WorkerScaling scaling,
                            uint32_t worker_count, uint32_t p_core_count);

// Reads the demand switch `BLACKWALL_THREAD_PRIORITY=demand`. Any other value
// (or unset) answers Default: demand is opt-in, not on by default.
PriorityMode PriorityDemandFromEnvironment();

}  // namespace blackwall
