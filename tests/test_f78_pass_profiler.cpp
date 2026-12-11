// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage F78, issue #224: the per-queue GPU timestamp pass profiler.
//
// What has to hold, all device-free:
//   * the slot ring allocates pairs whole, refuses when full, and released
//     pairs are reusable, so a frame that labels the same passes every frame
//     keeps fitting the same heap;
//   * a list's journal brackets passes, nests them, refuses an EndEvent with
//     nothing open, and hands the closed intervals to the submission;
//   * tick pairs become milliseconds against the queue's own frequency; a
//     pair whose end did not come back, or whose end ran before its begin, is
//     reported untimed and counted, never dropped and never negative;
//   * a zero frequency is a refusal;
//   * the aggregate answers per queue and per pass name, longest first, and
//     keeps untimed passes named;
//   * the text and JSON dumps agree with the aggregate.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "blackwall/gpu/pass_profiler.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::fprintf(stderr, "[f78-pass-profiler] FAILED: %s at %s:%d\n", #cond,   \
                         __FILE__, __LINE__);                                          \
            ++g_failures;                                                              \
        }                                                                              \
    } while (0)

}  // namespace

int main() {
    using namespace blackwall::gpu::passes;
    using blackwall::gpu::passes::SlotPair;

    // The ring: pairs are allocated whole and released whole.
    {
        SlotRing ring(6);  // three pairs
        SlotPair a;
        SlotPair b;
        SlotPair c;
        SlotPair d;
        CHECK(ring.Allocate(&a) && a.begin == 0 && a.end == 1);
        CHECK(ring.Allocate(&b) && b.begin == 2 && b.end == 3);
        CHECK(ring.Allocate(&c) && c.begin == 4 && c.end == 5);
        CHECK(ring.used_queries() == 6);
        CHECK(!ring.Allocate(&d));  // full
        ring.Release(b);
        CHECK(ring.used_queries() == 4);
        CHECK(ring.Allocate(&d) && d.begin == 2 && d.end == 3);
        ring.Release(a);
        ring.Release(c);
        ring.Release(d);
        CHECK(ring.used_queries() == 0 && ring.allocated_pairs() == 0);
        // A pair that was never allocated releases harmlessly.
        ring.Release(SlotPair{});
        CHECK(ring.used_queries() == 0);
        // A capacity that holds no whole pair allocates nothing.
        SlotRing odd(1);
        SlotPair none;
        CHECK(!odd.Allocate(&none));
    }

    // The journal: brackets, nesting, the unbalanced end, the take.
    {
        SlotRing ring(8);
        ListPassJournal journal;
        auto outer = journal.BeginPass("Frame", &ring);
        CHECK(outer.has_value());
        auto inner = journal.BeginPass("Shadow", &ring);
        CHECK(inner.has_value());
        CHECK(journal.HasOpen());
        auto closed_inner = journal.ClosePass();
        CHECK(closed_inner.has_value() && closed_inner->name == "Shadow");
        CHECK(closed_inner->begin_slot == inner->begin);
        CHECK(closed_inner->end_slot == inner->end);
        auto closed_outer = journal.ClosePass();
        CHECK(closed_outer.has_value() && closed_outer->name == "Frame");
        CHECK(!journal.HasOpen());
        // An EndEvent with nothing open is refused and counted.
        CHECK(!journal.ClosePass().has_value());
        CHECK(journal.unbalanced_total() == 1);
        CHECK(journal.opened_total() == 2);
        auto taken = journal.TakeClosed();
        CHECK(taken.size() == 2);
        CHECK(journal.TakeClosed().empty());
        CHECK(journal.Empty());
        // A pass opened against a full ring is refused untimed.
        SlotRing tiny(2);
        ListPassJournal j2;
        auto first = j2.BeginPass("Only", &tiny);
        CHECK(first.has_value());
        auto refused = j2.BeginPass("NoRoom", &tiny);
        CHECK(!refused.has_value());
    }

    // Tick pairs to milliseconds, and the untimed refusals.
    {
        std::vector<PassInterval> intervals;
        intervals.push_back(PassInterval{"ShadowPass", 0, 1});
        intervals.push_back(PassInterval{"MainPass", 2, 3});
        intervals.push_back(PassInterval{"CopyUpload", kNoQuerySlot, kNoQuerySlot});
        intervals.push_back(PassInterval{"LostPair", 6, kNoQuerySlot});
        uint64_t values[8] = {1000000, 4000000, 5000000, 6500000, 0, 0, 9000000, 8000000};
        // The last pair's end ran before its begin: untimed, never negative.
        auto outcome = ResolvePassTimings(intervals, values, 8, 1'000'000'000ull);
        CHECK(outcome.passes.size() == 4);
        CHECK(!outcome.refused);
        CHECK(outcome.untimed == 2);  // the copy pass and the reversed pair
        CHECK(outcome.passes[0].timed && outcome.passes[0].duration_ms == 3.0);
        CHECK(outcome.passes[1].timed && outcome.passes[1].duration_ms == 1.5);
        CHECK(!outcome.passes[2].timed);
        CHECK(!outcome.passes[3].timed);
        // A pair the resolve never answered is untimed, not a zero-length pass.
        auto no_values = ResolvePassTimings(intervals, nullptr, 0, 1'000'000'000ull);
        CHECK(no_values.untimed == 4);
        for (const auto& pass : no_values.passes) CHECK(!pass.timed);
        // A zero frequency is a refusal: without the queue's own frequency the
        // ticks mean nothing.
        auto refused = ResolvePassTimings(intervals, values, 8, 0);
        CHECK(refused.refused);
        CHECK(refused.untimed == 4);
    }

    // The aggregate: per queue, per name, longest first, untimed kept.
    {
        std::vector<ResolvedPass> passes;
        passes.push_back(ResolvedPass{"MainPass", QueueKind::Direct, 0, 0, 2.5, true});
        passes.push_back(ResolvedPass{"MainPass", QueueKind::Direct, 0, 0, 1.5, true});
        passes.push_back(ResolvedPass{"LightTiles", QueueKind::Compute, 0, 0, 0.75, true});
        passes.push_back(ResolvedPass{"StreamingUpload", QueueKind::Copy, 0, 0, 0.0, false});
        auto summary = AggregatePasses(passes);
        CHECK(summary.total_ms == 4.75);
        CHECK(summary.untimed_count == 1);
        CHECK(summary.queues.size() == 3);
        CHECK(summary.queues[0].queue == QueueKind::Direct);
        CHECK(summary.queues[0].pass_count == 2 && summary.queues[0].timed_count == 2);
        CHECK(summary.queues[0].total_ms == 4.0);
        CHECK(summary.queues[0].max_ms == 2.5);
        CHECK(summary.queues[1].queue == QueueKind::Compute);
        CHECK(summary.queues[2].queue == QueueKind::Copy);
        CHECK(summary.queues[2].timed_count == 0);
        CHECK(summary.passes.size() == 3);
        CHECK(summary.passes[0].name == "MainPass" && summary.passes[0].total_ms == 4.0);
        CHECK(summary.passes[2].name == "StreamingUpload" && summary.passes[2].count == 1);
    }

    // The dumps: the text block and the JSON agree with the aggregate.
    {
        std::vector<ResolvedPass> passes;
        passes.push_back(ResolvedPass{"MainPass", QueueKind::Direct, 100, 3500, 3.4, true});
        passes.push_back(ResolvedPass{"Upload", QueueKind::Copy, 0, 0, 0.0, false});
        auto summary = AggregatePasses(passes);
        const std::string text = FormatPassTimingsText(summary, passes);
        CHECK(text.find("GPU pass timings") == 0);
        CHECK(text.find("(1 untimed)") != std::string::npos);
        CHECK(text.find("direct: passes 1, timed 1") != std::string::npos);
        CHECK(text.find("MainPass: x1 3.400 ms") != std::string::npos);
        CHECK(text.find("[copy] untimed Upload") != std::string::npos);
        const std::string json = FormatPassTimingsJson(summary, passes);
        CHECK(json.find("\"total_ms\":3.400") != std::string::npos);
        CHECK(json.find("\"untimed\":1") != std::string::npos);
        CHECK(json.find("\"queue\":\"direct\"") != std::string::npos);
        CHECK(json.find("\"name\":\"MainPass\"") != std::string::npos);
        CHECK(json.find("\"timed\":false") != std::string::npos);
        CHECK(json.back() == '}');
    }

    // The queue kind names a report carries.
    {
        CHECK(std::string(QueueKindName(QueueKind::Direct)) == "direct");
        CHECK(std::string(QueueKindName(QueueKind::Compute)) == "compute");
        CHECK(std::string(QueueKindName(QueueKind::Copy)) == "copy");
        CHECK(std::string(QueueKindName(QueueKind::Unknown)) == "unknown");
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "[f78-pass-profiler] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[f78-pass-profiler] all checks passed\n");
    return 0;
}
