// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Demand-driven translator priority: `PriorityMode::Demand` demotes every
// thread that is not the guest render thread to BELOW_NORMAL so a CPU-bound
// rig never runs a pipeline compile or command-list translation ahead of it;
// largest-first dispatch sorts translation units by bytes descending; and
// demand worker sizing follows performance-core count, not the logical
// processor count, so an 8P+16E machine builds 8 workers, not 24.

#include "blackwall/core/thread_priority.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "[test_thread_priority] FAILED: %s at %s:%d\n", \
                         #cond, __FILE__, __LINE__);                             \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::fprintf(stderr, "[test_thread_priority] FAILED: %s == %s "      \
                             "(%llu != %llu) at %s:%d\n",                       \
                         #a, #b,                                                 \
                         static_cast<unsigned long long>(_a),                    \
                         static_cast<unsigned long long>(_b), __FILE__, __LINE__);\
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

using blackwall::PriorityMode;
using blackwall::ThreadRole;
using blackwall::TranslationUnit;

}  // namespace

int main() {
    // Largest-first: bigger bytes first, equal bytes keep submission order.
    {
        TranslationUnit a{1, 100, []() {}};
        TranslationUnit b{2, 200, []() {}};
        TranslationUnit c{3, 200, []() {}};
        CHECK(blackwall::LargestFirst(b, a));        // 200 before 100
        CHECK(!blackwall::LargestFirst(a, b));       // 100 not before 200
        CHECK(!blackwall::LargestFirst(b, c));       // equal bytes: b not before c
        CHECK(!blackwall::LargestFirst(c, b));       // equal bytes: c not before b
    }

    // Demand worker count: one per P core, floored at 1, capped at max.
    CHECK_EQ(blackwall::DemandWorkerCount(8u, 24u), 8u);
    CHECK_EQ(blackwall::DemandWorkerCount(0u, 24u), 1u);
    CHECK_EQ(blackwall::DemandWorkerCount(100u, 4u), 4u);
    CHECK_EQ(blackwall::DemandWorkerCount(0u, 0u), 1u);
    CHECK_EQ(blackwall::DemandWorkerCount(3u, 0u), 1u);

    // Default mode leaves priority alone: ApplyThreadPriority answers false.
    CHECK(!blackwall::ApplyThreadPriority(PriorityMode::Default, ThreadRole::JobWorker));
    CHECK(!blackwall::ApplyThreadPriority(PriorityMode::Default, ThreadRole::Render));

    // Demand mode accepts the role categories without throwing; on Windows it
    // also sets the calling thread's priority, which this test cannot assert
    // without a worker, so it only checks the call returns.
    blackwall::ApplyThreadPriority(PriorityMode::Demand, ThreadRole::JobWorker);
    blackwall::ApplyThreadPriority(PriorityMode::Demand, ThreadRole::Render);
    blackwall::ApplyThreadPriority(PriorityMode::Demand, ThreadRole::Audio);
    blackwall::ApplyThreadPriority(PriorityMode::Demand, ThreadRole::Background);

    // Priority summary is non-empty in both modes.
    const std::string demand_summary =
        blackwall::PrioritySummary(PriorityMode::Demand,
                                   blackwall::WorkerScaling::PerformanceCore, 8u, 8u);
    CHECK(!demand_summary.empty());
    const std::string default_summary =
        blackwall::PrioritySummary(PriorityMode::Default,
                                   blackwall::WorkerScaling::Logical, 24u, 0u);
    CHECK(!default_summary.empty());

    if (g_failures == 0) {
        std::printf("[test_thread_priority] all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "[test_thread_priority] %d check(s) failed\n", g_failures);
    return 1;
}
