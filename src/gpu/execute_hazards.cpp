// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/execute_hazards.h"

#include <algorithm>

namespace blackwall::gpu {

bool ExecuteCallPlan::StartsCall(uint32_t index) const {
    return std::find(call_starts.begin(), call_starts.end(), index) != call_starts.end();
}

ExecuteListHazardSet RecordExecuteListHazards(
    const std::vector<d3d12x::BottomOfPipeCommand>& commands) {
    ExecuteListHazardSet set;
    for (const d3d12x::BottomOfPipeCommand& command : commands) {
        if (command.address == 0 || !command.address_resolves) continue;
        switch (command.op) {
            case d3d12x::BottomOfPipeOp::Wait32:
            case d3d12x::BottomOfPipeOp::Wait64:
                set.compare_set.push_back(command.address);
                break;
            case d3d12x::BottomOfPipeOp::Write32:
            case d3d12x::BottomOfPipeOp::Write64:
                set.write_set.push_back(command.address);
                break;
            case d3d12x::BottomOfPipeOp::Timestamp:
                break;
        }
    }
    return set;
}

ExecuteCallPlan PlanExecuteCalls(const std::vector<ExecuteListHazardSet>& lists, bool gate_on) {
    ExecuteCallPlan plan;
    if (lists.empty()) return plan;
    plan.call_starts.push_back(0u);
    if (!gate_on) return plan;

    std::vector<uint64_t> earlier_writes;
    std::vector<uint32_t> boundaries;
    for (uint32_t i = 0; i < static_cast<uint32_t>(lists.size()); ++i) {
        const ExecuteListHazardSet& list = lists[i];
        bool conflicts = false;
        if (i > 0 && !list.compare_set.empty() && !earlier_writes.empty()) {
            for (const uint64_t compare : list.compare_set) {
                if (std::find(earlier_writes.begin(), earlier_writes.end(), compare) !=
                    earlier_writes.end()) {
                    conflicts = true;
                    break;
                }
            }
        }
        if (conflicts) {
            ++plan.separated_lists;
            boundaries.push_back(i);
            if (i + 1u < static_cast<uint32_t>(lists.size())) boundaries.push_back(i + 1u);
        }
        for (const uint64_t write : list.write_set) {
            if (std::find(earlier_writes.begin(), earlier_writes.end(), write) ==
                earlier_writes.end()) {
                earlier_writes.push_back(write);
            }
        }
    }
    std::sort(boundaries.begin(), boundaries.end());
    boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());
    for (const uint32_t boundary : boundaries) {
        plan.call_starts.push_back(boundary);
    }
    return plan;
}

}  // namespace blackwall::gpu
