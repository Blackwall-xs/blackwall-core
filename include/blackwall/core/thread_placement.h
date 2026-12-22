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
// summarized as one line a log carries and applied, and the placement is what
// the topology allows.

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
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

// One thread slot of a core, as the host's own (group, bit) pair.
struct CoreThreadSlot {
    uint32_t group = 0;
    uint8_t bit = 0;
};

// One physical core, as the host describes it.
struct CoreDescriptor {
    uint32_t core_id = 0;                      // the host's core ordinal
    CoreClass core_class = CoreClass::Unknown;  // P or E core
    uint32_t ccd = 0;                           // last-level-cache group (CCD/CCX)
    uint32_t smt_width = 1;                     // threads per core
    uint32_t group = 0;                         // Windows processor group
    uint8_t efficiency_class = 0;               // the host's raw number, highest = P
    // The host's own slots for this core when it reported them. Empty means the
    // slots are derived from `smt_width`, packed from bit 0 in core order. A
    // query that reads a CPU set or a processor information table fills these,
    // so a placed thread asks for the processor the host actually named rather
    // than one this code counted to.
    std::vector<CoreThreadSlot> thread_slots;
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
    // first. The input order is preserved for cores with the same class. A core
    // that carries `thread_slots` uses exactly those host slots.
    static CpuTopology FromCores(const std::vector<CoreDescriptor>& cores);

    // Rebuilds the topology from an explicit processor list (a selection, or a
    // filtered view); the counters are recomputed from what is in the list.
    static CpuTopology FromProcessors(std::vector<LogicalProcessor> processors);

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

// The console CPU shape a title is told it runs on.
//
// The public hardware specification lists eight Zen 2 cores in one cache
// complex; one core is reserved for the system partition, so a title's game
// partition is given seven cores. With SMT on each core carries two hardware
// threads (fourteen logical processors, the default); with SMT off one (seven).
// Titles size their worker pools and affinity masks from these numbers, so the
// kernel32 topology hooks answer with this shape rather than the host's core
// count. The layout is single-group: logical processor 0..n-1, each core's
// threads next to each other.
inline constexpr uint32_t kConsoleHardwareCores = 8;
inline constexpr uint32_t kConsoleSystemReservedCores = 1;
inline constexpr uint32_t kConsoleCacheComplexes = 1;

struct GuestCpuTopology {
    uint32_t physical_cores = kConsoleHardwareCores - kConsoleSystemReservedCores;
    uint32_t threads_per_core = 2;
    uint32_t cache_complexes = kConsoleCacheComplexes;

    uint32_t logical_processor_count() const noexcept { return physical_cores * threads_per_core; }
    // The single-group affinity mask covering every guest logical processor.
    uint64_t active_mask() const noexcept;
    // The affinity mask of one guest core's logical processors.
    uint64_t core_mask(uint32_t core) const noexcept;
    std::string Describe() const;
};

// The BLACKWALL_GUEST_CPU_TOPOLOGY setting:
//   ""/"auto"/"console"/"default" -> the console shape, hooks on
//   "off"/"host"/"none"/"disable"  -> hooks off, the host's own calls answer
//   "smt-off"/"nosmt"               -> the console cores, one thread each
//   "<cores>c<threads>t"           -> explicit shape (for example "7c14t")
// Unreadable text answers the console shape with `valid` false rather than
// guessing.
struct GuestTopologySetting {
    GuestCpuTopology topology{};
    bool enabled = true;
    bool valid = true;
};

GuestTopologySetting ParseGuestCpuTopologySetting(std::string_view spec);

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

// The placement set a role belongs to. Render and system threads are kept on
// the reserved host cores first; workers stay on the guest-visible processors
// while those are free.
enum class ThreadRoleClass : uint8_t {
    Render = 0,
    Worker = 1,
    System = 2,
};

const char* ThreadRoleClassName(ThreadRoleClass role_class);
ThreadRoleClass ClassifyThreadRole(ThreadRole role);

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
    // Host logical processors reserved for the runner's own render and system
    // threads (see ReserveHostCores). The planner places the render and system
    // role classes here first and keeps workers off them while unreserved
    // processors are free. Empty = nothing reserved.
    std::vector<uint32_t> reserved_processors;
};

// Which host processors the runner may use, from the BLACKWALL_CORES setting.
// The setting exists because a person watching a stutter wants to say "use the
// eight P-cores" or "use processors 0-15" without a rebuild, and because an
// operator measuring a title wants the runner out of the way.
enum class CoreSelectionMode : uint8_t {
    Automatic = 0,  // every logical processor the host reports
    None = 1,       // no placement: the runner keeps the host's own scheduling
    Count = 2,      // the first N processors, P-core primary threads first
    Explicit = 3,   // exactly the processors whose indices are listed
};

struct CoreSelection {
    CoreSelectionMode mode = CoreSelectionMode::Automatic;
    uint32_t count = 0;                // Count mode: how many processors
    std::vector<uint32_t> processors;  // Explicit mode: global processor indices
    // False when the setting could not be read as written; the mode is then the
    // safe Automatic and the caller can say so.
    bool valid = true;

    bool enabled() const noexcept { return mode != CoreSelectionMode::None; }
    std::string Describe() const;
};

// Reads a BLACKWALL_CORES setting:
//   ""/"auto"/"default"          -> Automatic
//   "off"/"none"/"disable"/"0"   -> None
//   "8"                          -> Count, 8 processors
//   "0-7,16-23"                  -> Explicit, those processor indices
// Unreadable text answers Automatic with `valid` false rather than guessing.
CoreSelection ParseCoreSelection(std::string_view spec);

// The topology restricted to the selection. Automatic returns the topology as
// it is; None returns an empty topology, which no plan places onto.
CpuTopology ApplyCoreSelection(const CpuTopology& topology, const CoreSelection& selection);

// The host physical cores a guest may use and the host physical cores reserved
// for the runner's render and system threads. The reserved cores are the ones
// the planner ranks first (performance class, home cache complex, primary
// threads), whole physical cores only, clamped to the cores the topology has.
// With a reserve count of zero the guest gets the whole topology.
struct ReservedCoreSplit {
    CpuTopology guest;
    CpuTopology reserved;
};

ReservedCoreSplit ReserveHostCores(const CpuTopology& topology, uint32_t reserved_cores);

// Reads a BLACKWALL_RESERVED_CORES setting: how many host physical cores are
// reserved for the runner's render and system threads and excluded from every
// guest-visible mask. ""/"auto"/"off"/"none"/"0" -> 0; a decimal count -> that
// many. Unreadable text answers 0 with `valid` false.
uint32_t ParseReservedCoreCount(std::string_view spec, bool* valid = nullptr);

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
    // One line a log can carry, e.g.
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

// The host affinity a console affinity mask becomes.
//
// A title built for the console calls SetThreadAffinityMask with a console mask:
// eight cores, or sixteen hardware threads on a Series X. Contiguous host
// processors are the wrong answer on a mixed or multi-CCD host: bit 1 and bit 2
// can be the two threads of one core, or two cores on different CCDs, depending
// on what the firmware chose to number first. Each set guest core bit maps
// deterministically onto its own slot in a render-class plan over the
// guest-visible topology, so distinct single-core masks stay distinct host
// cores while the planner still prefers primary performance-core threads in one
// CCD while primaries are free and only then uses siblings.
struct AffinityRemap {
    uint32_t requested = 0;        // console threads the mask asked for
    uint32_t remapped = 0;         // host threads the plan could give
    uint32_t primary_threads = 0;  // remapped threads on a core's primary thread
    uint32_t smt_siblings = 0;     // remapped threads on a second (or later) thread
    uint32_t ccds_used = 0;
    uint32_t group = 0;            // the Windows processor group `mask` belongs to
    uint64_t mask = 0;             // the host affinity mask inside `group`
    std::vector<ThreadPlacement> placements;
    std::string note;              // what happened, in one line

    bool applied() const noexcept { return remapped > 0 && mask != 0; }
};

// Builds the host affinity for a console mask. A mask of zero asks for nothing.
AffinityRemap RemapConsoleAffinity(
    const CpuTopology& topology,
    uint64_t console_mask,
    const PlacementPolicy& policy = PlacementPolicy{});

// Sets a host group affinity mask on `thread_handle` (nullptr = the calling
// thread). False when the mask is empty, the handle is bad, or the platform has
// no affinity control.
bool ApplyAffinityMask(uint32_t group, uint64_t mask, void* thread_handle = nullptr);

// The process-wide placement state: the switch, the parsed BLACKWALL_CORES
// selection, the host topology (queried once) and the counters a log reads. The
// HLE affinity remap and the pipeline worker pool's own thread placement both ask
// this one object, so the answer cannot differ between them.
class ThreadPlacementService {
public:
    static ThreadPlacementService& Instance();

    // Arms or disarms placement and applies a core selection and reserved host
    // core count. Parsing an unreadable setting leaves placement on with the
    // automatic selection and is reported in Summary().
    void Configure(bool enabled, std::string_view core_selection,
                   std::string_view reserved_cores = {});

    bool enabled() const;
    CoreSelection selection() const;

    // The host topology restricted to the selection. Queried on first use and
    // kept: the host's cores do not change under a run.
    CpuTopology Topology() const;

    // The part of that topology a guest may be given: the reserved host cores
    // are excluded, so a remapped guest mask never names one.
    CpuTopology GuestTopology() const;

    // Plans the runner's own threads against the restricted topology. A
    // disabled service puts every requested thread on processor 0 as unplaced
    // output with a note saying placement is off, so a caller never mistakes
    // "off" for "no room".
    PlacementPlan Plan(const std::vector<ThreadRequest>& requests) const;

    // Remaps a console affinity mask; empty when placement is off.
    AffinityRemap Remap(uint64_t console_mask) const;

    void RecordRemap(bool applied) const noexcept;
    uint32_t remaps() const noexcept;
    uint32_t remap_failures() const noexcept;

    std::string Summary() const;

    // Test seam: replaces the cached topology so a synthetic host can be used.
    void SetTopologyForTest(CpuTopology topology) const;

private:
    ThreadPlacementService() = default;
    // The selection-restricted topology and its guest/reserved split. The
    // caller holds `mu_`.
    CpuTopology LoadTopologyLocked() const;
    void RefreshSplitLocked() const;
    // Issue #1014: mirrors the process-shared control block into the local
    // cache. The caller holds `mu_`.
    void SyncSharedStateLocked() const;

    mutable std::mutex mu_;
    mutable bool enabled_ = false;
    mutable CoreSelection selection_{};
    mutable uint32_t reserved_cores_ = 0;
    mutable bool reserved_valid_ = true;
    mutable CpuTopology topology_{};
    mutable CpuTopology guest_topology_{};
    mutable CpuTopology reserved_topology_{};
    mutable bool topology_loaded_ = false;
    mutable uint32_t remaps_ = 0;
    mutable uint32_t remap_failures_ = 0;
    mutable bool shared_state_synced_ = false;
    mutable uint32_t synced_config_generation_ = 0;
    mutable uint32_t synced_topology_generation_ = 0;
};

// Issue #1014: the process-shared placement control block, as a fresh view of
// the process-scoped mapping reads it. Test seam only.
struct ThreadPlacementSharedView {
    bool initialized = false;
    bool enabled = false;
    uint32_t selection_mode = 0;
    uint32_t selection_count = 0;
    uint32_t reserved_cores = 0;
    uint32_t remaps = 0;
    uint32_t remap_failures = 0;
};

bool ReadThreadPlacementSharedViewForTest(ThreadPlacementSharedView* out);

}  // namespace blackwall
