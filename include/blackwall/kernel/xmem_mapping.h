#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/kernel/xmem_existing_heaps.h"
#include "blackwall/kernel/xmem_sections.h"

// N4 - XMem memory mapping for the runner core.
//
// The console treats game memory as GPU memory: one virtual address space,
// 64 KiB physical page frames, 2 MiB clusters, and a page table that maps
// PFNs into that same address space. This module implements the mapping
// design from the E5 study: game VA == host VA (identity), a
// section-backed page store, and a D3D12 heap plan chosen from the
// adapter class.
//
// The virtual allocator never translates an address. A title that receives
// 0x0000010000000000 as game VA reads and writes 0x0000010000000000 on the
// host. On Windows the page store is a pagefile section mapped at that exact
// address with MapViewOfFile3. On Linux, where that API set is missing, the
// allocator keeps identity but reserves with MAP_FIXED_NOREPLACE, copies page
// contents between the store and private committed pages, and records the
// bytes copied.
//
// The copy fallback needs a fixed-address reservation: a relocated mapping
// would break identity. MAP_FIXED_NOREPLACE is a Linux-only flag, so where a
// POSIX host does not define it the reservation request is advisory only: the
// engine cannot keep the requested address, and it reports a failed reservation
// instead of returning a relocated one. Windows and Linux are the supported
// hosts.
//
// Frame ownership invariant, held on every path including the failing ones.
// A physical frame is in one of three states: bound to an address, free in the
// store, or retained after a platform unbind failed, which means allocated,
// owned by nobody and never reissued. Two properties hold everywhere:
//
//   1. a frame is never bound to an address and free in the store at the same
//      time;
//   2. a frame is never free in the store while a platform view of it is still
//      mapped at a live address.
//
// The third state is reachable, deliberately, on the rollback path of a failed
// multi-page bind and in a teardown: the frame is already allocated and no
// address can be told to drop its view, so handing the frame back would let an
// unrelated later bind take the same 64 KiB frame while a platform view of it
// is still mapped. A bounded leak is taken over that. A frame may be bound at
// several addresses at once through its alias count; that is a live view on
// purpose, and the frame returns to the store only when the last view drops.

namespace blackwall {

struct XMemDirtyWatchSavedPage;

inline constexpr uint64_t kXMemPageBytes = 64ull * 1024ull;
inline constexpr uint64_t kXMemClusterBytes = 2ull * 1024ull * 1024ull;
inline constexpr uint32_t kXMemClusterPages = static_cast<uint32_t>(kXMemClusterBytes / kXMemPageBytes);

enum class XMemPageSize : uint64_t {
    Page64KB = kXMemPageBytes,
    Page2MB = kXMemClusterBytes,
};

// A physical page frame number in 64 KiB units. Zero is the invalid PFN.
using XMemPfn = uint32_t;
inline constexpr XMemPfn kXMemInvalidPfn = 0;

enum class XMemPageOp : uint32_t {
    Reserve = 0,
    Commit,
    Decommit,
    Release,
    Map,
    Unmap,
    Scatter,
    Count,
};

const char* XMemPageOpName(XMemPageOp op) noexcept;

struct XMemPageOpStats {
    uint64_t count = 0;
    uint64_t total_ns = 0;
    uint64_t max_ns = 0;

    uint64_t AverageNs() const noexcept { return count == 0 ? 0 : total_ns / count; }
};

// ---------------------------------------------------------------------------
// ADR 0004 - the rung a range takes
// ---------------------------------------------------------------------------
//
// N4 first chose one heap plan per adapter class. ADR 0004 turns that around:
// the adapter class only decides whether rung 1 exists at all, and the rung is
// chosen per range from the range class and the predicate. These are the four
// rungs of that decision, in the order the ADR numbers them.
enum class XMemRung : uint32_t {
    CustomUmaHeap = 1,  // rung 1: custom UMA heap, the GPU reads the identity pages
    StagingCopy = 2,    // rung 2: default heap with a staging copy, bytes counted
    OpenedHeap = 3,     // rung 3: heap opened over the range, no copy
    Refused = 4,        // rung 4: no rung serves it, the range reads back as zeros
};

const char* XMemRungName(XMemRung rung) noexcept;

// ADR 0004: the GPU reads the pages the CPU wrote on rungs 1 and 3, and only
// the copy is what breaks it on 2 and 4. This replaces the one-value-per-adapter
// field `XMemHeapPlan::gpu_can_read_identity_pages` for a decided range.
bool XMemRungGpuReadsIdentityPages(XMemRung rung) noexcept;

// The range classes of the ADR 0004 table, in table order.
enum class XMemRangeClass : uint32_t {
    R1GpuReadOnce = 0,    // command buffers, constant data, vertex and index data
    R2CpuAndGpu = 1,      // frame data, world stream: the title reads after a GPU write
    R3Texture = 2,        // sampled textures
    R4RenderTarget = 3,   // anything with an RTV, a DSV or a UAV the GPU writes
    R5ProtectionChurn = 4,  // the title protects, decommits or frees the range
    R6Other = 5,          // nothing above, or a range the caller cannot classify
    Count = 6,
};

const char* XMemRangeClassName(XMemRangeClass range_class) noexcept;

enum class XMemRangeShape : uint32_t {
    Buffer = 0,
    Texture = 1,
};

// The facts ADR 0004's predicate and table read, one field per clause where a
// clause needs one. Every default is the conservative value, so a caller that
// leaves a field alone is never granted it by accident: an unclassified range
// is R6, an uncommitted range is not committable, and a range without the
// cross-adapter flag cannot be opened.
struct XMemRangeDescriptor {
    uint64_t base = 0;
    uint64_t size = 0;
    // The whole VirtualAlloc region the range lives in. P2 compares against it;
    // a caller that does not know it leaves both zero, which makes the range
    // "not its own allocation" unless it is exactly one whole region.
    uint64_t allocation_base = 0;
    uint64_t allocation_size = 0;
    XMemRangeClass range_class = XMemRangeClass::R6Other;
    XMemRangeShape shape = XMemRangeShape::Buffer;
    bool texture_row_major = false;   // P5, only a texture reads it
    bool committed = false;           // P3: VirtualQuery says MEM_COMMIT
    bool one_protection = false;      // P4: one PAGE_* value for every page
    uint64_t protection_changes_last_frame = 0;  // P4 and the R5 per-frame rule
    uint64_t protection_changes_total = 0;       // R5 budget
    uint64_t run_seconds = 0;                    // R5 budget denominator
    bool cross_adapter_flag = false;  // P6: D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER
    bool gpu_write_target = false;    // P7: an RTV, a DSV or a UAV is bound
    // P7 as accepted also refused a range the GPU writes. The amended clause
    // does not read this field: R2 is by definition a range the GPU writes, so
    // reading it here refused every R2 range before the R2 row could decide.
    // The field stays because a caller still describes its range with it.
    bool gpu_writes = false;          // P7 as accepted: the GPU writes the range at all
    // The run's section options, carried on the range so the router can arm
    // the dirty-page watch and report the backing for this allocation (issue
    // #847). Both are false unless the run set the switch, so a descriptor
    // that leaves them alone is the pagefile-backed, unwatched default.
    bool dirty_page_watch = false;     // BLACKWALL_XMEM_VEH_WATCH armed
    bool file_backed_sections = false; // BLACKWALL_XMEM_FILEBACKED or SECTION_DIR armed
};

// P8 as accepted: the probe did not cross 4 GiB, so neither does the predicate.
// Raising it needs the `--large` rows to run and a new ADR.
inline constexpr uint64_t kXMemExistingHeapCeilingBytes = 4ull * 1024ull * 1024ull * 1024ull;

// ADR 0004 fixes the protection-change budget at one change per range per
// second of runtime. The number is a starting point, not a measurement.
inline constexpr uint32_t kXMemProtectionChangeBudgetPerSecond = 1;

struct XMemMetricsSnapshot {
    XMemPageOpStats ops[static_cast<size_t>(XMemPageOp::Count)]{};
    uint64_t page_ops = 0;
    uint64_t page_op_total_ns = 0;
    uint64_t page_op_max_ns = 0;
    uint64_t bytes_copied_total = 0;
    uint64_t failed_copies_total = 0;
    uint64_t bytes_copied_frame = 0;
    uint64_t frames = 0;
    uint64_t mapped_pages = 0;
    uint64_t used_pfns = 0;
    // Frame aliases: frames currently bound at two or more addresses, the most
    // views one frame reached since Reset, and how many binds added a second or
    // later view of a frame that was already bound.
    uint64_t aliased_frames = 0;
    uint64_t max_frame_aliases = 0;
    uint64_t alias_bindings_total = 0;
    // Issue #937: one shared fallback backing page per frame, and one single
    // 2 MiB view per whole cluster where the host supports it. The plain
    // counters are live right now; the total counters count creations since
    // Reset.
    uint64_t shared_backing_pages = 0;
    uint64_t shared_backing_pages_total = 0;
    uint64_t views_2mb = 0;
    uint64_t views_2mb_total = 0;
    // ADR 0004's addition to the counters: what each range class took and what
    // it cost. Indexed by [static_cast<size_t>(rung) - 1][class].
    uint64_t ranges_by_rung[4][static_cast<size_t>(XMemRangeClass::Count)]{};
    uint64_t bytes_copied_by_class[static_cast<size_t>(XMemRangeClass::Count)]{};
    uint64_t refused_ranges = 0;           // rung 4 decisions, every apply
    uint64_t refused_distinct_ranges = 0;  // the ones that got a log line
};

// Thread-safe page operation metrics. A frame boundary rolls the per-frame
// copy counter; the total counters keep growing until Reset().
class XMemMetrics {
public:
    void Record(XMemPageOp op, uint64_t elapsed_ns);
    void RecordCopiedBytes(uint64_t bytes);
    // Records one page copy that was refused or threw (for example a teardown
    // copy the store would not take). Counted apart from the copied bytes.
    void RecordFailedCopy();
    // Records one bind of a view over a frame: alias_count is how many
    // addresses now bind the frame. Two or more marks the frame as aliased and
    // counts the bind as an alias of a frame that was already bound.
    void RecordFrameAlias(uint64_t alias_count);
    // Records one view dropped: aliases_remaining is how many addresses still
    // bind the frame. A frame that goes from two views to one stops being
    // aliased.
    void RecordFrameAliasReleased(uint64_t aliases_remaining);
    // Issue #937: one per-frame shared fallback backing page created or
    // released (the release is when the last alias unbinds).
    void RecordSharedBackingPageCreated();
    void RecordSharedBackingPageReleased();
    // Issue #937: one single 2 MiB cluster view created or dropped.
    void RecordTwoMiBViewCreated();
    void RecordTwoMiBViewReleased();
    // Records one range decision: which rung it took and, for rung 2, which
    // class paid for the copy. A refusal increments refused_ranges.
    void RecordRungServed(XMemRung rung, XMemRangeClass range_class);
    // Records that a refused range earned a line in the refusal log. The ADR
    // separates this from refused_ranges so a title that touches one range ten
    // thousand times shows one line and ten thousand refusals.
    void RecordDistinctRefusedRange();
    void RecordCopiedBytesForClass(XMemRangeClass range_class, uint64_t bytes);
    void BeginFrame();
    void EndFrame();
    XMemMetricsSnapshot Snapshot(uint64_t mapped_pages, uint64_t used_pfns) const;
    void Reset();

private:
    mutable std::mutex mutex_;
    XMemPageOpStats ops_[static_cast<size_t>(XMemPageOp::Count)]{};
    uint64_t bytes_copied_total_ = 0;
    uint64_t failed_copies_total_ = 0;
    uint64_t bytes_copied_frame_ = 0;
    uint64_t frames_ = 0;
    uint64_t aliased_frames_ = 0;
    uint64_t max_frame_aliases_ = 0;
    uint64_t alias_bindings_total_ = 0;
    uint64_t shared_backing_pages_ = 0;
    uint64_t shared_backing_pages_total_ = 0;
    uint64_t views_2mb_ = 0;
    uint64_t views_2mb_total_ = 0;
    uint64_t ranges_by_rung_[4][static_cast<size_t>(XMemRangeClass::Count)]{};
    uint64_t bytes_copied_by_class_[static_cast<size_t>(XMemRangeClass::Count)]{};
    uint64_t refused_ranges_ = 0;
    uint64_t refused_distinct_ranges_ = 0;
};

// Backing store for physical page frames. PFNs are 64 KiB frames grouped in
// 2 MiB clusters; backing for a cluster is created on first use, so a large
// logical title pool costs only the pages the title touches.
class XMemPhysicalPageStore {
public:
    explicit XMemPhysicalPageStore(uint64_t capacity_bytes = 13ull * 1024ull * 1024ull * 1024ull,
                                   XMemSectionOptions options = XMemSectionOptionsFromEnvironment());
    ~XMemPhysicalPageStore();

    XMemPhysicalPageStore(const XMemPhysicalPageStore&) = delete;
    XMemPhysicalPageStore& operator=(const XMemPhysicalPageStore&) = delete;

    // Allocates page_count individual 64 KiB frames. PFNs are not guaranteed
    // contiguous. A request of a full cluster (32 pages) is placed in one
    // 2 MiB cluster when a whole cluster is free, and falls back to individual
    // frames when none is.
    //
    // Every frame the store reports as free can be handed out: the call
    // succeeds if and only if page_count does not exceed FreePageCount().
    //
    // That fragmented fallback belongs to this 64 KiB call only. A 2 MiB page
    // committed by XMemVirtualAllocator goes through AllocateCluster, so it
    // needs one whole free 2 MiB cluster and has no fallback to fragmented
    // frames: see XMemVirtualAllocator::Commit.
    Status AllocatePages(size_t page_count, std::vector<XMemPfn>& out_pfns);

    // Allocates exactly one 2 MiB cluster (32 contiguous PFNs).
    Status AllocateCluster(std::vector<XMemPfn>& out_pfns);

    // Frees each PFN exactly once. A PFN that is out of range, not allocated
    // or repeated inside the same call is rejected and nothing is freed.
    Status FreePages(const std::vector<XMemPfn>& pfns);

    bool IsAllocated(XMemPfn pfn) const;
    bool IsClusterAligned(XMemPfn pfn) const;

    // Maps the 64 KiB frame of pfn at the exact identity address on the
    // exact-host-VA path. The store lock is held for the whole call so the
    // cluster backing store cannot be released under the mapping call.
    Status MapPageAtIdentity(XMemPfn pfn, void* address);

    // Issue #937: maps one whole 2 MiB cluster as a single 2 MiB view at the
    // exact identity address, replacing one 2 MiB placeholder. base_pfn must be
    // cluster aligned and every frame of the cluster allocated. Used only where
    // the host supports the 2 MiB view path; otherwise the 64 KiB placeholder
    // path maps the cluster page by page.
    Status MapClusterAtIdentity(XMemPfn base_pfn, void* address);

    // Issue #1065: maps the whole 2 MiB cluster without arming the dirty-page
    // watch. The demote rollback uses it after restoring the watches it saved,
    // so the cluster comes back with exactly the watch state it had.
    Status MapClusterAtIdentityWithoutWatch(XMemPfn base_pfn, void* address);

    Status CopyPageFromStore(XMemPfn pfn, void* dst, size_t bytes);
    Status CopyPageToStore(XMemPfn pfn, const void* src, size_t bytes);

    // Test hook: when set, a copy from a view into the store answers an error
    // instead of writing, so the refused teardown copy path can be exercised
    // on any host. The default is false and no production caller sets it.
    void SetRefuseCopiesToStoreForTest(bool refuse);

    // Issue #1065 test hook: refuses MapPageAtIdentity once `successful_maps`
    // calls have been allowed through, so a partial cluster demote and its
    // rollback can be exercised on any host. A value of SIZE_MAX (the default)
    // disables the hook.
    void SetRefuseMapPageAtIdentityAfterForTest(size_t successful_maps);

    // Drops whatever view stands at `address` and maps the page store's view
    // of `pfn` back into its placeholder. The section promotion's rollback
    // path calls this to return a page it had swapped away to the exact state
    // it found it in. F71.
    Status RemapPageAtIdentity(XMemPfn pfn, void* address);

    size_t CapacityPages() const noexcept { return capacity_pages_; }
    size_t UsedPageCount() const;
    size_t FreePageCount() const;
    size_t ClusterCount() const;

    // ------------------------------------------------------------------
    // Where the clusters live and which pages were written
    // ------------------------------------------------------------------

    // The options this store was made with (file-backed sections, the
    // directory they live in, the read-only dirty-page watch).
    const XMemSectionOptions& SectionOptions() const noexcept { return options_; }

    // "file-backed" or "pagefile-backed", whichever this store makes.
    const char* SectionBackingName() const noexcept;

    // The number of clusters whose section is alive and file-backed.
    size_t FileBackedSectionCount() const;

    // The section file behind a PFN's cluster, empty when the store is
    // pagefile-backed, the cluster has no section yet, or the PFN is invalid.
    std::string SectionPath(XMemPfn pfn) const;

    // The host pages of this store's views that the watch holds, and the
    // writes the handler has answered.
    size_t WatchedPageCount() const;
    uint64_t DirtyFaultCount() const;

    // The PFNs whose pages the title wrote through a view since the last call,
    // ascending and each at most once; the watch is re-armed, so the next call
    // reports only the writes after this one. Refused when the store was made
    // without the dirty-page watch.
    Status TakeDirtyPages(std::vector<XMemPfn>& out_pfns);

    // Stops watching `[address, address + bytes)`, for a view that is about to
    // go away. Safe to call for an address that was never watched.
    void ForgetDirtyWatch(void* address, size_t bytes) noexcept;

    // Issue #1065: suspends this store's watch over [address, address + bytes)
    // before a view is replaced, saving the watched host pages and their dirty
    // state so RestoreDirtyWatch can put them back exactly on rollback.
    void SuspendDirtyWatch(void* address, size_t bytes,
                           std::vector<XMemDirtyWatchSavedPage>& out_saved) noexcept;
    void RestoreDirtyWatch(const std::vector<XMemDirtyWatchSavedPage>& saved) noexcept;
    void RestoreDirtyWatchBits(const std::vector<XMemDirtyWatchSavedPage>& saved) noexcept;

    // Watches a view of the frame at `address` when the run asked for the
    // dirty-page watch. `MapPageAtIdentity` watches the view it maps; this is
    // the same call for a view the allocator mapped itself.
    Status WatchView(XMemPfn pfn, void* address);

private:
    struct Cluster {
        uint32_t used_mask = 0;  // bit i set: page i of the cluster is allocated
        void* section = nullptr;
        // The file behind the section when the run asked for file-backed
        // sections; empty for a pagefile-backed section.
        std::string section_path;
    };

    Status CopyToFromStore(bool to_store, XMemPfn pfn, void* buffer, size_t bytes);
    Status MapClusterAtIdentityInternal(XMemPfn base_pfn, void* address, bool watch);
    void* EnsureSectionLocked(size_t cluster);
    void ReleaseSectionLocked(size_t cluster);
    // Watches a view of one 64 KiB frame, when the run asked for it.
    void WatchViewLocked(XMemPfn pfn, void* address);

    mutable std::mutex mutex_;
    size_t capacity_pages_ = 0;
    size_t cluster_count_ = 0;
    size_t used_pages_ = 0;
    std::vector<Cluster> clusters_;
    XMemSectionOptions options_;
    bool refuse_copies_to_store_for_test_ = false;
    size_t map_page_refusals_after_for_test_ = static_cast<size_t>(-1);
    // The token this store's pages are watched under, unique per store.
    uint64_t watch_token_ = 0;
};

namespace detail {

// One frame's fate in a rollback or a teardown, with no platform call in it.
//
// owned: the allocator allocated the frame (Commit), rather than binding one the
// caller supplied (Map, MapScatter).
// bound: the frame was bound to an address, so an address may hold its contents.
// unbound: this view is gone and the platform was told to drop it.
// keep_allocated: the frame stays allocated even though this view let go of it,
// because another live view still binds the frame, or because a platform unbind
// failed and the frame is retained.
struct XMemFrameOutcome {
    XMemPfn pfn = kXMemInvalidPfn;
    bool owned = false;
    bool bound = false;
    bool unbound = false;
    bool keep_allocated = false;
};

// The frames a failed operation or a teardown hands back to the store, in input
// order, each at most once: a frame the allocator owns that no address can still
// hold, which is a frame that was never bound or whose last view was unbound. A
// frame whose unbind failed, or whose table entry is kept because another view
// still binds it or a platform unbind was refused, is left out on purpose,
// because a platform view of it may still be mapped at a live address and the
// store must not give it to a second address. A frame the allocator does not own
// is never freed here.
//
// "Each at most once" is enforced by this function and is not a property of the
// callers. The store rejects a whole batch that repeats a frame, atomically, so
// one duplicate would lose every frame in the batch, the never-bound ones
// included. The rule is decided over the whole list: a PFN is returned if and
// only if every occurrence of it may be freed, so one occurrence that says "keep
// allocated" keeps the PFN out of the batch for every occurrence of it.
//
// This is the whole decision, so every path that drops a binding builds its list
// through the same function and shares one implementation and one test: the
// rollback of a failed multi-page bind in Commit, Unmap, Decommit, Release and
// the destructor.
std::vector<XMemPfn> FramesToFree(const std::vector<XMemFrameOutcome>& outcomes);

}  // namespace detail

// XMem virtual allocator with identity mapping: the virtual address returned
// to the title is the host address. Ranges are reserved in page-sized
// placeholders on Windows so a physical page view can replace the
// placeholder at the same address.
class XMemVirtualAllocator {
public:
    XMemVirtualAllocator(XMemPhysicalPageStore& store, XMemMetrics& metrics);
    ~XMemVirtualAllocator();

    XMemVirtualAllocator(const XMemVirtualAllocator&) = delete;
    XMemVirtualAllocator& operator=(const XMemVirtualAllocator&) = delete;

    // Reserves a range. With a non-null hint the reservation is placed at
    // exactly that address or the call fails; the hint itself must already be
    // aligned to the range alignment (64 KiB, or 2 MiB for Page2MB), else the
    // call fails with InvalidArgument and *out_va stays null. The address is
    // never rounded, shifted or moved. Returns the game/host address.
    Status Reserve(void* hint, size_t size, XMemPageSize page_size, void** out_va);

    // Allocates PFNs for the range and maps them at the same address. The
    // frames belong to the allocator: they return to the page store when the
    // last view bound over them goes away through Unmap, Decommit or Release.
    //
    // With Page2MB every 2 MiB page needs one whole free 2 MiB cluster: there
    // is no fallback to fragmented 64 KiB frames, so the call fails with
    // OutOfMemory when the free frames exist but no whole cluster is free.
    // With Page64KB any free frame can be used.
    Status Commit(void* va, size_t size, XMemPageSize page_size);

    // Releases the pages of the range but keeps the reservation. The range
    // must lie inside the reservation that contains va, exactly like Commit.
    // Frames allocated by Commit return to the page store when their last view
    // is unbound; frames bound by Map stay allocated and remain the caller's to
    // free.
    Status Decommit(void* va, size_t size);

    // Releases the whole reservation that contains va and every page under
    // it. va is looked up by containment, so any address inside the
    // reservation selects it, not only its base. size is accepted for
    // symmetry with Decommit but does not select a sub-range: the reservation
    // is always released as a whole. Frames allocated by Commit return to the
    // page store when their last view is unbound; frames bound by Map stay the
    // caller's to free. A page whose unbind fails loses its binding but keeps
    // its frame allocated instead of returning it to the store, because a view
    // of that frame may still be mapped at the address: see the invariant at the
    // top of this file.
    Status Release(void* va, size_t size);

    // Maps a list of PFNs into a reserved range, one PFN per 64 KiB page.
    // The caller keeps ownership of the frames. A frame may be bound at more
    // than one address: each bind adds a view and increments the frame's alias
    // count, and the views share the frame's bytes on the exact path. The
    // frame returns to the page store, when the allocator owns it, only after
    // the last view is unbound.
    Status Map(void* va, const std::vector<XMemPfn>& pfns);

    // Maps one PFN per virtual page, each address 64 KiB aligned. The same
    // alias rules apply per PFN: one frame may be bound at several addresses,
    // including twice in the same call.
    Status MapScatter(const std::vector<std::pair<void*, XMemPfn>>& entries);

    // Unmaps pages. The range must lie inside the reservation that contains
    // va, exactly like Decommit: a range that leaves the reservation is
    // refused and changes nothing. On the exact path the page views are
    // preserved as placeholders so the address can be mapped again. Dropping
    // one view leaves the frame bound at any other address that still holds a
    // view of it; frames allocated by Commit return to the page store here when
    // the last view is dropped, and frames bound by Map stay with the caller.
    Status Unmap(void* va, size_t size);

    // True when the platform can place a section view at the exact requested
    // address. Both modes keep game VA == host VA; only the copy cost differs.
    static bool ExactHostVaSupported() noexcept;
    // Issue #937: true when the host can map one whole 2 MiB cluster as a
    // single 2 MiB view instead of 32 separate 64 KiB views or placeholders.
    static bool TwoMiBViewSupported() noexcept;
    static const char* MappingModeName() noexcept;

    // Issue #404: test hook that forces the identity-copy-fallback mapping
    // mode, so the non-exact release path can be exercised on a host whose
    // platform answers exact. The default is false and leaves the platform's
    // own answer untouched; no production caller sets it.
    static void SetForceCopyFallbackForTest(bool force) noexcept;
    // One bound page of a span, the shape the section promotion reads: the
    // identity address and the frame behind it. F71.
    struct XMemSpanPage {
        uintptr_t va = 0;
        XMemPfn pfn = kXMemInvalidPfn;
    };

    // Describes a contiguous run of bound exact-view pages starting at `base`.
    // Every 64 KiB page of the span must be bound, exact-view and hold a valid
    // frame; anything else is refused with the reason, and `out` is left empty.
    // This is the page list a section promotion is planned from.
    //
    // Issue #1013: a span committed at a 2 MiB page size is backed by whole
    // 2 MiB cluster views, and a promotion swaps each 64 KiB page's view with
    // its own placeholder. A cluster view the span touches is therefore
    // expanded into its 32 individual 64 KiB views before the span is
    // described, which is why the call is not const: it reshapes the cluster
    // view it expands, once, and keeps the span mapped exactly where it was.
    Status DescribeSpan(uintptr_t base, size_t bytes, std::vector<XMemSpanPage>& out);

    size_t MappedPageCount() const;
    bool IsMapped(void* va) const;

private:
    struct Region {
        uintptr_t base = 0;
        size_t size = 0;
        XMemPageSize page_size = XMemPageSize::Page64KB;
        bool exact = false;  // page-sized placeholders on the exact path
        // Issue #937: a Page2MB exact reservation is one 2 MiB placeholder per
        // cluster instead of 32 64 KiB placeholders.
        bool cluster_view = false;
    };

    struct Binding {
        XMemPfn pfn = kXMemInvalidPfn;
        bool exact_view = false;  // mapped at the address with MapViewOfFile3
        // Issue #937: this page is part of one 2 MiB cluster view at
        // cluster_base, not a 64 KiB view of its own.
        bool cluster_view = false;
        uintptr_t cluster_base = 0;
    };

    // One physical frame in the binding table, keyed by PFN: the alias count is
    // how many addresses currently bind a view of it. `owned` is a property of
    // the frame, not of a view, so a second view bound over a committed frame
    // keeps the frame returning to the store.
    struct FrameAliases {
        uint32_t alias_count = 0;  // live addresses bound to the frame
        bool owned = false;        // frame came from Commit and returns to the store
        bool retained = false;     // a platform unbind failed: never hand it back
    };

    // Issue #937: the one shared backing page of a frame on the copy fallback
    // path, keyed by PFN in shared_backings_. Every alias of the frame maps
    // this same page, seeded from the store once on creation, and the store
    // copy-back runs once when the last alias unbinds.
    struct SharedBacking {
        uint32_t view_count = 0;
        void* section = nullptr;  // Windows section handle
        int fd = -1;              // POSIX shared memory descriptor
    };

    // Issue #937: one whole 2 MiB cluster mapped by a single view at the
    // cluster base address. All 32 frames stay in pages_ as cluster_view pages.
    struct ClusterView {
        XMemPfn base_pfn = kXMemInvalidPfn;
    };

    Status AllocateForPageSize(size_t pages, XMemPageSize page_size, std::vector<XMemPfn>& out);
    Status BindPage(uintptr_t address, XMemPfn pfn, bool exact, bool owned);
    // Issue #937: binds a whole cluster as one 2 MiB view and records the 32
    // page bindings and frame aliases. Only the exact path with a cluster
    // placeholder calls it.
    Status BindClusterView(uintptr_t address, XMemPfn base_pfn, bool owned);
    // Drops one bound page of a 2 MiB cluster view by splitting the cluster
    // back into 64 KiB placeholder views for the other 31 pages, then removing
    // this page. Used when an Unmap or Decommit covers less than a whole
    // cluster. `skip_page` is the page that stays unmapped for the caller to
    // drop; kXMemClusterPages skips none, which expands every page of the
    // cluster onto its own 64 KiB view (DescribeSpan). A split the store
    // refuses part-way is rolled back to the whole cluster view.
    Status DemoteClusterView(uintptr_t cluster_base, uint32_t skip_page);
    // Drops a whole 2 MiB cluster view, filling outcomes for all 32 frames.
    // force_drop keeps going when the platform unmap fails, retaining the
    // frames for the release and teardown paths.
    Status UnbindWholeCluster(uintptr_t cluster_base,
                              std::vector<detail::XMemFrameOutcome>& outcomes,
                              bool force_drop);
    // Copy fallback: maps the frame's shared backing page at address, creating
    // the backing page and seeding it from the store on first use.
    Status BindFallbackPage(uintptr_t address, XMemPfn pfn);
    void CloseSharedBacking(SharedBacking& backing) noexcept;
    // Drops one view of a frame from the frame table after its platform view is
    // gone, and reports the drop to the metrics. Returns the views that still
    // bind the frame. A frame whose platform unbind failed keeps its record with
    // no views left, so the frame is never handed back to the store.
    size_t DropFrameAlias(XMemPfn pfn);
    // Marks the outcomes whose frame is still held after the whole batch ran,
    // because another live view binds it or because it is retained. Call it once
    // over the complete batch, never per view: two views of one frame dropped by
    // the same Unmap must not keep each other's frame alive.
    void MarkLingeringFrames(std::vector<detail::XMemFrameOutcome>& outcomes) const;
    // Unbinds a page, recording its frame's fate in *outcome when given. The
    // binding is only dropped when the call succeeds. The frame is never freed
    // here: the caller passes the outcome to detail::FramesToFree, which decides
    // whether it returns to the store, together with the frames of the same
    // operation that were never bound.
    Status UnbindPage(uintptr_t address, detail::XMemFrameOutcome* outcome = nullptr);
    // Drops a binding that could not be unbound, after one last best-effort
    // platform unmap. The frame is never handed back, not to the store and not
    // to a caller: a view of it may still be mapped at the address, so it stays
    // allocated and is never reissued.
    void ForgetBinding(uintptr_t address);
    // Drops one page's platform view without touching the binding records, and
    // reports whether the platform accepted it. The destructor uses it to learn
    // whether a frame may still be mapped before it returns that frame to the
    // store, and the frames and the reservations are torn down in that order so
    // the invariant holds for the whole teardown. Before the destructor drops a
    // fallback view it copies that page back to the store through
    // CopyPageToStore; an exact view is already backed by the store section and
    // is dropped without a copy.
    bool DropPageView(uintptr_t address, bool exact_view) noexcept;
    // Rolls one already-bound page of a failed multi-page bind back: unbinds it
    // and records its frame's fate in *outcome when given, or drops the binding
    // when the unbind fails. The binding is always dropped, so a failed call
    // never leaves the address reporting a mapped page. Nothing is freed here.
    Status RollbackBinding(uintptr_t address, detail::XMemFrameOutcome* outcome = nullptr);
    const Region* FindRegion(uintptr_t address) const;
    // Returns a free address aligned to alignment (the requested page size),
    // so a reservation can always be committed at that page size.
    uintptr_t ChooseFreeVa(size_t size, uint64_t alignment) const;

    XMemPhysicalPageStore& store_;
    XMemMetrics& metrics_;
    mutable std::mutex mutex_;
    std::map<uintptr_t, Region> regions_;
    std::map<uintptr_t, Binding> pages_;
    // Frame table keyed by PFN: the alias count of every frame with a view, or
    // with a retained view whose unbind failed.
    std::map<XMemPfn, FrameAliases> frames_;
    // Issue #937: fallback backing pages keyed by PFN and 2 MiB cluster views
    // keyed by their base address.
    std::map<XMemPfn, SharedBacking> shared_backings_;
    std::map<uintptr_t, ClusterView> cluster_views_;
    // Issue #937: cluster bases whose 2 MiB placeholder was split back into
    // 32 64 KiB placeholders by a partial unmap, so release walks the right
    // placeholder sizes for the region.
    std::set<uintptr_t> split_cluster_placeholders_;
    uintptr_t next_va_ = 0x0000010000000000ull;
};

// Host adapter information used to choose the D3D12 heap class. The memory
// sizes and the software flag come from DXGI on Windows; a test can supply
// synthetic values.
//
// `uma` is the D3D12_FEATURE_DATA_ARCHITECTURE.UMA capability, and that query
// is the only authoritative source for it: it needs a D3D12 device, so the
// DXGI-only QueryXMemAdapterMemoryInfo cannot observe it and leaves `uma`
// false. Callers that hold a device copy D3D12AdapterInfo::is_uma into this
// field. A missing `uma` never implies UMA.
struct XMemAdapterMemoryInfo {
    std::string description;
    uint64_t dedicated_video_memory = 0;
    uint64_t shared_system_memory = 0;
    bool software = false;
    bool uma = false;
    // P1 of ADR 0004: whether the device offers ID3D12Device13, which is what
    // OpenExistingHeapFromAddress1 needs for a subrange. A DXGI-only query
    // cannot see it, so it stays false until a caller that holds a device says
    // otherwise. A missing interface never implies it is there.
    bool has_device13 = false;
};

enum class XMemAdapterClass : uint32_t {
    Unknown = 0,
    Integrated,
    Discrete,
    Software,
};

enum class XMemHeapKind : uint32_t {
    Default = 0,   // D3D12_HEAP_TYPE_DEFAULT
    CustomUma = 1, // D3D12_HEAP_TYPE_CUSTOM, WRITE_BACK, L0
    Upload = 2,    // D3D12_HEAP_TYPE_UPLOAD for staging copies
};

// Heap selection for one adapter class. On an integrated (UMA) adapter the
// identity pages are already visible to the GPU, so no copy is needed. On a
// discrete adapter the game pages live in system memory and a staging copy
// into a default heap must be recorded. Software adapters take the staged
// path with default heaps. An adapter whose class cannot be determined takes
// the same conservative staged path, so every field describes the heap that
// ValidateXMemHeapPlan actually creates for that kind.
struct XMemHeapPlan {
    XMemAdapterClass adapter_class = XMemAdapterClass::Unknown;
    XMemHeapKind kind = XMemHeapKind::Default;
    bool needs_staging_copy = true;
    bool gpu_can_read_identity_pages = false;
    uint64_t cluster_bytes = kXMemClusterBytes;
    const char* name = "default-staged";
};

XMemAdapterClass ClassifyXMemAdapter(const XMemAdapterMemoryInfo& info) noexcept;
XMemHeapPlan SelectXMemHeapPlan(const XMemAdapterMemoryInfo& info) noexcept;
XMemAdapterMemoryInfo QueryXMemAdapterMemoryInfo();
const char* XMemAdapterClassName(XMemAdapterClass adapter_class) noexcept;

// ---------------------------------------------------------------------------
// ADR 0004 - the per-range policy
// ---------------------------------------------------------------------------

// The two numbers and the one promotion the ADR leaves open to a caller. The
// defaults are the accepted values; changing one without the measurement the
// ADR names is a promotion on no evidence.
struct XMemRungPolicyOptions {
    uint32_t protection_change_budget_per_second = kXMemProtectionChangeBudgetPerSecond;
    uint64_t existing_heap_ceiling_bytes = kXMemExistingHeapCeilingBytes;
    // The ADR keeps R3 on rung 2 for every texture, row-major or not, until
    // M1's `r3-rowmajor-sample` arm shows that sampling a ROW_MAJOR texture
    // through an opened heap does not cost more. Flipping this is that arm's
    // result, nothing else.
    bool promote_row_major_texture_to_opened_heap = false;
};

// P1 to P8 of ADR 0004, checked in order. Returns true when all eight hold;
// otherwise false with out_failed_clause set to the clause that failed, by the
// name the ADR uses (`"P6-cross-adapter-flag"`), which is what reaches the
// rung 4 log line. The caller's ceiling and the caller's budget are the
// accepted ones; SelectXMemRung is where an option overrides them.
bool CanOpenExistingHeap(const XMemRangeDescriptor& range,
                         const XMemAdapterMemoryInfo& adapter,
                         std::string& out_failed_clause) noexcept;
bool CanOpenExistingHeap(const XMemRangeDescriptor& range,
                         const XMemAdapterMemoryInfo& adapter,
                         const XMemRungPolicyOptions& options,
                         std::string& out_failed_clause) noexcept;

// The ADR 0004 decision for one range.
//
// The adapter class is a filter and nothing more: rung 1 is available on an
// integrated adapter and not at all on any other. On an integrated adapter the
// table's rung 3 is served by rung 1 instead, because the identity pages are
// already GPU-visible there and the custom UMA heap costs nothing to open; the
// two rungs keep the same conditions, so the substitution changes the cost and
// not the contract. Every other row keeps the rung the table gives it, and only
// R6, whose row has no fallback, is refused instead of copied.
//
// R2 is the row the ADR amendment moved: the copy-free rung when the predicate
// holds, and the staging copy on every host where it does not. It is never
// refused for want of the opened heap.
//
// out_reason always says why, in a form a log line can carry: the clause that
// failed for a refusal, and the rule that chose the rung otherwise.
XMemRung SelectXMemRung(const XMemRangeDescriptor& range,
                        const XMemAdapterMemoryInfo& adapter,
                        std::string& out_reason) noexcept;
XMemRung SelectXMemRung(const XMemRangeDescriptor& range,
                        const XMemAdapterMemoryInfo& adapter,
                        const XMemRungPolicyOptions& options,
                        std::string& out_reason) noexcept;

// One decided range, with the cost the rung owes.
struct XMemRangeServed {
    uint64_t base = 0;
    uint64_t size = 0;
    XMemRangeClass range_class = XMemRangeClass::R6Other;
    XMemRung rung = XMemRung::Refused;
    bool gpu_can_read_identity_pages = false;
    // Bytes the rung copies for this range: twice the range on rung 2, where
    // the adapter plan really stages, and zero on every other rung. Rung 4
    // copies nothing because it serves nothing.
    uint64_t bytes_copied = 0;
    std::string reason;
};

// Where a refusal line goes. The runner passes something that writes to its log;
// a test passes something that collects. An unset sink records the decision and
// writes nowhere, so a library user never gets output they did not ask for.
using XMemLogSink = std::function<void(const std::string&)>;

// Applies ADR 0004 range by range and keeps the counters the ADR asks for.
//
// This class makes the decision and records what it cost; it makes no platform
// call. Creating the heap a rung names, or recording the copy rung 2 owes, is
// the caller's work, and it is the caller that turns a rung 2 decision into the
// bytes counted here.
//
// A refused range is logged once per distinct (base, size, class) and once per
// class, never once per use, and the log is bounded: past
// `kMaxRefusalLogLines` distinct refusals the class writes one summary line and
// counts the rest, because a log that hides its own length is not a log anyone
// reads.
class XMemRangePolicy {
public:
    static constexpr size_t kMaxRefusalLogLines = 64;

    explicit XMemRangePolicy(XMemMetrics& metrics,
                             const XMemAdapterMemoryInfo& adapter = {},
                             XMemRungPolicyOptions options = {});

    // Rebinds the adapter (and its heap plan) after construction. The counters
    // in the metrics block are not cleared: they belong to the run.
    void Configure(const XMemAdapterMemoryInfo& adapter,
                   XMemRungPolicyOptions options = {});

    void SetLogSink(XMemLogSink sink);

    XMemRangeServed Apply(const XMemRangeDescriptor& range);

    const XMemAdapterMemoryInfo& Adapter() const noexcept { return adapter_; }
    const XMemHeapPlan& HeapPlan() const noexcept { return plan_; }
    const XMemRungPolicyOptions& Options() const noexcept { return options_; }
    const std::vector<std::string>& RefusalLog() const noexcept { return refusal_log_; }
    // Distinct refusals that were counted but had no line of their own.
    size_t SuppressedRefusalLines() const noexcept { return suppressed_refusals_; }

private:
    struct RefusalKey {
        uint64_t base = 0;
        uint64_t size = 0;
        uint32_t range_class = 0;

        bool operator<(const RefusalKey& other) const noexcept {
            if (base != other.base) return base < other.base;
            if (size != other.size) return size < other.size;
            return range_class < other.range_class;
        }
    };

    void Log(std::string line) const;

    XMemMetrics& metrics_;
    XMemAdapterMemoryInfo adapter_{};
    XMemHeapPlan plan_{};
    XMemRungPolicyOptions options_{};
    XMemLogSink log_sink_;
    std::set<RefusalKey> refused_keys_;
    std::vector<std::string> refusal_log_;
    size_t suppressed_refusals_ = 0;
    bool wrote_summary_ = false;
};

// ---------------------------------------------------------------------------
// Issue #638 - routing guest XMem allocations through the range policy
// ---------------------------------------------------------------------------
//
// The per-range policy above decides and counts, but no guest allocation was
// routed through it: the `xgameruntime` shim page table still answers every
// guest `XMem` call. This router is the wiring between the two. When the
// mapping engine is armed (issue #847) the caller enables the router so every
// guest allocation's range descriptor reaches `XMemRangePolicy::Apply` for
// rungs 1 and 2 as well as the existing heap rung; a rung 3 decision asks the
// existing-heaps probe (the `BLACKWALL_XMEM_OPEN_HEAP` switch, off by default)
// to open a heap over the range. When the probe accepts, the range is recorded
// as placed on that heap; every other answer, and every other rung, falls
// through to the current shim path unchanged. With the router disabled it
// observes nothing and calls neither the policy nor the probe, so a run behaves
// exactly as it did before this wiring existed.
//
// The router makes no platform call: the probe is injected, which is what lets
// a device-free test drive it with a synthetic adapter memory description and
// a synthetic heap probe.

// The shared runtime switch parser. On when the value is non-empty and not
// exactly "0", which is the rule the `d3d12_xs` open-heap switch already used.
bool XMemSwitchIsOn(const char* value) noexcept;

// The opt-in open-heap switch parser, the shared rule under its old name.
bool XMemOpenHeapSwitchIsOn(const char* value) noexcept;

// A descriptor for one whole guest allocation: its own allocation, committed,
// one protection, a buffer, with the cross-adapter flag the switch states for
// the run's placed resources. The section options stamp the dirty-page watch
// and file-backed flags; the default empty options leave both off. A caller
// that needs a different class, shape or size changes the returned descriptor
// before routing it.
inline XMemRangeDescriptor MakeXMemGuestAllocationDescriptor(
    uint64_t base, uint64_t size,
    XMemRangeClass range_class = XMemRangeClass::R2CpuAndGpu,
    const XMemSectionOptions& options = {}) noexcept {
    XMemRangeDescriptor range{};
    range.base = base;
    range.size = size;
    range.allocation_base = base;
    range.allocation_size = size;
    range.range_class = range_class;
    range.shape = XMemRangeShape::Buffer;
    range.committed = true;
    range.one_protection = true;
    range.cross_adapter_flag = true;
    range.dirty_page_watch = options.dirty_page_tracking;
    range.file_backed_sections = options.file_backed_sections;
    return range;
}

// The heap a probe opened over one range. `heap` is the probe's own opaque
// handle, null when it accepted with none; the router never dereferences it.
struct XMemGuestHeapPlacement {
    uint64_t base = 0;
    uint64_t size = 0;
    void* heap = nullptr;
};

enum class XMemGuestRouteAction : uint32_t {
    Unchanged = 0,     // switch off: nothing observed, the shim path serves it
    OpenedHeap = 1,    // rung 3 accepted by the probe: recorded on the opened heap
    CustomUmaHeap = 2, // rung 1: counted, the shim path serves it unchanged
    StagingCopy = 3,   // rung 2: counted, the shim path serves it unchanged
    Refused = 4,       // rung 4: counted and logged, the shim path serves it unchanged
    FellThrough = 5,   // rung 3 refused by the probe: counted, the shim path serves it
};

const char* XMemGuestRouteActionName(XMemGuestRouteAction action) noexcept;

struct XMemGuestAllocationRoute {
    bool observed = false;
    XMemGuestRouteAction action = XMemGuestRouteAction::Unchanged;
    XMemRangeServed served{};
    XMemProbeOutcome probe_outcome = XMemProbeOutcome::Skipped;
    XMemGuestHeapPlacement placement{};
    std::string reason;
};

// The existing-heaps probe for one range. Answers Ok and fills the placement
// when a heap was opened over the range; Refused, Unsupported, Skipped or
// Failed leave the range on the current shim path. The host installs the live
// D3D12 probe; a test installs a synthetic one.
using XMemGuestHeapOpenFn = std::function<XMemProbeOutcome(const XMemRangeDescriptor& range,
                                                           XMemGuestHeapPlacement& out_placement)>;

// The live existing-heaps opener for the registered process device. The
// support probe runs once per device at the first rung 3 decision and is
// cached by the existing-heaps probe; a missing device, unsupported feature,
// invalid range or platform refusal answers a non-Ok outcome, leaving the
// range on the current shim path.
XMemGuestHeapOpenFn MakeXMemLiveHeapOpener();

class XMemGuestAllocationRouter {
public:
    explicit XMemGuestAllocationRouter(XMemRangePolicy& policy);

    void SetEnabled(bool enabled) noexcept;
    bool IsEnabled() const noexcept;
    void SetHeapOpener(XMemGuestHeapOpenFn opener);
    bool HasHeapOpener() const noexcept;

    // Routes one guest allocation. With the switch off this returns an
    // unobserved, unchanged route and touches nothing. With it on the
    // descriptor is completed as its own whole allocation when the caller left
    // both allocation fields zero, fed to the policy, and a rung 3 decision is
    // offered to the probe. The policy counters always record the rung; the
    // probe's answer decides whether the range is recorded on an opened heap or
    // falls through. Every observed call records the rung, the placement and
    // the action: the placement is the probe's opened heap on an accepted rung
    // 3 and the range's own base and size where the page table serves it. A
    // descriptor that carries the watch option registers its range with the
    // process dirty-page watch (issue #847).
    XMemGuestAllocationRoute Route(XMemRangeDescriptor range);

    // The ranges registered with the dirty-page watch by armed routes.
    size_t WatchedRangeCount() const;
    bool IsRangeWatched(uint64_t base, uint64_t size) const;

    // Issue #942: the guest XMem shim reports what it applied to a routed
    // allocation's mapped section views and guest physical-page section.
    // Protected ranges and their bytes are counted only when the watch took;
    // a refused protection increments the failure count and leaves the view
    // writable. A file-backed section that was refused and replaced by the
    // pagefile increments the fallback count.
    void RecordProtectedRange(uint64_t bytes);
    void RecordProtectionFailure();
    void RecordFileBackedSection(bool fell_back_to_pagefile);

    struct Stats {
        uint64_t observed = 0;
        uint64_t opened_heap = 0;
        uint64_t custom_uma_heap = 0;
        uint64_t staging_copy = 0;
        uint64_t refused = 0;
        uint64_t fell_through = 0;
        uint64_t opened_heap_bytes = 0;
        uint64_t probe_ok = 0;
        uint64_t probe_refused = 0;
        uint64_t probe_unsupported = 0;
        uint64_t probe_skipped = 0;
        uint64_t probe_failed = 0;
        // Issue #847: the option switches an observed allocation carried and
        // the ranges an armed allocation registered with the dirty watch.
        uint64_t armed_dirty_page_watch = 0;
        uint64_t armed_file_backed = 0;
        uint64_t watched_ranges = 0;
        uint64_t watched_range_bytes = 0;
        // Issue #942: mapped section view protections and guest section
        // backing, counted by the shim on the guest allocation route.
        uint64_t protected_ranges = 0;
        uint64_t watched_bytes = 0;
        uint64_t protection_failures = 0;
        uint64_t file_backed_sections = 0;
        uint64_t file_backed_fallbacks = 0;
    };
    Stats GetStats() const;

private:
    XMemRangePolicy& policy_;
    bool enabled_ = false;
    XMemGuestHeapOpenFn opener_;
    mutable std::mutex mutex_;
    Stats stats_{};
    std::vector<std::pair<uint64_t, uint64_t>> watched_ranges_;
};

// Owns one page store, one allocator, one metrics block and the heap plan.
// The runner constructs one per process and uses it for the guest memory
// contract; tests construct their own.
class XMemRuntime {
public:
    explicit XMemRuntime(uint64_t store_capacity_bytes = 13ull * 1024ull * 1024ull * 1024ull);

    Status Initialize(const XMemAdapterMemoryInfo& adapter);
    bool IsInitialized() const noexcept { return initialized_; }

    XMemPhysicalPageStore& Store() noexcept { return store_; }
    XMemVirtualAllocator& Allocator() noexcept { return allocator_; }
    XMemMetrics& Metrics() noexcept { return metrics_; }
    const XMemAdapterMemoryInfo& Adapter() const noexcept { return adapter_; }
    const XMemHeapPlan& HeapPlan() const noexcept { return heap_plan_; }
    XMemRangePolicy& Policy() noexcept { return policy_; }
    const XMemRangePolicy& Policy() const noexcept { return policy_; }
    XMemGuestAllocationRouter& GuestAllocations() noexcept { return guest_router_; }
    const XMemGuestAllocationRouter& GuestAllocations() const noexcept { return guest_router_; }

    // Exercises reserve, commit, identity read/write, scatter map, unmap and
    // metrics in the current process. Returns a one-line summary for the
    // runner log. Never touches game data.
    Status RunSelfTest(std::string& out_summary);

    // F71: drops whatever view stands at `address` and maps the page store's
    // view of `pfn` back into its placeholder. The section promotion's
    // rollback calls this through the host it is given.
    Status RemapIdentityPage(XMemPfn pfn, void* address);

private:
    XMemPhysicalPageStore store_;
    XMemMetrics metrics_;
    XMemVirtualAllocator allocator_;
    XMemRangePolicy policy_;
    XMemGuestAllocationRouter guest_router_;
    XMemAdapterMemoryInfo adapter_{};
    XMemHeapPlan heap_plan_{};
    bool initialized_ = false;
};

// ---------------------------------------------------------------------------
// The process-wide physical-page registry (stage F30)
// ---------------------------------------------------------------------------
//
// The page table is one table, and more than one module talks about it:
// `xgameruntime.dll` hands a title its 64 KiB physical pages, `d3d12_xs.dll`
// makes the host heaps those pages back resources in, and a run wants both
// counted in one place. The registry is that place. It records the base and
// size of a range, what kind of range it is, and whether the GPU reads it,
// and it is the only state the two shims share.
//
// The registry is portable on purpose: it is a mutex and an ordered map, so
// the Linux `test_xmem_mapping_host` target compiles and passes it with no
// host API behind it.

inline constexpr uint32_t kXMemPageRegistryKindHostPages = 0;  // 64 KiB physical pages
inline constexpr uint32_t kXMemPageRegistryKindGpuHeap = 1;    // a host D3D12 heap

struct XMemRegisteredRange {
    uint64_t base = 0;
    uint64_t size = 0;
    uint64_t pages = 0;  // 64 KiB frames the range covers, rounded up
    uint32_t kind = kXMemPageRegistryKindHostPages;
    bool gpu_visible = false;
    // F47: the physical frame behind each of the range's pages, when the
    // registrant knows them. Empty is a range registered by address alone, which
    // is what the heaps are; a title's physical pages are registered with their
    // frames, and those are what the alias pool packs by.
    uint64_t frame_bytes = kXMemPageBytes;
    std::vector<XMemPfn> frames;
};

struct XMemPageRegistrySnapshot {
    size_t ranges = 0;
    size_t host_ranges = 0;
    size_t heap_ranges = 0;
    uint64_t bytes = 0;
    uint64_t pages = 0;
    uint64_t gpu_ranges = 0;
    uint64_t gpu_bytes = 0;
};

class XMemPageRegistry {
public:
    // Issue #404: the registry is sharded 32 ways. A range is placed in every
    // shard whose 1 GiB bucket it touches, so a lookup at an address takes only
    // that address's shard lock while still seeing the range that covers it.
    static constexpr uint32_t kShardCount = 32;
    static constexpr uint32_t kShardShift = 30;

    XMemPageRegistry();

    static uint32_t ShardIndexFor(uint64_t address) noexcept {
        return static_cast<uint32_t>((address >> kShardShift) & (kShardCount - 1));
    }

    // Registers `size` bytes at `base`. A base registered again replaces the
    // record it had, so a heap that is made and dropped and made again at the
    // same host address is one entry and not two.
    Status Register(uint64_t base, uint64_t size, uint32_t kind, bool gpu_visible);

    // Registers the same range together with the physical frame behind each of
    // its pages, one frame per `frame_bytes`. This is the page table the alias
    // pool reads: two virtual pages alias when the frames behind them are the
    // same frame. A frame list that does not describe exactly the pages the
    // range covers is refused, so a partly known range is not packed at all.
    Status RegisterPages(uint64_t base,
                         uint64_t size,
                         const std::vector<XMemPfn>& frames,
                         uint64_t frame_bytes,
                         uint32_t kind,
                         bool gpu_visible);

    Status Unregister(uint64_t base);
    void Clear();

    // The physical frame behind the page that holds `va`, or
    // `kXMemInvalidPfn` when the registry holds no frame for it.
    XMemPfn PageFrame(uint64_t va) const;

    size_t Count() const;
    XMemPageRegistrySnapshot Snapshot() const;

private:
    struct Shard {
        mutable std::mutex mutex;
        std::map<uint64_t, std::shared_ptr<const XMemRegisteredRange>> ranges;
    };
    std::array<Shard, kShardCount> shards_;
};

// ---------------------------------------------------------------------------
// The physical-page alias pool (stage F47)
// ---------------------------------------------------------------------------
//
// The console lets two placements in one heap share bytes: a transient
// resource is placed at an offset another has finished with, and the second one
// costs no memory. The rule that decides whether that is legal is the page
// table's, not the heap's: the two placements may overlap only where their
// virtual pages resolve to the same physical frames. Sharing any other byte
// would hand one resource the other's memory.
//
// `PlanAliasPoolPacking` walks the resources the caller wants placed, reads the
// frame behind every page from the registry, and first-fits each resource into a
// heap at an aligned offset where every page it covers is either free in that
// heap or backed by the very frame the resource's page names. The plan says
// which heap and offset each resource takes and how many of its bytes it shares,
// so the host heap the caller makes is one heap and not one per resource.

// One resource the pool has to place.
struct XMemAliasPoolResource {
    uint64_t id = 0;         // the caller's handle, echoed back in the plan
    uint64_t base = 0;       // the guest virtual address of its first byte
    uint64_t size = 0;
    uint64_t alignment = kXMemPageBytes;  // the heap placement alignment
};

struct XMemAliasPoolOptions {
    // The bytes one shared host heap holds.
    uint64_t heap_bytes = 16ull * 1024ull * 1024ull;
    // The page the frame table is read in. It has to be the frame size the
    // ranges were registered with.
    uint64_t page_bytes = kXMemPageBytes;
    // The most heaps the plan may open; zero is as many as packing needs.
    uint32_t max_heaps = 0;
};

// Where one resource ended up, and what its placement saved.
struct XMemAliasPoolPlacement {
    uint64_t id = 0;
    uint32_t heap = 0;
    uint64_t heap_offset = 0;
    uint64_t size = 0;
    // The bytes this placement shares with the placements already in its heap.
    uint64_t aliased_bytes = 0;
};

struct XMemAliasPoolPlan {
    uint32_t heaps = 0;
    std::vector<XMemAliasPoolPlacement> placements;
    // The resource bytes placed, the bytes of those shared with an earlier
    // placement, and the bytes of the heaps the plan occupies.
    uint64_t bytes_placed = 0;
    uint64_t bytes_aliased = 0;
    uint64_t heap_bytes_used = 0;
    // Resources that fit in no heap the plan may open, which are left out of
    // `placements` rather than placed where their pages do not alias.
    uint32_t refused = 0;
};

// Packs `resources` into shared heaps, first fit, in the order given.
//
//  - a resource of no bytes, a zero heap or a zero page is refused and counted;
//  - an alignment that is not a power of two is refused and counted;
//  - a resource whose own pages the registry does not fully back is placed in a
//    heap of its own: it cannot be shown to alias anything, so it shares nothing;
//  - a page may be shared only when the frame the resource names and the frame
//    the heap already holds are the same nonzero frame;
//  - a heap offset is aligned to the resource's alignment, and a resource that
//    runs past the heap's end is tried in the next heap;
//  - past `max_heaps` heaps the resources that remain are refused, and no heap
//    is opened beyond the bound.
//
// The function makes no host call. Creating the heaps the plan names, and placing
// the resources at the offsets it gives, is the caller's work.
Status PlanAliasPoolPacking(const XMemPageRegistry& registry,
                            const std::vector<XMemAliasPoolResource>& resources,
                            const XMemAliasPoolOptions& options,
                            XMemAliasPoolPlan& out);

// The registry the two shims and the runner share. One instance per process.
XMemPageRegistry& SharedXMemPageRegistry();

// Issue #1014: attaches a fresh view of the process-scoped registry control
// block, the way a second module of the same process does, and reports whether
// the range is visible there. Test seam only.
bool SharedXMemPageRegistryHasRangeFromFreshViewForTest(uint64_t base, uint64_t size);

// ---------------------------------------------------------------------------
// The 40-bit GPU virtual address to copy page directory (stage F38)
// ---------------------------------------------------------------------------
//
// The console's GPU virtual address space is 40 bits wide, and a command buffer
// carries those addresses raw: an indirect argument, a dispatch's thread-group
// count, a shader's UAV, a DMA copy's source and destination. None of those name
// a resource - they name an address - so the runner cannot answer them from the
// resource it made. It has to answer them from the CPU's copy of the memory that
// address falls in, which means a lookup from the address to the page of that
// copy.
//
// `ShadowBuffers` already does that lookup by scanning the shadows it holds, and
// for one submission's handful of buffers that is the right shape. It stops
// being the right shape when a title hands out thousands of addresses: a scan is
// linear in the shadows a title holds and the list is walked once per access.
// The directory below is the other shape: the address's page index selects a leaf
// directly, so an access costs one hash probe rather than a scan.
//
// The directory is portable on purpose: it is a map plus arithmetic, so the Linux
// `test_xmem_mapping_host` target compiles and passes it with no host API behind
// it.

// The width of the console's GPU virtual address, in bits.
inline constexpr uint32_t kXMemGpuVaBits = 40;
// The largest address the space holds, one past the last byte it names.
inline constexpr uint64_t kXMemGpuVaSpaceBytes = 1ull << kXMemGpuVaBits;
// The low bits of an address that select a byte inside its page. The console's
// page is the same 64 KiB frame the physical store hands out, so the two agree on
// what a page is.
inline constexpr uint32_t kXMemGpuVaPageShift = 16;
inline constexpr uint64_t kXMemGpuVaPageBytes = 1ull << kXMemGpuVaPageShift;
// The number of page indices the space holds: 2^24 for 40-bit addresses over
// 64 KiB pages.
inline constexpr uint64_t kXMemGpuVaPageCount = kXMemGpuVaSpaceBytes >> kXMemGpuVaPageShift;

// One page of the CPU's copy, as the directory holds it. A physical frame (the
// kernel's `XMemPfn`) and the host address of a page of a shadow buffer are both
// pages of a copy, and a caller that holds one or the other states which by what
// it stores here. Zero is "nothing maps this page", so a frame number has to be
// offset by one - which is what `kXMemInvalidPfn` already means: no frame is
// frame 0.
using XMemCopyPage = uint64_t;
inline constexpr XMemCopyPage kXMemInvalidCopyPage = 0;

// What one page of a GPU address resolves to.
struct XMemGpuVaPage {
    XMemCopyPage copy_page = kXMemInvalidCopyPage;
    // The page's own base address, so a caller can tell two mappings of one page
    // apart - the console's aliasing.
    uint64_t gpu_va = 0;
};

// What a directory lookup answered.
enum class XMemGpuVaLookup : uint32_t {
    Mapped = 0,   // the page resolved to a frame of the copy
    Unmapped,     // the page is inside the space and nothing was mapped for it
    OutOfSpace,   // the address is not a 40-bit GPU virtual address
};

const char* XMemGpuVaLookupName(XMemGpuVaLookup lookup) noexcept;

struct XMemGpuVaDirectoryStats {
    // Pages mapped and the directories that hold them.
    uint64_t pages = 0;
    uint64_t directories = 0;
    // Lookups answered, and how they were answered.
    uint64_t mapped = 0;
    uint64_t unmapped = 0;
    uint64_t out_of_space = 0;
    // Ranges refused because they straddled the end of the space, and maps
    // refused because the page was already mapped.
    uint64_t refused = 0;
    uint64_t remaps = 0;
};

// Maps a 40-bit GPU virtual address range to the CPU copy's frames.
//
// The range is mapped page by page from `first_copy_pfn`, so two addresses that
// name one frame are told apart by which page they fall in and not by the frame
// they share. A map over a page that already answers replaces it and is counted
// as a remap, which is what a title reusing a range expects. A range whose end
// would leave the space, or one of no bytes, is refused and changes nothing.
class XMemGpuVaPageDirectory {
public:
    XMemGpuVaPageDirectory() = default;
    ~XMemGpuVaPageDirectory() = default;
    XMemGpuVaPageDirectory(const XMemGpuVaPageDirectory&) = delete;
    XMemGpuVaPageDirectory& operator=(const XMemGpuVaPageDirectory&) = delete;

    // Maps `bytes` from `gpu_va`, page by page, to the frames that begin at
    // `first_copy_page`. The pages are the caller's: the directory records them
    // and never frees one.
    Status Map(uint64_t gpu_va, uint64_t bytes, XMemCopyPage first_copy_page);

    // Drops the pages of the range. A range that names a page the directory does
    // not hold leaves that page alone and counts it as unmapped.
    Status Unmap(uint64_t gpu_va, uint64_t bytes);

    // Answers for one address: the page it falls in and its frame.
    XMemGpuVaLookup Lookup(uint64_t gpu_va, XMemGpuVaPage& out) const;

    // The byte range of the copy `bytes` from `gpu_va` names, as one run per
    // contiguous frame run: an access that straddles two pages of one run comes
    // back as a single entry. `out` is cleared first; a range with a page nothing
    // answered for is refused and *out is left empty.
    struct CopyRun {
        uint64_t gpu_va = 0;
        uint64_t copy_offset = 0;  // bytes from the start of the run's first frame
        uint64_t bytes = 0;
    };
    Status Resolve(uint64_t gpu_va, uint64_t bytes, std::vector<CopyRun>& out) const;

    void Clear();
    size_t PageCount() const;
    XMemGpuVaDirectoryStats GetStats() const;

    // The page index of an address, and whether the address is inside the space.
    static bool PageIndexOf(uint64_t gpu_va, uint64_t& out_index) noexcept;

private:
    // One directory's pages: the low 16 bits of a page index select the copy
    // page, and the directory is made when the first page of it is mapped.
    struct Directory {
        std::map<uint32_t, XMemCopyPage> pages;
    };

    mutable std::mutex mutex_;
    // One directory per 2^16 page indices: 256 directories hold the space's 2^24
    // pages, and a directory is made when a page in it is first mapped, so a
    // title that uses one end of the space pays for one directory.
    std::unordered_map<uint32_t, Directory> directories_;
    // `Lookup` and `Resolve` are const because they answer a question and change
    // nothing a caller can see; the counters they bump are a record of what was
    // asked, which is why they are mutable.
    mutable XMemGpuVaDirectoryStats stats_;
};

// The runtime the shims announce their heaps and pages to. It is initialized
// from `QueryXMemAdapterMemoryInfo()` on first use, so a caller on a host with
// no DXGI gets the conservative staged plan rather than an uninitialized one.
XMemRuntime& SharedXMemRuntime();

// ---------------------------------------------------------------------------
// The GPU fault-logging UAV and the speculative page preparation (stage F76)
// ---------------------------------------------------------------------------
//
// F38's directory (t254) answers a raw 40-bit GPU address from the page index
// alone, and it answers only pages something mapped. A translated shader that
// dereferences a raw 64-bit GPU pointer through a page nothing mapped has no
// answer, and on the console that access is what fills the GPU's fault buffer:
// the runtime reserves the UAV register u253 beside the directory's t254, and
// the shader writes the faulting virtual page address into a slot of it. The
// host reads the buffer back once a frame, maps what it learned into the
// directory, and counts what happened, so a bring-up run shows the pages its
// translated shaders reach before the misses become device removals.
//
// `XMemGpuVaFaultBuffer` is that log: a bounded set of 64 KiB page bases in
// first-fault order, written by the GPU side and drained by the host side. A
// page already logged is counted and not stored again, so one hot miss costs
// one slot and not one per access, and a log that ran full drops the new pages
// rather than the oldest ones - a full log is a diagnosis to read, not a cache
// to manage.
struct XMemGpuVaFaultStats {
    // Records the GPU side wrote, duplicates included, and the distinct 64 KiB
    // pages they named.
    uint64_t recorded = 0;
    uint64_t pages = 0;
    // Records the host's readback took, the records that named a page the log
    // already held, and the records refused because the log was full or the
    // address was outside the 40-bit space.
    uint64_t drained = 0;
    uint64_t duplicates = 0;
    uint64_t dropped = 0;
};

class XMemGpuVaFaultBuffer {
public:
    // u253's slots. One slot holds one faulting page base; the console's own
    // fault buffer is one dword per access with a wrap, and the deduplication
    // here buys the same diagnosis out of far fewer slots.
    static constexpr size_t kCapacity = 1024;

    XMemGpuVaFaultBuffer() = default;
    XMemGpuVaFaultBuffer(const XMemGpuVaFaultBuffer&) = delete;
    XMemGpuVaFaultBuffer& operator=(const XMemGpuVaFaultBuffer&) = delete;

    // The GPU side's write: the faulting address is rounded down to its 64 KiB
    // page base and logged once. An address outside the 40-bit space, or the
    // null address, is not a GPU page and is refused rather than logged.
    void Record(uint64_t gpu_va);

    // The host's readback: the distinct faulting page bases in first-fault
    // order, and the log empty afterwards, so the next frame's faults are the
    // next frame's own. `out` is cleared first.
    void Drain(std::vector<uint64_t>& out_pages);

    // How many pages the log holds for the next readback.
    size_t Pending() const;

    XMemGpuVaFaultStats GetStats() const;

private:
    mutable std::mutex mutex_;
    // The distinct page bases, in the order they were first faulted, and the
    // set that answers "already logged" without a scan.
    std::vector<uint64_t> pages_;
    std::set<uint64_t> seen_;
    XMemGpuVaFaultStats stats_;
};

// What preparing one address before a dispatch answered.
enum class XMemGpuVaPrep : uint32_t {
    AlreadyMapped = 0,  // the directory answered the page already
    Mapped,             // the page was mapped into the directory now
    Unowned,            // nothing holds the page; the access would fault
    NotGpuVa,           // the address is not a 40-bit GPU virtual address
};

const char* XMemGpuVaPrepName(XMemGpuVaPrep prep) noexcept;

// The owner of a GPU address, as the copy page its bytes resolve to: zero when
// nothing holds the address, and the copy page's frame number otherwise. The
// shim answers it from its shadows; a test answers it from whatever it staged.
using XMemGpuVaCopyPageResolver = std::function<XMemCopyPage(uint64_t gpu_va)>;

// Pre-dispatch speculative page preparation for one candidate address: the
// directory is asked first (the common answer, and the cheap one), and a page
// it does not hold is mapped from the owner the resolver names - the one 64 KiB
// page, so a candidate that was a guess costs one directory entry and not the
// owner's whole range. The directory is left unchanged for a page nothing
// holds; that is the caller's fault to record.
XMemGpuVaPrep SpeculativelyPrepareGpuVaPage(XMemGpuVaPageDirectory& directory,
                                            uint64_t gpu_va,
                                            const XMemGpuVaCopyPageResolver& owner_copy_page);

// What one host readback of the fault buffer did with the pages it drained.
struct XMemGpuVaBackfillReport {
    uint64_t pages = 0;          // distinct fault pages the readback drained
    uint64_t already_mapped = 0; // pages the directory answered by then
    uint64_t mapped = 0;         // pages mapped into the directory now
    uint64_t unresolved = 0;     // pages nothing holds, left unmapped
};

// The per-frame half of F76: the fault buffer is drained and every page it
// names is mapped back into the directory from the owner the resolver names,
// so a page the first fault discovered is one the second access resolves. The
// report is what the caller logs; the buffer is left empty either way.
XMemGpuVaBackfillReport BackfillGpuVaFaultPages(
    XMemGpuVaPageDirectory& directory, XMemGpuVaFaultBuffer& faults,
    const XMemGpuVaCopyPageResolver& owner_copy_page);

// ---------------------------------------------------------------------------
// The 4-class DXGI VRAM budget (stage F48)
// ---------------------------------------------------------------------------
//
// DXGI answers one budget per memory segment (`IDXGIAdapter3::QueryVideoMemoryInfo`),
// and a runner that spends it first-come-first-served pages to the WDDM
// scheduler once it is gone: the frame time falls off a cliff and a TDR is not
// far behind. A title's allocations are not equal, so the budget is spent from
// four classes, and the class a byte lives in decides when it is evicted.
//
//  - `kCache` is opportunistic: a texture streamed in ahead of the frame that
//    reads it, or a garbage-collected staging copy. It is evicted first and it
//    never evicts anything else.
//  - `kPlaceable` is a resource the runner placed but the frame is not using
//    yet; it survives a cache flush and yields to title demand.
//  - `kTitleDemand` is a resource the title asked for and is drawing with. It is
//    evicted only to make room for `kRequired`.
//  - `kRequired` is a resource the frame cannot draw without. It is never
//    evicted: a required reservation is refused rather than paid for with a
//    required resource another frame still needs.
//
// A reservation of one class may evict only classes ranked strictly below it,
// in the order above. The tracker keeps the ledger and answers an eviction plan;
// it never frees a host resource itself, because the caller owns the GPU object
// a reservation stands for.

enum class VramBudgetClass : uint32_t {
    kCache = 0,        // evicted first, evicts nothing
    kPlaceable = 1,    // placed but not drawn with yet
    kTitleDemand = 2,  // drawn with; yields only to required
    kRequired = 3,     // never evicted
    Count = 4,
};

const char* VramBudgetClassName(VramBudgetClass cls) noexcept;

// The most of the DXGI budget the tracker may hand out, in permille. The gap is
// left to the driver, which spends it on its own allocations and on the
// compressor; spending the whole budget is what makes WDDM page.
inline constexpr uint32_t kVramBudgetDefaultMarginPermille = 900;

// What DXGI's `QueryVideoMemoryInfo` answered for a segment, carried as plain
// values so a test can state a device without one. A caller on a host with no
// DXGI leaves `budget_bytes` zero, and the tracker then falls back to
// `VramBudgetOptions::hard_ceiling_bytes`.
struct VramBudgetInfo {
    uint64_t budget_bytes = 0;                     // the segment's Budget
    uint64_t current_usage_bytes = 0;              // the segment's CurrentUsage
    uint64_t available_for_reservation_bytes = 0;  // the segment's AvailableForReservation
    uint64_t current_reservation_bytes = 0;        // the segment's CurrentReservation
};

struct VramBudgetOptions {
    // The share of the budget the tracker hands out, in permille.
    uint32_t margin_permille = kVramBudgetDefaultMarginPermille;
    // The ceiling used when the device answered no budget at all. Zero means an
    // unknown budget, and every reservation is then admitted untouched.
    uint64_t hard_ceiling_bytes = 0;
};

// The bytes the tracker may hand out under `info` and `options`.
//
// The budget is scaled by the margin and the hard ceiling is the fallback, so a
// device that answers no budget is bounded by the caller's own ceiling rather
// than by nothing. A margin above one thousand is clamped to a thousand, which
// is the whole budget; a margin of zero scales the pool to nothing, and a
// ceiling of zero with a budget of zero is an unknown pool. Both unknown answers
// return zero, which admits every reservation untouched.
uint64_t VramBudgetLimit(const VramBudgetInfo& info, const VramBudgetOptions& options) noexcept;

// One live reservation the tracker holds. The `id` is the caller's handle, so
// the eviction a plan names can be turned back into the GPU object it stands
// for.
struct VramReservation {
    uint64_t id = 0;
    VramBudgetClass cls = VramBudgetClass::kCache;
    uint64_t bytes = 0;
};

// One reservation an admitted request evicts. The caller frees the resource the
// `id` names; the tracker has already dropped it from its ledger.
struct VramEvictedReservation {
    uint64_t id = 0;
    VramBudgetClass cls = VramBudgetClass::kCache;
    uint64_t bytes = 0;
};

// What one reservation request decided.
struct VramBudgetPlan {
    // The request fits: its bytes are added to the ledger and, if it was over
    // the limit, `evicted` names what the caller has to free.
    bool admit = false;
    // The bytes the tracker may hand out, and the bytes the request asked for.
    uint64_t limit_bytes = 0;
    uint64_t requested_bytes = 0;
    // When refused: the bytes the request would still be over the limit by after
    // evicting every class it may evict. Zero on admit.
    uint64_t shortfall_bytes = 0;
    // The reservations the admitted request evicts, in eviction order.
    std::vector<VramEvictedReservation> evicted;
    // The bytes evicted, per class and together.
    uint64_t evicted_by_class[static_cast<size_t>(VramBudgetClass::Count)] = {};
    uint64_t evicted_total = 0;
};

// Plans a reservation of `request_bytes` in `request_class` without changing the
// ledger. `held` is the live reservations in the order they were made.
//
//  - a request larger than the whole limit is refused instead of evicting every
//    lower class and still not fitting;
//  - the request evicts classes ranked strictly below `request_class`, lowest
//    rank first and oldest reservation first within a rank; `kRequired` is never
//    a candidate;
//  - once the request fits, `evicted` names exactly the reservations that have
//    to go, and `evicted_total` is their bytes;
//  - a refused request changes nothing, and `shortfall_bytes` is the bytes that
//    would still be missing after evicting everything it may evict.
//
// A limit of zero is an unknown budget: the request is admitted and nothing is
// evicted.
VramBudgetPlan PlanVramBudgetReservation(const VramBudgetInfo& info,
                                         const VramBudgetOptions& options,
                                         const std::vector<VramReservation>& held,
                                         VramBudgetClass request_class,
                                         uint64_t request_bytes);

// Plans the eviction a budget that shrank needs, with no new request.
//
// This is the plan a frame makes when `QueryVideoMemoryInfo` reports a smaller
// Budget than the ledger holds - the window lost focus, another process took the
// memory, or the driver lowered the segment - and when the title is asked to give
// VRAM back on suspend. Nothing is requested: the ledger is walked from the
// lowest rank strictly below `highest_evictable`, oldest reservation first within
// a rank, until the held bytes are back under the limit.
//
// Unlike `PlanVramBudgetReservation` a reclaim admits whatever it could free even
// when that is not enough, because a partial return is better than none and the
// caller has to act on it either way; `shortfall_bytes` then names the bytes the
// remaining classes would not give up. `requested_bytes` is zero, and an
// `highest_evictable` of `kCache` evicts nothing, so a caller can ask for a plan
// that only reports the pressure.
VramBudgetPlan PlanVramBudgetReclaim(const VramBudgetInfo& info,
                                     const VramBudgetOptions& options,
                                     const std::vector<VramReservation>& held,
                                     VramBudgetClass highest_evictable);

// The ledger and the eviction decision.
//
// `Reserve` is the atomic operation a frame makes: it plans against the live
// ledger under one lock, evicts what it must from its own accounting, and adds
// the new reservation. The plan it answers names the reservations the caller has
// to free, because the caller owns the GPU object behind each id. `Release`
// removes a live reservation by id and answers false for one the tracker already
// dropped (an evicted reservation is gone whether or not the caller has freed the
// resource yet).
class VramBudgetTracker {
public:
    explicit VramBudgetTracker(VramBudgetOptions options = {});

    // Rebinds the device's budget and, optionally, the options. The ledger is
    // not cleared: a budget that shrank is paid for by the next reservation's
    // eviction, not by silently forgetting what is held.
    void Configure(const VramBudgetInfo& info, VramBudgetOptions options = {});

    // Reserves `bytes` in `cls` under handle `id`. A zero-byte request changes
    // nothing and is admitted. An id that is already live is replaced, not added
    // a second time: the old reservation's bytes leave the ledger before the plan
    // is made, so re-reserving the same resource at a new size neither double
    // counts it nor evicts the resource it is replacing. Returns the plan it
    // applied.
    VramBudgetPlan Reserve(VramBudgetClass cls, uint64_t id, uint64_t bytes);

    // The same plan without touching the ledger, which is what a caller uses to
    // ask first and commit later.
    VramBudgetPlan Plan(VramBudgetClass cls, uint64_t bytes) const;

    // Plans the eviction a shrunk budget needs, without a request and without
    // touching the ledger (`PlanVramBudgetReclaim` above).
    VramBudgetPlan PlanReclaim(VramBudgetClass highest_evictable) const;

    // Applies that plan: the reservations it names leave the ledger and the
    // answer names them so the caller can free the GPU objects. Answers the plan
    // it applied, admitted whenever it freed anything or nothing had to go.
    VramBudgetPlan Reclaim(VramBudgetClass highest_evictable);

    // Removes a live reservation by id. False when the id is unknown, which is
    // also what an already-evicted reservation answers.
    bool Release(uint64_t id);

    uint64_t UsedBytes(VramBudgetClass cls) const;
    uint64_t UsedBytes() const;
    uint64_t LimitBytes() const;
    VramBudgetInfo Info() const;
    VramBudgetOptions Options() const;
    size_t ReservationCount() const;

    struct Stats {
        uint64_t reservations = 0;
        uint64_t releases = 0;
        uint64_t refused = 0;
        uint64_t refused_bytes = 0;
        uint64_t evictions = 0;
        uint64_t evicted_bytes = 0;
        // A reservation that took over an id that was already live.
        uint64_t replaced = 0;
        uint64_t reclaims = 0;
        uint64_t reclaimed_bytes = 0;
    };

    Stats GetStats() const;

private:
    mutable std::mutex mutex_;
    VramBudgetInfo info_{};
    VramBudgetOptions options_{};
    // The live reservations, in the order they were made. Eviction walks this by
    // rank and then by this order, so the oldest of a rank goes first.
    std::vector<VramReservation> held_;
    Stats stats_{};
};

// ---------------------------------------------------------------------------
// The unified XMem buddy arena (stage F77)
// ---------------------------------------------------------------------------
//
// A title streaming through `XMemMapPhysicalPages` pays a map and an unmap of a
// host view per page, and under heavy churn that is a syscall pair per 64 KiB
// over and over. The unified arena is the other shape: one address range the
// runner owns once, suballocated with a buddy allocator whose largest block is
// one 64 KiB page and whose smallest is 4 KiB, where a hand-out commits the
// pages it covers and a release that empties a page decommits it. The OS
// mapping calls then happen once per page state change instead of once per
// hand-out.
//
// The arena is pure bookkeeping plus two host calls it does not make itself:
// `commit` puts a 64 KiB run of the range into a readable-writable state and
// `decommit` takes one back out. On Windows those are `VirtualAlloc`
// `MEM_COMMIT` and `VirtualFree` `MEM_DECOMMIT`, so a decommitted page is
// `PAGE_NOACCESS` and a read of it faults instead of answering stale bytes.
// The tests pass a host that poisons and counts, so the same code runs with no
// host API behind it, the way `test_xmem_mapping_host` does.
//
// Safe late-read guards. A caller that keeps a lease past its release must not
// silently read whatever lives there next. Two guards answer that:
//
//  1. the lease carries the generation the arena was on when it was handed
//     out; every hand-out advances the generation, so a lease a later hand-out
//     replaced fails `ValidateLease` even if the allocation table still holds
//     the same offset and size; and
//  2. the release decommits every page the block emptied, so the bytes behind
//     a released lease are gone from the working set before the lease goes
//     stale - a late read faults on the host rather than reading reused data.
//
// A release that empties nothing (the block shares a page another live block
// still holds) commits nothing back either way, which is what makes the churn
// cheap: sixteen 4 KiB hand-outs in one page are one commit call, and their
// releases are one decommit call.

// One hand-out. `offset` is the byte offset from the arena's base, `bytes` the
// size the arena actually reserved (the request rounded up to 4 KiB), and
// `generation` the arena's generation at hand-out time.
struct XMemArenaLease {
    uint64_t offset = 0;
    uint32_t bytes = 0;
    uint32_t generation = 0;
};

// The two calls the arena makes into the host, stated as offsets from the
// arena's base. `commit` answers false when the host refused, which refuses the
// hand-out and changes nothing.
struct XMemArenaHost {
    std::function<bool(uint64_t offset, uint64_t bytes)> commit;
    std::function<void(uint64_t offset, uint64_t bytes)> decommit;
};

struct XMemBuddyArenaStats {
    uint64_t handouts = 0;
    uint64_t releases = 0;
    // The host calls, the thing this arena exists to keep rare.
    uint64_t commit_calls = 0;
    uint64_t decommit_calls = 0;
    uint64_t commit_bytes = 0;
    uint64_t decommit_bytes = 0;
    // Buddy-tree work: a block split on the way down, a pair merged on the way
    // up.
    uint64_t splits = 0;
    uint64_t coalesced = 0;
    // Hand-outs refused (no room, bad size, no commit) and leases that failed
    // validation (unknown, wrong size or a stale generation).
    uint64_t refused = 0;
    uint64_t stale_leases = 0;
};

class XMemBuddyArena {
public:
    // The buddy's two block sizes: one 64 KiB page at the top, 4 KiB at the
    // leaves, so a page splits through 32, 16, 8 and 4 KiB on the way down.
    static constexpr uint32_t kMaxBlockBytes = 64 * 1024;
    static constexpr uint32_t kMinBlockBytes = 4 * 1024;
    // Levels between them, inclusive: 64, 32, 16, 8 and 4 KiB.
    static constexpr uint32_t kDepthCount = 5;

    struct Options {
        // The bytes the arena suballocates, a multiple of 64 KiB and at least
        // one page. The caller owns the address range itself; the arena only
        // commits into and decommits out of it.
        uint64_t capacity_bytes = 0;
    };

    // Shapes the arena and binds the host. Refuses a capacity that is zero,
    // not a multiple of 64 KiB, or past what the bookkeeping addresses.
    bool Initialize(const Options& options, XMemArenaHost host);
    // Decommits every committed page and forgets every live lease. A caller
    // that still holds a lease after this has a stale one, which is the guard
    // working.
    void Shutdown();

    // Hands out `bytes` rounded up to 4 KiB, at most 64 KiB, committing the
    // pages the block covers. Answers false and changes nothing for a size of
    // zero, a size over the maximum, or an arena with no block left of that
    // size.
    bool Allocate(uint32_t bytes, XMemArenaLease* out);

    // Puts a live lease back. A lease the arena does not know - unknown
    // offset, wrong size, a generation a later hand-out replaced - is refused
    // and counted, and changes nothing. A release that empties a page
    // decommits it.
    bool Release(const XMemArenaLease& lease);

    // The late-read guard: answers true only while the lease is live and
    // un-replaced.
    bool ValidateLease(const XMemArenaLease& lease) const;

    uint64_t CapacityBytes() const { return capacity_bytes_; }
    uint64_t CommittedBytes() const;
    uint64_t LiveBytes() const;
    size_t LiveCount() const;
    const XMemBuddyArenaStats& Stats() const { return stats_; }

private:
    struct Page {
        // Free blocks, one bit per tree node (nodes are numbered 1..31, bit 0
        // unused). A node's bit set means the block it names is whole, unsplit
        // and free.
        uint32_t free_mask = 0;
        // Nodes split into two children.
        uint32_t split_mask = 0;
        // Live allocations that touch this page; zero means decommitted.
        uint32_t live = 0;
        bool committed = false;
    };

    static constexpr uint32_t kNodesPerPage = (1u << kDepthCount) - 1;  // 31
    static constexpr uint32_t kLeavesPerPage = 1u << (kDepthCount - 1);  // 16

    uint32_t DepthForBytes(uint32_t bytes) const;
    uint64_t PageCount() const { return capacity_bytes_ / kMaxBlockBytes; }
    // The offset of the leaf `node` names inside its page, in 4 KiB units.
    static uint32_t LeafIndex(uint32_t node, uint32_t depth);

    mutable std::mutex mutex_;
    uint64_t capacity_bytes_ = 0;
    std::vector<Page> pages_;
    // Live allocations by offset: the size handed out and the generation it
    // was handed out under.
    struct Live {
        uint32_t bytes = 0;
        uint32_t generation = 0;
    };
    std::map<uint64_t, Live> live_;
    XMemArenaHost host_;
    // ValidateLease is const and still counts the stale leases it answers, so
    // the stats are mutable.
    mutable XMemBuddyArenaStats stats_{};
    uint32_t generation_ = 0;
};

// The arena is opt-in (class B, off by default): a run that wants the unified
// arena over per-page host mappings sets
//
//   BLACKWALL_XMEM_BUDDY_ARENA=1
//
// and a caller that consults the switch suballocates its hand-outs from an
// arena instead of mapping and unmapping a host view per page. No runner path
// consumes the arena yet - the switch and the arena are the component this
// stage lands, and the callers that wire it in are the next stage's work.
bool XMemBuddyArenaSwitchIsOn(const char* value) noexcept;

}  // namespace blackwall
