#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/core/memory_hotspots.h"
#include "blackwall/kernel/xmem_dirty_watch.h"
#include "blackwall/kernel/xmem_sections_detail.h"
#if defined(_WIN32)
#include "blackwall/loader/console_insn.h"
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <unistd.h>

// Linux gained MAP_FIXED_NOREPLACE in 4.17; older headers do not define it.
// The value is the same on every architecture that supports the flag.
#if !defined(MAP_FIXED_NOREPLACE) && defined(__linux__)
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#endif

namespace blackwall {

namespace {

constexpr uint64_t kGranularity = kXMemPageBytes;

// Issue #404: test hook that forces the identity-copy-fallback mapping mode so
// the non-exact release path can be exercised on an exact host. False by
// default, which leaves the platform's own answer untouched.
std::atomic<bool> g_force_copy_fallback_for_test{false};

// Issue #404: the VirtualQuery permission cache is keyed by a global epoch, and
// every mapping change this engine makes bumps it so a cached committed-region
// answer cannot outlive the mapping that backed it.
void InvalidateHostPermissionCache() noexcept {
#if defined(_WIN32)
    console_insn::InvalidatePermissionCache();
#endif
}

// Rounds a size up to alignment. Returns false instead of wrapping below the
// requested size when value is close to the top of the address space.
bool AlignUpChecked(uint64_t value, uint64_t alignment, uint64_t& out) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        return false;
    }
    const uint64_t add = alignment - 1;
    if (value > std::numeric_limits<uint64_t>::max() - add) {
        return false;
    }
    out = (value + add) & ~add;
    return true;
}

uintptr_t AlignUpPtr(uintptr_t value, uint64_t alignment) {
    uint64_t aligned = 0;
    if (!AlignUpChecked(static_cast<uint64_t>(value), alignment, aligned)) {
        return value;
    }
    return static_cast<uintptr_t>(aligned);
}

// Issue #1013: rounds `value` up to `alignment` and refuses a rounded address
// that would wrap past UINTPTR_MAX or a `size` byte range placed at it that
// would wrap past the top of the address space. The address arithmetic in a
// free-range search is otherwise unchecked: a wrap would hand the caller a
// candidate below its own `next_va_` or a range that overlaps what is already
// reserved.
bool AlignUpRangeChecked(uintptr_t value, uint64_t alignment, size_t size, uintptr_t& out) {
    uint64_t aligned = 0;
    if (!AlignUpChecked(static_cast<uint64_t>(value), alignment, aligned)) {
        return false;
    }
    if (aligned == 0 || aligned > static_cast<uint64_t>(std::numeric_limits<uintptr_t>::max())) {
        return false;
    }
    const uintptr_t base = static_cast<uintptr_t>(aligned);
    if (size > std::numeric_limits<uintptr_t>::max() - base) {
        return false;
    }
    out = base;
    return true;
}

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

class ScopedOpTimer {
public:
    ScopedOpTimer(XMemMetrics& metrics, XMemPageOp op) : metrics_(metrics), op_(op) {}
    ~ScopedOpTimer() { metrics_.Record(op_, NowNs() - start_ns_); }

private:
    XMemMetrics& metrics_;
    XMemPageOp op_;
    uint64_t start_ns_ = NowNs();
};

#if defined(_WIN32)

#ifndef MEM_RESERVE_PLACEHOLDER
constexpr DWORD MEM_RESERVE_PLACEHOLDER = 0x00040000;
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
constexpr DWORD MEM_REPLACE_PLACEHOLDER = 0x00004000;
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
constexpr DWORD MEM_PRESERVE_PLACEHOLDER = 0x00000002;
#endif

using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, PVOID, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

struct Win32MappingApi {
    VirtualAlloc2Fn virtual_alloc2 = nullptr;
    MapViewOfFile3Fn map_view3 = nullptr;
    UnmapViewOfFile2Fn unmap_view2 = nullptr;

    bool exact() const noexcept { return virtual_alloc2 && map_view3 && unmap_view2; }

    Win32MappingApi() {
        HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        virtual_alloc2 = reinterpret_cast<VirtualAlloc2Fn>(
            GetProcAddress(kernelbase ? kernelbase : kernel32, "VirtualAlloc2"));
        map_view3 = reinterpret_cast<MapViewOfFile3Fn>(
            GetProcAddress(kernelbase ? kernelbase : kernel32, "MapViewOfFile3"));
        unmap_view2 = reinterpret_cast<UnmapViewOfFile2Fn>(
            GetProcAddress(kernelbase ? kernelbase : kernel32, "UnmapViewOfFile2"));
    }
};

const Win32MappingApi& MappingApi() {
    static const Win32MappingApi api;
    return api;
}

bool ReservePlaceholder(uintptr_t address, size_t bytes) {
    const auto& api = MappingApi();
    if (!api.virtual_alloc2) {
        return false;
    }
    void* got = api.virtual_alloc2(GetCurrentProcess(), reinterpret_cast<void*>(address), bytes,
                                   MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
    return got != nullptr && reinterpret_cast<uintptr_t>(got) == address;
}

void ReleasePlaceholder(uintptr_t address) {
    VirtualFree(reinterpret_cast<void*>(address), 0, MEM_RELEASE);
}

// Issue #937: one pagefile-backed section per frame on the copy fallback path,
// so every alias of a frame maps the same private backing page.
void* CreateSharedPageSection() {
    return CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                              static_cast<DWORD>(kXMemPageBytes), nullptr);
}

void CloseSharedPageSection(void* section) {
    if (section) {
        CloseHandle(static_cast<HANDLE>(section));
    }
}

// The fallback region is reserved one 64 KiB page at a time, so this page's own
// reservation is released first and the shared section view takes its place.
bool MapSharedPageAt(void* section, uintptr_t address) {
    if (!VirtualFree(reinterpret_cast<void*>(address), 0, MEM_RELEASE)) {
        return false;
    }
    void* view = nullptr;
    {
        MemoryStallTimer timer(MemoryStallKind::Map);
        view = MapViewOfFileEx(static_cast<HANDLE>(section), FILE_MAP_ALL_ACCESS, 0, 0,
                               static_cast<SIZE_T>(kXMemPageBytes),
                               reinterpret_cast<void*>(address));
    }
    if (view == reinterpret_cast<void*>(address)) {
        return true;
    }
    if (view) {
        UnmapViewOfFile(view);
    }
    (void)VirtualAlloc(reinterpret_cast<void*>(address), kXMemPageBytes, MEM_RESERVE, PAGE_NOACCESS);
    return false;
}

bool UnmapSharedPageAt(uintptr_t address) {
    if (!UnmapViewOfFile(reinterpret_cast<void*>(address))) {
        return false;
    }
    return VirtualAlloc(reinterpret_cast<void*>(address), kXMemPageBytes, MEM_RESERVE,
                        PAGE_NOACCESS) != nullptr;
}

#else

bool ReservePlaceholder(uintptr_t, size_t) { return false; }
void ReleasePlaceholder(uintptr_t) {}

// Issue #937: a POSIX shared memory object backs one frame, mapped read-write
// at each alias address with MAP_SHARED so all aliases are the same page.
int CreateSharedPageFd() {
#if defined(__linux__) && defined(SYS_memfd_create)
    const int memfd = static_cast<int>(syscall(SYS_memfd_create, "blackwall-xmem-page", 0u));
    if (memfd >= 0) {
        if (ftruncate(memfd, static_cast<off_t>(kXMemPageBytes)) == 0) {
            return memfd;
        }
        close(memfd);
    }
#endif
    static std::atomic<uint64_t> next_name{0};
    char path[80];
    std::snprintf(path, sizeof(path), "/tmp/blackwall-xmem-%ld-%llu", static_cast<long>(getpid()),
                  static_cast<unsigned long long>(next_name.fetch_add(1, std::memory_order_relaxed)));
    const int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        return -1;
    }
    (void)unlink(path);
    if (ftruncate(fd, static_cast<off_t>(kXMemPageBytes)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void CloseSharedPageFd(int fd) {
    if (fd >= 0) {
        close(fd);
    }
}

bool MapSharedPageAt(int fd, uintptr_t address) {
    void* view = mmap(reinterpret_cast<void*>(address), kXMemPageBytes, PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_FIXED, fd, 0);
    return view != MAP_FAILED && reinterpret_cast<uintptr_t>(view) == address;
}

bool UnmapSharedPageAt(uintptr_t address) {
    return mmap(reinterpret_cast<void*>(address), kXMemPageBytes, PROT_NONE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED;
}

// Issue #806: a hintless reservation has no address to honour, and the fixed
// arena candidate can be blocked over its whole range by the host (a sanitizer
// keeps its shadow and shadow gap mapped across much of the low address
// space). Let the host choose a free range and align it to the requested page
// size by trimming the over-reservation at both ends.
bool ReserveHostChosenAligned(size_t aligned_size, uint64_t alignment, uintptr_t* out_base) {
    if (!out_base || alignment == 0) {
        return false;
    }
    if (aligned_size > std::numeric_limits<size_t>::max() - static_cast<size_t>(alignment)) {
        return false;
    }
    const size_t over = aligned_size + static_cast<size_t>(alignment);
    void* raw = mmap(nullptr, over, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        return false;
    }
    const uintptr_t raw_begin = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t raw_end = raw_begin + over;
    const uintptr_t begin = AlignUpPtr(raw_begin, alignment);
    const uintptr_t end = begin + aligned_size;
    if (begin > raw_begin) {
        if (munmap(reinterpret_cast<void*>(raw_begin), begin - raw_begin) != 0) {
            (void)munmap(raw, over);
            return false;
        }
    }
    if (raw_end > end) {
        if (munmap(reinterpret_cast<void*>(end), raw_end - end) != 0) {
            (void)munmap(reinterpret_cast<void*>(begin), end - begin);
            return false;
        }
    }
    *out_base = begin;
    return true;
}

#endif

}  // namespace

const char* XMemPageOpName(XMemPageOp op) noexcept {
    switch (op) {
        case XMemPageOp::Reserve: return "reserve";
        case XMemPageOp::Commit: return "commit";
        case XMemPageOp::Decommit: return "decommit";
        case XMemPageOp::Release: return "release";
        case XMemPageOp::Map: return "map";
        case XMemPageOp::Unmap: return "unmap";
        case XMemPageOp::Scatter: return "scatter";
        default: return "unknown";
    }
}

// ---------------------------------------------------------------------------
// Metrics
// ---------------------------------------------------------------------------

void XMemMetrics::Record(XMemPageOp op, uint64_t elapsed_ns) {
    const size_t index = static_cast<size_t>(op);
    if (index >= static_cast<size_t>(XMemPageOp::Count)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto& stats = ops_[index];
    ++stats.count;
    stats.total_ns += elapsed_ns;
    stats.max_ns = std::max(stats.max_ns, elapsed_ns);
}

void XMemMetrics::RecordCopiedBytes(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    bytes_copied_total_ += bytes;
    bytes_copied_frame_ += bytes;
}

void XMemMetrics::RecordFailedCopy() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++failed_copies_total_;
}

void XMemMetrics::RecordFrameAlias(uint64_t alias_count) {
    std::lock_guard<std::mutex> lock(mutex_);
    max_frame_aliases_ = std::max(max_frame_aliases_, alias_count);
    if (alias_count >= 2) {
        ++alias_bindings_total_;
        if (alias_count == 2) {
            ++aliased_frames_;
        }
    }
}

void XMemMetrics::RecordFrameAliasReleased(uint64_t aliases_remaining) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Two views to one: the frame stops being aliased. A single view going to
    // zero does not touch the count because the frame was never in it.
    if (aliases_remaining == 1 && aliased_frames_ > 0) {
        --aliased_frames_;
    }
}

void XMemMetrics::RecordSharedBackingPageCreated() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++shared_backing_pages_;
    ++shared_backing_pages_total_;
}

void XMemMetrics::RecordSharedBackingPageReleased() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shared_backing_pages_ > 0) {
        --shared_backing_pages_;
    }
}

void XMemMetrics::RecordTwoMiBViewCreated() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++views_2mb_;
    ++views_2mb_total_;
}

void XMemMetrics::RecordTwoMiBViewReleased() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (views_2mb_ > 0) {
        --views_2mb_;
    }
}

void XMemMetrics::RecordRungServed(XMemRung rung, XMemRangeClass range_class) {
    const size_t rung_index = static_cast<size_t>(rung);
    const size_t class_index = static_cast<size_t>(range_class);
    if (rung_index < 1 || rung_index > 4 ||
        class_index >= static_cast<size_t>(XMemRangeClass::Count)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++ranges_by_rung_[rung_index - 1][class_index];
    if (rung == XMemRung::Refused) {
        ++refused_ranges_;
    }
}

void XMemMetrics::RecordDistinctRefusedRange() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++refused_distinct_ranges_;
}

void XMemMetrics::RecordCopiedBytesForClass(XMemRangeClass range_class, uint64_t bytes) {
    if (bytes == 0) {
        return;
    }
    const size_t class_index = static_cast<size_t>(range_class);
    if (class_index >= static_cast<size_t>(XMemRangeClass::Count)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    bytes_copied_by_class_[class_index] += bytes;
    bytes_copied_total_ += bytes;
    bytes_copied_frame_ += bytes;
}

void XMemMetrics::BeginFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    bytes_copied_frame_ = 0;
}

void XMemMetrics::EndFrame() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++frames_;
    }
    MemoryHotspotProfiler::Instance().RollFrame();
}

XMemMetricsSnapshot XMemMetrics::Snapshot(uint64_t mapped_pages, uint64_t used_pfns) const {
    std::lock_guard<std::mutex> lock(mutex_);
    XMemMetricsSnapshot out{};
    uint64_t ops = 0;
    uint64_t total_ns = 0;
    uint64_t max_ns = 0;
    for (size_t i = 0; i < static_cast<size_t>(XMemPageOp::Count); ++i) {
        out.ops[i] = ops_[i];
        ops += ops_[i].count;
        total_ns += ops_[i].total_ns;
        max_ns = std::max(max_ns, ops_[i].max_ns);
    }
    out.page_ops = ops;
    out.page_op_total_ns = total_ns;
    out.page_op_max_ns = max_ns;
    out.bytes_copied_total = bytes_copied_total_;
    out.failed_copies_total = failed_copies_total_;
    out.bytes_copied_frame = bytes_copied_frame_;
    out.frames = frames_;
    out.mapped_pages = mapped_pages;
    out.used_pfns = used_pfns;
    out.aliased_frames = aliased_frames_;
    out.max_frame_aliases = max_frame_aliases_;
    out.alias_bindings_total = alias_bindings_total_;
    out.shared_backing_pages = shared_backing_pages_;
    out.shared_backing_pages_total = shared_backing_pages_total_;
    out.views_2mb = views_2mb_;
    out.views_2mb_total = views_2mb_total_;
    for (size_t rung = 0; rung < 4; ++rung) {
        for (size_t cls = 0; cls < static_cast<size_t>(XMemRangeClass::Count); ++cls) {
            out.ranges_by_rung[rung][cls] = ranges_by_rung_[rung][cls];
        }
    }
    for (size_t cls = 0; cls < static_cast<size_t>(XMemRangeClass::Count); ++cls) {
        out.bytes_copied_by_class[cls] = bytes_copied_by_class_[cls];
    }
    out.refused_ranges = refused_ranges_;
    out.refused_distinct_ranges = refused_distinct_ranges_;
    return out;
}

void XMemMetrics::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& stats : ops_) {
        stats = XMemPageOpStats{};
    }
    bytes_copied_total_ = 0;
    failed_copies_total_ = 0;
    bytes_copied_frame_ = 0;
    frames_ = 0;
    aliased_frames_ = 0;
    max_frame_aliases_ = 0;
    alias_bindings_total_ = 0;
    shared_backing_pages_ = 0;
    shared_backing_pages_total_ = 0;
    views_2mb_ = 0;
    views_2mb_total_ = 0;
    for (auto& rung : ranges_by_rung_) {
        for (auto& count : rung) {
            count = 0;
        }
    }
    for (auto& bytes : bytes_copied_by_class_) {
        bytes = 0;
    }
    refused_ranges_ = 0;
    refused_distinct_ranges_ = 0;
}

// ---------------------------------------------------------------------------
// Physical page frame store
// ---------------------------------------------------------------------------

XMemPhysicalPageStore::XMemPhysicalPageStore(uint64_t capacity_bytes, XMemSectionOptions options)
    : options_(std::move(options)) {
    // A token of its own, so the pages one store watches are never reported as
    // another store's: two stores in one process share the exception handler
    // and nothing else.
    static std::atomic<uint64_t> next_token{1};
    watch_token_ = next_token.fetch_add(1, std::memory_order_relaxed);
    const uint64_t minimum = static_cast<uint64_t>(kXMemClusterPages) * kXMemPageBytes;
    const uint64_t bytes = std::max(capacity_bytes, minimum);
    uint64_t rounded = 0;
    if (!AlignUpChecked(bytes, kXMemClusterBytes, rounded)) {
        rounded = 0;
    }
    cluster_count_ = static_cast<size_t>(rounded / kXMemClusterBytes);
    if (cluster_count_ == 0) {
        cluster_count_ = 1;  // an unrepresentable capacity still gets one cluster
    }
    capacity_pages_ = cluster_count_ * kXMemClusterPages;
    clusters_.resize(cluster_count_);
    // PFN 0 is the invalid frame and is never handed out. Every other frame of
    // cluster 0 is allocatable, so the advertised capacity and the reachable
    // frames are the same set.
    clusters_[0].used_mask = 1u;
    used_pages_ = 1;
}

XMemPhysicalPageStore::~XMemPhysicalPageStore() {
    for (size_t cluster = 0; cluster < clusters_.size(); ++cluster) {
        ReleaseSectionLocked(cluster);
    }
}

bool XMemPhysicalPageStore::IsAllocated(XMemPfn pfn) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pfn == kXMemInvalidPfn || pfn >= capacity_pages_) {
        return false;
    }
    const size_t cluster = pfn / kXMemClusterPages;
    const uint32_t bit = 1u << (pfn % kXMemClusterPages);
    return (clusters_[cluster].used_mask & bit) != 0;
}

bool XMemPhysicalPageStore::IsClusterAligned(XMemPfn pfn) const {
    return pfn != kXMemInvalidPfn && (pfn % kXMemClusterPages) == 0;
}

Status XMemPhysicalPageStore::AllocateCluster(std::vector<XMemPfn>& out_pfns) {
    out_pfns.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t cluster = 1; cluster < cluster_count_; ++cluster) {
        if (clusters_[cluster].used_mask == 0) {
            clusters_[cluster].used_mask = 0xFFFFFFFFu;
            used_pages_ += kXMemClusterPages;
            out_pfns.reserve(kXMemClusterPages);
            const XMemPfn base = static_cast<XMemPfn>(cluster * kXMemClusterPages);
            for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
                out_pfns.push_back(base + i);
            }
            return Status::Ok();
        }
    }
    return Status::Error(StatusCode::OutOfMemory, "Physical page store has no free 2 MB cluster");
}

Status XMemPhysicalPageStore::AllocatePages(size_t page_count, std::vector<XMemPfn>& out_pfns) {
    out_pfns.clear();
    if (page_count == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Page count must be > 0");
    }
    if (page_count == kXMemClusterPages) {
        // Prefer one contiguous 2 MiB cluster, but fall back to individual
        // frames so every frame the store reports free can be handed out.
        const Status clustered = AllocateCluster(out_pfns);
        if (clustered.ok()) {
            return clustered;
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    out_pfns.reserve(page_count);
    // Cluster 0 is allocatable apart from PFN 0, the invalid frame, so the
    // advertised free count and the reachable frames are the same set.
    for (size_t cluster = 0; cluster < cluster_count_ && out_pfns.size() < page_count; ++cluster) {
        uint32_t mask = clusters_[cluster].used_mask;
        if (mask == 0 || mask == 0xFFFFFFFFu) {
            continue;
        }
        for (uint32_t page = 0; page < kXMemClusterPages && out_pfns.size() < page_count; ++page) {
            const uint32_t bit = 1u << page;
            if ((mask & bit) == 0) {
                mask |= bit;
                clusters_[cluster].used_mask = mask;
                ++used_pages_;
                out_pfns.push_back(static_cast<XMemPfn>(cluster * kXMemClusterPages + page));
            }
        }
    }
    for (size_t cluster = 0; cluster < cluster_count_ && out_pfns.size() < page_count; ++cluster) {
        if (clusters_[cluster].used_mask != 0) {
            continue;
        }
        uint32_t mask = 0;
        for (uint32_t page = 0; page < kXMemClusterPages && out_pfns.size() < page_count; ++page) {
            mask |= 1u << page;
            ++used_pages_;
            out_pfns.push_back(static_cast<XMemPfn>(cluster * kXMemClusterPages + page));
        }
        clusters_[cluster].used_mask = mask;
    }
    if (out_pfns.size() != page_count) {
        // Roll back a partial allocation.
        for (XMemPfn pfn : out_pfns) {
            const size_t cluster = pfn / kXMemClusterPages;
            clusters_[cluster].used_mask &= ~(1u << (pfn % kXMemClusterPages));
            --used_pages_;
        }
        out_pfns.clear();
        return Status::Error(StatusCode::OutOfMemory, "Physical page store is full");
    }
    return Status::Ok();
}

Status XMemPhysicalPageStore::FreePages(const std::vector<XMemPfn>& pfns) {
    std::vector<detail::XMemSectionBacking> to_close;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Validate and clear in one pass so a repeated PFN is caught by the same
        // check as an unallocated one: the first clear makes the second lookup
        // fail. Nothing is counted or freed until every PFN is known good, and a
        // rejected call puts the cleared bits back.
        std::vector<XMemPfn> cleared;
        cleared.reserve(pfns.size());
        for (XMemPfn pfn : pfns) {
            if (pfn == kXMemInvalidPfn || pfn >= capacity_pages_) {
                for (XMemPfn done : cleared) {
                    clusters_[done / kXMemClusterPages].used_mask |= 1u << (done % kXMemClusterPages);
                }
                return Status::Error(StatusCode::InvalidArgument, "PFN is outside the page store");
            }
            const size_t cluster = pfn / kXMemClusterPages;
            const uint32_t bit = 1u << (pfn % kXMemClusterPages);
            if ((clusters_[cluster].used_mask & bit) == 0) {
                for (XMemPfn done : cleared) {
                    clusters_[done / kXMemClusterPages].used_mask |= 1u << (done % kXMemClusterPages);
                }
                return Status::Error(StatusCode::InvalidArgument, "PFN is not allocated or is repeated in this call");
            }
            clusters_[cluster].used_mask &= ~bit;
            cleared.push_back(pfn);
        }
        used_pages_ -= cleared.size();
        for (XMemPfn pfn : cleared) {
            const size_t cluster = pfn / kXMemClusterPages;
            if (clusters_[cluster].used_mask == 0 && clusters_[cluster].section) {
                // Issue #404: a section that emptied is closed off the store
                // lock, on the bounded background release queue.
                detail::XMemSectionBacking backing;
                backing.section = clusters_[cluster].section;
                backing.path = std::move(clusters_[cluster].section_path);
                to_close.push_back(std::move(backing));
                clusters_[cluster].section = nullptr;
                clusters_[cluster].section_path.clear();
            }
        }
    }
    // Issue #404: the section is closed after the store lock is dropped, so the
    // close and the file removal never stall another page operation. It stays
    // synchronous here because a caller that just emptied a cluster relies on
    // the section file being gone when FreePages returns.
    for (detail::XMemSectionBacking& backing : to_close) {
        detail::CloseSectionBacking(backing);
    }
    return Status::Ok();
}

void* XMemPhysicalPageStore::EnsureSectionLocked(size_t cluster) {
    if (cluster >= clusters_.size()) {
        return nullptr;
    }
    if (clusters_[cluster].section) {
        return clusters_[cluster].section;
    }
#if defined(_WIN32)
    detail::XMemSectionBacking backing;
    if (!detail::CreateSectionBacking(static_cast<size_t>(kXMemClusterBytes), options_, backing).ok()) {
        return nullptr;
    }
    clusters_[cluster].section = backing.section;
    clusters_[cluster].section_path = std::move(backing.path);
#else
    void* buffer = std::calloc(1, static_cast<size_t>(kXMemClusterBytes));
    if (!buffer) {
        return nullptr;
    }
    clusters_[cluster].section = buffer;
#endif
    return clusters_[cluster].section;
}

void XMemPhysicalPageStore::ReleaseSectionLocked(size_t cluster) {
    if (cluster >= clusters_.size() || !clusters_[cluster].section) {
        return;
    }
    // A view of the cluster that is still watched is the allocator's to drop:
    // it lets the address go in UnbindPage, which also takes the pages out of
    // the watch. Nothing is forgotten here, because the watch is keyed by
    // address and this cluster's views carry other clusters' pages only by
    // mistake.
#if defined(_WIN32)
    detail::XMemSectionBacking backing;
    backing.section = clusters_[cluster].section;
    backing.path = std::move(clusters_[cluster].section_path);
    detail::CloseSectionBacking(backing);
#else
    std::free(clusters_[cluster].section);
#endif
    clusters_[cluster].section = nullptr;
    clusters_[cluster].section_path.clear();
}

Status XMemPhysicalPageStore::MapPageAtIdentity(XMemPfn pfn, void* address) {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock(mutex_);
    if (map_page_refusals_after_for_test_ != static_cast<size_t>(-1)) {
        if (map_page_refusals_after_for_test_ == 0) {
            map_page_refusals_after_for_test_ = static_cast<size_t>(-1);
            return Status::Error(StatusCode::DeviceError,
                                 "MapViewOfFile3 at the identity address refused by the test hook");
        }
        --map_page_refusals_after_for_test_;
    }
    if (pfn == kXMemInvalidPfn || pfn >= capacity_pages_) {
        return Status::Error(StatusCode::InvalidArgument, "PFN is outside the page store");
    }
    void* section = EnsureSectionLocked(pfn / kXMemClusterPages);
    if (!section) {
        return Status::Error(StatusCode::OutOfMemory, "Physical page section is unavailable");
    }
    const uint64_t offset = static_cast<uint64_t>(pfn % kXMemClusterPages) * kXMemPageBytes;
    void* view = nullptr;
    {
        MemoryStallTimer timer(MemoryStallKind::Map);
        view = MappingApi().map_view3(static_cast<HANDLE>(section), GetCurrentProcess(), address, offset,
                                      kXMemPageBytes, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
    }
    if (view != address) {
        return Status::Error(StatusCode::DeviceError, "MapViewOfFile3 failed at the identity address");
    }
    WatchViewLocked(pfn, address);
    return Status::Ok();
#else
    (void)pfn;
    (void)address;
    return Status::Error(StatusCode::NotImplemented, "Exact identity mapping needs Windows");
#endif
}

Status XMemPhysicalPageStore::MapClusterAtIdentity(XMemPfn base_pfn, void* address) {
    return MapClusterAtIdentityInternal(base_pfn, address, true);
}

Status XMemPhysicalPageStore::MapClusterAtIdentityWithoutWatch(XMemPfn base_pfn, void* address) {
    return MapClusterAtIdentityInternal(base_pfn, address, false);
}

Status XMemPhysicalPageStore::MapClusterAtIdentityInternal(XMemPfn base_pfn, void* address,
                                                          bool watch) {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock(mutex_);
    if (base_pfn == kXMemInvalidPfn || base_pfn % kXMemClusterPages != 0 ||
        static_cast<uint64_t>(base_pfn) + kXMemClusterPages > capacity_pages_) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A 2 MiB view needs a cluster-aligned base PFN");
    }
    if (!address || reinterpret_cast<uintptr_t>(address) % kXMemClusterBytes != 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A 2 MiB view needs a 2 MiB aligned address");
    }
    const size_t cluster = base_pfn / kXMemClusterPages;
    void* section = EnsureSectionLocked(cluster);
    if (!section) {
        return Status::Error(StatusCode::OutOfMemory, "Physical page section is unavailable");
    }
    void* view = nullptr;
    {
        MemoryStallTimer timer(MemoryStallKind::Map);
        view = MappingApi().map_view3(static_cast<HANDLE>(section), GetCurrentProcess(), address, 0,
                                      static_cast<SIZE_T>(kXMemClusterBytes),
                                      MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
    }
    if (view != address) {
        return Status::Error(StatusCode::DeviceError,
                             "MapViewOfFile3 failed at the 2 MiB identity address");
    }
    if (watch) {
        for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
            WatchViewLocked(base_pfn + i,
                            static_cast<uint8_t*>(address) + static_cast<size_t>(i) * kXMemPageBytes);
        }
    }
    return Status::Ok();
#else
    (void)base_pfn;
    (void)address;
    (void)watch;
    return Status::Error(StatusCode::NotImplemented, "Exact identity mapping needs Windows");
#endif
}

Status XMemPhysicalPageStore::CopyToFromStore(bool to_store, XMemPfn pfn, void* buffer, size_t bytes) {
    // The store lock is held for the whole copy: the cluster backing store
    // cannot be released while a thread is still reading or writing it, and a
    // concurrent FreePages of the last page of the cluster waits until the
    // copy is done.
    std::lock_guard<std::mutex> lock(mutex_);
    if (to_store && refuse_copies_to_store_for_test_) {
        return Status::Error(StatusCode::DeviceError,
                            "Page copy into the store is refused by the test hook");
    }
    if (pfn == kXMemInvalidPfn || pfn >= capacity_pages_) {
        return Status::Error(StatusCode::InvalidArgument, "PFN is outside the page store");
    }
    if (bytes > kXMemPageBytes) {
        return Status::Error(StatusCode::InvalidArgument, "A page copy cannot cross a 64 KB frame");
    }
    const size_t cluster = pfn / kXMemClusterPages;
    void* section = EnsureSectionLocked(cluster);
    if (!section) {
        return Status::Error(StatusCode::OutOfMemory, "Physical page store backing is unavailable");
    }
    const size_t page_in_cluster = pfn % kXMemClusterPages;
    const size_t offset = page_in_cluster * kXMemPageBytes;
#if defined(_WIN32)
    const DWORD hi = static_cast<DWORD>((static_cast<uint64_t>(offset) >> 32) & 0xFFFFFFFFu);
    const DWORD lo = static_cast<DWORD>(offset & 0xFFFFFFFFu);
    void* view = nullptr;
    {
        MemoryStallTimer timer(MemoryStallKind::Map);
        view = MapViewOfFile(static_cast<HANDLE>(section),
                             to_store ? FILE_MAP_WRITE : FILE_MAP_READ, hi, lo, bytes);
    }
    if (!view) {
        return Status::Error(StatusCode::DeviceError, "MapViewOfFile failed for a page copy");
    }
    if (to_store) {
        std::memcpy(view, buffer, bytes);
    } else {
        std::memcpy(buffer, view, bytes);
    }
    UnmapViewOfFile(view);
#else
    auto* base = static_cast<uint8_t*>(section);
    if (to_store) {
        std::memcpy(base + offset, buffer, bytes);
    } else {
        std::memcpy(buffer, base + offset, bytes);
    }
#endif
    return Status::Ok();
}

Status XMemPhysicalPageStore::CopyPageFromStore(XMemPfn pfn, void* dst, size_t bytes) {
    return CopyToFromStore(false, pfn, dst, bytes);
}

Status XMemPhysicalPageStore::CopyPageToStore(XMemPfn pfn, const void* src, size_t bytes) {
    return CopyToFromStore(true, pfn, const_cast<void*>(src), bytes);
}

void XMemPhysicalPageStore::SetRefuseCopiesToStoreForTest(bool refuse) {
    std::lock_guard<std::mutex> lock(mutex_);
    refuse_copies_to_store_for_test_ = refuse;
}

void XMemPhysicalPageStore::SetRefuseMapPageAtIdentityAfterForTest(size_t successful_maps) {
    std::lock_guard<std::mutex> lock(mutex_);
    map_page_refusals_after_for_test_ = successful_maps;
}

Status XMemPhysicalPageStore::RemapPageAtIdentity(XMemPfn pfn, void* address) {
#if defined(_WIN32)
    if (!address) {
        return Status::Error(StatusCode::InvalidArgument, "A remap needs an address");
    }
    // The watch holds the page read-only and re-arms it on the next ask, so it
    // is let go before the view it belongs to is replaced. The unmap is
    // best-effort: an address that holds no view is a plain placeholder, and
    // the call refuses with nothing to preserve; a live view that cannot be
    // dropped fails the remap below, which is the answer the caller needs.
    ForgetDirtyWatch(address, static_cast<size_t>(kXMemPageBytes));
    MappingApi().unmap_view2(GetCurrentProcess(), address, MEM_PRESERVE_PLACEHOLDER);
    return MapPageAtIdentity(pfn, address);
#else
    (void)pfn;
    (void)address;
    return Status::Error(StatusCode::NotImplemented, "Exact identity mapping needs Windows");
#endif
}

size_t XMemPhysicalPageStore::UsedPageCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return used_pages_;
}

size_t XMemPhysicalPageStore::FreePageCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return capacity_pages_ - used_pages_;
}

size_t XMemPhysicalPageStore::ClusterCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cluster_count_;
}

// ---------------------------------------------------------------------------
// Where the clusters live and which pages were written
// ---------------------------------------------------------------------------

const char* XMemPhysicalPageStore::SectionBackingName() const noexcept {
    return XMemSectionBackingName(options_);
}

size_t XMemPhysicalPageStore::FileBackedSectionCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t live = 0;
    for (const Cluster& cluster : clusters_) {
        if (cluster.section && !cluster.section_path.empty()) {
            ++live;
        }
    }
    return live;
}

std::string XMemPhysicalPageStore::SectionPath(XMemPfn pfn) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pfn == kXMemInvalidPfn || pfn >= capacity_pages_) {
        return std::string();
    }
    const size_t cluster = pfn / kXMemClusterPages;
    return clusters_[cluster].section_path;
}

void XMemPhysicalPageStore::WatchViewLocked(XMemPfn pfn, void* address) {
    if (!options_.dirty_page_tracking || !address) {
        return;
    }
    // A watch that cannot be installed is not a failed mapping: the title
    // still reads and writes the page, and the caller sees the page it wrote
    // in no dirty answer. The counters say the watch did not take.
    (void)XMemDirtyPageWatch::Instance().Watch(address, static_cast<size_t>(kXMemPageBytes),
                                               watch_token_, pfn);
}

Status XMemPhysicalPageStore::WatchView(XMemPfn pfn, void* address) {
    if (!options_.dirty_page_tracking) {
        return Status::Error(StatusCode::NotImplemented,
                             "The store was made without the dirty-page watch");
    }
    if (pfn == kXMemInvalidPfn || pfn >= capacity_pages_ || !address) {
        return Status::Error(StatusCode::InvalidArgument, "A watched view needs a frame and an address");
    }
    return XMemDirtyPageWatch::Instance().Watch(address, static_cast<size_t>(kXMemPageBytes),
                                                watch_token_, pfn);
}

void XMemPhysicalPageStore::ForgetDirtyWatch(void* address, size_t bytes) noexcept {
    if (!options_.dirty_page_tracking) {
        return;
    }
    XMemDirtyPageWatch::Instance().Unwatch(address, bytes);
}

void XMemPhysicalPageStore::SuspendDirtyWatch(
    void* address, size_t bytes, std::vector<XMemDirtyWatchSavedPage>& out_saved) noexcept {
    if (!options_.dirty_page_tracking) {
        return;
    }
    XMemDirtyPageWatch::Instance().SuspendWatchUnderToken(address, bytes, watch_token_, out_saved);
}

void XMemPhysicalPageStore::RestoreDirtyWatch(
    const std::vector<XMemDirtyWatchSavedPage>& saved) noexcept {
    if (!options_.dirty_page_tracking) {
        return;
    }
    XMemDirtyPageWatch::Instance().RestoreWatch(saved, watch_token_);
}

void XMemPhysicalPageStore::RestoreDirtyWatchBits(
    const std::vector<XMemDirtyWatchSavedPage>& saved) noexcept {
    if (!options_.dirty_page_tracking) {
        return;
    }
    XMemDirtyPageWatch::Instance().RestoreDirtyBits(saved, watch_token_);
}

size_t XMemPhysicalPageStore::WatchedPageCount() const {
    if (!options_.dirty_page_tracking) {
        return 0;
    }
    return XMemDirtyPageWatch::Instance().WatchedPageCountFor(watch_token_);
}

uint64_t XMemPhysicalPageStore::DirtyFaultCount() const {
    if (!options_.dirty_page_tracking) {
        return 0;
    }
    return XMemDirtyPageWatch::Instance().HandledFaultCount();
}

Status XMemPhysicalPageStore::TakeDirtyPages(std::vector<XMemPfn>& out_pfns) {
    out_pfns.clear();
    if (!options_.dirty_page_tracking) {
        return Status::Error(StatusCode::NotImplemented,
                             "The store was made without the dirty-page watch");
    }
    return XMemDirtyPageWatch::Instance().TakeDirty(watch_token_, out_pfns);
}

// ---------------------------------------------------------------------------
// Rollback decision
// ---------------------------------------------------------------------------

namespace detail {

std::vector<XMemPfn> FramesToFree(const std::vector<XMemFrameOutcome>& outcomes) {
    // Decided over the whole list, conservatively: one occurrence that says
    // "keep allocated" keeps the PFN out of the batch, whatever the other
    // occurrences say. A batch the store rejects as a whole would lose the
    // never-bound frames with it, so a duplicate is resolved here, locally,
    // instead of being handed to the store.
    std::set<XMemPfn> may_free;
    std::set<XMemPfn> must_keep;
    for (const XMemFrameOutcome& outcome : outcomes) {
        if (outcome.pfn == kXMemInvalidPfn) {
            continue;
        }
        const bool frees =
            outcome.owned && !outcome.keep_allocated && (!outcome.bound || outcome.unbound);
        if (frees) {
            may_free.insert(outcome.pfn);
        } else {
            // A frame the allocator does not own, one whose platform view may
            // still be mapped at the address it was bound to, or one another
            // live view or a retained frame table entry still holds.
            must_keep.insert(outcome.pfn);
        }
    }

    std::vector<XMemPfn> to_free;
    to_free.reserve(may_free.size());
    std::set<XMemPfn> emitted;
    for (const XMemFrameOutcome& outcome : outcomes) {
        // Input order is what the caller sees; the batch itself is unordered.
        if (may_free.find(outcome.pfn) == may_free.end()) {
            continue;
        }
        if (must_keep.find(outcome.pfn) != must_keep.end()) {
            continue;
        }
        if (!emitted.insert(outcome.pfn).second) {
            continue;
        }
        to_free.push_back(outcome.pfn);
    }
    return to_free;
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Virtual allocator
// ---------------------------------------------------------------------------

XMemVirtualAllocator::XMemVirtualAllocator(XMemPhysicalPageStore& store, XMemMetrics& metrics)
    : store_(store), metrics_(metrics) {}

XMemVirtualAllocator::~XMemVirtualAllocator() {
    // Order matters for the invariant at the top of the header. The page views
    // and their reservations go first, and the owned frames return to the store
    // afterwards: freeing first would leave every owned frame in the store while
    // a platform view of it was still mapped at its address. The frames' backing
    // is the cluster store rather than the reservation, so freeing last is safe,
    // and store_ is a member that outlives this body, so the store is still
    // alive when FreePages runs.
    //
    // A page whose platform view the host refused to drop keeps its frame
    // allocated, the same rule the rest of the engine follows: the frame is
    // retained and never reissued, because a second address must not alias it.
    //
    // Before a fallback view is dropped, its private page is the only copy of
    // the frame's bytes, so it is copied back through the same CopyPageToStore
    // path UnbindPage uses. An exact view maps the store's own section, so the
    // store already holds its bytes and no copy is made. A page already unbound
    // is not in pages_ and is never copied twice. A refused copy is recorded in
    // XMemMetrics, the view is still dropped, and nothing retries the copy. The
    // destructor adds no new lifetime requirement: it assumes the store outlives
    // the allocator, the same requirement DropPageView and FreePages already
    // have.
    std::vector<detail::XMemFrameOutcome> outcomes;
    outcomes.reserve(pages_.size());
    // Issue #937: drop every 2 MiB cluster view once, as a whole.
    std::vector<uintptr_t> cluster_bases;
    cluster_bases.reserve(cluster_views_.size());
    for (const auto& entry : cluster_views_) {
        cluster_bases.push_back(entry.first);
    }
    for (uintptr_t cluster_base : cluster_bases) {
        (void)UnbindWholeCluster(cluster_base, outcomes, true);
    }
    for (const auto& page : pages_) {
        const uintptr_t address = page.first;
        const Binding binding = page.second;
        if (binding.cluster_view) {
            continue;  // already dropped with its whole cluster view above
        }
        auto frame_it = frames_.find(binding.pfn);
        const bool owned = frame_it != frames_.end() && frame_it->second.owned;
        auto backing_it = shared_backings_.find(binding.pfn);
        bool last_shared_view = false;
        if (!binding.exact_view && binding.pfn != kXMemInvalidPfn) {
            last_shared_view = backing_it == shared_backings_.end() ||
                               backing_it->second.view_count <= 1;
            // Leave the watch before reading the page back, the same order
            // UnbindPage follows; DropPageView also forgets it before the view
            // goes, which is a safe no-op for an address already unwatched.
            store_.ForgetDirtyWatch(reinterpret_cast<void*>(address),
                                    static_cast<size_t>(kXMemPageBytes));
            if (last_shared_view) {
                // The shared backing page holds every alias's writes; copy it
                // back once, when the last view of the frame goes.
                try {
                    const Status copied = store_.CopyPageToStore(
                        binding.pfn, reinterpret_cast<const void*>(address), kXMemPageBytes);
                    if (copied.ok()) {
                        metrics_.RecordCopiedBytes(kXMemPageBytes);
                    } else {
                        metrics_.RecordFailedCopy();
                    }
                } catch (...) {
                    metrics_.RecordFailedCopy();
                }
            }
        }
        detail::XMemFrameOutcome outcome;
        outcome.pfn = binding.pfn;
        outcome.owned = owned;
        outcome.bound = true;
        outcome.unbound = DropPageView(address, binding.exact_view);
        if (!binding.exact_view && binding.pfn != kXMemInvalidPfn &&
            backing_it != shared_backings_.end()) {
            if (backing_it->second.view_count > 0) {
                --backing_it->second.view_count;
            }
            if (backing_it->second.view_count == 0) {
                CloseSharedBacking(backing_it->second);
                shared_backings_.erase(backing_it);
                metrics_.RecordSharedBackingPageReleased();
            }
        }
        DropFrameAlias(binding.pfn);
        outcomes.push_back(outcome);
    }
    for (auto& entry : shared_backings_) {
        CloseSharedBacking(entry.second);
    }
    shared_backings_.clear();
    cluster_views_.clear();

    for (const auto& entry : regions_) {
        const uintptr_t base = entry.second.base;
        const size_t size = entry.second.size;
        const bool exact = entry.second.exact;
#if defined(_WIN32)
        const uintptr_t placeholder_step =
            entry.second.cluster_view ? static_cast<uintptr_t>(kXMemClusterBytes)
                                      : static_cast<uintptr_t>(kGranularity);
        if (exact) {
            for (uintptr_t p = base; p < base + size; p += placeholder_step) {
                if (entry.second.cluster_view &&
                    split_cluster_placeholders_.find(p) != split_cluster_placeholders_.end()) {
                    for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
                        ReleasePlaceholder(p + static_cast<uintptr_t>(i) * kXMemPageBytes);
                    }
                } else {
                    ReleasePlaceholder(p);
                }
            }
        } else {
            for (uintptr_t p = base; p < base + size; p += kGranularity) {
                VirtualFree(reinterpret_cast<void*>(p), 0, MEM_RELEASE);
            }
        }
#else
        (void)exact;
        munmap(reinterpret_cast<void*>(base), size);
#endif
    }
    // Issue #1013: the split-cluster bases are what the region walk above
    // reads to release a demoted 2 MiB cluster as its 32 64 KiB placeholders,
    // so the table is cleared after the walk and not before it. Clearing it
    // first made the lookup miss every time and leaked the 31 placeholders of
    // every partially unmapped cluster.
    split_cluster_placeholders_.clear();

    MarkLingeringFrames(outcomes);
    const std::vector<XMemPfn> to_free = detail::FramesToFree(outcomes);
    if (!to_free.empty()) {
        // A destructor cannot report a failure and nothing is left to retry, so a
        // frame the store refuses to take back simply stays allocated. That is
        // the conservative direction: the frame is retained, never reissued.
        (void)store_.FreePages(to_free);
    }
    // Issue #697: the views and reservations above left the address space, so
    // any region answer cached for them is stale.
    InvalidateHostPermissionCache();

    pages_.clear();
    frames_.clear();
    regions_.clear();
}

bool XMemVirtualAllocator::DropPageView(uintptr_t address, bool exact_view) noexcept {
    // The watch holds the page read-only and re-arms it on the next ask, so it
    // is let go before the view it belongs to is: an address that no longer
    // holds the frame must not be re-protected for it.
    store_.ForgetDirtyWatch(reinterpret_cast<void*>(address), static_cast<size_t>(kXMemPageBytes));
#if defined(_WIN32)
    if (exact_view) {
        return MappingApi().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(address),
                                        MEM_PRESERVE_PLACEHOLDER) != FALSE;
    }
    // Issue #937: a fallback view is the frame's shared backing page. Drop the
    // view and restore the page's own reservation for a later bind.
    return UnmapSharedPageAt(address);
#else
    // The copy fallback maps the frame's shared backing page at the identity
    // address; restore the PROT_NONE reservation placeholder at the address.
    (void)exact_view;
    return UnmapSharedPageAt(address);
#endif
}

bool XMemVirtualAllocator::ExactHostVaSupported() noexcept {
    if (g_force_copy_fallback_for_test.load(std::memory_order_relaxed)) {
        return false;
    }
#if defined(_WIN32)
    return MappingApi().exact();
#else
    return false;
#endif
}

bool XMemVirtualAllocator::TwoMiBViewSupported() noexcept {
    // One 2 MiB placeholder and one 2 MiB MapViewOfFile3 need the same exact
    // mapping API set; a fallback host keeps the 64 KiB path.
    return ExactHostVaSupported();
}

void XMemVirtualAllocator::SetForceCopyFallbackForTest(bool force) noexcept {
    g_force_copy_fallback_for_test.store(force, std::memory_order_relaxed);
}

const char* XMemVirtualAllocator::MappingModeName() noexcept {
    return ExactHostVaSupported() ? "exact-host-va" : "identity-copy-fallback";
}

Status XMemVirtualAllocator::DescribeSpan(uintptr_t base, size_t bytes,
                                          std::vector<XMemSpanPage>& out) {
    out.clear();
    if (base % kXMemPageBytes != 0 || bytes == 0 || bytes % kXMemPageBytes != 0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A span is a non-zero run of 64 KiB pages at a 64 KiB address");
    }
    if (bytes > std::numeric_limits<uintptr_t>::max() - base) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The span wraps past the top of the address space");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    // Issue #1013: a span committed at 2 MiB page size is backed by one whole
    // 2 MiB cluster view whose 32 pages are bound as cluster_view pages. A
    // span is answered one 64 KiB page per entry and a section promotion swaps
    // each page's view with its own 64 KiB placeholder, which a single 2 MiB
    // view cannot give per page, so a cluster view the span touches is
    // expanded into its 32 individual 64 KiB views first. A cluster view that
    // cannot be expanded leaves the span undescribed and the cluster view as
    // it was, because DemoteClusterView rolls a refused split back whole.
    for (uintptr_t va = base; va < base + bytes; va += kXMemPageBytes) {
        auto it = pages_.find(va);
        if (it == pages_.end() || !it->second.cluster_view) {
            continue;
        }
        const uintptr_t cluster_base = it->second.cluster_base;
        // kXMemClusterPages as the skipped page: no page of the cluster is
        // being unbound here, all 32 are expanded.
        const Status expanded = DemoteClusterView(cluster_base, kXMemClusterPages);
        if (!expanded.ok()) {
            out.clear();
            return expanded;
        }
    }
    const uintptr_t end = base + bytes;
    for (uintptr_t va = base; va < end; va += kXMemPageBytes) {
        auto it = pages_.find(va);
        if (it == pages_.end() || !it->second.exact_view ||
            it->second.pfn == kXMemInvalidPfn) {
            out.clear();
            return Status::Error(StatusCode::NotFound,
                                 "A page of the span is not an exact 64 KiB view of a valid frame");
        }
        XMemSpanPage page;
        page.va = va;
        page.pfn = it->second.pfn;
        out.push_back(page);
    }
    return Status::Ok();
}

uintptr_t XMemVirtualAllocator::ChooseFreeVa(size_t size, uint64_t alignment) const {
    // The candidate is aligned to the page size of the reservation that is
    // being placed, not only to the 64 KiB granularity: Commit requires the
    // address to be aligned to the page size it is asked for, so an allocator
    // that handed out a 2 MiB reservation at a 64 KiB aligned address would
    // hand out a range it refuses to commit.
    //
    // Issue #1013: both the rounded candidate and the range it starts are
    // checked against the top of the address space, and 0 is returned when
    // either one wraps. Reserve reads 0 as "no address is free" and refuses
    // the request; an unchecked wrap would have returned a low address that
    // overlaps a live reservation or sits below next_va_.
    uintptr_t candidate = 0;
    if (!AlignUpRangeChecked(next_va_, alignment, size, candidate)) {
        return 0;
    }
    while (true) {
        bool overlaps = false;
        for (const auto& [base, region] : regions_) {
            const uintptr_t end = base + region.size;
            if (candidate < end && base < candidate + size) {
                overlaps = true;
                if (!AlignUpRangeChecked(end, alignment, size, candidate)) {
                    return 0;
                }
                break;
            }
        }
        if (!overlaps) {
            return candidate;
        }
    }
}

const XMemVirtualAllocator::Region* XMemVirtualAllocator::FindRegion(uintptr_t address) const {
    auto it = regions_.upper_bound(address);
    if (it == regions_.begin()) {
        return nullptr;
    }
    --it;
    if (address >= it->second.base && address < it->second.base + it->second.size) {
        return &it->second;
    }
    return nullptr;
}

Status XMemVirtualAllocator::Reserve(void* hint, size_t size, XMemPageSize page_size, void** out_va) {
    if (!out_va || size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Reserve needs an output and a size");
    }
    *out_va = nullptr;
    const uint64_t alignment = std::max<uint64_t>(kGranularity, static_cast<uint64_t>(page_size));
    uint64_t aligned = 0;
    if (!AlignUpChecked(static_cast<uint64_t>(size), alignment, aligned)) {
        return Status::Error(StatusCode::InvalidArgument, "Reserve size overflows the address space");
    }
    const size_t aligned_size = static_cast<size_t>(aligned);
    const bool exact = ExactHostVaSupported();

    if (hint) {
        const uintptr_t requested = reinterpret_cast<uintptr_t>(hint);
        // A hint is a request for that exact address. Rounding it up would
        // hand the title a different address than the one it asked for, so
        // an unaligned hint is refused here and never shifted.
        if (requested % alignment != 0) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Reservation hint is not aligned to the page size");
        }
        if (requested > std::numeric_limits<uintptr_t>::max() - aligned_size) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "Reservation hint plus size overflows the address space");
        }
    }

    TimedMutexLock lock(mutex_, MemoryStallKind::LockWait);
    ScopedOpTimer timer(metrics_, XMemPageOp::Reserve);

    const bool cluster_view = exact && page_size == XMemPageSize::Page2MB;

    auto place = [&](uintptr_t base) {
        Region region{};
        region.base = base;
        region.size = aligned_size;
        region.page_size = page_size;
        region.exact = exact;
        region.cluster_view = cluster_view;
        regions_[base] = region;
        if (!hint) {
            next_va_ = base + aligned_size;
        }
        *out_va = reinterpret_cast<void*>(base);
        InvalidateHostPermissionCache();
        return Status::Ok();
    };

    for (int attempt = 0; attempt < 8; ++attempt) {
        uintptr_t base = 0;
        if (hint) {
            base = reinterpret_cast<uintptr_t>(hint);
            for (const auto& [other_base, region] : regions_) {
                if (base < other_base + region.size && other_base < base + aligned_size) {
                    return Status::Error(StatusCode::InvalidArgument, "Reservation overlaps an existing range");
                }
            }
        } else {
            base = ChooseFreeVa(aligned_size, alignment);
            if (base == 0) {
                // Issue #1013: the free-range search refused because the next
                // aligned candidate, or the range at it, would wrap past the
                // top of the address space.
                return Status::Error(StatusCode::InvalidArgument,
                                     "No address below the top of the address space is free for the reservation");
            }
        }

        bool ok = true;
        if (exact) {
            // Issue #937: a Page2MB reservation takes one 2 MiB placeholder per
            // cluster where the host supports the single 2 MiB view; every
            // other reservation keeps the 64 KiB placeholders.
            const size_t step = cluster_view ? static_cast<size_t>(kXMemClusterBytes)
                                             : static_cast<size_t>(kGranularity);
            size_t reserved = 0;
            for (; reserved < aligned_size; reserved += step) {
                if (!ReservePlaceholder(base + reserved, step)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                for (size_t p = 0; p < reserved; p += step) {
                    ReleasePlaceholder(base + p);
                }
            }
        } else {
#if defined(_WIN32)
            // Issue #937: a fallback page may become a shared section view, so
            // each 64 KiB page is its own reservation that the view can replace.
            size_t reserved = 0;
            for (; reserved < aligned_size; reserved += kGranularity) {
                void* got = VirtualAlloc(reinterpret_cast<void*>(base + reserved), kGranularity,
                                         MEM_RESERVE, PAGE_NOACCESS);
                if (got == nullptr || reinterpret_cast<uintptr_t>(got) != base + reserved) {
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                for (size_t p = 0; p < reserved; p += kGranularity) {
                    VirtualFree(reinterpret_cast<void*>(base + p), 0, MEM_RELEASE);
                }
            }
#else
            // MAP_FIXED_NOREPLACE places the mapping at base or fails with
            // EEXIST when the range is already in use; without a hint the
            // address is not advisory, so the copy fallback can rely on it.
            void* got = mmap(reinterpret_cast<void*>(base), aligned_size, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS
#if defined(MAP_FIXED_NOREPLACE)
                                 | MAP_FIXED_NOREPLACE
#endif
                             ,
                             -1, 0);
            ok = got != MAP_FAILED && reinterpret_cast<uintptr_t>(got) == base;
            if (got != MAP_FAILED && !ok) {
                munmap(got, aligned_size);
            }
#endif
        }

        if (!ok) {
            if (hint) {
                return Status::Error(StatusCode::OutOfMemory, "Could not reserve the requested identity range");
            }
            next_va_ = base + aligned_size;
            continue;
        }

        return place(base);
    }
#if !defined(_WIN32)
    // Issue #806: the fixed arena base is only a candidate. When it is blocked
    // for the whole retry window (a sanitizer shadow, for example), a hintless
    // reservation still has to succeed at an address the host accepts.
    if (!hint) {
        uintptr_t base = 0;
        if (ReserveHostChosenAligned(aligned_size, alignment, &base)) {
            return place(base);
        }
    }
#endif
    return Status::Error(StatusCode::OutOfMemory, "Could not reserve an identity range");
}

void XMemVirtualAllocator::CloseSharedBacking(SharedBacking& backing) noexcept {
#if defined(_WIN32)
    CloseSharedPageSection(backing.section);
    backing.section = nullptr;
#else
    CloseSharedPageFd(backing.fd);
    backing.fd = -1;
#endif
}

Status XMemVirtualAllocator::BindFallbackPage(uintptr_t address, XMemPfn pfn) {
    // Issue #937: all aliases of a fallback frame map one shared backing page
    // keyed by PFN. The first bind creates it and seeds it from the store; a
    // later alias maps the same page and copies nothing.
    auto it = shared_backings_.find(pfn);
    bool created = false;
    if (it == shared_backings_.end()) {
        SharedBacking backing{};
#if defined(_WIN32)
        backing.section = CreateSharedPageSection();
        if (!backing.section) {
            return Status::Error(StatusCode::OutOfMemory,
                                 "A shared fallback backing page could not be created");
        }
#else
        backing.fd = CreateSharedPageFd();
        if (backing.fd < 0) {
            return Status::Error(StatusCode::OutOfMemory,
                                 "A shared fallback backing page could not be created");
        }
#endif
        it = shared_backings_.emplace(pfn, backing).first;
        created = true;
    }
#if defined(_WIN32)
    const bool mapped = MapSharedPageAt(it->second.section, address);
#else
    const bool mapped = MapSharedPageAt(it->second.fd, address);
#endif
    if (!mapped) {
        if (created) {
            CloseSharedBacking(it->second);
            shared_backings_.erase(it);
        }
        return Status::Error(StatusCode::DeviceError,
                             "The shared fallback backing page could not be mapped at the identity address");
    }
    if (created) {
        const Status copied = store_.CopyPageFromStore(pfn, reinterpret_cast<void*>(address), kXMemPageBytes);
        if (!copied.ok()) {
            (void)UnmapSharedPageAt(address);
            CloseSharedBacking(it->second);
            shared_backings_.erase(it);
            return copied;
        }
        metrics_.RecordCopiedBytes(kXMemPageBytes);
        metrics_.RecordSharedBackingPageCreated();
    }
    ++it->second.view_count;
    // The shared page is the frame's only copy while it is mapped, so a write
    // through it is a write to the frame: it goes under the same watch the
    // section views use.
    (void)store_.WatchView(pfn, reinterpret_cast<void*>(address));
    return Status::Ok();
}

Status XMemVirtualAllocator::BindPage(uintptr_t address, XMemPfn pfn, bool exact, bool owned) {
    if (!store_.IsAllocated(pfn)) {
        return Status::Error(StatusCode::InvalidArgument, "PFN is not allocated");
    }
    if (pages_.find(address) != pages_.end()) {
        return Status::Error(StatusCode::InvalidArgument, "Address is already mapped");
    }
    // A frame may be bound at more than one address. Each bind adds a view and
    // one alias to the frame's count; the views share the frame's pages on the
    // exact path, and on the fallback path every alias maps the frame's one
    // shared backing page, so a write through one is visible through every
    // other on both paths.
    if (exact) {
        const Status mapped = store_.MapPageAtIdentity(pfn, reinterpret_cast<void*>(address));
        if (!mapped.ok()) {
            return mapped;
        }
    } else {
        const Status mapped = BindFallbackPage(address, pfn);
        if (!mapped.ok()) {
            return mapped;
        }
    }
    Binding binding{};
    binding.pfn = pfn;
    binding.exact_view = exact;
    pages_[address] = binding;
    auto frame_it = frames_.find(pfn);
    if (frame_it == frames_.end()) {
        FrameAliases frame{};
        frame.alias_count = 1;
        frame.owned = owned;
        frames_[pfn] = frame;
        metrics_.RecordFrameAlias(1);
    } else {
        // Ownership belongs to the frame: a view bound over a committed frame
        // does not take that ownership away.
        frame_it->second.owned = frame_it->second.owned || owned;
        ++frame_it->second.alias_count;
        metrics_.RecordFrameAlias(frame_it->second.alias_count);
    }
    InvalidateHostPermissionCache();
    return Status::Ok();
}

size_t XMemVirtualAllocator::DropFrameAlias(XMemPfn pfn) {
    auto it = frames_.find(pfn);
    if (it == frames_.end()) {
        return 0;
    }
    if (it->second.alias_count > 1) {
        --it->second.alias_count;
        metrics_.RecordFrameAliasReleased(it->second.alias_count);
        return it->second.alias_count;
    }
    // The last view went. A frame whose platform unbind failed keeps its record
    // with no views left, so the frame is never handed back to the store and the
    // frame table still knows it is retained.
    if (it->second.retained) {
        it->second.alias_count = 0;
        metrics_.RecordFrameAliasReleased(0);
        return 0;
    }
    frames_.erase(it);
    metrics_.RecordFrameAliasReleased(0);
    return 0;
}

void XMemVirtualAllocator::MarkLingeringFrames(
    std::vector<detail::XMemFrameOutcome>& outcomes) const {
    for (detail::XMemFrameOutcome& outcome : outcomes) {
        if (outcome.pfn == kXMemInvalidPfn) {
            continue;
        }
        // A frame still in the table has another live view, or is retained
        // because a platform unbind failed: the store must not take it back.
        if (frames_.find(outcome.pfn) != frames_.end()) {
            outcome.keep_allocated = true;
        }
    }
}

Status XMemVirtualAllocator::BindClusterView(uintptr_t address, XMemPfn base_pfn, bool owned) {
    if (base_pfn == kXMemInvalidPfn || base_pfn % kXMemClusterPages != 0) {
        return Status::Error(StatusCode::InvalidArgument, "A 2 MiB view needs a cluster-aligned base PFN");
    }
    for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
        if (!store_.IsAllocated(base_pfn + i)) {
            return Status::Error(StatusCode::InvalidArgument, "A 2 MiB cluster frame is not allocated");
        }
        if (pages_.find(address + static_cast<uintptr_t>(i) * kXMemPageBytes) != pages_.end()) {
            return Status::Error(StatusCode::InvalidArgument, "Cluster view address is already mapped");
        }
    }
    const Status mapped = store_.MapClusterAtIdentity(base_pfn, reinterpret_cast<void*>(address));
    if (!mapped.ok()) {
        return mapped;
    }
    ClusterView view{};
    view.base_pfn = base_pfn;
    cluster_views_[address] = view;
    metrics_.RecordTwoMiBViewCreated();
    for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
        const uintptr_t page = address + static_cast<uintptr_t>(i) * kXMemPageBytes;
        const XMemPfn pfn = base_pfn + i;
        Binding binding{};
        binding.pfn = pfn;
        binding.exact_view = true;
        binding.cluster_view = true;
        binding.cluster_base = address;
        pages_[page] = binding;
        auto frame_it = frames_.find(pfn);
        if (frame_it == frames_.end()) {
            FrameAliases frame{};
            frame.alias_count = 1;
            frame.owned = owned;
            frames_[pfn] = frame;
            metrics_.RecordFrameAlias(1);
        } else {
            frame_it->second.owned = frame_it->second.owned || owned;
            ++frame_it->second.alias_count;
            metrics_.RecordFrameAlias(frame_it->second.alias_count);
        }
    }
    InvalidateHostPermissionCache();
    return Status::Ok();
}

Status XMemVirtualAllocator::DemoteClusterView(uintptr_t cluster_base, uint32_t skip_page) {
#if defined(_WIN32)
    auto cv_it = cluster_views_.find(cluster_base);
    if (cv_it == cluster_views_.end()) {
        return Status::Error(StatusCode::NotFound, "The 2 MiB cluster view is not tracked");
    }
    const XMemPfn base_pfn = cv_it->second.base_pfn;
    // Issue #1065: the watches the cluster view holds are suspended, not just
    // forgotten, so every failure path that puts the cluster view back re-arms
    // exactly the pages that were watched, with the dirty pages still pending.
    std::vector<XMemDirtyWatchSavedPage> suspended_watches;
    for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
        store_.SuspendDirtyWatch(
            reinterpret_cast<void*>(cluster_base + static_cast<uintptr_t>(i) * kXMemPageBytes),
            static_cast<size_t>(kXMemPageBytes), suspended_watches);
    }
    if (!MappingApi().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(cluster_base),
                                 MEM_PRESERVE_PLACEHOLDER)) {
        // The cluster view still stands; re-arm the watches it had.
        store_.RestoreDirtyWatch(suspended_watches);
        return Status::Error(StatusCode::DeviceError, "UnmapViewOfFile2 failed for the 2 MiB cluster view");
    }
    if (!VirtualFree(reinterpret_cast<void*>(cluster_base), 0, MEM_RELEASE)) {
        if (store_.MapClusterAtIdentityWithoutWatch(base_pfn,
                                                    reinterpret_cast<void*>(cluster_base))
                .ok()) {
            store_.RestoreDirtyWatch(suspended_watches);
        }
        return Status::Error(StatusCode::DeviceError, "The 2 MiB placeholder could not be split");
    }
    size_t reserved = 0;
    for (; reserved < kXMemClusterPages; ++reserved) {
        if (!ReservePlaceholder(cluster_base + reserved * kXMemPageBytes, kXMemPageBytes)) {
            break;
        }
    }
    if (reserved < kXMemClusterPages) {
        for (size_t p = 0; p < reserved; ++p) {
            ReleasePlaceholder(cluster_base + p * kXMemPageBytes);
        }
        if (ReservePlaceholder(cluster_base, kXMemClusterBytes) &&
            store_.MapClusterAtIdentityWithoutWatch(base_pfn,
                                                    reinterpret_cast<void*>(cluster_base))
                .ok()) {
            store_.RestoreDirtyWatch(suspended_watches);
        }
        return Status::Error(StatusCode::OutOfMemory,
                             "The 2 MiB placeholder could not be split into 64 KiB placeholders");
    }
    split_cluster_placeholders_.insert(cluster_base);
    // Issue #1013: the 2 MiB placeholder is 32 64 KiB placeholders now, and
    // every page of the cluster other than the skipped one is mapped onto its
    // own. The binding records and the cluster_views_ entry keep describing
    // the 2 MiB cluster view until every page that can be mapped is mapped, so
    // a refusal part-way can put the whole cluster view back instead of
    // leaving bindings that claim a cluster view while cluster_views_ has
    // already forgotten it.
    std::vector<uint32_t> mapped_pages;
    mapped_pages.reserve(kXMemClusterPages);
    Status first_error = Status::Ok();
    for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
        if (i == skip_page) {
            continue;
        }
        const uintptr_t page = cluster_base + static_cast<uintptr_t>(i) * kXMemPageBytes;
        auto pit = pages_.find(page);
        if (pit == pages_.end()) {
            continue;
        }
        const Status mapped = store_.MapPageAtIdentity(pit->second.pfn, reinterpret_cast<void*>(page));
        if (!mapped.ok()) {
            first_error = mapped;
            break;
        }
        mapped_pages.push_back(i);
    }
    if (first_error.ok()) {
        for (uint32_t i : mapped_pages) {
            const uintptr_t page = cluster_base + static_cast<uintptr_t>(i) * kXMemPageBytes;
            auto pit = pages_.find(page);
            if (pit == pages_.end()) {
                continue;
            }
            pit->second.cluster_view = false;
            pit->second.cluster_base = 0;
            pit->second.exact_view = true;
        }
        // The mapped pages were re-watched one at a time by MapPageAtIdentity;
        // put the dirty bits that were pending before the demote back on them.
        if (!suspended_watches.empty()) {
            std::vector<XMemDirtyWatchSavedPage> kept_dirty;
            std::set<uintptr_t> mapped_cluster_pages;
            for (uint32_t i : mapped_pages) {
                mapped_cluster_pages.insert(cluster_base +
                                            static_cast<uintptr_t>(i) * kXMemPageBytes);
            }
            for (const XMemDirtyWatchSavedPage& saved : suspended_watches) {
                if (saved.dirty == 0) {
                    continue;
                }
                const uintptr_t saved_page = static_cast<uintptr_t>(saved.page) & ~
                                             static_cast<uintptr_t>(kXMemPageBytes - 1);
                if (mapped_cluster_pages.find(saved_page) != mapped_cluster_pages.end()) {
                    kept_dirty.push_back(saved);
                }
            }
            store_.RestoreDirtyWatchBits(kept_dirty);
        }
        cluster_views_.erase(cv_it);
        metrics_.RecordTwoMiBViewReleased();
        InvalidateHostPermissionCache();
        return Status::Ok();
    }
    // A page refused its view. Roll back: every page this call already mapped
    // onto its own placeholder goes back to a bare placeholder, the 32
    // placeholders become one 2 MiB placeholder again, and the cluster view is
    // mapped back over it. The bindings were never changed, so the cluster
    // view is exactly what it was before the call and its frames and the
    // address keep describing the same mapping.
    bool rollback_ok = true;
    for (uint32_t i : mapped_pages) {
        const uintptr_t page = cluster_base + static_cast<uintptr_t>(i) * kXMemPageBytes;
        store_.ForgetDirtyWatch(reinterpret_cast<void*>(page), static_cast<size_t>(kXMemPageBytes));
        if (!MappingApi().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(page),
                                      MEM_PRESERVE_PLACEHOLDER)) {
            rollback_ok = false;
        }
    }
    if (rollback_ok) {
        for (size_t p = 0; p < kXMemClusterPages; ++p) {
            ReleasePlaceholder(cluster_base + p * kXMemPageBytes);
        }
        if (ReservePlaceholder(cluster_base, kXMemClusterBytes) &&
            store_.MapClusterAtIdentityWithoutWatch(base_pfn,
                                                    reinterpret_cast<void*>(cluster_base))
                .ok()) {
            // Issue #1065: the cluster view is back, so re-arm the watches the
            // demote suspended, including any dirty pages still pending.
            store_.RestoreDirtyWatch(suspended_watches);
            InvalidateHostPermissionCache();
            return first_error;
        }
    }
    // The cluster view could not be put back. No 2 MiB view stands at the
    // cluster base any more, so cluster_views_ no longer names one and no
    // binding of the cluster still claims a cluster view: the per-page state
    // names only the views that were actually made, and the region stays in
    // split_cluster_placeholders_ so its release walks the 64 KiB placeholders
    // that are there. The frame outcomes still belong to the caller, which
    // reads the refused call as what it was and leaves the frames allocated.
    split_cluster_placeholders_.insert(cluster_base);
    for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
        const uintptr_t page = cluster_base + static_cast<uintptr_t>(i) * kXMemPageBytes;
        auto pit = pages_.find(page);
        if (pit == pages_.end()) {
            continue;
        }
        pit->second.cluster_view = false;
        pit->second.cluster_base = 0;
        pit->second.exact_view = true;
    }
    cluster_views_.erase(cv_it);
    metrics_.RecordTwoMiBViewReleased();
    InvalidateHostPermissionCache();
    return first_error;
#else
    (void)cluster_base;
    (void)skip_page;
    return Status::Error(StatusCode::NotImplemented, "Exact identity mapping needs Windows");
#endif
}

Status XMemVirtualAllocator::UnbindWholeCluster(uintptr_t cluster_base,
                                               std::vector<detail::XMemFrameOutcome>& outcomes,
                                               bool force_drop) {
    auto cv_it = cluster_views_.find(cluster_base);
    if (cv_it == cluster_views_.end()) {
        return Status::Error(StatusCode::NotFound, "The 2 MiB cluster view is not tracked");
    }
    bool dropped = false;
#if defined(_WIN32)
    std::vector<XMemDirtyWatchSavedPage> suspended_watches;
    for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
        store_.SuspendDirtyWatch(
            reinterpret_cast<void*>(cluster_base + static_cast<uintptr_t>(i) * kXMemPageBytes),
            static_cast<size_t>(kXMemPageBytes), suspended_watches);
    }
    dropped = MappingApi().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(cluster_base),
                                       MEM_PRESERVE_PLACEHOLDER) != FALSE;
    if (!dropped) {
        // Issue #1065: the cluster view still stands, so put its watches back.
        store_.RestoreDirtyWatch(suspended_watches);
    }
#endif
    if (!dropped && !force_drop) {
        return Status::Error(StatusCode::DeviceError, "UnmapViewOfFile2 failed for the 2 MiB cluster view");
    }
    cluster_views_.erase(cv_it);
    metrics_.RecordTwoMiBViewReleased();
    for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
        const uintptr_t page = cluster_base + static_cast<uintptr_t>(i) * kXMemPageBytes;
        auto pit = pages_.find(page);
        if (pit == pages_.end()) {
            continue;
        }
        const XMemPfn pfn = pit->second.pfn;
        auto frame_it = frames_.find(pfn);
        detail::XMemFrameOutcome outcome{};
        outcome.pfn = pfn;
        outcome.owned = frame_it != frames_.end() && frame_it->second.owned;
        outcome.bound = true;
        outcome.unbound = dropped;
        outcome.keep_allocated = false;
        pages_.erase(pit);
        if (!dropped && frame_it != frames_.end()) {
            frame_it->second.retained = true;
        }
        DropFrameAlias(pfn);
        outcomes.push_back(outcome);
    }
    if (dropped) {
        InvalidateHostPermissionCache();
        return Status::Ok();
    }
    return Status::Error(StatusCode::DeviceError, "UnmapViewOfFile2 failed for the 2 MiB cluster view");
}

Status XMemVirtualAllocator::UnbindPage(uintptr_t address, detail::XMemFrameOutcome* outcome) {
    auto it = pages_.find(address);
    if (it == pages_.end()) {
        return Status::Error(StatusCode::NotFound, "The address is not mapped");
    }
    const Binding binding = it->second;
    auto frame_it = frames_.find(binding.pfn);
    const bool owned = frame_it != frames_.end() && frame_it->second.owned;
    if (outcome) {
        // Reported before the platform call so a failed unbind still tells the
        // caller whose frame is at stake.
        outcome->pfn = binding.pfn;
        outcome->owned = owned;
        outcome->bound = true;
        outcome->unbound = false;
        outcome->keep_allocated = false;
    }
    if (binding.cluster_view) {
        const uint32_t skip = static_cast<uint32_t>((address - binding.cluster_base) / kXMemPageBytes);
        const Status demoted = DemoteClusterView(binding.cluster_base, skip);
        if (!demoted.ok()) {
            return demoted;
        }
        if (outcome) {
            outcome->unbound = true;
        }
        pages_.erase(it);
        DropFrameAlias(binding.pfn);
        InvalidateHostPermissionCache();
        return Status::Ok();
    }
    // The page goes out of the watch before the view goes: the frame the
    // watch would re-arm is no longer at this address. Restoring the page to
    // writable also lets the copy fallback read it without a fault.
    store_.ForgetDirtyWatch(reinterpret_cast<void*>(address), static_cast<size_t>(kXMemPageBytes));
    if (binding.exact_view) {
#if defined(_WIN32)
        if (!MappingApi().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(address),
                                      MEM_PRESERVE_PLACEHOLDER)) {
            return Status::Error(StatusCode::DeviceError, "UnmapViewOfFile2 failed");
        }
#else
        return Status::Error(StatusCode::NotImplemented, "Exact identity mapping needs Windows");
#endif
    } else {
        // Issue #937: the frame's one shared backing page is copied back to the
        // store once, when the last alias unbinds. An earlier alias drop only
        // removes its view.
        auto backing_it = shared_backings_.find(binding.pfn);
        const bool last_view = backing_it == shared_backings_.end() ||
                               backing_it->second.view_count <= 1;
        if (last_view) {
            const Status copied =
                store_.CopyPageToStore(binding.pfn, reinterpret_cast<void*>(address), kXMemPageBytes);
            if (!copied.ok()) {
                return copied;
            }
            metrics_.RecordCopiedBytes(kXMemPageBytes);
        }
        if (!UnmapSharedPageAt(address)) {
            return Status::Error(StatusCode::DeviceError,
                                 "The shared fallback page view could not be dropped");
        }
        if (backing_it != shared_backings_.end()) {
            if (backing_it->second.view_count > 0) {
                --backing_it->second.view_count;
            }
            if (backing_it->second.view_count == 0) {
                CloseSharedBacking(backing_it->second);
                shared_backings_.erase(backing_it);
                metrics_.RecordSharedBackingPageReleased();
            }
        }
    }
    if (outcome) {
        outcome->unbound = true;
    }
    pages_.erase(it);
    DropFrameAlias(binding.pfn);
    InvalidateHostPermissionCache();
    return Status::Ok();
}

void XMemVirtualAllocator::ForgetBinding(uintptr_t address) {
    auto it = pages_.find(address);
    if (it == pages_.end()) {
        return;
    }
    const Binding binding = it->second;
#if defined(_WIN32)
    // Best effort: the reservation is being torn down, so the view has to go
    // even when the unbind above failed.
    store_.ForgetDirtyWatch(reinterpret_cast<void*>(address), static_cast<size_t>(kXMemPageBytes));
    if (binding.exact_view) {
        MappingApi().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(address),
                                 MEM_PRESERVE_PLACEHOLDER);
    } else {
        (void)UnmapSharedPageAt(address);
    }
#else
    if (!binding.exact_view) {
        (void)UnmapSharedPageAt(address);
    }
#endif
    if (!binding.exact_view) {
        auto backing_it = shared_backings_.find(binding.pfn);
        if (backing_it != shared_backings_.end()) {
            if (backing_it->second.view_count > 0) {
                --backing_it->second.view_count;
            }
            if (backing_it->second.view_count == 0) {
                CloseSharedBacking(backing_it->second);
                shared_backings_.erase(backing_it);
                metrics_.RecordSharedBackingPageReleased();
            }
        }
    }
    // The frame is deliberately not handed back to anyone. This path is only
    // reached when the unbind failed, so a platform view of the frame may still
    // be mapped at this address; returning the frame to the store would let a
    // later bind take the same frame while that view is still mapped. The frame
    // stays retained for every remaining view as well, not only for this one.
    auto frame_it = frames_.find(binding.pfn);
    if (frame_it != frames_.end()) {
        frame_it->second.retained = true;
        DropFrameAlias(binding.pfn);
    }
    pages_.erase(it);
    InvalidateHostPermissionCache();
}

Status XMemVirtualAllocator::RollbackBinding(uintptr_t address, detail::XMemFrameOutcome* outcome) {
    const Status unbound = UnbindPage(address, outcome);
    if (unbound.ok()) {
        return unbound;
    }
    // The platform page could not be handed back. The binding still goes: the
    // call that created it is failing, so this address must not keep reporting
    // a mapped page. The frame bound there is left allocated on purpose: the
    // outcome says the unbind failed, so detail::FramesToFree keeps it out of
    // the store, because the store would hand it out again while this address
    // may still hold page contents for it. A bounded leak is the price of never
    // leaving a frame both bound and free.
    ForgetBinding(address);
    return unbound;
}

Status XMemVirtualAllocator::AllocateForPageSize(size_t pages, XMemPageSize page_size,
                                                 std::vector<XMemPfn>& out) {
    out.clear();
    if (page_size == XMemPageSize::Page2MB) {
        const size_t clusters = pages / kXMemClusterPages;
        out.reserve(clusters * kXMemClusterPages);
        for (size_t i = 0; i < clusters; ++i) {
            std::vector<XMemPfn> cluster;
            const Status st = store_.AllocateCluster(cluster);
            if (!st.ok()) {
                store_.FreePages(out);
                out.clear();
                return st;
            }
            out.insert(out.end(), cluster.begin(), cluster.end());
        }
        return Status::Ok();
    }
    return store_.AllocatePages(pages, out);
}

Status XMemVirtualAllocator::Commit(void* va, size_t size, XMemPageSize page_size) {
    if (!va || size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Commit needs an address and a size");
    }
    TimedMutexLock lock(mutex_, MemoryStallKind::LockWait);
    ScopedOpTimer timer(metrics_, XMemPageOp::Commit);

    const uintptr_t address = reinterpret_cast<uintptr_t>(va);
    const Region* region = FindRegion(address);
    if (!region) {
        return Status::Error(StatusCode::NotFound, "Commit address is not reserved");
    }
    const uint64_t alignment = std::max<uint64_t>(kGranularity, static_cast<uint64_t>(page_size));
    uint64_t aligned = 0;
    if (!AlignUpChecked(static_cast<uint64_t>(size), alignment, aligned)) {
        return Status::Error(StatusCode::InvalidArgument, "Commit size overflows the address space");
    }
    const size_t aligned_size = static_cast<size_t>(aligned);
    const uintptr_t offset = address - region->base;
    if (address % alignment != 0 || offset > region->size || aligned_size > region->size - offset) {
        return Status::Error(StatusCode::InvalidArgument, "Commit range is not aligned or is outside the reservation");
    }
    const size_t pages = aligned_size / kXMemPageBytes;
    for (size_t i = 0; i < pages; ++i) {
        if (pages_.find(address + i * kXMemPageBytes) != pages_.end()) {
            return Status::Error(StatusCode::InvalidArgument, "Commit range is already mapped");
        }
    }

    std::vector<XMemPfn> pfns;
    const Status allocated = AllocateForPageSize(pages, page_size, pfns);
    if (!allocated.ok()) {
        return allocated;
    }
    const bool exact = region->exact;
    const bool use_cluster_view = exact && region->cluster_view && page_size == XMemPageSize::Page2MB;
    if (use_cluster_view) {
        const size_t clusters = pages / kXMemClusterPages;
        Status bound = Status::Ok();
        size_t bound_clusters = 0;
        for (; bound_clusters < clusters; ++bound_clusters) {
            const uintptr_t cluster_va = address + bound_clusters * static_cast<uintptr_t>(kXMemClusterBytes);
            bound = BindClusterView(cluster_va,
                                    pfns[bound_clusters * kXMemClusterPages], true);
            if (!bound.ok()) {
                break;
            }
        }
        if (bound.ok()) {
            return Status::Ok();
        }
        std::vector<detail::XMemFrameOutcome> outcomes;
        outcomes.reserve(pages);
        for (size_t c = 0; c < bound_clusters; ++c) {
            const uintptr_t cluster_va = address + c * static_cast<uintptr_t>(kXMemClusterBytes);
            (void)UnbindWholeCluster(cluster_va, outcomes, true);
        }
        for (size_t j = bound_clusters * kXMemClusterPages; j < pages; ++j) {
            detail::XMemFrameOutcome outcome;
            outcome.pfn = pfns[j];
            outcome.owned = true;
            outcome.bound = false;
            outcomes.push_back(outcome);
        }
        MarkLingeringFrames(outcomes);
        const std::vector<XMemPfn> to_free = detail::FramesToFree(outcomes);
        if (!to_free.empty()) {
            const Status freed = store_.FreePages(to_free);
            if (!freed.ok()) {
                return Status::Error(bound.code,
                                     bound.message + "; rollback free failed: " + freed.message);
            }
        }
        return bound;
    }
    for (size_t i = 0; i < pages; ++i) {
        const Status bound = BindPage(address + i * kXMemPageBytes, pfns[i], exact, true);
        if (!bound.ok()) {
            // One outcome per frame the failed call allocated, and one decision
            // over all of them. The frames that were never bound are the ones
            // from the failing page onwards: that is known from the structure of
            // the call, so nothing is reconstructed from the live bindings.
            std::vector<detail::XMemFrameOutcome> outcomes;
            outcomes.reserve(pages);
            for (size_t j = 0; j < i; ++j) {
                detail::XMemFrameOutcome outcome;
                RollbackBinding(address + j * kXMemPageBytes, &outcome);
                outcomes.push_back(outcome);
            }
            for (size_t j = i; j < pages; ++j) {
                detail::XMemFrameOutcome outcome;
                outcome.pfn = pfns[j];
                outcome.owned = true;
                outcome.bound = false;  // never bound: no address can hold it
                outcomes.push_back(outcome);
            }
            // One batch, built once: a frame whose unbind succeeded and a frame
            // that was never bound are both freed exactly once, a frame whose
            // unbind failed is kept allocated instead of being handed to a
            // second address, and no frame that appears twice in the batch is
            // handed to the store, which would reject the whole batch.
            MarkLingeringFrames(outcomes);
            const std::vector<XMemPfn> to_free = detail::FramesToFree(outcomes);
            if (!to_free.empty()) {
                const Status freed = store_.FreePages(to_free);
                if (!freed.ok()) {
                    // The status carries one error, and the bind is the one that
                    // made this call fail: its code is what the caller acts on.
                    // The rejected rollback free is reported in the same
                    // message, so it is never swallowed. The frames it covers
                    // stay allocated, which is the conservative direction.
                    return Status::Error(bound.code,
                                         bound.message + "; rollback free failed: " + freed.message);
                }
            }
            return bound;
        }
    }
    return Status::Ok();
}

Status XMemVirtualAllocator::Map(void* va, const std::vector<XMemPfn>& pfns) {
    if (!va || pfns.empty()) {
        return Status::Error(StatusCode::InvalidArgument, "Map needs an address and PFNs");
    }
    TimedMutexLock lock(mutex_, MemoryStallKind::LockWait);
    ScopedOpTimer timer(metrics_, XMemPageOp::Map);

    const uintptr_t address = reinterpret_cast<uintptr_t>(va);
    const Region* region = FindRegion(address);
    if (!region) {
        return Status::Error(StatusCode::NotFound, "Map address is not reserved");
    }
    if (address % kXMemPageBytes != 0) {
        return Status::Error(StatusCode::InvalidArgument, "Map address is not 64 KB aligned");
    }
    const uintptr_t offset = address - region->base;
    if (offset > region->size || pfns.size() * kXMemPageBytes > region->size - offset) {
        return Status::Error(StatusCode::InvalidArgument, "Map range is outside the reservation");
    }
    for (size_t i = 0; i < pfns.size(); ++i) {
        if (pages_.find(address + i * kXMemPageBytes) != pages_.end()) {
            return Status::Error(StatusCode::InvalidArgument, "Map range is already mapped");
        }
    }
    for (size_t i = 0; i < pfns.size(); ++i) {
        const Status bound = BindPage(address + i * kXMemPageBytes, pfns[i], region->exact, false);
        if (!bound.ok()) {
            // The frames are caller-owned, so the rollback only has to drop the
            // views it already bound: the address must not report mapped pages
            // for a call that failed, and detail::FramesToFree would free
            // nothing for them. A frame that already had another view keeps its
            // alias count through DropFrameAlias.
            for (size_t j = 0; j < i; ++j) {
                RollbackBinding(address + j * kXMemPageBytes);
            }
            return bound;
        }
    }
    return Status::Ok();
}

Status XMemVirtualAllocator::MapScatter(const std::vector<std::pair<void*, XMemPfn>>& entries) {
    if (entries.empty()) {
        return Status::Error(StatusCode::InvalidArgument, "Scatter map needs at least one entry");
    }
    TimedMutexLock lock(mutex_, MemoryStallKind::LockWait);
    ScopedOpTimer timer(metrics_, XMemPageOp::Scatter);

    // Validate the whole request before anything is mapped, so a rejected
    // scatter leaves no bindings behind. One frame may appear at several
    // entries: each entry is one more view and increments its alias count.
    std::vector<uintptr_t> addresses;
    addresses.reserve(entries.size());
    for (const auto& entry : entries) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(entry.first);
        const Region* region = FindRegion(address);
        if (address % kXMemPageBytes != 0 || !region) {
            return Status::Error(StatusCode::InvalidArgument, "Scatter address is not a reserved page");
        }
        if (pages_.find(address) != pages_.end()) {
            return Status::Error(StatusCode::InvalidArgument, "Scatter address is already mapped");
        }
        if (std::find(addresses.begin(), addresses.end(), address) != addresses.end()) {
            return Status::Error(StatusCode::InvalidArgument, "Scatter address appears more than once");
        }
        addresses.push_back(address);
    }

    std::vector<uintptr_t> bound_addresses;
    bound_addresses.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(entries[i].first);
        const Region* region = FindRegion(address);
        const Status bound = BindPage(address, entries[i].second, region->exact, false);
        if (!bound.ok()) {
            for (uintptr_t done : bound_addresses) {
                RollbackBinding(done);
            }
            return bound;
        }
        bound_addresses.push_back(address);
    }
    return Status::Ok();
}

Status XMemVirtualAllocator::Unmap(void* va, size_t size) {
    if (!va || size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Unmap needs an address and a size");
    }
    TimedMutexLock lock(mutex_, MemoryStallKind::LockWait);
    ScopedOpTimer timer(metrics_, XMemPageOp::Unmap);

    const uintptr_t address = reinterpret_cast<uintptr_t>(va);
    const Region* region = FindRegion(address);
    if (!region) {
        return Status::Error(StatusCode::NotFound, "Unmap address is not reserved");
    }
    if (address % kXMemPageBytes != 0) {
        return Status::Error(StatusCode::InvalidArgument, "Unmap address is not 64 KB aligned");
    }
    uint64_t aligned = 0;
    if (!AlignUpChecked(static_cast<uint64_t>(size), kXMemPageBytes, aligned)) {
        return Status::Error(StatusCode::InvalidArgument, "Unmap size overflows the address space");
    }
    // The range has to stay inside this reservation, exactly like Decommit.
    // Reservations are packed by ChooseFreeVa, so the next one usually starts
    // at the very next 64 KiB; without this check an oversized Unmap would
    // unbind and free the neighbour's pages while its owner still holds the
    // address.
    const uintptr_t offset = address - region->base;
    if (offset > region->size || aligned > region->size - offset) {
        return Status::Error(StatusCode::InvalidArgument, "Unmap range leaves the reservation");
    }
    const size_t pages = static_cast<size_t>(aligned / kXMemPageBytes);
    std::vector<detail::XMemFrameOutcome> outcomes;
    outcomes.reserve(pages);
    Status first_error = Status::Ok();
    bool any = false;
    for (size_t i = 0; i < pages; ++i) {
        const uintptr_t page = address + i * kXMemPageBytes;
        auto pit = pages_.find(page);
        if (pit == pages_.end()) {
            continue;
        }
        if (pit->second.cluster_view) {
            const uintptr_t cluster_base = pit->second.cluster_base;
            const uintptr_t range_end = address + static_cast<uintptr_t>(aligned);
            if (address <= cluster_base && range_end >= cluster_base + kXMemClusterBytes) {
                const Status dropped = UnbindWholeCluster(cluster_base, outcomes, false);
                if (!dropped.ok()) {
                    if (first_error.ok()) {
                        first_error = dropped;
                    }
                } else {
                    any = true;
                }
                if (i + kXMemClusterPages <= pages) {
                    i += kXMemClusterPages - 1;
                }
                continue;
            }
        }
        detail::XMemFrameOutcome outcome;
        const Status unbound = UnbindPage(page, &outcome);
        outcomes.push_back(outcome);
        if (!unbound.ok()) {
            // Keep unbinding the rest: a frame is never orphaned because the
            // failed binding is still recorded and still owns its frame.
            if (first_error.ok()) {
                first_error = unbound;
            }
            continue;
        }
        any = true;
    }
    MarkLingeringFrames(outcomes);
    const std::vector<XMemPfn> to_free = detail::FramesToFree(outcomes);
    if (!to_free.empty()) {
        const Status freed = store_.FreePages(to_free);
        if (first_error.ok() && !freed.ok()) {
            first_error = freed;
        }
    }
    if (!first_error.ok()) {
        return first_error;
    }
    if (!any) {
        return Status::Error(StatusCode::NotFound, "Unmap range contains no mapped pages");
    }
    return Status::Ok();
}

Status XMemVirtualAllocator::Decommit(void* va, size_t size) {
    if (!va || size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Decommit needs an address and a size");
    }
    TimedMutexLock lock(mutex_, MemoryStallKind::LockWait);
    ScopedOpTimer timer(metrics_, XMemPageOp::Decommit);

    const uintptr_t address = reinterpret_cast<uintptr_t>(va);
    const Region* region = FindRegion(address);
    if (!region) {
        return Status::Error(StatusCode::NotFound, "Decommit address is not reserved");
    }
    if (address % kXMemPageBytes != 0) {
        return Status::Error(StatusCode::InvalidArgument, "Decommit address is not 64 KB aligned");
    }
    uint64_t aligned = 0;
    if (!AlignUpChecked(static_cast<uint64_t>(size), kXMemPageBytes, aligned)) {
        return Status::Error(StatusCode::InvalidArgument, "Decommit size overflows the address space");
    }
    // The range has to stay inside this reservation. Reservations can be
    // packed next to each other, so an unchecked size would unbind and free a
    // neighbouring reservation's pages.
    const uintptr_t offset = address - region->base;
    if (offset > region->size || aligned > region->size - offset) {
        return Status::Error(StatusCode::InvalidArgument, "Decommit range leaves the reservation");
    }
    const size_t pages = static_cast<size_t>(aligned / kXMemPageBytes);
    std::vector<detail::XMemFrameOutcome> outcomes;
    outcomes.reserve(pages);
    Status first_error = Status::Ok();
    for (size_t i = 0; i < pages; ++i) {
        const uintptr_t page = address + i * kXMemPageBytes;
        auto pit = pages_.find(page);
        if (pit == pages_.end()) {
            continue;
        }
        if (pit->second.cluster_view) {
            const uintptr_t cluster_base = pit->second.cluster_base;
            const uintptr_t range_end = address + static_cast<uintptr_t>(aligned);
            if (address <= cluster_base && range_end >= cluster_base + kXMemClusterBytes) {
                const Status dropped = UnbindWholeCluster(cluster_base, outcomes, false);
                if (!dropped.ok() && first_error.ok()) {
                    first_error = dropped;
                }
                if (i + kXMemClusterPages <= pages) {
                    i += kXMemClusterPages - 1;
                }
                continue;
            }
        }
        detail::XMemFrameOutcome outcome;
        const Status unbound = UnbindPage(page, &outcome);
        outcomes.push_back(outcome);
        if (!unbound.ok() && first_error.ok()) {
            first_error = unbound;
        }
    }
    MarkLingeringFrames(outcomes);
    const std::vector<XMemPfn> to_free = detail::FramesToFree(outcomes);
    if (!to_free.empty()) {
        const Status freed = store_.FreePages(to_free);
        if (first_error.ok() && !freed.ok()) {
            first_error = freed;
        }
    }
    return first_error;
}

Status XMemVirtualAllocator::Release(void* va, size_t size) {
    if (!va) {
        return Status::Error(StatusCode::InvalidArgument, "Release needs an address");
    }
    // Issue #404: the bookkeeping runs under the allocator lock and the platform
    // teardown runs after it, off the lock and on the bounded release queue
    // where the path allows it. A caller can therefore allocate while another
    // thread's reservation is still being returned to the system.
    Region region{};
    Status first_error = Status::Ok();
    {
        TimedMutexLock lock(mutex_, MemoryStallKind::LockWait);
        ScopedOpTimer timer(metrics_, XMemPageOp::Release);

        const uintptr_t address = reinterpret_cast<uintptr_t>(va);
        // The whole reservation is dropped, so any address inside it selects it and
        // not only the base. Matching the base alone would report NotFound for a
        // release by an interior address, which the contract promises to accept.
        auto region_it = regions_.upper_bound(address);
        if (region_it == regions_.begin()) {
            return Status::Error(StatusCode::NotFound, "Release address is not inside a reservation");
        }
        --region_it;
        if (address < region_it->second.base ||
            address >= region_it->second.base + region_it->second.size) {
            return Status::Error(StatusCode::NotFound, "Release address is not inside a reservation");
        }
        region = region_it->second;
        // Release always drops the whole reservation, whatever size says; the
        // argument is accepted for symmetry with Decommit.
        (void)size;

        std::vector<detail::XMemFrameOutcome> outcomes;
        for (auto it = pages_.lower_bound(region.base);
             it != pages_.end() && it->first < region.base + region.size;) {
            const uintptr_t page = it->first;
            if (it->second.cluster_view) {
                const uintptr_t cluster_base = it->second.cluster_base;
                const Status dropped = UnbindWholeCluster(cluster_base, outcomes, true);
                if (!dropped.ok() && first_error.ok()) {
                    first_error = dropped;
                }
                it = pages_.lower_bound(region.base);
                continue;
            }
            detail::XMemFrameOutcome outcome;
            const Status unbound = UnbindPage(page, &outcome);
            outcomes.push_back(outcome);
            if (!unbound.ok()) {
                // The reservation is going away regardless, so the binding is
                // dropped. Its frame stays out of the free list through the outcome
                // below: a failed unbind means a platform view of the frame may
                // still be mapped at this address, and the store must never hand out
                // a frame an address still holds. The frame stays allocated and is
                // never reissued, on every host. What the address space does depends
                // on the path. On an exact-host reservation the release below fails
                // on this address as well, so the placeholder and its reservation
                // are not released and the address range leaks with the frame. On a
                // non-exact region the release below succeeds, and on Linux the
                // munmap succeeds: both reclaim the address space and leave only the
                // frame allocated. Either way it is a bounded leak in an already
                // failing teardown, taken over a frame that two addresses would
                // alias.
                if (first_error.ok()) {
                    first_error = unbound;
                }
                ForgetBinding(page);
            }
            it = pages_.lower_bound(region.base);
        }
        MarkLingeringFrames(outcomes);
        const std::vector<XMemPfn> to_free = detail::FramesToFree(outcomes);
        if (!to_free.empty()) {
            const Status freed = store_.FreePages(to_free);
            if (first_error.ok() && !freed.ok()) {
                first_error = freed;
            }
        }
        regions_.erase(region_it);
    }

#if defined(_WIN32)
    if (region.exact) {
        // Placeholders are released synchronously off the allocator lock: the
        // address itself is part of the reservation contract, so the next
        // Reserve at the same hint must see it free when Release returns.
        const uintptr_t placeholder_step =
            region.cluster_view ? static_cast<uintptr_t>(kXMemClusterBytes)
                                : static_cast<uintptr_t>(kGranularity);
        for (uintptr_t p = region.base; p < region.base + region.size; p += placeholder_step) {
            if (region.cluster_view &&
                split_cluster_placeholders_.find(p) != split_cluster_placeholders_.end()) {
                for (uint32_t i = 0; i < kXMemClusterPages; ++i) {
                    ReleasePlaceholder(p + static_cast<uintptr_t>(i) * kXMemPageBytes);
                }
                split_cluster_placeholders_.erase(p);
            } else {
                ReleasePlaceholder(p);
            }
        }
    } else {
        // Issue #404 review fix: a non-exact reservation is released
        // synchronously off the allocator lock, exactly like the exact
        // placeholder path. The region is already erased from regions_, so a
        // queued VirtualFree would leave the range reserved in the OS while
        // the allocator no longer saw it: Reserve at the same hint would fail
        // and ChooseFreeVa could hand out an address inside a pending free.
        for (uintptr_t p = region.base; p < region.base + region.size; p += kGranularity) {
            VirtualFree(reinterpret_cast<void*>(p), 0, MEM_RELEASE);
        }
    }
#else
    munmap(reinterpret_cast<void*>(region.base), region.size);
#endif
    InvalidateHostPermissionCache();
    return first_error;
}

size_t XMemVirtualAllocator::MappedPageCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pages_.size();
}

bool XMemVirtualAllocator::IsMapped(void* va) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pages_.find(reinterpret_cast<uintptr_t>(va)) != pages_.end();
}

// ---------------------------------------------------------------------------
// Adapter classification and heap selection
// ---------------------------------------------------------------------------

const char* XMemAdapterClassName(XMemAdapterClass adapter_class) noexcept {
    switch (adapter_class) {
        case XMemAdapterClass::Integrated: return "integrated";
        case XMemAdapterClass::Discrete: return "discrete";
        case XMemAdapterClass::Software: return "software";
        default: return "unknown";
    }
}

XMemAdapterClass ClassifyXMemAdapter(const XMemAdapterMemoryInfo& info) noexcept {
    if (info.software) {
        return XMemAdapterClass::Software;
    }
    // Integrated means the adapter is unified with system memory, and only the
    // D3D12 architecture query proves that. A zero or missing VRAM value says
    // nothing about uniformity, so it does not imply an integrated adapter.
    if (info.uma) {
        return XMemAdapterClass::Integrated;
    }
    // Outside a UMA adapter, dedicated video memory is what separates a card
    // from an adapter whose class was never observed. Shared system memory is
    // not a signal: a discrete card on a host with more than twice its VRAM in
    // RAM is still discrete.
    if (info.dedicated_video_memory > 0) {
        return XMemAdapterClass::Discrete;
    }
    return XMemAdapterClass::Unknown;
}

XMemHeapPlan SelectXMemHeapPlan(const XMemAdapterMemoryInfo& info) noexcept {
    XMemHeapPlan plan{};
    plan.adapter_class = ClassifyXMemAdapter(info);
    plan.cluster_bytes = kXMemClusterBytes;
    switch (plan.adapter_class) {
        case XMemAdapterClass::Integrated:
            plan.kind = XMemHeapKind::CustomUma;
            plan.needs_staging_copy = false;
            plan.gpu_can_read_identity_pages = true;
            plan.name = "uma-identity";
            break;
        case XMemAdapterClass::Discrete:
            plan.kind = XMemHeapKind::Default;
            plan.needs_staging_copy = true;
            plan.gpu_can_read_identity_pages = false;
            plan.name = "discrete-staged";
            break;
        case XMemAdapterClass::Software:
            plan.kind = XMemHeapKind::Default;
            plan.needs_staging_copy = true;
            plan.gpu_can_read_identity_pages = false;
            plan.name = "software-staged";
            break;
        default:
            plan.kind = XMemHeapKind::Default;
            plan.needs_staging_copy = true;
            plan.gpu_can_read_identity_pages = false;
            plan.name = "unknown-staged";
            break;
    }
    return plan;
}

XMemAdapterMemoryInfo QueryXMemAdapterMemoryInfo() {
    XMemAdapterMemoryInfo info{};
#if defined(_WIN32)
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
        return info;
    }
    IDXGIAdapter1* best = nullptr;
    DXGI_ADAPTER_DESC1 best_desc{};
    for (UINT index = 0;; ++index) {
        IDXGIAdapter1* adapter = nullptr;
        const HRESULT enum_hr = factory->EnumAdapters1(index, &adapter);
        if (enum_hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(enum_hr) || !adapter) {
            // No adapter to query on this index: stop instead of reading
            // through a pointer that was never set.
            if (adapter) {
                adapter->Release();
            }
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        const bool usable =
            SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0;
        if (usable && (!best || desc.DedicatedVideoMemory > best_desc.DedicatedVideoMemory)) {
            if (best) {
                best->Release();
            }
            best = adapter;  // adopted: released once, when the loop is done
            best_desc = desc;
            continue;
        }
        adapter->Release();  // skipped: released here, never adopted
    }
    if (best) {
        const int needed = WideCharToMultiByte(CP_UTF8, 0, best_desc.Description, -1, nullptr, 0, nullptr, nullptr);
        if (needed > 1) {
            info.description.resize(static_cast<size_t>(needed - 1));
            WideCharToMultiByte(CP_UTF8, 0, best_desc.Description, -1, info.description.data(), needed, nullptr, nullptr);
        }
        info.dedicated_video_memory = static_cast<uint64_t>(best_desc.DedicatedVideoMemory);
        info.shared_system_memory = static_cast<uint64_t>(best_desc.SharedSystemMemory);
        info.software = false;
        // The UMA capability comes from D3D12_FEATURE_DATA_ARCHITECTURE, which
        // D3D12Backend::Initialize queries and exposes as
        // D3D12AdapterInfo::is_uma. That query is authoritative; DXGI alone
        // cannot tell a UMA adapter from a small-VRAM card, so this path leaves
        // `uma` false rather than guessing.
        info.uma = false;
        best->Release();
    }
    factory->Release();
#endif
    return info;
}

// ---------------------------------------------------------------------------
// ADR 0004 - the per-range rung policy
// ---------------------------------------------------------------------------

const char* XMemRungName(XMemRung rung) noexcept {
    switch (rung) {
        case XMemRung::CustomUmaHeap: return "rung1-custom-uma";
        case XMemRung::StagingCopy: return "rung2-staging-copy";
        case XMemRung::OpenedHeap: return "rung3-opened-heap";
        case XMemRung::Refused: return "rung4-refused";
    }
    return "unknown";
}

bool XMemRungGpuReadsIdentityPages(XMemRung rung) noexcept {
    return rung == XMemRung::CustomUmaHeap || rung == XMemRung::OpenedHeap;
}

const char* XMemRangeClassName(XMemRangeClass range_class) noexcept {
    switch (range_class) {
        case XMemRangeClass::R1GpuReadOnce: return "R1-gpu-read-once";
        case XMemRangeClass::R2CpuAndGpu: return "R2-cpu-and-gpu";
        case XMemRangeClass::R3Texture: return "R3-texture";
        case XMemRangeClass::R4RenderTarget: return "R4-render-target";
        case XMemRangeClass::R5ProtectionChurn: return "R5-protection-churn";
        case XMemRangeClass::R6Other: return "R6-other";
        default: return "unknown";
    }
}

namespace {

// P2's two shapes: the range is one whole allocation of its own, or it lies
// inside one allocation the caller owns.
bool RangeIsWholeAllocation(const XMemRangeDescriptor& range) noexcept {
    return range.size != 0 && range.base == range.allocation_base &&
           range.size == range.allocation_size;
}

bool RangeInsideAllocation(const XMemRangeDescriptor& range) noexcept {
    if (range.size == 0 || range.allocation_size == 0) {
        return false;
    }
    if (range.base < range.allocation_base) {
        return false;
    }
    const uint64_t offset = range.base - range.allocation_base;
    return offset <= range.allocation_size && range.size <= range.allocation_size - offset;
}

}  // namespace

bool CanOpenExistingHeap(const XMemRangeDescriptor& range,
                         const XMemAdapterMemoryInfo& adapter,
                         std::string& out_failed_clause) noexcept {
    return CanOpenExistingHeap(range, adapter, XMemRungPolicyOptions{}, out_failed_clause);
}

bool CanOpenExistingHeap(const XMemRangeDescriptor& range,
                         const XMemAdapterMemoryInfo& adapter,
                         const XMemRungPolicyOptions& options,
                         std::string& out_failed_clause) noexcept {
    out_failed_clause.clear();
    const bool whole_allocation = RangeIsWholeAllocation(range);

    // P1. The subrange entry point needs ID3D12Device13; the whole-region entry
    // point does not, so a whole allocation does not depend on the interface.
    if (!adapter.has_device13 && !whole_allocation) {
        out_failed_clause = "P1-interface";
        return false;
    }

    // P2. Alignment is part of this clause, not a separate one: the granularity
    // is the 64 KiB the allocator reserves in, never a constant the caller
    // assumes.
    const bool aligned = range.size != 0 && (range.base % kXMemPageBytes) == 0 &&
                         (range.size % kXMemPageBytes) == 0;
    if (!aligned || !(whole_allocation ||
                      (adapter.has_device13 && RangeInsideAllocation(range)))) {
        out_failed_clause = "P2-own-allocation";
        return false;
    }

    // P3. Committed for the whole range; a SEC_RESERVE section is refused by the
    // platform and SEC_COMMIT is what the probe measured.
    if (!range.committed) {
        out_failed_clause = "P3-committed";
        return false;
    }

    // P4. One PAGE_* value for every page, and no protection change in the
    // frame being served.
    if (!range.one_protection || range.protection_changes_last_frame != 0) {
        out_failed_clause = "P4-one-protection";
        return false;
    }

    // P5. A buffer, or a texture with a ROW_MAJOR layout; the default layout is
    // refused by the platform.
    if (!(range.shape == XMemRangeShape::Buffer ||
          (range.shape == XMemRangeShape::Texture && range.texture_row_major))) {
        out_failed_clause = "P5-shape";
        return false;
    }

    // P6. D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER, without which the placed
    // resource is refused with E_INVALIDARG.
    if (!range.cross_adapter_flag) {
        out_failed_clause = "P6-cross-adapter-flag";
        return false;
    }

    // P7. No RTV, DSV or UAV binding.
    //
    // ADR 0004 as amended: the clause reads the binding and not `gpu_writes`.
    // As accepted it refused every range the GPU writes, and R2 is by definition
    // such a range, so no R2 range could ever reach the R2 row of the table and
    // the row could not be served at all. The binding is the fact the placed
    // resource is refused on, so it is the only half of P7 that keeps its
    // refusal; what an R2 range that cannot open takes is the R2 row's business
    // and is the staging copy, not a refusal.
    if (range.gpu_write_target) {
        out_failed_clause = "P7-not-a-gpu-write-target";
        return false;
    }

    // P8. The ceiling the probe did not cross.
    if (range.size > options.existing_heap_ceiling_bytes) {
        out_failed_clause = "P8-ceiling";
        return false;
    }

    return true;
}

XMemRung SelectXMemRung(const XMemRangeDescriptor& range,
                        const XMemAdapterMemoryInfo& adapter,
                        std::string& out_reason) noexcept {
    return SelectXMemRung(range, adapter, XMemRungPolicyOptions{}, out_reason);
}

XMemRung SelectXMemRung(const XMemRangeDescriptor& range,
                        const XMemAdapterMemoryInfo& adapter,
                        const XMemRungPolicyOptions& options,
                        std::string& out_reason) noexcept {
    out_reason.clear();

    // The adapter class is a first filter and nothing more: it decides whether
    // rung 1 exists on this host, never which rung a range takes on its own.
    const bool rung1_available = ClassifyXMemAdapter(adapter) == XMemAdapterClass::Integrated;

    std::string failed_clause;
    const bool can_open = CanOpenExistingHeap(range, adapter, options, failed_clause);

    // Rung 3 on an integrated adapter is served by rung 1. The identity pages
    // are already GPU-visible there, so the copy-free rung exists and costs
    // nothing to open; the conditions are the same ones, so this changes the
    // cost and not the contract.
    const auto copy_free_rung = [rung1_available](std::string& reason) {
        if (rung1_available) {
            reason = "rung1:uma-adapter";
            return XMemRung::CustomUmaHeap;
        }
        reason = "rung3:can-open-existing-heap";
        return XMemRung::OpenedHeap;
    };

    switch (range.range_class) {
        case XMemRangeClass::R1GpuReadOnce:
            if (can_open) {
                return copy_free_rung(out_reason);
            }
            out_reason = "rung2:r1-fallback-copy(" + failed_clause + ")";
            return XMemRung::StagingCopy;

        case XMemRangeClass::R2CpuAndGpu:
            if (can_open) {
                return copy_free_rung(out_reason);
            }
            // ADR 0004 as amended: the copy-free rung when the predicate holds,
            // the staging copy when it does not, never rung 4. As accepted this
            // row refused the range instead, on the argument that a copy breaks
            // C2 and a wrong frame is worse than none; the amendment weighs it
            // the other way, because a range served a frame late is a bug a
            // title reports and a range left unserved is one it cannot report.
            // The copy is counted, so `bytes_copied_frame` still shows the cost,
            // and M1's `r2-rung3-faults` arm is what would move the row again.
            out_reason = "rung2:r2-fallback-copy(" + failed_clause + ")";
            return XMemRung::StagingCopy;

        case XMemRangeClass::R3Texture:
            if (options.promote_row_major_texture_to_opened_heap && can_open &&
                range.shape == XMemRangeShape::Texture && range.texture_row_major) {
                return copy_free_rung(out_reason);
            }
            if (options.promote_row_major_texture_to_opened_heap && !can_open) {
                out_reason = "rung2:r3-fallback-copy(" + failed_clause + ")";
            } else {
                // Level C until M1's `r3-rowmajor-sample` arm runs.
                out_reason = "rung2:r3-texture-awaits-m1-arm";
            }
            return XMemRung::StagingCopy;

        case XMemRangeClass::R4RenderTarget:
            // The opened heap is system memory and cannot hold VRAM, so no
            // measurement promotes this row.
            out_reason = "rung2:r4-write-target-needs-vram";
            return XMemRung::StagingCopy;

        case XMemRangeClass::R5ProtectionChurn: {
            if (range.protection_changes_last_frame > 0) {
                out_reason = "rung2:r5-protection-change-per-frame";
                return XMemRung::StagingCopy;
            }
            uint64_t allowed = range.run_seconds * options.protection_change_budget_per_second;
            if (allowed == 0) {
                allowed = options.protection_change_budget_per_second;
            }
            if (range.protection_changes_total > allowed) {
                out_reason = "rung2:r5-over-protection-budget";
                return XMemRung::StagingCopy;
            }
            if (can_open) {
                return copy_free_rung(out_reason);
            }
            // R5's fallback is the copy, not a refusal: the class does not need
            // C2, so a staging round trip is slow rather than wrong.
            out_reason = "rung2:r5-fallback-copy(" + failed_clause + ")";
            return XMemRung::StagingCopy;
        }

        case XMemRangeClass::R6Other:
        default:
            out_reason = can_open ? std::string("rung4:r6-unclassified")
                                  : "rung4:r6-refused(" + failed_clause + ")";
            return XMemRung::Refused;
    }
}

XMemRangePolicy::XMemRangePolicy(XMemMetrics& metrics, const XMemAdapterMemoryInfo& adapter,
                                 XMemRungPolicyOptions options)
    : metrics_(metrics) {
    Configure(adapter, options);
}

void XMemRangePolicy::Configure(const XMemAdapterMemoryInfo& adapter, XMemRungPolicyOptions options) {
    adapter_ = adapter;
    plan_ = SelectXMemHeapPlan(adapter_);
    options_ = options;
}

void XMemRangePolicy::SetLogSink(XMemLogSink sink) { log_sink_ = std::move(sink); }

void XMemRangePolicy::Log(std::string line) const {
    if (log_sink_) {
        log_sink_(line);
    }
}

XMemRangeServed XMemRangePolicy::Apply(const XMemRangeDescriptor& range) {
    XMemRangeServed served;
    served.base = range.base;
    served.size = range.size;
    served.range_class = range.range_class;
    served.rung = SelectXMemRung(range, adapter_, options_, served.reason);
    served.gpu_can_read_identity_pages = XMemRungGpuReadsIdentityPages(served.rung);

    if (served.rung == XMemRung::StagingCopy && plan_.needs_staging_copy) {
        // Up into the default heap and back where the title reads what the GPU
        // wrote: twice the range, which is the cost the ADR's rung 2 row names.
        const uint64_t limit = std::numeric_limits<uint64_t>::max() / 2;
        served.bytes_copied = range.size > limit ? std::numeric_limits<uint64_t>::max()
                                                 : range.size * 2;
        if (served.bytes_copied != 0) {
            metrics_.RecordCopiedBytesForClass(range.range_class, served.bytes_copied);
        }
    }

    metrics_.RecordRungServed(served.rung, range.range_class);

    if (served.rung != XMemRung::Refused) {
        return served;
    }

    // One line per distinct range and class, never one per use.
    RefusalKey key{};
    key.base = range.base;
    key.size = range.size;
    key.range_class = static_cast<uint32_t>(range.range_class);
    if (!refused_keys_.insert(key).second) {
        return served;
    }
    metrics_.RecordDistinctRefusedRange();

    char head[192] = {};
    std::snprintf(head, sizeof(head), "range refused: class=%s base=0x%016llx size=%llu",
                  XMemRangeClassName(range.range_class),
                  static_cast<unsigned long long>(range.base),
                  static_cast<unsigned long long>(range.size));
    const std::string line = std::string(head) + " reason=" + served.reason;

    if (refusal_log_.size() < kMaxRefusalLogLines) {
        refusal_log_.push_back(line);
        Log(line);
        return served;
    }

    // Past the cap the log says so once and the counters keep counting. A title
    // that touches ten thousand refused ranges must not fill the log with them.
    ++suppressed_refusals_;
    if (!wrote_summary_) {
        wrote_summary_ = true;
        Log("range refused: log capped at " + std::to_string(kMaxRefusalLogLines) +
            " distinct ranges; further refusals are counted, not printed");
    }
    return served;
}

// ---------------------------------------------------------------------------
// Issue #638 - routing guest XMem allocations through the range policy
// ---------------------------------------------------------------------------

bool XMemSwitchIsOn(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0') {
        return false;
    }
    return !(value[0] == '0' && value[1] == '\0');
}

bool XMemOpenHeapSwitchIsOn(const char* value) noexcept {
    return XMemSwitchIsOn(value);
}

XMemGuestHeapOpenFn MakeXMemLiveHeapOpener() {
    return [](const XMemRangeDescriptor& range, XMemGuestHeapPlacement& out_placement) {
        out_placement = {};
        void* device = XMemProcessDevice();
        if (!device) {
            return XMemProbeOutcome::Skipped;
        }
        void* heap = nullptr;
        const XMemProbeOutcome outcome = XMemOpenLiveExistingHeap(
            device, reinterpret_cast<void*>(static_cast<uintptr_t>(range.base)), range.size,
            &heap);
        if (outcome != XMemProbeOutcome::Ok || !heap) {
            return outcome == XMemProbeOutcome::Ok ? XMemProbeOutcome::Failed : outcome;
        }
        out_placement.base = range.base;
        out_placement.size = range.size;
        out_placement.heap = heap;
        return XMemProbeOutcome::Ok;
    };
}

const char* XMemGuestRouteActionName(XMemGuestRouteAction action) noexcept {
    switch (action) {
        case XMemGuestRouteAction::Unchanged: return "unchanged";
        case XMemGuestRouteAction::OpenedHeap: return "opened-heap";
        case XMemGuestRouteAction::CustomUmaHeap: return "custom-uma-heap";
        case XMemGuestRouteAction::StagingCopy: return "staging-copy";
        case XMemGuestRouteAction::Refused: return "refused";
        case XMemGuestRouteAction::FellThrough: return "fell-through";
    }
    return "unknown";
}

XMemGuestAllocationRouter::XMemGuestAllocationRouter(XMemRangePolicy& policy)
    : policy_(policy) {}

void XMemGuestAllocationRouter::SetEnabled(bool enabled) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_ = enabled;
}

bool XMemGuestAllocationRouter::IsEnabled() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return enabled_;
}

void XMemGuestAllocationRouter::SetHeapOpener(XMemGuestHeapOpenFn opener) {
    std::lock_guard<std::mutex> lock(mutex_);
    opener_ = std::move(opener);
}

bool XMemGuestAllocationRouter::HasHeapOpener() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<bool>(opener_);
}

XMemGuestAllocationRoute XMemGuestAllocationRouter::Route(XMemRangeDescriptor range) {
    XMemGuestAllocationRoute route;
    XMemGuestHeapOpenFn opener;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            // With the switch off nothing is observed, counted or called.
            return route;
        }
        opener = opener_;
    }

    // A guest allocation is one whole allocation of its own; a caller that
    // leaves both allocation fields zero states exactly that.
    if (range.allocation_base == 0 && range.allocation_size == 0) {
        range.allocation_base = range.base;
        range.allocation_size = range.size;
    }

    route.observed = true;
    // Issue #847: every observed call records a placement. Until an accepted
    // rung 3 names a heap, the placement the page table honours is the range's
    // own base and size.
    route.placement.base = range.base;
    route.placement.size = range.size;
    route.placement.heap = nullptr;
    route.served = policy_.Apply(range);
    route.reason = route.served.reason;

    Stats delta;
    delta.observed = 1;
    if (range.dirty_page_watch) {
        ++delta.armed_dirty_page_watch;
    }
    if (range.file_backed_sections) {
        ++delta.armed_file_backed;
    }
    bool registered_watch_range = false;
    if (range.dirty_page_watch && range.base != 0 && range.size != 0) {
        // An armed guest allocation registers its range with the process
        // dirty-page watch even before a host view of the range exists.
        registered_watch_range =
            XMemDirtyPageWatch::Instance().RegisterRange(range.base, range.size).ok();
    }

    switch (route.served.rung) {
        case XMemRung::OpenedHeap: {
            route.placement.base = range.base;
            route.placement.size = range.size;
            route.placement.heap = nullptr;
            if (opener) {
                route.probe_outcome = opener(range, route.placement);
            } else {
                route.probe_outcome = XMemProbeOutcome::Skipped;
            }
            if (route.probe_outcome != XMemProbeOutcome::Ok) {
                // The opened heap was not honoured: the page table serves the
                // range unchanged, so the recorded placement is the range's.
                route.placement.base = range.base;
                route.placement.size = range.size;
                route.placement.heap = nullptr;
            }
            switch (route.probe_outcome) {
                case XMemProbeOutcome::Ok:
                    ++delta.probe_ok;
                    route.action = XMemGuestRouteAction::OpenedHeap;
                    ++delta.opened_heap;
                    delta.opened_heap_bytes = range.size;
                    break;
                case XMemProbeOutcome::Refused:
                    ++delta.probe_refused;
                    route.action = XMemGuestRouteAction::FellThrough;
                    ++delta.fell_through;
                    route.reason += " probe=refused";
                    break;
                case XMemProbeOutcome::Unsupported:
                    ++delta.probe_unsupported;
                    route.action = XMemGuestRouteAction::FellThrough;
                    ++delta.fell_through;
                    route.reason += " probe=unsupported";
                    break;
                case XMemProbeOutcome::Skipped:
                    ++delta.probe_skipped;
                    route.action = XMemGuestRouteAction::FellThrough;
                    ++delta.fell_through;
                    route.reason += opener ? " probe=skipped" : " probe=missing";
                    break;
                case XMemProbeOutcome::Failed:
                    ++delta.probe_failed;
                    route.action = XMemGuestRouteAction::FellThrough;
                    ++delta.fell_through;
                    route.reason += " probe=failed";
                    break;
            }
            break;
        }
        case XMemRung::CustomUmaHeap:
            route.action = XMemGuestRouteAction::CustomUmaHeap;
            ++delta.custom_uma_heap;
            break;
        case XMemRung::StagingCopy:
            route.action = XMemGuestRouteAction::StagingCopy;
            ++delta.staging_copy;
            break;
        case XMemRung::Refused:
            route.action = XMemGuestRouteAction::Refused;
            ++delta.refused;
            break;
    }
    if (registered_watch_range) {
        ++delta.watched_ranges;
        delta.watched_range_bytes = range.size;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.observed += delta.observed;
        stats_.opened_heap += delta.opened_heap;
        stats_.custom_uma_heap += delta.custom_uma_heap;
        stats_.staging_copy += delta.staging_copy;
        stats_.refused += delta.refused;
        stats_.fell_through += delta.fell_through;
        stats_.opened_heap_bytes += delta.opened_heap_bytes;
        stats_.probe_ok += delta.probe_ok;
        stats_.probe_refused += delta.probe_refused;
        stats_.probe_unsupported += delta.probe_unsupported;
        stats_.probe_skipped += delta.probe_skipped;
        stats_.probe_failed += delta.probe_failed;
        stats_.armed_dirty_page_watch += delta.armed_dirty_page_watch;
        stats_.armed_file_backed += delta.armed_file_backed;
        stats_.watched_ranges += delta.watched_ranges;
        stats_.watched_range_bytes += delta.watched_range_bytes;
        if (registered_watch_range) {
            watched_ranges_.emplace_back(range.base, range.size);
        }
    }
    return route;
}

size_t XMemGuestAllocationRouter::WatchedRangeCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return watched_ranges_.size();
}

bool XMemGuestAllocationRouter::IsRangeWatched(uint64_t base, uint64_t size) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : watched_ranges_) {
        if (entry.first == base && entry.second == size) {
            return true;
        }
    }
    return false;
}

void XMemGuestAllocationRouter::RecordProtectedRange(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.protected_ranges;
    stats_.watched_bytes += bytes;
}

void XMemGuestAllocationRouter::RecordProtectionFailure() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.protection_failures;
}

void XMemGuestAllocationRouter::RecordFileBackedSection(bool fell_back_to_pagefile) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fell_back_to_pagefile) {
        ++stats_.file_backed_fallbacks;
    } else {
        ++stats_.file_backed_sections;
    }
}

XMemGuestAllocationRouter::Stats XMemGuestAllocationRouter::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

// ---------------------------------------------------------------------------
// Runtime
// ---------------------------------------------------------------------------

XMemRuntime::XMemRuntime(uint64_t store_capacity_bytes)
    : store_(store_capacity_bytes),
      allocator_(store_, metrics_),
      policy_(metrics_),
      guest_router_(policy_) {}

Status XMemRuntime::Initialize(const XMemAdapterMemoryInfo& adapter) {
    adapter_ = adapter;
    heap_plan_ = SelectXMemHeapPlan(adapter_);
    // ADR 0004: the plan is still chosen here, once per adapter; the rung is
    // chosen per range, when a range is committed.
    policy_.Configure(adapter_, XMemRungPolicyOptions{});
    initialized_ = true;
    return Status::Ok();
}

Status XMemRuntime::RemapIdentityPage(XMemPfn pfn, void* address) {
    return store_.RemapPageAtIdentity(pfn, address);
}

Status XMemRuntime::RunSelfTest(std::string& out_summary) {
    out_summary.clear();
    if (!initialized_) {
        return Status::Error(StatusCode::InvalidArgument, "XMemRuntime is not initialized");
    }

    // Synthetic addresses only. No title data is read, written or included.
    void* base = nullptr;
    Status st = allocator_.Reserve(reinterpret_cast<void*>(0x0000010000000000ull),
                                   static_cast<size_t>(kXMemClusterBytes),
                                   XMemPageSize::Page2MB, &base);
    if (!st.ok()) {
        // A fixed hint may already be taken in the process; identity does not
        // depend on the hint, only on the address being the host address.
        st = allocator_.Reserve(nullptr, static_cast<size_t>(kXMemClusterBytes),
                                XMemPageSize::Page2MB, &base);
        if (!st.ok()) {
            return st;
        }
    }
    const auto base_value = reinterpret_cast<uintptr_t>(base);
    if (base_value % kXMemClusterBytes != 0) {
        allocator_.Release(base, kXMemClusterBytes);
        return Status::Error(StatusCode::InvalidArgument, "Reserved address is not 2 MB aligned");
    }

    st = allocator_.Commit(base, static_cast<size_t>(kXMemClusterBytes), XMemPageSize::Page2MB);
    if (!st.ok()) {
        allocator_.Release(base, kXMemClusterBytes);
        return st;
    }
    auto* bytes = static_cast<uint8_t*>(base);
    bytes[0] = 0x5A;
    bytes[static_cast<size_t>(kXMemClusterBytes) - 1] = 0xA5;
    if (bytes[0] != 0x5A || bytes[static_cast<size_t>(kXMemClusterBytes) - 1] != 0xA5) {
        allocator_.Release(base, kXMemClusterBytes);
        return Status::Error(StatusCode::DeviceError, "Identity mapping did not read back its own write");
    }

    // Scatter map: two pages, two addresses, one shared page store.
    void* scatter_base = nullptr;
    st = allocator_.Reserve(nullptr, static_cast<size_t>(2 * kXMemPageBytes),
                            XMemPageSize::Page64KB, &scatter_base);
    if (!st.ok()) {
        allocator_.Release(base, kXMemClusterBytes);
        return st;
    }
    std::vector<XMemPfn> pfns;
    st = store_.AllocatePages(2, pfns);
    if (!st.ok()) {
        allocator_.Release(scatter_base, 2 * kXMemPageBytes);
        allocator_.Release(base, kXMemClusterBytes);
        return st;
    }
    auto* scatter = static_cast<uint8_t*>(scatter_base);
    std::vector<std::pair<void*, XMemPfn>> entries{
        {scatter, pfns[0]},
        {scatter + kXMemPageBytes, pfns[1]},
    };
    st = allocator_.MapScatter(entries);
    if (!st.ok()) {
        store_.FreePages(pfns);
        allocator_.Release(scatter_base, 2 * kXMemPageBytes);
        allocator_.Release(base, kXMemClusterBytes);
        return st;
    }
    scatter[0] = 0x11;
    scatter[kXMemPageBytes] = 0x22;
    st = allocator_.Unmap(scatter, 2 * kXMemPageBytes);
    if (!st.ok()) {
        store_.FreePages(pfns);
        allocator_.Release(scatter_base, 2 * kXMemPageBytes);
        allocator_.Release(base, kXMemClusterBytes);
        return st;
    }
    st = allocator_.Map(scatter, pfns);
    if (!st.ok()) {
        store_.FreePages(pfns);
        allocator_.Release(scatter_base, 2 * kXMemPageBytes);
        allocator_.Release(base, kXMemClusterBytes);
        return st;
    }
    const bool scatter_ok = scatter[0] == 0x11 && scatter[kXMemPageBytes] == 0x22;
    allocator_.Unmap(scatter, 2 * kXMemPageBytes);
    store_.FreePages(pfns);
    allocator_.Release(scatter_base, 2 * kXMemPageBytes);
    allocator_.Release(base, kXMemClusterBytes);
    if (!scatter_ok) {
        return Status::Error(StatusCode::DeviceError, "Scatter-mapped pages lost their contents");
    }

    metrics_.BeginFrame();
    metrics_.EndFrame();
    const XMemMetricsSnapshot snapshot =
        metrics_.Snapshot(allocator_.MappedPageCount(), store_.UsedPageCount());

    char buffer[512] = {};
    std::snprintf(buffer, sizeof(buffer),
                  "mode=%s adapter=%s heap=%s staging=%s page_ops=%llu avg_ns=%llu bytes_copied=%llu bytes_copied_frame=%llu",
                  XMemVirtualAllocator::MappingModeName(), XMemAdapterClassName(heap_plan_.adapter_class),
                  heap_plan_.name,
                  heap_plan_.needs_staging_copy ? "yes" : "no",
                  static_cast<unsigned long long>(snapshot.page_ops),
                  static_cast<unsigned long long>(snapshot.page_ops == 0
                                                      ? 0
                                                      : snapshot.page_op_total_ns / snapshot.page_ops),
                  static_cast<unsigned long long>(snapshot.bytes_copied_total),
                  static_cast<unsigned long long>(snapshot.bytes_copied_frame));
    out_summary = buffer;
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// The process-wide physical-page registry (stage F30)
// ---------------------------------------------------------------------------
//
// The registry is portable: a mutex and an ordered map, with no host API behind
// it, so the mapping engine and its Linux host test compile and pass it. The
// page counts are stated in the console's own 64 KiB frames.

namespace {

constexpr uint64_t kRegistryFrameBytes = kXMemPageBytes;

// The shards whose 1 GiB buckets `[base, base + size)` touches. A range that
// spans at least the whole 32-shard cycle is held in every shard; a small one
// is held only in the one or two buckets it covers.
std::vector<uint32_t> RegistryShardsForRange(uint64_t base, uint64_t size) {
    std::vector<uint32_t> shards;
    if (size == 0) {
        return shards;
    }
    const uint64_t first_bucket = base >> XMemPageRegistry::kShardShift;
    uint64_t last_bucket = first_bucket;
    if (size - 1 > std::numeric_limits<uint64_t>::max() - base) {
        last_bucket = std::numeric_limits<uint64_t>::max() >> XMemPageRegistry::kShardShift;
    } else {
        last_bucket = (base + size - 1) >> XMemPageRegistry::kShardShift;
    }
    if (last_bucket - first_bucket + 1 >= XMemPageRegistry::kShardCount) {
        for (uint32_t i = 0; i < XMemPageRegistry::kShardCount; ++i) {
            shards.push_back(i);
        }
        return shards;
    }
    for (uint64_t bucket = first_bucket; bucket <= last_bucket; ++bucket) {
        const uint32_t index = static_cast<uint32_t>(bucket & (XMemPageRegistry::kShardCount - 1));
        if (std::find(shards.begin(), shards.end(), index) == shards.end()) {
            shards.push_back(index);
        }
    }
    std::sort(shards.begin(), shards.end());
    return shards;
}

#if defined(_WIN32)

// Issue #1014: blackwall_core is a static library linked into blackwall.exe,
// xgameruntime.dll and d3d12_xs.dll. Each module gets its own copy of this
// translation unit, so the registry's ranges and frames live in a named
// pagefile mapping keyed by the process id. Every module maps the same page,
// matching the guest_virtual_query control block, and the spin lock in the
// page is the only lock across modules.
constexpr uint32_t kSharedRegistryMaxRanges = 4096;
constexpr uint32_t kSharedRegistryMaxFrames = 1u << 20;
constexpr uint32_t kSharedRegistryNoFrames = 0xFFFFFFFFu;

struct SharedRegistryRange {
    uint64_t base = 0;
    uint64_t size = 0;
    uint64_t pages = 0;
    uint64_t frame_bytes = kXMemPageBytes;
    uint32_t kind = 0;
    uint32_t gpu_visible = 0;
    uint32_t frame_count = 0;
    uint32_t frames_offset = kSharedRegistryNoFrames;
    uint32_t occupied = 0;
    uint32_t reserved = 0;
};

struct SharedRegistryBlock {
    volatile LONG lock;
    SharedRegistryRange ranges[kSharedRegistryMaxRanges];
    uint32_t frames[kSharedRegistryMaxFrames];
    uint8_t used[(kSharedRegistryMaxFrames + 7) / 8];
};

SharedRegistryBlock* SharedRegistryBlockForProcess() {
    static SharedRegistryBlock* block = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallXMemPageRegistry-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedRegistryBlock), name.c_str());
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(SharedRegistryBlock));
            if (view != nullptr) {
                block = static_cast<SharedRegistryBlock*>(view);
            }
            // The mapping handle stays open for the life of the process so the
            // page outlives every module that maps it.
        }
    });
    return block;
}

void LockSharedRegistry(SharedRegistryBlock& block) {
    while (InterlockedCompareExchange(&block.lock, 1, 0) != 0) {
        YieldProcessor();
    }
}

void UnlockSharedRegistry(SharedRegistryBlock& block) { InterlockedExchange(&block.lock, 0); }

bool SharedRegistryFrameUsed(const SharedRegistryBlock& block, uint32_t index) {
    return (block.used[index >> 3] & (1u << (index & 7u))) != 0;
}

void SharedRegistryMarkFrame(SharedRegistryBlock& block, uint32_t index, bool used) {
    const uint8_t bit = static_cast<uint8_t>(1u << (index & 7u));
    if (used) {
        block.used[index >> 3] = static_cast<uint8_t>(block.used[index >> 3] | bit);
    } else {
        block.used[index >> 3] = static_cast<uint8_t>(block.used[index >> 3] & ~bit);
    }
}

bool SharedRegistryAllocateFramesLocked(SharedRegistryBlock& block, uint32_t count,
                                        uint32_t* out_offset) {
    if (count == 0) {
        *out_offset = kSharedRegistryNoFrames;
        return true;
    }
    if (count > kSharedRegistryMaxFrames) {
        return false;
    }
    uint32_t index = 0;
    while (index + count <= kSharedRegistryMaxFrames) {
        bool free_run = true;
        uint32_t offset = 0;
        for (; offset < count; ++offset) {
            if (SharedRegistryFrameUsed(block, index + offset)) {
                free_run = false;
                break;
            }
        }
        if (free_run) {
            for (uint32_t i = 0; i < count; ++i) {
                SharedRegistryMarkFrame(block, index + i, true);
            }
            *out_offset = index;
            return true;
        }
        index += offset + 1;
    }
    return false;
}

void SharedRegistryFreeFramesLocked(SharedRegistryBlock& block, uint32_t offset, uint32_t count) {
    if (offset == kSharedRegistryNoFrames) {
        return;
    }
    for (uint32_t i = 0; i < count && offset + i < kSharedRegistryMaxFrames; ++i) {
        SharedRegistryMarkFrame(block, offset + i, false);
    }
}

void SharedRegistryFreeRangeLocked(SharedRegistryBlock& block, SharedRegistryRange& range) {
    SharedRegistryFreeFramesLocked(block, range.frames_offset, range.frame_count);
    range = SharedRegistryRange{};
}

Status SharedRegistryStoreLocked(SharedRegistryBlock& block, uint64_t base, uint64_t size,
                                 uint32_t kind, bool gpu_visible, const std::vector<XMemPfn>* frames,
                                 uint64_t frame_bytes) {
    const uint32_t frame_count = frames != nullptr ? static_cast<uint32_t>(frames->size()) : 0u;
    uint32_t frames_offset = kSharedRegistryNoFrames;
    if (frame_count != 0 && !SharedRegistryAllocateFramesLocked(block, frame_count, &frames_offset)) {
        return Status::Error(StatusCode::OutOfMemory,
                             "The shared page registry has no room for those frames");
    }
    SharedRegistryRange* slot = nullptr;
    for (uint32_t i = 0; i < kSharedRegistryMaxRanges; ++i) {
        if (block.ranges[i].occupied != 0 && block.ranges[i].base == base) {
            slot = &block.ranges[i];
            SharedRegistryFreeFramesLocked(block, slot->frames_offset, slot->frame_count);
            break;
        }
    }
    if (slot == nullptr) {
        for (uint32_t i = 0; i < kSharedRegistryMaxRanges; ++i) {
            if (block.ranges[i].occupied == 0) {
                slot = &block.ranges[i];
                break;
            }
        }
    }
    if (slot == nullptr) {
        SharedRegistryFreeFramesLocked(block, frames_offset, frame_count);
        return Status::Error(StatusCode::OutOfMemory,
                             "The shared page registry has no room for that range");
    }
    *slot = SharedRegistryRange{};
    slot->base = base;
    slot->size = size;
    slot->pages = (size + kRegistryFrameBytes - 1) / kRegistryFrameBytes;
    slot->frame_bytes = frames != nullptr ? frame_bytes : kXMemPageBytes;
    slot->kind = kind;
    slot->gpu_visible = gpu_visible ? 1u : 0u;
    slot->frame_count = frame_count;
    slot->frames_offset = frames_offset;
    slot->occupied = 1;
    if (frame_count != 0) {
        std::memcpy(block.frames + frames_offset, frames->data(),
                    static_cast<size_t>(frame_count) * sizeof(XMemPfn));
    }
    return Status::Ok();
}

#endif

}  // namespace

XMemPageRegistry::XMemPageRegistry() = default;

Status XMemPageRegistry::Register(uint64_t base, uint64_t size, uint32_t kind, bool gpu_visible) {
    if (size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A registered range names its bytes");
    }
#if defined(_WIN32)
    if (SharedRegistryBlock* block = SharedRegistryBlockForProcess()) {
        LockSharedRegistry(*block);
        const Status stored =
            SharedRegistryStoreLocked(*block, base, size, kind, gpu_visible, nullptr, kXMemPageBytes);
        UnlockSharedRegistry(*block);
        return stored;
    }
#endif
    auto record = std::make_shared<XMemRegisteredRange>();
    record->base = base;
    record->size = size;
    record->pages = (size + kRegistryFrameBytes - 1) / kRegistryFrameBytes;
    record->kind = kind;
    record->gpu_visible = gpu_visible;
    const std::vector<uint32_t> targets = RegistryShardsForRange(base, size);
    // A replacement may have spanned other shards, so every shard is locked in
    // ascending order and the old base is erased from all of them before the
    // new record is placed in the shards it covers.
    std::vector<std::unique_lock<std::mutex>> locks;
    locks.reserve(kShardCount);
    for (uint32_t i = 0; i < kShardCount; ++i) {
        locks.emplace_back(shards_[i].mutex);
    }
    for (Shard& shard : shards_) {
        shard.ranges.erase(base);
    }
    const std::shared_ptr<const XMemRegisteredRange> shared = record;
    for (uint32_t index : targets) {
        shards_[index].ranges[base] = shared;
    }
    return Status::Ok();
}

Status XMemPageRegistry::RegisterPages(uint64_t base,
                                       uint64_t size,
                                       const std::vector<XMemPfn>& frames,
                                       uint64_t frame_bytes,
                                       uint32_t kind,
                                       bool gpu_visible) {
    if (size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A registered range names its bytes");
    }
    if (frame_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A frame table names its frame size");
    }
    const uint64_t pages = (size + frame_bytes - 1) / frame_bytes;
    if (frames.size() != pages) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A frame table covers exactly the pages of its range");
    }
#if defined(_WIN32)
    if (SharedRegistryBlock* block = SharedRegistryBlockForProcess()) {
        LockSharedRegistry(*block);
        const Status stored = SharedRegistryStoreLocked(*block, base, size, kind, gpu_visible,
                                                        &frames, frame_bytes);
        UnlockSharedRegistry(*block);
        return stored;
    }
#endif
    auto record = std::make_shared<XMemRegisteredRange>();
    record->base = base;
    record->size = size;
    record->pages = (size + kRegistryFrameBytes - 1) / kRegistryFrameBytes;
    record->kind = kind;
    record->gpu_visible = gpu_visible;
    record->frame_bytes = frame_bytes;
    record->frames = frames;
    const std::vector<uint32_t> targets = RegistryShardsForRange(base, size);
    std::vector<std::unique_lock<std::mutex>> locks;
    locks.reserve(kShardCount);
    for (uint32_t i = 0; i < kShardCount; ++i) {
        locks.emplace_back(shards_[i].mutex);
    }
    for (Shard& shard : shards_) {
        shard.ranges.erase(base);
    }
    const std::shared_ptr<const XMemRegisteredRange> shared = record;
    for (uint32_t index : targets) {
        shards_[index].ranges[base] = shared;
    }
    return Status::Ok();
}

XMemPfn XMemPageRegistry::PageFrame(uint64_t va) const {
#if defined(_WIN32)
    if (SharedRegistryBlock* block = SharedRegistryBlockForProcess()) {
        LockSharedRegistry(*block);
        uint64_t best_base = 0;
        bool found = false;
        XMemPfn frame = kXMemInvalidPfn;
        for (uint32_t i = 0; i < kSharedRegistryMaxRanges; ++i) {
            const SharedRegistryRange& range = block->ranges[i];
            if (range.occupied == 0 || range.frame_count == 0 || range.frame_bytes == 0) {
                continue;
            }
            if (va < range.base || va - range.base >= range.size) {
                continue;
            }
            if (found && range.base < best_base) {
                continue;
            }
            const uint64_t index = (va - range.base) / range.frame_bytes;
            if (index >= range.frame_count || range.frames_offset == kSharedRegistryNoFrames) {
                continue;
            }
            best_base = range.base;
            found = true;
            frame = block->frames[range.frames_offset + static_cast<uint32_t>(index)];
        }
        UnlockSharedRegistry(*block);
        if (found) {
            return frame;
        }
        return kXMemInvalidPfn;
    }
#endif
    // The range covering `va` was placed in `va`'s own shard because it touches
    // that 1 GiB bucket, so the hot read takes one shard's lock and no other.
    const Shard& shard = shards_[ShardIndexFor(va)];
    std::lock_guard<std::mutex> lock(shard.mutex);
    // A range registered by address alone has no frames, and the walk goes to the
    // range before it, because a page belongs to the last range that starts at or
    // below it and covers it.
    auto it = shard.ranges.upper_bound(va);
    while (it != shard.ranges.begin()) {
        --it;
        const XMemRegisteredRange& range = *it->second;
        if (range.frames.empty() || range.frame_bytes == 0 || va < range.base) {
            continue;
        }
        if (va - range.base >= range.size) {
            // Issue #1013: a smaller range registered inside a larger one ends
            // before `va` while the enclosing range starting at an earlier
            // base still covers it, so the walk keeps going instead of
            // stopping at the first range that does not reach `va`.
            continue;
        }
        const uint64_t index = (va - range.base) / range.frame_bytes;
        if (index >= range.frames.size()) {
            break;
        }
        return range.frames[static_cast<size_t>(index)];
    }
    return kXMemInvalidPfn;
}

Status XMemPageRegistry::Unregister(uint64_t base) {
#if defined(_WIN32)
    if (SharedRegistryBlock* block = SharedRegistryBlockForProcess()) {
        LockSharedRegistry(*block);
        bool erased = false;
        for (uint32_t i = 0; i < kSharedRegistryMaxRanges; ++i) {
            SharedRegistryRange& range = block->ranges[i];
            if (range.occupied != 0 && range.base == base) {
                SharedRegistryFreeRangeLocked(*block, range);
                erased = true;
            }
        }
        UnlockSharedRegistry(*block);
        if (!erased) {
            return Status::Error(StatusCode::NotFound, "No range is registered at that base");
        }
        return Status::Ok();
    }
#endif
    std::vector<std::unique_lock<std::mutex>> locks;
    locks.reserve(kShardCount);
    for (uint32_t i = 0; i < kShardCount; ++i) {
        locks.emplace_back(shards_[i].mutex);
    }
    size_t erased = 0;
    for (Shard& shard : shards_) {
        erased += shard.ranges.erase(base);
    }
    if (erased == 0) {
        return Status::Error(StatusCode::NotFound, "No range is registered at that base");
    }
    return Status::Ok();
}

void XMemPageRegistry::Clear() {
#if defined(_WIN32)
    if (SharedRegistryBlock* block = SharedRegistryBlockForProcess()) {
        LockSharedRegistry(*block);
        for (uint32_t i = 0; i < kSharedRegistryMaxRanges; ++i) {
            SharedRegistryRange& range = block->ranges[i];
            if (range.occupied != 0) {
                SharedRegistryFreeRangeLocked(*block, range);
            }
        }
        UnlockSharedRegistry(*block);
        return;
    }
#endif
    std::vector<std::unique_lock<std::mutex>> locks;
    locks.reserve(kShardCount);
    for (uint32_t i = 0; i < kShardCount; ++i) {
        locks.emplace_back(shards_[i].mutex);
    }
    for (Shard& shard : shards_) {
        shard.ranges.clear();
    }
}

size_t XMemPageRegistry::Count() const {
#if defined(_WIN32)
    if (SharedRegistryBlock* block = SharedRegistryBlockForProcess()) {
        LockSharedRegistry(*block);
        size_t count = 0;
        for (uint32_t i = 0; i < kSharedRegistryMaxRanges; ++i) {
            if (block->ranges[i].occupied != 0) {
                ++count;
            }
        }
        UnlockSharedRegistry(*block);
        return count;
    }
#endif
    std::vector<std::unique_lock<std::mutex>> locks;
    locks.reserve(kShardCount);
    for (uint32_t i = 0; i < kShardCount; ++i) {
        locks.emplace_back(shards_[i].mutex);
    }
    // A range held in several shards is one range, so the count dedupes by base.
    std::set<uint64_t> bases;
    for (const Shard& shard : shards_) {
        for (const auto& entry : shard.ranges) {
            bases.insert(entry.first);
        }
    }
    return bases.size();
}

XMemPageRegistrySnapshot XMemPageRegistry::Snapshot() const {
#if defined(_WIN32)
    if (SharedRegistryBlock* block = SharedRegistryBlockForProcess()) {
        LockSharedRegistry(*block);
        XMemPageRegistrySnapshot snapshot;
        for (uint32_t i = 0; i < kSharedRegistryMaxRanges; ++i) {
            const SharedRegistryRange& range = block->ranges[i];
            if (range.occupied == 0) {
                continue;
            }
            ++snapshot.ranges;
            snapshot.bytes += range.size;
            snapshot.pages += range.pages;
            if (range.gpu_visible != 0) {
                ++snapshot.gpu_ranges;
                snapshot.gpu_bytes += range.size;
            }
            if (range.kind == kXMemPageRegistryKindGpuHeap) {
                ++snapshot.heap_ranges;
            } else {
                ++snapshot.host_ranges;
            }
        }
        UnlockSharedRegistry(*block);
        return snapshot;
    }
#endif
    std::vector<std::unique_lock<std::mutex>> locks;
    locks.reserve(kShardCount);
    for (uint32_t i = 0; i < kShardCount; ++i) {
        locks.emplace_back(shards_[i].mutex);
    }
    std::map<uint64_t, const XMemRegisteredRange*> unique;
    for (const Shard& shard : shards_) {
        for (const auto& entry : shard.ranges) {
            unique.emplace(entry.first, entry.second.get());
        }
    }
    XMemPageRegistrySnapshot snapshot;
    snapshot.ranges = unique.size();
    for (const auto& entry : unique) {
        const XMemRegisteredRange& range = *entry.second;
        snapshot.bytes += range.size;
        snapshot.pages += range.pages;
        if (range.gpu_visible) {
            ++snapshot.gpu_ranges;
            snapshot.gpu_bytes += range.size;
        }
        if (range.kind == kXMemPageRegistryKindGpuHeap) {
            ++snapshot.heap_ranges;
        } else {
            ++snapshot.host_ranges;
        }
    }
    return snapshot;
}

// ---------------------------------------------------------------------------
// The physical-page alias pool (stage F47)
// ---------------------------------------------------------------------------

namespace {

// One shared heaps the packer builds. `frames` holds the physical frame behind
// every page of the heap, zero for a page no placement has taken yet.
struct AliasPoolHeapState {
    std::vector<XMemPfn> frames;
    uint64_t high_water_pages = 0;
};

}  // namespace

Status PlanAliasPoolPacking(const XMemPageRegistry& registry,
                            const std::vector<XMemAliasPoolResource>& resources,
                            const XMemAliasPoolOptions& options,
                            XMemAliasPoolPlan& out) {
    out = XMemAliasPoolPlan{};
    if (options.heap_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A shared heap names its bytes");
    }
    if (options.page_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "An alias pool names the page it packs in");
    }
    const uint64_t heap_pages = options.heap_bytes / options.page_bytes;
    if (heap_pages == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A shared heap holds at least one page");
    }

    std::vector<AliasPoolHeapState> heaps;

    // The first page-aligned offset at which every page of the resource is
    // either free in the heap or backed by the frame the resource names.
    auto try_place = [&](const AliasPoolHeapState& heap, uint64_t pages, uint64_t align_pages,
                         const std::vector<XMemPfn>& frames, uint64_t& out_start,
                         uint64_t& out_aliased_pages) -> bool {
        if (align_pages == 0) {
            align_pages = 1;
        }
        for (uint64_t start = 0; start + pages <= heap_pages; start += align_pages) {
            bool ok = true;
            uint64_t aliased = 0;
            for (uint64_t p = 0; p < pages; ++p) {
                const XMemPfn held = heap.frames[static_cast<size_t>(start + p)];
                if (held == kXMemInvalidPfn) {
                    continue;
                }
                if (frames[static_cast<size_t>(p)] == kXMemInvalidPfn ||
                    frames[static_cast<size_t>(p)] != held) {
                    ok = false;
                    break;
                }
                ++aliased;
            }
            if (!ok) {
                continue;
            }
            out_start = start;
            out_aliased_pages = aliased;
            return true;
        }
        return false;
    };

    for (const XMemAliasPoolResource& resource : resources) {
        if (resource.size == 0) {
            ++out.refused;
            continue;
        }
        if (resource.alignment == 0 || (resource.alignment & (resource.alignment - 1)) != 0) {
            ++out.refused;
            continue;
        }
        const uint64_t pages = (resource.size + options.page_bytes - 1) / options.page_bytes;
        if (pages > heap_pages) {
            ++out.refused;
            continue;
        }
        // The frames the resource's own pages name. A page the registry does not
        // back leaves the resource unproven, and an unproven resource shares no
        // byte with anything, so it takes a heap of its own.
        std::vector<XMemPfn> frames(static_cast<size_t>(pages), kXMemInvalidPfn);
        bool backed = true;
        for (uint64_t p = 0; p < pages; ++p) {
            const uint64_t va = resource.base + p * options.page_bytes;
            frames[static_cast<size_t>(p)] = registry.PageFrame(va);
            if (frames[static_cast<size_t>(p)] == kXMemInvalidPfn) {
                backed = false;
            }
        }
        // Page-aligned offsets are aligned to every smaller power of two, so an
        // alignment under one page needs no special offset; one above a page is
        // counted in pages.
        uint64_t align_pages = 1;
        if (resource.alignment > options.page_bytes) {
            align_pages = resource.alignment / options.page_bytes;
        }

        uint64_t start = 0;
        uint64_t aliased_pages = 0;
        bool placed = false;
        uint32_t heap_index = 0;
        if (backed) {
            for (size_t h = 0; h < heaps.size(); ++h) {
                if (try_place(heaps[h], pages, align_pages, frames, start, aliased_pages)) {
                    placed = true;
                    heap_index = static_cast<uint32_t>(h);
                    break;
                }
            }
        }
        if (!placed) {
            if (options.max_heaps != 0 && heaps.size() >= options.max_heaps) {
                ++out.refused;
                continue;
            }
            AliasPoolHeapState fresh;
            fresh.frames.assign(static_cast<size_t>(heap_pages), kXMemInvalidPfn);
            heaps.push_back(std::move(fresh));
            heap_index = static_cast<uint32_t>(heaps.size() - 1);
            start = 0;
            aliased_pages = 0;
            placed = try_place(heaps.back(), pages, align_pages, frames, start, aliased_pages);
            if (!placed) {
                // A resource that fits an empty heap always places at offset
                // zero; reaching here is a defect in the bound above.
                heaps.pop_back();
                ++out.refused;
                continue;
            }
        }

        AliasPoolHeapState& heap = heaps[heap_index];
        for (uint64_t p = 0; p < pages; ++p) {
            const XMemPfn frame = frames[static_cast<size_t>(p)];
            if (frame != kXMemInvalidPfn) {
                heap.frames[static_cast<size_t>(start + p)] = frame;
            }
        }
        if (start + pages > heap.high_water_pages) {
            heap.high_water_pages = start + pages;
        }

        XMemAliasPoolPlacement placement;
        placement.id = resource.id;
        placement.heap = heap_index;
        placement.heap_offset = start * options.page_bytes;
        placement.size = resource.size;
        placement.aliased_bytes = std::min<uint64_t>(aliased_pages * options.page_bytes, resource.size);
        out.bytes_placed += resource.size;
        out.bytes_aliased += placement.aliased_bytes;
        out.placements.push_back(placement);
    }

    out.heaps = static_cast<uint32_t>(heaps.size());
    for (const AliasPoolHeapState& heap : heaps) {
        out.heap_bytes_used += heap.high_water_pages * options.page_bytes;
    }
    return Status::Ok();
}

XMemPageRegistry& SharedXMemPageRegistry() {
    // Deliberately never destroyed: a shim module can still read the registry
    // (the live run evidence session samples tracked GPU bytes) while the
    // module unloads at process exit, after its function-local statics have
    // been destroyed.
    static XMemPageRegistry* registry = new XMemPageRegistry();
    return *registry;
}

bool SharedXMemPageRegistryHasRangeFromFreshViewForTest(uint64_t base, uint64_t size) {
#if defined(_WIN32)
    const std::wstring name = std::wstring(L"Local\\BlackwallXMemPageRegistry-") +
                              std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedRegistryBlock), name.c_str());
    if (mapping == nullptr) {
        return false;
    }
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedRegistryBlock));
    if (view == nullptr) {
        CloseHandle(mapping);
        return false;
    }
    SharedRegistryBlock& block = *static_cast<SharedRegistryBlock*>(view);
    bool found = false;
    LockSharedRegistry(block);
    for (uint32_t i = 0; i < kSharedRegistryMaxRanges; ++i) {
        const SharedRegistryRange& range = block.ranges[i];
        if (range.occupied != 0 && range.base == base && range.size == size) {
            found = true;
            break;
        }
    }
    UnlockSharedRegistry(block);
    UnmapViewOfFile(view);
    CloseHandle(mapping);
    return found;
#else
    (void)base;
    (void)size;
    return false;
#endif
}

// ---------------------------------------------------------------------------
// The 40-bit GPU virtual address to copy page directory (stage F38)
// ---------------------------------------------------------------------------
//
// One directory holds the page indices whose high bits select it: the space's
// 2^24 pages are split into 256 directories of 2^16, and each directory is a map
// from the low 16 bits of the page index to the frame the page resolves to. A
// directory is made when a page in it is first mapped, so a title that uses one
// end of a 1 TiB space pays for one directory and not for 256.

constexpr uint32_t kGpuVaDirectoryBits = 8;
constexpr uint32_t kGpuVaDirectoryCount = 1u << kGpuVaDirectoryBits;
constexpr uint32_t kGpuVaPageBitsPerDirectory =
    static_cast<uint32_t>(kXMemGpuVaBits - kXMemGpuVaPageShift) - kGpuVaDirectoryBits;
static_assert(kGpuVaPageBitsPerDirectory == 16,
              "the directory split assumes 16 page-index bits per directory");
static_assert(kGpuVaDirectoryCount * (1u << kGpuVaPageBitsPerDirectory) == kXMemGpuVaPageCount,
              "the directories have to cover the whole space");

const char* XMemGpuVaLookupName(XMemGpuVaLookup lookup) noexcept {
    switch (lookup) {
        case XMemGpuVaLookup::Mapped: return "mapped";
        case XMemGpuVaLookup::Unmapped: return "unmapped";
        case XMemGpuVaLookup::OutOfSpace: return "out-of-space";
    }
    return "unknown";
}

bool XMemGpuVaPageDirectory::PageIndexOf(uint64_t gpu_va, uint64_t& out_index) noexcept {
    if (gpu_va >= kXMemGpuVaSpaceBytes) {
        return false;
    }
    out_index = gpu_va >> kXMemGpuVaPageShift;
    return true;
}

Status XMemGpuVaPageDirectory::Map(uint64_t gpu_va, uint64_t bytes,
                                   XMemCopyPage first_copy_page) {
    if (bytes == 0 || first_copy_page == kXMemInvalidCopyPage) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.refused += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "gpu va directory: a zero-length range or an invalid copy frame");
    }
    // A range that would run off the end of the space is refused whole: mapping
    // the part that fits would answer some of the addresses a title meant and
    // silently drop the rest.
    const uint64_t first_page = gpu_va >> kXMemGpuVaPageShift;
    const uint64_t last_byte = gpu_va + bytes - 1;
    if (last_byte < gpu_va || last_byte >= kXMemGpuVaSpaceBytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.refused += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "gpu va directory: the range leaves the 40-bit space");
    }
    const uint64_t last_page = last_byte >> kXMemGpuVaPageShift;
    const uint64_t page_count = last_page - first_page + 1;
    std::lock_guard<std::mutex> lock(mutex_);
    for (uint64_t page = 0; page < page_count; ++page) {
        const uint64_t index = first_page + page;
        const uint32_t directory_index = static_cast<uint32_t>(index >> kGpuVaPageBitsPerDirectory);
        const uint32_t page_in_directory =
            static_cast<uint32_t>(index & ((1ull << kGpuVaPageBitsPerDirectory) - 1));
        // The frame of a page is the frame of the byte it starts at: a range
        // that begins mid-page starts the copy at the frame the caller named, and
        // every page after it takes the next frame.
        const XMemCopyPage copy_page = first_copy_page + page;
        auto [it, inserted] = directories_.try_emplace(directory_index);
        auto& pages = it->second.pages;
        auto existing = pages.find(page_in_directory);
        if (existing != pages.end()) {
            stats_.remaps += 1;
            existing->second = copy_page;
        } else {
            pages.emplace(page_in_directory, copy_page);
            stats_.pages += 1;
            if (inserted) {
                stats_.directories += 1;
            }
        }
    }
    return Status::Ok();
}

Status XMemGpuVaPageDirectory::Unmap(uint64_t gpu_va, uint64_t bytes) {
    if (bytes == 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.refused += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "gpu va directory: a zero-length range");
    }
    const uint64_t last_byte = gpu_va + bytes - 1;
    if (last_byte < gpu_va || last_byte >= kXMemGpuVaSpaceBytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.refused += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "gpu va directory: the range leaves the 40-bit space");
    }
    // A page nothing was mapped for is not an error: a title unmaps the range it
    // holds, and a page of it that was never mapped is simply not there.
    const uint64_t first_page = gpu_va >> kXMemGpuVaPageShift;
    const uint64_t last_page = last_byte >> kXMemGpuVaPageShift;
    std::lock_guard<std::mutex> lock(mutex_);
    for (uint64_t index = first_page; index <= last_page; ++index) {
        const uint32_t directory_index = static_cast<uint32_t>(index >> kGpuVaPageBitsPerDirectory);
        auto it = directories_.find(directory_index);
        if (it == directories_.end()) {
            continue;
        }
        const uint32_t page_in_directory =
            static_cast<uint32_t>(index & ((1ull << kGpuVaPageBitsPerDirectory) - 1));
        if (it->second.pages.erase(page_in_directory) != 0) {
            stats_.pages -= 1;
        }
        if (it->second.pages.empty()) {
            directories_.erase(it);
            stats_.directories -= 1;
        }
    }
    return Status::Ok();
}

XMemGpuVaLookup XMemGpuVaPageDirectory::Lookup(uint64_t gpu_va, XMemGpuVaPage& out) const {
    out = XMemGpuVaPage{};
    uint64_t index = 0;
    if (!PageIndexOf(gpu_va, index)) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.out_of_space += 1;
        return XMemGpuVaLookup::OutOfSpace;
    }
    const uint32_t directory_index = static_cast<uint32_t>(index >> kGpuVaPageBitsPerDirectory);
    const uint32_t page_in_directory =
        static_cast<uint32_t>(index & ((1ull << kGpuVaPageBitsPerDirectory) - 1));
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = directories_.find(directory_index);
    if (it == directories_.end()) {
        stats_.unmapped += 1;
        return XMemGpuVaLookup::Unmapped;
    }
    auto page = it->second.pages.find(page_in_directory);
    if (page == it->second.pages.end()) {
        stats_.unmapped += 1;
        return XMemGpuVaLookup::Unmapped;
    }
    out.copy_page = page->second;
    out.gpu_va = index << kXMemGpuVaPageShift;
    stats_.mapped += 1;
    return XMemGpuVaLookup::Mapped;
}

Status XMemGpuVaPageDirectory::Resolve(uint64_t gpu_va, uint64_t bytes,
                                      std::vector<CopyRun>& out) const {
    out.clear();
    if (bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "gpu va directory: a zero-length range");
    }
    const uint64_t last_byte = gpu_va + bytes - 1;
    if (last_byte < gpu_va || last_byte >= kXMemGpuVaSpaceBytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.refused += 1;
        return Status::Error(StatusCode::InvalidArgument,
                             "gpu va directory: the range leaves the 40-bit space");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    // One pass under one lock. `Lookup` takes the same lock, so the page table is
    // read directly: an access that straddles two pages of one run comes back as
    // one entry rather than one entry per page.
    auto frame_of = [this](uint64_t page_index, XMemCopyPage& out_page) -> bool {
        const uint32_t directory_index =
            static_cast<uint32_t>(page_index >> kGpuVaPageBitsPerDirectory);
        auto it = directories_.find(directory_index);
        if (it == directories_.end()) {
            return false;
        }
        const uint32_t page_in_directory =
            static_cast<uint32_t>(page_index & ((1ull << kGpuVaPageBitsPerDirectory) - 1));
        auto found = it->second.pages.find(page_in_directory);
        if (found == it->second.pages.end()) {
            return false;
        }
        out_page = found->second;
        return true;
    };
    uint64_t cursor = gpu_va;
    while (cursor <= last_byte) {
        const uint64_t page_index = cursor >> kXMemGpuVaPageShift;
        XMemCopyPage first_page = kXMemInvalidCopyPage;
        if (!frame_of(page_index, first_page)) {
            stats_.unmapped += 1;
            out.clear();
            return Status::Error(StatusCode::NotFound,
                                 "gpu va directory: the range names a page nothing is mapped for");
        }
        const uint64_t page_base = page_index << kXMemGpuVaPageShift;
        uint64_t run_end = std::min<uint64_t>(page_base + kXMemGpuVaPageBytes, last_byte + 1);
        // The run continues for as long as the next page resolves to the next
        // frame: a contiguous copy is one command and not one per page.
        while (run_end <= last_byte) {
            const uint64_t next_index = run_end >> kXMemGpuVaPageShift;
            XMemCopyPage next_page = kXMemInvalidCopyPage;
            if (!frame_of(next_index, next_page)) {
                break;
            }
            const uint64_t expected = first_page + (next_index - page_index);
            if (next_page != expected) {
                break;
            }
            run_end = std::min<uint64_t>((next_index << kXMemGpuVaPageShift) + kXMemGpuVaPageBytes,
                                         last_byte + 1);
        }
        stats_.mapped += 1;
        CopyRun run;
        run.gpu_va = cursor;
        run.copy_offset = first_page * kXMemGpuVaPageBytes + (cursor - page_base);
        run.bytes = run_end - cursor;
        out.push_back(run);
        cursor = run_end;
    }
    return Status::Ok();
}

void XMemGpuVaPageDirectory::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    directories_.clear();
    stats_ = XMemGpuVaDirectoryStats{};
}

size_t XMemGpuVaPageDirectory::PageCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<size_t>(stats_.pages);
}

XMemGpuVaDirectoryStats XMemGpuVaPageDirectory::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

XMemRuntime& SharedXMemRuntime() {
    // Initialized once, under the language's own guard, so two threads that reach
    // this at the same time get one runtime and a title's device creation cannot
    // initialize it twice. The runtime owns a page store and an allocator, so it
    // is neither copyable nor movable; it is made on the heap once and lives for
    // the process, which is the lifetime the runner gives a title's memory.
    static XMemRuntime* runtime = []() {
        auto* created = new XMemRuntime();
        created->Initialize(QueryXMemAdapterMemoryInfo());
        return created;
    }();
    return *runtime;
}

// ---------------------------------------------------------------------------
// The GPU fault-logging UAV and the speculative page preparation (stage F76)
// ---------------------------------------------------------------------------

void XMemGpuVaFaultBuffer::Record(uint64_t gpu_va) {
    uint64_t page = 0;
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.recorded += 1;
    // An address outside the 40-bit space, or the null address, names no GPU
    // page, so there is no page base to log and nothing the host could map
    // back later. The null refusal is the same one the speculative
    // preparation makes: address zero is a null pointer, not a page.
    if (gpu_va == 0 || !XMemGpuVaPageDirectory::PageIndexOf(gpu_va, page)) {
        stats_.dropped += 1;
        return;
    }
    page <<= kXMemGpuVaPageShift;
    if (seen_.find(page) != seen_.end()) {
        stats_.duplicates += 1;
        return;
    }
    if (pages_.size() >= kCapacity) {
        // The log is full. The new page is dropped rather than the oldest one
        // evicted: what is already logged is still waiting for its readback,
        // and a full log is itself the diagnosis.
        stats_.dropped += 1;
        return;
    }
    pages_.push_back(page);
    seen_.insert(page);
    stats_.pages += 1;
}

void XMemGpuVaFaultBuffer::Drain(std::vector<uint64_t>& out_pages) {
    std::lock_guard<std::mutex> lock(mutex_);
    out_pages.clear();
    out_pages.swap(pages_);
    seen_.clear();
    stats_.drained += out_pages.size();
}

size_t XMemGpuVaFaultBuffer::Pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pages_.size();
}

XMemGpuVaFaultStats XMemGpuVaFaultBuffer::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

const char* XMemGpuVaPrepName(XMemGpuVaPrep prep) noexcept {
    switch (prep) {
        case XMemGpuVaPrep::AlreadyMapped: return "already-mapped";
        case XMemGpuVaPrep::Mapped: return "mapped";
        case XMemGpuVaPrep::Unowned: return "unowned";
        case XMemGpuVaPrep::NotGpuVa: return "not-gpu-va";
    }
    return "unknown";
}

XMemGpuVaPrep SpeculativelyPrepareGpuVaPage(XMemGpuVaPageDirectory& directory,
                                            uint64_t gpu_va,
                                            const XMemGpuVaCopyPageResolver& owner_copy_page) {
    uint64_t page_index = 0;
    if (gpu_va == 0 || !XMemGpuVaPageDirectory::PageIndexOf(gpu_va, page_index)) {
        return XMemGpuVaPrep::NotGpuVa;
    }
    XMemGpuVaPage page;
    if (directory.Lookup(gpu_va, page) == XMemGpuVaLookup::Mapped) {
        return XMemGpuVaPrep::AlreadyMapped;
    }
    // Nothing holds the page, or the caller passed no resolver: that is the
    // miss the fault buffer exists for, and the directory is left as it was.
    if (!owner_copy_page) {
        return XMemGpuVaPrep::Unowned;
    }
    const XMemCopyPage copy_page = owner_copy_page(gpu_va);
    if (copy_page == kXMemInvalidCopyPage) {
        return XMemGpuVaPrep::Unowned;
    }
    // The one page the candidate names, at its own address: a speculative
    // candidate that was a guess costs one directory entry, and the page's
    // bytes are the owner's own frame, so the access reads what the owner holds.
    const uint64_t page_base = page_index << kXMemGpuVaPageShift;
    if (!directory.Map(page_base, kXMemGpuVaPageBytes, copy_page).ok()) {
        return XMemGpuVaPrep::Unowned;
    }
    return XMemGpuVaPrep::Mapped;
}

XMemGpuVaBackfillReport BackfillGpuVaFaultPages(
    XMemGpuVaPageDirectory& directory, XMemGpuVaFaultBuffer& faults,
    const XMemGpuVaCopyPageResolver& owner_copy_page) {
    XMemGpuVaBackfillReport report;
    std::vector<uint64_t> pages;
    faults.Drain(pages);
    report.pages = pages.size();
    for (const uint64_t page_base : pages) {
        switch (SpeculativelyPrepareGpuVaPage(directory, page_base, owner_copy_page)) {
            case XMemGpuVaPrep::AlreadyMapped:
                report.already_mapped += 1;
                break;
            case XMemGpuVaPrep::Mapped:
                report.mapped += 1;
                break;
            case XMemGpuVaPrep::Unowned:
                report.unresolved += 1;
                break;
            case XMemGpuVaPrep::NotGpuVa:
                // A page base the fault log rounded itself cannot be outside
                // the space; the branch is here so the report stays honest
                // about a page it did nothing with.
                break;
        }
    }
    return report;
}

// ---------------------------------------------------------------------------
// The 4-class DXGI VRAM budget (stage F48)
// ---------------------------------------------------------------------------

const char* VramBudgetClassName(VramBudgetClass cls) noexcept {
    switch (cls) {
        case VramBudgetClass::kCache: return "cache";
        case VramBudgetClass::kPlaceable: return "placeable";
        case VramBudgetClass::kTitleDemand: return "title-demand";
        case VramBudgetClass::kRequired: return "required";
        case VramBudgetClass::Count: break;
    }
    return "required";
}

namespace {

uint32_t VramBudgetRank(VramBudgetClass cls) noexcept {
    // Count is not a class a reservation can hold; it is ranked last so a
    // malformed value never becomes an eviction candidate.
    const uint32_t rank = static_cast<uint32_t>(cls);
    return rank < static_cast<uint32_t>(VramBudgetClass::Count) ? rank : 3u;
}

}  // namespace

uint64_t VramBudgetLimit(const VramBudgetInfo& info, const VramBudgetOptions& options) noexcept {
    const uint64_t base = info.budget_bytes != 0 ? info.budget_bytes : options.hard_ceiling_bytes;
    if (base == 0) {
        // A device that answered no budget and a caller with no ceiling leave the
        // pool unknown, and an unknown pool is not a reason to refuse anything.
        return 0;
    }
    uint32_t permille = options.margin_permille;
    if (permille > 1000u) {
        permille = 1000u;
    }
    // The split keeps the multiply from overflowing a byte count near the top of
    // the range while still rounding the way a single scale would.
    return (base / 1000ull) * permille + ((base % 1000ull) * permille) / 1000ull;
}

VramBudgetPlan PlanVramBudgetReservation(const VramBudgetInfo& info,
                                         const VramBudgetOptions& options,
                                         const std::vector<VramReservation>& held,
                                         VramBudgetClass request_class,
                                         uint64_t request_bytes) {
    VramBudgetPlan plan;
    plan.limit_bytes = VramBudgetLimit(info, options);
    plan.requested_bytes = request_bytes;

    if (request_bytes == 0) {
        plan.admit = true;
        return plan;
    }

    // A request that cannot fit even an empty pool is refused rather than paid
    // for with the eviction of every lower class.
    if (plan.limit_bytes != 0 && request_bytes > plan.limit_bytes) {
        plan.shortfall_bytes = request_bytes - plan.limit_bytes;
        return plan;
    }
    if (plan.limit_bytes == 0) {
        plan.admit = true;
        return plan;
    }

    uint64_t used_total = 0;
    for (const VramReservation& reservation : held) {
        used_total += reservation.bytes;
    }
    if (used_total + request_bytes <= plan.limit_bytes) {
        plan.admit = true;
        return plan;
    }

    const uint64_t over = used_total + request_bytes - plan.limit_bytes;
    // Walk the ranks a reservation of this class may evict, lowest first, and
    // within a rank the order the reservations were made. A reservation stands
    // for one GPU object, so it is evicted whole: freeing part of a resource is
    // not something the caller can do.
    std::vector<uint64_t> evicted_bytes_by_class(static_cast<size_t>(VramBudgetClass::Count), 0);
    uint64_t remaining = over;
    const uint32_t request_rank = VramBudgetRank(request_class);
    for (uint32_t rank = 0; rank < static_cast<uint32_t>(VramBudgetClass::Count) && remaining != 0;
         ++rank) {
        if (rank >= request_rank) {
            break;
        }
        for (const VramReservation& reservation : held) {
            if (remaining == 0) {
                break;
            }
            if (VramBudgetRank(reservation.cls) != rank) {
                continue;
            }
            const uint64_t freed = reservation.bytes;
            remaining = remaining > freed ? remaining - freed : 0;
            evicted_bytes_by_class[rank] += freed;
            VramEvictedReservation evicted;
            evicted.id = reservation.id;
            evicted.cls = reservation.cls;
            evicted.bytes = freed;
            plan.evicted.push_back(evicted);
            plan.evicted_total += freed;
        }
    }

    if (remaining != 0) {
        // Even every class this request may evict is not enough.
        plan.evicted.clear();
        plan.evicted_total = 0;
        plan.shortfall_bytes = remaining;
        return plan;
    }

    for (size_t i = 0; i < evicted_bytes_by_class.size(); ++i) {
        plan.evicted_by_class[i] = evicted_bytes_by_class[i];
    }
    plan.admit = true;
    return plan;
}

VramBudgetPlan PlanVramBudgetReclaim(const VramBudgetInfo& info,
                                     const VramBudgetOptions& options,
                                     const std::vector<VramReservation>& held,
                                     VramBudgetClass highest_evictable) {
    VramBudgetPlan plan;
    plan.limit_bytes = VramBudgetLimit(info, options);
    plan.requested_bytes = 0;

    if (plan.limit_bytes == 0) {
        // An unknown budget is not a reason to evict.
        plan.admit = true;
        return plan;
    }

    uint64_t used_total = 0;
    for (const VramReservation& reservation : held) {
        used_total += reservation.bytes;
    }
    if (used_total <= plan.limit_bytes) {
        plan.admit = true;
        return plan;
    }

    const uint64_t over = used_total - plan.limit_bytes;
    std::vector<uint64_t> evicted_bytes_by_class(static_cast<size_t>(VramBudgetClass::Count), 0);
    uint64_t remaining = over;
    const uint32_t bound_rank = VramBudgetRank(highest_evictable);
    for (uint32_t rank = 0; rank < bound_rank && remaining != 0; ++rank) {
        for (const VramReservation& reservation : held) {
            if (remaining == 0) {
                break;
            }
            if (VramBudgetRank(reservation.cls) != rank) {
                continue;
            }
            const uint64_t freed = reservation.bytes;
            remaining = remaining > freed ? remaining - freed : 0;
            evicted_bytes_by_class[rank] += freed;
            VramEvictedReservation evicted;
            evicted.id = reservation.id;
            evicted.cls = reservation.cls;
            evicted.bytes = freed;
            plan.evicted.push_back(evicted);
            plan.evicted_total += freed;
        }
    }

    for (size_t i = 0; i < evicted_bytes_by_class.size(); ++i) {
        plan.evicted_by_class[i] = evicted_bytes_by_class[i];
    }
    // A reclaim that could not free the whole gap still stands: the bytes it did
    // free are bytes back, and the caller decides whether the rest is a refusal.
    plan.admit = true;
    plan.shortfall_bytes = remaining;
    return plan;
}

VramBudgetTracker::VramBudgetTracker(VramBudgetOptions options) : options_(options) {}

void VramBudgetTracker::Configure(const VramBudgetInfo& info, VramBudgetOptions options) {
    std::lock_guard<std::mutex> lock(mutex_);
    info_ = info;
    options_ = options;
}

VramBudgetPlan VramBudgetTracker::Plan(VramBudgetClass cls, uint64_t bytes) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return PlanVramBudgetReservation(info_, options_, held_, cls, bytes);
}

VramBudgetPlan VramBudgetTracker::Reserve(VramBudgetClass cls, uint64_t id, uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    // An id names one reservation. Re-reserving it takes the old bytes out of the
    // ledger first, so the plan measures the replacement and not a double count,
    // and so the reservation being replaced is never its own eviction candidate.
    bool replaced = false;
    size_t replaced_slot = 0;
    VramReservation replaced_reservation;
    for (size_t i = 0; i < held_.size(); ++i) {
        if (held_[i].id != id) {
            continue;
        }
        replaced = true;
        replaced_slot = i;
        replaced_reservation = held_[i];
        held_.erase(held_.begin() + static_cast<std::ptrdiff_t>(i));
        break;
    }
    VramBudgetPlan plan = PlanVramBudgetReservation(info_, options_, held_, cls, bytes);
    if (!plan.admit) {
        // A refused replacement leaves the ledger as it was, which for a
        // replacement means putting the old reservation back where it was so the
        // eviction order does not change.
        if (replaced) {
            held_.insert(held_.begin() + static_cast<std::ptrdiff_t>(replaced_slot),
                         replaced_reservation);
        }
        ++stats_.refused;
        stats_.refused_bytes += bytes;
        return plan;
    }
    if (replaced) {
        ++stats_.replaced;
    }
    if (bytes == 0) {
        return plan;
    }

    // Apply the eviction the plan named, then add the reservation. A reservation
    // that is only partly evicted is assumed to stand for one GPU object, so the
    // whole object is named and the whole object is dropped.
    if (!plan.evicted.empty()) {
        std::vector<uint64_t> evict_ids;
        evict_ids.reserve(plan.evicted.size());
        for (const VramEvictedReservation& evicted : plan.evicted) {
            evict_ids.push_back(evicted.id);
        }
        std::vector<VramReservation> kept;
        kept.reserve(held_.size());
        for (const VramReservation& reservation : held_) {
            bool drop = false;
            for (uint64_t evict_id : evict_ids) {
                if (reservation.id == evict_id) {
                    drop = true;
                    break;
                }
            }
            if (!drop) {
                kept.push_back(reservation);
            }
        }
        held_.swap(kept);
        stats_.evictions += plan.evicted.size();
        stats_.evicted_bytes += plan.evicted_total;
    }

    VramReservation reservation;
    reservation.id = id;
    reservation.cls = cls;
    reservation.bytes = bytes;
    held_.push_back(reservation);
    ++stats_.reservations;
    return plan;
}

VramBudgetPlan VramBudgetTracker::PlanReclaim(VramBudgetClass highest_evictable) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return PlanVramBudgetReclaim(info_, options_, held_, highest_evictable);
}

VramBudgetPlan VramBudgetTracker::Reclaim(VramBudgetClass highest_evictable) {
    std::lock_guard<std::mutex> lock(mutex_);
    VramBudgetPlan plan = PlanVramBudgetReclaim(info_, options_, held_, highest_evictable);
    if (plan.evicted.empty()) {
        return plan;
    }
    std::vector<uint64_t> evict_ids;
    evict_ids.reserve(plan.evicted.size());
    for (const VramEvictedReservation& evicted : plan.evicted) {
        evict_ids.push_back(evicted.id);
    }
    // A reclaim is exactly the ids it named, so the ledger keeps everything else
    // even when two reservations share a class.
    std::vector<VramReservation> kept;
    kept.reserve(held_.size());
    for (const VramReservation& reservation : held_) {
        bool drop = false;
        for (uint64_t evict_id : evict_ids) {
            if (reservation.id == evict_id) {
                drop = true;
                break;
            }
        }
        if (!drop) {
            kept.push_back(reservation);
        }
    }
    held_.swap(kept);
    ++stats_.reclaims;
    stats_.reclaimed_bytes += plan.evicted_total;
    return plan;
}

bool VramBudgetTracker::Release(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = held_.begin(); it != held_.end(); ++it) {
        if (it->id == id) {
            held_.erase(it);
            ++stats_.releases;
            return true;
        }
    }
    return false;
}

uint64_t VramBudgetTracker::UsedBytes(VramBudgetClass cls) const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t used = 0;
    for (const VramReservation& reservation : held_) {
        if (reservation.cls == cls) {
            used += reservation.bytes;
        }
    }
    return used;
}

uint64_t VramBudgetTracker::UsedBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t used = 0;
    for (const VramReservation& reservation : held_) {
        used += reservation.bytes;
    }
    return used;
}

uint64_t VramBudgetTracker::LimitBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return VramBudgetLimit(info_, options_);
}

VramBudgetInfo VramBudgetTracker::Info() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return info_;
}

VramBudgetOptions VramBudgetTracker::Options() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return options_;
}

size_t VramBudgetTracker::ReservationCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return held_.size();
}

VramBudgetTracker::Stats VramBudgetTracker::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

// ---------------------------------------------------------------------------
// The unified XMem buddy arena (stage F77)
// ---------------------------------------------------------------------------

uint32_t XMemBuddyArena::DepthForBytes(uint32_t bytes) const {
    // bytes is already rounded up to 4 KiB and capped at 64 KiB by the caller;
    // depth 4 is a 4 KiB leaf, depth 0 the whole 64 KiB page.
    uint32_t depth = 0;
    uint32_t block = kMaxBlockBytes;
    while (block > bytes && depth < kDepthCount - 1) {
        block >>= 1;
        ++depth;
    }
    return depth;
}

uint32_t XMemBuddyArena::LeafIndex(uint32_t node, uint32_t depth) {
    // A node at `depth` covers 2^(4-depth) leaves; the first node of its depth
    // row covers leaf 0, so the leaf offset is (node - 2^depth) * 2^(4-depth).
    const uint32_t row_base = 1u << depth;
    const uint32_t span = 1u << (kDepthCount - 1 - depth);
    return (node - row_base) * span;
}

bool XMemBuddyArena::Initialize(const Options& options, XMemArenaHost host) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (options.capacity_bytes == 0 || options.capacity_bytes % kMaxBlockBytes != 0) {
        return false;
    }
    // The bookkeeping addresses every 4 KiB leaf of every page as an offset
    // from the base; keep the arena inside what a uint32 offset of leaf units
    // names.
    const uint64_t pages = options.capacity_bytes / kMaxBlockBytes;
    if (pages > (uint64_t{1} << 32) / kLeavesPerPage) {
        return false;
    }
    capacity_bytes_ = options.capacity_bytes;
    pages_.assign(static_cast<size_t>(pages), Page{});
    // Every page starts as one whole free 64 KiB block: the root node free.
    for (Page& page : pages_) {
        page.free_mask = 1u << 1;
    }
    host_ = std::move(host);
    live_.clear();
    stats_ = XMemBuddyArenaStats{};
    generation_ = 0;
    return true;
}

void XMemBuddyArena::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < pages_.size(); ++i) {
        Page& page = pages_[i];
        if (page.committed && host_.decommit) {
            host_.decommit(static_cast<uint64_t>(i) * kMaxBlockBytes, kMaxBlockBytes);
            stats_.decommit_calls += 1;
            stats_.decommit_bytes += kMaxBlockBytes;
        }
        page = Page{};
    }
    live_.clear();
}

bool XMemBuddyArena::Allocate(uint32_t bytes, XMemArenaLease* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (out == nullptr || bytes == 0 || bytes > kMaxBlockBytes) {
        stats_.refused += 1;
        return false;
    }
    const uint32_t rounded = (bytes + kMinBlockBytes - 1) & ~(kMinBlockBytes - 1);
    const uint32_t depth = DepthForBytes(rounded);
    // First fit: the shallowest free block that covers the size, lowest page
    // first. Depth `depth` first, then the shallower rows, so a free block of
    // the right size is never split for nothing.
    for (uint32_t d = depth;; --d) {
        for (size_t i = 0; i < pages_.size(); ++i) {
            Page& page = pages_[i];
            const uint32_t row_base = 1u << d;
            const uint32_t row_top = 1u << (d + 1);
            for (uint32_t node = row_base; node < row_top; ++node) {
                if ((page.free_mask & (1u << node)) == 0) {
                    continue;
                }
                // Split down to the depth asked, then hand out the left path.
                while (d < depth) {
                    page.free_mask &= ~(1u << node);
                    page.split_mask |= (1u << node);
                    const uint32_t right = node * 2 + 1;
                    page.free_mask |= (1u << right);
                    stats_.splits += 1;
                    node = node * 2;
                    ++d;
                }
                page.free_mask &= ~(1u << node);
                const uint64_t offset = static_cast<uint64_t>(i) * kMaxBlockBytes +
                                        static_cast<uint64_t>(LeafIndex(node, depth)) * kMinBlockBytes;
                // Commit every page the block covers that is not in use yet.
                const uint64_t first_page = offset / kMaxBlockBytes;
                const uint64_t last_page = (offset + rounded - 1) / kMaxBlockBytes;
                for (uint64_t p = first_page; p <= last_page; ++p) {
                    Page& covered = pages_[static_cast<size_t>(p)];
                    if (!covered.committed) {
                        if (host_.commit && !host_.commit(p * kMaxBlockBytes, kMaxBlockBytes)) {
                            // Roll this hand-out back: nothing was handed out,
                            // so the tree is put back the way it was found.
                            uint32_t back = node;
                            uint32_t back_depth = depth;
                            while (true) {
                                if (back != 1) {
                                    const uint32_t parent = back / 2;
                                    const uint32_t sibling = back ^ 1;
                                    if ((page.free_mask & (1u << sibling)) != 0 &&
                                        (page.split_mask & (1u << parent)) != 0) {
                                        page.free_mask &= ~((1u << back) | (1u << sibling));
                                        page.split_mask &= ~(1u << parent);
                                        page.free_mask |= (1u << parent);
                                        back = parent;
                                        --back_depth;
                                        continue;
                                    }
                                }
                                break;
                            }
                            page.free_mask |= (1u << back);
                            stats_.refused += 1;
                            return false;
                        }
                        covered.committed = true;
                        stats_.commit_calls += 1;
                        stats_.commit_bytes += kMaxBlockBytes;
                    }
                    covered.live += 1;
                }
                const uint32_t taken_generation = ++generation_;
                live_[offset] = Live{rounded, taken_generation};
                *out = XMemArenaLease{offset, rounded, taken_generation};
                stats_.handouts += 1;
                return true;
            }
        }
        if (d == 0) break;
    }
    stats_.refused += 1;
    return false;
}

bool XMemBuddyArena::Release(const XMemArenaLease& lease) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = live_.find(lease.offset);
    if (it == live_.end() || it->second.bytes != lease.bytes ||
        it->second.generation != lease.generation) {
        stats_.stale_leases += 1;
        return false;
    }
    const uint32_t rounded = it->second.bytes;
    live_.erase(it);
    const uint64_t page_index = lease.offset / kMaxBlockBytes;
    Page& page = pages_[static_cast<size_t>(page_index)];
    const uint32_t depth = DepthForBytes(rounded);
    const uint32_t leaves = 1u << (kDepthCount - 1 - depth);
    const uint32_t first_leaf =
        static_cast<uint32_t>((lease.offset % kMaxBlockBytes) / kMinBlockBytes);
    // The node that names this block: the leaf row entry that covers it.
    uint32_t node = (1u << depth) + first_leaf / leaves;
    uint32_t d = depth;
    page.free_mask |= (1u << node);
    // Coalesce upward while the buddy is a whole free block too.
    while (node > 1) {
        const uint32_t parent = node / 2;
        const uint32_t buddy = node ^ 1;
        if ((page.free_mask & (1u << buddy)) == 0 ||
            (page.split_mask & (1u << parent)) == 0) {
            break;
        }
        page.free_mask &= ~((1u << node) | (1u << buddy));
        page.split_mask &= ~(1u << parent);
        page.free_mask |= (1u << parent);
        stats_.coalesced += 1;
        node = parent;
        --d;
    }
    // Drop one live reference from every page the block covers; a page this
    // emptied is decommitted, which is what makes a late read fault instead of
    // answering reused bytes.
    const uint64_t last_page = (lease.offset + rounded - 1) / kMaxBlockBytes;
    for (uint64_t p = page_index; p <= last_page; ++p) {
        Page& covered = pages_[static_cast<size_t>(p)];
        if (covered.live > 0) covered.live -= 1;
        if (covered.live == 0 && covered.committed) {
            if (host_.decommit) {
                host_.decommit(p * kMaxBlockBytes, kMaxBlockBytes);
            }
            covered.committed = false;
            stats_.decommit_calls += 1;
            stats_.decommit_bytes += kMaxBlockBytes;
        }
    }
    stats_.releases += 1;
    return true;
}

bool XMemBuddyArena::ValidateLease(const XMemArenaLease& lease) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = live_.find(lease.offset);
    if (it == live_.end() || it->second.bytes != lease.bytes ||
        it->second.generation != lease.generation) {
        stats_.stale_leases += 1;
        return false;
    }
    return true;
}

uint64_t XMemBuddyArena::CommittedBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t committed = 0;
    for (const Page& page : pages_) {
        if (page.committed) committed += kMaxBlockBytes;
    }
    return committed;
}

uint64_t XMemBuddyArena::LiveBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t live = 0;
    for (const auto& entry : live_) {
        live += entry.second.bytes;
    }
    return live;
}

size_t XMemBuddyArena::LiveCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return live_.size();
}

bool XMemBuddyArenaSwitchIsOn(const char* value) noexcept {
    return value != nullptr && value[0] == '1';
}

}  // namespace blackwall
