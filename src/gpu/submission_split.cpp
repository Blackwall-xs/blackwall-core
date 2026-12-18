// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/submission_split.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace blackwall::gpu {

bool SubmissionSplitSwitchIsOn(const char* value) {
    if (!value) return false;
    return value[0] == '1' && value[1] == '\0';
}

bool SubmissionSplitEnabled() {
    static const bool enabled = SubmissionSplitSwitchIsOn(std::getenv("BLACKWALL_SPLIT_SUBMISSIONS"));
    return enabled;
}

namespace {

// True when no wait in the lists at or after `i` pairs with a write in the
// lists before `i`, and no write at or after `i` pairs with a wait before it.
// A wait pairs with a write when both name the same address: cutting between
// them would put the bottom-of-pipe write of one group and the wait that
// reads that address in another, and the closure rule refuses the boundary
// rather than reason about which side the fence lands on.
bool BoundaryIsClosed(const std::vector<SplitListInfo>& lists, uint32_t i) {
    for (uint32_t k = 0; k < i; ++k) {
        for (const uint64_t address : lists[k].write_addresses) {
            for (uint32_t j = i; j < lists.size(); ++j) {
                for (const uint64_t wait : lists[j].wait_addresses) {
                    if (wait == address) return false;
                }
            }
        }
        for (const uint64_t wait : lists[k].wait_addresses) {
            for (uint32_t j = i; j < lists.size(); ++j) {
                for (const uint64_t address : lists[j].write_addresses) {
                    if (wait == address) return false;
                }
            }
        }
    }
    return true;
}

// The group count the batch is worth: three when three minimum-sized groups
// fit, two when two do, and the caller has already refused smaller batches.
uint32_t TargetGroupCount(uint32_t count, uint32_t min_group_size) {
    if (count >= 3 * min_group_size) return 3;
    return 2;
}

}  // namespace

SubmissionSplitPlan PlanSubmissionGroups(const std::vector<SplitListInfo>& lists,
                                         uint32_t max_groups,
                                         uint32_t min_group_size) {
    SubmissionSplitPlan plan;
    if (lists.size() > UINT32_MAX) return plan;  // groups index uint32_t boundaries
    const size_t n = lists.size();
    if (max_groups == 0 || max_groups > kDefaultSplitMaxGroups) max_groups = kDefaultSplitMaxGroups;
    if (min_group_size < kDefaultSplitMinGroupSize) min_group_size = kDefaultSplitMinGroupSize;
    if (min_group_size == 0) min_group_size = 1;
    if (n == 0) return plan;

    plan.closed_boundaries = 0;
    plan.refused_boundaries = 0;
    for (size_t i = 1; i < n; ++i) {
        if (BoundaryIsClosed(lists, static_cast<uint32_t>(i))) {
            ++plan.closed_boundaries;
        } else {
            ++plan.refused_boundaries;
        }
    }

    // One group covering the batch is the answer whenever the batch is too
    // small to pay for two submissions or the caller asked for one group.
    if (max_groups < 2 || n < 2 * min_group_size) {
        plan.groups.push_back(SubmissionSplitPlan::Group{0, static_cast<uint32_t>(n)});
        return plan;
    }

    // Every closed interior boundary is a candidate, an F28 split point
    // included: the queue already cuts the submission there, so a group
    // boundary there costs nothing extra. A list that splits on its own wait
    // is still only a candidate where the boundary is dependency-closed, so a
    // splits_on_wait list never cuts across an unclosed write/wait boundary
    // and closed.size() never exceeds plan.closed_boundaries.
    std::vector<uint32_t> closed;
    closed.reserve(plan.closed_boundaries);
    for (size_t i = 1; i < n; ++i) {
        if (BoundaryIsClosed(lists, static_cast<uint32_t>(i))) {
            closed.push_back(static_cast<uint32_t>(i));
        }
    }
    if (closed.empty()) {
        plan.groups.push_back(SubmissionSplitPlan::Group{0, static_cast<uint32_t>(n)});
        return plan;
    }

    const uint32_t target = TargetGroupCount(static_cast<uint32_t>(n), min_group_size) <= max_groups
                                ? TargetGroupCount(static_cast<uint32_t>(n), min_group_size)
                                : max_groups;
    if (target >= 3 && closed.size() >= 2) {
        // Two boundaries, each segment at least the minimum, the largest
        // segment as small as the candidates allow. Ties keep the earliest
        // boundaries so a plan is a function of the batch alone.
        uint32_t best_i = 0;
        uint32_t best_j = 0;
        uint32_t best_largest = 0;
        bool found = false;
        for (size_t a = 0; a < closed.size(); ++a) {
            for (size_t b = a + 1; b < closed.size(); ++b) {
                const uint32_t i = closed[a];
                const uint32_t j = closed[b];
                const uint32_t first = i;
                const uint32_t second = j - i;
                const uint32_t third = static_cast<uint32_t>(n - j);
                if (first < min_group_size || second < min_group_size ||
                    third < min_group_size) {
                    continue;
                }
                const uint32_t largest = std::max(first, std::max(second, third));
                if (!found || largest < best_largest) {
                    found = true;
                    best_i = i;
                    best_j = j;
                    best_largest = largest;
                }
            }
        }
        if (found) {
            plan.groups.push_back(SubmissionSplitPlan::Group{0, best_i});
            plan.groups.push_back(SubmissionSplitPlan::Group{best_i, best_j});
            plan.groups.push_back(SubmissionSplitPlan::Group{best_j, static_cast<uint32_t>(n)});
            return plan;
        }
    }

    // One boundary, again the largest segment as small as the candidates
    // allow, ties keeping the earliest boundary.
    uint32_t best_i = 0;
    uint32_t best_largest = 0;
    bool found = false;
    for (const uint32_t i : closed) {
        const uint32_t first = i;
        const uint32_t second = static_cast<uint32_t>(n - i);
        if (first < min_group_size || second < min_group_size) continue;
        const uint32_t largest = std::max(first, second);
        if (!found || largest < best_largest) {
            found = true;
            best_i = i;
            best_largest = largest;
        }
    }
    if (!found) {
        plan.groups.push_back(SubmissionSplitPlan::Group{0, static_cast<uint32_t>(n)});
        return plan;
    }
    plan.groups.push_back(SubmissionSplitPlan::Group{0, best_i});
    plan.groups.push_back(SubmissionSplitPlan::Group{best_i, static_cast<uint32_t>(n)});
    return plan;
}


}  // namespace blackwall::gpu
