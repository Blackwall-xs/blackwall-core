#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "blackwall/core/status.h"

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
// address can be told to drop its view, so handing the frame back would let a
// second address alias it. A bounded leak is taken over giving one 64 KiB frame
// to two addresses.

namespace blackwall {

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

struct XMemMetricsSnapshot {
    XMemPageOpStats ops[static_cast<size_t>(XMemPageOp::Count)]{};
    uint64_t page_ops = 0;
    uint64_t page_op_total_ns = 0;
    uint64_t page_op_max_ns = 0;
    uint64_t bytes_copied_total = 0;
    uint64_t bytes_copied_frame = 0;
    uint64_t frames = 0;
    uint64_t mapped_pages = 0;
    uint64_t used_pfns = 0;
};

// Thread-safe page operation metrics. A frame boundary rolls the per-frame
// copy counter; the total counters keep growing until Reset().
class XMemMetrics {
public:
    void Record(XMemPageOp op, uint64_t elapsed_ns);
    void RecordCopiedBytes(uint64_t bytes);
    void BeginFrame();
    void EndFrame();
    XMemMetricsSnapshot Snapshot(uint64_t mapped_pages, uint64_t used_pfns) const;
    void Reset();

private:
    mutable std::mutex mutex_;
    XMemPageOpStats ops_[static_cast<size_t>(XMemPageOp::Count)]{};
    uint64_t bytes_copied_total_ = 0;
    uint64_t bytes_copied_frame_ = 0;
    uint64_t frames_ = 0;
};

// Backing store for physical page frames. PFNs are 64 KiB frames grouped in
// 2 MiB clusters; backing for a cluster is created on first use, so a large
// logical title pool costs only the pages the title touches.
class XMemPhysicalPageStore {
public:
    explicit XMemPhysicalPageStore(uint64_t capacity_bytes = 13ull * 1024ull * 1024ull * 1024ull);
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

    Status CopyPageFromStore(XMemPfn pfn, void* dst, size_t bytes);
    Status CopyPageToStore(XMemPfn pfn, const void* src, size_t bytes);

    size_t CapacityPages() const noexcept { return capacity_pages_; }
    size_t UsedPageCount() const;
    size_t FreePageCount() const;
    size_t ClusterCount() const;

private:
    struct Cluster {
        uint32_t used_mask = 0;  // bit i set: page i of the cluster is allocated
        void* section = nullptr;
    };

    Status CopyToFromStore(bool to_store, XMemPfn pfn, void* buffer, size_t bytes);
    void* EnsureSectionLocked(size_t cluster);
    void ReleaseSectionLocked(size_t cluster);

    mutable std::mutex mutex_;
    size_t capacity_pages_ = 0;
    size_t cluster_count_ = 0;
    size_t used_pages_ = 0;
    std::vector<Cluster> clusters_;
};

namespace detail {

// One frame's fate in a rollback or a teardown, with no platform call in it.
//
// owned: the allocator allocated the frame (Commit), rather than binding one the
// caller supplied (Map, MapScatter).
// bound: the frame was bound to an address, so an address may hold its contents.
// unbound: the binding is gone and the platform was told to drop the view, so no
// address holds the frame any more.
struct XMemFrameOutcome {
    XMemPfn pfn = kXMemInvalidPfn;
    bool owned = false;
    bool bound = false;
    bool unbound = false;
};

// The frames a failed operation or a teardown hands back to the store, in input
// order, each at most once: a frame the allocator owns that no address can still
// hold, which is a frame that was never bound or whose unbind succeeded. A frame
// whose unbind failed is left out on purpose, because a platform view of it may
// still be mapped at a live address and the store must not give it to a second
// address. A frame the allocator does not own is never freed here.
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
    // binding goes away through Unmap, Decommit or Release.
    //
    // With Page2MB every 2 MiB page needs one whole free 2 MiB cluster: there
    // is no fallback to fragmented 64 KiB frames, so the call fails with
    // OutOfMemory when the free frames exist but no whole cluster is free.
    // With Page64KB any free frame can be used.
    Status Commit(void* va, size_t size, XMemPageSize page_size);

    // Releases the pages of the range but keeps the reservation. The range
    // must lie inside the reservation that contains va, exactly like Commit.
    // Frames allocated by Commit return to the page store; frames bound by
    // Map stay allocated and remain the caller's to free.
    Status Decommit(void* va, size_t size);

    // Releases the whole reservation that contains va and every page under
    // it. va is looked up by containment, so any address inside the
    // reservation selects it, not only its base. size is accepted for
    // symmetry with Decommit but does not select a sub-range: the reservation
    // is always released as a whole. Frames allocated by Commit return to the
    // page store; frames bound by Map stay the caller's to free. A page whose
    // unbind fails loses its binding but keeps its frame allocated instead of
    // returning it to the store, because a view of that frame may still be
    // mapped at the address: see the invariant at the top of this file.
    Status Release(void* va, size_t size);

    // Maps a list of PFNs into a reserved range, one PFN per 64 KiB page.
    // The caller keeps ownership of the frames. A PFN may be bound at most
    // once: a PFN that is already bound at any address is refused.
    Status Map(void* va, const std::vector<XMemPfn>& pfns);

    // Maps one PFN per virtual page, each address 64 KiB aligned. The same
    // at-most-once rule applies per PFN.
    Status MapScatter(const std::vector<std::pair<void*, XMemPfn>>& entries);

    // Unmaps pages. The range must lie inside the reservation that contains
    // va, exactly like Decommit: a range that leaves the reservation is
    // refused and changes nothing. On the exact path the page views are
    // preserved as placeholders so the address can be mapped again. Frames
    // allocated by Commit return to the page store here as well; frames bound
    // by Map stay with the caller.
    Status Unmap(void* va, size_t size);

    // True when the platform can place a section view at the exact requested
    // address. Both modes keep game VA == host VA; only the copy cost differs.
    static bool ExactHostVaSupported() noexcept;
    static const char* MappingModeName() noexcept;

    size_t MappedPageCount() const;
    bool IsMapped(void* va) const;

private:
    struct Region {
        uintptr_t base = 0;
        size_t size = 0;
        XMemPageSize page_size = XMemPageSize::Page64KB;
        bool exact = false;  // page-sized placeholders on the exact path
    };

    struct Binding {
        XMemPfn pfn = kXMemInvalidPfn;
        bool exact_view = false;  // mapped at the address with MapViewOfFile3
        bool owned = false;       // frame came from Commit and returns to the store
    };

    Status AllocateForPageSize(size_t pages, XMemPageSize page_size, std::vector<XMemPfn>& out);
    Status BindPage(uintptr_t address, XMemPfn pfn, bool exact, bool owned);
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
    // the invariant holds for the whole teardown.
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
    // Inverse of pages_ over the PFN: a frame is bound at most once.
    std::map<XMemPfn, uintptr_t> pfn_owners_;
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

    // Exercises reserve, commit, identity read/write, scatter map, unmap and
    // metrics in the current process. Returns a one-line summary for the
    // runner log. Never touches game data.
    Status RunSelfTest(std::string& out_summary);

private:
    XMemPhysicalPageStore store_;
    XMemMetrics metrics_;
    XMemVirtualAllocator allocator_;
    XMemAdapterMemoryInfo adapter_{};
    XMemHeapPlan heap_plan_{};
    bool initialized_ = false;
};

}  // namespace blackwall
