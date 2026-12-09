// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/core/thread_placement.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>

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
namespace {

// Rank a core class for the candidate order: with the preference on, a
// performance core always beats an efficiency core, and a host that reports one
// class at all (Unknown) sorts with the performance cores.
int ClassRank(CoreClass core_class) {
    switch (core_class) {
        case CoreClass::Performance: return 0;
        case CoreClass::Unknown: return 1;
        case CoreClass::Efficiency: return 2;
    }
    return 1;
}

struct Candidate {
    LogicalProcessor processor;
    uint32_t core_candidates_left = 0;  // free threads on the same core, filled while planning
};

std::string Format(const char* format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    return std::string(buffer);
}

}  // namespace

const char* CoreClassName(CoreClass core_class) {
    switch (core_class) {
        case CoreClass::Performance: return "P-core";
        case CoreClass::Efficiency: return "E-core";
        case CoreClass::Unknown: return "core";
    }
    return "core";
}

const char* ThreadRoleName(ThreadRole role) {
    switch (role) {
        case ThreadRole::Render: return "render";
        case ThreadRole::Rhi: return "rhi";
        case ThreadRole::JobWorker: return "worker";
        case ThreadRole::AsyncIo: return "async-io";
        case ThreadRole::Audio: return "audio";
        case ThreadRole::Background: return "background";
        case ThreadRole::Count: break;
    }
    return "unknown";
}

CpuTopology CpuTopology::FromCores(const std::vector<CoreDescriptor>& cores) {
    CpuTopology topology;
    topology.processors_.reserve(cores.size() * 2);
    // The bit a logical processor takes inside its group's affinity mask: each
    // group is packed from bit 0 in core order, primary threads first.
    std::vector<std::pair<uint32_t, uint32_t>> group_next_bit;  // (group, next free bit)
    for (const CoreDescriptor& core : cores) {
        const uint32_t width = std::max<uint32_t>(1, core.smt_width);
        uint32_t* next_bit = nullptr;
        for (auto& entry : group_next_bit) {
            if (entry.first == core.group) next_bit = &entry.second;
        }
        if (next_bit == nullptr) {
            group_next_bit.emplace_back(core.group, 0u);
            next_bit = &group_next_bit.back().second;
        }
        for (uint32_t slot = 0; slot < width; ++slot) {
            LogicalProcessor processor;
            const uint32_t bit = (*next_bit)++ % 64u;
            processor.index = core.group * 64u + bit;
            processor.group = core.group;
            processor.bit = static_cast<uint8_t>(bit);
            processor.core_id = core.core_id;
            processor.smt_index = slot;
            processor.core_class = core.core_class;
            processor.ccd = core.ccd;
            topology.processors_.push_back(processor);
        }
        ++topology.physical_cores_;
        if (core.core_class == CoreClass::Performance) ++topology.performance_cores_;
        if (core.core_class == CoreClass::Efficiency) ++topology.efficiency_cores_;
        topology.max_smt_width_ = std::max(topology.max_smt_width_, width);
        topology.ccds_ = std::max(topology.ccds_, core.ccd + 1);
    }
    topology.heterogeneous_ = topology.performance_cores_ > 0 && topology.efficiency_cores_ > 0;
    return topology;
}

std::string CpuTopology::Describe() const {
    if (processors_.empty()) return "topology: no logical processors reported";
    const char* classes =
        heterogeneous() ? (performance_core_count() > 0 ? "mixed P/E" : "one class") : "one class";
    return Format(
        "topology: %zu logical processors, %u physical cores (%s %u P + %u E), %u CCD(s), SMT %u",
        processors_.size(), physical_cores_, classes, performance_core_count(),
        efficiency_core_count(), ccd_count(), max_smt_width());
}

std::string PlacementPlan::Summary() const {
    return Format(
        "thread placement: %u placed of %u (%u P-core, %u SMT sibling), %u CCD(s)",
        placed, requested, on_performance_cores, on_smt_siblings, ccds_used);
}

PlacementPlan PlanThreadPlacement(
    const CpuTopology& topology,
    const std::vector<ThreadRequest>& requests,
    const PlacementPolicy& policy) {
    PlacementPlan plan;
    plan.notes.push_back(topology.Describe());

    std::vector<ThreadPlacement> requested_slots;
    for (const ThreadRequest& request : requests) {
        plan.requested += request.count;
        for (uint32_t slot = 0; slot < request.count; ++slot) {
            ThreadPlacement placement;
            placement.role = request.role;
            placement.slot = slot;
            requested_slots.push_back(placement);
        }
    }
    if (plan.requested == 0) {
        plan.notes.push_back("no threads requested");
        return plan;
    }
    if (topology.empty()) {
        plan.notes.push_back("no placement is possible: the topology is empty");
        return plan;
    }

    // Candidate order. The CCD order is decided before it is used: with packing
    // on, the CCD that holds the most primary performance-core threads becomes
    // the home CCD so the widest part of the plan stays in one last-level cache.
    std::vector<uint32_t> ccd_ids;
    for (const LogicalProcessor& processor : topology.processors()) {
        if (std::find(ccd_ids.begin(), ccd_ids.end(), processor.ccd) == ccd_ids.end()) {
            ccd_ids.push_back(processor.ccd);
        }
    }
    std::sort(ccd_ids.begin(), ccd_ids.end());

    uint32_t home_ccd = ccd_ids.front();
    if (policy.pack_onto_one_ccd) {
        size_t best = 0;
        for (const uint32_t ccd : ccd_ids) {
            size_t primary = 0;
            for (const LogicalProcessor& processor : topology.processors()) {
                if (processor.ccd != ccd || processor.smt_index != 0) continue;
                // A performance core counts for more than an efficiency core here.
                primary += processor.core_class == CoreClass::Efficiency ? 1u : 2u;
            }
            if (primary > best) {
                best = primary;
                home_ccd = ccd;
            }
        }
    }

    std::vector<uint32_t> allowed_ccds = ccd_ids;
    if (policy.max_ccds > 0 && allowed_ccds.size() > policy.max_ccds) {
        allowed_ccds.resize(policy.max_ccds);
        plan.notes.push_back(Format(
            "the plan is limited to %u CCD(s) by policy; %zu CCD(s) are left unused",
            policy.max_ccds, ccd_ids.size() - allowed_ccds.size()));
    }

    std::vector<Candidate> candidates;
    for (const LogicalProcessor& processor : topology.processors()) {
        const bool allowed =
            std::find(allowed_ccds.begin(), allowed_ccds.end(), processor.ccd) != allowed_ccds.end();
        if (allowed) candidates.push_back(Candidate{processor, 0});
    }
    if (candidates.empty()) {
        plan.notes.push_back("no placement is possible: the policy excludes every CCD");
        return plan;
    }

    std::stable_sort(candidates.begin(), candidates.end(), [&](const Candidate& a, const Candidate& b) {
        if (policy.prefer_performance_cores && topology.heterogeneous()) {
            const int rank_a = ClassRank(a.processor.core_class);
            const int rank_b = ClassRank(b.processor.core_class);
            if (rank_a != rank_b) return rank_a < rank_b;
        }
        if (policy.pack_onto_one_ccd) {
            const bool home_a = a.processor.ccd == home_ccd;
            const bool home_b = b.processor.ccd == home_ccd;
            if (home_a != home_b) return home_a;
        }
        if (policy.use_smt_siblings && a.processor.smt_index != b.processor.smt_index) {
            return a.processor.smt_index < b.processor.smt_index;
        }
        if (a.processor.ccd != b.processor.ccd) return a.processor.ccd < b.processor.ccd;
        return a.processor.index < b.processor.index;
    });

    std::vector<bool> used(candidates.size(), false);
    uint32_t ccds_spilled_to = 0;
    bool used_efficiency_core = false;
    bool used_primary_only_fallback = false;

    // Assign by role priority; the placements vector keeps the request order.
    for (uint32_t priority = 0; priority < static_cast<uint32_t>(ThreadRole::Count); ++priority) {
        const ThreadRole role = static_cast<ThreadRole>(priority);
        const bool primary_only =
            policy.keep_render_threads_on_primary_threads &&
            (role == ThreadRole::Render || role == ThreadRole::Rhi);
        for (size_t slot = 0; slot < requested_slots.size(); ++slot) {
            if (requested_slots[slot].role != role) continue;

            long chosen = -1;
            for (size_t i = 0; i < candidates.size() && chosen < 0; ++i) {
                if (used[i]) continue;
                if (!policy.use_smt_siblings && candidates[i].processor.smt_index != 0) continue;
                if (primary_only && candidates[i].processor.smt_index != 0) continue;
                chosen = static_cast<long>(i);
            }
            // A render thread on a sibling is still better than no render
            // thread at all, but the plan says so.
            if (chosen < 0 && primary_only && policy.use_smt_siblings) {
                for (size_t i = 0; i < candidates.size() && chosen < 0; ++i) {
                    if (used[i]) continue;
                    if (candidates[i].processor.ccd != home_ccd) continue;
                    chosen = static_cast<long>(i);
                    used_primary_only_fallback = true;
                }
                for (size_t i = 0; i < candidates.size() && chosen < 0; ++i) {
                    if (used[i]) continue;
                    chosen = static_cast<long>(i);
                    used_primary_only_fallback = true;
                }
            }
            if (chosen < 0) continue;  // left unplaced

            used[static_cast<size_t>(chosen)] = true;
            const LogicalProcessor& processor = candidates[static_cast<size_t>(chosen)].processor;
            ThreadPlacement& placement = requested_slots[slot];
            placement.logical_processor = processor.index;
            placement.group = processor.group;
            placement.core_id = processor.core_id;
            placement.ccd = processor.ccd;
            placement.smt_index = processor.smt_index;
            placement.core_class = processor.core_class;
            placement.smt_sibling = processor.smt_index != 0;
            placement.placed = true;

            if (processor.ccd != home_ccd) ++ccds_spilled_to;
            if (processor.core_class == CoreClass::Efficiency) used_efficiency_core = true;
        }
    }

    std::vector<uint32_t> ccds_in_use;
    for (const ThreadPlacement& placement : requested_slots) {
        if (!placement.placed) continue;
        ++plan.placed;
        if (placement.core_class == CoreClass::Performance) ++plan.on_performance_cores;
        if (placement.smt_sibling) ++plan.on_smt_siblings;
        if (std::find(ccds_in_use.begin(), ccds_in_use.end(), placement.ccd) == ccds_in_use.end()) {
            ccds_in_use.push_back(placement.ccd);
        }
    }
    plan.placements = requested_slots;
    plan.ccds_used = static_cast<uint32_t>(ccds_in_use.size());

    if (policy.pack_onto_one_ccd && plan.placed > 0) {
        if (plan.ccds_used == 1) {
            plan.notes.push_back(Format("every thread fits in CCD %u", home_ccd));
        } else {
            plan.notes.push_back(Format(
                "%u threads spill out of the home CCD %u across %u CCD(s) in use", ccds_spilled_to,
                home_ccd, plan.ccds_used));
        }
    }
    if (used_efficiency_core) {
        plan.notes.push_back("efficiency cores are in use because the performance cores ran out");
    }
    if (used_primary_only_fallback) {
        plan.notes.push_back(
            "the render threads fell back to an SMT sibling: no free primary performance thread was left");
    }
    if (!policy.use_smt_siblings) {
        plan.notes.push_back("SMT siblings are excluded by policy");
    }
    if (!topology.heterogeneous() && policy.prefer_performance_cores) {
        plan.notes.push_back("the host reports one core class, so the preference picks any core");
    }
    if (!plan.complete()) {
        plan.notes.push_back(Format(
            "%u of %u threads could not be placed: the topology ran out after %u thread(s)",
            plan.requested - plan.placed, plan.requested, plan.placed));
    }
    plan.notes.push_back(plan.Summary());
    return plan;
}

#if defined(_WIN32)

namespace {

template <typename Record>
Record* NextRecord(std::vector<uint8_t>& buffer, DWORD* offset) {
    if (*offset >= buffer.size()) return nullptr;
    auto* record = reinterpret_cast<Record*>(buffer.data() + *offset);
    if (record->Size == 0) return nullptr;
    *offset += record->Size;
    return record;
}

CpuTopology FlatTopology(uint32_t logical_processors) {
    std::vector<CoreDescriptor> cores;
    for (uint32_t i = 0; i < std::max<uint32_t>(1, logical_processors); ++i) {
        CoreDescriptor core;
        core.core_id = i;
        core.core_class = CoreClass::Unknown;
        core.smt_width = 1;
        cores.push_back(core);
    }
    return CpuTopology::FromCores(cores);
}

std::vector<uint8_t> QueryRelation(LOGICAL_PROCESSOR_RELATIONSHIP relation) {
    DWORD length = 0;
    if (!GetLogicalProcessorInformationEx(relation, nullptr, &length)) {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return {};
    }
    if (length == 0) return {};
    std::vector<uint8_t> buffer(length);
    if (!GetLogicalProcessorInformationEx(
            relation,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &length)) {
        return {};
    }
    buffer.resize(length);
    return buffer;
}

}  // namespace

CpuTopology QueryHostTopology() {
    const uint32_t reported = std::max<uint32_t>(1, std::thread::hardware_concurrency());

    std::vector<uint8_t> core_buffer = QueryRelation(RelationProcessorCore);
    if (core_buffer.empty()) return FlatTopology(reported);

    struct RawCore {
        CoreDescriptor descriptor;
        std::vector<std::pair<uint32_t, uint8_t>> threads;  // (group, bit)
    };
    std::vector<RawCore> cores;
    uint8_t highest_class = 0;
    DWORD offset = 0;
    while (auto* record = NextRecord<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(core_buffer, &offset)) {
        if (record->Relationship != RelationProcessorCore) continue;
        RawCore core;
        core.descriptor.core_id = static_cast<uint32_t>(cores.size());
        core.descriptor.efficiency_class = record->Processor.EfficiencyClass;
        highest_class = std::max<uint8_t>(highest_class, static_cast<uint8_t>(record->Processor.EfficiencyClass));
        for (WORD group = 0; group < record->Processor.GroupCount; ++group) {
            const GROUP_AFFINITY& group_mask = record->Processor.GroupMask[group];
            core.descriptor.group = group_mask.Group;
            for (uint8_t bit = 0; bit < 64; ++bit) {
                if ((static_cast<uint64_t>(group_mask.Mask) >> bit) & 1ull) {
                    core.threads.emplace_back(group_mask.Group, bit);
                }
            }
        }
        if (core.threads.empty()) continue;
        core.descriptor.smt_width = static_cast<uint32_t>(core.threads.size());
        cores.push_back(std::move(core));
    }
    if (cores.empty()) return FlatTopology(reported);

    // Two or more distinct efficiency classes mean the host mixes core kinds:
    // the highest class is the performance core, everything under it is not.
    uint8_t lowest_class = highest_class;
    for (const RawCore& core : cores) {
        lowest_class = std::min<uint8_t>(lowest_class, core.descriptor.efficiency_class);
    }
    for (RawCore& core : cores) {
        if (highest_class == lowest_class) {
            core.descriptor.core_class = CoreClass::Unknown;
        } else {
            core.descriptor.core_class = core.descriptor.efficiency_class == highest_class
                                             ? CoreClass::Performance
                                             : CoreClass::Efficiency;
        }
    }

    // The level-3 cache a core sits in is the CCD/CCX the host exposes: on a
    // Ryzen part each CCD has its own 32 MB L3, and no Windows API names the
    // CCD directly. Cores with no L3 record share CCD 0.
    std::vector<uint8_t> cache_buffer = QueryRelation(RelationCache);
    if (!cache_buffer.empty()) {
        struct L3Group {
            std::vector<std::pair<uint32_t, uint8_t>> threads;
        };
        std::vector<L3Group> groups;
        DWORD cache_offset = 0;
        while (auto* record =
                   NextRecord<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(cache_buffer, &cache_offset)) {
            if (record->Relationship != RelationCache) continue;
            if (record->Cache.Level != 3) continue;
            L3Group group;
            // A cache record carries one group affinity per processor group and
            // its GroupCount says how many; a record that reports none still
            // belongs to the first group.
            const WORD cache_groups = record->Cache.GroupCount == 0 ? 1 : record->Cache.GroupCount;
            for (WORD i = 0; i < cache_groups; ++i) {
                const GROUP_AFFINITY& cache_group = record->Cache.GroupMasks[i];
                for (uint8_t bit = 0; bit < 64; ++bit) {
                    if ((static_cast<uint64_t>(cache_group.Mask) >> bit) & 1ull) {
                        group.threads.emplace_back(cache_group.Group, bit);
                    }
                }
            }
            if (!group.threads.empty()) groups.push_back(std::move(group));
        }
        for (RawCore& core : cores) {
            const auto& first = core.threads.front();
            for (size_t group = 0; group < groups.size(); ++group) {
                const auto& threads = groups[group].threads;
                if (std::find(threads.begin(), threads.end(), first) != threads.end()) {
                    core.descriptor.ccd = static_cast<uint32_t>(group);
                    break;
                }
            }
        }
    }

    std::vector<CoreDescriptor> descriptors;
    descriptors.reserve(cores.size());
    for (const RawCore& core : cores) descriptors.push_back(core.descriptor);
    CpuTopology topology = CpuTopology::FromCores(descriptors);
    if (topology.empty()) return FlatTopology(reported);
    return topology;
}

bool ApplyThreadPlacement(const ThreadPlacement& placement, void* thread_handle) {
    if (!placement.placed) return false;
    const HANDLE handle = thread_handle != nullptr ? static_cast<HANDLE>(thread_handle) : GetCurrentThread();
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return false;
    GROUP_AFFINITY affinity{};
    affinity.Group = static_cast<WORD>(placement.group);
    affinity.Mask = 1ull << (placement.logical_processor & 63u);
    return SetThreadGroupAffinity(handle, &affinity, nullptr) != FALSE;
}

#else

CpuTopology QueryHostTopology() {
    // No portable affinity API and no portable core-class query: the topology is
    // a flat list of the logical processors the runtime reports.
    const uint32_t reported = std::max<uint32_t>(1, std::thread::hardware_concurrency());
    std::vector<CoreDescriptor> cores;
    for (uint32_t i = 0; i < reported; ++i) {
        CoreDescriptor core;
        core.core_id = i;
        core.core_class = CoreClass::Unknown;
        core.smt_width = 1;
        cores.push_back(core);
    }
    return CpuTopology::FromCores(cores);
}

bool ApplyThreadPlacement(const ThreadPlacement& placement, void* thread_handle) {
    (void)placement;
    (void)thread_handle;
    return false;
}

#endif

}  // namespace blackwall
