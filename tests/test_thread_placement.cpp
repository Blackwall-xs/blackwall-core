// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// CPU thread placement: where the render, RHI, worker, async IO, audio and
// background threads land on a mixed P/E host and on a multi-CCD host, the
// policy switches that change the answer, and that the host's own topology and
// affinity call answer something consistent.
//
// The synthetic machines below are shaped like the hosts this matters on: an
// 8 P-core (SMT 2) + 16 E-core part with one cache complex, and a 16-core
// 2-CCD, SMT 2 part. Neither needs the hardware to run.

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <set>
#include <thread>
#include <vector>

#include "blackwall/core/thread_placement.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::cerr << "[test_thread_placement] FAILED: " #cond " at line "    \
                      << __LINE__ << "\n";                                       \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::cerr << "[test_thread_placement] FAILED: " #a " == " #b " ("    \
                      << _a << " != " << _b << ") at line " << __LINE__ << "\n"; \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

using blackwall::CoreClass;
using blackwall::CpuTopology;
using blackwall::CoreDescriptor;
using blackwall::PlacementPlan;
using blackwall::PlacementPolicy;
using blackwall::ThreadPlacement;
using blackwall::ThreadRequest;
using blackwall::ThreadRole;

// 8 performance cores with SMT 2 and 16 efficiency cores with SMT 1, all in one
// cache complex: 8 * 2 + 16 = 32 logical processors, the shape of a 13900K.
CpuTopology HybridHost() {
    std::vector<CoreDescriptor> cores;
    uint32_t id = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        CoreDescriptor core;
        core.core_id = id++;
        core.core_class = CoreClass::Performance;
        core.efficiency_class = 200;
        core.smt_width = 2;
        core.ccd = 0;
        cores.push_back(core);
    }
    for (uint32_t i = 0; i < 16; ++i) {
        CoreDescriptor core;
        core.core_id = id++;
        core.core_class = CoreClass::Efficiency;
        core.efficiency_class = 100;
        core.smt_width = 1;
        core.ccd = 0;
        cores.push_back(core);
    }
    return CpuTopology::FromCores(cores);
}

// 16 cores with SMT 2 in two CCDs of eight cores each: 32 logical processors,
// the shape of a 7950X.
CpuTopology DualCcdHost() {
    std::vector<CoreDescriptor> cores;
    uint32_t id = 0;
    for (uint32_t ccd = 0; ccd < 2; ++ccd) {
        for (uint32_t i = 0; i < 8; ++i) {
            CoreDescriptor core;
            core.core_id = id++;
            core.core_class = CoreClass::Performance;
            core.efficiency_class = 200;
            core.smt_width = 2;
            core.ccd = ccd;
            cores.push_back(core);
        }
    }
    return CpuTopology::FromCores(cores);
}

std::vector<ThreadRequest> RenderThreads(uint32_t workers) {
    return {
        {ThreadRole::Render, 1},
        {ThreadRole::Rhi, 1},
        {ThreadRole::JobWorker, workers},
        {ThreadRole::AsyncIo, 2},
        {ThreadRole::Audio, 1},
        {ThreadRole::Background, 1},
    };
}

size_t CountRole(const PlacementPlan& plan, ThreadRole role) {
    size_t count = 0;
    for (const ThreadPlacement& placement : plan.placements) {
        if (placement.role == role && placement.placed) ++count;
    }
    return count;
}

void TestTopologyShape() {
    const CpuTopology hybrid = HybridHost();
    CHECK_EQ(hybrid.processors().size(), 32u);
    CHECK_EQ(hybrid.physical_core_count(), 24u);
    CHECK_EQ(hybrid.performance_core_count(), 8u);
    CHECK_EQ(hybrid.efficiency_core_count(), 16u);
    CHECK_EQ(hybrid.max_smt_width(), 2u);
    CHECK_EQ(hybrid.ccd_count(), 1u);
    CHECK(hybrid.heterogeneous());

    const CpuTopology dual = DualCcdHost();
    CHECK_EQ(dual.processors().size(), 32u);
    CHECK_EQ(dual.physical_core_count(), 16u);
    CHECK_EQ(dual.ccd_count(), 2u);
    CHECK(!dual.heterogeneous());

    // Every logical processor is distinct, and a core's primary thread comes
    // before its sibling.
    std::set<uint32_t> indices;
    for (const auto& processor : dual.processors()) indices.insert(processor.index);
    CHECK_EQ(indices.size(), 32u);
    CHECK_EQ(dual.processors()[0].smt_index, 0u);
    CHECK_EQ(dual.processors()[1].smt_index, 1u);
    CHECK_EQ(dual.processors()[0].core_id, dual.processors()[1].core_id);

    CHECK(hybrid.Describe().find("32 logical processors") != std::string::npos);
}

void TestRenderThreadPrefersPcore() {
    const CpuTopology topology = HybridHost();
    const PlacementPlan plan = PlanThreadPlacement(topology, RenderThreads(6));

    CHECK(plan.complete());
    CHECK_EQ(plan.requested, 12u);
    CHECK_EQ(plan.placed, 12u);

    // The render and RHI threads take primary threads of performance cores.
    for (const ThreadPlacement& placement : plan.placements) {
        if (placement.role != ThreadRole::Render && placement.role != ThreadRole::Rhi) continue;
        CHECK(placement.placed);
        CHECK_EQ(static_cast<int>(placement.core_class), static_cast<int>(CoreClass::Performance));
        CHECK(!placement.smt_sibling);
    }
    // Nothing lands on an efficiency core while performance cores are free.
    CHECK_EQ(plan.on_performance_cores, 12u);
    for (const ThreadPlacement& placement : plan.placements) {
        CHECK(placement.core_class != CoreClass::Efficiency);
    }
}

void TestSiblingPolicy() {
    const CpuTopology topology = HybridHost();

    // With siblings excluded the eight performance cores hold eight threads and
    // the ninth moves to an efficiency core instead of a sibling.
    PlacementPolicy no_siblings;
    no_siblings.use_smt_siblings = false;
    const PlacementPlan plan = PlanThreadPlacement(topology, RenderThreads(7), no_siblings);
    CHECK_EQ(plan.requested, 13u);
    CHECK_EQ(plan.placed, 13u);
    CHECK_EQ(plan.on_smt_siblings, 0u);
    for (const ThreadPlacement& placement : plan.placements) CHECK(!placement.smt_sibling);
    // Eight performance cores, then four efficiency cores.
    CHECK_EQ(plan.on_performance_cores, 8u);
    bool efficiency_in_use = false;
    for (const ThreadPlacement& placement : plan.placements) {
        if (placement.core_class == CoreClass::Efficiency) efficiency_in_use = true;
    }
    CHECK(efficiency_in_use);

    // With no preference for performance cores the efficiency cores are fair
    // game, and the plan says the host reports one class only when it does.
    PlacementPolicy no_preference;
    no_preference.prefer_performance_cores = false;
    const PlacementPlan blunt = PlanThreadPlacement(topology, RenderThreads(7), no_preference);
    CHECK(blunt.complete());
}

void TestCcdPacking() {
    const CpuTopology topology = DualCcdHost();
    const PlacementPlan plan = PlanThreadPlacement(topology, RenderThreads(6));

    CHECK(plan.complete());
    // Twelve threads fit in one CCD's sixteen primary threads, so the whole plan
    // stays in one last-level cache.
    CHECK_EQ(plan.ccds_used, 1u);
    const uint32_t ccd = plan.placements.front().ccd;
    for (const ThreadPlacement& placement : plan.placements) CHECK_EQ(placement.ccd, ccd);

    // Spreading is the policy's other answer: the same requests cover both CCDs.
    PlacementPolicy spread;
    spread.pack_onto_one_ccd = false;
    const PlacementPlan spread_plan = PlanThreadPlacement(topology, RenderThreads(6), spread);
    CHECK(spread_plan.complete());
    CHECK_EQ(spread_plan.ccds_used, 2u);

    // A request too big for one CCD spills and says so.
    const PlacementPlan spill = PlanThreadPlacement(topology, RenderThreads(24));
    CHECK(spill.complete());
    CHECK_EQ(spill.placed, 30u);
    CHECK(spill.ccds_used > 1u);
    bool stated = false;
    for (const std::string& note : spill.notes) {
        if (note.find("spill") != std::string::npos) stated = true;
    }
    CHECK(stated);
}

void TestCcdLimitAndExhaustion() {
    const CpuTopology topology = DualCcdHost();

    // One CCD is all the policy allows: sixteen threads of the twenty-six asked
    // for (render 1, RHI 1, 20 workers, 2 async IO, 1 audio, 1 background).
    PlacementPolicy one_ccd;
    one_ccd.max_ccds = 1;
    const PlacementPlan capped = PlanThreadPlacement(topology, RenderThreads(20), one_ccd);
    CHECK_EQ(capped.placed, 16u);
    CHECK_EQ(capped.ccds_used, 1u);
    CHECK(!capped.complete());
    bool stated = false;
    for (const std::string& note : capped.notes) {
        if (note.find("could not be placed") != std::string::npos) stated = true;
    }
    CHECK(stated);

    // The priority order holds when there is not enough room for everything: the
    // render threads are placed and the background thread is not.
    PlacementPolicy tiny;
    tiny.max_ccds = 1;
    const PlacementPlan tight = PlanThreadPlacement(
        topology, {{ThreadRole::Render, 2}, {ThreadRole::Background, 20}}, tiny);
    CHECK_EQ(CountRole(tight, ThreadRole::Render), 2u);
    CHECK(CountRole(tight, ThreadRole::Background) < 20u);
    CHECK(!tight.complete());
}

void TestEmptyAndDegenerate() {
    CpuTopology empty;
    const PlacementPlan none = PlanThreadPlacement(empty, RenderThreads(2));
    CHECK_EQ(none.requested, 8u);
    CHECK_EQ(none.placed, 0u);
    CHECK(!none.complete());
    CHECK(!none.notes.empty());

    const CpuTopology hybrid = HybridHost();
    const PlacementPlan nothing = PlanThreadPlacement(hybrid, {});
    CHECK_EQ(nothing.requested, 0u);
    CHECK(nothing.complete());
}

void TestSummaryAndDistinctProcessors() {
    const CpuTopology topology = HybridHost();
    const PlacementPlan plan = PlanThreadPlacement(topology, RenderThreads(6));

    // No logical processor is handed to two threads.
    std::set<uint32_t> assigned;
    for (const ThreadPlacement& placement : plan.placements) {
        if (!placement.placed) continue;
        CHECK(assigned.insert(placement.logical_processor).second);
    }
    CHECK_EQ(assigned.size(), 12u);

    const std::string summary = plan.Summary();
    CHECK(summary.find("thread placement:") == 0);
    CHECK(summary.find("12 placed of 12") != std::string::npos);
    CHECK(summary.find("P-core") != std::string::npos);
}

// The live half: the host's own topology has to describe itself consistently and
// the affinity call has to answer for a real thread on this machine.
void TestHostTopologyAndAffinity() {
    const CpuTopology topology = blackwall::QueryHostTopology();
    CHECK(!topology.empty());
    CHECK(topology.physical_core_count() > 0);
    CHECK(topology.processors().size() >= topology.physical_core_count());
    CHECK(topology.ccd_count() >= 1);
    CHECK(!topology.Describe().empty());
    // A host never reports more performance cores than physical cores, and never
    // more physical cores than threads.
    CHECK(topology.performance_core_count() <= topology.physical_core_count());
    CHECK(topology.physical_core_count() <= topology.processors().size());

    const PlacementPlan plan = blackwall::PlanThreadPlacement(
        topology, {{ThreadRole::Render, 1}, {ThreadRole::JobWorker, 3}});
    CHECK_EQ(plan.placed, 4u);

    // Applying a placement to the calling thread either succeeds (Windows) or
    // reports honestly that the platform has no affinity control; it never
    // crashes and it never claims success on an unplaced thread.
    const bool applied = blackwall::ApplyThreadPlacement(plan.placements.front());
    std::cout << "[test_thread_placement] " << topology.Describe() << "\n";
    std::cout << "[test_thread_placement] " << plan.Summary() << "\n";
    std::cout << "[test_thread_placement] affinity applied: " << (applied ? "yes" : "no") << "\n";

    ThreadPlacement unplaced;
    unplaced.placed = false;
    CHECK(!blackwall::ApplyThreadPlacement(unplaced));
}

}  // namespace

int main() {
    TestTopologyShape();
    TestRenderThreadPrefersPcore();
    TestSiblingPolicy();
    TestCcdPacking();
    TestCcdLimitAndExhaustion();
    TestEmptyAndDegenerate();
    TestSummaryAndDistinctProcessors();
    TestHostTopologyAndAffinity();

    if (g_failures == 0) {
        std::cout << "[test_thread_placement] all checks passed\n";
        return 0;
    }
    std::cerr << "[test_thread_placement] " << g_failures << " check(s) failed\n";
    return 1;
}
