// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// M1 and M2: the synthetic workload the harness measures, the resolution ladder
// it sweeps, the ADR 0004 experiment arms it runs, and the adapters all three
// run on.
//
// The workload is a frame loop over N4's own memory machinery: one range is
// reserved, committed and released per frame through the allocator, ADR 0004's
// policy decides the rung the range takes, and the frame's D3D12 work runs over
// it. A staging copy is paid only where that rung names one, so an integrated
// host that reads the identity pages in place really copies nothing and a host
// on the staging rung really moves the bytes it counts. That is what makes the
// integrated-against-discrete comparison a measurement instead of an assumption.
//
// M2 adds the four things a third-party performance claim is compared against:
// the two throughput counters (rendered frames and presented frames are timed
// by two recorders), this process's own peak RSS and peak commit, a ladder of
// internal render resolutions presented onto one output resolution, and cold
// against warm starts of the harness's translation cache. It also runs the three
// ADR 0004 arms M1 named and left unrun, each side of each arm as its own D3D12
// path (see `gpu_workload.h`), and the ladder as a real internal target rendered
// per rung and upscaled onto one fixed output target.
//
// Nothing here reads game data. Every address is the harness's own and the only
// contents moved are a scratch pattern.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <thread>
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
#include "blackwall/gpu/warm_manifest.h"

#include "gpu_workload.h"

namespace blackwall::bench {
namespace {

// The address the sample range lives at. It is never mapped: the policy reads
// the descriptor's shape and class, not the address, so the harness does not
// take a fixed address from the host for a measurement.
constexpr uint64_t kSampleBase = 0x0000010000000000ull;

// Sample the process's memory at most once per this many recorded frames, plus
// the last frame. `GetProcessMemoryInfo` is cheap, but a 60 s arm does not need
// one reading per frame to know its peak.
constexpr uint64_t kMemorySampleStride = 8;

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

// Issue #1158: stamp the adapter row's driver and runtime identity from the
// existing device and module probes. Runs after the device has been created so
// the loaded D3D12Core module can answer; a probe that cannot answer leaves its
// field empty rather than guessed.
void StampAdapterHostIdentity(AdapterMeasurement& out) {
    const detail::HostRuntimeIdentity identity = detail::ProbeHostRuntimeIdentity(out.description);
    out.driver_version = identity.driver_version;
    out.d3d12_core_version = identity.d3d12_core_version;
    out.agility_sdk_version = identity.agility_sdk_version;
}

// The descriptor of one range the harness puts on the policy. The size, class,
// shape and cross-adapter flag are arguments because an ADR 0004 arm varies
// exactly those and nothing else.
XMemRangeDescriptor MakeRange(uint64_t range_bytes, XMemRangeClass range_class,
                              XMemRangeShape shape, bool texture_row_major,
                              bool cross_adapter_flag, bool gpu_writes) {
    XMemRangeDescriptor range{};
    range.base = kSampleBase;
    range.size = range_bytes;
    range.allocation_base = kSampleBase;
    range.allocation_size = range_bytes;
    range.range_class = range_class;
    range.shape = shape;
    range.texture_row_major = texture_row_major;
    range.committed = true;
    range.one_protection = true;
    range.cross_adapter_flag = cross_adapter_flag;
    range.gpu_writes = gpu_writes;
    return range;
}

// The R2 sample range the frame loop commits: its own committed allocation,
// with the cross-adapter flag. It holds every clause of ADR 0004's predicate,
// so on a host where the opened heap is available the range reaches rung 3 and
// the measurement says the copy could stop.
XMemRangeDescriptor SampleRange(uint64_t range_bytes, bool cross_adapter_flag) {
    return MakeRange(range_bytes, XMemRangeClass::R2CpuAndGpu, XMemRangeShape::Buffer, false,
                     cross_adapter_flag, true);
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

// One frame: the title's own page operations, the D3D12 pass this run's kind
// names, and, where the rung owes it, the staging copy.
//
// The frame no longer writes the range with `std::memset`: what fills the range
// is the D3D12 work, and the CPU's own bytes reach it through an upload heap or
// through pages the GPU reads in place. The allocator's reserve, commit and
// release stay, because the page-op cost is what N4 measures.
Status RunOneFrame(XMemRuntime& runtime, const XMemRangeServed& served,
                   std::vector<uint8_t>& scratch, detail::GpuBenchWorkload* gpu,
                   uint64_t frame_index, detail::GpuFrameResult& gpu_frame) {
    gpu_frame = detail::GpuFrameResult{};
    const size_t range_bytes = scratch.size();
    void* va = nullptr;
    Status status = runtime.Allocator().Reserve(nullptr, range_bytes, XMemPageSize::Page64KB, &va);
    if (!status.ok()) {
        return status;
    }
    status = runtime.Allocator().Commit(va, range_bytes, XMemPageSize::Page64KB);
    if (status.ok() && gpu != nullptr) {
        // The frame's own work: the command list this run's kind records, its
        // fence value, and the CPU's check of what it produced.
        status = gpu->ExecuteFrame(frame_index, gpu_frame);
    }
    if (status.ok()) {
        status = PayStagingCopy(runtime, served, scratch);
    }
    if (status.ok()) {
        status = runtime.Allocator().Unmap(va, range_bytes);
    }
    const Status released = runtime.Allocator().Release(va, range_bytes);
    return status.ok() ? released : status;
}

// Issue #841: the harness's synthetic shader and PSO blob caches. They hold
// the in-tree synthetic blob set (include/blackwall/gpu/warm_manifest.h) and
// are exercised once per frame, the same way the translation cache is: the
// warm-up frames fill them and a cold run clears them before the recorded
// frames, so warm runs hit and a cold run misses on its first recorded frame.
class SyntheticBlobCache {
public:
    void Warm(const std::vector<blackwall::gpu::SyntheticShaderBlob>& blobs, bool pso) {
        for (const blackwall::gpu::SyntheticShaderBlob& blob : blobs) {
            entries_.emplace(KeyFor(blob.key, pso), std::vector<uint8_t>());
        }
    }

    void Clear() {
        entries_.clear();
        hits_ = 0;
        misses_ = 0;
    }

    void ResetCounters() {
        hits_ = 0;
        misses_ = 0;
    }

    void Touch(const std::vector<blackwall::gpu::SyntheticShaderBlob>& blobs, bool pso) {
        for (const blackwall::gpu::SyntheticShaderBlob& blob : blobs) {
            const uint64_t key = KeyFor(blob.key, pso);
            const auto found = entries_.find(key);
            if (found != entries_.end()) {
                ++hits_;
                continue;
            }
            ++misses_;
            entries_.emplace(key, std::vector<uint8_t>(blob.bytes.begin(), blob.bytes.end()));
        }
    }

    CacheKindStats Stats() const {
        CacheKindStats stats;
        stats.hits = hits_;
        stats.misses = misses_;
        stats.entries = static_cast<uint64_t>(entries_.size());
        return stats;
    }

private:
    // A PSO state is keyed from the synthetic shader blob identity with one
    // fixed tag, so the shader and PSO caches hold the same four states under
    // distinct keys.
    static uint64_t KeyFor(uint64_t key, bool pso) {
        return pso ? (key ^ 0x50534f0000000000ull) : key;
    }

    std::map<uint64_t, std::vector<uint8_t>> entries_;
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
};

// What one frame loop produced, before it is mapped into a report struct.
struct RunResult {
    std::string rung;
    FrameTimeReport frame_time;
    PageOpCostReport page_ops;
    CopyTrafficReport copies;
    FramerateReport rendered;
    FramerateReport presented;
    ProcessMemoryReport memory;
    GpuWorkloadReport gpu;
    CacheStats cache;
    // Issue #952: the per-frame GPU execution time over the recorded frames
    // that retired on their fence, fed into the two GPU time Stage 4 rows.
    Stage4GpuTime gpu_time;
    uint64_t draw_count = 0;
    double duration_seconds = 0.0;
};

// Everything a single frame loop needs that is not the runtime.
struct RunSpec {
    XMemRangeDescriptor range{};
    // Zero means the frame count in `BenchOptions` decides the length.
    double duration_seconds = 0.0;
    CacheMode cache_mode = CacheMode::Warm;
    XMemRungPolicyOptions policy_options{};
    // The D3D12 work every frame of this run executes, and the two resolutions
    // the ladder's internal target and its one output target have.
    detail::GpuFrameKind gpu_kind = detail::GpuFrameKind::None;
    Resolution internal_resolution{};
    Resolution output_resolution{};
    bool present_swapchain = false;
};

// Replaces the runtime's policy options for one run and puts the accepted ones
// back when the run ends, however it ends.
class PolicyOptionsScope {
public:
    PolicyOptionsScope(XMemRuntime& runtime, const XMemRungPolicyOptions& options)
        : runtime_(runtime), saved_(runtime.Policy().Options()) {
        runtime_.Policy().Configure(runtime_.Adapter(), options);
    }
    ~PolicyOptionsScope() { runtime_.Policy().Configure(runtime_.Adapter(), saved_); }

    PolicyOptionsScope(const PolicyOptionsScope&) = delete;
    PolicyOptionsScope& operator=(const PolicyOptionsScope&) = delete;

private:
    XMemRuntime& runtime_;
    XMemRungPolicyOptions saved_;
};

// Runs one frame loop: `spec.range` on the rung ADR 0004 gives it, for as long
// as `spec.duration_seconds` or `options.frames` says, with the cache mode the
// spec names. Records rendered and presented throughput separately.
Status RunFrameLoop(XMemRuntime& runtime, const BenchOptions& options, const RunSpec& spec,
                    RunResult& out) {
    out = RunResult{};
    const uint64_t range_bytes = spec.range.size;
    if (range_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A frame's sample range cannot be empty");
    }
    if (options.present_divisor == 0) {
        return Status::Error(StatusCode::InvalidArgument, "The present divisor must be at least 1");
    }

    PolicyOptionsScope policy_scope(runtime, spec.policy_options);

    std::vector<uint8_t> scratch(static_cast<size_t>(range_bytes), 0x5A);
    TranslationCache cache;
    CacheStats warmup_stats{};
    SyntheticBlobCache shader_cache;
    SyntheticBlobCache pso_cache;
    const std::vector<blackwall::gpu::SyntheticShaderBlob>& synthetic_blobs =
        blackwall::gpu::SyntheticShaderBlobSet();

    // The D3D12 machine under this run. A device that cannot be created leaves
    // the frame loop running with no GPU work, which the report says rather
    // than implying a GPU reading it never took.
    detail::GpuBenchWorkload gpu;
    GpuWorkloadReport gpu_report{};
    bool gpu_ready = false;
    std::string gpu_unavailable;
    if (spec.gpu_kind != detail::GpuFrameKind::None) {
        gpu_report.path = detail::GpuFrameKindName(spec.gpu_kind);
        const Status started =
            gpu.Initialize(spec.gpu_kind, range_bytes, spec.internal_resolution,
                           spec.output_resolution, spec.present_swapchain,
                           runtime.Adapter().software);
        gpu_ready = started.ok();
        if (!gpu_ready) {
            gpu_unavailable = started.message;
        }
        gpu_report.adapter = gpu.AdapterDescription();
        gpu_report.warp = gpu.IsWarp();
        gpu_report.present_path = gpu.PresentPath();
        gpu_report.fallback = gpu_ready ? gpu.Fallback() : gpu_unavailable;
    }

    // Warm-up frames are measured nowhere: they warm the cache and pay the
    // first-touch faults, so neither shows up as a recorded frame's cost.
    for (uint64_t index = 0; index < options.warmup_frames; ++index) {
        const XMemRangeServed served =
            ResolveRange(runtime.Policy(), cache, spec.range, warmup_stats);
        detail::GpuFrameResult gpu_frame{};
        const Status warmed = RunOneFrame(runtime, served, scratch,
                                          gpu_ready ? &gpu : nullptr, index, gpu_frame);
        if (!warmed.ok()) {
            return warmed;
        }
        shader_cache.Warm(synthetic_blobs, false);
        pso_cache.Warm(synthetic_blobs, true);
    }

    // A cold run drops the cache the warm-up produced, so the first recorded
    // frame translates and the rest hit. A warm run keeps it, so every recorded
    // frame hits. Issue #841: the synthetic shader and PSO caches follow the
    // same mode, and their recorded counters start at zero either way.
    if (spec.cache_mode == CacheMode::Cold) {
        cache.Clear();
        shader_cache.Clear();
        pso_cache.Clear();
    } else {
        shader_cache.ResetCounters();
        pso_cache.ResetCounters();
    }

    CacheStats stats{};
    runtime.Metrics().Reset();
    ProcessMemorySampler memory;
    CopyTrafficRecorder copies;

    const bool count_limited = spec.duration_seconds <= 0.0;
    const uint64_t duration_ns =
        static_cast<uint64_t>(std::max(0.0, spec.duration_seconds) * 1'000'000'000.0);
    const uint64_t loop_start_ns = NowNs();

    std::vector<double> rendered_ms;
    std::vector<double> present_ms;
    std::vector<double> gpu_ms;
    uint64_t presents = 0;
    uint64_t dropped = 0;
    uint64_t coalesced = 0;
    uint64_t paced = 0;
    uint64_t frames_since_present = 0;
    // The first present's interval is measured from the start of the recorded
    // loop, so a run with a single present still has one interval to report
    // instead of an empty sample set and a zero rate.
    uint64_t last_present_end_ns = loop_start_ns;
    uint64_t recorded_frames = 0;
    XMemMetricsSnapshot snapshot{};
    std::string last_rung;

    for (uint64_t index = 0;; ++index) {
        if (count_limited ? index >= options.frames
                          : (index > 0 && (NowNs() - loop_start_ns) >= duration_ns)) {
            break;
        }

        const uint64_t start_ns = NowNs();
        runtime.Metrics().BeginFrame();
        const XMemRangeServed served = ResolveRange(runtime.Policy(), cache, spec.range, stats);
        shader_cache.Touch(synthetic_blobs, false);
        pso_cache.Touch(synthetic_blobs, true);
        detail::GpuFrameResult gpu_frame{};
        const Status status = RunOneFrame(runtime, served, scratch, gpu_ready ? &gpu : nullptr,
                                          index, gpu_frame);
        const uint64_t frame_end_ns = NowNs();
        runtime.Metrics().EndFrame();
        detail::AccumulateGpuFrame(gpu_report, gpu_frame);
        if (gpu_frame.executed && gpu_frame.gpu_ms > 0.0) {
            gpu_ms.push_back(gpu_frame.gpu_ms);
        }
        snapshot = runtime.Metrics().Snapshot(runtime.Allocator().MappedPageCount(),
                                             runtime.Store().UsedPageCount());
        if (!status.ok()) {
            return status;
        }
        last_rung = XMemRungName(served.rung);

        rendered_ms.push_back(static_cast<double>(frame_end_ns - start_ns) / 1'000'000.0);
        ++recorded_frames;
        if (recorded_frames % kMemorySampleStride == 1) {
            memory.Sample();
        }

        // The present decision is its own counter. A divisor above one skips
        // presents, so rendered frames and presents disagree by construction
        // rather than by measurement drift.
        ++frames_since_present;
        const bool present_now = (index % options.present_divisor) == 0;
        if (present_now) {
            if (options.present_delay_ms > 0.0) {
                std::this_thread::sleep_for(
                    std::chrono::duration<double, std::milli>(options.present_delay_ms));
                ++paced;
            }
            const uint64_t present_end_ns = NowNs();
            // Every present contributes its interval, the first one included:
            // N presents are N intervals, so `presented.frames` is the count of
            // presents rather than one fewer.
            present_ms.push_back(static_cast<double>(present_end_ns - last_present_end_ns) /
                                 1'000'000.0);
            last_present_end_ns = present_end_ns;
            ++presents;
            if (frames_since_present > 1) {
                ++coalesced;
            }
            frames_since_present = 0;
        } else {
            ++dropped;
        }
        copies.RecordFrame(snapshot);
    }

    // The last reading is the one that sees the final frame's peak.
    memory.Sample();

    // A present failure or a verification failure that happened during the run
    // is part of what the run's GPU block says.
    if (spec.gpu_kind != detail::GpuFrameKind::None) {
        gpu_report.present_path = gpu.PresentPath();
        gpu_report.fallback = gpu_ready ? gpu.Fallback() : gpu_unavailable;
        gpu_report.verification = gpu_ready ? gpu.Verification() : std::string();
    }

    out.rung = last_rung;
    out.draw_count = recorded_frames;
    out.duration_seconds = static_cast<double>(NowNs() - loop_start_ns) / 1'000'000'000.0;
    out.frame_time = ComputeFrameTimeReport(rendered_ms);
    // Issue #952: the GPU time reading uses the same frame-time statistics the
    // frame-time rows use, so its mean and nearest-rank p95 follow one rule.
    if (!gpu_ms.empty()) {
        const FrameTimeReport gpu_stats = ComputeFrameTimeReport(gpu_ms);
        out.gpu_time.measured = gpu_stats.frames > 0;
        out.gpu_time.frames = static_cast<size_t>(gpu_stats.frames);
        out.gpu_time.mean_ms = gpu_stats.mean_ms;
        out.gpu_time.p95_ms = gpu_stats.p95_ms;
        out.gpu_time.max_ms = gpu_stats.max_ms;
    }
    out.rendered = ComputeFramerateReport(rendered_ms);
    out.rendered.dropped_presents = dropped;
    out.rendered.coalesced_presents = coalesced;
    out.rendered.paced_presents = paced;
    out.presented = ComputeFramerateReport(present_ms);
    out.presented.dropped_presents = dropped;
    out.presented.coalesced_presents = coalesced;
    out.presented.paced_presents = paced;
    out.page_ops = ComputePageOpCost(snapshot);
    out.memory = memory.Report();
    stats.entries = cache.Size();
    stats.shader_cache = shader_cache.Stats();
    stats.pso_cache = pso_cache.Stats();
    out.cache = stats;
    out.copies = copies.Report();
    out.gpu = gpu_report;
    return Status::Ok();
}

// The 64 KiB pages one rung's range covers: one 64-bit RGBA target of the
// internal resolution, rounded up to whole pages and clamped to the harness's
// ceiling.
uint64_t PagesForResolution(Resolution internal) {
    const uint64_t bytes = static_cast<uint64_t>(internal.width) * internal.height * 4ull;
    const uint64_t pages = (bytes + kXMemPageBytes - 1) / kXMemPageBytes;
    return std::clamp<uint64_t>(pages, 1, kMaxBenchPages);
}

// The ADR 0004 row an arm moves, in one sentence, for the report's own text.
std::string ArmHypothesis(Arm arm) {
    switch (arm) {
        case Arm::R1Rung2VsRung3:
            return "Rung 3 lowers the frame time or the copied bytes of the same 64 MiB R1 range "
                   "without raising faults on the same discrete host.";
        case Arm::R2Rung3Faults:
            return "Rung 3 serves an R2 range the CPU reads back after the GPU writes it with no "
                   "readback stall and no extra page faults.";
        case Arm::R3RowmajorSample:
            return "Sampling one 64 MiB ROW_MAJOR texture through the opened heap does not raise "
                   "the sampling cost against the staging copy.";
        case Arm::FrameLoop:
        default:
            return "The synthetic frame loop, which measures its own path and not an ADR row.";
    }
}

// One arm rung's worth of report fields, from the frame loop that produced it.
void FillRungFromResult(const RunResult& result, ArmRungMeasurement& out) {
    out.rung = result.rung;
    out.duration_seconds = result.duration_seconds;
    out.draw_count = result.draw_count;
    out.frame_time = result.frame_time;
    out.page_ops = result.page_ops;
    out.copies = result.copies;
    out.rendered = result.rendered;
    out.presented = result.presented;
    out.memory = result.memory;
    out.cache = result.cache;
    out.gpu = result.gpu;
}

// One ladder rung's worth of report fields, from the frame loop that produced it.
void FillLadderRung(const RunResult& result, const Resolution& internal, const Resolution& output,
                    uint64_t pages_per_frame, CacheMode cache_mode,
                    ResolutionRungMeasurement& out) {
    out.internal = internal;
    out.output = output;
    out.pages_per_frame = pages_per_frame;
    out.cache_mode = CacheModeName(cache_mode);
    out.frame_time = result.frame_time;
    out.page_ops = result.page_ops;
    out.copies = result.copies;
    out.rendered = result.rendered;
    out.presented = result.presented;
    out.memory = result.memory;
    out.cache = result.cache;
    out.gpu = result.gpu;
}

// The D3D12 path one side of an arm runs. Side 0 is always the rung 2 path and
// side 1 the rung 3 path, so two sides that report the same kind measured the
// same GPU work twice.
detail::GpuFrameKind ArmGpuKind(Arm arm, bool opened_heap) {
    switch (arm) {
        case Arm::R1Rung2VsRung3:
            return opened_heap ? detail::GpuFrameKind::R1OpenedHeapRead
                               : detail::GpuFrameKind::R1StagedUploadCopy;
        case Arm::R2Rung3Faults:
            return opened_heap ? detail::GpuFrameKind::R2GpuWriteInPlace
                               : detail::GpuFrameKind::R2GpuWriteReadback;
        case Arm::R3RowmajorSample:
            return opened_heap ? detail::GpuFrameKind::R3RowMajorTexture
                               : detail::GpuFrameKind::R3StagedTexture;
        case Arm::FrameLoop:
        default:
            return detail::GpuFrameKind::None;
    }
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

void FillAdapterHostIdentity(AdapterMeasurement& out) {
    const detail::HostRuntimeIdentity identity = detail::ProbeHostRuntimeIdentity(out.description);
    out.driver_version = identity.driver_version;
    out.d3d12_core_version = identity.d3d12_core_version;
    out.agility_sdk_version = identity.agility_sdk_version;
}

Status RunSyntheticBenchmark(XMemRuntime& runtime, const BenchOptions& options,
                             AdapterMeasurement& out) {
    out = AdapterMeasurement{};
    if (!runtime.IsInitialized()) {
        return Status::Error(StatusCode::InvalidArgument, "The benchmark needs an initialized runtime");
    }
    if (options.frames == 0 && options.duration_seconds <= 0.0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A benchmark needs at least one recorded frame or a duration");
    }
    if (options.pages_per_frame == 0 || options.pages_per_frame > kMaxBenchPages) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A frame's sample range is 1 to kMaxBenchPages pages of 64 KiB");
    }

    DescribeAdapter(runtime, out);
    const uint64_t range_bytes = options.pages_per_frame * kXMemPageBytes;
    RunSpec spec{};
    spec.range = SampleRange(range_bytes, options.sample_cross_adapter);
    spec.duration_seconds = options.duration_seconds;
    spec.cache_mode = options.cache_mode;

    RunResult result;
    const Status ran = RunFrameLoop(runtime, options, spec, result);
    if (!ran.ok()) {
        return ran;
    }

    StampAdapterHostIdentity(out);
    out.r2_rung = result.rung;
    out.output_resolution = options.output_resolution;
    out.cache_mode = CacheModeName(options.cache_mode);
    out.source = kReportSourceWorkload;
    out.cache = result.cache;
    out.memory = result.memory;
    out.rendered = result.rendered;
    out.presented = result.presented;
    out.frame_time = result.frame_time;
    out.page_ops = result.page_ops;
    out.copies = result.copies;
    out.gpu_time = result.gpu_time;

    ResolutionRungMeasurement rung{};
    FillLadderRung(result, options.output_resolution, options.output_resolution,
                   options.pages_per_frame, options.cache_mode, rung);
    out.rungs = {rung};
    return Status::Ok();
}

Status RunResolutionLadder(XMemRuntime& runtime, const BenchOptions& options,
                           AdapterMeasurement& out) {
    out = AdapterMeasurement{};
    if (!runtime.IsInitialized()) {
        return Status::Error(StatusCode::InvalidArgument, "The ladder needs an initialized runtime");
    }
    if (options.frames == 0 && options.duration_seconds <= 0.0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "A ladder needs at least one recorded frame or a duration");
    }

    const std::vector<Resolution> ladder =
        options.internal_resolutions.empty() ? DefaultResolutionLadder()
                                             : options.internal_resolutions;
    if (ladder.empty()) {
        return Status::Error(StatusCode::InvalidArgument, "The ladder needs at least one rung");
    }

    DescribeAdapter(runtime, out);
    out.output_resolution = options.output_resolution;
    out.cache_mode = CacheModeName(options.cache_mode);
    out.source = kReportSourceWorkload;

    // The rung that matches the output resolution is the one the adapter row
    // reports; the last rung stands in when none matches.
    size_t primary_index = ladder.size() - 1;
    for (size_t index = 0; index < ladder.size(); ++index) {
        if (ladder[index] == options.output_resolution) {
            primary_index = index;
            break;
        }
    }

    RunResult primary{};
    for (size_t index = 0; index < ladder.size(); ++index) {
        const uint64_t pages = PagesForResolution(ladder[index]);
        RunSpec spec{};
        spec.range = SampleRange(pages * kXMemPageBytes, options.sample_cross_adapter);
        spec.duration_seconds = options.duration_seconds;
        spec.cache_mode = options.cache_mode;
        // The rung renders into an internal target of its own resolution and is
        // upscaled onto the one fixed output target, then presented.
        spec.gpu_kind = detail::GpuFrameKind::RenderInternalUpscale;
        spec.internal_resolution = ladder[index];
        spec.output_resolution = options.output_resolution;
        spec.present_swapchain = options.present_swapchain;

        RunResult result;
        const Status ran = RunFrameLoop(runtime, options, spec, result);
        if (!ran.ok()) {
            return ran;
        }
        ResolutionRungMeasurement rung{};
        FillLadderRung(result, ladder[index], options.output_resolution, pages, options.cache_mode,
                       rung);
        out.rungs.push_back(std::move(rung));
        if (index == primary_index) {
            primary = result;
        }
    }

    StampAdapterHostIdentity(out);
    out.r2_rung = primary.rung;
    out.cache = primary.cache;
    out.memory = primary.memory;
    out.rendered = primary.rendered;
    out.presented = primary.presented;
    out.frame_time = primary.frame_time;
    out.page_ops = primary.page_ops;
    out.copies = primary.copies;
    out.gpu_time = primary.gpu_time;
    return Status::Ok();
}

Status RunArm(XMemRuntime& runtime, const BenchOptions& options, ArmMeasurement& out) {
    out = ArmMeasurement{};
    if (!runtime.IsInitialized()) {
        return Status::Error(StatusCode::InvalidArgument, "An arm needs an initialized runtime");
    }
    if (options.arm == Arm::FrameLoop) {
        return Status::Error(StatusCode::InvalidArgument,
                             "RunArm needs one of the three ADR 0004 arms");
    }
    if (options.arm_range_bytes == 0) {
        return Status::Error(StatusCode::InvalidArgument, "An arm's range cannot be empty");
    }
    if (options.frames == 0 && options.duration_seconds <= 0.0) {
        return Status::Error(StatusCode::InvalidArgument,
                             "An arm needs at least one recorded frame or a duration");
    }

    const ArmRangeSpec range_spec = ArmRange(options.arm);
    out.arm = options.arm;
    out.name = ArmName(options.arm);
    out.duration_seconds = options.duration_seconds;
    out.hypothesis = ArmHypothesis(options.arm);

    // Side 0 is the rung 2 baseline (the predicate's cross-adapter clause is
    // false); side 1 is the rung 3 candidate (the clause holds, and for R3 the
    // promotion the ADR gates behind this arm is granted). Each side runs its own
    // D3D12 path, so the arm compares two GPU paths and not one path twice.
    for (int side = 0; side < 2; ++side) {
        const bool opened_heap = side == 1;
        RunSpec spec{};
        spec.range = MakeRange(options.arm_range_bytes, range_spec.range_class, range_spec.shape,
                               range_spec.texture_row_major, opened_heap, range_spec.gpu_writes);
        spec.duration_seconds = options.duration_seconds;
        spec.cache_mode = options.cache_mode;
        spec.gpu_kind = ArmGpuKind(options.arm, opened_heap);
        spec.internal_resolution = options.output_resolution;
        spec.output_resolution = options.output_resolution;
        if (range_spec.promote_row_major_texture && opened_heap) {
            spec.policy_options.promote_row_major_texture_to_opened_heap = true;
        }

        RunResult result;
        const Status ran = RunFrameLoop(runtime, options, spec, result);
        if (!ran.ok()) {
            return ran;
        }
        ArmRungMeasurement rung{};
        rung.range_class = XMemRangeClassName(range_spec.range_class);
        rung.shape = range_spec.shape == XMemRangeShape::Texture ? "texture" : "buffer";
        rung.texture_row_major = range_spec.texture_row_major;
        rung.range_bytes = options.arm_range_bytes;
        FillRungFromResult(result, rung);
        out.rungs.push_back(std::move(rung));
    }

    out.note =
        "Each side is the same range on rung 2 (a staged copy) and on rung 3 (a heap opened "
        "over the harness's pages), each executed as its own D3D12 path: see the `gpu` block of "
        "each rung. Two rung names that match mean the adapter could not open the heap, so the "
        "arm measured the same memory path twice and not a comparison.";
    for (const ArmRungMeasurement& rung : out.rungs) {
        if (!rung.gpu.fallback.empty()) {
            out.note += " " + rung.rung + ": " + rung.gpu.fallback + ".";
        }
    }
    return Status::Ok();
}

}  // namespace blackwall::bench
