// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/core/thread_priority.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall {

bool LargestFirst(const TranslationUnit& a, const TranslationUnit& b) {
    // Equal sizes keep submission order: a stable sort gives a deterministic
    // queue independent of the order units were submitted in.
    return a.bytes > b.bytes;
}

bool ApplyThreadPriority(PriorityMode mode, ThreadRole role) noexcept {
#if defined(_WIN32)
    if (mode != PriorityMode::Demand) return false;

    // Audio keeps NORMAL: its mixer timer is what this whole change protects,
    // and the timer-resolution guard already keeps its period at 1 ms.
    // Render and RHI stay at NORMAL: they own the frame the workers serve.
    // Everything else yields to them.
    int priority;
    switch (role) {
        case ThreadRole::Render:
        case ThreadRole::Rhi:
        case ThreadRole::Audio:
            priority = THREAD_PRIORITY_NORMAL;
            break;
        case ThreadRole::JobWorker:
        case ThreadRole::AsyncIo:
        case ThreadRole::Background:
        default:
            priority = THREAD_PRIORITY_BELOW_NORMAL;
            break;
    }

    const BOOL ok = SetThreadPriority(GetCurrentThread(), priority) != FALSE;
    return ok != FALSE;
#else
    (void)mode;
    (void)role;
    return false;
#endif
}

uint32_t DemandWorkerCount(uint32_t p_core_count, uint32_t max_workers) {
    if (max_workers == 0) return 1u;
    const uint32_t workers = p_core_count == 0 ? 1u : p_core_count;
    return std::min(workers, max_workers);
}

uint32_t DemandWorkerCount(uint32_t max_workers) {
    // One worker per performance core the host reports. When placement is off
    // the service reports no topology, so this answers one worker: a pool of
    // one is still a pool, and a title that turns demand on without placement
    // still gets the priority demotion.
    return DemandWorkerCount(0, max_workers);
}

std::string PrioritySummary(PriorityMode mode, WorkerScaling scaling,
                            uint32_t worker_count, uint32_t p_core_count) {
    const char* mode_name = mode == PriorityMode::Demand ? "demand" : "default";
    const char* scaling_name = scaling == WorkerScaling::PerformanceCore ? "P-core" : "logical";
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer),
                  "thread priority: %s, %u worker(s) on %s scaling, %u P core(s)",
                  mode_name, worker_count, scaling_name, p_core_count);
    return std::string(buffer);
}

PriorityMode PriorityDemandFromEnvironment() {
#if defined(_WIN32)
    const char* value = std::getenv("BLACKWALL_THREAD_PRIORITY");
    if (value != nullptr && std::strcmp(value, "demand") == 0) {
        return PriorityMode::Demand;
    }
#endif
    return PriorityMode::Default;
}

}  // namespace blackwall
