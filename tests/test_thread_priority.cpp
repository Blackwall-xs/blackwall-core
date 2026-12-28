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

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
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

void SetEnvValue(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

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

    // Issue #1205: pure host classifier and priority ceiling.
    {
        using blackwall::ClassifyHostPriorityProfile;
        using blackwall::DerivePriorityCeiling;
        using blackwall::HostClassClampsTitlePriority;
        using blackwall::HostPriorityClass;
        using blackwall::PriorityCeilingForHostClass;
        using blackwall::ThreadPriorityCeilingMode;

        const auto small6 = ClassifyHostPriorityProfile(6u, 1u);
        const auto small12 = ClassifyHostPriorityProfile(12u, 1u);
        const auto large = ClassifyHostPriorityProfile(32u, 1u);
        const auto hybrid = ClassifyHostPriorityProfile(24u, 2u);
        CHECK(small6.host_class == HostPriorityClass::Small);
        CHECK(small12.host_class == HostPriorityClass::Small);
        CHECK(large.host_class == HostPriorityClass::LargeUniform);
        CHECK(hybrid.host_class == HostPriorityClass::Hybrid);

        CHECK(HostClassClampsTitlePriority(HostPriorityClass::Small));
        CHECK(HostClassClampsTitlePriority(HostPriorityClass::Hybrid));
        CHECK(!HostClassClampsTitlePriority(HostPriorityClass::LargeUniform));
        CHECK_EQ(PriorityCeilingForHostClass(HostPriorityClass::Small),
                 blackwall::kThreadPriorityNormal);
        CHECK_EQ(PriorityCeilingForHostClass(HostPriorityClass::Hybrid),
                 blackwall::kThreadPriorityNormal);

        const auto small_auto = DerivePriorityCeiling(ThreadPriorityCeilingMode::Auto, small6);
        const auto small12_auto = DerivePriorityCeiling(ThreadPriorityCeilingMode::Auto, small12);
        const auto large_auto = DerivePriorityCeiling(ThreadPriorityCeilingMode::Auto, large);
        const auto hybrid_auto = DerivePriorityCeiling(ThreadPriorityCeilingMode::Auto, hybrid);
        CHECK(small_auto.clamps);
        CHECK(small12_auto.clamps);
        CHECK(!large_auto.clamps);
        CHECK(hybrid_auto.clamps);
        CHECK_EQ(small_auto.ceiling, blackwall::kThreadPriorityNormal);
        CHECK_EQ(hybrid_auto.ceiling, blackwall::kThreadPriorityNormal);

        const auto large_on = DerivePriorityCeiling(ThreadPriorityCeilingMode::On, large);
        const auto small_off = DerivePriorityCeiling(ThreadPriorityCeilingMode::Off, small6);
        const auto hybrid_off = DerivePriorityCeiling(ThreadPriorityCeilingMode::Off, hybrid);
        CHECK(large_on.clamps);
        CHECK(!small_off.clamps);
        CHECK(!hybrid_off.clamps);

        // Above normal clamps to the class ceiling; at normal is untouched.
        const auto clamped = blackwall::DecideTitleThreadPriorityClamp(
            blackwall::kThreadPriorityAboveNormal, small_auto, false, false);
        CHECK(clamped.clamp);
        CHECK_EQ(clamped.after, blackwall::kThreadPriorityNormal);
        const auto normal = blackwall::DecideTitleThreadPriorityClamp(
            blackwall::kThreadPriorityNormal, small_auto, false, false);
        CHECK(!normal.clamp);
        CHECK_EQ(normal.after, blackwall::kThreadPriorityNormal);
        const auto high = blackwall::DecideTitleThreadPriorityClamp(
            blackwall::kThreadPriorityHighest, hybrid_auto, false, false);
        CHECK(high.clamp);
        CHECK_EQ(high.after, blackwall::kThreadPriorityNormal);
        const auto runner = blackwall::DecideTitleThreadPriorityClamp(
            blackwall::kThreadPriorityAboveNormal, small_auto, true, false);
        CHECK(!runner.clamp);
        CHECK(runner.exempt_runner_raised);
        const auto recording = blackwall::DecideTitleThreadPriorityClamp(
            blackwall::kThreadPriorityAboveNormal, small_auto, false, true);
        CHECK(!recording.clamp);
        CHECK(recording.exempt_recording);

        const std::string line = blackwall::FormatTitleThreadPriorityClampLine(
            42u, small_auto, clamped);
        CHECK(!line.empty());
        CHECK(line.size() < 192u);
        CHECK(line.find("class=small") != std::string::npos);

        CHECK(blackwall::ThreadPriorityCeilingModeFromValue(nullptr) ==
              ThreadPriorityCeilingMode::Auto);
        CHECK(blackwall::ThreadPriorityCeilingModeFromValue("auto") ==
              ThreadPriorityCeilingMode::Auto);
        CHECK(blackwall::ThreadPriorityCeilingModeFromValue("ON") ==
              ThreadPriorityCeilingMode::On);
        CHECK(blackwall::ThreadPriorityCeilingModeFromValue("off") ==
              ThreadPriorityCeilingMode::Off);
        CHECK(blackwall::ThreadNameMarksRecording("BlackwallRecordingThread"));
        CHECK(!blackwall::ThreadNameMarksRecording("BlackwallWorker"));
    }

    // Issue #1205: a synthetic guest thread above normal is clamped once and
    // counted, a thread at normal is untouched, and off never clamps.
    {
        SetEnvValue("BLACKWALL_THREAD_PRIORITY_CEILING", "on");
        blackwall::ResetTitleThreadPriorityClampStatsForTest();
        std::atomic<bool> above_ok{false};
        std::atomic<int> above_before{0};
        std::atomic<int> above_after_first{0};
        std::atomic<int> above_after_second{0};
        std::atomic<bool> first_applied{false};
        std::atomic<bool> second_applied{false};
        std::thread above_thread([&] {
            if (!blackwall::SetCurrentThreadPriority(blackwall::kThreadPriorityAboveNormal)) {
                return;
            }
            int priority = 0;
            blackwall::QueryCurrentThreadPriority(&priority);
            above_before.store(priority);
            first_applied.store(blackwall::ApplyTitleThreadPriorityCeilingToCurrentThread());
            blackwall::QueryCurrentThreadPriority(&priority);
            above_after_first.store(priority);
            second_applied.store(blackwall::ApplyTitleThreadPriorityCeilingToCurrentThread());
            blackwall::QueryCurrentThreadPriority(&priority);
            above_after_second.store(priority);
            above_ok.store(true);
        });
        above_thread.join();
        if (above_ok.load()) {
            CHECK_EQ(above_before.load(), blackwall::kThreadPriorityAboveNormal);
            CHECK(first_applied.load());
            CHECK_EQ(above_after_first.load(), blackwall::kThreadPriorityNormal);
            CHECK(second_applied.load());
            CHECK_EQ(above_after_second.load(), blackwall::kThreadPriorityNormal);
            const auto stats = blackwall::TitleThreadPriorityClampStatsSnapshot();
            CHECK_EQ(stats.clamped, 1u);
            CHECK_EQ(stats.unchanged, 1u);
        }

        std::atomic<bool> normal_ok{false};
        std::atomic<int> normal_before{0};
        std::atomic<int> normal_after{0};
        std::thread normal_thread([&] {
            int priority = 0;
            if (!blackwall::QueryCurrentThreadPriority(&priority)) return;
            normal_before.store(priority);
            (void)blackwall::ApplyTitleThreadPriorityCeilingToCurrentThread();
            blackwall::QueryCurrentThreadPriority(&priority);
            normal_after.store(priority);
            normal_ok.store(true);
        });
        normal_thread.join();
        if (normal_ok.load()) {
            CHECK_EQ(normal_before.load(), blackwall::kThreadPriorityNormal);
            CHECK_EQ(normal_after.load(), blackwall::kThreadPriorityNormal);
        }

        // The runner's own raised thread and a recording thread stay exempt.
        std::atomic<bool> runner_after{false};
        std::thread runner_thread([&] {
            if (!blackwall::SetCurrentThreadPriority(blackwall::kThreadPriorityAboveNormal)) {
                return;
            }
            blackwall::MarkCurrentThreadRaisedByRunner();
            (void)blackwall::ApplyTitleThreadPriorityCeilingToCurrentThread();
            int priority = 0;
            blackwall::QueryCurrentThreadPriority(&priority);
            runner_after.store(priority == blackwall::kThreadPriorityAboveNormal);
        });
        runner_thread.join();
        CHECK(runner_after.load());

        std::atomic<bool> recording_after{false};
        std::thread recording_thread([&] {
            if (!blackwall::SetCurrentThreadPriority(blackwall::kThreadPriorityAboveNormal)) {
                return;
            }
            blackwall::MarkCurrentThreadAsRecording();
            (void)blackwall::ApplyTitleThreadPriorityCeilingToCurrentThread();
            int priority = 0;
            blackwall::QueryCurrentThreadPriority(&priority);
            recording_after.store(priority == blackwall::kThreadPriorityAboveNormal);
        });
        recording_thread.join();
        CHECK(recording_after.load());

        // The off value never clamps, even on a small host with mode on before.
        SetEnvValue("BLACKWALL_THREAD_PRIORITY_CEILING", "off");
        const auto off_before_stats = blackwall::TitleThreadPriorityClampStatsSnapshot();
        std::atomic<bool> off_ok{false};
        std::atomic<int> off_after{0};
        std::thread off_thread([&] {
            if (!blackwall::SetCurrentThreadPriority(blackwall::kThreadPriorityAboveNormal)) {
                return;
            }
            (void)blackwall::ApplyTitleThreadPriorityCeilingToCurrentThread();
            int priority = 0;
            blackwall::QueryCurrentThreadPriority(&priority);
            off_after.store(priority);
            off_ok.store(true);
        });
        off_thread.join();
        if (off_ok.load()) {
            CHECK_EQ(off_after.load(), blackwall::kThreadPriorityAboveNormal);
            const auto off_after_stats = blackwall::TitleThreadPriorityClampStatsSnapshot();
            CHECK_EQ(off_after_stats.clamped, off_before_stats.clamped);
        }

        SetEnvValue("BLACKWALL_THREAD_PRIORITY_CEILING", nullptr);
    }

    if (g_failures == 0) {
        std::printf("[test_thread_priority] all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "[test_thread_priority] %d check(s) failed\n", g_failures);
    return 1;
}
