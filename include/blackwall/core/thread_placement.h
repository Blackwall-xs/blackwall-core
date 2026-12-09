// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// CPU thread placement for the runner's own threads.
//
// A console exposes eight identical Zen 2 cores in one CCX. A host PC does not:
// it mixes performance and efficiency cores, splits them across cache complexes
// (CCD/CCX on Ryzen, clusters elsewhere) and pairs the sibling threads of each
// core. Handing a render thread to an efficiency core, or splitting the render
// and its job workers across two CCDs so their shared state crosses Infinity
// Fabric, costs frame time that no shader-level work can win back.
//
// The planner is a pure function over a topology the caller supplies, so a unit
// test drives it with a synthetic 13900K-shaped or 7950X-shaped machine and
// asserts where every thread lands. `QueryHostTopology` fills the same structure
// from the host, and `ApplyThreadPlacement` asks the OS for the affinity.
//
// Nothing here claims a placed thread makes a title faster: the plan is written,
// reported in the diagnostic HUD and applied, and the placement is what the
// topology allows.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace blackwall {

// What the host says a core is. `Unknown` is the single-class case: every core
// the same, which is what a console is and what most older hosts report.
enum class CoreClass : uint8_t {
    Unknown = 0,
    Performance = 1,
    Efficiency = 2,
};

const char* CoreClassName(CoreClass core_class);

// One physical core, as the host describes it.
struct CoreDescriptor {
    uint32_t core_id = 0;                      // the host's core ordinal
    CoreClass core_class = CoreClass::Unknown;  // P or E core
    uint32_t ccd = 0;                           // last-level-cache group (CCD/CCX)
    uint32_t smt_width = 1;                     // threads per core
    uint32_t group = 0;                         // Windows processor group
    uint8_t efficiency_class = 0;               // the host's raw number, highest = P
};

// One schedulable thread slot.
struct LogicalProcessor {
    uint32_t index = 0;                        // global index, group * 64 + bit
    uint32_t group = 0;                        // Windows processor group
    uint8_t bit = 0;                           // bit within the group's affinity mask
    uint32_t core_id = 0;
    uint32_t smt_index = 0;                    // 0 is the core's primary thread
    CoreClass core_class = CoreClass::Unknown;
    uint32_t ccd = 0;
};

class CpuTopology {
public:
    CpuTopology() = default;

    // Expands each core into its `smt_width` logical processors, primary thread
    // first. The input order is preserved for cores with the same class.
    static CpuTopology FromCores(const std::vector<CoreDescriptor>& cores);

    const std::vector<LogicalProcessor>& processors() const noexcept { return processors_; }
    bool empty() const noexcept { return processors_.empty(); }

    uint32_t physical_core_count() const noexcept { return physical_cores_; }
    uint32_t performance_core_count() const noexcept { return performance_cores_; }
    uint32_t efficiency_core_count() const noexcept { return efficiency_cores_; }
    uint32_t ccd_count() const noexcept { return ccds_; }
    uint32_t max_smt_width() const noexcept { return max_smt_width_; }
    // True when the host reports more than one core class, i.e. the placement
    // can actually prefer a core rather than pick any.
    bool heterogeneous() const noexcept { return heterogeneous_; }

    std::string Describe() const;

private:
    std::vector<LogicalProcessor> processors_;
    uint32_t physical_cores_ = 0;
    uint32_t performance_cores_ = 0;
    uint32_t efficiency_cores_ = 0;
    uint32_t ccds_ = 0;
    uint32_t max_smt_width_ = 1;
    bool heterogeneous_ = false;
};

// What a placed thread is for. The order is the priority the planner assigns
// processors in: the render thread first, background last.
enum class ThreadRole : uint8_t {
    Render = 0,
    Rhi = 1,
    JobWorker = 2,
    AsyncIo = 3,
    Audio = 4,
    Background = 5,
    Count = 6,
};

const char* ThreadRoleName(ThreadRole role);

struct ThreadRequest {
    ThreadRole role = ThreadRole::Background;
    uint32_t count = 1;
};

struct PlacementPolicy {
    // Prefer performance cores over efficiency cores while any are free.
    bool prefer_performance_cores = true;
    // Use a core's second thread. With this off only primary threads are used,
    // which halves the capacity and keeps every thread on its own core.
    bool use_smt_siblings = true;
    // Keep the render and RHI threads off SMT siblings even when workers use them.
    bool keep_render_threads_on_primary_threads = true;
    // Keep every thread on as few CCDs as it fits, so shared state stays in one
    // last-level cache. Off spreads the threads over every CCD instead.
    bool pack_onto_one_ccd = true;
    // Limit how many CCDs the plan may use (0 = no limit).
    uint32_t max_ccds = 0;
};

struct ThreadPlacement {
    ThreadRole role = ThreadRole::Background;
    uint32_t slot = 0;                 // the n-th thread of this role
    uint32_t logical_processor = 0;    // the host's logical processor index
    uint32_t group = 0;
    uint32_t core_id = 0;
    uint32_t ccd = 0;
    uint32_t smt_index = 0;
    CoreClass core_class = CoreClass::Unknown;
    bool smt_sibling = false;          // the second (or later) thread of its core
    bool placed = false;               // false when the topology ran out
};

struct PlacementPlan {
    std::vector<ThreadPlacement> placements;  // one entry per requested thread, in request order
    std::vector<std::string> notes;           // what the plan did and why
    uint32_t requested = 0;
    uint32_t placed = 0;
    uint32_t on_performance_cores = 0;
    uint32_t on_smt_siblings = 0;
    uint32_t ccds_used = 0;

    bool complete() const noexcept { return requested == placed; }
    // One line a log or the diagnostic HUD can carry, e.g.
    // "thread placement: 12 placed of 12 (10 P-core, 2 SMT sibling), 1 CCD".
    std::string Summary() const;
};

// Assigns logical processors to the requested threads. Requests for the same
// role are filled in order; roles are assigned by priority (Render first), so a
// topology too small for everything loses background threads first.
PlacementPlan PlanThreadPlacement(
    const CpuTopology& topology,
    const std::vector<ThreadRequest>& requests,
    const PlacementPolicy& policy = PlacementPolicy{});

// Reads the host's cores. On Windows the core class comes from the efficiency
// class `GetLogicalProcessorInformationEx(RelationProcessorCore)` reports and
// the CCD group from the level-3 cache each core shares
// (`RelationCache`); elsewhere the topology is a flat single-CCD list.
CpuTopology QueryHostTopology();

// Asks the OS to run `thread` (nullptr = the calling thread) on the placed
// logical processor. Returns false when the placement is unplaced, was refused,
// or the platform has no affinity control.
bool ApplyThreadPlacement(const ThreadPlacement& placement, void* thread_handle = nullptr);

}  // namespace blackwall
