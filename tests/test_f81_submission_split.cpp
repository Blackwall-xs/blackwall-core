// F81 - dependency-closed submission splitting. Device-free: the planner is
// handed per-list dependency summaries and answers with the groups the batch
// is cut into, and every rule it applies is checked here - order preserved,
// boundaries only where they are dependency-closed, group sizes honoured,
// small batches untouched, and the ties resolved to a deterministic plan.
#include "sx_check.h"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/gpu/submission_split.h"

using blackwall::gpu::kDefaultSplitMinGroupSize;
using blackwall::gpu::kDefaultSplitMaxGroups;
using blackwall::gpu::PlanSubmissionGroups;
using blackwall::gpu::SplitListInfo;
using blackwall::gpu::SubmissionSplitPlan;
using blackwall::gpu::SubmissionSplitSwitchIsOn;

namespace {

SplitListInfo Plain() { return SplitListInfo{}; }

SplitListInfo Writer(uint64_t address) {
    SplitListInfo info;
    info.write_addresses.push_back(address);
    return info;
}

SplitListInfo Waiter(uint64_t address) {
    SplitListInfo info;
    info.wait_addresses.push_back(address);
    return info;
}

std::string PlanShape(const SubmissionSplitPlan& plan) {
    std::string shape;
    for (const auto& group : plan.groups) {
        if (!shape.empty()) shape += ",";
        shape += std::to_string(group.begin) + "-" + std::to_string(group.end);
    }
    return shape;
}

}  // namespace

int main() {
    // The switch: "1" arms it, everything else leaves it off.
    SX_REQUIRE(SubmissionSplitSwitchIsOn("1"));
    SX_REQUIRE(!SubmissionSplitSwitchIsOn(nullptr));
    SX_REQUIRE(!SubmissionSplitSwitchIsOn(""));
    SX_REQUIRE(!SubmissionSplitSwitchIsOn("0"));
    SX_REQUIRE(!SubmissionSplitSwitchIsOn("true"));
    SX_REQUIRE(!SubmissionSplitSwitchIsOn("1 "));

    // An empty batch and a batch too small to pay for two submissions are
    // never cut, whatever the boundaries look like.
    SX_REQUIRE(PlanSubmissionGroups({}).groups.empty());
    {
        std::vector<SplitListInfo> small(2 * kDefaultSplitMinGroupSize - 1, Plain());
        const SubmissionSplitPlan plan = PlanSubmissionGroups(small);
        SX_REQUIRE(!plan.split());
        SX_REQUIRE(plan.groups.size() == 1 && plan.groups[0].begin == 0 &&
                   plan.groups[0].end == small.size());
    }

    // A batch with no dependency records at all splits cleanly: the lists go
    // out contiguously, in order, covering the whole batch.
    {
        std::vector<SplitListInfo> batch(8, Plain());
        const SubmissionSplitPlan plan = PlanSubmissionGroups(batch);
        SX_REQUIRE(plan.split());
        SX_REQUIRE(plan.groups.size() == 2);
        SX_REQUIRE(plan.groups[0].begin == 0 && plan.groups[0].end == 4);
        SX_REQUIRE(plan.groups[1].begin == 4 && plan.groups[1].end == 8);
        SX_REQUIRE(plan.closed_boundaries == 7);
        SX_REQUIRE(plan.refused_boundaries == 0);
    }

    // The even split is the plan for a batch the minimum group size does not
    // constrain, and the tie between 4-4 and 4-4 keeps the earliest boundary.
    {
        std::vector<SplitListInfo> batch(9, Plain());
        const SubmissionSplitPlan plan = PlanSubmissionGroups(batch);
        // 9 into two: 4-5 or 5-4, both largest-segment 5; the earliest
        // boundary wins, so the plan is 0-4,4-9.
        SX_REQUIRE(PlanShape(plan) == "0-4,4-9");
    }

    // A batch large enough for three groups gets three, the segments as even
    // as the closed boundaries allow.
    {
        std::vector<SplitListInfo> batch(12, Plain());
        const SubmissionSplitPlan plan = PlanSubmissionGroups(batch);
        SX_REQUIRE(plan.groups.size() == 3);
        SX_REQUIRE(PlanShape(plan) == "0-4,4-8,8-12");
    }

    // A write before a boundary and a wait for the same address after it
    // refuse the boundary: the pair may not be cut.
    {
        std::vector<SplitListInfo> batch(8, Plain());
        batch[2] = Writer(0x1000);
        batch[5] = Waiter(0x1000);
        const SubmissionSplitPlan plan = PlanSubmissionGroups(batch);
        SX_REQUIRE(!plan.split());
        SX_REQUIRE(plan.refused_boundaries >= 1);
        SX_REQUIRE(plan.closed_boundaries + plan.refused_boundaries == 7);
    }

    // The other direction refuses too: a wait before the boundary and the
    // write it reads after it may not be cut either.
    {
        std::vector<SplitListInfo> batch(8, Plain());
        batch[2] = Waiter(0x2000);
        batch[5] = Writer(0x2000);
        const SubmissionSplitPlan plan = PlanSubmissionGroups(batch);
        SX_REQUIRE(!plan.split());
    }

    // The dependency only blocks the boundaries it spans: an address written
    // and waited for entirely before the candidate boundary leaves it closed.
    {
        std::vector<SplitListInfo> batch(12, Plain());
        batch[1] = Writer(0x3000);
        batch[3] = Waiter(0x3000);
        const SubmissionSplitPlan plan = PlanSubmissionGroups(batch);
        // The pairs sit inside the first quarter, so the 0-4 boundary and the
        // later ones stay closed and the batch still splits.
        SX_REQUIRE(plan.split());
        SX_REQUIRE(plan.groups[0].end >= 4);
    }

    // splits_on_wait on a list whose boundary is not dependency-closed does not
    // cut the batch there: the write/wait pair spans every boundary except the
    // last, so none of them is closed even where a list splits_on_wait, and the
    // plan falls back to one group rather than cutting the dependency.
    {
        std::vector<SplitListInfo> batch(8, Plain());
        batch[1] = Writer(0x4000);
        batch[6] = Waiter(0x4000);
        batch[4].splits_on_wait = true;
        const SubmissionSplitPlan plan = PlanSubmissionGroups(batch);
        SX_REQUIRE(!plan.split());
        // Boundaries 1 and 7 are closed; 2-6 are spanned by the 0x4000 write/wait
        // pair, so they are refused - including 4 where list 4 splits_on_wait
        // but the boundary is not dependency-closed.
        SX_REQUIRE(plan.closed_boundaries == 2);
        SX_REQUIRE(plan.refused_boundaries == 5);
        SX_REQUIRE(plan.closed_boundaries + plan.refused_boundaries == 7);
        SX_REQUIRE(plan.groups.size() == 1 && plan.groups[0].end == 8);
    }

    // When the closure refuses everything, the plan falls back to one group
    // splits_on_wait on a list whose boundary is not dependency-closed does not
    // cut the batch there: an unclosed write/wait boundary stays uncut, and the
    // closed count never exceeds the number of truly closed boundaries.
    {
        std::vector<SplitListInfo> batch(8, Plain());
        batch[2] = Writer(0x7000);
        batch[5] = Waiter(0x7000);
        batch[4].splits_on_wait = true;
        const SubmissionSplitPlan plan = PlanSubmissionGroups(batch);
        SX_REQUIRE(!plan.split());
        // Only boundaries 1, 2, 6 and 7 are closed; 3, 4 and 5 are spanned by
        // the 0x7000 write/wait pair, so they are refused - including 4 where
        // list 4 splits_on_wait but the boundary is not dependency-closed.
        SX_REQUIRE(plan.closed_boundaries == 4);
        SX_REQUIRE(plan.refused_boundaries == 3);
        SX_REQUIRE(plan.closed_boundaries + plan.refused_boundaries == 7);
        SX_REQUIRE(plan.groups.size() == 1 && plan.groups[0].end == 8);
    }

    // When the closure refuses everything, the plan falls back to one group
    // rather than cutting a dependency.
    {
        std::vector<SplitListInfo> batch(8, Plain());
        batch[0] = Writer(0x5000);
        batch[7] = Waiter(0x5000);
        const SubmissionSplitPlan plan = PlanSubmissionGroups(batch);
        SX_REQUIRE(!plan.split());
        SX_REQUIRE(plan.groups.size() == 1 && plan.groups[0].end == 8);
    }

    // The plan is a function of the batch alone: the same batch answers the
    // same shape twice.
    {
        std::vector<SplitListInfo> batch(10, Plain());
        batch[3] = Writer(0x6000);
        batch[8] = Waiter(0x6000);
        SX_REQUIRE(PlanShape(PlanSubmissionGroups(batch)) ==
                   PlanShape(PlanSubmissionGroups(batch)));
        SX_REQUIRE(!PlanSubmissionGroups(batch).split());
    }

    // A caller cannot ask the planner off its own rails: the caps hold, so
    // no plan ever names more than three groups or a group below the floor.
    {
        std::vector<SplitListInfo> batch(64, Plain());
        for (uint32_t ask_max = 0; ask_max <= 9; ++ask_max) {
            for (uint32_t ask_min = 0; ask_min <= 9; ++ask_min) {
                const SubmissionSplitPlan plan =
                    PlanSubmissionGroups(batch, ask_max, ask_min);
                SX_REQUIRE(plan.groups.size() >= 1);
                SX_REQUIRE(plan.groups.size() <= kDefaultSplitMaxGroups);
                SX_REQUIRE(plan.groups.front().begin == 0);
                SX_REQUIRE(plan.groups.back().end == 64);
                for (size_t g = 0; g < plan.groups.size(); ++g) {
                    const uint32_t begin = plan.groups[g].begin;
                    const uint32_t end = plan.groups[g].end;
                    SX_REQUIRE(begin < end || (g == 0 && batch.empty()));
                    if (g + 1 < plan.groups.size()) {
                        SX_REQUIRE(end == plan.groups[g + 1].begin);
                    }
                    if (plan.groups.size() > 1) {
                        SX_REQUIRE(end - begin >= kDefaultSplitMinGroupSize);
                    }
                }
            }
        }
    }

    // A two-group plan is what a batch between twice and three times the
    // minimum group size gets, even though three would fit more boundaries.
    {
        std::vector<SplitListInfo> batch(2 * kDefaultSplitMinGroupSize + 1, Plain());
        const SubmissionSplitPlan plan = PlanSubmissionGroups(batch);
        SX_REQUIRE(plan.groups.size() == 2);
    }

    std::cout << "test_f81_submission_split: all checks passed\n";
    return 0;
}
