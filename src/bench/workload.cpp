// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M1: the synthetic workload the harness measures, and the adapters it runs on.
//
// The workload is a frame loop over N4's own memory machinery: one range is
// reserved, committed, written and released per frame through the allocator,
// and ADR 0004's policy decides the rung the range takes. A staging copy is
// paid only where that rung names one, so an integrated host that reads the
// identity pages in place really copies nothing and a host on the staging rung
// really moves the bytes it counts. That is what makes the integrated-against-
// discrete comparison a measurement instead of an assumption.
//
// Nothing here reads game data. Every address is the harness's own and the
// only contents moved are a scratch pattern.

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_2.h>
#endif

#include "blackwall/bench/benchmark.h"

namespace blackwall::bench {
namespace {

// The address the sample range lives at. It is never mapped: the policy reads
// the descriptor's shape and class, not the address, so the harness does not
// take a fixed address from the host for a measurement.
constexpr uint64_t kSampleBase = 0x0000010000000000ull;

#if defined(_WIN32)
std::string Narrow(const wchar_t* wide) {
    if (wide == nullptr || wide[0] == L'\0') {
        return std::string();
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return std::string();
    }
    std::string text(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, text.data(), needed, nullptr, nullptr);
    return text;
}

// P1 and the UMA capability both need a device, and both are what the DXGI
// description cannot say. A device that cannot be created leaves them false,
// which is the conservative reading: a missing interface never implies it is
// there.
void QueryDeviceFacts(IDXGIAdapter1* adapter, XMemAdapterMemoryInfo& info) {
    ID3D12Device* device = nullptr;
    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) ||
        device == nullptr) {
        return;
    }
    D3D12_FEATURE_DATA_ARCHITECTURE architecture{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &architecture,
                                              sizeof(architecture)))) {
        info.uma = architecture.UMA != FALSE;
    }
    ID3D12Device13* device13 = nullptr;
    info.has_device13 =
        SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device13))) && device13 != nullptr;
    if (device13 != nullptr) {
        device13->Release();
    }
    device->Release();
}

// Whether `candidate` describes an adapter already in `known`: the same name
// and the same two memory sizes. A second entry for one adapter would only
// repeat the first one's measurement on another line.
bool DescribesAKnownAdapter(const std::vector<XMemAdapterMemoryInfo>& known,
                            const XMemAdapterMemoryInfo& candidate) {
    for (const XMemAdapterMemoryInfo& adapter : known) {
        if (adapter.description == candidate.description &&
            adapter.dedicated_video_memory == candidate.dedicated_video_memory &&
            adapter.shared_system_memory == candidate.shared_system_memory) {
            return true;
        }
    }
    return false;
}
#endif

// Fills the measurement's adapter identity from the runtime's plan.
void DescribeAdapter(const XMemRuntime& runtime, AdapterMeasurement& out) {
    const XMemAdapterMemoryInfo& adapter = runtime.Adapter();
    const XMemHeapPlan& plan = runtime.HeapPlan();
    out.description = adapter.description;
    out.adapter_class = plan.adapter_class;
    out.heap_plan = plan.name != nullptr ? plan.name : "";
    out.needs_staging_copy = plan.needs_staging_copy;
    out.dedicated_video_memory = adapter.dedicated_video_memory;
    out.shared_system_memory = adapter.shared_system_memory;
}

// The R2 sample range: a buffer the GPU writes and the CPU reads back, its own
// committed allocation, with the cross-adapter flag. It holds every clause of
// ADR 0004's predicate, so on a host where the opened heap is available the
// range reaches rung 3 and the measurement says the copy could stop.
XMemRangeDescriptor SampleRange(uint64_t range_bytes, bool cross_adapter_flag) {
    XMemRangeDescriptor range{};
    range.base = kSampleBase;
    range.size = range_bytes;
    range.allocation_base = kSampleBase;
    range.allocation_size = range_bytes;
    range.range_class = XMemRangeClass::R2CpuAndGpu;
    range.shape = XMemRangeShape::Buffer;
    range.committed = true;
    range.one_protection = true;
    range.cross_adapter_flag = cross_adapter_flag;
    range.gpu_writes = true;
    return range;
}

// Moves the bytes a staging copy owes through the page store, then records
// them under the class the policy named. The copy is the real memcpy a staging
// copy costs, so the counted bytes and the measured time are the same
// quantity; it is not a GPU upload, and no report here claims it is.
Status PayStagingCopy(XMemRuntime& runtime, const XMemRangeServed& served,
                      std::vector<uint8_t>& scratch) {
    if (served.rung != XMemRung::StagingCopy || served.bytes_copied == 0) {
        return Status::Ok();
    }
    const size_t pages = static_cast<size_t>(served.bytes_copied / kXMemPageBytes);
    if (pages == 0) {
        return Status::Ok();
    }
    std::vector<XMemPfn> pfns;
    Status status = runtime.Store().AllocatePages(pages, pfns);
    if (!status.ok()) {
        return status;
    }
    for (size_t index = 0; index < pfns.size(); ++index) {
        // One 64 KiB page per transfer, alternating direction, so the bytes the
        // page store moves are exactly the bytes the metrics block records.
        status = index % 2 == 0
                     ? runtime.Store().CopyPageToStore(pfns[index], scratch.data(), kXMemPageBytes)
                     : runtime.Store().CopyPageFromStore(pfns[index], scratch.data(), kXMemPageBytes);
        if (!status.ok()) {
            break;
        }
    }
    const Status freed = runtime.Store().FreePages(pfns);
    if (!status.ok()) {
        return status;
    }
    if (!freed.ok()) {
        return freed;
    }
    runtime.Metrics().RecordCopiedBytesForClass(served.range_class, served.bytes_copied);
    return Status::Ok();
}

// One frame: the title's own page operations and, where the rung owes it, the
// staging copy.
Status RunOneFrame(XMemRuntime& runtime, const XMemRangeServed& served,
                   std::vector<uint8_t>& scratch) {
    const size_t range_bytes = scratch.size();
    void* va = nullptr;
    Status status = runtime.Allocator().Reserve(nullptr, range_bytes, XMemPageSize::Page64KB, &va);
    if (!status.ok()) {
        return status;
    }
    status = runtime.Allocator().Commit(va, range_bytes, XMemPageSize::Page64KB);
    if (status.ok()) {
        // The frame's own write and read back of the range it committed.
        std::memset(va, 0x5A, range_bytes);
        volatile uint8_t sink = static_cast<volatile uint8_t*>(va)[0];
        (void)sink;
        status = PayStagingCopy(runtime, served, scratch);
    }
    if (status.ok()) {
        status = runtime.Allocator().Unmap(va, range_bytes);
    }
    const Status released = runtime.Allocator().Release(va, range_bytes);
    return status.ok() ? released : status;
}

}  // namespace

std::vector<XMemAdapterMemoryInfo> EnumerateAdapters() {
    std::vector<XMemAdapterMemoryInfo> adapters;
#if defined(_WIN32)
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || factory == nullptr) {
        return adapters;
    }
    for (UINT index = 0;; ++index) {
        IDXGIAdapter1* adapter = nullptr;
        const HRESULT enumerated = factory->EnumAdapters1(index, &adapter);
        if (enumerated == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(enumerated) || adapter == nullptr) {
            if (adapter != nullptr) {
                adapter->Release();
            }
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            XMemAdapterMemoryInfo info{};
            info.description = Narrow(desc.Description);
            info.dedicated_video_memory = static_cast<uint64_t>(desc.DedicatedVideoMemory);
            info.shared_system_memory = static_cast<uint64_t>(desc.SharedSystemMemory);
            info.software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            QueryDeviceFacts(adapter, info);
            // DXGI lists the same adapter more than once on some hosts. The
            // second entry describes the same memory and the same device, so it
            // would only repeat the first one's measurement under another line.
            if (!DescribesAKnownAdapter(adapters, info)) {
                adapters.push_back(std::move(info));
            }
        }
        adapter->Release();
    }
    factory->Release();
#endif
    return adapters;
}

Status RunSyntheticBenchmark(XMemRuntime& runtime, const BenchOptions& options,
                             AdapterMeasurement& out) {
    out = AdapterMeasurement{};
    if (!runtime.IsInitialized()) {
        return Status::Error(StatusCode::InvalidArgument, "The benchmark needs an initialized runtime");
    }
    if (options.frames == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A benchmark needs at least one recorded frame");
    }
    if (options.pages_per_frame == 0 || options.pages_per_frame > kXMemClusterPages) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A frame's sample range is 1 to 32 pages of 64 KiB");
    }

    DescribeAdapter(runtime, out);
    const uint64_t range_bytes = options.pages_per_frame * kXMemPageBytes;
    const XMemRangeServed served =
        runtime.Policy().Apply(SampleRange(range_bytes, options.sample_cross_adapter));
    out.r2_rung = XMemRungName(served.rung);

    // The scratch buffer is the destination of the staging copy and the source
    // of the frame's own write, so it is one frame's range and never larger.
    std::vector<uint8_t> scratch(static_cast<size_t>(range_bytes), 0x5A);
    FrameTimeRecorder frame_times;
    CopyTrafficRecorder copies;

    for (uint64_t index = 0; index < options.warmup_frames; ++index) {
        const Status warmed = RunOneFrame(runtime, served, scratch);
        if (!warmed.ok()) {
            return warmed;
        }
    }
    // The page-op counters belong to the recorded frames: the warm-up is
    // measured nowhere, so the reported cost is not an average over it.
    runtime.Metrics().Reset();

    XMemMetricsSnapshot snapshot{};
    for (uint64_t index = 0; index < options.frames; ++index) {
        const uint64_t start_ns = NowNs();
        runtime.Metrics().BeginFrame();
        const Status status = RunOneFrame(runtime, served, scratch);
        runtime.Metrics().EndFrame();
        snapshot = runtime.Metrics().Snapshot(runtime.Allocator().MappedPageCount(),
                                             runtime.Store().UsedPageCount());
        if (!status.ok()) {
            return status;
        }
        const uint64_t end_ns = NowNs();
        const Status recorded = frame_times.RecordFrame(start_ns, end_ns);
        if (!recorded.ok()) {
            return recorded;
        }
        copies.RecordFrame(snapshot);
    }

    out.frame_time = frame_times.Report();
    out.page_ops = ComputePageOpCost(snapshot);
    out.copies = copies.Report();
    return Status::Ok();
}

}  // namespace blackwall::bench
