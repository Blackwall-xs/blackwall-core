#include "blackwall/kernel/xmem_existing_heaps.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <d3d12.h>
#include <memoryapi.h>
#include <profileapi.h>
#endif

namespace blackwall {

namespace {

constexpr uint64_t kLiveProbePageBytes = 64ull * 1024ull;

struct LiveHeapRecord {
    void* device = nullptr;
    void* heap = nullptr;
};

struct LiveProbeState {
    std::mutex mutex;
    void* process_device = nullptr;
    std::unordered_map<void*, XMemExistingHeapSupport> cache;
    std::vector<LiveHeapRecord> heaps;
    XMemLiveProbeStats stats{};
};

LiveProbeState& LiveProbe() {
    static LiveProbeState* state = new LiveProbeState();
    return *state;
}

#if defined(_WIN32)
void ProbeSupportPlatform(void* device, XMemExistingHeapSupport& out) {
    out = {};
    auto* d3d_device = static_cast<ID3D12Device*>(device);
    D3D12_FEATURE_DATA_EXISTING_HEAPS feature{};
    const HRESULT feature_hr =
        d3d_device->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS, &feature, sizeof(feature));
    out.feature_error = static_cast<long>(feature_hr);
    out.feature_supported = SUCCEEDED(feature_hr) && feature.Supported != FALSE;
    ID3D12Device3* device3 = nullptr;
    const HRESULT device3_hr = d3d_device->QueryInterface(IID_PPV_ARGS(&device3));
    out.device3_error = static_cast<long>(device3_hr);
    out.has_device3 = SUCCEEDED(device3_hr) && device3 != nullptr;
    if (device3) {
        device3->Release();
    }
    out.outcome = (out.feature_supported && out.has_device3)
                      ? XMemProbeOutcome::Ok
                      : XMemProbeOutcome::Unsupported;
}

XMemProbeOutcome OpenHeapPlatform(void* device, void* address, uint64_t size, void** out_heap) {
    *out_heap = nullptr;
    if (!address || size == 0) {
        return XMemProbeOutcome::Refused;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(address);
    if (base % kLiveProbePageBytes != 0 || size % kLiveProbePageBytes != 0 ||
        size > UINTPTR_MAX - base) {
        return XMemProbeOutcome::Refused;
    }
    const uintptr_t end = base + static_cast<uintptr_t>(size);
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(address, &region, sizeof(region)) == 0 || region.State != MEM_COMMIT) {
        return XMemProbeOutcome::Refused;
    }
    const uintptr_t region_base = reinterpret_cast<uintptr_t>(region.BaseAddress);
    const uintptr_t region_end = region_base + region.RegionSize;
    if (base < region_base || end > region_end) {
        return XMemProbeOutcome::Refused;
    }
    auto* d3d_device = static_cast<ID3D12Device*>(device);
    ID3D12Device3* device3 = nullptr;
    if (FAILED(d3d_device->QueryInterface(IID_PPV_ARGS(&device3))) || !device3) {
        return XMemProbeOutcome::Unsupported;
    }
    ID3D12Heap* heap = nullptr;
    const HRESULT hr = device3->OpenExistingHeapFromAddress(address, IID_PPV_ARGS(&heap));
    device3->Release();
    if (FAILED(hr) || !heap) {
        return XMemProbeOutcome::Refused;
    }
    *out_heap = heap;
    return XMemProbeOutcome::Ok;
}
#else
void ProbeSupportPlatform(void*, XMemExistingHeapSupport& out) {
    out = {};
    out.outcome = XMemProbeOutcome::Unsupported;
}

XMemProbeOutcome OpenHeapPlatform(void*, void*, uint64_t, void** out_heap) {
    *out_heap = nullptr;
    return XMemProbeOutcome::Unsupported;
}
#endif

}  // namespace

const char* XMemProbeOutcomeName(XMemProbeOutcome outcome) noexcept {
    switch (outcome) {
        case XMemProbeOutcome::Ok:
            return "ok";
        case XMemProbeOutcome::Refused:
            return "refused";
        case XMemProbeOutcome::Unsupported:
            return "unsupported";
        case XMemProbeOutcome::Skipped:
            return "skipped";
        case XMemProbeOutcome::Failed:
            return "failed";
    }
    return "unknown";
}

size_t XMemExistingHeapProbeReport::Count(XMemProbeOutcome outcome) const noexcept {
    size_t count = 0;
    for (const auto& row : rows) {
        if (row.outcome == outcome) {
            ++count;
        }
    }
    return count;
}

#if defined(_WIN32)

namespace {

constexpr SIZE_T kProbePageBytes = 64ull * 1024ull;
constexpr SIZE_T kProbeRegionBytes = 64ull * 1024ull * 1024ull;
constexpr SIZE_T kProbeSmallRegionBytes = 1ull * 1024ull * 1024ull;
constexpr SIZE_T kProbeSubrangeRegionBytes = 16ull * 1024ull * 1024ull;
constexpr SIZE_T kProbeSubrangeBytes = 4ull * 1024ull * 1024ull;
constexpr SIZE_T kProbeSubrangeOffset = 1ull * 1024ull * 1024ull;
constexpr SIZE_T kProbeSectionBytes = 64ull * 1024ull * 1024ull;
constexpr SIZE_T kProbeReserveSectionBytes = 16ull * 1024ull * 1024ull;
constexpr SIZE_T kProbeReserveViewBytes = 4ull * 1024ull * 1024ull;
constexpr SIZE_T kProbePlacedBufferBytes = 64ull * 1024ull;
constexpr UINT64 kProbeTextureOffset = 2ull * 1024ull * 1024ull;
constexpr SIZE_T kProbeLargeSectionBytes = 4096ull * 1024ull * 1024ull;
constexpr SIZE_T kProbeBelowLargeSectionBytes = 4095ull * 1024ull * 1024ull;
constexpr DWORD kProbeWriteWatchGranularity = 64u * 1024u;

std::string Format(const char* format, ...) {
    char buffer[512] = {};
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    return std::string(buffer);
}

std::string Hex(long value) {
    return Format("0x%08lX", static_cast<unsigned long>(value));
}

const char* YesNo(bool value) { return value ? "yes" : "no"; }

double NowMicroseconds() {
    static const double frequency = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) * 1.0e6 / frequency;
}

void AddRow(std::vector<XMemExistingHeapProbeRow>& rows, const char* test,
            XMemProbeOutcome outcome, long error, std::string note,
            bool from_win32_error = false) {
    XMemExistingHeapProbeRow row;
    row.test = test;
    row.outcome = outcome;
    row.error = error;
    row.from_win32_error = from_win32_error;
    row.note = std::move(note);
    rows.push_back(std::move(row));
}

void AddSkipped(std::vector<XMemExistingHeapProbeRow>& rows, const char* test,
                const char* reason) {
    AddRow(rows, test, XMemProbeOutcome::Skipped, 0, reason);
}

// A region committed with VirtualAlloc, which is what
// ID3D12Device3::OpenExistingHeapFromAddress wraps in full.
struct CommittedRegion {
    void* base = nullptr;
    SIZE_T size = 0;
    DWORD extra_flags = 0;

    ~CommittedRegion() {
        if (base) {
            VirtualFree(base, 0, MEM_RELEASE);
            base = nullptr;
        }
    }

    bool Allocate(SIZE_T bytes, DWORD flags = 0) {
        base = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT | flags, PAGE_READWRITE);
        size = base ? bytes : 0;
        extra_flags = flags;
        return base != nullptr;
    }

    void Release() {
        if (base) {
            VirtualFree(base, 0, MEM_RELEASE);
            base = nullptr;
            size = 0;
        }
    }
};

struct HeapHandle {
    ID3D12Heap* heap = nullptr;

    ~HeapHandle() { Reset(); }

    void Reset() {
        if (heap) {
            heap->Release();
            heap = nullptr;
        }
    }

    bool Valid() const { return heap != nullptr; }
};

void ProbeAddressHeap(ID3D12Device3* device3, CommittedRegion& region, HeapHandle& heap,
                      std::vector<XMemExistingHeapProbeRow>& rows) {
    if (!region.Allocate(kProbeRegionBytes)) {
        AddRow(rows, "open-address-64mib", XMemProbeOutcome::Failed,
               static_cast<long>(GetLastError()),
               "VirtualAlloc of the region failed", true);
        return;
    }
    const double start = NowMicroseconds();
    const HRESULT hr = device3->OpenExistingHeapFromAddress(region.base, IID_PPV_ARGS(&heap.heap));
    const double elapsed = NowMicroseconds() - start;
    if (FAILED(hr) || !heap.Valid()) {
        AddRow(rows, "open-address-64mib", XMemProbeOutcome::Refused,
               static_cast<long>(hr),
               Format("size=%llu open_us=%.1f",
                      static_cast<unsigned long long>(region.size), elapsed));
        region.Release();
        return;
    }
    const D3D12_HEAP_DESC desc = heap.heap->GetDesc();
    AddRow(rows, "open-address-64mib", XMemProbeOutcome::Ok, static_cast<long>(hr),
           Format("size=%llu open_us=%.1f type=%u cpu=%u pool=%u flags=0x%x",
                  static_cast<unsigned long long>(desc.SizeInBytes), elapsed,
                  static_cast<unsigned>(desc.Properties.Type),
                  static_cast<unsigned>(desc.Properties.CPUPageProperty),
                  static_cast<unsigned>(desc.Properties.MemoryPoolPreference),
                  static_cast<unsigned>(desc.Flags)));
}

void ProbePlacedResources(ID3D12Device* device, ID3D12Heap* heap,
                          std::vector<XMemExistingHeapProbeRow>& rows) {
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = kProbePlacedBufferBytes;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.Format = DXGI_FORMAT_UNKNOWN;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    {
        ID3D12Resource* resource = nullptr;
        const HRESULT hr = device->CreatePlacedResource(
            heap, 0, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&resource));
        if (resource) {
            resource->Release();
        }
        AddRow(rows, "placed-buffer-no-cross-adapter",
               SUCCEEDED(hr) ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
               static_cast<long>(hr),
               "expected refused: an opened heap is SHARED_CROSS_ADAPTER");
    }

    buffer_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    {
        ID3D12Resource* resource = nullptr;
        const HRESULT hr = device->CreatePlacedResource(
            heap, 0, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&resource));
        if (resource) {
            resource->Release();
        }
        AddRow(rows, "placed-buffer-cross-adapter",
               SUCCEEDED(hr) ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
               static_cast<long>(hr), "buffer 64 KiB at offset 0");
    }

    D3D12_RESOURCE_DESC texture_desc{};
    texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture_desc.Width = 64;
    texture_desc.Height = 64;
    texture_desc.DepthOrArraySize = 1;
    texture_desc.MipLevels = 1;
    texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture_desc.SampleDesc.Count = 1;
    texture_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texture_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    {
        ID3D12Resource* resource = nullptr;
        const HRESULT hr = device->CreatePlacedResource(heap, kProbeTextureOffset, &texture_desc,
                                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                        IID_PPV_ARGS(&resource));
        if (resource) {
            resource->Release();
        }
        AddRow(rows, "placed-texture-cross-adapter",
               SUCCEEDED(hr) ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
               static_cast<long>(hr),
               "64x64 R8G8B8A8, layout UNKNOWN, at offset 2 MiB");
    }

    // Cross-adapter textures are documented with a row-major restriction, so
    // the row above is only conclusive next to this one.
    texture_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    {
        ID3D12Resource* resource = nullptr;
        const HRESULT hr = device->CreatePlacedResource(heap, kProbeTextureOffset, &texture_desc,
                                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                        IID_PPV_ARGS(&resource));
        if (resource) {
            resource->Release();
        }
        AddRow(rows, "placed-texture-row-major",
               SUCCEEDED(hr) ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
               static_cast<long>(hr),
               "64x64 R8G8B8A8, layout ROW_MAJOR, at offset 2 MiB");
    }
}

void ProbeProtectWhileOpen(void* base, std::vector<XMemExistingHeapProbeRow>& rows) {
    DWORD old_protect = 0;
    const BOOL ok = VirtualProtect(base, kProbePageBytes, PAGE_READONLY, &old_protect);
    const DWORD error = ok ? 0 : GetLastError();
    AddRow(rows, "protect-while-open",
           ok ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
           static_cast<long>(error),
           "expected refused with 87 (ERROR_INVALID_PARAMETER) while the heap stands", true);
}

void ProbeWriteWatch(ID3D12Device3* device3, std::vector<XMemExistingHeapProbeRow>& rows) {
    CommittedRegion region;
    if (!region.Allocate(kProbeSmallRegionBytes, MEM_WRITE_WATCH)) {
        AddRow(rows, "write-watch-while-open", XMemProbeOutcome::Failed,
               static_cast<long>(GetLastError()),
               "VirtualAlloc with MEM_WRITE_WATCH failed", true);
        return;
    }
    HeapHandle heap;
    const HRESULT hr = device3->OpenExistingHeapFromAddress(region.base, IID_PPV_ARGS(&heap.heap));
    if (FAILED(hr) || !heap.Valid()) {
        AddRow(rows, "write-watch-while-open", XMemProbeOutcome::Skipped, static_cast<long>(hr),
               "heap over the write-watch region could not be opened");
        return;
    }
    static_cast<uint8_t*>(region.base)[0] = 0x5A;
    ULONG_PTR addresses[8] = {};
    ULONG_PTR count = 8;
    DWORD granularity = kProbeWriteWatchGranularity;
    const UINT result = GetWriteWatch(WRITE_WATCH_FLAG_RESET, region.base, region.size,
                                      reinterpret_cast<PVOID*>(addresses), &count, &granularity);
    AddRow(rows, "write-watch-while-open",
           result == 0 ? XMemProbeOutcome::Ok : XMemProbeOutcome::Failed,
           result == 0 ? 0 : static_cast<long>(GetLastError()),
           Format("dirty_pages=%llu granularity=%lu",
                  static_cast<unsigned long long>(count),
                  static_cast<unsigned long>(granularity)),
           result != 0);
}

void ProbeFreeWhileOpen(ID3D12Device3* device3, std::vector<XMemExistingHeapProbeRow>& rows) {
    CommittedRegion region;
    if (!region.Allocate(kProbeSmallRegionBytes)) {
        AddRow(rows, "free-while-open", XMemProbeOutcome::Failed,
               static_cast<long>(GetLastError()), "VirtualAlloc failed", true);
        return;
    }
    HeapHandle heap;
    const HRESULT hr = device3->OpenExistingHeapFromAddress(region.base, IID_PPV_ARGS(&heap.heap));
    if (FAILED(hr) || !heap.Valid()) {
        AddRow(rows, "free-while-open", XMemProbeOutcome::Skipped, static_cast<long>(hr),
               "heap over the region could not be opened");
        return;
    }
    const BOOL ok = VirtualFree(region.base, 0, MEM_RELEASE);
    const DWORD error = ok ? 0 : GetLastError();
    AddRow(rows, "free-while-open", ok ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
           static_cast<long>(error),
           "expected refused with 87 while the heap stands", true);
    if (ok) {
        region.base = nullptr;  // the release succeeded and the region is gone
        region.size = 0;
    }
}

void ProbeSubrange(ID3D12Device13* device13, std::vector<XMemExistingHeapProbeRow>& rows) {
    CommittedRegion region;
    if (!region.Allocate(kProbeSubrangeRegionBytes)) {
        AddRow(rows, "open-address1-subrange-4mib", XMemProbeOutcome::Failed,
               static_cast<long>(GetLastError()), "VirtualAlloc failed", true);
        return;
    }
    auto* start = static_cast<uint8_t*>(region.base) + kProbeSubrangeOffset;
    HeapHandle heap;
    const double begin = NowMicroseconds();
    const HRESULT hr = device13->OpenExistingHeapFromAddress1(start, kProbeSubrangeBytes,
                                                              IID_PPV_ARGS(&heap.heap));
    const double elapsed = NowMicroseconds() - begin;
    AddRow(rows, "open-address1-subrange-4mib",
           SUCCEEDED(hr) && heap.Valid() ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
           static_cast<long>(hr),
           Format("size=%llu offset=%llu open_us=%.1f",
                  static_cast<unsigned long long>(kProbeSubrangeBytes),
                  static_cast<unsigned long long>(kProbeSubrangeOffset), elapsed));
}

void ProbeSections(ID3D12Device3* device3, bool large,
                   std::vector<XMemExistingHeapProbeRow>& rows) {
    {
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                            PAGE_READWRITE | SEC_RESERVE, 0,
                                            static_cast<DWORD>(kProbeReserveSectionBytes), nullptr);
        if (!mapping) {
            AddRow(rows, "section-sec-reserve", XMemProbeOutcome::Failed,
                   static_cast<long>(GetLastError()), "CreateFileMapping(SEC_RESERVE) failed", true);
        } else {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, kProbeReserveViewBytes);
            HeapHandle heap;
            const HRESULT hr = device3->OpenExistingHeapFromFileMapping(mapping, IID_PPV_ARGS(&heap.heap));
            AddRow(rows, "section-sec-reserve",
                   SUCCEEDED(hr) ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
                   static_cast<long>(hr),
                   "expected refused: a SEC_RESERVE section, 4 MiB committed by a view");
            if (view) {
                UnmapViewOfFile(view);
            }
            CloseHandle(mapping);
        }
    }

    {
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                            PAGE_READWRITE | SEC_COMMIT, 0,
                                            static_cast<DWORD>(kProbeSectionBytes), nullptr);
        if (!mapping) {
            AddRow(rows, "section-sec-commit-64mib", XMemProbeOutcome::Failed,
                   static_cast<long>(GetLastError()), "CreateFileMapping(SEC_COMMIT) failed", true);
        } else {
            HeapHandle heap;
            const double begin = NowMicroseconds();
            const HRESULT hr = device3->OpenExistingHeapFromFileMapping(mapping, IID_PPV_ARGS(&heap.heap));
            const double elapsed = NowMicroseconds() - begin;
            AddRow(rows, "section-sec-commit-64mib",
                   SUCCEEDED(hr) && heap.Valid() ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
                   static_cast<long>(hr),
                   Format("size=%llu open_us=%.1f",
                          static_cast<unsigned long long>(kProbeSectionBytes), elapsed));
            CloseHandle(mapping);
        }
    }

    if (!large) {
        AddSkipped(rows, "section-sec-commit-4095mib", "pass --large to commit and open it");
        AddSkipped(rows, "section-sec-commit-4096mib", "pass --large to commit and open it");
        return;
    }

    const SIZE_T sizes[2] = {kProbeBelowLargeSectionBytes, kProbeLargeSectionBytes};
    const char* names[2] = {"section-sec-commit-4095mib", "section-sec-commit-4096mib"};
    for (int i = 0; i < 2; ++i) {
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                            PAGE_READWRITE | SEC_COMMIT,
                                            static_cast<DWORD>(sizes[i] >> 32),
                                            static_cast<DWORD>(sizes[i] & 0xFFFFFFFFu), nullptr);
        if (!mapping) {
            AddRow(rows, names[i], XMemProbeOutcome::Failed,
                   static_cast<long>(GetLastError()),
                   Format("size=%llu CreateFileMapping failed",
                          static_cast<unsigned long long>(sizes[i])),
                   true);
            continue;
        }
        HeapHandle heap;
        const double begin = NowMicroseconds();
        const HRESULT hr = device3->OpenExistingHeapFromFileMapping(mapping, IID_PPV_ARGS(&heap.heap));
        const double elapsed = NowMicroseconds() - begin;
        AddRow(rows, names[i],
               SUCCEEDED(hr) && heap.Valid() ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
               static_cast<long>(hr),
               Format("size=%llu open_us=%.1f",
                      static_cast<unsigned long long>(sizes[i]), elapsed));
        CloseHandle(mapping);
    }
}

}  // namespace

Status RunXMemExistingHeapProbe(void* device_ptr, bool large,
                                XMemExistingHeapProbeReport& out) {
    out = {};
    auto* device = static_cast<ID3D12Device*>(device_ptr);
    out.has_device = device != nullptr;

    AddRow(out.rows, "device",
           device ? XMemProbeOutcome::Ok : XMemProbeOutcome::Skipped,
           0, device ? "D3D12 device present" : "no D3D12 device: device rows are skipped");

    ID3D12Device3* device3 = nullptr;
    ID3D12Device13* device13 = nullptr;
    if (device) {
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&device3));
        out.has_device3 = SUCCEEDED(hr) && device3 != nullptr;
        AddRow(out.rows, "device3", out.has_device3 ? XMemProbeOutcome::Ok : XMemProbeOutcome::Unsupported,
               static_cast<long>(hr), "ID3D12Device3 for OpenExistingHeapFromAddress");

        hr = device->QueryInterface(IID_PPV_ARGS(&device13));
        out.has_device13 = SUCCEEDED(hr) && device13 != nullptr;
        AddRow(out.rows, "device13",
               out.has_device13 ? XMemProbeOutcome::Ok : XMemProbeOutcome::Unsupported,
               static_cast<long>(hr),
               "ID3D12Device13 for OpenExistingHeapFromAddress1 (Windows 11 24H2 and later)");

        D3D12_FEATURE_DATA_EXISTING_HEAPS feature{};
        hr = device->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS, &feature, sizeof(feature));
        out.feature_supported = SUCCEEDED(hr) && feature.Supported != FALSE;
        AddRow(out.rows, "feature-existing-heaps",
               SUCCEEDED(hr) ? XMemProbeOutcome::Ok : XMemProbeOutcome::Refused,
               static_cast<long>(hr),
               Format("supported=%s", YesNo(out.feature_supported)));
    } else {
        AddRow(out.rows, "device3", XMemProbeOutcome::Skipped, 0, "no D3D12 device");
        AddRow(out.rows, "device13", XMemProbeOutcome::Skipped, 0, "no D3D12 device");
        AddRow(out.rows, "feature-existing-heaps", XMemProbeOutcome::Skipped, 0, "no D3D12 device");
    }

    const bool can_probe = device3 != nullptr && out.feature_supported;
    if (!can_probe) {
        const char* reason = !device3 ? "no ID3D12Device3"
                                      : "D3D12_FEATURE_EXISTING_HEAPS is not supported here";
        AddSkipped(out.rows, "open-address-64mib", reason);
        AddSkipped(out.rows, "placed-buffer-no-cross-adapter", reason);
        AddSkipped(out.rows, "placed-buffer-cross-adapter", reason);
        AddSkipped(out.rows, "placed-texture-cross-adapter", reason);
        AddSkipped(out.rows, "placed-texture-row-major", reason);
        AddSkipped(out.rows, "protect-while-open", reason);
        AddSkipped(out.rows, "write-watch-while-open", reason);
        AddSkipped(out.rows, "free-while-open", reason);
        AddSkipped(out.rows, "protect-after-release", reason);
        AddSkipped(out.rows, "open-address1-subrange-4mib", reason);
        AddSkipped(out.rows, "section-sec-reserve", reason);
        AddSkipped(out.rows, "section-sec-commit-64mib", reason);
        AddSkipped(out.rows, "section-sec-commit-4095mib", "pass --large to commit and open it");
        AddSkipped(out.rows, "section-sec-commit-4096mib", "pass --large to commit and open it");
        if (device13) {
            device13->Release();
        }
        if (device3) {
            device3->Release();
        }
        return Status::Ok();
    }

    // Region 1: opened whole, then placed resources, then the protection rules
    // and the teardown, all on the same heap.
    CommittedRegion region;
    HeapHandle region_heap;
    ProbeAddressHeap(device3, region, region_heap, out.rows);
    if (region.base && region_heap.Valid()) {
        ProbePlacedResources(device, region_heap.heap, out.rows);
        ProbeProtectWhileOpen(region.base, out.rows);
        const double release_begin = NowMicroseconds();
        region_heap.Reset();
        DWORD old_protect = 0;
        const BOOL ok = VirtualProtect(region.base, kProbePageBytes, PAGE_READWRITE, &old_protect);
        const double elapsed = NowMicroseconds() - release_begin;
        AddRow(out.rows, "protect-after-release",
               ok ? XMemProbeOutcome::Ok : XMemProbeOutcome::Failed,
               ok ? 0 : static_cast<long>(GetLastError()),
               Format("release_us=%.1f restores ordinary memory", elapsed), !ok);
        region.Release();
    } else {
        AddSkipped(out.rows, "placed-buffer-no-cross-adapter", "the heap over the region was not opened");
        AddSkipped(out.rows, "placed-buffer-cross-adapter", "the heap over the region was not opened");
        AddSkipped(out.rows, "placed-texture-cross-adapter", "the heap over the region was not opened");
        AddSkipped(out.rows, "placed-texture-row-major", "the heap over the region was not opened");
        AddSkipped(out.rows, "protect-while-open", "the heap over the region was not opened");
        AddSkipped(out.rows, "protect-after-release", "the heap over the region was not opened");
    }

    ProbeWriteWatch(device3, out.rows);
    ProbeFreeWhileOpen(device3, out.rows);

    if (device13) {
        ProbeSubrange(device13, out.rows);
    } else {
        AddSkipped(out.rows, "open-address1-subrange-4mib",
                   "ID3D12Device13 is not available on this OS");
    }

    ProbeSections(device3, large, out.rows);

    if (device13) {
        device13->Release();
    }
    device3->Release();
    return Status::Ok();
}

#else  // !_WIN32

Status RunXMemExistingHeapProbe(void*, bool, XMemExistingHeapProbeReport& out) {
    out = {};
    out.rows.push_back({"device", XMemProbeOutcome::Unsupported, 0, false, "requires Windows"});
    return Status::Error(StatusCode::NotImplemented,
                         "The D3D12 existing-heap probe requires Windows");
}

#endif

void XMemSetProcessDevice(void* device) {
    LiveProbeState& state = LiveProbe();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.process_device = device;
}

void XMemClearProcessDevice(void* device) {
    std::vector<LiveHeapRecord> released;
    {
        LiveProbeState& state = LiveProbe();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.process_device == device) {
            state.process_device = nullptr;
        }
        state.cache.erase(device);
        for (auto it = state.heaps.begin(); it != state.heaps.end();) {
            if (it->device == device) {
                released.push_back(*it);
                it = state.heaps.erase(it);
            } else {
                ++it;
            }
        }
        state.stats.devices = state.cache.size();
        state.stats.heaps_owned = state.heaps.size();
    }
#if defined(_WIN32)
    for (const LiveHeapRecord& record : released) {
        if (record.heap) {
            static_cast<ID3D12Heap*>(record.heap)->Release();
        }
    }
#else
    (void)released;
#endif
}

void* XMemProcessDevice() {
    LiveProbeState& state = LiveProbe();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.process_device;
}

XMemProbeOutcome XMemProbeExistingHeapSupport(void* device, XMemExistingHeapSupport* out) {
    if (out) {
        *out = {};
    }
    if (!device) {
        if (out) {
            out->outcome = XMemProbeOutcome::Skipped;
        }
        return XMemProbeOutcome::Skipped;
    }
    LiveProbeState& state = LiveProbe();
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        auto found = state.cache.find(device);
        if (found != state.cache.end()) {
            state.stats.device_cache_hits += 1;
            if (out) {
                *out = found->second;
            }
            return found->second.outcome;
        }
    }
    XMemExistingHeapSupport support{};
    ProbeSupportPlatform(device, support);
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        auto inserted = state.cache.emplace(device, support);
        if (inserted.second) {
            state.stats.device_probes += 1;
            state.stats.devices = state.cache.size();
        } else {
            state.stats.device_cache_hits += 1;
            support = inserted.first->second;
        }
    }
    if (out) {
        *out = support;
    }
    return support.outcome;
}

XMemProbeOutcome XMemOpenLiveExistingHeap(void* device, void* address, uint64_t size,
                                          void** out_heap) {
    if (out_heap) {
        *out_heap = nullptr;
    }
    if (!device || !out_heap) {
        return XMemProbeOutcome::Skipped;
    }
    const XMemProbeOutcome support = XMemProbeExistingHeapSupport(device, nullptr);
    if (support != XMemProbeOutcome::Ok) {
        LiveProbeState& state = LiveProbe();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (support == XMemProbeOutcome::Refused) {
            state.stats.opens_refused += 1;
        } else {
            state.stats.opens_unsupported += 1;
        }
        return support;
    }
    {
        LiveProbeState& state = LiveProbe();
        std::lock_guard<std::mutex> lock(state.mutex);
        state.stats.opens_attempted += 1;
    }
    void* heap = nullptr;
    const XMemProbeOutcome outcome = OpenHeapPlatform(device, address, size, &heap);
    LiveProbeState& state = LiveProbe();
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (outcome == XMemProbeOutcome::Ok && heap) {
            state.heaps.push_back(LiveHeapRecord{device, heap});
            state.stats.opens_ok += 1;
            state.stats.heaps_owned = state.heaps.size();
        } else if (outcome == XMemProbeOutcome::Unsupported) {
            state.stats.opens_unsupported += 1;
        } else {
            state.stats.opens_refused += 1;
        }
    }
    if (outcome == XMemProbeOutcome::Ok) {
        *out_heap = heap;
    }
    return outcome;
}

XMemLiveProbeStats XMemLiveProbeStatsSnapshot() {
    LiveProbeState& state = LiveProbe();
    std::lock_guard<std::mutex> lock(state.mutex);
    XMemLiveProbeStats stats = state.stats;
    stats.devices = state.cache.size();
    stats.heaps_owned = state.heaps.size();
    return stats;
}

}  // namespace blackwall
