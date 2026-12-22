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
#include "blackwall/runtime/hle_api.h"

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

uint32_t PopCount(uint64_t bits) {
    uint32_t count = 0;
    while (bits != 0) {
        count += static_cast<uint32_t>(bits & 1ull);
        bits >>= 1;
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

// The BLACKWALL_CORES setting: what a person types has to mean exactly one
// thing, and unreadable text must not silently become "use everything".
void TestCoreSelectionParsing() {
    using blackwall::CoreSelectionMode;

    const blackwall::CoreSelection automatic = blackwall::ParseCoreSelection("");
    CHECK_EQ(static_cast<int>(automatic.mode), static_cast<int>(CoreSelectionMode::Automatic));
    CHECK(automatic.valid);
    CHECK(automatic.enabled());
    CHECK(automatic.Describe().find("automatic") != std::string::npos);

    for (const char* word : {"auto", "Automatic", " default "}) {
        const blackwall::CoreSelection selection = blackwall::ParseCoreSelection(word);
        CHECK_EQ(static_cast<int>(selection.mode), static_cast<int>(CoreSelectionMode::Automatic));
        CHECK(selection.valid);
    }

    for (const char* word : {"off", "none", "disable", "disabled", "0"}) {
        const blackwall::CoreSelection selection = blackwall::ParseCoreSelection(word);
        CHECK_EQ(static_cast<int>(selection.mode), static_cast<int>(CoreSelectionMode::None));
        CHECK(selection.valid);
        CHECK(!selection.enabled());
        CHECK(selection.Describe().find("off") != std::string::npos);
    }

    const blackwall::CoreSelection count = blackwall::ParseCoreSelection("8");
    CHECK_EQ(static_cast<int>(count.mode), static_cast<int>(CoreSelectionMode::Count));
    CHECK_EQ(count.count, 8u);
    CHECK(count.valid);
    CHECK(count.Describe().find("8") != std::string::npos);

    const blackwall::CoreSelection list = blackwall::ParseCoreSelection("0-7,16-23");
    CHECK_EQ(static_cast<int>(list.mode), static_cast<int>(CoreSelectionMode::Explicit));
    CHECK_EQ(list.processors.size(), 16u);
    CHECK_EQ(list.processors[7], 7u);
    CHECK_EQ(list.processors[8], 16u);
    CHECK_EQ(list.processors[15], 23u);

    // Written out of order and repeated: sorted, deduplicated, still that list.
    const blackwall::CoreSelection messy = blackwall::ParseCoreSelection("3,1,3,2");
    CHECK_EQ(static_cast<int>(messy.mode), static_cast<int>(CoreSelectionMode::Explicit));
    CHECK_EQ(messy.processors.size(), 3u);
    CHECK_EQ(messy.processors[0], 1u);
    CHECK_EQ(messy.processors[1], 2u);
    CHECK_EQ(messy.processors[2], 3u);

    // Unreadable text never becomes a guess.
    for (const char* text : {"many", "0-", "7-3", "1,,2", "0-99999", "-1"}) {
        const blackwall::CoreSelection selection = blackwall::ParseCoreSelection(text);
        CHECK(!selection.valid);
        CHECK_EQ(static_cast<int>(selection.mode), static_cast<int>(CoreSelectionMode::Automatic));
        CHECK(selection.processors.empty());
    }
}

void TestApplyCoreSelection() {
    const CpuTopology hybrid = HybridHost();

    // Automatic is the topology unchanged; off is no topology at all.
    const CpuTopology automatic =
        blackwall::ApplyCoreSelection(hybrid, blackwall::ParseCoreSelection("auto"));
    CHECK_EQ(automatic.processors().size(), 32u);
    const CpuTopology off = blackwall::ApplyCoreSelection(hybrid, blackwall::ParseCoreSelection("off"));
    CHECK(off.empty());
    CHECK_EQ(off.processors().size(), 0u);

    // "10" is the first ten processors with P-core primary threads first: the
    // eight primaries, then two of their siblings, and no efficiency core.
    const CpuTopology ten = blackwall::ApplyCoreSelection(hybrid, blackwall::ParseCoreSelection("10"));
    CHECK_EQ(ten.processors().size(), 10u);
    CHECK_EQ(ten.performance_core_count(), 8u);
    CHECK_EQ(ten.efficiency_core_count(), 0u);
    uint32_t primaries = 0;
    for (const auto& processor : ten.processors()) {
        CHECK_EQ(static_cast<int>(processor.core_class), static_cast<int>(CoreClass::Performance));
        if (processor.smt_index == 0) ++primaries;
    }
    CHECK_EQ(primaries, 8u);

    // A list takes exactly the indices listed, even when they mix P and E cores.
    const CpuTopology listed =
        blackwall::ApplyCoreSelection(hybrid, blackwall::ParseCoreSelection("0-3,16,17"));
    CHECK_EQ(listed.processors().size(), 6u);
    std::set<uint32_t> indices;
    for (const auto& processor : listed.processors()) indices.insert(processor.index);
    CHECK_EQ(indices.size(), 6u);
    CHECK(indices.count(0) == 1 && indices.count(16) == 1 && indices.count(17) == 1);

    // An unreadable setting keeps the whole topology, because it is Automatic.
    const CpuTopology fallback =
        blackwall::ApplyCoreSelection(hybrid, blackwall::ParseCoreSelection("junk"));
    CHECK_EQ(fallback.processors().size(), 32u);

    // The selection never invents a processor the host does not have.
    const CpuTopology outside =
        blackwall::ApplyCoreSelection(hybrid, blackwall::ParseCoreSelection("100-103"));
    CHECK(outside.empty());
}

// A host that names its own slots (a CPU set or a processor information table)
// must be believed: the topology uses exactly those (group, bit) pairs rather
// than packing from zero.
void TestExplicitThreadSlots() {
    std::vector<CoreDescriptor> cores;
    CoreDescriptor first;
    first.core_id = 7;
    first.core_class = CoreClass::Performance;
    first.ccd = 0;
    first.thread_slots = {{0, 6}, {0, 7}};
    cores.push_back(first);
    CoreDescriptor second;
    second.core_id = 9;
    second.core_class = CoreClass::Efficiency;
    second.ccd = 1;
    second.thread_slots = {{1, 3}};
    cores.push_back(second);

    const CpuTopology topology = CpuTopology::FromCores(cores);
    CHECK_EQ(topology.processors().size(), 3u);
    CHECK_EQ(topology.physical_core_count(), 2u);
    CHECK_EQ(topology.max_smt_width(), 2u);
    CHECK_EQ(topology.ccd_count(), 2u);
    CHECK(topology.heterogeneous());
    CHECK_EQ(topology.processors()[0].group, 0u);
    CHECK_EQ(topology.processors()[0].bit, 6u);
    CHECK_EQ(topology.processors()[0].index, 6u);
    CHECK_EQ(topology.processors()[0].core_id, 7u);
    CHECK_EQ(topology.processors()[0].smt_index, 0u);
    CHECK_EQ(topology.processors()[1].bit, 7u);
    CHECK_EQ(topology.processors()[1].smt_index, 1u);
    CHECK_EQ(topology.processors()[2].group, 1u);
    CHECK_EQ(topology.processors()[2].bit, 3u);
    CHECK_EQ(topology.processors()[2].index, 64u + 3u);

    // A derived core sharing a group with an explicit one takes a free bit,
    // and no logical processor is handed out twice.
    CoreDescriptor derived;
    derived.core_id = 11;
    derived.core_class = CoreClass::Efficiency;
    derived.smt_width = 1;
    derived.group = 0;
    cores.push_back(derived);
    const CpuTopology mixed = CpuTopology::FromCores(cores);
    CHECK_EQ(mixed.processors().size(), 4u);
    CHECK_EQ(mixed.processors().back().core_id, 11u);
    CHECK(mixed.processors().back().bit != 6u && mixed.processors().back().bit != 7u);
    std::set<uint32_t> indices;
    for (const auto& processor : mixed.processors()) CHECK(indices.insert(processor.index).second);
}

void TestRemapConsoleAffinity() {
    const CpuTopology dual = DualCcdHost();

    // A console mask of sixteen threads becomes sixteen primary
    // performance-core threads. Each CCD holds eight primaries, so sixteen
    // render primaries span both CCDs; eight threads fit in one CCD.
    const blackwall::AffinityRemap sixteen = blackwall::RemapConsoleAffinity(dual, 0xFFFFull);
    CHECK_EQ(sixteen.requested, 16u);
    CHECK_EQ(sixteen.remapped, 16u);
    CHECK_EQ(sixteen.primary_threads, 16u);
    CHECK_EQ(sixteen.smt_siblings, 0u);
    CHECK_EQ(sixteen.ccds_used, 2u);
    CHECK_EQ(sixteen.group, 0u);
    CHECK(sixteen.applied());
    CHECK_EQ(PopCount(sixteen.mask), 16u);
    CHECK(sixteen.note.find("console mask 0xFFFF") != std::string::npos);
    CHECK(sixteen.note.find("16 primary") != std::string::npos);

    // Eight render threads fit on the eight primaries of the home CCD.
    const blackwall::AffinityRemap eight = blackwall::RemapConsoleAffinity(dual, 0xFFull);
    CHECK_EQ(eight.requested, 8u);
    CHECK_EQ(eight.remapped, 8u);
    CHECK_EQ(eight.primary_threads, 8u);
    CHECK_EQ(eight.smt_siblings, 0u);
    CHECK_EQ(eight.ccds_used, 1u);

    // A mask that asks for more threads than the topology has places what it
    // can and says how many it could not.
    const blackwall::AffinityRemap too_many =
        blackwall::RemapConsoleAffinity(dual, 0xFFFFFFFFFFFFFFFFull);
    CHECK_EQ(too_many.requested, 64u);
    CHECK_EQ(too_many.remapped, 32u);
    CHECK_EQ(PopCount(too_many.mask), 32u);
    CHECK(too_many.note.find("not placed") != std::string::npos);

    // A hybrid host gets one primary thread per P core before any sibling.
    const blackwall::AffinityRemap hybrid = blackwall::RemapConsoleAffinity(HybridHost(), 0x3ull);
    CHECK_EQ(hybrid.requested, 2u);
    CHECK_EQ(hybrid.remapped, 2u);
    CHECK_EQ(hybrid.primary_threads, 2u);
    CHECK_EQ(hybrid.smt_siblings, 0u);

    // Issue #1014: distinct single-bit guest masks keep their guest core
    // identity and land on distinct host logical processors.
    const blackwall::AffinityRemap single0 = blackwall::RemapConsoleAffinity(dual, 0x1ull);
    const blackwall::AffinityRemap single1 = blackwall::RemapConsoleAffinity(dual, 0x2ull);
    const blackwall::AffinityRemap single2 = blackwall::RemapConsoleAffinity(dual, 0x4ull);
    CHECK_EQ(single0.remapped, 1u);
    CHECK_EQ(single1.remapped, 1u);
    CHECK_EQ(single2.remapped, 1u);
    CHECK_EQ(PopCount(single0.mask), 1u);
    CHECK_EQ(PopCount(single1.mask), 1u);
    CHECK_EQ(PopCount(single2.mask), 1u);
    CHECK(single0.mask != single1.mask);
    CHECK(single0.mask != single2.mask);
    CHECK(single1.mask != single2.mask);
    CHECK(single0.placements.front().logical_processor !=
          single1.placements.front().logical_processor);
    CHECK(single0.placements.front().logical_processor !=
          single2.placements.front().logical_processor);
    CHECK(single1.placements.front().logical_processor !=
          single2.placements.front().logical_processor);

    // A mask of zero asks for nothing and is not applied.
    const blackwall::AffinityRemap empty = blackwall::RemapConsoleAffinity(dual, 0);
    CHECK_EQ(empty.requested, 0u);
    CHECK_EQ(empty.remapped, 0u);
    CHECK_EQ(empty.mask, 0ull);
    CHECK(!empty.applied());
    CHECK(empty.note.find("names no thread") != std::string::npos);
}

// The process-wide service: the switch, the selection, the synthetic topology
// seam and the counters a log reads.
void TestPlacementService() {
    using blackwall::CoreSelectionMode;
    auto& service = blackwall::ThreadPlacementService::Instance();

    // Off: every request comes back unplaced with a note, and the console mask
    // passes through instead of being remapped to nothing.
    service.Configure(false, "");
    CHECK(!service.enabled());
    const PlacementPlan off_plan = service.Plan(RenderThreads(2));
    CHECK_EQ(off_plan.requested, 8u);
    CHECK_EQ(off_plan.placed, 0u);
    CHECK(!off_plan.notes.empty());
    CHECK(off_plan.notes.back().find("off") != std::string::npos);
    const blackwall::AffinityRemap off_remap = service.Remap(0x3ull);
    CHECK_EQ(off_remap.requested, 0u);
    CHECK_EQ(off_remap.remapped, 0u);
    CHECK(!off_remap.applied());
    CHECK(off_remap.note.find("passes through") != std::string::npos);
    CHECK(service.Summary().find("thread placement: off") == 0);

    // "off" as the selection turns the switch off whatever the caller asked.
    service.Configure(true, "off");
    CHECK(!service.enabled());
    CHECK_EQ(static_cast<int>(service.selection().mode), static_cast<int>(CoreSelectionMode::None));

    // On, with a synthetic host: the service plans against the topology it was
    // given and reports it in the summary.
    service.Configure(true, "");
    CHECK(service.enabled());
    CHECK_EQ(static_cast<int>(service.selection().mode), static_cast<int>(CoreSelectionMode::Automatic));
    service.SetTopologyForTest(HybridHost());
    CHECK_EQ(service.Topology().processors().size(), 32u);
    const PlacementPlan plan = service.Plan(RenderThreads(4));
    CHECK_EQ(plan.requested, 10u);
    CHECK(plan.complete());

    // The remap counters answer both outcomes, so a log can say what happened.
    const blackwall::AffinityRemap remap = service.Remap(0xFull);
    CHECK_EQ(remap.requested, 4u);
    CHECK_EQ(remap.remapped, 4u);
    const uint32_t remaps_before = service.remaps();
    const uint32_t failures_before = service.remap_failures();
    service.RecordRemap(remap.applied());
    service.RecordRemap(false);
    CHECK_EQ(service.remaps(), remaps_before + 1u);
    CHECK_EQ(service.remap_failures(), failures_before + 1u);
    const std::string summary = service.Summary();
    CHECK(summary.find("thread placement: on") == 0);
    CHECK(summary.find("remap(s)") != std::string::npos);
    CHECK(summary.find("32 logical processors") != std::string::npos);

    // An unreadable setting leaves the switch on, the selection automatic, and
    // says so in the summary.
    service.Configure(true, "many");
    CHECK(service.enabled());
    CHECK(!service.selection().valid);
    CHECK_EQ(static_cast<int>(service.selection().mode), static_cast<int>(CoreSelectionMode::Automatic));
    CHECK(service.Summary().find("could not be read") != std::string::npos);

    // A count selection is parsed and kept by the service.
    service.Configure(true, "4");
    CHECK_EQ(static_cast<int>(service.selection().mode), static_cast<int>(CoreSelectionMode::Count));
    CHECK_EQ(service.selection().count, 4u);

#if defined(_WIN32)
    // The console affinity calls a title imports are overridden, so a remap is
    // what the guest reaches rather than the host's own scheduling calls.
    CHECK(blackwall::hle::LookupOverride("kernel32.dll", "SetThreadAffinityMask", false, 0) != nullptr);
    CHECK(blackwall::hle::LookupOverride("kernel32.dll", "SetThreadGroupAffinity", false, 0) != nullptr);
#endif

    // Leave the process-wide state as it was found: off.
    service.Configure(false, "");
    CHECK(!service.enabled());
}

#if defined(_WIN32)
void TestI1014SharedPlacementFreshView() {
    auto& service = blackwall::ThreadPlacementService::Instance();
    service.Configure(true, "4", "1");
    service.SetTopologyForTest(HybridHost());
    const uint32_t remaps_before = service.remaps();
    const uint32_t failures_before = service.remap_failures();
    service.RecordRemap(true);
    service.RecordRemap(false);
    CHECK_EQ(service.remaps(), remaps_before + 1u);
    CHECK_EQ(service.remap_failures(), failures_before + 1u);

    blackwall::ThreadPlacementSharedView view{};
    CHECK(blackwall::ReadThreadPlacementSharedViewForTest(&view));
    CHECK(view.initialized);
    CHECK(view.enabled);
    CHECK_EQ(view.selection_mode, static_cast<uint32_t>(blackwall::CoreSelectionMode::Count));
    CHECK_EQ(view.selection_count, 4u);
    CHECK_EQ(view.reserved_cores, 1u);
    CHECK_EQ(view.remaps, remaps_before + 1u);
    CHECK_EQ(view.remap_failures, failures_before + 1u);

    service.Configure(false, "");
    CHECK(!service.enabled());
}
#endif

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
    TestCoreSelectionParsing();
    TestApplyCoreSelection();
    TestExplicitThreadSlots();
    TestRemapConsoleAffinity();
    TestPlacementService();
#if defined(_WIN32)
    TestI1014SharedPlacementFreshView();
#endif

    if (g_failures == 0) {
        std::cout << "[test_thread_placement] all checks passed\n";
        return 0;
    }
    std::cerr << "[test_thread_placement] " << g_failures << " check(s) failed\n";
    return 1;
}
