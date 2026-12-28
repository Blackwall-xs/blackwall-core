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
#include <string_view>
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

// ---------------------------------------------------------------------------
// Issue #1205: the title thread priority ceiling
// ---------------------------------------------------------------------------
// A title that raises its own job threads above normal can starve the runner's
// frame-submitting and translation threads on the small and hybrid hosts most
// users own. The classifier below is pure over the two host facts the ceiling
// needs: the logical processor count and the number of distinct efficiency
// classes the host reports. Small and hybrid hosts clamp title threads to the
// normal class ceiling; a large uniform host leaves them alone.

// Priority values matching the Windows THREAD_PRIORITY_* constants, kept as
// plain integers so the classifier and ceiling are device-free and portable.
inline constexpr int kThreadPriorityIdle = -15;
inline constexpr int kThreadPriorityLowest = -2;
inline constexpr int kThreadPriorityBelowNormal = -1;
inline constexpr int kThreadPriorityNormal = 0;
inline constexpr int kThreadPriorityAboveNormal = 1;
inline constexpr int kThreadPriorityHighest = 2;
inline constexpr int kThreadPriorityTimeCritical = 15;

// Hosts with at most this many logical processors are the small class. Twelve
// logical processors (a 6-core SMT or 12-core single-thread host) is still
// small; the console class of host shapes leaves room for only a few threads
// above normal before the frame thread is starved.
inline constexpr uint32_t kSmallHostMaxLogicalProcessors = 16;
// Two or more distinct efficiency classes means the host mixes core kinds.
inline constexpr uint32_t kHybridHostMinEfficiencyClasses = 2;

enum class HostPriorityClass : uint8_t {
    Small = 0,
    LargeUniform = 1,
    Hybrid = 2,
};

// "small", "large-uniform" or "hybrid".
const char* HostPriorityClassName(HostPriorityClass host_class) noexcept;

// Pure host classifier: a host reporting two or more efficiency classes is
// hybrid; otherwise a host with at most kSmallHostMaxLogicalProcessors logical
// processors is small; anything else is large and uniform. Zero logical
// processors (unknown) stays large and uniform so an unreadable host is never
// clamped.
HostPriorityClass ClassifyHostPriorityClass(uint32_t logical_processors,
                                            uint32_t distinct_efficiency_classes) noexcept;

// The priority ceiling for a host class: normal on small and hybrid hosts,
// no ceiling (time critical) on a large uniform host.
int PriorityCeilingForHostClass(HostPriorityClass host_class) noexcept;
bool HostClassClampsTitlePriority(HostPriorityClass host_class) noexcept;

struct HostPriorityProfile {
    uint32_t logical_processors = 0;
    uint32_t distinct_efficiency_classes = 1;
    HostPriorityClass host_class = HostPriorityClass::LargeUniform;
};

// Pure profile from the two host facts.
HostPriorityProfile ClassifyHostPriorityProfile(uint32_t logical_processors,
                                                uint32_t distinct_efficiency_classes) noexcept;
// Reads the host topology once; the host's cores do not change under a run.
HostPriorityProfile QueryHostPriorityProfile();

// The BLACKWALL_THREAD_PRIORITY_CEILING switch: auto (default), on or off,
// case-insensitive. Unset, empty or any other value is auto.
enum class ThreadPriorityCeilingMode : uint8_t {
    Auto = 0,
    On = 1,
    Off = 2,
};
inline constexpr std::string_view kThreadPriorityCeilingEnvVar =
    "BLACKWALL_THREAD_PRIORITY_CEILING";

const char* ThreadPriorityCeilingModeName(ThreadPriorityCeilingMode mode) noexcept;
ThreadPriorityCeilingMode ThreadPriorityCeilingModeFromValue(const char* value);
ThreadPriorityCeilingMode ThreadPriorityCeilingModeFromEnvironment();

// The resolved ceiling of one run. Auto clamps on small and hybrid hosts, on
// clamps on any host and off never clamps.
struct PriorityCeiling {
    ThreadPriorityCeilingMode mode = ThreadPriorityCeilingMode::Auto;
    HostPriorityClass host_class = HostPriorityClass::LargeUniform;
    bool clamps = false;
    int ceiling = kThreadPriorityTimeCritical;
};

PriorityCeiling DerivePriorityCeiling(ThreadPriorityCeilingMode mode,
                                      const HostPriorityProfile& host) noexcept;

// Lower `priority` to `ceiling` when it sits above it.
int ClampPriorityToCeiling(int priority, int ceiling) noexcept;

struct TitleThreadPriorityClampDecision {
    bool clamp = false;
    bool exempt_runner_raised = false;
    bool exempt_recording = false;
    int before = kThreadPriorityNormal;
    int after = kThreadPriorityNormal;
};

// Pure clamp decision for one thread. A thread the runner itself raised is
// never lowered, a recording thread is exempt, and a priority at or below the
// ceiling is left untouched.
TitleThreadPriorityClampDecision DecideTitleThreadPriorityClamp(
    int current_priority, const PriorityCeiling& ceiling, bool runner_raised,
    bool recording_thread) noexcept;

// One bounded log line for a clamp.
std::string FormatTitleThreadPriorityClampLine(
    uint32_t thread_id, const PriorityCeiling& ceiling,
    const TitleThreadPriorityClampDecision& decision);

struct TitleThreadPriorityClampStats {
    uint64_t considered = 0;
    uint64_t clamped = 0;
    uint64_t unchanged = 0;
    uint64_t exempt_runner_raised = 0;
    uint64_t exempt_recording = 0;
    uint64_t failed = 0;
};

TitleThreadPriorityClampStats TitleThreadPriorityClampStatsSnapshot() noexcept;
void ResetTitleThreadPriorityClampStatsForTest() noexcept;

// The runner's own raised-thread registry and the recording-thread exemption.
// The title attach callback consults both before it ever writes a priority.
void NoteRunnerRaisedThread(uint32_t thread_id) noexcept;
void MarkCurrentThreadRaisedByRunner() noexcept;
bool ThreadPriorityRaisedByRunner(uint32_t thread_id) noexcept;
void MarkCurrentThreadAsRecording() noexcept;
void NoteRecordingThread(uint32_t thread_id) noexcept;
bool ThreadPriorityIsRecording(uint32_t thread_id) noexcept;
bool ThreadNameMarksRecording(const char* name) noexcept;

// Reads the calling thread's priority, applies the class ceiling once, counts
// the clamp and writes one bounded [Blackwall][title-priority] line.
bool ApplyTitleThreadPriorityCeilingToCurrentThread();

// Query and set the calling thread's priority; false when the platform has no
// priority control.
bool QueryCurrentThreadPriority(int* out_priority) noexcept;
bool SetCurrentThreadPriority(int priority) noexcept;
uint32_t CurrentThreadIdForPriorityCeiling() noexcept;

}  // namespace blackwall
