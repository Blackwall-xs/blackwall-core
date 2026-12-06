#include "blackwall/kernel/xmem_mapping.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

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
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace blackwall {

namespace {

constexpr uint64_t kGranularity = kXMemPageBytes;

uint64_t AlignUp(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

uintptr_t AlignUpPtr(uintptr_t value, uint64_t alignment) {
    return static_cast<uintptr_t>(AlignUp(static_cast<uint64_t>(value), alignment));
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

#else

bool ReservePlaceholder(uintptr_t, size_t) { return false; }
void ReleasePlaceholder(uintptr_t) {}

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

void XMemMetrics::BeginFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    bytes_copied_frame_ = 0;
}

void XMemMetrics::EndFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++frames_;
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
    out.bytes_copied_frame = bytes_copied_frame_;
    out.frames = frames_;
    out.mapped_pages = mapped_pages;
    out.used_pfns = used_pfns;
    return out;
}

void XMemMetrics::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& stats : ops_) {
        stats = XMemPageOpStats{};
    }
    bytes_copied_total_ = 0;
    bytes_copied_frame_ = 0;
    frames_ = 0;
}

// ---------------------------------------------------------------------------
// Physical page frame store
// ---------------------------------------------------------------------------

XMemPhysicalPageStore::XMemPhysicalPageStore(uint64_t capacity_bytes) {
    const uint64_t minimum = static_cast<uint64_t>(kXMemClusterPages) * kXMemPageBytes;
    const uint64_t bytes = std::max(capacity_bytes, minimum);
    cluster_count_ = static_cast<size_t>(AlignUp(bytes, kXMemClusterBytes) / kXMemClusterBytes);
    capacity_pages_ = cluster_count_ * kXMemClusterPages;
    clusters_.resize(cluster_count_);
    // PFN 0 is the invalid frame and is never handed out.
    clusters_[0].used_mask = 1u;
    used_pages_ = 1;
}

XMemPhysicalPageStore::~XMemPhysicalPageStore() {
    for (auto& cluster : clusters_) {
        if (cluster.section) {
#if defined(_WIN32)
            CloseHandle(static_cast<HANDLE>(cluster.section));
#else
            std::free(cluster.section);
#endif
            cluster.section = nullptr;
        }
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
        return AllocateCluster(out_pfns);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    out_pfns.reserve(page_count);
    // Prefer partially used clusters so small allocations do not spread.
    for (size_t cluster = 1; cluster < cluster_count_ && out_pfns.size() < page_count; ++cluster) {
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
    for (size_t cluster = 1; cluster < cluster_count_ && out_pfns.size() < page_count; ++cluster) {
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
    std::lock_guard<std::mutex> lock(mutex_);
    for (XMemPfn pfn : pfns) {
        if (pfn == kXMemInvalidPfn || pfn >= capacity_pages_) {
            return Status::Error(StatusCode::InvalidArgument, "PFN is outside the page store");
        }
        const size_t cluster = pfn / kXMemClusterPages;
        const uint32_t bit = 1u << (pfn % kXMemClusterPages);
        if ((clusters_[cluster].used_mask & bit) == 0) {
            return Status::Error(StatusCode::InvalidArgument, "PFN is not allocated");
        }
    }
    for (XMemPfn pfn : pfns) {
        const size_t cluster = pfn / kXMemClusterPages;
        clusters_[cluster].used_mask &= ~(1u << (pfn % kXMemClusterPages));
        --used_pages_;
        if (clusters_[cluster].used_mask == 0 && clusters_[cluster].section) {
#if defined(_WIN32)
            CloseHandle(static_cast<HANDLE>(clusters_[cluster].section));
#else
            std::free(clusters_[cluster].section);
#endif
            clusters_[cluster].section = nullptr;
        }
    }
    return Status::Ok();
}

void* XMemPhysicalPageStore::ClusterSection(XMemPfn pfn) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pfn == kXMemInvalidPfn || pfn >= capacity_pages_) {
        return nullptr;
    }
    const size_t cluster = pfn / kXMemClusterPages;
    if (clusters_[cluster].section) {
        return clusters_[cluster].section;
    }
#if defined(_WIN32)
    constexpr DWORD kHigh = static_cast<DWORD>(kXMemClusterBytes >> 32);
    constexpr DWORD kLow = static_cast<DWORD>(kXMemClusterBytes & 0xFFFFFFFFu);
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                        kHigh, kLow, nullptr);
    if (!section) {
        return nullptr;
    }
    clusters_[cluster].section = static_cast<void*>(section);
#else
    void* buffer = std::calloc(1, static_cast<size_t>(kXMemClusterBytes));
    if (!buffer) {
        return nullptr;
    }
    clusters_[cluster].section = buffer;
#endif
    return clusters_[cluster].section;
}

Status XMemPhysicalPageStore::CopyToFromStore(bool to_store, XMemPfn pfn, void* buffer, size_t bytes) {
    if (pfn == kXMemInvalidPfn || pfn >= capacity_pages_) {
        return Status::Error(StatusCode::InvalidArgument, "PFN is outside the page store");
    }
    if (bytes > kXMemPageBytes) {
        return Status::Error(StatusCode::InvalidArgument, "A page copy cannot cross a 64 KB frame");
    }
    void* section = ClusterSection(pfn);
    if (!section) {
        return Status::Error(StatusCode::OutOfMemory, "Physical page store backing is unavailable");
    }
    const size_t cluster = pfn / kXMemClusterPages;
    const size_t page_in_cluster = pfn % kXMemClusterPages;
    const size_t offset = page_in_cluster * kXMemPageBytes;
#if defined(_WIN32)
    const DWORD hi = static_cast<DWORD>((static_cast<uint64_t>(offset) >> 32) & 0xFFFFFFFFu);
    const DWORD lo = static_cast<DWORD>(offset & 0xFFFFFFFFu);
    void* view = MapViewOfFile(static_cast<HANDLE>(section),
                               to_store ? FILE_MAP_WRITE : FILE_MAP_READ, hi, lo, bytes);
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
    auto* base = static_cast<uint8_t*>(clusters_[cluster].section);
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
// Virtual allocator
// ---------------------------------------------------------------------------

XMemVirtualAllocator::XMemVirtualAllocator(XMemPhysicalPageStore& store, XMemMetrics& metrics)
    : store_(store), metrics_(metrics) {}

XMemVirtualAllocator::~XMemVirtualAllocator() {
    std::vector<uintptr_t> bases;
    for (const auto& [base, region] : regions_) {
        (void)region;
        bases.push_back(base);
    }
    for (uintptr_t base : bases) {
        const size_t size = regions_[base].size;
        const bool exact = regions_[base].exact;
#if defined(_WIN32)
        if (exact) {
            for (uintptr_t p = base; p < base + size; p += kGranularity) {
                ReleasePlaceholder(p);
            }
        } else {
            VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
        }
#else
        (void)exact;
        munmap(reinterpret_cast<void*>(base), size);
#endif
    }
    regions_.clear();
    pages_.clear();
}

bool XMemVirtualAllocator::ExactHostVaSupported() noexcept {
#if defined(_WIN32)
    return MappingApi().exact();
#else
    return false;
#endif
}

const char* XMemVirtualAllocator::MappingModeName() noexcept {
    return ExactHostVaSupported() ? "exact-host-va" : "identity-copy-fallback";
}

uintptr_t XMemVirtualAllocator::ChooseFreeVa(size_t size) const {
    uintptr_t candidate = AlignUpPtr(next_va_, kGranularity);
    while (true) {
        bool overlaps = false;
        for (const auto& [base, region] : regions_) {
            const uintptr_t end = base + region.size;
            if (candidate < end && base < candidate + size) {
                overlaps = true;
                candidate = AlignUpPtr(end, kGranularity);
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
    const size_t aligned_size = static_cast<size_t>(AlignUp(size, alignment));
    const bool exact = ExactHostVaSupported();

    std::lock_guard<std::mutex> lock(mutex_);
    ScopedOpTimer timer(metrics_, XMemPageOp::Reserve);

    for (int attempt = 0; attempt < 8; ++attempt) {
        uintptr_t base = 0;
        if (hint) {
            base = AlignUpPtr(reinterpret_cast<uintptr_t>(hint), alignment);
            for (const auto& [other_base, region] : regions_) {
                if (base < other_base + region.size && other_base < base + aligned_size) {
                    return Status::Error(StatusCode::InvalidArgument, "Reservation overlaps an existing range");
                }
            }
        } else {
            base = ChooseFreeVa(aligned_size);
        }

        bool ok = true;
        if (exact) {
            size_t reserved = 0;
            for (; reserved < aligned_size; reserved += kGranularity) {
                if (!ReservePlaceholder(base + reserved, kGranularity)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                for (size_t p = 0; p < reserved; p += kGranularity) {
                    ReleasePlaceholder(base + p);
                }
            }
        } else {
#if defined(_WIN32)
            void* got = VirtualAlloc(reinterpret_cast<void*>(base), aligned_size, MEM_RESERVE, PAGE_NOACCESS);
            ok = got != nullptr && reinterpret_cast<uintptr_t>(got) == base;
#else
            void* got = mmap(reinterpret_cast<void*>(base), aligned_size, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS
#if defined(MAP_FIXED_NOREPLACE)
                                 | (hint ? MAP_FIXED_NOREPLACE : 0)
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

        Region region{};
        region.base = base;
        region.size = aligned_size;
        region.page_size = page_size;
        region.exact = exact;
        regions_[base] = region;
        if (!hint) {
            next_va_ = base + aligned_size;
        }
        *out_va = reinterpret_cast<void*>(base);
        return Status::Ok();
    }
    return Status::Error(StatusCode::OutOfMemory, "Could not reserve an identity range");
}

Status XMemVirtualAllocator::BindPage(uintptr_t address, XMemPfn pfn, bool exact) {
    if (!store_.IsAllocated(pfn)) {
        return Status::Error(StatusCode::InvalidArgument, "PFN is not allocated");
    }
    if (exact) {
#if defined(_WIN32)
        void* section = store_.ClusterSection(pfn);
        if (!section) {
            return Status::Error(StatusCode::OutOfMemory, "Physical page section is unavailable");
        }
        const uint64_t offset = static_cast<uint64_t>(pfn % kXMemClusterPages) * kXMemPageBytes;
        void* view = MappingApi().map_view3(static_cast<HANDLE>(section), GetCurrentProcess(),
                                            reinterpret_cast<void*>(address), offset, kXMemPageBytes,
                                            MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
        if (view != reinterpret_cast<void*>(address)) {
            return Status::Error(StatusCode::DeviceError, "MapViewOfFile3 failed at the identity address");
        }
#else
        return Status::Error(StatusCode::NotImplemented, "Exact identity mapping needs Windows");
#endif
    } else {
        // Fallback: commit a private page at the exact address and copy the
        // frame in. The address is still identical to the game VA.
#if defined(_WIN32)
        void* committed = VirtualAlloc(reinterpret_cast<void*>(address), kXMemPageBytes,
                                       MEM_COMMIT, PAGE_READWRITE);
        if (!committed) {
            return Status::Error(StatusCode::OutOfMemory, "VirtualAlloc commit failed at the identity address");
        }
#else
        void* committed = mmap(reinterpret_cast<void*>(address), kXMemPageBytes,
                               PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (committed == MAP_FAILED) {
            return Status::Error(StatusCode::OutOfMemory, "mmap commit failed at the identity address");
        }
#endif
        const Status copied = store_.CopyPageFromStore(pfn, reinterpret_cast<void*>(address), kXMemPageBytes);
        if (!copied.ok()) {
            return copied;
        }
        metrics_.RecordCopiedBytes(kXMemPageBytes);
    }
    Binding binding{};
    binding.pfn = pfn;
    binding.exact_view = exact;
    pages_[address] = binding;
    return Status::Ok();
}

Status XMemVirtualAllocator::UnbindPage(uintptr_t address, bool drop_pages) {
    (void)drop_pages;
    auto it = pages_.find(address);
    if (it == pages_.end()) {
        return Status::Error(StatusCode::NotFound, "The address is not mapped");
    }
    if (it->second.exact_view) {
#if defined(_WIN32)
        if (!MappingApi().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(address),
                                      MEM_PRESERVE_PLACEHOLDER)) {
            return Status::Error(StatusCode::DeviceError, "UnmapViewOfFile2 failed");
        }
#else
        return Status::Error(StatusCode::NotImplemented, "Exact identity mapping needs Windows");
#endif
    } else {
        const Status copied = store_.CopyPageToStore(it->second.pfn, reinterpret_cast<void*>(address), kXMemPageBytes);
        if (!copied.ok()) {
            return copied;
        }
        metrics_.RecordCopiedBytes(kXMemPageBytes);
#if defined(_WIN32)
        VirtualFree(reinterpret_cast<void*>(address), kXMemPageBytes, MEM_DECOMMIT);
#else
        mmap(reinterpret_cast<void*>(address), kXMemPageBytes, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
#endif
    }
    pages_.erase(it);
    return Status::Ok();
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
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedOpTimer timer(metrics_, XMemPageOp::Commit);

    const uintptr_t address = reinterpret_cast<uintptr_t>(va);
    const Region* region = FindRegion(address);
    if (!region) {
        return Status::Error(StatusCode::NotFound, "Commit address is not reserved");
    }
    const uint64_t alignment = std::max<uint64_t>(kGranularity, static_cast<uint64_t>(page_size));
    const size_t aligned_size = static_cast<size_t>(AlignUp(size, alignment));
    if (address % alignment != 0 || address + aligned_size > region->base + region->size) {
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
    for (size_t i = 0; i < pages; ++i) {
        const Status bound = BindPage(address + i * kXMemPageBytes, pfns[i], exact);
        if (!bound.ok()) {
            for (size_t j = 0; j < i; ++j) {
                UnbindPage(address + j * kXMemPageBytes, false);
            }
            store_.FreePages(pfns);
            return bound;
        }
    }
    auto region_it = regions_.find(region->base);
    region_it->second.committed_bytes += aligned_size;
    return Status::Ok();
}

Status XMemVirtualAllocator::Map(void* va, const std::vector<XMemPfn>& pfns) {
    if (!va || pfns.empty()) {
        return Status::Error(StatusCode::InvalidArgument, "Map needs an address and PFNs");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedOpTimer timer(metrics_, XMemPageOp::Map);

    const uintptr_t address = reinterpret_cast<uintptr_t>(va);
    const Region* region = FindRegion(address);
    if (!region) {
        return Status::Error(StatusCode::NotFound, "Map address is not reserved");
    }
    if (address % kXMemPageBytes != 0 || address + pfns.size() * kXMemPageBytes > region->base + region->size) {
        return Status::Error(StatusCode::InvalidArgument, "Map range is not aligned or is outside the reservation");
    }
    for (size_t i = 0; i < pfns.size(); ++i) {
        if (pages_.find(address + i * kXMemPageBytes) != pages_.end()) {
            return Status::Error(StatusCode::InvalidArgument, "Map range is already mapped");
        }
    }
    for (size_t i = 0; i < pfns.size(); ++i) {
        const Status bound = BindPage(address + i * kXMemPageBytes, pfns[i], region->exact);
        if (!bound.ok()) {
            for (size_t j = 0; j < i; ++j) {
                UnbindPage(address + j * kXMemPageBytes, false);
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
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedOpTimer timer(metrics_, XMemPageOp::Scatter);
    for (size_t i = 0; i < entries.size(); ++i) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(entries[i].first);
        if (address % kXMemPageBytes != 0 || !FindRegion(address)) {
            return Status::Error(StatusCode::InvalidArgument, "Scatter address is not a reserved page");
        }
        if (pages_.find(address) != pages_.end()) {
            return Status::Error(StatusCode::InvalidArgument, "Scatter address is already mapped");
        }
        const Region* region = FindRegion(address);
        const Status bound = BindPage(address, entries[i].second, region->exact);
        if (!bound.ok()) {
            for (size_t j = 0; j < i; ++j) {
                UnbindPage(reinterpret_cast<uintptr_t>(entries[j].first), false);
            }
            return bound;
        }
    }
    return Status::Ok();
}

Status XMemVirtualAllocator::Unmap(void* va, size_t size) {
    if (!va || size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "Unmap needs an address and a size");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedOpTimer timer(metrics_, XMemPageOp::Unmap);

    const uintptr_t address = reinterpret_cast<uintptr_t>(va);
    const size_t pages = static_cast<size_t>(AlignUp(size, kXMemPageBytes) / kXMemPageBytes);
    if (address % kXMemPageBytes != 0) {
        return Status::Error(StatusCode::InvalidArgument, "Unmap address is not 64 KB aligned");
    }
    bool any = false;
    for (size_t i = 0; i < pages; ++i) {
        const uintptr_t page = address + i * kXMemPageBytes;
        if (pages_.find(page) == pages_.end()) {
            continue;
        }
        const Status unbound = UnbindPage(page, false);
        if (!unbound.ok()) {
            return unbound;
        }
        any = true;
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
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedOpTimer timer(metrics_, XMemPageOp::Decommit);

    const uintptr_t address = reinterpret_cast<uintptr_t>(va);
    auto region_it = regions_.find(address);
    if (region_it == regions_.end()) {
        const Region* region = FindRegion(address);
        if (!region) {
            return Status::Error(StatusCode::NotFound, "Decommit address is not reserved");
        }
        region_it = regions_.find(region->base);
    }
    const size_t aligned_size = static_cast<size_t>(AlignUp(size, kXMemPageBytes));
    const size_t pages = aligned_size / kXMemPageBytes;
    std::vector<XMemPfn> released;
    for (size_t i = 0; i < pages; ++i) {
        const uintptr_t page = address + i * kXMemPageBytes;
        auto it = pages_.find(page);
        if (it == pages_.end()) {
            continue;
        }
        released.push_back(it->second.pfn);
        const Status unbound = UnbindPage(page, false);
        if (!unbound.ok()) {
            return unbound;
        }
    }
    if (!released.empty()) {
        const Status freed = store_.FreePages(released);
        if (!freed.ok()) {
            return freed;
        }
    }
    if (region_it != regions_.end()) {
        region_it->second.committed_bytes =
            region_it->second.committed_bytes > aligned_size ? region_it->second.committed_bytes - aligned_size : 0;
    }
    return Status::Ok();
}

Status XMemVirtualAllocator::Release(void* va, size_t size) {
    if (!va) {
        return Status::Error(StatusCode::InvalidArgument, "Release needs an address");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedOpTimer timer(metrics_, XMemPageOp::Release);

    const uintptr_t address = reinterpret_cast<uintptr_t>(va);
    auto region_it = regions_.find(address);
    if (region_it == regions_.end()) {
        return Status::Error(StatusCode::NotFound, "Release address is not a reservation base");
    }
    const Region region = region_it->second;
    (void)size;

    std::vector<XMemPfn> released;
    for (auto it = pages_.begin(); it != pages_.end();) {
        if (it->first >= region.base && it->first < region.base + region.size) {
            released.push_back(it->second.pfn);
            const Status unbound = UnbindPage(it->first, false);
            if (!unbound.ok()) {
                return unbound;
            }
            it = pages_.begin();
            continue;
        }
        ++it;
    }
    if (!released.empty()) {
        const Status freed = store_.FreePages(released);
        if (!freed.ok()) {
            return freed;
        }
    }

#if defined(_WIN32)
    if (region.exact) {
        for (uintptr_t p = region.base; p < region.base + region.size; p += kGranularity) {
            ReleasePlaceholder(p);
        }
    } else {
        VirtualFree(reinterpret_cast<void*>(region.base), 0, MEM_RELEASE);
    }
#else
    munmap(reinterpret_cast<void*>(region.base), region.size);
#endif
    regions_.erase(region_it);
    return Status::Ok();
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
// Runtime
// ---------------------------------------------------------------------------

XMemRuntime::XMemRuntime(uint64_t store_capacity_bytes)
    : store_(store_capacity_bytes), allocator_(store_, metrics_) {}

Status XMemRuntime::Initialize(const XMemAdapterMemoryInfo& adapter) {
    adapter_ = adapter;
    heap_plan_ = SelectXMemHeapPlan(adapter_);
    initialized_ = true;
    return Status::Ok();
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

}  // namespace blackwall
